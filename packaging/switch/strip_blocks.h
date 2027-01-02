#pragma once

#include "index_cache.h"
#include "rest_mesh.h"
#include <cstddef>

namespace ng2::nx {

// Rows live in fixed arrays. Use a recent index only after comparing the
// full key. Collisions and recycled pages follow the usual oldest-row
// search and the caller still checks the vertex generation.
struct StripLookup {
  std::array<uint8_t, 4096> recent{};

  template<class Row, std::size_t N, class Key>
  Row* find(std::array<Row, N>& rows, const Key& key, uint32_t base, bool cachedOnly = false) {
    static_assert(N > 0 && N <= 256);
    const uint32_t hash = (uint32_t(key.generation) + (key.offset >> 8) + (base >> 2)) * 0x9e3779b9u;
    auto& slot = recent[hash >> 20];
    if (slot < N && rows[slot].key == key) return &rows[slot];
    if (cachedOnly) return nullptr;
    auto* row = rows.data();
    for (auto& r : rows) {
      // Slots fill in order. Only a full reset clears a key.
      if (!r.key.count) { row = &r; break; }
      if (r.key == key) { row = &r; break; }
      if (r.touched < row->touched) row = &r;
    }
    slot = uint8_t(row - rows.data());
    return row;
  }
};

// Only for fixed c21 position programs. A block owns triangles by the
// location of their last index. The first two indices are shared with the
// preceding block. No previous-frame visibility predictions or depth data.
struct StripBlocks {
  static constexpr unsigned width = 128, limit = IndexCache::maxBytes / 2;
  static constexpr unsigned capacity = limit / width, restart = 0xffff;
  static constexpr unsigned buildBudget = 32, testBudget = 2048;
  static constexpr unsigned lightBoxBudget = 16, lightScanBudget = 4;
  static constexpr unsigned group = 8;
  // Reuse partial strips across camera turns while the three frame
  // slots pin live masks. If the 3 MiB pool cannot satisfy a request,
  // the draw still has the existing transient upload path.
  using Pages = IndexPages<12>;
  using Bits = std::array<uint64_t, capacity / 64>;
  using Box = RestMesh::Bounds;
  struct Key {
    uint64_t generation;
    uint32_t offset, address, size, stride, minimum, count;
    bool operator==(const Key&) const = default;
    unsigned blocks() const { return (count - 3) / width + 1; }
  };
  struct Row {
    Key key{};
    uint64_t stamp = 0, touched = 0;
    unsigned built = 0;
    bool odd = false;
    Bits parity{}, packed{};
    uint32_t offset = Pages::miss;
    uint64_t generation = 0;
    // A decision is reusable only for identical clip inputs and the
    // same pinned indices and unchanged vertex generation.
    uint32_t view[16];
    float ndc[4];
    Bits previous;
    unsigned output = 0;
    bool known = false;
  };
  // Keep lookup keys contiguous. Bounds are touched only for a build
  // or a changed projection, never during collision or eviction scans.
  std::array<Row, 224> rows;
  struct Blocks {
    Box all;
    bool sameUV = false, regularPositions = false, regularNormals = false;
    Box boxes[capacity];
    Box parents[capacity / group];
    // The point lights in these vertex programs are evaluated before
    // interpolation. A sphere can intersect a strip's box without reaching
    // any vertex. Keep the proof with the exact index and vertex generation.
    struct {
      uint32_t slots[16];
      unsigned broad = 0, pending = 0, next = 0;
    } lights;
  };
  // Only valid within the current draw. No guest pointers survive it.
  struct LightSource {
    Blocks* blocks = nullptr;
    const Key* key = nullptr;
    const uint8_t* indices = nullptr;
  };
  std::array<Blocks, std::tuple_size_v<decltype(rows)>> storage;
  StripLookup lookup;
  uint64_t frame = UINT64_MAX;
  unsigned buildLeft = 0, testLeft = 0;
  unsigned lightBoxes = 0, lightScans = 0;
  unsigned sharedTests = 0, reusedTests = 0, insideBlocks = 0;

