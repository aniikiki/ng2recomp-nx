#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace ng2::nx {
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
  uint8_t* data() { return bytes_.data(); }
  void clear() { used_ = 0; }
  void swap(DrawBatch& other) {
    bytes_.swap(other.bytes_);
    std::swap(used_, other.used_);
  }

  // The returned span is private until this batch is published. Fill it
  // before the next append, which may relocate the backing vector.
  uint8_t* allocate(size_t size) {
    if (size > bytes_.size() - used_) grow(size);
    auto* p = bytes_.data() + used_;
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
  std::array<DrawBatch, 4> pending_;
  unsigned head_ = 0, count_ = 0;
 public:
  bool empty() const { return !count_; }
  void push(DrawBatch& source) {
    if (source.empty()) return;
    if (count_ < pending_.size()) {
      pending_[(head_ + count_) % pending_.size()].swap(source);
      ++count_;
    } else {
      pending_[(head_ + count_ - 1) % pending_.size()].append(source.data(), source.size());
      source.clear();
    }
  }
  void take(DrawBatch& out) {
    out.clear();
    if (empty()) return;
    pending_[head_].swap(out);
    head_ = (head_ + 1) % pending_.size();
    --count_;
  }
};
}  // namespace ng2::nx
