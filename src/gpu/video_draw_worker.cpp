// ng2 - Ninja Gaiden II static recompilation
//
// Draw-recording worker thread and Direct3D hook dispatchers (split from
// src/gpu/video.cpp).

#include "gpu/video.h"
#include "gpu/video_internal.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(__linux__)
#include <pthread.h>
#endif
#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#elif defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#include <rex/graphics/xenos.h>
#include <rex/logging.h>
#include <rex/runtime.h>
#include <rex/system/xmemory.h>
#include <rex/types.h>

#include "gpu/guest.h"
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
#include "packaging/switch/diagnostics.h"
#include "packaging/switch/replay_trace.h"
#include "packaging/switch/frame_checks.h"
#include "packaging/switch/native.h"
#include "packaging/switch/native_bank.h"
#include "packaging/switch/rest_actors.h"
#include "packaging/switch/register_blocks.h"
#include "packaging/switch/draw_batch.h"
#endif
#ifdef NG2_NX_SMOKE
#include "packaging/switch/host/cpu_trace.h"
#endif
#include "high_fps/high_fps.h"
#include "high_fps/state_bridge.h"

namespace xenos = rex::graphics::xenos;

namespace ng2::video {

using namespace ng2::video::detail;

// The draw worker (NG2_DRAW_WORKER=1) ----------------------------------------
//
// The game's render thread only records each Direct3D call: the device's
// 64-byte blocks that changed since the call before (the window 0x480-0x3200
// the drawing reads), the call's arguments, and what it points to that the
// game reuses at once (Clear's and Resolve's rects, the immediate-mode
// vertices). A worker replays the records with the same code (Run*) against
// a mirror of the device in guest memory, so the drawing reads the device as
// before. Guest memory the drawing reads (vertex and index buffers, textures,
// shaders, declarations) is read on the worker, later: the GPU steps
// (native_gpu.cpp) wait for the worker to pass the calls before them, so a
// fence the game waits on to reuse memory passes only once it was drawn, and
// the game is held at most one frame ahead (at Swap). Shader creation drains
// the worker and runs at the call. Edge of Time
// Recompiled's render thread did the same.

namespace {

constexpr uint32_t kWindowBegin = 0x480, kWindowEnd = 0x3200, kBlock = 64;
// The mirror: the device window, Swap's fields (the front buffer's format at
// +0x3518, the gamma table at +0x3A8C, 1536 bytes), then Resolve's rect,
// point and clear color.
constexpr uint32_t kFrontFormat = 0x3518, kGamma = 0x3A8C, kGammaBytes = 1536;
constexpr uint32_t kMirrorRect = 0x4100, kMirrorPoint = 0x4110, kMirrorColor = 0x4120;
// Copies of objects the device points to, which the game may change or free
// right after the call (on the console D3D copies them into the command
// buffer at the call): the index buffer's header, the vertex declaration, a
// resolve's or Swap's texture header. The mirror's pointer is set to the copy.
constexpr uint32_t kIndexBufferField = 0x308C, kDeclarationField = 0x2E24;
constexpr uint32_t kMirrorIndexBuffer = 0x4140, kIndexBufferBytes = 32;
constexpr uint32_t kMirrorTexture = 0x4180, kTextureBytes = 64;
constexpr uint32_t kMirrorDeclaration = 0x4200, kDeclarationMax = 52 + 64 * 12;
// The 4 render targets' and the depth surface's objects (their fields at +0
// to +40), the same way.
constexpr uint32_t kSurfaceFields = 0x3090, kSurfaceCount = 5, kSurfaceBytes = 48;
constexpr uint32_t kMirrorSurfaces = 0x4600;
constexpr uint32_t kMirrorSize = 0x4800;
// Immediate-mode data (HUD-sized): segmented guest physical staging pools (two
// halves toggled at Swap) that grow on demand so large immediate-mode draws
// (> 2 MB) are never dropped and same-frame draws never wrap over each other.
constexpr uint32_t kInitialStagingChunk = 2u << 20;

struct StagingChunk {
  uint32_t address = 0;
  uint32_t capacity = 0;
  uint32_t used = 0;
  uint32_t idleSwaps = 0;
};

enum class Rec : uint32_t { kDraw, kInline, kClear, kResolve, kSwap, kUiImagesUnder, kLogicFrame,
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
                            kTextureChecks,
#endif
};
struct RecHeader {
  Rec type;
  uint32_t bytes;  // the whole record, this header and the delta included
};
struct DrawArgs {
  uint32_t primitive, start, count, indexed, startIndex;
};
// After the args of draws: the index buffer header (indexed draws), then the
// declaration (its size first, 0: none).
struct InlineArgs {
  uint32_t primitive, baseVertex, vertexCount, count, indexed, wide, stride, vertexBytes,
      indexBytes;
};
struct ClearArgs {
  uint32_t count, flags, color, stencil;
  float z;
  int32_t rects[kMaxClearRects][4];
};
struct ResolveArgs {
  uint32_t flags, texture, hasRect, hasPoint, hasColor, clearStencil;
  float clearZ;
  uint8_t rect[16], point[8], color[16], textureHeader[kTextureBytes];
};
struct SwapArgs {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  nx::RestActors actors;
#endif
  uint32_t frontBuffer;
  uint8_t isFirstPass;
  uint8_t advanceLogicFrame;
  uint8_t keepAlive;
  uint8_t format[4];
  uint8_t gamma[kGammaBytes];
  uint8_t frontHeader[kTextureBytes];
};

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
using RecordBuffer = nx::DrawBatch;
#else
using RecordBuffer = std::vector<uint8_t>;
#endif

struct DrawWorker {
  std::mutex mutex;
  std::condition_variable work_cv, done_cv;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  nx::DrawMailbox queue;
  // The hint can be stale. Correctness still uses waiting under mutex.
  std::atomic<bool> idle{true};
#else
  RecordBuffer queue;  // (mutex) records not yet taken
#endif
  bool waiting = false;        // (mutex) the worker sleeps for work
  bool stop = false;           // (mutex)
  std::thread thread;
  std::atomic<bool> started{false};
  // Records queued / replayed; Swaps queued / replayed.
  std::atomic<uint64_t> queued{0}, done{0};
  std::atomic<uint64_t> swapsQueued{0}, swapsDone{0};
  // The lowest record count a waiter waits for (~0: none): the worker wakes
  // waiters only once it gets there, not at every record.
  std::atomic<uint64_t> wakeAt{~0ull};
  uint64_t lastSwapRecord = 0;  // (producer) the last Swap's record count
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  nx::SwapProgress progress{};  // protected by mutex, only with perf.flag
  uint64_t consumedSwap = 0;  // (mutex) guest reads complete, replay may still be waiting on the GPU
#endif

  // The game's render thread's side.
  std::mutex producer;
  size_t recordStart = 0;  // offset in localQueue, valid across reallocations
  RecordBuffer localQueue;  // batched records awaiting flush to queue
  uint64_t localCount = 0;          // number of records in localQueue
  // Dirty 64B-block masks (MSB-first, from sub_83767A10) for 0x780..0x2780.
  std::atomic<uint64_t> dirtyVsConsts{~0ull};
  std::atomic<uint64_t> dirtyPsConsts{~0ull};
  std::atomic<bool> dirtyConstsFull{true};
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  alignas(64)
#endif
  uint8_t shadow[kWindowEnd] = {};
  uint32_t device = 0;
  bool surfaceValid = false;
  uint8_t surfaceShadowPresent = 0;
  uint8_t surfaceShadow[kSurfaceCount][kSurfaceBytes] = {};
  bool ibValid = false, ibPresent = false;
  uint8_t ibShadow[kIndexBufferBytes] = {};
  bool declValid = false;
  uint32_t declBytes = 0;
  uint8_t declShadow[kDeclarationMax] = {};
  std::vector<BoneSpan> boneSpans;
  uint32_t lastBoneWord0 = 0, lastBoneWord1 = 0;
  // An immediate-mode draw: its record (the device as at its call) waits for
  // its data, which the game writes after the call.
  struct {
    bool pending = false;
    RecordBuffer record;
    uint32_t vertexData = 0, vertexBytes = 0, indexData = 0, indexBytes = 0;
    std::thread::id thread;  // the one writing its data
  } inl;
  bool failed = false;  // (producer) no guest memory: the calls run at once
  bool producerActive = false;  // (producer) true while recording into DrawWorker

