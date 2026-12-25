#pragma once

#include <cstdint>
#ifdef NG2_NX_SMOKE
#include <bit>
#include <cstdlib>
#include <rex/logging.h>
#endif

namespace ng2::nx {
// The controls and comparison counters are absent from the Switch build.
#ifdef NG2_NX_SMOKE
inline bool NativeEnabled() {
  static const bool on = [] {
    const char* v = std::getenv("NG2_NX_NATIVE");
    return !v || *v != '0';
  }();
  return on;
}
inline bool CompareNative() {
  static const bool on = [] {
    const char* v = std::getenv("NG2_NX_VERIFY_STATIC");
    return v && *v == '1';
  }();
  return on;
}
inline void Compared(const char* name, uint64_t& count, bool same) {
  if (!same) {
    REXLOG_ERROR("NG2 NX native mismatch {} after {} comparisons", name, count);
    rex::FlushLogging();
    std::abort();
  }
  if (std::has_single_bit(++count))
    REXLOG_INFO("NG2 NX native verified {} count={}", name, count);
}
#else
constexpr bool NativeEnabled() { return true; }
constexpr bool CompareNative() { return false; }
#endif
}  // namespace ng2::nx
