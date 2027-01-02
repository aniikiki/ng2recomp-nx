#pragma once

#include "asset_pages.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>

namespace ng2::nx {
// TU3 837672D8, ordinary non-wrapping state writer. The caller only
// consumes the ring and cursor. Leave the multi-target loop to TU3.
struct DrawStatePacket {
  static constexpr uint32_t maxBytes = 23 * sizeof(uint32_t);
  template<class Read>
  static uint32_t write(uint8_t* out, uint64_t dirty, uint64_t enabled, Read load) {
    const uint64_t active = dirty & enabled;
    uint32_t words = 0;
    auto put = [&](uint32_t x) {
      const auto be = __builtin_bswap32(x);
      std::memcpy(out + (words++) * 4, &be, 4);
    };
    uint32_t depth = ~0u, mask = ~0u, flags = ~0u;
    if (dirty & 0x100) {
      const uint32_t value = load(10560);
      const uint32_t adjusted = (load(11844) & 0xe0000) ? value : value & ~1u;
      put(0x2203);
      put(adjusted);
      if (value != adjusted && (load(10940) & 0x40000000)) depth = value;
    }
    if (active & (1ull << 57)) {
      const uint32_t value = load(10368);
      put(0x2000);
      put(value);
      mask = (load(13168) & 0x3fff) | (value & ~0x3fffu);
    }
    if (active & (1ull << 37)) {
      put(0x2104);
      put(load(10460));
      flags = 0;
    }
    if ((depth & mask & flags) != ~0u) {
      put(0xc0006100); put(0);
      put(0xc0006000); put(0x15555555);
      auto restore = [&](uint32_t reg, uint32_t value) {
        if (value != ~0u) {
          put(0xc0012d01); put(reg); put(value);
        }
      };
      restore(0x40203, depth);
      restore(0x40000, mask);
      restore(0x40104, flags);
      put(0xc0006000); put(load(12700));
      put(0xc0006100); put(load(12704));
    }
    return words * 4;
  }
};

// Fetch slots use MSB-first bits. The 24-byte descriptors straddle 64-byte
// blocks. Translating eight consecutive slots at a time needs only three bits.
inline constexpr auto kFetchGroup = [] {
  std::array<uint8_t, 256> table{};
  for (unsigned i = 0; i != table.size(); ++i)
    table[i] = bool(i & 0xe0) | (unsigned(bool(i & 0x3c)) << 1) | (unsigned(bool(i & 7)) << 2);
  return table;
}();

constexpr uint32_t FetchBlocks(uint32_t mask) {
  if (!mask) return 0;
  const uint32_t first = kFetchGroup[mask >> 24];
  if (!(mask & 0xffffff)) return first;
  return first | (kFetchGroup[uint8_t(mask >> 16)] << 3) |
         (kFetchGroup[uint8_t(mask >> 8)] << 6) | (kFetchGroup[uint8_t(mask)] << 9);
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
  // Preserve the descriptor in PPC order. Only addresses and the mip
  // limits need arithmetic. The sampler masks are compile-time constants.
  const auto swap = [](uint32_t x) { return __builtin_bswap32(x); };
  const auto keep = [&](int i, uint32_t mask, uint32_t image) {
    return (old[i] & swap(mask)) | (image & ~swap(mask));
  };
  const uint32_t range = swap(src[4]);
  minMip = std::max(minMip, (range >> 2) & 15);
  maxMip = std::min(maxMip, (range >> 6) & 15);
  TextureBinding result{{
    keep(0, 0x3ffc00, src[0]),
    keep(1, 0x800, swap(RelocateFetch(swap(src[1])))),
    src[2],
    keep(3, 0x7ff80000, src[3]),
    keep(4, ~0x3fcu, swap(((minMip & 15) << 2) | (maxMip << 6))),
    keep(5, 0x1ff, swap(RelocateFetch(swap(src[5]))))
  }, minMip};
  return result;
}

// The material loop has the device, stage and resource in local registers.
// The device is in ordinary virtual memory, the textures may be physical.
// Translate each resource field with the same view bias as the D3D hook.
// A retirement or unbind must see the original registers and memory.
struct StageTexture {
  uint8_t* device;
  uint8_t* descriptor;
  uint8_t* object;
  uint8_t* stampDst;
  uint32_t previous, stamp, texture;
  uint64_t mask;
  TextureBinding binding;

  static uint32_t word(const uint8_t* p) {
    uint32_t x;
    std::memcpy(&x, p, sizeof(x));
    return __builtin_bswap32(x);
  }
  template<class Memory>
  bool prepare(const Memory& memory, uint32_t dev, uint32_t slot, uint32_t tex, uint64_t dirty) {
    if (slot >= 26 || !tex || tex > 0xffcfffccu || dev > 0x9fffc000u) return false;
    device = memory.virtualBase + dev;
    object = device + 12536 + slot * 4;
    previous = word(object);
    if (previous > 0xffcffff4u) return false;
    stamp = previous ? word(device + 10908) : 0;
    if (previous && !stamp && (word(device + 10912) & word(memory.Virtual(previous)))) return false;
    if (stamp) stampDst = memory.Virtual(previous + 8);
    descriptor = device + 0x480 + slot * 24;
    binding = BindTexture(descriptor, memory.Virtual(tex + 28), device[11942 + slot], device[11968 + slot]);
    texture = __builtin_bswap32(tex);
    std::memcpy(&mask, device + 24, sizeof(mask));
    mask |= __builtin_bswap64(dirty);
    return true;
  }
  template<class Notify>
  void publish(uint8_t* base, Notify notify) const {
    std::memcpy(descriptor, binding.data, sizeof(binding.data));
    notify(binding.data[1]);
    std::memcpy(device + 24, &mask, sizeof(mask));
    std::memcpy(object, &texture, sizeof(texture));
    if (stamp) {
      const uint32_t value = __builtin_bswap32(stamp);
      std::memcpy(stampDst, &value, sizeof(value));
      AssetPages::guestWrite(base, previous + 8, sizeof(value));
    }
  }
  bool matches(uint32_t result) const {
    return result == binding.minMip && !std::memcmp(descriptor, binding.data, sizeof(binding.data)) &&
        !std::memcmp(device + 24, &mask, sizeof(mask)) && !std::memcmp(object, &texture, sizeof(texture)) &&
        (!stamp || word(stampDst) == stamp);
  }
};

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