  static unsigned index(const uint8_t* bytes, unsigned i) {
    return unsigned(bytes[i*2]) * 256 + bytes[i*2 + 1];
  }
  static bool bit(const Bits& values, unsigned i) {
    return (values[i >> 6] >> (i & 63)) & 1;
  }
  static void mark(Bits& values, unsigned i) { values[i >> 6] |= uint64_t(1) << (i & 63); }

  // Refine the four-slot case only. Never infer a smaller radius from
  // brightness, or carry a partial result over to a different light.
  template<class Read>
  unsigned refineLights(LightSource source, const uint32_t* slots, unsigned broad, Read read) {
    if (!source.blocks || !slots || !broad || broad > 15) return broad;
    auto& state = source.blocks->lights;
    if (state.broad != broad || std::memcmp(state.slots, slots, sizeof(state.slots))) {
      std::memcpy(state.slots, slots, sizeof(state.slots));
      state.broad = state.pending = broad;
      state.next = 0;
      return broad;
    }
    const auto& key = *source.key;
    // Only the existing zero-light and low-pair programs can benefit.
    // A high-slot hit ends the search. A low-slot hit keeps both low
    // predicates dynamic and continues checking the high slots.
    while (state.pending && state.next < key.blocks()) {
      if (!lightBoxes || !lightScans) return broad;
      --lightBoxes;
      auto test = source.blocks->boxes[state.next].lightMask(slots, state.pending);
      if (test) {
        --lightScans;
        const unsigned start = state.next * width;
        const unsigned end = std::min(key.count, start + width + 2);
        // Include both boundary indices and all possible restarts. Only
        // request XYZ, since a full shadow read can copy several pages.
        for (unsigned i = start; i < end && test; ++i) {
          const auto id = index(source.indices, i);
          if (id == restart) continue;
          if (id < key.minimum || id - key.minimum >= key.size / key.stride) {
            state.pending = 0;
            return broad;
          }
          const auto* xyz = read(key.address + (id - key.minimum) * key.stride, 12);
          Box point;
          for (unsigned j = 0; j < 3; ++j) {
            uint32_t word;
            std::memcpy(&word, xyz + 4*j, 4);
            point.lo[j] = point.hi[j] = std::bit_cast<float>(__builtin_bswap32(word));
          }
          const auto hit = point.lightMask(slots, test);
          if (hit) {
            state.pending &= (hit & 12u) ? 0u : 12u;
            test &= state.pending;
          }
        }
      }
      ++state.next;
    }
    // No slot is removed until every block of the original strip has
    // been tested. The camera, clip mask and packed stream are immaterial.
    return broad & ~state.pending;
  }

