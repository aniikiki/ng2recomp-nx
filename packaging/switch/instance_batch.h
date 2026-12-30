#pragma once

#include "native.h"
#include "tu3_kernels.h"
#include <algorithm>
#include <cmath>

#if defined(__aarch64__)
namespace ng2::nx::instances {
using Vec = float32x4_t;

inline Vec reverse(Vec a) {
  auto b = vrev64q_f32(a);
  return vextq_f32(b, b, 2);
}

inline bool bounded(Vec a, float bound) {
  return vminvq_u32(vcleq_f32(vabsq_f32(a), vdupq_n_f32(bound))) != 0;
}

// Row-major in guest order. Dot products reduce as (x+y)+(z+w) like
// vmsum4fp128 on the target. The TU3 unit is built with -ffp-contract=off.
struct Matrix {
  Vec x, y, z, t;

  static Matrix load(const uint8_t* src) {
    return {BigFloats(src), BigFloats(src + 16), BigFloats(src + 32), BigFloats(src + 48)};
  }

  bool affine(float maxBasis, float maxPosition) const {
    return x[3] == 0 && y[3] == 0 && z[3] == 0 && t[3] == 1 && bounded(x, maxBasis) &&
           bounded(y, maxBasis) && bounded(z, maxBasis) && bounded(t, maxPosition);
  }

  Vec point(Vec p) const {
    auto a = vaddq_f32(vmulq_laneq_f32(z, p, 2), t);
    a = vaddq_f32(vmulq_laneq_f32(y, p, 1), a);
    return vaddq_f32(vmulq_laneq_f32(x, p, 0), a);
  }

  Vec row(Vec v) const {
    return vaddq_f32(vaddq_f32(vmulq_laneq_f32(x, v, 0), vmulq_laneq_f32(y, v, 1)),
                     vaddq_f32(vmulq_laneq_f32(z, v, 2), vmulq_laneq_f32(t, v, 3)));
  }

  Matrix combine(const Matrix& local) const {
    return {row(local.x), row(local.y), row(local.z), row(local.t)};
  }

  // Only the first three columns reach the guest vertex stream.
  void pack(uint8_t* dst) const {
    auto a = vzip1q_f32(x, y), b = vzip1q_f32(z, t);
    auto c = vzip2q_f32(x, y), d = vzip2q_f32(z, t);
    StoreFloats(dst, vcombine_f32(vget_low_f32(a), vget_low_f32(b)));
    StoreFloats(dst + 16, vcombine_f32(vget_high_f32(a), vget_high_f32(b)));
    StoreFloats(dst + 32, vcombine_f32(vget_low_f32(c), vget_low_f32(d)));
  }
};

struct Camera {
  Vec origin, left[4], right[4], planes[6];

  // TU3 has just normalized six planes on its stack for the first child.
  // Reuse the actual rounded coefficients. Quaternions are in VMX lane
  // order (w,z,y,x). Keep the original two four-dot reductions.
  bool prepare(const uint8_t* view, const uint8_t* data) {
    origin = BigFloats(view);
    const Vec q = reverse(BigFloats(view + 16));
    if (!bounded(origin, 512) || !bounded(q, 1.01f) ||
        std::abs(vaddvq_f32(vmulq_f32(q, q)) - 1.f) > 0.001f)
      return false;
    const Vec conjugate{q[0], -q[1], -q[2], -q[3]};
    left[0] = conjugate;
    left[1] = Vec{q[0], q[1], q[2], -q[3]};
    left[2] = Vec{q[0], -q[1], q[2], q[3]};
    left[3] = Vec{q[0], q[1], -q[2], q[3]};
    right[0] = q;
    const Vec h = vextq_f32(conjugate, conjugate, 2);
    const Vec j = vrev64q_f32(conjugate);
    const Vec k = reverse(conjugate);
    right[1] = Vec{j[0], j[1], j[2], -j[3]};
    right[2] = Vec{h[0], -h[1], h[2], h[3]};
    right[3] = Vec{k[0], k[1], -k[2], k[3]};
    for (unsigned i = 0; i < 6; ++i) {
      const auto p = BigFloats(data + i * 16);
      auto n = vsetq_lane_f32(0, p, 3);
      if (!bounded(p, 32768) || std::abs(vaddvq_f32(vmulq_f32(n, n)) - 1.f) > 0.001f) return false;
      planes[i] = reverse(p);
    }
    return true;
  }

  float distance(Vec center, float* distances = nullptr) const {
    Vec p = reverse(vsetq_lane_f32(0, vsubq_f32(center, origin), 3));
    Vec u = DotRows(vmulq_f32(left[0], p), vmulq_f32(left[1], vrev64q_f32(p)),
                    vmulq_f32(left[2], vextq_f32(p, p, 2)), vmulq_f32(left[3], reverse(p)));
    Vec v = DotRows(vmulq_f32(right[0], u), vmulq_f32(right[1], u), vmulq_f32(right[2], u),
                    vmulq_f32(right[3], u));
    v = vsetq_lane_f32(1.f, v, 0);
    auto a = DotRows(vmulq_f32(planes[0], v), vmulq_f32(planes[1], v), vmulq_f32(planes[2], v),
                     vmulq_f32(planes[3], v));
    auto b = vpaddq_f32(vmulq_f32(planes[4], v), vmulq_f32(planes[5], v));
    auto tail = vpadd_f32(vget_low_f32(b), vget_high_f32(b));
    if (distances) {
      vst1q_f32(distances, a);
      vst1_f32(distances + 4, tail);
    }
    return std::max(vmaxvq_f32(a), vmaxv_f32(tail));
  }
};

// Point-centered spheres in TU3's 112-byte effect stream. Rotation and
// scale affect the basis only. With an exactly zero local center the
// transformed point is the translation and the radius is passed unchanged.
class PointBatch {
  Camera camera;
  float radius{};
  uint8_t* scratch = nullptr;

