#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace ng2::nx {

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