  // The worker's side: guest memory for the mirror and dynamic staging pools.
  uint32_t mirror = 0;
  std::vector<StagingChunk> stagingHalves[2];
  uint32_t stagingHalf = 0;
  size_t stagingChunkIdx = 0;
  int64_t passStartNs = 0;
  std::atomic<int64_t> avgSwapWorkNs{0};
  std::vector<ReplayBoneSpan> replayBoneSpans;

};
// Never destroyed: an exit without DestroyHostDevice leaves the thread running
// on it.
DrawWorker& g_worker = *new DrawWorker;

// TU3 also reuses non-bone streams as soon as Swap returns. On Switch the
// worker must finish reading those streams before the next pass starts.
// A guest-safe Swap can signal this earlier than completion of replay.
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
constexpr bool kFinishCurrentSwap = true;
#else
constexpr bool kFinishCurrentSwap = false;
#endif

bool DrawWorkerEnabled() {
  static const int overrideMode = [] {
    const char* v = std::getenv("NG2_DRAW_WORKER");
    if (!v || !v[0]) {
      return -1;
    }
    return v[0] == '1' ? 1 : 0;
  }();
  if (overrideMode >= 0) {
    return overrideMode != 0;
  }
  return kFinishCurrentSwap || ng2::high_fps::Enabled();
}

uint32_t AllocGuest(uint32_t size) {
  auto* heap = rex::Runtime::instance()->memory()->LookupHeapByType(true, 4096);
  uint32_t address = 0;
  if (!heap || !heap->Alloc(size, 4096,
                            rex::memory::kMemoryAllocationReserve |
                                rex::memory::kMemoryAllocationCommit,
                            rex::memory::kMemoryProtectRead | rex::memory::kMemoryProtectWrite,
                            true, &address)) {
    return 0;
  }
  return address;
}

void FreeGuest(uint32_t address) {
  if (!address) {
    return;
  }
  auto* heap = rex::Runtime::instance()->memory()->LookupHeapByType(true, 4096);
  if (heap) {
    heap->Release(address);
  }
}

void TrimExtraStagingHalf(std::vector<StagingChunk>& chunks) {
  while (chunks.size() > 1) {
    FreeGuest(chunks.back().address);
    chunks.pop_back();
  }
  if (!chunks.empty()) {
    chunks[0].used = 0;
    chunks[0].idleSwaps = 0;
  }
}

inline void Put(const void* data, size_t bytes) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  g_worker.localQueue.append(data, bytes);
#else
  if (!bytes) return;
  auto& r = g_worker.localQueue;
  const auto* src = static_cast<const uint8_t*>(data);
  r.insert(r.end(), src, src + bytes);
#endif
}
template <class T>
void Put(const T& value) {
  Put(&value, sizeof(value));
}

inline bool BlockEqual64(const uint8_t* a, const uint8_t* b) {
#if defined(__AVX2__)
  const __m256i x0 = _mm256_xor_si256(
      _mm256_loadu_si256(reinterpret_cast<const __m256i*>(a)),
      _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b)));
  const __m256i x1 = _mm256_xor_si256(
      _mm256_loadu_si256(reinterpret_cast<const __m256i*>(a + 32)),
      _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b + 32)));
  return _mm256_testz_si256(_mm256_or_si256(x0, x1), _mm256_or_si256(x0, x1)) != 0;
#elif defined(__aarch64__) && defined(__ARM_NEON)
  auto diff = [&](size_t off) { return veorq_u8(vld1q_u8(a + off), vld1q_u8(b + off)); };
  auto lo = vorrq_u8(diff(0), diff(16));
  auto hi = vorrq_u8(diff(32), diff(48));
  return vmaxvq_u32(vreinterpretq_u32_u8(vorrq_u8(lo, hi))) == 0;
#else
  uint64_t diff = 0;
  for (uint32_t i = 0; i < 8; i++) {
    uint64_t va, vb;
    std::memcpy(&va, a + i * 8, 8);
    std::memcpy(&vb, b + i * 8, 8);
    diff |= (va ^ vb);
  }
  return diff == 0;
#endif
}

// Starts a record: its header, then the device's changed blocks.
void BeginRecord(Rec type, uint32_t device, uint32_t fetchBlocks = ~0u) {
  auto& w = g_worker;
  w.recordStart = w.localQueue.size();
  struct Start { RecHeader header; uint32_t blocks; };
  static_assert(sizeof(Start) == sizeof(RecHeader) + 4);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  // The three disjoint windows each visit every block at most once.
  // Keep a stable cursor across the whole delta, including a full reset.
  constexpr size_t blockBytes = sizeof(uint32_t) + kBlock;
  constexpr size_t maxBlocks = (kWindowEnd - kWindowBegin) / kBlock;
  static_assert((kWindowEnd - kWindowBegin) % kBlock == 0);
  auto* record = w.localQueue.prepare(sizeof(Start) + maxBlocks * blockBytes);
  auto* cursor = record + sizeof(Start);
  auto packetSlot = [&] {
    auto* packet = cursor;
    cursor += blockBytes;
    return packet;
  };
#else
  Put(Start{{type, 0}, 0});
#endif
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  bool fullConsts = nx::consumeDirty(w.dirtyConstsFull);
#else
  bool fullConsts = w.dirtyConstsFull.exchange(false, std::memory_order_relaxed);
#endif
  const bool reset = device != w.device;
  if (reset) {
    w.device = device;
    w.surfaceValid = false;
    w.ibValid = false;
    w.declValid = false;
    fullConsts = true;
  }
  static const bool forceFullScan = [] {
    const char* v = std::getenv("NG2_FULL_RECORD_SCAN");
    return v && v[0] == '1';
  }();
  if (forceFullScan) {
    fullConsts = true;
  }
  uint32_t count = 0;
  const uint8_t* dev = guest::Virtual(device);
  auto storeBlock = [&](uint32_t off) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    auto* packet = packetSlot();
    std::memcpy(packet, &off, sizeof(off));
    std::memcpy(packet + sizeof(off), dev + off, kBlock);
    std::memcpy(w.shadow + off, packet + sizeof(off), kBlock);
#else
    std::memcpy(w.shadow + off, dev + off, kBlock);
    Put(off);
    Put(w.shadow + off, kBlock);
#endif
    count++;
  };
  auto checkBlock = [&](uint32_t off) {
#if (defined(__SWITCH__) || defined(NG2_NX_SMOKE)) && defined(__aarch64__)
    // Each changed block used to be fetched a second time for the queue.
    // Publish exactly the four vectors compared, even on a device reset.
    const auto* p = dev + off;
    auto* q = w.shadow + off;
    const auto a = vld1q_u8(p), b = vld1q_u8(p + 16);
    const auto c = vld1q_u8(p + 32), d = vld1q_u8(p + 48);
    uint32_t tag = off;
    if (!reset) {
      auto da = veorq_u8(a, vld1q_u8(q)), db = veorq_u8(b, vld1q_u8(q + 16));
      auto dc = veorq_u8(c, vld1q_u8(q + 32)), dd = veorq_u8(d, vld1q_u8(q + 48));
      auto lo = vorrq_u8(da, db), hi = vorrq_u8(dc, dd);
      if (!vmaxvq_u32(vreinterpretq_u32_u8(vorrq_u8(lo, hi)))) return;
      // Keep the full snapshot for the guest mirror. The unused high
      // half of the offset specifies the live rows for native uniforms.
      if (off - 0x780u < 0x1e00u && !fullConsts)
        tag |= nx::changedRows(da, db, dc, dd) << 16;
    }
    auto* packet = packetSlot();
    std::memcpy(packet, &tag, sizeof(tag));
    auto write = [&](uint8_t* dst) {
      vst1q_u8(dst, a);
      vst1q_u8(dst + 16, b);
      vst1q_u8(dst + 32, c);
      vst1q_u8(dst + 48, d);
    };
    write(packet + sizeof(off));
    write(q);
    ++count;
#else
    if (reset || !BlockEqual64(dev + off, w.shadow + off)) storeBlock(off);
#endif
  };

  constexpr uint32_t kVsConstsBegin = 0x780;
  constexpr uint32_t kPsConstsBegin = 0x1780;
  constexpr uint32_t kConstsEnd = 0x2780;

  // 1. Fetch constants (0x480..0x780, 12 blocks).
  // Only ordinary draws consume the pre-clear mask. An inline, clear,
  // resolve or device transition must resynchronize the entire bank.
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  // Both inline entry points end in Draw() and read the same register
  // ranges. Only kDraw has a pre-clear fetch mask. The inline payload
  // replaces slot 95 later, after all 12 fetch blocks have been synced.
  const bool draw = (type == Rec::kDraw || type == Rec::kInline) && !fullConsts && nx::NativeEnabled();
  static_assert((kVsConstsBegin - kWindowBegin) / kBlock == 12);
  if (draw && type == Rec::kDraw && fetchBlocks < 0x1000u) {
    // The last two blocks also hold dynamic and bone streams.
    fetchBlocks |= 0xc00u;
    for (auto bits = fetchBlocks; bits; bits &= bits - 1)
      checkBlock(kWindowBegin + __builtin_ctz(bits) * kBlock);
#ifdef NG2_NX_SMOKE
    if (ng2::nx::CompareNative()) {
      static thread_local uint64_t checked = 0;
      ng2::nx::Compared("fetch", checked,
          std::memcmp(dev + kWindowBegin, w.shadow + kWindowBegin, kVsConstsBegin - kWindowBegin) == 0);
    }
#endif
  } else
#endif
  {
    for (uint32_t off = kWindowBegin; off < kVsConstsBegin; off += kBlock) checkBlock(off);
  }

  // 2. Float constants (0x780..0x2780, 128 blocks): only check blocks marked
  //    dirty by D3D's sub_83767A10 unless a full sync was requested.
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  uint64_t vsMask = nx::consumeDirty(w.dirtyVsConsts);
#else
  uint64_t vsMask = w.dirtyVsConsts.exchange(0, std::memory_order_relaxed);
#endif
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  uint64_t psMask = nx::consumeDirty(w.dirtyPsConsts);
#else
  uint64_t psMask = w.dirtyPsConsts.exchange(0, std::memory_order_relaxed);
