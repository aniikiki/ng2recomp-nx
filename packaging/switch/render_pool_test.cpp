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
}
