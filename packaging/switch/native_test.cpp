// Deterministic boundary and randomized checks, no disc required.
#include "frame_event.h"
#include "native_bank.h"
#include "native_draw.h"
#include "native_math.h"

#include <array>
#include <atomic>
#include <cassert>
#include <cstdio>
#include <limits>
#include <random>
#include <thread>

using namespace ng2::nx;
using namespace std::chrono_literals;
static std::mt19937 rng(54060);

static void Put(uint8_t* dst, uint32_t value) {
  value = __builtin_bswap32(value);
  std::memcpy(dst, &value, sizeof(value));
}

static void TestDraw() {
  auto check = [](uint32_t bits) {
    unsigned blocks = 0;
    for (unsigned i = 0; i < 32; ++i) {
      if (!(bits & (0x80000000u >> i))) continue;
      blocks |= 1u << (i * 24 / 64);
      blocks |= 1u << ((i * 24 + 23) / 64);
    }
    assert(FetchBlocks(bits) == blocks);
  };
  check(0);
  check(~0u);
  for (unsigned i = 0; i < 32; ++i) check(1u << i);
  for (unsigned i = 0; i < 10000; ++i) check(rng());
  assert(SimpleDraw(65535, 4, 4, 2));
  assert(!SimpleDraw(65536, 4, 8, 0));
  assert(!SimpleDraw(1, 12, 8, 0));
  assert(!SimpleDraw(1, 4, 8, 1));
  assert(!SimpleDraw(1, 0xfffffffc, ~0u, 0));
  assert(!SimpleDraw(1, 6, 8, 0));
  auto test = [](DrawPacket p, std::initializer_list<uint32_t> words) {
    assert(p.bytes == words.size() * 4);
    unsigned i = 0;
    for (auto v : words) assert(v == __builtin_bswap32(p.data[i++]));
  };
  test(MakePacket(false, 4, 11, 12, 0, 0, 0, 1, 0x83),
       {0x2102, 11, 0xc0012201, 0x103, 0x000c0084});
  test(MakePacket(true, 0, 20, 3, 6, 0, 0xa0000000, 0, 63),
       {0x2102, 0, 0xc0032201, 63, 0x00030006, 12, 3});
  test(MakePacket(true, 0, 5, 16, 2, 0xe0000000, 0xe0001000, 1, 0),
       {0x2102, 0, 0xc0032201, 256, 0x00100806, 0x2008, 0xc0000020});
  uint8_t old[24] = {}, image[24] = {};
  Put(old, ~0u);
  Put(old + 4, 0x800);
  Put(old + 16, 3);
  Put(image + 4, 0xe0000000);
  Put(image + 16, (2u << 2) | (10u << 6));
  const auto binding = BindTexture(old, image, 5, 8);
  assert(binding.minMip == 5);
  assert(__builtin_bswap32(binding.data[0]) == 0x3ffc00);
  assert(__builtin_bswap32(binding.data[1]) == 0x1800);
  assert(__builtin_bswap32(binding.data[4]) == (3 | (5 << 2) | (8 << 6)));
}

static void CheckParticleRange() {
  constexpr uint32_t edge[] = {0, 1, 0x007fffff, 0x00800000, 0x00800001, 0x3c40c0c2,
                               0x3f7fffff, 0x3f800000, 0x3f800001, 0x7f7fffff, 0x7f800000,
                               0x7fc00000, 0x80000000, 0x80000001, 0xbf800000, 0xff800000};
  auto valid = [](uint32_t v) {
    const auto exponent = (v >> 23) & 255u;
    return !(v >> 31) && exponent && (exponent < 127 || (exponent == 127 && !(v & 0x7fffffu)));
  };
  assert(!ColorRegister::normalized(nullptr, 0x3c40c0c2));
  for (uint32_t r : edge) for (uint32_t g : edge) for (uint32_t b : edge)
    for (uint32_t a : edge) for (uint32_t ref : edge) {
      const uint32_t rgba[]{r, g, b, a};
      bool expected = (!r || valid(r)) && (!g || valid(g)) && (!b || valid(b)) && valid(a) && valid(ref);
      assert(ColorRegister::normalized(rgba, ref) == expected);
    }
}

