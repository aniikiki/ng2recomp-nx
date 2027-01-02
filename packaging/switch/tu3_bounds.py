"""TU3 world bounds update and its inline inverse transform."""
from hashlib import sha256
import re

from native_vmx import PERMUTE
from tu3_states import INLINE, register_bank


EXPECTED = {'82473A60': '0e750ce708f5b28c', '823D2930': 'e9f90b20a5b4ee9c',
            '823C08D8': '0e69527541a51437', '823C26E0': '4ba1a28d5b9416d1',
            '823C0F10': '44abd7b21fc7d916'}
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


def collision_tree(walk, clip):
    """Fuse the node bounds and segment test. Keep triangle calls and child order."""
    split = walk.index('// cmpwi cr6,r3,0')
    original = walk[:split]
    rest = walk[split:]
    # The scalar is loaded as float, widened, then immediately narrowed and
    # splatted. A normal input survives this round trip in every rounding mode.
    # Preserve the guest conversion for denormals, infinities and NaNs.
    setup = original[:original.index('ctx.fpscr.disableFlushMode();')] + '''
    temp.u32 = REX_LOAD_U32(r11.u32 + -13276);
    if (uint32_t(((temp.u32 >> 23) & 255) - 1) >= 254) [[unlikely]] {
        ctx.fpscr.disableFlushMode();
        f0.f64 = double(temp.f32);
        temp.f32 = float(f0.f64);
    }
    ''' + original[original.index('// lvx128 v13,r0,r31'):original.index('// stfs f0,80(r1)')]
    setup += '''
    REX_STORE_U32(ctx.r1.u32 + 80, temp.u32);
    ctx.fpscr.enableFlushMode();
    ''' + original[original.index('simde_mm_store_ps(ctx.v13.f32'):original.index('// lvlx v12,0,r11')]
    setup += '''
    simde_mm_store_si128((simde__m128i*)ctx.v12.u32, simde_mm_set1_epi32(temp.s32));
    r11.s64 = ctx.r1.s64 + 96;
    ''' + original[original.index('// vmulfp128'):original.index('sub_823C26E0(ctx, base);')]
    # Both stack vectors still have to be written. They are the two inputs
    # to the segment test and are still live when a triangle is queried.
    head = clip[:clip.index('// lvx128 v12,r0,r4')] + '''
    ctx.v12 = ctx.v13;
    ctx.v10 = ctx.v0;
    ''' + clip[clip.index('// lis r11,-31498'):clip.index('// lvx128 v10,r4,r10')]
    head += clip[clip.index('// li r10,0'):clip.index('// lwz r8,-48(r1)')]
    # Each lane is either zero or all ones. The first nonzero lane and
    # the unsigned maximum give exactly the same zero-extended r8.
    head += '''
    ctx.r8.u64 = vmaxvq_u32(vld1q_u32(ctx.v10.u32));
    if (ctx.r8.u32) {
        ctx.r3.s64 = 0;
        return;
    }
    segment_detail(ctx, base);
    '''
    detail = clip[:clip.index('// li r10,16')] + 'r11.s64 = -1;\n' + clip[clip.index('// vsubfp v8,v11,v13'):]
    head = PERMUTE.sub(r'ng2::nx::ReverseVmx(\1)', head)
    setup = PERMUTE.sub(r'ng2::nx::ReverseVmx(\1)', setup)
    # The probe has no callbacks and writes only the stack. Verify its
    # complete PPC state and scratch area before any gameplay side effects.
    return f'''
DECLARE_REX_FUNC(sub_823C08D8);
DECLARE_REX_FUNC(sub_823C26E0);
DECLARE_REX_FUNC(sub_823C0358);
static void segment_detail(PPCContext& ctx, uint8_t* base) {{
    {detail}
}}
{INLINE} segment_bounds(PPCContext& ctx, uint8_t* base) {{
    {head}
}}
{INLINE} tree_probe(PPCContext& ctx, uint8_t* base) {{
    {setup}
    segment_bounds(ctx, base);
}}
#ifdef NG2_NX_SMOKE
static void verify_tree_probe(PPCContext& ctx, uint8_t* base) {{
    PPCContext expected;
    std::memcpy(&expected, &ctx, sizeof(ctx));
    uint8_t before[192], after[192];
    auto* scratch = REX_RAW_ADDR(ctx.r1.u32 - 288);
    const auto control = ctx.fpscr.getcsr();
    std::memcpy(before, scratch, sizeof(before));
    [&](PPCContext& ctx) {{
        {original}
    }}(expected);
    std::memcpy(after, scratch, sizeof(after));
    std::memcpy(scratch, before, sizeof(before));
    ctx.fpscr.setcsr(control);
    tree_probe(ctx, base);
    static thread_local uint64_t checks;
    ng2::nx::Compared("tree-probe", checks, !std::memcmp(&expected, &ctx, sizeof(ctx)) &&
                      !std::memcmp(after, scratch, sizeof(after)));
}}
#endif
REX_EXTERN(sub_823C08D8) {{
    if (!ng2::nx::NativeEnabled() || (ctx.r1.u32 & 15) ||
        ctx.r1.u32 < 0x10120 || ctx.r1.u32 >= 0xa0000000u) {{
        __imp__sub_823C08D8(ctx, base);
        return;
    }}
    {walk[:walk.index('// mflr r12')]}
    r31.u64 = ctx.r3.u64;
    r30.u64 = ctx.r4.u64;
#ifdef NG2_NX_SMOKE
    if (ng2::nx::CompareNative()) verify_tree_probe(ctx, base);
    else
#endif
    tree_probe(ctx, base);
    {rest}
}}
'''


