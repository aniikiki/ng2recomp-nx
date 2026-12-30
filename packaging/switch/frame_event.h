#pragma once

#include <chrono>
#include <condition_variable>
#include <mutex>

namespace ng2::nx {
// Only the main thread waiting for the renderer to take a frame may
// lengthen its fallback poll. An explicit notification always wakes it.
struct HandoffDelay {
  int us = 1000;
  void Retry() { if (us < 16000) us *= 2; }
  void Reset() { us = 1000; }
};

// The word in guest memory remains authoritative. Posting under the same
// mutex closes the interval from the predicate check to going to sleep.
// Only one thread waits at each of the three distinct frame boundaries.
class FrameEvent {
  std::mutex mutex_;
  std::condition_variable cv_;
  bool parked_ = false;

 public:
  // A missed hint only loses a speculative check. Never stall the issuer.
  void TrySignal() {
    std::unique_lock lock(mutex_, std::try_to_lock);
    if (!lock || !parked_) return;
    lock.unlock();
    cv_.notify_one();
  }

  void Signal() {
    {
      std::lock_guard lock(mutex_);
      if (!parked_) return;
    }
    cv_.notify_one();
  }

  template<typename Predicate>
  bool Wait(Predicate ready, std::chrono::microseconds timeout) {
    std::unique_lock lock(mutex_);
    parked_ = true;
    const bool signaled = cv_.wait_for(lock, timeout, ready);
    parked_ = false;
    return signaled;
  }
};
}  // namespace ng2::nx
