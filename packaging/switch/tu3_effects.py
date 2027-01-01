"""Vector integration for the dense, double-buffered TU3 effect list."""
from hashlib import sha256

EXPECTED = {'82346CC8': '195171e5856ec822', '82346840': '1b612b4dc76b83ab'}

SETUP = '''
    {
    const uint32_t limit = r11.u32;
    const uint32_t sp = ctx.r1.u32;
    const uint64_t bytes = 112ull * limit;
    const double step = f31.f64;
    // Stay in a single physical view. The banks must not overlap each
    // other, the guest stack, or the effect controller in the image.
    const bool ordinary = r28.u32 >= 0xe0000000u && r29.u32 >= 0xe0000000u &&
        !((r28.u32 | r29.u32 | sp) & 15) && sp >= 0x100e0u && sp < 0x80000000u &&
        std::max(r28.u32, r29.u32) + bytes <= 0xffc00000ull &&
        std::min(r28.u32, r29.u32) + bytes <= std::max(r28.u32, r29.u32) &&
        step >= 0. && step < 2147483648.;
    const uint32_t tick = ordinary ? uint32_t(step) : 0;
'''

DISPATCH = '''if (!ordinary || r30.u32 >= limit || ctx.r1.u32 != sp ||
        !advance_effect(ctx, base, sp, r29.u32, r28.u32, step, tick))
        sub_82346840(ctx, base);'''

RESTORE = '''
    r24 = ctx.r5;
    r25.s64 = 64;
    r31 = ctx.r3;
    r28.s64 = r31.s64 + 16;
    r27.s64 = r31.s64 + 32;
    r26.s64 = r31.s64 + 48;
    r29.s64 = -2084110336 + 29828;
    ctx.r1.u32 -= 224;
'''

INTEGRATE = '''
static inline __attribute__((always_inline)) bool integrate_effect(
    PPCContext& ctx, uint8_t* base, uint32_t sp, uint32_t dst, uint32_t src,
    double step, uint32_t tick) {
    const uint32_t active = REX_LOAD_U32(src + 80);
    const uint32_t left = active ? REX_LOAD_U32(dst + 96) : 0;
    if (active && !left) return false; // Restart needs the original direction calculation.
    ctx.lr = 0x82346848;
    ctx.fpscr.disableFlushMode();
    REX_STORE_U64(sp - 88, 0);
    REX_STORE_U64(sp - 80, 0);
    vst1q_u8(REX_RAW_ADDR(sp - 112), vdupq_n_u8(0));
    REX_STORE_U32(sp - 224, sp);
    PPCRegister f{};
    f.f32 = float(step);
    REX_STORE_U32(sp + 44, f.u32);
    REX_STORE_U32(dst + 80, active);
    if (!active) return true;

    auto load = [&](uint32_t a) {
        const auto v = vrev64q_u8(vld1q_u8(REX_RAW_ADDR(a)));
        return vreinterpretq_f32_u8(vextq_u8(v, v, 8));
    };
    auto store = [&](uint32_t a, float32x4_t v) {
        const auto x = vrev64q_u8(vreinterpretq_u8_f32(v));
        vst1q_u8(REX_RAW_ADDR(a), vextq_u8(x, x, 8));
    };
    REX_STORE_U32(sp - 144, tick);
    const auto delta = load(dst + 64);
    REX_STORE_U32(dst + 96, left - tick);
    PPCRegister scale{};
    scale.u32 = REX_LOAD_U32(dst + 92);
    scale.f64 = double(scale.f32);
    scale.f32 = float(scale.f64);
    REX_STORE_U32(sp - 144, scale.u32);
    const auto position = load(src), velocity = load(src + 16);
    REX_STORE_U32(sp - 144, tick);
    ctx.fpscr.enableFlushModeUnconditional();
    // Keep the PPC operand order, including the intermediate rounding.
    const auto dt = vdupq_n_f32(f.f32);
    const auto x = bounds_product(delta, vdupq_n_f32(scale.f32));
    const auto y = bounds_add(bounds_product(velocity, dt), position);
    store(dst, bounds_add(bounds_product(x, dt), y));
    store(dst + 16, velocity);
    const auto change = load(src + 48), value = load(src + 32);
    store(dst + 32, bounds_add(value, change));
    store(dst + 48, change);
    // The scalar fields at +80 and above can be on the next page.
    // One mark covers the four vector stores, including a page crossing.
    ng2::nx::MarkGuestStore(base, dst);
    const uint32_t age = REX_LOAD_U32(src + 84) + tick;
    const uint32_t end = REX_LOAD_U32(src + 88);
    REX_STORE_U32(dst + 84, age);
    REX_STORE_U32(dst + 88, end);
    ctx.fpscr.disableFlushModeUnconditional();
    scale.u32 = REX_LOAD_U32(src + 92);
    scale.f64 = double(scale.f32);
    const uint32_t period = REX_LOAD_U32(0x83c77f0cu);
    scale.f32 = float(scale.f64);
    REX_STORE_U32(dst + 92, scale.u32);
    vst1q_f32(ctx.v0.f32, change);
    vst1q_f32(ctx.v10.f32, velocity);
    vst1q_f32(ctx.v11.f32, dt);
    vst1q_f32(ctx.v12.f32, dt);
    vst1q_f32(ctx.v13.f32, value);
    ctx.r7.s64 = 32;
    ctx.r8.u64 = end;
    ctx.r9.u64 = age;
    ctx.r10.u64 = period;
    if (int32_t(age | end) >= 0 && int32_t(period) > 0 && age % period) {
        if (age < end) {
            ctx.r9.u64 = end;
            return true;
        }
        const uint32_t q = (age - end) / period;
        if (q * period != age - end) {
            ctx.r9.u64 = q;
            ctx.r10.u64 = q * period;
            return true;
        }
    }
    // Event evaluation includes emitter tests, randomness and callbacks.
    // Resume in the original code with all of its live registers intact.
    effect_events(ctx, base);
    return true;
}
'''

