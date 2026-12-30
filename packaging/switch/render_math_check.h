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

template<class Snapshot, class Copy, class Reference, class Candidate>
static bool VerifyMaterialWrites(PPCContext& ctx, uint8_t* base, Reference reference,
                                 Candidate candidate, Copy copy, uint64_t& checks, const char* name) {
  Snapshot input, expected, actual;
  PPCContext other;
  std::memcpy(&other, &ctx, sizeof(ctx));
  const auto control = ctx.fpscr.getcsr();
  copy(input, false);
  reference(other, base);
  const auto endControl = ctx.fpscr.getcsr();
  copy(expected, false);
  copy(input, true);
  ctx.fpscr.setcsr(control);
  candidate(ctx, base);
  copy(actual, false);
  ng2::nx::Compared(name, checks,
      endControl == ctx.fpscr.getcsr() && !std::memcmp(&other, &ctx, sizeof(ctx)) &&
      !std::memcmp(&actual, &expected, sizeof(expected)));
  return true;
}

// The material setter writes guest scratch, cached colors and device
// constant registers. Only compare the audited, aligned TU3 upload sizes.
// The nested setter can upload at most four vec4s at VS 75 and VS 100.
template<class Reference, class Candidate>
static bool VerifyMaterial(PPCContext& ctx, uint8_t* base, Reference reference, Candidate candidate) {
  static thread_local uint64_t calls = 0, checks = 0;
  if (++calls > 256 && calls % 127) return false;
  constexpr uint32_t light = 0x859ef9f0, state = 0x859f1f50;
  const uint32_t dev = REX_LOAD_U32(0x859eebc0);
  if (!dev || (dev & 15) || (ctx.r1.u32 & 15) || REX_LOAD_U32(light + 1280) > 4 ||
      REX_LOAD_U32(light + 1300) > 4) return false;
  struct Snapshot {
    uint8_t stack[512], colors[64], lighting[1568], masks[16], vs[592], ps[80];
  };
  auto copy = [&](Snapshot& s, bool restore) {
    auto range = [&](auto& data, uint32_t address) {
      auto* ptr = REX_RAW_ADDR(address);
      if (restore) std::memcpy(ptr, data, sizeof(data));
      else std::memcpy(data, ptr, sizeof(data));
    };
    range(s.stack, ctx.r1.u32 - 512);
    range(s.colors, state + 496);
    range(s.lighting, light + 1280);
    range(s.masks, dev);
    range(s.vs, dev + 2992);
    range(s.ps, dev + 6144);
  };
  return VerifyMaterialWrites<Snapshot>(ctx, base, reference, candidate, copy, checks, "material-chain");
}

template<class Reference, class Candidate>
static bool VerifyMaterialReset(PPCContext& ctx, uint8_t* base, Reference reference, Candidate candidate) {
  static thread_local uint64_t checks = 0;
  const uint32_t dev = REX_LOAD_U32(0x859eebc0);
  if (!dev || (dev & 15)) return false;
  const uint32_t flags = ctx.r3.u32;
  struct Snapshot {
    uint8_t stack[48], flags[16], mask[8], vs[64];
  };
  auto copy = [&](Snapshot& s, bool restore) {
    auto range = [&](auto& data, uint32_t address) {
      auto* ptr = REX_RAW_ADDR(address);
      if (restore) std::memcpy(ptr, data, sizeof(data));
      else std::memcpy(data, ptr, sizeof(data));
    };
    range(s.stack, ctx.r1.u32 - 48);
    range(s.flags, flags);
    range(s.mask, dev);
    range(s.vs, dev + 3200);
  };
  return VerifyMaterialWrites<Snapshot>(ctx, base, reference, candidate, copy, checks, "material-reset");
}

// Independently exercise the original TU3 leaf on the same register bank.
// Offset 308 can also change word 7 of the currently bound surface.
template<unsigned Offset, class Reference, class Candidate>
static void VerifyStateSetter(PPCContext& ctx, uint8_t* base, Reference reference, Candidate candidate) {
  static thread_local uint64_t checks = 0;
  const uint32_t dev = ctx.r3.u32;
  uint32_t surface = 0;
  if constexpr (Offset == 308) surface = REX_LOAD_U32(dev + 12432);
  struct Snapshot {
    uint8_t mask[8], mode[4], blend[48], settings[36], last[4], surface[4];
  };
  auto copy = [&](Snapshot& s, bool restore) {
    auto range = [&](auto& data, uint32_t address) {
      auto* ptr = REX_RAW_ADDR(address);
      if (restore) std::memcpy(ptr, data, sizeof(data));
      else std::memcpy(data, ptr, sizeof(data));
    };
    range(s.mask, dev + 16);
    range(s.mode, dev + 10372);
    range(s.blend, dev + 10548);
    range(s.settings, dev + 11840);
    range(s.last, dev + 12020);
    if (surface) range(s.surface, surface + 28);
    else std::memset(s.surface, 0, sizeof(s.surface));
  };
  VerifyMaterialWrites<Snapshot>(ctx, base, reference, candidate, copy, checks, "state-setter");
}
#endif
