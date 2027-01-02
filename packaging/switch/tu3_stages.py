"""Specialize TU3 texture and stream bindings on ARM64, preserving the D3D hooks."""
from hashlib import sha256
import re

from tu3_states import INLINE, REGISTERS, register_bank

TEXTURES = {
    '837E1130': '8456a4eb501dd8ef',
    '837EE8E8': 'beecf71f13a378e0',
    '837E11D8': 'd69b543263d1196d',
    '837EFE30': 'b5d661f95fce09fc',
    '8375C130': 'b1db4cb1e949a0b4',
    '837E4278': '014be625a66ee343',
}
STREAMS = {
    '8375C6D0': '5ef92d88df663429',
    '8375C878': 'b5e071c88dafdee3',
    '837E4618': 'b9075fff38baa082',
}
EXPECTED = {**TEXTURES, **STREAMS}

STAGE_BIND = '''{
        ng2::nx::StageTexture update;
        const bool direct = update.prepare(ng2::guest::GetBases(), bank.r3.u32, bank.r4.u32, bank.r5.u32, bank.r6.u64);
        if (direct && !ng2::nx::CompareNative()) {
            update.publish(base, [](uint32_t word) {
                ng2::nx::BindCheck(word);
            });
            bank.r3.u64 = update.binding.minMip;
        } else {
            bank.save(ctx); sub_83759978(ctx, base); bank.load(ctx);
#ifdef NG2_NX_SMOKE
            if (direct) {
                static thread_local uint64_t checked;
                ng2::nx::Compared("stage-texture", checked, update.matches(bank.r3.u32));
            }
#endif
        }
    }'''


def stage_updates(parts):
    # Keep each chain independent. The texture path still selects its
    # animation frame and retires the old binding. Stream setup may refill
    # the command ring in either helper and ends at the indexed draw hook.
    split = len(TEXTURES)
    textures = _chain(parts[:split], TEXTURES, 'stage', ('837E0E38', '83759978'))
    streams = _chain(parts[split:], STREAMS, 'stream', ('837645C8', '83762290'))
    bind = 'bank.save(ctx); sub_83759978(ctx, base); bank.load(ctx);'
    if textures.count(bind) != 1:
        raise ValueError('unexpected TU3 stage binding')
    headers = ('#include "src/gpu/guest.h"\n#include "packaging/switch/native_draw.h"\n'
               '#include "packaging/switch/frame_checks.h"\n')
    return headers + textures.replace(bind, STAGE_BIND) + '\n' + streams


def _chain(parts, expected, prefix, boundaries):
    bank = prefix.capitalize() + 'Bank'
    root = next(reversed(expected))
    saved = ('lr', 'r1', *REGISTERS[1:])
    output = ['#if defined(__aarch64__) && !defined(REX_GUEST_ACCESSES_VOLATILE)',
              register_bank(bank, saved)]
    output.extend(f'DECLARE_REX_FUNC(sub_{x});' for x in (*boundaries, root))
    seen = []
    for (x, digest), part in zip(expected.items(), parts, strict=True):
        body = part.read_text().split(f'DEFINE_REX_FUNC(sub_{x}) {{', 1)[1].split('\n}', 1)[0]
        if sha256(''.join(body.split()).encode()).hexdigest()[:16] != digest:
            raise ValueError(f'review changed TU3 {prefix} {x}')
        body = re.sub(r'\bctx\.(lr|r1|r[3-9]|r10)\b', r'bank.\1', body)
        for child in seen:
            body = body.replace(f'sub_{child}(ctx, base);', f'{prefix}_{child}(ctx, bank, base);')
        for target in boundaries:
            call = f'sub_{target}(ctx, base);'
            body = body.replace(call, 'bank.save(ctx); ' + call + ' bank.load(ctx);')
        output.append(f'{INLINE} {prefix}_{x}(PPCContext& ctx, {bank}& bank, uint8_t* base) {{\n{body}\n}}')
        seen.append(x)
    output.append(f'''
REX_EXTERN(sub_{root}) {{
    if (!ng2::nx::NativeEnabled()) {{
        __imp__sub_{root}(ctx, base);
        return;
    }}
    {bank} bank;
    bank.load(ctx);
    {prefix}_{root}(ctx, bank, base);
    bank.save(ctx);
}}
#endif''')
    return '\n'.join(output)
