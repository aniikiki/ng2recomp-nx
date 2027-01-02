"""Specialize only the audited TU3 render-thread functions in the NX build."""
from hashlib import sha256
import re

# The checks include emitted C++ as well as PPC instructions. A different
# generator can change the live registers or the guest addresses written.
EXPECTED = {
    '822F0758': 'bde7656cfce82b7a',
    '822F07C8': 'a2ee90dc3f358198',
    '822F09D8': '01b5ebdf414d5400',
    '82324AD0': 'ff31001d7e59975f',
    '82328D98': 'b3d8af3e401efe9f',
    '82327B88': '033c0cf44281f07a',
    '8231D720': '282b9c3f67a1ecfe',
    '8232AB30': '538d0e3aab81b965',
    '8232AEE8': 'c2c9eb5d07a1311e',
    '8232B020': 'bb7abda4a45fb2d2',
    '822F02E8': 'c32470b032a5cf4b',
    '8399E140': '93ecfcea19c87395',
    '837548F0': '2dd73595101e963b',
    '822F4508': 'f2071426829d511d',
    '837E1778': '6519bc1d10057b86',
}
# Audit the allocators, initializers and the section lookup folded into 822F4508.
POOL_AUDIT = {'8232AEE8', '8232B020', '822F02E8', '8399E140', '837E1778'}
# Stack below r1, bytes in caller's parameter area, bytes written at r3.
WRITES = {
    '82324AD0': (80, 0, 16),
    '82328D98': (112, 0, 0),
    '82327B88': (48, 48, 0),
    '8231D720': (64, 0, 32),
}


def replace_once(text, before, after):
    if text.count(before) != 1:
        raise ValueError('unexpected TU3 render instruction sequence')
    return text.replace(before, after)


def pool_reset(address, body):
    # Let the generated code keep the last iteration. It sets CR6, r11
    # and r8 (or r9) to precisely the same values as the original loop.
    label = {'822F0758': '822F0778', '822F07C8': '822F07E8', '822F09D8': '822F0A94'}[address]
    marker = f'loc_{label}:'
    prefix = f'''#if defined(__aarch64__) && !defined(REX_GUEST_ACCESSES_VOLATILE)
    if (ng2::nx::NativeEnabled()) {{
        const auto first = ng2::nx::renderPool.begin(ctx.r10.u32);
        auto* records = REX_RAW_ADDR(ctx.r10.u32);
#ifdef NG2_NX_SMOKE
        if (first > 1 && ng2::nx::CompareNative()) {{
            static thread_local uint64_t checked;
            ng2::nx::Compared("pool-{address}", checked, ng2::nx::PoolPrefixClear(records, first));
        }}
#endif
        ng2::nx::ResetRenderPool(records, first);
        ng2::nx::renderPool.swept(ctx.r10.u32);
        r11.s64 = ctx.r10.s64 + ng2::nx::poolStride + ng2::nx::poolField;
    }}
#endif
'''
    return replace_once(body, marker, prefix + marker)


def forward_light_mask(body, vector, source):
    # The audited sphere and falloff routines store {0, 0, 0, ~0} in guest
    # order before each of these lvx instructions. No intervening guest write
    # overlaps that slot. Preserve every stack store and the original load
    # when lvx rounds down to a different address.
    dest = f'(simde__m128i*)ctx.v{vector}.u8'
    address = 'ctx.r8' if source == 8 else 'r11'
    site = f'// lvx128 v{vector},r0,r{source}\n\tea = ({address}.u32) & ~0xF;'
    load = (f'simde_mm_store_si128({dest}, simde_mm_shuffle_epi8('
            'simde_mm_load_si128((simde__m128i*)REX_RAW_ADDR(ea)), '
            'simde_mm_load_si128((simde__m128i*)VectorMaskL)));')
    return replace_once(body, site + '\n\t' + load, f'''{site}
#if defined(__aarch64__) && !defined(REX_GUEST_ACCESSES_VOLATILE)
    if (!({address}.u32 & 15)) {{
        simde_mm_store_si128({dest}, simde_mm_set_epi32(0, 0, 0, -1));
    }} else
#endif
    {{
        {load}
    }}''')


def light_modes(body, center):
    # Only the two pinned light kernels have a single straight-line VMX
    # interval bracketed by scalar arithmetic. Use the actual selected
    # lanes, including the result of the guest's unaligned mask path.
    begin = 'ctx.fpscr.enableFlushModeUnconditional();'
    end = 'ctx.fpscr.disableFlushModeUnconditional();'
    middle = body.split(begin, 1)[1].split(end, 1)[0]
    if 'goto ' in middle or '(ctx, base)' in middle or 'ctx.fpscr.' in middle:
        raise ValueError('review light distance control flow')
    body = replace_once(body, begin, f'''{{
    const bool flush = !ng2::nx::RegularLightInputs(ctx.v0.u32, ctx.v{center}.u32);
    if (flush) {begin}''')
    return replace_once(body, end, f'''if (flush) {end}
    }}''')


