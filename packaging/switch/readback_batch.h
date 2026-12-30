#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace ng2::nx {

// The two largest unscaled R32 levels account for 13,056 of the 13,110
// texels in a complete exposure batch. One 8 x 2 microtile is exactly
// one contiguous cache line, ordered as four texels of each row twice.
struct ReadbackTiles {
  static constexpr bool fits(unsigned w, unsigned h, unsigned rowWidth, unsigned x, unsigned y,
                             unsigned pitch, uint64_t bytes) {
    if ((w != 16 && w != 64) || w != h || rowWidth < w || x || y ||
        pitch < w || (pitch & 31u)) return false;
    return ((uint64_t(h - 1) / 32) * (pitch / 32) + (w + 31) / 32) * 4096 <= bytes;
  }
  // x and y are aligned to 8 columns and 2 rows, respectively.
  static constexpr uint64_t offset(unsigned x, unsigned y, unsigned pitch) {
    const uint64_t tile = (y >> 5) * uint64_t(pitch >> 5) + (x >> 5);
    return tile * 4096 + ((y & 16) << 7) + ((y & 14) << 7) +
           ((((y & 8) >> 2) + (x >> 3)) & 3) * 64;
  }
#if defined(__ARM_NEON)
  template<unsigned side>
  static void rows(uint8_t* dst, const uint8_t* src, unsigned rowWidth, unsigned pitch) {
    for (unsigned y = 0; y < side; y += 2) {
      const auto* top = src + size_t(y) * rowWidth * 4;
      const auto* bottom = top + size_t(rowWidth) * 4;
      // In a pair of rows only bit 7 can be set in the byte
      // offset within the four-line group. XOR selects each line.
      const auto first = offset(0, y, pitch);
      for (unsigned x = 0; x < side; x += 8) {
        auto* out = dst + (first ^ ((x & 24) << 3)) + (x >> 5) * 4096;
        auto a = vld1q_u8_x2(top + x * 4);
        auto b = vld1q_u8_x2(bottom + x * 4);
        vst1q_u8(out,      vrev32q_u8(a.val[0]));
        vst1q_u8(out + 16, vrev32q_u8(b.val[0]));
        vst1q_u8(out + 32, vrev32q_u8(a.val[1]));
        vst1q_u8(out + 48, vrev32q_u8(b.val[1]));
      }
    }
  }
  static void store(uint8_t* dst, const uint8_t* src, unsigned side, unsigned rowWidth, unsigned pitch) {
    if (side == 64) rows<64>(dst, src, rowWidth, pitch);
    else rows<16>(dst, src, rowWidth, pitch);
  }
#endif
};

// One completion point per submission. A later readback invalidates its
// coverage. Never signal the same fence again until the entire slot retires.
struct ReadbackCut {
  size_t covered = 0;

  bool arm(size_t items) {
    if (!items || covered) return false;
    covered = items;
    return true;
  }
  bool complete(size_t items) const { return covered && items == covered; }
};

// The worker only defers complete R32 images. Each request owns a
// different, monotonically allocated footprint in this slot's buffer.
// Take a copy of the batch when posting it to the render thread.
template <class Image, class Buffer>
struct ReadbackBatch {
  struct Copy {
    Image* image;
    const Buffer* buffer;
    uint64_t offset;
    uint32_t width, height, rowWidth;
  };
  std::array<Copy, 16> copies{};
  uint32_t count = 0;

  // TU3's brightness pyramid can interleave channels. A later request
  // invalidates this completion point regardless of the order or address.
  bool brightnessComplete() const {
    if (count != 15) return false;
    unsigned singles = 0, small = 0, mid = 0, large = 0;
    for (uint32_t i = 0; i < count; ++i) {
      if (copies[i].width != copies[i].height) return false;
      switch (copies[i].width) {
        case 1: ++singles; break;
        case 4: ++small; break;
        case 16: ++mid; break;
        case 64: ++large; break;
        default: return false;
      }
    }
    return singles == 6 && small == 3 && mid == 3 && large == 3;
  }

  // Reusing a source, or recycling any part of an output buffer, must
  // first snapshot the previous contents. Different buffers may start at 0.
  bool canAppend(const Copy& next) const {
    if (count == copies.size()) return false;
    for (uint32_t i = 0; i < count; ++i) {
      const auto& prior = copies[i];
      if (prior.image == next.image) return false;
      if (prior.buffer == next.buffer &&
          next.offset < prior.offset + uint64_t(prior.rowWidth) * prior.height * 4)
        return false;
    }
    return true;
  }

  template <class Encoder>
  void record(Encoder& encoder) const {
    if (!count) return;
    encoder.begin();
    for (uint32_t i = 0; i < count; ++i) encoder.copy(copies[i]);
    encoder.end(count);
  }
};
}  // namespace ng2::nx
