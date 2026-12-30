#pragma once
#include "index_cache.h"
#include <algorithm>
#include <bit>

namespace ng2::nx {
// TU3 SupDel tests interpolated TEXCOORD6. A triangle is removable
// only if all three X values lie in [0,1) and all Y values are the same
// joint + 0.1. The closest admitted half to 1 is separated by 2^-11.
// Leave mixed edges and X outside that range to the pixel shader.
struct CutStrip {
  static constexpr unsigned limit = IndexCache::maxBytes / 2, restart = 65535;
  struct Key {
    uint64_t indexGeneration;
    uint32_t index, skin, skinGeneration, base, stride, count, ids[4];
    bool operator==(const Key&) const = default;
  };
  struct Entry {
    Key key{};
    uint32_t offset = 0, count = 0;
    uint64_t generation = 0;
    uint16_t first = restart, last = 0;
    bool unaffected = false;

    // Only covered triangles matter. TEXCOORD6.y is interpolated, so
    // testing the three IDs for equality with a cut is insufficient.
    // Every checked VS emits a byte + 0.1. A disjoint integer interval
    // leaves at least 0.9999 to the plane, whose half-width is 0.0001.
    // Keep mixed triangles and unknown constants on the original path.
    template<class At>
    void describe(const uint8_t* mesh, At at) {
      int cuts[4], n = 0;
      unaffected = true;
      for (auto bits : key.ids) {
        if (bits == 0x477fff1a) continue;
        const auto v = std::bit_cast<float>(bits);
        if (!(v >= .1f && v <= 255.1f) || v != float(int(v)) + .1f) {
          unaffected = false;
          continue;
        }
        cuts[n++] = int(v);
      }
      int a = 0, b = 0;
      unsigned prev = restart, older = restart;
      unsigned run = 0;
      for (unsigned i = 0; i < count; ++i) {
        const unsigned j = at(i);
        if (j == restart) { run = 0; continue; }
        first = std::min<unsigned>(first, j);
        last = std::max<unsigned>(last, j);
        if (!unaffected) continue;
        const int c = mesh[(key.base + j) * key.stride + 15];
        // Repeated indices connect strips without rasterizing a
        // triangle. They still advance winding and the range above.
        if (++run >= 3 && older != prev && j != prev && j != older) {
          const int lo = std::min({a,b,c}), hi = std::max({a,b,c});
          for (int k = 0; k < n; ++k)
            if (cuts[k] >= lo && cuts[k] <= hi) { unaffected = false; break; }
        }
        a = b;
        b = c;
        older = prev;
        prev = j;
      }
      unaffected &= first != restart;
    }
  };
  std::array<std::array<Entry, 4>, 128> entries{};
  uint8_t cursor[128]{};
  std::array<uint16_t, limit> temp;
  uint64_t last = UINT64_MAX;
  unsigned budget = 0;

