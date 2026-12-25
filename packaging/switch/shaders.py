"""Translate the NG2 shader ABI to plume's deko3d bindings. Run in the devkitA64 container."""
import concurrent.futures as futures
from enum import Enum, IntEnum
from hashlib import sha256
import os
from pathlib import Path
import re
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
OUT = ROOT / "out/nx/shaders"
DXC = ROOT / "thirdparty/XenosRecomp/thirdparty/dxc-bin"
ARCH = "arm64" if os.uname().machine == "aarch64" else "x64"
STAGES = {"vs": ("vert", 0), "gs": ("geom", 3), "ps": ("frag", 4)}
INSTANCE_HASH = 0x928fe7bf0651686b
INSTANCE_VS = f"{INSTANCE_HASH:016x}_vs"
INSTANCE_PIXEL = 0x1de6b1fa6435a056
INSTANCE_PS = f"{INSTANCE_PIXEL:016x}_ps"
COMPOSITE_PS = "eae805c57979c8a5_ps"
GAME_OUTPUTS = frozenset(range(10))
INSTANCE_OUTPUTS = frozenset((0, 5, 7, 8, 9))
INSTANCE_MASK, INSTANCE_ENDIAN = 0x1fe2, 2
INSTANCE_BITS = tuple(0x1e2 | (((1 << lights) - 1) << 9) for lights in range(5))
LIGHT_MASK, LIGHT_ENDIAN = 0x19ee, 2
THREE_LIGHT_MASK, THREE_LIGHT_BITS = 0xfee, 0xe00
# Vertex and pixel shader, required boolean bits, reads the matrix stream.
# These are additional programs, never replacements for the cache entries.
LIGHT_PROGRAMS = (
    (0x50fbc464c050f4dc, 0xf4ed35005ad35885, 0xea, False),
    (0xd7a4920fb48702d3, 0x5e3a666b748e4ab2, 0xea, False),
    (0x7d7b9634653fdb27, 0xc977b75fe38d1382, 0x1ea, True),
    (0xe70e22c9b3ad0486, 0x3a55802bc9c3d94f, 0x1ea, True),
    (0xc0a01b9997dac5c8, 0x7f43728b7abae8fc, 0x1ea, True),
    (0x63dba211f09cfa2e, 0xf4ed35005ad35885, 0xea, False),
    (0xcf9def7451f09e23, 0x6b73ef334f5b4ae3, 0xea, False),
    (0x736d6a13f0311afd, 0xea0d6bca49ac35f4, 0xea, False),
    (0xd03a50e8a124940e, 0x5d68da19b900e295, 0x1e2, True),
    (0x18161e8508c7fb4d, INSTANCE_PIXEL, 0x1e2, False),
    (0x628d7474badf8c87, 0x981c9e8b0411260c, 0xea, False),
    (0x776907c0bbff3a2c, 0x981c9e8b0411260c, 0xea, False),
    (0x9373e6b1b65c15fb, 0x69a5e20f742a2289, 0xea, False),
)


# Retain every interpolant read by either fragment variant, plus any
# nonconstant outputs. The compiler rejects changes to omitted stores.
LIGHT_OUTPUTS = {
    0x45fbd24ec456f394: frozenset((0, 7, 8, 9)),
    INSTANCE_PIXEL: INSTANCE_OUTPUTS,
    0x981c9e8b0411260c: frozenset((0, 7, 8, 9)),
    0x69a5e20f742a2289: frozenset((0, 7, 8, 9)),
    0xf4ed35005ad35885: frozenset((0, 7, 8, 9)),
    0x5e3a666b748e4ab2: frozenset((0, 1, 2, 3, 4, 7, 8, 9)),
    0xc977b75fe38d1382: GAME_OUTPUTS - {5},
    0x3a55802bc9c3d94f: frozenset((0, 5, 6, 7, 8, 9)),
    0x5d68da19b900e295: frozenset((0, 5, 6, 7, 8, 9)),
    0x7f43728b7abae8fc: GAME_OUTPUTS - {5},
    0x6b73ef334f5b4ae3: frozenset((0, 5, 7, 8, 9)),
    0xea0d6bca49ac35f4: frozenset((0, 1, 5, 7, 8, 9)),
}


# Only these original TU3 programs have matching paired light, shadow or
# composite inputs. The lowering below never changes a descriptor or a tap.
SCENE_PIXELS = tuple(f'{v:016x}_ps' for v in (
    0xf7bec68d4b861b81, 0x855d739ccff31104, 0x6a0b41f22f54ebfd,
    0x5e3a666b748e4ab2, 0xc977b75fe38d1382, 0x3a55802bc9c3d94f,
    0x7f43728b7abae8fc, 0x6b73ef334f5b4ae3,
    0x69a5e20f742a2289, 0x981c9e8b0411260c, 0x5d68da19b900e295,
    0x483048e829ed8aed, 0x9fccac1cb2a62a12,
))


def join_predicates(main):
    # Consecutive predicated guest instructions use the same lane mask.
    # Only join simple instructions with no writes to the predicate. A
    # declaration, nested scope, else or side-effecting call ends the run.
    block = re.compile(r'^(\t+)if \(p0\)\n\1\{\n'
                       r'((?:\1\t(?:r\d+|ps|vectorResult)(?:\.[xyzw]+)? = [^;{}\n]+;\n)+)'
                       r'\1\}$', re.M)
    spans = []
    for m in block.finditer(main):
        if main[m.end():].lstrip().startswith('else') or re.search(r'\bp0\b|\b(?:clip|discard|memExport)\b', m[2]):
            continue
        spans.append(m)
    edits = []
    for a, b in zip(spans, spans[1:]):
        if main[a.end():b.start()] == '\n' and a[1] == b[1]:
            edits.append((a.end(2), b.start(2)))
    for i, j in reversed(edits):
        main = main[:i] + main[j:]
    return main


def join_cuts(body):
    # Four consecutive cuts share one predicate and read the same vector.
    # Keep ordered comparisons (including NaNs), with no operation between
    # them. The remaining texture alpha and pipeline alpha tests stay apart.
    for component, reg in (('x', 'r5'), ('y', 'r2')):
        group = ''.join(f'\tif (p0)\n\t{{\n\t\tclip(any(c255.{component} > {reg}.{c}) ? -1 : 1);\n\t}}\n'
                        for c in 'xyzw')
        merged = f'\tif (p0)\n\t{{\n\t\tclip(any(c255.{component * 4} > {reg}.xyzw) ? -1 : 1);\n\t}}\n'
        body = body.replace('\n' + group, '\n' + merged)
    return body


def scene_math(src, *, merge_predicates=True):
    prefix, body = src.split('void main(')
    body = join_cuts(body)
    if merge_predicates:
        body = join_predicates(body)
    # Squaring a subnormal rounds to positive zero, also on hardware
    # without flush-to-zero. Keep mulz for every unlike pair, including
    # -x*x (whose signed zero matters). Preserve dotz's reduction order.
    ident = r'r\d+\.[xyzw]{1,4}'
    body = re.sub(rf'mulz\(({ident}), \1\)', r'(\1 * \1)', body)
    for n in (2, 3, 4):
        pattern = rf'dotz\((-?r\d+\.[xyzw]{{{n}}}), \1\)'
        if re.search(pattern, body):
            name = f'nxLengthSq{n}'
            sums = ' + '.join('p.' + c for c in 'xyzw'[:n])
            prefix += f'precise float {name}(float{n} x) {{ precise float{n} p = x*x; return {sums}; }}\n'
            body = re.sub(pattern, name + r'(\1)', body)
    return prefix + 'void main(' + body


def scene_pixel(src):
    prefix, body = src.split("void main(")
    assert body.count("if (!alphaTestPasses(oC0.w)) discard;") == 1
    # An ordered comparison of -abs(x) against zero is false for every
    # bit pattern. Retain the second comparison (abs(x)>=0 can see NaN).
    body = re.sub(r'ps = -abs\(r\d+\.[xyzw]\) > 0\.0;', 'ps = 0.0;', body)
    body = re.sub(r'oC0.xyzw = max\((r\d+\.xyzw), \1\);', r'oC0.xyzw = \1;', body)
    optimized = scene_math(prefix + 'void main(' + body)
    assert optimized != src
    return optimized


def composite_pixel(src):
    # This TU3 pass sends the same unmodified sample to both operands
    # of MAX. The NaN selects emitted by SPIRV-Cross also return that
    # sample. Leave filtering and alpha testing intact.
    main = src.split("void main(", 1)[1]
    sample = ("r0.xyzw = tfetch2D(ColorBufferSampler_Texture2DDescriptorIndex, "
              "ColorBufferSampler_SamplerDescriptorIndex, r0.xy, float2(0, 0)).xyzw;")
    move = "oC0.xyzw = max(r0.xyzw, r0.xyzw);"
    assert main.count("tfetch2D(") == 1 and src.count(move) == 1
    assert sample + "\n\t" + move in main
    assert main.count("if (!alphaTestPasses(oC0.w)) discard;") == 1
    return src.replace(move, "oC0.xyzw = r0.xyzw;")


# Materials need pixel booleans 0 and 1 clear. Only this combination
# makes the guest shadow factor constant and disables its texture-alpha
# clip. The separate pipeline alpha test remains dynamic. The two shadow
# filters require a validated 512x512 source. Tone mapping has zero offsets.
POST_VS = 0x5d014164b39c2c53
FADE_VS = 0x33fafb4d6c09d751
# Extra fragment programs are used only with the guarded hardware vertex
# layouts. The third field identifies the guest's shadow enable comparison.
GEOMETRY_PIXELS = (
    (0x7d7b9634653fdb27, 0xc977b75fe38d1382, "r7.w"),
    (0xe70e22c9b3ad0486, 0x3a55802bc9c3d94f, "r4.w"),
    (0xc0a01b9997dac5c8, 0x7f43728b7abae8fc, "r7.w"),
    (0xd7a4920fb48702d3, 0x5e3a666b748e4ab2, "r6.w"),
    (0xcf9def7451f09e23, 0x6b73ef334f5b4ae3, "r3.w"),
    (0x736d6a13f0311afd, 0xf7bec68d4b861b81, "r4.w"),
    (0x50fbc464c050f4dc, 0x855d739ccff31104, "r2.w"),
    (0xcf9def7451f09e23, 0x6a0b41f22f54ebfd, "r3.w"),
    (0xd03a50e8a124940e, 0x5d68da19b900e295, "r4.w"),
    (0x9373e6b1b65c15fb, 0x69a5e20f742a2289, "r2.w"),
    (0x628d7474badf8c87, 0x981c9e8b0411260c, "r2.w"),
)
# These strips keep their original vertex shader and input bindings.
STRIP_PIXELS = (
    (0x17e9f45522919327, 0x483048e829ed8aed, "r6.w"),
    (0x50fbc464c050f4dc, 0x9fccac1cb2a62a12, "r2.w"),
)
MATERIAL_PIXELS = (
    (0xe3244ed80d7d3656, 0x45fbd24ec456f394, "r2.w"),
    (INSTANCE_HASH, INSTANCE_PIXEL, "r3.w"),
    (POST_VS, 0x1a99b35e6c14aab7, "horizontal"),
    (POST_VS, 0x1b603bc72ee58a7c, "vertical"),
    (POST_VS, 0x2cb124864f1a4460, "tone"),
) + GEOMETRY_PIXELS + STRIP_PIXELS
MATERIAL_MASK = 3


# Shadow enabled, with the guest's independent optional clipping bit
# clear. 6a0b also uses the default texture blend. 5e3a leaves the 1024
# control dynamic to avoid increasing register pressure. Each pair of
# lanes holds two comparison results, never a sampled colour or a weight.
SHADOW_PIXELS = {
    0x981c9e8b0411260c: (0x003, "r4.y", "r4.x"),
    INSTANCE_PIXEL: (0x003, "r2.x", "r0.x"),
    0x6b73ef334f5b4ae3: (0x003, "r3.z", "r6.x"),
    0xf7bec68d4b861b81: (0x003, "r0.w", "r4.w"),
    0x6a0b41f22f54ebfd: (0x603, "r0.x", "r6.x"),
    0x855d739ccff31104: (0x003, "r0.y", "r0.x"),
    0x5e3a666b748e4ab2: (0x203, "r0.z", "r2.w"),
    0xc977b75fe38d1382: (0x003, "r2.w", "r1.w"),
    0x3a55802bc9c3d94f: (0x003, "r4.w", "r6.x"),
    0x7f43728b7abae8fc: (0x003, "r1.z", "r2.w"),
    0x5d68da19b900e295: (0x003, "r3.y", "r0.z"),
}


# The TU3 variance shadow shaders select one for a lit receiver, a
# constant-depth texel, or an inactive projection. F7BE and 6A0B already
# predicate the tap on the projection. Others also use the saved mask
# from SHADOW_PIXELS. Capture all operands before the guest reuses them.
# First and second moments, projected position, result, and fingerprint
# of the translated main body. This also checks the register lifetimes.
SHADOW_VARIANCE = {
    0x981c9e8b0411260c: ('r1.x', 'r1.y', 'r1', 'r2.x', 'c5172779762edd74'),
    0x5d68da19b900e295: ('r0.x', 'r0.w', 'r3', 'r4.x', 'a8d97b6214e03124'),
    INSTANCE_PIXEL: ('r0.z', 'r0.w', 'r2', 'r3.x', '3666e17bebd45825'),
    0x6b73ef334f5b4ae3: ('r2.x', 'r2.y', 'r2', 'r3.x', '80b429cb80b02715'),
    0xf7bec68d4b861b81: ('r1.x', 'r1.y', 'r3', 'r4.w', '23d66a7ae44a76bc'),
    0x6a0b41f22f54ebfd: ('r0.z', 'r0.x', 'r2', 'r0.x', '9d46a0d0053dc477'),
    0x855d739ccff31104: ('r0.z', 'r0.w', 'r1', 'r2.x', '8121d99d448b3b66'),
    0x5e3a666b748e4ab2: ('r0.x', 'r0.y', 'r5', 'r6.w', '6cf827f417559970'),
    0xc977b75fe38d1382: ('r6.x', 'r6.y', 'r6', 'r7.w', '922a9d8f1e078372'),
    0x3a55802bc9c3d94f: ('r3.x', 'r3.y', 'r3', 'r4.x', 'b4cbc8c174279760'),
    0x7f43728b7abae8fc: ('r1.x', 'r1.y', 'r6', 'r7.w', '38d2c29322c0ba5f'),
}


BUMP_SHADOW = (0x5e3a666b748e4ab2, 0xc977b75fe38d1382, 0x7f43728b7abae8fc)


def shadow_uniforms(prefix, body, ps):
    # The draw checks c1.y for a finite, normal scale and c1.z for
    # exactly one. Bump programs additionally check the live lanes in
    # c8, c10 and c12. Keep the varying-side mulz test and its +0 result.
    names = [('ShadowData', 1)]
    if ps in BUMP_SHADOW:
        names.extend([('BumpFactor', 8), ('DirLightCol0', 10), ('DirLightCol1', 12)])
        pattern = r'mulz\((r\d+\.[xyzw]+), ((?:BumpFactor|DirLightCol[01])\.(?:xyz|ww))\)'
        expected = {0x5e3a666b748e4ab2: 6, 0xc977b75fe38d1382: 4, 0x7f43728b7abae8fc: 3}
        body, count = re.subn(pattern, r'nxUniform(\1, \2)', body)
        assert count == expected[ps]
    for name, index in names:
        value = (f'regs[{index}]' if 'cbuffer Registers {' in prefix else
                 f'vk::RawBufferLoad<float4>(g_PushConstants.PixelShaderConstants + {index * 16}, 0x10)')
        assert prefix.count(f'#define {name} {value}\n') == 1
    for width in ('', '2', '3') if ps in BUMP_SHADOW else ('',):
        t = 'float' + width
        prefix += (f'precise {t} nxUniform({t} x, {t} factor) {{ '
                   f'return select(abs(x) < asfloat(0x00800000), ({t})0.0, x * factor); }}\n')
    return prefix, body


def variance_shadow(body, ps):
    mean, moment, pos, result, expected = SHADOW_VARIANCE[ps]
    sample = body.index('= tfetch2D(ShadowMapSamp_')
    end = body.index('[branch] if (g_SpecConstants()', sample)
    assert sha256(body.encode()).hexdigest()[:16] == expected, f'changed TU3 shadow program {ps:016x}'
    diffuse = ps == 0x855d739ccff31104
    inside = ps in (0xf7bec68d4b861b81, 0x6a0b41f22f54ebfd)
    bump = ps in BUMP_SHADOW
    # A tiny first moment squares to zero. Any change of zero sign
    # in nxVar is immaterial: nonzero bias is unchanged and either
    # sign of a zero bias gives positive zero through mulz in nxRatio.
    # Keep all derivative-dependent fetches at their existing locations.
    start = body.index('oC0.w = mulz(r4.x, r2.w);', sample) if diffuse else body.index('\n', sample) + 1
    gates = list(re.finditer(re.escape(result) + r' = select\([^\n]+;', body[start:end]))
    assert len(gates) == (2 if inside else 3)
    condition = f'!or({mean} >= {pos}.z, {mean} == {moment})'
    if not inside:
        mask = SHADOW_PIXELS[ps][2]
        condition = f'and({condition}, and({pos}.w > 0.0, {mask} != 0.0))'

    # Preserve the order of both operands, the tiny-factor test on -x*x,
    # and the guest reciprocal, log2, exp2 and signed bias steps.
    bias = 'nxVar + ShadowData.x' if bump or diffuse else 'ShadowData.x + nxVar'
    delta = f'{pos}.z + max(-{mean}, -{mean})' if bump or diffuse else f'-{mean} + {pos}.z'
    subtract = 'nxExp + -1.0' if bump else '-1.0 - -nxExp'
    branch = f"""float nxShadow = 1.0;
    [branch] if ({condition}) {{
        precise float nxVar = (-{mean} * {mean}) + {moment};
        precise float nxBias = saturate({bias});
        precise float nxDelta = {delta};
        precise float nxSum = (nxDelta * nxDelta) + nxBias;
        precise float nxRatio = mulz(nxBias, clamp(rcp(nxSum), FLT_MIN, FLT_MAX));
        precise float nxLog = clamp(log2(abs(nxRatio)), FLT_MIN, FLT_MAX);
        precise float nxPower = select(abs(nxLog) < asfloat(0x00800000), 0.0, nxLog);
        precise float nxExp = nxUniform(exp2(nxPower), ShadowData.y) + ShadowData.w;
        nxShadow = mulz({subtract}, {pos}.w) + 1.0;
"""
    if diffuse:
        # Finish each arm independently. The fully lit arm has a constant
        # factor, and no live variance temporaries across the colour mix.
        finish = """        oC0.w = mulz(r4.x, r2.w);
        r6.yzw = r4.yzw + r4.yzw;
        r5.yzw = mulz(r6.yzw, r5.yzw);
        r0.xyz = mulz(r5.yzw, r2.xyz);
        r2.xyz = mulz(r0.xyz, nxShadow.xxx);
        r0.xyz = -r2.xyz + r3.xyz;
        oC0.xyz = mulz(r0.xyz, r3.www) + r2.xyz;
"""
        return body[:start] + branch + finish + '    } else {\n' + finish + '    }\n\t' + body[end:]

    # Four shaders interleave normal and albedo operations with the
    # shadow code. Redirect only the final factor so DXC drops the dead
    # arithmetic and keeps all unrelated guest register writes.
    last = gates[-1]
    mixed = '' if inside else body[start:start + last.start()]
    body = (body[:start] + branch + '    }\n\t' + mixed + result + ' = nxShadow;'
            + body[start + last.end():])
    if bump:
        # The reflected normal's dot product is the three-lane prefix of
        # the following four-lane dot. Keep the final multiplication by one.
        vec, normal, packed = {
            0x5e3a666b748e4ab2: ('r5', '-r4', 'r9'),
            0xc977b75fe38d1382: ('r1', 'r4', 'r5'),
            0x7f43728b7abae8fc: ('r1', 'r4', 'r10'),
        }[ps]
        assert f'{packed}.xyzw = select(c255.xxxy == 0.0, {normal}.zxyy, c255.yyyy);' in body
        assert 'c255 = asfloat(uint4(0x0, 0x3F800000, ' in body
        assert f'{vec}.w = dotz({normal}.zxy, {vec}.zxy);' in body
        dot = f'dotz({vec}.zxyw, {packed}.xyzw)'
        assert body.count(dot) == 1
        body = body.replace(dot, f'{vec}.w + mulz({vec}.w, 1.0)')
    return body


# Each of these pixel shaders clips against the four joint IDs in
# SupDel (c30). Only the matching skinned VS supplies a byte index
# plus 0.1 to TEXCOORD6.y. The general variants retain the full test.
JOINT_SHADOW = {0xc977b75fe38d1382: 0x7d7b9634653fdb27,
                0x3a55802bc9c3d94f: 0xe70e22c9b3ad0486,
                0x7f43728b7abae8fc: 0xc0a01b9997dac5c8,
                0x5d68da19b900e295: 0xd03a50e8a124940e}
