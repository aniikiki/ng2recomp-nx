#pragma once

// Included only by the Linux test build of the generated TU3 routines.
#ifdef NG2_NX_SMOKE
#include <array>
#include <cstdint>
#include <cstring>
#include "native.h"

// Run both implementations with the original register bank, FP control
// and exact ranges written by the audited leaf. The type-5 callback in
// the sphere test is excluded by the caller because it is not a leaf.
template<unsigned Below, unsigned Above, unsigned Output, class Reference, class Candidate>
static void VerifyRenderMath(PPCContext& ctx, uint8_t* base, Reference reference,
                             Candidate candidate, const char* name) {
  PPCContext other;
  std::memcpy(&other, &ctx, sizeof(ctx));
  auto* stack = REX_RAW_ADDR(ctx.r1.u32 - Below);
  auto* dst = REX_RAW_ADDR(ctx.r3.u32);
  std::array<uint8_t, Below + Above> stackIn, stackOut;
  std::array<uint8_t, Output> dataIn, dataOut;
  std::memcpy(stackIn.data(), stack, stackIn.size());
  if constexpr (Output) std::memcpy(dataIn.data(), dst, Output);
  const auto control = ctx.fpscr.getcsr();
  reference(other, base);
  const auto expected = ctx.fpscr.getcsr();
  std::memcpy(stackOut.data(), stack, stackOut.size());
  if constexpr (Output) std::memcpy(dataOut.data(), dst, Output);
  std::memcpy(stack, stackIn.data(), stackIn.size());
  if constexpr (Output) std::memcpy(dst, dataIn.data(), Output);
  ctx.fpscr.setcsr(control);
  candidate(ctx, base);
  bool equal = expected == ctx.fpscr.getcsr() && !std::memcmp(&ctx, &other, sizeof(ctx)) &&
               !std::memcmp(stackOut.data(), stack, stackOut.size());
  if constexpr (Output) equal &= !std::memcmp(dataOut.data(), dst, Output);
  static thread_local uint64_t checks;
  ng2::nx::Compared(name, checks, equal);
}
#endif
