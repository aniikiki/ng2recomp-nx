"""Reuse the query sphere in TU3's light-area walks, including their children."""
from hashlib import sha256
import re

from tu3_render import EXPECTED as RENDER_FUNCS, fold_modes, replace_once
from tu3_states import INLINE, register_bank

ITEMS = {'82328D98': RENDER_FUNCS['82328D98'], '82327B88': RENDER_FUNCS['82327B88'],
         '8231F8C8': 'e60be55a35ac8894'}
EXPECTED = {'82326D48': '8fe3684ed4dc184d', '82326088': 'c12bd6465d5c80f2',
            '82327210': '8b6defe68fa27aa5', '82327CA8': '1721cbd481770a26', **ITEMS}
LOOPS = {'82326D48': ('82326E5C', '82326E90', 25), '82326088': ('8232618C', '823261C0', 23)}


def helpers(body):
    # Preserve the generated, ordered item/child traversal. For non-box
    # tests, capture the callee-saved arguments before invoking the original
    # dispatcher, which can overwrite volatile registers and the query.
    decl = body[:body.index('// mflr r12')]
    suffix = body[body.index('// cmpwi cr6,r3,0'):]
    # The child loop reloads its list, index and count around every call.
    # Only r26 and r25, the saved sphere words, survive callbacks. Start a
    # fresh query and light register bank at each level of the guest tree.
    suffix = replace_once(suffix, 'sub_82327210(ctx, base);', '''if ((ctx.r1.u32 & 15) ||
            ctx.r1.u32 < 0x10600 || ctx.r1.u32 > 0x9fffffc0u) {
        sub_82327210(ctx, base);
    } else {
        const uint64x2_t childWords = {r26.u64, r25.u64};
        const auto childSphere = vreinterpretq_f32_u32(vrev64q_u32(vreinterpretq_u32_u64(childWords)));
        query_light_area(ctx, base, childSphere);
    }''')
    return '''
static inline __attribute__((always_inline)) bool query_light_area(
    PPCContext& ctx, uint8_t* base, float32x4_t sphere);
static __attribute__((noinline)) void visit_light_area(
    PPCContext& ctx, uint8_t* base, PPCRegister scene, PPCRegister output, bool generic) {
''' + decl + '''
    r24 = scene;
    r25 = ctx.r8;
    r26 = ctx.r7;
    r27 = output;
    r28 = ctx.r6;
    r29 = ctx.r5;
    if (generic) sub_82327CA8(ctx, base);
    ''' + suffix + '''
}
static inline __attribute__((always_inline)) bool query_light_area(
    PPCContext& ctx, uint8_t* base, float32x4_t sphere) {
    const auto scene = ctx.r3, output = ctx.r4;
    const uint32_t sp = ctx.r1.u32;
    REX_STORE_U32(sp - 320, sp);
    ctx.r1.u32 = sp - 320;
    ctx.r4.s64 = ctx.r1.s64 + 368;
    REX_STORE_U64(sp + 56, ctx.r8.u64);
    const uint32_t box = REX_LOAD_U32(ctx.r5.u32);
    REX_STORE_U64(sp + 48, ctx.r7.u64);
    ctx.lr = 0x82327248;
    // Keep the dispatcher's original store-before-read ordering on aliases.
    // Both NX and Linux use the generated guest mapping for the 4 KiB heap.
    if ((box & 15) || box > 0xffcfffc0u || box - (sp - 512) < 196 ||
        REX_LOAD_U32(box) != 3) {
        ctx.r3.u64 = box;
        visit_light_area(ctx, base, scene, output, true);
        return false;
    }
    REX_STORE_U32(sp - 328, uint32_t(ctx.lr));
    REX_STORE_U32(sp - 512, sp - 320);
    ctx.fpscr.enableFlushModeUnconditional();
    const bool hit = ng2::nx::InBoundsPacked(REX_RAW_ADDR(box), sphere);
#ifdef NG2_NX_SMOKE
    if (ng2::nx::CompareNative()) {
        static thread_local uint64_t checked;
        // The diagnostic bounds hook executes the complete VMX reference,
        // including its private vector temporaries and 32 bytes of scratch.
        // Keep those writes out of the state under test.
        PPCContext bounds;
        std::memcpy(&bounds, &ctx, sizeof(ctx));
        bounds.r3.u64 = box;
        uint8_t scratch[32];
        std::memcpy(scratch, REX_RAW_ADDR(sp - 544), sizeof(scratch));
        sub_82327CA8(bounds, base);
        std::memcpy(REX_RAW_ADDR(sp - 544), scratch, sizeof(scratch));
        ng2::nx::Compared("light-area", checked, bounds.r3.u64 == hit);
    }
#endif
    ctx.r3.u64 = hit;
    if (ctx.r3.u32) {
        visit_light_area(ctx, base, scene, output, false);
        return false;
    }
    ctx.r1.s64 += 320;
    return true;
}

// An aligned box miss leaves the query, saved stack words, LR and VMX
// mode intact. The caller reloads r5 on every iteration. A hit uses this
// same setup once, then invalidates it before visiting the next area.
static inline __attribute__((always_inline)) bool try_next_light(
    PPCContext& ctx, uint8_t* base, float32x4_t sphere, PPCRegister scene, bool& previous_miss) {
    const uint32_t box = REX_LOAD_U32(ctx.r5.u32);
    const uint32_t sp = ctx.r1.u32;
    if ((box & 15) || box > 0xffcfffc0u || box - (sp - 512) < 196 ||
        REX_LOAD_U32(box) != 3)
        return false;
    if (ng2::nx::InBoundsPacked(REX_RAW_ADDR(box), sphere)) {
        PPCRegister output;
        output.s64 = ctx.r1.s64 + 320;
        ctx.r1.u32 = sp - 320;
        ctx.r3.u64 = 1;
#ifdef NG2_NX_SMOKE
        if (ng2::nx::CompareNative()) {
            static thread_local uint64_t hits;
            PPCContext ref;
            std::memcpy(&ref, &ctx, sizeof(ctx));
            ref.r3.u64 = box;
            uint8_t scratch[32];
            std::memcpy(scratch, REX_RAW_ADDR(sp - 544), sizeof(scratch));
            sub_82327CA8(ref, base);
            std::memcpy(REX_RAW_ADDR(sp - 544), scratch, sizeof(scratch));
            ng2::nx::Compared("light-area-hit", hits, ref.r3.u64 == 1 &&
                ctx.r4.s64 == ctx.r1.s64 + 368 && ctx.r6.u64 == 0 && ctx.lr == 0x82327248 &&
                REX_LOAD_U32(sp - 320) == sp && REX_LOAD_U32(sp - 512) == sp - 320 &&
                REX_LOAD_U32(sp - 328) == ctx.lr && REX_LOAD_U64(sp + 48) == ctx.r7.u64 &&
                REX_LOAD_U64(sp + 56) == ctx.r8.u64);
        }
#endif
        visit_light_area(ctx, base, scene, output, false);
        previous_miss = false;
        return true;
    }
#ifdef NG2_NX_SMOKE
    if (ng2::nx::CompareNative()) {
        static thread_local uint64_t checks;
        PPCContext ref;
        std::memcpy(&ref, &ctx, sizeof(ctx));
        ref.r4.s64 = ref.r1.s64 + 320;
        const bool saved = REX_LOAD_U32(sp - 320) == sp &&
            REX_LOAD_U32(sp - 512) == sp - 320 && REX_LOAD_U32(sp - 328) == 0x82327248 &&
            REX_LOAD_U64(sp + 48) == ctx.r7.u64 && REX_LOAD_U64(sp + 56) == ctx.r8.u64;
        const bool missed = query_light_area(ref, base, sphere);
        ng2::nx::Compared("light-area-miss", checks, saved && missed &&
            !std::memcmp(&ref, &ctx, sizeof(ctx)));
    }
#endif
    return true;
}
'''


