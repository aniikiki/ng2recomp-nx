#pragma once

#include "lighting_vertex.h"
#include "skin_stream.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>

namespace ng2::nx {

// Bounds after perspective division for a front-to-back exchange. Only
// used on the current command list, never as a previous-frame visibility
// prediction. Invalid/overlapping intervals always retain submission order.
struct OpaqueSpan {
  float low = 1.f, high = 0.f;
  bool valid() const { return low <= high; }
  bool nearer(const OpaqueSpan& other) const {
    return valid() && other.valid() && low > other.high + 0x1p-16f;
  }
  static bool mesh(uint64_t vs, uint64_t ps) {
    return ((vs == 0x50fbc464c050f4dcULL || vs == 0x63dba211f09cfa2eULL) &&
            ps == 0x855d739ccff31104ULL) ||
           (vs == 0x736d6a13f0311afdULL && ps == 0xf7bec68d4b861b81ULL) ||
           (vs == 0x9373e6b1b65c15fbULL && ps == 0x69a5e20f742a2289ULL);
  }
  // The supported TU3 position programs use WorldViewProj at c21.
  // Bound the numerator of window depth directly. On a reversed
  // viewport Z and W are strongly correlated. Bounding each first
  // loses the cancellation in W-Z, even for a small distant object.
  static OpaqueSpan project(const float* lo, const float* hi, const uint32_t* rows,
                            float nearZ, float farZ) {
    if (!((nearZ == 0 && farZ == 1) || (nearZ == 1 && farZ == 0))) return {};
    float m[4][4];
    std::memcpy(m, rows, sizeof(m));
    auto numerator = [reverse = nearZ == 1](const float* r) { return reverse ? r[3]-r[2] : r[2]; };
    float low = numerator(m[3]), high = low, minW = m[3][3], maxW = minW;
    float mag = std::abs(m[3][2]) + std::abs(minW);
    if (!(mag <= 131072)) return {};
    for (unsigned i = 0; i < 3; ++i) {
      const float z = m[i][2], w = m[i][3], d = numerator(m[i]);
      if (!(std::abs(w) <= 65536 && std::abs(z) <= 65536 &&
            lo[i] >= -65536 && hi[i] <= 65536 && lo[i] <= hi[i])) return {};
      low  += std::min(lo[i]*d, hi[i]*d);
      high += std::max(lo[i]*d, hi[i]*d);
      minW += std::min(lo[i]*w, hi[i]*w);
      maxW += std::max(lo[i]*w, hi[i]*w);
      mag += std::max(std::abs(lo[i]), std::abs(hi[i])) * (std::abs(w) + std::abs(z));
    }
    // Include the error of both original dot products, even if W-Z
    // almost cancels. Never exchange boxes crossing a depth plane.
    const float error = mag * 0x1p-18f + 0x1p-20f;
    low -= error;
    high += error;
    minW -= error;
    maxW += error;
    if (!(low > 0 && minW > 0)) return {};
    float top = high/minW;
    if (high >= minW) {
      // Large variation in W can make the two intervals overlap even
      // when the box is wholly in front of the opposite clip plane.
      if (nearZ != 1) return {};
      float z = m[3][2];
      for (unsigned i = 0; i < 3; ++i)
        z += std::min(lo[i]*m[i][2], hi[i]*m[i][2]);
      if (!(z > error)) return {};
      top = 1.f - (z - error)/maxW;
    }
    return {low/maxW - 0x1p-21f, top + 0x1p-21f};
  }
};

// A hint from an earlier frame can only reserve work. Only the complete
// Swap snapshot authorizes replacing the joint block in the vertex program.
struct RestMesh {
  static constexpr unsigned maxJoints = 64, maxBytes = maxJoints * 48;
  // Each vertex range stays contiguous for Guest.Load3(vertexId * stride).
  // A large part can span multiple pages without splitting a strip.
  static constexpr unsigned bytes = 6 * 1024 * 1024, pageBytes = 4096;
  static constexpr unsigned pages = bytes / pageBytes, blocks = 128;
  static constexpr unsigned perFrame = 512;
  // Finish directly identified color work first. Historical hints break
  // ties within each remaining size class. Keep a separate caster lane
  // so that its small guaranteed allowance never goes to color work.
  static constexpr unsigned firstCaster = 6, workQueues = firstCaster + 3;
  static constexpr unsigned workQueue(unsigned priority, bool direct, bool history) {
    if (priority == 2) return firstCaster + (direct ? 0 : history ? 1 : 2);
    if (direct) return priority;
    return 2 + 2 * priority + unsigned(!history);
  }
  // One table per fenced command-list slot. The renderer never waits
  // for Swap. Until the exact final pose confirms the prediction, record
  // the ordinary indirect draw whose count will be filled before submit.
  struct CullTable {
    static constexpr unsigned limit = 512;
    std::array<std::atomic<bool>, limit> hidden{};
    uint16_t reserve(size_t i) {
      if (i >= limit) return 0;
      hidden[i].store(false, std::memory_order_relaxed);
      return uint16_t(i + 1);
    }
    void confirm(size_t i) {
      if (i < limit) hidden[i].store(true, std::memory_order_release);
    }
    bool omit(uint16_t token) const {
      return token && hidden[token - 1].load(std::memory_order_acquire);
    }
  };
  struct Mesh {
    uint32_t offset, generation, count, stride;
    unsigned required = 0;  // Per-stream prefix, independent of the other parts in this pose.
    unsigned priority() const { return stride == 28 ? 2 : count > 4096 ? 1 : 0; }
    bool operator==(const Mesh&) const = default;
    unsigned width() const { return stride == 28 ? 12 : stride < 44 ? 24 : 36; }
    bool fits() const { return count && SkinStream::accepts(stride) && count <= SkinStream::pageSize / stride; }
    unsigned size() const { return count * width(); }
    unsigned pageCount() const { return (size() + pageBytes - 1) / pageBytes; }
  };
  struct Bounds {
    float lo[3]{INFINITY, INFINITY, INFINITY}, hi[3]{-INFINITY, -INFINITY, -INFINITY};
    void extend(const float* p) {
      for (unsigned i = 0; i < 3; ++i) {
        lo[i] = std::min(lo[i], p[i]);
        hi[i] = std::max(hi[i], p[i]);
      }
    }
    // Four packed light positions, in the same space as the c21 strip.
    // Distance to the AABB is a lower bound for every covered vertex.
    // Expand each radius by 1/64 unit and 1/1024 relative before squaring.
    // The slack covers subnormal inputs, rounding and the TU3 distance bias.
    // Unknown slots stay enabled. No sorting or renumbering of lights.
    unsigned lightMask(const uint32_t* positions, unsigned mask) const {
      if (!positions || !mask || mask > 15) return mask;
      for (unsigned i = 0; i < 3; ++i)
        if (!(lo[i] >= -65536 && hi[i] <= 65536 && lo[i] <= hi[i])) return mask;
#if defined(__aarch64__) && defined(__ARM_NEON)
      if (mask == 15) {
        // Only this mask guarantees four readable slots. Validate the
        // raw IEEE-754 words before doing arithmetic on guest inputs.
        const auto p = vld4q_u32(positions);
        auto xyz = vmaxq_u32(vshlq_n_u32(p.val[0], 1), vshlq_n_u32(p.val[1], 1));
        xyz = vmaxq_u32(xyz, vshlq_n_u32(p.val[2], 1));
        const auto valid = vcleq_u32(vmaxq_u32(vshrq_n_u32(xyz, 1), p.val[3]), vdupq_n_u32(0x47800000u));
        const auto r = vreinterpretq_f32_u32(vandq_u32(valid, p.val[3]));
        const auto radius = vaddq_f32(r, vaddq_f32(vmulq_n_f32(r, 0x1p-10f), vdupq_n_f32(0x1p-6f)));
        float32x4_t sq = vdupq_n_f32(0);
        for (unsigned i = 0; i < 3; ++i) {
          const auto t = vreinterpretq_f32_u32(vandq_u32(valid, p.val[i]));
          const auto a = vsubq_f32(vdupq_n_f32(lo[i]), t);
          const auto b = vsubq_f32(t, vdupq_n_f32(hi[i]));
          const auto d = vmaxq_f32(vmaxq_f32(a, b), vdupq_n_f32(0));
          sq = vaddq_f32(sq, vmulq_f32(d, d));
        }
        const auto far = vandq_u32(valid, vcgtq_f32(sq, vmulq_f32(radius, radius)));
        return vaddvq_u32(vbicq_u32(uint32x4_t{1, 2, 4, 8}, far));
      }
#endif
      unsigned result = mask;
      for (; mask; mask &= mask - 1) {
        float p[4];
        std::memcpy(p, positions + 4 * __builtin_ctz(mask), sizeof(p));
        if (!(p[3] >= 0 && p[3] <= 65536)) continue;
        const float radius = p[3] + (p[3]*0x1p-10f + 0x1p-6f);
        float sq = 0;
        for (unsigned i = 0; i < 3; ++i) {
          if (!(std::abs(p[i]) <= 65536)) { sq = 0; break; }
          const auto d = std::max({0.f, lo[i] - p[i], p[i] - hi[i]});
          sq += d*d;
        }
        if (sq > radius*radius) result &= ~(mask & -mask);
      }
      return result;
    }

