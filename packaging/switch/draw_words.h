#pragma once

#include <cstdint>
#include <cstring>

namespace ng2::nx {

// Immutable CPU inputs to deko3d. The GPU shared block keeps its original
// offsets. DrawScratch assigns the same ID to 1D and 2D and keeps the
// volume and cube planes at their null IDs, even for inactive slots.
struct DrawWords {
  static constexpr uint32_t stride = 16 * sizeof(uint32_t);
  static constexpr uint32_t bytes = 2 * stride;
  static constexpr bool compact(uint32_t slots) {
    // Particle pairs copy the full prefix. High vertex slots also need it.
    return slots != 1 && !(slots >> 16);
  }

  static uint32_t word(const uint8_t* words, uint32_t offset) {
    if (offset >= 640 || (offset & 3u)) return 0;
    const uint32_t plane = offset >> 7;
    if (plane == 1 || plane == 2) return plane;
    const uint32_t pos = offset & 127;
    if (pos >= stride) return 0;
    uint32_t value;
    std::memcpy(&value, words + (plane == 4 ? stride : 0) + pos, sizeof(value));
    return value;
  }

  static uint32_t handle(const uint8_t* words, uint32_t texture, uint32_t sampler) {
    // The common case is a 2D image and sampler in the same slot.
    if (texture < stride && !(texture & 3u) && sampler == texture + 512) {
      uint32_t image, state;
      std::memcpy(&image, words + texture, 4);
      std::memcpy(&state, words + stride + texture, 4);
      return (image & 0xfffffu) | (state << 20);
    }
    return (word(words, texture) & 0xfffffu) | (word(words, sampler) << 20);
  }

  // Check the entire logical descriptor prefix in the Vulkan oracle,
  // including inactive slots and the two null descriptor planes.
  static bool matches(const uint8_t* words, const void* source, bool packed) {
    if (!packed) return !std::memcmp(words, source, 640);
    const auto* raw = static_cast<const uint8_t*>(source);
    for (unsigned offset = 0; offset < 640; offset += 4) {
      uint32_t value;
      std::memcpy(&value, raw + offset, sizeof(value));
      if (word(words, offset) != value) return false;
    }
    return true;
  }
};
}  // namespace ng2::nx
