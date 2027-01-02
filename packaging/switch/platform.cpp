// Switch runs the guest XMedia player. Observe the original draw calls so
// aspect and pacing hooks recognize its frames without the SDL movie backend.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string>
#include <rex/hook.h>
#include <rex/memory/utils.h>
#include "diagnostics.h"
#include "mission_reads.h"
#include "settings.h"
#include "frame_stats.h"
#include "texture_schedule.h"
#include "render_rings.h"
#include "resolve_read.h"
#include "controls.h"
#include "gpu/guest.h"
#include "gpu/video.h"
#include "menu_mouse.h"
#include "movie/movie.h"

#ifdef __SWITCH__
#include <switch.h>
#include <plume_deko3d.h>
extern "C" void* RexGmShadowFor(uint64_t window_address);
extern "C" bool RexGmReadOnlyAlias(const uint8_t* src, size_t bytes, const uint8_t** result);
extern "C" bool RexGmReadOnlyBatch(const uint8_t* src, size_t bytes, const uint32_t* ranges,
                                    size_t count, const uint8_t** aliases);
extern "C" void RexSwitchPerfCount(unsigned id);
extern "C" void RexSwitchPerfReadQueue(u64* values);
extern "C" void RexSwitchPerfResolution(unsigned width, unsigned height);
#endif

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
std::atomic<int64_t> jobPostNs{}, frameReadyNs{}, firstReadyNs{};
std::atomic<uint32_t> jobPosts{};
// One maximum per size class per swap. The workers overlap, so adding
// their elapsed times would overstate the effect on presentation.
std::atomic<int64_t> shortPlacementNs{}, longPlacementNs{};
int64_t ClockNs() {
  return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}
std::atomic<uint64_t> displayedFrames{};
std::atomic<uint32_t> ringReuses{};
std::atomic<uint32_t> resolveAliases{};
std::atomic<uint64_t> resolveAliasBytes{};
ng2::nx::ResolveCounter sampledResolves;
std::atomic<uint64_t> lateAliasBytes{};
std::atomic<uint64_t> lateDirectBytes{};
// Publish scene and event together for the presentation thread.
std::atomic<uint32_t> sceneEvent{};
std::atomic<uint32_t> scenario{}, buttons{};
std::atomic<int64_t> logicCpu{-1};
std::atomic<bool> chapterOne{}, chapterCard{}, opening{}, preparingChapter{}, streamingTextures{};
std::atomic<uint32_t> textureLoad{};
std::atomic<uint32_t> loadingMission{};

enum class ReadKind { Resolve, Sample, Late };
#ifdef __SWITCH__
const uint8_t* ShadowAlias(uint8_t* p) {
  return static_cast<const uint8_t*>(RexGmShadowFor(reinterpret_cast<uintptr_t>(p)));
}

size_t ReadableTextureSpan(uint8_t* page, size_t length) {
  rex::memory::PageAccess access;
  if (!rex::memory::QueryProtect(page, length, access) ||
      (access != rex::memory::PageAccess::kReadOnly && access != rex::memory::PageAccess::kReadWrite))
    return 0;
  return length;
}
#endif

const uint8_t* GuestReadAlias(uint8_t* source, uint32_t size, [[maybe_unused]] ReadKind kind) {
#ifdef __SWITCH__
  // One lookup for the complete read, with the permission check and
  // backing lookup under the same lock. Keep the general path for
  // separate backing chunks, which may have adjacent shadow addresses.
  const uint8_t* mapped = nullptr;
  if (RexGmReadOnlyAlias(source, size, &mapped)) return mapped;
  // Horizon may unmap a logically read-only page. The exception handler
  // reads the very same bytes via this alias, one instruction at a time.
  auto readOnly = [](uint8_t* page, size_t bytes) {
    size_t span = bytes;
    rex::memory::PageAccess access;
    return rex::memory::QueryProtect(page, span, access) &&
           access == rex::memory::PageAccess::kReadOnly && span >= bytes;
  };
  auto alias = ShadowAlias;
#else
  // The large surface and render ring use the 64 KiB view. Small resolves
  // use the 4 KiB heap with its one-page bias.
  const uint32_t view = kind == ReadKind::Resolve ? 0xE0000000u : 0xA0000000u;
  const uint32_t bias = kind == ReadKind::Resolve ? 4096 : 0;
  auto alias = [=](uint8_t* p) {
    return ng2::guest::Virtual(view + uint32_t(p - ng2::guest::Physical(0)) - bias);
  };
  auto readOnly = [=](uint8_t* page, size_t bytes) {
    const auto offset = uint32_t(page - ng2::guest::Physical(0));
    auto* heap = rex::Runtime::instance()->memory()->GetPhysicalHeap();
    if (!heap || offset < bias || offset + bytes > heap->heap_size()) return false;
    for (size_t i = 0; i < bytes; i += 4096) {
      uint32_t protect = 0;
      if (!heap->QueryProtect(offset + i, &protect) ||
          protect != rex::memory::kMemoryProtectRead) return false;
    }
    return true;
  };
#endif
  // Never retain the pointer across a ring rotation or permission change.
  return ng2::nx::ReadOnlySpan(source, size, readOnly, alias);
}
}  // namespace

