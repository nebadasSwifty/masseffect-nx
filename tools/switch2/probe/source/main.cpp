// SPDX-License-Identifier: GPL-3.0-or-later
// masseffect-nx Switch 2 probe (docs/switch2.md): checks on the console what the port needs before the port itself is
// built for it. Writes sdmc:/switch/masseffect-switch2-probe.log (one flushed line at a time, so a crash still leaves
// everything up to it) and shows the same lines on screen.
//
//   1. system: firmware, applet type, memory, address space regions, own process handle, syscall hints
//   2. cores: which cores accept a thread, the process core mask
//   3. guest memory: the port's guest_memory_switch.cpp, with the same 4.5 GB window and views as the runtime, and
//      aliasing checks through the views
//   4. Vulkan: device, driver, extensions, features, the formats the renderer uses, limits, memory
//   5. gyro: six-axis readings while the console is turned (3 s)
//   6. exceptions: whether a data abort reaches the handler (last, the probe ends there)
// and between 1 and 3 the heap window of the Switch 2 guest memory plan (one block, mirrors folded).
#include <switch.h>
#define VK_USE_PLATFORM_VI_NN 1
#include <vulkan/vulkan.h>

#include <cinttypes>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>

#include "../../../../sdk/src/core/guest_memory_switch.h"
#include <malloc.h>
#include <switch2/memory/heap.h>

// The port's heap (sdk/src/ui/runtime_switch.cpp): 1 GB, the rest left to the kernel for the guest memory mappings.
extern "C" size_t __nx_heap_size;
size_t __nx_heap_size = 1024ull * 1024 * 1024;
// The port runs as an application (title takeover); so does the probe.
extern "C" u32 __nx_applet_type;
u32 __nx_applet_type = AppletType_Application;

static FILE* g_log;
static PrintConsole* g_con;

