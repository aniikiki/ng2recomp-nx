#pragma once

#include <array>
#include <cstdint>
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace ng2::nx {
// TU3 expands a mesh by offsetting every non-restart index by c200.x
// for each successive transform. A hardware instance begins a new strip,
// so the separator between copies is implicit. Preserve internal restarts.
struct InstanceStrip {
  // At least two copies fit into count + 1 words, including the
  // separator. Capture exactly the values whose range was verified.
  using Template = std::array<uint16_t, 32768>;
  uint32_t indices = 0;
  uint32_t instances = 1;

  static uint32_t load(const uint8_t* p) {
    return (uint32_t(p[0]) << 8) | p[1];
  }

  static InstanceStrip detect(const uint8_t* data, uint32_t count, float vertices,
                              uint32_t vertexBytes, uint32_t matrixBytes,
                              Template* captured = nullptr) {
    if (count < 7 || count > 65535 || !(vertices >= 1 && vertices <= 32767)) return {};
    const auto step = uint32_t(vertices);
    if (vertices != float(step) || vertexBytes < step * 20) return {};
    constexpr uint32_t restart = 0xffff;
    uint32_t pitch = 0;
    for (; pitch < count; ++pitch) {
      const auto v = load(data + 2 * pitch);
      if (v != restart && v >= step) break;
      if (pitch >= (count + 1) / 2) return {};
      if (captured) (*captured)[pitch] = uint16_t(v);
    }
    if (pitch < 4 || pitch == count || load(data + 2 * pitch - 2) != restart ||
        (count + 1) % pitch) return {};
    const uint32_t instances = (count + 1) / pitch;
    // All local indices are below step. This bound makes it impossible
    // for any valid shifted index to wrap or collide with a restart.
    if (instances * step > restart || matrixBytes < instances * 48) return {};

    // Compare every consecutive pair of copies, including inner restarts.
    // A partial match, even at the very last index, keeps the generic draw.
    const uint8_t* next = data + 2 * pitch;
    const uint32_t n = count - pitch;
    uint32_t i = 0;
#if defined(__aarch64__) && defined(__ARM_NEON)
    const auto shift = vdupq_n_u16(step);
    const auto stop = vdupq_n_u16(restart);
    auto diff = vdupq_n_u16(0);
    for (; i + 8 <= n; i += 8) {
      const auto a = vreinterpretq_u16_u8(vrev16q_u8(vld1q_u8(data + 2 * i)));
      const auto b = vreinterpretq_u16_u8(vrev16q_u8(vld1q_u8(next + 2 * i)));
      const auto expected = vorrq_u16(vaddq_u16(a, shift), vceqq_u16(a, stop));
      diff = vorrq_u16(diff, veorq_u16(b, expected));
    }
    if (vmaxvq_u16(diff)) return {};
#endif
    for (; i < n; ++i) {
      const auto a = load(data + 2 * i);
      if (load(next + 2 * i) != (a == restart ? restart : a + step)) return {};
    }
    return {pitch - 1, instances};
  }
};
}  // namespace ng2::nx