  // Prepare the same four homogeneous XY inequalities as Bounds::outside
  // once per draw. Round outwards using twice its relative/absolute guard.
  struct Planes {
    alignas(16) float k[4][4];
    float error[4];
    bool prepare(const uint32_t* matrix, const float* ndc) {
      float m[4][4];
      std::memcpy(m, matrix, sizeof(m));
      for (unsigned a : {0u,1u})
        if (std::abs(ndc[a]) != 1 || !(std::abs(ndc[a+2]) <= .125f)) return false;
      for (unsigned i = 0; i < 4; ++i) {
        const float w = m[i][3];
        if (!(std::abs(w) <= 65536)) return false;
        for (unsigned a : {0u,1u}) {
          if (!(std::abs(m[i][a]) <= 65536)) return false;
          const float t = m[i][a]*ndc[a] + ndc[a+2]*w;
          k[i][2*a] = t - w;
          k[i][2*a+1] = -t - w;
        }
        error[i] = (std::max(std::abs(m[i][0]), std::abs(m[i][1])) + 2*std::abs(w))*0x1p-15f;
      }
      return true;
    }
    enum Result { reject, retain, split };
    // The far corner is needed only at a parent. A fully inside parent
    // can retain all its indices, including any degenerate triangles.
    template<bool parent>
    Result classify(const Box& box) const {
      if (box.lo[0] > box.hi[0]) return reject; // No distinct triangle.
#if defined(__aarch64__) && defined(__ARM_NEON)
      auto minDist = vld1q_f32(k[3]);
      auto maxDist = minDist;
#else
      float minDist[4], maxDist[4];
      std::memcpy(minDist, k[3], 16);
      if constexpr (parent) std::memcpy(maxDist, k[3], 16);
#endif
      for (unsigned i = 0; i < 3; ++i) {
        const float lo = box.lo[i], hi = box.hi[i];
#if defined(__aarch64__) && defined(__ARM_NEON)
        const auto coeff = vld1q_f32(k[i]);
        const auto a = vmulq_n_f32(coeff, lo), b = vmulq_n_f32(coeff, hi);
        minDist = vaddq_f32(minDist, vminq_f32(a, b));
        if constexpr (parent) maxDist = vaddq_f32(maxDist, vmaxq_f32(a, b));
#else
        for (unsigned j = 0; j < 4; ++j) {
          minDist[j] += k[i][j] * (k[i][j] > 0 ? lo : hi);
          if constexpr (parent) maxDist[j] += k[i][j] * (k[i][j] > 0 ? hi : lo);
        }
#endif
      }
#if defined(__aarch64__) && defined(__ARM_NEON)
      const float nearSide = vmaxvq_f32(minDist);
      if constexpr (parent) if (vmaxvq_f32(maxDist) <= 0) return retain;
#else
      const float nearSide = *std::max_element(minDist, minDist + 4);
      if constexpr (parent) if (*std::max_element(maxDist, maxDist + 4) <= 0) return retain;
#endif
      // A separating plane must first clear the absolute guard. Defer
      // the relative error bound until a rejection is actually possible.
      if (nearSide > .02f) {
        float guard = .02f + error[3];
        for (unsigned i = 0; i < 3; ++i)
          guard += std::max(std::abs(box.lo[i]),std::abs(box.hi[i]))*error[i];
        if (nearSide > guard) return reject;
      }
      return split;
    }
#if defined(__aarch64__) && defined(__ARM_NEON)
    // Four adjacent boxes in parallel. Deinterleave low/high XYZ from
    // the same 24-byte layout used for the light proofs. Preserve both
    // the order of operations and the scalar per-box guard.
    unsigned retained(const Box* boxes) const {
      static_assert(sizeof(Box) == 6*sizeof(float) && offsetof(Box, hi) == 3*sizeof(float));
      const auto a = vld3q_f32(boxes[0].lo);
      const auto b = vld3q_f32(boxes[2].lo);
      const auto empty = vcgtq_f32(vuzp1q_f32(a.val[0], b.val[0]), vuzp2q_f32(a.val[0], b.val[0]));
      float32x4_t d0 = vdupq_n_f32(k[3][0]), d1 = vdupq_n_f32(k[3][1]);
      float32x4_t d2 = vdupq_n_f32(k[3][2]), d3 = vdupq_n_f32(k[3][3]);
      auto guard = vdupq_n_f32(.02f + error[3]);
      for (unsigned i = 0; i < 3; ++i) {
        const auto lo = vuzp1q_f32(a.val[i], b.val[i]);
        const auto hi = vuzp2q_f32(a.val[i], b.val[i]);
        const auto coeff = vld1q_f32(k[i]);
        guard = vaddq_f32(guard, vmulq_n_f32(vmaxq_f32(vabsq_f32(lo), vabsq_f32(hi)), error[i]));
        d0 = vaddq_f32(d0, vminq_f32(vmulq_laneq_f32(lo, coeff, 0), vmulq_laneq_f32(hi, coeff, 0)));
        d1 = vaddq_f32(d1, vminq_f32(vmulq_laneq_f32(lo, coeff, 1), vmulq_laneq_f32(hi, coeff, 1)));
        d2 = vaddq_f32(d2, vminq_f32(vmulq_laneq_f32(lo, coeff, 2), vmulq_laneq_f32(hi, coeff, 2)));
        d3 = vaddq_f32(d3, vminq_f32(vmulq_laneq_f32(lo, coeff, 3), vmulq_laneq_f32(hi, coeff, 3)));
      }
      const auto distance = vmaxq_f32(vmaxq_f32(d0, d1), vmaxq_f32(d2, d3));
      const auto reject = vorrq_u32(empty, vcgtq_f32(distance, guard));
      const uint32x4_t lanes = {1, 2, 4, 8};
      return vaddvq_u32(vbicq_u32(lanes, reject));
    }
#endif
    bool outside(const Box& box) const { return classify<false>(box) == reject; }
  };