SHADOW_VARIANTS = tuple((ps, False) for ps in SHADOW_PIXELS) + tuple((ps, True) for ps in JOINT_SHADOW)


def shadow_name(ps, intact=False):
    return ('intact_' if intact else '') + f'shadow_{ps:016x}_ps'


def shadow_pixel(src, ps, intact=False):
    mask, left, right = SHADOW_PIXELS[ps]
    assert ps == INSTANCE_PIXEL or f'{ps:016x}_ps' in SCENE_PIXELS
    prefix, main = scene_pixel(src).split('void main(')
    # Both values are exactly +0 or 1, including for unordered inputs.
    # Check the definitions and intervening writes before replacing just
    # their first product. The same registers can be reused for floats.
    gate = re.search(r'if \(\(\(g_Booleans\(4\) & 1u\) != 0\) == true\)\n\t\{\n'
                     r'\t\tps = abs\(r\d+\.w\) >= 0\.0;\n\t\t' + re.escape(right) + r' = ps;\n\t\}', main)
    assert gate and main.count('g_Booleans(4) & 1u') == 1
    product = f'mulz({left}, {right})'
    before, tail = main.split(product, 1)
    test = re.search(r'\n\tps = r\d+\.w > 0\.0;\n(?:\tr\d+\.[xyzw]+ = vectorResult\.[xyzw]+;\n)?'
                     r'\t' + re.escape(left) + r' = ps;\n', before)
    assert test and test.start() >= gate.end()
    for lane, start in ((right, gate.end()), (left, test.end())):
        reg, component = lane.split('.')
        assert not re.search(r'\b' + reg + r'(?:\.[xyzw]*' + component + r'[xyzw]*)?\s*=(?!=)',
                             before[start:before.rfind('\n')])
    main = before + f'({left} * {right})' + tail
    assert main.count('tfetch2D(ShadowMapSamp_') == 1
    for bit in (1, 2, 512, 1024):
        if mask & bit:
            main = main.replace(f'g_Booleans(4) & {bit}u', f'{bit & 1}u')
    main = variance_shadow(main, ps)
    prefix, main = shadow_uniforms(prefix, main, ps)
    if intact:
        assert ps in JOINT_SHADOW
        sup = ('regs[30]' if 'cbuffer Registers {' in prefix else
               'vk::RawBufferLoad<float4>(g_PushConstants.PixelShaderConstants + 480, 0x10)')
        assert prefix.count(f'#define SupDel {sup}\n') == 1
        # The hash in variance_shadow checks the entire TU3 body. Leave
        # the texture-alpha clip, shadow gate and every sample intact.
        reg, = re.findall(r'(r\d+)\.xyzw = -\1\.yyyy \+ SupDel\.xyzw;', main)
        test = rf'clip\(any\(c255\.(?:xxxx|yyyy) > {reg}\.xyzw\) \? -1 : 1\);'
        main, count = re.subn(test, '', main)
        assert count == 1 and main.count('clip(') == 1
    return prefix + 'void main(' + main


def check_shadow_layout(ps, text, base, intact=False):
    check_inputs(text, f'{ps:016x}_ps')
    if intact:
        line = 'layout(location = 6) in vec4 in_var_TEXCOORD6;'
        assert ps in JOINT_SHADOW and base.count(line) == 1
        assert 'TEXCOORD6' not in text and 'regs[30]' not in text and text.count('discard;') == 1
        base = base.replace(line, '')
    for pattern in (r'^// banjo-dk .*$', r'^layout\(location = \d+\) in .*$', r'texture\(\w+'):
        assert sorted(re.findall(pattern, base, re.M)) == sorted(re.findall(pattern, text, re.M))
    assert 'nxTexture14nxSampler14' in text and 'g_SpecConstants & 2u' in text


def check_shadow_blob(ps, blob, intact=False):
    name = shadow_name(ps, intact)
    base = OUT/'nx'/f'{ps:016x}_ps'
    path = OUT/'nx'/name
    magic, stage, size, code_size = struct.unpack_from('<4I', blob)
    assert magic == 0x334b4442 and stage == 4 and len(blob) == 16 + size + code_size
    assert blob[16+size:20+size] == b'DKSH' and blob[16+size:] == path.with_suffix('.dksh').read_bytes()
    text = blob[16:16+size].decode()
    assert text == path.with_suffix('.glsl').read_text()
    src = (OUT/'hlsl'/f'{ps:016x}_ps.hlsl').read_text()
    assert path.with_suffix('.hlsl').read_text() == shadow_pixel(lower_game(src, 'ps'), ps, intact)
    check_shadow_layout(ps, text, base.with_suffix('.glsl').read_text(), intact)
    check_shared_reads(text, name, fetch=False)


def shadow_table(lines, symbols):
    assert len(symbols) == len(SHADOW_VARIANTS)
    lines.append(f'static_assert(ng2::nx::ShadowPixel::count == {len(symbols)});')
    lines.append('extern const ng2::nx::ShadowPixel g_ng2Shadows[] = {')
    for (ps, intact), (symbol, size) in zip(SHADOW_VARIANTS, symbols):
        mask = SHADOW_PIXELS[ps][0]
        vs = JOINT_SHADOW[ps] if intact else 0
        rows = 'ng2::nx::ShadowPixel::bumpRows' if ps in BUMP_SHADOW else '2u'
        lines.append(f'  {{{ps:#x}ULL, {mask:#x}u, {symbol}, {size}, {rows}, {vs:#x}ULL}},')
    lines.append('};')


# A tone-mapping pair for one-level, single-texel exposure inputs.
# The material and original paths stay available for every other draw.
TONE_PROGRAM = next(p for p in MATERIAL_PIXELS if p[2] == 'tone')
TONE_INPUTS = (f'{POST_VS:016x}_vs', f'{TONE_PROGRAM[1]:016x}_ps')


def tone_vertex(src):
    assert src.startswith('#define XENOS_VERTEX_SHADER')
    decl = "precise out float4 oTexCoord1 : TEXCOORD1,"
    query = "texCoord + offset / getGuestTexture2DDimensions(resourceDescriptorIndex));"
    assert src.count(decl) == src.count(query) == src.count('oTexCoord1 = 0.0;') == 1
    assert src.count('oTexCoord1 ') == 2
    # On Switch both stages use the same native f32 arithmetic. Read
    # PS c15 through its existing binding, also used by the pixel stage.
    marker = '[[vk::binding(0)]] cbuffer Registers { float4 regs[256]; };'
    if marker in src:
        src = src.replace(marker, marker + '\n[[vk::binding(1)]] cbuffer Tone { float4 psRegs[224]; };')
        gray = 'psRegs[15].x'
    else:
        assert 'uint64_t PixelShaderConstants;' in src
        gray = 'vk::RawBufferLoad<float4>(g_PushConstants.PixelShaderConstants + 240, 0x10).x'
    src = src.replace(decl, 'nointerpolation out float4 oTexCoord1 : TEXCOORD1,')
    src = src.replace(query, 'texCoord + float2(0, 0));')
    return src.replace('oTexCoord1 = 0.0;', f'''precise float nxWhite = tfetch2D(s3_Texture2DDescriptorIndex, s3_SamplerDescriptorIndex, float2(0.5, 0.5), float2(0, 0)).x;
	precise float nxScale = tfetch2D(s2_Texture2DDescriptorIndex, s2_SamplerDescriptorIndex, float2(0.5, 0.5), float2(0, 0)).x;
	precise float nxExposure = mulz({gray}, nxScale);
	precise float nxLevel = mulz(nxExposure, nxWhite);
	precise float nxInverse = clamp(rcp(nxLevel * nxLevel), FLT_MIN, FLT_MAX);
	oTexCoord1 = float4(nxExposure, nxInverse, 0.0, 0.0);''')


def tone_pixel(src):
    src = material_pixel(src, TONE_PROGRAM)
    decl = 'in float4 iTexCoord1 : TEXCOORD1,'
    assert src.count(decl) == 1
    assert src.count('float4 c254 = asfloat(uint4(0x3DE978D5, 0x3E991687, 0x3F1645A2, 0x3F000000));') == 1
    src = src.replace(decl, 'nointerpolation in float4 iTexCoord1 : TEXCOORD1,')
    start = src.index('\tps = max(c254.w, c254.w);')
    end = src.index('\tr2.z = mulz(r2.y, r0.z);', start)
    assert src[start:end] == '''	ps = max(c254.w, c254.w);
	r0.z = ps;
	r2.x = tfetch2D(s3_Texture2DDescriptorIndex, s3_SamplerDescriptorIndex, r0.zz, float2(0, 0)).x;
	r1.xyzw = tfetch2D(s0_Texture2DDescriptorIndex, s0_SamplerDescriptorIndex, r0.xy, float2(0, 0)).xyzw;
	r0.z = tfetch2D(s2_Texture2DDescriptorIndex, s2_SamplerDescriptorIndex, r0.zz, float2(0, 0)).x;
	vectorResult.y = dotz(r1.zxy, c254.xyz);
	ps = mulz(g_fMiddleGray.x, r0.z);
	r2.y = vectorResult.y;
	r0.z = ps;
	r2.xy = mulz(r0.zz, r2.xy);
	ps = (r2.x * r2.x);
	r0.z = ps;
	ps = clamp(rcp(r0.z), FLT_MIN, FLT_MAX);
	r0.z = ps;
'''
    # c254.xyz is positive and normal. The exact tone block keeps
    # r1 intact for the final RGB scale, so reuse the three tiny tests
    # in both products. A tiny scale must still mask an Inf or NaN.
    tail = src[end:]
    alpha = 'oC0.w = mulz(r0.w, g_fMiddleGray.y) + r1.w;'
    assert source_key(tail[1:tail.index(alpha)]) == 0x7e58ee643ad0201e
    tail = tail.replace('vectorResult.xyz = mulz(r0.www, r1.xyz);',
                        'vectorResult.xyz = select(or(nxTiny, abs(r0.www) < asfloat(0x00800000)), '
                        '(float3)0.0, r0.www * r1.xyz);')
    tail = tail.replace('oC0.xyz = mulz(r0.xyz, g_fMiddleGray.yyy) + r2.xyz;\n\t' + alpha,
                        'oC0 = mulz(r0, g_fMiddleGray.yyyy) + float4(r2.xyz, r1.w);')
    return src[:start] + '''	r1.xyzw = tfetch2D(s0_Texture2DDescriptorIndex, s0_SamplerDescriptorIndex, r0.xy, float2(0, 0)).xyzw;
	bool3 nxTiny = abs(r1.xyz) < asfloat(0x00800000);
    precise float3 nxLuma = select(nxTiny.zxy, (float3)0.0, r1.zxy * c254.xyz);
    vectorResult.y = nxLuma.x + nxLuma.y + nxLuma.z;
	r2.y = mulz(iTexCoord1.x, vectorResult.y);
	r0.z = iTexCoord1.y;
''' + tail


def tone_shader(src, name):
    assert name in TONE_INPUTS
    return tone_vertex(src) if name.endswith('_vs') else tone_pixel(src)


UNORM_SHADOWS = (0xf7bec68d4b861b81, 0x855d739ccff31104, 0x6a0b41f22f54ebfd,
                 INSTANCE_PIXEL, 0x981c9e8b0411260c)
UNORM_INPUTS = ('45fbd24ec456f394_ps', 'f4ed35005ad35885_ps') + tuple(f'{ps:016x}_ps' for ps in UNORM_SHADOWS)


def unorm_shadow(src, ps):
    # shadow_pixel verifies the TU3 body, including all swizzles.
    # Only RGB feeds a second zero-checked multiplication. Preserve
    # both operand tests for the independent opacity channel.
    src = shadow_pixel(src, ps)
    def check_input(reg, detail, end):
        sampler = 'TextureSampler2' if detail else 'TextureSampler'
        slot = int(detail)
        if 'cbuffer Registers {' in src:
            assert f'#define {sampler}_Texture2DDescriptorIndex nxTexture{slot}\n' in src
            assert f'#define {sampler}_SamplerDescriptorIndex nxSampler{slot}\n' in src
        call = f'tfetch2D({sampler}_Texture2DDescriptorIndex, {sampler}_SamplerDescriptorIndex,'
        assert src.count(call) == 1
        read, after = src.split(call)
        assert re.search(rf'\b{reg}\.\w+ = $', read)
        before = after[:after.index(end)]
        # 981c overwrites just Y, which contains opacity.
        rgb = 'xzw' if ps == 0x981c9e8b0411260c else 'xyzw'
        assert not re.search(rf'\b{reg}(?:\.[xyzw]*[{rgb}][xyzw]*)?\s*=', before)

    def mix(left, right, texture):
        a = f'mulz({left}, {right})'
        assert src.count(a) == (2 if ps == 0x855d739ccff31104 else 1)
        b = f'select(abs({texture}) < asfloat(0x00800000), (float3)0.0, {left} * {right})'
        return src.replace(a, b)
    if ps == 0xf7bec68d4b861b81:
        check_input('r7', True, 'r1.xyz = mulz(r1.xyz, r7.xyz);')
        return mix('r1.xyz', 'r7.xyz', 'r7.xyz')
    if ps == 0x855d739ccff31104:
        check_input('r5', True, 'r5.yzw = mulz(r6.yzw, r5.yzw);')
        return mix('r6.yzw', 'r5.yzw', 'r5.yzw')
    if ps == 0x6a0b41f22f54ebfd:
        # In the default mode both blend bits are off. The first RGB
        # has already been doubled, so only the second texture is bounded.
        assert SHADOW_PIXELS[ps][0] == 0x603
        start = src.index('\tif ((0u) != 0)', src.index('r0.xyzw = tfetch2D(TextureSampler2_'))
        stop = src.index('\tps = r2.w > 0.0;', start)
        assert source_key(src[start:stop]) == 0x97463bed08c810c9
        src = (src[:start] + '\tr5.xzw = r5.xzw + r5.xzw;\n\tr5.xzw = mulz(r5.xzw, r0.zyx);\n' + src[stop:])
        check_input('r0', True, 'r5.xzw = mulz(r5.xzw, r0.zyx);')
        return mix('r5.xzw', 'r0.zyx', 'r0.zyx')
    if ps == 0x981c9e8b0411260c:
        check_input('r0', False, 'vectorResult.xyz = mulz(r0.xzw, r2.xyz);')
        return mix('r0.xzw', 'r2.xyz', 'r0.xzw')
    assert ps == INSTANCE_PIXEL
    check_input('r5', False, 'vectorResult.xyzw = mulz(r5.yxzw, r3.wxyz);')
    a = 'mulz(r5.yxzw, r3.wxyz)'
    assert src.count(a) == 1
    return src.replace(a, 'float4(mulz(r5.y, r3.w), select(abs(r5.xzw) < asfloat(0x00800000), '
                          '(float3)0.0, r5.xzw * r3.xyz))')


def unorm_pixel(src, name):
    # A UNORM sample t in [0,1] cannot turn a tiny operand into a
    # normal product. Keep the check on t itself (the other input can
    # be Inf), then test the product before the next Xenos multiply.
    # Both selects still produce +0 for either sign of a tiny input.
    assert name in UNORM_INPUTS
    if name in UNORM_INPUTS[2:]:
        return unorm_shadow(src, int(name[:16], 16))
    if name == UNORM_INPUTS[0]:
        program, = (m for m in MATERIAL_PIXELS if m[:2] == (0xe3244ed80d7d3656, 0x45fbd24ec456f394))
        src = material_pixel(src, program)
        sample = ('r0.xyzw = tfetch2D(TextureSampler_Texture2DDescriptorIndex, '
                  'TextureSampler_SamplerDescriptorIndex, r0.xy, float2(0, 0)).xwyz;')
        old = 'vectorResult.yzw = mulz(r0.xzw, r2.xyz);'
        final = 'r2.xyz = select(abs(r2.yzw) < asfloat(0x00800000), (float3)0.0, r2.yzw);'
        assert src.count(sample) == src.count(old) == src.count(final) == 1
        rgb = ('precise float3 nxAlbedo = r0.xzw * r2.xyz;\n\t'
               'vectorResult.yzw = select(or(abs(r0.xzw) < asfloat(0x00800000),'
               'abs(nxAlbedo) < asfloat(0x00800000)), (float3)0.0, nxAlbedo);')
        return src.replace(old, rgb).replace(final, 'r2.xyz = r2.yzw;')
    sample = ('r1.xyz = tfetch2D(TextureSampler2_Texture2DDescriptorIndex, '
              'TextureSampler2_SamplerDescriptorIndex, r0.zw, float2(0, 0)).xyz;')
    old = 'r0.xyz = mulz(r0.xyz, r1.xyz);\n\tr2.xyz = mulz(r0.xyz, r2.xyz);'
    assert src.count(sample) == src.count(old) == 1
    return src.replace(old, 'precise float3 nxMix = r0.xyz * r1.xyz;\n\t'
                            'r0.xyz = select(abs(r1.xyz) < asfloat(0x00800000), (float3)0.0, nxMix);\n\t'
                            'r2.xyz = mulz(r0.xyz, r2.xyz);')


def unorm_table(lines, symbols):
    assert len(symbols) == len(UNORM_INPUTS) == 7
    lines.append(f'static_assert(ng2::nx::MaterialPixel::unormCount == {len(symbols)});')
    for i, name in enumerate(UNORM_INPUTS):
        slot = (0, 1, 1, 1, 1, 0, 0)[i]
        lines.append(f'static_assert(ng2::nx::MaterialPixel::unormProgram(0x{name[:16]}ULL) == {i});')
        lines.append(f'static_assert(ng2::nx::MaterialPixel::unormSlot(0x{name[:16]}ULL) == {slot});')
    lines.append('extern const ng2::nx::InstanceProgram g_ng2Unorm[] = {')
    for symbol, size in symbols:
        lines.append(f'  {{{symbol}, {size}}},')
    lines.append('};')


def check_unorm_blob(name, raw):
    slot = UNORM_INPUTS.index(name)
    path = OUT/'nx'/('unorm_' + name)
    magic, stage, size, code_size = struct.unpack_from('<4I', raw)
    assert magic == 0x334b4442 and stage == 4 and len(raw) == 16 + size + code_size
    assert raw[16+size:20+size] == b'DKSH' and raw[16+size:] == path.with_suffix('.dksh').read_bytes()
    text = raw[16:16+size].decode()
    assert text == path.with_suffix('.glsl').read_text()
    src = (OUT/'hlsl'/(name + '.hlsl')).read_text()
    assert path.with_suffix('.hlsl').read_text() == unorm_pixel(lower_game(src, 'ps'), name)
    if slot >= 2:
        ps = int(name[:16], 16)
        check_shadow_layout(ps, text, (OUT/'nx'/(name+'.glsl')).read_text())
        check_shared_reads(text, name, fetch=False)
        return
    base = (OUT/'nx'/(('material_' if not slot else '') + name + '.glsl')).read_text()
    assert [v for v in text.splitlines() if v.startswith(('layout(', '// banjo-dk'))] == [
        v for v in base.splitlines() if v.startswith(('layout(', '// banjo-dk'))]
    assert 'texb=' + ('0:4:516,1:0:512' if slot else '0:0:512') + ' vin=' in text
    assert text.count('texture(') == 1 + slot
    check_inputs(text, name)


def tone_table(lines, symbols):
    assert len(symbols) == 2
    lines.append(f'static_assert(ng2::nx::MaterialPixel::post == {POST_VS:#x}ULL);')
    lines.append(f'static_assert(ng2::nx::MaterialPixel::tone == {TONE_PROGRAM[1]:#x}ULL);')
    lines.append('extern const ng2::nx::InstanceProgram g_ng2TonePair[] = {')
    for symbol, size in symbols:
        lines.append(f'  {{{symbol}, {size}}},')
    lines.append('};')


def check_tone_blob(name, raw):
    assert name in TONE_INPUTS
    vs = name.endswith('_vs')
    path = OUT/'nx'/('tone_' + name)
    magic, stage, size, code_size = struct.unpack_from('<4I', raw)
    assert magic == 0x334b4442 and stage == (0 if vs else 4) and len(raw) == 16 + size + code_size
    assert raw[16+size:20+size] == b'DKSH' and raw[16+size:] == path.with_suffix('.dksh').read_bytes()
    text = raw[16:16+size].decode()
    assert text == path.with_suffix('.glsl').read_text()
    src = (OUT/'hlsl'/(name + '.hlsl')).read_text()
    assert path.with_suffix('.hlsl').read_text() == tone_shader(lower_game(src, name[-2:]), name)
    expected = ('ubo=7 ssbo=8000 tex=1 texb=0:12:524,1:8:520' if vs else
                'ubo=6 ssbo=0 tex=1 texb=0:0:512,1:4:516')
    assert text.splitlines()[1] == '// banjo-dk ' + expected + ' vin='
    assert text.count('uniform sampler2D ') == 2 and text.count('flat ') == 1
    check_shared_reads(text, name, fetch=vs)
    if vs:
        assert text.count('textureLod(') == 2 and set(re.findall(r'Tone\.psRegs\[(\d+)\]', text)) == {'15'}
        assert 'layout(location = 1) flat out vec4 out_var_TEXCOORD1;' in text
        assert text.count(' out vec4 ') == 2 and 'gl_Position =' in text
    else:
        assert text.count('texture(') == 2 and text.count(' in vec4 ') == 2
        check_inputs(text, path.name)


