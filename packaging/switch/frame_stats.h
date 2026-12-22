#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>

namespace ng2::nx {

enum class Scene { Other, Menu, Cutscene, Gameplay, Mixed };

struct FrameReport {
  Scene scene;
  uint32_t frames = 0, repeats = 0, failures = 0, over25 = 0, over50 = 0;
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
                                    int64_t acquireNs, int64_t presentNs) {
    if (startNs_ < 0) {
      startNs_ = nowNs;
      startTicks_ = ticks;
      window_.scene = scene;
      if (success && !keepAlive) lastFrameNs_ = nowNs;
      return std::nullopt;
    }
    if (window_.scene != scene) window_.scene = Scene::Mixed;
    if (!success) {
      ++window_.failures;
    } else if (keepAlive) {
      ++window_.repeats;
    } else {
      ++window_.frames;
      window_.acquireMs += acquireNs / 1e6;
      window_.presentMs += presentNs / 1e6;
      if (lastFrameNs_ >= 0) {
        const int64_t delta = nowNs - lastFrameNs_;
        gaps_[count_++] = delta;
        window_.meanMs += delta / 1e6;
        window_.over25 += delta >= 25'000'000;
        window_.over50 += delta >= 50'000'000;
      }
      lastFrameNs_ = nowNs;
    }
    const int64_t elapsed = nowNs - startNs_;
    if (elapsed < 1'000'000'000 && count_ < gaps_.size()) return std::nullopt;

    auto result = window_;
    result.windowMs = elapsed / 1e6;
    result.fps = result.frames * 1e9 / elapsed;
    result.logicHz = (ticks - startTicks_) * 1e9 / elapsed;
    if (result.frames) {
      result.acquireMs /= result.frames;
      result.presentMs /= result.frames;
    }
    if (count_) {
      std::sort(gaps_.begin(), gaps_.begin() + count_);
      result.meanMs /= count_;
      result.p95Ms = gaps_[(95 * count_ - 1) / 100] / 1e6;
      result.maxMs = gaps_[count_ - 1] / 1e6;
    }
    window_ = FrameReport{scene};
    count_ = 0;
    startNs_ = nowNs;
    startTicks_ = ticks;
    return result;
  }

 private:
  int64_t startNs_ = -1, lastFrameNs_ = -1;
  uint64_t startTicks_ = 0;
  FrameReport window_{Scene::Other};
  std::array<int64_t, 128> gaps_{};
  uint32_t count_ = 0;
};
}  // namespace ng2::nx