    // All vertices must lie strictly outside one homogeneous XY plane.
    // Include TU3's post-projection half pixel shift. Do not use Z, the
    // depth clip convention, occlusion, a different camera or a screen rect.
    bool outside(const uint32_t* projection, const float* ndc) const {
#if defined(__aarch64__) && defined(__ARM_NEON)
      // Both signs of an axis share the projection and error margin.
      // Keep the double-precision sums in row order. Validate X and Y
      // separately so an unusable axis cannot change an earlier decision.
      float m[4][4];
      std::memcpy(m, projection, sizeof(m));
      const float32x4_t lb{lo[0], lo[1], lo[2], 1.f};
      const float32x4_t ub{hi[0], hi[1], hi[2], 1.f};
      const auto ordered = vcleq_f32(lb, ub);
      const auto lower = vcgeq_f32(lb, vdupq_n_f32(-65536.f));
      const auto upper = vcleq_f32(ub, vdupq_n_f32(65536.f));
      if (!vminvq_u32(vandq_u32(ordered, vandq_u32(lower, upper)))) return false;
      const auto a01 = vmaxq_f32(vabsq_f32(vld1q_f32(m[0])), vabsq_f32(vld1q_f32(m[1])));
      const auto a23 = vmaxq_f32(vabsq_f32(vld1q_f32(m[2])), vabsq_f32(vld1q_f32(m[3])));
      const auto peak = vmaxq_f32(a01, a23);
      for (unsigned axis = 0; axis < 2; ++axis) {
        if (std::abs(ndc[axis]) != 1 || !(std::abs(ndc[2 + axis]) <= 0.125f)) continue;
        if (!(peak[axis] <= 65536 && peak[3] <= 65536)) return false;
        float64x2_t distance{};
        double magnitude = 0;
        for (unsigned i = 0; i < 4; ++i) {
          double a = m[i][axis], w = m[i][3];
          const double row = ndc[axis] * a + ndc[axis + 2] * w;
          const double low = i == 3 ? 1 : lo[i];
          const double high = i == 3 ? 1 : hi[i];
          const auto k = vsubq_f64(float64x2_t{-row, row}, vdupq_n_f64(w));
          const auto corner = vbslq_f64(vcgtzq_f64(k), vdupq_n_f64(low), vdupq_n_f64(high));
          distance = vaddq_f64(distance, vmulq_f64(k, corner));
          magnitude += (std::abs(a) + 2 * std::abs(w)) * std::max(std::abs(low), std::abs(high));
        }
        if (vmaxvq_f64(distance) > 0.01 + magnitude * 0x1p-16) return true;
      }
      return false;
#else
      return scalarOutside(projection, ndc);
#endif
    }

    bool scalarOutside(const uint32_t* projection, const float* ndc) const {
      float m[4][4];
      std::memcpy(m, projection, sizeof(m));
      for (unsigned i = 0; i < 3; ++i)
        if (!(lo[i] >= -65536 && hi[i] <= 65536 && lo[i] <= hi[i])) return false;
      for (unsigned axis = 0; axis < 2; ++axis) {
        if (std::abs(ndc[axis]) != 1 || !(std::abs(ndc[2 + axis]) <= 0.125f)) continue;
        for (float sign : {-1.f, 1.f}) {
          double minDistance = 0, magnitude = 0;
          for (unsigned i = 0; i < 4; ++i) {
            double a = m[i][axis], w = m[i][3];
            if (!(std::abs(a) <= 65536 && std::abs(w) <= 65536)) return false;
            double k = sign * (ndc[axis] * a + ndc[axis+2] * w) - w;
            minDistance += k * (i == 3 ? 1 : k > 0 ? lo[i] : hi[i]);
            magnitude += (std::abs(a) + 2 * std::abs(w)) *
                         (i == 3 ? 1 : std::max(std::abs(lo[i]), std::abs(hi[i])));
          }
          // Over 64 binary32 roundoffs for three multiplies, three adds
          // and the NDC correction. Leave all boundary cases to hardware.
          if (minDistance > 0.01 + magnitude * 0x1p-16) return true;
        }
      }
      return false;
    }

#ifdef NG2_NX_SMOKE
    // Independent oracle. Check every vertex against all four hardware
    // clip planes with the actual uploaded constants, not the CPU box.
    static bool check(const uint8_t* points, unsigned stride, unsigned count, bool guest,
                      const uint8_t* projection, const float* ndc) {
      float m[4][4];
      std::memcpy(m, projection, sizeof(m));
      unsigned common = 15;
      while (count-- && common) {
        float p[3];
        for (unsigned i = 0; i < 3; ++i) {
          uint32_t bits;
          std::memcpy(&bits, points + 4*i, 4);
          p[i] = std::bit_cast<float>(guest ? __builtin_bswap32(bits) : bits);
        }
        float clip[4];
        for (unsigned i = 0; i < 4; ++i)
          clip[i] = p[0]*m[0][i] + (p[1]*m[1][i] + (p[2]*m[2][i] + m[3][i]));
        const auto w = clip[3];
        const float x = clip[0]*ndc[0] + ndc[2]*w;
        const float y = clip[1]*ndc[1] + ndc[3]*w;
        common &= (x < -w) | ((x > w) << 1) | ((y < -w) << 2) | ((y > w) << 3);
        points += stride;
      }
      return common != 0;
    }
#endif
  };

