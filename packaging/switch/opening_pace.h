#pragma once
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
}  // namespace ng2::nx
