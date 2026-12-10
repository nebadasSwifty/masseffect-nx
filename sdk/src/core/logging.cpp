/**
 * @file        core/logging.cpp
 * @brief       Logging infrastructure implementation
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <cctype>
#include <charconv>
#include <filesystem>
#include <mutex>
#include <unordered_map>
#include <vector>

#include <spdlog/async.h>
#include <spdlog/sinks/rotating_file_sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>

#include <toml++/toml.hpp>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/platform.h>
#include <rex/platform/env.h>

#include "log_nonblocking.h"

#ifdef __SWITCH__
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <switch.h>
#include <spdlog/sinks/base_sink.h>
#endif

#if REX_PLATFORM_WIN32
#include <spdlog/sinks/msvc_sink.h>
#else
#include <spdlog/sinks/stdout_sinks.h>
#endif

REXCVAR_DEFINE_STRING(log_network, "", "Log",
                      "Switch: also send every log line (and stdout/stderr, e.g. NVK's messages) over TCP to this "
                      "host:port, for watching a run live (e.g. 192.168.1.76:28771). Empty = off");
REXCVAR_DEFINE_STRING(log_level, "info", "Log",
                      "Global log level: trace, debug, info, warn, error, critical, off")
    .allowed({"trace", "debug", "info", "warn", "error", "critical", "off"});

REXCVAR_DEFINE_STRING(log_file, "", "Log", "Log file path (empty = auto sequential naming)");

REXCVAR_DEFINE_BOOL(log_verbose, false, "Log", "Enable verbose logging (sets level to trace)")
    .debug_only();

REXCVAR_DEFINE_BOOL(log_noisy, false, "Log", "Enable noisy/high-frequency log macros");

/*
 * Periodic flush once per second (0 turns it off).
 *
 * It goes together with flush_level being `warn` instead of `info` (see rex/logging/types.h):
 * normal lines are not written to the SD one by one from the thread that logs them. This spdlog
 * thread flushes them once per second. It is joined in its destructor, not detached, so it is
 * safe on Horizon.
 */
REXCVAR_DEFINE_INT32(log_flush_interval, 1, "Log", "Periodic flush interval in seconds (0 = off)")
    .range(0, 60)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

/*
 * Diagnostics: write every line to the file at once (flush on every level). Slow, but the last lines before a
 * process is killed without an exception (the Switch 2 under kaiHEN, docs/switch2.md) reach the SD card.
 */