#ifdef __SWITCH__
// A localized title may have the English atlas elsewhere in guest RAM.
// Don't fault in hundreds of MB during the scan. The SDK backs each
// committed 4 KiB page, even when its CPU view is temporarily read-only.
const uint8_t* ng2::nx::AtlasPage(uint32_t offset) {
  auto* page = guest::Physical(offset);
  return ReadableTextureSpan(page, 4096) >= 4096 ? ShadowAlias(page) : nullptr;
}
#endif

// A texture header may have been relocated several swaps ago. Never retain
// its backing pointer or fault in a page a streaming load has already freed.
bool ng2::nx::CopyTexturePages(uint8_t* dst, uint32_t offset, uint32_t bytes) {
  if (!bytes) return true;
  if (offset % 4096 || uint64_t(offset) + bytes > (512u << 20)) return false;
#ifdef __SWITCH__
  return CopyReadablePages(dst, guest::Physical(offset), bytes, ReadableTextureSpan, ShadowAlias);
#else
  auto* heap = rex::Runtime::instance()->memory()->GetPhysicalHeap();
  if (!heap || offset + bytes > heap->heap_size()) return false;
  for (uint32_t i = 0; i < bytes; i += 4096) {
    uint32_t protect = 0;
    if (!heap->QueryProtect(offset + i, &protect) ||
        !(protect & rex::memory::kMemoryProtectRead)) return false;
    auto* page = guest::Physical(offset + i);
    std::memcpy(dst + i, page, std::min(4096u, bytes - i));
  }
  return true;
#endif
}

const uint8_t* ng2::nx::ResolveReadAlias(uint8_t* source, uint32_t size) {
  if (size > (64u << 10)) return nullptr;
  auto* data = GuestReadAlias(source, size, ReadKind::Resolve);
  if (perfEnabled && data) {
    resolveAliases.fetch_add(1, std::memory_order_relaxed);
    resolveAliasBytes.fetch_add(size, std::memory_order_relaxed);
  }
  return data;
}

const uint8_t* ng2::nx::ResolveSampleAlias(uint8_t* source, uint32_t size) {
  return GuestReadAlias(source, size, ReadKind::Sample);
}

bool ng2::nx::ReadResolveTail(uint8_t* source, uint32_t size, ResolveTail& tail) {
  if (size <= (64u << 10)) return false;
  const ResolveTail::Ranges ranges(size);
#ifdef __SWITCH__
  if (!RexGmReadOnlyBatch(source, size, ranges.spans, ResolveTail::count, tail.data)) return false;
#else
  for (unsigned i = 0; i < ResolveTail::count; ++i) {
    const auto* p = ResolveSampleAlias(source + ranges.spans[2 * i], ranges.spans[2 * i + 1]);
    if (!p) return false;
    tail.data[i] = p;
  }
#endif
  return true;
}

void ng2::nx::ObserveSampledResolve(uint32_t aliasBytes, bool batched) {
  sampledResolves.add(aliasBytes, batched);
}

