// Frame-level samples for pairing one Switch session with later Docker runs.
#include "frame_stats.h"
#include "replay_trace.h"
#include "core_layout.h"
#include <array>
#include <atomic>
#include <charconv>
#include <ctime>
#include <string>
#include <thread>
#include <rex/cvar.h>
#include <rex/logging.h>

#ifdef __SWITCH__
#include <switch.h>
#include <plume_deko3d.h>
extern "C" Result __real_svcSetThreadCoreMask(Handle, s32, u64);

// Only this executable's own calls are linked here. Keep the OS mask,
// system services and all other processes untouched.
extern "C" Result __wrap_svcSetThreadCoreMask(Handle h, s32 preferred, u64 allowed) {
  auto core = ng2::nx::ApplicationCores({preferred, allowed});
  if (!core.allowed) return MAKERESULT(Module_Libnx, LibnxError_BadInput);
  return __real_svcSetThreadCoreMask(h, core.preferred, core.allowed);
}
#endif

namespace ng2::nx {
namespace {
#ifdef __SWITCH__
CoreMask ReadAffinity(Handle h) {
  s32 preferred = -1;
  u64 mask = 0;
  if (R_FAILED(svcGetThreadCoreMask(&preferred, &mask, h))) return {};
  return {preferred, mask};
}

uint64_t ProcessCores() {
  u64 mask = 0;
  return R_SUCCEEDED(svcGetInfo(&mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0)) ? mask : 0;
}

int64_t CpuNs(Handle h) {
  u64 ticks = 0;
  if (R_FAILED(svcGetInfo(&ticks, InfoType_ThreadTickCount, h, UINT64_MAX)) &&
      R_FAILED(svcGetInfo(&ticks, InfoType_ThreadTickCountDeprecated, h, UINT64_MAX))) return -1;
  return int64_t(armTicksToNs(ticks));
}

// Total CPU time and the permitted mask alone cannot establish usage.
struct Residency {
  CoreTimes last{};
  int64_t total = -1;
  uint32_t count = 0;
  CoreLocations locations;

  void sample(CpuRole role, int64_t now) {
    if (now < 0) return;
    // At most four core queries per 120 observations on either path.
    const auto interval = locations.active() ? 31u : 120u;
    if (count++ % interval != 0) return;
    constexpr const char* names[] = {"logic", "producer", "worker", "render"};
    const auto* name = names[unsigned(role)];
    const auto h = threadGetCurHandle();
    if (locations.active()) {
      if (locations.add(svcGetCurrentProcessorNumber())) {
        const auto actual = ReadAffinity(h);
        const auto& n = locations.hits;
        REXLOG_INFO("NG2 NX cpu_location role={} mask={:#x} preferred={} hits={},{},{},{}",
                    name, actual.allowed, actual.preferred, n[0], n[1], n[2], n[3]);
        locations.clear();
      }
      return;
    }
    CoreTimes current{};
    for (unsigned i = 0; i < current.size(); ++i) {
      u64 ticks = 0;
      if (R_FAILED(svcGetInfo(&ticks, InfoType_ThreadTickCount, h, i)) &&
          R_FAILED(svcGetInfo(&ticks, InfoType_ThreadTickCountDeprecated, h, i))) {
        locations.rejected = 3;
        REXLOG_INFO("NG2 NX cpu_residency role={} unavailable", name);
        return;
      }
      current[i] = armTicksToNs(ticks);
    }
    if (total >= 0) {
      CoreTimes delta{};
      const bool consistent = CoreDeltas(last, current, now - total, delta);
      locations.observe(consistent);
      if (consistent) {
        const auto actual = ReadAffinity(h);
        REXLOG_INFO("NG2 NX cpu_residency role={} mask={:#x} preferred={} "
                    "core_ns={},{},{},{} total_ns={}", name, actual.allowed, actual.preferred,
                    delta[0], delta[1], delta[2], delta[3], now - total);
      } else {
        REXLOG_INFO("NG2 NX cpu_residency role={} invalid_sample", name);
      }
    }
    last = current;
    total = now;
  }
};

uint32_t ReadClock(PcvModuleId module) {
  ClkrstSession session{};
  uint32_t hz = 0;
  if (R_SUCCEEDED(clkrstOpenSession(&session, module, 3))) {
    if (R_FAILED(clkrstGetClockRate(&session, &hz))) hz = 0;
    clkrstCloseSession(&session);
  }
  return hz;
}
#endif

int64_t ThreadNs() {
#ifdef __SWITCH__
  return CpuNs(threadGetCurHandle());
#else
  timespec t{};
  if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t)) return -1;
  return int64_t(t.tv_sec) * 1'000'000'000 + t.tv_nsec;
#endif
}

