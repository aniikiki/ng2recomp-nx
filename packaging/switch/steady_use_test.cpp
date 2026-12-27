#include "steady_use.h"
#include <cassert>

int main() {
  using ng2::nx::StaticBlocks;
  static_assert(StaticBlocks(true, true, 8192, 0, 1));
  static_assert(!StaticBlocks(false, true, 65536, 0, 1));
  static_assert(!StaticBlocks(true, false, 65536, 0, 1));
  static_assert(!StaticBlocks(true, true, 8191, 0, 1));
  static_assert(!StaticBlocks(true, true, 65536, 4096, 1));
  static_assert(!StaticBlocks(true, true, 65536, 0, 2));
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
