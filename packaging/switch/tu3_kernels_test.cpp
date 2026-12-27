#include "frame_bindings.h"
#include "lighting_vertex.h"
#include "skin_stream.h"
#include "tu3_kernels.h"
#include "opening_pace.h"
#include "../../src/high_fps/vfr_predict.h"
#include "visibility_scratch.h"

#include <cassert>
#include <bit>
#include <cmath>
#include <cstdio>
#include <random>
#include <vector>

using namespace ng2::nx;
static std::mt19937 rng(0x120540);

static void CheckStreams() {
  for (unsigned stride : {28u, 32u, 36u, 44u, 48u}) {
    for (unsigned count : {1u, 2u, 31u, 256u}) {
      const auto size = count * stride;
      std::vector<uint8_t> src(size + 1), out(size + 2, 0xa5);
      for (auto& b : src) b = rng();
      const auto bound = SkinStream::pack(out.data() + 1, src.data() + 1, size, stride);
      unsigned high = 0;
      for (unsigned a = 1; a <= size; a += stride) {
        high = std::max({high, unsigned(src[a + 14]), unsigned(src[a + 15])});
        for (unsigned i = 0; i < stride; ++i) {
          unsigned swap = 1;
          if (i < 12 || (stride >= 32 && i >= 16 && i < 20) ||
              (stride == 44 && i >= 32 && i < 36) || (stride == 48 && i >= 36 && i < 40))
            swap = 3;
          if ((i >= 12 && i < 16) || i >= stride - 4) swap = 0;
          assert(out[a + i] == src[a + (i ^ swap)]);
        }
      }
      assert(bound == high + 1 && out.front() == 0xa5 && out.back() == 0xa5);
    }
  }
  using S = SkinStream;
  std::array<uint8_t, 64> input{}, output{};
  input.fill(0x55);
  for (unsigned invalid : {0u, 12u, 40u, 52u, ~0u})
    assert(!S::pack(output.data(), input.data(), input.size(), invalid));
  for (auto byte : output) assert(!byte);
  S cache;
  std::vector<uint8_t> data(S::pageSize), gpu(S::capacity);
  bool hit;
  unsigned bound, reads = 0;
  uint64_t stamp = 1, dirty = 1;
  auto lookup = [&](unsigned slot, unsigned addr, unsigned size, unsigned stride = 32) {
    return cache.lookup(slot, addr, size, stride, stamp,
        [&](auto, auto, auto last) { return last >= dirty; },
        [&](auto, auto) { ++reads; return data.data(); }, gpu.data(), hit, bound);
  };
  assert(lookup(0, 4080, 96) == 0 && !hit && bound == 1);
  ++stamp;
  assert(lookup(1, 4080, 96) == 0 && hit && reads == 1);
  dirty = ++stamp;
  data[46] = 255;
  auto replace = lookup(2, 4080, 96);
  assert(replace != 0 && replace != S::miss && !hit && bound == 256);
  assert(!gpu[46] && gpu[replace + 46] == 255);
  assert(lookup(1, 4080, 96, 48) != replace && !hit);
  assert(lookup(0, 4096, S::pageSize + 1) == S::miss);
  assert(lookup(0, 4096, 32, 24) == S::miss);
  for (unsigned i = 1; i < S::pages; ++i)
    assert(lookup(0, i * S::pageSize, S::pageSize) == i * S::pageSize);
  assert(lookup(2, 0, S::pageSize) == S::miss);
  cache.retire(1);
  cache.retire(2);
  assert(lookup(2, 0, S::pageSize) == S::miss);
  cache.retire(0);
  assert(lookup(2, 0, S::pageSize) != S::miss && !hit);
}

static void CheckPalette() {
  using G = GeometryVertex;
  std::array<uint8_t, G::paletteBytes> src;
  std::array<uint8_t, G::paletteUploadBytes> full{}, shorter;
  for (unsigned n = 1; n <= 256; ++n) {
    for (unsigned i = 0; i < src.size(); i += 4)
      PutBigWord(src.data() + i, (rng() % 700 == 0) ? 0 : 0x3f000000u | (rng() & 0x807fffff));
    shorter.fill(0xcd);
    G::pack(full.data(), src.data());
    G::pack(shorter.data(), src.data(), n);
    assert(!std::memcmp(full.data(), shorter.data(), 48 * n));
    for (unsigned i = n * 48; i < G::paletteBytes; ++i) assert(shorter[i] == 0xcd);
    uint32_t a[2], b[2];
    std::memcpy(a, full.data() + G::paletteBytes, 8);
    std::memcpy(b, shorter.data() + G::paletteBytes, 8);
    for (unsigned i = 0; i < n; ++i) {
      assert((i < a[0]) == (i < b[0]));
      assert((i != a[0] && i < a[1]) == (i != b[0] && i < b[1]));
    }
  }
}

