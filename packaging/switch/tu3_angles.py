"""Keep the TU3 axis rotation polynomial and its caller in one register bank."""
from hashlib import sha256
import re

from tu3_render import replace_once
from tu3_states import register_bank

AXES = ('822F6410', '822F64C0', '822F6570')
EXPECTED = {
    '822F6410': '2f31ad51af042e0d', '822F64C0': '8b250963717bdc30',
    '822F6570': '96b7a1f047cadc9b', '822F6620': 'd40dcfad0c22e80e',
}


def polynomial(body):
    # All three callers supply the same two outputs at sp+80 and sp+84.
    # Only change stores overwritten before return, in the private 96 bytes
    # below sp. The caller guards stack alignment and excludes TU3 data.
    body = replace_once(body, 'REX_STORE_U32(ctx.r1.u32 + -96, temp.u32);',
                        'const uint32_t angle = temp.u32;')
    body = replace_once(body, 'REX_STORE_U32(ctx.r1.u32 + -80, temp.u32);',
                        'const float unit = temp.f32;')
    start = body.index('// lwz r11,-96(r1)')
    end = body.index('// fadds f12,f13,f1', start)
    sign = body[start:end].replace('REX_LOAD_U32(ctx.r1.u32 + -96)', 'angle', 1)
    sign = replace_once(sign, 'REX_STORE_U32(ctx.r1.u32 + -96, r11.u32);', '')
    sign = replace_once(sign, 'REX_LOAD_U32(ctx.r1.u32 + -96)', 'r11.u32')
    body = body[:start] + sign + body[end:]
    start = body.index('// stfiwx f13,0,r9')
    end = body.index('// fcfid f13,f13', start)
    body = body[:start] + 'ctx.f13.s64 = ctx.f13.s32;\n\t' + body[end:]
    for offset, name in ((76, 'u'), (72, 'u2'), (68, 'u3')):
        body = replace_once(body, f'REX_STORE_U32(ctx.r1.u32 + -{offset}, temp.u32);',
                            f'const float {name} = temp.f32;')
    start = body.index('// lvx128 v13,r0,r11', body.index('const float u3'))
    end = body.index('// addi r11,r1,-32', start)
    body = body[:start] + (
        'simde_mm_store_ps(ctx.v13.f32, simde_mm_set_ps(unit, u, u2, u3));\n\t') + body[end:]
    # Each VMX result is broadcast. Keep all six final stack vectors but
    # forward their first guest words directly into the scalar reductions.
    for part in ('first', 'second'):
        site = body.index('// stvx128 v7,r0,r11')
        body = body[:site] + f'const float {part} = ctx.v7.f32[3];\n\t' + body[site:].replace(
            '// stvx128 v7,r0,r11', '// store broadcast', 1)
    for offset, value in ((80, 'ctx.v0.f32[3]'), (96, 'ctx.v11.f32[3]'),
                          (48, 'ctx.v13.f32[3]'), (64, 'ctx.v12.f32[3]'),
                          (32, 'first'), (16, 'second')):
        body = replace_once(body, f'temp.u32 = REX_LOAD_U32(ctx.r1.u32 + -{offset});',
                            f'temp.f32 = {value};')
    return body


def axis_rotations(parts):
    code = {}
    for (address, digest), part in zip(EXPECTED.items(), parts, strict=True):
        body = part.read_text().split(f'DEFINE_REX_FUNC(sub_{address}) {{', 1)[1].split('\n}', 1)[0]
        if sha256(''.join(body.split()).encode()).hexdigest()[:16] != digest:
            raise ValueError(f'review changed TU3 axis routine {address}')
        code[address] = body
    reg = re.compile(r'\bctx\.(lr|[rfv]\d+)\b')
    fields = sorted(set(reg.findall(''.join(code.values()))))
    trig = reg.sub(r'bank.\1', polynomial(code['822F6620']))
    out = ['#if defined(__aarch64__) && !defined(REX_GUEST_ACCESSES_VOLATILE)',
           register_bank('AngleBank', fields), '''
static inline __attribute__((always_inline)) void axis_polynomial(
    PPCContext& ctx, AngleBank& bank, uint8_t* base) {
''' + trig + '\n}']
    for addr in AXES:
        body = reg.sub(r'bank.\1', code[addr])
        body = replace_once(body, 'sub_822F6620(ctx, base);', 'axis_polynomial(ctx, bank, base);')
        body = replace_once(body, 'return;', 'bank.save(ctx); return;')
        out.append(f'''
DECLARE_REX_FUNC(sub_{addr});
static REX_FUNC(axis_{addr}) {{
    AngleBank bank;
    bank.load(ctx);
{body}
}}
REX_EXTERN(sub_{addr}) {{
    // The scalar and VMX parts switch FP flush modes. Instruction
    // scheduling across that switch can change subnormal powers left
    // in guest registers even when the final matrix is unchanged.
    // Keep zero and 1/32 <= |angle| <= 6 radians, away from both zero
    // and the next zero of the range reduction at 2*pi.
    const uint64_t magnitude = ctx.f1.u64 & 0x7fffffffffffffffull;
    if (!ng2::nx::NativeEnabled() || (ctx.r1.u32 & 15) ||
        ctx.r1.u32 < 0x100e0u || ctx.r1.u32 >= 0x80000000u ||
        (ctx.fpscr.getcsr() & (3u << 22)) ||
        (magnitude && (magnitude < 0x3fa0000000000000ull ||
                       magnitude > 0x4018000000000000ull))) {{
        __imp__sub_{addr}(ctx, base);
        return;
    }}
#ifdef NG2_NX_SMOKE
    if (ng2::nx::CompareNative() && !(ctx.r3.u32 & 15)) {{
        static thread_local uint64_t calls;
        if (++calls <= 256 || !(calls % 64)) {{
            VerifyRenderMath<208, 0, 64>(ctx, base, __imp__sub_{addr}, axis_{addr}, "axis-{addr}");
            return;
        }}
    }}
#endif
    axis_{addr}(ctx, base);
}}''')
    out.append('#endif')
    return '\n'.join(out)