#endif
  if (fullConsts) {
    for (uint32_t off = kVsConstsBegin; off < kConstsEnd; off += kBlock) {
      checkBlock(off);
    }
  } else {
    while (vsMask) {
      uint32_t bit = uint32_t(__builtin_clzll(vsMask));
      checkBlock(kVsConstsBegin + bit * kBlock);
      vsMask &= ~(1ull << (63u - bit));
    }
    while (psMask) {
      uint32_t bit = uint32_t(__builtin_clzll(psMask));
      checkBlock(kPsConstsBegin + bit * kBlock);
      psMask &= ~(1ull << (63u - bit));
    }
  }

  // 3. Booleans, registers and shader objects (0x2780..0x3200, 42 blocks).
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (draw) {
    // Device state only. Draw resource pointers are overwritten with
    // mirror addresses in Replay before RunDraw can observe them.
    static_assert(kBlock == 64);
    auto group = [&](uint32_t off) {
      auto mask = nx::changedRegisters(dev + off, w.shadow + off);
      for (; mask; mask &= mask - 1) storeBlock(off + __builtin_ctz(mask) * kBlock);
#ifdef NG2_NX_SMOKE
      if (nx::CompareNative()) {
        static thread_local uint64_t checks[2]{};
        const bool inl = type == Rec::kInline;
        nx::Compared(inl ? "inline-blocks" : "register-blocks", checks[inl],
                     !std::memcmp(dev + off, w.shadow + off, 4 * kBlock));
      }
#endif
    };
    nx::changedDrawRegisters(dev, w.shadow, storeBlock);
    static_assert(kIndexBufferField + 4 <= nx::drawInputs &&
                  kSurfaceFields + kSurfaceCount * 4 <= nx::drawInputs &&
                  nx::drawInputs + 4 * kBlock == 0x31c0);
    group(nx::drawInputs);
#ifdef NG2_NX_SMOKE
    if (nx::CompareNative()) {
      // Check the actual consumers independently of the SIMD load extents.
      static thread_local uint64_t checks[2]{};
      const bool inl = type == Rec::kInline;
      auto same = [&](unsigned off, unsigned size) {
        return !std::memcmp(dev + off, w.shadow + off, size);
      };
      nx::Compared(inl ? "inline-state" : "draw-state", checks[inl],
                   same(0x2780, 32) && same(0x28cc, 21 * 4) && same(0x2934, 12 * 4) &&
                   same(0x2964 + 19 * 4, 4) && same(0x29b8, 3 * 4) && same(0x2a50, 4 * 4) &&
                   same(11848, 4) && same(0x30e8, 96) && same(12668, 16) && same(0x318c, 8));
    }
#endif
  } else
#endif
  {
    for (uint32_t off = kConstsEnd; off < kWindowEnd; off += kBlock) checkBlock(off);
  }

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  const Start start{{type, 0}, count};
  std::memcpy(record, &start, sizeof(start));
  w.localQueue.commit(cursor - record);
#else
  std::memcpy(w.localQueue.data() + w.recordStart + sizeof(RecHeader), &count, 4);
#endif
}

// The surfaces' objects, after the delta of draws, clears and resolves.
// Encodes a 5-bit present mask, a 5-bit changed mask, and only changed
// surface headers (PointAt still runs for every active slot on Replay).
void PutSurfaces(uint32_t device) {
  auto& w = g_worker;
  uint8_t presentMask = 0;
  uint8_t changedMask = 0;
  const auto& addressSpace = guest::GetBases();
#if (defined(__SWITCH__) || defined(NG2_NX_SMOKE)) && defined(__aarch64__)
#ifdef NG2_NX_SMOKE
  uint8_t expectedPresent = 0, expectedChanged = 0;
  uint8_t expected[kSurfaceCount][kSurfaceBytes];
  if (nx::CompareNative()) {
    for (uint32_t i = 0; i < kSurfaceCount; ++i) {
      const auto surface = guest::Load32(device + kSurfaceFields + i * 4);
      if (!surface) continue;
      expectedPresent |= uint8_t(1u << i);
      std::memcpy(expected[i], guest::Virtual(surface), kSurfaceBytes);
      if (!w.surfaceValid || !(w.surfaceShadowPresent & (1u << i)) ||
          std::memcmp(expected[i], w.surfaceShadow[i], kSurfaceBytes))
        expectedChanged |= uint8_t(1u << i);
    }
  }
#endif
  // The render and depth targets are usually all unchanged. Compare the
  // live headers in registers without building a temporary object.
  const auto* fields = addressSpace.Virtual(device + kSurfaceFields);
  for (uint32_t i = 0; i < kSurfaceCount; ++i) {
    uint32_t surface;
    std::memcpy(&surface, fields + i * 4, 4);
    if (!surface) continue;
    presentMask |= uint8_t(1u << i);
    const auto* p = addressSpace.Virtual(__builtin_bswap32(surface));
    auto* q = w.surfaceShadow[i];
    static_assert(kSurfaceBytes == 48);
    const auto a = vld1q_u8(p), b = vld1q_u8(p + 16), c = vld1q_u8(p + 32);
    if (w.surfaceValid && (w.surfaceShadowPresent & (1u << i))) {
      auto ab = vorrq_u8(veorq_u8(a, vld1q_u8(q)), veorq_u8(b, vld1q_u8(q + 16)));
      auto all = vorrq_u8(ab, veorq_u8(c, vld1q_u8(q + 32)));
      if (!vmaxvq_u32(vreinterpretq_u32_u8(all))) continue;
    }
    changedMask |= uint8_t(1u << i);
    vst1q_u8(q, a);
    vst1q_u8(q + 16, b);
    vst1q_u8(q + 32, c);
  }
#ifdef NG2_NX_SMOKE
  if (nx::CompareNative()) {
    static thread_local uint64_t checks;
    bool valid = expectedPresent == presentMask && expectedChanged == changedMask;
    for (uint32_t i = 0; i < kSurfaceCount; ++i)
      if (expectedPresent & (1u << i))
        valid &= !std::memcmp(expected[i], w.surfaceShadow[i], kSurfaceBytes);
    nx::Compared("surface-blocks", checks, valid);
  }
#endif
#else
  uint8_t object[kSurfaceBytes];
  for (uint32_t i = 0; i < kSurfaceCount; i++) {
    uint32_t surface = addressSpace.Load32(device + kSurfaceFields + i * 4);
    if (surface) {
      presentMask |= uint8_t(1u << i);
      std::memcpy(object, addressSpace.Virtual(surface), kSurfaceBytes);
      if (!w.surfaceValid || !(w.surfaceShadowPresent & (1u << i)) ||
          std::memcmp(object, w.surfaceShadow[i], kSurfaceBytes) != 0) {
        changedMask |= uint8_t(1u << i);
        std::memcpy(w.surfaceShadow[i], object, kSurfaceBytes);
      }
    }
  }
#endif
  w.surfaceShadowPresent = presentMask;
  w.surfaceValid = true;
  const uint8_t masks[] = {presentMask, changedMask};
  Put(masks);
  for (uint32_t bits = changedMask; bits; bits &= bits - 1) {
    Put(w.surfaceShadow[std::countr_zero(bits)], kSurfaceBytes);
  }
}

void DrawWorkerThread();
void FlushInline();
void FlushLocalQueue();
void WaitForWorker(uint64_t records, bool swapProducer = false);

// The worker is used (under the producer lock): started on first use; without
// its guest memory the calls run at once. If disabled at runtime after being
// started, drains all pending records first so direct execution stays in order.
bool Recording() {
  auto& w = g_worker;
  if (!DrawWorkerEnabled() || w.failed) {
    if (w.producerActive) {
      w.producerActive = false;
      if (w.started.load(std::memory_order_acquire)) {
        if (w.inl.pending && w.inl.thread == std::this_thread::get_id()) {
          FlushInline();
        }
        FlushLocalQueue();
        uint64_t pending = w.queued.load(std::memory_order_acquire);
        if (pending) {
          WaitForWorker(pending);
        }
        {
          std::lock_guard tlock(g_vfrTelemetryMutex);
          g_vfrTel.drawWorkerPendingSwaps = 0;
          g_vfrTel.drawWorkerActive = false;
        }
        TrimExtraStagingHalf(w.stagingHalves[0]);
        TrimExtraStagingHalf(w.stagingHalves[1]);
        w.stagingChunkIdx = 0;
        w.device = 0;  // re-send full device shadow if re-enabled later
        w.dirtyConstsFull.store(true, std::memory_order_relaxed);
      }
      w.surfaceValid = false;
      w.ibValid = false;
      w.declValid = false;
      w.boneSpans.clear();
      w.lastBoneWord0 = 0;
      w.lastBoneWord1 = 0;
      w.avgSwapWorkNs.store(0, std::memory_order_relaxed);
    }
    return false;
  }
  if (!w.started.load(std::memory_order_acquire)) {
    // The mirror is only read through virtual addresses: the system heap.
    auto* mem = rex::Runtime::instance()->memory();
    w.mirror = mem->SystemHeapAlloc(kMirrorSize, 4096);
    uint32_t half0 = AllocGuest(kInitialStagingChunk);
    uint32_t half1 = half0 ? AllocGuest(kInitialStagingChunk) : 0;
    if (!w.mirror || !half0 || !half1) {
      FreeGuest(half0);
      FreeGuest(half1);
      if (w.mirror) {
        mem->SystemHeapFree(w.mirror);
        w.mirror = 0;
      }
      REXLOG_WARN("video: draw worker: no guest memory for it, the calls run at once");
      w.failed = true;
      return false;
    }
    w.stagingHalves[0].push_back({half0, kInitialStagingChunk, 0});
    w.stagingHalves[1].push_back({half1, kInitialStagingChunk, 0});
    w.stagingHalf = 0;
    w.stagingChunkIdx = 0;
    REXLOG_INFO("video: draw worker on (mirror {:#x}, staging {:#x}/{:#x}, {} MB/half initial)",
                w.mirror, half0, half1, kInitialStagingChunk >> 20);
    w.started.store(true, std::memory_order_release);
    w.thread = std::thread(DrawWorkerThread);
  }
  w.producerActive = true;
  return true;
}

