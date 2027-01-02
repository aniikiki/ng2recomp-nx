#pragma once

#include <algorithm>
#include <bit>
#include <cfenv>
#include <cstdint>
#include <cstring>
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace ng2::nx {

// The paired lighting programs normally test both inputs to every
// Xenos multiply. When one input is the same for every vertex, validate
// those lanes once in the CPU register snapshot. No floating point
// operations on unchecked values, including subnormal coefficients.
struct DirectionalLight {
  static constexpr bool diffuseOnly(uint64_t vs) {
    return vs == 0x50fbc464c050f4dcULL || vs == 0x776907c0bbff3a2cULL;
  }

  // A bit selects the matching point-light slot, not a prefix length.
  // Only active rows need the X normal and Y zero/subnormal proof.
  static bool attenuation(const uint32_t* regs, uint32_t mask) {
    if (!regs || mask > 15) return false;
    for (; mask; mask &= mask - 1) {
      const auto* row = regs + (104 + __builtin_ctz(mask)) * 4;
      if ((row[0] & 0x7fffffffu) - 0x00800000u >= 0x7f000000u ||
          (row[1] & 0x7f800000u)) return false;
    }
    return true;
  }

  struct Points {
    bool quadratic;
    bool bounded;
  };

  // The full curves use either a*d*d + (b*d + c) or the lit strip's
  // (a*s + b*sqrt(s)) + c for s >= 0. Keep each shader's add order.
  // Even for b < 0, b^2 <= 2ac keeps the denominator >= c/2 before
  // rounding. Cancellation is bounded since |bd| <= (a*d*d+c)/sqrt(2).
  // Compare exact binary32 products in binary64 after excluding tiny,
  // infinite and NaN inputs. No arithmetic on unvalidated register bits.
  static bool safeCurve(const uint32_t* row) {
    auto safe = [](uint32_t v) { return v >= 0x37800000u && v <= 0x47800000u; };
    if (!(row[1] >> 31) || !safe(row[1] & 0x7fffffffu) || !safe(row[0]) || !safe(row[2])) return false;
    float a[3];
    std::memcpy(a, row, sizeof(a));
    return double(a[1]) * a[1] <= 2.0 * a[0] * a[2];
  }

  // |Position.yz|, Position.w, attenuation.x and attenuation.z must
  // be in [2^-16, 2^16]. Linear attenuation and RGB also accept +0.
  // For these Y and Z values the difference from a binary32 world
  // coordinate can never be a nonzero subnormal. X remains unrestricted.
  // Inside the existing radius test this keeps the denominator finite
  // and positive. Disabled lights and unused lanes impose no constraints.
  static Points points(const uint32_t* regs, uint32_t mask, bool signedCurve = false) {
    if (!regs || mask > 15) return {false, false};
    constexpr uint32_t low = 0x37800000u, high = 0x47800000u;
    uint32_t linear = 0;
#if defined(__aarch64__) && defined(__ARM_NEON)
    auto inRange = [](uint32x4_t v) {
      return vcleq_u32(vsubq_u32(v, vdupq_n_u32(low)), vdupq_n_u32(high - low));
    };
    uint32x4_t valid = vdupq_n_u32(~0u);
    for (unsigned bits = mask; bits; bits &= bits - 1) {
      const unsigned offset = __builtin_ctz(bits) * 4;
      const auto* row = regs + offset;
      const auto position = vandq_u32(vld1q_u32(row + 96 * 4),
                                     uint32x4_t{0, 0x7fffffffu, 0x7fffffffu, ~0u});
      valid = vandq_u32(valid, inRange(vsetq_lane_u32(low, position, 0)));
      auto a = vsetq_lane_u32(low, vld1q_u32(row + 104 * 4), 3);
      if (signedCurve && (vgetq_lane_u32(a, 1) >> 31) && safeCurve(row + 104 * 4))
        a = vandq_u32(a, uint32x4_t{~0u, 0x7fffffffu, ~0u, ~0u});
      linear |= vgetq_lane_u32(a, 1);
      const auto allowZero = vandq_u32(vceqzq_u32(a), uint32x4_t{0, ~0u, 0, 0});
      valid = vandq_u32(valid, vorrq_u32(inRange(a), allowZero));
      const auto rgb = vsetq_lane_u32(0, vld1q_u32(row + 100 * 4), 3);
      valid = vandq_u32(valid, vorrq_u32(inRange(rgb), vceqzq_u32(rgb)));
    }
    if (!vminvq_u32(valid)) return {attenuation(regs, mask), false};
#else
    auto inRange = [](uint32_t v) { return v >= low && v <= high; };
    for (unsigned bits = mask; bits; bits &= bits - 1) {
      const auto* row = regs + __builtin_ctz(bits) * 4;
      const auto* a = row + 104 * 4;
      const auto* rgb = row + 100 * 4;
      const auto* pos = row + 96 * 4;
      if (!inRange(pos[1] & 0x7fffffffu) || !inRange(pos[2] & 0x7fffffffu) || !inRange(pos[3]) ||
          !inRange(a[0]) || !inRange(a[2]) ||
          (a[1] && !inRange(a[1]) && !(signedCurve && safeCurve(a))))
        return {attenuation(regs, mask), false};
      for (unsigned i = 0; i < 3; ++i)
        if (rgb[i] && !inRange(rgb[i])) return {attenuation(regs, mask), false};
      linear |= a[1];
    }
#endif
    return {linear == 0, true};
  }

  // Match SIGNED_LIGHT_RGB in shaders.py. Only the remaining profiles
  // move the zero selection before multiplying by each light color.
  static constexpr bool positiveRGB(uint64_t vs) {
    return vs != 0x18161e8508c7fb4dULL && vs != 0x628d7474badf8c87ULL &&
           vs != 0x776907c0bbff3a2cULL && vs != 0x9373e6b1b65c15fbULL;
  }

  template<bool planar = false>
  static bool scalar(const uint32_t* regs, bool specular, bool instance, bool positive, bool three = false) {
    if constexpr (planar) if (three || instance || !specular || !positive) return false;
    const auto normal = [](uint32_t x) {
      const auto e = (x >> 23) & 255;
      return e != 0 && e != 255;
    };
    if (!regs || (instance && (regs[32 * 4 + 3] & 0x7f800000u) == 0x7f800000u)) return false;
    if (specular) {
      // Scaling FLT_MAX by at least 2^-119 overflows exp2, and
      // scaling -FLT_MAX by the same exponent underflows it.
      if (regs[67 * 4 + 3] - 0x04000000u >= 0x7b800000u) return false;
      for (int j = 0; j < 3; ++j)
        if (!normal(regs[67 * 4 + j])) return false;
    }
    for (int i = 71; i <= 78; ++i) {
      if (three && (i == 74 || i == 78)) continue;
      for (int j = 0; j < 3; ++j)
        if (planar && i == 74 && j == 2) {
          if (regs[i * 4 + j] & 0x7f800000u) return false;
        } else if (!normal(regs[i * 4 + j]) || (positive && i >= 75 && (regs[i * 4 + j] >> 31))) return false;
      if (i < 75 && (regs[i * 4 + 3] & 0x7f800000u)) return false;
    }
    return true;
  }

  template<bool planar = false>
  static bool eligible(const uint32_t* regs, bool specular, bool instance, bool positive, bool three = false) {
#if defined(__aarch64__) && defined(__ARM_NEON)
    if constexpr (planar) if (three || instance || !specular || !positive) return false;
    if (!regs || (instance && (regs[32 * 4 + 3] & 0x7f800000u) == 0x7f800000u)) return false;
    // Shift out the sign, then check min-normal <= abs(v) < infinity.
    const auto normal = [](uint32x4_t v) {
      const auto biased = vsubq_u32(vshlq_n_u32(v, 1), vdupq_n_u32(0x01000000u));
      return vcltq_u32(biased, vdupq_n_u32(0xfe000000u));
    };
    auto directions = vld4q_u32(regs + 71 * 4);
    if constexpr (planar) {
      // The dedicated shader retains the two additions, substituting
      // +0 only for the product with c74.z. All other lanes still matter.
      if (vgetq_lane_u32(directions.val[2], 3) & 0x7f800000u) return false;
      directions.val[2] = vsetq_lane_u32(0x3f800000u, directions.val[2], 3);
    }
    const auto colors = vld4q_u32(regs + 75 * 4);
    auto valid = vcltq_u32(vshlq_n_u32(directions.val[3], 1), vdupq_n_u32(0x01000000u));
    for (int j = 0; j < 3; ++j) {
      valid = vandq_u32(valid, normal(directions.val[j]));
      const auto rgb = colors.val[j];
      const auto positiveNormal = vcltq_u32(vsubq_u32(rgb, vdupq_n_u32(0x00800000u)),
                                            vdupq_n_u32(0x7f000000u));
      valid = vandq_u32(valid, positive ? positiveNormal : normal(rgb));
    }
    if (specular) {
      const auto material = vld1q_u32(regs + 67 * 4);
      if (vgetq_lane_u32(material, 3) - 0x04000000u >= 0x7b800000u) return false;
      valid = vandq_u32(valid, normal(material));
    }
    // The specular exponent in lane 3 was checked separately above.
    return vminvq_u32(three ? vsetq_lane_u32(~0u, valid, 3) : valid) != 0;
#else
    return scalar<planar>(regs, specular, instance, positive, three);
#endif
  }
};

// Additional TU3 constants shared across the vertices of one draw.
// Checks select a shader only. Never change the guest register bank.
struct ProjectionLight {
  enum class Hemisphere : uint8_t { Dynamic, AxisY, Identity, Upright };
  uint8_t first;
  Hemisphere hemi;
  bool ambient;

  // Only the packed meshes project from c21. The shader table verifies
  // this mapping for each program. A nonzero 11/11/10 component has
  // magnitude >= 1/1023. The bounds keep products and sums out of the
  // subnormal range, including cancellation between two close values.
  constexpr bool packedShadow() const { return first == 21; }
  static constexpr uint32_t directionMin = 0x27800000u;  // 2^-48
  static constexpr uint32_t directionMax = 0x44800000u;  // 2^10

  static constexpr ProjectionLight profile(uint64_t vs) {
    switch (vs) {
      case 0x928fe7bf0651686bULL:  // instances
      case 0xe70e22c9b3ad0486ULL:
      case 0xd03a50e8a124940eULL:
        return {29, Hemisphere::AxisY, true};
      case 0x7d7b9634653fdb27ULL:
      case 0xc0a01b9997dac5c8ULL:
        return {29, Hemisphere::Dynamic, true};
      case 0x50fbc464c050f4dcULL:
      case 0x63dba211f09cfa2eULL:
      case 0x736d6a13f0311afdULL:
      case 0x776907c0bbff3a2cULL:
        return {21, Hemisphere::Identity, true};
      case 0xd7a4920fb48702d3ULL:
        return {21, Hemisphere::Identity, false};
      case 0x628d7474badf8c87ULL:
      case 0xcf9def7451f09e23ULL:
        return {21, Hemisphere::Upright, true};
      case 0x18161e8508c7fb4dULL:
      case 0x9373e6b1b65c15fbULL:
        return {21, Hemisphere::Dynamic, true};
      default:
        return {};
    }
  }

  bool scalar(const uint32_t* regs, bool shadow = false, bool instance = false) const {
    if (!first || !regs) return false;
    auto normal = [](uint32_t v) {
      const uint32_t a = v & 0x7fffffff;
      return a >= 0x00800000 && a < 0x7f800000;
    };
    // Both LPB and WLPB start at c8. The mesh version adds c11
    // directly. Instances multiply c11 by one and also use column W.
    if (shadow) {
      if (packedShadow()) {
        for (unsigned j = 0; j < 3; ++j) {
          const auto a = regs[150 * 4 + j] & 0x7fffffffu;
          if (a && (a < directionMin || a > directionMax)) return false;
        }
      }
      for (unsigned i = 0; i < (instance ? 16u : 12u); ++i) {
        if (i == 4) continue;
        const auto v = regs[8 * 4 + i];
        if (i % 4 == 3 && i < 12) {
          if (instance && (v & 0x7f800000u)) return false;
        } else if (!normal(v)) return false;
      }
    }
    // Projection row 1.x stays dynamic. It is often zero.
    for (unsigned i = 0; i < 12; ++i)
      if (i != 4 && !normal(regs[first * 4 + i])) return false;
    if (ambient)
      for (unsigned j = 0; j < 3; ++j)
        if (!normal(regs[69 * 4 + j])) return false;
    if (hemi != Hemisphere::Dynamic) {
      for (unsigned i = 0; i < 12; ++i) {
        if (hemi == Hemisphere::AxisY && i % 4 != 1) continue;
        if (hemi == Hemisphere::Upright && i / 4 != 1 && i % 2 == 0) continue;
        const uint32_t v = regs[4 * 4 + i];
        if (i % 5 == 0 ? v != 0x3f800000 : (v & 0x7f800000) != 0) return false;
      }
    }
    return true;
  }

  bool eligible(const uint32_t* regs, bool shadow = false, bool instance = false) const {
#if defined(__aarch64__) && defined(__ARM_NEON)
    if (!first || !regs) return false;
    const auto magnitude = [](uint32x4_t v) { return vshlq_n_u32(v, 1); };
    const auto normal = [&](uint32x4_t v) {
      const auto x = vsubq_u32(magnitude(v), vdupq_n_u32(0x01000000u));
      return vcltq_u32(x, vdupq_n_u32(0xfe000000u));
    };
    constexpr uint32_t one = 0x3f800000;
    auto p = regs + first * 4;
    auto valid = vandq_u32(normal(vld1q_u32(p)), normal(vld1q_u32(p + 8)));
    valid = vandq_u32(valid, normal(vsetq_lane_u32(one, vld1q_u32(p + 4), 0)));
    if (shadow) {
      if (packedShadow()) {
        auto d = magnitude(vld1q_u32(regs + 150 * 4));
        d = vsetq_lane_u32(0, d, 3);
        const auto delta = vsubq_u32(d, vdupq_n_u32(directionMin << 1));
        const auto inside = vcleq_u32(delta, vdupq_n_u32((directionMax - directionMin) << 1));
        valid = vandq_u32(valid, vorrq_u32(vceqzq_u32(d), inside));
      }
      const auto cols = vld4q_u32(regs + 8 * 4);
      auto xyz = vandq_u32(normal(vsetq_lane_u32(one, cols.val[0], 1)),
                          vandq_u32(normal(cols.val[1]), normal(cols.val[2])));
      if (instance) {
        const auto w = cols.val[3];
        xyz = vandq_u32(xyz, vcltq_u32(magnitude(vsetq_lane_u32(0, w, 3)), vdupq_n_u32(0x01000000u)));
        if (!vgetq_lane_u32(normal(w), 3)) return false;
      } else {
        xyz = vsetq_lane_u32(~0u, xyz, 3);
      }
      valid = vandq_u32(valid, xyz);
    }
    if (ambient)
      valid = vandq_u32(valid, normal(vsetq_lane_u32(one, vld1q_u32(regs + 69 * 4), 3)));
    if (hemi == Hemisphere::AxisY) {
      if (regs[21] != one || ((regs[17] | regs[25]) & 0x7f800000)) return false;
    } else if (hemi == Hemisphere::Upright) {
      // Rows c4 and c6 retain arbitrary XZ coefficients. The middle
      // row must be (0,1,0,0) and the other YW lanes must be tiny.
      const uint32_t off = regs[17] | regs[19] | regs[20] | regs[22] | regs[23] | regs[25] | regs[27];
      if (regs[21] != one || (off & 0x7f800000u)) return false;
    } else if (hemi == Hemisphere::Identity) {
      const auto x = vld1q_u32(regs + 16), y = vld1q_u32(regs + 20), z = vld1q_u32(regs + 24);
      if (vgetq_lane_u32(x, 0) != one || vgetq_lane_u32(y, 1) != one || vgetq_lane_u32(z, 2) != one)
        return false;
      const auto off = vorrq_u32(vsetq_lane_u32(0, x, 0),
                                 vorrq_u32(vsetq_lane_u32(0, y, 1), vsetq_lane_u32(0, z, 2)));
      valid = vandq_u32(valid, vcltq_u32(magnitude(off), vdupq_n_u32(0x01000000u)));
    }
    return vminvq_u32(valid) != 0;
#else
    return scalar(regs, shadow, instance);
#endif
  }
};

// Each listed triangle strip has its original pipeline and up to two
// optional lighting programs. The first keeps lights 1-2 dynamic and
// requires 3-4 off. The second requires 1-3 on and keeps 4 dynamic.
// All other flag patterns and stream formats take the original program.
struct LightingVertex {
  static constexpr uint32_t mask = 0x19ee, endian = 2, count = 13;
  static constexpr uint32_t threeMask = 0xfee, threeBits = 0xe00, variants = 2;
  uint64_t vertex, pixel;
  uint32_t flags;
  bool slot94;
  struct Program {
    const uint8_t* code;
    uint32_t size;
  } programs[variants];
  uint64_t alternate = 0;

  constexpr bool accepts(uint64_t vs, uint64_t ps) const {
    return vs == vertex && ps && (ps == pixel || ps == alternate);
  }

  constexpr uint32_t select(uint32_t bits, uint32_t w94, uint32_t w95) const {
    if ((w95 & 3) != endian || (slot94 && (w94 & 3) != endian)) return variants;
    if ((bits & mask) == flags) return 0;
    if ((bits & threeMask) == (flags | threeBits)) return 1;
    return variants;
  }
};

// The optional instance shader reuses the three-term camera distance
// for reflected light and both fog ramps. The original directional
// pipeline stays available when any of these TU3 conditions changes.
struct InstanceFog {
  // The one-, two- and three-light variants fold the last light. The
  // four-light variant folds the last two. The radius and final +0
  // still run. Check exactly the corresponding RGB rows, ignoring W.
  static bool zeroTail(const uint32_t* regs, unsigned lights) {
    if (!regs || !lights || lights > 4) return false;
    auto empty = [](const uint32_t* rgb) {
      return !((rgb[0] | rgb[1] | rgb[2]) & 0x7f800000u);
    };
    const auto* last = regs + (99 + lights) * 4;
    return empty(last) && (lights != 4 || empty(last - 4));
  }

  // Fade-only particle programs export COLOR1.w. The distance and
  // opacity depend on c43 and c44.xy, never on either RGB endpoint.
  static bool alphaRamp(const uint32_t* fog) {
    if (!fog) return false;
    // A near plane at or below -1 makes the first distance difference
    // at least 1 for every finite vertex. Positive normal c44.x keeps
    // its product outside mulz's subnormal range.
    if (fog[0] < 0xbf800000u || fog[0] >= 0xff800000u ||
        fog[1] < 0x00800000u || fog[1] >= fog[2] || fog[2] >= 0x7f800000u ||
        fog[3] < 0x00800000u || fog[3] > 0x3f800000u) return false;
    // In the middle interval a finite nonzero sqrt is in [2^-75, 2^64].
    // A nonzero difference from c43.y is at least 2^-99. Bounding
    // c44.y keeps the product finite and either zero or normal.
    return fog[5] >= 0x32800000u && fog[5] <= 0x4f800000u &&
           fog[4] >= 0x00800000u && fog[4] < 0x7f800000u;
  }

  static bool ramps(const uint32_t* fog, bool colored = false) {
    if (!alphaRamp(fog)) return false;
    if ((fog[12] | fog[13] | fog[14]) != 0) {
      if (!colored) return false;
      // A nonzero difference of these two colors is normal. Middle
      // RGB remains strictly positive, including when the weight is 0.
      for (unsigned i = 0; i < 3; ++i) {
        auto channel = [](uint32_t v) { return v >= 0x37800000u && v <= 0x47800000u; };
        if (!channel(fog[8+i]) || (fog[12+i] && !channel(fog[12+i]))) return false;
      }
    }
    auto positive = [](uint32_t word) { return word - 0x00800000u < 0x7f000000u; };
    return positive(fog[8]) && positive(fog[9]) && positive(fog[10]);
  }

  enum class Particle { generic, simple, colored };
  static Particle particle(const uint32_t* fog, bool fade, bool allowColored) {
    if (fade) return alphaRamp(fog) ? Particle::simple : Particle::generic;
    if (!ramps(fog, allowColored)) return Particle::generic;
    return (fog[12] | fog[13] | fog[14]) ? Particle::colored : Particle::simple;
  }

  static bool valid(const uint32_t* regs, unsigned lights) {
    return regs && lights <= 4 && regs[16 * 4 + 3] == 0x3f800000u && ramps(regs + 43 * 4);
  }

  static bool simple(const uint32_t* regs, unsigned lights) {
    if (!regs || lights > 4) return false;
    for (unsigned i = 0; i < lights; ++i)
      if (regs[(104 + i) * 4 + 1] & 0x7f800000u) return false;
    return true;
  }

  static bool eligible(const uint32_t* regs, unsigned lights) {
    return valid(regs, lights) && simple(regs, lights);
  }
};

// The quad reads two world and two projection rows. A horizontal
// billboard can have c21.y equal to zero, so that lane keeps mulz.
struct QuadTransform {
  static bool scalar(const uint32_t* regs) {
    if (!regs) return false;
    for (unsigned i = 0; i < 8; ++i) {
      if (i % 4 != 3 && !(regs[i] & 0x7f800000u)) return false;
      if (i != 1 && !(regs[21 * 4 + i] & 0x7f800000u)) return false;
    }
    return true;
  }

  static bool eligible(const uint32_t* regs) {
#if defined(__aarch64__) && defined(__ARM_NEON)
    if (!regs) return false;
    auto magnitude = [](const uint32_t* row) { return vshlq_n_u32(vld1q_u32(row), 1); };
    auto world = vminq_u32(magnitude(regs), magnitude(regs + 4));
    auto projection = vsetq_lane_u32(~0u, magnitude(regs + 21 * 4), 1);
    projection = vminq_u32(projection, magnitude(regs + 22 * 4));
    return vminvq_u32(vminq_u32(vsetq_lane_u32(~0u, world, 3), projection)) >= 0x01000000u;
#else
    return scalar(regs);
#endif
  }
};

// Check c29-c32 for skinned casters and c21-c24 for static depth.
// Only skinned casters fold the Y contribution to X. Xenos mulz returns
// positive zero for a tiny factor, including when the vertex is a NaN.
// Check the translation too. Folding zero additions can otherwise preserve a
// negative zero or a signaling NaN in the untranslated fourth component.
struct DepthProjection {
  static constexpr unsigned first = 29, meshFirst = 21;
  static bool scalar(const uint32_t* rows, bool mesh = false) {
    if (!rows) return false;
    for (unsigned i = 0; i < 16; ++i) {
      const auto e = (rows[i] >> 23) & 255u;
      const bool tiny = i == 3 || (!mesh && i == 4) || i == 7 || i == 11;
      if (tiny ? e != 0 : (e == 0 || e == 255)) return false;
    }
    return true;
  }

  static bool eligible(const uint32_t* rows, bool mesh = false) {
#if defined(__aarch64__) && defined(__ARM_NEON)
    if (!rows) return false;
    const auto normal = [](uint32x4_t x) {
      const auto shifted = vshlq_n_u32(x, 1);
      return vcltq_u32(vsubq_u32(shifted, vdupq_n_u32(0x01000000u)), vdupq_n_u32(0xfe000000u));
    };
    const auto cols = vld4q_u32(rows);
    constexpr uint32_t one = 0x3f800000u;
    auto valid = vandq_u32(normal(mesh ? cols.val[0] : vsetq_lane_u32(one, cols.val[0], 1)), normal(cols.val[1]));
    valid = vandq_u32(valid, normal(cols.val[2]));
    const auto zeros = vsetq_lane_u32(mesh ? 0u : vgetq_lane_u32(cols.val[0], 1), cols.val[3], 3);
    valid = vandq_u32(valid, vcltq_u32(vshlq_n_u32(zeros, 1), vdupq_n_u32(0x01000000u)));
    return vminvq_u32(valid) && vgetq_lane_u32(normal(cols.val[3]), 3);
#else
    return scalar(rows, mesh);
#endif
  }
};

// The native middle ramp consumes c46.rgb - c45.rgb and 1 - c43.w.
// Compute them once per distinct set of endpoints. InstanceFog::ramps
// excludes subnormal endpoints and subnormal differences. Preserve the
// exact order of the two additions, including an exact +0 cancellation.
struct FogSteps {
  static constexpr unsigned row = 104, offset = 16 * row;
  uint32_t from[3]{}, to[3]{}, alpha = 0;
  uint64_t version = 0;
  float values[4]{};

  static bool nearest() {
#if defined(__aarch64__)
    uint64_t control;
    __asm__ volatile("mrs %0, fpcr" : "=r"(control));
    return !(control & (3u << 22));
#else
    return std::fegetround() == FE_TONEAREST;
#endif
  }

  uint64_t prepare(const uint32_t* regs, bool rtz) {
    if (!regs || rtz) return 0;
    const auto a = regs[43 * 4 + 3];
    const auto* mid = regs + 45 * 4;
    const auto* far = regs + 46 * 4;
    if (version && a == alpha && !std::memcmp(from, mid, sizeof(from)) &&
        !std::memcmp(to, far, sizeof(to))) return version;
    if (!nearest() || version == UINT64_MAX) return 0;
    std::memcpy(from, mid, sizeof(from));
    std::memcpy(to, far, sizeof(to));
    alpha = a;
#if defined(__aarch64__) && defined(__ARM_NEON)
    const auto x = vsetq_lane_u32(a, vld1q_u32(mid), 3);
    const auto y = vsetq_lane_u32(0x3f800000u, vld1q_u32(far), 3);
    vst1q_f32(values, vsubq_f32(vreinterpretq_f32_u32(y), vreinterpretq_f32_u32(x)));
#else
    for (unsigned i = 0; i < 3; ++i)
      values[i] = std::bit_cast<float>(far[i]) - std::bit_cast<float>(mid[i]);
    values[3] = 1.0f - std::bit_cast<float>(a);
#endif
    return ++version;
  }

  static bool compatible(uint64_t request, uint64_t previous) {
    return !request || request == previous;
  }
  void write(uint8_t* dst) const { std::memcpy(dst + offset, values, sizeof(values)); }
};

// Only the two-light 736d middle-ramp programs read these rows. Ordinary
// low-pair draws keep their predicates. For a larger set, preserve each
// complete light and its place in the accumulation order. A zero selection
// leaves the original pipeline, flags and constant layout untouched.
struct LightPair {
  static constexpr unsigned offset = 96 * 16;
  static constexpr unsigned low = 3;
  uint32_t values[2][3][4];

  static unsigned select(unsigned enabled, unsigned excluded) {
    if (enabled != 7 && enabled != 15) return 0;
    const unsigned live = enabled & ~excluded;
    if ((excluded & ~enabled) || !(live & 12u) || std::popcount(live) > 2) return 0;
    return live;
  }
  static uint32_t flags(uint32_t word, unsigned source) {
    if (source <= low) return word;
    return (word & ~(15u << 9)) | ((std::has_single_bit(source) ? 1u : 3u) << 9);
  }

  // Guests may leave disabled slots uninitialized. Keep the unused native
  // second slot zero on remapped single-light draws.
  void read(const uint32_t* regs, unsigned source) {
    for (auto& slot : values) {
      if (!source) {
        std::memset(slot, 0, sizeof(slot));
        break;
      }
      const auto* pos = regs + (96 + std::countr_zero(source)) * 4;
      std::memcpy(slot[0], pos, 16);
      std::memcpy(slot[1], pos + 16, 16);
      std::memcpy(slot[2], pos + 32, 16);
      source &= source - 1;
    }
  }
  bool same(const LightPair& prior) const {
    return !std::memcmp(values, prior.values, sizeof(values));
  }
  void write(uint8_t* dst) const { std::memcpy(dst + offset, values, sizeof(values)); }
};
static_assert(sizeof(LightPair) == 96 && LightPair::offset + sizeof(LightPair) <= FogSteps::offset);

// A completed static bound covers |p.xyz| <= 65536. Only its own
// indexed draw may use this additional camera and clip-W proof.
struct BoundedView {
  static constexpr uint64_t detail = 0x736d6a13f0311afdULL;
  static constexpr uint64_t normal = 0xcf9def7451f09e23ULL;
  static constexpr uint64_t dual = 0x4da484d4b2ba79f4ULL;

  // Only the indicated point-light branches still read boolean word 0
  // in the bounded curve programs. Their paired pixels use word 4 or
  // no booleans. A proof for slot i cannot disable any other slot.
  static constexpr unsigned inactivePoints(uint64_t vs, uint64_t ps, unsigned group,
                                           unsigned enabled, unsigned excluded) {
    if (!excluded || enabled > 15 || (excluded & ~enabled)) return 0;
    if (vs == detail) {
      if (ps != 0xea0d6bca49ac35f4ULL && ps != 0xf7bec68d4b861b81ULL) return 0;
    } else if (vs == normal) {
      if (ps != 0x6b73ef334f5b4ae3ULL && ps != 0x6a0b41f22f54ebfdULL) return 0;
    } else return 0;
    return excluded & (group == 1 ? 3u : group == 2 ? 8u : 0u);
  }

  // A complete source bound already rejects non-finite positions and
  // |xyz| > 2^16. Record the complementary lower bound during that pass.
  static constexpr uint32_t minMagnitude = 0x27800000u, maxMagnitude = 0x47800000u;
  static bool regular(float x) {
    const uint32_t a = std::bit_cast<uint32_t>(x) & 0x7fffffffu;
    return !a || a >= minMagnitude;
  }
  static bool regularPosition(const float* p) {
    return regular(p[0]) && regular(p[1]) && regular(p[2]);
  }

  // Products are zero or >= 2^-96 in magnitude. Their binary32 sums
  // are multiples of 2^-119. Unmasked zero products can change sign,
  // so reject -0 translations. With nearest rounding the first add
  // gives +0 on cancellation and no later addition can produce -0.
  static bool scalarProjection(uint64_t vs, const uint32_t* regs, bool shadow) {
    if (!regs || (vs != detail && vs != normal && vs != dual)) return false;
    auto valid = [](uint32_t x, bool offset) {
      const auto a = x & 0x7fffffffu;
      return a ? a >= minMagnitude && a <= maxMagnitude : !offset || !x;
    };
    for (unsigned i = 0; i < 16; ++i) {
      if (!valid(regs[21*4 + i], i >= 12)) return false;
      if (shadow && (vs == dual || (i & 3) != 3) && !valid(regs[8*4 + i], i >= 12)) return false;
    }
    if (vs == detail)
      for (unsigned i = 0; i < 3; ++i)
        if (!valid(regs[68*4 + i], true)) return false;
    return true;
  }

  static bool projection(uint64_t vs, const uint32_t* regs, bool shadow) {
#if defined(__aarch64__) && defined(__ARM_NEON)
    if (!regs || (vs != detail && vs != normal && vs != dual)) return false;
    auto valid = [](uint32x4_t x, bool offset) {
      const auto a = vshlq_n_u32(x, 1);
      const auto delta = vsubq_u32(a, vdupq_n_u32(minMagnitude << 1));
      const auto ok = vcleq_u32(delta, vdupq_n_u32((maxMagnitude - minMagnitude) << 1));
      return vorrq_u32(ok, vceqzq_u32(offset ? x : a));
    };
    auto matrix = [&](const uint32_t* r) {
      auto a = vandq_u32(valid(vld1q_u32(r), false), valid(vld1q_u32(r + 4), false));
      auto b = vandq_u32(valid(vld1q_u32(r + 8), false), valid(vld1q_u32(r + 12), true));
      return vandq_u32(a, b);
    };
    auto all = matrix(regs + 21*4);
    if (shadow) {
      // The dual-UV transform exports all four shadow coordinates.
      auto light = matrix(regs + 8*4);
      all = vandq_u32(all, vs == dual ? light : vsetq_lane_u32(~0u, light, 3));
    }
    if (vs == detail) all = vandq_u32(all, vsetq_lane_u32(~0u, valid(vld1q_u32(regs + 68*4), true), 3));
    return vminvq_u32(all) != 0;
#else
    return scalarProjection(vs, regs, shadow);
#endif
  }

  // On the bounded projection path clip X,Y,W are finite. Each X,Y
  // result is either normal or +0 (see scalarProjection). Adding either
  // sign of zero after multiplying by one cannot change those bits.
  static bool identityNdc(const float (&ndc)[4]) {
    auto word = [](float x) { return std::bit_cast<uint32_t>(x); };
    const auto scale = (word(ndc[0]) ^ 0x3f800000u) | (word(ndc[1]) ^ 0x3f800000u);
    const auto shift = (word(ndc[2]) | word(ndc[3])) & 0x7fffffffu;
    return !(scale | shift);
  }

  // This program broadcasts only the initial ambient operation. The
  // two triplets may differ from each other. Compare signed zeros
  // exactly and leave non-finite values on the full RGB path.
  static bool grayAmbient(const uint32_t* regs) {
    if (!regs) return false;
    const auto gray = [](const uint32_t* v) {
      return ((v[0] ^ v[1]) | (v[0] ^ v[2])) == 0 && (v[0] & 0x7fffffffu) < 0x7f800000u;
    };
    return gray(regs + 68*4) && gray(regs + 69*4);
  }

  // Called after DirectionalLight and the static normal and fog proofs.
  // The finite view reflection and these three bounded light directions
  // keep both diffuse and specular dots ordered. Direction 3 is disabled.
  // For a diffuse dot the smallest nonzero product is >= 2^-58
  // (11-bit SNORM times 2^-48). The two sums can cancel to zero
  // but cannot produce a subnormal, even without a flush-to-zero mode.
  // A nonzero P1 starts at >= 2^-48. Each rounded cancellation can lose
  // at most 24 more bits. Before the last of three diffuse adds, a
  // negative accumulator still has magnitude >= 2^-120. A complete
  // cancellation gives +0. Adding either sign of zero is thus equivalent.
  static bool grayLighting(const uint32_t* regs) {
    if (!grayAmbient(regs)) return false;
    const auto base = regs[68*4] & 0x7fffffffu;
    if (base < minMagnitude || base > maxMagnitude || (regs[69*4] & 0x7fffffffu) > maxMagnitude)
      return false;
#if defined(__aarch64__) && defined(__ARM_NEON)
    auto delta = [&](unsigned index) {
      const auto abs = vshlq_n_u32(vld1q_u32(regs + index*4), 1);
      return vsubq_u32(abs, vdupq_n_u32(minMagnitude << 1));
    };
    const auto range = vmaxq_u32(vmaxq_u32(delta(71), delta(72)), delta(73));
    return vmaxvq_u32(vsetq_lane_u32(0, range, 3)) <= ((maxMagnitude - minMagnitude) << 1);
#else
    for (unsigned r = 71; r < 74; ++r)
      for (unsigned i = 0; i < 3; ++i)
        if ((regs[r*4+i] & 0x7fffffffu) - minMagnitude > maxMagnitude - minMagnitude) return false;
    return true;
#endif
  }

  // DirectionalLight already proved c67.xyz normal and finite. Only
  // the sign remains. Multiplying +0 must still give +0 in the DKSH.
  static bool positiveSpecular(const uint32_t* regs) {
    if (!regs) return false;
    const auto* scale = regs + 67*4;
    return ((scale[0] | scale[1] | scale[2]) >> 31) == 0;
  }

  // Distance from c16 to a box is bounded below by the Euclidean
  // distance to its nearest point. A single axis often suffices. For
  // diagonal separation use the z,x,y sum of squares, with the same
  // 1/32 guard against subtraction, product and sqrt rounding. Each
  // component must still fit within half the far radius. This bounds
  // the farthest point by sqrt(3)/2 of the radius on all paths.
  static bool middleFog(const uint32_t* regs, const float* lo, const float* hi) {
    if (!regs || !lo || !hi) return false;
    const auto mid = regs[43*4 + 1], far = regs[43*4 + 2];
    if (mid < 0x3b800000u || mid >= far || far > 0x4a800000u) return false;
    const float lower = std::bit_cast<float>(mid) * 1.03125f;
    const float upper = std::bit_cast<float>(far) * 0.5f;
    float nearest[3];
    bool separated = false;
    for (unsigned i = 0; i < 3; ++i) {
      const auto bits = regs[16*4 + i];
      if ((bits & 0x7fffffffu) > maxMagnitude ||
          !(lo[i] >= -65536 && hi[i] <= 65536 && lo[i] <= hi[i])) return false;
      const float camera = std::bit_cast<float>(bits);
      const float a = lo[i] - camera, b = camera - hi[i];
      if (!(a > -upper && b > -upper)) return false;
      nearest[i] = std::max(0.f, std::max(a, b));
      separated |= nearest[i] > lower;
    }
    if (separated) return true;
    const auto nearSq = (nearest[2]*nearest[2] + nearest[0]*nearest[0]) + nearest[1]*nearest[1];
    return nearSq > lower*lower;
  }

  static bool accepts(uint64_t vs, const uint32_t* regs) {
    if ((vs != detail && vs != normal) || !regs) return false;
    const auto* cam = regs + 16 * 4;
    if (cam[3] != 0x3f800000u) return false;
    constexpr uint32_t low = 0x39800000u, high = 0x47800000u;  // 2^-12 .. 2^16
    for (unsigned j = 0; j < 3; ++j)
      if ((cam[j] & 0x7fffffffu) - low > high - low) return false;
    if (vs == detail)
      for (unsigned i = 22; i <= 24; ++i)
        if ((regs[4*i + 3] & 0x7fffffffu) > high) return false;
    return true;
  }
};

// Only for the exact TU3 triangle strips checked by the shader generator.
// Static meshes use one position input for depth and two inputs for lighting.
// The other programs read two unsigned byte indices into a late pose.
struct GeometryVertex {
  static constexpr uint32_t count = 19, paletteBytes = 256 * 3 * 16;
  // Raw draws, including a fallback from native skinning, can share the
  // same ring. The shader build checks every slot-94 load in these programs.
  static constexpr bool bytePalette(uint64_t vs) {
    return vs == 0xd703ead1be6fb8eaULL || vs == 0xafdeef7a3efc0620ULL ||
           vs == 0x731438f38b9c283aULL || vs == 0xd03a50e8a124940eULL;
  }
  static constexpr uint32_t rawPalettePrefix(uint64_t vs, uint32_t bytes, uint32_t pixelFetchMask2) {
    // A pixel-stage vertex fetch has its own addressing and index.
    return bytes >= (64u << 10) && !(pixelFetchMask2 & (1u << (94 - 64))) && bytePalette(vs)
               ? paletteBytes : 0;
  }
  // Guest bytes end at paletteBytes. Only the GPU allocation carries a
  // trailing uint4 with the two joint bounds and uniform alignment.
  static constexpr uint32_t paletteUploadBytes = paletteBytes + 256;
  static constexpr uint32_t minCoeff = 0x27800000u, maxCoeff = 0x44800000u;  // 2^-48..2^10
  static constexpr uint64_t depth = 0x14ea8c032640b5d7ull;
  static constexpr uint64_t dualUV = BoundedView::dual;
  // Both sets of half-precision UVs are already in their final lanes
  // when bit 2 is clear and bit 3 is set. A nonzero UNORM8 color is at
  // least 1/255. Its first scaled alpha must be normal for mulz at c68.w.
  static constexpr bool dualColor(uint32_t flags, const uint32_t* rows) {
    if (!rows || (flags & 12u) != 8u) return false;
    const auto valid = [](uint32_t v) { return !v || (v >= 0x37800000u && v <= 0x47800000u); };
    const auto* color = rows + 66 * 4;
    return valid(color[0]) && valid(color[1]) && valid(color[2]) && valid(color[3]) && valid(rows[68 * 4 + 3]);
  }
  uint64_t vertex, pixel, alternate;
  uint32_t stride;
  static constexpr uint32_t pairedOffset = LightingVertex::variants;
  static constexpr uint32_t directionalOffset = 2 * pairedOffset;
  static constexpr uint32_t directionalFullOffset = 3 * pairedOffset;
  static constexpr uint32_t fogOffset = 4 * pairedOffset;
  static constexpr uint32_t fogFullOffset = 5 * pairedOffset;
  // The low-light profile allows slots 0 and 1 independently. Only
  // specialize the empty mask and slot 0 alone, never a population count.
  static constexpr unsigned darkPoint = 2, pointCount = 3;
  static constexpr unsigned pointIndex(uint32_t bits, unsigned variant) {
    const unsigned mask = (bits >> 9) & 15u;
    return !variant && mask <= 1 ? mask : pointCount;
  }
  static unsigned pointColor(unsigned index, const uint32_t* regs) {
    return index == 1 && InstanceFog::zeroTail(regs, 1) ? darkPoint : index;
  }
  static constexpr unsigned pointOffset(bool paired, unsigned index) {
    return ((paired ? 6 : 7) + 2 * index) * pairedOffset;
  }
  static constexpr uint32_t curveOffset = (6 + 2 * pointCount) * pairedOffset;
  static constexpr uint32_t curveFullOffset = curveOffset + pairedOffset;
  static constexpr uint32_t rigidOffset = curveFullOffset + pairedOffset;
  static constexpr uint32_t viewOffset(bool paired, bool curve) {
    return rigidOffset + (1 + unsigned(!paired) + 2 * unsigned(curve)) * pairedOffset;
  }
  static constexpr uint32_t uvOffset(bool paired, bool curve) {
    return viewOffset(paired, curve) + 4 * pairedOffset;
  }
  static constexpr uint32_t projectedOffset(bool paired) {
    return rigidOffset + (9 + unsigned(!paired)) * pairedOffset;
  }
  static constexpr uint32_t middleOffset(uint32_t slot) {
    return slot + 6 * pairedOffset;  // UV and projected-color layouts
  }
  static constexpr uint32_t grayOffset(uint32_t slot) {
    return slot + 12 * pairedOffset;  // only the four UV modes
  }
  static constexpr uint32_t nativeOffset(uint32_t slot) {
    return slot + 16 * pairedOffset;
  }
  static constexpr uint32_t planarOffset = rigidOffset + 25 * pairedOffset;
  static constexpr uint32_t variants = planarOffset + pairedOffset;
  LightingVertex::Program programs[variants];
  bool skinned = false;
  uint8_t pairedMask = 0;
  uint32_t colorMask = 0;

  // Additional fragment programs checked by the generator against both
  // alpha modes. Only the dual-UV layout needs more than two consumers.
  struct ExtraPixel { uint64_t pixel; bool paired; };
  const ExtraPixel* extras = nullptr;
  constexpr const ExtraPixel* extra(uint64_t ps) const {
    if (extras)
      for (auto* p = extras; p->pixel; ++p)
        if (p->pixel == ps) return p;
    return nullptr;
  }

  // Only the packed-color profiles have a mask. Fog bit 1 stays
  // set. Scroll, point lights and shadow projection remain dynamic.
  constexpr bool color(uint32_t bits) const {
    return (bits & colorMask) == 2;
  }

  // Two bits per pixel shader, one for its original program and one
  // for its material variant. The generator checks both alpha modes.
  constexpr bool paired(uint64_t ps, bool material) const {
    if (!ps) return false;
    if (ps != pixel && ps != alternate) {
      const auto* p = extra(ps);
      return p && p->paired && !material;
    }
    const unsigned bit = (ps == pixel ? 0 : 2) + unsigned(material);
    return pairedMask & (1u << bit);
  }

  constexpr bool accepts(uint64_t vs, uint64_t ps) const {
    return vs == vertex && ps && (ps == pixel || ps == alternate || extra(ps));
  }

  static constexpr bool valid(const uint32_t (&words)[2]) {
    const auto bytes = words[1] & 0x03fffffcu;
    return (words[0] & 3u) == 3 && (words[1] & 3u) == 2 && bytes && bytes <= (16u << 20) &&
           (words[0] & 0x1ffffffcu) + bytes <= (512u << 20);
  }

  // The implicit quad conversion emits 0,1,2,0,2,3 at base zero.
  // Both packed half pairs of each vertex must lie in this exact stream.
  static constexpr bool particleQuad(const uint32_t (&words)[2], bool generated, uint32_t base) {
    return generated && !base && (words[1] & 0x03fffffcu) == 32 && valid(words);
  }

  static constexpr bool palette(const uint32_t (&words)[2]) {
    return valid(words) && (words[1] & 0x03fffffcu) >= paletteBytes;
  }

  // Maximum is computed on the same snapshot as the GPU index buffer.
  // A wrapped base, missing bound or incomplete vertex takes vfetchRaw.
  static constexpr bool fits(uint32_t stride, uint32_t bytes, uint32_t base, uint32_t maximum) {
    if (stride != 20 && stride != 24 && stride != 28 && stride != 32 &&
        stride != 36 && stride != 44 && stride != 48) return false;
    return maximum < 65535 && (uint64_t(base) + maximum + 1) * stride <= bytes;
  }

  // One exceptional joint can sit between two regular runs. Record the
  // first two distinct exceptions while packing. The second ends the
  // search, and every coefficient still gets copied verbatim.
  static void pack(uint8_t* dst, const uint8_t* src, unsigned joints = 256, uint32_t* bounds = nullptr) {
    // Joint bounds still use the same 256 sentinel and metadata slot.
    // Prefixes stop at the largest actual ID in the immutable vertex data.
    constexpr uint32_t end = paletteBytes / 48;
    const uint32_t bytes = joints * 48;
    uint32_t first = end, second = end;
#if defined(__aarch64__) && defined(__ARM_NEON)
    const auto distance = [](uint8x16_t row) {
      auto mag = vandq_u32(vreinterpretq_u32_u8(row), vdupq_n_u32(0x7fffffffu));
      return vsubq_u32(mag, vdupq_n_u32(minCoeff));
    };
    uint32_t i = 0;
    while (i < bytes) {
      auto a = vrev32q_u8(vld1q_u8(src + i));
      auto b = vrev32q_u8(vld1q_u8(src + i + 16));
      auto c = vrev32q_u8(vld1q_u8(src + i + 32));
      vst1q_u8(dst + i, a);
      vst1q_u8(dst + i + 16, b);
      vst1q_u8(dst + i + 32, c);
      i += 48;
      auto worst = vmaxq_u32(vmaxq_u32(distance(a), distance(b)), distance(c));
      if (vmaxvq_u32(worst) > maxCoeff - minCoeff) {
        const auto joint = i / 48 - 1;
        if (first != end) {
          second = joint;
          break;
        }
        first = joint;
      }
    }
    for (; i < bytes; i += 16)
      vst1q_u8(dst + i, vrev32q_u8(vld1q_u8(src + i)));
#else
    for (uint32_t i = 0; i < bytes; i += 4) {
      uint32_t word;
      std::memcpy(&word, src + i, 4);
      word = __builtin_bswap32(word);
      std::memcpy(dst + i, &word, 4);
      if (second == end && (word & 0x7fffffffu) - minCoeff > maxCoeff - minCoeff) {
        const auto joint = i / 48;
        if (first == end) first = joint;
        else if (joint != first) second = joint;
      }
    }
#endif
    const uint32_t meta[] = {first, second, 0, 0};
    if (bounds) std::memcpy(bounds, meta, sizeof(meta));
    else std::memcpy(dst + paletteBytes, meta, sizeof(meta));
  }
};
}  // namespace ng2::nx
