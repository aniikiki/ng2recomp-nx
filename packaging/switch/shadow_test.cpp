#include "src/gpu/switch_shadow.h"
#include <cassert>
#include <random>

int main() {
  ng2::video::SwitchShadow shadow;
  std::vector<uint8_t> reference(2 << 20);
  std::mt19937 rng(544307);
  for (int i = 0; i < 1000; ++i) {
    const uint32_t size = 1 + rng() % 350000;
    const uint32_t start = rng() % (reference.size() - size);
    if (i % 3 == 0) {
      std::fill_n(reference.data() + start, size, uint8_t(i));
      shadow.Write(start, reference.data() + start, size);
    }
    assert(!std::memcmp(shadow.Read(start, size), reference.data() + start, size));
  }
  uint8_t last = 123;
  shadow.Write((512u << 20) - 1, &last, 1);
  assert(*shadow.Read((512u << 20) - 1, 1) == last);
}