#ifdef __aarch64__
static void CheckAudio() {
  assert(!DelayEligible(1, 4) && !DelayEligible(0, 3) && !DelayEligible(256, 512));
  auto gen = [] { return int32_t(rng()) / 2147483648.f; };
  auto mad = [](float a, float b, float c) { return float(std::fma(double(a), double(b), double(c))); };
  std::array<uint8_t, 44 + 2048 * 4> line{};
  auto* p = line.data();
  PutBigWord(p + 36, 1793);
  assert(!MixEligible(p));
  PutBigWord(p + 36, 0);
  for (unsigned i = 0; i < 3; ++i) {
    PutBigWord(p + 12 * i, i + 1);
    assert(!MixEligible(p));
    PutBigWord(p + 12 * i, 0);
  }
  std::array<float, 2048> samples;
  for (unsigned i = 0; i < 2048; ++i)
    PutBigWord(p + 44 + 4*i, std::bit_cast<uint32_t>(samples[i] = gen()));
  std::array<uint8_t, 1024> input{};
  std::array<uint8_t, 1028> a, b, left, right;
  float l = gen(), r = gen();
  PutBigWord(p + 8, std::bit_cast<uint32_t>(l));
  PutBigWord(p + 32, std::bit_cast<uint32_t>(r));
  for (unsigned n = 0; n < 1024; ++n) {
    unsigned shift[3];
    float gain[3];
    for (unsigned j = 0; j < 3; ++j) {
      shift[j] = n == 0 ? 0 : n == 1 ? 4 : 4 + (rng() % 2044);
      gain[j] = gen();
      PutBigWord(p + 12*j, shift[j]);
      PutBigWord(p + 12*j + 4, std::bit_cast<uint32_t>(gain[j]));
    }
    const unsigned start = (n * 256) & 2047;
    assert(MixEligible(p) && BigWord(p + 36) == start);
    PutBigWord(a.data(), std::bit_cast<uint32_t>(l));
    PutBigWord(b.data(), std::bit_cast<uint32_t>(r));
    for (unsigned i = 0; i < 256; ++i) {
      auto tap = [&](unsigned j) { return samples[(start + i - shift[j]) & 2047]; };
      l = mad(gain[1], tap(1), gain[0] * tap(0));
      r = gain[2] * tap(2);
      PutBigWord(input.data() + i*4, std::bit_cast<uint32_t>(samples[start + i] = gen()));
      PutBigWord(a.data() + 4 + i*4, std::bit_cast<uint32_t>(l));
      PutBigWord(b.data() + 4 + i*4, std::bit_cast<uint32_t>(r));
    }
    MixBlock(p, input.data(), left.data(), right.data());
    assert(a == left && b == right);
    assert(BigWord(p + 8) == std::bit_cast<uint32_t>(l) && BigWord(p + 32) == std::bit_cast<uint32_t>(r));
    for (unsigned i = 0; i < 2048; ++i)
      assert(BigWord(p + 44 + 4*i) == std::bit_cast<uint32_t>(samples[i]));
  }
  for (unsigned delay = 4; delay < 512; ++delay) {
    std::array<float, 512> ring;
    std::array<uint8_t, 24 + 512 * 4> state{};
    float f = gen(), k = gen(), carry = gen();
    PutBigWord(state.data() + 4, std::bit_cast<uint32_t>(f));
    PutBigWord(state.data() + 8, std::bit_cast<uint32_t>(k));
    PutBigWord(state.data() + 12, std::bit_cast<uint32_t>(carry));
    for (unsigned i = 0; i < 512; ++i)
      PutBigWord(state.data() + 24 + 4*i, std::bit_cast<uint32_t>(ring[i] = gen()));
    for (auto pos : {0u, 256u, 0u}) {
      std::array<uint8_t, 257 * 4> data{}, expected{};
      for (unsigned i = 0; i < 256; ++i) {
        float x = gen(), old = ring[(pos + i - delay) & 511];
        PutBigWord(data.data() + 4*i, std::bit_cast<uint32_t>(x));
        PutBigWord(expected.data() + 4*i, std::bit_cast<uint32_t>(carry));
        ring[pos + i] = mad(k, old, x);
        carry = mad(f, ring[pos+i], old);
      }
      PutBigWord(expected.data() + 1024, std::bit_cast<uint32_t>(carry));
      DelayBlock(state.data(), data.data(), pos, delay);
      assert(data == expected && BigWord(state.data() + 16) == (pos ^ 256));
      assert(BigWord(state.data() + 12) == std::bit_cast<uint32_t>(carry));
      for (unsigned i = 0; i < 512; ++i)
        assert(BigWord(state.data() + 24 + 4*i) == std::bit_cast<uint32_t>(ring[i]));
    }
  }
}
#endif

