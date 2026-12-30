// ng2 - Ninja Gaiden II static recompilation
//
// Three of the game's busy-waits, which on the 360 had hardware threads to
// themselves and here hold whole cores: on a 4-core PC they take CPU time
// from the threads they wait for.
//
// The main loop (sub_822F34C0) hands each frame to the render thread, then
// spins until the render thread has taken it (lwz r11 of 0x84C53430 until
// it reads 0): nearly all of the main thread's time on a fast PC.
//
// The render thread (sub_822F16D0) spins the other way, until the main loop
// has handed it the next frame (0x84C53430, then 0x84C53434, set): nearly a
// whole core whenever the main loop is the slower one, the usual case on a
// busy 4-core PC, where it starved the audio threads (#39).
//
// The render thread's frame limiter (sub_822F0BF8) spins until the vblank
// count (0x84C55B50, from the vblank interrupt) is the word at 0x84C5342C
// past where it started, with the PowerPC low-priority hint in the loop.
//
// When the game asks for fewer frames than vblanks (the word at 0x84C5342C:
// 2 on the game over screen), the limiter reads the count (sub_822F02D8)
// once to start, then until it has moved on by that many. On the console the
// frame's work before it fits in a vblank, so it starts in the vblank the
// last wait ended in and every frame takes exactly 2. Here Present can wait
// on the host display's vsync, which isn't in step with the guest's vblanks,
// and push the start a vblank or two late: that frame took 3 or 4 (27 fps,
// not 30, uneven). A start up to the interval past the last wait's end
// counts from that end, so a frame takes the interval unless its own work
// took longer than that (where the console would also run late).
//
// The Switch paths wait for a notification with a bounded timeout. The
// desktop paths use pause instructions, yields and then short sleeps.
//
// Also here, as it is the same handoff:
//
// The poses: the render thread starts each frame by working out where the
// stage's animated parts are (sub_8247EA10: sliding doors and the like), and
// with no scripted scene running it reads their poses (sub_83751980) from the
// array the game's update tasks work in, not from a copy kept for the frame.
// Each tick one task puts those poses back to rest and a later one animates
// them again. On the console the render thread reads them as soon as the
// main loop starts it on the frame (sub_822F0CA8), with the tick's tasks
// done. Here it is often still waiting on the display with the last frame
// when the next tick's tasks run, and then read a pose put back to rest and
// not yet animated: the left leaf of Muramasa's door in Chapter 1 drawn
// 11 cm off, on and off from frame to frame (#21). The poses the render
// thread read in its last frame are now copied as the main loop starts it on
// the next, and its reads of them that frame (any made on the render thread
// with no scene running) get the copies. A part read for the first time still
// reads the array for a frame or two. NG2_POSE_SNAPSHOT=0 has it read the
// array again.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <atomic>
#include <vector>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

#include <rex/hook.h>

#include "gpu/guest.h"
#include "gpu/video.h"
#include "gpu/win_display.h"
#include "high_fps/camera_120hz.h"
#include "high_fps/high_fps.h"
#include "high_fps/state_bridge.h"
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
#include "packaging/switch/diagnostics.h"
#include "packaging/switch/frame_checks.h"
#include "packaging/switch/native.h"
#include "packaging/switch/frame_event.h"
#include "packaging/switch/frame_pipeline.h"
#include "packaging/switch/native_math.h"
#endif