def material_name(program):
    return f"material_{program[1]:016x}_ps"


def horizontal_moments(src):
    # For binary32 t, 1-t is either positive zero, at least 2^-24
    # in magnitude or non-finite. The smallest nonzero square is
    # 2^-48. Every tap weight is positive and normal. Preserve the
    # exact product and sum order, including for non-finite samples.
    assert 'float4 c255 = asfloat(uint4(0x3D800000, 0x3E800000, 0x3EC00000, 0x3F800000));' in src
    start = src.index('\tr1.xyzw = -r1.zxyw + c255.wwww;')
    end = src.index('\toC0.xy = r1.xy + r0.yz;', start)
    before = '''	r1.xyzw = -r1.zxyw + c255.wwww;
	r0.y = dotz(r1.ywz, c255.xyz);
	vectorResult.xyzw = (r1.yxwz * r1.yxwz);
	ps = c255.w - r0.x;
	r2.xyzw = vectorResult.xyzw;
	r0.w = ps;
	vectorResult.z = dotz(r2.xzwy, c255.xyzy);
	ps = (r0.w * r0.w);
	r0.z = vectorResult.z;
	r0.x = ps;
	r1.yz = mulz(r0.xw, c255.xx);
	r1.x = mulz(r1.x, c255.y) + r1.z;
'''
    assert src[start:end] == before
    after = before.replace('r0.y = dotz(r1.ywz, c255.xyz);',
                           'precise float3 nxA = r1.ywz * c255.xyz;\n\t'
                           'precise float nxX = nxA.x + nxA.y + nxA.z;\n\tr0.y = nxX;')
    after = after.replace('vectorResult.z = dotz(r2.xzwy, c255.xyzy);',
                          'precise float4 nxB = r2.xzwy * c255.xyzy;\n\t'
                          'precise float nxY = nxB.x + nxB.y + nxB.z + nxB.w;\n\tvectorResult.z = nxY;')
    after = after.replace('r1.yz = mulz(r0.xw, c255.xx);',
                          'precise float2 nxEdge = r0.xw * c255.xx;\n\tr1.yz = nxEdge;')
    after = after.replace('r1.x = mulz(r1.x, c255.y) + r1.z;',
                          'precise float nxTail = r1.x * c255.y + r1.z;\n\tr1.x = nxTail;')
    return src[:start] + after + src[end:]


def vertical_moments(src):
    # R16G16_SNORM samples and their filtered products have no
    # non-finite values or binary32 subnormals. Keep the guest's
    # inner and outer tap sums in order for both moments.
    assert 'float4 c255 = asfloat(uint4(0x3E000000, 0x3EC00000, 0x0, 0x0));' in src
    old = '''	r0.x = dotz(r2.yw, c255.xy) + c255.z;
	r0.y = dotz(r2.xz, c255.xy) + c255.z;
	oC0.x = dotz(r1.zx, c255.xy) + r0.y;
	oC0.y = 0.0;
	oC0.z = 0.0;
	oC0.w = 0.0;
	oC0.y = dotz(r1.wy, c255.xy) + r0.x;'''
    assert src.count(old) == 1
    return src.replace(old, '''	precise float2 nxBelow = r2.xy * c255.xx + r2.zw * c255.yy;
	precise float2 nxAbove = r1.zw * c255.xx + r1.xy * c255.yy;
	oC0.xy = nxAbove + (nxBelow + c255.zz);
	oC0.zw = 0.0;''')


def material_pixel(src, program):
    assert program in MATERIAL_PIXELS
    main = src.split("void main(", 1)[1]
    if program[0] == POST_VS:
        taps = re.findall(r"tfetch2D\((\w+)_Texture2DDescriptorIndex, [^\n]+?float2\(([^)]+)\)\)", main)
        assert main.count("tfetch2D(") == len(taps)
        assert main.count("if (!alphaTestPasses(oC0.w)) discard;") == 1
        query = "texCoord + offset / getGuestTexture2DDimensions(resourceDescriptorIndex));"
        assert src.count(query) == 1
        if program[2] == "tone":
            assert taps == [(f"s{i}", "0, 0") for i in (3, 0, 2, 1)]
            src = src.replace(query, "texCoord + float2(0, 0));")
        else:
            offsets = (["2, 0", "0, 0", "-1, 0", "1, 0", "-2, 0"] if program[2] == "horizontal"
                       else ["0, 0.5", "0, 1.5", "0, -1.5", "0, -0.5"])
            assert taps == [("Sampler0", v) for v in offsets]
            src = src.replace(query, "texCoord + offset * (1.0 / 512.0));")
        # x*x yields +0 for either zero and underflows to +0 for every
        # subnormal. It never needs the emulated zero-times-NaN guard.
        for x in {"horizontal": ("r1.yxwz", "r0.w"), "vertical": (), "tone": ("r2.x",)}[program[2]]:
            square = f"mulz({x}, {x})"
            assert src.count(square) == 1
            src = src.replace(square, f"({x} * {x})")
        if program[2] == "horizontal":
            return horizontal_moments(src)
        if program[2] == "vertical":
            return vertical_moments(src)
        return src
    assert main.count("tfetch2D(ShadowMapSamp_") == 1
    assert main.count("if (!alphaTestPasses(oC0.w)) discard;") == 1
    # Only the two tested bits are known here. Preserve additional TU3
    # controls (including the alternate texture blend on some meshes).
    bits = re.findall(r'g_Booleans\(4\) & (\d+)u', main)
    assert main.count('g_Booleans(') == len(bits) and bits.count('1') == 1
    assert bits.count('2') == int(program[1] not in (0xf7bec68d4b861b81, 0x855d739ccff31104, 0x69a5e20f742a2289))
    setup = f"ps = -abs({program[2]}) > 0.0;"
    assert main.count(setup) == 1
    # The ordered comparison is always false. With bit 0 clear its
    # destination stays zero up to the first gate. Xenos mulz(x,0)
    # returns positive zero for every x, including a NaN. Fold only
    # that multiply. DXC can now remove just the dead shadow dataflow.
    prefix, rest = main.split(setup)
    gate = re.match(r'\n\t(r\d+)\.([xyzw]) = ps;\n\tif \(\(\(g_Booleans\(4\) & 1u\) != 0\) == true\)\n'
                    r'\t\{\n\t\tps = abs\(' + re.escape(program[2]) + r'\) >= 0\.0;\n\t\t\1\.\2 = ps;\n\t\}', rest)
    assert gate, program
    tail = rest[gate.end():]
    use = re.search(r'mulz\(r\d+\.[xyzw], ' + gate[1] + r'\.' + gate[2] + r'\)', tail)
    assert use and not re.search(r'\b' + gate[1] + r'(?:\.[xyzw]*' + gate[2] + r'[xyzw]*)?\s*=',
                                 tail[:use.start()]), program
    tail = tail[:use.start()] + '0.0' + tail[use.end():]
    src = src.split("void main(", 1)[0] + "void main(" + prefix + "ps = 0.0;" + rest[:gate.end()] + tail
    for bit in (1, 2):
        src = src.replace(f"g_Booleans(4) & {bit}u", "0u")
    if program[1] == 0x45fbd24ec456f394:
        # With the shadow gate closed c255.x is exactly 1. The input
        # product can still be a subnormal, or a signed zero. Preserve
        # mulz's positive-zero rule even for subnormal products.
        assert 'float4 c255 = asfloat(uint4(0x3F800000, 0x0, 0x0, 0x0));' in main
        assert src.count('r0.y = 0.0;') == 1
        assert not re.search(r'\br0\.(?:[xzw]*y[xyzw]*) = (?![=])', src.split('r0.y = 0.0;', 1)[1].split('r2.x = select(r0.y ==', 1)[0])
        assert 'vectorResult.yzw = mulz(r0.xzw, r2.xyz);' in main
        assert 'r2.yzw = vectorResult.yzw;' in main
        one = 'r2.x = select(r0.y == 0.0, c255.x, r2.x);'
        last = 'r2.xyz = mulz(r2.yzw, r2.xxx);'
        assert src.count(one + '\n\t' + last) == 1
        return src.replace(last, 'r2.xyz = select(abs(r2.yzw) < asfloat(0x00800000), (float3)0.0, r2.yzw);')
    return scene_math(src) if program in GEOMETRY_PIXELS + STRIP_PIXELS else src


def check_material_layout(program, text, base):
    layout, = [v for v in base.splitlines() if v.startswith("// banjo-dk ")]
    if program[2] in ("horizontal", "vertical"):
        # The second sampler was used only for textureSize at the same slot.
        assert "texb=0:0:512,1:0:512 vin=" in layout
        layout = layout.replace("0:0:512,1:0:512", "0:0:512")
        assert "textureSize(" not in text
    if program[0] != POST_VS:
        # A folded multiply can make the shadow texture and the entire
        # pixel register file dead. All remaining descriptors must refer
        # to the exact original slots, even if DXC renumbers the bindings.
        assert "nxTexture14" not in text and "nxTexture14" in base
        assert text.count('texture(') == base.count('texture(') - 1
        binding = r'(\d+):(\d+):(\d+)'
        before = [(a, b) for _, a, b in re.findall(binding, layout)]
        assert before.count(('56', '568')) == 1
        before.remove(('56', '568'))
        after = [v for v in text.splitlines() if v.startswith("// banjo-dk ")]
        assert len(after) == 1
        expected = ','.join(f'{i}:{a}:{b}' for i, (a, b) in enumerate(before))
        layout = re.sub(r'texb=\S+', 'texb=' + expected, layout)
        if 'Registers;' not in text:
            layout = layout.replace('ubo=6 ', 'ubo=4 ')
    assert [v for v in text.splitlines() if v.startswith("// banjo-dk ")] == [layout]


def material_table(lines, symbols):
    assert len(symbols) == len(MATERIAL_PIXELS)
    lines.append('#include "packaging/switch/material_pixel.h"')
    lines.append(f"static_assert(ng2::nx::MaterialPixel::count == {len(symbols)});")
    lines.append(f"static_assert(ng2::nx::MaterialPixel::mask == {MATERIAL_MASK});")
    lines.append("extern const ng2::nx::MaterialPixel g_ng2Materials[] = {")
    for program, (symbol, size) in zip(MATERIAL_PIXELS, symbols):
        vs, ps, _ = program
        mesh = str(program in GEOMETRY_PIXELS).lower()
        lines.append(f"  {{{vs:#x}ULL, {ps:#x}ULL, {symbol}, {size}, {mesh}}},")
    lines.append("};")


def lighting_name(program, three):
    prefix = 'lighting3' if three else 'lighting'
    return f'{prefix}_{program[0]:016x}_vs'


def vertex_outputs(src):
    # A TU3 register move lowers to MAX(x,x) and two NaN selects.
    # Keep position and intermediate register MAX operations intact.
    prefix, body = src.split('void main(')
    args, body = body.split('\n{', 1)
    output = r'o(?:Color|TexCoord)\d+'
    writes = rf'^[ \t]*{output}(?:\.[xyzw]+)? = '
    assert not re.search(output, re.sub(writes, '', body, flags=re.M))
    move = rf'({writes})max\((r\d+\.[xyzw]+), \2\);$'
    body, count = re.subn(move, r'\1\2;', body, flags=re.M)
    assert 4 <= count <= 6
    # The ambient alpha comes straight from the uniform. Both MAX inputs
    # are always the same word. A negative magnitude is never > 0, even
    # with NaN. Retain every subsequent ordered >= comparison.
    body = body.replace('ps = max(AmbientLightP1.w, AmbientLightP1.w);', 'ps = AmbientLightP1.w;')
    body = re.sub(r'ps = -abs\(r0\.[wx]\) > 0\.0;', 'ps = 0.0;', body)
    return prefix + 'void main(' + args + '\n{' + body


# These three layouts use exactly 20 bytes. The fourth shader has
# the same three fetches and advances 24 bytes to the next vertex.
MESH20 = (0x18161e8508c7fb4d, 0x628d7474badf8c87, 0x776907c0bbff3a2c)
MESH_UV = MESH20 + (0x9373e6b1b65c15fb,)


def lighting_vertex(src, program, three=False):
    _, _, flags, matrix = program
    mask = THREE_LIGHT_MASK if three else LIGHT_MASK
    if three:
        flags |= THREE_LIGHT_BITS
    check_raw_fetch(src, "lighting", 0xc0000000 if matrix else 0x80000000)
    main = src.split("void main(", 1)[1]
    assert main.count("eMWritten") == 2 and "uint eMWritten = 0;" in main
    assert src.count("uint endian = constant.y & 3;") == 1
    src = src.replace("uint endian = constant.y & 3;", f"uint endian = {LIGHT_ENDIAN}u;")
    seen = 0

    def fold(m):
        nonlocal seen
        bit = int(m[1])
        if bit & ~mask:
            return m[0]
        seen |= bit
        return f"{flags & bit}u"

    src = re.sub(r"g_Booleans\(0\) & (\d+)u", fold, src)
    # Some shaders have no test for bit 8. The shared selector still
    # checks its exact captured value before picking a variant.
    no_scroll = program[0] in MESH_UV or program[0] == 0xd03a50e8a124940e
    expected = mask & ~8 if no_scroll else mask
    assert seen == expected and not flags & ~mask
    for bit in ((1, 4096) if three else (1, 512, 1024)):
        assert f"g_Booleans(0) & {bit}u" in src
    # On these TU3 mesh shaders, joining p0 blocks can change which
    # NaN reaches COLOR0 when both operands are exceptional. Retain the
    # separate predicates and keep the original operation order.
    return scene_math(vertex_outputs(src), merge_predicates=program[0] not in MESH_UV)


# A different fragment program can use the same specialized vertex outputs.
# Check both the alpha-tested and plain inputs before embedding either pair.
LIGHT_ALTERNATES = {
    0x736d6a13f0311afd: 0xf7bec68d4b861b81,
    0x50fbc464c050f4dc: 0x855d739ccff31104,
    0xcf9def7451f09e23: 0x6a0b41f22f54ebfd,
    0x63dba211f09cfa2e: 0x855d739ccff31104,
}
SKIN_DEPTH = (0x14ea8c032640b5d7, 0x218e6ea759a50b39, 0, True)
# Pixel shader ID 1 is the seed's sentinel for a depth-only draw.
STATIC_DEPTH = ((0xff6d3e3af64eac74, 1, 0, False), (0xc3a4716784f3be88, 1, 0, False))
# The same diffuse material receives either packed vertex color alone
# or a lit vertex color and normal. The guard folds low fog on, high
# fog off. Keep scroll, shadow projection and all point lights dynamic.
COLOR_STRIPS = ((0xe3244ed80d7d3656, 0x45fbd24ec456f394, 2, False),
                (0x1cac2faf8846cce2, 0x45fbd24ec456f394, 2, False))
COLOR_MASK = {COLOR_STRIPS[0]: 0x800002, COLOR_STRIPS[1]: 0xf8001e2}
GEOMETRY = LIGHT_PROGRAMS + (SKIN_DEPTH,) + STATIC_DEPTH + COLOR_STRIPS


# Slot 95 has one fixed layout per TU3 vertex program. Keep the trailing
# unused dword in the stride. All attributes carry unmodified guest bits.
SKIN_STRIDES = {
    SKIN_DEPTH[0]: 28, 0xd03a50e8a124940e: 32, 0xe70e22c9b3ad0486: 36,
    0x7d7b9634653fdb27: 44, 0xc0a01b9997dac5c8: 48,
}


def geometry_stride(program):
    if program in COLOR_STRIPS:
        return 20 if program == COLOR_STRIPS[0] else 24
    if program in STATIC_DEPTH:
        return 20 if program == STATIC_DEPTH[0] else 32
    if program[3]:
        return SKIN_STRIDES[program[0]]
    if program[0] in MESH_UV:
        return 20 if program[0] in MESH20 else 24
    if program[0] == 0xd7a4920fb48702d3:
        return 32
    assert program[0] in LIGHT_ALTERNATES
    return 28 if program[0] == 0x736d6a13f0311afd else 24


# These original fragments and the checked material variants consume no
# TEXCOORD7. Retain the full program for other consumers of the same VS.
PAIRED_ORIGINAL = (0xf4ed35005ad35885, 0xea0d6bca49ac35f4)
PAIRED_MATERIAL = (INSTANCE_PIXEL, 0x45fbd24ec456f394) + tuple(ps for _, ps, _ in GEOMETRY_PIXELS if ps != 0x5e3a666b748e4ab2)


class VertexMode(IntEnum):
    FULL = 0
    PAIRED = 1
    DIRECTIONAL = 2
    DIRECTIONAL_FULL = 3
    FOG = 4
    FOG_FULL = 5
    FOG_ZERO = 6
    FOG_ZERO_FULL = 7
    FOG_ONE = 8
    FOG_ONE_FULL = 9
    FOG_DARK = 10
    FOG_DARK_FULL = 11
    CURVE = 12
    CURVE_FULL = 13

    @property
    def curve(self):
        return self in (VertexMode.CURVE, VertexMode.CURVE_FULL)

    @property
    def dark(self):
        return self in (VertexMode.FOG_DARK, VertexMode.FOG_DARK_FULL)

    @property
    def points(self):
        if self in (VertexMode.FOG_ZERO, VertexMode.FOG_ZERO_FULL):
            return 0
        if self.dark or self in (VertexMode.FOG_ONE, VertexMode.FOG_ONE_FULL):
            return 1
        return None

    @property
    def fog(self):
        return self in (VertexMode.FOG, VertexMode.FOG_FULL) or self.curve or self.points is not None

    @property
    def paired(self):
        return self in (VertexMode.PAIRED, VertexMode.DIRECTIONAL, VertexMode.FOG,
                        VertexMode.FOG_ZERO, VertexMode.FOG_ONE, VertexMode.FOG_DARK, VertexMode.CURVE)


# Fog variants use the same vertex interfaces and instance indexing.
# Keep the existing directional shaders available for other scenes.
class InstanceFog(Enum):
    PAIRED = VertexMode.DIRECTIONAL
    FULL = VertexMode.DIRECTIONAL_FULL
    ZERO_TAIL = 'zero_tail'
    ZERO_TAIL_FULL = 'zero_tail_full'
    LINEAR = 'linear'
    LINEAR_FULL = 'linear_full'

    @property
    def paired(self):
        return self in (InstanceFog.PAIRED, InstanceFog.ZERO_TAIL, InstanceFog.LINEAR)


INSTANCE_TABLES = ((VertexMode.FULL, 'g_ng2Instances'), (VertexMode.PAIRED, 'g_ng2PairedInstances'),
                   (VertexMode.DIRECTIONAL, 'g_ng2DirectionalInstances'),
                   (VertexMode.DIRECTIONAL_FULL, 'g_ng2DirectionalFullInstances'),
                   (InstanceFog.PAIRED, 'g_ng2FogInstances'), (InstanceFog.FULL, 'g_ng2FogFullInstances'),
                   (InstanceFog.ZERO_TAIL, 'g_ng2ZeroTailInstances'),
                   (InstanceFog.ZERO_TAIL_FULL, 'g_ng2ZeroTailFullInstances'),
                   (InstanceFog.LINEAR, 'g_ng2LinearInstances'),
                   (InstanceFog.LINEAR_FULL, 'g_ng2LinearFullInstances'))
MODE_PREFIX = ('', 'paired_', 'directional_', 'directional_full_', 'fog_directional_', 'fog_directional_full_',
               'fog_zero_', 'fog_zero_full_', 'fog_one_', 'fog_one_full_',
               'fog_dark_', 'fog_dark_full_', 'curve_', 'curve_full_')
DIFFUSE_ONLY = (0x50fbc464c050f4dc, 0x776907c0bbff3a2c)


def paired_vertex(src):
    # Vertex outputs are write-only. Keep the initial zero assignment
    # until SPIRV-Cross has assigned locations to all the other varyings.
    decl, body = src.split('void main(')
    assert body.count('oTexCoord7') == 3 and body.count('oTexCoord7 = 0.0;') == 1
    body, n = re.subn(r'oTexCoord7\.xyzw = r[01]\.(?:xyzw|wxyz);', '', body)
    if not n:
        # The vertex-color paths retain their original MAX moves.
        body, n = re.subn(r'oTexCoord7\.xyzw = max\((r[01]\.xyzw), \1\);', '', body)
    assert n == 1
    return decl + 'void main(' + body