static void CheckParticleRows() {
  using R = ParticleRows;
  using C = ColorRegister;
  static_assert(R::material(C::world, C::color) == 1 && R::material(C::world, C::tint) == 2);
  static_assert(!R::material(C::view, C::color) && !R::material(C::world, 1));
  static_assert(R::base == 48 && R::stride == 7 && R::capacity == 16);
  NativeBank bank{};
  std::mt19937 random(0x4187);
  std::array<uint8_t, 4096> actual{}, expected{};
  for (auto& b : expected) b = uint8_t(random());
  actual = expected;
  for (unsigned n = 0; n < R::capacity; ++n) {
    for (auto& b : bank.native) b = random();
    R rows;
    rows.capture(bank);
    rows.store(actual.data(), n);
    const auto* vs = bank.Words(0x780);
    size_t at = (48 + 7 * n) * 16;
    for (unsigned slot : {0u,1u,3u,21u,22u,24u}) {
      std::memcpy(&expected[at], vs + 4 * slot, 16);
      at += 16;
    }
    std::memcpy(&expected[at], bank.Words(0x1780 + 320), 16);
    assert(actual == expected);
    // Every word of the camera and fog constants must break the group.
    for (unsigned i = 0; i < 256 * 4; ++i) {
      auto& word = bank.native[(0x780 - NativeBank::Begin) / 4 + i];
      word ^= 0x80000000u;
      R next;
      next.capture(bank);
      const auto slot = i / 4;
      const bool shared = slot == 16 || (slot >= 43 && slot <= 46);
      assert(rows.matches(next) == !shared);
      word ^= 0x80000000u;
    }
  }
}

static void CheckDeferredParticles() {
  using C = ColorRegister;
  NativeBank bank{};
  uint64_t v[4] = {C::worldMask}, p[4] = {C::bit};
  auto eligible = [&] { return ParticleRows::canDefer(bank, C::world, v, C::color, p); };
  uint8_t block[64]{};
  for (unsigned start = 0; start < 256; start += 4) {
    assert(!eligible());
    bank.Update(0x1780 + C::offset, block);
    assert(!eligible());
    bank.Update(0x780 + start * 16, block);
    const bool changed = start < 64 && ((C::worldMask >> start) & 15);
    assert(eligible() == changed);
    assert(ParticleRows::canDefer(bank, C::world, v, C::tint, p) == changed);
    assert(!ParticleRows::canDefer(bank, C::view, v, C::color, p));
    p[0] ^= 1;
    assert(!eligible());
    p[0] ^= 1;
    // Reading and folding a whole group must leave every pending write
    // available for the first draw which actually needs an upload.
    uint8_t data[4096]{};
    for (unsigned i = 0; i < ParticleRows::capacity; ++i) {
      ParticleRows rows;
      rows.capture(bank);
      rows.store(data, i);
      assert(eligible() == changed && bank.UniformChanged(1, p));
    }
    bank.Uploaded(0);
    assert(!eligible() && bank.UniformChanged(1, p));
    bank.Uploaded(1);
  }
}

static void CheckPackedColor() {
  using Slot = ColorRegister;
  for (auto vs : {Slot::world, Slot::view}) {
    for (auto ps : {Slot::color, Slot::tint}) {
      uint64_t v[4] = {vs == Slot::world ? Slot::worldMask : Slot::viewMask};
      uint64_t p[4] = {Slot::bit};
      assert(Slot::offset == 320 && Slot::accepts(true, vs, v, ps, p));
      assert(!Slot::accepts(false, vs, v, ps, p));
      assert(!Slot::accepts(true, vs ^ 1, v, ps, p));
      assert(!Slot::accepts(true, vs, v, ps ^ 1, p));
      for (unsigned i = 0; i < 256; ++i) {
        const auto bit = 1ull << (i & 63);
        v[i / 64] ^= bit;
        assert(!Slot::accepts(true, vs, v, ps, p));
        v[i / 64] ^= bit;
        p[i / 64] ^= bit;
        assert(!Slot::accepts(true, vs, v, ps, p));
        p[i / 64] ^= bit;
      }
    }
  }
}