namespace {

// Time spent in each kind of wait (NG2_PROFILE: ng2::video::TakeWaitTimes).
std::atomic<int64_t> g_waitNs[int(ng2::video::WaitKind::kCount)];

inline bool CollectWaits() {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  return ng2::nx::perfEnabled;
#else
  return true;
#endif
}

// One step of a spin; a new wait (a gap since the last step) starts over.
void Backoff(ng2::video::WaitKind kind) {
  using clock = std::chrono::steady_clock;
  thread_local uint32_t spins = 0;
  thread_local clock::time_point last;
  auto now = clock::now();
  if (now - last > std::chrono::microseconds(500)) {
    spins = 0;
  } else if (CollectWaits()) {
    g_waitNs[int(kind)].fetch_add(
        std::chrono::duration_cast<std::chrono::nanoseconds>(now - last).count(), std::memory_order_relaxed);
  }
  spins++;
  if (spins < 64) {
#if defined(__x86_64__) || defined(_M_X64)
    _mm_pause();
#endif
  } else if (spins < 256) {
    std::this_thread::yield();
  } else {
#if defined(_WIN32)
    // MSVC's sleep_for rounds up to whole milliseconds (Sleep(1), 1-2 ms): too coarse here.
    // The high-resolution timer instead; a yield alone (Windows before 10 1803)
    // returns at once with a core free, keeping this thread busy (#17).
    if (ng2::video::PreciseSleepAvailable()) {
      ng2::video::PreciseSleepNs(50'000);
    } else {
      std::this_thread::yield();
    }
#else
    std::this_thread::sleep_for(std::chrono::microseconds(50));
#endif
  }
  last = clock::now();
}

}  // namespace

void ng2::video::NoteWait(WaitKind kind, int64_t ns) {
  if (!CollectWaits()) return;
  g_waitNs[int(kind)].fetch_add(ns, std::memory_order_relaxed);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  auto& tr = ng2::nx::scriptTrace;
  if (kind == WaitKind::kHandoff) tr.handoff += ns;
  if (kind == WaitKind::kVblank) tr.vblank += ns;
  if (kind == WaitKind::kFrame) tr.frameWait += ns;
  if (kind == WaitKind::kFence) tr.fence += ns;
#endif
}

void ng2::video::TakeWaitTimes(int64_t* ns) {
  for (int k = 0; k < int(WaitKind::kCount); k++) {
    ns[k] = g_waitNs[k].exchange(0, std::memory_order_relaxed);
  }
}

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
namespace {
ng2::nx::FrameEvent frameReady, frameTaken, vblank;
thread_local uint32_t observedBlank;
uint32_t ObserveWord(uint32_t address) {
  return rex::byte_swap(__atomic_load_n(reinterpret_cast<uint32_t*>(ng2::guest::Virtual(address)),
                                        __ATOMIC_ACQUIRE));
}
// Bounded waits return to the original loop for guest quit flags, alternate
// writers, or startup before the callbacks have been registered.
template<typename Predicate>
bool Park(ng2::nx::FrameEvent& event, ng2::video::WaitKind kind, Predicate ready, int us = 1000) {
  if (ready()) return true;
  using namespace std::chrono;
  const bool count = CollectWaits();
  const auto start = count ? steady_clock::now() : steady_clock::time_point{};
  const bool signaled = event.Wait(ready, microseconds(us));
#ifdef NG2_NX_SMOKE
  if (ng2::nx::CompareNative()) {
    static thread_local uint64_t parked, woke;
    ++parked;
    woke += signaled;
    if (std::has_single_bit(parked))
      REXLOG_INFO("NG2 NX frame wait kind={} parked={} ready={}", int(kind), parked, woke);
  }
#endif
  if (count) ng2::video::NoteWait(kind, duration_cast<nanoseconds>(steady_clock::now() - start).count());
  return signaled;
}
}  // namespace

// TU3 sets the second word midway through its post-copy work here.
void ng2::nx::NotifyChecks() {
  frameTaken.TrySignal();
}

void Ng2NxNotifyFrameReady() {
  if (ng2::nx::perfEnabled) ng2::nx::ObserveFrameReady();
  frameReady.Signal();
}
REX_EXTERN(__imp__sub_822F3A98);
REX_EXTERN(nx_sub_822F3A98);
REX_HOOK_RAW(sub_822F3A98) {
  if (ng2::nx::NativeEnabled()) nx_sub_822F3A98(ctx, base);
  else __imp__sub_822F3A98(ctx, base);
}
#endif

// Before the compare: r11 is the handoff word, 0 once the frame is taken.
void Ng2FrameHandoffWait(PPCRegister& r11) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (ng2::nx::NativeEnabled()) {
    thread_local ng2::nx::HandoffDelay delay;
    // The handoff loop has one waiter. Check for release between jobs,
    // then let the original loop inspect its quit flags before taking more.
    if (r11.u32 && ng2::nx::frameChecks.queued() && ObserveWord(0x84C53430)) {
      ng2::nx::HelpCheck();
      return;
    }
    // TU3's next two instructions compare r11 and branch back to reload
    // this same word. Consume only an observed zero. A timeout returns to
    // the original loop, with fewer wakeups on long presentation waits.
    if (!r11.u32 || Park(frameTaken, ng2::video::WaitKind::kHandoff,
                         [] { return ObserveWord(0x84C53430) == 0 || ng2::nx::frameChecks.queued(); },
                         delay.us)) {
      if (r11.u32 && ObserveWord(0x84C53430)) return;
      r11.u64 = 0;
      delay.Reset();
    } else {
      delay.Retry();
    }
    return;
  }
#endif
  if (r11.u32) Backoff(ng2::video::WaitKind::kHandoff);
}

// At each loop's quit-flag check, reached only while the word is still 0.
void Ng2FrameWait() {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (ng2::nx::NativeEnabled()) {
    // The render loop reaches this check immediately after clearing its
    // handoff. The other wait checks the copied pose buffer at +4.
    if (!ObserveWord(0x84C53430)) frameTaken.Signal();
    Park(frameReady, ng2::video::WaitKind::kFrame, [] {
      return ObserveWord(0x84C53430) && ObserveWord(0x84C53434);
    });
    return;
  }
#endif
  Backoff(ng2::video::WaitKind::kFrame);
}

namespace {
constexpr uint32_t kBufferIndex = 0x84C3DA38;  // 0 or 1: the frame's side of what is kept twice
constexpr uint32_t kPoseOffsets = 0x83AA56C8 + 704;  // + buffer * 4: the pose array's place in an object
constexpr uint32_t kStaticBegin = 0x82000000, kStaticEnd = 0x85A90000;  // the game's image (always there)

struct PoseCopy {
  uint32_t address;
  uint8_t data[64];
};

bool PoseSnapshotOn() {
  static const bool on = [] {
    const char* v = std::getenv("NG2_POSE_SNAPSHOT");
    return !(v && v[0] == '0');
  }();
  return on;
}

// Between the two threads (held for a copy of a few kilobytes at most).
std::mutex g_poseMutex;
std::vector<uint32_t> g_poseWanted;     // the poses the render thread read last frame
std::vector<PoseCopy> g_posePending;    // as they were when the main loop last started a frame
bool g_posePendingNew = false;
// The render thread's own.
thread_local bool t_renderThread = false;
thread_local std::vector<PoseCopy> t_poses;  // by address
thread_local std::vector<uint32_t> t_poseRead;
}  // namespace

