#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include "diagnostics.h"

namespace ng2::nx {

enum class Scene { Other, Menu, Cutscene, Gameplay, Mixed };

// The TU3 charge counter is authoritative even if essence supplies a
// level immediately. A clear can also be an interrupt or a cancellation.
struct ChargeEvents {
  uint64_t tick = 0;
  uint16_t area = 0, level = 0, count = 0;
  uint8_t slot = 0;

  const char* observe(uint64_t now, uint16_t stage, uint8_t index,
                      uint16_t current, uint16_t held, uint16_t first, uint16_t second) {
    if (index >= 4 || current > 2 || !first || second <= first || second == 0xffff) {
      *this = {};
      return nullptr;
    }
    const bool continuous = tick && now >= tick && now - tick <= 1 && stage == area && index == slot;
    const char* edge = nullptr;
    if (held) {
      if (!continuous || !count) edge = "charge_begin";
      else if (current != level) edge = "charge_level";
    } else if (continuous && count) {
      edge = "charge_end";
    }
    *this = {now, stage, current, held, index};
    return edge;
  }
};

// TU3's pad edges are post-rebind. A sequence is evidence of intent
// only. Observe the landing separately, relative to the launch height.
struct CombatEvents {
  struct Edge { uint64_t tick; uint32_t button; float y; };
  struct Result {
    unsigned spend = 0;
    bool candidate = false, fall = false;
    uint64_t finish = 0;
    float peak = 0, previousY = 0;
  };
  Edge history[8]{};
  uint32_t head = 0;
  uint16_t stage = 0, limit = 0, energy = 0;
  uint64_t tick = 0, finish = 0;
  float launch = 0, peak = 0, y = 0;

