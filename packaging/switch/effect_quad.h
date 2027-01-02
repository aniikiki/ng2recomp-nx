#pragma once
#include "native_bank.h"
#include "rest_mesh.h"
#include <array>
#include <cmath>
#include <cstring>

namespace ng2::nx {
// For non-border sampling, a linear combination of strictly positive
// RGB565 colors cannot reach the shader's tiny-value threshold. Reject
// unproven interpolations and the three-color BC1 transparent selector.
struct PositiveRGB {
  static constexpr bool full(uint16_t c) {
    return (c & 0xf800) && (c & 0x7e0) && (c & 31);
  }
  static constexpr bool block(uint64_t color, bool bc1) {
    const uint16_t a = color, b = color >> 16;
    const uint32_t s = color >> 32;
    if (!s) return full(a);
    if (s == 0x55555555u) return full(b);
    if (bc1 && a <= b && (s & (s >> 1) & 0x55555555u)) return false;
    return full(a) && full(b);
  }
  static bool scan(const uint8_t* src, unsigned w, unsigned h, bool bc1,
                   unsigned levels, unsigned swizzle) {
    if (!src || levels != 1 || swizzle != 0x688 || !w || !h ||
        w > 256 || h > 256 || ((w | h) & 3u)) return false;
    const unsigned bytes = bc1 ? 8 : 16;
    for (unsigned i = 0; i < w*h/16; ++i) {
      uint64_t color;
      std::memcpy(&color, src + (i+1)*bytes - 8, sizeof(color));
      if (!block(color, bc1)) return false;
    }
    return true;
  }
};

// A single-level BC3 upload can carry a varying alpha mask with no
// color. Check all 16 selectors of every block. Interpolated colors
// are accepted only when both RGB565 endpoints are zero.
struct BlackMask {
  static bool block(uint64_t color) {
    const auto a = uint16_t(color), b = uint16_t(color >> 16);
    const uint32_t selectors = color >> 32;
    return (!a && (!b || !selectors)) || (!b && selectors == 0x55555555u);
  }
  static bool bc3(const uint8_t* src, unsigned width, unsigned height, unsigned levels, unsigned swizzle) {
    // Identity RGBA, no padding or other mip. Bound speculative work
    // on an upload and exit at the first unproven color block.
    if (!src || levels != 1 || swizzle != 0x688 || !width || !height ||
        width > 256 || height > 256 || ((width | height) & 3u)) return false;
    for (unsigned i = 0; i < width * height; i += 16) {
      uint64_t color;
      std::memcpy(&color, src + i + 8, sizeof(color));
      if (!block(color)) return false;
    }
    return true;
  }
};

// d22b / 91c2 only. Test the actual inline 24-byte vertices after the
// final copy. Their color uses 8-in-32 byte order, so byte 12 is alpha.
// No depth writes, stencil, exports, alpha-to-coverage or other targets.
struct ModulateQuad {
  enum Result { visible, zero, outside };
  static Result classify(const uint8_t* src, const ParticleRows& data) {
    if (!src || (data.rows[16] & 3) != 3 || (data.rows[17] & 0x3ffffff) != 98) return visible;
    if (!(src[12] | src[36] | src[60] | src[84]) && std::bit_cast<float>(data.common[4]) >= 0)
      return zero;
    RestMesh::Bounds box;
    for (unsigned v = 0; v < 4; ++v) {
      float p[3];
      for (unsigned i = 0; i < 3; ++i) {
        uint32_t bits;
        std::memcpy(&bits, src + 24*v + 4*i, 4);
        p[i] = std::bit_cast<float>(__builtin_bswap32(bits));
        if (!(std::abs(p[i]) <= 65536)) return visible;
      }
      box.extend(p);
    }
    float ndc[4];
    std::memcpy(ndc, data.common, 16);
    return box.outside(data.rows, ndc) ? outside : visible;
  }
};

// A BC2/3 image can have a completely transparent rim. Certify it
// once from the final linear blocks, before the upload is released.
// Store no material/texture identity beyond its descriptor's lifetime.
struct AlphaRim {
  enum : uint8_t { none, base, single };
  static bool transparent(uint64_t a, bool bc3) {
    if (!bc3) return a == 0;  // DXT3, 16 four-bit alpha values.
    // DXT5. Check the selector of every texel, never infer a block
    // from its endpoints alone. Ignore interpolated zero cases unless
    // both endpoints are zero.
    const unsigned x = uint8_t(a), y = uint8_t(a >> 8);
    const uint64_t codes = a >> 16;
    if (!x && !codes) return true;
    if (!y && codes == 0x249249249249ULL) return true;
    if (x <= y && codes == 0xdb6db6db6db6ULL) return true;
    if (x || y) return false;
    return !(codes & (codes >> 1) & (codes >> 2) & 0x249249249249ULL);
  }
  static uint8_t scan(const uint8_t* data, unsigned width, unsigned height, bool bc3, unsigned levels) {
    if (!data || width != height || (width != 32 && width != 64 && width != 128)) return none;
    const unsigned blocks = width / 4, rim = blocks / 8;
    for (unsigned y = 0; y < blocks; ++y) {
      const bool edge = y < rim || y >= blocks-rim;
      for (unsigned x = 0; x < blocks; ++x) {
        if (!edge && x == rim) x = blocks-rim;
        uint64_t alpha;
        std::memcpy(&alpha, data + 16*(y*blocks + x), sizeof(alpha));
        if (!transparent(alpha, bc3)) return none;
      }
    }
    return levels == 1 ? single : base;
  }
  // Guest HALF2 in 8-in-16 order. Require a full [0,1]^2 mapping,
  // admitting rotations and reflections but no atlas or skew.
  static bool mapped(const uint8_t* v) {
    uint32_t uv[4];
    for (unsigned i = 0; i < 4; ++i) {
      std::memcpy(&uv[i], v + i*8 + 4, 4);
      if ((uv[i] & ~0x003c003cu) || (uint16_t(uv[i]) && uint16_t(uv[i]) != 0x3c) ||
          ((uv[i] >> 16) && (uv[i] >> 16) != 0x3c)) return false;
    }
    return (uv[0] ^ uv[2]) == 0x003c003cu && (uv[1] ^ uv[3]) == 0x003c003cu &&
           uv[0] != uv[1] && uv[1] != uv[2];
  }
};

// The only layout admitted here is the original four vertices at
// (+/-.5,+/-.5). Check all four guest HALF2 words, including their order.
// UVs remain live, and are still read by the selected vertex shader.
struct EffectQuad {
  static bool unit(const uint8_t* vertices) {
    constexpr uint32_t xy[] = {0x003800b8, 0x00b800b8, 0x00b80038, 0x00380038};
    for (unsigned i = 0; i < 4; ++i) {
      uint32_t word;
      std::memcpy(&word, vertices + 8*i, 4);
      if (word != xy[i]) return false;
    }
    return true;
  }

