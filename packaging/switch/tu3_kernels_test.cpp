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

static void CheckWordCopies() {
  static_assert(CanCopyWords(0x10000, 0x10008, 8) && CanCopyWords(0x10008, 0x10000, 8));
  static_assert(!CanCopyWords(0x10000, 0x10008, 7) && CanCopyWords(0x10000, 0x10007, 8));
  static_assert(!CanCopyWords(0x10007, 0x10000, 8) && !CanCopyWords(0x10000, 0x10000, 8));
  static_assert(!CanCopyWords(0x20000, 0xffff, 8) && !CanCopyWords(0x9ffffff9, 0x11000, 8));
  static_assert(!CanCopyWords(0xe0000000, 0x11000, 8) && !CanCopyWords(0x11000, 0xaff00000, 8));
  struct Reg { uint64_t u64; };
  struct State { Reg r3, r4, r5, r6, r7, r8, r9, r10; };
  std::array<uint8_t, 320> input, actual, expected;
  for (unsigned i = 0; i < input.size(); ++i) input[i] = uint8_t(i * 73u + 23u);
  for (unsigned d = 0; d < 4; ++d) for (unsigned s = 0; s < 4; ++s) {
    for (unsigned n = 2; n <= 288; ++n) {
      if (!CanCopyWords(0x20000 + d, 0x10000 + s, n)) continue;
      State a{{0x123400020000ull + d}, {0x567800010000ull + s}, {0x9abc00000000ull + n},
              {11}, {22}, {33}, {44}, {55}};
      auto b = a;
      actual.fill(0xa5);
      expected = actual;
      auto* start = input.data() + s;
      CopyWords(a, [&](unsigned j) { return actual.data() + 8 + d + j; },
                [&](unsigned j) { return start + j; });
      b.r6 = b.r3;
      unsigned i = 0;
      auto copyByte = [&] {
        expected[8 + d + i] = start[i];
        ++i;
        ++b.r4.u64;
        ++b.r6.u64;
      };
      while (i < n && (b.r6.u64 & 3)) {
        copyByte();
        --b.r5.u64;
      }
      while (i + 4 <= n) {
        if (b.r4.u64 & 3) {
          b.r8.u64 = start[i+2];
          b.r9.u64 = start[i+1];
          b.r10.u64 = start[i];
        }
        b.r7.u64 = 0;
        for (unsigned j = 0; j < 4; ++j) {
          b.r7.u64 = (b.r7.u64 << 8) | start[i];
          copyByte();
        }
      }
      while (i < n) copyByte();
      assert(actual == expected && std::memcmp(&a, &b, sizeof(a)) == 0);
    }
  }
  // Short overlapping shifts are common in combat. With aligned output
  // the PPC loads an entire word before writing it. The peel uses bytes.
  for (unsigned n : {2u, 4u, 8u}) for (unsigned d = 8; d < 20; ++d) {
    for (unsigned s = 8; s < 20; ++s) {
      if (!CanCopyWords(0x20000 + d, 0x20000 + s, n)) continue;
      State a{{0x20000 + d}, {0x20000 + s}, {n}, {11}, {22}, {33}, {44}, {55}};
      expected = actual = input;
      CopyWords(a, [&](unsigned j) { return actual.data() + d + j; },
                [&](unsigned j) { return actual.data() + s + j; });
      unsigned i = 0;
      while (i < n && ((d + i) & 3)) {
        expected[d+i] = expected[s+i];
        ++i;
      }
      while (i + 4 <= n) {
        const uint32_t word = BigWord(expected.data() + s + i);
        PutBigWord(expected.data() + d + i, word);
        i += 4;
      }
      for (; i < n; ++i) expected[d+i] = expected[s+i];
      assert(actual == expected);
    }
  }
}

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
static void CheckParticleStep() {
  static_assert(EffectRange(0xed2b6360, 192) && !OrdinaryRange(0xed2b6360, 192));
  static_assert(!EffectRange(0xdf000000, 192) && !EffectRange(0xffcffff0, 192));
  static_assert(!EffectRange(0xfffffff0, 32) && EffectRange(0xffcffff0, 16));
  alignas(16) uint8_t p[192]{}, tick[16]{};
  auto set = [](uint8_t* bytes, unsigned i, float value) {
    PutBigWord(bytes + i, std::bit_cast<uint32_t>(value));
  };
  set(tick, 4, .25f);
  PutBigWord(tick + 8, 3);
  for (unsigned trial = 0; trial < 4096; ++trial) {
    float f[48]{};
    for (unsigned i = 4; i < 48; ++i) {
      f[i] = (int(rng()%1024) - 512) / 64.f;
      set(p, 4*i, f[i]);
    }
    PutBigWord(p+4, 10);
    PutBigWord(p+160, 1);
    PutBigWord(p+164, 4);
    PutBigWord(p+168, 40);
    PutBigWord(p+172, trial & 1 ? 65536 : 0);
    ParticleStep step;
    assert(step.prepare(p, tick));
    step.apply(p);
    assert(BigWord(p+160) == 4 && step.opacity == (trial & 1 ? .0625f : .25f));
    for (unsigned lane = 0; lane < 4; ++lane) {
      const float v = f[8+lane];
      const float a = f[12+lane] - (lane == 1 ? f[27] : 0.f) - v*f[31];
      f[8+lane] = v + a*.25f;
      f[4+lane] += (v + f[8+lane])*.125f;
      if (lane < 2) {
        const auto old = f[20+lane];
        f[20+lane] += f[45]*.25f;
        f[16+lane] = std::max(0.f, f[16+lane] + (old + f[20+lane])*.125f);
        f[24+lane] += f[22+lane]*.25f;
      }
      f[28+lane] += f[32+lane]*.25f;
    }
    for (unsigned i = 4; i < 36; ++i)
      assert(BigWord(p+4*i) == std::bit_cast<uint32_t>(f[i]));
  }
  ParticleStep step;
  PutBigWord(p+172, 2);
  assert(!step.prepare(p, tick));
  PutBigWord(p+160, uint32_t(-3));
  assert(step.prepare(p, tick) && step.next == 0 && step.opacity == 0);
  uint8_t before[192];
  std::memcpy(before, p, sizeof(before));
  step.apply(p);
  assert(!std::memcmp(before+16, p+16, 144));
  ParticleStep::Rest rest{};
  std::memset(p, 0, sizeof(p));
  set(p,16,1.f);
  set(p,64,5.f);
  set(p,128,.25f);
  PutBigWord(p+160,1);
  PutBigWord(p+164,128);
  PutBigWord(p+168,100);
  auto checkFixed = [&](bool hit) {
    assert(step.prepare(p,tick));
    std::memcpy(before,p,sizeof(before));
    step.apply(before);
    assert(step.update(p,rest) == hit);
    assert(!std::memcmp(p,before,sizeof(before)));
  };
  assert(ParticleStep::stationary(p));
  for (unsigned i=0; i<64; ++i) {
    PutBigWord(p+4,64-i);
    checkFixed(i != 0);
  }
  for (unsigned i = 0; i < 96; ++i) {
    auto copy = rest;
    std::memcpy(before,p,sizeof(p));
    before[16+i] ^= 1;
    assert(!step.update(before, copy));
  }
  set(p,16,2.f); checkFixed(false); checkFixed(true);
  set(tick,4,.5f); checkFixed(false); checkFixed(true);
  set(p,124,.3f); checkFixed(false); checkFixed(true);
  set(p,180,1.f); checkFixed(false); assert(!ParticleStep::stationary(p));
  set(p,180,0.f); set(p,80,0.f); set(p,84,0.f);
  set(p,48,2.f); checkFixed(false); assert(!ParticleStep::stationary(p));
  set(p,32,0.f); set(p,48,0.f); set(p,16,-0.f); checkFixed(false);
  EffectMatrices matrices;
  EffectMatrices::Key k{1,{}};
  auto result = matrices.lookup(k);
  assert(!result.hit);
  result.entry->key = k;
  assert(matrices.lookup(k).hit);
  for (auto& lane : k.values) {
    lane = 1;
    assert(!matrices.lookup(k).hit);
    lane = 0;
  }
  k.type = 2;
  assert(!matrices.lookup(k).hit);
  puts("4096 particle updates, fade/hold, matrix type and all matrix inputs passed");
}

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
  uint8_t sphere[16]{}, matrix[64]{}, view[56]{};
  static_assert(VisibilityScratch::scalarInput(0x80000000));
  static_assert(VisibilityScratch::scalarInput(0x00800000));
  static_assert(!VisibilityScratch::scalarInput(0x80000001));
  static_assert(!VisibilityScratch::scalarInput(0x007fffff));
  static_assert(!VisibilityScratch::scalarInput(0x7f800000));
  static_assert(!VisibilityScratch::scalarInput(0xffc00001));
  uint8_t camera[16]{};
  assert(VisibilityScratch::regularInputs(sphere, matrix, nullptr, camera));
  for (int byte = 3; byte < 16; byte += 4) {
    camera[byte] = 1;
    assert(!VisibilityScratch::regularInputs(sphere, matrix, nullptr, camera));
    camera[byte] = 0;
  }
  for (unsigned i = 0; i < 34; ++i) {
    auto* p = i < 4 ? sphere + i*4 : i < 20 ? matrix + (i-4)*4 : view + (i-20)*4;
    // Every leading halfword, including both signs and the exponent
    // boundary bit. Low-only mantissas must never look like signed zero.
    for (unsigned top = 0; top < 65536; ++top) {
      p[0] = top >> 8;
      p[1] = uint8_t(top);
      const unsigned high = top & 0x7fffu;
      for (unsigned low : {0u, 1u, 0x100u}) {
        p[2] = low >> 8;
        p[3] = uint8_t(low);
        const bool valid = (!high && !low) || (high >= 0x2780 && high < 0x4700);
        assert(VisibilityScratch::regularInputs(sphere, matrix, view) == valid);
        assert(VisibilityScratch::regularInputs(sphere, matrix, nullptr) == (valid || i >= 20));
      }
    }
    for (unsigned b = 0; b < 256; ++b) {
      p[0] = b;
      p[1] = p[2] = p[3] = 255;
      const bool valid = (b & 127) >= 0x27 && (b & 127) < 0x47;
      assert(VisibilityScratch::regularInputs(sphere, matrix, view) == valid);
      assert(VisibilityScratch::regularInputs(sphere, matrix, nullptr) == (valid || i >= 20));
    }
    for (uint32_t word : {0u, 1u, 0x7fffffu, 0x800000u, 0x277fffffu, 0x27800000u,
                          0x46ffffffu, 0x47000000u, 0x7f800000u, 0x7fc00000u}) {
      for (uint32_t sign : {0u, 0x80000000u}) {
        for (int byte = 0; byte < 4; ++byte) p[byte] = uint8_t((word | sign) >> (24 - 8*byte));
        const bool valid = !word || (word >= 0x27800000u && word < 0x47000000u);
        assert(VisibilityScratch::regularInputs(sphere, matrix, view) == valid);
        assert(VisibilityScratch::regularInputs(sphere, matrix, nullptr) == (valid || i >= 20));
      }
    }
    p[0] = p[1] = p[2] = p[3] = 0;
  }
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
  constexpr auto fits = [](int64_t drift, unsigned queued = 1, int64_t remaining = 21000000,
                           int64_t front = 12000000, int64_t backend = 8000000,
                           int64_t step = 16666667, int64_t period = 33333333) {
    return OpeningSlotFits(period, step, drift, queued, front, backend, remaining);
  };
  static_assert(!fits(250000) && fits(250001) && fits(750000) && !fits(750001));
  static_assert(!fits(300000, 2) && !fits(300000, 0, 20999999));
  static_assert(!fits(300000, 0, 32000000, 13500001));
  static_assert(!fits(300000, 1, 32000000, 12000000, 14000001));
  static_assert(!fits(300000, 1, 32000000, 12000000, 0));
  static_assert(!fits(300000, 1, 32000000, 12000000, 8000000, 16700000));
  static_assert(!fits(300000, 0, 32000000, 1000000, 1000000, 16666667, 16666666));
  static_assert(fits(300000, 0, 21000000, 12000000, 8000000, 16666666, 33333334));
  constexpr auto pair = [](int64_t drift, int64_t elapsed = 10'000'000,
                           int64_t left = 23'000'000, uint32_t queued = 1,
                           int64_t front = 9'500'000, int64_t back = 10'000'000,
                           int64_t step = 16'666'667, int64_t period = 33'333'333) {
    return SecondSlotFits(period, step, drift, queued, front, back, elapsed, left);
  };
  static_assert(!pair(250'000) && pair(250'001) && pair(8'333'333) && !pair(8'333'334));
  static_assert(!pair(5'000'000, 0) && !pair(5'000'000, 12'500'001));
  static_assert(!pair(5'000'000, 8'000'000, 20'833'332));
  static_assert(!pair(5'000'000, 9'000'000, 25'000'000, 2));
  static_assert(!pair(5'000'000, 9'000'000, 25'000'000, 0, 0));
  static_assert(!pair(5'000'000, 9'000'000, 25'000'000, 0, 10'000'000, 0));
  static_assert(!pair(5'000'000, 9'000'000, 25'000'000, 0, 10'000'000, 13'000'000));
  static_assert(!pair(5'000'000, 9'000'000, 25'000'000, 0, 13'000'000, 10'000'000));
  // Capacity must cover the serial cost as well as a delayed start of pass 1.
  static_assert(!pair(2'000'000, 10'000'000, 23'666'665, 0, 11'000'000, 11'000'000));
  static_assert(pair(2'000'000, 10'000'000, 23'666'666, 0, 11'000'000, 11'000'000));
  static_assert(!pair(2'000'000, 2'000'000, 24'000'000));
  static_assert(!pair(2'000'000, 9'000'000, 25'000'000, 1, 8'000'000, 8'000'000, 8'333'333));
  static_assert(!pair(2'000'000, 9'000'000, 25'000'000, 1, 8'000'000, 8'000'000, 16'666'667, 16'666'667));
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
    for (int64_t step : {16'666'666, 16'666'667}) {
      auto delayed = in;
      delayed.nextSlotNs = end + 5'000'000;
      assert(ContinuePassReason(delayed) == ContinueReason::kHorizon);
      const auto drift = delayed.nextSlotNs - end;
      assert(pair(drift, 10'000'000, 23'000'000, 1, 9'500'000, 10'000'000, step, end-start));
      delayed.horizonEpsNs = drift;
      assert(ContinuePassReason(delayed) == ContinueReason::kContinue);
      delayed.nextSlotNs += step;
      assert(ContinuePassReason(delayed) == ContinueReason::kHorizon);
      delayed.queuedTotal = delayed.maxQueued;
      assert(ContinuePassReason(delayed) == ContinueReason::kQueueFull);
    }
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
  CheckWordCopies();
  CheckStreams();
  CheckPalette();
#ifdef __aarch64__
  CheckParticleStep();
  CheckAudio();
#endif
  puts("TU3 vertex, palette, cache, range and audio tests passed");
}