def area_walk(loop, first):
    # A hit or generic dispatch can change the list, bounds and stack.
    # Use the full prologue for its successor. On every path retain the
    # original reload of the list address, item pointer and signed count.
    begin = loop.index('// mr r7,')
    load = loop.index('// lwzx r5,r30,r11')
    call = loop.index('// bl 0x82327210')
    after = loop.index('// lwz r11,4(r28)')
    return f'''        bool previous_miss = false;
{loop[:begin]}{loop[load:call]}    if (previous_miss && try_next_light(ctx, base, sphere, r31, previous_miss))
        goto next_{first};
    {loop[begin:load]}    previous_miss = query_light_area(ctx, base, sphere);
next_{first}:
    {loop[after:]}'''


def forward_light_results(address, body):
    # The aligned stvx writes all four words in reverse lane order.
    # Keep every guest write and take the following lfs from the same
    # bit pattern. An unaligned stvx rounds down, so lfs must read RAM.
    # Only forward the broadcast distance. Keep the guest loads of the
    # falloff coefficients so even exceptional FP inputs follow TU3.
    offset = {'82328D98': 80, '82327B88': -32}.get(address)
    if offset is None:
        return body
    load = f'temp.u32 = REX_LOAD_U32(ctx.r1.u32 + {offset});'
    return replace_once(body, load, f'if (!(ctx.r1.u32 & 15)) temp.u32 = ctx.v0.u32[3];\n\telse {load}')


