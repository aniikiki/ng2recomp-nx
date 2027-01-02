#define XXH_INLINE_ALL
#include <xxhash.h>
#include "resolve_hash.h"
#include "resolve_read.h"

#include <array>
#include <cassert>
#include <cstdio>
#include <random>

int main() {
#ifdef NG2_NX_FIXED_RESOLVE_HASH
#if defined(__aarch64__) && defined(__ARM_NEON)
  {
    // Nonadjacent, unaligned samples. Every byte must affect the
    // decision, even the last byte at the end of a different mapping.
    using ng2::nx::ZeroResolveBatch;
    using ng2::nx::zeroSampledResolve;
    std::array<uint8_t, 4097> first{}, last{};
    std::array<std::array<uint8_t, 257>, 64> chunks{};
    ng2::nx::ResolveTail tail;
    for (unsigned i = 0; i < 64; ++i) tail.data[i] = chunks[63 - i].data() + 1;
    tail.data[64] = last.data() + 1;
    const auto* start = first.data() + 1;
    unsigned count = 0;
    assert(!ZeroResolveBatch(start, tail.data, 0, count) && !count);
    auto test = [&](auto& bytes) {
      bytes[0] = 1;
      assert(ZeroResolveBatch(start, tail.data, zeroSampledResolve, count) && count == 65);
      count = 0;
      for (unsigned i = 1; i < bytes.size(); ++i) {
        bytes[i] = 1u << (i & 7);
        assert(!ZeroResolveBatch(start, tail.data, zeroSampledResolve, count) && !count);
        bytes[i] = 0;
      }
    };
    test(first);
    for (auto& block : chunks) test(block);
    test(last);
    assert(ZeroResolveBatch(start, tail.data, zeroSampledResolve, count) && count == 65);
    std::puts("24576 separate alias mutations and all 66 boundaries verified");
  }
#endif
  {
    using ng2::nx::WholeResolveHash;
    using ng2::nx::zeroResolve64K;
    constexpr unsigned size = 65536;
    std::array<uint8_t, size + 65> storage{};
    assert(XXH3_64bits(storage.data(), size) == zeroResolve64K);
    for (unsigned off = 0; off < 64; ++off) {
      auto* p = storage.data() + off;
      p[size] = 0xff;
      assert(WholeResolveHash(p, size, zeroResolve64K) == zeroResolve64K);
      assert(WholeResolveHash(p, size - 1, zeroResolve64K) == XXH3_64bits(p, size - 1));
      p[size] = 0;
    }
    for (unsigned i = 0; i < size; ++i) {
      auto* p = storage.data() + (i % 63);
      p[i] = uint8_t(1u << (i & 7));
      const auto changed = XXH3_64bits(p, size);
      assert(changed != zeroResolve64K);
      assert(WholeResolveHash(p, size, zeroResolve64K) == changed);
      assert(WholeResolveHash(p, size, changed) == changed);
      p[i] = 0;
    }
    std::puts("65536 single-byte mutations and 64 alignments match XXH3");
  }
  {
    using namespace ng2::nx;
    // Odd sizes force unaligned reads. Mutate every included byte and
    // prove that changing a hole still leaves the original message intact.
    constexpr unsigned size = 103901, step = (size - 8192) / 64;
    std::array<uint8_t, size + 64> storage{};
    std::array<uint8_t, 24576> sample{};
    assert(XXH3_64bits(sample.data(), sample.size()) == zeroSampledResolve);
    for (unsigned offset = 0; offset < 64; ++offset) {
      auto* p = storage.data() + offset;
      assert(DirectResolveHash(p, size, 0) == zeroSampledResolve);
      assert(DirectResolveHash(p, size, zeroSampledResolve) == zeroSampledResolve);
      p[4096 + offset * step + 256] = 1;
      assert(DirectResolveHash(p, size, zeroSampledResolve) == zeroSampledResolve);
      p[4096 + offset * step + 256] = 0;
    }
    for (unsigned i = 0; i < sample.size(); ++i) {
      const unsigned at = i < 4096 ? i : i >= 20480 ? size - 4096 + i - 20480 :
                          4096 + ((i - 4096) / 256) * step + (i % 256);
      auto* p = storage.data() + i % 64;
      p[at] = sample[i] = uint8_t(1u << (i % 8));
      const auto changed = XXH3_64bits(sample.data(), sample.size());
      assert(changed != zeroSampledResolve && DirectResolveHash(p, size, zeroSampledResolve) == changed);
      p[at] = sample[i] = 0;
    }
    for (unsigned n : {0u, 1u, 4096u, 65535u, 65536u, 65537u, 65538u, 95789u}) {
      const auto* p = storage.data() + 13;
      const auto expect = n <= 65536 ? XXH3_64bits(p, n) : zeroSampledResolve;
      assert(DirectResolveHash(p, n, zeroSampledResolve) == expect);
    }
    std::puts("24576 sampled mutations, unaligned spans and unchanged gaps match XXH3");
  }
  // Disjoint and unaligned backing, including the two edges. Check the
  // calls as well as the value against the original streaming implementation.
  std::array<uint8_t, 4160> first{}, last{};
  std::array<std::array<uint8_t, 320>, 64> samples{};
  std::mt19937 random(185);
  auto fill = [&](auto& bytes) {
    for (auto& b : bytes) b = uint8_t(random());
  };
  fill(first);
  fill(last);
  for (auto& s : samples) fill(s);
  for (unsigned i = 0; i < 8192; ++i) {
    const uint32_t size = i < 4096 ? 65537 + i : 65537 + random() % (512u * 1024 * 1024 - 65536);
    const unsigned offset = i % 64;
    const uint32_t step = (size - 8192) / 64;
    samples[i % 64][offset + (i / 64) % 256] ^= uint8_t(1u << (i % 8));
    XXH3_state_t state;
    XXH3_64bits_reset(&state);
    XXH3_64bits_update(&state, first.data() + offset, 4096);
    for (const auto& block : samples) XXH3_64bits_update(&state, block.data() + offset, 256);
    XXH3_64bits_update(&state, last.data() + offset, 4096);
    const ng2::nx::ResolveTail::Ranges plan(size);
    unsigned reads = 0;
    const auto hash = ng2::nx::FixedResolveHash(size, [&](uint32_t address, uint32_t bytes) {
      const unsigned n = reads++;
      assert(n < 66);
      if (n) {
        assert(address == plan.spans[2*(n-1)]);
        assert(bytes == plan.spans[2*(n-1)+1]);
      }
      if (!n || n == 65) {
        assert(address == (n ? size - 4096 : 0) && bytes == 4096);
        return (n ? last : first).data() + offset;
      }
      assert(address == 4096 + (n - 1) * step && bytes == 256);
      return samples[n - 1].data() + offset;
    });
    assert(reads == 66 && hash == XXH3_64bits_digest(&state));
  }
  std::puts("8192 sampled resolves match XXH3 streaming and span order");
#else
  std::puts("SDK uses streaming resolves");
#endif
}