def fold_modes(address, body):
    if address == '82327B88':
        for vector in (8, 5, 9):
            body = forward_light_mask(body, vector, 11)
        # vspltisw v11,1 followed by vcfsx v11,v11,1 is exactly 0.5f in
        # every lane. Keep the scalar FP mode through the intervening store.
        a = body.index('// vcfsx v11,v11,1')
        b = body.index('// stw r11,-24(r1)', a)
        body = body[:a] + 'simde_mm_store_ps(ctx.v11.f32, simde_mm_set1_ps(0.5f));\n\t' + body[b:]
        body = replace_once(body, '// lfs f12,-11524(r9)\n\tctx.fpscr.disableFlushModeUnconditional();',
                            '// lfs f12,-11524(r9)')
        return light_modes(body, 12)
    if address == '82328D98':
        body = forward_light_mask(body, 12, 8)
        # f0 is independent of the vector subtraction. Square it in the
        # scalar mode already selected by fadds. Keep vsub and vmsum
        # together, with the original flush mode and operand order.
        square = 'f0.f64 = double(float(f0.f64 * f0.f64));'
        middle = ('// fmuls f0,f0,f0\n\tctx.fpscr.disableFlushModeUnconditional();\n\t'
                  + square + '\n\t// vmsum3fp128 v0,v0,v0\n\tctx.fpscr.enableFlushModeUnconditional();')
        body = replace_once(body, middle, '// vmsum3fp128 v0,v0,v0')
        body = replace_once(body, '// vsubfp v0,v11,v0', square + '\n\t// vsubfp v0,v11,v0')
        return light_modes(body, 11)
    return body


def local_math(address, body):
    body = fold_modes(address, body)
    pattern = r'\bctx\.([rvf]\d+)\b'
    regs = sorted(set(re.findall(pattern, body)))
    enter = '\n'.join(f'    auto local_{r} = ctx.{r};' for r in regs)
    save = '\n'.join(f'        ctx.{r} = local_{r};' for r in regs)
    body = re.sub(pattern, r'local_\1', body)
    if address == '82328D98':
        # The type-5 case is the sole nested call. Publish the caller's
        # registers before entry and reload the actual callee outputs.
        call = 'sub_82327CA8(ctx, base);'
        reloads = '\n'.join(f'    local_{r} = ctx.{r};' for r in regs)
        body = replace_once(body, call, 'save();\n    ' + call + '\n' + reloads)
    elif 'ctx, base' in body or 'REX_CALL' in body:
        raise ValueError(f'unexpected nested call in {address}')
    body = body.replace('return;', '{ save(); return; }')
    return f'''{enter}
    auto save = [&] {{
{save}
    }};
{body}'''


def section_lookup():
    # The nested lookup consumes only guest memory. Its final r7 and
    # r8 are still visible to the caller when the ID table is empty.
    return '''    REX_FUNC_PROLOGUE();
    // Resolve the type-16 section and then look up its first matching ID.
    // Keep both scans in guest order. A table can contain duplicate IDs.
    const uint32_t sp = ctx.r1.u32;
    REX_STORE_U32(sp - 8, uint32_t(ctx.lr));
    REX_STORE_U32(sp - 96, sp);
    ctx.r1.u32 = sp - 96;
    const uint32_t owner = ctx.r3.u32;
    uint32_t entry = 0;
    if (REX_LOAD_U32(owner + 20) > 1) {
        const uint32_t items = REX_LOAD_U32(owner + 32);
        entry = REX_LOAD_U32(items + 4);
    }
    const uint32_t handle = REX_LOAD_U32(entry);
    ctx.lr = 0x822F4538;
    const uint32_t root = REX_LOAD_U32(handle);
    uint64_t cursor = uint64_t(root) + REX_LOAD_U32(root + 20) + 12;
    const uint32_t end = REX_LOAD_U32(uint32_t(cursor) + 4);
    uint32_t section = 0;
    if (end > 3) {
        cursor += 44;
        uint32_t type;
        for (uint32_t i = 3; i < end; ++i, cursor += 4) {
            type = REX_LOAD_U32(uint32_t(cursor));
            if (type == 16) {
                section = root + REX_LOAD_U32(root + i * 16 + 20) + 12;
                break;
            }
        }
        ctx.r7.u64 = type;
    }
    const uint32_t count = REX_LOAD_U32(section + 20);
    uint32_t found = 0, index = 0;
    if (int32_t(count) > 0) {
        const uint32_t table = REX_LOAD_U32(section + 32);
        const uint32_t wanted = ctx.r4.u32;
        do {
            const uint32_t item = REX_LOAD_U32(table + index * 4);
            cursor = REX_LOAD_U16(item + 64);
            if (cursor == wanted) {
                found = item;
                break;
            }
        } while (++index < count);
    }
    ctx.r3.u64 = found;
    ctx.r8.u64 = cursor;
    ctx.r9.u64 = count;
    ctx.r10.u64 = index;
    ctx.r1.s64 += 96;
    ctx.lr = REX_LOAD_U32(ctx.r1.u32 - 8);'''