const uint8_t* ng2::nx::LateReadAlias(uint8_t* source, uint32_t size) {
  const auto* data = GuestReadAlias(source, size, ReadKind::Late);
#ifdef NG2_NX_SMOKE
  if (data && std::memcmp(data, source, size) != 0) {
    REXLOG_ERROR("NG2 NX late read alias mismatch at {:#x} ({} bytes)",
                 uint32_t(source - ng2::guest::Physical(0)), size);
    std::abort();
  }
#endif
  if (perfEnabled)
    (data ? lateAliasBytes : lateDirectBytes).fetch_add(size, std::memory_order_relaxed);
  return data;
}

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
// Record only the job that actually posts the completion event, never
// take a timestamp for every callback. No logging on the guest workers.
void ng2::nx::ObserveJobPost() {
  const auto now = ClockNs();
  auto last = jobPostNs.load(std::memory_order_relaxed);
  while (now > last && !jobPostNs.compare_exchange_weak(last, now, std::memory_order_relaxed)) {}
  jobPosts.fetch_add(1, std::memory_order_relaxed);
}

int64_t ng2::nx::StartPlacementBatch() { return ClockNs(); }

void ng2::nx::FinishPlacementBatch(int64_t start, uint32_t count) {
  const auto elapsed = ClockNs() - start;
  auto& slot = count > 1024 ? longPlacementNs : shortPlacementNs;
  auto previous = slot.load(std::memory_order_relaxed);
  while (elapsed > previous && !slot.compare_exchange_weak(previous, elapsed, std::memory_order_relaxed)) {}
}

void ng2::nx::ObserveFrameReady() {
  const auto now = ClockNs();
  int64_t empty = 0;
  firstReadyNs.compare_exchange_strong(empty, now, std::memory_order_relaxed);
  frameReadyNs.store(now, std::memory_order_relaxed);
}

void ng2::nx::ObserveLogicFrame() {
  scriptTrace.logicBegin = ClockNs();
  logicCpu.store(SampleCpu(CpuRole::Logic), std::memory_order_relaxed);
  logicTicks.fetch_add(1, std::memory_order_relaxed);
}

void ng2::nx::LogLogicKick() {
  auto& tr = scriptTrace;
  if (tr.logicBegin) {
    const auto kick = ClockNs();
    static thread_local std::string rows;
    static thread_local unsigned count;
    if (rows.empty()) rows.reserve(640);
    if (count) rows += ',';
    fmt::format_to(std::back_inserter(rows), "{}/{}/{}/{}/{}",
                   logicTicks.load(std::memory_order_relaxed), tr.logicBegin, kick,
                   tr.handoff, tr.vblank);
    if (++count == 8) {
      REXLOG_INFO("NG2 NX kick tick_ns={}", rows);
      rows.clear();
      count = 0;
    }
  }
  tr.logicBegin = tr.handoff = tr.vblank = 0;
}

static thread_local uint64_t lastSwapAttempt;

void ng2::nx::LogPassDecision(PassDecision decision, int64_t shift, int64_t drift,
                              int64_t left, int64_t elapsed, int64_t front, int64_t backend,
                              int64_t step, uint32_t queued, int64_t margin,
                              int64_t tolerance, uint32_t inFlight) {
  // Signed nanoseconds relative to the two windows. Do not compare the
  // device timestamp domain with the host clock.
  if (!lastSwapAttempt) return;
  static thread_local std::string rows;
  static thread_local unsigned count;
  if (rows.empty()) rows.reserve(1152);
  if (count) rows += ',';
  fmt::format_to(std::back_inserter(rows), "{}/{}/{}/{}/{}/{}/{}/{}/{}/{}/{}/{}/{}",
                 lastSwapAttempt, unsigned(decision), shift, drift, left, elapsed,
                 front, backend, step, queued, margin, tolerance, inFlight);
  if (++count == 8) {
    REXLOG_INFO("NG2 NX cadence attempt_ns={}", rows);
    count = 0;
    rows.clear();
  }
}