REXCVAR_DEFINE_BOOL(log_flush_every_line, false, "Log", "Flush the log file after every line (diagnostics)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_INT32(log_max_file_size_mb, 5, "Log", "Max log file size in MB before rotation")
    .range(1, 100)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_INT32(log_max_files, 20, "Log", "Max number of rotated log files to keep")
    .range(1, 100)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

/*
 * log_async: write the log from a separate thread. Off by default: it made stutter much worse.
 *
 * The log itself is a source of stutter. The periodic report writes ~250 long lines every 10 seconds
 * from the ring thread, the one that feeds the GPU. With the synchronous logger, that thread formats
 * the lines and writes them to the SD file itself. Measured over 191 race stutters: during the 2-3 s
 * the dump lasts, the rate of frames over 60 ms is 1.03/s, against 0.34/s outside it: three times as
 * high, with the GPU at its normal value (28.7 ms) and no work counter spiking. About 29 stutters per
 * session are self-inflicted.
 *
 * With log_async, the logging thread only enqueues: pattern formatting and the trip to the SD are
 * done by a separate spdlog thread. The queue holds 8,192 messages (log_async_queue) and the policy is
 * to block when it is full.
 *
 * ================================================================================================
 *  With log_async on, the console did much worse. Do not turn it on as it is.
 *
 *  953 stutters against 226 with the synchronous logger, whole stretches with 0 % of the frames
 *  under 33.3 ms, frames of 1,050 ms, and an unplayable stretch.
 *
 *  The telltale sign is that CPU usage drops while FPS sinks:
 *      CPU total   266 %  ->  179-233 %
 *      ring       75.7 %  ->  50-72 %
 *      game       68.9 %  ->  25-48 %
 *  and the stutters come with `GPU 0.0 real, record 0.4`: a whole second of frame with nobody
 *  working. That is a blocked thread, not work.
 *
 *  Two design mistakes:
 *   1. `async_overflow_policy::block` blocks the writing thread when the queue fills up. The
 *      writer is the ring thread, the one that feeds the GPU.
 *   2. The spdlog pool thread inherits the priority of the thread that creates it, and on Horizon
 *      only priority 0x3B is time-sliced: with 3 cores busy with audio (0x2B), presentation
 *      (0x2C) and the ring (0x2D), that thread may almost never run. Queue full -> every REXLOG
 *      call blocks. See docs/platform-notes.md (Threads).
 * ================================================================================================
 */
REXCVAR_DEFINE_BOOL(log_async, false, "Log",
                    "Write the log from a separate thread (the calling thread only enqueues). Removes the "
                    "hitches of the periodic flush; false loses the last messages if there is a hang")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_INT32(log_async_queue, 8192, "Log", "Messages that fit in the async log queue")
    .range(256, 65536)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

/*
 * log_nonblocking: the log file without any SD card access (or lock) on the threads that log.
 *
 * Measured with stack sampling in a Feros firefight: the "GPU ring native" thread spent ~14 % of
 * its time in frames over 45 ms inside spdlog -> rotating_file_sink -> fwrite/fflush ->
 * fsdev_write/fsdev_seek, at only ~27 lines/s (warn lines flush, flush_on(warn)).
 *
 * With it on, the file sink is replaced by log_nonblocking.cpp: the logging thread formats the
 * line and copies it into a lock-free in-memory ring (log_nonblocking_buffer_kb); a writer thread
 * created with threadCreate at an explicit priority (log_nonblocking_priority) and off core 2 writes
 * it in large batches every log_nonblocking_interval_ms, with one fflush per batch. A full ring
 * drops lines and the writer logs how many. FlushLogging() and the crash handler drain it
 * synchronously. Unlike log_async it never blocks the caller. Replaces log_async when both are set.
 */
REXCVAR_DEFINE_BOOL(log_nonblocking, false, "Log",
                    "Write the log file from a dedicated writer thread through a lock-free in-memory ring: "
                    "threads that log never touch the SD card or wait; a full ring drops lines (counted in "
                    "the log)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_INT32(log_nonblocking_buffer_kb, 2048, "Log",
                     "Size of the non-blocking log ring in KB (rounded up to a power of two)")
    .range(256, 16384)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_INT32(log_nonblocking_interval_ms, 250, "Log",
                     "Non-blocking log: the writer thread writes a batch this often (earlier on a flush request "
                     "such as a warn line, or when the ring is half full)")
    .range(20, 2000)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_INT32(log_nonblocking_priority, 0x2C, "Log",
                     "Switch: Horizon priority of the non-blocking log writer thread (lower = more urgent). "
                     "0x2C (default since 2026-10-08) is below the audio output and XMA threads (0x2B), so a "
                     "log batch can never delay them, at the level of presentation and ring and above the game "
                     "(0x3B). The writer never blocks a logging thread: if it is starved the ring fills and "
                     "lines are dropped and counted. 0x2A was the first value (above audio)")
    .range(0x1C, 0x3B)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

namespace rex {

namespace {

std::vector<LogCategoryEntry> g_registry;
spdlog::sink_ptr g_console_sink;
spdlog::sink_ptr g_file_sink;
spdlog::sink_ptr g_early_sink;
std::vector<spdlog::sink_ptr> g_extra_sinks;
bool g_early_initialized = false;
bool g_initialized = false;
std::mutex g_mutex;
LogConfig g_config;

std::filesystem::path NextSequentialLogPath(const std::filesystem::path& logs_dir,
                                            std::string_view app_name) {
  std::filesystem::create_directories(logs_dir);

  int max_seq = 0;
  std::string prefix = std::string(app_name) + "_";
  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator(logs_dir, ec)) {
    if (!entry.is_regular_file())
      continue;
    auto stem = entry.path().stem().string();
    if (stem.starts_with(prefix)) {
      auto num_str = stem.substr(prefix.size());
      int num = 0;
      auto [ptr, parse_ec] = std::from_chars(num_str.data(), num_str.data() + num_str.size(), num);
      if (parse_ec == std::errc() && ptr == num_str.data() + num_str.size())
        max_seq = std::max(max_seq, num);
    }
  }

  return logs_dir / fmt::format("{}_{:03d}.log", app_name, max_seq + 1);
}

#ifdef __SWITCH__
// log_network: one TCP connection to a listener on the development machine. Never blocks the game: lines are
// sent with MSG_DONTWAIT and dropped when the socket is full; after an error the sink goes quiet.
class TcpLogSink : public spdlog::sinks::base_sink<std::mutex> {
 public:
  explicit TcpLogSink(int fd) : fd_(fd) {}

 protected:
  void sink_it_(const spdlog::details::log_msg& msg) override {
    if (fd_ < 0) return;
    spdlog::memory_buf_t text;
    formatter_->format(msg, text);
    if (send(fd_, text.data(), text.size(), MSG_DONTWAIT) < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
      fd_ = -1;
    }
  }
  void flush_() override {}

 private:
  int fd_;
};

int ConnectLogNetwork(const std::string& target) {
  const size_t colon = target.rfind(':');
  if (colon == std::string::npos) return -1;
  if (R_FAILED(socketInitializeDefault())) return -1;
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(uint16_t(std::stoi(target.substr(colon + 1))));
  if (inet_pton(AF_INET, target.substr(0, colon).c_str(), &addr.sin_addr) != 1) return -1;
  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    close(fd);
    return -1;
  }
  // printf/fprintf(stderr) of the libraries (NVK's "[nvk] ..." lines) go to the same connection.
  dup2(fd, STDOUT_FILENO);
  dup2(fd, STDERR_FILENO);
  setvbuf(stdout, nullptr, _IOLBF, 0);
  setvbuf(stderr, nullptr, _IONBF, 0);
  return fd;
}

spdlog::sink_ptr g_network_sink;
#endif

std::vector<spdlog::sink_ptr> BuildDefaultSinks() {
  std::vector<spdlog::sink_ptr> sinks;
  if (g_early_sink)
    sinks.push_back(g_early_sink);
  if (g_console_sink)
    sinks.push_back(g_console_sink);
  if (g_file_sink)
    sinks.push_back(g_file_sink);
  for (auto& s : g_extra_sinks)
    sinks.push_back(s);
#ifdef __SWITCH__
  if (g_network_sink)
    sinks.push_back(g_network_sink);
#endif
  return sinks;
}

// Build sinks for a specific category (handles per-category sinks from config)
std::vector<spdlog::sink_ptr> BuildCategorySinks(const std::string& name) {
  auto it = g_config.category_sinks.find(name);
  if (it != g_config.category_sinks.end()) {
    if (g_config.category_sinks_exclusive) {
      // Replace default sinks entirely
      return it->second;
    }
    // Additive: default sinks + category-specific sinks
    auto sinks = BuildDefaultSinks();
    for (auto& s : it->second)
      sinks.push_back(s);
    return sinks;
  }
  return BuildDefaultSinks();
}

// Resolve per-category level from config, or return default
spdlog::level::level_enum ResolveCategoryLevel(const std::string& name) {
  auto it = g_config.category_levels.find(name);
  if (it != g_config.category_levels.end())
    return it->second;
  return g_config.default_level;
}

// true once the spdlog thread pool is up (see log_async).
bool g_async_ready = false;

// true when g_file_sink is the non-blocking sink (log_nonblocking).
bool g_file_sink_nonblocking = false;

// Create a logger and register it
std::shared_ptr<spdlog::logger> CreateCategoryLogger(const std::string& name) {
  auto sinks = BuildCategorySinks(name);
  std::shared_ptr<spdlog::logger> logger;
  if (g_async_ready) {
    // The logging thread only enqueues; formatting and writing are done by the spdlog thread.
    logger = std::make_shared<spdlog::async_logger>(name, sinks.begin(), sinks.end(),
                                                    spdlog::thread_pool(),
                                                    spdlog::async_overflow_policy::block);
  } else {
    logger = std::make_shared<spdlog::logger>(name, sinks.begin(), sinks.end());
  }
  logger->set_level(ResolveCategoryLevel(name));
  logger->flush_on(REXCVAR_GET(log_flush_every_line) ? spdlog::level::trace : g_config.flush_level);
  spdlog::register_logger(logger);
  return logger;
}

}  // namespace

