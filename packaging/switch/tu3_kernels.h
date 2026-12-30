#pragma once

#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include "native_math.h"

namespace ng2::nx {
// Limit the C library paths to the ordinary virtual heaps. A physical
// address can have several distinct virtual aliases in the guest.
constexpr bool OrdinaryRange(uint32_t p, uint32_t n) {
  return p >= 0x10000 && p < 0xa0000000u && n <= 0xa0000000u - p;
}
// Particle objects also live in the E0 heap. Translate those through
// guest::Virtual (including its host-page offset). Only one side of
// each copy is allowed there. Keep ordinary heap operations unchanged.
constexpr bool EffectRange(uint32_t p, uint32_t n) {
  return OrdinaryRange(p, n) ||
         (p >= 0xe0000000u && p < 0xffd00000u && n <= 0xffd00000u - p);
}
constexpr bool Separate(uint32_t a, uint32_t n, uint32_t b, uint32_t m) {
  return a <= b ? b - a >= n : a - b >= m;
}
inline uint32_t BigWord(const uint8_t* p) {
  uint32_t v;
  std::memcpy(&v, p, 4);
  return __builtin_bswap32(v);
}
inline void PutBigWord(uint8_t* p, uint32_t v) {
  v = __builtin_bswap32(v);
  std::memcpy(p, &v, 4);
}

// The 2- and 4-byte cases use the original guest access widths, including
// the alignment peel and address translation for every affected byte.
// Restrict bulk copies to ordinary heaps with no physical aliases.
constexpr bool CanCopyWords(uint32_t dst, uint32_t src, uint32_t bytes) {
  if (bytes == 2 || bytes == 4) return true;
  return bytes >= 8 && OrdinaryRange(dst, bytes) && OrdinaryRange(src, bytes) &&
         ((bytes == 8 && dst < src) || Separate(dst, bytes, src, bytes));
}

// TU3 forward copy at 83979FF8. Only the alignment peel changes r5.
// Preserve the last assembled word and each assembly temporary.
template<class Context, class Output, class Input>
inline void CopyWords(Context& ctx, Output out, Input in) {
  const auto dst = uint32_t(ctx.r3.u64), src = uint32_t(ctx.r4.u64), bytes = uint32_t(ctx.r5.u64);
  const uint32_t peel = (-dst) & 3;
  if (bytes == 2) {
    *out(0) = *in(0);
    *out(1) = *in(1);
  } else if (bytes == 4) {
    if (!peel) {
      if (src & 3) {
        const uint32_t low = *in(3);
        ctx.r8.u64 = *in(2);
        ctx.r9.u64 = *in(1);
        ctx.r10.u64 = *in(0);
        ctx.r7.u64 = low | (ctx.r8.u64 << 8) | (ctx.r9.u64 << 16) | (ctx.r10.u64 << 24);
      } else {
        ctx.r7.u64 = BigWord(in(0));
      }
      PutBigWord(out(0), uint32_t(ctx.r7.u64));
    } else {
      // Forward order matters for overlapping shifts.
      for (unsigned i = 0; i < 4; ++i) *out(i) = *in(i);
    }
  } else {
    const auto* last = in(bytes - ((bytes - peel) & 3) - 4);
    ctx.r7.u64 = BigWord(last);
    if ((src ^ dst) & 3) {
      ctx.r8.u64 = last[2];
      ctx.r9.u64 = last[1];
      ctx.r10.u64 = last[0];
    }
    if (bytes == 8) {
      // An overlapping left shift cannot overwrite a future input byte.
      uint64_t pair;
      std::memcpy(&pair, in(0), 8);
      std::memcpy(out(0), &pair, 8);
    } else {
      std::memcpy(out(0), in(0), bytes);
    }
  }
  ctx.r4.u64 += bytes;
  ctx.r5.u64 -= bytes < peel ? bytes : peel;
  ctx.r6.u64 = ctx.r3.u64 + bytes;
}

#ifdef __aarch64__
inline void StoreFloats(uint8_t* p, float32x4_t v) {
  vst1q_u8(p, vrev32q_u8(vreinterpretq_u8_f32(v)));
}

// TU3 copies the same four rows to its scratch stack once per transformed
// point. Keep both source vectors live until the last matrix read.
template<bool Pair>
inline void TransformPoints(uint8_t* out, const uint8_t* matrix, const uint8_t* src) {
  const auto x = BigFloats(matrix), y = BigFloats(matrix + 16);
  const auto z = BigFloats(matrix + 32), t = BigFloats(matrix + 48);
  auto point = [&](float32x4_t p) {
    auto v = Blend(z, vdupq_laneq_f32(p, 2), t);
    v = Blend(vdupq_laneq_f32(p, 1), y, v);
    v = Blend(vdupq_laneq_f32(p, 0), x, v);
    return vsetq_lane_f32(1.f, v, 3);
  };
  auto a = point(BigFloats(src));
  if constexpr (Pair)
    StoreFloats(out + 16, point(BigFloats(src + 16)));
  else
    vst1q_u8(out + 16, vld1q_u8(src + 16));
  StoreFloats(out, a);
}

// The six transform callbacks selected by sub_8380CEB8 build
// a world matrix using position, scale, rotation, and optionally a
// quaternion. The camera, material and opacity are applied later.
// Keep only value copies. An emitter can recycle its object at any time.
struct EffectMatrices {
  struct Key {
    uint32_t type;
    std::array<uint32_t, 16> values;
    bool operator==(const Key&) const = default;
  };
  struct Entry {
    Key key;
    uint8_t matrix[64];
  };
  std::array<std::array<Entry, 2>, 256> pairs{};
  struct Probe { Entry* entry; bool hit; };
  Probe lookup(const Key& key) {
    const auto& v = key.values;
    const auto mix = __builtin_bswap32(v[0] ^ std::rotl(v[2], 11) ^ std::rotl(v[1], 17) ^ v[9]);
    auto& pair = pairs[(mix * 0x9e3779b1u) >> 24];
    for (auto& e : pair) if (key == e.key) return {&e, true};
    return {&pair[pair[0].key.type && (!pair[1].key.type || (mix & 2))], false};
  }
};

// sub_824C1828 transforms the emitter attachment point. V1 uses
// reversed PPC vector lanes. The W input is overwritten before the
// three multiplies and does not contribute to the output.
inline float32x4_t SprayOrigin(const uint8_t* src, const uint8_t* matrix) {
  const auto p = BigFloats(src);
  auto t = Blend(BigFloats(matrix + 32), vdupq_laneq_f32(p, 2), BigFloats(matrix + 48));
  t = Blend(vdupq_laneq_f32(p, 1), BigFloats(matrix + 16), t);
  t = Blend(vdupq_laneq_f32(p, 0), BigFloats(matrix), t);
  const auto reversed = vrev64q_f32(t);
  return vextq_f32(reversed, reversed, 2);
}

// sub_8380D048 shares one 192-byte particle header across emitters.
// Leave the list, collision response, RNG, emission and release to TU3.
struct ParticleStep {
  static constexpr unsigned bytes = 192;
  float opacity = 0;
  uint32_t next = 0;
  float dt = 0, half = 0, growth = 0;

