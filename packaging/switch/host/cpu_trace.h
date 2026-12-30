#pragma once

#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <ctime>
#include <string>
#include "packaging/switch/diagnostics.h"

namespace ng2::nx {
// One buffered CSV per thread. CLOCK_THREAD_CPUTIME_ID excludes sleep,
// scheduling delays and time in the separate Lavapipe threads.
class CpuTrace {
  FILE* file_ = nullptr;
  uint64_t previous_ = 0;
  unsigned frame_ = 0;

 public:
  explicit CpuTrace(const char* name, const char* variable = "NG2_NX_TRACE_DIR") {
    const char* dir = std::getenv(variable);
    if (dir && *dir) file_ = std::fopen((std::string(dir) + "/" + name).c_str(), "w");
  }
  ~CpuTrace() { if (file_) std::fclose(file_); }
  unsigned frame() const { return frame_ + 1; }
  FILE* file() const { return file_; }
  static uint64_t ThreadNs() {
    timespec ts{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return ts.tv_sec * 1000000000ull + ts.tv_nsec;
  }
  void Swap(unsigned textures = 0, uint64_t bytes = 0, uint64_t textureNs = 0,
            unsigned pipelines = 0, uint64_t pipelineNs = 0) {
    if (!file_) return;
    const uint64_t now = ThreadNs();
    if (OpeningActive() && previous_) {
      std::fprintf(file_, "%u,%llu,%u,%llu,%llu,%u,%llu\n", ++frame_,
                   static_cast<unsigned long long>(now - previous_), textures,
                   static_cast<unsigned long long>(bytes), static_cast<unsigned long long>(textureNs),
                   pipelines, static_cast<unsigned long long>(pipelineNs));
      if (!(frame_ % 32)) std::fflush(file_);
    } else {
      if (frame_) std::fflush(file_);
      frame_ = 0;
    }
    previous_ = now;
  }
};
}  // namespace ng2::nx
