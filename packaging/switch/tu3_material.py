"""Compile TU3's material setters as one local register chain."""
from hashlib import sha256
import re

from native_vmx import PERMUTE

# Audit the exact call tree before inlining. The final routine performs
# the device uploads. Keep its external call and register boundary intact.
EXPECTED = {
    '837E3FD0': '07fdc4cf002d649e',
    '837F3580': '6e1e203354d62abd',
    '837F3668': '57a7556b9cc971d9',
    '837F37A8': '28fef98abb794ee1',
    '837EDF40': 'bd42642fdb09759b',
    '837EF500': 'ef527a87beac8af5',
    '837EE2A0': '2c02569c8ff022b9',
    '837EFF00': '7d57c842b6f6a1aa',
}
REG = re.compile(r'\bctx\.([rvf]\d+)\b')
CALL = re.compile(r'\bsub_([A-F0-9]{8})\(ctx, base\);')


def group_vectors(body):
    # Only v11 and v12 change during the scalar loads and broadcasts.
    # Defer the independent v13 +/- v0 to the existing VMX mode just
    # before the two multiplies. Keep every guest load and store in order.
    ops = []
    for opcode in ('vaddfp v10,v13,v0', 'vsubfp v0,v13,v0'):
        begin = body.index('// ' + opcode)
        end = body.index('\n\t// ', begin)
        ops.append(body[begin:end].splitlines()[-1])
        body = body[:begin] + body[end + 2:]
    body = body.replace('ctx.fpscr.disableFlushModeUnconditional();', '', 2)
    on = 'ctx.fpscr.enableFlushModeUnconditional();'
    off = 'ctx.fpscr.disableFlushModeUnconditional();'
    head, tail = body.split(on)
    arithmetic, rest = tail.split(off)
    # The smallest nonzero sum or difference is 2^-47 and its smallest
    # nonzero scaled value is 2^-71. Keep the VMX mode for other inputs.
    return head + '''const bool flush = !ng2::nx::RegularLightInputs(ctx.v13.u32, ctx.v0.u32) ||
        !ng2::nx::RegularLightInputs(ctx.v12.u32, ctx.v11.u32);
    if (flush) ''' + on + '\n' + '\n'.join(ops) + arithmetic + 'if (flush) ' + off + rest


def material_scale(body):
    # Each product is immediately stored and passed to the inlined
    # 837EDF40 setter, which starts and ends in scalar mode. No result
    # can be subnormal for the guarded pair of inputs.
    for source in (12, 0):
        marker = f'// vmulfp128 v0,v{source},v9\n\t'
        mode = 'ctx.fpscr.enableFlushMode();'
        if body.count(marker + mode) != 1:
            raise ValueError('unexpected TU3 material scale')
        body = body.replace(marker + mode, marker +
                            f'if (!ng2::nx::RegularLightInputs(ctx.v{source}.u32, ctx.v9.u32)) {mode}')
    return body


def upload_rows(body):
    """Pack selected light rows, retaining both uploads and the TU3 color writes."""
    # The first selection is non-empty. Its table is disjoint from the
    # callee's stack. The second list is read only after the first upload.
    body = body[:body.index('loc_837EE350:')] + body[body.index('loc_837EE3F8:'):]
    body = body.replace('if (cr6.eq) goto loc_837EE350;', '')
    for loop, first in [('837EE2C8', 89), ('837EE468', 97)]:
        begin = body.index(f'loc_{loop}:')
        branch = f'if (!cr6.eq) goto loc_{loop};'
        end = body.index(branch, begin) + len(branch)
        # A lvx/stvx pair reverses bytes twice. Only the last selected
        # vector has to remain in VMX order across the call boundary.
        body = body[:begin] + f'''
    {{
        REX_LABEL_BARRIER();
        auto cursor = ctx.r10.u64;
        auto address = ctx.r9.u64;
        unsigned count = r11.u32;
        uint8x16_t value;
        uint32_t slot;
        do {{
            slot = (REX_LOAD_U32(uint32_t(cursor)) + {first}u) << 4;
            value = vld1q_u8(REX_RAW_ADDR((r30.u32 + slot) & ~15u));
            vst1q_u8(REX_RAW_ADDR(uint32_t(address) & ~15u), value);
            ng2::nx::MarkGuestStore(base, uint32_t(address) & ~15u);
            cursor += 4;
            address += 16;
        }} while (--count);
        ctx.r10.u64 = cursor;
        ctx.r9.u64 = address;
        ctx.r8.u64 = slot;
        const auto reversed = vrev64q_u8(value);
        vst1q_u8(ctx.v0.u8, vextq_u8(reversed, reversed, 8));
        r11.u64 = 0;
    }}
''' + body[end:]

    # Match the devkitA64 build of the generated TU3 setter. The first
    # row round-trips YZW through doubles, quieting signaling NaNs. The
    # second writes the original words and leaves four doubles in f8..f11.
    body = body.replace('PPCRegister r12{};', 'PPCRegister r12{}; uint32_t colorWords[4];')
    for i in range(4):
        source = f'temp.u32 = REX_LOAD_U32(ctx.r1.u32 + {128 + i * 4});'
        body = body.replace(source, source + f' colorWords[{i}] = temp.u32;')
        body = body.replace(f'temp.f32 = float(ctx.f{11-i}.f64);', f'temp.u32 = colorWords[{i}];')
    for reg in ('ctx.f12', 'ctx.f13', 'f0'):
        store = f'{reg}.f64 = double(temp.f32);'
        which = body.rindex(store) + len(store)
        body = body[:which] + f'\n    asm volatile("" : "+w"({reg}.f64));' + body[which:]
    if body.count('sub_83760980(ctx, base);') != 2 or body.count('temp.u32 = colorWords[') != 4:
        raise ValueError('unexpected TU3 light upload')
    return body