using GpuCounts = std::array<uint64_t, 7>;
GpuCounts Commands() {
#ifdef __SWITCH__
  const auto& g = plume::GetDeko3DStats();
  constexpr auto order = std::memory_order_relaxed;
  return {g.draws.load(order), g.barriersFull.load(order), g.barriersFragments.load(order),
          g.barriersImageInvalidate.load(order), g.copyUpload.load(order),
          g.copyReadback.load(order), g.shaderCompiles.load(order)};
#else
  return {};
#endif
}

struct Sample {
  FrameDetails frame;
  int64_t ageNs, acquireNs, presentNs;
  GpuCounts commands;
};

// Same interval limit as FrameStats. Allocate only for a diagnostic launch.
struct Batch {
  std::array<Sample, 128> samples;
  GpuCounts previous{};
  size_t size = 0;
};
Batch& CurrentBatch() {
  static Batch batch;
  return batch;
}

void Append(std::string& data, const Sample& sample) {
  const auto& f = sample.frame;
  const auto& src = f.source;
  auto field = [&](auto value) {
    char digits[24];
    auto end = std::to_chars(digits, digits + sizeof(digits), value).ptr;
    data.append(digits, end);
    data.push_back(',');
  };
  field(src.attempt); field(src.tick); field(src.scenario); field(src.sceneEvent >> 16);
  field(uint16_t(src.sceneEvent)); field(src.pressed);
  field(f.draws); field(f.vertices); field(f.signature);
  field(src.logicNs); field(src.producerNs); field(f.workerNs); field(f.renderNs);
  field(sample.ageNs / 1000); field(f.drawNs / 1000); field(f.syncNs / 1000);
  field(f.textureNs / 1000); field(f.pipelineNs / 1000); field(f.resolveNs / 1000);
  field(f.waitNs / 1000); field(f.submitWaitNs / 1000); field(f.fenceNs / 1000);
  field(f.prepNs / 1000); field(f.prepBytes); field(f.queueNs / 1000);
  field(f.submitNs / 1000); field(f.paceNs / 1000);
  field(sample.acquireNs / 1000); field(sample.presentNs / 1000);
  field(f.textures); field(f.textureBytes); field(f.pipelines); field(f.shaders);
  field(f.createTextureNs / 1000); field(f.createPipelineNs / 1000); field(f.createShaderNs / 1000);
  for (auto v : sample.commands) field(v);
  field(uint32_t(src.tu3Scene));
  data.back() = '/';
}
}  // namespace

#ifdef __SWITCH__
void ConfigureAppCores() {
  // The initial thread predates libnx pthread creation.
  const auto h = threadGetCurHandle();
  const auto initial = ReadAffinity(h);
  if ((initial.allowed & 8) && (initial.allowed & 7))
    svcSetThreadCoreMask(h, initial.preferred, initial.allowed);
}
#endif

