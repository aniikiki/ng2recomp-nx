#pragma once
#include <atomic>
#include <cstdint>
#include <cstring>
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace ng2::nx {
// One independent difference bit for each 64-byte guest register block.
// Pairwise maxima reduce all four blocks before crossing into scalar code.
inline uint32_t changedRegisters(const uint8_t* a, const uint8_t* b) {
#if defined(__aarch64__) && defined(__ARM_NEON)
  auto block = [&](uint32_t i) {
    auto diff = [&](uint32_t j) { return veorq_u8(vld1q_u8(a + i + j), vld1q_u8(b + i + j)); };
    return vreinterpretq_u32_u8(vorrq_u8(vorrq_u8(diff(0), diff(16)), vorrq_u8(diff(32), diff(48))));
  };
  const auto lo = vpmaxq_u32(block(0), block(64));
  const auto hi = vpmaxq_u32(block(128), block(192));
  const uint32x4_t weights{1, 2, 4, 8};
  return vaddvq_u32(vandq_u32(weights, vcgtq_u32(vpmaxq_u32(lo, hi), vdupq_n_u32(0))));
#else
  uint32_t mask = 0;
  for (unsigned i = 0; i < 4; ++i)
    if (std::memcmp(a + i*64, b + i*64, 64)) mask |= 1u << i;
  return mask;
#endif
}

// In the common clean case leave the cache line shared. A producer setting
// a bit after the zero load leaves it marked for the following record.
template<class T> inline T consumeDirty(std::atomic<T>& mask) {
  return mask.load(std::memory_order_relaxed) ? mask.exchange(T{}, std::memory_order_relaxed) : T{};
}
}  // namespace ng2::nx