void InitLoggingEarly() {
  std::lock_guard lock(g_mutex);
  if (g_early_initialized || g_initialized)
    return;

#if REX_PLATFORM_WIN32
  auto sink = std::make_shared<spdlog::sinks::msvc_sink_mt>();
#else
  auto sink = std::make_shared<spdlog::sinks::stdout_sink_mt>();
#endif
  sink->set_level(spdlog::level::trace);
  sink->set_pattern("[%l] [%n] %v");
  g_early_sink = sink;

  g_config.default_level = kDefaultLogLevel;

  // Create loggers for any categories already registered during static init
  for (auto& entry : g_registry) {
    if (!entry.name.empty() && !entry.logger)
      entry.logger = CreateCategoryLogger(entry.name);
  }

  // Set default logger to "core" if registered
  for (auto& entry : g_registry) {
    if (entry.name == "core") {
      spdlog::set_default_logger(entry.logger);
      break;
    }
  }
  g_early_initialized = true;
}

void InitLogging(const LogConfig& config) {
  std::lock_guard lock(g_mutex);

  if (g_initialized) {
    g_config = config;
    for (auto& entry : g_registry) {
      if (!entry.logger)
        continue;
      entry.logger->set_level(ResolveCategoryLevel(entry.name));
      entry.logger->flush_on(REXCVAR_GET(log_flush_every_line) ? spdlog::level::trace : config.flush_level);
      if (g_config.category_levels.count(entry.name))
        entry.has_explicit_level = true;
    }
    return;
  }

  g_config = config;

  // Early sink handling:
  //   Windows: the early msvc_sink is the persistent debug channel for GUI
  //     apps and does not conflict with the stdout console sink, so keep it.
  //   Non-Windows: drop the early stdout sink unconditionally so file-only
  //     configs don't leak to stdout and console configs don't duplicate.
#if !REX_PLATFORM_WIN32
  if (g_early_sink) {
    for (auto& entry : g_registry) {
      if (entry.logger)
        std::erase(entry.logger->sinks(), g_early_sink);
    }
    g_early_sink.reset();
  }
#endif

  // Console sink (stdout, colored). Intended for console-subsystem processes.
  if (config.log_to_console) {
    auto sink = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
    sink->set_level(spdlog::level::trace);
    sink->set_pattern(config.console_pattern);
    g_console_sink = sink;
  }

  // File sink (rotating) with sequential naming fallback
  std::string resolved_path;
  if (config.log_file) {
    resolved_path = config.log_file;
  } else if (!config.app_name.empty()) {
    auto log_dir = config.log_dir.empty() ? std::filesystem::current_path() / "logs"
                                          : std::filesystem::path(config.log_dir);
    resolved_path = NextSequentialLogPath(log_dir, config.app_name).string();
  }
  if (!resolved_path.empty() && REXCVAR_GET(log_nonblocking)) {
    log_nb::NonblockingFileSinkOptions opts;
    opts.path = resolved_path;
    opts.max_file_bytes = static_cast<size_t>(REXCVAR_GET(log_max_file_size_mb)) * 1024 * 1024;
    opts.max_files = static_cast<size_t>(REXCVAR_GET(log_max_files));
    opts.ring_bytes = static_cast<size_t>(REXCVAR_GET(log_nonblocking_buffer_kb)) * 1024;
    opts.interval_ms = static_cast<uint32_t>(REXCVAR_GET(log_nonblocking_interval_ms));
    opts.writer_priority = REXCVAR_GET(log_nonblocking_priority);
    // Cores 0-1: core 2 is the one masseffect_exclusive_core gives to the game's main thread.
    opts.writer_core_mask = 0x3;
    if (auto sink = log_nb::CreateNonblockingFileSink(opts)) {
      sink->set_level(spdlog::level::trace);
      sink->set_pattern(config.file_pattern);
      g_file_sink = sink;
      g_file_sink_nonblocking = true;
    }
  }
  if (!resolved_path.empty() && !g_file_sink) {
    auto sink = std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
        resolved_path, static_cast<size_t>(REXCVAR_GET(log_max_file_size_mb)) * 1024 * 1024,
        static_cast<size_t>(REXCVAR_GET(log_max_files)), false);
    sink->set_level(spdlog::level::trace);
    sink->set_pattern(config.file_pattern);
    g_file_sink = sink;
  }

  g_extra_sinks = config.extra_sinks;