// Flushes the producer's batched records to DrawWorker (must hold w.producer).
void FlushLocalQueue() {
  auto& w = g_worker;
  if (w.localCount == 0) {
    return;
  }
  bool wake;
  {
    std::lock_guard lock(w.mutex);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    // One consumer. A second queued batch cannot require another wake
    // before the first has been taken, even if the worker is descheduled.
    wake = w.waiting && w.queue.empty();
    w.queue.push(w.localQueue);
    if (wake) w.idle.store(false, std::memory_order_relaxed);
#else
    if (w.queue.empty()) {
      w.queue.swap(w.localQueue);
    } else {
      w.queue.insert(w.queue.end(), w.localQueue.begin(), w.localQueue.end());
      w.localQueue.clear();
    }
    wake = w.waiting;
#endif
  }
  w.queued.fetch_add(w.localCount, std::memory_order_release);
  w.localCount = 0;
  if (wake) {
    w.work_cv.notify_one();
  }
}

// Hands the record to the worker (batched locally to avoid per-draw mutex traffic).
void SendRecord(bool flushNow = false) {
  auto& w = g_worker;
  uint32_t bytes = uint32_t(w.localQueue.size() - w.recordStart);
  std::memcpy(w.localQueue.data() + w.recordStart + offsetof(RecHeader, bytes), &bytes, 4);
  w.localCount++;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  // Start replay early when the consumer ran out of work. Leave the
  // usual batch size alone while the consumer is still busy.
  if ((w.localCount & 1) == 0 && w.idle.load(std::memory_order_relaxed)) flushNow = true;
  // Give a busy worker a smaller tail at Swap. Resolve/clear boundaries
  // already contain all preceding draws and make natural batch breaks.
  if (w.localCount >= 32 || w.localQueue.size() >= 32768) flushNow = true;
#endif
  if (flushNow || w.localCount >= 64 || w.localQueue.size() >= 65536) {
    FlushLocalQueue();
  }
}

// An immediate-mode draw's data is written after its call: recorded at the
// next call (or GPU step).
void FlushInline() {
  auto& w = g_worker;
  if (!w.inl.pending) {
    return;
  }
  w.inl.pending = false;
  w.recordStart = w.localQueue.size();
  Put(w.inl.record.data(), w.inl.record.size());
  Put(guest::Virtual(w.inl.vertexData), w.inl.vertexBytes);
  if (w.inl.indexBytes) {
    Put(guest::Virtual(w.inl.indexData), w.inl.indexBytes);
  }
  SendRecord();
}

// A draw's copies: the index buffer's header, the vertex declaration.
// Uses bit 0 = present, bit 1 = payload changed to avoid resending identical
// headers on every draw call.
void PutDrawCopies(uint32_t device, bool indexed) {
  auto& w = g_worker;
  const auto& addressSpace = guest::GetBases();
  if (indexed) {
    uint32_t ib = addressSpace.Load32(device + kIndexBufferField);
    uint8_t ibFlags = ib ? 1u : 0u;
    if (ib) {
      const uint8_t* header = addressSpace.Virtual(ib);
      if (!w.ibValid || !w.ibPresent ||
          std::memcmp(header, w.ibShadow, kIndexBufferBytes) != 0) {
        ibFlags |= 2u;
        std::memcpy(w.ibShadow, header, kIndexBufferBytes);
      }
    }
#ifdef NG2_NX_SMOKE
    if (nx::CompareNative()) {
      static thread_local uint64_t checks;
      nx::Compared("index-snapshot", checks, bool(ibFlags & 1u) == bool(ib) &&
                   (!ib || !std::memcmp(guest::Virtual(ib), w.ibShadow, kIndexBufferBytes)));
    }
#endif
    w.ibPresent = (ib != 0);
    w.ibValid = true;
    Put(ibFlags);
    if (ibFlags & 2u) {
      Put(w.ibShadow, kIndexBufferBytes);
    }
  }
  uint32_t declaration = addressSpace.Load32(device + kDeclarationField);
  uint32_t bytes = 0;
  if (declaration) {
    bytes = std::min(52 + std::min(addressSpace.Load32(declaration + 24), 64u) * 12, kDeclarationMax);
  }
  uint8_t declFlags = bytes ? 1u : 0u;
  const uint8_t* declPtr = bytes ? addressSpace.Virtual(declaration) : nullptr;
  if (bytes) {
    if (!w.declValid || w.declBytes != bytes ||
        std::memcmp(declPtr, w.declShadow, bytes) != 0) {
      declFlags |= 2u;
      std::memcpy(w.declShadow, declPtr, bytes);
      w.declBytes = bytes;
    }
  } else {
    w.declBytes = 0;
  }
#ifdef NG2_NX_SMOKE
  if (nx::CompareNative()) {
    static thread_local uint64_t checks;
    nx::Compared("declaration-snapshot", checks, bool(declFlags & 1u) == bool(declaration) &&
                 w.declBytes == bytes && (!bytes || !std::memcmp(declPtr, w.declShadow, bytes)));
  }
#endif
  w.declValid = true;
  Put(declFlags);
  if (declFlags & 2u) {
    Put(bytes);
    Put(w.declShadow, bytes);
  }
}

// Records Vertex Fetch Slot 94's bound physical range on the producer thread
// so OnSwap can snapshot bone palettes before concurrent sub-frame writes.
void NoteBonePaletteFetch(uint32_t device) {
  // With the producer waiting at Swap, FinishGuestMemory takes the
  // snapshot directly. Avoid another copy into the record and queue.
  if constexpr (kFinishCurrentSwap) return;
  auto& w = g_worker;
  uint32_t word0 = guest::Load32(device + 0x480 + 94 * 8);
  uint32_t word1 = guest::Load32(device + 0x480 + 94 * 8 + 4);
  if (word0 == w.lastBoneWord0 && word1 == w.lastBoneWord1) {
    return;
  }
  w.lastBoneWord0 = word0;
  w.lastBoneWord1 = word1;
  if ((word0 & 3u) != uint32_t(xenos::FetchConstantType::kVertex)) {
    return;
  }
  uint32_t address = (word0 & 0xFFFFFFFCu) & 0x1FFFFFFFu;
  uint32_t size = word1 & 0x3FFFFFCu;
  if (!size || size > (16u << 20) || uint64_t(address) + size > GUEST_MEMORY_SIZE) {
    return;
  }
  uint32_t end = address + size;
  for (auto it = w.boneSpans.begin(); it != w.boneSpans.end();) {
    if (address >= it->address && end <= it->address + it->size) {
      return;
    }
    if (address <= it->address + it->size && it->address <= end) {
      address = std::min(address, it->address);
      end = std::max(end, it->address + it->size);
      it = w.boneSpans.erase(it);
    } else {
      ++it;
    }
  }
  w.boneSpans.push_back({address, end - address});
}

// Records an immediate-mode draw's call (the device now), sent with its data.
void BeginInline(uint32_t device, const InlineArgs& args, uint32_t vertexData,
                 uint32_t indexData) {
  auto& w = g_worker;
  NoteBonePaletteFetch(device);
  // The producer lock spans the two swaps. Build directly in the pending
  // buffer, keeping incomplete records out of batches and other threads'
  // GPU steps. FlushInline still snapshots the finished vertices later.
  w.inl.record.clear();
  w.localQueue.swap(w.inl.record);
  BeginRecord(Rec::kInline, device);
  PutSurfaces(device);
  Put(args);
  PutDrawCopies(device, false);
  w.localQueue.swap(w.inl.record);
  w.inl.pending = true;
  w.inl.thread = std::this_thread::get_id();
  w.inl.vertexData = vertexData, w.inl.vertexBytes = args.vertexBytes;
  w.inl.indexData = indexData, w.inl.indexBytes = args.indexBytes;
}

void WaitForWorker(uint64_t records, [[maybe_unused]] bool swapProducer) {
  auto& w = g_worker;
  if (w.done.load(std::memory_order_acquire) >= records) {
    return;
  }
  std::unique_lock lock(w.mutex);
  w.done_cv.wait(lock, [&] {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    if (swapProducer && w.consumedSwap >= records) return true;
#endif
    if (w.done.load(std::memory_order_seq_cst) >= records || w.stop) {
      return true;
    }
    // (lowered under the lock; MarkReplayed resets it under the lock)
    uint64_t at = w.wakeAt.load(std::memory_order_seq_cst);
    while (records < at && !w.wakeAt.compare_exchange_weak(at, records)) {
    }
    return w.done.load(std::memory_order_seq_cst) >= records;
  });
}