  // One conservative bound over all previously ready parts of a pose.
  // A new or changed part must independently prove containment. Each
  // view (including the caster view) uses its own exact projection.
  struct Model {
    Bounds bounds;
    uint32_t view[16]{};
    float shift[4]{};
    bool measured = false, rejected = false;
    bool outside(const Bounds& part, const uint32_t* projection, const float* ndc) {
      for (unsigned i = 0; i < 3; ++i)
        if (!(part.lo[i] >= bounds.lo[i] && part.hi[i] <= bounds.hi[i])) return false;
      if (!measured || std::memcmp(view, projection, 64) || std::memcmp(shift, ndc, 16)) {
        std::memcpy(view, projection, 64);
        std::memcpy(shift, ndc, 16);
        rejected = bounds.outside(view, shift);
        measured = true;
      }
      return rejected;
    }
    void include(const Bounds& part) { bounds.extend(part.lo); bounds.extend(part.hi); measured = false; }
  };

  struct Pose {
    Model model;
    // A previously identified pose may keep its bake priority after a
    // slot is recycled. Never use this hint to validate a draw.
    bool linked = false;
    uint32_t address = 0, joints = 0, repeats = 0;
    uint64_t last = 0, revision = 0;
    alignas(16) uint8_t raw[maxBytes], packed[maxBytes];
    uint32_t meta[4];
    bool warm(uint64_t frame) const { return repeats >= 3 && frame - last <= 6; }
    void copy(uint8_t* dst) const {
      std::memcpy(dst, packed, joints * 48);
      std::memcpy(dst + GeometryVertex::paletteBytes, meta, sizeof(meta));
    }
    bool update(uint64_t frame, uint32_t key, const uint8_t* src, unsigned n, uint8_t* dst,
                const Pose* fromSameSnapshot = nullptr) {
      const auto size = n * 48;
      // A shorter prefix is still known. An extension is checked on the
      // next observation, never against bytes from an older pose.
      const bool same = n && n <= joints && key == address && !std::memcmp(raw, src, size);
      if (!same || n != joints || frame - last > 6) linked = false;
      if (n > maxJoints) {
        if (dst) GeometryVertex::pack(dst, src, n);
        return false;
      }
      if (same) {
        if (frame - last > 6) repeats = 0;
        else if (frame != last && repeats < 3) ++repeats;
      } else {
        address = key;
        repeats = 0;
      }
      model = {};
      if (!same || joints != n) {
        ++revision;
        joints = n;
        std::memcpy(raw, src, size);
        // Write back from cached memory. Never read a GPU upload to
        // populate the CPU pose history.
        if (fromSameSnapshot && fromSameSnapshot->joints >= n) {
          // Only the shorter pass takes this path. An exceptional joint
          // outside its range must not become either of its two sentinels.
          std::memcpy(packed, fromSameSnapshot->packed, size);
          for (unsigned i = 0; i < 2; ++i) {
            const auto bad = fromSameSnapshot->meta[i];
            meta[i] = bad < n ? bad : 256;
          }
          meta[2] = meta[3] = 0;
        } else {
          GeometryVertex::pack(packed, raw, n, meta);
        }
      }
      if (dst) copy(dst);
      last = frame;
      return same;
    }
  };
  struct Entry {
    Mesh mesh{};
    unsigned joints = 0, completed = 0, pins = 0;
    uint64_t used = 0;
    // Entries are immutable for one exact mesh, generation and palette
    // prefix. This also follows the guest's rotating palette addresses.
    bool linked = false;
    bool associate(uint64_t frame, bool direct) {
      linked = direct || (linked && frame - used <= 6);
      return linked;
    }
    uint32_t offset = 0;
    int next = -1;
    Bounds bounds;
    // Contiguous ranges bound parts of a shared vertex stream. They are
    // built from the same positions that the cached program consumes.
    // Avoid combining distant extremities in the same section. The
    // per-strip section mask still fits a single ARM64 register.
    static constexpr unsigned regions = 64;
    std::array<Bounds, regions> sections;
    static constexpr unsigned group = 8;
    std::array<Bounds, regions / group> parents;
    unsigned regionWidth() const { return (mesh.count + regions - 1) / regions; }
    Bounds range(unsigned start, unsigned end) const {
      if (start > end || end >= mesh.count || (!start && end + 1 == mesh.count)) return bounds;
      const unsigned width = regionWidth();
      if (start / width == end / width) return sections[start / width];
      if (start < width && end / width == (mesh.count - 1) / width) return bounds;
      Bounds box;
      const unsigned stop = end / width + 1;
      for (unsigned i = start / width; i < stop;) {
        const bool whole = i % group == 0 && i + group <= stop;
        const auto& span = whole ? parents[i/group] : sections[i];
        box.extend(span.lo);
        box.extend(span.hi);
        i += whole ? group : 1;
      }
      return box;
    }
    uint8_t raw[maxBytes];
    // The pose directory has fixed addresses for the life of this cache.
    // A revision changes on replacement, extension, truncation or any byte
    // change. A hit can skip a second palette comparison at every subdraw.
    const Pose* verified = nullptr;
    uint64_t revision = 0;
    bool matches(const Pose& pose) {
      if (verified == &pose && revision && revision == pose.revision) return true;
      if (std::memcmp(raw, pose.raw, joints * 48)) return false;
      verified = &pose;
      revision = pose.revision;
      return true;
    }
    bool ready() const { return joints && completed == mesh.count; }
  };
  // Look up the small directory without touching the matrix payloads.
  // Different rotating guest buffers may belong to the same set.
  static constexpr unsigned ways = 8, sets = 16;
  std::array<Pose, sets * ways> poses{};
  std::array<std::array<uint32_t, ways>, sets> addresses{};
  std::array<Entry, blocks> pool{};
  std::array<uint8_t, pages> pageUsed{};
  std::array<int, 256> heads;
  RestMesh() { heads.fill(-1); }
  static unsigned bin(const Mesh& mesh) { return ((mesh.offset >> 6) * 0x9e3779b1u) >> 24; }
  unsigned usedPages = 0;
  void drop(Entry& e) {
    int* link = &heads[bin(e.mesh)];
    while (&pool[*link] != &e) link = &pool[*link].next;
    *link = e.next;
    std::fill_n(pageUsed.data() + e.offset / pageBytes, e.mesh.pageCount(), 0);
    usedPages -= e.mesh.pageCount();
    e.joints = 0;
  }
  // First fit, with lazy eviction. No relocation of a page referenced by
  // any in-flight frame, even when the referenced object has disappeared.
  Entry* reserve(uint64_t frame, const Mesh& mesh) {
    const unsigned need = mesh.pageCount();
    for (unsigned pass = 0; pass < 2; ++pass) {
      Entry* available = nullptr;
      for (auto& e : pool) {
        if (!e.joints) { available = &e; break; }
      }
      if (available && usedPages + need <= pages) {
        unsigned span = 0;
        for (unsigned i = 0; i < pages; ++i) {
          span = pageUsed[i] ? 0 : span + 1;
          if (span != need) continue;
          auto first = i + 1 - need;
          std::fill_n(pageUsed.data() + first, need, 1);
          usedPages += need;
          available->offset = first * pageBytes;
          available->mesh = mesh;
          available->next = heads[bin(mesh)];
          heads[bin(mesh)] = int(available - pool.data());
          return available;
        }
      }
      if (pass) break;
      for (auto& e : pool)
        if (e.joints && !e.pins && (frame - e.used > 6 ||
            (mesh.priority() < 2 && e.mesh.priority() == 2 && e.used < frame))) drop(e);
    }
    return nullptr;
  }
  alignas(16) uint8_t batch[perFrame * 36];
  uint64_t budgetFrame = UINT64_MAX;
  unsigned left = 0;

