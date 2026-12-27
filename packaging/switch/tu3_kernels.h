#pragma once

#include <cstdint>
#include <cstring>
#include "native_math.h"

namespace ng2::nx {
// Limit the C library paths to the ordinary virtual heaps. A physical
// address can have several distinct virtual aliases in the guest.
constexpr bool OrdinaryRange(uint32_t p, uint32_t n) {
  return p >= 0x10000 && p < 0xa0000000u && n <= 0xa0000000u - p;
}
constexpr bool Separate(uint32_t a, uint32_t n, uint32_t b, uint32_t m) {
  return a <= b ? b - a >= n : a - b >= m;
}
inline uint32_t BigWord(const uint8_t* p) {
  uint32_t v;
  std::memcpy(&v, p, 4);
  return __builtin_bswap32(v);
}
inline void PutBigWord(uint8_t* p, uint32_t v) {
  v = __builtin_bswap32(v);
  std::memcpy(p, &v, 4);
}

#ifdef __aarch64__
inline void StoreFloats(uint8_t* p, float32x4_t v) {
  vst1q_u8(p, vrev32q_u8(vreinterpretq_u8_f32(v)));
}

// TU3 copies the same four rows to its scratch stack once per transformed
// point. Keep both source vectors live until the last matrix read.
template<bool Pair>
inline void TransformPoints(uint8_t* out, const uint8_t* matrix, const uint8_t* src) {
  const auto x = BigFloats(matrix), y = BigFloats(matrix + 16);
  const auto z = BigFloats(matrix + 32), t = BigFloats(matrix + 48);
  auto point = [&](float32x4_t p) {
    auto v = Blend(z, vdupq_laneq_f32(p, 2), t);
    v = Blend(vdupq_laneq_f32(p, 1), y, v);
    v = Blend(vdupq_laneq_f32(p, 0), x, v);
    return vsetq_lane_f32(1.f, v, 3);
  };
  auto a = point(BigFloats(src));
  if constexpr (Pair)
    StoreFloats(out + 16, point(BigFloats(src + 16)));
  else
    vst1q_u8(out + 16, vld1q_u8(src + 16));
  StoreFloats(out, a);
}

// The PPC audio path widens each product to double and rounds after
// each multiply-add. Single precision FMLA can differ at halfway cases.
inline float32x4_t AudioMad(double factor, float32x4_t v, float32x4_t add) {
  auto lo = vfmaq_n_f64(vcvt_f64_f32(vget_low_f32(add)), vcvt_f64_f32(vget_low_f32(v)), factor);
  auto hi = vfmaq_n_f64(vcvt_high_f64_f32(add), vcvt_high_f64_f32(v), factor);
  return vcombine_f32(vcvt_f32_f64(lo), vcvt_f32_f64(hi));
}

// Three read heads feed two output channels in TU3's reverb mixer.
// No head may depend on a sample produced earlier in the same vector.
inline bool MixEligible(const uint8_t* p) {
  if (BigWord(p + 36) > 2048 - 256) return false;
  for (unsigned tap = 0; tap < 3; ++tap) {
    const auto distance = BigWord(p + 12 * tap) & 2047;
    if (distance && distance < 4) return false;
  }
  return true;
}
inline void MixBlock(uint8_t* state, const uint8_t* input, uint8_t* left, uint8_t* right) {
  const unsigned start = BigWord(state + 36);
  auto* ring = state + 44;
  auto read = [&](unsigned head) {
    if (head <= 2044) return BigFloats(ring + 4 * head);
    uint8_t tmp[16];
    const unsigned n = 4 * (2048 - head);
    std::memcpy(tmp, ring + 4 * head, n);
    std::memcpy(tmp + n, ring, 16 - n);
    return BigFloats(tmp);
  };
  const auto a = start - BigWord(state);
  const auto b = start - BigWord(state + 12);
  const auto c = start - BigWord(state + 24);
  const float gainA = vgetq_lane_f32(BigFloats(state), 1);
  const float gainB = vgetq_lane_f32(BigFloats(state + 12), 1);
  const float gainC = vgetq_lane_f32(BigFloats(state + 24), 1);
  std::memcpy(left, state + 8, 4);
  std::memcpy(right, state + 32, 4);
  for (unsigned i = 0; i < 256; i += 4) {
    auto first = vmulq_n_f32(read((a + i) & 2047), gainA);
    auto l = AudioMad(gainB, read((b + i) & 2047), first);
    auto r = vmulq_n_f32(read((c + i) & 2047), gainC);
    vst1q_u8(ring + 4 * (start + i), vld1q_u8(input + 4 * i));
    StoreFloats(left + 4 + 4 * i, l);
    StoreFloats(right + 4 + 4 * i, r);
  }
  std::memcpy(state + 8, left + 1024, 4);
  std::memcpy(state + 32, right + 1024, 4);
  PutBigWord(state + 36, (start + 256) & 2047);
}

// The 512-sample delay line advances in blocks of 256. Delay values
// 1..3 need a previous result in the same vector and use TU3.
inline bool DelayEligible(uint32_t pos, uint32_t delay) {
  return (pos == 0 || pos == 256) && delay >= 4 && delay < 512;
}
inline void DelayBlock(uint8_t* state, uint8_t* samples, uint32_t pos, uint32_t delay) {
  const auto params = BigFloats(state);
  const double feed = vgetq_lane_f32(params, 1), feedback = vgetq_lane_f32(params, 2);
  auto* ring = state + 24;
  uint32_t read = (pos - delay) & 511;
  uint32_t first;
  std::memcpy(&first, state + 12, 4);
  // The first output came from the previous block. The last output
  // belongs to the next block as well as the extra sample at index 256.
  for (unsigned i = 0; i < 256; i += 4) {
    float32x4_t prev;
    if (read <= 508) {
      prev = BigFloats(ring + 4 * read);
    } else {
      uint8_t tmp[16];
      const auto n = 4 * (512 - read);
      std::memcpy(tmp, ring + 4 * read, n);
      std::memcpy(tmp + n, ring, 16 - n);
      prev = BigFloats(tmp);
    }
    const auto value = AudioMad(feedback, prev, BigFloats(samples + 4 * i));
    StoreFloats(ring + 4 * (pos + i), value);
    const auto filtered = vrev32q_u8(vreinterpretq_u8_f32(AudioMad(feed, value, prev)));
    const auto bytes = vreinterpretq_u32_u8(filtered);
    vst1q_u8(samples + 4 * i, vreinterpretq_u8_u32(vextq_u32(vdupq_n_u32(first), bytes, 3)));
    first = vgetq_lane_u32(bytes, 3);
    read = (read + 4) & 511;
  }
  std::memcpy(state + 12, &first, 4);
  std::memcpy(samples + 1024, &first, 4);
  PutBigWord(state + 16, pos ^ 256);
}
#endif
}  // namespace ng2::nx