// The worker's copy of immediate-mode data, in guest physical memory.
// Grows the active half's segmented chunk list on demand so large draws
// (> 2 MB) or heavy frames never drop or overwrite earlier same-frame data.
uint32_t Stage(const uint8_t* data, uint32_t bytes) {
  auto& w = g_worker;
  uint32_t size = (bytes + 255u) & ~255u;
  if (size == 0) {
    size = 256u;
  }
  auto& chunks = w.stagingHalves[w.stagingHalf];
  if (chunks.empty()) {
    return 0;
  }
  // Try the current chunk and any subsequent already-allocated chunks in this half.
  for (size_t i = w.stagingChunkIdx; i < chunks.size(); i++) {
    if (chunks[i].used + size <= chunks[i].capacity) {
      w.stagingChunkIdx = i;
      uint32_t address = chunks[i].address + chunks[i].used;
      chunks[i].used += size;
      chunks[i].idleSwaps = 0;
      std::memcpy(guest::Virtual(address), data, bytes);
      return address;
    }
  }
  // Allocate a new segment sized to hold this draw (at least kInitialStagingChunk).
  uint32_t allocSize = std::max(kInitialStagingChunk, (size + 0xFFFFu) & ~0xFFFFu);
  uint32_t extra = AllocGuest(allocSize);
  if (extra) {
    chunks.push_back({extra, allocSize, size, 0});
    w.stagingChunkIdx = chunks.size() - 1;
    uint32_t totalMb = 0;
    for (const auto& c : chunks) {
      totalMb += c.capacity;
    }
    REXLOG_INFO("video: draw worker: expanded staging half {} by {} KB ({} chunks, {:.1f} MB)",
                w.stagingHalf, allocSize >> 10, chunks.size(), double(totalMb) / double(1u << 20));
    std::memcpy(guest::Virtual(extra), data, bytes);
    return extra;
  }
  // Out of guest physical memory: fall back to reusing the first chunk that fits.
  for (size_t i = 0; i < chunks.size(); i++) {
    if (size <= chunks[i].capacity) {
      static bool logged = false;
      if (!logged) {
        logged = true;
        REXLOG_WARN("video: draw worker: staging alloc failed ({} KB), wrapping chunk {}",
                    allocSize >> 10, i);
      }
      chunks[i].used = size;
      chunks[i].idleSwaps = 0;
      w.stagingChunkIdx = i;
      std::memcpy(guest::Virtual(chunks[i].address), data, bytes);
      return chunks[i].address;
    }
  }
  REXLOG_WARN("video: draw worker: dropping immediate-mode draw ({} bytes, out of guest memory)",
              bytes);
  return 0;
}

// A record replayed (the steps and the frame limit waiting for it may go).
void MarkReplayed(uint64_t done) {
  auto& w = g_worker;
  // Only DrawWorkerThread publishes this counter. Keep the total order
  // with wakeAt and the second done check under the waiter's lock.
  w.done.store(done, std::memory_order_seq_cst);
  if (done < w.wakeAt.load(std::memory_order_seq_cst)) {
    return;
  }
  {
    std::lock_guard lock(w.mutex);  // (a waiter checks done under it)
    w.wakeAt.store(~0ull, std::memory_order_seq_cst);  // the waiters still short set it again
  }
  w.done_cv.notify_all();
}

// Points the mirror's field at a copy in the mirror.
void PointAt(uint8_t* m, uint32_t field, uint32_t copy) {
  uint32_t address = rex::byte_swap(g_worker.mirror + copy);
  std::memcpy(m + field, &address, 4);
}

// A draw's copies after its args: the index buffer header, the declaration.
void ApplyDrawCopies(uint8_t* m, const uint8_t*& at, bool indexed) {
  if (indexed) {
    uint8_t ibFlags = *at++;
    if (ibFlags & 2u) {
      std::memcpy(m + kMirrorIndexBuffer, at, kIndexBufferBytes);
      at += kIndexBufferBytes;
    }
    if (ibFlags & 1u) {
      PointAt(m, kIndexBufferField, kMirrorIndexBuffer);
    } else {
      std::memset(m + kIndexBufferField, 0, 4);
    }
#ifdef NG2_NX_SMOKE
    if (nx::CompareNative()) {
      static thread_local uint64_t checks;
      nx::Compared("index-mirror", checks, guest::Load32(g_worker.mirror + kIndexBufferField) ==
                   ((ibFlags & 1u) ? g_worker.mirror + kMirrorIndexBuffer : 0u));
    }
#endif
  }
  uint8_t declFlags = *at++;
  if (declFlags & 2u) {
    uint32_t bytes;
    std::memcpy(&bytes, at, 4);
    at += 4;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    if (nx::replayBank) nx::replayBank->Decode(g_worker.mirror + kMirrorDeclaration, at, bytes);
#endif
    std::memcpy(m + kMirrorDeclaration, at, bytes);
    at += bytes;
  }
  if (declFlags & 1u) {
    PointAt(m, kDeclarationField, kMirrorDeclaration);
  } else {
    std::memset(m + kDeclarationField, 0, 4);
  }
#ifdef NG2_NX_SMOKE
  if (nx::CompareNative()) {
    static thread_local uint64_t checks;
    nx::Compared("declaration-mirror", checks, guest::Load32(g_worker.mirror + kDeclarationField) ==
                 ((declFlags & 1u) ? g_worker.mirror + kMirrorDeclaration : 0u));
  }
#endif
}

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
// Bracket the CPU read inside each wall interval. Log the probe windows
// separately so a preemption here cannot masquerade as a precise sample.
nx::ReplayStamp ReplayClock(bool ending) {
  const auto before = SteadyNs();
  const auto cpu = nx::ReadThreadCpuNs();
  const auto after = SteadyNs();
  return {ending ? after : before, cpu, after - before};
}
#endif

