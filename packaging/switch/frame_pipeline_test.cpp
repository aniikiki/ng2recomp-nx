#include "frame_pipeline.h"
#include "register_blocks.h"
#include "draw_batch.h"
#include "frame_bindings.h"
#include "instance_vertex.h"
#include "lighting_vertex.h"
#include "material_pixel.h"
#define NG2_NX_TEST_BOUNDS
#include "instance_bounds.h"
#include "instance_strips.h"
#include "index_cache.h"
#include "readback_batch.h"
#include <algorithm>
#include <bit>
#include <cassert>
#include <cstdio>
#include <limits>
#include <random>
#include <vector>

using namespace ng2::nx;

static void CheckShadowFade() {
  constexpr uint32_t full = 0x3F800000;
  assert(HoldShadowFade(19, 20, 1, full));
  for (auto strength : {0u, full - 1, full + 1, 0x7FC00000u})
    assert(!HoldShadowFade(19, 20, 1, strength));
  for (uint32_t i = 0; i <= 35; ++i) {
    assert(!HoldShadowFade(i, i, 1, full));      // paused
    assert(!HoldShadowFade(i, 0, 1, full));      // short tick
    assert(!HoldShadowFade(i, i + 1, 0, full));  // re-enabling
    assert(HoldShadowFade(i, i + 1, 1, full) == (i == 19));
  }
}

static void CheckDrawBatches() {
  std::mt19937 random(0x90c43);
  DrawBatch local, queued, worker, inl;
  {
    ng2::nx::DrawMailbox mailbox;
    unsigned sent = 0, received = 0;
    auto consume = [&] {
      mailbox.take(worker);
      assert(worker.size() % sizeof(unsigned) == 0);
      for (size_t at = 0; at < worker.size(); at += sizeof(unsigned)) {
        unsigned word;
        std::memcpy(&word, worker.data() + at, sizeof(word));
        assert(word == received);
        ++received;
      }
    };
    for (unsigned round = 0; round < 128; ++round) {
      for (unsigned i = 0; i <= round % 13; ++i) {
        local.append(&sent, sizeof(sent));
        ++sent;
        mailbox.push(local);
        assert(local.empty());
        if ((i % 3) == 2) consume();
      }
      while (!mailbox.empty()) consume();
      assert(received == sent);
    }
    consume();
    assert(worker.empty());
  }
  std::vector<uint8_t> reference, pending, replay, deferred;
  auto check = [](DrawBatch& b, const std::vector<uint8_t>& ref) {
    assert(b.size() == ref.size() && b.empty() == ref.empty());
    if (!ref.empty()) assert(!std::memcmp(b.data(), ref.data(), ref.size()));
  };
  std::vector<uint8_t> payload(128 * 1024 + 31);
  for (auto& v : payload) v = uint8_t(random());
  auto emit = [&](size_t n) {
    const auto* ptr = payload.data() + (random() & 15);
    if (n == 68) {
      auto* record = local.allocate(n);
      std::memcpy(record, ptr, 4);
      std::memcpy(record + 4, ptr + 4, n - 4);
    } else local.append(ptr, n);
    reference.insert(reference.end(), ptr, ptr + n);
  };
  local.append(nullptr, 0);
  for (unsigned i = 0; i < 4096; ++i) {
    size_t start = local.size();
    emit(12);
    for (unsigned j = random() % 24; j; --j) emit(68);
    if (!(i % 5)) {
      inl.clear();
      deferred.clear();
      local.swap(inl);
      reference.swap(deferred);
      emit(24);
      local.swap(inl);
      reference.swap(deferred);
      check(inl, deferred);
      local.append(inl.data(), inl.size());
      reference.insert(reference.end(), deferred.begin(), deferred.end());
    }
    emit(i % 509 ? random() % 257 : 128 * 1024);
    uint32_t size = uint32_t(local.size() - start);
    std::memcpy(local.data() + start + 4, &size, 4);
    std::memcpy(reference.data() + start + 4, &size, 4);
    if (i % 17 && i != 4095) continue;
    check(local, reference);
    if (queued.empty()) {
      queued.swap(local);
      pending.swap(reference);
    } else {
      queued.append(local.data(), local.size());
      pending.insert(pending.end(), reference.begin(), reference.end());
      local.clear();
      reference.clear();
    }
    if (random() & 1) {
      worker.clear();
      replay.clear();
      worker.swap(queued);
      replay.swap(pending);
    }
    check(queued, pending);
    check(worker, replay);
    check(local, reference);
  }
}

static void CheckPointRange() {
  using L = DirectionalLight;
  uint32_t rows[108 * 4]{};
  assert(!L::points(nullptr, 1).bounded && !L::points(rows, 16).bounded);
  for (unsigned mask = 0; mask < 16; ++mask) {
    for (unsigned i = 0; i < 4; ++i) {
      for (unsigned k = 0; k < 12; ++k) {
        const unsigned row = 96 + i + (k / 4) * 4;
        rows[row * 4 + k % 4] = !(mask & (1u << i)) ? 0x7fc00000u : k == 9 ? 0 : 0x3f800000u;
      }
    }
    auto initial = L::points(rows, mask);
    assert(initial.bounded && initial.quadratic);
    for (unsigned i = 0; i < 4; ++i) {
      for (unsigned k = 0; k < 12; ++k) {
        auto& slot = rows[(96 + i + (k / 4) * 4) * 4 + k % 4];
        const auto saved = slot;
        const bool checked = (mask & (1u << i)) && k != 0 && k != 7 && k != 11;
        const bool signedPosition = k == 1 || k == 2;
        const bool optional = (k >= 4 && k <= 6) || k == 9;
        for (uint32_t v : {0u, 0x80000000u, 1u, 0x007fffffu, 0x807fffffu, 0x00800000u, 0x377fffffu,
                           0x37800000u, 0x37800001u, 0x477fffffu, 0x47800000u, 0x47800001u, 0xbf800000u,
                           0xb77fffffu, 0xb7800000u, 0xc7800000u, 0xc7800001u,
                           0x7f7fffffu, 0x7f800000u, 0xff800000u, 0x7fc00000u, 0x7fa12345u}) {
          slot = v;
          auto result = L::points(rows, mask);
          const auto magnitude = signedPosition ? (v & 0x7fffffffu) : v;
          const bool normal = magnitude >= 0x37800000u && magnitude <= 0x47800000u;
          assert(result.bounded == (!checked || normal || (optional && v == 0)));
          assert(result.quadratic == L::attenuation(rows, mask));
        }
        slot = saved;
      }
    }
  }
}

static void CheckDirectionalLight() {
  using L = DirectionalLight;
  assert(!L::eligible(nullptr, true, true, true));
  assert(L::positiveRGB(InstanceVertex::hash));
  assert(!L::positiveRGB(0x776907c0bbff3a2cULL));
  // Disabled slots can contain any guest data. Exercise non-prefix
  // masks, both signs of zero, the two normal boundaries, NaNs and Inf.
  uint32_t rows[108 * 4]{};
  assert(!L::attenuation(nullptr, 1) && !L::attenuation(rows, 16));
  for (unsigned mask = 0; mask < 16; ++mask) {
    for (unsigned i = 0; i < 4; ++i) {
      auto* row = rows + (104+i) * 4;
      row[0] = mask & (1u << i) ? 0xbf800000 : 0x7f800000;
      row[1] = mask & (1u << i) ? 0x807fffff : 0x3f800000;
      row[2] = row[3] = 0x7fc00000;
    }
    assert(L::attenuation(rows, mask));
    for (unsigned i = 0; i < 4; ++i) {
      for (unsigned channel = 0; channel < 4; ++channel) {
        auto& v = rows[(104+i) * 4 + channel];
        const auto saved = v;
        for (unsigned e = 0; e < 256; ++e) {
          for (uint32_t bits : {0u, 0x80000000u, 0x7fffffu, 0x807fffffu}) {
            v = bits | (e << 23);
            bool active = mask & (1u << i);
            bool valid = !active || channel >= 2 || (channel == 0 ? e && e != 255 : e == 0);
            assert(L::attenuation(rows, mask) == valid);
          }
        }
        v = saved;
      }
    }
  }
  uint32_t regs[79 * 4];
  std::fill_n(regs, std::size(regs), 0x3f800000u);
  for (int i = 71; i < 75; ++i) regs[i * 4 + 3] = 0;
  std::mt19937 rng(911);
  for (bool spec : {false, true}) {
    for (bool instance : {false, true}) {
      assert(L::eligible(regs, spec, instance, false));
      assert(L::eligible(regs, spec, instance, true));
      for (unsigned j = 0; j < std::size(regs); ++j) {
        auto saved = regs[j];
        for (uint32_t exponent = 0; exponent < 256; ++exponent) {
          for (uint32_t mantissa : {0u, 1u, 0x7fffffu, uint32_t(rng() & 0x7fffff)}) {
            regs[j] = (exponent << 23) | mantissa | (rng() & 0x80000000u);
            bool ok = true;
            if (instance && j == 32 * 4 + 3) ok = exponent != 255;
            if ((spec && j / 4 == 67) || (j / 4 >= 71 && j % 4 < 3)) ok = exponent && exponent < 255;
            if (spec && j == 67 * 4 + 3) ok = exponent >= 8 && exponent < 255 && !(regs[j] >> 31);
            if (j / 4 >= 71 && j / 4 < 75 && j % 4 == 3) ok = exponent == 0;
            assert(L::scalar(regs, spec, instance, false) == ok);
            assert(L::eligible(regs, spec, instance, false) == ok);
            if (j / 4 >= 75 && j % 4 < 3 && (regs[j] >> 31)) ok = false;
            assert(L::scalar(regs, spec, instance, true) == ok);
            assert(L::eligible(regs, spec, instance, true) == ok);
          }
        }
        regs[j] = saved;
      }
    }
  }
}

static void CheckShadowMatrix() {
  const auto profile = ProjectionLight::profile(InstanceVertex::hash);
  uint32_t regs[79 * 4];
  std::fill_n(regs, std::size(regs), 0x3f800000u);
  regs[17] = regs[25] = 0;
  auto* rows = regs + 8 * 4;
  rows[3] = rows[7] = rows[11] = rows[4] = 0;
  for (unsigned j = 0; j < 16; ++j) {
    const auto saved = rows[j];
    for (bool instance : {false, true}) {
      const bool unused = j == 4 || (!instance && (j % 4 == 3 || j >= 12));
      const bool tiny = j % 4 == 3 && j < 12;
      for (unsigned e = 0; e < 256; ++e) {
        for (uint32_t bits : {0u, 1u, 0x7fffffu, 0x80000000u, 0x807fffffu}) {
          rows[j] = bits | (e << 23);
          const bool expected = unused || (tiny ? e == 0 : e != 0 && e != 255);
          assert(profile.scalar(regs, true, instance) == expected);
          assert(profile.eligible(regs, true, instance) == expected);
          assert(profile.eligible(regs, false, instance));
        }
      }
    }
    rows[j] = saved;
  }
}