#if (defined(__SWITCH__) || defined(NG2_NX_SMOKE)) && defined(__aarch64__)
REX_EXTERN(__imp__sub_8377ACE0);
REX_HOOK_RAW(sub_8377ACE0) {
  using ng2::guest::Virtual;
  const uint32_t dst = ctx.r3.u32, src = ctx.r4.u32, start = ctx.r5.u32, step = ctx.r6.u32;
  if (!ng2::nx::NativeEnabled() || ((dst | src | start | step) & 15) ||
      std::max(src, dst) > 0xdffffc00 || (src < dst + 1024 && dst < src + 1024)) {
    __imp__sub_8377ACE0(ctx, base);
    return;
  }
  ctx.fpscr.enableFlushModeUnconditional();
#ifdef NG2_NX_SMOKE
  if (ng2::nx::CompareNative()) {
    static thread_local uint64_t checked;
    alignas(16) uint8_t expected[1024];
    std::memcpy(expected, Virtual(dst), sizeof(expected));
    ng2::nx::Accumulate(expected, Virtual(src), Virtual(start), Virtual(step));
    __imp__sub_8377ACE0(ctx, base);
    ng2::nx::Compared("accumulate", checked, ctx.r3.s64 == -32 &&
                      !std::memcmp(expected, Virtual(dst), sizeof(expected)));
    return;
  }
#endif
  ng2::nx::Accumulate(Virtual(dst), Virtual(src), Virtual(start), Virtual(step));
  ctx.r3.s64 = -32;
}

// TU3 bounds against a sphere, xyz only. Unaligned inputs have different
// scalar and vector address rules in VMX, so keep the original there.
REX_EXTERN(__imp__sub_823280B0);
REX_HOOK_RAW(sub_823280B0) {
  const uint32_t bounds = ctx.r3.u32, sphere = ctx.r4.u32;
  if (!ng2::nx::NativeEnabled() || ((bounds | sphere) & 15u)) {
    __imp__sub_823280B0(ctx, base);
    return;
  }
  ctx.fpscr.enableFlushModeUnconditional();
  const bool hit = ng2::nx::InBounds(ng2::guest::Virtual(bounds), ng2::guest::Virtual(sphere));
#ifdef NG2_NX_SMOKE
  if (ng2::nx::CompareNative()) {
    static thread_local uint64_t checked = 0;
    __imp__sub_823280B0(ctx, base);
    ng2::nx::Compared("bounds", checked, ctx.r3.u64 == hit);
    return;
  }
#endif
  ctx.r3.u64 = hit;
}
#endif

// The main loop, about to start the render thread on a frame.
REX_EXTERN(__imp__sub_822F0CA8);
REX_HOOK_RAW(sub_822F0CA8) {
  ng2::high_fps::LatchLogicFrameMode();
  if (ng2::high_fps::IsLogicActive()) {
    ng2::high_fps::state_bridge::OnLogicHandoff();
    ng2::high_fps::camera::OnLogicHandoff();
  } else if (PoseSnapshotOn()) {
    std::lock_guard lock(g_poseMutex);
    g_posePending.resize(g_poseWanted.size());
    for (size_t i = 0; i < g_poseWanted.size(); i++) {
      g_posePending[i].address = g_poseWanted[i];
      std::memcpy(g_posePending[i].data, ng2::guest::Virtual(g_poseWanted[i]), 64);
    }
    g_posePendingNew = true;
  }
  ng2::video::NoteFrameKicked();  // (NG2_LATENCY_LOG)
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (ng2::nx::perfEnabled) ng2::nx::LogLogicKick();
#endif
  __imp__sub_822F0CA8(ctx, base);
}

// Game's logic->render table copy & buffer flip (runs on main thread before
// setting 0x84C53434 = 1 to release the render thread).
REX_EXTERN(__imp__sub_837548F0);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
REX_EXTERN(nx_sub_837548F0);
#endif
REX_HOOK_RAW(sub_837548F0) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (ng2::nx::NativeEnabled()) nx_sub_837548F0(ctx, base);
  else __imp__sub_837548F0(ctx, base);
#else
  __imp__sub_837548F0(ctx, base);
#endif
  if (ng2::high_fps::IsLogicActive()) {
    ng2::high_fps::state_bridge::OnPostRenderCopy();
  }
}

// The render thread, about to place the stage's parts: advances Phase 3 S[n-1]/S[n]
// pose snapshots (or falls back to PoseSnapshotOn when 120fps is inactive).
REX_EXTERN(__imp__sub_8247EA10);
REX_HOOK_RAW(sub_8247EA10) {
  t_renderThread = true;
  if (ng2::high_fps::IsActive()) {
    ng2::high_fps::state_bridge::OnRenderFrameBegin();
  } else if (PoseSnapshotOn()) {
    std::sort(t_poseRead.begin(), t_poseRead.end());
    t_poseRead.erase(std::unique(t_poseRead.begin(), t_poseRead.end()), t_poseRead.end());
    {
      std::lock_guard lock(g_poseMutex);
      if (g_posePendingNew) {
        t_poses.swap(g_posePending);  // (sorted: made from a sorted list)
        g_posePendingNew = false;
      }
      g_poseWanted = t_poseRead;
    }
    t_poseRead.clear();
  }
  __imp__sub_8247EA10(ctx, base);
}