#ifdef __SWITCH__
  if (!g_network_sink && !REXCVAR_GET(log_network).empty()) {
    const int fd = ConnectLogNetwork(REXCVAR_GET(log_network));
    if (fd >= 0) {
      auto sink = std::make_shared<TcpLogSink>(fd);
      sink->set_level(spdlog::level::trace);
      sink->set_pattern(config.file_pattern);
      g_network_sink = sink;
    }
  }
#endif

  // The spdlog pool, before the loggers are rebuilt (see log_async). A single thread: log lines have to
  // keep their usual order.
  if (REXCVAR_GET(log_async) && !g_file_sink_nonblocking && !g_async_ready) {
    spdlog::init_thread_pool(static_cast<size_t>(REXCVAR_GET(log_async_queue)), 1);
    g_async_ready = true;
  }

  // Rebuild all loggers with new sinks
  for (auto& entry : g_registry) {
    if (entry.name.empty())
      continue;
    if (entry.logger)
      spdlog::drop(entry.name);
    entry.logger = CreateCategoryLogger(entry.name);
    if (g_config.category_levels.count(entry.name))
      entry.has_explicit_level = true;
  }

  // Set default logger to "core"
  for (auto& entry : g_registry) {
    if (entry.name == "core") {
      spdlog::set_default_logger(entry.logger);
      break;
    }
  }
  g_initialized = true;

  // Periodic flush
  int flush_interval = REXCVAR_GET(log_flush_interval);
  if (flush_interval > 0)
    spdlog::flush_every(std::chrono::seconds(flush_interval));

  // Straight to the default logger ("core"): the REXLOG macros could re-enter g_mutex, held here.
  if (auto* core_logger = spdlog::default_logger_raw()) {
    if (g_file_sink_nonblocking) {
      core_logger->info("[log] non-blocking file log: ring {} KB, batch every {} ms, writer priority 0x{:X}, "
                        "cores 0-1{}",
                        REXCVAR_GET(log_nonblocking_buffer_kb), REXCVAR_GET(log_nonblocking_interval_ms),
                        REXCVAR_GET(log_nonblocking_priority),
                        REXCVAR_GET(log_async) ? " (log_async ignored)" : "");
    } else if (REXCVAR_GET(log_nonblocking) && !resolved_path.empty()) {
      core_logger->warn("[log] log_nonblocking: the non-blocking sink could not start; using the synchronous "
                        "file sink");
    }
  }
}

