#pragma once
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace ng2::nx {

// TU3 character pool, identical to the slots in high_fps/state_bridge.
// This is only an admission hint. No game state, draw, or vertex can be
// changed on the strength of a health, position or identity test.
struct RestActors {
  static constexpr unsigned count = 16;
  struct Candidate {
    uint32_t x, y, z;
    bool operator==(const Candidate&) const = default;
  };
  uint32_t mask{};
  Candidate at[count]{};

  template<class Half, class Word>
  void capture(Half half, Word word) {
    mask = 0;
    // Slot zero is the player. A severed or depleted segment on a living
    // enemy cannot start a new lifetime.
    for (unsigned i = 1; i < count; ++i) {
      const auto base = 0x8565B4F0u + i * 0x5B10u;
      if (half(base + 0x591E) || !half(base + 0x591C)) continue;
      bool empty = true;
      for (unsigned j = 0; j < 8; ++j) {
        const unsigned part = half(base + 0x5930 + j * 2);
        if (part && part != 65535) { empty = false; break; }
      }
      if (!empty) continue;
      at[i] = {word(base + 0x270), word(base + 0x274), word(base + 0x278)};
      mask |= 1u << i;
    }
  }

  struct History {
    std::array<Candidate, count> previous{};
    uint32_t prior = 0, stable = 0;
    uint64_t last = UINT64_MAX;
    void update(const RestActors& a, uint64_t frame) {
      stable = 0;
      if (last + 1 == frame)
        for (unsigned bits = prior & a.mask; bits; bits &= bits - 1) {
          const auto i = std::countr_zero(bits);
          if (previous[i] == a.at[i]) stable |= 1u << i;
        }
      for (unsigned bits = a.mask; bits; bits &= bits - 1) {
        const auto i = std::countr_zero(bits);
        previous[i] = a.at[i];
      }
      last = frame;
      prior = a.mask;
    }
    // Only compare the packed root once a complete palette snapshot has
    // been checked. XZ is a hint because the joint may be above the floor.
    struct Match {
      unsigned slot = 0;
      bool crowded = false;
    };
    Match classify(const uint8_t* packed) const {
      if (!stable) return {};
      float root[12];
      std::memcpy(root, packed, 48);
      unsigned near = 0, id = 0;
      for (unsigned bits = prior; bits; bits &= bits - 1) {
        const unsigned i = std::countr_zero(bits);
        const auto dx = root[3] - std::bit_cast<float>(previous[i].x);
        const auto dz = root[11] - std::bit_cast<float>(previous[i].z);
        const auto d = dx * dx + dz * dz;
        if (d < .24f * .24f) {
          if (++near > 1) return {0, true};
          if (d <= .06f * .06f && (stable & (1u << i))) id = i;
        }
      }
      return {id, false};
    }
    unsigned match(const uint8_t* packed) const { return classify(packed).slot; }
  };
};

inline thread_local RestActors swapActors{};
} // namespace ng2::nx