static void CheckProjectionLight() {
  using P = ProjectionLight;
  assert(!P::profile(0).eligible(nullptr));
  std::mt19937 rng(20261225);
  for (const auto& config : {P::profile(0x928fe7bf0651686bULL), P::profile(0x7d7b9634653fdb27ULL),
                             P::profile(0x50fbc464c050f4dcULL), P::profile(0xcf9def7451f09e23ULL),
                             P::profile(0x776907c0bbff3a2cULL), P::profile(0x18161e8508c7fb4dULL),
                             P::profile(0xd7a4920fb48702d3ULL)}) {
    uint32_t regs[151 * 4];
    std::fill_n(regs, std::size(regs), 0x3f800000u);
    for (unsigned i = 0; i < 12; ++i) regs[16 + i] = (i % 5 == 0) ? 0x3f800000 : 0;
    assert(!P::profile(0).eligible(regs) && !config.eligible(nullptr));
    assert(config.eligible(regs) && config.scalar(regs));
    for (unsigned lane = 0; lane < 4; ++lane) {
      auto& direction = regs[150 * 4 + lane];
      for (auto value : {0u, 1u, 0x007fffffu, 0x00800000u, 0x277fffffu, 0x27800000u,
                         0x27800001u, 0x44800000u, 0x44800001u, 0x7f800000u, 0x7fffffffu}) {
        for (uint32_t sign : {0u, 0x80000000u}) {
          direction = value | sign;
          const bool accept = config.first != 21 || lane == 3 || value == 0 ||
                              (0x27800000u <= value && value <= 0x44800000u);
          assert(config.scalar(regs, true) == accept && config.eligible(regs, true) == accept);
          assert(config.scalar(regs) && config.eligible(regs));
        }
      }
      direction = 0x3f800000u;
    }
    // A roll changes Y. A yaw around Y preserves both upright paths.
    regs[16] = regs[21] = 0;
    regs[17] = 0x3f800000u;
    regs[20] = 0xbf800000u;
    const bool rotated = config.hemi == P::Hemisphere::Dynamic;
    assert(config.scalar(regs) == rotated && config.eligible(regs) == rotated);
    regs[16] = regs[21] = 0x3f800000u;
    regs[17] = regs[20] = 0;
    regs[16] = regs[26] = 0xb33bbd2eu;
    regs[18] = 0x3f800000u;
    regs[24] = 0xbf800000u;
    const bool yaw = config.hemi != P::Hemisphere::Identity;
    assert(config.scalar(regs) == yaw && config.eligible(regs) == yaw);
    regs[16] = regs[26] = 0x3f800000u;
    regs[18] = regs[24] = 0;
    for (unsigned j = 0; j < std::size(regs); ++j) {
      const uint32_t saved = regs[j];
      const unsigned p = j - 4 * config.first, h = j - 16;
      for (uint32_t exponent = 0; exponent < 256; ++exponent) {
        for (uint32_t bits : {0u, 1u, 0x7fffffu, 0x80000000u, uint32_t(rng() & 0x807fffffu)}) {
          regs[j] = (exponent << 23) | bits;
          bool ok = true;
          if ((p < 12 && p != 4) || (config.ambient && j / 4 == 69 && j % 4 != 3))
            ok = exponent && exponent != 255;
          if (h < 12 && (config.hemi == P::Hemisphere::Identity ||
                        (config.hemi == P::Hemisphere::AxisY && h % 4 == 1)))
            ok = (h == 0 || h == 5 || h == 10) ? regs[j] == 0x3f800000 : exponent == 0;
          if (h < 12 && config.hemi == P::Hemisphere::Upright &&
              h != 0 && h != 2 && h != 8 && h != 10)
            ok = h == 5 ? regs[j] == 0x3f800000 : exponent == 0;
          assert(config.scalar(regs) == ok && config.eligible(regs) == ok);
        }
      }
      regs[j] = saved;
    }
  }
}

static void CheckDepthProjection() {
  using D = DepthProjection;
  static_assert(D::first == 29 && D::meshFirst == 21);
  assert(!D::eligible(nullptr, true) && !D::scalar(nullptr, true));
  assert(!D::eligible(nullptr) && !D::scalar(nullptr));
  uint32_t rows[]{0x3f800000u, 0x80800000u, 0xff7fffffu, 0x80000000u,
                  0x007fffffu, 0x00800000u, 0x7f7fffffu, 0x807fffffu,
                  0x3f800000u, 0x40000000u, 0xc0000000u, 0u,
                  0xbf800000u, 0xff7fffffu, 0x00800000u, 0x3f800000u};
  assert(D::eligible(rows) && D::scalar(rows));
  assert(!D::eligible(rows, true));
  for (bool mesh : {false, true}) {
    if (mesh) rows[4] = 0xbf800000u;
    assert(D::eligible(rows, mesh) && D::scalar(rows, mesh));
    assert(!D::eligible(rows, !mesh));
    for (unsigned j = 0; j < 16; ++j) {
      const auto saved = rows[j];
      for (uint32_t e = 0; e < 256; ++e) {
        for (uint32_t bits : {0u, 1u, 0x7fffffu, 0x80000000u, 0x807fffffu}) {
          rows[j] = (e << 23) | bits;
          bool expected = j == 3 || (!mesh && j == 4) || j == 7 || j == 11 ? e == 0 : e && e != 255;
          assert(D::scalar(rows, mesh) == expected && D::eligible(rows, mesh) == expected);
        }
      }
      rows[j] = saved;
    }
  }
}

static void CheckGeometry() {
  const LightingVertex lighting{17, 23, 0, false, {}, 25};
  const GeometryVertex geometry{17, 23, 25, 24, {}};
  for (unsigned v : {0u, 17u, 23u})
    for (unsigned p : {0u, 17u, 23u, 25u, 26u}) {
      const bool pair = v == 17 && (p == 23 || p == 25);
      assert(lighting.accepts(v, p) == pair && geometry.accepts(v, p) == pair);
    }
  using G = GeometryVertex;
  for (unsigned mask = 0; mask < 16; ++mask) {
    for (uint32_t extra : {0u, ~0x1e00u, 1u, 0x1e2u}) {
      const uint32_t flags = extra | (mask << 9);
      assert(G::pointIndex(flags, 0) == (mask < 2 ? mask : G::pointCount));
      assert(G::pointIndex(flags, 1) == G::pointCount);
    }
  }
  static_assert(G::pointOffset(true, 0) == 12 && G::pointOffset(false, 0) == 14);
  static_assert(G::pointOffset(true, 1) == 16 && G::pointOffset(false, 1) == 18);
  static_assert(G::pointOffset(true, G::darkPoint) == 20 && G::pointOffset(false, G::darkPoint) == 22);
  assert(G::pointColor(1, nullptr) == 1);
  uint32_t color[101 * 4]{};
  color[403] = 0x7f800000u;
  for (unsigned i = 400; i < 403; ++i) {
    for (uint32_t x : {0u, 0x80000000u, 1u, 0x807fffffu, 0x00800000u, 0x80800000u,
                       0x3f800000u, 0x7f800000u, 0xffc01010u}) {
      color[i] = x;
      const bool empty = (x & 0x7fffffffu) < 0x00800000u;
      assert(G::pointColor(1, color) == (empty ? G::darkPoint : 1));
      assert(G::pointColor(0, color) == 0);
      assert(G::pointColor(G::pointCount, color) == G::pointCount);
    }
    color[i] = 0x80000001u;
  }
  const G tint{1, 2, 0, 20, {}, false, 2, 0x800002};
  const G lit{1, 2, 0, 24, {}, false, 2, 0xf8001e2};
  for (unsigned lights = 0; lights < 32; ++lights) {
    for (unsigned flags = 0; flags < 8192; ++flags) {
      const unsigned bits = (lights << 23) | flags;
      const bool fog = (flags & 2) && !(lights & 1);
      assert(!geometry.color(bits));
      assert(tint.color(bits) == fog);
      assert(lit.color(bits) == (fog && !lights && !(flags & 0x1e0)));
    }
  }
  for (uint8_t mask = 0; mask < 16; ++mask) {
    const G layout{17, 23, 25, 24, {}, false, mask};
    assert(layout.paired(23, false) == bool(mask & 1));
    assert(layout.paired(23, true) == bool(mask & 2));
    assert(layout.paired(25, false) == bool(mask & 4));
    assert(layout.paired(25, true) == bool(mask & 8));
    assert(!layout.paired(0, false) && !layout.paired(26, true));
  }
  uint32_t raw[]{0x1003, G::paletteBytes | 2};
  assert(G::palette(raw));
  raw[1] -= 4;
  assert(G::valid(raw) && !G::palette(raw));
  raw[1] += 3;
  assert(!G::valid(raw));
  raw[0] = 0x1fffffffu;
  raw[1] = 10;
  assert(!G::valid(raw));
  for (uint32_t hi = 0; hi < 64; ++hi) {
    for (uint32_t low = 0; low < 72; ++low) {
      for (uint32_t offset = 0; offset < 64; ++offset) {
        const uint32_t word[] = {0x1fffffc0u + offset, (hi << 26) | low};
        bool expected = low == 34 && offset % 4 == 3 && offset / 4 <= 8;
        assert(G::particleQuad(word, true, 0) == expected);
        assert(!G::particleQuad(word, true, 1));
        assert(!G::particleQuad(word, false, 0));
      }
    }
  }
  std::mt19937 rng(111);
  std::array<uint8_t, G::paletteBytes + 2> src{};
  std::array<uint8_t, G::paletteUploadBytes + 2> packed{};
  for (auto& v : src) v = uint8_t(rng());
  G::pack(packed.data() + 1, src.data() + 1);
  for (uint32_t i = 0; i < G::paletteBytes; ++i) assert(packed[i+1] == src[1+(i^3u)]);
  assert(!packed.front() && !packed.back());
  static_assert(G::paletteBytes == 12288 && !(G::paletteUploadBytes & 255));
  auto store = [&](unsigned word, uint32_t value) {
    value = __builtin_bswap32(value);
    std::memcpy(src.data() + 1 + word * 4, &value, 4);
  };
  auto check = [&](uint32_t expected, uint32_t second = 256) {
    packed.fill(0xa5);
    G::pack(packed.data() + 1, src.data() + 1);
    for (uint32_t i = 0; i < G::paletteBytes; ++i) assert(packed[i+1] == src[1+(i^3u)]);
    const uint32_t meta[] = {expected, second, 0, 0};
    assert(!std::memcmp(&packed[G::paletteBytes + 1], meta, sizeof(meta)));
    assert(packed.front() == 0xa5 && packed[G::paletteBytes + 17] == 0xa5 && packed.back() == 0xa5);
  };
  for (unsigned i = 0; i < G::paletteBytes / 4; ++i)
    store(i, (i & 1 ? 0x27800000u : 0x44800000u) | ((i & 2) << 30));
  check(256);
  constexpr uint32_t invalid[]{0, 0x80000000u, 1, 0x807fffffu, 0x7f800000u, 0xff800000u,
                               0x7fa12345u, 0xffc00000u, 0x277fffffu, 0x44800001u, 0xc4800001u};
  for (unsigned i = 0; i < 256; ++i) {
    const auto word = 12 * i + i % 12;
    store(word, invalid[i % std::size(invalid)]);
    check(i);
    const auto same = 12 * i + (i + 1) % 12;
    store(same, 0x7f800000u);
    check(i);
    if (i < 255) {
      for (const auto j : {i + 1, 255u}) {
        store(12 * j + 11, 0);
        check(i, j);
        store(12 * j + 11, 0x3f800000);
      }
    }
    store(same, 0x3f800000);
    store(word, 0xbf000000);
  }
  check(256);
  assert(G::fits(20, 180, 0, 8) && !G::fits(20, 179, 0, 8));
  assert(!G::fits(16, 500, 0, 8) && !G::fits(24, 16u << 20, 0, IndexCache::unavailable));
  uint8_t converted[132]{};
  assert(IndexCache::convertStrip(nullptr, nullptr, 0) == IndexCache::unavailable);
  for (uint32_t stride : {20u, 24u, 28u, 32u, 36u, 44u, 48u}) {
    for (uint32_t n = 1; n <= 65; ++n) {
      for (uint32_t k = 0; k < n; ++k) {
        auto* indices = src.data() + 1;
        std::memset(indices, 0xff, n * 2);
        indices[2*k] = 1;
        indices[2*k+1] = 2;
        const auto maxIndex = IndexCache::convertStrip(converted + 1, indices, n);
        assert(maxIndex == 258 && !converted[0] && !converted[131]);
        for (unsigned j = 0; j < n*2; ++j) assert(converted[1+j] == indices[j^1u]);
        assert(G::fits(stride, 263*stride, 4, maxIndex));
        assert(!G::fits(stride, 263*stride-1, 4, maxIndex));
        assert(!G::fits(stride, 263*stride, ~0u, maxIndex));
      }
    }
  }
}

static void CheckRegisters() {
  std::mt19937 rand(46);
  std::array<uint8_t, 272> a{}, b{};
  for (auto& byte : a) byte = uint8_t(rand());
  for (uint32_t off = 0; off < 16; ++off) {
    b = a;
    auto compare = [&] { return changedRegisters(a.data()+off, b.data()+off); };
    assert(!compare());
    for (unsigned i = 0; i < 256; ++i) {
      b[off+i] ^= 1u << (i & 7u);
      assert(compare() == 1u << (i / 64));
      b[off+i] = a[off+i];
    }
    for (unsigned mask = 0; mask < 16; ++mask) {
      b = a;
      for (int i = 0; i < 4; ++i)
        if (mask & (1 << i)) b[off+64*i+(rand()%64)] ^= 0x80;
      assert(compare() == mask);
    }
  }
  std::atomic<uint64_t> bits{0};
  assert(!consumeDirty(bits));
  bits.fetch_or(1ull << 63);
  bits.fetch_or(3);
  assert(consumeDirty(bits) == ((1ull << 63)|3) && !consumeDirty(bits));
  std::atomic<bool> reset{true};
  assert(consumeDirty(reset) && !consumeDirty(reset));
}