  // Adjacent stage strips often share the projection. Key the prepared
  // planes by every input byte, not the camera or the frame.
  Planes planes;
  uint32_t lastView[16];
  float lastNdc[4];
  bool prepared = false;
  bool prepare(const uint32_t* matrix, const float* ndc) {
    if (prepared && !std::memcmp(lastView, matrix, sizeof(lastView)) &&
        !std::memcmp(lastNdc, ndc, sizeof(lastNdc))) return true;
    prepared = planes.prepare(matrix, ndc);
    if (!prepared) return false;
    std::memcpy(lastView, matrix, sizeof(lastView));
    std::memcpy(lastNdc, ndc, sizeof(lastNdc));
    return true;
  }

  static bool build(Row& row, Blocks& blocks, const uint8_t* indices, const uint8_t* vertices) {
    const auto& key = row.key;
    const unsigned b = row.built, start = b*width;
    if (!b) {
      blocks.sameUV = blocks.regularNormals = key.stride == 28;
      blocks.regularPositions = true;
    }
    const auto end = std::min(start + width + 2, key.count);
    auto& box = blocks.boxes[b];
    StaticBounds::Scan scan;
    const auto vertexCount = key.size / key.stride;
    if (row.odd) mark(row.parity, b);
    auto extend = [&](unsigned id) {
      if (id < key.minimum || id - key.minimum >= vertexCount) return false;
      const auto* data = vertices + (id - key.minimum) * key.stride;
      scan.add(data, key.stride);
      if (blocks.sameUV) blocks.sameUV = StaticBounds::sharedUV(data);
      return true;
    };
    unsigned a = index(indices,start), c = index(indices,start+1);
    bool consecutive = false;
    for (unsigned i = start + 2; i < end; ++i) {
      const auto d = index(indices,i);
      row.odd = a != restart && !row.odd;
      const bool valid = a != restart && c != restart && d != restart && a != c && a != d && c != d;
      if (valid && ((!consecutive && (!extend(a) || !extend(c))) || !extend(d))) return false;
      consecutive = valid;
      a = c;
      c = d;
    }
    if (!scan.finish(box, blocks.regularPositions, blocks.regularNormals)) return false;
    if (!b) blocks.all = {};
    auto& parent = blocks.parents[b / group];
    if (!(b % group)) parent = {};
    if (box.lo[0] <= box.hi[0]) {
      blocks.all.extend(box.lo);
      blocks.all.extend(box.hi);
      parent.extend(box.lo);
      parent.extend(box.hi);
    }
    ++row.built;
    return true;
  }