void InitLogging(const char* log_file, spdlog::level::level_enum level) {
  LogConfig config;
  config.log_file = log_file;
  config.default_level = level;
  InitLogging(config);
}

void ShutdownLogging() {
  std::lock_guard lock(g_mutex);
  if (!g_initialized && !g_early_initialized)
    return;

  for (auto& entry : g_registry)
    if (entry.logger)
      entry.logger->flush();

  spdlog::shutdown();  // also joins the async pool thread
  g_async_ready = false;
  g_file_sink_nonblocking = false;
  g_registry.clear();
  g_console_sink.reset();
  g_file_sink.reset();
  g_early_sink.reset();
  g_extra_sinks.clear();
  g_initialized = false;
  g_early_initialized = false;
}

void FlushLogging() {
  std::lock_guard lock(g_mutex);
  for (auto& entry : g_registry)
    if (entry.logger)
      entry.logger->flush();
  // The non-blocking sink's flush() only wakes its writer; an explicit flush (orderly exit) must leave
  // everything in the file, so drain it from this thread.
  if (g_file_sink_nonblocking)
    log_nb::DrainNonblockingFileSink();
}

LogCategoryId RegisterLogCategory(const char* name) {
  std::lock_guard lock(g_mutex);

  // Check for duplicates
  for (size_t i = 0; i < g_registry.size(); ++i) {
    if (g_registry[i].name == name) {
      return LogCategoryId{static_cast<uint16_t>(i)};
    }
  }

  uint16_t id = static_cast<uint16_t>(g_registry.size());
  LogCategoryEntry entry;
  entry.name = name;
  if (g_initialized || g_early_initialized) {
    entry.logger = CreateCategoryLogger(name);
  }
  g_registry.push_back(std::move(entry));
  return LogCategoryId{id};
}

