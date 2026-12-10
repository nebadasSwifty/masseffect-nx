/*
 * Guest memory on the Switch 2 (kaiHEN): the RexGm* interface of guest_memory_switch.h without any mapping.
 *
 * What the console allows, measured with tools/switch2/probe (docs/switch2.md, "Guest memory on the Switch 2"):
 * no syscall that maps one memory at two addresses, no data abort delivered to the process, but a heap of 8880 MB
 * whose pages accept svcSetMemoryPermission. So:
 *
 * - The window is one block cut off the front of the loader's heap in __libnx_initheap
 *   (RexGmSwitch2CarveHeap, called from the app's override in app/src/me_packaged.cpp), before malloc sees it.
 * - It keeps the layout of the Switch 1 window: mapping offset == window offset. Only the canonical ranges hold
 *   data (virtual 0x00000000-0x7EFFFFFF, xex 0x80000000-0x8FFFFFFF, physical 0x100000000-0x120000FFF); every guest
 *   address is folded to them by rex_s2_fold (rex/system/switch2_guest_access.h). The mirror ranges of the window
 *   (0x7F000000-0x7FFFFFFF, 0x90000000-0xFFFFFFFF) are set to no access, so an access that was not folded ends the
 *   process where it happens instead of reading a stale copy.
 * - A view is only bookkeeping: window address -> mapping offset -> canonical address base + offset.
 * - Commit zeroes the pages that were not committed (the loader's heap is not clean: hbmenu ran in it) and marks
 *   them; decommit unmarks them. Nothing is mapped or unmapped.
 * - Protection is recorded per window page and answered by RexGmQueryProtect, never applied: a watched page would
 *   fault, and a fault ends the process. RexGmProtectionMode() answers 3 ("recorded only").
 */
#if defined(__SWITCH2__)

#include "guest_memory_switch.h"

#include <switch.h>

#include <rex/system/switch2_fold.h>

#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

/* ---- the fold ------------------------------------------------------------------------------------------------- */

namespace {
constexpr int64_t FoldFor(unsigned top) {
  const uint64_t a = uint64_t(top) << 24;
  if (a == 0x7F000000ull) return 0x81000000ll;                        // physical 0
  if (a >= 0x90000000ull && a < 0xA0000000ull) return -0x10000000ll;  // the xex range
  if (a >= 0xA0000000ull && a < 0xC0000000ull) return 0x60000000ll;   // physical
  if (a >= 0xC0000000ull && a < 0xE0000000ull) return 0x40000000ll;   // physical
  if (a >= 0xE0000000ull) return 0x20001000ll;                        // physical + 4 KB
  return 0;
}
struct FoldTable {
  int64_t v[256];
  constexpr FoldTable() : v() {
    for (unsigned i = 0; i < 256; i++) v[i] = FoldFor(i);
  }
};
constexpr FoldTable kFold;
}  // namespace

extern "C" {
alignas(64) const int64_t rex_s2_fold[256] = {
#define R(i) kFold.v[i]
#define R8(i) R(i), R(i + 1), R(i + 2), R(i + 3), R(i + 4), R(i + 5), R(i + 6), R(i + 7)
#define R64(i) R8(i), R8(i + 8), R8(i + 16), R8(i + 24), R8(i + 32), R8(i + 40), R8(i + 48), R8(i + 56)
    R64(0), R64(64), R64(128), R64(192)
#undef R64
#undef R8
#undef R
};
}
static_assert(kFold.v[0x7F] == 0x81000000ll && kFold.v[0x80] == 0 && kFold.v[0x9F] == -0x10000000ll &&
                  kFold.v[0xA0] == 0x60000000ll && kFold.v[0xDF] == 0x40000000ll && kFold.v[0xFF] == 0x20001000ll,
              "fold table");

/* ---- the window ----------------------------------------------------------------------------------------------- */

