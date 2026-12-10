/**
 * @file        rex/system/switch2_fold.h
 * @brief       Switch 2: the table that folds the Xbox 360 mirror ranges into one copy, and the MMIO path
 *
 * Declarations only; the macros that use them are in switch2_guest_access.h, the design in docs/switch2.md
 * ("Guest memory on the Switch 2").
 */
#pragma once

#include <stdint.h>

#if defined(__SWITCH2__)

#ifdef __cplusplus
extern "C" {
#endif
/* Host offset to add to base + guest address, by guest address >> 24. */
extern const int64_t rex_s2_fold[256];
/* 0x7Fxxxxxx: a registered MMIO range, else the folded memory. Values in host order. */
uint64_t rex_s2_mmio_load(uint32_t address, int size);
void rex_s2_mmio_store(uint32_t address, uint64_t value, int size);
#ifdef __cplusplus
}
#endif

#endif /* __SWITCH2__ */

#ifdef __cplusplus
/* Host pointer of a guest address for host code that holds the window base: base + address, folded on the
 * Switch 2. (The +4 KB of 0xE0000000 on Windows and macOS hosts is not applied here: the callers are Switch-only.) */
inline uint8_t* RexGuestHost(uint8_t* base, uint32_t address) {
#if defined(__SWITCH2__)
  return base + address + rex_s2_fold[address >> 24];
#else
  return base + address;
#endif
}
inline const uint8_t* RexGuestHost(const uint8_t* base, uint32_t address) {
  return RexGuestHost(const_cast<uint8_t*>(base), address);
}
#endif