  static unsigned tag(const uint8_t* v, unsigned stride, const uint32_t* ids) {
    // Guest format, before SkinStream::pack swaps the two HALF lanes.
    const auto x = (v[stride-6] << 8) | v[stride-5];
    if (x >= 0x3c00) return restart;
    const unsigned id = v[15];
    const auto value = std::bit_cast<uint32_t>(id + .1f);
    for (unsigned i = 0; i < 4; ++i) if (ids[i] == value) return id;
    return restart;
  }
  static unsigned load(const uint8_t* data, unsigned i) {
    return (data[i*2] << 8) | data[i*2+1];
  }
  // Keep runs in order. An odd starting triangle needs one degenerate
  // vertex to restore strip winding. Stop if the new stream cannot win.
  static unsigned filter(const Key& key, const uint8_t* data, const uint8_t* mesh, uint16_t* out) {
    unsigned n = 0, run = 0, previous = restart, repeat = 0;
    bool open = false;
    for (unsigned i = 0; i < key.count; ++i) {
      const auto index = load(data, i);
      if (index == restart) {
        open = false;
        run = repeat = 0;
        continue;
      }
      const auto id = tag(mesh + (key.base + index) * key.stride, key.stride, key.ids);
      repeat = id == previous ? repeat + 1 : 1;
      previous = id;
      if (++run < 3) continue;
      if (repeat >= 3 && id != restart) { open = false; continue; }
      if (!open) {
        // Drop only leading degenerate bridges. The original run length
        // still supplies the parity of the next real triangle.
        const auto a = load(data, i-2), b = load(data, i-1);
        if (a == b || b == index || a == index) continue;
        const unsigned odd = (run - 3) & 1;
        if (n + (n != 0) + odd + 3 >= key.count) return key.count;
        if (n) out[n++] = restart;
        if (odd) out[n++] = a;
        out[n++] = a;
        out[n++] = b;
        open = true;
      }
      if (n + 1 >= key.count) return key.count;
      out[n++] = index;
    }
    return n;
  }

#ifdef NG2_NX_SMOKE
  // Independent reference over the actually bound little-endian skin
  // and index buffers. Compare oriented triangles, ignoring degenerates.
  static bool verify(const Key& key, const uint8_t* raw, const uint8_t* packed,
                     const uint8_t* filtered, unsigned n) {
    auto next = [&](bool source, unsigned& i, unsigned& start) -> uint64_t {
      for (; i < (source ? key.count : n); ++i) {
        auto at = [&](unsigned j) {
          return source ? load(raw, j) : unsigned(filtered[2*j] | (filtered[2*j+1] << 8));
        };
        if (at(i) == restart) { start = i + 1; continue; }
        if (i < start + 2) continue;
        unsigned a = at(i-2), b = at(i-1), c = at(i);
        if (a == b || b == c || a == c) continue;
        if (source) {
          auto gate = [&](unsigned j) {
            const auto* v = packed + (j+key.base)*key.stride;
            uint16_t x;
            std::memcpy(&x, v + key.stride-6, sizeof(x));
            // Bias 15. A finite nonnegative value below 1 has a
            // clear sign bit and an exponent strictly below the bias.
            return !(x & 0x8000) && ((x >> 10) & 31) < 15 ? unsigned(v[15]) : restart;
          };
          unsigned id = gate(a);
          if (id != restart && gate(b) == id && gate(c) == id) {
            bool hidden = false;
            for (auto lane : key.ids) hidden |= std::bit_cast<float>(lane) == float(id) + .1f;
            if (hidden) continue;
          }
        }
        if ((i - start) & 1) std::swap(a, b);
        ++i;
        return (uint64_t(a) << 32) | (uint64_t(b) << 16) | c;
      }
      return UINT64_MAX;
    };
    unsigned i = 0, j = 0, a = 0, b = 0;
    for (;;) {
      const auto l = next(true, i, a), r = next(false, j, b);
      if (l != r) return false;
      if (l == UINT64_MAX) return true;
    }
  }
#endif

  template<class Read>
  Entry* lookup(uint64_t frame, unsigned slot, const Key& key, IndexCache& cache,
                uint8_t* shadow, uint8_t* mapped, Read mesh, bool& hit) {
    hit = false;
    const unsigned slotIndex = ((key.index ^ (key.skin >> 1)) * 0x9e3779b1u) >> 25;
    auto& set = entries[slotIndex];
    Entry* dest = nullptr;
    for (auto& e : set) {
      if (!e.key.count || cache.generation(e.key.index) != e.key.indexGeneration) dest = &e;
      else if (e.key == key) {
        if (!e.count || e.count == key.count || cache.pin(slot, e.offset, e.generation)) {
          hit = true;
          return &e;
        }
        dest = &e;
        break;
      }
    }
    if (last != frame) { last = frame; budget = limit; }
    if (key.count > budget) return nullptr;
    budget -= key.count;
    const auto* vertices = mesh();
    const auto n = filter(key, shadow + key.index, vertices, temp.data());
    uint32_t offset = key.index;
    if (n && n < key.count) {
      offset = cache.reserve(slot, n*2);
      if (offset == IndexCache::miss) return nullptr;
      std::memcpy(mapped + offset, temp.data(), n*2);
      // Keep the same big-endian CPU mirror as an original strip for
      // bounds checks. Never read a mapped GPU upload to classify a cut.
      IndexCache::convertStrip(shadow + offset, reinterpret_cast<const uint8_t*>(temp.data()), n);
    }
    if (!dest) dest = &set[cursor[slotIndex]++ & 3];
    *dest = {key, offset, n, cache.generation(offset)};
    dest->describe(vertices, [&](unsigned i) {
      return n == key.count ? load(shadow + key.index, i) : unsigned(temp[i]);
    });
    return dest;
  }
};
}  // namespace ng2::nx
