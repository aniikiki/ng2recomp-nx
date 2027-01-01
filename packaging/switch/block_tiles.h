#pragma once
#include <cstdint>
#include <cstring>

namespace ng2::nx {

// Xenos BC textures have 32 x 32 blocks per tile. After factoring out
// the row, each group of eight blocks has the same gather pattern.
// Sixteen adjacent output bytes come from one aligned source span.
template<unsigned Bytes> struct BlockTiles {
  static_assert(Bytes == 8 || Bytes == 16);
  static constexpr unsigned tileSize = 32 * 32 * Bytes;
  static constexpr unsigned logBytes = Bytes == 8 ? 3 : 4;

  static void group(uint8_t* out, const uint8_t* src) {
    std::memcpy(out,      src,       16);
    std::memcpy(out + 16, src + 32,  16);
    std::memcpy(out + 32, src + 256, 16);
    std::memcpy(out + 48, src + 288, 16);
    if constexpr (Bytes == 16) {
      std::memcpy(out + 64,  src + 512, 16);
      std::memcpy(out + 80,  src + 544, 16);
      std::memcpy(out + 96,  src + 768, 16);
      std::memcpy(out + 112, src + 800, 16);
    }
  }

  // Reject incomplete rows, nonzero offsets and truncated backing before
  // touching the destination. Use the ordinary copier for these cases.
  template<class Address>
  static bool copy(uint32_t width, uint32_t height, uint32_t pitch, uint32_t x, uint32_t y,
                   const uint8_t* src, uint64_t size, uint8_t* out, Address address) {
    if (x || y || !width || !height || width % 32 || pitch % 32 ||
        width > pitch || pitch > 8192 || height > 8192) return false;
    const auto need = (uint64_t((height - 1) / 32) * pitch + width) * (32 * Bytes);
    if (need > size) return false;
    for (uint32_t row = 0; row < height; ++row) {
      const auto line = uint32_t(address(0, row, pitch, logBytes));
      // Row bit 3 XORs bit 1 of the four-group index. It does
      // not change the 16-byte offsets inside an eight-block group.
      const auto base = line & ~192u;
      const auto swap = line & 128u;
      for (uint32_t block = 0; block < width; block += 32) {
        const auto* p = src + base + uint64_t(block) * (32 * Bytes);
        group(out,                   p + swap);
        group(out +  8 * Bytes,      p + (swap + 64));
        group(out + 16 * Bytes,      p + (swap ^ 128));
        group(out + 24 * Bytes,      p + (swap ^ 192));
        out += 32 * Bytes;
      }
    }
    return true;
  }
};
}  // namespace ng2::nx
