#pragma once

#include "asset_pages.h"
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace ng2::nx {
// Independent arenas can share the frame-slot pinning protocol without
// evicting one another's input snapshots.
template<unsigned Pages>
class IndexPages {
 public:
  static constexpr uint32_t pageBytes = 256 * 1024;
  static constexpr uint32_t pages = Pages;
  static constexpr uint32_t capacity = pages * pageBytes;
  static constexpr uint32_t minBytes = 1024;
  static constexpr uint32_t maxBytes = 64 * 1024;
  static constexpr uint32_t miss = capacity;

  // Only after the slot's GPU fence has completed.
  void retire(uint32_t slot) {
    for (auto& page : pool_) page.slots &= ~(1u << slot);
  }

  uint64_t generation(unsigned offset) const { return pool_[offset / pageBytes].generation; }

  // Derived strips live in the same append-only pages. A page may be
  // reused only after the last command referencing either view retires.
  bool pin(unsigned slot, uint32_t offset, uint64_t expected) {
    if (offset / pageBytes >= limit_ || slot >= 3 || generation(offset) != expected) return false;
    pool_[offset / pageBytes].slots |= 1u << slot;
    return true;
  }
  uint32_t reserve(unsigned slot, unsigned size) {
    if (!size || slot >= 3 || size > maxBytes) return miss;
    const auto aligned = (size + 15u) & ~15u;
    if (pool_[active_].used + aligned > pageBytes) {
      uint32_t i = 1;
      for (; i <= limit_; ++i) {
        auto next = active_ + i;
        if (next >= limit_) next -= limit_;
        auto& page = pool_[next];
        if (page.slots) continue;
        active_ = next;
        page.used = 0;
        ++page.generation;
        break;
      }
      if (i > limit_) return miss;
    }
    auto& page = pool_[active_];
    const uint32_t offset = active_ * pageBytes + page.used;
    page.used += aligned;
    page.slots |= 1u << slot;
    return offset;
  }

 protected:
  struct Page {
    uint32_t used, slots;
    uint64_t generation;
  };
  std::array<Page, pages> pool_{};
  uint32_t active_ = 0, limit_ = pages;
};

// Single writer on the draw worker. The CPU copy is the original byte
// stream. The GPU receives the swapped indices once, in a separate buffer.
// Pages referenced by pending draws may only grow, never be overwritten.
// Static strips can pin all twelve original pages while the camera turns.
// Allow four more pages for newly visible and derived strips. Never grow
// or replace the buffers after issuing a view into either allocation.
class IndexCache : public IndexPages<16> {
 public:
  static constexpr uint32_t fallbackCapacity = 12 * pageBytes;
  bool useSmallerPool() {
    if (active_ || pool_[0].used) return false;
    limit_ = fallbackCapacity / pageBytes;
    return true;
  }

  static bool sameBytes(const uint8_t* a, const uint8_t* b, uint32_t bytes) {
#if defined(__aarch64__) && defined(__ARM_NEON)
    // Reuse only needs equality. Reduce once per 128 bytes and keep all
    // loads inside the supplied ranges, including unaligned guest data.
    for (; bytes >= 128; bytes -= 128, a += 128, b += 128) {
      uint8x16_t x0{}, x1{}, x2{}, x3{};
      for (unsigned i = 0; i < 128; i += 64) {
        x0 = vorrq_u8(x0, veorq_u8(vld1q_u8(a+i), vld1q_u8(b+i)));
        x1 = vorrq_u8(x1, veorq_u8(vld1q_u8(a+i+16), vld1q_u8(b+i+16)));
        x2 = vorrq_u8(x2, veorq_u8(vld1q_u8(a+i+32), vld1q_u8(b+i+32)));
        x3 = vorrq_u8(x3, veorq_u8(vld1q_u8(a+i+48), vld1q_u8(b+i+48)));
      }
      const auto any = vorrq_u8(vorrq_u8(x0, x1), vorrq_u8(x2, x3));
      if (vmaxvq_u32(vreinterpretq_u32_u8(any))) return false;
    }
#endif
    return !bytes || std::memcmp(a, b, bytes) == 0;
  }

  // Save both ends of the vertex range of a 16-bit strip at conversion
  // time. Restart markers remain in the GPU copy and never fetch a vertex.
  // A cache hit has already compared every byte against this exact copy.
  static constexpr uint16_t unavailable = 0xffff;
  static uint16_t convertStrip(uint8_t* out, const uint8_t* in, uint32_t count, uint16_t* minimum = nullptr) {
    if (!count) {
      if (minimum) *minimum = 0;
      return unavailable;
    }
    uint16_t high = 0, low = unavailable;
#if defined(__aarch64__) && defined(__ARM_NEON)
    auto maxima = vdupq_n_u16(0);
    auto minima = vdupq_n_u16(unavailable);
    // In the maximum reduction, adding one modulo 2^16 maps the
    // restart marker to zero and keeps the order of every real index.
    // Keep both halves independent until the last pair of vectors.
    if (count >= 16) {
      auto low2 = minima, high2 = maxima;
      do {
        const auto a = vrev16q_u8(vld1q_u8(in));
        const auto b = vrev16q_u8(vld1q_u8(in + 16));
        vst1q_u8(out, a);
        vst1q_u8(out + 16, b);
        const auto first = vreinterpretq_u16_u8(a);
        const auto second = vreinterpretq_u16_u8(b);
        minima = vminq_u16(minima, first);
        low2 = vminq_u16(low2, second);
        maxima = vmaxq_u16(maxima, vaddq_u16(first, vdupq_n_u16(1)));
        high2 = vmaxq_u16(high2, vaddq_u16(second, vdupq_n_u16(1)));
        count -= 16;
        in += 32;
        out += 32;
      } while (count >= 16);
      maxima = vmaxq_u16(maxima, high2);
      minima = vminq_u16(minima, low2);
    }
    if (count >= 8) {
      const auto v = vrev16q_u8(vld1q_u8(in));
      vst1q_u8(out, v);
      const auto ids = vreinterpretq_u16_u8(v);
      minima = vminq_u16(minima, ids);
      maxima = vmaxq_u16(maxima, vaddq_u16(ids, vdupq_n_u16(1)));
      count -= 8;
      in += 16;
      out += 16;
    }
    const unsigned last = vmaxvq_u16(maxima);
    high = last ? last - 1 : 0;
    low = vminvq_u16(minima);
#endif
    for (; count; --count, in += 2, out += 2) {
      uint16_t value;
      std::memcpy(&value, in, 2);
      value = __builtin_bswap16(value);
      std::memcpy(out, &value, 2);
      if (value < low) low = value;
      if (value != unavailable && value > high) high = value;
    }
    if (minimum) *minimum = low == unavailable ? 0 : low;
    return high;
  }

  struct Result {
    uint32_t offset = miss;
    bool reused = false;
    uint16_t maximum = unavailable;
    uint16_t minimum = 0;
  };

  template<class Qualify = std::nullptr_t>
  Result store(uint32_t slot, uint32_t address, const uint8_t* data, uint32_t size,
               uint8_t* shadow, uint8_t* mapped, bool smallStrip = false, Qualify qualify = nullptr) {
    if (size < (smallStrip ? 64u : minBytes) || size > maxBytes || (size & 1) || slot >= 3) return {};
    auto& ways = directory_[(address * 0x9e3779b1u) >> 23];
    Entry* replace = nullptr;
    for (auto& e : ways) {
      auto& page = pool_[e.offset / pageBytes];
      if (e.generation != page.generation || !e.size) {
        replace = &e;
      } else if (e.address == address && e.size == size) {
        bool resident = false;
        AssetPages::IndexProof next{};
        if constexpr (!std::is_same_v<Qualify, std::nullptr_t>) {
          if (size >= minBytes) resident = qualify(e.proof, next);
        }
        if (!resident) {
          if (!sameBytes(data, shadow + e.offset, size)) {
            // Even a single changed byte invalidates a hit. The old
            // entry can still be in use by the GPU.
            e.size = 0;
            e.proof = {};
            return {};
          }
          e.proof = next;
        }
        page.slots |= 1u << slot;
        return {e.offset, true, e.maximum, e.minimum};
      }
    }
    if (!replace) return {};
    const auto offset = reserve(slot, size);
    if (offset == miss) return {};
    std::memcpy(shadow + offset, data, size);
    // Do not let the compiler substitute a second read of guest memory.
    std::atomic_signal_fence(std::memory_order_seq_cst);
    uint16_t minimum;
    const auto maximum = convertStrip(mapped + offset, shadow + offset, size / 2, &minimum);
    *replace = {address, size, offset, maximum, minimum, generation(offset), {}};
    return {offset, false, maximum, minimum};
  }

 private:
  struct Entry {
    uint32_t address, size, offset;
    uint16_t maximum, minimum;
    uint64_t generation;
    AssetPages::IndexProof proof;
  };
  std::array<std::array<Entry, 4>, 512> directory_{};
};
}  // namespace ng2::nx