  struct Result {
    Row* row = nullptr;
    Bits keep{};
    unsigned count = 0;
    template<class Emit>
    unsigned runs(Emit emit) const {
      const unsigned blocks = row->key.blocks();
      unsigned output = 0;
      for (unsigned i = 0; i < blocks;) {
        // Scan run boundaries a word at a time. Bits beyond the end
        // of the strip are zero. A run can cross a word boundary.
        const auto tail = keep[i >> 6] >> (i & 63);
        if (!tail) { i = (i | 63) + 1; continue; }
        i += std::countr_zero(tail);
        const auto first = i;
        do {
          i += std::countr_one(keep[i >> 6] >> (i & 63));
        } while (i < blocks && !(i & 63) && bit(keep,i));
        const auto begin = first * width, end = std::min(i*width + 2, row->key.count);
        const bool odd = bit(row->parity, first);
        emit(begin, end - begin, odd, output != 0);
        output += (output != 0) + odd + end - begin;
      }
      return output;
    }
    // Reuse the packed stream only after re-testing every block with
    // the current camera. The exact mask and pinned input key determine
    // every emitted byte. Keep the output pages separate from guest data.
    uint32_t store(Pages& pages, unsigned slot, uint8_t* mapped, const uint8_t* src, bool& hit) const {
      hit = false;
      if (!count || !mapped) return Pages::miss;
      if (row->packed == keep && pages.pin(slot, row->offset, row->generation)) {
        hit = true;
        return row->offset;
      }
      const auto offset = pages.reserve(slot, count * 2);
      if (offset == Pages::miss) return offset;
      write(mapped + offset, src);
      row->packed = keep;
      row->offset = offset;
      row->generation = pages.generation(offset);
      return offset;
    }
    void write(uint8_t* dst, const uint8_t* src) const {
      runs([&](unsigned start, unsigned len, bool odd, bool split) {
        if (split) { dst[0] = dst[1] = 0xff; dst += 2; }
        // Restore strip winding with one degenerate triangle when the
        // original run had an odd prefix since its last restart.
        const auto* from = src + start * 2;
        if (odd) { dst[0] = from[1]; dst[1] = from[0]; dst += 2; }
        IndexCache::convertStrip(dst, from, len);
        dst += len * 2;
      });
    }
#ifdef NG2_NX_SMOKE
    bool verify(const uint8_t* src, const uint8_t* dst, const uint8_t* points,
                const uint8_t* projection, const float* ndc) const {
      // Independent walk of both streams. Match every retained oriented
      // primitive and test each rejected triangle using actual VS constants.
      const auto& key = row->key;
      unsigned next = 0, run = 0, prev = restart, last = restart;
      auto take = [&](unsigned a, unsigned b, unsigned c) {
        while (next < count) {
          uint16_t id;
          std::memcpy(&id, dst + 2*next++, 2);
          const bool odd = run & 1;
          run = id == restart ? 0 : run + 1;
          unsigned x = prev, y = last;
          prev = last;
          last = id;
          if (run < 3 || x == y || y == id || x == id) continue;
          if (odd) std::swap(x,y);
          return x == a && y == b && id == c;
        }
        return a == restart;
      };
      unsigned streak = 0;
      for (unsigned i = 0; i < key.count; ++i) {
        const auto c = index(src,i);
        streak = c == restart ? 0 : streak+1;
        if (streak < 3) continue;
        unsigned a = index(src,i-2), b = index(src,i-1);
        if (a == b || a == c || b == c) continue;
        if (!(streak & 1)) std::swap(a,b);
        if (bit(keep,(i-2)/width)) {
          if (!take(a,b,c)) return false;
        } else {
          uint8_t tri[36];
          unsigned j = 0;
          for (auto id : {a,b,c}) {
            if (id < key.minimum || id-key.minimum >= key.size / key.stride) return false;
            std::memcpy(tri + 12*j++, points + (id-key.minimum)*key.stride, 12);
          }
          if (!Box::check(tri,12,3,true,projection,ndc)) return false;
        }
      }
      return take(restart,0,0);
    }
#endif
  };

