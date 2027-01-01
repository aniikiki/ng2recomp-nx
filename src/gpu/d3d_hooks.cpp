// ng2 - Ninja Gaiden II static recompilation
//
// Hooks on the game's D3D library (XDK 2.0.6683; addresses and signatures in
// docs/d3d-map-*.md). With the native renderer the original still runs, so
// the D3D library's bookkeeping stays intact; the renderer reads the device
// state at these points, and native_gpu.cpp does the GPU side the game can see
// (fences, callbacks, the flip). Otherwise they only call the original.

#include <algorithm>
#include <climits>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <thread>

#include <mutex>
#include <string>
#include <unordered_set>
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#pragma comment(lib, "synchronization.lib")
#elif defined(__linux__)
#include <linux/futex.h>
#include <sys/syscall.h>
#include <sys/prctl.h>
#include <unistd.h>
#include <ctime>
#endif
#include <rex/hook.h>
#include <rex/ppc/intrinsics.h>
#include <rex/runtime.h>
#include <rex/system/xmemory.h>
#include <rex/logging.h>

#include "guest.h"
#include "native_gpu.h"
#include "video.h"
#include "win_display.h"
#include "../high_fps/high_fps.h"
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
#include "packaging/switch/diagnostics.h"
#include "packaging/switch/frame_checks.h"
#include "packaging/switch/native.h"
#include "packaging/switch/native_draw.h"
#include "packaging/switch/asset_pages.h"

// TU3 XGOffsetResourceAddress also fixes up packed vertex fetches.
// The descriptor is valid on this thread after relocation.
REX_EXTERN(__imp__sub_838828E0);
REX_HOOK_RAW(sub_838828E0) {
  const uint32_t object = ctx.r3.u32, allocation = ctx.r4.u32;
  __imp__sub_838828E0(ctx, base);
  const auto load = ng2::nx::TextureLoad();
  if (object && allocation) {
    const auto type = ng2::guest::Load32(object);
    if (type == 1u) ng2::video::OnVertexRelocated(object, allocation, load);
    else if (type == ng2::nx::AssetPages::indexType)
      ng2::video::OnIndexRelocated(object, load);
  }
}

// TU3 XGOffsetBaseTextureAddress. Keep the guest's relocation intact and
// pass only the resulting descriptor to the renderer. Streaming also
// relocates packs during play, long after the original loading screen.
REX_EXTERN(__imp__sub_83882878);
REX_HOOK_RAW(sub_83882878) {
  const uint32_t tex = ctx.r3.u32;
  __imp__sub_83882878(ctx, base);
  if ((ng2::nx::TextureLoad() & 1u) || ng2::nx::StreamingTextures() ||
      ng2::nx::PreparingChapter() || ng2::nx::PreparingMission())
    ng2::video::OnTextureRelocated(tex);
}
#endif

namespace {

struct Counters {
  std::atomic<uint32_t> draws{0};
  std::atomic<uint32_t> clears{0};
  std::atomic<uint32_t> resolves{0};
  std::atomic<uint32_t> swaps{0};
};
Counters g_counters;
std::chrono::steady_clock::time_point g_lastReport = std::chrono::steady_clock::now();

// NG2_D3D_STATS=1: log D3D call counts once a second.
bool StatsEnabled() {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  return ng2::nx::perfEnabled;
#else
  static const bool enabled = [] {
    const char* v = std::getenv("NG2_D3D_STATS");
    return v && v[0] == '1';
  }();
  return enabled;
#endif
}

void ReportStats() {
  auto now = std::chrono::steady_clock::now();
  if (now - g_lastReport < std::chrono::seconds(1)) {
    return;
  }
  g_lastReport = now;
  REXLOG_INFO("d3d: {} swaps, {} draws, {} clears, {} resolves in the last second",
              g_counters.swaps.exchange(0), g_counters.draws.exchange(0),
              g_counters.clears.exchange(0), g_counters.resolves.exchange(0));
}


// NG2_DRAW_STACKS=1: each distinct chain of guest callers that leads to a
// draw, logged once (return addresses: the caller's, then up the stack's
// back chain, where each function saves its LR 8 bytes below its caller's
// frame). Finds what draws a picture the 2D pass doesn't.
void LogDrawStack(PPCContext& ctx, const char* kind) {
#ifdef __SWITCH__
  // Desktop-only stack tracing should never poll environment settings on NX.
  return;
#endif
  static const bool on = std::getenv("NG2_DRAW_STACKS") != nullptr;
  // NG2_TRACE_STACKS=1: the chain goes on each draw's trace line too.
  static const bool traced = std::getenv("NG2_TRACE_STACKS") != nullptr;
  if (!on && !traced) {
    return;
  }
  static std::mutex mutex;
  static std::unordered_set<std::string> seen;
  std::string key = fmt::format("{:08X}", uint32_t(ctx.lr));
  auto* memory = rex::Runtime::instance()->memory();
  auto readable = [&](uint32_t address) {
    uint32_t protect = 0;
    auto* heap = memory->LookupHeap(address);
    return heap && heap->QueryProtect(address, &protect) &&
           (protect & rex::memory::kMemoryProtectRead);
  };
  uint32_t sp = ctx.r1.u32;
  for (int depth = 0; depth < 10 && sp && readable(sp); depth++) {
    uint32_t next = ng2::guest::Load32(sp);
    if (!next || next <= sp || next - sp > 0x100000 || !readable(next - 8)) {
      break;
    }
    key += fmt::format(" {:08X}", ng2::guest::Load32(next - 8));
    sp = next;
  }
  if (traced) {
    ng2::video::NoteDrawStack(key);
  }
  if (!on) {
    return;
  }
  std::lock_guard lock(mutex);
  if (seen.insert(key).second) {
    REXLOG_INFO("draw stack {}: {}", kind, key);
  }
}

}  // namespace

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
// SetTexture. Keep the resource retirement queue and unbinding on TU3's
// path. A normal rebind only stamps the old resource, if present.
REX_EXTERN(__imp__sub_83759978);
REX_HOOK_RAW(sub_83759978) {
  using namespace ng2::guest;
  const uint32_t dev = ctx.r3.u32, slot = ctx.r4.u32, tex = ctx.r5.u32;
  if (!ng2::nx::NativeEnabled() || !tex || slot >= 26) {
    __imp__sub_83759978(ctx, base);
    return;
  }
  auto* device = Virtual(dev);
  const uint32_t object = dev + 12536 + slot * 4;
  const uint32_t previous = Load32(object);
  const uint32_t stamp = previous ? Load32(dev + 10908) : 0;
  if (previous && !stamp && (Load32(dev + 10912) & Load32(previous))) {
    __imp__sub_83759978(ctx, base);
    return;
  }
  auto* dst = device + 0x480 + 24 * slot;
  const auto binding = ng2::nx::BindTexture(dst, Virtual(tex + 28),
      device[11942 + slot], device[11968 + slot]);
  const uint64_t mask = Load64(dev + 24) | ctx.r6.u64;
#ifdef NG2_NX_SMOKE
  if (ng2::nx::CompareNative()) {
    static thread_local uint64_t checked;
    __imp__sub_83759978(ctx, base);
    ng2::nx::Compared("texture", checked, Load32(object) == tex && Load64(dev + 24) == mask &&
        (!stamp || Load32(previous + 8) == stamp) && ctx.r3.u32 == binding.minMip &&
        !std::memcmp(dst, binding.data, sizeof(binding.data)));
    if (ng2::nx::checkIssuer.pass) ng2::nx::BindCheck(binding.data[1]);
    return;
  }
#endif
  std::memcpy(dst, binding.data, sizeof(binding.data));
  if (ng2::nx::checkIssuer.pass) ng2::nx::BindCheck(binding.data[1]);
  Store64(dev + 24, mask);
  Store32(object, tex);
  if (stamp) Store32(previous + 8, stamp);
  ctx.r3.u64 = binding.minMip;
}