void Replay(const uint8_t* p) {
  auto& w = g_worker;
  RecHeader h;
  std::memcpy(&h, p, sizeof(h));
  if (h.type == Rec::kLogicFrame) {
    std::lock_guard lock(g_mutex);
    g_logicFrameCount++;
    return;
  }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (h.type == Rec::kTextureChecks) {
    uint64_t args[2];
    std::memcpy(args, p + sizeof(RecHeader), sizeof(args));
    nx::frameChecks.beginReplay(args[0], g_logicFrameCount, args[1] != 0);
    return;
  }
#endif
  if (w.passStartNs == 0) {
    w.passStartNs = SteadyNs();
    t_workerPassWaitNs = 0;
    t_passPaceSleepNs = 0;
  }
  const RecHeader* header = &h;
  const uint8_t* at = p + sizeof(RecHeader);
  uint32_t count;
  std::memcpy(&count, at, 4);
  at += 4;
  uint8_t* mirror = guest::Virtual(w.mirror);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  bool surfaceWrite = false;
  static thread_local uint32_t previousSurfaces = ~0u;
#endif
  for (uint32_t i = 0; i < count; i++) {
    uint32_t off;
    std::memcpy(&off, at, 4);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    const auto rows = off >> 16;
    off &= 0xffff;
    surfaceWrite |= off == (kSurfaceFields & ~(kBlock - 1));
    if (nx::replayBank) {
#ifdef NG2_NX_SMOKE
      if (rows && nx::CompareNative()) {
        static uint64_t checks;
        unsigned actual = 0;
        for (unsigned j = 0; j < 4; ++j)
          if (std::memcmp(mirror + off + 16*j, at + 4 + 16*j, 16)) actual |= 1u << j;
        nx::Compared("uniform-rows", checks, actual == rows);
      }
#endif
      nx::replayBank->Update(off, at + 4, rows ? rows : 15u);
    }
#endif
    std::memcpy(mirror + off, at + 4, kBlock);
    at += 4 + kBlock;
  }
  if (header->type != Rec::kSwap) {
    uint8_t presentMask = *at++;
    uint8_t changedMask = *at++;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    // A delta covering the five pointers overwrites them with guest
    // addresses. Otherwise their previous mirror addresses remain valid.
    static_assert(kSurfaceFields % kBlock + kSurfaceCount * 4 <= kBlock);
    if (changedMask || surfaceWrite || previousSurfaces != presentMask) {
      previousSurfaces = presentMask;
#endif
      for (uint32_t i = 0; i < kSurfaceCount; i++) {
        uint32_t copy = kMirrorSurfaces + i * kSurfaceBytes;
        if (changedMask & (1u << i)) {
          std::memcpy(mirror + copy, at, kSurfaceBytes);
          at += kSurfaceBytes;
        }
        if (presentMask & (1u << i)) {
          PointAt(mirror, kSurfaceFields + i * 4, copy);
        } else {
          std::memset(mirror + kSurfaceFields + i * 4, 0, 4);
        }
      }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    }
#ifdef NG2_NX_SMOKE
    if (nx::CompareNative()) {
      static uint64_t checks;
      bool equal = true;
      for (unsigned i = 0; i < kSurfaceCount; ++i)
        equal &= guest::Load32(w.mirror + kSurfaceFields + 4*i) ==
                 ((presentMask >> i & 1) ? w.mirror + kMirrorSurfaces + i*kSurfaceBytes : 0);
      nx::Compared("surface-pointers", checks, equal);
    }
#endif
  } else {
    previousSurfaces = ~0u;
#endif
  }
  uint32_t device = w.mirror;
  switch (header->type) {
    case Rec::kDraw: {
      DrawArgs a;
      std::memcpy(&a, at, sizeof(a));
      at += sizeof(a);
      ApplyDrawCopies(mirror, at, a.indexed != 0);
      RunDraw(device, a.primitive, a.start, a.count, a.indexed != 0, a.startIndex);
      break;
    }
    case Rec::kInline: {
      InlineArgs a;
      std::memcpy(&a, at, sizeof(a));
      at += sizeof(a);
      ApplyDrawCopies(mirror, at, false);
      {
        // The previous immediate-mode draw is uploaded before staging may wrap over it.
        std::lock_guard lock(g_mutex);
        FlushPendingDraw();
      }
      uint32_t vertices = Stage(at, a.vertexBytes);
      uint32_t indices = a.indexBytes ? Stage(at + a.vertexBytes, a.indexBytes) : 0;
      if (!vertices || (a.indexBytes && !indices)) {
        break;
      }
      if (a.indexed) {
        RunBeginIndexedVertices(device, a.primitive, a.baseVertex, a.vertexCount, a.count,
                                a.wide != 0, a.stride, indices, vertices);
      } else {
        RunBeginVertices(device, a.primitive, a.vertexCount, a.stride, vertices);
      }
      break;
    }
    case Rec::kClear: {
      ClearArgs a;
      std::memcpy(&a, at, sizeof(a));
      RunClear(device, a.count, a.rects, a.flags, a.color, a.z, a.stencil);
      break;
    }
    case Rec::kResolve: {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
      nx::frameChecks.resolve();
#endif
      ResolveArgs a;
      std::memcpy(&a, at, sizeof(a));
      std::memcpy(mirror + kMirrorRect, a.rect, sizeof(a.rect));
      std::memcpy(mirror + kMirrorPoint, a.point, sizeof(a.point));
      std::memcpy(mirror + kMirrorColor, a.color, sizeof(a.color));
      std::memcpy(mirror + kMirrorTexture, a.textureHeader, sizeof(a.textureHeader));
      RunResolve(device, a.flags, a.hasRect ? w.mirror + kMirrorRect : 0,
                 a.texture ? w.mirror + kMirrorTexture : 0,
                 a.hasPoint ? w.mirror + kMirrorPoint : 0,
                 a.hasColor ? w.mirror + kMirrorColor : 0, a.clearZ, a.clearStencil);
      break;
    }
    case Rec::kUiImagesUnder:
      RunUiImagesUnder(device);
      break;
    case Rec::kSwap: {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
      nx::frameChecks.endReplay();
#endif
      SwapArgs a;
      std::memcpy(&a, at, sizeof(a));
      at += sizeof(a);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
      nx::swapActors = a.actors;
      if (nx::perfEnabled) {
        std::memcpy(&nx::workerSwap, at, sizeof(nx::workerSwap));
        at += sizeof(nx::workerSwap);
        const auto stamp = ReplayClock(true);
        nx::workerProgress = {stamp.wall};
        nx::replaySpan = nx::replayTrace.finish(w.done.load(std::memory_order_relaxed), stamp);
      }
#endif
      uint32_t spanCount = 0;
      std::memcpy(&spanCount, at, 4);
      at += 4;
      w.replayBoneSpans.clear();
      w.replayBoneSpans.reserve(spanCount);
      for (uint32_t i = 0; i < spanCount; i++) {
        ReplayBoneSpan span{};
        std::memcpy(&span.address, at, 4);
        std::memcpy(&span.size, at + 4, 4);
        span.data = at + 8;
        at += 8 + span.size;
        w.replayBoneSpans.push_back(span);
      }
      std::memcpy(mirror + kFrontFormat, a.format, sizeof(a.format));
      std::memcpy(mirror + kGamma, a.gamma, sizeof(a.gamma));
      std::memcpy(mirror + kMirrorTexture, a.frontHeader, sizeof(a.frontHeader));
      g_swapBoneSpans = w.replayBoneSpans.empty() ? nullptr : &w.replayBoneSpans;
      RunSwap(device, a.frontBuffer ? w.mirror + kMirrorTexture : 0, a.isFirstPass != 0,
              a.advanceLogicFrame != 0, true, a.keepAlive != 0);
      g_swapBoneSpans = nullptr;
      w.swapsDone.fetch_add(1, std::memory_order_release);
      const int64_t doneNs = SteadyNs();
      const int64_t rawWorkNs =
          w.passStartNs > 0 ? std::max<int64_t>(0, doneNs - w.passStartNs) : 0;
      // The pacing sleep is a wait for the slot, not work for the
      // pass: subtracting it keeps a software-paced mode's capacity sample from
      // including the wait it just did. Only counted when the present ran on
      // this thread (!RenderThreadEnabled); with the render thread on it is 0
      // here and any back-pressure arrives as t_workerPassWaitNs instead.
      const int64_t workNs =
          std::max<int64_t>(0, rawWorkNs - t_workerPassWaitNs - t_passPaceSleepNs);
      w.passStartNs = 0;
      t_workerPassWaitNs = 0;
      t_passPaceSleepNs = 0;
      if (workNs > 0 && workNs < 50'000'000) {
        const int64_t sampleNs = std::min<int64_t>(workNs, 16'666'667);
        int64_t prevAvg = w.avgSwapWorkNs.load(std::memory_order_relaxed);
        int64_t nextAvg = prevAvg <= 0 ? sampleNs : (prevAvg * 3 + sampleNs) / 4;
        w.avgSwapWorkNs.store(nextAvg, std::memory_order_relaxed);
      }
      w.stagingHalf ^= 1;
      auto& nextChunks = w.stagingHalves[w.stagingHalf];
      if (!nextChunks.empty()) {
        nextChunks[0].used = 0;
        nextChunks[0].idleSwaps = 0;
      }
      for (size_t i = 1; i < nextChunks.size();) {
        if (nextChunks[i].used == 0 && ++nextChunks[i].idleSwaps >= 120) {
          FreeGuest(nextChunks[i].address);
          nextChunks.erase(nextChunks.begin() + ptrdiff_t(i));
          continue;
        }
        if (nextChunks[i].used != 0) {
          nextChunks[i].used = 0;
          nextChunks[i].idleSwaps = 0;
        }
        ++i;
      }
      w.stagingChunkIdx = 0;
      break;
    }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    case Rec::kTextureChecks:
#endif
    case Rec::kLogicFrame:
      break;
  }
}

void DrawWorkerThread() {
#if defined(__linux__)
  pthread_setname_np(pthread_self(), "Draw Worker");
#endif
  auto& w = g_worker;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  static nx::NativeBank bank;
  bank = {};
  bank.mirror = w.mirror;
  nx::replayBank = nx::NativeEnabled() ? &bank : nullptr;
#endif
  RecordBuffer batch;
  uint64_t through = w.done.load(std::memory_order_relaxed);
  for (;;) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    int64_t waitedFrom = 0;
    bool waitedForBatch = false;
#endif
    {
      std::unique_lock lock(w.mutex);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
      if (w.queue.empty()) {
        waitedForBatch = true;
        if (nx::perfEnabled && nx::replayTrace.first) {
          const auto stamp = ReplayClock(true);
          waitedFrom = stamp.wall;
          nx::replayTrace.close(stamp);
        }
        w.idle.store(true, std::memory_order_relaxed);
#endif
        w.waiting = true;
        w.work_cv.wait(lock, [&] { return !w.queue.empty() || w.stop; });
        w.waiting = false;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
      }
#endif
      if (w.stop) {
        return;
      }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
      w.queue.take(batch);
#else
      batch.swap(w.queue);
#endif
    }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    if (nx::perfEnabled && (waitedFrom || !nx::replayTrace.first)) {
      nx::replayTrace.take(w.done.load(std::memory_order_relaxed), ReplayClock(false), waitedFrom);
    }
    uint32_t completed = 0;
#endif
    for (size_t at = 0; at < batch.size();) {
      RecHeader header;
      std::memcpy(&header, batch.data() + at, sizeof(header));
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
      // Publish only a completed prefix. ReleaseSwapProducer uses done+1
      // inside Replay, so every pre-Swap record must be visible first.
      const bool draw = header.type == Rec::kDraw || header.type == Rec::kInline;
      if (header.type == Rec::kSwap) nx::idleBeforeSwap = waitedForBatch && at == 0;
      if (!draw && completed) {
        MarkReplayed(through);
        completed = 0;
      }
#endif
      Replay(batch.data() + at);
      ++through;
      at += header.bytes;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
      ++completed;
      if (nx::publishDraws(through, completed, w.wakeAt.load(std::memory_order_relaxed),
                           draw, at == batch.size())) {
        MarkReplayed(through);
        completed = 0;
      }
#else
      MarkReplayed(through);
#endif
    }
    batch.clear();
  }
}

}  // namespace

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
void detail::ReleaseSwapProducer() {
  auto& w = g_worker;
  // Only the replay thread calls this, inside its current Swap. Do not
  // advance done: GPU step callbacks, resource retirement and drains must
  // still wait for MarkReplayed after the entire record has finished.
  {
    std::lock_guard lock(w.mutex);
    w.consumedSwap = w.done.load(std::memory_order_relaxed) + 1;
    if (nx::perfEnabled) {
      w.progress = nx::workerProgress;
      w.progress.release = SteadyNs();
    }
  }
  w.done_cv.notify_all();
}
#endif

void StopDrawWorker() {
  auto& w = g_worker;
  if (!w.started) {
    return;
  }
  {
    std::lock_guard lock(w.mutex);
    w.stop = true;
  }
  w.work_cv.notify_all();
  w.done_cv.notify_all();
  if (w.thread.joinable()) {
    w.thread.join();
  }
  for (int h = 0; h < 2; h++) {
    for (const auto& c : w.stagingHalves[h]) {
      FreeGuest(c.address);
    }
    w.stagingHalves[h].clear();
  }
  if (w.mirror) {
    if (auto* rt = rex::Runtime::instance(); rt && rt->memory()) {
      rt->memory()->SystemHeapFree(w.mirror);
    }
    w.mirror = 0;
  }
  w.started.store(false, std::memory_order_release);
  w.producerActive = false;
  {
    std::lock_guard tlock(g_vfrTelemetryMutex);
    g_vfrTel.drawWorkerPendingSwaps = 0;
    g_vfrTel.drawWorkerActive = false;
  }
}

uint64_t RecordedCalls() {
  auto& w = g_worker;
  if (!w.started.load(std::memory_order_acquire)) {
    return 0;
  }
  std::lock_guard lock(w.producer);
  // Always flush any pending immediate-mode draw owned by this thread before
  // computing the fence / handshake record target so cross-thread GPU steps
  // never read another thread's in-progress BeginVertices buffer.
  if (w.inl.pending && w.inl.thread == std::this_thread::get_id()) {
    FlushInline();
  }
  FlushLocalQueue();
  return w.queued.load(std::memory_order_acquire);
}