# Only use these helpers after checking the actual draw registers. The
# second operand's xyz lanes are finite normals. The w term of a light
# direction is zero under Xenos multiplication, even for NaN vertex data.
# Keep the original addition order, including the final addition of +0.
POINT_HELPERS = """
precise float nxNonzero(float a, float b) {
    return select(abs(a) < asfloat(0x00800000), 0.0, a*b);
}
precise float2 nxNonzero(float2 a, float2 b) {
    return select(abs(a) < asfloat(0x00800000), (float2)0.0, a*b);
}
precise float4 nxNonzero(float4 a, float4 b) {
    return select(abs(a) < asfloat(0x00800000), (float4)0.0, a*b);
}
"""
DIRECTIONAL_HELPERS = """
precise float3 nxNonzero(float3 a, float3 b) {
    return select(abs(a) < asfloat(0x00800000), (float3)0.0, a*b);
}
precise float nxDot(float3 a, float3 b) {
    precise float3 v = nxNonzero(a,b);
    return v.x + v.y + v.z;
}
precise float nxDot(float4 a, float4 b) {
    return nxDot(a.xyz,b.xyz) + 0.0;
}
precise float3 nxLightColor(float3 a, float3 b) {
    return select(abs(a.x) < asfloat(0x00800000), 0.0, a.x) * b;
}
precise float3 nxColor(float3 a, float3 b) {
    return select(abs(a.x) < asfloat(0x00800000), (float3)0.0, a*b);
}
"""


# Projection first row, hemisphere transform and ambient color check.
# Keep the two alternate normal-map shaders on their original hemisphere
# arithmetic. They also use the intermediate normal in TEXCOORD4.
def projection_profile(vs):
    if vs in (INSTANCE_HASH, 0xe70e22c9b3ad0486, 0xd03a50e8a124940e):
        return 29, 'AxisY', True
    if vs in (0x7d7b9634653fdb27, 0xc0a01b9997dac5c8):
        return 29, 'Dynamic', True
    if vs in (0x50fbc464c050f4dc, 0x63dba211f09cfa2e, 0x736d6a13f0311afd):
        return 21, 'Identity', True
    if vs in MESH_UV:
        return 21, 'Dynamic', True
    assert vs in (0xcf9def7451f09e23, 0xd7a4920fb48702d3)
    return 21, 'Dynamic', vs == 0xcf9def7451f09e23


PROJECT_HELPERS = """
precise float4 nxProject(float4 a, float4 b) {
    return select(abs(a.x) < asfloat(0x00800000), (float4)0.0, a*b);
}
precise float4 nxProjectY(float4 a, float4 b) {
    return float4(mulz(a.x,b.x), nxColor(a.yzw,b.yzw));
}
"""


def projected_light(body, projection, hemi, ambient):
    # Retain the original order and zero additions. Only the uniform
    # operand of mulz has been checked by the render worker.
    if hemi == 'Identity':
        def axis(m):
            components = ['0.0'] * 4
            components[int(m[3])] = f'mulz({m[1]}, 1.0)'
            return 'float4(' + ', '.join(components) + ')'
        body, n = re.subn(r'mulz\((r\d+\.([xyzw]))\2\2\2, HemisphereMat\(([012])\)\.xyzw\)', axis, body)
        assert n == 3
    if hemi == 'AxisY':
        for i, pattern in enumerate((r'mulz\(r\d+\.[xyzw], HemisphereMat\(0\)\.y\)',
                                     r'HemisphereMat\(1\)\.y',
                                     r'mulz\(HemisphereMat\(2\)\.y, r\d+\.[xyzw]\)')):
            body, n = re.subn(pattern, '1.0' if i == 1 else '0.0', body)
            assert n == 1
    if ambient:
        body, n = re.subn(r'mulz\((r\d+\.([xyzw])\2\2, AmbientLightP2\.xyz)\)', r'nxColor(\1)', body)
        assert n == 1
    for i in range(3):
        func = 'nxProjectY' if i == 1 else 'nxProject'
        pattern = rf'mulz\((r\d+\.([xyzw])\2\2\2, {projection}\({i}\)\.xyzw)\)'
        body, n = re.subn(pattern, func + r'(\1)', body)
        assert n == 1
    return body


def reuse_view_math(body, vs):
    # These programs reflect the eye vector with dot(V,N) followed by
    # dot(float4(V,dot(V,N)), float4(N,1)). Reuse the identical prefix
    # of the second reduction. Its last product still needs Xenos mulz.
    if vs in (INSTANCE_HASH, 0x63dba211f09cfa2e, 0x736d6a13f0311afd,
              0xcf9def7451f09e23, 0xd7a4920fb48702d3):
        match = re.search(
            r'vectorResult\.w = dotz\((r\d+)\.zxy, (r\d+)\.(zxy|xyz)\);\n'
            r'\tps = max\([^\n]+\);\n\t\1\.w = vectorResult\.w;\n'
            r'\tvectorResult\.[xy] = (dotz\(\1\.zxyw, (r\d+)\.xyzw\));', body)
        assert match
        eye, normal, order, product, packed = match.groups()
        init = f'{packed}.xyzw = select(c255.xxxy == 0.0, {normal}.{order}{order[-1]}, c255.yyyy);'
        assert body.count('c255 = asfloat(uint4(0x0, 0x3F800000, ') == 1
        assert body[:match.start()].count(init) == 1 and body.count(product) == 1
        between = body[:match.start()].split(init)[1]
        assert not re.search(rf'\b{packed}(?:\.[xyzw]+)?\s*=', between)
        assert not re.search(rf'\b{normal}(?:\.[xyzw]*[xyz][xyzw]*)?\s*=', between)
        body = body.replace(product, f'{eye}.w + mulz({eye}.w, 1.0)')

    # Fog is statically enabled in these variants. Specular uses the
    # same unmodified position, subtraction, and z,x,y reduction order.
    # Keep CamPos.w and its contribution separate where present.
    views = {
        0x736d6a13f0311afd: ('r2.yzw', 'r4', 'r4'),
        0xcf9def7451f09e23: ('r3.xyz', 'r0', 'r5'),
        0xe70e22c9b3ad0486: ('r4.yzw', 'r0', 'r3'),
    }
    if vs in views:
        pos, fog, view = views[vs]
        delta = f'-{pos} + CamPos.xyz;'
        dist = f'r0.x = nxLengthSq3({fog}.zxy);'
        first = f'if (((2u) != 0) == true)\n\t{{\n\t\t{fog}.xyz = {delta}\n\t\t{dist}'
        if vs == 0xe70e22c9b3ad0486:
            second = f'{view}.xyz = {delta}\n\tr0.x = '
            length = f'nxLengthSq3({view}.zxy)'
        else:
            second = (f'vectorResult.yzw = {delta}\n\tps = max(CamPos.w, CamPos.w);\n'
                      f'\t{view}.yzw = vectorResult.yzw;\n\tvectorResult.y = ')
            length = f'nxLengthSq3({view}.wyz)'
        assert body.count(first) == 1 and body.count(second + length) == 1
        before, after = body.split(first)
        assert second + length in after
        reg, lanes = pos.split('.')
        assert not re.search(rf'\b{reg}(?:\.[xyzw]*[{lanes}][xyzw]*)?\s*=', after.split(second)[0])
        body = (before + 'precise float nxCameraSq = 0.0;\n\t' + first + '\n\t\tnxCameraSq = r0.x;'
                + after.replace(second + length, second + 'nxCameraSq'))
    return body


SHADOW_HELPERS = """
precise float3 nxShadowY(float3 a, float3 b) {
    return float3(mulz(a.x, b.x), nxColor(a, b).yz);
}
"""


def project_shadow(body, instance):
    # c8-c10.xyz are normal except for c9.x, which remains dynamic.
    # Keep all additions, swizzles and the original boolean test.
    matrix = 'ShadowMat_WLPB' if instance else 'ShadowMat_LPB'
    gate = 'if (((g_Booleans(0) & 1u) != 0) == true)\n\t{'
    assert body.count(gate) == 1 and body.count(matrix + '(') == 4
    block = body.split(gate)[1].split('\n\t}', 1)[0]
    assert block.count(matrix + '(') == 4
    if instance:
        # c8-c10.w are zero under mulz. The translation is multiplied
        # by one, and every lane of c11 is normal in this variant.
        start = 'mulz(r7.wwww, ShadowMat_WLPB(3).xyzw)'
        assert body.count(start) == body.count('r7.w = 1.0;') == 1
        before = body.split('r7.w = 1.0;')[1].split(start)[0]
        assert start in body.split('r7.w = 1.0;')[1]
        assert not re.search(r'\br7(?:\.[xyzw]*w[xyzw]*)?\s*=(?!=)', before)
        body = body.replace(start, 'ShadowMat_WLPB(3).xyzw')
    for i in range(3):
        swizzle = 'xyzw' if instance else '(?:xyz|yzx)' if i == 0 else 'xyz'
        row = rf'{matrix}\({i}\)\.({swizzle})'
        pattern = rf'mulz\((r\d+\.([xyzw])\2\2)' + (r'\2' if instance else '') + rf', {row}\)'
        def replace(m):
            components = m[3][:3]
            func = 'nxShadowY' if i == 1 else 'nxColor'
            rgb = f'{func}({m[1]}, {matrix}({i}).{components})'
            return f'float4({rgb}, 0.0)' if instance else rgb
        body, n = re.subn(pattern, replace, body)
        assert n == 1
    return body


# TU3 fog constants c43..46 have been checked for a negative near
# plane and a black far color. Keep the two ramp tests separate, so
# an unordered distance still selects the far color and full alpha.
def fog_ramps(distance, out):
    # Negative near <= -1 and a positive normal c44.x put the near
    # product at or above the normal minimum. Keep both comparisons
    # ordered so NaNs take the far (black, opaque) result.
    return f"""    precise float nxD = sqrt(abs({distance}));
    [branch] if (FogNearMiddleFar.y > nxD) {{
        precise float nxX = (nxD + -FogNearMiddleFar.x) * FogNMFdist.x;
        {out}.xyz = nxX * FogMiddleCol.xyz + (float3)0.0;
        {out}.w = nxX * FogNearMiddleFar.w;
    }} else {{
        bool nxMiddle = FogNearMiddleFar.z > nxD;
        precise float nxY = nxColor((nxD + -FogNearMiddleFar.y).xxx, FogNMFdist.yyy).x;
        precise float3 nxMid = nxColor(nxY.xxx, -FogMiddleCol.xyz) + FogMiddleCol.xyz;
        precise float nxFarFog = mulz(nxY, -FogNearMiddleFar.w + 1.0) + FogNearMiddleFar.w;
        {out}.xyz = select(nxMiddle, nxMid, (float3)0.0);
        {out}.w = select(nxMiddle, nxFarFog, 1.0);
    }}"""


# Key of the exact instruction sequence, squared distance and output.
MESH_FOG = {
    0x18161e8508c7fb4d: (0xc45a6a490e1357ae, 'r0.x', 'r6'),
    0x50fbc464c050f4dc: (0x90fbacfced4b7fbc, 'r0.x', 'r0'),
    0x628d7474badf8c87: (0x4e9e09ae8fd02ed6, 'r0.w', 'r0'),
    0x63dba211f09cfa2e: (0xe6427f2028cb3aa6, 'r1.x', 'r0'),
    0x736d6a13f0311afd: (0x39d84ab143394c76, 'r0.x', 'r6'),
    0x776907c0bbff3a2c: (0x90fbacfced4b7fbc, 'r0.x', 'r0'),
    0x7d7b9634653fdb27: (0x313d4cb2de1069a3, 'r1.w', 'r0'),
    0x9373e6b1b65c15fb: (0xfa8e679c5706bdf1, 'r0.w', 'r0'),
    0xc0a01b9997dac5c8: (0x549e3a93489b1d22, 'r0.y', 'r4'),
    0xcf9def7451f09e23: (0xaa607f4bae8ff70b, 'r0.x', 'r8'),
    0xd03a50e8a124940e: (0x13eb24fefa043a32, 'r0.x', 'r5'),
    0xd7a4920fb48702d3: (0xf2988270361b5c80, 'r1.y', 'r0'),
    0xe70e22c9b3ad0486: (0x90e90b6e2254039b, 'r0.x', 'r7'),
}


def mesh_fog(decl, body, vs):
    for name, i in (('FogNearMiddleFar', 43), ('FogNMFdist', 44),
                    ('FogMiddleCol', 45), ('FogFarCol', 46)):
        value = (f'regs[{i}]' if 'cbuffer Registers {' in decl else
                 f'vk::RawBufferLoad<float4>(g_PushConstants.VertexShaderConstants + {i * 16}, 0x10)')
        assert decl.count(f'#define {name} {value}\n') == 1
    key, distance, out = MESH_FOG[vs]
    start = body.index('vectorResult.', body.index('\tif (((2u) != 0) == true)'))
    end = body.index('\n\t}', body.index('.yw = select(', body.index('FogNearMiddleFar'))) + 3
    assert source_key(body[start:end]) == key, f'unexpected fog block {vs:016x}'
    fog = '\n' + fog_ramps(distance, out) + '\n    }'
    return body[:start] + fog + body[end:]


MESH_LIGHTS = {
    0x50fbc464c050f4dc: (0xb088f4c73eef1035,),
    0xd7a4920fb48702d3: (0x2b5e63053cfe52c3,),
    0x7d7b9634653fdb27: (0x396d38c7c6f9f458, 0x7c97a40580ccf3be,),
    0xe70e22c9b3ad0486: (0x896615ef72721cb2, 0xf78efdba24edacf9,),
    0xc0a01b9997dac5c8: (0x41d5a7fbc9fb9c0a, 0xdd1abf555542a140,),
    0x63dba211f09cfa2e: (0x414a45b08ea626e3, 0x81e45752293cf982,),
    0xcf9def7451f09e23: (0xee2d4c8978f6dc09, 0x75a7235a744f8922,),
    0x736d6a13f0311afd: (0x99c979bed0b59471, 0xe2d7bb654d6371d0,),
    0xd03a50e8a124940e: (0xcbeaf1d4fb21c930, 0xe01add9d3540758d,),
    0x18161e8508c7fb4d: (0xf6d704cc436124bc, 0xfea5043a9cef9631,),
    0x628d7474badf8c87: (0xeda34affa480827f, 0xde9f4c164a8be198,),
    0x776907c0bbff3a2c: (0x7bd9cbf13b0a5d8f,),
    0x9373e6b1b65c15fb: (0xa95cf0615b920932, 0x453259d2f1124b53,),
}


# Keep four profiles on the per-channel selects. Their generated DKSH
# was the same size or longer with a broadcast scalar. This list also
# selects the CPU color check in DirectionalLight::positiveRGB.
SIGNED_LIGHT_RGB = (0x18161e8508c7fb4d, 0x628d7474badf8c87, 0x776907c0bbff3a2c, 0x9373e6b1b65c15fb)


def positive_rgb(body, expected=4):
    # Positive finite colors let a tiny scalar become +0 once before
    # multiplication. With a negative channel the sign could change.
    result, n = re.subn(r'nxColor\((\w+\.([xyzw])\2\2, DirLightCol\([0-3]\)\.xyz)\)', r'nxLightColor(\1)', body)
    assert n == expected
    return result


def mesh_lights(body, vs):
    # The first light is always enabled for these programs. Leave all
    # other predicates intact, including the guest's ordered W tests.
    starts = [m.start() for m in re.finditer(r'\tif \(\(\(32u\) != 0\) == true\)', body)]
    blocks = []
    for match in re.finditer(r'r\d+\.(?:xyz|yzw) = nxColor\(r\d+\.[xyzw]+, DirLightCol\(3\)\.xyz\) \+ r\d+\.(?:xyz|yzw);', body):
        end = match.end()
        if end < starts[0]:
            assert vs == 0xd7a4920fb48702d3
            continue
        begin = next(i for i in reversed(starts) if i < end and 'DirLightVec(0).' in body[i:end]
                     and 'nxDot(' in body[i:end])
        blocks.append(body[begin:end])
    assert tuple(map(source_key, blocks)) == MESH_LIGHTS[vs], f'changed lighting sequence {vs:016x}'
    # In these exact blocks the same three source lanes feed all four
    # lights. The CPU has checked that the other operand is finite and
    # normal. As for instances, the diffuse color test or specular abs
    # makes the sign of a zero product unobservable.
    for index, block in enumerate(blocks):
        # Keep the original diffuse products on the two tangent-space
        # programs. Their TEXCOORD outputs also consume the basis.
        if index == 0 and vs in (0x7d7b9634653fdb27, 0xc0a01b9997dac5c8):
            continue
        dot = r'(r\d+\.[xyzw] = )nxDot\((r\d+\.([xyzw]+)), -DirLightVec\(([0-3])\)\.([xyzw]+)\);'
        assert [m[3] for m in re.findall(dot, block)] == list('0123')
        var = f'nxLightVector{index}'

        def share(m):
            dst, src, swizzle, light, direction = m.groups()
            product = f'nxProduct{index}_{light}'
            init = ''
            if light == '0':
                xyz = src.split('.')[0] + '.' + swizzle[:3]
                init = f'{var} = select(abs({xyz}) < asfloat(0x00800000), (float3)0.0, {xyz});\n\t\t'
            scale = f'precise float3 {product} = {var} * -DirLightVec({light}).{direction[:3]};\n\t\t'
            last = ' + 0.0' if len(swizzle) == 4 else ''
            return init + scale + dst + f'{product}.x + {product}.y + {product}.z{last};'

        code = f'\tprecise float3 {var} = 0.0;\n' + re.sub(dot, share, block)
        body = body.replace(block, code)
    return body


