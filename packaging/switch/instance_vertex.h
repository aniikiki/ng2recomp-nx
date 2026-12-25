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
  static constexpr uint32_t maxInstances = 512;
  // sc[111].y, one bit per group of instance IDs with matching low bits.
  static constexpr uint32_t transformWord = 1780;
  static constexpr uint32_t matrixOffset = 1792;
  static_assert(transformWord + sizeof(uint32_t) <= matrixOffset);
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