namespace {

thread_local bool t_inRenderSubFrame = false;
thread_local bool t_poseReaderCalled = false;

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
// Match the three TU3 part, alternate and root transform readers. Preserve
// the earlier per-frame snapshot where one exists. Keep identity sentinels,
// unrecognized pool numbers and aliasing on the original path.
uint32_t PoseAddress(unsigned kind, uint32_t entry, uint32_t part, uint32_t arg) {
  using namespace ng2::guest;
  uint32_t buf;
  if (kind == 0 && arg) buf = *Virtual(entry + 10);
  else {
    const auto index = kind ? arg : Load32(kBufferIndex);
    if (index > 4) return 0;
    buf = *Virtual(entry + 17 + index);
  }
  if (buf >= (kind ? 16u : 8u)) return 0;
  constexpr uint32_t pools[] = {704, 1216, 1104};
  const uint32_t pool = Load32(0x83AA56C8u + pools[kind] + buf * 4);
  const uint32_t slot = kind == 0 ? part : kind == 1 ? part * 2 + arg : arg;
  const uint64_t addr = uint64_t(pool) + Load32(entry) + uint64_t(slot) * 64;
  return pool && addr >= kStaticBegin && addr + 64 <= kStaticEnd ? uint32_t(addr) : 0;
}
#endif

template <typename ImpFn>
void RunPoseReader64(uint8_t readerKind, ImpFn imp, PPCContext& ctx, uint8_t* base) {
  const uint32_t outGuest = ctx.r3.u32;
  const uint32_t entryPtr = ctx.r4.u32;
  const uint32_t partIdx = (readerKind == 2) ? 0u : ctx.r5.u32;
  const uint32_t arg3 = (readerKind == 2) ? ctx.r5.u32 : ctx.r6.u32;

  if (t_renderThread && ng2::high_fps::IsActive()) {
    t_poseReaderCalled = true;
    if (ng2::high_fps::state_bridge::TryReadInterpolatedPose64(
            readerKind, outGuest, entryPtr, partIdx, arg3)) {
      return;
    }
    imp(ctx, base);
    ng2::high_fps::state_bridge::RecordFallbackPose64(
        readerKind, entryPtr, partIdx, arg3, ng2::guest::Virtual(outGuest));
    return;
  }

  if (readerKind == 0 && t_renderThread && arg3 == 0 && PoseSnapshotOn()) {
    uint8_t buffer = *ng2::guest::Virtual(entryPtr + 17 + ng2::guest::Load32(kBufferIndex));
    if (buffer < 8) {  // (255: no pose, the original gives the identity)
      uint32_t address = ng2::guest::Load32(kPoseOffsets + buffer * 4) + partIdx * 64 +
                         ng2::guest::Load32(entryPtr);
      if (address >= kStaticBegin && address < kStaticEnd && kStaticEnd - address >= 64) {
        t_poseRead.push_back(address);
        auto found = std::lower_bound(t_poses.begin(), t_poses.end(), address,
                                      [](const PoseCopy& pose, uint32_t a) { return pose.address < a; });
        if (found != t_poses.end() && found->address == address) {
          std::memcpy(ng2::guest::Virtual(outGuest), found->data, 64);
          return;
        }
      }
    }
  }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (ng2::nx::NativeEnabled() && !ng2::high_fps::IsActive()) {
    const auto addr = PoseAddress(readerKind, entryPtr, partIdx, arg3);
    if (addr && outGuest <= 0xffffffbf && (outGuest + 64 <= addr || addr + 64 <= outGuest)) {
      auto* dst = ng2::guest::Virtual(outGuest);
      auto* src = ng2::guest::Virtual(addr);
#ifdef NG2_NX_SMOKE
      if (ng2::nx::CompareNative()) {
        static thread_local uint64_t checked[3]{};
        uint8_t expected[64];
        ng2::nx::CopyPose(expected, src);
        imp(ctx, base);
        ng2::nx::Compared(readerKind == 0 ? "pose" : readerKind == 1 ? "alternate" : "root",
                          checked[readerKind], ctx.r3.u32 == outGuest && !std::memcmp(dst, expected, 64));
        return;
      }
#endif
      ng2::nx::CopyPose(dst, src);
      return;
    }
  }
#endif
  imp(ctx, base);
}

}  // namespace

// A part's pose (r3: 64 bytes out, r4: its object's entry, r5: the part, r6:
// which of the entry's buffer bytes).
REX_EXTERN(__imp__sub_83751980);
REX_HOOK_RAW(sub_83751980) {
  RunPoseReader64(0, __imp__sub_83751980, ctx, base);
}

REX_EXTERN(__imp__sub_83751AD0);
REX_HOOK_RAW(sub_83751AD0) {
  RunPoseReader64(1, __imp__sub_83751AD0, ctx, base);
}

REX_EXTERN(__imp__sub_83751E00);
REX_HOOK_RAW(sub_83751E00) {
  RunPoseReader64(2, __imp__sub_83751E00, ctx, base);
}

// The Switch build lowers just the VMX kernels. All existing hooks and
// ordering around these calls remain identical to the desktop path.
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
#define NG2_MOTION(name) nx_##name
#else
#define NG2_MOTION(name) __imp__##name
#endif
REX_EXTERN(NG2_MOTION(sub_823FD810));
REX_HOOK_RAW(sub_823FD810) {
  ng2::high_fps::state_bridge::Pose1152Scope scope1152(ctx.r4.u32, true,
                                                      t_inRenderSubFrame);
  NG2_MOTION(sub_823FD810)(ctx, base);
}

// Part pose builder for stage/override parts: patch companion vec1152 on normal
// path, and interpolate world-space override matrices when pose readers are
// bypassed (r27 != 0x83AC48E0).
REX_EXTERN(NG2_MOTION(sub_8247DAC8));
REX_HOOK_RAW(sub_8247DAC8) {
  const uint32_t entryPtr = ctx.r4.u32;
  const uint32_t partIdx = ctx.r5.u32;
  const bool prevReaderCalled = t_poseReaderCalled;
  t_poseReaderCalled = false;
  {
    ng2::high_fps::state_bridge::Pose1152Scope scope1152(entryPtr, false,
                                                        t_inRenderSubFrame);
    NG2_MOTION(sub_8247DAC8)(ctx, base);
  }
  const bool calledReader = t_poseReaderCalled;
  t_poseReaderCalled = prevReaderCalled;
  if (t_renderThread && ng2::high_fps::IsActive() && !calledReader && ctx.r3.u32 != 0) {
    ng2::high_fps::state_bridge::InterpolateDirectPartMatrix(entryPtr, partIdx, ctx.r3.u32);
  }
}

