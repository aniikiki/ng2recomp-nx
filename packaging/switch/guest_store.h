#pragma once

#include <cstdint>

namespace ng2::nx {
// Lazarus reserves one byte per 4 KiB guest page. The isolated Linux SDK
// doesn't reserve guest page zero, so it uses a separate table.
#if !defined(__SWITCH__)
alignas(64) inline uint8_t hostCards[1u << 20]{};
#endif
inline uint8_t* StoreCards([[maybe_unused]] uint8_t* base) {
#ifdef __SWITCH__
  return base;
#else
  return hostCards;
#endif
}
inline void MarkGuestStore(uint8_t* base, uint32_t address) {
  __atomic_store_n(StoreCards(base) + (address >> 12), uint8_t{0}, __ATOMIC_RELAXED);
}
}  // namespace ng2::nx