// TU3 uploads vec4s without changing their byte order. Do not use memcpy
// for overlapping spans or for the guest's aligned-down destination case.
REX_EXTERN(__imp__sub_83760980);
REX_HOOK_RAW(sub_83760980) {
  using namespace ng2::guest;
  const uint32_t dev = ctx.r3.u32, reg = ctx.r4.u32, src = ctx.r5.u32, n = ctx.r6.u32;
  const uint32_t dst = dev + 0x780u + reg * 16, size = n * 16;
  if (!ng2::nx::NativeEnabled() || (dev & 15) || !n || n > 256 || reg > 256 - n ||
      !src || uint64_t(src) + size > 0xe0000000u || uint64_t(dev) + 0x1780 > 0xe0000000u ||
      (src < dst + size && dev < src + size)) {
    __imp__sub_83760980(ctx, base);
    return;
  }
  const auto mask = Load64(dev) | ctx.r7.u64;
#ifdef NG2_NX_SMOKE
  if (ng2::nx::CompareNative()) {
    static thread_local uint64_t checked = 0;
    __imp__sub_83760980(ctx, base);
    ng2::nx::Compared("vs-copy", checked, Load64(dev) == mask &&
                      std::memcmp(Virtual(dst), Virtual(src), size) == 0);
    return;
  }
#endif
  std::memcpy(Virtual(dst), Virtual(src), size);
  ng2::nx::AssetPages::guestWrite(base, dst, size);
  Store64(dev, mask);
}