  template<class Clean, class Read>
  Result select(uint64_t now, Key key, const uint8_t* indices, uint64_t stamp,
                Clean clean, Read read, const uint32_t* matrix, const float* ndc,
                const Box** complete = nullptr, LightSource* source = nullptr) {
    if (source) *source = {};
    if (frame != now) {
      frame = now;
      testLeft = testBudget;
      buildLeft = buildBudget;
      lightBoxes = lightBoxBudget;
      lightScans = lightScanBudget;
      sharedTests = reusedTests = insideBlocks = 0;
    }
    if (key.count <= 1024 || key.count > limit || key.stride < 12 ||
        !key.size || uint64_t(key.address) + key.size > (512u << 20)) return {};
    // An exhausted plane-test budget says nothing about already proven
    // positions, UVs or lighting bounds. With both budgets spent, use
    // only a direct directory hit to bound the cost of a cold stream.
    auto* row = lookup.find(rows, key, key.address, !testLeft && !buildLeft);
    if (!row) return {};
    if (!(row->key == key) || !clean(key.address, key.size, row->stamp)) {
      if (!buildLeft || (row->key.count && row->touched == now)) return {};
      row->key = key;
      storage[row-rows.data()].lights.broad = 0;
      row->known = false;
      row->built = 0;
      row->odd = false;
      row->parity.fill(0);
      row->offset = Pages::miss;
    }
    row->touched = now;
    row->stamp = stamp;
    const unsigned n = key.blocks();
    // Reuse an already complete, stamp-checked box even when the mask
    // is unchanged. Never publish the bounds of a partially built row.
    if (complete && row->built == n) {
      auto& ready = storage[row-rows.data()];
      *complete = &ready.all;
      if (source) *source = {&ready, &row->key, indices};
    }
    if (row->known && !std::memcmp(row->view, matrix, sizeof(row->view)) &&
        !std::memcmp(row->ndc, ndc, sizeof(row->ndc))) {
      reusedTests += n;
      return row->output == key.count ? Result{} : Result{row, row->previous, row->output};
    }
    // Build and test work have independent caps. A complete new row
    // becomes a lighting source on its next stamp-checked lookup.
    auto& blocks = storage[row-rows.data()];
    if (row->built < n) {
      if (!buildLeft) return {};
      const auto* points = read(key.address, key.size);
      while (buildLeft && row->built < n) {
        --buildLeft;
        if (!build(*row,blocks,indices,points)) { row->built = capacity+1; return {}; }
      }
    }
    if (row->built != n || n > testLeft) return {};
    if (!prepare(matrix,ndc)) return {};
    Result result{row};
    auto remember = [&](unsigned count) {
      std::memcpy(row->view, matrix, sizeof(row->view));
      std::memcpy(row->ndc, ndc, sizeof(row->ndc));
      row->previous = result.keep;
      row->output = count;
      row->known = true;
      result.count = count;
      return count == key.count ? Result{} : result;
    };
    // A whole strip can miss the screen even when its shared vertex
    // buffer intersects it. Only spend spare tests on this extra level.
    if (n > group && testLeft > n) {
      --testLeft;
      const auto state = planes.classify<true>(blocks.all);
      if (state == Planes::reject) { sharedTests += n; return remember(0); }
      if (state == Planes::retain) { insideBlocks += n; return remember(key.count); }
    }
    unsigned visible = 0;
    for (unsigned i = 0; i < n; ++i) {
      // Spend only slack on a parent. A straddling group must leave
      // enough budget for every child, even in the last draw.
      if (!(i % group) && n-i >= 4 && testLeft > n-i) {
        --testLeft;
        const auto state = planes.classify<true>(blocks.parents[i/group]);
        if (state != Planes::split) {
          const unsigned span = std::min(group, n-i);
          if (state == Planes::retain) {
            insideBlocks += span;
            visible += span;
            if (visible*width*5 > (key.count+width)*4) return remember(key.count);
            // Each group starts on an eight-bit boundary within a word.
            result.keep[i >> 6] |= ((uint64_t{1} << span)-1) << (i & 63);
          } else {
            sharedTests += span;
          }
          i += span-1;
          continue;
        }
      }
#if defined(__aarch64__) && defined(__ARM_NEON)
      // Stay in the same parent and mask word. Near the early exit
      // handle one child at a time to keep budget accounting identical.
      static_assert(group % 4 == 0);
      if (!(i % 4) && n-i >= 4 && (visible+4)*width*5 <= (key.count+width)*4) {
        const unsigned bits = planes.retained(&blocks.boxes[i]);
        testLeft -= 4;
        visible += std::popcount(bits);
        result.keep[i >> 6] |= uint64_t(bits) << (i & 63);
        i += 3;
        continue;
      }
#endif
      --testLeft;
      if (planes.outside(blocks.boxes[i])) continue;
      mark(result.keep,i);
      if (++visible*width*5 > (key.count+width)*4) return remember(key.count);
    }
    if (!visible) return remember(0);
    // A partial strip with the same block mask has identical restarts
    // and winding. Its count is independent of the projection.
    if (row->known && row->output < key.count && row->previous == result.keep)
      return remember(row->output);
    result.count = result.runs([](unsigned,unsigned,bool,bool) {});
    return remember(result.count*5 <= key.count*4 ? result.count : key.count);
  }

