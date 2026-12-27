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
}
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
        ng2::nx::ResetRenderPool(REX_RAW_ADDR(ctx.r10.u32));
        r11.s64 = ctx.r10.s64 + ng2::nx::poolStride + ng2::nx::poolField;
    }}
#endif
'''
    return replace_once(body, marker, prefix + marker)


def fold_modes(address, body):
    if address == '82327B88':
        # vspltisw v11,1 followed by vcfsx v11,v11,1 is exactly 0.5f in
        # every lane. Keep the scalar FP mode through the intervening store.
        a = body.index('// vcfsx v11,v11,1')
        b = body.index('// stw r11,-24(r1)', a)
        body = body[:a] + 'simde_mm_store_ps(ctx.v11.f32, simde_mm_set1_ps(0.5f));\n\t' + body[b:]
        return replace_once(body, '// lfs f12,-11524(r9)\n\tctx.fpscr.disableFlushModeUnconditional();',
                            '// lfs f12,-11524(r9)')
    if address == '82328D98':
        # f0 is independent of the vector subtraction. Square it in the
        # scalar mode already selected by fadds. Keep vsub and vmsum
        # together, with the original flush mode and operand order.
        square = 'f0.f64 = double(float(f0.f64 * f0.f64));'
        middle = ('// fmuls f0,f0,f0\n\tctx.fpscr.disableFlushModeUnconditional();\n\t'
                  + square + '\n\t// vmsum3fp128 v0,v0,v0\n\tctx.fpscr.enableFlushModeUnconditional();')
        body = replace_once(body, middle, '// vmsum3fp128 v0,v0,v0')
        return replace_once(body, '// vsubfp v0,v11,v0', square + '\n\t// vsubfp v0,v11,v0')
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


def render_routine(address, source):
    name = f'sub_{address}'
    body = source.read_text().split(f'DEFINE_REX_FUNC({name}) {{', 1)[1].split('\n}', 1)[0]
    if sha256(''.join(body.split()).encode()).hexdigest()[:16] != EXPECTED[address]:
        raise ValueError(f'review changed TU3 render function {name}')
    calls = sorted(set(re.findall(r'\b(sub_[A-F0-9]+)\(ctx, base\);', body)))
    decl = '\n'.join(f'DECLARE_REX_FUNC({call});' for call in [name, *calls])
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
