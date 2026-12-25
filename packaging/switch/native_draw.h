#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>

namespace ng2::nx {
// Fetch slots use MSB-first bits. The 24-byte descriptors straddle 64-byte
// blocks. Translating eight consecutive slots at a time needs only three bits.
constexpr uint32_t FetchBlocks(uint32_t mask) {
  uint32_t blocks = 0;
  for (int shift = 24; shift >= 0; shift -= 8) {
    uint32_t slots = mask >> shift;
    unsigned i = 3 * ((24 - shift) / 8);
    blocks |= (uint32_t(bool(slots & 0xe0)) | (uint32_t(bool(slots & 0x3c)) << 1) |
               (uint32_t(bool(slots & 0x07)) << 2)) << i;
  }
  return blocks;
}

struct DrawPacket {
  uint32_t data[7];
  unsigned bytes;
};

constexpr uint32_t RelocateFetch(uint32_t word) {
  return (word & 0x1fffffffu) + (((word >> 20) + 512) & 0x1000);
}

// A texture binding preserves the sampler fields already in the device
// descriptor and intersects the image's mip range with the sampler's.
struct TextureBinding {
  uint32_t data[6];
  uint32_t minMip;
};
inline TextureBinding BindTexture(const uint8_t* descriptor, const uint8_t* texture,
                                  unsigned minMip, unsigned maxMip) {
  uint32_t old[6], src[6];
  std::memcpy(old, descriptor, sizeof(old));
  std::memcpy(src, texture, sizeof(src));
  for (unsigned i = 0; i < 6; ++i) {
    old[i] = __builtin_bswap32(old[i]);
    src[i] = __builtin_bswap32(src[i]);
  }
  minMip = std::max(minMip, (src[4] >> 2) & 15);
  maxMip = std::min(maxMip, (src[4] >> 6) & 15);
  TextureBinding result{{
    (old[0] & 0x3ffc00) | (src[0] & ~0x3ffc00u),
    (old[1] & 0x800) | (RelocateFetch(src[1]) & ~0x800u),
    src[2],
    (old[3] & 0x7ff80000) | (src[3] & ~0x7ff80000u),
    (old[4] & ~0x3fcu) | ((minMip & 15) << 2) | (maxMip << 6),
    (old[5] & 0x1ff) | (RelocateFetch(src[5]) & ~0x1ffu)
  }, minMip};
  for (auto& word : result.data) word = __builtin_bswap32(word);
  return result;
}

// The ordinary TU3 immediate submission. Retain the exact command bytes and
// cursor for the application's resource and ring accounting. Special mode
// uses a second allocation, large draws can split and wrap, and dirty shader
// transitions still invoke the guest shader binder.
inline bool SimpleDraw(uint32_t count, uint32_t cursor, uint32_t limit, uint8_t flags) {
  return count <= 65535 && cursor && cursor <= limit && cursor <= 0xffffffe0 &&
         !(cursor & 3) && !(flags & 1);
}
inline DrawPacket MakePacket(bool indexed, uint32_t primitive, uint32_t start, uint32_t count,
                             uint32_t first, uint32_t format, uint32_t data,
                             uint8_t mode, uint8_t initiator) {
  uint32_t control = (initiator & 63u) | (mode ? 256u : 0u);
  DrawPacket packet{{0x2102, indexed ? 0 : start, indexed ? 0xc0032201u : 0xc0012201u,
                     control, count << 16, 0, 0}, indexed ? 28u : 20u};
  if (indexed) {
    const bool wide = format >> 31;
    const uint32_t addr = data + (first << (wide ? 2 : 1));
    packet.data[4] |= 6u | (wide ? 0x800u : 0u);
    packet.data[5] = RelocateFetch(addr);
    packet.data[6] = (count << unsigned(wide)) | ((format << 1) & 0xc0000000u);
  } else {
    packet.data[4] |= 0x80u | (primitive & 63u);
  }
  for (unsigned i = 0; i < packet.bytes / 4; ++i)
    packet.data[i] = __builtin_bswap32(packet.data[i]);
  return packet;
}
}  // namespace ng2::nx