void WaitForRecordedCalls(uint64_t records) {
  if (g_worker.started.load(std::memory_order_acquire) && records) {
    WaitForWorker(records);
  }
}

// The game's D3D device, as its last draw gave it (its D3D thread).
uint32_t g_lastDevice = 0;

// The images under the game's 2D (video.h): in order with its draws.
void UiImagesUnderNow() {
  uint32_t device = g_lastDevice;
  if (!device) {
    return;  // (none yet: the first draws are 3D, long before any 2D)
  }
  std::unique_lock lock(g_worker.producer);
  if (!Recording()) {
    lock.unlock();
    RunUiImagesUnder(device);
    return;
  }
  FlushInline();
  BeginRecord(Rec::kUiImagesUnder, device);
  PutSurfaces(device);
  SendRecord();
}

void OnClear(uint32_t device, uint32_t rectCount, const int32_t (*rects)[4], uint32_t flags,
             uint32_t color, float z, uint32_t stencil) {
  std::unique_lock lock(g_worker.producer);
  if (!Recording()) {
    lock.unlock();
    RunClear(device, rectCount, rects, flags, color, z, stencil);
    return;
  }
  FlushInline();
  ClearArgs a{};
  a.count = std::min(rectCount, kMaxClearRects);
  a.flags = flags, a.color = color, a.stencil = stencil, a.z = z;
  if (rects) {
    std::memcpy(a.rects, rects, a.count * sizeof(a.rects[0]));
  }
  BeginRecord(Rec::kClear, device);
  PutSurfaces(device);
  Put(a);
  SendRecord();
}

void OnResolve(uint32_t device, uint32_t flags, uint32_t sourceRect, uint32_t destTexture,
               uint32_t destPoint, uint32_t clearColor, float clearZ, uint32_t clearStencil) {
  std::unique_lock lock(g_worker.producer);
  if (!Recording()) {
    lock.unlock();
    RunResolve(device, flags, sourceRect, destTexture, destPoint, clearColor, clearZ,
               clearStencil);
    return;
  }
  FlushInline();
  ResolveArgs a{};
  a.flags = flags, a.texture = destTexture, a.clearStencil = clearStencil, a.clearZ = clearZ;
  a.hasRect = sourceRect != 0, a.hasPoint = destPoint != 0, a.hasColor = clearColor != 0;
  if (sourceRect) {
    std::memcpy(a.rect, guest::Virtual(sourceRect), sizeof(a.rect));
  }
  if (destPoint) {
    std::memcpy(a.point, guest::Virtual(destPoint), sizeof(a.point));
  }
  if (clearColor) {
    std::memcpy(a.color, guest::Virtual(clearColor), sizeof(a.color));
  }
  if (destTexture) {
    std::memcpy(a.textureHeader, guest::Virtual(destTexture), sizeof(a.textureHeader));
  }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  ++nx::checkIssuer.boundary;
#endif
  BeginRecord(Rec::kResolve, device);
  PutSurfaces(device);
  Put(a);
  SendRecord(kFinishCurrentSwap && g_worker.localCount >= 8);
}

void OnLogicFrameBegin() {
  std::unique_lock lock(g_worker.producer);
  if (!Recording()) {
    lock.unlock();
    std::lock_guard gLock(g_mutex);
    g_logicFrameCount++;
    return;
  }
  FlushInline();
  g_worker.recordStart = g_worker.localQueue.size();
  Put(RecHeader{Rec::kLogicFrame, 0});
  SendRecord();
}

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
// Ordered after any logic counter record. No second-pass lookahead.
void BeginTextureChecks() {
  nx::checkIssuer = {};
  if (!nx::NativeEnabled() || !g_worker.started.load(std::memory_order_acquire)) return;
  std::lock_guard lock(g_worker.producer);
  if (!g_worker.producerActive) return;
  FlushInline();
  g_worker.recordStart = g_worker.localQueue.size();
  const auto allow = nx::frameChecks.pressure.begin();
  nx::frameChecks.start(nx::checkIssuer, allow);
  Put(RecHeader{Rec::kTextureChecks, 0});
  Put(nx::checkIssuer.pass);
  Put(uint64_t(allow));
  SendRecord();
}
#endif

bool CurrentPresentModeIsFifo() {
  if (g_swapChain) {
    return g_swapChain->isVsyncEnabled();
  }
  const int32_t configured = ConfiguredPresentMode();
  return configured == 1 && !VfrWantsMailbox(configured);
}

uint32_t DrawWorkerPendingSwaps() {
  if (!g_worker.started.load(std::memory_order_acquire)) {
    return 0;
  }
  const uint64_t q = g_worker.swapsQueued.load(std::memory_order_acquire);
  const uint64_t d = g_worker.swapsDone.load(std::memory_order_acquire);
  return q > d ? uint32_t(q - d) : 0u;
}

int64_t DrawWorkerStepNs() {
  const int64_t work = g_worker.avgSwapWorkNs.load(std::memory_order_acquire);
  const double capFps = ng2::high_fps::EffectiveVfrFpsLimit();
  const int64_t capNs =
      capFps > 0.0 ? std::max<int64_t>(1'000'000, int64_t(1e9 / capFps + 0.5)) : 0;
  return std::max(work, capNs);
}

VfrPresentTelemetry GetVfrPresentTelemetry() {
  VfrPresentTelemetry copy;
  {
    std::lock_guard lock(g_vfrTelemetryMutex);
    copy = g_vfrTel;
  }
  copy.drawWorkerActive = g_worker.started.load(std::memory_order_acquire) && DrawWorkerEnabled() && !g_worker.failed;
  copy.drawWorkerWorkNs = copy.drawWorkerActive ? g_worker.avgSwapWorkNs.load(std::memory_order_acquire) : 0;
  return copy;
}

