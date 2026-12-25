#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace ng2::nx {
// Single writer on the draw worker. The CPU copy is the original byte
// stream. The GPU receives the swapped indices once, in a separate buffer.
// Pages referenced by pending draws may only grow, never be overwritten.
class IndexCache {
 public:
  static constexpr uint32_t pageBytes = 256 * 1024;
  static constexpr uint32_t pages = 8;
  static constexpr uint32_t capacity = pages * pageBytes;
  static constexpr uint32_t minBytes = 1024;
  static constexpr uint32_t maxBytes = 64 * 1024;
  static constexpr uint32_t miss = capacity;

  // Save the largest vertex referenced by a 16-bit strip at conversion
  // time. Restart markers remain in the GPU copy and never fetch a vertex.
  // A cache hit has already compared every byte against this exact copy.
  static constexpr uint16_t unavailable = 0xffff;
  static uint16_t convertStrip(uint8_t* out, const uint8_t* in, uint32_t count) {
    if (!count) return unavailable;
    uint16_t high = 0;
#if defined(__aarch64__) && defined(__ARM_NEON)
    auto maxima = vdupq_n_u16(0);
    while (count >= 8) {
      const auto v = vrev16q_u8(vld1q_u8(in));
      vst1q_u8(out, v);
      const auto ids = vreinterpretq_u16_u8(v);
      maxima = vmaxq_u16(maxima, vbicq_u16(ids, vceqq_u16(ids, vdupq_n_u16(unavailable))));
      count -= 8;
      in += 16;
      out += 16;
    }
    high = vmaxvq_u16(maxima);
#endif
    for (; count; --count, in += 2, out += 2) {
      uint16_t value;
      std::memcpy(&value, in, 2);
      value = __builtin_bswap16(value);
      std::memcpy(out, &value, 2);
      if (value != unavailable && value > high) high = value;
    }
    return high;
  }

  struct Result {
    uint32_t offset = miss;
    bool reused = false;
    uint16_t maximum = unavailable;
  };

  // Only after the slot's GPU fence has completed.
  void retire(uint32_t slot) {
    for (auto& page : pool_) page.slots &= ~(1u << slot);
  }

  Result store(uint32_t slot, uint32_t address, const uint8_t* data, uint32_t size,
               uint8_t* shadow, uint8_t* mapped) {
    if (size < minBytes || size > maxBytes || (size & 1) || slot >= 3) return {};
    auto& ways = directory_[(address * 0x9e3779b1u) >> 23];
    Entry* replace = nullptr;
    for (auto& e : ways) {
      auto& page = pool_[e.offset / pageBytes];
      if (e.generation != page.generation || !e.size) {
        replace = &e;
      } else if (e.address == address && e.size == size) {
        // No frame-based freshness guesses. Even a single changed byte
        // invalidates a hit. The old entry can still be in use by the GPU.
        if (std::memcmp(data, shadow + e.offset, size) != 0) {
          e.size = 0;
          return {};
        }
        page.slots |= 1u << slot;
        return {e.offset, true, e.maximum};
      }
    }
    if (!replace) return {};
    const auto aligned = (size + 15u) & ~15u;
    if (pool_[active_].used + aligned > pageBytes) {
      uint32_t i = 1;
      for (; i <= pages; ++i) {
        const auto next = (active_ + i) % pages;
        auto& page = pool_[next];
        if (page.slots) continue;
        active_ = next;
        page.used = 0;
        ++page.generation;
        break;
      }
      if (i > pages) return {};
    }
    auto& page = pool_[active_];
    const uint32_t offset = active_ * pageBytes + page.used;
    std::memcpy(shadow + offset, data, size);
    // Do not let the compiler substitute a second read of guest memory.
    std::atomic_signal_fence(std::memory_order_seq_cst);
    const auto maximum = convertStrip(mapped + offset, shadow + offset, size / 2);
    page.used += aligned;
    page.slots |= 1u << slot;
    *replace = {address, size, offset, maximum, page.generation};
    return {offset, false, maximum};
  }

 private:
  struct Entry {
    uint32_t address, size, offset;
    uint16_t maximum;
    uint64_t generation;
  };
  struct Page {
    uint32_t used, slots;
    uint64_t generation;
  };
  std::array<std::array<Entry, 4>, 512> directory_{};
  std::array<Page, pages> pool_{};
  uint32_t active_ = 0;
};
}  // namespace ng2::nx