// Cloth skeletal builder (sub_82482F80) and its anchor-local bone reader
// (sub_8371A9A0): interpolate anchor-local cloth transforms cleanly between
// S[n-1] and S[n] while multiplying against the already-interpolated anchor
// matrix in 0x83AA56C8+736.
REX_EXTERN(NG2_MOTION(sub_82482F80));
REX_HOOK_RAW(sub_82482F80) {
  if (t_renderThread && ng2::high_fps::IsActive()) {
    ng2::high_fps::state_bridge::ClothBuildScope scope(ctx.r3.u32);
    NG2_MOTION(sub_82482F80)(ctx, base);
    return;
  }
  NG2_MOTION(sub_82482F80)(ctx, base);
}

REX_EXTERN(NG2_MOTION(sub_8371A9A0));
REX_HOOK_RAW(sub_8371A9A0) {
  const uint32_t clothObj = ctx.r4.u32;
  const uint32_t boneIdx = ctx.r5.u32;
  NG2_MOTION(sub_8371A9A0)(ctx, base);
  if (t_renderThread && ng2::high_fps::IsActive() &&
      ng2::high_fps::state_bridge::InClothBuildScope() && ctx.r3.u32 != 0) {
    ng2::high_fps::state_bridge::InterpolateClothMatrix(ctx.r3.u32, clothObj, boneIdx);
  }
}

// In-place AD0 twist applied inside sub_8247F588: run once per logic tick
// (Pass 0) so Pass 1+ never multiplies poolAD0 a second time, and refresh
// g_currFrame's AD0 entry from the twisted result.
REX_EXTERN(NG2_MOTION(sub_8371EE68));
REX_HOOK_RAW(sub_8371EE68) {
  if (t_renderThread && ng2::high_fps::IsActive()) {
    if (!ng2::high_fps::IsFirstSubFrame()) {
      ctx.r3.u64 = 0;
      return;
    }
    const uint32_t entryPtr = ctx.r4.u32;
    NG2_MOTION(sub_8371EE68)(ctx, base);
    if (ctx.r3.u32 == 1) {
      ng2::high_fps::state_bridge::RefreshCurrAD0AfterTwist(entryPtr);
    }
    return;
  }
  NG2_MOTION(sub_8371EE68)(ctx, base);
}

// Render-thread stateful per-tick updates (spring physics inside sub_837164C8
// and trail/afterimage ring updates at the tail of sub_8247EA10): step only on
// Pass 0 so high-FPS sub-frames do not advance them at 2x-4x speed.
REX_EXTERN(NG2_MOTION(sub_83716C68));
REX_HOOK_RAW(sub_83716C68) {
  if (t_renderThread && ng2::high_fps::IsActive() && !ng2::high_fps::IsFirstSubFrame()) {
    return;
  }
  NG2_MOTION(sub_83716C68)(ctx, base);
}

#undef NG2_MOTION

REX_EXTERN(__imp__sub_82474CE0);
REX_HOOK_RAW(sub_82474CE0) {
  if (t_renderThread && ng2::high_fps::IsActive() && !ng2::high_fps::IsFirstSubFrame()) {
    return;
  }
  __imp__sub_82474CE0(ctx, base);
}

REX_EXTERN(__imp__sub_824761E8);
REX_HOOK_RAW(sub_824761E8) {
  if (t_renderThread && ng2::high_fps::IsActive() && !ng2::high_fps::IsFirstSubFrame()) {
    return;
  }
  __imp__sub_824761E8(ctx, base);
}

REX_EXTERN(__imp__sub_824774B0);
REX_HOOK_RAW(sub_824774B0) {
  if (t_renderThread && ng2::high_fps::IsActive() && !ng2::high_fps::IsFirstSubFrame()) {
    return;
  }
  __imp__sub_824774B0(ctx, base);
}

void Ng2VblankWait() {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (ng2::nx::NativeEnabled()) {
    Park(vblank, ng2::video::WaitKind::kVblank,
         [] { return ObserveWord(0x84C55B50) != observedBlank; }, 4000);
    return;
  }
#endif
  Backoff(ng2::video::WaitKind::kVblank);
}

// The limiter's reads of the vblank count: its start (returning to 822F0C40)
// and each check in its loop (to 822F0C4C).
REX_EXTERN(__imp__sub_822F02D8);
REX_HOOK_RAW(sub_822F02D8) {
  constexpr uint32_t kStart = 0x822F0C40, kCheck = 0x822F0C4C, kInterval = 0x84C5342C;
  static uint32_t lastEnd = 0;
  static bool waited = false;
  uint32_t lr = uint32_t(ctx.lr);
  __imp__sub_822F02D8(ctx, base);
  if (lr == kStart) {
    // Up to the interval since the last wait ended: blocked, not slow.
    uint32_t interval = ng2::guest::Load32(kInterval);
    if (waited && ctx.r3.u32 - lastEnd <= interval) {
      ctx.r3.u32 = lastEnd;
    }
  } else if (lr == kCheck) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    observedBlank = ctx.r3.u32;
#endif
    lastEnd = ctx.r3.u32;  // the last check is the one the wait ended on
    waited = true;
  }
}