  static unsigned bucket(uint32_t addr) {
    return (((addr >> 6) * 0x9e3779b1u) >> 28) ^ ((addr & 1) << 3);
  }
  // All guest palette streams start on a four-byte boundary. Tag only
  // the history key, never the address passed to a guest read.
  static constexpr uint32_t poseKey(uint32_t address, uint32_t stride) {
    return address | uint32_t(stride == 28);
  }
  Pose* lookup(uint32_t address) {
    auto set = bucket(address);
    for (unsigned i = 0; i < ways; ++i)
      if (addresses[set][i] == address && poses[set * ways + i].joints)
        return &poses[set * ways + i];
    return nullptr;
  }
  Pose& history(uint32_t address) {
    if (auto* p = lookup(address)) return *p;
    auto set = bucket(address);
    auto* first = poses.data() + set * ways;
    unsigned victim = 0;
    for (unsigned i = 0; i < ways; ++i) {
      if (!first[i].joints) { victim = i; break; }
      if (first[i].last < first[victim].last) victim = i;
    }
    addresses[set][victim] = address;
    first[victim].joints = 0;
    return first[victim];
  }
  // Both passes see the same final bytes. Keep their stability windows
  // independent even when only the end of a longer palette is animated.
  struct Palette {
    uint32_t address, head = UINT32_MAX;
    unsigned joints[2]{};
    bool warm[2]{};
    unsigned cold = 0;
    unsigned longest() const { return joints[1] > joints[0]; }
    unsigned pass(const Mesh& mesh) const {
      if (mesh.count) return mesh.stride == 28;
      return cold == 3 ? longest() : unsigned(cold == 2);
    }
    uint32_t key(unsigned pass) const { return address | pass; }
    void add(RestMesh* cache, uint64_t frame, Mesh& mesh, unsigned n) {
      const unsigned p = mesh.stride == 28;
      if (!joints[p] && cache) {
        const auto* pose = cache->lookup(key(p));
        warm[p] = pose && pose->warm(frame);
      }
      joints[p] = std::max(joints[p], n);
      if (warm[p] && n <= maxJoints && mesh.fits()) {
        mesh.required = n;
      } else {
        // No per-mesh selector can be published. All such draws can
        // bind one dynamic upload, including the shorter prefix.
        mesh = {};
        cold |= 1u << p;
      }
    }
    struct Sample {
      Pose* pose = nullptr;
      bool same = false;
      bool stable = false;
    };
    void observe(RestMesh* cache, uint64_t frame, const uint8_t* src, Sample (&out)[2]) const {
      const auto first = longest();
      for (unsigned i = 0; i < 2; ++i) {
        const auto p = first ^ i;
        auto& sample = out[p];
        sample = {};
        if (!cache || !joints[p] || joints[p] > maxJoints) continue;
        // The two history keys always map to distinct sets.
        auto& pose = cache->history(key(p));
        sample.same = pose.update(frame, key(p), src, joints[p], nullptr, i ? out[first].pose : nullptr);
        sample.stable = sample.same && pose.warm(frame);
        sample.pose = &pose;
      }
    }
  };
  void retire(unsigned slot) {
    for (auto& e : pool) e.pins &= ~(1u << slot);
  }
  Entry* find(const Mesh& mesh, const Pose& pose) {
    const auto n = mesh.required ? mesh.required : pose.joints;
    if (!n || n > pose.joints) return nullptr;
    for (int i = heads[bin(mesh)]; i != -1; i = pool[i].next) {
      auto& e = pool[i];
      if (e.joints == n && e.mesh == mesh && e.matches(pose)) return &e;
    }
    return nullptr;
  }

  // The input is SkinStream::pack, including the untouched joint bytes.
  // TU3 uses a binary16 interpolation weight in the low half of the
  // penultimate word. Only finite values are eligible for precomputation.
  static bool bake(const uint8_t* v, unsigned stride, const uint8_t* matrices,
                   unsigned joints, uint8_t* dst, Bounds& bounds) {
    const auto word = [](const uint8_t* at) {
      uint32_t value;
      std::memcpy(&value, at, 4);
      return value;
    };
    uint32_t h = word(v + stride - 8) & 0xffffu;
    const unsigned exp = (h >> 10) & 31u;
    if (exp == 31 || v[15] >= joints || v[14] >= joints) return false;
    float weight = exp ? std::bit_cast<float>(((exp + 112) << 23) | ((h & 1023) << 13))
                       : float(h & 1023) * 0x1p-24f;
    if (h & 32768) weight = -weight;
    if (!(std::abs(weight) <= 1.f)) return false;
    float p[3][3]{};
    std::memcpy(p, v, 12);
    for (float x : p[0]) if (!(std::abs(x) <= 65536)) return false;
    const unsigned count = stride == 28 ? 1 : stride < 44 ? 2 : 3;
    for (unsigned k = 1; k < count; ++k) {
      const uint32_t n = word(v + (k == 1 ? 16 : stride - 12));
      p[k][0] = std::max(-1.f, float(int32_t(n << 21) >> 21) / 1023.f);
      p[k][1] = std::max(-1.f, float(int32_t(n << 10) >> 21) / 1023.f);
      p[k][2] = std::max(-1.f, float(int32_t(n) >> 22) / 511.f);
    }
    // Match the precise Xenos dotz W,Z,X,Y order and mulz zero handling.
    // Both native targets compile this translation unit with contraction off.
    auto mul = [](float a, float b) {
      constexpr float tiny = 0x1p-126f;
      return std::abs(a) < tiny || std::abs(b) < tiny ? 0.f : a * b;
    };
    float out[3][3];
    for (unsigned i = 0; i < 3; ++i) {
      float a[4], b[4];
      std::memcpy(a, matrices + v[15] * 48 + i * 16, 16);
      if (weight) std::memcpy(b, matrices + v[14] * 48 + i * 16, 16);
      for (unsigned k = 0; k < count; ++k) {
        auto dot = [&](const float* row) {
          float t = k ? 0.f : mul(1.f, row[3]);
          return t + mul(p[k][2], row[2]) + mul(p[k][0], row[0]) + mul(p[k][1], row[1]);
        };
        const float x = dot(a);
        const float y = weight ? mul(dot(b) - x, weight) : 0.f;
        out[k][i] = x + y;
        if (!std::isfinite(out[k][i])) return false;
      }
    }
    bounds.extend(out[0]);
    std::memcpy(dst, out, count * 12);
    return true;
  }

