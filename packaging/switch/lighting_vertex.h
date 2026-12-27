#pragma once

#include <cstdint>
#include <cstring>
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace ng2::nx {

// The paired lighting programs normally test both inputs to every
// Xenos multiply. When one input is the same for every vertex, validate
// those lanes once in the CPU register snapshot. No floating point
// operations here, so a changed FP mode cannot turn a subnormal into a hit.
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

  // |Position.yz|, Position.w, attenuation.x and attenuation.z must
  // be in [2^-16, 2^16]. Linear attenuation and RGB also accept +0.
  // For these Y and Z values the difference from a binary32 world
  // coordinate can never be a nonzero subnormal. X remains unrestricted.
  // Inside the existing radius test this keeps the denominator finite
  // and positive. Disabled lights and unused lanes impose no constraints.
  static Points points(const uint32_t* regs, uint32_t mask) {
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
      const auto a = vsetq_lane_u32(low, vld1q_u32(row + 104 * 4), 3);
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
          !inRange(a[0]) || (a[1] && !inRange(a[1])) || !inRange(a[2]))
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

  static bool scalar(const uint32_t* regs, bool specular, bool instance, bool positive) {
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
      for (int j = 0; j < 3; ++j)
        if (!normal(regs[i * 4 + j]) || (positive && i >= 75 && (regs[i * 4 + j] >> 31))) return false;
      if (i < 75 && (regs[i * 4 + 3] & 0x7f800000u)) return false;
    }
    return true;
  }

  static bool eligible(const uint32_t* regs, bool specular, bool instance, bool positive) {
#if defined(__aarch64__) && defined(__ARM_NEON)
    if (!regs || (instance && (regs[32 * 4 + 3] & 0x7f800000u) == 0x7f800000u)) return false;
    // Shift out the sign, then check min-normal <= abs(v) < infinity.
    const auto normal = [](uint32x4_t v) {
      const auto biased = vsubq_u32(vshlq_n_u32(v, 1), vdupq_n_u32(0x01000000u));
      return vcltq_u32(biased, vdupq_n_u32(0xfe000000u));
    };
    const auto directions = vld4q_u32(regs + 71 * 4);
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
    return vminvq_u32(valid) != 0;
#else
    return scalar(regs, specular, instance, positive);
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

  static bool ramps(const uint32_t* fog) {
    if (!fog) return false;
    // A near plane at or below -1 makes the first distance difference
    // at least 1 for every finite vertex. Positive normal c44.x keeps
    // its product outside mulz's subnormal range.
    if (fog[0] < 0xbf800000u || fog[0] >= 0xff800000u ||
        fog[1] < 0x00800000u || fog[1] >= fog[2] || fog[2] >= 0x7f800000u ||
        fog[3] < 0x00800000u || fog[3] > 0x3f800000u) return false;
    if ((fog[12] | fog[13] | fog[14]) != 0) return false;
    // In the middle interval a finite nonzero sqrt is in [2^-75, 2^64].
    // A nonzero difference from c43.y is at least 2^-99. Bounding
    // c44.y keeps the product finite and either zero or normal.
    if (fog[5] < 0x32800000u || fog[5] > 0x4f800000u) return false;
    auto positive = [](uint32_t word) { return word - 0x00800000u < 0x7f000000u; };
    return positive(fog[4]) && positive(fog[8]) &&
           positive(fog[9]) && positive(fog[10]);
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

// Only for the exact TU3 triangle strips checked by the shader generator.
// Static meshes use one position input for depth and two inputs for lighting.
// The other programs read two unsigned byte indices into a late pose.
struct GeometryVertex {
  static constexpr uint32_t count = 18, paletteBytes = 256 * 3 * 16;
  // Guest bytes end at paletteBytes. Only the GPU allocation carries a
  // trailing uint4 with the two joint bounds and uniform alignment.
  static constexpr uint32_t paletteUploadBytes = paletteBytes + 256;
  static constexpr uint32_t minCoeff = 0x27800000u, maxCoeff = 0x44800000u;  // 2^-48..2^10
  static constexpr uint64_t depth = 0x14ea8c032640b5d7ull;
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
  static constexpr uint32_t variants = curveFullOffset + pairedOffset;
  LightingVertex::Program programs[variants];
  bool skinned = false;
  uint8_t pairedMask = 0;
  uint32_t colorMask = 0;

  // Only the two packed-color profiles have a mask. Fog bit 1 stays
  // set. Scroll, point lights and shadow projection remain dynamic.
  constexpr bool color(uint32_t bits) const {
    return (bits & colorMask) == 2;
  }

  // Two bits per pixel shader, one for its original program and one
  // for its material variant. The generator checks both alpha modes.
  constexpr bool paired(uint64_t ps, bool material) const {
    if (!ps || (ps != pixel && ps != alternate)) return false;
    const unsigned bit = (ps == pixel ? 0 : 2) + unsigned(material);
    return pairedMask & (1u << bit);
  }

  constexpr bool accepts(uint64_t vs, uint64_t ps) const {
    return vs == vertex && ps && (ps == pixel || ps == alternate);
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
  static void pack(uint8_t* dst, const uint8_t* src, unsigned joints = 256) {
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
    std::memcpy(dst + paletteBytes, meta, sizeof(meta));
  }
};
}  // namespace ng2::nx
