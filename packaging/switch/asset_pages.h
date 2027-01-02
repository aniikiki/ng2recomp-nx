#pragma once
#include "guest_store.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>

namespace ng2::nx {

// The SDK and TU3 stores clear cards by *virtual* address. A physical page
// can be written through any of the A, C and E views. The E view starts one
// page into physical RAM. Only the draw worker ever arms an asset. It arms
// each card once per load, before checking the actual bytes. A writer poisons
// every overlapping range until the next load, even if another view of the
// same page is bound later.
class AssetPages {
 public:
  static constexpr uint32_t page = 4096, pages = (512u << 20) / page;
  static constexpr uint32_t minBytes = 16384;
  struct Range {
    uint32_t address{}, bytes{};
    bool operator==(const Range&) const = default;
    bool valid() const {
      return address >= 2 * page && !(address % page) && bytes &&
             uint64_t(address) + bytes <= 0x1fd00000u;
    }
  };
  struct Proof {
    uint32_t load{}, firstCheck{};
    uint64_t frame{};
    Range main{}, mips{};
    uint64_t content{};

    constexpr Proof() = default;
    // Loading a set of meshes together otherwise synchronizes their
    // full comparisons every 32 or 64 frames. Advance the first one
    // only. Once aligned, keep the full cadence for each clean asset.
    constexpr Proof(uint32_t epoch, uint64_t now, Range data, Range levels,
                    uint64_t hash, uint32_t initialPeriod = 0)
        : load(epoch), frame(now), main(data), mips(levels), content(hash) {
      if (initialPeriod) {
        const uint32_t p = data.address / page;
        const uint32_t slot = ((p ^ (p >> 9)) * 2654435761u) >> 29;
        firstCheck = initialPeriod * (1u + ((slot - 1u - uint32_t(now / initialPeriod)) & 7u));
      }
    }
    constexpr bool fresh(uint64_t now, uint32_t period) const {
      const auto age = now - frame;
      return age < uint64_t(period) * 8 && (!firstCheck || age < firstCheck);
    }
    constexpr bool matches(uint32_t epoch, Range data, Range levels, uint64_t hash) const {
      return load == epoch && main == data && mips == levels && content == hash;
    }
  };
  enum class State : uint8_t { Untracked, Verify, Reuse, Dirty };
  // An XG packed 16-bit index buffer. Its draws may start in the
  // middle of a page. Tags for vertices and textures are disjoint.
  static constexpr uint32_t indexType = 0x20000002u;
  static constexpr uint32_t indexShape(uint32_t bytes) {
    return bytes >= page && !(bytes & 1u) && bytes <= pages * page
               ? 0x40000000u | bytes : 0;
  }
  struct IndexProof {
    uint32_t load{}, allocation{}, bytes{};
    uint64_t checked{};
  };
  // XG relocation identifies the allocation, not the current contents.
  // Always require a subsequent exact match for the completed load.
  void relocated(uint32_t load, uint32_t address, uint32_t shape) {
    if (!(load & 1) || !shape || !Range{address, minBytes}.valid()) return;
    owners_[address / page].store(owner(load - 1, shape), std::memory_order_release);
  }
  // Some packs arrive after the loading screen. Register a new start page
  // at most once in this load. Never replace an active owner, clear a dirty
  // mark or touch the worker's armed_ state from the streaming thread.
  void streamed(uint8_t* base, uint32_t load, uint32_t address, uint32_t bytes, uint32_t shape) {
    written(base, address, bytes);
    if (!load || (load & 1u) || !bytes || !shape || !Range{address, minBytes}.valid()) return;
    auto& slot = owners_[address / page];
    auto prev = slot.load(std::memory_order_relaxed);
    if (uint32_t(prev >> 32) >= load) return;
    slot.compare_exchange_strong(prev, owner(load, shape), std::memory_order_release,
                                 std::memory_order_relaxed);
  }
  static constexpr uint32_t blockShape(unsigned format, unsigned width, unsigned height) {
    // TU3 BC1 and BC3, dimensions as stored in the fetch descriptor.
    return 0x80000000u | ((format & 63u) << 24) | ((width & 4095u) << 12) | (height & 4095u);
  }
  static void guestWrite(uint8_t* base, uint32_t address, uint32_t bytes) {
    if (address < 0xa0000000u || !bytes) return;
    const auto end = std::min<uint64_t>(uint64_t(address) + bytes, 1ull << 32);
    for (uint64_t p = address >> 12; (p << 12) < end; ++p)
      MarkGuestStore(base, uint32_t(p << 12));
  }
  static void written(uint8_t* base, uint32_t address, uint32_t bytes) {
    if (!bytes || address >= pages * page) return;
    const auto end = std::min<uint64_t>(uint64_t(address) + bytes, pages * page);
    for (unsigned p = address / page; p * page < end; ++p)
      __atomic_store_n(StoreCards(base) + 0xa0000u + p, uint8_t{0}, __ATOMIC_RELAXED);
  }

