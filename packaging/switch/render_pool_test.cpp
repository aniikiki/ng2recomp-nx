#include "render_pool.h"

#include <algorithm>
#include <cassert>
#include <random>
#include <vector>

int main() {
  constexpr unsigned guard = 64;
  constexpr unsigned end = 1900544 - 20368;
  std::vector<uint8_t> actual(guard + 13056 * 144 + guard);
  std::mt19937 rng(0x822f0778);
  for (unsigned pass = 0; pass < 3; ++pass) {
    // Re-populate the pool between passes, including the words next to
    // each cleared pair. Check the red zones and all untouched bytes.
    for (auto& v : actual) v = static_cast<uint8_t>(1 + rng() % 255);
    auto expected = actual;
    auto* record = expected.data() + guard;
    unsigned r11 = end;
    do {
      r11 -= 144;
      std::fill_n(record + r11, 8, 0);
    } while (r11 - 112 > 0);
    assert(r11 == 112);
    ng2::nx::ResetRenderPool(actual.data() + guard);
    auto* first = actual.data() + guard + 112;
    assert(std::none_of(first, first + 8, [](uint8_t b) { return b == 0; }));
    std::fill_n(first, 8, 0);  // guest's final iteration
    assert(actual == expected);
    ng2::nx::ResetRenderPool(actual.data() + guard);
    assert(actual == expected);
  }

  using namespace ng2::nx;
  auto* base = actual.data() + guard;
  RenderPoolRange range;
  assert(range.begin(poolAddress) == 1);
  range.claim(poolAddress + 13055 * 144);
  range.swept(poolAddress - 16);
  assert(range.begin(poolAddress) == 1);
  range.swept(poolAddress);
  assert(range.begin(poolAddress) == 13055);
  assert(range.begin(poolAddress + 144) == 1);
  assert(PoolPrefixClear(base, 13055));
  base[144 + 119] = 1;
  assert(!PoolPrefixClear(base, 13055));
  base[144 + 119] = 0;
  uint32_t low = 13055;
  for (uint32_t idx : {13055u, 12801u, 12910u, 12801u, 4095u, 6553u, 1u, 0u, 13045u}) {
    range.claim(poolAddress + idx * 144);
    low = std::min(low, idx);
    assert(range.begin(poolAddress) == std::max(low, 1u));
    for (unsigned j = 0; j < 100; ++j) {
      auto* v = base + (low + rng() % (13056 - low)) * 144 + 112;
      for (unsigned k = 0; k < 8; ++k) v[k] = static_cast<uint8_t>(rng());
    }
    auto expected = actual;
    ResetRenderPool(expected.data() + guard);
    ResetRenderPool(base, range.begin(poolAddress));
    assert(actual == expected);
    range.swept(poolAddress);
  }
  for (unsigned address : {poolAddress - 144, poolAddress + 144 * 13056, poolAddress + 1}) {
    RenderPoolRange broken;
    broken.swept(poolAddress);
    broken.claim(poolAddress + 50 * 144);
    assert(broken.begin(poolAddress) == 50);
    broken.claim(address);
    broken.claim(poolAddress + 60 * 144);
    assert(broken.begin(poolAddress) == 1);
  }
}
