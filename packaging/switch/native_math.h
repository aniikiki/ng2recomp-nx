#pragma once

#include <cstdint>
#include <cstring>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace ng2::nx {
inline void CopyPose(uint8_t* out, const uint8_t* in) {
#if defined(__aarch64__)
  // Both pose pools are big-endian. Preserve the float bits, including NaNs.
  auto a = vld1q_u8(in), b = vld1q_u8(in + 16);
  auto c = vld1q_u8(in + 32), d = vld1q_u8(in + 48);
  vst1q_u8(out, a);
  vst1q_u8(out + 16, b);
  vst1q_u8(out + 32, c);
  vst1q_u8(out + 48, d);
#else
  std::memcpy(out, in, 64);
#endif
}

#if defined(__aarch64__)
inline float32x4_t BigFloats(const uint8_t* src) {
  return vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(src)));
}

inline bool InBoundsPacked(const uint8_t* box, float32x4_t p) {
  const auto extent = vdupq_laneq_f32(p, 3);
  const auto lo = vsubq_f32(BigFloats(box + 16), extent);
  const auto hi = vaddq_f32(BigFloats(box + 32), extent);
  const auto inside = vandq_u32(vcgeq_f32(p, lo), vcgeq_f32(hi, p));
  return vminvq_u32(vsetq_lane_u32(~0u, inside, 3)) != 0;
}

inline bool InBounds(const uint8_t* box, const uint8_t* sphere) {
  return InBoundsPacked(box, BigFloats(sphere));
}

// Four independent VMX dot products. Each reduction keeps the two pairwise
// additions in the exact order used by the AArch64 guest implementation.
inline float32x4_t DotRows(float32x4_t a, float32x4_t b, float32x4_t c, float32x4_t d) {
  return vpaddq_f32(vpaddq_f32(a, b), vpaddq_f32(c, d));
}
inline float32x4_t Blend(float32x4_t delta, float32x4_t t, float32x4_t base) {
  // Guest VMX uses separate operations. Compile without FP contraction.
  return vaddq_f32(vmulq_f32(delta, t), base);
}

// In vmaddfp the product is the first addend. FADD is commutative for
// ordinary values but not for two different quiet NaNs. Fix *both*
// operand orders in the emitted AArch64 instructions. A preceding sign
// XOR must also remain outside the multiply. No fusion or memory fence.
inline float32x4_t OrderedVmxBlend(float32x4_t a, float32x4_t b, float32x4_t c) {
  float32x4_t product, result;
  __asm__("fmul %0.4s, %1.4s, %2.4s" : "=w"(product) : "w"(a), "w"(b));
  __asm__("fadd %0.4s, %1.4s, %2.4s" : "=w"(result) : "w"(product), "w"(c));
  return result;
}

// TU3 vector accumulator. Its 64 weights are formed by four interleaved
// additions of 4*step. Replacing those with i*step changes rounding.
inline void Accumulate(uint8_t* dst, const uint8_t* src, const uint8_t* start, const uint8_t* step) {
  const auto w = BigFloats(start), inc = BigFloats(step);
  const auto twice = vaddq_f32(inc, inc);
  const auto jump = vaddq_f32(twice, twice);
  float32x4_t weights[] = {w, vaddq_f32(w, inc), vaddq_f32(w, twice),
                          vaddq_f32(w, vaddq_f32(twice, inc))};
  for (unsigned i = 0; i < 1024; i += 64) {
    for (unsigned j = 0; j < 4; ++j) {
      const unsigned at = i + j * 16;
      const auto v = Blend(BigFloats(src + at), weights[j], BigFloats(dst + at));
      weights[j] = vaddq_f32(weights[j], jump);
      vst1q_u8(dst + at, vrev32q_u8(vreinterpretq_u8_f32(v)));
    }
  }
}
#endif
}  // namespace ng2::nx