namespace {
constexpr size_t kPage = 0x1000;
constexpr size_t kWindowMax = 0x120002000ull;     // RexGmInit gets 0x120001000 (xmemory.cpp: 0x120000000 + 4 KB)
constexpr size_t kPages = kWindowMax / kPage;
constexpr size_t kMaxViews = 16;

uint8_t* g_carved = nullptr;  // set in __libnx_initheap, before any constructor
size_t g_carved_size = 0;

struct View {
  uint8_t* base;
  size_t offset;
  size_t length;
};

std::mutex g_lock;
uint8_t* g_base = nullptr;
size_t g_size = 0;
View g_views[kMaxViews];
size_t g_view_count = 0;
uint64_t g_committed_bits[kPages / 64 + 1];  // by mapping offset (== canonical window offset)
uint8_t g_access[kPages];                     // RexGmAccess by window page
size_t g_committed_pages = 0;
uint32_t g_last_result = 0;

bool Committed(size_t page) { return (g_committed_bits[page >> 6] >> (page & 63)) & 1; }
void SetCommitted(size_t page, bool on) {
  const uint64_t bit = uint64_t(1) << (page & 63);
  if (on)
    g_committed_bits[page >> 6] |= bit;
  else
    g_committed_bits[page >> 6] &= ~bit;
}

const View* ViewOf(uint64_t window_address) {
  for (size_t i = 0; i < g_view_count; i++) {
    const uint64_t b = reinterpret_cast<uint64_t>(g_views[i].base);
    if (window_address >= b && window_address < b + g_views[i].length) return &g_views[i];
  }
  return nullptr;
}

/* The mirror ranges of the window, closed so that an unfolded access ends the process at once. */
// What closing the mirrors did, for RexGmLayoutSummary: MB closed of MB asked, the first range the kernel refused
// and the state svcQueryMemory reports there (first game run on the Switch 2, 2026-12-10: 0xD401, cause unknown).
size_t g_mirror_mb_closed = 0, g_mirror_mb_total = 0, g_mirror_fail_offset = 0;
uint32_t g_mirror_fail_rc = 0, g_mirror_fail_type = 0, g_mirror_fail_attr = 0, g_mirror_fail_perm = 0;
uint64_t g_mirror_fail_region = 0, g_mirror_fail_region_size = 0;

int g_mirror_watch = 0;
std::vector<uint64_t> g_mirror_reported;  // bit per 4 KB page of 0x7F000000-0x100000000 already reported

void CloseMirrors() {
  if (g_mirror_watch) {  // diagnostics: left open and zeroed; RexGmSwitch2ScanMirrors looks for unfolded writes
    if (g_size >= 0x100000000ull) {
      std::memset(g_base + 0x7F000000ull, 0, 0x01000000ull);
      std::memset(g_base + 0x90000000ull, 0, 0x70000000ull);
    }
    return;
  }
  static const struct {
    size_t start, end;
  } kMirrors[] = {{0x7F000000ull, 0x80000000ull}, {0x90000000ull, 0x100000000ull}};
  constexpr size_t kStep = 0x1000000;  // 16 MB at a time, so one refused piece does not leave the rest open
  for (const auto& m : kMirrors) {
    if (m.end > g_size) continue;
    for (size_t off = m.start; off < m.end; off += kStep) {
      g_mirror_mb_total += kStep >> 20;
      const Result rc = svcSetMemoryPermission(g_base + off, kStep, Perm_None);
      if (R_SUCCEEDED(rc)) {
        g_mirror_mb_closed += kStep >> 20;
        continue;
      }
      g_last_result = rc;
      if (!g_mirror_fail_rc) {
        g_mirror_fail_rc = rc;
        g_mirror_fail_offset = off;
        MemoryInfo mi{};
        u32 pi = 0;
        if (R_SUCCEEDED(svcQueryMemory(&mi, &pi, reinterpret_cast<u64>(g_base + off)))) {
          g_mirror_fail_type = mi.type;
          g_mirror_fail_attr = mi.attr;
          g_mirror_fail_perm = mi.perm;
          g_mirror_fail_region = mi.addr - reinterpret_cast<u64>(g_base);
          g_mirror_fail_region_size = mi.size;
        }
      }
    }
  }
}
}  // namespace

