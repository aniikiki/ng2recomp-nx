#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <optional>
#include <memory>
#include <utility>
#include <type_traits>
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

// All three slots report absolute timestamps from the same device.
// The interval between lists can include transfers and queue waits.
// A missing attempt or clock discontinuity breaks the comparison.
struct GpuTimeline {
  uint64_t previous = 0, end = 0;
  std::optional<uint64_t> observe(uint64_t attempt, uint64_t start, uint64_t finish) {
    if (!attempt || !start || finish < start) {
      previous = end = 0;
      return {};
    }
    std::optional<uint64_t> gap;
    if (previous && previous + 1 == attempt && start >= end) gap = start - end;
    previous = attempt;
    end = finish;
    return gap;
  }
};

// Query 0 and 1 always bracket the list. Allocate the other indices
// consecutively, as a Vulkan query of an unwritten slot can block forever.
// The enum gives wire order, not the order in which the game draws passes.
enum class GpuPhase : uint8_t {
  Shadow, Horizontal, Vertical, Scene, Tone, Composite, Ui, Present, Readback, Blit, CompositeDone,
  Focus, FocusDone, Count
};
// Keep draw pairs independent of the pass timeline. A pair brackets
// one actual draw and never represents all draws of that type.
// Keep the first three indices stable for existing perf.flag captures.
// A shader can fetch its own vertices without a native stream or palette.
enum class SceneKind : uint8_t { Skin, Mesh, Blend, Other, Count };
struct GpuStages {
  struct Draw {
    uint32_t count = 0, pick = 0, begin = 0;
    uint64_t pixel = 0;
    // Correlate an existing timestamp pair with the actual Swap result.
    // A rigid stream or repeated quad is a geometry class, not an actor ID.
    uint64_t palette = 0;
    const char* path = nullptr;
    bool indirect = false;
  };
  static constexpr uint32_t classes = uint32_t(SceneKind::Count);
  // A probe is a contiguous run of actual commands with the same
  // shaders and texture, never an estimate of all draws in the class.
  struct Effect {
    uint64_t pixel = 0, vertex = 0;
    uint32_t texture = 0, count = 0, pick = 0, begin = 0, commands = 0, draws = 0;
    uint64_t scissorPixels = 0;
  };
  static constexpr uint32_t effects = 5;
  static constexpr uint32_t capacity = 2 + uint32_t(GpuPhase::Count) + 2 * (classes + effects);
  std::array<Effect, effects> fx{};
  // At most one additional samples-passed query on a sampled frame.
  // The other counters remain dedicated to non-overlapping effect runs.
  static constexpr uint32_t counters = effects + 1;
  uint32_t coverageKind = classes;
  std::array<uint8_t, capacity> coverage{};
  static constexpr unsigned kind(uint64_t ps) {
    switch (ps) {
      case 0x3fbfe20cd1cca7f5ULL: return 0;
      case 0x6f7368cce12b52a9ULL: return 1;
      case 0x8c68b792aaddd9f8ULL: return 2;
      case 0xc7f64b7edffa560eULL: return 3;
      default: return 4;  // Other transparent scene geometry.
    }
  }
  void rotateEffects(uint32_t frame, const uint32_t (&previous)[effects]) {
    if (!sample) return;
    for (unsigned i = 0; i < effects; ++i) {
      const uint32_t h = ((frame >> 2) * 2246822519u) ^ (i * 2654435769u);
      fx[i].pick = uint32_t((uint64_t(h) * previous[i]) >> 32);
    }
  }
  // The end timestamp is always paired. Move it only off an unpublished
  // preceding command. A Send, barrier or descriptor write ends the run.
  bool effect(uint64_t ps, uint64_t vs, uint32_t texture, uint32_t area, bool merged,
              uint32_t* lastEnd, uint32_t& begin, uint32_t& end) {
    if (!sample || !ps) return false;
    auto& e = fx[kind(ps)];
    const bool same = e.begin && lastEnd && *lastEnd == e.begin + 1 &&
                      ps == e.pixel && vs == e.vertex && texture == e.texture;
    if (merged) {
      if (same) { ++e.draws; e.scissorPixels += area; }
      return false;
    }
    const auto ordinal = e.count++;
    if (begin != UINT32_MAX || end != UINT32_MAX) return false;
    if (same) {
      end = *lastEnd;
      *lastEnd = UINT32_MAX;
    } else {
      if (e.begin || ordinal != e.pick) return false;
      e.pixel = ps;
      e.vertex = vs;
      e.texture = texture;
      e.begin = begin = used++;
      end = used++;
      coverage[begin] = coverage[end] = uint8_t(kind(ps) + 1);
    }
    ++e.draws;
    ++e.commands;
    e.scissorPixels += area;
    return true;
  }
  std::array<Draw, classes> draws{};
  std::array<uint8_t, uint32_t(GpuPhase::Count)> index{};
  uint32_t used = 2;
  // Only the per-draw and coverage probes rotate. Pass boundaries are
  // needed on every recorded frame, including a single loading hitch.
  bool sample = false;