def directional_vertex(src, vs, fog=False, curve=False):
    decl, body = src.split('void main(')
    assert vs == INSTANCE_HASH or any(vs == g[0] for g in GEOMETRY)
    native = 'cbuffer Registers { float4 regs[256]; };' in decl
    def constant(name, index):
        limit = 256 - index
        offset = f'({index} + min(INDEX, {limit-1}))'
        value = (f'regs[{offset}]' if native else
                 f'vk::RawBufferLoad<float4>(g_PushConstants.VertexShaderConstants + {offset} * 16, 0x10)')
        assert decl.count(f'#define {name}(INDEX) select((INDEX) < {limit}, {value}, 0.0)') == 1
    if vs == SKIN_DEPTH[0]:
        # The orthographic caster has no directional lighting. Validate
        # all three projection rows, including the four tiny entries.
        constant('ViewProj', 29)
        assert body.count('ViewProj(') == 4 and body.count('ViewProj(3).xyzw') == 1
        for row, component in enumerate('zwy'):
            scale = f'r1.{component}'
            expr = f'mulz(r1.{component * 4}, ViewProj({row}).xyzw)'
            assert body.count(expr) == 1
            lanes = 'yz' if row == 1 else 'xyz'
            value = (f'select(abs({scale}) < asfloat(0x00800000), (float{len(lanes)})0.0, '
                     f'{scale} * ViewProj({row}).{lanes})')
            zeros = '0.0, ' if row == 1 else ''
            body = body.replace(expr, f'float4({zeros}{value}, 0.0)')
        return decl + 'void main(' + body
    constant('DirLightVec', 71)
    constant('DirLightCol', 75)
    first, hemi, ambient = projection_profile(vs)
    projection = 'ViewProj' if first == 29 else 'WorldViewProj'
    constant(projection, first)
    if hemi != 'Dynamic':
        constant('HemisphereMat', 4)
    if ambient:
        value = ('regs[69]' if native else
                 'vk::RawBufferLoad<float4>(g_PushConstants.VertexShaderConstants + 1104, 0x10)')
        assert decl.count('#define AmbientLightP2 ' + value) == 1
    if vs == INSTANCE_HASH:
        # r0.w is 1 * c32.w. All three comparisons are ordered true
        # when that uniform is finite. Reject any intervening write.
        begin = 'r0.xyzw = mulz(r7.wwww, ViewProj(3).xyzw);'
        test = 'ps = abs(r0.w) >= 0.0;'
        assert body.count(begin) == 1 and body.count(test) == 3
        assert body.count('r7.w = 1.0;') == 1
        assert body.index('r7.w = 1.0;') < body.index(begin) < body.index(test)
        weight = body.split('r7.w = 1.0;', 1)[1].split(begin, 1)[0]
        tail = body.split(begin, 1)[1].rsplit(test, 1)[0]
        for target, region in (('r7', weight), ('r0', tail)):
            assert not re.search(rf'\b{target}(?:\.[xyzw]*w[xyzw]*)?\s*=', region)
        body = body.replace(test, 'ps = 1.0;')

    body, dots = re.subn(r'dotz\((r\d+\.[xyzw]+, -DirLightVec\([0123]\)\.(?:xyz|zxy|zxyw))\)',
                         r'nxDot(\1)', body)
    # Only a scalar broadcast can share the tiny-operand comparison.
    body, colors = re.subn(r'mulz\((r\d+\.(?:xxx|yyy|zzz|www), DirLightCol\([0123]\)\.xyz)\)',
                           r'nxColor(\1)', body)
    expected = {**dict.fromkeys(DIFFUSE_ONLY, 4), 0xd7a4920fb48702d3: 6}
    assert dots >= 4 and colors == expected.get(vs, 8)
    if vs in DIFFUSE_ONLY:
        assert 'SpeqObjCol' not in body
    else:
        spec = ('regs[67]' if native else
                'vk::RawBufferLoad<float4>(g_PushConstants.VertexShaderConstants + 1072, 0x10)')
        assert decl.count('#define SpeqObjCol ' + spec) == 1
        power = 'mulz(SpeqObjCol.w, r0.x)'
        assert body.count(power) == 4
        body = body.replace(power, 'select(abs(r0.x) < asfloat(0x00800000), 0.0, SpeqObjCol.w * r0.x)')
        body, n = re.subn(r'mulz\((r\d+\.(?:xyz|yzw), SpeqObjCol\.xyz)\)', r'nxNonzero(\1)', body)
        assert n == 1
    if vs != INSTANCE_HASH:
        # Only rows for enabled lights reach this code at runtime. The
        # upload checks that X is normal and Y is tiny, including signed
        # zero. Keep +0 in the original position for dot and scalar forms.
        constant('PointLightAtt', 104)
        original = body
        dot = r'dotz\((r\d+\.)([xyzw])[xyzw], PointLightAtt\(([0-3])\)\.xy\)'
        body, dots = re.subn(dot, r'(nxNonzero(\1\2, PointLightAtt(\3).x) + 0.0)', body)
        body, ys = re.subn(r'mulz\(r\d+\.[xyzw], PointLightAtt\([0-3]\)\.y\)', '0.0', body)
        body, xs = re.subn(r'mulz\((r\d+\.[xyzw], PointLightAtt\([0-3]\)\.x)\)', r'nxNonzero(\1)', body)
        assert (dots, xs, ys) in ((4, 0, 0), (0, 4, 4))
        if curve:
            # Keep all point light coefficients, in particular the linear
            # term used by the arena lights in Mission 01.
            body = original
        # The normal-map pair projects a second basis into TEXCOORD2/3.
        # The existing directional guard includes all three components.
        basis = r'mulz\((r\d+\.(?:xyzw|yx), -DirLightVec\([01]\)\.(?:yyxx|zz))\)'
        body, n = re.subn(basis, r'nxNonzero(\1)', body)
        assert n == (4 if vs in (0x7d7b9634653fdb27, 0xc0a01b9997dac5c8) else 0)
    body = projected_light(body, projection, hemi, ambient)
    body = reuse_view_math(body, vs)
    if vs != INSTANCE_HASH:
        body = mesh_lights(body, vs)
        if vs not in SIGNED_LIGHT_RGB:
            body = positive_rgb(body, colors)
    if fog:
        body = mesh_fog(decl, body, vs)
    helpers = DIRECTIONAL_HELPERS + PROJECT_HELPERS
    if vs != INSTANCE_HASH:
        helpers = POINT_HELPERS + helpers.lstrip('\n')
    if 'oTexCoord7.xyzw =' in body:
        constant('ShadowMat_WLPB' if vs == INSTANCE_HASH else 'ShadowMat_LPB', 8)
        body = project_shadow(body, vs == INSTANCE_HASH)
        helpers += SHADOW_HELPERS
    return decl + helpers + 'void main(' + body


def fixed_points(src, points):
    # The normal mesh profile already proves lights 2 and 3 are off.
    # Keep the original distance, attenuation, edge tests and all live
    # arithmetic. Set the two remaining enable bits for the exact mask.
    assert points in (0, 1)
    assert (LIGHT_MASK & 0x1e00) == 0x1800
    for i in range(2):
        bit = 512 << i
        gate = f'g_Booleans(0) & {bit}u'
        assert src.count(gate) == 1
        src = src.replace(gate, f'{bit if i < points else 0}u')
    return src


def zero_mesh_color(src):
    # Slot 0 is the only enabled point light. When its c100 RGB lanes
    # have exponent zero, Xenos mulz selects +0 even for NaN inputs.
    # Keep the radius test and the conditional addition to the accumulator.
    offset = '(100 + min(INDEX, 155))'
    col = (f'regs[{offset}]' if 'cbuffer Registers {' in src else
           f'vk::RawBufferLoad<float4>(g_PushConstants.VertexShaderConstants + {offset} * 16, 0x10)')
    assert src.count(f'#define PointLightCol(INDEX) select((INDEX) < 156, {col}, 0.0)') == 1
    color = r'mulz\(r\d+\.[xyzw]{3}, PointLightCol\(0\)\.[xyz]{3}\)'
    src, n = re.subn(color, '(float3)0.0', src)
    assert n == 1
    return src


def vertex_mode(src, vs, mode):
    if mode == VertexMode.FULL:
        return src
    if mode.paired:
        src = paired_vertex(src)
        if mode == VertexMode.PAIRED:
            return src
    result = directional_vertex(src, vs, mode.fog, mode.curve)
    if mode.points is not None:
        result = fixed_points(result, mode.points)
        if mode.dark:
            result = zero_mesh_color(result)
    return result


def geometry_modes(program):
    if program in COLOR_STRIPS:
        return ((False, VertexMode.FULL), (False, VertexMode.PAIRED))
    if program in STATIC_DEPTH:
        return ((False, VertexMode.FULL),)
    if program == SKIN_DEPTH:
        return ((False, VertexMode.FULL), (False, VertexMode.DIRECTIONAL_FULL))
    modes = ((False, VertexMode.FULL), (True, VertexMode.FULL))
    if program[1] in PAIRED_ORIGINAL + PAIRED_MATERIAL:
        for mode in (VertexMode.PAIRED, VertexMode.DIRECTIONAL):
            modes += ((False, mode), (True, mode))
    modes += ((False, VertexMode.DIRECTIONAL_FULL), (True, VertexMode.DIRECTIONAL_FULL))
    if any(m == VertexMode.DIRECTIONAL for _, m in modes):
        modes += ((False, VertexMode.FOG), (True, VertexMode.FOG))
    # The full shadow interface costs extra registers on these two
    # Maxwell programs. Leave both input layouts on the general ramps.
    if program[0] not in (0x63dba211f09cfa2e, 0x776907c0bbff3a2c):
        modes += ((False, VertexMode.FOG_FULL), (True, VertexMode.FOG_FULL))
    if (False, VertexMode.FOG) in modes:
        modes += ((False, VertexMode.CURVE), (True, VertexMode.CURVE))
    if (False, VertexMode.FOG_FULL) in modes:
        modes += ((False, VertexMode.CURVE_FULL), (True, VertexMode.CURVE_FULL))
    # Preserve both dynamic light branches for the two tangent-space
    # skin programs. Folding them changes NaN signs on malformed poses.
    if program[0] in (0x7d7b9634653fdb27, 0xc0a01b9997dac5c8):
        return modes
    if (False, VertexMode.FOG) in modes:
        modes += ((False, VertexMode.FOG_ZERO), (False, VertexMode.FOG_ONE), (False, VertexMode.FOG_DARK))
    if (False, VertexMode.FOG_FULL) in modes:
        modes += ((False, VertexMode.FOG_ZERO_FULL), (False, VertexMode.FOG_ONE_FULL), (False, VertexMode.FOG_DARK_FULL))
    return modes


def geometry_name(program, three, mode=VertexMode.FULL):
    stem = ('geometry3_' if three else 'geometry_') + f'{program[0]:016x}_vs'
    return MODE_PREFIX[mode] + stem


def geometry_inputs(program):
    if program in STATIC_DEPTH:
        return (3,)
    return {20: (4, 1), 24: (4, 2), 28: (4, 3), 32: (4, 4), 36: (4, 4), 44: (4, 4, 2), 48: (4, 4, 3)}[geometry_stride(program)]


def geometry_stream(decl, main, program):
    # Slot 95 uses the original vertex ID before any joint lookup. Fail
    # generation if it ever comes from arithmetic or a modified register.
    vertex = 'in uint iVertexId : SV_VertexID,'
    assert main.count(vertex) == 1 and main.count('iVertexId') == 2
    assert 'float4 r0 = float4(iVertexId, 0.0, 0.0, 0.0);' in main
    fetches = re.findall(r'vfetchIndex = (r\d+\.[xyzw]);', main)
    assert fetches and set(fetches) == {'r0.x'}
    assert not re.search(r'\br0(?:\.[xyzw]*x[xyzw]*)? = ',
                         main.split('float4 r0 = ', 1)[1].rsplit('vfetchIndex = r0.x;', 1)[0])
    n = geometry_stride(program) // 4
    swap = 'nxFetchSwap' if 'cbuffer Shared {' in decl else 'memExportSwap32'
    words = []
    for i, width in enumerate(geometry_inputs(program)):
        kind = 'uint' if width == 1 else f'uint{width}'
        vertex += f'\n    [[vk::location({i})]] in {kind} packed{i} : TEXCOORD{i},'
        words += [f'{swap}(packed{i}.{c}, 2u)' for c in 'xyzw'[:width]]
    main = main.replace('in uint iVertexId : SV_VertexID,', vertex)
    fields = [(0, '57, false, true', 'xyz', 'asfloat(uint3('+','.join(words[:3])+'))')]
    if program in STATIC_DEPTH:
        normals, uvs = (), ()
    elif program in COLOR_STRIPS:
        normals, uvs = ([3] if n == 6 else []), [n - 1]
        w = words[n - 2]
        fields.append((n - 2, '6, false, false', 'zyxw',
                       f'vfetchNormalize(uint4({w}, {w} >> 8, {w} >> 16, {w} >> 24) & 0xFF, 8, false, false).zyxw'))
    elif program[3]:
        # Joint IDs are unsigned bytes. The final fetch uses only xy of a
        # four-half attribute, so the last dword is never consumed.
        # Direct extraction from the big-endian bytes in slot 95.
        if n == 8:
            fields.append((3, '6, false, true', 'xy', 'float2(packed0.w >> 24u, (packed0.w >> 16u) & 255u)'))
        else:
            fields.append((3, '6, false, true', 'yx', 'float2((packed0.w >> 16u) & 255u, packed0.w >> 24u)'))
        normals = [] if program == SKIN_DEPTH else [4] + ([n - 3] if n >= 11 else [])
        uvs = range(5, n - 1)
    else:
        normals, uvs = ([3, 7] if n == 8 else [3]), range(4, 5 if program[0] in MESH_UV else n)
    for i in normals:
        w = words[i]
        order = ('zxy' if i == 3 else 'yzx') if n == 8 and not program[3] else 'xyz'
        if program in COLOR_STRIPS:
            order = 'xzy'
        fields.append((i, '16, true, false', order,
                       f'vfetchNormalize(uint4({w} & 0x7FF, ({w} >> 11) & 0x7FF, {w} >> 22, 0), '
                       f'uint4(11,11,10,1), true, false).{order}'))
    for i in uvs:
        if i in normals:
            continue
        swizzle = 'yx' if (not program[3] and program[0] not in MESH_UV and i == 4) or (n == 12 and i == 5) else 'xy'
        if program in COLOR_STRIPS:
            swizzle = 'yx'
        fmt = 32 if program[3] and i == n - 2 else 31
        fields.append((i, f'{fmt}, false, true', swizzle, f'f16tof32(uint2({words[i]}, {words[i]} >> 16)).{swizzle}'))
    for i, args, swizzle, value in fields:
        old = f'vfetchRaw(vfetchIndex, 95, {n}, {i}, {args}, 0, false).{swizzle}'
        assert main.count(old) == 1, old
        if program[3] and i in normals:
            value = f'({value})'
        elif not (program[3] and i == 3):
            value = f'({value} * exp2(float(0)))'
        main = main.replace(old, value)
    assert 'vfetchRaw(' not in main
    return main


# TU3 joint blocks, from first slot-95 load through final weighted sum.
# Check the original guest register schedule before assigning the live
# outputs below. A change to any fetch, swizzle or multiply fails the build.
# Each entry lists the source key, weight, position/normal/tangent inputs,
# final guest instruction, and the corresponding live result lanes.
SKIN_BLOCKS = {
    0xd03a50e8a124940e: (0x4119e1771ae498a4, 'r4.y', ('r12', 'r8'),
                         'r1.yzw = mulz(r2.yxz, r4.yyy) + r1.xyz;',
                         ('r6.xyz = nxP.xyz;', 'r1.yzw = nxN.xzy;')),
    0x7d7b9634653fdb27: (0x05095cb025e44fd0, 'r6.y', ('r13', 'r7', 'r10'),
                         'r1.xyz = mulz(r7.zxy, r6.yyy) + r4.zyx;',
                         ('r3.xyzw = float4(nxN.xz, nxT.x, nxN.y);', 'r0.zw = nxT.zy;', 'r1.xyz = nxP.yxz;')),
    0xe70e22c9b3ad0486: (0x7b717b22fee72537, 'r6.y', ('r13', 'r9'),
                         'r1.xyz = mulz(r5.yxz, r6.yyy) + r3.xyz;',
                         ('r4.yzw = nxP.xyz;', 'r1.xyz = nxN.xzy;')),
    0xc0a01b9997dac5c8: (0x35b00ed00af28754, 'r7.y', ('r14', 'r5', 'r10'),
                         'r2.xyz = mulz(r5.zxy, r7.yyy) + r3.zyx;',
                         ('r4.xyzw = float4(nxN.xz, nxT.x, nxN.y);', 'r1.zw = nxT.zy;', 'r2.xyz = nxP.yxz;')),
    SKIN_DEPTH[0]: (0xe0819acfa13380ba, 'r0.z', ('r4',), 'r1.xyzw = r2.xyzw + r1.xzyw;',
                    ('r1.x = (c255.x + r1.w) + 0.0;', 'r1.yzw = nxP.zxy;')),
}


SKIN_PRODUCT = """
precise float3 nxBoneProduct(float a, float3 b) {
    return select(abs(a) < asfloat(0x00800000), (float3)0.0, a * b);
}
"""


def skin_block(main, program, joint, row, limit):
    expected, weight, vectors, last, outputs = SKIN_BLOCKS[program[0]]
    end = main.index(last) + len(last)
    block = main[main.index('\tvfetchIndex = r0.x;'):end]
    assert source_key(block) == expected, f'unexpected skin block {program[0]:016x}'
    begin = main.index(f'\tvfetchIndex = {joint};')
    regs = re.findall(r'\b(r\d+)\.xyzw = vfetchRaw\(vfetchIndex, 94, 12, \d+, 38, false, true, 0, false\)\.xyzw;',
                      main[begin:end])
    assert len(regs) == len(set(regs)) == 6
    # The primary index is an integer byte. In the depth program its
    # fractional part is exactly zero and its floor equals the index.
    def load(index, addr):
        values = []
        for i, reg in enumerate(regs[index:index + 3]):
            expr = row.replace('INDEX', f'3u * {addr} + {i}u')
            values.append(f'{reg}.xyzw = ({expr} * exp2(float(0))).xyzw;')
        return values

    def transform(index, vec):
        dots = [f'dotz({vec}.wzxy, {reg}.wzxy)' for reg in regs[index:index + 3]]
        assert all(dot in block for dot in dots)
        return 'float3(' + ', '.join(dots) + ')'

    # Xenos mulz(x,+/-0) is +0 for every x. Only these two bit patterns
    # can bypass the second joint. A nonzero half is normal in float32
    # or non-finite, so only the difference still needs the tiny check.
    # A floating comparison here would mishandle NaN weights under DXC.
    def joint_rows(index, byte, target):
        # The coefficient check covers all three rows. Keep the original
        # order and tiny tests on arbitrary float32 position inputs.
        def col(c):
            return 'float3(' + ', '.join(f'{r}.{c}' for r in regs[index:index + 3]) + ')'
        lines = load(index, byte)
        fast, ordinary = [], []
        for tag, vec in zip('PNT', vectors):
            assert f'{vec}.w = {int(tag == "P")}.0;' in block
            name = f'nx{target}{tag}'
            lines.append(f'precise float3 {name};')
            if tag == 'P':
                terms = [col('w')] + [f'nxBoneProduct({vec}.{c}, {col(c)})' for c in 'zxy']
            else:
                # Signed normalized 11:11:10 lanes are zero or >= 2^-10
                # in magnitude. With coefficients in [2^-48, 2^10] the
                # nonzero products and partial sums lie on a 2^-81 grid,
                # well above the subnormal range. W is +0. Preserve the
                # z,x,y order and turn any final negative zero back to +0.
                terms = [f'{vec}.{c} * {col(c)}' for c in 'zxy'] + ['(float3)0.0']
            fast.append(f'{name} = ' + ' + '.join(terms) + ';')
            ordinary.append(f'{name} = {transform(index, vec)};')
        lines += [f'[branch] if ({byte} < nxRegularJoints)', '{']
        lines += ['\t' + line for line in fast] + ['}', 'else', '{']
        return lines + ['\t' + line for line in ordinary] + ['}']

    primary = [f'uint nxRegularJoints = {limit};'] + joint_rows(0, '(packed0.w >> 24u)', 'A')
    second = joint_rows(3, '((packed0.w >> 16u) & 255u)', 'B')
    final = []
    for tag, vec in zip('PNT', vectors):
        primary.append(f'precise float3 nxD{tag} = 0.0;')
        second.append(f'precise float3 diff{tag} = nxB{tag} + -nxA{tag};')
        second.append(f'nxD{tag} = select(abs(diff{tag}) < asfloat(0x00800000), float3(0,0,0), diff{tag} * {weight});')
        # Keep the guest order and the final addition even at zero weight.
        operands = f'nxA{tag} + nxD{tag}' if program == SKIN_DEPTH else f'nxD{tag} + nxA{tag}'
        final.append(f'precise float3 nx{tag} = {operands};')
    lines = primary + [f'[branch] if ((asuint({weight}) << 1u) != 0u)', '{']
    lines.extend('\t' + line for line in second)
    lines += ['}'] + final + list(outputs)
    if program[0] == 0xe70e22c9b3ad0486:
        # Here r0.w receives a truncated unsigned byte, so all three
        # ordered comparisons succeed. Other programs can test a normal.
        init = 'ps = trunc(r1.w);\n\tr0.x = vectorResult.x;\n\tr0.w = ps;'
        test = 'ps = abs(r0.w) >= 0.0;'
        rest = main[end:]
        assert joint == 'r1.w' and rest.count(init) == 1 and rest.count(test) == 3
        before, after = rest.split(init)
        assert test not in before
        for reg, region in (('r1', before), ('r0', after.rsplit(test, 1)[0])):
            assert not re.search(rf'\b{reg}(?:\.[xyzw]*w[xyzw]*)?\s*=', region)
        main = main[:end] + rest.replace(test, 'ps = 1.0;')
    return main[:begin] + '\t' + '\n\t'.join(lines) + '\n' + main[end:]


def color_strip(src, program):
    check_raw_fetch(src, 'vertex color', 0x80000000)
    mask = COLOR_MASK[program]
    seen = 0

    def fold(m):
        nonlocal seen
        bit = int(m[1])
        if not (mask & bit):
            return m[0]
        seen |= bit
        return f'{program[2] & bit}u'

    src = re.sub(r'g_Booleans\(0\) & (\d+)u', fold, src)
    assert seen == mask and program[2] == 2
    assert 'g_Booleans(0) & 4u' in src and 'g_Booleans(0) & 1u' in src
    return src


def static_depth(src, program):
    # Each of the two original shaders reads only the position. Check
    # both the register offset and complete reduction before folding W.
    check_raw_fetch(src, 'static depth', 0x80000000)
    decl, body = src.split('void main(')
    offset = '(21 + min(INDEX, 234))'
    value = (f'regs[{offset}]' if 'cbuffer Registers {' in decl else
             f'vk::RawBufferLoad<float4>(g_PushConstants.VertexShaderConstants + {offset} * 16, 0x10)')
    assert decl.count(f'#define WorldViewProj(INDEX) select((INDEX) < 235, {value}, 0.0)') == 1
    assert body.count('WorldViewProj(') == 4 and body.count('vfetchRaw(') == 1
    stride = geometry_stride(program) // 4
    fetch = f'r1.xyz = vfetchRaw(vfetchIndex, 95, {stride}, 0, 57, false, true, 0, false).xyz;'
    assert fetch in body
    assert 'r0.xyzw = mulz(r1.zzzz, WorldViewProj(2).xyzw) + WorldViewProj(3).xyzw;' in body
    assert 'r0.xyzw = mulz(r1.yyyy, WorldViewProj(1).xyzw) + r0.xyzw;' in body
    assert 'oPos.xyzw = mulz(r1.xxxx, WorldViewProj(0).xyzw) + r0.xyzw;' in body
    for row, c in enumerate('xyz'):
        old = f'mulz(r1.{c * 4}, WorldViewProj({row}).xyzw)'
        assert body.count(old) == 1
        body = body.replace(old, f'float4(nxColor(r1.{c * 3}, WorldViewProj({row}).xyz), 0.0)')
    return decl + DIRECTIONAL_HELPERS + 'void main(' + body


