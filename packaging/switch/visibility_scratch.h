#pragma once

#if defined(__aarch64__)
#include <arm_neon.h>
#include <cstdint>

namespace ng2::nx {
// The two visibility tests write individual float bit patterns before
// building VMX vectors with lvlx. Keep the four slots in native word order.
struct VisibilityScratch {
  alignas(16) uint32_t words[16];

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
