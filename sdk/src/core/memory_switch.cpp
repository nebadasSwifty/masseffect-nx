/**
 * @file        rex/core/memory_switch.cpp
 * @brief       SDK memory API (rex::memory) on top of the Horizon guest memory core
 *
 * This is a thin adapter. All the real work (reservation, commit, mirrors,
 * protection by unmapping) is in guest_memory_switch.cpp, which was tested on
 * the console on its own. See that file for the reasons behind the design.
 *
 * Who uses this API
 *
 * Measured with grep over the SDK: only xmemory.cpp (the guest heaps) and one
 * QueryProtect from the MMIO handler. Every address that arrives falls inside
 * the guest window. Anything outside it is handled separately and with a
 * warning, instead of pretending that it works.
 *
 * Three differences from POSIX worth knowing
 *
 * 1. There are no arbitrary fixed addresses. Horizon chooses where the window
 *    goes; xmemory.cpp asks for the base with GetFileMappingBase() instead of
 *    trying 1<<32, 1<<33... as it does on Linux.
 *
 * 2. Read-only does not exist. A page in kReadOnly is left unmapped, so its
 *    reads fault too and the exception handler emulates them. That is the price
 *    of not being able to change permissions on the window (ProcessMem lacks
 *    PermChangeAllowed; measured).
 *
 * 3. Freeing does not return memory to the system. Decommit and Release only
 *    remove access in that view. The backing stays until the mapping is closed.
 *    The same happens on Linux, where the heap lives in shared memory and
 *    madvise(DONTNEED) on a shared mapping does not release the pages. And it is
 *    required: the same backing is mirrored in other views, and releasing it
 *    from one would take it away from all of them.
 */

#include <rex/platform.h>

#if REX_PLATFORM_SWITCH

#include <cstring>
#include <chrono>
#include <filesystem>
#include <thread>

#include <malloc.h>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/memory/utils.h>

#include "guest_memory_switch.h"

/*
 * Guest window page size. See docs/platform-notes.md, "Guest memory page size", and the comment
 * above kWindowAlign in guest_memory_switch.cpp.
 */
REXCVAR_DEFINE_INT32(guest_memory_large_pages, 0, "Memory",
                     "Switch: map the guest window so the kernel can use 2 MB blocks instead of 4 KB "
                     "pages. 0 = off, 1 = 2 MB-aligned window (all views but 0xE0000000), 2 = as 1 but "
                     "0xE0000000 is the 2 MB view and 0xA0000000/0xC0000000/raw physical are not")
    .range(0, 2)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_INT32(guest_memory_tlb_benchmark, 0, "Memory",
                     "Switch: at startup, time random dependent loads over this many MB (0 = off) "
                     "through 2 MB, 64 KB and 4 KB page mappings and log ns/load (a few seconds)")
    .range(0, 1024)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_INT32(guest_memory_tlb_benchmark_loads, 2000000, "Memory",
                     "Switch: loads per timed run of guest_memory_tlb_benchmark")
    .range(100000, 100000000)
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

