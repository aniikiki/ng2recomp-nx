// ng2 - Ninja Gaiden II static recompilation
//
// Pure VFR presentation-slot pacing math (header-only, no runtime deps).

#pragma once

#include <cstdint>
#include <cstdlib>

namespace ng2::high_fps {

// The number of presentation slots a logic window holds on a step that divides
// it evenly (P = k * step, within 0.4 ms): 2 at 120 Hz, 4 at 240 Hz. 0 when the
// step does not divide the window (117 Hz: 2 * 8.55 = 17.1 > P, so a Pass 1
// raised to alpha 1.0 would sit past T(n) + P and be rejected by the horizon
// check - passes/frame back to 1.00).
inline int SlotSubdivisions(int64_t periodNs, int64_t stepNs) {
  if (periodNs <= 0 || stepNs <= 0) {
    return 0;
  }
  for (int k = 2; k <= 8; k++) {
    const int64_t span = int64_t(k) * stepNs;
    if (span <= periodNs + 400'000LL && std::llabs(periodNs - span) <= 400'000LL) {
      return k;
    }
  }
  return 0;
}

}  // namespace ng2::high_fps