ng2::nx::SwapSample ng2::nx::CaptureSwap(int64_t queuedNs, bool threaded) {
  static uint64_t attempt = 0;
  // Link events by their times, not by assuming a fixed number of worker
  // batches per logic tick. A zero means no event in this swap window.
  struct Entry { uint32_t posts; int64_t job, ready, small, large, first; };
  static std::array<Entry, 32> events;
  static int64_t previous;
  const auto now = ClockNs();
  auto age = [now](int64_t t) { return t > previous && t <= now ? now - t : int64_t(0); };
  events[attempt % events.size()] = {jobPosts.exchange(0, std::memory_order_relaxed),
      age(jobPostNs.load(std::memory_order_relaxed)), age(frameReadyNs.load(std::memory_order_relaxed)),
      shortPlacementNs.exchange(0, std::memory_order_relaxed),
      longPlacementNs.exchange(0, std::memory_order_relaxed),
      firstReadyNs.exchange(0, std::memory_order_relaxed)};
  previous = now;
  if ((attempt + 1) % events.size() == 0) {
    std::string data;
    data.reserve(1024);
    for (const auto& e : events) fmt::format_to(std::back_inserter(data), "{},{},{}/", e.posts, e.job, e.ready);
    REXLOG_INFO("NG2 NX jobs first={} last={} count_jobAgeNs_readyAgeNs={}",
                attempt + 2 - events.size(), attempt + 1, data);
    // Another writer can store the same ready bit after rendering began.
    // Keep the original last-store metric and the first timestamp separately.
    data.clear();
    for (const auto& e : events) {
      if (!data.empty()) data.push_back(',');
      fmt::format_to(std::back_inserter(data), "{}", e.first);
    }
    REXLOG_INFO("NG2 NX ready first={} last={} first_ns={}",
                attempt + 2 - events.size(), attempt + 1, data);
    if (std::any_of(events.begin(), events.end(), [](const Entry& e) { return e.small || e.large; })) {
      data.clear();
      for (const auto& e : events) fmt::format_to(std::back_inserter(data), "{},{}/", e.small, e.large);
      REXLOG_INFO("NG2 NX placement first={} last={} maxSmallNs_maxLargeNs={}",
                  attempt + 2 - events.size(), attempt + 1, data);
    }
  }
  // Read the final guest control word before the draw worker can lag a
  // frame behind. The SDK keep-alive swap is counted independently.
  const auto decision = pendingScene;
  pendingScene = Tu3Scene::Unknown;
  lastSwapAttempt = attempt + 1;
  const auto effective = decision != Tu3Scene::Unknown && Load32(0x83C07880) != 0
                             ? Tu3Scene::Reused : decision;
  const SwapSample sample{queuedNs, SampleCpu(CpuRole::Producer), logicCpu.load(std::memory_order_relaxed),
          ++attempt, logicTicks.load(std::memory_order_relaxed),
          sceneEvent.load(std::memory_order_relaxed), scenario.load(std::memory_order_relaxed),
          buttons.load(std::memory_order_relaxed), unsigned(threaded), effective};
  auto& tr = scriptTrace;
  if (tr.renderBegin) {
    // Capture both passes independently. Never infer an unobserved second
    // picture from the script rate or treat a missing observation as zero.
    static thread_local std::string rows;
    static thread_local unsigned count;
    if (rows.empty()) rows.reserve(1408);
    if (count) rows += ',';
    fmt::format_to(std::back_inserter(rows), "{}/{}/{}/{}/{}/{}/{}/{}/{}/{}/{}",
                   sample.attempt, sample.tick, tr.pass, tr.alphaPpm, tr.renderBegin,
                   tr.passBegin, tr.prepared, queuedNs, tr.predicted, tr.frameWait, tr.fence);
    if (++count == 8) {
      REXLOG_INFO("NG2 NX picture attempt_ns={}", rows);
      rows.clear();
      count = 0;
    }
  }
  tr.renderBegin = tr.frameWait = tr.fence = 0;
  return sample;
}

bool ng2::nx::ReuseRenderRing(uint32_t lr, uint32_t address, uint32_t size, uint32_t prot) {
  // Only the render thread calls these ten guest sites.
  static thread_local RenderRings rings;
  const bool reuse = rings.Reuse(lr, address, size, prot, [](uint32_t addr, uint32_t bytes) {
    auto* heap = rex::Runtime::instance()->memory()->LookupHeap(addr);
    return heap && heap->QueryRangeAccess(addr, addr + bytes - 1) == rex::memory::PageAccess::kReadWrite;
  });
  if (perfEnabled && reuse) ringReuses.fetch_add(1, std::memory_order_relaxed);
  return reuse;
}

