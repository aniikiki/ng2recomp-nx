#pragma once

#include <algorithm>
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
    bytes_.resize(std::max<size_t>(4096, used_ + size));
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

  // Input comes from the device, the stack, or a different batch.
  void append(const void* src, size_t size) {
    if (!size) return;
    if (size > bytes_.size() - used_) grow(size);
    std::memcpy(bytes_.data() + used_, src, size);
    used_ += size;
  }
};
}  // namespace ng2::nx