def scalar_comparison(body):
    # Already in scalar mode on entry. Equality falls through to scalar
    # loads. The mismatch branch selects its own mode before doing math.
    # Do not apply this to 837F3668, whose fast exit leaves FZ enabled.
    start = body.index('ctx.fpscr.enableFlushModeUnconditional();')
    end = body.index('cr6.setFromMask(', start)
    reset = 'ctx.fpscr.disableFlushModeUnconditional();'
    if body[start:end].count('simde_mm_cmpeq_ps(') != 1 or body.count(reset) != 1:
        raise ValueError('review TU3 material comparison')
    return body[:start] + '''vst1q_u32(ctx.v0.u32, ng2::nx::MaterialEqual(
        vld1q_u32(ctx.v0.u32), vld1q_u32(ctx.v13.u32)));
    ''' + body[end:].replace(reset, '')


def material(parts):
    sources = {}
    for (addr, digest), part in zip(EXPECTED.items(), parts, strict=True):
        body = part.read_text().split(f'DEFINE_REX_FUNC(sub_{addr}) {{', 1)[1].split('\n}', 1)[0]
        if sha256(''.join(body.split()).encode()).hexdigest()[:16] != digest:
            raise ValueError(f'review changed TU3 material function {addr}')
        sources[addr] = body
    light_upload = upload_rows(sources.pop('837EE2A0'))
    del sources['837EFF00']
    for addr in ('837F3580', '837F37A8'):
        sources[addr] = scalar_comparison(sources[addr])
    sources['837F3580'] = material_scale(sources['837F3580'])
    sources['837EDF40'] = group_vectors(sources['837EDF40'])
    regs = sorted(set(REG.findall('\n'.join(sources.values()))))
    enter = '\n'.join(f'    auto mat_{r} = ctx.{r};' for r in regs)
    reloads = '\n'.join(f'        mat_{r} = ctx.{r};' for r in regs)
    saves = '\n'.join(f'        ctx.{r} = mat_{r};' for r in regs)

    def inline(call):
        addr = call[1]
        if addr == '837EE2A0':
            return 'save();\n        ' + call[0] + '\n' + reloads
        body = PERMUTE.sub(r'ng2::nx::ReverseVmx(\1)', sources[addr])
        body = REG.sub(r'mat_\1', body)
        # Scope the generated labels, temporary registers and early exits.
        return '[&]() __attribute__((always_inline)) {\n' + CALL.sub(inline, body) + '\n    }();'

    code = CALL.sub(inline, 'sub_837E3FD0(ctx, base);')
    if CALL.findall(code) != ['837EE2A0'] or 'REX_CALL' in code:
        raise ValueError('unexpected TU3 material callback')
    code = code.replace("sub_837EE2A0(ctx, base);", "upload_light_rows(ctx, base);")
    return '#include "packaging/switch/material_reset.h"\n' + f'''
DECLARE_REX_FUNC(sub_837E3FD0);
DECLARE_REX_FUNC(sub_837EE2A0);
DECLARE_REX_FUNC(sub_83760980);
#ifdef __aarch64__
static REX_FUNC(upload_light_rows) {{
#if !defined(REX_GUEST_ACCESSES_VOLATILE)
    const uint32_t sp = ctx.r1.u32;
    if (!(sp & 15) && sp >= 0x10200 && sp < 0xa0000000u &&
        (sp < 0x82000000u || sp >= 0x85a90400u) && ctx.r3.u32 == 0x859ef9f0u &&
        REX_LOAD_U32(ctx.r3.u32 + 1280) - 1u < 4) {{
{light_upload}
    }}
#endif
    sub_837EE2A0(ctx, base);
}}

static REX_FUNC(material_chain) {{
{enter}
    auto save = [&] {{
{saves}
    }};
    {code}
    save();
}}
#endif

REX_EXTERN(sub_837E3FD0) {{
#ifdef __aarch64__
    if (ng2::nx::NativeEnabled()) {{
#ifdef NG2_NX_SMOKE
        if (ng2::nx::CompareNative() && VerifyMaterial(
                ctx, base, __imp__sub_837E3FD0, material_chain)) return;
#endif
        material_chain(ctx, base);
        return;
    }}
#endif
    __imp__sub_837E3FD0(ctx, base);
}}
'''