  // Pages are never changed after publication until all readers retire.
  // A partial build is private. A burst of new poses cannot trigger an
  // unbounded CPU spike during one Swap.
  template<class Read>
  Entry* prepareFrom(uint64_t frame, unsigned slot, const Mesh& mesh, Pose& pose,
                     Read read, uint8_t* output, unsigned allowance = perFrame) {
    if (!allowance) return nullptr;
    if (!mesh.fits() || !pose.warm(frame) || !pose.joints || mesh.required > pose.joints || slot >= 3) return nullptr;
    if (budgetFrame != frame) { left = perFrame; budgetFrame = frame; }
    Entry* item = find(mesh, pose);
    if (!item) {
      if (!left) return nullptr;
      item = reserve(frame, mesh);
      if (!item) return nullptr;
      item->sections.fill({});
      item->linked = pose.linked;
      item->completed = 0;
      item->bounds = {};
      item->joints = mesh.required ? mesh.required : pose.joints;
      std::memcpy(item->raw, pose.raw, item->joints * 48);
      item->verified = &pose;
      item->revision = pose.revision;
    }
    item->used = frame;
    if (left && item->completed < mesh.count) {
      const auto first = item->completed;
      const auto n = std::min({left, mesh.count - first, allowance});
      auto* input = read(first * mesh.stride, n * mesh.stride);
      const auto width = item->regionWidth();
      for (unsigned i = 0; i < n; ++i) {
        --left;
        if (!bake(input + i * mesh.stride, mesh.stride, pose.packed, item->joints,
                  batch + i * mesh.width(), item->sections[(first + i) / width])) {
          item->completed = UINT32_MAX;
          return nullptr;
        }
      }
      // One sequential write to the upload allocation. Invalid or
      // incomplete entries are never published to the current draw.
      auto* base = output + item->offset;
      std::memcpy(base + first * mesh.width(), batch, n * mesh.width());
      item->completed += n;
      if (item->ready()) {
        item->parents.fill({});
        for (unsigned start = 0; start < mesh.count; start += width) {
          const auto& box = item->sections[start / width];
          auto& parent = item->parents[start / width / Entry::group];
          parent.extend(box.lo);
          parent.extend(box.hi);
          item->bounds.extend(box.lo);
          item->bounds.extend(box.hi);
        }
      }
    }
    if (!item->ready()) return nullptr;
    item->pins |= 1u << slot;
    return item;
  }

  Entry* prepare(uint64_t frame, unsigned slot, const Mesh& mesh, Pose& pose,
                 const uint8_t* input, uint8_t* output) {
    return prepareFrom(frame, slot, mesh, pose, [&](unsigned offset, unsigned) {
      return input + mesh.offset + offset;
    }, output);
  }
};

// Unskinned TU3 triangle strips with position.xyz in the first 12 bytes
// and the original WorldViewProj at c21. Static shadow casters must use
// their own c21, including the current light projection. A large buffer
// can be bounded by the range proven by the uploaded index snapshot.
struct StaticBounds {
  // The 28-byte packed layout stores three pairs of big-endian halfs.
  // Its non-scrolling program exports UV0 through max(v,v), UV2 directly.
  // Reject either nonfinite component or negative zero before equating them.
  static bool sharedUV(const uint8_t* p) {
    if (std::memcmp(p + 16, p + 24, 4)) return false;
    for (unsigned i : {16u, 18u})
      if ((p[i] & 0x7cu) == 0x7cu || (p[i] == 0x80 && !p[i+1])) return false;
    return true;
  }
  // The only SNORM codes below -1 after division by 1023/511
  // are the sign bits with no magnitude bits. Also exclude the
  // zero vector before the unconditional inverse square root.
  static bool regularNormal(const uint8_t* p) {
    uint32_t word;
    std::memcpy(&word, p + 12, 4);
    const auto n = __builtin_bswap32(word);
    return n && (n & 0x7ffu) != 0x400u && (n & 0x3ff800u) != 0x200000u && (n >> 22) != 0x200u;
  }
  // Gather the three big-endian position words once. Publish the
  // bounds and both proofs only after every contributing vertex has
  // passed validation. A twelve-byte stream has no fourth word.
  struct Scan {
#if defined(__aarch64__) && defined(__ARM_NEON)
    float32x4_t lo = vdupq_n_f32(INFINITY), hi = vdupq_n_f32(-INFINITY);
    uint32x4_t peak{}, tiny{}, badNormal{};

    void add(const uint8_t* p, unsigned stride) {
      uint8x16_t bytes;
      if (stride >= 16) {
        bytes = vld1q_u8(p);
      } else {
        bytes = vdupq_n_u8(0);
        std::memcpy(&bytes, p, 12);
      }
      const auto words = vreinterpretq_u32_u8(vrev32q_u8(bytes));
      const auto point = vsetq_lane_u32(0, words, 3);
      const auto value = vreinterpretq_f32_u32(point);
      // Match std::min/max on equal values, including opposite zeros.
      lo = vbslq_f32(vcltq_f32(value, lo), value, lo);
      hi = vbslq_f32(vcgtq_f32(value, hi), value, hi);
      const auto mag = vshlq_n_u32(point, 1);
      peak = vmaxq_u32(peak, mag);
      tiny = vorrq_u32(tiny, vcltq_u32(vsubq_u32(mag, vdupq_n_u32(1)),
                         vdupq_n_u32(2 * BoundedView::minMagnitude - 1)));
      if (stride == 28) {
        // Detect the three saturated lanes and the all-zero word.
        const auto masks = uint32x4_t{0x7ffu, 0x3ff800u, 0xffc00000u, ~0u};
        const auto codes = uint32x4_t{0x400u, 0x200000u, 0x80000000u, 0};
        const auto n = vandq_u32(vdupq_laneq_u32(words, 3), masks);
        badNormal = vorrq_u32(badNormal, vceqq_u32(n, codes));
      }
    }