static void TestBank() {
  NativeBank bank;
  uint8_t block[65]{};
  for (uint32_t off = bank.Begin; off < bank.End; off += 64) {
    for (unsigned i = 0; i < 64; i += 4) Put(block + 1 + i, off + i);
    bank.Update(off, block + 1);
  }
  for (unsigned i = bank.Begin; i < bank.End; i += 4) assert(*bank.Words(i) == i);
  for (unsigned i = 0; i < 4; ++i) {
    assert(bank.uniformWrites[0][i] == UINT64_MAX);
    assert(bank.uniformWrites[1][i] == (i < 3 ? UINT64_MAX : UINT32_MAX));
  }
  for (unsigned stage = 0; stage < 2; ++stage) {
    const unsigned n = stage ? 224 : 256;
    for (unsigned start = 0; start < n; start += 4) {
      bank.Uploaded(0);
      bank.Uploaded(1);
      bank.Update((stage ? 0x1780 : 0x780) + start * 16, block + 1);
      uint64_t available[4]{};
      available[start / 64] = uint64_t(1) << (start % 64);
      available[0] |= 1;
      for (unsigned r = 0; r < 256; ++r) {
        uint64_t mask[4]{};
        mask[r / 64] = uint64_t(1) << (r % 64);
        assert(NativeBank::Covers(available, mask) == (r == start || !r));
        assert(bank.UniformChanged(stage, mask) == (r / 4 == start / 4));
        assert(!bank.UniformChanged(1 - stage, mask));
      }
      uint64_t first[4]{1};
      assert(NativeBank::Covers(available, first));
      assert(bank.UniformChanged(stage, first) == !start);
      assert(bank.UniformChanged(stage, available));
      assert(NativeBank::Covers(available, available));
      assert(NativeBank::Covers(first, available) == !start);
    }
  }
  struct Range { unsigned first, count, offset; };
  const Range ranges[] = {{0x2000, 16, 0x2880}, {0x2100, 21, 0x28cc}, {0x2180, 5, 0x2920},
                          {0x2200, 12, 0x2934}, {0x2280, 21, 0x2964}, {0x2300, 38, 0x29b8},
                          {0x2380, 8, 0x2a50}};
  for (unsigned i = 0x1fff; i <= 0x2400; ++i) {
    uint32_t expected = 0;
    for (auto r : ranges) if (i - r.first < r.count) expected = r.offset + 4 * (i - r.first);
    assert(bank.Register(i) == expected);
  }
  auto checkCopy = [&](const uint64_t (&mask)[4], unsigned n, unsigned off) {
    // Check both the unaligned output and all untouched bytes, including
    // a packed pixel constant in a gap and guards on either end.
    std::array<uint8_t, 4098> actual;
    actual.fill(0xbd);
    auto expected = actual;
    bank.CopyRegisters(actual.data() + 1, off, mask, n);
    for (unsigned r = 0; r < n; ++r)
      if ((mask[r / 64] >> (r % 64)) & 1)
        std::memcpy(expected.data() + 1 + 16*r, bank.Words(off + 16*r), 16);
    assert(actual == expected);
  };
  for (unsigned n = 0; n <= 256; ++n) {
    uint64_t mask[4]{ColorRegister::worldMask};
    checkCopy(mask, n, 0x780);
    mask[1] = mask[2] = mask[3] = ~uint64_t{0};
    checkCopy(mask, n, 0x780);
    mask[0] = ~uint64_t{0};
    checkCopy(mask, n, 0x780);
    if (n <= 224) checkCopy(mask, n, 0x1780);
  }
  for (unsigned i = 0; i < 256; ++i) {
    uint64_t mask[4]{ColorRegister::worldMask};
    mask[i / 64] ^= uint64_t{1} << (i & 63);
    checkCopy(mask, 256, 0x780);
  }
  for (unsigned trial = 0; trial < 2000; ++trial) {
    uint64_t mask[4];
    for (auto& m : mask) m = trial == 0 ? ~0ull : trial == 1 ? 0 : (uint64_t(rng()) << 32) | rng();
    const unsigned n = trial % 2 ? 224 : 256;
    checkCopy(mask, n, n == 256 ? 0x780 : 0x1780);
  }
  uint8_t decl[76]{};
  Put(decl + 24, 2);
  Put(decl + 52, 0x10008);
  Put(decl + 56, 123);
  Put(decl + 60, 0x020100);
  Put(decl + 72, 0x020100);
  bank.Decode(44, decl, 76);
  assert(bank.decodedAddress == 44 && bank.Find(2, 1)->type == 123);
  assert(bank.Find(2, 1)->streamOffset == 0x10008 && !bank.Find(2, 2));
  bank.Decode(45, decl, 75);
  assert(!bank.decodedAddress);
  Put(decl + 72, 0x100000);
  bank.Decode(46, decl, 76);
  assert(!bank.decodedAddress);
  Put(decl + 24, 0);
  bank.Decode(47, decl, 52);
  assert(bank.decodedAddress == 47 && !bank.Find(2, 1));
}

