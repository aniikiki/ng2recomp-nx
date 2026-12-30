#pragma once

#include "instance_vertex.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#if defined(NG2_NX_SMOKE) || defined(NG2_NX_TEST_BOUNDS)
#include <span>
#endif
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace ng2::nx {
// Only used by the validated TU3 instance program. Each bit is for an
// entire restart-separated mesh. Zero always means run the full shader.
struct InstanceBounds {
  using Mask = std::array<uint32_t, 16>;
  static constexpr uint32_t offset = 1472;
  static constexpr uint32_t capacity = sizeof(Mask) * 8;
  static_assert(capacity == InstanceVertex::maxInstances);
  // For the TU3 transform, normal components are zero or at least
  // 1/1023 in magnitude. Require every nonzero mesh and matrix operand
  // to be at least 2^-48. The smallest nonzero product is then 2^-96.
  // Subtracting one from a zero magnitude excludes it from the minimum.
  static constexpr uint32_t productLimit = 0x27800000u - 1;
  static constexpr uint32_t magnitude(float x) {
    return std::bit_cast<uint32_t>(x) & 0x7fffffffu;
  }
  // Matrix arithmetic has looser bounds than the optional clip test.
  // With positions bounded by 8 and coefficients by 2^16, all products
  // are finite and the sum is at most (3*8 + 1) * 2^16 < 2^21.
  static constexpr float transformLimit = 0x1p16f;
  struct TransformMask {
    // Use the final instance index, after any indirect compaction.
    Mask bits;
    TransformMask() { bits.fill(UINT32_MAX); }
    void reject(uint32_t i) { bits[i >> 5] &= ~(1u << (i & 31u)); }
    uint32_t count(uint32_t instances) const {
      uint32_t hits = 0;
      for (uint32_t i = 0; i < (instances >> 5); ++i) hits += std::popcount(bits[i]);
      if (const auto tail = instances & 31u)
        hits += std::popcount(bits[instances >> 5] & ((1u << tail) - 1u));
      return hits;
    }
  };
  // sc[92..107].xy holds one pair per 32 instances. The last .zw
  // belongs to ndcTransform. Write only the two consumed lanes, including
  // the first hidden bit for an empty indirect draw.
  static constexpr uint32_t pairStride = 16;
  static constexpr uint32_t maskBytes = (capacity / 32 - 1) * pairStride + 8;
  static void writeMasks(uint8_t* dst, uint32_t instances, const Mask& hidden,
                         const TransformMask* transforms) {
    const uint32_t words = (std::max(instances, 1u) + 31) >> 5;
    for (uint32_t i = 0; i < words; ++i) {
      const uint32_t pair[] = {hidden[i], transforms ? transforms->bits[i] : 0u};
      std::memcpy(dst + pairStride * i, pair, sizeof(pair));
    }
  }
  bool regularMesh = false;
  static constexpr float margin = 0.125f;
  float lo[3]{}, hi[3]{};
  // Coefficients for w+x, w-x, w+y, w-y, component by component.
  alignas(16) float planes[4][4]{};

  static float load(const uint8_t* src) {
    uint32_t value;
    std::memcpy(&value, src, 4);
    return std::bit_cast<float>(__builtin_bswap32(value));
  }

  static bool bounded(float x, float limit) {
    return (std::bit_cast<uint32_t>(x) & 0x7fffffff) <= std::bit_cast<uint32_t>(limit);
  }

  bool preparePlanes(uint32_t vertices, const float* projection, const float* ndc) {
    regularMesh = false;
    if (!vertices || vertices > InstanceVertex::maxVertices ||
        ndc[0] != 1 || ndc[1] != 1 || ndc[2] != 0 || ndc[3] != 0)
      return false;
    for (unsigned i = 0; i < 4; ++i) {
      const float* r = projection + 4 * i;
      for (unsigned j = 0; j < 4; ++j)
        if (!bounded(r[j], i == 3 ? 2048.f : 4.f)) return false;
      planes[i][0] = r[3] + r[0]; planes[i][1] = r[3] - r[0];
      planes[i][2] = r[3] + r[1]; planes[i][3] = r[3] - r[1];
    }
    return true;
  }

  // Always populate the complete vertex stream, even for a projection
  // or a position outside the range supported by the bounds test.
  bool capture(uint8_t* dst, const uint8_t* mesh, uint32_t vertices, const float* projection, const float* ndc) {
    regularMesh = false;
    if (!vertices || vertices > InstanceVertex::maxVertices) return false;
#if defined(__aarch64__) && defined(__ARM_NEON)
    if (!projection || !preparePlanes(vertices, projection, ndc)) {
      InstanceVertex::packMesh(dst, mesh, vertices);
      return false;
    }
    static_assert(InstanceVertex::vertexStride == 20);
    auto lower = vdupq_n_f32(8.f), upper = vdupq_n_f32(-8.f);
    auto least = vdupq_n_u32(UINT32_MAX), greatest = vdupq_n_u32(0);
    for (uint32_t i = 0; i < vertices; ++i, mesh += 20, dst += 20) {
      auto words = vrev32q_u8(vld1q_u8(mesh));
      vst1q_u8(dst, words);
      uint32_t uv;
      std::memcpy(&uv, mesh + 16, 4);
      uv = __builtin_bswap32(uv);
      std::memcpy(dst + 16, &uv, 4);
      // Never interpret the packed 11:11:10 normal as a float.
      auto xyz = vsetq_lane_u32(0, vreinterpretq_u32_u8(words), 3);
      auto mag = vandq_u32(xyz, vdupq_n_u32(0x7fffffff));
      least = vminq_u32(least, vsubq_u32(mag, vdupq_n_u32(1)));
      greatest = vmaxq_u32(greatest, mag);
      auto position = vreinterpretq_f32_u32(xyz);
      lower = vminq_f32(lower, position);
      upper = vmaxq_f32(upper, position);
    }
    if (vmaxvq_u32(greatest) > std::bit_cast<uint32_t>(8.f)) return false;
    regularMesh = vminvq_u32(least) >= productLimit;
    vst1_f32(lo, vget_low_f32(lower));
    vst1_f32(hi, vget_low_f32(upper));
    lo[2] = vgetq_lane_f32(lower, 2);
    hi[2] = vgetq_lane_f32(upper, 2);
    return true;
#else
    InstanceVertex::packMesh(dst, mesh, vertices);
    return projection && prepare(mesh, vertices, projection, ndc);
#endif
  }

  bool prepare(const uint8_t* mesh, uint32_t vertices, const float* projection, const float* ndc) {
    if (!preparePlanes(vertices, projection, ndc)) return false;
    uint32_t least = UINT32_MAX;
    for (unsigned i = 0; i < vertices; ++i, mesh += InstanceVertex::vertexStride) {
      for (unsigned axis = 0; axis < 3; ++axis) {
        const float x = load(mesh + 4 * axis);
        if (!bounded(x, 8.f)) return false;
        least = std::min(least, magnitude(x) - 1u);
        lo[axis] = i ? std::min(lo[axis], x) : x;
        hi[axis] = i ? std::max(hi[axis], x) : x;
      }
    }
    regularMesh = least >= productLimit;
    return true;
  }

  // Maximise each clip-plane equation over the whole mesh AABB. Never
  // combine failures of different planes. With the input limits above,
  // the sum of absolute terms is at most 2*(2048+3*4*(512+3*4*8)).
  // Even 32 fp32 rounding steps at 2^-23 per path give <0.072 in clip
  // units. The larger guard also covers FTZ and differences in FMA use.
  bool outside(const uint8_t* transform, uint8_t* native = nullptr, bool test = true,
               bool* regular = nullptr) const {
#if defined(__aarch64__) && defined(__ARM_NEON)
    auto row = [&](unsigned i) {
      return vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(transform + i * 16)));
    };
    const auto a = row(0), b = row(1), c = row(2);
    // Store the bit patterns before validating the optional clip test.
    // Even unsupported transforms must reach the full vertex shader.
    if (native) {
      vst1q_u8(native, vreinterpretq_u8_f32(a));
      vst1q_u8(native + 16, vreinterpretq_u8_f32(b));
      vst1q_u8(native + 32, vreinterpretq_u8_f32(c));
    }
    if (!test) return false;
    const float32x4_t limits{4, 4, 4, 512};
    auto valid = vandq_u32(vcleq_f32(vabsq_f32(a), limits), vcleq_f32(vabsq_f32(b), limits));
    valid = vandq_u32(valid, vcleq_f32(vabsq_f32(c), limits));
    const bool canClip = vminvq_u32(valid) != 0;
    if (regular) {
      const auto mag = [](float32x4_t v) { return vreinterpretq_u32_f32(vabsq_f32(v)); };
      const auto minusOne = [&](float32x4_t v) { return vsubq_u32(mag(v), vdupq_n_u32(1)); };
      const auto least = vminq_u32(minusOne(a), vminq_u32(minusOne(b), minusOne(c)));
      *regular = vminvq_u32(least) >= productLimit;
      if (!canClip) {
        const auto largest = vmaxq_u32(mag(a), vmaxq_u32(mag(b), mag(c)));
        *regular &= vmaxvq_u32(largest) <= std::bit_cast<uint32_t>(transformLimit);
      }
    }
    if (!canClip) return false;
    const auto x = vld1q_f32(planes[0]), y = vld1q_f32(planes[1]), z = vld1q_f32(planes[2]);
    auto term = [&]<int i>() {
      return vfmaq_laneq_f32(vfmaq_laneq_f32(vmulq_laneq_f32(x, a, i), y, b, i), z, c, i);
    };
    auto maxTerm = [&]<int i>() {
      const auto t = term.template operator()<i>();
      return vmaxq_f32(vmulq_n_f32(t, lo[i]), vmulq_n_f32(t, hi[i]));
    };
    auto result = vaddq_f32(vld1q_f32(planes[3]), term.template operator()<3>());
    result = vaddq_f32(result, maxTerm.template operator()<0>());
    result = vaddq_f32(result, maxTerm.template operator()<1>());
    result = vaddq_f32(result, maxTerm.template operator()<2>());
    return vminvq_f32(result) < -margin;
#else
    float m[3][4];
    if (native) {
      for (unsigned off = 0; off < InstanceVertex::matrixStride; off += 4) {
        uint32_t u;
        std::memcpy(&u, transform + off, 4);
        u = __builtin_bswap32(u);
        std::memcpy(native + off, &u, 4);
      }
    }
    if (!test) return false;
    bool canClip = true, simple = true;
    for (unsigned i = 0; i < 3; ++i)
      for (unsigned j = 0; j < 4; ++j) {
        m[i][j] = load(transform + 16 * i + 4 * j);
        canClip &= bounded(m[i][j], j == 3 ? 512.f : 4.f);
        if (regular)
          simple &= magnitude(m[i][j]) - 1u >= productLimit && bounded(m[i][j], transformLimit);
      }
    if (regular) *regular = simple;
    if (!canClip) return false;
    for (unsigned plane = 0; plane < 4; ++plane) {
      float maximum = planes[3][plane];
      for (unsigned j = 0; j < 4; ++j) {
        const float t = planes[0][plane] * m[0][j] + planes[1][plane] * m[1][j] +
                        planes[2][plane] * m[2][j];
        maximum += j == 3 ? t : std::max(lo[j] * t, hi[j] * t);
      }
      if (maximum < -margin) return true;
    }
    return false;
#endif
  }

  Mask classify(const uint8_t* transforms, uint32_t instances,
                uint8_t* native = nullptr, bool test = true, TransformMask* products = nullptr) const {
    Mask result{};
    if (products && (!test || !instances || instances > capacity)) products->bits.fill(0);
    if (instances <= capacity) {
      for (uint32_t i = 0; i < instances; ++i, transforms += InstanceVertex::matrixStride) {
        bool regular = false;
        const bool hidden = outside(transforms, native, test, products ? &regular : nullptr);
        if (products && !regular) products->reject(i);
        result[i / 32] |= uint32_t(hidden) << (i % 32);
        if (native) native += InstanceVertex::matrixStride;
      }
    }
    return result;
  }

  // An indirect draw consumes only the stable prefix. Overwrite rejected
  // rows without reading mapped GPU memory or generating a discarded mask.
  uint32_t compact(const uint8_t* transforms, uint32_t instances, uint8_t* native,
                   TransformMask* products = nullptr) const {
    uint32_t visible = 0;
    if (products && (!instances || instances > capacity)) products->bits.fill(0);
    if (instances <= capacity) {
      for (uint32_t i = 0; i < instances; ++i, transforms += InstanceVertex::matrixStride) {
        bool regular = false;
        const bool hidden = outside(transforms, native + visible * InstanceVertex::matrixStride, true,
                                    products ? &regular : nullptr);
        if (!hidden && products && !regular) products->reject(visible);
        visible += !hidden;
      }
    }
    return visible;
  }
};