static void CheckGamma() {
  uint16_t table[3][256]{};
  uint16_t pairs[3*256*2]{};
  for (unsigned pass = 0; pass < 256; ++pass) {
    for (unsigned c = 0; c < 3; ++c)
      for (unsigned i = 0; i < 256; ++i)
        table[c][i] = uint16_t((pass*256+i) ^ (c*0x5a7b));
    packGammaPairs(table, pairs);
    for (unsigned c = 0; c < 3; ++c)
      for (unsigned i = 0; i < 256; ++i)
        for (unsigned offset = 0; offset < 2; ++offset) {
          const auto value = table[c][std::min(255u, i + offset)];
          assert(pairs[(c*256+i)*2+offset] == (value | (value >> 10)));
        }
  }
}

static void CheckStages() {
  GpuStages stages{};
  assert(!stages.mark(GpuPhase::Tone) && !stages.readback());
  assert(stages.mark(GpuPhase::Readback) == 2 && stages.used == 3);
  stages = {};
  stages.sample = true;
  for (unsigned i = 0; i < unsigned(GpuPhase::Count); ++i) {
    auto p = GpuPhase(unsigned(GpuPhase::Count) - 1 - i);
    assert(stages.mark(p) == 2 + i && !stages.mark(p));
  }
  for (unsigned i = 0; i < GpuStages::classes; ++i) {
    const auto first = stages.used;
    assert(!stages.probe(SceneKind(i), 0) && stages.probe(SceneKind(i), 7) == first);
    assert(!stages.probe(SceneKind(i), 9));
    const auto& d = stages.draws[i];
    assert(d.begin == first && d.pixel == 7 && d.count == 2 && stages.used == first + 2);
  }
  assert(stages.used == GpuStages::capacity && stages.readback() == 3);
  uint32_t prior[3]{100, 11, 0};
  for (uint32_t frame = 0; frame < 4096; ++frame) {
    stages = {};
    stages.rotate(frame, prior);
    assert(!stages.probe(SceneKind::Count, 17));
    for (unsigned i = 0; i < 3; ++i) {
      const auto& d = stages.draws[i];
      assert(d.pick < std::max(prior[i], 1u));
      for (unsigned j = 0; j < prior[i]; ++j)
        assert(bool(stages.probe(SceneKind(i), 8)) == (stages.sample && j == d.pick));
    }
    assert(stages.used == (frame % 4 ? 2 : 6));
  }
  for (bool quad : {false, true}) {
    const uint8_t signs[2][8]{{1,0,0,0,1,1}, {1,0,1,1,0,1,0,0}};
    uint8_t data[65]{};
    const unsigned bytes = quad ? 64 : 48;
    for (unsigned i = 0; i < bytes / 8; ++i) {
      auto* p = data + 1 + i / 2 * 16 + (i & 1) * 4;
      p[0] = signs[quad][i] ? 0xbf : 0x3f;
      p[1] = 0x80;
    }
    assert(fullPicture(data+1, bytes, quad));
    assert(!fullPicture(data+1, bytes-1, quad) && !fullPicture(nullptr, bytes, quad));
    for (unsigned i = 0; i < bytes; ++i) {
      data[i+1] ^= 1;
      assert(fullPicture(data+1, bytes, quad) == (i % 16 >= 8));
      data[i+1] ^= 1;
    }
  }
  ResolveRegion full{1280,720,1280,720,0,0,1280,720,0,0};
  assert(full.exchange(0) && full.exchange(0x100));
  --full.bottom;
  assert(!full.exchange(0x100));
  for (uint32_t side : {1u, 2u, 4u, 8u, 16u, 32u, 64u, 128u}) {
    ResolveRegion region{side,side,side,side,0,0,int32_t(side),int32_t(side),0,0};
    bool eligible = side == 1 || side == 4 || side == 16 || side == 64;
    assert(!region.exchange(0) && region.exchange(0, true) == (eligible || side == 128));
    --region.right;
    assert(!region.exchange(0, true));
    uint32_t blends[]{0x10001, 0x10001, 0x10001};
    for (auto ps : {BrightnessTarget::down, BrightnessTarget::reduce,
                    BrightnessTarget::measure, BrightnessTarget::adapt, uint64_t(0)}) {
      auto check = [&](uint32_t h, uint32_t count = 3, uint32_t mask = 0xfff) {
        return BrightnessTarget::overwrite(ps, side, h, count, mask, blends);
      };
      const bool selected = side == 1 ? (ps == 0x69dcc063de116419ULL || ps == 0x8f7edf526f96292cULL)
                            : side == 64 ? ps == BrightnessTarget::down
                            : (side == 4 || side == 16) && ps == BrightnessTarget::reduce;
      assert(BrightnessTarget::known(ps) == bool(ps));
      assert(check(side) == selected);
      assert(!check(side+1) && !check(side, 1) && !check(side, 3, 0xeff));
      assert(!check(side, 2) && !check(side, 4) && !check(side, 3, 0xfff1));
      for (auto& blend : blends) {
        blend = 0x60006;
        assert(!check(side));
        blend = 0x10001;
      }
    }
  }
  struct PassTest {
    uint64_t vs, ps;
    uint32_t w, h, stride, blend;
    bool red, quad;
  };
  constexpr uint64_t rect = 0x815df1b3ccbfaa4eULL, post = 0x5d014164b39c2c53ULL;
  constexpr uint64_t blur = 0x76cb6fe60adce638ULL;
  constexpr PassTest passes[] = {
      {rect, 0x0c1a522c8a587c92ULL, 128, 128, 20, 0x10001, true, false},
      {rect, 0x940e2516ad982497ULL, 128, 128, 20, 0x10001, true, false},
      {rect, 0xc3da37c2489a55e0ULL, 128, 128, 20, 0x10001, false, false},
      {post, 0xf2e4130ec264aa3dULL, 242, 137, 16, 0x10001, false, true},
      {post, 0xa810695033f9e534ULL, 160, 90, 16, 0x10001, false, true},
      {blur, 0x9fcccc0c66a30bc3ULL, 160, 90, 20, 0x60006, false, true},
      {blur, 0x9fcccc0c66a30bc3ULL, 160, 135, 20, 0x60006, false, true},
  };
  for (const auto& p : passes) {
    auto pass = SmallPass::identify(p.vs, p.ps);
    assert(pass.kind != SmallPass::None && pass.quad() == p.quad);
    assert(!SmallPass::identify(p.vs ^ 1, p.ps).kind && !SmallPass::identify(p.vs, p.ps ^ 1).kind);
    assert(pass.stride() == p.stride && pass.blend() == p.blend);
    assert(pass.target(p.w, p.h, p.red, !p.red));
    assert(!pass.target(p.w, p.h, !p.red, p.red));
    assert(!pass.target(p.w - 1, p.h, p.red, !p.red));
    assert(!pass.target(p.w, p.h + 1, p.red, !p.red));
    ResolveRegion area{p.w, p.h, p.w, p.h, 0, 0, int(p.w), int(p.h), 0, 0};
    assert(area.exchange(0, p.red, !p.red) && !area.exchange(0));
    ++area.top;
    assert(!area.exchange(0, p.red, !p.red));
    --area.top;
    ++area.x;
    assert(!area.exchange(0, p.red, !p.red));
    uint32_t element[]{95, 0, 5, 0x339};
    assert(pass.position(element));
    for (auto& word : element) {
      word ^= 1;
      assert(pass.position(element) == (p.stride == 16));
      word ^= 1;
    }
    const unsigned n = p.quad ? 4 : 3;
    uint8_t input[81]{};
    auto* v = input + 1;
    for (unsigned i = 0; i < n; ++i) {
      auto* xy = v + i*p.stride;
      xy[0] = (p.quad ? i < 2 : i != 1) ? 0xbf : 0x3f;
      xy[4] = (p.quad ? (i == 1 || i == 2) : i == 2) ? 0xbf : 0x3f;
      xy[1] = xy[5] = 0x80;
    }
    const auto len = n*p.stride;
    assert(fullPicture(v, len, p.quad, p.stride));
    assert(!fullPicture(v, len - 1, p.quad, p.stride));
    assert(!fullPicture(v, len, p.quad, 24));
    for (unsigned i = 0; i < len; ++i) {
      v[i] ^= 1;
      assert(fullPicture(v, len, p.quad, p.stride) == (i % p.stride >= p.stride - 8));
      v[i] ^= 1;
    }
  }
  full = {64,64,64,64,0,0,64,64,0,0};
  assert(!full.exchange(0x200) && full.exchange(0x100));
  full.x = 1;
  assert(!full.exchange(0x100));
  full.x = 0;
  ++full.outWidth;
  assert(!full.exchange(0x100));
}

static void CheckLighting() {
  for (const auto& profile : {LightingVertex{1, 2, 0xea, false, {}},
                              LightingVertex{1, 2, 0x1ea, true, {}},
                              LightingVertex{1, 2, 0x1e2, true, {}},
                              LightingVertex{1, 2, 0x1e2, false, {}}}) {
    const bool matrix = profile.slot94;
    for (uint32_t bits = 0; bits < 8192; ++bits) {
      bool same = true;
      for (const unsigned bit : {2, 4, 8, 32, 64, 128, 256})
        same &= (bits & bit) == (profile.flags & bit);
      for (unsigned m = 0; m < 4; ++m) {
        for (unsigned v = 0; v < 4; ++v) {
          unsigned expected = LightingVertex::variants;
          if (same && v == 2 && (!matrix || m == 2)) {
            if (!(bits & 2048) && !(bits & 4096)) expected = 0;
            if ((bits & 512) && (bits & 1024) && (bits & 2048)) expected = 1;
          }
          assert(profile.select(bits, m, v) == expected);
          assert(profile.select(0xffffe000u | bits, 0x40000u | m, 0xfff0u | v) == expected);
        }
      }
    }
  }
}