  // For each homogeneous plane the minimum of the linear form on
  // the entire quad is center - (abs(dx)+abs(dy))/2. No perspective
  // divide, depth test, or dependence on a prior frame's visibility.
  static bool outside(const uint32_t* projection, const float* ndc, unsigned centerRow = 2, bool* rim = nullptr) {
    float p[3][4];
    std::memcpy(p, projection, 32);
    std::memcpy(p[2], projection + centerRow*4, 16);
    if (rim) *rim = false;
    for (unsigned axis = 0; axis < 2; ++axis) {
      const float scale = ndc[axis], bias = ndc[axis + 2];
      if (std::abs(scale) != 1.f || !(std::abs(bias) <= .125f)) continue;
      const float center = scale*p[2][axis] + bias*p[2][3];
      if (!(std::abs(center) >= p[2][3])) continue;
      for (float side : {-1.f, 1.f}) {
        const float a = side*scale, w = side*bias - 1.f;
        float distance = a*p[2][axis] + w*p[2][3];
        if (!(distance > 0)) continue;
        float error = 0, span = 0;
        for (unsigned i = 0; i < 3; ++i) {
          if (!(std::abs(p[i][axis]) <= 65536.f && std::abs(p[i][3]) <= 65536.f)) return false;
          error += std::abs(p[i][axis]) + 2*std::abs(p[i][3]);
          if (i < 2) span += std::abs(a*p[i][axis] + w*p[i][3]);
        }
        const float guard = .01f + error * 0x1p-16f;
        if (distance - .5f*span > guard) return true;
        // Look up the texture only if the visible area is confined to
        // a narrow rim. Keep 1/16 (>= 2 texels) of its certified 1/8
        // for filtering, plus a screen-space and a positive-W margin.
        if (rim && distance - .4375f*span > guard + .01f*p[2][3] &&
            p[2][3] > .01f + std::abs(p[0][3]) + std::abs(p[1][3])) *rim = true;
      }
    }
    return false;
  }

  // Observe exact world-row matches only for perf.flag. The projection
  // changed on every combat frame in the trace. Recompute visibility
  // and reuse the upstream world matrix independently of the camera.
  struct Entry { uint32_t world[12]; bool valid; };
  std::array<std::array<Entry, 2>, 512> directory{};
  bool repeat(const ParticleRows& data) {
    const auto* rows = data.rows;
    const auto index = ((rows[8] ^ std::rotl(rows[10], 13) ^ rows[0]) * 0x9e3779b1u) >> 23;
    auto& pair = directory[index];
    Entry* dest = &pair[0];
    for (auto& e : pair) {
      if (!e.valid) { dest = &e; break; }
      if (!std::memcmp(e.world, rows, 48)) return true;
    }
    std::memcpy(dest->world, rows, 48);
    dest->valid = true;
    return false;
  }
};
}  // namespace ng2::nx