static void TestPose() {
  uint8_t from[65], to[65];
  for (auto& v : from) v = uint8_t(rng());
  CopyPose(to + 1, from + 1);
  assert(!std::memcmp(from + 1, to + 1, 64));
#ifdef __aarch64__
  auto store = [](uint8_t* at, float f) { Put(at, std::bit_cast<uint32_t>(f)); };
  uint8_t box[48]{}, sphere[16]{};
  for (unsigned i = 0; i < 12; i += 4) {
    store(box + 16 + i, -2);
    store(box + 32 + i, 2);
  }
  store(sphere + 12, 1);
  for (unsigned i = 0; i < 12; i += 4) {
    for (float v : {-3.f, 3.f, 3.01f, -3.01f, std::numeric_limits<float>::quiet_NaN(), 0.f}) {
      store(sphere + i, v);
      assert(InBounds(box, sphere) == (v >= -3 && v <= 3));
    }
  }
  auto number = [] { return std::uniform_real_distribution<float>(-10, 10)(rng); };
  for (unsigned i = 0; i < 10000; ++i) {
    float a[16], b[16], c[4], result[4];
    for (auto& v : a) v = number();
    for (auto& v : b) v = number();
    for (auto& v : c) v = number();
    vst1q_f32(result, Blend(vld1q_f32(a), vld1q_f32(b), vld1q_f32(c)));
    for (unsigned j = 0; j < 4; ++j) assert(result[j] == a[j] * b[j] + c[j]);
    auto mul = [&](int j) { return vmulq_f32(vld1q_f32(a + j), vld1q_f32(b + j)); };
    vst1q_f32(result, DotRows(mul(0), mul(4), mul(8), mul(12)));
    for (unsigned j = 0; j < 16; j += 4)
      assert(result[j/4] == ((a[j]*b[j] + a[j+1]*b[j+1]) + (a[j+2]*b[j+2] + a[j+3]*b[j+3])));
  }
  uint8_t src[1024], dst[1024], start[16], step[16];
  for (unsigned i = 0; i < 4; ++i) {
    store(start + i*4, 2.f + i);
    store(step + i*4, -0.25f);
  }
  for (unsigned i = 0; i < 1024; i += 4) {
    store(src + i, 2.f);
    store(dst + i, 1.f);
  }
  Accumulate(dst, src, start, step);
  for (unsigned i = 0; i < 256; ++i)
    assert(std::bit_cast<float>(NativeBank::Big(dst + i*4)) == 1 + 2 * (2.f + i%4 - 0.25f * (i/4)));
#endif
}

static void TestHandoff() {
  HandoffDelay delay;
  for (int us : {1000, 2000, 4000, 8000, 16000, 16000}) {
    assert(delay.us == us);
    delay.Retry();
  }
  delay.Reset();
  assert(delay.us == 1000);
  FrameEvent ready, taken;
  std::atomic<unsigned> sent{}, received{};
  ready.Signal();
  assert(!ready.Wait([] { return false; }, 200us));
  assert(ready.Wait([] { return true; }, 1s));
  constexpr unsigned count = 20000;
  std::thread render([&] {
    for (unsigned i = 1; i <= count; ++i) {
      assert(ready.Wait([&] { return sent.load() == i; }, 2s));
      received.store(i);
      taken.Signal();
    }
  });
  for (unsigned i = 1; i <= count; ++i) {
    if (!(i % 16)) ready.Signal();  // stale notification
    sent.store(i);
    ready.Signal();
    assert(taken.Wait([&] { return received.load() == i; }, 2s));
  }
  render.join();
}

int main() {
  TestDraw();
  CheckPackedColor();
  CheckDeferredParticles();
  CheckParticleRange();
  CheckParticleRows();
  TestBank();
  TestPose();
  TestHandoff();
  std::puts("PASS native draw, state, constants, pose, vector math, 20000 frame handoffs");
}