  void rotate(uint32_t frame, const uint32_t (&previous)[classes]) {
    sample = (frame & 3) == 0;
    if (!sample) return;
    coverageKind = (frame >> 2) % classes;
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
    if (uint32_t(kind) == coverageKind)
      coverage[used] = coverage[used+1] = counters;
    used += 2;
    return d.begin;
  }
  uint32_t mark(GpuPhase phase) {
    auto& i = index[uint32_t(phase)];
    if (i) return 0;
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

// Exact TU3 pairs which can replace the previous contents of a post-process
// surface. Retain all original samples, blend equations and draw order.
struct SmallPass {
  enum Kind : uint8_t { None, Red128, Color128, Extract, Gaussian, Combine, Focus };
  Kind kind = None;
  static constexpr SmallPass identify(uint64_t vs, uint64_t ps) {
    if (vs == 0x815df1b3ccbfaa4eULL) {
      if (ps == 0x0c1a522c8a587c92ULL || ps == 0x940e2516ad982497ULL) return {Red128};
      if (ps == 0xc3da37c2489a55e0ULL) return {Color128};
      if (ps == 0x9fca50359d3f1717ULL) return {Focus};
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
    return kind == Red128 || kind == Color128 || kind == Focus || kind == Gaussian ? 20 : 16;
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
  static constexpr bool blurExtent(uint32_t w, uint32_t h) {
    return (w == 160 && (h == 90 || h == 135)) || (w == 240 && (h == 135 || h == 540));
  }
  constexpr bool target(uint32_t w, uint32_t h, bool red, bool rgba) const {
    switch (kind) {
      case Red128: return red && w == 128 && h == 128;
      case Color128: return rgba && w == 128 && h == 128;
      case Extract: return rgba && w == 242 && h == 137;
      case Gaussian: return rgba && blurExtent(w, h);
      // The sharp input remains a separate sampled image after the swap.
      case Focus: return rgba && w == 1280 && h == 720;
      case Combine: return rgba && w == 160 && h == 90;
      default: return false;
    }
  }
  static constexpr bool candidate(uint32_t w, uint32_t h, bool red, bool rgba) {
    return ((red || rgba) && w == 128 && h == 128) ||
           (rgba && ((w == 242 && h == 137) || blurExtent(w, h)));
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
// A single Full wait orders both sides of each preceding image copy on
// this command list. Changing a resource's layout consumes its ticket.
// Graphics transitions still carry their fragment and image invalidations.
struct CopyOrder {
  uint64_t frame = UINT64_MAX, issued = 0, covered = 0, previous = 0;
  uint64_t record(uint64_t current) {
    if (current != frame) {
      frame = current;
      previous = covered = issued;
    }
    return ++issued;
  }
  // A Full on this list also orders past copies of unrelated images.
  // It cannot cover a subsequently recorded copy or a different list.
  void full(uint64_t current) {
    if (current == frame) covered = issued;
  }
  bool graphicsOnly(uint64_t current, uint64_t ticket) {
    if (ticket <= previous || frame != current || ticket > issued) return false;
    if (ticket <= covered) return true;
    covered = issued;
    return false;
  }
};

// A deko3d Fragments (or Full) barrier with Image invalidation
// finishes earlier color writes on this list, regardless of attachment.
// Record only barriers actually kept. An omitted read cannot advance
// the watermark for a later render target.
struct ImageOrder {
  uint64_t first = 1, epoch = 0;
  void begin() { first = ++epoch; }
  uint64_t write() const { return epoch; }
  void invalidate() { ++epoch; }
  bool covered(uint64_t ticket) const { return first <= ticket && ticket < epoch; }
};

constexpr bool compositeTarget(uint32_t width, uint32_t height) {
  return (width == 1280 && height == 720) || (width == 960 && height == 540);
}

// The two native variance-map sizes have distinct tap spacing and
// may be live together, even when the guest reuses a physical address.
constexpr bool shadowSize(uint32_t w, uint32_t h) {
  return w == h && (w == 512 || w == 1024);
}

// Both TU3 moment kernels sum to exactly one. With a uniformly
// cleared Z=0 source the two outputs are (1,1), also exact in SNORM.
// Require a normal screen quad even for repeat sampling. Its input
// position has already been checked separately by fullPicture.
inline bool shadowUV(const uint8_t* bytes, uint32_t size) {
  if (!bytes || size != 4 * 16) return false;
  for (unsigned i = 0; i < 4; ++i) {
    uint32_t uv[2];
    std::memcpy(uv, bytes + i * 16 + 8, sizeof(uv));
    for (auto word : uv)
      if ((__builtin_bswap32(word) & 0x7fffffffu) > 0x40000000u) return false;
  }
  return true;
}

struct ResolveRegion {
  uint32_t width, height, outWidth, outHeight;
  int32_t left, top, right, bottom;
  uint32_t x, y;
  constexpr bool sceneDepth(uint32_t flags) const {
    return flags == 0x14 && width == 960 && height == 540 && outWidth == width &&
           outHeight == height && !left && !top && !x && !y && right == 960 && bottom == 540;
  }
  constexpr bool shadowDepth(uint32_t flags) const {
    return flags == 4 && shadowSize(width, height) && outWidth == width &&
           outHeight == height && !left && !top && !x && !y && right == int32_t(width) && bottom == int32_t(height);
  }
  constexpr bool exchange(uint32_t flags, bool r32 = false, bool rgba = false, bool moments = false) const {
    const bool lazy = (compositeTarget(width, height) && (width == 1280 || rgba)) || (width == 512 && height == 512) ||
                      (moments && width == 1024 && height == 1024) ||
                      (r32 && BrightnessTarget::valid(width, height)) ||
                      SmallPass::candidate(width, height, r32, rgba);
    return ((flags & 0x100) || lazy) && !left && !top && !x && !y && width && height &&
           width == outWidth && height == outHeight &&
           right == int32_t(width) && bottom == int32_t(height);
  }
};

// Predict only whether the extra color export is worthwhile. Every
// resolve must independently prove a full copy on the current objects.
struct FocusHistory {
  uint64_t next = UINT64_MAX;
  bool failed = false;
  bool wanted(uint64_t frame) const { return !failed && frame == next; }
  void restored(uint64_t frame) { next = frame + 1; }

  static constexpr bool eligible(const ResolveRegion& area, uint32_t flags, bool rgba) {
    return !flags && rgba && area.width == 1280 && area.height == 720 && area.exchange(flags);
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

  // A read of this exact destination can borrow the pending image.
  // Do not consume the snapshot. Other readers still need the original
  // resolve, including after rotation or a partial overwrite.
  Surface* sample(const Surface* dest, const Surface* attachment) const {
    return dest && dest == output && source != attachment ? source : nullptr;
  }

  bool rotate(Surface* depth, Surface* spare, bool fullDepthClear, bool fullStencilClear = false) const {
    return fullDepthClear && depth && depth == source && spare && depth != spare &&
           (fullStencilClear || (!depth->stencilUsed && !spare->stencilUsed));
  }
};

// A third set of upload/command storage lets the worker build N while the
// queue is executing N-2. Before handing N+1 to the guest, N-1's required
// readback must be visible. All three command/upload slots are independent.
struct FramePipeline {
  static constexpr uint32_t slots = 3;
  uint32_t current;
  constexpr uint32_t oldest() const { return (current + 1) % slots; }
  constexpr uint32_t previous() const { return (current + 2) % slots; }
  static constexpr bool releaseProducer(bool worker, bool realFrame, bool pendingReadback) {
    return worker && realFrame && !pendingReadback;
  }
  // The source frame has no read debt. Queue its 15-image chain before
  // blocking on the older slot, so the following Swap can see its fence
  // earlier. Slot reuse and the previous-frame delivery point stay fixed.
  static constexpr bool startPyramid(bool normalSwap, bool sync, bool complete,
                                     bool previousDue, bool oldestDue) {
    return normalSwap && sync && complete && !previousDue && !oldestDue;
  }
  // On a brightness restart, the first N-1 fence is on the critical
  // path. Start encoding an immutable prefix on the render thread while
  // the worker finishes the frame. Never issue a second queue submission.
  static constexpr bool earlyCopies(bool complete, bool previousPyramid, unsigned copies) {
    return complete && !previousPyramid && copies >= 24;
  }
  static constexpr bool sceneCopies(bool gameplay, bool hasReads, unsigned copies) {
    return gameplay && !hasReads && copies >= 64;
  }
  static constexpr bool overlapScene(bool normal, bool sync, bool debt, bool encoded) {
    return normal && sync && !debt && encoded;
  }
  static constexpr bool resumePyramid(bool overlap, unsigned previousCut, bool olderPyramid) {
    return overlap && previousCut == 15 && !olderPyramid;
  }
  static constexpr bool overlapSubmit(bool normalSwap, bool sync, bool previousDue, bool oldestDue) {
    return normalSwap && sync && previousDue && !oldestDue;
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

// Copy only the pixels of a complete linear, byte-order-neutral R8 image.
// The upload itself is the snapshot. Preserve padding in guest memory.
struct LinearPlane {
  static constexpr bool fits(unsigned width, unsigned height, unsigned pitch, uint64_t bytes) {
    return width && height && pitch >= width && uint64_t(height - 1) * pitch + width <= bytes;
  }
  static void copy(uint8_t* dst, const uint8_t* src, unsigned width, unsigned height, unsigned pitch) {
    if (width == pitch) {
      std::memcpy(dst, src, uint64_t(width) * height);
      return;
    }
    for (unsigned y = 0; y < height; ++y)
      std::memcpy(dst + uint64_t(y) * width, src + uint64_t(y) * pitch, width);
  }
};

// Single-level R8 uploads with an RRR1 view. Only the caller that
// retires a fenced slot can put an image here. There is no guest key
// or content reuse. Every hit still copies all rows to the image.
template <typename Image>
class IdlePlanes {
 public:
  static constexpr bool eligible(unsigned w, unsigned h, unsigned levels, unsigned swizzle) {
    return levels == 1 && swizzle == 0xa00 && w && h && w <= 1024 && h <= 1024 && w*h <= (128u << 10);
  }

  void expire(uint64_t now) {
    for (auto& slot : slots_)
      if (slot.image && now - slot.frame > 90) slot.image.reset();
  }

  void retire(std::unique_ptr<Image> image, uint64_t now) {
    for (auto& slot : slots_) {
      if (slot.image) continue;
      slot = {std::move(image), now};
      return;
    }
  }

  std::unique_ptr<Image> take(unsigned width, unsigned height) {
    for (auto& slot : slots_)
      if (slot.image && slot.image->width == width && slot.image->height == height)
        return std::move(slot.image);
    return {};
  }

 private:
  struct Slot {
    std::unique_ptr<Image> image;
    uint64_t frame;
  };
  std::array<Slot, 3> slots_{};
};

// The worker stamps all writes in increasing order. A group can prove a
// range clean, but a later write can belong to an unrelated page at either
// end. Keep the exact per-page test for all potentially dirty ranges.
class ShadowGroups {
 public:
  static constexpr uint32_t pages = (512u << 20) >> 12;

  void note(uint32_t first, uint32_t last, uint64_t stamp) {
    for (uint32_t i = first >> shift; i <= (last >> shift); ++i) latest_[i] = stamp;
  }

  bool unchanged(const uint64_t* page, uint32_t first, uint32_t last, uint64_t stamp) const {
    if (last - first >= 4) {
      uint32_t i = first >> shift;
      const auto end = last >> shift;
      while (latest_[i] <= stamp) {
        if (i == end) return true;
        ++i;
      }
    }
    for (uint32_t i = first; i <= last; ++i)
      if (page[i] > stamp) return false;
    return true;
  }

 private:
  static constexpr unsigned shift = 4;
  std::array<uint64_t, (pages >> shift)> latest_{};
};

// Guest vertex/index buffers occupy 512 MiB. A bit covers a 256-byte
// region. False positives leave a copy in draw order. Overlaps must NEVER
// move before the earlier read, even if that read required no upload.
template <unsigned shift>
class FrameBlocks {
  static_assert(shift >= 8 && shift <= 18);
  // Vertex buffers span many words. Tag each one separately so the
  // first write can replace stale bits without clearing its neighbours.
  // The much smaller page map still clears a group at a time.
  static constexpr uint32_t wordsPerGroup = shift == 8 ? 1 : 32;
  static constexpr uint32_t wordCount = (512u << 20) >> (shift + 6);
  using Stamp = std::conditional_t<shift == 8, uint16_t, uint32_t>;
  std::array<uint64_t, wordCount> words_{};
  std::array<Stamp, wordCount / wordsPerGroup> stamps_{};
  Stamp epoch_ = 0;

  bool markWord(uint32_t i, uint64_t mask) {
    auto& stamp = stamps_[i / wordsPerGroup];
    if (stamp != epoch_) {
      stamp = epoch_;
      if constexpr (wordsPerGroup > 1)
        std::fill_n(&words_[i / wordsPerGroup * wordsPerGroup], wordsPerGroup, 0);
      words_[i] = mask;
      return false;
    }
    const uint64_t old = words_[i];
    words_[i] = old | mask;
    return (old & mask) != 0;
  }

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
    const uint32_t firstWord = begin >> 6, lastWord = last >> 6;
    const uint64_t left = ~uint64_t(0) << (begin & 63);
    const uint64_t right = ~uint64_t(0) >> (63 - (last & 63));
    if (firstWord == lastWord) return markWord(firstWord, left & right);

    bool overlap = markWord(firstWord, left);
    // Keep registering the entire read even after finding an overlap.
    for (uint32_t i = firstWord + 1; i < lastWord; ++i)
      overlap |= markWord(i, ~uint64_t(0));
    overlap |= markWord(lastWord, right);
    return overlap;
  }
};
using FrameReads = FrameBlocks<8>;
// 16 KiB in total. Filter negative searches before the exact byte check.
using LatePages = FrameBlocks<12>;

// One guest ring can serve both byte-indexed joint palettes and unrestricted
// fetches. A comparison of the first 256 joints proves nothing about the
// suffix. On expansion, page writes since the last full upload must still
// force a copy, even if the current shadow happens to match the guest.
struct LateBaseline {
  uint64_t whole = 0;
  uint64_t palette = 0;

  constexpr uint64_t previous(bool paletteOnly) const {
    return paletteOnly ? palette : whole;
  }
  constexpr void record(bool paletteOnly, uint64_t stamp) {
    palette = stamp;
    if (!paletteOnly || !stamp) whole = stamp;
  }
};

// The worker waits for this Swap. Two views of a ring see one final
// snapshot. Keep the original command position for any uncovered edge.
// A hole in the middle or an intervening write retains the full copy.
struct LateSpan {
  uint32_t address, size;
  template<class Unchanged>
  bool trim(uint32_t base, uint32_t bytes, uint64_t recorded, Unchanged unchanged) {
    const auto end = address + size, limit = base + bytes;
    const auto lo = std::max(address, base), hi = std::min(end, limit);
    if (lo >= hi || (lo != address && hi != end) || !unchanged(lo, hi - lo, recorded))
      return false;
    if (lo == address) address = hi;
    size -= hi - lo;
    return true;
  }
};
}  // namespace ng2::nx
