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
import tempfile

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
COMPOSITE_VS = "0b63abb6773e1b69_vs"
DISTORT_PS = "c50a636d6a7246ea_ps"
LUMINANCE_PS = "40bd4f8dc5aa241e_ps"
REDUCE_PS = "13d190463f5d20e1_ps"
BLOOM_PS = "9fcccc0c66a30bc3_ps"
DOWNSAMPLE_PS = "fa48c7d52e8ebd46_ps"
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


def join_predicates(main, *, color_accumulator=None):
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
        if color_accumulator and f'{color_accumulator} = ' in m[2]:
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


def exposure_pixel(src, name):
    prefix, body = src.split('void main(')
    expected = {LUMINANCE_PS: 'd913ac7d728e7c3e', REDUCE_PS: 'cd7174211604d4d0'}
    assert sha256(body.encode()).hexdigest()[:16] == expected[name]
    if name == LUMINANCE_PS:
        # The 64x64 pass computes each luminance twice. The leading
        # three products have identical operands and ZXY addition order.
        # Only the log path adds the fourth product (epsilon times 1).
        # Snapshot each RGB sum before the guest reuses its register.
        for i in (5, 4, 3, 7, 9, 10, 8, 2, 6):
            reg = f'r{i}'
            seed = f'{reg}.w = 1.0;'
            plain = f'dotz({reg}.zxy, c255.xyz)'
            biased = f'dotz(c255.xyzw, {reg}.zxyw)'
            assert body.count(seed) == body.count(plain) == body.count(biased) == 1
            value = f'nxLum{i}'
            body = body.replace(plain, value).replace(biased, f'({value} + c255.w)')
            body = body.replace(seed, f'precise float {value} = {plain};')
    else:
        # A negative absolute value never compares greater than zero.
        # Preserve the order of all 16 additions, maxima and minima.
        body = body.replace('r0.zw = max(c255.xy, c255.xy);', 'r0.zw = c255.xy;')
        body = body.replace('r1.xyzw = -abs(r0.xxxx) > c255.xxxx;', 'r1.xyzw = 0.0;')
    body = re.sub(r'max\((r\d+\.[xyzw]+), \1\)', r'\1', body)
    return prefix + 'void main(' + body


def distortion_pixel(src):
    # Two dependent texture reads. The angle, the cubic edge profile
    # and the sampled alpha all contribute to the second coordinate.
    start = src.index('r3.xyzw = tfetch2D(', src.index('void main('))
    last = 'oC0.xyzw = max(r3.xyzw, r3.xyzw);'
    stop = src.index(last, start) + len(last)
    block = src[start:stop]
    assert sha256(block.encode()).hexdigest()[:16] == '522f43f168efcec2'
    assert 'c254 = asfloat(uint4(0x40C90FDB, 0x3F800000, 0x3E22F983, 0x0))' in src
    assert 'c255 = asfloat(uint4(0xC0490FDB, 0xBF800000, 0x3F000000, 0x3DCCCCCD))' in src
    # The constants in these two products are normal. A subnormal input
    # cannot change the following +0.5 or -pi. Squaring abs(x) rounds
    # any subnormal to positive zero. A subnormal cubic term
    # disappears in the following +1. Retain
    # the separate rounding steps, including the subtraction from one.
    block = block.replace('r0.x = mulz(r1.w, c254.z) + c255.z;',
                          'precise float nxPhase = r1.w * c254.z;\n\tr0.x = nxPhase + c255.z;')
    block = block.replace('vectorResult.x = mulz(r0.x, c254.x);',
                          'precise float nxAngle = r0.x * c254.x;\n\tvectorResult.x = nxAngle;')
    block = block.replace('ps = max(r3.w, r3.w);', 'ps = r3.w;')
    # For abs(x) < 1 keep the same separately rounded square, cube
    # and subtraction. Otherwise the old clamped edge was exactly +0.
    # Check the input magnitudes with integer comparisons so infinity
    # and NaNs also yield +0. The largest float below 1 has a normal
    # positive edge, so this replaces the old edge's zero test exactly.
    clamp = 'vectorResult.yw = min(abs(r0.yw), c254.yy);'
    assert block.count(clamp) == 1
    block = block.replace(clamp,
                          'vectorResult.yw = abs(r0.yw);\n\tuint2 nxEdgeBits = asuint(vectorResult.wy);')
    for axis, factor, x, y in [('x', 'r0.z', 'r0.z', 'r0.x'), ('y', 'r1.z', 'r0.y', 'r1.z')]:
        old = f'r0.{axis} = mulz({x}, {y});'
        assert block.count(old) == 1
        block = block.replace(old, f'precise float nxOffset{axis.upper()} = {x} * {y};\n\t'
                              f'r0.{axis} = any(bool2(nxEdgeBits.{axis} >= 0x3f800000u, '
                              f'abs({factor}) < asfloat(0x00800000))) ? 0.0 : nxOffset{axis.upper()};')
    # The next mulz still tests this product before using it. Scaling a
    # tiny sine by 0.1 cannot make it normal, even without FMUL.FTZ.
    assert block.count('r0.z = mulz(r0.x, r3.w);') == 1
    block = block.replace('ps = mulz(c255.w, r0.x);',
                          'precise float nxWave = c255.w * r0.x;\n\tps = nxWave;')
    block = block.replace('vectorResult.xy = mulz(abs(r0.yw), abs(r0.yw));',
                          'precise float2 nxSquare = abs(r0.yw) * abs(r0.yw);\n\tvectorResult.xy = nxSquare;')
    block = block.replace('r0.xy = mulz(-r4.yx, abs(r0.wy)) + c254.yy;',
                          'precise float2 nxEdge = -r4.yx * abs(r0.wy);\n\tr0.xy = nxEdge + c254.yy;')
    return src[:start] + block.replace(last, 'oC0.xyzw = r3.xyzw;') + src[stop:]


def bloom_pixel(src):
    # The TU3 blur reads twelve RGB samples before the first pair sum.
    # Finish each pair before starting the next one. The repeated ZXY
    # rotations in the guest reduce to RGB at the output. The last pair
    # adds sample 11 to sample 10, with the second operand a MAX(x,x).
    # Keep every coordinate, weight, mulz and per-channel add in order.
    start = src.index('r9.xyz = tfetch2D(', src.index('void main('))
    stop = src.index('oC0.w = 1.0;', start)
    block = src[start:stop]
    assert sha256(block.encode()).hexdigest()[:16] == '723f9e6cb56ef9bb'
    samples = re.findall(r' = (tfetch2D\([^\n]+\.xyz);', block)
    assert len(samples) == 12
    terms = []
    for i, weight in enumerate(('0.yyy', '0.xxx', '0.zzz', '0.www', '1.xxx', '1.yyy')):
        a, b = 2*i, 2*i+1
        terms.append(f'precise float3 t{a} = {samples[a]};')
        terms.append(f'precise float3 t{b} = {samples[b]};')
        if i == 5:
            a, b = b, a
        terms.append(f'precise float3 nxPair{i} = t{a} + t{b};')
        product = f'mulz(nxPair{i}, WeightParam{weight})'
        terms.append(f'total = {product} + total;' if i else f'precise float3 total = {product};')
    terms.append('oC0.xyz = total;\n\t')
    return src[:start] + '\n\t'.join(terms) + src[stop:]


def downsample_pixel(src):
    # Compute the UVs alongside each pair of samples. This TU3 shader
    # has one read-only sampler and no intervening control flow. The
    # first sum uses offsets 1 and 0, followed by 2 through 15. Preserve
    # the guest's operand order even for the three scalar offset adds.
    start = src.index('r14.xy = r0.xy + g_avSampleOffsets(0).xy;', src.index('void main('))
    stop = src.index('oC0.w = 1.0;', start)
    assert sha256(src[start:stop].encode()).hexdigest()[:16] == '0821e17e673bc617'
    code = []
    for pair in range(0, 16, 2):
        for i in (pair, pair + 1):
            k = 1 - i if i < 2 else i
            offset = f'g_avSampleOffsets({k}).xy'
            coord = f'{offset} + r0.xy' if k in (2, 7, 12) else f'r0.xy + {offset}'
            code.append(f'precise float2 u{k} = {coord};')
            code.append(f'precise float3 t{i} = tfetch2D(s0_Texture2DDescriptorIndex, '
                        f's0_SamplerDescriptorIndex, u{k}, float2(0, 0)).xyz;')
        for i in (pair, pair + 1):
            code.append(f'nxSum = nxSum + t{i};' if i else 'precise float3 nxSum = t0;')
    code.append('oC0.xyz = mulz(nxSum, c255.xxx);')
    return src[:start] + '\n\t'.join(code) + '\n\t' + src[stop:]


POST_FILTERS = {BLOOM_PS: (bloom_pixel, 12), DOWNSAMPLE_PS: (downsample_pixel, 16)}

CLUSTER_TAG = '// ng2:cluster-filter-taps'
SHADOW_VERTICAL = 'material_1b603bc72ee58a7c_ps'

def schedule_filter(text, name):
    """Make independent filter taps visible to UAM without regrouping sums."""
    if name not in (BLOOM_PS, DOWNSAMPLE_PS, SHADOW_VERTICAL):
        return text
    assert CLUSTER_TAG not in text and text.count('void main()') == 1
    if name == DOWNSAMPLE_PS:
        # These coordinate expressions read only the interpolant and uniforms.
        # Prepare six, then one more per sum. Avoid keeping all 16 live.
        lines = text.splitlines(True)
        coords = [i for i, v in enumerate(lines) if 'precise vec2 ' in v and 'Registers.' in v]
        assert len(coords) == text.count('texture(') == 16
        for i, reg in zip(coords, (16, 15, *range(17, 31))):
            lhs, expr = lines[i].strip().split(' = ')
            assert re.fullmatch(r'precise vec2 _\d+', lhs)
            assert sorted(expr.removesuffix(';').split(' + ')) == [
                f'Registers.regs[{reg}].xy', 'in_var_TEXCOORD0.xy']
        sums = [i for i, v in enumerate(lines) if 'texture(' in v]
        assert [lines[i].count('texture(') for i in sums] == [2] + [1] * 14
        assert sorted(coords + sums) == list(range(coords[0], sums[-1] + 1))
        order = coords[:6]
        for i, total in enumerate(sums):
            order.append(total)
            if i + 6 < len(coords):
                order.append(coords[i + 6])
        lines[coords[0]:sums[-1] + 1] = [lines[i] for i in order]
        text = ''.join(lines)
    elif name == SHADOW_VERTICAL:
        coords = []
        assert text.count('texture(') == 4 and 'coord0' not in text
        for i, y in enumerate(('-0.0029296875', '-0.0009765625', '0.0029296875', '0.0009765625')):
            uv = f'in_var_TEXCOORD0.xy + vec2(0.0, {y})'
            assert text.count(uv) == 1
            coords.append(f'    precise vec2 coord{i} = {uv};\n')
            text = text.replace(uv, f'coord{i}')
        pos = text.index('    precise vec2 ', text.index('void main()'))
        text = text[:pos] + ''.join(coords) + text[pos:]
    return text.replace('void main()', CLUSTER_TAG + '\nvoid main()')


def composite_vertex(src):
    # This TU3 fullscreen vertex reads two float2 values from one
    # descriptor. Keep the two independent bounds, endian selection,
    # masked address loads and the multiplication by exp2(0).
    pos = 'r1.xy = vfetchRaw(vfetchIndex, 95, 4, 0, 37, false, true, 0, false).xy;'
    uv = 'r0.xy = vfetchRaw(vfetchIndex, 95, 4, 2, 37, false, true, 0, false).xy;'
    old = ('vfetchIndex = r0.x;\n\t' + pos + '\n\tr1.z = 0.0;\n\tr1.w = 1.0;\n\t' +
           uv + '\n\toPos.xyzw = max(r1.xyzw, r1.xyzw);\n\toTexCoord0.xy = max(r0.xy, r0.xy);')
    assert src.count(old) == 1 and src.count('vfetchRaw(vfetchIndex,') == 2
    assert 'uint size = (constant.y >> 2) & 0xFFFFFFu;' in src
    assert 'uint endian = constant.y & 3;' in src
    assert 'v.xy = asfloat(uint2(d0, vfetchLoad(address + 4, endian)));' in src
    replacement = """uint2 nxStream = g_VertexFetch(95);
    uint nxEndian = nxStream.y & 3u;
    uint nxIndex = uint(int(floor(r0.x))) * 4u;
    uint nxWords = (nxStream.y >> 2u) & 0xFFFFFFu;
    uint nxAddress = (nxStream.x & 0xFFFFFFFCu) + nxIndex * 4u;
    oPos.xyzw = float4(0, 0, 0, 1);
    oTexCoord0.xy = 0.0;
    if (nxIndex < nxWords)
        oPos.xy = asfloat(uint2(vfetchLoad(nxAddress, nxEndian),
                                vfetchLoad(nxAddress + 4u, nxEndian))) * exp2(float(0));
    if (nxIndex + 2u < nxWords)
        oTexCoord0.xy = asfloat(uint2(vfetchLoad(nxAddress + 8u, nxEndian),
                                      vfetchLoad(nxAddress + 12u, nxEndian))) * exp2(float(0));"""
    return src.replace(old, replacement)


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
LARGE_FILTERS = tuple((v, p, mode + '_1024') for v, p, mode in MATERIAL_PIXELS
                      if v == POST_VS and mode in ('horizontal', 'vertical'))
FOCUS_PIXEL = (0x815df1b3ccbfaa4e, 0x9fca50359d3f1717, "focus")
FOCUS_MIRROR = (*FOCUS_PIXEL[:2], "focus_mirror")
MATERIAL_PIXELS += LARGE_FILTERS + (FOCUS_PIXEL, FOCUS_MIRROR)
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


# Full bodies after disabling the guest shadow and texture clip gates.
# These differ from the shadow-enabled programs in SHADOW_VARIANCE.
BUMP_MATERIAL = {
    0x5e3a666b748e4ab2: 'd8ce2919b0501129',
    0xc977b75fe38d1382: '05ccd67fde8b54ca',
    0x7f43728b7abae8fc: '628547b27e5f1e7a',
}


def reflection_dot(body, ps):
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
    return body.replace(dot, f'{vec}.w + mulz({vec}.w, 1.0)')


def normal_products(body, ps):
    # Only the normalized vector from the checked UNORM normal map is
    # known finite. The other vector can be arbitrary. FMUL.FTZ flushes
    # its tiny inputs to signed zero. Both consumers (the nxTwice mask
    # and the ordered diffuse test) canonicalize a zero sum to +0.
    # Keep the normal's mask for 0 * NaN/Inf. Leave both masks on the
    # two later specular dots, which use the reflected, unbounded vector.
    detail = ps == 0x5e3a666b748e4ab2
    unit = 'r5' if detail else 'r1'
    pairs = [('r5.w', '-r4', unit), ('r0.z', unit, 'r3'), ('r0.w', unit, 'r2')] if detail else [
        ('r1.w', 'r4', unit)]
    for i, (reg, lhs, rhs) in enumerate(pairs):
        old = f'{reg} = dotz({lhs}.zxy, {rhs}.zxy);'
        assert body.count(old) == 1
        p = f'nxBumpDot{i}'
        code = (f'precise float3 {p} = select(abs({unit}.zxy) < asfloat(0x00800000), '
                f'(float3)0.0, {lhs}.zxy * {rhs}.zxy);\n\t'
                f'{reg} = ({p}.x + {p}.y) + {p}.z;')
        body = body.replace(old, code)
    return body


def shadow_normal(prefix, body, ps):
    # Both TU3 bodies are fingerprinted before this step. Each draw
    # checks the bound image and sampler in slot 2.
    for field, offset, reg, nx in (('Texture2D', 8, 'c0.z', 'nxTexture2'),
                                   ('Sampler', 520, 'c16.z', 'nxSampler2')):
        name = f'NormalSampler_{field}DescriptorIndex'
        raw = f'vk::RawBufferLoad<uint>(g_PushConstants.SharedConstants + {offset})'
        value = nx if 'cbuffer Registers {' in prefix else raw
        assert prefix.count(f'#define {name} {value}\n') == 1
        assert prefix.count(f'uint {name} : packoffset({reg});') == 1

    if ps == 0x5e3a666b748e4ab2:
        tex, unit, scale, twice, dst, view = 'r8', 'r5', 'r0.x', 'r0.x', 'r5.xyz', '-r4.xyz'
    else:
        tex = 'r9' if ps == 0xc977b75fe38d1382 else 'r5'
        unit, scale, twice, dst, view = 'r1', 'r1.x', 'r0.y', 'r1.yzw', 'r4.xyz'

    # Each decoded UNORM component (t+t)-1 is +0 or has magnitude
    # >= 2^-24. Thus a nonzero ZXY sum is at least 2^-48. Adding
    # 2^-126 rounds straight back to that sum in binary32 (RN or RZ).
    # At zero the addition supplies exactly the previous finite floor.
    length = f'ps = clamp(rsqrt(abs({scale})), FLT_MIN, FLT_MAX);'
    product = f'{unit}.xyz = mulz({tex}.xyz, {scale}xx);'
    assert body.count(length) == body.count(product) == 1
    body = body.replace(length, f'ps = rsqrt({scale} + asfloat(0x00800000));')
    body = body.replace(product, f'precise float3 nxUnit = ({tex}.xyz * {scale}xx);\n\t{unit}.xyz = nxUnit;')

    # The two light directions feed only dotz followed by max(dot, 0).
    # A reciprocal square root of a finite length squared cannot be
    # subnormal. With an infinite sum the inverse is zero. The scaled
    # components then contribute zeros or NaNs (0 * inf) to dotz, and
    # the ordered positive test returns +0 in both cases. Keep the tiny
    # input masks: normalizing a tiny component can make it normal.
    detail = ps == 0x5e3a666b748e4ab2
    factor = 'r0.yyy' if detail else 'r1.yyy'
    for light in ('r2', 'r3'):
        source = f'mulz({factor}, {light}.xyz)'
        assert body.count(f'nxLengthSq3({light}.zxy)') == body.count(source) == 1
        body = body.replace(source, f'select(abs({light}.xyz) < asfloat(0x00800000), '
                                    f'(float3)0.0, {factor} * {light}.xyz)')
    # The view inverse has the same range. When it is zero, each
    # normalized component and reflected component is zero or NaN.
    # Both final specular dots map to +0. Keep the input mask even
    # when rsqrt(0) was clamped to the largest finite float.
    inv = 'r3.w' if ps == 0x7f43728b7abae8fc else 'r2.w'
    sign = '' if detail else '-'
    seq = (f'{inv} = nxLengthSq3({sign}r4.zxy);\n\t'
           f'ps = clamp(rsqrt(abs({inv})), FLT_MIN, FLT_MAX);\n\t{inv} = ps;\n\t')
    source = f'r4.xyz = mulz({inv}ww, {sign}r4.xyz);'
    assert body.count(seq + source) == 1
    body = body.replace(source, f'r4.xyz = select(abs(r4.xyz) < asfloat(0x00800000), '
                                f'(float3)0.0, {inv}ww * {sign}r4.xyz);')

    # TU3 swaps the two specular lanes before exp2. Save both dots in
    # light order, including positive subnormals. For the detail shader
    # the other lanes feed two separately masked diffuse products.
    source = ('r2.xyzw = max(r0.xyzw, c255.xxxx);' if detail else
              'r1.xy = max(r1.yx, c255.xx);')
    assert body.count(source) == 1 and 'c255 = asfloat(uint4(0x0, 0x3F800000,' in body
    dots = 'r0.yx' if detail else 'r1.yx'
    diffuse = 'precise float2 nxDiffuse = r0.zw;\n\t' if detail else ''
    body = body.replace(source, diffuse + f'precise float2 nxBase = {dots};')
    if detail:
        for i, (src, lane) in enumerate((('www', 'y'), ('zzz', 'x'))):
            color = f'DirLightCol{i}.xyz'
            product = f'nxUniform(r2.{src}, {color})'
            assert body.count(product) == 1
            body = body.replace(product, f'(select(nxDiffuse.{lane} >= asfloat(0x00800000), '
                                         f'nxDiffuse.{lane}, 0.0) * {color})')

    # One intensity feeds all three channels. The draw guard proves
    # finite normal light colors. Masking that scalar before the product
    # can change only the sign of zero. Both the detail diffuse sum
    # and the specular sum feed a tiny-operand mask before any other use.
    reg = 'r6' if detail else 'r7'
    for i, value in enumerate(('r0.w', reg + '.x')):
        color = f'DirLightCol{i}.xyz'
        product = f'nxUniform({value}{value[-1]*2}, {color})'
        assert body.count(product) == 1
        lane = 'xy'[i]
        body = body.replace(product, f'(select(and(nxBase.{lane} > 0.0, {value} >= asfloat(0x00800000)), '
                                     f'{value}, 0.0) * {color})')
    masked = ('mulz(r7.xyz, r9.xyz)' if ps == 0x7f43728b7abae8fc else
              f'nxUniform({reg}.xyz, BumpFactor.xyz)')
    assert f'+ {reg}.xyz;\n\t{reg}.xyz = {masked};' in body
    assert not detail or 'mulz(r1.xyz, r5.xyz) + r6.xyz;' in body

    # If d is tiny, d + mulz(d, 1) is still tiny and the next mulz
    # returns +0. Test d itself before doubling, even for subnormals
    # whose double would be normal. Keep both tests and the final add.
    dot = unit + '.w'
    old = (f'{twice} = {dot} + mulz({dot}, 1.0);\n\t'
           f'{dst} = mulz(-{unit}.xyz, {twice}{twice[-1]*2}) + {view};')
    assert body.count(old) == 1
    # Both dotz consumers clear either sign of a zero lane.
    tail = body.split(old)[1]
    assert tail.startswith('\n\tr0.x = dotz(r3.zxy, r5.zxy);\n\tr0.y = dotz(r2.zxy, r5.zxy);' if detail else
                           '\n\tr1.x = dotz(r2.zxy, r1.wyz);\n\tr1.y = dotz(r6.zxy, r1.wyz);')

    # Mask the power for an unordered or nonpositive dot at the color
    # product. The original zero base gave exp2(-inf) = 0 for c8.w > 0.
    # Positive finite binary32 inputs produce logs in [-149,128].
    # At either infinity the old clamp to +/-FLT_MAX gave magnitude
    # > 511 after multiplying by the checked power. exp2 has the same
    # endpoint there. Only change the two logs feeding BumpFactor.w.
    region, suffix = tail.split(' * BumpFactor.ww;')
    for i, lane in enumerate(('r2.y', 'r2.x') if detail else ('r1.x', 'r1.y')):
        expr = f'clamp(log2(abs({lane})), FLT_MIN, FLT_MAX)'
        assert region.count(expr) == 1
        region = region.replace(expr, f'log2(abs(nxBase.{"xy"[i]}))')
    body = body[:-len(tail)] + region + ' * BumpFactor.ww;' + suffix
    if 'cbuffer Registers {' in prefix:
        body = normal_products(body, ps)
    # The decoded vector has length <= sqrt(3), so every nonzero
    # normalized component is normal. For the detail profile the original
    # comparison shares a predicate with the two diffuse dots on Maxwell.
    empty = f'abs({unit}.xyz) < asfloat(0x00800000)' if detail else f'{unit}.xyz == 0.0'
    return body.replace(old, f'precise float nxTwice = select(abs({dot}) < asfloat(0x00800000), '
                        f'0.0, {dot} + {dot});\n\t'
                        f'precise float3 nxScaled = select({empty}, '
                        f'(float3)0.0, -{unit}.xyz * nxTwice);\n\t'
                        f'{dst} = nxScaled + {view};')


def shadow_uniforms(prefix, body, ps):
    # Shadow-enabled draws check c1.y for a finite, normal scale and
    # c1.z for exactly one. Both forms check the live light lanes in
    # c8, c10 and c12. Keep the varying-side mulz test and its +0 result.
    names = [('ShadowData', 1)]
    if ps in BUMP_SHADOW:
        names.extend([('BumpFactor', 8), ('DirLightCol0', 10), ('DirLightCol1', 12)])
        pattern = r'mulz\((r\d+\.[xyzw]+), ((?:BumpFactor|DirLightCol[01])\.(?:xyz|ww))\)'
        expected = {0x5e3a666b748e4ab2: 6, 0xc977b75fe38d1382: 4, 0x7f43728b7abae8fc: 3}
        body, count = re.subn(pattern, r'nxUniform(\1, \2)', body)
        assert count == expected[ps]
        # All three TU3 bodies have been checked in full. Two clamped
        # log2 results feed c8.w, then each lane is consumed by exp2.
        # The CPU checks for a finite positive power >= 2^-119.
        logs = 'r6.xy' if ps == 0x5e3a666b748e4ab2 else 'r1.xy'
        scale = f'nxUniform({logs}, BumpFactor.ww)'
        assert body.count(scale) == 1
        body = body.replace(scale, f'{logs} * BumpFactor.ww')
        body = shadow_normal(prefix, body, ps)
    for name, index in names:
        value = (f'regs[{index}]' if 'cbuffer Registers {' in prefix else
                 f'vk::RawBufferLoad<float4>(g_PushConstants.PixelShaderConstants + {index * 16}, 0x10)')
        assert prefix.count(f'#define {name} {value}\n') == 1
    for width in ('', '3') if ps in BUMP_SHADOW else ('',):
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
    lit = f'or({mean} >= {pos}.z, {mean} == {moment})'
    # A positive subnormal projection weight makes mulz return +0
    # even for an infinite operand. Its final factor is therefore 1.
    # Leave the texture reads under exactly the original predicates.
    if inside:
        # The outer p0 has already required a positive weight and a
        # nonzero mask. Only test for tiny weights after the fetch.
        assert body.index(f'ps = {pos}.w > 0.0;') < body.index('if (p0)') < sample
        condition = f'!or({lit}, {pos}.w < asfloat(0x00800000))'
    else:
        mask = SHADOW_PIXELS[ps][2]
        condition = f'and(!{lit}, and({pos}.w >= asfloat(0x00800000), {mask} != 0.0))'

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
        // A non-tiny bias bounds the reciprocal by 2^126. Otherwise
        // mulz returns zero even for an infinite reciprocal. Preserve
        // the lower bound (FLT_MIN here means -FLT_MAX).
        precise float nxRatio = mulz(nxBias, clamp(rcp(nxSum), FLT_MIN, asfloat(0x7f800000)));
        // Only the variance exponent is fixed at one. The log of a
        // finite binary32 value cannot exceed 128. Below -128 both
        // exponentials are tiny and nxUniform selects positive zero.
        // Keep the clamp between log2 and exp2 to prevent cancellation.
        precise float nxLog = clamp(log2(abs(nxRatio)), -128.0, 128.0);
        // The nearest binary32 neighbours of 1 have |log2| above
        // 8e-8. Only log2(1) reaches zero and exp2(+/-0) is 1.
        precise float nxExp = nxUniform(exp2(nxLog), ShadowData.y) + ShadowData.w;
        nxShadow = nxUniform({subtract}, {pos}.w) + 1.0;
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
    if inside:
        # These two kernels already guard the shadow texture with p0.
        # Its complement writes max(1, 1). Preserve the two color
        # assignments in the three-texture shader. Pre-initializing
        # its packed color register changed NaN payloads on replay.
        default = ('\tif (!p0)\n\t{\n\t\tps = max(c255.x, c255.x);\n'
                   f'\t\t{result} = ps;\n\t}}\n')
        assert 'c255 = asfloat(uint4(0x3F800000, 0x0, 0x0, 0x0))' in body
        assert body.count('\tif (p0)') == body.count(default) == 1
        assert body.index('\tif (p0)') < sample < body.index(default)
        if ps == 0xf7bec68d4b861b81:
            body = body.replace(default, default.replace('if (!p0)', 'else'))
        else:
            body = body.replace(default, '').replace('\tif (p0)', f'\t{result} = 1.0;\n\tif (p0)')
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


JOINT_BUMP_READS = {
    name: (shadow, ps == 0x7f43728b7abae8fc)
    for ps in BUMP_SHADOW if ps in JOINT_SHADOW
    for intact in (False, True)
    for shadow, name in ((True, shadow_name(ps, intact)),
                         (False, f'unorm_{ps:016x}' + ('_intact' if intact else '') + '_ps'))
}


PAIRED_READS = {
    '611f4566c2c280d4_ps': (0, 1),
    '7298b905cf169af7_ps': (0, 2, 1),
    'ea0d6bca49ac35f4_ps': (0, 2, 1),
    'material_f7bec68d4b861b81_ps': (0, 2, 1),
    'unorm_3a55802bc9c3d94f_ps': (0, 1),
    'material_c977b75fe38d1382_ps': (0, 2),
    'material_7f43728b7abae8fc_ps': (0, 2, 3),
}


def schedule_joint_reads(text, name):
    """Overlap direct interpolant reads within a single basic block."""
    if name not in JOINT_BUMP_READS and name not in PAIRED_READS:
        return text
    shadow, specular = JOINT_BUMP_READS.get(name, (False, False))
    lines = text.splitlines(True)
    reads = [i for i, v in enumerate(lines) if 'texture(' in v]
    slots = PAIRED_READS.get(name) or (
        ([2, 0] if shadow else [0, 2]) + ([3] if specular else []) + ([14] if shadow else []))
    assert len(reads) == len(slots)
    for i, slot in zip(reads, slots):
        uv = {0: '0.xy', 1: '0.zw', 2: '1.xy', 3: '1.zw', 14: '7.xy'}[slot]
        assert re.fullmatch(r'    vec[34] _\d+ = texture\(SPIRV_Cross_CombinednxTexture'
                            + f'{slot}nxSampler{slot}, in_var_TEXCOORD' + re.escape(uv)
                            + r'\)(?:\.[xyzw]{3})?;\n', lines[i])
    lo, hi = reads[0], reads[-1] + 1
    assert all(re.match(r'    (?:(?:precise )?(?:[bui]?vec[234]|float|bool|uint|int) )?_\d+\b', v)
               and v.endswith(';\n') and v.count(';') == 1 for v in lines[lo:hi])
    if name == 'material_7f43728b7abae8fc_ps':
        # Keep 31 registers by delaying sampler 3 until the normal swizzle.
        anchors = [i for i in range(reads[1] + 1, reads[2])
                   if re.fullmatch(r'    vec3 _\d+ = mix\(.*\)\.zxy;\n', lines[i])]
        assert len(anchors) == 2
        lines.insert(anchors[0], lines.pop(reads.pop()))
        hi = reads[-1] + 1
    elif specular and not shadow:
        # A third live sample here would push UAM from 23 to 32 registers.
        # Issue it just before the reflection vector feeds the two dot products.
        anchors = [i for i in range(reads[1] + 1, reads[2])
                   if re.match(r'    precise vec3 _\d+ = mix\(.*equal\(.*\) \+ ', lines[i])]
        assert len(anchors) == 1
        lines.insert(anchors[0], lines.pop(reads.pop()))
        hi = reads[-1] + 1
    group = reversed(reads) if shadow and specular else reads
    lines[lo:hi] = [lines[i] for i in group] + [lines[i] for i in range(lo, hi) if i not in reads]
    return ''.join(lines)


# Only the paired mesh programs below consume COLOR0.w plus an extra
# opacity from TEXCOORD5.w. Their geometry shaders write zero to that
# lane. Retain the actual texture reads, color lanes and alpha addition.
ZERO_DETAIL_ALPHA = {
    0x3a55802bc9c3d94f: 0xe70e22c9b3ad0486,
    0x5d68da19b900e295: 0xd03a50e8a124940e,
    0x6b73ef334f5b4ae3: 0xcf9def7451f09e23,
    0x6a0b41f22f54ebfd: 0xcf9def7451f09e23,
}


def check_detail_alpha(shader):
    writes = re.findall(r'\boTexCoord5(?:\.[xyzw]*w[xyzw]*)?\s*=(?!=)[^;]*;', shader)
    assert writes == ['oTexCoord5 = 0.0;', 'oTexCoord5.w = 0.0;']


def paired_detail_alpha(body, ps):
    programs = [p[0] for p in GEOMETRY_PIXELS if p[1] == ps]
    assert programs == [ZERO_DETAIL_ALPHA[ps]]
    load = 'float4 r1 = iTexCoord5;'
    assert body.count(load) == 1
    return body.replace(load, 'float4 r1 = float4(iTexCoord5.xyz, 0.0);')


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
    if ps in BUMP_SHADOW:
        main = reflection_dot(main, ps)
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
        main = joint_color(prefix, main, ps)
    elif ps in ZERO_DETAIL_ALPHA:
        main = paired_detail_alpha(main, ps)
    if ps in BUMP_SHADOW:
        main = shadow_albedo(main, ps, intact)
    if ps == 0x5e3a666b748e4ab2:
        main = detail_color(main, unorm=False)
    result = prefix + 'void main(' + main
    # FindShadowPixel rejects alpha tests, multisampling and coverage.
    # Use the live depth buffer only when TU3's clip and SupDel are both
    # proven inactive. Keep every shadow tap and color calculation.
    return early_opaque(result) if intact else result


def detail_color(body, *, unorm):
    # The detail mode is uniform for this draw. Exactly one arm
    # multiplies RGB, with the doubling still rounded before the product.
    flag = '(g_Booleans(4) & 1024u)'
    product = 'r1.xzw = mulz(r1.xzw, r0.zyx);'
    double = 'r1.xzw = r1.xzw + r1.xzw;'
    single = f'{{\n\t\t\t{product}\n\t\t}}'
    bright = f'{{\n\t\t\t{double}\n\t\t\t{product}\n\t\t}}'
    source = (f'if (({flag} != 0) == true)\n\t\t{single}\n\t\t'
              f'if (({flag} != 0) == false)\n\t\t{bright}')
    assert body.count(source) == 1 and body.count(flag) == 2
    if unorm:
        result = (f'if ({flag} == 0) {double}\n\t\t'
                  'r1.xzw = select(abs(r0.zyx) < asfloat(0x00800000), (float3)0.0, r1.xzw * r0.zyx);')
    else:
        # Keep the full mulz in each arm here. Hoisting the masked
        # product increases the live register count on Maxwell.
        result = f'if ({flag} == 0)\n\t\t{bright}\n\t\telse\n\t\t{single}'
    return body.replace(source, result)


def shadow_albedo(body, ps, intact):
    # The product is consumed only by another mulz. Defer the +0
    # selection until after the second multiply, keeping each tiny
    # factor test, the rounded intermediate and the original sum.
    rgb, light = ('r1.xzw', 'r6') if ps == 0x5e3a666b748e4ab2 else ('r0.xzw', 'r7')
    first = f'vectorResult.xyz = mulz({rgb}, {light}.xyz);'
    second = f'mulz(r0.xyz, {light}.www)'
    assert body.count(first) == body.count(second) == 1
    through = body.split(first)[1].split(second)[0]
    assert re.findall(r'\br0\.[xyzw]*[xyz][xyzw]* = [^;]+;', through) == ['r0.xyz = vectorResult.xyz;']
    tiny = 'asfloat(0x00800000)'
    empty = f'abs(nxAlbedo) < {tiny}'
    if intact:
        # joint_color verified the UNORM albedo. A tiny color factor
        # cannot grow to a normal product with this sample.
        assert ps in JOINT_SHADOW
    else:
        empty = f'or({empty}, abs({light}.xyz) < {tiny})'
    body = body.replace(first, f'precise float3 nxAlbedo = {rgb};\n\tbool3 nxEmpty = {empty};\n\t'
                               f'vectorResult.xyz = nxAlbedo * {light}.xyz;')
    return body.replace(second, f'select(or(abs(r0.xyz) < {tiny}, or(abs({light}.www) < {tiny}, nxEmpty)), '
                                f'(float3)0.0, r0.xyz * {light}.www)')


def check_shadow_layout(ps, text, base, intact=False, *, opaque=False):
    check_inputs(text, f'{ps:016x}_ps')
    if intact:
        line = 'layout(location = 6) in vec4 in_var_TEXCOORD6;'
        assert ps in JOINT_SHADOW and base.count(line) == 1
        assert 'TEXCOORD6' not in text and 'regs[30]' not in text
        assert 'layout(early_fragment_tests) in;' in text
        assert 'discard' not in text and 'gl_FragDepth' not in text and 'gl_SampleMask' not in text
        base = base.replace(line, '')
    if intact or opaque:
        # The alpha comparison was the last read from the shared block.
        # Binding 1 (the live PS registers) and all samplers must match.
        assert base.count('// banjo-dk ubo=6 ') == 1 and text.count('// banjo-dk ubo=2 ') == 1
        assert 'Shared' not in text and 'binding = 2,' not in text
        base = base.replace('// banjo-dk ubo=6 ', '// banjo-dk ubo=2 ')
    for pattern in (r'^// banjo-dk .*$', r'^layout\(location = \d+\) in .*$', r'texture\(\w+'):
        assert sorted(re.findall(pattern, base, re.M)) == sorted(re.findall(pattern, text, re.M))
    assert 'nxTexture14nxSampler14' in text
    assert ('g_SpecConstants & 2u' in text) == (not (intact or opaque))
    if ps in BUMP_SHADOW:
        assert 'nxTexture2nxSampler2' in text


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
    if ps in BUMP_SHADOW:
        products = 86 if ps == 0x5e3a666b748e4ab2 else 62
        assert check_fmul_ftz(blob[16+size:], name, separate=True) == products
    check_shadow_layout(ps, text, base.with_suffix('.glsl').read_text(), intact)
    if not intact:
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
	precise float nxWhiteFactor = select(abs(nxInverse) < asfloat(0x00800000), 0.0, nxInverse);
	oTexCoord1 = float4(nxExposure, nxWhiteFactor, 0.0, 0.0);''')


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
    assert src.count('float4 c255 = asfloat(uint4(0x3A83126F, 0x3F800000, 0x0, 0x0));') == 1
    # The flat interpolant already masks a tiny inverse. With finite t
    # the sign of t * 0 disappears in 1 + t * 0. For infinite t the
    # reciprocal of 1 + t is zero and the numerator is masked below.
    # NaN t still produces a NaN numerator. Keep the test on t itself.
    tail = tail.replace('r2.z = mulz(r2.y, r0.z);',
                        'r2.z = select(abs(r2.y) < asfloat(0x00800000), 0.0, r2.y * r0.z);')
    # The numerator t * (1 + mulz(t, inverse)) feeds only another mulz.
    # Tiny t makes the factor 1. A tiny factor can only be exact zero
    # (the closest binary32 gap at 1 is 2^-24), requiring a finite t.
    # Either product is masked to +0 by the next mulz before any use.
    tail = tail.replace('vectorResult.w = mulz(r2.y, r3.z);',
                        'precise float nxNumerator = r2.y * r3.z;\n\tvectorResult.w = nxNumerator;')
    # The masked quotient cannot have a nonzero subnormal magnitude.
    # For |t| < 2^-26 the divisor 1+t rounds to 1 (or its lower
    # neighbour under RTZ). Otherwise |1+t*inverse| is zero or at
    # least 2^-24 and |t| / |1+t| is bounded below by 2^-27.
    # If rcp(.001+t) is tiny both sums round identically and the
    # first reciprocal already masks the quotient. Both reciprocals
    # are clamped, and the following RGB select masks signed zeros.
    tail = tail.replace('r0.w = mulz(r0.z, r0.w);', 'r0.w = r0.z * r0.w;')
    tail = tail.replace('r0.z = r0.z > r2.y;', 'bool nxLimit = r0.z > r2.y;')
    tail = tail.replace('p0 = r0.z == 0.0;\n\tps = p0 ? 0.0 : 1.0;\n\tr2.xyz = vectorResult.xyz;\n\tif (!p0)',
                        'r2.xyz = vectorResult.xyz;\n\tif (nxLimit)')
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


def tone_limit(text):
    # Only the ordered (mapped > t) arm executes min. A scene NaN
    # propagates to t, or makes t=0 when exposure is tiny. Neither
    # enters the arm. Both scalars are ordered here and mulz masks
    # zero times infinity, so the scaled RGB is also free of NaNs.
    # Keep the original min, including its operand order at +/-0.
    segment = text[text.index('void main()'):text.index('texture(SPIRV_Cross_CombinednxTexture1')]
    assert source_key(segment) == 0x5200681d10a5179c
    choice = 'mix(mix(min(_135, _86), _86, isnan(_135)), _135, isnan(_86))'
    assert segment.count(choice) == text.count(choice) == 1
    text = text.replace(choice, 'min(_135, _86)')
    # The bloom coordinate is a copy of the scene UV. Only .w is
    # overwritten by the tone curve. Both reads run on every path,
    # so issue them together before the luminance and highlight math.
    scene = '    vec4 _85 = texture(SPIRV_Cross_CombinednxTexture0nxSampler0, _79.xy);\n'
    bloom = '    vec4 _143 = texture(SPIRV_Cross_CombinednxTexture1nxSampler1, _124.xy);\n'
    assert 'vec4 _124 = _79;\n    _124.w = _24;' in segment
    assert text.count(scene) == text.count(bloom) == 1 and 'discard;' not in segment
    text = text.replace(bloom, '').replace(scene, scene + bloom.replace('_124.xy', '_79.xy'))
    return tone_bloom(text)


def tone_bloom(text):
    # MaterialPixel::bloomProduct requires a normal finite c15.y and a
    # zero swap word. FTZ converts tiny samples to signed zero and the
    # +0.0 addend makes either sign positive. Keep the scene addition
    # separate so that rounding the bloom product still precedes it.
    first = text.index('    bvec4 _148 = ')
    end = text.index('    SPIRV_CROSS_BRANCH', first)
    assert source_key(text[first:end]) == 0x4eeee432fc8107aa
    assert 'Shared.sc[42].x' not in text
    return text[:first] + '''    precise vec4 _27 = fma(_143, Registers.regs[15].yyyy, vec4(uintBitsToFloat(Shared.sc[42].x)));
    precise vec4 _158 = _27 + vec4(_138.xyz, _85.w);
''' + text[end:]


def check_tone_bloom(blob):
    ops = dksh_instructions(blob)
    indices = [i for i, word in enumerate(ops) if is_ffma(word >> 48)]
    assert len(indices) == 4
    i = indices[0]
    assert i > 0 and indices == list(range(i, i + 4))
    # c[4][672] -> R0, then four FMAs with c[3][244] and four
    # separately rounded adds. R0 remains live across all four FMAs.
    assert ops[i - 1] == 0x4c9807900a870000
    for lane in range(4):
        op, add = ops[i + lane], ops[i + lane + 4]
        assert op >> 48 == 0x49a0 and (op >> 39) & 255 == 0 and op & 255
        assert (op >> 34) & 31 == 3 and (op >> 20) & 0x3fff == 61
        assert add >> 44 == 0x5c581 and (add >> 8) & 255 == op & 255


UNORM_SHADOWS = (0xf7bec68d4b861b81, 0x855d739ccff31104, 0x6a0b41f22f54ebfd,
                 INSTANCE_PIXEL, 0x981c9e8b0411260c, 0x6b73ef334f5b4ae3)
UNORM_NORMALS = tuple(f'{ps:016x}_ps' for ps in BUMP_SHADOW)
JOINT_MATERIAL = {0x3a55802bc9c3d94f: 'a969e94bf9b14b90', 0x5d68da19b900e295: 'e878ca6e06be3a05'}
UNORM_JOINTS = tuple(f'{ps:016x}_ps' for ps in JOINT_MATERIAL)
UNORM_INTACT = {f'{ps:016x}_intact_ps': f'{ps:016x}_ps' for ps in BUMP_SHADOW if ps in JOINT_SHADOW}
CITY_DETAIL = 'ea0d6bca49ac35f4_ps'
DETAIL_SHADOW = 'f7bec68d4b861b81_ps'
SHARED_DETAIL = {
    'shared_detail_ps': CITY_DETAIL,
    'shared_shadow_ps': DETAIL_SHADOW,
    'shared_material_ps': DETAIL_SHADOW,
    'uv_detail_ps': CITY_DETAIL,
    'uv_shadow_ps': DETAIL_SHADOW,
    'uv_material_ps': DETAIL_SHADOW,
}
STRIP_SPEC = 'strip_spec_ps'
UNORM_SOURCES = {**UNORM_INTACT, **SHARED_DETAIL, STRIP_SPEC: '483048e829ed8aed_ps'}
CUTOUT_DETAIL = 'eebd67da77be6625_ps'
UNORM_INPUTS = (('45fbd24ec456f394_ps', 'f4ed35005ad35885_ps') +
                tuple(f'{ps:016x}_ps' for ps in UNORM_SHADOWS) + UNORM_NORMALS + UNORM_JOINTS +
                tuple(UNORM_INTACT) + (CITY_DETAIL,) + tuple(SHARED_DETAIL) + (CUTOUT_DETAIL, STRIP_SPEC))


def joint_color(prefix, body, ps, shadow=True):
    # Both uses require a checked UNORM albedo texture in slot 0.
    # Their complete bodies have already passed the TU3 fingerprints.
    assert ps in JOINT_SHADOW
    for label, reg, offset in (('Texture2D', 'nxTexture0', 0), ('Sampler', 'nxSampler0', 512)):
        raw = f'vk::RawBufferLoad<uint>(g_PushConstants.SharedConstants + {offset})'
        value = reg if 'cbuffer Registers {' in prefix else raw
        assert prefix.count(f'#define TextureSampler_{label}DescriptorIndex {value}\n') == 1
    if ps in BUMP_SHADOW:
        # shadow_albedo handles this pair after the descriptor checks.
        return body
    assert ps in JOINT_MATERIAL
    detail = ps == 0x3a55802bc9c3d94f
    if detail:
        body = body.replace('vectorResult.xyzw = mulz(r0.xyzw, r1.wxyz);',
                            'vectorResult.x = 0.0;\n\tvectorResult.yzw = mulz(r0.yzw, r1.xyz);')
    else:
        body = body.replace('oC0.w = r4.x + r1.w;', 'oC0.w = r4.x + 0.0;')

    # A UNORM albedo cannot promote a tiny vertex color. Keep its own
    # mask through the next multiply and preserve opacity separately.
    first = 'vectorResult.xyzw = mulz(r2.yxzw, r4.wxyz);'
    rgb = 'r2.yzw' if detail else 'r4.yzw'
    last = f'mulz({rgb}, r4.xxx)'
    assert body.count(first) == body.count(last) == 1
    through = body.split(first)[1].split(last)[0]
    assert f'{rgb[:2]}.xyzw = vectorResult.xyzw;' in through
    body = body.replace(first, 'vectorResult.x = mulz(r2.y, r4.w);\n\t'
                               'bool3 nxDark = abs(r2.xzw) < asfloat(0x00800000);\n\t'
                               'vectorResult.yzw = r2.xzw * r4.xyz;')
    product = f'abs({rgb}) < asfloat(0x00800000)'
    if not shadow:
        # The guest shadow factor is one in this program.
        return body.replace(last, f'select(or({product}, nxDark), (float3)0.0, {rgb})')
    assert 'r4.x = nxShadow;' in through
    # In the detail shader comparing the shadow term first avoids
    # two extra live registers on Maxwell.
    intensity = 'abs(r4.xxx) < asfloat(0x00800000)'
    mask = f'or({intensity}, or(nxDark, {product}))' if detail else f'or({product}, or({intensity}, nxDark))'
    return body.replace(last, f'select({mask}, (float3)0.0, {rgb} * r4.xxx)')


def unorm_joint(src, ps):
    # These paired, skinned programs have no active shadow, no texture
    # clip and four unused SupDel lanes. The vertex contract below also
    # proves TEXCOORD5.w is zero, including the detail opacity factor.
    program, = (m for m in GEOMETRY_PIXELS if m[:2] == (JOINT_SHADOW[ps], ps))
    # joint_color already folds the same lane after checking the hash.
    prefix, body = material_pixel(src, program, joint=True).split('void main(')
    assert sha256(body.encode()).hexdigest()[:16] == JOINT_MATERIAL[ps]
    sup = ('regs[30]' if 'cbuffer Registers {' in prefix else
           'vk::RawBufferLoad<float4>(g_PushConstants.PixelShaderConstants + 480, 0x10)')
    assert prefix.count(f'#define SupDel {sup}\n') == 1
    body = body.replace('clip(any(c255.yyyy > r2.xyzw) ? -1 : 1);', '')
    assert body.count('clip(') == 1
    body = joint_color(prefix, body, ps, shadow=False)
    return prefix + 'void main(' + body


def unorm_normal(src, ps, intact=False):
    program, = (m for m in GEOMETRY_PIXELS if m[1] == ps)
    prefix, body = material_pixel(src, program).split('void main(')
    if intact:
        assert JOINT_SHADOW[ps] == program[0]
        # BUMP_MATERIAL verifies the complete TU3 body, including the
        # TEXCOORD6.y comparison. Only the unused-ID program loses it.
        sup = ('regs[30]' if 'cbuffer Registers {' in prefix else
               'vk::RawBufferLoad<float4>(g_PushConstants.PixelShaderConstants + 480, 0x10)')
        assert prefix.count(f'#define SupDel {sup}\n') == 1
        test = 'clip(any(c255.xxxx > r5.xyzw) ? -1 : 1);'
        assert body.count(test) == 1 and body.count('clip(') == 2
        body = body.replace(test, '')
    prefix, body = shadow_uniforms(prefix, body, ps)
    detail = ps == 0x5e3a666b748e4ab2
    slot = int(detail)
    sampler = 'TextureSampler2' if detail else 'TextureSampler'
    for field, offset, nx in (('Texture2D', 4*slot, 'nxTexture'), ('Sampler', 512+4*slot, 'nxSampler')):
        raw = f'vk::RawBufferLoad<uint>(g_PushConstants.SharedConstants + {offset})'
        value = nx + str(slot) if 'cbuffer Registers {' in prefix else raw
        assert prefix.count(f'#define {sampler}_{field}DescriptorIndex {value}\n') == 1

    # In these fingerprinted no-shadow programs, the last shadow
    # select writes exactly one. Preserve mulz(x, 1)'s tiny-value
    # check and the independent fog multiply in the following lines.
    lane, light = ('z', 'r6') if detail else ('y', 'r7')
    zero = f'r0.{lane} = 0.0;'
    one = f'{light}.w = select(r0.{lane} == 0.0, c255.y, {light}.w);'
    assert body.count(zero) == body.count(one) == 1
    between, tail = body.split(zero)[1].split(one)
    assert not re.search(rf'\br0(?:\.[xyzw]*{lane}[xyzw]*)? = ', between)
    assert not re.search(rf'\b{light}(?:\.[xyzw]*w[xyzw]*)? = ', tail)
    assert 'c255 = asfloat(uint4(0x0, 0x3F800000,' in body
    # Each result feeds another mulz. A UNORM sample cannot promote a
    # tiny factor into a nonzero Xenos operand. Keep the sample test.
    if detail:
        body = detail_color(body, unorm=True)
        for rgb in ('r1.xzw', 'r0.xyz'):
            product = f'mulz({rgb}, r6.www)'
            assert tail.count(product) == 1
            body = body.replace(product, f'select(abs({rgb}) < asfloat(0x00800000), (float3)0.0, {rgb})')
    else:
        # Both masks select +0. Evaluate the unmasked product once and
        # apply the sample and product tests together at accumulation.
        old = 'vectorResult.xyz = mulz(r0.xzw, r7.xyz);'
        final = 'mulz(r0.xyz, r7.www)'
        assert tail.count(old) == tail.count(final) == 1
        assert tail.split(old)[1].split(final)[0].count('r0.xyz = vectorResult.xyz;') == 1
        body = body.replace(old, 'precise float3 nxAlbedo = r0.xzw;\n\tvectorResult.xyz = nxAlbedo * r7.xyz;')
        body = body.replace(final, 'select(or(abs(r0.xyz) < asfloat(0x00800000), '
                                   'abs(nxAlbedo) < asfloat(0x00800000)), (float3)0.0, r0.xyz)')
    return prefix + 'void main(' + body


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

    # In these TU3 blocks the unmasked RGB products have no other
    # consumers. Carry the original per-channel tests to the final
    # multiplication. Leave alpha, sample placement and addition order
    # untouched. The two 855d branches need distinct local masks.
    def small(x):
        return f'abs({x}) < asfloat(0x00800000)'

    def masked(a, b):
        return (f'select(or({small(a)}, or({small(b)}, nxDark)), '
                f'(float3)0.0, {a} * {b})')

    def layers(dst, base, sample, intermediate, color, shadow):
        count = 2 if ps == 0x855d739ccff31104 else 1
        sep = '\n        ' if count == 2 else '\n\t'
        old = sep.join((f'{dst} = mulz({base}, {sample});',
                        f'{intermediate} = mulz({dst}, {color});',
                        f'{color} = mulz({intermediate}, {shadow})'))
        assert src.count(old) == count
        new = sep.join((f'bool3 nxDark = {small(sample)};',
                        f'{dst} = {base} * {sample};',
                        f'nxDark = or({small(color)}, or(nxDark, {small(dst)}));',
                        f'{intermediate} = {dst} * {color};',
                        f'{color} = select(or({small(shadow)}, or(nxDark, {small(intermediate)})), '
                        f'(float3)0.0, {intermediate} * {shadow})'))
        return src.replace(old, new)

    if ps == 0xf7bec68d4b861b81:
        check_input('r7', True, 'r1.xyz = mulz(r1.xyz, r7.xyz);')
        return layers('r1.xyz', 'r1.xyz', 'r7.xyz', 'r4.xyz', 'r4.xyz', 'r4.www')
    if ps == 0x855d739ccff31104:
        check_input('r5', True, 'r5.yzw = mulz(r6.yzw, r5.yzw);')
        return layers('r5.yzw', 'r6.yzw', 'r5.yzw', 'r0.xyz', 'r2.xyz', 'nxShadow.xxx')
    if ps == 0x6a0b41f22f54ebfd:
        # In the default mode both blend bits are off. The first RGB
        # has already been doubled, so only the second texture is bounded.
        assert SHADOW_PIXELS[ps][0] == 0x603
        start = src.index('\tif ((0u) != 0)', src.index('r0.xyzw = tfetch2D(TextureSampler2_'))
        stop = src.index('\tps = r2.w > 0.0;', start)
        assert source_key(src[start:stop]) == 0x97463bed08c810c9
        src = (src[:start] + '\tr5.xzw = r5.xzw + r5.xzw;\n\tr5.xzw = mulz(r5.xzw, r0.zyx);\n' + src[stop:])
        check_input('r0', True, 'r5.xzw = mulz(r5.xzw, r0.zyx);')
        src = src.replace('r5.xzw = mulz(r5.xzw, r0.zyx);',
                          f'bool3 nxDark = {small("r0.zyx")};\n\tr5.xzw = r5.xzw * r0.zyx;')
        old = 'mulz(r5.yxzw, r3.wxyz)'
        assert src.count(old) == 1
        return src.replace(old, 'float4(mulz(r5.y, r3.w), ' + masked('r5.xzw', 'r3.xyz') + ')')
    if ps == 0x981c9e8b0411260c:
        first = 'vectorResult.xyz = mulz(r0.xzw, r2.xyz);'
        check_input('r0', False, first)
        src = src.replace(first, f'bool3 nxDark = {small("r0.xzw")};\n\tvectorResult.xyz = r0.xzw * r2.xyz;')
        assert src.count('mulz(r0.xyz, r2.xxx)') == 1
        return src.replace('mulz(r0.xyz, r2.xxx)', masked('r0.xyz', 'r2.xxx'))
    # Both receivers sample the base texture from slot zero, then
    # use the same RGB register only in the following shadow multiply.
    assert ps in (INSTANCE_PIXEL, 0x6b73ef334f5b4ae3)
    first = 'vectorResult.xyzw = mulz(r5.yxzw, r3.wxyz);'
    check_input('r5', False, first)
    if ps == 0x6b73ef334f5b4ae3:
        # A bounded texel cannot promote a subnormal factor. The next
        # mulz tests this product again. Keep the texture mask here so
        # that it does not stay live across the second color layer.
        assert src.count('mulz(r5.yzw, r3.xxx)') == 1
        return src.replace(first,
            f'vectorResult.xyzw = select(or({small("r5.yxzw")}, '
            f'bool4({small("r3.w")}, false, false, false)), (float4)0.0, r5.yxzw * r3.wxyz);')
    src = src.replace(first, f'bool3 nxDark = {small("r5.xzw")};\n\t'
                             'vectorResult.xyzw = float4(mulz(r5.y, r3.w), r5.xzw * r3.xyz);')
    assert src.count('mulz(r5.yzw, r3.xxx)') == 1
    return src.replace('mulz(r5.yzw, r3.xxx)', masked('r5.yzw', 'r3.xxx'))


def early_opaque(src, *, no_clip=False):
    # Only for verified opaque programs with no effective severance
    # test and a pipeline with no alpha test or sample mask.
    # The remaining texture clip is folded off by material_pixel. Remove
    # the dead spec-constant branch before requesting early fragment tests.
    prefix, body = src.split('void main(')
    if no_clip:
        assert 'clip(' not in body
    else:
        assert body.count('clip(') == 1 and re.search(
            r'if \(\(0u\) != 0\)\s*\{[^{}]*?clip\([^{}]*?\);\s*\}', body)
    gate = (r'\[branch\] if \(g_SpecConstants\(\) & SPEC_CONSTANT_ALPHA_TEST\)\s*'
            r'\{\s*if \(!alphaTestPasses\(oC0.w\)\) discard;\s*\}')
    body, changes = re.subn(gate, '', body)
    assert changes == 1 and 'discard' not in body and 'SV_Depth' not in body
    return prefix + '[earlydepthstencil]\nvoid main(' + body


def shared_detail(src, name):
    # One opaque draw, the same descriptor pair, no UV scroll and a
    # complete vertex proof. Reuse only RGB. Lighting, detail modulation,
    # alpha, and any live variance shadow sample stay in the original order.
    source = SHARED_DETAIL[name]
    if name.endswith('_material_ps'):
        profile, = (m for m in MATERIAL_PIXELS if m[1] == int(source[:16], 16))
        src = early_opaque(material_pixel(src, profile), no_clip=True)
    else:
        src = unorm_source(src, source)
    decl, body = src.split('void main(')
    for i, sampler in ((0, 'TextureSampler'), (2, 'TextureSampler3')):
        for kind, binding, offset in (('Texture2D', f'nxTexture{i}', i*4), ('Sampler', f'nxSampler{i}', 512+i*4)):
            if 'cbuffer Registers {' not in decl:
                binding = f'vk::RawBufferLoad<uint>(g_PushConstants.SharedConstants + {offset})'
            assert decl.count(f'#define {sampler}_{kind}DescriptorIndex {binding}\n') == 1
    assert 'float4 r0 = iTexCoord0;' in body and 'float4 r1 = iTexCoord1;' in body
    base = ('tfetch2D(TextureSampler_Texture2DDescriptorIndex, TextureSampler_SamplerDescriptorIndex, '
            'r0.xy, float2(0, 0)).xyzw;')
    spec = ('tfetch2D(TextureSampler3_Texture2DDescriptorIndex, TextureSampler3_SamplerDescriptorIndex, '
            'r1.xy, float2(0, 0)).xyz;')
    if source == CITY_DETAIL:
        old = 'r6.xyz = ' + spec + '\n\tr0.xyzw = ' + base
        new = 'r0.xyzw = ' + base + '\n\tr6.xyz = r0.xyz;'
    else:
        detail = ('r7.xyz = tfetch2D(TextureSampler2_Texture2DDescriptorIndex, '
                  'TextureSampler2_SamplerDescriptorIndex, r0.zw, float2(0, 0)).xyz;')
        old = 'r6.xyzw = ' + base + '\n\t' + detail + '\n\tr0.xyz = ' + spec
        new = old.replace(spec, 'r6.xyz;')
    assert body.count(old) == 1
    if name.startswith('uv_'):
        # Equal coordinates alone do not prove equal texture samples.
        new = old.replace(spec, spec.replace('r1.xy', 'r0.xy'))
    setup = body.split('CubeMapData cubeMapData = (CubeMapData)0;')[1].split(old)[0]
    assert not re.search(r'\br[01](?:\.\w+)?\s*=', setup)
    if name.endswith('_material_ps'):
        # In this material r4.w is exactly one. Keep the last mulz
        # threshold on nxLit. The checked [0,1] detail in slot 1
        # cannot make a tiny r1 normal, even at the largest subnormal.
        assert body.count('r0.w = 0.0;\n\tp0 = r0.w != 0.0;') == 1
        assert body.count('ps = max(c255.x, c255.x);\n\t\tr4.w = ps;') == 1
        assert 'float4 c255 = asfloat(uint4(0x3F800000,' in body
        for kind, value, offset in (('Texture2D', 'nxTexture1', 4), ('Sampler', 'nxSampler1', 516)):
            if 'cbuffer Registers {' not in decl:
                value = f'vk::RawBufferLoad<uint>(g_PushConstants.SharedConstants + {offset})'
            assert decl.count(f'#define TextureSampler2_{kind}DescriptorIndex {value}\n') == 1
        old_rgb = ('r1.xyz = mulz(r1.xyz, r7.xyz);\n\t'
                   'r4.xyz = mulz(r1.xyz, r4.xyz);\n\t'
                   'r4.xyz = mulz(r4.xyz, r4.www) + r0.xyz;')
        assert body.count(old_rgb) == 1
        rgb = ['precise float3 nxRaw = r1.xyz * r7.xyz;', 'precise float3 nxLit = nxRaw * r4.xyz;']
        for x in 'xyz':
            tests = ','.join(f'abs({v}.{x}) < asfloat(0x00800000)' for v in ('r7', 'r4', 'nxRaw', 'nxLit'))
            rgb.append(f'r4.{x} = select(any(bool4({tests})), 0.0, nxLit.{x}) + r0.{x};')
        body = body.replace(old_rgb, '\n\t'.join(rgb))
    return decl + 'void main(' + body.replace(old, new)


# The first sample is doubled and then multiplied by the second.
# Verify both bindings and the TU3 code up to the first product,
# including alpha, cutout and the optional specular sample reuse.
DETAIL_PRODUCTS = {
    'ea0d6bca49ac35f4_ps': 0x7301f820d0f056b4,
    'eebd67da77be6625_ps': 0xc0b168e730620eab,
    'f4ed35005ad35885_ps': 0xa87cb0eeec606007,
    'shared_detail_ps': 0xd1a80c2204f78a77,
    'shared_material_ps': 0xa1dfc834ad5e5dcc,
    'uv_detail_ps': 0x3e2d8aabe45eccf1,
    'uv_material_ps': 0x69f1464e0a04b548,
}


# Shadow receivers with base and detail textures. Verify the entire
# specialized TU3 body and the number of separately rounded FMULs.
LAYERED_RGB = {
    DETAIL_SHADOW: (0xc2d646e9a7e52be1, 20),
    '855d739ccff31104_ps': (0x12fe584cc3e3dddb, 28),
    '6a0b41f22f54ebfd_ps': (0xb4556c307656bef4, 19),
    'shared_shadow_ps': (0xbb679c38f593942c, 20),
    'uv_shadow_ps': (0x744f477032e5c4c0, 20),
}


def layered_rgb(shader, name):
    # Both UNORM inputs are finite. A tiny detail factor is flushed by
    # FMUL.FTZ, so the existing product test already covers it. The
    # resulting [0,2] value also makes a tiny light factor redundant when
    # a second product test follows. A non-finite light or shadow can
    # still meet a zero product. Keep both product tests and the last
    # factor test to preserve Xenos mulz, including positive zero.
    if name == '6a0b41f22f54ebfd_ps':
        first = 'bool3 nxDark = abs(r0.zyx) < asfloat(0x00800000);'
        old = 'or(abs(r3.xyz) < asfloat(0x00800000), nxDark)'
        assert shader.count(first) == shader.count(old) == 1
        return shader.replace(first, '').replace(old, 'abs(r3.xyz) < asfloat(0x00800000)')
    sample, product, color, count = (('r5.yzw', 'r5.yzw', 'r2.xyz', 2) if name.startswith('855d') else
                                      ('r7.xyz', 'r1.xyz', 'r4.xyz', 1))
    first = f'bool3 nxDark = abs({sample}) < asfloat(0x00800000);'
    mask = (f'nxDark = or(abs({color}) < asfloat(0x00800000), '
            f'or(nxDark, abs({product}) < asfloat(0x00800000)));')
    assert shader.count(first) == shader.count(mask) == count
    return shader.replace(first, '').replace(mask, f'bool3 nxDark = abs({product}) < asfloat(0x00800000);')


def unorm_pixel(src, name):
    shader = unorm_source(src, name)
    if (name not in DETAIL_PRODUCTS and name not in LAYERED_RGB) or 'cbuffer Registers {' not in shader:
        return shader
    # The draw worker checks both slots on every draw. The doubled
    # UNORM base is finite. Maxwell FMUL.FTZ therefore maps a tiny
    # detail input to zero, caught by the existing product check.
    # Keep that check even for an infinite light, and keep the light
    # check and the final material threshold. Portable SPIR-V does
    # not have this FTZ guarantee.
    for index, sampler in enumerate(('TextureSampler', 'TextureSampler2')):
        for kind, value in (('Texture2D', 'nxTexture'), ('Sampler', 'nxSampler')):
            assert shader.count(f'#define {sampler}_{kind}DescriptorIndex {value}{index}\n') == 1
    code = shader.split('CubeMapData cubeMapData = (CubeMapData)0;')[1]
    if name in LAYERED_RGB:
        assert source_key(code) == LAYERED_RGB[name][0]
        return layered_rgb(shader, name)
    assert source_key(code.split('precise float', 1)[0]) == DETAIL_PRODUCTS[name]
    if name in (UNORM_INPUTS[1], CUTOUT_DETAIL):
        detail = 'r0' if name == CUTOUT_DETAIL else 'r1'
        separator = ', '
    else:
        detail = 'r7' if name.endswith('_material_ps') else 'r3'
        separator = ','
    size = 4 if detail == 'r7' else 3
    for x in 'xyz':
        old = f'any(bool{size}(abs({detail}.{x}) < asfloat(0x00800000){separator}'
        assert shader.count(old) == 1
        shader = shader.replace(old, f'any(bool{size - 1}(')
    return shader


def strip_specular(src):
    # The draw checks the live shadow, clip and detail bits and verifies
    # the bound images and samplers in slots 0..2. The specular and VSM
    # samples remain unrestricted. Keep both masks on the light vectors.
    prefix, body = scene_pixel(src).split('void main(')
    assert sha256(body.encode()).hexdigest()[:16] == '5a47b1b131ca28e7'
    for slot, tex in ((0, 'TextureSampler'), (1, 'TextureSampler2'), (2, 'NormalSampler'),
                      (3, 'SpecMapSampler'), (14, 'ShadowMapSamp')):
        for kind, label, base, pack in (('Texture2D', 'nxTexture', 0, 0), ('Sampler', 'nxSampler', 512, 16)):
            name = f'{tex}_{kind}DescriptorIndex'
            raw = f'vk::RawBufferLoad<uint>(g_PushConstants.SharedConstants + {base + 4 * slot})'
            value = f'{label}{slot}' if 'cbuffer Registers {' in prefix else raw
            assert prefix.count(f'#define {name} {value}\n') == 1
            reg = f'c{pack + slot // 4}.{"xyzw"[slot % 4]}'
            assert prefix.count(f'uint {name} : packoffset({reg});') == 1

    # The four-lane dot has the previous ZXY prefix and a final w * 1.
    # Preserve its final zero mask, association and ordered comparisons.
    assert 'r10.xyzw = select(c255.xxxy == 0.0, -r4.zxyy, c255.yyyy);' in body
    assert 'r5.w = dotz(-r4.zxy, r5.zxy);' in body
    body = body.replace('dotz(r5.zxyw, r10.xyzw)', 'r5.w + mulz(r5.w, 1.0)')
    body = body.replace('mulz(r0.z, r1.x)', '(r0.z * r1.x)')  # 0/1 predicates

    # Each component of 2 * UNORM - 1 is zero or at least 2^-24 in
    # magnitude. Adding the smallest normal leaves every nonzero squared
    # length unchanged and gives a finite scale for the zero vector.
    body = body.replace('ps = clamp(rsqrt(abs(r0.x)), FLT_MIN, FLT_MAX);',
                        'ps = rsqrt(r0.x + asfloat(0x00800000));')
    body = body.replace('r5.xyz = mulz(r9.xyz, r0.xxx);',
                        'precise float3 nxUnit = r9.xyz * r0.xxx;\n\tr5.xyz = nxUnit;')
    for flag in (1, 2, 512, 1024):
        key = f'g_Booleans(4) & {flag}u'
        assert body.count(key) == 1 + (flag == 1024)
        body = body.replace(key, f'{1 & flag}u')
    if 'cbuffer Registers {' in prefix:
        # Both factors are finite. The device backend checks FMUL.FTZ.
        body = body.replace('r8.xzw = mulz(r8.xzw, r0.zyx);', 'r8.xzw = r8.xzw * r0.zyx;')
    return early_opaque(prefix + 'void main(' + body)


def unorm_source(src, name):
    # A UNORM sample t in [0,1] cannot turn a tiny operand into a
    # normal product. Keep the check on t itself (the other input can
    # be Inf), then test the product before the next Xenos multiply.
    # Both selects still produce +0 for either sign of a tiny input.
    assert name in UNORM_INPUTS
    if name == STRIP_SPEC:
        return strip_specular(src)
    if name in SHARED_DETAIL:
        return shared_detail(src, name)
    if name in UNORM_JOINTS:
        return early_opaque(unorm_joint(src, int(name[:16], 16)))
    if name in UNORM_NORMALS or name in UNORM_INTACT:
        code = unorm_normal(src, int(name[:16], 16), name in UNORM_INTACT)
        return early_opaque(code) if name in UNORM_INTACT else code
    if name == CITY_DETAIL:
        # TU3 multiplies the doubled base by detail, then by lighting.
        # With a unit-range detail sample a tiny base cannot become
        # normal. Keep the masks for the detail, product and light,
        # including the cases involving infinity or NaN.
        for kind, binding, offset in (('Texture2D', 'nxTexture1', 4), ('Sampler', 'nxSampler1', 516)):
            if 'cbuffer Registers {' not in src:
                binding = f'vk::RawBufferLoad<uint>(g_PushConstants.SharedConstants + {offset})'
            assert f'#define TextureSampler2_{kind}DescriptorIndex {binding}\n' in src
        assert src.count('r3.xyz = tfetch2D(TextureSampler2_Texture2DDescriptorIndex, '
                         'TextureSampler2_SamplerDescriptorIndex, r0.zw, float2(0, 0)).xyz;') == 1
        old = 'r1.xyz = mulz(r1.xyz, r3.xyz);\n\tr4.xyz = mulz(r1.xyz, r4.xyz) + r0.xyz;'
        assert src.count(old) == 1
        rgb = ['precise float3 nxRaw = r1.xyz * r3.xyz;', 'precise float3 nxLit = nxRaw * r4.xyz;']
        for x in 'xyz':
            tests = ','.join(f'abs({v}.{x}) < asfloat(0x00800000)' for v in ('r3', 'r4', 'nxRaw'))
            rgb.append(f'r4.{x} = select(any(bool3({tests})), 0.0, nxLit.{x}) + r0.{x};')
        return early_opaque(src.replace(old, '\n\t'.join(rgb)), no_clip=True)
    if name == CUTOUT_DETAIL:
        return detail_product(src, cutout=True)
    if name in UNORM_INPUTS[2:]:
        ps = int(name[:16], 16)
        assert ps in UNORM_SHADOWS
        return early_opaque(unorm_shadow(src, ps), no_clip=ps in (0x855d739ccff31104, 0xf7bec68d4b861b81))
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
    assert name == UNORM_INPUTS[1]
    return detail_product(src, cutout=False)


def detail_product(src, *, cutout):
    # Both programs sample the detail at zw from slot 1. The cutout
    # program must test alpha before issuing its second texture read.
    for kind, binding, offset in (('Texture2D', 'nxTexture1', 4), ('Sampler', 'nxSampler1', 516)):
        if 'cbuffer Registers {' not in src:
            binding = f'vk::RawBufferLoad<uint>(g_PushConstants.SharedConstants + {offset})'
        assert src.count(f'#define TextureSampler2_{kind}DescriptorIndex {binding}\n') == 1
    base, detail = ('r1', 'r0') if cutout else ('r0', 'r1')
    sample = (f'{detail}.xyz = tfetch2D(TextureSampler2_Texture2DDescriptorIndex, '
              'TextureSampler2_SamplerDescriptorIndex, r0.zw, float2(0, 0)).xyz;')
    old = f'r0.xyz = mulz({base}.xyz, {detail}.xyz);\n\tr2.xyz = mulz(r0.xyz, r2.xyz);'
    assert src.count(sample) == src.count(old) == 1
    assert src.count(f'oC0.w = mulz({base}.w, r2.w);') == 1
    if cutout:
        clip = 'clip(any(c255.x > r4.x) ? -1 : 1);'
        check = ('ps = -AlphaRef.x - -r1.w;\n\tr1.xyz = vectorResult.xyz;\n\t'
                 'r4.x = ps;\n\t' + clip + '\n\t' + sample)
        assert src.count(check) == 1
        # Keep the ordered comparison on the rounded difference, even for
        # NaN. Skip conversion to an integer sign and back to a float.
        src = src.replace(clip, 'if (c255.x > r4.x) discard;')
    # A masked intermediate is +0, which also masks the second
    # product. Carry the detail test to that select. Test the raw
    # product too, since the first texture can contain Inf or NaN.
    # Keep the three ordered comparisons separate, and finish one
    # component at a time to keep the live ranges short.
    rgb = []
    for x in 'xyz':
        checks = ', '.join(f'abs({v}) < asfloat(0x00800000)' for v in (f'{detail}.{x}', f'nxMix{x}', f'r2.{x}'))
        rgb.extend((
            f'precise float nxMix{x} = {base}.{x} * {detail}.{x};',
            f'precise float nxLit{x} = nxMix{x} * r2.{x};',
            f'r2.{x} = select(any(bool3({checks})), 0.0, nxLit{x});',
        ))
    return src.replace(old, '\n\t'.join(rgb))


def unorm_table(lines, symbols):
    assert len(symbols) == len(UNORM_INPUTS) == 24
    lines.append(f'static_assert(ng2::nx::MaterialPixel::unormCount == {len(symbols)});')
    for i, name in enumerate(UNORM_INPUTS):
        if name == STRIP_SPEC:
            lines.append(f'static_assert(ng2::nx::MaterialPixel::stripSpec == {i});')
            continue
        if name in SHARED_DETAIL:
            ps = int(SHARED_DETAIL[name][:16], 16)
            material = str(name.endswith('_material_ps')).lower()
            sample = str(name.startswith('shared_')).lower()
            lines.append(f'static_assert(ng2::nx::MaterialPixel::sharedDetail({ps:#x}ULL, {material}, {sample}) == {i});')
            continue
        if name in UNORM_INTACT:
            ps = int(name[:16], 16)
            lines.append(f'static_assert(ng2::nx::MaterialPixel::intactNormal({JOINT_SHADOW[ps]:#x}ULL, {ps:#x}ULL) == {i});')
            continue
        slot = 1 if name in (CITY_DETAIL, CUTOUT_DETAIL) else (0, 1, 1, 1, 1, 0, 0, 0, 1, 0, 0, 0, 0)[i]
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
    source = UNORM_SOURCES.get(name, name)
    src = (OUT/'hlsl'/(source + '.hlsl')).read_text()
    assert path.with_suffix('.hlsl').read_text() == unorm_pixel(lower_game(src, 'ps'), name)
    if name == STRIP_SPEC:
        check_fmul_ftz(raw[16+size:], name, separate=True)
        assert 'layout(early_fragment_tests) in;' in text
        assert not any(v in text for v in ('discard;', 'imageStore(', 'gl_FragDepth', 'atomic', 'gl_SampleMask'))
        original = (OUT/'nx'/(source + '.glsl')).read_text()
        assert original.count('texture(') == text.count('texture(') == 5
        for i in (0, 1, 2, 3, 14):
            binding = f'texture(SPIRV_Cross_CombinednxTexture{i}nxSampler{i},'
            assert text.count(binding) == original.count(binding) == 1
        previous = game_cost((OUT/'nx'/(source + '.dksh')).read_bytes())
        assert all(a <= b for a, b in zip(game_cost(raw[16+size:]), previous))
        return
    if name in LAYERED_RGB:
        assert check_fmul_ftz(raw[16+size:], name, separate=True) == LAYERED_RGB[name][1]
    if name in DETAIL_PRODUCTS:
        check_fmul_ftz(raw[16+size:], name, separate=True)
    if name in SHARED_DETAIL:
        ref = ('material_' if name.endswith('_material_ps') else 'unorm_') + source
        original = (OUT/'nx'/(ref + '.glsl')).read_text()
        assert 'layout(early_fragment_tests) in;' in text
        assert not any(k in text for k in ('discard;', 'gl_FragDepth', 'imageStore(', 'atomic', 'gl_SampleMask'))
        same = name.startswith('shared_')
        assert text.count('texture(') + int(same) == original.count('texture(')
        assert 'in_var_TEXCOORD1' not in text
        if same:
            assert 'nxTexture2nxSampler2' not in text
        else:
            assert 'nxTexture2nxSampler2, in_var_TEXCOORD0.xy' in text
        assert 'nxTexture0nxSampler0, in_var_TEXCOORD0.xy' in text
        assert 'nxTexture1nxSampler1, in_var_TEXCOORD0.zw' in text
        if name.endswith('_shadow_ps'):
            assert 'nxTexture14nxSampler14, in_var_TEXCOORD7.xy' in text
        previous = game_cost((OUT/'nx'/(ref+'.dksh')).read_bytes())
        assert all(a <= b for a, b in zip(game_cost(raw[16+size:]), previous))
        return
    if name in UNORM_JOINTS or name in UNORM_INTACT or int(name[:16], 16) in UNORM_SHADOWS:
        assert 'layout(early_fragment_tests) in;' in text
        assert not any(v in text for v in ('discard;', 'imageStore(', 'gl_FragDepth', 'atomic', 'gl_SampleMask'))
    if name in UNORM_JOINTS:
        ps = int(name[:16], 16)
        program, = (m for m in GEOMETRY_PIXELS if m[1] == ps)
        check_material_layout(program, text, (OUT/'nx'/(name+'.glsl')).read_text(), opaque=True)
        assert 'Registers;' not in text and 'TEXCOORD6' not in text
        assert 'nxTexture0nxSampler0' in text
        base = (OUT/'nx'/('material_'+name+'.glsl')).read_text()
        def inputs(code):
            return {line for line in code.splitlines() if line.startswith('layout(location = ') and ' in ' in line}
        assert inputs(text) == inputs(base) - {'layout(location = 6) in vec4 in_var_TEXCOORD6;'}
        return
    if source in UNORM_NORMALS:
        products = 75 if source.startswith('5e3a') else 54
        assert check_fmul_ftz(raw[16+size:], name, separate=True) == products
        program, = (m for m in GEOMETRY_PIXELS if m[1] == int(name[:16], 16))
        check_material_layout(program, text, (OUT/'nx'/(source+'.glsl')).read_text(), opaque=name in UNORM_INTACT)
        assert 'nxTexture2nxSampler2' in text
        if name in UNORM_INTACT:
            assert 'TEXCOORD6' not in text and 'regs[30]' not in text
            assert 'discard;' not in text
        else:
            check_shared_reads(text, source, fetch=False)
        return
    if name == CITY_DETAIL:
        base = (OUT/'nx'/(name+'.glsl')).read_text()
        assert 'layout(early_fragment_tests) in;' in text
        assert not any(f in text for f in ('discard;', 'imageStore(', 'gl_FragDepth', 'atomic', 'gl_SampleMask'))
        assert text.count('texture(') == 3
        for slot in range(3):
            assert f'nxTexture{slot}nxSampler{slot},' in text
        def interface(t):
            return {line for line in t.splitlines() if line.startswith('layout(location = ')}
        assert interface(text) == interface(base)
        return
    if name == CUTOUT_DETAIL:
        old = OUT/'nx'/name
        base = old.with_suffix('.glsl').read_text()
        def interface(t):
            return [line for line in t.splitlines() if line.startswith(('layout(', '// banjo-dk'))]
        assert interface(text) == interface(base)
        assert 'early_fragment_tests' not in text and 'gl_FragDepth' not in text
        assert text.count('discard;') == base.count('discard;') == 2
        assert text.count('texture(') == 2
        assert text.index('nxTexture0nxSampler0, in_var_TEXCOORD0.xy') < text.index('discard;')
        assert text.index('discard;') < text.index('nxTexture1nxSampler1, in_var_TEXCOORD0.zw')
        assert '0.0 > ((-Registers.regs[9].x) - (-' in text
        assert all(a <= b for a, b in zip(game_cost(raw[16+size:]), game_cost(old.with_suffix('.dksh').read_bytes())))
        return
    if slot >= 2:
        ps = int(name[:16], 16)
        assert ps in UNORM_SHADOWS
        check_shadow_layout(ps, text, (OUT/'nx'/(name+'.glsl')).read_text(), opaque=True)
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
        assert text.count('min(_135, _86)') == 1 and 'isnan(' not in text
        assert text.count('if (_121 > _103)') == 1
        assert text.count('vec4(uintBitsToFloat(Shared.sc[42].x))') == 1
        check_tone_bloom(raw[16+size:])
        check_inputs(text, path.name)


def material_name(program):
    prefix = "material1024" if program in LARGE_FILTERS else "material"
    if program == FOCUS_MIRROR:
        prefix = 'material_mirror'
    return f"{prefix}_{program[1]:016x}_ps"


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


def focus_pixel(src, *, mirror=False):
    # Select the side of the focal plane before scaling. With a positive
    # limit and a positive slope, the interval in focus always clamps to
    # zero. Keep the two multiplications separate and in the guest order.
    for param, row in ((1, 30), (2, 29), (4, 27)):
        value = (f"regs[{row}]" if "cbuffer Registers {" in src else
                 f"vk::RawBufferLoad<float4>(g_PushConstants.PixelShaderConstants + {row*16}, 0x10)")
        assert src.count(f"#define DOFParam{param} {value}\n") == 1
    assert src.count('float4 c255 = asfloat(uint4(0x0, 0x3F800000, 0x0, 0x0));') == 1
    main = src.split('void main(', 1)[1]
    assert main.count('tfetch2D(') == 3 and main.count('r2.xyzw = tfetch2D') == 1
    start = src.index('r2.xyzw = tfetch2D')
    end = src.index('[branch] if (g_SpecConstants() & SPEC_CONSTANT_ALPHA_TEST)', start)
    assert source_key(src[start:end]) == 0xf963d8fb21a1720d
    # 1-depth is zero, at least 2^-24 in magnitude, or non-finite.
    # The checked centers are >=2^-16, so a nonzero finite difference
    # is >=2^-40. Even both minimum scales leave a normal result.
    # Even the largest accepted scale times a subnormal reciprocal
    # is below 2^-106. It cannot change the near test or the rounded
    # subtraction from a positive center of at least 2^-16.
    if mirror:
        # MirrorFocus requires two unblended RGBA8 targets without alpha
        # testing. A positive weight is normal and at most one. A tiny
        # delta stays tiny. It cannot move a sharp value of magnitude
        # >= 2^-100 by half an ulp, and below that both round to UNORM 0.
        # Retain the +0 arm even for nonfinite texels when the weight is zero.
        color = """precise float nxWeight = select(nxAmount < nxLimit, nxAmount, nxLimit);
    precise float4 nxDelta = r2.xyzw + -r1.xyzw;
    oC0.xyzw = select(nxSpan > 0.0, nxDelta * nxWeight.xxxx, (float4)0.0) + r1.xyzw;
    nxMirror = oC0;
    """
    else:
        color = """precise float nxWeight = select(nxSpan > 0.0, min(nxAmount, nxLimit), 0.0);
    oC0.xyzw = mulz(r2.xyzw + -r1.xyzw, nxWeight.xxxx) + r1.xyzw;
    """
    return src[:src.index('ps = c255.y - r0.x;', start)] + """precise float nxDepth = c255.y - r0.x;
    precise float nxDen = -nxDepth * DOFParam4.y + DOFParam2.w;
    precise float nxInv = clamp(rcp(nxDen), FLT_MIN, FLT_MAX);
    precise float nxEye = DOFParam4.x * nxInv;
    bool nxNear = DOFParam1.y > nxEye;
    precise float nxSpan = select(nxNear, DOFParam1.y - nxEye, -DOFParam1.z - -nxEye);
    precise float nxLimit = select(nxNear, DOFParam2.x, DOFParam2.y);
    precise float nxScale = select(nxNear, DOFParam4.z, DOFParam4.w);
    precise float nxAmount = (nxSpan * nxLimit) * nxScale;
    """ + color + src[end:]


def material_pixel(src, program, *, joint=False):
    assert program in MATERIAL_PIXELS
    if program == FOCUS_PIXEL:
        return focus_pixel(src)
    if program == FOCUS_MIRROR:
        text = focus_pixel(src, mirror=True)
        decl = 'out float4 oC0 : SV_Target0)'
        assert text.count(decl) == text.count('nxMirror = oC0;') == 1 and 'SV_Target1' not in text
        return text.replace(decl, decl[:-1] + ', out float4 nxMirror : SV_Target1)')
    if program in LARGE_FILTERS:
        standard = (program[0], program[1], program[2].removesuffix('_1024'))
        text = material_pixel(src, standard)
        old = "texCoord + offset * (1.0 / 512.0));"
        assert text.count(old) == 1
        return text.replace(old, "texCoord + offset * (1.0 / 1024.0));")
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
            if program[2] == "horizontal":
                # DirectShadowDepth substitutes a depth view. Only the
                # red channel is common to the two views.
                assert len(re.findall(r'tfetch2D\([^\n]+?\)\)\.x;', main)) == 5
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
    if program in GEOMETRY_PIXELS + STRIP_PIXELS:
        src = scene_math(src)
        ps = program[1]
        if ps in ZERO_DETAIL_ALPHA and not joint:
            assert program[0] == ZERO_DETAIL_ALPHA[ps]
            src = paired_detail_alpha(src, ps)
        if ps in BUMP_SHADOW:
            prefix, body = src.split('void main(')
            assert sha256(body.encode()).hexdigest()[:16] == BUMP_MATERIAL[ps], f'changed TU3 reflection {ps:x}'
            return prefix + 'void main(' + reflection_dot(body, ps)
    return src


def check_material_layout(program, text, base, *, opaque=False):
    layout, = [v for v in base.splitlines() if v.startswith("// banjo-dk ")]
    if program[2] in ("horizontal", "vertical") or program in LARGE_FILTERS:
        # The second sampler was used only for textureSize at the same slot.
        assert "texb=0:0:512,1:0:512 vin=" in layout
        layout = layout.replace("0:0:512,1:0:512", "0:0:512")
        assert "textureSize(" not in text
    if program == FOCUS_MIRROR:
        assert 'layout(location = 1) out vec4 out_var_SV_Target1;' in text
        assert text.count('texture(') == 3
        stores = re.findall(r'out_var_SV_Target([01]) = (_\d+);', text)
        assert [i for i, _ in stores] == ['0', '1'] and stores[0][1] == stores[1][1]
    if program[0] != POST_VS and program not in (FOCUS_PIXEL, FOCUS_MIRROR):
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
        if opaque:
            # The guarded alpha test was the last reader of Shared.
            assert 'Shared' not in text and 'binding = 2,' not in text
            layout = layout.replace('ubo=6 ', 'ubo=2 ').replace('ubo=4 ', 'ubo=0 ')
    assert [v for v in text.splitlines() if v.startswith("// banjo-dk ")] == [layout]


def material_table(lines, symbols):
    assert len(symbols) == len(MATERIAL_PIXELS)
    lines.append('#include "packaging/switch/material_pixel.h"')
    lines.append(f"static_assert(ng2::nx::MaterialPixel::count == {len(symbols)});")
    lines.append(f"static_assert(ng2::nx::MaterialPixel::mask == {MATERIAL_MASK});")
    lines.append(f"static_assert(ng2::nx::FocusPixel::vertex == {FOCUS_PIXEL[0]:#x}ULL);")
    lines.append(f"static_assert(ng2::nx::FocusPixel::pixel == {FOCUS_PIXEL[1]:#x}ULL);")
    lines.append(f"static_assert(ng2::nx::MaterialPixel::mirror == {MATERIAL_PIXELS.index(FOCUS_MIRROR)});")
    lines.append("extern const ng2::nx::MaterialPixel g_ng2Materials[] = {")
    for program, (symbol, size) in zip(MATERIAL_PIXELS, symbols):
        vs, ps, _ = program
        mesh = str(program in GEOMETRY_PIXELS).lower()
        large = str(program in LARGE_FILTERS).lower()
        lines.append(f"  {{{vs:#x}ULL, {ps:#x}ULL, {symbol}, {size}, {mesh}, {large}}},")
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
MESH_ACCUMULATOR = {
    0x18161e8508c7fb4d: 'r8.xyz', 0x628d7474badf8c87: 'r3.xyz',
    0x776907c0bbff3a2c: 'r8.xyz', 0x9373e6b1b65c15fb: 'r4.xyz',
}


def group_mesh_lights(src, vs):
    # The directional and point lights add to the same register.
    # Keep each such addition in its own block to preserve COLOR0's
    # NaN payload. Only group the calculations feeding the addition.
    if vs in MESH_ACCUMULATOR:
        return join_predicates(src, color_accumulator=MESH_ACCUMULATOR[vs])
    return src


def lighting_vertex(src, program, three=False):
    return group_mesh_lights(lighting_source(src, program, three), program[0])


def lighting_source(src, program, three, rigid=False):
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
        # The 32-byte rigid part layout uses both values of flag 8.
        # Only its FULL stream shader retains this lighting predicate.
        if rigid and bit == 256:
            return m[0]
        return f"{flags & bit}u"

    src = re.sub(r"g_Booleans\(0\) & (\d+)u", fold, src)
    # Some shaders have no test for bit 8. The shared selector still
    # checks its exact captured value before picking a variant.
    no_scroll = program[0] in MESH_UV or program[0] == 0xd03a50e8a124940e
    expected = mask & ~8 if no_scroll else mask
    assert seen == expected and not flags & ~mask
    for bit in ((1, 4096) if three else (1, 512, 1024)):
        assert f"g_Booleans(0) & {bit}u" in src
    # UV mesh specializations match the ungrouped instruction sequence.
    # Group eligible predicates only after each variant is complete.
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
# Packed color with one UV, a normal and UV, or two UVs.
# The base guard folds low fog on and high fog off. The optional dual-UV
# fog program also checks the two scroll bits and color scales.
DUAL_UV = (0x4da484d4b2ba79f4, 0xf4ed35005ad35885, 2, False)
# Extra pixel programs bound to the two-UV layout. True omits TEXCOORD7.
# Both alpha modes are checked before emitting the table.
DUAL_PIXELS = {
    0xeebd67da77be6625: True, 0x06a86598899e6b4f: True, 0x3b3d156c86b4b555: True,
    0x44530fd0f4d363fa: False, 0x6bf6d41175ab2e7b: False, 0x855d739ccff31104: False,
    0x8af454526a6e89f6: False, 0x9e0b6bb8829b71f7: False,
}
COLOR_STRIPS = ((0xe3244ed80d7d3656, 0x45fbd24ec456f394, 2, False),
                (0x1cac2faf8846cce2, 0x45fbd24ec456f394, 2, False), DUAL_UV)
COLOR_MASK = {COLOR_STRIPS[0]: 0x800002, COLOR_STRIPS[1]: 0xf8001e2, DUAL_UV: 0x800002}
GEOMETRY = LIGHT_PROGRAMS + (SKIN_DEPTH,) + STATIC_DEPTH + COLOR_STRIPS


# Slot 95 has one fixed layout per TU3 vertex program. Keep the trailing
# unused dword in the stride. All attributes carry unmodified guest bits.
SKIN_STRIDES = {
    SKIN_DEPTH[0]: 28, 0xd03a50e8a124940e: 32, 0xe70e22c9b3ad0486: 36,
    0x7d7b9634653fdb27: 44, 0xc0a01b9997dac5c8: 48,
}


STRIP_LAYOUT = (0x192d3813b5783765, 0, 0, False)
DISTORT_LAYOUT = (0x3bf9d286de828385, 0xc50a636d6a7246ea, 0, False)
LIT_STRIP_LAYOUT = (0x683d2523aedf6e8e, 0xc7f64b7edffa560e, 0x1ee2, False)


def geometry_stride(program):
    if program in (STRIP_LAYOUT, LIT_STRIP_LAYOUT, DISTORT_LAYOUT):
        return 20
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
    RIGID = 14
    VIEW_ZERO = 15
    VIEW_ZERO_FULL = 16
    VIEW_CURVE = 17
    VIEW_CURVE_FULL = 18
    UV_ZERO = 19
    UV_ZERO_FULL = 20
    UV_CURVE = 21
    UV_CURVE_FULL = 22
    PROJECTED_COLOR = 23
    PROJECTED_COLOR_FULL = 24
    MIDDLE_UV_ZERO = 25
    MIDDLE_UV_ZERO_FULL = 26
    MIDDLE_UV_CURVE = 27
    MIDDLE_UV_CURVE_FULL = 28
    MIDDLE_COLOR = 29
    MIDDLE_COLOR_FULL = 30
    GRAY_UV_ZERO = 31
    GRAY_UV_ZERO_FULL = 32
    GRAY_UV_CURVE = 33
    GRAY_UV_CURVE_FULL = 34
    NATIVE_UV_ZERO = 35
    NATIVE_UV_ZERO_FULL = 36
    NATIVE_UV_CURVE = 37
    NATIVE_UV_CURVE_FULL = 38
    PLANAR_LIGHT = 39

    @property
    def native_uv(self):
        return VertexMode.NATIVE_UV_ZERO <= self <= VertexMode.NATIVE_UV_CURVE_FULL

    @property
    def gray_ambient(self):
        return VertexMode.GRAY_UV_ZERO <= self <= VertexMode.NATIVE_UV_CURVE_FULL

    @property
    def middle_base(self):
        if self.native_uv:
            return VertexMode(self.value - VertexMode.NATIVE_UV_ZERO + VertexMode.UV_ZERO)
        if self.gray_ambient:
            return VertexMode(self.value - VertexMode.GRAY_UV_ZERO + VertexMode.UV_ZERO)
        if VertexMode.MIDDLE_UV_ZERO <= self <= VertexMode.MIDDLE_COLOR_FULL:
            return VertexMode(self.value - VertexMode.MIDDLE_UV_ZERO + VertexMode.UV_ZERO)
        return None

    def light_pair(self, three):
        base = self.middle_base
        return (not three and base is not None and base.uv_base is not None
                and base.uv_base.view_base.curve)

    @property
    def projected_base(self):
        if self in (VertexMode.PROJECTED_COLOR, VertexMode.PROJECTED_COLOR_FULL):
            return VertexMode.FOG if self.paired else VertexMode.FOG_FULL
        return None

    @property
    def uv_base(self):
        if self in (VertexMode.UV_ZERO, VertexMode.UV_ZERO_FULL, VertexMode.UV_CURVE, VertexMode.UV_CURVE_FULL):
            return VertexMode(self.value - VertexMode.UV_ZERO + VertexMode.VIEW_ZERO)
        return None

    @property
    def view_base(self):
        if self in (VertexMode.VIEW_ZERO, VertexMode.VIEW_ZERO_FULL):
            return VertexMode.FOG_ZERO if self == VertexMode.VIEW_ZERO else VertexMode.FOG_ZERO_FULL
        if self in (VertexMode.VIEW_CURVE, VertexMode.VIEW_CURVE_FULL):
            return VertexMode.CURVE if self == VertexMode.VIEW_CURVE else VertexMode.CURVE_FULL
        return None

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
        if self.middle_base is not None:
            return self.middle_base.paired
        return self in (VertexMode.PAIRED, VertexMode.DIRECTIONAL, VertexMode.FOG,
                        VertexMode.FOG_ZERO, VertexMode.FOG_ONE, VertexMode.FOG_DARK, VertexMode.CURVE,
                        VertexMode.VIEW_ZERO, VertexMode.VIEW_CURVE, VertexMode.UV_ZERO, VertexMode.UV_CURVE,
                        VertexMode.PROJECTED_COLOR)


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
               'fog_dark_', 'fog_dark_full_', 'curve_', 'curve_full_', 'rigid_',
               'view_zero_', 'view_zero_full_', 'view_curve_', 'view_curve_full_',
               'uv_zero_', 'uv_zero_full_', 'uv_curve_', 'uv_curve_full_',
               'projected_color_', 'projected_color_full_',
               'middle_uv_zero_', 'middle_uv_zero_full_', 'middle_uv_curve_', 'middle_uv_curve_full_',
               'middle_color_', 'middle_color_full_',
               'gray_uv_zero_', 'gray_uv_zero_full_', 'gray_uv_curve_', 'gray_uv_curve_full_',
               'native_uv_zero_', 'native_uv_zero_full_', 'native_uv_curve_', 'native_uv_curve_full_',
               'planar_light_')
PLANAR_SKIN = (0x7d7b9634653fdb27, 0xc0a01b9997dac5c8, 0xe70e22c9b3ad0486, 0xd03a50e8a124940e)
DIFFUSE_ONLY = (0x50fbc464c050f4dc, 0x776907c0bbff3a2c)


# Projection blocks whose only live output was TEXCOORD7. A few write
# one component of another color register, so check later uses by lane.
# The 9373 profile shares the 628d block but needs more Maxwell registers
# when it is removed. Keep its existing program.
DEAD_PROJECTIONS = {
    INSTANCE_HASH: 0x876a5d0c0ca6783f,
    DUAL_UV[0]: 0xa1dfc0da1f04c9a6,
    0x1cac2faf8846cce2: 0xcbb4a874a12269a7,
    0xe3244ed80d7d3656: 0x8907e12a84921e33,
    0x18161e8508c7fb4d: 0x0ae328e62363c9c1,
    0x50fbc464c050f4dc: 0x1786bbc5f93234d3,
    0x628d7474badf8c87: 0xa67b68b3e7ba2eb7,
    0x63dba211f09cfa2e: 0x8ee56edf6cd8efa6,
    0x736d6a13f0311afd: 0xc8cc157e5351ea4b,
    0x776907c0bbff3a2c: 0xcae69ec9efd3334c,
    0xcf9def7451f09e23: 0xb9e169f6985c30c2,
    0xd03a50e8a124940e: 0x9f4b07661f32ef8f,
    0xe70e22c9b3ad0486: 0x366f83a96742d3ac,
}


def prune_projection(body, vs):
    expected = DEAD_PROJECTIONS.get(vs)
    if expected is None:
        return body
    enabled = 'if (((g_Booleans(0) & 1u) != 0) == true)'
    disabled = enabled.replace('true', 'false')
    if body.count(enabled) != 1 or body.count(disabled) != 1:
        return body
    start = body.index(enabled)
    stop = body.find('\n\t}', body.index(disabled))
    if stop < start or source_key(body[start:stop + 3]) != expected:
        return body
    block, tail = body[start:stop + 3], body[stop + 3:]
    writes = re.findall(r'\b(r\d+)\.([xyzw]+) = ', block)
    assert writes and len(writes) == block.count(' = ')
    for reg, mask in writes:
        for use in re.finditer(rf'\b{reg}\b(?:\.([xyzw]+))?', tail):
            if set(mask).intersection(use[1] or 'xyzw'):
                return body
    return body[:start] + tail


def paired_vertex(src, vs=None):
    # Vertex outputs are write-only. Keep the initial zero assignment
    # until SPIRV-Cross has assigned locations to all the other varyings.
    decl, body = src.split('void main(')
    assert body.count('oTexCoord7') == 3 and body.count('oTexCoord7 = 0.0;') == 1
    body, n = re.subn(r'oTexCoord7\.xyzw = r[01]\.(?:xyzw|wxyz);', '', body)
    if not n:
        # The vertex-color paths retain their original MAX moves.
        body, n = re.subn(r'oTexCoord7\.xyzw = max\((r[01]\.xyzw), \1\);', '', body)
    assert n == 1
    return decl + 'void main(' + prune_projection(body, vs)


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
    if vs in (0x50fbc464c050f4dc, 0x63dba211f09cfa2e, 0x736d6a13f0311afd,
              0x776907c0bbff3a2c, 0xd7a4920fb48702d3):
        return 21, 'Identity', vs != 0xd7a4920fb48702d3
    if vs in (0x628d7474badf8c87, 0xcf9def7451f09e23):
        return 21, 'Upright', True
    assert vs in MESH_UV
    return 21, 'Dynamic', True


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
    if hemi in ('Identity', 'Upright'):
        def axis(m):
            if hemi == 'Upright' and m[3] != '1':
                # Keep both XZ products in the guest order, including
                # tiny coefficients on quarter-turn rotations.
                return (f'float4(mulz({m[1]}{m[2]}, HemisphereMat({m[3]}).xz), '
                        '0.0, 0.0).xzyw')
            components = ['0.0'] * 4
            components[int(m[3])] = f'mulz({m[1]}, 1.0)'
            return 'float4(' + ', '.join(components) + ')'
        body, n = re.subn(r'mulz\((r\d+\.([xyzw]))\2\2\2, HemisphereMat\(([012])\)\.xyzw\)', axis, body)
        assert n == 3
        if hemi == 'Upright':
            assert body.count('HemisphereMat(2).xz') == body.count('HemisphereMat(0).xz') == 1
            assert body.count('HemisphereMat(') == 2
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
def fog_ramps(distance, out, colored=False):
    # Negative near <= -1 and a positive normal c44.x put the near
    # product at or above the normal minimum. Keep both comparisons
    # ordered so NaNs take the far, opaque result. The colored form
    # keeps c46 and the same subtraction order as the Xenos program.
    far = 'FogFarCol.xyz' if colored else '(float3)0.0'
    delta = '(FogFarCol.xyz + -FogMiddleCol.xyz)' if colored else '-FogMiddleCol.xyz'
    return f"""    precise float nxD = sqrt(abs({distance}));
    [branch] if (FogNearMiddleFar.y > nxD) {{
        precise float nxX = (nxD + -FogNearMiddleFar.x) * FogNMFdist.x;
        {out}.xyz = nxX * FogMiddleCol.xyz + (float3)0.0;
        {out}.w = nxX * FogNearMiddleFar.w;
    }} else {{
        bool nxMiddle = FogNearMiddleFar.z > nxD;
        // InstanceFog::ramps bounds c44.y. The middle weight is
        // zero or normal and finite whenever nxMiddle is true.
        precise float nxY = (nxD + -FogNearMiddleFar.y) * FogNMFdist.y;
        precise float3 nxMid = nxY * {delta} + FogMiddleCol.xyz;
        precise float nxFarFog = nxY * (-FogNearMiddleFar.w + 1.0) + FogNearMiddleFar.w;
        {out}.xyz = select(nxMiddle, nxMid, {far});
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


def mesh_fog_span(body, vs):
    start = body.index('vectorResult.', body.index('\tif (((2u) != 0) == true)'))
    end = body.index('\n\t}', body.index('.yw = select(', body.index('FogNearMiddleFar'))) + 3
    assert source_key(body[start:end]) == MESH_FOG[vs][0], f'unexpected fog block {vs:016x}'
    return start, end


def check_fog_registers(decl):
    for name, i in (('FogNearMiddleFar', 43), ('FogNMFdist', 44),
                    ('FogMiddleCol', 45), ('FogFarCol', 46)):
        value = (f'regs[{i}]' if 'cbuffer Registers {' in decl else
                 f'vk::RawBufferLoad<float4>(g_PushConstants.VertexShaderConstants + {i * 16}, 0x10)')
        assert decl.count(f'#define {name} {value}\n') == 1


def mesh_fog(decl, body, vs, colored=False):
    check_fog_registers(decl)
    _, distance, out = MESH_FOG[vs]
    start, end = mesh_fog_span(body, vs)
    if colored:
        assert vs in MESH_POINTS
        assert body[start:end].count('FogFarCol.xzy, FogMiddleCol.xzy') == 2
    fog = '\n' + fog_ramps(distance, out, colored) + '\n    }'
    return body[:start] + fog + body[end:]


# Dynamic fog without the c43..46 restrictions of fog_ramps. For
# non-mesh programs identify the block from the three ordered tests
# through the final RGB mulz. The distance and opacity paths stay live.
FOG_SELECT = {
    DUAL_UV[0]: 0x361aace1f20cb78d,
    INSTANCE_HASH: 0x15dae843c618631b,
    0x1cac2faf8846cce2: 0x146eb389e90d758d,
    0xe3244ed80d7d3656: 0xe979687f872ef76f,
    0xc28f5e6d180958a2: 0x57fae99869fc0782,
    0x683d2523aedf6e8e: 0x893776f9ff438f5c,
    0x192d3813b5783765: 0x0949f5941f85f584,
}


def fog_selection(shader, vs):
    decl, body = shader.split('void main(')
    flag, = re.findall(r'(r\d+)\.xyz = FogNearMiddleFar\.xyz > ', body)
    if vs in MESH_FOG:
        start, end = mesh_fog_span(body, vs)
    else:
        start = body.index(f'{flag}.xyz = FogNearMiddleFar.xyz > ')
        weight = body.index(f' = select({flag}.xx ==', start)
        end = body.index('\n', body.index(' = mulz(', weight))
        assert source_key(body[start:end]) == FOG_SELECT[vs]
    block = body[start:end]
    # Inside the near plane the weight is +0. Xenos mulz returns +0
    # even for an infinite or NaN color difference, so the destination
    # color needs no near mask. The base color is +0 on either test.
    cx, cy = re.search(r'float4 c255 = asfloat\(uint4\((\w+), (\w+),', body).groups()
    zero = 'x' if cx == '0x0' else 'y'
    assert (cx, cy) in (('0x0', '0x3F800000'), ('0x3F800000', '0x0'))
    assert re.search(rf'select\({flag}\.xx == 0\.0, \w+\.\w+, c255\.{zero * 2}\);', block)
    for test, order in (('x', 'yxz'), ('y', 'xzy')):
        pattern = rf'select\({flag}\.{test * 3} == 0\.0, (r\d+\.{order}), c255\.{zero * 3}\)'
        block, count = re.subn(pattern, r'\1', block)
        assert count == 1
    near = f'select({flag}.xxx == 0.0,'
    assert block.count(near) == 1
    block = block.replace(near, f'select(({flag}.x == 0.0) && ({flag}.y == 0.0),')
    return decl + 'void main(' + body[:start] + block + body[end:]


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
        # The tangent basis also feeds TEXCOORD2/3/4. Share only the
        # tiny mask for its diffuse dots. Selecting before the multiply
        # changed NaN payloads in those outputs on malformed poses.
        mask_only = index == 0 and vs in (0x7d7b9634653fdb27, 0xc0a01b9997dac5c8)
        dot = r'(r\d+\.[xyzw] = )nxDot\((r\d+\.([xyzw]+)), -DirLightVec\(([0-3])\)\.([xyzw]+)\);'
        assert [m[3] for m in re.findall(dot, block)] == list('0123')
        var = f'nxLightVector{index}'

        def share(m):
            dst, src, swizzle, light, direction = m.groups()
            product = f'nxProduct{index}_{light}'
            init = ''
            if mask_only:
                assert swizzle == direction == 'xyz'
                if light == '0':
                    init = f'nxMask = abs({src}) < asfloat(0x00800000);\n\t\t'
                rhs = f'select(nxMask, (float3)0.0, {src} * -DirLightVec({light}).xyz)'
            else:
                xyz = src.split('.')[0] + '.' + swizzle[:3]
                if light == '0':
                    init = f'{var} = select(abs({xyz}) < asfloat(0x00800000), (float3)0.0, {xyz});\n\t\t'
                rhs = f'{var} * -DirLightVec({light}).{direction[:3]}'
            scale = f'precise float3 {product} = {rhs};\n\t\t'
            last = ' + 0.0' if len(swizzle) == 4 else ''
            return init + scale + dst + f'{product}.x + {product}.y + {product}.z{last};'

        local = 'bool3 nxMask = false;' if mask_only else f'precise float3 {var} = 0.0;'
        code = f'\t{local}\n' + re.sub(dot, share, block)
        body = body.replace(block, code)
    return body


# Exact TU3 light blocks with quadratic-only and full attenuation. For
# these skin and strip programs only the accumulated color stays live.
POINT_DIRECTIONS = {
    LIT_STRIP_LAYOUT[0]: (0xb61eca45afe6a705,),
    0x7d7b9634653fdb27: (0x7cca9acc873c4345, 0xac6e70d69a0c5cc1),
    0xc0a01b9997dac5c8: (0x7d76ff9d349a8128, 0xae31f8e0c3df318e),
    0xd03a50e8a124940e: (0xcdaa217c0c1bbea5, 0xef8a6ba3702c6421),
    0xe70e22c9b3ad0486: (0xe9cc8f117cc201a1, 0xba617c3f3f33d075),
}


# Static meshes use reciprocal distance after adding the TU3 epsilon.
MESH_POINTS = {
    0x50fbc464c050f4dc: (0x8eaf6e205d6b3288, 0x5eae2ddeebe83c4d),
    0x63dba211f09cfa2e: (0x21518646ce88d73d, 0xb6e5a94142b70b89),
    0xcf9def7451f09e23: (0x90ee8cb47f7b4e58, 0xc8e843010e93e03b),
    0x736d6a13f0311afd: (0x0432546f407bcca1, 0x91b6dab493b70791),
    0x18161e8508c7fb4d: (0x2a9c8030c77cb9c0, 0x02eea2ebee3b9857),
    0x628d7474badf8c87: (0x43bf6e830fbb1f4b, 0x497950fe67206403),
    0x776907c0bbff3a2c: (0x8546165af53dbe94, 0x2f7510c1dfd919fd),
    0x9373e6b1b65c15fb: (0x2f01803b53f8c25c, 0x8e0a6ef00b99604b),
    0xd7a4920fb48702d3: (0xf47f7a7fd93252a1, 0x0f9a8ee747ac8f75),
}


def mesh_points(body, vs, curve):
    assert body.count('float4 c255 = asfloat(uint4(0x0, 0x3F800000, 0x358637BD, 0x0));') == 1
    blocks = []
    for i in range(4):
        start = body.index(f'PointLightPos({i})')
        blocks.append(body[body.rindex('\n', 0, start):body.index('\n\t}', start)])
    assert source_key(''.join(blocks)) == MESH_POINTS[vs][curve]
    for block in blocks:
        lines = block.split('\n')
        inverse, flag, scale, multiply, predicate, state, direction, gate, brace = lines[8:17]
        assert 'rcp(' in inverse and 'mulz(' in multiply and 'if (p0)' in gate
        assert 'ps = c255.z +' in lines[5]
        # The ordered radius comparison excludes NaN and infinity. The
        # original distance includes a positive 1e-6 bias. A finite
        # square root is at most 2^64, so neither the reciprocal nor
        # the distance squared can be tiny. Keep the delta tests.
        inverse = inverse.replace('clamp(rcp(', 'rcp(').replace('), FLT_MIN, FLT_MAX)', ')')
        # The scratch lanes are overwritten before any subsequent
        # unguarded use. Preserve the final RGB accumulation gate.
        inside = (inverse, scale, multiply.replace('mulz(', 'nxNonzero('), direction)
        code = lines[:8] + [flag, predicate, state, gate, brace]
        code.extend('\t' + line for line in inside)
        result = '\n'.join(code + lines[17:])
        # Full attenuation keeps both coefficient tests in the same
        # multiply order. Quadratic draws have a normal X and tiny Y
        # checked in DirectionalLight::attenuation.
        if curve:
            result, n = re.subn(r'mulz\((r\d+\.[xyzw]), (PointLightAtt\(\d\)\.[xy])\)',
                                r'select(abs(\2) < asfloat(0x00800000), 0.0, \1 * \2)', result)
        else:
            result, n = re.subn(r'nxNonzero\((r\d+\.[xyzw]), (PointLightAtt\(\d\)\.x)\)', r'(\1 * \2)', result)
        assert n == (2 if curve else 1)
        assert result.count('p0 =') == 1
        if vs in MESH_UV:
            # The final color accumulation must retain its own predicate.
            # Merging it too can change the NaN payload in COLOR0.
            assert result.count('if (p0)') == 7
            # The two packed RGB results need no incoming r0.yzw.
            # Isolate them from the direction temporary on other lights.
            if vs in (0x18161e8508c7fb4d, 0x776907c0bbff3a2c):
                assert result.count('r0.yzw = mulz(r0.yyy, PointLightCol(') == 1
                assert result.count('mulz(r0.wzy, r0.xxx)') == 1
                result = result.replace('\t\tif (p0)', '\t\tprecise float3 nxPointRGB = 0.0;\n\t\tif (p0)', 1)
                result = result.replace('r0.yzw = mulz(r0.yyy, PointLightCol(', 'nxPointRGB = mulz(r0.yyy, PointLightCol(')
                result = result.replace('mulz(r0.wzy, r0.xxx)', 'mulz(nxPointRGB.zyx, r0.xxx)')
            result = result.replace('\n\t\t}\n\t\tif (p0)\n\t\t{', '', 5)
        assert result.count('if (p0)') == (2 if vs in MESH_UV else 1)
        body = body.replace(block, result)
    return body


def point_inverse(sq):
    # Only after radius > sqrt(abs(sq)). A positive finite binary32
    # squared length has an inverse length in [2^-64, 2^74.5].
    # Both signs of zero give +infinity before the original clamp.
    return f'({sq} > 0.0) ? rsqrt(abs({sq})) : FLT_MAX'


def point_directions(body, vs, curve):
    if vs not in POINT_DIRECTIONS:
        return body
    blocks = []
    for i in range(4):
        start = body.index(f'PointLightPos({i})')
        blocks.append(body[body.rindex('\n', 0, start):body.index('\n\t}', start)])
    assert source_key(''.join(blocks)) == POINT_DIRECTIONS[vs][curve]
    for block in blocks:
        # Keep the original radius > sqrt(abs(distanceSquared)) test.
        # If it passes, the squared length is finite. Its clamped rsqrt
        # is at least 2^-64, including FLT_MAX at distance zero. Only
        # the delta lanes can require the Xenos zero-factor check here.
        lines = block.split('\n')
        inverse, flag, scale, multiply, predicate, state, direction, gate, brace = lines[6:15]
        assert 'rsqrt(' in inverse and 'mulz(' in multiply and 'if (p0)' in gate
        if vs != LIT_STRIP_LAYOUT[0]:
            sq, = re.findall(r'ps = sqrt\(abs\((r\d+\.[xyzw])\)\);', lines[3])
            assert inverse.strip() == f'ps = clamp(rsqrt(abs({sq})), FLT_MIN, FLT_MAX);'
            inverse = f'\t\tps = {point_inverse(sq)};'
        # Move normalization to the first guarded block. Keep every
        # later p0 block separate to preserve the existing NaN selection.
        inside = (inverse, scale, multiply.replace('mulz(', 'nxNonzero('), direction)
        code = lines[:6] + [flag, predicate, state, gate, brace]
        code.extend('\t' + line for line in inside)
        body = body.replace(block, '\n'.join(code + lines[15:]))
    return body


BOUNDED_DIRECTION = """
precise float3 nxPointDirection(float3 delta, float3 scale) {
    precise float3 p = delta * scale;
    p.x = select(abs(delta.x) < asfloat(0x00800000), 0.0, p.x);
    return p;
}
"""

# Only in DirectionalLight::points' bounded path, inside the radius.
# a = (squared distance, sqrt(abs(squared distance))). A nonzero root
# is at least 2^-75. If the square is subnormal, the two products are
# bounded by 2^-110 and 2^-47, so their sum cannot affect the following
# addition of c >= 2^-16 in either nearest-even or round-toward-zero.
# Keep the same two multiplies and addition order. No FMA contraction.
BOUNDED_DOT = """
precise float nxPointDot(float2 a, float2 b) {
    precise float2 v = a * b;
    return v.x + v.y;
}
"""


MESH_DOT = """
precise float nxMeshDotZXY(float3 light, float3 normal) {
    precise float3 p = light * normal;
    p.y = select(abs(light.y) < asfloat(0x00800000), 0.0, p.y);
    return p.x + p.y + p.z;
}
"""


def mesh_normal(body):
    # Packed 11/11/10 normals are zero or normal, finite and <= 1 in
    # magnitude. Check both the register and its lifetime before using it.
    source = (r'(r\d+)\.xyz = \(nxDecodeNormal\((?:nxFetchSwap|memExportSwap32)\(packed0\.w, 2u\)\)\.'
              r'(xyz|zxy) \* exp2\(float\(0\)\)\);')
    fetch, = re.finditer(source, body)
    normal = fetch[1] + ('.zxy' if fetch[2] == 'xyz' else '.xyz')
    span = body[fetch.end():body.index('FogNearMiddleFar.')]
    assert 'PointLightPos(3).xyz' in span
    assert not re.search(r'\b' + fetch[1] + r'(?:\.[xyzw]*[xyz][xyzw]*)?\s*=(?!=)', span)
    return fetch[1], normal


def mesh_reflection(body, vs, reg, normal):
    # The reflection uses the packed normal again in XYZ order. The
    # scalar is d + mulz(d,1), so a tiny d stays tiny. Test it before
    # doubling. Two equal non-tiny terms cannot cancel to a tiny sum.
    xyz = reg + ('.yzx' if normal.endswith('.xyz') else '.xyz')
    pattern = (
        rf'vectorResult\.w = dotz\((r\d+)\.zxy, {re.escape(normal)}\);\n\t'
        r'ps = max\(r0\.x, r0\.x\);\n\t\1\.w = vectorResult\.w;\n\t'
        r'vectorResult\.x = \1\.w \+ mulz\(\1\.w, 1\.0\);\n\t'
        r'ps = mulz\((r\d+\.[xyzw]), ps\);\n\tr0\.x = vectorResult\.x;\n\t\2 = ps;\n\t'
        rf'\1\.xyz = mulz\(r0\.xxx, {re.escape(xyz)}\) \+ -\1\.xyz;')
    match = re.search(pattern, body)
    assert match and match[2] != 'r0.x'
    eye = match[1]
    assert eye != reg and match[2] != eye + '.w'
    # Some shaders compute the reflection before fog and some after.
    span = body[body.index('nxDecodeNormal('):match.start()]
    assert span and not re.search(r'\b' + reg + r'(?:\.[xyzw]*[xyz][xyzw]*)?\s*=(?!=)', span)
    before = match[0]
    product = (f'select(or(abs({eye}.w) < asfloat(0x00800000), {xyz} == 0.0), '
               f'(float3)0.0, ({eye}.w + {eye}.w) * {xyz})')
    after = before.replace(f'mulz(r0.xxx, {xyz})', product)
    # Packed components are zero or at least 1/1023 in magnitude. On
    # d7a4 the separate product vector would cost an extra register.
    if vs != 0xd7a4920fb48702d3:
        view = (f'precise float3 nxView = select(or(abs({eye}.zxy) < asfloat(0x00800000), '
                f'{normal} == 0.0), (float3)0.0, {eye}.zxy * {normal});\n\t'
                'vectorResult.w = nxView.x + nxView.y + nxView.z;')
        after = after.replace(before.split('\n', 1)[0], view)
    return body.replace(before, after)


def mesh_normal_products(body, vs, hemi, bounded):
    reg, normal = mesh_normal(body)
    if 'oTexCoord7.xyzw =' in body:
        # A projected mesh already checked c150.xyz on the worker.
        # The packed normal and direction are bounded, so nonzero
        # products are normal and finite. Adding +0 restores the sign
        # of a zero sum when all three products would have been -0.
        term = f'dotz({normal}, ShadowDirection.zxy)'
        assert body.count('ShadowDirection.') == 1 and body.count(term) == 1
        gate = 'if (((g_Booleans(0) & 1u) != 0) == true)\n\t{'
        assert term in body.split(gate)[1].split('\n\t}', 1)[0]
        start = body.index(term)
        span = body[body.index('nxDecodeNormal('):start]
        assert span and not re.search(r'\b' + reg + r'(?:\.[xyzw]*[xyz][xyzw]*)?\s*=(?!=)', span)
        line = body[body.rindex('\n', 0, start)+1:start] + term + ';'
        assert body.count(line) == 1
        body = body.replace(line, f'\t\tprecise float3 nxShadowDot = {normal} * ShadowDirection.zxy;\n' +
                            line.replace(term, 'nxShadowDot.x + nxShadowDot.y + nxShadowDot.z + 0.0'))
    if vs in (0x63dba211f09cfa2e, 0x736d6a13f0311afd, 0xcf9def7451f09e23, 0xd7a4920fb48702d3):
        body = mesh_reflection(body, vs, reg, normal)
    # Decoding zero already yields +0. A nonzero component has magnitude
    # at least 1/1023. The identity matrix and the four directional lights
    # can use the normal as-is.
    if hemi == 'Upright':
        assert normal == reg + '.zxy'
        term = f'mulz({reg}.y, 1.0)'
        assert body.count(term) == 1
        body = body.replace(term, f'{reg}.y')
    if hemi == 'Identity':
        for axis in 'xyz':
            term = f'mulz({reg}.{axis}, 1.0)'
            assert body.count(term) == 1
            body = body.replace(term, f'{reg}.{axis}')
        # The identity transform above contributes only positive zeros
        # to the other lanes. Length squared is finite and at most 3.
        # A nonzero 11/11/10 normal has length >= 1/1023, so rsqrt is
        # finite and normal. Use 1 for the all-zero vector to keep Y
        # at +0. Keep the WZXY sum order and the signed RGB mask.
        z, x, y = normal.split('.')[1]
        # d7a4 unpacks ZXY into XYZ, then copies the inverse length to
        # another register. Check the whole chain before folding it.
        sequence = (
            rf'(r\d+)\.xyzw = float4\(0\.0, 0\.0, {reg}\.{z}, 0\.0\);\n\t'
            rf'\1\.xyzw = float4\(0\.0, {reg}\.{y}, 0\.0, 0\.0\) \+ \1\.xyzw;\n\t'
            rf'\1\.xyzw = float4\({reg}\.{x}, 0\.0, 0\.0, 0\.0\) \+ \1\.xyzw;\n\t'
            r'(r\d+\.[xyzw]) = nxLengthSq4\(\1\.wzxy\);\n\t'
            r'ps = clamp\(rsqrt\(abs\(\2\)\), FLT_MIN, FLT_MAX\);\n\t'
            r'(r\d+\.[xw]) = ps;\n\t(?:r\d+|vectorResult)\.[xw] = mulz\(\1\.y, \3\);')
        matches = list(re.finditer(sequence, body))
        assert len(matches) == 1, f'Unexpected identity transform for {vs:016x}'
        match = matches[0]
        temp, length, scale = match.groups()
        assert temp + '.y' not in (length, scale)
        old = match[0]
        new = old.replace(f'clamp(rsqrt(abs({length})), FLT_MIN, FLT_MAX)',
                          f'rsqrt(select({length} > 0.0, {length}, 1.0))')
        if vs == 0xd7a4920fb48702d3:
            # Avoid extending all three temporaries across the preceding
            # branch. Each packed zero is +0, so the additions are exact.
            new = (f'{temp}.xyzw = float4({reg}.{x+y+z}, 0.0);\n\t' +
                   new.split('\n\t', 3)[3])
        body = body.replace(old, new.replace(f'mulz({temp}.y, {scale})', f'({temp}.y * {scale})'))
    if vs != 0xd7a4920fb48702d3:
        term = f'nxLightVector0 = select(abs({normal}) < asfloat(0x00800000), (float3)0.0, {normal});'
        assert body.count(term) == 1
        body = body.replace(term, f'nxLightVector0 = {normal};')
    if bounded:
        return mesh_point_products(body)
    # Even without the constant bounds, passing the ordered radius test
    # guarantees finite distance. Adding TU3's 1e-6 bias bounds the
    # reciprocal. Keep the tiny mask on all three light components.
    # The sign of any zero product is lost at the positive comparison.
    for i in range(4):
        start = body.index(f'PointLightPos({i}).xyz')
        end = body.index('\n\t}', start)
        block = body[start:end]
        radius = f'PointLightPos({i}).w > '
        assert block.index('sqrt(abs(') < block.index('ps = c255.z +') < block.index(radius)
        assert block.index(radius) < block.index('if (p0)') < block.index('r0.x = dotz(')
        assert block.count('vectorResult.x = select(r0.x > 0.0, r0.x, 0.0);') == 1
        dot = r'r0\.x = dotz\((r\d+\.(?:zxy|wyz|wxz)), ' + re.escape(normal) + r'\);'
        block, n = re.subn(dot, r'r0.x = nxDot(\1, ' + normal + ');', block)
        assert n == 1
        body = body[:start] + block + body[end:]
    return body


def mesh_point_products(body):
    # Only for the fingerprinted mesh_points blocks with the CPU bounds.
    _, normal = mesh_normal(body)
    for i in range(4):
        start = body.index(f'PointLightPos({i}).xyz')
        end = body.index('\n\t}', start)
        block = body[start:end]
        move, = re.finditer(r'vectorResult\.(xyz|xzw|yzw) = nxPointDirection\([^\n]+;\n'
                            r'\s*(r\d+)\.\1 = vectorResult\.\1;', block)
        lanes = move[1]
        light = move[2] + '.' + lanes[2] + lanes[:2]
        dot = f'dotz({light}, {normal})'
        assert block.count('r0.x = ' + dot + ';') == 1
        pos = block.index('r0.x = ' + dot)
        assert move.end() < pos
        writes = r'\b' + move[2] + r'(?:\.[xyzw]*[' + lanes + r'][xyzw]*)?\s*=(?!=)'
        assert not re.search(writes, block[move.end():pos])
        # Distance includes the positive epsilon and is below 2^16.
        # Y and Z deltas are zero or >= 2^-40 in magnitude. Multiplying
        # by inverse distance cannot make them subnormal. Keep X's test
        # after the multiply too. Both signs of zero map to +0 below.
        block = block.replace(dot, f'nxMeshDotZXY({light}, {normal})')
        assert block.count('vectorResult.x = select(r0.x > 0.0, r0.x, 0.0);') == 1
        # The dot is finite. Attenuated RGB is +0 or normal and positive
        # (factor > 2^-51, nonzero color >= 2^-16). Mask the dot once.
        block, n = re.subn(r'mulz\(((?:r\d+|nxPointRGB)\.(?:zyx|wzy)), r0\.xxx\)',
                           r'(\1 * select(r0.x >= asfloat(0x00800000), r0.x, 0.0))', block)
        assert n == 1
        body = body[:start] + block + body[end:]
    return body


INSTANCE_POINT_RGB = ('select(or(abs(r0.wzy) < asfloat(0x00800000), '
                      '!(r0.x >= asfloat(0x00800000))), (float3)0.0, r0.wzy * r0.xxx)')


def bounded_points(body, vs, curve):
    # DirectionalLight::points checks every enabled radius, coefficient
    # and RGB lane. For d below the radius, positive constant attenuation
    # bounds the denominator below by 2^-16 for b >= 0. Meshes and lit strips
    # also admit b^2 <= 2ac for negative b, with a lower bound above
    # 2^-18 including rounding and the TU3 epsilon. The terms sum to less
    # than 2^51, so the reciprocal is finite and normal. A +0 color gives
    # the same +0 product. Keep the final RGB add in place.
    assert vs in MESH_POINTS or vs in POINT_DIRECTIONS or vs == INSTANCE_HASH
    for i in range(4):
        start = body.index(f'PointLightPos({i}).xyz')
        end = body.index('\n\t}', start)
        block = body[start:end]
        # Checked |Y| and |Z| are >= 2^-16. Adjacent binary32 values
        # there differ by at least 2^-40. A zero difference stays zero
        # with a finite reciprocal, and dotz masks either sign of zero.
        # Keep the full tiny-input rule on X, including lights at X=0.
        delta, = re.findall(r'(r\d+\.\w{3}) = -r\d+\.\w{3} \+ $', body[body.rfind('\n', 0, start):start])
        direction = f'nxNonzero({delta}, '
        assert block.count(direction) == 1 and ('nxDot(' if vs == INSTANCE_HASH else 'dotz(') in block
        block = block.replace(direction, f'nxPointDirection({delta}, ')
        block, count = re.subn(r'clamp\(rcp\((r\d+\.[xyzw])\), FLT_MIN, FLT_MAX\)', r'rcp(\1)', block)
        assert count == 1
        block, count = re.subn(r'mulz\((r\d+\.[xyzw]{3}), (PointLightCol\(\d\)\.[xyz]{3})\)', r'(\1 * \2)', block)
        assert count == 1
        if vs == INSTANCE_HASH:
            # Attenuated RGB is either +0 or positive normal. Retain the
            # zero-channel selection for infinite or NaN intensities.
            rgb = INSTANCE_POINT_RGB
            assert block.count(rgb) == 1
            block = block.replace(rgb, 'select(r0.wzy > 0.0, r0.wzy * '
                                  'select(r0.x >= asfloat(0x00800000), r0.x, 0.0), (float3)0.0)')
            if not curve:
                # A subnormal squared distance times the largest allowed
                # coefficient is below 2^-110. With the linear term zero
                # it cannot change the following sum with c >= 2^-16,
                # under either nearest-even or truncation.
                sq = 'r0.x' if i else 'r2.x'
                att = f'PointLightAtt({i}).x'
                term = f'mulz({sq}, {att}) + 0.0) + PointLightAtt({i}).z'
                assert block.count(term) == 1
                block = block.replace(f'mulz({sq}, {att})', f'({sq} * {att})')
        if curve:
            if vs in MESH_POINTS:
                block, count = re.subn(r'select\(abs\((PointLightAtt\(\d\)\.[xy])\) < asfloat\(0x00800000\), 0.0, (r\d+\.[xyzw]) \* \1\)', r'(\2 * \1)', block)
                assert count == 2
            else:
                block, count = re.subn(r'dotz\((r\d+\.[xyzw]{2}), (PointLightAtt\(\d\)\.xy)\)', r'nxPointDot(\1, \2)', block)
                assert count == 1
        body = body[:start] + block + body[end:]
    return body


def skinned_point_products(body, vs, bounded):
    # point_directions has already matched the complete TU3 light blocks.
    # The tangent programs also export the basis. Keep their dotz order
    # and masks so exceptional poses cannot change other interpolants.
    assert vs in POINT_DIRECTIONS and vs != LIT_STRIP_LAYOUT[0]
    start = body.rindex('\n\tif (', 0, body.index('PointLightPos(0).xyz'))
    end = body.index('\n\t}', body.index('PointLightCol(3).xyz'))
    block = body[start:end]
    shared = vs in (0xd03a50e8a124940e, 0xe70e22c9b3ad0486)
    if shared:
        # Each normalized light is finite inside its ordered radius
        # test. For abs(delta) <= 1 the clamped inverse is sufficient.
        # Larger deltas give a squared length >= 1. Mask tiny normal
        # lanes once. nxDot still masks the light (including zero
        # times a NaN normal). The positive test discards either zero.
        assert not re.search(r'\br1(?:\.\w+)?\s*=(?!=)', block)
        assert block.count('vectorResult.x = select(r0.z > 0.0, r0.z, 0.0);') == 4
        light = 'r2.zxy' if vs == 0xd03a50e8a124940e else 'r3.zxy'
        source = f'r0.z = dotz(r1.xyz, {light});'
        assert block.count(source) == 4
        block = ('\n\tprecise float3 nxLightNormal = select(abs(r1.xyz) < asfloat(0x00800000), '
                 '(float3)0.0, r1.xyz);') + block.replace(source, f'r0.z = nxDot({light}, nxLightNormal);')
    if bounded:
        # The guarded, attenuated colors are +0 or positive normal.
        # Test the intensity once, retaining the zero-channel selection
        # even for an infinite intensity. Other attenuation paths keep mulz.
        def scale(m):
            rgb, light = m.groups()
            return (f'select({rgb} > 0.0, {rgb} * select({light} >= asfloat(0x00800000), '
                    f'{light}, 0.0), (float3)0.0)')
        if shared:
            pattern = r'mulz\((r\d+\.[xyzw]{3}), (r\d+\.[xyzw]{3})\)'
        else:
            pattern = (r'select\(or\(abs\((r\d+\.xyz)\) < asfloat\(0x00800000\), '
                       r'!\(nxPositive >= asfloat\(0x00800000\)\)\), \(float3\)0\.0, \1 \* (nxPositive)\)')
        block, count = re.subn(pattern, scale, block)
        assert count == 4
    return body[:start] + block + body[end:]


def positive_lighting(body, vs):
    # TU3 clamps diffuse, point and specular dot products before fog.
    # Validate the +0 lane. Never touch the later shadow coordinate.
    zero = 'y' if vs in POINT_DIRECTIONS else 'x'
    literal = ('0x3F800000, 0x0, 0x3DCCCCCD' if zero == 'y' else '0x0, 0x3F800000, 0x358637BD')
    assert body.count(f'float4 c255 = asfloat(uint4({literal}, 0x0));') == 1
    end = body.index('FogNearMiddleFar.')
    light = body[:end]

    # If the immediate consumer is a color multiply, the max with +0
    # and the Xenos tiny test combine to x >= 2^-126. Keep the clamped
    # register write for later users. Only nxLightColor has a positive
    # RGB guard. For signed inputs, select +0 *after* multiplication.
    start = (r'(?P<clamp>(?P<v>r\d+\.(?P<c>[xyzw])) = max\((?P=v), c255\.' + zero +
             r'\);)(?P<store>\s+r\d+\.[xyzw]{3} = )')
    finish = r'(?P<end> \+ r\d+\.[xyzw]{3};|;)'

    def product(m):
        factor = m['b']
        if m['op'] == 'nxLightColor':
            assert vs not in SIGNED_LIGHT_RGB
            result = f'(select(nxPositive >= asfloat(0x00800000), nxPositive, 0.0) * {factor})'
        elif m['op'] == 'nxColor':
            assert vs in SIGNED_LIGHT_RGB
            result = f'select(nxPositive >= asfloat(0x00800000), (nxPositive * {factor}), (float3)0.0)'
        else:
            # Point colors also need the original per-channel mask.
            result = (f'select(or(abs({factor}) < asfloat(0x00800000), !(nxPositive >= asfloat(0x00800000))), '
                      f'(float3)0.0, {factor} * nxPositive)')
        return ('{ precise float nxPositive = ' + m['v'] + '; ' + m['clamp'] +
                m['store'] + result + m['end'] + ' }')

    repeated = r'(?P=v)(?P=c)(?P=c)'
    diffuse = r'(?P<op>nxLightColor|nxColor)\(' + repeated + r', (?P<b>DirLightCol\([0-3]\)\.xyz)\)'
    point = r'(?P<op>mulz)\((?P<b>r\d+\.[xyzw]{3}), ' + repeated + r'\)'
    if vs in SIGNED_LIGHT_RGB:
        # Three optional diffuse lights in these programs predicate the
        # dot, clamp and accumulation separately. Match exactly one dot
        # and its consumers under the unchanged predicate.
        step = r'\s+\}\s+if \(p0\)\s+\{\s+'
        dot = (r'(?P<dot>if \(p0\)\s+\{\s+precise float3 (?P<p>nxProduct0_(?P<i>[1-3])) = '
               r'nxLightVector0 \* -DirLightVec\((?P=i)\)\.zxy;\s+'
               r'(?P<v>r0\.(?P<c>[xyz])) = (?P=p)\.x \+ (?P=p)\.y \+ (?P=p)\.z;)')
        limit = r'(?P<limit>(?P=v) = max\((?P=v), c255\.x\);)'
        store = (r'(?P<store>(?P<dst>r\d+\.xyz) = nxColor\(' + repeated +
                 r', DirLightCol\((?P=i)\)\.xyz\) \+ (?P=dst);)')
        light, n = re.subn(dot + step + limit + step + store, r'\g<dot>\n\t\t\g<limit>\n\t\t\g<store>', light)
        assert n == 3
    light, n = re.subn(start + diffuse + finish, product, light)
    assert n == (2 if vs == 0xd7a4920fb48702d3 else 4)
    light, n = re.subn(start + point + finish, product, light)
    assert n == (4 if vs in (0x7d7b9634653fdb27, 0xc0a01b9997dac5c8) else 0)

    # All remaining magnitudes feed abs(log input) or a masked product.
    # Keep positive subnormals here. The ordered test also maps NaN to 0.
    light, n = re.subn(r'max\((r\d+\.[xyzw]), c255\.' + zero + r'\)',
                       r'select(\1 > 0.0, \1, 0.0)', light)
    assert n in (8, 10, 12)
    return light + body[end:]


def mesh_specular(body, vs):
    # As in the instance path, c67.w is strictly positive. A nonpositive
    # or unordered dot used to give exp2(-inf) = 0. Fold that test into
    # the tiny-color guard. Only the accumulated color leaves these TU3
    # blocks (checked against MESH_LIGHTS before rewriting).
    # Some programs predicate each instruction separately. Only coalesce
    # the same predicate, with no writes to p0 in between.
    gap = r'(?P<gap>\s+(?:\}\s+if \(p0\)\s+\{\s+)?)'
    clamp = r'r0\.x = (?:select\(r0\.x > 0\.0, r0\.x, 0\.0\)|max\(r0\.x, c255\.[xy]\));'
    expr = (r'(?P<dot>r0\.x = (?P<p>nxProduct\d_(?P<i>[0-3]))\.x \+ (?P=p)\.y \+ (?P=p)\.z(?: \+ 0\.0)?;)' +
            gap + clamp + r'(?P=gap)ps = log2\(abs\(r0\.x\)\);\s+r0\.x = ps;'
            r'(?P=gap)ps = SpeqObjCol\.w \* r0\.x;\s+r0\.x = ps;'
            r'(?P=gap)ps = exp2\(r0\.x\);\s+r0\.x = ps;'
            r'(?P<store>(?:(?P=gap)|\s+\}\s+if \(\(\(32u\) != 0\) == true\)\s+\{\s+)r\d+\.(?:xyz|yzw) = )'
            r'(?P<op>nxLightColor|nxColor)\(r0\.xxx, (?P<rgb>DirLightCol\((?P=i)\)\.xyz)\)')
    assert [m['i'] for m in re.finditer(expr, body)] == list('0123')

    def fold(m):
        signed = vs in SIGNED_LIGHT_RGB
        assert (m['op'] == 'nxColor') == signed
        store = m['store']
        if m['gap'].strip():
            assert signed and m['i'] != '0'
            store = '\n\t\t' + store[len(m['gap']):]
        test = 'and(nxBase > 0.0, r0.x >= asfloat(0x00800000))'
        rgb = m['rgb']
        color = (f'select({test}, r0.x * {rgb}, (float3)0.0)' if signed else
                 f'(select({test}, r0.x, 0.0) * {rgb})')
        return (m['dot'] + '\n\t\tnxBase = r0.x;\n\t\tps = log2(abs(nxBase));\n\t\tr0.x = ps;'
                '\n\t\tps = SpeqObjCol.w * r0.x;\n\t\tr0.x = ps;\n\t\tps = exp2(r0.x);\n\t\tr0.x = ps;' +
                store + color)

    assert 'nxBase' not in body
    return re.sub(expr, fold, body).replace('{', '{\n\tprecise float nxBase = 0.0;', 1)


def group_skin_lights(body, vs):
    # Only group directionals whose comparisons see the same r0.w.
    # Initializing a flag in r0.w itself clears it before its comparison.
    flags = {
        0xc0a01b9997dac5c8: ('r4.x', 'r2.w', 'r0.w'),
        0xd03a50e8a124940e: ('r3.x', 'r2.w', 'r1.w'),
    }.get(vs)
    if not flags:
        return body
    init = ''.join(
        f'\tps = 0.0;\n\t{reg} = ps;\n\tif ((({bit}u) != 0) == true)\n\t{{\n'
        f'\t\tps = abs(r0.w) >= 0.0;\n\t\t{reg} = ps;\n\t}}\n'
        for bit, reg in zip((64, 128, 256), flags))
    assert body.count(init) == 1 and 'r0.w' not in flags[:2]
    start = body.index(init) + len(init)
    gate = re.compile(r'^\tp0 = (r\d+\.[xyzw]) != 0\.0;\n\tps = p0 \? 0\.0 : 1\.0;\n'
                      r'\tif \(p0\)\n\t\{\n(.*?)^\t\}\n', re.M | re.S)
    blocks = list(gate.finditer(body, start))
    assert tuple(b[1] for b in blocks) == flags * 2
    # The diffuse and specular groups can be separated by point lights.
    # Neither group nor the intervening code may change a saved flag.
    for reg in flags:
        base, lane = reg.split('.')
        assert not re.search(rf'\b{base}(?:\.[xyzw]*{lane}[xyzw]*)?\s*[-+*/]?=(?!=)',
                             body[start:blocks[-1].end()])
    for i in (3, 0):
        group = blocks[i:i+3]
        assert group[0].end() == group[1].start() and group[1].end() == group[2].start()
        for block in group:
            # ps is reset at each gate. The first use inside the body
            # must overwrite it, and no inner branch may read p0.
            assert not re.search(r'\b(?:p0|if|else)\b', block[2])
            first = re.search(r'\bps\b[^\n]*', block[2])
            assert not first or re.fullmatch(r'ps = log2\(abs\(nxBase\)\);', first[0])
        if flags[-1] == 'r0.w':
            group = group[:2]
        body = body[:group[0].start(2)] + ''.join(b[2] for b in group) + body[group[-1].end(2):]
    return body


def directional_vertex(src, vs, fog=False, curve=False, points=None):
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
    if vs == DUAL_UV[0]:
        # The worker validates c21..23, c43..46, c66 and c68.w. On
        # this path both UVs are direct. Keep the original packed-half
        # conversion, XY max, dot order and optional shadow transform.
        assert fog and not curve and points is None
        constant('WorldViewProj', 21)
        check_fog_registers(decl)
        start = body.index('vectorResult.z = -FogNearMiddleFar.w')
        end = body.index('ps = mulz(AmbientLight.w, r1.x);', start)
        assert source_key(body[start:end]) == 0xe6a1d7188fc21da0
        assert body[:start].endswith('r0.x = dotz(r0.zxy, r0.zxy);\n\t\t')
        assert 'uint4(0x3F800000, 0x0, 0x0, 0x0)' in body[:start]
        body = (body[:start] + fog_ramps('r0.x', 'r4', colored=True).lstrip() +
                '\n\t}\n\t' + body[end:])
        body = projected_light(body, 'WorldViewProj', 'Dynamic', False)
        for name, row in (('VcolMultiple', 66), ('AmbientLight', 68)):
            value = (f'regs[{row}]' if native else
                     f'vk::RawBufferLoad<float4>(g_PushConstants.VertexShaderConstants + {row*16}, 0x10)')
            assert decl.count(f'#define {name} {value}\n') == 1
        # The inputs are positive zero or UNORM8. GeometryVertex::dualColor
        # excludes signed zero, NaN, infinity and tiny nonzero scales.
        for args in ('r1.wxyz, VcolMultiple.wxyz', 'AmbientLight.w, r1.x'):
            assert body.count(f'mulz({args})') == 1
            body = body.replace(f'mulz({args})', '(' + args.replace(', ', ' * ') + ')')
        start = body.index('if ((g_Booleans(0) & 4u) != 0)')
        end = body.index('ps = -abs(r0.x) > 0.0;', start)
        assert source_key(body[start:end]) == 0x987df2b1da1eaaf9
        body = body[:start] + 'r5.xy = max(r2.xy, r2.xy);\n\t' + body[end:]
        return scene_math(decl + DIRECTIONAL_HELPERS + PROJECT_HELPERS + 'void main(' + body,
                          merge_predicates=False)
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
        if vs in MESH_POINTS:
            # Zero-light programs already discard every point block.
            # The two fixed one-light programs below grew or used more
            # registers on Maxwell. Keep those forms unchanged.
            if points is None or (points and vs not in (0x628d7474badf8c87, 0x9373e6b1b65c15fb)):
                body = mesh_points(body, vs, curve)
        else:
            body = point_directions(body, vs, curve)
        if vs not in DIFFUSE_ONLY:
            power = 'select(abs(r0.x) < asfloat(0x00800000), 0.0, SpeqObjCol.w * r0.x)'
            # The ordered max before log2 bounds the base below by zero.
            # DirectionalLight checks c67.w >= 2^-119 and finite. Both
            # +/-FLT_MAX and +/-inf therefore saturate exp2 identically
            # after scaling. A finite binary32 log2 cannot be subnormal.
            flat = ' '.join(body.split())
            log = 'ps = clamp(log2(abs(r0.x)), FLT_MIN, FLT_MAX); r0.x = ps;'
            scale = f'ps = {power}; r0.x = ps;'
            exp = 'ps = exp2(r0.x); r0.x = ps;'
            assert sum(flat.count(gate.join((log, scale, exp)))
                       for gate in (' ', ' } if (p0) { ')) == 4
            assert len(re.findall(r'r0.x = max\(r0.x, c255\.[xy]\);(?: \} if \(p0\) \{)? ' +
                                  re.escape(log), flat)) == 4
            body = body.replace(log.split(';')[0] + ';', 'ps = log2(abs(r0.x));')
            body = body.replace(power, 'SpeqObjCol.w * r0.x')
        if vs not in SIGNED_LIGHT_RGB:
            body = positive_rgb(body, colors)
    if fog:
        body = mesh_fog(decl, body, vs, vs in MESH_POINTS and (curve or points == 0))
    helpers = DIRECTIONAL_HELPERS + PROJECT_HELPERS
    if vs != INSTANCE_HASH and fog and points is None:
        constant('PointLightPos', 96)
        constant('PointLightCol', 100)
        helpers += BOUNDED_DIRECTION
        if curve and vs not in MESH_POINTS:
            helpers += BOUNDED_DOT
        body = bounded_points(body, vs, curve)
    if vs != INSTANCE_HASH:
        helpers = POINT_HELPERS + helpers.lstrip('\n')
    if 'oTexCoord7.xyzw =' in body:
        if vs in MESH_POINTS:
            direction = ('regs[150]' if native else
                         'vk::RawBufferLoad<float4>(g_PushConstants.VertexShaderConstants + 2400, 0x10)')
            assert decl.count('#define ShadowDirection ' + direction) == 1
        constant('ShadowMat_WLPB' if vs == INSTANCE_HASH else 'ShadowMat_LPB', 8)
        body = project_shadow(body, vs == INSTANCE_HASH)
        if vs == 0xc0a01b9997dac5c8 or (vs == 0xd7a4920fb48702d3 and points != 0):
            # Both arms overwrite TEXCOORD7.z. Make this explicit before
            # eliminating temporaries from light directions outside range.
            enabled = 'if (((g_Booleans(0) & 1u) != 0) == true)'
            disabled = enabled.replace('true', 'false')
            first, second = body.split(enabled)[1].split('\n\t}', 1)
            dst = 'r0' if vs == 0xc0a01b9997dac5c8 else 'r1'
            assert f'{dst}.xyz = nxColor(' in first
            assert second.startswith('\n\t' + disabled + '\n\t{\n\t\t' + dst + '.yzw = ')
            assert body.count(disabled) == 1
            body = body.replace(disabled, 'else')
        helpers += SHADOW_HELPERS
    if vs != INSTANCE_HASH:
        body = positive_lighting(body, vs)
        if vs not in DIFFUSE_ONLY:
            body = mesh_specular(body, vs)
        if vs in POINT_DIRECTIONS and points is None:
            body = skinned_point_products(body, vs, fog)
        if vs in MESH_POINTS:
            assert PACKED_NORMAL in decl
            bounded = fog and points is None
            if bounded:
                helpers += MESH_DOT
            body = mesh_normal_products(body, vs, hemi, bounded)
    body = group_skin_lights(body, vs)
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
    # Some UV programs put the zero assignment and its only consumer
    # behind two consecutive tests of the same radius predicate. Join
    # just those statements so DXC sees the constant at the multiply.
    pair = re.compile(r'\t\tif \(p0\)\n\t\t\{\n\t\t\t(r\d+)\.xyz = \(float3\)0\.0;\n'
                      r'\t\t\}\n\t\tif \(p0\)\n\t\t\{\n'
                      r'\t\t\t(r\d+\.xyz) = mulz\(\1\.zyx, r0\.xxx\) \+ \2;\n\t\t\}')
    src = pair.sub(lambda m: join_predicates(m[0]), src)
    return src


def vertex_mode(src, vs, mode):
    if mode == VertexMode.FULL:
        return src
    if mode.paired:
        src = paired_vertex(src, vs)
        if mode == VertexMode.PAIRED:
            return src
    result = directional_vertex(src, vs, mode.fog, mode.curve, mode.points)
    if mode.points is not None:
        result = fixed_points(result, mode.points)
        if mode.dark:
            result = zero_mesh_color(result)
    return result


# Reuse the original projection, fog, point-light gates and specular
# exponent. These two layouts already share the z,x,y distance reduction
# between fog and the eye vector. Validate the exact TU3 reflection block.
BOUNDED_VIEWS = {
    0x736d6a13f0311afd: (0x274b13b0590ffcd6, 'r8', 'r4'),
    0xcf9def7451f09e23: (0xc58560d015ffa45d, 'r1', 'r5'),
}


def bounded_projection(body, vs):
    # The stream proof and BoundedView::projection bound every nonzero
    # operand. Keep the precise multiply and add separate, in z,y,x order.
    # A signed zero product cannot change the accumulated sign (translation
    # is never -0, all products/sums are exact multiples of 2^-119).
    detail = vs == 0x736d6a13f0311afd
    dual = vs == DUAL_UV[0]
    pos, lanes = ('r7', 'xyz') if dual else ('r2', 'yzw') if detail else ('r3', 'xyz')
    shadow = 'nxShadowY(' in body
    for i, lane in enumerate(lanes):
        factor = f'{pos}.{lane*4}'
        row = f'WorldViewProj({i}).xyzw'
        op = 'nxProjectY' if i == 1 else 'nxProject'
        old = f'{op}({factor}, {row})'
        assert body.count(old) == 1
        body = body.replace(old, f'({factor} * {row})')
        if dual and 'ShadowMat_WLPB(' in body:
            row = f'ShadowMat_WLPB({i}).xyzw'
            old = f'mulz({factor}, {row})'
            assert body.count(old) == 1
            body = body.replace(old, f'({factor} * {row})')
        elif shadow:
            factor = f'{pos}.{lane*3}'
            order = 'yzx' if not detail and i == 0 else 'xyz'
            row = f'ShadowMat_LPB({i}).{order}'
            op = 'nxShadowY' if i == 1 else 'nxColor'
            old = f'{op}({factor}, {row})'
            assert body.count(old) == 1
            body = body.replace(old, f'({factor} * {row})')
    if detail:
        # The identity hemisphere uses signed 11:11:10 components.
        # Normalized Y is zero or >= 1/(1023*sqrt(3)) in magnitude.
        # ProjectionLight validates P2. P1 cannot be negative zero.
        old = 'nxColor(r0.xxx, AmbientLightP2.xyz) + AmbientLightP1.xyz'
        assert body.count(old) == 1
        body = body.replace(old, '(r0.xxx * AmbientLightP2.xyz) + AmbientLightP1.xyz')
    return body


def bounded_view(src, vs):
    key, normal, delta = BOUNDED_VIEWS[vs]
    decl, body = src.split('void main(')
    camera = ('regs[16]' if 'cbuffer Registers {' in decl else
              'vk::RawBufferLoad<float4>(g_PushConstants.VertexShaderConstants + 256, 0x10)')
    assert decl.count(f'#define CamPos {camera}\n') == 1
    start = body.index('r10.xyzw = select(c255.xxxy')
    end = body.index('precise float3 nxProduct1_0', start)
    block = body[start:end]
    assert source_key(block) == key
    assert body[:start].count('nxCameraSq = r0.x;') == 1
    assert body[end:].count('nxLightVector1 * -DirLightVec(') == 4
    assert body[end:].count('r9.') == body[end:].count('r9.zxyy, -r0.yyyy);') == 3
    # BoundedView checks camera W == 1, |camera.xyz| in [2^-12,2^16]
    # and a completed bound for the same source vertices (|p| <= 2^16).
    # A nonzero delta is at least 2^-36, the length is below 2^18.
    # Use a unit scale for a zero vector. Every other nonzero normalized
    # lane exceeds 2^-55. The packed normal is zero or >= 1/1023 in
    # magnitude. Dot products are multiples of at least 2^-88, even
    # after cancellation. Reflection products therefore have no tiny
    # nonzero lanes. A zero sign can differ internally. Only the four
    # directional dots consume the result, each ending in an added +0.
    block = block.replace('max(CamPos.w, CamPos.w)', '1.0')
    block = block.replace('clamp(rsqrt(abs(r0.y)), FLT_MIN, FLT_MAX)',
                          'rsqrt(select(nxCameraSq > 0.0, nxCameraSq, 1.0))')
    block = block.replace(f'mulz({delta}.yzw, r0.yyy)', f'({delta}.yzw * r0.yyy)')
    block = block.replace(f'select(or(abs(r9.zxy) < asfloat(0x00800000), {normal}.zxy == 0.0), '
                          f'(float3)0.0, r9.zxy * {normal}.zxy)', f'(r9.zxy * {normal}.zxy)')
    block = block.replace(f'select(or(abs(r9.w) < asfloat(0x00800000), {normal}.xyz == 0.0), '
                          f'(float3)0.0, (r9.w + r9.w) * {normal}.xyz)', f'((r9.w + r9.w) * {normal}.xyz)')
    block = block.replace(f'select(abs({delta}.xyz) < asfloat(0x00800000), (float3)0.0, {delta}.xyz)',
                          f'{delta}.xyz')
    body = body[:start] + block + body[end:]
    if vs == 0x736d6a13f0311afd:
        # The first comparison consumes the partial clip W. Its two
        # products and offset are finite under the row guards. The
        # remaining tests read the flag temporary, which starts at zero.
        start = body.index('r0.xyzw = nxProject(')
        end = body.index('\tif ((0u) != 0)', start)
        assert source_key(body[start:end]) == 0x5628ef313a596d36
        body = body[:start] + body[start:end].replace('abs(r0.w) >= 0.0', '1.0') + body[end:]
        # Shared-detail fragments rely on the fixed 28-byte fetch at
        # offsets 16 and 24. Scroll is folded off and bit 3 is set.
        start = body.index('r4.xy = (f16tof32(')
        end = body.index('r4.xyzw = float4(0.0, 0.0, r8.z, 0.0);')
        assert source_key(body[start:end].replace('memExportSwap32', 'nxFetchSwap')) == 0x446adfa59a1530c7
        assert body.count('oTexCoord0.xyzw = r1.zwyx;') == body.count('oTexCoord1.xy = r5.yx;') == 1
        assert not re.search(r'\b(?:r1\.[xyzw]*[zw]|r5\.[xyzw]*[xy])[xyzw]*\s*=', body[end:])
    return decl + 'void main(' + bounded_projection(body, vs)


def geometry_modes(program):
    if program == DUAL_UV:
        return tuple((False, mode) for mode in (VertexMode.FULL, VertexMode.PAIRED,
                                               VertexMode.FOG, VertexMode.FOG_FULL,
                                               VertexMode.PROJECTED_COLOR, VertexMode.PROJECTED_COLOR_FULL,
                                               VertexMode.MIDDLE_COLOR, VertexMode.MIDDLE_COLOR_FULL))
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
    if program[0] in PLANAR_SKIN:
        assert program[3] and program[2] & 256
        modes += ((False, VertexMode.PLANAR_LIGHT),)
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
    if program[0] == 0xd7a4920fb48702d3:
        modes += ((False, VertexMode.RIGID), (True, VertexMode.RIGID))
    if program[0] in BOUNDED_VIEWS:
        modes += tuple((three, mode) for mode in VertexMode if mode.view_base is not None
                       for three in (False, True) if (three, mode.view_base) in modes)
    if program[0] == 0x736d6a13f0311afd:
        modes += tuple((three, mode) for mode in VertexMode if mode.uv_base is not None
                       for three in (False, True) if (three, mode.uv_base) in modes)
        modes += tuple((three, mode) for mode in VertexMode if mode.middle_base is not None
                       for three in (False, True) if (three, mode.middle_base) in modes)
    return modes


def geometry_name(program, three, mode=VertexMode.FULL):
    stem = ('geometry3_' if three else 'geometry_') + f'{program[0]:016x}_vs'
    return MODE_PREFIX[mode] + stem


def geometry_inputs(program):
    if program in STATIC_DEPTH:
        return (3,)
    return {20: (4, 1), 24: (4, 2), 28: (4, 3), 32: (4, 4), 36: (4, 4), 44: (4, 4, 2), 48: (4, 4, 3)}[geometry_stride(program)]


# TU3 format 16 is signed 11:11:10. Move each sign bit to bit 31
# before the arithmetic shift. Keep the divisions from vfetchNormalize.
# These three lanes are finite, so the lower clamp needs no NaN path.
PACKED_NORMAL = """
float3 nxDecodeNormal(uint word) {
    int3 raw = asint(word.xxx << uint3(21, 10, 0)) >> int3(21, 21, 22);
    precise float3 value = float3(raw) / float3(1023.0, 1023.0, 511.0);
    return select(value < -1.0, (float3)-1.0, value);
}
"""


def strip_color(word):
    # The ZYXW swizzle after a big-endian fetch is byte order 1,2,3,0.
    # Decode those bytes directly, preserving the original normalization.
    return f'vfetchNormalize(uint4({word} >> 8, {word} >> 16, {word} >> 24, {word}) & 0xFF, 8, false, false)'


def normal_lanes(text, *, bounded=False):
    """Use signed Maxwell bit fields for the three finite SNORM lanes."""
    # Restrict the match to nxDecodeNormal. Its two leading components
    # occupy 11 bits each, unlike the trailing 10-bit component.
    scale = 'vec3(1023.0, 1023.0, 511.0)'
    lanes = re.findall(r'precise vec3 (_\d+) = vec3\((_\d+)\) / ' + re.escape(scale) + ';', text)
    assert lanes and len(lanes) == text.count(scale)
    for value, raw in lanes:
        pattern = (rf'ivec3 {raw} = ivec3\(uvec3\((_\d+|param_var_mesh\.w|(?:param_var_packed|in_var_TEXCOORD)(?:[12]\.[xyzw]|0\.w))\) << '
                   r'uvec3\(21u, 10u, 0u\)\) >> ivec3\(21, 21, 22\);')
        match = re.search(pattern, text)
        assert match
        fields = ', '.join(f'bitfieldExtract(int({match[1]}), {start}, {width})'
                           for start, width in ((0, 11), (11, 11), (22, 10)))
        text = text.replace(match[0], f'ivec3 {raw} = ivec3({fields});')
        # The input is an integer and each divisor is positive. max
        # therefore has the same result as this ordered select, even at
        # the two encodings of -1. Leave the precise division intact.
        clamp = f'mix({value}, vec3(-1.0), lessThan({value}, vec3(-1.0)))'
        assert text.count(clamp) == 1
        # A bounded normal excludes the lowest code of every SNORM lane.
        # The compiler still uses the original three precise divisions.
        if bounded:
            assert len(lanes) == 1
        text = text.replace(clamp, value if bounded else f'max({value}, vec3(-1.0))')
    return text


# Number of packed pairs and the zero-based slots where reading the
# upper half directly saves instructions. Some UAM allocations insert
# extra MOVs on the other slots. Instances use a single native pair.
HALF_HIGH = {
    0x50fbc464c050f4dc: (2, (0, 1)),
    0x63dba211f09cfa2e: (2, (0, 1)),
    0x736d6a13f0311afd: (3, (1, 2)),
    0x7d7b9634653fdb27: (4, (0, 1, 2, 3)),
    0xc0a01b9997dac5c8: (5, (4,)),
    0xcf9def7451f09e23: (2, (0, 1)),
    0xd03a50e8a124940e: (2, (1,)),
    0xd7a4920fb48702d3: (3, (0, 1, 2)),
    0xe70e22c9b3ad0486: (3, (0, 2)),
}


def native_skin_halves(text, count):
    # The converted stream has no lane swap. Read both halves directly
    # from the same immutable input word on Maxwell.
    pair = re.compile(r'vec2\(unpackHalf2x16\((param_var_packed[12]\.[xyzw])\)\.x, unpackHalf2x16\((_\d+)\)\.x\)')
    def convert(m):
        source, high = m.groups()
        assert text.count(f'uint {high} = {source} >> 16u;') == 1
        return f'unpackHalf2x16({source})'
    text, n = pair.subn(convert, text)
    assert n == count
    return text


def half_pairs(text, count, slots):
    """Read F16.H1 from the same source as the unsigned right shift."""
    pair = r'vec2\(unpackHalf2x16\((?:_\d+|in_var_TEXCOORD1)\)\.x, (unpackHalf2x16\((_\d+)\)\.x)\)'
    matches = list(re.finditer(pair, text))
    assert len(matches) == count
    # Work backwards to preserve offsets. The low lane, byte swaps,
    # final swizzle and multiplication all remain at their original sites.
    for i in reversed(slots):
        match = matches[i]
        before = text[:match.start()]
        shift = re.findall(rf'\buint {match[2]} = (_\d+|in_var_TEXCOORD1) >> 16u;', before)
        assert len(shift) == 1
        source = shift[0]
        assert before.count(f'{match[2]} = ') == 1
        assert source == 'in_var_TEXCOORD1' or before.count(f'{source} = ') == 1
        text = text[:match.start(1)] + f'unpackHalf2x16({source}).y' + text[match.end(1):]
    return text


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
    position = 'asfloat(uint3('+','.join(words[:3])+'))'
    if program == STRIP_LAYOUT:
        fields = [(0, '57, false, true', 'yzx', position + '.yzx')]
    else:
        fields = [(0, '57, false, true', 'xyz', position)]
    if program in STATIC_DEPTH:
        normals, uvs = (), ()
    elif program in (STRIP_LAYOUT, DISTORT_LAYOUT):
        # The half pair needs the opposite order after swapping each half.
        normals, uvs = (), ()
        fields.append((3, '6, false, false', 'zyxw', strip_color('packed0.w')))
        w = f'{swap}(packed1.x, 1u)'
        swizzle = 'yx' if program == DISTORT_LAYOUT else 'xy'
        fields.append((4, '31, false, true', swizzle, f'f16tof32(uint2({w}, {w} >> 16)).{swizzle[::-1]}'))
    elif program == DUAL_UV:
        assert n == 6
        normals, uvs = (), (4, 5)
        fields.append((3, '6, false, false', 'zyxw', strip_color('packed0.w')))
    elif program in COLOR_STRIPS:
        normals, uvs = ([3] if n == 6 else []), [n - 1]
        w = 'packed0.w' if n == 5 else 'packed1.x'
        assert n in (5, 6) and words[n - 2] == f'{swap}({w}, 2u)'
        fields.append((n - 2, '6, false, false', 'zyxw', strip_color(w)))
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
        if program == LIT_STRIP_LAYOUT:
            order = 'zyx'
        fields.append((i, '16, true, false', order, f'nxDecodeNormal({w}).{order}'))
    for i in uvs:
        if i in normals:
            continue
        swizzle = 'yx' if (not program[3] and program[0] not in MESH_UV and i == 4) or (n == 12 and i == 5) else 'xy'
        if program in COLOR_STRIPS:
            swizzle = 'yx'
        if program == LIT_STRIP_LAYOUT:
            swizzle = 'xy'
        fmt = 32 if program[3] and i == n - 2 else 31
        # Swap bytes inside each half. Reverse the final swizzle to
        # recover the Xenos lane order without rotating the whole word.
        w = words[i].replace(', 2u)', ', 1u)')
        assert w != words[i]
        fields.append((i, f'{fmt}, false, true', swizzle, f'f16tof32(uint2({w}, {w} >> 16)).{swizzle[::-1]}'))
    for i, args, swizzle, value in fields:
        old = f'vfetchRaw(vfetchIndex, 95, {n}, {i}, {args}, 0, false).{swizzle}'
        assert main.count(old) == 1, old
        if program[3] and i in normals:
            value = f'({value})'
        elif not (program[3] and i == 3):
            value = f'({value} * exp2(float(0)))'
        main = main.replace(old, value)
    if program[3]:
        # Paired with SkinStream::pack. The original byte-index field
        # stays untouched. Every float, normal and half pair is already
        # in the native order. Never change the generic guest fetch.
        main, count = re.subn(rf'\b{swap}\((packed[0-2]\.[xyzw]), [12]u\)', r'\1', main)
        assert count == 3 + len(normals) + 2 * len(set(uvs) - set(normals))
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


# These three TU3 layouts use regular joints after an exceptional one
# in the captured draws. Avoid the extra comparison on the other two.
SECOND_JOINT_RUN = (0x7d7b9634653fdb27, 0xc0a01b9997dac5c8, 0xe70e22c9b3ad0486)


def skin_block(main, program, joint, row, limit, second_limit):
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
            expr = row.format(joint=addr, lane=i)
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
                terms = [col('w')] + [f'nxPosition.{c} * {col(c)}' for c in 'zxy']
            else:
                # Signed normalized 11:11:10 lanes are zero or >= 2^-10
                # in magnitude. With coefficients in [2^-48, 2^10] the
                # nonzero products and partial sums lie on a 2^-81 grid,
                # well above the subnormal range. W is +0. Preserve the
                # z,x,y order and turn any final negative zero back to +0.
                terms = [f'{vec}.{c} * {col(c)}' for c in 'zxy'] + ['(float3)0.0']
            fast.append(f'{name} = ' + ' + '.join(terms) + ';')
            ordinary.append(f'{name} = {transform(index, vec)};')
        # The prefix ends at the first exceptional joint. A second run
        # can still use the checked products, up to the next exception.
        valid = f'{byte} < nxRegularJoints'
        if program[0] in SECOND_JOINT_RUN:
            valid = f'and({byte} != nxRegularJoints, {byte} < {second_limit})'
        lines += [f'[branch] if ({valid})', '{']
        lines += ['\t' + line for line in fast] + ['}', 'else', '{']
        return lines + ['\t' + line for line in ordinary] + ['}']

    # Both checked joints use the same XYZ. Mask the input once, before
    # multiplication by the finite, nonzero coefficients. A masked
    # product may now be -0. W starts normal (magnitude >= 2^-48),
    # exact cancellation yields +0, and adding either zero to +0
    # gives +0. Keep W, Z, X, Y order and the raw inputs to dotz for
    # joints outside the checked prefix, including non-finite matrices.
    primary = [f'precise float3 nxPosition = select(abs({vectors[0]}.xyz) < asfloat(0x00800000), '
               f'(float3)0.0, {vectors[0]}.xyz);', f'uint nxRegularJoints = {limit};']
    primary += joint_rows(0, '(packed0.w >> 24u)', 'A')
    second = joint_rows(3, '((packed0.w >> 16u) & 255u)', 'B')
    # In the compact skin and depth programs the zero-weight branch
    # can finish the vertex directly. The upload always places +0 in
    # boneMeta.z. Using that operand preserves the final FADD, including
    # signed zero, without materializing three zero registers per vector.
    # Keep the original merge for tangent programs (NaN propagation)
    # and the host raw-address path.
    split = limit == 'boneMeta.x' and len(vectors) < 3
    final, zero = [], []
    for tag in 'PNT'[:len(vectors)]:
        primary.append(f'precise float3 nx{tag};' if split else f'precise float3 nxD{tag} = 0.0;')
        second.append(f'precise float3 diff{tag} = nxB{tag} + -nxA{tag};')
        decl = 'precise float3 ' if split else ''
        second.append(f'{decl}nxD{tag} = select(abs(diff{tag}) < asfloat(0x00800000), float3(0,0,0), diff{tag} * {weight});')
        # Keep the guest order and the final addition even at zero weight.
        operands = f'nxA{tag} + nxD{tag}' if program == SKIN_DEPTH else f'nxD{tag} + nxA{tag}'
        if split:
            final.append(f'nx{tag} = {operands};')
            positive_zero = operands.replace(f'nxD{tag}', 'asfloat(boneMeta.z)')
            zero.append(f'nx{tag} = {positive_zero};')
        else:
            final.append(f'precise float3 nx{tag} = {operands};')
    if split:
        second += final
        final = ['else', '{'] + ['\t' + line for line in zero] + ['}']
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
    if program[0] == 0x1cac2faf8846cce2:
        # Preserve the seven standalone color additions. The first light
        # has a single block. Coalescing the rest can change which NaN reaches
        # COLOR0 when several exceptional inputs are present.
        src = join_predicates(src, color_accumulator='r1.xyz')
        assert len(re.findall(r'if \(p0\)\n\s*\{\n\s*r1\.xyz = mulz\([^\n]+ \+ r1\.xyz;', src)) == 7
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
    if ps in JOINT_MATERIAL:
        check_detail_alpha(shader)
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
    # CutStrip also needs the original X gate. It is the high binary16
    # component of the penultimate packed word (after endian conversion).
    word = geometry_stride(program)//4 - 2
    packed = f'packed{word//4}.{"xyzw"[word%4]}'
    gate = f'{tex[1]}.xy = (f16tof32(uint2({packed}, {packed} >> 16)).yx * exp2(float(0)));'
    assert src.count(gate) == 1
    transfer(src.index(gate) + len(gate), tex[1], 'x', rf'oTexCoord6\.xy = {tex[1]}\.xy;')
    _, at = transfer(at, tex[1], 'y', rf'oTexCoord6\.xy = {tex[1]}\.xy;')
    assert not re.search(r'\boTexCoord6(?:\.[xyzw]*y[xyzw]*)?\s*=', src[at:])
    assert 'nointerpolation' not in src and 'noperspective' not in src


def cached_skin_words(text, program):
    # Slot 95 is range-checked including baseVertex. A cached mesh fits
    # one SkinStream page and starts in the bound RestMesh pool. Thus
    # byte arithmetic cannot wrap on a valid vertex. Use one word index
    # for all of its Load3 operations. Keep the moving-pose branch intact.
    if not program[3] or program == SKIN_DEPTH:
        return text
    width = 3 * len(SKIN_BLOCKS[program[0]][2])
    assert width in (6, 9)
    gate = 'if (Palette.boneMeta.w != 0u)'
    head, tail = text.split(gate)
    body, rest = tail.split('    }', 1)
    first, = re.finditer(
        r'uint (_\d+) = Palette\.boneMeta\.w \+ \(uint\(gl_VertexID\) \* (\d+)u\);\n'
        r'        uint (_\d+) = \1 >> 2u;', body)
    address, stride, base = first.groups()
    assert int(stride) == width * 4 and body.count('Guest._m0[') == width
    body = body.replace(first.group(), f'uint {base} = (Palette.boneMeta.w >> 2u) + uint(gl_VertexID) * {width}u;')
    for offset in range(3, width, 3):
        old = f'({address} + {4 * offset}u) >> 2u'
        assert body.count(old) == 1
        body = body.replace(old, f'{base} + {offset}u')
    assert not re.search(rf'\b{address}\b', body)
    return head + gate + body + '    }' + rest


def cached_skin(src, program):
    # Slot 95 is already validated against every index of this draw.
    # Zero selects the exact legacy transform for a changing pose, including
    # a pose that changed between recording the draw and the swap snapshot.
    vectors, outputs = SKIN_BLOCKS[program[0]][2::2]
    start = src.index('precise float3 nxPosition =')
    end = src.index(outputs[-1], start) + len(outputs[-1])
    stride = len(vectors) * 12
    switch = 'cbuffer Shared {' in src
    if switch:
        address = 'uint nxStatic = boneMeta.w;'
        load = 'Guest.Load3(nxStatic + iVertexId * %du + %%du)' % stride
    else:
        palette = 'vk::RawBufferLoad<uint64_t>(g_PushConstants.SharedConstants + 1472u, 8)'
        address = f'uint64_t nxStatic = vk::RawBufferLoad<uint64_t>({palette} + 12304u, 8);'
        load = 'vk::RawBufferLoad<uint3>(nxStatic + iVertexId * %du + %%du, 4)' % stride
    direct = [f'precise float3 nx{tag} = asfloat({load % (i * 12)});'
              for i, tag in enumerate('PNT'[:len(vectors)])]
    # The verified TU3 skin block consumes these packed operands only
    # on a late miss. Leave UVs and SupDel live for both paths. In
    # particular, do not unpack two signed normals on a baked P/N/T hit.
    before = src[:start]
    moving = []
    for i, reg in enumerate(vectors):
        op = 'nxDecodeNormal' if i else 'asfloat'
        line, = re.findall(rf'^\s*({reg}\.xyz = \({op}\([^\n]+;)$', before, re.M)
        assert 'packed' in line and before.count(line) == 1
        before = before.replace(line, '')
        moving.append(line)
        # These scratch registers are dead after skinning. If a later
        # instruction reuses one, prove each component overwritten first.
        unseen = set('xyz')
        for use in re.findall(rf'^.*\b{reg}\b.*$', src[end:], re.M):
            lhs, _, rhs = use.partition(' = ')
            for lane in re.findall(rf'\b{reg}\b(?:\.([xyzw]+))?', rhs):
                assert not unseen.intersection(lane or 'xyzw'), (program, reg, use)
            write = re.fullmatch(rf'\s*{reg}\.([xyzw]+)', lhs)
            if write:
                unseen.difference_update(write[1])
            if not unseen:
                break
    lines = [address, '[branch] if (nxStatic != 0u)', '{', *direct, *outputs, '}', 'else', '{',
             *moving, src[start:end], '}']
    return before + '\n\t'.join(lines) + src[end:]


def middle_fog(src, dual, gray=False):
    # The source box is in the same space as the position used for fog.
    # Keep the original z,x,y sum of squares, sqrt and the ordered ramp.
    decl, body = src.split('void main(')
    # Both middle programs require a bounded projection and a bitwise
    # identity viewport (including signed zero offsets). The parent
    # program still applies nonzero half-pixel offsets and reflections.
    transform = '\toPos.xy = oPos.xy * g_NdcTransform.xy + g_NdcTransform.zw * oPos.w;\n'
    assert body.count(transform) == 1 and body.count('g_NdcTransform') == 2
    body = body.replace(transform, '')
    camera = ('regs[16]' if 'cbuffer Registers {' in decl else
              'vk::RawBufferLoad<float4>(g_PushConstants.VertexShaderConstants + 256, 0x10)')
    assert decl.count(f'#define CamPos {camera}\n') == 1
    delta, position, out = ('r0', 'r7.xyz', 'r4') if dual else ('r4', 'r2.yzw', 'r6')
    distance = f'{delta}.xyz = -{position} + CamPos.xyz;\n\t\tr0.x = nxLengthSq3({delta}.zxy);'
    if not dual:
        distance += '\n\t\tnxCameraSq = r0.x;'
    ramp = fog_ramps('r0.x', out, colored=True).lstrip()
    assert body.count(ramp) == body.count(distance) == 1
    assert body.split(ramp)[0].rstrip().endswith(distance)
    # Compact native geometry does not read the guest vertex elements.
    # The CPU writes these four uniform fog differences into row 104.
    uniform = 'cbuffer Shared {' in decl
    fog = ('asfloat(sc[104])' if uniform else
           'vk::RawBufferLoad<float4>(g_PushConstants.SharedConstants + 1664, 0x10)')
    middle = f"""precise float nxD = sqrt(abs(r0.x));
    precise float nxY = (nxD + -FogNearMiddleFar.y) * FogNMFdist.y;
    precise float4 nxDelta = {fog};
    {out}.xyz = nxY * nxDelta.xyz + FogMiddleCol.xyz;
    {out}.w = nxY * nxDelta.w + FogNearMiddleFar.w;"""
    body = body.replace(ramp, middle)
    if not dual:
        # The same bounds used for middle fog prove positive distance.
        # The packed normal has no negative zeros. Its W term is zero.
        before = 'rsqrt(select(nxCameraSq > 0.0, nxCameraSq, 1.0))'
        assert body.count(before) == 1
        body = body.replace(before, 'rsqrt(nxCameraSq)')
        normal = ('r4.xyzw = float4(0.0, 0.0, r8.z, 0.0);\n\t'
                  'r4.xyzw = float4(0.0, r8.y, 0.0, 0.0) + r4.xyzw;\n\t'
                  'r4.xyzw = float4(r8.x, 0.0, 0.0, 0.0) + r4.xyzw;\n\t'
                  'r0.x = nxLengthSq4(r4.wzxy);')
        assert body.count(normal) == 1
        body = body.replace(normal, 'r4.y = r8.y;\n\tr0.x = nxLengthSq3(r8.zxy);')
    if gray:
        assert not dual
        # At least one nonzero normalized integer has magnitude >= 1/1023.
        # Its square and the accumulated length are normal finite numbers.
        rsq = 'rsqrt(select(r0.x > 0.0, r0.x, 1.0))'
        assert body.count(rsq) == 1
        body = body.replace(rsq, 'rsqrt(r0.x)')
        # Both ambient RGB triplets are individually uniform. Compute
        # one channel with the original multiply and add before lighting.
        ambient = 'r7.xyz = (r0.xxx * AmbientLightP2.xyz) + AmbientLightP1.xyz;'
        assert body.count(ambient) == 1
        body = body.replace(ambient, 'r7.xyz = ((r0.x * AmbientLightP2.x) + AmbientLightP1.x).xxx;')
    if not dual:
        # Both signs of zero fail the dot test and log2 sees abs().
        body, count = re.subn(r'(nxProduct1_[0-3]\.z) \+ 0\.0;\n\t\tnxBase = r0\.x;',
                              r'\1;\n\t\tnxBase = r0.x;', body)
        assert count == 4
    if dual:
        # Shorten the live range of the packed color across projection.
        # Both statements only depend on the vertex word and c66.
        start = body.index('\tr1.xyzw = (vfetchNormalize(')
        scale = '\tr1.xyzw = (r1.wxyz * VcolMultiple.wxyz);\n'
        read = body[start:body.index('\n', start)+1]
        assert body.count(read) == body.count(scale) == 1
        body = body.replace(read, '').replace(scale, '')
        at = body.index('\tps = (AmbientLight.w * r1.x);')
        assert not re.search(r'\br1\b', body[start:at])
        body = body[:at] + read + scale + body[at:]
    return decl + 'void main(' + body


def planar_light(src, vs):
    # TU3 mulz returns positive zero when either factor is tiny, even
    # for a non-finite other factor. Preserve the original reduction
    # order. The tangent shaders use xyz for diffuse and zxy for specular.
    assert vs in PLANAR_SKIN and src.count('DirLightVec(3)') == 2
    for n in range(2):
        p = f'nxProduct{n}_3'
        tangent = not n and vs in (0x7d7b9634653fdb27, 0xc0a01b9997dac5c8)
        order = 'xyz' if tangent else 'zxy'
        line, = (s for s in src.splitlines() if f'precise float3 {p} =' in s)
        assert f'* -DirLightVec(3).{order}' in line
        old = f'{p}.x + {p}.y + {p}.z'
        assert src.count(old) == 1 and src.count(p) == 4
        lane = 'z' if tangent else 'x'
        src = src.replace(old, old.replace(f'{p}.{lane}', '0.0'))
    return src


def geometry_vertex(src, program, three, mode=VertexMode.FULL, *, rigid=True):
    assert program in GEOMETRY and (three, mode) in geometry_modes(program)
    if mode == VertexMode.PLANAR_LIGHT:
        full = geometry_vertex(src, program, three, VertexMode.DIRECTIONAL_FULL, rigid=rigid)
        return planar_light(full, program[0])
    if mode.middle_base is not None:
        original = geometry_vertex(src, program, three, mode.middle_base)
        result = middle_fog(original, program == DUAL_UV, mode.gray_ambient)
        if mode.native_uv:
            # Stable 28-byte stream converted by StaticUV. The UV2 output
            # is absent and its raw half pair already equals UV0.
            assert program[0] == 0x736d6a13f0311afd and 'oTexCoord1.xy = r5.yx;' not in result
            decl, body = result.split('void main(')
            assert body.count('in uint3 packed1 : TEXCOORD1') == 1
            body = body.replace('in uint3 packed1 : TEXCOORD1', 'in uint2 packed1 : TEXCOORD1')
            swap = 'nxFetchSwap' if 'cbuffer Shared {' in decl else 'memExportSwap32'
            for i, component in enumerate('xyzwxyz'):
                name = f'packed{i//4}.{component}'
                op = 2 if i < 4 else 1
                old = f'{swap}({name}, {op}u)'
                assert body.count(old) == (1 if op == 2 else 2)
                body = body.replace(old, name)
            third = 'r5.xy = (f16tof32(uint2(packed1.z, packed1.z >> 16)).yx * exp2(float(0)));'
            assert body.count(third) == 1 and body.count('packed1.z') == 2
            assert body.index('r4.xy = (f16tof32(uint2(packed1.x,') < body.index(third)
            result = decl + 'void main(' + body.replace(third, 'r5.xy = r4.yx;')
        if not mode.light_pair(three):
            return result
        # Only this two-slot variant reads a compact copy of the live lamps.
        # The two predicates and every arithmetic operation stay in TU3 order.
        assert program[0] == 0x736d6a13f0311afd
        decl, body = result.split('void main(')
        uniform = 'cbuffer Shared {' in decl
        for i in range(2):
            assert body.count(f'if ((g_Booleans(0) & {512 << i}u) != 0)') == 1
            for j, (field, count) in enumerate((('Pos', 2), ('Col', 1), ('Att', 3))):
                row = 96 + i*3 + j
                value = (f'asfloat(sc[{row}])' if uniform else
                         f'vk::RawBufferLoad<float4>(g_PushConstants.SharedConstants + {16*row}, 0x10)')
                field = f'PointLight{field}({i})'
                assert body.count(field) == count, (field, body.count(field))
                body = body.replace(field, value)
        return decl + 'void main(' + body
    if mode.projected_base is not None:
        assert program == DUAL_UV and not three
        original = geometry_vertex(src, program, False, mode.projected_base)
        decl, body = original.split('void main(')
        index = '(8 + min(INDEX, 247))'
        row = (f'regs[{index}]' if 'cbuffer Registers {' in decl else
               f'vk::RawBufferLoad<float4>(g_PushConstants.VertexShaderConstants + {index} * 16, 0x10)')
        assert decl.count(f'#define ShadowMat_WLPB(INDEX) select((INDEX) < 248, {row}, 0.0)') == 1
        assert body.count('r7.xyz = (asfloat(uint3(') == 1
        assert body.count('WorldViewProj(3).xyzw') == 1
        assert body.count('ShadowMat_WLPB(3).xyzw') == int(not mode.paired)
        assert body.count('if (((g_Booleans(0) & 1u) != 0) == true)') == int(not mode.paired)
        return decl + 'void main(' + bounded_projection(body, program[0])
    if mode.uv_base is not None:
        original = geometry_vertex(src, program, three, mode.uv_base)
        stores = 'oTexCoord1.xy = r5.yx;\n\toTexCoord1.z = 0.0;\n\toTexCoord1.w = 0.0;'
        assert original.count(stores) == 1
        # The UV pair already passed the per-vertex finite and -0 test.
        # Preserve the source swizzle and the independent second pair.
        uv = 'r1.zw = max(r4.xy, r4.xy);'
        assert original.count(uv) == 1
        return original.replace(stores, '').replace(uv, 'r1.zw = r4.xy;')
    if mode.view_base is not None:
        return bounded_view(geometry_vertex(src, program, three, mode.view_base), program[0])
    if mode == VertexMode.RIGID:
        # Five words and three pairs of halves. SkinStream::packRigid
        # already converted these exact fields. Keep the full D7 lighting,
        # all predicate bits and every output component.
        assert rigid and not program[3] and program[0] == 0xd7a4920fb48702d3
        full = geometry_vertex(src, program, three)
        decl, body = full.split('void main(')
        swap = 'nxFetchSwap' if 'cbuffer Shared {' in decl else 'memExportSwap32'
        for i, component in enumerate('xyzwxyzw'):
            name = f'packed{i//4}.{component}'
            op = 1 if 4 <= i < 7 else 2
            old = f'{swap}({name}, {op}u)'
            assert body.count(old) == (2 if op == 1 else 1)
            body = body.replace(old, name)
        assert f'{swap}(packed' not in body and body.count('g_Booleans(0) & 256u') == 1
        return decl + 'void main(' + body
    if program in STATIC_DEPTH:
        src = static_depth(src, program)
    elif program in COLOR_STRIPS:
        src = color_strip(src, program)
    elif program != SKIN_DEPTH:
        dynamic = rigid and program[0] == 0xd7a4920fb48702d3 and mode == VertexMode.FULL
        src = lighting_source(src, program, three, dynamic)
        if dynamic:
            assert src.count('g_Booleans(0) & 256u') == 1 and geometry_stride(program) == 32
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
            # std140 still packs 48 bytes per joint. A single dynamic
            # address now feeds all three rows using constant LDC offsets.
            decl += '[[vk::binding(3)]] cbuffer Palette { uint4 boneRow[256][3]; uint4 boneMeta; };\n'
            row = 'asfloat(boneRow[{joint}][{lane}])'
            limit, second_limit = 'boneMeta.x', 'boneMeta.y'
        else:
            addr = 'vk::RawBufferLoad<uint64_t>(g_PushConstants.SharedConstants + 1472u, 8)'
            row = f'vk::RawBufferLoad<float4>({addr} + 16u * (3u * {{joint}} + {{lane}}u), 16)'
            limit = f'vk::RawBufferLoad<uint>({addr} + 12288u, 4)'
            second_limit = f'vk::RawBufferLoad<uint>({addr} + 12292u, 4)'
        main = skin_block(main, program, first, row, limit, second_limit)
        assert 'vfetchRaw(vfetchIndex, 94,' not in main
    main = geometry_stream(decl, main, program)
    if 'nxDecodeNormal(' in main:
        decl += PACKED_NORMAL
    shader = decl + 'void main(' + main
    result = vertex_mode(shader, program[0], mode)
    if not mode.fog and (program in LIGHT_PROGRAMS or program in COLOR_STRIPS):
        result = fog_selection(result, program[0])
    if program[1] in JOINT_SHADOW and (mode == VertexMode.DIRECTIONAL_FULL or mode.fog):
        check_joint_output(result, program)
    if program[0] in ZERO_DETAIL_ALPHA.values():
        check_detail_alpha(result)
    if mode in (VertexMode.FULL, VertexMode.PAIRED) or mode.points == 1:
        result = group_mesh_lights(result, program[0])
    return cached_skin(result, program) if program[3] else result


def check_byte_palette(src, joint, stride, lanes='xyzw'):
    """Prove that all slot-94 rows can only address the first 256 matrices."""
    assert lanes in ('xyzw', 'xy', 'yz')
    body = src.split('void main(', 1)[1]
    source = 'xyzw'[:len(lanes)]
    load = (f'{joint}.{lanes} = vfetchRaw(vfetchIndex, 95, {stride}, 3, 6, '
            f'false, true, 0, false).{source};')
    count = 3 * len(lanes)
    assert body.count(load) == 1 and body.count('vfetchRaw(vfetchIndex, 94,') == count
    assert body.count('vfetchRaw(') == body.count('vfetchRaw(vfetchIndex, 95,') + count
    # No branches or other instructions may redefine the joint register
    # between the unsigned byte fetch and the last matrix row.
    rows = set()
    component = None
    for line in body.split(load, 1)[1].strip().splitlines():
        line = line.strip()
        if line.startswith('vfetchIndex = '):
            component = line.removeprefix('vfetchIndex = ').removesuffix(';')
            continue
        assert not line.startswith(joint + '.')
        if re.fullmatch(r'r\d+\.[xyzw]+ = (?:[01]\.0|vfetchRaw\(vfetchIndex, 95, [\w, ]+\)\.[xyzw]+);', line):
            continue
        row = re.fullmatch(r'r\d+\.xyzw = vfetchRaw\(vfetchIndex, 94, 12, ([048]), '
                           r'38, false, true, 0, false\)\.xyzw;', line)
        assert row and component in {f'{joint}.{c}' for c in lanes}, line
        rows.add((component, row[1]))
        if len(rows) == count:
            return
    raise AssertionError('incomplete byte-indexed palette')


# stride in dwords, joint register, dot count, rows per group, exact TU3 block
PALETTE_ROWS = {
    'afdeef7a3efc0620_vs': (8, 'r2', 24, 1, 0xb3912c54863bff45),
    'd703ead1be6fb8ea_vs': (11, 'r1', 36, 6, 0x15df51a27931bd04),
}


def palette_rows(src, name):
    """Use each group of matrix rows before fetching the next one."""
    stride, joint, count, group, expected = PALETTE_ROWS[name]
    check_byte_palette(src, joint, stride)
    header, main = src.split('void main(', 1)
    lines = main.splitlines(True)
    loads = [i for i, line in enumerate(lines) if 'vfetchRaw(vfetchIndex, 94,' in line]
    start, end = loads[0] - 1, loads[-1] + 1
    assert source_key(''.join(lines[start:end + count])) == expected, name
    rows = [lines[i].strip().split('.', 1)[0] for i in loads]
    assert len(set(rows)) == 12 and 'nxDot' not in src
    # A destination can alias a matrix row. Keep all writes at the original
    # boundary and require each dot to read the same inputs as before.
    writes, pending = [], {}
    for k, line in enumerate(lines[end:end + count]):
        dot = re.fullmatch(r'\t(r\d+\.[xyzw]) = (dotz\((r\d+)\.wzxy, (r\d+)\.wzxy\));\n', line)
        assert dot and dot[3] not in rows and dot[4] in rows
        assert not any(w.split('.', 1)[0] in (dot[3], dot[4]) for w in writes)
        writes.append(dot[1])
        limit = rows.index(dot[4]) // group * group + group - 1
        pending.setdefault(loads[limit], []).append(f'\tprecise float nxDot{k} = {dot[2]};\n')
    for i, values in pending.items():
        lines[i] += ''.join(values)
    lines[end:end + count] = [f'\t{dest} = nxDot{k};\n' for k, dest in enumerate(writes)]
    return header + 'void main(' + ''.join(lines)


def geometry_table(lines, embed):
    # RunCreateShader stores one skin profile per vertex shader. The
    # primary and alternate fragment IDs are checked on each draw.
    skins = [vs for vs, ps, flags, skinned in GEOMETRY if skinned]
    assert len(skins) == len(set(skins))
    lines.append('#include "packaging/switch/lighting_vertex.h"')
    for name, (stride, joint, *_) in PALETTE_ROWS.items():
        raw = (OUT / 'hlsl' / f'{name}.hlsl').read_text()
        check_byte_palette(raw, joint, stride)
        lowered = palette_rows(lower_game(raw, 'vs'), name)
        assert (OUT / 'nx' / f'{name}.hlsl').read_text() == lowered
        lines.append(f'static_assert(ng2::nx::GeometryVertex::bytePalette(0x{name[:-3]}ULL));')
    for vs, joint, stride, lanes in [(0x731438f38b9c283a, 'r1', 9, 'xy'),
                                    (0xd03a50e8a124940e, 'r0', 8, 'yz')]:
        for path in ('hlsl', 'nx'):
            check_byte_palette((OUT / path / f'{vs:016x}_vs.hlsl').read_text(), joint, stride, lanes)
        lines.append(f'static_assert(ng2::nx::GeometryVertex::bytePalette({vs:#x}ULL));')
    for program in LIGHT_PROGRAMS:
        vs = program[0]
        expected = str(vs in DIFFUSE_ONLY).lower()
        lines.append(f'static_assert(ng2::nx::DirectionalLight::diffuseOnly({vs:#x}ULL) == {expected});')
    for vs in [INSTANCE_HASH] + [g[0] for g in LIGHT_PROGRAMS]:
        first, hemi, ambient = projection_profile(vs)
        cfg = f'ng2::nx::ProjectionLight::profile({vs:#x}ULL)'
        lines.append(f'static_assert({cfg}.packedShadow() == {str(vs in MESH_POINTS).lower()});')
        lines.append(f'static_assert({cfg}.first == {first} && {cfg}.ambient == {str(ambient).lower()} && '
                     f'{cfg}.hemi == ng2::nx::ProjectionLight::Hemisphere::{hemi});')
    lines.append('static_assert(ng2::nx::DepthProjection::first == 29);')
    lines.append(f'static_assert(ng2::nx::GeometryVertex::depth == {SKIN_DEPTH[0]:#x}ULL);')
    lines.append(f'static_assert(ng2::nx::GeometryVertex::dualUV == {DUAL_UV[0]:#x}ULL);')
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
    lines.append(f'static_assert(ng2::nx::GeometryVertex::planarOffset == {2 * VertexMode.PLANAR_LIGHT});')
    for mode in VertexMode:
        if mode.points is not None:
            args = f'{str(mode.paired).lower()}, {2 if mode.dark else mode.points}'
            lines.append(f'static_assert(ng2::nx::GeometryVertex::pointOffset({args}) == {2 * int(mode)});')
    lines.append(f'static_assert(ng2::nx::GeometryVertex::curveOffset == {2 * VertexMode.CURVE});')
    lines.append(f'static_assert(ng2::nx::GeometryVertex::curveFullOffset == {2 * VertexMode.CURVE_FULL});')
    lines.append(f'static_assert(ng2::nx::GeometryVertex::rigidOffset == {2 * VertexMode.RIGID});')
    for mode in VertexMode:
        if mode.view_base is not None:
            args = f'{str(mode.paired).lower()}, {str(mode.view_base.curve).lower()}'
            lines.append(f'static_assert(ng2::nx::GeometryVertex::viewOffset({args}) == {2 * int(mode)});')
        if mode.uv_base is not None:
            args = f'{str(mode.paired).lower()}, {str(mode.uv_base.view_base.curve).lower()}'
            lines.append(f'static_assert(ng2::nx::GeometryVertex::uvOffset({args}) == {2 * int(mode)});')
        if mode.middle_base is not None:
            base = 2 * int(mode.middle_base)
            offset = 'nativeOffset' if mode.native_uv else 'grayOffset' if mode.gray_ambient else 'middleOffset'
            lines.append(f'static_assert(ng2::nx::GeometryVertex::{offset}({base}) == {2 * int(mode)});')
        if mode.projected_base is not None:
            flag = str(mode.paired).lower()
            lines.append(f'static_assert(ng2::nx::GeometryVertex::projectedOffset({flag}) == {2 * int(mode)});')
    lines.append(f'static_assert(ng2::nx::GeometryVertex::variants == {2 * len(VertexMode)});')
    items = []
    lines.append('static constexpr ng2::nx::GeometryVertex::ExtraPixel dualPixels[] = {')
    for ps, paired in DUAL_PIXELS.items():
        lines.append(f'{{{ps:#x}ULL, {str(paired).lower()}}},')
    lines.append('{}};')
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
        extra = ', dualPixels' if program == DUAL_UV else ''
        items.append(f'{{{vs:#x}ULL, {ps:#x}ULL, {alt:#x}ULL, {geometry_stride(program)}, '
                     f'{{{", ".join(codes)}}}, {str(matrix).lower()}, {pair_mask}, {COLOR_MASK.get(program, 0):#x}{extra}}}')
    lines.append('extern const ng2::nx::GeometryVertex g_ng2Geometry[] = {' + ',\n'.join(items) + '};')
    lines.append(f'static_assert(ng2::nx::GeometryVertex::count == {len(items)});')


def check_geometry(text, program, mode=VertexMode.FULL, three=False):
    native = mode.native_uv
    lamps = mode.light_pair(three)
    fog = mode.middle_base is not None
    if fog:
        mode = mode.middle_base
    if mode.uv_base is not None:
        assert program[0] == 0x736d6a13f0311afd and 'out_var_TEXCOORD1;' not in text
        expected = LIGHT_OUTPUTS[program[1]] - ({1, 7} if mode.paired else {1})
        locations = set(map(int, re.findall(r'layout\(location = (\d+)\) out vec4', text)))
        assert locations == expected
        for name in SHARED_DETAIL:
            if name.endswith('_shadow_ps') == mode.paired:
                continue
            fragment = (OUT/'nx'/('unorm_' + name + '.glsl')).read_text()
            used = set(map(int, re.findall(r'layout\(location = (\d+)\) in vec4', fragment)))
            assert used and used <= locations, name
    elif mode.paired:
        # A paired vertex shader may be attached only to its primary
        # non-shadow PS or to the material variants of this pair.
        assert 'out_var_TEXCOORD7' not in text
        assert ((program in LIGHT_PROGRAMS and sum(not m.curve and m.points is None
                                                  and m not in (VertexMode.RIGID, VertexMode.PLANAR_LIGHT)
                                                  and m.view_base is None and m.uv_base is None and m.middle_base is None
                                                  for _, m in geometry_modes(program)) in (10, 12)) or
                (program in COLOR_STRIPS and len(geometry_modes(program)) == (8 if program == DUAL_UV else 2)))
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
    check_shared_reads(text, 'geometry', fetch=False, fog=fog, lamps=lamps)
    locations = (4, 2) if native else geometry_inputs(program)
    vin = ','.join(str(i) for i in range(len(locations)))
    ubo = 'd' if program[3] else '5'
    storage = '8000' if program[3] else '0'
    assert f'ubo={ubo} ssbo={storage} tex=0 texb= vin={vin}\n' in text
    if program[3]:
        assert 'Palette.boneMeta.w' in text and 'gl_VertexID' in text and 'Guest.' in text
        baked, dynamic = text.split('if (Palette.boneMeta.w != 0u)', 1)
        assert 'bitfieldExtract(' not in baked and 'Palette.boneRow[' not in baked
        if program != SKIN_DEPTH:
            assert 'bitfieldExtract(' in dynamic.split('else', 1)[1]
    else:
        assert 'Guest' not in text
    assert re.findall(r'layout\(location = (\d+)\) in (\w+) ', text) == [
        (str(i), 'uint' if width == 1 else f'uvec{width}') for i, width in enumerate(locations)]
    if program[3]:
        assert 'uvec4 boneRow[256][3];\n    uvec4 boneMeta;' in text
        # Keep each joint ID test after the three matching loads and the
        # entire second transform inside the exact nonzero-weight branch.
        # A float comparison would also skip NaN weights.
        text = re.sub(r'^    ', '', text, flags=re.M)
        guard = re.search(r'^    if \(\(floatBitsToUint\(\w+\.[yz]\) << 1u\) != 0u\)\n    \{\n'
                          r'(.*?)^    \}', text, re.M | re.S)
        assert guard and text.count('Palette.boneRow[') == 6
        indices = ('(param_var_packed0.w >> 24u)', '((param_var_packed0.w >> 16u) & 255u)')
        for part, index in zip((text[:guard.start()], guard[1]), indices):
            test = f'if ({index} < Palette.boneMeta.x)'
            if program[0] in SECOND_JOINT_RUN:
                test = f'if (({index} != Palette.boneMeta.x) && ({index} < Palette.boneMeta.y))'
            before, after = part.split(test)
            rows = [line for line in before.splitlines() if 'Palette.boneRow[' in line]
            assert len(rows) == 3 and all(f'Palette.boneRow[{index[1:-1]}][{i}]' in line
                                          for i, line in enumerate(rows))
            assert after.lstrip().startswith('{') and '    else' in after
    if program == DUAL_UV:
        for ps, paired in DUAL_PIXELS.items():
            if paired != mode.paired:
                continue
            name = f'{ps:016x}_ps'
            for suffix in ('.glsl', '.alpha.glsl'):
                fragment = (OUT/'nx'/(name+suffix)).read_text()
                check_inputs(fragment, name)
                used = set(map(int, re.findall(r'layout\(location = (\d+)\) in vec4', fragment)))
                assert used == ({0, 8, 9} if paired else {0, 7, 8, 9}), name
    if program[0] in LIGHT_ALTERNATES and mode.uv_base is None:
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


def check_shared_reads(glsl, name, *, fetch=True, fog=False, lamps=False):
    """Fail closed on changes to binding 2 in a compact draw program."""
    indices = re.findall(r"\bShared\.sc\[(\d+)u?\]", glsl)
    if (glsl.count("binding = 2,") != 1 or glsl.count("uvec4 sc[110];") != 1 or
            glsl.count("} Shared;") != 1 or
            len(re.findall(r"\bShared\b", glsl)) != 1 + len(indices)):
        raise ValueError(f"{name}: unverified shared binding or dynamic index")
    if lamps and (not fog or any(str(i) not in indices for i in range(96, 102))):
        raise ValueError(f"{name}: missing light pair")
    if fog and (fetch or '104' not in indices):
        raise ValueError(f"{name}: missing native fog row")
    for index in indices:
        if (fog and index == '104') or (lamps and 96 <= int(index) < 102):
            continue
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
    if name == "copy_7e3_unorm_ps":
        include = '#include "copy_7e3_ps.hlsl"'
        assert src.splitlines() == ['#define NG2_NX_7E3_UNORM', include]
        src = src.replace(include, (ROOT/'src/gpu/shaders/copy_7e3_ps.hlsl').read_text())
        name = "copy_7e3_ps"
    if name in ("copy_7e3_ps", "copy_7e3_ms_ps"):
        # Keep the rounding before averaging. A filtered sample would
        # not have the input precision required by the fast path.
        load = ("Round7e3(source.Load(texel, i))" if name == "copy_7e3_ms_ps" else
                "Round7e3(g_Texture2DDescriptorHeap[g_PushConstants.TextureIndex].Load(int3(texel, 0)))")
        assert src.count(load) == src.count('Round7e3(') == 1
        assert src.count('#include "float7e3.hlsli"') == 1
        src = "#define NG2_NX_FP16_7E3\n" + src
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
MODULATE_PS = 0x91c2a24292abb82d
GREATER_PIXELS = (0x3fbfe20cd1cca7f5, 0x6f7368cce12b52a9, 0x8c68b792aaddd9f8, 0xc7f64b7edffa560e, MODULATE_PS)
GREATER_NAMES = tuple(f'{p:016x}_ps' for p in GREATER_PIXELS)


# Adjacent TU3 world-space quads share the texture and fog constants.
# Pass each instance's original c20 to the pixel shader without interpolation.
PARTICLE_VS = 'c28f5e6d180958a2_vs'
STRIP_NO_FOG = ('192d3813b5783765_vs', GREATER_NAMES[2])
PARTICLE_KEYS = {PARTICLE_VS: 0x21ace7f331147703, '3fbfe20cd1cca7f5_ps': 0x74ef6687ddbda201,
                 '6f7368cce12b52a9_ps': 0x0e4d51ec0ae97d8b,
                 STRIP_NO_FOG[0]: 0xa733d0f8150565ac, STRIP_NO_FOG[1]: 0xeaaf39e704273729}
FADE_QUAD = 'fade_' + PARTICLE_VS
FADE_BATCH = 'fade_batch_' + PARTICLE_VS
FADE_STRIP = 'fade_' + STRIP_NO_FOG[0]
FADE_VERTICES = {FADE_QUAD: PARTICLE_VS, FADE_BATCH: PARTICLE_VS, FADE_STRIP: STRIP_NO_FOG[0]}
PARTICLE_SINGLE = {'unorm_' + ps: ps for ps in GREATER_NAMES[:2]}
PARTICLE_BATCH = {'unorm_batch_' + ps: ps for ps in GREATER_NAMES[:2]}
PARTICLE_UNORM = PARTICLE_SINGLE | PARTICLE_BATCH
QUAD_COLOR, QUAD_TINT, QUAD_BATCH_COLOR, QUAD_BATCH_TINT = (
    tag + PARTICLE_VS for tag in ('quad_color_', 'quad_tint_', 'quad_batch_color_', 'quad_batch_tint_'))
QUAD_VERTICES = {QUAD_COLOR: FADE_QUAD, QUAD_TINT: None, QUAD_BATCH_COLOR: FADE_BATCH, QUAD_BATCH_TINT: PARTICLE_VS}
STRIP_PLAIN, STRIP_FADE, STRIP_TINT = (tag + STRIP_NO_FOG[0] for tag in ('strip_plain_', 'strip_fade_', 'strip_tint_'))
STRIP_VERTICES = {STRIP_PLAIN: STRIP_NO_FOG[0], STRIP_FADE: FADE_STRIP, STRIP_TINT: None}
LIT_STRIP_VS = f'{LIT_STRIP_LAYOUT[0]:016x}_vs'
LIT_STRIP = 'strip_lit_' + LIT_STRIP_VS
BOUNDED_STRIP = 'strip_lights_' + LIT_STRIP_VS
STRIP_STREAMS = (*STRIP_VERTICES, LIT_STRIP, BOUNDED_STRIP)
PARTICLE_PROGRAMS = ({name: name for name in PARTICLE_KEYS} | FADE_VERTICES | PARTICLE_UNORM |
                     dict.fromkeys(QUAD_VERTICES, PARTICLE_VS) | dict.fromkeys(STRIP_VERTICES, STRIP_NO_FOG[0]) |
                     {LIT_STRIP: LIT_STRIP_VS, BOUNDED_STRIP: LIT_STRIP_VS})
PARTICLE_INSTANCED = (PARTICLE_VS, FADE_BATCH, QUAD_BATCH_COLOR, QUAD_BATCH_TINT)
PARTICLE_RAMPS = {
    QUAD_COLOR: 0x53a1ef5b2d5f12cc, QUAD_TINT: 0x902a7a776591031d,
    QUAD_BATCH_COLOR: 0x53a1ef5b2d5f12cc, QUAD_BATCH_TINT: 0x902a7a776591031d,
    STRIP_FADE: 0xe02b40ea9c1c22e4, STRIP_TINT: 0x7ff566120a843d04,
    BOUNDED_STRIP: 0xea3014923fdb0524,
}
RAMP_PARTICLES = {'ramp_' + key: key for key in PARTICLE_RAMPS}
PARTICLE_PROGRAMS.update({key: PARTICLE_PROGRAMS[base] for key, base in RAMP_PARTICLES.items()})
VIEW_PARTICLE = '0cb02484ca8c4f77_vs'
PARTICLE_PROGRAMS[VIEW_PARTICLE] = VIEW_PARTICLE
PAIRED_FADE = 'paired_' + GREATER_NAMES[0]
PARTICLE_PROGRAMS[PAIRED_FADE] = GREATER_NAMES[0]
# Separate variants for read-only depth. Keep the unqualified programs
# for every depth/stencil-writing or multisampled pipeline.
EARLY_QUADS = {'early_' + k: k for k in PARTICLE_UNORM}
PARTICLE_PROGRAMS.update({k: PARTICLE_UNORM[v] for k, v in EARLY_QUADS.items()})
# Preserve derivatives, texture reads and submission order. These extra
# programs only execute with a read-only single-sample depth attachment.
EARLY_EFFECTS = {'early_' + k: k for k in (*GREATER_NAMES[2:], DISTORT_PS)}
MASKED_DISTORT = 'masked_' + DISTORT_PS
EARLY_EFFECTS[MASKED_DISTORT] = DISTORT_PS
# Mixed min/mag filters require the normal, derivative-dependent
# screen lookup. Only specialize the comparison after that lookup.
GREATER_DISTORT = 'greater_' + DISTORT_PS
EARLY_EFFECTS[GREATER_DISTORT] = DISTORT_PS
PARTICLE_PROGRAMS.update(EARLY_EFFECTS)
PAIRED_TINT = 'paired_' + GREATER_NAMES[1]
PARTICLE_PROGRAMS[PAIRED_TINT] = GREATER_NAMES[1]
PAIRED_PARTICLES = (PAIRED_FADE, PAIRED_TINT)
MODULATE_BATCH = 'modulate_d22b46a919a1c50d_vs'
PARTICLE_PROGRAMS[MODULATE_BATCH] = MODULATE_BATCH[9:]
PARTICLE_INSTANCED += (VIEW_PARTICLE, MODULATE_BATCH)
EARLY_PLAIN = 'early_plain_' + STRIP_NO_FOG[1]
EARLY_STRIP_FADE = 'early_' + STRIP_NO_FOG[1]
EARLY_STRIP_TINT = 'early_c7f64b7edffa560e_ps'
PARTICLE_PROGRAMS[EARLY_PLAIN] = STRIP_NO_FOG[1]
DISTORT_STREAM = f'stream_{DISTORT_LAYOUT[0]:016x}_vs'
PARTICLE_PROGRAMS[DISTORT_STREAM] = DISTORT_STREAM[7:]
STRIP_STREAMS += (DISTORT_STREAM,)
UNORM_PLAIN = 'unorm_' + EARLY_PLAIN
PARTICLE_PROGRAMS[UNORM_PLAIN] = STRIP_NO_FOG[1]
COLORED_RAMPS = {'colored_' + key: key for key in (QUAD_TINT, QUAD_BATCH_TINT, STRIP_TINT, BOUNDED_STRIP)}
PARTICLE_PROGRAMS.update({key: PARTICLE_PROGRAMS[base] for key, base in COLORED_RAMPS.items()})
ALL_PARTICLE_RAMPS = RAMP_PARTICLES | COLORED_RAMPS
UNORM_STRIP_TINT = 'unorm_' + EARLY_STRIP_TINT
PARTICLE_PROGRAMS[UNORM_STRIP_TINT] = EARLY_EFFECTS[EARLY_STRIP_TINT]
BLACK_DISTORT = 'black_' + GREATER_DISTORT
PARTICLE_PROGRAMS[BLACK_DISTORT] = DISTORT_PS
POSITIVE_PLAIN = 'positive_' + EARLY_PLAIN
POSITIVE_TINT = 'positive_' + EARLY_STRIP_TINT
PARTICLE_PROGRAMS[POSITIVE_PLAIN] = PARTICLE_PROGRAMS[UNORM_PLAIN]
PARTICLE_PROGRAMS[POSITIVE_TINT] = PARTICLE_PROGRAMS[UNORM_STRIP_TINT]
# Only the distance-ramp vertex variants use these. The generic programs
# retain their uniform exit when the draw has fog disabled.
FOG_TINTS = {'fog_' + prefix + GREATER_NAMES[1]: prefix + GREATER_NAMES[1]
             for prefix in ('unorm_', 'unorm_batch_', 'early_unorm_', 'early_unorm_batch_', 'paired_')}
PARTICLE_PROGRAMS.update({k: PARTICLE_PROGRAMS[v] for k, v in FOG_TINTS.items()})


# These four TU3 programs use the same three consecutive fog blocks.
# c255 supplies the zero in the disabled branch (x on the quad, y on
# the strips). The guard covers the complete unmodified vertex body.
FOG_VERTICES = {
    PARTICLE_VS: PARTICLE_KEYS[PARTICLE_VS],
    STRIP_NO_FOG[0]: PARTICLE_KEYS[STRIP_NO_FOG[0]],
    '0cb02484ca8c4f77_vs': 0xa6e657eaff287b30,
    '79a2268a4f83cd72_vs': 0xb622ed170da86e2a,
}


def particle_vertex(src, name):
    assert source_key(src.split('void main(')[1]) == FOG_VERTICES[name]
    src = scene_math(src)
    enabled = 'if (((g_Booleans(0) & 2u) != 0) == true)'
    split = '\t}\n\t' + enabled + '\n\t{\n'
    start = src.index(enabled)
    fog = src[start:]
    assert fog.count(split) == 2 and fog.count('nxLengthSq3(r0.xzy)') == 1
    fog = fog.replace(split, '')
    zero = 'x' if name == PARTICLE_VS else 'y'
    # Ordered -abs(x) > 0 is false even for NaN. Both paths still
    # write all four fog components before the vertex outputs.
    disabled = enabled.replace('true', 'false')
    blank = f'r0.xyzw = -abs(r0.xxxx) > c255.{zero * 4};'
    assert fog.count(blank) == fog.count(disabled) == 1
    result = src[:start] + fog.replace(disabled, 'else').replace(blank, 'r0.xyzw = 0.0;')
    if name != VIEW_PARTICLE:
        return result
    # 16-byte particles store XYZ as three words and UV as a half pair.
    # Share the slot/endian/address calculation, keeping the two independent
    # first-word bounds checks and the original swizzles on a short stream.
    reads = """r0.yzw = vfetchRaw(vfetchIndex, 95, 4, 0, 57, false, true, 0, false).zyx;
\tr3.xy = vfetchRaw(vfetchIndex, 95, 4, 3, 31, false, true, 0, false).yx;"""
    assert result.count(reads) == 1 and result.count('vfetchRaw(vfetchIndex,') == 2
    assert 'v.xy = f16tof32(uint2(d0, d0 >> 16));' in result
    assert 'v.xyz = asfloat(uint3(d0, vfetchLoad(address + 4, endian), vfetchLoad(address + 8, endian)));' in result
    return result.replace(reads, """uint2 nxStream = g_VertexFetch(95);
    uint nxIndex = uint(int(floor(vfetchIndex))) * 4u;
    uint nxBase = (nxStream.x & 0xFFFFFFFCu) + nxIndex * 4u;
    uint nxCount = (nxStream.y >> 2u) & 0xFFFFFFu;
    uint nxEndian = nxStream.y & 3u;
    r0.yzw = 0.0;
    r3.xy = 0.0;
    if (nxIndex < nxCount)
        r0.yzw = asfloat(uint3(vfetchLoad(nxBase + 8u, nxEndian), vfetchLoad(nxBase + 4u, nxEndian),
                               vfetchLoad(nxBase, nxEndian))) * exp2(float(0));
    if (nxIndex + 3u < nxCount) {
        uint pair = vfetchLoad(nxBase + 12u, nxEndian);
        r3.xy = f16tof32(uint2(pair >> 16u, pair)) * exp2(float(0));
    }""")


def particle_alpha_first(body, fixed=False):
    # All five programs sample once. The alpha chain reads no RGB result,
    # and the remaining instructions have no derivatives or side effects.
    # Keep the texture fetch and every mulz in their original precision.
    key = source_key(body)
    if key == 0x370a3426c7167c00:
        # 91c2 multiplies a single texture sample by interpolated color.
        # Keep both Xenos tiny-operand tests on all four lanes. Only the
        # RGB products may move after discard, never the texture fetch.
        assert not fixed and body.count('tfetch2D(') == 1
        rgba = '\toC0.xyzw = mulz(r0.xyzw, r1.xyzw);\n'
        before, test = body.split(rgba)
        compare, tail = test.split('\tmemExport(eA,')
        assert compare.startswith('\t[branch] if (g_SpecConstants()')
        assert 'if (!alphaTestPasses(oC0.w)) discard;' in compare
        return (before + '\toC0.w = mulz(r0.w, r1.w);\n' + compare +
                '\n\toC0.xyz = mulz(r0.xyz, r1.xyz);\n\tmemExport(eA,' + tail)
    assert key in (PARTICLE_KEYS[GREATER_NAMES[0]], PARTICLE_KEYS[GREATER_NAMES[1]],
                   PARTICLE_KEYS[STRIP_NO_FOG[1]], 0x5f8f42222bd2756a)
    start = body.index('\tr0.xyzw = tfetch2D(')
    test = body.index('\t[branch] if (g_SpecConstants()', start)
    end = body.index('\tmemExport(eA,', test)
    compare = body[test:end]
    assert 'if (!alphaTestPasses(oC0.w)) discard;' in compare
    if fixed:
        compare = '\tif (!(oC0.w > g_AlphaThreshold)) discard;'
    # The two fade programs write RGB immediately before the last alpha
    # operation. The two fog programs compute all RGB after writing alpha.
    if 'oC0.xyz = mulz(r0.yzw,' in body:
        rgb = body.index('\toC0.xyz =', start)
        alpha = body.index('\toC0.w =', rgb)
        return body[:rgb] + body[alpha:test] + compare + '\n' + body[rgb:alpha] + body[end:]
    rgb = body.index('\n', body.index('\toC0.w =', start)) + 1
    return body[:rgb] + compare + '\n' + body[rgb:test] + body[end:]


def particle_unorm(src, name):
    ps = PARTICLE_UNORM[name]
    if name in PARTICLE_BATCH:
        code = particle_shader(src, ps)
        color = 'iColor0'
    else:
        decl, body = src.split('void main(')
        assert source_key(body) == PARTICLE_KEYS[ps]
        assert 'case 4: return alpha > reference;' in decl and 'float reference = g_AlphaThreshold;' in decl
        code = decl + 'void main(' + particle_alpha_first(body, fixed=True)
        color = 'ColorParam'
    # ColorRegister::normalized and UnormSource guarantee finite inputs
    # in [0,1]. FMUL.FTZ handles tiny samples. Canonicalize a possible
    # negative zero just as mulz does. Batched colors are flat inputs.
    fade = ps == GREATER_NAMES[0]
    rgb = 'r0.yzw' if fade else 'r0.xyz'
    product = f'mulz({rgb}, {color}.xyz)'
    lhs = 'oC0.xyz' if fade else 'r0.xyz'
    old = f'{lhs} = {product};'
    assert code.count(old) == 1
    code = code.replace(old, f'precise float3 nxTint = {rgb} * {color}.xyz;\n\t'
                        f'{lhs} = abs(nxTint);')
    # 0 < c20.w <= 1, with a positive normal GREATER reference. A tiny
    # input alpha stays tiny. A zero opacity times infinite fog may
    # produce NaN instead of +0. Both fail the comparison.
    a, b = (color + '.w', 'r0.x') if fade else ('r0.w', color + '.w')
    dst = 'ps' if fade else 'oC0.w'
    old = f'{dst} = mulz({a}, {b});'
    assert code.count(old) == 1
    if fade:
        # A tiny fog factor multiplies a finite opacity. Its flushed
        # signed zero leaves every passing alpha unchanged. Keep the
        # negative product and subsequent addition separate.
        fog = 'oC0.w = mulz(-r0.x, r1.w) + r0.x;'
        assert code.count(fog) == 1 and old + '\n\tr0.x = ps;\n\t' + fog in code
        code = code.replace(fog, 'precise float nxFalloff = -r0.x * r1.w;\n\t'
                            'oC0.w = nxFalloff + r0.x;')
    else:
        # At zero fog the original mulz forces all three lanes to +0.
        # Test its common scalar once before computing any differences.
        # Keep the final addition even for signed zero and subnormal RGB.
        blend = 'r2.xyz = -r0.xyz + r1.xyz;\n\toC0.xyz = mulz(r2.xyz, r1.www) + r0.xyz;'
        assert code.count(blend) == 1 and 'select(or(abs(a) < asfloat(0x00800000), abs(b) < asfloat(0x00800000))' in code
        code = code.replace(blend,
            'precise float3 nxFog = (float3)0.0;\n\t'
            '[branch] if (!(abs(r1.w) < asfloat(0x00800000))) {\n\t\t'
            'r2.xyz = -r0.xyz + r1.xyz;\n\t\t'
            'nxFog = select(abs(r2.xyz) < asfloat(0x00800000), (float3)0.0, r2.xyz * r1.www);\n\t'
            '}\n\toC0.xyz = nxFog + r0.xyz;')
    return code.replace(old, f'precise float nxOpacity = {a} * {b};\n\t{dst} = nxOpacity;')


def particle_quad(src, name):
    parent = QUAD_VERTICES[name]
    code = particle_shader(src, parent) if parent else particle_vertex(src, PARTICLE_VS)
    # The CPU checks the implicit 0..3 index range and the complete
    # 32-byte endian-2 record. The original .yx cancels the half-word
    # exchange, leaving a byte swap within each half. Hardware fetches
    # the two words from the same guest range at execution time.
    fetch = ('\tvfetchIndex = r0.x;\n'
             '\tr1.zw = vfetchRaw(vfetchIndex, 95, 2, 0, 31, false, true, 0, false).yx;\n'
             '\tr1.xy = vfetchRaw(vfetchIndex, 95, 2, 1, 31, false, true, 0, false).yx;')
    assert code.count(fetch) == 1 and code.count('float4(iVertexId, 0.0, 0.0, 0.0)') == 1
    vertex = 'in uint iVertexId : SV_VertexID,'
    assert code.count(vertex) == 1 and code.count('iVertexId') == 2
    code = code.replace(vertex, vertex + '\n    [[vk::location(0)]] in uint2 packedQuad : TEXCOORD0,')
    swap = 'nxFetchSwap' if 'cbuffer Shared {' in code else 'memExportSwap32'
    return code.replace(fetch, f'''	uint nxPos = {swap}(packedQuad.x, 1u);
	uint nxUv = {swap}(packedQuad.y, 1u);
	r1.zw = f16tof32(uint2(nxPos, nxPos >> 16));
	r1.xy = f16tof32(uint2(nxUv, nxUv >> 16));''')


STRIP_DOT = """
precise float nxStripDot(float3 a, float3 b) {
    precise float3 v = nxNonzero(a, b);
    return 0.0 + v.x + v.y + v.z;
}
"""


def strip_light_products(body, bounded):
    # The transformed strip normal is arbitrary. At each color product
    # max(dot, +0) survives the Xenos tiny test iff dot >= 2^-126.
    # Keep the clamped register for later users and select positive zero
    # after multiplication, including for signed or unordered colors.
    assert body.count('float4 c255 = asfloat(uint4(0x3F800000, 0x0, 0x0, 0x0));') == 1
    tiny = 'asfloat(0x00800000)'
    for i, c in enumerate('zyx'):
        scalar = f'r1.{c}'
        color = f'DirLightCol({i}).xyz'
        op = 'nxColor' if bounded else 'mulz'
        clamp = f'{scalar} = max({scalar}, c255.y);'
        old = clamp + f'\n\t\tr5.xyz = {op}(r1.{c*3}, {color}) + r5.xyz;'
        assert body.count(old) == 1
        product = f'nxPositive * {color}'
        if bounded:
            rgb = f'select(nxPositive >= {tiny}, {product}, (float3)0.0)'
        else:
            rgb = f'select(or(abs({color}) < {tiny}, !(nxPositive >= {tiny})), (float3)0.0, {product})'
        body = body.replace(old, f'{{ precise float nxPositive = {scalar}; {clamp}\n\t\tr5.xyz = {rgb} + r5.xyz; }}')

    # Point attenuation can still produce tiny RGB in the bounded path.
    start = 'vectorResult.w = max(r0.w, c255.y);'
    end = 'r5.xyz = mulz(r1.zyx, r0.www) + r5.xyz;'
    assert body.count(start) == body.count(end) == 4
    body = body.replace(start, 'precise float nxScale = r0.w; ' + start)
    body = body.replace(end, f'r5.xyz = select(or(abs(r1.zyx) < {tiny}, !(nxScale >= {tiny})), '
                             '(float3)0.0, r1.zyx * nxScale) + r5.xyz;')
    body, n = re.subn(r'max\((r\d+\.[xyzw]), c255\.y\)', r'select(\1 > 0.0, \1, 0.0)', body)
    assert n == 8
    return body


def particle_lit_strip(src, bounded=False):
    # This exact lit strip has three directional lights, four point
    # lights, fog and no scroll. Radii, directions and colors stay live.
    assert source_key(src.split('void main(')[1]) == 0xf043841b351864f8
    check_raw_fetch(src, LIT_STRIP_VS, 0x80000000)
    decl, body = scene_math(src).split('void main(')
    bits = re.findall(r'g_Booleans\(0\) & (\d+)u', body)
    assert len(bits) == body.count('g_Booleans(') and sum(set(map(int, bits))) == 0x1fe6
    decl += DIRECTIONAL_HELPERS.split('precise float nxDot(')[0]
    body = point_directions(body, LIT_STRIP_LAYOUT[0], False)
    if bounded:
        # The lit strip uses the same c96..107 layout as skinned meshes.
        # Its flags select the full attenuation curve for all four lights.
        for index, name in ((71, 'DirLightVec'), (75, 'DirLightCol'), (96, 'PointLightPos'), (100, 'PointLightCol'), (104, 'PointLightAtt')):
            limit = 256 - index
            offset = f'({index} + min(INDEX, {limit-1}))'
            reg = (f'regs[{offset}]' if 'cbuffer Registers {' in decl else
                   f'vk::RawBufferLoad<float4>(g_PushConstants.VertexShaderConstants + {offset} * 16, 0x10)')
            assert decl.count(f'#define {name}(INDEX) select((INDEX) < {limit}, {reg}, 0.0)') == 1
        decl += POINT_HELPERS + BOUNDED_DIRECTION + BOUNDED_DOT + STRIP_DOT
        decl += DIRECTIONAL_HELPERS[DIRECTIONAL_HELPERS.index('precise float nxDot('):]
        # A tiny direction W contributes +0 before the ZXY sum. Retain
        # the order and both guest predicates, including unordered inputs.
        for i in range(3):
            old = f'dotz(r3.wzxy, -DirLightVec({i}).wzxy)'
            assert body.count(old) == 1
            body = body.replace(old, f'nxStripDot(r3.zxy, -DirLightVec({i}).zxy)')
            col = rf'mulz\((r1\.[xyz]{{3}}, DirLightCol\({i}\)\.xyz)\)'
            body, n = re.subn(col, r'nxColor(\1)', body)
            assert n == 1
        body = bounded_points(body, LIT_STRIP_LAYOUT[0], True)
    body = strip_light_products(body, bounded)
    body = body.replace('g_Booleans(0)', f'0x{LIT_STRIP_LAYOUT[2]:x}u')
    shader = decl + PACKED_NORMAL + 'void main(' + geometry_stream(decl, body, LIT_STRIP_LAYOUT)
    return fog_selection(shader, LIT_STRIP_LAYOUT[0])


def particle_row(decl, i):
    index = f'{48+i}u + 7u * iInstanceId'
    if 'cbuffer Shared {' in decl:
        return f'regs[{index}]'
    return f'vk::RawBufferLoad<float4>(g_PushConstants.VertexShaderConstants + 16u * ({index}), 16)'


def quad_transform(decl, body, batch):
    # A half converted to binary32 is zero or has magnitude at least
    # 2^-24, or is non-finite. Only zero needs the Xenos tiny-input
    # mask. QuadTransform checks all live factors except c21.y.
    world = ('WorldMtx(0)', 'WorldMtx(1)')
    projection = ('WorldViewProj(0)', 'WorldViewProj(1)')
    if batch:
        world = tuple(particle_row(decl, i) for i in (0, 1))
        projection = tuple(particle_row(decl, i) for i in (3, 4))
    start = 'r1.zw = f16tof32(uint2(nxPos, nxPos >> 16));'
    assert body.count(start) == 1
    region = body.split(start)[1].split(' + r0.zyx;', 1)[0]
    assert 'r1.xy = f16tof32(uint2(nxUv, nxUv >> 16));' in region
    assert not re.search(r'\br1(?:\.[xyzw]*[zw][xyzw]*)?\s*=(?!=)', region)
    for v, row, swizzle in (('www', world[1], 'xyz'), ('wwww', projection[1], 'xyzw'),
                            ('zzzz', projection[0], 'xyzw'), ('zzz', world[0], 'zyx')):
        source = f'mulz(r1.{v}, {row}.{swizzle})'
        assert body.count(source) == region.count(source) == 1
        mask = f'r1.{v[0]} == 0.0'
        if row == projection[0]:
            mask = f'or({mask}, bool4(false, abs({row}.y) < asfloat(0x00800000), false, false))'
        body = body.replace(source, f'select({mask}, 0.0, r1.{v} * {row}.{swizzle})')
    return body


def particle_ramp(shader, name, colored=False):
    # Keep the original distance and the dynamic enable/scroll bits. Lit
    # strips have already folded the flag in all three fog blocks.
    decl, body = shader.split('void main(')
    check_fog_registers(decl)
    start, = re.finditer(r'vectorResult\.[zw] = -FogNearMiddleFar\.w \+ c255\.[xy];', body)
    end, = re.finditer(r'r0\.xyz = mulz\(r[23]\.xyz, r0\.xxx\) \+ r[12]\.xyz;', body[start.start():])
    lo, hi = start.start(), start.start() + end.end()
    assert source_key(body[lo:hi]) == PARTICLE_RAMPS[name], name
    assert not colored or name in COLORED_RAMPS.values()
    if name in (QUAD_COLOR, QUAD_BATCH_COLOR, STRIP_FADE):
        # GeometryDraw::particleFog allows arbitrary RGB endpoints only
        # here. The disabled strip clears r0. Its sole read exports W.
        tail = body[hi:].replace('r0.xyzw = 0.0;', '')
        fade = 'oColor1.w = max(r0.w, r0.w);'
        assert tail.count(fade) == 1 and not re.search(r'\br0\b', tail.replace(fade, ''))
    body = body[:lo] + fog_ramps('r0.x', 'r0', colored=colored) + body[hi:]
    if name in QUAD_VERTICES:
        body = quad_transform(decl, body, name in PARTICLE_INSTANCED)
        # GeometryDraw::particleFog requires bit 1 on every member of
        # this batch. The distance, both ramps and the fade remain live.
        enabled = 'if (((g_Booleans(0) & 2u) != 0) == true)\n\t{'
        disabled = '\n\telse\n\t{\n\t\tr0.xyzw = 0.0;\n\t}'
        assert body.count(enabled) == body.count(disabled) == 1
        assert body.index(enabled) < body.index('precise float nxD') < body.index(disabled)
        body = body.replace(enabled, '{').replace(disabled, '')
    return decl + 'void main(' + body


def strip_color_product(shader, distortion=False):
    # AlphaGreater::stripColor checks this exact constant at draw time.
    # Before interpolation each UNORM8 lane is +0 or >= 1/255. Either
    # zero operand gives +0, so neither mulz guard changes this product.
    param, reg = ('VColParam', 200) if distortion else ('ColorParam', 201)
    decl, body = shader.split('void main(')
    assert f'float4 {param} : packoffset(c{reg});' in decl
    load = (f'regs[{reg}]' if 'cbuffer Registers {' in decl else
            f'vk::RawBufferLoad<float4>(g_PushConstants.VertexShaderConstants + {reg * 16}, 0x10)')
    assert f'#define {param} {load}\n' in decl
    fetch = ('r1.xyzw = (vfetchNormalize(uint4(packed0.w >> 8, packed0.w >> 16, packed0.w >> 24, '
             'packed0.w) & 0xFF, 8, false, false) * exp2(float(0)));')
    mul = f'mulz(r1.xyzw, {param}.xyzw)'
    assert body.count(fetch) == body.count(mul) == 1 and body.index(fetch) < body.index(mul)
    assert 'r1.' not in body.split(fetch)[1].split(mul)[0]
    return shader.replace(mul, f'r1.xyzw * {param}.xyzw')


def particle_shader(src, name):
    name = FOG_TINTS.get(name, name)
    if name == BLACK_DISTORT:
        name = GREATER_DISTORT
    if name in (UNORM_STRIP_TINT, POSITIVE_TINT):
        name = EARLY_STRIP_TINT
    if name == DISTORT_STREAM:
        # World position, BGRA8 and two halves from a verified 20-byte
        # stream. Preserve projection, phase, Scroll0 and all varyings.
        decl, body = src.split('void main(')
        assert source_key(body) == 0x90362ca6eacb8fd7
        check_raw_fetch(src, name, 0x80000000)
        # Decode the half pair immediately before its first use. Only
        # r0.z changes in between. Avoid two live floats across projection.
        pair = 'r0.xy = vfetchRaw(vfetchIndex, 95, 5, 4, 31, false, true, 0, false).yx;'
        branch = 'if (((g_Booleans(0) & 4u) != 0) == true)'
        assert body.count(pair) == body.count(branch) == 1
        body = body.replace(pair + '\n\t', '').replace(branch, pair + '\n\t' + branch)
        return strip_color_product(decl + 'void main(' + geometry_stream(decl, body, DISTORT_LAYOUT), True)
    if name in (EARLY_PLAIN, UNORM_PLAIN, POSITIVE_PLAIN):
        # Identical inputs and signed-zero handling to the plain strip.
        plain = particle_shader(src, STRIP_NO_FOG[1])
        assert plain.count('void main(') == 1
        return plain.replace('void main(', '[earlydepthstencil]\nvoid main(')
    if name == MODULATE_BATCH:
        # Retain the original fetch, endian, format, range and transform
        # operations. Only c21..24 and the raw fetch pair vary per quad.
        decl, body = src.split('void main(')
        assert source_key(body) == 0x76938d3a5636fe3f
        assert 'float4 WorldViewProj[4] : packoffset(c21);' in decl
        start = decl.index('float4 vfetchRaw(')
        end = decl.index('\n}', start) + 2
        fetch = decl[start:end]
        assert fetch.count('uint2 constant = g_VertexFetch(fetchConstant);') == 1
        fetch = fetch.replace('vfetchRaw(', 'nxModulateFetch(uint2 stream, ').replace(
            'g_VertexFetch(fetchConstant)', 'stream')
        body = body.replace('in uint iVertexId : SV_VertexID,',
                            'in uint iVertexId : SV_VertexID,\n\tin uint iInstanceId : SV_InstanceID,')
        for i in range(4):
            body = body.replace(f'WorldViewProj({i})', particle_row(decl, i))
        body = body.replace('vfetchIndex = r0.x;', 'uint2 nxStream = asuint(' + particle_row(decl, 4) +
                            ').xy;\n\tvfetchIndex = r0.x;')
        body = body.replace('vfetchRaw(vfetchIndex,', 'nxModulateFetch(nxStream, vfetchIndex,')
        assert body.count('iInstanceId') == 6 and 'WorldViewProj(' not in body and body.count('nxModulateFetch(') == 3
        return decl + fetch + '\nvoid main(' + body
    if name in EARLY_EFFECTS:
        source = EARLY_EFFECTS[name]
        decl, body = (distortion_pixel(src) if source == DISTORT_PS else src).split('void main(')
        if source != DISTORT_PS:
            body = particle_alpha_first(body)
        # Distortion needs the second implicit-LOD read before discard.
        a = body.index('[branch] if (g_SpecConstants() & SPEC_CONSTANT_ALPHA_TEST)')
        b = body.index('}', a) + 1
        assert body[a:b].split() == '[branch] if (g_SpecConstants() & SPEC_CONSTANT_ALPHA_TEST) { if (!alphaTestPasses(oC0.w)) discard; }'.split()
        if name == MASKED_DISTORT:
            # The secondary screen view has one level and identical min/mag
            # filters. LOD 0 keeps derivatives out of the discard branch.
            # Preserve the dependent coordinates and cubic falloff verbatim.
            body = body[:a] + body[b:]
            head = 'r3.w = ps;'
            assert body.count(head) == 1
            body = body.replace(head, head + '\n\tif (!alphaTestPasses(r3.w)) discard;')
            tap = 'tfetch2D(ScreenSampler_Texture2DDescriptorIndex, ScreenSampler_SamplerDescriptorIndex, r0.yx, float2(0, 0))'
            assert body.count(tap) == 1
            image, sampler = ('ScreenSampler_Texture2DDescriptorIndex', 'ScreenSampler_SamplerDescriptorIndex')
            if 'cbuffer Registers {' not in decl:
                image = 'g_Texture2DDescriptorHeap[textureHeapIndex(' + image + ')]'
                sampler = 'g_SamplerDescriptorHeap[' + sampler + ']'
            body = body.replace(tap, f'{image}.SampleLevel({sampler}, r0.yx, 0.0)')
            return decl + '[earlydepthstencil]\nvoid main(' + body
        dynamic = source == DISTORT_PS and name != GREATER_DISTORT
        test = 'alphaTestPasses(oC0.w)' if dynamic else '(oC0.w > g_AlphaThreshold)'
        if source == DISTORT_PS:
            # The screen lookup needs the whole quad. After it, reject
            # using the unchanged alpha before the independent RGB work.
            rgb = 'r3.xyz = mulz(r3.xyz, r2.xyz) + r0.xyz;'
            i = body.index(rgb)
            assert body[:i].count('tfetch2D(') == 2 and body.rindex('tfetch2D(') < i
            assert body[i:a].split() == (rgb + ' oC0.xyzw = r3.xyzw;').split()
            reject = 'if (!' + test.replace('oC0.w', 'r3.w') + ') discard;\n\t'
            return decl + '[earlydepthstencil]\nvoid main(' + body[:i] + reject + body[i:a] + body[b:]
        return decl + '[earlydepthstencil]\nvoid main(' + body[:a] + 'if (!' + test + ') discard;\n\t' + body[b:]
    if name in EARLY_QUADS:
        code = particle_unorm(src, EARLY_QUADS[name])
        assert code.count('void main(') == 1
        return code.replace('void main(', '[earlydepthstencil]\nvoid main(')
    if name in PAIRED_PARTICLES:
        # Packed quads already have a flat, strictly positive normalized
        # opacity. Carry a one-bit sampler selector in its sign. Compute
        # gradients before the branch, including at overlapping edges.
        fade = name == PAIRED_FADE
        code = particle_unorm(src, 'unorm_batch_' + PARTICLE_PROGRAMS[name])
        assert 'nointerpolation in float4 iColor0' in code
        fetch = 'r0.xyzw = tfetch2D(TextureSampler_Texture2DDescriptorIndex, TextureSampler_SamplerDescriptorIndex, r0.xy, float2(0, 0)).wxyz;'
        if not fade:
            fetch = fetch.replace('.wxyz;', '.xyzw;')
        product = 'iColor0.w * r0.x' if fade else 'r0.w * iColor0.w'
        assert code.count(fetch) == code.count('nxOpacity = ' + product + ';') == 1
        def sample(slot):
            if 'cbuffer Registers {' in code:
                image, sampler = 'nxTexture' + str(slot), 'nxSampler' + str(slot)
            else:
                load = 'vk::RawBufferLoad<uint>(g_PushConstants.SharedConstants + {})'
                image = 'g_Texture2DDescriptorHeap[textureHeapIndex(' + load.format(slot * 4) + ')]'
                sampler = 'g_SamplerDescriptorHeap[' + load.format(512 + slot * 4) + ']'
            swizzle = 'wxyz' if fade else 'xyzw'
            return f'r0.xyzw = {image}.SampleGrad({sampler}, r0.xy, nxDx, nxDy).{swizzle};'
        # This pipeline never writes depth or stencil. Perform depth rejection
        # before sampling, even though the alpha test can discard fragments.
        # For UNORM alpha, fog >= 1 produces nonpositive final alpha.
        code = code.replace('void main(', '[earlydepthstencil]\nvoid main(')
        reject = ('r1.w >= 1.0 || (r1.w >= 0.0 && abs(iColor0.w) <= g_AlphaThreshold)'
                  if fade else 'abs(iColor0.w) <= g_AlphaThreshold')
        return code.replace(fetch, 'float2 nxDx = ddx(r0.xy), nxDy = ddy(r0.xy);\n\t'
                            f'if ({reject}) discard;\n\t'
                            '[branch] if (iColor0.w > 0.0) {\n\t\t' + sample(0) +
                            '\n\t} else {\n\t\t' + sample(1) + '\n\t}').replace(
                                product, product.replace('iColor0.w', 'abs(iColor0.w)'))
    if name == VIEW_PARTICLE:
        decl, body = particle_vertex(src, name).split('void main(')
        assert 'float4 ViewProj[4] : packoffset(c29);' in decl
        for i in range(4):
            body = body.replace(f'ViewProj({i})', particle_row(decl, i))
        body = body.replace('in uint iVertexId : SV_VertexID,',
                            'in uint iVertexId : SV_VertexID,\n\tin uint iInstanceId : SV_InstanceID,')
        body = body.replace('precise out float4 oColor0 : COLOR0,',
                            'nointerpolation out float4 oColor0 : COLOR0,')
        body = body.replace('oColor0 = 0.0;', 'oColor0 = ' + particle_row(decl, 6) + ';')
        assert body.count('iInstanceId') == 6 and 'ViewProj(' not in body and 'nointerpolation out' in body
        return decl + 'void main(' + body
    if name in ALL_PARTICLE_RAMPS:
        parent = ALL_PARTICLE_RAMPS[name]
        return particle_ramp(particle_shader(src, parent), parent, name in COLORED_RAMPS)
    if name in (LIT_STRIP, BOUNDED_STRIP):
        return particle_lit_strip(src, name == BOUNDED_STRIP)
    if name in STRIP_VERTICES:
        parent = STRIP_VERTICES[name]
        vs = STRIP_NO_FOG[0]
        assert int(vs[:16], 16) == STRIP_LAYOUT[0]
        code = particle_shader(src, parent) if parent else particle_vertex(src, vs)
        check_raw_fetch(code, name, 0x80000000)
        decl, main = code.split('void main(')
        # Only position is needed for the world, projection and fog
        # blocks. Decode color and UV just before the outputs. r1 is
        # overwritten by the projection, r3 and r4 are not read there.
        color, uv, tint = re.findall(r'^\t(?:r1.xyzw = vfetchRaw|r3.xy = vfetchRaw|r4.xyzw = mulz\(r1.xyzw).*\n',
                                     main, re.M)
        scroll = ('\tif (((g_Booleans(0) & 4u) != 0) == true)\n\t{\n'
                  '\t\tr3.xy = r3.xy + Scroll0.yx;\n\t}\n')
        assert main.count(scroll) == 1 and main.count(color + uv + tint) == 1
        main = main.replace(color + uv + tint, '').replace(scroll, '')
        pos = main.index('\toPos.xyzw = max(r5.xyzw')
        main = main[:pos] + color + tint + uv + scroll + main[pos:]
        shader = decl + 'void main(' + geometry_stream(decl, main, STRIP_LAYOUT)
        return strip_color_product(fog_selection(shader, STRIP_LAYOUT[0]) if name == STRIP_TINT else shader)
    if name in QUAD_VERTICES:
        shader = particle_quad(src, name)
        return fog_selection(shader, int(PARTICLE_VS[:16], 16)) if name in (QUAD_TINT, QUAD_BATCH_TINT) else shader
    if name in PARTICLE_UNORM:
        return particle_unorm(src, name)
    if name in FADE_VERTICES:
        # These two TU3 fragment programs read only COLOR1.w. Keep the
        # full distance/opacity calculation, including the dynamic fog bit.
        vs = FADE_VERTICES[name]
        code = particle_shader(src, vs) if name == FADE_BATCH else particle_vertex(src, vs)
        out = 'oColor1.xyzw = max(r0.xyzw, r0.xyzw);'
        assert code.count(out) == code.count('oColor1 = 0.0;') == 1
        return code.replace(out, 'oColor1.w = max(r0.w, r0.w);')
    decl, body = src.split('void main(')
    assert source_key(body) == PARTICLE_KEYS[name]
    if name == STRIP_NO_FOG[0]:
        # Only selected when this draw has the TU3 FogFlg bit clear.
        # Scroll and both texture and vertex colors remain dynamic.
        code = particle_vertex(src, name)
        assert code.count('g_Booleans(0) & 2u') == 1
        assert code.count('oColor1 = 0.0;') == 1
        out = 'oColor1.xyzw = max(r0.xyzw, r0.xyzw);'
        assert code.count(out) == 1
        return code.replace('g_Booleans(0) & 2u', '0u').replace(out, '')
    if name == STRIP_NO_FOG[1]:
        # The paired vertex program emits +0 in COLOR1.w. Xenos mulz
        # therefore returns +0 even for a NaN first operand.
        assert 'case 4: return alpha > reference;' in decl and 'float reference = g_AlphaThreshold;' in decl
        fade = 'oC0.w = mulz(-r0.x, r2.w) + r0.x;'
        assert body.count(fade) == 1
        # DXC folds +0 away. An underflowing product can be -0 even if
        # neither input was tiny. Reproduce the sign of the original sum.
        body = particle_alpha_first(body, fixed=True).replace(
            fade, 'oC0.w = (asuint(r0.x) == 0x80000000u) ? 0.0 : r0.x;')
        return decl + 'void main(' + body
    if name == PARTICLE_VS:
        decl, body = particle_vertex(src, name).split('void main(')
        # Vertex c48..250 hold up to 29 sets of two three-row
        # transforms and one color. Camera and fog stay at c16, c43..46.
        assert 'float4 WorldMtx[4] : packoffset(c0);' in decl
        assert 'float4 WorldViewProj[4] : packoffset(c21);' in decl
        for base, matrix in ((0, 'WorldMtx'), (3, 'WorldViewProj')):
            for i, slot in enumerate((0, 1, 3)):
                body = body.replace(f'{matrix}({slot})', particle_row(decl, base+i))
            assert matrix not in body
        body = body.replace('in uint iVertexId : SV_VertexID,',
                            'in uint iVertexId : SV_VertexID,\n\tin uint iInstanceId : SV_InstanceID,')
        body = body.replace('precise out float4 oColor0 : COLOR0,',
                            'nointerpolation out float4 oColor0 : COLOR0,')
        body = body.replace('oColor0 = 0.0;', 'oColor0 = ' + particle_row(decl, 6) + ';')
        assert body.count('iInstanceId') == 8 and 'nointerpolation out' in body
    else:
        assert 'float4 ColorParam : packoffset(c20);' in decl
        # Instanced quads use only GREATER. The threshold stays dynamic.
        assert 'case 4: return alpha > reference;' in decl and 'float reference = g_AlphaThreshold;' in decl
        body = particle_alpha_first(body, fixed=True)
        body = body.replace('in float4 iColor0 : COLOR0,', 'nointerpolation in float4 iColor0 : COLOR0,')
        assert 'nointerpolation in' in body and body.count('iColor0') == 1
        body = body.replace('ColorParam.', 'iColor0.')
        assert 'ColorParam' not in body and body.count('iColor0') == 3
    return decl + 'void main(' + body


def select_distortion_coordinates(text):
    # A boolean mix selects the original product or positive zero. Both
    # neighboring pixels and rejected fragments still contribute their
    # coordinates to the implicit derivatives of the second texture read.
    tiny = '1.1754943508222875079687365372222e-38'
    for lane, value, product in (('x', '_107', '_26'), ('y', 'in_var_TEXCOORD1.z', '_27')):
        test = f'any(bvec2(_97.{lane} >= 1065353216u, abs({value}) < {tiny}))'
        old = f'_119.{lane} = {test} ? 0.0 : {product};'
        assert text.count(old) == 1
        text = text.replace(old, f'_119.{lane} = mix({product}, 0.0, {test});')
    return text


def black_distortion(text):
    # On the verified BC3 source every RGB component is zero, so the
    # guest's zero-select wins even for exceptional vertex values. Keep
    # the addition to the screen sample and its original rounding. The
    # selector for unswapped texture coordinates supplies a dynamic +0.
    assert text.count('vec4 _78 = texture(SPIRV_Cross_CombinednxTexture0nxSampler0, in_var_TEXCOORD0.xy);') == 1
    assert text.count('vec4 _93 = _78;') == text.count('_93.w = _92;') == 1
    assert text.count('vec4 _137 = texture(SPIRV_Cross_CombinednxTexture1nxSampler1,') == 1
    assert text.count('texture(') == 2 and text.count('discard;') == 1
    assert text.index('vec4 _137 = texture(') < text.index('discard;') < text.index('bvec3 _148')
    assert 'if (!(_92 > uintBitsToFloat(Shared.sc[42].y)))' in text
    assert re.findall(r'\b_93\b([^;\n]*)', text) == [
        ' = _78', '.w = _92', '.xyz), vec3(1.1754943508222875079687365372222e-38))',
        '.xyz * in_var_COLOR0.xyz', '.w)']
    assert 'bvec3 _148 = lessThan(abs(_93.xyz), vec3(1.1754943508222875079687365372222e-38));' in text
    original = 'mix(_30, vec3(0.0), bvec3(_148.x || _150.x, _148.y || _150.y, _148.z || _150.z)) + _137.xyz;'
    assert text.count(original) == 1
    return text.replace(original, 'vec3(uintBitsToFloat(Shared.sc[42].x)) + _137.xyz;')


def particle_table(lines, symbols):
    assert len(symbols) == len(PARTICLE_PROGRAMS) == 58
    assert tuple(PARTICLE_PROGRAMS)[30:45] == tuple(EARLY_QUADS) + tuple(EARLY_EFFECTS) + (PAIRED_TINT, MODULATE_BATCH, EARLY_PLAIN, DISTORT_STREAM, UNORM_PLAIN)
    assert tuple(PARTICLE_PROGRAMS)[45:53] == tuple(COLORED_RAMPS) + (
        UNORM_STRIP_TINT, BLACK_DISTORT, POSITIVE_PLAIN, POSITIVE_TINT)
    assert tuple(PARTICLE_PROGRAMS)[53:] == tuple(FOG_TINTS)
    assert tuple(FOG_TINTS.values()) == tuple(PARTICLE_PROGRAMS)[9:12:2] + tuple(EARLY_QUADS)[1::2] + (PAIRED_TINT,)
    assert tuple(COLORED_RAMPS.values()) == (QUAD_TINT, QUAD_BATCH_TINT, STRIP_TINT, BOUNDED_STRIP)
    assert tuple(PARTICLE_PROGRAMS)[3:8] == STRIP_NO_FOG + (FADE_QUAD, FADE_BATCH, FADE_STRIP)
    assert tuple(PARTICLE_PROGRAMS.values())[8:12] == tuple(PARTICLE_KEYS)[1:3] * 2
    assert tuple(PARTICLE_PROGRAMS)[12:16] == (QUAD_COLOR, QUAD_TINT, QUAD_BATCH_COLOR, QUAD_BATCH_TINT)
    assert tuple(PARTICLE_PROGRAMS)[16:21] == (STRIP_PLAIN, STRIP_FADE, STRIP_TINT, LIT_STRIP, BOUNDED_STRIP)
    assert tuple(RAMP_PARTICLES.values()) == tuple(PARTICLE_PROGRAMS)[12:16] + (STRIP_FADE, STRIP_TINT, BOUNDED_STRIP)
    assert tuple(PARTICLE_PROGRAMS)[21:30] == tuple(RAMP_PARTICLES) + (VIEW_PARTICLE, PAIRED_FADE)
    lines.append('#include "packaging/switch/native_bank.h"')
    for field, name in zip(('world', 'color', 'tint'), PARTICLE_KEYS):
        lines.append(f'static_assert(ng2::nx::ColorRegister::{field} == 0x{name[:16]}ULL);')
    lines.append('#include "packaging/switch/material_pixel.h"')
    vs, ps, _, _ = DISTORT_LAYOUT
    lines.append(f'static_assert(ng2::nx::AlphaGreater::distortion(0x{vs:016x}ULL, 0x{ps:016x}ULL));')
    vs, ps, flags, _ = LIT_STRIP_LAYOUT
    lines.append(f'static_assert(ng2::nx::AlphaGreater::litStrip(0x{vs:016x}ULL, 0x{ps:016x}ULL));')
    lines.append(f'static_assert(ng2::nx::AlphaGreater::litFlags(0x{flags:x}u));')
    lines.append(f'static_assert(ng2::nx::AlphaGreater::stripPair(0x{STRIP_NO_FOG[0][:16]}ULL, 0x{STRIP_NO_FOG[1][:16]}ULL));')
    lines.append(f'static_assert(ng2::nx::AlphaGreater::modulatePair(0x{PARTICLE_PROGRAMS[MODULATE_BATCH][:16]}ULL, {MODULATE_PS:#x}ULL));')
    lines.append('extern const ng2::nx::InstanceProgram g_ng2Particles[] = {')
    for symbol, size in symbols:
        lines.append(f'  {{{symbol}, {size}}},')
    lines.append('};')


def fog_zero_mask(tiny):
    # Keep the shared opacity predicate first. UAM can use it directly
    # on all three comparisons instead of combining it once per lane.
    return 'bvec3(' + ', '.join(f'nxZero || {tiny}.{c}' for c in 'xyz') + ')'


_FOG_OPACITY = re.compile(
    r'    bvec3 (_\d+) = lessThan\(abs\(in_var_COLOR1\.www\), vec3\((1\.1754943508222875079687365372222e-38)\)\);\n'
    r'    precise vec3 (_\d+) = _\d+\.xyz \* in_var_COLOR1\.www;\n'
    r'    vec3 _\d+ = mix\(\3, vec3\(0\.0\), '
    r'(bvec3\((_\d+)\.x \|\| \1\.x, \5\.y \|\| \1\.y, \5\.z \|\| \1\.z\))\) \+ _\d+\.xyz;')


def fold_fog_opacity(text):
    # Only the scalar opacity is common to all lanes. Keep the three
    # difference tests, product, zero selection and sum in place. A
    # reused vector mask or an unrelated swizzle stays on its old path.
    match = _FOG_OPACITY.search(text)
    if not match or 'nxZero' in text or len(re.findall(rf'\b{match[1]}\b', text)) != 4:
        return text
    start = text.index('\n', match.start())
    scalar = f'    bool nxZero = abs(in_var_COLOR1.w) < {match[2]};'
    return text[:match.start()] + scalar + text[start:match.start(4)] + fog_zero_mask(match[5]) + text[match.end(4):]


def quad_fog_rgb(text, program):
    # With tiny opacity the original replaces the entire term with +0.
    # Multiplying by zero alone cannot preserve this for inf/NaN inputs.
    # Keep both input tests, the precise product and the separate add.
    base = FOG_TINTS[program]
    name = EARLY_QUADS.get(base, base)
    key, sample, color, result = {
        'unorm_' + GREATER_NAMES[1]: (0x3aba322f4f308ab7, '_62', 'Registers.regs[20]', '_94'),
        'unorm_batch_' + GREATER_NAMES[1]: (0x95d97900489d5bf3, '_55', 'in_var_COLOR0', '_84'),
        PAIRED_TINT: (0x23bb02a33e4d5004, '_76', 'in_var_COLOR0', '_101'),
    }[name]
    assert source_key(text.split('void main()')[1]) == key
    tiny = '1.1754943508222875079687365372222e-38'
    start = text.index('    precise vec3 ', text.rindex('discard;'))
    end = text.index('    out_var_SV_Target0 =', start)
    assert f' = {sample}.xyz * {color}.xyz;' in text[start:end]
    # Finish red before green and blue so the first product, delta and
    # mask do not stay live across the other two channels on Maxwell.
    block = f'''    bool nxZero = abs(in_var_COLOR1.w) < {tiny};
    vec3 {result};
    precise float vx = {sample}.x * {color}.x;
    float rx = abs(vx);
    precise float dx = (-rx) + in_var_COLOR1.x;
    precise float mx = dx * in_var_COLOR1.w;
    bool tx = abs(dx) < {tiny};
    {result}.x = mix(mx, 0.0, nxZero || tx) + rx;
    precise vec2 vyz = {sample}.yz * {color}.yz;
    vec2 ryz = abs(vyz);
    precise vec2 dyz = (-ryz) + in_var_COLOR1.yz;
    precise vec2 myz = dyz * in_var_COLOR1.ww;
    bvec2 tyz = lessThan(abs(dyz), vec2({tiny}));
    {result}.yz = mix(myz, vec2(0.0), bvec2(nxZero || tyz.x, nxZero || tyz.y)) + ryz;
'''
    return text[:start] + block + text[end:]


def strip_alpha(text, name):
    # This GREATER program runs only with a finite nonnegative reference.
    # With GM107 FMUL.FTZ a tiny first operand yields signed zero or NaN
    # (e.g. zero times infinity). Neither can survive the final comparison.
    # The second multiply must still guard tiny fog opacity: a nonzero
    # first product may survive, even when that product is infinite.
    header, body = text.split('void main()')
    plain = name in (STRIP_NO_FOG[1], EARLY_PLAIN)
    key, sample, product = {
        EARLY_STRIP_FADE: (0x7f84de29683afc46, '_55', '_16'),
        EARLY_STRIP_TINT: (0xa5545a3b818a516b, '_56', '_17'),
        EARLY_PLAIN: (0x39c8b124c9f6de0c, '_52', '_14'),
    }[EARLY_PLAIN if plain else name]
    assert source_key(body) == key
    threshold = '1.1754943508222875079687365372222e-38'
    old = f'(any(bvec2((abs({sample}) < {threshold}), (abs(in_var_COLOR0.w) < {threshold})))) ? 0.0 : {product};'
    assert body.count(old) == 1
    body = body.replace(old, product + ';')
    if plain:
        # The no-fog shader canonicalizes negative zero before GREATER.
        # Both signs fail for every threshold accepted by AlphaGreater.
        zero = '(floatBitsToUint(_59) == 2147483648u) ? 0.0 : _59'
        assert body.count(zero) == 1
        body = body.replace(zero, '_59')
    if name == EARLY_STRIP_FADE:
        fog = f'(abs(in_var_COLOR1.w) < {threshold})'
        old = f'any(bvec2((abs(_15) < {threshold}), {fog}))'
        assert body.count(old) == 1
        body = body.replace(old, fog)
    elif name == EARLY_STRIP_TINT:
        # All three copies of the right-hand predicate read COLOR1.w.
        # Keep the ordered comparison, including for NaN, and each
        # channel's own zero test. Neither product moves or contracts.
        opacity = f'bvec3 _87 = lessThan(abs(in_var_COLOR1.www), vec3({threshold}));'
        mask = 'bvec3(_85.x || _87.x, _85.y || _87.y, _85.z || _87.z)'
        assert body.count(opacity) == body.count(mask) == 1
        body = body.replace(opacity, f'bool nxZero = abs(in_var_COLOR1.w) < {threshold};')
        body = body.replace(mask, fog_zero_mask('_85'))
    return header + 'void main()' + body


def strip_unorm_rgb(text, *, tinted=False, positive=False):
    # Only the sample is known finite. Keep its tiny-operand check even
    # for infinite or NaN interpolants. FFMA.FTZ with a live +0 addend
    # turns either sign of a flushed color into +0. For normal operands
    # the product still rounds once. A literal +0 folds to FMUL in UAM.
    # Only replace the first RGB product. The fog subtraction, second
    # masked product and final add in the tinted program stay separate.
    sample, tiny, color, mul, rgb, suffix = (
        ('_72', '_75', '_77', '_18', '_80', '.xyz') if tinted else
        ('_71', '_74', '_76', '_15', '_78', ''))
    bound = 'vec3(1.1754943508222875079687365372222e-38)'
    start = f'    bvec3 {tiny} = lessThan(abs({sample}), {bound});'
    mask = ', '.join(f'{tiny}.{c} || {color}.{c}' for c in 'xyz')
    old = start + f"""
    bvec3 {color} = lessThan(abs(in_var_COLOR0.xyz), {bound});
    precise vec3 {mul} = {sample} * in_var_COLOR0.xyz;
    vec3 {rgb} = mix({mul}, vec3(0.0), bvec3({mask})){suffix};"""
    assert text.count(old) == 1 and 'layout(early_fragment_tests) in;' in text
    # With a verified nonzero BC image, even the smallest color channel
    # is normal. Preserve the exact FFMA, including on NaN interpolants.
    if positive:
        return text.replace(old, f"""    precise vec3 {mul} = fma({sample}, in_var_COLOR0.xyz, vec3(uintBitsToFloat(Shared.sc[42].x)));
    vec3 {rgb} = {mul};""")
    return text.replace(old, start + f"""
    precise vec3 {mul} = fma({sample}, in_var_COLOR0.xyz, vec3(uintBitsToFloat(Shared.sc[42].x)));
    vec3 {rgb} = mix({mul}, vec3(0.0), {tiny});""")


def check_strip_rgb(blob, *, tinted=False):
    # GM107 emitFFMA with a constant-buffer addend. Require nearest
    # rounding, no negation/saturation, FTZ, and exactly c[4][672].
    _, _, control, size, offset, _ = struct.unpack_from('<6I', blob)
    _, entry, _, cb, cb_size, _ = struct.unpack_from('<6I', blob, offset)
    code = blob[control + entry + 0x50:control + (cb if cb_size else size)]
    fma = [op for i, (op,) in enumerate(struct.iter_unpack('<Q', code))
           if i % 4 and (op >> 48) & 0xff80 == 0x5180]
    assert len(fma) == 3
    for op in fma:
        assert op >> 48 == 0x51a0
        assert (op >> 34) & 31 == 4 and (op >> 20) & 0x3fff == 672 // 4
    program = UNORM_STRIP_TINT if tinted else UNORM_PLAIN
    assert check_fmul_ftz(blob, program) == (4 if tinted else 1)


def quad_fade_rgb_program(program):
    key = EARLY_QUADS.get(program, program)
    return key == PAIRED_FADE or PARTICLE_UNORM.get(key) == GREATER_NAMES[0]


def quad_fade_rgb(text, program):
    # UnormSource and ColorRegister::normalized guarantee nonnegative
    # finite RGB. FFMA.FTZ with a live +0 addend folds signed zero into
    # the original product rounding. Leave both alpha tests in place.
    assert quad_fade_rgb_program(program)
    name = EARLY_QUADS.get(program, program)
    single = name in PARTICLE_SINGLE
    tex = '_56.xyz' if single else '_86.yzw' if name == PAIRED_FADE else '_49.xyz'
    rgb = 'Registers.regs[20].xyz' if single else 'in_var_COLOR0.xyz'
    pattern = r'precise vec3 (_\d+) = (\S+) \* (\S+);\s+vec3 (_\d+) = abs\(\1\);'
    matches = list(re.finditer(pattern, text))
    assert len(matches) == 1 and 'Shared.sc[42].x' not in text
    match = matches[0]
    product, x, y, result = match.groups()
    assert (x, y) == (tex, rgb) and len(re.findall(rf'\b{product}\b', text)) == 2
    return text.replace(match[0],
                        f'precise vec3 {result} = fma({x}, {y}, vec3(uintBitsToFloat(Shared.sc[42].x)));')


def is_ffma(op):
    # GM107 emitFFMA, including the immediate forms.
    return ((op & 0xff80) in (0x5980, 0x4980, 0x5180) or
            (op & 0xfe80) == 0x3280 or (op & 0xfc00) == 0x0c00)


def dksh_instructions(blob):
    _, _, control, size, offset, _ = struct.unpack_from('<6I', blob)
    _, entry, _, cb, cb_size, _ = struct.unpack_from('<6I', blob, offset)
    code = blob[control + entry + 0x50:control + (cb if cb_size else size)]
    return [op for i, (op,) in enumerate(struct.iter_unpack('<Q', code)) if i % 4]


def check_fade_rgb(blob, program):
    assert quad_fade_rgb_program(program)
    ops = dksh_instructions(blob)
    indices = [i for i, word in enumerate(ops) if is_ffma(word >> 48)]
    assert len(indices) == 3
    if EARLY_QUADS.get(program, program) in PARTICLE_SINGLE:
        # The single variant uses c[3][c20.rgb] as a multiplier,
        # loading the +0 from c[4][672] into R4 just before all 3 FFMA.
        i = indices[0]
        assert i > 0 and indices == [i, i + 1, i + 2]
        assert ops[i - 1] == 0x4c9807900a870004
        for lane, op in enumerate(ops[i:i + 3]):
            assert op >> 48 == 0x49a0 and (op >> 39) & 255 == 4 and op & 255 != 4
            assert (op >> 34) & 31 == 3 and (op >> 20) & 0x3fff == 80 + lane
    else:
        for index in indices:
            op = ops[index]
            assert op >> 48 == 0x51a0
            assert (op >> 34) & 31 == 4 and (op >> 20) & 0x3fff == 672 // 4


def check_particle_blob(name, raw):
    assert name in PARTICLE_PROGRAMS
    program = name
    name = FOG_TINTS.get(name, name)
    name = EARLY_QUADS.get(name, ALL_PARTICLE_RAMPS.get(name, name))
    if program in (EARLY_PLAIN, UNORM_PLAIN, POSITIVE_PLAIN):
        name = STRIP_NO_FOG[1]
    vs = name.endswith('_vs')
    strip = name in STRIP_NO_FOG or name == STRIP_PLAIN
    stream = name in STRIP_STREAMS
    quad = name in QUAD_VERTICES
    path = OUT/'nx'/('particle_' + program)
    magic, stage, size, code_size = struct.unpack_from('<4I', raw)
    assert magic == 0x334b4442 and stage == (0 if vs else 4) and len(raw) == 16 + size + code_size
    assert raw[16+size:20+size] == b'DKSH' and raw[16+size:] == path.with_suffix('.dksh').read_bytes()
    text = raw[16:16+size].decode()
    assert text == path.with_suffix('.glsl').read_text()
    src = (OUT/'hlsl'/(PARTICLE_PROGRAMS[name] + '.hlsl')).read_text()
    assert path.with_suffix('.hlsl').read_text() == particle_shader(lower_game(src, name[-2:]), program)
    if program == MODULATE_BATCH:
        assert 'gl_InstanceID' in text and 'BaseInstance' not in text
        assert 'Shared.sc[91' not in text and 'Guest.' in text and 'gl_Position' in text
        assert 'ubo=5 ssbo=8000 tex=0' in text
        outputs = re.findall(r'layout\(location = (\d+)\) out vec4', text)
        assert outputs == ['0', '8']
        for suffix in ('', '.greater'):
            ps = (OUT/'nx'/(GREATER_NAMES[-1]+suffix+'.glsl')).read_text()
            assert re.findall(r'layout\(location = (\d+)\) in vec4', ps) == outputs
        return
    effect = EARLY_STRIP_TINT if program in (UNORM_STRIP_TINT, POSITIVE_TINT) else program
    if program == BLACK_DISTORT:
        effect = GREATER_DISTORT
        reference = (OUT/'nx'/('particle_' + GREATER_DISTORT + '.glsl')).read_text()
        assert text == black_distortion(reference)
    if effect in EARLY_EFFECTS:
        base = EARLY_EFFECTS[effect]
        original = (OUT/'nx'/(base+'.glsl')).read_text()
        assert text.count('layout(early_fragment_tests) in;') == 1
        assert text.splitlines()[1] == original.splitlines()[1]
        assert 'SPIRV_CROSS_CONSTANT_ID' not in text
        assert 'ssbo=0 ' in text and 'gl_FragDepth' not in text and 'imageStore' not in text
        assert text.count('texture(') == 1 + int(base == DISTORT_PS and program != MASKED_DISTORT)
        if program == MASKED_DISTORT:
            assert text.count('textureLod(') == 1
            assert text.index('texture(') < text.index('discard;') < text.index('sin(') < text.index('textureLod(')
            assert 'nxTexture1nxSampler1' in text and ', 0.0)' in text
        assert text.count('discard;') == 1 and 'Shared.sc[42].y' in text
        if program in (EARLY_STRIP_TINT, UNORM_STRIP_TINT, POSITIVE_TINT):
            assert text.count('bool nxZero = abs(in_var_COLOR1.w) < ') == 1
            assert text.count(fog_zero_mask('_85')) == 1
        if program in (UNORM_STRIP_TINT, POSITIVE_TINT):
            early = (OUT/'nx'/('particle_' + EARLY_STRIP_TINT + '.glsl')).read_text()
            assert text == strip_unorm_rgb(early, tinted=True, positive=program == POSITIVE_TINT)
            check_strip_rgb(raw[16+size:], tinted=True)
        elif program in (EARLY_STRIP_FADE, EARLY_STRIP_TINT):
            fade = program == EARLY_STRIP_FADE
            assert ('float _62 = _16;' if fade else 'float _63 = _17;') in text
            if fade:
                assert 'abs(in_var_COLOR1.w)' in text
            assert '> uintBitsToFloat(Shared.sc[42].y)' in text
            assert check_fmul_ftz(raw[16+size:], name, separate=True) == (5 if fade else 7)
        inputs = r'^layout\(location = \d+\) in vec4 .+;$'
        assert re.findall(inputs, text, re.M) == re.findall(inputs, original, re.M)
        assert ('Shared.sc[108].z' in text) == (base == DISTORT_PS and effect != GREATER_DISTORT)
        if base == DISTORT_PS and program != MASKED_DISTORT:
            assert text.rindex('texture(') < text.index('discard;') < text.index('in_var_COLOR0.xyz')
            assert 'textureLod(' not in text and 'textureGrad(' not in text
        if effect == GREATER_DISTORT:
            assert '> uintBitsToFloat(Shared.sc[42].y)' in text
        return
    if program in FOG_TINTS:
        parent = OUT/'nx'/('particle_' + FOG_TINTS[program] + '.glsl')
        assert text == quad_fog_rgb(parent.read_text(), program)
    if FOG_TINTS.get(program, program) in EARLY_QUADS or program in (EARLY_PLAIN, UNORM_PLAIN, POSITIVE_PLAIN):
        assert 'layout(early_fragment_tests) in;' in text
    if program in (STRIP_NO_FOG[1], EARLY_PLAIN):
        assert 'floatBitsToUint(_59)' not in text and 'abs(in_var_COLOR0.w)' not in text
        assert check_fmul_ftz(raw[16+size:], program, separate=True) == 4
    if program in (UNORM_PLAIN, POSITIVE_PLAIN):
        early = (OUT/'nx'/('particle_' + EARLY_PLAIN + '.glsl')).read_text()
        assert text == strip_unorm_rgb(early, positive=program == POSITIVE_PLAIN)
        check_strip_rgb(raw[16+size:])
    if program == EARLY_PLAIN:
        plain = (OUT/'nx'/('particle_' + STRIP_NO_FOG[1] + '.glsl')).read_text()
        assert text.split('void main()')[1] == plain.split('void main()')[1]
        assert 'gl_FragDepth' not in text and 'imageStore' not in text
    if name in PARTICLE_UNORM or name in PAIRED_PARTICLES:
        fade = PARTICLE_PROGRAMS[name] == GREATER_NAMES[0]
        expected_products = (5 if fade else 7) + 2 * int(name in PAIRED_PARTICLES)
        assert fade == quad_fade_rgb_program(program)
        if fade:
            assert text.count('vec3(uintBitsToFloat(Shared.sc[42].x))') == 1
            check_fade_rgb(raw[16+size:], program)
            expected_products -= 3
        assert check_fmul_ftz(raw[16+size:], name, separate=not fade) == expected_products
    slot = 6 if name in PARTICLE_SINGLE else 4
    expected = 'ubo=5 ssbo=8000 tex=0 texb=' if vs else f'ubo={slot} ssbo=0 tex=1 texb=0:0:512'
    if name in PAIRED_PARTICLES:
        order = re.findall(r'layout\(binding = (\d)\) uniform sampler2D SPIRV_Cross_CombinednxTexture([01])nxSampler\2;', text)
        assert len(order) == 2 and {t for _, t in order} == {'0', '1'}
        expected = 'ubo=4 ssbo=0 tex=1 texb=' + ','.join(
            f'{i}:{int(slot)*4}:{512+int(slot)*4}' for i, slot in order)
        assert text.count('textureGrad(') == 2 and 'abs(in_var_COLOR0.w)' in text
        assert 'layout(early_fragment_tests) in;' in text
        assert text.index('dFdx(') < text.index('discard;') < text.index('textureGrad(')
    if stream or quad:
        expected = 'ubo=5 ssbo=0 tex=0 texb='
        if quad:
            assert 'layout(location = 0) in uvec2 ' in text and 'layout(location = 1) in ' not in text
        else:
            assert 'layout(location = 0) in uvec4 ' in text and 'layout(location = 1) in uint ' in text
        assert 'Guest' not in text
    assert text.splitlines()[1] == '// banjo-dk ' + expected + ' vin=' + ('0,1' if stream else '0' if quad else '')
    assert 'SPIRV_CROSS_CONSTANT_ID' not in text and 'BaseInstance' not in text
    qualifier = 'out' if vs else 'in'
    instanced = name in PARTICLE_INSTANCED if vs else not strip and name not in PARTICLE_SINGLE
    assert text.count('flat ') == int(instanced)
    flat = 'flat ' if instanced else ''
    if instanced or strip or stream or name == FADE_STRIP:
        assert f'layout(location = 8) {flat}{qualifier} vec4 {qualifier}_var_COLOR0;' in text
    locations = re.findall(rf'layout\(location = (\d+)\) (?:flat )?{qualifier} vec4 ', text)
    expected = ['0', '9'] if name in (FADE_QUAD, QUAD_COLOR, QUAD_TINT) or name in PARTICLE_SINGLE else ['0', '8', '9']
    if name == DISTORT_STREAM:
        expected = ['0', '1', '8']
    assert locations == (['0', '8'] if strip else expected)
    check_shared_reads(text, name, fetch=vs and not (stream or quad))
    if vs:
        assert ('Shared.sc[91u].xy' in text) == (not (stream or quad))
        assert ('7u * uint(gl_InstanceID)' in text) == instanced
    else:
        assert text.count('discard;') == 1 + int(name in PAIRED_PARTICLES)
        if name == PAIRED_TINT:
            # DXC shares the threshold load between the two tests.
            ref, = re.findall(r'float (_\d+) = uintBitsToFloat\(Shared.sc\[42\].y\);', text)
            assert re.search(r'if \(_\d+ <= ' + ref + r'\)\s*\{\s*discard;', text)
            assert re.search(r'if \(!\(_\d+ > ' + ref + r'\)\)\s*\{\s*discard;', text)
        else:
            assert '> uintBitsToFloat(Shared.sc[42].y)' in text
        assert ('Registers.regs' in text) == (name in PARTICLE_SINGLE)
        assert text.count('uniform sampler2D ') == 1 + int(name in PAIRED_PARTICLES)


def greater_pixel(src):
    signature = "bool alphaTestPasses(float alpha)"
    load = "    uint func = g_AlphaFunc;"
    assert src.count(signature) == src.count(load) == 1
    assert src.count("case 4: return alpha > reference;") == 1
    assert src.count("float reference = g_AlphaThreshold;") == 1
    assert 'vk::constant_id(1)' not in src
    decl, body = src.split('void main(')
    src = decl + 'void main(' + particle_alpha_first(body)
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
    if name == 'particle_' + BLACK_DISTORT:
        name = 'particle_' + GREATER_DISTORT
    if name in ('particle_' + UNORM_STRIP_TINT, 'particle_' + POSITIVE_TINT):
        name = 'particle_' + EARLY_STRIP_TINT
    if name in ('particle_' + EARLY_PLAIN, 'particle_' + UNORM_PLAIN, 'particle_' + POSITIVE_PLAIN):
        name = 'particle_' + STRIP_NO_FOG[1]
    if name.startswith('particle_') and name[9:] in EARLY_EFFECTS:
        name = EARLY_EFFECTS[name[9:]]
    if name.startswith('particle_') and name[9:] in FOG_TINTS:
        name = 'particle_' + FOG_TINTS[name[9:]]
    if name.startswith('particle_') and name[9:] in EARLY_QUADS:
        name = 'particle_' + EARLY_QUADS[name[9:]]
    if name.startswith('particle_') and name[9:] not in STRIP_NO_FOG and name[9:] not in PARTICLE_SINGLE:
        assert name[9:] in (*GREATER_NAMES[:2], *PARTICLE_BATCH, *PAIRED_PARTICLES)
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

def prepare_uam():
    # Use the same GM107 scheduling and barrier fixes as the runtime.
    source = ROOT / 'out/nx/ref/Lazarus/app/thirdparty/uam'
    build = ROOT / 'out/nx/uam-host'
    subprocess.run(['cmake', '-S', source, '-B', build, '-G', 'Ninja',
                    '-DCMAKE_BUILD_TYPE=Release', '-DWWHD_UAM_TEST=ON'], check=True)
    subprocess.run(['cmake', '--build', build, '-j', os.getenv('JOBS', '3'),
                    '--target', 'uam_tool', 'uam_dksh_test'], check=True)


def emit_dksh(kind, source):
    run(ROOT / 'out/nx/uam-host/uam', '-s', kind, '-o', source.with_suffix('.dksh'), source)
    if __name__ == '__main__':
        generated.append(source)


def game_cost(blob):
    """Registers, per-warp scratch and padded code bytes of one DKSH."""
    magic, _, _, code_bytes, offset, count = struct.unpack_from('<6I', blob)
    assert magic == int.from_bytes(b'DKSH', 'little') and count == 1
    _, _, registers, _, _, scratch = struct.unpack_from('<6I', blob, offset)
    return registers, scratch, code_bytes


def improves_game(costs, previous):
    # One GLSL key supplies all its alpha modes. Never trade an improvement
    # in one variant for increased pressure in any of the others.
    return (len(costs) == len(previous) and costs != previous and
            all(new <= old for a, b in zip(costs, previous) for new, old in zip(a, b)))


# The VMX product masks are pure, already-computed local booleans.
# When the right operand and its threshold are both broadcast, put
# its predicate first so Maxwell can use it on every lane.
_BROADCAST_BOUND = re.compile(r'vec([234]) (_\d+) = vec\1\((_\d+)\);')
_BROADCAST_TEST = re.compile(
    r'bvec([234]) (_\d+) = lessThan\(abs\((?:_\d+|Registers\.regs\[\d+\]|in_var_\w+)\.([xyzw])(\3{1,3})\), '
    r'(?:(_\d+)|vec\1\(1\.1754943508222875079687365372222e-38\))\);')
_LANE_MASK = re.compile(r'bvec([234])\((_\d+)\.x \|\| (_\d+)\.x, \2\.y \|\| \3\.y'
                        r'(?:, \2\.z \|\| \3\.z(?:, \2\.w \|\| \3\.w)?)?\)')


def broadcast_masks(text):
    if ' || ' not in text or 'lessThan(abs(' not in text:
        return text
    tiny = set(_MASK_BOUND.findall(text))
    vectors = {(n, v) for n, v, c in _BROADCAST_BOUND.findall(text) if c in tiny}
    shared = {(n, key) for n, key, _, suffix, bound in _BROADCAST_TEST.findall(text)
              if len(suffix) + 1 == int(n) and (not bound or (n, bound) in vectors)}
    if not shared:
        return text

    def swap(m):
        n, a, b = m.groups()
        if (n, b) not in shared or (n, a) in shared or m[0].count(' || ') != int(n):
            return m[0]
        return f'bvec{n}(' + ', '.join(f'{b}.{c} || {a}.{c}' for c in 'xyzw'[:int(n)]) + ')'
    return _LANE_MASK.sub(swap, text)


def better_broadcast(before, after):
    # Require a real reduction within the program, not just less
    # alignment padding. Check the selected memory, texture and branch
    # opcode sequences and the number of fused multiply-adds.
    def metrics(code):
        ops = [word >> 48 for word in dksh_instructions(code) if word >> 48 != 0x50b0]
        last = max((i for i, op in enumerate(ops, 1) if op in (0xe300, 0xe30f)), default=len(ops))
        ops = ops[:last]
        control = [op for op in ops if op >= 0xd000 or op & 0xfffc == 0x50d8]
        return last, control, sum(map(is_ffma, ops))
    if any(b > a for a, b in zip(game_cost(before), game_cost(after))):
        return False
    old, *prior = metrics(before)
    new, *current = metrics(after)
    return new < old and prior == current


def choose_broadcast(kind, text, glsl, variants):
    # Compile off-device. All alpha modes share one source and must
    # pass together. Ship just the selected code and its matching GLSL.
    candidate = broadcast_masks(text)
    if candidate == text:
        return text
    selected = []
    with tempfile.TemporaryDirectory() as temp:
        trial = Path(temp) / 'mask.glsl'
        for source, code in [(glsl, candidate)] + [(p, alpha_source(candidate, greater)) for p, greater in variants]:
            trial.write_text(code)
            run(ROOT/'out/nx/uam-host/uam', '-s', kind, '-o', trial.with_suffix('.dksh'), trial)
            blob = trial.with_suffix('.dksh').read_bytes()
            if not better_broadcast(source.with_suffix('.dksh').read_bytes(), blob):
                return text
            selected.append((source, code, blob))
    for source, code, blob in selected:
        source.write_text(code)
        source.with_suffix('.dksh').write_bytes(blob)
    return candidate


def select_game_moves(kind, name, text):
    # Original guest programs also run when a light, material, joint or
    # texture does not qualify for specialization. Test their complete
    # variant set offline. Keep only the selected sources in the NRO.
    candidates = [text]
    for vector in (False, True):
        alt = fold_register_moves(text, vectors_only=vector)
        if alt not in candidates:
            candidates.append(alt)
    if len(candidates) == 1:
        return text
    with tempfile.TemporaryDirectory() as temp:
        path = Path(temp)/'trial.glsl'
        def measure(src):
            variants = [src]
            if kind == 'frag':
                variants.append(alpha_source(src))
                if name in GREATER_NAMES:
                    variants.append(alpha_source(src, True))
            costs = []
            for variant in variants:
                path.write_text(variant)
                dest = path.with_suffix('.dksh')
                run(ROOT/'out/nx/uam-host/uam', '-s', kind, '-o', dest, path)
                costs.append(game_cost(dest.read_bytes()))
            return costs
        best = measure(text)
        for candidate in candidates[1:]:
            cost = measure(candidate)
            if improves_game(cost, best):
                text, best = candidate, cost
    return text


def verify_dksh_group(programs):
    # Only check files emitted in this build. The resident compiler's
    # test driver handles vertex and fragment programs.
    build = ROOT / 'out/nx/uam-host'
    with tempfile.TemporaryDirectory() as tmp:
        for source in programs:
            if source.stem.endswith('_gs'):
                binary = Path(tmp) / source.with_suffix('.dksh').name
                run(build / 'uam', '-s', 'geom', '-o', binary, source)
                if binary.read_bytes() != source.with_suffix('.dksh').read_bytes():
                    raise ValueError(f'Geometry program did not reproduce: {source.name}')
            else:
                (Path(tmp) / source.name).symlink_to(source.resolve())
        subprocess.run([build / 'uam_dksh_test', tmp, OUT / 'nx'], check=True)


def verify_dksh(programs):
    # Isolate each resident frontend in its own process, with the same
    # parallelism as the translator. Sort independently of completion order.
    files = sorted(programs)
    groups = min(len(files), max(1, int(os.getenv('JOBS', '3'))))
    if not groups:
        raise ValueError('No DKSH programs were generated')
    with futures.ThreadPoolExecutor(max_workers=groups) as pool:
        list(pool.map(verify_dksh_group, (files[i::groups] for i in range(groups))))
    print(f'Verified {len(files)} DKSH programs', flush=True)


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
    # Positive light colors let max(dot, 0) and the following tiny
    # test share one ordered comparison. The exact boundary survives,
    # NaN becomes zero, and multiplying +0 by a positive lane gives +0.
    # Keep the xyz reduction and all four color additions in order.
    # Specular has a zero fourth term. Omit its final +0 before the
    # ordered test. The checked positive exponent sends a zero base to
    # +0. Combine that gate with the test on the nonnegative power.
    # Both zero signs, negatives and NaNs select +0. Take abs before
    # log2 and keep even positive subnormals as inputs to the power.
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
    precise float nxD{i} = nxDn{i}.x + nxDn{i}.y + nxDn{i}.z;
    r8.xyz = (select(nxD{i} >= asfloat(0x00800000), nxD{i}, 0.0) * DirLightCol({i}).xyz) + r8.xyz;
"""
        acc = ' + r2.xyz' if i else ''
        spec += f"""    precise float3 nxSn{i} = nxRef * -DirLightVec({i}).zxy;
    precise float nxSum{i} = nxSn{i}.x + nxSn{i}.y + nxSn{i}.z;
    precise float nxL{i} = log2(abs(nxSum{i}));
    precise float nxPow{i} = exp2(SpeqObjCol.w * nxL{i});
    r2.xyz = (select(and(nxSum{i} > 0.0, nxPow{i} >= asfloat(0x00800000)), nxPow{i}, 0.0) * DirLightCol({i}).xyz){acc};
"""
    # The four fingerprinted point blocks read r1.xyz unchanged. Their
    # normalized vectors are consumed only inside the ordered radius
    # test. There the squared distance is finite, and the clamped
    # reciprocal square root is positive and normal even at zero.
    # Each direction component is finite (a delta above one already
    # contributes at least one to the squared length). Reuse nxNrm for
    # the second operand. The final intensity mulz masks either zero.
    fog = src.index('\tif (((2u) != 0) == false)', end, begin)
    points = src[end:fog]
    assert not re.search(r'\br1(?:\.[xyzw]+)?\s*=(?!=)', points)
    for delta, scale, light, count in (('r4', 'xxx', 'r0', 1), ('r2', 'www', 'r2', 3)):
        product = f'mulz({delta}.xyz, r0.{scale})'
        dot = f'dotz({light}.zxy, r1.xyz)'
        assert points.count(product) == points.count(dot) == count
        points = points.replace(product, f'nxNonzero({delta}.xyz, r0.{scale})')
        points = points.replace(dot, f'nxDot({light}.zxy, nxNrm)')
    # Each point dot feeds only the masked color product. Combine its
    # clamp with that mask, preserving the per-channel tiny test on RGB.
    # The bounded variant can also select the intensity before multiplying.
    for lane, count in (('x', 1), ('z', 3)):
        clamp = f'vectorResult.x = max(r0.{lane}, c255.x);'
        assert points.count(clamp) == count
        points = points.replace(clamp, f'vectorResult.x = r0.{lane};')
    assert points.count('mulz(r0.wzy, r0.xxx)') == 4
    points = points.replace('mulz(r0.wzy, r0.xxx)', INSTANCE_POINT_RGB)
    # The four direction temporaries are dead outside their own radius
    # gates. Leave the distance, strict comparison and light sum in place.
    for i in range(4):
        pos = points.index(f'= PointLightPos({i}).w >')
        first = points.index('\n', pos) + 1
        last = points.index('\n', points.index('\n\t\t{', first) + 2)
        inverse, flag, scale, product, gate, state, direction, test, brace = points[first:last].splitlines()
        sq = 'r0.x' if i else 'r2.x'
        assert inverse.strip() == f'ps = clamp(rsqrt(abs({sq})), FLT_MIN, FLT_MAX);'
        inverse = f'\t\tps = {point_inverse(sq)};'
        assert 'vectorResult.xyz = nxNonzero(' in product
        assert 'p0 =' in gate and 'if (p0)' in test
        guarded = ['\t' + v for v in (inverse, scale, product, direction)]
        block = '\n'.join([flag, gate, state, test, brace] + guarded)
        points = points[:first] + block + points[last:]
    # Identity hemisphere: mulz(n,1) followed by two additions of zero
    # is consumed by nxColor, which already clears tiny n and both zeros.
    head = src[:start]
    ambient = 'nxColor(r0.xxx, AmbientLightP2.xyz)'
    setup = head[head.index('ps = 0.0;', head.index('nxProject(r5.zzzz,')):]
    assert setup.startswith('ps = 0.0;\n\tr5.y = vectorResult.y;\n\tr0.x = ps;\n\t'
                            'r0.x = mulz(r1.z, 1.0) + r0.x;\n\t')
    assert setup.count('r0.x =') == 3 and 'r0.x = 0.0 + r0.x;\n\tr8.xyz = ' + ambient in setup
    assert not re.search(r'\br1(?:\.[xyzw]*z[xyzw]*)?\s*=(?!=)', setup)
    head = head.replace(ambient, 'nxColor(r1.zzz, AmbientLightP2.xyz)')

    # The initial translation is mulz(1,c32), so a zero lane is +0.
    # With a normal c31 the sign of a masked product is immaterial
    # in this first add. Later projection sums keep their lane masks.
    project = 'nxProject(r5.zzzz, ViewProj(2).xyzw)'
    assert head.count('r0.xyzw = mulz(r7.wwww, ViewProj(3).xyzw);\n\tr2.xyzw = ' + project + ' + r0.xyzw;') == 1
    head = head.replace(project, '(select(abs(r5.z) < asfloat(0x00800000), 0.0, r5.z) * ViewProj(2).xyzw)')

    # The fingerprinted view dot is d + mulz(d, 1). If d is tiny it
    # stays tiny. Check d before doubling, and keep the normal mask.
    eye = src[fog:begin]
    old = 'mulz(r2.yyy, r1.yzx)'
    assert eye.count(old) == 1
    eye = eye.replace(old, 'select(or(abs(r0.www) < asfloat(0x00800000), '
                      'abs(r1.yzx) < asfloat(0x00800000)), (float3)0.0, (r0.www + r0.www) * r1.yzx)')
    return head + diffuse + points + eye + spec + src[finish:]


def instance_transform(src):
    # Same 3x4 rows and (w,z,x,y) accumulation. The control word is
    # written with the late matrix snapshot. Reuse the clip word index
    # and bit. The second lane validates this exact matrix after packing.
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
    assert src.count('uint2 nxBits = ') == 1
    # Checked transforms may produce -0. Normal consumers, projection
    # and shadow products mask both zeros. Camera and light differences
    # feed squared lengths and masked directions. A zero sign cannot
    # reach any output of these specific instance programs.
    body = '''[branch] if ((nxBits.y & (1u << (iInstanceId & 31u))) != 0u)
	{
		precise float3 nxX = float3(r5.x, r4.x, r2.x);
		precise float3 nxY = float3(r5.y, r4.y, r2.y);
		precise float3 nxZ = float3(r5.z, r4.z, r2.z);
		precise float3 nxW = float3(r5.w, r4.w, r2.w);
		precise float3 nxN = (r0.zzz * nxZ + r0.xxx * nxX) + r0.yyy * nxY;
		precise float3 nxP = ((nxW + r7.zzz * nxZ) + r7.xxx * nxX) + r7.yyy * nxY;
		r1.yzx = nxN;
		r5.xyz = nxP;
		vectorResult.y = r5.y;
	}
	else
	{
		FALLBACK
	}'''
    return src[:start] + body.replace('FALLBACK', fallback) + tail + src[stop:]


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
        color = f'r0.yzw = (r0.yyy * PointLightCol({light}).zyx);'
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
    for name, i in (('PointLightPos', 96), ('PointLightCol', 100), ('PointLightAtt', 104)):
        offset = f'({i} + min(INDEX, {255-i}))'
        value = (f'regs[{offset}]' if ubo else
                 f'vk::RawBufferLoad<float4>(g_PushConstants.VertexShaderConstants + {offset} * 16, 0x10)')
        assert src.count(f'#define {name}(INDEX) select((INDEX) < {256-i}, {value}, 0.0)') == 1
    start = src.index('\tif (((2u) != 0) == false)')
    end = src.index('vectorResult.x = -abs(r0.x)', start)
    assert source_key(src[start:end]) == 0x427c139f6947cffe
    lights = src.index('r4.xyz = -r5.xyz + PointLightPos(0).xyz;')
    assert source_key(re.sub(r'if \(\(\d+u\) != 0\)', 'if', src[lights:start])) == 0xc17c4d291e2e6917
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
    helpers = BOUNDED_DIRECTION
    if linear:
        helpers += POINT_HELPERS + BOUNDED_DOT
    assert src.count('precise float3 nxNonzero(') == 1
    src = src.replace('precise float3 nxNonzero(', helpers + 'precise float3 nxNonzero(')
    return bounded_points(src, INSTANCE_HASH, linear)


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
    load = ('sc[92u + word].xy' if 'cbuffer Shared {' in src else
            'vk::RawBufferLoad<uint2>(g_PushConstants.SharedConstants + 1472u + word * 16u, 8)')
    clip = """\
	uint word = (iInstanceId >> 5) & 15u;
	uint2 nxBits = LOAD_MASK;
	uint hidden = nxBits.x;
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
        'nxDecodeNormal(mesh.w).xyz',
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
    assert src.count('void main(') == 1
    src = src.replace('void main(', PACKED_NORMAL + 'void main(')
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
    return fog_selection(shader, INSTANCE_HASH)


# SPIRV-Cross implements NMax(x,x) and NMin(x,x) with two NaN
# selections. Both select x, and even the signed zeros are identical.
# Only match a repeated local or a fixed uniform read. Leave expressions
# with indexing, side effects or a different swizzle alone.
_MOVE_SRC = r'((?:_\d+|Registers\.regs\[\d+\])(?:\.[xyzw]{1,4})?)'
_MOVE_SCALAR = re.compile(r'\bisnan\(' + _MOVE_SRC +
                          r'\) \? \1 : \(isnan\(\1\) \? \1 : (?:max|min)\(\1, \1\)\)')
_MOVE_VECTOR = re.compile(r'\bmix\(mix\((?:max|min)\(' + _MOVE_SRC +
                          r', \1\), \1, isnan\(\1\)\), \1, isnan\(\1\)\)')


def fold_register_moves(text, *, vectors_only=False):
    text = _MOVE_VECTOR.sub(r'\1', text)
    return text if vectors_only else _MOVE_SCALAR.sub(r'\1', text)


# SPIRV-Cross prints the scalar Xenos product mask as a short-circuit
# expression. UAM can lower this to control flow and a register merge.
# Both sides here read only scalar values. Never hoist a texture read,
# a dynamic index or a function out of the right-hand side of ||.
_MASK_VALUE = r'(?:_\d+|in_var_\w+|Registers\.regs\[\d+\])(?:\.[xyzw])?'
_MASK_READ = rf'(?:abs\(-?{_MASK_VALUE}\)|{_MASK_VALUE})'
_MASK_TEST = rf'\({_MASK_READ} < 1\.1754943508222875079687365372222e-38\)'
_MASK_PAIR = re.compile(rf'(?<=\()({_MASK_TEST}) \|\| ({_MASK_TEST})(?=\) \? 0\.0 : )')
_MASK_BOUND = re.compile(r'^\s*float (_\d+) = uintBitsToFloat\(8388608u\);$', re.M)
_VERTEX_PAIR = re.compile(rf'(?<=\()(\({_MASK_READ} < (_\d+)\)) \|\| '
                          rf'(\({_MASK_READ} < \2\))(?=\) \? 0\.0 : )')

# Keep the original form if either alpha variant needs another register
# or neither gets shorter. Material variants have separate allocations.
_KEEP_SCALAR_MASK = {
    '0b46e46609bd0f87_ps', '29f0ed0ab3c93cdd_ps', '68d8eae840902713_ps',
    '69a5e20f742a2289_ps', '702046602e943e1b_ps', '82fd0c50017b5218_ps',
    '940e2516ad982497_ps', '9c78251d72dd0abd_ps', 'e466f6b7c7058f89_ps',
    'f8e6fe722b76d4d2_ps', 'particle_unorm_3fbfe20cd1cca7f5_ps',
    'particle_unorm_batch_3fbfe20cd1cca7f5_ps',
    '0938478f27ef54b9_vs', '142e5238c0b03313_vs', '1f63e63f2f16ea4a_vs',
    '367575c8561f3791_vs', '57f88a28e811eee4_vs', '6c3c2df6e79491ed_vs',
    '830189419c826ba7_vs', '9fdee1e5d23447b4_vs', 'aa7dc775b419e369_vs',
    'ac5103896c41dfa2_vs', 'c9ec47852d25d657_vs', 'f21634f3e10d3543_vs',
    'f5eede2558e2c004_vs',
}


# TU3 variance shadow receivers. All four comparisons are pure and
# their samples have already been taken. Keep !>= (including NaN) and
# the colour-validity test. The latter is a bool -> 0/1 -> bool round trip.
_RECEIVER = re.compile(
    r'if \(\(!\(\((_\d+) >= in_var_TEXCOORD7\.z\) \|\| \(\1 == (_\d+)\)\)\) && '
    r'\(\((in_var_TEXCOORD7\.w >= 1\.1754943508222875079687365372222e-38)\) && '
    r'\(float\(((?:_\d+|abs\(in_var_COLOR0\.w\)) >= 0\.0)\) != 0\.0\)\)\)')


def receiver_mask(text):
    # Combine independent predicates before branching. Keeping the two
    # interpolant checks first lets Maxwell issue them during the fetch.
    return _RECEIVER.sub(r'if (all(bvec4(\4, \3, !(\1 >= in_var_TEXCOORD7.z), !(\1 == \2))))', text)


# Keep the baseline when either compiled variant grew in instructions
# or register count in the TU3 Maxwell shader comparison.
_KEEP_ROW_MASK = {'1cac2faf8846cce2_vs'}
_KEEP_ORDERED = {
    '0562076973f48c3f_ps', '13d190463f5d20e1_ps', '14802f0461ac5172_ps', '262d25309ded1ac4_ps',
    '276bccbd3119cb71_ps', '2ed1bd7287a01ba6_ps', '2f44d715c63d8089_ps', '55a8914a77b8cbc1_ps',
    '5ba48590202aba69_ps', '614920f5ab6a9564_ps', '6bf6d41175ab2e7b_ps', '702046602e943e1b_ps',
    '82fd0c50017b5218_ps', '974a88d78991626e_ps', '9c78251d72dd0abd_ps', 'd310cb7fbf347fc1_ps',
    'd57547c74f6ee981_ps', 'e489500a3732655c_ps',
}


# Some geometry shaders name a constant index before accessing a light
# (e.g. 104 + min(1, 151)). Admit only proven in-bounds literal rows.
# Never speculate a dynamic register lookup or cross a lighting branch.
_ROW = re.compile(r'^\s*int (_\d+) = (?:(\d+) \+ )?min\((\d+), (\d+)\);$', re.M)
_ROW_PAIR = re.compile(r'(\(abs\(_\d+\.[xyzw]\) < (_\d+)\)) \|\| '
                       r'(\(abs\(Registers\.regs\[(_\d+)\]\.[xyzw]\) < \2\))')


def fold_row_masks(text, name):
    if name in _KEEP_ROW_MASK or not _ROW_PAIR.search(text):
        return text
    if 'vec4 regs[256];' not in text:
        return text
    bounds = set(_MASK_BOUND.findall(text))
    rows = set()
    for idx, base, a, b in _ROW.findall(text):
        if (int(base or 0) + min(int(a), int(b)) < 256 and
                len(re.findall(rf'\b{idx} = ', text)) == 1):
            rows.add(idx)

    def pair(m):
        if m[2] not in bounds or m[4] not in rows:
            return m[0]
        return f'any(bvec2({m[1]}, {m[3]}))'
    return _ROW_PAIR.sub(pair, text)


# A boolean GLSL mix is a select. Keep both NaN tests and their priority
# exactly, including when both operands are NaN. Only speculate min/max
# on local scalar values, never a texture operation or an indexed load.
_SCALAR = r'(?:_\d+(?:\.[xyzw])?|in_var_\w+\.[xyzw])'
_ORDERED = re.compile(rf'isnan\(({_SCALAR})\) \? ({_SCALAR}) : '
                      r'\(isnan\(\2\) \? \1 : (m(?:ax|in)\(\2, \1\))\)')


def select_ordered(text, name):
    if name in _KEEP_ORDERED:
        return text
    return _ORDERED.sub(r'mix(mix(\3, \1, isnan(\2)), \2, isnan(\1))', text)


def fold_product_masks(text, name):
    if name in _KEEP_SCALAR_MASK:
        return text
    if name.endswith('_vs'):
        if name.startswith(('fog_directional_instance_', 'linear_instance_', 'zero_tail_instance_')):
            return text
        # The vertex translator names the smallest normal binary32.
        # Require both operands to use that same constant. The two
        # comparisons stay at the point of use, inside any light or
        # joint branch and after both values have been produced.
        bounds = set(_MASK_BOUND.findall(text))
        def pair(m):
            return f'any(bvec2({m[1]}, {m[3]}))' if m[2] in bounds else m[0]
        return _VERTEX_PAIR.sub(pair, text)
    return _MASK_PAIR.sub(r'any(bvec2(\1, \2))', text)


# SPIRV-Cross can also name either comparison and reuse its boolean.
# Restrict this second pass to local values, including the magnitude
# tests that share a mask with them. Some short instance shaders get
# larger when these predicates are combined.
_LOCAL_MASK_PROGRAMS = {
    '0286cf49178291f1_ps', '0b46e46609bd0f87_ps', '29f0ed0ab3c93cdd_ps',
    '2cb124864f1a4460_ps', '517937b50718534a_ps', '68d8eae840902713_ps',
    '69a5e20f742a2289_ps', '702046602e943e1b_ps', '7f8e2e8f098dc6e5_ps',
    'a07d53094ce8bdc3_ps', 'a8a3ea76a5dbba22_ps', 'bc0e60da2e11ba9a_ps',
    'd2ddac9b01dab8fc_ps', 'd344603f67d7467c_ps', 'e466f6b7c7058f89_ps',
    'ecdf855416d0fdbd_ps', 'material_2cb124864f1a4460_ps',
    '0938478f27ef54b9_vs', '1c3ad4d1cf871a49_vs', '1f846a53260e5dd2_vs',
    '75ffb2e0459f79d7_vs', '7c3be79b22a2ca6b_vs', '9fdee1e5d23447b4_vs',
    'f57a68a227173805_vs', 'instance_1fe2_vs', 'instance_3e2_vs',
    'instance_7e2_vs', 'instance_fe2_vs',
}
_LOCAL_TEST = (r'(?:_\d+|\(abs\(_\d+(?:\.[xyzw])?\) < '
               r'(?:_\d+|1\.1754943508222875079687365372222e-38)\))')
_LOCAL_PAIR = re.compile(rf'(?<=\()({_LOCAL_TEST}) \|\| ({_LOCAL_TEST})(?=\) \? 0\.0 : )')


def fold_local_masks(text, name):
    if name not in _LOCAL_MASK_PROGRAMS and not name.startswith((
            'geometry_', 'geometry3_', 'paired_geometry_', 'paired_geometry3_',
            'lighting_', 'lighting3_', 'paired_instance_')):
        return text
    bounds = set(_MASK_BOUND.findall(text))
    def pair(m):
        if any(b not in bounds for b in re.findall(r' < (_\d+)', m[0])):
            return m[0]
        return f'any(bvec2({m[1]}, {m[2]}))'
    return _LOCAL_PAIR.sub(pair, text)


# UAM sets FMUL.FTZ on GM107 vertex programs. A subnormal component
# times our finite inverse distance is therefore already a signed zero.
# nxMeshDotZXY, nxDot and dotz all turn either sign into +0 before the
# reduction. Retain that second mask, even for an infinite normal.
# Keep the portable HLSL and SPIR-V paths independent of FTZ.
_POINT_X = re.compile(
    r'(?P<product>^(?P<indent> +)precise vec3 (?P<mul>_\d+) = (?P<delta>_\d+) \* _\d+\.(?:xxx|yyy|zzz|www);\n'
    r'(?P=indent)vec3 (?P<p>_\d+) = (?P=mul);\n)'
    r'(?P=indent)(?P=p)\.x = \(abs\((?P=delta)\.x\) < (?P<tiny>_\d+)\) \? 0\.0 : (?P=p)\.x;\n'
    r'(?=(?P=indent)vec3 _\d+ = (?P=p);)', re.M)


def point_direction_ftz(text):
    bounds = set(_MASK_BOUND.findall(text))
    def keep_product(m):
        assert m['tiny'] in bounds
        return m['product']
    return _POINT_X.sub(keep_product, text)


# Without the per-draw bounds all three lanes use the original tiny
# check before scaling. The radius test still guarantees a finite
# inverse distance and dotz/nxDot still masks all three scaled lanes.
_POINT_ROW = re.compile(r'int (_\d+) = 96 \+ min\([0-3], 159\);')
_POINT_XYZ = re.compile(
    r'(?P<product>precise vec3 (?P<mul>_\d+) = (?P<delta>_\d+\.(?:xyz|yzw)) \* '
    r'_\d+\.(?:xxx|yyy|zzz|www);\n +vec3 _\d+ = )'
    r'mix\((?P=mul), vec3\(0\.0\), lessThan\(abs\((?P=delta)\), (?P<tiny>_\d+)\)\);')


def point_vector_ftz(text):
    if not _POINT_XYZ.search(text):
        return text
    bounds = set(_MASK_BOUND.findall(text))
    vectors = {v for v, b in re.findall(r'vec3 (_\d+) = vec3\((_\d+)\);', text) if b in bounds}
    rows = list(_POINT_ROW.finditer(text))
    products = list(_POINT_XYZ.finditer(text))
    assert 0 < len(rows) == len(products) <= 4
    for row, product in zip(rows, products):
        block = text[row.end():product.start()]
        assert product['tiny'] in vectors
        gate = f'Registers.regs[{row[1]}].w > '
        assert block.count(gate) == 1
        inside = block.split(gate)[1]
        assert 'if (' in inside and ('inversesqrt(' in inside or '1.0 / ' in inside)
    return _POINT_XYZ.sub(r'\g<product>\g<mul>;', text)


# In these programs the active rows of c75..c78 have positive finite RGB and
# DirectionalLight checked the active lights and the exponent c67.w.
# Keep the ordered dot test. For a positive dot, exp2 yields a
# nonnegative value, including +0 on underflow. A subnormal is +0 at
# the input of Maxwell FMUL.FTZ. The sum of the four contributions is
# nonnegative too. BoundedView::positiveSpecular excludes a negative
# scale that could change the sign of the final zero. Keep the explicit
# masks for the portable SPIR-V path.
_SPEC_FACTOR = re.compile(
    r'(?P<rgb>Registers\.regs\[(?P<row>_\d+)\]\.xyz \* )'
    r'\(\(\((?P<dot>_\d+) > 0\.0\) && \((?P<value>_\d+\.x) >= (?P<tiny>_\d+)\)\) '
    r'\? (?P=value) : 0\.0\);')
_SPEC_SCALE = re.compile(
    r'(?P<product>precise vec3 (?P<mul>_\d+) = (?P<rgb>_\d+\.xyz) \* Registers\.regs\[67\]\.xyz;\n'
    r' +vec3 _\d+ = )mix\((?P=mul), vec3\(0\.0\), lessThan\(abs\((?P=rgb)\), '
    r'(?P<tiny>_\d+|vec3\(_\d+\))\)\);')


_GRAY_DIFFUSE = re.compile(
    r'(?P<rgb>Registers\.regs\[(?P<row>_\d+)\]\.xyz \* )'
    r'\(\((?P<dot>_\d+) >= (?P<tiny>_\d+)\) \? (?P=dot) : 0\.0\);')


def gray_diffuse_ftz(text):
    # The checked normal and three light vectors give finite dots.
    # FMUL.FTZ discards a positive subnormal. Either sign of zero
    # adds identically to the ambient accumulator (see grayLighting).
    factors = list(_GRAY_DIFFUSE.finditer(text))
    assert len(factors) == 4
    bounds = set(_MASK_BOUND.findall(text))
    for i, f in enumerate(factors):
        assert f['tiny'] in bounds
        assert f"int {f['row']} = 75 + min({i}, 180);" in text[:f.start()]
    return _GRAY_DIFFUSE.sub(r'\g<rgb>max(\g<dot>,0.0);', text)


def specular_ftz(text, *, clamp=False):
    bounds = set(_MASK_BOUND.findall(text))
    vectors = {v for v, b in re.findall(r'vec3 (_\d+) = vec3\((_\d+)\);', text) if b in bounds}
    vectors.update(f'vec3({b})' for b in bounds)
    factors = list(_SPEC_FACTOR.finditer(text))
    final, = _SPEC_SCALE.finditer(text)
    assert len(factors) == 4 and final['tiny'] in vectors and factors[-1].end() < final.start()
    previous = 0
    for i, m in enumerate(factors):
        block = text[previous:m.start()]
        assert f"int {m['row']} = 75 + min({i}, 180);" in text[:m.start()] and m['tiny'] in bounds
        # Check the complete chain, including writes to the scratch
        # component, so a new producer cannot inherit the range proof.
        x = re.escape(m['value'])
        chain = (rf"float (_\d+) = log2\(abs\({m['dot']}\)\);\s+"
                 rf"_\d+ = \1;\s+{x} = \1;\s+"
                 rf"precise float (_\d+) = Registers\.regs\[67\]\.w \* {x};\s+"
                 rf"_\d+ = \2;\s+{x} = \2;\s+float (_\d+) = exp2\({x}\);\s+"
                 rf"_\d+ = \3;\s+{x} = \3;\s+(?:int _\d+ = 75 \+ min\(\d, 180\);\s+)?"
                 r"precise vec3 _\d+ = $")
        assert re.search(chain, block)
        previous = m.end()
    if clamp:
        # Only for paired gray programs. Positive finite powers map
        # log2(0) to a zero contribution. Keep the original threshold
        # after exp2 on the portable path and FMUL.FTZ on Maxwell.
        for m in factors:
            old = f"log2(abs({m['dot']}))"
            assert text.count(old) == 1
            text = text.replace(old, f"log2(max({m['dot']},0.0))")
        text = _SPEC_FACTOR.sub(r'\g<rgb>\g<value>;', text)
    else:
        text = _SPEC_FACTOR.sub(r'\g<rgb>((\g<dot> > 0.0) ? \g<value> : 0.0);', text)
    return _SPEC_SCALE.sub(r'\g<product>\g<mul>;', text)


# Translated sprite programs using an index map and a colour table.
# Fingerprint the lowered entry point including its constant definitions.
PALETTE_POINT = '276bccbd3119cb71_ps'
PALETTE_LINEAR = '702046602e943e1b_ps'
PALETTE_PROGRAMS = {
    PALETTE_POINT: (0x4c9ff169b49a94a0, 2, 14),
    PALETTE_LINEAR: (0x0c2d893138a9b2cb, 8, 34),
}


def palette_pixel(src, name):
    assert source_key(src.split('void main(')[1]) == PALETTE_PROGRAMS[name][0]
    # The index scale is a finite normal constant. FMUL.FTZ flushes
    # a tiny sample and adding the positive half-texel bias removes
    # either sign of zero. Keep each product separate from the bias.
    if name == PALETTE_POINT:
        # (index * 255 + 0.5) is zero or at least half an ulp of 0.5
        # in magnitude when finite. The last scale is exactly 1/256.
        src = src.replace('mulz(r0.z, c255.z)', '(r0.z * c255.z)')
        return src.replace('mulz(c255.y, r0.x)', '(c255.y * r0.x)')
    for r in ('r2', 'r3'):
        src = src.replace(f'mulz({r}.yxwz, c255.xyxy)', f'({r}.yxwz * c255.xyxy)')
    # Only the reciprocal is possibly tiny. floor or ceil minus 0.5
    # cannot be zero or subnormal. Keep the original test on the
    # reciprocal even for an infinite or NaN coordinate.
    src = src.replace('vectorResult.w = mulz(r2.y, TextureSizeR.y);',
                      '''precise float nxNext = r2.y * TextureSizeR.y;
    vectorResult.w = abs(TextureSizeR.y) < asfloat(0x00800000) ? 0.0 : nxNext;''')
    return src.replace('vectorResult.xzw = mulz(r2.wxz, TextureSizeR.xxy);',
                       '''precise float3 nxCorners = r2.wxz * TextureSizeR.xxy;
    vectorResult.xzw = select(abs(TextureSizeR.xxy) < asfloat(0x00800000), 0.0, nxCorners);''')


def check_fmul_ftz(blob, name, separate=False):
    _, _, control, size, offset, _ = struct.unpack_from('<6I', blob)
    _, entry, _, cb, cb_size, _ = struct.unpack_from('<6I', blob, offset)
    code = blob[control + entry + 0x50:control + (cb if cb_size else size)]
    # See UAM CodeEmitterGM107::emitFMUL. Each group has a control
    # word and three instructions. Require the FMUL.FTZ mode.
    count = 0
    for index, (word,) in enumerate(struct.iter_unpack('<Q', code)):
        if index % 4 == 0:
            continue
        op = word >> 48
        if separate:
            # These precisely ordered products must not be contracted.
            # CodeEmitterGM107::emitFFMA, including the immediate forms.
            assert not is_ffma(op), name
        if (op & 0xfff8) in (0x5c68, 0x4c68) or (op & 0xfef8) == 0x3868:
            shift = 44
        elif (op & 0xfe00) == 0x1e00:
            shift = 53
        else:
            continue
        assert (word >> shift) & 3 == 1, name
        count += 1
    assert count > 0
    return count


def compile_one(name, instance=None, lighting=None, three=False, material=None, geometry=None, mode=VertexMode.FULL,
                shadow=None, tone=False, particle=False, intact=False, unorm=False):
    assert not mode or instance is not None or geometry is not None
    stage = name[-2:]
    kind, sid = STAGES[stage]
    source = PARTICLE_PROGRAMS[name] if particle else UNORM_SOURCES.get(name, name) if unorm else name
    internal = not re.fullmatch('[0-9a-f]{16}_[pv]s', source)
    hlsl = (ROOT / 'src/gpu/shaders' if internal else OUT / 'hlsl') / (source+'.hlsl')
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
        assert name in PARTICLE_PROGRAMS and not (material or shadow or geometry or lighting or tone)
        target = OUT / 'nx' / ('particle_' + name)
    if tone:
        assert name in TONE_INPUTS and not (material or shadow or geometry or lighting or instance or mode)
        target = OUT / 'nx' / ('tone_' + name)
    try:
        src = hlsl.read_text()
        shader = lower_internal(src, name) if internal else lower_game(src, stage)
        if name in PALETTE_ROWS:
            shader = palette_rows(shader, name)
        if unorm:
            assert name not in GREATER_NAMES
            shader = unorm_pixel(shader, name)
        if geometry:
            shader = geometry_vertex(shader, geometry, three, mode)
        if name in FOG_VERTICES and not particle:
            shader = particle_vertex(shader, name)
        if name in GREATER_NAMES and not particle:
            assert material is None
            shader = greater_pixel(shader)
        if shadow is not None:
            shader = shadow_pixel(shader, shadow, intact)
        elif name in SCENE_PIXELS and material is None and not unorm:
            shader = scene_pixel(shader)
        if name in POST_FILTERS:
            shader = POST_FILTERS[name][0](shader)
        if name == COMPOSITE_VS:
            shader = composite_vertex(shader)
        if name == COMPOSITE_PS:
            shader = composite_pixel(shader)
        if name == DISTORT_PS:
            shader = distortion_pixel(shader)
        if name in (LUMINANCE_PS, REDUCE_PS):
            shader = exposure_pixel(shader, name)
        if name in PALETTE_PROGRAMS:
            shader = palette_pixel(shader, name)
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
            # The specialized programs keep the exact vertex interface.
            name = ALL_PARTICLE_RAMPS.get(name, name)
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
        instanced = instance is not None or (particle and name in PARTICLE_INSTANCED)
        cross = ['--no-support-nonzero-baseinstance'] if instanced else []
        text = run('spirv-cross', spv, '--version','450','--no-es','--combined-samplers-inherit-bindings', *cross)
        if instanced:
            assert 'BaseInstance' not in text and 'gl_InstanceID' in text
        particle_stream = particle and (name in STRIP_STREAMS or name in QUAD_VERTICES)
        if (geometry and not geometry[3]) or particle_stream:
            # DXC leaves an unused buffer declaration after hardware fetch.
            guest = "layout(binding = 15, std430) buffer type_RWByteAddressBuffer\n{\n    uint _m0[];\n} Guest;\n"
            assert guest in text and text.count("Guest") == 1
            text = text.replace(guest, "")
        text = bindings(text, name if internal else None, instance is not None)
        if tone and stage == 'ps':
            text = tone_limit(text)
        if geometry or particle_stream:
            layout = (LIT_STRIP_LAYOUT if name in (LIT_STRIP, BOUNDED_STRIP) else STRIP_LAYOUT) if particle_stream else geometry
            vin = '0' if particle and name in QUAD_VERTICES else ','.join(str(i) for i in range(len(geometry_inputs(layout))))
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
            if particle and name in (STRIP_NO_FOG[0], STRIP_PLAIN, MODULATE_BATCH):
                text = trim_outputs(text, {0, 8})
            elif particle and name in STRIP_STREAMS:
                text = trim_outputs(text, {0, 1, 8} if name == DISTORT_STREAM else {0, 8, 9})
            elif particle and name in (FADE_QUAD, FADE_STRIP, QUAD_COLOR, QUAD_TINT):
                text = trim_outputs(text, {0, 8, 9} if name == FADE_STRIP else {0, 9})
            elif particle:
                color = 'layout(location = 8) flat out vec4 out_var_COLOR0;'
                assert text.count(color) == 1
                plain = color.replace('flat ', '')
                text = trim_outputs(text.replace(color, plain), {0, 8, 9}).replace(plain, color)
            elif tone:
                text = trim_outputs(text, {0, 1}, tone=True)
            else:
                if geometry and (mode.middle_base or mode).uv_base is not None:
                    keep = keep - {1}
                text = trim_outputs(text, keep - {7} if mode.paired else keep)
            if geometry:
                check_shared_reads(text, target.stem, fetch=False, fog=mode.middle_base is not None,
                                   lamps=mode.light_pair(three))
            if lighting is not None:
                check_shared_reads(text, target.stem)
        if stage == 'gs' or (stage == 'ps' and not internal):
            check_inputs(text, target.stem)
        if geometry or lighting or instance is not None or shadow or unorm or particle or material:
            # Removing scalar moves in these programs increases the number
            # of live Maxwell registers. Keep their scalar forms intact.
            vectors_only = (name in (LIT_STRIP, BOUNDED_STRIP, '69a5e20f742a2289_ps') or
                            (geometry and mode in (VertexMode.FULL, VertexMode.PAIRED) and
                             geometry[0] in (0x7d7b9634653fdb27, 0xc0a01b9997dac5c8)) or
                            (geometry and geometry[0] == 0x9373e6b1b65c15fb and
                             mode != VertexMode.FULL and not mode.paired))
            text = fold_register_moves(text, vectors_only=vectors_only)
        if stage == 'vs' and PACKED_NORMAL in shader:
            text = normal_lanes(text, bounded=geometry and mode.gray_ambient)
            if instance is not None:
                text = half_pairs(text, 1, (0,))
            elif geometry and mode.native_uv:
                text = native_skin_halves(text, 2)
            elif geometry and (geometry[3] or mode == VertexMode.RIGID) and geometry[0] in HALF_HIGH:
                text = native_skin_halves(text, HALF_HIGH[geometry[0]][0])
            elif geometry and geometry[0] in HALF_HIGH:
                count, slots = HALF_HIGH[geometry[0]]
                if geometry[0] == 0x736d6a13f0311afd:
                    if (mode.middle_base or mode).uv_base is not None:
                        slots = ()
                    elif mode == VertexMode.FOG and three:
                        slots = (0, 1, 2)
                text = half_pairs(text, count, slots)
        # These TU3 color strips also contain packed half coordinates.
        # Keep the low lane, original byte order, signs and swizzles.
        # Some UAM allocations insert extra moves for the high lane.
        if geometry in COLOR_STRIPS:
            if geometry == DUAL_UV:
                if mode in (VertexMode.FULL, VertexMode.PAIRED, VertexMode.MIDDLE_COLOR):
                    text = half_pairs(text, 2, (0, 1))
            elif geometry == COLOR_STRIPS[0] or mode == VertexMode.FULL:
                text = half_pairs(text, 1, (0,))
        text = schedule_filter(text, target.stem)
        text = schedule_joint_reads(text, target.stem)
        if geometry:
            text = cached_skin_words(text, geometry)
        if stage == 'vs' and BOUNDED_DIRECTION in shader:
            text = point_direction_ftz(text)
        elif stage == 'vs' and re.search(r'vectorResult\.\w{3} = nxNonzero\(', shader):
            text = point_vector_ftz(text)
        if geometry and mode.middle_base is not None and mode.middle_base.uv_base is not None:
            text = specular_ftz(text, clamp=mode.gray_ambient and mode.paired)
            if mode.gray_ambient:
                text = gray_diffuse_ftz(text)
        if stage in ('vs', 'ps') and not internal:
            text = fold_product_masks(text, target.stem)
            text = fold_local_masks(text, target.stem)
            if stage == 'vs':
                text = fold_row_masks(text, target.stem)
            else:
                text = select_ordered(text, target.stem)
        if target.stem == source and stage in ('vs', 'ps') and not internal:
            text = select_game_moves(kind, source, text)
        if shadow is not None or unorm:
            text = receiver_mask(text)
        variants = []
        if stage == 'ps' and not (internal or particle or tone):
            text = fold_fog_opacity(text)
        if shadow is not None:
            check_shadow_layout(shadow, text, (OUT/'nx'/f'{name}.glsl').read_text(), intact)
        elif particle and stage == 'ps':
            assert text.count('g_SpecConstants') <= 1
            text = re.sub(r'#ifndef SPIRV_CROSS_CONSTANT_ID_0\n'
                          r'#define SPIRV_CROSS_CONSTANT_ID_0 0u\n#endif\n'
                          r'const uint g_SpecConstants = SPIRV_CROSS_CONSTANT_ID_0;\n', '', text)
            assert 'SPIRV_CROSS_CONSTANT_ID' not in text and 'discard;' in text
            if name in (EARLY_STRIP_FADE, EARLY_STRIP_TINT, STRIP_NO_FOG[1], EARLY_PLAIN):
                text = strip_alpha(text, name)
            if name in (UNORM_PLAIN, POSITIVE_PLAIN):
                text = strip_unorm_rgb(strip_alpha(text, EARLY_PLAIN), positive=name == POSITIVE_PLAIN)
            if name in (UNORM_STRIP_TINT, POSITIVE_TINT):
                text = strip_unorm_rgb(strip_alpha(text, EARLY_STRIP_TINT), tinted=True,
                                       positive=name == POSITIVE_TINT)
            if name in (GREATER_DISTORT, BLACK_DISTORT):
                text = select_distortion_coordinates(text)
            if name == BLACK_DISTORT:
                text = black_distortion(text)
            if quad_fade_rgb_program(name):
                text = quad_fade_rgb(text, name)
            if name in FOG_TINTS:
                text = quad_fog_rgb(text, name)
        elif not internal and stage == "ps" and not tone and not unorm:
            alpha = target.with_suffix('.alpha.glsl')
            alpha.write_text(alpha_source(text))
            emit_dksh(kind, alpha)
            variants.append((alpha, False))
            if name in GREATER_NAMES:
                specialized = target.with_suffix('.greater.glsl')
                specialized.write_text(alpha_source(text, greater=True))
                emit_dksh(kind, specialized)
                variants.append((specialized, True))
        glsl.write_text(text)
        emit_dksh(kind, glsl)
        if stage in ('vs', 'ps') and not internal:
            text = choose_broadcast(kind, text, glsl, variants)
        data = dksh.read_bytes()
        assert data[:4] == b'DKSH'
        if name in PALETTE_PROGRAMS:
            for binary in (data, target.with_suffix('.alpha.dksh').read_bytes()):
                assert check_fmul_ftz(binary, name, separate=True) == PALETTE_PROGRAMS[name][2]
        target.with_suffix('.blob').write_bytes(struct.pack('<4I', 0x334b4442, sid, len(text.encode()), len(data)) + text.encode() + data)
    except Exception as exc:
        print(f'FAIL {name} {exc!s}', flush=True)
        return False
    return True

if __name__ == "__main__":
    # Use the project's compiler defaults even when the environment
    # was configured for another game.
    os.environ.pop('UAM_BANJO_FLAGS', None)
    prepare_uam()
    generated = []
    os.environ['LD_LIBRARY_PATH'] = str(DXC/'lib'/ARCH)
    (OUT/'nx').mkdir(parents=True, exist_ok=True)
    games = [line.split()[0] for line in (OUT/'hlsl/entries.txt').read_text().splitlines()]
    internal = sorted(f.stem for f in (ROOT/'src/gpu/shaders').glob('*.hlsl'))
    names = sys.argv[1:] or (internal+games)
    with futures.ThreadPoolExecutor(max_workers=int(os.getenv('JOBS','3'))) as pool:
        count = sum(pool.map(compile_one, names))
        if count != len(names):
            sys.exit(1)
        # Every specialization reads only the completed base programs
        # and writes a distinct set of files.
        pending = []
        for mode, _ in INSTANCE_TABLES:
            for bits in instance_bits(mode):
                pending.append(pool.submit(compile_one, INSTANCE_VS, bits, mode=mode))
        for program in LIGHT_PROGRAMS:
            for three in (False, True):
                pending.append(pool.submit(compile_one, f'{program[0]:016x}_vs', lighting=program, three=three))
        for program in GEOMETRY:
            for three, mode in geometry_modes(program):
                pending.append(pool.submit(compile_one, f'{program[0]:016x}_vs', geometry=program, three=three, mode=mode))
        for program in MATERIAL_PIXELS:
            pending.append(pool.submit(compile_one, f'{program[1]:016x}_ps', material=program))
        for ps, intact in SHADOW_VARIANTS:
            pending.append(pool.submit(compile_one, f'{ps:016x}_ps', shadow=ps, intact=intact))
        for name in PARTICLE_PROGRAMS:
            pending.append(pool.submit(compile_one, name, particle=True))
        for name in UNORM_INPUTS:
            pending.append(pool.submit(compile_one, name, unorm=True))
        for name in TONE_INPUTS:
            pending.append(pool.submit(compile_one, name, tone=True))
        if not all(job.result() for job in pending):
            sys.exit(1)
    verify_dksh(generated)
    print(f'{count}/{len(names)} shaders compiled')