static void Log(const char* fmt, ...) {
  char line[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  if (g_log) {
    fputs(line, g_log);
    fputc('\n', g_log);
    fflush(g_log);
  }
  if (g_con) {
    printf("%s\n", line);
    consoleUpdate(g_con);
  }
}

// ---- 1. system ------------------------------------------------------------------------------------------------------
static void Info(const char* name, u32 id) {
  u64 v = 0;
  const Result rc = svcGetInfo(&v, id, CUR_PROCESS_HANDLE, 0);
  if (R_SUCCEEDED(rc))
    Log("  %-22s 0x%016" PRIx64 " (%" PRIu64 " MB)", name, v, v >> 20);
  else
    Log("  %-22s failed 0x%X", name, rc);
}

static void SystemInfo() {
  Log("== system");
  const u32 v = hosversionGet();
  Log("  firmware %u.%u.%u, applet type %d, own process handle %s", HOSVER_MAJOR(v), HOSVER_MINOR(v), HOSVER_MICRO(v),
      int(appletGetAppletType()), envGetOwnProcessHandle() != INVALID_HANDLE ? "given by the loader" : "none");
  Info("TotalMemorySize", InfoType_TotalMemorySize);
  Info("UsedMemorySize", InfoType_UsedMemorySize);
  Info("HeapRegionAddress", InfoType_HeapRegionAddress);
  Info("HeapRegionSize", InfoType_HeapRegionSize);
  Info("AliasRegionAddress", InfoType_AliasRegionAddress);
  Info("AliasRegionSize", InfoType_AliasRegionSize);
  Info("AslrRegionAddress", InfoType_AslrRegionAddress);
  Info("AslrRegionSize", InfoType_AslrRegionSize);
  Info("StackRegionSize", InfoType_StackRegionSize);
  Info("CoreMask", InfoType_CoreMask);
  Info("PriorityMask", InfoType_PriorityMask);
  // The kernel calls the guest memory core and the exception handler use (svc ids from libnx's svc.h).
  static const struct {
    unsigned id;
    const char* name;
  } kSvcs[] = {{0x01, "SetHeapSize"},          {0x2C, "MapPhysicalMemory"},     {0x54, "QueryPhysicalAddress"},
               {0x73, "SetProcessMemoryPerm"}, {0x74, "MapProcessMemory"},      {0x75, "UnmapProcessMemory"},
               {0x77, "MapProcessCodeMemory"}, {0x78, "UnmapProcessCodeMemory"}, {0x40, "CreateSession"},
               {0x43, "ReplyAndReceive"}};
  char line[256] = "  syscalls hinted:";
  for (const auto& s : kSvcs) {
    char part[48];
    snprintf(part, sizeof part, " %s=%s", s.name, envIsSyscallHinted(s.id) ? "y" : "n");
    strncat(line, part, sizeof line - strlen(line) - 1);
    if (strlen(line) > 100) {
      Log("%s", line);
      strcpy(line, "                   ");
    }
  }
  Log("%s", line);
  // Every syscall the loader allows: a syscall outside this set kills the process.
  strcpy(line, "  all hinted:");
  for (unsigned id = 0; id < 0xC0; id++) {
    if (!envIsSyscallHinted(id)) continue;
    char part[8];
    snprintf(part, sizeof part, " %02X", id);
    strcat(line, part);
    if (strlen(line) > 110) {
      Log("%s", line);
      strcpy(line, "             ");
    }
  }
  Log("%s", line);
}

// ---- 2b. heap window -------------------------------------------------------------------------------------------------
// The Switch 2 guest memory plan (docs/switch2.md): one block of the heap holds the guest window, the 360's mirror
// views folded into one copy, so it needs 0x90000000 + 0x20001000 bytes (virtual and xex ranges, then physical).
static uint8_t* g_window;
static constexpr size_t kWindow = 0x90000000ull + 0x20001000ull;
static size_t g_override_size;

// memalign of the whole window failed (fourth run, 2026-12-10, 8845 MB free), so the window is cut off the front of
// the loader's heap before malloc sees it, the way the port's own __libnx_initheap (app/src/me_packaged.cpp) already
// adjusts that heap. malloc gets the rest.
extern "C" char* fake_heap_start;
extern "C" char* fake_heap_end;
extern "C" void __libnx_initheap(void) {
  uintptr_t addr = 0;
  size_t size = 0;
  if (envHasHeapOverride()) {
    addr = reinterpret_cast<uintptr_t>(envGetHeapOverrideAddr());
    size = envGetHeapOverrideSize();
  } else {
    void* a = nullptr;
    size = 0x100000000ull;
    if (R_FAILED(svcSetHeapSize(&a, size))) diagAbortWithResult(MAKERESULT(Module_Libnx, LibnxError_HeapAllocFailed));
    addr = reinterpret_cast<uintptr_t>(a);
  }
  g_override_size = size;
  const uintptr_t win = (addr + 0x1FFFFF) & ~uintptr_t(0x1FFFFF);
  const uintptr_t rest = (win + kWindow + 0xFFFF) & ~uintptr_t(0xFFFF);
  if (rest + 0x40000000ull <= addr + size) {  // keep at least 1 GB for malloc
    const uintptr_t end = addr + size;
    g_window = reinterpret_cast<uint8_t*>(win);
    addr = rest;
    size = end - rest;
  }
  fake_heap_start = reinterpret_cast<char*>(addr);
  fake_heap_end = reinterpret_cast<char*>(addr) + size;
}

static void HeapWindow() {
  Log("== heap window (%zu MB cut off the front of the heap)", kWindow >> 20);
  Log("  loader heap %zu MB; malloc heap: total %llu MB, free %llu MB", g_override_size >> 20,
      (unsigned long long)(heapGetTotalSize() >> 20), (unsigned long long)(heapGetFreeSize() >> 20));
  if (!g_window) {
    Log("  no window (heap too small)");
    return;
  }
  Log("  window at %p", g_window);
  // What malloc itself can hand out in one piece, for the record.
  static const size_t kSizesMb[] = {256, 1024, 2048};
  for (size_t mb : kSizesMb) {
    void* p = malloc(mb << 20);
    Log("  malloc(%zu MB): %s", mb, p ? "ok" : "FAILED");
    free(p);
  }
  // Touch both ends and the physical range, then time zeroing 256 MB (what a commit costs in this scheme).
  g_window[0] = 1;
  g_window[0x8FFFFFFF] = 2;
  g_window[0x90000000] = 3;
  g_window[kWindow - 1] = 4;
  Log("  ends ok");
  const u64 t2 = armGetSystemTick();
  memset(g_window + 0x40000000, 0, 0x10000000);
  const u64 t3 = armGetSystemTick();
  Log("  zeroing 256 MB: %.1f ms", armTicksToNs(t3 - t2) / 1e6);
  MemoryInfo mi;
  u32 pi;
  if (R_SUCCEEDED(svcQueryMemory(&mi, &pi, reinterpret_cast<u64>(g_window + 0x1000))))
    Log("  svcQueryMemory: type 0x%X attr 0x%X perm 0x%X, region %llx+%llx", mi.type, mi.attr, mi.perm,
        (unsigned long long)mi.addr, (unsigned long long)mi.size);
  // Write watching needs page protection: svcSetMemoryPermission (0x02) on heap pages.
  if (envIsSyscallHinted(0x02)) {
    Result rc = svcSetMemoryPermission(g_window + 0x10000, 0x1000, Perm_R);
    Log("  svcSetMemoryPermission(R) on a heap page: 0x%X", rc);
    if (R_SUCCEEDED(rc)) {
      volatile uint8_t v = g_window[0x10000];
      (void)v;
      rc = svcSetMemoryPermission(g_window + 0x10000, 0x1000, Perm_Rw);
      Log("  read through R ok; back to RW: 0x%X", rc);
    }
  } else {
    Log("  svcSetMemoryPermission not allowed");
  }
}

// ---- 6. exceptions (last: the probe ends here) ----------------------------------------------------------------------
// The port catches MMIO accesses and watched-page writes as data aborts (sdk/src/core/exception_handler_switch.cpp,
// through __libnx_exception_entry and svcReturnFromException). This only checks that an abort reaches the handler.
extern "C" {
alignas(16) u8 __nx_exception_stack[0x8000];
u64 __nx_exception_stack_size = sizeof(__nx_exception_stack);
void __libnx_exception_handler(ThreadExceptionDump* ctx) {
  // File only: nothing that draws or takes the console's locks.
  if (g_log) {
    fprintf(g_log, "  HANDLER REACHED: error_desc 0x%X, far 0x%llx, pc 0x%llx\n", ctx->error_desc,
            (unsigned long long)ctx->far.x, (unsigned long long)ctx->pc.x);
    fclose(g_log);
    g_log = nullptr;
  }
}
}

static void ExceptionTest() {
  Log("== exception test: reading an unmapped address");
  Log("  ReturnFromException hinted: %s", envIsSyscallHinted(0x28) ? "y" : "n");
  volatile u32* bad = reinterpret_cast<volatile u32*>(0x10);
  const u32 v = *bad;
  Log("  NO FAULT (read 0x%X)", v);
}

// ---- 2. cores -------------------------------------------------------------------------------------------------------
static void CoreThread(void* arg) {
  *static_cast<volatile int*>(arg) = int(svcGetCurrentProcessorNumber());
}

static void Cores() {
  Log("== cores");
  for (int core = 0; core < 8; core++) {
    volatile int ran_on = -1;
    Thread t;
    Result rc = threadCreate(&t, CoreThread, const_cast<int*>(&ran_on), nullptr, 0x10000, 0x2C, core);
    if (R_SUCCEEDED(rc)) {
      rc = threadStart(&t);
      if (R_SUCCEEDED(rc)) threadWaitForExit(&t);
      threadClose(&t);
    }
    Log("  core %d: %s 0x%X, ran on %d", core, R_SUCCEEDED(rc) ? "ok" : "refused", rc, int(ran_on));
  }
  Log("  main thread on core %d", int(svcGetCurrentProcessorNumber()));
}

// ---- 3. guest memory ------------------------------------------------------------------------------------------------
static void GuestMemory() {
  Log("== guest memory (the port's guest_memory_switch.cpp)");
  // sdk/src/system/xmemory.cpp: mapping 0x120000000 + the allocation granularity (4 KB), and map_info[].
  constexpr size_t kMapping = 0x120000000ull + 0x1000;
  struct View {
    uint64_t start, end, target;
  };
  static const View kViews[] = {
      {0x00000000, 0x3FFFFFFF, 0x000000000ull},   {0x40000000, 0x7EFFFFFF, 0x040000000ull},
      {0x7F000000, 0x7FFFFFFF, 0x100000000ull},   {0x80000000, 0x8FFFFFFF, 0x080000000ull},
      {0x90000000, 0x9FFFFFFF, 0x080000000ull},   {0xA0000000, 0xBFFFFFFF, 0x100000000ull},
      {0xC0000000, 0xDFFFFFFF, 0x100000000ull},   {0xE0000000, 0xFFFFFFFF, 0x100001000ull},
      {0x100000000, 0x11FFFFFFF, 0x100000000ull},
  };
  // The commit path calls svcMapProcessCodeMemory, svcSetProcessMemoryPermission and svcMapProcessMemory. A syscall
  // outside the process's permissions kills it, so the test only runs where the loader says they are allowed
  // (first probe run on a Switch 2 with kaiHEN, 2026-12-10: they are not, and the probe died in the first commit).
  if (!envIsSyscallHinted(0x77) || !envIsSyscallHinted(0x73) || !envIsSyscallHinted(0x74)) {
    Log("  SKIPPED: MapProcessCodeMemory/SetProcessMemoryPermission/MapProcessMemory not allowed for this process");
    return;
  }
  RexGmConfigure(0);  // guest_memory_large_pages = 0, the shipped default
  Log("  RexGmInit(0x%zX) ...", kMapping);
  uint8_t* base = RexGmInit(kMapping);
  if (!base) {
    Log("  RexGmInit FAILED, last result 0x%X", RexGmLastResult());
    return;
  }
  Log("  window at %p, protection mode %d", base, RexGmProtectionMode());
  for (const View& v : kViews) {
    const bool ok = RexGmAddView(base + v.start, v.target, v.end - v.start + 1);
    if (!ok) {
      Log("  AddView %09" PRIX64 " FAILED, last result 0x%X", v.start, RexGmLastResult());
      return;
    }
  }
  Log("  9 views registered");
  // Commit what the checks touch: virtual offset 0, the 0x80000000 range, the physical range.
  struct C {
    size_t off, len;
  } commits[] = {{0x0, 0x10000}, {0x80000000ull, 0x10000}, {0x100000000ull, 0x10000}};
  for (const C& c : commits) {
    if (!RexGmCommit(c.off, c.len, REX_GM_WRITE)) {
      Log("  Commit 0x%zX FAILED, last result 0x%X", c.off, RexGmLastResult());
      return;
    }
  }
  Log("  commits ok: %zu bytes committed, %zu mapped, %zu chunks", RexGmCommittedBytes(), RexGmMappedBytes(),
      RexGmChunkCount());
  // Aliasing: 0x80000000 and 0x90000000 both show offset 0x80000000; 0xA0000000, 0xC0000000 and 0x100000000 show the
  // physical range at 0x100000000; 0xE0000000 shows it 4 KB further on.
  volatile uint32_t* a = reinterpret_cast<volatile uint32_t*>(base + 0x80000000ull + 0x100);
  volatile uint32_t* b = reinterpret_cast<volatile uint32_t*>(base + 0x90000000ull + 0x100);
  *a = 0x13572468u;
  Log("  0x80000000 -> 0x90000000: %s (read 0x%08X)", *b == 0x13572468u ? "ok" : "MISMATCH", unsigned(*b));
  volatile uint32_t* p = reinterpret_cast<volatile uint32_t*>(base + 0xA0001000ull + 0x40);
  *p = 0xCAFEF00Du;
  const uint32_t c0 = *reinterpret_cast<volatile uint32_t*>(base + 0xC0001000ull + 0x40);
  const uint32_t e0 = *reinterpret_cast<volatile uint32_t*>(base + 0xE0000000ull + 0x40);
  const uint32_t ph = *reinterpret_cast<volatile uint32_t*>(base + 0x100001000ull + 0x40);
  Log("  0xA0001040 -> 0xC0001040 %s, 0xE0000040 %s, 0x100001040 %s", c0 == 0xCAFEF00Du ? "ok" : "MISMATCH",
      e0 == 0xCAFEF00Du ? "ok" : "MISMATCH", ph == 0xCAFEF00Du ? "ok" : "MISMATCH");
  RexGmAccess old = REX_GM_NONE;
  const bool prot = RexGmProtect(base + 0x1000, 0x1000, REX_GM_READ, &old);
  Log("  Protect read-only: %s (old %d)", prot ? "ok" : "FAILED", int(old));
  RexGmProtect(base + 0x1000, 0x1000, REX_GM_WRITE, &old);
  char summary[1024];
  RexGmLayoutSummary(summary, sizeof summary);
  for (char* line = strtok(summary, "\n"); line; line = strtok(nullptr, "\n")) Log("  %s", line);
  Info("UsedMemorySize after", InfoType_UsedMemorySize);
  RexGmShutdown();
  Log("  shut down");
}

// ---- 4. Vulkan ------------------------------------------------------------------------------------------------------
static void Vulkan() {
  Log("== Vulkan");
  const VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "masseffect-switch2-probe", 1, "rexglue",
                                 1, VK_API_VERSION_1_3};
  // The instance extensions the port enables (sdk/src/ui/vulkan/vulkan_instance.cpp).
  static const char* const kInstanceExts[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_NN_VI_SURFACE_EXTENSION_NAME,
                                              VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME};
  const VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app, 0, nullptr, 3,
                                    kInstanceExts};
  VkInstance instance;
  VkResult r = vkCreateInstance(&ici, nullptr, &instance);
  if (r != VK_SUCCESS) {
    Log("  vkCreateInstance failed %d", int(r));
    return;
  }
  uint32_t n = 1;
  VkPhysicalDevice gpu;
  r = vkEnumeratePhysicalDevices(instance, &n, &gpu);
  if (r < 0 || n == 0) {
    Log("  no GPU (%d)", int(r));
    vkDestroyInstance(instance, nullptr);
    return;
  }
  VkPhysicalDeviceDriverProperties driver = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
  VkPhysicalDeviceProperties2 props = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &driver};
  vkGetPhysicalDeviceProperties2(gpu, &props);
  const VkPhysicalDeviceProperties& p = props.properties;
  Log("  %s, API %u.%u.%u, driver %s %s", p.deviceName, VK_API_VERSION_MAJOR(p.apiVersion),
      VK_API_VERSION_MINOR(p.apiVersion), VK_API_VERSION_PATCH(p.apiVersion), driver.driverName, driver.driverInfo);
  const VkPhysicalDeviceLimits& l = p.limits;
  Log("  limits: image2D %u, push constants %u, UBO range %u, sets %u, samplers/stage %u, color attachments %u, "
      "viewports %u, timestamp period %.2f ns",
      l.maxImageDimension2D, l.maxPushConstantsSize, l.maxUniformBufferRange, l.maxBoundDescriptorSets,
      l.maxPerStageDescriptorSamplers, l.maxColorAttachments, l.maxViewports, double(l.timestampPeriod));

  // Extensions, several per line.
  uint32_t ne = 0;
  vkEnumerateDeviceExtensionProperties(gpu, nullptr, &ne, nullptr);
  static VkExtensionProperties exts[512];
  if (ne > 512) ne = 512;
  vkEnumerateDeviceExtensionProperties(gpu, nullptr, &ne, exts);
  Log("  %u device extensions:", ne);
  char line[256] = "   ";
  for (uint32_t i = 0; i < ne; i++) {
    if (strlen(line) + strlen(exts[i].extensionName) + 2 > 118) {
      Log("%s", line);
      strcpy(line, "   ");
    }
    strcat(line, " ");
    strcat(line, exts[i].extensionName);
  }
  Log("%s", line);

  VkPhysicalDeviceFeatures f;
  vkGetPhysicalDeviceFeatures(gpu, &f);
