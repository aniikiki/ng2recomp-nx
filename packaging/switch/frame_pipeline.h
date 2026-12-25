#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#ifdef NG2_NX_SMOKE
#include <cstdlib>
#endif

namespace ng2::nx {
// TU3 sub_82333C20 arms a 15-tick fade after 20 consecutive slow
// ticks. Match the last increment at full strength only. Scripted
// shadows, empty caster lists and the reverse fade use different paths.
constexpr bool HoldShadowFade(uint32_t previous, uint32_t current,
                              uint32_t enabled, uint32_t strength) {
  return previous == 19 && current == 20 && enabled == 1 && strength == 0x3F800000u;
}

// Only the two tested paths from a game texture to a full 720p viewport
// qualify. Each pixel then covers at most one source texel per axis.
struct PresentSource {
  uint32_t width = 0, height = 0;
  constexpr bool singleTap(float viewportWidth, float viewportHeight) const {
    return viewportWidth == 1280 && viewportHeight == 720 &&
           ((width == 960 && height == 540) || (width == 1280 && height == 720));
  }
};

// The 256th pair repeats the last sample. The shader clamps the
// starting index to 254, even for the upper endpoint.
inline void packGammaPairs(const uint16_t (&table)[3][256], uint16_t* out) {
  for (auto& row : table) {
    uint16_t previous = row[0] | (row[0] >> 10);
    for (unsigned i = 0; i < 256; ++i) {
      *out++ = previous;
      const uint16_t next = row[std::min(255u, i + 1)];
      *out++ = previous = next | (next >> 10);
    }
  }
}

// Query 0 and 1 always bracket the list. Allocate the other indices
// consecutively, as a Vulkan query of an unwritten slot can block forever.
// The enum gives wire order, not the order in which the game draws passes.
enum class GpuPhase : uint8_t {
  Shadow, Horizontal, Vertical, Scene, Tone, Composite, Ui, Present, Readback, Count
};
// Keep draw pairs independent of the pass timeline. A pair brackets
// one actual draw and never represents all draws of that type.
enum class SceneKind : uint8_t { Skin, Mesh, Blend, Count };
struct GpuStages {
  struct Draw {
    uint32_t count = 0, pick = 0, begin = 0;
    uint64_t pixel = 0;
  };
  static constexpr uint32_t classes = uint32_t(SceneKind::Count);
  static constexpr uint32_t capacity = 2 + uint32_t(GpuPhase::Count) + 2 * classes;
  std::array<Draw, classes> draws{};
  std::array<uint8_t, uint32_t(GpuPhase::Count)> index{};
  uint32_t used = 2;
  bool sample = false;

