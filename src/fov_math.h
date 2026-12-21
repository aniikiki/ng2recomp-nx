// ng2 - Ninja Gaiden II static recompilation
//
// Pure field-of-view calculation helpers (header-only, no rexglue dependency
// so asset-free unit tests can include it directly).

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace ng2::fov {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kDefaultFovDeg = 50.0f;  // NG2 base gameplay vertical FOV (0x83B28460).
constexpr int32_t kMinFovDeg = 30;
constexpr int32_t kMaxFovDeg = 100;
constexpr float kMinFovRad = 10.0f * kPi / 180.0f;
constexpr float kMaxFovRad = 120.0f * kPi / 180.0f;
constexpr float kMaxEffectiveFovRad = 135.0f * kPi / 180.0f;

// Scales the game's current vertical FOV (in radians) proportionally to the
// user's requested vertical FOV (in degrees). Proportional scaling preserves
// bow 1st-person zoom and dynamic FOV effects.
inline float ApplyUserFov(float gameFovRad, int32_t fovDegrees) {
  if (fovDegrees <= 0 || !std::isfinite(gameFovRad) || gameFovRad <= 0.0f) {
    return gameFovRad;
  }
  const int32_t clamped = std::clamp(fovDegrees, kMinFovDeg, kMaxFovDeg);
  const float scaled = gameFovRad * (float(clamped) / kDefaultFovDeg);
  return std::clamp(scaled, kMinFovRad, kMaxFovRad);
}

// Computes the effective vertical FOV (in radians) after applying the user FOV
// (skipped during cutscenes, as InCutscene() knows them: scripts that can be
// skipped) and narrow-aspect Vert+ scaling.
inline float ComputeEffectiveFov(float gameFovRad, float aspect, int32_t fovDegrees,
                                 bool inCutscene) {
  constexpr float kNative = 16.0f / 9.0f;
  if (!std::isfinite(gameFovRad) || gameFovRad <= 0.0f) {
    return gameFovRad;
  }
  float fov = inCutscene ? gameFovRad : ApplyUserFov(gameFovRad, fovDegrees);
  if (aspect > 0.0f && aspect < kNative && fov > 0.0f && fov < kPi) {
    fov = 2.0f * std::atan(std::tan(fov * 0.5f) * kNative / aspect);
  }
  if (fov != gameFovRad && fov > 0.0f) {
    fov = std::min(fov, kMaxEffectiveFovRad);
  }
  return fov;
}

}  // namespace ng2::fov
