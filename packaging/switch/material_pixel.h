#pragma once

#include <cstdint>

namespace ng2::nx {

// Particle alpha test. The threshold can change at every draw.
// Only the comparison itself is a specialization constant.
struct AlphaGreater {
  static constexpr bool supports(uint64_t ps) {
    return ps == 0x3fbfe20cd1cca7f5ULL || ps == 0x6f7368cce12b52a9ULL ||
           ps == 0x8c68b792aaddd9f8ULL || ps == 0xc7f64b7edffa560eULL;
  }
  static constexpr bool eligible(uint64_t ps, uint32_t test, uint32_t samples, uint32_t coverage) {
    return test == 1 && samples == 1 && !coverage && supports(ps);
  }
  static constexpr bool matches(uint32_t func) { return func == 4; }
  // This TU3 strip passes an all-zero COLOR1 when FogFlg is clear.
  // The other particle strip producers use different registers.
  static constexpr bool stripPair(uint64_t vs, uint64_t ps) {
    return vs == 0x192d3813b5783765ULL && ps == 0x8c68b792aaddd9f8ULL;
  }
  static constexpr bool stripTint(uint64_t vs, uint64_t ps) {
    return vs == 0x192d3813b5783765ULL && ps == 0xc7f64b7edffa560eULL;
  }
  static constexpr bool litStrip(uint64_t vs, uint64_t ps) {
    return vs == 0x683d2523aedf6e8eULL && ps == 0xc7f64b7edffa560eULL;
  }
  static constexpr bool litFlags(uint32_t flags) {
    return (flags & 0x1fe6u) == 0x1ee2u;
  }
  static constexpr bool stripScroll(uint32_t flags, const uint32_t* registers) {
    if (!(flags & 4)) return true;
    // Keep the original order of NaN propagation if Scroll0 is not
    // finite. This TU3 vertex program reads only c80.xy for scrolling.
    if (!registers) return false;
    const auto* xy = registers + 80 * 4;
    return (xy[0] & 0x7fffffffu) < 0x7f800000u && (xy[1] & 0x7fffffffu) < 0x7f800000u;
  }
  static constexpr bool stripNoFog(uint32_t func, uint32_t vertexBooleans) {
    return matches(func) && !(vertexBooleans & 2u);
  }
};

// Live CPU constants during pipeline selection. The queued draw retains
// only its upload. The smoke build compares that independent copy.
struct ShadowRegisters {
  const uint32_t* values = nullptr;
  uint32_t live = 0;
#ifdef NG2_NX_SMOKE
  const uint8_t* upload = nullptr;
#endif
  constexpr const uint32_t* joints() const {
    return values && (live & (1u << 30)) ? values + 30 * 4 : nullptr;
  }
};

// Built only for full geometry with the original shadow coordinates.
// A program may also require the default texture blend. The pixel
// register word travels with the draw, independent of the pipeline key.
struct ShadowPixel {
  static constexpr uint32_t count = 15;
  uint64_t pixel;
  uint32_t mask;
  const uint8_t* code;
  uint32_t size;
  uint32_t rows = 2u;
  uint64_t intactVertex = 0;

  static constexpr uint32_t lightRows = (1u << 8) | (1u << 10) | (1u << 12);
  static constexpr uint32_t bumpRows = 2u | lightRows;
  static constexpr bool normal(uint32_t bits) {
    return (bits & 0x7fffffffu) - 0x00800000u < 0x7f000000u;
  }
  static constexpr bool lightFactors(uint64_t ps, const ShadowRegisters& regs) {
    const auto* c = regs.values;
    if (!c || (regs.live & lightRows) != lightRows) return false;
    // A positive power >= 2^-119 sends either endpoint of the
    // clamped log2 far beyond the finite nonzero range of exp2.
    if (c[8 * 4 + 3] - 0x04000000u >= 0x7b800000u) return false;
    for (unsigned k = 0; k < 3; ++k) {
      // 7f43 uses only the exponent in BumpFactor.w.
      if (ps != 0x7f43728b7abae8fcULL && !normal(c[8 * 4 + k])) return false;
      if (!normal(c[10 * 4 + k]) || !normal(c[12 * 4 + k])) return false;
    }
    return true;
  }
  constexpr bool accepts(const ShadowRegisters& regs) const {
    const auto* c = regs.values;
    return c && (regs.live & 2u) && c[1 * 4 + 2] == 0x3f800000u && normal(c[1 * 4 + 1]) &&
           (rows == 2u || (rows == bumpRows && lightFactors(pixel, regs)));
  }

  // The checked skinned materials and the orthographic shadow caster
  // bound the interpolated joint ID to byte + 0.1. SupDel uses 65535.1f
  // in each unused lane.
  static constexpr bool intact(const uint32_t* ids) {
    constexpr uint32_t unused = 0x477fff1a;
    return ids && ids[0] == unused && ids[1] == unused && ids[2] == unused && ids[3] == unused;
  }