def check_joint_output(shader, program):
    # The shader clips at abs(SupDel - TEXCOORD6.y) < 0.0001. With
    # ordinary perspective interpolation, a covered sample of byte+0.1
    # stays in [0, 256], including the guest snap near whole numbers.
    # Check the source, every register transfer, and the varying itself.
    vs, ps = program[:2]
    assert program[3] and JOINT_SHADOW[ps] == vs
    src = shader.split('void main(')[1]
    assert src.count('float4 c255 = asfloat(uint4(0x3F800000, 0x0, 0x3DCCCCCD, 0x0));') == 1
    first = re.search(r'(r\d+)\.xw = float2\(\(packed0.w >> 16u\) & 255u, packed0.w >> 24u\);', src)
    lane = 'w'
    if not first:
        first = re.search(r'(r\d+)\.yz = float2\(packed0.w >> 24u, \(packed0.w >> 16u\) & 255u\);', src)
        lane = 'y'
    assert first

    def transfer(start, reg, lane, pattern):
        tail = src[start:]
        match = re.search(pattern, tail)
        assert match and not re.search(rf'\b{reg}(?:\.[xyzw]*{lane}[xyzw]*)?\s*=(?!=)', tail[:match.start()])
        return match, start + match.end()

    _, at = transfer(first.end(), first[1], lane, rf'ps = trunc\({first[1]}\.{lane}\);')
    tmp, at = transfer(at, 'ps', '', r'(r\d+)\.([xyzw]) = ps;')
    _, at = transfer(at, tmp[1], tmp[2], rf'vectorResult\.y = {tmp[1]}\.{tmp[2]} \+ c255\.z;')
    tex, at = transfer(at, 'vectorResult', 'y', r'(r\d+)\.y = vectorResult\.y;')
    _, at = transfer(at, tex[1], 'y', rf'oTexCoord6\.xy = {tex[1]}\.xy;')
    assert not re.search(r'\boTexCoord6(?:\.[xyzw]*y[xyzw]*)?\s*=', src[at:])
    assert 'nointerpolation' not in src and 'noperspective' not in src


def geometry_vertex(src, program, three, mode=VertexMode.FULL):
    assert program in GEOMETRY and (three, mode) in geometry_modes(program)
    if program in STATIC_DEPTH:
        src = static_depth(src, program)
    elif program in COLOR_STRIPS:
        src = color_strip(src, program)
    elif program != SKIN_DEPTH:
        src = lighting_vertex(src, program, three)
    else:
        assert not three
        check_raw_fetch(src, "depth", 0xc0000000)
        assert src.count("uint endian = constant.y & 3;") == 1
        src = src.replace("uint endian = constant.y & 3;", "uint endian = 2u;")
    decl, main = src.split("void main(")
    assert main.count("eMWritten") == 2 and "uint eMWritten = 0;" in main
    if program[3]:
        # Each joint number comes directly from an unsigned byte. The host
        # requires the complete 256-entry range before selecting this program.
        # The compact skin pair places X in r0.y and Y in r0.z.
        # The other pairs reverse the components in a .xw destination.
        direct = program[0] == 0xd03a50e8a124940e
        mask, order = ('yz', 'xy') if direct else ('xw', 'yx')
        dst, = re.findall(rf'(r\d+)\.{mask} = vfetchRaw\(vfetchIndex, 95, \d+, 3, 6, false, true, 0, false\)\.{order};', main)
        first, second = (dst + '.' + mask[order.index(c)] for c in 'xy')
        reads = re.findall(r'vfetchIndex = (r\d+\.[xyzw]);', main)
        assert reads[-4:] == [first] * 2 + [second] * 2
        span = main.split(f'{dst}.{mask} = ', 1)[1].rsplit('vfetchIndex = '+second+';', 1)[0]
        assert not re.search(rf'\b{dst}(?:\.[xyzw]*[{mask}][xyzw]*)? = ', span)
        if 'cbuffer Shared {' in decl:
            decl += '[[vk::binding(3)]] cbuffer Palette { uint4 boneRow[768]; uint4 boneMeta; };\n'
            row = 'asfloat(boneRow[INDEX])'
            limit = 'boneMeta.x'
        else:
            addr = 'vk::RawBufferLoad<uint64_t>(g_PushConstants.SharedConstants + 1472u, 8)'
            row = f'vk::RawBufferLoad<float4>({addr} + 16u * (INDEX), 16)'
            limit = f'vk::RawBufferLoad<uint>({addr} + 12288u, 4)'
        decl += SKIN_PRODUCT
        main = skin_block(main, program, first, row, limit)
        assert 'vfetchRaw(vfetchIndex, 94,' not in main
    main = geometry_stream(decl, main, program)
    shader = decl + 'void main(' + main
    result = vertex_mode(shader, program[0], mode)
    if program[1] in JOINT_SHADOW and (mode == VertexMode.DIRECTIONAL_FULL or (mode.fog and not mode.paired)):
        check_joint_output(result, program)
    return result


def geometry_table(lines, embed):
    # RunCreateShader stores one skin profile per vertex shader. The
    # primary and alternate fragment IDs are checked on each draw.
    skins = [vs for vs, ps, flags, skinned in GEOMETRY if skinned]
    assert len(skins) == len(set(skins))
    lines.append('#include "packaging/switch/lighting_vertex.h"')
    for program in LIGHT_PROGRAMS:
        vs = program[0]
        expected = str(vs in DIFFUSE_ONLY).lower()
        lines.append(f'static_assert(ng2::nx::DirectionalLight::diffuseOnly({vs:#x}ULL) == {expected});')
    for vs in [INSTANCE_HASH] + [g[0] for g in LIGHT_PROGRAMS]:
        first, hemi, ambient = projection_profile(vs)
        cfg = f'ng2::nx::ProjectionLight::profile({vs:#x}ULL)'
        lines.append(f'static_assert({cfg}.first == {first} && {cfg}.ambient == {str(ambient).lower()} && '
                     f'{cfg}.hemi == ng2::nx::ProjectionLight::Hemisphere::{hemi});')
    lines.append('static_assert(ng2::nx::DepthProjection::first == 29);')
    lines.append(f'static_assert(ng2::nx::GeometryVertex::depth == {SKIN_DEPTH[0]:#x}ULL);')
    lines.append('static_assert(ng2::nx::DepthProjection::meshFirst == 21);')
    assert {geometry_stride(g) for g in STATIC_DEPTH} == {20, 32}
    lines.append('static_assert(ng2::nx::GeometryVertex::paletteBytes == 12288);')
    lines.append('static_assert(ng2::nx::GeometryVertex::paletteUploadBytes == 12544);')
    lines.append('static_assert(ng2::nx::GeometryVertex::minCoeff == 0x27800000u);')
    lines.append('static_assert(ng2::nx::GeometryVertex::maxCoeff == 0x44800000u);')
    lines.append('static_assert(ng2::nx::GeometryVertex::directionalOffset == 4);')
    lines.append('static_assert(ng2::nx::GeometryVertex::directionalFullOffset == 6);')
    lines.append('static_assert(ng2::nx::GeometryVertex::fogOffset == 8);')
    lines.append('static_assert(ng2::nx::GeometryVertex::fogFullOffset == 10);')
    for mode in VertexMode:
        if mode.points is not None:
            args = f'{str(mode.paired).lower()}, {2 if mode.dark else mode.points}'
            lines.append(f'static_assert(ng2::nx::GeometryVertex::pointOffset({args}) == {2 * int(mode)});')
    lines.append(f'static_assert(ng2::nx::GeometryVertex::curveOffset == {2 * VertexMode.CURVE});')
    lines.append(f'static_assert(ng2::nx::GeometryVertex::curveFullOffset == {2 * VertexMode.CURVE_FULL});')
    lines.append(f'static_assert(ng2::nx::GeometryVertex::variants == {2 * len(VertexMode)});')
    items = []
    for i, program in enumerate(GEOMETRY):
        vs, ps, flags, matrix = program
        codes = ['{}'] * (2 * len(VertexMode))
        for three, mode in geometry_modes(program):
            name = geometry_name(program, three, mode)
            symbol, size = embed(name, program, three, mode)
            codes[2 * int(mode) + int(three)] = f'{{{symbol}, {size}}}'
        alt = LIGHT_ALTERNATES.get(vs, 0)
        # Per fragment, bit 0 selects the original, bit 1 its material.
        pair_mask = sum(((p in PAIRED_ORIGINAL) | (int(p in PAIRED_MATERIAL) << 1)) << shift
                        for p, shift in ((ps, 0), (alt, 2)))
        assert bool(pair_mask) == any(m.paired for _, m in geometry_modes(program))
        items.append(f'{{{vs:#x}ULL, {ps:#x}ULL, {alt:#x}ULL, {geometry_stride(program)}, '
                     f'{{{", ".join(codes)}}}, {str(matrix).lower()}, {pair_mask}, {COLOR_MASK.get(program, 0):#x}}}')
    lines.append('extern const ng2::nx::GeometryVertex g_ng2Geometry[] = {' + ',\n'.join(items) + '};')
    lines.append(f'static_assert(ng2::nx::GeometryVertex::count == {len(items)});')


def check_geometry(text, program, mode=VertexMode.FULL):
    if mode.paired:
        # A paired vertex shader may be attached only to its primary
        # non-shadow PS or to the material variants of this pair.
        assert 'out_var_TEXCOORD7' not in text
        assert ((program in LIGHT_PROGRAMS and sum(not m.curve and m.points is None for _, m in geometry_modes(program)) in (10, 12)) or
                (program in COLOR_STRIPS and len(geometry_modes(program)) == 2))
        vs, ps = program[:2]
        consumers = [f'{ps:016x}_ps'] if ps in PAIRED_ORIGINAL else []
        for h in (ps, LIGHT_ALTERNATES.get(vs)):
            if h in PAIRED_MATERIAL:
                consumers.append(f'material_{h:016x}_ps')
        assert consumers
        for name in consumers:
            for suffix in ('.glsl', '.alpha.glsl'):
                fragment = (OUT/'nx'/(name+suffix)).read_text()
                check_inputs(fragment, name)
                used = set(map(int, re.findall(r'layout\(location = (\d+)\) in vec4', fragment)))
                assert used and used <= LIGHT_OUTPUTS[ps] - {7}, name
    check_shared_reads(text, 'geometry', fetch=False)
    locations = geometry_inputs(program)
    vin = ','.join(str(i) for i in range(len(locations)))
    ubo = 'd' if program[3] else '5'
    assert f'ubo={ubo} ssbo=0 tex=0 texb= vin={vin}\n' in text and 'Guest' not in text
    assert re.findall(r'layout\(location = (\d+)\) in (\w+) ', text) == [
        (str(i), 'uint' if width == 1 else f'uvec{width}') for i, width in enumerate(locations)]
    if program[3]:
        assert 'uvec4 boneRow[768];\n    uvec4 boneMeta;' in text
        # Keep each joint ID test after the three matching loads and the
        # entire second transform inside the exact nonzero-weight branch.
        # A float comparison would also skip NaN weights.
        guard = re.search(r'^    if \(\(floatBitsToUint\(\w+\.[yz]\) << 1u\) != 0u\)\n    \{\n'
                          r'(.*?)^    \}', text, re.M | re.S)
        assert guard and text.count('Palette.boneRow[') == 6
        indices = ('(param_var_packed0.w >> 24u)', '((param_var_packed0.w >> 16u) & 255u)')
        for part, index in zip((text[:guard.start()], guard[1]), indices):
            test = f'if ({index} < Palette.boneMeta.x)'
            before, after = part.split(test)
            rows = [line for line in before.splitlines() if 'Palette.boneRow[' in line]
            assert len(rows) == 3 and all(index in line for line in rows)
            assert after.lstrip().startswith('{') and '    else' in after
    if program[0] in LIGHT_ALTERNATES:
        for suffix in ('.glsl', '.alpha.glsl'):
            pixel = f'{LIGHT_ALTERNATES[program[0]]:016x}_ps'
            fragment = (OUT/'nx'/(pixel+suffix)).read_text()
            check_inputs(fragment, pixel)
            used = set(map(int, re.findall(r'layout\(location = (\d+)\) in vec4', fragment)))
            assert used and used <= LIGHT_OUTPUTS[program[1]]


def lighting_table(lines, symbols):
    assert len(symbols) == len(LIGHT_PROGRAMS)
    lines.append('#include "packaging/switch/lighting_vertex.h"')
    for field, value in (("count", len(symbols)), ("mask", LIGHT_MASK), ("endian", LIGHT_ENDIAN),
                         ("threeMask", THREE_LIGHT_MASK), ("threeBits", THREE_LIGHT_BITS)):
        lines.append(f"static_assert(ng2::nx::LightingVertex::{field} == {value:#x});")
    lines.append("extern const ng2::nx::LightingVertex g_ng2Lighting[] = {")
    for (vs, ps, flags, matrix), variants in zip(LIGHT_PROGRAMS, symbols):
        assert len(variants) == 2
        code = ', '.join(f'{{{symbol}, {size}}}' for symbol, size in variants)
        lines.append(f"  {{{vs:#x}ULL, {ps:#x}ULL, {flags:#x}, {str(matrix).lower()}, {{{code}}}, {LIGHT_ALTERNATES.get(vs, 0):#x}ULL}},")
    lines.append("};")


def check_shared_reads(glsl, name, *, fetch=True):
    """Fail closed on changes to binding 2 in a compact draw program."""
    indices = re.findall(r"\bShared\.sc\[(\d+)u?\]", glsl)
    if (glsl.count("binding = 2,") != 1 or glsl.count("uvec4 sc[110];") != 1 or
            glsl.count("} Shared;") != 1 or
            len(re.findall(r"\bShared\b", glsl)) != 1 + len(indices)):
        raise ValueError(f"{name}: unverified shared binding or dynamic index")
    for index in indices:
        if int(index) not in (40, 41, 42, 107, 108) and not (fetch and 88 <= int(index) <= 91):
            raise ValueError(f"{name}: unexpected shared constant {index}")


def check_raw_fetch(hlsl, name, mask):
    main = hlsl.split("void main(", 1)[1]
    slots = re.findall(r"vfetchRaw\(vfetchIndex, (\d+),", main)
    if (main.count("vfetchRaw(") != len(slots) or
            any(k in main for k in ("g_VertexFetch(", "g_VertexElement(", "vfetchElement(",
                                    "vfetch(", "g_PushConstants.SharedConstants")) or
            sum(1 << int(i) for i in set(slots)) != mask << 64):
        raise ValueError(f"{name}: unverified raw vertex fetch")

# Same offsets as SharedConstants in video.cpp. dx-layout buffer addresses
# become two float register files, a shared UBO and the guest memory SSBO.
SHARED = """
[[vk::binding(2)]] cbuffer Shared { uint4 sc[110]; };
[[vk::binding(15)]] RWByteAddressBuffer Guest;
#define g_Booleans(i) sc[40 + ((i) >> 2)][(i) & 3]
#define g_SwappedTexcoords sc[42].x
#define g_AlphaThreshold asfloat(sc[42].y)
#define g_HalfPixelOffset asfloat(sc[42].zw)
uint2 nxFetch(uint i) { return (i & 1) ? sc[44+i/2].xy : sc[43+i/2].zw; }
#define g_VertexFetch(i) nxFetch(i)
#define g_VertexElement(i) uint4(sc[91+(i)].zw,sc[92+(i)].xy)
#define g_NdcTransform asfloat(uint4(sc[107].zw,sc[108].xy))
#define g_AlphaFunc sc[108].z
#define g_ResolutionScale asfloat(sc[108].w)
"""

# vfetch uses this helper once per dword. Keep the matched source explicit
# so changes to the translator can't silently inherit an old permutation.
XENOS_SWAP = """uint memExportSwap32(uint v, uint endian)
{
    uint x = endian == 1 ? 1u : (endian == 3 ? 2u : (endian == 2 || endian == 4 || endian == 5 ? 3u : 0u));
    uint4 bytes = (v >> ((uint4(0, 1, 2, 3) ^ x) * 8u)) & 0xFFu;
    return bytes.x | (bytes.y << 8) | (bytes.z << 16) | (bytes.w << 24);
}"""

# Equivalent to XORing the byte index by bit 0 and bit 1 independently.
# Use unsigned range tests and HLSL select to avoid short-circuit control
# flow per word. The lane permutations for modes 4 and 5 stay in memExportSwap.
NX_SWAP = """uint memExportSwap32(uint v, uint endian)
{
    uint bytes = ((v & 0x00FF00FFu) << 8) | ((v >> 8) & 0x00FF00FFu);
    uint halves = select(or(endian - 1u < 2u, endian - 4u < 2u), bytes, v);
    return select(endian - 2u < 4u, (halves >> 16) | (halves << 16), halves);
}"""

# Vertex fetch has a two-bit endian field. Keep the six-mode memory export
# path separate. The buffer length is at most 0xffffff dwords, so casting
# a negative position to uint also rejects it with the upper-bound test.
NX_FETCH_SWAP = """uint nxFetchSwap(uint v, uint endian)
{
    uint bytes = ((v & 0x00FF00FFu) << 8) | ((v >> 8) & 0x00FF00FFu);
    uint halves = select(endian - 1u < 2u, bytes, v);
    return select(endian >= 2u, (halves >> 16) | (halves << 16), halves);
}"""
FETCH_GUARD = """uint size = (constant.y >> 2) & 0xFFFFFFu;
    if (position < 0 || uint(position) >= size)"""
NX_FETCH_GUARD = """uint size = (constant.y >> 2) & 0xFFFFFFu;
    if (uint(position) >= size)"""

def lower_vertex_fetch(src):
    start = src.index("uint vfetchLoad(")
    end = src.index("float4 vfetchNormalize", start)
    load = src[start:end]
    assert load.count("memExportSwap32(") == 1
    assert src.count("uint endian = constant.y & 3;") == 1
    assert src.count(FETCH_GUARD) == 1
    load = load.replace("memExportSwap32(", "nxFetchSwap(")
    src = src[:start] + NX_FETCH_SWAP + "\n" + load + src[end:]
    return src.replace(FETCH_GUARD, NX_FETCH_GUARD)