REX_EXTERN(sub_837687A8);
REX_EXTERN(sub_837672D8);
REX_EXTERN(sub_8375FB58);
namespace {
template <bool Indexed, typename Original>
uint32_t SubmitDraw(PPCContext& ctx, uint8_t* base, Original original, uint32_t dev,
                    uint32_t primitive, uint32_t start, uint32_t count, uint32_t first) {
  using namespace ng2::guest;
  // The five dirty masks and all of the TU3 device fields referenced
  // here are in the same virtual segment. Resolve its host address once.
  // The shader binder and ring rollover can still change the fields.
  constexpr uint32_t last = 13168 + sizeof(uint32_t) - 1;
  if (dev > 0xffffffffu - last || (dev < 0xe0000000u && dev + last >= 0xe0000000u) ||
      (dev < 0xffd00000u && dev + last >= 0xffd00000u)) {
    original(ctx, base);
    return ~0u;
  }
  auto* device = Virtual(dev);
  const auto word32 = [device](uint32_t offset) {
    uint32_t value;
    std::memcpy(&value, device + offset, sizeof(value));
    return rex::byte_swap(value);
  };
  const auto word64 = [device](uint32_t offset) {
    uint64_t value;
    std::memcpy(&value, device + offset, sizeof(value));
    return rex::byte_swap(value);
  };
  const auto clearMask = [device](uint32_t offset) {
    std::memset(device + offset, 0, sizeof(uint64_t));
  };
  const auto setCursor = [device](uint32_t cursor) {
    auto value = rex::byte_swap(cursor);
    std::memcpy(device + 48, &value, sizeof(value));
  };
  uint32_t cursor = word32(48);
  if (!ng2::nx::NativeEnabled() || !ng2::video::IsNativeRenderer() ||
      !ng2::nx::SimpleDraw(count, cursor, word32(56), device[10940]) ||
      (Indexed && !word32(12428))) {
    original(ctx, base);
    return ~0u;
  }
  // Snapshot all five masks together, as in both TU3 draw entry points.
  const uint64_t fetch = word64(24);
  const uint32_t blocks = ng2::nx::FetchBlocks(uint32_t(fetch));
  auto make = [&] {
    const uint32_t ib = Indexed ? word32(12428) : 0;
    const uint8_t mode = device[12179];
    return ng2::nx::MakePacket(Indexed, primitive, start, count, first,
        Indexed ? Load32(ib) : 0, Indexed ? Load32(ib + 24) : 0, mode, device[12114 + mode]);
  };
#ifdef NG2_NX_SMOKE
  if (ng2::nx::CompareNative()) {
    static thread_local uint64_t checked = 0;
    // The shader binder may have emitted its own packets or wrapped the ring.
    original(ctx, base);
    const auto packet = make();
    const auto at = ctx.r3.u32;
    ng2::nx::Compared(Indexed ? "indexed" : "vertices", checked,
        word32(48) == at + packet.bytes - 4 &&
        std::memcmp(Virtual(at), packet.data, packet.bytes) == 0);
    return blocks;
  }
#endif
  const auto vs = word64(0), ps = word64(8), misc = word64(32);
  auto state = word64(16);
  if (vs) { ng2::video::OnDirtyFloatConstants(dev, vs, dev + 0x780); clearMask(0); }
  if (ps) { ng2::video::OnDirtyFloatConstants(dev, ps, dev + 0x1780); clearMask(8); }
  // Preserve shader binding, resource references and ring rollover. Only
  // bypass the dirty-register packet writers the native renderer ignores.
  if (state) {
    if (state & 0x1e0000) {
      ctx.r4.u64 = state;
      sub_837687A8(ctx, base);
      state = ctx.r3.u64;
    }
    const auto enabled = word64(40);
    if (state & enabled) {
      using Writer = ng2::nx::DrawStatePacket;
      const auto head = word32(48), end = word32(56);
      if (head && !(head & 3) && head <= end && end - head >= Writer::maxBytes &&
          (!(state & 0x100) || !(device[10943] & 0x20))) {
        const auto bytes = Writer::write(Virtual(head + 4), state, enabled,
                                        word32);
        if (bytes) {
          ng2::nx::AssetPages::guestWrite(base, head + 4, bytes);
          setCursor(head + bytes);
        }
      } else {
        ctx.r3.u64 = dev;
        ctx.r4.u64 = state;
        ctx.r5.u64 = word32(10560);
        sub_837672D8(ctx, base);
      }
    }
    clearMask(16);
  }
  if (fetch) clearMask(24);
  if (misc) clearMask(32);
  cursor = word32(48);
  if (cursor > word32(56)) {
    ctx.r3.u64 = dev;
    sub_8375FB58(ctx, base);
    cursor = ctx.r3.u32;
  }
  const auto packet = make();
  std::memcpy(Virtual(cursor + 4), packet.data, packet.bytes);
  ng2::nx::AssetPages::guestWrite(base, cursor + 4, packet.bytes);
  setCursor(cursor + packet.bytes);
  ng2::nx::AssetPages::guestWrite(base, dev, 52);
  ctx.r3.u64 = cursor + 4;
  return blocks;
}
}  // namespace
#endif

// DrawVertices(dev, prim type, start vertex, vertex count)
REX_EXTERN(__imp__sub_83761EA8);
REX_HOOK_RAW(sub_83761EA8) {
  if (StatsEnabled()) g_counters.draws++;
  LogDrawStack(ctx, "vertices");
  uint32_t device = ctx.r3.u32, primitive = ctx.r4.u32, start = ctx.r5.u32, count = ctx.r6.u32;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  const auto blocks = SubmitDraw<false>(ctx, base, __imp__sub_83761EA8, device, primitive, start, count, 0);
#else
  constexpr auto blocks = ~0u;
  __imp__sub_83761EA8(ctx, base);
#endif
  if (ng2::video::IsNativeRenderer()) {
    ng2::video::OnDraw(device, primitive, start, count, false, 0, blocks);
  }
}

// DrawIndexedVertices(dev, prim type, base vertex, start index, index count)
REX_EXTERN(__imp__sub_83762290);
REX_HOOK_RAW(sub_83762290) {
  if (StatsEnabled()) g_counters.draws++;
  LogDrawStack(ctx, "indexed");
  uint32_t device = ctx.r3.u32, primitive = ctx.r4.u32, baseVertex = ctx.r5.u32;
  uint32_t startIndex = ctx.r6.u32, count = ctx.r7.u32;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  const auto blocks = SubmitDraw<true>(ctx, base, __imp__sub_83762290, device, primitive, baseVertex, count, startIndex);
#else
  constexpr auto blocks = ~0u;
  __imp__sub_83762290(ctx, base);
#endif
  if (ng2::video::IsNativeRenderer()) {
    ng2::video::OnDraw(device, primitive, baseVertex, count, true, startIndex, blocks);
  }
}