  // Scalar PPC calculations run with gradual underflow. Do not write
  // the particle until both ramps are known to be supported.
  bool prepare(const uint8_t* p, const uint8_t* tick) {
    const auto age = BigWord(p + 160);
    next = age;
    if (int32_t(age) < 0) {
      next += BigWord(tick + 8);
      opacity = 0.f;
    } else {
      const auto end = BigWord(p + 164);
      const auto remaining = BigWord(p + 4), fade = BigWord(p + 168);
      const auto modes = BigWord(p + 172);
      auto ramp = [](uint32_t n, uint32_t d, unsigned mode) {
        if (!d) return 1.f;
        const float t = float(double(float(n)) / double(float(d)));
        return mode == 1 ? t*t : t;
      };
      float a = 1.f, b = 1.f;
      if (int32_t(age) <= int32_t(end)) {
        if (modes >> 16 == 2) return false;
        a = ramp(age, end, modes >> 16);
        next += BigWord(tick + 8);
      }
      if (int32_t(remaining) >= 0 && int32_t(remaining) < int32_t(fade)) {
        if ((modes & 65535) == 2) return false;
        b = ramp(remaining, fade, modes & 65535);
      }
      opacity = a < b ? a : b;
    }
    if (int32_t(next) > 0) {
      dt = std::bit_cast<float>(BigWord(tick + 4));
      const float rate = std::bit_cast<float>(BigWord(p + 180));
      half = dt * .5f;
      growth = rate * dt;
    }
    return true;
  }

