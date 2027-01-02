#pragma once

#include <cstdint>

// The renderer includes xxhash.h with XXH_INLINE_ALL. Keep this specialization
// tied to the tested SDK version. Other releases use the public streaming API.
#if defined(XXH_INLINE_ALL) && XXH_VERSION_NUMBER == 803
#define NG2_NX_FIXED_RESOLVE_HASH 1
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#endif
namespace ng2::nx {

// Same 24 KiB message as FixedResolveHash. A previous all-zero hash only
// selects this path. Check every byte of every current sample again, in
// order, without touching the holes or changing a permission check.
inline constexpr uint64_t zeroSampledResolve = 0x4414446bfcbb0c21ULL;
#if defined(__aarch64__) && defined(__ARM_NEON)
template<unsigned Bytes>
inline bool ZeroResolveSpan(const uint8_t* p) {
  static_assert(Bytes % 64 == 0);
  uint8x16_t a = vdupq_n_u8(0), b = a, c = a, d = a;
  for (unsigned i = 0; i < Bytes; i += 64) {
    a = vorrq_u8(a, vld1q_u8(p + i));
    b = vorrq_u8(b, vld1q_u8(p + i + 16));
    c = vorrq_u8(c, vld1q_u8(p + i + 32));
    d = vorrq_u8(d, vld1q_u8(p + i + 48));
  }
  return !vmaxvq_u8(vorrq_u8(vorrq_u8(a, b), vorrq_u8(c, d)));
}

// The caller has resolved all 66 spans for this access. Each one may
// have a different backing. A previous zero digest selects the probe
// only. Recheck every sampled byte before reusing the zero result.
inline bool ZeroResolveBatch(const uint8_t* first, const uint8_t* const (&tail)[65],
                             uint64_t previous, unsigned& consumed) {
  if (previous != zeroSampledResolve || !ZeroResolveSpan<4096>(first)) return false;
  unsigned i = 0;
  while (i < 64 && ZeroResolveSpan<256>(tail[i])) ++i;
  if (i != 64 || !ZeroResolveSpan<4096>(tail[i])) return false;
  consumed = i + 1;
  return true;
}
#endif

// XXH3_64bits of exactly 64 KiB of zero bytes in the pinned SDK. The
// previous digest only selects the probe. Re-read the entire alias on
// every match, even if the guest has not signalled an unlock.
inline constexpr uint64_t zeroResolve64K = 0x33b202d302b65caaULL;
inline uint64_t WholeResolveHash(const uint8_t* data, uint32_t size, [[maybe_unused]] uint64_t previous) {
#if defined(__aarch64__) && defined(__ARM_NEON)
  if (size == 65536 && previous == zeroResolve64K) {
    // Reduce one page at a time so newly repurposed buffers can fall back
    // early. Independent accumulators keep the load chains short on A57.
    for (unsigned page = 0; page < size; page += 4096) {
      if (!ZeroResolveSpan<4096>(data + page)) return XXH3_64bits(data, size);
    }
    return zeroResolve64K;
  }
#endif
  return XXH3_64bits(data, size);
}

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
  XXH_ALIGN(XXH_ACC_ALIGN) xxh_u64 acc[XXH_ACC_NB] = XXH3_INIT_ACC;
  const auto* first = read(0, edge);
  for (uint32_t off = 0; off < edge; off += 1024) {
    XXH3_accumulate(acc, first + off, XXH3_kSecret, 16);
    XXH3_scrambleAcc(acc, XXH3_kSecret + limit);
  }
  const uint32_t step = (size - edge * 2) / count;
  for (uint32_t i = 0; i < count; ++i) {
    const auto* sample = read(edge + i * step, piece);
    XXH3_accumulate(acc, sample, XXH3_kSecret + (i % 4) * 32, 4);
    if (i % 4 == 3) XXH3_scrambleAcc(acc, XXH3_kSecret + limit);
  }
  // The suffix begins on a block boundary. Process the final stripes
  // with the SDK's one-shot loop and finalize with the full message size.
  XXH3_hashLong_internal_loop(acc, read(size - edge, edge), edge, XXH3_kSecret,
                             sizeof(XXH3_kSecret), XXH3_accumulate, XXH3_scrambleAcc);
  return XXH3_finalizeLong_64b(acc, XXH3_kSecret, edge * 2 + count * piece);
}

// Direct memory only. Read-only alias selection has already failed and
// this is the same pointer used by the ordinary fixed-message traversal.
inline uint64_t DirectResolveHash(const uint8_t* data, uint32_t size, [[maybe_unused]] uint64_t previous) {
  if (size <= 65536) return XXH3_64bits(data, size);
#if defined(__aarch64__) && defined(__ARM_NEON)
  if (previous == zeroSampledResolve && ZeroResolveSpan<4096>(data)) {
    const unsigned step = (size - 8192) / 64;
    unsigned i = 0;
    while (i < 64 && ZeroResolveSpan<256>(data + 4096 + i * step)) ++i;
    if (i == 64 && ZeroResolveSpan<4096>(data + size - 4096)) return zeroSampledResolve;
  }
#endif
  return FixedResolveHash(size, [data](uint32_t off, uint32_t) { return data + off; });
}

}  // namespace ng2::nx
#endif