def table_copy(body):
    # All three loops start with r11 = 0. The flipped side in r31 stays
    # live across the callbacks. Retain the original loops on invalid sides.
    for label in ('83754AD0', '83754DC0', '83755078'):
        start = body.index(f'loc_{label}:')
        end = body.index('\n', body.index(f'goto loc_{label};', start))
        body = body[:start] + f'''    if (r31.u64 <= 1) {{
        REX_LABEL_BARRIER();
        ng2::nx::PublishRenderRows(ctx, base, r28.u32);
        r11.s64 = 64;
        cr6.compare<int32_t>(r11.s32, 64, xer);
        ctr.u64 = 0;
    }} else {{
{body[start:end]}
    }}''' + body[end:]
    start = body.index('loc_8375523C:')
    end = body.index('\n', body.index('goto loc_8375523C;', start))
    return body[:start] + '''    // Copy each adjacent flag pair in the 320 fixed-stride records.
    REX_LABEL_BARRIER();
    for (unsigned i = 0; i < 320; ++i) {
        auto* dst = REX_RAW_ADDR(ctx.r10.u32 + i * 112);
        std::memcpy(dst, dst - 2, 2);
    }
    ctx.r5.u64 = REX_LOAD_U8(ctx.r10.u32 + 319 * 112 - 2);
    ctx.r4.u64 = REX_LOAD_U8(ctx.r10.u32 + 319 * 112 - 1);
    ctx.r9.u64 = 0;
    cr6.compare<uint32_t>(ctx.r9.u32, 0, xer);
    ctx.r10.u64 += 320 * 112;''' + body[end:]


def render_routine(address, source):
    name = f'sub_{address}'
    body = source.read_text().split(f'DEFINE_REX_FUNC({name}) {{', 1)[1].split('\n}', 1)[0]
    if sha256(''.join(body.split()).encode()).hexdigest()[:16] != EXPECTED[address]:
        raise ValueError(f'review changed TU3 render function {name}')
    if address in POOL_AUDIT:
        return ''
    if address == '8232AB30':
        return f'''DECLARE_REX_FUNC({name});
REX_EXTERN({name}) {{
    ng2::nx::renderPool.claim(ctx.r3.u32);
    __imp__{name}(ctx, base);
}}
'''
    calls = sorted(set(re.findall(r'\b(sub_[A-F0-9]+)\(ctx, base\);', body)))
    decl = '\n'.join(f'DECLARE_REX_FUNC({call});' for call in [name, *calls])
    if address == '837548F0':
        return f'''{decl}
REX_EXTERN(nx_{name}) {{
#ifdef REX_GUEST_ACCESSES_VOLATILE
    __imp__{name}(ctx, base);
#else
{table_copy(body)}
#endif
}}
'''
    if address == '822F4508':
        return f'''{decl}
static REX_FUNC(render_{name}) {{
{section_lookup()}
}}
REX_EXTERN({name}) {{
#ifdef REX_GUEST_ACCESSES_VOLATILE
    __imp__{name}(ctx, base);
#else
    if (!ng2::nx::NativeEnabled()) {{ __imp__{name}(ctx, base); return; }}
#ifdef NG2_NX_SMOKE
    if (ng2::nx::CompareNative()) {{
        static thread_local uint64_t calls;
        if (++calls <= 128 || !(calls % 128)) {{
            VerifyRenderMath<96, 0, 0>(
                ctx, base, __imp__{name}, render_{name}, "render-{address}");
            return;
        }}
    }}
#endif
    render_{name}(ctx, base);
#endif
}}
'''
    if address not in WRITES:
        return f'{decl}\nREX_EXTERN({name}) {{\n{pool_reset(address, body)}\n}}\n'

    below, above, output = WRITES[address]
    # Do not run the type-5 guest callback twice in a validation run.
    guard = ' && REX_LOAD_U32(ctx.r3.u32) != 5' if address == '82328D98' else ''
    return f'''
{decl}
static REX_FUNC(render_{name}) {{
{local_math(address, body)}
}}
REX_EXTERN({name}) {{
#ifdef NG2_NX_SMOKE
    if (!ng2::nx::NativeEnabled()) {{ __imp__{name}(ctx, base); return; }}
    if (ng2::nx::CompareNative() && !(ctx.r1.u32 & 15)
        && (!{output} || !(ctx.r3.u32 & 15)){guard}) {{
        static thread_local uint64_t calls;
        if (++calls <= 128 || !(calls % 128)) {{
            VerifyRenderMath<{below}, {above}, {output}>(
                ctx, base, __imp__{name}, render_{name}, "render-{address}");
            return;
        }}
    }}
#endif
    render_{name}(ctx, base);
}}
'''
