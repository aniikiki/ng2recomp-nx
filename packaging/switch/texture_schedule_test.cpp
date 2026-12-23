#include "texture_schedule.h"

#include <cassert>
#include <vector>

struct Fetch {
  uint32_t format, base_address;
  struct { uint32_t width, height; } size_2d;
};

int main() {
  ng2::nx::TextureSchedule<Fetch> schedule;
  std::vector<uint32_t> pages;
  std::vector<uint32_t> later, interior, late;
  auto push = [&](uint32_t address, uint32_t format, uint32_t page, uint32_t w, uint32_t h) {
    schedule.Observe(address, {format, page, {w - 1, h - 1}},
                     [&](const Fetch& f, ng2::nx::TexturePhase phase) {
                       if (phase == ng2::nx::TexturePhase::Late) late.push_back(f.base_address);
                       else if (phase == ng2::nx::TexturePhase::Interior) interior.push_back(f.base_address);
                       else (phase == ng2::nx::TexturePhase::Exterior ? later : pages).push_back(f.base_address);
                     });
  };
  for (auto base : {500u, 60000u}) {
    pages.clear();
    push(4, 18, base, 128, 128);
    push(56, 18, base + 2, 128, 128);
    assert(pages.empty());
    push(108, 18, base + 4, 256, 512);
    for (unsigned i = 3; i < 370; ++i) push(4 + i * 52, 20, base + i * 2, 32, 32);
    assert(pages.size() == 360);
    for (unsigned i = 0; i < pages.size(); ++i) assert(pages[i] == base + 2 * i);
  }
  pages.clear();
  // A discontinuity or a different page stride is a different pack.
  push(200, 18, 400, 128, 128);
  push(256, 18, 402, 256, 128);
  push(500, 18, 400, 128, 128);
  push(552, 18, 401, 256, 128);
  assert(pages.empty());
  push(100, 18, 400, 128, 128);
  push(152, 18, 402, 256, 128);
  push(204, 18, 410, 128, 128);
  assert(pages.size() == 2);
  pages.clear();
  for (unsigned i = 0; i < 3; ++i) push(52 * i, 18, 200 + i * 8, 256, 256);
  assert(pages.empty());
  push(156, 20, 224, 256, 256);
  assert(interior.size() == 4 && pages.empty());
  interior.clear();
  pages.clear();
  push(300, 18, 0x18000, 256, 512);
  push(352, 18, 0x18000 + 26, 512, 512);
  push(404, 18, 0x18000 + 74, 128, 128);
  for (unsigned i = 3; i < 360; ++i) push(300 + 52 * i, 18, 0x18100 + i, 128, 128);
  assert(pages.size() == 283 && later.size() == 71);
  assert(pages[225] == 0x18100 + 225 && pages[226] == 0x18100 + 297);
  assert(later.front() == 0x18100 + 226 && later.back() == 0x18100 + 296);
  for (unsigned i = 0; i < 19; ++i) push(256 + 52 * i, 20, 0x12000 + i * 256, 1024, 1024);
  assert(interior.size() == 18 && pages.size() == 283 && later.size() == 71);
  for (unsigned w : {128u, 256u}) {
    interior.clear();
    push(100, 20, 500, 128, 128);
    push(152, 20, 504, 512, 512);
    push(204, 20, 600, 512, 512);
    push(256, 18, 696, w, w);
    assert(interior.size() == (w == 256 ? 4 : 0));
  }
  assert(late.empty());
  for (unsigned n : {9u, 384u, 9u}) {
    for (unsigned i = 0; i < n; ++i) {
      push(700 + 52 * i, 20, 800 + i * 4, 128, 128);
      if (i < 9) assert(late.empty());
    }
    if (n == 9) assert(late.empty());
    else {
      assert(late.size() == 41 + 3 + 9);
      assert(late[40] == 800 + 40 * 4 && late[41] == 800 + 104 * 4);
      assert(late[44] == 800 + 177 * 4 && late.back() == 800 + 185 * 4);
    }
    late.clear();
  }
  for (unsigned i = 0; i < 94; ++i)
    push(300 + 52 * i, i == 4 ? 18 : 20, 800 + i * 4, 128, 128);
  assert(late.size() == 92 && late.front() == 800 && late.back() == 800 + 91 * 4);
  late.clear();
  push(200, 18, 50, 128, 128);
  push(252, 18, 52, 128, 256);
  push(304, 18, 56, 128, 128);
  assert(late.size() == 3);
  late.clear();
  push(200, 20, 50, 128, 128);
  push(252, 18, 54, 128, 128);
  push(304, 20, 56, 128, 128);
  push(356, 20, 60, 128, 128);
  assert(late.size() == 3 && late[2] == 56);
}
