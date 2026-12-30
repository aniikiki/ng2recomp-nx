// NG2 on Horizon. Keep asset and log paths relative to the launched NRO.
#include "generated/default/ng2_init.h"
#include "mission_reads.h"
#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/rex_app.h>
#include <rex/system.h>
#include <rex/system/xmemory.h>
#ifdef NG2_NX_SMOKE
#include <rex/input/device_assignment.h>
#include <rex/input/input_system.h>
#include "null_audio.h"
#include "script_input.h"
#else
#include <algorithm>
#include <plume_deko3d.h>

// The alpha variants in ng2_cache.S are sorted by plume's source hash.
struct AlphaShader {
  uint64_t key;
  uint32_t offset, size;
};
static_assert(sizeof(AlphaShader) == 16);
extern const AlphaShader g_ng2AlphaTable[];
extern const uint8_t g_ng2AlphaCode[];
extern const size_t g_ng2AlphaCount;

static bool LookupAlpha(uint64_t key, std::vector<uint8_t>& code) {
  const auto* end = g_ng2AlphaTable + g_ng2AlphaCount;
  const auto* it = std::lower_bound(g_ng2AlphaTable, end, key,
                                   [](const AlphaShader& a, uint64_t b) { return a.key < b; });
  if (it == end || it->key != key) return false;
  const auto* first = g_ng2AlphaCode + it->offset;
  code.assign(first, first + it->size);
  return true;
}
#endif
#include "aspect.h"
#include "camera.h"
#include "dlc.h"
#include "diagnostics.h"
#include "settings.h"
#include "gpu/native_gpu.h"
#include "gpu/video.h"
#include "guest_addrs.h"

#ifdef __SWITCH__
// Without a registered value, the SDK defaults to writing rex_profile.log.
REXCVAR_DEFINE_BOOL(switch_profile_report, false, "Diagnostics",
                    "Enable SDK reports when perf.flag is present at launch");
#endif

extern "C" void Ng2TraceFileReads(bool);
extern "C" void Ng2DrainFileReads();

namespace {
class Ng2Switch final : public rex::ReXApp {
#ifdef __SWITCH__
  bool compressDepth = true;
  bool zcull = true;
#endif
 public:
  using rex::ReXApp::ReXApp;

  static std::unique_ptr<rex::ui::WindowedApp> Create(rex::ui::WindowedAppContext& ctx) {
    return std::unique_ptr<Ng2Switch>(new Ng2Switch(ctx, "ng2", PPCImageConfig));
  }

  void OnConfigurePaths(rex::PathConfig& paths) override {
#ifdef NG2_NX_SMOKE
    // Keep test settings, pipeline cache and saves in the disposable test directory.
    if (const char* config = std::getenv("NG2_CONFIG")) paths.config_path = config;
#endif
    auto root = paths.config_path.parent_path();
    if (paths.game_data_root.empty()) paths.game_data_root = root / "disc";
    paths.user_data_root = root / "userdata";
    paths.cache_root = paths.user_data_root / "cache";
    std::error_code ec;
    ng2::nx::perfEnabled = std::filesystem::is_regular_file(root / "perf.flag", ec);
#if defined(__SWITCH__)
    compressDepth = !std::filesystem::is_regular_file(root / "uncompressed.flag", ec);
    zcull = !std::filesystem::is_regular_file(root / "nozcull.flag", ec);
    ng2::nx::ConfigureAppCores();
#endif
    // Allow for the per-frame timelines in the existing rotating log.
    if (ng2::nx::perfEnabled) rex::cvar::SetFlagByName("log_max_file_size_mb", "32");
    std::filesystem::create_directories(paths.cache_root, ec);
    ng2::video::SetPipelineListPath(paths.cache_root / "ng2-pipelines.bin");
    ng2::video::SetAppContext(&app_context());
  }

  void OnPostInitLogging() override {
    ng2::nx::LoadSettings(user_data_root());
    for (auto [key, value] : {std::pair{"protect_zero", "false"}, {"net_bind_loopback", "true"},
                              {"input_xbox_layout", "false"}, {"frame_rate_mode", "0"}, {"render_scale", "1"},
                              {"antialiasing", "1"}, {"anisotropic_filtering", "0"}, {"async_pipelines", "false"},
                              {"vsync", "true"}, {"present_mode", "1"}, {"frame_pacing", "1"}}) {
      rex::cvar::SetFlagByName(key, value);
    }
#ifdef NG2_NX_SMOKE
    REXLOG_INFO("NG2 NX M4 - Linux smoke test, TU3, Vulkan, 960x540, 60 Hz, v" NG2_VERSION);
#else
    rex::cvar::SetFlagByName("switch_profile_report", ng2::nx::perfEnabled ? "true" : "false");
    // XMA has a delivery deadline. Use the same audio cores (1,2) with
    // both launchers instead of importing the SDK's ME2-specific choice.
    rex::cvar::SetFlagByName("switch_xma_core_mask", "0");
    REXLOG_INFO("NG2 NX M4 - TU3, deko3d, 960x540, 60 Hz, v" NG2_VERSION);
    plume::SetDeko3DLogCallback([](const char* line) { REXLOG_INFO("deko3d: {}", line); });
#endif
    if (ng2::nx::perfEnabled)
      REXLOG_INFO("NG2 NX perf.flag enabled format=2 budget_ns={}", ng2::nx::frameBudgetNs);
  }

