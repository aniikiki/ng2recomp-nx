#include "texture_schedule.h"
#include "image_heap.h"

#include <cassert>
#include <vector>
#include <unordered_map>

struct Fetch {
  uint32_t format, base_address;
  struct { uint32_t width, height; } size_2d;
};

int main() {
    {
        namespace heap = ng2::nx::ImageHeap;
        constexpr uint32_t mib = 1u << 20;
        constexpr uint64_t enough = 880u * mib;
        static_assert(heap::fits(enough, 128u * mib, heap::reserve));
        static_assert(!heap::fits(enough - 1, 128u * mib, heap::reserve));
        static_assert(!heap::fits(UINT64_MAX, 128u * mib, heap::reserve));
        static_assert(!heap::fits(UINT32_MAX, UINT32_MAX, 1u));
        auto check = [&](uint32_t size, bool first, bool render, uint64_t free,
                         uint64_t lockedFree, uint32_t expected, unsigned attempts) {
            unsigned calls = 0;
            uint32_t bytes = size;
            auto result = heap::allocate(bytes, first, render, free, [&](uint32_t n, uint32_t tail) {
                ++calls;
                assert(bytes == size);
                if (tail) {
                    assert(calls == 1 && n == 128u * mib && tail == heap::reserve);
                    if (!heap::fits(lockedFree, n, tail)) return 0u;
                } else {
                    assert(n == size);
                }
                return n;
            });
            assert(result == expected && bytes == expected && calls == attempts);
        };
        check(heap::chunk, true, false, enough, enough, 2 * heap::chunk, 1);
        check(heap::chunk, true, false, enough, enough - 1, heap::chunk, 2);
        check(heap::chunk, true, false, enough - 1, enough, heap::chunk, 1);
        check(heap::chunk, true, false, UINT64_MAX, UINT64_MAX, heap::chunk, 1);
        check(heap::chunk, false, false, enough, enough, heap::chunk, 1);
        check(heap::chunk, true, true, enough, enough, heap::chunk, 1);
        for (auto n : {16u * mib, 32u * mib, 65u * mib, UINT32_MAX})
            check(n, true, false, enough, enough, n, 1);
        uint32_t bytes = heap::chunk;
        auto failed = heap::allocate(bytes, true, false, enough, [](uint32_t, uint32_t) { return 0; });
        assert(!failed && bytes == heap::chunk);
    }
  {
    using Packs = ng2::nx::TexturePacks;
    static_assert(Packs::fits(Packs::perSwap, Packs::bytes-Packs::perSwap, Packs::images-1));
    static_assert(!Packs::fits(1, Packs::bytes, 0) && !Packs::fits(0, 0, 0));
    static_assert(!Packs::fits(1, 0, Packs::images) && !Packs::fits(Packs::perSwap+1, 0, 0));
    static_assert(Packs::live(3, 3, 40, 2) && Packs::live(2, 3, 4000, 2));
    static_assert(!Packs::live(4, 3, 40, 2) && !Packs::live(2, 3, Packs::lifetime, 0));
    static_assert(!Packs::live(3, 2, 40, 2) && !Packs::live(3, 3, 2, 40));
    static_assert(!Packs::live(0, 0, 1, 0) && !Packs::live(2, 5, 3, 1));
    ng2::nx::TexturePackProbe<Fetch> probe;
    std::vector<unsigned> offered;
    auto offer = [&](const auto& images, unsigned n) {
      for (unsigned i = 0; i < n; ++i) offered.push_back(images[i].base_address);
    };
    auto image = [&](unsigned epoch, unsigned page, unsigned side = 512) {
      probe.observe(epoch, Fetch{20, page, {side-1, side-1}}, true, offer);
    };
    for (unsigned i = 0; i < 4; ++i) image(3, 17+i*64);
    image(5, 1000);  // New load discards the previous run.
    assert(offered.empty());
    for (unsigned i = 1; i < 4; ++i) image(5, 1000+i*64);
    image(5, 3000);
    assert((offered == std::vector<unsigned>{1000,1064,1128,1192}));
    offered.clear();
    for (unsigned i = 0; i < 66; ++i) image(5, 4000+i*8, 128);
    for (unsigned i = 0; i < 5; ++i) image(5, 5000+i*256, 1024);
    image(5, 8000);
    assert(offered.empty());
    for (unsigned i = 1; i < 5; ++i) image(5, 8000+i*96);
    probe.observe(5, Fetch{}, false, offer);
    assert(offered.size() == 5 && offered[4] == 8384);
    offered.clear();
    for (unsigned i = 0; i < 9; ++i) image(5, 9000+i*64);
    probe.observe(5, Fetch{}, false, offer);
    assert(offered.empty());
    for (unsigned i = 0; i < 8; ++i) image(5, 10000+i*64);
    probe.observe(5, Fetch{}, false, offer);
    assert(offered.size() == 8);
  }
  {
    ng2::nx::ChapterHud hud;
    for (unsigned i = 0; i < 4; ++i) assert(!hud.release(1, true, true, 0xffff));
    assert(!hud.release(1, false, true, 3));
    // A direct checkpoint must release promptly. A retry gets a fresh
    // transition even if the previous HUD was still up at the reload.
    assert(hud.release(1, true, false, 0xffff));
    for (unsigned i = 0; i < 4; ++i) assert(!hud.release(2, true, true, 0xffff));
    for (unsigned i = 0; i < 4; ++i) assert(!hud.release(3, true, true, 0xffff));
    assert(hud.release(3, true, true, 0xffff));
    assert(hud.release(4, true, true, 7));
  }
  using Budget = ng2::nx::StreamBudget;
  static_assert(Budget::spare(1,11000000,false) && !Budget::spare(1,11000001,false));
  static_assert(!Budget::spare(0,15,false) && !Budget::spare(15,14,false) && !Budget::spare(1,2,true));
  static_assert(!Budget::fits(0,0,0) && !Budget::fits(Budget::perSwap+1,0,0));
  static_assert(!Budget::fits(1,0,Budget::images) && !Budget::fits(2,Budget::bytes-1,0));
  static_assert(Budget::fits(1,Budget::bytes-1,Budget::images-1));
  static_assert(Budget::candidate(18,128,128) && Budget::candidate(20,256,512));
  static_assert(!Budget::candidate(18,127,120) && !Budget::candidate(20,256,513));
  static_assert(!Budget::candidate(21,128,128) && !Budget::candidate(18,0xfffffffdu,128));
  static_assert(Budget::retain(64,6u<<20) && !Budget::retain(0,0));
  static_assert(!Budget::retain(65,1024) && !Budget::retain(1,(6u<<20)+1));
  {
    ng2::nx::TextureNeighborhood pages;
    assert(!pages.active(3));
    pages.note(3, 60*4096, 4*4096);
    for (unsigned gap = 0; gap <= 10; ++gap) {
      assert(pages.near(2,(64+gap)*4096,8192) == (gap <= 8));
      assert(pages.near(3,(58-gap)*4096,8191) == (gap <= 8));
    }
    assert(!pages.near(3,61*4096,8192));
    assert(!pages.near(5,64*4096,8192));
    pages.note(5,0,1);
    assert(!pages.near(4,64*4096,8192) && pages.near(4,4096,8192));
    constexpr unsigned limit = 512u<<20;
    pages.note(5,limit-4096,4096);
    assert(pages.near(5,limit-8192,4096));
    assert(!pages.near(5,limit-4096,8192) && !pages.near(5,limit,1));
    assert(!pages.near(5,1,4096) && !pages.near(5,4096,UINT64_MAX));
  }
  for (unsigned stage = 0; stage < 115; ++stage)
    assert(ng2::nx::MissionLoad(stage) == (stage >= 58 && stage < 109));
  static_assert(!ng2::nx::MissionLoad(0xffff));
  ng2::nx::TextureSchedule<Fetch> schedule;
  std::vector<uint32_t> pages;
  std::vector<uint32_t> later, interior, late;
  std::vector<uint32_t> enemy;
  uint32_t mission = 0;
  auto push = [&](uint32_t address, uint32_t format, uint32_t page, uint32_t w, uint32_t h) {
    schedule.Observe(address, {format, page, {w - 1, h - 1}},
                     [&](const Fetch& f, ng2::nx::TexturePhase phase) {
                       if (phase == ng2::nx::TexturePhase::MissionEnemy) enemy.push_back(f.base_address);
                       else if (phase == ng2::nx::TexturePhase::Late) late.push_back(f.base_address);
                       else if (phase == ng2::nx::TexturePhase::Interior) interior.push_back(f.base_address);
                       else (phase == ng2::nx::TexturePhase::Exterior ? later : pages).push_back(f.base_address);
                     }, mission);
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
  mission = 61;
  pages.clear();
  late.clear();
  for (unsigned i = 0; i < 400; ++i) push(200 + i * 52, 20, 100 + i * 4, 128, 128);
  assert(pages.empty() && late.empty());
  for (unsigned i = 0; i < 230; ++i) push(200 + i * 52, 18, 500 + i * 2, 128, 128);
  assert(pages.size() == 134 && pages.front() == 500 && pages.back() == 904);
  assert(pages[14] == 528 && pages[15] == 566);
  assert(pages[pages.size() - 7] == 864 && pages[pages.size() - 6] == 894);
  pages.clear();
  push(200, 18, 500, 128, 128);
  push(252, 18, 502, 128, 128);
  mission = 0;
  push(304, 18, 504, 128, 128);
  assert(pages.empty());
  mission = 62;
  push(200, 18, 500, 128, 128);
  push(252, 18, 502, 128, 128);
  push(304, 18, 505, 128, 128);
  assert(pages.empty());
  for (uint32_t base : {60u, 12000u}) {
    push(200, 18, base, 256, 256);
    push(252, 20, base + 8, 128, 128);
    push(304, 20, base + 12, 64, 64);
    for (unsigned i = 3; i < 151; ++i) push(200 + i * 52, 18, base + i, 256, 128);
    assert(pages.size() == 109 && pages[0] == base + 20 && pages[1] == base + 39);
    assert(pages[54] == base + 92 && pages[55] == base + 94 && pages.back() == base + 147);
    pages.clear();
    push(200, 20, base, 256, 128);
    push(252, 20, base + 8, 256, 128);
    push(304, 20, base + 16, 128, 128);
    push(356, 20, base + 20, 128, 128);
    for (unsigned i = 0; i < 52; ++i) push(200 + i * 52, 20, base + i * 4, 128, 128);
    push(200 + 52 * 52, 18, base + 384, 1024, 1024);
    assert(pages.size() == 2 && pages.back() == base + 384);
    pages.clear();

    // Two sets of enemy draws during the opening, once at each relocation.
    using T = ng2::nx::PackTexture;
    auto checkPack = [&](T a, T b, T c, unsigned count, unsigned skip = ~0u) {
      for (unsigned mismatch : {1u, 0u}) {
        push(200, a.format, base + a.page, a.width, a.height);
        push(252, b.format, base + b.page, b.width, b.height);
        assert(pages.empty());
        push(304, c.format, base + c.page + mismatch, c.width, c.height);
        for (unsigned i = 3; i <= count; ++i)
          push(200 + 52 * i, 18, base + 128 + i, 128, 128);
        if (mismatch) {
          assert(pages.empty());
          continue;
        }
        assert(pages.size() == count - (skip < count));
        assert(pages.front() == base && pages.back() == base + 128 + count - 1);
        for (unsigned page : pages)
          if (skip < count) assert(page != base + 128 + skip);
        pages.clear();
      }
    };
    checkPack({20,128,128,0}, {20,512,512,4}, {20,512,512,100}, 15, 13);
    checkPack({20,128,64,0}, {18,128,64,4}, {18,256,128,6}, 6);
    checkPack({20,128,128,0}, {18,512,512,4}, {20,512,512,36}, 38);
    checkPack({18,512,512,0}, {20,256,256,32}, {18,256,256,48}, 4);

    for (unsigned mismatch : {1u, 0u}) {
      for (unsigned i = 0; i < 424; ++i) {
        T t{20,128,128,4 * i};
        switch (i) {
          case 256: t = {20,128,128,1114}; break;
          case 257: t = {18,64,64,1118}; break;
          case 260: t = {20,64,64,1128}; break;
          case 262: t = {20,64,64,1136}; break;
          case 273: t = {20,128,128,1180}; break;
          case 275: case 276: case 277: t.page = 1188 + 4 * (i - 275); break;
        }
        push(200 + 52 * i, t.format, base + t.page + (i >= 256 ? mismatch : 0), t.width, t.height);
      }
      assert(pages.size() == (mismatch ? 0 : 8));
      if (!mismatch) assert(pages[4] == base + 1180 && pages.back() == base + 1196);
      pages.clear();
    }
  }

  assert(enemy.empty());
  for (unsigned off : {1u, 0u}) {
    for (unsigned i = 0; i < 32; ++i)
      push(1000 + 52 * i, 18, 240 + i * 8 + (i == 2 ? off : 0), 256, 256);
    assert(enemy.size() == (off ? 0 : 28));
  }
  assert(pages.empty());
  assert(enemy.front() == 240 && enemy.back() == 240 + 27 * 8);

  // Different TU3 missions can share the same opening assets. Check
  // relocation, descriptor corruption, the long effects array, and a
  // stage transition without a gap in the object addresses.
  for (unsigned stage : {58u, 65u, 81u, 107u, 108u}) {
    mission = stage;
    const unsigned base = stage * 200;
    for (unsigned bad : {0u, 2u, 17u, 20u, 21u, 22u, 23u, 24u}) {
      for (unsigned i = 0; i < 21; ++i)
        push(100 + 52*i, 20, base + 4*i + (i == bad), 128, 128);
      push(100 + 52*21, 18, base + 84 + (bad == 21), 1024, 512);
      push(100 + 52*22, 18, base + 148, 512, 512 + (bad == 22));
      assert(pages.empty());
      push(100 + 52*23, bad == 23 ? 20 : 18, base + 196, 512, 1024);
      assert(pages.size() == (bad == 24 ? 24 : 0));
      for (unsigned i = 24; i < 45; ++i) push(100 + 52*i, 18, base + 300 + i, 512, 512);
      assert(pages.size() == (bad == 24 ? 41 : 0));
      if (!pages.empty()) {
        assert(pages[0] == base && pages[38] == base + 338 && pages[39] == base + 340);
        assert(pages[40] == base + 341);
      }
      pages.clear();
    }
    for (unsigned i = 0; i < 424; ++i) push(100 + i*52, 20, base + i*4, 128, 128);
    for (unsigned i = 0; i < 28; ++i) push(100 + i*52, 18, base + i*8, 256, 256);
    assert(pages.empty() && enemy.size() == 28);
    push(100, 20, base, 512, 1024);
    push(152, 20, base + 128, 256, 128);
    push(204, 20, base + 136, 256, 256);
    for (unsigned i = 3; i < 24; ++i) push(100 + i*52, 20, base + 160 + i*4, 128, 128);
    assert(pages.size() == 23);
    pages.clear();
    push(100, 20, base, 512, 1024);
    push(152, 20, base + 128, 256, 128);
    mission = 61;
    push(204, 20, base + 136, 256, 256);
    assert(pages.empty());
  }

  using Window = ng2::nx::MissionEnemyWindow;
  Window sizes;
  assert(!sizes.mark(0));
  assert(!sizes.mark(0xffffffffu));
  assert(sizes.mark(2u << 20));
  assert(!sizes.mark(1) && sizes.marked == 1);
  struct Item { bool enemy; };
  for (unsigned firstDraw : {24u, 51u, 56u, 62u}) {
    Window quota;
    std::unordered_map<unsigned, Item> ready;
    for (auto k : enemy) ready[k] = {quota.mark(32768)};
    assert(quota.marked == 28 && !quota.mark(1));
    for (unsigned i = 0; i < 9; ++i) ready[i] = {false};
    unsigned released = 0, expired = 0;
    for (unsigned swap = Window::normalSwaps + 1; swap <= firstDraw; ++swap) {
      auto previous = released;
      ng2::nx::RetireStageTextures(ready, swap, [&](Item& r) {
        ++released;
        if (r.enemy) ++expired;
      });
      assert(released - previous <= 6);
      if (swap == 25) assert(released == 6 && expired == 0);
      if (swap == 26) assert(released == 9 && expired == 0);
      if (swap <= 56) assert(expired == 0);
    }
    if (firstDraw <= 56) {
      for (auto k : enemy) assert(ready.erase(k) == 1);
    } else {
      assert(ready.empty() && expired == 28);
    }
  }
  std::unordered_map<unsigned, Item> chapter{{1, {true}}, {2, {false}}};
  ng2::nx::RetireStageTextures(chapter, 0, [](Item&) {});
  assert(chapter.empty());
}
