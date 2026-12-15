// ng2 - Ninja Gaiden II static recompilation
//
// Kernel wait profiler (NG2_PROFILE=1), split from src/gpu/video.cpp.

#pragma once

#include <cstdint>

namespace ng2::video::kernel_waits {

void ObserveLock(uint32_t holderHandle, uint32_t holderLr, uint32_t cs, int64_t ns);
void Observe(const char* name, uint32_t lr, uint32_t handle, int64_t ns);
void Report();

}  // namespace ng2::video::kernel_waits
