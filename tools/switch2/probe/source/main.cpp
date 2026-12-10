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

#include <rex/system/switch2_guest_access.h>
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
static size_t g_override_size;
static bool g_carved;

// The port's __libnx_initheap (app/src/me_packaged.cpp) cuts the guest window off the front of the loader's heap with
// RexGmSwitch2CarveHeap before malloc sees it; the probe does the same.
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
  g_carved = RexGmSwitch2CarveHeap(&addr, &size);
  fake_heap_start = reinterpret_cast<char*>(addr);
  fake_heap_end = reinterpret_cast<char*>(addr) + size;
}

static void HeapWindow() {
  Log("== heap (guest window carved by RexGmSwitch2CarveHeap: %s)", g_carved ? "yes" : "NO");
  Log("  loader heap %zu MB; malloc heap: total %llu MB, free %llu MB", g_override_size >> 20,
      (unsigned long long)(heapGetTotalSize() >> 20), (unsigned long long)(heapGetFreeSize() >> 20));
  static const size_t kSizesMb[] = {256, 1024, 2048};
  for (size_t mb : kSizesMb) {
    void* p = malloc(mb << 20);
    Log("  malloc(%zu MB): %s", mb, p ? "ok" : "FAILED");
    free(p);
  }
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
// MMIO stand-ins: the port's are in sdk/src/system/mmio_handler.cpp (a registered range, else the folded memory).
static int g_mmio_loads, g_mmio_stores;
static uint32_t g_mmio_last;
extern "C" uint64_t rex_s2_mmio_load(uint32_t address, int size) {
  g_mmio_loads++;
  g_mmio_last = address;
  return 0x11223344u + uint32_t(size);
}
extern "C" void rex_s2_mmio_store(uint32_t address, uint64_t value, int size) {
  (void)value;
  (void)size;
  g_mmio_stores++;
  g_mmio_last = address;
}

__attribute__((noinline)) static uint32_t SumFolded(uint8_t* base, uint32_t start, uint32_t count) {
  uint32_t s = 0;
  for (uint32_t i = 0; i < count; i++) s += REX_LOAD_U32(start + (i & 0xFFFF) * 4);
  return s;
}
__attribute__((noinline)) static uint32_t SumPlain(uint8_t* base, uint32_t start, uint32_t count) {
  uint32_t s = 0;
  for (uint32_t i = 0; i < count; i++) s += __builtin_bswap32(*reinterpret_cast<uint32_t*>(base + start + (i & 0xFFFF) * 4));
  return s;
}

static void GuestMemory() {
  Log("== guest memory (the port's guest_memory_switch2.cpp and the generated code's access macros)");
  constexpr size_t kMapping = 0x120000000ull + 0x1000;  // sdk/src/system/xmemory.cpp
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
  int fails = 0;
  auto check = [&](const char* what, bool ok) {
    Log("  %-52s %s", what, ok ? "ok" : "FAILED");
    fails += !ok;
  };
  uint8_t* base = RexGmInit(kMapping);
  if (!base) {
    Log("  RexGmInit FAILED, last result 0x%X", RexGmLastResult());
    return;
  }
  Log("  window at %p, protection mode %d", base, RexGmProtectionMode());
  for (const View& v : kViews) {
    if (!RexGmAddView(base + v.start, v.target, v.end - v.start + 1)) {
      Log("  AddView %09" PRIX64 " FAILED", v.start);
      return;
    }
  }
  // The mirror ranges are closed: any unfolded access there would kill the process at the faulting instruction.
  MemoryInfo mi;
  u32 pi;
  const uint64_t probes[] = {0x7F000000, 0x90000000, 0xA0000000, 0xFFFFF000, 0x80000000, 0x100000000ull};
  for (uint64_t off : probes) {
    if (R_SUCCEEDED(svcQueryMemory(&mi, &pi, reinterpret_cast<u64>(base + off))))
      Log("  window +%09llX: perm 0x%X (region +%llX, %llu MB)", (unsigned long long)off, mi.perm,
          (unsigned long long)(mi.addr - reinterpret_cast<u64>(base)), (unsigned long long)(mi.size >> 20));
  }
  // Commit what the checks touch (offsets in the window, as xmemory.cpp commits through its heaps).
  const u64 t0 = armGetSystemTick();
  const bool c1 = RexGmCommit(0x0, 0x10000, REX_GM_WRITE) && RexGmCommit(0x80000000ull, 0x10000, REX_GM_WRITE) &&
                  RexGmCommit(0x100000000ull, 0x10000, REX_GM_WRITE) && RexGmCommit(0x40000000, 0x10000000, REX_GM_WRITE);
  const u64 t1 = armGetSystemTick();
  check("commits", c1);
  Log("  commit time %.1f ms for 256 MB + 192 KB; committed %zu KB", armTicksToNs(t1 - t0) / 1e6,
      RexGmCommittedBytes() >> 10);
  // Folding through the generated code's macros.
  REX_STORE_U32(0x80000100u, 0x13572468u);
  check("0x80000100 seen at 0x90000100", REX_LOAD_U32(0x90000100u) == 0x13572468u);
  check("big-endian in memory", base[0x80000100] == 0x13);
  REX_STORE_U32(0xA0001040u, 0xCAFEF00Du);
  check("0xA0001040 seen at 0xC0001040", REX_LOAD_U32(0xC0001040u) == 0xCAFEF00Du);
  check("0xA0001040 seen at 0xE0000040", REX_LOAD_U32(0xE0000040u) == 0xCAFEF00Du);
  check("0xA0001040 at window +0x100001040", __builtin_bswap32(*reinterpret_cast<uint32_t*>(base + 0x100001040ull)) == 0xCAFEF00Du);
  REX_STORE_U64(0xDFFFFF00u, 0x0102030405060708ull);
  check("64-bit 0xDFFFFF00 seen at 0xBFFFFF00", REX_LOAD_U64(0xBFFFFF00u) == 0x0102030405060708ull);
  check("REX_RAW_ADDR(0xC0001040) == REX_RAW_ADDR(0xA0001040)", REX_RAW_ADDR(0xC0001040u) == REX_RAW_ADDR(0xA0001040u));
  REX_STORE_U16(0x00001000u, 0xBEEF);
  check("virtual 0x00001000 not folded", base[0x1000] == 0xBE && base[0x1001] == 0xEF);
  // 0x7Fxxxxxx goes to the MMIO path, nothing else does.
  const uint32_t m = REX_LOAD_U32(0x7FC80010u);
  REX_STORE_U32(0x7FC80014u, 5u);
  check("0x7FC80010 load and store went to MMIO",
        g_mmio_loads == 1 && g_mmio_stores == 1 && m == 0x11223348u && g_mmio_last == 0x7FC80014u);
  // Decommit then commit again: the page reads as zeros, like a fresh mapping.
  RexGmDecommit(0x40000000, 0x1000);
  REX_STORE_U32(0x40000010u, 0xFFFFFFFFu);
  RexGmCommit(0x40000000, 0x1000, REX_GM_WRITE);
  check("recommitted page zeroed", REX_LOAD_U32(0x40000010u) == 0);
  REX_STORE_U32(0x40001010u, 7u);
  RexGmCommit(0x40000000, 0x2000, REX_GM_WRITE);
  check("committed page kept on a second commit", REX_LOAD_U32(0x40001010u) == 7u);
  RexGmAccess old = REX_GM_NONE;
  check("Protect (recorded only)", RexGmProtect(base + 0x1000, 0x1000, REX_GM_READ, &old));
  REX_STORE_U8(0x00001000u, 0x42);
  check("write to a read-only page does not fault", base[0x1000] == 0x42);
  RexGmProtect(base + 0x1000, 0x1000, REX_GM_WRITE, &old);
  // What the fold costs against plain base + address: 256 KB of 0xA0 (folded) addresses, 64 M loads each.
  constexpr uint32_t kLoads = 64u << 20;
  const u64 f0 = armGetSystemTick();
  const uint32_t sf = SumFolded(base, 0xA0010000u, kLoads);
  const u64 f1 = armGetSystemTick();
  const uint32_t sp = SumPlain(base, 0x40010000u, kLoads);
  const u64 f2 = armGetSystemTick();
  Log("  64 M loads: folded %.1f ms, plain %.1f ms (sums %08X %08X)", armTicksToNs(f1 - f0) / 1e6,
      armTicksToNs(f2 - f1) / 1e6, sf, sp);
  char summary[1024];
  RexGmLayoutSummary(summary, sizeof summary);
  for (char* line = strtok(summary, "\n"); line; line = strtok(nullptr, "\n")) Log("  %s", line);
  Log("  %s: %d check(s) failed", fails ? "GUEST MEMORY FAILED" : "guest memory ok", fails);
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
  Log("== Press + to close the probe.");
  while (appletMainLoop()) {
    padUpdate(&pad);
    if (padGetButtonsDown(&pad) & HidNpadButton_Plus) break;
    consoleUpdate(g_con);
  }
  if (g_log) fclose(g_log);
  consoleExit(g_con);
  return 0;
}