def lower_game(src, stage):
    if stage == 'vs':
        src = lower_vertex_fetch(src.replace(XENOS_SWAP, NX_SWAP))
    slot, count = (1, 224) if stage == 'ps' else (0, 256)
    block = SHARED + f'[[vk::binding({slot})]] cbuffer Registers {{ float4 regs[{count}]; }};\n'
    src = src[:src.index("struct PushConstants")] + block + src[src.index("[[vk::constant_id"):]
    src = src.replace("vk::RawBufferLoad<uint>(g_GuestMemoryBase + (byteAddress & GUEST_MEMORY_MASK))",
                      "Guest.Load(byteAddress & GUEST_MEMORY_MASK)")
    src = src.replace("vk::RawBufferStore<uint>(g_GuestMemoryBase + (byteAddress & GUEST_MEMORY_MASK), dword)",
                      "Guest.Store(byteAddress & GUEST_MEMORY_MASK, dword)")
    def register(m):
        expr = m[1]
        if expr.isdigit():
            assert int(expr) % 16 == 0 and int(expr) // 16 < count, expr
            return f"regs[{int(expr)//16}]"
        assert expr.endswith(" * 16"), expr
        return "regs[" + expr[:-5] + "]"
    src = re.sub(r'vk::RawBufferLoad<float4>\(g_PushConstants\.\w+ShaderConstants \+ (.*?), 0x10\)', register, src)
    # Each hardware fetch slot resolves to a fixed texture/sampler pair per
    # shader. Plume reads descriptor indices from the draw's CPU snapshot.
    def descriptor(m):
        name, offset = m[1], int(m[2])
        if offset >= 512:
            return f'#define {name} nxSampler{(offset-512)//4}'
        return f'#define {name} nxTexture{offset//4}'
    src = re.sub(r'#define (\w+DescriptorIndex) vk::RawBufferLoad<uint>\(g_PushConstants.SharedConstants \+ (\d+)\)', descriptor, src)
    declarations = []
    for i in range(128):
        dim = ("2D", "3D", "Cube", "2D")[i//32]
        declarations.append(f"[[vk::binding({i+32})]] Texture{dim}<float4> nxTexture{i};")
    for i in range(32):
        declarations.append(f"[[vk::binding({i+160})]] SamplerState nxSampler{i};")
    src = src[:src.index("Texture2D<float4> g_Texture2DDescriptorHeap")] + "\n".join(declarations) + "\n" + src[src.index("uint2 getTexture2DDimensions"):]
    src = src[:src.index("uint textureHeapIndex")] + src[src.index("float2 getGuestTexture2DDimensions"):]
    src = re.sub(r'\b(tfetch(?:3D|Cube))\(uint resourceDescriptorIndex', lambda m: f'{m[1]}(Texture{m[1][6:]}<float4> resourceDescriptorIndex', src)
    src = src.replace("uint resourceDescriptorIndex", "Texture2D<float4> resourceDescriptorIndex")
    src = src.replace("uint samplerDescriptorIndex", "SamplerState samplerDescriptorIndex")
    src = re.sub(r'g_Texture\w+DescriptorHeap\[textureHeapIndex\(resourceDescriptorIndex\)\]', "resourceDescriptorIndex", src)
    src = src.replace("g_SamplerDescriptorHeap[samplerDescriptorIndex]", "samplerDescriptorIndex")
    src = src.replace("(float((resourceDescriptorIndex >> 20) + 2) * 0.5)", "1.0")
    return src

def lower_internal(src, name):
    if name == "present_single_ps":
        # Expand the shared body before translating its descriptor heaps.
        include = '#include "present_ps.hlsl"'
        assert src.splitlines() == ['#define NG2_PRESENT_SINGLE_TAP', include]
        src = src.replace(include, (ROOT/'src/gpu/shaders/present_ps.hlsl').read_text())
        name = "present_ps"
    if name == "debug_ps":
        return "[[vk::binding(2)]] cbuffer Shared { uint4 sc[110]; };\nfloat4 main(): SV_Target { return asfloat(sc[109]); }"
    src = src.replace("[[vk::push_constant]]", "[[vk::binding(5)]]")
    src = re.sub(r'(Texture2D(?:MS)?<\w+>) g_Texture\w+DescriptorHeap\[\] : register.*?;', r'[[vk::binding(32)]] \1 nxSource;', src)
    src = src.replace("SamplerState g_SamplerDescriptorHeap[] : register(s0, space3);", "[[vk::binding(160)]] SamplerState nxSampler;")
    src = re.sub(r'g_Texture\w+DescriptorHeap\[g_PushConstants.TextureIndex\]', "nxSource", src)
    src = src.replace("g_SamplerDescriptorHeap[g_PushConstants.SamplerIndex]", "nxSampler")
    if name == "present_ps":
        src = "#define NG2_NX_GAMMA_PAIRS\n[[vk::binding(33)]] Texture2D<float4> nxGamma;\n" + src.replace("g_Texture2DDescriptorHeap[g_PushConstants.GammaTableIndex]", "nxGamma")
    return src

def bindings(glsl, internal, instance_input=False):
    glsl = glsl.replace("gl_VertexIndex", "gl_VertexID").replace("gl_InstanceIndex", "gl_InstanceID")
    vin = ''
    if instance_input:
        # DXC retains the RW declaration even when the entry point never
        # reads it. Reject a new storage access rather than unbinding it.
        guest = "layout(binding = 15, std430) buffer type_RWByteAddressBuffer\n{\n    uint _m0[];\n} Guest;\n"
        assert glsl.count('Guest') == 1 and guest in glsl
        glsl = glsl.replace(guest, '')
        assert re.findall(r'layout\(location = (\d+)\) in (\w+) ', glsl) == [('0', 'uvec4'), ('1', 'uint')]
        vin = '0,1'
    tex = []
    def sampler(m):
        slot = int(m[1]) - 32
        assert 0 <= slot < 128, m[0]
        if not internal:
            t, s = slot*4, 512 + slot%32*4
        else:
            t, s = (8,65535) if slot == 1 else (0,4 if internal in ("present_ps","present_single_ps","image_ps") else 65535)
        k = len(tex)
        tex.append(f"{k}:{t}:{s}")
        return f"layout(binding = {k}) uniform {m[2]}"
    glsl = re.sub(r'layout\(binding = (\d+)\) uniform (\w*sampler\w*)', sampler, glsl)
    assert len(tex) <= 32
    ubo = ssbo = 0
    for n, storage in re.findall(r'layout\(binding = (\d+), (std140|std430)\)', glsl):
        if storage == "std140":
            ubo |= 1 << int(n)
        else:
            ssbo |= 1 << int(n)
    if instance_input:
        assert ubo == 5 and ssbo == 0 and not tex
    meta = f"// banjo-dk ubo={ubo:x} ssbo={ssbo:x} tex={int(bool(tex))} texb={','.join(tex)} vin={vin}\n"
    return glsl.replace("\n", "\n"+meta, 1)

# Four common particle pixel programs use the same dynamic threshold.
# ID 1 is set only when the current draw's alpha function is GREATER.
GREATER_PIXELS = (0x3fbfe20cd1cca7f5, 0x6f7368cce12b52a9, 0x8c68b792aaddd9f8, 0xc7f64b7edffa560e)
GREATER_NAMES = tuple(f'{p:016x}_ps' for p in GREATER_PIXELS)


# Adjacent TU3 world-space quads share the texture and fog constants.
# Pass each instance's original c20 to the pixel shader without interpolation.
PARTICLE_VS = 'c28f5e6d180958a2_vs'
PARTICLE_KEYS = {PARTICLE_VS: 0x21ace7f331147703, '3fbfe20cd1cca7f5_ps': 0x74ef6687ddbda201,
                 '6f7368cce12b52a9_ps': 0x0e4d51ec0ae97d8b}


def particle_shader(src, name):
    decl, body = src.split('void main(')
    assert source_key(body) == PARTICLE_KEYS[name]
    if name == PARTICLE_VS:
        # Vertex c48..159 hold up to 16 sets of two three-row
        # transforms and one color. Camera and fog stay at c16, c43..46.
        assert 'float4 WorldMtx[4] : packoffset(c0);' in decl
        assert 'float4 WorldViewProj[4] : packoffset(c21);' in decl
        uniform = 'cbuffer Shared {' in decl
        def row(i):
            index = f'{48+i}u + 7u * iInstanceId'
            if uniform:
                return f'regs[{index}]'
            return f'vk::RawBufferLoad<float4>(g_PushConstants.VertexShaderConstants + 16u * ({index}), 16)'
        for base, matrix in ((0, 'WorldMtx'), (3, 'WorldViewProj')):
            for i, slot in enumerate((0, 1, 3)):
                body = body.replace(f'{matrix}({slot})', row(base+i))
            assert matrix not in body
        body = body.replace('in uint iVertexId : SV_VertexID,',
                            'in uint iVertexId : SV_VertexID,\n\tin uint iInstanceId : SV_InstanceID,')
        body = body.replace('precise out float4 oColor0 : COLOR0,',
                            'nointerpolation out float4 oColor0 : COLOR0,')
        body = body.replace('oColor0 = 0.0;', 'oColor0 = ' + row(6) + ';')
        assert body.count('iInstanceId') == 8 and 'nointerpolation out' in body
    else:
        assert 'float4 ColorParam : packoffset(c20);' in decl
        body = body.replace('in float4 iColor0 : COLOR0,', 'nointerpolation in float4 iColor0 : COLOR0,')
        assert 'nointerpolation in' in body and body.count('iColor0') == 1
        body = body.replace('ColorParam.', 'iColor0.')
        assert 'ColorParam' not in body and body.count('iColor0') == 3
        # This pair is built only for single-sample GREATER. The
        # threshold remains a dynamic word in the shared uniform.
        assert 'case 4: return alpha > reference;' in decl and 'float reference = g_AlphaThreshold;' in decl
        test = body[body.index('[branch] if (g_SpecConstants()'):body.index('memExport(eA,')]
        assert 'if (!alphaTestPasses(oC0.w)) discard;' in test
        body = body.replace(test, 'if (!(oC0.w > g_AlphaThreshold)) discard;\n\t')
    return decl + 'void main(' + body


def particle_table(lines, symbols):
    assert len(symbols) == len(PARTICLE_KEYS) == 3
    lines.append('#include "packaging/switch/native_bank.h"')
    for field, name in zip(('world', 'color', 'tint'), PARTICLE_KEYS):
        lines.append(f'static_assert(ng2::nx::ColorRegister::{field} == 0x{name[:16]}ULL);')
    lines.append('extern const ng2::nx::InstanceProgram g_ng2Particles[] = {')
    for symbol, size in symbols:
        lines.append(f'  {{{symbol}, {size}}},')
    lines.append('};')


def check_particle_blob(name, raw):
    assert name in PARTICLE_KEYS
    vs = name == PARTICLE_VS
    path = OUT/'nx'/('particle_' + name)
    magic, stage, size, code_size = struct.unpack_from('<4I', raw)
    assert magic == 0x334b4442 and stage == (0 if vs else 4) and len(raw) == 16 + size + code_size
    assert raw[16+size:20+size] == b'DKSH' and raw[16+size:] == path.with_suffix('.dksh').read_bytes()
    text = raw[16:16+size].decode()
    assert text == path.with_suffix('.glsl').read_text()
    src = (OUT/'hlsl'/(name + '.hlsl')).read_text()
    assert path.with_suffix('.hlsl').read_text() == particle_shader(lower_game(src, name[-2:]), name)
    expected = 'ubo=5 ssbo=8000 tex=0 texb=' if vs else 'ubo=4 ssbo=0 tex=1 texb=0:0:512'
    assert text.splitlines()[1] == '// banjo-dk ' + expected + ' vin='
    assert 'SPIRV_CROSS_CONSTANT_ID' not in text and 'BaseInstance' not in text
    qualifier = 'out' if vs else 'in'
    assert text.count('flat ') == 1
    assert f'layout(location = 8) flat {qualifier} vec4 {qualifier}_var_COLOR0;' in text
    locations = re.findall(rf'layout\(location = (\d+)\) (?:flat )?{qualifier} vec4 ', text)
    assert locations == ['0', '8', '9']
    check_shared_reads(text, name, fetch=vs)
    if vs:
        assert '7u * uint(gl_InstanceID)' in text and 'Shared.sc[91u].xy' in text
    else:
        assert text.count('discard;') == 1 and '> uintBitsToFloat(Shared.sc[42].y)' in text
        assert 'Registers.regs' not in text and text.count('uniform sampler2D ') == 1


def greater_pixel(src):
    signature = "bool alphaTestPasses(float alpha)"
    load = "    uint func = g_AlphaFunc;"
    assert src.count(signature) == src.count(load) == 1
    assert src.count("case 4: return alpha > reference;") == 1
    assert src.count("float reference = g_AlphaThreshold;") == 1
    assert 'vk::constant_id(1)' not in src
    guarded = "[[vk::constant_id(1)]] const uint nxAlphaGreater = 0;\n" + signature
    return src.replace(signature, guarded).replace(
        load, "    if (nxAlphaGreater != 0u) return alpha > g_AlphaThreshold;\n" + load)


def alpha_source(text, greater=False):
    # Match Deko3DDevice::loadVariant's insertion right after #version.
    assert '#define SPIRV_CROSS_CONSTANT_ID_0 0u' in text and 'g_SpecConstants & 2u' in text
    defines = '#define SPIRV_CROSS_CONSTANT_ID_0 2u\n'
    if greater:
        assert text.count('#define SPIRV_CROSS_CONSTANT_ID_1 0u') == 1
        assert 'nxAlphaGreater' in text
        defines += '#define SPIRV_CROSS_CONSTANT_ID_1 1u\n'
    return text.replace('\n', '\n' + defines, 1)

def check_inputs(text, name):
    if name.startswith('particle_'):
        assert name[9:] in PARTICLE_KEYS and name[9:] != PARTICLE_VS
        line = 'layout(location = 8) flat in vec4 in_var_COLOR0;'
        assert text.count(line) == 1
        text = text.replace(line, line.replace('flat ', ''))
    # Validate the complete consumer set, including the rectangle expander.
    # Never silently accept an array of user varyings or a changed layout.
    if name == 'tone_' + TONE_INPUTS[1]:
        line = 'layout(location = 1) flat in vec4 in_var_TEXCOORD1;'
        assert text.count(line) == 1
        text = text.replace(line, line.replace('flat ', ''))
    material = name.startswith("material_")
    name = name.removeprefix("material_")
    geometry = name.endswith('_gs')
    locations = set()
    for line in text.splitlines():
        if not line.startswith('layout(location') or ' in ' not in line:
            continue
        m = re.fullmatch(r'layout\(location = (\d+)\) in vec4 in_var_\w+(\[3\])?;', line)
        if not m or bool(m[2]) != geometry or int(m[1]) not in GAME_OUTPUTS:
            raise ValueError(f'unexpected {name} input {line}')
        locations.add(int(m[1]))
    # The guarded program has no consumer of shadow coordinates at 7.
    if name == INSTANCE_PS and locations != (INSTANCE_OUTPUTS - {7} if material else INSTANCE_OUTPUTS):
        raise ValueError(f'instance fragment inputs changed: {locations}')
    if re.fullmatch('[0-9a-f]{16}_ps', name):
        keep = LIGHT_OUTPUTS.get(int(name[:16], 16))
        if keep is not None and (not locations or not locations <= keep):
            raise ValueError(f'{name}: lighting fragment inputs changed: {locations}')

def trim_outputs(text, keep, tone=False):
    if tone:
        line = 'layout(location = 1) flat out vec4 out_var_TEXCOORD1;'
        assert text.count(line) == 1 and keep == {0, 1}
        plain = line.replace('flat ', '')
        return trim_outputs(text.replace(line, plain), keep).replace(plain, line)
    # After SPIRV-Cross has assigned locations, remove only literal zero
    # stores and their declarations. Keep all other locations unchanged.
    outputs = re.findall(r'^layout\(location = (\d+)\) out vec4 (out_var_\w+);$', text, re.M)
    if len(outputs) != 18 or {int(i) for i, _ in outputs} != set(range(18)):
        raise ValueError("unexpected TU3 vertex output layout")
    for location, var in outputs:
        if int(location) in keep:
            continue
        store = f'    {var} = vec4(0.0);\n'
        if text.count(store) != 1:
            raise ValueError(f'cannot drop nonconstant output {var}')
        text = text.replace(f'layout(location = {location}) out vec4 {var};\n', '').replace(store, '')
    return text

def source_key(source):
    # plume uses FNV-1a over the exact variant GLSL, including comments.
    key = 0xcbf29ce484222325
    for byte in source.encode():
        key = ((key ^ byte) * 0x100000001b3) & 0xffffffffffffffff
    return key

def run(*args):
    r = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=90)
    if r.returncode:
        raise RuntimeError(f'{Path(args[0]).name} ({r.returncode}) {r.stdout[:900]}')
    return r.stdout

def instance_bits(mode):
    # Tail and full-attenuation variants require at least one light.
    if isinstance(mode, InstanceFog) and isinstance(mode.value, str):
        return INSTANCE_BITS[1:]
    return INSTANCE_BITS


def instance_name(bits, mode=VertexMode.FULL):
    if isinstance(mode, InstanceFog) and isinstance(mode.value, str):
        return f'{mode.value}_instance_{bits:x}_vs'
    if isinstance(mode, InstanceFog):
        return 'fog_' + instance_name(bits, mode.value)
    return MODE_PREFIX[mode] + f'instance_{bits:x}_vs'


def instance_lights(src):
    # All five TU3 flag sets enable four directional lights. Check the
    # diffuse block, the intervening code and the specular block before
    # replacing the predicates, including the swizzles and output order.
    assert all(bits & 0x1e0 == 0x1e0 for bits in INSTANCE_BITS)
    # The CPU validates finite, normal direction components. A tiny
    # component can be zeroed once before multiplying by each light.
    # A change in zero sign cannot escape nxColor (diffuse) or abs
    # (specular). Keep the xyz reduction, specular +0 and all four
    # color additions in guest order.
    start = src.index('ps = 0.0;', src.index('r8.xyz = nxColor(r0.xxx, AmbientLightP2.xyz)'))
    end = src.index('\tif ((', src.index('r8.xyz = nxColor(r0.xxx, DirLightCol(3).xyz)'))
    begin = src.index('\tif ((', src.index('r0.yzw = mulz(r2.yyy, r1.yzx) + -r0.xyz;'))
    finish = src.index('\tvectorResult.xyz = nxNonzero(r2.xyz, SpeqObjCol.xyz);')
    assert source_key(src[start:end]) == 0xab0c46a76d72166e
    assert source_key(src[begin:finish]) == 0x275dd8b40056a085
    assert source_key(re.sub(r'if \(\(\d+u\) != 0\)', 'if', src[end:begin])) == 0xb937448bb6672e8e
    diffuse = 'precise float3 nxNrm = select(abs(r1.xyz) < asfloat(0x00800000), (float3)0.0, r1.xyz);\n'
    spec = '\tprecise float3 nxRef = select(abs(r0.wyz) < asfloat(0x00800000), (float3)0.0, r0.wyz);\n'
    for i in range(4):
        diffuse += f"""    precise float3 nxDn{i} = nxNrm * -DirLightVec({i}).zxy;
    precise float nxD{i} = max(nxDn{i}.x + nxDn{i}.y + nxDn{i}.z, 0.0);
    r8.xyz = nxColor(nxD{i}.xxx, DirLightCol({i}).xyz) + r8.xyz;
"""
        acc = ' + r2.xyz' if i else ''
        spec += f"""    precise float3 nxSn{i} = nxRef * -DirLightVec({i}).zxy;
    precise float nxS{i} = max(nxSn{i}.x + nxSn{i}.y + nxSn{i}.z + 0.0, 0.0);
    precise float nxL{i} = clamp(log2(abs(nxS{i})), FLT_MIN, FLT_MAX);
    precise float nxPow{i} = exp2(select(abs(nxL{i}) < asfloat(0x00800000), 0.0, SpeqObjCol.w * nxL{i}));
    r2.xyz = nxColor(nxPow{i}.xxx, DirLightCol({i}).xyz){acc};
"""
    return src[:start] + positive_rgb(diffuse) + src[end:begin] + positive_rgb(spec) + src[finish:]


def instance_transform(src):
    # Same 3x4 rows and (w,z,x,y) accumulation. The control word is
    # written with the late matrix snapshot. Keep the guest path when
    # the mesh or any matrix with the same low five ID bits fails its
    # operand check. Reuse the bit already computed for the clip test.
    marker = 'r1.y = dotz(r0.wzxy, r5.wzxy);'
    end = 'vectorResult.y = dotz(r7.wzxy, r4.wzxy);'
    start = src.index(marker)
    stop = src.index(end, start) + len(end)
    block = src[start:stop]
    assert src.count(marker) == 1 and src.count(end) == 1
    assert block == '''r1.y = dotz(r0.wzxy, r5.wzxy);
	r5.x = dotz(r7.wzxy, r5.wzxy);
	r1.z = dotz(r0.wzxy, r4.wzxy);
	r1.x = dotz(r0.wzxy, r2.wzxy);
	r0.xyzw = mulz(r7.wwww, ViewProj(3).xyzw);
	r5.z = dotz(r7.wzxy, r2.wzxy);
	r2.xyzw = nxProject(r5.zzzz, ViewProj(2).xyzw) + r0.xyzw;
	vectorResult.y = dotz(r7.wzxy, r4.wzxy);'''
    steps = block.split('\n\t')
    fallback = '\n\t\t'.join(steps[i] for i in (0,1,2,3,5,7))
    tail = '\n\t' + steps[4] + '\n\t' + steps[6]
    load = ('sc[111].y' if 'cbuffer Shared {' in src else
            'vk::RawBufferLoad<uint>(g_PushConstants.SharedConstants + 1780u)')
    body = '''[branch] if ((TRANSFORM_WORD & (1u << (iInstanceId & 31u))) != 0u)
	{
		precise float3 nxX = float3(r5.x, r4.x, r2.x);
		precise float3 nxY = float3(r5.y, r4.y, r2.y);
		precise float3 nxZ = float3(r5.z, r4.z, r2.z);
		precise float3 nxW = float3(r5.w, r4.w, r2.w);
		precise float3 nxN = (r0.zzz * nxZ + r0.xxx * nxX) + r0.yyy * nxY;
		precise float3 nxP = ((nxW + r7.zzz * nxZ) + r7.xxx * nxX) + r7.yyy * nxY;
		r1.yzx = select(nxN == 0.0, 0.0, nxN);
		r5.xyz = select(nxP == 0.0, 0.0, nxP);
		vectorResult.y = r5.y;
	}
	else
	{
		FALLBACK
	}'''
    return src[:start] + body.replace('TRANSFORM_WORD', load).replace('FALLBACK', fallback) + tail + src[stop:]