static void CheckMaterialPixel() {
  static_assert(MaterialPixel::unormSlot(0x45fbd24ec456f394ULL) == 0);
  static_assert(MaterialPixel::unormSlot(0xf4ed35005ad35885ULL) == 1);
  static_assert(MaterialPixel::unormSlot(0x855d739ccff31104ULL) == 1);
  static_assert(MaterialPixel::unormSlot(0xf7bec68d4b861b81ULL) == 1);
  static_assert(MaterialPixel::unormSlot(InstanceVertex::pixel) == 0);
  static_assert(MaterialPixel::unormSlot(0x981c9e8b0411260cULL) == 0);
  static_assert(MaterialPixel::unormSlot(0x6a0b41f22f54ebfdULL) == 1);
  static_assert(MaterialPixel::unormSlot(0x5e3a666b748e4ab2ULL) == 1);
  static_assert(MaterialPixel::unormSlot(0xc977b75fe38d1382ULL) == 0);
  static_assert(MaterialPixel::unormSlot(0x7f43728b7abae8fcULL) == 0);
  constexpr uint64_t detailVertex = 0xe70e22c9b3ad0486ULL, detailPixel = 0x3a55802bc9c3d94fULL;
  constexpr uint64_t colorVertex = 0xd03a50e8a124940eULL, colorPixel = 0x5d68da19b900e295ULL;
  static_assert(MaterialPixel::unormSlot(detailPixel) == 0 && MaterialPixel::unormSlot(colorPixel) == 0);
  static_assert(MaterialPixel::jointPair(detailVertex, detailPixel) && MaterialPixel::jointPair(colorVertex, colorPixel));
  static_assert(!MaterialPixel::jointPair(detailVertex, colorPixel) && !MaterialPixel::jointPair(colorVertex, detailPixel));
  constexpr uint64_t skinVS = 0x7d7b9634653fdb27ULL, skinPS = 0xc977b75fe38d1382ULL;
  constexpr uint64_t specVS = 0xc0a01b9997dac5c8ULL, specPS = 0x7f43728b7abae8fcULL;
  static_assert(MaterialPixel::intactNormal(skinVS, skinPS) == 12);
  static_assert(MaterialPixel::intactNormal(specVS, specPS) == 13);
  static_assert(MaterialPixel::intactNormal(skinVS, specPS) == MaterialPixel::unormCount);
  static_assert(MaterialPixel::intactNormal(specVS, skinPS) == MaterialPixel::unormCount);
  static_assert(MaterialPixel::intactNormal(detailVertex, detailPixel) == MaterialPixel::unormCount);
  for (auto bit = 0; bit < 64; ++bit) {
    const auto mask = uint64_t{1} << bit;
    assert(MaterialPixel::intactNormal(skinVS ^ mask, skinPS) == MaterialPixel::unormCount);
    assert(MaterialPixel::intactNormal(skinVS, skinPS ^ mask) == MaterialPixel::unormCount);
    assert(MaterialPixel::intactNormal(specVS ^ mask, specPS) == MaterialPixel::unormCount);
    assert(MaterialPixel::intactNormal(specVS, specPS ^ mask) == MaterialPixel::unormCount);
    assert(!MaterialPixel::jointPair(detailVertex ^ mask, detailPixel));
    assert(!MaterialPixel::jointPair(detailVertex, detailPixel ^ mask));
    assert(!MaterialPixel::jointPair(colorVertex ^ mask, colorPixel));
    assert(!MaterialPixel::jointPair(colorVertex, colorPixel ^ mask));
  }
  for (unsigned i = 0; i <= MaterialPixel::unormCount; ++i)
    assert(MaterialPixel::normalProgram(i) == (i == 7 || i == 8 || i == 9));
  static_assert(MaterialPixel::unormSlot(0) == 2);
  static_assert(MaterialPixel::unormEligible(0, 1, 0));
  static_assert(!MaterialPixel::unormEligible(1, 1, 0));
  static_assert(!MaterialPixel::unormEligible(0, 4, 0));
  static_assert(!MaterialPixel::unormEligible(0, 1, 1));
  // With an exact UNORM byte or a boundary value, multiplying a tiny
  // number cannot give a normal value. Verify both signs by exponent.
  for (unsigned bits : {0u, 1u, 0x007fffffu, 0x80000000u, 0x80000001u, 0x807fffffu}) {
    float value = std::bit_cast<float>(bits);
    for (unsigned i = 0; i <= 255; ++i) {
      auto word = std::bit_cast<uint32_t>(value * (float(i) / 255.f));
      assert(!(word & 0x7f800000u));
    }
  }
  constexpr uint64_t particle = 0x3fbfe20cd1cca7f5ULL;
  constexpr uint64_t stripVs = 0x192d3813b5783765ULL, stripPs = 0x8c68b792aaddd9f8ULL;
  static_assert(AlphaGreater::stripPair(stripVs, stripPs));
  static_assert(!AlphaGreater::stripPair(stripVs ^ 1, stripPs));
  static_assert(!AlphaGreater::stripPair(stripVs, particle));
  static_assert(AlphaGreater::stripTint(stripVs, 0xc7f64b7edffa560eULL));
  static_assert(!AlphaGreater::stripTint(stripVs, stripPs));
  static_assert(!AlphaGreater::stripTint(stripVs ^ 1, 0xc7f64b7edffa560eULL));
  static_assert(AlphaGreater::litStrip(0x683d2523aedf6e8eULL, 0xc7f64b7edffa560eULL));
  static_assert(!AlphaGreater::litStrip(stripVs, 0xc7f64b7edffa560eULL));
  static_assert(!AlphaGreater::litStrip(0x683d2523aedf6e8eULL, stripPs));
  static_assert(AlphaGreater::stripScroll(2, nullptr) && !AlphaGreater::stripScroll(4, nullptr));
  {
    uint32_t values[81 * 4]{};
    for (uint32_t x = 0; x < 512; ++x) for (uint32_t y = 0; y < 512; ++y) {
      values[320] = (x << 23) | 1;
      values[321] = (y << 23);
      assert(AlphaGreater::stripScroll(3, values));
      assert(AlphaGreater::stripScroll(7, values) == ((x & 255) != 255 && (y & 255) != 255));
    }
  }
  for (unsigned bits = 0; bits < 65536; ++bits) {
    const bool lit = (bits & 2) && !(bits & 4) && ((bits >> 5) & 15) == 7 && ((bits >> 9) & 15) == 15;
    assert(AlphaGreater::litFlags(bits) == lit);
    assert(AlphaGreater::litFlags(bits | 0xffff0000u) == lit);
    for (unsigned func = 0; func < 8; ++func) {
      assert(AlphaGreater::stripNoFog(func, bits) == (func == 4 && ((bits >> 1) & 1) == 0));
      assert(AlphaGreater::stripNoFog(func, bits | 0xffff0000) == AlphaGreater::stripNoFog(func, bits));
    }
  }
  static_assert(AlphaGreater::eligible(particle, 1, 1, 0));
  static_assert(!AlphaGreater::eligible(particle ^ 1, 1, 1, 0));
  static_assert(!AlphaGreater::eligible(particle, 0, 1, 0));
  static_assert(!AlphaGreater::eligible(particle, 2, 1, 0));
  static_assert(!AlphaGreater::eligible(particle, 1, 4, 0));
  static_assert(!AlphaGreater::eligible(particle, 1, 1, 1));
  for (uint32_t func = 0; func < 256; ++func) {
    assert(AlphaGreater::matches(func) == (func == 4));
  }
  using Post = MaterialPixel;
  static_assert(Post::exposurePair(Post::post, Post::tone, 0, 1, 0));
  static_assert(!Post::exposurePair(Post::fade, Post::tone, 0, 1, 0));
  static_assert(!Post::exposurePair(Post::post, Post::vertical, 0, 1, 0));
  static_assert(!Post::exposurePair(Post::post, Post::tone, 1, 1, 0));
  static_assert(!Post::exposurePair(Post::post, Post::tone, 0, 4, 0));
  static_assert(!Post::exposurePair(Post::post, Post::tone, 0, 1, 1));
  static_assert(!ShadowPixel::intact(nullptr));
  constexpr auto unused = std::bit_cast<uint32_t>(65535.1f);
  uint32_t hidden[4] = {unused, unused, unused, unused};
  assert(ShadowPixel::intact(hidden));
  for (auto& id : hidden) {
    for (unsigned bit = 0; bit < 32; ++bit) {
      id = unused ^ (1u << bit);
      assert(!ShadowPixel::intact(hidden));
    }
    for (unsigned joint = 0; joint < 256; ++joint) {
      id = std::bit_cast<uint32_t>(joint + 0.1f);
      assert(!ShadowPixel::intact(hidden));
    }
    id = unused;
  }
  static_assert(ShadowPixel::eligible(0, 1, 0));
  static_assert(!ShadowPixel::eligible(1, 1, 0));
  static_assert(!ShadowPixel::eligible(0, 4, 0));
  static_assert(!ShadowPixel::eligible(0, 1, 1));
  static_assert(ShadowPixel::caster(0x218e6ea759a50b39ULL, 0, true, 0, 1, 0));
  static_assert(!ShadowPixel::caster(1, 0, true, 0, 1, 0));
  for (unsigned bits = 0; bits < 32; ++bits)
    assert(ShadowPixel::caster(ShadowPixel::casterPixel, bits & 1, !(bits & 2), bits & 4,
                               (bits & 8) ? 4 : 1, bits & 16) == (bits == 0));
  constexpr ShadowPixel basic{0, 3, nullptr, 0};
  constexpr ShadowPixel blend{0, 0x203, nullptr, 0};
  constexpr ShadowPixel lighting{0x5e3a666b748e4ab2ULL, 0x203, nullptr, 0, ShadowPixel::bumpRows};
  constexpr ShadowPixel exponent{0x7f43728b7abae8fcULL, 3, nullptr, 0, ShadowPixel::bumpRows};
  static_assert(!basic.accepts({}) && !lighting.accepts({}));
  static_assert(!ShadowPixel::lightFactors(lighting.pixel, {}));
  {
    uint32_t bank[31 * 4]{};
    ShadowRegisters regs{bank, ShadowPixel::bumpRows};
    bank[5] = std::bit_cast<uint32_t>(0.6f);
    bank[6] = 0x3f800000u;
    assert(basic.accepts(regs) && !lighting.accepts(regs) && !regs.joints());
    regs.live |= 1u << 30;
    assert(regs.joints() == bank + 120);
    for (unsigned i = 32; i <= 51; ++i) bank[i] = 0x3f800000u;
    assert(lighting.accepts(regs) && exponent.accepts(regs));
    for (unsigned row : {1u, 8u, 10u, 12u}) {
      auto missing = regs;
      missing.live ^= 1u << row;
      assert(!lighting.accepts(missing) && !exponent.accepts(missing));
      assert(ShadowPixel::lightFactors(lighting.pixel, missing) == (row == 1));
      assert(ShadowPixel::lightFactors(exponent.pixel, missing) == (row == 1));
      assert(basic.accepts(missing) == (row != 1));
    }
    for (unsigned bit = 0; bit < 32; ++bit) {
      bank[6] ^= 1u << bit;
      assert(!basic.accepts(regs) && !lighting.accepts(regs));
      bank[6] ^= 1u << bit;
    }
    for (unsigned i : {5u, 32u, 33u, 34u, 35u, 40u, 41u, 42u, 43u, 48u, 49u, 50u, 51u}) {
      const auto original = bank[i];
      for (unsigned e = 0; e < 256; ++e) {
        for (auto tail : {0u, 0x007fffffu, 0x80000000u, 0x807fffffu}) {
          bank[i] = (e << 23) | tail;
          const bool valid = i == 35 ? (e >= 8 && e < 255 && !(tail >> 31)) : (e != 0 && e != 255);
          const bool unused = i == 43 || i == 51;
          assert(basic.accepts(regs) == (i != 5 || valid));
          assert(lighting.accepts(regs) == (valid || unused));
          assert(exponent.accepts(regs) == (valid || unused || (i >= 32 && i < 35)));
          assert(ShadowPixel::lightFactors(lighting.pixel, regs) == (i == 5 || valid || unused));
          assert(ShadowPixel::lightFactors(exponent.pixel, regs) ==
                 (i == 5 || valid || unused || (i >= 32 && i < 35)));
        }
      }
      bank[i] = original;
    }
  }
  constexpr ShadowPixel standard{0, 0x603, nullptr, 0};
  constexpr MaterialPixel mesh{0x50fbc464c050f4dcULL, 0x855d739ccff31104ULL, nullptr, 0, true};
  static_assert(mesh.usesMesh(mesh.vertex, mesh.pixel));
  static_assert(mesh.usesMesh(0x63dba211f09cfa2eULL, mesh.pixel));
  static_assert(!mesh.usesMesh(mesh.vertex, mesh.pixel ^ 1));
  static_assert(!mesh.usesMesh(mesh.vertex ^ 1, mesh.pixel));
  constexpr MaterialPixel plain{mesh.vertex, mesh.pixel, nullptr, 0};
  static_assert(!plain.usesMesh(mesh.vertex, mesh.pixel));
  constexpr MaterialPixel detail{0x628d7474badf8c87ULL, 0x981c9e8b0411260cULL, nullptr, 0, true};
  static_assert(detail.usesMesh(0x776907c0bbff3a2cULL, detail.pixel));
  static_assert(!detail.usesMesh(0x18161e8508c7fb4dULL, detail.pixel));
  constexpr MaterialPixel inst{InstanceVertex::hash, InstanceVertex::pixel, nullptr, 0};
  static_assert(inst.usesMesh(0x18161e8508c7fb4dULL, inst.pixel));
  static_assert(!inst.usesMesh(inst.vertex, inst.pixel));
  constexpr MaterialPixel color{0xe3244ed80d7d3656ULL, 0x45fbd24ec456f394ULL, nullptr, 0};
  static_assert(color.usesMesh(color.vertex, color.pixel));
  static_assert(color.usesMesh(0x1cac2faf8846cce2ULL, color.pixel));
  static_assert(!color.usesMesh(MaterialPixel::fade, color.pixel));
  static_assert(!color.usesMesh(color.vertex, color.pixel ^ 1));
  static_assert(!inst.usesMesh(0x18161e8508c7fb4dULL, inst.pixel ^ 1));
  for (uint32_t bits = 0; bits < 65536; ++bits) {
    const bool shadow = (bits & 1u) != 0;
    const bool clip = (bits & 2u) != 0;
    const bool lit = shadow && !clip;
    assert(basic.matches(bits) == lit);
    assert(blend.matches(bits | 0xffff0000u) == (lit && !(bits & 512u)));
    assert(standard.matches(bits | 0xffff0000u) == (lit && !(bits & 512u) && !(bits & 1024u)));
    assert(MaterialPixel::matches(bits) == (!shadow && !clip));
    assert(MaterialPixel::matches(bits | 0xffff0000u) == (!shadow && !clip));
  }
}

