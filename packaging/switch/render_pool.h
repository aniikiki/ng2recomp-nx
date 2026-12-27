#pragma once

#include <cstdint>
#include <cstring>

namespace ng2::nx {
// TU3 loops at 822F0778, 822F07E8 and 822F0A94 all walk this same
// guest array backwards. Re-run every pass, including zero-valued slots.
inline constexpr uint32_t poolStride = 144;
inline constexpr uint32_t poolField = 112;
inline constexpr uint32_t poolRecords = 13056;
static_assert(poolRecords * poolStride + poolField == 1900544 - 20368);

inline void ResetRenderPool(uint8_t* base) {
  // Touch exactly two adjacent words in each record. Avoid pulling the
  // whole 1.88 MB working set into cache on cores that honor the hint.
  // Leave index zero to the guest loop to reproduce its live-out registers.
#pragma GCC unroll 8
  for (uint32_t i = poolRecords - 1; i != 0; --i) {
    auto* p = base + i * poolStride + poolField;
#if defined(__aarch64__)
    asm volatile("stnp wzr, wzr, [%0]" : : "r"(p) : "memory");
#else
    constexpr uint64_t zero = 0;
    std::memcpy(p, &zero, sizeof(zero));
#endif
  }
}
}  // namespace ng2::nx