def world_points(body):
    # The TU3 leaf copies the same matrix before transforming each
    # position and the normal. Collapse only the eight ld/std pairs.
    for label in ('823C0F20', '823C0F88', '823C0FF0', '823C1058', '823C10BC'):
        key = 'loc_' + label
        lo = body.index(key + ':')
        hi = body.index('\n', body.index('goto ' + key + ';', lo))
        loop = body[lo:hi]
        reg = r'((?:ctx\.)?r\d+)'
        (tmp, src), = re.findall(reg + r'\.u64 = REX_LOAD_U64\(' + reg + r'\.u32 \+ 0\);', loop)
        (dst, saved), = re.findall(r'REX_STORE_U64\(' + reg + r'\.u32 \+ 0, ' + reg + r'\.u64\);', loop)
        assert saved == tmp and len({src, dst, tmp}) == 3 and loop.count(' + 8;') == 2
        body = body[:lo] + f'''    std::memcpy(REX_RAW_ADDR({dst}.u32), REX_RAW_ADDR({src}.u32), 64);
    ng2::nx::MarkGuestStore(base, {dst}.u32);
    if (({dst}.u32 & 4095u) > 4032) ng2::nx::MarkGuestStore(base, {dst}.u32 + 63);
    {tmp}.u64 = REX_LOAD_U64({dst}.u32 + 56);
    {src}.s64 += 64;
    {dst}.s64 += 64;
    ctr.u64 = 0;''' + body[hi:]
    return f'''
DECLARE_REX_FUNC(sub_823C0F10);
static void world_points(PPCContext& ctx, uint8_t* base) {{
{body}
}}
REX_EXTERN(sub_823C0F10) {{
    const auto sp = ctx.r1.u32, m = ctx.r4.u32, out = ctx.r3.u32;
    if (!ng2::nx::NativeEnabled() || (sp & 15) || sp < 0x10080 || sp >= 0x80000000u ||
        m < 0x10000 || m > 0x9fffffc0u || (m + 64 > sp - 128 && m < sp) ||
        (out & 15) || out < 0x10000 || out > 0x9fffff70u ||
        (out + 144 > sp - 128 && out < sp) || (m + 64 > out && m < out + 144)) {{
        __imp__sub_823C0F10(ctx, base);
        return;
    }}
    // Removing the loop barriers can exchange operands of a commutative
    // operation. Keep NaN payload choice and overflow cases in the guest
    // body. With all factors below 2^60 even the three-term sum is finite.
    auto magnitude = [&](uint32_t address) {{
        const auto lane = vrev32q_u8(vld1q_u8(REX_RAW_ADDR(address)));
        return vshlq_n_u32(vreinterpretq_u32_u8(lane), 1);
    }};
    auto mat = vmaxq_u32(vmaxq_u32(magnitude(m), magnitude(m+16)),
                         vmaxq_u32(magnitude(m+32), magnitude(m+48)));
    auto data = vmaxq_u32(vmaxq_u32(magnitude(out+16), magnitude(out+32)),
                          vmaxq_u32(magnitude(out+96), magnitude(out+112)));
    if (vmaxvq_u32(vmaxq_u32(mat, vmaxq_u32(data, magnitude(out+128)))) >= (187u << 24)) {{
        __imp__sub_823C0F10(ctx, base);
        return;
    }}
#ifdef NG2_NX_SMOKE
    if (ng2::nx::CompareNative()) {{
        VerifyRenderMath<128, 0, 144>(ctx, base, __imp__sub_823C0F10, world_points, "world-points");
        return;
    }}
#endif
    world_points(ctx, base);
}}
'''


def bounds_update(parts):
    code = {}
    for (addr, digest), part in zip(EXPECTED.items(), parts, strict=True):
        body = part.read_text().split(f'DEFINE_REX_FUNC(sub_{addr}) {{', 1)[1].split('\n}', 1)[0]
        if sha256(''.join(body.split()).encode()).hexdigest()[:16] != digest:
            raise ValueError(f'review changed TU3 bounds function {addr}')
        code[addr] = body
    tree = collision_tree(code.pop('823C08D8'), code.pop('823C26E0'))
    points = world_points(code.pop('823C0F10'))
    code['823D2930'] = corners(fixed_loops(code['823D2930']))
    fields = sorted(set(REG.findall('\n'.join(code.values()))))
    out = ['#if defined(__aarch64__) && !defined(REX_GUEST_ACCESSES_VOLATILE)',
           'DECLARE_REX_FUNC(sub_823D2930);', 'DECLARE_REX_FUNC(sub_823B8D78);',
           VECTOR_OPS, register_bank('BoundsBank', fields), tree, points]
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