namespace {
thread_local bool t_pendingQueueDrain = false;
thread_local uint32_t t_pendingQueueDrainArg = 0;
}  // namespace

void Ng2RenderSubFrameBegin() {
  t_inRenderSubFrame = true;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (ng2::nx::perfEnabled) {
    auto& tr = ng2::nx::scriptTrace;
    tr.renderBegin = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    tr.passBegin = tr.predicted = 0;
  }
#endif
  ng2::high_fps::OnRenderSubFrameBegin();
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (ng2::nx::perfEnabled) {
    auto& tr = ng2::nx::scriptTrace;
    tr.prepared = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    tr.pass = ng2::high_fps::SubFrameIndex();
    tr.alphaPpm = uint32_t(ng2::high_fps::SubFrameAlpha() * 1000000.0f + 0.5f);
  }
#endif
  const bool isFirst = ng2::high_fps::IsFirstSubFrame() ||
                       ng2::high_fps::CurrentPhase() == ng2::high_fps::Phase::kDisabled;
  if (isFirst) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    ng2::video::BeginTextureChecks();
#endif
    t_pendingQueueDrain = false;
  }
}

bool Ng2RenderSubFrameEnd() {
  t_inRenderSubFrame = false;
  return ng2::high_fps::ShouldLoopRenderSubFrame();
}

// The draw node pool (0x859EEAC0: +0 base, +4 size / 16, +8 next free), reset by sub_837DFE38 a few times
// per render pass (#202). At high FPS the views' draw lists keep records whose nodes came from this pool in
// pass 0, and pass 1 draws the same list again: resetting the pool in pass 1 freed those nodes while they were
// still listed, and a list entry pass 1 did not rebuild called through freed memory. Pass 1 keeps the pool
// (a few dozen KB of its 2 MB), and the next logic frame's pass 0 resets it, its objects' destructors included.
REX_EXTERN(__imp__sub_837DFE38);
REX_HOOK_RAW(sub_837DFE38) {
  if (t_inRenderSubFrame && ng2::high_fps::IsActive() && ng2::high_fps::SubFrameIndex() > 0) {
    const uint32_t start = ng2::guest::Load32(0x859EEAC0), next = ng2::guest::Load32(0x859EEAC8);
    const uint32_t size = ng2::guest::Load32(0x859EEAC4) * 16;
    if (next >= start && next - start < size / 2) {
      return;
    }
    static std::atomic<int> told{20};
    if (told-- > 0) {
      REXLOG_WARN("high_fps: draw node pool {} of {} KB in pass {}, reset", (next - start) / 1024, size / 1024,
                  ng2::high_fps::SubFrameIndex());
    }
  }
  __imp__sub_837DFE38(ctx, base);
}

// Render-thread drain of the 0x84E9C420 queue (sub_8233B618 at LR 0x822F1E8C):
// skip on intermediate sub-frames so the same logic queue stays intact until
// the final sub-frame of the logic frame. In VFR mode, delay execution until
// sub_822F0BF8 (after OnSwap latches PassWillLoop()) so every pass sees the
// full queue and it drains once at logic-frame exit.
REX_EXTERN(__imp__sub_8233B618);
REX_HOOK_RAW(sub_8233B618) {
  if (uint32_t(ctx.lr) == 0x822F1E8C) {
    if (ng2::high_fps::IsActiveFrameVfr()) {
      t_pendingQueueDrain = true;
      t_pendingQueueDrainArg = ctx.r3.u32;
      return;
    }
    if (ng2::high_fps::IsIntermediateSubFrame()) {
      // (parked, not dropped: a tick whose pass 1 is skipped after OnSwap drains it in sub_822F0BF8)
      t_pendingQueueDrain = true;
      t_pendingQueueDrainArg = ctx.r3.u32;
      return;
    }
    t_pendingQueueDrain = false;
  }
  __imp__sub_8233B618(ctx, base);
}

// 60 Hz frame-limiter interval update (sub_822F0BF8): do not clear 0x84C5342C
// prematurely on intermediate sub-frames. In VFR mode, the 33.33 ms logic
// window paces 30 fps sections directly without VBlank spinning, and any
// deferred 0x84E9C420 queue drain runs once on the final pass.
REX_EXTERN(__imp__sub_822F0BF8);
REX_HOOK_RAW(sub_822F0BF8) {
  auto drainPendingQueue = [&]() {
    if (t_pendingQueueDrain) {
      t_pendingQueueDrain = false;
      PPCContext saved = ctx;
      ctx.r3.u64 = t_pendingQueueDrainArg ? t_pendingQueueDrainArg : 0x84E9C420u;
      __imp__sub_8233B618(ctx, base);
      ctx = saved;
    }
  };
  if (ng2::high_fps::IsActiveFrameVfr()) {
    if (!ng2::high_fps::IsPassDecisionLatched()) {
      ng2::high_fps::DecideSubFrameContinue();
    }
    if (!ng2::high_fps::PassWillLoop()) {
      *reinterpret_cast<uint32_t*>(ng2::guest::Virtual(0x84C5342C)) = 0;
      drainPendingQueue();
    }
    return;
  }
  if (ng2::high_fps::IsIntermediateSubFrame()) {
    return;
  }
  drainPendingQueue();
  __imp__sub_822F0BF8(ctx, base);
}