uint64_t ng2::nx::DisplayedFrames() {
  return displayedFrames.load(std::memory_order_relaxed);
}

void ng2::nx::NoteDisplayedFrame() {
  // The scheduler and overlays still need real frame progression when the
  // profiler is disabled. Keep this path out of the report writer's stack.
  [[maybe_unused]] auto previous = displayedFrames.fetch_add(1, std::memory_order_relaxed);
#ifdef __SWITCH__
  if (!previous) RexSwitchPerfResolution(960, 540);
  RexSwitchPerfCount(0);
#endif
}

#ifdef __SWITCH__
static thread_local u64 beforePresent[4];

void ng2::nx::BeginPresentSample() {
  RexSwitchPerfReadQueue(beforePresent);
}
#endif

void ng2::nx::ObservePresent(int64_t nowNs, bool success, bool keepAlive,
                             int64_t acquireNs, int64_t presentNs, const FrameDetails& details) {
  static FrameStats stats;
  if (success && !keepAlive && details.source.attempt) {
#ifdef __SWITCH__
    u64 after[4];
    RexSwitchPerfReadQueue(after);
#endif
    static std::string deliveries;
    static unsigned count;
    if (count) deliveries += ',';
    fmt::format_to(std::back_inserter(deliveries), "{}/{}/{}/{}", details.source.attempt,
                   nowNs - presentNs, nowNs, details.paceNs);
#ifdef __SWITCH__
    // Counter deltas are process-wide. Preserve both call counts so the
    // reader can reject overlaps instead of assigning them to this frame.
    fmt::format_to(std::back_inserter(deliveries), "/{}/{}/{}/{}",
                   after[0] - beforePresent[0], armTicksToNs(after[1] - beforePresent[1]),
                   after[2] - beforePresent[2], armTicksToNs(after[3] - beforePresent[3]));
#endif
    if (++count == 16) {
      REXLOG_INFO("NG2 NX delivery attempt_ns={}", deliveries);
      deliveries.clear();
      count = 0;
    }
  }
  if (success && !keepAlive)
    CollectSample(details, nowNs, acquireNs, presentNs, DisplayedFrames());
  const auto state = sceneEvent.load(std::memory_order_relaxed);
  const auto r = stats.Record(nowNs, logicTicks.load(std::memory_order_relaxed),
                              Scene(state >> 16), success, keepAlive, acquireNs, presentNs,
                              details, uint16_t(state));
  if (!r) return;
  const auto sampled = sampledResolves.take();
  constexpr const char* scenes[] = {"other", "menu", "cutscene", "gameplay", "mixed"};
  REXLOG_INFO("NG2 NX FPS scene={} fps={:.2f} logic_hz={:.2f} frames={} window_ms={:.2f} "
              "avg_ms={:.2f} p95_ms={:.2f} max_ms={:.2f} ge25ms={} ge50ms={} "
              "repeats={} failures={} acquire_ms={:.2f} present_ms={:.2f} "
              "resolve_aliases={} resolve_alias_bytes={} late_alias_bytes={} late_direct_bytes={} ring_reuses={} "
              "sampled_resolves={} sampled_alias_bytes={} sampled_batches={} seq={} end_frame={} intervals={} "
              "over_budget={} peak_frame={} max_ns={} peak_acquire_ns={} peak_present_ns={} budget_ns={}",
              scenes[static_cast<unsigned>(r->scene)], r->fps, r->logicHz, r->frames,
              r->windowMs, r->meanMs, r->p95Ms, r->maxMs, r->over25, r->over50,
              r->repeats, r->failures, r->acquireMs, r->presentMs,
              resolveAliases.exchange(0, std::memory_order_relaxed),
              resolveAliasBytes.exchange(0, std::memory_order_relaxed),
              lateAliasBytes.exchange(0, std::memory_order_relaxed),
              lateDirectBytes.exchange(0, std::memory_order_relaxed),
              ringReuses.exchange(0, std::memory_order_relaxed),
              sampled.count, sampled.bytes, sampled.batches,
              r->sequence, r->endFrame, r->intervals, r->overBudget, r->peakFrame, r->peakNs,
              r->peakAcquireNs, r->peakPresentNs, frameBudgetNs);
  if (r->intervals) {
    // Submit one batch to the existing log writer. No file open, flush or
    // string formatting for each individual present.
    std::string gaps;
    gaps.reserve(r->intervals * 10);
    for (auto ns : stats.Intervals()) {
      if (!gaps.empty()) gaps += ',';
      fmt::format_to(std::back_inserter(gaps), "{}", ns);
    }
    REXLOG_INFO("NG2 NX intervals seq={} first={} ns={}", r->sequence,
                r->endFrame - r->intervals + 1, gaps);
    LogSamples(r->sequence, r->endFrame, r->intervals);
    const auto& d = r->peak;
    REXLOG_INFO("NG2 NX peak seq={} frame={} scene={} event={:04X} tick={} gap_ns={} "
                "draws={} draw_ns={} sync_ns={} texture_ns={} pipeline_ns={} resolve_ns={} "
                "wait_ns={} submit_wait_ns={} fence_ns={} prep_ns={} prep_bytes={} "
                "queue_ns={} submit_ns={} pace_ns={} acquire_ns={} present_ns={} "
                "textures={} texture_bytes={} create_texture_ns={} pipelines={} create_pipeline_ns={} "
                "shaders={} create_shader_ns={}",
                r->sequence, r->peakFrame, scenes[unsigned(r->peakScene)], r->peakEvent,
                r->peakTick, r->peakNs, d.draws, d.drawNs, d.syncNs, d.textureNs, d.pipelineNs,
                d.resolveNs, d.waitNs, d.submitWaitNs, d.fenceNs, d.prepNs, d.prepBytes,
                d.queueNs, d.submitNs, d.paceNs, r->peakAcquireNs, r->peakPresentNs,
                d.textures, d.textureBytes, d.createTextureNs, d.pipelines, d.createPipelineNs,
                d.shaders, d.createShaderNs);
  }
#ifdef __SWITCH__
  int64_t waits[int(video::WaitKind::kCount)];
  video::TakeWaitTimes(waits);
  REXLOG_INFO("NG2 NX waits seq={} handoff_ns={} frame_ns={} vblank_ns={} guest_fence_ns={}",
              r->sequence, waits[0], waits[1], waits[2], waits[3]);
  // Read the backend's completed command-list totals only once per
  // reporting window. Never flush or wait for the GPU for diagnostics.
  const auto& gpu = plume::GetDeko3DStats();
  REXLOG_INFO("NG2 NX deko totals seq={} draws={} full={} fragments={} invalidate={} uploads={} compiles={}",
              r->sequence, gpu.draws.load(std::memory_order_relaxed),
              gpu.barriersFull.load(std::memory_order_relaxed),
              gpu.barriersFragments.load(std::memory_order_relaxed),
              gpu.barriersImageInvalidate.load(std::memory_order_relaxed),
              gpu.copyUpload.load(std::memory_order_relaxed),
              gpu.shaderCompiles.load(std::memory_order_relaxed));
#endif
}

