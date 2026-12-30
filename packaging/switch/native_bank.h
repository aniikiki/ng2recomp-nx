#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#ifdef __aarch64__
#include <arm_neon.h>
#endif

namespace ng2::nx {
// These TU3 pixel shaders read only ColorParam at c20. Both vertex
// programs leave that slot unused. The vertex range is 4096 bytes,
// large enough for the full 3584-byte pixel binding at the same address.
// Only an allocation made by this draw may be written. The two stage
// caches still track their own independent masks and later writes.
struct ColorRegister {
  static constexpr uint32_t index = 20;
  static constexpr uint32_t offset = index * 16;
  static constexpr uint64_t bit = 1ull << index;
  static constexpr uint64_t world = 0xc28f5e6d180958a2ull, view = 0x0cb02484ca8c4f77ull;
  static constexpr uint64_t color = 0x3fbfe20cd1cca7f5ull, tint = 0x6f7368cce12b52a9ull;
  static constexpr uint64_t worldMask = 0x78000161000bull, viewMask = 0x7801e0010000ull;
  static_assert(!((worldMask | viewMask) & bit));

  // Use bits so negative zero, subnormals and unordered values take
  // the same fallback regardless of the worker's floating-point mode.
  static constexpr bool normalized(const uint32_t* rgba, uint32_t reference) {
    constexpr auto positive = [](uint32_t v) { return v - 0x00800000u <= 0x3f800000u - 0x00800000u; };
    if (!rgba || !positive(reference) || !positive(rgba[3])) return false;
    return (!rgba[0] || positive(rgba[0])) && (!rgba[1] || positive(rgba[1])) &&
           (!rgba[2] || positive(rgba[2]));
  }

  // A UNORM texture sampled with a point/linear sampler has alpha
  // in [0,1]. GREATER can never pass this upper bound. Fade can only
  // use that bound with FogFlg clear (otherwise fog changes alpha).
  static constexpr bool failsAlpha(uint64_t ps, uint32_t flags, uint32_t alpha, uint32_t ref) {
    return (ps == tint || (ps == color && !(flags & 2))) &&
           alpha <= 0x3f800000u && ref >= 0x00800000u && ref <= 0x3f800000u && alpha <= ref;
  }