// BeginVertices(dev, prim type, vertex count, stride) -> vertex data
REX_EXTERN(__imp__sub_837614D8);
REX_HOOK_RAW(sub_837614D8) {
  if (StatsEnabled()) g_counters.draws++;
  LogDrawStack(ctx, "begin");
  uint32_t device = ctx.r3.u32, primitive = ctx.r4.u32, count = ctx.r5.u32, stride = ctx.r6.u32;
  __imp__sub_837614D8(ctx, base);
  if (ng2::video::IsNativeRenderer()) {
    ng2::video::OnBeginVertices(device, primitive, count, stride, ctx.r3.u32);
  }
}

// BeginIndexedVertices(dev, prim type, base vertex, vertex count, index
// count, index format, stride, &indices, [stack] &vertices)
REX_EXTERN(__imp__sub_83761978);
REX_HOOK_RAW(sub_83761978) {
  if (StatsEnabled()) g_counters.draws++;
  LogDrawStack(ctx, "begin-indexed");
  uint32_t device = ctx.r3.u32, primitive = ctx.r4.u32, baseVertex = ctx.r5.u32;
  uint32_t vertexCount = ctx.r6.u32, indexCount = ctx.r7.u32, indexFormat = ctx.r8.u32;
  uint32_t stride = ctx.r9.u32, indexDataOut = ctx.r10.u32;
  uint32_t vertexDataOut = ng2::guest::Load32(ctx.r1.u32 + 84);  // 9th argument
  __imp__sub_83761978(ctx, base);
  if (ng2::video::IsNativeRenderer() && ctx.r3.s32 >= 0 && indexDataOut && vertexDataOut) {
    ng2::video::OnBeginIndexedVertices(device, primitive, baseVertex, vertexCount, indexCount,
                                       (indexFormat & 4) != 0, stride,
                                       ng2::guest::Load32(indexDataOut),
                                       ng2::guest::Load32(vertexDataOut));
  }
}

// CreateVertexShader(const DWORD* function) -> D3DVertexShader*
REX_EXTERN(__imp__sub_83760F18);
REX_HOOK_RAW(sub_83760F18) {
  uint32_t container = ctx.r3.u32;
  __imp__sub_83760F18(ctx, base);
  if (ng2::video::IsNativeRenderer()) {
    ng2::video::OnCreateShader(ctx.r3.u32, container, false);
  }
}

// CreatePixelShader(const DWORD* function) -> D3DPixelShader*
REX_EXTERN(__imp__sub_83760B50);
REX_HOOK_RAW(sub_83760B50) {
  uint32_t container = ctx.r3.u32;
  __imp__sub_83760B50(ctx, base);
  if (ng2::video::IsNativeRenderer()) {
    ng2::video::OnCreateShader(ctx.r3.u32, container, true);
  }
}

// Clear(dev, count, rects, flags, color, f1 z, stencil)
REX_EXTERN(__imp__sub_8375E2E0);
REX_HOOK_RAW(sub_8375E2E0) {
  if (StatsEnabled()) g_counters.clears++;
  // The float takes r8's slot, so stencil comes in r9.
  uint32_t device = ctx.r3.u32, count = ctx.r4.u32, rects = ctx.r5.u32, flags = ctx.r6.u32;
  uint32_t color = ctx.r7.u32, stencil = ctx.r9.u32;
  float z = float(ctx.f1.f64);
  // The game builds the rects below its stack pointer, where the call itself
  // writes: copy them first.
  int32_t rectData[ng2::video::kMaxClearRects][4];
  if (!rects) {
    count = 0;
  } else if (count > ng2::video::kMaxClearRects) {
    // More than we keep: their bounding box (more cleared, nothing left stale).
    int32_t box[4] = {INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN};
    for (uint32_t i = 0; i < count; i++) {
      box[0] = std::min(box[0], ng2::guest::LoadS32(rects + i * 16));
      box[1] = std::min(box[1], ng2::guest::LoadS32(rects + i * 16 + 4));
      box[2] = std::max(box[2], ng2::guest::LoadS32(rects + i * 16 + 8));
      box[3] = std::max(box[3], ng2::guest::LoadS32(rects + i * 16 + 12));
    }
    std::copy(box, box + 4, rectData[0]);
    count = 1;
  } else {
    for (uint32_t i = 0; i < count; i++) {
      for (uint32_t j = 0; j < 4; j++) {
        rectData[i][j] = ng2::guest::LoadS32(rects + i * 16 + j * 4);
      }
    }
  }
  __imp__sub_8375E2E0(ctx, base);
  if (ng2::video::IsNativeRenderer()) {
    ng2::video::OnClear(device, count, rectData, flags, color, z, stencil);
  }
}

// Resolve(dev, flags, src rect, dest texture, dest point, level, slice,
// clear color, f1 clear z, [stack] stencil, params)
REX_EXTERN(__imp__sub_83762CF8);
REX_HOOK_RAW(sub_83762CF8) {
  if (ng2::video::ResolvesSkipped()) {
    return;
  }
  if (StatsEnabled()) g_counters.resolves++;
  uint32_t device = ctx.r3.u32, flags = ctx.r4.u32, rect = ctx.r5.u32, texture = ctx.r6.u32;
  uint32_t point = ctx.r7.u32, clearColor = ctx.r10.u32;
  float clearZ = float(ctx.f1.f64);
  // 10th argument on the caller's stack (the float takes the 9th slot).
  uint32_t clearStencil = ng2::guest::Load32(ctx.r1.u32 + 92);
  __imp__sub_83762CF8(ctx, base);
  if (ng2::video::IsNativeRenderer()) {
    ng2::video::OnResolve(device, flags, rect, texture, point, clearColor, clearZ, clearStencil);
  }
}