// TU3 scenario and entry fields from stage_jump.cpp. Keep the original
// scenario selection, including on the first run without a profile.
REX_EXTERN(__imp__sub_82445080);
REX_HOOK_RAW(sub_82445080) {
  const auto stage = ng2::guest::Load16(0x842B033E);
  ng2::nx::missionReads().archives.clear();
  const bool first = stage == 9;
  // Keep the load profile independent of the optional telemetry scenario.
  loadingMission.store(ng2::nx::MissionLoad(stage) ? stage : 0, std::memory_order_relaxed);
  if (ng2::nx::perfEnabled)
    scenario.store(ng2::guest::Load16(0x842B033E), std::memory_order_relaxed);
  chapterOne.store(first, std::memory_order_relaxed);
  const auto entry = ng2::guest::Load16(0x842B033C);
  chapterCard.store(first && entry == 0xFFFF, std::memory_order_relaxed);
  streamingTextures.store(false, std::memory_order_relaxed);
  textureLoad.store((textureLoad.load(std::memory_order_relaxed) + 2u) | 1u,
                    std::memory_order_relaxed);
  preparingChapter.store(first, std::memory_order_relaxed);
  opening.store(false, std::memory_order_relaxed);
  if (first) {
    ng2::nx::missionReads().beginChapter([] {
#ifdef __SWITCH__
      svcSetThreadPriority(threadGetCurHandle(), 0x36);
#endif
    });
  }
  REXLOG_INFO("NG2 NX: scenario {} entry {:04X}", stage, entry);
  rex::FlushLogging();
  __imp__sub_82445080(ctx, base);
}