// The local mesh repeats across different matrix batches. Only cache the
// native-endian vertices and object-space bounds. Every draw still uses
// its own projection, final matrix snapshot, fog and light constants.
struct InstanceMeshes {
  static constexpr unsigned slots = 32, miss = slots;
  static constexpr unsigned stride = InstanceVertex::meshBytes(InstanceVertex::maxVertices);
  static_assert(stride % 256 == 0);
  struct Entry {
    uint32_t address = 0, vertices = 0, pins = 0;
    uint64_t stamp = 0, used = 0;
    bool valid = false, regular = false;
    float lo[3]{}, hi[3]{};
  };
  std::array<Entry, slots> entries{};
  void retire(unsigned slot) {
    for (auto& entry : entries) entry.pins &= ~(1u << slot);
  }
  template<class Clean>
  unsigned bind(unsigned slot, uint64_t now, uint32_t address, unsigned vertices,
                const uint8_t* src, uint8_t* mapped, uint64_t stamp, Clean clean,
                const float* projection, const float* ndc, InstanceBounds& bounds,
                bool& test, bool& hit) {
    hit = false;
    const unsigned size = vertices * InstanceVertex::vertexStride;
    if (!mapped || !projection || !vertices || vertices > InstanceVertex::maxVertices ||
        slot >= 3 || uint64_t(address) + size > (512u << 20)) return miss;
    unsigned free = miss;
    for (unsigned i = 0; i < slots; ++i) {
      auto& e = entries[i];
      if (e.address == address && e.vertices == vertices && clean(address, size, e.stamp)) {
        e.pins |= 1u << slot;
        e.used = now;
        e.stamp = stamp;
        bounds.regularMesh = false;
        test = e.valid && bounds.preparePlanes(vertices,projection,ndc);
        if (test) {
          std::memcpy(bounds.lo, e.lo, 12);
          std::memcpy(bounds.hi, e.hi, 12);
          bounds.regularMesh = e.regular;
        }
        hit = true;
        return i;
      }
      if (!e.pins && (free == miss || e.used < entries[free].used)) free = i;
    }
    // Do not cache a failed view test as a property of the geometry.
    if (free == miss || !bounds.preparePlanes(vertices,projection,ndc)) return miss;
    auto& e = entries[free];
    e = {address,vertices,1u << slot,stamp,now};
    e.valid = test = bounds.capture(mapped + free*stride,src,vertices,projection,ndc);
    e.regular = bounds.regularMesh;
    if (test) {
      std::memcpy(e.lo, bounds.lo, 12);
      std::memcpy(e.hi, bounds.hi, 12);
    }
    return free;
  }
};

