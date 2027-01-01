// TU3 leaf calls only. Guard bulk copies and unaligned VMX accesses.
#include "ppc.h"
#include <memory>
#include <rex/hook.h>
#include "gpu/guest.h"
#include "native.h"
#include "tu3_kernels.h"
#include "asset_pages.h"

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

REX_EXTERN(__imp__sub_83979FF8);
REX_HOOK_RAW(sub_83979FF8) {
  const auto dst = ctx.r3.u32, src = ctx.r4.u32, bytes = ctx.r5.u32;
  if (!NativeEnabled() || !CanCopyWords(dst, src, bytes)) {
    return __imp__sub_83979FF8(ctx, base);
  }
#ifdef NG2_NX_SMOKE
  if (CompareNative() && bytes <= 4096 && OrdinaryRange(dst, bytes) &&
      OrdinaryRange(src, bytes) && Separate(dst, bytes, src, bytes)) {
    static thread_local uint64_t checks;
    uint8_t output[4096];
    auto trial = ctx;
    CopyWords(trial, [&](uint32_t i) { return output + i; },
              [&](uint32_t i) { return REX_RAW_ADDR(src + i); });
    __imp__sub_83979FF8(ctx, base);
    Compared("word-copy", checks, !std::memcmp(output, Virtual(dst), bytes) &&
        trial.r3.u64 == ctx.r3.u64 && trial.r4.u64 == ctx.r4.u64 && trial.r5.u64 == ctx.r5.u64 &&
        trial.r6.u64 == ctx.r6.u64 && trial.r7.u64 == ctx.r7.u64 && trial.r8.u64 == ctx.r8.u64 &&
        trial.r9.u64 == ctx.r9.u64 && trial.r10.u64 == ctx.r10.u64);
    return;
  }
#endif
  CopyWords(ctx, [&](uint32_t i) { return REX_RAW_ADDR(dst + i); },
            [&](uint32_t i) { return REX_RAW_ADDR(src + i); });
  AssetPages::guestWrite(base, dst, bytes);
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

// Pure matrix outputs only. Never cache object lists, a draw address,
// or the results of a random/age update. A miss invokes TU3 unchanged.
static void EffectMatrix(PPCContext& ctx, uint8_t* base, unsigned type, bool quaternion,
                         void (*original)(PPCContext&, uint8_t*)) {
  const uint32_t dst = ctx.r3.u32;
  const uint32_t args[] = {ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32};
  if (!NativeEnabled() || !OrdinaryRange(dst, 64) || (dst & 15)) {
    original(ctx, base);
    return;
  }
  EffectMatrices::Key key{type, {}};
  for (unsigned i = 0; i < 3 + unsigned(quaternion); ++i) {
    if ((args[i] & 15) || !EffectRange(args[i], 16) || !Separate(dst, 64, args[i], 16)) {
      original(ctx, base);
      return;
    }
    std::memcpy(key.values.data() + 4*i, Virtual(args[i]), 16);
  }
  static thread_local std::unique_ptr<EffectMatrices> cache(new (std::nothrow) EffectMatrices);
  if (!cache) {
    original(ctx, base);
    return;
  }
  const auto [entry, hit] = cache->lookup(key);
  if (!hit) {
    original(ctx, base);
    if (ctx.r3.u32 != dst) return;
    entry->key = key;
    CopyPose(entry->matrix, Virtual(dst));
    return;
  }
#ifdef NG2_NX_SMOKE
  if (CompareNative()) {
    static thread_local uint64_t checks[2];
    original(ctx, base);
    Compared(quaternion ? "effect-orientation" : "effect-world", checks[quaternion],
             ctx.r3.u32 == dst && !std::memcmp(entry->matrix, Virtual(dst), 64));
    return;
  }
#endif
  ctx.fpscr.enableFlushMode();
  CopyPose(Virtual(dst), entry->matrix);
}

#define EFFECT_MATRIX(addr, quat) \
  REX_EXTERN(__imp__sub_##addr); \
  REX_HOOK_RAW(sub_##addr) { EffectMatrix(ctx, base, 0x##addr, quat, __imp__sub_##addr); }
EFFECT_MATRIX(83811270, true)
EFFECT_MATRIX(83811598, true)
EFFECT_MATRIX(838118B0, true)
EFFECT_MATRIX(83811BD8, false)
EFFECT_MATRIX(83811E18, false)
EFFECT_MATRIX(83812040, false)
#undef EFFECT_MATRIX

REX_EXTERN(__imp__sub_824C1828);
REX_HOOK_RAW(sub_824C1828) {
  const auto src = ctx.r3.u32, matrix = ctx.r4.u32;
  if (!NativeEnabled() || ((src | matrix) & 15) || !OrdinaryRange(src, 16) || !OrdinaryRange(matrix, 64)) {
    __imp__sub_824C1828(ctx, base);
    return;
  }
  ctx.fpscr.enableFlushMode();
  const auto v = SprayOrigin(Virtual(src), Virtual(matrix));
#ifdef NG2_NX_SMOKE
  if (CompareNative()) {
    static thread_local uint64_t checks;
    __imp__sub_824C1828(ctx, base);
    Compared("spray-origin", checks, !std::memcmp(&v, ctx.v1.f32, 16));
    return;
  }
#endif
  vst1q_f32(ctx.v1.f32, v);
}

REX_EXTERN(__imp__sub_8380D048);
REX_HOOK_RAW(sub_8380D048) {
  const auto state = ctx.r3.u32, clock = ctx.r4.u32;
  if (!NativeEnabled() || (state & 15) || !EffectRange(state, ParticleStep::bytes) ||
      !OrdinaryRange(clock, 12) || !Separate(state, ParticleStep::bytes, clock, 12)) {
    __imp__sub_8380D048(ctx, base);
    return;
  }
  ctx.fpscr.disableFlushMode();
  auto* particle = Virtual(state);
  ParticleStep step;
  if (!step.prepare(particle, Virtual(clock))) {
    __imp__sub_8380D048(ctx, base);
    return;
  }
  if (int32_t(step.next) > 0) ctx.fpscr.enableFlushMode();
  auto advance = [&](uint8_t* dst) {
    if (int32_t(step.next) > 0 && ParticleStep::stationary(dst)) {
      using Table = std::array<ParticleStep::Rest, 256>;
      static thread_local std::unique_ptr<Table> rest(new (std::nothrow) Table{});
      if (rest) return step.updateStationary(dst, (*rest)[((state >> 4) * 2654435761u) >> 24]);
    }
    step.apply(dst);
    return false;
  };
#ifdef NG2_NX_SMOKE
  if (CompareNative()) {
    alignas(16) uint8_t expected[ParticleStep::bytes];
    std::memcpy(expected, particle, sizeof(expected));
    const bool reused = advance(expected);
    __imp__sub_8380D048(ctx, base);
    static thread_local uint64_t checks[2], fixed;
    if (reused) Compared("particle-fixed", fixed, !std::memcmp(expected, particle, sizeof(expected)));
    const bool active = int32_t(step.next) > 0;
    Compared(active ? "particle-step" : "particle-delay", checks[active],
             !std::memcmp(expected, particle, sizeof(expected)) && ctx.f1.f64 == double(step.opacity));
    return;
  }
#endif
  advance(particle);
  AssetPages::guestWrite(base, state, ParticleStep::bytes);
  ctx.f1.f64 = double(step.opacity);
}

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