#define FEAT(x) #x, f.x
  const struct {
    const char* name;
    VkBool32 on;
  } feats[] = {{FEAT(geometryShader)},       {FEAT(tessellationShader)},
               {FEAT(independentBlend)},     {FEAT(dualSrcBlend)},
               {FEAT(logicOp)},              {FEAT(fillModeNonSolid)},
               {FEAT(depthClamp)},           {FEAT(depthBiasClamp)},
               {FEAT(depthBounds)},          {FEAT(samplerAnisotropy)},
               {FEAT(textureCompressionBC)}, {FEAT(occlusionQueryPrecise)},
               {FEAT(vertexPipelineStoresAndAtomics)}, {FEAT(fragmentStoresAndAtomics)},
               {FEAT(shaderClipDistance)},   {FEAT(shaderCullDistance)},
               {FEAT(imageCubeArray)},       {FEAT(multiDrawIndirect)},
               {FEAT(fullDrawIndexUint32)},  {FEAT(shaderStorageImageExtendedFormats)},
               {FEAT(sparseBinding)},        {FEAT(robustBufferAccess)}};
#undef FEAT
  strcpy(line, "  features:");
  for (const auto& x : feats) {
    char part[64];
    snprintf(part, sizeof part, " %s=%d", x.name, int(x.on));
    if (strlen(line) + strlen(part) > 118) {
      Log("%s", line);
      strcpy(line, "           ");
    }
    strcat(line, part);
  }
  Log("%s", line);
  VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
  VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &f13};
  VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f12};
  vkGetPhysicalDeviceFeatures2(gpu, &f2);
  Log("  1.2/1.3: dynamicRendering=%d demoteToHelper=%d timelineSemaphore=%d hostQueryReset=%d "
      "shaderFloat16=%d descriptorIndexing=%d",
      int(f13.dynamicRendering), int(f13.shaderDemoteToHelperInvocation), int(f12.timelineSemaphore),
      int(f12.hostQueryReset), int(f12.shaderFloat16), int(f12.descriptorIndexing));

  // The formats the renderer creates (app/src/native, sdk/src/ui/vulkan): optimal-tiling and buffer feature bits.
