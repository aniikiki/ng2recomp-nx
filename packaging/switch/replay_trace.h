#pragma once

#include <cstdint>

namespace ng2::nx {

// Only the replay thread updates this state. Exclude the wait for the
// first batch and the work inside Swap itself. A mid-pass gap includes
// waking and reacquiring the queue lock. It is not all producer CPU time.
struct ReplaySpan {
  uint64_t records{}, gaps{}, lastPrefix{};
  int64_t elapsedNs{}, emptyNs{}, tailNs{};
};

struct ReplayTrace {
  int64_t first{}, last{}, empty{};
  uint64_t base{}, gaps{}, lastPrefix{};

  void take(uint64_t done, int64_t now, int64_t waitedFrom) {
    if (!first) {
      first = last = now;
      base = done;
    } else if (waitedFrom) {
      empty += now - waitedFrom;
      last = now;
      lastPrefix = done - base;
      ++gaps;
    }
  }

  ReplaySpan finish(uint64_t done, int64_t now) {
    ReplaySpan result{};
    if (first) result = {done - base, gaps, lastPrefix, now - first, empty, now - last};
    *this = {};
    return result;
  }
};

inline ReplayTrace replayTrace;
inline ReplaySpan replaySpan;
}  // namespace ng2::nx
