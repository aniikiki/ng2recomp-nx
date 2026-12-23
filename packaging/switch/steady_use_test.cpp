#include "steady_use.h"
#include <cassert>

int main() {
  ng2::nx::SteadyUse loaded;
  loaded.ConfirmLoaded(300);
  assert(!loaded.ReusedStorage() && loaded.Ready() && !loaded.Observe(300));
  assert(loaded.Observe(301) && loaded.Ready());
  assert(loaded.Observe(303) && !loaded.Ready());
  loaded.Rewritten();
  loaded.ConfirmLoaded(400);
  assert(loaded.ReusedStorage() && !loaded.Ready());
  ng2::nx::SteadyUse use;
  for (uint64_t f = 0; f < 8; ++f) {
    assert(use.Observe(f));
    for (int draw = 0; draw < 200; ++draw) assert(!use.Observe(f));
    assert(!use.Ready());
  }
  assert(use.Observe(8) && use.Ready());
  assert(!use.Observe(8) && use.Ready());
  assert(use.Observe(10) && !use.Ready());
  for (int f = 11; f <= 18; ++f) assert(use.Observe(f));
  assert(use.Ready());
  use.Rewritten();
  for (int f = 18; f < 100; ++f) {
    use.Observe(f);
    assert(use.ReusedStorage() && !use.Ready());
  }
}
