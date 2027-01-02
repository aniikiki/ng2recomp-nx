#pragma once

#include <cstdint>
#include <cstring>
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace ng2::nx {
// The instance shader reads a 5-word vertex and three 4-word matrix
// rows. Bit 0 remains dynamic. The cache generator checks this contract
// against the exact constants folded into the separate DKSH.
struct InstanceVertex {
  static constexpr uint64_t hash = 0x928fe7bf0651686bull;
  // Only this fragment program consumes the five retained outputs.
  // A rectangle would run an intermediate geometry stage with ten inputs.
  static constexpr uint64_t pixel = 0x1de6b1fa6435a056ull;
  static constexpr bool compatible(uint64_t ps, bool triangleStrip) {
    return ps == pixel && triangleStrip;
  }
  static constexpr uint32_t mask = 0x1fe2;
  static constexpr uint32_t bits[] = {0x1e2, 0x3e2, 0x7e2, 0xfe2, 0x1fe2};
  static constexpr uint32_t count = sizeof(bits) / sizeof(bits[0]);
  static constexpr uint32_t endian = 2;
  static constexpr uint32_t matrixStride = 3 * 4 * sizeof(float);
  // These programs derive every slot-94 fetch from the same vertex ID
  // quotient. The native instanced variant above has its own upload path.
  static constexpr bool indexedMatrices(uint64_t vs) {
    switch (vs) {
      case 0x120468b401196468ull:
      case 0x2e067716c126ca71ull:
      case 0x6398bf050ed36c0eull:
      case 0x6f063b96cce821fcull:
      case 0x773ce59a94b90c17ull:
      case 0x7ac906ea18be413bull:
      case 0xa2c073cdadb64d44ull:
      case 0xb856595ad9c51546ull:
        return true;
      default:
        return false;
    }
  }
  // floor((vertexID + 0.5) * rcp(c200.x)). For a zero-based 16-bit
  // strip and a power of two in [1, 32768] both operations are exact.
  // 0xffff denotes a missing maximum. Zero bytes means no restriction.
  static constexpr uint32_t matrixPrefix(uint32_t bytes, uint32_t maximum, uint32_t stepBits) {
    if (maximum >= 0xffffu || stepBits < 0x3f800000u || stepBits > 0x47000000u ||
        (stepBits & 0x7fffffu)) return 0;
    const auto end = ((maximum >> ((stepBits >> 23) - 127)) + 1) * matrixStride;
    return end < bytes ? end : 0;
  }
  // A second use of the same range may require more rows or all of them.
  // Once unrestricted, no subsequent draw can narrow it again this frame.
  static constexpr uint32_t extendPrefix(uint32_t current, uint32_t next) {
    return current && next ? (current > next ? current : next) : 0;
  }
  static constexpr uint32_t maxInstances = 512;
  static constexpr uint32_t matrixOffset = 1792;
  // The first 110 uint4s are shared with the pixel shader. The dynamic
  // extent includes only complete rows for this draw, rounded for deko3d.
  static constexpr uint32_t uniformBytes(uint32_t instances) {
    if (instances <= 1 || instances > maxInstances) return matrixOffset;
    return (matrixOffset + instances * matrixStride + 255u) & ~255u;
  }
  static constexpr uint32_t vertexStride = 20;
  static constexpr uint32_t maxVertices = 512;
  static constexpr uint32_t meshBytes(uint32_t vertices) {
    return (vertexStride * vertices + 15u) & ~15u;
  }

  // Read the already synchronized slot-95 snapshot once. Preserve the
  // packed normal and UV bit patterns, including all half-float encodings.
  static void packMesh(uint8_t* dst, const uint8_t* src, uint32_t vertices) {
    const uint32_t bytes = vertices * vertexStride;
    uint32_t i = 0;
#if defined(__aarch64__) && defined(__ARM_NEON)
    for (; i + 16 <= bytes; i += 16)
      vst1q_u8(dst + i, vrev32q_u8(vld1q_u8(src + i)));
#endif
    for (; i < bytes; i += 4) {
      uint32_t word;
      std::memcpy(&word, src + i, 4);
      word = __builtin_bswap32(word);
      std::memcpy(dst + i, &word, 4);
    }
  }
  static constexpr uint32_t streamAddress(uint32_t fetch) { return fetch & 0x1ffffffc; }
  static constexpr uint32_t streamSize(uint32_t fetch) { return fetch & 0x3fffffc; }

  // A draw may bind the entire remainder of an instance pool. Only move
  // slot 94 past slot 95 if both ranges are valid and disjoint.
  static constexpr bool separate(const uint32_t (&matrix)[2], const uint32_t (&mesh)[2]) {
    const uint32_t m = streamAddress(matrix[0]), v = streamAddress(mesh[0]);
    const uint32_t ms = streamSize(matrix[1]), vs = streamSize(mesh[1]);
    return ms && vs && ms <= (16u << 20) && vs <= (16u << 20) &&
           m + ms <= (512u << 20) && v + vs <= (512u << 20) &&
           (m + ms <= v || v + vs <= m);
  }

  static constexpr uint32_t select(uint32_t flags, uint32_t matrixWord, uint32_t vertexWord) {
    if ((matrixWord & 3) == endian && (vertexWord & 3) == endian) {
      for (uint32_t i = 0; i < count; ++i)
        if ((flags & mask) == bits[i]) return i;
    }
    return count;
  }
};

struct InstanceProgram {
  const uint8_t* code;
  uint32_t size;
};
}  // namespace ng2::nx