  static constexpr bool accepts(bool fresh, uint64_t vs, const uint64_t (&vertices)[4],
                                uint64_t ps, const uint64_t (&pixels)[4]) {
    if (!fresh || pixels[0] != bit || (ps != color && ps != tint)) return false;
    if ((vs != world || vertices[0] != worldMask) && (vs != view || vertices[0] != viewMask)) return false;
    return !(vertices[1] | vertices[2] | vertices[3] | pixels[1] | pixels[2] | pixels[3]);
  }
};

// Draw-worker owned. No guest pointers are cached across submissions. A
// replay record includes all changed 64-byte blocks even when the previous
// record was a clear, resolve or inline call.
struct NativeBank {
  static constexpr uint32_t Begin = 0x480, End = 0x2a80;
  alignas(16) uint32_t native[(End - Begin) / 4]{};
  uint32_t mirror = 0;
  // A replay delta is four float4 registers. Keep its bits in the same
  // order as ShaderCacheEntry::floatConstantMask. Unrelated writes need
  // not invalidate an upload that covers only a shader's live registers.
  uint64_t uniformWrites[2][4]{};
  // Reuse only register predicates. Texture formats, booleans, cuts
  // and the distance to each mesh remain per-draw decisions.
  struct Predicates {
    uint32_t known = 0, values = 0;
    // Only for non-instanced c21 projections. The generator and the
    // calling site keep c29 projections on their own checked path.
    static constexpr unsigned projection(unsigned hemi, bool ambient, bool shadow) {
      return 16u + 4*hemi + 2*unsigned(ambient) + unsigned(shadow);
    }
    static constexpr unsigned coloredFog = 11;
    // The same point lights illuminate runs of different meshes. Store
    // only their numeric checks, keyed by the current four-bit mask.
    uint8_t pointMask = 0;
    bool quadratic = false, bounded = false;
    template<class Test>
    auto meshLights(unsigned mask, Test evaluate, bool& hit) -> decltype(evaluate()) {
      hit = mask && mask == pointMask;
      if (hit) return {quadratic, bounded};
      const auto result = evaluate();
      pointMask = mask <= 15 ? uint8_t(mask) : 0;
      quadratic = result.quadratic;
      bounded = result.bounded;
      return result;
    }
    static constexpr unsigned direction(bool specular, bool instance, bool positive, bool three = false) {
      // Predicates 8..10 belong to pixel materials. The static meshes
      // with only three directional lights never read the instance row.
      if (three) return 12u + unsigned(specular) + (unsigned(positive) << 1);
      return unsigned(specular) | (unsigned(positive) << 1) | (unsigned(instance) << 2);
    }
    static constexpr unsigned material(bool bump, bool exponent) {
      return bump ? 9 + unsigned(exponent) : 8;
    }
    template<class Test>
    bool get(unsigned id, Test evaluate, bool& hit) {
      const auto bit = 1u << id;
      hit = (known & bit) != 0;
      if (hit) return (values & bit) != 0;
      const bool value = evaluate();
      known |= bit;
      values = (values & ~bit) | (value ? bit : 0);
      return value;
    }
    void invalidate(unsigned row) {
      // Replay writes aligned four-register blocks. VS c32 is only
      // used for instances, c67 only for specular. PS starts at 256.
      static constexpr auto keep = [] {
        std::array<uint32_t, 128> masks{};
        masks.fill(~0u);
        for (unsigned id = 16; id < 32; ++id) {
          const uint32_t bit = 1u << id;
          masks[20/4] &= ~bit;  // c21..23
          if (id >= 20) masks[4/4] &= ~bit;  // non-dynamic hemisphere
          if (id & 2) masks[68/4] &= ~bit;  // c69 ambient
          if (id & 1) {
            masks[8/4] &= ~bit;  // c8..10
            masks[148/4] &= ~bit;  // c150
          }
        }
        masks[32/4] ^= 0xf0;
        masks[40/4] ^= 1u << coloredFog;  // c43..46
        masks[44/4] ^= 1u << coloredFog;
        masks[64/4] ^= 0xa0aa;
        for (unsigned i = 68; i <= 76; i += 4) masks[i/4] ^= 0xf0ff;
        masks[256/4] ^= 0x700;
        masks[264/4] ^= 0x600;
        masks[268/4] ^= 0x600;
        return masks;
      }();
      known &= keep[row / 4];
      if (row - 96 < 12) pointMask = 0;  // position, color, attenuation
    }
  } predicates;
  // Test the registers present in the last actual upload. A narrower
  // reader must leave both the upload mask and pending writes intact.
  static bool Covers(const uint64_t (&available)[4], const uint64_t (&wanted)[4]) {
    return !((wanted[0] & ~available[0]) | (wanted[1] & ~available[1]) |
             (wanted[2] & ~available[2]) | (wanted[3] & ~available[3]));
  }
  bool UniformChanged(unsigned stage, const uint64_t (&mask)[4]) const {
    const auto& writes = uniformWrites[stage];
    return (writes[0] & mask[0]) | (writes[1] & mask[1]) |
           (writes[2] & mask[2]) | (writes[3] & mask[3]);
  }
  void Uploaded(unsigned stage) {
    std::memset(uniformWrites[stage], 0, sizeof(uniformWrites[stage]));
  }
  uint32_t decodedAddress = 0;
  struct Element {
    uint32_t streamOffset, type;
  };
  Element elements[64]{};
  uint8_t index[16][16]{};

  const uint32_t* Words(uint32_t offset) const {
    return native + (offset - Begin) / 4;
  }

  // The seven live register ranges begin on 0x80-register boundaries.
  uint32_t Register(uint32_t number) const {
    constexpr uint16_t offsets[] = {0x2880, 0, 0x28cc, 0x2920, 0x2934, 0x2964, 0x29b8, 0x2a50};
    constexpr uint8_t counts[] = {16, 0, 21, 5, 12, 21, 38, 8};
    const unsigned block = (number - 0x2000) >> 7, index = number & 127;
    if (block >= 8 || index >= counts[block]) return 0;
    return Words(offsets[block])[index];
  }

  // The frequent TU3 world mask fits in word zero. Generate fixed-size
  // copies for its disjoint runs. In particular, c20 remains untouched.
  template<uint64_t bits>
  static void CopyFixed(uint8_t* out, const uint32_t* src) {
    if constexpr (bits != 0) {
      constexpr unsigned first = std::countr_zero(bits);
      constexpr unsigned count = std::countr_one(bits >> first);
      std::memcpy(out + first * 16, src + first * 4, count * 16);
      if constexpr (first + count < 64)
        CopyFixed<bits & (~uint64_t{0} << (first + count))>(out, src);
    }
  }

