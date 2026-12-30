"""TU3 world bounds update and its inline inverse transform."""
from hashlib import sha256
import re

from native_vmx import PERMUTE
from tu3_states import INLINE, register_bank


EXPECTED = {'82473A60': '0e750ce708f5b28c', '823D2930': 'e9f90b20a5b4ee9c'}
REG = re.compile(r'\bctx\.([rvf]\d+|lr)\b')

# Keep both operations separate and pin their operand order. The original
# Switch objects choose different first operands for the middle and last
# adds. Reversing one can select a different NaN when both inputs are NaNs.
VECTOR_OPS = '''
static inline float32x4_t bounds_product(float32x4_t a, float32x4_t b) {
    float32x4_t result;
    __asm__("fmul %0.4s, %1.4s, %2.4s" : "=w"(result) : "w"(a), "w"(b));
    return result;
}
static inline float32x4_t bounds_add(float32x4_t a, float32x4_t b) {
    float32x4_t result;
    __asm__("fadd %0.4s, %1.4s, %2.4s" : "=w"(result) : "w"(a), "w"(b));
    return result;
}
'''


def transform(body, address):
    # For each audited instruction, specify dst, multiplicands, addend
    # (if any) and whether the addend precedes the product.
    ops = {'82473A60': [(12, 11, 12, None, False), (0, 10, 0, 12, False), (0, 9, 13, 0, True)],
           '823D2930': [(9, 11, 9, 10, False), (9, 12, 8, 9, True), (0, 13, 0, 9, False)]}[address]
    rows = iter(ops)

    def read(i):
        return f'vld1q_f32(bank.v{i}.f32)'

    def emit(_):
        dst, a, b, c, first = next(rows)
        result = f'bounds_product({read(a)}, {read(b)})'
        if c is not None:
            left, right = (read(c), result) if first else (result, read(c))
            result = f'bounds_add({left}, {right})'
        return f'    vst1q_f32(bank.v{dst}.f32, {result});'

    body, n = re.subn(r'\tsimde_mm_store_ps\(bank\.v\d+\.f32, .*simde_mm_mul_ps.*', emit, body)
    if n != len(ops):
        raise ValueError(f'unexpected matrix transform in {address}')
    return body


def fixed_loops(body):
    # The integer loops copy eight doublewords and must keep their read /
    # write order even for overlapping guest buffers. The VMX loop works
    # on eight disjoint 16-byte slots in this invocation's stack frame.
    for name in ('823D2F78', '823D2F9C', '823D2FDC', '823D3004'):
        label = 'loc_' + name
        begin = body.index(label + ':')
        end = body.index('\n', body.index('goto ' + label + ';', begin))
        if body.count(label) != 2:
            raise ValueError(f'unexpected branch to {label}')
        loop = body[body.index('\n', begin):body.rfind('\n', begin, end)]
        if name == '823D2F9C':
            loop = loop.replace('REX_LABEL_BARRIER();', '')
        body = body[:begin] + '\n#pragma GCC unroll 8\n\tfor (int i = 0; i < 8; ++i) {' + loop + '\n\t}' + body[end:]
    return body


def corners(body):
    # The six initial stores have already happened. Fold XYZ together in
    # original point order. Ordered selects retain the earlier signed zero
    # on ties and leave the previous value in place for unordered pairs.
    # The tail overwrites f0, f12, f13, and CR6 before their next use.
    start = body.index('loc_823D305C:')
    end = body.index('// stfs f11,152(r9)', start)
    return body[:start] + '''
    {
        ctx.fpscr.disableFlushMode();
        float32x4_t lo = {float(ctx.f6.f64), float(ctx.f7.f64), float(ctx.f8.f64), 0};
        auto hi = lo;
        for (unsigned i = 1; i < 8; ++i) {
            auto p = REX_RAW_ADDR(ctx.r1.u32 + 160 + i * 16);
            auto point = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(p)));
            lo = vbslq_f32(vcgtq_f32(lo, point), point, lo);
            hi = vbslq_f32(vcltq_f32(hi, point), point, hi);
        }
        ctx.f6.f64 = double(lo[0]);
        ctx.f7.f64 = double(lo[1]);
        ctx.f8.f64 = double(lo[2]);
        ctx.f9.f64 = double(hi[0]);
        ctx.f10.f64 = double(hi[1]);
        ctx.f11.f64 = double(hi[2]);
        ctx.r10.s64 = 0;
        r11.s64 += 112;
    }
    ''' + body[end:]


def bounds_update(parts):
    code = {}
    for (addr, digest), part in zip(EXPECTED.items(), parts, strict=True):
        body = part.read_text().split(f'DEFINE_REX_FUNC(sub_{addr}) {{', 1)[1].split('\n}', 1)[0]
        if sha256(''.join(body.split()).encode()).hexdigest()[:16] != digest:
            raise ValueError(f'review changed TU3 bounds function {addr}')
        code[addr] = body
    code['823D2930'] = corners(fixed_loops(code['823D2930']))
    fields = sorted(set(REG.findall('\n'.join(code.values()))))
    out = ['#if defined(__aarch64__) && !defined(REX_GUEST_ACCESSES_VOLATILE)',
           'DECLARE_REX_FUNC(sub_823D2930);', 'DECLARE_REX_FUNC(sub_823B8D78);',
           VECTOR_OPS, register_bank('BoundsBank', fields)]
    for addr, body in code.items():
        body = PERMUTE.sub(r'ng2::nx::ReverseVmx(\1)', body)
        body = transform(REG.sub(r'bank.\1', body), addr)
        body = body.replace('sub_82473A60(ctx, base);', 'bounds_82473A60(ctx, bank, base);')
        # This callback may observe and change the entire guest state.
        call = 'sub_823B8D78(ctx, base);'
        body = body.replace(call, f'bank.save(ctx); {call} bank.load(ctx);')
        out.append(f'{INLINE} bounds_{addr}(PPCContext& ctx, BoundsBank& bank, uint8_t* base) {{\n{body}\n}}')
    out.append('''
REX_EXTERN(sub_823D2930) {
    if (!ng2::nx::NativeEnabled() || (ctx.r1.u32 & 15) ||
        ctx.r1.u32 < 0x10400 || ctx.r1.u32 > 0x9fffffc0u) {
        __imp__sub_823D2930(ctx, base);
        return;
    }
    BoundsBank bank;
    bank.load(ctx);
    bounds_823D2930(ctx, bank, base);
    bank.save(ctx);
}
#endif''')
    return '\n'.join(out)
