#pragma once

#include "packaging/switch/native.h"
#include "packaging/switch/native_math.h"

#if defined(__aarch64__)
namespace ng2::nx {
inline simde__m128i ReverseVmx(simde__m128i x) {
  const auto v = vrev64q_u8(simde__m128i_to_private(x).neon_u8);
  simde__m128i_private result;
  result.neon_u8 = vextq_u8(v, v, 8);
  return simde__m128i_from_private(result);
}

// TU3 visibility tests interleave short dot-product runs with scalar
// stores. Pair adjacent independent dots without crossing a store.
inline void DotPair(const float* a, const float* b, const float* c, const float* d,
                    float* out0, float* out1) {
  const auto halves = vpaddq_f32(vmulq_f32(vld1q_f32(a), vld1q_f32(b)),
                                 vmulq_f32(vld1q_f32(c), vld1q_f32(d)));
  const auto pair = vpaddq_f32(halves, halves);
#ifdef NG2_NX_SMOKE
  if (CompareNative()) {
    static thread_local uint64_t count;
    const auto x = simde_mm_dp_ps(simde_mm_load_ps(a), simde_mm_load_ps(b), 0xff);
    const auto y = simde_mm_dp_ps(simde_mm_load_ps(c), simde_mm_load_ps(d), 0xff);
    const auto first = vdupq_laneq_f32(pair, 0), second = vdupq_laneq_f32(pair, 1);
    Compared("dot_pair", count, !std::memcmp(&x, &first, 16) && !std::memcmp(&y, &second, 16));
  }
#endif
  vst1q_f32(out0, vdupq_laneq_f32(pair, 0));
  vst1q_f32(out1, vdupq_laneq_f32(pair, 1));
}

// All inputs are consumed before any destination is updated. A destination
// may alias its own input, but never a later dot product's operand.
inline void MatrixRow(const float* a, const float* b, const float* c, const float* d,
                      const float* e, const float* f, const float* g, const float* h,
                      float* out0, float* out1, float* out2, float* out3) {
  const auto row = DotRows(vmulq_f32(vld1q_f32(a), vld1q_f32(b)),
                           vmulq_f32(vld1q_f32(c), vld1q_f32(d)),
                           vmulq_f32(vld1q_f32(e), vld1q_f32(f)),
                           vmulq_f32(vld1q_f32(g), vld1q_f32(h)));
#ifdef NG2_NX_SMOKE
  if (CompareNative()) {
    static thread_local uint64_t count;
    auto dp = [](const float* x, const float* y) {
      return simde_mm_cvtss_f32(simde_mm_dp_ps(simde_mm_load_ps(x), simde_mm_load_ps(y), 0xff));
    };
    float expected[] = {dp(a, b), dp(c, d), dp(e, f), dp(g, h)};
    Compared("matrix", count, !std::memcmp(&row, expected, 16));
  }
#endif
  vst1q_f32(out0, vdupq_laneq_f32(row, 0));
  vst1q_f32(out1, vdupq_laneq_f32(row, 1));
  vst1q_f32(out2, vdupq_laneq_f32(row, 2));
  vst1q_f32(out3, vdupq_laneq_f32(row, 3));
}

inline void BlendVector(float* dst, const float* delta, const float* weight, const float* base) {
  auto a = vld1q_f32(delta), b = vld1q_f32(weight), c = vld1q_f32(base);
  const auto v = OrderedVmxBlend(a, b, c);
#ifdef NG2_NX_SMOKE
  if (CompareNative()) {
    static thread_local uint64_t count;
    const auto expected = simde_mm_add_ps(simde_mm_mul_ps(simde_mm_load_ps(delta),
                                          simde_mm_load_ps(weight)), simde_mm_load_ps(base));
    if (std::memcmp(&v, &expected, 16)) {
      uint32_t x[4], y[4];
      std::memcpy(x, &v, 16);
      std::memcpy(y, &expected, 16);
      for (unsigned i = 0; i < 4; ++i) if (x[i] != y[i])
        REXLOG_ERROR("NG2 NX blend lane={} a={:08x} b={:08x} c={:08x} actual={:08x} expected={:08x}",
                     i, std::bit_cast<uint32_t>(delta[i]), std::bit_cast<uint32_t>(weight[i]),
                     std::bit_cast<uint32_t>(base[i]), x[i], y[i]);
    }
    Compared("blend", count, !std::memcmp(&v, &expected, 16));
  }
#endif
  vst1q_f32(dst, v);
}
}  // namespace ng2::nx
#endif
