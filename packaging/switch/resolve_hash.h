#pragma once

#include <cstdint>

// The renderer includes xxhash.h with XXH_INLINE_ALL. Keep this specialization
// tied to the tested SDK version. Other releases use the public streaming API.
#if defined(XXH_INLINE_ALL) && XXH_VERSION_NUMBER == 803
#define NG2_NX_FIXED_RESOLVE_HASH 1
namespace ng2::nx {

// Only for resolves larger than 64 KiB. Their sampled message always has a
// 4 KiB prefix, 64 blocks of 256 bytes and a 4 KiB suffix. These first
// 20 KiB end exactly at an XXH3 block boundary. Feed them directly to the
// same accumulator without staging every sample in the streaming buffer.
// Each span may have independent backing. Request it once, in guest order.
template <typename Read>
uint64_t FixedResolveHash(uint32_t size, Read read) {
  constexpr uint32_t edge = 4096, count = 64, piece = 256;
  constexpr auto limit = sizeof(XXH3_kSecret) - XXH_STRIPE_LEN;
  static_assert(XXH_STRIPE_LEN == 64 && XXH_SECRET_CONSUME_RATE == 8 && limit == 128);
  XXH3_state_t state;
  XXH3_64bits_reset(&state);
  const auto* first = read(0, edge);
  for (uint32_t off = 0; off < edge; off += 1024) {
    XXH3_accumulate(state.acc, first + off, XXH3_kSecret, 16);
    XXH3_scrambleAcc(state.acc, XXH3_kSecret + limit);
  }
  const uint32_t step = (size - edge * 2) / count;
  for (uint32_t i = 0; i < count; ++i) {
    const auto* sample = read(edge + i * step, piece);
    XXH3_accumulate(state.acc, sample, XXH3_kSecret + (i % 4) * 32, 4);
    if (i % 4 == 3) XXH3_scrambleAcc(state.acc, XXH3_kSecret + limit);
  }
  // Leave final stripe handling, including the special last stripe, to
  // the library. No partial input or buffered bytes precede the suffix.
  state.totalLen = edge + count * piece;
  XXH3_64bits_update(&state, read(size - edge, edge), edge);
  return XXH3_64bits_digest(&state);
}

}  // namespace ng2::nx
#endif