LogCategoryId RegisterLogSubcategory(const char* name, LogCategoryId parent) {
  std::lock_guard lock(g_mutex);

  std::string parent_name;
  if (parent.id < g_registry.size())
    parent_name = g_registry[parent.id].name;
  std::string full_name = parent_name + "." + name;

  for (size_t i = 0; i < g_registry.size(); ++i) {
    if (g_registry[i].name == full_name)
      return LogCategoryId{static_cast<uint16_t>(i)};
  }

  uint16_t id = static_cast<uint16_t>(g_registry.size());
  LogCategoryEntry entry;
  entry.name = full_name;
  entry.parent = parent;
  if (g_initialized || g_early_initialized) {
    entry.logger = CreateCategoryLogger(full_name);
    if (g_config.category_levels.count(full_name))
      entry.has_explicit_level = true;
  }
  g_registry.push_back(std::move(entry));
  return LogCategoryId{id};
}

std::optional<LogCategoryId> FindCategory(const std::string& name) {
  std::lock_guard lock(g_mutex);
  for (size_t i = 0; i < g_registry.size(); ++i) {
    if (g_registry[i].name == name) {
      return LogCategoryId{static_cast<uint16_t>(i)};
    }
  }
  return std::nullopt;
}

std::span<const LogCategoryEntry> GetAllCategories() {
  // No lock: only safe to call from main thread or after init.
  return {g_registry.data(), g_registry.size()};
}

spdlog::logger* GetLoggerRaw(LogCategoryId category) {
  if (!g_initialized && !g_early_initialized)
    InitLoggingEarly();
  if (category.id < g_registry.size()) {
    return g_registry[category.id].logger.get();
  }
  return nullptr;
}

std::shared_ptr<spdlog::logger> GetLogger(LogCategoryId category) {
  if (!g_initialized && !g_early_initialized)
    InitLoggingEarly();
  if (category.id < g_registry.size()) {
    return g_registry[category.id].logger;
  }
  return nullptr;
}

std::shared_ptr<spdlog::logger> GetLogger() {
  return GetLogger(rex::log::core());
}

void SetCategoryLevel(LogCategoryId category, spdlog::level::level_enum level) {
  if (category.id < g_registry.size()) {
    if (auto& logger = g_registry[category.id].logger) {
      logger->set_level(level);
    }
  }
}

void SetAllLevels(spdlog::level::level_enum level) {
  for (auto& entry : g_registry) {
    if (entry.logger)
      entry.logger->set_level(level);
  }
}

void SetRootLevel(LogCategoryId root, spdlog::level::level_enum level) {
  SetCategoryLevel(root, level);
  for (auto& entry : g_registry) {
    if (entry.parent.has_value() && entry.parent->id == root.id && !entry.has_explicit_level &&
        entry.logger)
      entry.logger->set_level(level);
  }
}

void RegisterLogLevelCallback() {
  rex::cvar::RegisterChangeCallback("log_level", [](std::string_view, std::string_view value) {
    if (auto level = ParseLogLevel(std::string(value))) {
      for (size_t i = 0; i < g_registry.size(); ++i) {
        auto& entry = g_registry[i];
        if (!entry.parent.has_value() && entry.logger && !entry.has_explicit_level)
          SetRootLevel(LogCategoryId{static_cast<uint16_t>(i)}, *level);
      }
    }
  });
}

void AddSink(spdlog::sink_ptr sink) {
  std::lock_guard lock(g_mutex);
  g_extra_sinks.push_back(sink);
  for (auto& entry : g_registry) {
    if (entry.logger)
      entry.logger->sinks().push_back(sink);
  }
}

void AddSink(LogCategoryId category, spdlog::sink_ptr sink) {
  std::lock_guard lock(g_mutex);
  if (category.id < g_registry.size()) {
    if (auto& logger = g_registry[category.id].logger) {
      logger->sinks().push_back(sink);
    }
  }
}