#define FMT(x) {#x, VK_FORMAT_##x}
  static const struct {
    const char* name;
    VkFormat format;
  } fmts[] = {
      FMT(R8_UNORM), FMT(R8G8_UNORM), FMT(R8G8B8A8_UNORM), FMT(R8G8B8A8_SNORM), FMT(R8G8B8A8_SRGB), FMT(B8G8R8A8_UNORM),
      FMT(R5G6B5_UNORM_PACK16), FMT(B5G6R5_UNORM_PACK16), FMT(R4G4B4A4_UNORM_PACK16), FMT(B4G4R4A4_UNORM_PACK16),
      FMT(A1R5G5B5_UNORM_PACK16), FMT(R5G5B5A1_UNORM_PACK16), FMT(A2B10G10R10_UNORM_PACK32),
      FMT(A2R10G10B10_UNORM_PACK32), FMT(B10G11R11_UFLOAT_PACK32), FMT(R16_UNORM), FMT(R16_SFLOAT), FMT(R16G16_UNORM),
      FMT(R16G16_SNORM), FMT(R16G16_SFLOAT), FMT(R16G16B16A16_UNORM), FMT(R16G16B16A16_SNORM),
      FMT(R16G16B16A16_SFLOAT), FMT(R32_SFLOAT), FMT(R32_UINT), FMT(R32G32_SFLOAT), FMT(R32G32_UINT),
      FMT(R32G32B32A32_SFLOAT), FMT(R32G32B32A32_UINT), FMT(BC1_RGBA_UNORM_BLOCK), FMT(BC2_UNORM_BLOCK),
      FMT(BC3_UNORM_BLOCK), FMT(BC4_UNORM_BLOCK), FMT(BC5_UNORM_BLOCK), FMT(G8B8G8R8_422_UNORM),
      FMT(B8G8R8G8_422_UNORM), FMT(D16_UNORM), FMT(X8_D24_UNORM_PACK32), FMT(D24_UNORM_S8_UINT), FMT(D32_SFLOAT),
      FMT(D32_SFLOAT_S8_UINT), FMT(D16_UNORM_S8_UINT),
  };