void OnSwap(uint32_t device, uint32_t frontBuffer, bool keepAlive) {
#ifdef NG2_NX_SMOKE
  static ng2::nx::CpuTrace trace("producer.csv");
  if (!keepAlive) trace.Swap();
#endif
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  const auto streamQueuedBytes = nx::checkIssuer.streamBytes;
  nx::checkIssuer = {};
#endif
  const bool activeHighFps = ng2::high_fps::IsActive();
  const bool inSubFramePass =
      activeHighFps && ng2::high_fps::CurrentPhase() != ng2::high_fps::Phase::kDisabled;
  const bool isFirstPass = !activeHighFps || ng2::high_fps::IsRenderThreadFirstPass();
  const bool advanceLogicFrame = !inSubFramePass;
  const bool vfrFrame = activeHighFps && ng2::high_fps::IsActiveFrameVfr();
  const bool fifoPresent = vfrFrame && CurrentPresentModeIsFifo();
  const bool mightLoop = activeHighFps ? (vfrFrame ? ng2::high_fps::PrepareVfrSwapContinue()
                                                   : ng2::high_fps::PrepareFixed120SwapContinue())
                                       : false;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  nx::SwapSample submitted;
  uint64_t pendingAtSwap = 0;
#endif
  uint64_t swaps;
  int64_t estSwapNs = 0;
  {
    std::unique_lock lock(g_worker.producer);
    if (!Recording()) {
      lock.unlock();
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
      if (nx::perfEnabled) nx::workerSwap = nx::CaptureSwap(SteadyNs(), false);
#endif
      RunSwap(device, frontBuffer, isFirstPass, advanceLogicFrame, false, keepAlive);
      if (activeHighFps) {
        if (vfrFrame) {
          ng2::high_fps::LatchVfrContinueAfterSwap(mightLoop, 0, fifoPresent);
        } else {
          ng2::high_fps::LatchFixed120ContinueAfterSwap(mightLoop, 0);
        }
      }
      return;
    }
    FlushInline();
    SwapArgs a{};
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    // Start replay of the final commands while capturing the actors,
    // front buffer and gamma table. Never release the producer early.
    if (g_worker.localCount && g_worker.idle.load(std::memory_order_relaxed)) FlushLocalQueue();
    if (nx::NativeEnabled() && !keepAlive)
      a.actors.capture([](uint32_t x) { return guest::Load16(x); },
                       [](uint32_t x) { return guest::Load32(x); });
#endif
    a.frontBuffer = frontBuffer;
    a.isFirstPass = isFirstPass ? 1u : 0u;
    a.advanceLogicFrame = advanceLogicFrame ? 1u : 0u;
    a.keepAlive = keepAlive;
    std::memcpy(a.format, guest::Virtual(device + kFrontFormat), sizeof(a.format));
    std::memcpy(a.gamma, guest::Virtual(device + kGamma), sizeof(a.gamma));
    if (frontBuffer) {
      std::memcpy(a.frontHeader, guest::Virtual(frontBuffer), sizeof(a.frontHeader));
    }
    BeginRecord(Rec::kSwap, device);
    Put(a);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    if (nx::perfEnabled) {
      submitted = nx::CaptureSwap(SteadyNs(), true);
      submitted.streamQueuedBytes = streamQueuedBytes;
    }
    if (nx::perfEnabled || (nx::NativeEnabled() && !keepAlive)) {
      const auto queued = g_worker.queued.load(std::memory_order_acquire);
      const auto done = g_worker.done.load(std::memory_order_acquire);
      pendingAtSwap = queued - std::min(queued, done) + g_worker.localCount;
      if (!keepAlive) nx::frameChecks.pressure.submitted(pendingAtSwap);
    }
    if (nx::perfEnabled) Put(submitted);
#endif
    // Snapshot every Vertex Fetch Slot 94 range touched during this pass into
    // Rec::kSwap while still under producer lock, before the next sub-frame
    // pass overwrites 0x83C105D8[slot] in place.
    Put(uint32_t(g_worker.boneSpans.size()));
    for (const auto& span : g_worker.boneSpans) {
      Put(span.address);
      Put(span.size);
      Put(guest::Physical(span.address), span.size);
    }
    g_worker.boneSpans.clear();
    g_worker.lastBoneWord0 = 0;
    g_worker.lastBoneWord1 = 0;
    uint64_t previous = g_worker.lastSwapRecord;
    {
      std::lock_guard tlock(g_vfrTelemetryMutex);
      g_vfrTel.drawWorkerPendingSwaps++;
      g_vfrTel.drawWorkerActive = true;
    }
    g_worker.swapsQueued.fetch_add(1, std::memory_order_release);
    SendRecord(true);
    g_worker.lastSwapRecord = g_worker.queued.load(std::memory_order_relaxed);
    swaps = kFinishCurrentSwap ? g_worker.lastSwapRecord : previous;
    estSwapNs = g_worker.avgSwapWorkNs.load(std::memory_order_acquire);
  }
  WaitForWorker(swaps, kFinishCurrentSwap);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (nx::perfEnabled && kFinishCurrentSwap && swaps) {
    const auto resumed = SteadyNs();
    nx::SwapProgress p{};
    {
      std::lock_guard lock(g_worker.mutex);
      if (g_worker.consumedSwap == swaps) p = g_worker.progress;
    }
    // Non-overlapped swaps do not have an early release timestamp.
    // Keep them in the total wait count, outside the stage breakdown.
    struct Totals {
      uint64_t first{}, peakAttempt{};
      unsigned count{}, early{};
      int64_t total{}, queue{}, ui{}, finish{}, release{}, wake{}, peak{};
      struct Sample { int64_t ns; uint64_t pending; bool early; };
      Sample samples[32]{};
    };
    static thread_local Totals t;
    const auto elapsed = resumed - submitted.queuedNs;
    if (!t.count) t.first = submitted.attempt;
    if (elapsed > t.peak) {
      t.peak = elapsed;
      t.peakAttempt = submitted.attempt;
    }
    t.total += elapsed;
    t.samples[t.count] = {elapsed, pendingAtSwap, p.release != 0};
    if (p.release && p.finishBegin >= p.replay && p.finishEnd >= p.finishBegin) {
      ++t.early;
      t.queue += p.replay - submitted.queuedNs;
      t.ui += p.finishBegin - p.replay;
      t.finish += p.finishEnd - p.finishBegin;
      t.release += p.release - p.finishEnd;
      t.wake += resumed - p.release;
    }
    if (++t.count == 32) {
      std::string handoffs;
      handoffs.reserve(640);
      for (const auto& sample : t.samples) {
        if (!handoffs.empty()) handoffs += ',';
        fmt::format_to(std::back_inserter(handoffs), "{}/{}/{}", sample.ns, sample.pending, unsigned(sample.early));
      }
      REXLOG_INFO("NG2 NX producer first={} last={} ns_pending_early={}", t.first, submitted.attempt, handoffs);
      REXLOG_INFO("NG2 NX handoff first={} last={} early={} total_ns={} tail_ns={} ui_ns={}"
                  " finish_ns={} release_ns={} wake_ns={} peak_attempt={} peak_ns={}",
                  t.first, submitted.attempt, t.early, t.total, t.queue, t.ui, t.finish,
                  t.release, t.wake, t.peakAttempt, t.peak);
      t = {};
    }
  }
#endif
  if (activeHighFps) {
    if (vfrFrame) {
      ng2::high_fps::LatchVfrContinueAfterSwap(mightLoop, estSwapNs, fifoPresent);
    } else {
      ng2::high_fps::LatchFixed120ContinueAfterSwap(mightLoop, estSwapNs);
    }
  }
}

void OnCreateShader(uint32_t object, uint32_t container, bool pixel) {
  auto& w = g_worker;
  if (w.started.load(std::memory_order_acquire)) {
    uint64_t target = 0;
    {
      std::lock_guard lock(w.producer);
      // Only flush an inline draw if this thread owns it; a loader thread
      // creating a shader doesn't own the D3D device and shouldn't read
      // another thread's in-progress BeginVertices buffer.
      if (w.inl.pending && w.inl.thread == std::this_thread::get_id()) {
        FlushInline();
      }
      FlushLocalQueue();
      target = w.queued.load(std::memory_order_acquire);
    }
    if (target) {
      WaitForWorker(target);  // (rare: at loads) the worker idle, then at the call
    }
  }
  RunCreateShader(object, container, pixel);
}

void OnDirtyFloatConstants(uint32_t device, uint64_t mask, uint32_t srcPtr) {
  if (!mask || !DrawWorkerEnabled() || !g_worker.started.load(std::memory_order_relaxed)) {
    return;
  }
  auto& w = g_worker;
  if (srcPtr == device + 0x780u) {
    w.dirtyVsConsts.fetch_or(mask, std::memory_order_relaxed);
  } else if (srcPtr == device + 0x1780u) {
    w.dirtyPsConsts.fetch_or(mask, std::memory_order_relaxed);
  } else {
    w.dirtyConstsFull.store(true, std::memory_order_relaxed);
  }
}

void OnDraw(uint32_t device, uint32_t primitive, uint32_t startVertex, uint32_t count,
            bool indexed, uint32_t startIndex, uint32_t fetchBlocks) {
  g_lastDevice = device;
  std::unique_lock lock(g_worker.producer);
  if (!Recording()) {
    lock.unlock();
    RunDraw(device, primitive, startVertex, count, indexed, startIndex);
    return;
  }
  FlushInline();
  NoteBonePaletteFetch(device);
  BeginRecord(Rec::kDraw, device, fetchBlocks);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  auto& issuer = nx::checkIssuer;
  if (indexed && issuer.streams) {
    // The last fetch block is always synchronized by BeginRecord.
    // Use the same snapshot as replay, once per run of materials.
    uint64_t binding;
    std::memcpy(&binding, g_worker.shadow + kWindowBegin + 95 * 8, sizeof(binding));
    if (binding != issuer.lastBinding) {
      issuer.lastBinding = binding;
      const auto first = __builtin_bswap32(uint32_t(binding));
      if ((first & 4095u) == uint32_t(xenos::FetchConstantType::kVertex)) {
        const auto bytes = __builtin_bswap32(uint32_t(binding >> 32)) & 0x3fffffcu;
        if (bytes >= (64u << 10)) nx::BindStream(first & 0x1ffffffcu, bytes);
      }
    }
  }
#endif
  PutSurfaces(device);
  Put(DrawArgs{primitive, startVertex, count, indexed ? 1u : 0u, startIndex});
  PutDrawCopies(device, indexed);
  SendRecord();
}

namespace {
thread_local bool t_inlineUnblended = false;
thread_local bool t_resolvesSkipped = false;
}  // namespace

void SetInlineDrawsUnblended(bool on) {
  t_inlineUnblended = on;
}

void SetResolvesSkipped(bool on) {
  t_resolvesSkipped = on;
}

bool ResolvesSkipped() {
  return t_resolvesSkipped;
}

void OnBeginVertices(uint32_t device, uint32_t primitive, uint32_t vertexCount, uint32_t stride,
                     uint32_t vertexData) {
  g_lastDevice = device;
  // (SetInlineDrawsUnblended) The draw's state is read from the device's registers in this call: the first
  // target's blend control (RB_BLENDCONTROL0, 0x2201) as "source, as it is" for it, then as the game had it.
  struct Unblended {
    uint8_t* reg = nullptr;
    uint8_t kept[4];
    explicit Unblended(uint32_t device) {
      if (t_inlineUnblended) {
        static constexpr uint8_t kSourceOnly[4] = {0x00, 0x01, 0x00, 0x01};
        reg = guest::Virtual(device + 0x2934 + 4);
        std::memcpy(kept, reg, 4);
        std::memcpy(reg, kSourceOnly, 4);
      }
    }
    ~Unblended() {
      if (reg) {
        std::memcpy(reg, kept, 4);
      }
    }
  } unblended(device);
  std::unique_lock lock(g_worker.producer);
  if (!Recording()) {
    lock.unlock();
    RunBeginVertices(device, primitive, vertexCount, stride, vertexData);
    return;
  }
  if (!vertexData) {
    return;
  }
  FlushInline();
  BeginInline(device,
              InlineArgs{primitive, 0, vertexCount, vertexCount, 0, 0, stride, vertexCount * stride, 0},
              vertexData, 0);
}

void OnBeginIndexedVertices(uint32_t device, uint32_t primitive, uint32_t baseVertex,
                            uint32_t vertexCount, uint32_t indexCount, bool wideIndices,
                            uint32_t stride, uint32_t indexData, uint32_t vertexData) {
  std::unique_lock lock(g_worker.producer);
  if (!Recording()) {
    lock.unlock();
    RunBeginIndexedVertices(device, primitive, baseVertex, vertexCount, indexCount, wideIndices,
                            stride, indexData, vertexData);
    return;
  }
  if (!vertexData || !indexData) {
    return;
  }
  FlushInline();
  BeginInline(device,
              InlineArgs{primitive, baseVertex, vertexCount, indexCount, 1, wideIndices ? 1u : 0u,
                         stride, vertexCount * stride, indexCount * (wideIndices ? 4u : 2u)},
              vertexData, indexData);
}

}  // namespace ng2::video