    bool finish(RestMesh::Bounds& box, bool& regular, bool& normals) const {
      if (vmaxvq_u32(peak) > 2 * BoundedView::maxMagnitude) return false;
      std::memcpy(box.lo, &lo, sizeof(box.lo));
      std::memcpy(box.hi, &hi, sizeof(box.hi));
      regular &= !vmaxvq_u32(tiny);
      normals &= !vmaxvq_u32(badNormal);
      return true;
    }
#else
    RestMesh::Bounds bounds;
    bool valid = true, positions = true, packed = true;

    void add(const uint8_t* p, unsigned stride) {
      float xyz[3];
      for (unsigned i = 0; i < 3; ++i) {
        uint32_t word;
        std::memcpy(&word, p + i*4, 4);
        xyz[i] = std::bit_cast<float>(__builtin_bswap32(word));
        valid &= std::abs(xyz[i]) <= 65536;
      }
      bounds.extend(xyz);
      positions &= BoundedView::regularPosition(xyz);
      if (stride == 28) packed &= regularNormal(p);
    }

    bool finish(RestMesh::Bounds& box, bool& regular, bool& normals) const {
      if (!valid) return false;
      box = bounds;
      regular &= positions;
      normals &= packed;
      return true;
    }
#endif
  };
  static constexpr bool depth(uint64_t vs, uint64_t ps, unsigned stride) {
    return ps == 1 && ((vs == 0xff6d3e3af64eac74ull && stride == 20) ||
                       (vs == 0xc3a4716784f3be88ull && stride == 32));
  }
  struct Region { uint32_t address, size; };
  static constexpr Region region(uint32_t address, unsigned size, unsigned stride,
                                 unsigned base, unsigned maximum, unsigned minimum = 0) {
    if (minimum > maximum || !GeometryVertex::fits(stride,size,base,maximum) ||
        uint64_t(address) + size > (512u << 20)) return {};
    if (size / stride <= 4096) return {address, size};
    // A strip often occupies a small slice far into a shared stream.
    // The verified index snapshot bounds both ends, excluding restart.
    if (maximum - minimum >= 4096) return {};
    return {address + stride * (base + minimum), (maximum - minimum + 1) * stride};
  }
  static constexpr bool rigid(uint64_t vs, uint64_t ps, uint32_t flags) {
    return vs == 0xd7a4920fb48702d3ull && ps == 0x5e3a666b748e4ab2ull && (flags & 0x1eeu) == 0x1eau;
  }
  static constexpr bool supported(uint64_t vs) {
    switch (vs) {
      case 0x4da484d4b2ba79f4ull:
      case 0x1cac2faf8846cce2ull: case 0x9373e6b1b65c15fbull:
      case 0x776907c0bbff3a2cull: case 0x50fbc464c050f4dcull:
      case 0x18161e8508c7fb4dull: case 0xcf9def7451f09e23ull:
      case 0x736d6a13f0311afdull: case 0xd7a4920fb48702d3ull:
      case 0x63dba211f09cfa2eull: case 0xe3244ed80d7d3656ull:
      case 0x628d7474badf8c87ull: return true;
      default: return false;
    }
  }
  struct Entry {
    uint32_t address = 0, size = 0, stride = 0;
    uint64_t stamp = 0;
    RestMesh::Bounds bounds;
    bool safe = false, sameUV = false, regularPositions = false, regularNormals = false;
    uint64_t version = 0;
  };
  // A single vertex stream can describe several detached pieces. Only
  // compare poses of that same version, independent of camera movement.
  struct Placement {
    uint64_t frame = UINT64_MAX, version = 0;
    uint32_t world[16]{}, projection[16]{};
    float ndc[4]{};
    bool outside = false;
  };
  std::array<std::array<Placement, 4>, 256> placements{};
  uint64_t nextVersion = 0;
  static unsigned index(uint32_t addr) { return ((addr >> 2) * 0x9e3779b1u) >> 22; }
  bool rigidOutside(const Entry& stream, const uint32_t* regs, const float* ndc, uint64_t frame, bool& still) {
    const uint32_t key = stream.address ^ std::rotl(regs[12], 5) ^ regs[14] ^ std::rotl(regs[13], 19);
    auto& set = placements[(key * 0x9e3779b1u) >> 24];
    auto* e = &set[0];
    still = false;
    for (auto& pos : set) {
      if (pos.version == stream.version && !std::memcmp(pos.world, regs, 64)) {
        still = pos.frame < frame && frame - pos.frame <= 6;
        e = &pos;
        if (frame - pos.frame <= 6 && !std::memcmp(pos.projection, regs + 84, 64) &&
            !std::memcmp(pos.ndc, ndc, 16)) {
          pos.frame = frame;
          return pos.outside;
        }
        break;
      }
      if (!pos.version || pos.frame < e->frame) e = &pos;
    }
    e->frame = frame;
    e->version = stream.version;
    if (!still) std::memcpy(e->world, regs, 64);
    std::memcpy(e->projection, regs + 84, 64);
    std::memcpy(e->ndc, ndc, 16);
    return e->outside = stream.bounds.outside(e->projection, ndc);
  }
  // A sequence of draws often shares both the clip matrix and the
  // viewport correction. Reuse coefficients only. Each bound is
  // evaluated independently in the same order as Bounds::outside.
  static uint64_t fpMode() {
#if defined(__aarch64__) && defined(__ARM_NEON)
    uint64_t mode;
    asm volatile("mrs %0, fpcr" : "=r"(mode));
    return mode;
#else
    return 0;
#endif
  }
  struct Projection {
#if defined(__aarch64__) && defined(__ARM_NEON)
    struct Row { float64x2_t negative, positive, magnitude; };
    alignas(64) uint8_t snapshot[80]{};
    uint64_t mode = UINT64_MAX;
    Row rows[4]{};
    int reuse = 0;
    unsigned cooldown = 0;

