#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace ng2::nx {
// Convert slot 95 of the five skinned TU3 layouts, never the live pose.
// Positions and 11:11:10 normals are words. UV and weight pairs are two
// half words. Preserve byte indices, padding, half NaNs and signed zeros.
struct SkinStream {
  static constexpr bool accepts(unsigned s) {
    return s == 28 || s == 32 || s == 36 || s == 44 || s == 48;
  }
  static constexpr unsigned flip(unsigned word, unsigned stride) {
    if (word < 3) return 3;
    if (word == 3 || word == stride / 4 - 1) return 0;
    if ((word == 4 && stride != 28) || (stride >= 44 && word == stride / 4 - 3)) return 3;
    return 1;
  }

  template <unsigned stride>
  static unsigned packLayout(uint8_t* out, const uint8_t* src, unsigned bytes) {
    static_assert(accepts(stride));
    static constexpr auto order = [] {
      std::array<uint8_t, stride> result{};
      for (unsigned i = 0; i < stride; ++i) result[i] = i ^ flip(i / 4, stride);
      return result;
    }();
    unsigned joints = 0;
    for (; bytes >= stride; bytes -= stride, src += stride, out += stride) {
      // Both IDs count, even when the second weight is signed zero.
      // Bounds include unreferenced vertices, so a different strip
      // on the same stream can never need a larger palette.
      joints = std::max(joints, 1u + std::max(src[14], src[15]));
#if defined(__aarch64__)
      // Overlap the last vector within this vertex, never into the next one.
      auto convert = [&](unsigned at) {
        const auto lanes = vsubq_u8(vld1q_u8(order.data() + at), vdupq_n_u8(at));
        vst1q_u8(out + at, vqtbl1q_u8(vld1q_u8(src + at), lanes));
      };
      convert(0);
      if constexpr (stride > 32) convert(16);
      convert(stride - 16);
#else
      for (unsigned i = 0; i < stride; ++i) out[i] = src[order[i]];
#endif
    }
    return joints;
  }

  static unsigned pack(uint8_t* out, const uint8_t* src, unsigned bytes, unsigned stride) {
    switch (stride) {
      case 28: return packLayout<28>(out, src, bytes);
      case 32: return packLayout<32>(out, src, bytes);
      case 36: return packLayout<36>(out, src, bytes);
      case 44: return packLayout<44>(out, src, bytes);
      case 48: return packLayout<48>(out, src, bytes);
      default: return 0;
    }
  }

  // D7 has two packed normals and three UV pairs instead of joint
  // indices. Its converted vertices must never alias a 32-byte skin.
  static void packRigid(uint8_t* out, const uint8_t* src, unsigned bytes) {
    for (; bytes >= 32; src += 32, out += 32, bytes -= 32) {
#if defined(__aarch64__)
      static constexpr uint8_t order[] = {1,0,3,2,5,4,7,6,9,8,11,10,15,14,13,12};
      vst1q_u8(out, vrev32q_u8(vld1q_u8(src)));
      vst1q_u8(out + 16, vqtbl1q_u8(vld1q_u8(src + 16),vld1q_u8(order)));
#else
      for (unsigned i = 0; i < 32; ++i)
        out[i] = src[i ^ (i >= 16 && i < 28 ? 1 : 3)];
#endif
    }
  }

  // All writes to the renderer's shadow are stamped, including overlapping
  // updates through another descriptor. No change to guest write detection.
  // A page can be appended to while pinned but never overwritten.
  static constexpr unsigned pageSize = 1024 * 1024, pages = 8, capacity = pages * pageSize;
  static constexpr unsigned miss = capacity;
  static constexpr unsigned tag = 0x80000000u;
  struct Entry {
    uint32_t address, bytes, stride, offset, generation, joints;
    uint64_t stamp;
  };
  struct Page { uint32_t used, slots, generation; };
  std::array<Page, pages> pool{};
  std::array<std::array<Entry, 4>, 256> directory{};
  std::array<uint8_t, 256> recent{};
  unsigned cursor = 0;
  void retire(unsigned slot) {
    for (auto& page : pool) page.slots &= ~(1u << slot);
  }

  template<typename Valid, typename Read>
  unsigned lookup(unsigned slot, uint32_t address, unsigned size, unsigned stride, uint64_t stamp,
                  Valid valid, Read read, uint8_t* dst, bool& reused, unsigned& joints, bool rigid = false) {
    joints = 256;
    reused = false;
    if (!dst || slot >= 3 || !accepts(stride) || size < stride || size > pageSize) return miss;
    if (rigid && stride != 32) return miss;
    const unsigned layout = rigid ? 0x100u | stride : stride;
    const auto bytes = size - size % stride;
    const unsigned hash = (address * 0x9e3779b1u) >> 24;
    auto& bucket = directory[hash];
    auto& first = recent[hash];
    Entry* next = nullptr;
    // Adjacent materials tend to share the last stream. Still check page
    // generation, overlapping writes and pin the page in the current slot.
    for (unsigned i = 0; i < bucket.size(); ++i) {
      auto& item = bucket[(first+i) & 3];
      auto& page = pool[item.offset / pageSize];
      if (!item.bytes || page.generation != item.generation) {
        if (!next) next = &item;
      } else if (item.address == address && item.bytes == bytes && item.stride == layout) {
        if (valid(address, bytes, item.stamp)) {
          first = uint8_t(&item - bucket.data());
          page.slots |= 1u << slot;
          item.stamp = stamp;
          joints = item.joints;
          reused = true;
          return item.offset;
        }
        next = &item;
        break;
      }
    }
    if (!next) next = &bucket[(first+1) & 3];
    const auto need = (bytes + 63u) & ~63u;
    for (unsigned n = 0; n < pages; ++n) {
      auto idx = (cursor + n) % pages;
      auto& page = pool[idx];
      if (need > pageSize - page.used) {
        if (page.slots) continue;
        page.used = 0;
        ++page.generation;
      }
      const auto offset = idx * pageSize + page.used;
      if (rigid) {
        joints = 0;
        packRigid(dst + offset, read(address, bytes), bytes);
      } else {
        joints = pack(dst + offset, read(address, bytes), bytes, stride);
      }
      page.used += need;
      page.slots |= 1u << slot;
      *next = {address, bytes, layout, offset, page.generation, joints, stamp};
      first = uint8_t(next - bucket.data());
      cursor = idx;
      return offset;
    }
    return miss;
  }
};
}  // namespace ng2::nx