  Result observe(uint64_t now, uint16_t area, uint16_t maxEnergy, uint16_t current,
                 uint32_t pressed, float height) {
    Result out{};
    if (!area || area == 0xffff || !(height > -100000 && height < 100000)) {
      *this = {};
      return out;
    }
    if (stage != area || now < tick || now - tick > 1) {
      *this = {};
      stage = area;
      y = height;
    }
    if (maxEnergy && maxEnergy <= 0x2000 && maxEnergy == limit && energy <= limit &&
        energy > current && (energy - current) % 200 == 0)
      out.spend = energy - current;
    limit = maxEnergy;
    energy = current;
    tick = now;
    if (uint32_t edge = pressed & 0xf0u) {
      history[head++ % 8] = {now, edge, height};
      if (edge == 0x80 && head >= 8) {
        constexpr uint32_t combo[] = {0x40,0x80,0x40,0x40,0x40,0x40,0x40,0x80};
        const auto& first = history[head % 8];
        bool match = now - first.tick <= 180;
        for (unsigned i = 0; i < 8; ++i)
          match &= history[(head+i) % 8].button == combo[i];
        if (match) {
          finish = now;
          launch = first.y;
          peak = height;
        }
      }
    }
    if (finish && now - finish > 150) finish = 0;
    out.previousY = y;
    out.fall = y - height >= 1.5f;
    if (finish) {
      peak = std::max(peak, height);
      if (peak - launch >= 2.5f && height <= launch + .5f && y > launch + .5f) {
        out.candidate = true;
        out.finish = finish;
        out.peak = peak;
        finish = 0;
      }
    }
    y = height;
    return out;
  }
};

// Host elapsed times. The draw scopes include sync, texture and pipeline work.
// Passed along the render queue with the swap that collected these counters.
struct FrameDetails {
  uint64_t drawNs = 0, syncNs = 0, textureNs = 0, pipelineNs = 0, resolveNs = 0;
  uint64_t waitNs = 0, submitWaitNs = 0, fenceNs = 0, prepNs = 0, prepBytes = 0;
  uint64_t createTextureNs = 0, createPipelineNs = 0, createShaderNs = 0, textureBytes = 0;
  uint32_t textures = 0, pipelines = 0, shaders = 0, draws = 0;
  int64_t queueNs = 0, submitNs = 0, paceNs = 0;
  SwapSample source{};
  int64_t workerNs = -1, renderNs = -1;
  uint32_t vertices = 0, signature = 0;
};

struct FrameReport {
  Scene scene;
  uint32_t frames = 0, repeats = 0, failures = 0, over25 = 0, over50 = 0;
  uint32_t intervals = 0, overBudget = 0;
  uint64_t sequence = 0, endFrame = 0, peakFrame = 0;
  int64_t peakNs = 0, peakAcquireNs = 0, peakPresentNs = 0;
  FrameDetails peak{};
  uint64_t peakTick = 0;
  Scene peakScene = Scene::Other;
  uint16_t peakEvent = 0;
  double windowMs = 0, fps = 0, logicHz = 0;
  double meanMs = 0, p95Ms = 0, maxMs = 0;
  double acquireMs = 0, presentMs = 0;
};

// One writer, on the presentation thread. Keep-alive submissions count as
// repeats and never shorten the interval between two real game frames.
class FrameStats {
 public:
  std::optional<FrameReport> Record(int64_t nowNs, uint64_t ticks, Scene scene,
                                    bool success, bool keepAlive,
                                    int64_t acquireNs, int64_t presentNs,
                                    const FrameDetails& details = {}, uint16_t event = 0) {
    if (startNs_ < 0) {
      startNs_ = nowNs;
      startTicks_ = ticks;
      window_.scene = scene;
      if (!success) ++window_.failures;
      else if (keepAlive) ++window_.repeats;
      else {
        lastFrameNs_ = nowNs;
        ++frame_;
      }
      return std::nullopt;
    }
    if (window_.scene != scene) window_.scene = Scene::Mixed;
    if (!success) {
      ++window_.failures;
    } else if (keepAlive) {
      ++window_.repeats;
    } else {
      ++window_.frames;
      ++frame_;
      window_.acquireMs += acquireNs / 1e6;
      window_.presentMs += presentNs / 1e6;
      if (lastFrameNs_ >= 0) {
        const int64_t delta = nowNs - lastFrameNs_;
        gaps_[count_++] = delta;
        // Compare integer nanoseconds before the display rounds to 0.01 ms.
        window_.overBudget += delta > frameBudgetNs;
        if (delta > window_.peakNs) {
          window_.peakNs = delta;
          window_.peakFrame = frame_;
          window_.peakAcquireNs = acquireNs;
          window_.peakPresentNs = presentNs;
          window_.peak = details;
          window_.peakTick = ticks;
          window_.peakScene = scene;
          window_.peakEvent = event;
        }
        window_.meanMs += delta / 1e6;
        window_.over25 += delta >= 25'000'000;
        window_.over50 += delta >= 50'000'000;
      }
      lastFrameNs_ = nowNs;
    }
    const int64_t elapsed = nowNs - startNs_;
    if (elapsed < 1'000'000'000 && count_ < gaps_.size()) return std::nullopt;

    auto result = window_;
    result.sequence = ++sequence_;
    result.endFrame = frame_;
    result.intervals = reported_ = count_;
    result.windowMs = elapsed / 1e6;
    result.fps = result.frames * 1e9 / elapsed;
    result.logicHz = (ticks - startTicks_) * 1e9 / elapsed;
    if (result.frames) {
      result.acquireMs /= result.frames;
      result.presentMs /= result.frames;
    }
    if (count_) {
      auto sorted = gaps_;
      std::sort(sorted.begin(), sorted.begin() + count_);
      result.meanMs /= count_;
      result.p95Ms = sorted[(95 * count_ - 1) / 100] / 1e6;
      result.maxMs = result.peakNs / 1e6;
    }
    window_ = FrameReport{scene};
    count_ = 0;
    startNs_ = nowNs;
    startTicks_ = ticks;
    return result;
  }

  // Chronological, valid until the next call to Record.
  std::span<const int64_t> Intervals() const { return {gaps_.data(), reported_}; }

 private:
  int64_t startNs_ = -1, lastFrameNs_ = -1;
  uint64_t startTicks_ = 0;
  uint64_t frame_ = 0, sequence_ = 0;
  FrameReport window_{Scene::Other};
  std::array<int64_t, 128> gaps_{};
  uint32_t count_ = 0, reported_ = 0;
};
}  // namespace ng2::nx