#if defined(__SWITCH2__)
REXCVAR_DEFINE_BOOL(switch2_mirror_watch, false, "Memory",
                    "Switch 2 diagnostics: leave the mirror ranges of the guest window open and log every page of "
                    "them that something writes (an access that was not folded; docs/switch2.md)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
#endif

namespace rex::memory {

namespace {

constexpr size_t kPage = 0x1000;

/* ReXGlue creates a single mapping: the guest memory one. */
constexpr FileMappingHandle kSwitchMapping = 1;

constexpr size_t AlignUp(size_t v) { return (v + kPage - 1) & ~(kPage - 1); }

RexGmAccess ToGm(PageAccess a) {
  switch (a) {
    case PageAccess::kNoAccess:
      return REX_GM_NONE;
    case PageAccess::kReadOnly:
    case PageAccess::kExecuteReadOnly:
      return REX_GM_READ;
    case PageAccess::kReadWrite:
    case PageAccess::kExecuteReadWrite:
      return REX_GM_WRITE;
  }
  return REX_GM_NONE;
}

PageAccess FromGm(RexGmAccess a) {
  switch (a) {
    case REX_GM_NONE:
      return PageAccess::kNoAccess;
    case REX_GM_READ:
      return PageAccess::kReadOnly;
    case REX_GM_WRITE:
      return PageAccess::kReadWrite;
  }
  return PageAccess::kNoAccess;
}

bool InWindow(void* p, size_t len) {
  const uint8_t* base = RexGmBase();
  if (!base || !p) return false;
  const uintptr_t a = reinterpret_cast<uintptr_t>(p);
  const uintptr_t b = reinterpret_cast<uintptr_t>(base);
  return a >= b && a + len <= b + RexGmSize();
}

}  // namespace

size_t page_size() {
  return kPage;
}

size_t allocation_granularity() {
  return kPage;
}

bool IsWritableExecutableMemorySupported() {
  // ReXGlue is static recompilation: it does not generate code at run time, so it
  // does not need pages that are writable and executable at once. And a Horizon
  // homebrew cannot have them without the code memory dance. Same as macOS.
  return false;
}

/// Base where the guest window ended up. Only exists on Switch: on the other
/// platforms xmemory.cpp picks the address and the system honors it.
void* GetFileMappingBase(FileMappingHandle handle) {
  return handle == kSwitchMapping ? RexGmBase() : nullptr;
}

void* AllocFixed(void* base_address, size_t length, AllocationType allocation_type,
                 PageAccess access) {
  if (length == 0) {
    return nullptr;
  }

  if (!base_address) {
    // No fixed address: ordinary host memory. No use in the SDK asks for it today
    // (measured), but the API allows it and it is trivial to provide.
    const size_t len = AlignUp(length);
    void* p = memalign(kPage, len);
    if (p) {
      std::memset(p, 0, len);
    }
    return p;
  }

  if (!InWindow(base_address, length)) {
    REXLOG_ERROR("AllocFixed on Switch outside the guest window: 0x{:016X} (0x{:X} bytes). "
                 "Horizon does not allow fixing arbitrary addresses.",
                 reinterpret_cast<uintptr_t>(base_address), length);
    return nullptr;
  }

  if (allocation_type == AllocationType::kReserve) {
    // The whole window was already reserved when the mapping was created. Reserving
    // is a no-op; accessing before committing will fault, just like PROT_NONE on Linux.
    return base_address;
  }

  size_t offset = 0;
  if (!RexGmWindowToOffset(reinterpret_cast<uint64_t>(base_address), &offset)) {
    REXLOG_ERROR("AllocFixed: 0x{:016X} does not belong to any guest view",
                 reinterpret_cast<uintptr_t>(base_address));
    return nullptr;
  }

  if (!RexGmCommit(offset, length, ToGm(access))) {
    // This is the message that fires if Horizon's mapping ceiling is hit, so it
    // carries everything needed to tell which of the three ran out.
    // The real ceiling is the process limit on mappable memory
    // (LimitableResource_Memory): each chunk is mapped once for the shadow and
    // once more per 360 view. The limit figures come from the profiler
    // (switch_perf.cpp); switch.h cannot be included here without clashing with
    // the SDK types.
    REXLOG_ERROR("AllocFixed: could not commit 0x{:X} bytes at 0x{:016X}. Failure 0x{:08X}; "
                 "backing {} MB in {} chunks, mapped {} MB counting mirrors.",
                 length, reinterpret_cast<uintptr_t>(base_address), RexGmLastResult(),
                 RexGmCommittedBytes() >> 20, RexGmChunkCount(),
                 RexGmMappedBytes() >> 20);
    return nullptr;
  }

  // The core always commits memory as accessible and keeps any existing protection;
  // the requested permission is applied on top. In the common case (read-write on
  // an unprotected range) this returns immediately.
  if (!RexGmProtect(static_cast<uint8_t*>(base_address), length, ToGm(access), nullptr)) {
    REXLOG_ERROR("AllocFixed: committed but the permission could not be applied at 0x{:016X} "
                 "(failure 0x{:08X})",
                 reinterpret_cast<uintptr_t>(base_address), RexGmLastResult());
    return nullptr;
  }
  return base_address;
}

bool DeallocFixed(void* base_address, size_t length, DeallocationType deallocation_type) {
  if (!base_address) {
    return false;
  }

  if (!InWindow(base_address, length ? length : 1)) {
    // Host memory requested with AllocFixed(nullptr, ...).
    if (deallocation_type == DeallocationType::kRelease) {
      free(base_address);
    }
    return true;
  }

  // Linux does munmap(base, 0) when length is 0, which fails. This mimics it,
  // because the Linux build is the reference known to work.
  if (length == 0) {
    return false;
  }

  // Both Decommit and Release only remove access in this view. See the file
  // header: releasing the backing would remove it from every mirror.
  switch (deallocation_type) {
    case DeallocationType::kDecommit:
    case DeallocationType::kRelease:
      return RexGmProtect(static_cast<uint8_t*>(base_address), length, REX_GM_NONE, nullptr);
    default:
      return false;
  }
}

bool Protect(void* base_address, size_t length, PageAccess access, PageAccess* out_old_access) {
  if (out_old_access) {
    *out_old_access = PageAccess::kNoAccess;
  }
  if (!InWindow(base_address, length)) {
    REXLOG_ERROR("Protect on Switch outside the guest window: 0x{:016X} (0x{:X} bytes)",
                 reinterpret_cast<uintptr_t>(base_address), length);
    return false;
  }

  RexGmAccess old = REX_GM_NONE;
  const bool ok = RexGmProtect(static_cast<uint8_t*>(base_address), length, ToGm(access), &old);
  if (out_old_access) {
    *out_old_access = FromGm(old);
  }
  if (!ok) {
    REXLOG_ERROR("Protect: failure 0x{:08X} at 0x{:016X} (0x{:X} bytes)", RexGmLastResult(),
                 reinterpret_cast<uintptr_t>(base_address), length);
  }
  return ok;
}

bool QueryProtect(void* base_address, size_t& length, PageAccess& access_out) {
  access_out = PageAccess::kNoAccess;
  if (!InWindow(base_address, 1)) {
    length = 0;
    return false;
  }

  // The input length is used as the walk limit. The only caller (MMIO) passes one
  // page and only looks at the permission.
  size_t len = length;
  RexGmAccess a = REX_GM_NONE;
  if (!RexGmQueryProtect(static_cast<uint8_t*>(base_address), &len, &a)) {
    length = 0;
    return false;
  }
  length = len;
  access_out = FromGm(a);
  return true;
}

FileMappingHandle CreateFileMappingHandle(const std::filesystem::path& path, size_t length,
                                          PageAccess access, bool commit) {
  (void)path;
  (void)access;
  (void)commit;
  // Horizon has no named shared memory and no sparse memory. The "file" is the
  // window of the guest memory core, and it is reserved here, empty. Real memory
  // arrives with AllocFixed(kCommit).
  if (!RexGmBase()) {
    RexGmConfigure(REXCVAR_GET(guest_memory_large_pages));
#if defined(__SWITCH2__)
    RexGmSwitch2SetMirrorWatch(REXCVAR_GET(switch2_mirror_watch) ? 1 : 0);
#endif
    if (!RexGmInit(AlignUp(length))) {
      REXLOG_ERROR("Could not reserve the guest window of 0x{:X} bytes. "
                   "Title takeover is required: in applet mode there is no room.",
                   length);
      return kFileMappingHandleInvalid;
    }
    REXLOG_INFO("Guest window: base 0x{:016X} (0x{:X} past a 2 MB boundary), large pages mode {}",
                reinterpret_cast<uintptr_t>(RexGmBase()),
                reinterpret_cast<uintptr_t>(RexGmBase()) & 0x1FFFFF, RexGmLargePagesMode());
    {
      char layout[512];
      RexGmLayoutSummary(layout, sizeof layout);
      REXLOG_INFO("Guest window layout: {}", layout);
    }
#if defined(__SWITCH2__)
    if (REXCVAR_GET(switch2_mirror_watch)) {
      // Every second: the mirror pages something wrote since the last look (an unfolded write), with their bytes.
      // std::thread::detach is not implemented on Horizon (system_error ENOSYS): the thread is kept, never joined.
      static std::thread* watcher = new std::thread([]() {
        REXLOG_WARN("[mirror watch] on: mirror ranges open, scanned every second");
        for (unsigned round = 0;; round++) {
          std::this_thread::sleep_for(std::chrono::seconds(1));
          const size_t dirty = RexGmSwitch2ScanMirrors(
              [](uint32_t guest, const uint8_t* b) {
                REXLOG_WARN("[mirror watch] written: guest {:08X}: {:02X}{:02X}{:02X}{:02X} {:02X}{:02X}{:02X}{:02X} "
                            "{:02X}{:02X}{:02X}{:02X} {:02X}{:02X}{:02X}{:02X}",
                            guest, b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12],
                            b[13], b[14], b[15]);
              },
              64);
          if (dirty && round % 10 == 0) REXLOG_WARN("[mirror watch] {} dirty mirror pages", dirty);
        }
      });
      (void)watcher;
    }
#endif
    if (REXCVAR_GET(guest_memory_tlb_benchmark) > 0) {
      RexGmTlbBenchmark(size_t(REXCVAR_GET(guest_memory_tlb_benchmark)) << 20,
                        size_t(REXCVAR_GET(guest_memory_tlb_benchmark_loads)),
                        [](const char* line) { REXLOG_INFO("{}", line); });
    }
  }
  return kSwitchMapping;
}

void CloseFileMappingHandle(FileMappingHandle handle, const std::filesystem::path& path) {
  (void)path;
  if (handle == kSwitchMapping) {
    RexGmShutdown();
  }
}

void* MapFileView(FileMappingHandle handle, void* base_address, size_t length, PageAccess access,
                  size_t file_offset) {
  (void)access;
  if (handle != kSwitchMapping || !base_address || (file_offset % kPage) != 0) {
    return nullptr;
  }
  if (!InWindow(base_address, length)) {
    return nullptr;
  }
  if (!RexGmAddView(static_cast<uint8_t*>(base_address), file_offset, length)) {
    REXLOG_ERROR("MapFileView: could not register the view 0x{:016X} (0x{:X} bytes from 0x{:X}); "
                 "failure 0x{:08X}",
                 reinterpret_cast<uintptr_t>(base_address), length, file_offset,
                 RexGmLastResult());
    return nullptr;
  }
  return base_address;
}

bool UnmapFileView(FileMappingHandle handle, void* base_address, size_t length) {
  (void)base_address;
  (void)length;
  // The core does not remove individual views: they are all removed together when
  // the mapping is closed. xmemory.cpp only tears down views when it is destroyed,
  // right before CloseFileMappingHandle, so the result is the same.
  return handle == kSwitchMapping;
}

}  // namespace rex::memory

#endif  // REX_PLATFORM_SWITCH
