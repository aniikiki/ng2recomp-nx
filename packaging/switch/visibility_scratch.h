#pragma once

#if defined(__aarch64__)
#include <arm_neon.h>
#include <cstdint>

namespace ng2::nx {
// The two visibility tests write individual float bit patterns before
// building VMX vectors with lvlx. Keep the four slots in native word order.
struct VisibilityScratch {
  alignas(16) uint32_t words[16];

  static constexpr bool scalarInput(uint32_t bits) {
    const auto magnitude = bits & 0x7fffffffu;
    return !magnitude || (magnitude >= 0x00800000u && magnitude < 0x7f800000u);
  }

  // Do not change the sign/payload of a NaN or propagate denormals
  // differently from the guest. Read only the original input ranges.
  static bool regularInputs(const uint8_t* sphere, const uint8_t* matrix, const uint8_t* view,
                            const uint8_t* ortho = nullptr) {
    const auto bad = [](const uint8_t* p) {
      const auto raw = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p)));
      const auto mag = vshlq_n_u32(raw, 1);
      // Either signed zero, or 2^-48 <= |x| < 2^15.
      const auto offset = vsubq_u32(mag, vdupq_n_u32(0x4f000000u));
      return vandq_u32(vcgeq_u32(offset, vdupq_n_u32(0x3f000000u)), mag);
    };
    // Test two blocks at a time. The leading halfword holds the
    // entire exponent. Both halves matter when checking for a zero.
    const auto pair = [](const uint8_t* a, const uint8_t* b) {
      const auto x = vreinterpretq_u16_u8(vld1q_u8(a));
      const auto y = vreinterpretq_u16_u8(vld1q_u8(b));
      const auto top = vuzp1q_u16(x, y);
      const auto low = vuzp2q_u16(x, y);
      const auto high = vreinterpretq_u16_u8(vrev16q_u8(vreinterpretq_u8_u16(top)));
      const auto mag = vshlq_n_u16(high, 1);
      const auto offset = vsubq_u16(mag, vdupq_n_u16(0x4f00u));
      return vandq_u16(vcgeq_u16(offset, vdupq_n_u16(0x3f00u)), vorrq_u16(mag, low));
    };
    auto mask = vorrq_u16(pair(matrix, matrix + 16), pair(matrix + 32, matrix + 48));
    mask = vorrq_u16(mask, vreinterpretq_u16_u32(bad(sphere)));
    if (view) {
      // The last two loads overlap by two words. Do not read past byte 55.
      mask = vorrq_u16(mask, vorrq_u16(pair(view, view + 16), pair(view + 32, view + 40)));
    }
    if (ortho) mask = vorrq_u16(mask, vreinterpretq_u16_u32(bad(ortho)));
    return vmaxvq_u16(mask) == 0;
  }

  explicit VisibilityScratch(const uint8_t* src) {
    for (int i = 0; i != 16; i += 4)
      vst1q_u32(words + i, vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(src + i * 4))));
  }
  void Save(uint8_t* dst) const {
    for (int i = 0; i != 16; i += 4)
      vst1q_u8(dst + i * 4, vrev32q_u8(vreinterpretq_u8_u32(vld1q_u32(words + i))));
  }
  template<unsigned Offset>
  void LoadLeft(uint8_t* dst) const {
    static_assert(Offset < 64 && !(Offset & 3));
    constexpr unsigned skip = (Offset & 15) / 4;
    // No need to load, reverse and shift a whole slot for a short tail.
    if constexpr (skip >= 2) {
      const auto* src = words + Offset / 4;
      uint32x2_t tail;
      if constexpr (skip == 3)
        tail = vset_lane_u32(*src, vdup_n_u32(0), 1);
      else
        tail = vrev64_u32(vld1_u32(src));
      vst1q_u8(dst, vreinterpretq_u8_u32(vcombine_u32(vdup_n_u32(0), tail)));
      return;
    }
    const auto pairs = vrev64q_u32(vld1q_u32(words + (Offset / 16) * 4));
    auto lanes = vextq_u32(pairs, pairs, 2);
    if constexpr (skip) lanes = vextq_u32(vdupq_n_u32(0), lanes, 4 - skip);
    vst1q_u8(dst, vreinterpretq_u8_u32(lanes));
  }
};
}  // namespace ng2::nx
#endif
