#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace ng2::nx {
// libnx starts pthreads with the full process mask. Apply this rule to
// application requests only. Never widen an existing affinity, even if a
// launcher grants access to Horizon's service core.
struct CoreMask {
  int preferred = -1;
  uint64_t allowed = 0;
  constexpr bool operator==(const CoreMask&) const = default;
};

constexpr CoreMask ApplicationCores(CoreMask requested) {
  requested.allowed &= 7;
  if (requested.preferred == 3) requested.preferred = -1;
  return requested;
}

using CoreTimes = std::array<uint64_t, 4>;

// The four counters are sampled in separate calls. Reject resets and
// kernels that return zero or the process total for every individual core.
inline bool CoreDeltas(const CoreTimes& previous, const CoreTimes& now,
                       int64_t elapsed, CoreTimes& delta) {
  if (elapsed <= 0) return false;
  uint64_t sum = 0;
  const auto total = uint64_t(elapsed);
  const auto tolerance = total / 100 + 100'000;  // 1% + 0.1 ms read skew
  for (std::size_t i = 0; i < now.size(); ++i) {
    if (now[i] < previous[i]) return false;
    delta[i] = now[i] - previous[i];
    if (delta[i] > total + tolerance - sum) return false;
    sum += delta[i];
  }
  return sum != 0 && sum + tolerance >= total;
}

// Some kernels account for thread time but only return the current
// timeslice on per-core queries. Keep samples separate from durations.
struct CoreLocations {
  unsigned rejected = 0, samples = 0;
  std::array<unsigned, 4> hits{};

  bool active() const { return rejected >= 3; }
  void observe(bool consistent) { rejected = consistent ? 0 : rejected + 1; }
  bool add(unsigned cpu) {
    if (cpu >= hits.size()) return false;
    ++hits[cpu];
    return ++samples == 8;
  }
  void clear() { hits = {}; samples = 0; }
};
}  // namespace ng2::nx