    bool matches(const uint32_t* projection, const float* ndc, uint64_t fp) const {
      auto* p = reinterpret_cast<const uint8_t*>(projection);
      auto diff = [&](unsigned i) { return veorq_u8(vld1q_u8(snapshot + i), vld1q_u8(p + i)); };
      const auto view = veorq_u8(vld1q_u8(snapshot + 64), vld1q_u8(reinterpret_cast<const uint8_t*>(ndc)));
      const auto matrix = vorrq_u8(vorrq_u8(diff(0), diff(16)), vorrq_u8(diff(32), diff(48)));
      return mode == fp && !vmaxvq_u32(vreinterpretq_u32_u8(vorrq_u8(matrix, view)));
    }
    bool prepare(const uint32_t* projection, const float* ndc, uint64_t fp) {
      float m[4][4];
      std::memcpy(m, projection, sizeof(m));
      const auto n = vabsq_f32(vld1q_f32(ndc));
      auto valid = vandq_u32(vcleq_f32(n, float32x4_t{1, 1, .125f, .125f}),
                            vcgeq_f32(n, float32x4_t{1, 1, 0, 0}));
      float32x4_t peak{};
      for (auto& row : m) peak = vmaxq_f32(peak, vabsq_f32(vld1q_f32(row)));
      valid = vandq_u32(valid, vcleq_f32(vsetq_lane_f32(0, peak, 2), vdupq_n_f32(65536)));
      if (!vminvq_u32(valid)) return false;
      const auto scale = vcvt_f64_f32(vld1_f32(ndc)), shift = vcvt_f64_f32(vld1_f32(ndc + 2));
      std::memcpy(snapshot, projection, 64);
      std::memcpy(snapshot + 64, ndc, 16);
      for (unsigned i = 0; i < 4; ++i) {
        const auto a = vcvt_f64_f32(vld1_f32(m[i])), w = vdupq_n_f64(m[i][3]);
        const auto row = vaddq_f64(vmulq_f64(a, scale), vmulq_f64(w, shift));
        rows[i] = {vsubq_f64(vnegq_f64(row), w), vsubq_f64(row, w),
                   vaddq_f64(vabsq_f64(a), vmulq_n_f64(vabsq_f64(w), 2))};
      }
      mode = fp;
      return true;
    }
    bool test(const RestMesh::Bounds& box) const {
      const float32x4_t lo{box.lo[0], box.lo[1], box.lo[2], 1};
      const float32x4_t hi{box.hi[0], box.hi[1], box.hi[2], 1};
      const auto lower = vcgeq_f32(lo, vdupq_n_f32(-65536));
      const auto upper = vcleq_f32(hi, vdupq_n_f32(65536));
      if (!vminvq_u32(vandq_u32(vcleq_f32(lo, hi), vandq_u32(lower, upper)))) return false;
      float64x2_t negative{}, positive{}, magnitude{};
      for (unsigned i = 0; i < 4; ++i) {
        const auto l = vdupq_n_f64(lo[i]), h = vdupq_n_f64(hi[i]);
        const auto a = rows[i].negative, b = rows[i].positive;
        negative = vaddq_f64(negative, vmulq_f64(a, vbslq_f64(vcgtzq_f64(a), l, h)));
        positive = vaddq_f64(positive, vmulq_f64(b, vbslq_f64(vcgtzq_f64(b), l, h)));
        const auto far = vmaxq_f64(vabsq_f64(l), vabsq_f64(h));
        magnitude = vaddq_f64(magnitude, vmulq_f64(rows[i].magnitude, far));
      }
      const auto limit = vaddq_f64(vdupq_n_f64(.01), vmulq_n_f64(magnitude, 0x1p-16));
      const auto mask = vcgtq_f64(vmaxq_f64(negative, positive), limit);
      return mask[0] || mask[1];
    }
#endif
    bool outside(const RestMesh::Bounds& box, const uint32_t* projection, const float* ndc) {
#if defined(__aarch64__) && defined(__ARM_NEON)
      if (cooldown) {
        --cooldown;
      } else {
        const auto fp = fpMode();
        if (matches(projection, ndc, fp)) {
          reuse = std::min(20, reuse + 2);
          return test(box);
        }
        // Do not keep rebuilding planes for independently transformed objects.
        if (--reuse < -3) {
          cooldown = 128;
          reuse = 0;
        } else if (prepare(projection, ndc, fp)) {
          return test(box);
        }
      }
#endif
      return box.outside(projection, ndc);
    }
  } projection;

  std::array<Entry, 1024> entries{};
  // Colliding streams can displace one another on every pass. Keep
  // the original admission order and spend only scans saved by reuse
  // on additional bounds. Neither budget carries across frames.
  static constexpr unsigned ways = 4;
  std::array<std::array<Entry, ways>, 512> displaced{};
  uint64_t last = UINT64_MAX;
  unsigned remaining = 0, saved = 0;
  struct Pending {
    Entry key;
    uint64_t mode = 0, frame = 0;
    Scan scan;
    unsigned count = 0;
  } pending{};

  auto& group(uint32_t address, unsigned size) {
    return displaced[(((address >> 2) ^ (size * 2246822519u)) * 2654435761u) >> 23];
  }
  Entry& oldest(uint32_t address, unsigned size) {
    auto& set = group(address, size);
    auto* out = &set[0];
    for (unsigned i = 1; i < ways; ++i)
      if (!set[i].size || set[i].stamp < out->stamp) out = &set[i];
    return *out;
  }
  void clear() {
    projection = {};
    entries.fill({});
    displaced.fill({});
    placements.fill({});
    pending = {};
    last = UINT64_MAX;
    saved = remaining = 0;
  }

  template<class Valid, class Read>
  const Entry* lookup(uint64_t frame, uint32_t address, uint32_t size, unsigned stride,
                      uint64_t stamp, Valid valid, Read read) {
    if (stride < 12 || size < stride || size / stride > 4096) return nullptr;
    auto matches = [&](const Entry& e) {
      return e.address == address && e.size == size && e.stride == stride;
    };
    auto& main = entries[index(address)];
    if (matches(main) && valid(address, size, main.stamp)) {
      main.stamp = stamp;
      return main.safe ? &main : nullptr;
    }
    if (last != frame) { last = frame; remaining = 4096; saved = 0; }
    const unsigned count = size / stride;
    Entry* other = nullptr;
    for (auto& item : group(address, size))
      if (matches(item)) { other = &item; break; }
    if (other && !valid(address, size, other->stamp)) {
      other->size = 0;
      other = nullptr;
    }
    const bool admit = count <= remaining;
    if (admit) {
      remaining -= count;
      saved += count;
      // Copy the hit before moving the victim, even when both share a set.
      Entry replacement{};
      if (other) { replacement = *other; other->size = 0; }
      if (main.size && !matches(main)) oldest(main.address, main.size) = main;
      if (other) { main = replacement; other = &main; }
    }
    if (other) {
      other->stamp = stamp;
      return other->safe ? other : nullptr;
    }
    if (!saved) return nullptr;

    // An almost full-size region may never fit into the leftover budget.
    // Keep at most one partial scan. Revalidate the entire source before
    // resuming it and never expose partial bounds or material proofs.
    const bool resume = pending.count && matches(pending.key) && pending.mode == fpMode() &&
                        valid(address, size, pending.key.stamp);
    const unsigned begin = resume ? pending.count : 0;
    const unsigned end = std::min(count, begin + saved);
    if (end < count && !resume && (saved < 2048 ||
        (pending.count && !matches(pending.key) && frame - pending.frame <= 6))) return nullptr;
    Entry result{address, size, stride, stamp, {}, false, stride == 28, true, stride == 28};
    Scan scan;
    if (resume) {
      scan = pending.scan;
      result.sameUV = pending.key.sameUV;
    }
    saved -= end - begin;
    const auto* src = read(address, size) + begin * stride;
    for (unsigned i = begin; i < end; ++i, src += stride) {
      scan.add(src, stride);
      if (result.sameUV) result.sameUV = sharedUV(src);
    }
    if (end < count) {
      pending = {result, fpMode(), frame, scan, end};
      return nullptr;
    }
    if (matches(pending.key)) pending.count = 0;
    result.safe = scan.finish(result.bounds, result.regularPositions, result.regularNormals);
    if (result.safe) result.version = ++nextVersion;
    auto& slot = admit ? main : oldest(address, size);
    slot = result;
    return slot.safe ? &slot : nullptr;
  }
};

// Immutable subranges of the detail stream. UV2 has already been proven
// equal to UV0 for every referenced vertex. Keep UV1, all four packed
// normal/position words and the original index ordering, including restart.
struct StaticUV {
  static constexpr uint32_t tag = 1u << 30, miss = ~0u;
  static constexpr uint32_t srcStride = 28, stride = 24, capacity = 6u << 20;
  static constexpr unsigned budget = 2688;  // 63 KiB, including incomplete streams
  static constexpr unsigned page = 16384, pages = capacity / page;
  static constexpr unsigned sets = 512, ways = 2;
  static constexpr unsigned maxVertices = 16384;