  // One mask word covers 64 float4 registers. Copy only the indicated
  // rows since another stage may occupy the holes in a shared upload.
  void CopyRegisters(uint8_t* out, uint32_t offset, const uint64_t (&mask)[4],
                     uint32_t registers) const {
    const auto* src = Words(offset);
    if (!(mask[1] | mask[2] | mask[3]) && registers >= 64) {
      if (mask[0] == ColorRegister::worldMask) {
        CopyFixed<ColorRegister::worldMask>(out, src);
        return;
      }
      for (auto bits = mask[0]; bits; bits &= bits - 1) {
        const unsigned r = std::countr_zero(bits);
        std::memcpy(out + r * 16, src + r * 4, 16);
      }
      return;
    }
    if (registers == 256) {
      // Two common mesh layouts have fixed runs plus optional rows in
      // the second word. Check all four words before copying any bytes.
      constexpr uint64_t common = 0xfff00017fb0ull;
      constexpr uint64_t extra = 0x60008;
      if (mask[0] == 0x780001e10f70ull && (mask[1] & ~extra) == common &&
          mask[2] == 0x400000 && mask[3] == 0) {
        CopyFixed<0x780001e10f70ull>(out, src);
        CopyFixed<common>(out + 1024, src + 256);
        if (mask[1] & 0x8) CopyFixed<0x8>(out + 1024, src + 256);
        if (mask[1] & 0x20000) CopyFixed<0x20000>(out + 1024, src + 256);
        if (mask[1] & 0x40000) CopyFixed<0x40000>(out + 1024, src + 256);
        CopyFixed<0x400000>(out + 2048, src + 512);
        return;
      }
      if (mask[0] == 0x1f80001e10f0full && (mask[1] & ~uint64_t{0x20000}) == 0x10014 &&
          !(mask[2] | mask[3])) {
        CopyFixed<0x1f80001e10f0full>(out, src);
        CopyFixed<0x10014>(out + 1024, src + 256);
        if (mask[1] & 0x20000) CopyFixed<0x20000>(out + 1024, src + 256);
        return;
      }
    }
    for (unsigned word = 0; word < 4 && word * 64 < registers; ++word) {
      uint64_t bits = mask[word];
      const unsigned left = registers - word * 64;
      if (left < 64) bits &= (uint64_t{1} << left) - 1;
      for (; bits; bits &= bits - 1) {
        const unsigned r = word * 64 + std::countr_zero(bits);
        std::memcpy(out + r * 16, src + r * 4, 16);
      }
    }
  }

  void Update(uint32_t offset, const uint8_t* src, unsigned rows = 15) {
    if (offset < Begin || offset >= End) return;
    if (offset - 0x780u < 0x1e00u) {
      const unsigned r = (offset - 0x780u) >> 4;
      uniformWrites[r >> 8][(r >> 6) & 3] |= uint64_t(rows) << (r & 63);
      predicates.invalidate(r);
    }
    auto* out = native + (offset - Begin) / 4;
#ifdef __aarch64__
    for (unsigned j = 0; j < 16; j += 4)
      vst1q_u32(out + j, vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(src + j * 4))));
#else
    for (unsigned i = 0; i < 16; ++i) out[i] = Big(src + i * 4);
#endif
  }

  static uint32_t Big(const uint8_t* src) {
    uint32_t word;
    std::memcpy(&word, src, 4);
    return __builtin_bswap32(word);
  }

  // Skinning declarations repeatedly resolve the same semantic and stream.
  // Cache only the immutable description. Stride, active palettes and
  // skinned vertex addresses must still come from the current draw.
  void Decode(uint32_t address, const uint8_t* src, uint32_t bytes) {
    decodedAddress = 0;
    if (bytes < 52) return;
    const auto n = std::min(Big(src + 24), 64u);
    if (n > (bytes - 52) / 12) return;
    std::memset(index, 0, sizeof(index));
    for (unsigned i = 0; i < n; ++i) {
      const auto* data = src + 52 + i * 12;
      const unsigned key = Big(data + 8);
      const auto usage = (key >> 16) & 255, channel = (key >> 8) & 255;
      if (usage >= 16 || channel >= 16) return;
      if (index[usage][channel]) continue;  // first matching element wins
      index[usage][channel] = uint8_t(i + 1);
      elements[i] = {Big(data), Big(data + 4)};
    }
    decodedAddress = address;
  }
  const Element* Find(uint8_t usage, uint8_t channel) const {
    if (usage >= 16 || channel >= 16) return nullptr;
    const auto slot = index[usage][channel];
    return slot ? &elements[slot - 1] : nullptr;
  }
};
// This points to storage in the worker, never on the short-lived PPC stack.
inline thread_local NativeBank* replayBank;
inline NativeBank* Bank(uint32_t device) {
  return replayBank && replayBank->mirror == device ? replayBank : nullptr;
}
// These world-space particles use c0,c1,c3 and c21,c22,c24 for
// transforms, c16 and c43..46 for common state, and pixel c20 for color.
// View-space transforms use c29..32 with the same common and color rows.
// The first draw owns a fresh 4 KiB VS upload. No other shader can
// reuse that allocation for a register outside the original mask.
struct ParticleRows {
  static constexpr uint32_t base = 48, stride = 7, capacity = (256 - base) / stride;
  static_assert(((ColorRegister::worldMask | ColorRegister::viewMask) >> base) == 0 && base + stride * capacity <= 256);
  static constexpr int material(uint64_t vs, uint64_t ps) {
    if (vs != ColorRegister::world && vs != ColorRegister::view) return 0;
    return ps == ColorRegister::color ? 1 : ps == ColorRegister::tint ? 2 : 0;
  }