// The same five fields are consumed by deko3d and Vulkan. Only the TU3
// program whose instance ID is solely a selector for the three matrix
// rows can use this. The command fits in the padding after SharedConstants.
struct InstanceCommand {
  uint32_t indexCount, instanceCount;
  uint32_t firstIndex = 0;
  int32_t vertexOffset = 0;
  uint32_t firstInstance = 0;
  static constexpr uint32_t offset = 1760;
  static constexpr bool use(uint32_t indices, uint32_t count) {
    return count > 1 && count <= InstanceVertex::maxInstances &&
           uint64_t(indices) * count >= 16384;
  }

  // A fully clipped draw still issues one masked instance. This leaves
  // the render-pass state and command stream intact on both backends.
  static InstanceCommand encode(uint32_t indices, uint32_t visible, InstanceBounds::Mask& mask) {
    mask = {};
    if (!visible) mask[0] = 1;
    return {indices, std::max(visible, 1u)};
  }
};
static_assert(sizeof(InstanceCommand) == 20 && InstanceCommand::offset % 16 == 0);
static_assert(InstanceCommand::offset + sizeof(InstanceCommand) <= InstanceVertex::matrixOffset);

#if defined(NG2_NX_SMOKE) || defined(NG2_NX_TEST_BOUNDS)
// Independent oracle: transform every actual vertex, in double precision,
// with the shader's matrices. All points must fail one common clip plane.
inline bool CheckClipPlane(std::span<const uint8_t> mesh, const uint8_t* matrix, const float* p) {
  if (mesh.empty() || mesh.size() % 20) return false;
  unsigned common = 15;
  for (size_t off = 0; off < mesh.size(); off += 20) {
    double world[4] = {0, 0, 0, 1};
    for (unsigned i = 0; i < 3; ++i) {
      world[i] = InstanceBounds::load(matrix + i * 16 + 12);
      for (unsigned j = 0; j < 3; ++j)
        world[i] += double(InstanceBounds::load(mesh.data() + off + j * 4)) *
                    InstanceBounds::load(matrix + i * 16 + j * 4);
    }
    double x = 0, y = 0, w = 0;
    for (unsigned j = 0; j < 4; ++j) {
      x += world[j] * p[4*j];
      y += world[j] * p[4*j+1];
      w += world[j] * p[4*j+3];
    }
    common &= unsigned(x < -w) | (unsigned(x > w) << 1) |
              (unsigned(y < -w) << 2) | (unsigned(y > w) << 3);
  }
  return common != 0;
}
#endif
}  // namespace ng2::nx
