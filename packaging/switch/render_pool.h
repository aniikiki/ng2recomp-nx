#pragma once

#include <atomic>
#include <cstdint>
#include <cstring>

namespace ng2::nx {
// TU3 loops at 822F0778, 822F07E8 and 822F0A94 all walk this same
// guest array backwards. Index zero remains in the guest loop.
inline constexpr uint32_t poolAddress = 0x84ccead0;
inline constexpr uint32_t poolStride = 144;
inline constexpr uint32_t poolField = 112;
inline constexpr uint32_t poolRecords = 13056;
static_assert(poolRecords * poolStride + poolField == 1900544 - 20368);

// Both allocation sites take records from the end of the array and
// initialize them in 8232AB30 before exposing them to the renderer.
// Track the lowest index ever claimed, including slots since released.
// Never narrow the interval at level changes or after a pool reinitialization.
class RenderPoolRange {
  std::atomic<uint32_t> first_{poolRecords};
  std::atomic<bool> initialized_{false};

 public:
  void claim(uint32_t address) {
    const uint32_t offset = address - poolAddress;
    // Unexpected allocation layout disables narrowing for the whole run.
    const uint32_t index = offset < poolStride * poolRecords && offset % poolStride == 0
                               ? offset / poolStride : 0;
    uint32_t prev = first_.load(std::memory_order_relaxed);
    while (index < prev && !first_.compare_exchange_weak(
        prev, index, std::memory_order_release, std::memory_order_relaxed)) {}
  }
  uint32_t begin(uint32_t address) const {
    if (address != poolAddress || !initialized_.load(std::memory_order_acquire)) return 1;
    const uint32_t first = first_.load(std::memory_order_acquire);
    return first && first < poolRecords ? first : 1;
  }
  void swept(uint32_t address) {
    if (address == poolAddress && !initialized_.load(std::memory_order_relaxed))
      initialized_.store(true, std::memory_order_release);
  }
};

inline RenderPoolRange renderPool;

inline bool PoolPrefixClear(const uint8_t* base, uint32_t first) {
  for (uint32_t i = 1; i < first; ++i) {
    uint64_t value;
    std::memcpy(&value, base + poolStride * i + poolField, sizeof(value));
    if (value) return false;
  }
  return true;
}

inline void ResetRenderPool(uint8_t* base, uint32_t first = 1) {
  // Touch exactly two adjacent words in each record. Avoid pulling the
  // whole 1.88 MB working set into cache on cores that honor the hint.
  // Leave index zero to the guest loop to reproduce its live-out registers.
#pragma GCC unroll 8
  for (uint32_t i = poolRecords; i-- > first;) {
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