// InsertFence(dev, command buffer) -> command buffer
REX_EXTERN(__imp__sub_8375F810);
REX_HOOK_RAW(sub_8375F810) {
  if (ng2::video::IsNativeRenderer()) {
    ng2::gpu::OnInsertFence(ctx.r3.u32);
  }
  __imp__sub_8375F810(ctx, base);
}

// Generic resource unlock(resource, base, mip): decrements the lock count in Common and, on the
// last unlock, flushes dirty BaseFlush/MipFlush ranges for CPU-cached resources (docs/d3d-map-a.md,
// TU0 8373E848). Write-combined textures leave BaseFlush at 0xFFFF0000, so any texture's final
// unlock marks it to be re-hashed on its next draw instead of waiting for kTextureRecheckFrames
// (XUI's glyph atlas on a ninja scroll, #218).
REX_EXTERN(__imp__sub_83763FD0);
REX_HOOK_RAW(sub_83763FD0) {
  uint32_t resource = 0, texBase = 0, preCommon = 0;
  if (ng2::video::IsNativeRenderer() && ctx.r3.u32 && ctx.r4.u32) {
    preCommon = ng2::guest::Load32(ctx.r3.u32);
    // D3DCOMMON_TYPE_TEXTURE == 3 (bits 0-3).
    if ((preCommon & 0xFu) == 3u) {
      resource = ctx.r3.u32;
      texBase = ctx.r4.u32;
    }
  }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  const uint32_t indexBase = (preCommon & 0xfu) == 2u ? ctx.r4.u32 : 0;
#endif
  __imp__sub_83763FD0(ctx, base);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (indexBase) ng2::video::OnIndexWrite(indexBase);
#endif
  // Lock count (bits 8-11) transitioned to 0 (checked post-call too in case two unlocks raced).
  if (texBase && ((preCommon & 0xF00u) == 0x100u || (ng2::guest::Load32(resource) & 0xF00u) == 0u)) {
    ng2::video::OnTextureUnlock(texBase);
  }
}

// The callback handshake(dev, command buffer, flags, callback, argument) ->
// command buffer: a CPU callback when the GPU gets there.
REX_EXTERN(__imp__sub_8375FD30);
REX_HOOK_RAW(sub_8375FD30) {
  if (ng2::video::IsNativeRenderer()) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    // Capture the script's first request before interpolation is enabled.
    // Leave the first flip and all ordinary gameplay handshakes untouched.
    if (ctx.r6.u32 == 0x8376A380u && !ng2::high_fps::IsActive() && ng2::nx::OpeningActive())
      ng2::high_fps::NoteD3dPresentInterval((ctx.r7.u32 >> 8) & 0xFu);
#endif
    if (ng2::high_fps::IsActive() && ctx.r6.u32 == 0x8376A380u) {
      const uint32_t interval = (ctx.r7.u32 >> 8) & 0xFu;
      ng2::high_fps::NoteD3dPresentInterval(interval);
      if (!ng2::high_fps::IsVfrActive() && interval != 0 && ng2::high_fps::SinglePassHeld() &&
          ng2::high_fps::Vblank120Active()) {
        // The tick's only pass (high_fps.h: HoldSinglePassThisTick) waits for all of them: the display's
        // vblanks come at twice the game's here, one a pass, and with the game's own interval this tick took
        // half its time. (The game's interval doubled: the pass count may not be raised for a 30 fps tick yet.)
        const uint64_t passes = std::min<uint32_t>(std::max(interval * 2u, ng2::high_fps::SubFrameCount()), 15u);
        ctx.r7.u64 = (ctx.r7.u64 & ~0xF00ull) | (passes << 8);
      } else if (ng2::high_fps::IsVfrActive() ||
          (interval >= 2u && ng2::high_fps::SubFrameIndex() + 1u < 4u)) {
        // Force r28 = 0 (D3DPRESENT_INTERVAL_IMMEDIATE) in sub_8376A380 without
        // mutating guest device+13580 across threads. In Fixed-120 R=4 30fps
        // sections, keep the interval on Pass 3 so sub_8376A380 paces 30 Hz.
        ctx.r7.u64 &= ~0xF00ull;
      }
    }
    ng2::gpu::OnCallbackHandshake(ctx.r3.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32);
  }
  __imp__sub_8375FD30(ctx, base);
}

// The flip(dev, no wait): its handshake (the swap callback) comes from inside.
REX_EXTERN(__imp__sub_8376A518);
REX_HOOK_RAW(sub_8376A518) {
  uint32_t device = ctx.r3.u32, noWait = ctx.r4.u32;
  bool native = ng2::video::IsNativeRenderer();
  if (native && ng2::high_fps::IsVfrActive()) {
    noWait = 1;
    ctx.r4.u64 = 1;
  }
  if (native) {
    ng2::gpu::OnFlipBegin(device, noWait);
  }
  __imp__sub_8376A518(ctx, base);
  if (native) {
    ng2::gpu::OnFlipWait(device, noWait);
  }
}

