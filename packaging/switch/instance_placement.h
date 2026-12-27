#pragma once

#include "instance_batch.h"
#include <atomic>

#if defined(__aarch64__)
namespace ng2::nx::instances {
// 8235D210 reads the two aligned position/angle vectors and the TU3
// sin/cos coefficients. Its third input vector is never loaded. Only
// reuse that pure parent result. Pose, camera and visibility stay live.
class Placements {
  struct Entry {
    uint8_t key[32], value[64];
  };
  struct Bank {
    std::atomic_flag busy = ATOMIC_FLAG_INIT;
    uint8_t constants[160];
    uint32_t valid;
  };
  Bank* bank = nullptr;
  Entry* entries;
  uint32_t capacity;
  static constexpr uint32_t coefficients = 0x82051340;

 public:
  Placements() = default;
  Placements(const Placements&) = delete;
  ~Placements() {
    if (bank) bank->busy.clear(std::memory_order_release);
  }

  void acquire(const uint8_t* base, unsigned count) {
    // Keep the larger working set separate from small batches. A busy
    // bank is a miss, never a wait or a new thread on the critical path.
    static Bank banks[2]{};
    static Entry small[1024], large[3072];
    const bool big = count > 1024;
    if (banks[big].busy.test_and_set(std::memory_order_acquire)) return;
    bank = &banks[big];
    entries = big ? large : small;
    capacity = big ? 3072 : 1024;
    if (std::memcmp(bank->constants, base + coefficients, sizeof(bank->constants))) {
      std::memcpy(bank->constants, base + coefficients, sizeof(bank->constants));
      bank->valid = 0;
    }
  }

  const uint8_t* find(unsigned i, const uint8_t* src) const {
    if (!bank || !i || i > bank->valid) return nullptr;
    const auto& e = entries[i - 1];
    return std::memcmp(e.key, src, sizeof(e.key)) ? nullptr : e.value;
  }
  void save(unsigned i, const uint8_t* src, const uint8_t* matrix) {
    if (!bank || !i || i > capacity || i > bank->valid + 1) return;
    auto& e = entries[i - 1];
    std::memcpy(e.key, src, sizeof(e.key));
    std::memcpy(e.value, matrix, sizeof(e.value));
    bank->valid = std::max(bank->valid, i);
  }
};
}  // namespace ng2::nx::instances
#endif