CHECK = '''
static inline __attribute__((always_inline)) bool advance_effect(
    PPCContext& ctx, uint8_t* base, uint32_t sp, uint32_t dst, uint32_t src,
    double step, uint32_t tick) {
#ifdef NG2_NX_SMOKE
    if (ng2::nx::CompareNative()) {
        // Only replay calls without callbacks, random state or external writes.
        const uint32_t age = REX_LOAD_U32(src + 84) + tick;
        const uint32_t end = REX_LOAD_U32(src + 88);
        const uint32_t period = REX_LOAD_U32(0x83c77f0cu);
        if (!REX_LOAD_U32(src + 80) || (REX_LOAD_U32(dst + 96) &&
            int32_t(age | end) >= 0 && int32_t(period) > 0 && age % period &&
            (age < end || (age - end) % period))) {
            PPCContext expected;
            std::memcpy(&expected, &ctx, sizeof(ctx));
            auto* stack = REX_RAW_ADDR(sp - 224);
            auto* item = REX_RAW_ADDR(dst);
            uint8_t stack_in[272], stack_out[272], item_in[112], item_out[112];
            std::memcpy(stack_in, stack, sizeof(stack_in));
            std::memcpy(item_in, item, sizeof(item_in));
            const auto control = ctx.fpscr.getcsr();
            sub_82346840(expected, base);
            std::memcpy(stack_out, stack, sizeof(stack_out));
            std::memcpy(item_out, item, sizeof(item_out));
            std::memcpy(stack, stack_in, sizeof(stack_in));
            std::memcpy(item, item_in, sizeof(item_in));
            ctx.fpscr.setcsr(control);
            static thread_local uint64_t checks;
            const bool used = integrate_effect(ctx, base, sp, dst, src, step, tick);
            ng2::nx::Compared("effect", checks, used &&
                !std::memcmp(&expected, &ctx, sizeof(ctx)) &&
                !std::memcmp(stack, stack_out, sizeof(stack_out)) &&
                !std::memcmp(item, item_out, sizeof(item_out)));
            return true;
        }
    }
#endif
    return integrate_effect(ctx, base, sp, dst, src, step, tick);
}
'''


def effect_updates(parts):
    code = {}
    for (addr, digest), part in zip(EXPECTED.items(), parts, strict=True):
        body = part.read_text().split(f'DEFINE_REX_FUNC(sub_{addr}) {{', 1)[1].split('\n}', 1)[0]
        if sha256(''.join(body.split()).encode()).hexdigest()[:16] != digest:
            raise ValueError(f'review changed TU3 effect function {addr}')
        code[addr] = body
    loop, leaf = code.values()
    # Leave the sparse 128-byte list and the live count reload untouched.
    head, rest = loop.split('loc_82346DF8:')
    body, end = rest.split('loc_82346E24:')
    body = body.replace('sub_82346840(ctx, base);', DISPATCH)
    return '\n'.join([
        '#if defined(__aarch64__) && !defined(REX_GUEST_ACCESSES_VOLATILE)',
        'DECLARE_REX_FUNC(sub_82346CC8);', 'DECLARE_REX_FUNC(sub_82346840);',
        'DECLARE_REX_FUNC(sub_82347790);', 'DECLARE_REX_FUNC(sub_837F2F38);',
        'static __attribute__((noinline)) void effect_events(PPCContext& ctx, uint8_t* base) {',
        leaf[:leaf.index('// mflr r12')], RESTORE, leaf[leaf.index('// divw r11,r9,r10'):], '}',
        INTEGRATE, CHECK, 'REX_EXTERN(sub_82346CC8) {',
        '    if (!ng2::nx::NativeEnabled()) { __imp__sub_82346CC8(ctx, base); return; }',
        head, SETUP, 'loc_82346DF8:', body, '    }', 'loc_82346E24:', end, '}', '#endif'])