  void reset() {
    prepared = false;
    frame = UINT64_MAX;
    for (auto& row : rows) row.key = {};
  }
};

// A confirmed pose may trim the ends of an existing strip in its
// indirect command. Retain one contiguous interval, including any holes
// in the middle. No second index upload, GPU read or late command rebuild.
struct RestRanges {
  static constexpr unsigned width = 128, limit = StripBlocks::limit;
  struct Key {
    uint64_t generation;
    uint32_t offset, count, base, vertices;
    bool operator==(const Key&) const = default;
  };
  struct Row {
    Key key{};
    uint64_t touched = 0;
    uint64_t sections[limit/width];
    std::array<uint64_t, limit / width / 64> odd{};
    unsigned built = 0;
    bool parity = false;
    unsigned previousHead = 0, previousTail = 0;
    uint32_t previousMesh = ~0u;
  };
  struct Span {
    unsigned begin = 0, count = 0;
  };
  std::array<Row,64> rows{};
  StripLookup lookup;
  uint64_t frame = UINT64_MAX;
  unsigned left = 0, tests = 0;

  // A triangle can straddle sections outside different planes. Combine
  // the referenced sections before rejecting a block. Include both
  // indices before each block's first triangle and all restart positions.
  static bool build(Row& row, const uint8_t* src, unsigned step) {
    const auto block = row.built, first = block * width;
    const auto end = std::min(first + width + 2, row.key.count);
    if (row.parity) row.odd[block/64] |= uint64_t{1} << (block%64);
    uint64_t mask = 0;
    static_assert(RestMesh::Entry::regions == 64);
    for (unsigned i = first; i < end; ++i) {
      const auto id = StripBlocks::index(src,i);
      if (i < first + width) row.parity = id != 65535 && !row.parity;
      if (id == 65535) continue;
      if (uint64_t(id) + row.key.base >= row.key.vertices) return false;
      mask |= uint64_t{1} << ((id + row.key.base)/step);
    }
    row.sections[row.built++] = mask;
    return true;
  }
#ifdef NG2_NX_SMOKE
  static bool verify(Span span, const Key& key, const uint8_t* src, const uint8_t* positions,
                     unsigned stride, const uint8_t* projection, const float* ndc) {
    if (span.begin + span.count > key.count) return false;
    unsigned streak = 0, retained = 0;
    for (unsigned i = 0; i < key.count; ++i) {
      const auto id = StripBlocks::index(src,i);
      streak = id == 65535 ? 0 : streak + 1;
      retained = id == 65535 || i < span.begin || i >= span.begin + span.count ? 0 : retained + 1;
      if (streak < 3) continue;
      if (retained >= 3) {
        if ((streak ^ retained) & 1u) return false;
        continue;
      }
      uint8_t points[36];
      for (unsigned j = 0; j < 3; ++j) {
        const unsigned v = key.base + StripBlocks::index(src,i-2+j);
        if (v >= key.vertices) return false;
        std::memcpy(points + j*12, positions + v*stride, 12);
      }
      if (!RestMesh::Bounds::check(points,12,3,false,projection,ndc)) return false;
    }
    return true;
  }
#endif
  static RestMesh::Bounds combine(const RestMesh::Entry& entry, uint64_t mask) {
    RestMesh::Bounds box;
#if defined(__aarch64__) && defined(__ARM_NEON)
    // Overlapping vector loads stay inside one six-float box. Only
    // lanes 0..2 of low and 1..3 of high are consumed.
    static_assert(sizeof(box) == 24 && offsetof(RestMesh::Bounds, lo) == 0 &&
                  offsetof(RestMesh::Bounds, hi) == 12);
    auto low = vdupq_n_f32(INFINITY), high = vdupq_n_f32(-INFINITY);
    for (auto bits = mask; bits; bits &= bits-1) {
      const auto* data = reinterpret_cast<const uint8_t*>(&entry.sections[std::countr_zero(bits)]);
      float32x4_t l, h;
      std::memcpy(&l, data, 16);
      std::memcpy(&h, data + 8, 16);
      low = vminq_f32(low, l);
      high = vmaxq_f32(high, h);
    }
    std::memcpy(box.lo, &low, 12);
    std::memcpy(box.hi, reinterpret_cast<const uint8_t*>(&high) + 4, 12);
#else
    for (auto bits = mask; bits; bits &= bits-1) {
      const auto& section = entry.sections[std::countr_zero(bits)];
      for (unsigned axis = 0; axis < 3; ++axis) {
        box.lo[axis] = std::min(box.lo[axis], section.lo[axis]);
        box.hi[axis] = std::max(box.hi[axis], section.hi[axis]);
      }
    }
#endif
    return box;
  }

