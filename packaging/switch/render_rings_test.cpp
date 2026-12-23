#include "render_rings.h"

#include <cassert>
#include <cstdio>

int main() {
  using ng2::nx::RenderRings;
  const struct Site {
    uint32_t begin, end, size;
  } sites[] = {
      {0x822F1A88, 0x822F1DE4, 0x60000}, {0x822F1AA0, 0x822F1DFC, 0xC0000},
      {0x822F1ABC, 0x822F1E18, 0x2D000}, {0x822F1AD4, 0x822F1E30, 0x4800},
      {0x822F1AF4, 0x822F1E50, 0xF000},
  };
  constexpr uint32_t rw = 1028, ro = 2;
  bool writable = false;
  auto access = [&](uint32_t, uint32_t) { return writable; };
  RenderRings rings;
  // Five begins followed by five ends, with three rotating sets of pointers.
  for (unsigned frame = 0; frame < 12; ++frame) {
    auto address = [=](unsigned i) { return 0xA1000000 + (frame % 3) * 0x800000 + i * 0x100000; };
    for (unsigned i = 0; i < 5; ++i) {
      auto s = sites[i];
      assert(rings.Reuse(s.begin, address(i), s.size, rw, access) == (frame >= 3));
    }
    writable = true;
    for (unsigned i = 0; i < 5; ++i) {
      auto s = sites[i];
      assert(rings.Reuse(s.end, address(i), s.size, ro, access));
    }
  }

  auto s = sites[0];
  constexpr uint32_t addr = 0xA1000000;
  assert(!rings.Reuse(s.end, addr, s.size, ro, access));  // no matching begin
  assert(!rings.Reuse(s.begin + 4, addr, s.size, rw, access));
  assert(!rings.Reuse(s.begin, addr, s.size - 1, rw, access));
  assert(!rings.Reuse(s.begin, addr, s.size, ro, access));
  assert(!rings.Reuse(s.begin, 0, s.size, rw, access));
  assert(!rings.Reuse(s.begin, 0xFFFF0000, s.size, rw, access));
  assert(rings.Reuse(s.begin, addr, s.size, rw, access));
  assert(!rings.Reuse(s.end, addr + 4096, s.size, ro, access));
  assert(!rings.Reuse(s.end, addr, s.size, ro, access));
  writable = false;  // New protection or a recycled allocation.
  assert(!rings.Reuse(s.begin, addr, s.size, rw, access));
  assert(!rings.Reuse(s.end, addr, s.size, ro, access));
  std::puts("OK: five TU3 rings, initial protection, rotation and guard fallbacks");
}