extern "C" {

/*
 * Called from __libnx_initheap with the heap the loader gave (or the one set up without a loader). Cuts the guest
 * window off its front, 2 MB aligned, if at least 1 GB stays for malloc, and moves *addr / *size past it.
 */
bool RexGmSwitch2CarveHeap(uintptr_t* addr, size_t* size) {
  const uintptr_t start = *addr, end = *addr + *size;
  const uintptr_t win = (start + 0x1FFFFF) & ~uintptr_t(0x1FFFFF);
  const uintptr_t rest = (win + kWindowMax + 0xFFFF) & ~uintptr_t(0xFFFF);
  if (rest + 0x40000000ull > end) return false;
  g_carved = reinterpret_cast<uint8_t*>(win);
  g_carved_size = kWindowMax;
  *addr = rest;
  *size = end - rest;
  return true;
}

void RexGmSwitch2SetMirrorWatch(int on) { g_mirror_watch = on; }

size_t RexGmSwitch2ScanMirrors(RexGmMirrorEmitFn emit, size_t max_reports) {
  if (!g_base || !g_mirror_watch) return 0;
  static const struct {
    size_t start, end;
  } kMirrors[] = {{0x7F000000ull, 0x80000000ull}, {0x90000000ull, 0x100000000ull}};
  constexpr size_t kFirst = 0x7F000000ull;
  if (g_mirror_reported.empty()) g_mirror_reported.assign(((0x100000000ull - kFirst) / kPage + 63) / 64, 0);
  size_t dirty = 0, reported = 0;
  for (const auto& m : kMirrors) {
    for (size_t off = m.start; off < m.end; off += kPage) {
      const uint64_t* p = reinterpret_cast<const uint64_t*>(g_base + off);
      uint64_t any = 0;
      for (size_t i = 0; i < kPage / 8; i += 8)
        any |= p[i] | p[i + 1] | p[i + 2] | p[i + 3] | p[i + 4] | p[i + 5] | p[i + 6] | p[i + 7];
      if (!any) continue;
      dirty++;
      const size_t bit = (off - kFirst) / kPage;
      if (g_mirror_reported[bit >> 6] >> (bit & 63) & 1) continue;
      if (reported >= max_reports) continue;
      g_mirror_reported[bit >> 6] |= uint64_t(1) << (bit & 63);
      reported++;
      // the first non-zero 16 bytes of the page
      const uint8_t* b = g_base + off;
      size_t first = 0;
      while (first + 16 < kPage && !std::memcmp(b + first, "\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0", 16)) first += 16;
      if (emit) emit(uint32_t(off + first), b + first);
    }
  }
  return dirty;
}

uint8_t* RexGmInit(size_t size) {
  std::lock_guard<std::mutex> lock(g_lock);
  if (g_base) return g_base;
  if (!g_carved || size > g_carved_size) {
    g_last_result = REX_GM_ERR_NOMEM;
    return nullptr;
  }
  g_base = g_carved;
  g_size = size;
  std::memset(g_access, REX_GM_NONE, sizeof(g_access));
  std::memset(g_committed_bits, 0, sizeof(g_committed_bits));
  g_committed_pages = 0;
  CloseMirrors();
  return g_base;
}

void RexGmShutdown(void) {
  std::lock_guard<std::mutex> lock(g_lock);
  g_view_count = 0;
  g_base = nullptr;
  g_size = 0;
}

uint8_t* RexGmBase(void) { return g_base; }
size_t RexGmSize(void) { return g_size; }

bool RexGmWindowToOffset(uint64_t window_address, size_t* offset_out) {
  const View* v = ViewOf(window_address);
  if (!v) return false;
  *offset_out = v->offset + (window_address - reinterpret_cast<uint64_t>(v->base));
  return true;
}

bool RexGmAddView(uint8_t* base, size_t offset, size_t length) {
  std::lock_guard<std::mutex> lock(g_lock);
  if (!g_base || g_view_count >= kMaxViews || base < g_base || base + length > g_base + g_size ||
      offset + length > g_size) {
    return false;
  }
  g_views[g_view_count++] = View{base, offset, length};
  return true;
}

bool RexGmCommit(size_t offset, size_t length, RexGmAccess access) {
  (void)access;
  std::lock_guard<std::mutex> lock(g_lock);
  if (!g_base || offset + length > g_size) return false;
  const size_t first = offset / kPage, last = (offset + length + kPage - 1) / kPage;
  size_t run = SIZE_MAX;  // zero runs of pages not committed yet in one memset each
  for (size_t p = first; p <= last; p++) {
    const bool fresh = p < last && !Committed(p);
    if (fresh) {
      if (run == SIZE_MAX) run = p;
      SetCommitted(p, true);
      g_committed_pages++;
    } else if (run != SIZE_MAX) {
      std::memset(g_base + run * kPage, 0, (p - run) * kPage);
      run = SIZE_MAX;
    }
  }
  return true;
}

bool RexGmDecommit(size_t offset, size_t length) {
  std::lock_guard<std::mutex> lock(g_lock);
  if (!g_base || offset + length > g_size) return false;
  for (size_t p = offset / kPage; p < (offset + length + kPage - 1) / kPage; p++) {
    if (Committed(p)) {
      SetCommitted(p, false);
      g_committed_pages--;
    }
  }
  return true;
}

bool RexGmFaultIn(uint64_t window_address) {
  (void)window_address;
  return false;  // nothing is ever mapped lazily, and no fault reaches the process anyway
}

bool RexGmProtect(uint8_t* address, size_t length, RexGmAccess access, RexGmAccess* out_old) {
  std::lock_guard<std::mutex> lock(g_lock);
  if (!g_base || address < g_base || address + length > g_base + g_size) return false;
  const size_t first = size_t(address - g_base) / kPage;
  const size_t last = (size_t(address - g_base) + length + kPage - 1) / kPage;
  if (out_old) *out_old = static_cast<RexGmAccess>(g_access[first]);
  std::memset(g_access + first, access, last - first);
  return true;
}

bool RexGmQueryProtect(uint8_t* address, size_t* length, RexGmAccess* out_access) {
  std::lock_guard<std::mutex> lock(g_lock);
  if (!g_base || address < g_base || address >= g_base + g_size) return false;
  const size_t first = size_t(address - g_base) / kPage;
  const uint8_t a = g_access[first];
  size_t p = first + 1;
  while (p < g_size / kPage && g_access[p] == a) p++;
  if (length) *length = (p - first) * kPage;
  if (out_access) *out_access = static_cast<RexGmAccess>(a);
  return true;
}

void* RexGmShadowFor(uint64_t window_address) {
  size_t offset = 0;
  if (!RexGmWindowToOffset(window_address, &offset)) return nullptr;
  return g_base + offset;  // the canonical copy, always accessible
}

size_t RexGmCommittedBytes(void) { return g_committed_pages * kPage; }
size_t RexGmChunkCount(void) { return 0; }
size_t RexGmMappedBytes(void) { return g_committed_pages * kPage; }
int RexGmProtectionMode(void) { return 3; }
uint32_t RexGmLastResult(void) { return g_last_result; }
void RexGmConfigure(int large_pages_mode) { (void)large_pages_mode; }
int RexGmLargePagesMode(void) { return 0; }

size_t RexGmLayoutSummary(char* buf, size_t cap) {
  const int n = std::snprintf(buf, cap,
                              "Switch 2 window: base %p, %zu MB from the heap, %zu MB committed, %zu views, "
                              "mirrors folded, protection recorded only (last result 0x%X); mirrors closed %zu/%zu MB, "
                              "first refused +0x%zX rc 0x%X (type 0x%X attr 0x%X perm 0x%X, region +0x%llX %llu MB)",
                              static_cast<void*>(g_base), g_size >> 20, (g_committed_pages * kPage) >> 20,
                              g_view_count, g_last_result, g_mirror_mb_closed, g_mirror_mb_total,
                              g_mirror_fail_offset, g_mirror_fail_rc, g_mirror_fail_type, g_mirror_fail_attr,
                              g_mirror_fail_perm, (unsigned long long)g_mirror_fail_region,
                              (unsigned long long)(g_mirror_fail_region_size >> 20));
  return n < 0 ? 0 : (size_t(n) < cap ? size_t(n) : cap - 1);
}

void RexGmTlbBenchmark(size_t bytes, size_t loads, RexGmEmitFn emit) {
  (void)bytes;
  (void)loads;
  if (emit) emit("TLB benchmark: not available on the Switch 2 (no mappings to compare)");
}

}  // extern "C"

#endif  // __SWITCH2__
