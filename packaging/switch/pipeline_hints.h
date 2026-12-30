#pragma once

#include <cstdint>
#include <cstring>
#include <type_traits>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace ng2::nx {

// Only cache addresses in the single-owner pipeline map. A variant still
// needs to be selected on each draw, even with an identical pipeline key.
template <typename Key, typename Node>
class PipelineHints {
  static_assert(sizeof(Key) == 96 && std::is_trivially_copyable_v<Key>);
  struct alignas(64) Cell {
    Key key;
    Node* node;
  };
  // Retain another bit of the existing tag. The complete key must
  // still match, including blend, stencil and sample state.
  static constexpr uint32_t capacity = 256;
  Cell cells[capacity]{};
  int misses{};

  static bool equal(const Key& lhs, const Key& rhs) {
#if defined(__aarch64__)
    const auto* a = reinterpret_cast<const uint8_t*>(&lhs);
    const auto* b = reinterpret_cast<const uint8_t*>(&rhs);
    uint8x16_t p{}, q{}, r{};
    for (unsigned i = 0; i < sizeof(Key); i += 48) {
      p = vorrq_u8(p, veorq_u8(vld1q_u8(a + i), vld1q_u8(b + i)));
      q = vorrq_u8(q, veorq_u8(vld1q_u8(a + i + 16), vld1q_u8(b + i + 16)));
      r = vorrq_u8(r, veorq_u8(vld1q_u8(a + i + 32), vld1q_u8(b + i + 32)));
    }
    return vmaxvq_u32(vreinterpretq_u32_u8(vorrq_u8(p, vorrq_u8(q, r)))) == 0;
#else
    return std::memcmp(&lhs, &rhs, sizeof(Key)) == 0;
#endif
  }

 public:
  void clear() {
    for (auto& cell : cells) cell.node = nullptr;
    misses = 0;
  }

  template <typename Lookup>
  Node* get(const Key& key, Lookup lookup) {
    // High churn is cheaper on the hash-only path. Reprobe periodically.
    if (misses < 0) {
      ++misses;
      return lookup();
    }
    const uint32_t state = key.cull ^ (key.depthControl << 3) ^ key.blendControls[0] ^ (key.primitive << 4);
    const auto i = uint32_t(key.vertexShader ^ key.pixelShader) ^ ((state * 2654435761u) >> 23);
    auto& cell = cells[i & (capacity - 1)];
    if (cell.node && cell.key.vertexShader == key.vertexShader && equal(cell.key, key)) {
      if (misses > 0) --misses;
      return cell.node;
    }
    misses += 2;
    if (misses >= 32) misses = -4096;
    Node* node = lookup();
    if (node) {
      std::memcpy(&cell.key, &key, sizeof(Key));
      cell.node = node;
    }
    return node;
  }
};
}  // namespace ng2::nx