static void CheckSharedUpload() {
  for (unsigned i = 0; i < 96; ++i) {
    uint32_t mask[3]{0, 0, 0x80000000u};
    mask[i / 32] |= 1u << (i % 32);
    assert(SharedUpload::raw(mask[0], mask[1], mask[2]) == (i >= 89));
  }
  assert(!SharedUpload::raw(0, 0, 0x7e000000u));
  assert(!SharedUpload::raw(0, 0, 0));
  static_assert(SharedUpload::bytes == 1760 && SharedUpload::compactBytes == 176);
  std::array<uint8_t, 1760> src;
  std::array<uint8_t, 1760 + 64> dst;
  std::mt19937 rng(540);
  for (unsigned k = 0; k < 256; ++k) {
    for (auto& x : src) x = rng();
    dst.fill(k);
    SharedUpload::copy(dst.data() + 32, src.data());
    assert(SharedUpload::same(src.data(), dst.data() + 32));
    unsigned count = 0;
    for (unsigned i = 0; i < dst.size(); ++i) {
      const unsigned j = i - 32;
      const bool copied = (j >= 640 && j < 704) || (j >= 1408 && j < 1472) || (j >= 1712 && j < 1760);
      count += copied;
      assert(dst[i] == (copied ? src[j] : k));
    }
    assert(count == SharedUpload::compactBytes);
  }
  auto changed = src;
  for (unsigned j = 0; j < changed.size(); ++j) {
    const bool common = (j >= 640 && j < 696) || j >= 1720;
    const bool fetch = j >= 1408 && j < 1464;
    for (unsigned bit = 1; bit < 256; bit <<= 1) {
      changed[j] ^= bit;
      assert(SharedUpload::same(src.data(), changed.data()) == !(common || fetch));
      assert(SharedUpload::same(src.data(), changed.data(), true) == !common);
      changed[j] ^= bit;
    }
  }
}

static void CheckDrawBindings() {
  using Viewport = std::array<float, 6>;
  using Rect = std::array<int32_t, 4>;
  DrawBindings<Viewport, Rect> last;
  Viewport v{0, 540, 960, -540, 0, 1};
  Rect s{0, 0, 960, 540};
  assert(!last.matches(v, s, 1));
  assert(!last.matchesVertex(0, 32, 8));
  last.remember(v, s, 1, 0, 32, 8);
  assert(last.matchesVertex(0, 32, 8));
  assert(!last.matchesVertex(4, 32, 8) && !last.matchesVertex(0, 36, 8));
  assert(!last.matchesVertex(0, 32, 20) && !last.matchesVertex(0, 32, 0));
  last.invalidate();
  assert(!last.matchesVertex(0, 32, 8));
  last.remember(v, s, 1, 0x1fffffe0, 32, 8);
  assert(last.matchesVertex(0x1fffffe0, 32, 8));
  last.remember(v, s, 1);
  assert(!last.matchesVertex(0x1fffffe0, 32, 8) && !last.matchesVertex(0, 0, 0));
  for (uint32_t count = 1; count <= 4; ++count) {
    last.remember(v, s, count);
    assert(last.matches(v, s, count) && !last.matches(v, s, count - 1));
    for (size_t i = 0; i < v.size(); ++i) {
      auto changed = v;
      changed[i] = -v[i];  // Includes both signed-zero cases.
      assert(!last.matches(changed, s, count));
    }
    for (size_t i = 0; i < s.size(); ++i) {
      auto changed = s;
      ++changed[i];
      assert(!last.matches(v, changed, count));
    }
    last.invalidate();
    assert(!last.matches(v, s, count));
  }
}