void RemoveSink(spdlog::sink_ptr sink) {
  std::lock_guard lock(g_mutex);
  std::erase(g_extra_sinks, sink);
  for (auto& entry : g_registry) {
    if (entry.logger)
      std::erase(entry.logger->sinks(), sink);
  }
}

void RemoveSink(LogCategoryId category, spdlog::sink_ptr sink) {
  std::lock_guard lock(g_mutex);
  if (category.id < g_registry.size()) {
    if (auto& logger = g_registry[category.id].logger) {
      std::erase(logger->sinks(), sink);
    }
  }
}

void ReplaceConsoleSink(spdlog::sink_ptr sink) {
  std::lock_guard lock(g_mutex);
  for (auto& entry : g_registry) {
    if (!entry.logger)
      continue;
    auto& sinks = entry.logger->sinks();
    if (g_console_sink)
      std::erase(sinks, g_console_sink);
    if (sink)
      sinks.push_back(sink);
  }
  g_console_sink = sink;
}

void SetConsolePattern(const std::string& pattern) {
  if (g_console_sink)
    g_console_sink->set_pattern(pattern);
}

void SetFilePattern(const std::string& pattern) {
  if (g_file_sink)
    g_file_sink->set_pattern(pattern);
}

// ==========================================================================
// CLI Helpers
// ==========================================================================

std::optional<spdlog::level::level_enum> ParseLogLevel(const std::string& level_str) {
  static const std::unordered_map<std::string, spdlog::level::level_enum> level_map = {
      {"trace", spdlog::level::trace},  {"debug", spdlog::level::debug},
      {"info", spdlog::level::info},    {"warn", spdlog::level::warn},
      {"warning", spdlog::level::warn}, {"error", spdlog::level::err},
      {"err", spdlog::level::err},      {"critical", spdlog::level::critical},
      {"off", spdlog::level::off},
  };

  std::string lower = level_str;
  std::transform(lower.begin(), lower.end(), lower.begin(),
                 [](unsigned char c) { return std::tolower(c); });

  auto it = level_map.find(lower);
  if (it != level_map.end())
    return it->second;
  return std::nullopt;
}

spdlog::level::level_enum ParseLogLevelOr(const std::string& level_str,
                                          spdlog::level::level_enum default_level) {
  return ParseLogLevel(level_str).value_or(default_level);
}

LogConfig BuildLogConfig(const char* log_file, const std::string& cli_level,
                         const std::map<std::string, std::string>& category_levels) {
  LogConfig config;
  config.log_file = log_file;

  // Build-type default
  config.default_level = kDefaultLogLevel;

  // Environment variable
  if (auto env_level = rex::platform::env::get("REX_LOG_LEVEL")) {
    if (auto level = ParseLogLevel(*env_level))
      config.default_level = *level;
  } else if (auto env_level2 = rex::platform::env::get("SPDLOG_LEVEL")) {
    if (auto level = ParseLogLevel(*env_level2))
      config.default_level = *level;
  }

  // CLI global level overrides environment
  if (!cli_level.empty()) {
    if (auto level = ParseLogLevel(cli_level))
      config.default_level = *level;
  }

  // Per-category CLI levels (string-keyed)
  for (const auto& [cat_name, level_str] : category_levels) {
    if (level_str.empty())
      continue;
    if (auto level = ParseLogLevel(level_str)) {
      config.category_levels[cat_name] = *level;
    }
  }

  return config;
}

std::map<std::string, std::string> ParseCategoryLevelsFromConfig(
    const std::filesystem::path& config_path) {
  std::map<std::string, std::string> result;
  if (!std::filesystem::exists(config_path))
    return result;

  try {
    auto config = toml::parse_file(config_path.string());
    auto* log_table = config["log"].as_table();
    if (!log_table)
      return result;
    auto* levels_table = (*log_table)["levels"].as_table();
    if (!levels_table)
      return result;

    for (const auto& [key, value] : *levels_table) {
      if (value.is_string())
        result[std::string(key)] = value.as_string()->get();
    }
  } catch (const toml::parse_error&) {}

  return result;
}

}  // namespace rex