  void OnPreSetup(rex::RuntimeConfig& config) override {
    config.gpu_plugin.clear();
    config.graphics = ng2::gpu::CreateNativeGraphicsSystem();
#ifdef NG2_NX_SMOKE
    config.audio_factory = REX_AUDIO_BACKEND(ng2::NullAudioSystem);
    config.input_factory = [](bool tool_mode) -> std::unique_ptr<rex::system::IInputSystem> {
      auto input = rex::input::CreateDefaultInputSystem(tool_mode);
      if (auto script = ng2::ScriptInputDriver::FromEnvironment()) input->AddDriver(std::move(script));
      input->SetDeviceAssignment(std::make_unique<rex::input::SharedAssignment>());
      return input;
    };
#endif
  }

  void OnPostLoadXexImage() override {
    auto* heap = runtime()->memory()->LookupHeap(ng2::aspect::kConstantAddress);
    if (heap && heap->Protect(ng2::aspect::kConstantAddress, 4,
                              rex::memory::kMemoryProtectRead | rex::memory::kMemoryProtectWrite))
      ng2::aspect::SetConstantWritable(true);
    ng2::camera::WriteCameraCode(runtime()->memory());
    REXLOG_INFO("NG2 NX: loaded XEX from {}", game_data_root().string());
  }

  void OnPostSetup() override {
    std::error_code ec;
    if (std::filesystem::file_size(game_data_root() / "default.xexp", ec) != ng2::addrs::kTitleUpdate3Size) {
      REXLOG_ERROR("NG2 NX: missing World TU3 default.xexp");
      rex::FlushLogging();
      std::_Exit(1);
    }
#ifndef NG2_NX_SMOKE
    // Combine consecutive barriers only when there is no intervening GPU
    // work. Plume retains the strongest wait and all cache invalidations.
    auto options = plume::Deko3DGetOptions();
    options.mergeBarriers = true;
    // Write-only transitions keep their ordering. Invalidate the texture
    // cache at the following shader/depth read, where it is needed.
    options.leanBarriers = true;
    // Lossless depth storage and hierarchical culling have independent
    // controls. Keep the existing depth tests for decals and particles.
    options.depthCompression = compressDepth;
    options.zcull = zcull;
    plume::Deko3DSetOptions(options);
    plume::Deko3DSetSwapChainSize(1280, 720);
    plume::SetDeko3DShaderCache(LookupAlpha, {});
    REXLOG_INFO("NG2 NX: {} precompiled alpha variants", g_ng2AlphaCount);
#endif
    if (!ng2::video::CreateHostDevice()) {
      REXLOG_ERROR("NG2 NX: renderer initialization failed");
      rex::FlushLogging();
      std::_Exit(1);
    }
    if (ng2::nx::perfEnabled) ng2::nx::LogCalibration();
    REXLOG_INFO("NG2 NX: renderer ready");
  }

  void OnPreLaunchModule() override {
    ng2::dlc::InstallPackages(runtime()->kernel_state(), game_data_root(), user_data_root());
    auto& reads = ng2::nx::missionReads();
    reads.trace = ng2::nx::perfEnabled;
    Ng2TraceFileReads(reads.trace);
    reads.disc = ng2::nx::MissionReads::Range::normalized(game_data_root());
    const auto package = user_data_root() / "0000000000000000/544307D5/00000002"
                         / "F591AD78AA8F87452542887FF97DCF985459A18054";
    const bool sprite = reads.sprite.load(package / "sprite/game_mission/game_mission.spr", 0, reads.spriteBytes);
    const bool menu = reads.menu.load(game_data_root() / "other.ng2", reads.menuStart, reads.menuBytes);
    reads.archives.start(reads.disc, [] {
#ifdef __SWITCH__
      svcSetThreadPriority(threadGetCurHandle(), 0x36);
#endif
    });
    if (reads.trace) REXLOG_INFO("NG2 NX archive index={}", reads.archives.running.load());
    if (reads.trace) REXLOG_INFO("NG2 NX preload mission={} menu={}", sprite, menu);
  }

  void OnPostLaunchModule(rex::system::XThread*) override {
    REXLOG_INFO("NG2 NX: starting guest");
    rex::FlushLogging();
  }

  void OnShutdown() override {
    Ng2DrainFileReads();
    ng2::nx::missionReads().stop();
    ng2::video::DestroyHostDevice();
  }
};
}  // namespace

REX_DEFINE_APP(ng2, Ng2Switch::Create)