// D3D vblank interrupt callback target sub_837EC940(r3 = &deviceVblankCount):
// translate 120 Hz physical D3D vblanks into a strict 60 Hz logic counter in
// 0x84C55B50 so game timers and frame limiters never double-tick.
REX_EXTERN(__imp__sub_837EC940);
REX_HOOK_RAW(sub_837EC940) {
  uint32_t ptr = ctx.r3.u32;
  uint32_t devCount = ng2::guest::Load32(ptr);
  uint32_t logicCount = ng2::high_fps::TranslateLogicVblank(devCount);
  if (logicCount == devCount) {
    __imp__sub_837EC940(ctx, base);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    if (ng2::nx::NativeEnabled()) vblank.Signal();
#endif
    return;
  }
  auto* slot = reinterpret_cast<uint32_t*>(ng2::guest::Virtual(ptr));
  *slot = rex::byte_swap(logicCount);
  __imp__sub_837EC940(ctx, base);
  *slot = rex::byte_swap(devCount);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (ng2::nx::NativeEnabled()) vblank.Signal();
#endif
}

// Render-thread frame-time hysteresis decision (sub_822F2420 -> 0x84C53440):
// evaluate normally on Pass 0 and reuse Pass 0's result on Pass 1+ so
// sub-frame re-runs do not toggle 0x84C53440 within a single logic frame.
REX_EXTERN(__imp__sub_822F2420);
REX_HOOK_RAW(sub_822F2420) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  // TU3 stores this result at 0x83C07880. A one bypasses scene setup
  // (822F1C08) and selects a copy of the previous front buffer (822F2020).
  // It still issues a real Swap, so the keep-alive counter cannot see it.
  // Keep the independent transition path at 822F19B8, vblanks, logic ticks
  // and the game's input polling intact. Only override the adaptive branch.
  if (uint32_t(ctx.lr) == 0x822F1970 && !ng2::high_fps::IsActive() &&
      ng2::video::IsNativeRenderer()) {
    __imp__sub_822F2420(ctx, base);
    const bool restore = ctx.r3.u32 == 1 && ng2::guest::Load32(0x84C53438) == 0;
    if (restore) {
      // Clear the one-frame latch just as the guest's full path does.
      *reinterpret_cast<uint32_t*>(ng2::guest::Virtual(0x84C53440)) = 0;
      ctx.r3.u64 = 0;
    }
    if (ng2::nx::perfEnabled)
      ng2::nx::pendingScene = restore ? ng2::nx::Tu3Scene::Restored : ng2::nx::Tu3Scene::Full;
    return;
  }
#endif
  if (ng2::high_fps::IsActive()) {
    static thread_local uint32_t t_pass0Result = 0;
    if (ng2::high_fps::IsFirstSubFrame()) {
      __imp__sub_822F2420(ctx, base);
      t_pass0Result = ctx.r3.u32;
    } else {
      ctx.r3.u64 = t_pass0Result;
    }
    return;
  }
  __imp__sub_822F2420(ctx, base);
}

// TU3 shadow fade (sub_82333C20). The render thread tests its strength
// in sub_82333DC8 before submitting casters and filtering their moments.
REX_EXTERN(__imp__sub_82333C20);
REX_HOOK_RAW(sub_82333C20) {
  // (called by the main loop's tick, once a tick: the game's own fade then,
  // as at 60 FPS; only a call from the render thread's passes is held)
  if (ng2::high_fps::IsActive() && t_renderThread) {
    constexpr uint32_t kFadeStructBase = 0x83C10000;
    *reinterpret_cast<uint32_t*>(ng2::guest::Virtual(kFadeStructBase + 4228)) = 0;
    *reinterpret_cast<uint32_t*>(ng2::guest::Virtual(kFadeStructBase + 4232)) = 0;
    *reinterpret_cast<uint32_t*>(ng2::guest::Virtual(kFadeStructBase + 4360)) = 0;
    uint32_t slot = ng2::guest::Load32(kFadeStructBase + 4336);
    *reinterpret_cast<uint32_t*>(ng2::guest::Virtual(kFadeStructBase + 4352 + (slot << 2))) =
        rex::byte_swap(1u);
    return;
  }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (uint32_t(ctx.lr) == 0x822F3AA8 && !ng2::high_fps::IsActive() &&
      ng2::video::IsNativeRenderer()) {
    // Run the original tick, including its write to the current slot.
    // Prevent only the timing counter from starting a fade on the next
    // tick. Never touch the renderer's slot, the camera or the clock.
    using namespace ng2::guest;
    constexpr uint32_t counter = 0x83C11084;
    const auto previous = Load32(counter);
    __imp__sub_82333C20(ctx, base);
    if (previous == 19 && ng2::nx::HoldShadowFade(previous, Load32(counter),
                                                 Load32(0x83C11088), Load32(0x83C11108))) {
      Store32(counter, 0);
      if (ng2::nx::perfEnabled) {
        static thread_local uint32_t count = 0;
        ++count;
        if (!(count & (count - 1)))
          REXLOG_INFO("NG2 NX shadow timing fade prevented count={}", count);
      }
    }
    return;
  }
#endif
  __imp__sub_82333C20(ctx, base);
}

// The white-out before a stage change (a Test of Valor's vortex; sub_83649FE0, called by the render thread once
// a rendered frame while it runs): a radial blur step, then a saved copy of the screen added over the picture
// (sub_8364A6F8), the result saved as the next frame's copy: each frame builds on the last, up to white. It keeps
// its place in a frame count (0x83ACB264: 0-90 in, held at 90 until the new stage is ready, 90-180 out) and keeps
// the last frame's "a load has begun" byte (0x842F26E6, from 0x84168AF7), under which it leaves the picture alone
// for the loading screen's frozen copy, which the game takes of the same frame. At high FPS it ran once a pass:
// twice as fast, and on the tick a load began the second pass found the byte set by the first and drew the scene
// without the white, which the game then saved as the frozen picture: Ryu on the vortex again until the arena was
// in (#214). It now steps once a tick, in the first pass. A later pass shows the first's result: the saved copy
// at full strength and unblended, so in place of the picture and not added to it, and not saved again (the
// copy's alpha, which sets how much of it the next frame adds, would not be the first pass's), with the count
// and the byte as the first pass left them. The tick a load begins has the one pass, for the frozen copy to be
// that pass's.
namespace {
thread_local bool t_whiteOutCopy = false;
}