  Span trim(uint64_t now, const Key& key, const uint8_t* src, const RestMesh::Entry& entry,
            const uint32_t* projection, const float* ndc) {
    const Span full{0,key.count};
    if (key.count < 512 || key.count > limit || !entry.ready() ||
        !key.vertices || key.vertices != entry.mesh.count) return full;
    if (now != frame) {
      frame = now;
      left = 2048 / width;
      tests = 192;
    }
    if (!tests) return full;
    auto* row = lookup.find(rows, key, key.base);
    if (!(row->key == key)) {
      if (!left || (row->key.count && row->touched == now)) return full;
      row->key = key;
      row->built = 0;
      row->parity = false;
      row->previousHead = row->previousTail = 0;
      row->odd.fill(0);
    }
    row->touched = now;
    const unsigned n = (key.count - 3)/width + 1;
    while (left && row->built < n) {
      --left;
      if (!build(*row,src,entry.regionWidth())) { row->built = limit; return full; }
    }
    if (row->built != n) return full;
    StripBlocks::Planes planes;
    if (!planes.prepare(projection,ndc)) return full;
    auto hidden = [&](uint64_t mask) {
      if (!tests) return false;
      --tests;
      return planes.outside(combine(entry, mask));
    };
    // The previous cut only suggests how many blocks to test together.
    // Rebuild the union from this pose and test this pass's own projection.
    // A moving camera or a different light can only lose the shortcut.
    auto rejected = [&](unsigned prior, bool tail) -> unsigned {
      if (entry.offset != row->previousMesh || prior < 3 || !tests) return 0;
      const unsigned count = std::min(prior - 1, 8u), start = tail ? n-count : 0;
      uint64_t mask = 0;
      for (unsigned i = start; i < start+count; ++i) mask |= row->sections[i];
      return hidden(mask) ? count : 0;
    };
    unsigned a = rejected(row->previousHead, false);
    while (a < n && hidden(row->sections[a])) ++a;
    unsigned b = n;
    if (a < n) {
      b -= std::min(n-a-1, rejected(row->previousTail, true));
      while (b > a+1 && hidden(row->sections[b-1])) --b;
    }
    row->previousHead = a;
    row->previousTail = n-b;
    row->previousMesh = entry.offset;
    if (a == b) return {};
    // The existing index buffer cannot insert a parity fix. Keep one
    // preceding original index for odd starts. Its extra triangle was
    // checked as part of the rejected prefix.
    const unsigned begin = a*width - unsigned((row->odd[a/64] >> (a%64)) & 1);
    const unsigned count = std::min(key.count,b*width + 2) - begin;
    return count * 5 <= key.count * 4 ? Span{begin,count} : full;
  }
  void reset() {
    frame = UINT64_MAX;
    for (auto& row : rows) row.key = {};
  }
};
} // namespace ng2::nx
