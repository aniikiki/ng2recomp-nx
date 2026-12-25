// ng2 - Ninja Gaiden II static recompilation
//
// Internal declarations shared between src/gpu/video.cpp and
// src/gpu/video_draw_worker.cpp.

#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#include <plume_render_interface.h>

#include "gpu/video.h"

namespace ng2::video::detail {

using namespace plume;

constexpr uint64_t GUEST_MEMORY_SIZE = 512ull << 20;

inline int64_t SteadyNs() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// Per-pass Vertex Fetch Slot 94 snapshots captured at OnSwap on the render
// thread before subsequent sub-frame passes overwrite 0x83C105D8[slot] in place.
struct BoneSpan {
  uint32_t address = 0;
  uint32_t size = 0;
};
struct ReplayBoneSpan {
  uint32_t address = 0;
  uint32_t size = 0;
  const uint8_t* data = nullptr;
};

extern std::recursive_mutex g_mutex;
extern std::unique_ptr<RenderSwapChain> g_swapChain;
extern const std::vector<ReplayBoneSpan>* g_swapBoneSpans;
extern uint64_t g_logicFrameCount;
extern std::mutex g_vfrTelemetryMutex;
extern VfrPresentTelemetry g_vfrTel;
extern thread_local int64_t t_workerPassWaitNs;
extern thread_local int64_t t_passPaceSleepNs;

void FlushPendingDraw();
void RunUiImagesUnder(uint32_t device);
void RunClear(uint32_t device, uint32_t rectCount, const int32_t (*rects)[4], uint32_t flags,
              uint32_t color, float z, uint32_t stencil);
void RunResolve(uint32_t device, uint32_t flags, uint32_t sourceRect, uint32_t destTexture,
                uint32_t destPoint, uint32_t clearColor, float clearZ, uint32_t clearStencil);
void RunCreateShader(uint32_t object, uint32_t container, bool pixel);
void RunDraw(uint32_t device, uint32_t primitive, uint32_t startVertex, uint32_t count,
             bool indexed, uint32_t startIndex);
void RunBeginVertices(uint32_t device, uint32_t primitive, uint32_t vertexCount, uint32_t stride,
                      uint32_t vertexData);
void RunBeginIndexedVertices(uint32_t device, uint32_t primitive, uint32_t baseVertex,
                             uint32_t vertexCount, uint32_t indexCount, bool wideIndices,
                             uint32_t stride, uint32_t indexData, uint32_t vertexData);
void RunSwap(uint32_t device, uint32_t frontBuffer, bool isFirstPass, bool advanceLogicFrame,
             bool fromWorker, bool keepAlive);
#if defined(__SWITCH__) || defined(NG2_NX_SMOKE)
void ReleaseSwapProducer();
#endif
int32_t ConfiguredPresentMode();
bool VfrWantsMailbox(int32_t configuredMode);

}  // namespace ng2::video::detail

namespace ng2::video {
void StopDrawWorker();
}  // namespace ng2::video