#undef FMT
  Log("  formats (optimal tiling features / buffer features, hex; 0 = unsupported):");
  strcpy(line, "   ");
  for (const auto& x : fmts) {
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(gpu, x.format, &fp);
    char part[80];
    snprintf(part, sizeof part, " %s=%X/%X", x.name, unsigned(fp.optimalTilingFeatures),
             unsigned(fp.bufferFeatures));
    if (strlen(line) + strlen(part) > 118) {
      Log("%s", line);
      strcpy(line, "   ");
    }
    strcat(line, part);
  }
  Log("%s", line);

  VkPhysicalDeviceMemoryProperties mp;
  vkGetPhysicalDeviceMemoryProperties(gpu, &mp);
  for (uint32_t i = 0; i < mp.memoryHeapCount; i++)
    Log("  heap %u: %" PRIu64 " MB, flags %X", i, uint64_t(mp.memoryHeaps[i].size >> 20),
        unsigned(mp.memoryHeaps[i].flags));
  for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
    Log("  memory type %u: heap %u, flags %X", i, mp.memoryTypes[i].heapIndex,
        unsigned(mp.memoryTypes[i].propertyFlags));
  uint32_t nq = 0;
  vkGetPhysicalDeviceQueueFamilyProperties(gpu, &nq, nullptr);
  static VkQueueFamilyProperties qf[16];
  if (nq > 16) nq = 16;
  vkGetPhysicalDeviceQueueFamilyProperties(gpu, &nq, qf);
  for (uint32_t i = 0; i < nq; i++)
    Log("  queue family %u: flags %X, %u queues, timestamp bits %u", i, unsigned(qf[i].queueFlags), qf[i].queueCount,
        qf[i].timestampValidBits);
  vkDestroyInstance(instance, nullptr);
}