  void rotate(uint32_t frame, const uint32_t (&previous)[classes]) {
    sample = (frame & 3) == 0;
    if (!sample) return;
    for (uint32_t i = 0; i < classes; ++i) {
      // Rotate across the previous sampled frame's range. If the next
      // frame is shorter the probe stays absent. Never issue an unpaired
      // timestamp or extrapolate a missing sample.
      const uint32_t h = ((frame >> 2) * 2654435769u) ^ (i * 2246822519u);
      draws[i].pick = uint32_t((uint64_t(h) * previous[i]) >> 32);
    }
  }
  uint32_t probe(SceneKind kind, uint64_t ps) {
    if (!sample || kind == SceneKind::Count || !ps) return 0;
    auto& d = draws[uint32_t(kind)];
    if (d.count++ != d.pick || d.begin) return 0;
    d.pixel = ps;
    d.begin = used;
    used += 2;
    return d.begin;
  }
  uint32_t mark(GpuPhase phase) {
    auto& i = index[uint32_t(phase)];
    if (i || (!sample && phase != GpuPhase::Readback)) return 0;
    return i = uint8_t(used++);
  }
  uint32_t readback() const { return index[uint32_t(GpuPhase::Readback)]; }
};

// Two TU3 programs pass position.xy straight through and use w=1.
// Accept only their exact big-endian NDC corners at 16-byte intervals.
// UV values affect shading but cannot change which pixels are written.
inline bool fullPicture(const uint8_t* data, uint32_t bytes, bool quad) {
  constexpr uint32_t pos = 0x0000803fu, neg = 0x000080bfu;
  constexpr uint32_t rect[][2] = {{neg, pos}, {pos, pos}, {neg, neg}};
  constexpr uint32_t corners[][2] = {{neg, pos}, {neg, neg}, {pos, neg}, {pos, pos}};
  const unsigned n = quad ? 4 : 3;
  if (!data || bytes != n * 16) return false;
  for (unsigned i = 0; i < n; ++i)
    if (std::memcmp(data + 16*i, quad ? corners[i] : rect[i], 8)) return false;
  return true;
}

// Only the observed unblended TU3 RGB reduction passes. The 1x1
// history is also read before drawing and must retain the old surface.
struct BrightnessTarget {
  static constexpr uint64_t down = 0x40bd4f8dc5aa241eULL, reduce = 0x13d190463f5d20e1ULL;
  static constexpr bool valid(uint32_t w, uint32_t h) {
    return w == h && (w == 64 || w == 16 || w == 4);
  }
  static constexpr bool overwrite(uint64_t ps, uint32_t w, uint32_t h,
                                  uint32_t count, uint32_t mask, const uint32_t* blend) {
    return valid(w, h) && ps == (w == 64 ? down : reduce) && count == 3 && mask == 0xfff &&
           blend[0] == 0x10001 && blend[1] == 0x10001 && blend[2] == 0x10001;
  }
};

// A full colour resolve followed by a full clear can exchange owners.
// The caller also checks formats, MSAA, view mappings and outstanding reads.
struct ResolveRegion {
  uint32_t width, height, outWidth, outHeight;
  int32_t left, top, right, bottom;
  uint32_t x, y;
  constexpr bool exchange(uint32_t flags, bool r32 = false) const {
    const bool lazy = (width == 1280 && height == 720) || (width == 512 && height == 512) ||
                      (r32 && BrightnessTarget::valid(width, height));
    return ((flags & 0x100) || lazy) && !left && !top && !x && !y && width && height &&
           width == outWidth && height == outHeight &&
           right == int32_t(width) && bottom == int32_t(height);
  }
};

// A third set of upload/command storage lets the worker build N while the
// queue is executing N-2. Retire N-2 before submitting N, not before recording
// its first draw. Readbacks due at the end of N still belong to N-1.
struct FramePipeline {
  static constexpr uint32_t slots = 3;
  uint32_t current;
  constexpr uint32_t oldest() const { return (current + 1) % slots; }
  constexpr uint32_t previous() const { return (current + 2) % slots; }
  static constexpr bool releaseProducer(bool worker, bool realFrame, bool pendingReadback) {
    return worker && realFrame && !pendingReadback;
  }
};

#ifdef NG2_NX_SMOKE
inline bool OverlapFrames() {
  static const bool enabled = [] {
    const char* v = std::getenv("NG2_NX_OVERLAP");
    return !v || *v != '0';
  }();
  return enabled;
}
#else
constexpr bool OverlapFrames() { return true; }
#endif

// Guest vertex/index buffers occupy 512 MiB. A bit covers a 256-byte
// region. False positives leave a copy in draw order. Overlaps must NEVER
// move before the earlier read, even if that read required no upload.
class FrameReads {
  static constexpr uint32_t shift = 8;
  static constexpr uint32_t wordsPerGroup = 32;
  std::array<uint64_t, ((512u << 20) >> (shift + 6))> words_{};
  std::array<uint32_t, ((512u << 20) >> (shift + 6)) / wordsPerGroup> stamps_{};
  // Initially both the stamps and all words are zero (BSS on Switch).
  uint32_t epoch_ = 0;

 public:
  // Only clear groups that a frame actually touches. Small HUD passes
  // otherwise evict 256 KiB of useful data even with a handful of draws.
  void reset() {
    if (++epoch_ == 0) {
      stamps_.fill(0);
      epoch_ = 1;
    }
  }
  bool mark(uint32_t address, uint32_t bytes) {
    if (!bytes || uint64_t(address) + bytes > (512u << 20)) return true;
    const uint32_t begin = address >> shift;
    const uint32_t last = (address + bytes - 1) >> shift;
    bool overlap = false;
    uint64_t mask = ~uint64_t(0) << (begin & 63);
    for (uint32_t i = begin >> 6; i <= (last >> 6); ++i) {
      if (i == (last >> 6)) mask &= ~uint64_t(0) >> (63 - (last & 63));
      const auto group = i / wordsPerGroup;
      if (stamps_[group] != epoch_) {
        stamps_[group] = epoch_;
        std::fill_n(&words_[group * wordsPerGroup], wordsPerGroup, 0);
      }
      overlap |= (words_[i] & mask) != 0;
      words_[i] |= mask;
      mask = ~uint64_t(0);
    }
    return overlap;
  }
};
}  // namespace ng2::nx