  static constexpr bool eligible(uint32_t test, uint32_t samples, uint32_t coverage) {
    return !test && samples == 1 && !coverage;
  }
  static constexpr uint64_t casterPixel = 0x218e6ea759a50b39ULL;
  static constexpr bool caster(uint64_t ps, uint32_t mask, bool depthOnly, uint32_t test,
                               uint32_t samples, uint32_t coverage) {
    return ps == casterPixel && !mask && depthOnly && eligible(test, samples, coverage);
  }
  constexpr bool matches(uint32_t flags) const { return (flags & mask) == 1; }
};

// Match a listed VS/PS pair and primitive before creating the optional
// pipeline. The alpha test remains part of the pipeline key in all paths.
struct MaterialPixel {
  static constexpr uint32_t count = 18, mask = 3;
  static constexpr uint64_t fade = 0x33fafb4d6c09d751ULL;
  static constexpr uint64_t post = 0x5d014164b39c2c53ULL;
  static constexpr uint64_t horizontal = 0x1a99b35e6c14aab7ULL;
  static constexpr uint64_t vertical = 0x1b603bc72ee58a7cULL;
  static constexpr uint64_t tone = 0x2cb124864f1a4460ULL;
  static constexpr bool unormEligible(uint32_t alpha, uint32_t samples, uint32_t coverage) {
    return !alpha && samples == 1 && !coverage;
  }
  static constexpr unsigned firstNormal = 7, firstJoint = 10, unormCount = 14;
  static constexpr bool normalProgram(unsigned i) { return i >= firstNormal && i < firstJoint; }
  static constexpr unsigned intactNormal(uint64_t vs, uint64_t ps) {
    if (vs == 0x7d7b9634653fdb27ULL && ps == 0xc977b75fe38d1382ULL) return 12;
    if (vs == 0xc0a01b9997dac5c8ULL && ps == 0x7f43728b7abae8fcULL) return 13;
    return unormCount;
  }
  static constexpr bool jointPair(uint64_t vs, uint64_t ps) {
    return (vs == 0xe70e22c9b3ad0486ULL && ps == 0x3a55802bc9c3d94fULL) ||
           (vs == 0xd03a50e8a124940eULL && ps == 0x5d68da19b900e295ULL);
  }
  static constexpr unsigned unormProgram(uint64_t ps) {
    switch (ps) {
      case 0x45fbd24ec456f394ULL: return 0;
      case 0xf4ed35005ad35885ULL: return 1;
      case 0xf7bec68d4b861b81ULL: return 2;
      case 0x855d739ccff31104ULL: return 3;
      case 0x6a0b41f22f54ebfdULL: return 4;
      case 0x1de6b1fa6435a056ULL: return 5;
      case 0x981c9e8b0411260cULL: return 6;
      case 0x5e3a666b748e4ab2ULL: return 7;
      case 0xc977b75fe38d1382ULL: return 8;
      case 0x7f43728b7abae8fcULL: return 9;
      case 0x3a55802bc9c3d94fULL: return 10;
      case 0x5d68da19b900e295ULL: return 11;
      default: return unormCount;
    }
  }
  static constexpr unsigned unormSlot(uint64_t ps) {
    const auto i = unormProgram(ps);
    return i == unormCount ? 2 : unsigned((i >= 1 && i <= 4) || i == 7);
  }
  uint64_t vertex, pixel;
  const uint8_t* code;
  uint32_t size;
  bool geometry = false;

  constexpr bool usesMesh(uint64_t vs, uint64_t ps) const {
    // The instance fragment also has a regular static-mesh producer.
    // Keep the original program available to the instance pipeline.
    if (pixel != ps) return false;
    if (pixel == 0x45fbd24ec456f394ULL)
      return vertex == 0xe3244ed80d7d3656ULL && (vs == vertex || vs == 0x1cac2faf8846cce2ULL);
    if (pixel == 0x1de6b1fa6435a056ULL)
      return vertex == 0x928fe7bf0651686bULL && vs == 0x18161e8508c7fb4dULL;
    return geometry && (vertex == vs ||
        (pixel == 0x855d739ccff31104ULL && vs == 0x63dba211f09cfa2eULL) ||
        (pixel == 0x981c9e8b0411260cULL && vs == 0x776907c0bbff3a2cULL));
  }

  static constexpr bool exposurePair(uint64_t vs, uint64_t ps, uint32_t test,
                                     uint32_t samples, uint32_t coverage) {
    return vs == post && ps == tone && !test && samples == 1 && !coverage;
  }

  static constexpr bool matches(uint32_t pixelBooleans) {
    return !(pixelBooleans & mask);
  }
};
}  // namespace ng2::nx