static void CheckInstanceBounds() {
  std::mt19937 bits(95);
  std::array<uint8_t, 2 + 512 * 20> raw, packed;
  for (auto& byte : raw) byte = uint8_t(bits());
  for (unsigned n = 0; n <= 512; ++n) {
    const auto extent = InstanceVertex::meshBytes(n);
    assert(extent % 16 == 0 && extent >= n * 20 && extent < n * 20 + 16);
    packed.fill(0xff);
    InstanceVertex::packMesh(packed.data() + 1, raw.data() + 1, n);
    assert(packed[0] == 0xff && packed[1 + n * 20] == 0xff);
    for (unsigned i = 0; i < n * 20; ++i) assert(packed[i + 1] == raw[(i ^ 3u) + 1]);
  }
  static_assert(InstanceVertex::separate({64, 48}, {112, 20}));
  static_assert(InstanceVertex::separate({112, 48}, {92, 20}));
  static_assert(!InstanceVertex::separate({64, 48}, {108, 20}));
  static_assert(!InstanceVertex::separate({108, 48}, {92, 20}));
  static_assert(!InstanceVertex::separate({64, 0}, {112, 20}));
  static_assert(!InstanceVertex::separate({0x1ffffffc, 48}, {112, 20}));
  static_assert(!InstanceVertex::separate({64, (16u << 20) + 4}, {0x10000000, 20}));
  static_assert(InstanceBounds::capacity == 512);
  auto store = [](uint8_t* bytes, float f) {
    const uint32_t u = __builtin_bswap32(std::bit_cast<uint32_t>(f));
    std::memcpy(bytes, &u, sizeof(u));
  };
  float p[16]{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
  float ndc[]{1, 1, 0, 0};
  constexpr int count = 8;
  std::array<uint8_t, 1 + count * 20> vertices{};
  std::array<uint8_t, 1 + 512 * 48> matrices{};
  std::span<uint8_t> mesh(vertices.data() + 1, count * 20);
  auto* m = matrices.data() + 1;
  for (unsigned i = 0; i < count; ++i)
    for (unsigned axis = 0; axis < 3; ++axis)
      store(mesh.data() + i * 20 + axis * 4, i & (1 << axis) ? 1.f : -1.f);
  for (unsigned i = 0; i < 512; ++i)
    for (unsigned axis = 0; axis < 3; ++axis)
      store(m + i * 48 + axis * 20, 1);
  InstanceBounds b;
  auto prepare = [&] { return b.prepare(mesh.data(), count, p, ndc); };
  assert(!b.prepare(mesh.data(), 0, p, ndc) && !b.prepare(mesh.data(), 513, p, ndc));
  ndc[2] = 0.125f;
  assert(!prepare());
  ndc[2] = 0;
  p[12] = std::numeric_limits<float>::infinity();
  assert(!prepare());
  p[12] = 0;
  store(mesh.data(), 9);
  assert(!prepare());
  store(mesh.data(), -1);
  assert(prepare() && !b.outside(m));
  static_assert(InstanceBounds::offset == 1472 && InstanceBounds::maskBytes == 248);
  // Preserve both unused words, the NDC transform and all unrelated
  // uniforms, including for the masked empty indirect draw.
  for (unsigned n = 0; n <= InstanceBounds::capacity; ++n) {
    InstanceBounds::Mask hidden{};
    InstanceBounds::TransformMask tests;
    for (unsigned i = 0; i < n; ++i) {
      if ((i % 7) == 1) tests.reject(i);
      if ((i % 5) == 2) hidden[i / 32] |= 1u << (i % 32);
    }
    if (!n) hidden[0] = 1;
    for (bool enabled : {false, true}) {
      std::array<uint32_t, InstanceVertex::matrixOffset / 4> actual, expected;
      actual.fill(0x5a931b47u);
      expected = actual;
      for (unsigned i = 0; i < std::max(n, 1u); i += 32) {
        const unsigned word = 4 * (92 + i / 32);
        expected[word] = hidden[i / 32];
        expected[word + 1] = enabled ? tests.bits[i / 32] : 0;
      }
      InstanceBounds::writeMasks(reinterpret_cast<uint8_t*>(actual.data()) + 1472, n, hidden,
                                 enabled ? &tests : nullptr);
      assert(actual == expected);
    }
  }
  for (float sample : {0.f, -0.f, 0x1p-48f, -0x1p-48f, 0x1p-49f, -0x1p-49f,
                       std::bit_cast<float>(1u), std::bit_cast<float>(0x807fffffu),
                       4.f, 8.f, 512.f, -4096.f, 0x1p16f, -0x1p16f, std::bit_cast<float>(0x47800001u),
                       std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN()}) {
    const uint32_t bits = std::bit_cast<uint32_t>(sample) & 0x7fffffff;
    const bool ordinary = !bits || bits >= 0x27800000;
    store(mesh.data(), sample);
    assert(prepare() == (bits <= 0x41000000));
    assert(b.regularMesh == (ordinary && bits <= 0x41000000));
    store(mesh.data(), -1);
    assert(prepare() && b.regularMesh);
    for (unsigned k = 0; k < 12; ++k) {
      auto* slot = m + 511 * 48 + k * 4;
      const float old = InstanceBounds::load(slot);
      store(slot, sample);
      const bool allowed = ordinary && bits <= 0x47800000u;
      const bool wide = bits > (k % 4 == 3 ? 0x44000000u : 0x40800000u);
      InstanceBounds::TransformMask check, packed;
      const auto bitsBefore = b.classify(m, 512);
      assert(b.classify(m, 512, nullptr, true, &check) == bitsBefore);
      assert(check.count(512) == (allowed ? 512 : 511));
      assert(check.bits.back() == (allowed ? UINT32_MAX : 0x7fffffffu));
      if (wide) assert(!(bitsBefore.back() & 0x80000000u));
      std::array<uint8_t, 512 * 48> out;
      const auto live = b.compact(m, 512, out.data(), &packed);
      assert(live == 511 || live == 512);
      assert(packed.count(live) == (allowed || live == 511 ? live : 511));
      store(slot, old);
    }
  }
  // Mixed direct and packed matrix IDs, including IDs 32 slots apart.
  // Compare each emitted slot with an independent bit-level range test.
  {
    std::mt19937 random(1472);
    const auto original = matrices;
    std::array<uint8_t, 512 * 48> out;
    for (unsigned n = 1; n <= 512; ++n) {
      matrices = original;
      for (unsigned i = 0; i < n; ++i) {
        auto* row = m + i * 48;
        if (random() & 1) store(row + 12, 4.0f);
        if (random() % 5 == 0) store(row + 28, -4096.0f);
        if (random() % 21 == 0) store(row + 4 * (random() % 12), std::bit_cast<float>(uint32_t(random()) | 0x7fc00000u));
        if (random() % 31 == 0) store(row + 4 * (random() % 12), 0x1p-49f);
      }
      InstanceBounds::TransformMask direct, packed;
      const auto bits = b.classify(m, n, nullptr, true, &direct);
      assert(bits == b.classify(m, n));
      const auto live = b.compact(m, n, out.data(), &packed);
      auto valid = [](const uint8_t* row, bool native) {
        for (unsigned k = 0; k < 48; k += 4) {
          uint32_t word;
          std::memcpy(&word, row + k, 4);
          const auto value = (native ? word : __builtin_bswap32(word)) & 0x7fffffffu;
          if (value && (value < 0x27800000 || value > 0x47800000)) return false;
        }
        return true;
      };
      auto verify = [&](const uint8_t* rows, unsigned count, const InstanceBounds::TransformMask& mask) {
        uint32_t hits = 0;
        for (unsigned i = 0; i < count; ++i) {
          const bool expected = valid(rows + i * 48, rows == out.data());
          assert(((mask.bits[i / 32] >> (i % 32)) & 1u) == expected);
          hits += expected;
        }
        assert(mask.count(count) == hits);
      };
      verify(m, n, direct);
      verify(out.data(), live, packed);
    }
    matrices = original;
  }
  // Sweep all legal stream lengths with unaligned ends. Unsupported
  // coordinates disable the check but still have to upload every byte.
  {
    std::mt19937 random(1780);
    std::array<uint8_t, 512 * 20 + 8> input{}, got{}, expected{};
    for (uint32_t n = 1; n <= 512; ++n) {
      const uint32_t length = n * 20;
      auto* raw = input.data() + n % 5;
      for (uint32_t j = 0; j < n; ++j) {
        for (unsigned k = 0; k < 3; ++k)
          store(raw + j * 20 + k * 4, float(int(random() % 1025) - 512) * 0.015625f);
        for (unsigned k = 12; k < 20; ++k) raw[j * 20 + k] = uint8_t(random());
      }
      for (int kind = 0; kind < 5; ++kind) {
        const float* projection = kind == 3 ? nullptr : p;
        if (kind == 1) store(raw + 4, 0x1p-49f);
        if (kind == 2) store(raw + length - 12, -0.f);
        if (kind == 4) store(raw, std::numeric_limits<float>::quiet_NaN());
        got.fill(0xce);
        expected.fill(0xce);
        const auto skip = n % 7 + 1;
        InstanceVertex::packMesh(expected.data() + skip, raw, n);
        InstanceBounds fused, scalar;
        bool ok = fused.capture(got.data() + skip, raw, n, projection, ndc);
        assert(got == expected && ok == (projection && scalar.prepare(raw, n, projection, ndc)));
        assert(fused.regularMesh == scalar.regularMesh);
        if (ok) {
          for (int axis = 0; axis < 3; ++axis)
            assert(fused.lo[axis] == scalar.lo[axis] && fused.hi[axis] == scalar.hi[axis]);
          assert(fused.classify(m, 512) == scalar.classify(m, 512));
        }
      }
    }
  }
  InstanceBounds::TransformMask disabled;
  b.classify(m, 512, nullptr, false, &disabled);
  assert(disabled.bits == InstanceBounds::Mask{});
  for (int axis : {12, 28}) {
    for (float sign : {-1.f, 1.f}) {
      for (float x : {1.f, 2.f, 2.f + InstanceBounds::margin}) {
        store(m + axis, sign * x);
        assert(!b.outside(m));
      }
      store(m + axis, sign * 2.126f);
      assert(b.outside(m) && CheckClipPlane(mesh, m, p));
    }
    store(m + axis, 0);
  }
  store(m + 12, 3);
  for (float invalid : {std::numeric_limits<float>::quiet_NaN(),
                        std::numeric_limits<float>::infinity(), 513.f}) {
    store(m + 44, invalid);
    assert(!b.outside(m));
  }
  store(m + 44, 0);
  InstanceBounds::Mask expected{};
  for (unsigned i : {0, 31, 32, 255, 256, 511}) {
    store(m + 48 * i + 12, 3);
    expected[i / 32] |= 1u << (i % 32);
  }
  assert(b.classify(m, 512) == expected);
  assert(b.classify(m, 513) == InstanceBounds::Mask{});
  assert(b.classify(m, 0) == InstanceBounds::Mask{});
  // The GPU binding is padded to 256 bytes. No padding, mask or adjacent
  // draw may be touched, even for an unsupported transform.
  static_assert(InstanceVertex::uniformBytes(1) == 1792);
  static_assert(InstanceVertex::uniformBytes(512) == 26368);
  static_assert(InstanceVertex::uniformBytes(513) == 1792);
  std::array<uint8_t, 2 + 512 * 48> rows;
  auto* dst = rows.data() + 1;
  assert(b.classify(m, 512, dst) == expected);
  assert(b.classify(m, 512, dst, false) == InstanceBounds::Mask{});
  rows.fill(0xe7);
  assert(!b.compact(m, 513, dst) && !b.compact(m, 0, dst));
  for (auto byte : rows) assert(byte == 0xe7);
  static_assert(!InstanceCommand::use(8191, 2) && InstanceCommand::use(8192, 2));
  static_assert(!InstanceCommand::use(32768, 1) && !InstanceCommand::use(65535, 513));
  // Unaligned input and output. Each visible row has a unique tag, and
  // all-clipped draws keep one masked instance. No masked row may move
  // an already retained transform or overwrite the next upload.
  for (uint32_t n = 2; n <= 512; ++n) {
    for (int pattern = 0; pattern < 4; ++pattern) {
      for (uint32_t i = 0; i < n; ++i) {
        const bool hide = pattern == 0 || (pattern == 1 && i + 1 != n) ||
                          (pattern == 2 && (i * 157u % 13) <= 5);
        store(m + i * 48 + 12, hide ? 3.f : 0.f);
        store(m + i * 48 + 44, float(i));
      }
      rows.fill(0xe7);
      const uint32_t retained = b.compact(m, n, dst);
      auto bits = b.classify(m, n);
      uint32_t slot = 0;
      for (uint32_t i = 0; i < n; ++i) {
        const bool hidden = CheckClipPlane(mesh, m + i * 48, p);
        assert(((bits[i / 32] >> (i % 32)) & 1) == hidden);
        if (hidden) continue;
        for (uint32_t j = 0; j < 48; ++j) assert(dst[slot * 48 + j] == m[i * 48 + (j ^ 3)]);
        ++slot;
      }
      const auto args = InstanceCommand::encode(149, retained, bits);
      assert(retained == slot && args.instanceCount == std::max(slot, 1u));
      assert(args.indexCount == 149 && !args.firstIndex && !args.vertexOffset && !args.firstInstance);
      InstanceBounds::Mask sentinel{};
      sentinel[0] = slot == 0;
      assert(bits == sentinel && rows.front() == 0xe7 && dst[n * 48] == 0xe7);
    }
  }
  store(m, std::numeric_limits<float>::quiet_NaN());
  store(m + 16, -0.0f);
  store(m + 32, std::numeric_limits<float>::denorm_min());
  for (uint32_t n = 2; n <= 512; ++n) {
    const auto extent = InstanceVertex::uniformBytes(n);
    assert(extent % 256 == 0 && extent >= 1792 + n * 48 && extent < 1792 + n * 48 + 256);
    rows.fill(0xe7);
    auto mask = b.classify(m, n, dst, n % 2 == 0);
    assert(!(mask[0] & 1u));
    for (unsigned i = 0; i < n * 48; ++i) assert(dst[i] == m[i ^ 3u]);
    assert(rows.front() == 0xe7 && dst[n * 48] == 0xe7);
  }
  // Include rotations, nonconstant w and mixed-sign plane coefficients.
  std::mt19937 random(94);
  std::uniform_real_distribution<float> unit(-1.f, 1.f);
  unsigned rejected = 0;
  for (unsigned i = 0; i < 8192; ++i) {
    for (auto& value : p) value = unit(random);
    for (unsigned j = 0; j < 12; ++j)
      store(m + j * 4, unit(random) * (j % 4 == 3 ? 8.f : 1.f));
    assert(prepare());
    if (b.outside(m)) {
      assert(CheckClipPlane(mesh, m, p));
      ++rejected;
    }
  }
  assert(rejected > 1000 && rejected < 8192);
}

static void CheckStrips() {
  static InstanceStrip::Template captured;
  // Use unaligned big-endian data and every NEON tail length. The final
  // group has no trailing separator. Inner restarts belong to the template.
  std::mt19937 random(360);
  for (uint32_t size = 3; size <= 35; ++size) {
    constexpr uint32_t step = 210, copies = 6;
    const uint32_t count = (size + 1) * copies - 1;
    std::vector<uint8_t> storage(count * 2 + 1);
    auto* src = storage.data() + 1;
    for (uint32_t i = 0; i < count; ++i) {
      const auto local = i % (size + 1);
      const auto v = local == size || local == 6 ? 0xffff :
                     i < size ? random() % step : InstanceStrip::load(src + 2 * local) + i / (size + 1) * step;
      src[2 * i] = v >> 8;
      src[2 * i + 1] = v;
    }
    const auto check = [&] {
      return InstanceStrip::detect(src, count, step, 20 * step, 48 * copies, &captured);
    };
    auto good = check();
    assert(good.indices == size && good.instances == copies);
    for (uint32_t i = 0; i <= size; ++i)
      assert(captured[i] == InstanceStrip::load(src + i * 2));
    const auto first = captured[0];
    src[0] ^= 0x80;
    assert(captured[0] == first);
    src[0] ^= 0x80;
    for (uint32_t byte = 0; byte < count * 2; ++byte) {
      src[byte] ^= 1;
      assert(check().instances == 1);
      src[byte] ^= 1;
    }
    for (float bad : {0.f, -1.f, 210.25f, 32768.f, std::numeric_limits<float>::infinity(),
                      std::numeric_limits<float>::quiet_NaN()})
      assert(InstanceStrip::detect(src, count, bad, step * 20, copies * 48).instances == 1);
    assert(InstanceStrip::detect(src, count, step, step * 20 - 1, copies * 48).instances == 1);
    assert(InstanceStrip::detect(src, count, step, step * 20, copies * 48 - 1).instances == 1);
    assert(InstanceStrip::detect(src, count - 1, step, step * 20, copies * 48).instances == 1);
  }
  assert(InstanceStrip::detect(nullptr, 0, 1, 20, 96).instances == 1);
  assert(InstanceStrip::detect(nullptr, 65536, 1, 20, 96).instances == 1);
  std::vector<uint8_t> longest(65535 * 2);
  assert(InstanceStrip::detect(longest.data(), 65535, 1, 20, 96, &captured).instances == 1);
  longest[65534] = longest[65535] = 255;
  for (uint32_t i = 32768; i < 65535; ++i) longest[2 * i + 1] = 1;
  assert(InstanceStrip::detect(longest.data(), 65535, 1, 20, 96, &captured).instances == 2);
  assert(captured[32767] == 65535 && captured[32766] == 0);
  // The final local index must never wrap around into a different instance.
  const uint8_t wrap[] = {0,0, 0,1, 0,2, 255,255, 96,0, 96,1, 96,2, 255,255, 192,0, 192,1, 192,2};
  assert(InstanceStrip::detect(wrap, 11, 24576, 24576 * 20, 144).instances == 1);
}

static void CheckQuadTransform() {
  using Q = QuadTransform;
  assert(!Q::scalar(nullptr) && !Q::eligible(nullptr));
  uint32_t regs[23 * 4];
  std::fill_n(regs, std::size(regs), 0x3f800000u);
  for (unsigned i : {0u, 1u, 21u, 22u}) {
    for (unsigned j = 0; j < 4; ++j) {
      const bool dynamic = (i < 2 && j == 3) || (i == 21 && j == 1);
      for (unsigned e = 0; e < 256; ++e) {
        for (auto v : {0u, 1u, 0x7fffffu, 0x80000000u, 0x807fffffu}) {
          regs[i * 4 + j] = (e << 23) | v;
          const bool expected = dynamic || e != 0;
          assert(Q::scalar(regs) == expected && Q::eligible(regs) == expected);
        }
      }
      regs[i * 4 + j] = 0x3f800000u;
    }
  }
}

static void CheckInstanceFog() {
  using F = InstanceFog;
  assert(!F::ramps(nullptr));
  assert(!F::eligible(nullptr, 0));
  assert(!F::valid(nullptr, 0) && !F::simple(nullptr, 1));
  assert(!F::zeroTail(nullptr, 1));
  uint32_t colors[104 * 4]{};
  for (unsigned n = 0; n <= 5; ++n) {
    const bool valid = n && n < 5;
    assert(F::zeroTail(colors, n) == valid);
    for (unsigned light = 0; light < 4; ++light) {
      for (unsigned ch = 0; ch < 4; ++ch) {
        auto& v = colors[(100 + light) * 4 + ch];
        const bool used = ch != 3 && (light + 1 == n || (n == 4 && light == 2));
        for (unsigned e = 0; e < 256; ++e) {
          for (uint32_t mantissa : {0u, 0x7fffffu, 0x80000001u, 0x807fffffu}) {
            v = (e << 23) | mantissa;
            assert(F::zeroTail(colors, n) == (valid && (!used || e == 0)));
          }
        }
        v = 0;
      }
    }
  }
  uint32_t regs[108 * 4]{};
  regs[16 * 4 + 3] = 0x3f800000u;
  auto* f = regs + 43 * 4;
  f[0] = 0xbf800000u;
  f[1] = 0x3f800000u;
  f[2] = 0x40000000u;
  f[3] = 0x3f800000u;
  f[4] = 0x00800000u;
  f[5] = 0x32800000u;
  f[8] = f[9] = f[10] = 0x7f7fffffu;
  assert(F::eligible(regs, 4) && !F::eligible(regs, 5));
  assert(!F::valid(regs, 5) && !F::simple(regs, 5));
  for (unsigned row = 0; row < 4; ++row) {
    auto& y = regs[(104 + row) * 4 + 1];
    for (unsigned n = 0; n <= 4; ++n) {
      for (uint32_t bits : {0u, 1u, 0x807fffffu, 0x00800000u, 0xc0000000u, 0x7f800000u, 0x7f812345u}) {
        y = bits;
        assert(F::eligible(regs, n) == (row >= n || !(bits & 0x7f800000u)));
        assert(F::valid(regs, n) && F::simple(regs, n) == F::eligible(regs, n));
        if (n) {
          const unsigned kept = n == 4 ? 2 : n - 1;
          assert(F::simple(regs, kept) == (row >= kept || !(bits & 0x7f800000u)));
        }
      }
    }
    y = 0;
    regs[16 * 4 + 3] ^= 1u << row;
    assert(F::ramps(f) && !F::valid(regs, 0) && !F::eligible(regs, 0));
    regs[16 * 4 + 3] = 0x3f800000u;
  }
  for (unsigned i = 0; i < 16; ++i) {
    const auto saved = f[i];
    for (uint32_t bits : {0u, 1u, 0x80000000u, 0x807fffffu, 0x00800000u, 0x3f7fffffu,
                          0x327fffffu, 0x32800000u, 0x32800001u, 0x4f7fffffu, 0x4f800000u, 0x4f800001u,
                          0x3f800000u, 0x40000000u, 0x7f7fffffu, 0xbf7fffffu, 0xbf800000u,
                          0xff7fffffu, 0xff800000u, 0x7f800000u, 0x7f812345u, 0xffc22222u}) {
      f[i] = bits;
      bool ok = true;
      if (i == 0) ok = bits >= 0xbf800000u && bits < 0xff800000u;
      else if (i == 1) ok = bits >= 0x00800000u && bits < f[2];
      else if (i == 2) ok = bits > f[1] && bits < 0x7f800000u;
      else if (i == 3) ok = bits >= 0x00800000u && bits <= 0x3f800000u;
      else if (i == 5) ok = bits >= 0x32800000u && bits <= 0x4f800000u;
      else if (i == 4 || (i >= 8 && i <= 10)) ok = bits >= 0x00800000u && bits < 0x7f800000u;
      else if (i >= 12 && i < 15) ok = !bits;
      assert(F::ramps(f) == ok && F::valid(regs, 4) == ok && F::eligible(regs, 4) == ok);
    }
    f[i] = saved;
  }
}

static void CheckInstanceVertex() {
  static_assert(InstanceVertex::compatible(InstanceVertex::pixel, true));
  static_assert(!InstanceVertex::compatible(InstanceVertex::pixel, false));
  static_assert(!InstanceVertex::compatible(InstanceVertex::pixel ^ 1, true));
  // Exhaust all low flags and both 2-bit endian fields. Bit 0, the
  // high boolean words and both stream lengths remain dynamic.
  for (uint32_t flags = 0; flags < 8192; ++flags) {
    const uint32_t lights = (flags >> 9) & 15;
    for (uint32_t streams = 0; streams < 16; ++streams) {
      auto slot = InstanceVertex::select(0x70000 | flags, 0x100072f0 | (streams >> 2),
                                         0x10001070 | (streams & 3));
      bool valid = (flags & 0x1e2) == 0x1e2 && (lights & (lights + 1)) == 0 && streams == 10;
      assert((slot < InstanceVertex::count) == valid);
      if (valid) assert(InstanceVertex::bits[slot] == (flags & 0x1fe2));
    }
  }
}

static void CheckReadbackBatch() {
  ReadbackCut cut;
  assert(!cut.arm(0) && !cut.complete(0));
  assert(cut.arm(15) && cut.complete(15));
  assert(!cut.arm(16) && !cut.complete(16) && !cut.complete(0));
  cut = {};
  assert(cut.arm(12) && cut.complete(12));
  using Batch = ReadbackBatch<unsigned, unsigned>;
  struct Encoder {
    unsigned beginCalls = 0, copies = 0, endCalls = 0;
    void begin() { assert(!beginCalls++ && !copies && !endCalls); }
    void copy(const Batch::Copy& c) {
      assert(beginCalls && !endCalls && *c.image == copies);
      assert(c.offset == copies % 8 * 1024 && *c.buffer == copies / 8);
      ++copies;
    }
    void end(uint32_t count) { assert(!endCalls++ && count && count == copies); }
  } encoder;
  Batch chain{};
  uint32_t side[]{1, 64, 16, 4, 1};
  for (unsigned i = 0; i < 15; ++i) {
    assert(!chain.brightnessComplete());
    chain.copies[i].width = chain.copies[i].height = side[i/3];
    ++chain.count;
  }
  assert(chain.brightnessComplete());
  std::rotate(chain.copies.begin(), chain.copies.begin() + 3, chain.copies.begin() + 15);
  assert(chain.brightnessComplete());
  for (unsigned i = 0; i < chain.count; ++i) {
    auto& c = chain.copies[i];
    ++c.height;
    assert(!chain.brightnessComplete());
    --c.height;
    auto previous = c.width;
    c.width = c.height = previous == 1 ? 4 : 1;
    assert(!chain.brightnessComplete());
    c.width = c.height = previous;
  }
  ++chain.count;
  assert(!chain.brightnessComplete());
  Batch batch;
  unsigned images[17]{}, buffers[2]{0, 1};
  batch.record(encoder);
  assert(!encoder.beginCalls && !encoder.endCalls);
  for (unsigned i = 0; i < batch.copies.size(); ++i) {
    images[i] = i;
    Batch::Copy next{&images[i], &buffers[i / 8], i % 8 * 1024, 4, 4, 64};
    assert(batch.canAppend(next));
    batch.copies[batch.count++] = next;
    next.offset += 1024;
    assert(!batch.canAppend(next));  // Same image, different destination.
    next.image = &images[i+1];
    --next.offset;
    assert(!batch.canAppend(next));  // Overlap, including row padding.
  }
  assert(!batch.canAppend({&images[16], buffers, 8192, 4, 4, 64}));
  const auto queued = batch;
  batch = {};
  assert(batch.canAppend(queued.copies[0]));
  queued.record(encoder);
  assert(encoder.beginCalls == 1 && encoder.endCalls == 1 && encoder.copies == 16);
}

static void CheckFootprint() {
  struct TestLayout {
    struct { uint64_t size; } levels[1];
    uint64_t mipsSize;
    uint32_t mipAddress, levelCount;
  };
  std::array<uint32_t, 6> fetch{0xFFFFFFFFu, 0x1111u, 0x80000000u, 5u, 0x12345678u, 0u};
  TextureFootprint memo;
  assert(!memo.matches(fetch));
  for (uint32_t levels : {1u, 2u, 16u}) {
    TestLayout layout{{{0x20000}}, levels > 1 ? 0x10000u : 0u, 0x1ffff000, levels};
    const auto span = TextureFootprint::summarize(layout);
    memo.remember(fetch, span);
    assert(memo.matches(fetch) && memo.span.guestSize == layout.levels[0].size);
    assert(memo.span.mipAddress == layout.mipAddress && memo.span.mipsSize == layout.mipsSize);
    assert(memo.span.levelCount == levels);
    for (unsigned i = 0; i < 192; ++i) {
      auto other = fetch;
      other[i / 32] ^= 1u << (i & 31);
      assert(!memo.matches(other));
    }
  }
  memo.remember(fetch, {});
  assert(!memo.matches(fetch));
}

static void CheckShaderBindings() {
  ShaderBindings<unsigned> bindings;
  unsigned values[2][1024]{};
  unsigned* current[1024]{};
  std::mt19937 rng(0x91);
  unsigned hits = 0, misses = 0, replacements = 0;
  bindings.remember(0, &values[0][0]);
  assert(!bindings.find(0));
  for (unsigned n = 0; n < 100000; ++n) {
    const unsigned key = rng() % ((n & 7) ? 48 : 1024);
    const uint32_t address = 0x82000000u + key * 0x1000;
    if (n && n % 8192 == 0) {
      bindings = {};
      for (unsigned k = 0; k < 1024; ++k)
        assert(!bindings.find(0x82000000u + k * 0x1000));
    }
    auto* shader = bindings.find(address);
    if (shader) {
      ++hits;
      assert(shader == current[key]);
    } else {
      ++misses;
      bindings.remember(address, current[key]);
      assert(bindings.find(address) == current[key]);
    }
    if (!current[key] || n % 13 == 0) {
      replacements += current[key] != nullptr;
      current[key] = &values[current[key] == &values[0][key]][key];
      bindings.remember(address, current[key]);
      assert(bindings.find(address) == current[key]);
    }
  }
  assert(hits && misses && replacements > 5000);
}

static void CheckSamplerBindings() {
  // Use the Xenos field widths and also change inputs that cannot alter a sampler.
  struct Fetch {
    uint32_t clamp_x, clamp_y, clamp_z, mag_filter, min_filter, mip_filter;
    uint32_t aniso_filter, base_address, mip_min_level;
    int32_t lod_bias;
  };
  SamplerBindings cache;
  auto make = [&](Fetch f, bool smooth = false, int bias = 0, int aniso = -1) {
    return SamplerBindings::key(f, smooth, bias, aniso);
  };
  Fetch base{1, 3, 7, 0, 1, 2, 3, 7, 2, -512};
  const auto first = make(base);
  auto& entry = cache.slot(first);
  assert(!entry.matches(first));
  entry = {first, 13};
  assert(entry.matches(first));
  auto other = base;
  other.base_address = 0xFFFFF;
  assert(entry.matches(make(other)));
  other.base_address = 0;
  assert(!entry.matches(make(other)));
  assert(!entry.matches(make(base, true)));
  assert(!entry.matches(make(base, false, 1)));
  assert(!entry.matches(make(base, false, 0, 5)));
  for (auto member : {&Fetch::clamp_x, &Fetch::clamp_y, &Fetch::clamp_z, &Fetch::mag_filter,
                      &Fetch::min_filter, &Fetch::mip_filter, &Fetch::aniso_filter, &Fetch::mip_min_level}) {
    auto changed = base;
    changed.*member ^= 1;
    assert(!entry.matches(make(changed)));
  }
  bool collision = false;
  for (int bias = -512; bias <= 511; ++bias) {
    other = base;
    other.lod_bias = bias;
    auto key = make(other);
    assert(entry.matches(key) == (bias == -512));
    if (bias != -512 && &cache.slot(key) == &entry) collision = true;
  }
  assert(collision);
  entry = {first, 0};
  assert(!entry.matches(first));
  entry = {first, 1};
  cache = {};
  assert(!cache.slot(first).matches(first));
}

static void CheckBindings() {
  FrameBindings table;
  std::array<uint32_t, 6> key{};
  const uint32_t base = 0x1cab4000;
  // An invalidation covers all fetch variants and all recent slots.
  // Descriptors with value zero are cacheable, just like a nonzero ID.
  for (uint32_t i = 0; i < 4096; ++i) {
    key[5] = i;
    auto& row = table.find(i % 32, key.data(), base + (i % 64) * 4096, 1, 0);
    assert(!row.valid && !row.sampled(false, 0, 0));
    row.valid = true;
    row.descriptor = i;
    row.sampler = 3;
    assert(row.sampled(false, 0, 0) && !row.sampled(true, 0, 0));
    assert(!row.sampled(false, -1, 0) && !row.sampled(false, 0, 2));
  }
  for (int pass = 0; pass < 2; ++pass) {
    if (pass) table.forget(base);
    for (uint32_t i = 0; i < 4096; ++i) {
      key[5] = i;
      auto& row = table.find((i + pass) % 32, key.data(), base + (i % 64) * 4096, 1, 0);
      assert(row.valid == (!pass || i % 64 != 0));
      assert(row.descriptor == i);
    }
  }
  key[5] = 0;
  table.find(0, key.data(), base, 1, 0).valid = true;
  assert(table.find(0, key.data(), base, 1, 0).valid);
  assert(!table.find(0, key.data(), base, 1, 1).valid);
  table.find(0, key.data(), base, 1, 1).valid = true;
  assert(!table.find(0, key.data(), base, 2, 1).valid);

  BindingWords data[3];
  std::array<uint8_t, BindingWords::bytes> shared{};
  const uint8_t* snapshots[3][260];
  for (unsigned i = 0; i < 260; ++i) {
    for (unsigned slot = 0; slot < 3; ++slot) {
      shared[0] = slot;
      std::memcpy(shared.data() + shared.size() - 4, &i, 4);
      snapshots[slot][i] = data[slot].capture(shared.data());
      assert(snapshots[slot][i] == data[slot].capture(shared.data()));
    }
  }
  data[1].reset();
  shared.fill(0xff);
  assert(data[1].capture(shared.data()) == snapshots[1][0]);
  for (unsigned slot : {0, 2}) {
    for (unsigned i = 0; i < 260; ++i) {
      assert(snapshots[slot][i][0] == slot);
      assert(!std::memcmp(snapshots[slot][i] + shared.size() - 4, &i, 4));
    }
  }
}

static void CheckSingleTexture() {
  struct Prefix {
    uint32_t textureIndices[4][32], samplerIndices[32];
  };
  static_assert(sizeof(Prefix) == BindingWords::bytes);
  BindingWords words;
  Prefix original{};
  for (auto& v : original.textureIndices[1]) v = 1;
  for (auto& v : original.textureIndices[2]) v = 2;
  const auto* first = words.captureDraw(original, 1);
  auto draw = original;
  draw.samplerIndices[0] = 3;
  const auto* sampler = words.captureDraw(draw, 1);
  assert(sampler != first);
  draw.textureIndices[0][1] = draw.textureIndices[3][1] = 12;
  const auto* palette = words.captureDraw(draw, 3);
  assert(palette != sampler && !std::memcmp(palette, &draw, sizeof(draw)));
  assert(words.captureDraw(original, 1) == first);
  draw = original;
  draw.textureIndices[3][0] = 2;
  assert(words.captureDraw(draw, 1) != first);
  draw.textureIndices[3][0] = draw.textureIndices[0][0] = 128;
  assert(words.captureDraw(draw, 1) != first);
  assert(!std::memcmp(first, &original, sizeof(original)));
  const auto* again = words.captureDraw(original, 1);
  assert(!std::memcmp(again, &original, sizeof(original)));
  // Force collisions, mixed masks and block growth. Check queued pointers
  // after all replacements, and recycle the backing storage next frame.
  std::mt19937 rng(49);
  for (uint32_t frame = 0; frame < 6; ++frame) {
    words.reset();
    std::vector<std::pair<const uint8_t*, Prefix>> pending;
    for (int i = 0; i < 1024; ++i) {
      draw = original;
      const uint32_t slots = i % 5 ? 1u : uint32_t(rng());
      for (uint32_t s = 0; s < 32; ++s) {
        if (!(slots & (1u << s))) continue;
        draw.textureIndices[0][s] = draw.textureIndices[3][s] = rng() % 41;
        draw.samplerIndices[s] = rng() % 6;
      }
      const auto* p = words.captureDraw(draw, slots);
      assert(p == words.captureDraw(draw, slots));
      pending.emplace_back(p, draw);
    }
    for (const auto& [p, snapshot] : pending) assert(!std::memcmp(p, &snapshot, sizeof(snapshot)));
  }
}

static void CheckIndexCache() {
  IndexCache c;
  using Cache = IndexCache;
  constexpr auto bytes = Cache::maxBytes;
  std::vector<uint8_t> shadow(Cache::capacity), gpu(Cache::capacity), source(bytes + 1);
  unsigned writes = 0;
  auto add = [&](unsigned slot, unsigned id, unsigned length = Cache::maxBytes) {
    auto r = c.store(slot, id * 16, source.data() + 1, length, shadow.data(), gpu.data());
    if (r.offset == Cache::miss) {
      assert(r.maximum == Cache::unavailable);
      return r;
    }
    writes += !r.reused;
    assert(!(r.offset & 15) && !std::memcmp(shadow.data() + r.offset, source.data() + 1, length));
    uint32_t high = 0;
    for (unsigned j = 0; j < length; j += 2) {
      const uint32_t v = (source[j+1] << 8) | source[j+2];
      if (v != 65535) high = std::max(high, v);
      assert(gpu[r.offset+j] == source[j+2] && gpu[r.offset+j+1] == source[j+1]);
    }
    assert(r.maximum == high);
    return r;
  };
  assert(add(3, 1).offset == Cache::miss);
  assert(add(0, 1, 7).offset == Cache::miss);
  assert(add(0, 1, bytes + 2).offset == Cache::miss);
  assert(add(0, 1, 1025).offset == Cache::miss);
  assert(!writes);
  constexpr auto n = Cache::capacity / bytes;
  // Pin every page from all three slots. No wrap even if slots 0 and 1
  // have completed. The last reader protects the entire page.
  for (unsigned i = 0; i < n; ++i) {
    source.back() = i;
    assert(add(0, i).offset == i * bytes);
    assert(add(1, i).reused && add(2, i).reused);
  }
  assert(writes == n && add(0, n).offset == Cache::miss);
  c.retire(0);
  c.retire(1);
  assert(add(0, n).offset == Cache::miss);
  for (unsigned i = 0; i < n; ++i) assert(gpu[(i + 1) * bytes - 2] == i);
  c.retire(2);
  source.back() = 0;
  assert(add(0, n).offset == 0);
  // The first page's old entry must fail even if the new bytes match.
  assert(!add(1, 0).reused && writes == n + 2);
  assert(add(2, 0).reused);
  source.back() = 1;
  assert(add(2, 0).offset == Cache::miss);
  assert(gpu[2 * bytes - 2] == 0);
  assert(add(2, 0).offset == 2 * bytes);
  assert(gpu[3 * bytes - 2] == 1);
  assert(!add(2, 0, 1026).reused);
  assert(add(0, 0, 1026).reused);
}

static void CheckDepthSnapshot() {
  const ResolveRegion scene{960,540,960,540,0,0,960,540,0,0};
  const ResolveRegion shadow{512,512,512,512,0,0,512,512,0,0};
  for (uint32_t flags = 0; flags < 1024; ++flags) {
    assert(scene.sceneDepth(flags) == (flags == 0x14));
    assert(shadow.shadowDepth(flags) == (flags == 4));
    assert(!shadow.sceneDepth(flags) && !scene.shadowDepth(flags));
  }
  for (int delta : {-1, 1}) {
    for (int i = 0; i < 10; ++i) {
      for (auto r : {scene, shadow}) {
        switch (i) {
          case 0: r.width += delta; break;
          case 1: r.height += delta; break;
          case 2: r.outWidth += delta; break;
          case 3: r.outHeight += delta; break;
          case 4: r.left += delta; break;
          case 5: r.top += delta; break;
          case 6: r.right += delta; break;
          case 7: r.bottom += delta; break;
          case 8: r.x += delta; break;
          case 9: r.y += delta; break;
        }
        assert(!r.sceneDepth(0x14) && !r.shadowDepth(4));
      }
    }
  }

  struct Surface {
    bool stencilUsed = false;
    uint32_t z[4]{};
  } a, b, output, other;
  DepthSnapshot<Surface> snapshot;
  assert(!snapshot.replace(nullptr, &output) && !snapshot.replace(&a, nullptr));
  assert(!snapshot.replace(&a, &a) && !snapshot.rotate(nullptr, &b, true));
  assert(snapshot.replace(&a, &output) && !snapshot.replace(&b, &other));
  assert(snapshot.source == &a && snapshot.output == &output);
  assert(!snapshot.rotate(&a, &a, true) && !snapshot.rotate(&a, &b, false));
  assert(!snapshot.rotate(&b, &a, true) && !snapshot.rotate(&a, nullptr, true));
  a.stencilUsed = true;
  assert(!snapshot.replace(&a, &output) && !snapshot.rotate(&a, &b, true));
  a.stencilUsed = false;
  b.stencilUsed = true;
  assert(!snapshot.rotate(&a, &b, true));
  for (bool left : {false, true}) for (bool right : {false, true}) {
    a.stencilUsed = left;
    b.stencilUsed = right;
    assert(snapshot.replace(&a, &output, true));
    for (bool z : {false, true}) for (bool s : {false, true}) {
      assert(snapshot.rotate(&a, &b, z, s) == (z && (s || (!left && !right))));
    }
  }
  a.stencilUsed = false;
  b.stencilUsed = false;
  snapshot = {};

  // Compare each observable read against an immediate copy, including
  // reads after a clear, repeated resolves and writes to a single pixel.
  auto* live = &a;
  auto* spare = &b;
  Surface reference;
  auto materialize = [&] {
    if (!snapshot.output) return;
    *snapshot.output = *snapshot.source;
    snapshot = {};
  };
  std::mt19937 random(0xD3258);
  unsigned replaced = 0, rotated = 0, reads = 0;
  for (unsigned i = 0; i < 100000; ++i) {
    unsigned pixel = random() % 4;
    const uint32_t value = random();
    switch (random() % 7) {
      case 0:
      case 1:
        reference = *live;
        replaced += snapshot.output != nullptr;
        assert(snapshot.replace(live, &output));
        break;
      case 2:
        if (snapshot.rotate(live, spare, true)) {
          std::swap(live, spare);
          ++rotated;
        }
        assert(live != snapshot.source);
        for (auto& z : live->z) z = value;
        break;
      case 3:
        if (live == snapshot.source) materialize();
        live->z[pixel] = value;
        break;
      case 4:
        materialize();
        reference.z[pixel] = output.z[pixel] = value;
        break;
      default:
        materialize();
        assert(!std::memcmp(reference.z, output.z, sizeof(reference.z)));
        ++reads;
    }
  }
  assert(replaced > 1000 && rotated > 1000 && reads > 10000);
}

int main() {
  CheckDepthSnapshot();
  static_assert(PresentSource{960, 540}.singleTap(1280, 720));
  static_assert(PresentSource{1280, 720}.singleTap(1280, 720));
  static_assert(!PresentSource{}.singleTap(1280, 720));
  static_assert(!PresentSource{960, 720}.singleTap(1280, 720));
  static_assert(!PresentSource{1280, 540}.singleTap(1280, 720));
  static_assert(!PresentSource{3840, 2160}.singleTap(1280, 720));
  static_assert(!PresentSource{1280, 720}.singleTap(320, 180));
  static_assert(!PresentSource{1280, 720}.singleTap(1280, 719));
  static_assert(!PresentSource{960, 540}.singleTap(1279, 720));
  static_assert(PresentSource{960, 540}.replacesWindow(1280, 720, 1280, 720));
  static_assert(PresentSource{1280, 720}.replacesWindow(1280, 720, 1280, 720));
  static_assert(!PresentSource{960, 540}.replacesWindow(1280, 720, 1280, 800));
  static_assert(!PresentSource{960, 540}.replacesWindow(1280, 720, 1366, 720));
  static_assert(!PresentSource{}.replacesWindow(1280, 720, 1280, 720));
  static_assert(PresentSource{960, 540}.waitAtBlit(1, false));
  static_assert(PresentSource{1280, 720}.waitAtBlit(1, false));
  static_assert(!PresentSource{960, 540}.waitAtBlit(0, false));
  static_assert(!PresentSource{960, 540}.waitAtBlit(1, true));
  static_assert(!PresentSource{}.waitAtBlit(1, false));
  static_assert(!PresentSource{960, 720}.waitAtBlit(1, false));
  CheckShadowFade();
  CheckDrawBatches();
  CheckDirectionalLight();
  CheckPointRange();
  CheckProjectionLight();
  CheckDepthProjection();
  CheckShadowMatrix();
  CheckGeometry();
  CheckRegisters();
  CheckGamma();
  CheckStages();
  CheckLighting();
  CheckMaterialPixel();
  CheckSharedUpload();
  CheckDrawBindings();
  CheckInstanceBounds();
  CheckSingleTexture();
  CheckIndexCache();
  CheckStrips();
  CheckQuadTransform();
  CheckInstanceFog();
  CheckInstanceVertex();
  CheckReadbackBatch();
  CheckBindings();
  CheckShaderBindings();
  CheckSamplerBindings();
  CheckFootprint();
  for (uint32_t n = 2; n < 300; ++n) {
    FramePipeline plan{n % FramePipeline::slots};
    assert(plan.oldest() == (n - 2) % FramePipeline::slots);
    assert(plan.previous() == (n - 1) % FramePipeline::slots);
  }
  for (unsigned i = 0; i < 8; ++i)
    assert(FramePipeline::releaseProducer(i & 1, i & 2, i & 4) == (i == 3));

  constexpr uint32_t limit = 512u << 20;
  LatePages late;
  assert(!late.overlaps(0, 2));
  assert(!late.mark(4095, 2));
  assert(late.overlaps(0, 1) && late.overlaps(8191, 1));
  assert(!late.overlaps(8192, 1));
  assert(!late.mark((1u << 23) - 1, 2));
  assert(late.overlaps(1u << 23, 1));
  late.reset();
  assert(!late.overlaps(0, 8192) && !late.overlaps(1u << 23, 1));
  assert(late.overlaps((512u << 20) - 1, 2));
  FrameReads reads;
  assert(reads.mark(limit, 1) && reads.mark(limit - 8, 9));
  assert(reads.mark(0xffffffff, 0xffffffff) && reads.mark(1, 0));
  assert(!reads.mark(limit - 1, 1) && reads.mark(limit - 256, 1));
  assert(!reads.mark(0, 1) && reads.mark(255, 1));
  assert(!reads.mark(256, 256));
  assert(!reads.mark(16383, 2) && reads.mark(16384, 1));
  assert(reads.mark(0, limit) && reads.mark(400u << 20, 1024));
  reads.reset();
  assert(!reads.mark(0, limit) && reads.mark(0, limit));
  reads.reset();
  assert(!reads.mark((512u << 10) - 1, 2) && reads.mark(512u << 10, 1));
  reads.reset();
  assert(!reads.mark(512u << 10, 1) && !reads.mark((512u << 10) - 1, 1));

  // An overlap at the start of a range must not hide its previously
  // untouched tail. Check exact word boundaries against a byte-per-block map.
  std::mt19937 rng(9);
  std::vector<uint8_t> used(limit / 256);
  for (unsigned frame = 0; frame < 10; ++frame) {
    reads.reset();
    std::fill(used.begin(), used.end(), 0);
    for (unsigned i = 0; i < 5000; ++i) {
      uint32_t start = rng() % limit;
      uint32_t size = std::min<uint32_t>(limit - start, 1 + rng() % 131072);
      bool prior = false;
      for (uint32_t block = start / 256; block <= (start + size - 1) / 256; ++block) {
        prior |= used[block];
        used[block] = 1;
      }
      assert(reads.overlaps(start, size) == prior);
      assert(reads.mark(start, size) == prior);
      assert(reads.overlaps(start, size));
    }
  }
  std::puts("Frame retirement, batched readbacks, 131072 instance states, 4096 bindings, queued snapshots and 50000 ranges passed");
}