 public:
  enum class Path { Original, Outside, Inside };

  // The visible path still calls the original stream writer. It must not
  // take its early exit before another point restores the temporary state.
  static bool canAppend(const uint8_t* stream) {
    const uint32_t ring = BigWord(stream + 124);
    const uint32_t capacity = BigWord(stream + 180);
    return ring < 3 && capacity <= INT32_MAX && BigWord(stream + 112 + ring * 4) < capacity;
  }

  // The caller copied the view and sphere once before entering the loop.
  // Obtain the actual plane coefficients after the first complete test.
  void observe(uint8_t* stack, float scale) {
    scratch = nullptr;
    const auto sphere = BigFloats(stack + 288);
    radius = sphere[3];
    if (sphere[0] == 0 && sphere[1] == 0 && sphere[2] == 0 &&
        radius >= 0 && radius < 128 && std::abs(scale) <= 128 &&
        camera.prepare(stack + 432, stack - 464 + 160))
      scratch = stack - 464 + 256;
  }

  Path classify(const uint8_t* record) const {
    if (!scratch) return Path::Original;
    // TU3 replaces the fourth word with the homogeneous coordinate 1.
    const auto p = vsetq_lane_f32(1, BigFloats(record), 3);
    if (!bounded(p, 512) || !bounded(BigFloats(record + 32), 4096)) return Path::Original;
    float distances[6];
    const float d = camera.distance(p, distances);
    // TU3 returns 1 immediately after all six tests if the entire sphere
    // is inside. Leave tangencies and every edge/segment test to TU3.
    if (!(d > radius || d < -radius)) return Path::Original;
    // Match the scratch stores through the first separating plane. Later
    // spheres can return sooner and leave the other distances in place.
    for (unsigned i = 0; i < 6; ++i) {
      StoreFloats(scratch + i * 16, vdupq_n_f32(distances[i]));
      if (distances[i] > radius) return Path::Outside;
    }
    return Path::Inside;
  }
};

constexpr unsigned maxParts = 15;  // TU3 stores 15 records before the pose pointers
constexpr unsigned maxPoses = 64;  // larger batches use the original loop
struct Pose {
  const uint8_t* rows;
  float extent;
  bool prepare(const uint8_t* src, unsigned parts, const Vec* spheres) {
    rows = src;
    extent = 0;
    for (unsigned i = 0; i < parts; ++i) {
      const auto m = Matrix::load(src + 64 * i);
      if (!m.affine(2, 16)) return false;
      auto center = vsetq_lane_f32(0, m.point(spheres[i]), 3);
      // The parent basis has Frobenius norm <= sqrt(3.02). Quaternion
      // and plane normal lengths contribute <= 1.002. Round up and
      // leave 1/4 world unit for the bounded float reductions. Include
      // the original unscaled child radius in the outer test.
      auto length = std::sqrt(vaddvq_f32(vmulq_f32(center, center)));
      extent = std::max(extent, 1.76f * length + spheres[i][3] + 0.25f);
    }
    return true;
  }
};

struct Result {
  uint32_t mask;
  uint8_t rows[maxParts][48];
  enum class Path { Original, Outside, Inside, Mixed };

  // No stream changes until the entire group is decided. A sphere
  // across an edge may need TU3's segment test. Replay that group
  // unchanged, including its original matrix and register writes.
  Path classify(const Camera& camera, const Matrix& parent, const Pose& pose, const Vec* spheres,
                unsigned parts) {
    mask = 0;
    if (!parent.affine(2, 512)) return Path::Original;
    auto sq = vaddq_f32(vmulq_f32(parent.x, parent.x), vmulq_f32(parent.y, parent.y));
    if (vaddvq_f32(vaddq_f32(sq, vmulq_f32(parent.z, parent.z))) > 3.02f) return Path::Original;
    const auto dist = camera.distance(parent.t);
    if (dist > pose.extent) return Path::Outside;
    const bool inside = dist < -pose.extent;
    for (unsigned j = 0; j < parts; ++j) {
      auto child = parent.combine(Matrix::load(pose.rows + 64 * j));
      if (!inside) {
        auto d = camera.distance(child.point(spheres[j]));
        if (d > spheres[j][3]) continue;
        if (!(d <= 0)) return Path::Original;
      }
      mask |= 1u << j;
      child.pack(rows[j]);
    }
    return inside ? Path::Inside : Path::Mixed;
  }
};
}  // namespace ng2::nx::instances
#endif