def reuse_light_distance(address, body):
    # The sphere test leaves its center, query and broadcast squared distance
    # in v11, v13 and v0. The falloff routines use different source addresses.
    # Compare both actual XYZ inputs, even for adjacent lights of the same type.
    prologue = 'REX_FUNC_PROLOGUE();'
    if address == '82328D98':
        body = replace_once(body, prologue, prologue + '\n    bank.distanceReady = false;')
        compare = '// fcmpu cr6,f13,f0'
        return replace_once(body, compare, '''bank.distanceReady = !(ctx.r1.u32 & 15) &&
        (ctx.v0.u32[3] & 0x7f800000u) != 0x7f800000u;
    ''' + compare)
    if address != '82327B88':
        return body
    body = replace_once(body, prologue, prologue + '''
    const auto distance = ctx.v0;
    const auto center = vld1q_u32(ctx.v11.u32);
    const auto query = vld1q_u32(ctx.v13.u32);''')
    subtract = '// vsubfp v0,v12,v0'
    body = replace_once(body, subtract, '''const auto different = vorrq_u32(
        veorq_u32(center, vld1q_u32(ctx.v12.u32)), veorq_u32(query, vld1q_u32(ctx.v0.u32)));
    // vmsum3fp128 ignores lane 0 (W). Keep the guest subtract, stores and FP mode.
    const bool reuse = bank.distanceReady && !vmaxvq_u32(vsetq_lane_u32(0, different, 0));
    ''' + subtract)
    dot = ('simde_mm_store_ps(ctx.v0.f32, simde_mm_dp_ps(simde_mm_load_ps(ctx.v0.f32), '
           'simde_mm_load_ps(ctx.v0.f32), 0xEF));')
    return replace_once(body, dot, '''if (reuse) {
#ifdef NG2_NX_SMOKE
        if (ng2::nx::CompareNative()) {
            static thread_local uint64_t checks;
            ''' + dot + '''
            ng2::nx::Compared("light-distance", checks, !std::memcmp(ctx.v0.u32, distance.u32, 16));
        }
#endif
        ctx.v0 = distance;
    } else ''' + dot)


