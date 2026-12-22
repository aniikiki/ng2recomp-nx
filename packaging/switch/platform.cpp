// Switch runs the guest XMedia player. Observe the original draw calls so
// aspect and pacing hooks recognize its frames without the SDL movie backend.
#include <array>
#include <atomic>
#include <chrono>
#include <rex/hook.h>
#include "diagnostics.h"
#include "frame_stats.h"
#include "controls.h"
#include "gpu/guest.h"
#include "menu_mouse.h"
#include "movie/movie.h"

namespace {
using ng2::guest::Load32;
using namespace std::chrono;
int64_t NowMs() {
  return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}
struct Plane {
  std::atomic<uint32_t> physical{};
  std::atomic<int64_t> written{};
};
std::array<Plane, 12> planes;
std::atomic<uint32_t> nextPlane{};
std::atomic<int64_t> fullscreen{};
std::atomic<uint64_t> logicTicks{};
std::atomic<ng2::nx::Scene> currentScene{ng2::nx::Scene::Other};
}  // namespace

namespace ng2::movie {
bool IsFrameTexture(uint32_t address) {
  if (!address) return false;
  for (auto& p : planes)
    if (p.physical == address && NowMs() - p.written < 1000) return true;
  return false;
}
bool AnyFullscreenPlaying() { return fullscreen && NowMs() - fullscreen < 250; }
bool AnyPlaying() {
  if (AnyFullscreenPlaying()) return true;
  for (auto& p : planes)
    if (p.written && NowMs() - p.written < 250) return true;
  return false;
}
}  // namespace ng2::movie

REX_EXTERN(__imp__sub_836A41A8);
REX_HOOK_RAW(sub_836A41A8) {
  uint32_t desc = ctx.r4.u32;
  __imp__sub_836A41A8(ctx, base);
  if (desc && !ctx.r3.u32) {
    for (int i = 0; i < 3; ++i) {
      uint32_t address = Load32(desc + 12 + i * 4);
      if (!address) continue;
      auto& plane = planes[nextPlane++ % planes.size()];
      plane.physical = (address & 0x1FFFFFFF) + (address >= 0xE0000000u ? 4096u : 0u);
      plane.written = NowMs();
    }
  }
}

REX_EXTERN(__imp__sub_836A41B8);
REX_HOOK_RAW(sub_836A41B8) {
  __imp__sub_836A41B8(ctx, base);
  if (!ctx.r3.u32) fullscreen = NowMs();
}

ng2::controls::Device ng2::controls::ActiveDevice() { return Device::kNintendo; }

// Same game-frame boundary used by the desktop overlay. Pad polling may
// run more than once per game frame, especially while catching up.
REX_EXTERN(__imp__sub_822F0EF8);
REX_HOOK_RAW(sub_822F0EF8) {
  __imp__sub_822F0EF8(ctx, base);
  logicTicks.fetch_add(1, std::memory_order_relaxed);
}

void ng2::nx::ObservePresent(int64_t nowNs, bool success, bool keepAlive,
                             int64_t acquireNs, int64_t presentNs) {
  static FrameStats stats;
  const auto r = stats.Record(nowNs, logicTicks.load(std::memory_order_relaxed),
                              currentScene.load(std::memory_order_relaxed), success,
                              keepAlive, acquireNs, presentNs);
  if (!r) return;
  constexpr const char* scenes[] = {"other", "menu", "cutscene", "gameplay", "mixed"};
  REXLOG_INFO("NG2 NX FPS scene={} fps={:.2f} logic_hz={:.2f} frames={} window_ms={:.2f} "
              "avg_ms={:.2f} p95_ms={:.2f} max_ms={:.2f} ge25ms={} ge50ms={} "
              "repeats={} failures={} acquire_ms={:.2f} present_ms={:.2f}",
              scenes[static_cast<unsigned>(r->scene)], r->fps, r->logicHz, r->frames,
              r->windowMs, r->meanMs, r->p95Ms, r->maxMs, r->over25, r->over50,
              r->repeats, r->failures, r->acquireMs, r->presentMs);
}

// TU3 scenario and entry fields from stage_jump.cpp. Keep the original
// scenario selection, including on the first run without a profile.
REX_EXTERN(__imp__sub_82445080);
REX_HOOK_RAW(sub_82445080) {
  REXLOG_INFO("NG2 NX: scenario {} entry {:04X}", ng2::guest::Load16(0x842B033E),
              ng2::guest::Load16(0x842B033C));
  rex::FlushLogging();
  __imp__sub_82445080(ctx, base);
}

void ng2::nx::ObserveFrame(bool hud, bool menu, bool cutscene, uint16_t event, uint32_t pressed) {
  using namespace ng2::guest;
  static unsigned previous = 0;
  const unsigned phase = unsigned(hud) | unsigned(menu) << 1 | unsigned(cutscene) << 2;
  const bool changed = previous != phase;
  if (changed) {
    previous = phase;
    currentScene.store(cutscene ? Scene::Cutscene : menu ? Scene::Menu :
                       hud ? Scene::Gameplay : Scene::Other, std::memory_order_relaxed);
    REXLOG_INFO("NG2 NX: hud={} menu={} cutscene={} event={:04X}", hud, menu, cutscene, event);
  }
  if (!hud || cutscene || menu) return;
  // Read the same TU3 actor fields as room_jump.cpp. No test placements,
  // health changes or automatic inputs are made by the observer.
  constexpr uint32_t actor = 0x8565B4F0, pos = actor + 0x270;
  static int64_t nextSample = 0;
  const int64_t now = NowMs();
#ifdef NG2_NX_SMOKE
  if (!changed && !pressed && now < nextSample) return;
  nextSample = now + 250;
#else
  if (!changed && now < nextSample) return;
  nextSample = now + 3000;
#endif
  const uint16_t stage = Load16(0x85028920), maxHp = Load16(actor + 0x591C);
  if (!stage || stage == 0xFFFF || !maxHp || maxHp == 0xFFFF) return;
  REXLOG_INFO("NG2 NX: player stage={} hp={}/{} pos={:.3f},{:.3f},{:.3f} pad={:08X}",
              stage, Load16(actor + 0x591E), maxHp, LoadFloat(pos), LoadFloat(pos + 4),
              LoadFloat(pos + 8), pressed);
}

// TU3 title handlers. Leave the original entries and actions intact.
REX_EXTERN(__imp__sub_8366F4D0);
REX_HOOK_RAW(sub_8366F4D0) {
  __imp__sub_8366F4D0(ctx, base);
  ng2::menu_mouse::NoteStage(false);
  REXLOG_INFO("NG2 NX: title menu built, {} entries", Load32(0x853A4A60));
  rex::FlushLogging();
}

REX_EXTERN(__imp__sub_836FE9F8);
REX_HOOK_RAW(sub_836FE9F8) {
  if (ctx.r3.u32 + 0x10 == 0x853A3B60) {
    static uint32_t previous = ~0u;
    const uint32_t cursor = Load32(0x853A4A64);
    if (cursor != previous) {
      REXLOG_INFO("NG2 NX: title draw, cursor {}", cursor);
      previous = cursor;
    }
  }
  __imp__sub_836FE9F8(ctx, base);
}
