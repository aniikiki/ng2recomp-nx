#pragma once
#include <atomic>
#include <cstdint>
#include <cstring>
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace ng2::nx {
#if defined(__aarch64__) && defined(__ARM_NEON)
// Four bit-exact float4 comparisons. Reuse the deltas from the producer's
// 64-byte comparison. Signed zeros and NaN payloads are significant.
inline unsigned changedRows(uint8x16_t a, uint8x16_t b, uint8x16_t c, uint8x16_t d) {
  const auto ab = vpmaxq_u32(vreinterpretq_u32_u8(a), vreinterpretq_u32_u8(b));
  const auto cd = vpmaxq_u32(vreinterpretq_u32_u8(c), vreinterpretq_u32_u8(d));
  const uint32x4_t weights{1, 2, 4, 8};
  return vaddvq_u32(vandq_u32(weights, vcgtq_u32(vpmaxq_u32(ab, cd), vdupq_n_u32(0))));
}
#endif
// Draw and inline replay only read part of the device shadow. A change
// still sends the entire 64-byte block, including the other words, and
// the next non-draw record checks the full window against that snapshot.
template<class Emit>
inline void changedDrawRegisters(const uint8_t* dev, const uint8_t* shadow, Emit emit) {
  auto check = [&](unsigned offset, unsigned size) {
#if defined(__aarch64__) && defined(__ARM_NEON)
    auto diff = [&](unsigned i) { return veorq_u8(vld1q_u8(dev + i), vld1q_u8(shadow + i)); };
    auto delta = diff(offset);
    if (size >= 32) delta = vorrq_u8(delta, diff(offset + 16));
    if (size == 48) delta = vorrq_u8(delta, diff(offset + 32));
    if (size == 64) delta = vorrq_u8(delta, vorrq_u8(diff(offset + 32), diff(offset + 48)));
    if (!vmaxvq_u32(vreinterpretq_u32_u8(delta))) return;
#else
    if (!std::memcmp(dev + offset, shadow + offset, size)) return;
#endif
    emit(offset & ~63u);
  };
  check(0x2780, 32);  // shader booleans
  check(0x28c0, 64);  // 2100..210c
  check(0x2900, 64);  // 210d..2114, 2180..2184, 2200..2202
  check(0x2940, 48);  // 2203..220b
  check(0x29b0, 16);  // trace reads 2293, 2300, 2301
  check(0x29c0, 16);  // 2302 vertex control
  check(0x2a50, 16);  // 2380..2383 polygon offsets
  // The declaration travels in PutDrawCopies. ApplyDrawCopies always
  // replaces its address before reading any vertex elements.
  check(0x2e40, 16);  // scissor enable
}

// Omit the guest index and surface pointers at 0x3080. The ordinary
// and inline draw packets carry their own resource snapshots. Preserve
// every stride, the scissor crossing 0x3180 and both shader objects.
inline constexpr unsigned drawInputs = 0x30c0;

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
