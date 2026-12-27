// TU3 leaf calls only. Leave special mappings, overlapping ranges and
// unaligned VMX accesses to the original routines.
#include <rex/hook.h>
#include "gpu/guest.h"
#include "native.h"
#include "tu3_kernels.h"

using ng2::guest::Virtual;
using namespace ng2::nx;

REX_EXTERN(__imp__sub_83979B70);
REX_HOOK_RAW(sub_83979B70) {
  const auto dst = ctx.r3.u32, src = ctx.r4.u32, bytes = ctx.r5.u32;
  if (!NativeEnabled() || bytes < 32 || !OrdinaryRange(dst, bytes) ||
      !OrdinaryRange(src, bytes) || !Separate(dst, bytes, src, bytes)) {
    __imp__sub_83979B70(ctx, base);
    return;
  }
#ifdef NG2_NX_SMOKE
  if (CompareNative() && bytes <= 4096) {
    static thread_local uint64_t checks;
    uint8_t expected[4096];
    std::memcpy(expected, Virtual(src), bytes);
    __imp__sub_83979B70(ctx, base);
    Compared("heap-copy", checks, ctx.r3.u32 == dst && !std::memcmp(expected, Virtual(dst), bytes));
    return;
  }
#endif
  std::memcpy(Virtual(dst), Virtual(src), bytes);
}

REX_EXTERN(__imp__sub_8397A0A0);
REX_HOOK_RAW(sub_8397A0A0) {
  const auto dst = ctx.r3.u32, bytes = ctx.r5.u32;
  if (!NativeEnabled() || bytes < 16 || !OrdinaryRange(dst, bytes)) {
    __imp__sub_8397A0A0(ctx, base);
    return;
  }
#ifdef NG2_NX_SMOKE
  if (CompareNative() && bytes <= 4096) {
    static thread_local uint64_t checks;
    uint8_t expected[4096];
    std::memset(expected, ctx.r4.u8, bytes);
    __imp__sub_8397A0A0(ctx, base);
    Compared("heap-fill", checks, ctx.r3.u32 == dst && !std::memcmp(expected, Virtual(dst), bytes));
    return;
  }
#endif
  std::memset(Virtual(dst), ctx.r4.u8, bytes);
}

#if defined(__aarch64__)
REX_EXTERN(__imp__sub_823B8528);
REX_EXTERN(__imp__sub_823BC280);

template<bool Pair>
static void Transform(PPCContext& ctx, uint8_t* base) {
  constexpr auto original = Pair ? __imp__sub_823BC280 : __imp__sub_823B8528;
  const auto dst = ctx.r3.u32, mat = ctx.r4.u32, src = ctx.r5.u32;
  if (!NativeEnabled() || ((dst | mat | src) & 15) || !OrdinaryRange(dst, 32) ||
      !OrdinaryRange(mat, 64) || !OrdinaryRange(src, 32) ||
      (!Pair && ng2::guest::Load32(0x8206ee68) != 0x3f800000)) {
    original(ctx, base);
    return;
  }
  ctx.fpscr.enableFlushMode();
#ifdef NG2_NX_SMOKE
  if (CompareNative()) {
    static thread_local uint64_t checks;
    alignas(16) uint8_t expected[32];
    TransformPoints<Pair>(expected, Virtual(mat), Virtual(src));
    original(ctx, base);
    Compared(Pair ? "point-pair" : "point", checks, !std::memcmp(expected, Virtual(dst), 32));
    return;
  }
#endif
  TransformPoints<Pair>(Virtual(dst), Virtual(mat), Virtual(src));
}
REX_HOOK_RAW(sub_823B8528) { Transform<false>(ctx, base); }
REX_HOOK_RAW(sub_823BC280) { Transform<true>(ctx, base); }

REX_EXTERN(__imp__sub_8377E890);
REX_HOOK_RAW(sub_8377E890) {
  constexpr unsigned line = 44 + 2048 * 4, input = 256 * 4, output = 257 * 4;
  const auto state = ctx.r3.u32, source = ctx.r4.u32, left = ctx.r5.u32, right = ctx.r6.u32;
  if (!NativeEnabled() || !OrdinaryRange(state, line) || !OrdinaryRange(source, input) ||
      !OrdinaryRange(left, output) || !OrdinaryRange(right, output) ||
      !Separate(state, line, source, input) || !Separate(state, line, left, output) ||
      !Separate(state, line, right, output) || !Separate(source, input, left, output) ||
      !Separate(source, input, right, output) || !Separate(left, output, right, output) ||
      !MixEligible(Virtual(state))) {
    __imp__sub_8377E890(ctx, base);
    return;
  }
  ctx.fpscr.disableFlushMode();
#ifdef NG2_NX_SMOKE
  if (CompareNative()) {
    static thread_local uint64_t checks;
    static thread_local uint8_t expected[line], a[output], b[output];
    std::memcpy(expected, Virtual(state), line);
    MixBlock(expected, Virtual(source), a, b);
    __imp__sub_8377E890(ctx, base);
    Compared("audio-mix", checks, !std::memcmp(Virtual(state), expected, line) &&
             !std::memcmp(Virtual(left), a, output) && !std::memcmp(Virtual(right), b, output));
    return;
  }
#endif
  MixBlock(Virtual(state), Virtual(source), Virtual(left), Virtual(right));
}

REX_EXTERN(__imp__sub_8377EAC8);
REX_HOOK_RAW(sub_8377EAC8) {
  constexpr unsigned line = 24 + 512 * 4, block = 257 * 4;
  const auto state = ctx.r3.u32, buffer = ctx.r4.u32;
  if (!NativeEnabled() || !OrdinaryRange(state, line) || !OrdinaryRange(buffer, block) ||
      !Separate(state, line, buffer, block)) {
    __imp__sub_8377EAC8(ctx, base);
    return;
  }
  auto* p = Virtual(state);
  auto* out = Virtual(buffer);
  const auto delay = BigWord(p), pos = BigWord(p + 16);
  if (!DelayEligible(pos, delay)) {
    __imp__sub_8377EAC8(ctx, base);
    return;
  }
  ctx.fpscr.disableFlushMode();
#ifdef NG2_NX_SMOKE
  if (CompareNative()) {
    static thread_local uint64_t checks;
    uint8_t expected[line], audio[block];
    std::memcpy(expected, p, line);
    std::memcpy(audio, out, block);
    DelayBlock(expected, audio, pos, delay);
    __imp__sub_8377EAC8(ctx, base);
    Compared("audio-delay", checks, !std::memcmp(p, expected, line) && !std::memcmp(out, audio, block));
    return;
  }
#endif
  DelayBlock(p, out, pos, delay);
}
#endif