// D3D's writers of dirty state into its command stream (r3 device): the
// registers by mask from r6 (the bool/loop constants among them), the float
// constants, the user clip planes (r4 mask of 6, from device +10272; the
// renderer has none) and the fetch constants (r4 dirty mask, from device +1152). Runs of them are
// copied as packets and the stream's write pointer (device +48) moved on;
// they call only the packet writer (83767020) and the stream's make-room
// (8375FB58). With no GPU emulation nothing reads the stream and the renderer
// reads the device's own copies: skipped. The callers reload r3 and read no
// result.
REX_EXTERN(__imp__sub_83767670);
REX_HOOK_RAW(sub_83767670) {
  if (!ng2::video::IsNativeRenderer()) {
    __imp__sub_83767670(ctx, base);
  }
}
REX_EXTERN(__imp__sub_83767A10);
REX_HOOK_RAW(sub_83767A10) {
  if (!ng2::video::IsNativeRenderer()) {
    __imp__sub_83767A10(ctx, base);
  } else {
    ng2::video::OnDirtyFloatConstants(ctx.r3.u32, ctx.r4.u64, ctx.r6.u32);
  }
}
REX_EXTERN(__imp__sub_83767730);
REX_HOOK_RAW(sub_83767730) {
  if (!ng2::video::IsNativeRenderer()) {
    __imp__sub_83767730(ctx, base);
  }
}
REX_EXTERN(__imp__sub_837678B0);
REX_HOOK_RAW(sub_837678B0) {
  if (!ng2::video::IsNativeRenderer()) {
    __imp__sub_837678B0(ctx, base);
  }
}

// Swap: the frame is done.
//
// sub_8376E028, a D3D loop the game runs on another thread while it waits
// (the Game Over screen: there the game makes a frame every 2 vblanks), swaps
// the last front buffer again each time round (returning to 8376E0C4). On the
// console that shows the same picture; here each is a present of its own, on
// a clock of its own between the game's frames: frame times of 3 ms, then 30,
// and with V-Sync On refreshes taken from the game's frames (#13). Those are
// left to the guest while the game is presenting its own frames, and only
// reach the screen after a wait of over 100 ms without one.
REX_EXTERN(__imp__sub_8376AA48);
REX_HOOK_RAW(sub_8376AA48) {
  constexpr uint32_t kKeepAlive = 0x8376E0C4;
  static std::atomic<int64_t> lastGameSwapNs{0};
  if (StatsEnabled()) g_counters.swaps++;
  uint32_t device = ctx.r3.u32, frontBuffer = ctx.r4.u32;
  int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count();
  const bool keepAlive = uint32_t(ctx.lr) == kKeepAlive;
  bool repeat = keepAlive &&
                now - lastGameSwapNs.load(std::memory_order_relaxed) < 100'000'000;
  if (!keepAlive) {
    lastGameSwapNs.store(now, std::memory_order_relaxed);
  }
  // Input Latency Low and Lowest: the frame goes to the screen before the D3D
  // library's Swap, not after. Swap first waits for the last flip's vblank,
  // 13-14 ms with the frame already drawn (pad to present 33 -> 20 ms at
  // 60 fps); the wait still paces the game. Original presents after it.
  const bool late = !ng2::video::PresentsBeforeSwapWait();
  const bool present = ng2::video::IsNativeRenderer() && !repeat;
  if (present && !late) {
    ng2::video::OnSwap(device, frontBuffer, keepAlive);
  }
  __imp__sub_8376AA48(ctx, base);
  if (present && late) {
    ng2::video::OnSwap(device, frontBuffer, keepAlive);
  }
  if (StatsEnabled()) {
    ReportStats();
  }
}

