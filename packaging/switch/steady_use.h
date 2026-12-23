#pragma once

#include <cstdint>

namespace ng2::nx {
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
}  // namespace ng2::nx
