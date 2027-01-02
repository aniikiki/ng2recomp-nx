#pragma once

#include <cstdint>
#include <array>

namespace ng2::nx {
// Multiple sampler layouts can address the same BC data. Share a hash
// only within the draw worker's current read epoch. Any unlock, resolve
// or new frame ends that epoch. A mip allocation is a separate range.
class TextureChecks {
  struct Entry {
    uint64_t epoch = 0, hash = 0;
    uint32_t address = 0, bytes = 0;
  };
  std::array<Entry, 256> cache{};
  uint64_t epoch = 1, frame = 0, sequence = 0;
 public:
  void invalidate() { ++epoch; }
  template<class Read>
  uint64_t check(uint64_t now, uint64_t seq, uint32_t address, uint32_t bytes, bool& reused, Read read) {
    if (now != frame || seq != sequence) {
      invalidate();
      frame = now;
      sequence = seq;
    }
    auto& item = cache[((address >> 12) * 2654435761u) >> 24];
    reused = item.epoch == epoch && item.address == address && item.bytes == bytes;
    if (!reused) item = {epoch, read(), address, bytes};
    return item.hash;
  }
};

constexpr bool CheckStableTexture(uint64_t frame, uint64_t last, uint64_t key, uint64_t period) {
  return ((frame + (key >> 59)) % period == 0 && last != frame) || frame - last >= 2 * period;
}
// TU3 also keeps many BC1/BC3 stage surfaces without a separate mip
// allocation. Only those large, single-level 2D blocks enter early reuse.
// Resolve images bypass this cache and header / video data never qualifies.
constexpr bool StaticBlocks(bool bc1Or3, bool plain2d, uint64_t size,
                            uint64_t mipBytes, uint32_t levels) {
  return bc1Or3 && plain2d && !mipBytes && levels == 1 && size >= 8192;
}

// Only accelerate the initial warm-up of large, continuously used resources.
// A gap means the guest could have reused the allocation off camera. A known
// rewrite disqualifies it for the rest of its life in the cache.
class SteadyUse {
  uint64_t last_ = ~uint64_t{0};
  uint8_t consecutive_ = 0;
  bool rewritten_ = false;

 public:
  bool Observe(uint64_t frame) {
    if (rewritten_ || last_ == frame) return false;
    if (frame - last_ != 1) consecutive_ = 0;
    if (consecutive_ < 9) ++consecutive_;
    last_ = frame;
    return true;
  }
  bool Ready() const { return consecutive_ == 9 && !rewritten_; }
  bool ReusedStorage() const { return rewritten_; }
  // Checked once on the loading screen and again on the first real draw.
  // A missed frame or any D3D rewrite cancels this early qualification.
  void ConfirmLoaded(uint64_t frame) {
    if (!rewritten_) {
      last_ = frame;
      consecutive_ = 9;
    }
  }
  void Rewritten() { rewritten_ = true; }
};

// TU3 relocates a packed array of 32-byte D3D vertex descriptors together.
// Ignore standalone buffers and small character packs. This is a hint for
// unused pages only. No pointer into the guest survives the notification.
struct VertexPack {
  struct Stream { uint32_t address, size; };
  static constexpr unsigned minBytes = 16u << 10, maxBytes = 1536u << 10;
  static constexpr unsigned batch = 256u << 10, budget = 24u << 20, capacity = 256;
  // Only append to an existing copy list when the worker had caught up
  // before Swap. Wall time since the first command includes producer
  // stalls and is not a measure of how much replay remains.
  static constexpr unsigned liveBatch = 32u << 10, liveBudget = 8u << 20;
  static constexpr bool spare(bool idleBeforeSwap, bool open, unsigned mode) {
    return idleBeforeSwap && open && mode == 1;
  }
  static constexpr unsigned minimum = 16;
  Stream prefix[minimum]{};
  uint32_t last = 0, base = 0, count = 0;

  template<typename Enqueue>
  void add(uint32_t object, uint32_t allocation, uint32_t address, uint32_t word, Enqueue enqueue) {
    if (!base || base != allocation || uint64_t(last) + 32 != object) {
      count = 0;
      base = allocation;
    }
    last = object;
    const uint32_t bytes = word & 0x03fffffc;
    if (!base || !address || (address & 4095) || (word & 0xfc000003) != 0x10000002 ||
        bytes < minBytes || bytes > maxBytes || uint64_t(address) + bytes > (512u << 20)) return;
    if (count < minimum) {
      prefix[count++] = {address, bytes};
      if (count == minimum) for (auto s : prefix) enqueue(s);
    } else {
      enqueue(Stream{address, bytes});
    }
  }
};
}  // namespace ng2::nx
