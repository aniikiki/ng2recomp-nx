#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

namespace ng2::nx {
// End-of-frame checks for a set of distinct, non-late vertex ranges.
// Count visits to each range. A hidden mesh doesn't spend its countdown.
template<class Span>
class FinishSchedule {
  // Only keep candidates for this call to FinishGuestMemory. An omitted
  // candidate still gets its regular check on the next stable visit.
  std::array<Span*, 12> candidates_;
  unsigned count_ = 0, advanced_ = 0;
  uint64_t current_ = 0, next_ = 0;

 public:
  bool due(Span& span, bool stable, bool eligible) {
    if (!stable) {
      current_ += span.size;
      return true;
    }
    // The low nibble counts down from eight. The high nibble requires
    // fifteen ordinary checks before the same range can move again.
    auto& turn = span.range->finishTurn;
    unsigned visits = turn & 15u, cooldown = turn >> 4;
    if (!visits) visits = 1 + ((0u - (span.address * 0x9e3779b1u >> 29)) & 7u);
    if (visits == 1) {
      current_ += span.size;
      turn = uint8_t(8u | ((cooldown ? cooldown - 1 : 0u) << 4));
      return true;
    }
    if (visits == 2) {
      next_ += span.size;
      if (eligible && !cooldown && span.size >= 64 * 1024 && count_ < candidates_.size())
        candidates_[count_++] = &span;
    }
    turn = uint8_t((cooldown << 4) | (visits - 1));
    return false;
  }

  // All checks due now have already run. Use only the ranges seen in
  // this frame to estimate the next visit. A wrong prediction cannot
  // postpone a check. Limit the extra work to two early comparisons.
  Span* take() {
    constexpr uint32_t margin = 128 * 1024;
    if (!count_ || advanced_ == 2 || current_ + 2 * margin >= next_) return nullptr;
    unsigned best = count_;
    uint64_t peak = next_;
    for (unsigned i = 0; i < count_; ++i) {
      const auto bytes = candidates_[i]->size;
      const auto cost = std::max(current_ + bytes, next_ - bytes);
      if (cost < peak && cost + margin < next_) {
        peak = cost;
        best = i;
      }
    }
    if (best == count_) return nullptr;
    auto* span = candidates_[best];
    candidates_[best] = candidates_[--count_];
    ++advanced_;
    current_ += span->size;
    next_ -= span->size;
    span->range->finishTurn = uint8_t((15u << 4) | 8u);
    return span;
  }
};
}  // namespace ng2::nx
