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
  constexpr bool gameSize() const {
    return (width == 960 && height == 540) || (width == 1280 && height == 720);
  }
  constexpr bool waitAtBlit(uint32_t descriptor, bool keepAlive) const {
    return descriptor && !keepAlive && gameSize();
  }
  constexpr bool singleTap(float viewportWidth, float viewportHeight) const {
    return viewportWidth == 1280 && viewportHeight == 720 && gameSize();
  }
  constexpr bool replacesWindow(float w, float h, float windowWidth, float windowHeight) const {
    return w == windowWidth && h == windowHeight && singleTap(w, h);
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
  Shadow, Horizontal, Vertical, Scene, Tone, Composite, Ui, Present, Readback, Blit, Count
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

// TU3 screen passes use position.xy directly and w=1. The declared
// float3 position also has to supply z=0, unlike the fixed float2 input.
// UV values affect shading but cannot change which pixels are written.
inline bool fullPicture(const uint8_t* data, uint32_t bytes, bool quad, unsigned stride = 16) {
  constexpr uint32_t pos = 0x0000803fu, neg = 0x000080bfu;
  constexpr uint32_t rect[][2] = {{neg, pos}, {pos, pos}, {neg, neg}};
  constexpr uint32_t corners[][2] = {{neg, pos}, {neg, neg}, {pos, neg}, {pos, pos}};
  const unsigned n = quad ? 4 : 3;
  if (!data || (stride != 16 && stride != 20) || bytes != n * stride) return false;
  for (unsigned i = 0; i < n; ++i) {
    const auto* pos = data + stride*i;
    if (std::memcmp(pos, quad ? corners[i] : rect[i], 8)) return false;
    if (stride == 20 && (pos[8] | pos[9] | pos[10] | pos[11])) return false;
  }
  return true;
}

// Exact TU3 pairs which can replace the previous contents of a small
// surface. Retain all original samples, blend equations and draw order.
struct SmallPass {
  enum Kind : uint8_t { None, Red128, Color128, Extract, Gaussian, Combine };
  Kind kind = None;
  static constexpr SmallPass identify(uint64_t vs, uint64_t ps) {
    if (vs == 0x815df1b3ccbfaa4eULL) {
      if (ps == 0x0c1a522c8a587c92ULL || ps == 0x940e2516ad982497ULL) return {Red128};
      if (ps == 0xc3da37c2489a55e0ULL) return {Color128};
    } else if (vs == 0x5d014164b39c2c53ULL) {
      if (ps == 0xf2e4130ec264aa3dULL) return {Extract};
      if (ps == 0xa810695033f9e534ULL) return {Combine};
    } else if (vs == 0x76cb6fe60adce638ULL && ps == 0x9fcccc0c66a30bc3ULL) {
      return {Gaussian};
    }
    return {};
  }
  constexpr bool quad() const { return kind == Extract || kind == Gaussian || kind == Combine; }
  constexpr unsigned stride() const {
    return kind == Red128 || kind == Color128 || kind == Gaussian ? 20 : 16;
  }
  constexpr bool position(const uint32_t (&element)[4]) const {
    // vfetchElement(0) uses stream 95, offset 0, five words per vertex,
    // float3 with implicit W=1. The 16-byte programs use vfetchRaw.
    return kind != None && (stride() == 16 ||
        (element[0] == 95 && !element[1] && element[2] == 5 && element[3] == 0x339));
  }
  constexpr uint32_t blend() const {
    // Gaussian writes alpha 1. SRC_ALPHA / ZERO for both components
    // has no dependence on the old UNORM destination.
    return kind == Gaussian ? 0x60006u : 0x10001u;
  }
  constexpr bool target(uint32_t w, uint32_t h, bool red, bool rgba) const {
    switch (kind) {
      case Red128: return red && w == 128 && h == 128;
      case Color128: return rgba && w == 128 && h == 128;
      case Extract: return rgba && w == 242 && h == 137;
      case Gaussian: return rgba && w == 160 && (h == 90 || h == 135);
      case Combine: return rgba && w == 160 && h == 90;
      default: return false;
    }
  }
  static constexpr bool candidate(uint32_t w, uint32_t h, bool red, bool rgba) {
    return ((red || rgba) && w == 128 && h == 128) ||
           (rgba && ((w == 242 && h == 137) || (w == 160 && (h == 90 || h == 135))));
  }
};

// Only the observed unblended TU3 RGB reduction passes. The 1x1 passes
// sample the resolved history, whose descriptor follows its physical image.
struct BrightnessTarget {
  static constexpr uint64_t down = 0x40bd4f8dc5aa241eULL, reduce = 0x13d190463f5d20e1ULL;
  static constexpr uint64_t measure = 0x69dcc063de116419ULL, adapt = 0x8f7edf526f96292cULL;
  static constexpr bool matches(uint64_t ps, uint32_t side) {
    return side == 1 ? (ps == measure || ps == adapt) :
           side == 64 ? ps == down : (side == 16 || side == 4) && ps == reduce;
  }
  static constexpr bool known(uint64_t ps) {
    return ps == down || ps == reduce || ps == measure || ps == adapt;
  }
  static constexpr bool valid(uint32_t w, uint32_t h) {
    return w == h && (w == 64 || w == 16 || w == 4 || w == 1);
  }
  static constexpr bool overwrite(uint64_t ps, uint32_t w, uint32_t h,
                                  uint32_t count, uint32_t mask, const uint32_t* blend) {
    return valid(w, h) && matches(ps, w) && count == 3 && mask == 0xfff &&
           blend[0] == 0x10001 && blend[1] == 0x10001 && blend[2] == 0x10001;
  }
};

// A full colour resolve followed by a full clear can exchange owners.
// The caller also checks formats, MSAA, view mappings and outstanding reads.
struct ResolveRegion {
  uint32_t width, height, outWidth, outHeight;
  int32_t left, top, right, bottom;
  uint32_t x, y;
  constexpr bool sceneDepth(uint32_t flags) const {
    return flags == 0x14 && width == 960 && height == 540 && outWidth == width &&
           outHeight == height && !left && !top && !x && !y && right == 960 && bottom == 540;
  }
  constexpr bool shadowDepth(uint32_t flags) const {
    return flags == 4 && width == 512 && height == 512 && outWidth == width &&
           outHeight == height && !left && !top && !x && !y && right == 512 && bottom == 512;
  }
  constexpr bool exchange(uint32_t flags, bool r32 = false, bool rgba = false) const {
    const bool lazy = (width == 1280 && height == 720) || (width == 512 && height == 512) ||
                      (r32 && BrightnessTarget::valid(width, height)) ||
                      SmallPass::candidate(width, height, r32, rgba);
    return ((flags & 0x100) || lazy) && !left && !top && !x && !y && width && height &&
           width == outWidth && height == outHeight &&
           right == int32_t(width) && bottom == int32_t(height);
  }
};

// A depth resolve can be superseded by another full resolve to the
// same output. Until then the original depth must remain accessible.
// The caller owns both surfaces, including the spare used on clear.
template <class Surface>
struct DepthSnapshot {
  Surface* source = nullptr;
  Surface* output = nullptr;

  bool replace(Surface* depth, Surface* dest, bool shadow = false) {
    if (!depth || !dest || depth == dest || (!shadow && depth->stencilUsed) ||
        (output && output != dest)) return false;
    source = depth;
    output = dest;
    return true;
  }

  bool rotate(Surface* depth, Surface* spare, bool fullDepthClear, bool fullStencilClear = false) const {
    return fullDepthClear && depth && depth == source && spare && depth != spare &&
           (fullStencilClear || (!depth->stencilUsed && !spare->stencilUsed));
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
template <unsigned shift>
class FrameBlocks {
  static_assert(shift >= 8 && shift <= 18);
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
  bool overlaps(uint32_t address, uint32_t bytes) const {
    if (!bytes || uint64_t(address) + bytes > (512u << 20)) return true;
    const uint32_t begin = address >> shift, last = (address + bytes - 1) >> shift;
    uint64_t mask = ~uint64_t(0) << (begin & 63);
    for (uint32_t i = begin >> 6; i <= (last >> 6); ++i) {
      if (i == (last >> 6)) mask &= ~uint64_t(0) >> (63 - (last & 63));
      if (stamps_[i / wordsPerGroup] == epoch_ && (words_[i] & mask)) return true;
      mask = ~uint64_t(0);
    }
    return false;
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
using FrameReads = FrameBlocks<8>;
// 16 KiB in total. Filter negative searches before the exact byte check.
using LatePages = FrameBlocks<12>;
}  // namespace ng2::nx
