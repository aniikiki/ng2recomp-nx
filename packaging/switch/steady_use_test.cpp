#include "steady_use.h"
#include <cassert>

int main() {
  {
    using Pack = ng2::nx::VertexPack;
    static_assert(Pack::liveBatch % 4096 == 0 && Pack::liveBudget < Pack::budget);
    for (unsigned f = 0; f < 16; ++f)
      assert(Pack::spare(f & 1, f & 2, f >> 2) == (f == 7));
    Pack descriptors;
    unsigned queued = 0;
    auto emit = [&](Pack::Stream stream) {
      assert(stream.size == Pack::minBytes && stream.address == (queued + 1) * Pack::minBytes);
      ++queued;
    };
    constexpr uint32_t word = 0x10000002 | Pack::minBytes;
    auto add = [&](unsigned i, uint32_t base, uint32_t physical, uint32_t flags) {
      descriptors.add(4096 + 32 * i, base, physical, flags, emit);
    };
    add(0, 7, Pack::minBytes, word);
    add(2, 7, Pack::minBytes, word);
    assert(descriptors.count == 1);
    add(3, 9, Pack::minBytes, word);
    assert(descriptors.count == 1);
    add(4, 9, 1, word);
    add(5, 9, (512u << 20) - 4096, word);
    add(6, 9, Pack::minBytes, word ^ 1u);
    add(7, 9, Pack::minBytes, word - 4);
    add(8, 9, Pack::minBytes, 0x10000002 + Pack::maxBytes + 4);
    assert(descriptors.count == 1 && !queued);
    for (unsigned i = 1; i <= Pack::minimum; ++i) {
      add(8+i, 9, (i+1) * Pack::minBytes, word);
      assert(queued == (i+1 < Pack::minimum ? 0 : i+1));
    }
    add(9+Pack::minimum, 0, Pack::minBytes, word);
    assert(!descriptors.count);
  }
  {
    ng2::nx::TextureChecks table;
    unsigned reads = 0;
    auto check = [&](unsigned frame, unsigned unlock, unsigned page, unsigned size, bool hit) {
      const auto before = reads;
      bool reused = false;
      auto h = table.check(frame, unlock, page * 4096, size, reused, [&] { return ++reads; });
      assert(reused == hit && reads == before + !hit && h == reads);
    };
    check(1, 1, 2, 8192, false);
    check(1, 1, 2, 8192, true);
    check(1, 1, 2, 16384, false);
    check(1, 1, 258, 16384, false);
    check(1, 2, 258, 16384, false);
    check(2, 2, 258, 16384, false);
    table.invalidate();
    check(2, 2, 258, 16384, false);
    for (uint64_t key = 0; key < 32; ++key)
      for (unsigned age = 0; age < 50; ++age)
        assert(ng2::nx::CheckStableTexture(100, 100-age, key << 59, 8) ==
               (age >= 16 || (age && (100+key)%8 == 0)));
  }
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
