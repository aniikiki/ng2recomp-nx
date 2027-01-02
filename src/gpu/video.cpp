// ng2 - Ninja Gaiden II static recompilation
//
// Native renderer: Vulkan through plume (Unleashed Recompiled's RHI), driven
// by hooks on the game's D3D calls (d3d_hooks.cpp). The game's D3D library
// keeps running (its GPU side done at its calls by native_gpu.cpp, no GPU
// emulation); at each hooked call this file reads the device and does the
// host-side work.
//
// Commands are recorded on the game's D3D thread as the calls happen and
// submitted at Swap. Render targets are host textures keyed by their EDRAM
// placement; resolves copy them into host textures keyed by the destination
// guest address, which is also how Swap finds the front buffer.

#include "video.h"
#include "kernel_waits.h"
#include "video_internal.h"

#include "../achievements.h"
#include "../aspect.h"
namespace ng2 {
bool Base720p();  // base_resolution.cpp
}  // namespace ng2
#include "../movie/movie.h"
#include "prompts.h"
#include "win_display.h"
#include "../high_fps/high_fps.h"

#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <span>
#include <functional>
#include <filesystem>
#include <thread>
#if defined(__linux__)
#include <pthread.h>
#endif
#include <cstdlib>
#include <cstring>
#include <memory>
#include <map>
#include <tuple>
#include <set>
#include <mutex>
#include <array>
#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif
#include <optional>
#include <unordered_set>
#include <algorithm>
#include <cstddef>
#include <type_traits>
#include <unordered_map>
#include <vector>

#ifdef __SWITCH__
#include <switch/arm/counter.h>
#endif

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
#include "switch_shadow.h"
#include "packaging/switch/diagnostics.h"
#include "packaging/switch/replay_trace.h"
#include "packaging/switch/frame_checks.h"
#include "packaging/switch/finish_schedule.h"
#include "packaging/switch/asset_pages.h"
#include "packaging/switch/block_tiles.h"
#include "packaging/switch/native.h"
#include "packaging/switch/native_bank.h"
#include "packaging/switch/frame_stats.h"
#include "packaging/switch/frame_pipeline.h"
#include "packaging/switch/frame_bindings.h"
#include "packaging/switch/pipeline_hints.h"
#include "packaging/switch/instance_vertex.h"
#include "packaging/switch/lighting_vertex.h"
#include "packaging/switch/material_pixel.h"
#include "packaging/switch/instance_bounds.h"
#include "packaging/switch/instance_strips.h"
#include "packaging/switch/index_cache.h"
#include "packaging/switch/skin_stream.h"
#include "packaging/switch/rest_mesh.h"
#include "packaging/switch/rest_actors.h"
#include "packaging/switch/effect_quad.h"
#include "packaging/switch/cut_strip.h"
#include "packaging/switch/strip_blocks.h"
#include "packaging/switch/readback_batch.h"
#include "packaging/switch/steady_use.h"
#include "packaging/switch/texture_schedule.h"
extern const uint8_t kNxPipelineSeed[];
extern const uint32_t kNxPipelineSeedSize;
#ifdef NG2_NX_SMOKE
#include "packaging/switch/host/cpu_trace.h"
#endif
#endif
#if defined(__SWITCH__)
#include <plume_deko3d.h>
#include <switch/display/native_window.h>
#else
#include <SDL3/SDL.h>
#endif
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <tlhelp32.h>
#endif
#include <rex/ui/windowed_app_context.h>
#if defined(__linux__)
#include <unistd.h>
#endif

#include <rex/graphics/registers.h>
#include <rex/graphics/xenos.h>
#include <rex/cvar.h>
#include <rex/hook.h>
#include <rex/filesystem.h>
#include <rex/logging.h>

#define XXH_INLINE_ALL
#include <xxhash.h>
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
#include "packaging/switch/resolve_hash.h"
#include "packaging/switch/resolve_read.h"
#endif
#include <zstd.h>

#include <plume_render_interface.h>
#ifndef __SWITCH__
#include <smolv.h>
#endif

#include "guest.h"
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#include "menu_label.h"
#include "shader_cache.h"


#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
extern const ng2::nx::InstanceProgram g_ng2Instances[];
extern const ng2::nx::InstanceProgram g_ng2PairedInstances[];
extern const ng2::nx::InstanceProgram g_ng2DirectionalInstances[];
extern const ng2::nx::InstanceProgram g_ng2DirectionalFullInstances[];
extern const ng2::nx::InstanceProgram g_ng2FogInstances[], g_ng2FogFullInstances[], g_ng2ZeroTailInstances[];
extern const ng2::nx::InstanceProgram g_ng2ZeroTailFullInstances[];
extern const ng2::nx::InstanceProgram g_ng2LinearInstances[], g_ng2LinearFullInstances[];
extern const ng2::nx::LightingVertex g_ng2Lighting[];
extern const ng2::nx::GeometryVertex g_ng2Geometry[];
extern const ng2::nx::MaterialPixel g_ng2Materials[];
extern const ng2::nx::ShadowPixel g_ng2Shadows[];
extern const ng2::nx::InstanceProgram g_ng2TonePair[], g_ng2Particles[], g_ng2Unorm[];
extern const uint8_t g_present_single_ps[];
extern const size_t g_present_single_ps_size;
extern const uint8_t g_copy_7e3_unorm_ps[];
extern const size_t g_copy_7e3_unorm_ps_size;
#endif
#ifdef NG2_NX_SMOKE
extern const std::span<const uint8_t> g_ng2CompositeSpirv;
std::span<const uint8_t> Ng2SceneShader(uint64_t hash);
#endif
extern const uint8_t g_fullscreen_vs[];
extern const size_t g_fullscreen_vs_size;
extern const uint8_t g_present_ps[];
extern const size_t g_present_ps_size;
extern const uint8_t g_rect_list_gs[];
extern const size_t g_rect_list_gs_size;
extern const uint8_t g_copy_ps[];
extern const size_t g_copy_ps_size;
extern const uint8_t g_copy_7e3_ps[];
extern const size_t g_copy_7e3_ps_size;
extern const uint8_t g_copy_7e3_ms_ps[];
extern const size_t g_copy_7e3_ms_ps_size;
extern const uint8_t g_image_ps[];
extern const size_t g_image_ps_size;
extern const uint8_t g_scale_ps[];
extern const size_t g_scale_ps_size;
extern const uint8_t g_depth_copy_ps[];
extern const size_t g_depth_copy_ps_size;
extern const uint8_t g_depth_copy_ms_ps[];
extern const size_t g_depth_copy_ms_ps_size;
extern const uint8_t g_debug_ps[];
extern const size_t g_debug_ps_size;

REXCVAR_DEFINE_DOUBLE(render_scale, 1.0, "Video",
                      "Internal resolution: render targets at this many times the game's size "
                      "each way (1, 1.5, 2-8; 1.5 is 1920x1080 with base_resolution_720p)")
    .range(1, 8);
REXCVAR_DEFINE_BOOL(vsync, true, "Video",
                    "Wait for the display's refresh to present (older setting: present_mode "
                    "takes over once set)");
REXCVAR_DEFINE_INT32(present_mode, 1, "Video",
                     "How frames are shown: 0 off (no V-Sync, may tear), 1 FIFO (V-Sync), "
                     "2 mailbox (V-Sync, newest frame), 3 adaptive (V-Sync unless late)")
    .range(0, 3);
REXCVAR_DEFINE_BOOL(async_pipelines, true, "Video",
                    "Make render pipelines on background threads: a new object or effect can "
                    "appear a frame or two late instead of the game stalling");
REXCVAR_DEFINE_BOOL(log_hitches, false, "Video",
                    "Log each frame that takes over 25 ms, with what the renderer spent it on");
REXCVAR_DEFINE_INT32(antialiasing, 2, "Video",
                     "MSAA samples for the render targets the game multisamples (its main "
                     "picture): 0 off, 2 as the game, 4 or 8")
    .range(0, 8);
REXCVAR_DEFINE_BOOL(cutout_msaa, true, "Video",
                    "With MSAA: cut-out textures (fences, foliage) tested per sample, their "
                    "edges smoothed like geometry's, instead of each pixel all in or out");
REXCVAR_DEFINE_INT32(bloom, 2, "Video", "The game's bloom: 0 off, 1 reduced (half), 2 on")
    .range(0, 2);
REXCVAR_DEFINE_BOOL(half_pixel_offset, true, "Video",
                    "Shift drawing by half a pixel where the game uses D3D's pixel centers, "
                    "as the console does");
// Graphics' Texture LOD Bias: the game's own mip bias (-1.5 on most textures),
// or 0 or -1 for every texture (less shimmer at higher render scales).
REXCVAR_DEFINE_BOOL(smooth_normal_maps, false, "Video",
                    "Normal maps filtered between their mips too (trilinear)");
REXCVAR_DEFINE_INT32(texture_lod_bias, 0, "Extras",  // (its old page: the saved settings keep it)
                     "0: the game's, 1: 0, 2: -1");
// Input Latency: Low waits, before drawing a frame, until the last one is
// on screen (VK_KHR_present_wait), so no finished frame queues for the
// display (FIFO's three images let two): about one or two refreshes less
// between a press and its picture, with less slack for a slow frame.
REXCVAR_DEFINE_INT32(input_latency, 0, "Video", "before 0.9.4: 1 becomes input_latency_level 2");
REXCVAR_DEFINE_INT32(input_latency_level, 0, "Video",
                     "0: original (a frame shown after the game's wait for the vblank), 1: low (shown as soon "
                     "as it is drawn), 2: lowest (and no finished frame queued; needs VK_KHR_present_wait)");
// Frame Interpolation has been removed; keep the cvar as a deprecated no-op
// so existing ng2.toml files load without errors.
REXCVAR_DEFINE_INT32(frame_interpolation, 0, "Video",
                     "Deprecated (removed): use frame_rate_mode instead");
REXCVAR_DEFINE_INT32(anisotropic_filtering, -1, "Video",
                     "Anisotropic filtering for mipmapped textures: -1 as the game asks, "
                     "0 off, 1-5 for 1x, 2x, 4x, 8x, 16x")
    .range(-1, 5);

namespace plume {
std::unique_ptr<RenderInterface> CreateVulkanInterface();
#ifdef NG2_NX_SMOKE
void DrawSmokeIndexedIndirect(RenderCommandList*, RenderBuffer*, uint64_t);
#endif
}

using namespace plume;
namespace xenos = rex::graphics::xenos;
namespace reg = rex::graphics::reg;

namespace ng2::video {
namespace detail {
std::recursive_mutex g_mutex;
const std::vector<ReplayBoneSpan>* g_swapBoneSpans = nullptr;
uint64_t g_logicFrameCount = 0;
std::mutex g_vfrTelemetryMutex;
VfrPresentTelemetry g_vfrTel;
thread_local int64_t t_workerPassWaitNs = 0;
thread_local int64_t t_passPaceSleepNs = 0;
}  // namespace detail
using detail::BoneSpan;
using detail::GUEST_MEMORY_SIZE;
using detail::ReplayBoneSpan;
using detail::SteadyNs;
using detail::g_logicFrameCount;
using detail::g_mutex;
using detail::g_swapBoneSpans;
using detail::g_swapChain;
using detail::g_vfrTel;
using detail::g_vfrTelemetryMutex;
using detail::t_passPaceSleepNs;
using detail::t_workerPassWaitNs;

void RequestDisplayRate();  // (the display clock, below)
// The game's vblank count (0x84C55B50, its time) at each present: frames that
// saw none or two and more, for the display log line (frames shown evenly can
// still move unevenly when the game's ticks per frame vary).
std::atomic<uint32_t> g_framesNoTick{0}, g_framesManyTicks{0};
// Pictures presented (for the FPS counter).
std::atomic<uint64_t> g_picturesPresented{0};
uint64_t PicturesPresented() {
  return g_picturesPresented.load(std::memory_order_relaxed);
}

extern std::atomic<double> g_displayModeHz;

namespace {

// Frame slots: the game is at most this many frames ahead of the GPU (two,
// or three in high_fps Fixed 120 / VFR modes).
constexpr size_t NUM_FRAMES = 3;
uint32_t FrameSlots() {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  static_assert(NUM_FRAMES == nx::FramePipeline::slots);
  if (nx::OverlapFrames()) return nx::FramePipeline::slots;
#endif
  return ng2::high_fps::Enabled() ? 3u : 2u;
}
constexpr RenderFormat BACKBUFFER_FORMAT = RenderFormat::B8G8R8A8_UNORM;
// Bindless heaps, laid out as the translated shaders expect (docs/shaders.md).
constexpr uint32_t TEXTURE_DESCRIPTOR_COUNT = 65536;
constexpr uint32_t SAMPLER_DESCRIPTOR_COUNT = 1024;
constexpr uint32_t PUSH_CONSTANT_SIZE = 24;  // three buffer addresses

// Descriptor slots 0-2 hold the blank 2D, 3D and cube textures.
enum : uint32_t {
  DESCRIPTOR_NULL_2D,
  DESCRIPTOR_NULL_3D,
  DESCRIPTOR_NULL_CUBE,
  DESCRIPTOR_FIRST_FREE,
};
enum : uint32_t { SAMPLER_LINEAR_CLAMP, SAMPLER_FIRST_FREE };

// A host texture with the layout it was last transitioned to.
// The title menu's RECOMP SETTINGS label (menu_label.cpp) and the menu
// atlas's palette this frame, which it's drawn with.
uint32_t g_menuLabelBase = 0;
uint32_t g_menuAtlasPalette = 0;
uint64_t g_menuAtlasPaletteFrame = ~0ull;

struct HostTexture {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  bool blankShadow = false;
  bool uploadPlane = false;
  // A property of the physical image, never a guest address or a frame.
  // Z=0 on a D32 attachment, or (1,1) on its filtered RG16_SNORM image.
  bool uniformShadow = false;
  bool pendingReadback = false;
  uint64_t copyTicket = 0;
  uint64_t colorTicket = 0;
#ifdef NG2_NX_SMOKE
  uint64_t smokeColorWrite = 0;
#endif
  bool stencilUsed = false;
  bool depthBound = false;
  // At most one surface awaiting preservation per resolve. Neither
  // pointer owns storage. Detach before replacing either map entry.
  HostTexture* savedColor = nullptr;
  HostTexture* savedFor = nullptr;
  bool mirrored = false;
#endif
  std::unique_ptr<RenderTexture> texture;
  RenderTextureLayout layout = RenderTextureLayout::UNKNOWN;
  RenderFormat format = RenderFormat::UNKNOWN;
  uint32_t width = 0;
  uint32_t height = 0;
  RenderSampleCounts samples = RenderSampleCount::COUNT_1;
  std::unique_ptr<RenderTextureView> view;  // for the texture heap
  uint32_t descriptor = 0;                    // in the texture heap, 0 = none
  bool float7e3 = false;  // a color target last bound as 2_10_10_10_FLOAT
  // Host pixels per guest pixel, in halves (render targets, resolves): 2 is
  // 1x, 3 is 1.5x. A guest coordinate is HostCoord(x, halfScale) host pixels.
  // Texture descriptors carry halfScale - 2 above bit 20 (0: 1x, as an
  // ordinary texture's, which carries nothing there).
  uint32_t halfScale = 2;
  bool prompts = false;   // the button atlas or its palette (prompts.cpp)
};

struct DescriptorAllocator {
  uint32_t next = DESCRIPTOR_FIRST_FREE;
  std::vector<uint32_t> freed;
  uint32_t Allocate() {
    if (!freed.empty()) {
      uint32_t index = freed.back();
      freed.pop_back();
      return index;
    }
    return next < TEXTURE_DESCRIPTOR_COUNT ? next++ : 0;
  }
  void Free(uint32_t index) {
    if (index >= DESCRIPTOR_FIRST_FREE) {
      freed.push_back(index);
    }
  }
};

std::unique_ptr<RenderInterface> g_interface;
std::unique_ptr<RenderDevice> g_device;
std::unique_ptr<RenderCommandQueue> g_queue;
}  // namespace
namespace detail {
std::unique_ptr<RenderSwapChain> g_swapChain;
}  // namespace detail
namespace {
std::unique_ptr<RenderCommandList> g_commandLists[NUM_FRAMES];
// The frame's prologue: a command list of its own, submitted just before the
// frame's (on its own: PrologueMode), holding the guest memory copies that
// can run first (see RecordGuestMemoryCopy). Recorded by the thread that records the frame's
// draws, with its own pool; open from its first copy to the frame's submit.
std::unique_ptr<RenderCommandList> g_prologueLists[NUM_FRAMES];
bool g_prologueOpen[NUM_FRAMES] = {};
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
// Both lists touch the same buffer's barrier state in plume Vulkan. Send
// the batch as one render-thread job, keeping its sources until retirement.
struct PrologueCopy {
  uint32_t address, size;
  RenderBufferReference source;
};
std::vector<PrologueCopy> g_prologueCopies[NUM_FRAMES], g_earlyPrologue[NUM_FRAMES];
#endif
std::unique_ptr<RenderCommandFence> g_commandFences[NUM_FRAMES];
std::unique_ptr<RenderCommandSemaphore> g_acquireSemaphores[NUM_FRAMES];
// One per swapchain image: a present can still hold its semaphore when the
// next frame in flight starts.
std::vector<std::unique_ptr<RenderCommandSemaphore>> g_renderSemaphores;
bool g_commandListPending[NUM_FRAMES];

// NG2_LATENCY_LOG=1, from the pad to the screen: the time each frame read
// the pad (the main thread's input update), carried to the frame's present
// (the frame the render thread took, at the main thread's handoff) and to
// the refresh it reached the screen at (the display clock), each 10 s.
std::atomic<int64_t> g_inputNs{0}, g_lastInputNs{0}, g_handedInputNs{0};
struct TaggedPresent {
  uint64_t id = 0;
  int64_t inputNs = 0, presentNs = 0;
};
std::mutex g_taggedMutex;
TaggedPresent g_tagged[64];

// (NG2_LATENCY_LOG) which: 0 the frame's first picture, 1 its own (the last)
void NotePadToPresent(int64_t ns, int which) {
  static std::mutex mutex;
  static double sum[2] = {}, worst[2] = {};
  static uint64_t count[2] = {};
  static int64_t logAt = 0;
  std::lock_guard lock(mutex);
  double ms = double(ns) / 1e6;
  sum[which] += ms, worst[which] = std::max(worst[which], ms), count[which]++;
  int64_t now = SteadyNs();
  if (!logAt) {
    logAt = now;
  }
  if (now - logAt > 10'000'000'000) {
    REXLOG_INFO("latency pad to present: first picture {:.1f} ms (worst {:.1f}), the frame's own "
                "{:.1f} ms (worst {:.1f}); {} frames",
                count[0] ? sum[0] / double(count[0]) : 0.0, worst[0],
                count[1] ? sum[1] / double(count[1]) : 0.0, worst[1], count[1]);
    sum[0] = sum[1] = worst[0] = worst[1] = 0, count[0] = count[1] = 0, logAt = now;
  }
}


std::vector<std::unique_ptr<RenderFramebuffer>> g_swapChainFramebuffers;
bool g_swapChainValid = false;
uint32_t g_frame = 0;
// Frames that stayed an extra refresh on the display in the last whole second
// (the display clock's thread; read by the Input Latency Lowest wait).
std::atomic<int> g_repeatsLastSecond{0};  // frames that stayed an extra refresh, the last whole second
std::atomic<int> g_lowRelaxations{0};     // times Input Latency Lowest queued a frame (its log line)
// Swapchain acquires in a row that didn't block (under 1.5 ms): with FIFO
// they block once the display's queue is full, so a long run means the
// queue has run dry and every frame reaches the screen as soon as it's
// ready, with the game thread's jitter (#36: choppy after a hitch until a
// V-Sync change). PresentQueueDrained reads it.
std::atomic<int> g_acquireFreeRun{0};
int64_t g_blockedNs = 0;  // (render thread) the frame's acquire wait, until its present adds its own
bool g_recording = false;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
nx::ImageOrder g_imageOrder;
#ifdef NG2_NX_SMOKE
uint64_t g_smokeOrder = 0, g_smokeBegin = 0, g_smokeImage = 0;
#endif
#endif

std::unique_ptr<RenderDescriptorSet> g_textureDescriptorSet;
std::unique_ptr<RenderDescriptorSet> g_samplerDescriptorSet;
std::unique_ptr<RenderPipelineLayout> g_pipelineLayout;
std::unique_ptr<RenderSampler> g_linearClampSampler;
HostTexture g_nullTextures[DESCRIPTOR_FIRST_FREE];
bool g_nullTexturesReady = false;  // cleared and in SHADER_READ (the first frame's list)
std::unique_ptr<RenderTextureView> g_nullTextureViews[DESCRIPTOR_FIRST_FREE];
DescriptorAllocator g_descriptors;

std::unique_ptr<RenderShader> g_fullscreenShader;
std::unique_ptr<RenderShader> g_presentShader;
std::unique_ptr<RenderPipeline> g_presentPipeline;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
std::unique_ptr<RenderShader> g_singlePresentShader;
std::unique_ptr<RenderShader> g_copy7e3UnormShader;
std::unique_ptr<RenderPipeline> g_singlePresentPipeline;
#endif
std::unique_ptr<RenderShader> g_rectListShader;
std::unique_ptr<RenderShader> g_copyShader;
std::unique_ptr<RenderShader> g_copy7e3Shader;
std::unique_ptr<RenderShader> g_copy7e3MsShader;
std::unique_ptr<RenderShader> g_scaleShader;
std::unique_ptr<RenderShader> g_imageShader;
std::unique_ptr<RenderShader> g_debugShader;
std::unique_ptr<RenderShader> g_depthCopyShader;
std::unique_ptr<RenderShader> g_depthCopyMsShader;
// Copy pipelines by pixel shader and destination format.
std::unordered_map<uint64_t, std::unique_ptr<RenderPipeline>> g_copyPipelines;
// Single-sample copies of MSAA render targets, for converting resolves.
std::unordered_map<const void*, std::unique_ptr<HostTexture>> g_resolveTemps;

// NG2_PROFILE=1: time spent per renderer stage, logged once a second.
// NG2_PROFILE=2 also times each draw on the GPU, logged by shader pair.
// wait: for the GPU (a frame's fence, the swapchain image), mostly inside the other stages.
enum class Stage { kDraw, kSync, kTexture, kPipeline, kResolve, kPresent, kWait, kCount };
constexpr const char* kStageNames[] = {"draw", "sync", "texture", "pipeline", "resolve",
                                       "present", "wait"};
struct Profile {
#ifdef __SWITCH__
  // Desktop timestamp queries and reports are not used by deko3d.
  static constexpr bool enabled = false, perDraw = false;
#else
  bool enabled = [] {
    const char* v = std::getenv("NG2_PROFILE");
    return v && (v[0] == '1' || v[0] == '2');
  }();
  bool perDraw = [] {
    const char* v = std::getenv("NG2_PROFILE");
    return v && v[0] == '2';
  }();
#endif
  uint64_t nanoseconds[size_t(Stage::kCount)] = {};
  uint64_t comparedBytes = 0, uploadedBytes = 0, frames = 0;
  // (the end of frame's second look at the frame's ranges; bytes compared by
  // ranges unchanged for over a second but checked every frame)
  uint64_t finishNs = 0, finishBytes = 0, quietBytes = 0;
  uint64_t textureLookups = 0, hashedBytes = 0, texturesMade = 0, textureMadeBytes = 0;
  // GPU time (timestamps): whole frames, their resolves and their present pass.
  uint64_t gpuNs = 0, gpuResolveNs = 0, gpuPresentNs = 0, gpuFrames = 0;
  uint64_t barriers = 0, passes = 0;  // recorded (the CPU's count), and passes started
  uint64_t prologueCopies = 0, inOrderCopies = 0;  // guest memory copies, by where they go
  // GPU time by render pass target ("1120x584 fmt 3 x2, 2 colors, depth"): from a
  // pass's start mark to the next mark.
  std::map<std::string, uint64_t> gpuPassNs;
  // With NG2_PROFILE=2, GPU time by resolve (source, destination, how), and
  // their number.
  std::map<std::string, std::pair<uint64_t, uint64_t>> gpuResolveByNs;
  // With NG2_PROFILE=2, GPU time by shader pair (vertex, pixel): from a draw's
  // mark to the next mark, and the number of draws.
  std::map<std::pair<uint64_t, uint64_t>, std::pair<uint64_t, uint64_t>> gpuDrawNs;
  std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
} g_profile;

// With NG2_PROFILE=1: GPU timestamps in each frame's command list, read once
// its slot comes round again (its fence passed). Marks: the frame's start,
// each resolve's start and end, the present pass's start, the frame's end.
enum class GpuMark : uint8_t {
  kFrameStart, kResolveStart, kResolveEnd, kPresentStart, kFrameEnd, kPass, kDraw, kDrawEnd
};
uint32_t GpuMarkCapacity() {
  return g_profile.perDraw ? 8192 : 512;
}
struct GpuTiming {
  std::unique_ptr<RenderQueryPool> pool;
  uint32_t count = 0;  // marks written this frame
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  uint64_t attempt = 0;
  nx::GpuStages stages;
  int64_t queued = 0, replay = 0, finishBegin = 0, finishEnd = 0, submit = 0;
  // The transfer list runs before the main list resets its queries.
  // Both pools share the frame slot's normal retirement fence.
  std::unique_ptr<RenderQueryPool> transfer;
  struct Dispatch {
    int64_t renderQueued{}, renderDequeued{};
    int64_t acquireBegin{}, acquireEnd{}, beforeClock{}, firstSubmit{}, returned{};
    uint64_t gpuClock{};
    bool prologue{};
  } dispatch;
#ifdef __SWITCH__
  std::unique_ptr<RenderQueryPool> coverage;
  bool triedCoverage = false;
#endif
#endif
  std::vector<GpuMark> kinds;
  std::vector<std::string> passLabels;  // per kPass mark, in order
  std::vector<std::string> resolveLabels;  // per kResolveStart mark, in order
  std::vector<std::pair<uint64_t, uint64_t>> drawShaders;  // per kDraw mark, in order
};
GpuTiming g_gpuTiming[NUM_FRAMES];

// log_hitches (or NG2_HITCHES=1): a frame that took over 25 ms, and well
// over the one before, is logged with what the renderer spent its time on
// and what it had to make.
struct FrameStats {
  bool enabled = false;
  uint64_t nanoseconds[size_t(Stage::kCount)] = {};
  uint32_t pipelines = 0, shaders = 0, textures = 0;
  uint64_t pipelineNs = 0, shaderNs = 0, textureNs = 0, textureBytes = 0;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  uint64_t submitWaitNs = 0, fenceNs = 0, prepNs = 0, prepBytes = 0;
  uint32_t draws = 0, vertices = 0, signature = 2166136261u;
#endif
  std::chrono::steady_clock::time_point lastSwap;
  double lastMs = 0.0;
} g_frameStats;

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
// Draw worker only. The normal present snapshot precedes the mandatory
// readback wait at the tail of Swap. Account for that wait separately,
// without assigning it to a later picture or changing the v2 sample ABI.
struct PipelineStats {
  uint64_t first = 0, slotNs = 0, readNs = 0, slotFenceNs = 0, readFenceNs = 0;
  uint32_t frames = 0, slots = 0, reads = 0, releases = 0, batched = 0, ordered = 0;
  uint32_t uniformHits[2]{};
  uint32_t gameDraws = 0, bindingReuses = 0;
  uint32_t sharedUploads = 0, sharedCompact = 0, uniformSubset[2]{};
  uint32_t sharedReuse = 0, packedColors = 0;
  uint32_t lightingDraws = 0, lightingHits = 0;
  uint32_t copyCovered = 0, colorCovered = 0, culledStrips = 0;
  uint32_t sceneGroups = 0, sceneNear = 0, sceneEligible = 0, copyWrites = 0;
  uint32_t pyramidResumes = 0, pyramidStarts = 0;
  uint32_t earlyRejected = 0, parentBlocks = 0, retainedBlocks = 0;
  uint32_t textureViews = 0, hashShared = 0, streamed = 0, streamedUsed = 0, earlySubmit = 0;
  uint32_t clearQuads = 0, groupedMesh = 0, sceneCopies = 0, overlapPose = 0;
  uint64_t hashAvoided = 0;
  uint32_t startMask = 0, resumeMask = 0;
  uint32_t prologueEarly = 0, prologueJoined = 0, prologueRestarts = 0, prologuePeak = 0;
  uint32_t plainSkins = 0, plainShadows = 0, plainMaterials = 0, plainIntact = 0;
  uint32_t planarSkins = 0;
  uint64_t planarInputs = 0;
  uint32_t badDirection = 0, badProjection = 0, badAttenuation = 0;
  uint32_t restCandidates = 0, restReady = 0, restLarge = 0, restLargeReady = 0;
  uint32_t fixedDepth = 0, fixedDepthCulled = 0;
  uint32_t restTrims = 0, restSaved = 0, restTested = 0;
  uint32_t restDepth = 0, restDepthCulled = 0, restWhole = 0, restPages = 0;
  uint32_t restHidden = 0, depthWarm = 0, depthStable = 0, depthJobs = 0, skinJoined = 0;
  uint32_t restCrowded = 0, restHistory = 0, historyHidden = 0, noSlot = 0;
  uint32_t distortDraws = 0, modulateDraws = 0;
  uint32_t modulationTests = 0, modulationGreater = 0, modulationMerged = 0;
  uint32_t cutEarly = 0, cutNarrow = 0;
  uint32_t blockCalls = 0, blockInputs = 0, blockReduced = 0, blockSaved = 0, blockOmitted = 0;
  uint32_t blockBuilt = 0, blockTested = 0, blockUpload = 0;
  uint32_t poseHits = 0, staticDraws = 0, staticCulls = 0, staticVerts = 0;
  uint32_t packedSkins = 0, reusedSkins = 0, packedJoints = 0;
  uint32_t sharedPalettes = 0, sharedJoints = 0;
  uint32_t retiredOmissions = 0, lightReuse = 0, materialReuse = 0;
  uint32_t skins = 0, skinDepth = 0, paletteUploads = 0, directMeshes = 0, alternateLights = 0;
  uint32_t filters = 0, tone = 0, exposure = 0, fades = 0, restored = 0;
  uint32_t targetSwaps = 0, earlyCopies = 0, deferredCopies = 0, pyramidCuts = 0, rgbSwaps = 0;
  uint32_t smallSwaps = 0, depthReplaced = 0, depthRestored = 0;
  uint32_t directDepth = 0, focusDepth = 0, shadowReplaced = 0, shadowRestored = 0;
  uint32_t solidFilters = 0, focusOverwrites = 0, equalMoments = 0, reusedPoints = 0;
  uint32_t focusTests = 0, focusUsed = 0;
  uint32_t focusExports = 0, focusMirrors = 0, focusHits = 0;
  uint32_t pointScans = 0;
  uint64_t pointRefined = 0;
  uint64_t dualInputs = 0, dualFogInputs = 0, dualProjectedInputs = 0;
  uint64_t middleUVInputs = 0, middleColorInputs = 0, grayInputs = 0;
  uint64_t dualDetailInputs = 0, dualCutoutInputs = 0;
  uint64_t materialDetailInputs = 0, materialDetailFallback = 0;
  uint32_t detailPairs = 0, detailFallbacks = 0;
  uint32_t fogWrites = 0, fogReuses = 0;
  uint32_t pairWrites = 0, pairReuses = 0;
  uint64_t packedLights = 0, packedSingle = 0;
  uint64_t nativeUVInputs = 0, nativeUVWritten = 0;
  uint32_t nativeUVDraws = 0;
  uint64_t lowPointInputs = 0, lastPointInputs = 0, pointUploadReuses = 0;
  uint32_t materialDraws = 0, materialHits = 0;
  uint32_t particleTests = 0, particleGreater = 0, particleNoFog = 0;
  uint32_t rimTested = 0, rimCulled = 0, distortTested = 0, distortUsed = 0;
  uint32_t distortGreater = 0, distortStream = 0, earlyPlain = 0;
  uint64_t distortInputs = 0;
  uint32_t discardQuads = 0, quadStable = 0, quadClipped = 0, pairedQuads = 0;
  uint32_t cutHits = 0, cutSaved = 0, cutDraws = 0;
  uint32_t rigidPacked = 0, rigidReused = 0;
  uint32_t rigidDraws = 0, rigidStill = 0, rigidCulled = 0, rigidTested = 0, rigidJoined = 0;
  uint32_t particleUnorm = 0, particleStream = 0, particleRamp = 0;
  uint32_t particleCandidates = 0, particleMerged = 0, particleSaved = 0, blendJoined = 0, insideBlocks = 0;
  uint32_t intactCasters = 0;
  uint32_t shadowDraws = 0, shadowUsed = 0, shadowInputs = 0, jointTests = 0, jointIntact = 0;
  uint32_t bumpTests = 0, bumpUsed = 0;
  uint32_t normalTests = 0, normalUsed = 0;
  uint32_t jointColor = 0, jointMaterialTests = 0, jointMaterialUsed = 0;
  uint32_t normalJointTests = 0, normalJointUsed = 0;
  uint32_t pointChecks = 0, pointBounded = 0;
  uint32_t stripLightTests = 0, stripLightUsed = 0;
  uint32_t vertexReuses = 0, quadReuses = 0;
  uint32_t unormTests[3]{}, unormHits[3]{};
  uint64_t transformIndices = 0, transformFast = 0, transformMixed = 0;
  uint64_t tailInputs = 0, tailUsed = 0, tailShadow = 0;
  uint64_t instancePoints = 0, instanceCurve = 0;
  uint64_t curveUsed = 0, shortCurveInputs = 0, pointInputs = 0, pointUsed[nx::GeometryVertex::pointCount]{};
  uint64_t viewInputs[3]{};
  uint64_t sharedDetailDraws = 0, sharedDetailInputs = 0, sharedUVInputs = 0;
  struct {
    uint64_t inputs = 0, used = 0;
  } directional[2];
  uint64_t lightingInputs = 0, lightingUsed = 0;
  uint32_t lightingThree = 0;
  uint64_t lightingThreeInputs = 0;
  uint32_t fetches = 0, fetchHits = 0, samplerHits = 0;
  uint64_t blockHashes[2]{}, blockChanges[2]{}, blockHashBytes[2]{};
  uint64_t initialBytes = 0, changedBytes = 0, lateBytes = 0;
  struct LateStats {
    uint64_t requested = 0, covered = 0, trimmed = 0, compared = 0, transferred = 0;
    uint64_t checkNs = 0, paletteNs = 0, uploadNs = 0;
    uint64_t diffNs = 0, cleanupNs = 0;
    uint32_t pending = 0, spans = 0;
    uint32_t frames = 0;
  } late[NUM_FRAMES];
  uint32_t packMade = 0, packHits = 0, packChanged = 0, packBytes = 0;
  uint32_t hints = 0, budgetDeferred = 0, busyDeferred = 0, skippedHints = 0, failedHints = 0, expiredHints = 0;
  uint32_t held = 0, heldUsed = 0, heldMiss = 0, rangeHits = 0, rangeLookups = 0;
  uint64_t startupBytes = 0, startupChecks = 0;
  uint64_t assistHits = 0, assistBytes = 0, assistEligible = 0;
  uint32_t vertexReady = 0, vertexUsed = 0, vertexStale = 0, vertexPrepared = 0;
  uint64_t vertexChecked = 0, vertexSaved = 0;
  uint64_t assetVertex = 0, assetTexture = 0, assetIndex = 0, assetVerify = 0, assetDirty = 0;
  uint64_t streamEligible = 0, streamAssisted = 0, streamQueued = 0;
  uint64_t blockUploadBytes = 0;
  uint32_t blockLevels = 0;
  uint64_t hashBytes = 0, stableBlockBytes = 0, repeatStreamBytes = 0;
  uint32_t stableBlocks = 0, repeatStreams = 0;
  uint32_t samplerQueries = 0, samplerShared = 0;
  uint32_t layoutQueries = 0, layoutHits = 0;
  uint32_t shaderQueries = 0, shaderHits = 0, shaderRequests = 0, shaderReused = 0;
  uint32_t readbackCopies = 0, readbackGroups = 0;
  uint32_t readbackCuts = 0, readbackEarly = 0, submitOverlaps = 0;
  uint64_t instanceIndices = 0, instanceEligible = 0, instanceUsed = 0;
  uint64_t instanceTemplates = 0, hardwareInstances = 0;
  uint64_t matrixBound = 0, matrixCopied = 0;
  uint64_t meshCopied = 0, meshDraws = 0, meshReused = 0;
  uint64_t testedInstances = 0, hiddenInstances = 0, hiddenIndices = 0;
  uint64_t indirectDraws = 0, compactedInstances = 0, compactedIndices = 0;
  uint64_t indexProbed = 0, indexReused = 0, indexAdded = 0;
  // Swap N can wait on N-1 after handing off its own present. Retain
  // both identities so a long tail isn't charged to either GPU interval.
  struct Tail {
    uint64_t attempt, source;
    int64_t totalNs, submitNs, fenceNs;
    bool early;
  };
  std::array<Tail, 32> tails{};

  void report(uint64_t attempt) {
    static nx::ReplayRows rows;
    if (!frames) {
      first = attempt;
      rows.reset();
    }
    const auto& t = tails[frames];
    if (t.attempt)
      rows.row(rows.tail, t.attempt, t.source, t.totalNs, t.submitNs, t.fenceNs, int(t.early));
    rows.append(attempt, nx::workerSwap.threaded ? nx::replaySpan : nx::ReplaySpan{},
                {vertexChecked, indexProbed, indexReused, hashBytes, assistBytes,
                 streamEligible, streamAssisted, assetVertex, assetTexture, assetIndex},
                nx::workerSwap.streamQueuedBytes);
    streamQueued += nx::workerSwap.streamQueuedBytes;
    if (++frames < tails.size()) return;
    REXLOG_INFO("NG2 NX validation first={} last={} hash_bytes={} block_reuses={} "
                "block_bytes={} stream_reuses={} stream_bytes={} first_upload={} update={} late={}",
                first, attempt, hashBytes, stableBlocks, stableBlockBytes, repeatStreams, repeatStreamBytes,
                initialBytes, changedBytes, lateBytes);
    if (assistEligible)
      REXLOG_INFO("NG2 NX assist first={} last={} checks={} bytes={} eligible_bytes={}",
                  first, attempt, assistHits, assistBytes, assistEligible);
    if (const auto bytes = nx::frameChecks.takeSkipped())
      REXLOG_INFO("NG2 NX assist_expired through={} bytes={}", attempt, bytes);
    if (vertexPrepared || vertexUsed || vertexStale || vertexChecked || vertexSaved)
      REXLOG_INFO("NG2 NX streams first={} last={} prepared={} ready={} used={} stale={} checked={} saved={}",
                  first, attempt, vertexPrepared, vertexReady, vertexUsed, vertexStale, vertexChecked, vertexSaved);
    if (lateBytes) {
      for (unsigned i = 0; i < NUM_FRAMES; ++i) {
        const auto& s = late[i];
        if (s.frames)
          REXLOG_INFO("NG2 NX late first={} last={} slot={} frames={} requested={} covered={} "
                      "compared={} transferred={} check_ns={} palette_ns={} upload_ns={}"
                      " diff_ns={} cleanup_ns={} pending={} spans={} trimmed={}",
                      first, attempt, i, s.frames, s.requested, s.covered, s.compared, s.transferred,
                      s.checkNs, s.paletteNs, s.uploadNs, s.diffNs, s.cleanupNs, s.pending, s.spans, s.trimmed);
      }
    }
    if (hints || budgetDeferred || busyDeferred || skippedHints || failedHints || held || heldUsed ||
        heldMiss || rangeLookups || startupChecks || expiredHints ||
        packMade || packHits || packChanged)
      REXLOG_INFO("NG2 NX streaming first={} last={} queued={} budget={} busy={} skipped={} failed={}"
                  " held={} matched={} stale={} lookups={} hits={} warm_checks={} warm_bytes={} expired={}"
                  " pack_made={} pack_used={} pack_changed={} pack_bytes={}",
                  first, attempt, hints, budgetDeferred, busyDeferred, skippedHints, failedHints,
                  held, heldUsed, heldMiss, rangeLookups, rangeHits, startupChecks, startupBytes, expiredHints,
                  packMade, packHits, packChanged, packBytes);
    if (blockHashes[0] || blockHashes[1])
      REXLOG_INFO("NG2 NX blocks first={} last={} bc1_checks={} bc1_bytes={} bc1_changes={} "
                  "bc3_checks={} bc3_bytes={} bc3_changes={}", first, attempt, blockHashes[0],
                  blockHashBytes[0], blockChanges[0], blockHashes[1], blockHashBytes[1], blockChanges[1]);
    if (culledStrips) REXLOG_INFO("NG2 NX clip first={} last={} strips={}", first, attempt, culledStrips);
    if (sceneGroups || sceneEligible || copyWrites)
      REXLOG_INFO("NG2 NX opaque first={} last={} eligible={} joined={} nearer={} copy_writes={}",
                  first, attempt, sceneEligible, sceneGroups, sceneNear, copyWrites);
    if (copyCovered || colorCovered)
      REXLOG_INFO("NG2 NX copy first={} last={} covered={} color={}", first, attempt, copyCovered, colorCovered);
    if (earlyRejected || parentBlocks || retainedBlocks || textureViews || hashShared || blendJoined || insideBlocks ||
        streamed || streamedUsed || earlySubmit || clearQuads || groupedMesh || sceneCopies || overlapPose)
      REXLOG_INFO("NG2 NX scenery first={} last={} early={} parent={} reused={} views={} hashes={} bytes={}"
                  " prepared={} used={} submits={} quads={} grouped={} prefix={} pose={} blended={} inside={}", first, attempt,
                  earlyRejected, parentBlocks, retainedBlocks, textureViews, hashShared, hashAvoided,
                  streamed, streamedUsed, earlySubmit, clearQuads, groupedMesh, sceneCopies, overlapPose,
                  blendJoined, insideBlocks);
    if (pyramidResumes || pyramidStarts)
      REXLOG_INFO("NG2 NX brightness first={} last={} resumes={} starts={} start_mask={} resume_mask={}",
                  first, attempt, pyramidResumes, pyramidStarts, startMask, resumeMask);
    if (planarSkins)
      REXLOG_INFO("NG2 NX planar first={} last={} draws={} inputs={}", first, attempt, planarSkins, planarInputs);
    if (blockLevels)
      REXLOG_INFO("NG2 NX block_upload first={} last={} levels={} bytes={}",
                  first, attempt, blockLevels, blockUploadBytes);
    if (plainSkins || badDirection || badProjection || badAttenuation)
      REXLOG_INFO("NG2 NX lighting first={} last={} general={} shadow={} material={} intact={}"
                  " direction={} projection={} attenuation={}", first, attempt, plainSkins,
                  plainShadows, plainMaterials, plainIntact, badDirection, badProjection, badAttenuation);
    if (submitOverlaps)
      REXLOG_INFO("NG2 NX readback overlap first={} last={} submits={}", first, attempt, submitOverlaps);
    if (rigidDraws)
      REXLOG_INFO("NG2 NX pieces first={} last={} tested={} joined={} packed={} reused={}",
                  first, attempt, rigidTested, rigidJoined, rigidPacked, rigidReused);
    if (rigidDraws) REXLOG_INFO("NG2 NX rigid first={} last={} streams={} stationary={} culled={}",
                               first, attempt, rigidDraws, rigidStill, rigidCulled);
    if (prologueEarly || prologueJoined || prologueRestarts)
      REXLOG_INFO("NG2 NX prologue first={} last={} early={} joined={} restarts={} peak={}",
                  first, attempt, prologueEarly, prologueJoined, prologueRestarts, prologuePeak);
    if (restTested || restTrims)
      REXLOG_INFO("NG2 NX rest_ranges first={} last={} tested={} trimmed={} saved={}",
                  first, attempt, restTested, restTrims, restSaved);
    if (modulationMerged)
      REXLOG_INFO("NG2 NX modulate first={} last={} merged={}", first, attempt, modulationMerged);
    if (blockCalls)
      REXLOG_INFO("NG2 NX strip_blocks first={} last={} calls={} input={} built={} tested={} reduced={} omitted={}"
                  " saved={} uploaded_bytes={}", first, attempt, blockCalls, blockInputs, blockBuilt, blockTested,
                  blockReduced, blockOmitted, blockSaved, blockUpload);
    if (quadStable || quadClipped || pairedQuads || cutDraws)
      REXLOG_INFO("NG2 NX debris first={} last={} stable={} outside={} paired={} cut_hits={} cut_draws={} saved_indices={}"
                  " cut_material={} narrowed={}",
                  first, attempt, quadStable, quadClipped, pairedQuads, cutHits, cutDraws, cutSaved, cutEarly, cutNarrow);
    if (rimTested || distortTested || earlyPlain)
      REXLOG_INFO("NG2 NX footprint first={} last={} tested={} culled={} distortion={} masked={}"
                  " greater={} early_plain={} distortion_stream={} distortion_inputs={}",
                  first, attempt, rimTested, rimCulled, distortTested, distortUsed, distortGreater, earlyPlain,
                  distortStream, distortInputs);
    if (discardQuads) REXLOG_INFO("NG2 NX fx discard first={} last={} quads={}", first, attempt, discardQuads);
    if (poseHits || staticDraws || staticVerts)
      REXLOG_INFO("NG2 NX rest first={} last={} poses={} draws={} culled={} baked_vertices={}",
                  first, attempt, poseHits, staticDraws, staticCulls, staticVerts);
    if (fixedDepth)
      REXLOG_INFO("NG2 NX casters first={} last={} tested={} culled={}", first, attempt,
                  fixedDepth, fixedDepthCulled);
    if (restCandidates || restLarge || restDepth || depthJobs || skinJoined)
      REXLOG_INFO("NG2 NX settled first={} last={} candidates={} ready={} large={} large_ready={}"
                  " depth={} depth_culled={} whole={} pages={} ready_culled={} submitted={}"
                  " depth_draws={} depth_warm={} depth_stable={} joined={}",
                  first, attempt, restCandidates, restReady, restLarge, restLargeReady, restDepth,
                  restDepthCulled, restWhole, restPages, restHidden, restReady - restHidden,
                  depthJobs, depthWarm, depthStable, skinJoined);
    if (staticDraws || restCandidates || restCrowded || distortDraws || modulateDraws || modulationTests)
      REXLOG_INFO("NG2 NX association first={} last={} crowded={} history={} history_culled={} no_slot={}"
                  " distortion={} modulation={} modulation_tests={} modulation_greater={}",
                  first, attempt, restCrowded, restHistory, historyHidden, noSlot, distortDraws,
                  modulateDraws, modulationTests, modulationGreater);
    if (paletteUploads)
      REXLOG_INFO("NG2 NX skin cache first={} last={} converted={} reused={} joints={} full_joints={}",
                  first, attempt, packedSkins, reusedSkins, packedJoints, 256u * paletteUploads);
    if (sharedPalettes)
      REXLOG_INFO("NG2 NX skin shared first={} last={} uploads_saved={} joints_saved={}",
                  first, attempt, sharedPalettes, sharedJoints);
    if (retiredOmissions || lightReuse || materialReuse)
      REXLOG_INFO("NG2 NX reuse first={} last={} retired_omissions={} lights={} materials={}",
                  first, attempt, retiredOmissions, lightReuse, materialReuse);
    REXLOG_INFO("NG2 NX geometry first={} last={} skin={} depth={} palettes={} mesh={} alternate={} "
                "target_swaps={} early_copies={} deferred_copies={} filters={} tone={} fades={} restored={} pyramid_cuts={} rgb_swaps={} "
                "particle_tests={} particle_greater={} directional_inputs={} directional_used={} "
                "instance_light_inputs={} instance_light_used={} shadow_draws={} shadow_used={} "
                "instance_points={} instance_curve={} "
                "shadow_inputs={} bump_tests={} bump_used={} joint_tests={} joint_intact={} exposure={} "
                "tail_inputs={} tail_used={} tail_shadow={} transform_indices={} transform_fast={} transform_mixed={} "
                "point_inputs={} point_none={} point_one={} point_dark={} curve_used={} "
                "color_tests={} color_unorm={} detail_tests={} detail_unorm={} "
                "shadow_texture_tests={} shadow_unorm={} "
                "particle_candidates={} particle_merged={} particle_saved={} particle_no_fog={} particle_unorm={} "
                "particle_stream={} normal_material_tests={} normal_material_used={} "
                "joint_color={} joint_material_tests={} joint_material_used={} "
                "normal_joint_tests={} normal_joint_used={} point_checks={} point_bounded={} "
                "strip_light_tests={} strip_light_used={} vertex_reuses={} quad_reuses={} small_swaps={} particle_ramp={} "
                "depth_replaced={} depth_restored={} "
                "direct_depth={} focus_depth={} shadow_replaced={} shadow_restored={} intact_casters={} solid_filters={} focus_overwrites={} equal_moments={} reused_points={} short_curve_inputs={} "
                "dual_inputs={} dual_fog_inputs={} focus_tests={} focus_used={} point_scans={} point_refined={} "
                "focus_exports={} focus_mirrors={} focus_hits={} "
                "view_zero={} view_pair={} view_many={} shared_detail_draws={} shared_detail_inputs={} shared_uv_inputs={} dual_projected_inputs={} "
                "middle_uv_inputs={} middle_color_inputs={} gray_inputs={} dual_detail_inputs={} dual_cutout_inputs={} "
                "material_detail_inputs={} material_detail_fallback={} detail_pairs={} detail_fallbacks={} "
                "low_point_inputs={} last_point_inputs={} point_upload_reuses={} "
                "fog_writes={} fog_reuses={} pair_writes={} pair_reuses={} "
                "packed_lights={} packed_single={} native_uv_inputs={} native_uv_written={} native_uv_draws={}",
                first, attempt, skins, skinDepth, paletteUploads, directMeshes, alternateLights,
                targetSwaps, earlyCopies, deferredCopies, filters, tone, fades, restored, pyramidCuts, rgbSwaps,
                particleTests, particleGreater, directional[0].inputs, directional[0].used,
                directional[1].inputs, directional[1].used, shadowDraws, shadowUsed,
                instancePoints, instanceCurve,
                shadowInputs, bumpTests, bumpUsed, jointTests, jointIntact, exposure,
                tailInputs, tailUsed, tailShadow, transformIndices, transformFast, transformMixed,
                pointInputs, pointUsed[0], pointUsed[1], pointUsed[2], curveUsed,
                unormTests[0], unormHits[0], unormTests[1], unormHits[1],
                unormTests[2], unormHits[2],
                particleCandidates, particleMerged, particleSaved, particleNoFog, particleUnorm, particleStream,
                normalTests, normalUsed, jointColor, jointMaterialTests, jointMaterialUsed,
                normalJointTests, normalJointUsed, pointChecks, pointBounded, stripLightTests, stripLightUsed,
                vertexReuses, quadReuses, smallSwaps, particleRamp, depthReplaced, depthRestored,
                directDepth, focusDepth, shadowReplaced, shadowRestored, intactCasters, solidFilters, focusOverwrites, equalMoments,
                reusedPoints, shortCurveInputs, dualInputs, dualFogInputs, focusTests, focusUsed,
                pointScans, pointRefined, focusExports, focusMirrors, focusHits,
                viewInputs[0], viewInputs[1], viewInputs[2],
                sharedDetailDraws, sharedDetailInputs, sharedUVInputs, dualProjectedInputs, middleUVInputs, middleColorInputs, grayInputs,
                dualDetailInputs, dualCutoutInputs, materialDetailInputs, materialDetailFallback, detailPairs, detailFallbacks,
                lowPointInputs, lastPointInputs, pointUploadReuses, fogWrites, fogReuses,
                pairWrites, pairReuses, packedLights, packedSingle,
                nativeUVInputs, nativeUVWritten, nativeUVDraws);
    REXLOG_INFO("NG2 NX pipeline first_attempt={} last_attempt={} frames={} releases={} "
                "slot_waits={} slot_ns={} slot_fence_ns={} read_waits={} read_ns={} "
                "read_fence_ns={} batched={} ordered={} reuse_vs={} reuse_ps={} "
                "fetches={} fetch_hits={} sampler_hits={} readback_copies={} readback_groups={} "
                "readback_cuts={} readback_early={} instance_indices={} instance_eligible={} instance_used={} "
                "instance_templates={} hardware_instances={} index_probe_bytes={} "
                "index_reused_bytes={} index_added_bytes={} matrix_bound_bytes={} matrix_copy_bytes={} "
                "tested_instances={} hidden_instances={} hidden_indices={} "
                "mesh_copy_bytes={} mesh_draws={} mesh_reused_bytes={} indirect_draws={} compacted_instances={} compacted_indices={} "
                "game_draws={} binding_reuses={} shared_uploads={} shared_compact={} "
                "uniform_subset_vs={} uniform_subset_ps={} lighting_draws={} lighting_hits={} "
                "lighting_inputs={} lighting_used={} lighting_three={} lighting_three_inputs={} shared_reuse={} "
                "material_draws={} material_hits={} packed_colors={} sampler_queries={} sampler_shared={} "
                "layout_queries={} layout_hits={} shader_queries={} shader_hits={} shader_requests={} shader_reused={}",
                first, attempt, frames, releases, slots, slotNs, slotFenceNs,
                reads, readNs, readFenceNs, batched, ordered, uniformHits[0], uniformHits[1],
                fetches, fetchHits, samplerHits, readbackCopies, readbackGroups,
                readbackCuts, readbackEarly, instanceIndices, instanceEligible, instanceUsed,
                instanceTemplates, hardwareInstances, indexProbed, indexReused, indexAdded,
                matrixBound, matrixCopied, testedInstances, hiddenInstances, hiddenIndices,
                meshCopied, meshDraws, meshReused, indirectDraws, compactedInstances, compactedIndices, gameDraws, bindingReuses,
                sharedUploads, sharedCompact, uniformSubset[0], uniformSubset[1],
                lightingDraws, lightingHits, lightingInputs, lightingUsed, lightingThree, lightingThreeInputs,
                sharedReuse, materialDraws, materialHits, packedColors, samplerQueries, samplerShared,
                layoutQueries, layoutHits, shaderQueries, shaderHits, shaderRequests, shaderReused);
    if (reads && !rows.tail.empty()) REXLOG_INFO("NG2 NX tail attempt_ns={}", rows.tail);
    REXLOG_INFO("NG2 NX replay attempt_ns_bytes={}", rows.replay);
    REXLOG_INFO("NG2 NX replay_cpu attempt_ns={}", rows.cpu);
    if (assetVertex || assetTexture || assetIndex || assetVerify || assetDirty)
      REXLOG_INFO("NG2 NX assets verify_bytes={} dirty_bytes={} attempt_bytes={}", assetVerify, assetDirty, rows.asset);
    if (streamEligible || streamQueued)
      REXLOG_INFO("NG2 NX stream_assist attempt_bytes={}", rows.stream);
    *this = {};
  }
} g_pipelineStats;
#endif

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
// Written and consumed only on the command submission thread.
nx::FrameDetails g_presentDetails;
#endif

bool Timing() {
  return g_profile.enabled || g_frameStats.enabled;
}

// The timers' clock: the CPU's time stamp counter where there is one (a
// clock_gettime is tens of ns, and the stages are timed thousands of times a
// frame), converted at a rate measured once against steady_clock.
uint64_t TimerTicks() {
#ifdef __SWITCH__
  // Stage timers are local durations. Avoid a pair of clock_gettime
  // calls per bind and convert just the delta. Keep cross-thread stamps
  // and all frame pacing in the original steady_clock domain.
  std::atomic_signal_fence(std::memory_order_seq_cst);
  const auto ticks = armGetSystemTick();
  std::atomic_signal_fence(std::memory_order_seq_cst);
  return ticks;
#elif defined(__x86_64__) || defined(_M_X64)
  return __rdtsc();
#else
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count());
#endif
}
uint64_t TicksToNs(uint64_t ticks) {
#ifdef __SWITCH__
  return armTicksToNs(ticks);
#elif defined(__x86_64__) || defined(_M_X64)
  static const double nsPerTick = [] {
    auto t0 = std::chrono::steady_clock::now();
    uint64_t c0 = __rdtsc();
    while (std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(2)) {
    }
    auto t1 = std::chrono::steady_clock::now();
    uint64_t c1 = __rdtsc();
    return double(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count()) /
           double(c1 - c0);
  }();
  return uint64_t(double(ticks) * nsPerTick);
#else
  return ticks;
#endif
}

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
// One complete replay in eleven, independent of the four-frame GPU marks,
// three frame slots and two-pass cadence. Never read a clock per vertex.
// The sampled sections are disjoint; some are inside the usual stage timers.
struct DrawCosts {
  enum Part { Bounds, Strips, Lighting, UV, Instances, Textures, Count };
  bool active = false;
  uint64_t elapsed[Count]{};
  uint32_t calls[Count]{};
  void report(uint64_t attempt) {
    if (active) {
      REXLOG_INFO("NG2 NX draw_cost attempt={} ns_calls={}/{},{}/{},{}/{},{}/{},{}/{},{}/{}",
                  attempt, elapsed[Bounds], calls[Bounds], elapsed[Strips], calls[Strips],
                  elapsed[Lighting], calls[Lighting], elapsed[UV], calls[UV],
                  elapsed[Instances], calls[Instances], elapsed[Textures], calls[Textures]);
      *this = {};
    }
    active = attempt % 11 == 0;
  }
} g_drawCosts;

template <DrawCosts::Part part>
class DrawCost {
  uint64_t start = g_drawCosts.active ? TimerTicks() : 0;
 public:
  ~DrawCost() { stop(); }
  void stop() {
    if (start) {
      g_drawCosts.elapsed[part] += TicksToNs(TimerTicks() - start);
      ++g_drawCosts.calls[part];
      start = 0;
    }
  }
};
#endif

// Times one thing made during the frame (a pipeline, shader or texture).
class MakeTimer {
 public:
  MakeTimer(uint32_t& count, uint64_t& ns) : count_(count), ns_(ns) {
    if (g_frameStats.enabled) {
      start_ = TimerTicks();
    }
  }
  ~MakeTimer() {
    if (g_frameStats.enabled) {
      count_++;
      ns_ += TicksToNs(TimerTicks() - start_);
    }
  }

 private:
  uint32_t& count_;
  uint64_t& ns_;
  uint64_t start_ = 0;
};

class StageTimer {
 public:
  explicit StageTimer(Stage stage) : stage_(stage) {
    if (Timing()) {
      start_ = TimerTicks();
    }
  }
  ~StageTimer() {
    if (Timing()) {
      uint64_t ns = TicksToNs(TimerTicks() - start_);
      if (g_profile.enabled) {
        g_profile.nanoseconds[size_t(stage_)] += ns;
      }
      g_frameStats.nanoseconds[size_t(stage_)] += ns;
    }
  }

 private:
  Stage stage_;
  uint64_t start_ = 0;
};

// NG2_PRESENT_GAPS=1: the time between presents, each second: the median,
// the shortest and longest, and how many were over 20 ms or under 13 ms (at
// 60 fps an even game presents every 16.7 ms; frame pacing shows up here).
void ReportPresentGaps(std::chrono::steady_clock::time_point now) {
  static const bool enabled = [] {
    const char* v = std::getenv("NG2_PRESENT_GAPS");
    return v && v[0] == '1';
  }();
  if (!enabled) {
    return;
  }
  static std::mutex mutex;
  std::lock_guard lock(mutex);
  static std::chrono::steady_clock::time_point last, start;
  static std::vector<double> gaps;
  if (last != std::chrono::steady_clock::time_point()) {
    gaps.push_back(std::chrono::duration<double, std::milli>(now - last).count());
  } else {
    start = now;
  }
  last = now;
  if (now - start < std::chrono::seconds(1) || gaps.empty()) {
    return;
  }
  std::sort(gaps.begin(), gaps.end());
  size_t over = std::count_if(gaps.begin(), gaps.end(), [](double g) { return g > 20.0; });
  size_t under = std::count_if(gaps.begin(), gaps.end(), [](double g) { return g < 13.0; });
  REXLOG_INFO("video: present gaps ms: {} median {:.2f} min {:.2f} max {:.2f}, {} over 20, {} under 13",
              gaps.size(), gaps[gaps.size() / 2], gaps.front(), gaps.back(), over, under);
  gaps.clear();
  start = now;
}

#ifdef NG2_NX_SMOKE
nx::CpuTrace g_workerTrace("worker.csv");
nx::CpuTrace g_textureTrace("textures.csv");
// Sample consecutive windows to replay per-frame cache invalidation.
// Trace misses only. These CSVs contain descriptor words and sizes, without texture contents.
nx::CpuTrace g_layoutTrace("layouts.csv");
// Optional independent trace of content checks. No guest bytes or hashes.
nx::CpuTrace g_validationTrace("validation.csv", "NG2_NX_VALIDATION_DIR");
nx::CpuTrace g_meshTrace("mesh_streams.csv", "NG2_NX_MESH_DIR");
nx::CpuTrace g_samplerTrace("samplers.csv");
nx::CpuTrace g_loadTrace("loading.csv");
nx::CpuTrace g_stageTrace("stages.csv");
#endif
void ReportHitch() {
#ifdef NG2_NX_SMOKE
  g_workerTrace.Swap(g_frameStats.textures, g_frameStats.textureBytes,
                     g_frameStats.textureNs, g_frameStats.pipelines, g_frameStats.pipelineNs);
  if (g_frameStats.textures && g_textureTrace.file()) std::fflush(g_textureTrace.file());
  if (auto* file = g_stageTrace.file(); file && nx::OpeningActive()) {
    std::fprintf(file, "%u,%u", g_workerTrace.frame() - 1, g_frameStats.shaders);
    for (uint64_t ns : g_frameStats.nanoseconds)
      std::fprintf(file, ",%llu", static_cast<unsigned long long>(ns));
    std::fputc('\n', file);
    if (!(g_workerTrace.frame() % 32)) std::fflush(file);
  }
#endif
  const bool logHitches = REXCVAR_GET(log_hitches) || [] {
    const char* v = std::getenv("NG2_HITCHES");
    return v && v[0] == '1';
  }();
  g_frameStats.enabled = logHitches;
#ifdef NG2_NX_SMOKE
  g_frameStats.enabled |= nx::perfEnabled;
#endif
  auto now = std::chrono::steady_clock::now();
  auto& f = g_frameStats;
  if (logHitches && f.lastSwap != std::chrono::steady_clock::time_point()) {
    double ms = std::chrono::duration<double, std::milli>(now - f.lastSwap).count();
    // Over 25 ms and well over the frame before (cutscenes run at 30 fps).
    if (ms > 25.0 && ms > 1.6 * f.lastMs) {
      // Sync, texture and pipeline time is spent inside draws.
      double renderer = (f.nanoseconds[size_t(Stage::kDraw)] +
                         f.nanoseconds[size_t(Stage::kResolve)] +
                         f.nanoseconds[size_t(Stage::kPresent)]) / 1e6;
      std::string stages;
      for (size_t i = 0; i < size_t(Stage::kCount); i++) {
        stages += fmt::format(" {} {:.1f}", kStageNames[i], f.nanoseconds[i] / 1e6);
      }
      REXLOG_INFO("video: hitch {:.1f} ms (renderer {:.1f}:{}); made {} pipelines {:.1f} ms, "
                  "{} shaders {:.1f} ms, {} textures {:.1f} ms {:.1f} MB",
                  ms, renderer, stages, f.pipelines, f.pipelineNs / 1e6, f.shaders,
                  f.shaderNs / 1e6, f.textures, f.textureNs / 1e6, f.textureBytes / 1048576.0);
    }
  }
  bool enabled = f.enabled;
  double lastMs = f.lastSwap != std::chrono::steady_clock::time_point()
                      ? std::chrono::duration<double, std::milli>(now - f.lastSwap).count()
                      : 0.0;
  f = FrameStats{};
  f.enabled = enabled;
  f.lastSwap = now;
  f.lastMs = lastMs;
}

// NG2_LATENCY_LOG=1: from the game starting a frame (it reads the pad then)
// to that frame's present call, averaged and worst over each second.
std::atomic<int64_t> g_frameStartNs{0};
void ReportLatency() {
  static const bool enabled = [] {
    const char* v = std::getenv("NG2_LATENCY_LOG");
    return v && v[0] == '1';
  }();
  int64_t start = g_frameStartNs.exchange(0);
  if (!enabled || !start) {
    return;
  }
  static double sum = 0.0, worst = 0.0;
  static uint32_t count = 0;
  static auto last = std::chrono::steady_clock::now();
  auto now = std::chrono::steady_clock::now();
  double ms = (now.time_since_epoch().count() - start) / 1e6;
  sum += ms, worst = std::max(worst, ms), count++;
  if (now - last >= std::chrono::seconds(1)) {
    REXLOG_INFO("latency frame start to present: avg {:.2f} ms, worst {:.2f} ms ({} frames)",
                sum / count, worst, count);
    sum = worst = 0.0, count = 0, last = now;
  }
}

// With NG2_PROFILE, every 5 s: the busiest threads' CPU time (ms of each
// second; Linux from /proc, Windows from GetThreadTimes), so a slow machine's
// log tells which thread limits the frame rate. "(renderer)" is the game's
// render thread, which runs the renderer's hooks (the Vulkan side is on
// "Render Commands").
void ReportThreads() {
#if defined(__linux__) || defined(_WIN32)
  // Each thread's CPU time in ms since it started, by thread id, with its name.
  struct Sample {
    double ms;
    std::string name;
  };
  static std::unordered_map<uint32_t, double> last;
  static auto lastTime = std::chrono::steady_clock::now();
  auto now = std::chrono::steady_clock::now();
  double seconds = std::chrono::duration<double>(now - lastTime).count();
  if (seconds < 5.0) {
    return;
  }
  lastTime = now;
  std::unordered_map<uint32_t, Sample> samples;
#if defined(__linux__)
  static const uint32_t self = uint32_t(gettid());
  static const double msPerTick = 1000.0 / double(sysconf(_SC_CLK_TCK));
  std::error_code error;
  for (const auto& entry : std::filesystem::directory_iterator("/proc/self/task", error)) {
    uint32_t tid = uint32_t(std::atoi(entry.path().filename().c_str()));
    FILE* f = std::fopen((entry.path() / "stat").c_str(), "r");
    if (!f) {
      continue;
    }
    char text[512] = {};
    size_t n = std::fread(text, 1, sizeof(text) - 1, f);
    std::fclose(f);
    text[n] = 0;
    const char* open = std::strchr(text, '(');
    const char* close = std::strrchr(text, ')');
    if (!open || !close) {
      continue;
    }
    // After the name: state (field 3) ... utime (14), stime (15).
    unsigned long long utime = 0, stime = 0;
    if (std::sscanf(close + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &utime,
                    &stime) != 2) {
      continue;
    }
    samples[tid] = {double(utime + stime) * msPerTick, std::string(open + 1, close)};
  }
#else
  static const uint32_t self = uint32_t(GetCurrentThreadId());
  // (Windows 10 1607 and later, and Wine; looked up so older systems still start)
  using GetDescription = HRESULT(WINAPI*)(HANDLE, PWSTR*);
  static const auto getDescription = reinterpret_cast<GetDescription>(reinterpret_cast<void*>(
      GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetThreadDescription")));
  const DWORD process = GetCurrentProcessId();
  HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
  if (snapshot == INVALID_HANDLE_VALUE) {
    return;
  }
  THREADENTRY32 entry{};
  entry.dwSize = sizeof(entry);
  for (BOOL more = Thread32First(snapshot, &entry); more; more = Thread32Next(snapshot, &entry)) {
    if (entry.th32OwnerProcessID != process) {
      continue;
    }
    HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ThreadID);
    if (!thread) {
      continue;
    }
    FILETIME created, exited, kernel, user;
    if (GetThreadTimes(thread, &created, &exited, &kernel, &user)) {
      auto ticks = [](const FILETIME& t) {  // 100 ns units
        return (uint64_t(t.dwHighDateTime) << 32) | t.dwLowDateTime;
      };
      std::string name;
      PWSTR wide = nullptr;
      if (getDescription && SUCCEEDED(getDescription(thread, &wide)) && wide) {
        int bytes = WideCharToMultiByte(CP_UTF8, 0, wide, -1, nullptr, 0, nullptr, nullptr);
        if (bytes > 1) {
          name.resize(size_t(bytes - 1));
          WideCharToMultiByte(CP_UTF8, 0, wide, -1, name.data(), bytes, nullptr, nullptr);
        }
        LocalFree(wide);
      }
      if (name.empty()) {
        name = fmt::format("thread {}", entry.th32ThreadID);
      }
      samples[entry.th32ThreadID] = {double(ticks(kernel) + ticks(user)) / 1e4, std::move(name)};
    }
    CloseHandle(thread);
  }
  CloseHandle(snapshot);
#endif
  std::vector<std::pair<double, std::string>> busy;
  std::unordered_map<uint32_t, double> current;
  for (auto& [tid, sample] : samples) {
    current[tid] = sample.ms;
    auto it = last.find(tid);
    if (it == last.end() || sample.ms < it->second) {  // new, or a reused thread id
      continue;
    }
    double ms = (sample.ms - it->second) / seconds;
    if (ms >= 10.0) {
      busy.emplace_back(ms, tid == self ? sample.name + " (renderer)" : sample.name);
    }
  }
  last = std::move(current);
  std::sort(busy.begin(), busy.end(), std::greater<>());
  std::string line;
  for (size_t i = 0; i < busy.size() && i < 8; i++) {
    line += fmt::format("{}{} {:.0f}", i ? ", " : " ", busy[i].second, busy[i].first);
  }
  if (!line.empty()) {
    REXLOG_INFO("threads, ms of CPU each second:{}", line);
  }
#endif
}


void ReportProfile() {
#ifdef __SWITCH__
  // The per-swap snapshot has already been passed to the command queue.
  // Don't run the desktop hitch detector, query cvars or reset timers when off.
  if (nx::perfEnabled) {
    g_frameStats = {};
    g_frameStats.enabled = true;
  }
  return;
#elif defined(NG2_NX_SMOKE)
  if (!nx::perfEnabled && !g_profile.enabled) return;
#endif
  ReportHitch();
  if (g_profile.enabled) {
    ReportThreads();
#ifndef __SWITCH__
    kernel_waits::Report();
#endif
  }
  // (the game's own waits, ms each second: where a thread that isn't busy is)
  static auto lastWaits = std::chrono::steady_clock::now();
  if (g_profile.enabled && std::chrono::steady_clock::now() - lastWaits >= std::chrono::seconds(1)) {
    double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - lastWaits).count();
    lastWaits = std::chrono::steady_clock::now();
    int64_t waits[int(WaitKind::kCount)];
    TakeWaitTimes(waits);
    REXLOG_INFO("waits, ms each second: main loop for the render thread {:.0f}, render thread for a frame "
                "{:.0f}, vblank limiter {:.0f}, GPU fences {:.0f}",
                waits[0] / 1e6 / seconds, waits[1] / 1e6 / seconds, waits[2] / 1e6 / seconds,
                waits[3] / 1e6 / seconds);
  }
  g_profile.frames++;
  auto now = std::chrono::steady_clock::now();
  if (!g_profile.enabled || now - g_profile.last < std::chrono::seconds(1)) {
    return;
  }
  std::string line;
  for (size_t i = 0; i < size_t(Stage::kCount); i++) {
    line += fmt::format(" {} {:.1f}", kStageNames[i], g_profile.nanoseconds[i] / 1e6);
  }
  REXLOG_INFO("video: {} frames, ms:{}; compared {:.1f} MB ({:.1f} MB quiet for 1 s), "
              "end of frame {:.1f} MB in {:.1f} ms, uploaded {:.1f} MB; textures {} "
              "looked up, {:.1f} MB hashed, {} made {:.1f} MB",
              g_profile.frames, line, g_profile.comparedBytes / 1048576.0,
              g_profile.quietBytes / 1048576.0, g_profile.finishBytes / 1048576.0,
              g_profile.finishNs / 1e6,
              g_profile.uploadedBytes / 1048576.0, g_profile.textureLookups,
              g_profile.hashedBytes / 1048576.0, g_profile.texturesMade,
              g_profile.textureMadeBytes / 1048576.0);
  if (g_profile.gpuFrames) {
    double frames = double(g_profile.gpuFrames);
    REXLOG_INFO("video: GPU {:.2f} ms a frame: resolves {:.2f}, present {:.2f} ({} frames timed); "
                "{:.0f} passes, {:.0f} barriers a frame",
                g_profile.gpuNs / 1e6 / frames, g_profile.gpuResolveNs / 1e6 / frames,
                g_profile.gpuPresentNs / 1e6 / frames, g_profile.gpuFrames,
                g_profile.passes / double(std::max<uint64_t>(g_profile.frames, 1)),
                g_profile.barriers / double(std::max<uint64_t>(g_profile.frames, 1)));
    REXLOG_INFO("video: guest memory copies a frame: {:.1f} in the prologue, {:.1f} in order",
                g_profile.prologueCopies / double(std::max<uint64_t>(g_profile.frames, 1)),
                g_profile.inOrderCopies / double(std::max<uint64_t>(g_profile.frames, 1)));
    std::vector<std::pair<uint64_t, std::string>> passes;
    for (auto& [label, ns] : g_profile.gpuPassNs) {
      passes.emplace_back(ns, label);
    }
    std::sort(passes.rbegin(), passes.rend());
    std::string top;
    for (size_t i = 0; i < passes.size() && i < 6; i++) {
      top += fmt::format("{}{} {:.2f}", i ? "; " : "", passes[i].second, passes[i].first / 1e6 / frames);
    }
    REXLOG_INFO("video: GPU ms a frame by pass target: {}", top);
    if (!g_profile.gpuResolveByNs.empty()) {
      // (NG2_PROFILE=2: the ten costliest kinds of resolve, with how many a frame)
      std::vector<std::pair<uint64_t, std::string>> by;
      for (auto& [label, timed] : g_profile.gpuResolveByNs) {
        by.emplace_back(timed.first, fmt::format("{} {:.2f} ({:.1f})", label, timed.first / 1e6 / frames,
                                                 double(timed.second) / frames));
      }
      std::sort(by.rbegin(), by.rend());
      std::string text;
      for (size_t i = 0; i < by.size() && i < 10; i++) {
        text += (i ? "; " : "") + by[i].second;
      }
      REXLOG_INFO("video: GPU ms a frame by resolve: {}", text);
    }
    if (!g_profile.gpuDrawNs.empty()) {
      std::vector<std::pair<uint64_t, std::pair<uint64_t, uint64_t>>> pairs;
      for (auto& [shaders, timed] : g_profile.gpuDrawNs) {
        pairs.emplace_back(timed.first, shaders);
      }
      std::sort(pairs.rbegin(), pairs.rend());
      std::string draws;
      // (NG2_PROFILE_TOP=<n>: that many pairs instead of 8)
      static const size_t top = [] {
        const char* v = std::getenv("NG2_PROFILE_TOP");
        return v ? size_t(std::max(1, std::atoi(v))) : size_t(8);
      }();
      for (size_t i = 0; i < pairs.size() && i < top; i++) {
        auto [vs, ps] = pairs[i].second;
        draws += fmt::format("{}vs {:016X} ps {:016X} {:.2f} ({:.0f} draws)", i ? "; " : "", vs, ps,
                             pairs[i].first / 1e6 / frames,
                             g_profile.gpuDrawNs[pairs[i].second].second / frames);
      }
      REXLOG_INFO("video: GPU ms a frame by shaders: {}", draws);
    }
  }
  g_profile = Profile{};
  g_profile.last = now;
}

// Guest physical memory as the GPU sees it (512 MB): vertex data read by the
// shaders and memory export targets, addressed like the console.
std::unique_ptr<RenderBuffer> g_guestMemory;
uint64_t g_guestMemoryAddress = 0;
// What g_guestMemory holds, byte for byte, as of the uploads recorded so far
// (calloc: untouched pages cost nothing). Ranges compare the guest's memory
// with it rather than with their own last contents: draws with different
// ranges over the same memory (a ring buffer reused with other sizes)
// overwrite each other's uploads.
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
SwitchShadow g_guestMemoryShadow;
nx::AssetPages g_assetPages;

nx::AssetPages::State AssetState(uint32_t load, uint32_t shape, uint32_t period,
                                 const nx::AssetPages::Proof& proof, uint64_t content,
                                 nx::AssetPages::Range main, nx::AssetPages::Range mip = {}) {
  using State = nx::AssetPages::State;
  if (!nx::StreamingTextures() || !nx::NativeEnabled()) return State::Untracked;
  auto result = g_assetPages.check(guest::Virtual(0), load, shape, g_logicFrameCount, period, proof, main, mip, content);
  if (nx::perfEnabled) {
    if (result == State::Verify) g_pipelineStats.assetVerify += main.bytes + mip.bytes;
    if (result == State::Dirty) g_pipelineStats.assetDirty += main.bytes + mip.bytes;
  }
  return result;
}

const uint8_t* ShadowRead(uint32_t address, uint32_t size) {
  return g_guestMemoryShadow.Read(address, size);
}
void ShadowWrite(uint32_t address, const uint8_t* src, uint32_t size) {
  g_guestMemoryShadow.Write(address, src, size);
}
#else
uint8_t* g_guestMemoryShadow = nullptr;
const uint8_t* ShadowRead(uint32_t address, uint32_t) { return g_guestMemoryShadow + address; }
void ShadowWrite(uint32_t address, const uint8_t* src, uint32_t size) {
  std::memcpy(g_guestMemoryShadow + address, src, size);
}
#endif

bool ShadowMatches(uint32_t address, const uint8_t* data, uint32_t size) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  return g_guestMemoryShadow.Matches(address, data, size);
#else
  return !std::memcmp(data, ShadowRead(address, size), size);
#endif
}

// Ranges synced: the frame they were last checked in and the frame they last
// changed in. A range that hasn't changed for a frame is checked once a
// frame; one that has (a dynamic buffer the game fills in batches, which no
// GPU ever stalls here) is checked on every draw, and so is one caught
// written between its draws (dynamic) until it stays unchanged for 8 frames.
//
// Some buffers are written after the draw that reads them: the game's jobs
// fill bone matrices while the render thread goes on, since the console's
// GPU reads them only after the frame is kicked off. A range found changed
// at the end of a frame it was drawn in becomes late: its copy is still
// recorded at its first draw in a frame, but filled from guest memory just
// before the frame is submitted.
//
// Bone palettes (fetch slot 94) are late from their first draw: they rotate
// through three buffers, and a buffer the jobs fill only after the frame's
// draws looked unchanged at its draws, was never caught being written after
// them, and its draws used the bones of three frames before (Ryu's eyelids
// in cutscenes; how far the jobs get depends on CPU timing).
struct GuestMemoryRange {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  nx::SteadyUse use;
  nx::AssetPages::Proof asset;
  uint32_t preparedLoad = 0;
#ifdef NG2_NX_SMOKE
  bool streamedPrep = false;
#endif
  uint64_t confirmedStamp = 0;
  nx::LateBaseline lateBaseline;
  uint64_t readFrame = ~0ull;
#endif
  uint64_t checkedFrame = ~0ull;
  uint64_t changedFrame = 0;
  uint64_t lateFrame = ~0ull;  // frame its late copy was recorded in
  bool late = false;
  // Found written between its draws while checked once a frame: checked at every draw until
  // it stays unchanged for a while.
  bool dynamic = false;
  uint8_t finishTurn = 0;  // (FinishGuestMemory's 1 in 8)
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  uint32_t latePrefix = 0;  // Required bytes of an isolated late matrix pool, or zero for all.
#endif
  // Unchanged for over a second: a hash of the shadow's copy (what the GPU
  // has), so a check reads guest memory alone instead of it and the shadow
  // (#153: on CPUs with small caches the comparisons were a large part of the
  // render thread). Taken from the shadow, which only the render thread
  // writes: a game write racing the check shows as a different hash next
  // time. 0: none.
  uint64_t hash = 0;
  uint64_t hashStamp = 0;  // g_shadowStamp when it was taken
  // A neighbour on its pages was written while it had a hash: none again
  // until this frame (rehashing at each check cost more than comparing).
  uint64_t hashAgainFrame = 0;
};
// The shadow's writes by 4 KB page (a count, g_shadowStamp): a range's hash
// holds only while none of its pages was written since, as another range over
// the same bytes may have put other values there (and on the GPU).
std::vector<uint64_t> g_shadowPageStamps;
uint64_t g_shadowStamp = 0;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
static_assert(ng2::nx::ShadowGroups::pages == (GUEST_MEMORY_SIZE >> 12));
ng2::nx::ShadowGroups g_shadowGroups;
#endif
void NoteShadowWrite(uint32_t address, uint32_t size) {
  if (!size) return;
  if (g_shadowPageStamps.empty()) {
    g_shadowPageStamps.resize(GUEST_MEMORY_SIZE >> 12);
  }
  ++g_shadowStamp;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  g_shadowGroups.note(address >> 12, (address + size - 1) >> 12, g_shadowStamp);
#endif
  for (uint32_t page = address >> 12; page <= (address + size - 1) >> 12; page++) {
    g_shadowPageStamps[page] = g_shadowStamp;
  }
}
bool ShadowUnchanged(uint32_t address, uint32_t size, uint64_t stamp) {
  if (stamp == g_shadowStamp || g_shadowPageStamps.empty() || !size) return true;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  return g_shadowGroups.unchanged(g_shadowPageStamps.data(), address >> 12,
                                  (address + size - 1) >> 12, stamp);
#else
  for (uint32_t page = address >> 12; page <= (address + size - 1) >> 12; ++page)
    if (g_shadowPageStamps[page] > stamp) return false;
  return true;
#endif
}
bool RangeHashValid(GuestMemoryRange& range, uint32_t address, uint32_t size, uint64_t frame) {
  if (!range.hash) return false;
  if (ShadowUnchanged(address, size, range.hashStamp)) return true;
  range.hash = 0;
  range.hashAgainFrame = frame + 120;
  return false;
}
bool MatchesRangeHash(GuestMemoryRange& range, uint32_t address, uint32_t size, uint64_t frame) {
  return RangeHashValid(range, address, size, frame) &&
         (XXH3_64bits(guest::Physical(address), size) | 1) == range.hash;
}
void NoteRangeHash(GuestMemoryRange& range, uint32_t address, uint32_t size, uint64_t frame) {
  bool stable = frame - range.changedFrame > 60;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  stable |= range.use.Ready();
#endif
  if (!range.dynamic && !range.late && stable && frame >= range.hashAgainFrame) {
    range.hash = XXH3_64bits(ShadowRead(address, size), size) | 1;
    range.hashStamp = g_shadowStamp;
  }
}
std::unordered_map<uint64_t, GuestMemoryRange> g_guestMemoryRanges;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
// Node addresses survive unordered_map rehash. These are only lookup hints,
// never snapshots of buffer contents. All validation runs on the live node.
struct RangeHint { uint64_t key = 0; GuestMemoryRange* range = nullptr; };
std::array<RangeHint, 2048> g_rangeHints{};
template<bool create = false>
GuestMemoryRange* FindLiveRange(uint64_t key) {
  const uint32_t mix = uint32_t(key >> 32) ^ std::rotl(uint32_t(key), 13);
  auto& hint = g_rangeHints[(mix * 0x9e3779b1u) >> 21];
  const bool hit = hint.key == key && hint.range;
  if (!hit) {
    if constexpr (create) {
      hint = {key, &g_guestMemoryRanges[key]};
    } else {
      auto it = g_guestMemoryRanges.find(key);
      if (it == g_guestMemoryRanges.end()) return nullptr;
      hint = {key, &it->second};
    }
  }
  if (nx::perfEnabled) {
    ++g_pipelineStats.rangeLookups;
    g_pipelineStats.rangeHits += hit;
  }
#ifdef NG2_NX_SMOKE
  if (nx::CompareNative()) {
    static uint64_t checks;
    nx::Compared("range-directory", checks, &g_guestMemoryRanges.at(key) == hint.range);
  }
#endif
  return hint.range;
}
#endif
constexpr uint64_t kRangeStableFrames = 600;
constexpr uint64_t kRangeRecheckFrames = 4;
#ifdef NG2_NX_SMOKE
bool VerifyStaticReuse() {
  static const bool verify = [] {
    auto v = std::getenv("NG2_NX_VERIFY_STATIC");
    return v && v[0] == '1';
  }();
  return verify;
}
void CheckStaticReuse(bool texture, bool equal, uint32_t address, uint64_t bytes) {
  static uint64_t checks[2]{};
  const char* kind = texture ? "texture" : "geometry";
  if (!equal) {
    REXLOG_ERROR("NG2 NX stale {} at {:#x} ({} bytes) frame {}", kind, address, bytes,
                 g_logicFrameCount);
    std::abort();
  }
  uint64_t n = ++checks[texture];
  if ((n & (n - 1)) == 0) {
    REXLOG_INFO("NG2 NX verified {} reuse count={}", kind, n);
  }
}
#endif
struct FrameRange {
  uint32_t address, size;
  GuestMemoryRange* range;
  uint8_t* lateCopy;  // upload memory to fill, if late
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  // Only first reads with no earlier overlapping use can defer the
  // allocation and command until Swap. In-order copies stay recorded.
  uint64_t recorded = UINT64_MAX;
  bool pending() const { return recorded != UINT64_MAX; }
  bool late() const { return lateCopy || pending(); }
#else
  bool late() const { return lateCopy != nullptr; }
#endif
};
// Ranges drawn with this frame, each once.
std::vector<FrameRange> g_frameRanges;

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
// The mesh is known at the draw, but the game can still write its matrices
// until Swap. Only the per-draw uniform destination survives recording.
struct InstanceJob {
  nx::InstanceBounds bounds;
  uint8_t* shared;
  uint32_t address, count, indices;
  bool testBounds = false, indirect = false, transform = false;
#ifdef NG2_NX_SMOKE
  std::vector<uint8_t> mesh;
  float projection[16]{};
#endif
};
std::vector<InstanceJob> g_instanceJobs;
bool g_exportedGuestMemory = false;
#endif

// Per-frame upload memory for constants and copies.
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
// Two upload pools per slot. Grow in smaller increments so the extra
// recording slot doesn't add another 64 MiB to the baseline allocation.
constexpr uint64_t UPLOAD_CHUNK_SIZE = 8ull << 20;
#else
constexpr uint64_t UPLOAD_CHUNK_SIZE = 32ull << 20;
#endif
struct UploadChunk {
  std::unique_ptr<RenderBuffer> buffer;
  uint64_t size = 0;
  uint8_t* data = nullptr;
  uint64_t address = 0;
};
struct UploadAllocator {
  std::vector<UploadChunk> chunks;
  size_t chunk = 0;
  uint64_t offset = 0;
  bool host = false;  // in system memory (see g_copyUploads)
  void Reset() {
    chunk = 0;
    offset = 0;
  }
};
UploadAllocator g_uploads[NUM_FRAMES];
// What the GPU only copies from (guest memory, late copies, texture levels,
// movie frames), in system memory: an upload buffer the shaders read goes to
// VRAM through the PCIe BAR, where the CPU writes slowly on a narrow link
// (#78: an RX 6500 XT, PCIe x4, spent 400 ms a second at the end of the frame
// filling the late copies; on an R7 240 at PCIe 3.0 x2, 85 ms -> 5 ms). The
// constants and indices the shaders read stay in VRAM: the GPU would read them
// over the link at every draw.
UploadAllocator g_copyUploads[NUM_FRAMES];
struct Upload {
  RenderBuffer* buffer;
  uint64_t offset;
  uint8_t* data;
  uint64_t address;
};

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
struct SkinPalette {
  uint32_t address, joints;
  Upload buffer;
  nx::RestMesh::Mesh mesh{};
  uint32_t draws = 1, next = UINT32_MAX, cached = 0;
  uint32_t source = 0;
  uint64_t stamp = 0;
  bool settled = false;
  bool historical = false;
};
using SkinGroup = nx::RestMesh::Palette;
std::vector<SkinGroup> g_skinGroups;
// The draw worker owns both vectors. An index survives reallocation. On
// clear, validate against the live vector before following any old hint.
std::array<uint32_t, 128> g_skinGroupHint{};
// Keep only shadow coordinates and a validation stamp. No pointers to
// the guest, the uniform allocator or a temporary shadow read survive.
struct RestWork {
  nx::RestMesh::Mesh mesh;
  uint32_t address, source;
  uint64_t stamp;
};
std::vector<RestWork> g_restWork[nx::RestMesh::workQueues];
nx::RestActors::History g_restActors;
struct RestCull {
  uint32_t job, predicted;
  bool model, depth;
  uint8_t* output;
  nx::InstanceCommand visible;
  nx::RestRanges::Span trimmed;
};
std::vector<RestCull> g_restCulls;
struct alignas(64) FrameCulls {
  nx::RestMesh::CullTable decisions;
  unsigned omitted = 0; // render thread until full slot retirement
} g_frameCulls[NUM_FRAMES];
std::unique_ptr<nx::RestMesh> g_rest;
nx::StaticBounds g_staticBounds;
nx::EffectQuad g_effectQuads;
std::vector<SkinPalette> g_skinPalettes;
struct ConstantUpload {
  const ShaderCacheEntry* shader = nullptr;
  const nx::NativeBank* bank = nullptr;
  Upload upload{};
} g_constantUploads[2];
Upload g_unusedPixelConstants{};
struct StaticIndices {
  nx::IndexCache cache;
  std::unique_ptr<RenderBuffer> buffer;
  std::unique_ptr<uint8_t[]> shadow;
  uint8_t* mapped = nullptr;
  bool attempted = false;
} g_staticIndices;
nx::CutStrip g_cutStrips;
nx::StripBlocks g_stripBlocks;
nx::RestRanges g_restRanges;
struct PackedIndexBuffer {
  nx::StripBlocks::Pages pages;
  std::unique_ptr<RenderBuffer> buffer;
  uint8_t* mapped = nullptr;
  bool attempted = false;
  void ensure() {
    if (attempted) return;
    attempted = true;
    buffer = g_device->createBuffer(RenderBufferDesc::UploadBuffer(pages.capacity, RenderBufferFlag::INDEX));
    if (buffer) mapped = static_cast<uint8_t*>(buffer->map());
    if (!mapped) buffer.reset();
  }
} g_packedIndices;
struct InstanceMeshBuffer {
  nx::InstanceMeshes cache;
  std::unique_ptr<RenderBuffer> buffer;
  uint8_t* mapped = nullptr;
  bool attempted = false;
  void ensure() {
    if (attempted) return;
    attempted = true;
    buffer = g_device->createBuffer(RenderBufferDesc::UploadBuffer(
        cache.slots * cache.stride, RenderBufferFlag::VERTEX));
    if (buffer) mapped = static_cast<uint8_t*>(buffer->map());
    if (!mapped) buffer.reset();
  }
} g_instanceMeshes;
struct ConvertedSkins {
  nx::SkinStream cache;
  std::unique_ptr<RenderBuffer> buffer;
  uint8_t* mapped = nullptr;
  bool attempted = false;
} g_skins;
struct ConvertedUV {
  nx::StaticUV cache;
  std::unique_ptr<RenderBuffer> buffer;
  uint8_t* mapped = nullptr;
  bool attempted = false;
  uint8_t* map() {
    if (!attempted) {
      attempted = true;
      buffer = g_device->createBuffer(RenderBufferDesc::UploadBuffer(nx::StaticUV::capacity, RenderBufferFlag::VERTEX));
      if (buffer) mapped = static_cast<uint8_t*>(buffer->map());
      if (!mapped) buffer.reset();
    }
    return mapped;
  }
} g_nativeUV;
// This view only lives until the worker begins the next frame. Submitted
// draws own a copy and the upload itself retires with the frame fence.
struct QuadIndices {
  Upload upload{};
  uint32_t base = 0;
} g_quadIndices;
nx::BindingWords g_bindingWords[NUM_FRAMES];
nx::MaterialWords<true> g_compactWords[NUM_FRAMES];
struct LastSharedUpload {
  Upload upload{};
  const uint8_t* words = nullptr;
  uint64_t frame = 0;
  unsigned index = 0;
  uint64_t fogVersion = 0;
  bool pair = false;
} g_lastShared;
nx::FogSteps g_fogSteps;
struct CachedTexture;
using TextureBindings = nx::FrameBindings<CachedTexture>;
static_assert(sizeof(TextureBindings::Entry) == 64);
TextureBindings g_frameBindings;
// Producer posts metadata only. The replay thread owns the snapshots,
// GPU resources and all submission deadlines.
std::atomic<bool> g_streamWork{};
int64_t g_streamStart = 0;
nx::SamplerBindings g_samplerBindings;
#endif

// Shaders created by the game, by guest object.
struct GuestShader {
  uint32_t container = 0;
  const ShaderCacheEntry* entry = nullptr;
  // Vertex shaders: usage and usage index of each declared element slot.
  std::vector<std::pair<uint8_t, uint8_t>> elements;
  // Pixel shaders: color outputs written (bit n = oCn).
  uint32_t colorOutputs = 0;
  // Pixel shaders: the sampler slots of their normal maps (bit n = slot n),
  // by the names in the container's constant table.
  uint32_t normalMapSlots = 0;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  // Both pointers remain valid for the lifetime of this guest object.
  RenderShader* host = nullptr;
  const nx::GeometryVertex* skin = nullptr;
  const nx::GeometryVertex* scenery = nullptr;
#endif
};
std::unordered_map<uint32_t, std::unique_ptr<GuestShader>> g_guestShaders;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
nx::ShaderBindings<GuestShader> g_shaderBindings;
#endif
std::unique_ptr<uint8_t[]> g_spirvCache;
// Host shaders by cache entry: they live as long as the device, so pipelines
// can refer to them.
std::unordered_map<const ShaderCacheEntry*, std::unique_ptr<RenderShader>> g_hostShaders;

struct PipelineEntry {
  std::unique_ptr<RenderPipeline> base;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  std::unique_ptr<RenderPipeline> material, greater, exposure, largeFilter, zeroTail, zeroShadowTail, particles, stripNoFog;
  std::unique_ptr<RenderPipeline> focusMirror, distortGreater;
  bool earlyPlain = false;
  std::unique_ptr<RenderPipeline> unormParticle, unormBatch, pairedBatch, pairedRamp;
  std::unique_ptr<RenderPipeline> stripStream, stripPlainStream, stripLights;
  std::unique_ptr<RenderPipeline> unormPlain, unormPlainStream, stripSpecular;
  std::unique_ptr<RenderPipeline> rampQuad, rampBatch, rampStrip;
  std::unique_ptr<RenderPipeline> coloredQuad, coloredBatch, pairedColored, coloredStrip;
  std::unique_ptr<RenderPipeline> unormColoredStrip, blackDistortion;
  std::unique_ptr<RenderPipeline> positivePlain, positiveTint;
  const nx::LightingVertex* profile = nullptr;
  const nx::GeometryVertex* geometry = nullptr;
  const nx::ShadowPixel* shadow = nullptr;
  std::array<std::unique_ptr<RenderPipeline>, nx::LightingVertex::variants> specialized;
  std::unique_ptr<RenderPipeline> intactCaster, projectedColor, middleColor;
  std::array<std::unique_ptr<RenderPipeline>, nx::LightingVertex::variants> geometryMaterials, rigidMeshes;
  std::array<std::unique_ptr<RenderPipeline>, nx::LightingVertex::variants> lighting;
  using LightPipelines = std::array<std::unique_ptr<RenderPipeline>, nx::LightingVertex::variants>;
  // Pixel-only specializations also work with the full lighting vertex
  // path. Keep them out of the per-pipeline footprint for other materials.
  struct SkinPixels {
    LightPipelines shadow, shadowIntact, material, normalIntact;
    std::unique_ptr<RenderPipeline> planar, planarIntact;
  };
  std::unique_ptr<SkinPixels> skinPixels;
  LightPipelines directional, directionalMaterials, shadows;
  LightPipelines fog, fogMaterials, fogShadows;
  LightPipelines intactShadows, intactFogShadows;
  LightPipelines curve, curveMaterials, curveShadows, curveIntact;
  using PointPipelines = std::array<std::unique_ptr<RenderPipeline>, nx::GeometryVertex::pointCount>;
  PointPipelines pointBase, pointMaterials, pointShadows, pointIntact;
  std::unique_ptr<RenderPipeline> unormColor, unormProjected, unormMiddle;
  LightPipelines unormFog, unormCurve, unormMesh;
  struct IntactNormals {
    LightPipelines fog, curve;
  };
  std::unique_ptr<IntactNormals> intactNormals;
  PointPipelines unormPoints;
  // One optional replacement per actual vertex/fragment pair. A pointer
  // match keeps all the usual material, shadow and texture decisions.
  struct ViewProgram {
    RenderPipeline* original = nullptr;
    std::unique_ptr<RenderPipeline> bounded, sharedDetail, sharedUV, middleDetail, middleUV;
    std::unique_ptr<RenderPipeline> grayDetail, grayUV;
    std::unique_ptr<RenderPipeline> nativeDetail, nativeUV;
  };
  using ViewPrograms = std::array<std::array<ViewProgram, 4>, 3>;
  std::unique_ptr<ViewPrograms> views;
  // The shorter fog and curve programs for a key use exactly one
  // fragment interface. Never cross the shadow and detail paths.
  uint8_t unormSlot = 2;
  enum class ColorPath : uint8_t { Detail, Shadow, Normal, Intact };
  ColorPath colorPath = ColorPath::Detail;
#endif
};
std::unordered_map<uint64_t, PipelineEntry> g_pipelines;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
// The map owns stable nodes across rehash. A repeated key still has to
// select the right variant for the current streams, lights and textures.
struct PipelineHint {
  uint64_t hash;
  PipelineEntry* entry;
};
PipelineHint g_pipelineHint{};
using LightingShaders = std::array<std::unique_ptr<RenderShader>, nx::LightingVertex::variants>;
std::array<LightingShaders, nx::LightingVertex::count> g_lightingVertices;
using GeometryShaders = std::array<std::unique_ptr<RenderShader>, nx::GeometryVertex::variants>;
std::array<GeometryShaders, nx::GeometryVertex::count> g_geometryVertices;
std::array<std::unique_ptr<RenderShader>, nx::MaterialPixel::count> g_materialPixels;
std::array<std::unique_ptr<RenderShader>, nx::ShadowPixel::count> g_shadowPixels;
std::array<std::unique_ptr<RenderShader>, 2> g_tonePair;
// Order checked by particle_table in the Switch and Vulkan shader builders.
enum ParticleProgram : int {
  kParticleWorld, kParticleColor, kParticleTint, kStripNoFogVertex, kStripNoFogPixel,
  kFadeQuad, kFadeBatch, kFadeStrip, kUnormColor, kUnormTint, kBatchColor, kBatchTint,
  kQuadColor, kQuadTint, kQuadBatchColor, kQuadBatchTint,
  kStreamPlain, kStreamFade, kStreamTint, kStreamLit, kStreamLights,
  kRampColor, kRampTint, kRampBatchColor, kRampBatchTint,
  kRampStripFade, kRampStripTint, kRampStripLights, kParticleView, kPairedFade,
  kEarlyColor, kEarlyTint, kEarlyBatchColor, kEarlyBatchTint,
  kEarlyStripFade, kEarlyStripTint, kEarlyModulate, kEarlyDistortion, kMaskedDistortion, kGreaterDistortion,
  kPairedTint, kModulateBatch, kEarlyPlain, kStreamDistortion, kUnormPlain,
  kColoredTint, kColoredBatchTint, kColoredStripTint, kColoredStripLights, kUnormStripTint, kBlackDistortion,
  kPositivePlain, kPositiveTint,
  kFogTint, kFogBatchTint, kFogEarlyTint, kFogEarlyBatchTint, kFogPairedTint, kParticlePrograms
};
std::array<std::unique_ptr<RenderShader>, kParticlePrograms> g_particles;
std::array<std::unique_ptr<RenderShader>, nx::MaterialPixel::unormCount> g_unormPixels;
using InstanceShaders = std::array<std::unique_ptr<RenderShader>, nx::InstanceVertex::count>;
InstanceShaders g_instanceVertices, g_pairedInstanceVertices;
InstanceShaders g_directionalInstanceVertices, g_directionalFullInstanceVertices;
InstanceShaders g_fogInstanceVertices, g_fogFullInstanceVertices, g_zeroTailVertices, g_zeroTailFullVertices;
InstanceShaders g_linearVertices, g_linearFullVertices;
using InstancePipelines = std::array<PipelineEntry, nx::InstanceVertex::count>;
std::unordered_map<uint64_t, InstancePipelines> g_instancePipelines;
#endif

// Guest textures by fetch constant, with the hash of their memory when last
// uploaded: checked once a frame, or every kTextureRecheckFrames frames it is
// drawn with once unchanged for kTextureStableFrames (hashing every bound
// texture each frame was ~40% of the draw stage). A texture rewritten in place
// after that shows up to that many frames late.
constexpr uint64_t kTextureStableFrames = 120;
constexpr uint64_t kTextureRecheckFrames = 8;
struct CachedTexture {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  nx::SteadyUse use;
  nx::AssetPages::Proof asset;
  nx::TextureFootprint footprint;
  uint64_t key = 0;
#endif
  std::unique_ptr<HostTexture> host;
  uint64_t contentHash = 0;
  uint64_t checkedFrame = ~0ull;
  uint64_t changedFrame = 0;
  uint64_t unlockStamp = 0;
};
std::unordered_map<uint64_t, CachedTexture> g_textures;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
nx::TextureDirectory<CachedTexture> g_textureDirectory;
nx::TextureChecks g_textureChecks;
#endif
// Per-4KB-page counter bumped when D3D unlocks a dirty texture (d3d_hooks.cpp, #218), and a
// global sequence checked once per GetTexture lookup to drop the per-frame memo when needed.
std::atomic<uint64_t> g_textureUnlockSeq{0};
std::array<std::atomic<uint64_t>, (GUEST_MEMORY_SIZE >> 12)> g_textureUnlockPage{};
// A guest coordinate (pixel edge) at a target's scale, in host pixels: at a
// half scale, odd ones land on a host pixel's centre, which the rasterizer
// gives to the shape starting there (top-left rule): rounded down, the same
// for every edge (sizes, rects, scissors), so they agree with what draws
// cover and rects that meet in guest pixels still meet.
uint32_t HostCoord(uint32_t guest, uint32_t halfScale) {
  return guest * halfScale / 2;
}
int32_t HostCoord(int32_t guest, uint32_t halfScale) {
  return guest >= 0 ? int32_t(uint32_t(guest) * halfScale / 2)
                    : -int32_t((uint32_t(-guest) * halfScale + 1) / 2);
}
float ScaleOf(uint32_t halfScale) {
  return float(halfScale) * 0.5f;
}
// render_scale in halves: the nearest of Render Scale's choices (1, 1.5,
// then whole numbers to 8; a tie the smaller), as its menu row shows it.
uint32_t RenderScaleHalves() {
  double v = REXCVAR_GET(render_scale);
  static constexpr uint32_t kChoices[] = {2, 3, 4, 6, 8, 10, 12, 14, 16};
  uint32_t best = kChoices[0];
  for (uint32_t c : kChoices) {
    if (std::abs(c * 0.5 - v) < std::abs(best * 0.5 - v)) {
      best = c;
    }
  }
  return best;
}

// Host textures replaced while a frame may still use them: freed once that
// frame's fence has passed.
std::vector<std::unique_ptr<HostTexture>> g_garbage[NUM_FRAMES];
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
nx::IdlePlanes<HostTexture> g_idlePlanes;
#endif
uint64_t g_frameCount = 0;
// Render scale: render targets and the textures resolved from them have this
// many host pixels per guest pixel each way (render_scale, applied between
// frames by ApplyRenderScale).
uint32_t g_resolutionScale = 2;  // in halves (render_scale x 2)
// The game's final 1280x720 picture (its 3D scene scaled up, the post effects'
// last pass and the HUD) at no more than the window shows: the scale that
// covers the window (Present: g_windowScale) rounded up to a whole one, up to
// the render scale. At 3x on
// a 1080p screen it was 3840x2160, drawn and copied out to be shrunk to
// 1920x1080 (#139: ~1.5 ms a frame on a laptop RTX 4050); at 2x, 2560x1440.
// NG2_FINAL_FULL_SCALE=1: at the render scale, as before.
uint32_t g_finalScale = 2;  // in halves
std::atomic<uint32_t> g_windowScale{0};  // in halves; 0: no window size yet
bool FinalTarget(uint32_t width, uint32_t height) {
  return width == 1280 && height == 720;
}
uint32_t FinalScaleFor(uint32_t scale) {
  // (base_resolution_720p: the 3D scene is 1280x720 too, at the render scale)
  static const bool full = [] {
    const char* v = std::getenv("NG2_FINAL_FULL_SCALE");
    return (v && *v == '1') || ::ng2::Base720p();
  }();
  // (a whole scale: the HUD pictures the game draws unfiltered stay even, a
  // 1080p window takes 2x and shrinks it, not 1.5x and blocky, #177)
  uint32_t window = (g_windowScale.load(std::memory_order_relaxed) + 1) & ~1u;
  return full || window == 0 ? scale : std::min(scale, window);
}
// MSAA samples for the targets the game multisamples (antialiasing, applied
// with the render scale).
uint32_t g_antialiasing = 2;
// The setting, stepped down to what the device multisamples for the color
// and depth formats the game's multisampled targets use.
uint32_t AntialiasingSetting() {
  int32_t setting = REXCVAR_GET(antialiasing);
  uint32_t samples = setting >= 8 ? 8 : setting >= 4 ? 4 : setting >= 2 ? 2 : 0;
  if (!g_device) {
    return samples;
  }
  for (; samples > 2; samples /= 2) {
    bool supported = true;
    for (RenderFormat format :
         {RenderFormat::R8G8B8A8_UNORM, RenderFormat::R16G16B16A16_FLOAT,
          RenderFormat::D32_FLOAT_S8_UINT}) {
      supported &= (g_device->getSampleCountsSupported(format) & samples) != 0;
    }
    if (supported) {
      break;
    }
  }
  return samples;
}
// The Options header picture's guest address, and how much wider ours is
// than the game's (1: the game's is shown).
struct MenuHeader {
  uint32_t base = ~0u;
  float widthScale = 1.0f;
} g_menuHeader;
// The in-game list's header picture's guest address (ours is drawn at the
// game's width).
uint32_t g_inGameHeaderBase = ~0u;
// The display gamma table (UpdateGammaTable).
std::unique_ptr<HostTexture> g_gammaTable;
uint64_t g_gammaTableHash = 0;

// NG2_DEBUG_HIGHLIGHT=<vs hash>: that vertex shader's draws in magenta.
// =cycle:<seconds>: from that long after the first draw, each vertex shader
// seen in turn for 2 s (logged), to find which draws are which.
// =all: every skinned vertex shader in its own color (DebugColor, logged).
// =rigid: the unskinned ones, small draws only. =<hash>,<hash>...: those, a
// color each.
bool Highlighted(uint64_t vertexShader) {
  static const char* spec = std::getenv("NG2_DEBUG_HIGHLIGHT");
  if (!spec) {
    return false;
  }
  if (std::strcmp(spec, "all") == 0 || std::strcmp(spec, "rigid") == 0) {
    return true;
  }
  static const bool cycle = std::strncmp(spec, "cycle:", 6) == 0;
  if (!cycle && std::strchr(spec, ',')) {  // <hash>,<hash>...: any of them
    return std::strstr(spec, fmt::format("{:016X}", vertexShader).c_str()) != nullptr;
  }
  if (!cycle) {
    static const uint64_t hash = std::strtoull(spec, nullptr, 16);
    return vertexShader == hash;
  }
  static const auto start = std::chrono::steady_clock::now();
  static const double begin = std::strtod(spec + 6, nullptr);
  double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  if (elapsed < begin) {
    return false;
  }
  static std::vector<uint64_t> seen;
  if (std::find(seen.begin(), seen.end(), vertexShader) == seen.end()) {
    seen.push_back(vertexShader);
  }
  size_t index = size_t((elapsed - begin) / 2.0) % seen.size();
  static size_t logged = ~size_t(0);
  if (index != logged) {
    logged = index;
    REXLOG_INFO("video: highlighting vs {:016X} ({} of {})", seen[index], index, seen.size());
  }
  return vertexShader == seen[index];
}

// The highlight color for a vertex shader: magenta, or with
// NG2_DEBUG_HIGHLIGHT=all, rigid or a list one from its hash, logged the first time.
void DebugColor(uint64_t vertexShader, float color[4]) {
  static const char* spec = std::getenv("NG2_DEBUG_HIGHLIGHT");
  if (!spec || (std::strcmp(spec, "all") != 0 && std::strcmp(spec, "rigid") != 0 &&
                !std::strchr(spec, ','))) {
    color[0] = 1.0f, color[1] = 0.0f, color[2] = 1.0f, color[3] = 1.0f;
    return;
  }
  uint64_t mixed = XXH3_64bits(&vertexShader, sizeof(vertexShader));
  uint32_t rgb[3] = {uint32_t(mixed & 0xFF), uint32_t((mixed >> 8) & 0xFF),
                     uint32_t((mixed >> 16) & 0xFF)};
  static std::unordered_set<uint64_t> logged;
  if (logged.insert(vertexShader).second) {
    REXLOG_INFO("video: vs {:016X} color {} {} {}", vertexShader, rgb[0], rgb[1], rgb[2]);
  }
  for (int i = 0; i < 3; i++) {
    color[i] = float(rgb[i]) / 255.0f;
  }
  color[3] = 1.0f;
}

// F7: the next frames' draws (NG2_TRACE_FRAMES, 60 by default) into
// ~/ng2-trace-<n>/draws.txt, with a small picture every 10 frames, for bug
// reports. The key is seen on SDL's event thread; the trace starts at the
// next present.
std::atomic<bool> g_traceRequest{false};
FILE* g_traceFile = nullptr;
std::string g_traceDir;
int64_t g_traceFrames = 0, g_traceLeft = 0;
// F7's first frame: each draw's vertex shader constants (256 x 16 bytes, as
// the guest has them: big-endian), in draw order, beside its draw lines.
FILE* g_traceConstants = nullptr;
// NG2_TRACE_ALL_CONSTANTS=1: every traced frame's, and the pixel shader
// constants (224 x 16 bytes) into ps-constants-<n>.bin too.
FILE* g_tracePsConstants = nullptr;
bool TraceAllConstants() {
  static const bool all = [] {
    const char* v = std::getenv("NG2_TRACE_ALL_CONSTANTS");
    return v && *v == '1';
  }();
  return all;
}
thread_local std::string g_drawStack;  // NG2_TRACE_STACKS: the last draw's guest call chain

#if !defined(__SWITCH__) && !defined(NG2_NX_SMOKE)
bool SDLCALL WatchTraceKey(void*, SDL_Event* event) {
  if (event->type == SDL_EVENT_KEY_DOWN && event->key.key == SDLK_F7 && !event->key.repeat) {
    g_traceRequest = true;
  }
  // NG2_TEST_TOAST=1: F6 shows an achievement's toast (achievements.h)
  if (event->type == SDL_EVENT_KEY_DOWN && event->key.key == SDLK_F6 && !event->key.repeat) {
    ng2::achievements::PreviewToast();
  }
  // NG2_TEST_UNLOCK_KEY=1: F5 unlocks the next locked achievement, for real
  if (event->type == SDL_EVENT_KEY_DOWN && event->key.key == SDLK_F5 && !event->key.repeat) {
    ng2::achievements::TestUnlockNext();
  }
  return true;
}

#endif
// A line of a trace: into F7's file while it records, else the log.
template <typename... Args>
void TraceLog(fmt::format_string<Args...> format, Args&&... args) {
  if (g_traceFile) {
    fmt::print(g_traceFile, format, std::forward<Args>(args)...);
    std::fputc('\n', g_traceFile);
  } else {
    REXLOG_INFO("{}", fmt::format(format, std::forward<Args>(args)...));
  }
}

// NG2_TRACE_FRAME=<n>: log what frame n draws; t<seconds>: the first frame
// that starts that long after the first draw. A +<count> suffix traces that
// many frames from there.
// NG2_TRACE_PICTURES_ONLY=1: F7 takes the pictures alone, no draws or memory (a
// trace's own slowness can hide what it's after).
bool TracePicturesOnly() {
  static const bool only = [] {
    const char* v = std::getenv("NG2_TRACE_PICTURES_ONLY");
    return v && *v && *v != '0';
  }();
  return only;
}

bool Tracing() {
  if (g_traceFile) {
    return !TracePicturesOnly();
  }
  static const char* spec = std::getenv("NG2_TRACE_FRAME");
  static const bool byTime = spec && spec[0] == 't';
  static int64_t frame = spec && !byTime ? std::strtoll(spec, nullptr, 10) : -1ll;
  static const int64_t count = [] {
    const char* plus = spec ? std::strchr(spec, '+') : nullptr;
    return plus ? std::max<int64_t>(std::strtoll(plus + 1, nullptr, 10), 1) : 1;
  }();
  if (byTime && frame < 0) {
    static const auto start = std::chrono::steady_clock::now();
    if (std::chrono::steady_clock::now() - start >=
        std::chrono::duration<double>(std::strtod(spec + 1, nullptr))) {
      frame = int64_t(g_frameCount) + 1;
    }
  }
  return frame >= 0 && int64_t(g_frameCount) >= frame && int64_t(g_frameCount) < frame + count;
}

std::unordered_map<uint64_t, std::pair<uint32_t, std::unique_ptr<RenderSampler>>> g_samplers;
uint32_t g_nextSampler = SAMPLER_FIRST_FREE;

// Render targets by EDRAM placement and shape.
struct SurfaceKey {
  uint32_t edramBase;
  uint32_t format;  // host RenderFormat, or 0x100 for depth
  uint32_t width;
  uint32_t height;
  uint32_t msaa;
  bool operator==(const SurfaceKey&) const = default;
};
struct SurfaceKeyHash {
  size_t operator()(const SurfaceKey& k) const {
    return (size_t(k.edramBase) * 0x9E3779B1u) ^ (size_t(k.format) << 20) ^
           (size_t(k.width) << 40) ^ (size_t(k.height) << 8) ^ k.msaa;
  }
};
std::unordered_map<SurfaceKey, std::unique_ptr<HostTexture>, SurfaceKeyHash> g_surfaces;

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
nx::SurfaceBindings<std::unique_ptr<HostTexture>> g_surfaceBindings;

// Keep the spare attachment and outstanding resolve separate for each size.
struct DepthHistory {
  nx::DepthSnapshot<HostTexture> saved;
  std::unique_ptr<HostTexture> spare;
  bool unavailable = false;
};
DepthHistory g_sceneDepth, g_shadowDepth, g_largeShadowDepth;

DepthHistory& DepthFor(const HostTexture& image) {
  if (!nx::shadowSize(image.width, image.height)) return g_sceneDepth;
  return image.width == 1024 ? g_largeShadowDepth : g_shadowDepth;
}
void ResolveSavedDepth(DepthHistory& history);

void RequireDepthOutput(HostTexture* image) {
  if (image && image->format == RenderFormat::R32_FLOAT) {
    auto& history = DepthFor(*image);
    if (image == history.saved.output) ResolveSavedDepth(history);
  }
}

// Preserve an outstanding resolve across attachment retirement.
void RetainSavedDepth(std::unique_ptr<HostTexture>& slot) {
  if (!slot) return;
  auto& history = DepthFor(*slot);
  if (slot.get() == history.saved.source) slot.swap(history.spare);
}
#endif

// Textures written by resolves, by guest physical base address and shape
// (ResolvedKey): different shapes can share an address, e.g. two shadow map
// sizes resolved to the same memory in one frame.
std::unordered_map<uint64_t, std::unique_ptr<HostTexture>> g_resolvedTextures;
// The latest resolve to each address, for a texture that views it with
// another shape or format.
std::unordered_map<uint32_t, HostTexture*> g_lastResolve;
// Resolves don't write guest memory, so the memory a resolve targets keeps
// its old bytes. When the CPU later writes there (a texture loaded into memory
// that was once a render target), the resolved textures for that address are
// stale and the guest texture is read instead.
struct ResolvedMemory {
  uint32_t size = 0;
  uint64_t hash = 0;
  uint64_t checkedFrame = ~0ull;
  uint64_t unlockStamp = 0;
  bool stale = false;
};
std::unordered_map<uint32_t, ResolvedMemory> g_resolvedMemory;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
nx::ResolvePages g_resolvePages;
#endif

// Framebuffers by attachment.
struct FramebufferKey {
  const HostTexture* colors[4] = {};
  const HostTexture* depth = nullptr;
  bool operator==(const FramebufferKey&) const = default;
};
struct FramebufferKeyHash {
  size_t operator()(const FramebufferKey& k) const {
    return XXH3_64bits(&k, sizeof(k));
  }
};
std::unordered_map<FramebufferKey, std::unique_ptr<RenderFramebuffer>, FramebufferKeyHash>
    g_framebuffers;

// The framebuffer last set on the command list (plume resumes it after
// barriers and copies end the render pass).
const RenderFramebuffer* g_boundFramebuffer = nullptr;

// Drops cached framebuffers that use a texture about to be freed.
void ForgetTexture(const HostTexture* texture) {
  // (the last resolve to an address, if it's this one: it's being freed)
  for (auto it = g_lastResolve.begin(); it != g_lastResolve.end();) {
    it = it->second == texture ? g_lastResolve.erase(it) : std::next(it);
  }
  for (auto it = g_framebuffers.begin(); it != g_framebuffers.end();) {
    const auto& key = it->first;
    if (std::find(std::begin(key.colors), std::end(key.colors), texture) != std::end(key.colors) ||
        key.depth == texture) {
      if (g_boundFramebuffer == it->second.get()) {
        g_boundFramebuffer = nullptr;
      }
      it = g_framebuffers.erase(it);
    } else {
      ++it;
    }
  }
}


// Formats ---------------------------------------------------------------------

RenderFormat ColorTargetFormat(uint32_t format) {
  switch (xenos::ColorRenderTargetFormat(format)) {
    case xenos::ColorRenderTargetFormat::k_8_8_8_8:
    case xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA:
      return RenderFormat::R8G8B8A8_UNORM;
    case xenos::ColorRenderTargetFormat::k_2_10_10_10:
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10:
      return RenderFormat::R16G16B16A16_UNORM;
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT:
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16:
    case xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT:
      return RenderFormat::R16G16B16A16_FLOAT;
    case xenos::ColorRenderTargetFormat::k_16_16:
      return RenderFormat::R16G16_SNORM;
    case xenos::ColorRenderTargetFormat::k_16_16_16_16:
      return RenderFormat::R16G16B16A16_SNORM;
    case xenos::ColorRenderTargetFormat::k_16_16_FLOAT:
      return RenderFormat::R16G16_FLOAT;
    case xenos::ColorRenderTargetFormat::k_32_FLOAT:
      return RenderFormat::R32_FLOAT;
    case xenos::ColorRenderTargetFormat::k_32_32_FLOAT:
      return RenderFormat::R32G32_FLOAT;
  }
  return RenderFormat::R8G8B8A8_UNORM;
}

// Test switches for #2 (AMD's Windows driver: the draws that sample the
// shadow map, a 16_16 resolve, cost 2-4 ms each there).
// NG2_TEST_SHADOW_FORMAT=float: 16_16 resolves kept as R16G16_FLOAT (the same
// range, less precision) instead of R16G16_SNORM. NG2_TEST_NO_BORDER=1: clamp
// to border samples as clamp to edge.
bool TestSwitch(const char* name, const char* value) {
  const char* v = std::getenv(name);
  bool on = v && std::strcmp(v, value) == 0;
  if (on) {
    REXLOG_INFO("video: test switch {}={}", name, value);
  }
  return on;
}
bool TestShadowFloat() {
  static const bool on = TestSwitch("NG2_TEST_SHADOW_FORMAT", "float");
  return on;
}
bool TestNoBorder() {
  static const bool on = TestSwitch("NG2_TEST_NO_BORDER", "1");
  return on;
}

// Even presents (#36, #46; on by default since 0.5.58, NG2_TEST_EVEN_PRESENT=0
// turns them off): a present that would follow the last by less than 90% of a
// refresh waits until then. With a frame's work near a
// refresh the game hands frames over in pairs (3 then 33 ms apart); this
// spreads them out so the display's queue doesn't run dry between them, at up
// to a frame of latency while it happens. The last part of the wait spins
// (Windows' sleeps are whole milliseconds).
void EvenOutPresent() {
  if (ng2::high_fps::IsVfrActive()) {
    return;
  }
  static const bool on = !TestSwitch("NG2_TEST_EVEN_PRESENT", "0");
  // (with V-Sync on: FIFO, Mailbox or Adaptive; off, the game runs uncapped
  // and this would cap it near the refresh rate)
  int32_t mode = REXCVAR_GET(present_mode);
  if (!on || !REXCVAR_GET(vsync) || (mode != 1 && mode != 2 && mode != 3)) {
    return;
  }
  static int64_t last = 0;
  const int64_t targetPeriodNs = ng2::high_fps::IsActive() ? 8'333'333 : 16'666'667;
  int64_t refresh = 0, period = targetPeriodNs;
  int64_t measured = 0;
  if (DisplayRefresh(&refresh, &measured) && measured > 4'000'000 && measured < 50'000'000) {
    // (a frame's: the whole refreshes nearest the target rate, 2 at 60 Hz on a 120 Hz panel)
    period = measured * std::clamp<int64_t>((targetPeriodNs + measured / 2) / measured, 1, 4);
  }
  int64_t now = SteadyNs();
  int64_t until = last + period * 9 / 10;
  if (last && now < until) {
    const int64_t waitNs = until - now;
    if (!ng2::high_fps::IsActive()) {
      // (60 FPS: the 0.9.6 wait, unchanged)
#if defined(_WIN32)
      constexpr int64_t kSpin = 1'500'000;
#else
      constexpr int64_t kSpin = 300'000;
#endif
      if (waitNs > kSpin) {
        std::this_thread::sleep_for(std::chrono::nanoseconds(waitNs - kSpin));
      }
    } else if (PreciseSleepAvailable()) {
      constexpr int64_t kSpin = 300'000;
      if (waitNs > kSpin) {
        PreciseSleepNs(waitNs - kSpin);
      }
    } else {
      constexpr int64_t kSpin = 1'500'000;
      if (waitNs > kSpin) {
        std::this_thread::sleep_for(std::chrono::nanoseconds(waitNs - kSpin));
      }
    }
    while (SteadyNs() < until) {
      std::this_thread::yield();
    }
  }
  last = SteadyNs();
}

void PaceVfrSleepUntilNs(int64_t targetNs) {
  const int64_t now = SteadyNs();
  const int64_t waitNs = targetNs - now;
  if (waitNs <= 0) {
    return;
  }
  constexpr int64_t kSpinNs = 300'000;
  if (waitNs > kSpinNs && PreciseSleepAvailable()) {
    PreciseSleepNs(waitNs - kSpinNs);
  } else if (waitNs > 1'500'000) {
    std::this_thread::sleep_for(std::chrono::nanoseconds(waitNs - 1'500'000));
  }
  while (SteadyNs() < targetNs) {
    std::this_thread::yield();
  }
}

// Tracks real-time VFR pacing telemetry (defined in detail::).
std::atomic<int64_t> g_vfrGpuFenceWaitNs{0};
int64_t g_vfrPaceNextNs = 0;
int64_t g_vfrPaceLastPeriodNs = 0;
int64_t g_vfrBypassLastNs = 0;
bool g_vfrPaceDirty = false;

void ResetVfrPaceState() {
  if (!g_vfrPaceDirty) {
    return;
  }
  g_vfrPaceDirty = false;
  g_vfrPaceNextNs = 0;
  g_vfrPaceLastPeriodNs = 0;
  g_vfrBypassLastNs = 0;
  g_vfrGpuFenceWaitNs.store(0, std::memory_order_relaxed);
  std::lock_guard lock(g_vfrTelemetryMutex);
  g_vfrTel.nextPaceNs = 0;
  g_vfrTel.fifoCapBypassed = false;
}

double CurrentDisplayModeHz() {
  double displayHz = ng2::video::DisplayModeHz();
  if (displayHz <= 0.0) {
    if (int64_t modeNs = ng2::video::ModeRefreshNs(); modeNs > 0) {
      displayHz = 1e9 / double(modeNs);
    }
  }
  return displayHz;
}

int64_t CurrentDisplayRefreshPeriodNs() {
  int64_t dummyRefresh = 0, measuredPeriod = 0;
  if (DisplayRefresh(&dummyRefresh, &measuredPeriod) &&
      measuredPeriod >= 1'000'000LL && measuredPeriod <= 50'000'000LL) {
    return measuredPeriod;
  }
  if (int64_t modeNs = ng2::video::ModeRefreshNs();
      modeNs >= 1'000'000LL && modeNs <= 50'000'000LL) {
    return modeNs;
  }
  const double hz = CurrentDisplayModeHz();
  return hz > 20.0 ? std::max<int64_t>(1'000'000LL, int64_t(1e9 / hz + 0.5)) : 0;
}

int32_t ConfiguredPresentMode() {
  int32_t mode = REXCVAR_GET(present_mode);
  if (!REXCVAR_GET(vsync) &&
      rex::cvar::GetFlagSource("present_mode") == rex::cvar::Source::kDefault) {
    mode = 0;
  }
  return std::clamp(mode, 0, 3);
}

bool VfrWantsMailbox(int32_t configuredMode) {
  if (!ng2::high_fps::IsVfrActive()) {
    return false;
  }
  if (configuredMode == 0) {
    return false;  // V-Sync Off stays Immediate
  }
  if (configuredMode == 2) {
    return true;   // User explicitly chose Mailbox
  }
  // Match Refresh (-2) always keeps FIFO: the display itself paces at its
  // refresh rate. Explicit FPS caps keep FIFO too so VRR/cap pacing drives
  // scanout directly with 3 images. Uncapped VFR on high-refresh displays uses
  // lightweight direct Mailbox (4 images) to avoid FIFO stalls.
  if (ng2::high_fps::VfrMatchRefresh() || ng2::high_fps::EffectiveVfrFpsLimit() > 0.0) {
    return false;
  }
  const double displayHz = CurrentDisplayModeHz();
  if (displayHz > 20.0 && displayHz <= 63.0) {
    return false;
  }
  return true;
}

int32_t DesiredPresentMode(int32_t configuredMode) {
  if (VfrWantsMailbox(configuredMode)) {
    return 2;
  }
  return configuredMode;
}

void EvenOutVfrBypassPresent() {
  // Enforce an anti-burst floor measured from completion of the last present()
  // so back-to-back ~0.15 ms bursts never occur (e.g. Borderless FIFO or Input
  // Latency Lowest relax), while reserving >= 2 ms (or 20%) headroom before the
  // next VBlank so DWM/driver wakeup jitter never sleeps past a refresh.
  const int64_t displayPeriodNs = CurrentDisplayRefreshPeriodNs();
  if (displayPeriodNs <= 0) {
    return;
  }
  const int64_t floorNs = std::max<int64_t>(
      displayPeriodNs / 2,
      displayPeriodNs - std::max<int64_t>(2'000'000LL, displayPeriodNs / 5));
  const int64_t now = SteadyNs();
  if (g_vfrBypassLastNs > 0) {
    const int64_t until = g_vfrBypassLastNs + floorNs;
    if (now < until) {
      PaceVfrSleepUntilNs(until);
    }
  }
}

bool PaceVfrPresent(bool isFifo, bool* passedPace) {
  g_vfrPaceDirty = true;
  const double capFps = ng2::high_fps::EffectiveVfrFpsLimit();
  const double displayHz = CurrentDisplayModeHz();
  // When V-Sync FIFO is active and VFR is uncapped or capped at/above the
  // display's refresh rate (e.g. 120 cap on 120.02 Hz), let hardware FIFO pace
  // the upper bound instead of running a competing fixed timer that drifts
  // across VBlank edges. EvenOutVfrBypassPresent() enforces a 90%-refresh
  // anti-burst floor right before present().
  const bool fifoBypass = isFifo && displayHz > 20.0 && (capFps <= 0.0 || capFps >= displayHz - 0.5);
  if (fifoBypass) {
    g_vfrPaceNextNs = 0;
    g_vfrPaceLastPeriodNs = 0;
    {
      std::lock_guard lock(g_vfrTelemetryMutex);
      g_vfrTel.nextPaceNs = 0;
      g_vfrTel.fifoPresent = true;
      g_vfrTel.fifoCapBypassed = true;
      if (passedPace && !*passedPace) {
        *passedPace = true;
        if (g_vfrTel.presentsBeforePace > 0) {
          g_vfrTel.presentsBeforePace--;
        }
      }
    }
    return true;
  }
  if (capFps <= 0.0) {
    g_vfrPaceNextNs = 0;
    g_vfrPaceLastPeriodNs = 0;
    g_vfrBypassLastNs = 0;
    std::lock_guard lock(g_vfrTelemetryMutex);
    g_vfrTel.nextPaceNs = 0;
    g_vfrTel.fifoPresent = isFifo;
    g_vfrTel.fifoCapBypassed = false;
    if (passedPace && !*passedPace) {
      *passedPace = true;
      if (g_vfrTel.presentsBeforePace > 0) {
        g_vfrTel.presentsBeforePace--;
      }
    }
    return false;
  }
  g_vfrBypassLastNs = 0;

  const int64_t targetPeriodNs = std::max<int64_t>(1'000'000LL, int64_t(1e9 / capFps + 0.5));
  if (targetPeriodNs != g_vfrPaceLastPeriodNs) {
    g_vfrPaceNextNs = 0;
    g_vfrPaceLastPeriodNs = targetPeriodNs;
  }
  const int64_t now = SteadyNs();
  // Re-anchor only for a genuine stall. Arriving a little late (<= maxLateNs)
  // must keep the grid: re-anchoring on ordinary wakeup jitter was the source
  // of the 10.5~10.75 ms step in the display interval.
  const int64_t maxLateNs = std::min<int64_t>(2'000'000LL, targetPeriodNs / 4);
  if (g_vfrPaceNextNs == 0 || now > g_vfrPaceNextNs + maxLateNs) {
    g_vfrPaceNextNs = now;
  }
  {
    std::lock_guard lock(g_vfrTelemetryMutex);
    g_vfrTel.nextPaceNs = g_vfrPaceNextNs;
    g_vfrTel.fifoPresent = isFifo;
    g_vfrTel.fifoCapBypassed = false;
  }
  const int64_t targetNs = g_vfrPaceNextNs;
  PaceVfrSleepUntilNs(targetNs);
  const int64_t wakeNs = SteadyNs();
  // Only a genuine stall re-anchors. With the pace after submit, the submit
  // itself takes up part of the grid slot, so compare the wake-up against the
  // target with the same small jitter tolerance as before - not against a
  // re-anchored point. A catch-up step has a floor of one display refresh
  // (+0.1 ms) so a FIFO/V RR panel doesn't put two presents on the same
  // vblank, but only for a real stall: applying it to ordinary jitter with a
  // cap just below refresh (117 on 120 Hz) pushes the next target past a
  // whole refresh and doubles the gap p99.
  if (wakeNs - targetNs > maxLateNs) {
    const int64_t displayPeriodNs = CurrentDisplayRefreshPeriodNs();
    const int64_t catchupNs = displayPeriodNs > 0
                                  ? std::max<int64_t>(targetPeriodNs, displayPeriodNs + 100'000LL)
                                  : targetPeriodNs;
    g_vfrPaceNextNs = wakeNs + catchupNs;
  } else {
    g_vfrPaceNextNs = targetNs + targetPeriodNs;
  }
  {
    std::lock_guard lock(g_vfrTelemetryMutex);
    if (passedPace && !*passedPace) {
      *passedPace = true;
      if (g_vfrTel.presentsBeforePace > 0) {
        g_vfrTel.presentsBeforePace--;
      }
    }
    g_vfrTel.nextPaceNs = g_vfrPaceNextNs;
  }
  return false;
}

// Host format for a resolve destination (a guest texture written by the GPU).
RenderFormat ResolveTextureFormat(xenos::TextureFormat format) {
  switch (format) {
    case xenos::TextureFormat::k_8_8_8_8:
    case xenos::TextureFormat::k_8_8_8_8_A:
    case xenos::TextureFormat::k_8_8_8_8_AS_16_16_16_16:
      return RenderFormat::R8G8B8A8_UNORM;
    case xenos::TextureFormat::k_2_10_10_10:
    // (the lens flare's sun test resolves its 1x1 counts into these: without
    // a host texture they were dropped and the flare read stale memory, #95)
    case xenos::TextureFormat::k_2_10_10_10_AS_16_16_16_16:
    case xenos::TextureFormat::k_16_16_16_16:
      return RenderFormat::R16G16B16A16_UNORM;
    case xenos::TextureFormat::k_16_16_16_16_FLOAT:
    case xenos::TextureFormat::k_16_16_16_16_EXPAND:
      return RenderFormat::R16G16B16A16_FLOAT;
    case xenos::TextureFormat::k_16_16:
      return TestShadowFloat() ? RenderFormat::R16G16_FLOAT : RenderFormat::R16G16_SNORM;
    case xenos::TextureFormat::k_16_16_FLOAT:
    case xenos::TextureFormat::k_16_16_EXPAND:
      return RenderFormat::R16G16_FLOAT;
    case xenos::TextureFormat::k_32_FLOAT:
    case xenos::TextureFormat::k_24_8:
    case xenos::TextureFormat::k_24_8_FLOAT:
      return RenderFormat::R32_FLOAT;
    case xenos::TextureFormat::k_32_32_FLOAT:
      return RenderFormat::R32G32_FLOAT;
    case xenos::TextureFormat::k_5_6_5:
      // (the game over screen keeps the last picture of play in one, #88:
      // without a host texture its resolves were lost and it read black)
      return RenderFormat::B5G6R5_UNORM;
    case xenos::TextureFormat::k_8:
      // (Ninja Cinema's Classic Film Filter keeps the last picture in one and
      // shows it on the frames it doesn't draw the scene: without a host
      // texture those frames were black, #123)
      return RenderFormat::R8_UNORM;
    default:
      return RenderFormat::UNKNOWN;
  }
}

// A guest target's sample count on the host: the antialiasing setting's for
// targets the game multisamples (at least the game's), none for the others.
RenderSampleCounts SampleCount(uint32_t msaa) {
  if ((msaa != 1 && msaa != 2) || g_antialiasing < 2) {
    return RenderSampleCount::COUNT_1;
  }
  uint32_t samples = std::max(g_antialiasing, msaa == 1 ? 2u : 4u);
  return samples >= 8   ? RenderSampleCount::COUNT_8
         : samples >= 4 ? RenderSampleCount::COUNT_4
                        : RenderSampleCount::COUNT_2;
}

// Render thread -----------------------------------------------------------------
//
// The game's render thread calls the hooks, which read guest memory (device
// state, constants, vertex and index data, textures) into upload memory
// there: the guest changes it right after. What goes to Vulkan (commands,
// descriptor writes, submits and presents) is queued instead, in order, and
// a thread of ours does it (NG2_RENDER_THREAD=0: at once, as before). The
// game thread stays at most a frame ahead: before it reuses a frame's upload
// memory it waits for that frame's submit and fence; only it waits on fences
// (plume's wait resets them). Anything that needs the GPU idle drains the
// queue first (Flush).

bool RenderThreadEnabled() {
  static const bool enabled = [] {
    const char* v = std::getenv("NG2_RENDER_THREAD");
    return !(v && v[0] == '0');
  }();
  return enabled;
}

// The render thread's current command list (the frame's, from its begin).
RenderCommandList* g_threadList = nullptr;
#ifdef NG2_NX_SMOKE
// Independent consumer-side sequence for checking producer decisions.
uint64_t g_checkedOp = 0;
#endif

// Queued work: each a callable stored in a chunked arena (no allocation per
// item), run with the frame's real command list.
class OpArena {
 public:
  using Run = void (*)(void* op, RenderCommandList* list);
  using Destroy = void (*)(void* op);
  struct Header {
    Run run;
    Destroy destroy;
    uint32_t size;  // header and op, aligned
  };

  template <typename F>
  std::decay_t<F>* Push(F&& f) {
    using T = std::decay_t<F>;
    constexpr uint32_t kAlign = 16;
    constexpr uint32_t size = (kHeaderSize + uint32_t(sizeof(T)) + kAlign - 1) & ~(kAlign - 1);
    static_assert(alignof(T) <= kAlign);
    uint8_t* at = Reserve(size);
    auto* header = reinterpret_cast<Header*>(at);
    header->run = [](void* op, RenderCommandList* list) { (*static_cast<T*>(op))(list); };
    header->destroy = [](void* op) { static_cast<T*>(op)->~T(); };
    header->size = size;
    auto* op = new (at + kHeaderSize) T(std::forward<F>(f));
    count_++;
    return op;
  }

  // Runs every op in order, then forgets them (the chunks are kept).
  void RunAll() {
    for (size_t c = 0; c < chunks_.size(); c++) {
      Chunk& chunk = chunks_[c];
      for (size_t at = 0; at < chunk.used;) {
        auto* header = reinterpret_cast<Header*>(chunk.data.get() + at);
        void* op = chunk.data.get() + at + kHeaderSize;
#ifdef NG2_NX_SMOKE
        if (nx::CompareNative()) ++g_checkedOp;
#endif
        header->run(op, g_threadList);
        header->destroy(op);
        at += header->size;
      }
      chunk.used = 0;
    }
    current_ = 0;
    count_ = 0;
  }

  size_t count() const { return count_; }

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  // Extend only the most recent operation in the producer's private
  // chunk. Never allocate another chunk or move a published header.
  template<class T>
  T* appendPart(void* op) {
    static_assert(std::is_trivially_destructible_v<T> && alignof(T) <= 16);
    constexpr uint32_t size = (sizeof(T) + 15u) & ~15u;
    auto& chunk = chunks_[current_];
    auto* end = chunk.data.get() + chunk.used;
    auto* raw = static_cast<uint8_t*>(op) - kHeaderSize;
    auto* header = reinterpret_cast<Header*>(raw);
    if (chunk.used + size > kChunkSize || raw + header->size != end) return nullptr;
    header->size += size;
    chunk.used += size;
    return new (end) T;
  }
#endif

 private:
  static constexpr uint32_t kHeaderSize = (sizeof(Header) + 15) & ~15u;
  static constexpr size_t kChunkSize = 256 << 10;
  struct Chunk {
    std::unique_ptr<uint8_t[]> data;
    size_t used = 0;
  };

  uint8_t* Reserve(uint32_t size) {
    while (current_ < chunks_.size() && chunks_[current_].used + size > kChunkSize) {
      current_++;
    }
    if (current_ == chunks_.size()) {
      Chunk chunk;
      chunk.data.reset(new uint8_t[kChunkSize]);  // (new is 16-byte aligned on x64)
      chunks_.push_back(std::move(chunk));
    }
    Chunk& chunk = chunks_[current_];
    uint8_t* at = chunk.data.get() + chunk.used;
    chunk.used += size;
    return at;
  }

  std::vector<Chunk> chunks_;
  size_t current_ = 0;
  size_t count_ = 0;
};

// NG2_PROFILE: how long the Render Commands thread ran batches (ns), and of
// that in the presents (ns, by part), logged once a second by the presents.
std::atomic<int64_t> g_renderBusyNs{0};
struct QueuedParticles;
struct ParticleDraw;
struct QueuedRigid;
class RenderThread {
 public:
  // At exit without DestroyHostDevice: let the thread go (joining could wait
  // on the driver; a joinable std::thread would terminate the process).
  ~RenderThread() {
    if (thread_.joinable()) {
      {
        std::lock_guard lock(mutex_);
        stop_ = true;
      }
      cv_.notify_one();
      thread_.detach();
    }
  }

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  // Producer only. Every intervening operation breaks adjacency, including
  // descriptor writes, framebuffer changes, internal draws and list resets.
  nx::DrawBindings<RenderViewport, RenderRect> lastDraw;
  // The last draw may be extended only before Send publishes the batch.
  QueuedParticles* lastParticles = nullptr;
  QueuedRigid* lastRigid = nullptr;
  template<class T> T* appendPart(QueuedRigid* op) {
    return op && op == lastRigid && batch_ ? batch_->appendPart<T>(op) : nullptr;
  }
  uint32_t* lastEffectEnd = nullptr;  // Same unpublished lifetime as lastParticles.
  void BreakAdjacency() {
    lastDraw.invalidate();
    lastParticles = nullptr;
    lastRigid = nullptr;
    lastEffectEnd = nullptr;
  }
#endif

  // On the game thread (under g_mutex): queued, sent on in batches.
  template <typename F>
  std::decay_t<F>* Push(F&& f) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    BreakAdjacency();
#endif
    if (!batch_) {
      batch_ = TakeBatch();
    }
    auto* op = batch_->Push(std::forward<F>(f));
    if (batch_->count() >= kBatchOps) {
      Send();
      return nullptr;
    }
    return op;
  }

  // The queued work so far to the thread.
  void Send() {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    lastParticles = nullptr;
    lastRigid = nullptr;
    lastEffectEnd = nullptr;
#endif
    if (!batch_ || batch_->count() == 0) {
      return;
    }
    {
      std::lock_guard lock(mutex_);
      if (stop_) {
        batch_.reset();  // after Stop: nothing runs it any more
        return;
      }
      queue_.push_back(std::move(batch_));
      if (!thread_.joinable()) {
        thread_ = std::thread([this] { Main(); });
      }
    }
    cv_.notify_one();
  }

  // Until everything queued has been done.
  void Flush() {
    Send();
    std::unique_lock lock(mutex_);
    idle_.wait(lock, [&] { return queue_.empty() && !busy_; });
  }

  void Stop() {
    Flush();
    {
      std::lock_guard lock(mutex_);
      stop_ = true;
    }
    cv_.notify_one();
    if (thread_.joinable()) {
      thread_.join();
    }
  }

  // Frames submitted by the thread (the game thread's frame count after each).
  std::atomic<uint64_t> submitted{0};
  std::mutex submitMutex;
  std::condition_variable submitCv;

 private:
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  // One operation now records an entire draw. Release small batches so
  // the render thread can still overlap the draw worker.
  static constexpr size_t kBatchOps = 32;
#else
  static constexpr size_t kBatchOps = 256;
#endif

  std::unique_ptr<OpArena> TakeBatch() {
    std::lock_guard lock(mutex_);
    if (!free_.empty()) {
      auto batch = std::move(free_.back());
      free_.pop_back();
      return batch;
    }
    return std::make_unique<OpArena>();
  }

  void Main() {
#if defined(__linux__)
    pthread_setname_np(pthread_self(), "Render Commands");
#endif
    while (true) {
      std::unique_ptr<OpArena> batch;
      {
        std::unique_lock lock(mutex_);
        cv_.wait(lock, [&] { return !queue_.empty() || stop_; });
        if (queue_.empty()) {
          return;
        }
        batch = std::move(queue_.front());
        queue_.pop_front();
        busy_ = true;
      }
      // (timed for NG2_PROFILE's log only)
      const bool timed = g_profile.enabled;
      auto runStart = timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
      batch->RunAll();
      if (timed) {
        g_renderBusyNs += std::chrono::duration_cast<std::chrono::nanoseconds>(
                              std::chrono::steady_clock::now() - runStart).count();
      }
      {
        std::lock_guard lock(mutex_);
        free_.push_back(std::move(batch));
        busy_ = false;
        if (queue_.empty()) {
          idle_.notify_all();
        }
      }
    }
  }

  std::unique_ptr<OpArena> batch_;
  std::mutex mutex_;
  std::condition_variable cv_, idle_;
  std::deque<std::unique_ptr<OpArena>> queue_;
  std::vector<std::unique_ptr<OpArena>> free_;
  bool busy_ = false, stop_ = false;
  std::thread thread_;
};
RenderThread g_renderThread;

// Frames handed to the thread (game thread) and their submits (the thread):
// a frame's slot is reused once its submit is in and its fence has passed.
uint64_t g_framesQueued = 0;
uint64_t g_submitTicket[NUM_FRAMES] = {};
// The thread found the swapchain out of date: the game thread rebuilds it
// with the GPU idle, at its next frame.
std::atomic<bool> g_resizeRequested{false};
// The swapchain presents without V-Sync (PresentsImmediately).
std::atomic<bool> g_presentsImmediately{false};

void FrameSubmitted() {
  {
    std::lock_guard lock(g_renderThread.submitMutex);
    g_renderThread.submitted.fetch_add(1, std::memory_order_release);
  }
  g_renderThread.submitCv.notify_all();
}

// The command list the hooks record into: every call is queued for the
// thread, its arguments copied.
class QueuedCommandList final : public RenderCommandList {
 public:
  template <typename F>
  void Op(F&& f) {
    g_renderThread.Push(std::forward<F>(f));
  }

  void begin() override {}
  void end() override {}
  void barriers(RenderBarrierStages stages, const RenderBufferBarrier* bufferBarriers,
                uint32_t bufferCount, const RenderTextureBarrier* textureBarriers,
                uint32_t textureCount) override {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    // The common case is a single transition. Keep the argument in the
    // command arena rather than allocating a vector on the worker.
    if (textureCount == 1 && !bufferCount) {
      Op([stages, barrier = *textureBarriers](RenderCommandList* l) {
        l->barriers(stages, nullptr, 0, &barrier, 1);
      });
      return;
    }
    if (bufferCount == 1 && !textureCount) {
      Op([stages, barrier = *bufferBarriers](RenderCommandList* l) {
        l->barriers(stages, &barrier, 1, nullptr, 0);
      });
      return;
    }
#endif
    std::vector<RenderBufferBarrier> buffers(bufferBarriers, bufferBarriers + bufferCount);
    std::vector<RenderTextureBarrier> textures(textureBarriers, textureBarriers + textureCount);
    Op([stages, buffers = std::move(buffers), textures = std::move(textures)](RenderCommandList* l) {
      l->barriers(stages, buffers.data(), uint32_t(buffers.size()), textures.data(),
                  uint32_t(textures.size()));
    });
  }
  void drawInstanced(uint32_t a, uint32_t b, uint32_t c, uint32_t d) override {
    Op([=](RenderCommandList* l) { l->drawInstanced(a, b, c, d); });
  }
  void drawIndexedInstanced(uint32_t a, uint32_t b, uint32_t c, int32_t d, uint32_t e) override {
    Op([=](RenderCommandList* l) { l->drawIndexedInstanced(a, b, c, d, e); });
  }
  void setPipeline(const RenderPipeline* p) override {
    Op([=](RenderCommandList* l) { l->setPipeline(p); });
  }
  void setBlendConstants(const float constants[4]) override {
    std::array<float, 4> c = {constants[0], constants[1], constants[2], constants[3]};
    Op([=](RenderCommandList* l) { l->setBlendConstants(c.data()); });
  }
  void setGraphicsPipelineLayout(const RenderPipelineLayout* p) override {
    Op([=](RenderCommandList* l) { l->setGraphicsPipelineLayout(p); });
  }
  void setGraphicsPushConstants(uint32_t range, const void* data, uint32_t offset,
                                uint32_t size) override {
    std::array<uint8_t, PUSH_CONSTANT_SIZE> bytes{};
    size = uint32_t(std::min<size_t>(size ? size : PUSH_CONSTANT_SIZE, bytes.size()));
    std::memcpy(bytes.data(), data, size);
    Op([=](RenderCommandList* l) { l->setGraphicsPushConstants(range, bytes.data(), offset, size); });
  }
  void setGraphicsDescriptorSet(RenderDescriptorSet* set, uint32_t index) override {
    Op([=](RenderCommandList* l) { l->setGraphicsDescriptorSet(set, index); });
  }
  void setIndexBuffer(const RenderIndexBufferView* view) override {
    std::optional<RenderIndexBufferView> copy;
    if (view) {
      copy = *view;
    }
    Op([=](RenderCommandList* l) { l->setIndexBuffer(copy ? &*copy : nullptr); });
  }
  void setViewports(const RenderViewport* viewports, uint32_t count) override {
    std::array<RenderViewport, 8> copy{};
    count = std::min<uint32_t>(count, 8);
    std::copy_n(viewports, count, copy.begin());
    Op([=](RenderCommandList* l) { l->setViewports(copy.data(), count); });
  }
  void setScissors(const RenderRect* rects, uint32_t count) override {
    std::array<RenderRect, 8> copy{};
    count = std::min<uint32_t>(count, 8);
    std::copy_n(rects, count, copy.begin());
    Op([=](RenderCommandList* l) { l->setScissors(copy.data(), count); });
  }
  void setFramebuffer(const RenderFramebuffer* framebuffer) override {
    Op([=](RenderCommandList* l) { l->setFramebuffer(framebuffer); });
  }
  void clearColor(uint32_t attachment, RenderColor color, const RenderRect* rects,
                  uint32_t count) override {
    std::vector<RenderRect> copy(rects, rects + (rects ? count : 0));
    Op([=, copy = std::move(copy)](RenderCommandList* l) {
      l->clearColor(attachment, color, copy.empty() ? nullptr : copy.data(), uint32_t(copy.size()));
    });
  }
  void clearDepthStencil(bool depth, bool stencil, float depthValue, uint32_t stencilValue,
                         const RenderRect* rects, uint32_t count) override {
    std::vector<RenderRect> copy(rects, rects + (rects ? count : 0));
    Op([=, copy = std::move(copy)](RenderCommandList* l) {
      l->clearDepthStencil(depth, stencil, depthValue, stencilValue,
                           copy.empty() ? nullptr : copy.data(), uint32_t(copy.size()));
    });
  }
  void copyBufferRegion(RenderBufferReference dst, RenderBufferReference src, uint64_t size) override {
    Op([=](RenderCommandList* l) { l->copyBufferRegion(dst, src, size); });
  }
  void copyTextureRegion(const RenderTextureCopyLocation& dst, const RenderTextureCopyLocation& src,
                         uint32_t x, uint32_t y, uint32_t z, const RenderBox* box) override {
    std::optional<RenderBox> boxCopy;
    if (box) {
      boxCopy = *box;
    }
    Op([=](RenderCommandList* l) { l->copyTextureRegion(dst, src, x, y, z, boxCopy ? &*boxCopy : nullptr); });
  }
  void resolveTextureRegion(const RenderTexture* dst, uint32_t x, uint32_t y,
                            const RenderTexture* src, const RenderRect* rect,
                            RenderResolveMode mode) override {
    std::optional<RenderRect> rectCopy;
    if (rect) {
      rectCopy = *rect;
    }
    Op([=](RenderCommandList* l) {
      l->resolveTextureRegion(dst, x, y, src, rectCopy ? &*rectCopy : nullptr, mode);
    });
  }

  // Not used by the renderer.
  [[noreturn]] static void Unused(const char* name) {
    REXLOG_ERROR("video: {} isn't queued for the render thread", name);
    std::abort();
  }
  void dispatch(uint32_t, uint32_t, uint32_t) override { Unused("dispatch"); }
  void traceRays(uint32_t, uint32_t, uint32_t, RenderBufferReference,
                 const RenderShaderBindingGroupsInfo&) override { Unused("traceRays"); }
  void setComputePipelineLayout(const RenderPipelineLayout*) override { Unused("setComputePipelineLayout"); }
  void setComputePushConstants(uint32_t, const void*, uint32_t, uint32_t) override { Unused("setComputePushConstants"); }
  void setComputeDescriptorSet(RenderDescriptorSet*, uint32_t) override { Unused("setComputeDescriptorSet"); }
  void setGraphicsRootDescriptor(RenderBufferReference, uint32_t) override { Unused("setGraphicsRootDescriptor"); }
  void setRaytracingPipelineLayout(const RenderPipelineLayout*) override { Unused("setRaytracingPipelineLayout"); }
  void setRaytracingPushConstants(uint32_t, const void*, uint32_t, uint32_t) override { Unused("setRaytracingPushConstants"); }
  void setRaytracingDescriptorSet(RenderDescriptorSet*, uint32_t) override { Unused("setRaytracingDescriptorSet"); }
  void setVertexBuffers(uint32_t, const RenderVertexBufferView*, uint32_t, const RenderInputSlot*) override { Unused("setVertexBuffers"); }
  void setDepthBias(float, float, float) override { Unused("setDepthBias"); }
  void copyBuffer(const RenderBuffer*, const RenderBuffer*) override { Unused("copyBuffer"); }
  void copyTexture(const RenderTexture*, const RenderTexture*) override { Unused("copyTexture"); }
  void resolveTexture(const RenderTexture*, const RenderTexture*) override { Unused("resolveTexture"); }
  void buildBottomLevelAS(const RenderAccelerationStructure*, RenderBufferReference,
                          const RenderBottomLevelASBuildInfo&) override { Unused("buildBottomLevelAS"); }
  void buildTopLevelAS(const RenderAccelerationStructure*, RenderBufferReference, RenderBufferReference,
                       const RenderTopLevelASBuildInfo&) override { Unused("buildTopLevelAS"); }
  void discardTexture(const RenderTexture*) override { Unused("discardTexture"); }
  void resetQueryPool(const RenderQueryPool* pool, uint32_t first, uint32_t count) override {
    g_renderThread.Push([=](RenderCommandList* l) { l->resetQueryPool(pool, first, count); });
  }
  void writeTimestamp(const RenderQueryPool* pool, uint32_t index) override {
    g_renderThread.Push([=](RenderCommandList* l) { l->writeTimestamp(pool, index); });
  }
};
QueuedCommandList g_queuedCommandList;

// Work that isn't a command (descriptor writes, the frame's begin and
// submit): queued with the rest, or done at once without the thread.
template <typename F>
void OnRenderThread(F&& f) {
  if (RenderThreadEnabled()) {
    g_renderThread.Push(std::forward<F>(f));
  } else {
    RenderCommandList* list = g_commandLists[g_frame].get();
    f(list);
  }
}

// A texture heap descriptor written in order with the commands that use it.
enum class PostSource : uint8_t { Other, Filter, Moments, Exposure, Unorm, Screen, LargeFilter, LargeMoments };
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
// Indexed by physical descriptor. Set every time an index is recycled,
// including for regular textures that don't come from a resolve.
std::array<PostSource, TEXTURE_DESCRIPTOR_COUNT> g_postSource{};
std::array<bool, SAMPLER_DESCRIPTOR_COUNT> g_exposureSampler{}, g_screenSampler{};
std::array<bool, SAMPLER_DESCRIPTOR_COUNT> g_unormSampler{}, g_momentSampler{};
// Track only the last complete vertical result. Rebinding a slot or
// writing the image revokes it. No ownership or guest state is changed.
uint32_t g_equalMoments = 0;
std::array<uint8_t, TEXTURE_DESCRIPTOR_COUNT> g_alphaRim{};
std::array<bool, TEXTURE_DESCRIPTOR_COUNT> g_blackMask{};
std::array<bool, TEXTURE_DESCRIPTOR_COUNT> g_positiveRGB{};
std::array<bool, SAMPLER_DESCRIPTOR_COUNT> g_wrapSampler{};
std::array<uint8_t, SAMPLER_DESCRIPTOR_COUNT> g_rimSampler{};

bool IsUnormColor(RenderFormat f) {
  return f == RenderFormat::R8G8B8A8_UNORM || f == RenderFormat::BC1_UNORM ||
         f == RenderFormat::BC2_UNORM || f == RenderFormat::BC3_UNORM;
}
#endif
void WriteTextureDescriptor(uint32_t index, RenderTexture* texture, RenderTextureView* view,
                            [[maybe_unused]] PostSource source = PostSource::Other) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (g_equalMoments == index) g_equalMoments = 0;
  g_postSource[index] = source;
  g_alphaRim[index] = nx::AlphaRim::none;
  g_blackMask[index] = false;
  g_positiveRGB[index] = false;
#endif
  OnRenderThread([=](RenderCommandList*) {
    g_textureDescriptorSet->setTexture(index, texture, RenderTextureLayout::SHADER_READ, view);
  });
}

// Frame -----------------------------------------------------------------------

// Under gamescope with the display holding a screen image longer than usual
// (the Quick Access Menu open over the game), the game gets a frame ahead of
// the display and then waits for it every frame: that wait beats against the
// game's own 60 Hz clock and the frames come in pairs, 6 then 28 ms apart.
// After 20 frames in a row each held up over 4 ms here, the vblank timer
// skips a step (DrainRequested, native_gpu.cpp): one frame stays up two
// refreshes and the queue is a frame shorter.
std::atomic<bool> g_drainRequest{false};
void NoteFrameWait(int64_t ns) {
  static uint32_t held = 0;
  held = ns > 4'000'000 ? held + 1 : 0;
  if (held >= 20) {
    held = 0;
    g_drainRequest.store(true, std::memory_order_relaxed);
  }
}

void ApplyResolveReadbacks(uint32_t frame);
bool ResolveReadbacksQueued(uint32_t frame);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
bool CompletePyramid(uint32_t frame);
void FlushResolveCopies();
void CloseBrightnessChain();
nx::ReadbackCut g_readbackCuts[NUM_FRAMES];
// Keep history after ApplyResolveReadbacks has emptied the old slot.
bool g_hadPyramid[NUM_FRAMES]{};
bool WaitForResolveCopies(uint32_t frame);
#endif

// noteWait: under gamescope, the wait counts toward a drain request
// (NoteFrameWait). Not the read-back wait at the end of Present: earlier in
// the frame, it is longer in a GPU-heavy scene without the game being ahead.

// The pacing sleep one pass took inside Present() - PaceVfrPresent,
// EvenOutVfrBypassPresent, EvenOutPresent. It is a wait, not work: the draw
// worker's work sample (avgSwapWorkNs, and the telemetry's drawWorkerWorkNs)
// subtracts it exactly as renderActiveWorkNs does, so a software-paced mode's
// capacity estimate is its work instead of the sleep it just did.
//
// Only accumulated when the pace sleep happens on the draw worker itself
// (!RenderThreadEnabled): with the render thread on, the lambda below runs
// there and a thread_local would land in the render thread's copy - never read,
// never cleared, and the worker's subtraction would silently be a no-op. In
// that configuration any back-pressure the pacing causes in the worker shows up
// in t_workerPassWaitNs (WaitForFrame), which is already subtracted.

void WaitForFrame(uint32_t frame, bool noteWait = true) {
  if (g_commandListPending[frame]) {
    StageTimer timer(Stage::kWait);
    int64_t waitStart = SteadyNs();
    if (RenderThreadEnabled()) {
      // Its submit first (only then has the fence been handed to the GPU).
      g_renderThread.Send();
      auto submitted = [ticket = g_submitTicket[frame]] {
        return g_renderThread.submitted.load(std::memory_order_acquire) >= ticket;
      };
      if (!submitted()) {
        std::unique_lock lock(g_renderThread.submitMutex);
        g_renderThread.submitCv.wait(lock, submitted);
      }
    }
    const int64_t fenceStart = SteadyNs();
    bool readbackOnly = false;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    // The submit ticket publishes the mid-list fence too. It can only
    // satisfy the guest read, never a drain or slot reclamation.
    readbackOnly = !noteWait && WaitForResolveCopies(frame);
    if (!readbackOnly) g_readbackCuts[frame] = {};
#endif
    if (!readbackOnly) g_queue->waitForCommandFence(g_commandFences[frame].get());
    const int64_t fenceWaitNs = std::max<int64_t>(0, SteadyNs() - fenceStart);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    if (!noteWait) nx::frameChecks.pressure.readback(fenceWaitNs);
    if (nx::perfEnabled) {
      g_frameStats.submitWaitNs += fenceStart - waitStart;
      g_frameStats.fenceNs += fenceWaitNs;
    }
#endif
    g_vfrGpuFenceWaitNs.store(fenceWaitNs, std::memory_order_relaxed);
    g_commandListPending[frame] = readbackOnly;
    ApplyResolveReadbacks(frame);
    const int64_t waitedNs = SteadyNs() - waitStart;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    if (nx::perfEnabled) {
      auto& p = g_pipelineStats;
      ++(noteWait ? p.slots : p.reads);
      (noteWait ? p.slotNs : p.readNs) += waitedNs;
      (noteWait ? p.slotFenceNs : p.readFenceNs) += fenceWaitNs;
      if (!noteWait)
        p.tails[p.frames] = {nx::workerSwap.attempt, g_gpuTiming[frame].attempt, waitedNs,
                             fenceStart - waitStart, fenceWaitNs, readbackOnly};
    }
#endif
    if (waitedNs > 0) {
      t_workerPassWaitNs += waitedNs;
    }
    if (UnderGamescope() && noteWait) {
      NoteFrameWait(waitedNs);
    }
  }
}

void WaitForGPU() {
  if (RenderThreadEnabled()) {
    g_renderThread.Flush();
  }
  for (uint32_t i = 0; i < NUM_FRAMES; i++) {
    WaitForFrame(i);
  }
}

RenderCommandList* CommandList();
void PrepareNullTextures();

// GPU timing (NG2_PROFILE): a mark's index in this frame's pool, or none.
uint32_t AllocGpuMark(GpuMark kind) {
  GpuTiming& t = g_gpuTiming[g_frame];
  // (the last two kept for the frame's present and end marks)
  uint32_t capacity = GpuMarkCapacity();
  uint32_t limit = kind == GpuMark::kPresentStart || kind == GpuMark::kFrameEnd ? capacity
                                                                                  : capacity - 2;
  if (!g_profile.enabled || !t.pool || t.count >= limit) {
    static bool logged = false;
    if (g_profile.perDraw && t.pool && !logged) {
      logged = true;
      REXLOG_WARN("video: over {} GPU timestamps in a frame: the rest of it isn't timed by draw",
                  limit);
    }
    return UINT32_MAX;
  }
  t.kinds.push_back(kind);
  return t.count++;
}
void WriteGpuMark(RenderCommandList* list, uint32_t frame, uint32_t index) {
  if (index != UINT32_MAX) {
    list->writeTimestamp(g_gpuTiming[frame].pool.get(), index);
  }
}
bool MarkGpu(GpuMark kind) {
  uint32_t index = AllocGpuMark(kind);
  if (index != UINT32_MAX) {
    WriteGpuMark(CommandList(), g_frame, index);
  }
  return index != UINT32_MAX;
}

// The slot's last frame's marks (its fence passed), into the profile.
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
uint32_t g_previousDrawCounts[nx::GpuStages::classes]{};
uint32_t g_previousEffects[nx::GpuStages::effects]{};
void MarkPhase(nx::GpuPhase phase) {
  if (!nx::perfEnabled || g_profile.enabled) return;
  auto& t = g_gpuTiming[g_frame];
  if (!t.pool) return;
  if (auto i = t.stages.mark(phase)) WriteGpuMark(CommandList(), g_frame, i);
}

#ifdef __SWITCH__
// Top-of-pipe reports use the same 16-byte deko3d counter layout as
// writeTimestamp. They can precede completion of the preceding frame.
void MarkQueueTop(RenderCommandList* list, unsigned frame, unsigned index) {
  auto* pool = static_cast<Deko3DQueryPool*>(g_gpuTiming[frame].transfer.get());
  if (pool && pool->block)
    dkCmdBufReportCounter(static_cast<Deko3DCommandList*>(list)->cmd,
                          DkCounter_TimestampPipelineTop,
                          dkMemBlockGetGpuAddr(pool->block) + uint64_t(index) * 16);
}
#endif

void LogDispatch(const GpuTiming& t) {
  const auto& d = t.dispatch;
  uint64_t begin = 0, end = 0, queueTop = 0, mainTop = 0;
  // Never wait on unwritten Vulkan queries. A Switch slot can also
  // report the front of the queue when there is no upload prologue.
#ifdef __SWITCH__
  if (t.transfer) {
    t.transfer->queryResults(d.prologue ? 4 : 3);
#else
  if (d.prologue && t.transfer) {
    t.transfer->queryResults(2);
#endif
    const auto* ns = t.transfer->getResults();
#ifdef __SWITCH__
    mainTop = ns[2];
    queueTop = d.prologue ? ns[3] : mainTop;
#endif
    if (d.prologue) {
      begin = ns[0];
      end = ns[1];
    }
  }
  static std::string rows;
  static unsigned n;
  nx::ReplayRows::row(rows, t.attempt, unsigned(d.prologue), d.acquireBegin, d.acquireEnd,
                      d.beforeClock, d.gpuClock, d.firstSubmit, d.returned,
                      queueTop, begin, end, mainTop, d.renderQueued, d.renderDequeued);
  if (++n == 8) {
    REXLOG_INFO("NG2 NX dispatch v1={}", rows);
    rows.clear();
    n = 0;
  }
}

void LogStages(const GpuTiming& t, const uint64_t* ns) {
  static std::string buffer;
  static uint32_t n = 0;
  static std::string probes;
  static std::string paths;
  static std::string coverage;
  static std::string effects;
  for (const auto& fx : t.stages.fx) {
    const auto i = fx.begin;
    if (!i || ns[i] < ns[0] || ns[i+1] < ns[i] || ns[i+1] > ns[1]) continue;
    if (!effects.empty()) effects += ',';
    fmt::format_to(std::back_inserter(effects), "{}/{:016x}/{:016x}/{}/{}/{}/{}/{}/{}/{}",
                   t.attempt, fx.pixel, fx.vertex, fx.texture, fx.count, fx.pick,
                   fx.commands, fx.draws, fx.scissorPixels, ns[i+1] - ns[i]);
#ifdef __SWITCH__
    // Poll once during normal slot retirement. Missing data is absent,
    // never zero. This counts overdraw, not unique pixels on the screen.
    uint64_t passed = 0;
    if (t.coverage && t.coverage->occlusionResults(t.stages.coverage[i] - 1, 1, &passed))
      fmt::format_to(std::back_inserter(effects), "/{}", passed);
#endif
  }
  if (std::any_of(t.stages.draws.begin(), t.stages.draws.end(), [](const auto& d) { return d.count; })) {
    if (!probes.empty()) probes += ',';
    fmt::format_to(std::back_inserter(probes), "{}", t.attempt);
    for (const auto& d : t.stages.draws) {
      const uint32_t i = d.begin;
      if (i && ns[i] >= ns[0] && ns[i] <= ns[i + 1] && ns[i + 1] <= ns[1]) {
#ifdef __SWITCH__
        uint64_t passed;
        if (t.coverage && t.stages.coverage[i] == nx::GpuStages::counters &&
            t.coverage->occlusionResults(nx::GpuStages::counters - 1, 1, &passed)) {
          if (!coverage.empty()) coverage += ',';
          const auto k = &d - t.stages.draws.data();
          fmt::format_to(std::back_inserter(coverage), "{}/{}/{}/{:016x}/{}/{}", t.attempt, k,
                         d.path ? d.path : "ordinary", d.pixel, ns[i+1]-ns[i], passed);
        }
#endif
        fmt::format_to(std::back_inserter(probes), "/{}:{}:{:016x}:{}", d.count, d.pick, d.pixel, ns[i + 1] - ns[i]);
        if (d.path) {
          if (!paths.empty()) paths += ',';
          fmt::format_to(std::back_inserter(paths), "{}/{}/{:016x}/{}", t.attempt, d.path, d.pixel,
                         ns[i+1] - ns[i]);
        }
      } else
        fmt::format_to(std::back_inserter(probes), "/{}:-", d.count);
    }
  }
  if (n) buffer += ',';
  fmt::format_to(std::back_inserter(buffer), "{}/{}", t.attempt, ns[1] - ns[0]);
  for (auto i : t.stages.index) {
    if (i && ns[i] >= ns[0] && ns[i] <= ns[1])
      fmt::format_to(std::back_inserter(buffer), "/{}", ns[i] - ns[0]);
    else
      buffer += "/-";
  }
  if (++n == 8) {
    REXLOG_INFO("NG2 NX stages attempt_ns={}", buffer);
    if (!probes.empty()) REXLOG_INFO("NG2 NX draws skin_mesh_blend_other={}", probes);
    if (!paths.empty()) REXLOG_INFO("NG2 NX remains attempt_path_ps_ns={}", paths);
    paths.clear();
    if (!coverage.empty()) REXLOG_INFO("NG2 NX coverage attempt_kind_path_ps_ns_samples={}", coverage);
    coverage.clear();
    if (!effects.empty()) REXLOG_INFO("NG2 NX fx groups={}", effects);
    effects.clear();
    probes.clear();
    buffer.clear();
    n = 0;
  }
}
#endif

void ReadGpuTiming(uint32_t frame) {
  GpuTiming& t = g_gpuTiming[frame];
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (t.attempt) {
    // Reclaim only after the normal fence. No extra submission or wait.
    // These two bottom-of-pipe timestamps bracket the main list, excluding
    // the transfer prologue and CPU-side present. Keep IDs across resizes.
    t.pool->queryResults(t.stages.used);
    const auto* ns = t.pool->getResults();
    static nx::GpuTimeline timeline;
    const auto gap = timeline.observe(t.attempt, ns[0], ns[1]);
    if (ns[0] && ns[1] >= ns[0]) {
      static std::string batch;
      static std::string between;
      static std::string milestones;
      // CPU timestamps are ordered relative to the swap request. GPU
      // timestamps are a separate clock. Never subtract across domains.
      if (t.queued && t.queued <= t.replay && t.replay <= t.finishBegin &&
          t.finishBegin <= t.finishEnd && t.finishEnd <= t.submit) {
        nx::ReplayRows::row(milestones, t.attempt, t.queued, t.replay - t.queued, t.finishBegin - t.queued,
                            t.finishEnd - t.queued, t.submit - t.queued, ns[0]);
      }
      static uint32_t count = 0;
      if (gap) nx::ReplayRows::row(between, t.attempt, *gap);
      if (auto i = t.stages.readback(); i && ns[i] >= ns[0] && ns[i] <= ns[1])
        nx::ReplayRows::row(batch, t.attempt, ns[1] - ns[0], ns[i] - ns[0]);
      else
        nx::ReplayRows::row(batch, t.attempt, ns[1] - ns[0]);
      LogDispatch(t);
      LogStages(t, ns);
      if (++count == 32) {
        REXLOG_INFO("NG2 NX gpu attempt_ns={}", batch);
        if (!between.empty()) REXLOG_INFO("NG2 NX gpu between_ns={}", between);
        if (!milestones.empty()) REXLOG_INFO("NG2 NX milestones attempt_ns={}", milestones);
        milestones.clear();
        between.clear();
        batch.clear();
        count = 0;
      }
    }
    t.attempt = 0;
    return;
  }
#endif
  if (!t.pool || t.count < 2) {
    t.count = 0;
    t.kinds.clear();
    return;
  }
  t.pool->queryResults(t.count);  // (the written ones: the rest would fail the read)
  const uint64_t* ns = t.pool->getResults();
  uint64_t start = ns[0], resolveStart = 0, presentStart = 0, resolves = 0;
  size_t pass = 0, draw = 0, resolve = 0;
  const std::string* resolveLabel = nullptr;
  uint64_t* passNs = nullptr;  // the pass the marks are in (its draws' marks included)
  for (uint32_t i = 0; i < t.count; i++) {
    uint64_t next = i + 1 < t.count ? ns[i + 1] : ns[i];
    uint64_t span = next > ns[i] ? next - ns[i] : 0;
    GpuMark kind = t.kinds[i];
    if (kind == GpuMark::kPass) {
      passNs = pass < t.passLabels.size() ? &g_profile.gpuPassNs[t.passLabels[pass++]] : nullptr;
    } else if (kind != GpuMark::kDraw && kind != GpuMark::kDrawEnd) {
      passNs = nullptr;
    }
    if (passNs) {
      *passNs += span;
    }
    // A draw's own time: its mark to the mark after it (kDrawEnd).
    if (t.kinds[i] == GpuMark::kDraw && draw < t.drawShaders.size()) {
      auto& [drawNs, draws] = g_profile.gpuDrawNs[t.drawShaders[draw++]];
      drawNs += span;
      draws++;
    }
    switch (t.kinds[i]) {
      case GpuMark::kResolveStart:
        resolveStart = ns[i];
        resolveLabel = resolve < t.resolveLabels.size() ? &t.resolveLabels[resolve] : nullptr;
        resolve++;
        break;
      case GpuMark::kResolveEnd:
        resolves += ns[i] - resolveStart;
        if (resolveLabel) {
          auto& [byNs, count] = g_profile.gpuResolveByNs[*resolveLabel];
          byNs += ns[i] - resolveStart;
          count++;
          resolveLabel = nullptr;
        }
        break;
      case GpuMark::kPresentStart: presentStart = ns[i]; break;
      case GpuMark::kFrameEnd:
        g_profile.gpuNs += ns[i] - start;
        g_profile.gpuPresentNs += presentStart ? ns[i] - presentStart : 0;
        g_profile.gpuResolveNs += resolves;
        g_profile.gpuFrames++;
        break;
      default: break;
    }
  }
  t.count = 0;
  t.kinds.clear();
  t.passLabels.clear();
  t.resolveLabels.clear();
  t.drawShaders.clear();
}

// The frame's pool reset and its start marked (once recording).
void BeginGpuTiming(uint32_t frame) {
  if (!g_profile.enabled) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    if (nx::perfEnabled) {
      auto& t = g_gpuTiming[frame];
      if (!t.pool) t.pool = g_device->createQueryPool(nx::GpuStages::capacity);
      if (t.pool) {
        t.dispatch = {};
#ifdef __SWITCH__
        if (!t.transfer) t.transfer = g_device->createQueryPool(4);
        OnRenderThread([frame](RenderCommandList* list) { MarkQueueTop(list, frame, 2); });
#else
        if (!t.transfer) t.transfer = g_device->createQueryPool(2);
#endif
        t.stages = {};
        t.stages.rotate(g_frameCount, g_previousDrawCounts);
        t.stages.rotateEffects(g_frameCount, g_previousEffects);
#ifdef __SWITCH__
        // The previous owner of this slot has passed the frame fence.
        // A missing optional pool leaves the normal timing probe intact.
        if (t.stages.sample) {
          if (!t.triedCoverage) {
            t.triedCoverage = true;
            t.coverage = g_device->createOcclusionQueryPool(nx::GpuStages::counters);
          }
          if (t.coverage) t.coverage->resetOcclusion(0, nx::GpuStages::counters);
        }
#endif
        CommandList()->resetQueryPool(t.pool.get(), 0, nx::GpuStages::capacity);
        WriteGpuMark(CommandList(), frame, 0);
      }
    }
#endif
    return;
  }
  GpuTiming& t = g_gpuTiming[frame];
  if (!t.pool) {
    t.pool = g_device->createQueryPool(GpuMarkCapacity());
  }
  CommandList()->resetQueryPool(t.pool.get(), 0, GpuMarkCapacity());
  MarkGpu(GpuMark::kFrameStart);
}

// The frame's start (its slot's GPU work waited for, its upload memory and
// freed textures reset) before anything is allocated or freed in it: a draw
// first after a present would otherwise put a texture the previous frame
// still uses in this slot's list, freed at once by the start that follows.
void BeginFrame() {
  if (!g_recording) {
    CommandList();
  }
}

// What a frame slot's last frame left, its drawing done: its uploads and the
// textures freed during it.
void ReclaimSlot(uint32_t slot) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  // Frame-local addresses expire. Immutable index pages have separate
  // storage and stay pinned until every referencing slot has retired.
  g_staticIndices.cache.retire(slot);
  g_packedIndices.pages.retire(slot);
  g_instanceMeshes.cache.retire(slot);
  g_skins.cache.retire(slot);
  g_nativeUV.cache.retire(slot);
  if (g_rest) g_rest->retire(slot);
  if (nx::perfEnabled) g_pipelineStats.retiredOmissions += g_frameCulls[slot].omitted;
  g_frameCulls[slot].omitted = 0;
  for (auto& entry : g_constantUploads) entry = {};
  g_unusedPixelConstants = {};
  g_lastShared = {};
  g_quadIndices = {};
  g_bindingWords[slot].reset();
  g_compactWords[slot].reset();
  g_prologueCopies[slot].clear();
  g_earlyPrologue[slot].clear();
#endif
  g_uploads[slot].Reset();
  g_copyUploads[slot].Reset();
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  g_idlePlanes.expire(g_frameCount);
#endif
  for (auto& texture : g_garbage[slot]) {
    g_descriptors.Free(texture->descriptor);
    ForgetTexture(texture.get());
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    // A real slot fence has completed. Preserve the actual layout and
    // view, never the guest cache entry, descriptor or upload ticket.
    if (texture->uploadPlane && texture->descriptor && texture->view &&
        texture->layout == RenderTextureLayout::SHADER_READ && !texture->prompts &&
        !texture->pendingReadback && !texture->savedFor && !texture->savedColor) {
      texture->descriptor = 0;
      texture->copyTicket = 0;
      g_idlePlanes.retire(std::move(texture), g_frameCount);
    }
#endif
  }
  g_garbage[slot].clear();
}

// Exclusive full screen (the swapchain takes the display, its presents
// flipped by it instead of composed by DWM): in high-FPS Frame Rate modes
// and Window Mode Fullscreen (fullscreen and exclusive_fullscreen). In
// Borderless never: AMD's driver otherwise takes the display for a window
// covering the screen, and screen capture (OBS, Game Bar, Discord) then sees
// black while the game has focus (#74). NG2_EXCLUSIVE (0: not asked, 1, 2:
// left to the driver, 3: never) over it. Decided again between frames.
int ExclusiveMode() {
#if defined(_WIN32)
  static const char* forced = std::getenv("NG2_EXCLUSIVE");
  if (forced && forced[0]) {
    return std::clamp(std::atoi(forced), 0, 3);
  }
  if (!rex::cvar::Query<bool>("fullscreen")) {
    return 0;
  }
  if (!rex::cvar::Query<bool>("exclusive_fullscreen")) {
    return 3;
  }
  return ng2::high_fps::Enabled() ? 1 : 0;
#else
  return 0;
#endif
}
int g_exclusiveMode = 0;  // the swapchain's (game thread)
// The swapchain's mode set to ExclusiveMode's; true if it changed (made
// again at the next resize).
bool UpdateExclusiveMode() {
  int mode = ExclusiveMode();
  if (!g_swapChain || mode == g_exclusiveMode) {
    return false;
  }
  REXLOG_INFO("video: exclusive full screen {}",
              mode == 3 ? "never" : mode ? "asked for" : "off");
  g_exclusiveMode = mode;
  g_swapChain->setFullScreenExclusive(mode);
  return true;
}

uint32_t SwapChainImages();
uint32_t g_lastFrameSlots = 0;
uint32_t g_lastSwapChainImages = 0;

void SyncFrameSlots() {
  uint32_t slots = FrameSlots();
  uint32_t images = SwapChainImages();
  if (g_lastFrameSlots == 0) {
    g_lastFrameSlots = slots;
  } else if (slots != g_lastFrameSlots) {
    WaitForGPU();
    if (slots < g_lastFrameSlots) {
      for (uint32_t s = slots; s < NUM_FRAMES; s++) {
        ReclaimSlot(s);
      }
      if (g_frame >= slots) {
        g_frame = 0;
      }
    }
    g_lastFrameSlots = slots;
  }
  if (g_lastSwapChainImages == 0) {
    g_lastSwapChainImages = images;
  } else if (images != g_lastSwapChainImages && g_swapChain) {
    WaitForGPU();
    g_swapChain->setTextureCount(images);
    g_swapChain->setAcquireInShortWaits(false);
    g_swapChain->setPresentMode(RenderPresentMode(DesiredPresentMode(ConfiguredPresentMode())));
    g_resizeRequested = true;
    g_lastSwapChainImages = images;
  }
}

RenderCommandList* CommandList() {
  if (!g_recording) {
    SyncFrameSlots();
    if (UpdateExclusiveMode()) {
      g_resizeRequested = true;  // (Borderless from Fullscreen: no resize of its own)
    }
    if (g_resizeRequested.load()) {
      WaitForGPU();  // (queued presents may raise it again: cleared after)
      g_resizeRequested.store(false);
      g_swapChainFramebuffers.clear();
      g_swapChainValid = g_swapChain->resize();
    }
    WaitForFrame(g_frame);
    ReadGpuTiming(g_frame);
    g_boundFramebuffer = nullptr;
    ReclaimSlot(g_frame);
    uint32_t frame = g_frame;
    if (RenderThreadEnabled()) {
      g_renderThread.Push([frame](RenderCommandList*) {
        g_threadList = g_commandLists[frame].get();
        g_threadList->begin();
      });
    } else {
      g_commandLists[g_frame]->begin();
    }
    g_recording = true;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    g_imageOrder.begin();
#ifdef NG2_NX_SMOKE
    g_smokeBegin = ++g_smokeOrder;
#endif
    g_streamStart = g_streamWork.load(std::memory_order_relaxed) ? SteadyNs() : 0;
#endif
    BeginGpuTiming(g_frame);
    PrepareNullTextures();
  }
  return RenderThreadEnabled() ? static_cast<RenderCommandList*>(&g_queuedCommandList)
                               : g_commandLists[g_frame].get();
}

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
nx::CopyOrder g_copyOrder;
void TrackCopy(HostTexture& src, HostTexture& dst) {
  src.copyTicket = dst.copyTicket = g_copyOrder.record(g_frameCount);
}
#endif

void Transition(HostTexture& texture, RenderTextureLayout layout) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  // BindFramebuffer calls us even when the layout has not changed.
  // A draw, a partial clear, or a copy must revoke the proof first.
  if (texture.uniformShadow && layout != RenderTextureLayout::SHADER_READ) {
    texture.uniformShadow = false;
    if (texture.descriptor == g_equalMoments) g_equalMoments = 0;
  }
  // A repeated read may be an untracked screenshot/readback command.
  // Discard the old hint until a new paired copy is explicitly recorded.
  if ((layout == RenderTextureLayout::COPY_SOURCE || layout == RenderTextureLayout::RESOLVE_SOURCE) &&
      texture.layout == layout) texture.copyTicket = 0;
  // Read-only uses may precede the copy. Snapshot before every write,
  // including a second render pass that keeps the same layout.
  if (texture.pendingReadback && layout != RenderTextureLayout::SHADER_READ &&
      layout != RenderTextureLayout::COPY_SOURCE) FlushResolveCopies();
#endif
  // A copy or resolve into a texture that was the last one's destination too
  // still needs a barrier: without it the earlier write (often the previous
  // frame's, a resolve redone each frame) can land after this one, and the
  // texture holds an old picture for that frame (flicker where the GPU runs
  // frames overlapped; the synchronization validation's write-after-write).
  bool rewrite = texture.layout == layout && (layout == RenderTextureLayout::COPY_DEST ||
                                              layout == RenderTextureLayout::RESOLVE_DEST);
  if (texture.layout != layout || rewrite) {
    if (g_profile.enabled) g_profile.barriers++;
    RenderBarrierStages stages = RenderBarrierStage::GRAPHICS | RenderBarrierStage::COPY;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    // deko3d Full orders all prior commands. Once one side has paid for
    // the copy, keep the second side's graphics barrier and invalidation.
    // The hosted oracle continues to perform the original Vulkan barriers.
    auto graphics = [](RenderTextureLayout state) {
      using L = RenderTextureLayout;
      return state == L::COLOR_WRITE || state == L::DEPTH_WRITE ||
             state == L::DEPTH_READ || state == L::SHADER_READ;
    };
    const bool ordered = (texture.layout == RenderTextureLayout::COPY_SOURCE ||
                          texture.layout == RenderTextureLayout::COPY_DEST ||
                          texture.layout == RenderTextureLayout::RESOLVE_SOURCE ||
                          texture.layout == RenderTextureLayout::RESOLVE_DEST) && graphics(layout) &&
                         g_copyOrder.graphicsOnly(g_frameCount, texture.copyTicket);
    texture.copyTicket = 0;
    // plume emits Full for either copy layout and for transitions
    // crossing out of an unordered copy. A merged Full still precedes
    // the next GPU command. Preserve every cache invalidation.
    if (ordered && nx::perfEnabled) ++g_pipelineStats.copyCovered;
    if (!((graphics(texture.layout) || ordered) && graphics(layout))) {
      g_copyOrder.full(g_frameCount);
      if (nx::perfEnabled && (layout == RenderTextureLayout::COPY_DEST ||
                              layout == RenderTextureLayout::RESOLVE_DEST))
        ++g_pipelineStats.copyWrites;
    }
#ifdef __SWITCH__
    if ((graphics(texture.layout) || ordered) && graphics(layout)) stages = RenderBarrierStage::GRAPHICS;
#endif
#endif
    auto* list = CommandList();
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    // deko3d has no image layouts. Only a preceding image invalidate
    // *after* the last framebuffer write can order this sample. Keep
    // every copy, depth and read-to-write transition as before.
    if (layout == RenderTextureLayout::SHADER_READ) {
      const bool color = texture.layout == RenderTextureLayout::COLOR_WRITE;
      const bool skip = color && g_imageOrder.covered(texture.colorTicket) &&
                        !texture.pendingReadback && !g_profile.enabled && !g_traceFile && nx::NativeEnabled();
      if (skip) {
        if (nx::perfEnabled) ++g_pipelineStats.colorCovered;
#ifdef __SWITCH__
        if (RenderThreadEnabled()) g_renderThread.BreakAdjacency();
        texture.layout = layout;
        return;
#else
        // Vulkan still needs the actual layout transition. Check the
        // decision against command positions, ignoring omitted barriers.
        if (nx::CompareNative()) {
          static uint64_t checks;
          nx::Compared("color-order", checks, texture.smokeColorWrite > g_smokeBegin &&
                       texture.smokeColorWrite < g_smokeImage);
        }
#endif
      } else {
        g_imageOrder.invalidate();
#ifdef NG2_NX_SMOKE
        g_smokeImage = ++g_smokeOrder;
#endif
      }
    }
#endif
    list->barriers(stages, RenderTextureBarrier(texture.texture.get(), layout));
    texture.layout = layout;
  }
}

void SetDescriptor(HostTexture& texture) {
  if (texture.descriptor == 0) {
    texture.descriptor = g_descriptors.Allocate();
  }
  if (texture.descriptor != 0) {
    if (!texture.view) {
      RenderTextureViewDesc viewDesc;
      viewDesc.format = texture.format;
      viewDesc.dimension = RenderTextureViewDimension::TEXTURE_2D;
      viewDesc.mipLevels = 1;
      texture.view = texture.texture->createTextureView(viewDesc);
    }
    PostSource source = PostSource::Other;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    if (texture.halfScale == 2) {
      if (texture.width == 512 && texture.height == 512)
        source = texture.format == RenderFormat::R16G16_SNORM ? PostSource::Moments : PostSource::Filter;
      else if (texture.width == 1024 && texture.height == 1024 &&
               texture.samples == RenderSampleCount::COUNT_1 && texture.view) {
        if (texture.format == RenderFormat::R16G16_SNORM) source = PostSource::LargeMoments;
        else if (texture.format == RenderFormat::R32_FLOAT || texture.format == RenderFormat::D32_FLOAT_S8_UINT)
          source = PostSource::LargeFilter;
      } else if (texture.width == 1 && texture.height == 1 && texture.samples == RenderSampleCount::COUNT_1 &&
               texture.format == RenderFormat::R32_FLOAT && texture.view)
        source = PostSource::Exposure;
    }
    // This view exposes level zero only, also at a scaled resolution.
    if (source == PostSource::Other && texture.view && texture.samples == RenderSampleCount::COUNT_1)
      source = PostSource::Screen;
#endif
    WriteTextureDescriptor(texture.descriptor, texture.texture.get(), texture.view.get(), source);
  }
}

// Render targets --------------------------------------------------------------

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
nx::FocusHistory g_focusHistory;
std::unique_ptr<HostTexture> g_focusSpare;

// The resolve already owns the finished image. D3D also preserves it
// in EDRAM unless cleared. Supply that second copy only on demand, or
// before the resolved image changes. All commands still use the same list.
void RestoreSurface(HostTexture& surface, bool discard = false) {
  auto* saved = surface.savedColor;
  if (!saved) return;
  surface.savedColor = nullptr;
  saved->savedFor = nullptr;
  const bool mirrored = std::exchange(surface.mirrored, false);
  if (discard) {
    if (nx::perfEnabled) ++g_pipelineStats.targetSwaps;
    return;
  }
  if (surface.width == 1280 && surface.height == 720 && surface.format == RenderFormat::R8G8B8A8_UNORM)
    g_focusHistory.restored(g_frameCount);
  if (mirrored) {
    if (nx::perfEnabled) ++g_pipelineStats.focusHits;
    return;
  }
  const bool sampled = saved->layout == RenderTextureLayout::SHADER_READ;
  Transition(*saved, RenderTextureLayout::COPY_SOURCE);
  Transition(surface, RenderTextureLayout::COPY_DEST);
  CommandList()->copyTextureRegion(RenderTextureCopyLocation::Subresource(surface.texture.get()),
                                   RenderTextureCopyLocation::Subresource(saved->texture.get()));
  TrackCopy(*saved, surface);
  // A cached descriptor lookup may skip the next transition.
  if (sampled) Transition(*saved, RenderTextureLayout::SHADER_READ);
  if (nx::perfEnabled) ++g_pipelineStats.restored;
}
#endif

// The host texture for a guest D3DSurface (render target or depth/stencil),
// created on first use.
HostTexture* GetSurface(uint32_t surface, bool depth, std::unique_ptr<HostTexture>** owner = nullptr,
                        [[maybe_unused]] bool deferRestore = false) {
  if (!surface) {
    return nullptr;
  }
  const auto& addressSpace = guest::GetBases();
  // Texture-level surfaces (Common bit 30) aren't EDRAM targets.
  if (addressSpace.Load32(surface) & 0x40000000) {
    return nullptr;
  }
  uint32_t info = addressSpace.Load32(surface + 28);
  uint32_t dims = addressSpace.Load32(surface + 36);
  const uint32_t samples = addressSpace.Load16(surface + 24) & 3;
  const uint32_t guestFormat = (info >> 16) & (depth ? 1 : 0xF);
  auto use = [&](std::unique_ptr<HostTexture>& slot) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    if (slot->savedColor && !deferRestore) RestoreSurface(*slot);
#endif
    if (owner) *owner = &slot;
    // 2_10_10_10_FLOAT and its 16_16_16_16 view hold 7e3 color (ResolveByDraw).
    slot->float7e3 = !depth && (guestFormat == 3 || guestFormat == 12);
    return slot.get();
  };
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  const auto tag = g_surfaceBindings.key(info, dims, samples, depth);
  auto* recent = nx::NativeEnabled() ? g_surfaceBindings.find(tag) : nullptr;
  if (recent && *recent && !nx::CompareNative()) return use(*recent);
#endif
  SurfaceKey key;
  key.edramBase = info & 0xFFF;
  // By host format: guest formats that share a host one (2_10_10_10_FLOAT and
  // its AS_16_16_16_16 view, the two depth formats) are the same EDRAM data
  // drawn and resolved through either.
  key.format = depth ? 0x100 : uint32_t(ColorTargetFormat(guestFormat));
  key.width = ((dims >> 18) & 0x3FFF) + 1;
  key.height = ((dims >> 3) & 0x7FFF) + 1;
  key.msaa = samples;
  if (key.width > 4096 || key.height > 4096) {
    // No target is near this big: a surface read wrong (one would lose the GPU).
    static uint32_t logged = 0;
    if (logged++ < 4) {
      REXLOG_WARN("video: ignored a {} target {}x{} (surface {:#x})", depth ? "depth" : "color",
                  key.width, key.height, surface);
    }
    return nullptr;
  }

  auto& slot = g_surfaces[key];
#ifdef NG2_NX_SMOKE
  if (recent && nx::CompareNative()) {
    static uint64_t checks;
    nx::Compared("surface-owner", checks, recent == &slot);
  }
#endif
  if (!slot) {
    auto host = std::make_unique<HostTexture>();
    // Small targets at 1x whatever the render scale: they hold counts or
    // blurred copies, not pictures. The lens flare's sun test (#95) adds a
    // point per texel of its 80x45 test into 1x1 targets and the next pass
    // reads their texel back: scaled, a point lit one of the N x N host pixels
    // (at an even scale the one before the centre) and the read took another,
    // so the sun counted as hidden and the flare never showed above 1x. The
    // bloom chain (280x146, 282x148, 186x97, 186x146, then 64x64 down to 1x1)
    // samples with offsets made for its guest size: scaled, its taps landed
    // on a grid (#118). Xenia Edge's draw_resolution_scale_threshold keeps targets
    // up to 320 wide at 1x for the same reason; the height limit leaves the
    // tall 280x584 and 320x720 ones scaled. The game's own 256x128 pass with
    // depth has a 256x128 depth target, so both stay at the same scale.
    // Except the 256x128 pass (#136): the water's reflection, which the
    // water samples point by point. At 1x under a scaled picture its texels
    // were several pixels wide and snapped from frame to frame as the camera
    // turned: patches of the reflection flickered (blocks popping in a slow
    // pan at Chapter 5's canal 0.26%, scaled 0.02%). Its depth target is
    // 256x128 too, so both stay at the same scale. NG2_SCALE_REFLECTION=0:
    // at 1x again.
    static const bool scaleReflection = [] {
      const char* v = std::getenv("NG2_SCALE_REFLECTION");
      return !(v && *v == '0');
    }();
    // (base_resolution_720p: its bloom chain is 320x180 and 322x182, up to 400)
    const uint32_t small = ::ng2::Base720p() ? 400 : 320;
    host->halfScale = key.width <= small && key.height <= small &&
                          !(scaleReflection && key.width == 256 && key.height == 128)
                      ? 2
                  : FinalTarget(key.width, key.height) ? g_finalScale
                                                       : g_resolutionScale;
    host->width = HostCoord(key.width, host->halfScale);
    host->height = HostCoord(key.height, host->halfScale);
    host->samples = SampleCount(key.msaa);
    host->format = depth ? RenderFormat::D32_FLOAT_S8_UINT : ColorTargetFormat(guestFormat);
    RenderTextureDesc desc = RenderTextureDesc::Texture2D(
        host->width, host->height, 1, host->format,
        depth ? RenderTextureFlag::DEPTH_TARGET : RenderTextureFlag::RENDER_TARGET);
    desc.multisampling.sampleCount = host->samples;
    host->texture = g_device->createTexture(desc);
    if (!host->texture) {
      // Out of video memory, most likely at a high render scale. (No empty
      // entry left: the render scale's rebuild walks them. Logged once per
      // size and scale: each draw asks again.)
      static std::set<uint64_t> failed;
      static uint32_t failedScale = 0;
      if (failedScale != host->halfScale) {
        failed.clear(), failedScale = host->halfScale;
      }
      if (failed.insert(uint64_t(host->width) << 32 | host->height).second) {
        REXLOG_ERROR("video: no {}x{} render target", host->width, host->height);
      }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
      g_surfaceBindings.invalidate();
#endif
      g_surfaces.erase(key);
      return nullptr;
    }
    REXLOG_INFO("video: {} target {}x{} edram {:#x} format {} msaa {} (scale {})",
                depth ? "depth" : "color", key.width, key.height, key.edramBase, guestFormat,
                key.msaa, ScaleOf(host->halfScale));
    slot = std::move(host);
  }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (nx::NativeEnabled()) g_surfaceBindings.remember(tag, slot);
#endif
  return use(slot);
}

// Binds colors[0..colorCount) (no gaps) and depth.
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
inline void NoteColorWrite(HostTexture& target) {
  target.colorTicket = g_imageOrder.write();
#ifdef NG2_NX_SMOKE
  target.smokeColorWrite = ++g_smokeOrder;
#endif
}
#endif

void BindFramebuffer(HostTexture* const* colors, uint32_t colorCount, HostTexture* depth) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  // Subsequent draws and partial clears must see the original attachment.
  // Snapshot its old contents before they can be changed.
  if (depth) {
    auto& history = DepthFor(*depth);
    if (depth == history.saved.source) ResolveSavedDepth(history);
  }
#endif
  FramebufferKey key;
  for (uint32_t i = 0; i < colorCount; i++) {
    key.colors[i] = colors[i];
  }
  key.depth = depth;
  auto& framebuffer = g_framebuffers[key];
#ifdef NG2_NX_SMOKE
  const bool created = !framebuffer;
#endif
  if (!framebuffer) {
    const RenderTexture* attachments[4] = {};
    for (uint32_t i = 0; i < colorCount; i++) {
      attachments[i] = colors[i]->texture.get();
    }
    RenderFramebufferDesc desc;
    desc.colorAttachments = colorCount ? attachments : nullptr;
    desc.colorAttachmentsCount = colorCount;
    desc.depthAttachment = depth ? depth->texture.get() : nullptr;
    framebuffer = g_device->createFramebuffer(desc);
  }
  for (uint32_t i = 0; i < colorCount; i++) {
    Transition(*colors[i], RenderTextureLayout::COLOR_WRITE);
  }
  if (depth) {
    Transition(*depth, RenderTextureLayout::DEPTH_WRITE);
  }
  if (g_boundFramebuffer != framebuffer.get()) {
    if (g_profile.enabled) g_profile.passes++;
    if (uint32_t mark = AllocGpuMark(GpuMark::kPass); mark != UINT32_MAX) {
      const HostTexture* first = colorCount ? colors[0] : depth;
      g_gpuTiming[g_frame].passLabels.push_back(
          first ? fmt::format("{}x{} fmt {} x{}, {} colors{}", first->width, first->height,
                              int(first->format), int(first->samples), colorCount,
                              depth ? ", depth" : "")
                : std::string("none"));
      WriteGpuMark(CommandList(), g_frame, mark);
    }
    CommandList()->setFramebuffer(framebuffer.get());
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    // A new depth allocation can reuse the last GPU address. deko3d
    // invalidates on address changes and plume handles depth copies.
    // Handle the first bind of each physical image here, in list order.
    if (depth && !depth->depthBound) {
      depth->depthBound = true;
#ifdef __SWITCH__
      if (Deko3DGetOptions().zcull) {
        auto reset = [](RenderCommandList* list) { Deko3DInvalidateZcull(list); };
        if (RenderThreadEnabled()) g_renderThread.Push(reset);
        else reset(CommandList());
      }
#elif defined(NG2_NX_SMOKE)
      if (nx::CompareNative()) {
        static uint64_t checks;
        nx::Compared("depth-first-bind", checks, created && depth->texture &&
                     depth->format == RenderFormat::D32_FLOAT_S8_UINT &&
                     depth->layout == RenderTextureLayout::DEPTH_WRITE);
      }
#endif
    }
#endif
    g_boundFramebuffer = framebuffer.get();
  }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  // A cached framebuffer can receive new draws or partial clears.
  // Stamp all attachments after transitioning the entire set.
  for (uint32_t i = 0; i < colorCount; ++i) NoteColorWrite(*colors[i]);
#endif
}

void BindFramebuffer(HostTexture* color, HostTexture* depth) {
  BindFramebuffer(&color, color ? 1 : 0, depth);
}

uint64_t ResolvedKey(uint32_t address, const xenos::xe_gpu_texture_fetch_t& fetch) {
  uint32_t data[4] = {address, uint32_t(fetch.size_2d.width), uint32_t(fetch.size_2d.height),
                      uint32_t(ResolveTextureFormat(fetch.format))};
  return XXH3_64bits(data, sizeof(data));
}

// Host texture backing a guest texture written by resolves.
// scale: the source's, so the copy is pixel for pixel.
uint64_t ResolvedMemoryHash(uint32_t address, uint32_t size, uint64_t previous = 0);

// Allocation and view creation alone do not bind an address or change
// the resolve history. Only a real guest resolve publishes a destination.
std::unique_ptr<HostTexture> AllocateResolve(uint32_t width, uint32_t height, uint32_t scale,
                                             xenos::TextureFormat guestFormat) {
  auto format = ResolveTextureFormat(guestFormat);
  auto host = std::make_unique<HostTexture>();
  host->halfScale = scale;
  host->width = HostCoord(width, scale);
  host->height = HostCoord(height, scale);
  host->format = format;
  host->texture = g_device->createTexture(RenderTextureDesc::Texture2D(
      host->width, host->height, 1, format, RenderTextureFlag::RENDER_TARGET));
  if (!host->texture) return nullptr;
  // Depth textures, and k_8's (#123), read their single channel
  // everywhere, as Xenos does.
  if (guestFormat == xenos::TextureFormat::k_24_8 ||
      guestFormat == xenos::TextureFormat::k_24_8_FLOAT || guestFormat == xenos::TextureFormat::k_8) {
    RenderTextureViewDesc viewDesc = RenderTextureViewDesc::Texture2D(format);
    viewDesc.mipLevels = 1;
    viewDesc.componentMapping = RenderComponentMapping(RenderSwizzle::R, RenderSwizzle::R,
                                                       RenderSwizzle::R, RenderSwizzle::R);
    host->view = host->texture->createTextureView(viewDesc);
  }
  SetDescriptor(*host);
  return host;
}

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
std::unique_ptr<HostTexture> TakeShadowResolve(uint32_t width, uint32_t height, uint32_t scale,
                                               xenos::TextureFormat format);
#endif

HostTexture* GetResolveDestination(uint32_t address, const xenos::xe_gpu_texture_fetch_t& fetch,
                                   uint32_t scale) {  // (in halves)
  RenderFormat format = ResolveTextureFormat(fetch.format);
  if (format == RenderFormat::UNKNOWN) {
    return nullptr;
  }
  uint32_t width = fetch.size_2d.width + 1;
  uint32_t height = fetch.size_2d.height + 1;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  // This creates the only entries in the resolve maps. Replacing the
  // backing texture later keeps its address and hence its page bit.
  g_resolvePages.record(address);
#endif
  auto& slot = g_resolvedTextures[ResolvedKey(address, fetch)];
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (slot && slot->savedFor) RestoreSurface(*slot->savedFor);
#endif
  if (slot && slot->halfScale != scale) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    auto& pending = DepthFor(*slot).saved;
    if (slot.get() == pending.output) pending = {};
#endif
    g_garbage[g_frame].push_back(std::move(slot));  // resolved at another render scale
  }
  if (!slot) {
    std::unique_ptr<HostTexture> host;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    host = TakeShadowResolve(width, height, scale, fetch.format);
#endif
    if (!host) host = AllocateResolve(width, height, scale, fetch.format);
    if (!host) {
      // (once per size until the render scale changes: a failure each resolve
      // would flood the log and retry the allocation thousands of times)
      static std::set<uint64_t> failed;
      static uint32_t failedScale = 0;
      if (failedScale != scale) {
        failed.clear(), failedScale = scale;
      }
      const uint32_t hostWidth = HostCoord(width, scale), hostHeight = HostCoord(height, scale);
      if (failed.insert(uint64_t(hostWidth) << 32 | hostHeight).second) {
        REXLOG_ERROR("video: no {}x{} resolve texture", hostWidth, hostHeight);
      }
      g_resolvedTextures.erase(ResolvedKey(address, fetch));
      // The previous one (at another scale) is freed: not to be read as this
      // address's last resolve.
      g_lastResolve.erase(address);
      if (auto it = g_resolvedMemory.find(address); it != g_resolvedMemory.end()) {
        it->second.stale = true;
      }
      return nullptr;
    }
    REXLOG_INFO("video: resolve texture {:#x} {}x{} format {}", address, width, height,
                uint32_t(fetch.format));
    slot = std::move(host);
  }
  g_lastResolve[address] = slot.get();
  auto& memory = g_resolvedMemory[address];
  memory.size = uint32_t(std::min<uint64_t>(uint64_t(width) * height * RenderFormatSize(format),
                                            GUEST_MEMORY_SIZE - address));
  memory.hash = ResolvedMemoryHash(address, memory.size, memory.hash);
  memory.checkedFrame = g_logicFrameCount;
  memory.unlockStamp =
      (address >> 12) < g_textureUnlockPage.size()
          ? g_textureUnlockPage[address >> 12].load(std::memory_order_acquire)
          : 0;
  memory.stale = false;
  return slot.get();
}

// A hash of the guest memory a resolve went to: whole when small, else its
// first and last 4 KB and 64 pieces spread over it. The CPU replaces such
// memory wholesale (a texture loaded where a picture was resolved), and the
// whole of it (MBs, ~20 resolves a frame, each checked once a frame) was most
// of the renderer's hashing.
uint64_t ResolvedMemoryHash(uint32_t address, uint32_t size, [[maybe_unused]] uint64_t previous) {
  auto* data = guest::Physical(address);
  constexpr uint32_t kWhole = 64 << 10, kEdge = 4096, kPieces = 64, kPiece = 256;
  if (size <= kWhole) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    if (const auto* alias = ng2::nx::ResolveReadAlias(data, size)) {
#ifdef NG2_NX_FIXED_RESOLVE_HASH
      const uint64_t hash = ng2::nx::WholeResolveHash(alias, size, previous);
#else
      const uint64_t hash = XXH3_64bits(alias, size);
#endif
#ifdef NG2_NX_SMOKE
      if (hash != XXH3_64bits(data, size)) {
        REXLOG_ERROR("NG2 NX resolve hash mismatch at {:#x} ({} bytes)", address, size);
        std::abort();
      }
#endif
      return hash;
    }
#endif
    return XXH3_64bits(data, size);
  }
  [[maybe_unused]] auto streamingHash = [&](auto read) {
    XXH3_state_t state;
    XXH3_64bits_reset(&state);
    XXH3_64bits_update(&state, read(0, kEdge), kEdge);
    const uint32_t step = (size - 2 * kEdge) / kPieces;
    const uint32_t length = std::min(kPiece, step);
    for (uint32_t i = 0; i < kPieces; i++) {
      XXH3_64bits_update(&state, read(kEdge + i * step, length), length);
    }
    XXH3_64bits_update(&state, read(size - kEdge, kEdge), kEdge);
    return XXH3_64bits_digest(&state);
  };
  auto direct = [data](uint32_t off, uint32_t) { return data + off; };
#ifdef NG2_NX_FIXED_RESOLVE_HASH
  auto sampledHash = [&](auto read) { return ng2::nx::FixedResolveHash(size, read); };
#else
  auto sampledHash = streamingHash;
#endif
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  // Large render targets span multiple nonadjacent SDK backing blocks.
  // Check just the samples we use. A writable first page takes the normal
  // path without another 65 permission queries per surface.
  if (const auto* first = ng2::nx::ResolveSampleAlias(data, kEdge)) {
    using Tail = ng2::nx::ResolveTail;
    static_assert(kPieces == Tail::pieces && kEdge == Tail::edge && kPiece == Tail::piece);
    Tail tail;
    const bool batched = ng2::nx::ReadResolveTail(data, size, tail);
    unsigned next = 0;
    uint32_t bytes = kEdge + (batched ? Tail::bytes : 0);
    auto read = [&](uint32_t off, uint32_t length) -> const uint8_t* {
      if (!off) return first;
      if (batched) return tail.data[next++];
      if (const auto* p = ng2::nx::ResolveSampleAlias(data + off, length)) {
        bytes += length;
        return p;
      }
      return data + off;
    };
#if defined(NG2_NX_FIXED_RESOLVE_HASH) && defined(__aarch64__) && defined(__ARM_NEON)
    const uint64_t hash = batched && nx::ZeroResolveBatch(first, tail.data, previous, next)
        ? nx::zeroSampledResolve : sampledHash(read);
#else
    const uint64_t hash = sampledHash(read);
#endif
    if (ng2::nx::perfEnabled) ng2::nx::ObserveSampledResolve(bytes, batched);
#ifdef NG2_NX_SMOKE
    if ((batched && next != Tail::count) || hash != streamingHash(direct)) {
      REXLOG_ERROR("NG2 NX sampled resolve mismatch at {:#x} ({} bytes)", address, size);
      std::abort();
    }
#endif
    return hash;
  }
#endif
#if defined(NG2_NX_FIXED_RESOLVE_HASH) && (defined(__SWITCH__) || defined(NG2_NX_SMOKE))
  const uint64_t hash = nx::DirectResolveHash(data, size, previous);
#else
  const uint64_t hash = sampledHash(direct);
#endif
#if defined(NG2_NX_SMOKE) && defined(NG2_NX_FIXED_RESOLVE_HASH)
  if (nx::CompareNative()) {
    static thread_local uint64_t checked;
    nx::Compared("resolve-samples", checked, hash == streamingHash(direct));
  }
#endif
  return hash;
}

// False once the CPU has overwritten the memory resolved to address.
bool ResolveCurrent(uint32_t address) {
  auto it = g_resolvedMemory.find(address);
  if (it == g_resolvedMemory.end()) {
    return true;
  }
  auto& memory = it->second;
  const uint64_t unlockStamp =
      (address >> 12) < g_textureUnlockPage.size()
          ? g_textureUnlockPage[address >> 12].load(std::memory_order_acquire)
          : 0;
  if (!memory.stale && (memory.checkedFrame != g_logicFrameCount || unlockStamp != memory.unlockStamp)) {
    memory.checkedFrame = g_logicFrameCount;
    memory.unlockStamp = unlockStamp;
    memory.stale = ResolvedMemoryHash(address, memory.size, memory.hash) != memory.hash;
    if (memory.stale && Tracing()) {
      TraceLog("video: resolve memory {:#x} overwritten", address);
    }
    // NG2_TEST_STALE_LOG=1: each copy judged overwritten (flicker test), a
    // count per address once a second.
    static const bool staleLog = [] {
      const char* v = std::getenv("NG2_TEST_STALE_LOG");
      return v && *v == '1';
    }();
    if (staleLog && memory.stale) {
      static std::map<uint32_t, int> counts;
      static int64_t lastNs = 0;
      counts[address]++;
      if (int64_t now = SteadyNs(); now - lastNs > 1'000'000'000) {
        lastNs = now;
        std::string text;
        for (auto& [a, n] : counts) text += fmt::format(" {:#x} x{} ({} bytes)", a, n, g_resolvedMemory[a].size);
        REXLOG_INFO("stale: resolved memory overwritten:{}", text);
        counts.clear();
      }
    }
  }
  // NG2_TEST_NO_STALE=1: the GPU's copy always (flicker test).
  static const bool noStale = [] {
    const char* v = std::getenv("NG2_TEST_NO_STALE");
    return v && *v == '1';
  }();
  if (noStale) {
    return true;
  }
  return !memory.stale;
}

// Texture objects keep CPU virtual addresses in their fetch constant; the
// device's fetch constants (SetTexture) hold physical ones. Same conversion
// as D3D's (docs/d3d-map-c.md).
uint32_t PhysicalAddress(uint32_t address) {
  return (address & 0x1FFFFFFF) + (address >= 0xE0000000 ? 0x1000 : 0);
}

xenos::xe_gpu_texture_fetch_t ReadTextureFetch(uint32_t texture) {
  xenos::xe_gpu_texture_fetch_t fetch;
  uint32_t* dwords = &fetch.dword_0;
  for (uint32_t i = 0; i < 6; i++) {
    dwords[i] = guest::Load32(texture + guest::kTextureFetchConstant + i * 4);
  }
  return fetch;
}



// Copies [x1, y1, x2, y2) of a render target to (dx, dy) in a resolve
// destination, converting the format with a draw.
// Copies a rect of a render target (color, or depth into R32_FLOAT) to a
// texture by drawing, converting formats.
void ResolveByDraw(HostTexture& source, HostTexture& dest, int32_t x1, int32_t y1, int32_t x2,
                   int32_t y2, uint32_t dx, uint32_t dy, bool depth = false) {
  HostTexture* readable = &source;
  bool multisampled = source.samples != RenderSampleCount::COUNT_1;
  RenderShader* shader = g_copyShader.get();
  if (depth) {
    shader = multisampled ? g_depthCopyMsShader.get() : g_depthCopyShader.get();
  } else if (source.float7e3) {
    // Each sample is rounded before averaging, so no hardware resolve.
    shader = multisampled ? g_copy7e3MsShader.get() : g_copy7e3Shader.get();
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    if (!multisampled && dest.format == RenderFormat::R8G8B8A8_UNORM &&
        source.format == RenderFormat::R16G16B16A16_FLOAT &&
        dest.samples == RenderSampleCount::COUNT_1 && g_copy7e3UnormShader && nx::NativeEnabled()) {
      shader = g_copy7e3UnormShader.get();
#ifdef NG2_NX_SMOKE
      if (nx::CompareNative()) {
        static uint64_t checks;
        nx::Compared("unorm-resolve", checks, !depth && source.float7e3 &&
                     shader != g_copy7e3MsShader.get() && shader != g_copy7e3Shader.get());
      }
#endif
    }
#endif
  } else if (multisampled) {
    auto& temp = g_resolveTemps[&source];
    if (!temp) {
      temp = std::make_unique<HostTexture>();
      temp->width = source.width;
      temp->height = source.height;
      temp->format = source.format;
      temp->texture = g_device->createTexture(RenderTextureDesc::Texture2D(
          source.width, source.height, 1, source.format, RenderTextureFlag::RENDER_TARGET));
      if (!temp->texture) {
        REXLOG_ERROR("video: no {}x{} resolve copy", source.width, source.height);
        g_resolveTemps.erase(&source);
        return;
      }
    }
    Transition(source, RenderTextureLayout::RESOLVE_SOURCE);
    Transition(*temp, RenderTextureLayout::RESOLVE_DEST);
    RenderRect rect(x1, y1, x2, y2);
    CommandList()->resolveTextureRegion(temp->texture.get(), x1, y1, source.texture.get(), &rect);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    TrackCopy(source, *temp);
#endif
    readable = temp.get();
  }
  SetDescriptor(*readable);
  if (!readable->descriptor) {
    return;
  }
  Transition(*readable, RenderTextureLayout::SHADER_READ);

  auto& pipeline =
      g_copyPipelines[(uint64_t(reinterpret_cast<uintptr_t>(shader)) << 8) ^ uint64_t(dest.format)];
  if (!pipeline) {
    RenderGraphicsPipelineDesc desc;
    desc.pipelineLayout = g_pipelineLayout.get();
    desc.vertexShader = g_fullscreenShader.get();
    desc.pixelShader = shader;
    desc.renderTargetFormat[0] = dest.format;
    desc.renderTargetBlend[0] = RenderBlendDesc::Copy();
    desc.renderTargetCount = 1;
    pipeline = g_device->createGraphicsPipeline(desc);
  }

  BindFramebuffer(&dest, nullptr);
  auto* commandList = CommandList();
  RenderViewport viewport(float(dx), float(dy), float(x2 - x1), float(y2 - y1));
  RenderRect scissor(int32_t(dx), int32_t(dy), int32_t(dx) + (x2 - x1), int32_t(dy) + (y2 - y1));
  int32_t constants[3] = {int32_t(readable->descriptor), x1 - int32_t(dx), y1 - int32_t(dy)};
  commandList->setGraphicsPipelineLayout(g_pipelineLayout.get());
  commandList->setPipeline(pipeline.get());
  commandList->setGraphicsDescriptorSet(g_textureDescriptorSet.get(), 0);
  commandList->setGraphicsDescriptorSet(g_textureDescriptorSet.get(), 1);
  commandList->setGraphicsDescriptorSet(g_textureDescriptorSet.get(), 2);
  commandList->setGraphicsDescriptorSet(g_samplerDescriptorSet.get(), 3);
  commandList->setGraphicsPushConstants(0, constants, 0, sizeof(constants));
  commandList->setViewports(&viewport, 1);
  commandList->setScissors(&scissor, 1);
  commandList->drawInstanced(3, 1, 0, 0);
}

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
void ResolveSavedDepth(DepthHistory& history) {
  auto saved = history.saved;
  history.saved = {};
  if (nx::perfEnabled)
    ++(&history != &g_sceneDepth ? g_pipelineStats.shadowRestored : g_pipelineStats.depthRestored);
  ResolveByDraw(*saved.source, *saved.output, 0, 0, saved.source->width, saved.source->height, 0, 0, true);
#ifdef NG2_NX_SMOKE
  if (nx::CompareNative()) {
    static uint64_t checks;
    nx::Compared("depth-materialize", checks, saved.source->layout == RenderTextureLayout::SHADER_READ &&
                 saved.output->layout == RenderTextureLayout::COLOR_WRITE);
  }
#endif
}

// Retain the old pixels until the texture is sampled or replaced.
// Only the shadow path can rotate used stencil, and only when both
// aspects are cleared in full. The scene path needs untouched stencil.
bool SaveDepth(HostTexture& source, HostTexture& output) {
  auto& history = DepthFor(source);
  auto& pending = history.saved;
  const bool shadow = &history != &g_sceneDepth;
  if ((!shadow && source.stencilUsed) || history.unavailable || source.halfScale != 2 || output.halfScale != 2 ||
      source.format != RenderFormat::D32_FLOAT_S8_UINT || output.format != RenderFormat::R32_FLOAT ||
      source.samples != RenderSampleCount::COUNT_1 || output.samples != RenderSampleCount::COUNT_1 ||
      source.layout == RenderTextureLayout::UNKNOWN || source.pendingReadback || output.pendingReadback ||
      !output.descriptor || !output.view || output.savedColor || output.savedFor ||
      (pending.output && pending.output != &output)) return false;
  if (!source.descriptor) SetDescriptor(source);
  if (!source.descriptor || !source.view) return false;
  if (!history.spare) {
    auto spare = std::make_unique<HostTexture>();
    spare->format = source.format;
    spare->width = source.width;
    spare->height = source.height;
    spare->texture = g_device->createTexture(RenderTextureDesc::Texture2D(
        source.width, source.height, 1, source.format, RenderTextureFlag::DEPTH_TARGET));
    if (!spare->texture) {
      history.unavailable = true;
      return false;
    }
    history.spare = std::move(spare);
  }
  const bool replaces = pending.output != nullptr;
  if (!pending.replace(&source, &output, shadow)) return false;
#ifdef NG2_NX_SMOKE
  if (replaces && nx::CompareNative()) {
    static uint64_t checks[2];
    nx::Compared(shadow ? "shadow-replace" : "depth-replace", checks[shadow], pending.source == &source && pending.output == &output &&
                 &source != history.spare.get() && (shadow || (!source.stencilUsed && !history.spare->stencilUsed)));
  }
#endif
  if (replaces && nx::perfEnabled)
    ++(shadow ? g_pipelineStats.shadowReplaced : g_pipelineStats.depthReplaced);
  return true;
}
#endif

// Uploads ----------------------------------------------------------------------

// How fast the CPU writes an upload buffer in VRAM and one in system memory,
// in GB/s, timed once at the first upload: on a narrow PCIe link (#78) writing
// VRAM through the BAR is slow, and the shader constants are better off in
// system memory. Best of a few passes over 16 MB, after one to fault it in.
struct UploadWriteRates {
  double vram = 0, host = 0;
};
UploadWriteRates MeasureUploadWrites() {
  constexpr uint64_t kSize = 16ull << 20;
  std::vector<uint8_t> source(kSize, 0x5A);
  auto measure = [&](bool preferHost) {
    auto desc = RenderBufferDesc::UploadBuffer(kSize, RenderBufferFlag::CONSTANT);
    desc.preferHost = preferHost;
    auto buffer = g_device->createBuffer(desc);
    auto* data = buffer ? static_cast<uint8_t*>(buffer->map()) : nullptr;
    if (!data) return 0.0;
    double best = 1e9;
    for (int pass = 0; pass < 5; pass++) {
      auto start = std::chrono::steady_clock::now();
      std::memcpy(data, source.data(), kSize);
      std::atomic_thread_fence(std::memory_order_seq_cst);
      double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
      if (pass > 0) best = std::min(best, seconds);
    }
    buffer->unmap();
    return double(kSize) / best / 1e9;
  };
  UploadWriteRates rates{measure(false), measure(true)};
  REXLOG_INFO("video: upload writes {:.1f} GB/s to VRAM, {:.1f} GB/s to system memory", rates.vram,
              rates.host);
  return rates;
}

Upload AllocateFrom(UploadAllocator& allocator, uint64_t size, uint64_t alignment = 256) {
  allocator.offset = (allocator.offset + alignment - 1) & ~(alignment - 1);
  // Move on while the current chunk can't hold it (chunks can be bigger
  // than UPLOAD_CHUNK_SIZE for big uploads).
  while (allocator.chunk < allocator.chunks.size() &&
         allocator.offset + size > allocator.chunks[allocator.chunk].size) {
    allocator.chunk++;
    allocator.offset = 0;
  }
  if (allocator.chunk >= allocator.chunks.size()) {
    UploadChunk chunk;
    chunk.size = std::max(UPLOAD_CHUNK_SIZE, size);
    RenderBufferFlags flags = RenderBufferFlag::CONSTANT | RenderBufferFlag::STORAGE | RenderBufferFlag::INDEX;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    flags |= RenderBufferFlag::VERTEX;
#endif
    auto desc = RenderBufferDesc::UploadBuffer(chunk.size, flags);
    // NG2_UPLOAD_HOST=1: all of them in system memory, =0: all in VRAM (overrides the timing).
    static const int kUploadHost = [] {
      const char* value = std::getenv("NG2_UPLOAD_HOST");
      return value && (*value == '0' || *value == '1') ? *value - '0' : -1;
    }();
    // The constants and indices too in system memory when writing VRAM is
    // under a quarter of the speed (narrow PCIe link): there the render thread
    // waits on the writes (#78's RX 6500 XT: draw 450 -> 125 ms a second), at a
    // cost in GPU time a GPU-bound card feels (an R7 240 at x2: 47.5 -> 42 fps).
    // Also under 8 GB/s, should system memory's rate come out of the CPU's
    // cache. Not timed when NG2_UPLOAD_HOST decides.
    static const bool kSlowVram = [] {
#ifdef __SWITCH__
      return false;  // Unified memory, no PCIe transfer.
#endif
      if (kUploadHost >= 0) return false;
      UploadWriteRates rates = MeasureUploadWrites();
      bool slow = rates.vram > 0 && rates.vram < 8 && rates.vram * 4 < rates.host;
      if (slow) REXLOG_INFO("video: slow VRAM writes, constants in system memory");
      return slow;
    }();
    desc.preferHost = kUploadHost >= 0 ? kUploadHost == 1 : allocator.host || kSlowVram;
    chunk.buffer = g_device->createBuffer(desc);
    if (!chunk.buffer) {
      REXLOG_ERROR("video: out of upload memory ({} MB)", chunk.size >> 20);
      std::_Exit(1);
    }
    chunk.data = static_cast<uint8_t*>(chunk.buffer->map());
    chunk.address = chunk.buffer->getDeviceAddress();
    allocator.chunks.push_back(std::move(chunk));
    REXLOG_INFO("video: upload chunk {} ({} MB{})", allocator.chunks.size(),
                allocator.chunks.back().size >> 20, desc.preferHost ? ", system memory" : "");
  }
  auto& chunk = allocator.chunks[allocator.chunk];
  Upload upload{chunk.buffer.get(), allocator.offset, chunk.data + allocator.offset,
                chunk.address + allocator.offset};
  allocator.offset += size;
  return upload;
}

Upload Allocate(uint64_t size, uint64_t alignment = 256) {
  return AllocateFrom(g_uploads[g_frame], size, alignment);
}

// For what the GPU only copies from (g_copyUploads).
Upload AllocateCopySource(uint64_t size, uint64_t alignment = 256) {
  auto& allocator = g_copyUploads[g_frame];
  allocator.host = true;
  return AllocateFrom(allocator, size, alignment);
}

// The blank textures behind unbound slots, cleared to 0 and moved to
// SHADER_READ once, in the first frame's list (#18): their descriptors say
// SHADER_READ, and they were sampled in their creation layout (undefined),
// which AMD and NVIDIA read as anything (the view's swizzle makes it 0) but
// Intel's compressed images need not.
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
void PrepareShadowStorage();
#endif

void PrepareNullTextures() {
  if (g_nullTexturesReady) {
    return;
  }
  g_nullTexturesReady = true;
  Upload zeros = AllocateCopySource(256, 256);
  std::memset(zeros.data, 0, 256);
  for (uint32_t i = 0; i < DESCRIPTOR_FIRST_FREE; i++) {
    HostTexture& texture = g_nullTextures[i];
    if (!texture.texture) {
      continue;
    }
    Transition(texture, RenderTextureLayout::COPY_DEST);
    uint32_t layers = i == DESCRIPTOR_NULL_CUBE ? 6 : 1;
    for (uint32_t layer = 0; layer < layers; layer++) {
      CommandList()->copyTextureRegion(
          RenderTextureCopyLocation::Subresource(texture.texture.get(), 0, layer),
          RenderTextureCopyLocation::PlacedFootprint(zeros.buffer, RenderFormat::R8_UNORM, 1, 1, 1,
                                                     256, zeros.offset));
    }
    Transition(texture, RenderTextureLayout::SHADER_READ);
  }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  // Like the null textures, these surfaces need no guest data. Create
  // them once during graphics initialization, before the first present.
  PrepareShadowStorage();
#endif
}


// A copy into g_guestMemory. Recorded in the frame's command list it ends the
// render pass (Vulkan allows no copy inside one) and takes two barriers, and
// a frame makes dozens, which looked like the cost on AMD's Windows driver
// (#2; it wasn't, see below). So a copy whose bytes nothing drawn earlier in the
// frame has read goes to the frame's prologue instead, one list run before
// the frame's with one barrier at each end; only a copy over memory already
// read this frame (a range rewritten between its draws, a ring buffer wrapped
// within a frame) stays in order. The data is the same either way: it is
// copied into the upload at this point (or at the frame's end for the late
// ranges), and the prologue runs after the previous frame's commands.
// Off unless asked for (PrologueMode, set when the device is made): every copy
// stays in order, as in 0.5.4. On AMD's Windows driver (#2) it didn't change
// the main pass's cost (19 ms with it or without), and on the Steam Deck under
// gamescope it made frames come in pairs (6 then 28 ms apart).
// NG2_PROLOGUE=0, 1 or 2 picks it: 0 in order; 1 the prologue in the frame's
// submit; 2 the prologue submitted on its own just before the frame.
int g_prologueMode = 0;
int PrologueMode() {
  return g_prologueMode;
}
// A barrier's stages on g_guestMemory: as given without the prologue; with it
// both, GRAPHICS and COPY, since plume takes a barrier's source stages from
// the last one recorded on the buffer, and the two lists are recorded out of
// execution order (from two threads with the render thread).
RenderBarrierStages GuestMemoryStages(RenderBarrierStages stages) {
  return g_prologueMode ? RenderBarrierStage::GRAPHICS | RenderBarrierStage::COPY : stages;
}

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
// Render thread only. Both spans remain alive until the slot fence.
void RecordPrologue(unsigned slot, const std::vector<PrologueCopy>& copies, bool begin) {
  auto* list = g_prologueLists[slot].get();
  if (begin) {
    list->begin();
    if (nx::perfEnabled && !g_profile.enabled && g_gpuTiming[slot].transfer) {
      auto* pool = g_gpuTiming[slot].transfer.get();
      list->resetQueryPool(pool, 0, 2);
#ifdef __SWITCH__
      MarkQueueTop(list, slot, 3);
#endif
      list->writeTimestamp(pool, 0);
    }
    list->barriers(RenderBarrierStage::GRAPHICS | RenderBarrierStage::COPY,
                   RenderBufferBarrier(g_guestMemory.get(), RenderBufferAccess::WRITE));
  }
  for (const auto& copy : copies)
    list->copyBufferRegion({g_guestMemory.get(), copy.address}, copy.source, copy.size);
}

// Publish the copy descriptions only. Some upload addresses are still
// awaiting the final Swap snapshot. Never submit this prefix by itself.
void EncodeCopyPrefix(unsigned slot, bool brightness) {
  auto& prefix = g_earlyPrologue[slot];
  prefix.swap(g_prologueCopies[slot]);
  if (nx::perfEnabled)
    (brightness ? g_pipelineStats.prologueEarly : g_pipelineStats.sceneCopies) += prefix.size();
  OnRenderThread([slot](RenderCommandList*) {
    RecordPrologue(slot, g_earlyPrologue[slot], true);
  });
  g_renderThread.Send();
}
#endif

void RecordGuestMemoryCopy(uint32_t address, const Upload& upload, uint32_t size, bool inOrder) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (nx::perfEnabled) ++(inOrder ? g_pipelineStats.ordered : g_pipelineStats.batched);
#endif
  if (!inOrder) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    g_prologueOpen[g_frame] = true;
    auto& copies = g_prologueCopies[g_frame];
    if (!copies.empty()) {
      auto& tail = copies.back();
      if (tail.source.ref == upload.buffer && tail.source.offset + tail.size == upload.offset &&
          uint64_t(tail.address) + tail.size == address && uint64_t(address) + size <= (512u << 20)) {
        tail.size += size;
        if (nx::perfEnabled) ++g_pipelineStats.prologueJoined;
        return;
      }
    }
    copies.push_back({address, size, {upload.buffer, upload.offset}});
#else
    auto* prologue = g_prologueLists[g_frame].get();
    if (!g_prologueOpen[g_frame]) {
      g_prologueOpen[g_frame] = true;
      prologue->begin();
      prologue->barriers(RenderBarrierStage::GRAPHICS | RenderBarrierStage::COPY,
                         RenderBufferBarrier(g_guestMemory.get(), RenderBufferAccess::WRITE));
    }
    prologue->copyBufferRegion(RenderBufferReference(g_guestMemory.get(), address),
                               RenderBufferReference(upload.buffer, upload.offset), size);
#endif
    if (g_profile.enabled) g_profile.prologueCopies++;
    return;
  }
  if (g_profile.enabled) g_profile.inOrderCopies++;
  auto* commandList = CommandList();
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  g_copyOrder.full(g_frameCount);
#endif
  commandList->barriers(GuestMemoryStages(RenderBarrierStage::COPY),
                        RenderBufferBarrier(g_guestMemory.get(), RenderBufferAccess::WRITE));
  commandList->copyBufferRegion(RenderBufferReference(g_guestMemory.get(), address),
                                RenderBufferReference(upload.buffer, upload.offset), size);
  commandList->barriers(GuestMemoryStages(RenderBarrierStage::GRAPHICS),
                        RenderBufferBarrier(g_guestMemory.get(),
                                            RenderBufferAccess::READ | RenderBufferAccess::WRITE));
}

// What the frame's draws have read of guest memory so far (every range
// synced, copied or not), and whether one wrote it (memory export): a copy
// over any of it stays in order (RecordGuestMemoryCopy).
struct FrameRead {
  uint32_t address, size;
};
std::vector<FrameRead> g_frameReads;
std::unordered_set<uint64_t> g_frameReadKeys;  // (address, size) already listed
bool g_frameMemExport = false;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
// Consecutive materials often read the same palette. Only remember the
// registration of its late copy. The data is still read at frame end.
uint64_t g_lastPalette = 0, g_paletteFrame = 0;
nx::FrameReads g_readMap;
nx::LatePages g_latePages;
bool OverlapsLateCopy(uint32_t address, uint32_t bytes) {
  const auto exact = [=] {
    return std::any_of(g_frameRanges.begin(), g_frameRanges.end(), [&](const FrameRange& r) {
      return r.late() && r.address < address + bytes && address < r.address + r.size;
    });
  };
  const bool hit = g_latePages.overlaps(address, bytes) && exact();
#ifdef NG2_NX_SMOKE
  if (nx::CompareNative()) {
    static uint64_t checks;
    nx::Compared("late-overlap", checks, hit == exact());
  }
#endif
  return hit;
}
#endif
[[maybe_unused]]
bool ReadThisFrame(uint32_t address, uint32_t size) {
  for (const auto& read : g_frameReads) {
    if (address < read.address + read.size && read.address < address + size) {
      return true;
    }
  }
  return false;
}

// Makes guest physical [address, address + size) current in g_guestMemory.
// always: inline vertex data in the ring buffer, rewritten at any time.
// bones: a bone palette (fetch slot 94), late from the start (see GuestMemoryRange).
void SyncGuestMemory(uint32_t address, uint32_t size, bool always = false, bool bones = false,
                     [[maybe_unused]] bool primary = false, [[maybe_unused]] uint32_t prefix = 0) {
  if (!size || uint64_t(address) + size > GUEST_MEMORY_SIZE) {
    return;
  }
  StageTimer timer(Stage::kSync);
  const auto key = (uint64_t(address) << 32) | size;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (bones && !always && !g_frameMemExport && g_lastPalette == key && g_paletteFrame == g_frameCount) {
#ifdef NG2_NX_SMOKE
    if (nx::CompareNative()) {
      static thread_local uint64_t checks;
      const auto it = g_guestMemoryRanges.find(key);
      nx::Compared("palette", checks, it != g_guestMemoryRanges.end() && it->second.late &&
          it->second.lateFrame == g_frameCount && (!g_prologueMode || g_frameReadKeys.contains(key)));
    }
#endif
    return;
  }
#endif
  // Inline data is rewritten at arbitrary addresses. It has no persistent
  // range and must always register its read, even within the same frame.
  GuestMemoryRange scratch;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  auto& range = always ? scratch : *FindLiveRange<true>(key);
#else
  auto& range = always ? scratch : g_guestMemoryRanges[key];
#endif
  bool inOrder = true;
  if (g_prologueMode) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    // A repeated (address,size) has already marked every block it reads.
    // Its next copy must stay in order. Keep all data checks below.
    if (!g_frameMemExport && range.readFrame != g_frameCount) {
      range.readFrame = g_frameCount;
      inOrder = g_readMap.mark(address, size);
    }
#ifdef NG2_NX_SMOKE
    if (nx::CompareNative()) {
      const bool first = g_frameReadKeys.insert(key).second;
      if (!inOrder && (!first || ReadThisFrame(address, size))) {
        REXLOG_ERROR("NG2 NX copy reordered across a read at {:#x} ({} bytes)", address, size);
        std::abort();
      }
      if (first) g_frameReads.push_back({address, size});
    }
#endif
#else
    const bool firstRead = g_frameReadKeys.insert(key).second;
    inOrder = !firstRead || g_frameMemExport || ReadThisFrame(address, size);
    if (firstRead) {
      g_frameReads.push_back({address, size});
    }
#endif
  }
  if (bones) {
    range.late = true;
  }
  if (range.late) {
    if (range.lateFrame != g_frameCount) {
      range.lateFrame = g_frameCount;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
      if (nx::perfEnabled) {
        g_pipelineStats.lateBytes += size;
        g_pipelineStats.late[g_frame].requested += size;
      }
      const bool overlaps = g_latePages.mark(address, size);
      const bool large = size >= (64u << 10) && !g_exportedGuestMemory && !g_frameMemExport &&
                         !g_swapBoneSpans && nx::NativeEnabled();
      // Keep the full range in the read maps and on the pending list.
      // Its unused suffix cannot cover another draw's late upload.
      const bool bounded = size < (64u << 10) || (large && prefix == nx::GeometryVertex::paletteBytes);
      range.latePrefix = !inOrder && !overlaps && bounded && prefix < size ? prefix : 0;
      // The full interval was marked in both read maps. Only DMA can
      // shrink. Do not change fetch sizes, palette identity or alias tests.
      if (large && inOrder && overlaps) {
        nx::LateSpan span{address, size};
        for (const auto& prev : g_frameRanges) {
          if (prev.pending() && !prev.range->latePrefix &&
              span.trim(prev.address, prev.size, prev.recorded, ShadowUnchanged)) break;
        }
        if (nx::perfEnabled) g_pipelineStats.late[g_frame].covered += size - span.size;
        address = span.address;
        size = span.size;
      }
      if ((!inOrder && large) || range.latePrefix) {
        g_frameRanges.push_back({address, size, &range, nullptr, g_shadowStamp});
      } else if (size)
#endif
      {
        Upload upload = AllocateCopySource(size, 16);
        RecordGuestMemoryCopy(address, upload, size, inOrder);
        g_frameRanges.push_back({address, size, &range, upload.data});
      }
    }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    // Repeated draws share the exact guest range, even for a different
    // shader. Bypass the palette shortcut until the full pool is needed.
    if (range.latePrefix) range.latePrefix = nx::InstanceVertex::extendPrefix(range.latePrefix, prefix);
    if (bones && !always && !range.latePrefix && nx::NativeEnabled()) {
      g_lastPalette = key;
      g_paletteFrame = g_frameCount;
    }
#endif
    return;
  }
  bool first = range.checkedFrame == ~0ull;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  // Require a hash taken from a verified shadow, and still check page
  // stamps on every early reuse to catch writes via overlapping streams.
  [[maybe_unused]] bool observed = !always && size >= 8192 && range.use.Observe(g_logicFrameCount);
#endif
  // Unchanged for kRangeStableFrames: compared every kRangeRecheckFrames
  // frames (static geometry; comparing it all twice a frame was most of this
  // stage). A rewrite after that shows up to that many frames late. Each on
  // its own turn, from a hash of its address: ranges loaded together came due
  // on the same frames, 4 MB compared on two frames of four and 0.5 MB on the
  // others, which on a slow CPU made a frame late every few (#153). One not
  // drawn on its turn waits at most twice as long.
  if (!always && !first && !range.dynamic &&
      (g_logicFrameCount + (address * 0x9E3779B1u >> 28)) % kRangeRecheckFrames != 0 &&
      g_logicFrameCount - range.checkedFrame < 2 * kRangeRecheckFrames) {
    if (g_logicFrameCount - range.changedFrame > kRangeStableFrames) return;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    if (range.use.Ready() && RangeHashValid(range, address, size, g_logicFrameCount)) {
      if (nx::perfEnabled && primary && observed) g_pipelineStats.vertexSaved += size;
#ifdef NG2_NX_SMOKE
      if (observed && VerifyStaticReuse()) {
        CheckStaticReuse(false, ShadowMatches(address, guest::Physical(address), size), address, size);
      }
#endif
      return;
    }
#endif
  }
  if (!always && range.checkedFrame != g_logicFrameCount) {
    g_frameRanges.push_back({address, size, &range, nullptr});
  }
  // Unchanged for a while (memory reused, a buffer patched once): back to once a frame.
  if (range.dynamic && range.changedFrame + 8 < g_logicFrameCount) {
    range.dynamic = false;
  }
  bool stable = !first && !range.dynamic && range.changedFrame + 1 < g_logicFrameCount;
  if (!always && stable && range.checkedFrame == g_logicFrameCount) {
    return;
  }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  // A single TU3 primary mesh stream can be bound by dozens of materials
  // before the renderer's normal once-per-frame check takes effect. Only
  // coalesce the third and later reads after a full same-frame comparison.
  // Overlapping writes, memory exports and known mutable streams opt out.
  if (range.checkedFrame != g_logicFrameCount) range.confirmedStamp = 0;
  const bool repeated = primary && size >= (64u << 10) && !always && !range.dynamic &&
                        !range.use.ReusedStorage() && !g_frameMemExport &&
                        range.checkedFrame == g_logicFrameCount && nx::NativeEnabled();
  if (repeated && range.confirmedStamp &&
      ShadowUnchanged(address, size, range.confirmedStamp)) {
    if (nx::perfEnabled) {
      ++g_pipelineStats.repeatStreams;
      g_pipelineStats.repeatStreamBytes += size;
    }
#ifdef NG2_NX_SMOKE
    if (VerifyStaticReuse()) {
      static uint64_t checks = 0;
      if (!ShadowMatches(address, guest::Physical(address), size)) {
        REXLOG_ERROR("NG2 NX stale primary stream at {:#x} ({} bytes)", address, size);
        std::abort();
      }
      if (std::has_single_bit(++checks)) {
        REXLOG_INFO("NG2 NX verified primary streams count={}", checks);
      }
    }
#endif
    return;
  }
#endif
  range.checkedFrame = g_logicFrameCount;
  const uint8_t* source = guest::Physical(address);
  if (g_profile.enabled) {
    g_profile.comparedBytes += size;
    if (!first && g_logicFrameCount - range.changedFrame > 60) g_profile.quietBytes += size;
  }

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (first && range.preparedLoad) {
    // The staging copy is speculative. A live byte comparison and the
    // shadow page stamps must agree before a draw can consume it.
    const bool ready = primary && !g_frameMemExport && !g_exportedGuestMemory &&
        range.preparedLoad == (nx::TextureLoad() >> 1) &&
        !OverlapsLateCopy(address, size) && RangeHashValid(range, address, size, g_logicFrameCount) &&
        ShadowMatches(address, source, size);
    if (nx::perfEnabled) (ready ? g_pipelineStats.vertexUsed : g_pipelineStats.vertexStale) += size;
    if (ready) {
#ifdef NG2_NX_SMOKE
      if (nx::CompareNative()) {
        static uint64_t verified[2]{};
        nx::Compared(range.streamedPrep ? "streamed-vertex" : "loading-vertex", verified[range.streamedPrep],
                     (XXH3_64bits(source, size) | 1) == range.hash && !OverlapsLateCopy(address, size));
      }
#endif
      range.changedFrame = g_logicFrameCount;
      return;
    }
    range.preparedLoad = 0;
    range.hash = 0;
  }
  if (!first && primary && observed && nx::perfEnabled) g_pipelineStats.vertexChecked += size;
#endif
  // Upload only the span between the first and last block that differ.
  uint32_t begin = 0, end = size;
  if (!first) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    static_assert(kRangeRecheckFrames == nx::FrameChecks::streamInterval);
    // Bind only TU3 pack allocations. Even a clean guest range cannot
    // establish that a different stream hasn't replaced the GPU shadow.
    // A gap resets the consecutive-use heuristic. A previously verified
    // pack can still prove itself independently on every returning draw.
    // Keep the cold path for new allocations and for any invalid proof.
    if (primary && observed && stable && (range.use.Ready() || range.asset.load) && !range.use.ReusedStorage() &&
        !g_frameMemExport && !g_exportedGuestMemory && size >= nx::AssetPages::minBytes &&
        !OverlapsLateCopy(address, size) && RangeHashValid(range, address, size, g_logicFrameCount)) {
      const auto load = nx::TextureLoad();
      const bool continuing = range.asset.matches(load, {address, size}, {}, range.hash);
      const auto state = (range.use.Ready() || continuing)
          ? AssetState(load, size, kRangeRecheckFrames, range.asset, range.hash, {address, size})
          : nx::AssetPages::State::Untracked;
      if (state == nx::AssetPages::State::Reuse && load == nx::TextureLoad()) {
#ifdef NG2_NX_SMOKE
        if (nx::CompareNative() || VerifyStaticReuse()) {
          static uint64_t checks;
          nx::Compared("resident-vertex", checks, ShadowMatches(address, source, size));
        }
#endif
        if (nx::perfEnabled) {
          g_pipelineStats.assetVertex += size;
          g_pipelineStats.vertexChecked -= size;
        }
        return;
      }
      // Prove the match synchronously, after arming. A pre-existing
      // handoff result might have been computed before a card was armed.
      range.asset = {};
      if (state == nx::AssetPages::State::Verify && (XXH3_64bits(source, size) | 1) == range.hash) {
        range.asset = {load, g_logicFrameCount, {address, size}, {}, range.hash,
                       continuing ? 0u : uint32_t(kRangeRecheckFrames)};
        return;
      }
    } else {
      range.asset = {};
    }
    // Only an existing static stream with a validated shadow can use
    // a helper result. The final check in FinishGuestMemory stays live.
    if (primary && observed && stable && nx::frameChecks.streamReplay() &&
        range.use.Ready() && !range.use.ReusedStorage() &&
        g_logicFrameCount - range.changedFrame > 60 && !g_frameMemExport && !g_exportedGuestMemory &&
        nx::FrameChecks::streamRange(address, size) && !OverlapsLateCopy(address, size) &&
        RangeHashValid(range, address, size, g_logicFrameCount) && nx::NativeEnabled()) {
      const auto request = nx::FrameChecks::Texture::primary(address, size, range.hash, range.hashStamp);
      const auto load = nx::TextureLoad();
      const auto seq = g_textureUnlockSeq.load(std::memory_order_acquire);
      if (nx::perfEnabled) g_pipelineStats.streamEligible += size;
      const bool hit = nx::frameChecks.lookup(request, g_logicFrameCount, load, seq) &&
                       nx::TextureLoad() == load && g_textureUnlockSeq.load(std::memory_order_acquire) == seq;
#ifdef NG2_NX_SMOKE
      if (hit && (nx::CompareNative() || VerifyStaticReuse())) {
        static uint64_t checks;
        nx::Compared("vertex-handoff", checks, ShadowMatches(address, source, size));
      }
#endif
      if (hit || (XXH3_64bits(source, size) | 1) == range.hash) {
        if (hit && nx::perfEnabled) g_pipelineStats.streamAssisted += size;
        nx::frameChecks.remember(request, g_logicFrameCount, load);
        return;
      }
    } else
#endif
    // At the second binding, compare the actual shadow once. A digest
    // alone cannot qualify a stream for reuse by the other materials.
    if (
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
        !repeated &&
#endif
        MatchesRangeHash(range, address, size, g_logicFrameCount)) return;
    if (ShadowMatches(address, source, size)) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
      if (repeated) range.confirmedStamp = g_shadowStamp;
#endif
      NoteRangeHash(range, address, size, g_logicFrameCount);
      return;
    }
    const uint8_t* shadow = ShadowRead(address, size);
    constexpr uint32_t kBlock = 256;
    while (begin < size &&
           std::memcmp(source + begin, shadow + begin, std::min(kBlock, size - begin)) == 0) {
      begin += kBlock;
    }
    while (end > begin) {
      uint32_t blockStart = std::max(begin, (end - 1) / kBlock * kBlock);
      if (std::memcmp(source + blockStart, shadow + blockStart, end - blockStart) != 0) {
        break;
      }
      end = blockStart;
    }
  }
  // (the game may write it between the comparisons above: by the blocks it is
  // unchanged after all, and the GPU's copy already matches)
  if (begin >= end) {
    return;
  }
  uint32_t length = end - begin;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (nx::perfEnabled) (first ? g_pipelineStats.initialBytes : g_pipelineStats.changedBytes) += length;
  if (!first) {
    range.preparedLoad = 0;
    range.use.Rewritten();
  }
#endif
  range.changedFrame = g_logicFrameCount;
  range.hash = 0;
  if (g_profile.enabled) g_profile.uploadedBytes += length;
  Upload upload = AllocateCopySource(length, 16);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  // Take one snapshot instead of reading the guest a second time for DMA.
  g_guestMemoryShadow.UploadSnapshot(address + begin, guest::Physical(address + begin), upload.data,
                                length, [](uint8_t*, uint32_t) { return nullptr; });
#else
  ShadowWrite(address + begin, source + begin, length);
  std::memcpy(upload.data, source + begin, length);
#endif
  NoteShadowWrite(address + begin, length);
  RecordGuestMemoryCopy(address + begin, upload, length, inOrder);
}

void FillLateCopy(const FrameRange& range, const uint8_t* snapshot) {
  if (!snapshot) {
    auto* physical = guest::Physical(range.address);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    // The game has put the render ring back under write watch. Reading
    // the physical view here can take a Horizon exception on every load.
    g_guestMemoryShadow.UploadSnapshot(range.address, physical, range.lateCopy, range.size,
                                   ng2::nx::LateReadAlias);
#ifdef NG2_NX_SMOKE
    // Only the protected pages are stable. Jobs may still be filling other
    // buffers, so compare those destinations with each other only.
    const auto* shadow = ShadowRead(range.address, range.size);
    if (std::memcmp(range.lateCopy, shadow, range.size) != 0) {
      REXLOG_ERROR("NG2 NX late upload mismatch at {:#x} ({} bytes)", range.address, range.size);
      std::abort();
    }
#endif
    return;
#else
    snapshot = physical;
#endif
  }
  std::memcpy(range.lateCopy, snapshot, range.size);
  ShadowWrite(range.address, snapshot, range.size);
}

const uint8_t* FindBoneSnapshot(uint32_t address, uint32_t size) {
  if (g_swapBoneSpans) {
    for (const auto& span : *g_swapBoneSpans) {
      if (address >= span.address && uint64_t(address) + size <= uint64_t(span.address) + span.size)
        return span.data + (address - span.address);
    }
  }
  return nullptr;
}

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
// Only the upload destination is captured at Draw. The matrix data belongs
// to the Swap snapshot, just like the original late guest-memory copies.
uint64_t SkinAddress(uint32_t address, unsigned joints, nx::RestMesh::Mesh mesh, uint32_t source,
                     uint32_t& index) {
  auto& hint = g_skinGroupHint[((address >> 4) * 2654435761u) >> 25];
  if (hint >= g_skinGroups.size() || g_skinGroups[hint].address != address) {
    hint = 0;
    while (hint < g_skinGroups.size() && g_skinGroups[hint].address != address) ++hint;
    if (hint == g_skinGroups.size()) g_skinGroups.emplace_back(SkinGroup{address});
  }
  auto* group = &g_skinGroups[hint];
  if (nx::perfEnabled && mesh.stride == 28) ++g_pipelineStats.depthJobs;
  group->add(g_rest.get(), g_frameCount, mesh, joints);
  for (auto i = group->head; i != UINT32_MAX; i = g_skinPalettes[i].next) {
    auto& job = g_skinPalettes[i];
    if (job.mesh != mesh) continue;
    index = i;
    ++job.draws;
    job.joints = std::max(job.joints, joints);
    return job.buffer.address;
  }
  const auto upload = Allocate(nx::GeometryVertex::paletteUploadBytes);
  index = uint32_t(g_skinPalettes.size());
  const auto key = nx::RestMesh::poseKey(address, mesh.stride);
  g_skinPalettes.push_back({key, joints, upload, mesh, 1, group->head, 0, source, g_shadowStamp});
  group->head = index;
  if (nx::perfEnabled) ++g_pipelineStats.paletteUploads;
  return upload.address;
}

void PrepareRestMeshes(uint64_t frame, uint32_t slot) {
  // Keep the same total CPU budget. When color work is backlogged give
  // an independent caster a small slice, then let color borrow the rest.
  auto process = [&](auto& queue, unsigned allowance) {
    for (const auto& work : queue) {
      if (!allowance || (g_rest->budgetFrame == frame && !g_rest->left)) break;
      // A full set may have recycled this address since the snapshot.
      auto* pose = g_rest->lookup(work.address);
      if (!pose || pose->last != frame ||
          !ShadowUnchanged(work.source, work.mesh.count * work.mesh.stride, work.stamp)) continue;
      auto* dst = g_skins.mapped + nx::SkinStream::capacity;
      // The mapped vertex buffer is uncached on deko3d. Convert only
      // this budget's slice from the same validated CPU shadow instead.
      auto read = [&](unsigned offset, unsigned bytes) {
        alignas(16) static uint8_t packed[nx::RestMesh::perFrame * 48];
        nx::SkinStream::pack(packed, ShadowRead(work.source + offset, bytes), bytes, work.mesh.stride);
#ifdef NG2_NX_SMOKE
        if (nx::CompareNative()) {
          static uint64_t checks;
          nx::Compared("rest-source", checks,
                       !std::memcmp(packed, g_skins.mapped + work.mesh.offset + offset, bytes));
        }
#endif
        return packed;
      };
      const auto before = g_rest->budgetFrame == frame ? g_rest->left : nx::RestMesh::perFrame;
      g_rest->prepareFrom(frame, slot, work.mesh, *pose, read, dst, allowance);
      if (g_rest->budgetFrame == frame) allowance -= before - g_rest->left;
    }
  };
  for (unsigned i = nx::RestMesh::firstCaster; i < nx::RestMesh::workQueues; ++i) {
    if (g_restWork[i].empty()) continue;
    process(g_restWork[i], nx::RestMesh::perFrame / 8);
    break;
  }
  for (auto& queue : g_restWork) {
    process(queue, nx::RestMesh::perFrame);
    queue.clear();
  }
  if (nx::perfEnabled && g_rest && g_rest->budgetFrame == frame)
    g_pipelineStats.staticVerts += nx::RestMesh::perFrame - g_rest->left;
}

void FillInstancePalettes() {
  // Without a producer snapshot, read each piece exactly once through
  // the same alias as FillLateCopy. No pointer into the guest escapes.
  alignas(16) static uint8_t scratch[nx::InstanceVertex::maxInstances * nx::InstanceVertex::matrixStride];
  auto snapshot = [](uint32_t base, uint32_t size) {
    auto* source = FindBoneSnapshot(base, size);
    if (source) return source;
    for (uint32_t off = 0; off < size;) {
      const auto address = base + off;
      const auto n = std::min(size - off, 0x40000u - (address & 0x3ffffu));
      auto* physical = guest::Physical(address);
      auto* alias = nx::LateReadAlias(physical, n);
      std::memcpy(scratch + off, alias ? alias : physical, n);
      off += n;
    }
    std::atomic_signal_fence(std::memory_order_seq_cst);
    return static_cast<const uint8_t*>(scratch);
  };
  static_assert(nx::GeometryVertex::paletteBytes <= sizeof(scratch));
  if (g_rest) g_restActors.update(nx::swapActors, g_frameCount);
  for (const auto& group : g_skinGroups) {
    const auto* source = snapshot(group.address, group.joints[group.longest()] * 48);
    SkinGroup::Sample samples[2];
    group.observe(g_rest.get(), g_frameCount, source, samples);
    nx::RestActors::History::Match actors[2]{};
    for (unsigned p = 0; p < 2; ++p) {
      if (samples[p].same && nx::perfEnabled) ++g_pipelineStats.poseHits;
      if (samples[p].stable) {
        actors[p] = g_restActors.classify(samples[p].pose->packed);
        if (actors[p].slot) samples[p].pose->linked = true;
      }
    }
    if (nx::perfEnabled && group.cold == 3) {
      ++g_pipelineStats.sharedPalettes;
      g_pipelineStats.sharedJoints += std::min(group.joints[0], group.joints[1]);
    }
    for (auto i = group.head; i != UINT32_MAX; i = g_skinPalettes[i].next) {
      auto& job = g_skinPalettes[i];
      const unsigned pass = group.pass(job.mesh);
      const auto joints = group.joints[pass];
      auto* pose = samples[pass].pose;
      const bool stable = samples[pass].stable;
      const bool settled = actors[pass].slot != 0;
      if (nx::perfEnabled) g_pipelineStats.packedJoints += joints;
      if (!pose) nx::GeometryVertex::pack(job.buffer.data, source, joints);
      uint32_t cached = 0;
      if (stable && job.mesh.count) {
        auto* item = g_rest->find(job.mesh, *pose);
        if (item && item->ready()) {
          const bool linked = item->associate(g_frameCount, settled);
          if (nx::perfEnabled && linked && !settled) {
            job.historical = true;
            g_pipelineStats.restHistory += job.draws;
          }
          item->pins |= 1u << g_frame;
          item->used = g_frameCount;
          cached = nx::SkinStream::capacity + item->offset;
          pose->model.include(item->bounds);
          if (nx::perfEnabled) g_pipelineStats.staticDraws += job.draws;
#ifdef NG2_NX_SMOKE
          if (nx::CompareNative()) {
            static uint64_t checked;
            nx::Compared("rest-mesh", checked, item->joints == job.joints && item->mesh == job.mesh &&
                         !std::memcmp(item->raw, source, item->joints * 48) && (item->pins & (1u << g_frame)));
          }
#endif
        } else if (!item || item->completed != UINT32_MAX) {
          const auto queue = nx::RestMesh::workQueue(job.mesh.priority(), settled, pose->linked);
          g_restWork[queue].push_back({job.mesh, job.address, job.source, job.stamp});
        }
      }
      if (nx::perfEnabled && stable && job.mesh.count) {
        auto& p = g_pipelineStats;
        job.settled = settled != 0;
        if (actors[pass].crowded) p.restCrowded += job.draws;
        if (!settled && cached && !job.historical) p.noSlot += job.draws;
        if (settled) {
          p.restCandidates += job.draws;
          if (cached) p.restReady += job.draws;
        }
        if (job.mesh.size() > 192 * 1024) {
          p.restLarge += job.draws;
          if (cached) p.restLargeReady += job.draws;
        }
        if (cached && job.mesh.stride == 28) p.restDepth += job.draws;
        p.restPages = g_rest->usedPages;
      }
      job.cached = cached;
      if (nx::perfEnabled && job.mesh.stride == 28) {
        g_pipelineStats.depthWarm += job.draws;
        if (stable) g_pipelineStats.depthStable += job.draws;
      }
      // The shader sees a single uniform branch for this whole draw.
      // This word is zero on any miss, even for a last-minute pose change.
      auto* meta = job.buffer.data + nx::GeometryVertex::paletteBytes;
      if (cached) {
        // cached_skin reads only the selector and the baked P/N/T stream.
        // Publish metadata without copying a dead palette for every part.
        std::memcpy(meta, pose->meta, 12);
        std::memcpy(meta + 12, &cached, sizeof(cached));
      } else if (pose) {
        pose->copy(job.buffer.data);
      }
#ifdef NG2_NX_SMOKE
      uint64_t address = cached ? g_skins.buffer->getDeviceAddress() + cached : 0;
      std::memcpy(meta + 16, &address, sizeof(address));
      if (nx::CompareNative()) {
        static uint64_t checks;
        bool valid = !(job.buffer.address & 255u);
        static uint64_t bounded;
        const auto bytes = joints * 48;
        if (joints < 256)
          nx::Compared("skin-bounded", bounded, joints != 0 && job.joints <= joints);
        for (unsigned i = 0; i < bytes; ++i)
          valid &= (cached ? pose->packed : job.buffer.data)[i] == source[i ^ 3u];
        nx::Compared("skin-snapshot", checks, valid);
        uint32_t bounds[2], expected[2]{256, 256};
        std::memcpy(bounds, job.buffer.data + nx::GeometryVertex::paletteBytes, sizeof(bounds));
        unsigned found = 0;
        for (unsigned i = 0; i < bytes; i += 4) {
          const uint32_t mag = (uint32_t(source[i] & 127) << 24) | (uint32_t(source[i+1]) << 16) |
                               (uint32_t(source[i+2]) << 8) | source[i+3];
          if (mag < 0x27800000 || mag > 0x44800000) {
            const auto joint = i / 48;
            if (found && expected[0] == joint) continue;
            expected[found++] = joint;
            if (found == 2) break;
          }
        }
        static uint64_t seen[2]{};
        nx::Compared(bounds[0] ? "skin-prefix" : "skin-empty", seen[bounds[0] != 0],
                     bounds[0] == expected[0] && bounds[1] == expected[1]);
      }
#endif
    }
  }
  // Validate every prediction against the final snapshot before the
  // indirect commands are submitted. A changed pose restores the draw.
  for (const auto& test : g_restCulls) {
    auto command = test.visible;
    if (g_skinPalettes[test.job].cached == test.predicted) {
      command.indexCount = test.trimmed.count;
      command.firstIndex = test.trimmed.begin;
      if (nx::perfEnabled && command.indexCount) {
        ++g_pipelineStats.restTrims;
        g_pipelineStats.restSaved += test.visible.indexCount - command.indexCount;
      }
      if (nx::perfEnabled && !command.indexCount) {
        ++g_pipelineStats.staticCulls;
        g_pipelineStats.restHidden += g_skinPalettes[test.job].settled;
        g_pipelineStats.historyHidden += g_skinPalettes[test.job].historical;
        g_pipelineStats.restDepthCulled += test.depth;
        g_pipelineStats.restWhole += test.model;
      }
    }
    std::memcpy(test.output, &command, sizeof(command));
    if (!command.indexCount)
      g_frameCulls[g_frame].decisions.confirm(&test - g_restCulls.data());
  }
  if (nx::perfEnabled && g_gpuTiming[g_frame].stages.sample) {
    for (auto& d : g_gpuTiming[g_frame].stages.draws) {
      if (!d.palette) continue;
      for (const auto& job : g_skinPalettes) {
        if (job.buffer.address != d.palette) continue;
        // A predicted entry is pinned. For an indirect draw, a different
        // valid cache hit may restore it, so check the precise prediction.
        const bool hidden = d.indirect && job.cached && std::any_of(g_restCulls.begin(), g_restCulls.end(),
            [&](const auto& c) { return !c.trimmed.count && &g_skinPalettes[c.job] == &job && c.predicted == job.cached; });
        d.path = hidden ? "culled" : job.settled ? (job.cached ? "settled" : "settling") :
                 job.historical ? "history" : job.cached ? "baked" : "skin";
        break;
      }
    }
  }
  g_skinGroups.clear();
  g_skinPalettes.clear();
  g_restCulls.clear();
  for (const auto& job : g_instanceJobs) {
    const auto size = job.count * nx::InstanceVertex::matrixStride;
    const auto* source = snapshot(job.address, size);
    auto* rows = job.shared + nx::InstanceVertex::matrixOffset;
    auto* mask = job.shared + nx::InstanceBounds::offset;
    uint32_t visible = 0;
    nx::InstanceBounds::Mask shaderBits{};
    // Matrices can change up to Swap. Classify the exact rows written
    // here, using the final packed IDs for indirect draws.
    using TransformMask = nx::InstanceBounds::TransformMask;
    TransformMask transform;
    auto* products = job.transform && job.testBounds && job.bounds.regularMesh ? &transform : nullptr;
    if (job.indirect) {
      visible = job.bounds.compact(source, job.count, rows, products);
      auto command = nx::InstanceCommand::encode(job.indices, visible, shaderBits);
      // The render thread records only the address. As with late matrix
      // data, the worker fills the command before submitting the list.
      std::memcpy(job.shared + nx::InstanceCommand::offset, &command, sizeof(command));
      if (nx::perfEnabled) {
        const uint32_t removed = job.count - command.instanceCount;
        ++g_pipelineStats.indirectDraws;
        g_pipelineStats.compactedInstances += removed;
        g_pipelineStats.compactedIndices += uint64_t(removed) * job.indices;
      }
    } else {
      shaderBits = job.bounds.classify(source, job.count, rows, job.testBounds, products);
    }
    const uint32_t n = job.indirect ? visible : job.count;
    nx::InstanceBounds::writeMasks(mask, n, shaderBits, products);
    if (nx::perfEnabled && job.transform) {
      const auto fast = products ? products->count(n) : 0;
      g_pipelineStats.transformIndices += uint64_t(job.indices) * n;
      g_pipelineStats.transformFast += uint64_t(job.indices) * fast;
      if (fast && fast < n) g_pipelineStats.transformMixed += uint64_t(job.indices) * fast;
    }
#ifdef NG2_NX_SMOKE
    if (nx::CompareNative()) {
      static uint64_t rowChecks = 0, maskChecks = 0;
      const auto bits = job.indirect ? job.bounds.classify(source, job.count) : shaderBits;
      if (job.transform && job.testBounds) {
        static uint64_t checks[3]{};
        auto legal = [](const uint8_t* p, float limit) {
          const float x = std::abs(nx::InstanceBounds::load(p));
          return x == 0 || (x >= 0x1p-48f && x <= limit);
        };
        bool valid = !job.mesh.empty();
        for (size_t j = 0; j < job.mesh.size(); j += nx::InstanceVertex::vertexStride)
          for (unsigned k : {0u, 4u, 8u}) valid &= legal(job.mesh.data() + j + k, 8);
        bool match = true;
        uint32_t hits = 0, slot = 0;
        for (uint32_t i = 0; i < job.count; ++i) {
          if (job.indirect && ((bits[i / 32] >> (i % 32)) & 1u)) continue;
          bool expected = valid;
          for (unsigned k = 0; k < 48; k += 4)
            expected &= legal(source + i * 48 + k, 65536);
          uint32_t word;
          std::memcpy(&word, mask + (slot / 32) * 16 + 4, sizeof(word));
          match &= expected == ((word >> (slot % 32)) & 1u);
          hits += expected;
          ++slot;
        }
        match &= hits == (products ? products->count(n) : 0) && slot == n;
        nx::Compared(hits ? "instance-transform" : "transform-fallback", checks[hits != 0], match);
        if (hits && hits < slot) nx::Compared("transform-mixed", checks[2], match);
      }
      bool same = size + nx::InstanceVertex::matrixOffset <= nx::InstanceVertex::uniformBytes(job.count);
      uint32_t written = 0;
      for (uint32_t i = 0; i < job.count; ++i) {
        if (job.indirect && ((bits[i / 32] >> (i % 32)) & 1u)) continue;
        for (unsigned j = 0; j < 48; ++j) same &= rows[written * 48 + j] == source[i * 48 + (j ^ 3u)];
        ++written;
      }
      if (job.indirect) {
        static uint64_t commands = 0;
        nx::InstanceCommand args{};
        std::memcpy(&args, job.shared + nx::InstanceCommand::offset, sizeof(args));
        nx::InstanceBounds::Mask expected{};
        if (!written) expected[0] = 1;
        nx::Compared("instance-indirect", commands, written == visible && shaderBits == expected &&
                     args.indexCount == job.indices && args.instanceCount == std::max(written, 1u) &&
                     !args.vertexOffset && !args.firstIndex && !args.firstInstance);
      }
      nx::Compared("instance-rows", rowChecks, same);
      bool ok = true;
      for (unsigned i = 0; i < std::max(n, 1u); i += 32) {
        uint32_t pair[2];
        std::memcpy(pair, mask + (i / 32) * 16, sizeof(pair));
        ok &= pair[0] == shaderBits[i / 32] && (products || !pair[1]);
      }
      for (unsigned i = 0; i < job.count; ++i)
        if ((bits[i / 32] >> (i % 32)) & 1u)
          ok &= job.testBounds && nx::CheckClipPlane(job.mesh, source + i * nx::InstanceVertex::matrixStride,
                                                     job.projection);
      nx::Compared("instance-mask", maskChecks, ok);
    }
#endif
    if (nx::perfEnabled && job.testBounds) {
      uint32_t hidden = job.indirect ? job.count - visible : 0;
      if (!job.indirect) {
        for (const auto word : shaderBits) hidden += std::popcount(word);
      }
      g_pipelineStats.testedInstances += job.count;
      g_pipelineStats.hiddenInstances += hidden;
      g_pipelineStats.hiddenIndices += uint64_t(hidden) * job.indices;
    }
    if (g_profile.enabled) g_profile.uploadedBytes += size;
  }
  g_instanceJobs.clear();
}
#endif

// End of frame, before submitting: fills the late ranges' copies and finds
// the ranges written after their draws.
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
// A pending copy had no earlier overlapping read. The prologue cannot
// contain another write to its bytes, so we can append the DMA here.
// Keep the first upload even if the CPU shadow happens to contain zeros.
uint32_t FinishPendingCopy(const FrameRange& frame) {
  const auto address = frame.address;
  auto& history = frame.range->lateBaseline;
  const bool isolated = !g_frameMemExport && !g_exportedGuestMemory && !g_swapBoneSpans &&
                        ShadowUnchanged(address, frame.size, frame.recorded);
  const auto prefix = frame.range->latePrefix;
  if (prefix && frame.size < (64u << 10)) {
    // The full pool remains the lookup key. Only the final DMA is shorter,
    // and the unchanged suffix never acquires a verified shadow stamp.
    const auto length = isolated ? prefix : frame.size;
    if (nx::perfEnabled) g_pipelineStats.late[g_frame].trimmed += frame.size - length;
    const auto upload = AllocateCopySource(length, 16);
    FillLateCopy({address, length, frame.range, upload.data}, FindBoneSnapshot(address, frame.size));
    RecordGuestMemoryCopy(address, upload, length, false);
    NoteShadowWrite(address, length);
    history = {};
#ifdef NG2_NX_SMOKE
    if (nx::CompareNative() && isolated) {
      static uint64_t checks;
      nx::Compared("matrix-dma", checks, length < frame.size && length % nx::InstanceVertex::matrixStride == 0 &&
                   ShadowMatches(address, upload.data, length));
    }
#endif
    return length;
  }
  // The complete range stays in the overlap maps. Only after the last
  // draw can we know that every consumer uses byte-sized joint indices.
  const bool paletteOnly = isolated && prefix == nx::GeometryVertex::paletteBytes;
  const auto size = paletteOnly ? prefix : frame.size;
  // At this point all consumers have registered their reads. A later
  // fallback in the same frame could have invalidated the first bound.
  if (nx::perfEnabled) g_pipelineStats.late[g_frame].trimmed += frame.size - size;
  const auto baseline = history.previous(paletteOnly);
  uint32_t bytes = 0;
  if (isolated && baseline) {
#ifdef NG2_NX_SMOKE
    // Replay just the emitted DMA into a copy of the previously verified
    // bytes. A missing span must fail even if each emitted span is valid.
    static std::vector<uint8_t> replay;
    const bool verify = nx::CompareNative();
    if (verify) {
      const auto* old = ShadowRead(address, size);
      replay.assign(old, old + size);
    }
#endif
    // The current Swap must still be isolated as a whole. Only the
    // earlier baseline can be invalidated one 4 KiB page at a time.
    const auto trusted = [stamp = baseline](uint32_t at) {
      return g_shadowPageStamps[at >> 12] <= stamp;
    };
    const auto start = nx::perfEnabled ? SteadyNs() : 0;
    auto changes = g_guestMemoryShadow.Update(address, guest::Physical(address), size,
                                              nx::LateReadAlias, trusted);
    if (nx::perfEnabled) {
      auto& late = g_pipelineStats.late[g_frame];
      late.diffNs += SteadyNs() - start;
      late.compared += size - changes.forced;
      late.spans += changes.count;
      ++late.pending;
    }
    for (unsigned i = 0; i < changes.count; ++i) {
      const auto span = changes.spans[i];
      auto upload = AllocateCopySource(span.size, 16);
      g_guestMemoryShadow.CopyChanged(span, upload.data);
#ifdef NG2_NX_SMOKE
      if (verify) std::memcpy(replay.data() + (span.address - address), upload.data, span.size);
      else if (!ShadowMatches(span.address, upload.data, span.size)) std::abort();
#endif
      RecordGuestMemoryCopy(span.address, upload, span.size, false);
      NoteShadowWrite(span.address, span.size);
      bytes += span.size;
    }
#ifdef NG2_NX_SMOKE
    if (verify) {
      static uint64_t checks;
      nx::Compared("late-dma", checks, ShadowMatches(address, replay.data(), size));
    }
#endif
  } else {
    auto upload = AllocateCopySource(size, 16);
    FillLateCopy({address, size, frame.range, upload.data}, FindBoneSnapshot(address, size));
    RecordGuestMemoryCopy(address, upload, size, false);
    NoteShadowWrite(address, size);
    bytes = size;
  }
  history.record(paletteOnly, isolated ? g_shadowStamp : 0);
  return bytes;
}
#endif

void FinishGuestMemory() {
  uint64_t startTicks = g_profile.enabled ? TimerTicks() : 0;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  auto* stats = nx::perfEnabled ? &g_pipelineStats.late[g_frame] : nullptr;
  const auto begin = stats ? SteadyNs() : 0;
#endif
  // Find the ranges written after their draws first, against the shadow
  // before the late copies below change it.
  auto check = [](const FrameRange& frameRange) {
    auto& range = *frameRange.range;
    if (g_profile.enabled) {
      g_profile.finishBytes += frameRange.size;
    }
    if (MatchesRangeHash(range, frameRange.address, frameRange.size, g_logicFrameCount) ||
        ShadowMatches(frameRange.address, guest::Physical(frameRange.address), frameRange.size)) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
      // Don't promote a staged stream until the last draw and the usual
      // end-of-frame check agree. A late fill still takes the dynamic path.
      if (range.preparedLoad) {
        if (range.hash && range.preparedLoad == (nx::TextureLoad() >> 1) &&
            !g_frameMemExport && !g_exportedGuestMemory && !range.dynamic && !range.late)
          range.use.ConfirmLoaded(g_logicFrameCount);
        range.preparedLoad = 0;
      }
#endif
      return;
    }
    range.hash = 0;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    range.preparedLoad = 0;
    range.use.Rewritten();
#endif
    if (range.changedFrame + 1 >= g_logicFrameCount) {
      // Checked at every draw this frame and still written after the last.
      range.late = true;
      REXLOG_DEBUG("video: {:#x} ({} bytes) is written after its draws", frameRange.address,
                   frameRange.size);
    } else {
      // Checked once this frame: it may be filled between two of its draws, so from now on
      // check it at every draw.
      range.changedFrame = g_logicFrameCount;
      range.dynamic = true;
    }
  };
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  nx::FinishSchedule<FrameRange> checks;
#endif
  for (auto& frameRange : g_frameRanges) {
    if (frameRange.late()) continue;
    auto& range = *frameRange.range;
    // Ranges unchanged for over a second get checked on every eighth
    // visit (#78). If a draw detects a write, resume checking every visit.
    const bool stable = g_logicFrameCount - range.changedFrame > 60;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    const bool eligible = range.asset.load && range.hash && range.use.Ready() &&
                          !range.dynamic && !range.preparedLoad &&
                          !g_frameMemExport && !g_exportedGuestMemory;
    if (!checks.due(frameRange, stable, eligible)) continue;
#else
    if (stable && (range.finishTurn++ + (frameRange.address * 0x9E3779B1u >> 29)) % 8 != 0)
      continue;
#endif
    check(frameRange);
  }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  while (auto* early = checks.take()) check(*early);
  // Let the render thread encode large static batches during pose and
  // late copy preparation. The suffix still executes after the prefix.
  if (g_prologueOpen[g_frame] && g_earlyPrologue[g_frame].empty() &&
      nx::FramePipeline::sceneCopies(nx::StreamingTextures(), ResolveReadbacksQueued(g_frame),
                                    g_prologueCopies[g_frame].size()) &&
      !g_profile.enabled && !g_traceFile && RenderThreadEnabled() && nx::NativeEnabled() &&
      nx::OverlapFrames() && FrameSlots() == nx::FramePipeline::slots)
    EncodeCopyPrefix(g_frame, false);
  const auto checked = stats ? SteadyNs() : 0;
  FillInstancePalettes();
  const auto packed = stats ? SteadyNs() : 0;
#endif
  for (auto& frameRange : g_frameRanges) {
    if (!frameRange.late()) continue;
    auto bytes = frameRange.size;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    if (frameRange.pending()) {
      bytes = FinishPendingCopy(frameRange);
    } else
#endif
    {
      FillLateCopy(frameRange, FindBoneSnapshot(frameRange.address, frameRange.size));
      NoteShadowWrite(frameRange.address, frameRange.size);
    }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    if (stats) stats->transferred += bytes;
#endif
    if (g_profile.enabled) g_profile.uploadedBytes += bytes;
  }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  const auto cleanup = stats ? SteadyNs() : 0;
#endif
  g_frameRanges.clear();
#if !defined(__SWITCH__)
  g_frameReads.clear();
  g_frameReadKeys.clear();
#endif
  g_frameMemExport = false;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (stats) {
    ++stats->frames;
    stats->checkNs += checked - begin;
    stats->paletteNs += packed - checked;
    const auto finished = SteadyNs();
    stats->uploadNs += finished - packed;
    stats->cleanupNs += finished - cleanup;
  }
  if (g_prologueMode) g_readMap.reset();
  g_latePages.reset();
  g_lastPalette = 0;
#endif
  if (g_profile.enabled) {
    g_profile.finishNs += TicksToNs(TimerTicks() - startTicks);
  }
}

// Shaders ---------------------------------------------------------------------

const ShaderCacheEntry* FindShaderCacheEntry(uint64_t hash) {
  if (!g_shaderCacheHasMasks) {  // (a real reference: links only against a current cache)
    return nullptr;
  }
  auto* begin = g_shaderCacheEntries;
  auto* end = g_shaderCacheEntries + g_shaderCacheEntryCount;
  auto* it = std::lower_bound(begin, end, hash, [](const ShaderCacheEntry& entry,
                                                   uint64_t value) { return entry.hash < value; });
  return (it != end && it->hash == hash) ? it : nullptr;
}

// Vertex shaders ask for round toward zero (docs/shaders.md); a GPU without
// it gets them without: the capability, its extension and the mode removed.
// NG2_RTZ=0 removes it everywhere (a test switch for #18, Intel Arc).
bool RoundTowardZero() {
  static const bool on = [] {
    const char* v = std::getenv("NG2_RTZ");
    return g_device->getCapabilities().roundingModeRTZ && !(v && v[0] == '0');
  }();
  return on;
}

void DropRoundTowardZero(std::vector<uint8_t>& spirv) {
  constexpr uint32_t kOpExtension = 10, kOpExecutionMode = 16, kOpCapability = 17;
  constexpr uint32_t kRoundingModeRTZ = 4463, kCapabilityRTZ = 4468;
  std::vector<uint32_t> words(spirv.size() / 4);
  std::memcpy(words.data(), spirv.data(), words.size() * 4);
  std::vector<uint32_t> kept(words.begin(), words.begin() + std::min<size_t>(5, words.size()));
  for (size_t at = 5; at < words.size();) {
    uint32_t opcode = words[at] & 0xFFFF, count = words[at] >> 16;
    if (count == 0 || at + count > words.size()) {
      return;  // not well formed: left alone
    }
    bool drop = (opcode == kOpCapability && words[at + 1] == kCapabilityRTZ) ||
                (opcode == kOpExecutionMode && count > 2 && words[at + 2] == kRoundingModeRTZ) ||
                (opcode == kOpExtension &&
                 std::strncmp(reinterpret_cast<const char*>(&words[at + 1]), "SPV_KHR_float_controls",
                              (count - 1) * 4) == 0);
    if (!drop) {
      kept.insert(kept.end(), words.begin() + at, words.begin() + at + count);
    }
    at += count;
  }
  spirv.resize(kept.size() * 4);
  std::memcpy(spirv.data(), kept.data(), spirv.size());
}

// On NVIDIA the shaders that hide cut-off parts interpolate the part id
// themselves where the GPU has fragment shader barycentrics: its hardware
// interpolation is a hair off there (speckled cut limbs). Elsewhere the
// hardware's is exact enough. NG2_BARYCENTRIC=1 or 0 forces it on or off.
bool UsesBarycentricVariant(const ShaderCacheEntry* entry) {
  static const bool barycentric = [] {
    const char* v = std::getenv("NG2_BARYCENTRIC");
    bool wanted = v ? v[0] == '1' : g_device->getDescription().vendor == RenderDeviceVendor::NVIDIA;
    bool on = g_device->getCapabilities().fragmentShaderBarycentric && wanted;
    REXLOG_INFO("video: part ids interpolated {}", on ? "from barycentrics" : "by the hardware");
    return on;
  }();
  return barycentric && entry && entry->barycentricSpirvSize;
}

constexpr uint64_t kCompositePixelShader = 0xEAE805C57979C8A5;

RenderShader* HostShader(const ShaderCacheEntry* entry) {
  auto& host = g_hostShaders[entry];
  if (!host) {
    if (!g_spirvCache) {
      g_spirvCache = std::make_unique<uint8_t[]>(g_spirvCacheDecompressedSize);
      ZSTD_decompress(g_spirvCache.get(), g_spirvCacheDecompressedSize, g_compressedSpirvCache,
                      g_spirvCacheCompressedSize);
    }
    bool variant = UsesBarycentricVariant(entry);
    const uint8_t* encoded =
        g_spirvCache.get() + (variant ? entry->barycentricSpirvOffset : entry->spirvOffset);
    uint32_t encodedSize = variant ? entry->barycentricSpirvSize : entry->spirvSize;
#ifdef __SWITCH__
    MakeTimer made(g_frameStats.shaders, g_frameStats.shaderNs);
    host = g_device->createShader(encoded, encodedSize, "main", RenderShaderFormat::DEKO3D);
#else
    size_t size = smolv::GetDecodedBufferSize(encoded, encodedSize);
    std::vector<uint8_t> spirv(size);
    if (smolv::Decode(encoded, encodedSize, spirv.data(), size)) {
      MakeTimer made(g_frameStats.shaders, g_frameStats.shaderNs);
#ifdef NG2_NX_SMOKE
      if (entry->hash == kCompositePixelShader && !variant) {
        spirv.assign(g_ng2CompositeSpirv.begin(), g_ng2CompositeSpirv.end());
        REXLOG_INFO("NG2 NX: TU3 composite shader uses the sampled color directly");
      } else if (!variant) {
        auto program = Ng2SceneShader(entry->hash);
        if (!program.empty()) spirv.assign(program.begin(), program.end());
      }
#endif
      if (!RoundTowardZero()) {
        DropRoundTowardZero(spirv);
      }
      host = g_device->createShader(spirv.data(), spirv.size(), "main", RenderShaderFormat::SPIRV);
    }
#endif
  }
  return host.get();
}

RenderShader* GetHostShader(GuestShader& guestShader) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (!guestShader.entry) return nullptr;
  if (nx::perfEnabled) {
    ++g_pipelineStats.shaderRequests;
    g_pipelineStats.shaderReused += guestShader.host != nullptr;
  }
  if (!guestShader.host) guestShader.host = HostShader(guestShader.entry);
#ifdef NG2_NX_SMOKE
  if (nx::CompareNative()) {
    static thread_local uint64_t checks{};
    auto it = g_hostShaders.find(guestShader.entry);
    nx::Compared("shader-host", checks, it != g_hostShaders.end() && it->second.get() == guestShader.host);
  }
#endif
  return guestShader.host;
#else
  return guestShader.entry ? HostShader(guestShader.entry) : nullptr;
#endif
}


// Textures --------------------------------------------------------------------

struct TextureFormatInfo {
  RenderFormat format = RenderFormat::UNKNOWN;
  uint32_t blockSize = 1;      // texels per block side
  uint32_t bytesPerBlock = 0;
};

TextureFormatInfo GetTextureFormatInfo(xenos::TextureFormat format) {
  using F = xenos::TextureFormat;
  switch (format) {
    case F::k_8: return {RenderFormat::R8_UNORM, 1, 1};
    case F::k_8_8: return {RenderFormat::R8G8_UNORM, 1, 2};
    case F::k_8_8_8_8:
    case F::k_8_8_8_8_A:
    case F::k_8_8_8_8_AS_16_16_16_16: return {RenderFormat::R8G8B8A8_UNORM, 1, 4};
    case F::k_2_10_10_10:
    case F::k_2_10_10_10_AS_16_16_16_16: return {RenderFormat::R10G10B10A2_UNORM, 1, 4};
    // Red in the low bits: swapped with blue at upload (SwapRedBlue565), as Xenia does.
    case F::k_5_6_5: return {RenderFormat::B5G6R5_UNORM, 1, 2};
    case F::k_16: return {RenderFormat::R16_UNORM, 1, 2};
    case F::k_16_16: return {RenderFormat::R16G16_UNORM, 1, 4};
    case F::k_16_16_16_16: return {RenderFormat::R16G16B16A16_UNORM, 1, 8};
    case F::k_16_FLOAT: return {RenderFormat::R16_FLOAT, 1, 2};
    case F::k_16_16_FLOAT: return {RenderFormat::R16G16_FLOAT, 1, 4};
    case F::k_16_16_16_16_FLOAT:
    case F::k_16_16_16_16_EXPAND: return {RenderFormat::R16G16B16A16_FLOAT, 1, 8};
    case F::k_32_FLOAT: return {RenderFormat::R32_FLOAT, 1, 4};
    case F::k_32_32_FLOAT: return {RenderFormat::R32G32_FLOAT, 1, 8};
    case F::k_32_32_32_32_FLOAT: return {RenderFormat::R32G32B32A32_FLOAT, 1, 16};
    case F::k_DXT1: return {RenderFormat::BC1_UNORM, 4, 8};
    case F::k_DXT2_3: return {RenderFormat::BC2_UNORM, 4, 16};
    case F::k_DXT4_5: return {RenderFormat::BC3_UNORM, 4, 16};
    case F::k_DXN: return {RenderFormat::BC5_UNORM, 4, 16};
    case F::k_DXT5A: return {RenderFormat::BC4_UNORM, 4, 8};
    default: return {};
  }
}

// k_5_6_5 keeps red in the low 5 bits; the host format (VK R5G6B5_PACK16,
// DXGI B5G6R5) has it in the high ones.
void SwapRedBlue565(std::span<uint8_t> data) {
  for (size_t i = 0; i + 1 < data.size(); i += 2) {
    uint16_t v;
    std::memcpy(&v, data.data() + i, 2);
    v = uint16_t((v >> 11) | (v & 0x07E0) | (v << 11));
    std::memcpy(data.data() + i, &v, 2);
  }
}

// Address of block (x, y) in a tiled 2D texture, from Xenia
// (texture_util.cc, after UModel's UnTexture.cpp).
int32_t TiledOffset2D(int32_t x, int32_t y, uint32_t pitch, uint32_t bytesPerBlockLog2) {
  pitch = (pitch + 31) & ~31u;
  int32_t macro = ((x >> 5) + (y >> 5) * int32_t(pitch >> 5)) << (bytesPerBlockLog2 + 7);
  int32_t micro = ((x & 7) + ((y & 0xE) << 2)) << bytesPerBlockLog2;
  int32_t offset = macro + ((micro & ~0xF) << 1) + (micro & 0xF) + ((y & 1) << 4);
  return ((offset & ~0x1FF) << 3) + ((y & 16) << 7) + ((offset & 0x1C0) << 2) +
         (((((y & 8) >> 2) + (x >> 3)) & 3) << 6) + (offset & 0x3F);
}

void EndianSwap(uint8_t* data, size_t size, xenos::Endian endian) {
  switch (endian) {
    // Whole words (the compiler vectorizes these loops).
    case xenos::Endian::k8in16:
      for (size_t i = 0; i + 1 < size; i += 2) {
        uint16_t v;
        std::memcpy(&v, data + i, 2);
        v = rex::byte_swap(v);
        std::memcpy(data + i, &v, 2);
      }
      break;
    case xenos::Endian::k8in32:
      for (size_t i = 0; i + 3 < size; i += 4) {
        uint32_t v;
        std::memcpy(&v, data + i, 4);
        v = rex::byte_swap(v);
        std::memcpy(data + i, &v, 4);
      }
      break;
    case xenos::Endian::k16in32:
      for (size_t i = 0; i + 3 < size; i += 4) {
        uint32_t v;
        std::memcpy(&v, data + i, 4);
        v = (v >> 16) | (v << 16);
        std::memcpy(data + i, &v, 4);
      }
      break;
    default:
      break;
  }
}

RenderSwizzle ConvertSwizzle(uint32_t component) {
  switch (component) {
    case 0: return RenderSwizzle::R;
    case 1: return RenderSwizzle::G;
    case 2: return RenderSwizzle::B;
    case 3: return RenderSwizzle::A;
    case 4: return RenderSwizzle::ZERO;
    default: return RenderSwizzle::ONE;
  }
}

RenderTextureAddressMode ConvertClamp(xenos::ClampMode mode) {
  switch (mode) {
    case xenos::ClampMode::kRepeat: return RenderTextureAddressMode::WRAP;
    case xenos::ClampMode::kMirroredRepeat: return RenderTextureAddressMode::MIRROR;
    case xenos::ClampMode::kMirrorClampToEdge:
    case xenos::ClampMode::kMirrorClampToHalfway: return RenderTextureAddressMode::MIRROR_ONCE;
    case xenos::ClampMode::kClampToBorder:
    case xenos::ClampMode::kMirrorClampToBorder:
      return TestNoBorder() ? RenderTextureAddressMode::CLAMP : RenderTextureAddressMode::BORDER;
    default: return RenderTextureAddressMode::CLAMP;
  }
}

uint32_t GetSampler(const xenos::xe_gpu_texture_fetch_t& fetch, bool smoothNormals,
                    int32_t bias, int32_t forced, bool* resident = nullptr) {
  if (resident) *resident = false;
  RenderSamplerDesc desc;
  desc.addressU = ConvertClamp(fetch.clamp_x);
  desc.addressV = ConvertClamp(fetch.clamp_y);
  desc.addressW = ConvertClamp(fetch.clamp_z);
  desc.magFilter = fetch.mag_filter == xenos::TextureFilter::kPoint ? RenderFilter::NEAREST
                                                                    : RenderFilter::LINEAR;
  desc.minFilter = fetch.min_filter == xenos::TextureFilter::kPoint ? RenderFilter::NEAREST
                                                                    : RenderFilter::LINEAR;
  desc.mipmapMode = fetch.mip_filter == xenos::TextureFilter::kLinear ? RenderMipmapMode::LINEAR
                                                                       : RenderMipmapMode::NEAREST;
  // The texture views hold only the levels the fetch constant has.
  // Without a base address only the mips are there (Xenia's
  // GetSubresourcesFromFetchConstant).
  desc.minLOD = float(fetch.base_address ? uint32_t(fetch.mip_min_level)
                                         : std::max(uint32_t(fetch.mip_min_level), 1u));
  desc.maxLOD = fetch.mip_filter == xenos::TextureFilter::kBaseMap ? desc.minLOD : FLT_MAX;
  // Normal Map Filtering, Trilinear: a normal map filtered between its mips too
  // (trilinear), so the line where one mip gives way to the next doesn't
  // slide over lit surfaces and their highlights.
  if (smoothNormals && fetch.mip_filter != xenos::TextureFilter::kBaseMap) {
    desc.magFilter = RenderFilter::LINEAR;
    desc.minFilter = RenderFilter::LINEAR;
    desc.mipmapMode = RenderMipmapMode::LINEAR;
  }
  desc.mipLODBias = std::clamp(float(fetch.lod_bias) / 32.0f, -15.0f, 15.0f);
  if (bias == 1 || bias == 2) {
    desc.mipLODBias = bias == 1 ? 0.0f : -1.0f;
  }
  // Anisotropy as the fetch constant asks (1x-16x), for filtered mipmapped
  // sampling like Xenia's; it implies linear filtering.
  uint32_t aniso = uint32_t(fetch.aniso_filter);
  if (forced >= 0) {
    aniso = uint32_t(forced);  // the player's choice, as Xenia's anisotropic_override
  }
  if (aniso >= 2 && aniso <= 5 && fetch.mip_filter != xenos::TextureFilter::kBaseMap &&
      desc.minFilter == RenderFilter::LINEAR && desc.magFilter == RenderFilter::LINEAR) {
    desc.anisotropyEnabled = true;
    desc.maxAnisotropy = 1u << (aniso - 1);
  }
  // By field: the desc has padding bytes.
  float lod[3] = {desc.minLOD, desc.maxLOD, desc.mipLODBias};
  uint32_t keyData[10] = {uint32_t(desc.addressU), uint32_t(desc.addressV),
                          uint32_t(desc.addressW), uint32_t(desc.magFilter),
                          uint32_t(desc.minFilter), uint32_t(desc.mipmapMode),
                          desc.anisotropyEnabled ? desc.maxAnisotropy : 0u};
  std::memcpy(&keyData[7], lod, sizeof(lod));
  uint64_t hash = XXH3_64bits(keyData, sizeof(keyData));
  auto& sampler = g_samplers[hash];
  if (!sampler.second) {
    if (g_nextSampler >= SAMPLER_DESCRIPTOR_COUNT) {
      return SAMPLER_LINEAR_CLAMP;
    }
    sampler.first = g_nextSampler++;
    sampler.second = g_device->createSampler(desc);
    RenderSampler* made = sampler.second.get();
    uint32_t index = sampler.first;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    // The two center taps have zero derivatives. Explicit LOD zero must
    // use the same filter, without anisotropy or a forced minimum level.
    // The negative gameplay bias still clamps to the only mip at zero.
    g_unormSampler[index] = made && !desc.anisotropyEnabled;
    const bool clamped = g_unormSampler[index] && desc.minLOD == 0 &&
        desc.addressU == RenderTextureAddressMode::CLAMP && desc.addressV == RenderTextureAddressMode::CLAMP;
    g_rimSampler[index] = clamped ? (desc.maxLOD == 0 ? nx::AlphaRim::base : nx::AlphaRim::single)
                                  : nx::AlphaRim::none;
    g_screenSampler[index] = g_unormSampler[index] && desc.minLOD == 0 && desc.minFilter == desc.magFilter;
    g_wrapSampler[index] = g_screenSampler[index] && desc.addressU == RenderTextureAddressMode::WRAP &&
                           desc.addressV == RenderTextureAddressMode::WRAP;
    g_exposureSampler[index] = g_screenSampler[index] && desc.mipLODBias <= 0;
    // A receiver tests R == G, not R == 1. Both SNORM channels
    // contain 1. A black border mixes in the same zero for both.
    // This proof is only for the receiver, never for either filter.
    g_momentSampler[index] = g_screenSampler[index] && desc.borderColor == RenderBorderColor::OPAQUE_BLACK;
#endif
    OnRenderThread([=](RenderCommandList*) { g_samplerDescriptorSet->setSampler(index, made); });
  }
  if (resident) *resident = sampler.second != nullptr;
  return sampler.first;
}

// Where each level of a guest texture lies in memory (Xenia's
// texture_util::GetGuestTextureLayout and GetPackedMipOffset, 2D only).
struct LevelLayout {
  uint32_t width, height;     // texels
  uint32_t pitchBlocks;       // row pitch, aligned to a 32-block tile
  uint32_t offsetX, offsetY;  // blocks into the packed mip tail
  uint64_t start;             // bytes from the base or mip address
  uint64_t size;              // bytes from start the level spans
};
struct TextureLayout {
  // Both Xenos mip level fields are four bits. Keep the layout local:
  // even cached textures can need hundreds of these per frame.
  std::array<LevelLayout, 16> levels;
  uint32_t levelCount = 1;
  uint32_t mipAddress = 0;          // guest physical
  uint64_t mipsSize = 0;            // bytes from mipAddress the mips span
};

uint32_t Log2Ceil(uint32_t value) { return uint32_t(std::bit_width(value - 1)); }

// Bytes a level spans from its start. Tiled addresses of the last tile can
// reach past pitch x rows (the 8-bit last row of a 300x145 HUD texture):
// Xenia's GetTiledAddressUpperBound2D, from the origin of the last 32x32 tile.
uint64_t LevelExtent(bool tiled, uint32_t pitchBlocks, uint32_t rightBlocks,
                     uint32_t bottomBlocks, uint32_t bytesPerBlock) {
  if (!tiled) {
    return uint64_t(pitchBlocks) * (bottomBlocks - 1) * bytesPerBlock +
           uint64_t(rightBlocks) * bytesPerBlock;
  }
  uint32_t bppLog2 = uint32_t(std::countr_zero(bytesPerBlock));
  uint64_t bound = uint32_t(TiledOffset2D(int32_t((rightBlocks - 1) & ~31u),
                                          int32_t((bottomBlocks - 1) & ~31u), pitchBlocks,
                                          bppLog2));
  return bound + (bppLog2 == 0 ? 0xA00 : bppLog2 == 1 ? 0xC00 : 0x400u << bppLog2);
}

// Levels from packedLevel on share one 32x32 tile, each at its own offset:
// 16 texels across for the first (down for wide textures), then 8 and 4, then
// the 2x2 and 1x1 ones along the other axis.
void PackedMipOffset(uint32_t width, uint32_t height, uint32_t level, uint32_t blockSize,
                     uint32_t& x, uint32_t& y) {
  uint32_t log2Width = Log2Ceil(width), log2Height = Log2Ceil(height);
  uint32_t log2Size = std::min(log2Width, log2Height);
  uint32_t packedBase = log2Size > 4 ? log2Size - 4 : 0;
  uint32_t packed = level - packedBase;
  bool wide = log2Width > std::max(log2Height, 1u);  // 2x1 packs like a square
  x = y = 0;
  if (packed < 3) {
    (wide ? y : x) = 16 >> packed;
  } else if (wide) {
    x = (1u << (log2Width - packedBase)) >> (packed - 2);
  } else {
    y = (1u << (log2Height - packedBase)) >> (packed - 2);
  }
  x /= blockSize;
  y /= blockSize;
}

TextureLayout GetTextureLayout(const xenos::xe_gpu_texture_fetch_t& fetch,
                               const TextureFormatInfo& info, uint32_t width, uint32_t height) {
  TextureLayout layout;
  auto blocks = [&](uint32_t texels) { return (texels + info.blockSize - 1) / info.blockSize; };
  bool oneD = fetch.dimension == xenos::DataDimension::k1D;
  // (1D textures don't pack their mips: Xenia ignores the flag there.)
  uint32_t log2Size = std::min(Log2Ceil(width), Log2Ceil(height));
  uint32_t packedLevel =
      fetch.packed_mips && !oneD ? (log2Size > 4 ? log2Size - 4 : 0) : ~0u;

  LevelLayout base = {width, height};
  uint32_t pitchTexels = std::max(uint32_t(fetch.pitch) << 5, width);
  base.pitchBlocks = (blocks(pitchTexels) + 31) & ~31u;
  if (packedLevel == 0) {
    PackedMipOffset(width, height, 0, info.blockSize, base.offsetX, base.offsetY);
  }
  base.size = LevelExtent(fetch.tiled, base.pitchBlocks, blocks(width) + base.offsetX,
                          blocks(height) + base.offsetY, info.bytesPerBlock);
  layout.levels[0] = base;

  // With the base in the mip tail, the whole tail is at the base address.
  uint32_t mipPage = packedLevel == 0 && fetch.base_address ? uint32_t(fetch.base_address)
                                                            : uint32_t(fetch.mip_address);
  // No mips for 1D or stacked textures (sampled as one 2D slice).
  uint32_t sizeMaxLevel = uint32_t(std::bit_width(std::max(width, height)) - 1);
  uint32_t maxLevel = 0;
  if (mipPage && !oneD && !fetch.stacked) {
    maxLevel = std::max(std::min(uint32_t(fetch.mip_max_level), sizeMaxLevel),
                        std::min(uint32_t(fetch.mip_min_level), sizeMaxLevel));
  }
  layout.mipAddress = mipPage << 12;
  // Mips are laid out as for power-of-two base sizes, each level's rows
  // aligned to 32 blocks (linear ones to 256 bytes) and its storage to 4 KB.
  uint32_t pitchAlignment = fetch.tiled ? 32 : std::max(256 / info.bytesPerBlock, 32u);
  uint64_t offset = 0;
  for (uint32_t level = 1; level <= maxLevel; level++) {
    uint32_t stored = std::min(level, packedLevel);
    LevelLayout mip = {std::max(width >> level, 1u), std::max(height >> level, 1u)};
    uint32_t pitch = blocks(std::max(std::bit_ceil(width) >> stored, 1u));
    mip.pitchBlocks = (pitch + pitchAlignment - 1) / pitchAlignment * pitchAlignment;
    if (level >= packedLevel) {
      PackedMipOffset(width, height, level, info.blockSize, mip.offsetX, mip.offsetY);
    }
    mip.start = offset;
    mip.size = LevelExtent(fetch.tiled, mip.pitchBlocks, blocks(mip.width) + mip.offsetX,
                           blocks(mip.height) + mip.offsetY, info.bytesPerBlock);
    layout.mipsSize = std::max(layout.mipsSize, mip.start + mip.size);
    if (level < packedLevel) {
      uint32_t rows = (blocks(std::max(std::bit_ceil(height) >> stored, 1u)) + 31) & ~31u;
      offset += (uint64_t(mip.pitchBlocks) * rows * info.bytesPerBlock + 0xFFF) & ~0xFFFull;
    }
    layout.levels[layout.levelCount++] = mip;
  }
  return layout;
}

// Untiles one level into rows of its blocks. data and size: the memory at
// the level's base or mip address, endian swapped.
// A tiled level's rows, a block at a time: Bytes fixed so each copy is a
// move, not a memcpy call (8- and 16-bit textures made one call a texel).
template <uint32_t Bytes>
void CopyTiledRows(const LevelLayout& level, uint32_t blocksX, uint32_t blocksY, uint32_t bppLog2,
                   const uint8_t* data, uint64_t size, uint8_t* out) {
  // In Xenos tiling a run of texels along x is contiguous: 8 one-byte texels,
  // else 16 bytes' worth (x's low bits land in the address's low 3 or 4 bits).
  constexpr uint32_t kRun = Bytes == 1 ? 8 : (Bytes >= 16 ? 1 : 16 / Bytes);
  bool aligned = level.offsetX % kRun == 0;
  for (uint32_t y = 0; y < blocksY; y++) {
    uint8_t* row = out + uint64_t(y) * blocksX * Bytes;
    int32_t guestY = int32_t(y + level.offsetY);
    uint32_t x = 0;
    if (aligned) {
      for (; x + kRun <= blocksX; x += kRun) {
        int32_t offset =
            TiledOffset2D(int32_t(x + level.offsetX), guestY, level.pitchBlocks, bppLog2);
        if (offset >= 0 && uint64_t(offset) + kRun * Bytes <= size) {
          std::memcpy(row + x * Bytes, data + offset, kRun * Bytes);
        } else if (offset >= 0) {
          for (uint32_t k = 0; k < kRun && uint64_t(offset) + (k + 1) * Bytes <= size; k++) {
            std::memcpy(row + (x + k) * Bytes, data + offset + k * Bytes, Bytes);
          }
        }
      }
    }
    for (; x < blocksX; x++) {
      int32_t offset = TiledOffset2D(int32_t(x + level.offsetX), guestY, level.pitchBlocks, bppLog2);
      if (offset >= 0 && uint64_t(offset) + Bytes <= size) {
        std::memcpy(row + x * Bytes, data + offset, Bytes);
      }
    }
  }
}

void CopyLevel(const xenos::xe_gpu_texture_fetch_t& fetch, const TextureFormatInfo& info,
               const LevelLayout& level, const uint8_t* data, uint64_t size, uint8_t* out) {
  uint32_t blocksX = (level.width + info.blockSize - 1) / info.blockSize;
  uint32_t blocksY = (level.height + info.blockSize - 1) / info.blockSize;
  uint32_t bppLog2 = uint32_t(std::countr_zero(info.bytesPerBlock));
  uint64_t rowBytes = uint64_t(blocksX) * info.bytesPerBlock;
  uint64_t linearRowBytes = uint64_t(level.pitchBlocks) * info.bytesPerBlock;
  if (level.start >= size) {
    return;
  }
  data += level.start;
  size -= level.start;
  if (fetch.tiled) {
    switch (info.bytesPerBlock) {
      case 1: return CopyTiledRows<1>(level, blocksX, blocksY, bppLog2, data, size, out);
      case 2: return CopyTiledRows<2>(level, blocksX, blocksY, bppLog2, data, size, out);
      case 4: return CopyTiledRows<4>(level, blocksX, blocksY, bppLog2, data, size, out);
      case 8: return CopyTiledRows<8>(level, blocksX, blocksY, bppLog2, data, size, out);
      case 16: return CopyTiledRows<16>(level, blocksX, blocksY, bppLog2, data, size, out);
      default: break;
    }
  }
  for (uint32_t y = 0; y < blocksY; y++) {
    uint8_t* row = out + y * rowBytes;
    uint32_t guestY = y + level.offsetY;
    if (fetch.tiled) {
      for (uint32_t x = 0; x < blocksX; x++) {
        int32_t offset = TiledOffset2D(int32_t(x + level.offsetX), int32_t(guestY),
                                       level.pitchBlocks, bppLog2);
        if (offset >= 0 && uint64_t(offset) + info.bytesPerBlock <= size) {
          std::memcpy(row + x * info.bytesPerBlock, data + offset, info.bytesPerBlock);
        }
      }
    } else {
      uint64_t start = guestY * linearRowBytes + uint64_t(level.offsetX) * info.bytesPerBlock;
      if (start + rowBytes <= size) {
        std::memcpy(row, data + start, rowBytes);
      }
    }
  }
}

std::unique_ptr<HostTexture> UploadTextureLevels(const TextureFormatInfo& info,
                                                 const TextureLayout& layout, const Upload* uploads,
                                                 uint32_t swizzle) {
  const auto width = layout.levels[0].width, height = layout.levels[0].height;
  const uint32_t levelCount = layout.levelCount;
  std::unique_ptr<HostTexture> host;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  const bool plane = info.format == RenderFormat::R8_UNORM && nx::NativeEnabled() &&
                     g_idlePlanes.eligible(width, height, levelCount, swizzle);
  if (plane) host = g_idlePlanes.take(width, height);
#ifdef NG2_NX_SMOKE
  if (host && nx::CompareNative()) {
    static uint64_t checks;
    nx::Compared("image-plane", checks, host->width == width && host->height == height &&
                 host->format == info.format && host->view && !host->descriptor &&
                 host->layout == RenderTextureLayout::SHADER_READ && !host->copyTicket);
  }
#endif
#endif
  if (!host) {
    host = std::make_unique<HostTexture>();
    host->width = width;
    host->height = height;
    host->format = info.format;
    host->texture = g_device->createTexture(RenderTextureDesc::Texture2D(width, height, levelCount, info.format));
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    host->uploadPlane = plane;
#endif
  }
  if (!host->texture) {
    REXLOG_ERROR("video: no {}x{} texture", width, height);
    return nullptr;
  }
  Transition(*host, RenderTextureLayout::COPY_DEST);
  for (uint32_t i = 0; i < levelCount; i++) {
    const LevelLayout& level = layout.levels[i];
    uint32_t rowTexels = (level.width + info.blockSize - 1) / info.blockSize * info.blockSize;
    CommandList()->copyTextureRegion(
        RenderTextureCopyLocation::Subresource(host->texture.get(), i),
        RenderTextureCopyLocation::PlacedFootprint(uploads[i].buffer, info.format, level.width,
                                                   level.height, 1, rowTexels,
                                                   uploads[i].offset));
  }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  // The complete mip chain shares the last copy's dependency. Only
  // a later Full on this list can cover the transition to sampling.
  host->copyTicket = g_copyOrder.record(g_frameCount);
#endif

  if (!host->view) {
    RenderTextureViewDesc viewDesc;
    viewDesc.format = info.format;
    viewDesc.dimension = RenderTextureViewDimension::TEXTURE_2D;
    viewDesc.mipLevels = levelCount;
    viewDesc.componentMapping = RenderComponentMapping(
        ConvertSwizzle(swizzle & 7), ConvertSwizzle((swizzle >> 3) & 7),
        ConvertSwizzle((swizzle >> 6) & 7), ConvertSwizzle((swizzle >> 9) & 7));
    host->view = host->texture->createTextureView(viewDesc);
  }
  host->descriptor = g_descriptors.Allocate();
  if (host->descriptor) {
    auto source = PostSource::Other;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    if (host->view && IsUnormColor(info.format)) source = PostSource::Unorm;
#endif
    WriteTextureDescriptor(host->descriptor, host->texture.get(), host->view.get(), source);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    if (source == PostSource::Unorm && ((swizzle >> 9) & 7) == 3 &&
        (info.format == RenderFormat::BC2_UNORM || info.format == RenderFormat::BC3_UNORM))
      g_alphaRim[host->descriptor] = nx::AlphaRim::scan(uploads[0].data, width, height,
          info.format == RenderFormat::BC3_UNORM, levelCount);
    if (source == PostSource::Unorm && info.format == RenderFormat::BC3_UNORM &&
        info.blockSize == 4 && info.bytesPerBlock == 16)
      g_blackMask[host->descriptor] = nx::BlackMask::bc3(uploads[0].data, width, height, levelCount, swizzle);
    const bool bc1 = info.format == RenderFormat::BC1_UNORM;
    if (source == PostSource::Unorm && (bc1 || info.format == RenderFormat::BC3_UNORM) &&
        info.blockSize == 4 && info.bytesPerBlock == (bc1 ? 8 : 16) && !g_blackMask[host->descriptor])
      g_positiveRGB[host->descriptor] = nx::PositiveRGB::scan(uploads[0].data, width, height, bc1,
                                                              levelCount, swizzle);
#endif
  }
  return host;
}

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
bool IsClearedShadow(const uint8_t* data, size_t bytes) {
  static constexpr uint8_t zeros[4096]{};
  for (size_t off = 0; off < bytes; off += sizeof(zeros)) {
    if (std::memcmp(data + off, zeros, std::min(sizeof(zeros), bytes - off))) return false;
  }
  return true;
}
#endif

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
// Only complete rows of block-compressed data can bypass the initial
// clear. The entire final tile must fit in the original private snapshot.
template<unsigned Bytes>
bool UploadBlocks(const LevelLayout& level, std::span<const uint8_t> snapshot, uint8_t* dst) {
  if (level.start >= snapshot.size()) return false;
  const auto src = snapshot.subspan(level.start);
  const auto width = (level.width + 3) / 4, height = (level.height + 3) / 4;
  using Tiles = nx::BlockTiles<Bytes>;
  if (!Tiles::copy(width, height, level.pitchBlocks, level.offsetX, level.offsetY,
                   src.data(), src.size(), dst, TiledOffset2D)) return false;
  const uint64_t bytes = uint64_t(width) * height * Bytes;
  if (nx::perfEnabled) {
    ++g_pipelineStats.blockLevels;
    g_pipelineStats.blockUploadBytes += bytes;
  }
#ifdef NG2_NX_SMOKE
  if (nx::CompareNative()) {
    static thread_local uint64_t checks;
    std::vector<uint8_t> ref(bytes);
    CopyTiledRows<Bytes>(level, width, height, Tiles::logBytes, src.data(), src.size(), ref.data());
    nx::Compared(Bytes == 8 ? "tile-8" : "tile-16", checks, !std::memcmp(ref.data(), dst, bytes));
  }
#endif
  return true;
}
#endif

// Uploads a guest texture and its mips: endian swap, untile.
std::unique_ptr<HostTexture> CreateTexture(const xenos::xe_gpu_texture_fetch_t& fetch,
                                           const TextureFormatInfo& info,
                                           const TextureLayout& layout, const uint8_t* baseData,
                                           uint64_t baseSize, const uint8_t* mipData,
                                           uint64_t mipSize, bool* retry = nullptr,
                                           uint8_t* snapshot = nullptr) {
  uint32_t width = layout.levels[0].width, height = layout.levels[0].height;
  bool blank = false;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  // TU3 samples a cleared shadow surface before its first GPU resolve.
  blank = info.format == RenderFormat::R16G16_UNORM && baseSize >= (1u << 20) &&
          layout.levelCount == 1 && !mipSize && IsClearedShadow(baseData, baseSize);
#endif
  // Loading already gave us a private copy. Swap it in place. For a
  // foreground miss take a single temporary allocation for both planes.
  std::unique_ptr<uint8_t[]> storage;
  std::span<uint8_t> base, mips;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  const auto& l0 = layout.levels[0];
  const bool directPlane = !snapshot && !mipSize && layout.levelCount == 1 &&
      info.format == RenderFormat::R8_UNORM && info.blockSize == 1 && info.bytesPerBlock == 1 &&
      fetch.format == xenos::TextureFormat::k_8 && !fetch.tiled && fetch.endianness == xenos::Endian::kNone &&
      !l0.start && !l0.offsetX && !l0.offsetY && !IsMenuHeaderSize(width, height) &&
      nx::LinearPlane::fits(width, height, l0.pitchBlocks, baseSize) && nx::NativeEnabled();
#else
  constexpr bool directPlane = false;
#endif
  if (!blank && !directPlane) {
    if (!snapshot) {
      storage.reset(new uint8_t[baseSize + mipSize]);
      snapshot = storage.get();
      std::memcpy(snapshot, baseData, baseSize);
      if (mipSize) std::memcpy(snapshot + baseSize, mipData, mipSize);
    }
    base = {snapshot, baseSize};
    mips = {snapshot + baseSize, mipSize};
    EndianSwap(base.data(), base.size(), fetch.endianness);
    EndianSwap(mips.data(), mips.size(), fetch.endianness);
  }
  if (fetch.format == xenos::TextureFormat::k_5_6_5) {
    SwapRedBlue565(base);
    SwapRedBlue565(mips);
  }

  // The Options header while RECOMP SETTINGS is open: a wider picture of
  // ours, one level (its draws are widened to match in Draw).
  std::vector<uint8_t> header;
  uint32_t headerWidth = 0;
  if ((uint32_t(fetch.base_address) << 12) == g_menuHeader.base) {
    g_menuHeader.widthScale = 1.0f;  // something else there now, unless it's the header again
  }
  if ((uint32_t(fetch.base_address) << 12) == g_inGameHeaderBase) {
    g_inGameHeaderBase = ~0u;
  }
  if (info.format == RenderFormat::R8_UNORM && info.blockSize == 1 &&
      IsMenuHeaderSize(width, height)) {
    std::vector<uint8_t> level0(size_t(width) * height);
    CopyLevel(fetch, info, layout.levels[0], base.data(), base.size(), level0.data());
    MenuHeaderKind kind = MenuHeaderKind::kNone;
    bool ours = ReplaceMenuHeader(width, height, level0.data(), header, headerWidth, kind);
    if (kind == MenuHeaderKind::kOptions) {
      g_menuHeader = {uint32_t(fetch.base_address) << 12,
                      ours ? float(headerWidth) / float(width) : 1.0f};
    } else if (kind == MenuHeaderKind::kInGame) {
      g_inGameHeaderBase = uint32_t(fetch.base_address) << 12;
    }
  }
  TextureLayout replaced;
  const TextureLayout* used = &layout;
  if (!header.empty()) {
    replaced.levels[0] = LevelLayout{headerWidth, height, 0, 0, 0, 0, header.size()};
    used = &replaced;
    width = headerWidth;
  }

  std::array<Upload, std::tuple_size_v<decltype(layout.levels)>> uploads;
  bool isPrompts = false;
  uint32_t labelRows = 0;  // rows of the base level a menu label rewrote
  for (size_t i = 0; i < used->levelCount; i++) {
    const LevelLayout& level = used->levels[i];
    uint64_t bytes = uint64_t((level.width + info.blockSize - 1) / info.blockSize) *
                     ((level.height + info.blockSize - 1) / info.blockSize) * info.bytesPerBlock;
    Upload upload = AllocateCopySource(bytes, 16);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    if (fetch.tiled && info.blockSize == 4 && !blank && header.empty() && nx::NativeEnabled()) {
      const auto plane = i ? mips : base;
      if ((info.bytesPerBlock == 8 && UploadBlocks<8>(level, plane, upload.data)) ||
          (info.bytesPerBlock == 16 && UploadBlocks<16>(level, plane, upload.data))) {
        // BC levels cannot be a prompt atlas, a palette or a menu label.
        uploads[i] = upload;
        continue;
      }
    }
#endif
    if (!directPlane) std::memset(upload.data, 0, bytes);
    if (blank) {
      // The level is fully populated by the clear above.
    } else if (!header.empty()) {
      std::memcpy(upload.data, header.data(), header.size());
    } else if (i == 0) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
      if (directPlane) {
        nx::LinearPlane::copy(upload.data, baseData, width, height, level.pitchBlocks);
#ifdef NG2_NX_SMOKE
        if (nx::CompareNative()) {
          static uint64_t checks;
          std::vector<uint8_t> reference(bytes);
          CopyLevel(fetch, info, level, baseData, baseSize, reference.data());
          nx::Compared("linear-plane", checks, bytes == uint64_t(width) * height &&
                       !std::memcmp(reference.data(), upload.data, bytes));
        }
#endif
      } else
#endif
      {
        CopyLevel(fetch, info, level, base.data(), base.size(), upload.data);
      }
      // The button atlas and its palette: the chosen prompts (prompts.cpp).
      isPrompts = prompts::Apply(level.width, level.height,
                     info.format == RenderFormat::R8_UNORM          ? prompts::Kind::kIndex8
                     : info.format == RenderFormat::R8G8B8A8_UNORM ? prompts::Kind::kRGBA8
                                                                    : prompts::Kind::kOther,
                     upload.data, bytes);
      // Another language's title atlas: the English one (loaded with it, one
      // package for every language) found in memory by its first 4 KB as
      // stored, and decoded alike, for its letters (menu_label.cpp).
      if (info.format == RenderFormat::R8_UNORM &&
          NeedsEnglishAtlas(level.width, level.height, upload.data)) {
        constexpr uint64_t kEnglishAtlasStart = 0x67d8418c93aeec2bull;
        constexpr uint32_t kUsual = 0x1037A000;  // where it is with this game's packages
        constexpr uint32_t kPhysicalSize = 512u << 20;
        bool found = false;
        auto tryAt = [&](uint32_t at) {
          if (baseSize > kPhysicalSize - at) return false;
#ifdef __SWITCH__
          const auto* first = ng2::nx::AtlasPage(at);
          if (!first || XXH3_64bits(first, 4096) != kEnglishAtlasStart) return false;
          std::vector<uint8_t> english(baseSize);
          for (size_t off = 0; off < baseSize; off += 4096) {
            const auto* page = off ? ng2::nx::AtlasPage(at + off) : first;
            if (!page) return false;
            std::memcpy(english.data() + off, page, std::min<size_t>(4096, baseSize - off));
          }
#else
          if (XXH3_64bits(guest::Physical(at), 4096) != kEnglishAtlasStart) return false;
          std::vector<uint8_t> english(guest::Physical(at), guest::Physical(at) + baseSize);
#endif
          EndianSwap(english.data(), english.size(), fetch.endianness);
          std::vector<uint8_t> pixels(size_t(level.width) * level.height);
          CopyLevel(fetch, info, level, english.data(), english.size(), pixels.data());
          return SetEnglishAtlas(pixels.data());
        };
        found = tryAt(kUsual);
        // Near this atlas first (the same package), then everywhere.
        uint32_t here = uint32_t(fetch.base_address) << 12;
        uint32_t nearFrom = here > (16u << 20) ? here - (16u << 20) : 0;
        uint32_t nearTo = std::min(here + (16u << 20), kPhysicalSize);
        for (uint32_t at = nearFrom & ~4095u; !found && at + 4096 <= nearTo; at += 4096) {
          found = at != kUsual && tryAt(at);
        }
        for (uint32_t at = 0; !found && at + 4096 <= kPhysicalSize; at += 4096) {
          found = at != kUsual && (at < nearFrom || at >= nearTo) && tryAt(at);
        }
        if (!found) {
          REXLOG_WARN("video: the title menu's English letters weren't found: its labels stay");
          EnglishAtlasMissing();
        }
      }
      if (info.format == RenderFormat::R8_UNORM) {
        LabelResult result = RewriteMenuLabel(level.width, level.height, upload.data, &labelRows);
        if (result == LabelResult::kRetry && retry) {
          *retry = true;
        }
        if (result == LabelResult::kRewritten && level.height == labelRows) {
          g_menuLabelBase = uint32_t(fetch.base_address) << 12;  // the label alone, ours
        }
      }
    } else {
      CopyLevel(fetch, info, level, mips.data(), mips.size(), upload.data);
      // The rewritten rows' mips: 2x2 averages of the level above.
      const LevelLayout& above = used->levels[i - 1];
      uint32_t rows = std::min((labelRows + (1u << i) - 1) >> i, level.height);
      for (uint32_t y = 0; labelRows && y < rows; y++) {
        for (uint32_t x = 0; x < level.width; x++) {
          uint32_t sum = 0;
          for (uint32_t k = 0; k < 4; k++) {
            uint32_t sx = std::min(2 * x + (k & 1), above.width - 1);
            uint32_t sy = std::min(2 * y + (k >> 1), above.height - 1);
            sum += uploads[i - 1].data[sy * above.width + sx];
          }
          upload.data[y * level.width + x] = uint8_t((sum + 2) / 4);
        }
      }
    }
    uploads[i] = upload;
  }
  // The base level, for the dumps below.
  uint32_t blocksX = (width + info.blockSize - 1) / info.blockSize;
  uint32_t blocksY = (height + info.blockSize - 1) / info.blockSize;
  uint64_t rowBytes = uint64_t(blocksX) * info.bytesPerBlock;
  const Upload& upload = uploads[0];

  // NG2_DUMP_TEXTURES=<dir>: write decoded 8-bit and 8888 textures (PGM/PAM).
  static const char* dumpDir = std::getenv("NG2_DUMP_TEXTURES");
  // Block-compressed textures as DDS (DXT1/DXT3/DXT5).
  if (dumpDir && (info.format == RenderFormat::BC1_UNORM ||
                  info.format == RenderFormat::BC2_UNORM ||
                  info.format == RenderFormat::BC3_UNORM)) {
    std::string path = fmt::format("{}/{:08x}_{}x{}.dds", dumpDir,
                                   uint32_t(fetch.base_address) << 12, width, height);
    if (FILE* f = std::fopen(path.c_str(), "wb")) {
      uint32_t header[32] = {};
      header[0] = 0x20534444;  // "DDS "
      header[1] = 124;
      header[2] = 0x1007;  // caps, height, width, pixel format
      header[3] = height;
      header[4] = width;
      header[19] = 32;
      header[20] = 4;  // FOURCC
      header[21] = info.format == RenderFormat::BC1_UNORM   ? 0x31545844   // DXT1
                   : info.format == RenderFormat::BC2_UNORM ? 0x33545844   // DXT3
                                                            : 0x35545844;  // DXT5
      header[27] = 0x1000;
      std::fwrite(header, 4, 32, f);
      std::fwrite(upload.data, 1, rowBytes * blocksY, f);
      std::fclose(f);
    }
  }
  if (dumpDir && (info.format == RenderFormat::R8_UNORM ||
                  info.format == RenderFormat::R8G8B8A8_UNORM)) {
    bool gray = info.format == RenderFormat::R8_UNORM;
    std::string path = fmt::format("{}/{:08x}_{}x{}.{}", dumpDir,
                                   uint32_t(fetch.base_address) << 12, width, height,
                                   gray ? "pgm" : "pam");
    if (FILE* f = std::fopen(path.c_str(), "wb")) {
      if (gray) {
        std::fprintf(f, "P5\n%u %u\n255\n", width, height);
      } else {
        std::fprintf(f, "P7\nWIDTH %u\nHEIGHT %u\nDEPTH 4\nMAXVAL 255\nTUPLTYPE RGB_ALPHA\nENDHDR\n",
                     width, height);
      }
      for (uint32_t y = 0; y < height; y++) {
        std::fwrite(upload.data + y * rowBytes, 1, width * info.bytesPerBlock, f);
      }
      std::fclose(f);
    }
  }

  if (dumpDir && info.format == RenderFormat::B5G6R5_UNORM) {  // (as RGB, red from the high bits)
    std::string path = fmt::format("{}/{:08x}_{}x{}_565.ppm", dumpDir,
                                   uint32_t(fetch.base_address) << 12, width, height);
    if (FILE* f = std::fopen(path.c_str(), "wb")) {
      std::fprintf(f, "P6\n%u %u\n255\n", width, height);
      for (uint32_t y = 0; y < height; y++) {
        for (uint32_t x = 0; x < width; x++) {
          uint16_t v;
          std::memcpy(&v, upload.data + y * rowBytes + x * 2, 2);
          uint8_t rgb[3] = {uint8_t((v >> 11) * 255 / 31), uint8_t(((v >> 5) & 63) * 255 / 63),
                            uint8_t((v & 31) * 255 / 31)};
          std::fwrite(rgb, 1, 3, f);
        }
      }
      std::fclose(f);
    }
  }
  auto host = UploadTextureLevels(info, *used, uploads.data(), fetch.swizzle);
  if (host) {
    host->prompts = isPrompts;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    host->blankShadow = blank;
#endif
  }
  return host;
}

// Logs each kind of texture the renderer can't sample yet, once.
void ReportUnsupportedTexture(const char* reason, const xenos::xe_gpu_texture_fetch_t& fetch) {
  static std::unordered_set<uint32_t> reported;
  uint32_t kind = (uint32_t(fetch.format) << 8) | (uint32_t(fetch.dimension) << 4) |
                  (reason[0] & 0xF);
  if (reported.insert(kind).second) {
    REXLOG_WARN("video: texture skipped ({}): format {} dimension {}", reason,
                uint32_t(fetch.format), uint32_t(fetch.dimension));
  }
}

// Descriptor index for a texture fetch constant, 0 if it can't be sampled.
// The bloom (blurred bright parts, blended with the previous frame's) is
// added to the picture by two passes, both from fetch slot 1: tone mapping
// and the last full-screen composite. The bloom setting acts on what those
// two read; the pass that blends in the previous frame still reads it all.
constexpr uint64_t kToneMapPixelShader = 0x2CB124864F1A4460;
constexpr uint32_t kBloomSlot = 1;
std::unique_ptr<HostTexture> g_reducedBloom;  // bloom 1: the bloom at half strength

// The bloom as the composite should read it (descriptor with the scale bits),
// for bloom settings below 2.
uint32_t AdjustBloom(const xenos::xe_gpu_texture_fetch_t& fetch, uint32_t descriptor) {
  int32_t setting = REXCVAR_GET(bloom);
  if (setting >= 2 || !descriptor) {
    return descriptor;
  }
  if (setting <= 0) {
    return DESCRIPTOR_NULL_2D;  // blank: nothing added
  }
  // The resolved texture behind the descriptor (GetTexture's lookup).
  uint32_t base = uint32_t(fetch.base_address) << 12;
  HostTexture* source = nullptr;
  if (!ResolveCurrent(base)) {
    // GetTexture read guest memory instead
  } else if (auto it = g_resolvedTextures.find(ResolvedKey(base, fetch));
             it != g_resolvedTextures.end()) {
    source = it->second.get();
  } else if (auto last = g_lastResolve.find(base); last != g_lastResolve.end()) {
    source = last->second;
  }
  if (!source || !source->descriptor) {
    return descriptor;
  }
  auto& dest = g_reducedBloom;
  if (dest && (dest->width != source->width || dest->height != source->height ||
               dest->format != source->format || dest->halfScale != source->halfScale)) {
    g_garbage[g_frame].push_back(std::move(dest));
  }
  if (!dest) {
    dest = std::make_unique<HostTexture>();
    dest->width = source->width;
    dest->height = source->height;
    dest->format = source->format;
    dest->halfScale = source->halfScale;
    dest->texture = g_device->createTexture(RenderTextureDesc::Texture2D(
        dest->width, dest->height, 1, dest->format, RenderTextureFlag::RENDER_TARGET));
    if (!dest->texture) {
      dest.reset();
      return descriptor;
    }
    SetDescriptor(*dest);
  }
  auto& pipeline = g_copyPipelines[(uint64_t(reinterpret_cast<uintptr_t>(g_scaleShader.get())) << 8) ^
                                   uint64_t(dest->format)];
  if (!pipeline) {
    RenderGraphicsPipelineDesc desc;
    desc.pipelineLayout = g_pipelineLayout.get();
    desc.vertexShader = g_fullscreenShader.get();
    desc.pixelShader = g_scaleShader.get();
    desc.renderTargetFormat[0] = dest->format;
    desc.renderTargetBlend[0] = RenderBlendDesc::Copy();
    desc.renderTargetCount = 1;
    pipeline = g_device->createGraphicsPipeline(desc);
  }
  Transition(*source, RenderTextureLayout::SHADER_READ);
  BindFramebuffer(dest.get(), nullptr);
  auto* commandList = CommandList();
  RenderViewport viewport(0.0f, 0.0f, float(dest->width), float(dest->height));
  RenderRect scissor(0, 0, int32_t(dest->width), int32_t(dest->height));
  float factor = 0.5f;
  uint32_t constants[2] = {source->descriptor, 0};
  std::memcpy(&constants[1], &factor, sizeof(factor));
  commandList->setGraphicsPipelineLayout(g_pipelineLayout.get());
  commandList->setPipeline(pipeline.get());
  commandList->setGraphicsDescriptorSet(g_textureDescriptorSet.get(), 0);
  commandList->setGraphicsDescriptorSet(g_textureDescriptorSet.get(), 1);
  commandList->setGraphicsDescriptorSet(g_textureDescriptorSet.get(), 2);
  commandList->setGraphicsDescriptorSet(g_samplerDescriptorSet.get(), 3);
  commandList->setGraphicsPushConstants(0, constants, 0, sizeof(constants));
  commandList->setViewports(&viewport, 1);
  commandList->setScissors(&scissor, 1);
  commandList->drawInstanced(3, 1, 0, 0);
  Transition(*dest, RenderTextureLayout::SHADER_READ);
  return dest->descriptor | ((dest->halfScale - 2) << 20);
}

uint64_t TextureKey(const xenos::xe_gpu_texture_fetch_t& fetch) {
  // Exclude sampler state. Include the view, mip range, dimension and packed tail.
  const uint32_t keyData[6] = {fetch.dword_0 & ~0x3FFFFFu, fetch.dword_1, fetch.dword_2,
                               uint32_t(fetch.swizzle), fetch.dword_4 & 0x3FC,
                               fetch.dword_5 & 0xFFFFFE00};
  return XXH3_64bits(keyData, sizeof(keyData));
}

uint64_t TextureHash(const uint8_t* data, uint64_t bytes, const uint8_t* mips, uint64_t mipBytes) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  return nx::FrameChecks::combine(XXH3_64bits(data, bytes), mipBytes ? XXH3_64bits(mips, mipBytes) : 0);
#else
  return XXH3_64bits(data, bytes) ^
         (mipBytes ? XXH3_64bits(mips, mipBytes) * 0x9E3779B97F4A7C15ull : 0);
#endif
}

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
// The guest loader publishes descriptors, never live pointers. Only the draw
// worker creates GPU resources and owns the prepared textures.
using StageFetch = xenos::xe_gpu_texture_fetch_t;
std::mutex g_loadMutex;
nx::VertexPack g_vertexPack;
std::deque<nx::VertexPack::Stream> g_vertexHints;
std::atomic<bool> g_liveVertexHints{};
uint32_t g_vertexLoad = 0;
struct VertexPreparation {
  uint32_t load = 0, offset = 0, bytes = 0;
  uint64_t stamp = 0, pauseUntil = 0;
  std::deque<nx::VertexPack::Stream> pending;
  std::vector<uint8_t> chunk;
  XXH3_state_t digest{};
};
VertexPreparation g_vertexPrep;

// Use spare swaps during loading or an already active streaming window.
// Never touch a page that has backed a draw. Each chunk stays in its
// frame slot. Publish only after recording and hashing the full range.
void PrepareStageVertices() {
  using Pack = nx::VertexPack;
  const auto load = nx::TextureLoad();
  auto& p = g_vertexPrep;
  const bool live = !(load & 1u);
  if (live && (!load || !g_streamStart || ((p.load != load || p.pending.empty()) &&
      !g_liveVertexHints.load(std::memory_order_relaxed)))) return;
  if (nx::OpeningActive() || !g_prologueMode || g_frameMemExport ||
      g_exportedGuestMemory || !nx::NativeEnabled() || g_profile.enabled || g_traceFile) return;
  if (p.load != load) {
    p.pending.clear();
    p.offset = p.bytes = 0;
    p.pauseUntil = 0;
    p.load = load;
  }
  const unsigned budget = live ? Pack::liveBudget : Pack::budget;
  if (p.bytes >= budget) return;
  if (live && (!nx::StreamingTextures() || nx::DisplayedFrames() < p.pauseUntil ||
               !Pack::spare(nx::idleBeforeSwap, g_prologueOpen[g_frame], g_prologueMode))) return;
#ifdef NG2_NX_SMOKE
  if (live && nx::CompareNative() && nx::perfEnabled && nx::replaySpan.records) {
    static uint64_t checks;
    nx::Compared("idle-before-swap", checks, nx::replaySpan.gaps &&
                 nx::replaySpan.lastPrefix == nx::replaySpan.records);
  }
#endif
  if (p.pending.empty()) {
    std::unique_lock lock(g_loadMutex, std::try_to_lock);
    if (!lock.owns_lock() || g_vertexLoad != load || g_vertexHints.empty()) return;
    p.pending.swap(g_vertexHints);
    g_liveVertexHints.store(false, std::memory_order_relaxed);
  }
  const auto start = SteadyNs();
  unsigned left = live ? Pack::liveBatch : Pack::batch;
  for (unsigned i = 0; i < 8 && left && !p.pending.empty(); ++i) {
    if (i && SteadyNs() - start >= 600000) break;
    const auto [address, size] = p.pending.front();
    const uint64_t key = (uint64_t(address) << 32) | size;
    const unsigned n = std::min(size - p.offset, left);
    const auto at = address + p.offset;
    // Split on whole guest pages, including when a previous small
    // stream left a non-page-sized tail in this swap's budget.
    const unsigned bytes = n == size - p.offset ? n : n & ~4095u;
    if (!bytes) break;
    if (!p.offset && (size > budget - p.bytes || FindLiveRange(key) ||
                      !ShadowUnchanged(address, size, 0))) {
      p.pending.pop_front();
      continue;
    }
    if (p.chunk.size() < bytes) p.chunk.resize(bytes);
    auto* data = p.chunk.data();
    // Recheck prior chunks against the stamp of the last recorded copy.
    // A write through any alias cancels the candidate, even across swaps.
    if ((p.offset && !ShadowUnchanged(address, p.offset, p.stamp)) ||
        !ShadowUnchanged(at, bytes, 0) || g_readMap.overlaps(at, bytes) ||
        (live && (OverlapsLateCopy(at, bytes) || (p.offset && FindLiveRange(key)))) ||
        !nx::CopyTexturePages(data, at, bytes) || nx::TextureLoad() != load) {
      p.offset = 0;
      p.pending.pop_front();
      continue;
    }
    if (!p.offset) XXH3_64bits_reset(&p.digest);
    XXH3_64bits_update(&p.digest, data, bytes);
    auto upload = AllocateCopySource(bytes, 16);
    std::memcpy(upload.data, data, bytes);
    g_guestMemoryShadow.Write(at, data, bytes);
    NoteShadowWrite(at, bytes);
    RecordGuestMemoryCopy(at, upload, bytes, false);
    if (nx::perfEnabled) g_pipelineStats.vertexPrepared += bytes;
    left -= bytes;
    p.bytes += bytes;
    p.offset += bytes;
    if (p.offset != size) {
      p.stamp = g_shadowStamp;
      break;
    }
    p.offset = 0;
    p.pending.pop_front();
    if (FindLiveRange(key)) continue;
    auto& range = *FindLiveRange<true>(key);
    range.preparedLoad = load >> 1;
#ifdef NG2_NX_SMOKE
    range.streamedPrep = live;
#endif
    range.hash = XXH3_64bits_digest(&p.digest) | 1;
    range.hashStamp = g_shadowStamp;
    if (nx::perfEnabled) ++g_pipelineStats.vertexReady;
    if (live) break;
  }
  if (live && SteadyNs() - start > nx::StreamBudget::maxNs)
    p.pauseUntil = nx::DisplayedFrames() + nx::StreamBudget::cooldown;
}

struct StageRequest {
  StageFetch fetch;
  bool enemy;
  bool loadHint = false;
};
nx::TextureNeighborhood g_neighborhood;
std::deque<StageRequest> g_incoming, g_exterior, g_interior, g_lateTextures;
// During gameplay do no speculative GPU allocation, descriptor writes
// or queue operations. Convert a private BC snapshot only. The eventual
// draw must independently match the current key, layout and content.
struct RoomBlocks {
  StageFetch source{};
  nx::TextureFootprint::Span span{};
  std::vector<uint8_t> linear;

  bool matches(const StageFetch& f, nx::TextureFootprint::Span live) const {
    return live == span && source.format == f.format && source.endianness == f.endianness &&
        source.pitch == f.pitch && source.tiled == f.tiled && source.packed_mips == f.packed_mips &&
        source.dimension == f.dimension && !f.stacked && source.base_address == f.base_address &&
        source.dword_2 == f.dword_2;
  }
  static uint64_t size(const LevelLayout& level, const TextureFormatInfo& info) {
    return uint64_t((level.width + 3) / 4) * ((level.height + 3) / 4) * info.bytesPerBlock;
  }
  bool prepare(const StageFetch& f, const TextureFormatInfo& info, const TextureLayout& layout,
               uint8_t* snapshot) {
    if (info.blockSize != 4 || !layout.levelCount || !IsUnormColor(info.format)) return false;
    span = nx::TextureFootprint::summarize(layout);
    uint64_t total = 0;
    for (unsigned i = 0; i < span.levelCount; ++i) total += size(layout.levels[i], info);
    if (!total || total > span.guestSize + span.mipsSize) return false;
    source = f;
    linear.resize(total);
    auto* mips = snapshot + span.guestSize;
    EndianSwap(snapshot, span.guestSize, f.endianness);
    if (span.mipsSize) EndianSwap(mips, span.mipsSize, f.endianness);
    auto* dst = linear.data();
    for (unsigned i = 0; i < span.levelCount; ++i) {
      const auto& level = layout.levels[i];
      CopyLevel(f, info, level, i ? mips : snapshot, i ? span.mipsSize : span.guestSize, dst);
      dst += size(level, info);
    }
    return true;
  }
  std::unique_ptr<HostTexture> upload(const StageFetch& f, const TextureFormatInfo& info,
                                      const TextureLayout& layout) const {
    std::array<Upload, std::tuple_size_v<decltype(layout.levels)>> uploads{};
    size_t offset = 0;
    for (unsigned i = 0; i < layout.levelCount; ++i) {
      const auto bytes = size(layout.levels[i], info);
      if (bytes > linear.size() - offset) return nullptr;
      uploads[i] = AllocateCopySource(bytes, 16);
      std::memcpy(uploads[i].data, linear.data() + offset, bytes);
      offset += bytes;
    }
    if (offset != linear.size()) return nullptr;
    return UploadTextureLevels(info, layout, uploads.data(), f.swizzle);
  }
};

struct PreparedTexture {
  std::unique_ptr<HostTexture> host;
  uint64_t hash;
  uint32_t bytes;
  bool enemy;
  std::unique_ptr<RoomBlocks> room{};
};
constexpr uint32_t kShadowSide = 1024, kShadowBytes = kShadowSide * kShadowSide * 4;
constexpr uint32_t kShadowSwizzle = 0xB48;  // R, G, one, one
constexpr uint32_t kReadyLimit = 52u << 20;
constexpr std::array kShadowResolves{xenos::TextureFormat::k_24_8_FLOAT,
                                     xenos::TextureFormat::k_16_16};
struct Preparation {
  std::deque<StageRequest> pending;
  nx::MissionEnemyWindow enemyWindow;
  uint32_t lateEnemyHits = 0;
  std::unordered_map<uint64_t, PreparedTexture> ready;
  std::unique_ptr<HostTexture> shadow;
  std::array<std::unique_ptr<HostTexture>, kShadowResolves.size()> resolves;
  uint32_t usedResolves = 0;
  std::vector<uint8_t> scratch;
  uint32_t bytes = 0, readyBytes = 0, peakBytes = 0;
  uint32_t made = 0, used = 0, changed = 0, skipped = 0, hits = 0;
  uint64_t firstUse = 0;
  uint32_t menuShadowBase = ~0u;
  bool menuShadowCleared = false;
  int64_t peakNs = 0;
  uint32_t drainFrames = 0;
  bool active = false, interior = false, usedShadow = false, mission = false;
  uint64_t pauseUntil = 0;
  size_t outstanding() const {
    return ready.size() + bool(shadow) + bool(resolves[0]) + bool(resolves[1]);
  }
} g_prepare, g_stream, g_standby, g_packs;
// Only pending descriptors cross threads. The replay thread owns the
// images, consumes them through LookUpTexture and retires them by fence.
std::deque<StageRequest> g_packQueue;
uint32_t g_queuedLoad = 0;  // under g_loadMutex
uint32_t g_packLoad = 0;    // replay only
std::deque<StageRequest> g_streamQueue, g_loadHints;
uint32_t g_hintLoad = 0, g_heldLoad = 0, g_streamLoad = 0;
std::atomic<uint64_t> g_streamLast{};

// The costume preview can leave a 512-square shadow at the address of
// chapter one's new 1024-square map. Until its first resolve, the opening
// samples a cleared texture. Don't treat an unrelated preview as a view
// of that map. Exact resolves still win, even during this transition.
bool ClearedChapterShadow(uint32_t base, const xenos::xe_gpu_texture_fetch_t& fetch,
                          const HostTexture& last) {
  auto& p = g_prepare;
  if (!p.active || p.mission || !p.resolves[1] || last.halfScale != 2 ||
      last.width != 512 || last.height != 512 ||
      fetch.format != xenos::TextureFormat::k_16_16 ||
      last.format != ResolveTextureFormat(fetch.format) ||
      fetch.dimension != xenos::DataDimension::k2DOrStacked || fetch.stacked ||
      fetch.size_2d.width != kShadowSide - 1 || fetch.size_2d.height != kShadowSide - 1 ||
      fetch.swizzle != kShadowSwizzle || fetch.mip_address ||
      (uint32_t(fetch.pitch) << 5) > kShadowSide || base > GUEST_MEMORY_SIZE - kShadowBytes) {
    return false;
  }
  // Only check the transition once. Subsequent reads go through the normal
  // texture hash and D3D unlock tracking, including any later CPU writes.
  if (p.menuShadowBase != base) {
    p.menuShadowBase = base;
    p.menuShadowCleared = IsClearedShadow(guest::Physical(base), kShadowBytes);
    if (nx::perfEnabled)
      REXLOG_INFO("NG2 NX chapter shadow base={:#x} preview={} cleared={}",
                  base, last.descriptor, int(p.menuShadowCleared));
  }
  return p.menuShadowCleared;
}

std::unique_ptr<HostTexture> TakeShadowResolve(uint32_t width, uint32_t height, uint32_t scale,
                                               xenos::TextureFormat format) {
  if (width != kShadowSide || height != kShadowSide || scale != 2) return nullptr;
  auto& p = g_prepare;
  for (size_t i = 0; i < kShadowResolves.size(); ++i) {
    if (format != kShadowResolves[i] || !p.resolves[i]) continue;
    p.readyBytes -= kShadowBytes;
    if (nx::perfEnabled) ++p.usedResolves;
    return std::move(p.resolves[i]);
  }
  return nullptr;
}

void RetirePrepared(PreparedTexture& item) {
  if (item.host) g_garbage[g_frame].push_back(std::move(item.host));
}

// Build the actual full-size view, including its swizzle. No guest address
// is assumed. Hand it off only after checking all bytes on the first draw.
void PrepareEmptyShadow(Preparation& p) {
  TextureLayout layout{};
  layout.levels[0] = {kShadowSide, kShadowSide, kShadowSide, 0, 0, 0, kShadowBytes};
  Upload upload = AllocateCopySource(kShadowBytes, 16);
  std::memset(upload.data, 0, kShadowBytes);
  auto host = UploadTextureLevels(GetTextureFormatInfo(xenos::TextureFormat::k_16_16),
                                  layout, &upload, kShadowSwizzle);
  if (!host) return;
  if (!host->descriptor) {
    g_garbage[g_frame].push_back(std::move(host));
    return;
  }
  host->blankShadow = true;
  Transition(*host, RenderTextureLayout::SHADER_READ);
  p.shadow = std::move(host);
  p.readyBytes += kShadowBytes;
  if (nx::perfEnabled) p.peakBytes = std::max(p.peakBytes, p.readyBytes);
}

void PrepareShadowStorage() {
  auto& p = g_prepare;
  const auto start = nx::perfEnabled ? SteadyNs() : 0;
  PrepareEmptyShadow(p);
  for (size_t i = 0; i < kShadowResolves.size(); ++i) {
    auto target = AllocateResolve(kShadowSide, kShadowSide, 2, kShadowResolves[i]);
    if (target && target->descriptor) {
      p.resolves[i] = std::move(target);
      p.readyBytes += kShadowBytes;
      if (nx::perfEnabled) p.peakBytes = std::max(p.peakBytes, p.readyBytes);
    } else if (target) {
      g_garbage[g_frame].push_back(std::move(target));
    }
  }
  if (nx::perfEnabled)
    REXLOG_INFO("NG2 NX shadow storage count={} bytes={} init_ms={:.2f}",
                p.outstanding(), p.readyBytes, (SteadyNs() - start) / 1e6);
}

bool NextTexturePack() {
  auto& p = g_packs;
  const auto load = nx::TextureLoad();
  if (g_packLoad && !nx::TexturePacks::live(load, g_packLoad, nx::DisplayedFrames(), p.firstUse)) {
    p.pending.clear();
    nx::RetireStageTextures(p.ready, 0, [&](PreparedTexture& item) {
      p.readyBytes -= item.bytes;
      RetirePrepared(item);
    });
    if (!p.ready.empty()) return false;
    if (nx::perfEnabled)
      REXLOG_INFO("NG2 NX texture packs made={} used={} changed={} skipped={} peak_bytes={} peak_ns={}",
                  p.made, p.used, p.changed, p.skipped, p.peakBytes, p.peakNs);
    p = {};
    g_packLoad = 0;
  }
  if (!(load & 1u) || !g_prepare.pending.empty() || nx::OpeningActive() ||
      nx::StreamingTextures() || !RenderThreadEnabled() || !nx::NativeEnabled() ||
      g_traceFile || g_profile.enabled || ResolveReadbacksQueued(g_frame)) return false;
  if (p.pending.empty()) {
    std::unique_lock lock(g_loadMutex, std::try_to_lock);
    if (!lock.owns_lock() || g_queuedLoad != load || g_packQueue.empty() ||
        !g_incoming.empty() || !g_exterior.empty()) return false;
    p.pending.swap(g_packQueue);
    if (!g_packLoad) {
      g_packLoad = load;
      p.firstUse = nx::DisplayedFrames();
    }
  }
  return true;
}

enum class TextureWork { Loading, Streaming, Packs };
void PrepareStageTextures(TextureWork work = TextureWork::Loading) {
  const bool streaming = work == TextureWork::Streaming;
  const bool packs = work == TextureWork::Packs;
  auto& p = packs ? g_packs : streaming ? g_stream : g_prepare;
  const bool mission = work == TextureWork::Loading && nx::PreparingMission();
  using Policy = nx::StreamBudget;
  if (work == TextureWork::Loading && !g_standby.ready.empty() &&
      (nx::TextureLoad() != g_heldLoad || nx::DisplayedFrames() >= g_standby.firstUse + Policy::holdFrames)) {
    nx::RetireStageTextures(g_standby.ready, 0, [&](PreparedTexture& item) {
      g_standby.readyBytes -= item.bytes;
      RetirePrepared(item);
    });
  }
  if (packs) {
    if (!NextTexturePack()) return;
  } else if (streaming) {
    const auto load = nx::TextureLoad();
    const bool loading = load & 1u;
    const bool playing = nx::StreamingTextures() && !nx::PreparingChapter() && !nx::PreparingMission();
    if (g_streamLoad != load) {
      if ((g_streamLoad >> 1) != (load >> 1)) {
        // Only CPU snapshots live here. Old descriptors must not crowd
        // out a subsequent load, including a retry of the same scenario.
        p.pending.clear();
        p.ready.clear();
        p.readyBytes = 0;
        p.pauseUntil = 0;
      }
      g_streamLoad = load;
      g_streamLast.store(nx::DisplayedFrames(), std::memory_order_relaxed);
    }
    const auto expired = [] {
      const auto last = g_streamLast.load(std::memory_order_relaxed);
      const auto now = nx::DisplayedFrames();
      return now >= last && now - last > Policy::age;
    };
    // A pause does not invalidate same-scenario hints or extend their lifetime.
    if (!loading && !playing && !expired()) return;
    if (!loading && expired()) {
      std::unique_lock lock(g_loadMutex, std::try_to_lock);
      if (!lock.owns_lock()) return;
      // An enqueue can race the age check. Keep a new batch intact.
      if (nx::TextureLoad() == load && expired()) {
        if (nx::perfEnabled) g_pipelineStats.expiredHints +=
            g_streamQueue.size() + g_loadHints.size() + p.pending.size();
        g_streamQueue.clear();
        g_loadHints.clear();
        p.pending.clear();
        nx::RetireStageTextures(p.ready, 0, [&](PreparedTexture& t) {
          if (nx::perfEnabled) ++g_pipelineStats.expiredHints;
          p.readyBytes -= t.bytes;
          RetirePrepared(t);
        });
        if (p.ready.empty()) g_streamWork.store(false, std::memory_order_relaxed);
        return;
      }
    }
    // During loading use only a spare swap. Leave the active loading
    // profile and its priority over speculative CPU conversion intact.
    if (loading && (nx::OpeningActive() || !g_prepare.pending.empty() || !g_neighborhood.active(load))) return;
    if (p.ready.size() >= Policy::images || p.readyBytes >= Policy::bytes) return;
    if (!RenderThreadEnabled() || !nx::NativeEnabled() || g_traceFile || g_profile.enabled) return;
    if (p.pending.empty()) {
      std::unique_lock lock(g_loadMutex, std::try_to_lock);
      if (!lock.owns_lock()) {
        if (nx::perfEnabled) ++g_pipelineStats.busyDeferred;
        return;
      }
      if (nx::TextureLoad() != load) return;
      if (g_hintLoad != (load & ~1u)) g_loadHints.clear();
      if (loading) g_streamQueue.clear();
      if (g_streamQueue.empty() && g_loadHints.empty()) {
        if (p.ready.empty()) g_streamWork.store(false, std::memory_order_relaxed);
        return;
      }
      p.pending.swap(g_streamQueue.empty() ? g_loadHints : g_streamQueue);
      if (nx::perfEnabled) g_pipelineStats.hints += p.pending.size();
    }
    if (nx::DisplayedFrames() < p.pauseUntil ||
        !Policy::spare(g_streamStart, SteadyNs(), ResolveReadbacksQueued(g_frame))) {
      if (nx::perfEnabled) ++g_pipelineStats.budgetDeferred;
      return;
    }
  } else {
    if (!mission && !nx::PreparingChapter()) {
      if (!p.active) return;
      if (p.mission && !p.drainFrames) {
        if (nx::perfEnabled)
          REXLOG_INFO("NG2 NX mission pack made={} used={} pending={} skipped={} changed={} bytes={}",
                      p.made, p.used, p.pending.size(), p.skipped, p.changed, p.bytes);
      }
      // Keep the normal opening window. Only the tagged enemy array can
      // remain longer. No new speculative uploads run after the HUD.
      if (p.mission && !p.ready.empty() && p.drainFrames++ < nx::MissionEnemyWindow::normalSwaps) return;
      // Reclaim unused descriptors in small batches after the opening, even
      // on a cutscene skip. The current frame fence protects queued copies.
      if (!p.mission && p.shadow) {
        g_garbage[g_frame].push_back(std::move(p.shadow));
        p.readyBytes -= kShadowBytes;
      }
      for (auto& target : p.resolves) {
        if (p.mission || !target) continue;
        g_garbage[g_frame].push_back(std::move(target));
        p.readyBytes -= kShadowBytes;
      }
      // Preserve a bounded tail of already uploaded BC images. Moving the map
      // never allocates a new image or takes ownership of shadow targets.
      if (g_standby.ready.empty() && nx::StreamingTextures() && !p.ready.empty() &&
          p.ready.size() <= 64 && (!p.mission || p.drainFrames > nx::MissionEnemyWindow::lastSwap)) {
        const uint32_t bytes = p.readyBytes - (p.outstanding() - p.ready.size()) * kShadowBytes;
        if (Policy::retain(p.ready.size(), bytes)) {
          g_standby.ready.swap(p.ready);
          g_standby.readyBytes = bytes;
          p.readyBytes -= bytes;
          g_standby.firstUse = nx::DisplayedFrames();
          g_heldLoad = nx::TextureLoad();
          if (nx::perfEnabled) g_pipelineStats.held += g_standby.ready.size();
        }
      }
      nx::RetireStageTextures(p.ready, p.mission ? p.drainFrames : 0, [&](PreparedTexture& item) {
        p.readyBytes -= item.bytes;
        RetirePrepared(item);
      });
      if (p.ready.empty()) {
        {
          std::lock_guard lock(g_loadMutex);
          g_incoming.clear();
          g_exterior.clear();
          g_interior.clear();
          g_lateTextures.clear();
        }
        if (nx::perfEnabled)
          REXLOG_INFO("NG2 NX textures made={} used={} changed={} skipped={} bytes={} peak_ns={} peak_ready_bytes={} shadow={} shadow_resolves={} "
                      "enemy_marked={} enemy_bytes={} enemy_late_hits={}",
                      p.made, p.used, p.changed, p.skipped, p.bytes, p.peakNs, p.peakBytes, int(p.usedShadow), p.usedResolves,
                      p.enemyWindow.marked, p.enemyWindow.bytes, p.lateEnemyHits);
        // A mission can be played before chapter one. Preserve any unused
        // shadow allocations for the first chapter load.
        Preparation next;
        if (p.mission) {
          next.shadow = std::move(p.shadow);
          next.resolves = std::move(p.resolves);
          next.readyBytes = p.readyBytes;
          next.peakBytes = next.readyBytes;
        }
        p = std::move(next);
      }
      return;
    }
    // Preserve the queue across the short pre-script HUD. Don't start
    // speculative jobs while a checkpoint may already be playable.
    if (!mission && nx::StreamingTextures()) return;
    p.drainFrames = 0;
    p.active = true;
    p.mission = mission;
    if (p.hits && !p.firstUse) p.firstUse = nx::DisplayedFrames();
    if (nx::perfEnabled && p.hits >= 8) {
      REXLOG_INFO("NG2 NX textures frame={} hits={} used={} made={} changed={} peak_ns={}",
                  nx::DisplayedFrames(), p.hits, p.used, p.made, p.changed, p.peakNs);
    }
    p.hits = 0;
    if (p.pending.empty()) {
      std::lock_guard lock(g_loadMutex);
      p.interior = false;
      if (!g_incoming.empty()) p.pending.swap(g_incoming);
      else if (!g_exterior.empty()) p.pending.swap(g_exterior);
      else if (p.firstUse && nx::OpeningActive() && nx::DisplayedFrames() >= p.firstUse + 560) {
        // Leave the first two shots room to consume the prepared resources.
        p.pending.swap(g_interior);
        // Packs used around frame 3850 must not compete with earlier shots.
        // Use idle swaps after the shop, retaining the one-texture limit.
        if (p.pending.empty() && nx::DisplayedFrames() >= p.firstUse + 1800)
          p.pending.swap(g_lateTextures);
        p.interior = true;
      }
    }
  }
  if (p.pending.empty()) return;
#ifdef NG2_NX_SMOKE
  const uint64_t cpuStart = g_loadTrace.file() ? nx::CpuTrace::ThreadNs() : 0;
  const uint32_t made = p.made;
#endif
  const int64_t start = SteadyNs();
  const bool loading = !streaming && !nx::OpeningActive();
  const uint32_t maxBytes = loading ? 640u << 10 : 128u << 10;
  const int64_t deadline = start + (loading ? 1400000 : 500000);
  const unsigned jobs = streaming ? Policy::probes : (packs || p.interior) ? 1u : (loading ? 12u : 3u);
  uint32_t batch = 0;
  for (unsigned i = 0; i < jobs && !p.pending.empty(); ++i) {
    if (i && ((streaming && batch) || batch >= maxBytes || SteadyNs() >= deadline)) break;
    const auto [fetch, enemy, loadHint] = p.pending.front();
    const auto info = GetTextureFormatInfo(fetch.format);
    const auto layout = GetTextureLayout(fetch, info, fetch.size_2d.width + 1, fetch.size_2d.height + 1);
    const uint32_t base = uint32_t(fetch.base_address) << 12;
    const uint64_t bytes = layout.levels[0].size, total = bytes + layout.mipsSize;
    // A large texture gets a swap of its own. Hard caps on speculative
    // memory and descriptor pressure apply even on a different data set.
    if (batch && batch + total > maxBytes && (!streaming || total <= maxBytes)) break;
    p.pending.pop_front();
    if (loadHint && !g_neighborhood.near(g_streamLoad, base, bytes)) {
      if (nx::perfEnabled) ++g_pipelineStats.skippedHints;
      continue;
    }
    const uint64_t key = TextureKey(fetch);
    if ((packs && (!nx::TexturePacks::fits(total, p.readyBytes, p.ready.size()) ||
                   total + p.readyBytes + g_prepare.readyBytes + g_standby.readyBytes > kReadyLimit ||
                   g_prepare.outstanding() + p.outstanding() + g_standby.outstanding() >= 1024 ||
                   g_prepare.ready.contains(key) || g_stream.ready.contains(key) ||
                   g_standby.ready.contains(key) || nx::TextureLoad() != g_packLoad)) ||
        (streaming && (!nx::StreamBudget::fits(total, p.readyBytes, p.ready.size()) ||
                       g_prepare.ready.contains(key) || g_standby.ready.contains(key) ||
                       g_packs.ready.contains(key))) ||
        (mission && (total + p.readyBytes > (32u << 20) || p.outstanding() >= 384)) ||
        !bytes || total > (2u << 20) || total + p.readyBytes > kReadyLimit ||
        p.outstanding() >= 1024 || base == g_menuHeader.base || base == g_inGameHeaderBase ||
        g_textures.contains(key) || p.ready.contains(key) || g_lastResolve.contains(base)) {
      if (streaming && nx::perfEnabled) ++g_pipelineStats.skippedHints;
      if (nx::perfEnabled) ++p.skipped;
      continue;
    }
    batch += total;
    if (p.scratch.size() < total) p.scratch.resize(total);
    uint8_t* data = p.scratch.data();
    uint8_t* mips = data + bytes;
    if (!nx::CopyTexturePages(data, base, bytes) ||
        !nx::CopyTexturePages(mips, layout.mipAddress, layout.mipsSize)) {
      if (streaming && nx::perfEnabled) ++g_pipelineStats.failedHints;
      if (nx::perfEnabled) ++p.skipped;
      continue;
    }
    uint64_t hash = TextureHash(data, bytes, mips, layout.mipsSize);
    PreparedTexture item{nullptr, hash, uint32_t(total), false};
    if (streaming) {
      item.room = std::make_unique<RoomBlocks>();
      if (!item.room->prepare(fetch, info, layout, data)) {
        if (nx::perfEnabled) ++g_pipelineStats.failedHints;
        continue;
      }
    } else {
      item.host = CreateTexture(fetch, info, layout, data, bytes, mips, layout.mipsSize, nullptr, data);
      if (!item.host || !item.host->descriptor) {
        if (item.host) g_garbage[g_frame].push_back(std::move(item.host));
        if (nx::perfEnabled) ++p.skipped;
        continue;
      }
      Transition(*item.host, RenderTextureLayout::SHADER_READ);
      if (!packs) g_neighborhood.note(nx::TextureLoad(), base, bytes);
      item.enemy = mission && enemy && p.enemyWindow.mark(uint32_t(total));
    }
    p.ready.emplace(key, std::move(item));
    p.readyBytes += total;
    if (nx::perfEnabled) {
      ++p.made;
      if (streaming) ++g_pipelineStats.streamed;
      if (packs) ++g_pipelineStats.packMade;
      p.bytes += total;
      p.peakBytes = std::max(p.peakBytes, p.readyBytes);
    }
  }
  const int64_t ns = streaming || nx::perfEnabled ? SteadyNs() - start : 0;
  if (streaming && ns > nx::StreamBudget::maxNs)
    p.pauseUntil = nx::DisplayedFrames() + nx::StreamBudget::cooldown;
  if (nx::perfEnabled) {
    p.peakNs = std::max(p.peakNs, ns);
    g_frameStats.prepNs += ns;
    g_frameStats.prepBytes += batch;
  }
#ifdef NG2_NX_SMOKE
  if (auto* file = g_loadTrace.file()) {
    std::fprintf(file, "%llu,%u,%u,%u,%llu,%lld\n",
                 static_cast<unsigned long long>(nx::DisplayedFrames()), p.made - made,
                 p.made, batch, static_cast<unsigned long long>(nx::CpuTrace::ThreadNs() - cpuStart),
                 static_cast<long long>(ns));
    if (p.pending.empty()) std::fflush(file);
  }
#endif
}
#endif

uint32_t LookUpTexture(const xenos::xe_gpu_texture_fetch_t& fetch, [[maybe_unused]] uint64_t unlockSeq,
                       [[maybe_unused]] CachedTexture** hint = nullptr) {
  bool oneD = fetch.dimension == xenos::DataDimension::k1D;
  if (!oneD && fetch.dimension != xenos::DataDimension::k2DOrStacked) {
    ReportUnsupportedTexture("3D or cube", fetch);
    return 0;
  }
  uint32_t base = uint32_t(fetch.base_address) << 12;

  // Render-to-texture results live on the GPU.
  bool mayResolve = true;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  mayResolve = !nx::NativeEnabled() || g_resolvePages.possible(base);
#ifdef NG2_NX_SMOKE
  if (!mayResolve && nx::CompareNative()) {
    static thread_local uint64_t checks;
    nx::Compared("resolve-page", checks, !g_resolvedMemory.contains(base) &&
                 !g_lastResolve.contains(base) && !g_resolvedTextures.contains(ResolvedKey(base, fetch)));
  }
#endif
#endif
  if (mayResolve && ResolveCurrent(base)) {
    // The render scale above bit 20: shaders take fetch offsets in guest
    // texels (XenosRecomp's getGuestTexture2DDimensions).
    if (auto it = g_resolvedTextures.find(ResolvedKey(base, fetch));
        it != g_resolvedTextures.end()) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
      RequireDepthOutput(it->second.get());
#endif
      Transition(*it->second, RenderTextureLayout::SHADER_READ);
      return it->second->descriptor | ((it->second->halfScale - 2) << 20);
    }
    if (auto it = g_lastResolve.find(base); it != g_lastResolve.end()
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
        && !ClearedChapterShadow(base, fetch, *it->second)
#endif
    ) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
      RequireDepthOutput(it->second);
#endif
      Transition(*it->second, RenderTextureLayout::SHADER_READ);
      return it->second->descriptor | ((it->second->halfScale - 2) << 20);
    }
  }

  TextureFormatInfo info = GetTextureFormatInfo(fetch.format);
  if (info.format == RenderFormat::UNKNOWN) {
    ReportUnsupportedTexture("format", fetch);
    return 0;
  }
  uint32_t width = oneD ? fetch.size_1d.width + 1 : fetch.size_2d.width + 1;
  uint32_t height = oneD ? 1 : fetch.size_2d.height + 1;
  const auto measure = [&] {
    auto details = GetTextureLayout(fetch, info, width, height);
    if (details.mipAddress + details.mipsSize > GUEST_MEMORY_SIZE) {
      details.levelCount = 1;  // mips past the end of memory: the base alone
      details.mipsSize = 0;
    }
    return details;
  };
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  // The direct path avoids rebuilding and hashing an immutable six-word
  // view. ResolveCurrent already ran, and all backing bytes remain subject
  // to the usual stamp, header, generation and hash checks below.
  uint64_t key;
  auto* node = hint ? *hint : nullptr;
  const bool matched = node && node->footprint.matches(fetch);
  if (matched) {
    key = node->key;
  } else {
    node = g_textureDirectory.find(base, fetch, key);
    if (hint) *hint = node;
  }
#ifdef NG2_NX_SMOKE
  if (node && nx::CompareNative()) {
    static thread_local uint64_t checks[2]{};
    auto ref = g_textures.find(TextureKey(fetch));
    const bool valid = ref != g_textures.end() && node == &ref->second && key == ref->first;
    nx::Compared("texture-node", checks[0], valid);
    if (matched) nx::Compared("binding-node", checks[1], valid);
  }
#endif
  // The live cache node owns the descriptor. Recheck resolves above
  // and the unlock generation here, even for an exact static view.
  if (node && node->host && node->contentHash && !node->host->prompts && !oneD && !fetch.stacked &&
      (info.format == RenderFormat::BC1_UNORM || info.format == RenderFormat::BC3_UNORM) &&
      g_logicFrameCount - node->changedFrame > kTextureStableFrames &&
      node->checkedFrame != ~0ull && (base >> 12) < g_textureUnlockPage.size() &&
      g_textureUnlockPage[base >> 12].load(std::memory_order_acquire) == node->unlockStamp &&
      !nx::CheckStableTexture(g_logicFrameCount, node->checkedFrame, key, kTextureRecheckFrames)) {
    if (nx::perfEnabled) {
      ++g_pipelineStats.textureViews;
      ++g_pipelineStats.layoutQueries;
      ++g_pipelineStats.layoutHits;
    }
    if (g_profile.enabled) ++g_profile.textureLookups;
#ifdef NG2_NX_SMOKE
    if (nx::CompareNative()) {
      static uint64_t checks;
      nx::Compared("material-view", checks, node->footprint.span == nx::TextureFootprint::summarize(measure()) &&
                   node->checkedFrame + 2*kTextureRecheckFrames > g_logicFrameCount &&
                   ((g_logicFrameCount + (key >> 59)) % kTextureRecheckFrames ||
                    g_logicFrameCount == node->checkedFrame));
    }
#endif
    Transition(*node->host, RenderTextureLayout::SHADER_READ);
    return node->host->descriptor;
  }
  const bool direct = node != nullptr;
  if (!direct) {
    key = TextureKey(fetch);
    auto it = g_textures.find(key);
    if (it != g_textures.end()) node = &it->second;
  }
  const bool reuse = direct || (node && node->footprint.matches(fetch));
  TextureLayout full;
  if (!reuse) full = measure();
  const auto layout = reuse ? node->footprint.span : nx::TextureFootprint::summarize(full);
  const uint64_t guestSize = layout.guestSize;
#else
  const uint64_t key = TextureKey(fetch);
  const auto full = measure();
  const auto& layout = full;
  const uint64_t guestSize = layout.levels[0].size;
#endif
  if (guestSize == 0 || base + guestSize > GUEST_MEMORY_SIZE) {
    ReportUnsupportedTexture("size", fetch);
    return 0;
  }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  auto& cached = node ? *node : g_textures[key];
  if (!reuse) cached.footprint.remember(fetch, layout);
  if (!direct) {
    cached.key = key;
    if (hint) *hint = &cached;
    g_textureDirectory.remember(base, cached, key);
  }
  if (nx::perfEnabled) {
    ++g_pipelineStats.layoutQueries;
    g_pipelineStats.layoutHits += reuse;
  }
#else
  auto& cached = g_textures[key];
#endif
#ifdef NG2_NX_SMOKE
  if (reuse && nx::CompareNative()) {
    static thread_local uint64_t checks;
    const auto reference = measure();
    nx::Compared("texture-layout", checks, layout == nx::TextureFootprint::summarize(reference) &&
                 width == reference.levels[0].width && height == reference.levels[0].height);
  }
  if (auto* trace = g_layoutTrace.file(); trace && (g_logicFrameCount & 127) < 16) {
    std::fprintf(trace, "%llu,%08x,%08x,%08x,%08x,%08x,%08x,%016llx,%u,%u,%u,%u,%llu,%u,%llu,%u\n",
                 static_cast<unsigned long long>(g_logicFrameCount), fetch.dword_0, fetch.dword_1, fetch.dword_2,
                 fetch.dword_3, fetch.dword_4, fetch.dword_5, static_cast<unsigned long long>(key),
                 info.blockSize, info.bytesPerBlock, width, height, static_cast<unsigned long long>(guestSize),
                 layout.mipAddress, static_cast<unsigned long long>(layout.mipsSize), layout.levelCount);
  }
#endif
  // The headers are made again when ours comes or goes: always checked.
  bool header = info.format == RenderFormat::R8_UNORM &&
                (base == g_menuHeader.base || base == g_inGameHeaderBase);
  // The button atlas and its palette too, with the prompts shown in the hash.
  bool promptTexture = cached.host && cached.host->prompts;
  header |= promptTexture;
  const uint64_t unlockStamp =
      (base >> 12) < g_textureUnlockPage.size()
          ? g_textureUnlockPage[base >> 12].load(std::memory_order_acquire)
          : 0;
  bool unlocked = cached.host && unlockStamp != cached.unlockStamp;
  bool stable = cached.host && !header && cached.checkedFrame != ~0ull &&
                g_logicFrameCount - cached.changedFrame > kTextureStableFrames;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  // Stage assets and the verified empty shadow surface may qualify early.
  // Keep checking video, UI, dynamic textures and same-frame D3D unlocks.
  if (unlocked) cached.use.Rewritten();
  const bool bc1Or3 = info.format == RenderFormat::BC1_UNORM || info.format == RenderFormat::BC3_UNORM;
  const bool singleLevel = nx::StaticBlocks(bc1Or3, !oneD && !fetch.stacked, guestSize,
                                            layout.mipsSize, layout.levelCount);
  bool firstUse = false;
  if (!stable && cached.host && !header && cached.contentHash &&
      (cached.host->blankShadow ||
       (info.blockSize == 4 && ((guestSize >= 16384 && layout.mipsSize) || singleLevel || cached.use.Ready())))) {
    firstUse = cached.use.Observe(g_logicFrameCount);
    stable = cached.use.Ready();
#ifdef NG2_NX_SMOKE
    if (firstUse && stable && (g_logicFrameCount + (key >> 59)) % kTextureRecheckFrames &&
        VerifyStaticReuse()) {
      uint64_t actual = TextureHash(guest::Physical(base), guestSize,
                                    guest::Physical(layout.mipAddress), layout.mipsSize);
      CheckStaticReuse(true, actual == cached.contentHash, base, guestSize + layout.mipsSize);
    }
#endif
  }
#endif
  // (stable ones on their own turn, from the key, as the memory ranges: the
  // textures of a stage came due together, 6 MB hashed one frame in 8; at
  // most twice as long for one not drawn on its turn)
  bool due = unlocked ||
             (stable ? ((g_logicFrameCount + (key >> 59)) % kTextureRecheckFrames == 0 &&
                        cached.checkedFrame != g_logicFrameCount) ||
                           g_logicFrameCount - cached.checkedFrame >= 2 * kTextureRecheckFrames
                     : cached.checkedFrame != g_logicFrameCount);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (nx::perfEnabled) {
    if (due) {
      g_pipelineStats.hashBytes += guestSize + layout.mipsSize;
      if (!stable && !header && info.blockSize == 4 && !cached.use.ReusedStorage()) {
        ++g_pipelineStats.startupChecks;
        g_pipelineStats.startupBytes += guestSize + layout.mipsSize;
      }
    }
    else if (firstUse && singleLevel && cached.use.Ready() && cached.checkedFrame != g_logicFrameCount &&
             g_logicFrameCount - cached.changedFrame <= kTextureStableFrames) {
      ++g_pipelineStats.stableBlocks;
      g_pipelineStats.stableBlockBytes += guestSize;
    }
  }
#endif
  if (g_profile.enabled) g_profile.textureLookups++;
  if (due) {
    cached.checkedFrame = g_logicFrameCount;
    cached.unlockStamp = unlockStamp;
    if (g_profile.enabled) g_profile.hashedBytes += guestSize + layout.mipsSize;
    const uint8_t* data = guest::Physical(base);
    const uint8_t* mipData = guest::Physical(layout.mipAddress);
    uint64_t hash;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    static_assert(nx::FrameChecks::interval == kTextureRecheckFrames);
    const bool intact = !header && !unlocked && !cached.use.ReusedStorage() &&
                        !g_frameMemExport && !g_exportedGuestMemory;
    const bool unchanged = stable && intact;
    // During warm-up only the original, armed allocation can qualify.
    // Neither the helper nor the per-frame content cache uses this path.
    const bool revisit = firstUse && cached.asset.load && intact;
    const nx::FrameChecks::Texture request{key, cached.contentHash, base, uint32_t(guestSize),
                                           layout.mipAddress, uint32_t(layout.mipsSize)};
    // A two-page base can be tracked even without mip levels.
    // Keep the existing minimum size for work sent to the helper.
    const bool tracked = (unchanged || revisit) && bc1Or3 && !oneD && !fetch.stacked &&
                         request.textureRange(2 * nx::AssetPages::page) &&
                         !OverlapsLateCopy(base, guestSize) &&
                         (!layout.mipsSize || !OverlapsLateCopy(layout.mipAddress, layout.mipsSize));
    const bool eligible = unchanged && tracked && request.eligible();
    const uint32_t load = tracked ? nx::TextureLoad() : 0;
    using State = nx::AssetPages::State;
    const bool continuing = tracked && cached.asset.matches(load, {base, request.bytes},
        {request.mip, request.mipBytes}, cached.contentHash);
    const auto asset = tracked && (unchanged || continuing) ? AssetState(load, nx::AssetPages::blockShape(
        uint32_t(fetch.format), fetch.size_2d.width, fetch.size_2d.height),
        kTextureRecheckFrames, cached.asset, cached.contentHash,
        {base, request.bytes}, {request.mip, request.mipBytes})
        : State::Untracked;
    const bool resident = asset == State::Reuse && nx::TextureLoad() == load &&
                          g_textureUnlockSeq.load(std::memory_order_acquire) == unlockSeq;
    if (!resident) cached.asset = {};
    auto read = [&] {
      if (eligible && nx::frameChecks.lookup(request, g_logicFrameCount, load, unlockSeq) &&
          g_textureUnlockSeq.load(std::memory_order_acquire) == unlockSeq && nx::TextureLoad() == load) {
#ifdef NG2_NX_SMOKE
        if (nx::CompareNative()) {
          static uint64_t checks;
          nx::Compared("texture-handoff", checks,
                       request.hash == TextureHash(data, guestSize, mipData, layout.mipsSize));
        }
#endif
        if (nx::perfEnabled) {
          ++g_pipelineStats.assistHits;
          g_pipelineStats.assistBytes += request.size();
        }
        return request.hash;
      }
      if (eligible) nx::frameChecks.fallback(request, g_logicFrameCount);
      return TextureHash(data, guestSize, mipData, layout.mipsSize);
    };
    if (resident) {
      hash = cached.contentHash;
      if (nx::perfEnabled) {
        g_pipelineStats.assetTexture += request.size();
        g_pipelineStats.hashBytes -= request.size();
      }
#ifdef NG2_NX_SMOKE
      if (nx::CompareNative() || VerifyStaticReuse()) {
        static uint64_t checks;
        const bool matches = TextureHash(data, guestSize, mipData, layout.mipsSize) == hash;
        nx::Compared("resident-texture", checks, matches);
        if (request.bytes == 2 * nx::AssetPages::page) {
          static uint64_t smallChecks;
          nx::Compared("resident-small-texture", smallChecks, matches);
        }
      }
#endif
    } else if (asset == State::Verify) {
      hash = TextureHash(data, guestSize, mipData, layout.mipsSize);
      if (hash == cached.contentHash && nx::TextureLoad() == load &&
          g_textureUnlockSeq.load(std::memory_order_acquire) == unlockSeq)
        cached.asset = {load, g_logicFrameCount, {base, request.bytes},
                        {request.mip, request.mipBytes}, hash, continuing ? 0u : uint32_t(kTextureRecheckFrames)};
    } else if (singleLevel && unchanged) {
      bool reused;
      hash = g_textureChecks.check(g_logicFrameCount, unlockSeq,
          base, uint32_t(guestSize), reused, read);
      if (reused && nx::perfEnabled) {
        ++g_pipelineStats.hashShared;
        g_pipelineStats.hashBytes -= guestSize;
        g_pipelineStats.hashAvoided += guestSize;
      }
#ifdef NG2_NX_SMOKE
      if (reused && nx::CompareNative()) {
        static uint64_t checks;
        nx::Compared("texture-alias", checks, hash == TextureHash(data, guestSize, mipData, layout.mipsSize));
      }
#endif
    } else {
      hash = read();
    }
    if (eligible && !cached.asset.load) {
      if (nx::perfEnabled) g_pipelineStats.assistEligible += request.size();
      if (hash == request.hash) nx::frameChecks.remember(request, g_logicFrameCount, load);
    }
#else
    hash = TextureHash(data, guestSize, mipData, layout.mipsSize);
#endif
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    if (nx::perfEnabled && !resident && singleLevel && !header && !promptTexture) {
      const auto id = unsigned(info.format == RenderFormat::BC3_UNORM);
      ++g_pipelineStats.blockHashes[id];
      g_pipelineStats.blockHashBytes[id] += guestSize;
      g_pipelineStats.blockChanges[id] += cached.host && cached.contentHash != hash;
    }
#endif
#ifdef NG2_NX_SMOKE
    if (auto* trace = g_validationTrace.file()) {
      const unsigned flags = unsigned(stable) | (unsigned(unlocked) << 1) | (unsigned(header) << 2) |
          (unsigned(singleLevel) << 3) | (unsigned(cached.use.ReusedStorage()) << 4) |
          (unsigned(!cached.host) << 5) | (unsigned(hash != cached.contentHash) << 6) |
          (unsigned(g_frameMemExport || g_exportedGuestMemory) << 7);
      std::fprintf(trace, "%llu,%llu,%llu,%u,%u,%u,%u,%u,%u,%u,%u\n",
                   static_cast<unsigned long long>(g_frameCount), static_cast<unsigned long long>(g_logicFrameCount),
                   static_cast<unsigned long long>(unlockSeq), unsigned(base), unsigned(guestSize),
                   unsigned(layout.mipAddress), unsigned(layout.mipsSize), unsigned(fetch.format),
                   unsigned(key >> 59), flags, unsigned(layout.levelCount));
    }
#endif
    if (header) {
      hash += MenuHeaderGeneration();
    }
    if (promptTexture) {
      // (once a frame, so the atlas and its palette are made for the same set)
      static uint64_t generationFrame = ~0ull;
      static uint32_t generation = 0;
      if (generationFrame != g_logicFrameCount) {
        generationFrame = g_logicFrameCount;
        generation = prompts::Generation();
      }
      hash += uint64_t(generation) * 0x9E3779B97F4A7C15ull;
    }
    if (hash != cached.contentHash || (!cached.host && cached.contentHash == 0)) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
      if (cached.host) cached.use.Rewritten();
#endif
      cached.changedFrame = g_logicFrameCount;
      if (cached.host) {
        g_garbage[g_frame].push_back(std::move(cached.host));
      }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
      // A first-use content check covers all preparation queues. A mismatched
      // or expired hint always falls back to normal texture creation.
      std::unique_ptr<RoomBlocks> room;
      const bool held = !g_standby.ready.empty() && g_heldLoad == nx::TextureLoad() &&
                        nx::DisplayedFrames() < g_standby.firstUse + nx::StreamBudget::holdFrames &&
                        g_standby.ready.contains(key);
      const bool packed = !held && !g_packs.ready.empty() &&
                          nx::TexturePacks::live(nx::TextureLoad(), g_packLoad, nx::DisplayedFrames(), g_packs.firstUse) &&
                          g_packs.ready.contains(key) && !g_prepare.ready.contains(key);
      auto& p = held ? g_standby : packed ? g_packs :
                !g_stream.ready.empty() && (g_streamLoad >> 1) == (nx::TextureLoad() >> 1) &&
                g_stream.ready.contains(key) && !g_prepare.ready.contains(key) ? g_stream : g_prepare;
      if (p.shadow && !header && info.format == RenderFormat::R16G16_UNORM &&
          layout.levelCount == 1 && !layout.mipsSize && guestSize == kShadowBytes &&
          width == kShadowSide && height == kShadowSide &&
          fetch.swizzle == kShadowSwizzle && IsClearedShadow(data, guestSize)) {
        cached.host = std::move(p.shadow);
        cached.contentHash = hash;
        p.readyBytes -= kShadowBytes;
        if (nx::perfEnabled) p.usedShadow = true;
      } else if (auto it = p.ready.find(key); it != p.ready.end()) {
        p.readyBytes -= it->second.bytes;
        if (it->second.room) {
          if (!header && it->second.hash == hash && it->second.room->matches(fetch, layout))
            room = std::move(it->second.room);
          else if (nx::perfEnabled) ++g_pipelineStats.failedHints;
        } else if (it->second.hash == hash && !header &&
                   (!packed || (it->second.bytes == guestSize + layout.mipsSize &&
                                nx::TexturePacks::live(nx::TextureLoad(), g_packLoad,
                                                      nx::DisplayedFrames(), p.firstUse)))) {
          cached.host = std::move(it->second.host);
          cached.contentHash = hash;
          cached.use.ConfirmLoaded(g_logicFrameCount);
          if (nx::perfEnabled) {
            ++p.used;
            if (held) ++g_pipelineStats.heldUsed;
            if (packed) {
              ++g_pipelineStats.packHits;
              g_pipelineStats.packBytes += it->second.bytes;
            }
            if (it->second.enemy && p.drainFrames >= nx::MissionEnemyWindow::normalSwaps)
              ++p.lateEnemyHits;
          }
          ++p.hits;
        } else {
          if (nx::perfEnabled) ++p.changed;
          if (held && nx::perfEnabled) ++g_pipelineStats.heldMiss;
          if (packed && nx::perfEnabled) ++g_pipelineStats.packChanged;
          RetirePrepared(it->second);
        }
        p.ready.erase(it);
      }
#endif
      if (!cached.host) {
        bool retry = false;  // made differently once another texture is seen
        MakeTimer made(g_frameStats.textures, g_frameStats.textureNs);
        if (g_frameStats.enabled) g_frameStats.textureBytes += guestSize + layout.mipsSize;
        if (g_profile.enabled) {
          g_profile.texturesMade++;
          g_profile.textureMadeBytes += guestSize + layout.mipsSize;
        }
#ifdef NG2_NX_SMOKE
        if (auto* trace = g_textureTrace.file(); trace && nx::OpeningActive()) {
          std::fprintf(trace, "%u,%08x,%08x,%08x,%08x,%08x,%08x,%016llx,%llu,%llu\n",
                       g_workerTrace.frame(), fetch.dword_0, fetch.dword_1, fetch.dword_2,
                       fetch.dword_3, fetch.dword_4, fetch.dword_5, static_cast<unsigned long long>(hash),
                       static_cast<unsigned long long>(guestSize),
                       static_cast<unsigned long long>(layout.mipsSize));
        }
#endif
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
        if (reuse) full = measure();
        if (room) {
#ifdef NG2_NX_SMOKE
          if (nx::CompareNative()) {
            static uint64_t checks;
            std::vector<uint8_t> ref(guestSize + layout.mipsSize);
            std::memcpy(ref.data(), data, guestSize);
            if (layout.mipsSize) std::memcpy(ref.data()+guestSize, mipData, layout.mipsSize);
            RoomBlocks current;
            nx::Compared("room-blocks", checks, current.prepare(fetch, info, full, ref.data()) &&
                         current.linear == room->linear);
          }
#endif
          cached.host = room->upload(fetch, info, full);
          if (cached.host && (singleLevel || (guestSize >= 16384 && layout.mipsSize)))
            cached.use.ConfirmLoaded(g_logicFrameCount);
          if (cached.host && nx::perfEnabled) ++g_pipelineStats.streamedUsed;
        }
#endif
        if (!cached.host)
          cached.host = CreateTexture(fetch, info, full, data, guestSize, mipData, layout.mipsSize, &retry);
        // (a texture that couldn't be made keeps its hash too: not retried until
        // its content changes)
        cached.contentHash = retry && cached.host ? 0 : hash;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
        // The creation draw has already read every byte. Count it as the
        // first observation, keeping the nine-consecutive-frame threshold.
        if (cached.host && cached.contentHash && !header && info.blockSize == 4 &&
            (singleLevel || (guestSize >= 16384 && layout.mipsSize))) {
          cached.use.Observe(g_logicFrameCount);
          g_neighborhood.note(nx::TextureLoad(), base, guestSize);
        }
#endif
      }
    }
  }
  if (!cached.host) {
    return 0;  // (couldn't be made: drawn without it)
  }
  Transition(*cached.host, RenderTextureLayout::SHADER_READ);
  return cached.host->descriptor;
}

// The frame's texture lookups by fetch constant: a frame looks up thousands
// (every slot of every draw) of a few hundred textures. Forgotten at each
// frame, and a resolve forgets the ones at its destination (what it holds and
// the resolved texture's layout change).
#ifndef __SWITCH__
struct FetchKey {
  uint32_t dwords[6];
  bool operator==(const FetchKey& other) const {
    return std::memcmp(dwords, other.dwords, sizeof(dwords)) == 0;
  }
};
struct FetchKeyHash {
  size_t operator()(const FetchKey& key) const { return XXH3_64bits(key.dwords, sizeof(key.dwords)); }
};
std::unordered_map<FetchKey, uint32_t, FetchKeyHash> g_frameTextures;
// The memo's keys by base address, for a resolve's (each list is the frame's
// it's stamped with: older ones are empty).
struct FrameTextureKeys {
  uint64_t frame = ~0ull;
  uint64_t unlockSeq = 0;
  std::vector<FetchKey> keys;
};
std::unordered_map<uint32_t, FrameTextureKeys> g_frameTexturesByBase;
uint64_t g_frameTexturesFrame = ~0ull;
uint64_t g_frameTexturesUnlockSeq = 0;
#endif

void ForgetFrameTextures(uint32_t base) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  g_textureChecks.invalidate();
  g_frameBindings.forget(base);
#endif
#ifndef __SWITCH__
  auto it = g_frameTexturesByBase.find(base);
  if (it == g_frameTexturesByBase.end() || it->second.frame != g_logicFrameCount ||
      it->second.unlockSeq != g_frameTexturesUnlockSeq) {
    return;
  }
  for (const FetchKey& key : it->second.keys) {
    g_frameTextures.erase(key);
  }
  it->second.keys.clear();
#endif
}

#ifndef __SWITCH__
uint32_t GetTexture(const xenos::xe_gpu_texture_fetch_t& fetch, uint64_t unlockSeq,
                    bool* miss = nullptr, CachedTexture** hint = nullptr) {
  if (g_frameTexturesFrame != g_logicFrameCount || g_frameTexturesUnlockSeq != unlockSeq) {
    g_frameTexturesFrame = g_logicFrameCount;
    g_frameTexturesUnlockSeq = unlockSeq;
    g_frameTextures.clear();
  }
  FetchKey key;
  std::memcpy(key.dwords, &fetch.dword_0, sizeof(key.dwords));
  auto [it, inserted] = g_frameTextures.try_emplace(key, 0u);
  if (miss) *miss = inserted;
  if (inserted) {
    it->second = LookUpTexture(fetch, unlockSeq, hint);
    FrameTextureKeys& byBase = g_frameTexturesByBase[uint32_t(fetch.base_address) << 12];
    if (byBase.frame != g_logicFrameCount || byBase.unlockSeq != g_frameTexturesUnlockSeq) {
      byBase.frame = g_logicFrameCount;
      byBase.unlockSeq = g_frameTexturesUnlockSeq;
      byBase.keys.clear();
    }
    byBase.keys.push_back(key);
  }
  return it->second;
}
#endif

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
TextureBindings::Entry& GetBinding(uint32_t slot, const xenos::xe_gpu_texture_fetch_t& fetch) {
  StageTimer timer(Stage::kTexture);
  const uint64_t seq = g_textureUnlockSeq.load(std::memory_order_acquire);
  auto& entry = g_frameBindings.find(slot, &fetch, uint32_t(fetch.base_address) << 12,
                                     g_logicFrameCount, seq);
  if (nx::perfEnabled) {
    ++g_pipelineStats.fetches;
    g_pipelineStats.fetchHits += entry.valid;
  }
#ifdef NG2_NX_SMOKE
  if (nx::CompareNative()) {
    // A miss can upload data or move a prepared texture. Only perform
    // that lookup once, using the original map to check both decisions.
    static thread_local uint64_t checks;
    bool miss;
    const auto reference = GetTexture(fetch, seq, &miss, &entry.node);
    nx::Compared("binding", checks, miss == !entry.valid &&
                 (miss || entry.descriptor == reference));
    if (miss) entry.descriptor = reference;
  } else
#endif
  if (!entry.valid) entry.descriptor = LookUpTexture(fetch, seq, &entry.node);
  entry.valid = true;
  return entry;
}

uint32_t BoundSampler(TextureBindings::Entry& entry, const xenos::xe_gpu_texture_fetch_t& fetch,
                      bool smooth, int32_t bias, int32_t aniso) {
  if (!entry.sampled(smooth, bias, aniso)) {
    const auto key = nx::SamplerBindings::key(fetch, smooth, bias, aniso);
    auto& slot = g_samplerBindings.slot(key);
    if (nx::perfEnabled) ++g_pipelineStats.samplerQueries;
    if (slot.matches(key)) {
      entry.sampler = slot.index;
      entry.resident = true;
      if (nx::perfEnabled) ++g_pipelineStats.samplerShared;
#ifdef NG2_NX_SMOKE
      if (nx::CompareNative()) {
        static thread_local uint64_t checks;
        nx::Compared("shared-sampler", checks, entry.sampler == GetSampler(fetch, smooth, bias, aniso));
      }
#endif
    } else {
      bool resident;
      entry.sampler = GetSampler(fetch, smooth, bias, aniso, &resident);
      entry.resident = resident;
      // A failed creation or descriptor exhaustion must remain retryable.
      if (resident) slot = {key, entry.sampler};
    }
#ifdef NG2_NX_SMOKE
    if (auto* trace = g_samplerTrace.file(); trace && (g_logicFrameCount & 127) < 16) {
      std::fprintf(trace, "%llu,%08x,%08x,%08x,%08x,%08x,%08x,%u,%d,%d,%u\n",
                   static_cast<unsigned long long>(g_logicFrameCount), fetch.dword_0, fetch.dword_1, fetch.dword_2,
                   fetch.dword_3, fetch.dword_4, fetch.dword_5, unsigned(smooth), bias, aniso, entry.sampler);
    }
#endif
    entry.smooth = smooth;
    entry.bias = bias;
    entry.aniso = aniso;
  } else {
    if (nx::perfEnabled) ++g_pipelineStats.samplerHits;
#ifdef NG2_NX_SMOKE
    if (nx::CompareNative()) {
      static thread_local uint64_t checks;
      nx::Compared("sampler", checks, entry.sampler == GetSampler(fetch, smooth, bias, aniso));
    }
#endif
  }
  return entry.sampler;
}

// Both the variance filter and the depth-of-field shader read only R.
// depth_copy_ps stores the same single-sample D32 value in an R32 target
// at the same texel. Keep the original sampler, including the linear
// interpolation for focus. Never put the borrowed view in FrameBindings.
uint32_t DirectDepth(const xenos::xe_gpu_texture_fetch_t& fetch, HostTexture* attachment,
                     bool focus, uint32_t& sampler) {
  const unsigned width = fetch.size_2d.width + 1, height = fetch.size_2d.height + 1;
  if (fetch.dimension != xenos::DataDimension::k2DOrStacked || fetch.stacked ||
      fetch.mip_min_level || !nx::NativeEnabled()) return 0;
  const auto aniso = REXCVAR_GET(anisotropic_filtering);
  if (focus) {
    if (width != 960 || height != 540 || fetch.min_filter != xenos::TextureFilter::kLinear ||
        fetch.mag_filter != xenos::TextureFilter::kLinear || fetch.mip_filter != xenos::TextureFilter::kLinear ||
        fetch.clamp_x != xenos::ClampMode::kClampToEdge || fetch.clamp_y != xenos::ClampMode::kClampToEdge ||
        (aniso < 0 ? uint32_t(fetch.aniso_filter) : uint32_t(aniso)) >= 2) return 0;
  } else if (!nx::shadowSize(width, height) || fetch.mag_filter != xenos::TextureFilter::kPoint ||
             fetch.min_filter != xenos::TextureFilter::kPoint || fetch.mip_filter != xenos::TextureFilter::kPoint) {
    return 0;
  }
  const auto& saved = (focus ? g_sceneDepth : width == 1024 ? g_largeShadowDepth : g_shadowDepth).saved;
  if (!saved.output) return 0;
  const auto address = uint32_t(fetch.base_address) << 12;
  auto it = g_resolvedTextures.find(ResolvedKey(address, fetch));
  if (it == g_resolvedTextures.end() || !ResolveCurrent(address)) return 0;
  auto* image = saved.sample(it->second.get(), attachment);
  if (!image || image->width != width || image->height != height || !image->descriptor ||
      image->pendingReadback || saved.output->pendingReadback ||
      (attachment && attachment->texture == image->texture)) return 0;
  bool resident = false;
  sampler = GetSampler(fetch, false, REXCVAR_GET(texture_lod_bias), aniso, &resident);
  if (!resident) return 0;
  auto& source = *image;
  Transition(source, RenderTextureLayout::SHADER_READ);
  if (nx::perfEnabled) ++(focus ? g_pipelineStats.focusDepth : g_pipelineStats.directDepth);
#ifdef NG2_NX_SMOKE
  if (nx::CompareNative()) {
    static uint64_t checks[2];
    const bool valid = source.format == RenderFormat::D32_FLOAT_S8_UINT && source.halfScale == 2 &&
        source.descriptor && source.view && source.samples == RenderSampleCount::COUNT_1 &&
        source.descriptor != saved.output->descriptor && source.texture != saved.output->texture &&
        saved.output->width == width && saved.output->height == height && saved.output->halfScale == 2 &&
        saved.output->format == RenderFormat::R32_FLOAT && saved.output->samples == RenderSampleCount::COUNT_1 &&
        source.layout == RenderTextureLayout::SHADER_READ && saved.source == image && image != attachment;
    if (focus) {
      nx::Compared("focus-depth", checks[1], valid && !source.stencilUsed &&
                   saved.output == g_sceneDepth.saved.output && width == 960 && height == 540 &&
                   sampler == GetSampler(fetch, false, REXCVAR_GET(texture_lod_bias), aniso));
    } else {
      nx::Compared("direct-depth", checks[0], valid &&
                   g_postSource[source.descriptor] == (width == 1024 ? PostSource::LargeFilter : PostSource::Filter));
    }
  }
#endif
  return source.descriptor;
}
#endif

// Device state ----------------------------------------------------------------

// The device keeps GPU register shadows in blocks (docs/d3d-map-c.md).
uint32_t Register(uint32_t device, uint32_t index) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  auto* bank = nx::Bank(device);
  if (bank && !nx::CompareNative()) return bank->Register(index);
#endif
  struct Block {
    uint32_t first, count, offset;
  };
  static constexpr Block blocks[] = {
      {0x2000, 16, 0x2880}, {0x2100, 21, 0x28CC}, {0x2180, 5, 0x2920},  {0x2200, 12, 0x2934},
      {0x2280, 21, 0x2964}, {0x2300, 38, 0x29B8}, {0x2380, 8, 0x2A50},
  };
  for (const auto& block : blocks) {
    if (index >= block.first && index < block.first + block.count) {
      const auto value = guest::Load32(device + block.offset + (index - block.first) * 4);
#ifdef NG2_NX_SMOKE
      if (bank && nx::CompareNative()) {
        static thread_local uint64_t checks;
        nx::Compared("register", checks, value == bank->Register(index));
      }
#endif
      return value;
    }
  }
  return 0;
}

float RegisterFloat(uint32_t device, uint32_t index) {
  uint32_t bits = Register(device, index);
  float value;
  std::memcpy(&value, &bits, sizeof(value));
  return value;
}

// Whether a target's blend reads the blend constants (RB_BLEND_RED..ALPHA):
// the game fades a frozen picture out over a cut with them (#58).
bool UsesBlendConstants(uint32_t blendControl) {
  reg::RB_BLENDCONTROL blend;
  blend.value = blendControl;
  auto constant = [](xenos::BlendFactor f) {
    return f == xenos::BlendFactor::kConstantColor || f == xenos::BlendFactor::kOneMinusConstantColor ||
           f == xenos::BlendFactor::kConstantAlpha || f == xenos::BlendFactor::kOneMinusConstantAlpha;
  };
  return constant(blend.color_srcblend) || constant(blend.color_destblend) ||
         constant(blend.alpha_srcblend) || constant(blend.alpha_destblend);
}

RenderBlend ConvertBlend(xenos::BlendFactor factor) {
  switch (factor) {
    case xenos::BlendFactor::kZero: return RenderBlend::ZERO;
    case xenos::BlendFactor::kOne: return RenderBlend::ONE;
    case xenos::BlendFactor::kSrcColor: return RenderBlend::SRC_COLOR;
    case xenos::BlendFactor::kOneMinusSrcColor: return RenderBlend::INV_SRC_COLOR;
    case xenos::BlendFactor::kSrcAlpha: return RenderBlend::SRC_ALPHA;
    case xenos::BlendFactor::kOneMinusSrcAlpha: return RenderBlend::INV_SRC_ALPHA;
    case xenos::BlendFactor::kDstColor: return RenderBlend::DEST_COLOR;
    case xenos::BlendFactor::kOneMinusDstColor: return RenderBlend::INV_DEST_COLOR;
    case xenos::BlendFactor::kDstAlpha: return RenderBlend::DEST_ALPHA;
    case xenos::BlendFactor::kOneMinusDstAlpha: return RenderBlend::INV_DEST_ALPHA;
    case xenos::BlendFactor::kConstantColor: return RenderBlend::BLEND_FACTOR;
    case xenos::BlendFactor::kOneMinusConstantColor: return RenderBlend::INV_BLEND_FACTOR;
    case xenos::BlendFactor::kConstantAlpha: return RenderBlend::BLEND_FACTOR_ALPHA;
    case xenos::BlendFactor::kOneMinusConstantAlpha: return RenderBlend::INV_BLEND_FACTOR_ALPHA;
    case xenos::BlendFactor::kSrcAlphaSaturate: return RenderBlend::SRC_ALPHA_SAT;
  }
  return RenderBlend::ONE;
}

RenderBlendOperation ConvertBlendOp(xenos::BlendOp op) {
  switch (op) {
    case xenos::BlendOp::kAdd: return RenderBlendOperation::ADD;
    case xenos::BlendOp::kSubtract: return RenderBlendOperation::SUBTRACT;
    case xenos::BlendOp::kMin: return RenderBlendOperation::MIN;
    case xenos::BlendOp::kMax: return RenderBlendOperation::MAX;
    case xenos::BlendOp::kRevSubtract: return RenderBlendOperation::REV_SUBTRACT;
  }
  return RenderBlendOperation::ADD;
}

RenderComparisonFunction ConvertCompare(xenos::CompareFunction function) {
  switch (function) {
    case xenos::CompareFunction::kNever: return RenderComparisonFunction::NEVER;
    case xenos::CompareFunction::kLess: return RenderComparisonFunction::LESS;
    case xenos::CompareFunction::kEqual: return RenderComparisonFunction::EQUAL;
    case xenos::CompareFunction::kLessEqual: return RenderComparisonFunction::LESS_EQUAL;
    case xenos::CompareFunction::kGreater: return RenderComparisonFunction::GREATER;
    case xenos::CompareFunction::kNotEqual: return RenderComparisonFunction::NOT_EQUAL;
    case xenos::CompareFunction::kGreaterEqual: return RenderComparisonFunction::GREATER_EQUAL;
    case xenos::CompareFunction::kAlways: return RenderComparisonFunction::ALWAYS;
  }
  return RenderComparisonFunction::ALWAYS;
}

RenderStencilOp ConvertStencilOp(xenos::StencilOp op) {
  switch (op) {
    case xenos::StencilOp::kKeep: return RenderStencilOp::KEEP;
    case xenos::StencilOp::kZero: return RenderStencilOp::ZERO;
    case xenos::StencilOp::kReplace: return RenderStencilOp::REPLACE;
    case xenos::StencilOp::kIncrementClamp: return RenderStencilOp::INCREMENT_AND_CLAMP;
    case xenos::StencilOp::kDecrementClamp: return RenderStencilOp::DECREMENT_AND_CLAMP;
    case xenos::StencilOp::kInvert: return RenderStencilOp::INVERT;
    case xenos::StencilOp::kIncrementWrap: return RenderStencilOp::INCREMENT_AND_WRAP;
    case xenos::StencilOp::kDecrementWrap: return RenderStencilOp::DECREMENT_AND_WRAP;
  }
  return RenderStencilOp::KEEP;
}

// D3DDECLTYPE on the 360: bits 0-5 GPU vertex format, 8 signed, 9 integer.
uint32_t ElementFlags(uint32_t declType) {
  uint32_t format = declType & 0x3F;
  uint32_t flags = format | (declType & 0x300);
  if (declType == 0x182886) {  // D3DDECLTYPE_D3DCOLOR: BGRA in memory
    flags |= 0x800;
  }
  return flags;
}

// D3D's scissor state in the device (docs/d3d-map-c.md, SetScissorRect):
// D3DRS_SCISSORTESTENABLE, and the rect (left, top, right, bottom).
constexpr uint32_t kScissorEnable = 11848, kScissorRect = 12668;

// Shared constants, laid out as docs/shaders.md describes.
struct SharedConstants {
  uint32_t textureIndices[4][32];
  uint32_t samplerIndices[32];
  uint32_t booleans[8];
  uint32_t swappedTexcoords;
  float alphaThreshold;
  float halfPixelOffset[2];
  uint64_t guestMemoryBase;
  uint32_t vertexFetch[96][2];
  uint32_t vertexElements[16][4];
  float ndcTransform[4];
  uint32_t alphaFunc;  // RB_COLORCONTROL alpha_func
  float resolutionScale;  // host pixels per guest pixel (g_resolutionScale)
  float debugColor[4];  // NG2_DEBUG_HIGHLIGHT
};
static_assert(offsetof(SharedConstants, samplerIndices) == 512);
static_assert(offsetof(SharedConstants, booleans) == 640);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
static_assert(offsetof(SharedConstants, booleans) == nx::BindingWords::bytes);
static_assert(DESCRIPTOR_NULL_3D == 1 && DESCRIPTOR_NULL_CUBE == 2);
static_assert(sizeof(SharedConstants) == nx::SharedUpload::bytes);
static_assert(offsetof(SharedConstants, vertexFetch) + 89 * 8 == 88 * 16);
static_assert(offsetof(SharedConstants, vertexElements) <= 92 * 16);
static_assert(offsetof(SharedConstants, vertexElements) <= nx::FogSteps::offset &&
              nx::FogSteps::offset + 16 <= offsetof(SharedConstants, ndcTransform));
static_assert(offsetof(SharedConstants, ndcTransform) >= 107 * 16);
#endif
static_assert(offsetof(SharedConstants, guestMemoryBase) == 688);
static_assert(offsetof(SharedConstants, vertexFetch) == 696);
static_assert(offsetof(SharedConstants, vertexElements) == 1464);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
static_assert(nx::InstanceBounds::offset == offsetof(SharedConstants, vertexElements) + 8);
static_assert(nx::InstanceBounds::offset + nx::InstanceBounds::maskBytes ==
              offsetof(SharedConstants, ndcTransform));
#endif
static_assert(offsetof(SharedConstants, ndcTransform) == 1720);
static_assert(offsetof(SharedConstants, swappedTexcoords) == 42 * 16);
static_assert(offsetof(SharedConstants, alphaFunc) == 1736);
static_assert(offsetof(SharedConstants, resolutionScale) == 1740);
static_assert(offsetof(SharedConstants, debugColor) == 1744);

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
// The worker writes booleans and all live fetches on every draw. The
// 3D and cube tables keep their blank descriptors. Every 1D, 2D or sampler
// override, including the title palette, belongs to a sampled slot. Track
// those slots separately for each scratch buffer, even on an early return.
struct DrawScratch {
  SharedConstants data{};
  nx::LightPair lights{};
  uint32_t dirty = 0;
  bool hasElements = false;

  constexpr DrawScratch() {
    static_assert(DESCRIPTOR_NULL_2D == 0 && SAMPLER_LINEAR_CLAMP == 0);
    for (uint32_t i = 0; i < 32; ++i) {
      data.textureIndices[1][i] = DESCRIPTOR_NULL_3D;
      data.textureIndices[2][i] = DESCRIPTOR_NULL_CUBE;
    }
  }

  SharedConstants& begin(uint32_t slots) {
    for (uint32_t mask = dirty; mask; mask &= mask - 1) {
      const auto i = std::countr_zero(mask);
      data.textureIndices[0][i] = data.textureIndices[3][i] = DESCRIPTOR_NULL_2D;
      data.samplerIndices[i] = SAMPLER_LINEAR_CLAMP;
    }
    dirty = slots;
    data.swappedTexcoords = 0;
    data.halfPixelOffset[0] = data.halfPixelOffset[1] = 0;
    // Raw vertex fetches leave the declaration table untouched. The
    // packed mesh and fog overrides go into the uploaded copy only.
    if (hasElements) {
      std::memset(data.vertexElements, 0, sizeof(data.vertexElements));
      hasElements = false;
    }
    std::memset(data.ndcTransform, 0, sizeof(data.ndcTransform));
    std::memset(data.debugColor, 0, sizeof(data.debugColor));
#ifdef NG2_NX_SMOKE
    if (nx::CompareNative()) {
      static uint64_t checks;
      static constexpr SharedConstants defaults = [] {
        SharedConstants ref{};
        for (unsigned i = 0; i < 32; ++i) {
          ref.textureIndices[0][i] = ref.textureIndices[3][i] = DESCRIPTOR_NULL_2D;
          ref.textureIndices[1][i] = DESCRIPTOR_NULL_3D;
          ref.textureIndices[2][i] = DESCRIPTOR_NULL_CUBE;
          ref.samplerIndices[i] = SAMPLER_LINEAR_CLAMP;
        }
        return ref;
      }();
      // Include unused slots and float bit patterns such as negative zero.
      nx::Compared("draw-defaults", checks,
                   !std::memcmp(&data, &defaults, nx::BindingWords::bytes) &&
                   !data.swappedTexcoords &&
                   !std::memcmp(data.halfPixelOffset, defaults.halfPixelOffset, sizeof(data.halfPixelOffset)) &&
                   !std::memcmp(data.vertexElements, defaults.vertexElements, sizeof(data.vertexElements)) &&
                   !std::memcmp(data.ndcTransform, defaults.ndcTransform, sizeof(data.ndcTransform)) &&
                   !std::memcmp(data.debugColor, defaults.debugColor, sizeof(data.debugColor)));
    }
#endif
    return data;
  }
};
#endif

// Pipeline state that varies per draw (hashed into the pipeline key).
// The depth bias of a draw (PA_SU_POLY_OFFSET_*) in Vulkan's terms, picked
// as Xenia does (draw_util::GetPreferredFacePolygonOffset): one bias for the
// whole draw, the front face's unless that face is culled. The guest offset
// is in depth units, about 2^-24 each on the host's float buffer near 1; the
// scale is in 1/16 subpixels.
void PolygonOffset(uint32_t device, reg::PA_SU_SC_MODE_CNTL mode, uint32_t primitive,
                   float resolutionScale, float& constant, float& slope) {
  float scale = 0.0f, offset = 0.0f;
  auto type = xenos::PrimitiveType(primitive);
  bool polygonal = type != xenos::PrimitiveType::kPointList &&
                   type != xenos::PrimitiveType::kLineList &&
                   type != xenos::PrimitiveType::kLineStrip &&
                   type != xenos::PrimitiveType::kLineLoop &&
                   type != xenos::PrimitiveType::kRectangleList;
  if (polygonal) {
    if (mode.poly_offset_front_enable && !mode.cull_front) {
      scale = RegisterFloat(device, 0x2380);
      offset = RegisterFloat(device, 0x2381);
    }
    if (mode.poly_offset_back_enable && !mode.cull_back && scale == 0.0f && offset == 0.0f) {
      scale = RegisterFloat(device, 0x2382);
      offset = RegisterFloat(device, 0x2383);
    }
  } else if (mode.poly_offset_para_enable) {
    scale = RegisterFloat(device, 0x2380);
    offset = RegisterFloat(device, 0x2381);
  }
  // The pipeline takes whole units: rounded away from zero, as Xenia's
  // GetD3D10IntegerPolygonOffset (more bias is better than none).
  constant = std::copysign(std::ceil(std::abs(offset) * float(1u << 24)), offset);
  // Per host pixel the depth slope is smaller by the target's scale (Xenia
  // multiplies by its resolution scale too; small targets are drawn at 1x).
  slope = scale * xenos::kPolygonOffsetScaleSubpixelUnit * resolutionScale;
}

struct PipelineKey {
  uint64_t vertexShader;  // shader cache entry hashes
  uint64_t pixelShader;
  uint32_t primitive;
  uint32_t colorFormats[4];  // RenderFormat::UNKNOWN past the bound targets
  uint32_t depthFormat;
  uint32_t samples;
  uint32_t blendControls[4];
  uint32_t colorMask;  // RB_COLOR_MASK, 4 bits a target, minus unwritten outputs
  uint32_t depthControl;
  uint32_t stencilMasks;
  uint32_t cull;
  uint32_t alphaTest;
  uint32_t alphaToCoverage;
  float depthBias;  // host units (PolygonOffset)
  float slopeDepthBias;
  // PA_CL_CLIP_CNTL.clip_disable: geometry isn't clipped at the near and far
  // planes, its depth clamped (0, as in the seed's lists: clipped).
  uint32_t clipDisabled = 0;
};
static_assert(sizeof(PipelineKey) == 96);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
nx::PipelineHints<PipelineKey, PipelineEntry> g_pipelineHints;
#endif

// NG2_PIPELINE_STATS=1: the driver's statistics of each shader pair's first
// pipeline (VK_KHR_pipeline_executable_properties: registers, scratch,
// instructions), to see what a slow draw's shaders compiled to on a driver
// that has no other way to show it (#2, AMD's Windows driver).
void LogPipelineStatistics(const PipelineKey& key, const RenderPipeline& pipeline) {
  static std::mutex mutex;
  static std::unordered_set<uint64_t> logged;
  uint64_t pair = key.vertexShader * 31 + key.pixelShader;
  {
    std::lock_guard lock(mutex);
    if (!logged.insert(pair).second) {
      return;
    }
  }
  std::string text = pipeline.getStatistics();
  if (text.empty()) {
    REXLOG_INFO("video: pipeline vs {:016X} ps {:016X}: no statistics from the driver",
                key.vertexShader, key.pixelShader);
    return;
  }
  for (size_t begin = 0, end; begin < text.size(); begin = end + 1) {
    end = text.find('\n', begin);
    if (end == std::string::npos) {
      end = text.size();
    }
    if (end > begin) {
      REXLOG_INFO("video: pipeline vs {:016X} ps {:016X} {}", key.vertexShader, key.pixelShader,
                  std::string_view(text).substr(begin, end - begin));
    }
  }
}

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
// Integer attributes preserve the five packed dwords of each slot-95
// record, including the original half bits and signed 11:11:10 normal.
const RenderInputSlot kInstanceSlot(0, nx::InstanceVertex::vertexStride);
constexpr uint32_t kQuadStride = 8;
const RenderInputSlot kQuadSlot(0, kQuadStride);
const RenderInputElement kQuadElement{"TEXCOORD", 0, 0, RenderFormat::R32G32_UINT, 0, 0};
// Slot 95 stays in the synchronized guest buffer. Use integer inputs so
// the shader can unpack all formats with the original byte order.
const RenderInputSlot kMeshSlots[] = {
    {0, 24}, {0, 28}, {0, 32}, {0, 36}, {0, 44}, {0, 48}};
const RenderInputElement kMeshElements[][3] = {
    {{"TEXCOORD", 0, 0, RenderFormat::R32G32B32A32_UINT, 0, 0},
     {"TEXCOORD", 1, 1, RenderFormat::R32G32_UINT, 0, 16}},
    {{"TEXCOORD", 0, 0, RenderFormat::R32G32B32A32_UINT, 0, 0},
     {"TEXCOORD", 1, 1, RenderFormat::R32G32B32_UINT, 0, 16}},
    {{"TEXCOORD", 0, 0, RenderFormat::R32G32B32A32_UINT, 0, 0},
     {"TEXCOORD", 1, 1, RenderFormat::R32G32B32A32_UINT, 0, 16}},
    {{"TEXCOORD", 0, 0, RenderFormat::R32G32B32A32_UINT, 0, 0},
     {"TEXCOORD", 1, 1, RenderFormat::R32G32B32A32_UINT, 0, 16},
     {"TEXCOORD", 2, 2, RenderFormat::R32G32_UINT, 0, 32}},
    {{"TEXCOORD", 0, 0, RenderFormat::R32G32B32A32_UINT, 0, 0},
     {"TEXCOORD", 1, 1, RenderFormat::R32G32B32A32_UINT, 0, 16},
     {"TEXCOORD", 2, 2, RenderFormat::R32G32B32_UINT, 0, 32}}};
constexpr uint32_t MeshKind(uint32_t stride) {
  return stride == 24 ? 0 : stride == 28 ? 1 : stride == 32 ? 2 :
         stride == 36 ? 3 : stride == 44 ? 4 : 5;
}
const RenderInputElement kDepthPosition{"TEXCOORD", 0, 0, RenderFormat::R32G32B32_UINT, 0, 0};
const RenderInputElement kInstanceElements[] = {
    {"TEXCOORD", 0, 0, RenderFormat::R32G32B32A32_UINT, 0, 0},
    {"TEXCOORD", 1, 1, RenderFormat::R32_UINT, 0, 16}};
#endif

std::unique_ptr<RenderPipeline> MakePipeline(const PipelineKey& key, RenderShader* vertexShader,
                                             RenderShader* pixelShader, [[maybe_unused]] bool instanceInput = false,
                                             [[maybe_unused]] uint32_t meshStride = 0,
                                             bool greaterAlpha = false) {
  RenderGraphicsPipelineDesc desc;
  desc.pipelineLayout = g_pipelineLayout.get();
  desc.vertexShader = vertexShader;
  desc.pixelShader = pixelShader;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (meshStride && key.pixelShader == 1) {
    // The no-fragment TU3 strips fetch just position, at the original
    // stride. No color, normal or texture-coordinate input is needed.
    desc.inputSlots = meshStride == 20 ? &kInstanceSlot : &kMeshSlots[MeshKind(meshStride)];
    desc.inputSlotsCount = 1;
    desc.inputElements = &kDepthPosition;
    desc.inputElementsCount = 1;
  } else if (meshStride == kQuadStride) {
    desc.inputSlots = &kQuadSlot;
    desc.inputSlotsCount = 1;
    desc.inputElements = &kQuadElement;
    desc.inputElementsCount = 1;
  } else if (instanceInput || meshStride == nx::InstanceVertex::vertexStride) {
    // The 20-byte lit meshes share the format with instanced geometry.
    desc.inputSlots = &kInstanceSlot;
    desc.inputSlotsCount = 1;
    desc.inputElements = kInstanceElements;
    desc.inputElementsCount = std::size(kInstanceElements);
  } else if (meshStride) {
    const auto kind = MeshKind(meshStride);
    desc.inputSlots = &kMeshSlots[kind];
    desc.inputSlotsCount = 1;
    // The 36-byte layout leaves the final word unused. Both layouts
    // consume two uint4 attributes, with different hardware strides.
    desc.inputElements = kMeshElements[kind - (meshStride >= 36)];
    desc.inputElementsCount = meshStride >= 44 ? 3 : 2;
  }
#endif
  if (key.primitive == uint32_t(xenos::PrimitiveType::kRectangleList)) {
    desc.geometryShader = g_rectListShader.get();
    desc.primitiveTopology = RenderPrimitiveTopology::TRIANGLE_LIST;
  } else {
    switch (xenos::PrimitiveType(key.primitive)) {
      case xenos::PrimitiveType::kPointList:
        desc.primitiveTopology = RenderPrimitiveTopology::POINT_LIST;
        break;
      case xenos::PrimitiveType::kLineList:
        desc.primitiveTopology = RenderPrimitiveTopology::LINE_LIST;
        break;
      case xenos::PrimitiveType::kLineStrip:
        desc.primitiveTopology = RenderPrimitiveTopology::LINE_STRIP;
        break;
      case xenos::PrimitiveType::kTriangleFan:
        desc.primitiveTopology = RenderPrimitiveTopology::TRIANGLE_FAN;
        break;
      case xenos::PrimitiveType::kTriangleStrip:
        desc.primitiveTopology = RenderPrimitiveTopology::TRIANGLE_STRIP;
        break;
      default:
        desc.primitiveTopology = RenderPrimitiveTopology::TRIANGLE_LIST;
        break;
    }
  }
  // Clipped at the near and far planes as on the console, unless the game
  // turns clipping off. Left to plume's default (depth clamp, no clipping), a
  // triangle that came up to the camera was drawn all the way to the eye, where
  // it covers the screen: a Ninpo cast's swirl seen from inside it (cast in
  // water, the camera turned by hand) drew long wedges of the scene's copy
  // across the picture (#119).
  desc.depthClipEnabled = !key.clipDisabled;
  reg::PA_SU_SC_MODE_CNTL mode;
  mode.value = key.cull;
  // Front faces are counter-clockwise unless PA_SU_SC_MODE_CNTL.face (as
  // Xenia sets VkPipelineRasterizationStateCreateInfo.frontFace); plume's
  // pipelines take clockwise as front, so a culled side is the other one.
  if (mode.cull_front && mode.cull_back) {
    desc.cullMode = RenderCullMode::NONE;  // everything culled: drawn as nothing below
  } else if (mode.cull_front) {
    desc.cullMode = mode.face ? RenderCullMode::FRONT : RenderCullMode::BACK;
  } else if (mode.cull_back) {
    desc.cullMode = mode.face ? RenderCullMode::BACK : RenderCullMode::FRONT;
  }
  for (uint32_t i = 0; i < 4 && key.colorFormats[i] != uint32_t(RenderFormat::UNKNOWN); i++) {
    desc.renderTargetFormat[i] = RenderFormat(key.colorFormats[i]);
    desc.renderTargetCount = i + 1;
    reg::RB_BLENDCONTROL blend;
    blend.value = key.blendControls[i];
    auto& target = desc.renderTargetBlend[i];
    target.srcBlend = ConvertBlend(blend.color_srcblend);
    target.dstBlend = ConvertBlend(blend.color_destblend);
    target.blendOp = ConvertBlendOp(blend.color_comb_fcn);
    target.srcBlendAlpha = ConvertBlend(blend.alpha_srcblend);
    target.dstBlendAlpha = ConvertBlend(blend.alpha_destblend);
    target.blendOpAlpha = ConvertBlendOp(blend.alpha_comb_fcn);
    target.blendEnabled =
        !(target.srcBlend == RenderBlend::ONE && target.dstBlend == RenderBlend::ZERO &&
          target.blendOp == RenderBlendOperation::ADD &&
          target.srcBlendAlpha == RenderBlend::ONE && target.dstBlendAlpha == RenderBlend::ZERO &&
          target.blendOpAlpha == RenderBlendOperation::ADD);
    if (target.blendEnabled && UsesBlendConstants(key.blendControls[i])) {
      desc.dynamicBlendConstantsEnabled = true;  // RB_BLEND_RED..ALPHA, set with each draw
    }
    target.renderTargetWriteMask = uint8_t((key.colorMask >> (i * 4)) & 0xF);
  }
  desc.depthTargetFormat = RenderFormat(key.depthFormat);
  if (desc.depthTargetFormat != RenderFormat::UNKNOWN) {
    reg::RB_DEPTHCONTROL depth;
    depth.value = key.depthControl;
    desc.depthEnabled = depth.z_enable;
    desc.depthWriteEnabled = depth.z_enable && depth.z_write_enable;
    desc.depthFunction = ConvertCompare(depth.zfunc);
    desc.depthBias = int32_t(key.depthBias);
    desc.slopeScaledDepthBias = key.slopeDepthBias;
    desc.stencilEnabled = depth.stencil_enable;
    desc.stencilFrontFace.compareFunction = ConvertCompare(depth.stencilfunc);
    desc.stencilFrontFace.failOp = ConvertStencilOp(depth.stencilfail);
    desc.stencilFrontFace.passOp = ConvertStencilOp(depth.stencilzpass);
    desc.stencilFrontFace.depthFailOp = ConvertStencilOp(depth.stencilzfail);
    if (depth.backface_enable) {
      desc.stencilBackFace.compareFunction = ConvertCompare(depth.stencilfunc_bf);
      desc.stencilBackFace.failOp = ConvertStencilOp(depth.stencilfail_bf);
      desc.stencilBackFace.passOp = ConvertStencilOp(depth.stencilzpass_bf);
      desc.stencilBackFace.depthFailOp = ConvertStencilOp(depth.stencilzfail_bf);
    } else {
      desc.stencilBackFace = desc.stencilFrontFace;
    }
    reg::RB_STENCILREFMASK stencil;
    stencil.value = key.stencilMasks;
    desc.stencilReadMask = stencil.stencilmask;
    desc.stencilWriteMask = stencil.stencilwritemask;
    desc.stencilReference = stencil.stencilref;
  }
  desc.multisampling.sampleCount = RenderSampleCounts(key.samples);
  desc.alphaToCoverageEnabled = key.alphaToCoverage != 0;
  // alphaTest 2: a cut-out shaded once per sample (cutout_msaa).
  desc.sampleShadingEnabled = key.alphaTest == 2;
  const RenderSpecConstant specs[] = {{0, key.alphaTest ? 0x2u : 0u}, {1, 1u}};
  desc.specConstants = specs;
  desc.specConstantsCount = greaterAlpha ? 2 : 1;
  static const bool statistics = std::getenv("NG2_PIPELINE_STATS") != nullptr;
  desc.captureStatistics = statistics;
  auto pipeline = g_device->createGraphicsPipeline(desc);
  if (statistics && pipeline) {
    LogPipelineStatistics(key, *pipeline);
  }
  return pipeline;
}

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
// Only the programs or vertex input layout change. Preserve the raster
// state and keep the regular path if the backend rejects a variant.
std::unique_ptr<RenderPipeline> MakeOptionalPipeline(const PipelineKey& key, RenderShader* vertex,
                                                        RenderShader* pixel, bool instance, uint32_t stride,
                                                        bool greaterAlpha = false) {
  if (!vertex || !pixel) return {};
  auto pipeline = MakePipeline(key, vertex, pixel, instance, stride, greaterAlpha);
#ifdef __SWITCH__
  if (pipeline && !static_cast<Deko3DGraphicsPipeline*>(pipeline.get())->valid) return {};
#endif
  return pipeline;
}

// Only full vertex interfaces carry the original shadow coordinates.
RenderShader* FindShadowPixel(PipelineEntry& entry, const PipelineKey& key) {
  if (!nx::ShadowPixel::eligible(key.alphaTest, key.samples, key.alphaToCoverage)) return nullptr;
  for (size_t s = 0; s < g_shadowPixels.size(); ++s) {
    if (!g_ng2Shadows[s].intactVertex && g_ng2Shadows[s].pixel == key.pixelShader && g_shadowPixels[s]) {
      entry.shadow = &g_ng2Shadows[s];
      return g_shadowPixels[s].get();
    }
  }
  return nullptr;
}

RenderShader* FindIntactShadow(const PipelineKey& key) {
  for (size_t i = 0; i < g_shadowPixels.size(); ++i) {
    const auto& program = g_ng2Shadows[i];
    if (program.intactVertex && program.intactVertex == key.vertexShader && program.pixel == key.pixelShader)
      return g_shadowPixels[i].get();
  }
  return nullptr;
}

bool UnormSource(const SharedConstants& shared, unsigned slot);

bool UseShadowPixel(const PipelineEntry& entry, [[maybe_unused]] const PipelineKey& key, const SharedConstants& shared,
                    const nx::ShadowRegisters& pixel, nx::NativeBank* bank) {
  const auto flags = shared.booleans[4];
  const bool candidate = entry.shadow->matches(flags);
  const bool mapped = entry.shadow->rows == nx::ShadowPixel::bumpRows;
  const auto accepts = [&] { return entry.shadow->accepts(pixel); };
  bool reused = false;
  const bool cacheable = bank && pixel.values && (mapped || entry.shadow->rows == 2u) &&
      (pixel.live & entry.shadow->rows) == entry.shadow->rows;
  const auto rule = nx::NativeBank::Predicates::material(mapped, entry.shadow->pixel == 0x7f43728b7abae8fcULL);
  const bool uniforms = candidate && (cacheable ? bank->predicates.get(rule, accepts, reused) : accepts());
  const bool fast = uniforms && (!mapped || UnormSource(shared, 2));
#ifdef NG2_NX_SMOKE
  if (reused && nx::CompareNative()) {
    static thread_local uint64_t checks;
    nx::Compared("material-reuse", checks, uniforms == accepts());
  }
#endif
  if (nx::perfEnabled) {
    g_pipelineStats.materialReuse += reused;
    ++g_pipelineStats.shadowDraws;
    g_pipelineStats.shadowUsed += fast;
    g_pipelineStats.shadowInputs += candidate;
    if (candidate && mapped) {
      ++g_pipelineStats.bumpTests;
      g_pipelineStats.bumpUsed += fast;
    }
  }
#ifdef NG2_NX_SMOKE
  if (nx::CompareNative()) {
    static uint64_t checks[2][2]{};
    const bool basic = (flags & 1) && !(flags & 2);
    const bool blend = key.pixelShader == 0x5e3a666b748e4ab2ULL;
    const bool standard = key.pixelShader == 0x6a0b41f22f54ebfdULL;
    const bool valid = basic && (!(blend || standard) || !(flags & 512)) &&
                       (!standard || !(flags & 1024));
    bool match = valid;
    if (valid) {
      const bool exponent = key.pixelShader == 0x7f43728b7abae8fcULL;
      const bool bump = exponent || blend || key.pixelShader == 0xc977b75fe38d1382ULL;
      uint32_t ref[13 * 4]{};
      bool copied = pixel.values && pixel.upload;
      for (unsigned row : {1u, 8u, 10u, 12u}) {
        if (!bump && row != 1) break;
        if (!copied || !(pixel.live & (1u << row))) {
          copied = false;
          break;
        }
        std::memcpy(ref + 4 * row, pixel.upload + 16 * row, 16);
        copied &= !std::memcmp(ref + 4 * row, pixel.values + 4 * row, 16);
      }
      const auto normal = [&](unsigned i) {
        const auto e = (ref[i] >> 23) & 255u;
        return e != 0 && e != 255;
      };
      match = normal(5) && ref[6] == 0x3f800000u;
      if (bump) {
        match &= (ref[35] >> 23) >= 8 && (ref[35] >> 23) < 255;
        for (unsigned i = 0; i < 3; ++i)
          match &= (exponent || normal(32 + i)) && normal(40 + i) && normal(48 + i);
      }
      static thread_local uint64_t uniformChecks[2][2]{};
      nx::Compared(bump ? (match ? "bump-uniforms" : "bump-unusual") :
                          (match ? "shadow-uniforms" : "shadow-unusual"),
                   uniformChecks[bump][match], copied && match == uniforms && bump == mapped);
      if (bump && match) {
        const auto image = shared.textureIndices[0][2];
        const auto sampler = shared.samplerIndices[2];
        match = image < g_postSource.size() && g_postSource[image] == PostSource::Unorm &&
                sampler < g_unormSampler.size() && g_unormSampler[sampler];
        static thread_local uint64_t normalChecks[2]{};
        nx::Compared(match ? "normal-map" : "normal-fallback", normalChecks[match], match == fast);
      }
    }
    const bool instance = key.vertexShader == nx::InstanceVertex::hash;
    const bool full = instance ? key.pixelShader == nx::InstanceVertex::pixel :
        entry.geometry && !entry.geometry->paired(key.pixelShader, false);
    const char* label = instance ? (fast ? "instance-shadow" : "instance-original") :
                                   (fast ? "shadow-pixel" : "shadow-original");
    nx::Compared(label, checks[instance][fast], full && candidate == valid && fast == match && entry.shadow->pixel == key.pixelShader &&
                 !key.alphaTest && key.samples == 1 && !key.alphaToCoverage);
  }
#endif
  return fast;
}

// Optional material programs are attached to listed keys only. Both
// paths preserve all pipeline state including the alpha test. A late key
// or unavailable program keeps the original pipeline.
void MakeMaterialPipeline(PipelineEntry& entry, const PipelineKey& key, RenderShader* vertex,
                          bool instanceInput = false, RenderShader* directional = nullptr,
                          RenderShader* fog = nullptr, RenderShader* zeroTail = nullptr,
                          RenderShader* linear = nullptr) {
  using M = nx::MaterialPixel;
  const bool fade = key.vertexShader == M::fade && key.pixelShader == 0x45fbd24ec456f394ULL;
  const bool quad = fade || key.vertexShader == M::post;
  const bool focus = key.vertexShader == nx::FocusPixel::vertex && key.pixelShader == nx::FocusPixel::pixel;
  const auto primitive = focus ? xenos::PrimitiveType::kRectangleList :
                         quad ? xenos::PrimitiveType::kQuadList : xenos::PrimitiveType::kTriangleStrip;
  if (!entry.base || key.primitive != uint32_t(primitive)) return;
  for (size_t i = 0; i < g_materialPixels.size(); ++i) {
    const auto& program = g_ng2Materials[i];
    if (i == M::mirror) continue;
    if (program.geometry || program.largeFilter || !g_materialPixels[i] || (!fade && key.vertexShader != program.vertex) ||
        key.pixelShader != program.pixel) continue;
    auto variant = MakePipeline(key, vertex, g_materialPixels[i].get(), instanceInput);
#ifdef __SWITCH__
    if (variant && !static_cast<Deko3DGraphicsPipeline*>(variant.get())->valid) return;
#endif
    entry.material = std::move(variant);
    if (entry.material && !instanceInput && M::specularPair(key.vertexShader, key.pixelShader) &&
        M::unormEligible(key.alphaTest, key.samples, key.alphaToCoverage) && g_unormPixels[M::stripSpec]) {
      entry.stripSpecular = MakeOptionalPipeline(key, vertex, g_unormPixels[M::stripSpec].get(), false, 0);
    }
    if (focus && entry.material && !instanceInput && !key.depthFormat &&
        key.colorFormats[0] == uint32_t(RenderFormat::R8G8B8A8_UNORM) && !key.colorFormats[1] &&
        !key.alphaTest && !key.alphaToCoverage && !key.cull && key.samples == 1 &&
        key.colorMask == 15 && key.blendControls[0] == 0x10001) {
      auto pair = key;
      pair.colorFormats[1] = pair.colorFormats[0];
      pair.blendControls[1] = pair.blendControls[0];
      pair.colorMask = 0xff;
      entry.focusMirror = MakeOptionalPipeline(pair, vertex, g_materialPixels[M::mirror].get(), false, 0);
    }
    if (entry.material && key.vertexShader == M::post &&
        (key.pixelShader == M::horizontal || key.pixelShader == M::vertical)) {
      for (size_t j = 0; j < g_materialPixels.size(); ++j) {
        const auto& other = g_ng2Materials[j];
        if (other.largeFilter && other.pixel == key.pixelShader && other.vertex == key.vertexShader) {
          entry.largeFilter = MakeOptionalPipeline(key, vertex, g_materialPixels[j].get(), false, 0);
          break;
        }
      }
    }
    if (entry.material && !instanceInput && M::exposurePair(key.vertexShader, key.pixelShader, key.alphaTest,
                                                          key.samples, key.alphaToCoverage))
      entry.exposure = MakeOptionalPipeline(key, g_tonePair[0].get(), g_tonePair[1].get(), false, 0);
    if (instanceInput && entry.material && directional)
      entry.directionalMaterials[0] = MakeOptionalPipeline(key, directional, g_materialPixels[i].get(), true, 0);
    if (instanceInput && entry.directionalMaterials[0] && fog)
      entry.directionalMaterials[1] = MakeOptionalPipeline(key, fog, g_materialPixels[i].get(), true, 0);
    if (instanceInput && entry.directionalMaterials[1] && zeroTail)
      entry.zeroTail = MakeOptionalPipeline(key, zeroTail, g_materialPixels[i].get(), true, 0);
    if (instanceInput && entry.directionalMaterials[1] && linear)
      entry.curveMaterials[0] = MakeOptionalPipeline(key, linear, g_materialPixels[i].get(), true, 0);
    return;
  }
}

// Only regular uploads with UNORM components and point or linear
// samplers bound to the exact slot can use the shorter color product.
// Indices with render-scale bits, default samplers and unresolved views
// all keep the original program.
bool UnormSource(const SharedConstants& shared, unsigned slot) {
  const auto image = shared.textureIndices[0][slot];
  const auto sampler = shared.samplerIndices[slot];
  const bool selected = image < g_postSource.size() && g_postSource[image] == PostSource::Unorm &&
                        sampler < g_unormSampler.size() && g_unormSampler[sampler];
#ifdef NG2_NX_SMOKE
  if (nx::CompareNative() && selected) {
    static thread_local uint64_t checks{};
    bool color = false, validSampler = false;
    for (const auto& [_, cached] : g_textures) {
      if (cached.host && cached.host->descriptor == image) {
        color = cached.host->view && IsUnormColor(cached.host->format);
        break;
      }
    }
    for (const auto& [_, item] : g_samplers)
      if (item.first == sampler && item.second) validSampler = true;
    nx::Compared("unorm-source", checks, color && validSampler);
  }
#endif
  return selected;
}

// The shorter Maxwell product also needs a finite base color.
// Descriptor and sampler bindings can both change between draws.
bool DetailBase(const SharedConstants& shared) {
  const bool valid = UnormSource(shared, 0);
  if (nx::perfEnabled) ++(valid ? g_pipelineStats.detailPairs : g_pipelineStats.detailFallbacks);
  return valid;
}

bool UseUnormPixel(const PipelineKey& key, const SharedConstants& shared, unsigned slot, bool shadow = false) {
  // Opaque shadow receivers use current depth before the material
  // and variance taps. They have no alpha branch in the program.
  if (slot >= 2 || key.alphaTest || key.alphaToCoverage || key.samples != 1) return false;
  const unsigned category = shadow ? 2 : slot;
  // The shadow receiver's doubled base and detail must both be finite.
  // Recheck the live image and sampler pair, including the shared UV path.
  const bool selected = UnormSource(shared, slot) && (!slot || DetailBase(shared));
  if (nx::perfEnabled) {
    ++g_pipelineStats.unormTests[category];
    g_pipelineStats.unormHits[category] += selected;
  }
#ifdef NG2_NX_SMOKE
  if (nx::CompareNative() && selected) {
    static thread_local uint64_t checks[3]{};
    const auto program = nx::MaterialPixel::unormProgram(key.pixelShader);
    nx::Compared(shadow ? "unorm-shadow" : (slot ? "unorm-detail" : "unorm-color"), checks[category],
                 nx::MaterialPixel::unormSlot(key.pixelShader) == slot &&
                 (!slot || (UnormSource(shared, 0) &&
                  (shadow || nx::MaterialPixel::dualDetail(program) || program == nx::MaterialPixel::cityDetail))) &&
                 ((program < nx::MaterialPixel::firstNormal && shadow == (program >= 2)) ||
                  ((program == nx::MaterialPixel::cityDetail || program == nx::MaterialPixel::cutoutDetail) &&
                   !shadow && slot == 1)) &&
                 !key.alphaTest && !key.alphaToCoverage && key.samples == 1);
  }
#endif
  return selected;
}

// No shadow in this material. The normal texture and the RGB texture
// must both be bounded, and the light constants can change every draw.
bool UseNormalMaterial(const PipelineKey& key, const SharedConstants& shared, unsigned slot,
                       const nx::ShadowRegisters& pixel) {
  const bool lights = nx::ShadowPixel::lightFactors(key.pixelShader, pixel);
  const bool selected = lights && UnormSource(shared, 2) && UnormSource(shared, slot);
  if (nx::perfEnabled) {
    ++g_pipelineStats.normalTests;
    g_pipelineStats.normalUsed += selected;
  }
#ifdef NG2_NX_SMOKE
  if (nx::CompareNative()) {
    static thread_local uint64_t checks[3][2]{};
    const auto ps = key.pixelShader;
    const unsigned kind = ps == 0x5e3a666b748e4ab2ULL ? 0 : ps == 0xc977b75fe38d1382ULL ? 1 : 2;
    bool copied = pixel.upload && pixel.values;
    bool valid = true;
    for (unsigned row : {8u, 10u, 12u}) {
      if (!copied || !(pixel.live & (1u << row))) {
        copied = false;
        break;
      }
      uint32_t ref[4];
      std::memcpy(ref, pixel.upload + 16 * row, 16);
      copied &= !std::memcmp(ref, pixel.values + 4 * row, 16);
      for (unsigned i = (row == 8 && kind == 2 ? 3 : 0); i < (row == 8 ? 4u : 3u); ++i) {
        const auto exp = (ref[i] >> 23) & 255u;
        valid &= exp != 0 && exp != 255;
        if (row == 8 && i == 3) valid &= exp >= 8 && !(ref[i] >> 31);
      }
    }
    constexpr const char* names[] = {"normal-detail", "normal-skin", "normal-specular"};
    nx::Compared(selected ? names[kind] : "normal-material-fallback", checks[kind][selected],
                 copied && valid == lights && (kind < 2 || ps == 0x7f43728b7abae8fcULL) &&
                 slot == unsigned(kind == 0) && !(shared.booleans[4] & 3) &&
                 !key.alphaTest && !key.alphaToCoverage && key.samples == 1);
  }
#endif
  return selected;
}

bool UseIntactMaterial([[maybe_unused]] const PipelineKey& key, const SharedConstants& shared,
                       const nx::ShadowRegisters& pixel) {
  const auto* joints = pixel.joints();
  const bool intact = nx::ShadowPixel::intact(joints);
  const bool selected = intact && UnormSource(shared, 0);
  if (nx::perfEnabled) {
    ++g_pipelineStats.jointMaterialTests;
    g_pipelineStats.jointMaterialUsed += selected;
  }
#ifdef NG2_NX_SMOKE
  if (nx::CompareNative()) {
    static thread_local uint64_t checks[2][2]{};
    uint32_t ref[4]{};
    if (pixel.upload) std::memcpy(ref, pixel.upload + 30 * 16, sizeof(ref));
    const bool unused = std::all_of(ref, ref + 4, [](uint32_t id) { return id == 0x477fff1au; });
    const bool detail = key.pixelShader == 0x3a55802bc9c3d94fULL;
    const bool pair = detail ? key.vertexShader == 0xe70e22c9b3ad0486ULL :
                      key.pixelShader == 0x5d68da19b900e295ULL && key.vertexShader == 0xd03a50e8a124940eULL;
    nx::Compared(!selected ? "joint-material-fallback" : detail ? "joint-detail" : "joint-color",
                 checks[detail][selected], joints && pixel.upload && pair && !std::memcmp(joints, ref, sizeof(ref)) &&
                 unused == intact && !(shared.booleans[4] & 3) && !key.alphaTest && key.samples == 1 &&
                 !key.alphaToCoverage);
  }
#endif
  return selected;
}

RenderPipeline* SelectMaterial(const PipelineEntry& entry, const PipelineKey& key, const SharedConstants& shared,
                               const nx::NativeBank* bank = nullptr) {
  if (entry.greater) {
    if (!nx::AlphaGreater::reference(key.pixelShader, std::bit_cast<uint32_t>(shared.alphaThreshold)))
      return entry.base.get();
    const bool use = nx::AlphaGreater::matches(shared.alphaFunc);
    if (key.pixelShader == 0xc50a636d6a7246eaULL) {
      // Identical min/mag filters over a single level make the screen
      // lookup independent of derivatives after the alpha test.
      const auto screen = shared.textureIndices[0][1] & 0xfffffu;
      const auto sampler = shared.samplerIndices[1];
      // The shader retains the guest's comparison function, including
      // EQUAL and NOT_EQUAL. No resolution or mission assumptions.
      const bool masked = screen < g_postSource.size() && g_postSource[screen] == PostSource::Screen &&
                          sampler < g_screenSampler.size() && g_screenSampler[sampler];
      // With unequal filters the screen lookup needs its original
      // derivatives. Keep that lookup before the fixed GREATER test.
      const bool fixed = !masked && use && entry.distortGreater;
      if (nx::perfEnabled) {
        ++g_pipelineStats.distortTested;
        g_pipelineStats.distortUsed += masked;
        g_pipelineStats.distortGreater += fixed;
      }
#ifdef NG2_NX_SMOKE
      if (nx::CompareNative() && fixed) {
        static uint64_t checks;
        reg::RB_DEPTHCONTROL depth;
        depth.value = key.depthControl;
        nx::Compared("distort-greater", checks, shared.alphaFunc == 4 && key.alphaTest == 1 &&
                     key.samples == 1 && !key.alphaToCoverage && depth.z_enable &&
                     !depth.z_write_enable && !depth.stencil_enable &&
                     key.depthFormat != uint32_t(RenderFormat::UNKNOWN));
      }
#endif
      if (masked) return entry.greater.get();
      return fixed ? entry.distortGreater.get() : entry.base.get();
    }
    // FogFlg changes without a pipeline key change. Decide from the
    // current draw's snapshot before the render thread takes ownership.
    const bool strip = entry.stripNoFog && nx::AlphaGreater::stripNoFog(shared.alphaFunc, shared.booleans[0]);
    if (nx::perfEnabled) {
      ++g_pipelineStats.particleTests;
      g_pipelineStats.particleGreater += use;
      g_pipelineStats.particleNoFog += strip;
      g_pipelineStats.earlyPlain += strip && entry.earlyPlain;
      if (key.pixelShader == nx::AlphaGreater::modulation) {
        ++g_pipelineStats.modulationTests;
        g_pipelineStats.modulationGreater += use;
      }
    }
#ifdef NG2_NX_SMOKE
    if (nx::CompareNative()) {
      static uint64_t checks[2]{};
      nx::Compared(use ? "particle-greater" : "particle-fallback", checks[use],
                   key.alphaTest == 1 && key.samples == 1 && !key.alphaToCoverage &&
                   nx::AlphaGreater::supports(key.pixelShader) && use == (shared.alphaFunc == 4));
      if (entry.stripNoFog) {
        if (strip && entry.earlyPlain) {
          static uint64_t earlyChecks;
          reg::RB_DEPTHCONTROL depth;
          depth.value = key.depthControl;
          nx::Compared("strip-early-plain", earlyChecks, key.depthFormat != uint32_t(RenderFormat::UNKNOWN) &&
                       depth.z_enable && !depth.z_write_enable && !depth.stencil_enable &&
                       !(shared.booleans[0] & 2u) && shared.alphaFunc == 4);
        }
        static uint64_t checked[2]{};
        nx::Compared(strip ? "strip-fog-off" : "strip-fog-dynamic", checked[strip],
                     key.vertexShader == 0x192d3813b5783765ULL && key.pixelShader == 0x8c68b792aaddd9f8ULL &&
                     key.primitive == uint32_t(xenos::PrimitiveType::kTriangleStrip) &&
                     strip == (use && (shared.booleans[0] & 2u) == 0));
      }
    }
#endif
    if (strip) {
      // The finite texture and +0 word are checked for this draw. The
      // plain strip remains available for every other image or sampler.
      if (entry.unormPlain && !shared.swappedTexcoords && UnormSource(shared, 0)) {
#ifdef NG2_NX_SMOKE
        if (nx::CompareNative()) {
          static thread_local uint64_t checks;
          nx::Compared("strip-unorm", checks, entry.earlyPlain && shared.alphaFunc == 4 &&
                       nx::AlphaGreater::stripPair(key.vertexShader, key.pixelShader) &&
                       !(shared.booleans[0] & 2u) && !shared.swappedTexcoords);
        }
#endif
        return entry.unormPlain.get();
      }
      return entry.stripNoFog.get();
    }
    return use ? entry.greater.get() : entry.base.get();
  }
  if (!entry.material) return entry.base.get();
  using M = nx::MaterialPixel;
  if (key.vertexShader == M::post) {
    // Require an exact physical descriptor, including the render scale
    // bits. The guest fetch size alone is insufficient for aliased views.
    const bool tone = key.pixelShader == M::tone;
    const auto id = shared.textureIndices[0][0];
    const auto source = id < g_postSource.size() ? g_postSource[id] : PostSource::Other;
    // The descriptor after all substitutions determines the sample
    // spacing. Neither the viewport nor the PS hash identifies it.
    const bool large = source == PostSource::LargeFilter || source == PostSource::LargeMoments;
    if (!tone && large && !entry.largeFilter) return entry.base.get();
    const bool moments = source == PostSource::Moments || source == PostSource::LargeMoments;
    const bool filter = (key.pixelShader == M::horizontal && (source == PostSource::Filter || large || moments)) ||
                        (key.pixelShader == M::vertical && moments);
    if (!nx::NativeEnabled() || !(tone || filter)) return entry.base.get();
    // Both the white point and the scale must be single-level R32
    // resolves. Use the final physical slots from this draw, including
    // any substitutions, and keep the four-tap PS for all other inputs.
    auto single = [&](unsigned slot) {
      const auto texture = shared.textureIndices[0][slot];
      const auto sampler = shared.samplerIndices[slot];
      return texture < g_postSource.size() && g_postSource[texture] == PostSource::Exposure &&
             sampler < g_exposureSampler.size() && g_exposureSampler[sampler];
    };
    const bool exposure = tone && entry.exposure && single(2) && single(3) && bank &&
                          M::bloomProduct(bank->Words(0x1780 + 15 * 16)[1], shared.swappedTexcoords);
    if (nx::perfEnabled) {
      ++(tone ? g_pipelineStats.tone : g_pipelineStats.filters);
      g_pipelineStats.exposure += exposure;
    }
#ifdef NG2_NX_SMOKE
    if (nx::CompareNative()) {
      static uint64_t checks[3]{};
      bool found = tone;
      if (filter) {
        const auto side = large ? 1024u : 512u;
        const auto* shadow = (large ? g_largeShadowDepth : g_shadowDepth).saved.source;
        if (shadow && key.pixelShader == M::horizontal && id == shadow->descriptor &&
            shadow->format == RenderFormat::D32_FLOAT_S8_UINT && shadow->width == side &&
            shadow->height == side && shadow->layout == RenderTextureLayout::SHADER_READ) found = true;
        for (const auto& [_, texture] : g_resolvedTextures) {
          if (texture && texture->descriptor == id && texture->width == side &&
              texture->height == side && texture->halfScale == 2 &&
              (key.pixelShader != M::vertical || texture->format == RenderFormat::R16G16_SNORM)) found = true;
        }
      }
      if (exposure) {
        static uint64_t paired;
        auto resolved = [&](unsigned slot) {
          for (const auto& [_, t] : g_resolvedTextures)
            if (t && t->descriptor == shared.textureIndices[0][slot] && t->width == 1 && t->height == 1 &&
                t->halfScale == 2 && t->format == RenderFormat::R32_FLOAT && t->samples == RenderSampleCount::COUNT_1)
              return true;
          return false;
        };
        nx::Compared("tone-exposure", paired, !key.alphaTest && !key.alphaToCoverage &&
                     key.samples == 1 && resolved(2) && resolved(3));
      }
      nx::Compared(tone ? "tone-map" : large ? "filter-1024" : "filter-512", checks[tone ? 2 : large],
                   found && key.primitive == uint32_t(xenos::PrimitiveType::kQuadList));
    }
#endif
    if (filter && large) return entry.largeFilter.get();
    return exposure ? entry.exposure.get() : entry.material.get();
  }
  const bool fade = key.vertexShader == M::fade && key.pixelShader == 0x45fbd24ec456f394ULL;
  // Shadowed strips have a separate pixel program. These three descriptors
  // can change without a new pipeline, including between adjacent strips.
  if (entry.stripSpecular && M::specularFlags(shared.booleans[4]) &&
      UnormSource(shared, 0) && UnormSource(shared, 1) && UnormSource(shared, 2)) {
#ifdef NG2_NX_SMOKE
    if (nx::CompareNative()) {
      static uint64_t checks;
      nx::Compared("shadow-specular-strip", checks, key.vertexShader == 0x17e9f45522919327ULL &&
                   key.pixelShader == 0x483048e829ed8aedULL && !key.alphaTest && !key.alphaToCoverage &&
                   key.samples == 1 && (shared.booleans[4] & 1) && !(shared.booleans[4] & 0x602) &&
                   key.primitive == uint32_t(xenos::PrimitiveType::kTriangleStrip));
    }
#endif
    if (nx::perfEnabled) {
      ++g_pipelineStats.materialDraws;
      ++g_pipelineStats.materialHits;
    }
    return entry.stripSpecular.get();
  }
  const bool use = nx::MaterialPixel::matches(shared.booleans[4]);
#ifdef NG2_NX_SMOKE
  if (nx::CompareNative()) {
    static uint64_t checks[2]{};
    bool pair = false;
    for (size_t i = 0; i < g_materialPixels.size(); ++i) {
      const auto& program = g_ng2Materials[i];
      pair |= !program.geometry && program.vertex == key.vertexShader && program.pixel == key.pixelShader;
    }
    if (use && !fade && key.vertexShader != nx::InstanceVertex::hash &&
        key.vertexShader != 0xe3244ed80d7d3656ULL) {
      static uint64_t stripChecks = 0;
      nx::Compared("strip-material", stripChecks, pair && (shared.booleans[4] & 3) == 0);
    }
    const bool shadow = (shared.booleans[4] & 1) != 0;
    const bool clip = (shared.booleans[4] & 2) != 0;
    nx::Compared(use ? "material" : "material-base", checks[use], (pair || fade) && entry.base &&
                 key.primitive == uint32_t(fade ? xenos::PrimitiveType::kQuadList
                                                : xenos::PrimitiveType::kTriangleStrip) && use == (!shadow && !clip));
  }
#else
  (void)key;
#endif
  if (nx::perfEnabled) {
    ++g_pipelineStats.materialDraws;
    g_pipelineStats.materialHits += use;
    g_pipelineStats.fades += fade && use;
  }
  return use ? entry.material.get() : entry.base.get();
}
#endif

// Pipelines are made on worker threads (async_pipelines): a draw whose
// pipeline isn't made yet is left out until it is, rather than the game
// waiting tens of milliseconds for the driver. Every pipeline made is kept
// in a list next to the settings (ng2-pipelines.bin), and those are made in
// the background when the game starts, before they're needed again.
struct PipelineJob {
  uint64_t hash;
  PipelineKey key;
  RenderShader* vertexShader;
  RenderShader* pixelShader;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  bool listed = false;
#endif
};
struct PipelineWorkers {
  std::mutex mutex;
  std::condition_variable wake;
  std::deque<PipelineJob> jobs;
  std::vector<std::pair<uint64_t, PipelineEntry>> made;
  std::vector<std::thread> threads;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  std::condition_variable completed;
  std::vector<PipelineKey> toSave;
  bool writing = false;
#endif
  bool stop = false;
} g_pipelineWorkers;
std::unordered_set<uint64_t> g_pendingPipelines;  // asked of the workers, not taken yet
std::unordered_set<uint64_t> g_earlyQueued;  // asked early, still in the queue (under its mutex)
std::filesystem::path g_pipelineListPath;
std::unordered_set<uint64_t> g_listedPipelines;   // in the list file
constexpr uint32_t kPipelineListMagic = 0x4E473250;  // "NG2P"
constexpr uint32_t kPipelineListVersion = 1;

void AppendPipelineKeys(const PipelineKey* keys, size_t count);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
// Keep metadata checks, fopen and SD card writes off the drawing thread.
// Coalesce the new keys at swap and let an idle compiler drain the batch.
std::vector<PipelineKey> g_framePipelines;
void PublishPipelineKeys() {
  if (g_framePipelines.empty()) return;
  auto& w = g_pipelineWorkers;
  {
    std::lock_guard lock(w.mutex);
    w.toSave.insert(w.toSave.end(), g_framePipelines.begin(), g_framePipelines.end());
    g_framePipelines.clear();
  }
  w.wake.notify_one();
}
#endif

void PipelineWorker() {
  auto& w = g_pipelineWorkers;
  for (;;) {
    PipelineJob job;
    {
      std::unique_lock lock(w.mutex);
      w.wake.wait(lock, [&] {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
        if (!w.writing && !w.toSave.empty()) return true;
#endif
        return w.stop || !w.jobs.empty();
      });
      if (w.stop) {
        return;
      }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
      if (w.jobs.empty()) {
        std::vector<PipelineKey> batch;
        batch.swap(w.toSave);
        w.writing = true;
        lock.unlock();
        AppendPipelineKeys(batch.data(), batch.size());
        lock.lock();
        w.writing = false;
        continue;
      }
#endif
      job = w.jobs.front();
      w.jobs.pop_front();
      g_earlyQueued.erase(job.hash);
    }
    PipelineEntry pipeline;
    auto* basePixel = job.pixelShader;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    reg::RB_DEPTHCONTROL test;
    test.value = job.key.depthControl;
    const bool early = job.key.samples == 1 && !job.key.alphaToCoverage && job.key.alphaTest == 1 &&
        job.key.depthFormat != uint32_t(RenderFormat::UNKNOWN) && test.z_enable &&
        !test.z_write_enable && !test.stencil_enable;
    if (early && job.pixelShader && job.key.pixelShader == 0xc50a636d6a7246eaULL && g_particles[kEarlyDistortion])
      basePixel = g_particles[kEarlyDistortion].get();
#endif
    pipeline.base = MakePipeline(job.key, job.vertexShader, basePixel);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    if (basePixel != job.pixelShader && (!pipeline.base
#ifdef __SWITCH__
        || !static_cast<Deko3DGraphicsPipeline*>(pipeline.base.get())->valid
#endif
        )) pipeline.base = MakePipeline(job.key, job.vertexShader, job.pixelShader);
#endif
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    // Attach the optional program to the same listed key. Keep the generic
    // pipeline for changes of flags, stream format and late cache misses.
    if (job.listed && pipeline.base) {
      if (early && job.key.pixelShader == 0xc50a636d6a7246eaULL) {
        pipeline.greater = MakeOptionalPipeline(job.key, job.vertexShader, g_particles[kMaskedDistortion].get(),
                                                false, 0);
        if (pipeline.greater && g_particles[kGreaterDistortion])
          pipeline.distortGreater = MakeOptionalPipeline(job.key, job.vertexShader,
                                                         g_particles[kGreaterDistortion].get(), false, 0);
        if (pipeline.distortGreater && job.key.primitive == uint32_t(xenos::PrimitiveType::kTriangleStrip) &&
            nx::AlphaGreater::distortion(job.key.vertexShader, job.key.pixelShader) && g_particles[kStreamDistortion])
          pipeline.stripStream = MakeOptionalPipeline(job.key, g_particles[kStreamDistortion].get(),
                                                      g_particles[kGreaterDistortion].get(), false, 20);
        if (pipeline.stripStream && g_particles[kBlackDistortion])
          pipeline.blackDistortion = MakeOptionalPipeline(job.key, g_particles[kStreamDistortion].get(),
                                                          g_particles[kBlackDistortion].get(), false, 20);
      } else if (nx::AlphaGreater::eligible(job.key.pixelShader, job.key.alphaTest,
                                     job.key.samples, job.key.alphaToCoverage)) {
        // These two fragment programs consume only fog opacity. The other
        // two still blend with the full interpolated fog color.
        const auto particle = nx::ParticleRows::material(job.key.vertexShader, job.key.pixelShader);
        const bool view = job.key.vertexShader == nx::ColorRegister::view;
        const bool quad = particle && !view && job.key.primitive == uint32_t(xenos::PrimitiveType::kQuadList);
        const bool strip = job.key.primitive == uint32_t(xenos::PrimitiveType::kTriangleStrip) &&
                           nx::AlphaGreater::stripPair(job.key.vertexShader, job.key.pixelShader);
        auto* vertex = job.vertexShader;
        if (quad && particle == kParticleColor && g_particles[kFadeQuad]) vertex = g_particles[kFadeQuad].get();
        if (strip && g_particles[kFadeStrip]) vertex = g_particles[kFadeStrip].get();
        // Keep the dynamic comparison for every other alpha function.
        auto* greaterPixel = job.pixelShader;
        if (early) {
          const auto id = job.key.pixelShader == nx::AlphaGreater::modulation ? kEarlyModulate :
              job.key.pixelShader == 0x8c68b792aaddd9f8ULL ? kEarlyStripFade :
              job.key.pixelShader == 0xc7f64b7edffa560eULL ? kEarlyStripTint : kParticlePrograms;
          if (id != kParticlePrograms && g_particles[id]) greaterPixel = g_particles[id].get();
        }
        const bool spec = greaterPixel == job.pixelShader;
        pipeline.greater = MakeOptionalPipeline(job.key, vertex, greaterPixel, false, 0, spec);
        if (pipeline.greater && nx::AlphaGreater::modulatePair(job.key.vertexShader, job.key.pixelShader) &&
            job.key.primitive == uint32_t(xenos::PrimitiveType::kQuadList) && job.key.depthControl == 0x700760)
          pipeline.particles = MakeOptionalPipeline(job.key, g_particles[kModulateBatch].get(),
                                                    greaterPixel, false, 0, spec);
        if (particle && pipeline.greater) {
          auto batch = view ? kParticleView : quad && particle == kParticleColor ? kFadeBatch : kParticleWorld;
          pipeline.particles = MakeOptionalPipeline(job.key, g_particles[batch].get(), g_particles[particle].get(), false, 0);
        }
        if (quad && pipeline.greater) {
          auto pixel = particle == kParticleColor ? kUnormColor : kUnormTint;
          auto instanced = particle == kParticleColor ? kBatchColor : kBatchTint;
          reg::RB_DEPTHCONTROL depth{};
          depth.value = job.key.depthControl;
          // A killed fragment must not update depth or stencil. Keep the
          // regular variants for every pipeline with such side effects.
          if (depth.z_enable && !depth.z_write_enable && !depth.stencil_enable &&
              job.key.samples == 1 && !job.key.alphaToCoverage) {
            const auto early = particle == kParticleColor ? kEarlyColor : kEarlyTint;
            const auto batch = particle == kParticleColor ? kEarlyBatchColor : kEarlyBatchTint;
            if (g_particles[early] && g_particles[batch]) { pixel = early; instanced = batch; }
          }
          auto packed = particle == kParticleColor ? kQuadColor : kQuadTint;
          auto packedBatch = particle == kParticleColor ? kQuadBatchColor : kQuadBatchTint;
          pipeline.unormParticle = MakeOptionalPipeline(job.key, g_particles[packed].get(),
                                                        g_particles[pixel].get(), false, kQuadStride);
          if (pipeline.unormParticle && pipeline.particles)
            pipeline.unormBatch = MakeOptionalPipeline(job.key, g_particles[packedBatch].get(),
                                                       g_particles[instanced].get(), false, kQuadStride);
          if (pipeline.unormBatch) {
            const auto ramp = particle == kParticleColor ? kRampColor : kRampTint;
            const auto rampBatch = particle == kParticleColor ? kRampBatchColor : kRampBatchTint;
            // The ramp VS requires FogFlg and checked distance/color
            // constants. Only those pipelines use the combined fog mask.
            // Keep the same depth-test timing as the ordinary quad.
            if (particle == kParticleTint) {
              const auto single = pixel == kEarlyTint ? kFogEarlyTint : kFogTint;
              const auto batch = instanced == kEarlyBatchTint ? kFogEarlyBatchTint : kFogBatchTint;
              if (g_particles[single] && g_particles[batch]) { pixel = single; instanced = batch; }
            }
            pipeline.rampQuad = MakeOptionalPipeline(job.key, g_particles[ramp].get(),
                                                     g_particles[pixel].get(), false, kQuadStride);
            if (pipeline.rampQuad)
              pipeline.rampBatch = MakeOptionalPipeline(job.key, g_particles[rampBatch].get(),
                                                        g_particles[instanced].get(), false, kQuadStride);
            if (particle == kParticleTint && pipeline.rampBatch) {
              pipeline.coloredQuad = MakeOptionalPipeline(job.key, g_particles[kColoredTint].get(),
                                                          g_particles[pixel].get(), false, kQuadStride);
              if (pipeline.coloredQuad)
                pipeline.coloredBatch = MakeOptionalPipeline(job.key, g_particles[kColoredBatchTint].get(),
                                                             g_particles[instanced].get(), false, kQuadStride);
            }
            const auto dual = particle == kParticleColor ? kPairedFade : kPairedTint;
            if (g_particles[dual] &&
                !depth.stencil_enable && !depth.z_write_enable && job.key.samples == 1 && !job.key.alphaToCoverage) {
              pipeline.pairedBatch = MakeOptionalPipeline(job.key, g_particles[packedBatch].get(),
                                                          g_particles[dual].get(), false, kQuadStride);
              const auto fogDual = dual == kPairedTint && g_particles[kFogPairedTint] ? kFogPairedTint : dual;
              if (pipeline.rampBatch)
                pipeline.pairedRamp = MakeOptionalPipeline(job.key, g_particles[rampBatch].get(),
                                                           g_particles[fogDual].get(), false, kQuadStride);
              if (pipeline.coloredBatch && pipeline.pairedBatch)
                pipeline.pairedColored = MakeOptionalPipeline(job.key, g_particles[kColoredBatchTint].get(),
                                                              g_particles[fogDual].get(), false, kQuadStride);
            }
          }
        }
        // Both the guest fetch and packed stream use the two-varying
        // interface when fog is off. Early tests require read-only depth.
        auto* plainPixel = g_particles[kStripNoFogPixel].get();
        if (strip && pipeline.greater) {
          auto plain = [&](RenderShader* pixel) {
            return MakeOptionalPipeline(job.key, g_particles[kStripNoFogVertex].get(), pixel, false, 0);
          };
          if (early && g_particles[kEarlyPlain]) {
            pipeline.stripNoFog = plain(g_particles[kEarlyPlain].get());
            if (pipeline.stripNoFog) {
              plainPixel = g_particles[kEarlyPlain].get();
              pipeline.earlyPlain = true;
              if (g_particles[kUnormPlain]) pipeline.unormPlain = plain(g_particles[kUnormPlain].get());
            }
          }
          if (!pipeline.stripNoFog) pipeline.stripNoFog = plain(plainPixel);
        }
        const bool litStrip = nx::AlphaGreater::litStrip(job.key.vertexShader, job.key.pixelShader);
        if (pipeline.greater && job.key.primitive == uint32_t(xenos::PrimitiveType::kTriangleStrip) &&
            (strip || litStrip || nx::AlphaGreater::stripTint(job.key.vertexShader, job.key.pixelShader))) {
          auto stream = strip ? kStreamFade : (litStrip ? kStreamLit : kStreamTint);
          pipeline.stripStream = MakeOptionalPipeline(job.key, g_particles[stream].get(),
                                                      greaterPixel, false, 20, spec);
          if (litStrip && pipeline.stripStream)
            pipeline.stripLights = MakeOptionalPipeline(job.key, g_particles[kStreamLights].get(),
                                                        greaterPixel, false, 20, spec);
          if (pipeline.stripStream && (!litStrip || pipeline.stripLights)) {
            const auto ramp = strip ? kRampStripFade : litStrip ? kRampStripLights : kRampStripTint;
            pipeline.rampStrip = MakeOptionalPipeline(job.key, g_particles[ramp].get(), greaterPixel, false, 20, spec);
            if (!strip && pipeline.rampStrip) {
              const auto colored = litStrip ? kColoredStripLights : kColoredStripTint;
              pipeline.coloredStrip = MakeOptionalPipeline(job.key, g_particles[colored].get(), greaterPixel, false, 20, spec);
              if (pipeline.coloredStrip && early && greaterPixel == g_particles[kEarlyStripTint].get() &&
                  g_particles[kUnormStripTint]) {
                pipeline.unormColoredStrip = MakeOptionalPipeline(job.key, g_particles[colored].get(),
                                                                  g_particles[kUnormStripTint].get(), false, 20);
                if (pipeline.unormColoredStrip && g_particles[kPositiveTint])
                  pipeline.positiveTint = MakeOptionalPipeline(job.key, g_particles[colored].get(),
                                                                g_particles[kPositiveTint].get(), false, 20);
              }
            }
          }
          if (pipeline.stripNoFog)
            pipeline.stripPlainStream = MakeOptionalPipeline(job.key, g_particles[kStreamPlain].get(),
                                                             plainPixel, false, 20);
          if (pipeline.unormPlain && pipeline.stripPlainStream)
            pipeline.unormPlainStream = MakeOptionalPipeline(job.key, g_particles[kStreamPlain].get(),
                                                            g_particles[kUnormPlain].get(), false, 20);
          if (pipeline.unormPlainStream && g_particles[kPositivePlain])
            pipeline.positivePlain = MakeOptionalPipeline(job.key, g_particles[kStreamPlain].get(),
                                                          g_particles[kPositivePlain].get(), false, 20);
        }
      } else {
        MakeMaterialPipeline(pipeline, job.key, job.vertexShader);
      }
    }
    // Rectangles keep the full vertex interface for their geometry shader.
    if (job.listed && pipeline.base && job.key.primitive == uint32_t(xenos::PrimitiveType::kTriangleStrip)) {
      for (size_t i = 0; i < g_geometryVertices.size(); ++i) {
        const auto& profile = g_ng2Geometry[i];
        if (!profile.accepts(job.key.vertexShader, job.key.pixelShader)) continue;
        RenderShader* material = nullptr;
        for (size_t m = 0; m < g_materialPixels.size(); ++m) {
          if (g_ng2Materials[m].usesMesh(job.key.vertexShader, job.key.pixelShader)) {
            material = g_materialPixels[m].get();
            break;
          }
        }
        RenderShader* shadow = material && !profile.paired(job.key.pixelShader, false)
                                   ? FindShadowPixel(pipeline, job.key) : nullptr;
        RenderShader* intact = shadow && profile.skinned ? FindIntactShadow(job.key) : nullptr;
        for (size_t j = 0; j < pipeline.specialized.size(); ++j) {
          const auto& vs = g_geometryVertices[i][j];
          if (!vs) continue;
          // Only consumers checked against both alpha modes can omit
          // TEXCOORD7. A shadowed or alternate PS can still need it.
          const auto& paired = g_geometryVertices[i][j + nx::GeometryVertex::pairedOffset];
          auto vertex = [&](bool fast) {
            return paired && profile.paired(job.key.pixelShader, fast) ? paired.get() : vs.get();
          };
          auto variant = MakePipeline(job.key, vertex(false), job.pixelShader, false, profile.stride);
#ifdef __SWITCH__
          if (variant && !static_cast<Deko3DGraphicsPipeline*>(variant.get())->valid) continue;
#endif
          if (variant) {
            pipeline.geometry = &profile;
            pipeline.specialized[j] = std::move(variant);
            if (nx::StaticBounds::rigid(job.key.vertexShader, job.key.pixelShader, 0x1eau) &&
                !profile.paired(job.key.pixelShader, false)) {
              auto* native = g_geometryVertices[i][j + nx::GeometryVertex::rigidOffset].get();
              if (native) pipeline.rigidMeshes[j] = MakeOptionalPipeline(job.key, native, job.pixelShader, false, 32);
            }
            if (material) {
              auto fast = MakePipeline(job.key, vertex(true), material, false, profile.stride);
#ifdef __SWITCH__
              if (fast && !static_cast<Deko3DGraphicsPipeline*>(fast.get())->valid) continue;
#endif
              pipeline.geometryMaterials[j] = std::move(fast);
            }
            // Keep the full interpolant set for the corresponding shadowed
            // fragment. The light-register check is independent of shadow use.
            auto light = [&](bool fast, RenderShader* pixel, bool fog = false) {
              const bool paired = profile.paired(job.key.pixelShader, fast);
              using G = nx::GeometryVertex;
              const auto offset = fog ? (paired ? G::fogOffset : G::fogFullOffset) :
                                        (paired ? G::directionalOffset : G::directionalFullOffset);
              return MakeOptionalPipeline(job.key, g_geometryVertices[i][j + offset].get(),
                                          pixel, false, profile.stride);
            };
            pipeline.directional[j] = light(false, job.pixelShader);
            // This depth-only TU3 pair uses its pixel shader solely to
            // cut missing joints. Keep the original key so the 28-byte
            // skin input, depth bias and stencil state stay unchanged.
            if (j == 0 && pipeline.directional[0] && job.key.vertexShader == nx::GeometryVertex::depth &&
                nx::ShadowPixel::caster(job.key.pixelShader, job.key.colorMask,
                    job.key.colorFormats[0] == uint32_t(RenderFormat::UNKNOWN) &&
                    job.key.depthFormat == uint32_t(RenderFormat::D32_FLOAT_S8_UINT),
                    job.key.alphaTest, job.key.samples, job.key.alphaToCoverage)) {
              auto* caster = g_geometryVertices[i][nx::GeometryVertex::directionalFullOffset].get();
              if (caster) pipeline.intactCaster = MakePipeline(job.key, caster, nullptr, false, profile.stride);
#ifdef __SWITCH__
              if (pipeline.intactCaster && !static_cast<Deko3DGraphicsPipeline*>(pipeline.intactCaster.get())->valid)
                pipeline.intactCaster.reset();
#endif
            }
            if (shadow && pipeline.directional[j]) pipeline.shadows[j] = light(false, shadow);
            if (pipeline.geometryMaterials[j]) pipeline.directionalMaterials[j] = light(true, material);
            if (pipeline.directional[j] || profile.vertex == nx::GeometryVertex::dualUV)
              pipeline.fog[j] = light(false, job.pixelShader, true);
            if (!j && profile.vertex == nx::GeometryVertex::dualUV && pipeline.fog[j]) {
              const auto slot = nx::GeometryVertex::projectedOffset(profile.paired(job.key.pixelShader, false));
              pipeline.projectedColor = MakeOptionalPipeline(job.key, g_geometryVertices[i][slot].get(),
                                                            job.pixelShader, false, profile.stride);
              if (pipeline.projectedColor) {
                const auto mid = nx::GeometryVertex::middleOffset(slot);
                pipeline.middleColor = MakeOptionalPipeline(job.key, g_geometryVertices[i][mid].get(),
                                                           job.pixelShader, false, profile.stride);
              }
            }
            if (pipeline.shadows[j]) pipeline.fogShadows[j] = light(false, shadow, true);
            if (intact && pipeline.shadows[j]) {
              pipeline.intactShadows[j] = light(false, intact);
              if (pipeline.intactShadows[j] && pipeline.fogShadows[j])
                pipeline.intactFogShadows[j] = light(false, intact, true);
            }
            if (pipeline.directionalMaterials[j]) pipeline.fogMaterials[j] = light(true, material, true);
            auto curve = [&](bool fast, RenderShader* pixel) {
              using G = nx::GeometryVertex;
              const auto offset = profile.paired(job.key.pixelShader, fast) ? G::curveOffset : G::curveFullOffset;
              return MakeOptionalPipeline(job.key, g_geometryVertices[i][j + offset].get(),
                                          pixel, false, profile.stride);
            };
            if (pipeline.fog[j]) pipeline.curve[j] = curve(false, job.pixelShader);
            if (pipeline.fogMaterials[j]) pipeline.curveMaterials[j] = curve(true, material);
            if (pipeline.fogShadows[j]) pipeline.curveShadows[j] = curve(false, shadow);
            if (pipeline.intactFogShadows[j]) pipeline.curveIntact[j] = curve(false, intact);
            const auto rgb = nx::MaterialPixel::unormProgram(job.key.pixelShader);
            const bool plain = nx::MaterialPixel::unormEligible(job.key.alphaTest, job.key.samples,
                                                               job.key.alphaToCoverage);
            if (plain && !j && rgb == 0 && profile.colorMask && pipeline.geometryMaterials[j])
              pipeline.unormColor = MakeOptionalPipeline(job.key, vertex(true), g_unormPixels[0].get(),
                                                         false, profile.stride);
            const bool dual = !j && profile.vertex == nx::GeometryVertex::dualUV && nx::MaterialPixel::dualDetail(rgb);
            const bool detail = plain && (rgb == 1 || rgb == nx::MaterialPixel::cityDetail || dual) &&
                                profile.paired(job.key.pixelShader, false);
            const bool shaded = plain && shadow && rgb >= 2 && rgb < nx::MaterialPixel::firstNormal;
            const bool joints = plain && material && profile.skinned && profile.paired(job.key.pixelShader, true) &&
                                nx::MaterialPixel::jointPair(job.key.vertexShader, job.key.pixelShader);
            const bool mapped = joints || (plain && material && nx::MaterialPixel::normalProgram(rgb));
            auto* color = detail || shaded || mapped ? g_unormPixels[rgb].get() : nullptr;
            if (profile.skinned && (shadow || (mapped && color))) {
              if (!pipeline.skinPixels) pipeline.skinPixels = std::make_unique<PipelineEntry::SkinPixels>();
              auto& pixels = *pipeline.skinPixels;
              auto pair = [&](bool fast, RenderShader* ps) {
                return MakeOptionalPipeline(job.key, vertex(fast), ps, false, profile.stride);
              };
              if (shadow) pixels.shadow[j] = pair(false, shadow);
              if (intact && pixels.shadow[j]) pixels.shadowIntact[j] = pair(false, intact);
              if (!j && pixels.shadow[0] && !profile.paired(job.key.pixelShader, false)) {
                auto* plane = g_geometryVertices[i][nx::GeometryVertex::planarOffset].get();
                if (plane) {
                  pixels.planar = MakeOptionalPipeline(job.key, plane, shadow, false, profile.stride);
                  if (pixels.planar && pixels.shadowIntact[0])
                    pixels.planarIntact = MakeOptionalPipeline(job.key, plane, intact, false, profile.stride);
                }
              }
              // Full lighting: the detail material uses 16 GPRs, while
              // its optional UNORM replacement needs 19 on Maxwell.
              if (mapped && color && pipeline.geometryMaterials[j] && job.key.pixelShader != 0x3a55802bc9c3d94fULL &&
                  profile.paired(job.key.pixelShader, true)) {
                pixels.material[j] = pair(true, color);
                const auto id = nx::MaterialPixel::intactNormal(job.key.vertexShader, job.key.pixelShader);
                if (!joints && pixels.material[j] && id < g_unormPixels.size() && g_unormPixels[id])
                  pixels.normalIntact[j] = pair(true, g_unormPixels[id].get());
              }
            }
            if (color) {
              if (detail && rgb == nx::MaterialPixel::cityDetail && !profile.skinned)
                pipeline.unormMesh[j] = MakeOptionalPipeline(job.key, vertex(false), color, false, profile.stride);
              pipeline.unormSlot = nx::MaterialPixel::unormSlot(job.key.pixelShader);
              using Path = PipelineEntry::ColorPath;
              pipeline.colorPath = shaded ? Path::Shadow : joints ? Path::Intact : mapped ? Path::Normal : Path::Detail;
              if (mapped ? pipeline.fogMaterials[j] : shaded ? pipeline.fogShadows[j] : pipeline.fog[j])
                pipeline.unormFog[j] = light(mapped, color, true);
              if (dual && pipeline.projectedColor) {
                // Bind the same vertex variant. Preserving the cutout's
                // live comparison excludes forced early depth tests.
                using G = nx::GeometryVertex;
                constexpr auto slot = G::projectedOffset(true);
                pipeline.unormProjected = MakeOptionalPipeline(job.key, g_geometryVertices[i][slot].get(),
                                                              color, false, profile.stride);
                if (pipeline.middleColor)
                  pipeline.unormMiddle = MakeOptionalPipeline(job.key, g_geometryVertices[i][G::middleOffset(slot)].get(),
                                                             color, false, profile.stride);
              }
              if (mapped ? pipeline.curveMaterials[j] : shaded ? pipeline.curveShadows[j] : pipeline.curve[j])
                pipeline.unormCurve[j] = curve(mapped, color);
              if (pipeline.colorPath == Path::Normal && profile.skinned && profile.paired(job.key.pixelShader, true)) {
                const auto id = nx::MaterialPixel::intactNormal(job.key.vertexShader, job.key.pixelShader);
                if (id < g_unormPixels.size() && g_unormPixels[id]) {
                  if (!pipeline.intactNormals)
                    pipeline.intactNormals = std::make_unique<PipelineEntry::IntactNormals>();
                  auto* uncut = g_unormPixels[id].get();
                  if (pipeline.unormFog[j]) pipeline.intactNormals->fog[j] = light(true, uncut, true);
                  if (pipeline.unormCurve[j]) pipeline.intactNormals->curve[j] = curve(true, uncut);
                }
              }
            }
            if (j == 0) {
              // Reuse the exact PS and vertex layout of each fog pipeline.
              // An absent program or failed compile keeps that pipeline.
              using G = nx::GeometryVertex;
              for (unsigned k = 0; k < G::pointCount; ++k) {
                auto point = [&](bool fast, RenderShader* pixel) {
                  const auto slot = G::pointOffset(profile.paired(job.key.pixelShader, fast), k);
                  return MakeOptionalPipeline(job.key, g_geometryVertices[i][slot].get(),
                                              pixel, false, profile.stride);
                };
                if (pipeline.fog[j]) pipeline.pointBase[k] = point(false, job.pixelShader);
                if (pipeline.fogMaterials[j]) pipeline.pointMaterials[k] = point(true, material);
                if (pipeline.fogShadows[j]) pipeline.pointShadows[k] = point(false, shadow);
                if (pipeline.intactFogShadows[j]) pipeline.pointIntact[k] = point(false, intact);
                if (color && (mapped ? pipeline.pointMaterials[k] : shaded ? pipeline.pointShadows[k] : pipeline.pointBase[k]))
                  pipeline.unormPoints[k] = point(mapped, color);
              }
            }
            using G = nx::GeometryVertex;
            if (profile.programs[G::viewOffset(true, true) + j].size) {
              if (!pipeline.views) pipeline.views = std::make_unique<PipelineEntry::ViewPrograms>();
              auto addView = [&](unsigned path, bool fast, RenderShader* ps,
                                 const auto& points, const auto& curves) {
                auto make = [&](RenderPipeline* base, bool linear) {
                  if (!base || !ps) return;
                  const auto slot = G::viewOffset(profile.paired(job.key.pixelShader, fast), linear);
                  auto* vertex = g_geometryVertices[i][slot + (linear ? j : 0)].get();
                  auto bounded = MakeOptionalPipeline(job.key, vertex, ps, false, profile.stride);
                  if (!bounded) return;
                  auto& option = (*pipeline.views)[linear ? j + 1 : 0][path];
                  option.original = base;
                  option.bounded = std::move(bounded);
                  // The material has folded out the shadow branch. The
                  // UNORM pair retains the current shadow/texture checks.
                  if (plain && profile.vertex == nx::BoundedView::detail && (path == 1 || path == 3)) {
                    const auto uv = G::uvOffset(profile.paired(job.key.pixelShader, fast), linear);
                    auto* compact = g_geometryVertices[i][uv + (linear ? j : 0)].get();
                    for (bool sample : {false, true}) {
                      const auto index = nx::MaterialPixel::sharedDetail(job.key.pixelShader, path == 1, sample);
                      if (index >= g_unormPixels.size()) continue;
                      auto* fragment = g_unormPixels[index].get();
                      auto& pair = sample ? option.sharedDetail : option.sharedUV;
                      pair = MakeOptionalPipeline(job.key, compact, fragment, false, profile.stride);
                      if (pair) {
                        const auto mid = G::middleOffset(uv) + (linear ? j : 0);
                        (sample ? option.middleDetail : option.middleUV) =
                            MakeOptionalPipeline(job.key, g_geometryVertices[i][mid].get(), fragment, false, profile.stride);
                        const auto gray = G::grayOffset(uv) + (linear ? j : 0);
                        (sample ? option.grayDetail : option.grayUV) =
                            MakeOptionalPipeline(job.key, g_geometryVertices[i][gray].get(), fragment, false, profile.stride);
                        const auto native = G::nativeOffset(uv) + (linear ? j : 0);
                        (sample ? option.nativeDetail : option.nativeUV) = MakeOptionalPipeline(
                            job.key, g_geometryVertices[i][native].get(), fragment, false, nx::StaticUV::stride);
                      }
                    }
                  }
                };
                if (!j) make(points[0].get(), false);
                make(curves[j].get(), true);
              };
              addView(0, false, job.pixelShader, pipeline.pointBase, pipeline.curve);
              addView(1, true, material, pipeline.pointMaterials, pipeline.curveMaterials);
              addView(2, false, shadow, pipeline.pointShadows, pipeline.curveShadows);
              addView(3, mapped, color, pipeline.unormPoints, pipeline.unormCurve);
            }
          }
        }
        break;
      }
      for (size_t i = 0; i < g_lightingVertices.size(); ++i) {
        const auto& profile = g_ng2Lighting[i];
        if (!profile.accepts(job.key.vertexShader, job.key.pixelShader)) continue;
        for (size_t j = 0; j < pipeline.lighting.size(); ++j) {
          if (!g_lightingVertices[i][j]) continue;
          auto variant = MakePipeline(job.key, g_lightingVertices[i][j].get(), job.pixelShader);
#ifdef __SWITCH__
          if (variant && !static_cast<Deko3DGraphicsPipeline*>(variant.get())->valid) continue;
#endif
          if (variant) {
            pipeline.profile = &profile;
            pipeline.lighting[j] = std::move(variant);
          }
        }
        break;
      }
    }
#endif
    std::lock_guard lock(w.mutex);
    w.made.emplace_back(job.hash, std::move(pipeline));
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    if (w.jobs.empty()) w.completed.notify_one();
#endif
  }
}

void StartPipelineWorkers() {
  uint32_t count = std::clamp(std::thread::hardware_concurrency() / 2, 1u, 4u);
  for (uint32_t i = 0; i < count; i++) {
    g_pipelineWorkers.threads.emplace_back(PipelineWorker);
  }
}

void StopPipelineWorkers() {
  auto& w = g_pipelineWorkers;
  {
    std::lock_guard lock(w.mutex);
    w.stop = true;
    w.jobs.clear();
    g_earlyQueued.clear();
  }
  w.wake.notify_all();
  for (auto& thread : w.threads) {
    thread.join();
  }
  w.threads.clear();
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  // All writers have joined. Include partial batches at shutdown.
  if (!w.toSave.empty()) AppendPipelineKeys(w.toSave.data(), w.toSave.size());
  if (!g_framePipelines.empty()) AppendPipelineKeys(g_framePipelines.data(), g_framePipelines.size());
  w.toSave.clear();
  g_framePipelines.clear();
#endif
  w.made.clear();
  w.stop = false;
  g_pendingPipelines.clear();
}

// A draw's pipeline goes first; the listed ones (early) wait their turn.
void AskForPipeline(uint64_t hash, const PipelineKey& key, RenderShader* vertexShader,
                    RenderShader* pixelShader, bool early = false) {
  if (!g_pendingPipelines.insert(hash).second) {
    if (!early) {
      // Asked for early (the list, the seed) and still waiting: a draw needs it now.
      std::lock_guard lock(g_pipelineWorkers.mutex);
      if (!g_earlyQueued.erase(hash)) {
        return;  // already made, being made, or already moved up
      }
      auto& jobs = g_pipelineWorkers.jobs;
      auto it = std::find_if(jobs.begin(), jobs.end(),
                             [&](const PipelineJob& job) { return job.hash == hash; });
      if (it != jobs.end() && it != jobs.begin()) {
        PipelineJob job = *it;
        jobs.erase(it);
        jobs.push_front(job);
      }
    }
    return;
  }
  {
    std::lock_guard lock(g_pipelineWorkers.mutex);
    PipelineJob job{hash, key, vertexShader, pixelShader};
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    job.listed = early;
#endif
    if (early) {
      g_earlyQueued.insert(hash);
      g_pipelineWorkers.jobs.push_back(job);
    } else {
      g_pipelineWorkers.jobs.push_front(job);
    }
  }
  g_pipelineWorkers.wake.notify_one();
}

void TakeMadePipelines() {
  std::vector<std::pair<uint64_t, PipelineEntry>> made;
  {
    std::lock_guard lock(g_pipelineWorkers.mutex);
    made.swap(g_pipelineWorkers.made);
  }
  for (auto& [hash, pipeline] : made) {
    g_pendingPipelines.erase(hash);
    // Kept only if none was made meanwhile (async_pipelines turned off):
    // that one may already be in a recorded command list.
    if (pipeline.base) {
      g_pipelines.try_emplace(hash, std::move(pipeline));
    }
  }
}

// fopen by a path, which on Windows may hold any character (path::string()
// there is the ANSI code page, and throws for a name it can't hold).
FILE* OpenFile(const std::filesystem::path& path, const char* mode) {
#if defined(_WIN32)
  std::wstring wide(mode, mode + std::strlen(mode));
  return _wfopen(path.c_str(), wide.c_str());
#else
  return std::fopen(path.c_str(), mode);
#endif
}

// A new pipeline into the list file (not the debug shader's).
void ListPipeline(uint64_t hash, const PipelineKey& key) {
  if (g_pipelineListPath.empty() || key.pixelShader == 0 ||
      !g_listedPipelines.insert(hash).second) {
    return;
  }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  g_framePipelines.push_back(key);
#else
  AppendPipelineKeys(&key, 1);
#endif
}

void AppendPipelineKeys(const PipelineKey* keys, size_t count) {
  std::error_code ec;  // (none of these throw: a list it can't use is just not used)
  bool fresh = !std::filesystem::exists(g_pipelineListPath, ec);
  if (FILE* f = OpenFile(g_pipelineListPath, "ab")) {
    if (fresh) {
      uint32_t header[3] = {kPipelineListMagic, kPipelineListVersion, uint32_t(sizeof(PipelineKey))};
      std::fwrite(header, sizeof(header), 1, f);
    }
    std::fwrite(keys, sizeof(PipelineKey), count, f);
    std::fclose(f);
  }
}

RenderShader* HostShader(const ShaderCacheEntry* entry);

// cutout_msaa for a pixel shader, where the GPU can shade per sample. Not
// the shaders drawn with their barycentric variant (NVIDIA): its Windows
// driver crashed building one per sample (#149).
bool CutoutMsaa(const ShaderCacheEntry* ps) {
  static const bool on = REXCVAR_GET(cutout_msaa) && g_device->getCapabilities().sampleRateShading;
  return on && !UsesBarycentricVariant(ps);
}

// Both list formats use exactly the same sample count conversion and
// duplicate detection. A reader supplies one complete key at a time.
template <typename Read>
uint32_t QueueListedPipelines(bool seed, Read read) {
  uint32_t antialiasing = AntialiasingSetting();
  PipelineKey key;
  uint32_t asked = 0;
  while (read(key)) {
    if (seed) {
      // Recorded at 2x antialiasing and render scale 1: a game 2x target had 2 samples, a 4x
      // one 4 (SampleCount), and the slope bias grows with the scale (PolygonOffset).
      if (key.samples > 1) {
        key.samples = antialiasing < 2 ? 1 : std::max(antialiasing, key.samples);
      }
      key.slopeDepthBias *= ScaleOf(g_resolutionScale);
    }
    const ShaderCacheEntry* vs = FindShaderCacheEntry(key.vertexShader);
    const ShaderCacheEntry* ps =
        key.pixelShader == 1 ? nullptr : FindShaderCacheEntry(key.pixelShader);
    // A per-sample one recorded while it was on, built plain when it's off.
    if (key.alphaTest == 2 && !CutoutMsaa(ps)) {
      key.alphaTest = 1;
    }
    // Multisampled alpha tests recorded before cutout_msaa (the seed, older lists) or with it
    // off: their per-sample twin too, the reference (only known at the draw) deciding which
    // is used.
    bool twin = key.alphaTest == 1 && !key.alphaToCoverage && key.samples > 1 &&
                key.pixelShader != 1 && CutoutMsaa(ps);
    for (int pass = 0; pass < (twin ? 2 : 1); pass++) {
      if (pass == 1) {
        key.alphaTest = 2;
      }
      uint64_t hash = XXH3_64bits(&key, sizeof(key));
      if (!g_listedPipelines.insert(hash).second) {
        continue;
      }
      RenderShader* vertexShader = vs ? HostShader(vs) : nullptr;
      RenderShader* pixelShader = ps ? HostShader(ps) : nullptr;
      if (!vertexShader || (key.pixelShader != 1 && !pixelShader)) {
        break;
      }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
      // Only warm variants for known states. A mid-frame cache miss keeps
      // the generic synchronous creation path.
      if (key.vertexShader == nx::InstanceVertex::hash &&
          nx::InstanceVertex::compatible(key.pixelShader,
                                        key.primitive == uint32_t(xenos::PrimitiveType::kTriangleStrip))) {
        auto& pipelines = g_instancePipelines[hash];
        for (size_t i = 0; i < pipelines.size(); ++i) {
          if (!g_instanceVertices[i]) continue;
          auto variant = MakePipeline(key, g_instanceVertices[i].get(), pixelShader, true);
#ifdef __SWITCH__
          if (variant && !static_cast<Deko3DGraphicsPipeline*>(variant.get())->valid) continue;
#endif
          if (variant) {
            pipelines[i].base = std::move(variant);
            // Keep the complete vertex interface for the original pixel
            // program. It may consume shadow coordinates or apply clipping.
            auto* full = g_directionalFullInstanceVertices[i].get();
            pipelines[i].directional[0] = MakeOptionalPipeline(key, full, pixelShader, true, 0);
            if (pipelines[i].directional[0]) {
              auto* shadow = FindShadowPixel(pipelines[i], key);
              pipelines[i].shadows[0] = MakeOptionalPipeline(key, full, shadow, true, 0);
              // The two slots on an instance entry select the regular
              // and guarded fog variants with the same pixel shader.
              auto* fog = g_fogFullInstanceVertices[i].get();
              pipelines[i].directional[1] = MakeOptionalPipeline(key, fog, pixelShader, true, 0);
              if (pipelines[i].shadows[0])
                pipelines[i].shadows[1] = MakeOptionalPipeline(key, fog, shadow, true, 0);
              // Instance entries use slot zero of curve for the same
              // interface with the complete point attenuation polynomial.
              auto* linear = g_linearFullVertices[i].get();
              if (linear && pipelines[i].directional[1])
                pipelines[i].curve[0] = MakeOptionalPipeline(key, linear, pixelShader, true, 0);
              if (linear && pipelines[i].shadows[1])
                pipelines[i].curveShadows[0] = MakeOptionalPipeline(key, linear, shadow, true, 0);
              if (pipelines[i].shadows[1] && g_zeroTailFullVertices[i])
                pipelines[i].zeroShadowTail = MakeOptionalPipeline(key, g_zeroTailFullVertices[i].get(),
                                                                   shadow, true, 0);
              // Instance entries are keyed separately by light count.
              // Match the exact full VS chosen by the shadow path.
              constexpr auto rgb = nx::MaterialPixel::unormProgram(nx::InstanceVertex::pixel);
              static_assert(rgb < nx::MaterialPixel::unormCount &&
                            nx::MaterialPixel::unormSlot(nx::InstanceVertex::pixel) == 0);
              auto* tex = g_unormPixels[rgb].get();
              if (tex && pipelines[i].shadows[1] && key.pixelShader == nx::InstanceVertex::pixel) {
                pipelines[i].unormFog[0] = MakeOptionalPipeline(key, fog, tex, true, 0);
                if (pipelines[i].curveShadows[0])
                  pipelines[i].unormCurve[0] = MakeOptionalPipeline(key, linear, tex, true, 0);
                if (pipelines[i].zeroShadowTail)
                  pipelines[i].unormPoints[0] = MakeOptionalPipeline(key, g_zeroTailFullVertices[i].get(),
                                                                   tex, true, 0);
              }
            }
            const auto& paired = g_pairedInstanceVertices[i];
            MakeMaterialPipeline(pipelines[i], key, paired ? paired.get() : g_instanceVertices[i].get(), true,
                                 g_directionalInstanceVertices[i].get(), g_fogInstanceVertices[i].get(),
                                 g_zeroTailVertices[i].get(), g_linearVertices[i].get());
          }
        }
      }
#endif
      AskForPipeline(hash, key, vertexShader, pixelShader, true);
      asked++;
    }
  }
  return asked;
}

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
// The packaged list was produced by the desktop plume fork. The deko3d
// fork adds two formats in the middle of RenderFormat. Translate only the
// packaged keys, never the player's device-native cache.
constexpr uint32_t NativeSeedFormat(uint32_t desktop) {
  switch (desktop) {
    case 0: return uint32_t(RenderFormat::UNKNOWN);
    case 10: return uint32_t(RenderFormat::R16G16B16A16_FLOAT);
    case 20: return uint32_t(RenderFormat::R8G8B8A8_UNORM);
    case 29: return uint32_t(RenderFormat::R16G16_SNORM);
    case 33: return uint32_t(RenderFormat::D32_FLOAT_S8_UINT);
    case 34: return uint32_t(RenderFormat::R32_FLOAT);
    default: return UINT32_MAX;
  }
}
static_assert(NativeSeedFormat(0) == 0 && NativeSeedFormat(10) == 10);
#ifdef __SWITCH__
static_assert(NativeSeedFormat(20) == 22 && NativeSeedFormat(29) == 31 &&
              NativeSeedFormat(33) == 35 && NativeSeedFormat(34) == 36);
#else
static_assert(NativeSeedFormat(20) == 20 && NativeSeedFormat(29) == 29 &&
              NativeSeedFormat(33) == 33 && NativeSeedFormat(34) == 34);
#endif

uint32_t QueueEmbeddedSeed() {
  uint32_t header[3];
  if (kNxPipelineSeedSize < sizeof(header) ||
      (kNxPipelineSeedSize - sizeof(header)) % sizeof(PipelineKey)) return 0;
  std::memcpy(header, kNxPipelineSeed, sizeof(header));
  if (header[0] != kPipelineListMagic || header[1] != kPipelineListVersion ||
      header[2] != sizeof(PipelineKey)) return 0;
  size_t offset = sizeof(header);
  // Missions 01 and 09 use the same shader pair with different blending.
  // The other state appears when advancing the opening from the shop.
  constexpr auto mission = [](uint32_t blend) {
    return PipelineKey{
        .vertexShader = 0x731438F38B9C283Aull,
        .pixelShader = 0xE466F6B7C7058F89ull,
        .primitive = uint32_t(xenos::PrimitiveType::kTriangleStrip),
        .colorFormats = {uint32_t(RenderFormat::R16G16B16A16_FLOAT)},
        .depthFormat = uint32_t(RenderFormat::D32_FLOAT_S8_UINT),
        .samples = 1, .blendControls = {blend}, .colorMask = 15,
        .depthControl = 0x700766, .stencilMasks = 0xFFFF00, .cull = 2};
  };
  static constexpr std::array extras{
      mission(0x10001), mission(0x07060706),
      PipelineKey{
          .vertexShader = 0x341AC6AC336BE2A9ull,
          .pixelShader = 0x7330F6BA70B8DA70ull,
          .primitive = uint32_t(xenos::PrimitiveType::kQuadList),
          .colorFormats = {uint32_t(RenderFormat::R8G8B8A8_UNORM)},
          .samples = 1, .blendControls = {0x10001}, .colorMask = 15,
          .depthControl = 0x700760, .stencilMasks = 0xFFFF00}};
  size_t extra = 0;
  return QueueListedPipelines(true, [&](PipelineKey& key) {
    while (offset < kNxPipelineSeedSize) {
      std::memcpy(&key, kNxPipelineSeed + offset, sizeof(key));
      offset += sizeof(key);
      bool valid = true;
      for (auto& format : key.colorFormats) {
        format = NativeSeedFormat(format);
        if (format == UINT32_MAX) valid = false;
      }
      key.depthFormat = NativeSeedFormat(key.depthFormat);
      if (valid && key.depthFormat != UINT32_MAX) return true;
    }
    if (extra == extras.size()) return false;
    key = extras[extra++];
    return true;
  });
}
#endif

// The pipelines in a list file, asked of the workers. The player's list is
// repaired (a record cut short when the game stopped while writing it) or,
// from another version, dropped. The seed (packaging: pipelines recorded
// playing the game at the default 2x antialiasing) is only read, its
// multisampled pipelines moved to the antialiasing in use.
uint32_t AskForListedPipelines(const std::filesystem::path& path, bool seed) {
  FILE* f = OpenFile(path, "rb");
  if (!f) {
    return 0;
  }
  uint32_t header[3] = {};
  if (std::fread(header, sizeof(header), 1, f) != 1 || header[0] != kPipelineListMagic ||
      header[1] != kPipelineListVersion || header[2] != sizeof(PipelineKey)) {
    std::fclose(f);
    REXLOG_WARN("video: {} is from another version; {}", rex::path_to_utf8(path),
                seed ? "not used" : "starting a new one");
    if (!seed) {
      std::error_code ec;
      std::filesystem::remove(path, ec);
    }
    return 0;
  }
  if (!seed) {
    // A record cut short is cut off, so later ones line up.
    std::error_code ec;
    uint64_t size = std::filesystem::file_size(path, ec);
    if (ec || size < sizeof(header)) {
      std::fclose(f);
      return 0;
    }
    uint64_t whole =
        sizeof(header) + (size - sizeof(header)) / sizeof(PipelineKey) * sizeof(PipelineKey);
    if (whole != size) {
      std::fclose(f);
      std::filesystem::resize_file(path, whole, ec);
      if (ec) {
        REXLOG_WARN("video: can't repair {}: not used", rex::path_to_utf8(path));
        return 0;
      }
      f = OpenFile(path, "rb");
      if (!f || std::fseek(f, sizeof(header), SEEK_SET) != 0) {
        if (f) {
          std::fclose(f);
        }
        return 0;
      }
    }
  }
  uint32_t asked = QueueListedPipelines(seed, [&](PipelineKey& key) {
    return std::fread(&key, sizeof(key), 1, f) == 1;
  });
  std::fclose(f);
  return asked;
}

// The packaged seed: next to the executable, or in ../share/ng2 (the AppImage).
std::filesystem::path PipelineSeedPath() {
  std::filesystem::path dir = rex::filesystem::GetExecutableFolder();
  std::error_code ec;
  for (const auto& path : {dir / "ng2-pipelines-seed.bin",
                           dir.parent_path() / "share" / "ng2" / "ng2-pipelines-seed.bin"}) {
    if (std::filesystem::is_regular_file(path, ec)) {
      return path;
    }
  }
  return {};
}

// The listed pipelines (the player's, then the seed's), asked of the workers
// at start. The seed's aren't copied into the player's list: it's read at
// every start, so the player's list holds only what the seed lacks.
void MakeListedPipelines() {
  uint32_t own = 0, seeded = 0;
  if (!g_pipelineListPath.empty()) {
    own = AskForListedPipelines(g_pipelineListPath, false);
  }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  // Build against the embedded DKSH before the first guest frame. Bound
  // startup time even on a slow driver. A late key still draws synchronously.
  const auto start = nx::perfEnabled ? SteadyNs() : 0;
  seeded = QueueEmbeddedSeed();
  auto& w = g_pipelineWorkers;
  const size_t requested = g_pendingPipelines.size();
  {
    std::unique_lock lock(w.mutex);
#ifdef NG2_NX_SMOKE
    // Software Vulkan compiles every optional program during verification.
    // Keep the strict ready count and wake as soon as the last key completes.
    constexpr auto deadline = std::chrono::seconds(20);
#else
    constexpr auto deadline = std::chrono::seconds(8);
#endif
    w.completed.wait_for(lock, deadline,
                         [&] { return w.made.size() >= requested; });
  }
  TakeMadePipelines();
  if (nx::perfEnabled)
    REXLOG_INFO("NG2 NX pipelines own={} embedded={} ready={} requested={} preload_ms={:.2f}",
                own, seeded, g_pipelines.size(), requested, (SteadyNs() - start) / 1e6);
#else
  if (std::filesystem::path seed = PipelineSeedPath(); !seed.empty()) {
    seeded = AskForListedPipelines(seed, true);
  }
  REXLOG_INFO("video: making {} listed pipelines and {} from the seed in the background", own,
              seeded);
#endif
}

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
uint32_t ConvertedStream(uint32_t address, uint32_t bytes, uint32_t stride, unsigned& joints, bool rigid = false) {
  using Stream = nx::SkinStream;
  auto& skins = g_skins;
  if (!Stream::accepts(stride) || bytes > Stream::pageSize ||
      g_frameMemExport || g_exportedGuestMemory) return Stream::miss;
  const auto* source = FindLiveRange((uint64_t(address) << 32) | bytes);
  if (!source || source->late || source->dynamic ||
      (rigid && (bytes > 128 * 1024 || source->changedFrame >= g_frameCount || !skins.mapped)) ||
      OverlapsLateCopy(address, bytes))
    return Stream::miss;
  if (!skins.attempted) {
    skins.attempted = true;
    skins.buffer = g_device->createBuffer(RenderBufferDesc::UploadBuffer(
        Stream::capacity + nx::RestMesh::bytes, RenderBufferFlag::VERTEX | RenderBufferFlag::STORAGE));
    if (skins.buffer && skins.buffer->getDeviceAddress()) g_rest.reset(new (std::nothrow) nx::RestMesh);
    if (!g_rest) {
      skins.buffer = g_device->createBuffer(RenderBufferDesc::UploadBuffer(
          Stream::capacity, RenderBufferFlag::VERTEX));
    }
    if (skins.buffer) skins.mapped = static_cast<uint8_t*>(skins.buffer->map());
    if (!skins.mapped) skins.buffer.reset();
  }
  bool reused;
  const auto offset = skins.cache.lookup(g_frame, address, bytes, stride, g_shadowStamp,
                                          ShadowUnchanged, ShadowRead, skins.mapped, reused, joints, rigid);
  if (rigid) {
    if (nx::perfEnabled && offset != Stream::miss)
      ++(reused ? g_pipelineStats.rigidReused : g_pipelineStats.rigidPacked);
#ifdef NG2_NX_SMOKE
    if (nx::CompareNative() && offset != Stream::miss) {
      static thread_local uint64_t checks[2]{};
      const auto size = bytes - bytes % 32;
      const auto* raw = ShadowRead(address, size);
      const auto* native = skins.mapped + offset;
      bool equal = stride == 32 && joints == 0;
      for (unsigned i = 0; i < size; ++i)
        equal &= native[i] == raw[i ^ ((i % 32) >= 16 && (i % 32) < 28 ? 1 : 3)];
      nx::Compared(reused ? "rigid-reuse" : "rigid-pack", checks[reused], equal);
    }
#endif
    return offset;
  }
  if (nx::perfEnabled && offset != Stream::miss)
    ++(reused ? g_pipelineStats.reusedSkins : g_pipelineStats.packedSkins);
#ifdef NG2_NX_SMOKE
  if (nx::CompareNative() && offset != Stream::miss) {
    static thread_local uint64_t checks[2]{};
    const auto size = bytes - bytes % stride;
    const auto* raw = ShadowRead(address, size);
    const auto* native = skins.mapped + offset;
    unsigned highest = 0;
    for (unsigned i = 0; i < size; i += stride)
      highest = std::max({highest, unsigned(raw[i + 15]), unsigned(raw[i + 14])});
    bool equal = true;
    for (unsigned i = 0; i < size; ++i) {
      const auto pos = i % stride;
      const bool word = pos < 12 || (stride != 28 && pos >= 16 && pos < 20) ||
                        (stride >= 44 && pos >= stride - 12 && pos < stride - 8);
      const bool keep = (pos >= 12 && pos < 16) || pos >= stride - 4;
      equal &= native[i] == raw[i ^ (word ? 3 : keep ? 0 : 1)];
    }
    nx::Compared(reused ? "skin-vertex-reuse" : "skin-vertex-pack", checks[reused], equal && joints == highest + 1);
  }
#endif
  return offset;
}
#endif

struct GeometryDraw {
  const uint8_t* indices = nullptr;
  uint32_t base = 0, stride = 0;
  uint64_t palette = 0;
  bool pose = false;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  uint32_t skinOffset = nx::SkinStream::miss, poseIndex = 0;
  uint32_t uvOffset = nx::StaticUV::miss;
  uint64_t fogVersion = 0;
  uint8_t lightSlots = 0;
  bool packedQuad = false, rigidCounted = false, sameUV = false, middleFog = false, grayAmbient = false;
  uint8_t excludedLights = 0, inactivePoints = 0;
  uint32_t boundedViewInputs = 0;
  uint16_t maximum = nx::IndexCache::unavailable, minimum = 0;
  nx::NativeBank* bank = nullptr;
  const uint32_t* registers = nullptr;
  RenderPipeline* particles = nullptr;
  RenderPipeline* paired = nullptr;
  RenderPipeline* ifUncut = nullptr;
  RenderPipeline* focusMirror = nullptr;
  nx::ShadowRegisters pixel;
#ifdef NG2_NX_SMOKE
  const uint8_t* uploaded = nullptr;

  bool checkedStripScale(unsigned reg) const {
    if (!uploaded || !registers || std::memcmp(uploaded + 16*reg, registers + 4*reg, 16)) return false;
    uint32_t bits[4];
    std::memcpy(bits, uploaded + 16*reg, 16);
    for (auto v : bits) {
      unsigned exp = (v >> 23) & 255;
      if (v && ((v >> 31) || !exp || exp == 255)) return false;
    }
    return true;
  }

  static bool boundedPoint(const uint32_t* ref, unsigned i, bool mesh) {
    const auto safe = [](uint32_t v) { return v >= 0x37800000u && v <= 0x47800000u; };
    const auto* pos = ref + (96 + i) * 4;
    const auto* rgb = ref + (100 + i) * 4;
    const auto* att = ref + (104 + i) * 4;
    const auto linear = att[1] & 0x7fffffffu;
    if (att[1] >> 31) {
      if (!mesh || !safe(linear) || !safe(att[0]) || !safe(att[2])) return false;
      float a[3];
      std::memcpy(a, att, sizeof(a));
      if (double(a[1])*a[1] > 2.0*a[0]*a[2]) return false;
    }
    if (!safe(pos[1] & 0x7fffffffu) || !safe(pos[2] & 0x7fffffffu) || !safe(pos[3]) ||
        !safe(att[0]) || (linear && !safe(linear)) || !safe(att[2])) return false;
    for (unsigned j = 0; j < 3; ++j)
      if (rgb[j] && !safe(rgb[j])) return false;
    return true;
  }
#endif

  nx::InstanceFog::Particle particleFog(uint32_t flags, bool quad, bool fade, bool allowColored) const {
    using Ramp = nx::InstanceFog::Particle;
    if (!(flags & 2) || !registers) return Ramp::generic;
    const auto* fog = registers + 43 * 4;
    auto ramp = nx::InstanceFog::particle(fog, fade, allowColored);
    if (ramp != Ramp::generic && quad && !nx::QuadTransform::eligible(registers)) ramp = Ramp::generic;
#ifdef NG2_NX_SMOKE
    if (nx::CompareNative()) {
      static thread_local uint64_t checks[2][3]{};
      uint32_t copy[16]{};
      if (uploaded) std::memcpy(copy, uploaded + 43 * 16, sizeof(copy));
      uint32_t transform[23 * 4];
      if (uploaded && quad) {
        std::memcpy(transform, uploaded, 32);
        std::memcpy(transform + 21 * 4, uploaded + 21 * 16, 32);
      }
      const bool matrix = !quad || (uploaded && nx::QuadTransform::scalar(transform));
      // Check fade against the original full predicate with neutral RGB.
      const bool same = uploaded && !std::memcmp(copy, fog, sizeof(copy));
      if (fade) {
        copy[8] = copy[9] = copy[10] = 0x3f800000u;
        copy[12] = copy[13] = copy[14] = 0;
      }
      const auto expected = !matrix ? Ramp::generic : nx::InstanceFog::ramps(copy) ? Ramp::simple :
          allowColored && nx::InstanceFog::ramps(copy, true) ? Ramp::colored : Ramp::generic;
      const char* label = ramp == Ramp::colored ? (quad ? "quad-color-ramp" : "strip-color-ramp") :
                         ramp == Ramp::simple ? (quad ? "quad-ramp" : "strip-ramp") :
                                                (quad ? "quad-fog" : "strip-fog");
      nx::Compared(label, checks[quad][unsigned(ramp)], same && ramp == expected);
    }
#endif
    if (nx::perfEnabled && ramp != Ramp::generic) ++g_pipelineStats.particleRamp;
    return ramp;
  }

  bool fogRamps(bool mesh) const {
    const auto check = [&] { return nx::InstanceFog::ramps(registers + 43 * 4, mesh); };
    if (!mesh || !bank) return check();
    bool hit;
    const bool ok = bank->predicates.get(nx::NativeBank::Predicates::coloredFog, check, hit);
#ifdef NG2_NX_SMOKE
    if (hit && nx::CompareNative()) {
      static thread_local uint64_t checks;
      nx::Compared("fog-reuse", checks, ok == check());
    }
#endif
    return ok;
  }

  // The worker owns this bank until pipeline selection returns. Only
  // the selected pipeline and immutable upload reach the render queue.
  bool directional(uint64_t vs, bool instance, uint32_t inputs, bool shadow, uint32_t points,
                   bool* curve = nullptr, bool* bounded = nullptr, bool three = false) const {
    const bool specular = !nx::DirectionalLight::diffuseOnly(vs);
    const bool positive = nx::DirectionalLight::positiveRGB(vs);
    const auto projection = nx::ProjectionLight::profile(vs);
    const bool mesh = !instance && projection.packedShadow();
    const auto eligible = [&] { return nx::DirectionalLight::eligible(registers, specular, instance, positive, three); };
    const auto rule = nx::NativeBank::Predicates::direction(specular, instance, positive, three);
    bool reused = false;
    const bool directions = bank ? bank->predicates.get(rule, eligible, reused) : eligible();
    if (nx::perfEnabled && reused) ++g_pipelineStats.lightReuse;
    const auto matrix = [&] { return projection.eligible(registers, shadow, instance); };
    static_assert(unsigned(nx::ProjectionLight::Hemisphere::Dynamic) == 0 &&
                  unsigned(nx::ProjectionLight::Hemisphere::Upright) == 3);
    bool matrixHit = false;
    const bool basis = directions && (mesh && bank ?
        bank->predicates.get(nx::NativeBank::Predicates::projection(
            unsigned(projection.hemi), projection.ambient, shadow), matrix, matrixHit) : matrix());
#ifdef NG2_NX_SMOKE
    if (matrixHit && nx::CompareNative()) {
      static thread_local uint64_t checks;
      nx::Compared("projection-reuse", checks, basis == matrix());
    }
#endif
    bool hit = false;
    const auto check = [&] { return nx::DirectionalLight::points(registers, points, mesh); };
    const auto lights = !basis || !points ? nx::DirectionalLight::Points{true, true} :
        mesh && bank ? bank->predicates.meshLights(points, check, hit) : check();
#ifdef NG2_NX_SMOKE
    if (hit && nx::CompareNative()) {
      static thread_local uint64_t checks;
      const auto ref = check();
      nx::Compared("point-reuse", checks, ref.quadratic == lights.quadratic && ref.bounded == lights.bounded);
    }
#endif
    if (bounded) *bounded = lights.bounded;
    const bool simple = basis && lights.quadratic;
    // The compact full-attenuation and fog programs require bounded
    // lights. Otherwise retain the directional or general geometry path.
    if (curve) *curve = basis && !simple && lights.bounded && fogRamps(mesh);
    const bool use = simple || (curve && *curve);
    if (nx::perfEnabled) {
      if (basis && points) {
        ++g_pipelineStats.pointChecks;
        g_pipelineStats.reusedPoints += hit;
        g_pipelineStats.pointBounded += lights.bounded;
      }
      auto& counters = g_pipelineStats.directional[instance];
      counters.inputs += inputs;
      if (use) counters.used += inputs;
      else if (!instance) {
        if (!directions) ++g_pipelineStats.badDirection;
        else if (!basis) ++g_pipelineStats.badProjection;
        else ++g_pipelineStats.badAttenuation;
      }
    }
#ifdef NG2_NX_SMOKE
    if (nx::CompareNative() && registers) {
      if (reused) {
        static thread_local uint64_t hits;
        nx::Compared("light-reuse", hits, directions == eligible());
      }
      static thread_local uint64_t checks[2][2]{};
      uint32_t ref[151 * 4];
      auto copy = [&](unsigned row, unsigned count) {
        std::memcpy(ref + row * 4, uploaded + row * 16, count * 16);
        return !std::memcmp(ref + row * 4, registers + row * 4, count * 16);
      };
      bool same = copy(71, 8) && (!specular || copy(67, 1)) && (!instance || copy(32, 1)) &&
                        (!shadow || (copy(8, 4) && (!projection.packedShadow() || copy(150, 1)))) &&
                        projection.first && copy(projection.first, 3) &&
                        (!projection.ambient || copy(69, 1)) &&
                        (projection.hemi == nx::ProjectionLight::Hemisphere::Dynamic || copy(4, 3));
      bool attenuation = true;
      bool inRange = true;
      for (unsigned i = 0; i < 4; ++i) {
        if (!(points & (1u << i))) continue;
        same &= copy(96 + i, 1);
        same &= copy(100 + i, 1);
        same &= copy(104 + i, 1);
        const auto* row = ref + (104 + i) * 4;
        const auto exponent = (row[0] >> 23) & 255u;
        attenuation &= exponent && exponent != 255 && !((row[1] >> 23) & 255u);
        inRange &= boundedPoint(ref, i, mesh);
      }
      if (points) {
        static uint64_t count[2]{};
        nx::Compared(attenuation ? "point-attenuation" : "point-fallback", count[attenuation],
                     same && !instance && nx::DirectionalLight::attenuation(registers, points) == attenuation);
        if (basis) {
          static thread_local uint64_t ranges[2]{};
          nx::Compared(inRange ? "point-bounded" : "point-general", ranges[inRange],
                       same && inRange == lights.bounded && lights.quadratic == attenuation &&
                       bounded && *bounded == inRange);
        }
      }
      const char* label = instance ? (use ? "directional-instance" : "instance-general") :
                                     (use ? "directional-geometry" : "geometry-general");
      const bool valid = same && nx::DirectionalLight::scalar(ref, specular, instance, positive, three) &&
                         projection.scalar(ref, shadow, instance);
      if (curve && valid && !attenuation) same &= copy(43, 4);
      const bool linear = curve && valid && !attenuation && inRange && nx::InstanceFog::ramps(ref + 43 * 4, mesh);
      nx::Compared(label, checks[instance][use], same && (!curve || *curve == linear) &&
                   ((valid && attenuation) || linear) == use);
    }
#endif
    return use;
  }
#endif
};

RenderPipeline* GetPipeline(const PipelineKey& key, RenderShader* vertexShader,
                            RenderShader* pixelShader, const SharedConstants& shared, uint32_t inputs,
                            [[maybe_unused]] GeometryDraw& draw) {
  StageTimer timer(Stage::kPipeline);
  uint64_t hash{};
  auto lookup = [&]() -> PipelineEntry* {
    hash = XXH3_64bits(&key, sizeof(key));
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    if (g_pipelineHint.hash == hash && g_pipelineHint.entry) {
#ifdef NG2_NX_SMOKE
      if (nx::CompareNative()) {
        static uint64_t checks;
        const auto it = g_pipelines.find(hash);
        nx::Compared("pipeline-entry", checks, it != g_pipelines.end() && &it->second == g_pipelineHint.entry);
      }
#endif
      return g_pipelineHint.entry;
    }
#endif
    auto it = g_pipelines.find(hash);
    if (it == g_pipelines.end()) {
      TakeMadePipelines();
      it = g_pipelines.find(hash);
      if (it == g_pipelines.end()) return nullptr;
    }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    g_pipelineHint = {hash, &it->second};
#endif
    return &it->second;
  };
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
#ifdef NG2_NX_SMOKE
  bool fetched = false;
  auto* node = g_pipelineHints.get(key, [&] {
    fetched = true;
    return lookup();
  });
  if (node && !fetched && nx::CompareNative()) {
    static uint64_t checks;
    const auto it = g_pipelines.find(XXH3_64bits(&key, sizeof(key)));
    nx::Compared("pipeline-key", checks, it != g_pipelines.end() && &it->second == node);
  }
#else
  auto* node = g_pipelineHints.get(key, lookup);
#endif
#else
  auto* node = lookup();
#endif
  if (node) {
    auto& entry = *node;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    // Bind the packed mesh and its late bone palette together. If any
    // index falls outside the stream, preserve the generic zero fetch.
    const auto bindStream = [&](uint32_t stride) {
      if (!draw.indices) return false;
      const auto bytes = nx::InstanceVertex::streamSize(shared.vertexFetch[95][1]);
      const bool fits = nx::GeometryVertex::fits(stride, bytes, draw.base, draw.maximum);
#ifdef NG2_NX_SMOKE
      if (nx::CompareNative()) {
        static uint64_t checks[2]{};
        bool reference = inputs && uint64_t(draw.base + 1ull) * stride <= bytes;
        uint32_t first = 0xffff;
        for (uint32_t i = 0; i < inputs; ++i) {
          const uint32_t idx = nx::InstanceStrip::load(draw.indices + i * 2);
          reference &= idx == 0xffff || (uint64_t(idx) + draw.base + 1) * stride <= bytes;
          first = std::min(first, idx);
        }
        nx::Compared(draw.pose ? "skin-input" : "mesh-input", checks[draw.pose],
                     reference == fits && draw.minimum == (first == 0xffff ? 0 : first));
      }
#endif
      if (!fits) return false;
      unsigned joints = 256;
      if (draw.pose) {
        const auto mesh = nx::InstanceVertex::streamAddress(shared.vertexFetch[95][0]);
        draw.skinOffset = ConvertedStream(mesh, bytes, stride, joints);
        if (draw.skinOffset == nx::SkinStream::miss) return false;
      }
      draw.stride = stride;
      if (draw.pose) {
        const auto generation = g_skins.cache.pool[draw.skinOffset / nx::SkinStream::pageSize].generation;
        draw.palette = SkinAddress(nx::InstanceVertex::streamAddress(shared.vertexFetch[94][0]), joints,
                                    {draw.skinOffset, generation, bytes / stride, stride},
                                    nx::InstanceVertex::streamAddress(shared.vertexFetch[95][0]), draw.poseIndex);
      }
      return true;
    };
    const auto bindGeometry = [&] {
      const auto* program = entry.geometry;
      return program && program->skinned == draw.pose && program->accepts(key.vertexShader, key.pixelShader) &&
             bindStream(program->stride);
    };
    if (entry.geometry && entry.geometry->color(shared.booleans[0]) && entry.specialized[0] && bindGeometry()) {
      const auto& material = entry.geometryMaterials[0];
      const bool use = material && nx::MaterialPixel::matches(shared.booleans[4]);
      if (nx::perfEnabled) {
        ++g_pipelineStats.directMeshes;
        g_pipelineStats.materialDraws += bool(material);
        g_pipelineStats.materialHits += use;
      }
#ifdef NG2_NX_SMOKE
      if (nx::CompareNative()) {
        static uint64_t checks[2][2]{};
        const bool dual = key.vertexShader == 0x4da484d4b2ba79f4ULL;
        const bool lit = !dual && draw.stride == 24;
        const auto bits = shared.booleans[0];
        const bool allowed = (bits & 2) && !(bits & 0x800000) && (!lit || !(bits & 0xf0001e0));
        const bool paired = entry.geometry->paired(key.pixelShader, use);
        if (dual) {
          static thread_local uint64_t dualChecks[2]{};
          const auto ps = key.pixelShader;
          const bool expected = ps == 0xf4ed35005ad35885ULL || ps == 0xeebd67da77be6625ULL ||
                                ps == 0x06a86598899e6b4fULL || ps == 0x3b3d156c86b4b555ULL;
          nx::Compared(paired ? "dual-uv-paired" : "dual-uv-shadow", dualChecks[paired],
                       allowed && !draw.pose && draw.stride == 24 && !use && paired == expected);
        } else nx::Compared(lit ? (use ? "color24-paired" : "color24-full") :
                           (use ? "color20-paired" : "color20-full"), checks[lit][use],
                     allowed && !draw.pose && paired == use && key.pixelShader == 0x45fbd24ec456f394ULL &&
                     (!use || (!(shared.booleans[4] & 3) &&
                               entry.geometry->programs[nx::GeometryVertex::pairedOffset].size)) &&
                     (lit ? key.vertexShader == 0x1cac2faf8846cce2ULL :
                            draw.stride == 20 && key.vertexShader == 0xe3244ed80d7d3656ULL));
      }
#endif
      if (!use && key.vertexShader == nx::GeometryVertex::dualUV && entry.fog[0] && draw.registers) {
        // This vertex color program uses c21 but no directional lights.
        // The base fog program keeps WLPB dynamic. Only replace its
        // projection with regular products on a completed vertex proof
        // and a matching, bounded matrix snapshot for this draw.
        constexpr nx::ProjectionLight position{21, nx::ProjectionLight::Hemisphere::Dynamic, false};
        constexpr auto rule = nx::NativeBank::Predicates::projection(unsigned(position.hemi), false, false);
        const auto check = [&] { return position.eligible(draw.registers); };
        bool hit;
        const bool fast = nx::GeometryVertex::dualColor(shared.booleans[0], draw.registers) && draw.fogRamps(true) &&
            (draw.bank ? draw.bank->predicates.get(rule, check, hit) : check());
        const bool projectShadow = !entry.geometry->paired(key.pixelShader, false) && (shared.booleans[0] & 1u);
        const bool projected = fast && draw.boundedViewInputs && entry.projectedColor &&
            nx::BoundedView::projection(key.vertexShader, draw.registers, projectShadow);
#ifdef NG2_NX_SMOKE
        if (nx::CompareNative()) {
          static thread_local uint64_t verified[2]{};
          uint32_t rows[69 * 4]{};
          std::memcpy(rows + 21*4, draw.uploaded + 21*16, 3*16);
          std::memcpy(rows + 43*4, draw.uploaded + 43*16, 4*16);
          std::memcpy(rows + 66*4, draw.uploaded + 66*16, 16);
          std::memcpy(rows + 68*4, draw.uploaded + 68*16, 16);
          bool color = !(shared.booleans[0] & 4) && (shared.booleans[0] & 8);
          for (unsigned i : {264u, 265u, 266u, 267u, 275u}) {
            const float value = std::bit_cast<float>(rows[i]);
            color &= rows[i] == 0 || (value >= 0x1p-16f && value <= 0x1p16f);
          }
          nx::Compared(fast ? "dual-fog" : "dual-fog-base", verified[fast],
                       !std::memcmp(rows + 21*4, draw.registers + 21*4, 3*16) &&
                       !std::memcmp(rows + 43*4, draw.registers + 43*4, 4*16) &&
                       !std::memcmp(rows + 66*4, draw.registers + 66*4, 16) &&
                       !std::memcmp(rows + 68*4, draw.registers + 68*4, 16) &&
                       fast == (color && position.scalar(rows) && nx::InstanceFog::ramps(rows + 43*4, true)));
          if (projected) {
            static thread_local uint64_t checks;
            std::memcpy(rows + 8*4, draw.uploaded + 8*16, 4*16);
            std::memcpy(rows + 24*4, draw.uploaded + 24*16, 16);
            nx::Compared("dual-projection", checks, draw.stride == 24 && draw.boundedViewInputs <= inputs &&
                         nx::BoundedView::scalarProjection(key.vertexShader, rows, projectShadow));
          }
        }
#endif
        if (nx::perfEnabled) {
          g_pipelineStats.dualInputs += inputs;
          if (fast) g_pipelineStats.dualFogInputs += inputs;
          if (projected) g_pipelineStats.dualProjectedInputs += draw.boundedViewInputs;
        }
        if (fast) {
          if (projected && draw.middleFog && entry.middleColor)
            draw.fogVersion = g_fogSteps.prepare(draw.registers, RoundTowardZero());
          const bool middle = draw.fogVersion != 0;
          if (nx::perfEnabled && middle) g_pipelineStats.middleColorInputs += draw.boundedViewInputs;
          // The descriptors are mutable even when the pipeline key is unchanged.
          auto* detail = middle ? entry.unormMiddle.get() :
                         projected ? entry.unormProjected.get() : entry.unormFog[0].get();
          if (detail && entry.unormSlot == 1 && entry.colorPath == PipelineEntry::ColorPath::Detail &&
              UseUnormPixel(key, shared, 1)) {
            if (nx::perfEnabled) {
              auto& total = key.pixelShader == 0xeebd67da77be6625ULL ?
                  g_pipelineStats.dualCutoutInputs : g_pipelineStats.dualDetailInputs;
              total += inputs;
            }
#ifdef NG2_NX_SMOKE
            if (nx::CompareNative()) {
              static thread_local uint64_t checks[2]{};
              const bool clip = key.pixelShader == 0xeebd67da77be6625ULL;
              nx::Compared(clip ? "dual-cutout" : "dual-detail", checks[clip],
                           (clip || key.pixelShader == 0xf4ed35005ad35885ULL) &&
                           entry.geometry->paired(key.pixelShader, false) &&
                           nx::MaterialPixel::unormEligible(key.alphaTest, key.samples, key.alphaToCoverage));
            }
#endif
            return detail;
          }
          return middle ? entry.middleColor.get() : projected ? entry.projectedColor.get() : entry.fog[0].get();
        }
      }
      if (use && entry.unormColor && UseUnormPixel(key, shared, 0)) return entry.unormColor.get();
      return use ? material.get() : entry.specialized[0].get();
    }
    if (key.pixelShader == 1 && !draw.pose && entry.geometry && entry.specialized[0] && draw.registers) {
      constexpr unsigned start = nx::DepthProjection::meshFirst * 4;
      const bool use = nx::DepthProjection::eligible(draw.registers + start, true);
#ifdef NG2_NX_SMOKE
      if (nx::CompareNative()) {
        static uint64_t checks[2]{};
        uint32_t ref[16];
        std::memcpy(ref, draw.uploaded + start * 4, sizeof(ref));
        nx::Compared(use ? "static-projection" : "static-base", checks[use],
                     !std::memcmp(ref, draw.registers + start, sizeof(ref)) &&
                     nx::DepthProjection::scalar(ref, true) == use);
      }
#endif
      if (use && bindGeometry()) {
        if (nx::perfEnabled) ++g_pipelineStats.directMeshes;
#ifdef NG2_NX_SMOKE
        if (nx::CompareNative()) {
          static uint64_t checks[2]{};
          const bool wide = draw.stride == 32;
          nx::Compared(wide ? "depth32" : "depth20", checks[wide],
                       wide ? key.vertexShader == 0xc3a4716784f3be88ULL :
                              draw.stride == 20 && key.vertexShader == 0xff6d3e3af64eac74ULL);
        }
#endif
        return entry.specialized[0].get();
      }
    }
    if (draw.pose && key.vertexShader == nx::GeometryVertex::depth && entry.specialized[0] && bindGeometry()) {
      if (nx::perfEnabled) ++g_pipelineStats.skinDepth;
      // This pair has no lights. Its optional full-output slot holds
      // the orthographic caster. Check the same bank as the VS upload.
      if (entry.directional[0] && draw.registers) {
        constexpr unsigned start = nx::DepthProjection::first * 4;
        const bool use = nx::DepthProjection::eligible(draw.registers + start);
#ifdef NG2_NX_SMOKE
        if (nx::CompareNative()) {
          static uint64_t checks[2]{};
          uint32_t ref[16];
          std::memcpy(ref, draw.uploaded + start * 4, sizeof(ref));
          nx::Compared(use ? "depth-projection" : "depth-general", checks[use],
                       !std::memcmp(ref, draw.registers + start, sizeof(ref)) &&
                       nx::DepthProjection::scalar(ref) == use);
        }
#endif
        if (use && entry.intactCaster) {
          const bool intact = nx::ShadowPixel::intact(draw.pixel.joints());
#ifdef NG2_NX_SMOKE
          if (nx::CompareNative()) {
            static uint64_t checks[2]{};
            uint32_t ids[4]{};
            if (draw.pixel.upload) std::memcpy(ids, draw.pixel.upload + 480, sizeof(ids));
            const bool unused = std::all_of(std::begin(ids), std::end(ids),
                [](uint32_t v) { return v == std::bit_cast<uint32_t>(65535.1f); });
            nx::Compared(intact ? "caster-intact" : "caster-cuts", checks[intact],
                         draw.pixel.upload && draw.pixel.joints() &&
                         !std::memcmp(ids, draw.pixel.joints(), 16) && unused == intact &&
                         !key.colorMask && !key.colorFormats[0] && key.samples == 1 &&
                         !key.alphaTest && !key.alphaToCoverage && draw.stride == 28);
          }
#endif
          if (intact) {
            if (nx::perfEnabled) ++g_pipelineStats.intactCasters;
            return entry.intactCaster.get();
          }
          draw.ifUncut = entry.intactCaster.get();
        }
        if (use) return entry.directional[0].get();
      }
      return entry.specialized[0].get();
    }
    if (const auto* profile = entry.profile) {
      // Detached rigid pieces often set bit 8. Only the full D7
      // vertex programs retain this predicate. Never send it through
      // a folded lighting, point-light or fog specialization.
      if (nx::StaticBounds::rigid(key.vertexShader, key.pixelShader, shared.booleans[0]) &&
          entry.geometry && !entry.geometry->paired(key.pixelShader, false)) {
        const auto full = profile->select(shared.booleans[0] & ~256u, shared.vertexFetch[94][1],
                                          shared.vertexFetch[95][1]);
        if (full < entry.specialized.size() && entry.specialized[full] && bindGeometry()) {
          if (nx::perfEnabled && !draw.rigidCounted) ++g_pipelineStats.rigidDraws;
#ifdef NG2_NX_SMOKE
          if (nx::CompareNative()) {
            static uint64_t checks;
            nx::Compared("rigid-stream", checks, draw.stride == 32 && !draw.pose &&
                         (shared.booleans[0] & 0x1eeu) == 0x1eau && key.pixelShader == 0x5e3a666b748e4ab2ull);
          }
#endif
          if (entry.rigidMeshes[full] && !draw.pose && draw.stride == 32) {
            unsigned unused;
            draw.skinOffset = ConvertedStream(nx::InstanceVertex::streamAddress(shared.vertexFetch[95][0]),
                nx::InstanceVertex::streamSize(shared.vertexFetch[95][1]), 32, unused, true);
            if (draw.skinOffset != nx::SkinStream::miss) return entry.rigidMeshes[full].get();
          }
          return entry.specialized[full].get();
        }
      }
      const auto variant = profile->select(shared.booleans[0], shared.vertexFetch[94][1], shared.vertexFetch[95][1]);
      auto* selected = variant < entry.lighting.size() ? entry.lighting[variant].get() : nullptr;
#ifdef NG2_NX_SMOKE
      if (nx::CompareNative()) {
        static uint64_t checks[3]{};
        const auto flags = shared.booleans[0];
        const bool valid = (flags & 0x1eeu) == profile->flags && (shared.vertexFetch[95][1] & 3) == 2 &&
                           (!profile->slot94 || (shared.vertexFetch[94][1] & 3) == 2);
        const auto lights = (flags >> 9) & 15u;
        const unsigned expected = !valid ? 2 : lights < 4 ? 0 : (lights == 7 || lights == 15) ? 1 : 2;
        constexpr const char* labels[] = {"lighting", "lighting-three", "lighting-base"};
        nx::Compared(labels[expected], checks[expected],
                     profile->accepts(key.vertexShader, key.pixelShader) &&
                     key.primitive == uint32_t(xenos::PrimitiveType::kTriangleStrip) &&
                     entry.base && variant == expected && bool(selected) == (expected < 2));
      }
#endif
      if (nx::perfEnabled) {
        ++g_pipelineStats.lightingDraws;
        g_pipelineStats.lightingInputs += inputs;
        if (selected) {
          ++g_pipelineStats.lightingHits;
          g_pipelineStats.alternateLights += key.pixelShader != profile->pixel;
          g_pipelineStats.lightingUsed += inputs;
          if (variant == 1) {
            ++g_pipelineStats.lightingThree;
            g_pipelineStats.lightingThreeInputs += inputs;
          }
        }
      }
      if (selected && entry.specialized[variant] && bindGeometry()) {
        if (nx::perfEnabled) {
          if (draw.pose) ++g_pipelineStats.skins;
          else ++g_pipelineStats.directMeshes;
        }
        const auto& material = entry.geometryMaterials[variant];
        const auto flagsPS = shared.booleans[4];
        const bool empty = material && g_equalMoments &&
            nx::MaterialPixel::equalMoments(key.pixelShader, flagsPS) &&
            shared.textureIndices[0][14] == g_equalMoments &&
            shared.samplerIndices[14] < g_momentSampler.size() && g_momentSampler[shared.samplerIndices[14]];
        const bool use = material && (nx::MaterialPixel::matches(flagsPS) || empty);
#ifdef NG2_NX_SMOKE
        if (nx::CompareNative() && entry.geometry) {
          static uint64_t checks[2]{};
          if (nx::MaterialPixel::equalMoments(key.pixelShader, flagsPS) && !empty) {
            const auto id = shared.textureIndices[0][14], sampler = shared.samplerIndices[14];
            const unsigned reason = !material ? 0 : !g_equalMoments ? 1 : id != g_equalMoments ? 2 : 3;
            static thread_local unsigned reported = 0;
            if (!(reported & (1u << reason))) {
              reported |= 1u << reason;
              REXLOG_INFO("NG2 NX shadow receiver fallback {} material={} expected={} sampled={} sampler={}",
                          reason, bool(material), g_equalMoments, id, sampler);
            }
          }
          if (empty) {
            static uint64_t uniformChecks{};
            bool found = false;
            for (const auto& [_, image] : g_resolvedTextures)
              if (image && image->descriptor == shared.textureIndices[0][14])
                found = image->uniformShadow && image->view && image->samples == RenderSampleCount::COUNT_1 &&
                        image->format == RenderFormat::R16G16_SNORM && image->layout == RenderTextureLayout::SHADER_READ;
            nx::Compared("equal-moments", uniformChecks, found && (flagsPS & 3) == 1 &&
                         (key.pixelShader == 0xf7bec68d4b861b81ULL || key.pixelShader == 0x855d739ccff31104ULL));
          }
          const bool fast = entry.geometryMaterials[variant] && (!(flagsPS & 3) || empty);
          const bool paired = entry.geometry->paired(key.pixelShader, fast);
          if (draw.stride == 20 || key.vertexShader == 0x9373e6b1b65c15fbULL) {
            static uint64_t meshChecks[2]{};
            constexpr uint64_t detail = 0x981c9e8b0411260cULL;
            const auto vs = key.vertexShader;
            const auto ps = key.pixelShader;
            const bool valid = draw.stride == 20 ?
                ((vs == 0x18161e8508c7fb4dULL && ps == nx::InstanceVertex::pixel) ||
                 ((vs == 0x628d7474badf8c87ULL || vs == 0x776907c0bbff3a2cULL) && ps == detail)) :
                draw.stride == 24 && ps == 0x69a5e20f742a2289ULL;
            nx::Compared(draw.stride == 20 ? "mesh20" : "mesh24-single-uv", meshChecks[draw.stride == 20],
                         valid && !draw.pose && !draw.palette && !profile->slot94 && paired == fast);
          }
          if (key.vertexShader == 0xd03a50e8a124940eULL) {
            static uint64_t skin32[2]{};
            nx::Compared(paired ? "skin32-paired" : "skin32-full", skin32[paired],
                         draw.pose && draw.palette && draw.stride == 32 && key.pixelShader == 0x5d68da19b900e295ULL &&
                         profile->slot94 && profile->flags == 0x1e2 && paired == fast);
          }
          const bool expected = fast ? key.pixelShader != 0x5e3a666b748e4ab2ULL :
              (key.pixelShader == 0xf4ed35005ad35885ULL || key.pixelShader == 0xea0d6bca49ac35f4ULL);
          nx::Compared(paired ? "paired-geometry" : "full-geometry", checks[paired],
                       paired == expected && (!paired ||
                       entry.geometry->programs[variant + nx::GeometryVertex::pairedOffset].size != 0));
        }
#endif
        // Pixel bits may change without a pipeline-key change. Guard every
        // draw with its own snapshot, including commands queued for later.
        if (material) {
          if (nx::perfEnabled) {
            ++g_pipelineStats.materialDraws;
            g_pipelineStats.materialHits += use;
            g_pipelineStats.equalMoments += empty;
          }
#ifdef NG2_NX_SMOKE
          if (nx::CompareNative()) {
            static uint64_t checks[2]{};
            const bool shadow = (shared.booleans[4] & 1) && !empty;
            const bool clip = shared.booleans[4] & 2;
            nx::Compared(use ? "geometry-material" : "geometry-original", checks[use],
                         draw.stride && use == (!shadow && !clip) &&
                         key.primitive == uint32_t(xenos::PrimitiveType::kTriangleStrip));
          }
#endif
        }
        const auto& light = use ? entry.directionalMaterials[variant] : entry.directional[variant];
        const bool paired = entry.geometry->paired(key.pixelShader, use);
        const bool project = !paired && (shared.booleans[0] & 1);
        const auto& curveBase = (use ? entry.curveMaterials : entry.curve)[variant];
        bool curve = false, bounded = false;
        const auto points = (shared.booleans[0] >> 9) & 15;
        // Never change the guest's boolean words. Only the fixed zero-point
        // shader can bypass attenuation validation. A partial proof still
        // requires validation of the original active mask.
        const auto& zero = (use ? entry.pointMaterials : entry.pointBase)[0];
        const bool distant = draw.excludedLights && draw.excludedLights == points && zero &&
                             !draw.pose && !entry.geometry->skinned && draw.fogRamps(true);
        // The exact vertex profile has already folded bit 8. c74 and
        // c78 do not participate when the fourth direction is disabled.
        const bool three = !profile->slot94 && !(profile->flags & 256);
        if (light && draw.directional(key.vertexShader, false, inputs, project,
                                      distant ? 0 : points, curveBase ? &curve : nullptr, &bounded, three)) {
#ifdef NG2_NX_SMOKE
          if (nx::CompareNative()) {
            static uint64_t checks[2]{};
            const auto offset = paired ? nx::GeometryVertex::directionalOffset :
                                         nx::GeometryVertex::directionalFullOffset;
            nx::Compared(paired ? "light-paired" : "light-full", checks[paired],
                         entry.geometry->programs[variant + offset].size && (!use || empty || !(flagsPS & 3)));
          }
#endif
          // This variant folds only bits known for this draw. It still
          // samples the shadow map, including the original per-pixel gate.
          const bool shadow = !use && (curve ? entry.curveShadows : entry.shadows)[variant] &&
                              UseShadowPixel(entry, key, shared, draw.pixel, draw.bank);
          bool intact = false;
          if (shadow && (curve ? entry.curveIntact : entry.intactShadows)[variant]) {
            const auto* joints = draw.pixel.joints();
            const bool uncut = nx::ShadowPixel::intact(joints);
            intact = uncut && UnormSource(shared, 0);
            if (!uncut && joints && UnormSource(shared, 0))
              draw.ifUncut = (curve ? entry.curveIntact : entry.intactShadows)[variant].get();
            if (nx::perfEnabled) {
              ++g_pipelineStats.jointTests;
              g_pipelineStats.jointIntact += uncut;
              g_pipelineStats.jointColor += intact;
            }
#ifdef NG2_NX_SMOKE
            if (nx::CompareNative()) {
              static thread_local uint64_t checks[2]{};
              uint32_t ref[4]{};
              if (draw.pixel.upload) std::memcpy(ref, draw.pixel.upload + 30 * 16, sizeof(ref));
              const bool unused = std::all_of(ref, ref + 4, [](uint32_t id) { return id == 0x477fff1au; });
              nx::Compared(uncut ? "joint-intact" : "joint-cuts", checks[uncut],
                           joints && draw.pixel.upload && entry.geometry->skinned && !paired &&
                           !std::memcmp(joints, ref, sizeof(ref)) && unused == uncut &&
                           FindIntactShadow(key));
              static thread_local uint64_t colorChecks[2]{};
              if (uncut)
                nx::Compared(intact ? "joint-albedo" : "joint-albedo-fallback", colorChecks[intact],
                             unused && shadow && !use);
            }
#endif
          }
          auto useColor = [&](RenderPipeline* program) {
            using Path = PipelineEntry::ColorPath;
            if (use) {
              if (entry.colorPath == Path::Intact) {
                if (UseIntactMaterial(key, shared, draw.pixel)) return true;
                if (draw.pixel.joints() && UnormSource(shared, 0)) draw.ifUncut = program;
                return false;
              }
              return entry.colorPath == Path::Normal && UseNormalMaterial(key, shared, entry.unormSlot, draw.pixel);
            }
            return entry.colorPath == (shadow ? Path::Shadow : Path::Detail) &&
                   UseUnormPixel(key, shared, entry.unormSlot, shadow);
          };
          const auto view = [&](RenderPipeline* original, unsigned group) {
            if (!draw.boundedViewInputs || !entry.views || !original) return original;
            for (auto& program : (*entry.views)[group]) {
              if (program.original != original) continue;
              if (!nx::BoundedView::projection(key.vertexShader, draw.registers, project)) return original;
#ifdef NG2_NX_SMOKE
              if (nx::CompareNative()) {
                static uint64_t checks[3]{};
                uint32_t rows[69 * 4]{};
                if (draw.uploaded) std::memcpy(rows, draw.uploaded, sizeof(rows));
                const auto slot = nx::GeometryVertex::viewOffset(paired, group != 0) + unsigned(group == 2);
                nx::Compared("bounded-view", checks[group], draw.uploaded && !draw.pose &&
                    !entry.geometry->skinned && entry.geometry->programs[slot].size &&
                    nx::BoundedView::accepts(key.vertexShader, rows) &&
                    nx::BoundedView::scalarProjection(key.vertexShader, rows, project) &&
                    (group ? curve : !(points & ~draw.excludedLights)));
              }
#endif
              if (nx::perfEnabled) g_pipelineStats.viewInputs[group] += draw.boundedViewInputs;
              if (group && draw.excludedLights) {
                draw.inactivePoints = nx::BoundedView::inactivePoints(
                    key.vertexShader, key.pixelShader, group, points, draw.excludedLights);
                if (nx::perfEnabled && draw.inactivePoints) {
                  auto& total = group == 1 ? g_pipelineStats.lowPointInputs : g_pipelineStats.lastPointInputs;
                  total += draw.boundedViewInputs;
                }
              }
              if (draw.sameUV && program.sharedUV) {
                // The material path folded out the receiver. Its shorter
                // RGB product needs both unit-range samples on every
                // draw, independently of sharing the base and specular.
                if (use) {
                  const bool valid = UnormSource(shared, 1) && DetailBase(shared);
                  if (nx::perfEnabled) {
                    auto& inputs = valid ? g_pipelineStats.materialDetailInputs : g_pipelineStats.materialDetailFallback;
                    inputs += draw.boundedViewInputs;
                  }
                  if (!valid) return program.bounded.get();
                }
                const bool sample = program.sharedDetail && shared.textureIndices[0][0] &&
                    shared.textureIndices[0][0] == shared.textureIndices[0][2] &&
                    shared.samplerIndices[0] == shared.samplerIndices[2];
#ifdef NG2_NX_SMOKE
                if (nx::CompareNative()) {
                  static uint64_t checks[2]{};
                  const auto* stream = ShadowRead(nx::InstanceVertex::streamAddress(shared.vertexFetch[95][0]),
                                                 nx::InstanceVertex::streamSize(shared.vertexFetch[95][1]));
                  bool valid = draw.stride == 28 && key.vertexShader == nx::BoundedView::detail &&
                      (shared.booleans[0] & 12u) == 8u &&
                      nx::MaterialPixel::unormEligible(key.alphaTest, key.samples, key.alphaToCoverage);
                  valid &= use == (&program == &(*entry.views)[group][1]);
                  if (use) {
                    static thread_local uint64_t materials;
                    nx::Compared("material-detail", materials, valid && key.pixelShader == 0xf7bec68d4b861b81ULL &&
                                 UnormSource(shared, 1));
                  }
                  for (unsigned i = 2; i < inputs && valid; ++i) {
                    const auto a = nx::StripBlocks::index(draw.indices, i-2);
                    const auto b = nx::StripBlocks::index(draw.indices, i-1);
                    const auto c = nx::StripBlocks::index(draw.indices, i);
                    if (a == 65535 || b == 65535 || c == 65535 || a == b || a == c || b == c) continue;
                    for (auto id : {a,b,c}) {
                      const auto* p = stream + (draw.base + id) * 28;
                      if (draw.grayAmbient) {
                        const uint32_t n = (uint32_t(p[12]) << 24) | (p[13] << 16) | (p[14] << 8) | p[15];
                        valid &= n && (n % 2048) != 1024 && ((n >> 11) % 2048) != 1024 && (n >> 22) != 512;
                      }
                      auto half = [&](unsigned j) { return unsigned(p[j])*256u + p[j+1]; };
                      for (unsigned j : {16u,18u}) {
                        const auto value = half(j);
                        valid &= value == half(j+8) && (value & 0x7fffu) < 0x7c00 && value != 0x8000;
                      }
                    }
                  }
                  nx::Compared(sample ? "shared-detail" : "shared-uv", checks[sample], valid);
                }
#endif
                if (nx::perfEnabled) {
                  g_pipelineStats.sharedUVInputs += draw.boundedViewInputs;
                  if (sample) {
                    ++g_pipelineStats.sharedDetailDraws;
                    g_pipelineStats.sharedDetailInputs += draw.boundedViewInputs;
                  }
                }
                if (draw.middleFog && nx::BoundedView::positiveSpecular(draw.registers)) {
                  // Preserve the existing middle-fog program on any failed
                  // normal, ambient or optional pipeline check.
                  auto* gray = draw.grayAmbient ? (sample ? program.grayDetail : program.grayUV).get() : nullptr;
                  auto* mid = gray ? gray : (sample ? program.middleDetail : program.middleUV).get();
                  if (mid) draw.fogVersion = g_fogSteps.prepare(draw.registers, RoundTowardZero());
                  if (draw.fogVersion) {
                    auto* selectedView = &program;
                    // The low program reads only two packed light records.
                    // A high pair may use it only with the very same PS path,
                    // shadow interface, fog proof and UV sampling decision.
                    if (group == 1) draw.lightSlots = nx::LightPair::low;
                    if (group == 2 && draw.excludedLights &&
                        (key.pixelShader == 0xea0d6bca49ac35f4ULL || key.pixelShader == 0xf7bec68d4b861b81ULL)) {
                      const auto live = nx::LightPair::select(points, draw.excludedLights);
                      const unsigned path = use ? 1u : 3u;
                      if (live && &program == &(*entry.views)[2][path]) {
                        auto& low = (*entry.views)[1][path];
                        auto* selected = gray ? (sample ? low.grayDetail : low.grayUV).get() :
                                                (sample ? low.middleDetail : low.middleUV).get();
                        if (selected) {
                          draw.lightSlots = uint8_t(live);
                          mid = selected;
                          selectedView = &low;
                          if (nx::perfEnabled) {
                            g_pipelineStats.packedLights += draw.boundedViewInputs;
                            if (std::has_single_bit(live)) g_pipelineStats.packedSingle += draw.boundedViewInputs;
                          }
                        }
                      }
                    }
#ifdef NG2_NX_SMOKE
                    if (nx::CompareNative()) {
                      static thread_local uint64_t verified;
                      bool valid = draw.uploaded && nx::DirectionalLight::positiveRGB(key.vertexShader) &&
                                   !nx::DirectionalLight::diffuseOnly(key.vertexShader);
                      if (draw.uploaded) {
                        uint32_t spec[3];
                        std::memcpy(spec, draw.uploaded + 67*16, sizeof(spec));
                        for (const auto lane : spec) valid &= lane >= 0x00800000u && lane < 0x7f800000u;
                      }
                      if (gray && draw.uploaded) {
                        static thread_local uint64_t grayChecks;
                        for (unsigned r : {68u, 69u}) {
                          uint32_t rgb[3];
                          std::memcpy(rgb, draw.uploaded + r*16, sizeof(rgb));
                          valid &= rgb[0] == rgb[1] && rgb[0] == rgb[2] && (rgb[0] & 0x7fffffffu) < 0x7f800000u;
                        }
                        for (unsigned r = 68; r <= 73; ++r) {
                          if (r == 70) continue;
                          uint32_t values[4];
                          std::memcpy(values, draw.uploaded + r*16, sizeof(values));
                          for (unsigned j = 0; j < 3; ++j) {
                            const auto bits = values[j] & 0x7fffffffu;
                            valid &= bits <= 0x47800000u && (r == 69 || bits >= 0x27800000u);
                          }
                        }
                        nx::Compared("gray-ambient", grayChecks, valid);
                      }
                      nx::Compared("positive-specular", verified, valid);
                    }
                    if (auto* trace = g_meshTrace.file()) {
                      const auto addr = nx::InstanceVertex::streamAddress(shared.vertexFetch[95][0]);
                      const auto bytes = nx::InstanceVertex::streamSize(shared.vertexFetch[95][1]);
                      const auto* range = FindLiveRange((uint64_t(addr) << 32) | bytes);
                      const bool clean = range && !range->late && !range->dynamic &&
                          range->changedFrame < g_frameCount && !g_frameMemExport &&
                          !g_exportedGuestMemory && !OverlapsLateCopy(addr, bytes);
                      std::fprintf(trace, "%llu,%u,%u,%u,%u,%u,%u,%u,%u,%llu,%u,%u\n",
                                   static_cast<unsigned long long>(g_frameCount + 1), addr, bytes,
                                   unsigned(draw.stride), unsigned(draw.base), unsigned(draw.minimum),
                                   unsigned(draw.maximum), unsigned(draw.boundedViewInputs), unsigned(gray != nullptr),
                                   static_cast<unsigned long long>(range ? range->changedFrame : 0),
                                   unsigned(clean), unsigned(sample));
                    }
#endif
                    if (nx::perfEnabled) {
                      g_pipelineStats.middleUVInputs += draw.boundedViewInputs;
                      if (gray) g_pipelineStats.grayInputs += draw.boundedViewInputs;
                    }
                    if (gray && draw.stride == nx::StaticUV::srcStride && draw.indices &&
                        draw.skinOffset == nx::SkinStream::miss && !draw.pose && !draw.palette) {
                      auto* native = (sample ? selectedView->nativeDetail : selectedView->nativeUV).get();
                      if (native) {
                        // The same synchronized index and vertex ranges were validated
                        // before boundedViewInputs was set. Preserve the original
                        // pipeline until every byte of the new binding is available.
                        const auto addr = nx::InstanceVertex::streamAddress(shared.vertexFetch[95][0]);
                        const auto bytes = nx::InstanceVertex::streamSize(shared.vertexFetch[95][1]);
                        const auto range = nx::StaticUV::Key::range(addr, bytes, draw.base, draw.minimum, draw.maximum);
                        unsigned written;
                        DrawCost<DrawCosts::UV> uvCost;
                        draw.uvOffset = g_nativeUV.cache.lookup(g_frameCount, g_frame, range, g_shadowStamp,
                            ShadowUnchanged, ShadowRead, [] { return g_nativeUV.map(); }, written);
                        uvCost.stop();
                        if (nx::perfEnabled) g_pipelineStats.nativeUVWritten += written;
                        if (draw.uvOffset != nx::StaticUV::miss) {
#ifdef NG2_NX_SMOKE
                          if (nx::CompareNative()) {
                            static thread_local uint64_t checks;
                            bool valid = range.count && draw.uvOffset + range.count * nx::StaticUV::stride <=
                                nx::StaticUV::capacity && !g_frameMemExport && !g_exportedGuestMemory;
                            const auto* src = ShadowRead(range.address, range.bytes());
                            const auto* dst = g_nativeUV.mapped + draw.uvOffset;
                            for (unsigned i = 0; valid && i < range.count; ++i) {
                              for (unsigned j = 0; j < 24; ++j)
                                valid &= dst[j] == src[j ^ (j < 16 ? 3u : 1u)];
                              src += nx::StaticUV::srcStride;
                              dst += nx::StaticUV::stride;
                            }
                            nx::Compared("static-uv", checks, valid);
                          }
#endif
                          if (nx::perfEnabled) {
                            g_pipelineStats.nativeUVInputs += draw.boundedViewInputs;
                            ++g_pipelineStats.nativeUVDraws;
                          }
                          mid = native;
                        }
                      }
                    }
                    return mid;
                  }
                }
                return (sample ? program.sharedDetail : program.sharedUV).get();
              }
              return program.bounded.get();
            }
            return original;
          };
          if (distant) {
            if (nx::perfEnabled) {
              g_pipelineStats.pointInputs += inputs;
              g_pipelineStats.pointUsed[0] += inputs;
            }
            if (entry.unormPoints[0] && useColor(entry.unormPoints[0].get()))
              return view(entry.unormPoints[0].get(), 0);
            return view(shadow && entry.pointShadows[0] ? entry.pointShadows[0].get() : zero.get(), 0);
          }
          // Only after useColor has validated the unshadowed light
          // constants and both textures. IDs can change between draws.
          auto selectNormal = [&](RenderPipeline* fallback) {
            if (!entry.intactNormals) return fallback;
            auto* program = (curve ? entry.intactNormals->curve : entry.intactNormals->fog)[variant].get();
            if (!program) return fallback;
            const auto* ids = draw.pixel.joints();
            const bool empty = nx::ShadowPixel::intact(ids);
            if (!empty) draw.ifUncut = program;
            if (nx::perfEnabled) {
              ++g_pipelineStats.normalJointTests;
              g_pipelineStats.normalJointUsed += empty;
            }
#ifdef NG2_NX_SMOKE
            if (nx::CompareNative()) {
              static thread_local uint64_t checks[2]{};
              uint32_t ref[4]{};
              if (draw.pixel.upload) std::memcpy(ref, draw.pixel.upload + 30 * 16, sizeof(ref));
              const bool unused = std::all_of(ref, ref + 4, [](uint32_t id) { return id == 0x477fff1au; });
              nx::Compared(empty ? "normal-intact" : "normal-cuts", checks[empty],
                           ids && draw.pixel.upload && !std::memcmp(ids, ref, sizeof(ref)) && empty == unused &&
                           use && paired && !shadow && !entry.unormSlot && entry.geometry->skinned &&
                           !(shared.booleans[4] & 3) && entry.colorPath == PipelineEntry::ColorPath::Normal &&
                           nx::MaterialPixel::intactNormal(key.vertexShader, key.pixelShader) < g_unormPixels.size());
            }
#endif
            return empty ? program : fallback;
          };
          if (curve) {
            if (nx::perfEnabled) g_pipelineStats.curveUsed += inputs;
#ifdef NG2_NX_SMOKE
            if (nx::CompareNative()) {
              static thread_local uint64_t checks[2]{};
              const auto offset = paired ? nx::GeometryVertex::curveOffset : nx::GeometryVertex::curveFullOffset;
              nx::Compared(paired ? "curve-paired" : "curve-full", checks[paired],
                           entry.geometry->programs[variant + offset].size && curveBase);
            }
#endif
            // Variant 0 retains the original predicates for lights 0 and 1.
            // Fold only slots 2 and 3 when both are disabled or provably
            // outside the strip. Keep the paired/full fragment interface,
            // shadow selection and texture guards of this draw.
            if (variant == 1 && !(points & ~draw.excludedLights & 12u) && !draw.pose &&
                !entry.geometry->skinned && !intact && !draw.ifUncut && !entry.intactNormals) {
              const auto& low = (use ? entry.curveMaterials : shadow ? entry.curveShadows : entry.curve)[0];
              if (low) {
#ifdef NG2_NX_SMOKE
                if (nx::CompareNative()) {
                  static uint64_t checks;
                  const auto offset = paired ? nx::GeometryVertex::curveOffset : nx::GeometryVertex::curveFullOffset;
                  nx::Compared("short-curve", checks, entry.geometry->programs[offset].size &&
                      (points == 7 || points == 15) && (draw.excludedLights & 12u) == (points & 12u) &&
                      profile->select(shared.booleans[0] & ~0x1800u, shared.vertexFetch[94][1],
                                      shared.vertexFetch[95][1]) == 0);
                }
#endif
                if (nx::perfEnabled) g_pipelineStats.shortCurveInputs += inputs;
                if (entry.unormCurve[0] && useColor(entry.unormCurve[0].get())) return view(entry.unormCurve[0].get(), 1);
                return view(low.get(), 1);
              }
            }
            if (entry.unormCurve[variant] && !intact && useColor(entry.unormCurve[variant].get()))
              return view(selectNormal(entry.unormCurve[variant].get()), variant + 1);
            if (intact) return entry.curveIntact[variant].get();
            return view(shadow ? entry.curveShadows[variant].get() : curveBase.get(), variant + 1);
          }
          const auto& fog = (use ? entry.fogMaterials : (shadow ? entry.fogShadows : entry.fog))[variant];
          if (fog) {
            const auto* ramps = draw.registers + 43 * 4;
            const bool fast = bounded && nx::InstanceFog::ramps(ramps);
#ifdef NG2_NX_SMOKE
            if (nx::CompareNative()) {
              static thread_local uint64_t checks[2][2]{};
              uint32_t ref[16];
              std::memcpy(ref, draw.uploaded + 43 * 16, sizeof(ref));
              const auto offset = paired ? nx::GeometryVertex::fogOffset : nx::GeometryVertex::fogFullOffset;
              nx::Compared(fast ? (paired ? "mesh-fog-paired" : "mesh-fog-full") :
                                  (paired ? "mesh-base-paired" : "mesh-base-full"),
                           checks[fast][paired], !std::memcmp(ref, ramps, sizeof(ref)) &&
                           (bounded && nx::InstanceFog::ramps(ref)) == fast && entry.geometry->programs[variant + offset].size);
            }
#endif
            if (fast) {
              using G = nx::GeometryVertex;
              const bool uncut = intact && entry.intactFogShadows[variant];
              const auto& options = use ? entry.pointMaterials : uncut ? entry.pointIntact :
                                    shadow ? entry.pointShadows : entry.pointBase;
              const auto lights = G::pointIndex(shared.booleans[0], variant);
              const auto index = lights == 1 && options[G::darkPoint] ?
                                     G::pointColor(lights, draw.registers) : lights;
              auto* fixed = index < options.size() ? options[index].get() : nullptr;
              if (nx::perfEnabled) {
                g_pipelineStats.pointInputs += inputs;
                if (fixed) g_pipelineStats.pointUsed[index] += inputs;
              }
#ifdef NG2_NX_SMOKE
              if (nx::CompareNative()) {
                static thread_local uint64_t checks[G::pointCount + 1]{};
                constexpr const char* names[] = {"point-none", "point-one", "point-dark", "point-dynamic"};
                if (lights == 1 && options[G::darkPoint]) {
                  uint32_t rgb[3];
                  std::memcpy(rgb, draw.uploaded + 100 * 16, sizeof(rgb));
                  const bool empty = std::all_of(rgb, rgb + 3, [](uint32_t x) {
                    return (x & 0x7fffffffu) < 0x00800000u;
                  });
                  static thread_local uint64_t n{};
                  nx::Compared("point-color", n, (index == G::darkPoint) == empty &&
                               !std::memcmp(rgb, draw.registers + 100 * 4, sizeof(rgb)));
                }
                const auto k = fixed ? index : G::pointCount;
                const auto bits = shared.booleans[0] & 0x1e00;
                nx::Compared(names[k], checks[k], !fixed ||
                             (!variant && bits == (k ? 512u : 0u) &&
                              entry.geometry->programs[G::pointOffset(paired, k)].size));
              }
#endif
              if (entry.unormFog[variant] && !uncut) {
                const auto& pixel = fixed ? entry.unormPoints[index] : entry.unormFog[variant];
                if (pixel && useColor(pixel.get())) {
                  if (!fixed) return selectNormal(pixel.get());
                  return index ? pixel.get() : view(pixel.get(), 0);
                }
              }
              if (fixed) return index ? fixed : view(fixed, 0);
              return uncut ? entry.intactFogShadows[variant].get() : fog.get();
            }
          }
          if (intact) return entry.intactShadows[variant].get();
          return shadow ? entry.shadows[variant].get() : light.get();
        }
        // An unusual light direction, fog ramp or projection requires
        // full vertex math. It says nothing about alpha, joint deletion,
        // texture formats or shadow coefficients. Recheck these per draw.
        if (draw.pose && entry.skinPixels) {
          const auto& p = *entry.skinPixels;
          if (nx::perfEnabled) ++g_pipelineStats.plainSkins;
          if (!use && p.shadow[variant] && UseShadowPixel(entry, key, shared, draw.pixel, draw.bank)) {
            if (nx::perfEnabled) ++g_pipelineStats.plainShadows;
            // A zero Z direction makes the regular directional shader
            // unsafe. The planar program only changes that product.
            // Preserve all existing fragment and joint-deletion choices.
            const auto projection = nx::ProjectionLight::profile(key.vertexShader);
            const bool plane = !variant && !points && p.planar && !paired && !three &&
                nx::DirectionalLight::eligible<true>(draw.registers, true, false, true) &&
                projection.eligible(draw.registers, project);
#ifdef NG2_NX_SMOKE
            if (plane && nx::CompareNative()) {
              static thread_local uint64_t checks;
              uint32_t ref[79 * 4]{};
              if (draw.uploaded) std::memcpy(ref, draw.uploaded, sizeof(ref));
              nx::Compared("planar-skin", checks, draw.uploaded && entry.geometry->skinned &&
                  entry.geometry->programs[nx::GeometryVertex::planarOffset].size &&
                  projection.first == 29 && projection.scalar(ref, project) &&
                  nx::DirectionalLight::scalar<true>(ref, true, false, true) &&
                  !nx::DirectionalLight::scalar(ref, true, false, true));
            }
#endif
            if (plane && nx::perfEnabled) {
              ++g_pipelineStats.planarSkins;
              g_pipelineStats.planarInputs += inputs;
            }
            if (p.shadowIntact[variant] && UnormSource(shared, 0)) {
              auto* intact = plane && p.planarIntact ? p.planarIntact.get() : p.shadowIntact[variant].get();
              if (nx::ShadowPixel::intact(draw.pixel.joints())) {
                if (nx::perfEnabled) ++g_pipelineStats.plainIntact;
                return intact;
              }
              draw.ifUncut = intact;
            }
            return plane ? p.planar.get() : p.shadow[variant].get();
          }
          if (use && p.material[variant]) {
            using Path = PipelineEntry::ColorPath;
            const bool normal = entry.colorPath == Path::Normal;
            const bool fast = normal ? UseNormalMaterial(key, shared, entry.unormSlot, draw.pixel) :
                entry.colorPath == Path::Intact && UseIntactMaterial(key, shared, draw.pixel);
            if (!fast && entry.colorPath == Path::Intact && draw.pixel.joints() && UnormSource(shared, 0))
              draw.ifUncut = p.material[variant].get();
            if (fast) {
              if (nx::perfEnabled) ++g_pipelineStats.plainMaterials;
              if (normal && p.normalIntact[variant] && nx::ShadowPixel::intact(draw.pixel.joints())) {
                if (nx::perfEnabled) ++g_pipelineStats.plainIntact;
                return p.normalIntact[variant].get();
              }
              if (normal) draw.ifUncut = p.normalIntact[variant].get();
              return p.material[variant].get();
            }
          }
        }
        // Keep the full vertex program when lighting specialization
        // fails. Only the sampled detail format controls this pixel path.
        if (!use && entry.unormMesh[variant] && UseUnormPixel(key, shared, 1))
          return entry.unormMesh[variant].get();
        return use ? material.get() : entry.specialized[variant].get();
      }
      if (selected) return selected;
    }
    if (key.pixelShader == nx::FocusPixel::pixel && key.vertexShader == nx::FocusPixel::vertex) {
      const bool fast = entry.material && nx::NativeEnabled() && nx::FocusPixel::eligible(draw.pixel);
#ifdef NG2_NX_SMOKE
      if (nx::CompareNative() && fast) {
        static thread_local uint64_t checks;
        bool copied = draw.pixel.upload != nullptr;
        for (unsigned i : {27u, 29u, 30u})
          copied = copied && !std::memcmp(draw.pixel.values + 4*i, draw.pixel.upload + 16*i, 16);
        nx::Compared("focus-ramp", checks, copied && key.primitive == uint32_t(xenos::PrimitiveType::kRectangleList));
      }
#endif
      if (nx::perfEnabled) {
        ++g_pipelineStats.focusTests;
        g_pipelineStats.focusUsed += fast;
      }
      if (fast && g_focusHistory.wanted(g_frameCount)) draw.focusMirror = entry.focusMirror.get();
      return fast ? entry.material.get() : entry.base.get();
    }
    auto* selected = SelectMaterial(entry, key, shared, draw.bank);
#ifdef NG2_NX_SMOKE
    if (nx::CompareNative() && entry.exposure && selected == entry.exposure.get()) {
      static uint64_t checks;
      uint32_t scale = 0;
      if (draw.pixel.upload) std::memcpy(&scale, draw.pixel.upload + 15 * 16 + 4, sizeof(scale));
      const float gain = std::bit_cast<float>(scale);
      nx::Compared("bloom-product", checks, draw.bank && scale == draw.bank->Words(0x1780 + 15 * 16)[1] &&
                   !shared.swappedTexcoords && std::isnormal(gain));
    }
#endif
    if (entry.stripStream && !draw.pose && selected && selected != entry.base.get()) {
      // Screen distortion uses the same stride but a different set of
      // varyings. Keep the selected pixel shader and its derivative rules.
      if (entry.distortGreater) {
        if (selected != entry.distortGreater.get() ||
            !nx::AlphaGreater::stripColor(draw.registers, true) || !bindStream(20)) return selected;
        if (nx::perfEnabled) {
          ++g_pipelineStats.distortStream;
          g_pipelineStats.distortInputs += inputs;
        }
        // Both clamping and a black border preserve zero RGB. The
        // original shader still handles all other sampler/source pairs.
        const auto image = shared.textureIndices[0][0];
        const auto sampler = shared.samplerIndices[0];
        const bool black = entry.blackDistortion && !shared.swappedTexcoords &&
                           image < g_blackMask.size() && g_blackMask[image] &&
                           sampler < g_rimSampler.size() && (g_rimSampler[sampler] || g_momentSampler[sampler]);
#ifdef NG2_NX_SMOKE
        if (nx::CompareNative()) {
          static thread_local uint64_t checks;
          if (black) {
            static thread_local uint64_t hits;
            nx::Compared("distortion-black", hits, UnormSource(shared, 0) && !shared.swappedTexcoords &&
                         selected == entry.distortGreater.get() && nx::AlphaGreater::stripColor(draw.registers, true));
          }
          nx::Compared("distortion-input", checks, draw.stride == 20 && shared.alphaFunc == 4 &&
                       nx::AlphaGreater::distortion(key.vertexShader, key.pixelShader) && draw.checkedStripScale(200) &&
                       nx::GeometryVertex::valid(shared.vertexFetch[95]) &&
                       key.primitive == uint32_t(xenos::PrimitiveType::kTriangleStrip));
        }
#endif
        return black ? entry.blackDistortion.get() : entry.stripStream.get();
      }
      const bool unorm = selected == entry.unormPlain.get();
      const bool plain = unorm || selected == entry.stripNoFog.get();
      auto* stream = plain ? entry.stripPlainStream.get() : entry.stripStream.get();
      // A single verified mip and a wrapping sampler exclude zero taps,
      // including at the UV seam. Keep the original unorm path for any
      // other view, descriptor overwrite, or change in sampling mode.
      const auto positive = [&] {
        const auto image = shared.textureIndices[0][0], sampler = shared.samplerIndices[0];
        return image < g_positiveRGB.size() && g_positiveRGB[image] &&
               sampler < g_wrapSampler.size() && g_wrapSampler[sampler] && shared.alphaThreshold >= 0.f;
      };
      if (unorm && entry.unormPlainStream) stream = entry.unormPlainStream.get();
      const bool lit = nx::AlphaGreater::litStrip(key.vertexShader, key.pixelShader);
      const bool allowed = lit ? nx::AlphaGreater::litFlags(shared.booleans[0]) :
                                 nx::AlphaGreater::stripScroll(shared.booleans[0], draw.registers) &&
                                 nx::AlphaGreater::stripColor(draw.registers, false);
      if (stream && (plain || selected == entry.greater.get()) && allowed && bindStream(20)) {
        if (nx::perfEnabled) ++g_pipelineStats.particleStream;
        if (lit && entry.stripLights && draw.registers) {
          // The strip evaluates the full quadratic on all four lights.
          // Allow negative linear terms only with a positive lower bound.
          const bool shorter = nx::DirectionalLight::points(draw.registers, 15, true).bounded &&
                               nx::DirectionalLight::eligible(draw.registers, false, false, false);
          if (nx::perfEnabled) {
            ++g_pipelineStats.stripLightTests;
            g_pipelineStats.stripLightUsed += shorter;
          }
#ifdef NG2_NX_SMOKE
          if (nx::CompareNative()) {
            static thread_local uint64_t checks[2]{};
            uint32_t ref[108 * 4];
            if (draw.uploaded) {
              std::memcpy(ref + 71 * 4, draw.uploaded + 71 * 16, 8 * 16);
              std::memcpy(ref + 96 * 4, draw.uploaded + 96 * 16, 12 * 16);
            }
            nx::Compared(shorter ? "strip-light-bounded" : "strip-light-general", checks[shorter],
                         draw.uploaded && !std::memcmp(ref + 71 * 4, draw.registers + 71 * 4, 8 * 16) &&
                         !std::memcmp(ref + 96 * 4, draw.registers + 96 * 4, 12 * 16) &&
                         shorter == (nx::DirectionalLight::scalar(ref, false, false, false) &&
                                     GeometryDraw::boundedPoint(ref, 0, true) &&
                                     GeometryDraw::boundedPoint(ref, 1, true) &&
                                     GeometryDraw::boundedPoint(ref, 2, true) &&
                                     GeometryDraw::boundedPoint(ref, 3, true)));
          }
#endif
          if (shorter) stream = entry.stripLights.get();
        }
#ifdef NG2_NX_SMOKE
        if (nx::CompareNative()) {
          static thread_local uint64_t checks[4]{};
          const bool fade = key.pixelShader == 0x8c68b792aaddd9f8ULL;
          const unsigned i = plain ? 0 : fade ? 1 : lit ? 3 : 2;
          const uint32_t flags = shared.booleans[0];
          const bool scroll = shared.booleans[0] & 4;
          const bool lighting = !lit || ((flags & 2) && !scroll && ((flags >> 5) & 15) == 7 &&
                                         ((flags >> 9) & 15) == 15 && !fade);
          constexpr const char* names[]{"strip-input-plain", "strip-input-fade", "strip-input-tint", "strip-input-lit"};
          nx::Compared(names[i], checks[i], shared.alphaFunc == 4 && lighting &&
                       (lit || draw.checkedStripScale(201)) &&
                       key.vertexShader == (lit ? 0x683d2523aedf6e8eULL : 0x192d3813b5783765ULL) &&
                       (fade || key.pixelShader == 0xc7f64b7edffa560eULL) &&
                       plain == (entry.stripNoFog && fade && !(flags & 2)) && draw.stride == 20 &&
                       (!scroll || (draw.uploaded && !std::memcmp(draw.uploaded + 80 * 16,
                                                                  draw.registers + 80 * 4, 8))));
        }
#endif
        // Keep the lighting variant and original stream layout. The
        // no-fog path uses a different pixel interface.
        if (unorm && entry.positivePlain && positive()) {
#ifdef NG2_NX_SMOKE
          if (nx::CompareNative()) {
            static thread_local uint64_t checks;
            nx::Compared("strip-positive", checks, stream == entry.unormPlainStream.get() &&
                         !shared.swappedTexcoords && UnormSource(shared, 0) && shared.alphaFunc == 4 &&
                         key.pixelShader == 0x8c68b792aaddd9f8ULL && !(shared.booleans[0] & 2));
          }
#endif
          return entry.positivePlain.get();
        }
        if (entry.rampStrip && !plain && (!lit || stream == entry.stripLights.get())) {
          const bool fade = nx::AlphaGreater::stripPair(key.vertexShader, key.pixelShader);
          const auto fog = draw.particleFog(shared.booleans[0], false, fade, bool(entry.coloredStrip));
          if (fog == nx::InstanceFog::Particle::simple) return entry.rampStrip.get();
          if (fog == nx::InstanceFog::Particle::colored) {
            // The pixel program reads this draw's +0 word for its first RGB product.
            if (entry.unormColoredStrip && !shared.swappedTexcoords && UnormSource(shared, 0)) {
#ifdef NG2_NX_SMOKE
              if (nx::CompareNative()) {
                static thread_local uint64_t checks;
                nx::Compared("strip-unorm-tint", checks, !fade && shared.alphaFunc == 4 &&
                             key.pixelShader == 0xc7f64b7edffa560eULL && key.samples == 1 &&
                             !key.alphaToCoverage && draw.stride == 20 && (shared.booleans[0] & 2));
              }
#endif
              if (entry.positiveTint && positive()) {
#ifdef NG2_NX_SMOKE
                if (nx::CompareNative()) {
                  static thread_local uint64_t checks;
                  nx::Compared("tint-positive", checks, !fade && key.pixelShader == 0xc7f64b7edffa560eULL &&
                               g_wrapSampler[shared.samplerIndices[0]] && shared.alphaFunc == 4);
                }
#endif
                return entry.positiveTint.get();
              }
              return entry.unormColoredStrip.get();
            }
            return entry.coloredStrip.get();
          }
        }
        return stream;
      }
    }
    if (entry.particles && selected == entry.greater.get()) {
      draw.particles = entry.particles.get();
      // A batch can only grow when its pipeline matches. Check each
      // draw's c20 before allowing it to join the specialized batch.
      if (entry.unormBatch && draw.packedQuad && draw.pixel.live == nx::ColorRegister::bit && draw.pixel.values) {
        const auto* rgba = draw.pixel.values + nx::ColorRegister::index * 4;
        // The fade PS uses the zero swap mask as a +0.0 FFMA addend.
        const bool fade = key.pixelShader == nx::ColorRegister::color;
        const bool use = nx::ColorRegister::normalized(rgba, std::bit_cast<uint32_t>(shared.alphaThreshold)) &&
                         (!fade || !shared.swappedTexcoords) && UnormSource(shared, 0);
#ifdef NG2_NX_SMOKE
        if (nx::CompareNative() && use) {
          static thread_local uint64_t checks[2]{};
          float c[4];
          std::memcpy(c, rgba, sizeof(c));
          const auto unit = [](float v) { return v >= std::numeric_limits<float>::min() && v <= 1.0f; };
          const auto rgb = [&](float v) { return unit(v) || std::bit_cast<uint32_t>(v) == 0; };
          nx::Compared(fade ? "particle-unorm-fade" : "particle-unorm-tint", checks[fade],
                       (!fade || !shared.swappedTexcoords) &&
                       key.vertexShader == nx::ColorRegister::world && (fade || key.pixelShader == nx::ColorRegister::tint) &&
                       shared.alphaFunc == 4 && unit(shared.alphaThreshold) && unit(c[3]) &&
                       rgb(c[0]) && rgb(c[1]) && rgb(c[2]) &&
                       (!draw.pixel.upload || !std::memcmp(draw.pixel.upload + nx::ColorRegister::offset, rgba, 16)));
        }
#endif
        if (use) {
          if (nx::perfEnabled) ++g_pipelineStats.particleUnorm;
          draw.stride = kQuadStride;
          // Both forms must use the same ramp. A change of pipeline or
          // fog constants terminates the previous batch.
          if (entry.rampBatch) {
            const bool allowColored = entry.coloredBatch && (!entry.pairedBatch || entry.pairedColored);
            const auto fog = draw.particleFog(shared.booleans[0], true, fade, allowColored);
            if (fog != nx::InstanceFog::Particle::generic) {
              const bool colored = fog == nx::InstanceFog::Particle::colored;
              draw.particles = colored ? entry.coloredBatch.get() : entry.rampBatch.get();
              draw.paired = colored ? entry.pairedColored.get() : entry.pairedRamp.get();
              return colored ? entry.coloredQuad.get() : entry.rampQuad.get();
            }
          }
          draw.particles = entry.unormBatch.get();
          draw.paired = entry.pairedBatch.get();
          return entry.unormParticle.get();
        }
      }
    }
    return selected;
#else
    return entry.base.get();
#endif
  }
  ListPipeline(hash, key);
  if (REXCVAR_GET(async_pipelines) && !g_pipelineWorkers.threads.empty()) {
    AskForPipeline(hash, key, vertexShader, pixelShader);
    return nullptr;  // the draw is left out until it's made
  }
  MakeTimer made(g_frameStats.pipelines, g_frameStats.pipelineNs);
  auto& pipeline = g_pipelines[hash].base;
  pipeline = MakePipeline(key, vertexShader, pixelShader);
  return pipeline.get();
}

// A draw with everything captured, ready to record.
struct DrawRecord {
  RenderPipeline* pipeline = nullptr;
  bool memExport = false;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  bool solidFilter = false;
#endif
  HostTexture* targets[4] = {};
  uint32_t targetCount = 0;
  HostTexture* depth = nullptr;
  RenderViewport viewport;
  RenderRect scissor;
  uint64_t pushConstants[3] = {};
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  const uint8_t* bindingWords = nullptr;
  uint64_t palette = 0;
  uint32_t vertexAddress = 0, vertexExtent = 0, vertexStride = 0;
  bool reuseVertex = false;
  bool compactWords = false;
  RenderBuffer* instanceBuffer = nullptr;
  uint64_t instanceOffset = 0;
  uint16_t meshBytes = 0, meshSlot = nx::InstanceMeshes::miss;
  bool indirect = false;
  bool blended = false, rigid = false, stationary = false, quad = false;
  bool staticStrip = false;
  nx::OpaqueSpan opaque;
  uint16_t restToken = 0;
#ifdef NG2_NX_SMOKE
  const uint8_t* sharedData = nullptr;
  uint64_t sharedHash = 0, meshHash = 0;
  uint32_t meshDataBytes = 0;
  const uint8_t* packedColor = nullptr;
  std::array<uint32_t, 4> expectedColor{};
#endif
#endif
  bool blendConstants = false;  // the pipeline takes them per draw
  float blendColor[4] = {};     // RB_BLEND_RED, GREEN, BLUE, ALPHA
  bool indexed = false;
  std::optional<RenderIndexBufferView> indexView;
  uint32_t drawCount = 0;
  uint32_t instanceCount = 1;
  uint32_t startVertex = 0;
  uint64_t vertexShader = 0, pixelShader = 0;  // hashes, for NG2_PROFILE=2
};

#ifdef NG2_NX_SMOKE
uint64_t ConstantSnapshotHash(const uint8_t* data, bool instanced) {
  if (!instanced) return XXH3_64bits(data, sizeof(SharedConstants));
  // The worker fills these mask pairs at Swap, potentially while the
  // render thread is checking the other bytes. Never race that write.
  constexpr auto begin = nx::InstanceBounds::offset;
  constexpr auto end = begin + nx::InstanceBounds::maskBytes;
  return XXH3_64bits_withSeed(data + end, sizeof(SharedConstants) - end, XXH3_64bits(data, begin));
}
#endif

// BeginVertices / BeginIndexedVertices hand the game a pointer into the
// command ring and the game writes the data after the call: the draw is
// captured at Begin and recorded at the next hooked call.
struct InlineData {
  uint32_t vertexAddress = 0;  // guest virtual
  uint32_t vertexBytes = 0;
  uint32_t stride = 0;         // bytes
  uint32_t indexAddress = 0;   // guest virtual, 0 if not indexed
  uint32_t indexCount = 0;
  bool wideIndices = false;
  bool quadList = false;        // indexed quads (made triangles)
};
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
struct PictureWrite {
  uint32_t address = 0, bytes = 0;
  bool quad = false, pyramid = false;
  nx::SmallPass pass{};
  uint32_t uniformDescriptor = 0;
  RenderPipeline* mirror = nullptr;

  bool finish(DrawRecord& draw) const {
    if (!draw.targetCount) return false;
    if (!draw.targets[0]->savedColor && draw.targetCount == 1) return false;
    // Inline vertices are finalized by FlushPendingDraw. Inspect the exact
    // bytes submitted by SyncGuestMemory, never a second guest read.
    const bool ready = bytes && !OverlapsLateCopy(address, bytes);
    const bool full = ready && nx::fullPicture(ShadowRead(address, bytes), bytes, quad, pass.stride());
    for (unsigned i = 0; i < draw.targetCount; ++i) {
      auto* surface = draw.targets[i];
      if (!surface->savedColor) continue;
      const bool discard = full && (!i || pyramid);
      if (discard && uniformDescriptor && nx::shadowUV(ShadowRead(address, bytes), bytes)) {
        // The vertical source must still own precisely the horizontal
        // result being sampled. Never infer it from the depth clear.
        const bool horizontal = draw.pixelShader == nx::MaterialPixel::horizontal;
        const auto* uniform = horizontal ? DepthFor(*surface).saved.source : surface->savedColor;
        draw.solidFilter = uniform && uniform->descriptor == uniformDescriptor && uniform->uniformShadow &&
            uniform->layout == RenderTextureLayout::SHADER_READ && (horizontal || uniform->savedFor == surface);
#ifdef NG2_NX_SMOKE
        if (draw.solidFilter && nx::CompareNative()) {
          static uint64_t filled[2]{};
          uint32_t id;
          std::memcpy(&id, draw.sharedData, sizeof(id));
          nx::Compared(horizontal ? "clear-moments-h" : "clear-moments-v", filled[horizontal],
                       draw.targetCount == 1 && !draw.depth && !draw.memExport &&
                       !draw.startVertex && draw.drawCount == 6 && !draw.blended &&
                       uniform->descriptor == id && uniform != surface && surface->width == uniform->width &&
                       surface->height == uniform->height && nx::shadowSize(surface->width, surface->height) &&
                       surface->format == RenderFormat::R16G16_SNORM &&
                       uniform->format == (horizontal ? RenderFormat::D32_FLOAT_S8_UINT : RenderFormat::R16G16_SNORM));
        }
#endif
      }
#ifdef NG2_NX_SMOKE
      if (nx::CompareNative() && discard) {
        static uint64_t checks[5]{};
        const bool small = pass.kind != nx::SmallPass::None;
        const bool exposure = pyramid && surface->width == 1;
        const bool shape = small ? (draw.targetCount == 1 && !draw.depth && !draw.memExport &&
                                    draw.drawCount == (quad ? 6u : 3u) && !draw.startVertex &&
                                    pass.kind == nx::SmallPass::identify(draw.vertexShader, draw.pixelShader).kind &&
                                    pass.target(surface->width, surface->height, surface->format == RenderFormat::R32_FLOAT,
                                                surface->format == RenderFormat::R8G8B8A8_UNORM)) :
                           pyramid ? (draw.targetCount == 3 && surface->format == RenderFormat::R32_FLOAT &&
                                       nx::BrightnessTarget::valid(surface->width, surface->height)) :
                           quad ? nx::shadowSize(surface->width, surface->height) :
                                  nx::compositeTarget(surface->width, surface->height);
        nx::Compared(exposure ? "exposure-overwrite" : small ? "small-overwrite" :
                     pyramid ? "rgb-overwrite" : quad ? "filter-overwrite" : "composite-overwrite",
                     checks[exposure ? 4 : small ? 3 : pyramid ? 2 : unsigned(quad)],
                     surface->savedColor->savedFor == surface && shape &&
                     (!exposure || (nx::BrightnessTarget::matches(draw.pixelShader, 1) &&
                                    draw.drawCount == 6 && !draw.startVertex && !draw.depth && !draw.memExport)));
      }
#endif
      if (nx::perfEnabled && discard && pyramid) ++g_pipelineStats.rgbSwaps;
      if (nx::perfEnabled && discard && pass.kind != nx::SmallPass::None) {
        ++g_pipelineStats.smallSwaps;
        g_pipelineStats.focusOverwrites += pass.kind == nx::SmallPass::Focus;
      }
      RestoreSurface(*surface, discard);
    }
    return full;
  }
};
#endif
struct PendingDraw {
  DrawRecord record;
  InlineData data;
  float widen = 1.0f;  // the Options header's: x by this much from its left edge
  bool movie = false;  // a movie the game draws itself (a scroll's): 2D at other aspects
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  PictureWrite picture{};
  ParticleDraw* modulation = nullptr;
  bool testModulation = false;
#endif
};
std::optional<PendingDraw> g_pendingDraw;

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
// Only an immediately following full resolve can consume the extra export.
// Recheck the actual target, rectangle and ownership again at exchange.
bool MirrorResolve(uint32_t flags, uint32_t rect, uint32_t dest, uint32_t point) {
  if (flags || !dest || !g_pendingDraw || !g_pendingDraw->picture.mirror) return false;
  const auto fetch = ReadTextureFetch(dest);
  const nx::ResolveRegion area{1280, 720, fetch.size_2d.width + 1u, fetch.size_2d.height + 1u,
      rect ? guest::LoadS32(rect) : 0, rect ? guest::LoadS32(rect + 4) : 0,
      rect ? guest::LoadS32(rect + 8) : 1280, rect ? guest::LoadS32(rect + 12) : 720,
      point ? guest::Load32(point) : 0, point ? guest::Load32(point + 4) : 0};
  return nx::FocusHistory::eligible(area, flags,
      ResolveTextureFormat(fetch.format) == RenderFormat::R8G8B8A8_UNORM);
}

bool MirrorFocus(DrawRecord& draw, RenderPipeline* pipeline) {
  if (!pipeline || draw.targetCount != 1 || draw.depth || draw.memExport || draw.indexed ||
      draw.drawCount != 3 || draw.startVertex || draw.instanceCount != 1 || draw.blended ||
      draw.vertexShader != nx::FocusPixel::vertex || draw.pixelShader != nx::FocusPixel::pixel ||
      !draw.bindingWords || !nx::NativeEnabled()) return false;
  const auto* target = draw.targets[0];
  if (!target || target->samples != RenderSampleCount::COUNT_1 || target->halfScale != 2 ||
      target->format != RenderFormat::R8G8B8A8_UNORM || target->width != 1280 || target->height != 720 ||
      target->pendingReadback || target->savedColor || target->savedFor || target->float7e3) return false;
  if (!g_focusSpare) {
    g_focusSpare = AllocateResolve(1280, 720, 2, xenos::TextureFormat::k_8_8_8_8);
    if (!g_focusSpare || !g_focusSpare->view || !g_focusSpare->descriptor) {
      g_focusHistory.failed = true;
      return false;
    }
  }
  const auto& spare = *g_focusSpare;
  if (spare.format != target->format || spare.width != target->width || spare.height != target->height ||
      spare.samples != target->samples || spare.halfScale != 2 || spare.pendingReadback ||
      spare.savedColor || spare.savedFor || spare.float7e3 || spare.texture == target->texture) return false;
  // Slots 0,1,2 are the only image inputs of the verified shader.
  uint32_t ids[3];
  std::memcpy(ids, draw.bindingWords, sizeof(ids));
  for (const auto id : ids)
    if ((id & 0xfffff) == spare.descriptor || (id & 0xfffff) == target->descriptor) return false;
  draw.pipeline = pipeline;
  draw.targets[1] = g_focusSpare.get();
  draw.targetCount = 2;
  if (nx::perfEnabled) ++g_pipelineStats.focusExports;
  return true;
}
#endif

std::atomic<int64_t> g_modeRefreshNs{0};  // the display mode's refresh (SDL), 0 not known
// The swapchain's images: 4 with lightweight uncapped VFR Mailbox, else 3.
uint32_t SwapChainImages() {
  if (VfrWantsMailbox(ConfiguredPresentMode())) {
    return 4u;
  }
  return 3u;
}

void RecordDraw(RenderCommandList* commandList, const DrawRecord& record,
                uint32_t frame, uint32_t beginMark, uint32_t endMark, bool reuseBindings = false,
                bool samePipeline = false) {
  // Adjacent game draws share these four heap bindings and one pipeline
  // layout. Shader, UBO, fetch, texture indices and index data stay per draw.
  if (!reuseBindings) commandList->setGraphicsPipelineLayout(g_pipelineLayout.get());
  if (!samePipeline) commandList->setPipeline(record.pipeline);
  if (!reuseBindings) {
    commandList->setGraphicsDescriptorSet(g_textureDescriptorSet.get(), 0);
    commandList->setGraphicsDescriptorSet(g_textureDescriptorSet.get(), 1);
    commandList->setGraphicsDescriptorSet(g_textureDescriptorSet.get(), 2);
    commandList->setGraphicsDescriptorSet(g_samplerDescriptorSet.get(), 3);
  }
#ifdef __SWITCH__
  // Plume reads the descriptor prefix from cached CPU memory. The GPU
  // always gets the original binding extent, including for sparse writes.
  Deko3DBindUniform(commandList, 0, record.pushConstants[0], 4096);
  Deko3DBindUniform(commandList, 1, record.pushConstants[1], 3584);
  Deko3DBindUniform(commandList, 2, record.pushConstants[2],
                    nx::InstanceVertex::uniformBytes(record.instanceBuffer ? record.instanceCount : 1));
  if (record.palette)
    Deko3DBindUniform(commandList, 3, record.palette, nx::GeometryVertex::paletteUploadBytes);
  if (record.palette && g_rest)
    Deko3DBindFetchData(commandList, g_skins.buffer->getDeviceAddress(),
                        nx::SkinStream::capacity + nx::RestMesh::bytes);
  else if ((!record.instanceBuffer && !record.vertexStride) || record.palette)
    Deko3DBindFetchData(commandList, g_guestMemoryAddress, 512u << 20);
  Deko3DSetSharedWords(commandList, record.bindingWords,
                       record.compactWords ? nx::DrawWords::bytes : nx::BindingWords::bytes);
#else
  commandList->setGraphicsPushConstants(0, record.pushConstants, 0, sizeof(record.pushConstants));
#endif
  if (!reuseBindings) {
    // Plume gives a pipeline one viewport per color target.
    RenderViewport viewports[4];
    RenderRect scissors[4];
    uint32_t viewportCount = std::max(record.targetCount, 1u);
    std::fill_n(viewports, viewportCount, record.viewport);
    std::fill_n(scissors, viewportCount, record.scissor);
    commandList->setViewports(viewports, viewportCount);
    commandList->setScissors(scissors, viewportCount);
  }
  if (record.blendConstants) {
    commandList->setBlendConstants(record.blendColor);
  }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (record.vertexStride && !record.reuseVertex) {
    // Tag the binding identity as well as the offset. A guest stream
    // and a converted stream can begin at the same byte in different buffers.
    const bool packed = (record.vertexAddress & nx::SkinStream::tag) != 0;
    const bool native = (record.vertexAddress & nx::StaticUV::tag) != 0;
    const RenderVertexBufferView mesh(
        RenderBufferReference(packed ? g_skins.buffer.get() : native ? g_nativeUV.buffer.get() : g_guestMemory.get(),
                              record.vertexAddress & ~(nx::SkinStream::tag | nx::StaticUV::tag)), record.vertexExtent);
    const auto* slot = record.vertexStride == kQuadStride ? &kQuadSlot :
        record.vertexStride == nx::InstanceVertex::vertexStride ? &kInstanceSlot :
        &kMeshSlots[MeshKind(record.vertexStride)];
    commandList->setVertexBuffers(0, &mesh, 1, slot);
  }
#endif
  if (beginMark != UINT32_MAX) {
#ifdef __SWITCH__
    const auto& t = g_gpuTiming[frame];
    if (t.coverage && beginMark < t.stages.coverage.size() && t.stages.coverage[beginMark])
      commandList->beginOcclusionQuery(t.coverage.get(), t.stages.coverage[beginMark] - 1);
#endif
    WriteGpuMark(commandList, frame, beginMark);
  }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  // Preserve all shared bindings and the probe pair. Only a confirmed
  // zero-index packet may disappear, and every index binding is explicit.
  if (record.restToken && g_frameCulls[frame].decisions.omit(record.restToken)) {
#ifdef NG2_NX_SMOKE
    if (nx::CompareNative()) {
      static thread_local uint64_t checks;
      nx::InstanceCommand command;
      std::memcpy(&command, record.sharedData + nx::InstanceCommand::offset, sizeof(command));
      nx::Compared("rest-omit", checks, record.indirect && record.palette && !command.indexCount);
    }
#endif
    if (nx::perfEnabled) ++g_frameCulls[frame].omitted;
  } else
#endif
  if (record.indexed) {
    commandList->setIndexBuffer(&*record.indexView);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    if (record.instanceBuffer && !record.palette) {
      const bool cached = record.meshSlot != nx::InstanceMeshes::miss;
      const uint64_t offset = cached ? record.meshSlot * nx::InstanceMeshes::stride :
          record.instanceOffset + nx::InstanceVertex::uniformBytes(record.instanceCount);
      auto* source = cached ? g_instanceMeshes.buffer.get() : record.instanceBuffer;
      const RenderVertexBufferView mesh(RenderBufferReference(source, offset), record.meshBytes);
#ifdef NG2_NX_SMOKE
      if (nx::CompareNative()) {
        static thread_local uint64_t directChecks = 0, indirectChecks = 0;
        // Only the uniform/indirect allocation has Vulkan device-address
        // usage. The vertex-only cache binds via VkBuffer plus byte offset.
        // Compare the actual view to the captured bytes at consumption.
        const auto address = record.instanceBuffer->getDeviceAddress() + record.instanceOffset;
        const auto uniforms = nx::InstanceVertex::uniformBytes(record.instanceCount);
        const bool range = record.meshDataBytes && record.meshDataBytes <= mesh.size &&
            mesh.size - record.meshDataBytes < 16 && mesh.size <= nx::InstanceMeshes::stride;
        const bool bound = cached ?
            record.meshSlot < nx::InstanceMeshes::slots && mesh.buffer.ref == g_instanceMeshes.buffer.get() &&
            mesh.buffer.offset == record.meshSlot * nx::InstanceMeshes::stride :
            mesh.buffer.ref == record.instanceBuffer && mesh.buffer.offset == record.instanceOffset + uniforms;
        const auto* mapped = cached ? g_instanceMeshes.mapped : record.sharedData;
        const bool valid = record.instanceCount > 1 && !record.startVertex && !(address & 255u) &&
            address == record.pushConstants[2] && !(mesh.buffer.offset & 255u) && range && bound && mapped &&
            XXH3_64bits(mapped + (cached ? mesh.buffer.offset : uniforms), record.meshDataBytes) == record.meshHash;
        if (!valid)
          REXLOG_ERROR("NX mesh view cached={} slot={} offset={} bytes={}/{} instances={} base={} uniform={:#x}/{:#x}",
                       cached, record.meshSlot, mesh.buffer.offset, record.meshDataBytes, mesh.size,
                       record.instanceCount, record.startVertex, address, record.pushConstants[2]);
        nx::Compared(record.indirect ? "mesh-indirect" : "mesh-direct",
                     record.indirect ? indirectChecks : directChecks, valid);
      }
#endif
      commandList->setVertexBuffers(0, &mesh, 1, &kInstanceSlot);
    }
    if (record.indirect) {
#ifdef __SWITCH__
      static_assert(sizeof(DkDrawIndexedIndirectData) == sizeof(nx::InstanceCommand));
      static_assert(offsetof(DkDrawIndexedIndirectData, instanceCount) == offsetof(nx::InstanceCommand, instanceCount));
      static_cast<Deko3DCommandList*>(commandList)->drawIndexedImpl(
          record.drawCount, record.instanceCount, 0, 0, 0,
          record.pushConstants[2] + nx::InstanceCommand::offset);
#else
      DrawSmokeIndexedIndirect(commandList, record.instanceBuffer, record.instanceOffset + nx::InstanceCommand::offset);
#endif
    } else
#endif
    {
      commandList->drawIndexedInstanced(record.drawCount, record.instanceCount, 0, int32_t(record.startVertex), 0);
    }
  } else {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    commandList->drawInstanced(record.drawCount, record.instanceCount, record.startVertex, 0);
#else
    commandList->drawInstanced(record.drawCount, 1, record.startVertex, 0);
#endif
  }
  if (endMark != UINT32_MAX) {
    WriteGpuMark(commandList, frame, endMark);
#ifdef __SWITCH__
    const auto& t = g_gpuTiming[frame];
    if (t.coverage && endMark < t.stages.coverage.size() && t.stages.coverage[endMark])
      commandList->endOcclusionQuery(t.coverage.get(), t.stages.coverage[endMark] - 1);
#endif
  }
}

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
struct QueuedDraw {
  DrawRecord record;
  uint32_t frame, beginMark, endMark;
  bool reuse;

  void operator()(RenderCommandList* list, bool samePipeline = false) const {
#ifdef NG2_NX_SMOKE
    if (nx::CompareNative() && RenderThreadEnabled()) {
      static RenderCommandList* previousList = nullptr;
      static RenderViewport viewport;
      static RenderRect scissor;
      static uint32_t targets = 0;
      static uint64_t previousOp = 0, checks = 0;
      static uint32_t vertexAddress = 0, vertexExtent = 0, vertexStride = 0;
      if (record.reuseVertex) {
        static uint64_t vertexChecks[2]{};
        const bool quad = record.vertexStride == kQuadStride;
        nx::Compared(quad ? "quad-binding" : "mesh-binding", vertexChecks[quad],
                     reuse && previousOp + 1 == g_checkedOp && previousList == list &&
                     !record.instanceBuffer && vertexStride && record.vertexStride == vertexStride &&
                     record.vertexAddress == vertexAddress && record.vertexExtent == vertexExtent);
      }
      vertexAddress = record.vertexAddress;
      vertexExtent = record.vertexExtent;
      vertexStride = record.instanceBuffer ? 0 : record.vertexStride;
      if (reuse) {
        nx::Compared("draw-bindings", checks, previousOp + 1 == g_checkedOp && previousList == list &&
                     targets == record.targetCount && !std::memcmp(&viewport, &record.viewport, sizeof(viewport)) &&
                     !std::memcmp(&scissor, &record.scissor, sizeof(scissor)));
      }
      previousList = list;
      previousOp = g_checkedOp;
      targets = record.targetCount;
      viewport = record.viewport;
      scissor = record.scissor;
    }
    if (VerifyStaticReuse()) {
      if (record.packedColor) {
        static thread_local uint64_t colorChecks = 0;
        nx::Compared("queued-color", colorChecks, record.pushConstants[0] == record.pushConstants[1] &&
                     !std::memcmp(record.packedColor, record.expectedColor.data(), 16));
      }
      uint64_t guest;
      std::memcpy(&guest, record.sharedData + offsetof(SharedConstants, guestMemoryBase), sizeof(guest));
      if (guest != g_guestMemoryAddress ||
          !nx::DrawWords::matches(record.bindingWords, record.sharedData, record.compactWords) ||
          ConstantSnapshotHash(record.sharedData, record.instanceBuffer && record.instanceCount > 1) != record.sharedHash) {
        REXLOG_ERROR("NG2 NX: queued draw has stale shared constants");
        std::abort();
      }
      static uint64_t checked = 0;
      if (std::has_single_bit(++checked)) {
        REXLOG_INFO("NG2 NX verified queued draws count={}", checked);
      }
    }
#endif
    RecordDraw(list, record, frame, beginMark, endMark, reuse, samePipeline);
  }
};

// Adjacent pieces share the pipeline and framebuffer. Keep each strip,
// uniform block and texture snapshot intact. Only two fully opaque static
// strips with strictly separated depth ranges can exchange places.
struct QueuedRigid {
  QueuedDraw head;
  struct Part {
    uint64_t constants[3];
    uint64_t palette;
    const uint8_t* binding;
    RenderIndexBufferView index;
    uint32_t address, extent, start, count;
    bool reuseVertex, compactWords;
#ifdef NG2_NX_SMOKE
    const uint8_t* data;
    uint64_t hash;
#endif
  };
  std::array<Part*, 8> tail;
  unsigned used = 0;
  bool append(const DrawRecord& next, bool& exchanged) {
    const auto& r = next;
#ifdef NG2_NX_SMOKE
    if (r.packedColor || head.record.packedColor) return false;
#endif
    if (used == tail.size() || r.pipeline != head.record.pipeline || r.depth != head.record.depth ||
        r.blended != head.record.blended || r.targetCount != head.record.targetCount ||
        bool(r.palette) != bool(head.record.palette) ||
        r.targets[0] != head.record.targets[0] || r.vertexStride != head.record.vertexStride ||
        head.frame != g_frame) return false;
    auto* storage = g_renderThread.appendPart<Part>(this);
    if (!storage) return false;
    // Never cross a third draw. A swap invalidates both implicit vertex
    // bindings and the following draw's slot-zero hint.
    exchanged = !r.blended && !used && next.opaque.nearer(head.record.opaque);
    const auto& src = exchanged ? head.record : next;
    tail[used++] = storage;
    auto& p = *storage;
    std::memcpy(p.constants, src.pushConstants, sizeof(p.constants));
    p.palette = src.palette;
    p.binding = src.bindingWords;
    p.compactWords = src.compactWords;
    p.index = *src.indexView;
    p.address = src.vertexAddress;
    p.extent = src.vertexExtent;
    p.start = src.startVertex;
    p.count = src.drawCount;
    p.reuseVertex = !exchanged && src.reuseVertex;
#ifdef NG2_NX_SMOKE
    p.data = src.sharedData;
    p.hash = src.sharedHash;
#endif
    if (exchanged) {
      head.record = next;
      head.record.reuseVertex = false;
    }
    return true;
  }
  void operator()(RenderCommandList* list) {
    head(list);
    auto& r = head.record;
    for (unsigned i = 0; i < used; ++i) {
      const auto& p = *tail[i];
      std::memcpy(r.pushConstants, p.constants, sizeof(p.constants));
      r.palette = p.palette;
      r.bindingWords = p.binding;
      r.compactWords = p.compactWords;
      r.indexView = p.index;
      r.vertexAddress = p.address;
      r.vertexExtent = p.extent;
      r.startVertex = p.start;
      r.drawCount = p.count;
      r.reuseVertex = p.reuseVertex;
      head.reuse = true;
#ifdef NG2_NX_SMOKE
      r.sharedData = p.data;
      r.sharedHash = p.hash;
      if (nx::CompareNative()) ++g_checkedOp;
#endif
      head(list, true);
    }
  }
};

struct ParticleDraw {
  RenderPipeline* pipeline;
  uint8_t* upload;
  nx::ParticleRows data;
  bool ownsRows = false;
  RenderPipeline* paired = nullptr;
  // Do not clear a temporary 192-byte snapshot for every appended
  // instance. Only an owned head crosses the thread boundary and its
  // rows are initialized in commit() before publication.
  ParticleDraw(RenderPipeline* program, uint8_t* dst, bool owned)
      : pipeline(program), upload(dst), ownsRows(owned) {}
};

// No reordering or look-ahead. The earlier op is mutable only while it
// is the last operation of the producer's unpublished command batch.
struct QueuedParticles : QueuedDraw {
  ParticleDraw first;
  const uint8_t* primary = nullptr;
  const uint8_t* secondary = nullptr;

  // Called on the producer before publication. Both snapshots remain
  // immutable until this frame retires.
  bool pair(const DrawRecord& next) {
    if (record.compactWords || next.compactWords) return false;
    if (secondary) return next.bindingWords == secondary;
    primary = record.bindingWords;
    secondary = next.bindingWords;
    record.bindingWords = g_bindingWords[frame].capturePair(primary, secondary);
#ifdef NG2_NX_SMOKE
    // Vulkan loads the descriptors from the shared allocation.
    auto copy = Allocate(nx::InstanceCommand::offset);
    std::memcpy(copy.data, record.sharedData, sizeof(SharedConstants));
    std::memcpy(copy.data, record.bindingWords, nx::BindingWords::bytes);
    record.pushConstants[2] = copy.address;
    record.sharedData = copy.data;
    if (VerifyStaticReuse()) record.sharedHash = ConstantSnapshotHash(copy.data, false);
#endif
    return true;
  }

  bool append(const DrawRecord& next, const ParticleDraw& particle, const nx::NativeBank* bank, bool view) {
    if (record.instanceCount >= nx::ParticleRows::capacity || frame != g_frame ||
        record.vertexStride != next.vertexStride || record.vertexAddress != next.vertexAddress ||
        record.vertexExtent != next.vertexExtent ||
        first.pipeline != particle.pipeline || record.depth != next.depth ||
        record.targetCount != next.targetCount || record.targets[0] != next.targets[0] ||
        record.indexed != next.indexed || record.startVertex != next.startVertex ||
        record.drawCount != next.drawCount ||
        (record.indexed && (record.indexView->buffer.ref != next.indexView->buffer.ref ||
                           record.indexView->buffer.offset != next.indexView->buffer.offset ||
                           record.indexView->format != next.indexView->format ||
                           record.indexView->size != next.indexView->size))) return false;
    if (record.pixelShader == nx::AlphaGreater::modulation) {
      if (!nx::AlphaGreater::modulatePair(next.vertexShader, next.pixelShader) ||
          record.bindingWords != next.bindingWords || !first.data.sameModulation(particle.data)) return false;
      // The two commands are still adjacent and unpublished. Populate
      // private rows only on the first merge, never overwrite a shared VS.
      if (record.instanceCount == 1) {
        const auto rows = Allocate(4096);
        first.upload = rows.data;
        first.data.storeModulation(rows.data, 0);
        record.pushConstants[0] = rows.address;
        record.pipeline = first.pipeline;
      }
      particle.data.storeModulation(first.upload, record.instanceCount);
#ifdef NG2_NX_SMOKE
      if (nx::CompareNative()) {
        static uint64_t checks;
        const auto* dst = first.upload + (48 + record.instanceCount*7) * 16;
        nx::Compared("modulate-merge", checks,
            !std::memcmp(first.upload + 48*16, first.data.rows, 80) &&
            !std::memcmp(dst, particle.data.rows, 80) &&
            !std::memcmp(dst + 64, next.sharedData + 91*16, 8) &&
            !std::memcmp(record.sharedData + 1720, next.sharedData + 1720, 20) &&
            !std::memcmp(record.sharedData + 676, next.sharedData + 676, 4) &&
            !std::memcmp(record.sharedData + 688, next.sharedData + 688, 8) &&
            !std::memcmp(&record.viewport, &next.viewport, sizeof(record.viewport)) &&
            !std::memcmp(&record.scissor, &next.scissor, sizeof(record.scissor)));
      }
#endif
      ++record.instanceCount;
      if (nx::perfEnabled) {
        ++g_pipelineStats.modulationMerged;
        ++g_pipelineStats.particleMerged;
      }
      return true;
    }
    if (!bank || !first.data.matches(*bank)) return false;
    const bool dual = first.paired && first.paired == particle.paired;
    const bool alternate = (primary ? primary : record.bindingWords) != next.bindingWords;
    if (record.pushConstants[2] != next.pushConstants[2]) {
#ifdef NG2_NX_SMOKE
      if (!dual || !nx::SharedUpload::same(record.sharedData, next.sharedData, true)) return false;
#else
      return false;
#endif
    }
    if (alternate && (!dual || !pair(next))) return false;
    // No writes occur for a singleton. The raw transform/color registers
    // in the first upload are never changed, even on a later subset hit.
    if (record.instanceCount == 1) {
      first.data.store(first.upload, 0);
      record.pipeline = first.pipeline;
    }
    if (secondary) record.pipeline = first.paired;
    nx::ParticleRows::stream(first.upload, record.instanceCount, *bank, view, alternate);
    if (nx::perfEnabled && secondary) ++g_pipelineStats.pairedQuads;
#ifdef NG2_NX_SMOKE
    if (nx::CompareNative()) {
      static uint64_t checks;
      const auto* dst = first.upload + (48 + 7 * record.instanceCount) * 16;
      if (!particle.upload) {
        static uint64_t deferred;
        nx::Compared("particle-late", deferred, !next.pushConstants[0] && !next.pushConstants[1] &&
                     record.pushConstants[0] && record.pushConstants[1] &&
                     record.pipeline == (secondary ? first.paired : first.pipeline));
      }
      nx::Compared("particle-merge", checks,
                   !std::memcmp(first.upload + 48 * 16, first.data.rows, 112) &&
                   !std::memcmp(dst, particle.data.rows, 108) &&
                   !std::memcmp(dst + 108, particle.data.rows + 27, 3) &&
                   dst[111] == (reinterpret_cast<const uint8_t*>(particle.data.rows)[111] ^ (alternate ? 128 : 0)) &&
                   !std::memcmp(record.sharedData + 4*alternate, next.sharedData, 4) &&
                   !std::memcmp(record.sharedData + 512 + 4*alternate, next.sharedData + 512, 4) &&
                   nx::SharedUpload::same(record.sharedData, next.sharedData, record.vertexStride == kQuadStride) &&
                   !std::memcmp(&record.viewport, &next.viewport, sizeof(record.viewport)) &&
                   !std::memcmp(&record.scissor, &next.scissor, sizeof(record.scissor)) &&
                   record.vertexShader == next.vertexShader && record.pixelShader == next.pixelShader);
    }
#endif
    ++record.instanceCount;
    if (nx::perfEnabled) {
      ++g_pipelineStats.particleMerged;
      g_pipelineStats.particleSaved += !particle.upload;
    }
    return true;
  }
};
// A candidate may defer both constant uploads until the producer has
// applied the framebuffer, probe and command-list boundaries below.
// Never pass this callback or any reference it owns to the consumer.
template<class Commit = std::nullptr_t>
#endif
void SubmitDraw(DrawRecord& record
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
                , ParticleDraw* particle = nullptr, Commit commit = nullptr,
                  const nx::NativeBank* liveBank = nullptr, bool viewParticle = false
#endif
) {
  uint32_t beginMark = UINT32_MAX, endMark = UINT32_MAX;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  nx::GpuStages* effectStages = nullptr;
  if (record.pixelShader == kToneMapPixelShader) CloseBrightnessChain();
  if (nx::perfEnabled && record.blended) {
    // Match the material rather than a per-run texture descriptor.
    g_pipelineStats.distortDraws += record.pixelShader == 0xc50a636d6a7246eaULL;
    g_pipelineStats.modulateDraws += record.pixelShader == nx::AlphaGreater::modulation;
  }
  if (nx::perfEnabled && !g_profile.enabled && g_gpuTiming[g_frame].pool) {
    using P = nx::GpuPhase;
    const auto* target = record.targetCount ? record.targets[0] : record.depth;
    if (record.pixelShader == nx::MaterialPixel::horizontal) MarkPhase(P::Horizontal);
    else if (record.pixelShader == nx::MaterialPixel::vertical) MarkPhase(P::Vertical);
    else if (record.pixelShader == kToneMapPixelShader) MarkPhase(P::Tone);
    else if (record.pixelShader == nx::FocusPixel::pixel && record.vertexShader == nx::FocusPixel::vertex) {
      // Bracket the actual draw in either shader path. This interval is
      // part of the GPU list, just like the composite and rotating probes.
      auto& t = g_gpuTiming[g_frame];
      if (!g_profile.enabled && t.pool) {
        if (auto i = t.stages.mark(P::Focus)) {
          beginMark = i;
          endMark = t.stages.mark(P::FocusDone);
        }
      }
    }
    else if (record.pixelShader == kCompositePixelShader) {
      MarkPhase(P::Composite);
      // Close the first composite on its own draw. The later span also
      // contains guest overlays and the HUD, before the host UI begins.
      auto& t = g_gpuTiming[g_frame];
      if (!g_profile.enabled && t.pool && t.stages.index[uint32_t(P::Composite)])
        if (auto i = t.stages.mark(P::CompositeDone)) endMark = i;
    }
    else if (target && nx::shadowSize(target->width, target->height) && record.depth) MarkPhase(P::Shadow);
    else if (target && target->width == 960 && target->height == 540) {
      MarkPhase(P::Scene);
      using K = nx::SceneKind;
      auto& stages = g_gpuTiming[g_frame].stages;
      const K kind = record.blended ? K::Blend : record.palette ? K::Skin :
                     (record.vertexStride || record.instanceBuffer) ? K::Mesh : K::Other;
      if (stages.sample && !stages.index[uint32_t(P::Tone)] && !stages.index[uint32_t(P::Composite)]) {
        if (record.blended || nx::AlphaGreater::supports(record.pixelShader)) effectStages = &stages;
        if (auto i = stages.probe(kind, record.pixelShader)) {
          auto& d = stages.draws[uint32_t(kind)];
          d.palette = record.palette;
          d.indirect = record.indirect;
          if (record.rigid) d.path = record.stationary ? "rigid_same" : "rigid";
          if (record.quad) d.path = record.stationary ? "quad_same" : "quad";
          beginMark = i;
          endMark = i + 1;
        }
      }
    }
  }
#endif
  BindFramebuffer(record.targets, record.targetCount, record.depth);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (record.solidFilter) {
    CommandList()->clearColor(0, RenderColor(1.0f, 1.0f, 0.0f, 0.0f));
    record.targets[0]->uniformShadow = true;
    if (record.pixelShader == nx::MaterialPixel::vertical)
      g_equalMoments = record.targets[0]->descriptor;
    if (nx::perfEnabled) ++g_pipelineStats.solidFilters;
    return;
  }
#endif
  if (g_profile.perDraw) {
    beginMark = AllocGpuMark(GpuMark::kDraw);
    if (beginMark != UINT32_MAX) {
      g_gpuTiming[g_frame].drawShaders.emplace_back(record.vertexShader, record.pixelShader);
    }
    endMark = AllocGpuMark(GpuMark::kDrawEnd);
  }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  const auto count = std::max(record.targetCount, 1u);
  const bool track = RenderThreadEnabled() && nx::NativeEnabled();
  const bool reuse = track && g_renderThread.lastDraw.matches(record.viewport, record.scissor, count);
  if (nx::perfEnabled) {
    ++g_pipelineStats.gameDraws;
    g_pipelineStats.bindingReuses += reuse;
  }
  // Capture values, never the caller's stack. The frame fence protects
  // the mapped upload and the descriptor heaps until this list completes.
  const bool group = particle && track && !g_profile.enabled && beginMark == UINT32_MAX && endMark == UINT32_MAX;
  auto timeEffect = [&](bool merged) {
    uint32_t texture = 0;
    if (record.bindingWords) std::memcpy(&texture, record.bindingWords, sizeof(texture));
    const auto& r = record.scissor;
    const uint32_t area = (r.right - r.left) * (r.bottom - r.top);
    return effectStages->effect(record.pixelShader, record.vertexShader, texture, area, merged,
                                g_renderThread.lastEffectEnd, beginMark, endMark);
  };
  if (group) {
    if (nx::perfEnabled) ++g_pipelineStats.particleCandidates;
    auto* previous = g_renderThread.lastParticles;
    // Reuse requires identical viewport, scissor and target count, and
    // excludes any intervening descriptor update, barrier or list reset.
    if (reuse && previous && previous->append(record, *particle, liveBank, viewParticle)) {
      if (effectStages) timeEffect(true);
      return;
    }
  }
  if constexpr (!std::is_same_v<Commit, std::nullptr_t>) commit();
  // Merged quads issue no extra draw. For adjacent submitted draws
  // only the binding is reused. Guest data is still fetched by the GPU.
  record.reuseVertex = reuse && record.vertexStride && !record.instanceBuffer &&
      g_renderThread.lastDraw.matchesVertex(record.vertexAddress, record.vertexExtent, record.vertexStride);
  if (nx::perfEnabled && record.reuseVertex) {
    ++g_pipelineStats.vertexReuses;
    g_pipelineStats.quadReuses += record.vertexStride == kQuadStride;
  }
  // A draw that reused its VS upload can join an existing group, but
  // cannot start a new one and overwrite a previous group's private rows.
  // Allocate probes only after the merge decision. They must not split
  // a batch or cover intervening copies, clears and descriptor updates.
  const bool timed = effectStages && track && timeEffect(false);
  bool exchanged = false;
  // Adjacent indexed blends may share a packet. Keep the individual
  // draw calls and their exact order. Do not exchange transparent draws.
  const bool rigid = (record.staticStrip || record.rigid || record.palette || record.opaque.valid() ||
                      (record.blended && record.vertexStride && !particle)) &&
      track && !timed && !group && !g_profile.enabled &&
      beginMark == UINT32_MAX && endMark == UINT32_MAX && !record.blendConstants && !record.memExport &&
      !record.instanceBuffer && record.instanceCount == 1 && record.targetCount <= 1 &&
      !record.indirect && !record.restToken && record.indexed && record.indexView;
  if (rigid) {
    auto* last = g_renderThread.lastRigid;
    if (reuse && last && last->append(record, exchanged)) {
      if (nx::perfEnabled) {
        if (record.blended) ++g_pipelineStats.blendJoined;
        else if (record.opaque.valid()) {
          ++g_pipelineStats.sceneGroups;
          g_pipelineStats.sceneNear += exchanged;
        } else if (record.staticStrip && !record.rigid) ++g_pipelineStats.groupedMesh;
        else ++(record.palette ? g_pipelineStats.skinJoined : g_pipelineStats.rigidJoined);
      }
    } else {
      g_renderThread.lastRigid = g_renderThread.Push(QueuedRigid{{record, g_frame, beginMark, endMark, reuse}, {}});
    }
  } else if (group && particle->ownsRows) {
    auto* op = g_renderThread.Push(QueuedParticles{{record, g_frame, beginMark, endMark, reuse}, *particle});
    g_renderThread.lastParticles = op;
    if (timed && op) g_renderThread.lastEffectEnd = &op->endMark;
  } else if (timed) {
    if (auto* op = g_renderThread.Push(QueuedDraw{record, g_frame, beginMark, endMark, reuse}))
      g_renderThread.lastEffectEnd = &op->endMark;
  } else {
    OnRenderThread(QueuedDraw{record, g_frame, beginMark, endMark, reuse});
  }
  if (track) g_renderThread.lastDraw.remember(record.viewport, record.scissor, count,
                                             record.vertexAddress, record.vertexExtent,
                                             record.instanceBuffer || exchanged ? 0 : record.vertexStride);
#else
  RecordDraw(CommandList(), record, g_frame, beginMark, endMark);
#endif
  // Memory export results feed later draws.
  if (record.memExport) {
    CommandList()->barriers(GuestMemoryStages(RenderBarrierStage::GRAPHICS),
                            RenderBufferBarrier(g_guestMemory.get(),
                                                RenderBufferAccess::READ | RenderBufferAccess::WRITE));
  }
}

template <typename T>
void SwapIndices(uint8_t* out, const uint8_t* in, uint32_t count) {
  for (uint32_t i = 0; i < count; i++) {
    reinterpret_cast<T*>(out)[i] = rex::byte_swap(reinterpret_cast<const T*>(in)[i]);
  }
}

// An indexed quad list's indices (big-endian, count of them), as a triangle
// list's: two triangles a quad, as the non-indexed quads below. Returns the
// index count drawn (a partial quad at the end is dropped).
template <typename T>
uint32_t SwapQuadIndices(uint8_t* out, const uint8_t* in, uint32_t count) {
  uint32_t quads = count / 4;
  auto* source = reinterpret_cast<const T*>(in);
  auto* dest = reinterpret_cast<T*>(out);
  for (uint32_t q = 0; q < quads; q++) {
    T v[4];
    for (uint32_t i = 0; i < 4; i++) {
      v[i] = rex::byte_swap(source[q * 4 + i]);
    }
    T* o = dest + q * 6;
    o[0] = v[0]; o[1] = v[1]; o[2] = v[2];
    o[3] = v[0]; o[4] = v[2]; o[5] = v[3];
  }
  return quads * 6;
}

// Indices as the host draws them: swapped, and quads made triangles. Returns
// the index count.
uint32_t ConvertIndices(uint8_t* out, const uint8_t* in, uint32_t count, bool wide, bool quads) {
  if (quads) {
    return wide ? SwapQuadIndices<uint32_t>(out, in, count)
                : SwapQuadIndices<uint16_t>(out, in, count);
  }
  if (wide) {
    SwapIndices<uint32_t>(out, in, count);
  } else {
    SwapIndices<uint16_t>(out, in, count);
  }
  return count;
}

// Room for ConvertIndices' output.
uint64_t ConvertedIndexBytes(uint32_t count, bool wide, bool quads) {
  return uint64_t(quads ? count / 4 * 6 : count) * (wide ? 4 : 2);
}

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
// Only ordinary 16-bit index streams. The stored elements use the same
// byte swap and draw offsets as the frame allocator. A busy or unavailable
// cache always falls through to that allocator, without waiting for a fence.
std::optional<RenderIndexBufferView> StaticIndexView(uint32_t buffer, uint32_t allocation, uint32_t first,
                                                     const uint8_t* source,
                                                     uint32_t count, uint16_t& maximum, uint16_t& minimum, bool small) {
  using Cache = nx::IndexCache;
  auto& entry = g_staticIndices;
  if (!entry.attempted) {
    entry.attempted = true;
    auto allocate = [&](uint32_t capacity) {
      entry.shadow.reset(new (std::nothrow) uint8_t[capacity]);
      if (!entry.shadow) return false;
      auto desc = RenderBufferDesc::UploadBuffer(capacity, RenderBufferFlag::INDEX);
      entry.buffer = g_device->createBuffer(desc);
      if (entry.buffer) entry.mapped = static_cast<uint8_t*>(entry.buffer->map());
      if (entry.mapped) return true;
      entry.shadow.reset();
      entry.buffer.reset();
      return false;
    };
    if (!allocate(Cache::capacity) && entry.cache.useSmallerPool())
      allocate(Cache::fallbackCapacity);
  }
  if (!entry.mapped) return {};
  const auto size = count * 2;
  const auto address = allocation + first * 2;
  bool resident = false;
  auto qualify = [&](const nx::AssetPages::IndexProof& proof, nx::AssetPages::IndexProof& next) {
    using Pages = nx::AssetPages;
    if ((allocation & (Pages::page - 1)) || g_frameMemExport || g_exportedGuestMemory ||
        !nx::StreamingTextures() || guest::Load32(buffer) != Pages::indexType ||
        uint64_t(allocation) + uint64_t(first) * 2 != address ||
        OverlapsLateCopy(address, size)) return false;
    const auto bytes = guest::Load32(buffer + 28);
    const auto load = nx::TextureLoad();
    const auto state = g_assetPages.checkIndices(guest::Virtual(0), load, {allocation, bytes},
                                                {address, size}, g_logicFrameCount, proof);
    if (state == Pages::State::Verify) {
      next = {load, allocation, bytes, g_logicFrameCount};
      if (nx::perfEnabled) g_pipelineStats.assetVerify += size;
    } else if (state == Pages::State::Dirty && nx::perfEnabled) {
      g_pipelineStats.assetDirty += size;
    }
    resident = state == Pages::State::Reuse && nx::TextureLoad() == load;
    return resident;
  };
  const auto result = entry.cache.store(g_frame, address, source, size, entry.shadow.get(), entry.mapped,
                                        small, qualify);
  maximum = result.maximum;
  minimum = result.minimum;
  if (nx::perfEnabled) {
    g_pipelineStats.indexProbed += size;
    if (resident) g_pipelineStats.assetIndex += size;
    if (result.reused) g_pipelineStats.indexReused += size;
    else if (result.offset != Cache::miss) g_pipelineStats.indexAdded += size;
  }
  if (result.offset == Cache::miss) return {};
#ifdef NG2_NX_SMOKE
  if (resident && (nx::CompareNative() || VerifyStaticReuse())) {
    static thread_local uint64_t checks;
    nx::Compared("resident-index", checks, !std::memcmp(source, entry.shadow.get() + result.offset, size));
  }
  if (nx::CompareNative()) {
    static thread_local uint64_t checks;
    static thread_local std::vector<uint16_t> original;
    original.resize(count);
    SwapIndices<uint16_t>(reinterpret_cast<uint8_t*>(original.data()), source, count);
    nx::Compared("index-cache", checks,
                 !std::memcmp(entry.mapped + result.offset, original.data(), size));
  }
#endif
  return RenderIndexBufferView(RenderBufferReference(entry.buffer.get(), result.offset),
                               size, RenderFormat::R16_UINT);
}

// Use the compact mesh only with its matching warmed vertex program.
// Unknown layouts and pipeline misses still use the full guest buffer.
// Single writer on the draw worker. Upload the validated little-endian
// template before the next draw, never reread those IDs from the guest.
nx::InstanceStrip::Template g_instanceTemplate;
nx::InstanceStrip InstanceDraw(const PipelineKey& key, const SharedConstants& shared,
                               const uint8_t* source, uint32_t count, float step,
                               const GeometryDraw& draw, RenderPipeline*& pipeline, bool& transform) {
  if (nx::perfEnabled) g_pipelineStats.instanceIndices += count;
  const auto* matrix = shared.vertexFetch[94];
  const auto* vertex = shared.vertexFetch[95];
  constexpr auto type = uint32_t(xenos::FetchConstantType::kVertex);
  if ((matrix[0] & 3) != type || (vertex[0] & 3) != type) return {};
  const auto index = nx::InstanceVertex::select(shared.booleans[0], matrix[1], vertex[1]);
  if (index == nx::InstanceVertex::count) return {};
  if (nx::perfEnabled) g_pipelineStats.instanceEligible += count;
  auto it = g_instancePipelines.find(XXH3_64bits(&key, sizeof(key)));
  if (it == g_instancePipelines.end() || !it->second[index].base) return {};
  auto strip = nx::InstanceStrip::detect(source, count, step, vertex[1] & 0x3fffffc,
                                         matrix[1] & 0x3fffffc, &g_instanceTemplate);
  if (strip.instances > nx::InstanceVertex::maxInstances) return {};
  if (strip.instances > 1) {
    // The shader reads the native version of slot 95. It must already
    // be resident and stable at this draw, independently of slot 94.
    if (step > nx::InstanceVertex::maxVertices) return {};
    const auto mesh = nx::InstanceVertex::streamAddress(vertex[0]);
    const auto bytes = uint32_t(step) * nx::InstanceVertex::vertexStride;
    if (OverlapsLateCopy(mesh, bytes)) return {};
    const auto& entry = it->second[index];
    pipeline = SelectMaterial(entry, key, shared);
#ifdef NG2_NX_SMOKE
    if (nx::CompareNative() && entry.material && pipeline == entry.material.get()) {
      static uint64_t checks;
      nx::Compared("paired-instance", checks, g_pairedInstanceVertices[index] &&
                   key.pixelShader == nx::InstanceVertex::pixel && !(shared.booleans[4] & 3));
    }
#endif
    const bool paired = pipeline == entry.material.get();
    const auto& light = paired ? entry.directionalMaterials[0] : entry.directional[0];
    const bool project = !paired && (shared.booleans[0] & 1);
    if (light && draw.directional(key.vertexShader, true, count, project, 0)) {
#ifdef NG2_NX_SMOKE
      if (nx::CompareNative() && !paired) {
        static uint64_t checks;
        nx::Compared("full-instance", checks, pipeline == entry.base.get() &&
                     g_directionalFullInstanceVertices[index] && key.pixelShader == nx::InstanceVertex::pixel &&
                     (!entry.material || (shared.booleans[4] & 3)));
      }
#endif
      const bool shadow = !paired && entry.shadows[0] && UseShadowPixel(entry, key, shared, draw.pixel, draw.bank);
      const auto& variants = paired ? entry.directionalMaterials : (shadow ? entry.shadows : entry.directional);
      const bool candidate = variants[1] && nx::InstanceFog::valid(draw.registers, index);
      const auto points = candidate && index
          ? nx::DirectionalLight::points(draw.registers, (1u << index) - 1)
          : nx::DirectionalLight::Points{true, true};
      const bool scene = candidate && points.bounded;
      const bool fog = scene && points.quadratic;
      const auto& curves = paired ? entry.curveMaterials : (shadow ? entry.curveShadows : entry.curve);
      auto* linear = scene && !fog ? curves[0].get() : nullptr;
#ifdef NG2_NX_SMOKE
      if (nx::CompareNative() && variants[1]) {
        static uint64_t checks[2][2]{};
        uint32_t ref[108 * 4];
        auto same = [&](unsigned row, unsigned size) {
          std::memcpy(ref + row * 4, draw.uploaded + row * 16, size * 16);
          return !std::memcmp(ref + row * 4, draw.registers + row * 4, size * 16);
        };
        const bool equal = same(16, 1) && same(43, 4) &&
                           (!index || (same(96, index) && same(100, index) && same(104, index)));
        bool inRange = equal;
        for (unsigned i = 0; inRange && i < index; ++i) inRange = GeometryDraw::boundedPoint(ref, i, false);
        if (candidate && index) {
          static thread_local uint64_t boundsChecks[2]{};
          nx::Compared(inRange ? "instance-bounded" : "instance-general", boundsChecks[inRange],
                       equal && inRange == points.bounded);
        }
        nx::Compared(fog ? (paired ? "fog-paired" : "fog-full") : (paired ? "fog-base-paired" : "fog-base-full"),
                     checks[fog][paired], equal && (inRange && nx::InstanceFog::eligible(ref, index)) == fog &&
                     ((shared.booleans[0] >> 9) & 15) == (1u << index) - 1);
        if (linear) {
          static uint64_t linearChecks;
          nx::Compared("instance-linear", linearChecks, inRange && index && nx::InstanceFog::valid(ref, index) &&
                       !nx::InstanceFog::simple(ref, index) &&
                       (paired ? g_linearVertices[index] : g_linearFullVertices[index]));
        }
      }
#endif
      // The full variant keeps TEXCOORD7 for the shadow sampler.
      auto* tail = paired ? entry.zeroTail.get() : (shadow ? entry.zeroShadowTail.get() : nullptr);
      // A dark tail discards the corresponding attenuation too. Only
      // the surviving lights need a zero linear coefficient in this case.
      const unsigned kept = index == 4 ? 2 : (index ? index - 1 : 0);
      const bool checkTail = tail && (fog || (linear && nx::InstanceFog::simple(draw.registers, kept)));
      const bool zeroTail = checkTail && nx::InstanceFog::zeroTail(draw.registers, index);
      if (nx::perfEnabled && index) {
        g_pipelineStats.instancePoints += count;
        if (linear && !zeroTail) g_pipelineStats.instanceCurve += count;
      }
      if (nx::perfEnabled && checkTail) {
        g_pipelineStats.tailInputs += count;
        if (zeroTail) {
          g_pipelineStats.tailUsed += count;
          if (shadow) g_pipelineStats.tailShadow += count;
        }
      }
#ifdef NG2_NX_SMOKE
      if (nx::CompareNative() && checkTail) {
        static uint64_t checks[2][2]{};
        uint32_t y[4][4], colors[4][4];
        std::memcpy(y, draw.uploaded + 104 * 16, index * 16);
        std::memcpy(colors, draw.uploaded + 100 * 16, index * 16);
        bool expected = true;
        for (unsigned i = 0; i < kept; ++i) expected &= (y[i][1] & 0x7fffffff) < 0x00800000u;
        for (unsigned i = index == 4 ? 2 : index - 1; i < index; ++i)
          for (unsigned j = 0; j < 3; ++j) expected &= (colors[i][j] & 0x7fffffff) < 0x00800000u;
        const bool valid = paired ? !shadow && !(shared.booleans[4] & 3) :
                                    shadow && (shared.booleans[4] & 3) == 1 && g_zeroTailFullVertices[index];
        nx::Compared(paired ? (zeroTail ? "zero-tail" : "active-tail") :
                              (zeroTail ? "zero-shadow-tail" : "active-shadow-tail"), checks[shadow][zeroTail],
                     index && index < 5 && valid && expected == zeroTail &&
                     !std::memcmp(colors, draw.registers + 100 * 4, index * 16));
      }
#endif
      pipeline = zeroTail ? tail : (linear ? linear : variants[fog].get());
      if (shadow && (fog || linear)) {
        const auto& tex = zeroTail ? entry.unormPoints[0] : linear ? entry.unormCurve[0] : entry.unormFog[0];
        if (tex && UseUnormPixel(key, shared, 0, true)) pipeline = tex.get();
      }
      transform = true;
    }
    if (nx::perfEnabled) {
      g_pipelineStats.instanceUsed += count;
      g_pipelineStats.instanceTemplates += strip.indices;
      g_pipelineStats.hardwareInstances += strip.instances;
    }
  }
  return strip;
}
#endif

void FlushImmediate([[maybe_unused]] HostTexture** mirror) {
  if (!g_pendingDraw) {
    return;
  }
  PendingDraw pending = std::move(*g_pendingDraw);
  g_pendingDraw.reset();
  auto& data = pending.data;
  // The header is a quad of inline vertices (position first), made each
  // frame: wider by as much as the picture, from its left edge.
  if (pending.widen != 1.0f && data.stride >= 12) {
    uint32_t count = data.vertexBytes / data.stride;
    float left = std::numeric_limits<float>::max();
    for (uint32_t i = 0; i < count; i++) {
      left = std::min(left, guest::LoadFloat(data.vertexAddress + i * data.stride));
    }
    for (uint32_t i = 0; i < count; i++) {
      uint32_t address = data.vertexAddress + i * data.stride;
      float x = left + (guest::LoadFloat(address) - left) * pending.widen;
      uint32_t bits;
      std::memcpy(&bits, &x, sizeof(bits));
      *reinterpret_cast<uint32_t*>(guest::Virtual(address)) = rex::byte_swap(bits);
    }
  }
  // A movie in the 2D (a scroll's) is placed in the game's 1280x720 space
  // but not by the 2D's hooks (aspect.cpp): squeezed about the centre as the
  // 2D around it is, for the presenter to stretch back. A full-screen one
  // stays as it is.
  float sx = aspect::SqueezeX(), sy = aspect::SqueezeY();
  if (pending.movie && (sx != 1.0f || sy != 1.0f) && data.stride >= 8) {
    uint32_t count = data.vertexBytes / data.stride;
    float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
    for (uint32_t i = 0; i < count; i++) {
      float x = guest::LoadFloat(data.vertexAddress + i * data.stride);
      float y = guest::LoadFloat(data.vertexAddress + i * data.stride + 4);
      x0 = std::min(x0, x), x1 = std::max(x1, x), y0 = std::min(y0, y), y1 = std::max(y1, y);
    }
    // (pixels, not a clip-space quad, which aspect.cpp's movie hook places)
    bool pixels = x1 - x0 > 4.0f && y1 - y0 > 4.0f;
    if (pixels && !(x0 <= 1.0f && x1 >= 1279.0f && y0 <= 1.0f && y1 >= 719.0f)) {
      for (uint32_t i = 0; i < count; i++) {
        uint32_t address = data.vertexAddress + i * data.stride;
        float p[2] = {640.0f + (guest::LoadFloat(address) - 640.0f) * sx,
                      360.0f + (guest::LoadFloat(address + 4) - 360.0f) * sy};
        for (int k = 0; k < 2; k++) {
          uint32_t bits;
          std::memcpy(&bits, &p[k], sizeof(bits));
          *reinterpret_cast<uint32_t*>(guest::Virtual(address + 4 * k)) = rex::byte_swap(bits);
        }
      }
    }
  }
  SyncGuestMemory(PhysicalAddress(data.vertexAddress), data.vertexBytes, true);
  if (Tracing()) {
    const uint32_t* v = reinterpret_cast<const uint32_t*>(guest::Virtual(data.vertexAddress));
    // (up to the first 256 bytes)
    std::string words;
    for (uint32_t i = 0; i < std::min(data.vertexBytes, 256u) / 4; i++) {
      words += fmt::format(" {:08x}", rex::byte_swap(v[i]));
    }
    TraceLog("  inline vertices at {:#x} ({} bytes):{}", data.vertexAddress, data.vertexBytes,
             words);
  }
  if (data.indexAddress) {
    uint32_t indexSize = data.wideIndices ? 4 : 2;
    bool quads = data.quadList;
    Upload indices =
        Allocate(std::max<uint64_t>(ConvertedIndexBytes(data.indexCount, data.wideIndices, quads), 4), 16);
    const uint8_t* source = guest::Virtual(data.indexAddress);
    uint32_t drawn = ConvertIndices(indices.data, source, data.indexCount, data.wideIndices, quads);
    pending.record.drawCount = drawn;
    pending.record.indexView = RenderIndexBufferView(
        RenderBufferReference(indices.buffer, indices.offset), drawn * indexSize,
        data.wideIndices ? RenderFormat::R32_UINT : RenderFormat::R16_UINT);
    pending.record.indexed = true;
  }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (pending.picture.finish(pending.record) && mirror && MirrorFocus(pending.record, pending.picture.mirror))
    *mirror = pending.record.targets[0];
  // SyncGuestMemory above can insert an ordered copy. Only test
  // adjacency after the inline vertices are visible to this draw.
  if (pending.testModulation && data.vertexBytes == 96) {
    const auto& state = pending.modulation->data;
    const auto addr = PhysicalAddress(data.vertexAddress);
    if ((state.rows[16] & 0x1ffffffc) == addr && addr <= (512u << 20) - 96 &&
        !OverlapsLateCopy(addr, 96)) {
      const auto* src = ShadowRead(addr, 96);
      const auto reason = nx::ModulateQuad::classify(src, state);
      if (reason != nx::ModulateQuad::visible) {
#ifdef NG2_NX_SMOKE
        if (nx::CompareNative()) {
          static uint64_t checks[2];
          float shift[4];
          std::memcpy(shift, state.common, 16);
          const bool clipped = reason == nx::ModulateQuad::outside;
          bool transparent = std::bit_cast<float>(state.common[4]) >= 0.0f;
          for (unsigned v = 0; v < 4; ++v) {
            uint32_t packed;
            std::memcpy(&packed, src + v * 24 + 12, sizeof(packed));
            transparent &= (__builtin_bswap32(packed) >> 24) == 0;
          }
          nx::Compared(clipped ? "modulate-clip" : "modulate-zero", checks[clipped],
              clipped ? nx::RestMesh::Bounds::check(src, 24, 4, true,
                  reinterpret_cast<const uint8_t*>(state.rows), shift) : transparent);
        }
#endif
        if (nx::perfEnabled) ++g_pipelineStats.clearQuads;
        return;
      }
    }
  }
  SubmitDraw(pending.record, pending.modulation);
#else
  SubmitDraw(pending.record);
#endif
}

void FlushPendingDraw() { FlushImmediate(nullptr); }

// Captures a draw from the device state; records it now, or keeps it for
// FlushPendingDraw when the data comes inline.
void Draw(uint32_t device, uint32_t primitive, uint32_t startVertex, uint32_t count,
          bool indexed, uint32_t startIndex, const InlineData* inlineData = nullptr) {
  StageTimer timer(Stage::kDraw);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (nx::perfEnabled) {
    // No CPU pointers, shader handles, per-run addresses or framebuffer data.
    auto& f = g_frameStats;
    ++f.draws;
    f.vertices += count;
    f.signature = (f.signature ^ (primitive * 2 + unsigned(indexed))) * 16777619u;
    f.signature = (f.signature ^ count) * 16777619u;
  }
#endif
  BeginFrame();
  auto findShader = [](uint32_t object) -> GuestShader* {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    if (!object) return nullptr;
    auto* shader = g_shaderBindings.find(object);
    if (nx::perfEnabled) {
      ++g_pipelineStats.shaderQueries;
      g_pipelineStats.shaderHits += shader != nullptr;
    }
    if (!shader) {
      auto it = g_guestShaders.find(object);
      if (it == g_guestShaders.end()) return nullptr;
      shader = it->second.get();
      g_shaderBindings.remember(object, shader);
    }
#ifdef NG2_NX_SMOKE
    if (nx::CompareNative()) {
      static thread_local uint64_t checks{};
      auto it = g_guestShaders.find(object);
      nx::Compared("shader-object", checks, it != g_guestShaders.end() && it->second.get() == shader);
    }
#endif
    return shader;
#else
    auto it = g_guestShaders.find(object);
    return it != g_guestShaders.end() ? it->second.get() : nullptr;
#endif
  };
  const auto& addressSpace = guest::GetBases();
  GuestShader* vs = findShader(addressSpace.Load32(device + 0x3190));
  const uint32_t pixelObject = addressSpace.Load32(device + 0x318C);
  GuestShader* ps = findShader(pixelObject);
  RenderShader* vertexShader = vs ? GetHostShader(*vs) : nullptr;
  RenderShader* pixelShader = ps ? GetHostShader(*ps) : nullptr;
  // No pixel shader: a depth-only draw (Z prepass, shadow casters).
  const bool depthOnly = pixelObject == 0;
  if (!vertexShader || (!pixelShader && !depthOnly) || count == 0) {
    return;
  }

  bool canOverwrite = false, pyramid = false;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  nx::SmallPass smallPass;
  // The later quad conversion below uses the known order 012, 023.
  if (ps && !indexed && !startVertex) {
    using M = nx::MaterialPixel;
    pyramid = nx::BrightnessTarget::known(ps->entry->hash);
    canOverwrite = (vs->entry->hash == 0x0b63abb6773e1b69ULL && ps->entry->hash == kCompositePixelShader &&
                    !inlineData && count == 3 && primitive == uint32_t(xenos::PrimitiveType::kRectangleList)) ||
                   (vs->entry->hash == M::post && (ps->entry->hash == M::horizontal || ps->entry->hash == M::vertical || pyramid) &&
                    inlineData && !inlineData->indexAddress && inlineData->stride == 16 &&
                    count == 4 && primitive == uint32_t(xenos::PrimitiveType::kQuadList));
    if (inlineData && !inlineData->indexAddress && (count == 3 || count == 4)) {
      const auto pass = nx::SmallPass::identify(vs->entry->hash, ps->entry->hash);
      if (pass.kind != nx::SmallPass::None && inlineData->stride == pass.stride() &&
          count == (pass.quad() ? 4u : 3u) &&
          primitive == uint32_t(pass.quad() ? xenos::PrimitiveType::kQuadList : xenos::PrimitiveType::kRectangleList)) {
        smallPass = pass;
        canOverwrite = true;
      }
    }
  }
#endif
  // Bound color targets from 0 up, while they match target 0's shape (one
  // framebuffer).
  HostTexture* targets[4] = {};
  uint32_t targetCount = 0;
  for (uint32_t i = 0; i < 4; i++) {
    HostTexture* surface =
        GetSurface(addressSpace.Load32(device + guest::device::kRenderTargets + i * 4), false, nullptr,
                   canOverwrite && (!i || (pyramid && i < 3)));
    if (!surface || (i > 0 && (surface->width != targets[0]->width ||
                               surface->height != targets[0]->height ||
                               surface->samples != targets[0]->samples))) {
      break;
    }
    targets[targetCount++] = surface;
  }
  HostTexture* target = targets[0];
  HostTexture* depth = GetSurface(addressSpace.Load32(device + guest::device::kDepthStencil), true);
  if (!target && !depth) {
    return;
  }
  // A framebuffer's attachments may differ in size (the area is the
  // smallest); samples must match.
  // (or scales: a tiny target is drawn at 1x, see GetSurface)
  if (target && depth && (depth->width < target->width || depth->height < target->height ||
                          target->samples != depth->samples || target->halfScale != depth->halfScale)) {
    depth = nullptr;
  }

  // Shaders that write memory (bit 5 of the entry's mask, set by
  // XenosRecomp) must run even when nothing is rasterized.
  bool memExport = (vs->entry->specConstantsMask & 0x20) != 0;
  // The worker installs one decoded mirror for the entire record. Fetch
  // its TLS pointer once. Most indices below are compile-time constants.
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  auto* const bank = nx::Bank(device);
  auto regWord = [bank, device](uint32_t index) __attribute__((always_inline)) {
    if (bank) {
      const auto bits = bank->Register(index);
#ifdef NG2_NX_SMOKE
      if (nx::CompareNative()) {
        static thread_local uint64_t checks;
        nx::Compared("draw-register", checks, bits == Register(device, index));
      }
#endif
      return bits;
    }
    return Register(device, index);
  };
#else
  auto regWord = [device](uint32_t index) { return Register(device, index); };
#endif
  auto regFloat = [&](uint32_t index) {
    const uint32_t bits = regWord(index);
    float value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
  };
  reg::PA_SU_SC_MODE_CNTL mode;
  mode.value = regWord(0x2205);
  bool rectList = xenos::PrimitiveType(primitive) == xenos::PrimitiveType::kRectangleList;
  if (rectList) {
    mode.cull_front = 0;  // Xenia never culls rectangle lists
    mode.cull_back = 0;
  }
  if (mode.cull_front && mode.cull_back) {
    if (!memExport) {
      return;
    }
    mode.cull_front = 0;
    mode.cull_back = 0;
  }

  // Shared constants.
  const uint32_t textureSlots = vs->entry->textureSlotMask | (ps ? ps->entry->textureSlotMask : 0);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  // The draw worker builds the next set beside the last immutable one.
  // Keep comparisons off the uncached GPU mapping. Queued draws retain
  // only their frame-owned uniform address and descriptor snapshot.
  alignas(64) static constinit DrawScratch scratch[2];
  const unsigned sharedIndex = g_lastShared.index ^ 1u;
  auto& shared = scratch[sharedIndex].begin(textureSlots);
#else
  SharedConstants shared = {};
  for (auto& indices : shared.textureIndices) {
    for (auto& index : indices) {
      index = DESCRIPTOR_NULL_2D;
    }
  }
  shared.textureIndices[1][0] = DESCRIPTOR_NULL_3D;
  for (uint32_t i = 0; i < 32; i++) {
    shared.textureIndices[1][i] = DESCRIPTOR_NULL_3D;
    shared.textureIndices[2][i] = DESCRIPTOR_NULL_CUBE;
    shared.samplerIndices[i] = SAMPLER_LINEAR_CLAMP;
  }
#endif
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (bank) {
    std::memcpy(shared.booleans, bank->Words(0x2780), sizeof(shared.booleans));
#ifdef NG2_NX_SMOKE
    if (nx::CompareNative()) {
      static thread_local uint64_t checks;
      const uint8_t* src = addressSpace.Virtual(device + nx::NativeBank::Begin);
      bool same = true;
      for (unsigned i = 0; i < std::size(bank->native); ++i)
        same &= bank->native[i] == nx::NativeBank::Big(src + 4 * i);
      nx::Compared("constants", checks, same);
    }
#endif
  } else
#endif
  {
    for (uint32_t i = 0; i < 8; i++)
      shared.booleans[i] = addressSpace.Load32(device + 0x2780 + i * 4);
  }
  // Textures: the fetch constants (24 bytes each) of the slots the shaders sample.
  bool widenHeader = false;  // the Options header, ours: a wider picture
  bool movieQuad = false;    // samples a movie's frame (movie.h)
  uint32_t indexBase = 0, indexWidth = 0, indexHeight = 0;  // slot 0's, an 8-bit picture
  // (NG2_TEST_TOGGLE_LOG: each sampled texture's descriptor and memory, below)
  std::vector<uint32_t> textureRecords;
  // The 32 texture slots and 96 vertex slots alias the same big-endian
  // register bank. Decode once, before the inline override of slot 95.
  auto* fetchDst = reinterpret_cast<uint8_t*>(&shared.vertexFetch);
  const uint8_t* textures = fetchDst;
  static_assert(sizeof(shared.vertexFetch) == 32 * 24);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  const auto& raw = vs->entry->vertexFetchMask;
  const bool rawInputs = vs->elements.empty() && nx::SharedUpload::raw(raw[0], raw[1], raw[2]);
  if (bank) {
    textures = reinterpret_cast<const uint8_t*>(bank->Words(0x480));
    // The worker owns this decoded bank until the draw returns. Read
    // textures in place, retaining only the seven possible vertex slots
    // for a raw program. Keep the full bank for declared and instanced
    // inputs. The cache generator rejects any pixel program using fetch.
    if (rawInputs && vs->entry->hash != nx::InstanceVertex::hash) {
      std::memcpy(fetchDst + 89 * 8, textures + 89 * 8, 7 * 8);
#ifdef NG2_NX_SMOKE
      if (nx::CompareNative()) {
        static uint64_t checks;
        nx::Compared("compact-fetch", checks, !std::memcmp(fetchDst + 89 * 8, textures + 89 * 8, 56) &&
                     (!ps || !(ps->entry->vertexFetchMask[0] | ps->entry->vertexFetchMask[1] |
                               ps->entry->vertexFetchMask[2])));
      }
#endif
    } else {
      std::memcpy(fetchDst, textures, sizeof(shared.vertexFetch));
    }
  } else
#endif
  {
    const auto* fetchSrc = addressSpace.Virtual(device + 0x480);
    for (size_t i = 0; i < sizeof(shared.vertexFetch);) {
#if defined(__aarch64__) && defined(__ARM_NEON)
      vst1q_u8(fetchDst + i, vrev32q_u8(vld1q_u8(fetchSrc + i)));
      i += 16;
#else
      uint32_t word;
      std::memcpy(&word, fetchSrc + i, sizeof(word));
      word = rex::byte_swap(word);
      std::memcpy(fetchDst + i, &word, sizeof(word));
      i += sizeof(word);
#endif
    }
  }
  // NG2_TEST_TOGGLE_LOG=1 (#21): draws whose shader constants switch between
  // two sets of values from frame to frame, logged with what differs.
  static const bool toggleLog = [] {
    const char* v = std::getenv("NG2_TEST_TOGGLE_LOG");
    return v && *v == '1';
  }();
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  static const bool frameTrace = std::getenv("NG2_TRACE_FRAME") != nullptr;
  // Only the fixed c21 position programs may postpone their read-only
  // material. Keep the device snapshot, vertex synchronization, depth
  // state and exact R16 index conversion in the normal draw path.
  const bool lateMaterial = vs->scenery && indexed && !inlineData && bank && targetCount == 1 &&
      ps && vs->scenery->accepts(vs->entry->hash, ps->entry->hash) && !vs->entry->textureSlotMask &&
      !memExport && !g_frameMemExport && !g_exportedGuestMemory && !toggleLog && !g_traceFile &&
      !g_traceConstants && !frameTrace && !g_profile.enabled && nx::NativeEnabled() &&
      xenos::PrimitiveType(primitive) == xenos::PrimitiveType::kTriangleStrip &&
      nx::GeometryVertex::valid(shared.vertexFetch[95]);
#endif
  auto bindTextures = [&] {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    DrawCost<DrawCosts::Textures> texturesCost;
#endif
    for (uint32_t mask = textureSlots; mask; mask &= mask - 1) {
      uint32_t slot = std::countr_zero(mask);
      if ((textures[slot * 24] & 3) !=
          uint32_t(xenos::FetchConstantType::kTexture)) {
        continue;
      }
      xenos::xe_gpu_texture_fetch_t fetch;
      static_assert(sizeof(fetch) == 24);
      std::memcpy(&fetch, textures + slot * 24, sizeof(fetch));
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
      if (slot == 0 && fetch.format == xenos::TextureFormat::k_24_8_FLOAT &&
          ps && !vs->entry->textureSlotMask && !(ps->normalMapSlots & 1)) {
        const bool focus = ps->entry->hash == nx::FocusPixel::pixel && vs->entry->hash == nx::FocusPixel::vertex;
        const bool filter = ps->entry->hash == nx::MaterialPixel::horizontal && vs->entry->hash == nx::MaterialPixel::post;
        uint32_t sampler;
        if (uint32_t direct = (focus || filter) ? DirectDepth(fetch, depth, focus, sampler) : 0) {
          shared.textureIndices[0][0] = shared.textureIndices[3][0] = direct;
          shared.samplerIndices[0] = sampler;
          continue;
        }
      }
      auto& binding = GetBinding(slot, fetch);
      uint32_t descriptor = binding.descriptor;
#else
      uint32_t descriptor;
      {
        StageTimer timer(Stage::kTexture);
        descriptor = GetTexture(fetch, g_textureUnlockSeq.load(std::memory_order_acquire));
      }
#endif
#ifdef NG2_NX_SMOKE
      if (slot == 0 && ps && ps->entry->hash == kCompositePixelShader && nx::CompareNative()) {
        static thread_local uint64_t formats = 0;
        const uint64_t bit = uint64_t{1} << uint32_t(fetch.format);
        if (!(formats & bit)) {
          formats |= bit;
          REXLOG_INFO("NG2 NX: composite input {}x{} format {}", fetch.size_2d.width + 1,
                      fetch.size_2d.height + 1, uint32_t(fetch.format));
        }
      }
#endif
      if (slot == 0 && fetch.format == xenos::TextureFormat::k_8) {
        indexBase = uint32_t(fetch.base_address) << 12;
        indexWidth = fetch.size_2d.width + 1, indexHeight = fetch.size_2d.height + 1;
      }
      movieQuad |= inlineData && movie::IsFrameTexture(uint32_t(fetch.base_address) << 12);
      widenHeader |= (uint32_t(fetch.base_address) << 12) == g_menuHeader.base &&
                     g_menuHeader.widthScale != 1.0f;
      if (slot == kBloomSlot && ps &&
          (ps->entry->hash == kToneMapPixelShader || ps->entry->hash == kCompositePixelShader)) {
        descriptor = AdjustBloom(fetch, descriptor);
      }
      {
        if (toggleLog) {
          uint32_t texBase = (uint32_t(fetch.base_address) << 12) & 0x1FFFFFFF;
          uint32_t bytes = std::min<uint32_t>(4u << 10, GUEST_MEMORY_SIZE - texBase);
          uint64_t h = XXH3_64bits(addressSpace.Physical(texBase), bytes);
          textureRecords.insert(textureRecords.end(),
                                {0x4000u | slot, descriptor, uint32_t(h), uint32_t(h >> 32), texBase});
        }
      }
      if (Tracing()) {
        TraceLog("  tex {} fmt {} {}x{} base {:#x} tiled {} endian {} dim {} sign {}{}{}{} "
                    "swizzle {:#o} exp {} clamp {}{}{} mips {:#x} {}-{} filter {}{}{} -> {}",
                    slot, uint32_t(fetch.format), fetch.size_2d.width + 1,
                    fetch.size_2d.height + 1, uint32_t(fetch.base_address) << 12,
                    uint32_t(fetch.tiled), uint32_t(fetch.endianness), uint32_t(fetch.dimension),
                    uint32_t(fetch.sign_x), uint32_t(fetch.sign_y), uint32_t(fetch.sign_z),
                    uint32_t(fetch.sign_w), uint32_t(fetch.swizzle), int32_t(fetch.exp_adjust),
                    uint32_t(fetch.clamp_x), uint32_t(fetch.clamp_y), uint32_t(fetch.clamp_z),
                    uint32_t(fetch.mip_address) << 12, uint32_t(fetch.mip_min_level),
                    uint32_t(fetch.mip_max_level), uint32_t(fetch.min_filter),
                    uint32_t(fetch.mag_filter), uint32_t(fetch.mip_filter), descriptor);
      }
      if (descriptor) {
        shared.textureIndices[0][slot] = descriptor;  // 2D
        shared.textureIndices[3][slot] = descriptor;  // 1D (sampled as Nx1 2D)
        const bool smooth = REXCVAR_GET(smooth_normal_maps) && ps && (ps->normalMapSlots >> slot & 1);
        const int32_t bias = REXCVAR_GET(texture_lod_bias);
        const int32_t aniso = REXCVAR_GET(anisotropic_filtering);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
        shared.samplerIndices[slot] = BoundSampler(binding, fetch, smooth, bias, aniso);
#else
        shared.samplerIndices[slot] = GetSampler(fetch, smooth, bias, aniso);
#endif
      }
    }
    // The title menu's labels are 8-bit pictures looked up in a 256x1 palette
    // (slot 1). RECOMP SETTINGS, ours in place of the Marketplace label, is made
    // of the menu atlas's letters, so it takes the atlas's palette, drawn
    // before it in the frame: with the label's own, whose alphas differ, its
    // glow came out as a dark speckled box (#66).
    if (indexWidth == 520 && indexHeight == 990 && (textureSlots & 2)) {
      g_menuAtlasPalette = shared.textureIndices[0][1];
      g_menuAtlasPaletteFrame = g_frameCount;
    } else if (indexBase && indexBase == g_menuLabelBase && (textureSlots & 2) &&
               g_menuAtlasPalette && g_menuAtlasPaletteFrame == g_frameCount) {
      shared.textureIndices[0][1] = g_menuAtlasPalette;
      shared.textureIndices[3][1] = g_menuAtlasPalette;
    }
  };
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (!lateMaterial)
#endif
    bindTextures();
  // The header is a quad of inline vertices (position first) made each
  // frame: wider by as much as the picture, from its left edge.
  reg::RB_COLORCONTROL colorControl;
  colorControl.value = regWord(0x2202);
  shared.alphaThreshold = regFloat(0x210E);
  shared.alphaFunc = uint32_t(colorControl.alpha_func);
  shared.guestMemoryBase = g_guestMemoryAddress;
  if (inlineData) {
    // Inline data is stream 0; D3D puts its fetch constant in the command
    // stream, not in the device.
    shared.vertexFetch[95][0] = PhysicalAddress(inlineData->vertexAddress) |
                                uint32_t(xenos::FetchConstantType::kVertex);
    shared.vertexFetch[95][1] = ((inlineData->vertexBytes / 4) << 2) |
                                uint32_t(xenos::Endian::k8in32);
  }

  // Declared vertex elements, from the vertex declaration.
  // Pixel shaders can fetch vertex data too.
  uint32_t fetchMask[3];
  for (int i = 0; i < 3; i++) {
    fetchMask[i] = vs->entry->vertexFetchMask[i] | (ps ? ps->entry->vertexFetchMask[i] : 0);
  }
  uint32_t declaration = addressSpace.Load32(device + 0x2E24);
  if (declaration && !vs->elements.empty()) {
    const auto* strides = addressSpace.Virtual(device + 0x30E8);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    // Track the individual scratch buffer even if the draw exits early.
    scratch[sharedIndex].hasElements = true;
    const bool cached = bank && declaration == bank->decodedAddress;
    const bool needLookup = !cached || nx::CompareNative();
#else
    constexpr bool needLookup = true;
#endif
    const auto declCount = needLookup ? std::min(addressSpace.Load32(declaration + 24), 64u) : 0;
    for (size_t slot = 0; slot < vs->elements.size() && slot < 16; slot++) {
      auto [usage, usageIndex] = vs->elements[slot];
      uint32_t streamOffset = 0, type = 0;
      bool found = false;
      auto lookup = [&](uint32_t& stream, uint32_t& flags) {
        for (uint32_t e = 0; e < declCount; e++) {
          const uint32_t element = declaration + 52 + e * 12;
          const uint32_t usageWord = addressSpace.Load32(element + 8);
          if (((usageWord >> 16) & 255) != usage || ((usageWord >> 8) & 255) != usageIndex) continue;
          stream = addressSpace.Load32(element);
          flags = addressSpace.Load32(element + 4);
          return true;
        }
        return false;
      };
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
      if (cached) {
        if (const auto* match = bank->Find(usage, usageIndex)) {
          streamOffset = match->streamOffset;
          type = match->type;
          found = true;
        }
#ifdef NG2_NX_SMOKE
        if (nx::CompareNative()) {
          static thread_local uint64_t checks;
          uint32_t refStream = 0, refType = 0;
          nx::Compared("declaration", checks, lookup(refStream, refType) == found &&
                       refStream == streamOffset && refType == type);
        }
#endif
      } else
#endif
      {
        found = lookup(streamOffset, type);
      }
      if (!found) continue;
      const uint32_t stream = streamOffset >> 16;
      const auto fetchSlot = 95 - std::min(stream, 95u);
      shared.vertexElements[slot][0] = fetchSlot;
      shared.vertexElements[slot][1] = (streamOffset & 0xffff) / 4;
      shared.vertexElements[slot][2] = inlineData && stream == 0 ? inlineData->stride / 4 : strides[stream];
      shared.vertexElements[slot][3] = ElementFlags(type);
      fetchMask[fetchSlot / 32] |= 1u << (fetchSlot % 32);
    }
  }

  // Vertex data the shader reads (inline data is synced when it has been
  // written).
  // (the slots the shaders fetch, in order: their bits, not all 96 tested)
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  uint32_t deferredMatrices = 0, deferredPose = 0, indexedPool = 0;
  uint32_t instanceVertices = 0;
  bool instanceTransform = false;
#endif
  const uint32_t slots = inlineData ? 95u : 96u;
  for (uint32_t word = 0, bits = fetchMask[0]; word < 3; bits = ++word < 3 ? fetchMask[word] : 0) {
    for (; bits; bits &= bits - 1) {
      const uint32_t i = word * 32 + uint32_t(std::countr_zero(bits));
      if (i >= slots) {
        break;
      }
      uint32_t word0 = shared.vertexFetch[i][0];
      uint32_t word1 = shared.vertexFetch[i][1];
      if ((word0 & 3) != uint32_t(xenos::FetchConstantType::kVertex)) {
        continue;
      }
      uint32_t address = word0 & 0xFFFFFFFC;
      uint32_t size = word1 & 0x3FFFFFC;  // size in dwords at bit 2: bytes
      if (size && size <= (16u << 20)) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
        if (i == 94 && !inlineData && !memExport && !g_frameMemExport && !g_exportedGuestMemory &&
            ps && nx::NativeEnabled() && xenos::PrimitiveType(primitive) == xenos::PrimitiveType::kTriangleStrip &&
            (fetchMask[2] & 0x80000000u) && nx::GeometryVertex::palette(shared.vertexFetch[94]) &&
            nx::GeometryVertex::valid(shared.vertexFetch[95]) &&
            nx::InstanceVertex::separate(shared.vertexFetch[94], shared.vertexFetch[95])) {
          const bool skinned = vs->skin && vs->skin->accepts(vs->entry->hash, ps->entry->hash);
#ifdef NG2_NX_SMOKE
          if (nx::CompareNative()) {
            static thread_local uint64_t checks{};
            bool reference = false;
            for (uint32_t k = 0; k < nx::GeometryVertex::count; ++k) {
              const auto& program = g_ng2Geometry[k];
              reference |= program.skinned && program.accepts(vs->entry->hash, ps->entry->hash);
            }
            nx::Compared("shader-skin", checks, skinned == reference);
          }
#endif
          if (skinned) deferredPose = size;
          if (deferredPose) continue;
          if (const auto prefix = nx::GeometryVertex::rawPalettePrefix(
                  vs->entry->hash, size, ps->entry->vertexFetchMask[2])) {
            SyncGuestMemory(address & 0x1FFFFFFF, size, false, true, false, prefix);
            continue;
          }
          if (indexed && !startVertex && size < (64u << 10) && !g_profile.enabled && !g_traceFile &&
              nx::InstanceVertex::indexedMatrices(vs->entry->hash)) {
            // Use the maximum of the actual converted index buffer. Slot
            // 95 is disjoint and no later fetch can overlap slot 94.
            indexedPool = size;
            continue;
          }
        }
        if (i == 94 && indexed && !inlineData && !startVertex && !memExport && !g_frameMemExport &&
            !g_exportedGuestMemory && (fetchMask[2] & 0x80000000u) &&
            vs->entry->hash == nx::InstanceVertex::hash && ps && nx::NativeEnabled() &&
            nx::InstanceVertex::compatible(ps->entry->hash,
                xenos::PrimitiveType(primitive) == xenos::PrimitiveType::kTriangleStrip) &&
            nx::InstanceVertex::separate(shared.vertexFetch[94], shared.vertexFetch[95])) {
          deferredMatrices = size;
          continue;
        }
#endif
        SyncGuestMemory(address & 0x1FFFFFFF, size, false, i == 94, i == 95);
      }
    }
  }

  // Viewport: hardware transform, or positions in pixels.
  reg::PA_CL_VTE_CNTL vte;
  vte.value = regWord(0x2206);
  HostTexture* sizeSource = target ? target : depth;
  float targetWidth = float(sizeSource->width);
  float targetHeight = float(sizeSource->height);
  // The guest's viewport is in guest pixels; the target has scale host
  // pixels for each.
  float scale = ScaleOf(sizeSource->halfScale);
  shared.resolutionScale = scale;
  // D3D's pixel centers (PA_SU_VTX_CNTL.pix_center 0) are at integer
  // coordinates: shift everything by half a guest pixel, as Xenia does, or
  // full-screen passes sample between texels and blurs drift.
  reg::PA_SU_VTX_CNTL vtxControl;
  vtxControl.value = regWord(0x2302);
  float halfPixel = REXCVAR_GET(half_pixel_offset) &&
                            vtxControl.pix_center == xenos::PixelCenter::kD3DZero
                        ? 0.5f
                        : 0.0f;
  RenderViewport viewport(0.0f, 0.0f, targetWidth, targetHeight, 0.0f, 1.0f);
  if (vte.vport_x_scale_ena) {
    float xScale = regFloat(0x210F) * scale;
    float xOffset = regFloat(0x2110) * scale;
    float yScale = regFloat(0x2111) * scale;
    float yOffset = regFloat(0x2112) * scale;
    float zScale = regFloat(0x2113), zOffset = regFloat(0x2114);
    viewport = RenderViewport(xOffset - std::fabs(xScale), yOffset - std::fabs(yScale),
                              2.0f * std::fabs(xScale), 2.0f * std::fabs(yScale),
                              // Window z = zOffset + z * zScale, as on Xenos: a
                              // negative scale (reversed depth) stays reversed,
                              // which Vulkan allows (minDepth > maxDepth).
                              zOffset, zOffset + zScale);
    // The host viewport is always top-down with positive sizes. D3D's usual
    // negative Y scale is what -fvk-invert-y (on every translated vertex
    // shader) expects; mirror only the unusual signs.
    shared.ndcTransform[0] = xScale < 0 ? -1.0f : 1.0f;
    shared.ndcTransform[1] = yScale < 0 ? 1.0f : -1.0f;
    // The half pixel moves the geometry, not the viewport (which clips): as
    // Xenia's ndc_offset. A host pixel is 1/|scale| in NDC; y is negated by
    // the shaders' -fvk-invert-y after this transform.
    if (xScale != 0.0f && yScale != 0.0f) {
      shared.ndcTransform[2] = halfPixel * scale / std::fabs(xScale);
      shared.ndcTransform[3] = -halfPixel * scale / std::fabs(yScale);
    }
  } else {
    // Window coordinates (guest pixels): map them to NDC over the target.
    shared.ndcTransform[0] = 2.0f * scale / targetWidth;
    shared.ndcTransform[1] = -2.0f * scale / targetHeight;
    shared.ndcTransform[2] = -1.0f + halfPixel * shared.ndcTransform[0];
    shared.ndcTransform[3] = 1.0f + halfPixel * shared.ndcTransform[1];
  }

  // Float constants, little-endian.
  if (g_traceConstants) {
    std::fwrite(addressSpace.Virtual(device + 0x780), 1, 256 * 16, g_traceConstants);
    if (g_tracePsConstants) {
      std::fwrite(addressSpace.Virtual(device + 0x1780), 1, 224 * 16, g_tracePsConstants);
    }
  }
  // Only copy the registers the shader actually reads.
  auto primitiveType = xenos::PrimitiveType(primitive);
  Upload vsConstants{};
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  bool freshVertex = false;
#endif
  auto uploadConstants = [&](const ShaderCacheEntry* shader, uint32_t offset, uint32_t registers) {
    if (!shader) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
      // Depth-only draws still bind a valid PS range. No shader reads it.
      if (!g_unusedPixelConstants.buffer) g_unusedPixelConstants = Allocate(registers * 16);
      return g_unusedPixelConstants;
#else
      return Allocate(registers * 16);
#endif
    }
    const auto& mask = shader->floatConstantMask;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    if (bank) {
      const unsigned stage = offset == 0x1780;
      auto& cached = g_constantUploads[stage];
      if (cached.bank == bank && cached.shader && !bank->UniformChanged(stage, mask) &&
          (cached.shader == shader || nx::NativeBank::Covers(cached.shader->floatConstantMask, mask))) {
#ifdef NG2_NX_SMOKE
        if (nx::CompareNative()) {
          static thread_local uint64_t checks;
          bool same = true;
          for (unsigned i = 0; i < registers; ++i)
            if (mask[i / 64] & (uint64_t(1) << (i % 64)))
              same &= !std::memcmp(cached.upload.data + 16 * i, bank->Words(offset + 16 * i), 16);
          nx::Compared("uniform", checks, same);
          if (cached.shader != shader) {
            static thread_local uint64_t subsetChecks;
            nx::Compared("uniform-subset", subsetChecks, same);
          }
        }
#endif
        if (nx::perfEnabled) {
          ++g_pipelineStats.uniformHits[stage];
          g_pipelineStats.uniformSubset[stage] += cached.shader != shader;
        }
        return cached.upload;
      }
      // A cached vertex range may still be referenced by queued draws.
      // Write c20 only while both stages are new for this draw. Keep the
      // original offsets and cache masks for both of the shader bindings.
      const bool pack = stage && nx::ColorRegister::accepts(freshVertex, vs->entry->hash,
          vs->entry->floatConstantMask, shader->hash, mask);
      auto upload = pack ? vsConstants : Allocate(registers * 16);
      if (pack) {
        constexpr auto color = nx::ColorRegister::offset;
        std::memcpy(upload.data + color, bank->Words(offset + color), 16);
#ifdef NG2_NX_SMOKE
        if (nx::CompareNative()) {
          static thread_local uint64_t checks = 0;
          bool same = registers == 224 && offset == 0x1780 && !(upload.address & 255u);
          for (uint32_t i = 0; i < 256; ++i) {
            if (vs->entry->floatConstantMask[i / 64] & (1ull << (i % 64)))
              same &= i != 20 && !std::memcmp(upload.data + i * 16, bank->Words(0x780 + i * 16), 16);
          }
          same &= !std::memcmp(upload.data + 320, bank->Words(0x1780 + 320), 16);
          nx::Compared("packed-color", checks, same);
        }
#endif
        if (nx::perfEnabled) ++g_pipelineStats.packedColors;
      } else {
        bank->CopyRegisters(upload.data, offset, mask, registers);
        if (!stage) freshVertex = true;
      }
      bank->Uploaded(stage);
      cached = {shader, bank, upload};
      return upload;
    }
#endif
    auto upload = Allocate(registers * 16);
    const auto* source = reinterpret_cast<const uint32_t*>(addressSpace.Virtual(device + offset));
    auto* dest = reinterpret_cast<uint32_t*>(upload.data);
    for (uint32_t word = 0; word < 4; word++) {
      for (uint64_t bits = mask[word]; bits; bits &= bits - 1) {
        uint32_t r = word * 64 + uint32_t(__builtin_ctzll(bits));
        if (r >= registers) {
          break;
        }
        for (uint32_t c = 0; c < 4; c++) {
          dest[r * 4 + c] = rex::byte_swap(source[r * 4 + c]);
        }
      }
    }
    return upload;
  };
  Upload psConstants{};
  auto loadConstants = [&] {
    vsConstants = uploadConstants(vs->entry, 0x780, 256);
    psConstants = uploadConstants(ps ? ps->entry : nullptr, 0x1780, 224);
  };
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  const bool generatedQuad = !indexed && count == 4 && primitiveType == xenos::PrimitiveType::kQuadList;
  // A changed live VS row guarantees a fresh vertex allocation on a
  // miss. A merged draw only consumes the seven captured rows. Leave
  // both cache entries and all pending register writes intact on a hit.
  const bool deferParticle = generatedQuad && !inlineData && bank && ps && g_renderThread.lastParticles &&
      !toggleLog && !g_profile.enabled && !frameTrace && !g_traceFile &&
      nx::ParticleRows::canDefer(*bank, vs->entry->hash, vs->entry->floatConstantMask,
                                ps->entry->hash, ps->entry->floatConstantMask);
  if (!deferParticle) loadConstants();
#else
  loadConstants();
  Upload sharedUpload = Allocate(sizeof(shared));
  std::memcpy(sharedUpload.data, &shared, sizeof(shared));
#endif

  if (toggleLog) {
    struct Seen {
      std::vector<std::pair<uint64_t, std::vector<uint32_t>>> values;  // the last two sets
      std::vector<uint64_t> history;  // the last 8 frames'
      uint64_t frame = 0;
      bool logged = false;
    };
    static std::unordered_map<uint64_t, Seen> seen;
    static std::unordered_map<uint64_t, int> occurrences;
    static uint64_t occurrenceFrame = ~0ull;
    if (occurrenceFrame != g_frameCount) {
      occurrences.clear();
      occurrenceFrame = g_frameCount;
    }
    uint64_t base = vs->entry->hash * 31 + (ps ? ps->entry->hash : 0) * 7 + count;
    uint64_t key = base * 131 + occurrences[base]++;
    std::vector<uint32_t> now;
    auto collect = [&](const uint8_t* data, const uint64_t (&mask)[4], uint32_t registers, uint32_t tag) {
      const auto* words = reinterpret_cast<const uint32_t*>(data);
      for (uint32_t word = 0; word < 4; word++) {
        for (uint64_t bits = mask[word]; bits; bits &= bits - 1) {
          uint32_t r = word * 64 + uint32_t(__builtin_ctzll(bits));
          if (r >= registers) break;
          now.push_back(tag | r);
          for (uint32_t c = 0; c < 4; c++) now.push_back(words[r * 4 + c]);
        }
      }
    };
    collect(vsConstants.data, vs->entry->floatConstantMask, 256, 0);
    if (ps) collect(psConstants.data, ps->entry->floatConstantMask, 224, 0x1000);
    now.insert(now.end(), textureRecords.begin(), textureRecords.end());
    // Render state: the blend/depth/raster registers (tag 0x8000 | register).
    for (uint32_t r = 0x2100; r < 0x2115; r++) now.insert(now.end(), {0x8000u | r, regWord(r), 0, 0, 0});
    for (uint32_t r = 0x2200; r < 0x220C; r++) now.insert(now.end(), {0x8000u | r, regWord(r), 0, 0, 0});
    // The vertex data each fetch slot reads, as the guest memory holds it now
    // (tag 0x2000 | slot, the hash's two halves, address, size).
    for (uint32_t i = 0; i < 96u; i++) {
      if (!(fetchMask[i / 32] & (1u << (i % 32)))) continue;
      uint32_t word0 = shared.vertexFetch[i][0], word1 = shared.vertexFetch[i][1];
      if ((word0 & 3) != uint32_t(xenos::FetchConstantType::kVertex)) continue;
      uint32_t address = (word0 & 0xFFFFFFFC) & 0x1FFFFFFF, size = word1 & 0x3FFFFFC;
      if (!size || size > (16u << 20) || uint64_t(address) + size > GUEST_MEMORY_SIZE) continue;
      uint64_t h = XXH3_64bits(addressSpace.Physical(address), size);
      now.push_back(0x2000 | i);
      now.push_back(uint32_t(h));
      now.push_back(uint32_t(h >> 32));
      now.push_back(address);
      now.push_back(size);
    }
    Seen& s = seen[key];
    if (s.frame + 1 != g_frameCount) {
      s.history.clear();
    }
    uint64_t h = XXH3_64bits(now.data(), now.size() * 4);
    if (s.values.size() < 2 || (s.values[0].first != h && s.values[1].first != h)) {
      if (s.values.size() == 2) s.values.erase(s.values.begin());
      s.values.push_back({h, now});
    }
    s.history.push_back(h);
    if (s.history.size() > 8) s.history.erase(s.history.begin());
    if (!s.logged && s.history.size() == 8) {
      std::unordered_set<uint64_t> distinct(s.history.begin(), s.history.end());
      int switches = 0;
      for (size_t i = 1; i < s.history.size(); i++) switches += s.history[i] != s.history[i - 1];
      // A, B, A: one frame unlike the ones either side (a single-frame glitch
      // as well as a steady flip-flop).
      size_t n = s.history.size();
      bool aba = s.history[n - 1] == s.history[n - 3] && s.history[n - 2] != s.history[n - 1];
      (void)distinct;
      if (aba && switches >= 2 && s.values.size() == 2) {
        s.logged = true;
        const auto& va = s.values[0].second;
        const auto& vb = s.values[1].second;
        std::string diff;
        for (size_t i = 0; i + 4 < va.size() && i + 4 < vb.size(); i += 5) {
          bool same = true;
          for (int c = 1; c <= 4; c++) same = same && va[i + c] == vb[i + c];
          if (!same && (va[i] & 0x8000)) {
            diff += fmt::format(" register {:#x}: {:#x} / {:#x}", va[i] & 0x7FFF, va[i + 1], vb[i + 1]);
          } else if (!same && (va[i] & 0x4000)) {
            diff += fmt::format(" texture slot {} at {:#x}: {}", va[i] & 0xFFF, va[i + 4],
                                va[i + 1] != vb[i + 1] ? fmt::format("descriptor {} / {}", va[i + 1], vb[i + 1])
                                                       : std::string("memory changed"));
          } else if (!same && (va[i] & 0x2000)) {
            diff += fmt::format(" vertex slot {} at {:#x}, {} bytes, changed", va[i] & 0xFFF, va[i + 3], va[i + 4]);
          } else if (!same) {
            float fa[4], fb[4];
            std::memcpy(fa, &va[i + 1], 16);
            std::memcpy(fb, &vb[i + 1], 16);
            diff += fmt::format(" {}c{}: {:.5g},{:.5g},{:.5g},{:.5g} / {:.5g},{:.5g},{:.5g},{:.5g}",
                                va[i] & 0x1000 ? "ps " : "vs ", va[i] & 0xFFF, fa[0], fa[1], fa[2], fa[3],
                                fb[0], fb[1], fb[2], fb[3]);
          }
        }
        REXLOG_INFO("toggle: vs {:016X} ps {:016X} count {} ({} switches in 8 frames):{}", vs->entry->hash,
                    ps ? ps->entry->hash : 0, count, switches, diff);
      }
    }
    s.frame = g_frameCount;
  }

  PipelineKey key = {};
  key.vertexShader = vs->entry->hash;
  key.pixelShader = ps ? ps->entry->hash : 1;  // 0 is the debug shader's
  key.primitive = primitive;
  for (uint32_t i = 0; i < 4; i++) {
    key.colorFormats[i] =
        uint32_t(i < targetCount ? targets[i]->format : RenderFormat::UNKNOWN);
  }
  key.depthFormat = uint32_t(depth ? depth->format : RenderFormat::UNKNOWN);
  key.samples = uint32_t(sizeSource->samples);
  static constexpr uint32_t kBlendControls[4] = {0x2201, 0x2209, 0x220A, 0x220B};
  for (uint32_t i = 0; i < targetCount; i++) {
    key.blendControls[i] = regWord(kBlendControls[i]);
  }
  // A target the pixel shader doesn't write keeps its contents.
  uint32_t written = 0;
  for (uint32_t i = 0; i < 4; i++) {
    written |= (ps && (ps->colorOutputs >> i & 1)) ? 0xFu << (i * 4) : 0;
  }
  key.colorMask = regWord(0x2104) & written & ((1u << (targetCount * 4)) - 1);
  key.depthControl = regWord(0x2200);
  key.stencilMasks = regWord(0x210D);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (depth && (key.depthControl & 1u)) depth->stencilUsed = true;
#endif
  key.cull = mode.value & 0x7;
  key.clipDisabled = (regWord(0x2204) >> 16) & 1;  // PA_CL_CLIP_CNTL.clip_disable
  PolygonOffset(device, mode, primitive, ScaleOf(sizeSource->halfScale), key.depthBias,
                key.slopeDepthBias);
  key.alphaTest = colorControl.alpha_test_enable;
  key.alphaToCoverage = ps && colorControl.alpha_to_mask_enable;  // needs a fragment shader
  // A cut-out (alpha tested against a reference well above 0) drawn
  // multisampled: its pixel shader runs once per sample (cutout_msaa), so
  // each sample takes its own texture read and test and MSAA smooths its
  // edges as it does geometry's, instead of each pixel all in or out (a far
  // fence's wires broke up and crawled). Only these draws pay the extra
  // shading; their depth-only passes too, so a later depth-equal color pass
  // finds the same samples. A reference near 0 ("any alpha at all", mostly
  // blended effects) keeps the plain test: its edges don't show. (Measured:
  // foliage tests at 0.25; a Mission 1 fight with ninpo had 17 multisampled
  // alpha tests, all effects, none at 1/16 or above.)
  if (key.alphaTest && !key.alphaToCoverage && ps && key.samples > 1 &&
      (uint32_t(colorControl.alpha_func) == 4 || uint32_t(colorControl.alpha_func) == 6) &&
      shared.alphaThreshold >= 0.1f && CutoutMsaa(ps->entry)) {
    key.alphaTest = 2;
  }
  // =all colors the skinned draws only (bones in fetch slot 94): other
  // shaders include full-screen passes that would cover them.
  bool skinned = (vs->entry->vertexFetchMask[2] >> 30) & 1;
  // =rigid: the unskinned ones instead, small draws only (not full-screen
  // passes or level geometry).
  static const char* highlight = std::getenv("NG2_DEBUG_HIGHLIGHT");
  bool rigid = highlight && std::strcmp(highlight, "rigid") == 0;
  bool all = highlight && std::strcmp(highlight, "all") == 0;
  if (Highlighted(vs->entry->hash) &&
      (rigid ? !skinned && count > 6 && count < 3000 : skinned || !all) &&
      [&] {  // NG2_DEBUG_EXCLUDE=<hash>,<hash>: never these (full-screen passes)
        static const char* exclude = std::getenv("NG2_DEBUG_EXCLUDE");
        return !exclude || !std::strstr(exclude, fmt::format("{:016X}", vs->entry->hash).c_str());
      }()) {
    key.pixelShader = 0;  // the debug shader's pipelines
    pixelShader = g_debugShader.get();
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    DebugColor(vs->entry->hash, shared.debugColor);
#else
    DebugColor(vs->entry->hash, reinterpret_cast<SharedConstants*>(sharedUpload.data)->debugColor);
#endif
  }
  // NG2_DEBUG_SKIP=<vs hash prefix | ps:<ps hash prefix>>[:<count>],...: those draws aren't made (to
  // find what a picture is made of); NG2_DEBUG_SKIP_BLINK=1: only 3 s of every 6.
  if (static const char* skip = std::getenv("NG2_DEBUG_SKIP"); skip && [&] {
        static const bool blink = std::getenv("NG2_DEBUG_SKIP_BLINK") != nullptr;
        if (blink) {
          static const auto start = std::chrono::steady_clock::now();
          auto secs = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - start).count();
          if ((secs / 3) % 2 == 0) {
            return false;
          }
        }
        std::string hash = fmt::format("{:016X}", vs->entry->hash);
        // ("ps:<prefix>": by the pixel shader's hash instead)
        std::string psHash = ps ? fmt::format("ps:{:016X}", ps->entry->hash) : std::string();
        std::string list = skip;
        for (size_t at = 0; at <= list.size();) {
          size_t end = list.find(',', at);
          if (end == std::string::npos) end = list.size();
          std::string entry = list.substr(at, end - at);
          size_t colon = entry.find(':', entry.rfind("ps:", 0) == 0 ? 3 : 0);
          std::string prefix = entry.substr(0, colon);
          const std::string& against = prefix.rfind("ps:", 0) == 0 ? psHash : hash;
          if (!prefix.empty() && against.compare(0, prefix.size(), prefix) == 0 &&
              (colon == std::string::npos || std::strtoul(entry.c_str() + colon + 1, nullptr, 10) == count)) {
            return true;
          }
          at = end + 1;
        }
        return false;
      }()) {
    return;
  }
  RenderPipeline* pipeline = nullptr;
  // Index data (converted to little-endian).
  uint32_t drawCount = count;
  GeometryDraw geometry;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  // Capture before the index conversion resets startVertex to zero.
  geometry.packedQuad = nx::GeometryVertex::particleQuad(shared.vertexFetch[95], generatedQuad && !inlineData, startVertex);
  geometry.bank = bank;
  if (bank) geometry.registers = bank->Words(0x780);
  if (bank && ps && ((ps->entry->floatConstantMask[0] & (2u | (1u << 30))) ||
                     ps->entry->floatConstantMask[0] == nx::ColorRegister::bit)) {
    geometry.pixel.values = bank->Words(0x1780);
    geometry.pixel.live = uint32_t(ps->entry->floatConstantMask[0]);
  }
#ifdef NG2_NX_SMOKE
  geometry.uploaded = deferParticle ? reinterpret_cast<const uint8_t*>(bank->Words(0x780)) : vsConstants.data;
  geometry.pixel.upload = psConstants.data;
#endif
#endif
  std::optional<RenderIndexBufferView> indexView;
  uint32_t instanceCount = 1;
  if (inlineData && indexed) {
    // Indices arrive later (FlushPendingDraw).
  } else if (indexed) {
    uint32_t indexBuffer = addressSpace.Load32(device + 0x308C);
    if (!indexBuffer) {
      return;
    }
    bool wide = addressSpace.Load32(indexBuffer) & 0x80000000;
    uint32_t address = PhysicalAddress(addressSpace.Load32(indexBuffer + 24));
    uint32_t indexSize = wide ? 4 : 2;
    bool quads = primitiveType == xenos::PrimitiveType::kQuadList;
    const uint8_t* source = addressSpace.Physical(address + startIndex * indexSize);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    if (!wide && !quads && !memExport && !g_frameMemExport && !g_exportedGuestMemory &&
        !deferredMatrices && nx::NativeEnabled() &&
        primitiveType == xenos::PrimitiveType::kTriangleStrip && nx::GeometryVertex::valid(shared.vertexFetch[95])) {
      geometry.indices = source;
      geometry.base = startVertex;
    }
    if (deferredMatrices && !wide && !startVertex && key.vertexShader == nx::InstanceVertex::hash &&
        nx::NativeEnabled() && nx::InstanceVertex::compatible(key.pixelShader,
            primitiveType == xenos::PrimitiveType::kTriangleStrip)) {
      constexpr uint32_t offset = 0x780 + 200 * 16;
      const auto step = bank ? *bank->Words(offset) : addressSpace.Load32(device + offset);
      DrawCost<DrawCosts::Instances> instanceCost;
      const auto strip = InstanceDraw(key, shared, source, count, std::bit_cast<float>(step),
                                      geometry, pipeline, instanceTransform);
      instanceCost.stop();
      if (pipeline) {
        drawCount = strip.indices;
        instanceCount = strip.instances;
        instanceVertices = uint32_t(std::bit_cast<float>(step));
#ifdef NG2_NX_SMOKE
        if (nx::CompareNative()) {
          static thread_local uint64_t checks;
          const uint32_t pitch = drawCount + 1;
          bool same = count == pitch * instanceCount - 1 &&
                      !std::memcmp(vsConstants.data + 200 * 16, &step, sizeof(step));
          for (uint32_t i = 0; i < count; ++i) {
            auto local = g_instanceTemplate[i % pitch];
            auto expected = local == 0xffff ? local : local + (i / pitch) * uint32_t(std::bit_cast<float>(step));
            same &= nx::InstanceStrip::load(source + 2 * i) == expected;
          }
          nx::Compared("instance-strip", checks, same);
        }
#endif
      }
    }
    if (instanceCount > 1) {
      Upload indices = Allocate(drawCount * 2, 16);
      std::memcpy(indices.data, g_instanceTemplate.data(), drawCount * 2);
      indexView = RenderIndexBufferView(RenderBufferReference(indices.buffer, indices.offset),
                                        drawCount * 2, RenderFormat::R16_UINT);
    } else if (!wide && !quads && key.vertexShader != nx::InstanceVertex::hash &&
        count <= nx::IndexCache::maxBytes / 2 && nx::NativeEnabled()) {
      const bool small = geometry.indices && (nx::StaticBounds::rigid(key.vertexShader, key.pixelShader, shared.booleans[0]) ||
          (deferredPose && geometry.pixel.joints() && !nx::ShadowPixel::intact(geometry.pixel.joints())));
      if (count >= (small ? 32u : nx::IndexCache::minBytes / 2))
        indexView = StaticIndexView(indexBuffer, address, startIndex, source, count,
                                    geometry.maximum, geometry.minimum, small);
    }
#endif
    if (!indexView) {
      Upload indices = Allocate(std::max<uint64_t>(ConvertedIndexBytes(drawCount, wide, quads), 4), 16);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
      if (geometry.indices) {
        geometry.maximum = nx::IndexCache::convertStrip(indices.data, source, drawCount, &geometry.minimum);
      } else
#endif
      {
        drawCount = ConvertIndices(indices.data, source, drawCount, wide, quads);
      }
      indexView = RenderIndexBufferView(RenderBufferReference(indices.buffer, indices.offset),
                                        drawCount * indexSize,
                                        wide ? RenderFormat::R32_UINT : RenderFormat::R16_UINT);
    }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    if (indexedPool) {
      const auto step = bank ? *bank->Words(0x780 + 200 * 16) : 0u;
      const auto prefix = geometry.indices && count == drawCount ?
          nx::InstanceVertex::matrixPrefix(indexedPool, geometry.maximum, step) : 0u;
#ifdef NG2_NX_SMOKE
      if (prefix && nx::CompareNative()) {
        static uint64_t checks;
        bool valid = !wide && !startVertex && geometry.uploaded &&
                     !std::memcmp(geometry.uploaded + 200 * 16, &step, sizeof(step));
        for (unsigned j = 0; valid && j < count; ++j) {
          const auto id = nx::InstanceStrip::load(source + 2 * j);
          const auto row = uint32_t((float(id) + 0.5f) / std::bit_cast<float>(step));
          valid = id == 0xffffu || (row + 1) * 48 <= prefix;
        }
        nx::Compared("matrix-indices", checks, valid);
      }
#endif
      SyncGuestMemory(nx::InstanceVertex::streamAddress(shared.vertexFetch[94][0]),
                      indexedPool, false, true, false, prefix);
    }
#endif
  } else if (primitiveType == xenos::PrimitiveType::kQuadList) {
    // Quads become two triangles each.
    uint32_t quads = count / 4;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    if (count == 4 && g_quadIndices.upload.buffer && g_quadIndices.base == startVertex) {
      const auto& upload = g_quadIndices.upload;
      drawCount = 6;
      indexView = RenderIndexBufferView(RenderBufferReference(upload.buffer, upload.offset),
                                        24, RenderFormat::R32_UINT);
#ifdef NG2_NX_SMOKE
      if (nx::CompareNative()) {
        static uint64_t checks;
        const auto v = startVertex;
        const uint32_t expected[] = {v, v + 1, v + 2, v, v + 2, v + 3};
        nx::Compared("quad-index", checks, !std::memcmp(upload.data, expected, sizeof(expected)));
      }
#endif
    } else
#endif
    {
      Upload indices = Allocate(uint64_t(quads) * 6 * 4, 16);
      auto* data = reinterpret_cast<uint32_t*>(indices.data);
      for (uint32_t q = 0; q < quads; q++) {
        uint32_t v = startVertex + q * 4;
        uint32_t* out = data + q * 6;
        out[0] = v; out[1] = v + 1; out[2] = v + 2;
        out[3] = v; out[4] = v + 2; out[5] = v + 3;
      }
      drawCount = quads * 6;
      indexView = RenderIndexBufferView(RenderBufferReference(indices.buffer, indices.offset),
                                        drawCount * 4, RenderFormat::R32_UINT);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
      if (count == 4) g_quadIndices = {indices, startVertex};
#endif
    }
    indexed = true;
    startVertex = 0;
  }

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  geometry.pose = deferredPose != 0;
  const bool earlyClip = lateMaterial && !geometry.pose && geometry.indices && !key.clipDisabled &&
      !deferredMatrices && instanceCount == 1 && !pipeline && count == drawCount &&
      key.vertexShader == vs->entry->hash && key.pixelShader == ps->entry->hash &&
      nx::GeometryVertex::fits(vs->scenery->stride, nx::InstanceVertex::streamSize(shared.vertexFetch[95][1]),
                               geometry.base, geometry.maximum);
  if (earlyClip) geometry.stride = vs->scenery->stride;
  else if (lateMaterial) bindTextures();
#else
  constexpr bool earlyClip = false;
#endif
  if (!earlyClip && !pipeline) pipeline = GetPipeline(key, vertexShader, pixelShader, shared, drawCount, geometry);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (deferredPose && !geometry.palette) {
    // The pipeline may fall back to a raw draw after the initial fetch scan.
    // Only proven byte-indexed reads may keep a shared ring bounded.
    const auto prefix = key.vertexShader == vs->entry->hash && key.pixelShader == ps->entry->hash
        ? nx::GeometryVertex::rawPalettePrefix(key.vertexShader, deferredPose, ps->entry->vertexFetchMask[2])
        : 0u;
    SyncGuestMemory(nx::InstanceVertex::streamAddress(shared.vertexFetch[94][0]), deferredPose, false, true,
                    false, prefix);
  }
  const auto* deleted = geometry.pixel.joints();
  unsigned firstUsed = geometry.minimum, lastUsed = geometry.maximum;
  const bool caster = geometry.stride == 28 && key.vertexShader == nx::GeometryVertex::depth;
  // The TU3 depth pair writes c255.x + packed0.w[31:24] to TEXCOORD6.y
  // and word 5's upper half to .x. Its PS uses the same four c30 tests
  // as color. Use this pass's own strip, cut planes and orthographic view.
  const bool cutCaster = caster && geometry.ifUncut && !targetCount &&
      key.pixelShader == nx::ShadowPixel::casterPixel && key.primitive == uint32_t(xenos::PrimitiveType::kTriangleStrip);
  if (geometry.palette && geometry.indices && !inlineData && !canOverwrite && instanceCount == 1 &&
      indexView && indexView->buffer.ref == g_staticIndices.buffer.get() && deleted &&
      !nx::ShadowPixel::intact(deleted) && !(key.depthControl & 1u) && key.samples == 1 &&
      (cutCaster || nx::MaterialPixel::jointPair(key.vertexShader, key.pixelShader) ||
       nx::MaterialPixel::intactNormal(key.vertexShader, key.pixelShader) != nx::MaterialPixel::unormCount)) {
    auto& pool = g_staticIndices;
    const auto offset = uint32_t(indexView->buffer.offset);
    nx::CutStrip::Key cut{pool.cache.generation(offset), offset, geometry.skinOffset,
        g_skins.cache.pool[geometry.skinOffset / nx::SkinStream::pageSize].generation,
        geometry.base, geometry.stride, drawCount, {}};
    std::memcpy(cut.ids, deleted, 16);
    bool hit;
    auto read = [&] {
      return ShadowRead(nx::InstanceVertex::streamAddress(shared.vertexFetch[95][0]),
                        nx::InstanceVertex::streamSize(shared.vertexFetch[95][1]));
    };
    auto* filtered = g_cutStrips.lookup(g_frameCount, g_frame, cut, pool.cache, pool.shadow.get(),
                                         pool.mapped, read, hit);
    if (hit && nx::perfEnabled) ++g_pipelineStats.cutHits;
    if (filtered && filtered->first <= filtered->last && filtered->last <= geometry.maximum) {
      firstUsed = filtered->first;
      lastUsed = filtered->last;
#ifdef NG2_NX_SMOKE
      if (nx::CompareNative()) {
        static uint64_t checks[2]{};
        const auto* indices = pool.mapped + filtered->offset;
        const auto* stream = g_skins.mapped + geometry.skinOffset;
        bool valid = geometry.pixel.upload && !std::memcmp(geometry.pixel.upload + 480, cut.ids, 16);
        float edge[3]{};
        uint16_t vertices[3]{};
        unsigned run = 0;
        for (unsigned j = 0; j < filtered->count && valid; ++j) {
          uint16_t id;
          std::memcpy(&id, indices + 2*j, 2);
          if (id == 0xffff) { run = 0; continue; }
          if (id < firstUsed || id > lastUsed) { valid = false; break; }
          vertices[run % 3] = id;
          edge[run++ % 3] = float(stream[(geometry.base + id)*geometry.stride + 15]) + .1f;
          if (!filtered->unaffected || run < 3) continue;
          if (vertices[0] == vertices[1] || vertices[1] == vertices[2] || vertices[0] == vertices[2]) continue;
          const auto [lo, hi] = std::minmax_element(edge, edge + 3);
          for (const auto bits : cut.ids) {
            const auto plane = std::bit_cast<float>(bits);
            valid &= plane < *lo - .5f || plane > *hi + .5f;
          }
        }
        nx::Compared(filtered->unaffected ? "cut-unaffected" : "cut-range",
                     checks[filtered->unaffected], valid);
      }
#endif
      if (nx::perfEnabled && (firstUsed || lastUsed < geometry.maximum)) ++g_pipelineStats.cutNarrow;
      if (filtered->unaffected && geometry.ifUncut) {
        pipeline = geometry.ifUncut;
        if (nx::perfEnabled) ++g_pipelineStats.cutEarly;
      }
    }
    if (filtered && filtered->count < drawCount) {
#ifdef NG2_NX_SMOKE
      if (nx::CompareNative()) {
        static uint64_t checks;
        nx::Compared("cut-strip", checks, geometry.pixel.upload &&
            !std::memcmp(geometry.pixel.upload + 30*16, cut.ids, 16) &&
            nx::CutStrip::verify(cut, pool.shadow.get() + offset, g_skins.mapped + geometry.skinOffset,
                                 pool.mapped + filtered->offset, filtered->count));
      }
#endif
      if (nx::perfEnabled) {
        ++g_pipelineStats.cutDraws;
        g_pipelineStats.cutSaved += drawCount - filtered->count;
      }
      drawCount = filtered->count;
      if (!drawCount) return;
      indexView = RenderIndexBufferView(RenderBufferReference(pool.buffer.get(), filtered->offset),
                                        drawCount * 2, RenderFormat::R16_UINT);
    }
  }
  const bool fixedDepth = nx::StaticBounds::depth(key.vertexShader, key.pixelShader, geometry.stride);
  bool stationaryRigid = false;
  nx::OpaqueSpan opaque;
  if (geometry.stride && geometry.indices && !geometry.pose && !geometry.palette && !inlineData &&
      geometry.registers && !memExport && !g_frameMemExport && !g_exportedGuestMemory &&
      (targetCount == 1 || (fixedDepth && !targetCount)) && !deferredMatrices && !canOverwrite && !deferParticle &&
      (fixedDepth || nx::StaticBounds::supported(key.vertexShader)) && nx::GeometryVertex::valid(shared.vertexFetch[95])) {
    DrawCost<DrawCosts::Bounds> boundsCost;
    const auto addr = nx::InstanceVertex::streamAddress(shared.vertexFetch[95][0]);
    const auto size = nx::InstanceVertex::streamSize(shared.vertexFetch[95][1]);
    const auto* stream = FindLiveRange((uint64_t(addr) << 32) | size);
    if (stream && !stream->late && !stream->dynamic &&
        stream->changedFrame < g_frameCount && !OverlapsLateCopy(addr, size)) {
      const auto region = nx::StaticBounds::region(addr, size, geometry.stride, geometry.base,
                                                    geometry.maximum, geometry.minimum);
      const auto* meshEntry = region.size ? g_staticBounds.lookup(g_frameCount, region.address, region.size,
          geometry.stride, g_shadowStamp, ShadowUnchanged, ShadowRead) : nullptr;
      const auto* box = meshEntry ? &meshEntry->bounds : nullptr;
      const bool sameUV = meshEntry && meshEntry->sameUV;
      const bool regularPositions = meshEntry && meshEntry->regularPositions;
      const bool regularNormals = meshEntry && meshEntry->regularNormals;
      const bool rigid = nx::StaticBounds::rigid(key.vertexShader, key.pixelShader, shared.booleans[0]);
      bool still = false;
      const bool outside = box && (rigid ?
          g_staticBounds.rigidOutside(*meshEntry, geometry.registers, shared.ndcTransform, g_frameCount, still) :
          g_staticBounds.projection.outside(*box, geometry.registers + 21 * 4, shared.ndcTransform));
      // The front-to-back path needs an actual opaque Z writer.
      // Exclude EQUAL ties, alpha/stencil, bias, MSAA, inline/ring data,
      // partial color masks and any potentially mutable vertex stream.
      if (!outside && box && depth && key.depthControl == 0x700766 && key.samples == 1 &&
          key.colorMask == 15 && key.blendControls[0] == 0x10001 && !key.alphaTest &&
          !key.alphaToCoverage && !key.depthBias && !key.slopeDepthBias && !key.clipDisabled &&
          geometry.skinOffset == nx::SkinStream::miss && !g_profile.enabled &&
          !g_traceFile && !frameTrace && !toggleLog && targetWidth == 960 && targetHeight == 540 &&
          nx::OpaqueSpan::mesh(key.vertexShader, key.pixelShader)) {
        opaque = nx::OpaqueSpan::project(box->lo, box->hi, geometry.registers + 84,
                                        viewport.minDepth, viewport.maxDepth);
        if (nx::perfEnabled) g_pipelineStats.sceneEligible += opaque.valid();
      }
      if (nx::perfEnabled && fixedDepth && box) {
        ++g_pipelineStats.fixedDepth;
        g_pipelineStats.fixedDepthCulled += outside;
      }
      if (nx::perfEnabled && rigid) {
        // A culled stream never reaches pipeline selection. Count this
        // candidate here and do not count the visible path twice.
        if (earlyClip) {
          ++g_pipelineStats.rigidDraws;
          geometry.rigidCounted = true;
        }
        stationaryRigid = still;
        g_pipelineStats.rigidTested += box != nullptr;
        g_pipelineStats.rigidStill += still;
        g_pipelineStats.rigidCulled += outside;
      }
      if (outside) {
#ifdef NG2_NX_SMOKE
        if (nx::CompareNative()) {
          static uint64_t checks[2];
          nx::Compared(fixedDepth ? "caster-clip" : "static-clip", checks[fixedDepth],
              region.address <= addr + (geometry.base + geometry.minimum) * geometry.stride &&
              region.address + region.size >= addr + (geometry.base + geometry.maximum + 1) * geometry.stride &&
              nx::RestMesh::Bounds::check(ShadowRead(region.address, region.size),
              geometry.stride, region.size / geometry.stride, true,
              vsConstants.data + 21 * 16, shared.ndcTransform));
        }
#endif
        if (nx::perfEnabled) {
          ++g_pipelineStats.culledStrips;
          g_pipelineStats.earlyRejected += earlyClip;
        }
        return;
      }
      nx::StripBlocks::LightSource lightSource;
      boundsCost.stop();
      // Compress only R16 static strips with the same pinned index snapshot
      // used to compute their range. Never change the draw order, vertex
      // base, shadow pass, or potentially mutable/skinned geometry.
      // Blending and alpha testing cannot give a clipped triangle coverage.
      // Match the same fixed c21 vertex transform and preserve strip parity.
      if (!fixedDepth && depth && targetCount == 1 && targetWidth == 960 && targetHeight == 540 &&
          instanceCount == 1 && drawCount > 1024 && drawCount == count && key.depthControl == 0x700766 &&
          key.samples == 1 && !key.alphaToCoverage &&
          !key.depthBias && !key.slopeDepthBias && !key.clipDisabled && !g_traceFile && !frameTrace &&
          !g_profile.enabled && !toggleLog && indexView && indexView->buffer.ref == g_staticIndices.buffer.get() &&
          geometry.skinOffset == nx::SkinStream::miss && geometry.minimum <= geometry.maximum &&
          uint64_t(addr) + size <= (512u << 20) &&
          nx::GeometryVertex::fits(geometry.stride, size, geometry.base, geometry.maximum)) {
        DrawCost<DrawCosts::Strips> stripCost;
        const auto offset = uint32_t(indexView->buffer.offset);
        const auto* src = g_staticIndices.shadow.get() + offset;
        const auto stride = uint32_t(geometry.stride);
        const nx::StripBlocks::Key mesh{g_staticIndices.cache.generation(offset), offset,
            addr + stride * (geometry.base + geometry.minimum),
            stride * (geometry.maximum - geometry.minimum + 1), stride, geometry.minimum, drawCount};
        const auto available = g_stripBlocks.frame == g_frameCount;
        const auto builds = available ? g_stripBlocks.buildLeft : nx::StripBlocks::buildBudget;
        const auto tests = available ? g_stripBlocks.testLeft : nx::StripBlocks::testBudget;
        const auto priorShared = available ? g_stripBlocks.sharedTests : 0;
        const auto priorInside = available ? g_stripBlocks.insideBlocks : 0;
        const auto priorReuse = available ? g_stripBlocks.reusedTests : 0;
        const auto filtered = g_stripBlocks.select(g_frameCount, mesh, src, g_shadowStamp, ShadowUnchanged,
                                                  ShadowRead, geometry.registers + 84, shared.ndcTransform, &box,
                                                  &lightSource);
        if (nx::perfEnabled) {
          g_pipelineStats.parentBlocks += g_stripBlocks.sharedTests - priorShared;
          g_pipelineStats.insideBlocks += g_stripBlocks.insideBlocks - priorInside;
          g_pipelineStats.retainedBlocks += g_stripBlocks.reusedTests - priorReuse;
          ++g_pipelineStats.blockCalls;
          g_pipelineStats.blockInputs += drawCount;
          g_pipelineStats.blockBuilt += builds - g_stripBlocks.buildLeft;
          g_pipelineStats.blockTested += tests - g_stripBlocks.testLeft;
        }
        if (filtered.row) {
          Upload output{};
          bool reused = false;
          if (filtered.count) {
            auto& arena = g_packedIndices;
            arena.ensure();
            const auto packed = filtered.store(arena.pages, g_frame, arena.mapped, src, reused);
            if (packed != nx::StripBlocks::Pages::miss) {
              output.buffer = arena.buffer.get();
              output.offset = packed;
              output.data = arena.mapped + packed;
            } else {
              output = Allocate(filtered.count * 2, 16);
              filtered.write(output.data, src);
            }
          }
#ifdef NG2_NX_SMOKE
          if (nx::CompareNative()) {
            static uint64_t checks;
            nx::Compared("strip-blocks", checks, vsConstants.data &&
                filtered.verify(src, output.data, ShadowRead(mesh.address, mesh.size),
                                vsConstants.data + 21*16, shared.ndcTransform));
          }
#endif
          if (nx::perfEnabled) {
            ++g_pipelineStats.blockReduced;
            g_pipelineStats.blockOmitted += !filtered.count;
            g_pipelineStats.earlyRejected += earlyClip && !filtered.count;
            g_pipelineStats.blockSaved += drawCount - filtered.count;
            if (!reused) g_pipelineStats.blockUpload += filtered.count * 2;
          }
          drawCount = filtered.count;
          if (!drawCount) return;
          indexView = RenderIndexBufferView(RenderBufferReference(output.buffer, output.offset),
                                            drawCount * 2, RenderFormat::R16_UINT);
        }
      }
      DrawCost<DrawCosts::Lighting> lightingCost;
      if (earlyClip && box && drawCount >= 256 &&
          (regularPositions || (lightSource.blocks && lightSource.blocks->regularPositions)) &&
          (key.vertexShader == nx::GeometryVertex::dualUV ||
           nx::BoundedView::accepts(key.vertexShader, geometry.registers))) {
        geometry.boundedViewInputs = drawCount;
        // Completed strip and stream bounds cover all contributing
        // vertices. The dynamic descriptors are compared after binding.
        geometry.sameUV = key.vertexShader == nx::BoundedView::detail && (shared.booleans[0] & 12u) == 8u &&
                          (sameUV || (lightSource.blocks && lightSource.blocks->sameUV));
        if (geometry.sameUV || key.vertexShader == nx::GeometryVertex::dualUV)
          geometry.middleFog = nx::BoundedView::identityNdc(shared.ndcTransform) &&
                               nx::BoundedView::middleFog(geometry.registers, box->lo, box->hi);
        geometry.grayAmbient = geometry.middleFog && geometry.sameUV &&
            (regularNormals || (lightSource.blocks && lightSource.blocks->regularNormals)) &&
            nx::BoundedView::grayLighting(geometry.registers);
#ifdef NG2_NX_SMOKE
        if (nx::CompareNative()) {
          static uint64_t checks;
          bool valid = true, inRange = true;
          float camera[3]{}, fog[4]{};
          if (geometry.middleFog) {
            std::memcpy(camera, geometry.uploaded + 16*16, sizeof(camera));
            std::memcpy(fog, geometry.uploaded + 43*16, sizeof(fog));
          }
          const auto* vertices = ShadowRead(addr, size);
          for (unsigned i = 2; i < count && valid; ++i) {
            const auto a = nx::StripBlocks::index(geometry.indices, i-2);
            const auto b = nx::StripBlocks::index(geometry.indices, i-1);
            const auto c = nx::StripBlocks::index(geometry.indices, i);
            if (a == 65535 || b == 65535 || c == 65535 || a == b || a == c || b == c) continue;
            for (auto id : {a,b,c}) {
              const auto* pos = vertices + (geometry.base + id) * geometry.stride;
              float delta[3]{};
              for (unsigned j = 0; j < 3; ++j) {
                uint32_t word;
                std::memcpy(&word, pos + 4*j, 4);
                const auto bits = __builtin_bswap32(word) & 0x7fffffffu;
                if (geometry.middleFog)
                  delta[j] = camera[j] - std::bit_cast<float>(__builtin_bswap32(word));
                valid &= !bits || (bits >= 0x27800000u && bits <= 0x47800000u);
              }
              if (geometry.middleFog) {
                const float d = std::sqrt((delta[2]*delta[2] + delta[0]*delta[0]) + delta[1]*delta[1]);
                inRange &= d >= fog[1] && d < fog[2];
              }
            }
          }
          if (geometry.middleFog) {
            static uint64_t fogChecks;
            nx::Compared("middle-fog", fogChecks, inRange &&
                         shared.ndcTransform[0] == 1.0f && shared.ndcTransform[1] == 1.0f &&
                         shared.ndcTransform[2] == 0.0f && shared.ndcTransform[3] == 0.0f);
          }
          nx::Compared("bounded-position", checks, valid);
        }
#endif
      }
      // Only completed static strips can refine the coarse point-light test.
      const unsigned mask = (shared.booleans[0] >> 9) & 15;
      if (earlyClip && mask && box && drawCount >= 256 &&
          nx::ProjectionLight::profile(key.vertexShader).packedShadow()) {
        const auto* lamps = geometry.registers + 96 * 4;
        auto retained = box->lightMask(lamps, mask);
        if (mask == 15 && retained && lightSource.blocks) {
          const auto scans = g_stripBlocks.lightScans;
          const auto coarse = retained;
          retained = g_stripBlocks.refineLights(lightSource, lamps, coarse, ShadowRead);
          if (nx::perfEnabled) {
            g_pipelineStats.pointScans += scans - g_stripBlocks.lightScans;
            if (coarse != retained) g_pipelineStats.pointRefined += drawCount;
          }
        }
        geometry.excludedLights = uint8_t(mask & ~retained);
#ifdef NG2_NX_SMOKE
        if (geometry.excludedLights && nx::CompareNative()) {
          static uint64_t checks;
          bool valid = vsConstants.data &&
              !std::memcmp(geometry.registers + 96*4, vsConstants.data + 96*16, 64);
          const auto* vertices = ShadowRead(addr, size);
          const auto* indices = geometry.indices;
          for (unsigned i = 2; i < count && valid; ++i) {
            const auto a = nx::StripBlocks::index(indices,i-2), b = nx::StripBlocks::index(indices,i-1);
            const auto c = nx::StripBlocks::index(indices,i);
            if (a == 65535 || b == 65535 || c == 65535 || a == b || b == c || a == c) continue;
            for (auto id : {a,b,c}) {
              const auto* vertex = vertices + (geometry.base + id)*geometry.stride;
              for (unsigned bits = geometry.excludedLights; bits; bits &= bits-1) {
                float light[4];
                std::memcpy(light, vsConstants.data + (96 + __builtin_ctz(bits))*16, 16);
                float distance2 = 0;
                for (unsigned j = 0; j < 3; ++j) {
                  uint32_t word;
                  std::memcpy(&word, vertex + 4*j, 4);
                  const float delta = light[j] - std::bit_cast<float>(__builtin_bswap32(word));
                  distance2 += delta*delta;
                }
                valid &= std::sqrt(distance2) >= light[3];
              }
            }
          }
          nx::Compared("mesh-point-range", checks, valid);
        }
#endif
      }
    }
  }
  if (earlyClip) {
    // Pipeline selection must see the final descriptors. BindStream
    // independently validates the original index range, even when the
    // packed draw above references only a subset.
    bindTextures();
    geometry.stride = 0;
    pipeline = GetPipeline(key, vertexShader, pixelShader, shared, count, geometry);
  }
  // Reserve the entire bound extent, including its 256-byte padding.
  // The matrix rows begin after the normal shared block and are filled
  // at Swap. Other draws keep the original 1792-byte binding.
  static_assert(sizeof(shared) == nx::InstanceCommand::offset);
  bool indirect = false;
  const auto uniformBytes = nx::InstanceVertex::uniformBytes(instanceCount);
  const auto meshBytes = nx::InstanceVertex::meshBytes(instanceVertices);
  const bool compact = instanceCount == 1 && rawInputs;
  const bool compactWords = nx::DrawWords::compact(textureSlots);
  const auto* bindingWords = compactWords ? g_compactWords[g_frame].captureMaterial(shared)
                                          : g_bindingWords[g_frame].captureDraw(shared, textureSlots);
#ifdef NG2_NX_SMOKE
  if (nx::CompareNative()) {
    static uint64_t checks[2];
    nx::Compared(textureSlots == 1 ? "single-texture" : "material-textures", checks[textureSlots == 1],
                 nx::DrawWords::matches(bindingWords, &shared, compactWords));
  }
#endif
  // Plume consumes the descriptor prefix separately on the CPU. Native
  // shader inputs and the bone palette also have independent bindings.
  // Predict an off-screen draw using this pass's current constants. Only
  // reserve an indirect packet here. Swap can still restore the full draw.
  uint32_t restCull = 0;
  nx::RestRanges::Span trimmed{};
  bool wholeModel = false;
  if (geometry.palette && g_rest && geometry.registers && !memExport && !inlineData && indexed &&
      !meshBytes && instanceCount == 1 && (geometry.stride != 28 || caster) &&
      (targetCount == 1 || (caster && !targetCount)) && !canOverwrite) {
    const auto& job = g_skinPalettes[geometry.poseIndex];
    auto* pose = job.mesh.count ? g_rest->lookup(job.address) : nullptr;
    if (pose && pose->joints >= job.joints) {
      if (auto* entry = g_rest->find(job.mesh, *pose); entry && entry->ready()) {
        const auto* projection = geometry.registers + 29 * 4;
        const auto first = geometry.base + firstUsed, last = geometry.base + lastUsed;
        wholeModel = pose->model.outside(entry->bounds, projection, shared.ndcTransform);
        if (wholeModel || entry->range(first, last).outside(projection, shared.ndcTransform)) {
          entry->pins |= 1u << g_frame;
          restCull = nx::SkinStream::capacity + entry->offset;
#ifdef NG2_NX_SMOKE
          if (nx::CompareNative()) {
            static uint64_t checks[2];
            const auto width = job.mesh.width();
            nx::Compared(caster ? "rest-caster" : "rest-clip", checks[caster],
                         last < job.mesh.count && last >= first &&
                         nx::RestMesh::Bounds::check(g_skins.mapped + restCull + first * width,
                             width, last - first + 1, false, vsConstants.data + 29 * 16, shared.ndcTransform));
          }
#endif
        } else if (geometry.indices && drawCount >= 512 && indexView &&
                   indexView->buffer.ref == g_staticIndices.buffer.get() &&
                   entry->linked && !key.clipDisabled && !g_profile.enabled &&
                   !g_traceFile && !frameTrace && !toggleLog && !(key.depthControl & 1u)) {
          // The pinned view can be the original strip or the post-cut
          // strip. Test this pass's own camera, including for casters.
          const auto off = uint32_t(indexView->buffer.offset);
          const auto* src = g_staticIndices.shadow.get() + off;
          const nx::RestRanges::Key shape{g_staticIndices.cache.generation(off), off, drawCount,
                                          geometry.base, job.mesh.count};
          if (nx::perfEnabled) ++g_pipelineStats.restTested;
          trimmed = g_restRanges.trim(g_frameCount, shape, src, *entry, projection, shared.ndcTransform);
          if (trimmed.count < drawCount) {
            entry->pins |= 1u << g_frame;
            restCull = nx::SkinStream::capacity + entry->offset;
#ifdef NG2_NX_SMOKE
            if (nx::CompareNative()) {
              static uint64_t checks;
              nx::Compared("rest-trim", checks, nx::RestRanges::verify(trimmed, shape, src,
                  g_skins.mapped + restCull, job.mesh.width(), vsConstants.data + 29*16, shared.ndcTransform));
            }
#endif
          }
        }
      }
    }
  }
  // Selection, texture binding and the guest register snapshot all saw
  // the unmodified flags. Only adjust this draw's private GPU copy before
  // SharedUpload compares word 0 with the previous immutable upload.
#ifdef NG2_NX_SMOKE
  const uint32_t originalVertexFlags = shared.booleans[0];
#endif
  if (geometry.inactivePoints) shared.booleans[0] &= ~(uint32_t(geometry.inactivePoints) << 9);
  if (geometry.lightSlots) {
    scratch[sharedIndex].lights.read(geometry.registers, geometry.lightSlots);
    shared.booleans[0] = nx::LightPair::flags(shared.booleans[0], geometry.lightSlots);
  }
  const bool sameUniform = compact && !restCull && !deferredMatrices && !meshBytes && g_lastShared.words &&
                           g_lastShared.frame == g_frameCount &&
                           nx::FogSteps::compatible(geometry.fogVersion, g_lastShared.fogVersion) &&
                           nx::SharedUpload::same(&scratch[g_lastShared.index].data, &shared, geometry.stride != 0) &&
                           (!geometry.lightSlots || (g_lastShared.pair &&
                            scratch[sharedIndex].lights.same(scratch[g_lastShared.index].lights)));
#ifdef NG2_NX_SMOKE
  // The Vulkan oracle's shared allocation includes the texture prefix
  // and a per-draw palette pointer. Neither may change under a queued draw.
  const bool reuseShared = sameUniform && !geometry.palette && g_lastShared.words == bindingWords;
  if (sameUniform && nx::CompareNative()) {
    static uint64_t checks[2]{};
    const auto* prev = g_lastShared.upload.data;
    const auto* now = reinterpret_cast<const uint8_t*>(&shared);
    bool valid = nx::DrawWords::matches(bindingWords, now, compactWords) &&
                 !std::memcmp(prev + 640, now + 640, 56) && !std::memcmp(prev + 1720, now + 1720, 40);
    if (!geometry.stride) {
      for (unsigned i = 89; i < 96; ++i)
        if (fetchMask[2] & (1u << (i - 64))) valid &= !std::memcmp(prev + 696 + i * 8, shared.vertexFetch[i], 8);
    }
    nx::Compared(reuseShared ? "uniform-native" : "uniform-separate", checks[reuseShared], valid);
  }
#else
  const bool reuseShared = sameUniform;
#endif
  unsigned meshSlot = nx::InstanceMeshes::miss;
#ifdef NG2_NX_SMOKE
  uint64_t meshHash = 0;
#endif
  Upload sharedUpload = reuseShared ? g_lastShared.upload : Allocate(uniformBytes + meshBytes);
  if (deferredMatrices) {
    const uint32_t address = nx::InstanceVertex::streamAddress(shared.vertexFetch[94][0]);
    if (instanceCount > 1) {
      // This program never reads guest slot 94. There is no guest buffer
      // copy to order or cache. All other consumers still sync their own data.
      const uint32_t used = instanceCount * nx::InstanceVertex::matrixStride;
      // Keep space after the uniform for the ordinary stream if the
      // dedicated mesh buffer is full or the slot cannot be captured.
      const auto mesh = nx::InstanceVertex::streamAddress(shared.vertexFetch[95][0]);
      const auto bytes = instanceVertices * nx::InstanceVertex::vertexStride;
      const auto* v = ShadowRead(mesh, bytes);
      auto* nativeMesh = sharedUpload.data + uniformBytes;
      g_instanceJobs.push_back({{}, sharedUpload.data, address, instanceCount, drawCount});
      auto& job = g_instanceJobs.back();
      job.transform = instanceTransform;
      float projection[16];
      const bool check = bank && !key.clipDisabled;
      if (check) std::memcpy(projection, bank->Words(0x780 + 29 * 16), sizeof(projection));
      bool meshHit = false;
      if (check) {
        auto& meshes = g_instanceMeshes;
        meshes.ensure();
        meshSlot = meshes.cache.bind(g_frame, g_frameCount, mesh, instanceVertices, v, meshes.mapped,
            g_shadowStamp, ShadowUnchanged, projection, shared.ndcTransform, job.bounds, job.testBounds, meshHit);
        if (meshSlot != nx::InstanceMeshes::miss) nativeMesh = meshes.mapped + meshSlot * meshes.cache.stride;
      }
      if (meshSlot == nx::InstanceMeshes::miss)
        job.testBounds = job.bounds.capture(nativeMesh, v, instanceVertices, check ? projection : nullptr,
                                            shared.ndcTransform);
      indirect = job.indirect = job.testBounds && nx::InstanceCommand::use(drawCount, instanceCount);
#ifdef NG2_NX_SMOKE
      if (nx::CompareNative()) {
        static uint64_t checks = 0;
        nx::Compared("instance-matrix", checks, used == instanceCount * 48 && used <= deferredMatrices &&
                     (!bank || !std::memcmp(vsConstants.data + 29 * 16, bank->Words(0x780 + 29 * 16), 64)));
        static uint64_t meshChecks = 0;
        bool same = meshBytes >= bytes && meshBytes - bytes < 16 && !((sharedUpload.address + uniformBytes) & 255u);
        for (uint32_t i = 0; i < bytes; ++i) same &= nativeMesh[i] == v[i ^ 3u];
        nx::Compared("instance-mesh", meshChecks, same);
        meshHash = XXH3_64bits(nativeMesh, bytes);
      }
#endif
      if (nx::perfEnabled) {
        g_pipelineStats.matrixBound += deferredMatrices;
        g_pipelineStats.matrixCopied += used;
        if (meshHit) g_pipelineStats.meshReused += bytes;
        else g_pipelineStats.meshCopied += bytes;
        ++g_pipelineStats.meshDraws;
      }
#ifdef NG2_NX_SMOKE
      if (check && nx::CompareNative()) {
        static uint64_t comparisons;
        nx::InstanceBounds reference;
        const bool bounded = reference.prepare(v, instanceVertices, projection, shared.ndcTransform);
        bool same = bounded == job.testBounds && reference.regularMesh == job.bounds.regularMesh;
        if (job.testBounds) {
          for (unsigned k = 0; k < 3; ++k)
            same &= reference.lo[k] == job.bounds.lo[k] && reference.hi[k] == job.bounds.hi[k];
          job.mesh.assign(v, v + bytes);
          std::memcpy(job.projection, projection, sizeof(projection));
        }
        nx::Compared("instance-capture", comparisons, same);
      }
#endif
    } else {
      SyncGuestMemory(address, deferredMatrices, false, true);
    }
  }
  if (compact) {
    if (!reuseShared) {
#ifdef NG2_NX_SMOKE
      // Host SPIR-V also reads the descriptor prefix via a buffer address.
      if (nx::CompareNative()) std::memset(sharedUpload.data, 0xcd, sizeof(shared));
      std::memcpy(sharedUpload.data, &shared, nx::BindingWords::bytes);
#endif
      nx::SharedUpload::copy(sharedUpload.data, &shared);
      g_lastShared = {sharedUpload, bindingWords, g_frameCount, sharedIndex, geometry.fogVersion, geometry.lightSlots != 0};
    }
#ifdef NG2_NX_SMOKE
    if (nx::CompareNative()) {
      static uint64_t checks = 0;
      const auto* src = reinterpret_cast<const uint8_t*>(&shared);
      auto same = [&](unsigned offset, unsigned bytes) {
        return !std::memcmp(sharedUpload.data + offset, src + offset, bytes);
      };
      bool valid = same(0, offsetof(SharedConstants, vertexFetch)) &&
                   same(offsetof(SharedConstants, ndcTransform), sizeof(shared) - offsetof(SharedConstants, ndcTransform));
      for (unsigned i = 0; i < 96; ++i)
        if (fetchMask[i / 32] & (1u << (i % 32)))
          valid &= i >= 89 && (geometry.stride || same(offsetof(SharedConstants, vertexFetch) + i * 8, 8));
      nx::Compared("shared-ranges", checks, valid);
      if (reuseShared) {
        static uint64_t reuseChecks = 0;
        nx::Compared("shared-reuse", reuseChecks, valid && nx::DrawWords::matches(bindingWords, src, compactWords) &&
                     sharedUpload.address && sharedIndex != g_lastShared.index && !indirect);
      }
    }
#endif
  } else {
    std::memcpy(sharedUpload.data, &shared, sizeof(shared));
    g_lastShared.words = nullptr;
  }
  if (geometry.lightSlots) {
    if (!reuseShared) scratch[sharedIndex].lights.write(sharedUpload.data);
    if (nx::perfEnabled) ++(reuseShared ? g_pipelineStats.pairReuses : g_pipelineStats.pairWrites);
#ifdef NG2_NX_SMOKE
    if (nx::CompareNative()) {
      static uint64_t checks[2]{};
      const auto active = (originalVertexFlags >> 9) & 15u;
      const auto masked = active & ~geometry.excludedLights;
      const bool remap = geometry.lightSlots > nx::LightPair::low;
      bool ok = geometry.uploaded && geometry.stride == 28 && geometry.fogVersion &&
                geometry.sameUV && key.vertexShader == nx::BoundedView::detail && !geometry.pose &&
                (!remap || ((active == 7 || active == 15) && masked == geometry.lightSlots &&
                            std::popcount(masked) <= 2));
      unsigned next = 0;
      for (unsigned i = 0; ok && i < 4; ++i) {
        if (!(geometry.lightSlots & (1u << i))) continue;
        const auto* bytes = sharedUpload.data + nx::LightPair::offset + 48 * next++;
        for (unsigned field = 0; field < 3; ++field)
          ok &= !std::memcmp(bytes + 16*field, geometry.uploaded + (96 + i + 4*field) * 16,
                             field == 0 ? 16 : 12);
      }
      uint32_t word;
      std::memcpy(&word, sharedUpload.data + offsetof(SharedConstants, booleans), 4);
      const auto bits = remap ? ((1u << next) - 1) : (active & ~geometry.inactivePoints);
      ok &= word == ((originalVertexFlags & ~(15u << 9)) | (bits << 9));
      nx::Compared(remap ? "light-remap" : "light-pair", checks[remap], ok);
    }
#endif
  }
  // Row 104 overlaps guest vertex declarations. Only the two native
  // middle-ramp layouts read it. Never patch an earlier queued upload.
  if (geometry.fogVersion) {
    if (!reuseShared) g_fogSteps.write(sharedUpload.data);
    if (nx::perfEnabled) ++(reuseShared ? g_pipelineStats.fogReuses : g_pipelineStats.fogWrites);
#ifdef NG2_NX_SMOKE
    if (nx::CompareNative()) {
      static uint64_t checks[2]{};
      bool ok = geometry.uploaded && geometry.stride && !geometry.pose &&
                geometry.fogVersion == g_fogSteps.version && !RoundTowardZero();
      if (ok) {
        float fog[16], reference[4];
        std::memcpy(fog, geometry.uploaded + 43*16, sizeof(fog));
        for (unsigned k = 0; k < 3; ++k) reference[k] = fog[12+k] + -fog[8+k];
        reference[3] = -fog[3] + 1.0f;
        ok = !std::memcmp(reference, sharedUpload.data + nx::FogSteps::offset, sizeof(reference));
      }
      nx::Compared(reuseShared ? "fog-step-reuse" : "fog-steps", checks[reuseShared], ok);
    }
#endif
  }
  if (nx::perfEnabled) {
    g_pipelineStats.sharedUploads += !reuseShared;
    g_pipelineStats.sharedCompact += compact && !reuseShared;
    g_pipelineStats.sharedReuse += reuseShared;
    g_pipelineStats.pointUploadReuses += geometry.inactivePoints && reuseShared;
  }
#ifdef NG2_NX_SMOKE
  if (geometry.inactivePoints && nx::CompareNative()) {
    static thread_local uint64_t checks;
    uint32_t word;
    std::memcpy(&word, sharedUpload.data + offsetof(SharedConstants, booleans), sizeof(word));
    const auto flags = originalVertexFlags;
    nx::Compared("point-upload", checks, earlyClip && geometry.stride && geometry.boundedViewInputs &&
        !geometry.pose && (geometry.inactivePoints & ~geometry.excludedLights) == 0 &&
        word == nx::LightPair::flags(flags & ~(uint32_t(geometry.inactivePoints) << 9),
                                     geometry.lightSlots) &&
        word == shared.booleans[0] && flags != word);
  }
#endif
#endif
  if (!pipeline) {
    return;
  }

  if (Tracing()) {
    for (size_t slot = 0; slot < vs->elements.size(); slot++) {
      TraceLog("  element {} usage {}/{}: fetch {} offset {} stride {} flags {:#x}", slot,
                  vs->elements[slot].first, vs->elements[slot].second,
                  shared.vertexElements[slot][0], shared.vertexElements[slot][1],
                  shared.vertexElements[slot][2], shared.vertexElements[slot][3]);
    }
    TraceLog("  fetch95 {:08x} {:08x} fetch94 {:08x} {:08x} vs container {:#x} ps container {:#x}",
                shared.vertexFetch[95][0], shared.vertexFetch[95][1], shared.vertexFetch[94][0],
                shared.vertexFetch[94][1], vs->container,
                ps ? ps->container : 0);
    TraceLog("draw prim {} count {} indexed {} vs {:016X} ps {:016X} target {}x{} fmt {} "
                "targets {} mask {:#x} blend {:#x} depth {:#x} vte {:#x} vp {} {} {} {} "
                "base {} indx_offset {:#x} min/max {:#x}/{:#x} colorcontrol {:#x} bools {:08x} "
                "bias {} {} cull {} depthfmt {} depthtex {:x} scissor {} {} {} {} {} key {:016X} "
                "vport {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} z {} {} clip {:#x} mode {:#x} vtx {:#x} {:#x} {:#x} viz {:#x}",
                primitive, count, indexed, vs->entry->hash, ps ? ps->entry->hash : 0,
                sizeSource->width, sizeSource->height, uint32_t(sizeSource->format), targetCount,
                key.colorMask, key.blendControls[0], key.depthControl, vte.value, viewport.x, viewport.y,
                viewport.width, viewport.height, startVertex, regWord(0x2102),
                regWord(0x2101), regWord(0x2100), colorControl.value,
                shared.booleans[4], key.depthBias, key.slopeDepthBias, key.cull, key.depthFormat,
                reinterpret_cast<uintptr_t>(depth), addressSpace.Load32(device + kScissorEnable),
                int32_t(addressSpace.Load32(device + kScissorRect)), int32_t(addressSpace.Load32(device + kScissorRect + 4)),
                int32_t(addressSpace.Load32(device + kScissorRect + 8)), int32_t(addressSpace.Load32(device + kScissorRect + 12)),
                XXH3_64bits(&key, sizeof(key)), regWord(0x210F), regWord(0x2110),
                regWord(0x2111), regWord(0x2112), regWord(0x2113),
                regWord(0x2114), viewport.minDepth, viewport.maxDepth, regWord(0x2204),
                regWord(0x2205), regWord(0x2300), regWord(0x2301),
                regWord(0x2302), regWord(0x2293));
    if (!g_drawStack.empty()) {
      TraceLog("  stack {}", g_drawStack);
    }
    // The constants the shaders read, in full (with a hash of each set), to see
    // what changes between frames.
    auto readConstants = [](const uint8_t* data, const uint64_t (&mask)[4], uint32_t registers,
                            bool full) {
      const auto* words = reinterpret_cast<const uint32_t*>(data);
      std::vector<uint32_t> used;
      std::string text;
      for (uint32_t word = 0; word < 4; word++) {
        for (uint64_t bits = mask[word]; bits; bits &= bits - 1) {
          uint32_t r = word * 64 + uint32_t(__builtin_ctzll(bits));
          if (r >= registers) {
            break;
          }
          for (uint32_t c = 0; c < 4; c++) {
            used.push_back(words[r * 4 + c]);
          }
          if (full) {
            float f[4];
            std::memcpy(f, words + r * 4, sizeof(f));
            text += fmt::format(" c{}={:.5g},{:.5g},{:.5g},{:.5g}", r, f[0], f[1], f[2], f[3]);
          }
        }
      }
      return std::make_pair(XXH3_64bits(used.data(), used.size() * 4), text);
    };
    auto vsc = readConstants(vsConstants.data, vs->entry->floatConstantMask, 256, true);
    auto psc = ps ? readConstants(psConstants.data, ps->entry->floatConstantMask, 224, true)
                  : std::make_pair(uint64_t(0), std::string());
    TraceLog("  consts vs {:016x} ps {:016x}{} |{}", vsc.first, psc.first, psc.second, vsc.second);
  }
  DrawRecord record;
  record.pipeline = pipeline;
  for (uint32_t i = 0; i < targetCount; i++) {
    record.blendConstants |= UsesBlendConstants(key.blendControls[i]);
  }
  if (record.blendConstants) {
    for (uint32_t i = 0; i < 4; i++) {
      uint32_t bits = regWord(0x2105 + i);
      std::memcpy(&record.blendColor[i], &bits, sizeof(bits));
    }
  }
  record.vertexShader = vs->entry->hash;
  record.pixelShader = ps ? ps->entry->hash : 0;
  record.memExport = memExport;
  g_frameMemExport |= memExport;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  // GPU exports are not reflected in the CPU shadow.
  g_exportedGuestMemory |= memExport;
#endif
  std::copy(targets, targets + targetCount, record.targets);
  record.targetCount = targetCount;
  record.depth = depth;
  record.viewport = viewport;
  record.scissor = RenderRect(0, 0, int32_t(targetWidth), int32_t(targetHeight));
  // The game's scissor (D3D's SetScissorRect, while D3DRS_SCISSORTESTENABLE
  // is set) in guest pixels: the HUD clips gauges with it.
  if (addressSpace.Load32(device + kScissorEnable)) {
    auto edge = [&](uint32_t offset, float limit) {
      // (rounded as HostCoord: half pixels down)
      float at = std::floor(float(int32_t(addressSpace.Load32(device + kScissorRect + offset))) * scale);
      return int32_t(std::clamp(at, 0.0f, limit));
    };
    int32_t left = edge(0, targetWidth), top = edge(4, targetHeight);
    // An inverted rect clips everything, as an empty one.
    record.scissor = RenderRect(left, top, std::max(left, edge(8, targetWidth)),
                                std::max(top, edge(12, targetHeight)));
  }
  auto bindConstants = [&] {
    record.pushConstants[0] = vsConstants.address;
    record.pushConstants[1] = psConstants.address;
#ifdef NG2_NX_SMOKE
    if (VerifyStaticReuse() && bank && ps && psConstants.address == vsConstants.address &&
        (ps->entry->floatConstantMask[0] & nx::ColorRegister::bit)) {
      record.packedColor = psConstants.data + 320;
      std::memcpy(record.expectedColor.data(), bank->Words(0x1780 + 320), 16);
    }
#endif
  };
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (!deferParticle)
#endif
    bindConstants();
  record.pushConstants[2] = sharedUpload.address;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  record.bindingWords = bindingWords;
  record.compactWords = compactWords;
  record.palette = geometry.palette;
  record.stationary = stationaryRigid;
  record.opaque = opaque;
  // Static strips can share the existing submission packet even without
  // a safe depth interval. Keep their original order in that case.
  record.staticStrip = earlyClip && geometry.stride && !geometry.palette &&
      key.blendControls[0] == 0x10001 && !key.alphaTest && !key.alphaToCoverage &&
      key.depthControl == 0x700766 && key.samples == 1;
  record.blended = targetCount && (key.colorMask & 15) && key.blendControls[0] != 0x10001;
  if (geometry.stride) {
    record.rigid = !geometry.pose && geometry.stride == 32 && key.blendControls[0] == 0x10001 &&
        nx::StaticBounds::rigid(key.vertexShader, key.pixelShader, shared.booleans[0]);
    record.vertexStride = geometry.stride;
    record.vertexAddress = nx::InstanceVertex::streamAddress(shared.vertexFetch[95][0]);
    record.vertexExtent = nx::InstanceVertex::streamSize(shared.vertexFetch[95][1]);
    if (geometry.skinOffset != nx::SkinStream::miss) {
      record.vertexAddress = nx::SkinStream::tag | geometry.skinOffset;
      record.vertexExtent -= record.vertexExtent % geometry.stride;
    } else if (geometry.uvOffset != nx::StaticUV::miss) {
      record.vertexAddress = nx::StaticUV::tag | geometry.uvOffset;
      record.vertexStride = nx::StaticUV::stride;
      record.vertexExtent = (geometry.maximum - geometry.minimum + 1) * record.vertexStride;
    }
#ifdef NG2_NX_SMOKE
    if (nx::CompareNative() && geometry.stride == kQuadStride) {
      static thread_local uint64_t checks;
      nx::Compared("quad-stream", checks, generatedQuad && !inlineData && record.vertexExtent == 32 &&
                   (shared.vertexFetch[95][1] & 3u) == 2 && !startVertex && indexed &&
                   drawCount == 6 && record.vertexAddress == (shared.vertexFetch[95][0] & 0x1ffffffcu) &&
                   record.vertexAddress <= (512u << 20) - 32);
    }
#endif
  }
#ifdef NG2_NX_SMOKE
  // Vulkan variants use a device address in the unused element table.
  // deko3d binds the very same frame-local allocation as uniform slot 3.
  if (geometry.palette) std::memcpy(sharedUpload.data + 1472, &geometry.palette, 8);
#endif
  if (restCull) {
    record.restToken = g_frameCulls[g_frame].decisions.reserve(g_restCulls.size());
    g_restCulls.push_back({geometry.poseIndex, restCull, wholeModel, caster, sharedUpload.data + nx::InstanceCommand::offset,
                           {drawCount, 1, 0, int32_t(startVertex), 0}, trimmed});
    record.instanceBuffer = sharedUpload.buffer;
    record.instanceOffset = sharedUpload.offset;
    record.indirect = true;
  }
  if (meshBytes) {
    record.instanceBuffer = sharedUpload.buffer;
    record.instanceOffset = sharedUpload.offset;
    record.meshBytes = meshBytes;
    record.meshSlot = meshSlot;
#ifdef NG2_NX_SMOKE
    record.meshHash = meshHash;
    record.meshDataBytes = instanceVertices * nx::InstanceVertex::vertexStride;
#endif
    record.indirect = indirect;
  }
#ifdef NG2_NX_SMOKE
  record.sharedData = sharedUpload.data;
  if (VerifyStaticReuse()) record.sharedHash = ConstantSnapshotHash(record.sharedData, instanceCount > 1);
#endif
#endif
  record.indexed = indexed;
  record.indexView = indexView;
  record.drawCount = drawCount;
  record.instanceCount = instanceCount;
  record.startVertex = startVertex;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (geometry.uvOffset != nx::StaticUV::miss) {
    // Base vertex is signed on both deko3d and Vulkan. Restart stays
    // in the original index buffer, before rebasing.
    record.startVertex = uint32_t(-int32_t(geometry.minimum));
#ifdef NG2_NX_SMOKE
    if (nx::CompareNative()) {
      static thread_local uint64_t checks;
      nx::Compared("static-uv-base", checks, indexed && geometry.base == startVertex && !inlineData &&
          geometry.stride == 28 && geometry.minimum <= geometry.maximum && geometry.maximum < 65535 &&
          !geometry.pose && !geometry.palette && !instanceVertices && instanceCount == 1 && !indirect &&
          int32_t(record.startVertex) + geometry.minimum == 0 &&
          (int32_t(record.startVertex) + geometry.maximum + 1) * 24u == record.vertexExtent);
    }
#endif
  }
#endif
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  PictureWrite picture;
  if (target && canOverwrite && (target->savedColor || pyramid) && !depth && !memExport &&
      !g_exportedGuestMemory && !key.cull && !key.alphaTest && !key.alphaToCoverage &&
      key.blendControls[0] == smallPass.blend() && key.pixelShader == record.pixelShader &&
      key.vertexShader == record.vertexShader && !viewport.x && !viewport.y &&
      viewport.width == targetWidth && viewport.height == targetHeight &&
      viewport.minDepth == 0.0f && viewport.maxDepth == 1.0f &&
      shared.ndcTransform[0] == 1.0f && shared.ndcTransform[1] == 1.0f &&
      shared.ndcTransform[2] == 0.0f && shared.ndcTransform[3] == 0.0f) {
    const auto& words = shared.vertexFetch[95];
    const auto& r = record.scissor;
    const bool small = smallPass.kind != nx::SmallPass::None;
    const bool quad = small ? smallPass.quad() : key.vertexShader == nx::MaterialPixel::post;
    const bool writesAll = pyramid ?
        key.samples == 1 && nx::BrightnessTarget::overwrite(record.pixelShader, target->width, target->height, targetCount,
                                        key.colorMask, key.blendControls) &&
            std::all_of(targets, targets + targetCount, [](auto* t) { return t->format == RenderFormat::R32_FLOAT; }) :
        targetCount == 1 && key.colorMask == 15 &&
            (small ? (key.samples == 1 && smallPass.position(shared.vertexElements[0]) &&
                      smallPass.target(target->width, target->height, target->format == RenderFormat::R32_FLOAT,
                                       target->format == RenderFormat::R8G8B8A8_UNORM)) :
                     (quad ? nx::shadowSize(target->width, target->height) :
                             nx::compositeTarget(target->width, target->height)));
    const uint32_t bytes = count * smallPass.stride();
    if (writesAll && nx::GeometryVertex::valid(words) &&
        nx::InstanceVertex::streamSize(words[1]) == bytes && !r.left && !r.top &&
        r.right == int32_t(target->width) && r.bottom == int32_t(target->height)) {
      picture = {nx::InstanceVertex::streamAddress(words[0]), bytes, quad, pyramid, smallPass};
      if (smallPass.kind == nx::SmallPass::Focus) picture.mirror = geometry.focusMirror;
      if (quad && !pyramid && !small && key.samples == 1 && target->savedColor &&
          target->format == RenderFormat::R16G16_SNORM && textureSlots == 1 &&
          !g_profile.enabled && !g_traceFile && !frameTrace && !toggleLog && nx::NativeEnabled()) {
        // The descriptor after substitution must name the precise image
        // whose contents are known. Repeat mode cannot import border colour.
        const auto* input = key.pixelShader == nx::MaterialPixel::horizontal ?
            DepthFor(*target).saved.source : target->savedColor;
        if (input && input->uniformShadow && input->descriptor && input != target &&
            shared.textureIndices[0][0] == input->descriptor && input->width == target->width &&
            input->height == target->height && input->samples == RenderSampleCount::COUNT_1 &&
            input->format == (key.pixelShader == nx::MaterialPixel::horizontal ?
                              RenderFormat::D32_FLOAT_S8_UINT : RenderFormat::R16G16_SNORM)) {
          xenos::xe_gpu_texture_fetch_t fetch;
          std::memcpy(&fetch, textures, sizeof(fetch));
          if (fetch.dimension == xenos::DataDimension::k2DOrStacked && !fetch.stacked &&
              fetch.clamp_x == xenos::ClampMode::kRepeat && fetch.clamp_y == xenos::ClampMode::kRepeat &&
              !fetch.mip_min_level && fetch.size_2d.width + 1 == input->width &&
              fetch.size_2d.height + 1 == input->height)
            picture.uniformDescriptor = input->descriptor;
        }
      }
    }
  }
  ParticleDraw* modulation = nullptr;
  if (geometry.particles && nx::AlphaGreater::modulatePair(key.vertexShader, key.pixelShader) &&
      generatedQuad && (!inlineData || (!inlineData->indexAddress && inlineData->stride == 24 &&
                                       inlineData->vertexBytes == 96 && !movieQuad && !widenHeader)) &&
      bank && !deferParticle && record.indexed && record.indexView &&
      !record.startVertex && record.drawCount == 6 && record.instanceCount == 1 && record.targetCount == 1 &&
      !record.blendConstants && !record.memExport && !record.instanceBuffer && !record.vertexStride &&
      !record.palette && !record.indirect && !g_frameMemExport && !g_exportedGuestMemory &&
      !g_traceFile && !frameTrace && !toggleLog && !g_profile.enabled && textureSlots == 1 &&
      shared.alphaFunc == 4 && key.depthControl == 0x700760) {
    // The producer can hold just one pending inline draw. Its snapshot
    // is copied by value into the unpublished queue before the next
    // Draw. Do not retain a pointer into the mutable constant bank.
    static ParticleDraw batch{nullptr, nullptr, true};
    batch.pipeline = geometry.particles;
    batch.data.modulation(bank->Words(0x780 + 21*16), shared.vertexFetch[95],
                          shared.ndcTransform, shared.alphaThreshold, shared.guestMemoryBase);
#ifdef NG2_NX_SMOKE
    if (nx::CompareNative()) {
      static uint64_t checks;
      nx::Compared("modulate-rows", checks, vsConstants.data &&
          !std::memcmp(batch.data.rows, vsConstants.data + 21*16, 64) &&
          !std::memcmp(batch.data.rows + 16, record.sharedData + 91*16, 8) &&
          !std::memcmp(batch.data.common, record.sharedData + 1720, 16) &&
          !std::memcmp(batch.data.common + 4, record.sharedData + 676, 4));
    }
#endif
    modulation = &batch;
  }
#endif
  if (inlineData) {
    g_pendingDraw = PendingDraw{std::move(record), *inlineData,
                                widenHeader ? g_menuHeader.widthScale : 1.0f, movieQuad};
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    g_pendingDraw->picture = picture;
    g_pendingDraw->modulation = modulation;
    g_pendingDraw->testModulation = modulation && key.alphaTest == 1 && key.samples == 1 &&
                                    !key.clipDisabled && !key.alphaToCoverage;
#endif
  } else {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    picture.finish(record);
    if (modulation) {
      SubmitDraw(record, modulation);
      return;
    }
    // The instanced VS uses the original vertex IDs. For explicit
    // indices require the exact same GPU view and vertex base on append.
    if (geometry.particles && bank && ps && (!record.indexed || record.indexView) &&
        record.drawCount && record.instanceCount == 1 &&
        record.targetCount == 1 && !record.blendConstants && !record.memExport && !record.instanceBuffer &&
        (!record.vertexStride || record.vertexStride == kQuadStride) && !record.palette && !record.indirect &&
        nx::ColorRegister::accepts(freshVertex || deferParticle || g_renderThread.lastParticles, key.vertexShader, vs->entry->floatConstantMask,
                                    key.pixelShader, ps->entry->floatConstantMask)) {
      ParticleDraw particle{geometry.particles, vsConstants.data, freshVertex || deferParticle};
      const bool viewParticle = key.vertexShader == nx::ColorRegister::view;
      // geometry.particles implies the exact PS pair, GREATER and 1x.
      // No export, query, stencil side effects or intervening draw. In
      // particular leave pending VS/PS register writes live on a miss.
      if (!viewParticle && geometry.packedQuad && !(key.depthControl & 1u) &&
          !g_profile.enabled && !g_traceFile && !frameTrace && !toggleLog &&
          nx::ColorRegister::failsAlpha(key.pixelShader, shared.booleans[0],
              bank->Words(0x1780 + nx::ColorRegister::offset)[3],
              std::bit_cast<uint32_t>(shared.alphaThreshold)) && UnormSource(shared, 0)) {
#ifdef NG2_NX_SMOKE
        if (nx::CompareNative()) {
          static uint64_t checks;
          const float a = std::bit_cast<float>(bank->Words(0x1780 + nx::ColorRegister::offset)[3]);
          nx::Compared("particle-discard", checks, shared.alphaFunc == 4 && a >= 0.f &&
                       a <= shared.alphaThreshold && key.samples == 1 && !key.alphaToCoverage &&
                       (key.pixelShader == nx::ColorRegister::tint || !(shared.booleans[0] & 2)));
        }
#endif
        if (nx::perfEnabled) ++g_pipelineStats.discardQuads;
        return;
      }
      // A merged instance writes its seven rows once. Only the first
      // instance needs an owned copy in case another draw joins it.
#ifdef NG2_NX_SMOKE
      if (nx::CompareNative()) particle.data.capture(*bank, viewParticle);
#endif
      if (textureSlots == 1 && geometry.stride == kQuadStride) particle.paired = geometry.paired;
      if (!viewParticle && geometry.stride == kQuadStride && !g_frameMemExport && !g_exportedGuestMemory && !(key.depthControl & 1u) &&
          !g_profile.enabled && !g_traceFile && !frameTrace && !toggleLog) {
        const auto addr = record.vertexAddress;
        const auto* stream = FindLiveRange((uint64_t(addr) << 32) | 32u);
        if (stream && !stream->late && !stream->dynamic &&
            !OverlapsLateCopy(addr, 32) && nx::EffectQuad::unit(ShadowRead(addr, 32))) {
          bool rim;
          const bool outside = nx::EffectQuad::outside(bank->Words(0x780 + 21*16), shared.ndcTransform, 3, &rim);
          if (nx::perfEnabled) {
            std::memcpy(particle.data.rows, bank->Words(0x780), 32);
            std::memcpy(particle.data.rows + 8, bank->Words(0x780 + 3*16), 16);
            record.quad = true;
            record.stationary = g_effectQuads.repeat(particle.data);
            g_pipelineStats.quadStable += record.stationary;
            g_pipelineStats.quadClipped += outside;
          }
#ifdef NG2_NX_SMOKE
          if (nx::CompareNative()) {
            static uint64_t checks[2];
            const float corners[][3] = {{-.5f,-.5f,0},{-.5f,.5f,0},{.5f,.5f,0},{.5f,-.5f,0}};
            nx::Compared(outside ? "quad-clip" : "quad-visible", checks[outside],
                         !outside || nx::RestMesh::Bounds::check(reinterpret_cast<const uint8_t*>(corners),
                         12, 4, false, reinterpret_cast<const uint8_t*>(bank->Words(0x780 + 21*16)), shared.ndcTransform));
          }
#endif
          if (outside) return;
          // A paired pipeline is available only for the two normalized
          // GREATER programs, with no depth/stencil writes or coverage.
          if (rim && particle.paired) {
            const auto image = shared.textureIndices[0][0], sampler = shared.samplerIndices[0];
            if (nx::perfEnabled) ++g_pipelineStats.rimTested;
            if (image < g_alphaRim.size() && g_alphaRim[image] &&
                sampler < g_rimSampler.size() && g_rimSampler[sampler] &&
                g_rimSampler[sampler] <= g_alphaRim[image] && nx::AlphaRim::mapped(ShadowRead(addr, 32))) {
              if (nx::perfEnabled) ++g_pipelineStats.rimCulled;
              return;
            }
          }
        }
      }
#ifdef NG2_NX_SMOKE
      if (nx::CompareNative()) {
        static uint64_t checks;
        const auto& data = particle.data;
        const auto* vertex = deferParticle ? reinterpret_cast<const uint8_t*>(bank->Words(0x780)) : vsConstants.data;
        const auto* pixel = deferParticle ? reinterpret_cast<const uint8_t*>(bank->Words(0x1780)) : psConstants.data;
        bool same = shared.alphaFunc == 4 && key.alphaTest == 1 && key.samples == 1 &&
                    !key.alphaToCoverage && !(vsConstants.address & 255u);
        constexpr unsigned slots[] = {0, 1, 3, 21, 22, 24};
        for (unsigned i = 0; i < (viewParticle ? 4u : 6u); ++i)
          same &= !std::memcmp(data.rows + i * 4, vertex + (viewParticle ? 29+i : slots[i]) * 16, 16);
        nx::Compared("particle-rows", checks, same &&
                     !std::memcmp(data.rows + 24, pixel + 320, 16) &&
                     !std::memcmp(data.common, vertex + 256, 16) &&
                     !std::memcmp(data.common + 4, vertex + 688, 64));
      }
#endif
      SubmitDraw(record, &particle, [&] {
        if (particle.ownsRows) particle.data.capture(*bank, viewParticle);
        if (!deferParticle) return;
        loadConstants();
        bindConstants();
        particle.upload = vsConstants.data;
#ifdef NG2_NX_SMOKE
        if (nx::CompareNative()) {
          static uint64_t checks;
          constexpr unsigned slots[] = {0, 1, 3, 21, 22, 24};
          bool valid = freshVertex && particle.upload;
          for (unsigned i = 0; i < (viewParticle ? 4u : 6u) && valid; ++i)
            valid = !std::memcmp(particle.data.rows + i * 4,
                                 particle.upload + (viewParticle ? 29+i : slots[i]) * 16, 16);
          nx::Compared("particle-flush", checks, valid &&
                       !(vsConstants.address & 255u) && vsConstants.address && psConstants.address &&
                       !std::memcmp(particle.data.rows + 24, psConstants.data + 320, 16) &&
                       !std::memcmp(particle.data.common, vsConstants.data + 256, 16) &&
                       !std::memcmp(particle.data.common + 4, vsConstants.data + 688, 64));
        }
#endif
      }, bank, viewParticle);
      return;
    }
    if (deferParticle) {
      loadConstants();
      bindConstants();
    }
#endif
    SubmitDraw(record);
  }
}

// Present ---------------------------------------------------------------------

// F7's pictures: the front buffer copied to a readback buffer, written once
// the GPU is done with it (at the next present).
struct TracePicture {
  std::unique_ptr<RenderBuffer> buffer;
  uint64_t size = 0;
  std::string path;
  uint32_t width = 0, height = 0, rowWidth = 0;
  RenderFormat format = RenderFormat::UNKNOWN;
  bool pending = false;
};
TracePicture g_tracePicture;

// One in four pixels each way, as a PPM.
void WriteTracePicture() {
  TracePicture& picture = g_tracePicture;
  picture.pending = false;
  bool wide = picture.format == RenderFormat::R16G16B16A16_UNORM;
  uint32_t texel = wide ? 8 : 4;
  const auto* data = static_cast<const uint8_t*>(picture.buffer->map());
  FILE* file = data ? std::fopen(picture.path.c_str(), "wb") : nullptr;
  if (file) {
    // NG2_TRACE_PICTURE_STEP=<n>: every n-th pixel kept (4; 1 for the whole picture)
    static const uint32_t kStep = [] {
      const char* v = std::getenv("NG2_TRACE_PICTURE_STEP");
      return v ? uint32_t(std::clamp(std::atoi(v), 1, 16)) : 4u;
    }();
    uint32_t width = picture.width / kStep, height = picture.height / kStep;
    fmt::print(file, "P6\n{} {}\n255\n", width, height);
    std::vector<uint8_t> row(width * 3);
    for (uint32_t y = 0; y < height; y++) {
      for (uint32_t x = 0; x < width; x++) {
        const uint8_t* at = data + (size_t(y * kStep) * picture.rowWidth + x * kStep) * texel;
        for (uint32_t c = 0; c < 3; c++) {
          row[x * 3 + c] = wide ? at[c * 2 + 1] : at[c];  // the high byte of a 16-bit channel
        }
      }
      std::fwrite(row.data(), 1, row.size(), file);
    }
    std::fclose(file);
  }
  if (data) {
    picture.buffer->unmap();
  }
}

// F7's memory: every readable mapping inside guest memory, as records of
// <guest address u32><size u32><bytes>, zstd-compressed, for finding what the
// game held in the traced frame. The mappings come from /proc/self/maps on
// Linux and VirtualQuery on Windows.
void WriteTraceMemory(const std::string& path) {
  uintptr_t low = reinterpret_cast<uintptr_t>(guest::Virtual(0));
  uintptr_t high = low + 0x100000000ull;
  FILE* file = std::fopen(path.c_str(), "wb");
  if (!file) {
    return;
  }
  ZSTD_CCtx* zstd = ZSTD_createCCtx();
  ZSTD_CCtx_setParameter(zstd, ZSTD_c_compressionLevel, 1);
  std::vector<uint8_t> out(ZSTD_CStreamOutSize());
  auto write = [&](const void* data, size_t size, ZSTD_EndDirective end) {
    ZSTD_inBuffer in{data, size, 0};
    size_t left;
    do {
      ZSTD_outBuffer o{out.data(), out.size(), 0};
      left = ZSTD_compressStream2(zstd, &o, &in, end);
      std::fwrite(out.data(), 1, o.pos, file);
    } while (!ZSTD_isError(left) && (in.pos < in.size || (end == ZSTD_e_end && left)));
  };
  // One readable range [a, b), clipped to guest memory, in records of up to 16 MB.
  auto range = [&](uintptr_t a, uintptr_t b) {
    uintptr_t start = std::max<uintptr_t>(a, low), end = std::min<uintptr_t>(b, high);
    for (uintptr_t at = start; at < end; at += 0x1000000) {
      uint32_t header[2] = {uint32_t(at - low), uint32_t(std::min<uintptr_t>(end - at, 0x1000000))};
      write(header, sizeof(header), ZSTD_e_continue);
      write(reinterpret_cast<const void*>(at), header[1], ZSTD_e_continue);
    }
  };
#if defined(_WIN32)
  for (uintptr_t at = low; at < high;) {
    MEMORY_BASIC_INFORMATION info{};
    if (!VirtualQuery(reinterpret_cast<const void*>(at), &info, sizeof(info))) {
      break;
    }
    uintptr_t end = reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize;
    constexpr DWORD kReadable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                                PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    bool readable = info.State == MEM_COMMIT && !(info.Protect & PAGE_GUARD) && (info.Protect & kReadable);
    if (readable) {
      range(at, end);
    }
    at = std::max(end, at + 0x1000);
  }
#else
  FILE* maps = std::fopen("/proc/self/maps", "r");
  char line[512];
  while (maps && std::fgets(line, sizeof(line), maps)) {
    unsigned long a = 0, b = 0;
    char perms[8] = {};
    if (std::sscanf(line, "%lx-%lx %7s", &a, &b, perms) == 3 && perms[0] == 'r') {
      range(a, b);
    }
  }
  if (maps) {
    std::fclose(maps);
  }
#endif
  write(nullptr, 0, ZSTD_e_end);
  std::fclose(file);
  ZSTD_freeCCtx(zstd);
}

// The trace's start, end and pictures, at each present.
void TraceFrame(HostTexture* frontBuffer) {
  if (g_tracePicture.pending) {
    WaitForGPU();
    WriteTracePicture();
  }
  bool opened = false;
  if (g_traceRequest.exchange(false) && !g_traceFile) {
    opened = true;
    const char* home = std::getenv("HOME");
#if defined(_WIN32)
    if (!home) {
      home = std::getenv("USERPROFILE");  // (C:\Users\<you>; HOME is rarely set there)
    }
#endif
    for (int n = 1; n < 1000 && !g_traceFile; n++) {
      g_traceDir = fmt::format("{}/ng2-trace-{}", home ? home : ".", n);
      std::error_code error;
      if (std::filesystem::create_directory(g_traceDir, error)) {
        g_traceFile = std::fopen((g_traceDir + "/draws.txt").c_str(), "w");
      }
    }
    const char* frames = std::getenv("NG2_TRACE_FRAMES");
    g_traceLeft = frames ? std::max(std::atoi(frames), 1) : 60;
    g_traceFrames = 0;
    REXLOG_INFO("video: tracing {} frames to {}", g_traceLeft, g_traceDir);
    if (g_traceFile && !std::getenv("NG2_TRACE_NOMEMORY") && !TracePicturesOnly()) {
      WriteTraceMemory(fmt::format("{}/memory-{}.zst", g_traceDir, g_frameCount));
      g_traceConstants = std::fopen(fmt::format("{}/vs-constants-{}.bin", g_traceDir, g_frameCount).c_str(), "wb");
      if (TraceAllConstants()) {
        g_tracePsConstants = std::fopen(fmt::format("{}/ps-constants-{}.bin", g_traceDir, g_frameCount).c_str(), "wb");
      }
    }
  } else if (g_traceConstants && !TraceAllConstants()) {
    std::fclose(g_traceConstants);  // the first frame's only
    g_traceConstants = nullptr;
  }
  if (!g_traceFile) {
    return;
  }
  TraceLog("present frame {}", g_frameCount);
  std::fflush(g_traceFile);  // quitting doesn't flush stdio
  static const int pictureEvery = [] {  // NG2_TRACE_PICTURES=<n>: a picture every n frames (10)
    const char* v = std::getenv("NG2_TRACE_PICTURES");
    return v ? std::max(std::atoi(v), 0) : 10;  // (0: none)
  }();
  if (pictureEvery > 0 && g_traceFrames++ % pictureEvery == 0 && frontBuffer && frontBuffer->samples == RenderSampleCount::COUNT_1 &&
      (frontBuffer->format == RenderFormat::R8G8B8A8_UNORM ||
       frontBuffer->format == RenderFormat::R16G16B16A16_UNORM)) {
    TracePicture& picture = g_tracePicture;
    uint32_t texel = frontBuffer->format == RenderFormat::R16G16B16A16_UNORM ? 8 : 4;
    uint32_t rowWidth = (frontBuffer->width + 63) & ~63u;
    uint64_t size = uint64_t(rowWidth) * frontBuffer->height * texel;
    if (!picture.buffer || picture.size < size) {
      picture.buffer = g_device->createBuffer(RenderBufferDesc::ReadbackBuffer(size));
      picture.size = picture.buffer ? size : 0;
    }
    if (picture.buffer) {  // (none if it couldn't be made: no picture this time)
      picture.path = fmt::format("{}/frame-{}.ppm", g_traceDir, g_frameCount);
      picture.width = frontBuffer->width, picture.height = frontBuffer->height;
      picture.rowWidth = rowWidth, picture.format = frontBuffer->format;
      Transition(*frontBuffer, RenderTextureLayout::COPY_SOURCE);
      CommandList()->copyTextureRegion(
          RenderTextureCopyLocation::PlacedFootprint(picture.buffer.get(), frontBuffer->format,
                                                     frontBuffer->width, frontBuffer->height, 1,
                                                     rowWidth),
          RenderTextureCopyLocation::Subresource(frontBuffer->texture.get()));
      picture.pending = true;
    }
  }
  // The frame starting now is traced: the count drops at the presents that end traced frames.
  if (!opened && --g_traceLeft <= 0) {
    std::fclose(g_traceFile);
    g_traceFile = nullptr;
    for (FILE** f : {&g_traceConstants, &g_tracePsConstants}) {
      if (*f) {
        std::fclose(*f);
        *f = nullptr;
      }
    }
    REXLOG_INFO("video: trace done: {}", g_traceDir);
  }
}

// Full-screen movies (the attract trailer): the movie stand-in
// (src/movie) decodes them and hands each frame over; the presenter shows
// the latest while frames keep coming, instead of the game's picture.
std::mutex g_movieMutex;
std::vector<uint8_t> g_movieRGBA;  // the latest frame, RGBA8
uint32_t g_movieWidth = 0, g_movieHeight = 0;
uint64_t g_movieSerial = 0;
std::chrono::steady_clock::time_point g_movieTime;
std::unique_ptr<HostTexture> g_movieTexture;
uint64_t g_movieUploaded = 0;
constexpr auto kMovieShown = std::chrono::milliseconds(250);

// The latest movie frame on the GPU, or null when no movie is showing.
// Before the frame's render pass (it records a copy).
HostTexture* MovieTexture() {
  std::lock_guard lock(g_movieMutex);
  if (!g_movieSerial || std::chrono::steady_clock::now() - g_movieTime > kMovieShown) {
    return nullptr;
  }
  if (!g_movieTexture || g_movieTexture->width != g_movieWidth ||
      g_movieTexture->height != g_movieHeight) {
    if (g_movieTexture) {
      g_garbage[g_frame].push_back(std::move(g_movieTexture));
    }
    g_movieTexture = std::make_unique<HostTexture>();
    g_movieTexture->width = g_movieWidth;
    g_movieTexture->height = g_movieHeight;
    g_movieTexture->format = RenderFormat::R8G8B8A8_UNORM;
    g_movieTexture->texture = g_device->createTexture(
        RenderTextureDesc::Texture2D(g_movieWidth, g_movieHeight, 1, RenderFormat::R8G8B8A8_UNORM));
    if (!g_movieTexture->texture) {
      g_movieTexture.reset();
      return nullptr;
    }
    SetDescriptor(*g_movieTexture);
    g_movieUploaded = 0;
  }
  if (g_movieUploaded != g_movieSerial) {
    g_movieUploaded = g_movieSerial;
    uint32_t rowBytes = g_movieWidth * 4;
    uint32_t pitch = (rowBytes + 255) & ~255u;
    Upload upload = AllocateCopySource(uint64_t(pitch) * g_movieHeight, 512);
    for (uint32_t y = 0; y < g_movieHeight; y++) {
      std::memcpy(upload.data + uint64_t(y) * pitch, g_movieRGBA.data() + uint64_t(y) * rowBytes,
                  rowBytes);
    }
    Transition(*g_movieTexture, RenderTextureLayout::COPY_DEST);
    CommandList()->copyTextureRegion(
        RenderTextureCopyLocation::Subresource(g_movieTexture->texture.get()),
        RenderTextureCopyLocation::PlacedFootprint(upload.buffer, RenderFormat::R8G8B8A8_UNORM,
                                                   g_movieWidth, g_movieHeight, 1, pitch / 4,
                                                   upload.offset));
  }
  Transition(*g_movieTexture, RenderTextureLayout::SHADER_READ);
  return g_movieTexture.get();
}

// UI images (video.h): pictures of ours in the game's 1280x720 UI, drawn
// over its frame as the frame is presented (on a copy of the front buffer,
// so every way of presenting it shows them), or under its 2D (under: into
// its 2D target, in order with its draws). Each image's pixels are given once and
// uploaded at its first draw; the images to draw are set each frame by a
// guest thread and dropped when not set again for a couple of frames.
struct UiImageTexture {
  uint32_t width = 0, height = 0;
  std::vector<uint8_t> rgba;  // until uploaded
  std::unique_ptr<HostTexture> texture;
};
std::mutex g_uiImagesMutex;
std::unordered_map<uint32_t, UiImageTexture> g_uiImageTextures;  // (g_uiImagesMutex)
std::vector<ng2::video::UiImage> g_uiImages;                     // (g_uiImagesMutex)
uint64_t g_uiImagesFrame = 0;                                    // (g_uiImagesMutex)
std::atomic<uint64_t> g_uiPresents{0};  // presents counted for them (SetUiImages runs on a guest thread)
std::unordered_map<uint32_t, std::unique_ptr<RenderPipeline>> g_imagePipelines;  // by target format
// The front buffer with the images over it: they're drawn on a copy, never
// into the game's own resolve (shown again on a repeated frame, or read by
// the game, it would carry them).
std::unique_ptr<HostTexture> g_uiComposite;

// This frame's images, those drawn under the game's 2D (under) or over it.
std::vector<ng2::video::UiImage> UiImagesNow(bool under) {
  std::vector<ng2::video::UiImage> images;
  std::lock_guard lock(g_uiImagesMutex);
  if (g_uiImagesFrame + 2 < g_uiPresents.load(std::memory_order_relaxed)) {
    return images;
  }
  for (const auto& image : g_uiImages) {
    if (image.under == under) {
      images.push_back(image);
    }
  }
  return images;
}

void DrawImagesInto(HostTexture* target, const std::vector<ng2::video::UiImage>& images);

// The front buffer to present: front itself, or a copy with this frame's
// images.
HostTexture* DrawUiImages(HostTexture* front) {
  std::vector<ng2::video::UiImage> images = UiImagesNow(false);
  if (images.empty()) {
    return front;
  }
  if (!front || !front->texture || front->samples != RenderSampleCount::COUNT_1 || !g_imageShader) {
    return front;
  }
  if (!g_uiComposite || g_uiComposite->width != front->width || g_uiComposite->height != front->height ||
      g_uiComposite->format != front->format) {
    if (g_uiComposite) {
      g_garbage[g_frame].push_back(std::move(g_uiComposite));
    }
    g_uiComposite = std::make_unique<HostTexture>();
    g_uiComposite->width = front->width;
    g_uiComposite->height = front->height;
    g_uiComposite->format = front->format;
    g_uiComposite->halfScale = front->halfScale;
    g_uiComposite->texture = g_device->createTexture(RenderTextureDesc::Texture2D(
        front->width, front->height, 1, front->format, RenderTextureFlag::RENDER_TARGET));
    if (!g_uiComposite->texture) {
      g_uiComposite.reset();
      return front;
    }
    SetDescriptor(*g_uiComposite);
  }
  HostTexture* target = g_uiComposite.get();
  Transition(*front, RenderTextureLayout::COPY_SOURCE);
  Transition(*target, RenderTextureLayout::COPY_DEST);
  CommandList()->copyTextureRegion(RenderTextureCopyLocation::Subresource(target->texture.get()),
                                   RenderTextureCopyLocation::Subresource(front->texture.get()));
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  TrackCopy(*front, *target);
#endif
  DrawImagesInto(target, images);
  return target;
}

// Images drawn into a single-sampled target (the 1280x720 UI mapped onto it).
void DrawImagesInto(HostTexture* target, const std::vector<ng2::video::UiImage>& images) {
  auto& pipeline = g_imagePipelines[uint32_t(target->format)];
  if (!pipeline) {
    RenderGraphicsPipelineDesc desc;
    desc.pipelineLayout = g_pipelineLayout.get();
    desc.vertexShader = g_fullscreenShader.get();
    desc.pixelShader = g_imageShader.get();
    desc.renderTargetFormat[0] = target->format;
    desc.renderTargetBlend[0] = RenderBlendDesc::AlphaBlend();
    desc.renderTargetCount = 1;
    pipeline = g_device->createGraphicsPipeline(desc);
    if (!pipeline) {
      return;
    }
  }
  float scaleX = float(target->width) / 1280.0f, scaleY = float(target->height) / 720.0f;
  // (squeezed about the 2D's centre as the game's 2D is, for the presenter
  // to stretch back: aspect.cpp)
  float squeezeX = aspect::SqueezeX(), squeezeY = aspect::SqueezeY();
  bool bound = false;
  for (const auto& image : images) {
    HostTexture* texture = nullptr;
    {
      std::lock_guard lock(g_uiImagesMutex);
      auto it = g_uiImageTextures.find(image.key);
      if (it == g_uiImageTextures.end() || !it->second.width) {
        continue;
      }
      UiImageTexture& made = it->second;
      if (!made.texture) {
        made.texture = std::make_unique<HostTexture>();
        made.texture->width = made.width;
        made.texture->height = made.height;
        made.texture->format = RenderFormat::R8G8B8A8_UNORM;
        made.texture->texture = g_device->createTexture(
            RenderTextureDesc::Texture2D(made.width, made.height, 1, RenderFormat::R8G8B8A8_UNORM));
        if (!made.texture->texture) {
          made.width = 0;  // (not again)
          continue;
        }
        SetDescriptor(*made.texture);
        uint32_t rowBytes = made.width * 4, pitch = (rowBytes + 255) & ~255u;
        Upload upload = AllocateCopySource(uint64_t(pitch) * made.height, 512);
        for (uint32_t y = 0; y < made.height; y++) {
          std::memcpy(upload.data + uint64_t(y) * pitch, made.rgba.data() + uint64_t(y) * rowBytes, rowBytes);
        }
        Transition(*made.texture, RenderTextureLayout::COPY_DEST);
        CommandList()->copyTextureRegion(
            RenderTextureCopyLocation::Subresource(made.texture->texture.get()),
            RenderTextureCopyLocation::PlacedFootprint(upload.buffer, RenderFormat::R8G8B8A8_UNORM, made.width,
                                                       made.height, 1, pitch / 4, upload.offset));
        made.rgba.clear();
        made.rgba.shrink_to_fit();
        bound = false;
      }
      texture = made.texture.get();
    }
    if (!texture->descriptor) {
      continue;
    }
    Transition(*texture, RenderTextureLayout::SHADER_READ);
    if (!bound) {
      BindFramebuffer(target, nullptr);
      bound = true;
    }
    float x = (640.0f + (image.x - 640.0f) * squeezeX) * scaleX;
    float y = (360.0f + (image.y - 360.0f) * squeezeY) * scaleY;
    float w = image.width * squeezeX * scaleX, h = image.height * squeezeY * scaleY;
    int32_t left = std::max(int32_t(std::floor(x)), 0), top = std::max(int32_t(std::floor(y)), 0);
    int32_t right = std::min(int32_t(std::ceil(x + w)), int32_t(target->width));
    int32_t bottom = std::min(int32_t(std::ceil(y + h)), int32_t(target->height));
    if (right <= left || bottom <= top) {
      continue;
    }
    auto* commandList = CommandList();
    RenderViewport viewport(x, y, w, h);
    RenderRect scissor(left, top, right, bottom);
    struct {
      uint32_t texture, sampler;
      float alpha;
      uint32_t grey;
    } constants{texture->descriptor, SAMPLER_LINEAR_CLAMP, image.alpha, image.grey ? 1u : 0u};
    commandList->setGraphicsPipelineLayout(g_pipelineLayout.get());
    commandList->setPipeline(pipeline.get());
    commandList->setGraphicsDescriptorSet(g_textureDescriptorSet.get(), 0);
    commandList->setGraphicsDescriptorSet(g_textureDescriptorSet.get(), 1);
    commandList->setGraphicsDescriptorSet(g_textureDescriptorSet.get(), 2);
    commandList->setGraphicsDescriptorSet(g_samplerDescriptorSet.get(), 3);
    commandList->setGraphicsPushConstants(0, &constants, 0, sizeof(constants));
    commandList->setViewports(&viewport, 1);
    commandList->setScissors(&scissor, 1);
    commandList->drawInstanced(3, 1, 0, 0);
  }
  if (!bound) {
    BindFramebuffer(target, nullptr);  // (none drawn: still a target's layout)
  }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  // Texture uploads for later UI images can invalidate caches between
  // draws even though the entire loop only binds the target once.
  if (bound) NoteColorWrite(*target);
#endif
}

// The images under the game's 2D, into the target it draws its 2D in now.
void RunUiImagesUnder(uint32_t device) {
  std::vector<ng2::video::UiImage> images = UiImagesNow(true);
  if (images.empty()) {
    return;
  }
  std::lock_guard lock(g_mutex);
  if (!g_device || !g_imageShader) {
    return;
  }
  FlushPendingDraw();
  BeginFrame();
  HostTexture* target = GetSurface(guest::Load32(device + guest::device::kRenderTargets), false);
  if (!target || !target->texture || target->samples != RenderSampleCount::COUNT_1) {
    static bool logged = false;
    if (!logged) {
      logged = true;
      REXLOG_WARN("video: the UI images under the 2D not drawn: its target is {}",
                  target ? "multisampled" : "unknown");
    }
    return;
  }
  DrawImagesInto(target, images);
}

void Present(HostTexture* frontBuffer, bool isFirstPass, bool advanceLogicFrame,
             bool fromWorker, [[maybe_unused]] bool keepAlive) {
  StageTimer timer(Stage::kPresent);
  const bool trackVfr = ng2::high_fps::IsVfrActive();
  if (isFirstPass) {
    if (trackVfr) {
      const int64_t firstPassNowNs = SteadyNs();
      std::lock_guard tlock(g_vfrTelemetryMutex);
      g_vfrTel.lastFirstPassPresentNs = firstPassNowNs;
    }
    static uint32_t lastTicks = 0;
    uint32_t ticks = guest::Load32(0x84C55B50);
    if (lastTicks) {
      uint32_t d = ticks - lastTicks;
      if (d == 0) {
        g_framesNoTick++;
      } else if (d >= 2 && d < 600) {  // (not a load or a pause)
        g_framesManyTicks++;
      }
    }
    lastTicks = ticks;
  }
  auto* commandList = CommandList();
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  FlushResolveCopies();
  MarkPhase(nx::GpuPhase::Ui);
#endif
  frontBuffer = DrawUiImages(frontBuffer);
  g_uiPresents.fetch_add(1, std::memory_order_relaxed);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (nx::perfEnabled) nx::workerProgress.finishBegin = SteadyNs();
#endif
  FinishGuestMemory();
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (nx::perfEnabled) nx::workerProgress.finishEnd = SteadyNs();
#endif
  // NG2_TRACE_FILE=<file>: as F7 when the file appears (for test runs).
  static const char* traceFile = std::getenv("NG2_TRACE_FILE");
  if (traceFile && g_frameCount % 30 == 0 && !g_traceFile) {
    std::error_code error;
    if (std::filesystem::remove(traceFile, error)) {
      g_traceRequest = true;
    }
  }
  // NG2_TEST_WAIT_GPU=1: the CPU waits for the GPU at each present, as F7's
  // pictures make it (a test for races between the two).
  static const bool waitGpu = [] {
    const char* v = std::getenv("NG2_TEST_WAIT_GPU");
    return v && *v == '1';
  }();
  if (waitGpu) {
    WaitForGPU();
  }
  // The display's rate (SDL's, from the UI thread) for the display clock's
  // refreshes a frame, asked for every 5 s: a 120 Hz switch shows up.
  {
    static int64_t rateAskedAt = 0;
    if (int64_t now = SteadyNs(); now - rateAskedAt > 5'000'000'000) {
      rateAskedAt = now;
      RequestDisplayRate();
    }
  }
  if (g_traceFile || g_traceRequest || g_tracePicture.pending) {
    TraceFrame(frontBuffer);
  } else if (Tracing()) {
    TraceLog("present frame {}", g_frameCount);
  }

  // Takes effect through a resize. vsync = false from older settings means
  // off until present_mode is set.
  const int32_t configuredMode = ConfiguredPresentMode();
  int32_t mode = configuredMode;

  // On the game thread: what reads its memory or the textures' layouts.
  HostTexture* movie = MovieTexture();
  if (frontBuffer) {
    Transition(*frontBuffer, RenderTextureLayout::SHADER_READ);
  }
  HostTexture* source = movie && movie->descriptor ? movie : frontBuffer;
  uint32_t sourceDescriptor = source ? source->descriptor : 0;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  // Snapshot the dimensions with the descriptor. The worker can move on
  // to another frame before the render thread acquires a swap image.
  const auto presentSource = source && source != movie && source->samples == RenderSampleCount::COUNT_1
                                 ? nx::PresentSource{source->width, source->height}
                                 : nx::PresentSource{};
  const bool presentUnorm = source && (source->format == RenderFormat::R8G8B8A8_UNORM ||
                                       source->format == RenderFormat::R16G16B16A16_UNORM);
  const bool waitAtBlit = presentSource.waitAtBlit(sourceDescriptor, keepAlive) &&
                          nx::NativeEnabled() && RenderThreadEnabled() && FrameSlots() >= 3 && !g_traceFile;
#endif
  float aspect = source && source == movie ? float(movie->width) / float(movie->height)
                                           : ng2::aspect::Aspect();
  uint32_t gamma = g_gammaTable ? g_gammaTable->descriptor : 0u;
  uint32_t frame = g_frame;
  g_boundFramebuffer = nullptr;
  g_recording = false;
  (void)commandList;
  // The frame's pad read (NG2_LATENCY_LOG), to its present.
  int64_t inputNs = g_handedInputNs.exchange(0);
  static const int readbackSync = [] {
    const char* v = std::getenv("NG2_READBACK_SYNC");
    return v && *v == '0' ? 0 : v && *v == '1' ? 2 : 1;
  }();
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  const nx::FramePipeline plan{frame};
  const bool overlapOldest = nx::OverlapFrames() && !ng2::high_fps::Enabled() &&
                             g_commandListPending[plan.oldest()];
  bool submitBeforeRetire = false, resumedPyramid = false, startingPyramid = false;
  bool producerReleased = false;
  g_hadPyramid[frame] = CompletePyramid(frame);
  auto releaseProducer = [&producerReleased] {
    detail::ReleaseSwapProducer();
    producerReleased = true;
    if (nx::perfEnabled) ++g_pipelineStats.releases;
  };
  if (overlapOldest && RenderThreadEnabled() && !g_resizeRequested.load()) {
    // FinishGuestMemory, the UI, the movie source and the last input
    // timestamp have all been captured. Never hand off a stale read.
    const bool previousDue = ResolveReadbacksQueued(plan.previous());
    const bool oldestDue = ResolveReadbacksQueued(plan.oldest());
    const bool normal = fromWorker && !keepAlive && nx::NativeEnabled() && !g_traceFile && !g_profile.enabled;
    if (nx::FramePipeline::releaseProducer(fromWorker, !keepAlive, previousDue || oldestDue)) {
      releaseProducer();
      startingPyramid = nx::FramePipeline::startPyramid(normal, readbackSync >= 1, g_hadPyramid[frame],
                                                        previousDue, oldestDue);
      // A complete scene list with no read debt is independent of
      // retirement of N-2. Do not extend the ring or duplicate a wake.
      const bool scene = nx::FramePipeline::overlapScene(normal, readbackSync >= 1,
          previousDue || oldestDue || ResolveReadbacksQueued(frame), !g_earlyPrologue[frame].empty());
      submitBeforeRetire = startingPyramid || scene;
      if (scene && nx::perfEnabled) ++g_pipelineStats.earlySubmit;
      if (startingPyramid && nx::perfEnabled) {
        ++g_pipelineStats.pyramidStarts;
        g_pipelineStats.startMask |= 1u << g_pipelineStats.frames;
      }
    } else {
      submitBeforeRetire = nx::FramePipeline::overlapSubmit(
          normal, readbackSync >= 1, previousDue && g_commandListPending[plan.previous()], oldestDue);
      resumedPyramid = nx::FramePipeline::resumePyramid(submitBeforeRetire,
          g_hadPyramid[plan.previous()] ? 15u : 0u, g_hadPyramid[plan.oldest()]);
    }
  }
#endif
  // The prologue's copies done before the frame's commands read the memory.
  bool prologue = g_prologueOpen[frame];
  if (prologue) {
    g_prologueOpen[frame] = false;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    OnRenderThread([frame](RenderCommandList*) {
      auto* list = g_prologueLists[frame].get();
      RecordPrologue(frame, g_prologueCopies[frame], g_earlyPrologue[frame].empty());
      list->barriers(RenderBarrierStage::GRAPHICS | RenderBarrierStage::COPY,
                     RenderBufferBarrier(g_guestMemory.get(),
                                         RenderBufferAccess::READ | RenderBufferAccess::WRITE));
      if (nx::perfEnabled && !g_profile.enabled && g_gpuTiming[frame].transfer)
        list->writeTimestamp(g_gpuTiming[frame].transfer.get(), 1);
      list->end();
    });
#else
    auto* list = g_prologueLists[frame].get();
    list->barriers(RenderBarrierStage::GRAPHICS | RenderBarrierStage::COPY,
                   RenderBufferBarrier(g_guestMemory.get(),
                                       RenderBufferAccess::READ | RenderBufferAccess::WRITE));
    list->end();
#endif
  }
  // The frame's submit: the prologue first, once.
  auto submit = [frame, prologue](RenderCommandList* list, RenderCommandSemaphore** waits,
                                  uint32_t waitCount, RenderCommandSemaphore** signals,
                                  uint32_t signalCount) mutable {
    const RenderCommandList* lists[2] = {g_prologueLists[frame].get(), list};
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    auto* timing = nx::perfEnabled && g_gpuTiming[frame].attempt ? &g_gpuTiming[frame] : nullptr;
    if (timing) {
      auto& d = timing->dispatch;
      d.prologue = prologue;
#ifdef __SWITCH__
      // Bracket a device clock read on this CPU thread. No extra queue
      // submit or fence. The analyzer retains the sampling uncertainty.
      d.beforeClock = SteadyNs();
      d.gpuClock = dkDeviceGetCurrentTimestampInNs(static_cast<Deko3DDevice*>(g_device.get())->dk);
#endif
      timing->submit = d.firstSubmit = SteadyNs();
    }
#endif
    if (prologue && PrologueMode() == 2) {
      g_queue->executeCommandLists(lists, 1, nullptr, 0, nullptr, 0, nullptr);
      prologue = false;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
      if (timing) timing->submit = SteadyNs();
#endif
    }
    g_queue->executeCommandLists(prologue ? lists : lists + 1, prologue ? 2u : 1u, waits,
                                 waitCount, signals, signalCount, g_commandFences[frame].get());
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    if (timing) timing->dispatch.returned = SteadyNs();
#endif
    prologue = false;
  };

  // GPU timing: the present pass's start and the frame's end (written below,
  // with the real list).
  uint32_t presentMark = AllocGpuMark(GpuMark::kPresentStart);
  uint32_t endMark = AllocGpuMark(GpuMark::kFrameEnd);  // (each written once: see the resize path)
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (nx::perfEnabled && !g_profile.enabled && g_gpuTiming[frame].pool) {
    auto& t = g_gpuTiming[frame];
    t.attempt = nx::workerSwap.attempt;
    t.queued = nx::workerSwap.threaded ? nx::workerSwap.queuedNs : 0;
    t.replay = nx::workerProgress.replay;
    t.finishBegin = nx::workerProgress.finishBegin;
    t.finishEnd = nx::workerProgress.finishEnd;
    t.submit = 0;
    if (t.stages.sample) {
      for (unsigned i = 0; i < nx::GpuStages::classes; ++i)
        g_previousDrawCounts[i] = t.stages.draws[i].count;
      for (unsigned i = 0; i < nx::GpuStages::effects; ++i)
        g_previousEffects[i] = t.stages.fx[i].count;
    }
    if (auto i = t.stages.mark(nx::GpuPhase::Present)) presentMark = i;
    endMark = 1;
  }
  if (overlapOldest && !submitBeforeRetire) WaitForFrame(plan.oldest());
#endif
  if (trackVfr || fromWorker) {
    std::lock_guard tlock(g_vfrTelemetryMutex);
    if (fromWorker && g_vfrTel.drawWorkerPendingSwaps > 0) {
      g_vfrTel.drawWorkerPendingSwaps--;
    }
    if (trackVfr) {
      g_vfrTel.inFlightPresents++;
      g_vfrTel.presentsBeforePace++;
    }
  }
  // The swapchain's part, with the frame's real command list.
  //
  // The pace sleep below is the call's own wait, not work done for the
  // pass, and the worker's capacity sample must not count it. That account is a
  // thread_local, so it is only taken when this lambda runs on the caller's
  // thread (no render thread); otherwise the worker could never see it and any
  // back-pressure reaches it as t_workerPassWaitNs instead (see the note on
  // t_passPaceSleepNs). Constant for the process.
  const bool paceSleepOnThisThread = !RenderThreadEnabled();
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (nx::perfEnabled) {
    // Keep the normal present command and its capture size unchanged. A
    // separate ordered command pairs this worker snapshot with this swap,
    // even if the worker is preparing another frame when present returns.
    const auto& f = g_frameStats;
    const auto* t = f.nanoseconds;
    const nx::FrameDetails detail{
        .drawNs = t[size_t(Stage::kDraw)], .syncNs = t[size_t(Stage::kSync)],
        .textureNs = t[size_t(Stage::kTexture)], .pipelineNs = t[size_t(Stage::kPipeline)],
        .resolveNs = t[size_t(Stage::kResolve)], .waitNs = t[size_t(Stage::kWait)],
        .submitWaitNs = f.submitWaitNs, .fenceNs = f.fenceNs,
        .prepNs = f.prepNs, .prepBytes = f.prepBytes,
        .createTextureNs = f.textureNs, .createPipelineNs = f.pipelineNs,
        .createShaderNs = f.shaderNs, .textureBytes = f.textureBytes,
        .textures = f.textures, .pipelines = f.pipelines, .shaders = f.shaders, .draws = f.draws,
        .source = nx::workerSwap,
        .workerNs = nx::workerSwap.threaded ? nx::SampleCpu(nx::CpuRole::Worker) : -1,
        .vertices = f.vertices, .signature = f.signature};
    OnRenderThread([detail, frame, queued = SteadyNs()](RenderCommandList*) {
      g_presentDetails = detail;
      const auto dequeued = SteadyNs();
      g_presentDetails.queueNs = dequeued - queued;
      auto& d = g_gpuTiming[frame].dispatch;
      d.renderQueued = queued;
      d.renderDequeued = dequeued;
    });
  }
#endif
  OnRenderThread([=](RenderCommandList* list) mutable {
    struct PresentTelemetryScope {
      bool active = false;
      bool passedPace = false;
      bool finished = false;
      ~PresentTelemetryScope() {
        if (!active || (passedPace && finished)) {
          return;
        }
        std::lock_guard tlock(g_vfrTelemetryMutex);
        if (!passedPace && g_vfrTel.presentsBeforePace > 0) {
          g_vfrTel.presentsBeforePace--;
        }
        if (!finished && g_vfrTel.inFlightPresents > 0) {
          g_vfrTel.inFlightPresents--;
        }
      }
    } telScope{trackVfr};
    struct PresentParts {
      int64_t whole = 0, acquire = 0, submit = 0, logAt = 0;
      uint32_t frames = 0;
    };
    static PresentParts parts;
    struct PartsTimed {
      int64_t start;
      ~PartsTimed() {
        if (!g_profile.enabled) return;
        int64_t end = SteadyNs();
        parts.whole += end - start;
        parts.frames++;
        if (!parts.logAt) {
          parts.logAt = end;
        }
        if (end - parts.logAt >= 1'000'000'000 && g_profile.enabled) {
          double s = double(end - parts.logAt) / 1e9;
          REXLOG_INFO("video: render commands thread: busy {:.0f} ms a second ({} frames); presents {:.0f} ms: "
                      "acquiring images {:.0f}, submitting {:.0f}",
                      double(g_renderBusyNs.exchange(0)) / 1e6 / s, parts.frames, double(parts.whole) / 1e6 / s,
                      double(parts.acquire) / 1e6 / s, double(parts.submit) / 1e6 / s);
          parts = PresentParts{};
          parts.logAt = end;
        }
      }
    } partsTimed{g_profile.enabled ? SteadyNs() : 0};
    static int32_t loggedMode = -1;
    const bool vfrActive = ng2::high_fps::IsVfrActive();
    // Uncapped high-refresh VFR uses lightweight direct Mailbox (4 images),
    // while VRR / Fixed-FPS-cap / 60 Hz keep FIFO.
    mode = DesiredPresentMode(configuredMode);
    bool supported = g_swapChain->setPresentMode(RenderPresentMode(mode));
    g_presentsImmediately = mode == 0 && supported && !g_swapChain->needsResize();
    if (mode != loggedMode) {
      loggedMode = mode;
      REXLOG_INFO("video: present mode {}{}", mode, supported ? "" : " not supported, FIFO instead");
    }
    g_swapChainValid &= !g_swapChain->needsResize();
    if (!g_swapChainValid) {
      // Finish what was recorded, then rebuild the swapchain: here without
      // the thread, else by the game thread once the GPU is idle.
      WriteGpuMark(list, frame, presentMark);
      WriteGpuMark(list, frame, endMark);
      presentMark = endMark = UINT32_MAX;  // (without the thread the list goes on below)
      list->end();
      submit(list, nullptr, 0, nullptr, 0);
      if (RenderThreadEnabled()) {
        g_resizeRequested = true;
        FrameSubmitted();
        return;
      }
      g_commandListPending[frame] = true;
      WaitForGPU();
      g_swapChainFramebuffers.clear();
      g_swapChainValid = g_swapChain->resize();
      list->begin();
    }

    // (waits that keep timing out: a compositor that doesn't report the
    // screen, as a hidden window may; Low is left off
    // for 5 s then, and tried again)
    static int timeouts = 0;
    static auto pausedUntil = std::chrono::steady_clock::time_point{};
    if (g_swapChainValid && REXCVAR_GET(input_latency_level) == 2 && !GamescopeUntimed() &&
        std::chrono::steady_clock::now() >= pausedUntil) {
      // Low leaves a frame one refresh to be ready, and a scene whose frames
      // take about that long shows many of them twice for minutes (#36,
      // #46: 20-30% of the frames). While frames repeat, one frame is left
      // queued, as Standard does, and Low comes back once they stop for a
      // while. NG2_TEST_LOW_ADAPT=0 keeps the plain wait.
      // A scene that stays heavy would have Low return and relax every few
      // seconds, a latency step each time: a relaxation soon after a return
      // holds twice as long as the last, up to a minute.
      static const bool adapt = !TestSwitch("NG2_TEST_LOW_ADAPT", "0");
      static bool relaxed = false;
      static auto relaxedUntil = std::chrono::steady_clock::time_point{};
      static auto returnedAt = std::chrono::steady_clock::time_point{};
      static std::chrono::seconds hold{5};
      const bool vfr = ng2::high_fps::IsVfrActive();
      int64_t dummyRefreshNs = 0, dummyPeriodNs = 0;
      const double capFps = ng2::high_fps::EffectiveVfrFpsLimit();
      const double displayHz = CurrentDisplayModeHz();
      const bool vfrCappedBelowRefresh =
          capFps > 0.0 && displayHz > 20.0 && capFps < displayHz - 0.5;
      const bool vfrFixedRefresh = vfr && g_swapChain->isVsyncEnabled() && !g_presentsImmediately &&
                                   !vfrCappedBelowRefresh &&
                                   DisplayRefresh(&dummyRefreshNs, &dummyPeriodNs) &&
                                   !ng2::high_fps::Is30FpsSubFrameMode();
      auto now = std::chrono::steady_clock::now();
      int repeating = g_repeatsLastSecond.load();
      if (vfr && !vfrFixedRefresh) {
        // Under VRR / V-Sync Off or 30 fps sections, frame-time variation and
        // repeated refreshes are expected; do not degrade Low to maxFrameLatency(2).
        if (relaxed) {
          relaxed = false;
          returnedAt = now;
          g_swapChain->setMaxFrameLatency(1);
        }
      } else if (adapt && repeating >= 3) {
        if (!relaxed) {
          relaxed = true;
          bool soon = returnedAt != std::chrono::steady_clock::time_point{} &&
                      now - returnedAt < std::chrono::seconds(15);
          hold = soon ? std::min(hold * 2, std::chrono::seconds(60)) : std::chrono::seconds(5);
          g_swapChain->setMaxFrameLatency(2);
          int count = ++g_lowRelaxations;
          if (count <= 5) {
            REXLOG_INFO("video: Input Latency Lowest: {} frames stayed an extra refresh in the last "
                        "second, one frame queued for {} s", repeating, hold.count());
          }
        }
        relaxedUntil = std::max(relaxedUntil, now + hold);
      } else if (relaxed && now >= relaxedUntil && repeating == 0) {
        relaxed = false;
        returnedAt = now;
        g_swapChain->setMaxFrameLatency(1);
        if (g_lowRelaxations <= 5) {
          REXLOG_INFO("video: Input Latency Lowest: frames no longer repeat, no frame queued again");
        }
      }
      // In VFR with non-FIFO modes (Immediate, Mailbox, Adaptive), do not call
      // vkWaitForPresentKHR(id - 1): under Mailbox on a fixed-refresh display
      // (e.g. 165 Hz), synchronous 1-frame scanout waits lock frame rate to
      // half the refresh rate whenever render + scanout exceeds one refresh.
      if (!vfr || g_swapChain->isVsyncEnabled()) {
        auto start = std::chrono::steady_clock::now();
        g_swapChain->wait();
        bool timedOut = std::chrono::steady_clock::now() - start > std::chrono::milliseconds(90);
        timeouts = timedOut ? timeouts + 1 : 0;
        if (timeouts == 3) {
          static bool logged = false;
          if (!logged) {
            logged = true;
            REXLOG_WARN("video: the waits for the screen time out (a hidden window?): Input Latency Lowest "
                        "paused for 5 s at a time while they do");
          }
          timeouts = 0;
          pausedUntil = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        }
      }
    }

    const int64_t presentWaitStartNs = SteadyNs();
    int64_t paceSleepNs = 0;
    bool vfrFifoBypassed = false;
    // The pace sleep now happens after submit, together with the
    // whole frame's GPU work (see below). Keep the telemetry span from here
    // through present() and subtract the sleep, so renderActiveWorkNs stays
    // the CPU/GPU work rather than the wait.
    if (!vfrActive) {
      ResetVfrPaceState();
    }

    // The frame's picture into a swapchain image: index and the semaphore
    // its acquire signals.
    auto blit = [&](RenderCommandList* l, uint32_t index) {
      g_swapChainFramebuffers.resize(g_swapChain->getTextureCount());
      RenderTexture* target = g_swapChain->getTexture(index);
      auto& framebuffer = g_swapChainFramebuffers[index];
      if (!framebuffer) {
        const RenderTexture* attachments[] = {target};
        RenderFramebufferDesc desc;
        desc.colorAttachments = attachments;
        desc.colorAttachmentsCount = 1;
        framebuffer = g_device->createFramebuffer(desc);
      }
      l->barriers(RenderBarrierStage::GRAPHICS,
                     RenderTextureBarrier(target, RenderTextureLayout::COLOR_WRITE));
      l->setFramebuffer(framebuffer.get());
      auto clearWindow = [&] { l->clearColor(0, RenderColor(0.0f, 0.0f, 0.0f, 1.0f)); };

      if (sourceDescriptor) {
        // Fit the guest picture into the window at the chosen aspect ratio
        // (src/aspect.cpp: the game draws for it, into its 16:9 targets); a
        // movie at its own.
        float windowWidth = float(g_swapChain->getWidth());
        float windowHeight = float(g_swapChain->getHeight());
        ng2::aspect::SetWindowShape(g_swapChain->getWidth(), g_swapChain->getHeight());
        // (the scale the final picture needs: the game's picture, at its aspect
        // ratio, fitted in the window; not a movie's, whose own shape would
        // flip it)
        float gameAspect = ng2::aspect::Aspect();
        float fitWidth = std::min(windowWidth, windowHeight * gameAspect);
        float fitHeight = std::min(windowHeight, windowWidth / gameAspect);
        // (in halves: a 1080p window takes 1.5x, 1920x1080)
        g_windowScale.store(
            std::max(2u, uint32_t(std::ceil(std::max(fitWidth / 1280.0f, fitHeight / 720.0f) *
                                                2.0f -
                                            0.02f))),
            std::memory_order_relaxed);
        float width = std::floor(std::min(windowWidth, windowHeight * aspect));
        float height = std::floor(std::min(windowHeight, windowWidth / aspect));
        RenderViewport viewport((windowWidth - width) / 2, (windowHeight - height) / 2, width,
                                height);
        RenderRect scissor(0, 0, int32_t(windowWidth), int32_t(windowHeight));
        uint32_t constants[3] = {sourceDescriptor, SAMPLER_LINEAR_CLAMP, gamma};
        auto* pipeline = g_presentPipeline.get();
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
        // The fullscreen triangle replaces RGBA with Copy blending and no
        // depth or alpha test. Keep the black border for every other path.
        if (g_singlePresentPipeline && presentUnorm &&
            presentSource.replacesWindow(width, height, windowWidth, windowHeight)) {
          pipeline = g_singlePresentPipeline.get();
#ifdef NG2_NX_SMOKE
          if (nx::CompareNative()) {
            static thread_local uint64_t checks = 0;
            nx::Compared("present-single", checks,
                         presentUnorm && width == framebuffer->getWidth() && height == framebuffer->getHeight() &&
                         std::ceil(float(presentSource.width) / width * 0.5f) == 1.0f &&
                         std::ceil(float(presentSource.height) / height * 0.5f) == 1.0f);
          }
#endif
        } else
#endif
        {
          clearWindow();
        }
        l->setGraphicsPipelineLayout(g_pipelineLayout.get());
        l->setPipeline(pipeline);
        l->setGraphicsDescriptorSet(g_textureDescriptorSet.get(), 0);
        l->setGraphicsDescriptorSet(g_textureDescriptorSet.get(), 1);
        l->setGraphicsDescriptorSet(g_textureDescriptorSet.get(), 2);
        l->setGraphicsDescriptorSet(g_samplerDescriptorSet.get(), 3);
        l->setGraphicsPushConstants(0, constants, 0, sizeof(constants));
        l->setViewports(&viewport, 1);
        l->setScissors(&scissor, 1);
        l->drawInstanced(3, 1, 0, 0);
      } else {
        clearWindow();
      }
      l->barriers(RenderBarrierStage::GRAPHICS,
                     RenderTextureBarrier(target, RenderTextureLayout::PRESENT));
    };

    uint32_t frameIndex = 0;
    // A reserved timestamp must be written even if acquisition fails. This
    // is still in the offscreen list, ahead of the display image dependency.
    WriteGpuMark(list, frame, presentMark);
    int64_t acquireStart = SteadyNs();
    if (g_swapChainValid) {
#ifdef __SWITCH__
      if (waitAtBlit) {
        g_swapChainValid = static_cast<Deko3DSwapChain*>(g_swapChain.get())->acquireForBlit(
            static_cast<Deko3DCommandList*>(list), &frameIndex);
      } else
#endif
      {
        g_swapChainValid = g_swapChain->acquireTexture(g_acquireSemaphores[frame].get(), &frameIndex);
      }
    }
    const int64_t frameAcquireNs = std::max<int64_t>(0, SteadyNs() - acquireStart);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    if (nx::perfEnabled && g_gpuTiming[frame].attempt) {
      g_gpuTiming[frame].dispatch.acquireBegin = acquireStart;
      g_gpuTiming[frame].dispatch.acquireEnd = acquireStart + frameAcquireNs;
    }
#endif
    g_blockedNs = frameAcquireNs;  // (the present's wait is added below)
    if (g_profile.enabled) parts.acquire += frameAcquireNs;
    while (g_renderSemaphores.size() < g_swapChain->getTextureCount()) {
      g_renderSemaphores.push_back(g_device->createCommandSemaphore());
    }
    if (g_swapChainValid) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
      // Only successful acquisitions get the second marker. The submission
      // ticket publishes this slot's final query count back to the worker.
      // Host Vulkan keeps its semaphore. It exercises the two marks only.
      if (waitAtBlit && presentMark != UINT32_MAX && !g_profile.enabled && nx::perfEnabled) {
        if (auto i = g_gpuTiming[frame].stages.mark(nx::GpuPhase::Blit))
          WriteGpuMark(list, frame, i);
      }
#endif
      blit(list, frameIndex);
    }
    WriteGpuMark(list, frame, endMark);

    list->end();
    if (g_swapChainValid) {
      RenderCommandSemaphore* waits[] = {g_acquireSemaphores[frame].get()};
      RenderCommandSemaphore* signals[] = {g_renderSemaphores[frameIndex].get()};
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
      const bool timeSubmit = g_profile.enabled || nx::perfEnabled;
#else
      const bool timeSubmit = g_profile.enabled;
#endif
      const auto submitStart = timeSubmit ? SteadyNs() : 0;
      submit(list, waits, 1, signals, 1);
      const auto submitNs = timeSubmit ? SteadyNs() - submitStart : 0;
      if (g_profile.enabled) parts.submit += submitNs;
      FrameSubmitted();
      // (Step 2) Pace after submit: the frame's command list is already with
      // the GPU while this thread sleeps, so GPU time and the pace wait
      // overlap instead of adding to the presented time. nextPaceNs is
      // published here, before the present, from the same grid the sleep
      // uses - the predictor reading it for later passes sees this frame's
      // target, not a re-anchored one.
      if (vfrActive) {
        const int64_t paceStartNs = SteadyNs();
        vfrFifoBypassed = PaceVfrPresent(g_swapChain && g_swapChain->isVsyncEnabled(),
                                         &telScope.passedPace);
        const int64_t paceTakenNs = std::max<int64_t>(0, SteadyNs() - paceStartNs);
        paceSleepNs += paceTakenNs;
        if (paceSleepOnThisThread) {
          t_passPaceSleepNs += paceTakenNs;
        }
      }
      if (!vfrActive) {
        const int64_t evenStartNs = SteadyNs();
        EvenOutPresent();
        const int64_t evenTakenNs = std::max<int64_t>(0, SteadyNs() - evenStartNs);
        paceSleepNs += evenTakenNs;
        if (paceSleepOnThisThread) {
          t_passPaceSleepNs += evenTakenNs;
        }
      } else if (vfrFifoBypassed) {
        const int64_t bypassStartNs = SteadyNs();
        EvenOutVfrBypassPresent();
        const int64_t bypassTakenNs = std::max<int64_t>(0, SteadyNs() - bypassStartNs);
        paceSleepNs += bypassTakenNs;
        if (paceSleepOnThisThread) {
          t_passPaceSleepNs += bypassTakenNs;
        }
      }
#ifdef __SWITCH__
      if (nx::perfEnabled && !keepAlive) nx::BeginPresentSample();
#endif
      int64_t presentStart = SteadyNs();
      g_swapChainValid = g_swapChain->present(frameIndex, signals, 1);
      const int64_t presentEnd = SteadyNs();
      const int64_t presentCallNs = std::max<int64_t>(0, presentEnd - presentStart);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
      if (g_swapChainValid && !keepAlive) nx::NoteDisplayedFrame();
      if (nx::perfEnabled) {
        g_presentDetails.submitNs = submitNs;
        g_presentDetails.paceNs = paceSleepNs;
        if (!paceSleepOnThisThread) g_presentDetails.renderNs = nx::SampleCpu(nx::CpuRole::Render);
        nx::ObservePresent(presentEnd, g_swapChainValid, keepAlive, frameAcquireNs, presentCallNs,
                           g_presentDetails);
      }
      static bool firstPresent = true;
      if (firstPresent && g_swapChainValid) {
        REXLOG_INFO("NG2 NX: first present, {}x{}", g_swapChain->getWidth(), g_swapChain->getHeight());
        rex::FlushLogging();
        firstPresent = false;
      }
#endif
      if (vfrFifoBypassed) {
        g_vfrBypassLastNs = presentEnd;
      }
      if (g_swapChainValid) {
        g_picturesPresented.fetch_add(1, std::memory_order_relaxed);
        const bool trackActiveWork = ng2::high_fps::IsActive();
        if (vfrActive || telScope.active || trackActiveWork) {
          // Exclude swapchain acquire/present blocking waits (FIFO VSync or
          // compositor-paced Mailbox/Adaptive) from renderActiveWorkNs, and
          // fold in pure GPU fence wait from WaitForFrame() so only real
          // CPU/GPU overload inflates activeWorkNs.
          const bool swapIsFifo = g_swapChain->isVsyncEnabled();
          int64_t activeWorkNs = std::max<int64_t>(
              0, (presentEnd - presentWaitStartNs) - paceSleepNs - frameAcquireNs - presentCallNs);
          activeWorkNs = std::max<int64_t>(
              activeWorkNs, g_vfrGpuFenceWaitNs.load(std::memory_order_relaxed));
          std::lock_guard tlock(g_vfrTelemetryMutex);
          if (activeWorkNs >= 0 && activeWorkNs < 100'000'000LL) {
            const int64_t prevActive = g_vfrTel.renderActiveWorkNs;
            g_vfrTel.renderActiveWorkNs =
                prevActive > 0 ? (prevActive * 7 + activeWorkNs) / 8 : activeWorkNs;
          }
          if (vfrActive || telScope.active) {
            g_vfrTel.fifoPresent = swapIsFifo;
            if (g_vfrTel.lastPresentEndNs > 0) {
              const int64_t dt = presentEnd - g_vfrTel.lastPresentEndNs;
              if (dt >= 1'000'000LL && dt <= 100'000'000LL) {
                const int64_t prevPeriod = g_vfrTel.renderPresentPeriodNs;
                g_vfrTel.renderPresentPeriodNs =
                    prevPeriod > 0 ? (prevPeriod * 7 + dt) / 8 : dt;
                int64_t step = g_vfrTel.renderPresentPeriodNs;
                if (vfrFifoBypassed) {
                  if (int64_t dispPeriod = CurrentDisplayRefreshPeriodNs(); dispPeriod > 0) {
                    step = dispPeriod;
                  }
                }
                const int64_t expected = g_vfrTel.lastPresentAnchorNs + step;
                if (g_vfrTel.lastPresentAnchorNs <= 0 ||
                    std::llabs(presentEnd - expected) > std::max<int64_t>(2'000'000LL, step / 3)) {
                  g_vfrTel.lastPresentAnchorNs = presentEnd;
                } else {
                  g_vfrTel.lastPresentAnchorNs = expected + (presentEnd - expected) / 8;
                }
              } else if (dt > 100'000'000LL) {
                g_vfrTel.lastPresentAnchorNs = presentEnd;
              }
            } else {
              g_vfrTel.lastPresentAnchorNs = presentEnd;
            }
            g_vfrTel.lastPresentEndNs = presentEnd;
            if (telScope.active && !telScope.finished) {
              telScope.finished = true;
              if (g_vfrTel.inFlightPresents > 0) {
                g_vfrTel.inFlightPresents--;
              }
            }
          }
        }
      }
      // A full FIFO queue blocks the acquire (AMD, Mesa) or the present
      // (NVIDIA): either counts.
      if (g_blockedNs + SteadyNs() - presentStart >= 1'500'000) {
        g_acquireFreeRun.store(0, std::memory_order_relaxed);
      } else if (g_acquireFreeRun.load(std::memory_order_relaxed) < 1000) {
        g_acquireFreeRun.fetch_add(1, std::memory_order_relaxed);
      }
      // (timed at the present itself, on the thread that makes it)
#if !defined(__SWITCH__) && !defined(NG2_NX_SMOKE)
      ReportPresentGaps(std::chrono::steady_clock::now());
      ReportLatency();
#endif
      if (inputNs) {
        NotePadToPresent(SteadyNs() - inputNs, 0);
        NotePadToPresent(SteadyNs() - inputNs, 1);
      }
      if (inputNs) {
        if (uint64_t id = g_swapChain->getPresentId()) {
          std::lock_guard lock(g_taggedMutex);
          g_tagged[id % 64] = {id, inputNs, SteadyNs()};
        }
      }
    } else {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
      if (nx::perfEnabled)
        nx::ObservePresent(SteadyNs(), false, keepAlive, frameAcquireNs, 0, g_presentDetails);
#endif
      submit(list, nullptr, 0, nullptr, 0);
      FrameSubmitted();
    }
  });
  g_commandListPending[frame] = true;
  g_submitTicket[frame] = ++g_framesQueued;
  if (RenderThreadEnabled()) {
    g_renderThread.Send();
  }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  // N now has its own list and submit ticket. The render thread can
  // prepare it during the older fence wait, even on a readback frame.
  const bool prepareDuringWait = submitBeforeRetire && !producerReleased && g_hadPyramid[plan.previous()];
  if (submitBeforeRetire) {
    if (nx::perfEnabled && !producerReleased) ++g_pipelineStats.submitOverlaps;
    // Publish the complete list first, including present and the submit
    // ticket. The bounded private work touches no current command storage.
    if (prepareDuringWait) {
      if (nx::perfEnabled) ++g_pipelineStats.overlapPose;
      PrepareRestMeshes(g_frameCount, frame);
      if (nx::perfEnabled && resumedPyramid) {
        ++g_pipelineStats.pyramidResumes;
        g_pipelineStats.resumeMask |= 1u << g_pipelineStats.frames;
      }
    }
    WaitForFrame(plan.oldest());
  }
#endif
  g_frame = (g_frame + 1) % FrameSlots();
  g_frameCount++;
  if (advanceLogicFrame) {
    g_logicFrameCount++;
  }
  // The frame before this one waited for here, when it read back resolves:
  // they are in guest memory before the game's next frame starts, every frame
  // alike. Applied only at the slot's next use (that frame's first draw, which
  // the game's logic may run before or after), the game read last frame's
  // values some frames and older ones others: the brightness it reads back
  // wavered (the shop's door and paper panels flickering, #21 and others), and
  // so did what it reads for objects' animation (chests, #87). The GPU is one
  // frame behind at most then, where it was two.
  // NG2_READBACK_SYNC=0 leaves them to the slot's next use, as before 0.5.65;
  // =1 waits for the frame before this one with three slots too (below).
  if (readbackSync >= 1) {
    uint32_t slots = FrameSlots();
    // With 3 frame slots in high_fps (Fixed 120 / VFR), wait on k - 2 (g_frame)
    // rather than k - 1 so DrawWorker never blocks at the end of Present() on
    // k - 1's PaceVfrPresent() sleep or FIFO swapchain wait, while still syncing
    // readbacks deterministically one 60 Hz logic interval (~16.7 ms) back.
    uint32_t target = (readbackSync == 1 && slots >= 3u && ng2::high_fps::IsActive())
                          ? (g_frame + slots - 3) % slots
                          : (g_frame + slots - 2) % slots;
    if (g_commandListPending[target] && ResolveReadbacksQueued(target)) {
      WaitForFrame(target, false);  // (not toward a drain request)
    }
  }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  // Do private work only after the guest has its N-1 data. Drains still
  // wait for the replay thread to retire this Swap.
  if (submitBeforeRetire && !producerReleased && !g_resizeRequested.load() &&
      !ResolveReadbacksQueued(plan.previous()) && !ResolveReadbacksQueued(plan.oldest()))
    releaseProducer();
  if (!prepareDuringWait) PrepareRestMeshes(g_frameCount - 1, frame);
  if (nx::perfEnabled) {
    g_drawCosts.report(nx::workerSwap.attempt);
    g_pipelineStats.report(nx::workerSwap.attempt);
  }
#endif
}

// Setup -----------------------------------------------------------------------

// The refresh of the display mode the window is on: at the start, and again
// when the window goes to another display or its mode changes (the Steam
// Deck's refresh slider): the pictures were paced by the first one's for the
// whole run wherever the display's own clock isn't measured steady.
#ifdef __SWITCH__
bool GetRenderWindow(RenderWindow& renderWindow) {
  g_displayModeHz.store(60.0);
  g_modeRefreshNs = 16'666'667;
  renderWindow = nwindowGetDefault();
  return renderWindow != nullptr;
}
#else
void ReadModeRefresh(SDL_Window* window) {
  int64_t refresh = 0;
  if (const SDL_DisplayMode* mode = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(window))) {
    if (mode->refresh_rate > 20.0f) {
      g_displayModeHz.store(double(mode->refresh_rate), std::memory_order_relaxed);
      refresh = int64_t(1e9 / double(mode->refresh_rate));
      static std::atomic<int64_t> logged{0};
      if (logged.exchange(refresh) != refresh) {
        REXLOG_INFO("video: display mode {:.2f} Hz", mode->refresh_rate);
      }
    }
  }
  if (refresh) {
    g_modeRefreshNs = refresh;
  }
}

bool SDLCALL WatchDisplayMode(void*, SDL_Event* event) {
  if (event->type == SDL_EVENT_WINDOW_DISPLAY_CHANGED || event->type == SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED) {
    int count = 0;
    SDL_Window** windows = SDL_GetWindows(&count);
    if (windows && count > 0) {
      ReadModeRefresh(windows[0]);
    }
    SDL_free(windows);
  }
  return true;
}

bool GetRenderWindow(RenderWindow& renderWindow) {
  int count = 0;
  SDL_Window** windows = SDL_GetWindows(&count);
  SDL_Window* window = (windows && count > 0) ? windows[0] : nullptr;
  SDL_free(windows);
  if (!window) {
    REXLOG_ERROR("video: no SDL window");
    return false;
  }
  ReadModeRefresh(window);
#if defined(__linux__)
  SDL_PropertiesID props = SDL_GetWindowProperties(window);
  if (auto* surface = static_cast<wl_surface*>(
          SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, nullptr))) {
    renderWindow.waylandSurface = surface;
    renderWindow.waylandDisplay = static_cast<wl_display*>(
        SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr));
    renderWindow.userData = window;
    renderWindow.getSize = [](void* userData, uint32_t* width, uint32_t* height) {
      int w = 0, h = 0;
      SDL_GetWindowSizeInPixels(static_cast<SDL_Window*>(userData), &w, &h);
      *width = uint32_t(w);
      *height = uint32_t(h);
    };
    REXLOG_INFO("video: Wayland window");
    return true;
  }
  renderWindow.display = static_cast<Display*>(
      SDL_GetPointerProperty(props, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr));
  renderWindow.window =
      static_cast<Window>(SDL_GetNumberProperty(props, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0));
  if (!renderWindow.display || !renderWindow.window) {
    REXLOG_ERROR("video: unsupported SDL video driver '{}'",
                 SDL_GetCurrentVideoDriver() ? SDL_GetCurrentVideoDriver() : "?");
    return false;
  }
  REXLOG_INFO("video: X11 window");
  return true;
#elif defined(_WIN32)
  renderWindow = static_cast<HWND>(SDL_GetPointerProperty(
      SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
  if (!renderWindow) {
    REXLOG_ERROR("video: the SDL window has no HWND");
    return false;
  }
  REXLOG_INFO("video: Win32 window");
  return true;
#else
  REXLOG_ERROR("video: unsupported platform");
  return false;
#endif
}

#endif
std::unique_ptr<RenderShader> CreateShader(const uint8_t* data, size_t size) {
#ifdef __SWITCH__
  return g_device->createShader(data, size, "main", RenderShaderFormat::DEKO3D);
#else
  return g_device->createShader(data, size, "main", RenderShaderFormat::SPIRV);
#endif
}

void CreatePipelines() {
  // Texture heap bound to sets 0-2 (2D, 3D, cube views), sampler heap to set
  // 3, push constants: three buffer addresses (vertex, pixel, shared).
  RenderDescriptorSetBuilder textureSetBuilder;
  textureSetBuilder.begin();
  textureSetBuilder.addTexture(0, TEXTURE_DESCRIPTOR_COUNT);
  textureSetBuilder.end(true, TEXTURE_DESCRIPTOR_COUNT);
  g_textureDescriptorSet = textureSetBuilder.create(g_device.get());

  RenderDescriptorSetBuilder samplerSetBuilder;
  samplerSetBuilder.begin();
  samplerSetBuilder.addSampler(0, SAMPLER_DESCRIPTOR_COUNT);
  samplerSetBuilder.end(true, SAMPLER_DESCRIPTOR_COUNT);
  g_samplerDescriptorSet = samplerSetBuilder.create(g_device.get());

  RenderPipelineLayoutBuilder layoutBuilder;
  layoutBuilder.begin(false, true);
  layoutBuilder.addDescriptorSet(textureSetBuilder);
  layoutBuilder.addDescriptorSet(textureSetBuilder);
  layoutBuilder.addDescriptorSet(textureSetBuilder);
  layoutBuilder.addDescriptorSet(samplerSetBuilder);
  layoutBuilder.addPushConstant(0, 4, PUSH_CONSTANT_SIZE,
                                RenderShaderStageFlag::VERTEX | RenderShaderStageFlag::PIXEL);
  layoutBuilder.end();
  g_pipelineLayout = layoutBuilder.create(g_device.get());

  // Blank textures for unbound slots.
  for (uint32_t i = 0; i < DESCRIPTOR_FIRST_FREE; i++) {
    RenderTextureDesc desc;
    desc.width = 1;
    desc.height = 1;
    desc.depth = 1;
    desc.mipLevels = 1;
    desc.format = RenderFormat::R8_UNORM;
    RenderTextureViewDesc viewDesc;
    viewDesc.format = desc.format;
    // NG2_DEBUG_WHITE_TEXTURES=1: unbound textures read as white, to see
    // geometry before textures work.
    static const bool white = [] {
      const char* v = std::getenv("NG2_DEBUG_WHITE_TEXTURES");
      return v && v[0] == '1';
    }();
    RenderSwizzle blank = white ? RenderSwizzle::ONE : RenderSwizzle::ZERO;
    viewDesc.componentMapping = RenderComponentMapping(blank, blank, blank, blank);
    viewDesc.mipLevels = 1;
    if (i == DESCRIPTOR_NULL_3D) {
      desc.dimension = RenderTextureDimension::TEXTURE_3D;
      desc.arraySize = 1;
      viewDesc.dimension = RenderTextureViewDimension::TEXTURE_3D;
    } else if (i == DESCRIPTOR_NULL_CUBE) {
      desc.dimension = RenderTextureDimension::TEXTURE_2D;
      desc.arraySize = 6;
      desc.flags = RenderTextureFlag::CUBE;
      viewDesc.dimension = RenderTextureViewDimension::TEXTURE_CUBE;
    } else {
      desc.dimension = RenderTextureDimension::TEXTURE_2D;
      desc.arraySize = 1;
      viewDesc.dimension = RenderTextureViewDimension::TEXTURE_2D;
    }
    g_nullTextures[i].texture = g_device->createTexture(desc);
    g_nullTextures[i].layout = RenderTextureLayout::UNKNOWN;
    g_nullTexturesReady = false;
    if (!g_nullTextures[i].texture) {
      REXLOG_ERROR("video: can't make a 1-pixel texture: no video memory");
      std::_Exit(1);
    }
    g_nullTextureViews[i] = g_nullTextures[i].texture->createTextureView(viewDesc);
    g_textureDescriptorSet->setTexture(i, g_nullTextures[i].texture.get(),
                                       RenderTextureLayout::SHADER_READ,
                                       g_nullTextureViews[i].get());
  }

  RenderSamplerDesc samplerDesc;
  samplerDesc.minFilter = RenderFilter::LINEAR;
  samplerDesc.magFilter = RenderFilter::LINEAR;
  samplerDesc.addressU = RenderTextureAddressMode::CLAMP;
  samplerDesc.addressV = RenderTextureAddressMode::CLAMP;
  samplerDesc.addressW = RenderTextureAddressMode::CLAMP;
  g_linearClampSampler = g_device->createSampler(samplerDesc);
  g_samplerDescriptorSet->setSampler(SAMPLER_LINEAR_CLAMP, g_linearClampSampler.get());

  g_fullscreenShader = CreateShader(g_fullscreen_vs, g_fullscreen_vs_size);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  auto createVariant = [](const auto& program) {
#ifdef NG2_NX_SMOKE
    std::vector<uint8_t> spirv(program.code, program.code + program.size);
    if (!RoundTowardZero()) DropRoundTowardZero(spirv);
    return CreateShader(spirv.data(), spirv.size());
#else
    return CreateShader(program.code, program.size);
#endif
  };
  for (size_t i = 0; i < g_instanceVertices.size(); ++i) {
    g_instanceVertices[i] = createVariant(g_ng2Instances[i]);
    g_pairedInstanceVertices[i] = createVariant(g_ng2PairedInstances[i]);
    g_directionalInstanceVertices[i] = createVariant(g_ng2DirectionalInstances[i]);
    g_directionalFullInstanceVertices[i] = createVariant(g_ng2DirectionalFullInstances[i]);
    g_fogInstanceVertices[i] = createVariant(g_ng2FogInstances[i]);
    g_fogFullInstanceVertices[i] = createVariant(g_ng2FogFullInstances[i]);
    // These tables omit index zero (no point lights).
    if (i) {
      g_zeroTailVertices[i] = createVariant(g_ng2ZeroTailInstances[i - 1]);
      g_zeroTailFullVertices[i] = createVariant(g_ng2ZeroTailFullInstances[i - 1]);
      g_linearVertices[i] = createVariant(g_ng2LinearInstances[i - 1]);
      g_linearFullVertices[i] = createVariant(g_ng2LinearFullInstances[i - 1]);
    }
  }
  for (size_t i = 0; i < g_materialPixels.size(); ++i)
    g_materialPixels[i] = createVariant(g_ng2Materials[i]);
  for (size_t i = 0; i < g_shadowPixels.size(); ++i)
    g_shadowPixels[i] = createVariant(g_ng2Shadows[i]);
  for (size_t i = 0; i < g_particles.size(); ++i)
    g_particles[i] = createVariant(g_ng2Particles[i]);
  for (size_t i = 0; i < g_unormPixels.size(); ++i)
    g_unormPixels[i] = createVariant(g_ng2Unorm[i]);
  // Host GPUs with vertex-only RTZ would change the exposure rounding.
  // deko3d compiles the two GLSL stages with identical f32 semantics.
#ifdef NG2_NX_SMOKE
  if (!RoundTowardZero())
#endif
    for (size_t i = 0; i < g_tonePair.size(); ++i)
      g_tonePair[i] = createVariant(g_ng2TonePair[i]);
  for (size_t i = 0; i < g_lightingVertices.size(); ++i)
    for (size_t j = 0; j < g_lightingVertices[i].size(); ++j)
      g_lightingVertices[i][j] = createVariant(g_ng2Lighting[i].programs[j]);
  for (size_t i = 0; i < g_geometryVertices.size(); ++i)
    for (size_t j = 0; j < g_geometryVertices[i].size(); ++j)
      if (const auto& program = g_ng2Geometry[i].programs[j]; program.size)
        g_geometryVertices[i][j] = createVariant(program);
#endif
  g_presentShader = CreateShader(g_present_ps, g_present_ps_size);
  RenderGraphicsPipelineDesc desc;
  desc.pipelineLayout = g_pipelineLayout.get();
  desc.vertexShader = g_fullscreenShader.get();
  desc.pixelShader = g_presentShader.get();
  desc.renderTargetFormat[0] = BACKBUFFER_FORMAT;
  desc.renderTargetBlend[0] = RenderBlendDesc::Copy();
  desc.renderTargetCount = 1;
  g_presentPipeline = g_device->createGraphicsPipeline(desc);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  g_singlePresentShader = CreateShader(g_present_single_ps, g_present_single_ps_size);
  g_copy7e3UnormShader = CreateShader(g_copy_7e3_unorm_ps, g_copy_7e3_unorm_ps_size);
  if (g_singlePresentShader) {
    auto single = desc;
    single.pixelShader = g_singlePresentShader.get();
    g_singlePresentPipeline = g_device->createGraphicsPipeline(single);
#ifdef __SWITCH__
    if (g_singlePresentPipeline && !static_cast<Deko3DGraphicsPipeline*>(g_singlePresentPipeline.get())->valid)
      g_singlePresentPipeline.reset();
#endif
  }
#endif

  g_rectListShader = CreateShader(g_rect_list_gs, g_rect_list_gs_size);
  g_copyShader = CreateShader(g_copy_ps, g_copy_ps_size);
  g_copy7e3Shader = CreateShader(g_copy_7e3_ps, g_copy_7e3_ps_size);
  g_copy7e3MsShader = CreateShader(g_copy_7e3_ms_ps, g_copy_7e3_ms_ps_size);
  g_scaleShader = CreateShader(g_scale_ps, g_scale_ps_size);
  g_imageShader = CreateShader(g_image_ps, g_image_ps_size);
  g_debugShader = CreateShader(g_debug_ps, g_debug_ps_size);
  g_depthCopyShader = CreateShader(g_depth_copy_ps, g_depth_copy_ps_size);
  g_depthCopyMsShader = CreateShader(g_depth_copy_ms_ps, g_depth_copy_ms_ps_size);

  g_guestMemory = g_device->createBuffer(RenderBufferDesc::DefaultBuffer(
      GUEST_MEMORY_SIZE, RenderBufferFlag::CONSTANT | RenderBufferFlag::STORAGE
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
      | RenderBufferFlag::VERTEX
#endif
      ));
  if (!g_guestMemory || !g_guestMemory->getDeviceAddress()) {
    REXLOG_ERROR("video: no room on the GPU for the game's memory ({} MB)", GUEST_MEMORY_SIZE >> 20);
    std::_Exit(1);
  }
  g_guestMemoryAddress = g_guestMemory->getDeviceAddress();
#if !defined(__SWITCH__) && !defined(NG2_NX_SMOKE)
  g_guestMemoryShadow = static_cast<uint8_t*>(std::calloc(GUEST_MEMORY_SIZE, 1));
#endif
}

}  // namespace

// As F7: the trace starts at the next present (the pad script's "trace").
void RequestTrace() {
  g_traceRequest = true;
}

bool IsNativeRenderer() {
  // The native renderer unless NG2_RENDERER=xenos (the SDK's GPU emulation,
  // to compare with).
  static const bool native = [] {
    const char* renderer = std::getenv("NG2_RENDERER");
    return !renderer || std::strcmp(renderer, "xenos") != 0;
  }();
  return native;
}

// The display clock (Frame Pacing Auto, native_gpu.cpp) -------------------
//
// A thread looks every millisecond whether the next present has reached the
// screen (VK_KHR_present_wait, without waiting: the swapchain's calls are
// serialized) and notes when it did: a refresh of the display, to about a
// millisecond. From those
// the display's period (as many refreshes as our frames take) and its last
// refresh, once steady for two seconds. It counts the frames that stayed up
// an extra refresh too (a repeat, the drift between the guest's vblank timer
// and the display, or a slow frame).
// (below: the rate of the display the window is on, as SDL reports it)
extern std::atomic<double> g_displayModeHz;
void RequestDisplayRate();

#if defined(_WIN32)
void ReportWindowsVblank(int64_t vblankNs, int64_t periodNs, bool steady);
#endif
namespace {
std::atomic<int64_t> g_displayRefreshNs{0}, g_displayPeriodNs{0};
std::atomic<bool> g_displaySteady{false}, g_displayRun{false};
// (left to run at exit if the device isn't destroyed, as the other workers)
std::thread* g_displayThread = nullptr;


bool LatencyLogOn() {
  static const bool on = [] {
    const char* v = std::getenv("NG2_LATENCY_LOG");
    return v && v[0] == '1';
  }();
  return on;
}

// (the display clock's thread)
void NoteInputToScreen(int64_t inputNs, int64_t presentNs, int64_t shownNs) {
  static double toPresent = 0, toScreen = 0, worst = 0, best = 1e9;
  static uint64_t count = 0;
  static int64_t logAt = 0;
  double screen = double(shownNs - inputNs) / 1e6;
  toPresent += double(presentNs - inputNs) / 1e6, toScreen += screen, count++;
  worst = std::max(worst, screen), best = std::min(best, screen);
  if (!logAt) {
    logAt = shownNs;
  }
  if (shownNs - logAt > 10'000'000'000 && count) {
    REXLOG_INFO("latency pad to present {:.1f} ms, pad to screen {:.1f} ms (best {:.1f}, worst "
                "{:.1f}; {} frames; present to screen {:.1f})",
                toPresent / double(count), toScreen / double(count), best, worst, count,
                (toScreen - toPresent) / double(count));
    toPresent = toScreen = worst = 0, best = 1e9, count = 0, logAt = shownNs;
  }
}

void DisplayClockThread() {
  uint64_t next = 0;
  int64_t last = 0, runStart = 0, logAt = 0;
  uint64_t runUnits = 0, uneven = 0, repeats = 0, frames = 0;
  uint64_t windowUnits = 0, windowUneven = 0;
  bool steady = false;
  int steadyChanges = 0;
  uint64_t secondRepeats = 0;
  int64_t secondStart = 0;
  double period = 1e9 / 60.0;
  // Refreshes a frame takes: 1 near 60 Hz; on a 120 or 240 Hz panel 2 or 4,
  // from SDL's rate, so frames are counted in the panel's own refreshes (the
  // gaps rounded to 60 Hz units read 61 Hz on a 120 Hz laptop panel, and Auto
  // never locked). 144-170 Hz, which 60 doesn't divide, stays at 1, as before.
  int every = 1;
  double lastTargetHz = 60.0;
  while (g_displayRun.load()) {
    // (the rate is asked for from the presents, every 5 s: see Present)
    const bool vfr = ng2::high_fps::IsVfrActive();
    double hz = g_displayModeHz.load();
    const double targetHz = vfr ? (hz > 0.0 ? hz : 60.0)
                                : (ng2::high_fps::IsActive() ? 120.0 : 60.0);
    if (hz > 0) {
      int n = std::clamp(int(hz / targetHz + 0.5), 1, 4);
      if (n > 1 && std::abs(hz / n - targetHz) > 1.2 * (targetHz / 60.0)) {
        n = 1;
      }
      if (n != every || targetHz != lastTargetHz) {
        every = n;
        lastTargetHz = targetHz;
        period = 1e9 / (targetHz * every);
        last = 0;  // (measured afresh, below)
        REXLOG_INFO("video: display clock counts {} refreshes a frame ({:.2f} Hz display)", every, hz);
      }
    }
    RenderSwapChain* swapChain = g_swapChain.get();
    uint64_t id = swapChain ? swapChain->getPresentId() : 0;
    if (!id) {
#if defined(_WIN32)
      // (#194: a swapchain made without VK_KHR_present_wait2 though the
      // surface offered it never has present ids: the DXGI clock instead)
      static bool dxgiTried = false;
      if (swapChain && !swapChain->canWaitForPresent() && !dxgiTried) {
        dxgiTried = true;
        RenderWindow window{};
        if (GetRenderWindow(window) &&
            StartWindowsDisplayClock(window, &g_displayRun, SteadyNs, ReportWindowsVblank)) {
          REXLOG_INFO("video: display clock from the monitor's vblanks (DXGI): the swapchain can't wait for presents");
          return;
        }
      }
#endif
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      continue;
    }
    if (!next || next > id + 1) {
      next = id;
    }
    if (next > id) {
      std::this_thread::sleep_for(std::chrono::microseconds(500));
      continue;
    }
    int shown = swapChain->pollPresent(next);
    if (shown <= 0) {
      if (shown < 0 || id - next > 4) {
        next = id + 1;  // an earlier swapchain's (or an error), or far behind: the next one
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      continue;
    }
    int64_t t = SteadyNs();
    // (present timing: when it was shown, not when the poll saw it)
    // (gamescope reports a frame once its flip is set, a few ms before the
    // refresh it goes out at: times up to 50 ms ahead taken)
    if (int64_t shownNs = swapChain->getPresentTime(next);
        shownNs > 0 && shownNs <= t + 50'000'000 && shownNs > t - 250'000'000) {
      // (how late the reports come, logged every 10 s: negative, early)
      static double lateSum = 0, lateWorst = -1e9;
      static int lateCount = 0;
      static int64_t lateLogAt = 0;
      double late = double(t - shownNs) / 1e6;
      lateSum += late, lateWorst = std::max(lateWorst, late), lateCount++;
      if (!lateLogAt) {
        lateLogAt = t;
      } else if (t - lateLogAt > 10'000'000'000) {
        REXLOG_INFO("video: present timing reports came {:.1f} ms after the frame was shown (latest {:.1f}; {})",
                    lateSum / lateCount, lateWorst, lateCount);
        lateSum = 0, lateWorst = -1e9, lateCount = 0, lateLogAt = t;
      }
      t = shownNs;
    }
    {
      std::lock_guard lock(g_taggedMutex);
      TaggedPresent& tag = g_tagged[next % 64];
      if (tag.id == next && tag.inputNs) {
        NoteInputToScreen(tag.inputNs, tag.presentNs, t);
        tag.id = 0;
      }
    }
    next++;
    int64_t dt = t - last;
    if (!last || dt > 250'000'000) {
      runStart = t, runUnits = 0, uneven = 0;
      windowUnits = 0, windowUneven = 0, steady = false;
      secondRepeats = 0, secondStart = t;  // (a stall: not a second of repeats)
      g_repeatsLastSecond.store(0);
      g_displaySteady.store(false);
    } else if (dt > period / 4) {  // (another present shown at the same refresh: none)
      // (k refreshes; a frame not a whole number of frame periods is off time)
      uint64_t k = std::max<uint64_t>(1, uint64_t(double(dt) / period + 0.5));
      double residual = double(dt) - double(k) * period;
      // Off time: over a fifth of a refresh away, but at least 1.2 ms (shown
      // times come from a loop that polls every millisecond: at 240 Hz a fifth
      // is less than that).
      uint64_t off = std::abs(residual) > std::max(period * 0.2, 1.2e6) || k % every ? 1 : 0;
      uint64_t extra = k >= uint64_t(every) ? k / every - 1 : 0;
      uneven += off, windowUneven += off;
      repeats += extra, frames++;
      secondRepeats += extra;
      runUnits += k, windowUnits += k;
      if (runUnits >= 60u * every) {
        period = double(t - runStart) / double(runUnits);
      }
      // Steady: fewer than 1 in 10 refreshes off their expected time, judged
      // over the first 5 s, then over each 5 s; once steady, lost only past
      // 1 in 4 (a busy GPU makes the reports jitter, #46: judged over the
      // whole run, steady was lost for good after a while, and Frame Pacing
      // Auto went back to the guest's own timer, which drifts from the display;
      // with 1 in 20 to start, a display reporting 4-5% off took minutes).
      bool was = steady;
      if (runUnits < 300) {
        steady = runUnits >= 120 && uneven * 10 < runUnits;
      } else if (windowUnits >= 300) {
        steady = steady ? windowUneven * 4 <= windowUnits : windowUneven * 10 < windowUnits;
        if (steady != was && steadyChanges < 20) {
          steadyChanges++;
          REXLOG_INFO("video: display clock {} ({} of {} refreshes off time)",
                      steady ? "steady again" : "no longer steady", windowUneven, windowUnits);
        }
        windowUnits = 0, windowUneven = 0;
      }
      // Not the display's refreshes when the rate measured isn't the display
      // mode's: with variable refresh (G-SYNC, FreeSync) the screen shows each
      // frame as it comes, so these are the game's own frame times, steady
      // near 60 Hz on a 144 Hz panel. Frame Pacing Auto locked the guest's
      // vblanks to them and the game ran away from itself, up to 68 fps
      // (#153). Not under gamescope, whose reported rate isn't always the
      // panel's.
      bool ownFrames = false;
      if (double hz = g_displayModeHz.load(); steady && hz > 0 && runUnits >= 60u * every && !UnderGamescope()) {
        // (against the nearest whole number of the measured rate: a 360 Hz
        // panel, counted one frame at a time, measures a real 60 Hz)
        double measured = 1e9 / period;
        double n = std::max(1.0, std::floor(hz / measured + 0.5));
        ownFrames = std::abs(measured * n - hz) > hz * 0.03;
        static bool logged = false;
        if (ownFrames && !logged) {
          logged = true;
          REXLOG_INFO("video: display clock follows the game's frames ({:.2f} Hz on a {:.2f} Hz display: variable "
                      "refresh?): not taken as the display's refreshes",
                      measured, hz);
        }
      }
      g_displayPeriodNs.store(int64_t(period));  // (a refresh: the lock takes every few)
      g_displayRefreshNs.store(t);
      g_displaySteady.store(steady && !ownFrames);
    }
    last = t;
    if (t - secondStart > 1'000'000'000) {
      g_repeatsLastSecond.store(secondStart ? int(secondRepeats) : 0);
      secondRepeats = 0, secondStart = t;
    }
    if (t - logAt > 10'000'000'000) {
      if (logAt) {
        int relaxations = g_lowRelaxations.load();
        uint32_t noTick = g_framesNoTick.exchange(0), manyTicks = g_framesManyTicks.exchange(0);
        REXLOG_INFO("video: display {:.3f} Hz{}, {} frames shown, {} stayed an extra refresh{}{}",
                    1e9 / period, g_displaySteady.load() ? " (steady)" : "", frames, repeats,
                    relaxations ? fmt::format(", Low queued a frame {} times", relaxations) : "",
                    noTick || manyTicks
                        ? fmt::format("; game frames with no tick {}, with 2 or more {}", noTick, manyTicks)
                        : "");
      }
      logAt = t, frames = 0, repeats = 0;
    }
  }
}
}  // namespace

// Input Latency Low and Lowest: a frame goes to the screen as soon as it is
// drawn, before the D3D library's Swap waits for the last flip's vblank (as
// the console must: Original). NG2_TEST_SWAP_LATE=1: after it whatever the setting.
bool PresentsBeforeSwapWait() {
  static const bool late = TestSwitch("NG2_TEST_SWAP_LATE", "1");
  // (not with 120 FPS: the flip's steps would wait for each pass's present,
  // and the passes have their own pacing)
  return !late && REXCVAR_GET(input_latency_level) >= 1 && !ng2::high_fps::Enabled();
}

void NoteInputRead() {
  if (LatencyLogOn()) {
    g_lastInputNs.store(g_inputNs.exchange(SteadyNs()));
  }
}

void NoteSubFrameInput() {
  if (LatencyLogOn()) {
    g_handedInputNs.store(SteadyNs());
  }
}

// The frame the render thread is started on shows the update before this
// loop's (it draws while this loop's runs): that update's pad read.
void NoteFrameKicked() {
  if (LatencyLogOn()) {
    g_handedInputNs.store(g_lastInputNs.load());
  }
}

// The Windows display clock's report (win_display.cpp), where there is no
// VK_KHR_present_wait: the monitor's vblanks, not our frames, so no counts.
void ReportWindowsVblank(int64_t vblankNs, int64_t periodNs, bool steady) {
  g_displayPeriodNs.store(periodNs);
  g_displayRefreshNs.store(vblankNs);
  g_displaySteady.store(steady && periodNs > 0);
}

int64_t ModeRefreshNs() {
  return g_modeRefreshNs.load();
}

double DisplayModeHz() {
  return g_displayModeHz.load(std::memory_order_relaxed);
}

bool DisplayRefresh(int64_t* lastNs, int64_t* periodNs) {
  int64_t last = g_displayRefreshNs.load(), period = g_displayPeriodNs.load();
  if (!g_displaySteady.load() || !last || !period || SteadyNs() - last > 250'000'000) {
    return false;
  }
  *lastNs = last, *periodNs = period;
  return true;
}

// Under gamescope (the Steam Deck's Game Mode, or a game run through it):
// it reports a frame reaching the screen at uneven times, a few ms either way,
// so the two settings that go by those reports misbehave there. Input Latency
// Low (each frame waits until the last is shown) made the frames come in
// pairs, 6 then 28 ms apart, and Frame Pacing Auto (the guest's vblanks on the
// reported refreshes) made them uneven: there they act as Standard and Timer.
bool DrainRequested() {
  return g_drainRequest.exchange(false, std::memory_order_relaxed);
}

// The rate of the display the window is on, as SDL reports it (0 unknown):
// sampled on the UI thread (SDL's display queries belong there), asked for
// every 5 s from the vsync thread (the window may move to another display).
rex::ui::WindowedAppContext* g_appContext = nullptr;
std::atomic<double> g_displayModeHz{0.0};
std::atomic<bool> g_displayModeQueued{false};
std::atomic<bool> g_presentDrainCheck{false};  // off before the swapchain goes

void NoteDrawStack(const std::string& stack) {
  g_drawStack = stack;
}

void SetAppContext(rex::ui::WindowedAppContext* context) {
  g_appContext = context;
}

void RequestDisplayRate() {
#ifdef __SWITCH__
  g_displayModeHz.store(60.0);
#else
  if (!g_appContext || g_displayModeQueued.exchange(true)) {
    return;
  }
  g_appContext->CallInUIThreadDeferred([] {
    int count = 0;
    SDL_Window** windows = SDL_GetWindows(&count);
    SDL_Window* window = (windows && count > 0) ? windows[0] : nullptr;
    SDL_free(windows);
    const SDL_DisplayMode* mode =
        window ? SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(window)) : nullptr;
    g_displayModeHz.store(mode ? double(mode->refresh_rate) : 0.0);
    g_displayModeQueued.store(false);
  });
#endif
}

bool PresentQueueDrained() {
  // (FIFO as created, not Mailbox, which never blocks; not Low, which empties
  // the queue on purpose; a display near 60 Hz: a faster one or a variable
  // one never holds a frame at 60 fps, so there's nothing to refill)
  if (!g_presentDrainCheck.load() || !REXCVAR_GET(vsync) || REXCVAR_GET(input_latency_level) == 2 ||
      UnderGamescope() || !g_swapChain->isVsyncEnabled() ||
      g_acquireFreeRun.load(std::memory_order_relaxed) < 30) {
    return false;
  }
  static int64_t askedNs = 0;
  int64_t now = SteadyNs();
  if (!askedNs || now - askedNs > 5'000'000'000) {
    askedNs = now;
    RequestDisplayRate();
  }
  double rate = g_displayModeHz.load();
  return rate >= 59.0 && rate <= 61.0;
}

bool PresentsImmediately() {
  return g_presentsImmediately.load(std::memory_order_relaxed);
}

bool UnderGamescope() {
  static const bool under = [] {
    const char* v = std::getenv("GAMESCOPE_WAYLAND_DISPLAY");
    bool yes = v && v[0];
    if (yes) {
      REXLOG_INFO("video: under gamescope");
    }
    return yes;
  }();
  return under;
}

// Under gamescope, where present_wait reports when gamescope took a frame,
// not when it was shown: Input Latency Lowest needs the shown times, which
// VK_EXT_present_timing gives where gamescope offers it (SteamOS 3.10; on a
// Deck in Game Mode, pad to screen 71 -> 55 ms while Low holds). Without it
// Low acts as Standard. Frame Pacing Auto acts as Timer under gamescope
// (NG2_TEST_GAMESCOPE_AUTO=1 lets it run), but Low there locks the vblanks to
// the display itself (LowLocksVblanks).
bool GamescopeUntimed() {
  if (!UnderGamescope()) {
    return false;
  }
  // (NG2_TEST_UNTIMED=1: as without it, the shown times still measured)
  static const bool untimedTest = TestSwitch("NG2_TEST_UNTIMED", "1");
  // (from the vblank thread too: g_presentDrainCheck is cleared before the
  // swapchain goes, as for PresentQueueDrained)
  if (!g_presentDrainCheck.load() || !g_swapChain) {
    return true;  // (not known yet: logged once there is one)
  }
  const bool timed = g_swapChain->hasPresentTiming() && !untimedTest;
  static std::atomic<int> logged{-1};
  if (logged.exchange(timed ? 1 : 0) != (timed ? 1 : 0)) {
    REXLOG_INFO("video: under gamescope {}; Frame Pacing Auto acts as Timer",
                timed ? "with present timing: Input Latency Lowest on (it locks the vblanks to the display)"
                      : "without present timing: Input Latency Lowest acts as Low");
  }
  return !timed;
}

// Input Latency Lowest under gamescope with present timing: the guest's vblanks
// on the display's refreshes, half a refresh after them, whichever Frame
// Pacing is set. Each frame there waits until the last is shown, which
// gamescope reports a few ms before its refresh: a vblank near that moment
// (the guest timer drifting by, about every 8 minutes at 59.998 Hz, or Auto's
// 5%) made the game's steps land on the presents' edge for minutes, up to 18
// frames a second without a step and as many with two. Half a refresh after
// it they never did (4-minute runs on a Deck: 25% still did).
bool LowLocksVblanks() {
  return REXCVAR_GET(input_latency_level) == 2 && UnderGamescope() && !GamescopeUntimed();
}

int64_t DisplayClockNow() {
  return SteadyNs();
}

bool CreateHostDevice() {
  std::lock_guard lock(g_mutex);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  g_frameStats.enabled = nx::perfEnabled;
#endif
  g_resolutionScale = RenderScaleHalves();
  g_finalScale = g_resolutionScale;  // (until the window's size is known: ApplyRenderScale)
  g_antialiasing = AntialiasingSetting();
  RenderWindow renderWindow{};
  if (!GetRenderWindow(renderWindow)) {
    return false;
  }

#ifdef __SWITCH__
  g_interface = CreateDeko3DInterface();
#else
  g_interface = CreateVulkanInterface();
#endif
  if (!g_interface) {
    REXLOG_ERROR("video: render interface unavailable");
    return false;
  }
  g_device = g_interface->createDevice();
  if (!g_device) {
    REXLOG_ERROR("video: no usable render device");
    return false;
  }
  REXLOG_INFO("video: render device '{}'", g_device->getDescription().name);
  {
    const char* v = std::getenv("NG2_PROLOGUE");
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    g_prologueMode = v ? std::clamp(std::atoi(v), 0, 2) : 1;
#else
    g_prologueMode = v ? std::clamp(std::atoi(v), 0, 2) : 0;
#endif
    if (g_prologueMode) {
      REXLOG_INFO("video: guest memory copies before the frame ({})",
                  g_prologueMode == 2 ? "own submit" : "in the frame's submit");
    }
  }

  g_queue = g_device->createCommandQueue(RenderCommandListType::DIRECT);
  for (size_t i = 0; i < NUM_FRAMES; i++) {
    g_commandLists[i] = g_queue->createCommandList();
    g_prologueLists[i] = g_queue->createCommandList();
    g_prologueOpen[i] = false;
    g_commandFences[i] = g_device->createCommandFence();
    g_acquireSemaphores[i] = g_device->createCommandSemaphore();
  }

#ifdef __SWITCH__
  g_swapChain = g_queue->createSwapChain(RenderSwapChainDesc(renderWindow, BACKBUFFER_FORMAT, 3));
  if (!g_swapChain) return false;
#else
  g_swapChain = g_queue->createSwapChain(renderWindow, SwapChainImages(), BACKBUFFER_FORMAT, 1);
#endif
  g_swapChain->setAcquireInShortWaits(false);
  const bool modeChanged =
      g_swapChain->setPresentMode(RenderPresentMode(DesiredPresentMode(ConfiguredPresentMode()))) &&
      g_swapChain->needsResize();
  // VK_EXT_present_timing under gamescope (GamescopeUntimed); NG2_PRESENT_TIMING=0
  // never, =1 everywhere it's offered (for tests).
  static const int presentTiming = [] {
    const char* v = std::getenv("NG2_PRESENT_TIMING");
    return v && (v[0] == '0' || v[0] == '1') ? v[0] - '0' : -1;
  }();
  const bool timing = presentTiming >= 0 ? presentTiming == 1 : UnderGamescope();
  if (timing && g_device->getCapabilities().presentTiming) {
    g_swapChain->setPresentTiming(true);
  }
  if (UpdateExclusiveMode() || modeChanged || (timing && g_device->getCapabilities().presentTiming)) {
    g_swapChain->resize();  // (made again with them)
  }
  REXLOG_INFO("video: present timing {}", g_swapChain->hasPresentTiming() ? "on"
              : g_device->getCapabilities().presentTiming ? (timing ? "not offered by the surface" : "off")
                                                          : "not offered by the device");
  g_presentDrainCheck.store(g_swapChain != nullptr);
  // NG2_TEST_DXGI_CLOCK=1 (Windows): the DXGI display clock even with present_wait.
  static const bool forceDxgi = [] {
#if defined(_WIN32)
    const char* v = std::getenv("NG2_TEST_DXGI_CLOCK");
    return v && v[0] == '1';
#else
    return false;
#endif
  }();
  // (the swapchain asked too: with VK_KHR_present_wait2 the surface can
  // refuse it, and then the DXGI clock is the one that works, #194)
  const bool presentWait = g_device->getCapabilities().presentWait && g_swapChain &&
                           g_swapChain->canWaitForPresent();
  if (presentWait && !forceDxgi) {
    g_displayRun.store(true);
    g_displayThread = new std::thread([] {
#if defined(__linux__)
      pthread_setname_np(pthread_self(), "Display Clock");
#endif
      DisplayClockThread();
    });
  }
#if defined(_WIN32)
  else {
    // (no present_wait, as on AMD's Windows driver: the monitor's vblanks from DXGI)
    g_displayRun.store(true);
    if (StartWindowsDisplayClock(renderWindow, &g_displayRun, SteadyNs, ReportWindowsVblank)) {
      REXLOG_INFO("video: display clock from the monitor's vblanks (DXGI)");
    } else {
      g_displayRun.store(false);
    }
  }
#endif
#if !defined(__SWITCH__) && !defined(NG2_NX_SMOKE)
  SDL_AddEventWatch(WatchTraceKey, nullptr);
  SDL_AddEventWatch(WatchDisplayMode, nullptr);
#endif
  // (whether the GPU can do Input Latency Lowest, not the setting: logged as both, #78)
  REXLOG_INFO("video: Input Latency Lowest supported (waits for the screen): {}; set to {}",
              presentWait ? "yes" : "no (the GPU can't wait for presents)",
              // (an older settings file's Low becomes Lowest just after this: ApplyWindowAtStart)
              REXCVAR_GET(input_latency_level) == 2 || REXCVAR_GET(input_latency) == 1
                  ? "Lowest"
                  : REXCVAR_GET(input_latency_level) == 1 ? "Low" : "Original");
  REXLOG_INFO("video: vertex shaders round toward zero: {}",
              RoundTowardZero()                          ? "yes"
              : g_device->getCapabilities().roundingModeRTZ ? "no (NG2_RTZ=0)"
                                                            : "no (the GPU can't)");
  // plume always returns an object; one that failed (no surface, no present
  // support, format not offered) has no images.
  if (!g_swapChain || g_swapChain->getTextureCount() == 0) {
    REXLOG_ERROR("video: cannot create the swapchain");
    return false;
  }
  g_swapChain->setVsyncEnabled(true);
  g_swapChainValid = !g_swapChain->needsResize();

  CreatePipelines();
  StartPipelineWorkers();
  MakeListedPipelines();
  return true;
}

void ShowMovieFrame(const uint8_t* const planes[3], const uint32_t pitches[3], uint32_t width,
                    uint32_t height) {
  if (!width || !height) {
    return;
  }
  // BT.601, limited range (WMV / VC-1), converted outside the lock.
  static thread_local std::vector<uint8_t> rgba;
  rgba.resize(size_t(width) * height * 4);
  for (uint32_t y = 0; y < height; y++) {
    const uint8_t* lumaRow = planes[0] + size_t(y) * pitches[0];
    const uint8_t* uRow = planes[1] + size_t(y / 2) * pitches[1];
    const uint8_t* vRow = planes[2] + size_t(y / 2) * pitches[2];
    uint8_t* out = rgba.data() + size_t(y) * width * 4;
    for (uint32_t x = 0; x < width; x++) {
      float luma = 1.164f * (float(lumaRow[x]) - 16.0f);
      float u = float(uRow[x / 2]) - 128.0f, v = float(vRow[x / 2]) - 128.0f;
      auto clamp8 = [](float f) { return uint8_t(std::clamp(f + 0.5f, 0.0f, 255.0f)); };
      out[x * 4 + 0] = clamp8(luma + 1.596f * v);
      out[x * 4 + 1] = clamp8(luma - 0.392f * u - 0.813f * v);
      out[x * 4 + 2] = clamp8(luma + 2.017f * u);
      out[x * 4 + 3] = 255;
    }
  }
  std::lock_guard lock(g_movieMutex);
  g_movieWidth = width, g_movieHeight = height;
  g_movieRGBA.swap(rgba);
  g_movieSerial++;
  g_movieTime = std::chrono::steady_clock::now();
}

void KeepMovieShown() {
  std::lock_guard lock(g_movieMutex);
  g_movieTime = std::chrono::steady_clock::now();
}

void MarkFrameStart() {
  g_frameStartNs = std::chrono::steady_clock::now().time_since_epoch().count();
}

void SetPipelineListPath(const std::filesystem::path& path) {
  g_pipelineListPath = path;
}

void StopDrawWorker();

namespace {

// Resolves the CPU reads ------------------------------------------------------
// The game decides some things from pictures it resolves to small textures and
// then reads on the CPU: a lens flare's visibility is 3600 points drawn into a
// 3x3 target with additive blending (each adds where the scene's depth leaves
// it in view), resolved, and summed by the CPU (#65). Resolves only write host
// textures, so small resolve destinations are also copied into a readback
// buffer and written into guest memory, in the texture's own layout (tiling,
// endianness), once the GPU has finished the frame: at the wait for the frame
// slot, two frames later. At a render scale above 1 a guest texel covers
// scale x scale host texels: float ones are added (counts of points, one host
// pixel each), normalized ones averaged (pictures). The resolved texture's
// memory hash is refreshed so the GPU keeps reading the host texture.
// NG2_RESOLVE_READBACK=0 turns this off.
struct ResolveReadbackItem {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  LevelLayout base{};
#endif
  uint32_t address = 0;  // guest physical, the texture's base
  xenos::xe_gpu_texture_fetch_t fetch{};
  TextureFormatInfo info;
  uint32_t width = 0, height = 0;  // guest texels
  uint32_t halfScale = 2;
  uint32_t rowWidth = 0;  // host texels a row of the readback spans
  RenderFormat format = RenderFormat::UNKNOWN;
  const RenderBuffer* buffer = nullptr;
  uint64_t offset = 0;  // into the buffer
#ifdef NG2_NX_SMOKE
  uint64_t originalOffset = UINT64_MAX;
#endif
  bool toGuest = true;    // written into guest memory (else only dumped)
  std::string dumpPath;   // F7 trace: the host texels written raw to this file
};
struct ResolveReadback {
  std::unique_ptr<RenderBuffer> buffer;
  std::vector<std::unique_ptr<RenderBuffer>> retired;  // outgrown this frame: still read by its copies
  uint64_t capacity = 0, used = 0;
  std::vector<ResolveReadbackItem> items;
};
ResolveReadback g_resolveReadbacks[NUM_FRAMES];
// Resolves up to 64x64 are read back (the brightness chain, the lens flare's
// 3x3). Not by texel count: Chapter 9's opening resolves an 80x45 picture of
// the screen, and with it read back the game waits on it forever (#73).
constexpr uint32_t kReadbackSide = 64;

bool ResolveReadbackOn() {
  static const bool on = !TestSwitch("NG2_RESOLVE_READBACK", "0");
  return on;
}

float HalfToFloat(uint16_t h) {
  uint32_t sign = uint32_t(h & 0x8000) << 16, exponent = (h >> 10) & 0x1F, mantissa = h & 0x3FF;
  uint32_t bits;
  if (exponent == 0) {
    if (mantissa == 0) {
      bits = sign;
    } else {  // subnormal
      exponent = 1;
      while (!(mantissa & 0x400)) {
        mantissa <<= 1;
        exponent--;
      }
      mantissa &= 0x3FF;
      bits = sign | ((exponent + 112) << 23) | (mantissa << 13);
    }
  } else if (exponent == 31) {
    bits = sign | 0x7F800000 | (mantissa << 13);
  } else {
    bits = sign | ((exponent + 112) << 23) | (mantissa << 13);
  }
  float f;
  std::memcpy(&f, &bits, 4);
  return f;
}

uint16_t FloatToHalf(float f) {
  uint32_t bits;
  std::memcpy(&bits, &f, 4);
  uint32_t sign = (bits >> 16) & 0x8000;
  int32_t exponent = int32_t((bits >> 23) & 0xFF) - 127 + 15;
  uint32_t mantissa = bits & 0x7FFFFF;
  if (((bits >> 23) & 0xFF) == 0xFF) {  // inf or NaN
    return uint16_t(sign | 0x7C00 | (mantissa ? 0x200 : 0));
  }
  if (exponent >= 31) {
    return uint16_t(sign | 0x7C00);  // too large: infinity
  }
  if (exponent <= 0) {
    if (exponent < -10) {
      return uint16_t(sign);
    }
    mantissa |= 0x800000;
    uint32_t shift = uint32_t(14 - exponent);
    uint32_t half = mantissa >> shift;
    if ((mantissa >> (shift - 1)) & 1) {
      half++;  // round half up
    }
    return uint16_t(sign | half);
  }
  uint32_t half = uint32_t(exponent << 10) | (mantissa >> 13);
  if (mantissa & 0x1000) {
    half++;  // round half up (may carry into the exponent, correctly)
  }
  return uint16_t(sign | half);
}

// One guest texel's bytes (before the endian swap) from its host texels.
void CombineReadbackTexels(const ResolveReadbackItem& item, const uint8_t* data, uint32_t x,
                           uint32_t y, uint8_t* out) {
  const uint32_t bytes = item.info.bytesPerBlock, half = item.halfScale;
  auto at = [&](uint32_t hx, uint32_t hy) {
    return data + item.offset + (uint64_t(hy) * item.rowWidth + hx) * bytes;
  };
  if (half == 2) {
    std::memcpy(out, at(x, y), bytes);
    return;
  }
  // The guest texel's host texels (at a half scale, 1 or 2 each way).
  const uint32_t x0 = HostCoord(x, half), x1 = std::max(HostCoord(x + 1, half), x0 + 1);
  const uint32_t y0 = HostCoord(y, half), y1 = std::max(HostCoord(y + 1, half), y0 + 1);
  const uint32_t count = (x1 - x0) * (y1 - y0);
  switch (item.format) {
    case RenderFormat::R32_FLOAT:
    case RenderFormat::R32G32_FLOAT:
    case RenderFormat::R32G32B32A32_FLOAT: {
      float sum[4] = {};
      for (uint32_t hy = y0; hy < y1; hy++) {
        for (uint32_t hx = x0; hx < x1; hx++) {
          const uint8_t* texel = at(hx, hy);
          for (uint32_t c = 0; c < bytes / 4; c++) {
            float v;
            std::memcpy(&v, texel + c * 4, 4);
            sum[c] += v;
          }
        }
      }
      std::memcpy(out, sum, bytes);
      return;
    }
    case RenderFormat::R16_FLOAT:
    case RenderFormat::R16G16_FLOAT:
    case RenderFormat::R16G16B16A16_FLOAT: {
      float sum[4] = {};
      for (uint32_t hy = y0; hy < y1; hy++) {
        for (uint32_t hx = x0; hx < x1; hx++) {
          const uint8_t* texel = at(hx, hy);
          for (uint32_t c = 0; c < bytes / 2; c++) {
            uint16_t h;
            std::memcpy(&h, texel + c * 2, 2);
            sum[c] += HalfToFloat(h);
          }
        }
      }
      for (uint32_t c = 0; c < bytes / 2; c++) {
        uint16_t h = FloatToHalf(sum[c]);
        std::memcpy(out + c * 2, &h, 2);
      }
      return;
    }
    case RenderFormat::R8_UNORM:
    case RenderFormat::R8G8_UNORM:
    case RenderFormat::R8G8B8A8_UNORM: {
      for (uint32_t c = 0; c < bytes; c++) {
        uint32_t sum = 0;
        for (uint32_t hy = y0; hy < y1; hy++) {
          for (uint32_t hx = x0; hx < x1; hx++) {
            sum += at(hx, hy)[c];
          }
        }
        out[c] = uint8_t((sum + count / 2) / count);
      }
      return;
    }
    case RenderFormat::R16_UNORM:
    case RenderFormat::R16G16_UNORM:
    case RenderFormat::R16G16B16A16_UNORM: {
      for (uint32_t c = 0; c < bytes / 2; c++) {
        uint32_t sum = 0;
        for (uint32_t hy = y0; hy < y1; hy++) {
          for (uint32_t hx = x0; hx < x1; hx++) {
            uint16_t v;
            std::memcpy(&v, at(hx, hy) + c * 2, 2);
            sum += v;
          }
        }
        uint16_t v = uint16_t((sum + count / 2) / count);
        std::memcpy(out + c * 2, &v, 2);
      }
      return;
    }
    default:
      std::memcpy(out, at(x0, y0), bytes);  // the first host texel
      return;
  }
}

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
using ResolveBatch = nx::ReadbackBatch<HostTexture, RenderBuffer>;
ResolveBatch g_resolveCopies;
#ifdef __SWITCH__
DkFence g_resolveFence[NUM_FRAMES]{};
#endif

// Record a completion point after the brightness chain. A later copy will
// make this point ineligible and the full submission fence takes over.
void MarkResolveCopies() {
  const uint32_t slot = g_frame;
  if (!g_readbackCuts[slot].arm(g_resolveReadbacks[slot].items.size())) return;
  FlushResolveCopies();
  MarkPhase(nx::GpuPhase::Readback);
#ifdef __SWITCH__
  OnRenderThread([slot](RenderCommandList* list) {
    dkCmdBufSignalFence(static_cast<Deko3DCommandList*>(list)->cmd, &g_resolveFence[slot], true);
  });
#endif
}

// Signal as soon as the small chain is followed by the full-sized
// picture, before doing the expensive colour resolve or tone mapping.
// Dependencies can already have flushed the batch, so use the actual
// readback ledger. Any later item forces the regular submission fence.
void CloseBrightnessChain() {
  if (!g_readbackCuts[g_frame].covered && ResolveReadbacksQueued(g_frame) &&
      nx::NativeEnabled() && RenderThreadEnabled() && FrameSlots() >= 3 && !g_traceFile) {
    MarkResolveCopies();
    if (nx::perfEnabled) ++g_pipelineStats.earlyCopies;
  }
}

bool WaitForResolveCopies(uint32_t slot) {
  if (!g_readbackCuts[slot].complete(g_resolveReadbacks[slot].items.size())) {
    if (nx::perfEnabled && g_readbackCuts[slot].covered) ++g_pipelineStats.deferredCopies;
    return false;
  }
  if (nx::perfEnabled) ++g_pipelineStats.readbackCuts;
#ifdef __SWITCH__
  if (static_cast<Deko3DCommandList*>(g_commandLists[slot].get())->list &&
      dkFenceWait(&g_resolveFence[slot], 30'000'000) == DkResult_Success) {
    if (nx::perfEnabled) ++g_pipelineStats.readbackEarly;
    return true;
  }
#endif
  return false;
}

struct ResolveEncoder {
#ifdef __SWITCH__
  Deko3DCommandList* list;
  void begin() {
    // Full covers all preceding writes. Preserve the invalidations from
    // plume's merged transitions, including pending descriptor changes.
    list->emitBarrier(DkBarrier_Full, list->pendingBarrierInvalidate | DkInvalidateFlags_Image);
  }
  void copy(const ResolveBatch::Copy& c) {
    const auto* image = static_cast<const Deko3DTexture*>(c.image->texture.get());
    const auto* buffer = static_cast<const Deko3DBuffer*>(c.buffer);
    DkImageView view = image->defaultView();
    view.mipLevelCount = 1;
    const DkImageRect rect{0, 0, 0, c.width, c.height, 1};
    const DkCopyBuf dst{buffer->gpu + c.offset, c.rowWidth * 4, c.rowWidth * 4 * c.height};
    dkCmdBufCopyImageToBuffer(list->cmd, &view, &rect, &dst, 0);
  }
  void end(uint32_t count) {
    // All outputs are disjoint. Make them CPU-visible together, before
    // signaling either the readback fence or the frame fence.
    list->emitBarrier(DkBarrier_Full, DkInvalidateFlags_L2Cache);
    auto& copies = GetDeko3DStats().copyReadback;
    copies.store(copies.load(std::memory_order_relaxed) + count, std::memory_order_relaxed);
  }
#else
  RenderCommandList* list;
  void begin() {}
  void copy(const ResolveBatch::Copy& c) {
    list->copyTextureRegion(
        RenderTextureCopyLocation::PlacedFootprint(c.buffer, RenderFormat::R32_FLOAT, c.width,
                                                   c.height, 1, c.rowWidth, c.offset),
        RenderTextureCopyLocation::Subresource(c.image->texture.get()));
  }
  void end(uint32_t) {}
#endif
};

void FlushResolveCopies() {
  auto& batch = g_resolveCopies;
  if (!batch.count) return;
  for (uint32_t i = 0; i < batch.count; ++i) {
    auto& image = *batch.copies[i].image;
    image.pendingReadback = false;
#ifdef __SWITCH__
    // deko3d has no physical image layouts. ResolveEncoder brackets the
    // *whole* batch with a Full + Image invalidate, then a Full + L2.
    // Those copies only read the source. It is safe to sample afterwards,
    // including when the next binding hits the texture cache. Do not post
    // up to 15 separate COPY_SOURCE transitions and leave a stale copy
    // dependency for the next pass. Vulkan still needs explicit layouts.
    image.layout = RenderTextureLayout::SHADER_READ;
#else
    Transition(image, RenderTextureLayout::COPY_SOURCE);
#endif
  }
  // The frame owns the images (including retired images) and all buffers
  // until its fence. Never capture a reference to the worker's scratch list.
  OnRenderThread([queued = batch](RenderCommandList* list) {
#ifdef __SWITCH__
    ResolveEncoder encoder{static_cast<Deko3DCommandList*>(list)};
#else
    ResolveEncoder encoder{list};
#endif
    queued.record(encoder);
  });
#ifdef __SWITCH__
  // The encoder finishes the batch with a Full plus L2 invalidation.
  // Update the ticket on the producer, in the same order as enqueue.
  g_copyOrder.full(g_frameCount);
#endif
  if (nx::perfEnabled) {
    g_pipelineStats.readbackCopies += batch.count;
    ++g_pipelineStats.readbackGroups;
  }
  batch.count = 0;
}
#endif

// Records the copy of a small resolve destination into this frame's readback
// buffer, to be written into guest memory when the frame is done.
void QueueResolveReadback(uint32_t address, const xenos::xe_gpu_texture_fetch_t& fetch,
                          HostTexture& dest) {
  if (!ResolveReadbackOn() || !dest.texture || dest.halfScale == 0) {
    return;
  }
  uint32_t width = fetch.size_2d.width + 1, height = fetch.size_2d.height + 1;
  // An F7 trace also writes the small resolves (up to 512x512: a shadow map, a reflection,
  // a ripple map) as the GPU holds them, into its folder.
  // (NG2_TRACE_RESOLVE_MAX=<side>: bigger ones too, the scene's copies)
  static const uint32_t dumpSide = [] {
    const char* v = std::getenv("NG2_TRACE_RESOLVE_MAX");
    return v ? uint32_t(std::strtoul(v, nullptr, 10)) : 512u;
  }();
  bool dump = g_traceFile && !g_traceDir.empty() && Tracing() && width && height && width <= dumpSide &&
              height <= dumpSide;
  bool toGuest = width && height && width <= kReadbackSide && height <= kReadbackSide;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (!toGuest && !dump && g_resolveCopies.count &&
      nx::NativeEnabled() && RenderThreadEnabled() && FrameSlots() >= 3)
    MarkResolveCopies();
#endif
  if (!toGuest && !dump) {
    return;
  }
  TextureFormatInfo info = GetTextureFormatInfo(fetch.format);
  // (a texel at least the endian swap's word: the swap is done per texel)
  uint32_t swapWord = fetch.endianness == xenos::Endian::k8in16 ? 2
                      : fetch.endianness == xenos::Endian::kNone ? 1 : 4;
  if (toGuest && (info.format == RenderFormat::UNKNOWN || info.blockSize != 1 ||
                  info.bytesPerBlock != RenderFormatSize(dest.format) || info.bytesPerBlock > 16 ||
                  info.bytesPerBlock < swapWord)) {
    static std::unordered_set<uint32_t> reported;
    if (reported.insert(uint32_t(fetch.format)).second) {
      REXLOG_INFO("video: resolves to texture format {} aren't read back for the CPU",
                  uint32_t(fetch.format));
    }
    toGuest = false;
    if (!dump) {
      return;
    }
  }
  if (!toGuest) {
    info.bytesPerBlock = RenderFormatSize(dest.format);
  }
  ResolveReadback& r = g_resolveReadbacks[g_frame];
  uint32_t rowWidth = (dest.width + 63) & ~63u;
  uint64_t size = uint64_t(rowWidth) * dest.height * info.bytesPerBlock;
  if (toGuest && size > (1u << 20)) {
    toGuest = false;  // (as without a trace: too big to be one the game reads back)
    if (!dump) {
      return;
    }
  }
  if (size > (dumpSide > 512 ? 160u << 20 : 16u << 20)) {
    return;  // (a trace's dump: up to 16 MB; with NG2_TRACE_RESOLVE_MAX, a scene's copy at 4x)
  }
  uint64_t reserve = size;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  bool defer = toGuest && !dump && dest.format == RenderFormat::R32_FLOAT &&
               dest.halfScale == 2 && dest.width == width && dest.height == height &&
               dest.samples == RenderSampleCount::COUNT_1 && nx::NativeEnabled();
#ifdef __SWITCH__
  const auto* image = static_cast<const Deko3DTexture*>(dest.texture.get());
  defer &= image->valid && image->type == DkImageType_2D;
#else
  // Include a separate, immediate Vulkan copy in validation runs only.
  const bool compare = defer && nx::CompareNative();
  if (compare) reserve += (size + 511) & ~511ull;
#endif
#endif
  uint64_t offset = (r.used + 511) & ~511ull;
  if (!r.buffer || offset + reserve > r.capacity) {
    // A bigger buffer: the old one stays until this frame's copies into it
    // have been read (the copies recorded so far point at it).
    uint64_t capacity = std::max<uint64_t>(offset + reserve, std::max<uint64_t>(r.capacity * 2, 64 << 10));
    auto buffer = g_device->createBuffer(RenderBufferDesc::ReadbackBuffer(capacity));
    if (!buffer) {
      return;
    }
    if (r.buffer) {
      r.retired.push_back(std::move(r.buffer));
    }
    r.buffer = std::move(buffer);
    r.capacity = capacity;
    offset = 0;
  }
  auto immediate = [&](uint64_t at) {
    Transition(dest, RenderTextureLayout::COPY_SOURCE);
    CommandList()->copyTextureRegion(
        RenderTextureCopyLocation::PlacedFootprint(r.buffer.get(), dest.format, dest.width,
                                                   dest.height, 1, rowWidth, at),
        RenderTextureCopyLocation::Subresource(dest.texture.get()));
  };
  ResolveReadbackItem item;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (defer) {
    ResolveBatch::Copy copy{&dest, r.buffer.get(), offset, width, height, rowWidth};
    if (!g_resolveCopies.canAppend(copy)) FlushResolveCopies();
#ifdef NG2_NX_SMOKE
    if (compare) {
      item.originalOffset = offset + ((size + 511) & ~511ull);
      immediate(item.originalOffset);
    }
#endif
    dest.pendingReadback = true;
    g_resolveCopies.copies[g_resolveCopies.count++] = copy;
  } else
#endif
  {
    immediate(offset);
  }
  item.address = address, item.fetch = fetch, item.info = info;
  item.width = width, item.height = height, item.halfScale = dest.halfScale, item.rowWidth = rowWidth;
  item.format = dest.format, item.buffer = r.buffer.get(), item.offset = offset;
  item.toGuest = toGuest;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  // The destination layout depends only on the immutable fetch. Compute
  // it while recording, before blocking on any GPU work. Keep all guest
  // memory checks and writes after the fence, in original request order.
  if (toGuest) {
    // Brightness requests repeat the same channel layouts each frame.
    // Cache only pure address calculations, never the pixels or the fence.
    struct LayoutMemo {
      uint32_t words[6]{};
      LevelLayout level{};
    };
    static std::array<LayoutMemo, 16> layouts{};
    auto& layout = layouts[r.items.size() & 15];
    static_assert(sizeof(fetch) == sizeof(layout.words));
    if (!layout.level.size || std::memcmp(layout.words, &fetch, sizeof(fetch))) {
      layout.level = GetTextureLayout(fetch, info, width, height).levels[0];
      std::memcpy(layout.words, &fetch, sizeof(fetch));
    }
    item.base = layout.level;
#ifdef NG2_NX_SMOKE
    if (nx::CompareNative()) {
      static uint64_t checks;
      const auto ref = GetTextureLayout(fetch, info, width, height).levels[0];
      nx::Compared("brightness-layout", checks, ref.width == item.base.width &&
          ref.height == item.base.height && ref.pitchBlocks == item.base.pitchBlocks &&
          ref.offsetX == item.base.offsetX && ref.offsetY == item.base.offsetY &&
          ref.start == item.base.start && ref.size == item.base.size);
    }
#endif
  }
#endif
  if (dump) {
    static uint32_t n = 0;
    item.dumpPath = fmt::format("{}/resolve-{}-{:03}-{:08x}-{}x{}-host{}.raw", g_traceDir, g_frameCount,
                                n++, address, dest.width, dest.height, uint32_t(dest.format));
  }
  r.items.push_back(item);
  r.used = offset + reserve;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (defer && r.items.size() == 15 && g_resolveCopies.brightnessComplete()) {
    CloseBrightnessChain();
    const bool complete = g_readbackCuts[g_frame].complete(15);
    if (nx::perfEnabled && complete) ++g_pipelineStats.pyramidCuts;
    const nx::FramePipeline plan{g_frame};
    if (nx::perfEnabled && complete && !g_hadPyramid[plan.previous()]) {
      ++g_pipelineStats.prologueRestarts;
      g_pipelineStats.prologuePeak = std::max(g_pipelineStats.prologuePeak, uint32_t(g_prologueCopies[g_frame].size()));
    }
    if (complete && !g_profile.enabled && !g_traceFile && RenderThreadEnabled() && nx::NativeEnabled() &&
        FrameSlots() == plan.slots && g_prologueOpen[g_frame] && g_earlyPrologue[g_frame].empty() &&
        nx::FramePipeline::earlyCopies(complete, g_hadPyramid[plan.previous()], g_prologueCopies[g_frame].size())) {
      EncodeCopyPrefix(g_frame, true);
    }
  }
#endif
  if (!toGuest) {
    return;
  }
  static std::unordered_set<uint64_t> logged;
  if (logged.insert(uint64_t(address) << 32 | width << 16 | height).second) {
    REXLOG_INFO("video: resolve {}x{} texture format {} at {:#x} read back for the CPU", width,
                height, uint32_t(fetch.format), address);
  }
}

void StoreResolvePixels(const ResolveReadbackItem& item, const LevelLayout& level,
                        const uint8_t* data, uint8_t* out, [[maybe_unused]] bool packed) {
  const uint32_t bytes = item.info.bytesPerBlock;
  uint32_t bppLog2 = uint32_t(std::countr_zero(bytes));
  uint8_t texel[16];
#if (defined(__SWITCH__) || defined(NG2_NX_SMOKE)) && defined(__ARM_NEON)
  if (packed && nx::ReadbackTiles::fits(item.width, item.height, item.rowWidth,
                                         level.offsetX, level.offsetY, level.pitchBlocks, level.size)) {
    nx::ReadbackTiles::store(out, data + item.offset, item.width, item.rowWidth, level.pitchBlocks);
    return;
  }
#endif
  for (uint32_t y = 0; y < item.height; y++) {
    uint32_t x = 0;
#if (defined(__SWITCH__) || defined(NG2_NX_SMOKE)) && defined(__ARM_NEON)
    if (packed) {
      // The unscaled brightness chain uses 32-bit big-endian texels.
      // As in CopyTiledRows, four aligned texels occupy 16 adjacent bytes.
      const auto* src = data + item.offset + uint64_t(y) * item.rowWidth * 4;
      for (; x + 4 <= item.width; x += 4) {
        const int32_t offset = TiledOffset2D(int32_t(x + level.offsetX), int32_t(y + level.offsetY),
                                             level.pitchBlocks, 2);
        if (offset < 0 || uint64_t(offset) + 16 > level.size) break;
        vst1q_u8(out + offset, vrev32q_u8(vld1q_u8(src + x * 4)));
      }
    }
#endif
    for (; x < item.width; x++) {
      CombineReadbackTexels(item, data, x, y, texel);
      EndianSwap(texel, bytes, item.fetch.endianness);
      int64_t offset;
      if (item.fetch.tiled) {
        offset = TiledOffset2D(int32_t(x + level.offsetX), int32_t(y + level.offsetY),
                               level.pitchBlocks, bppLog2);
      } else {
        offset = (int64_t(y + level.offsetY) * level.pitchBlocks + (x + level.offsetX)) * bytes;
      }
      if (offset >= 0 && uint64_t(offset) + bytes <= level.size) {
        std::memcpy(out + offset, texel, bytes);
      }
    }
  }
}

// Writes one read-back resolve into guest memory, in the texture's layout.
void WriteResolveReadback(const ResolveReadbackItem& item, const uint8_t* data) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  const LevelLayout& level = item.base;
#else
  TextureLayout layout = GetTextureLayout(item.fetch, item.info, item.width, item.height);
  const LevelLayout& level = layout.levels[0];
#endif
  if (uint64_t(item.address) + level.start + level.size > GUEST_MEMORY_SIZE) {
    return;
  }
  // Not over memory the CPU has changed since the resolve (freed and reused,
  // a texture loaded there): that is the game's now, and the resolved host
  // texture is already stale.
  const auto it = g_resolvedMemory.find(item.address);
  if (it != g_resolvedMemory.end()) {
    if (it->second.stale || ResolvedMemoryHash(item.address, it->second.size) != it->second.hash) {
      return;
    }
  }
  uint8_t* out = guest::Physical(item.address) + level.start;
  bool packed = false;
#if (defined(__SWITCH__) || defined(NG2_NX_SMOKE)) && defined(__ARM_NEON)
  packed = item.halfScale == 2 && item.info.bytesPerBlock == 4 && item.width >= 4 &&
           item.fetch.tiled && item.fetch.endianness == xenos::Endian::k8in32 &&
           (level.offsetX & 3) == 0 && nx::NativeEnabled();
#endif
#ifdef NG2_NX_SMOKE
  std::vector<uint8_t> reference;
  if (packed && nx::CompareNative()) {
    // Check padding too. Only the native result is written to guest memory.
    reference.assign(out, out + level.size);
    StoreResolvePixels(item, level, data, reference.data(), false);
  }
#endif
  StoreResolvePixels(item, level, data, out, packed);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  nx::AssetPages::written(guest::Virtual(0), item.address + level.start, level.size);
#endif
#ifdef NG2_NX_SMOKE
  if (!reference.empty()) {
    static thread_local uint64_t checks;
    nx::Compared("readback", checks, !std::memcmp(out, reference.data(), level.size));
  }
#endif
  // The CPU didn't write this memory: the resolved host texture stays current.
  if (it != g_resolvedMemory.end()) {
    it->second.hash = ResolvedMemoryHash(item.address, it->second.size);
  }
}

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
bool CompletePyramid(uint32_t frame) {
  return g_readbackCuts[frame].complete(15) && g_resolveReadbacks[frame].items.size() == 15;
}
#endif

// Resolves of that frame slot waiting to be read back.
bool ResolveReadbacksQueued(uint32_t frame) {
  return !g_resolveReadbacks[frame].items.empty();
}

// After the frame's fence: its read-back resolves into guest memory.
void ApplyResolveReadbacks(uint32_t frame) {
  ResolveReadback& r = g_resolveReadbacks[frame];
  if (!r.items.empty()) {
    const RenderBuffer* mapped = nullptr;
    const uint8_t* data = nullptr;
    for (const ResolveReadbackItem& item : r.items) {
      if (item.buffer != mapped) {
        if (data) {
          const_cast<RenderBuffer*>(mapped)->unmap();
        }
        mapped = item.buffer;
        data = static_cast<const uint8_t*>(const_cast<RenderBuffer*>(mapped)->map());
      }
#ifdef NG2_NX_SMOKE
      if (item.originalOffset != UINT64_MAX) {
        static thread_local uint64_t checks;
        bool same = data != nullptr;
        for (uint32_t y = 0; same && y < item.height; ++y) {
          const auto* row = data + uint64_t(y) * item.rowWidth * 4;
          same = !std::memcmp(row + item.offset, row + item.originalOffset, item.width * 4);
          if (!same) {
            REXLOG_ERROR("resolve compare slot={} addr={:x} width={} y={} offset={} ref={}",
                         frame, item.address, item.width, y, item.offset, item.originalOffset);
          }
        }
        nx::Compared("resolve-batch", checks, same);
      }
#endif
      if (data && item.toGuest) {
        WriteResolveReadback(item, data);
      }
      if (data && !item.dumpPath.empty()) {
        if (FILE* f = std::fopen(item.dumpPath.c_str(), "wb")) {
          uint32_t bytes = RenderFormatSize(item.format);
          for (uint32_t y = 0; y < HostCoord(item.height, item.halfScale); y++) {
            std::fwrite(data + item.offset + uint64_t(y) * item.rowWidth * bytes, bytes,
                        HostCoord(item.width, item.halfScale), f);
          }
          std::fclose(f);
        }
      }
    }
    if (data) {
      const_cast<RenderBuffer*>(mapped)->unmap();
    }
    r.items.clear();
  }
  r.retired.clear();
  r.used = 0;
}

}  // namespace

void DestroyHostDevice() {
  g_presentDrainCheck.store(false);
  g_lastFrameSlots = 0;
  g_lastSwapChainImages = 0;
  StopDrawWorker();
  if (g_displayThread) {
    g_displayRun.store(false);
    g_displayThread->join();
    delete g_displayThread;
    g_displayThread = nullptr;
  }
  g_displayRun.store(false);  // (the Windows display clock's thread, detached, stops too)
  std::lock_guard lock(g_mutex);
  if (g_queue) {
    if (g_recording) {
      OnRenderThread([](RenderCommandList* list) { list->end(); });
      g_recording = false;
    }
    WaitForGPU();
    if (RenderThreadEnabled()) {
      g_renderThread.Stop();
    }
  }
  StopPipelineWorkers();
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  g_pipelineHints.clear();
  g_pipelineHint = {};
#endif
  g_pipelines.clear();
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  g_instancePipelines.clear();
  g_instanceVertices = {};
  g_pairedInstanceVertices = {};
  g_directionalInstanceVertices = {};
  g_directionalFullInstanceVertices = {};
  g_fogInstanceVertices = {};
  g_fogFullInstanceVertices = {};
  g_zeroTailVertices = {};
  g_zeroTailFullVertices = {};
  g_linearVertices = {};
  g_linearFullVertices = {};
  g_materialPixels = {};
  g_shadowPixels = {};
  g_tonePair = {};
  g_particles = {};
  g_unormPixels = {};
  g_unormSampler = {};
  g_wrapSampler = {};
  g_momentSampler = {};
  g_equalMoments = 0;
  g_exposureSampler = {};
  g_screenSampler = {};
  g_alphaRim = {};
  g_blackMask = {};
  g_positiveRGB = {};
  g_rimSampler = {};
  g_postSource = {};
  g_lightingVertices = {};
  g_geometryVertices = {};
  g_shaderBindings = {};
#endif
  g_guestShaders.clear();
  g_hostShaders.clear();
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  g_textureDirectory = {};
  g_frameBindings = {};
  g_textureChecks.invalidate();
#endif
  g_textures.clear();
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  g_idlePlanes = {};
  g_resolveCopies = {};
  for (auto& cut : g_readbackCuts) cut = {};
  for (auto& had : g_hadPyramid) had = false;
  for (auto& words : g_bindingWords) words = {};
  for (auto& words : g_compactWords) words = {};
  g_lastShared = {};
  g_quadIndices = {};
  g_prepare = {};
  g_stream = {};
  g_standby = {};
  g_packs = {};
  g_packLoad = 0;
  g_neighborhood = {};
  g_streamWork.store(false, std::memory_order_relaxed);
  {
    std::lock_guard guard(g_loadMutex);
    g_streamQueue.clear();
    g_loadHints.clear();
    g_hintLoad = g_streamLoad = g_queuedLoad = 0;
    g_packQueue.clear();
    g_vertexPack = {};
    g_vertexLoad = 0;
    g_liveVertexHints.store(false, std::memory_order_relaxed);
    g_vertexHints.clear();
    g_vertexPrep = {};
    g_incoming.clear();
    g_exterior.clear();
    g_interior.clear();
    g_lateTextures.clear();
  }
#endif
  for (auto& garbage : g_garbage) {
    garbage.clear();
  }
  for (auto& readback : g_resolveReadbacks) {
    readback = ResolveReadback();
  }
  g_samplers.clear();
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  g_samplerBindings = {};
#endif
  for (auto& allocator : g_uploads) {
    allocator.chunks.clear();
  }
  for (auto& allocator : g_copyUploads) {
    allocator.chunks.clear();
  }
  g_guestMemory.reset();
  g_frameRanges.clear();
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  g_staticIndices = {};
  g_skins = {};
  g_nativeUV = {};
  g_rest.reset();
  g_skinGroups.clear();
  for (auto& queue : g_restWork) queue.clear();
  g_restActors = {};
  g_staticBounds.clear();
  g_cutStrips.entries.fill({});
  g_stripBlocks.reset();
  g_restRanges.reset();
  g_packedIndices = {};
  g_instanceMeshes = {};
  g_effectQuads.directory.fill({});
  g_restCulls.clear();
  g_latePages.reset();
  g_instanceJobs.clear();
  g_skinPalettes.clear();
  g_exportedGuestMemory = false;
  g_lastPalette = 0;
  g_guestMemoryShadow = {};
#else
  std::free(g_guestMemoryShadow);
  g_guestMemoryShadow = nullptr;
#endif
  g_guestMemoryRanges.clear();
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  g_rangeHints = {};
#endif
  g_resolveTemps.clear();
  g_copyPipelines.clear();
  g_copyShader.reset();
  g_copy7e3Shader.reset();
  g_copy7e3MsShader.reset();
  g_scaleShader.reset();
  g_reducedBloom.reset();
  g_rectListShader.reset();
  g_framebuffers.clear();
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  g_focusSpare.reset();
  g_focusHistory = {};
  g_sceneDepth = {};
  g_shadowDepth = {};
  g_largeShadowDepth = {};
  g_surfaceBindings.invalidate();
#endif
  g_surfaces.clear();
  g_gammaTable.reset();
  g_movieTexture.reset();
  g_movieUploaded = 0;
  g_lastResolve.clear();
  g_resolvedTextures.clear();
  g_resolvedMemory.clear();
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  g_resolvePages.clear();
#endif
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  g_singlePresentPipeline.reset();
  g_singlePresentShader.reset();
  g_copy7e3UnormShader.reset();
#endif
  g_presentPipeline.reset();
  g_presentShader.reset();
  g_fullscreenShader.reset();
  // (the UI images: before the device they were made on)
  g_imagePipelines.clear();
  g_uiComposite.reset();
  g_imageShader.reset();
  {
    std::lock_guard lock(g_uiImagesMutex);
    for (auto& [key, made] : g_uiImageTextures) {
      made.texture.reset();
    }
  }
  for (auto& view : g_nullTextureViews) {
    view.reset();
  }
  for (auto& texture : g_nullTextures) {
    texture.texture.reset();
  }
  g_linearClampSampler.reset();
  g_pipelineLayout.reset();
  g_samplerDescriptorSet.reset();
  g_textureDescriptorSet.reset();
  g_swapChainFramebuffers.clear();
  g_swapChain.reset();
  for (size_t i = 0; i < NUM_FRAMES; i++) {
    g_commandLists[i].reset();
    g_prologueLists[i].reset();
    g_prologueOpen[i] = false;
    g_commandFences[i].reset();
    g_acquireSemaphores[i].reset();
  }
  g_renderSemaphores.clear();
  for (GpuTiming& t : g_gpuTiming) {  // (before the device: they belong to it)
    t.pool.reset();
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    t.transfer.reset();
#endif
#ifdef __SWITCH__
    t.coverage.reset();
    t.triedCoverage = false;
#endif
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    t.attempt = 0;
#endif
    t.count = 0;
    t.kinds.clear();
  }
  g_queue.reset();
  g_device.reset();
  g_interface.reset();
}

// D3D hooks -------------------------------------------------------------------

void RunClear(uint32_t device, uint32_t rectCount, const int32_t (*rects)[4], uint32_t flags,
             uint32_t color, float z, uint32_t stencil) {
  std::lock_guard lock(g_mutex);
  if (!g_device) {
    return;
  }
  FlushPendingDraw();
  BeginFrame();
  HostTexture* target = GetSurface(guest::Load32(device + guest::device::kRenderTargets), false, nullptr, true);
  std::unique_ptr<HostTexture>* depthOwner = nullptr;
  HostTexture* depth = GetSurface(guest::Load32(device + guest::device::kDepthStencil), true, &depthOwner);
  // 360 flags: 0x1-0x8 render targets 0-3, 0x10 Z, 0x20 stencil.
  bool clearColor = (flags & 0x1) && target;
  bool clearDepth = (flags & 0x10) && depth;
  bool clearStencil = (flags & 0x20) && depth;
  if (Tracing()) {
    TraceLog("clear flags {:#x} rects {} target {:x} {}x{} depth {:x} {}x{} z {} stencil {}", flags, rectCount,
             reinterpret_cast<uintptr_t>(target), target ? target->width : 0, target ? target->height : 0,
             reinterpret_cast<uintptr_t>(depth), depth ? depth->width : 0, depth ? depth->height : 0, z, stencil);
    for (uint32_t i = 0; i < rectCount && rects; i++) {
      TraceLog("  rect {} {} {} {} color {:08x} scissor {}", rects[i][0], rects[i][1], rects[i][2], rects[i][3], color,
               guest::Load32(device + kScissorEnable));
    }
  }
  if (!clearColor && !(flags & 0xE) && !clearDepth && !clearStencil) {
    return;
  }
  if (!target && !depth) {
    return;  // targets 1-3 without 0: rects can't be clipped; not seen
  }
  // Attachments of different shapes can't share a framebuffer.
  bool together = target && depth && target->width == depth->width &&
                  target->height == depth->height && target->samples == depth->samples;

  // Rects clipped to the target; with rects given but none usable, nothing
  // to clear.
  int32_t limitX = int32_t(target ? target->width : depth->width);
  int32_t limitY = int32_t(target ? target->height : depth->height);
  uint32_t half = target ? target->halfScale : depth->halfScale;  // guest to host pixels
  // As D3D's Clear, within the scissor while the game has it on (a whole
  // target clear then clears the scissor's rect).
  // (the guest size back from the host one: HostCoord rounds half pixels down)
  int32_t guestX = int32_t((uint32_t(limitX) * 2 + half - 1) / half);
  int32_t guestY = int32_t((uint32_t(limitY) * 2 + half - 1) / half);
  int32_t clip[4] = {0, 0, guestX, guestY};
  bool scissor = guest::Load32(device + kScissorEnable) != 0;
  if (scissor) {
    for (uint32_t k = 0; k < 4; k++) {
      int32_t edge = int32_t(guest::Load32(device + kScissorRect + 4 * k));
      clip[k] = k < 2 ? std::max(clip[k], edge) : std::min(clip[k], edge);
    }
  }
  const int32_t (*sources)[4] = rects;
  uint32_t sourceCount = rectCount;
  const int32_t whole[1][4] = {{0, 0, guestX, guestY}};
  if (!rectCount && scissor) {
    sources = whole, sourceCount = 1;
  }
  std::vector<RenderRect> clearRects;
  for (uint32_t i = 0; i < sourceCount; i++) {
    // Clamped in guest pixels first: huge rects would overflow when scaled.
    RenderRect rect(HostCoord(std::clamp(sources[i][0], clip[0], std::max(clip[0], clip[2])), half),
                    HostCoord(std::clamp(sources[i][1], clip[1], std::max(clip[1], clip[3])), half),
                    HostCoord(std::clamp(sources[i][2], clip[0], std::max(clip[0], clip[2])), half),
                    HostCoord(std::clamp(sources[i][3], clip[1], std::max(clip[1], clip[3])), half));
    if (rect.right > rect.left && rect.bottom > rect.top) {
      clearRects.push_back(rect);
    }
  }
  if (sourceCount && clearRects.empty()) {
    return;
  }
  const RenderRect* rectData = clearRects.empty() ? nullptr : clearRects.data();
  uint32_t rectDataCount = uint32_t(clearRects.size());

  RenderColor value(float((color >> 16) & 0xFF) / 255.0f, float((color >> 8) & 0xFF) / 255.0f,
                    float(color & 0xFF) / 255.0f, float(color >> 24) / 255.0f);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  auto restoreForClear = [&](HostTexture* surface) {
    if (!surface->savedColor) return;
    const bool full = !rectDataCount || (rectDataCount == 1 && !rectData->left && !rectData->top &&
                      rectData->right == int32_t(surface->width) && rectData->bottom == int32_t(surface->height));
    RestoreSurface(*surface, full);
  };
  if (depth && clearStencil) depth->stencilUsed = true;
  if (depthOwner && clearDepth && DepthFor(*depth).saved.source == depth) {
    auto& history = DepthFor(*depth);
    const bool shadow = &history != &g_sceneDepth;
    const bool full = !rectDataCount || (rectDataCount == 1 && !rectData->left && !rectData->top &&
                      rectData->right == int32_t(depth->width) && rectData->bottom == int32_t(depth->height));
    if (history.saved.rotate(depth, history.spare.get(), full, shadow && clearStencil)) {
      depthOwner->swap(history.spare);
      depth = depthOwner->get();
      // The spare may still be a depth attachment from an older list.
      // Order its writes even when the layout will stay the same.
      if (depth->layout == RenderTextureLayout::DEPTH_WRITE) {
        CommandList()->barriers(RenderBarrierStage::GRAPHICS,
                                RenderTextureBarrier(depth->texture.get(), depth->layout));
      }
#ifdef NG2_NX_SMOKE
      if (nx::CompareNative()) {
        static uint64_t checks[2];
        nx::Compared(shadow ? "shadow-rotate" : "depth-rotate", checks[shadow],
                     history.saved.source == history.spare.get() && history.saved.source != depth &&
                     depth->texture != history.spare->texture && full &&
                     (shadow ? (nx::shadowSize(depth->width, depth->height) &&
                                (clearStencil || (!depth->stencilUsed && !history.spare->stencilUsed)))
                             : (depth->width == 960 && depth->height == 540 && !depth->stencilUsed)));
      }
#endif
    }
  }
#endif
  if (clearColor) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    restoreForClear(target);
#endif
    BindFramebuffer(target, together ? depth : nullptr);
    CommandList()->clearColor(0, value, rectData, rectDataCount);
  }
  if (clearDepth || clearStencil) {
    if (!(clearColor && together)) {
      BindFramebuffer(nullptr, depth);
    }
    // The rects within the depth buffer too: it can be smaller than the
    // color target they were clipped to, and a clear outside its
    // attachment is invalid (a driver may fault).
    std::vector<RenderRect> depthRects;
    for (const RenderRect& r : clearRects) {
      RenderRect d(std::min(r.left, int32_t(depth->width)), std::min(r.top, int32_t(depth->height)),
                   std::min(r.right, int32_t(depth->width)), std::min(r.bottom, int32_t(depth->height)));
      if (d.right > d.left && d.bottom > d.top) {
        depthRects.push_back(d);
      }
    }
    if (clearRects.empty() || !depthRects.empty()) {
      CommandList()->clearDepthStencil(clearDepth, clearStencil, z, stencil & 0xFF,
                                       depthRects.empty() ? nullptr : depthRects.data(),
                                       uint32_t(depthRects.size()));
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
      if (clearDepth && z == 0.0f && clearRects.empty() && nx::shadowSize(depth->width, depth->height))
        depth->uniformShadow = true;
#endif
    }
  }
  for (uint32_t i = 1; i < 4; i++) {
    HostTexture* other =
        (flags & (1u << i))
            ? GetSurface(guest::Load32(device + guest::device::kRenderTargets + i * 4), false, nullptr, true)
            : nullptr;
    if (other && (!rectDataCount || (other->width == uint32_t(limitX) &&
                                     other->height == uint32_t(limitY)))) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
      restoreForClear(other);
#endif
      BindFramebuffer(other, nullptr);
      CommandList()->clearColor(0, value, rectData, rectDataCount);
    }
  }
}

void RunResolve(uint32_t device, uint32_t flags, uint32_t sourceRect, uint32_t destTexture,
               uint32_t destPoint, uint32_t clearColor, float clearZ, uint32_t clearStencil) {
  std::lock_guard lock(g_mutex);
  StageTimer timer(Stage::kResolve);
  if (!g_device) {
    return;
  }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  HostTexture* mirrored = nullptr;
  FlushImmediate(MirrorResolve(flags, sourceRect, destTexture, destPoint) ? &mirrored : nullptr);
#else
  FlushPendingDraw();
#endif
  BeginFrame();
  struct ResolveSpan {
    ResolveSpan() {
      if (g_profile.perDraw && MarkGpu(GpuMark::kResolveStart)) {
        g_gpuTiming[g_frame].resolveLabels.emplace_back("nothing");
        label = g_gpuTiming[g_frame].resolveLabels.size();
      } else if (!g_profile.perDraw) {
        MarkGpu(GpuMark::kResolveStart);
      }
    }
    size_t label = 0;  // (its place + 1 among the frame's labels; 0: not labelled)
    ~ResolveSpan() { MarkGpu(GpuMark::kResolveEnd); }
  } resolveSpan;
  if (destTexture) {
    // (texture objects hold CPU virtual addresses; the memo's fetch constants physical)
    ForgetFrameTextures(PhysicalAddress(uint32_t(ReadTextureFetch(destTexture).base_address) << 12));
  }
  uint32_t source = flags & 7;
  bool depth = source == 4;
  uint32_t surface = depth ? guest::Load32(device + guest::device::kDepthStencil)
                           : guest::Load32(device + guest::device::kRenderTargets + source * 4);
  std::unique_ptr<HostTexture>* owner = nullptr;
  HostTexture* target = GetSurface(surface, depth, &owner);
  if (Tracing()) {
    TraceLog("resolve flags {:#x} from {} to {:#x}", flags,
                target ? fmt::format("{}x{} fmt {}", target->width, target->height,
                                     uint32_t(target->format))
                       : std::string("none"),
                destTexture ? uint32_t(ReadTextureFetch(destTexture).base_address) << 12 : 0u);
  }

  if (target && destTexture) {
    auto fetch = ReadTextureFetch(destTexture);
    uint32_t address = PhysicalAddress(uint32_t(fetch.base_address) << 12);
    HostTexture* dest = GetResolveDestination(address, fetch, target->halfScale);
    if (dest) {
      int32_t x1 = 0, y1 = 0, x2 = int32_t(target->width), y2 = int32_t(target->height);
      if (sourceRect) {
        x1 = guest::LoadS32(sourceRect);
        y1 = guest::LoadS32(sourceRect + 4);
        x2 = guest::LoadS32(sourceRect + 8);
        y2 = guest::LoadS32(sourceRect + 12);
      }
      uint32_t dx = destPoint ? guest::Load32(destPoint) : 0;
      uint32_t dy = destPoint ? guest::Load32(destPoint + 4) : 0;
      // Guest pixels to the targets' host pixels.
      if (sourceRect) {
        uint32_t half = target->halfScale;
        x1 = HostCoord(x1, half), y1 = HostCoord(y1, half);
        x2 = HostCoord(x2, half), y2 = HostCoord(y2, half);
      }
      dx = HostCoord(dx, target->halfScale), dy = HostCoord(dy, target->halfScale);
      if (dx < dest->width && dy < dest->height) {
        x1 = std::max(x1, 0);
        y1 = std::max(y1, 0);
        x2 = std::min({x2, int32_t(target->width), x1 + int32_t(dest->width - dx)});
        y2 = std::min({y2, int32_t(target->height), y1 + int32_t(dest->height - dy)});
      } else {
        x2 = x1;
      }
      if (depth && dest->format != RenderFormat::R32_FLOAT) {
        static bool warned = false;
        if (!warned) {
          warned = true;
          REXLOG_WARN("video: depth resolved into texture format {}, not converted",
                      uint32_t(fetch.format));
        }
      }
      if (resolveSpan.label) {
        bool byDraw = depth || target->float7e3 || dest->format != target->format;
        g_gpuTiming[g_frame].resolveLabels[resolveSpan.label - 1] = fmt::format(
            "{}x{} fmt {} x{}{} to {}x{} fmt {} [{}x{}] {}{}", target->width, target->height, int(target->format),
            int(target->samples), target->float7e3 ? " 7e3" : "", dest->width, dest->height, int(dest->format),
            x2 - x1, y2 - y1,
            depth ? "depth draw" : byDraw ? "draw" : target->samples != RenderSampleCount::COUNT_1 ? "resolve" : "copy",
            (flags & 0x300) ? " +clear" : "");
      }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
      if (!depth && !dx && !dy && (dest->width > kReadbackSide || dest->height > kReadbackSide) &&
          x2 - x1 == int32_t(dest->width) && y2 - y1 == int32_t(dest->height))
        CloseBrightnessChain();
      const nx::ResolveRegion area{target->width, target->height, dest->width, dest->height,
                                   x1, y1, x2, y2, dx, dy};
      const bool savedDepth = depth && (area.sceneDepth(flags) || area.shadowDepth(flags)) &&
                              owner && nx::NativeEnabled() &&
                              fetch.format == xenos::TextureFormat::k_24_8_FLOAT &&
                              SaveDepth(*target, *dest);
      // A partial write to the resolved texture must preserve its other pixels.
      if (!savedDepth) RequireDepthOutput(dest);
      bool exchanged = false;
      if (nx::NativeEnabled() && !depth && !target->float7e3 && !dest->float7e3 &&
          target->format == dest->format && target->halfScale == dest->halfScale &&
          target->samples == RenderSampleCount::COUNT_1 && dest->samples == RenderSampleCount::COUNT_1 &&
          !target->pendingReadback && !dest->pendingReadback && !target->blankShadow && !dest->blankShadow &&
          target->layout != RenderTextureLayout::UNKNOWN && dest->descriptor && owner &&
          fetch.format != xenos::TextureFormat::k_8 && fetch.format != xenos::TextureFormat::k_24_8 &&
          fetch.format != xenos::TextureFormat::k_24_8_FLOAT &&
          area.exchange(flags, target->format == RenderFormat::R32_FLOAT,
                         target->format == RenderFormat::R8G8B8A8_UNORM,
                         target->format == RenderFormat::R16G16_SNORM)) {
        // Descriptors, command records, framebuffer keys and layout history
        // follow the physical object. Exchange only its logical ownership.
        if (!target->descriptor) SetDescriptor(*target);
        if (target->descriptor && target->view && dest->view) {
          auto& output = g_resolvedTextures.at(ResolvedKey(address, fetch));
          owner->swap(output);
          std::swap(target, dest);
          g_lastResolve[address] = dest;
          exchanged = true;
          if (flags & 0x100) {
            if (nx::perfEnabled) ++g_pipelineStats.targetSwaps;
          } else {
            // Both outputs were written by the same draw. The former
            // resolve texture becomes the next spare. Leave the normal
            // preservation links in place until either side is consumed.
            if (mirrored == dest && g_focusSpare && dest->halfScale == 2 &&
                nx::FocusHistory::eligible(area, flags, dest->format == RenderFormat::R8G8B8A8_UNORM)) {
              owner->swap(g_focusSpare);
              target = owner->get();
              target->mirrored = true;
              if (nx::perfEnabled) ++g_pipelineStats.focusMirrors;
#ifdef NG2_NX_SMOKE
              if (nx::CompareNative()) {
                static uint64_t checks;
                nx::Compared("focus-mirror", checks, target != dest && g_focusSpare.get() != target &&
                    g_focusSpare.get() != dest && target->texture != dest->texture &&
                    target->layout == RenderTextureLayout::COLOR_WRITE &&
                    dest->layout == RenderTextureLayout::COLOR_WRITE &&
                    dest->width == target->width && dest->height == target->height &&
                    dest->format == target->format && !target->savedColor && !target->savedFor);
              }
#endif
            }
            target->savedColor = dest;
            dest->savedFor = target;
          }
#ifdef NG2_NX_SMOKE
          if (nx::CompareNative()) {
            static uint64_t checks;
            nx::Compared("resolve-exchange", checks, owner->get() == target && output.get() == dest &&
                         target != dest && target->texture != dest->texture &&
                         ((flags & 0x100) || (target->savedColor == dest && dest->savedFor == target)));
          }
#endif
        }
      }
      const bool copy = !savedDepth && !exchanged && x2 > x1 && y2 > y1;
#else
      const bool copy = x2 > x1 && y2 > y1;
#endif
      if (copy && (depth || target->float7e3 || dest->format != target->format)) {
        ResolveByDraw(*target, *dest, x1, y1, x2, y2, dx, dy, depth);
      } else if (copy) {
        if (target->samples != RenderSampleCount::COUNT_1) {
          Transition(*target, RenderTextureLayout::RESOLVE_SOURCE);
          Transition(*dest, RenderTextureLayout::RESOLVE_DEST);
          RenderRect rect(x1, y1, x2, y2);
          CommandList()->resolveTextureRegion(dest->texture.get(), dx, dy, target->texture.get(),
                                              &rect);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
          TrackCopy(*target, *dest);
#endif
        } else {
          Transition(*target, RenderTextureLayout::COPY_SOURCE);
          Transition(*dest, RenderTextureLayout::COPY_DEST);
          RenderBox box(x1, y1, x2, y2);
          CommandList()->copyTextureRegion(
              RenderTextureCopyLocation::Subresource(dest->texture.get()),
              RenderTextureCopyLocation::Subresource(target->texture.get()), dx, dy, 0, &box);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
          TrackCopy(*target, *dest);
#endif
        }
      }
      // Small destinations wholly written go back to guest memory too, for
      // the CPU (depth doesn't: its texture holds floats, not the 24_8 the
      // CPU would read).
      if (!depth && dx == 0 && dy == 0 && x2 - x1 == int32_t(dest->width) &&
          y2 - y1 == int32_t(dest->height)) {
        QueueResolveReadback(address, fetch, *dest);
      }
    }
  }

  // Optional clears after the copy: 0x100 render target, 0x200 depth/stencil.
  if ((flags & 0x100) && target && !depth) {
    BindFramebuffer(target, nullptr);
    float rgba[4] = {};
    for (uint32_t i = 0; clearColor && i < 4; i++) {
      rgba[i] = guest::LoadFloat(clearColor + i * 4);
    }
    CommandList()->clearColor(0, RenderColor(rgba[0], rgba[1], rgba[2], rgba[3]));
  }
  if (flags & 0x200) {
    HostTexture* depthTarget =
        depth ? target : GetSurface(guest::Load32(device + guest::device::kDepthStencil), true);
    if (depthTarget) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
      depthTarget->stencilUsed = true;
#endif
      BindFramebuffer(nullptr, depthTarget);
      CommandList()->clearDepthStencil(true, true, clearZ, clearStencil & 0xFF);
    }
  }
}

// A pixel shader's normal-map sampler slots, from its constant table
// (D3DXSHADER_CONSTANTTABLE after a size word, at the container's +16;
// 20-byte constant infos, offsets from the table): samplers named
// NormalSampler or BumpSampler.
uint32_t NormalMapSlots(uint32_t container) {
  constexpr uint16_t kSamplerSet = 3;
  constexpr uint32_t kTableHeader = 28, kInfoSize = 20, kNameMax = 32;
  uint32_t offset = guest::Load32(container + 16);
  uint32_t size = offset ? guest::Load32(container + offset) : 0;  // (the table's, after it)
  if (!offset || offset > 0x10000 || size < kTableHeader || size > 0x10000) {
    return 0;
  }
  uint32_t table = container + offset + 4;
  uint32_t constants = guest::Load32(table + 12);
  uint32_t infos = guest::Load32(table + 16);
  if (constants > 256 || infos + uint64_t(constants) * kInfoSize > size) {
    return 0;
  }
  uint32_t slots = 0;
  for (uint32_t i = 0; i < constants; i++) {
    uint32_t info = table + infos + i * kInfoSize;
    uint32_t nameAt = guest::Load32(info);
    if (guest::Load16(info + 4) != kSamplerSet || nameAt >= size) {
      continue;
    }
    const char* chars = reinterpret_cast<const char*>(guest::Virtual(table + nameAt));
    std::string_view name(chars, strnlen(chars, std::min(kNameMax, size - nameAt)));
    uint32_t index = guest::Load16(info + 6);
    if ((name == "NormalSampler" || name == "BumpSampler") && index < 32) {
      slots |= 1u << index;
    }
  }
  return slots;
}

void RunCreateShader(uint32_t object, uint32_t container, bool pixel) {
  std::lock_guard lock(g_mutex);
  if (!g_device || !object || !container) {
    return;
  }
  uint32_t size = guest::Load32(container + 4) + guest::Load32(container + 8);
  uint64_t hash = XXH3_64bits(guest::Virtual(container), size);
  auto shader = std::make_unique<GuestShader>();
  shader->container = container;
  shader->entry = FindShaderCacheEntry(hash);
  if (!shader->entry) {
    REXLOG_WARN("video: {} shader {:016X} at {:#x} is not in the shader cache",
                pixel ? "pixel" : "vertex", hash, container);
  }
  if (pixel) {
    uint32_t header = container + guest::Load32(container + 24);
    shader->colorOutputs = guest::Load32(header + 28) & 0xF;
    shader->normalMapSlots = NormalMapSlots(container);
  } else {
    // Declared vertex elements (address, usage, usage index) in container order.
    uint32_t header = container + guest::Load32(container + 24);
    uint32_t base = guest::Load32(header + 24);
    uint32_t count = guest::Load32(header + 28);
    for (uint32_t i = 0; i < count && i < 16; i++) {
      uint32_t element = guest::Load32(header + 36 + (base + i) * 4);
      shader->elements.emplace_back(uint8_t((element >> 12) & 0xF), uint8_t((element >> 16) & 0xF));
    }
  }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  if (shader->entry) {
    for (uint32_t k = 0; k < nx::GeometryVertex::count; ++k) {
      const auto& program = g_ng2Geometry[k];
      if (!program.skinned && program.vertex == shader->entry->hash && nx::StaticBounds::supported(program.vertex))
        shader->scenery = &program;
      if (program.skinned && program.vertex == shader->entry->hash) {
        shader->skin = &program;
        break;
      }
    }
  }
#endif
  auto& registered = g_guestShaders[object];
  registered = std::move(shader);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  g_shaderBindings.remember(object, registered.get());
#endif
}

void RunDraw(uint32_t device, uint32_t primitive, uint32_t startVertex, uint32_t count,
            bool indexed, uint32_t startIndex) {
  std::lock_guard lock(g_mutex);
  if (!g_device) {
    return;
  }
  FlushPendingDraw();
  Draw(device, primitive, startVertex, count, indexed, startIndex);
}

void RunBeginVertices(uint32_t device, uint32_t primitive, uint32_t vertexCount, uint32_t stride,
                     uint32_t vertexData) {
  std::lock_guard lock(g_mutex);
  if (!g_device || !vertexData) {
    return;
  }
  FlushPendingDraw();
  InlineData data;
  data.vertexAddress = vertexData;
  data.vertexBytes = vertexCount * stride;
  data.stride = stride;
  Draw(device, primitive, 0, vertexCount, false, 0, &data);
}

void RunBeginIndexedVertices(uint32_t device, uint32_t primitive, uint32_t baseVertex,
                            uint32_t vertexCount, uint32_t indexCount, bool wideIndices,
                            uint32_t stride, uint32_t indexData, uint32_t vertexData) {
  std::lock_guard lock(g_mutex);
  if (!g_device || !vertexData || !indexData) {
    return;
  }
  FlushPendingDraw();
  InlineData data;
  data.vertexAddress = vertexData;
  data.vertexBytes = vertexCount * stride;
  data.stride = stride;
  data.indexAddress = indexData;
  data.indexCount = indexCount;
  data.quadList = xenos::PrimitiveType(primitive) == xenos::PrimitiveType::kQuadList;
  data.wideIndices = wideIndices;
  Draw(device, primitive, baseVertex, indexCount, true, 0, &data);
}

// The display's gamma table, as D3D's SetGammaRamp leaves it at dev+0x3A8C:
// 256 16-bit entries for red, then green, then blue (DC_LUT_SEQ_COLOR, low
// 6 bits zero), already adjusted for the display gamma the kernel reports
// (VdGetCurrentDisplayGamma, BT.709). The console applies it on scan-out, as
// Xenia's presenter does; even an identity game ramp darkens the picture.
// Switch stores adjacent values in RG16, one row per channel.
void UpdateGammaTable(uint32_t device) {
  // With a 10-bit front buffer (D3DFORMAT 0x28280136 at dev+0x3518) D3D keeps
  // the same bytes as 128 PWL {base, delta} pairs instead: not handled yet.
  if (guest::Load32(device + 0x3518) == 0x28280136) {
    if (g_gammaTable) {
      g_garbage[g_frame].push_back(std::move(g_gammaTable));  // a frame may still read it
    }
    return;
  }
  uint16_t table[3][256];
  bool any = false;
  for (uint32_t c = 0; c < 3; c++) {
    for (uint32_t i = 0; i < 256; i++) {
      table[c][i] = guest::Load16(device + 0x3A8C + (c * 256 + i) * 2);
      any |= table[c][i] != 0;
    }
  }
  if (!any) {
    return;  // not set up yet: present unchanged
  }
  uint64_t hash = XXH3_64bits(table, sizeof(table));
  if (g_gammaTable && hash == g_gammaTableHash) {
    return;
  }
  g_gammaTableHash = hash;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  constexpr auto format = RenderFormat::R16G16_UNORM;
  constexpr uint32_t height = 3, bytes = 4;
#else
  constexpr auto format = RenderFormat::R16G16B16A16_UNORM;
  constexpr uint32_t height = 1, bytes = 8;
#endif
  if (!g_gammaTable) {
    g_gammaTable = std::make_unique<HostTexture>();
    g_gammaTable->width = 256;
    g_gammaTable->height = height;
    g_gammaTable->format = format;
    g_gammaTable->texture = g_device->createTexture(RenderTextureDesc::Texture2D(256, height, 1, format));
    if (!g_gammaTable->texture) {
      g_gammaTable.reset();  // (none: the picture without its gamma)
      return;
    }
    SetDescriptor(*g_gammaTable);
  }
  Upload upload = AllocateCopySource(256 * height * bytes, 16);
  auto* texels = reinterpret_cast<uint16_t*>(upload.data);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  nx::packGammaPairs(table, texels);
#else
  for (uint32_t i = 0; i < 256; i++) {
    // 10-bit values in the high bits: 1023 << 6 must read as 1.0.
    for (uint32_t c = 0; c < 3; c++) {
      texels[i * 4 + c] = uint16_t(table[c][i] | (table[c][i] >> 10));
    }
    texels[i * 4 + 3] = 0xFFFF;
  }
#endif
  Transition(*g_gammaTable, RenderTextureLayout::COPY_DEST);
  CommandList()->copyTextureRegion(
      RenderTextureCopyLocation::Subresource(g_gammaTable->texture.get()),
      RenderTextureCopyLocation::PlacedFootprint(upload.buffer, format, 256, height, 1, 256, upload.offset));
  Transition(*g_gammaTable, RenderTextureLayout::SHADER_READ);
}

// A new render_scale or antialiasing, between frames: the render targets are
// made again at the new size and sample count (their contents start over).
void ApplyRenderScale() {
  uint32_t scale = RenderScaleHalves();
  uint32_t samples = AntialiasingSetting();
  uint32_t finalScale = FinalScaleFor(scale);
  if (scale == g_resolutionScale && samples == g_antialiasing && finalScale == g_finalScale) {
    return;
  }
  if (scale == g_resolutionScale && samples == g_antialiasing) {
    // Only the final picture's (the window crossed a size): its targets alone.
    WaitForGPU();
    for (auto it = g_surfaces.begin(); it != g_surfaces.end();) {
      if (!FinalTarget(it->first.width, it->first.height)) {
        ++it;
        continue;
      }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
      RestoreSurface(*it->second, true);
      RetainSavedDepth(it->second);
#endif
      const HostTexture* texture = it->second.get();
      if (auto temp = g_resolveTemps.find(texture); temp != g_resolveTemps.end()) {
        g_descriptors.Free(temp->second->descriptor);
        g_resolveTemps.erase(temp);
      }
      ForgetTexture(texture);
      g_descriptors.Free(it->second->descriptor);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
      g_surfaceBindings.invalidate();
#endif
      it = g_surfaces.erase(it);
    }
    g_finalScale = finalScale;
    REXLOG_INFO("video: final picture at {}", ScaleOf(finalScale));
    return;
  }
  WaitForGPU();
  for (auto& [key, texture] : g_surfaces) {
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    RestoreSurface(*texture, true);
    RetainSavedDepth(texture);
#endif
    g_descriptors.Free(texture->descriptor);
  }
  for (auto& [source, texture] : g_resolveTemps) {
    g_descriptors.Free(texture->descriptor);
  }
  g_framebuffers.clear();
  g_boundFramebuffer = nullptr;
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  g_surfaceBindings.invalidate();
#endif
  g_surfaces.clear();
  g_resolveTemps.clear();
  // Resolved textures stay (guest memory never got their pixels); each is
  // made again at the new scale by its next resolve (GetResolveDestination).
  g_resolutionScale = scale;
  g_antialiasing = samples;
  g_finalScale = finalScale;
  REXLOG_INFO("video: render scale {}, antialiasing {}, final picture at {}", ScaleOf(scale), samples,
              ScaleOf(finalScale));
}

void RunSwap(uint32_t device, uint32_t frontBuffer, bool isFirstPass, bool advanceLogicFrame,
             bool fromWorker, bool keepAlive) {
  std::lock_guard lock(g_mutex);
  if (!g_device) {
    if (fromWorker) {
      std::lock_guard tlock(g_vfrTelemetryMutex);
      if (g_vfrTel.drawWorkerPendingSwaps > 0) {
        g_vfrTel.drawWorkerPendingSwaps--;
      }
    }
    return;
  }
  FlushPendingDraw();
  BeginFrame();
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  PublishPipelineKeys();
  if (!keepAlive) {
    const auto queued = g_prepare.readyBytes;
    const auto vertices = g_vertexPrep.bytes;
    if (fromWorker) PrepareStageVertices();
    PrepareStageTextures();
    if (fromWorker) {
      const auto streamed = g_stream.readyBytes;
      if (g_streamStart) PrepareStageTextures(TextureWork::Streaming);
      if (g_prepare.readyBytes == queued && g_vertexPrep.bytes == vertices &&
          g_stream.readyBytes == streamed &&
          (g_packLoad || (nx::TextureLoad() & 1u)))
        PrepareStageTextures(TextureWork::Packs);
    }
  }
#endif
  UpdateGammaTable(device);
  HostTexture* front = nullptr;
  if (frontBuffer) {
    auto fetch = ReadTextureFetch(frontBuffer);
    uint32_t address = PhysicalAddress(uint32_t(fetch.base_address) << 12);
    if (auto it = g_resolvedTextures.find(ResolvedKey(address, fetch));
        it != g_resolvedTextures.end()) {
      front = it->second.get();
    } else if (auto last = g_lastResolve.find(address); last != g_lastResolve.end()) {
      front = last->second;
    }
    static bool logged = false;
    if (!logged) {
      logged = true;
      REXLOG_INFO("video: front buffer {:#x} {}", uint32_t(fetch.base_address) << 12,
                  front ? "found" : "not resolved");
    }
  }
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
  RequireDepthOutput(front);
#endif
  Present(front, isFirstPass, advanceLogicFrame, fromWorker, keepAlive);
  ApplyRenderScale();
  ReportProfile();
}



static auto* const kFlushPendingDraw = &FlushPendingDraw;
static auto* const kRunUiImagesUnder = &RunUiImagesUnder;
static auto* const kConfiguredPresentMode = &ConfiguredPresentMode;
static auto* const kVfrWantsMailbox = &VfrWantsMailbox;
namespace detail {
void FlushPendingDraw() { kFlushPendingDraw(); }
void RunUiImagesUnder(uint32_t device) { kRunUiImagesUnder(device); }
int32_t ConfiguredPresentMode() { return kConfiguredPresentMode(); }
bool VfrWantsMailbox(int32_t configuredMode) { return kVfrWantsMailbox(configuredMode); }
void RunClear(uint32_t device, uint32_t rectCount, const int32_t (*rects)[4], uint32_t flags,
              uint32_t color, float z, uint32_t stencil) {
  ng2::video::RunClear(device, rectCount, rects, flags, color, z, stencil);
}
void RunResolve(uint32_t device, uint32_t flags, uint32_t sourceRect, uint32_t destTexture,
                uint32_t destPoint, uint32_t clearColor, float clearZ, uint32_t clearStencil) {
  ng2::video::RunResolve(device, flags, sourceRect, destTexture, destPoint, clearColor, clearZ,
                         clearStencil);
}
void RunCreateShader(uint32_t object, uint32_t container, bool pixel) {
  ng2::video::RunCreateShader(object, container, pixel);
}
void RunDraw(uint32_t device, uint32_t primitive, uint32_t startVertex, uint32_t count,
             bool indexed, uint32_t startIndex) {
  ng2::video::RunDraw(device, primitive, startVertex, count, indexed, startIndex);
}
void RunBeginVertices(uint32_t device, uint32_t primitive, uint32_t vertexCount, uint32_t stride,
                      uint32_t vertexData) {
  ng2::video::RunBeginVertices(device, primitive, vertexCount, stride, vertexData);
}
void RunBeginIndexedVertices(uint32_t device, uint32_t primitive, uint32_t baseVertex,
                             uint32_t vertexCount, uint32_t indexCount, bool wideIndices,
                             uint32_t stride, uint32_t indexData, uint32_t vertexData) {
  ng2::video::RunBeginIndexedVertices(device, primitive, baseVertex, vertexCount, indexCount,
                                      wideIndices, stride, indexData, vertexData);
}
void RunSwap(uint32_t device, uint32_t frontBuffer, bool isFirstPass, bool advanceLogicFrame,
             bool fromWorker, bool keepAlive) {
  ng2::video::RunSwap(device, frontBuffer, isFirstPass, advanceLogicFrame, fromWorker, keepAlive);
}
}  // namespace detail

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
void OnIndexWrite(uint32_t address) {
  nx::AssetPages::written(guest::Virtual(0), PhysicalAddress(address), 1);
}

void OnIndexRelocated(uint32_t object, uint32_t load) {
  if (!nx::NativeEnabled()) return;
  const auto address = PhysicalAddress(guest::Load32(object + 24));
  const auto bytes = guest::Load32(object + 28);
  const auto shape = nx::AssetPages::indexShape(bytes);
  if (load & 1u) g_assetPages.relocated(load, address, shape);
  else g_assetPages.streamed(guest::Virtual(0), load, address, bytes, shape);
}

void OnVertexRelocated(uint32_t object, uint32_t allocation, uint32_t load) {
  const uint32_t raw = guest::Load32(object + 24);
  if ((raw & 3) != 3 || !nx::NativeEnabled()) return;
  const uint32_t size = guest::Load32(object + 28);
  const auto address = PhysicalAddress(raw & ~3u);
  const auto bytes = size & 0x03fffffcu;
  const bool packed = (size & 0xfc000003u) == 0x10000002u;
  if (!(load & 1u)) {
    g_assetPages.streamed(guest::Virtual(0), load, address, bytes, packed ? bytes : 0);
    if (!load || !nx::StreamingTextures()) return;
  }
  std::unique_lock guard(g_loadMutex, std::defer_lock);
  if (load & 1u) guard.lock();
  else if (!guard.try_lock()) return;
  if (nx::TextureLoad() != load) return;
  if (packed && (load & 1u)) g_assetPages.relocated(load, address, bytes);
  if (g_vertexLoad != load) {
    g_vertexLoad = load;
    g_vertexPack = {};
    g_vertexHints.clear();
    g_liveVertexHints.store(false, std::memory_order_relaxed);
  }
  g_vertexPack.add(object, allocation, address, size, [](auto s) {
    if (g_vertexHints.size() < nx::VertexPack::capacity) g_vertexHints.push_back(s);
  });
  if (!(load & 1u) && !g_vertexHints.empty()) g_liveVertexHints.store(true, std::memory_order_relaxed);
}

void OnTextureRelocated(uint32_t object) {
  thread_local nx::TextureSchedule<StageFetch> schedule;
  auto queueTexture = [](StageFetch f, nx::TexturePhase phase) {
    if (f.dimension != xenos::DataDimension::k2DOrStacked || f.stacked ||
        uint32_t(f.format) < 18 || uint32_t(f.format) > 20 ||
        f.size_2d.width >= 4096 || f.size_2d.height >= 4096) return;
    f.base_address = PhysicalAddress(uint32_t(f.base_address) << 12) >> 12;
    f.mip_address = PhysicalAddress(uint32_t(f.mip_address) << 12) >> 12;
    // A room hint may be dropped. Never make the game wait behind
    // speculative work. Keep the original loading-screen ordering.
    std::unique_lock guard(g_loadMutex, std::defer_lock);
    if (nx::PreparingChapter() || nx::PreparingMission()) guard.lock();
    else if (!guard.try_lock()) return;
    if (!nx::PreparingChapter() && !nx::PreparingMission()) {
      if (nx::StreamingTextures() && nx::NativeEnabled() && g_streamQueue.size() < nx::StreamBudget::capacity) {
        g_streamQueue.push_back({f, false});
        g_streamLast.store(nx::DisplayedFrames(), std::memory_order_relaxed);
        g_streamWork.store(true, std::memory_order_relaxed);
      }
      return;
    }
    const bool enemy = phase == nx::TexturePhase::MissionEnemy;
    auto& queue = (phase == nx::TexturePhase::Opening || enemy) ? g_incoming :
                  phase == nx::TexturePhase::Exterior ? g_exterior :
                  phase == nx::TexturePhase::Late ? g_lateTextures : g_interior;
    if (queue.size() < 1024) queue.push_back({f, enemy});
  };
  const auto fetch = ReadTextureFetch(object);
  // Save descriptor values only. A pack need not be in any chapter's
  // loading profile to benefit when the first HUD appears.
  const auto load = nx::TextureLoad();
  const auto address = PhysicalAddress(uint32_t(fetch.base_address) << 12);
  const auto shape = fetch.dimension == xenos::DataDimension::k2DOrStacked && !fetch.stacked
      ? nx::AssetPages::blockShape(uint32_t(fetch.format), fetch.size_2d.width, fetch.size_2d.height) : 0;
  if (!(load & 1u)) {
    if (fetch.mip_address)
      nx::AssetPages::written(guest::Virtual(0), PhysicalAddress(uint32_t(fetch.mip_address) << 12), 1);
    g_assetPages.streamed(guest::Virtual(0), load, address, 1, shape);
  } else if (shape) {
    g_assetPages.relocated(load, address, shape);
  }
  if ((load & 1u) && nx::NativeEnabled()) {
    static thread_local nx::TexturePackProbe<StageFetch> probe;
    const auto format = uint32_t(fetch.format);
    const bool bc = shape && format >= 18 && format <= 20 &&
                    fetch.size_2d.width < 4096 && fetch.size_2d.height < 4096;
    probe.observe(load, fetch, bc, [&](const auto& images, unsigned n) {
      std::unique_lock lock(g_loadMutex, std::try_to_lock);
      if (!lock.owns_lock() || nx::TextureLoad() != load) return;
      if (g_queuedLoad != load) {
        g_packQueue.clear();
        g_queuedLoad = load;
      }
      if (g_packQueue.size() + n > nx::TexturePacks::pending) return;
      for (unsigned i = 0; i < n; ++i) {
        auto f = images[i];
        if (f.size_2d.width < 3 || f.size_2d.height < 3) continue;
        f.base_address = PhysicalAddress(uint32_t(f.base_address) << 12) >> 12;
        f.mip_address = PhysicalAddress(uint32_t(f.mip_address) << 12) >> 12;
        g_packQueue.push_back({f, false});
      }
    });
  }
  if ((load & 1u) && nx::NativeEnabled() && fetch.dimension == xenos::DataDimension::k2DOrStacked &&
      !fetch.stacked && nx::StreamBudget::candidate(uint32_t(fetch.format), fetch.size_2d.width+1,
                                                   fetch.size_2d.height+1)) {
    auto f = fetch;
    f.base_address = PhysicalAddress(uint32_t(f.base_address) << 12) >> 12;
    f.mip_address = PhysicalAddress(uint32_t(f.mip_address) << 12) >> 12;
    std::unique_lock lock(g_loadMutex, std::try_to_lock);
    if (lock.owns_lock() && nx::TextureLoad() == load) {
      if (g_hintLoad != (load & ~1u)) {
        g_loadHints.clear();
        g_hintLoad = load & ~1u;
      }
      if (g_loadHints.size() == nx::StreamBudget::capacity) g_loadHints.pop_back();
      g_loadHints.push_front({f, false, true});
      g_streamWork.store(true, std::memory_order_relaxed);
    }
  }
  if (nx::StreamingTextures() && !nx::PreparingChapter() && !nx::PreparingMission()) {
    queueTexture(fetch, nx::TexturePhase::Interior);
  } else if (nx::OpeningActive()) {
    // Later shots stream in new packs while the camera is moving. They
    // share the interior queue's one-texture-per-frame limit and byte cap.
    queueTexture(fetch, nx::TexturePhase::Interior);
  } else {
    schedule.Observe(object, fetch, queueTexture, nx::LoadingMission());
  }
}
#endif

void OnTextureUnlock(uint32_t address) {
  const uint32_t page = PhysicalAddress(address) >> 12;
  if (page < g_textureUnlockPage.size()) {
    g_textureUnlockPage[page].fetch_add(1, std::memory_order_release);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
    nx::AssetPages::written(guest::Virtual(0), page << 12, 1);
#endif
    g_textureUnlockSeq.fetch_add(1, std::memory_order_release);
  }
}

}  // namespace ng2::video

#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
#ifdef __SWITCH__
extern "C" bool RexGmTryCopyPages(uint8_t* dst, const uint8_t* src, size_t size);
#endif
namespace ng2::nx {
FrameChecks frameChecks;
constinit thread_local FrameChecks::Producer checkIssuer{};

static uint64_t UnlockGeneration() {
  return video::g_textureUnlockSeq.load(std::memory_order_acquire);
}

void QueueTextureCheck(FrameChecks::Producer& issuer, uint32_t base) {
  frameChecks.bind(issuer, base, TextureLoad(), UnlockGeneration, NotifyChecks);
}

void BindStream(uint32_t address, uint32_t bytes) {
  frameChecks.bindStream(checkIssuer, address, bytes, TextureLoad(), UnlockGeneration, NotifyChecks);
}

// No guest pointer outlives a page copy. Access is optional. If a mapping
// is busy, the swap starts, or the bytes changed, replay reads them itself.
static bool ServiceCheck(bool texturesOnly) {
  static std::array<uint8_t, FrameChecks::limit> scratch;
  return frameChecks.help([](const FrameChecks::Job& job, const auto& valid) {
    const auto& tex = job.hint.tex;
    if (UnlockGeneration() != job.unlock || job.hint.load != TextureLoad()) return false;
    auto readHash = [&](uint32_t base, uint32_t bytes, uint64_t& hash) {
      const uint32_t size = bytes;
      uint32_t out = 0;
      XXH3_state_t stream;
      if (tex.stream) XXH3_64bits_reset(&stream);
      while (bytes) {
        if (!valid()) return false;
        // A late texture can take the scratch buffer between stream
        // blocks. Its own job never enters this branch. The partial
        // digest is local and retains no pointer into the scratch area.
        if (tex.stream && frameChecks.textureQueued()) {
          ServiceCheck(true);
          if (!valid()) return false;
        }
        const auto n = std::min(bytes, 16384u);
        // Backing is checked and copied in whole pages. A vertex fetch
        // usually ends mid-page. Never include the padding in its hash.
        const auto pages = (n + 4095u) & ~4095u;
#ifdef __SWITCH__
        if (!RexGmTryCopyPages(scratch.data() + out, guest::Physical(base), pages)) return false;
#else
        if (!CopyTexturePages(scratch.data() + out, base, pages)) return false;
#endif
        bytes -= n;
        if (tex.stream) {
          if (!valid()) return false;
          XXH3_64bits_update(&stream, scratch.data(), n);
        } else {
          out += n;
        }
        base += n;
      }
      if (!valid()) return false;
      hash = tex.stream ? XXH3_64bits_digest(&stream) : XXH3_64bits(scratch.data(), size);
      return true;
    };
    return tex.matches(readHash) &&
           UnlockGeneration() == job.unlock && TextureLoad() == job.hint.load;
  }, texturesOnly, perfEnabled);
}
bool HelpCheck() { return ServiceCheck(false); }
}  // namespace ng2::nx
#endif

void ng2::video::SetUiImagePixels(uint32_t key, uint32_t width, uint32_t height, std::vector<uint8_t> rgba) {
  std::lock_guard lock(g_uiImagesMutex);
  if (!width || !height || rgba.size() < size_t(width) * height * 4) {
    g_uiImageTextures.try_emplace(key);  // (none: known, drawn as nothing)
    return;
  }
  UiImageTexture& made = g_uiImageTextures[key];
  if (made.width) {
    return;  // (given once)
  }
  made.width = width, made.height = height, made.rgba = std::move(rgba);
}

bool ng2::video::HasUiImage(uint32_t key) {
  std::lock_guard lock(g_uiImagesMutex);
  return g_uiImageTextures.count(key) != 0;
}

void ng2::video::SetUiImages(std::vector<UiImage> images) {
  std::lock_guard lock(g_uiImagesMutex);
  g_uiImages = std::move(images);
  g_uiImagesFrame = g_uiPresents.load(std::memory_order_relaxed);
}