// The D3D library's waits for the GPU: each fills a wait block (with the
// time base at +20 when it starts) and calls sub_8375E588 until the GPU's
// read pointer passes a fence (1: still waiting). The console spins here; on
// a PC that's a whole core busy until the next vblank. Each step is 32 delay
// hints (rex::ppc::SpinBackoff), which would yield after 50 us of a wait
// (~170k yields a second on the render thread): here they only pause, and
// once a wait has gone on for 100 us each step sleeps 200 us (Linux: with a
// timer slack of 1 us, so a sleep ends close to when asked). In play these are
// one wait a frame of many milliseconds (the next frame's), so a wait ends at
// most a sleep late, once a frame. A wait is told apart from the next by
// that time stamp (they end on the read pointer, not on a step's 0).
REX_EXTERN(__imp__sub_8375E588);
REX_HOOK_RAW(sub_8375E588) {
  thread_local uint32_t lastStamp = 0;
  thread_local int64_t lastNs = 0, startNs = 0;
  thread_local bool first = true;
#if defined(__linux__)
  thread_local bool slack = (prctl(PR_SET_TIMERSLACK, 1000UL, 0UL, 0UL, 0UL), true);
  (void)slack;
#endif
  uint32_t stamp = ng2::guest::Load32(ctx.r3.u32 + 20);
  const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
  if (stamp != lastStamp || first) {
    lastStamp = stamp;
    startNs = nowNs;
    first = false;
  } else {
    ng2::video::NoteWait(ng2::video::WaitKind::kFence, nowNs - lastNs);  // (NG2_PROFILE)
  }
  lastNs = nowNs;
  rex::ppc::SetSpinBackoffQuiet(true);
  __imp__sub_8375E588(ctx, base);
  rex::ppc::SetSpinBackoffQuiet(false);
  if (ctx.r3.u32 != 0 && nowNs - startNs > 100'000) {
#if defined(_WIN32)
    // (Sleep is a millisecond or more: the high-resolution timer, or a yield
    // where there is none)
    if (ng2::video::PreciseSleepAvailable()) {
      ng2::video::PreciseSleepNs(200'000);
    } else {
      std::this_thread::yield();
    }
#else
    std::this_thread::sleep_for(std::chrono::microseconds(200));
#endif
  }
}

// A wait at the barrier over 2 ms, logged when it happens (at most one line a
// second; the ones in between are counted into the next line): a thread kept
// waiting that long is a pass the sound can't afford (one is ~5 ms of audio).
static void NoteBarrierWait(std::chrono::steady_clock::duration waited) {
  using namespace std::chrono;
  static std::atomic<uint32_t> skipped{0};
  static std::atomic<int64_t> last_report_ns{0};
  const double ms = duration<double, std::milli>(waited).count();
  if (ms < 2.0) {
    return;
  }
  const int64_t now = duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
  int64_t last = last_report_ns.load();
  if (now - last >= 1'000'000'000 && last_report_ns.compare_exchange_strong(last, now)) {
    REXLOG_WARN("audio barrier: waited {:.1f} ms ({} more over 2 ms since the last line)", ms,
                skipped.exchange(0));
  } else {
    skipped++;
  }
}

// The audio engine's barrier (XAudio2's voice processing, sub_83774800): each
// thread taking part sets its processor's byte in an 8-byte mask and waits
// until the mask holds all of them; the first to see that cleared it, and a
// waiting thread only left on seeing the mask whole or cleared. If the OS
// paused it right then, the other thread could clear the mask and set its
// byte again for the next pass first, leaving both waiting for good (the
// sound stops; on the console the hardware threads aren't paused). Here only
// the lowest-numbered thread taking part clears the mask, a byte at a time and
// its own last, and the others leave once their own byte is cleared: a byte is
// only cleared by a completed barrier and only set again by its own thread
// after that. Byte accesses only: the mask needn't be 8-byte aligned, and an
// 8-byte lock across a cache line would be a split lock.
// XAudio2's engine setup (sub_83774040: r4 -> its parameters, byte 2 the
// processor mask, a worker thread per bit; 0 means 0x10, one worker on
// hardware thread 4). NG2 asks for 0x30, two workers that meet at the barrier
// below every pass; on a busy 4-core PC one is nearly always late and the
// sound runs dry (#39). NG2_AUDIO_ONE_THREAD=1: one worker does the passes.
REX_EXTERN(__imp__sub_83774040);
REX_HOOK_RAW(sub_83774040) {
  uint8_t* mask = ng2::guest::Virtual(ctx.r4.u32 + 2);
  const char* overrideWorkers = std::getenv("NG2_AUDIO_ONE_THREAD");
  bool one = overrideWorkers && overrideWorkers[0] == '1';
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  // TU3's two workers spin against one another on every mix pass. Leave
  // the other two application cores available for game and rendering work.
  if (!overrideWorkers && *mask == 0x30) one = true;
#endif
  REXLOG_INFO("audio: XAudio2 processor mask {:#04x}{}", *mask,
              one ? ", one worker instead (NG2_AUDIO_ONE_THREAD)" : "");
  if (one) {
    *mask = 0x10;
  }
  __imp__sub_83774040(ctx, base);
}

// Threads asleep in the barrier below: a store wakes anyone only when there
// are some (a wake with nobody asleep can still be a system call under Wine).
// Both sides are sequentially consistent, so either the store sees the count
// or the sleeper's check sees the store.
static std::atomic<uint32_t> g_barrierSleepers{0};

// Sleeps while *byte holds value, for up to timeout_us (or until woken by
// BarrierWake on that byte, or spuriously: callers check again). The OS's own
// wait, not std::atomic_ref::wait: that has no time limit (a byte changed by
// any other code would leave a thread asleep for good, where the old loop kept
// polling) and needs a newer libstdc++ than older systems carry.
static void BarrierSleep(uint8_t* byte, uint8_t value, uint32_t timeout_us) {
#if defined(_WIN32)
  WaitOnAddress(byte, &value, 1, std::max<DWORD>(1, timeout_us / 1000));
#elif defined(__linux__)
  // A futex is a 4-byte word: the one holding the byte. A change to another
  // byte of it before the kernel compares just returns at once.
  uintptr_t at = reinterpret_cast<uintptr_t>(byte);
  auto* word = reinterpret_cast<uint32_t*>(at & ~uintptr_t(3));
  uint32_t current = __atomic_load_n(word, __ATOMIC_SEQ_CST);
  if (uint8_t(current >> ((at & 3) * 8)) != value) {
    return;
  }
  timespec timeout{0, long(timeout_us) * 1000};
  syscall(SYS_futex, word, FUTEX_WAIT_PRIVATE, current, &timeout, nullptr, 0);
#else
  (void)byte, (void)value, (void)timeout_us;
  std::this_thread::yield();
#endif
}

static void BarrierWake(uint8_t* byte) {
#if defined(_WIN32)
  WakeByAddressAll(byte);
#elif defined(__linux__)
  auto* word = reinterpret_cast<uint32_t*>(reinterpret_cast<uintptr_t>(byte) & ~uintptr_t(3));
  syscall(SYS_futex, word, FUTEX_WAKE_PRIVATE, INT_MAX, nullptr, nullptr, 0);
#else
  (void)byte;
#endif
}

REX_EXTERN(__imp__sub_83774800);
REX_HOOK_RAW(sub_83774800) {
#if defined(_WIN32)
  // NG2_TEST_AUDIO_PRIORITY=1 (#17): XAudio2's workers (the threads that meet
  // here every pass) at a higher priority than the game's other threads, so
  // a CPU too busy for all of them slows the frames instead of the sound.
  static const bool raise = [] {
    const char* v = std::getenv("NG2_TEST_AUDIO_PRIORITY");
    return v && v[0] == '1';
  }();
  thread_local bool raised = false;
  if (raise && !raised) {
    raised = true;
    bool ok = SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST) != 0;
    REXLOG_INFO("audio: worker thread {} at a higher priority{}", GetCurrentThreadId(),
                ok ? "" : " (failed)");
  }
#endif
  // NG2_GAME_AUDIO_BARRIER=1: the game's own barrier (for comparisons).
  static const bool original = [] {
    const char* v = std::getenv("NG2_GAME_AUDIO_BARRIER");
    return v && v[0] == '1';
  }();
  if (original) {
    __imp__sub_83774800(ctx, base);
    return;
  }
  uint32_t engine = ctx.r3.u32;
  if (ng2::guest::Load32(engine + 0x130) == 0) {
    return;
  }
  uint8_t cpu = *ng2::guest::Virtual(ctx.r13.u32 + 0x10C);
  if (cpu >= 6) {
    __imp__sub_83774800(ctx, base);  // not a processor that takes part
    return;
  }
  uint8_t* mask = ng2::guest::Virtual(ctx.r4.u32);
  auto load = [&](uint32_t i) { return __atomic_load_n(mask + i, __ATOMIC_ACQUIRE); };
  // Every store wakes whoever sleeps on that byte (below).
  auto store = [&](uint32_t i, uint8_t v) {
    __atomic_store_n(mask + i, v, __ATOMIC_SEQ_CST);
    if (g_barrierSleepers.load(std::memory_order_seq_cst) != 0) {
      BarrierWake(mask + i);
    }
  };
  auto sleep_while = [&](uint32_t i, uint8_t value) {
    g_barrierSleepers.fetch_add(1, std::memory_order_seq_cst);
    BarrierSleep(mask + i, value, 2000);  // (2 ms: then looks again)
    g_barrierSleepers.fetch_sub(1, std::memory_order_seq_cst);
  };
  // Who takes part, read once as the game does: one byte per processor.
  bool expected[6];
  int clearer = -1;
  for (uint32_t i = 0; i < 6; i++) {
    expected[i] = ng2::guest::Load32(engine + 0x134 + 4 * i) != 0;
    if (expected[i] && clearer < 0) {
      clearer = int(i);
    }
  }
  store(cpu, 1);
  // Spins for a set time, then sleeps until the byte it waits on changes (2 ms
  // at a time, looking again in between):
  // spinning and yielding through a slow pass took about a third of both
  // workers' time, which a 4-core PC needs for the passes themselves (#39).
  // Time, not a count: a pause is about 10 cycles on older Intel CPUs and over
  // 100 on newer ones. NG2_BARRIER_SPIN_US overrides it (for comparisons);
  // NG2_BARRIER_YIELD=1 yields instead of sleeping, as before.
  static const auto spin_time = std::chrono::microseconds([] {
    const char* v = std::getenv("NG2_BARRIER_SPIN_US");
    return v ? std::atoi(v) : 30;
  }());
  static const bool yield_only = [] {
    const char* v = std::getenv("NG2_BARRIER_YIELD");
    return v && v[0] == '1';
  }();
  const auto spin_start = std::chrono::steady_clock::now();
  std::chrono::steady_clock::time_point slow_since{};
  const auto slow = [&] { return slow_since != std::chrono::steady_clock::time_point{}; };
  const auto reportSlow = [&] {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    if (!ng2::nx::perfEnabled) return;
#endif
    if (slow()) NoteBarrierWait(std::chrono::steady_clock::now() - slow_since);
  };
  for (uint32_t spins = 0;; spins++) {
    if (load(cpu) == 0) {
      reportSlow();
      return;  // completed
    }
    // (for the clearer, an expected byte still clear: what it waits on)
    int missing = -1;
    if (int(cpu) == clearer) {
      bool whole = true;
      for (uint32_t i = 0; i < 6; i++) {
        bool set = load(i) != 0;
        whole &= set == expected[i];
        if (expected[i] && !set && missing < 0) {
          missing = int(i);
        }
      }
      if (whole) {
        for (uint32_t i = 0; i < 8; i++) {
          if (i != cpu) {
            store(i, 0);
          }
        }
        store(cpu, 0);
        reportSlow();
        return;
      }
    }
    if (!slow() && (spins & 63) == 0) {
      const auto now = std::chrono::steady_clock::now();
      if (now - spin_start >= spin_time) {
        slow_since = now;
      }
    }
    if (slow()) {
      // Sleeps while the byte holds the value read: own byte still set (a
      // waiter), or the missing one still clear (the clearer). The store
      // that changes it wakes it; one already made returns at once.
      if (yield_only) {
        std::this_thread::yield();
      } else if (int(cpu) != clearer) {
        sleep_while(cpu, 1);
      } else if (missing >= 0) {
        sleep_while(uint32_t(missing), 0);
      } else {
        std::this_thread::yield();  // (a byte set that shouldn't be: as before)
      }
    } else {
#if defined(__x86_64__) || defined(_M_X64)
      __builtin_ia32_pause();
#elif defined(__aarch64__) || defined(_M_ARM64)
      // ISB SY: yield is close to a no-op on most ARM cores; this waits for
      // the pipeline to drain (Rust's core::hint::spin_loop on aarch64).
#if defined(__SWITCH__)
      __asm__ volatile("isb sy" ::: "memory");
#else
      __builtin_arm_isb(15);
#endif
#endif
    }
  }
}
