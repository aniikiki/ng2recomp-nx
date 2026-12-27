#pragma once

#include "instance_placement.h"

#if defined(__aarch64__)
namespace ng2::nx::instances {
// Lifetime is one invocation of the TU3 placement loop. The animation
// update, double-buffer selection and guest work queue remain untouched.
class Batch {
  Placements cache;
  Camera camera;
  Pose poses[maxPoses];
  Vec bounds[maxParts];
  Result result;
  uint8_t* object;
  uint8_t view[64];
  uint32_t count, parts, slots, buffer;
  bool ready = false;
  struct Output {
    uint8_t* part;
    uint8_t* counter;
    uint32_t cursor, used;
  } output[maxParts];

  bool prepare(uint8_t* base, uint8_t* obj, const uint8_t* planes, uint32_t poseCount) {
    count = BigWord(obj + 4);
    parts = BigWord(obj + 80);
    slots = poseCount;
    buffer = BigWord(obj + 2852);
    if (count < 3 || count > 65536 || !parts || parts > maxParts || !slots || slots > maxPoses ||
        slots > count || buffer > 1)
      return false;
    object = obj;
    std::memcpy(view, obj + 3104, sizeof(view));
    if (!camera.prepare(view, planes)) return false;
    for (unsigned j = 0; j < parts; ++j) {
      bounds[j] = BigFloats(obj + 2864 + 16 * j);
      if (!bounded(bounds[j], 8) || bounds[j][3] < 0) return false;
    }
    const auto table = BigWord(obj + 2844 + 4 * buffer);
    if (table < 0x10000 || table > UINT32_MAX - 40 * slots) return false;
    for (unsigned i = 0; i < slots; ++i) {
      auto data = BigWord(base + table + 40 * i);
      if (data < 0x10000 || data > UINT32_MAX - 64 * parts ||
          !poses[i].prepare(base + data, parts, bounds))
        return false;
    }
    return true;
  }

  // Preflight the entire group. Keep TU3's cursor and triple-buffered
  // counter in guest memory. Overflow, unaligned physical stores, and
  // partial groups always take the original path before any mutation.
  bool outputs() {
    for (unsigned j = 0; j < parts; ++j) {
      if (!checking && !(result.mask & (1u << j))) continue;
      auto* part = object + 84 + 184 * j;
      const auto ring = BigWord(part + 124);
      if (ring >= 3) return false;
      auto* counter = part + 112 + 4 * ring;
      const auto used = BigWord(counter), capacity = BigWord(part + 180);
      const auto cursor = BigWord(part);
      if (used >= capacity || capacity > INT32_MAX || cursor < 0x10000 || cursor > UINT32_MAX - 48 ||
          (cursor & 15))
        return false;
      output[j] = {part, counter, cursor, used};
    }
    return true;
  }

#ifdef NG2_NX_SMOKE
  bool checking = false;
  bool pending = false;
  Result::Path path;
#else
  static constexpr bool checking = false;
#endif

 public:
  // Slot zero uses the complete original loop. TU3's 82342F30 reserves
  // 192 bytes, then 837F11C8 stores planes at SP-464+160. Read them
  // before the next guest call. Both routines are pinned at codegen.
  void begin(uint8_t* base, uint32_t address, uint32_t sp, uint32_t poseCount) {
#ifdef NG2_NX_SMOKE
    checking = CompareNative();
#endif
    ready = !(address & 15) && !(sp & 15) && sp >= 0x10400 &&
            prepare(base, base + address, base + sp - 192 - 464 + 160, poseCount);
    if (ready) cache.acquire(base, count);
  }

  template <class Original>
  bool placement(uint8_t* base, uint32_t index, uint32_t sp, Original original) {
    if (!ready || !index || index >= count - 1) {
      original();
      return false;
    }
    const auto addr = (BigWord(base + sp + 524) + 48u * index) & ~15u;
    const auto* input = base + addr;
    auto* matrix = base + sp + 240;
    const auto* cached = addr <= UINT32_MAX - 32 ? cache.find(index, input) : nullptr;
#ifdef NG2_NX_SMOKE
    if (checking) {
      original();
      if (cached) {
        static thread_local uint64_t same;
        Compared("group-placement", same, !std::memcmp(cached, matrix, 64));
      } else if (addr <= UINT32_MAX - 32) {
        cache.save(index, input, matrix);
      }
      return emit(base, index, matrix);
    }
#endif
    if (cached) {
      if (emit(base, index, cached)) return true;
      original();
      return false;
    }
    original();
    if (addr <= UINT32_MAX - 32) cache.save(index, input, matrix);
    return emit(base, index, matrix);
  }

  bool emit(uint8_t* base, uint32_t index, const uint8_t* parent) {
    // Always finish with the guest path to produce the caller's final
    // volatile registers, matrix scratch, FP mode and loop counters.
    if (!ready || !index || index >= count - 1) return false;
    if (BigWord(object + 2852) != buffer || BigWord(object + 4) != count ||
        BigWord(object + 80) != parts || std::memcmp(view, object + 3104, sizeof(view))) {
      ready = false;
      return false;
    }
    auto decision = result.classify(camera, Matrix::load(parent), poses[index % slots], bounds, parts);
    if (decision == Result::Path::Original || !outputs()) return false;
#ifdef NG2_NX_SMOKE
    if (checking) {
      path = decision;
      pending = true;
      return false;
    }
#endif
    for (uint32_t bits = result.mask; bits; bits &= bits - 1) {
      unsigned j = __builtin_ctz(bits);
      auto& out = output[j];
      std::memcpy(base + out.cursor, result.rows[j], 48);
      PutBigWord(out.part, out.cursor + 48);
      PutBigWord(out.counter, out.used + 1);
    }
    return true;
  }

  void check([[maybe_unused]] const uint8_t* base) {
#ifdef NG2_NX_SMOKE
    if (!pending) return;
    pending = false;
    bool match = true;
    for (unsigned j = 0; j < parts; ++j) {
      auto& out = output[j];
      const unsigned visible = (result.mask >> j) & 1;
      match &=
          BigWord(out.part) == out.cursor + 48 * visible && BigWord(out.counter) == out.used + visible;
      if (visible) match &= !std::memcmp(base + out.cursor, result.rows[j], 48);
    }
    static thread_local uint64_t counts[4]{};
    Compared(path == Result::Path::Outside  ? "group-reject"
             : path == Result::Path::Inside ? "group-inside"
                                            : "group-mixed",
             counts[unsigned(path)], match);
#endif
  }
};
}  // namespace ng2::nx::instances
#endif
