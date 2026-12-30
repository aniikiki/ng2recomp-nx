#pragma once

// Only included after tu3_material.py audits sub_837EFF00. One vec4 is
// broadcast to each flagged VS row in 80..83. All four rows share bit 43
// of the first constant mask. Keep each mask write and flag clear in order.
DECLARE_REX_FUNC(sub_837EFF00);

#if defined(__aarch64__) && !defined(REX_GUEST_ACCESSES_VOLATILE)
static REX_FUNC(reset_material_rows) {
    const uint32_t sp = ctx.r1.u32;
    const uint64_t flags = ctx.r3.u64;
    PPCRegister temp{};
    ctx.fpscr.disableFlushMode();
    temp.u32 = REX_LOAD_U32(0x8228a1c8u);
    temp.f32 = float(double(temp.f32));
    const uint32_t fill = temp.u32;

    // TU3's second unaligned vector load sees the previous word at
    // SP-36 before the scalar store there. It survives in lane 1 of v13.
    const uint32_t previous = REX_LOAD_U32(sp - 36);
    const auto upper = vcombine_u32(vdup_n_u32(0), vdup_n_u32(fill));
    vst1q_u32(ctx.v0.u32, vdupq_n_u32(fill));
    vst1q_u32(ctx.v12.u32, upper);
    vst1q_u32(ctx.v13.u32, vsetq_lane_u32(previous, upper, 1));
    uint8_t* scratch = REX_RAW_ADDR(sp - 48);
    const auto store = vreinterpretq_u8_u32(vdupq_n_u32(__builtin_bswap32(fill)));
    vst1q_u8(scratch, store);
    vst1q_u8(scratch + 16, store);
    vst1q_u8(scratch + 32, vdupq_n_u8(0));
    ctx.r9.s64 = ctx.r1.s64 - 40;
    ctx.r10.s64 = ctx.r1.s64 - 48;
    ctx.r3.u64 = 0;
    ctx.r4.s64 = int32_t(0x859eeb64u);
    ctx.r5.u64 = 1ull << 63;
    ctx.r6.u64 = 84;
    ctx.r7.u64 = flags + 16;
    ctx.r8.u64 = 1344;
    ctx.f11.f64 = ctx.f12.f64 = ctx.f13.f64 = double(temp.f32);
    for (unsigned i = 0; i < 4; ++i) {
        const uint32_t flag = uint32_t(flags + i * 4);
        if (!REX_LOAD_U32(flag)) continue;
        const uint32_t device = REX_LOAD_U32(ctx.r4.u32 + 92);
        vst1q_u8(REX_RAW_ADDR(device + 3200 + i * 16), store);
        ctx.r9.u64 = REX_LOAD_U64(device);
        ctx.r10.u64 = ctx.r9.u64 | (1ull << 43);
        REX_STORE_U64(device, ctx.r10.u64);
        REX_STORE_U32(flag, 0);
    }
}
#endif

REX_EXTERN(sub_837EFF00) {
#if defined(__aarch64__) && !defined(REX_GUEST_ACCESSES_VOLATILE)
    if (ng2::nx::NativeEnabled() && !(ctx.r1.u32 & 15) &&
        ctx.r1.u32 >= 0x10030 && ctx.r1.u32 < 0xa0000000) {
#ifdef NG2_NX_SMOKE
        if (ng2::nx::CompareNative() &&
            VerifyMaterialReset(ctx, base, __imp__sub_837EFF00, reset_material_rows)) return;
#endif
        reset_material_rows(ctx, base);
        return;
    }
#endif
    __imp__sub_837EFF00(ctx, base);
}