// ---- 5. gyro --------------------------------------------------------------------------------------------------------
static void Gyro(PadState& pad) {
  Log("== gyro: TURN THE CONSOLE (or the right Joy-Con) for 3 seconds");
  HidSixAxisSensorHandle handheld, fullkey, joy[2];
  hidGetSixAxisSensorHandles(&handheld, 1, HidNpadIdType_Handheld, HidNpadStyleTag_NpadHandheld);
  hidGetSixAxisSensorHandles(&fullkey, 1, HidNpadIdType_No1, HidNpadStyleTag_NpadFullKey);
  hidGetSixAxisSensorHandles(joy, 2, HidNpadIdType_No1, HidNpadStyleTag_NpadJoyDual);
  HidSixAxisSensorHandle all[4] = {handheld, fullkey, joy[0], joy[1]};
  const char* names[4] = {"handheld", "Pro / full key", "Joy-Con L", "Joy-Con R"};
  for (int i = 0; i < 4; i++) {
    const Result rc = hidStartSixAxisSensor(all[i]);
    Log("  start %-15s 0x%X (handle type %u)", names[i], rc, unsigned(all[i].type_value));
  }
  float maxv[4] = {0, 0, 0, 0}, acc[4] = {0, 0, 0, 0};
  u64 first_sn[4] = {0, 0, 0, 0}, last_sn[4] = {0, 0, 0, 0};
  u32 samples[4] = {0, 0, 0, 0};
  u32 styles = 0;
  for (int frame = 0; frame < 180; frame++) {
    padUpdate(&pad);
    styles |= padGetStyleSet(&pad);
    for (int i = 0; i < 4; i++) {
      HidSixAxisSensorState s;
      if (hidGetSixAxisSensorStates(all[i], &s, 1) == 1) {
        if (samples[i]++ == 0) first_sn[i] = s.sampling_number;
        last_sn[i] = s.sampling_number;
        acc[i] = fabsf(s.acceleration.x) + fabsf(s.acceleration.y) + fabsf(s.acceleration.z);
        const float m = fabsf(s.angular_velocity.x) + fabsf(s.angular_velocity.y) + fabsf(s.angular_velocity.z);
        if (m > maxv[i]) maxv[i] = m;
      }
    }
    svcSleepThread(16666667);
  }
  for (auto& h : all) hidStopSixAxisSensor(h);
  Log("  pad styles seen 0x%X", styles);
  for (int i = 0; i < 4; i++)
    Log("  %-15s %u samples, sampling number %llu..%llu, max |angular velocity| %.3f, last |acceleration| %.3f",
        names[i], samples[i], (unsigned long long)first_sn[i], (unsigned long long)last_sn[i], double(maxv[i]),
        double(acc[i]));
}

int main(int, char**) {
  // The on-screen console draws through a framebuffer on the default NWindow, which holds the GPU: with it open,
  // vkEnumeratePhysicalDevices failed (second run, 2026-12-10). Everything up to Vulkan runs before it, log only.
  g_log = fopen("sdmc:/switch/masseffect-switch2-probe.log", "w");
  padConfigureInput(1, HidNpadStyleSet_NpadStandard);
  hidInitializeNpad();
  PadState pad;
  padInitializeDefault(&pad);
  Log("masseffect-nx Switch 2 probe (log: sdmc:/switch/masseffect-switch2-probe.log)");
  SystemInfo();
  Cores();
  HeapWindow();
  GuestMemory();
  Vulkan();
  g_con = consoleInit(nullptr);
  Log("(system, cores, guest memory and Vulkan are in the log file only)");
  Gyro(pad);
  Log("== Press + to run the last test (an exception; the probe closes after it).");
  while (appletMainLoop()) {
    padUpdate(&pad);
    if (padGetButtonsDown(&pad) & HidNpadButton_Plus) break;
    consoleUpdate(g_con);
  }
  ExceptionTest();
  if (g_log) fclose(g_log);
  consoleExit(g_con);
  return 0;
}