#if defined(__aarch64__)
template<unsigned Offset = 0>
static void CheckLeft(const VisibilityScratch& scratch, const uint8_t* data) {
  uint8_t got[16];
  scratch.LoadLeft<Offset>(got);
  for (unsigned b = 0; b < 16; ++b) {
    const unsigned skip = Offset % 16;
    const uint8_t expected = b < skip ? 0 : data[Offset + 15 - b];
    assert(got[b] == expected);
  }
  if constexpr (Offset < 60) CheckLeft<Offset + 4>(scratch, data);
}

static void CheckScratch() {
  for (unsigned i = 0; i < 1024; ++i) {
    alignas(16) uint8_t input[64], out[64];
    for (auto& byte : input) byte = uint8_t(rng());
    VisibilityScratch scratch(input);
    CheckLeft(scratch, input);
    for (unsigned w = 0; w != 16; ++w) {
      const uint32_t value = rng();
      scratch.words[w] = value;
      for (unsigned b = 0; b != 4; ++b) input[4*w + b] = uint8_t(value >> (24 - b*8));
      CheckLeft(scratch, input);
    }
    scratch.Save(out);
    assert(!std::memcmp(input, out, sizeof(input)));
  }
}
#endif

static void CheckOpeningClock() {
  using namespace ng2::high_fps::vfr_predict;
  // Fractional 30 Hz script ticks must fit two 60 Hz display slots,
  // including the 1 ns rounding boundary. Never request a third slot.
  constexpr int64_t second = 1000000000;
  for (int64_t tick = 0; tick < 18000; ++tick) {
    int64_t start = tick * second / 30;
    int64_t end = (tick + 1) * second / 30;
    int64_t mid = (2 * tick + 1) * second / openingHz;
    assert(std::abs(ResolveAlpha({mid, start, start, end-start}).alpha - 0.5) < 1e-7);
    assert(ResolveAlpha({end, mid, start, end-start}).alpha == 1.0);
    ContinueInput in{};
    in.nextSlotNs = mid + 16666667;
    in.windowEndNs = end;
    in.windowPeriodNs = end - start;
    in.horizonEpsNs = 250000;
    assert(ContinuePassReason(in) == ContinueReason::kContinue);
    in.queuedTotal = in.maxQueued;
    assert(ContinuePassReason(in) == ContinueReason::kQueueFull);
    in.queuedTotal = 0;
    in.nextSlotNs += 16666667;
    assert(ContinuePassReason(in) == ContinueReason::kHorizon);
  }
}

int main() {
  CheckOpeningClock();
  static_assert(openingPasses == 2);
  static_assert(!OpeningBlocked(false, 0));  // caption alone
  static_assert(OpeningBlocked(true, 0));    // caption plus inventory
  static_assert(OpeningBlocked(false, 1));   // paused before the first UI pass
  static_assert(OpeningBlocked(true, 2));
  static_assert(!InterpolateOpening(false, false, false, 2, 1, 2));
  static_assert(!InterpolateOpening(true, true, false, 2, 1, 2));
  static_assert(!InterpolateOpening(true, false, true, 2, 1, 2));
  static_assert(!InterpolateOpening(true, false, false, 1, 0, 1));
  static_assert(InterpolateOpening(true, false, false, 2, 0, 1));
  static_assert(InterpolateOpening(true, false, false, 0, 1, 1));
  static_assert(InterpolateOpening(true, false, false, 0, 0, 2));
#if defined(__aarch64__)
  CheckScratch();
#endif
  static_assert(OrdinaryRange(0x10000, 64) && !OrdinaryRange(0x9ffffff0, 32));
  static_assert(!OrdinaryRange(0xffffff00, 512) && !OrdinaryRange(0xa0100000, 64));
  static_assert(Separate(100, 80, 180, 16) && !Separate(150, 24, 100, 64));
  struct Node { TextureFootprint footprint; unsigned version; };
  Node n{};
  TextureDirectory<Node> dir;
  std::array<uint32_t, 6> f{1, 2, 3, 4, 5, 6};
  uint64_t key = 0;
  n.footprint.remember(f, {4096, 0, 0, 1});
  dir.remember(4096, n, 12345);
  ++n.version;
  assert(dir.find(4096, f, key) == &n && key == 12345 && n.version == 1);
  for (auto& field : f) {
    field ^= 1;
    assert(!dir.find(4096, f, key));
    field ^= 1;
  }
  CheckStreams();
  CheckPalette();
#ifdef __aarch64__
  CheckAudio();
#endif
  puts("TU3 vertex, palette, cache, range and audio tests passed");
}