def zero_point_tail(src, bits):
    # These programs retain the distance test and last +0 operation.
    # Both nested Xenos mulz products are exactly +0 for a zero/tiny
    # RGB source, including NaN dot products or reciprocal overflow.
    n = INSTANCE_BITS.index(bits)
    assert n in (1, 2, 3, 4)
    offset = '(100 + min(INDEX, 155))'
    col = (f'regs[{offset}]' if 'cbuffer Registers {' in src else
           f'vk::RawBufferLoad<float4>(g_PushConstants.VertexShaderConstants + {offset} * 16, 0x10)')
    assert src.count(f'#define PointLightCol(INDEX) select((INDEX) < 156, {col}, 0.0)') == 1
    for light in range(n - (2 if n == 4 else 1), n):
        # Drop all dead normalization, cosine and reciprocal instructions
        # for this light. The final +0 can still change the sign of zero.
        pos = f'PointLightPos({light})'
        color = f'r0.yzw = mulz(r0.yyy, PointLightCol({light}).zyx);'
        dist = f'-r5.xyz + {pos}.xyz;'
        assert src.count(dist) == src.count(color) == 1
        begin = src.rindex('\tif ((', 0, src.index(dist))
        end = src.index('\n\t}\n', src.index(color, begin)) + 4
        assert src.startswith(f'\tif (({512 << light}u) != 0)\n', begin)
        body = f"""    {{
        precise float3 nxDelta = -r5.xyz + {pos}.xyz;
        precise float nxSq = nxLengthSq3(nxDelta.zxy);
        if ({pos}.w > sqrt(abs(nxSq))) {{
            r8.xyz = (float3)0.0 + r8.xyz;
        }}
    }}
"""
        src = src[:begin] + body + src[end:]
    return src


def instance_scene(src, linear=False):
    # Match the guest register masks checked by the render worker. The
    # full and paired forms differ only after the fog and light blocks.
    ubo = 'cbuffer Registers {' in src
    for name, i in (('CamPos', 16), ('FogNearMiddleFar', 43), ('FogNMFdist', 44),
                    ('FogMiddleCol', 45), ('FogFarCol', 46)):
        value = (f'regs[{i}]' if ubo else
                 f'vk::RawBufferLoad<float4>(g_PushConstants.VertexShaderConstants + {i * 16}, 0x10)')
        assert src.count(f'#define {name} {value}\n') == 1
    offset = '(104 + min(INDEX, 151))'
    att = (f'regs[{offset}]' if ubo else
           f'vk::RawBufferLoad<float4>(g_PushConstants.VertexShaderConstants + {offset} * 16, 0x10)')
    assert src.count(f'#define PointLightAtt(INDEX) select((INDEX) < 152, {att}, 0.0)') == 1
    start = src.index('\tif (((2u) != 0) == false)')
    end = src.index('vectorResult.x = -abs(r0.x)', start)
    assert source_key(src[start:end]) == 0x427c139f6947cffe
    lights = src.index('r4.xyz = -r5.xyz + PointLightPos(0).xyz;')
    assert source_key(re.sub(r'if \(\(\d+u\) != 0\)', 'if', src[lights:start])) == 0x19c7f3848b265e91
    # CamPos.w and world.w are both 1, so the four-term view length
    # starts with +0 and then squares the same z,x,y as the fog length.
    # A nonnegative distance cannot precede the negative near plane.
    # Preserve both fog ramps, their order, and the original NaN path
    # (neither comparison succeeds, so the far color is selected).
    fog = """
    r10.xyz = -r5.xyz + CamPos.xyz;
    r10.w = 0.0;
    precise float nxCameraSq = nxLengthSq3(r10.zxy);
""" + fog_ramps('nxCameraSq', 'r4') + """
    r9.xyzw = select(c255.xxxy == 0.0, r1.xyzz, c255.yyyy);
    r0.x = nxCameraSq;
    """
    src = src[:start] + fog + src[end:]
    # A tiny linear attenuation factor makes the distance term
    # exactly positive zero. Preserve both additions in the reduction.
    for i in range(4):
        x = 'r2' if i == 0 else 'r0'
        att = f'PointLightAtt({i})'
        product = f'dotz({x}.xy, {att}.xy)'
        assert src.count(product) == 1
        if not linear:
            src = src.replace(product, f'(mulz({x}.x, {att}.x) + 0.0)')
    return src


def instance_vertex(src, bits, mode=VertexMode.FULL):
    # InstanceStrip proves the local IDs and matrix indices before dispatch.
    # Require the exact TU3 quotient/remainder and stream layout here.
    assert bits in INSTANCE_BITS
    main = src[src.index("void main("):]
    fetches = re.findall(r"vfetchRaw\(vfetchIndex, ([^)]+)\)", main)
    assert fetches == [
        "95, 5, 0, 57, false, true, 0, false",
        "95, 5, 3, 16, true, false, 0, false",
        "95, 5, 4, 31, false, true, 0, false",
        "94, 12, 0, 38, false, true, 0, false",
        "94, 12, 4, 38, false, true, 0, false",
        "94, 12, 8, 38, false, true, 0, false",
    ]
    assert main.count("vfetchRaw(") == 6 and "vfetch(" not in main
    assert "float4 c255 = asfloat(uint4(0x0, 0x3F800000, 0x3F000000, 0x0));" in main
    ids = """\
	vectorResult.z = r0.x + c255.z;
	ps = clamp(rcp(instanceSize.x), FLT_MIN, FLT_MAX);
	r0.z = vectorResult.z;
	r0.y = ps;
	r1.x = mulz(r0.z, r0.y);
	ps = trunc(r1.x);
	r0.y = ps;
	r1.y = mulz(-r0.y, instanceSize.x) + r0.x;
"""
    vertex = "in uint iVertexId : SV_VertexID,"
    assert main.count(vertex) == 1 and main.count(ids) == 1 and main.count("iVertexId") == 2
    assert main.count("instanceSize") == 2 and main.count("vfetchIndex = r1.x;") == 2
    # An ordered compaction at Swap can renumber visible rows. r1.x
    # must die after addressing the three matrix rows and before lighting.
    inputs, end, tail = main.split(ids, 1)[1].partition("r1.x = dotz(r0.wzxy, r2.wzxy);")
    assert end and "vfetchIndex" not in tail
    assert re.findall(r"\br1\b[^;]*;", inputs) == [
        "r1.y;", "r1.x;", "r1.x;", "r1.y = dotz(r0.wzxy, r5.wzxy);",
        "r1.z = dotz(r0.wzxy, r4.wzxy);"]
    src = src.replace(vertex, vertex + """
    in uint iInstanceId : SV_InstanceID,
    [[vk::location(0)]] in uint4 mesh : TEXCOORD0,
    [[vk::location(1)]] in uint uv : TEXCOORD1,""")
    src = src.replace(ids, "\tr1.x = float(iInstanceId);\n\tr1.y = float(iVertexId);\n")
    # The specialized program uses raw slots 94/95, never the declaration
    # table. Four aligned uint4s inside that table carry per-instance bits.
    # A set bit means all vertices lie beyond the SAME clip plane.
    assert 'vfetchElement(' not in main and 'g_VertexElement(' not in main
    assert main.count('eMWritten') == 2 and main.count('ViewProj(') == 4
    assert 'float4 ViewProj[4] : packoffset(c29);' in src
    anchor = '\tprecise float4 r0 = float4(iVertexId, 0.0, 0.0, 0.0);'
    assert main.count(anchor) == 1
    load = ('sc[92u + (word >> 2)][word & 3u]' if 'cbuffer Shared {' in src else
            'vk::RawBufferLoad<uint>(g_PushConstants.SharedConstants + 1472u + word * 4u)')
    clip = """\
	uint word = (iInstanceId >> 5) & 15u;
	uint hidden = LOAD_MASK;
	[branch] if (hidden & (1u << (iInstanceId & 31u)))
	{
		oPos = float4(2.0, 0.0, 0.0, 1.0);
		return;
	}
"""
    src = src.replace(anchor, clip.replace('LOAD_MASK', load) + anchor)
    # InstanceStrip proves all indices are local and range checks both
    # streams. Read the five native words via the vertex input unit. Keep
    # the guest's 11:11:10 sign/normalization and half conversions in HLSL.
    fields = (
        'asfloat(mesh.xyz)',
        'vfetchNormalize(uint4(mesh.w & 0x7FF, (mesh.w >> 11) & 0x7FF, mesh.w >> 22, 0), '
        'uint4(11,11,10,1), true, false).xyz',
        'f16tof32(uint2(uv, uv >> 16)).yx')
    for fetch, swizzle, decoded in zip(fetches[:3], ('xyz', 'xyz', 'yx'), fields):
        target = f'vfetchRaw(vfetchIndex, {fetch}).{swizzle}'
        assert src.count(target) == 1
        src = src.replace(target, f'({decoded} * exp2(float(0)))')
    # The frame owns an aligned, native-endian 3x4 palette at the end
    # of this draw's shared constants. Keep the original float operation
    # including its handling of negative zero and denormals.
    uniform = 'cbuffer Shared {' in src
    if uniform:
        assert src.count('uint4 sc[110];') == 1
        src = src.replace('uint4 sc[110];', 'uint4 sc[1648];')
    for i in range(3):
        target = f'vfetchRaw(vfetchIndex, 94, 12, {4*i}, 38, false, true, 0, false)'
        assert src.count(target) == 1
        row = (f'asfloat(sc[{112+i}u + 3u * iInstanceId])' if uniform else
               f'vk::RawBufferLoad<float4>(g_PushConstants.SharedConstants + {1792+16*i}u + 48u * iInstanceId, 16)')
        src = src.replace(target, f'({row} * exp2(float(0)))')
    assert 'vfetchRaw(' not in src.split('void main(', 1)[1]
    # Merge only adjacent predicated assignments. Retain the predicate
    # itself (including its NaN behavior) and the exact arithmetic order.
    pair = re.compile(r"(?m)^(\t+)if \(p0\)\n\1\{\n([^{}]+?)\n\1\}\n\1if \(p0\)\n\1\{\n")
    merged = 0
    while match := pair.search(src):
        assert "p0" not in match[2]
        assert all(re.fullmatch(r"\t+(?:r\d+\.[xyzw]+|vectorResult\.[xyzw]+|ps) = .+;", line)
                   for line in match[2].splitlines())
        indent = match[1]
        src = src[:match.start()] + indent + "if (p0)\n" + indent + "{\n" + match[2] + "\n" + src[match.end():]
        merged += 1
    assert merged == 40
    seen = 0
    def fold(m):
        nonlocal seen
        bit = int(m[1])
        if bit & ~INSTANCE_MASK:
            return m[0]
        seen |= bit
        return f"{bit & bits}u"
    src = re.sub(r"g_Booleans\(0\) & (\d+)u", fold, src)
    assert seen == INSTANCE_MASK and "g_Booleans(0) & 1u" in src
    shader = scene_math(vertex_outputs(src))
    zero_tail = mode in (InstanceFog.ZERO_TAIL, InstanceFog.ZERO_TAIL_FULL)
    linear = mode in (InstanceFog.LINEAR, InstanceFog.LINEAR_FULL)
    assert not linear or bits != INSTANCE_BITS[0]
    fog = isinstance(mode, InstanceFog)
    if fog:
        mode = VertexMode.DIRECTIONAL if mode.paired else VertexMode.DIRECTIONAL_FULL
    shader = vertex_mode(shader, INSTANCE_HASH, mode)
    if mode in (VertexMode.DIRECTIONAL, VertexMode.DIRECTIONAL_FULL):
        shader = instance_lights(instance_transform(shader))
        if fog:
            shader = instance_scene(shader, linear)
        return zero_point_tail(shader, bits) if zero_tail else shader
    return shader


def compile_one(name, instance=None, lighting=None, three=False, material=None, geometry=None, mode=VertexMode.FULL,
                shadow=None, tone=False, particle=False, intact=False, unorm=False):
    assert not mode or instance is not None or geometry is not None
    stage = name[-2:]
    kind, sid = STAGES[stage]
    internal = not re.fullmatch('[0-9a-f]{16}_[pv]s', name)
    hlsl = (ROOT / 'src/gpu/shaders' if internal else OUT / 'hlsl') / (name+'.hlsl')
    target = OUT / 'nx' / (instance_name(instance, mode) if instance is not None else name)
    if lighting is not None:
        assert instance is None and name == f'{lighting[0]:016x}_vs'
        target = OUT / 'nx' / lighting_name(lighting, three)
    if geometry:
        target = OUT / 'nx' / geometry_name(geometry, three, mode)
    if material is not None:
        assert instance is None and lighting is None and name == f'{material[1]:016x}_ps'
        target = OUT / 'nx' / material_name(material)
    if shadow is not None:
        assert name == f'{shadow:016x}_ps' and shadow in SHADOW_PIXELS and material is None
        target = OUT / 'nx' / shadow_name(shadow, intact)
    if unorm:
        assert name in UNORM_INPUTS and not (material or shadow or geometry or lighting or tone or particle)
        target = OUT / 'nx' / ('unorm_' + name)
    if particle:
        assert name in PARTICLE_KEYS and not (material or shadow or geometry or lighting or tone)
        target = OUT / 'nx' / ('particle_' + name)
    if tone:
        assert name in TONE_INPUTS and not (material or shadow or geometry or lighting or instance or mode)
        target = OUT / 'nx' / ('tone_' + name)
    try:
        src = hlsl.read_text()
        shader = lower_internal(src, name) if internal else lower_game(src, stage)
        if unorm:
            assert name not in GREATER_NAMES
            shader = unorm_pixel(shader, name)
        if geometry:
            shader = geometry_vertex(shader, geometry, three, mode)
        if name in GREATER_NAMES and not particle:
            assert material is None
            shader = greater_pixel(shader)
        if shadow is not None:
            shader = shadow_pixel(shader, shadow, intact)
        elif name in SCENE_PIXELS and material is None and not unorm:
            shader = scene_pixel(shader)
        if name == COMPOSITE_PS:
            shader = composite_pixel(shader)
        if instance is not None:
            assert name == INSTANCE_VS
            shader = instance_vertex(shader, instance, mode)
        if lighting is not None:
            shader = lighting_vertex(shader, lighting, three)
        if material is not None:
            shader = material_pixel(shader, material)
        if tone:
            shader = tone_shader(shader, name)
        if particle:
            shader = particle_shader(shader, name)
        h = target.with_suffix('.hlsl')
        spv = target.with_suffix('.spv')
        glsl = target.with_suffix('.glsl')
        dksh = target.with_suffix('.dksh')
        h.write_text(shader)
        # DkDeviceFlags_OriginUpperLeft puts clip Y=+1 at the top. The TU3
        # NDC transform already uses that convention. Only the internal
        # fullscreen triangle starts in Vulkan clip space (Y=-1 at UV 0).
        flags = ['-fvk-invert-y'] if name == 'fullscreen_vs' else []
        run(DXC/'bin'/ARCH/'dxc-linux','-T',stage+'_6_0','-E','main','-HV','2021','-spirv','-fvk-use-dx-layout',
            '-Qstrip_debug','-I',ROOT/'src/gpu/shaders',*flags,'-Fo',spv,h)
        run('spirv-val', spv)
        # All hardware-instance draws start at instance 0. deko3d does
        # not bind SPIRV-Cross's optional BaseInstance fallback uniform.
        instanced = instance is not None or (particle and stage == 'vs')
        cross = ['--no-support-nonzero-baseinstance'] if instanced else []
        text = run('spirv-cross', spv, '--version','450','--no-es','--combined-samplers-inherit-bindings', *cross)
        if instanced:
            assert 'BaseInstance' not in text and 'gl_InstanceID' in text
        if geometry:
            # DXC leaves an unused buffer declaration after hardware fetch.
            guest = "layout(binding = 15, std430) buffer type_RWByteAddressBuffer\n{\n    uint _m0[];\n} Guest;\n"
            assert guest in text and text.count("Guest") == 1
            text = text.replace(guest, "")
        text = bindings(text, name if internal else None, instance is not None)
        if geometry:
            vin = ','.join(str(i) for i in range(len(geometry_inputs(geometry))))
            text = text.replace(" vin=\n", f" vin={vin}\n")
        if not internal and stage == "vs":
            # Only pixel comparisons use specialization. No TU3 vertex program
            # reads this constant. Exposing it to plume would trigger a
            # redundant runtime compile for every alpha-tested vertex shader.
            assert text.count('g_SpecConstants') == 1
            text, count = re.subn(r'#ifndef SPIRV_CROSS_CONSTANT_ID_0\n'
                                  r'#define SPIRV_CROSS_CONSTANT_ID_0 0u\n#endif\n'
                                  r'const uint g_SpecConstants = SPIRV_CROSS_CONSTANT_ID_0;\n', '', text)
            assert count == 1
            keep = INSTANCE_OUTPUTS if instance is not None else GAME_OUTPUTS
            profile = lighting or geometry
            if profile in STATIC_DEPTH:
                keep = frozenset()
            elif profile and profile != SKIN_DEPTH:
                keep = LIGHT_OUTPUTS[profile[1]]
            if particle:
                color = 'layout(location = 8) flat out vec4 out_var_COLOR0;'
                assert text.count(color) == 1
                plain = color.replace('flat ', '')
                text = trim_outputs(text.replace(color, plain), {0, 8, 9}).replace(plain, color)
            elif tone:
                text = trim_outputs(text, {0, 1}, tone=True)
            else:
                text = trim_outputs(text, keep - {7} if mode.paired else keep)
            if geometry:
                check_shared_reads(text, target.stem)
            if lighting is not None:
                check_shared_reads(text, target.stem)
        if stage == 'gs' or (stage == 'ps' and not internal):
            check_inputs(text, target.stem)
        if shadow is not None:
            check_shadow_layout(shadow, text, (OUT/'nx'/f'{name}.glsl').read_text(), intact)
        elif particle and stage == 'ps':
            assert text.count('g_SpecConstants') <= 1
            text = re.sub(r'#ifndef SPIRV_CROSS_CONSTANT_ID_0\n'
                          r'#define SPIRV_CROSS_CONSTANT_ID_0 0u\n#endif\n'
                          r'const uint g_SpecConstants = SPIRV_CROSS_CONSTANT_ID_0;\n', '', text)
            assert 'SPIRV_CROSS_CONSTANT_ID' not in text and 'discard;' in text
        elif not internal and stage == "ps" and not tone and not unorm:
            alpha = target.with_suffix('.alpha.glsl')
            alpha.write_text(alpha_source(text))
            run('uam', '-s', kind, '-o', target.with_suffix('.alpha.dksh'), alpha)
            if name in GREATER_NAMES:
                specialized = target.with_suffix('.greater.glsl')
                specialized.write_text(alpha_source(text, greater=True))
                run('uam', '-s', kind, '-o', target.with_suffix('.greater.dksh'), specialized)
        glsl.write_text(text)
        run('uam','-s',kind,'-o',dksh,glsl)
        data = dksh.read_bytes()
        assert data[:4] == b'DKSH'
        target.with_suffix('.blob').write_bytes(struct.pack('<4I', 0x334b4442, sid, len(text.encode()), len(data)) + text.encode() + data)
    except Exception as exc:
        print(f'FAIL {name} {exc!s}', flush=True)
        return False
    return True

if __name__ == "__main__":
    os.environ['LD_LIBRARY_PATH'] = str(DXC/'lib'/ARCH)
    (OUT/'nx').mkdir(parents=True, exist_ok=True)
    games = [line.split()[0] for line in (OUT/'hlsl/entries.txt').read_text().splitlines()]
    internal = sorted(f.stem for f in (ROOT/'src/gpu/shaders').glob('*.hlsl'))
    names = sys.argv[1:] or (internal+games)
    with futures.ThreadPoolExecutor(max_workers=int(os.getenv('JOBS','3'))) as pool:
        count = sum(pool.map(compile_one, names))
    for mode, _ in INSTANCE_TABLES:
        for bits in instance_bits(mode):
            if not compile_one(INSTANCE_VS, bits, mode=mode):
                sys.exit(1)
    for program in LIGHT_PROGRAMS:
        for three in (False, True):
            if not compile_one(f'{program[0]:016x}_vs', lighting=program, three=three):
                sys.exit(1)
    for program in GEOMETRY:
        for three, mode in geometry_modes(program):
            if not compile_one(f'{program[0]:016x}_vs', geometry=program, three=three, mode=mode):
                sys.exit(1)
    for program in MATERIAL_PIXELS:
        if not compile_one(f'{program[1]:016x}_ps', material=program):
            sys.exit(1)
    for ps, intact in SHADOW_VARIANTS:
        if not compile_one(f'{ps:016x}_ps', shadow=ps, intact=intact):
            sys.exit(1)
    for name in PARTICLE_KEYS:
        if not compile_one(name, particle=True):
            sys.exit(1)
    for name in UNORM_INPUTS:
        if not compile_one(name, unorm=True):
            sys.exit(1)
    for name in TONE_INPUTS:
        if not compile_one(name, tone=True):
            sys.exit(1)
    print(f'{count}/{len(names)} shaders compiled')
    sys.exit(count != len(names))