  static bool canDefer(const NativeBank& bank, uint64_t vs, const uint64_t (&vertices)[4],
                       uint64_t ps, const uint64_t (&pixels)[4]) {
    return ColorRegister::accepts(true, vs, vertices, ps, pixels) &&
           bank.UniformChanged(0, vertices);
  }

  uint32_t common[20];
  uint32_t rows[4 * stride];

  // d22b uses c21..24 plus the original guest fetch constant. Keep
  // the stream descriptor as integer bits, even for subnormal patterns.
  void modulation(const uint32_t* wvp, const uint32_t* stream, const float* ndc,
                  float alpha, uint64_t guest) {
    std::memcpy(common, ndc, 16);
    std::memcpy(common + 4, &alpha, 4);
    std::memcpy(common + 5, &guest, 8);
    std::memcpy(rows, wvp, 64);
    std::memcpy(rows + 16, stream, 8);
    std::memset(rows + 18, 0, 8);
  }
  bool sameModulation(const ParticleRows& other) const {
    return !std::memcmp(common, other.common, 28);
  }
  void storeModulation(uint8_t* dst, uint32_t i) const {
    std::memcpy(dst + (base + i * stride) * 16, rows, 80);
  }

  void capture(const NativeBank& bank, bool view = false) {
    const auto* vs = bank.Words(0x780);
    std::memcpy(common, vs + 16 * 4, 16);
    std::memcpy(common + 4, vs + 43 * 4, 64);
    if (view) {
      std::memcpy(rows, vs + 29 * 4, 64);
      std::memset(rows + 16, 0, 32);
      std::memcpy(rows + 24, bank.Words(0x1780 + ColorRegister::offset), 16);
      return;
    }
    std::memcpy(rows, vs, 32);
    std::memcpy(rows + 8, vs + 3 * 4, 16);
    std::memcpy(rows + 12, vs + 21 * 4, 32);
    std::memcpy(rows + 20, vs + 24 * 4, 16);
    std::memcpy(rows + 24, bank.Words(0x1780 + ColorRegister::offset), 16);
  }

  bool matches(const ParticleRows& other) const {
    return std::memcmp(common, other.common, sizeof(common)) == 0;
  }

  // Producer only. In a compatible batch, compare the live fog rows
  // and stream the instance directly to its final, frame-pinned slot.
  // The render thread never holds a pointer to the mutable register bank.
  bool matches(const NativeBank& bank) const {
    return !std::memcmp(common, bank.Words(0x780 + 16*16), 16) &&
           !std::memcmp(common + 4, bank.Words(0x780 + 43*16), 64);
  }
  static void stream(uint8_t* dst, uint32_t i, const NativeBank& bank, bool view, bool alternate) {
    dst += (base + i*stride) * 16;
    const auto* vs = bank.Words(0x780);
    if (view) {
      std::memcpy(dst, vs + 29*4, 64);
      std::memset(dst + 64, 0, 32);
    } else {
      std::memcpy(dst, vs, 32);
      std::memcpy(dst + 32, vs + 3*4, 16);
      std::memcpy(dst + 48, vs + 21*4, 32);
      std::memcpy(dst + 80, vs + 24*4, 16);
    }
    const auto* tint = bank.Words(0x1780 + ColorRegister::offset);
    if (!alternate) std::memcpy(dst + 96, tint, 16);
    else {
      std::memcpy(dst + 96, tint, 12);
      const auto selector = tint[3] | 0x80000000u;
      std::memcpy(dst + 108, &selector, 4);
    }
  }

  void store(uint8_t* dst, uint32_t i, bool alternate = false) const {
    dst += (base + i * stride) * 16;
    if (!alternate) {
      std::memcpy(dst, rows, sizeof(rows));
      return;
    }
    // Only the normalized, strictly positive fade path can set this flag.
    std::memcpy(dst, rows, sizeof(rows) - 4);
    const auto selector = rows[27] | 0x80000000u;
    std::memcpy(dst + sizeof(rows) - 4, &selector, 4);
  }
};
}  // namespace ng2::nx