  // A stationary decal may still have a changing lifetime and tint. Cache
  // only proven fixed points of the 6 transform vectors. Match the drag
  // and time inputs by bits too, including signed zero. A pointer alone
  // never identifies a particle across spawns.
  struct Rest {
    uint32_t time, scale, drag;
    bool valid = false;
    // Velocity and spin/growth rates are checked bitwise for +0 on
    // entry and after a miss. Store only the other four VMX vectors.
    uint8_t transform[64];
    void capture(const uint8_t* p) {
      std::memcpy(transform, p + 16, 16);
      std::memcpy(transform + 16, p + 48, 32);
      std::memcpy(transform + 48, p + 96, 16);
    }
    bool same(const uint8_t* p) const {
      const auto diff = [&](unsigned i, unsigned j) {
        return veorq_u8(vld1q_u8(transform + i), vld1q_u8(p + j));
      };
      return !vmaxvq_u8(vorrq_u8(vorrq_u8(diff(0,16), diff(16,48)),
                                  vorrq_u8(diff(32,64), diff(48,96))));
    }
  };
  static bool stationary(const uint8_t* p) {
    // Nearly all flying particles can bypass the table with a single load.
    return !vmaxvq_u8(vorrq_u8(vld1q_u8(p + 32), vld1q_u8(p + 80)));
  }
  bool update(uint8_t* p, Rest& entry) const {
    if (int32_t(next) <= 0 || !stationary(p)) { apply(p); return false; }
    return updateStationary(p, entry);
  }
  // The hook has already checked both zero vectors before allocating TLS.
  bool updateStationary(uint8_t* p, Rest& entry) const {
    const auto t = std::bit_cast<uint32_t>(dt), s = std::bit_cast<uint32_t>(growth), d = BigWord(p + 124);
    if (entry.valid && entry.time == t && entry.scale == s && entry.drag == d && entry.same(p)) {
      PutBigWord(p + 160, next);
      PutBigWord(p + 12, std::bit_cast<uint32_t>(opacity));
      StoreFloats(p + 112, Blend(BigFloats(p + 128), vdupq_n_f32(dt), BigFloats(p + 112)));
      return true;
    }
    entry.capture(p);
    apply(p);
    entry.valid = stationary(p) && entry.same(p);
    entry.time = t;
    entry.scale = s;
    entry.drag = d;
    return false;
  }

