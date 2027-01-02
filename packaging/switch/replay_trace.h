#pragma once

#include <charconv>
#include <cstdint>
#include <string>

namespace ng2::nx {

// A read, not a sample of the inter-swap CpuRole clock.
int64_t ReadThreadCpuNs();
struct ReplayStamp {
  int64_t wall, cpu, probe;
};

// Only the replay thread updates this state. Exclude the wait for the
// first batch and the work inside Swap itself. A mid-pass gap includes
// waking and reacquiring the queue lock. It is not all producer CPU time.
struct ReplaySpan {
  uint64_t records{}, gaps{}, lastPrefix{};
  int64_t elapsedNs{}, emptyNs{}, tailNs{};
  int64_t cpuNs{-1}, tailCpuNs{-1}, probeNs{-1};
};

// Format one row per Swap instead of rebuilding the entire window at
// the last Swap. Only the replay thread owns these strings. A new window
// reuses their capacity and starts the cumulative byte counters at zero.
struct ReplayRows {
  struct Counters {
    uint64_t vertex, indices, reused, texture, assisted;
    uint64_t streamEligible, streamAssisted, assetVertex, assetTexture, assetIndex;
  } prev{};
  std::string replay, cpu, asset, stream, tail;

  void reset() {
    prev = {};
    replay.clear();
    cpu.clear();
    asset.clear();
    stream.clear();
    tail.clear();
  }

  template <class... T>
  static void row(std::string& out, T... values) {
    static_assert(sizeof...(T) && ((sizeof(T) <= 8) && ...));
    // Up to 20 digits (including a possible sign) and one separator.
    char data[21 * sizeof...(T)];
    char* end = data;
    auto add = [&](auto value) {
      *end = end == data ? ',' : '/';
      ++end;
      end = std::to_chars(end, end + 20, value).ptr;
    };
    (add(values), ...);
    out.append(data + (out.empty() ? 1 : 0), end);
  }

  void append(uint64_t id, const ReplaySpan& p, const Counters& c, uint32_t queued) {
    row(replay, id, p.records, p.gaps, p.lastPrefix, p.elapsedNs, p.emptyNs, p.tailNs,
        c.vertex - prev.vertex, c.indices - prev.indices, c.reused - prev.reused,
        c.texture - prev.texture, c.assisted - prev.assisted);
    row(cpu, id, p.cpuNs, p.tailCpuNs, p.probeNs);
    row(asset, id, c.assetVertex - prev.assetVertex, c.assetTexture - prev.assetTexture,
        c.assetIndex - prev.assetIndex);
    row(stream, id, c.streamEligible - prev.streamEligible,
        c.streamAssisted - prev.streamAssisted, queued);
    prev = c;
  }
};

struct ReplayTrace {
  int64_t first{}, last{}, empty{};
  uint64_t base{}, gaps{}, lastPrefix{};
  int64_t cpuStart{}, cpuStop{}, activeCpu{}, probe{};
  bool valid{true};

  void take(uint64_t done, ReplayStamp stamp, int64_t waitedFrom) {
    const auto now = stamp.wall;
    if (!first) {
      first = last = now;
      base = done;
    } else if (waitedFrom) {
      empty += now - waitedFrom;
      last = now;
      lastPrefix = done - base;
      ++gaps;
    } else return;
    cpuStart = stamp.cpu;
    valid &= cpuStart >= cpuStop && stamp.probe >= 0;
    probe += stamp.probe;
  }

  // Close each non-empty interval before parking. This excludes the CPU
  // cost of releasing the lock, waking up and taking the next batch too.
  void close(ReplayStamp stamp) {
    cpuStop = stamp.cpu;
    const auto delta = cpuStop - cpuStart;
    valid &= delta >= 0 && delta <= stamp.wall - last && stamp.probe >= 0;
    activeCpu += delta;
    probe += stamp.probe;
  }

  ReplaySpan finish(uint64_t done, ReplayStamp stamp) {
    ReplaySpan result{};
    if (first) {
      close(stamp);
      result = {done - base, gaps, lastPrefix, stamp.wall - first, empty, stamp.wall - last};
      if (valid) {
        result.cpuNs = activeCpu;
        result.tailCpuNs = cpuStop - cpuStart;
        result.probeNs = probe;
      }
    }
    *this = {};
    return result;
  }
};

inline ReplayTrace replayTrace;
inline ReplaySpan replaySpan;
// Worker-local scheduling state, independent of perf.flag. The worker
// had no commands left when the batch beginning with Swap arrived.
inline bool idleBeforeSwap = false;
}  // namespace ng2::nx
