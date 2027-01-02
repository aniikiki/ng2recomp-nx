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

// The distance and falloff kernels enter and exit in scalar FP mode.
// With zero or coordinates in [2^-24, 2^24] by magnitude, any nonzero
// subtraction is at least 2^-47. The sum of three squares is zero or
// in [2^-94, 2^52]. Neither it nor the reciprocal-square-root refinement
// can encounter a denormal. The generated zero-distance mask stays live.
inline bool RegularLightInputs(const uint32_t* a, const uint32_t* b) {
#if defined(__aarch64__)
  auto regular = [](const uint32_t* words) {
    const auto magnitude = vshlq_n_u32(vld1q_u32(words), 1);
    const auto offset = vsubq_u32(magnitude, vdupq_n_u32(0x33800000u << 1));
    return vorrq_u32(vceqzq_u32(magnitude), vcleq_u32(offset, vdupq_n_u32(0x30000000u)));
  };
  return vminvq_u32(vandq_u32(regular(a), regular(b))) != 0;
#else
  (void)a;
  (void)b;
  return false;
#endif
}

#if defined(__aarch64__)
// VMX vcmpeqfp under FZ. Both signs of zero and all subnormal operands
// compare as zero. All other equal operands must match bitwise, excluding
// NaNs. Only the mask is observed by these two TU3 material setters.
inline uint32x4_t MaterialEqual(uint32x4_t a, uint32x4_t b) {
  const auto magnitude = vandq_u32(vorrq_u32(a, b), vdupq_n_u32(0x7fffffffu));
  const auto zeros = vcltq_u32(magnitude, vdupq_n_u32(0x00800000u));
  const auto equal = vandq_u32(vceqq_u32(a, b), vcleq_u32(magnitude, vdupq_n_u32(0x7f800000u)));
  return vorrq_u32(zeros, equal);
}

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
