#pragma once
#include <algorithm>
#include <cstdint>

namespace ng2::nx {
// Only used for scenario 9/event 3. Leave the menu and input hooks alone.
constexpr bool OpeningBlocked(bool otherMenu, int32_t pauseDepth) {
  return otherMenu || pauseDepth > 0;
}

// Never infer a 30 Hz game tick from a slow or blocked Swap. Only TU3
// chapter 1's scripted opening is eligible, with a guest timing signal.
constexpr bool InterpolateOpening(bool opening, bool menu, bool movie, uint32_t blank,
                                  uint32_t cutscene, uint32_t interval) {
  return opening && !menu && !movie && (blank == 2 || cutscene != 0 || interval == 2);
}
constexpr unsigned openingHz = 60;
constexpr unsigned openingPasses = openingHz / 30;

// A 30 Hz tick has exactly two display slots. Allow a small phase error
// at the second slot only when even serial front and backend estimates fit
// the remaining logic window, with a millisecond to spare. Never extend
// the clock, the actual deadline or the limit on queued presents.
constexpr int64_t openingPhaseLimitNs = 750'000;
constexpr bool OpeningSlotFits(int64_t period, int64_t step, int64_t drift, uint32_t queued,
                               int64_t front, int64_t backend, int64_t remaining) {
  return (period == 33'333'333 || period == 33'333'334) &&
         step >= 16'666'666 && step <= 16'666'667 &&
         drift > 250'000 && drift <= openingPhaseLimitNs && queued <= 1 &&
         front > 0 && front <= 13'500'000 && backend > 0 && backend <= 14'000'000 &&
         remaining >= front + backend + 1'000'000;
}

// On a two-slot display cadence the smoothed presentation offset can lag
// the new grid by up to half a slot before the predictor resets it. Admit
// the second sample only when the two work estimates fit serially, and
// the next recording can also start at the normal cadence with time left.
// All times here use the same clock as the caller's logic deadline.
constexpr bool SecondSlotFits(int64_t period, int64_t step, int64_t drift, uint32_t queued,
                              int64_t front, int64_t backend, int64_t elapsed, int64_t remaining) {
  if ((period != 33'333'333 && period != 33'333'334) ||
      (step != 16'666'666 && step != 16'666'667) ||
      drift <= 250'000 || drift > step / 2 || queued > 1 ||
      front <= 0 || backend <= 0 || elapsed <= 0) return false;
  const auto required = std::max({front, backend, elapsed});
  if (required > step * 3 / 4 || remaining < step + step / 4) return false;
  const auto untilNext = step - elapsed;
  return remaining >= std::max(front + backend, untilNext + required) + step / 10;
}
}  // namespace ng2::nx
