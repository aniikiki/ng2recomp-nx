#pragma once
#include <cstring>

namespace ng2::nx {

// TU3 publishes 64 matrices, vectors and flags into one side of a
// double-buffered render table. In all three layouts the source arrays
// precede their two interleaved destinations. Preserve the guest bytes,
// including float payloads, and leave the opposite side untouched.
inline void PublishRenderRows(PPCContext& ctx, uint8_t* base, uint32_t flags) {
  const auto* matrix = REX_RAW_ADDR(ctx.r10.u32);
  const auto* vector = REX_RAW_ADDR(ctx.r8.u32 & ~15u);
  const auto* state = REX_RAW_ADDR(flags);
  auto* out = REX_RAW_ADDR(ctx.r9.u32);
  auto* pos = REX_RAW_ADDR(ctx.r7.u32 & ~15u);
  auto* live = REX_RAW_ADDR(ctx.r6.u32);
  for (unsigned i = 0; i < 64; ++i) {
    std::memcpy(out + i * 128, matrix + i * 64, 64);
    std::memcpy(pos + i * 32, vector + i * 16, 16);
    live[i * 2] = state[i];
  }
#ifdef NG2_NX_SMOKE
  if (CompareNative()) {
    static thread_local uint64_t checks;
    bool match = true;
    for (unsigned i = 0; i < 64; ++i) {
      match &= !std::memcmp(out + i * 128, matrix + i * 64, 64) &&
               !std::memcmp(pos + i * 32, vector + i * 16, 16) && live[i * 2] == state[i];
    }
    Compared("render-rows", checks, match);
  }
#endif
  // Only the final VMX load and last guest doubleword remain in registers.
  simde_mm_store_si128(reinterpret_cast<simde__m128i*>(ctx.v0.u8),
      simde_mm_shuffle_epi8(simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(vector + 63 * 16)),
                           simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(VectorMaskL))));
  ctx.r3.u64 = REX_LOAD_U64(ctx.r10.u32 + 64 * 64 - 8);
  ctx.r4.u64 = ctx.r9.u64 + 63 * 128 + 64;
  ctx.r5.u64 = state[63];
  ctx.r6.u64 += 64 * 2;
  ctx.r7.u64 += 64 * 32;
  ctx.r8.u64 += 64 * 16;
  ctx.r9.u64 += 64 * 128;
  ctx.r10.u64 += 64 * 64;
}

}  // namespace ng2::nx
