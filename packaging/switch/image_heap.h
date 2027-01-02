#pragma once

#include <cstdint>

namespace ng2::nx::ImageHeap {
constexpr uint32_t chunk = 64u << 20;
// Leave a contiguous range for the buffer pool, shader code, targets and
// transient blocks. A missing arena reports UINT64_MAX, not available space.
constexpr uint32_t reserve = (512u + 16u + 3u * 32u + 128u) << 20;

constexpr bool fits(uint64_t available, uint32_t bytes, uint32_t tail) {
    return available != UINT64_MAX && available >= uint64_t(bytes) + tail;
}

template<class MakeBlock>
auto allocate(uint32_t& bytes, bool first, bool render, uint64_t available, MakeBlock make) {
    if (first && !render && bytes == chunk && fits(available, 2 * chunk, reserve)) {
        // Another allocation can change the largest range before arenaTake
        // acquires its lock. Only commit the larger size on success.
        if (auto block = make(2 * chunk, reserve)) {
            bytes = 2 * chunk;
            return block;
        }
    }
    return make(bytes, 0u);
}
}
