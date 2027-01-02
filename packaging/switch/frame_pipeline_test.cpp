#include "frame_pipeline.h"
#include "finish_schedule.h"
#include "register_blocks.h"
#include "draw_batch.h"
#include "frame_bindings.h"
#include "block_tiles.h"
#include "pipeline_hints.h"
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
#include <cmath>
#include <cstdio>
#include <limits>
#include <random>
#include <unordered_map>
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
  // Exercise a producer parked on Swap and intervening shorter drains.
  for (uint64_t base : {0ull, 0x1ffffffffull}) {
    for (unsigned request = 1; request <= 97; ++request) {
      uint64_t published = base;
      unsigned updates = 0;
      for (unsigned i = 1; i <= 97; ++i) {
        const uint64_t through = base + i;
        const uint64_t target = i <= request ? base + request : UINT64_MAX;
        const bool draw = i != 97;
        if (!draw && published < through - 1) published = through - 1;
        if (ng2::nx::publishDraws(through, through - published, target, draw, i == 97)) {
          published = through;
          ++updates;
        }
        if (i >= request) assert(published >= base + request);
        assert(published <= through && through - published < 16);
      }
      assert(published == base + 97 && updates <= 8);
    }
  }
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
      for (unsigned i = 0; i <= round % 37; ++i) {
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
  {
    // No relocation of a pass worth of ordinary batches, including
    // across wrap. Test overflow separately with outstanding swaps.
    ng2::nx::DrawMailbox mailbox;
    std::array<const uint8_t*, 64> addresses{};
    for (unsigned round = 0; round != 4; ++round) {
      unsigned batches = round == 0 ? 42 : 64;
      for (unsigned i = 0; i < batches; ++i) {
        auto* data = local.allocate(24000);
        addresses[i] = data;
        std::memset(data, i, 24000);
        mailbox.push(local);
        assert(local.empty());
      }
      for (unsigned i = 0; i < batches; ++i) {
        mailbox.take(worker);
        assert(worker.data() == addresses[i] && worker.size() == 24000);
        assert(worker.data()[0] == i && worker.data()[23999] == i);
      }
      assert(mailbox.empty());
    }
    for (unsigned round = 0; round != 3; ++round) {
      for (unsigned i = 0; i < 79; ++i) {
        std::memset(local.allocate(68000), i, 68000);
        mailbox.push(local);
      }
      unsigned seen = 0;
      while (!mailbox.empty()) {
        mailbox.take(worker);
        assert(worker.size() % 68000 == 0);
        for (size_t i = 0; i < worker.size(); i += 68000) {
          assert(worker.data()[i] == seen && worker.data()[i + 67999] == seen);
          ++seen;
        }
      }
      assert(seen == 79);
    }
    unsigned large = 0;
    for (unsigned i = 0; i != 64; ++i) {
      local.append(&i, sizeof(i));
      mailbox.push(local);
      large += local.reserved() > 65536;
    }
    assert(large <= 12);
    while (!mailbox.empty()) mailbox.take(worker);
    local.clear();
    worker.clear();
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
    if (i & 1) {
      emit(12);
      for (unsigned j = random() % 24; j; --j) emit(68);
    } else {
      constexpr size_t limit = 12 + 182 * 68;
      const size_t bytes = 12 + (i % 8 == 0 ? 182 : i % 8 == 2 ? 0 : random() % 182) * 68;
      auto* record = local.prepare(limit);
      assert(local.size() == start);
      std::memcpy(record, payload.data(), bytes);
      local.commit(bytes);
      reference.insert(reference.end(), payload.data(), payload.data() + bytes);
      assert(local.size() == start + bytes);
    }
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
  // The lit strip tests its radius before evaluating (a*s + b*sqrt(s)) + c.
  // Compare the guarded reciprocal to the original tiny-product rules.
  for (float a : {0x1p-16f, .05f, .11f, .5f, 1.f, 0x1p16f}) {
    for (float c : {0x1p-16f, .625f, 1.f, 0x1p16f}) {
      float b = -std::sqrt(2.f * a * c);
      for (float k : {b, std::nextafter(b, 0.f), std::nextafter(b, -INFINITY), -.22f, -.09f, -0x1p-16f}) {
        const uint32_t att[]{std::bit_cast<uint32_t>(a), std::bit_cast<uint32_t>(k), std::bit_cast<uint32_t>(c)};
        const bool safe = std::abs(k) >= 0x1p-16f && std::abs(k) <= 0x1p16f &&
                          double(k) * k <= 2.0 * a * c;
        assert(L::safeCurve(att) == safe);
        if (!safe) continue;
        for (float sq : {0.f, std::numeric_limits<float>::denorm_min(), std::nextafter(0x1p-126f, 0.f),
                         0x1p-126f, 1.e-12f, .5f, 1.f, 0x1p31f, std::nextafter(0x1p32f, 0.f)}) {
          const float linear = k * std::sqrt(sq);
          const float original = ((sq < 0x1p-126f ? 0.f : a * sq) + linear) + c;
          const float actual = (a * sq + linear) + c;
          assert(actual == original && actual > 0x1p-18f && std::isnormal(1.f / actual));
        }
      }
    }
  }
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

static void CheckMeshLights() {
  using L = DirectionalLight;
  uint32_t r[108*4]{};
  for (int i : {67,71,72,73,75,76,77})
    std::fill_n(r + 4*i, 3, 0x3f800000);
  r[67*4 + 3] = 0x40000000;
  for (auto v : {0u, 0x7fc00000u, 0xff800000u, 1u}) {
    r[74*4] = r[78*4] = v;
    assert(!L::eligible(r, true, false, true));
    assert(L::eligible(r, true, false, true, true));
    for (int row : {67,71,72,73,75,76,77}) {
      r[4*row] = v;
      assert(!L::scalar(r, true, false, true, true));
      assert(!L::eligible(r, true, false, true, true));
      r[4*row] = 0x3f800000;
    }
    r[67*4+3] = v;
    assert(!L::eligible(r, true, false, true, true));
    r[67*4+3] = 0x40000000;
  }
  auto word = [](float v){return std::bit_cast<uint32_t>(v);};
  // The planar shader omits only the product with the fourth Z lane.
  // Every other direction, color, power and W is still validated.
  for (int i : {74, 78}) std::fill_n(r + 4*i, 3, word(1.f));
  for (auto z : {0u, 0x80000000u, 1u, 0x807fffffu, 0x00800000u, 0x80000001u,
                 0x7f800000u, 0x7fc00000u, 0x3f000000u}) {
    r[74*4+2] = z;
    const bool tiny = !(z & 0x7f800000u);
    assert(L::eligible<true>(r, true, false, true) == tiny);
    assert(L::scalar<true>(r, true, false, true) == tiny);
    assert(!L::eligible<true>(r, true, false, true, true));
    assert(!L::scalar<true>(r, true, false, true, true));
    assert(!L::eligible<true>(r, true, true, true));
    assert(!L::eligible<true>(r, false, false, true));
    if (!tiny) continue;
    assert(!L::eligible(r, true, false, true));
    for (int i : {67,71,72,73,74,75,76,77,78}) for (int j=0;j<4;++j) {
      if (i>=75 && j==3) continue;
      auto& lane = r[i*4+j];
      const auto original = lane;
      lane = 0x7fc00001u;
      assert(!L::eligible<true>(r, true, false, true));
      assert(!L::scalar<true>(r, true, false, true));
      lane = original;
    }
  }
  for (unsigned i = 0; i < 4; ++i) {
    auto* a = r + (104+i)*4;
    std::fill_n(r + (96+i)*4, 4, word(1.f));
    a[0] = word(.5f);
    a[2] = word(1.f);
    for (unsigned b : {word(-1.f), word(-1.f)+1, word(-1.f)-1, 0x80000000u,
                       0x80000001u, 0xff800000u, 0xffc00001u, word(-0x1p-16f)}) {
      a[1] = b;
      assert(!L::points(r, 1u << i).bounded);
      auto state = L::points(r, 1u << i, true);
      assert(state.bounded == (b >= word(-0x1p-16f) && b <= word(-1.f)));
    }
  }
  assert(L::points(r, 15, true).bounded && !L::points(r, 15, true).quadratic);
  r[106*4+1] = word(-2.f);
  assert(!L::points(r, 15, true).bounded && L::points(r, 11, true).bounded);
  float values[16]{-210,50,6000,.35f,1.f/260,1.f/5950,0,0,.28f,.3f,.26f,1,.24f,.22f,.2f,1};
  auto* fog = r + 43*4;
  std::memcpy(fog, values, sizeof(values));
  assert(!InstanceFog::ramps(fog) && InstanceFog::ramps(fog, true));
  using Ramp = InstanceFog::Particle;
  assert(InstanceFog::particle(nullptr, false, true) == Ramp::generic);
  assert(InstanceFog::particle(fog, false, true) == Ramp::colored);
  assert(InstanceFog::particle(fog, false, false) == Ramp::generic);
  assert(InstanceFog::particle(fog, true, true) == Ramp::simple);
  for (unsigned i : {8,9,10,12,13,14}) {
    const auto keep = fog[i];
    for (auto bad : {0x7f800000u, 0xff800000u, 0x7fc01234u, 1u, word(-.25f),
                     0x80000000u, 0x377fffffu, 0x47800001u}) {
      fog[i] = bad;
      assert(!InstanceFog::ramps(fog, true));
      assert(InstanceFog::particle(fog, false, true) == Ramp::generic);
      assert(InstanceFog::particle(fog, true, true) == Ramp::simple);
    }
    fog[i] = keep;
  }
  fog[12] = fog[13] = 0;
  assert(InstanceFog::particle(fog, false, true) == Ramp::colored);
  fog[14] = 0;
  for (bool allow : {false, true}) assert(InstanceFog::particle(fog, false, allow) == Ramp::simple);
  fog[14] = 0x37800000u;
  fog[10] = 0x47800000u;
  assert(InstanceFog::particle(fog, false, true) == Ramp::colored);
  fog[0] = word(-0.5f);
  for (bool fade : {false, true}) assert(InstanceFog::particle(fog, fade, true) == Ramp::generic);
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
  {
    using V = BoundedView;
    for (auto vs : {V::detail, V::normal, V::dual, uint64_t(0)}) {
      for (auto ps : {0xea0d6bca49ac35f4ULL, 0xf7bec68d4b861b81ULL, 0x6b73ef334f5b4ae3ULL,
                      0x6a0b41f22f54ebfdULL, 0ULL}) {
        const bool allowed = vs == V::detail ? (ps >> 48 == 0xea0d || ps >> 48 == 0xf7be) :
                             vs == V::normal && (ps >> 48 == 0x6b73 || ps >> 48 == 0x6a0b);
        for (unsigned group = 0; group < 4; ++group)
          for (unsigned lights = 0; lights < 32; ++lights)
            for (unsigned excluded = 0; excluded < 32; ++excluded) {
              const unsigned mask = V::inactivePoints(vs, ps, group, lights, excluded);
              unsigned bits = 0;
              if (allowed && lights < 16 && !(excluded & ~lights)) {
                if (group == 1) bits = excluded & 3;
                if (group == 2) bits = excluded & 8;
              }
              assert(mask == bits);
              assert(!V::inactivePoints(vs ^ 1, ps, group, lights, excluded));
              assert(!V::inactivePoints(vs, ps ^ 1, group, lights, excluded));
            }
      }
    }
  }
  {
    using V = BoundedView;
    uint32_t regs[44 * 4]{};
    auto* fog = regs + 43*4;
    auto* eye = regs + 16*4;
    float lo[3]{}, hi[3]{};
    auto middle = [&] { return V::middleFog(regs, lo, hi); };
    for (unsigned signs = 0; signs < 4; ++signs) {
      float ndc[4] = {1, 1, signs & 1 ? -0.f : 0.f, signs & 2 ? -0.f : 0.f};
      assert(V::identityNdc(ndc));
      for (unsigned j = 0; j < 4; ++j) {
        const auto original = std::bit_cast<uint32_t>(ndc[j]);
        for (unsigned bit = 0; bit < 32; ++bit) {
          ndc[j] = std::bit_cast<float>(original ^ (1u << bit));
          assert(V::identityNdc(ndc) == (j >= 2 && bit == 31));
        }
        for (float x : {-1.f, 1.f / 960.f, -1.f / 540.f, 0.5f, 2.f}) {
          ndc[j] = x;
          assert(!V::identityNdc(ndc));
        }
        ndc[j] = std::bit_cast<float>(original);
      }
    }
    uint32_t scale[68*4]{};
    assert(!V::positiveSpecular(nullptr));
    uint32_t light[74*4]{};
    assert(!V::grayLighting(nullptr) && !V::grayLighting(light));
    for (unsigned i = 0; i < 3; ++i) light[68*4+i] = V::minMagnitude;
    for (unsigned i = 71*4; i < 74*4; ++i) light[i] = V::minMagnitude;
    assert(V::grayLighting(light));
    for (unsigned i = 71*4; i < 74*4; ++i) {
      for (uint32_t magnitude : {0u, V::minMagnitude-1, V::minMagnitude, V::maxMagnitude, V::maxMagnitude+1, 0x7f800000u, 0x7fffffffu})
        for (unsigned sign : {0u, 0x80000000u}) {
          light[i] = magnitude | sign;
          assert(V::grayLighting(light) == ((i & 3) == 3 || (magnitude >= V::minMagnitude && magnitude <= V::maxMagnitude)));
        }
      light[i] = V::minMagnitude;
    }
    for (uint32_t magnitude : {0u, V::minMagnitude-1, V::minMagnitude, V::maxMagnitude, V::maxMagnitude+1}) {
      for (unsigned i = 0; i < 3; ++i) light[68*4+i] = magnitude | 0x80000000u;
      assert(V::grayLighting(light) == (magnitude >= V::minMagnitude && magnitude <= V::maxMagnitude));
    }
    for (unsigned i = 0; i < 3; ++i) light[68*4+i] = 0;
    assert(!V::grayAmbient(nullptr));
    for (const auto a : {0u, 0x80000000u, 1u, 0x3f800000u, 0xbf800000u, 0x7f7fffffu,
                         0x7f800000u, 0xff800000u, 0x7fffffffu}) {
      for (const auto r : {68u, 69u}) {
        auto rgb = light + r*4;
        rgb[0] = rgb[1] = rgb[2] = a;
        rgb[3] = ~a;
        assert(V::grayAmbient(light) == ((a & 0x7fffffffu) < 0x7f800000u));
        for (unsigned j = 0; j < 3; ++j)
          for (unsigned k = 0; k < 32; ++k) {
            rgb[j] = a ^ (1u << k);
            assert(!V::grayAmbient(light));
            rgb[j] = a;
          }
        rgb[0] = rgb[1] = rgb[2] = 0;
      }
    }
    for (unsigned signs = 0; signs != 16; ++signs) {
      for (unsigned j = 0; j != 4; ++j)
        scale[67*4 + j] = 0x3f800000u | ((signs >> j) << 31);
      assert(V::positiveSpecular(scale) == !(signs & 7));
    }
    assert(!middle() && !V::middleFog(nullptr, lo, hi));
    fog[1] = std::bit_cast<uint32_t>(32.f);
    fog[2] = std::bit_cast<uint32_t>(512.f);
    for (unsigned i = 0; i < 3; ++i) {
      eye[i] = std::bit_cast<uint32_t>(8.f);
      lo[i] = 41; hi[i] = 250;
      assert(!middle());
      lo[i] = 42;
      assert(middle());
      hi[i] = 264;
      assert(!middle());
      lo[i] = -247; hi[i] = -26;
      assert(middle());
      hi[i] = -25;
      assert(!middle());
      hi[i] = -248;
      assert(!middle());
      hi[i] = -26;
      for (uint32_t word : {0x47800001u, 0x7f800000u, 0xff800000u, 0x7fc00000u}) {
        eye[i] = word;
        assert(!middle());
        eye[i] = 0;
        lo[i] = std::bit_cast<float>(word);
        assert(!middle());
      }
      lo[i] = hi[i] = 0;
    }
    // No axis clears 33 by itself. A nearest point at (24, 24, 0)
    // clears the near guard, but two opposite faces must never be
    // treated as positive separation when the camera is inside.
    lo[0] = 24; hi[0] = 48;
    lo[1] = -60; hi[1] = -24;
    assert(middle());
    hi[1] = -22;
    assert(!middle());
    lo[0] = -100; hi[0] = 100;
    lo[1] = -80; hi[1] = 80;
    assert(!middle());
    lo[2] = 33; hi[2] = 42;
    assert(!middle());
    lo[2] = 34;
    assert(middle());
    hi[2] = 256;
    assert(!middle());
    std::mt19937 gen(183);
    unsigned added = 0;
    for (unsigned test = 0; test < 65536; ++test) {
      const int exponent = int(gen() % 25) - 8;
      const auto mid = std::ldexp(1.f, exponent);
      const auto far = mid * 16.f;
      fog[1] = std::bit_cast<uint32_t>(mid);
      fog[2] = std::bit_cast<uint32_t>(far);
      bool original = true, axis = false;
      double nearSq = 0, farSq = 0;
      for (unsigned j = 0; j < 3; ++j) {
        const float eyePos = std::ldexp(float(int(gen() % 65535) - 32767), -int(gen()%15));
        eye[j] = std::bit_cast<uint32_t>(eyePos);
        const float delta = mid * float(int(gen()%257) - 128) / 128.f;
        const float length = mid * float(gen()%1024) / 128.f;
        lo[j] = eyePos + delta;
        hi[j] = lo[j] + length;
        if (gen() & 1u) { const float tmp = lo[j]; lo[j] = 2*eyePos - hi[j]; hi[j] = 2*eyePos - tmp; }
        const double a = double(lo[j]) - eyePos, b = double(eyePos) - hi[j];
        original &= lo[j] >= -65536 && hi[j] <= 65536 && lo[j] <= hi[j] &&
                    lo[j] - eyePos > -far*0.5f && eyePos - hi[j] > -far*0.5f;
        axis |= lo[j] - eyePos > mid*1.03125f || eyePos - hi[j] > mid*1.03125f;
        const double near = std::max(0.,std::max(a,b)), distant = std::max(-a,-b);
        nearSq += near*near;
        farSq += distant*distant;
      }
      const bool ok = middle();
      assert(!(original && axis) || ok);
      if (ok) {
        assert(nearSq > double(mid)*mid && farSq < double(far)*far);
        added += !axis;
      }
    }
    assert(added > 1000);
    for (unsigned j = 0; j < 3; ++j) { eye[j] = 0; lo[j] = hi[j] = 0; }
    fog[1] = std::bit_cast<uint32_t>(32.f);
    fog[2] = std::bit_cast<uint32_t>(512.f);
    lo[0] = hi[0] = 64;
    assert(middle());
    for (unsigned j : {1u, 2u}) {
      const auto keep = fog[j];
      for (auto x : {0u, 0x3b7fffffu, 0x4a800001u, 0x7f800000u, 0xff800000u, 0x7fc00000u}) {
        fog[j] = x;
        assert(!middle());
      }
      fog[j] = keep;
    }
    assert(!V::middleFog(regs, nullptr, hi) && !V::middleFog(regs, lo, nullptr));
  }
  {
    using V = BoundedView;
    uint32_t rows[69 * 4]{};
    for (auto vs : {V::detail, V::normal, V::dual}) {
      for (bool shadow : {false, true}) {
        assert(!V::projection(vs, nullptr, shadow) && !V::projection(0, rows, shadow));
        for (unsigned i = 0; i < 69*4; ++i) {
          const auto r = i / 4, lane = i % 4;
          const bool used = (r >= 21 && r <= 24) || (r >= 8 && r <= 11 && shadow && (vs == V::dual || lane < 3)) ||
                            (r == 68 && vs == V::detail && lane < 3);
          for (auto x : {0u, 1u, 0x277fffffu, 0x27800000u, 0x47800000u, 0x47800001u,
                         0x7f800000u, 0x7fc00000u}) {
            for (auto sign : {0u, 0x80000000u}) {
              rows[i] = x | sign;
              const bool ok = !used || (x ? x >= 0x27800000u && x <= 0x47800000u :
                  !sign || (r != 24 && r != 11 && r != 68));
              assert(V::scalarProjection(vs, rows, shadow) == ok && V::projection(vs, rows, shadow) == ok);
            }
          }
          rows[i] = 0;
        }
      }
    }
    auto* cam = rows + 16 * 4;
    cam[0] = 0x39800000u;
    cam[1] = 0xc7800000u;
    cam[2] = 0xb9800000u;
    cam[3] = 0x3f800000u;
    assert(!V::accepts(V::detail, nullptr) && !V::accepts(0, rows) && !V::accepts(V::dual, rows));
    for (auto vs : {V::detail, V::normal}) {
      assert(V::accepts(vs, rows));
      for (unsigned j = 0; j < 4; ++j) {
        const auto original = cam[j];
        for (auto x : {0u, 1u, 0x397fffffu, 0x47800001u, 0x7f800000u, 0x7fc12345u}) {
          cam[j] = x;
          assert(!V::accepts(vs, rows));
          cam[j] |= 0x80000000u;
          assert(!V::accepts(vs, rows));
        }
        cam[j] = original;
      }
      cam[3] += 1;
      assert(!V::accepts(vs, rows));
      cam[3] -= 1;
      for (unsigned row = 22; row <= 24; ++row) {
        auto& w = rows[4 * row + 3];
        w = 0xc7800000u;
        assert(V::accepts(vs, rows));
        ++w;
        assert(V::accepts(vs, rows) == (vs == V::normal));
        w = 0x7fc00001u;
        assert(V::accepts(vs, rows) == (vs == V::normal));
        w = 0;
      }
    }
  }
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
  constexpr uint64_t fallbackVS = 0xd03a50e8a124940eULL;
  static_assert(G::rawPalettePrefix(fallbackVS, 384u << 10, 0) == G::paletteBytes);
  static_assert(G::rawPalettePrefix(0x731438f38b9c283aULL, 65536, 1u << 31) == G::paletteBytes);
  static_assert(!G::rawPalettePrefix(fallbackVS, 65535, 0));
  static_assert(!G::rawPalettePrefix(fallbackVS, 384u << 10, 1u << 30));
  static_assert(!G::rawPalettePrefix(fallbackVS + 1, 384u << 10, 0));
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
  uint16_t minimum = 99;
  std::memset(src.data(), 0xff, 130);
  assert(IndexCache::convertStrip(converted + 1, src.data(), 65, &minimum) == 0 && minimum == 0);
  // Exercise either vector, the trailing half and the scalar tail with
  // the largest real index next to a restart. Include in-place conversion.
  for (unsigned length : {7u, 8u, 15u, 16u, 17u, 24u, 31u, 32u, 65u}) {
    for (unsigned at = 0; at < length; ++at) {
      auto* data = converted + 1;
      std::memset(data, 0xff, 2 * length);
      data[2 * at + 1] = 0xfe;
      assert(IndexCache::convertStrip(data, data, length, &minimum) == 0xfffe && minimum == 0xfffe);
      assert(data[2 * at] == 0xfe && data[2 * at + 1] == 0xff);
      const auto other = (at + 1) % length;
      data[2 * at] = 0xff;
      data[2 * at + 1] = 0xfe;
      data[2 * other] = data[2 * other + 1] = 0;
      assert(IndexCache::convertStrip(data, data, length, &minimum) == 0xfffe && minimum == 0);
    }
  }
  for (uint32_t stride : {20u, 24u, 28u, 32u, 36u, 44u, 48u}) {
    for (uint32_t n = 1; n <= 65; ++n) {
      for (uint32_t k = 0; k < n; ++k) {
        auto* indices = src.data() + 1;
        std::memset(indices, 0xff, n * 2);
        indices[2*k] = 1;
        indices[2*k+1] = 2;
        const auto maxIndex = IndexCache::convertStrip(converted + 1, indices, n, &minimum);
        assert(maxIndex == 258 && minimum == 258 && !converted[0] && !converted[131]);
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
  // Flip every byte, including unaligned devices and the unused gaps
  // between register ranges. Replaying a block must cover every live bit.
  for (unsigned shift = 0; shift < 16; ++shift) {
    std::array<uint8_t, 0x320f> current{}, previous{};
    auto* dev = current.data() + shift;
    auto* shadow = previous.data() + shift;
    unsigned changes = 0;
    auto copy = [&](unsigned off) {
      assert(!(off & 63u) && off >= 0x2780 && off < 0x2e80);
      std::memcpy(shadow + off, dev + off, 64);
      ++changes;
    };
    for (unsigned i = 0x2780; i < 0x2e80; ++i) {
      auto inside = [i](unsigned off, unsigned size) { return i - off < size; };
      const bool live = inside(0x2780, 32) || inside(0x28cc, 84) || inside(0x2934, 48) ||
                        inside(0x29b0, 4) || inside(0x29b8, 12) || inside(0x2a50, 16) ||
                        inside(11848, 4);
      dev[i] = uint8_t(1u << (i & 7));
      changes = 0;
      changedDrawRegisters(dev, shadow, copy);
      assert(changes <= 1 && (!live || shadow[i] == dev[i]));
      if ((i < 0x28c0 && i >= 0x2880) || inside(0x2e24, 4)) assert(!changes);
      changes = 0;
      changedDrawRegisters(dev, shadow, copy);
      assert(!changes);
      dev[i] = shadow[i] = 0;
    }
    // The last group includes both halves of the cross-block scissor.
    // Each omitted pointer is carried by a draw snapshot. The next
    // full scan must still detect any change to its original block.
    for (unsigned i = 0x3080; i < 0x31c0; ++i) {
      dev[i] = 1;
      auto delta = changedRegisters(dev + drawInputs, shadow + drawInputs);
      if (i < 0x30c0) {
        assert(delta == 0);
        assert(std::memcmp(dev + 0x3080, shadow + 0x3080, 64));
      } else {
        assert(delta == (1u << ((i - 0x30c0) / 64)));
      }
      dev[i] = 0;
    }
  }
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
  GpuTimeline timeline;
  assert(!timeline.observe(1, 10, 20));
  assert(timeline.observe(2, 25, 37) == 5);
  assert(timeline.observe(3, 37, 41) == 0);
  assert(!timeline.observe(5, 56, 60));
  assert(!timeline.observe(6, 58, 65));
  assert(timeline.observe(7, 70, 71) == 5);
  assert(!timeline.observe(8, 71, 70));
  assert(!timeline.observe(9, 90, 100));
  assert(!timeline.observe(10, 0, 103));
  assert(!timeline.observe(11, 110, 115));
  GpuStages stages{};
  assert(stages.mark(GpuPhase::Tone) == 2 && !stages.readback());
  assert(!stages.mark(GpuPhase::Tone) && !stages.probe(SceneKind::Mesh, 1));
  assert(stages.mark(GpuPhase::Readback) == 3 && stages.used == 4);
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
  for (uint64_t ps : std::array<uint64_t, 5>{0x3fbfe20cd1cca7f5ULL,0x6f7368cce12b52a9ULL,
                                              0x8c68b792aaddd9f8ULL,0xc7f64b7edffa560eULL,5}) {
    uint32_t b = UINT32_MAX, e = UINT32_MAX, next = UINT32_MAX, other = UINT32_MAX;
    assert(stages.effect(ps, 1, 2, 100, false, nullptr, b, e) && e == b + 1);
    assert(!stages.effect(ps, 1, 2, 100, true, &e, next, other));
    assert(stages.effect(ps, 1, 2, 100, false, &e, next, other));
    assert(next == UINT32_MAX && other == b + 1 && e == UINT32_MAX);
    assert(stages.coverage[b] == GpuStages::kind(ps) + 1 && stages.coverage[other] == stages.coverage[b]);
    assert(!stages.effect(ps, 1, 3, 100, false, &other, next, e));
    assert(!stages.effect(ps, 1, 2, 100, false, nullptr, next, e));
    auto& fx = stages.fx[GpuStages::kind(ps)];
    assert(fx.draws == 3 && fx.commands == 2 && fx.count == 4 && fx.scissorPixels == 300);
  }
  // Passes were inserted in reverse wire order, after list start and end.
  constexpr auto readIndex = 1 + unsigned(GpuPhase::Count) - unsigned(GpuPhase::Readback);
  assert(stages.used == GpuStages::capacity && stages.readback() == readIndex);
  uint32_t prior[GpuStages::classes]{100, 11, 0, 9};
  for (uint32_t frame = 0; frame < 4096; ++frame) {
    stages = {};
    stages.rotate(frame, prior);
    assert(!stages.probe(SceneKind::Count, 17));
    for (unsigned i = 0; i < GpuStages::classes; ++i) {
      const auto& d = stages.draws[i];
      assert(d.pick < std::max(prior[i], 1u));
      for (unsigned j = 0; j < prior[i]; ++j)
        assert(bool(stages.probe(SceneKind(i), 8)) == (stages.sample && j == d.pick));
    }
    assert(stages.used == (frame % 4 ? 2 : 8));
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
      {rect, 0x9fca50359d3f1717ULL, 1280, 720, 20, 0x10001, false, false},
      {blur, 0x9fcccc0c66a30bc3ULL, 240, 135, 20, 0x60006, false, true},
      {blur, 0x9fcccc0c66a30bc3ULL, 240, 540, 20, 0x60006, false, true},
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
    assert(area.exchange(0, p.red, !p.red));
    assert(area.exchange(0) == (p.w == 1280 && p.h == 720));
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
  CopyOrder order;
  auto firstCopy = order.record(0);
  auto secondCopy = order.record(0);
  assert(!order.graphicsOnly(0, firstCopy) && order.graphicsOnly(0, secondCopy));
  assert(!order.graphicsOnly(0, 0) && !order.graphicsOnly(0, order.record(0)));
  assert(!order.graphicsOnly(1, firstCopy));
  auto next = order.record(1);
  assert(!order.graphicsOnly(1, next) && order.graphicsOnly(1, next));
  auto later = order.record(1);
  order.full(0);
  assert(!order.graphicsOnly(1, later));
  later = order.record(1);
  order.full(1);
  assert(order.graphicsOnly(1, later) && !order.graphicsOnly(1, order.record(1)));
  assert(!order.graphicsOnly(2, later));
  ImageOrder images;
  assert(!images.covered(0));
  images.begin();
  const auto a0 = images.write(), b0 = images.write();
  assert(!images.covered(a0));
  images.invalidate();
  const auto rewrote = images.write();
  assert(images.covered(a0) && images.covered(b0) && !images.covered(rewrote));
  // The first image's transition was omitted. It cannot cover the rewrite.
  assert(images.covered(a0) && !images.covered(rewrote));
  images.invalidate();
  assert(images.covered(rewrote));
  images.begin();
  images.invalidate();
  assert(!images.covered(a0) && !images.covered(rewrote));
  std::array<uint64_t, 29> tickets{}, lastWrite{};
  std::mt19937 schedule(4161);
  uint64_t firstOp = 1, flushed = 0;
  for (uint64_t op = 1; op <= 150000; ++op) {
    const auto id = schedule() % tickets.size();
    if (schedule() % 79 == 0) {
      images.begin();
      firstOp = op;
    } else if (schedule() & 1) {
      tickets[id] = images.write();
      lastWrite[id] = op;
    } else {
      bool safe = lastWrite[id] >= firstOp && lastWrite[id] < flushed;
      assert(images.covered(tickets[id]) == safe);
      if (!safe) {
        images.invalidate();
        flushed = op;
      }
    }
  }
  full = {960,540,960,540,0,0,960,540,0,0};
  assert(full.exchange(0, false, true) && !full.exchange(0, true, false));
  full.left = 1;
  assert(!full.exchange(0, false, true));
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

static void CheckFocusRamp() {
  auto bits = [](float v) { return std::bit_cast<uint32_t>(v); };
  uint32_t reg[31 * 4]{};
  const ShadowRegisters params{reg, FocusPixel::mask};
  const unsigned guarded[] = {108, 109, 110, 111, 116, 117, 119, 121, 122};
  for (auto i : guarded) reg[i] = bits(1.f);
  assert(FocusPixel::eligible(params) && !FocusPixel::eligible({}));
  {
    FocusHistory history;
    assert(!history.wanted(0));
    history.restored(12);
    assert(!history.wanted(12) && history.wanted(13) && !history.wanted(14));
    history.failed = true;
    assert(!history.wanted(13));
    for (unsigned mask = 0; mask < 4096; ++mask) {
      ResolveRegion area{1280u - (mask & 1), 720u + ((mask >> 1) & 1),
                         1280u + ((mask >> 2) & 1), 720u - ((mask >> 3) & 1),
                         int((mask >> 4) & 1), int((mask >> 5) & 1),
                         1280 - int((mask >> 6) & 1), 720 - int((mask >> 7) & 1),
                         (mask >> 8) & 1, (mask >> 9) & 1};
      for (unsigned flags : {0u, 1u, 4u, 0x12u, 0x100u, 0x200u})
        assert(FocusHistory::eligible(area, flags | ((mask >> 10) & 1), !(mask & 2048)) ==
               (!mask && !flags));
    }
  }
  for (auto i : guarded) {
    assert(!FocusPixel::eligible({reg, FocusPixel::mask ^ (1u << (i/4))}));
    for (auto bad : {0u, 0x80000000u, 0x377fffffu, 0x49800001u, 0x7f800000u, 0x7fc00000u, 0xbf800000u}) {
      reg[i] = bad;
      assert(!FocusPixel::eligible(params));
    }
    reg[i] = bits(1.f);
  }
  for (auto i : {116, 117, 121}) {
    ++reg[i];
    assert(!FocusPixel::eligible(params));
    --reg[i];
  }
  const auto mulz = [](float a, float b) {
    return std::abs(a) < 0x1p-126f || std::abs(b) < 0x1p-126f ? 0.f : a*b;
  };
  // Independent guest formula, including the opposite swizzles of the
  // two ramps. Exercise both sides of each cutoff and exceptional inputs.
  std::mt19937 random(157);
  auto sample = [&](uint32_t high) {
    return std::bit_cast<float>(std::uniform_int_distribution<uint32_t>(0x37800000u, high)(random));
  };
  for (int i = 0; i < 12000; ++i) {
    float a = sample(0x49800000u), b = sample(0x49800000u);
    if (a > b) std::swap(a, b);
    if (!(i % 8)) b = a;
    const float x = sample(0x3f800000u), y = sample(0x3f800000u);
    const float z = sample(0x49800000u), w = sample(0x49800000u);
    const float inf = std::numeric_limits<float>::infinity();
    for (float d : {std::nextafter(a, 0.f), a, std::nextafter(a, inf), std::nextafter(b, 0.f), b,
                    std::nextafter(b, inf), std::bit_cast<float>(uint32_t(random())),
                    0.f, -inf, inf, std::numeric_limits<float>::quiet_NaN()}) {
      const float far = std::fmin(std::fmax(mulz(mulz(-b - -d, y), w), 0.f), y);
      const float near = std::fmin(std::fmax(mulz(mulz(a - d, x), z), 0.f), x);
      const float old = a > d ? near : b > d ? 0.f : far;
      const float span = a > d ? a - d : -b - -d, cap = a > d ? x : y;
      const float weight = span > 0.f ? std::fmin((span * cap) * (a > d ? z : w), cap) : 0.f;
      assert(bits(old) == bits(weight));
      const float amount = (span * cap) * (a > d ? z : w);
      const float limit = amount < cap ? amount : cap;
      assert(bits(weight) == bits(span > 0.f ? limit : 0.f));
      assert(!(span > 0.f) || (limit >= 0x1p-72f && limit <= 1.f));

      // The mirror variant has two unblended RGBA8 targets. Any change
      // before conversion must remain strictly inside the zero bin.
      auto checkChannel = [&](float sharp, float blur) {
        const float delta = blur - sharp;
        const float ref = mulz(delta, old) + sharp;
        const float fast = (span > 0.f ? delta * limit : 0.f) + sharp;
        if (bits(ref) != bits(fast) && !(std::isnan(ref) && std::isnan(fast))) {
          assert(std::abs(ref) < 0x1p-99f && std::abs(fast) < 0x1p-99f);
        }
      };
      checkChannel(std::bit_cast<float>(uint32_t(random())), std::bit_cast<float>(uint32_t(random())));
      checkChannel(0.f, std::bit_cast<float>(0x007fffffu));
      checkChannel(-0x1p-126f, -std::bit_cast<float>(0x007fffffu));
      checkChannel(0.5f, std::nextafter(0.5f, 1.f));
      checkChannel(1.f, 0.f);
      checkChannel(0.f, inf);
    }
  }
  // A flushed subnormal reciprocal and an ordinary product select the
  // same camera side and round to the same difference, even at the limits.
  for (const float center : {0x1p-16f, 1.f, 0x1p20f})
    for (const float scale : {0x1p-16f, 1.f, 0x1p20f})
      for (const uint32_t sub : {0u, 1u, 0x00400000u, 0x007fffffu})
        for (const uint32_t sign : {0u, 0x80000000u}) {
          const float r = std::bit_cast<float>(sub | sign);
          assert(center > scale * r && bits(center - scale * r) == bits(center - mulz(scale, r)));
        }
}

static void CheckMaterialPixel() {
  CheckFocusRamp();
  uint32_t registers[69 * 4]{};
  assert(!GeometryVertex::dualColor(8, nullptr));
  for (unsigned f = 0; f < 16; ++f)
    assert(GeometryVertex::dualColor(f, registers) == ((f & 12) == 8));
  for (unsigned i : {264u, 265u, 266u, 267u, 275u}) {
    for (auto word : {0u, 0x37800000u, 0x3f800000u, 0x40000000u, 0x47800000u}) {
      registers[i] = word;
      assert(GeometryVertex::dualColor(8, registers));
    }
    for (auto word : {1u, 0x377fffffu, 0x47800001u, 0x80000000u, 0xbf800000u, 0x7f800000u, 0x7fc00000u}) {
      registers[i] = word;
      assert(!GeometryVertex::dualColor(8, registers));
    }
    registers[i] = 0x3f800000u;
  }
  for (unsigned flags = 0; flags < 256; ++flags) {
    for (const auto ps : {0xf7bec68d4b861b81ULL, 0x855d739ccff31104ULL}) {
      assert(MaterialPixel::equalMoments(ps, flags) == ((flags & 3) == 1));
      assert(!MaterialPixel::equalMoments(ps ^ 1, flags));
    }
    assert(!MaterialPixel::equalMoments(0x6a0b41f22f54ebfdULL, flags));
  }
  static_assert(MaterialPixel::unormSlot(0x45fbd24ec456f394ULL) == 0);
  static_assert(MaterialPixel::unormSlot(0xea0d6bca49ac35f4ULL) == 1);
  static_assert(MaterialPixel::unormProgram(0xea0d6bca49ac35f4ULL) == MaterialPixel::cityDetail);
  static_assert(MaterialPixel::unormSlot(0xf4ed35005ad35885ULL) == 1);
  static_assert(MaterialPixel::unormSlot(0xeebd67da77be6625ULL) == 1);
  constexpr uint64_t stripSpecVS = 0x17e9f45522919327ULL, stripSpecPS = 0x483048e829ed8aedULL;
  static_assert(MaterialPixel::specularPair(stripSpecVS, stripSpecPS));
  static_assert(MaterialPixel::unormProgram(stripSpecPS) == MaterialPixel::unormCount);
  for (unsigned bit = 0; bit < 64; ++bit) {
    const auto mask = uint64_t(1) << bit;
    assert(!MaterialPixel::specularPair(stripSpecVS ^ mask, stripSpecPS));
    assert(!MaterialPixel::specularPair(stripSpecVS, stripSpecPS ^ mask));
  }
  for (unsigned f = 0; f < 2048; ++f) {
    const bool ok = (f & 1) && !(f & 2) && !(f & 512) && !(f & 1024);
    assert(MaterialPixel::specularFlags(f) == ok);
    assert(MaterialPixel::specularFlags(f | 0xfffff800u) == ok);
  }
  static_assert(MaterialPixel::dualDetail(MaterialPixel::unormProgram(0xf4ed35005ad35885ULL)));
  static_assert(MaterialPixel::dualDetail(MaterialPixel::unormProgram(0xeebd67da77be6625ULL)));
  for (unsigned i = 0; i <= MaterialPixel::unormCount; ++i)
    assert(MaterialPixel::dualDetail(i) == (i == 1 || i == MaterialPixel::cutoutDetail));
  for (unsigned i = 0; i < 64; ++i) {
    const auto mask = uint64_t(1) << i;
    assert(!MaterialPixel::dualDetail(MaterialPixel::unormProgram(0xeebd67da77be6625ULL ^ mask)));
  }
  static_assert(MaterialPixel::unormSlot(0x855d739ccff31104ULL) == 1);
  static_assert(MaterialPixel::unormSlot(0xf7bec68d4b861b81ULL) == 1);
  static_assert(MaterialPixel::unormSlot(InstanceVertex::pixel) == 0);
  static_assert(MaterialPixel::unormSlot(0x6b73ef334f5b4ae3ULL) == 0);
  static_assert(MaterialPixel::unormProgram(0x6b73ef334f5b4ae3ULL) == 7);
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
  static_assert(MaterialPixel::intactNormal(skinVS, skinPS) == 13);
  static_assert(MaterialPixel::intactNormal(specVS, specPS) == 14);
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
    assert(MaterialPixel::normalProgram(i) == (i == 8 || i == 9 || i == 10));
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
  // Preserve both mulz masks when a bounded detail sample is between
  // an unrestricted base and lighting. Include signed zeros, the normal
  // boundary, overflow and invalid products such as zero times infinity.
  {
    constexpr uint32_t cases[] = {0, 1, 0x007fffff, 0x00800000, 0x3f800000, 0x7f7fffff,
                                 0x7f800000, 0x7fc00000, 0x80000000, 0x807fffff, 0x80800000,
                                 0xbf800000, 0xff7fffff, 0xff800000};
    auto tiny = [](float f) { return !(std::bit_cast<uint32_t>(f) & 0x7f800000); };
    auto mulz = [&](float a, float b) { return tiny(a) || tiny(b) ? 0.f : a*b; };
    for (auto a : cases) for (auto b : cases) for (unsigned i = 0; i <= 256; ++i) {
      float detail = i == 256 ? std::bit_cast<float>(0x007fffffu) : float(i) / 255.f;
      const auto base = std::bit_cast<float>(a), light = std::bit_cast<float>(b);
      float reference = mulz(mulz(base, detail), light);
      float product = base * detail;
      float result = tiny(detail) || tiny(product) || tiny(light) ? 0.f : product * light;
      assert((reference != reference && result != result) ||
             std::bit_cast<uint32_t>(reference) == std::bit_cast<uint32_t>(result));
    }
  }
  // A flushed detail sample multiplied by a finite doubled base
  // always trips the product check. Keep the secondary light mask.
  // Model both sides with the same FMUL.FTZ rounding mode.
  {
    auto tiny = [](float v) { return !(std::bit_cast<uint32_t>(v) & 0x7f800000u); };
    auto flush = [&](float v) { return tiny(v) ? std::copysign(0.0f, v) : v; };
    auto multiply = [&](float a, float b) { return flush(flush(a) * flush(b)); };
    constexpr unsigned lights[] = {0, 1, 0x007fffff, 0x00800000, 0x3f800000, 0x7f7fffff,
                                   0x7f800000, 0x7fc00000, 0x80000000, 0x807fffff, 0x80800000,
                                   0xbf800000, 0xff7fffff, 0xff800000};
    // A decoded UNORM normal is finite. Preserve the Xenos mask on
    // that input for a non-finite view or light, and compare both dot
    // consumers bit for bit, including negative zero and cancellation.
    auto normalDot = [&](const float n[3], const float v[3]) {
      float old[3], fast[3];
      for (unsigned i = 0; i < 3; ++i) {
        const auto p = multiply(n[i], v[i]);
        old[i] = tiny(n[i]) || tiny(v[i]) ? 0.f : p;
        fast[i] = tiny(n[i]) ? 0.f : p;
      }
      auto dot = [](const float x[3]) { return (x[2] + x[0]) + x[1]; };
      auto reflected = [&](float x) { return tiny(x) ? 0.f : x + x; };
      auto diffuse = [](float x) { return x >= std::numeric_limits<float>::min() ? x : 0.f; };
      auto equal = [](float a, float b) {
        return (std::isnan(a) && std::isnan(b)) || std::bit_cast<uint32_t>(a) == std::bit_cast<uint32_t>(b);
      };
      assert(equal(reflected(dot(old)), reflected(dot(fast))));
      assert(equal(diffuse(dot(old)), diffuse(dot(fast))));
    };
    constexpr float normals[] = {0.f, -0.f, -1.f, 1.f, 0x1p-25f, -0x1p-25f, 0.5f};
    for (auto a : lights) for (auto b : lights) for (auto c : lights) {
      const float v[] = {std::bit_cast<float>(a), std::bit_cast<float>(b), std::bit_cast<float>(c)};
      for (float x : normals) for (float y : normals) for (float z : normals) {
        const float n[] = {x, y, z};
        normalDot(n, v);
      }
    }
    std::mt19937 rng(0x235);
    for (unsigned i = 0; i < 65536; ++i) {
      float n[3], v[3];
      for (unsigned k = 0; k < 3; ++k) {
        n[k] = float(rng() & 65535) / 32768.f - 1.f;
        v[k] = std::bit_cast<float>(uint32_t(rng()));
      }
      normalDot(n, v);
    }
    // Distortion keeps the second mulz and its tiny-input test. Compare
    // the old minimum-number semantics including signed zeros and NaNs.
    auto mulz = [&](float a, float b) { return tiny(a) || tiny(b) ? 0.f : multiply(a, b); };
    auto distortion = [&](uint32_t raw, uint32_t alpha) {
      const float x = std::bit_cast<float>(raw), a = std::bit_cast<float>(alpha);
      // The original GLSL selects 1 explicitly on either kind of NaN.
      // std::fmin alone can quiet and propagate a signaling NaN.
      const float edge = std::isnan(x) ? 1.f : std::fmin(std::fabs(x), 1.f);
      assert(std::bit_cast<uint32_t>(edge) == std::min(raw & 0x7fffffffu, 0x3f800000u));
      const float old = mulz(mulz(.1f, x), a), fast = mulz(multiply(.1f, x), a);
      assert((std::isnan(old) && std::isnan(fast)) ||
             std::bit_cast<uint32_t>(old) == std::bit_cast<uint32_t>(fast));
    };
    for (auto x : lights) for (auto a : lights) distortion(x, a);
    for (uint32_t i = 0; i < 65536; ++i) distortion(i * 2654435761u, i * 2246822519u);
    auto unit = [](unsigned i) {
      constexpr unsigned edge[] = {1, 0x007fffff, 0x00800000, 0x00800001, 0x3f7fffff, 0x80000000};
      return i < 256 ? float(i) / 255.f : std::bit_cast<float>(edge[i - 256]);
    };
    for (unsigned i = 0; i < 262; ++i) for (unsigned j = 0; j < 262; ++j) {
      const float base = unit(i) + unit(i), detail = unit(j);
      const float product = multiply(base, detail);
      assert(std::isfinite(product));
      for (auto bits : lights) {
        const float light = std::bit_cast<float>(bits);
        const float lit = multiply(product, light);
        const float old = tiny(detail) || tiny(light) || tiny(product) ? 0.f : lit;
        const float fast = tiny(light) || tiny(product) ? 0.f : lit;
        assert(std::bit_cast<uint32_t>(old) == std::bit_cast<uint32_t>(fast));
        // The shadowed variants have one more multiply. An invalid
        // light times a zero product can yield NaN, so both product
        // tests must survive. Compare the sign of every zero as well.
        for (auto word : lights) {
          const float shadow = std::bit_cast<float>(word);
          const float before = mulz(old, shadow);
          const float after = tiny(product) || tiny(lit) || tiny(shadow) ? 0.f : multiply(lit, shadow);
          assert((std::isnan(before) && std::isnan(after)) ||
                 std::bit_cast<uint32_t>(before) == std::bit_cast<uint32_t>(after));
        }
      }
    }
    // Both preconditions matter. Dropping either permits a nonzero
    // or unordered raw product for a masked detail channel.
    assert(!tiny(2.f * std::bit_cast<float>(0x007fffffu)));
    assert(std::isnan(multiply(std::bit_cast<float>(0x7f800000u), 0.f)));
    // Compare surviving opacity bit for bit. A rejected lane can have
    // either signed zero or NaN, including a flushed value times infinity.
    for (auto in : lights) for (auto tint : lights) for (auto fog : lights) {
      const auto x = std::bit_cast<float>(in), y = std::bit_cast<float>(tint);
      const auto w = std::bit_cast<float>(fog);
      const auto product = multiply(x, y);
      const auto a = tiny(x) || tiny(y) ? 0.f : product;
      const auto old = (tiny(a) || tiny(w) ? 0.f : multiply(-a, w)) + a;
      const auto fast = (tiny(w) ? 0.f : multiply(-product, w)) + product;
      for (auto ref : lights) {
        if (!AlphaGreater::reference(0x8c68b792aaddd9f8ULL, ref)) continue;
        const auto limit = std::bit_cast<float>(ref);
        const float plain = std::bit_cast<uint32_t>(a) == 0x80000000u ? 0.f : a;
        assert((plain > limit) == (product > limit));
        if (plain > limit) assert(std::bit_cast<uint32_t>(plain) == std::bit_cast<uint32_t>(product));
        assert((a > limit) == (product > limit));
        if (a > limit) assert(std::bit_cast<uint32_t>(a) == std::bit_cast<uint32_t>(product));
        assert((old > limit) == (fast > limit));
        if (old > limit) assert(std::bit_cast<uint32_t>(old) == std::bit_cast<uint32_t>(fast));
      }
    }
    // UNORM point/linear samples, flat normalized tint and GREATER.
    // Include negative zero, the subnormal boundary and nonfinite fog.
    for (unsigned i = 0; i < 262; ++i) for (unsigned j = 0; j < 262; ++j) {
      const float x = unit(i), tint = unit(j);
      if (tiny(tint) && std::bit_cast<uint32_t>(tint) != 0) continue;
      const auto product = multiply(x, tint);
      const auto guarded = tiny(x) || tiny(tint) ? 0.f : product;
      assert(std::bit_cast<uint32_t>(guarded) == std::bit_cast<uint32_t>(std::abs(product)));
      if (!tint) continue;
      for (auto bits : lights) {
        const auto fog = std::bit_cast<float>(bits);
        const auto old = (tiny(guarded) || tiny(fog) ? 0.f : multiply(-guarded, fog)) + guarded;
        const auto fast = multiply(-product, fog) + product;
        constexpr float minimum = std::numeric_limits<float>::min();
        assert((old > minimum) == (fast > minimum));
        if (old > minimum) assert(std::bit_cast<uint32_t>(old) == std::bit_cast<uint32_t>(fast));
      }
    }
  }
  constexpr uint64_t particle = 0x3fbfe20cd1cca7f5ULL;
  constexpr uint64_t stripVs = 0x192d3813b5783765ULL, stripPs = 0x8c68b792aaddd9f8ULL;
  static_assert(AlphaGreater::reference(stripPs, 0) && AlphaGreater::reference(stripPs, 0x80000000));
  static_assert(!AlphaGreater::reference(stripPs, 0x80000001));
  static_assert(!AlphaGreater::reference(stripPs, 0x7f800000));
  static_assert(!AlphaGreater::reference(stripPs, 0x7fc00000));
  static_assert(!AlphaGreater::reference(0xc7f64b7edffa560eULL, 0x80000001));
  static_assert(AlphaGreater::reference(particle, 0x80000001));
  static_assert(AlphaGreater::modulatePair(0xd22b46a919a1c50dULL, AlphaGreater::modulation));
  static_assert(!AlphaGreater::modulatePair(0xd22b46a919a1c50dULL, stripPs));
  static_assert(!AlphaGreater::modulatePair(stripVs, AlphaGreater::modulation));
  static_assert(AlphaGreater::stripPair(stripVs, stripPs));
  constexpr uint64_t distortVs = 0x3bf9d286de828385ULL, distortPs = 0xc50a636d6a7246eaULL;
  static_assert(AlphaGreater::distortion(distortVs, distortPs));
  static_assert(!AlphaGreater::distortion(stripVs, distortPs));
  static_assert(!AlphaGreater::distortion(distortVs, stripPs));
  static_assert(!AlphaGreater::stripPair(stripVs ^ 1, stripPs));
  static_assert(!AlphaGreater::stripPair(stripVs, particle));
  static_assert(AlphaGreater::stripTint(stripVs, 0xc7f64b7edffa560eULL));
  static_assert(!AlphaGreater::stripTint(stripVs, stripPs));
  static_assert(!AlphaGreater::stripTint(stripVs ^ 1, 0xc7f64b7edffa560eULL));
  static_assert(AlphaGreater::litStrip(0x683d2523aedf6e8eULL, 0xc7f64b7edffa560eULL));
  static_assert(!AlphaGreater::litStrip(stripVs, 0xc7f64b7edffa560eULL));
  static_assert(!AlphaGreater::litStrip(0x683d2523aedf6e8eULL, stripPs));
  static_assert(AlphaGreater::stripScroll(2, nullptr) && !AlphaGreater::stripScroll(4, nullptr));
  for (bool distortion : {false, true}) {
    assert(!AlphaGreater::stripColor(nullptr, distortion));
    uint32_t values[202 * 4]{};
    for (unsigned component = 0; component < 4; ++component) {
      auto& word = values[(distortion ? 200 : 201) * 4 + component];
      for (auto good : {0u, 0x00800000u, 0x4019999au, 0x7f7fffffu}) {
        word = good;
        assert(AlphaGreater::stripColor(values, distortion));
      }
      for (auto bad : {1u, 0x007fffffu, 0x7f800000u, 0x7fc00000u, 0x80000000u, 0xbf800000u}) {
        word = bad;
        assert(!AlphaGreater::stripColor(values, distortion));
        assert(AlphaGreater::stripColor(values, !distortion));
      }
      word = 0;
    }
  }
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
  static_assert(AlphaGreater::eligible(0x91c2a24292abb82dULL, 1, 1, 0));
  static_assert(!AlphaGreater::eligible(0x91c2a24292abb82dULL, 2, 1, 0));
  static_assert(!AlphaGreater::eligible(0x91c2a24292abb82dULL, 1, 1, 1));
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
  for (uint32_t sign : {0u, 0x80000000u}) {
    for (auto v : {0u, 1u, 0x007fffffu, 0x7f800000u, 0x7f800001u, 0x7fc00000u})
      assert(!Post::bloomProduct(v | sign, 0));
    for (auto v : {0x00800000u, 0x3f800000u, 0x7f7fffffu}) {
      assert(Post::bloomProduct(v | sign, 0));
      for (unsigned bit = 0; bit < 32; ++bit) assert(!Post::bloomProduct(v | sign, 1u << bit));
    }
  }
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

static void CheckLightPair() {
  constexpr auto row = LightPair::offset;
  static_assert(row + 96 <= FogSteps::offset && FogSteps::offset + 16 <= SharedUpload::bytes);
  std::mt19937 rand(19128);
  uint32_t regs[256*4];
  for (auto& word : regs) word = rand();
  // Every sparse mask, including invalid exclusions. High-slot selection
  // requires a proof for every discarded source. No holes in output slots.
  for (unsigned mask = 0; mask < 32; ++mask)
    for (unsigned drop = 0; drop < 32; ++drop) {
      const auto candidate = LightPair::select(mask,drop);
      unsigned kept[4]{}, n = 0;
      for (unsigned i = 0; i < 4; ++i)
        if ((mask & (1u<<i)) && !(drop & (1u<<i))) kept[n++] = i;
      const bool eligible = (mask==7 || mask==15) && (mask | drop)==mask &&
                            n && n<=2 && kept[n-1]>=2;
      assert(candidate == (eligible ? mask & ~drop : 0u));
      const auto base = (uint32_t(rand()) & ~(15u<<9)) | ((mask&15u)<<9);
      assert(LightPair::flags(base,candidate) ==
             (eligible ? (base & ~(15u<<9)) | (((1u<<n)-1)<<9) : base));
      if (!eligible) continue;
      LightPair slots, previous;
      slots.read(regs,candidate);
      previous.read(regs,candidate);
      assert(slots.same(previous));
      std::array<uint8_t, SharedUpload::bytes> out;
      out.fill(0x97);
      slots.write(out.data());
      const auto saved = out;
      for (unsigned i = 0; i < 96; ++i) {
        const auto k = i/48, field = (i/16)%3, src = (96+4*field+kept[k])*16+(i%16);
        assert(out[row+i] == (k<n ? reinterpret_cast<uint8_t*>(regs)[src] : 0));
      }
      assert(out[row-1]==0x97 && out[row+96]==0x97);
      for (unsigned i=96*4; i<108*4; ++i) {
        regs[i] ^= 0x80000000u;
        slots.read(regs,candidate);
        assert(slots.same(previous) == !(candidate & (1u<<((i/4)%4))));
        regs[i] ^= 0x80000000u;
      }
      assert(saved == out);
    }
  LightPair original;
  original.read(regs,LightPair::low);
  for (unsigned k=0; k<2; ++k)
    for (unsigned i=0; i<3; ++i)
      assert(!std::memcmp(original.values[k][i], regs+(96+i*4+k)*4,16));
  for (unsigned flags : {0u,~0u,0x71eebu,0x70200u})
    assert(LightPair::flags(flags,LightPair::low)==flags);
}

static void CheckFogSteps() {
  static_assert(FogSteps::offset + 16 <= SharedUpload::bytes && FogSteps::row == 104);
  FogSteps cache;
  assert(!cache.prepare(nullptr, false));
  assert(FogSteps::nearest());
  uint32_t regs[256*4]{};
  auto* p = regs + 43*4;
  p[0] = 0xbf800000;
  p[1] = p[3] = 0x3f800000;
  p[2] = 0x40000000;
  p[4] = p[5] = 0x3f800000;
  std::array<uint8_t, SharedUpload::bytes> first{}, other{};
  std::mt19937 rng(7509);
  for (unsigned i = 0; i < 65536; ++i) {
    auto color = [&] { return 0x37800000u + unsigned(rng() % 0x10000001u); };
    for (unsigned c = 0; c < 3; ++c) {
      p[8+c] = color();
      p[12+c] = !(i % 4) ? 0 : i%4==1 ? p[8+c] : i%4==2 ? color() : std::min(p[8+c]+1,0x47800000u);
    }
    if (i == 0) p[8] = 0x00800000u, p[9] = 0x7f7fffffu;
    p[3] = i%3==0 ? 0x3f800000u : i%3==1 ? 0x00800000u : 0x00800000u + rng()%0x3f000001u;
    assert(InstanceFog::ramps(p, true));
    const auto old = cache.version;
    const auto v = cache.prepare(regs, false);
    assert(v && v == old + 1 && cache.prepare(regs, false) == v);
    assert(!cache.prepare(regs, true) && !FogSteps::compatible(v, old));
    assert(FogSteps::compatible(v, v) && FogSteps::compatible(0, v));
    p[11] ^= 0xffffffffu;
    p[15] ^= 0xffffffffu;
    assert(cache.prepare(regs, false) == v);
    first.fill(0x9c);
    cache.write(first.data());
    const auto snapshot = first;
    for (unsigned c = 0; c < 4; ++c) {
      uint32_t actual;
      std::memcpy(&actual, first.data()+FogSteps::offset+c*4,4);
      const float y = c == 3 ? 1.0f : std::bit_cast<float>(p[12+c]);
      const float x = std::bit_cast<float>(p[c == 3 ? 3 : 8+c]);
      assert(actual == std::bit_cast<uint32_t>(y + -x));
    }
    const unsigned j = i%7;
    p[j<3 ? j+8 : j<6 ? j+9 : 3] ^= 1;
    assert(cache.prepare(regs, false) == v+1);
    cache.write(other.data());
    assert(snapshot == first && first[FogSteps::offset-1] == 0x9c && first[FogSteps::offset+16] == 0x9c);
  }
  cache.version = UINT64_MAX;
  p[8] ^= 1;
  assert(!cache.prepare(regs, false));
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

static void CheckInstanceMeshes() {
  InstanceMeshes meshes;
  std::vector<uint8_t> data(meshes.stride*meshes.slots), source(meshes.stride);
  float view[16]{}, ndc[] = {1,1,0,0};
  view[0] = view[5] = view[10] = view[15] = 1;
  InstanceBounds b;
  uint64_t stamp = 123;
  bool ok,hit;
  auto add = [&](unsigned slot, unsigned address) {
    return meshes.bind(slot,stamp,address,512,source.data(),data.data(),stamp,
        [&](unsigned a, unsigned s, uint64_t old) {
          assert(a == address && s == meshes.stride);
          return stamp == old;
        },view,ndc,b,ok,hit);
  };
  source[0] = 0x3f;
  source[1] = 0x80;
  const auto slot0 = add(0,32);
  assert(ok && !hit && b.hi[0] == 1 && slot0 < meshes.slots);
  view[12] = 3;
  assert(add(1,32) == slot0 && hit && ok && b.hi[0] == 1 && b.planes[3][0] == 4);
  view[12] = 99999;
  assert(add(1,32) == slot0 && hit && !ok && !b.regularMesh);
  view[12] = 0;
  ++stamp;
  source[0] = 0x40;
  const auto slot1 = add(1,32);
  assert(slot1 != slot0 && slot1 < meshes.slots && !hit && ok && b.hi[0] == 4);
  assert(data[slot0*meshes.stride+3] == 0x3f && data[slot1*meshes.stride+3] == 0x40);
  for (unsigned i = 2; i < meshes.slots; ++i) assert(add(2, i*meshes.stride) < meshes.slots && !hit);
  assert(add(2,888) == meshes.miss);
  meshes.retire(0);
  assert(add(2,888) == meshes.miss);
  meshes.retire(1);
  assert(add(2,888) < meshes.slots && !hit);
  assert(add(3,888) == meshes.miss);
  assert(add(2,(512u << 20) - 1) == meshes.miss);
}

static void CheckInstanceBounds() {
  using IV = InstanceVertex;
  static_assert(!IV::indexedMatrices(IV::hash) && !IV::indexedMatrices(0));
  static_assert(IV::indexedMatrices(0x7ac906ea18be413bull));
  static_assert(IV::matrixPrefix(48000, 1203, 0x40800000u) == 14448);
  static_assert(!IV::matrixPrefix(14448, 1203, 0x40800000u));
  static_assert(!IV::matrixPrefix(48000, 0xffffu, 0x40800000u));
  static_assert(IV::extendPrefix(96, 48) == 96 && IV::extendPrefix(48, 96) == 96);
  static_assert(!IV::extendPrefix(96, 0) && !IV::extendPrefix(0, 96));
  for (uint32_t invalid : {0u, 0x3f000000u, 0x3fffffffu, 0x40400000u, 0x47800000u,
                           0x7f800000u, 0xff800000u, 0x7fc00000u, 0xbf800000u})
    assert(!IV::matrixPrefix(48000, 0, invalid));
  for (unsigned shift = 0; shift <= 15; ++shift) {
    const auto step = float(1u << shift);
    for (unsigned id = 0; id < 65535; ++id) {
      const auto extent = IV::matrixPrefix(48000, id, std::bit_cast<uint32_t>(step));
      const auto rows = uint32_t((float(id) + 0.5f) * (1.f / step)) + 1;
      assert(extent == (rows < 1000 ? rows * 48 : 0));
    }
  }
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
  assert(!F::alphaRamp(nullptr));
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
      assert(F::alphaRamp(f) == (i >= 6 || ok));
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
  for (unsigned side : {16u, 64u}) {
    for (unsigned stride : {side, 64u, 128u}) {
      for (unsigned pitch : {32u, 64u, 96u, 128u, 320u}) {
        if (pitch < side) continue;
        const auto extent = ((side - 1) / 32 * (pitch / 32) + (side + 31) / 32) * 4096;
        assert(ReadbackTiles::fits(side, side, stride, 0, 0, pitch, extent));
        assert(!ReadbackTiles::fits(side, side, stride, 0, 0, pitch, extent - 1));
        assert(!ReadbackTiles::fits(side, side, side-1, 0, 0, pitch, extent));
        assert(!ReadbackTiles::fits(side, side, stride, 0, 1, pitch, extent));
        assert(!ReadbackTiles::fits(side, side, stride, 4, 0, pitch, extent));
        std::vector<uint8_t> src(stride * side * 4 + 2), dst(extent+2, 0x93), expected = dst;
        std::mt19937 rng(0xb493u);
        for (auto& b : src) b = uint8_t(rng());
        for (unsigned y = 0; y < side; ++y) {
          for (unsigned x = 0; x < side; ++x) {
            // Scalar Xenos address calculation for one 32-bit texel.
            const uint32_t macro = ((x >> 5) + (y >> 5) * (pitch >> 5)) << 9;
            const uint32_t micro = ((x & 7) + ((y & 14) << 2)) << 2;
            const uint32_t o = macro + ((micro & ~15u) << 1) + (micro & 15) + ((y & 1) << 4);
            const uint32_t addr = ((o & ~511u) << 3) + ((y & 16) << 7) + ((o & 448) << 2) +
                                  (((((y & 8) >> 2) + (x >> 3)) & 3) << 6) + (o & 63);
            assert(addr + 4 <= extent);
            assert(addr == ReadbackTiles::offset(x & ~7u, y & ~1u, pitch) +
                           (x & 4) * 8 + (y & 1) * 16 + (x & 3) * 4);
            for (unsigned c = 0; c < 4; ++c)
              expected[1+addr+c] = src[1+(y*stride+x)*4+3-c];
          }
        }
#if defined(__ARM_NEON)
        ReadbackTiles::store(dst.data()+1, src.data()+1, side, stride, pitch);
        assert(expected == dst);
#endif
      }
    }
  }
  assert(!ReadbackTiles::fits(4,4,64,0,0,32,4096));
  assert(!ReadbackTiles::fits(64,16,64,0,0,64,16384));
  assert(!ReadbackTiles::fits(64,64,64,0,0,32,16384));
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
  for (unsigned i = 0; i < 16; ++i) {
    assert(FramePipeline::overlapScene(i&1,i&2,i&4,i&8) == (i==11));
    for (unsigned copies : {0u, 63u, 64u, 200u})
      assert(FramePipeline::sceneCopies(i&1,i&2,copies) == ((i&3)==1 && copies>=64));
  }
  for (unsigned f=0; f<100; ++f) {
    GpuStages st{};
    uint32_t last[GpuStages::classes]{};
    st.rotate(f,last);
    unsigned pairs = 0;
    for (unsigned i=0; i<GpuStages::classes; ++i) {
      const auto id = st.probe(SceneKind(i),1234);
      if (!id) continue;
      assert(st.coverage[id] == st.coverage[id+1]);
      if (st.coverage[id]) {
        ++pairs;
        assert(st.coverage[id] == GpuStages::counters && i == (f/4)%GpuStages::classes);
      }
    }
    assert(pairs == (f%4 == 0));
  }
  {
    SurfaceBindings<std::unique_ptr<unsigned>> hints;
    auto slot = std::make_unique<unsigned>(11);
    auto spare = std::make_unique<unsigned>(12);
    const auto color = hints.key(0x30009, 0x123408, 2, false);
    assert(!hints.find(color));
    hints.remember(color, slot);
    assert(hints.find(hints.key(0x30009, 0x12340f, 2, false)) == &slot);
    assert(!hints.find(hints.key(0x30009, 0x123408, 2, true)));
    assert(!hints.find(hints.key(0x30009, 0x123408, 1, false)));
    assert(!hints.find(hints.key(0x30009, 0x123400, 2, false)));
    assert(!hints.find(hints.key(0x40009, 0x123408, 2, false)));
    slot.swap(spare);
    assert(**hints.find(color) == 12);
    hints.invalidate();
    assert(!hints.find(color));
  }
  {
    ResolvePages pages;
    constexpr unsigned count = 1u << 17;
    for (unsigned i = 0; i != count; ++i) {
      const uint32_t base = i << 12;
      assert(!pages.possible(base));
      pages.record(base | (i & 4095));
      assert(pages.possible(base) && pages.possible(base + 4095));
      assert(pages.possible(base | 0xe0000000u));
    }
    pages.clear();
    for (unsigned i = 0; i != count; ++i) assert(!pages.possible(i << 12));
    pages.record(0xffffffffu);
    pages.record(0u);
    assert(pages.possible(0xfffff000u) && pages.possible(1u));
    assert(!pages.possible(4096u) && !pages.possible(0x1fffe000u));
  }
  {
    FrameBindings catalogue;
    std::array<uint32_t, 6> words{};
    auto& zero = catalogue.find(0, words.data(), 0, 0, 0);
    zero.valid = true;
    // Same six words must not produce a hit at a different base, even
    // if the folded page bits put it in the same bucket.
    auto& other = catalogue.find(0, words.data(), 0x1001000, 0, 0);
    assert(!other.valid);
    other.valid = true;
    catalogue.forget(0);
    assert(catalogue.find(0, words.data(), 0x1001000, 0, 0).valid);
    assert(!catalogue.find(0, words.data(), 0, 0, 0).valid);
    for (unsigned n = 1; n <= 4096; ++n) {
      words[5] = n;
      catalogue.find(0, words.data(), 0, 0, 0).valid = true;
    }
    assert(!catalogue.find(0, words.data(), 0, 1, 0).valid);
  }
  {
    struct Texture {
      TextureFootprint footprint;
      uint32_t generation = 0;
    };
    std::unordered_map<uint64_t, Texture> textures;
    FrameBindings<Texture> memo;
    static_assert(sizeof(FrameBindings<Texture>::Entry) == 64);
    constexpr uint32_t page = 0x18000;
    std::array<uint32_t, 6> view{1, 2, 3, 4, 5, 6};
    auto& owner = textures[5];
    owner.footprint.remember(view, {4096, 0, 0, 1});
    auto& e = memo.find(0, view.data(), page, 1, 0);
    assert(!e.valid && !e.node);
    e.node = &owner;
    e.valid = true;
    e.descriptor = 77;
    for (unsigned n = 6; n < 8192; ++n) textures[n].generation = n;
    assert(e.node == &textures.at(5) && e.node->footprint.matches(view));
    for (unsigned n = 0; n < 6; ++n) {
      auto variant = view;
      variant[n] ^= 1;
      auto& alt = memo.find(n, variant.data(), page, 1, 0);
      assert(!alt.node && !alt.valid);
    }
    memo.forget(page);
    auto& after = memo.find(2, view.data(), page, 1, 0);
    assert(!after.valid && after.node == &owner);
    after.valid = true;
    owner.generation++;
    auto& unlock = memo.find(3, view.data(), page, 1, 1);
    assert(!unlock.valid && unlock.node == &owner && unlock.node->generation == 1);
    unlock.valid = true;
    auto& next = memo.find(3, view.data(), page, 2, 1);
    assert(!next.valid && next.node == &owner);
    auto changed = view;
    changed[3] ^= 1024;
    owner.footprint.remember(changed, {8192, 0, 0, 1});
    assert(!next.node->footprint.matches(view));
    for (unsigned i = 0; i < 4096; ++i)
      memo.find(1, view.data(), (i + 0x100) << 12, 2, 1).node = &owner;
    assert(!memo.find(3, view.data(), page, 3, 1).node);
    memo = {};
    textures.clear();
    assert(!memo.find(3, view.data(), page, 3, 1).node);
  }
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
  auto& alive = table.find(0, key.data(), base, 2, 1);
  assert(!alive.sampled(false,0,0));
  alive.sampler = 17;
  alive.resident = alive.valid = true;
  auto& next = table.find(1, key.data(), base, 3, 2);
  assert(!next.valid && next.sampler == 17 && next.sampled(false,0,0) && !next.sampled(false,1,0));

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

static void CheckCompactWords() {
  static_assert(DrawWords::compact(0) && DrawWords::compact(0x8003));
  static_assert(!DrawWords::compact(1) && !DrawWords::compact(0x10001) &&
                !DrawWords::compact(0x80000001));
  struct Prefix {
    uint32_t textureIndices[4][32], samplerIndices[32];
  };
  static_assert(sizeof(Prefix) == BindingWords::bytes);
  MaterialWords<true> table;
  std::mt19937 rng(479);
  std::vector<Prefix> originals(512);
  std::vector<const uint8_t*> refs;
  for (auto& s : originals) {
    for (unsigned i = 0; i < 32; ++i) {
      s.textureIndices[1][i] = 1;
      s.textureIndices[2][i] = 2;
      if (i < 16) {
        s.textureIndices[0][i] = s.textureIndices[3][i] = rng();
        s.samplerIndices[i] = rng();
      }
    }
    const auto* p = table.captureMaterial(s);
    refs.push_back(p);
    for (unsigned i = 0; i < 128; ++i) {
      const auto texture = s.textureIndices[i / 32][i % 32] & 0xfffffu;
      assert(DrawWords::handle(p, i * 4, 65535) == texture);
      for (unsigned j = 0; j < 32; ++j)
        assert(DrawWords::handle(p, i * 4, 512 + j * 4) == (texture | (s.samplerIndices[j] << 20)));
    }
  }
  for (unsigned i = 0; i < refs.size(); ++i)
    assert(DrawWords::matches(refs[i], &originals[i], true));
  table.reset();
  auto s = originals.front();
  const auto* first = table.captureMaterial(s);
  assert(first == refs.front() && table.captureMaterial(s) == first);
  ++s.samplerIndices[15];
  assert(table.captureMaterial(s) != first);
  assert(!DrawWords::matches(first, &s, true));
  assert(DrawWords::matches(first, &originals.front(), true));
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
  auto alternate = draw;
  alternate.textureIndices[0][0] = alternate.textureIndices[3][0] = 7;
  assert(words.captureDraw(alternate, 3) != palette);
  assert(words.captureDraw(draw, 3) == palette);
  BindingWords stream;
  auto unique = draw;
  for (unsigned i = 0; i != 160; ++i) {
    unique.textureIndices[0][0] = i;
    assert(!std::memcmp(stream.captureDraw(unique, 3), &unique, sizeof(unique)));
  }
  const auto* last = stream.captureDraw(unique, 3);
  assert(stream.captureDraw(unique, 3) == last);
  stream.reset();
  const auto* old = stream.captureDraw(draw, 3);
  stream.captureDraw(alternate, 3);
  assert(stream.captureDraw(draw, 3) == old);
  alternate = draw;
  ++alternate.samplerIndices[1];
  assert(words.captureDraw(alternate, 3) != palette);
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
      if (!pending.empty()) {
        const auto* q = pending.back().first;
        const auto& prev = pending.back().second;
        Prefix pair = draw;
        pair.textureIndices[0][1] = prev.textureIndices[0][0];
        pair.samplerIndices[1] = prev.samplerIndices[0];
        const auto* saved = words.capturePair(p, q);
        assert(saved == words.capturePair(p, q));
        pending.emplace_back(saved, pair);
      }
      pending.emplace_back(p, draw);
    }
    for (const auto& [p, snapshot] : pending) assert(!std::memcmp(p, &snapshot, sizeof(snapshot)));
  }
}

static void CheckIndexCache() {
  IndexCache c;
  using Cache = IndexCache;
  static_assert(Cache::capacity == 4u * 1024 * 1024);
  static_assert(Cache::fallbackCapacity == 3u * 1024 * 1024);
  {
    Cache smaller;
    assert(smaller.useSmallerPool());
    for (uint32_t offset = 0; offset < Cache::fallbackCapacity; offset += Cache::maxBytes) {
      assert(smaller.reserve(0, Cache::maxBytes) == offset);
      assert(smaller.pin(1, offset, smaller.generation(offset)));
      assert(smaller.pin(2, offset, smaller.generation(offset)));
    }
    assert(!smaller.useSmallerPool());
    assert(!smaller.pin(0, Cache::fallbackCapacity, 0));
    assert(smaller.reserve(0, 16) == Cache::miss);
    smaller.retire(0);
    smaller.retire(1);
    assert(smaller.reserve(1, Cache::maxBytes) == Cache::miss);
    auto generation = smaller.generation(0);
    smaller.retire(2);
    assert(smaller.reserve(1, Cache::maxBytes) == 0);
    assert(!smaller.pin(2, 0, generation));
  }
  for (unsigned bytes : {1, 63, 64, 127, 128, 129, 255, 256, 257, 1023, 4096}) {
    std::vector<uint8_t> a(bytes + 1, 0xd7), b(bytes + 13, 0xd7);
    auto* x = a.data() + 1;
    auto* y = b.data() + 13;
    assert(Cache::sameBytes(x, y, bytes));
    for (unsigned i = 0; i < bytes; ++i) {
      y[i] ^= 1u << (i % 8);
      assert(!Cache::sameBytes(x, y, bytes));
      y[i] = x[i];
    }
  }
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
  assert(!c.useSmallerPool());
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
  {
    uint32_t quad[16]{};
    auto* bytes = reinterpret_cast<const uint8_t*>(quad);
    assert(!shadowUV(nullptr, 64) && !shadowUV(bytes, 63) && !shadowUV(bytes, 65));
    for (unsigned i = 0; i < 4; ++i) for (unsigned lane : {2, 3}) {
      for (uint32_t w : {0u, 0xbf800000u, 0x40000000u, 0x40000001u, 0x7fc00000u, 0xff800000u}) {
        quad[i*4 + lane] = __builtin_bswap32(w);
        assert(shadowUV(bytes, 64) == ((w & 0x7fffffffu) <= 0x40000000u));
      }
      quad[i*4 + lane] = 0;
    }
    constexpr float outer = 1.0f / 16, mid = 1.0f / 4, inner = 3.0f / 8;
    static_assert(outer + mid + inner + mid + outer == 1.0f);
    static_assert(0.125f + inner + inner + 0.125f == 1.0f);
  }
  const ResolveRegion large{1024,1024,1024,1024,0,0,1024,1024,0,0};
  assert(!large.exchange(0) && large.exchange(0, false, false, true));
  assert(!shadowSize(1024,512) && !shadowSize(512,1024) && !shadowSize(2048,2048));
  for (uint32_t flags = 0; flags < 1024; ++flags) {
    assert(scene.sceneDepth(flags) == (flags == 0x14));
    assert(shadow.shadowDepth(flags) == (flags == 4));
    assert(large.shadowDepth(flags) == (flags == 4));
    assert(!shadow.sceneDepth(flags) && !scene.shadowDepth(flags));
  }
  for (int delta : {-1, 1}) {
    for (int i = 0; i < 10; ++i) {
      for (auto r : {scene, shadow, large}) {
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
        assert(!r.exchange(0, false, false, true));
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
  assert(snapshot.sample(&output, nullptr) == &a && snapshot.sample(&output, &b) == &a);
  assert(!snapshot.sample(nullptr, nullptr) && !snapshot.sample(&other, nullptr));
  assert(!snapshot.sample(&output, &a) && !snapshot.sample(&a, &b));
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
  unsigned replaced = 0, rotated = 0, reads = 0, borrowed = 0;
  for (unsigned i = 0; i < 100000; ++i) {
    unsigned pixel = random() % 4;
    const uint32_t value = random();
    if (const auto* image = snapshot.sample(&output, live)) {
      ++borrowed;
      assert(image != live && !std::memcmp(image->z, reference.z, sizeof(reference.z)));
      assert(snapshot.source == image && snapshot.output == &output);
      assert(!snapshot.sample(&other, live) && !snapshot.sample(&output, image));
    }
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
  assert(replaced > 1000 && rotated > 1000 && reads > 10000 && borrowed > 1000);
}

static void CheckPipelineHints() {
  struct Key {
    uint64_t vertexShader{}, pixelShader{};
    uint32_t primitive{}, formats[6]{}, blendControls[4]{}, mask{}, depthControl{}, stencil{}, cull{}, alpha[2]{};
    float biases[2]{};
    uint32_t clip{};
  };
  PipelineHints<Key, unsigned> hints;
  Key k{};
  unsigned a = 0, b = 1;
  auto unavailable = []() -> unsigned* { return nullptr; };
  auto cold = [&] { return &a; };
  auto changed = [&] { return &b; };
  for (unsigned i = 0; i < sizeof(Key); ++i) {
    hints.clear();
    assert(!hints.get(k, unavailable));
    assert(hints.get(k, cold) == &a);
    assert(hints.get(k, unavailable) == &a);
    auto other = k;
    reinterpret_cast<unsigned char*>(&other)[i] ^= 0x80;
    assert(!hints.get(other, unavailable));
    assert(hints.get(other, changed) == &b);
    assert(hints.get(other, unavailable) == &b);
    assert(hints.get(k, cold) == &a);
  }
  // Keys with the same low seven bits can occupy different slots.
  // A collision on the full byte must still consult the owner map.
  hints.clear();
  Key first{}, second{}, third{};
  second.pixelShader = 128;
  third.pixelShader = 256;
  assert(hints.get(first, cold) == &a);
  assert(hints.get(second, changed) == &b);
  for (int i = 0; i < 512; ++i) {
    assert(hints.get(first, unavailable) == &a);
    assert(hints.get(second, unavailable) == &b);
  }
  assert(hints.get(third, changed) == &b);
  assert(!hints.get(first, unavailable));
  assert(hints.get(second, unavailable) == &b);

  // Repeated same-index conflicts, then a stable key after cooldown.
  hints.clear();
  unsigned entries[2]{};
  for (unsigned i = 0; i != 4096; ++i) {
    k.clip = i;
    assert(hints.get(k, [&] { return &entries[i & 1]; }) == &entries[i & 1]);
  }
  unsigned misses = 0;
  for (unsigned i = 0; i < 8192; ++i)
    assert(hints.get(k, [&] { ++misses; return entries + 1; }) == entries + 1);
  assert(misses <= 4097);
  hints.clear();
  assert(!hints.get(k, unavailable));
}

template<unsigned Bytes> static void CheckBlockTiles() {
  using Tiles = ng2::nx::BlockTiles<Bytes>;
  auto address = [](unsigned x, unsigned y, unsigned pitch, unsigned log) {
    const uint32_t macro = ((x >> 5) + (y >> 5) * (pitch >> 5)) << (log + 7);
    const uint32_t micro = ((x & 7) + ((y & 14) << 2)) << log;
    const uint32_t offset = macro + ((micro & ~15u) << 1) + (micro & 15) + ((y & 1) << 4);
    return ((offset & ~511u) << 3) + ((y & 16) << 7) + ((offset & 448) << 2) +
           (((((y & 8) >> 2) + (x >> 3)) & 3) << 6) + (offset & 63);
  };
  std::vector<uint8_t> src(24 * Tiles::tileSize + 1), out(src.size(), 0xa5);
  uint32_t state = 17;
  for (auto& byte : src) {
    state = state * 1664525u + 1013904223u;
    byte = state >> 24;
  }
  for (unsigned w : {32, 64, 96, 128}) for (unsigned pitch : {w, w + 64})
    for (unsigned h : {1, 8, 9, 16, 17, 31, 32, 33, 63, 96}) {
      const auto size = (((h - 1) / 32) * pitch + w) * 32 * Bytes;
      std::fill(out.begin(), out.end(), 0xa5);
      auto copy = [&](unsigned width, unsigned x, unsigned y, uint64_t n) {
        return Tiles::copy(width, h, pitch, x, y, src.data()+1, n, out.data()+3, address);
      };
      assert(!copy(w,0,0,size-1) && !copy(w,1,0,size) && !copy(w,0,1,size));
      assert(!copy(w-1,0,0,size) && !copy(0,0,0,size) && !copy(pitch+32,0,0,src.size()-1));
      assert(std::all_of(out.begin(),out.end(),[](auto v){return v==0xa5;}));
      assert(copy(w,0,0,size));
      for (unsigned y=0;y<h;++y) for (unsigned x=0;x<w;++x) {
        const auto at = address(x,y,pitch,Tiles::logBytes);
        assert(at+Bytes<=size && !std::memcmp(src.data()+1+at,out.data()+3+(y*w+x)*Bytes,Bytes));
      }
      assert(out[2]==0xa5 && out[3+w*h*Bytes]==0xa5);
    }
}

static void CheckFinishSchedule() {
  struct History { uint8_t finishTurn = 0; };
  struct Span { uint32_t address, size; History* range; };
  // Without an early candidate, match the original schedule through
  // counter wrap, visits with active writes and long visibility gaps.
  for (uint32_t i = 0; i < 64; ++i) {
    History h;
    Span s{i * 4096, 1u << 20, &h};
    uint8_t old = 0;
    for (unsigned f = 0; f < 1024; ++f) {
      if (f % 13 == 2) continue;
      FinishSchedule<Span> q;
      const bool stable = f % 11 != 5;
      const bool due = !stable || (old++ + (s.address * 0x9e3779b1u >> 29)) % 8 == 0;
      assert(q.due(s, stable, false) == due);
      assert(!q.take());
    }
  }
  History turns[32]{};
  Span spans[32]{};
  unsigned visits[32]{}, last[32]{}, ordinary[32]{};
  bool moved[32]{};
  for (unsigned i = 0; i < 32; ++i) {
    turns[i].finishTurn = 2;
    spans[i] = {i * 4096, (i + 2) * 131072u, &turns[i]};
  }
  unsigned advanced = 0;
  for (unsigned f = 0; f < 2048; ++f) {
    FinishSchedule<Span> q;
    for (unsigned i = 0; i < 32; ++i) {
      if (f && (i + f) % 19 == 0) continue;
      ++visits[i];
      if (q.due(spans[i], true, i != 0)) {
        assert(visits[i] - last[i] == (last[i] ? 8u : 2u));
        last[i] = visits[i];
        ++ordinary[i];
      }
      assert(visits[i] - last[i] < 8);
    }
    unsigned count = 0;
    while (auto* s = q.take()) {
      auto i = s - spans;
      assert(i > 0 && i < 32);
      assert(!moved[i] || ordinary[i] >= 15);
      assert(visits[i] - last[i] == (last[i] ? 7u : 1u));
      assert(++count <= 2);
      moved[i] = true;
      ordinary[i] = 0;
      last[i] = visits[i];
    }
    if (!f) assert(count == 2);
    advanced += count;
  }
  assert(advanced > 2);
  // A mandatory comparison already occupies this frame.
  FinishSchedule<Span> q;
  turns[1].finishTurn = turns[2].finishTurn = 2;
  assert(q.due(spans[31], false, true));
  assert(!q.due(spans[1], true, true));
  assert(!q.due(spans[2], true, true));
  assert(!q.take());
}

int main() {
  CheckFinishSchedule();
  CheckBlockTiles<8>();
  CheckBlockTiles<16>();
  CheckPipelineHints();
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
  CheckMeshLights();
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
  CheckFogSteps();
  CheckLightPair();
  CheckDrawBindings();
  for (unsigned flags = 0; flags < 4; ++flags)
    for (unsigned n = 0; n < 128; ++n)
      assert(FramePipeline::earlyCopies(flags & 1, flags & 2, n) == (flags == 1 && n >= 24));
  CheckInstanceMeshes();
  CheckInstanceBounds();
  CheckSingleTexture();
  CheckCompactWords();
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
  for (unsigned i = 0; i < 16; ++i)
    assert(FramePipeline::overlapSubmit(i & 1, i & 2, i & 4, i & 8) == (i == 7));
  for (unsigned i = 0; i < 32; ++i) {
    const bool start = FramePipeline::startPyramid(i & 1, i & 2, i & 4, i & 8, i & 16);
    assert(start == (i == 7));
    if (start) {
      assert(FramePipeline::releaseProducer(true, true, (i & 24) != 0));
      assert(!FramePipeline::overlapSubmit(i & 1, i & 2, i & 8, i & 16));
    }
  }
  for (unsigned i = 0; i < 4; ++i)
    for (unsigned count = 0; count <= 16; ++count)
      assert(FramePipeline::resumePyramid(i & 1, count, i & 2) == (i == 1 && count == 15));

  constexpr uint32_t limit = 512u << 20;
  // Compare every byte with two full Swap copies, including partially
  // overlapping ranges, nested views, touching edges and a write between.
  for (unsigned base = 0; base < 12; ++base) {
    for (unsigned size = 1; size <= 12; ++size) {
      for (unsigned changed = 0; changed <= 24; ++changed) {
        LateSpan r{4, 12};
        const auto valid = [&](unsigned at, unsigned count, uint64_t stamp) {
          assert(stamp == 55 && at >= 4 && at + count <= 16);
          return changed < at || changed >= at + count;
        };
        bool cut = r.trim(base, size, 55, valid);
        assert(r.address >= 4 && r.address + r.size <= 16 && cut == (r.size < 12));
        for (unsigned i = 4; i < 16; ++i) {
          const bool original = base <= i && i < base + size && i != changed;
          assert(original || (i >= r.address && i < r.address + r.size));
        }
      }
    }
  }
  LateSpan tail{limit - (372u << 10), 372u << 10};
  assert(tail.trim(limit - (276u << 10), 276u << 10, 1, [](auto...) { return true; }));
  assert(tail.address == limit - (372u << 10) && tail.size == (96u << 10));
  {
    ShadowGroups groups;
    std::vector<uint64_t> pages(ShadowGroups::pages);
    uint64_t now = 1ull << 32;
    auto write = [&](uint32_t a, uint32_t b) {
      groups.note(a, b, ++now);
      std::fill(pages.begin() + a, pages.begin() + b + 1, now);
    };
    auto check = [&](uint32_t a, uint32_t b, uint64_t age) {
      bool clean = std::none_of(pages.begin() + a, pages.begin() + b + 1,
                                [&](auto value) { return value > age; });
      assert(groups.unchanged(pages.data(), a, b, age) == clean);
    };
    constexpr auto last = ShadowGroups::pages - 1;
    check(0, last, 0);
    write(15, 16);
    check(0, 14, 0);
    check(17, 31, 0);
    check(1, 15, now - 1);
    check(16, 34, now - 1);
    write(last - 35, last);
    check(last - 63, last - 36, now - 1);
    check(last, last, now - 1);
    check(0, last, now);
    std::mt19937 rng(907);
    for (unsigned n = 0; n < 20000; ++n) {
      uint32_t a = (n & 1 ? last - 255 : 0) + rng() % 256;
      auto b = std::min(last, a + uint32_t(rng() % (n % 5 ? 8 : 80)));
      if (n % 3) write(a, b);
      check(a, b, now - rng() % 32);
      check(a > 16 ? a - 16 : 0, a, now);
    }
  }
  {
    static_assert(!LinearPlane::fits(0, 1, 512, 512));
    static_assert(!LinearPlane::fits(256, 0, 512, 512));
    static_assert(!LinearPlane::fits(256, 3, 255, 1024));
    static_assert(!LinearPlane::fits(256, ~0u, ~0u, 1ull << 32));
    std::mt19937 random(33);
    for (unsigned i = 0; i < 2048; ++i) {
      unsigned w = 1 + random()%640, h = 1 + random()%256;
      unsigned pitch = w + ((i & 1) ? random()%384 : 0);
      const unsigned n = (h-1)*pitch + w;
      std::vector<uint8_t> src(n+1), dst(w*h+2, 0xaa);
      assert(!LinearPlane::fits(w, h, pitch, n-1));
      assert(LinearPlane::fits(w, h, pitch, n));
      for (unsigned j = 1; j <= n; ++j) src[j] = uint8_t(j * 77 + (j >> 7));
      LinearPlane::copy(dst.data()+1, src.data()+1, w, h, pitch);
      assert(dst.front() == 0xaa && dst.back() == 0xaa);
      for (unsigned row = 0; row < h; ++row)
        assert(!std::memcmp(dst.data()+1+row*w, src.data()+1+row*pitch, w));
    }
  }
  {
    struct Image { unsigned width, height, id; };
    IdlePlanes<Image> reuse;
    static_assert(reuse.eligible(512, 256, 1, 0xa00));
    static_assert(!reuse.eligible(512, 257, 1, 0xa00));
    static_assert(!reuse.eligible(256, 512, 2, 0xa00));
    static_assert(!reuse.eligible(256, 512, 1, 0x688));
    static_assert(!reuse.eligible(0, 512, 1, 0xa00));
    static_assert(!reuse.eligible(~0u, ~0u, 1, 0xa00));
    for (unsigned i = 0; i < 4; ++i)
      reuse.retire(std::make_unique<Image>(Image{64, 32, i}), 12+i);
    assert(!reuse.take(32, 64));
    reuse.expire(102);
    assert(reuse.take(64, 32)->id == 0);
    reuse.expire(104);
    assert(reuse.take(64, 32)->id == 2);
    assert(!reuse.take(64, 32));
    reuse.retire(std::make_unique<Image>(Image{64, 32, 5}), 200);
    reuse.expire(1);
    assert(!reuse.take(64, 32));
  }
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
  // Keep a stale bit across an entire 16-bit stamp cycle. Neither
  // the wrap nor the first partial write may resurrect its neighbour.
  for (uint32_t i = 0; i < 65535; ++i) reads.reset();
  assert(!reads.overlaps(512u << 10, 1));
  assert(!reads.mark((512u << 10) + 256, 1));
  assert(!reads.overlaps(512u << 10, 1));
  assert(reads.mark((512u << 10) + 256, 65536));
  assert(reads.overlaps((512u << 10) + 65536, 1));
  assert(!reads.overlaps((512u << 10) + 65536 + 256, 1));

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