  struct Key {
    uint32_t address, count;
    static constexpr Key range(uint32_t address, uint32_t bytes, uint32_t base, uint32_t lo, uint32_t hi) {
      if (lo > hi || hi - lo >= maxVertices || (address & 3) ||
          uint64_t(address) + bytes > (512u << 20) || !GeometryVertex::fits(srcStride, bytes, base, hi))
        return {};
      return {address + (base + lo) * srcStride, hi - lo + 1};
    }
    constexpr uint32_t bytes() const { return count * srcStride; }
    constexpr unsigned start() const {
      return ((((address >> 2) ^ (count * 2246822519u)) * 2654435761u) >> 23) * ways;
    }
    bool operator==(const Key&) const = default;
  };

  static void convert(uint8_t* dst, const uint8_t* src, unsigned count) {
    for (unsigned i = 0; i < count; ++i, dst += stride, src += srcStride) {
#if defined(__aarch64__) && defined(__ARM_NEON)
      vst1q_u8(dst, vrev32q_u8(vld1q_u8(src)));
      vst1_u8(dst + 16, vrev16_u8(vld1_u8(src + 16)));
#else
      for (unsigned j = 0; j < 16; ++j) dst[j] = src[j ^ 3u];
      for (unsigned j = 16; j < stride; ++j) dst[j] = src[j ^ 1u];
#endif
    }
  }

  struct Entry {
    uint64_t last, stamp;
    Key key;
    uint16_t first, length, converted, pins;
  };
  std::array<Entry, sets * ways> entries{};
  std::array<uint16_t, pages> owner{};  // entry index plus one
  std::array<uint16_t, pages> pinned[3]{};
  unsigned used[3]{};
  unsigned cursor = 0, left = 0, allocations = 0;
  uint64_t frame = ~uint64_t{};

  void retire(unsigned slot) {
    if (slot >= 3) return;
    for (unsigned i = 0; i < used[slot]; ++i) entries[pinned[slot][i]].pins &= ~(1u << slot);
    used[slot] = 0;
  }

  // Never reclaim an allocation still referenced on the GPU. A short
  // grace period also protects pending conversions and hot meshes.
  void release(Entry& e) {
    std::fill_n(owner.data() + e.first, e.length, uint16_t{});
    e = {};
  }
  bool reserve(Entry& e) {
    const unsigned n = (e.key.count * stride + page - 1) / page;
    unsigned checked = 0;
    while (checked < pages) {
      if (cursor + n > pages) cursor = 0;
      unsigned i = cursor;
      for (; i < cursor + n; ++i) {
        if (!owner[i]) continue;
        auto& old = entries[owner[i] - 1];
        if (old.pins || frame - old.last <= 3) break;
      }
      if (i == cursor + n) {
        e.first = cursor;
        e.length = n;
        for (unsigned j = cursor; j < i; ++j)
          if (owner[j]) release(entries[owner[j] - 1]);
        std::fill_n(owner.data() + cursor, n, uint16_t(&e - entries.data() + 1));
        cursor = i;
        return true;
      }
      const auto& busy = entries[owner[i] - 1];
      const unsigned next = busy.first + busy.length;
      checked += next - cursor;
      cursor = next;
    }
    return false;
  }

  template<class Valid, class Read, class Map>
  uint32_t lookup(uint64_t now, unsigned slot, Key key, uint64_t stamp,
                  Valid valid, Read read, Map map, unsigned& written) {
    written = 0;
    if (!key.count || key.count > maxVertices || slot >= 3 ||
        uint64_t(key.address) + key.bytes() > (512u << 20)) return miss;
    if (frame != now) {
      frame = now;
      left = budget;
      allocations = 4;
    }
    Entry* match = nullptr;
    Entry* empty = nullptr;
    auto* group = entries.data() + key.start();
    for (unsigned j = 0; j < ways; ++j) {
      auto& e = group[j];
      if (e.key == key && valid(key.address, key.bytes(), e.stamp)) {
        match = &e;
        break;
      }
      if (!e.pins && (!e.key.count || frame - e.last > 3) &&
          (!empty || !e.key.count || e.last < empty->last)) empty = &e;
    }
    if (!match) {
      if (empty) {
        release(*empty);
        *empty = {frame, stamp, key, 0, 0, 0, 0};
      }
      return miss;
    }
    auto& e = *match;
    e.stamp = stamp;
    const auto age = frame - e.last;
    e.last = frame;
    if (e.converted < key.count) {
      if (!age || !left || (!e.length && (!allocations || age > 2))) return miss;
      auto* dst = map();
      if (!dst) return miss;
      if (!e.length) {
        --allocations;
        if (!reserve(e)) {
          allocations = 0;
          return miss;
        }
      }
      const unsigned n = std::min(left, key.count - e.converted);
      const auto* src = read(key.address + e.converted * srcStride, n * srcStride);
      convert(dst + e.first * page + e.converted * stride, src, n);
      written = n * stride;
      e.converted += n;
      left -= n;
      if (e.converted != key.count) return miss;
    }
    if (!(e.pins & (1u << slot))) {
      // Every pinned entry owns at least one distinct page.
      pinned[slot][used[slot]++] = uint16_t(&e - entries.data());
      e.pins |= 1u << slot;
    }
    return e.first * page;
  }
};
}  // namespace ng2::nx