  // VMX has separate, flush-to-zero multiplies and adds. In particular
  // the old and new velocities are both used, including during growth.
  void apply(uint8_t* p) const {
    PutBigWord(p + 160, next);
    PutBigWord(p + 12, std::bit_cast<uint32_t>(opacity));
    if (int32_t(next) <= 0) return;
    const auto zero = vdupq_n_f32(0), step = vdupq_n_f32(dt), h = vdupq_n_f32(half);
    const auto vel = BigFloats(p + 32), angles = BigFloats(p + 96), color = BigFloats(p + 112);
    const auto gravity = vmulq_f32(vsetq_lane_f32(1.f, zero, 1), vdupq_laneq_f32(angles, 3));
    const auto drag = vmulq_f32(vel, vdupq_laneq_f32(color, 3));
    const auto accel = vsubq_f32(vsubq_f32(BigFloats(p + 48), gravity), drag);
    const auto speed = Blend(accel, step, vel);
    StoreFloats(p + 32, speed);
    StoreFloats(p + 16, Blend(vaddq_f32(vel, speed), h, BigFloats(p + 16)));
    const auto rate = BigFloats(p + 80), size = BigFloats(p + 64);
    const auto updated = vaddq_f32(rate, vdupq_n_f32(growth));
    StoreFloats(p + 80, vcombine_f32(vget_low_f32(updated), vget_high_f32(rate)));
    auto grown = Blend(vaddq_f32(rate, updated), h, size);
    grown = vbslq_f32(vcgtq_f32(grown, zero), grown, zero);
    StoreFloats(p + 64, vcombine_f32(vget_low_f32(grown), vget_high_f32(size)));
    const auto spin = vcombine_f32(vget_high_f32(rate), vget_high_f32(zero));
    StoreFloats(p + 96, Blend(spin, step, angles));
    StoreFloats(p + 112, Blend(BigFloats(p + 128), step, color));
  }
};

// The PPC audio path widens each product to double and rounds after
// each multiply-add. Single precision FMLA can differ at halfway cases.
inline float32x4_t AudioMad(double factor, float32x4_t v, float32x4_t add) {
  auto lo = vfmaq_n_f64(vcvt_f64_f32(vget_low_f32(add)), vcvt_f64_f32(vget_low_f32(v)), factor);
  auto hi = vfmaq_n_f64(vcvt_high_f64_f32(add), vcvt_high_f64_f32(v), factor);
  return vcombine_f32(vcvt_f32_f64(lo), vcvt_f32_f64(hi));
}

// Three read heads feed two output channels in TU3's reverb mixer.
// No head may depend on a sample produced earlier in the same vector.
inline bool MixEligible(const uint8_t* p) {
  if (BigWord(p + 36) > 2048 - 256) return false;
  for (unsigned tap = 0; tap < 3; ++tap) {
    const auto distance = BigWord(p + 12 * tap) & 2047;
    if (distance && distance < 4) return false;
  }
  return true;
}
inline void MixBlock(uint8_t* state, const uint8_t* input, uint8_t* left, uint8_t* right) {
  const unsigned start = BigWord(state + 36);
  auto* ring = state + 44;
  auto read = [&](unsigned head) {
    if (head <= 2044) return BigFloats(ring + 4 * head);
    uint8_t tmp[16];
    const unsigned n = 4 * (2048 - head);
    std::memcpy(tmp, ring + 4 * head, n);
    std::memcpy(tmp + n, ring, 16 - n);
    return BigFloats(tmp);
  };
  const auto a = start - BigWord(state);
  const auto b = start - BigWord(state + 12);
  const auto c = start - BigWord(state + 24);
  const float gainA = vgetq_lane_f32(BigFloats(state), 1);
  const float gainB = vgetq_lane_f32(BigFloats(state + 12), 1);
  const float gainC = vgetq_lane_f32(BigFloats(state + 24), 1);
  std::memcpy(left, state + 8, 4);
  std::memcpy(right, state + 32, 4);
  for (unsigned i = 0; i < 256; i += 4) {
    auto first = vmulq_n_f32(read((a + i) & 2047), gainA);
    auto l = AudioMad(gainB, read((b + i) & 2047), first);
    auto r = vmulq_n_f32(read((c + i) & 2047), gainC);
    vst1q_u8(ring + 4 * (start + i), vld1q_u8(input + 4 * i));
    StoreFloats(left + 4 + 4 * i, l);
    StoreFloats(right + 4 + 4 * i, r);
  }
  std::memcpy(state + 8, left + 1024, 4);
  std::memcpy(state + 32, right + 1024, 4);
  PutBigWord(state + 36, (start + 256) & 2047);
}

// The 512-sample delay line advances in blocks of 256. Delay values
// 1..3 need a previous result in the same vector and use TU3.
inline bool DelayEligible(uint32_t pos, uint32_t delay) {
  return (pos == 0 || pos == 256) && delay >= 4 && delay < 512;
}
inline void DelayBlock(uint8_t* state, uint8_t* samples, uint32_t pos, uint32_t delay) {
  const auto params = BigFloats(state);
  const double feed = vgetq_lane_f32(params, 1), feedback = vgetq_lane_f32(params, 2);
  auto* ring = state + 24;
  uint32_t read = (pos - delay) & 511;
  uint32_t first;
  std::memcpy(&first, state + 12, 4);
  // The first output came from the previous block. The last output
  // belongs to the next block as well as the extra sample at index 256.
  for (unsigned i = 0; i < 256; i += 4) {
    float32x4_t prev;
    if (read <= 508) {
      prev = BigFloats(ring + 4 * read);
    } else {
      uint8_t tmp[16];
      const auto n = 4 * (512 - read);
      std::memcpy(tmp, ring + 4 * read, n);
      std::memcpy(tmp + n, ring, 16 - n);
      prev = BigFloats(tmp);
    }
    const auto value = AudioMad(feedback, prev, BigFloats(samples + 4 * i));
    StoreFloats(ring + 4 * (pos + i), value);
    const auto filtered = vrev32q_u8(vreinterpretq_u8_f32(AudioMad(feed, value, prev)));
    const auto bytes = vreinterpretq_u32_u8(filtered);
    vst1q_u8(samples + 4 * i, vreinterpretq_u8_u32(vextq_u32(vdupq_n_u32(first), bytes, 3)));
    first = vgetq_lane_u32(bytes, 3);
    read = (read + 4) & 511;
  }
  std::memcpy(state + 12, &first, 4);
  std::memcpy(samples + 1024, &first, 4);
  PutBigWord(state + 16, pos ^ 256);
}
#endif
}  // namespace ng2::nx