def light_items(text, code):
    # Enter only when at least one light passed the outer area check. Keep
    # the sphere test, falloff and ranked insertion together, including all
    # stack writes. The list can change during a callback or recursion.
    begin = text.index('// li r31,0')
    end = text.index('loc_82327354:')
    loop = text[begin:end]
    items = {addr: reuse_light_distance(addr, forward_light_results(addr, fold_modes(addr, code[addr])))
             for addr in ITEMS}
    reg = re.compile(r'\bctx\.(lr|[rfv]\d+)\b')
    registers = sorted(set(reg.findall(loop + ''.join(items.values()))))

    def route(call):
        addr = call[1]
        if addr == '82328D98':
            # The recursive area walk may never enter the standalone
            # sphere test. Sample its real inputs at the fused call site.
            # Use the checked standalone path as the reference, including
            # its comparison with the original PPC code. Type 5 can call
            # guest code, so it must execute exactly once.
            return '''{
#ifdef NG2_NX_SMOKE
        static thread_local uint64_t samples;
        if (ng2::nx::CompareNative() && !(bank.r1.u32 & 15) &&
            REX_LOAD_U32(bank.r3.u32) != 5 && (++samples <= 128 || !(samples % 128))) {
            bank.save(ctx);
            VerifyRenderMath<112, 0, 0>(ctx, base, sub_82328D98,
                [&bank](PPCContext& state, uint8_t* memory) {
                    light_82328D98(state, bank, memory);
                    bank.save(state);
                }, "light-sphere-fused");
        } else
#endif
        light_82328D98(ctx, bank, base);
    }'''
        if addr in items:
            return f'light_{addr}(ctx, bank, base);'
        return f'bank.save(ctx); {call[0]} bank.load(ctx);'

    def local(body):
        body = reg.sub(r'bank.\1', body)
        return re.sub(r'sub_([0-9A-F]{8})\(ctx, base\);', route, body)

    # Private to this walk. Neither load nor save extends the guest context.
    result = [replace_once(register_bank('LightBank', registers), 'struct LightBank {',
                           'struct LightBank {\n    bool distanceReady = false;')]
    for addr, body in items.items():
        result.append(f'''{INLINE} light_{addr}(PPCContext& ctx, LightBank& bank, uint8_t* base) {{
{local(body)}
}}''')
    result.append(text[:begin] + '''{
    LightBank bank;
    bank.load(ctx);
''' + local(loop) + '''    bank.save(ctx);
}
''' + text[end:])
    return '\n'.join(result)


def lighting_queries(parts):
    code = {}
    for (address, digest), part in zip(EXPECTED.items(), parts, strict=True):
        body = part.read_text().split(f'DEFINE_REX_FUNC(sub_{address}) {{', 1)[1].split('\n}', 1)[0]
        if sha256(''.join(body.split()).encode()).hexdigest()[:16] != digest:
            raise ValueError(f'review changed TU3 light area function {address}')
        code[address] = body
    calls = set(re.findall(r'\bsub_[0-9A-F]+(?=\(ctx, base\);)', '\n'.join(code.values())))
    out = ['#if defined(__aarch64__) && !defined(REX_GUEST_ACCESSES_VOLATILE)']
    out.extend(f'DECLARE_REX_FUNC({fn});' for fn in sorted(calls | {'sub_' + a for a in LOOPS}))
    out.append(light_items(helpers(code['82327210']), code))
    for addr, (first, after, reg) in LOOPS.items():
        body = code[addr]
        start, end = (body.index(f'loc_{label}:') for label in (first, after))
        loop = area_walk(body[start:end], first)
        # The two big-endian doublewords are invariant local registers.
        # Reload all child pointers, counts, types and extents on each visit.
        out.append(f'''REX_EXTERN(sub_{addr}) {{
    if (!ng2::nx::NativeEnabled() || (ctx.r1.u32 & 15) ||
        ctx.r1.u32 < 0x10600 || ctx.r1.u32 > 0x9fffffc0u) {{
        __imp__sub_{addr}(ctx, base);
        return;
    }}
{body[:start]}    {{
        const uint64x2_t words = {{r{reg}.u64, r{reg + 1}.u64}};
        const auto sphere = vreinterpretq_f32_u32(vrev64q_u32(vreinterpretq_u32_u64(words)));
{loop}    }}
{body[end:]}
}}''')
    out.append('#endif')
    return '\n'.join(out)
