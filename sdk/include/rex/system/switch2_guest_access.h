/**
 * @file        rex/system/switch2_guest_access.h
 * @brief       Guest memory access on the Switch 2: the Xbox 360 mirrors folded into one copy
 *
 * Under kaiHEN a process cannot map one memory at two addresses and does not receive its own data
 * aborts (docs/switch2.md, "Guest memory on the Switch 2"). The guest window therefore holds every
 * mirrored range once, at its canonical mapping offset, and every guest address is folded to that
 * offset by its top byte:
 *
 *   0x00000000-0x7EFFFFFF, 0x80000000-0x8FFFFFFF   itself
 *   0x7F000000-0x7FFFFFFF   physical 0                    + 0x81000000
 *   0x90000000-0x9FFFFFFF   the xex range                 - 0x10000000
 *   0xA0000000-0xBFFFFFFF   physical                      + 0x60000000
 *   0xC0000000-0xDFFFFFFF   physical                      + 0x40000000
 *   0xE0000000-0xFFFFFFFF   physical + 4 KB               + 0x20001000
 *
 * The table is defined in sdk/src/core/guest_memory_switch2.cpp. Loads and stores to 0x7Fxxxxxx
 * (GPU and XMA registers, which on the other consoles are caught by faults) branch to the MMIO
 * handler; the rest of that range is the folded physical memory.
 *
 * Used by the generated code's pch (sdk/resources/templates/codegen/pch_h.inja) and by the
 * hand-written natives' copies of its macros. Each user has a `base` (u8*) in scope.
 */
#pragma once

#if defined(__SWITCH2__)

#include <rex/system/switch2_fold.h>

/* Plain guest loads and stores are not volatile, as tools/pch_no_volatile.py makes them in the Switch 1 pch (t153:
 * 16.4-22.3 fps against 14.5-18). Define REX_GUEST_VOLATILE as volatile to restore the generated behaviour. */
#ifndef REX_GUEST_VOLATILE
#define REX_GUEST_VOLATILE
#endif

#define REX_S2_FOLD(addr) (rex_s2_fold[(uint32_t)(addr) >> 24])
#define REX_S2_IS_MMIO(a) __builtin_expect(((a) >> 24) == 0x7Fu, 0)
#define REX_S2_HOST(T, a) ((T)(base + (uint64_t)(a) + rex_s2_fold[(a) >> 24]))

/* What the other ports call the physical-window offset: here, the whole fold. */
#define REX_PHYS_HOST_OFFSET(addr) REX_S2_FOLD(addr)
#define REX_RAW_ADDR(x) (base + (uint32_t)(x) + REX_S2_FOLD(x))

#define REX_S2_LOAD(bits, x, bswap)                                                         \
  ({                                                                                        \
    const uint32_t _s2a = (uint32_t)(x);                                                    \
    REX_S2_IS_MMIO(_s2a) ? (uint##bits##_t)rex_s2_mmio_load(_s2a, bits / 8)                 \
                         : (uint##bits##_t)bswap(*REX_S2_HOST(REX_GUEST_VOLATILE uint##bits##_t*, _s2a)); \
  })
#define REX_S2_STORE(bits, x, y, bswap)                                                     \
  ({                                                                                        \
    const uint32_t _s2a = (uint32_t)(x);                                                    \
    const uint##bits##_t _s2v = (uint##bits##_t)(y);                                        \
    if (REX_S2_IS_MMIO(_s2a))                                                               \
      rex_s2_mmio_store(_s2a, _s2v, bits / 8);                                              \
    else                                                                                    \
      *REX_S2_HOST(REX_GUEST_VOLATILE uint##bits##_t*, _s2a) = bswap(_s2v);                           \
  })
#define REX_S2_NOSWAP(v) (v)

#define REX_LOAD_U8(x) REX_S2_LOAD(8, x, REX_S2_NOSWAP)
#define REX_LOAD_U16(x) REX_S2_LOAD(16, x, __builtin_bswap16)
#define REX_LOAD_U32(x) REX_S2_LOAD(32, x, __builtin_bswap32)
#define REX_LOAD_U64(x) REX_S2_LOAD(64, x, __builtin_bswap64)
#define REX_STORE_U8(x, y) REX_S2_STORE(8, x, y, REX_S2_NOSWAP)
#define REX_STORE_U16(x, y) REX_S2_STORE(16, x, y, __builtin_bswap16)
#define REX_STORE_U32(x, y) REX_S2_STORE(32, x, y, __builtin_bswap32)
#define REX_STORE_U64(x, y) REX_S2_STORE(64, x, y, __builtin_bswap64)

#endif /* __SWITCH2__ */
