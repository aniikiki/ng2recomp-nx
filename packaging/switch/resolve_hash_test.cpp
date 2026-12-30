#define XXH_INLINE_ALL
#include <xxhash.h>
#include "resolve_hash.h"

#include <array>
#include <cassert>
#include <cstdio>
#include <random>

int main() {
#ifdef NG2_NX_FIXED_RESOLVE_HASH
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
    unsigned reads = 0;
    const auto hash = ng2::nx::FixedResolveHash(size, [&](uint32_t address, uint32_t bytes) {
      const unsigned n = reads++;
      assert(n < 66);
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