  // Only the two-page BC1 and BC3 base levels can use the smaller
  // threshold. A packed mesh or a partial page keeps its usual checks.
  static constexpr bool smallTexture(uint32_t shape, Range main, Range mips) {
    const auto tag = shape & 0xff000000u;
    return main.bytes == 2 * page && !(mips.bytes % page) &&
           (tag == blockShape(18, 0, 0) || tag == blockShape(20, 0, 0));
  }

  // Revalidate at the original phase after at most eight due checks.
  // A load, changed shape, cold range or invalid alias never supplies proof.
  State check(uint8_t* base, uint32_t load, uint32_t shape, uint64_t frame,
              uint32_t period, const Proof& proof, Range main, Range mips, uint64_t content) {
    if (!load || (load & 1) || !shape || !main.valid() ||
        (main.bytes < minBytes && !smallTexture(shape, main, mips)) ||
        (mips.bytes && !mips.valid()) ||
        owners_[main.address / page].load(std::memory_order_acquire) != owner(load, shape))
      return State::Untracked;
    const bool previous = proof.matches(load, main, mips, content);
    auto* cards = StoreCards(base);
    if (!clean(cards, main, load, previous) || (mips.bytes && !clean(cards, mips, load, previous)))
      return State::Dirty;
    return previous && proof.fresh(frame, period) ? State::Reuse : State::Verify;
  }

  // The cache owns the exact draw key and checks the upload generation
  // before calling this. Publish the next proof only after comparing
  // the guest bytes with that upload's original, unswapped contents.
  State checkIndices(uint8_t* base, uint32_t load, Range allocation,
                     Range slice, uint64_t frame, const IndexProof& proof) {
    const auto shape = indexShape(allocation.bytes);
    if (!load || (load & 1) || !shape || !allocation.valid() ||
        slice.address < allocation.address || (slice.address & 1) ||
        !slice.bytes || (slice.bytes & 1) ||
        uint64_t(slice.address) + slice.bytes > allocation.address + allocation.bytes ||
        owners_[allocation.address / page].load(std::memory_order_acquire) != owner(load, shape))
      return State::Untracked;
    const bool previous = proof.load == load && proof.allocation == allocation.address &&
                          proof.bytes == allocation.bytes;
    auto* cards = StoreCards(base);
    // An unlock/relocation can invalidate only the descriptor's base page.
    // Check it as well as every page touched by the draw and its predecessor.
    if ((slice.address >> 12) > (allocation.address >> 12) + 1 &&
        !clean(cards, {allocation.address, 1}, load, previous))
      return State::Dirty;
    if (!clean(cards, slice, load, previous)) return State::Dirty;
    return previous && frame - proof.checked < 16 ? State::Reuse : State::Verify;
  }

 private:
  static constexpr uint64_t owner(uint32_t load, uint32_t shape) {
    return (uint64_t(load) << 32) | shape;
  }
  bool clean(uint8_t* cards, Range r, uint32_t load, bool previous) {
    // dcbz and stvx are at most 32 bytes. Include a store that starts
    // before the page and ends inside it, without adding a branch to
    // every recompiled store.
    const auto last = (r.address + r.bytes - 1) >> 12;
    const auto first = (r.address >> 12) - 1;
    uint8_t bits = 1;
    for (auto i = first; i <= last; ++i) {
      if (!previous && armed_[i] != load) {
        armed_[i] = load;
        __atomic_store_n(cards + 0xa0000u + i, uint8_t{1}, __ATOMIC_RELAXED);
        __atomic_store_n(cards + 0xc0000u + i, uint8_t{1}, __ATOMIC_RELAXED);
        __atomic_store_n(cards + 0xe0000u + i - 1, uint8_t{1}, __ATOMIC_RELAXED);
      } else {
        bits &= __atomic_load_n(cards + 0xa0000u + i, __ATOMIC_RELAXED);
        bits &= __atomic_load_n(cards + 0xc0000u + i, __ATOMIC_RELAXED);
        bits &= __atomic_load_n(cards + 0xe0000u + i - 1, __ATOMIC_RELAXED);
      }
    }
    return bits != 0;
  }
  std::array<std::atomic<uint64_t>, pages> owners_{};
  std::array<uint32_t, pages> armed_{};
};

}  // namespace ng2::nx
