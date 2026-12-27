#pragma once

#include <cstdint>

namespace ng2::nx {
inline constexpr int64_t frameBudgetNs = 1'000'000'000 / 60;
// Set once in OnConfigurePaths, before starting the guest or renderer.
// No file polling, locks or cvar queries in the draw hooks.
inline bool perfEnabled = false;
// Set on TU3's render thread, then consumed by the same thread at Swap.
// An unobserved decision (e.g. a different producer) is not a full scene.
enum class Tu3Scene : uint32_t { Unknown, Full, Restored, Reused };
inline thread_local Tu3Scene pendingScene = Tu3Scene::Unknown;
struct FrameDetails;
// Only appended to swap records when perf.flag was present at startup.
// The scene belongs to the game submitting the swap. Reading it again after
// the command queue drained can tag the frame with the following scene.
struct SwapSample {
  int64_t queuedNs, producerNs, logicNs;
  uint64_t attempt, tick;
  uint32_t sceneEvent, scenario, pressed, threaded;
  Tu3Scene tu3Scene;
};
enum class CpuRole { Logic, Producer, Worker, Render };
int64_t SampleCpu(CpuRole role);
void LogCalibration();
void CollectSample(const FrameDetails& frame, int64_t nowNs, int64_t acquireNs, int64_t presentNs,
                   uint64_t displayed);
void LogSamples(uint64_t sequence, uint64_t endFrame, uint32_t count);
SwapSample CaptureSwap(int64_t queuedNs, bool threaded);
// Accessed by the worker only, or by the inline renderer when it is disabled.
inline SwapSample workerSwap{};
struct SwapProgress {
  int64_t replay{}, finishBegin{}, finishEnd{}, release{};
};
inline SwapProgress workerProgress{};  // replay thread only
void ObserveLogicFrame();
void ObserveJobPost();
int64_t StartPlacementBatch();
void FinishPlacementBatch(int64_t start, uint32_t count);
void ObserveFrameReady();
bool ReuseRenderRing(uint32_t lr, uint32_t address, uint32_t size, uint32_t prot);
void NoteDisplayedFrame();
uint64_t DisplayedFrames();
bool OpeningActive();
bool PreparingChapter();
bool PreparingMission();
bool CopyTexturePages(uint8_t* dst, uint32_t offset, uint32_t bytes);
#ifdef __SWITCH__
void ConfigureAppCores();
const uint8_t* AtlasPage(uint32_t offset);
#endif
const uint8_t* ResolveReadAlias(uint8_t* source, uint32_t size);
const uint8_t* ResolveSampleAlias(uint8_t* source, uint32_t size);
void ObserveSampledResolve(uint32_t aliasBytes);
const uint8_t* LateReadAlias(uint8_t* source, uint32_t size);
void ObserveFrame(bool hud, bool menu, bool cutscene, uint16_t event, uint32_t pressed);
void ObservePresent(int64_t nowNs, bool success, bool keepAlive,
                    int64_t acquireNs, int64_t presentNs, const FrameDetails& details);
}