bool ng2::nx::OpeningActive() {
  return opening.load(std::memory_order_relaxed);
}

uint32_t ng2::nx::LoadingMission() {
  return loadingMission.load(std::memory_order_relaxed);
}

bool ng2::nx::PreparingChapter() {
  return preparingChapter.load(std::memory_order_relaxed);
}

bool ng2::nx::StreamingTextures() {
  return streamingTextures.load(std::memory_order_relaxed);
}

uint32_t ng2::nx::TextureLoad() {
  return textureLoad.load(std::memory_order_relaxed);
}

void ng2::nx::ObserveFrame(bool hud, bool menu, bool cutscene, uint16_t event, uint32_t pressed) {
  using namespace ng2::guest;
  static unsigned previous = 0;
  static uint16_t previousEvent = 0xFFFF;
  const unsigned phase = unsigned(hud) | unsigned(menu) << 1 | unsigned(cutscene) << 2;
  const bool playing = hud && !menu && !cutscene;
  if (streamingTextures.load(std::memory_order_relaxed) != playing) {
    // A checkpoint can go directly to gameplay without opening event 3.
    // End its loading window even when the previous HUD phase was identical.
    if (playing) {
      textureLoad.fetch_and(~1u, std::memory_order_relaxed);
      loadingMission.store(0, std::memory_order_relaxed);
    }
    streamingTextures.store(playing, std::memory_order_relaxed);
  }
  if (preparingChapter.load(std::memory_order_relaxed)) {
    static ChapterHud chapterHud;
    const bool fromCard = chapterCard.load(std::memory_order_relaxed);
    if (chapterHud.release(TextureLoad() >> 1, playing, fromCard, event) &&
        preparingChapter.exchange(false, std::memory_order_relaxed))
      missionReads().cancelChapter();
  }
  const bool changed = previous != phase || (cutscene && event != previousEvent);
  if (perfEnabled) buttons.store(pressed, std::memory_order_relaxed);
#ifdef NG2_NX_SMOKE
  // Check TU3's actual button edges after SDK merging and action remapping.
  if (perfEnabled && (pressed & 0xF0))
    REXLOG_INFO("NG2 NX: guest face={:02X}", pressed & 0xF0);
#endif
  static unsigned openingTicks = 0;
  if (opening.load(std::memory_order_relaxed) && openingTicks < 360 &&
      ++openingTicks == 360 && cutscene && event == 3)
    missionReads().allowChapterReads();
  if (changed) {
    const bool active = chapterOne.load(std::memory_order_relaxed) && cutscene && event == 3;
    const bool wasOpening = opening.exchange(active, std::memory_order_relaxed);
    if (active && !wasOpening) openingTicks = 0;
    if (wasOpening && !active && preparingChapter.exchange(false, std::memory_order_relaxed)) {
      missionReads().cancelChapter();
    }
    previous = phase;
    previousEvent = event;
    if (!perfEnabled) return;
    const auto scene = cutscene ? Scene::Cutscene : menu ? Scene::Menu :
                       hud ? Scene::Gameplay : Scene::Other;
    sceneEvent.store((uint32_t(scene) << 16) | event, std::memory_order_relaxed);
    REXLOG_INFO("NG2 NX: hud={} menu={} cutscene={} event={:04X}", hud, menu, cutscene, event);
  }
  if (!perfEnabled || !hud || cutscene || menu) return;
  // Read the same TU3 actor fields as room_jump.cpp. No test placements,
  // health changes or automatic inputs are made by the observer.
  constexpr uint32_t actor = 0x8565B4F0, pos = actor + 0x270;
  static CombatEvents events;
  const uint16_t stage = Load16(0x85028920), maxHp = Load16(actor + 0x591C);
  if (changed || !maxHp || maxHp == 0xffff) events = {};
  if (!stage || stage == 0xffff || !maxHp || maxHp == 0xffff) return;
  // Record transitions before the throttled player sample, using the
  // same logic tick as CaptureSwap. No guest state is written.
  const auto tick = logicTicks.load(std::memory_order_relaxed);
  const auto energy = Load16(actor + 0x5942);
  const float y = LoadFloat(pos + 4);
  // Keep route samples on the observing thread. The presenting thread
  // may already be several pictures behind this tick.
  static thread_local std::string positions;
  static thread_local unsigned positionCount;
  static thread_local uint64_t positionTick = 0;
  if (tick && tick != positionTick) {
    positionTick = tick;
    // Read the charge block used by TU3 sub_8238B2D8 only while profiling.
    // The heavy-attack button alone does not establish a UT charge.
    static thread_local ChargeEvents charge;
    constexpr uint32_t playerRecord = 0x84C3DC60;
    const auto index = Virtual(actor)[0x59D3];
    if (index < 4 && Load32(playerRecord) == actor && !Virtual(playerRecord)[10] && !Virtual(actor)[0x59BF]) {
      const uint32_t block = 0x84C3DA40 + 108 * index;
      const auto previous = charge;
      if (const char* edge = charge.observe(tick, stage, index, Load16(block),
            Load16(block + 20), Load16(block + 22), Load16(block + 24))) {
        const auto& sample = charge.count ? charge : previous;
        REXLOG_INFO("NG2 NX action {} tick={} stage={} slot={} level={} count={}",
                    edge, tick, stage, index, sample.level, sample.count);
      }
    } else {
      charge = {};
    }
    if (positionCount) positions += ',';
    fmt::format_to(std::back_inserter(positions), "{}/{}/{:.3f}/{:.3f}/{:.3f}",
                   tick, stage, LoadFloat(pos), y, LoadFloat(pos + 8));
    if (++positionCount == 16) {
      REXLOG_INFO("NG2 NX route tick_stage_xyz={}", positions);
      positions.clear();
      positionCount = 0;
    }
  }
  const auto hit = events.observe(tick, stage, Load16(actor + 0x5940), energy, pressed, y);
  if (hit.spend)
    REXLOG_INFO("NG2 NX action ninpo_spend tick={} stage={} used={} left={}", tick, stage, hit.spend, energy);
  if (hit.candidate || hit.fall)
    REXLOG_INFO("NG2 NX action {} tick={} stage={} finish={} peak={:.3f} previous_y={:.3f} y={:.3f} state={:08X}",
                hit.candidate ? "izuna_candidate" : "fall", tick, stage, hit.finish, hit.peak,
                hit.previousY, y, Load32(0x84F11FF0 + 2524));
  static int64_t nextSample = 0;
  const int64_t now = NowMs();
#ifdef NG2_NX_SMOKE
  if (!changed && !pressed && now < nextSample) return;
  nextSample = now + 250;
#else
  if (!changed && now < nextSample) return;
  nextSample = now + 3000;
#endif
  REXLOG_INFO("NG2 NX: player stage={} hp={}/{} pos={:.3f},{:.3f},{:.3f} pad={:08X}",
              stage, Load16(actor + 0x591E), maxHp, LoadFloat(pos), LoadFloat(pos + 4),
              LoadFloat(pos + 8), pressed);
}

// TU3 title handlers. The settings entry replaces Marketplace, as on PC.
REX_EXTERN(__imp__sub_8366F4D0);
REX_HOOK_RAW(sub_8366F4D0) {
  __imp__sub_8366F4D0(ctx, base);
  ng2::nx::ConfigureTitle();
  ng2::menu_mouse::NoteStage(false);
  REXLOG_INFO("NG2 NX: title menu built, {} entries", Load32(0x853A4A60));
  rex::FlushLogging();
}

REX_EXTERN(__imp__sub_836FE9F8);
REX_HOOK_RAW(sub_836FE9F8) {
  if (ctx.r3.u32 + 0x10 == 0x853A3B60) {
    if (ng2::nx::TitleSettingsOpen()) return;
    static uint32_t previous = ~0u;
    const uint32_t cursor = Load32(0x853A4A64);
    if (cursor != previous) {
      REXLOG_INFO("NG2 NX: title draw, cursor {}", cursor);
      previous = cursor;
    }
  }
  __imp__sub_836FE9F8(ctx, base);
}
