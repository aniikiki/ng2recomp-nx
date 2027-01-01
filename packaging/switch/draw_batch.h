#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace ng2::nx {
// A waiter on a future Swap cannot consume a partial draw batch.
// Publish an earlier request exactly when its last draw completes.
constexpr bool publishDraws(uint64_t through, unsigned pending, uint64_t wakeAt,
                            bool draw, bool last) {
  return pending >= 16 || !draw || last || through >= wakeAt;
}

// Append-only draw records. Buffers move between producer, queue and
// replay under the existing locks. Keep their storage initialized to a
// high water mark, independent of the number of valid bytes in a batch.
class DrawBatch {
  std::vector<uint8_t> bytes_;
  size_t used_ = 0;

  [[gnu::noinline]] void grow(size_t size) {
    if (size > bytes_.max_size() - used_) std::abort();
    // Avoid re-entering grow for every extra block as the batch expands.
    const size_t next = bytes_.size() <= bytes_.max_size() / 2 ? bytes_.size() * 2 : 0;
    bytes_.resize(std::max({size_t(4096), next, used_ + size}));
  }

 public:
  bool empty() const { return !used_; }
  size_t size() const { return used_; }
  size_t reserved() const { return bytes_.capacity(); }
  uint8_t* data() { return bytes_.data(); }
  void clear() { used_ = 0; }
  void swap(DrawBatch& other) {
    bytes_.swap(other.bytes_);
    std::swap(used_, other.used_);
  }

  // Reserve room for a variable-length record. No append, swap or clear
  // may intervene before commit, which publishes only the used prefix.
  uint8_t* prepare(size_t size) {
    if (size > bytes_.size() - used_) grow(size);
    return bytes_.data() + used_;
  }
  void commit(size_t size) {
    if (size > bytes_.size() - used_) std::abort();
    used_ += size;
  }

  // Fill before the next append, which may relocate the backing vector.
  uint8_t* allocate(size_t size) {
    auto* p = prepare(size);
    used_ += size;
    return p;
  }

  // Input comes from the device, the stack, or a different batch.
  void append(const void* src, size_t size) {
    if (!size) return;
    std::memcpy(allocate(size), src, size);
  }
};

// Accessed only under the draw worker mutex. Detach pending buffers in
// FIFO order. On overflow append to the newest batch, never the oldest.
class DrawMailbox {
  // A single busy pass can publish over 40 small batches. Move their
  // backing storage through the FIFO instead of copying the tail while
  // holding the consumer's lock. This does not queue additional frames.
  static constexpr size_t normal = 64 * 1024;
  static constexpr unsigned largeLimit = 12;
  std::array<DrawBatch, 64> pending_;
  unsigned head_ = 0, count_ = 0, largeSpares_ = 0;
 public:
  bool empty() const { return !count_; }
  void push(DrawBatch& source) {
    if (source.empty()) return;
    if (count_ < pending_.size()) {
      auto& slot = pending_[(head_ + count_) % pending_.size()];
      if (slot.reserved() > normal) --largeSpares_;
      slot.swap(source);
      ++count_;
    } else {
      pending_[(head_ + count_ - 1) % pending_.size()].append(source.data(), source.size());
      source.clear();
    }
  }
  void take(DrawBatch& out) {
    out.clear();
    if (empty()) return;
    // Keep at most the original twelve oversized spares. The additional
    // empty slots together retain at most 52 * 64 KiB of normal storage.
    if (out.reserved() > normal) {
      if (largeSpares_ < largeLimit) ++largeSpares_;
      else out = DrawBatch{};
    }
    pending_[head_].swap(out);
    head_ = (head_ + 1) % pending_.size();
    --count_;
  }
};
}  // namespace ng2::nx