void LogCalibration() {
  uint32_t cpu = 0, gpu = 0, ram = 0;
#ifdef __SWITCH__
  constexpr auto source = "switch";
  const auto actual = ReadAffinity(threadGetCurHandle());
  REXLOG_INFO("NG2 NX application_affinity process={:#x} main_mask={:#x} preferred={} limit=0x7",
              ProcessCores(), actual.allowed, actual.preferred);
  if (R_SUCCEEDED(clkrstInitialize())) {
    cpu = ReadClock(PcvModuleId_CpuBus);
    gpu = ReadClock(PcvModuleId_GPU);
    ram = ReadClock(PcvModuleId_EMC);
    clkrstExit();
  }
#else
  constexpr auto source = "docker";
#endif
  REXLOG_INFO("NG2 NX calibration format=2 source={} build=" NG2_PERF_ID
              " cpu_hz={} gpu_hz={} ram_hz={} show_fps={} scene_policy=full shadow_policy=steady", source, cpu, gpu, ram,
              rex::cvar::GetFlagByName("show_fps"));
  REXLOG_INFO("NG2 NX columns attempt,tick,scenario,phase,event,buttons,draws,vertices,signature,"
              "logic_ns,producer_ns,worker_ns,render_ns,age_us,draw_us,sync_us,texture_us,pipeline_us,"
              "resolve_us,wait_us,submit_wait_us,fence_us,prep_us,prep_bytes,queue_us,submit_us,"
              "pace_us,acquire_us,present_us,textures,texture_bytes,pipelines,shaders,"
              "create_texture_us,create_pipeline_us,create_shader_us,dk_draws,dk_full,dk_fragments,"
              "dk_invalidate,dk_uploads,dk_readbacks,dk_compiles,tu3_scene");
}

int64_t ReadThreadCpuNs() { return ThreadNs(); }

// Each role has a single writer. Reads are between successive boundaries
// on that thread. A role change or an unavailable counter has no usable delta.
int64_t SampleCpu(CpuRole role) {
  struct alignas(64) Clock {
    std::thread::id thread;
    int64_t last = -1;
#ifdef __SWITCH__
    Residency residency;
#endif
  };
  static Clock clocks[4];
  auto& c = clocks[unsigned(role)];
  const auto id = std::this_thread::get_id();
  const int64_t now = ThreadNs();
  const int64_t delta = c.thread == id && c.last >= 0 && now >= c.last ? now - c.last : -1;
#ifdef __SWITCH__
  if (perfEnabled) {
    if (c.thread != id) c.residency = {};
    c.residency.sample(role, now);
  }
#endif
  c.thread = id;
  c.last = now;
  return delta;
}

void CollectSample(const FrameDetails& frame, int64_t nowNs, int64_t acquireNs, int64_t presentNs,
                   uint64_t displayed) {
  auto& batch = CurrentBatch();
  auto totals = Commands();
  if (displayed > 1 && batch.size < batch.samples.size()) {
    auto& row = batch.samples[batch.size++];
    row = {frame, nowNs - frame.source.queuedNs, acquireNs, presentNs, totals};
    for (size_t i = 0; i < totals.size(); ++i) row.commands[i] -= batch.previous[i];
  }
  batch.previous = totals;
}

void LogSamples(uint64_t sequence, uint64_t endFrame, uint32_t count) {
  auto& batch = CurrentBatch();
  if (batch.size != count) {
    REXLOG_ERROR("NG2 NX sample count mismatch seq={} expected={} got={}", sequence, count, batch.size);
    batch.size = 0;
    return;
  }
  // Limit each line to eight frames. Only the SDK's existing buffered writer
  // touches the SD card. Never flush or request a GPU timestamp here.
  std::string data;
  data.reserve(2048);
  for (size_t i = 0; i < count;) {
    const auto first = endFrame - count + 1 + i;
    data.clear();
    const auto stop = std::min<size_t>(count, i + 8);
    while (i < stop) Append(data, batch.samples[i++]);
    data.pop_back();
    REXLOG_INFO("NG2 NX samples seq={} first={} data={}", sequence, first, data);
  }
  batch.size = 0;
}
}  // namespace ng2::nx