REX_EXTERN(__imp__sub_8364A6F8);
REX_HOOK_RAW(sub_8364A6F8) {
  ng2::video::SetInlineDrawsUnblended(t_whiteOutCopy);
  __imp__sub_8364A6F8(ctx, base);
  ng2::video::SetInlineDrawsUnblended(false);
  ng2::video::SetResolvesSkipped(t_whiteOutCopy);  // (until the white-out's routine returns)
}

REX_EXTERN(__imp__sub_83649FE0);
REX_HOOK_RAW(sub_83649FE0) {
  constexpr uint32_t kCount = 0x83ACB264, kLoadSeen = 0x842F26E6, kFullStrength = 90;
  if (!t_renderThread || !ng2::high_fps::IsActive() || !ng2::video::IsNativeRenderer()) {
    __imp__sub_83649FE0(ctx, base);
    return;
  }
  static uint64_t tick = ~0ull;
  static uint32_t countBefore = 0, countAfter = 0;
  static uint8_t loadSeenBefore = 0, loadSeenAfter = 0;
  auto setCount = [](uint32_t count) {
    *reinterpret_cast<uint32_t*>(ng2::guest::Virtual(kCount)) = rex::byte_swap(count);
  };
  const uint64_t now = ng2::high_fps::LogicFrameId();
  // (A count changed since the first pass, a white-out started again by the main thread: a first pass too.)
  if (ng2::high_fps::IsFirstSubFrame() || tick != now || ng2::guest::Load32(kCount) != countAfter) {
    tick = now;
    countBefore = ng2::guest::Load32(kCount);
    loadSeenBefore = *ng2::guest::Virtual(kLoadSeen);
    __imp__sub_83649FE0(ctx, base);
    countAfter = ng2::guest::Load32(kCount);
    loadSeenAfter = *ng2::guest::Virtual(kLoadSeen);
    if (!loadSeenBefore && loadSeenAfter) {
      ng2::high_fps::HoldSinglePassThisTick();
    }
    return;
  }
  *ng2::guest::Virtual(kLoadSeen) = loadSeenBefore;
  if (loadSeenBefore) {
    setCount(countBefore);  // (a load under way: nothing of its own drawn)
    __imp__sub_83649FE0(ctx, base);
  } else {
    setCount(kFullStrength);
    t_whiteOutCopy = true;
    __imp__sub_83649FE0(ctx, base);
    t_whiteOutCopy = false;
    ng2::video::SetResolvesSkipped(false);
  }
  setCount(countAfter);
  *ng2::guest::Virtual(kLoadSeen) = loadSeenAfter;
}

// Render-pass MmSetAddressProtect (sub_83834818): sub_822F16D0 toggles 5
// dynamic render ring buffers between X_PAGE_READWRITE|WRITECOMBINE (1028)
// before 3D work and X_PAGE_READONLY (2) after 3D work — 10 VirtualProtect()
// syscalls per pass (~1,170 cross-core TLB shootdowns/sec at 117 FPS). On the
// cache-coherent x86 native renderer, keeping those 5 buffers RW after their
// first RW transition avoids the kernel overhead and cross-core IPI stalls.
REX_EXTERN(__imp__sub_83834818);
REX_HOOK_RAW(sub_83834818) {
  static const bool keepAll = [] {
    const char* v = std::getenv("NG2_KEEP_MM_PROTECT");
    return v && v[0] == '1';
  }();
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (!keepAll && ng2::video::IsNativeRenderer() &&
      ng2::nx::ReuseRenderRing(uint32_t(ctx.lr), ctx.r3.u32, ctx.r4.u32, ctx.r5.u32)) {
    return;
  }
#else
  if (!keepAll && ng2::high_fps::IsActive() && ng2::video::IsNativeRenderer()) {
    const uint32_t lr = uint32_t(ctx.lr);
    const uint32_t prot = ctx.r5.u32;
    if (prot == 2u &&
        (lr == 0x822F1DE4u || lr == 0x822F1DFCu || lr == 0x822F1E18u ||
         lr == 0x822F1E30u || lr == 0x822F1E50u)) {
      return;
    }
    if (prot == 1028u &&
        (lr == 0x822F1A88u || lr == 0x822F1AA0u || lr == 0x822F1ABCu ||
         lr == 0x822F1AD4u || lr == 0x822F1AF4u)) {
      const uint32_t addr = ctx.r3.u32;
      const uint32_t size = ctx.r4.u32;
      struct RwRange {
        uint32_t addr = 0;
        uint32_t size = 0;
      };
      static std::mutex rwMutex;
      static RwRange rwSeen[32];
      static uint32_t rwCount = 0;
      {
        std::lock_guard lock(rwMutex);
        for (uint32_t i = 0; i < rwCount; i++) {
          if (rwSeen[i].addr == addr && rwSeen[i].size == size) {
            return;
          }
        }
        if (rwCount < 32) {
          rwSeen[rwCount++] = {addr, size};
        }
      }
    }
  }
#endif
  __imp__sub_83834818(ctx, base);
}

