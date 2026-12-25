"""Compare the exact scalar HLSL lowering with the translator's byte-index XOR."""
import re
from pathlib import Path
import struct
import subprocess
import tempfile

from shaders import instance_lights, instance_transform, INSTANCE_HASH, projection_profile, project_shadow, SHADOW_HELPERS
from shaders import PARTICLE_KEYS, PARTICLE_VS, particle_shader, check_particle_blob
from shaders import UNORM_INPUTS, unorm_pixel, check_unorm_blob
from shaders import instance_name, InstanceFog, instance_scene, geometry_modes, paired_vertex, directional_vertex, VertexMode
from shaders import FETCH_GUARD, NX_FETCH_GUARD, NX_FETCH_SWAP, NX_SWAP, OUT, XENOS_SWAP, lower_game
from shaders import INSTANCE_VS, INSTANCE_BITS, INSTANCE_MASK, instance_vertex
from shaders import INSTANCE_PS, INSTANCE_OUTPUTS, GAME_OUTPUTS, trim_outputs, check_inputs
from shaders import check_shared_reads, check_raw_fetch
from shaders import LIGHT_PROGRAMS, LIGHT_MASK, THREE_LIGHT_MASK, LIGHT_OUTPUTS, lighting_name, lighting_vertex
from shaders import STRIP_PIXELS, GEOMETRY_PIXELS, MATERIAL_PIXELS, MATERIAL_MASK, material_pixel, material_name, POST_VS, check_material_layout
from shaders import GEOMETRY, SKIN_DEPTH, STATIC_DEPTH, COLOR_STRIPS, LIGHT_ALTERNATES, check_geometry, geometry_name, geometry_vertex
from shaders import ROOT, lower_internal
from shaders import COMPOSITE_PS, composite_pixel, vertex_outputs
from shaders import GREATER_NAMES, greater_pixel, alpha_source
from shaders import TONE_INPUTS, tone_shader, check_tone_blob
from shaders import SHADOW_PIXELS, shadow_name, shadow_pixel, check_shadow_blob
from shaders import BUMP_SHADOW, JOINT_SHADOW, SHADOW_VARIANTS, check_joint_output
from shaders import scene_math, scene_pixel, SCENE_PIXELS, join_predicates, join_cuts

for name in TONE_INPUTS:
    src = (OUT/'hlsl'/(name + '.hlsl')).read_text()
    path = OUT/'nx'/('tone_' + name)
    check_tone_blob(name, path.with_suffix('.blob').read_bytes())
    body = tone_shader(src, name).split('void main(', 1)[1]
    assert body.count('tfetch2D(') == 2
    if name.endswith('_vs'):
        assert body.count('nxExposure') == 3 and 'g_PushConstants.PixelShaderConstants + 240' in body
        assert 'nointerpolation out float4 oTexCoord1' in body and body.count('vfetchRaw(') == 2
    else:
        assert 'nointerpolation in float4 iTexCoord1' in body and 'g_fMiddleGray.x' not in body
        assert body.count('g_fMiddleGray.yyyy') == 1 and body.count('if (!alphaTestPasses(oC0.w)) discard;') == 1
        assert 'mulz(r0, g_fMiddleGray.yyyy) + float4(r2.xyz, r1.w)' in body
        assert body.count('nxTiny') == 3 and 'nxLuma.x + nxLuma.y + nxLuma.z' in body
        for old, new in (('0x3DE978D5', '0x00000000'), ('mulz(r0.www, r1.xyz)', 'mulz(r0.www, r1.xzy)'),
                         ('mulz(r0.w, g_fMiddleGray.y)', 'mulz(r0.w, g_fMiddleGray.z)')):
            assert old in src
            try:
                tone_shader(src.replace(old, new), name)
            except (AssertionError, ValueError):
                continue
            raise AssertionError('changed tone coefficients or outputs accepted')
        assert 's2_Texture' not in body and 's3_Texture' not in body
print('Exposure samples and c15.x moved together, scene and bloom still evaluated per pixel')

assert len(set(GREATER_NAMES)) == 4 and not set(GREATER_NAMES).intersection(SCENE_PIXELS)
for name in GREATER_NAMES:
    raw = (OUT/'hlsl'/f'{name}.hlsl').read_text()
    src = lower_game(raw, 'ps')
    path = OUT/'nx'/name
    specialized = greater_pixel(src)
    assert specialized == lower_game(greater_pixel(raw), 'ps') == path.with_suffix('.hlsl').read_text()
    assert specialized.replace('[[vk::constant_id(1)]] const uint nxAlphaGreater = 0;\n', '').replace(
        '    if (nxAlphaGreater != 0u) return alpha > g_AlphaThreshold;\n', '') == src
    glsl = path.with_suffix('.glsl').read_text()
    fast = alpha_source(glsl, greater=True)
    assert fast == path.with_suffix('.greater.glsl').read_text()
    assert fast.replace('#define SPIRV_CROSS_CONSTANT_ID_1 1u\n', '') == alpha_source(glsl)
    assert path.with_suffix('.alpha.dksh').read_bytes() != path.with_suffix('.greater.dksh').read_bytes()
    for bad in (src.replace('case 4: return alpha >', 'case 4: return alpha >='),
                src.replace('float reference = g_AlphaThreshold;', 'float reference = 0;'),
                src + '[[vk::constant_id(1)]] const uint conflict = 0;'):
        try:
            greater_pixel(bad)
        except AssertionError:
            continue
        raise AssertionError('unsupported alpha comparison accepted')
print('Four particle shaders keep the dynamic threshold, general alpha test and disabled path')

base = (OUT/'hlsl'/f'{COMPOSITE_PS}.hlsl').read_text()
original = lower_game(base, 'ps')
optimized = composite_pixel(original)
assert lower_game(composite_pixel(base), 'ps') == optimized
path = OUT/'nx'/COMPOSITE_PS
assert path.with_suffix('.hlsl').read_text() == optimized
assert optimized.replace('oC0.xyzw = r0.xyzw;', 'oC0.xyzw = max(r0.xyzw, r0.xyzw);') == original
for suffix in ('.glsl', '.alpha.glsl'):
    text = path.with_suffix(suffix).read_text()
    assert text.count(' = texture(') == 1 and 'max(' not in text and 'isnan(' not in text
    assert 'SPIRV_Cross_CombinednxTexture0nxSampler0, in_var_TEXCOORD0.xy' in text
    assert text.count('discard;') == 1
    check_inputs(text, COMPOSITE_PS)
for bad in (base.replace('max(r0.xyzw, r0.xyzw)', 'max(r0.xyzw, r1.xyzw)'),
            base.replace('oC0.xyzw = max(', 'r0.w = 0.0; oC0.xyzw = max('),
            base.replace('alphaTestPasses(oC0.w)', 'alphaTestPasses(r0.x)')):
    try:
        composite_pixel(bad)
    except AssertionError:
        continue
    raise AssertionError('unexpected composite shader accepted')
print('TU3 composite sample, coordinates, alpha test and fallback checks passed')

# Only these two programs can discard a saved RGB surface after the
# exact coverage and mask checks in PictureWrite. Each writes all MRTs.
for program in ('40bd4f8dc5aa241e', '13d190463f5d20e1'):
    code = (OUT/'nx'/(program+'_ps.hlsl')).read_text().split('void main(')[1]
    assert 'clip(' not in code and code.count('discard;') == 1
    assert 'if (!alphaTestPasses(oC0.w)) discard;' in code
    body = code.split('[branch] if (g_SpecConstants()')[0]
    assert 'if (' not in body and 'return;' not in body
    for i in range(3):
        assert re.search(rf'oC{i}\.xyzw? = ', body)
print('Three-channel brightness shaders overwrite all RGB targets without alpha testing')

step = '\tif (p0)\n\t{\n\t\tr0.x = r1.y;\n\t}\n'
assert join_predicates(step * 3).count("if (p0)") == 1
for unsafe in ("p0 = false;", "bool local = p0;", "clip(r2.x);", "ps = p0 ? r2.x : r1.x;"):
    middle = step.replace("r0.x = r1.y;", unsafe)
    assert join_predicates(step + middle + step) == step + middle + step
# Expand the vector comparison back into its four decisions before
# comparing to the original TU3 source. An intervening write, a different
# predicate or a missing component must never be folded.
def expand_cuts(body):
    def split(match):
        c, reg = match.groups()
        return ''.join(f'\tif (p0)\n\t{{\n\t\tclip(any(c255.{c} > {reg}.{i}) ? -1 : 1);\n\t}}\n'
                       for i in 'xyzw')
    return re.sub(r'\tif \(p0\)\n\t\{\n\t\tclip\(any\(c255\.([xyzw])\1\1\1 > (r\d+)\.xyzw\) \? -1 : 1\);\n\t\}\n',
                  split, body)


merged = '\n\tif (p0)\n\t{\n\t\tclip(any(c255.xxxx > r5.xyzw) ? -1 : 1);\n\t}\n'
cuts = expand_cuts(merged)
assert cuts.count('clip(') == 4 and join_cuts(cuts) == merged
for unsafe in (cuts.replace('r5.z', 'r5.x'), cuts.replace('p0', '!p0', 1),
               cuts.replace('\n\t}', '\n\t\tr5.y = 0.0;\n\t}', 1)):
    assert join_cuts(unsafe) == unsafe
assert 'dotz(-r0.xyz, r0.xyz)' in scene_math('void main() { x = dotz(-r0.xyz, r0.xyz); }')
for name in SCENE_PIXELS:
    base = (OUT/'hlsl'/(name+'.hlsl')).read_text()
    path = OUT/'nx'/name
    optimized = scene_pixel(base)
    assert lower_game(optimized, 'ps') == scene_pixel(lower_game(base, 'ps'))
    assert lower_game(optimized, 'ps') == path.with_suffix('.hlsl').read_text()
    for pattern in (r'tfetch2D\([^\n]+', r'clip\([^\n]+', r'g_Booleans\([^\n]+',
                    r'if \(!alphaTestPasses[^\n]+', r'memExport\([^\n]+'):
        assert re.findall(pattern, base) == re.findall(pattern, expand_cuts(optimized))
    for suffix in ('.glsl', '.alpha.glsl'):
        check_inputs(path.with_suffix(suffix).read_text(), name)
print(f'{len(SCENE_PIXELS)} scene pixels retain every texture fetch, clipping and alpha test')

assert len(SHADOW_PIXELS) == 11
# The two-texture detail shader keeps its original shadow calculations.
assert 0x69a5e20f742a2289 not in SHADOW_PIXELS
assert SHADOW_PIXELS.keys() | {0x69a5e20f742a2289} == (
    {p for _, p, _ in GEOMETRY_PIXELS} | {int(INSTANCE_PS[:16], 16)})
for ps, (mask, left, right) in SHADOW_PIXELS.items():
    path = OUT/'nx'/shadow_name(ps)
    src = (OUT/'hlsl'/f'{ps:016x}_ps.hlsl').read_text()
    fast = shadow_pixel(src, ps)
    assert mask & 3 == 3 and lower_game(fast, 'ps') == path.with_suffix('.hlsl').read_text()
    original = scene_pixel(src)
    for pattern in (r'tfetch2D\([^\n]+', r'clip\([^\n]+', r'if \(!alphaTestPasses[^\n]+', r'memExport\([^\n]+'):
        assert re.findall(pattern, original) == re.findall(pattern, fast)
    for bit in (1, 2, 512, 1024):
        token = f'g_Booleans(4) & {bit}u'
        assert fast.count(token) == (0 if mask & bit else original.count(token))
    check_shadow_blob(ps, path.with_suffix('.blob').read_bytes())
    product = f'mulz({left}, {right})'
    assert fast.count('float nxShadow = 1.0;') == 1
    assert fast.rindex('tfetch2D(') < fast.index('float nxShadow = 1.0;')
    assert fast.count('nxRatio = mulz(nxBias, clamp(rcp(nxSum), FLT_MIN, FLT_MAX))') == 1
    assert fast.count('nxLog = clamp(log2(abs(nxRatio)), FLT_MIN, FLT_MAX)') == 1
    assert 'nxShadow = mulz(' in fast
    assert 'nxPower = select(abs(nxLog) < asfloat(0x00800000), 0.0, nxLog)' in fast
    assert 'nxExp = nxUniform(exp2(nxPower), ShadowData.y) + ShadowData.w' in fast
    assert 'ShadowData.z' not in fast.split('void main(')[1].split('float nxShadow = 1.0;')[1].split('nxShadow = mulz(')[0]
    fields = ['ShadowData']
    if ps in BUMP_SHADOW:
        fields += ['BumpFactor', 'DirLightCol0', 'DirLightCol1']
        assert not re.search(r'mulz\([^,]+, (?:BumpFactor|DirLightCol)', fast)
    for name in fields:
        bad = src.replace('#define ' + name + ' ', '#define moved_')
        assert bad != src
        try:
            shadow_pixel(bad, ps)
        except AssertionError:
            continue
        raise AssertionError(f'accepted changed row for {name} in {ps:x}')
    compiled = path.with_suffix('.glsl').read_text()
    base_glsl = (OUT/'nx'/f'{ps:016x}_ps.glsl').read_text()
    for call in ('log2(', 'exp2(', 'texture('):
        assert compiled.count(call) == base_glsl.count(call) > 0
    start = compiled.rindex('texture(')
    assert 'SPIRV_CROSS_BRANCH' in compiled[start:compiled.index('log2(', start)]
    for bad in (src.replace('g_Booleans(4) & 1u', 'g_Booleans(4) & 8u'),
                src.replace('ShadowData.z', 'ShadowData.y'),
                src.replace('ShadowMapSamp_SamplerDescriptorIndex, r', 'TextureSampler_SamplerDescriptorIndex, r'),
                src.replace(product, '1.0', 1),
                re.sub(r'(\n\t)([^\n]*' + re.escape(product) + ')', rf'\1{right} = 0.4;\1\2', src, count=1)):
        try:
            shadow_pixel(bad, ps)
        except (AssertionError, ValueError):
            continue
        raise AssertionError(f'unverified shadow predicate accepted for {ps:x}')
print(f'{len(SHADOW_PIXELS)} shadow programs retain all taps and live clip conditions')

assert len(SHADOW_VARIANTS) == len(set(SHADOW_VARIANTS)) == 15
for ps, vs in JOINT_SHADOW.items():
    path = OUT/'nx'/shadow_name(ps, True)
    src = (OUT/'hlsl'/f'{ps:016x}_ps.hlsl').read_text()
    fast = shadow_pixel(src, ps, True)
    assert lower_game(fast, 'ps') == path.with_suffix('.hlsl').read_text()
    clips = re.findall(r'clip\([^\n]+', shadow_pixel(src, ps))
    assert len(clips) == 2 and sum('.xyzw)' in c for c in clips) == 1
    removed, = [c for c in clips if '.xyzw)' in c]
    assert fast == shadow_pixel(src, ps).replace(removed, '')
    check_shadow_blob(ps, path.with_suffix('.blob').read_bytes(), True)
    try:
        shadow_pixel(src.replace('#define SupDel ', '#define Other '), ps, True)
    except (AssertionError, ValueError):
        pass
    else:
        raise AssertionError('accepted a different joint mask')
    profile, = [p for p in GEOMETRY if p[:2] == (vs, ps)]
    for three, mode in geometry_modes(profile):
        if mode != VertexMode.DIRECTIONAL_FULL and not (mode.fog and not mode.paired):
            continue
        vs_src = (OUT/'nx'/geometry_name(profile, three, mode)).with_suffix('.hlsl').read_text()
        check_joint_output(vs_src, profile)
        for old, new in [('packed0.w >> 24u', 'packed0.w >> 16u'),
                         ('0x3DCCCCCD', '0x7F800000'), ('oTexCoord6.xy =', 'oTexCoord6.yx =')]:
            try:
                check_joint_output(vs_src.replace(old, new), profile)
            except AssertionError:
                continue
            raise AssertionError(f'accepted changed joint output in {vs:x}')
print(f'{len(JOINT_SHADOW)} skinned shadow pairs retain all taps with an empty joint mask')

for name in ('present_ps', 'present_single_ps'):
    original = (ROOT/'src/gpu/shaders'/f'{name}.hlsl').read_text()
    shader = OUT/'nx'/name
    assert shader.with_suffix('.hlsl').read_text() == lower_internal(original, name)
    glsl = shader.with_suffix('.glsl').read_text()
    assert 'GammaTableIndex' in glsl and glsl.count('texelFetch(') == 3
    assert glsl.count('textureLod(') == 1
    if name == 'present_single_ps':
        assert glsl.splitlines()[1].endswith(' texb=0:0:4,1:8:65535 vin=')
        assert all(v not in glsl for v in ('textureSize(', 'dFdx', 'dFdy', 'for ('))
    else:
        assert all(v in glsl for v in ('textureSize(', 'dFdx', 'dFdy', 'for ('))
print('Full-window and general presentation filters verified with gamma interpolation')

assert len(MATERIAL_PIXELS) == len({p for v, p, r in MATERIAL_PIXELS}) == 18
assert MATERIAL_MASK == 3
geometry_pairs = {(v, p) for v, p, *_ in LIGHT_PROGRAMS} | set(LIGHT_ALTERNATES.items())
assert {(v, p) for v, p, _ in GEOMETRY_PIXELS} <= geometry_pairs
assert {f'{p:016x}_ps' for v, p, _ in GEOMETRY_PIXELS + STRIP_PIXELS} == set(SCENE_PIXELS)
assert not ({(v, p) for v, p, _ in MATERIAL_PIXELS if (v, p, _) not in GEOMETRY_PIXELS} & geometry_pairs)
for program in MATERIAL_PIXELS:
    vs, ps, register = program
    name = f"{ps:016x}_ps"
    base = (OUT/'hlsl'/(name+'.hlsl')).read_text()
    original = lower_game(base, 'ps')
    if vs == POST_VS:
        path = OUT/'nx'/material_name(program)
        optimized = material_pixel(original, program)
        assert lower_game(material_pixel(base, program), 'ps') == optimized
        assert path.with_suffix('.hlsl').read_text() == optimized
        for suffix in ('.glsl', '.alpha.glsl'):
            text = path.with_suffix(suffix).read_text()
            generic = (OUT/'nx'/name).with_suffix(suffix).read_text()
            check_material_layout(program, text, generic)
            assert text.count("texture(") == generic.count("texture(") > 0
            assert text.count("discard;") == generic.count("discard;")
        if register in ("horizontal", "vertical"):
            taps = 5 if register == "horizontal" else 4
            body = optimized.split('void main(', 1)[1]
            assert body.count('tfetch2D(') == taps and 'dotz(' not in body and 'mulz(' not in body
            assert text.count('texture(') == taps
            weight = '0x3D800000' if taps == 5 else '0x3E000000'
            try:
                material_pixel(base.replace(weight, '0x00000000'), program)
            except AssertionError:
                pass
            else:
                raise AssertionError('accepted a changed shadow kernel')
        bad = base.replace("tfetch2D(", "unexpected(")
        try:
            material_pixel(bad, program)
        except AssertionError:
            continue
        raise AssertionError('accepted changed taps')
    # Independently identify the single multiply whose right side must
    # be zero in the guarded program. Everything else stays live unless
    # DXC proves it unused, including the four SupDel cuts.
    gate = {
        0x45fbd24ec456f394: "r1.w, r4.x", 0x1de6b1fa6435a056: "r2.x, r0.x",
        0xc977b75fe38d1382: "r2.w, r1.w", 0x3a55802bc9c3d94f: "r4.w, r6.x",
        0x7f43728b7abae8fc: "r1.z, r2.w", 0x5e3a666b748e4ab2: "r0.z, r2.w",
        0x6b73ef334f5b4ae3: "r3.z, r6.x", 0xf7bec68d4b861b81: "r0.w, r4.w",
        0x855d739ccff31104: "r0.y, r0.x", 0x6a0b41f22f54ebfd: "r0.x, r6.x",
        0x69a5e20f742a2289: "r0.y, r0.x", 0x981c9e8b0411260c: "r4.y, r4.x",
        0x5d68da19b900e295: "r3.y, r0.z", 0x483048e829ed8aed: "r0.z, r1.x",
        0x9fccac1cb2a62a12: "r0.z, r5.x",
    }[ps]
    product = f"mulz({gate})"
    assert product in base
    expected = base.replace(f"ps = -abs({register}) > 0.0;", "ps = 0.0;")
    expected = expected.replace("g_Booleans(4) & 1u", "0u").replace("g_Booleans(4) & 2u", "0u")
    expected = expected.replace(product, '0.0', 1)
    if program in GEOMETRY_PIXELS + STRIP_PIXELS:
        expected = scene_math(expected)
    if ps == 0x45fbd24ec456f394:
        expected = expected.replace('r2.xyz = mulz(r2.yzw, r2.xxx);',
                                    'r2.xyz = select(abs(r2.yzw) < asfloat(0x00800000), (float3)0.0, r2.yzw);')
        for bad in (base.replace('0x3F800000, 0x0, 0x0, 0x0', '0x3F800001, 0x0, 0x0, 0x0'),
                    base.replace('r2.x = select(r0.y ==', 'r2.x = select(r0.z ==')):
            assert bad != base
            try:
                material_pixel(bad, program)
            except AssertionError:
                continue
            raise AssertionError('accepted altered unit shadow multiplier')
    assert material_pixel(base, program) == expected
    assert material_pixel(original, program) == lower_game(expected, 'ps')
    path = OUT/'nx'/material_name(program)
    assert path.with_suffix('.hlsl').read_text() == lower_game(expected, 'ps')
    for suffix in ('.glsl', '.alpha.glsl'):
        text = path.with_suffix(suffix).read_text()
        check_inputs(text, material_name(program))
        check_shared_reads(text, name)
        ref = (OUT/'nx'/(name+suffix)).read_text()
        check_material_layout(program, text, ref)
        assert "Shared.sc[108].z" in text
        assert text.count('discard;') == ref.count('discard;') - int("g_Booleans(4) & 2u" in base)
        def slots(shader):
            return set(re.findall(r'layout\(location = (\d+)\) in vec4', shader))
        assert slots(text) <= slots(ref)
    invalid = [base.replace(" & 1u", " & 4u"), base.replace(f"-abs({register})", f"abs({register})"),
               base + "g_Booleans(4)", base.replace(product, "0.0"),
               base.replace("if (((g_Booleans(4) & 1u) != 0) == true)",
                            "if (((g_Booleans(4) & 1u) != 0) == false)")]
    if "g_Booleans(4) & 2u" in base:
        invalid.append(base.replace("g_Booleans(4) & 2u", "g_Booleans(4) & 8u"))
    cut = base.index('\n',base.index('>= 0.0;',base.index('g_Booleans(4) & 1u')))
    cut = base.index('}',cut)+1
    invalid.append(base[:cut] + '\n\t' + gate.split(', ')[1] + ' = 1.0;' + base[cut:])
    for bad in invalid:
        try:
            material_pixel(bad, program)
        except AssertionError:
            pass
        else:
            raise AssertionError(f"accepted changed pixel guard in {name}")
print("15 materials and 3 post effects verified with both alpha variants")

# Every half pattern and every combination of the two byte-sized joint
# IDs. The branch uses a bit test because an ordered float comparison
# treats unordered weights as false on the Vulkan test path.
for raw in range(65536):
    half, = struct.unpack('<e', struct.pack('<H', raw))
    bits, = struct.unpack('<I', struct.pack('<f', half))
    magnitude = bits & 0x7fffffff
    assert (magnitude == 0) == (raw in (0, 0x8000))
    assert not magnitude or magnitude >= 0x00800000
    packed = (raw << 16) | 0xa55a
    swapped = int.from_bytes(packed.to_bytes(4, 'little'), 'big')
    assert ((packed >> 16) & 255, packed >> 24) == ((swapped >> 8) & 255, swapped & 255)
    assert (packed >> 24, (packed >> 16) & 255) == (swapped & 255, (swapped >> 8) & 255)

from shaders import SIGNED_LIGHT_RGB, positive_rgb
positive_test = Path(__file__).with_name('lighting_vertex.h').read_text().split('bool positiveRGB(')[1].split('}')[0]
assert tuple(int(h, 16) for h in re.findall(r'vs != (0x[0-9a-f]+)ULL', positive_test)) == SIGNED_LIGHT_RGB
try:
    positive_rgb('nxColor(r1.xyx, DirLightCol(3).xyz)', 1)
except AssertionError:
    pass
else:
    raise AssertionError('mixed color scalar accepted')

for vs in [INSTANCE_HASH] + [p[0] for p in LIGHT_PROGRAMS]:
    first, hemi, ambient = projection_profile(vs)
    for folder in ('nx', 'hlsl'):
        src = (OUT/folder/f'{vs:016x}_vs.hlsl').read_text()
        original = (instance_vertex(src, INSTANCE_BITS[0], VertexMode.FULL) if vs == INSTANCE_HASH else
                    geometry_vertex(src, next(p for p in GEOMETRY if p[0] == vs), False))
        optimized = directional_vertex(original, vs)
        if vs != INSTANCE_HASH:
            expected = 4 if vs == 0x50fbc464c050f4dc else 6 if vs == 0xd7a4920fb48702d3 else 8
            if vs in SIGNED_LIGHT_RGB:
                expected = 0
            assert optimized.count('nxLightColor(') == expected + 1
        body = optimized.split('void main(')[1]
        assert body.count('nxProject(') == 2 and body.count('nxProjectY(') == 1
        assert ('HemisphereMat(' in body) == (hemi == 'Dynamic')
        assert ('AmbientLightP2.xyz' in body and
                bool(re.search(r'nxColor\(r\d+\.[xyzw]+, AmbientLightP2\.xyz\)', body)) == ambient)
        assert body.count('nxShadowY(') == 1
        matrix = 'ShadowMat_WLPB' if vs == INSTANCE_HASH else 'ShadowMat_LPB'
        assert body.count(matrix + '(') == 4
        mutations = [original.replace(matrix + '(2)', matrix + '(1)'),
                     original.replace('g_Booleans(0) & 1u', 'g_Booleans(0) & 8u')]
        if vs == INSTANCE_HASH:
            mutations.append(original.replace('r7.w = 1.0;', 'r7.w = 0.0;'))
        if vs in (INSTANCE_HASH, 0x63dba211f09cfa2e, 0x736d6a13f0311afd,
                  0xcf9def7451f09e23, 0xd7a4920fb48702d3):
            assert len(re.findall(r'(r\d+)\.w \+ mulz\(\1\.w, 1\.0\)', body)) == 1
            mutations.append(original.replace(', c255.yyyy);', ', c255.xxxx);'))
        if vs in (0x736d6a13f0311afd, 0xcf9def7451f09e23, 0xe70e22c9b3ad0486):
            assert body.count('nxCameraSq') == 3
            mutations.append(original.replace('if (((2u) != 0) == true)', 'if (p0)'))
            pos = re.search(r'= -(r\d+)\.([xyzw])[xyzw]{2} \+ CamPos\.xyz;', original)
            mutations.append(original.replace('+ CamPos.xyz;', f'+ CamPos.xyz; {pos[1]}.{pos[2]} = 0.0;', 1))
        for changed in mutations:
            try:
                directional_vertex(changed, vs)
            except AssertionError:
                continue
            raise AssertionError('accepted a change in the reflection or camera distance operands')
        missing = [matrix, 'ViewProj' if first == 29 else 'WorldViewProj']
        if vs != INSTANCE_HASH:
            missing.append('PointLightAtt')
            shared = 1 if vs in (0x50fbc464c050f4dc, 0x776907c0bbff3a2c, 0xd7a4920fb48702d3,
                                 0x7d7b9634653fdb27, 0xc0a01b9997dac5c8) else 2
            assert body.count('precise float3 nxLightVector') == shared
            assert body.count('precise float3 nxProduct') == 4 * shared
            # Swapping two direction indices can leave all the usual
            # register counts intact while changing diffuse or specular.
            changed = original.replace('-DirLightVec(2).', '-DirLightVec(1).')
            assert changed != original
            try:
                directional_vertex(changed, vs)
            except AssertionError:
                pass
            else:
                raise AssertionError("accepted a change in the light sequence")
            assert body.count('PointLightAtt(') == 8 and 'PointLightAtt(0).y' not in body
            assert not re.search(r'mulz\(.*-DirLightVec', body)
            assert len(re.findall(r'nxNonzero\(r\d+\.[xyzw], PointLightAtt\([0-3]\)\.x\)', body)) == 4
        if hemi != 'Dynamic':
            missing.append('HemisphereMat')
        if ambient:
            missing.append('AmbientLightP2')
        for name in missing:
            try:
                directional_vertex(original.replace('#define ' + name, '#define OtherConstant'), vs)
            except AssertionError:
                continue
            raise AssertionError(f'accepted a changed {name} mapping')
for name in UNORM_INPUTS:
    check_unorm_blob(name, (OUT/'nx'/('unorm_' + name + '.blob')).read_bytes())
    if name in UNORM_INPUTS[2:]:
        detail = name in UNORM_INPUTS[2:5]
        slot = int(detail)
        sampler = 'TextureSampler2' if detail else 'TextureSampler'
        src = lower_game((OUT/'hlsl'/(name + '.hlsl')).read_text(), 'ps')
        for kind in ('Texture2D', 'Sampler'):
            decl = f'#define {sampler}_{kind}DescriptorIndex nx{kind.removesuffix("2D")}{slot}'
            assert decl in src
            try:
                unorm_pixel(src.replace(decl, decl[:-1] + str(1 - slot)), name)
            except AssertionError:
                continue
            raise AssertionError('unverified shadow texture binding')
        if name.startswith('6a0b'):
            body = unorm_pixel(src, name)
            assert 'r5.xzw = r5.xzw + r5.xzw;' in body
            assert 'select(abs(r0.zyx) < asfloat(0x00800000)' in body
            assert 'r3.xyzw = mulz(r5.yxzw, r3.wxyz);' in body
print('UNORM material texture bindings and input ranges verified')
for name in PARTICLE_KEYS:
    vertex = name == PARTICLE_VS
    src = (OUT/'hlsl'/(name + '.hlsl')).read_text()
    code = particle_shader(src, name)
    if vertex:
        assert 'nointerpolation out float4 oColor0' in code and code.count('7u * iInstanceId') == 7
        changes = (('WorldMtx(1)', 'WorldMtx(2)'), ('WorldViewProj(3)', 'WorldViewProj(2)'),
                   ('oColor0 = 0.0;', 'oColor0 = 1.0;'))
    else:
        assert 'nointerpolation in float4 iColor0' in code and 'oC0.w > g_AlphaThreshold' in code
        changes = (('ColorParam.w', 'ColorParam.y'), ('alpha > reference;', 'alpha >= reference;'))
    for before, after in changes:
        assert before in src
        try:
            particle_shader(src.replace(before, after), name)
        except AssertionError:
            continue
        raise AssertionError('accepted changed particle transform, color or alpha comparison')
    check_particle_blob(name, (OUT/'nx'/('particle_' + name + '.blob')).read_bytes())

for folder in ('nx', 'hlsl'):
    def source(vs):
        return (OUT/folder/f'{vs:016x}_vs.hlsl').read_text()
    depth = geometry_vertex(source(SKIN_DEPTH[0]), SKIN_DEPTH, False)
    ortho = directional_vertex(depth, SKIN_DEPTH[0])
    assert ortho.count('ViewProj(') == depth.count('ViewProj(')
    assert 'mulz(' not in ortho.split('precise float3 nxP = ')[1]
    for bad in (depth.replace('ViewProj(0)', 'ViewProj(1)'), depth.replace('.yyyy, ViewProj(2)', '.xxxx, ViewProj(2)'),
                depth.replace('#define ViewProj', '#define MovedViewProj')):
        try:
            directional_vertex(bad, SKIN_DEPTH[0])
        except AssertionError:
            continue
        raise AssertionError('accepted altered depth projection')
    skin = next(p for p in GEOMETRY if p[0] == 0xe70e22c9b3ad0486)
    original = source(skin[0])
    assert 'abs(r0.w) >= 0.0' not in geometry_vertex(original, skin, False)
    for write in ('r1.w = r1.z;', 'r1.xyzw = r0.xyzw;'):
        bad = original.replace('ps = trunc(r1.w);', write + '\n\tps = trunc(r1.w);')
        try:
            geometry_vertex(bad, skin, False)
        except AssertionError:
            continue
        raise AssertionError('accepted overwritten joint ID')

    skin32 = next(p for p in GEOMETRY if p[0] == 0xd03a50e8a124940e)
    frame = source(skin32[0])
    native = geometry_vertex(frame, skin32, False)
    assert 'r0.yz = float2(packed0.w >> 24u, (packed0.w >> 16u) & 255u);' in native
    assert 'r6.xyz = nxP.xyz;' in native and 'r1.yzw = nxN.xzy;' in native
    for bad in (frame.replace('r0.yz = vfetchRaw', 'r0.zy = vfetchRaw'),
                frame.replace('vfetchIndex = r0.y;', 'vfetchIndex = r0.z;', 1),
                frame.replace('r4.yyy', 'r4.xxx'),
                frame.replace('r1.yzw = mulz(r2.yxz', 'r1.yzw = mulz(r2.xyz')):
        try:
            geometry_vertex(bad, skin32, False)
        except (AssertionError, ValueError):
            continue
        raise AssertionError('accepted altered 32-byte skin program')

for v in (0x18161e8508c7fb4d, 0x628d7474badf8c87, 0x776907c0bbff3a2c, 0x9373e6b1b65c15fb):
    profile = next(g for g in GEOMETRY if g[0] == v)
    for folder in ('nx', 'hlsl'):
        raw = (OUT/folder/f'{v:016x}_vs.hlsl').read_text()
        fast = geometry_vertex(raw, profile, False)
        assert 'in uint4 packed0' in fast
        assert ('in uint packed1' if v != 0x9373e6b1b65c15fb else 'in uint2 packed1') in fast
        assert 'packed1.y' not in fast
        for bad in (raw.replace(', 4, 31, false, true, 0, false).xy;', ', 4, 31, false, true, 0, false).yx;'),
                    raw.replace('vfetchIndex, 95, ', 'vfetchIndex, 95, 7', 1)):
            try:
                geometry_vertex(bad, profile, False)
            except (ValueError, AssertionError):
                continue
            raise AssertionError('accepted changed static mesh UV order or stride')

assert len(GEOMETRY) == 18 and len(COLOR_STRIPS) == 2 and len(STATIC_DEPTH) == 2 and len(LIGHT_ALTERNATES) == 4
for program in GEOMETRY:
    base = (OUT/'nx'/f"{program[0]:016x}_vs.hlsl").read_text()
    for three, mode in geometry_modes(program):
        path = OUT/'nx'/geometry_name(program, three, mode)
        assert geometry_vertex(base, program, three, mode) == path.with_suffix('.hlsl').read_text()
        check_geometry(path.with_suffix('.glsl').read_text(), program, mode)
        if program in COLOR_STRIPS:
            assert not three and mode in (VertexMode.FULL, VertexMode.PAIRED)
            text = path.with_suffix('.hlsl').read_text()
            for b in (1, 4, 512, 1024, 2048, 4096):
                read = f'g_Booleans(0) & {b}u'
                assert base.count(read) == text.count(read)
            for bad in (base.replace('0, false).zyxw;', '0, false).wxyz;'),
                        base.replace('0, false).yx;', '0, false).xy;'),
                        base.replace('g_Booleans(0) & 8388608u', 'g_Booleans(0) & 8u')):
                assert bad != base
                try:
                    geometry_vertex(bad, program, three, mode)
                except (ValueError, AssertionError):
                    continue
                raise AssertionError("accepted changed vertex color, UV order or fog flag")
        if program in STATIC_DEPTH:
            assert program[1] == 1 and not three and mode == VertexMode.FULL
            assert 'in uint3 packed0' in path.with_suffix('.hlsl').read_text()
            assert 'out vec4 out_var_' not in path.with_suffix('.glsl').read_text()
            for bad in (base.replace('21 + min(INDEX, 234)', '22 + min(INDEX, 234)'),
                        base.replace('0, 57, false, true', '1, 57, false, true'),
                        base.replace('r1.zzzz, WorldViewProj(2)', 'r1.yyyy, WorldViewProj(2)')):
                assert bad != base
                try:
                    geometry_vertex(bad, program, three, mode)
                except (ValueError, AssertionError):
                    continue
                raise AssertionError("accepted altered depth transform")
        if program[3]:
            source = path.with_suffix('.hlsl').read_text()
            assert source.count('[branch] if ((asuint(') == 1
            bad = path.with_suffix('.glsl').read_text().replace('<< 1u) != 0u)', '<< 1u) > 1u)')
            try:
                check_geometry(bad, program, mode)
            except AssertionError:
                pass
            else:
                raise AssertionError("accepted altered skin weight branch")
            text = path.with_suffix('.glsl').read_text()
            for changed in (text.replace(' < Palette.boneMeta.x', ' <= Palette.boneMeta.x'),
                            text.replace('24u) < Palette.boneMeta.x', '16u) < Palette.boneMeta.x'),
                            text.replace('255u) < Palette.boneMeta.x', '127u) < Palette.boneMeta.x'),
                            text.replace('boneRow[768]', 'boneRow[767]')):
                try:
                    check_geometry(changed, program, mode)
                except (AssertionError, ValueError):
                    continue
                raise AssertionError("accepted unsafe skin prefix or changed palette layout")
            mutated = base.replace('.wzxy, ', '.wzyx, ', 1)
            try:
                geometry_vertex(mutated, program, three, mode)
            except (ValueError, AssertionError):
                pass
            else:
                raise AssertionError("accepted altered joint swizzle")
        if mode == VertexMode.PAIRED:
            assert paired_vertex(geometry_vertex(base, program, three)) == path.with_suffix('.hlsl').read_text()
        if mode in (VertexMode.DIRECTIONAL, VertexMode.DIRECTIONAL_FULL) or mode.fog:
            ref = geometry_vertex(base, program, three, VertexMode.PAIRED if mode.paired else VertexMode.FULL)
            compiled = path.with_suffix('.hlsl').read_text()
            expected = directional_vertex(ref, program[0], mode.fog, mode.curve)
            if mode.curve:
                assert mode.fog and mode.points is None
                for i in range(4):
                    name = f'PointLightAtt({i}).'
                    rows = [line.strip() for line in ref.splitlines() if name in line]
                    assert rows and any(name + x in line for x in ('xy', 'y') for line in rows)
                    assert rows == [line.strip() for line in compiled.splitlines() if name in line]
            if mode.points is not None:
                assert mode.fog and not three and mode.points in (0, 1)
                expected = expected.replace('g_Booleans(0) & 512u', '512u' if mode.points else '0u')
                expected = expected.replace('g_Booleans(0) & 1024u', '0u')
                if mode.dark:
                    assert mode.points == 1 and 'PointLightPos(0).w > ' in compiled
                    orig = next(t for t in expected.splitlines() if 'PointLightCol(0).' in t)
                    expected = expected.replace(orig, orig.split(' = ')[0] + ' = (float3)0.0;')
                    assert 'PointLightCol(0).' not in compiled
                for bit in (512, 1024, 2048, 4096):
                    assert f'g_Booleans(0) & {bit}u' not in compiled
            assert expected == compiled
            if mode.fog:
                assert compiled.count('precise float nxFarFog =') == 1
                assert compiled.count('[branch] if (FogNearMiddleFar.y > nxD)') == 1
                assert 'nxColor(nxY.xxx, -FogMiddleCol.xyz) + FogMiddleCol.xyz' in compiled
                assert 'FogFarCol.' not in compiled and 'FogMiddleCol.xyz' in compiled
                for changed in (ref.replace('FogNMFdist.xy', 'FogNMFdist.yx', 1),
                                ref.replace('#define FogFarCol ', '#define InvalidCol ', 1),
                                ref.replace('FogNearMiddleFar.xyz >', 'FogNearMiddleFar.xyz >=', 1)):
                    assert changed != ref
                    try:
                        directional_vertex(changed, program[0], True, mode.curve)
                    except AssertionError:
                        continue
                    raise AssertionError("accepted changed fog arithmetic or registers")
        bad = base.replace('vfetchRaw(vfetchIndex, 95,', 'vfetchRaw(vfetchIndex, 93,')
        try:
            geometry_vertex(bad, program, three, mode)
        except (ValueError, AssertionError):
            continue
        raise AssertionError("accepted changed vertex stream")
assert sum(len(geometry_modes(p)) for p in GEOMETRY) == 257
print("257 geometry programs verified with guarded byte indices and integer vertex inputs")

def expected_outputs(src, expected):
    # Check whole assignments independently of the generator's regex.
    lines = src.splitlines(keepends=True)
    count = 0
    for i, line in enumerate(lines):
        if line.strip() in ('ps = -abs(r0.w) > 0.0;', 'ps = -abs(r0.x) > 0.0;'):
            lines[i] = line.replace(line.strip(), 'ps = 0.0;')
        if line.strip() == 'ps = max(AmbientLightP1.w, AmbientLightP1.w);':
            lines[i] = line.replace(line.strip(), 'ps = AmbientLightP1.w;')
        if not line.lstrip().startswith(('oTexCoord', 'oColor')) or ' = max(' not in line:
            continue
        dst, args = line.split(' = max(')
        a, b = args.removesuffix(');\n').split(', ')
        assert a == b and a.startswith('r')
        lines[i] = f'{dst} = {a};\n'
        count += 1
    assert count == expected
    return ''.join(lines)


sample = "void main()\n{\n" + "".join(f"oTexCoord{i}.xy = max(r0.yx, r0.yx);\n" for i in range(4))
other = ("oColor0.xy = max(r0.xy, r1.xy);\noColor1.xy = max(r1.xy, r1.yx);\n"
         "ps = abs(r0.w) >= 0.0;\nps = -abs(r0.y) >= 0.0;\nps = max(AmbientLightP1.w, AmbientLightP1.x);\n"
         "oPos.xy = max(r1.xy, r1.xy);\nr2.xy = max(r2.xy, r2.xy);\n}\n")
assert vertex_outputs(sample + other) == sample.replace('max(r0.yx, r0.yx)', 'r0.yx') + other
try:
    vertex_outputs(sample + 'r0.xy = oTexCoord0.xy;\n}\n')
except AssertionError:
    pass
else:
    raise AssertionError("varying read after write accepted")
assert len(set((v, p) for v, p, _, _ in LIGHT_PROGRAMS)) == len(LIGHT_PROGRAMS)
for program, stores in zip(LIGHT_PROGRAMS, (4, 5, 6, 6, 6, 4, 5, 6, 6, 5, 4, 4, 4), strict=True):
    v, p, flags, matrix = program
    name = f"{v:016x}_vs"
    for three in (False, True):
        fixed = flags | (0xe00 if three else 0)
        for directory in ("hlsl", "nx"):
            src = (OUT/directory/(name + ".hlsl")).read_text()
            fast = lighting_vertex(src, program, three)
            expected = src.replace("uint endian = constant.y & 3;", "uint endian = 2u;")
            for bit in (2, 4, 8, 32, 64, 128, 256, *((512, 1024, 2048) if three else (2048, 4096))):
                expected = expected.replace(f"g_Booleans(0) & {bit}u", f"{bit & fixed}u")
            expected = expected_outputs(expected, stores)
            keep = v in (0x18161e8508c7fb4d, 0x628d7474badf8c87, 0x776907c0bbff3a2c, 0x9373e6b1b65c15fb)
            if keep:
                assert fast.count('if (p0)') == expected.count('if (p0)')
            assert fast == scene_math(expected, merge_predicates=not keep)
        assert fast == (OUT/"nx"/(lighting_name(program, three) + ".hlsl")).read_text()
    assert flags == (0x1e2 if v in (0xd03a50e8a124940e, 0x18161e8508c7fb4d) else 0x1ea if matrix else 0xea)
    assert not LIGHT_MASK & (1 | 512 | 1024) and not THREE_LIGHT_MASK & (1 | 4096)
    pixel = f"{p:016x}_ps"
    for suffix in (".glsl", ".alpha.glsl"):
        glsl = (OUT/"nx"/(pixel + suffix)).read_text()
        check_inputs(glsl, pixel)
        for location in GAME_OUTPUTS - LIGHT_OUTPUTS[p]:
            try:
                check_inputs(glsl + f"\nlayout(location = {location}) in vec4 in_var_missing;", pixel)
            except ValueError:
                continue
            raise AssertionError("unexpected pixel input accepted")
print(f"{2 * len(LIGHT_PROGRAMS)} lighting variants verified against guarded flags, byte order and fragment inputs")

shared = "layout(binding = 2, std140) uniform type_Shared { uvec4 sc[110]; } Shared;\n"
for index in (40, 41, 42, 88, 89, 90, 91, 107, 108):
    check_shared_reads(shared + f"x = Shared.sc[{index}u];", "valid")
for index in range(88, 92):
    try:
        check_shared_reads(shared + f"x = Shared.sc[{index}u];", "native inputs", fetch=False)
    except ValueError:
        continue
    raise AssertionError(index)
for read in ("sc[0]", "sc[39u]", "sc[43]", "sc[87]", "sc[92]", "sc[106]", "sc[109]",
             "sc[i]", "sc[88 + i]", "sc [42u]", "other[40]"):
    try:
        check_shared_reads(shared + f"x = Shared.{read};", "invalid")
    except ValueError:
        continue
    raise AssertionError(read)
raw = "void main() { vfetchRaw(vfetchIndex, 95, 6); }"
check_raw_fetch(raw, "valid", 1 << 31)
for source in (raw.replace("95", "88"), raw.replace("95", "i"), raw + "vfetchElement(1);"):
    try:
        check_raw_fetch(source, "invalid", 1 << 31)
    except ValueError:
        continue
    raise AssertionError(source)

# uint32 arithmetic is shared by C++ and this HLSL function. Every mode is
# linear in the bits of v, so the 32 basis vectors also cover all bit patterns.
test = r"""
#include <cassert>
#include <cstdint>
#include <random>
using uint = uint32_t;
uint select(bool take, uint a, uint b) { return take ? a : b; }
bool or(bool a, bool b) { return a || b; }
""" + NX_SWAP + "\n" + NX_FETCH_SWAP + r"""
int main() {
    std::mt19937 rng(360);
    for (uint mode : {0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, ~0u}) {
        const uint x = mode == 1 ? 1 : mode == 3 ? 2 :
                       mode == 2 || mode == 4 || mode == 5 ? 3 : 0;
        for (uint n = 0; n < 65536; ++n) {
            const uint v = n < 32 ? (1u << n) : rng();
            uint ref = 0;
            for (int i = 0; i < 4; ++i)
                ref |= ((v >> ((i ^ x) * 8)) & 255) << (i * 8);
            assert(memExportSwap32(v, mode) == ref);
            if (mode < 4) assert(nxFetchSwap(v, mode) == ref);
        }
    }
}
"""
with tempfile.TemporaryDirectory() as temp:
    exe = Path(temp) / "swap"
    subprocess.run(["g++", "-x", "c++", "-std=c++17", "-fno-operator-names", "-O2", "-o", exe, "-"],
                   input=test, text=True, check=True)
    subprocess.run([exe], check=True)
vertices = list((OUT / "hlsl").glob("*_vs.hlsl"))
assert vertices
for path in vertices:
    src = path.read_text()
    assert src.count(XENOS_SWAP) == 1, path
    lowered = lower_game(src, "vs")
    assert lowered.count(NX_SWAP) == 1 and XENOS_SWAP not in lowered, path
    assert lowered.count(NX_FETCH_SWAP) == 1 and lowered.count("nxFetchSwap(") == 2, path
    assert lowered.count(NX_FETCH_GUARD) == 1 and FETCH_GUARD not in lowered, path
    assert (OUT / "nx" / path.name).read_text() == lowered, path
for length in (0, 1, 2, 255, 65536, 0xffffff):
    for index in (-2**31, -1, 0, length - 1, length, length + 1, 2**31 - 1):
        assert (index < 0 or index >= length) == ((index & 0xffffffff) >= length)
print(f"655360 export and 262144 vertex byte permutations, bounds and {len(vertices)} inputs verified")
generic = (OUT/'nx'/f'{INSTANCE_VS}.hlsl').read_text()
assert "uint hidden =" not in generic
consumer = (OUT/'nx'/f'{INSTANCE_PS}.hlsl').read_text().split('void main(', 1)[1]
assert all(call not in consumer for call in ('g_VertexElement(', 'vfetchElement(', 'vfetch(', 'vfetchRaw('))
assert consumer.count('eMWritten') == 2 and 'uint eMWritten = 0;' in consumer
assert 'Guest.' not in consumer and 'g_GuestMemoryBase' not in consumer
for bits in INSTANCE_BITS:
    variant = instance_vertex(generic, bits)
    assert variant == (OUT/'nx'/f'instance_{bits:x}_vs.hlsl').read_text()
    path = OUT/'nx'/instance_name(bits, VertexMode.PAIRED)
    paired = instance_vertex(generic, bits, VertexMode.PAIRED)
    assert paired == variant.replace('oTexCoord7.xyzw = r1.xyzw;', '') == path.with_suffix('.hlsl').read_text()
    assert 'out_var_TEXCOORD7' not in path.with_suffix('.glsl').read_text()
    directional = OUT/'nx'/instance_name(bits, VertexMode.DIRECTIONAL)
    direct = instance_vertex(generic, bits, VertexMode.DIRECTIONAL)
    assert direct == directional.with_suffix('.hlsl').read_text()
    assert 'ps = abs(r0.w) >= 0.0;' not in direct
    assert direct.count('sc[111].y & (1u << (iInstanceId & 31u))') == 1
    assert direct.count('precise float3 nxNrm =') == direct.count('precise float3 nxRef =') == 1
    assert direct.count('nxNrm * -DirLightVec(') == direct.count('nxRef * -DirLightVec(') == 4
    ordered = instance_transform(directional_vertex(paired, INSTANCE_HASH))
    assert instance_lights(ordered) == direct
    assert direct.count("nxLightColor(") == 9
    for before, after in (('DirLightVec(2).zxyw', 'DirLightVec(2).xyzw'),
                          ('r0.wyzz, -r1.wwww', 'r0.wxyz, -r1.wwww'),
                          ('r8.xyz = nxColor(r0.xxx, DirLightCol(1).xyz)', 'r8.xyz = 0.0'),
                          ('r0.x = nxDot(r1.xyz', 'r0.x = nxDot(r1.yxz'),
                          ('-r5.xyz + PointLightPos(0)', '-r5.zxy + PointLightPos(0)')):
        assert before in ordered
        try:
            instance_lights(ordered.replace(before, after, 1))
        except (AssertionError, ValueError):
            continue
        raise AssertionError("accepted changed instance lighting operations")
    assert 'if ((Shared.sc[111].y & ' in directional.with_suffix('.glsl').read_text()
    host_direct = instance_vertex((OUT/'hlsl'/f'{INSTANCE_VS}.hlsl').read_text(), bits, VertexMode.DIRECTIONAL)
    assert 'SharedConstants + 1780u) & (1u << (iInstanceId & 31u))' in host_direct
    full = OUT/'nx'/instance_name(bits, VertexMode.DIRECTIONAL_FULL)
    shadow = instance_vertex(generic, bits, VertexMode.DIRECTIONAL_FULL)
    assert shadow == full.with_suffix('.hlsl').read_text()
    assert 'out_var_TEXCOORD7' in full.with_suffix('.glsl').read_text()
    assert 'if ((Shared.sc[111].y & ' in full.with_suffix('.glsl').read_text()
    host_shadow = instance_vertex((OUT/'hlsl'/f'{INSTANCE_VS}.hlsl').read_text(), bits, VertexMode.DIRECTIONAL_FULL)
    for a, b in ((shadow, direct), (host_shadow, host_direct)):
        assert a.count('oTexCoord7.xyzw = r1.xyzw;') == 1
        decl, body = b.split('void main(')
        expected = decl + SHADOW_HELPERS + 'void main(' + project_shadow(body, True)
        assert a.replace('oTexCoord7.xyzw = r1.xyzw;', '') == expected
    for mode, ref, host_ref in ((InstanceFog.PAIRED, direct, host_direct), (InstanceFog.FULL, shadow, host_shadow)):
        fog = instance_vertex(generic, bits, mode)
        assert instance_scene(ref) == fog == (OUT/'nx'/(instance_name(bits, mode)+'.hlsl')).read_text()
        assert instance_scene(host_ref) == instance_vertex((OUT/'hlsl'/f'{INSTANCE_VS}.hlsl').read_text(), bits, mode)
        assert 'r0.x = nxCameraSq;' in fog and 'r0.x = nxLengthSq4(r10.wzxy);' not in fog
        for bad in (ref.replace('regs[16]', 'regs[15]'), ref.replace('regs[45]', 'regs[46]'),
                    ref.replace('r0.x = nxLengthSq4(r10.wzxy);', 'r0.x = nxLengthSq4(r10.wxyz);'),
                    ref.replace('PointLightAtt(0).xy', 'PointLightAtt(0).yx')):
            assert bad != ref
            try:
                instance_scene(bad)
            except (ValueError, AssertionError):
                continue
            raise AssertionError("accepted changed fog or point-light arithmetic")
    if bits != INSTANCE_BITS[0]:
        for mode, ref, host_ref in ((InstanceFog.LINEAR, direct, host_direct),
                                    (InstanceFog.LINEAR_FULL, shadow, host_shadow)):
            complete = instance_vertex(generic, bits, mode)
            assert complete == instance_scene(ref, True)
            assert complete == (OUT/'nx'/(instance_name(bits, mode)+'.hlsl')).read_text()
            assert instance_scene(host_ref, True) == instance_vertex(
                (OUT/'hlsl'/f'{INSTANCE_VS}.hlsl').read_text(), bits, mode)
            for light in range(4):
                assert complete.count(f'PointLightAtt({light}).xy)') == 1
            assert ('oTexCoord7.xyzw = r1.xyzw;' in complete) == (mode == InstanceFog.LINEAR_FULL)
        mode = InstanceFog.ZERO_TAIL
        dark = instance_vertex(generic, bits, mode)
        assert dark == (OUT/'nx'/(instance_name(bits, mode)+'.hlsl')).read_text()
        full_tail = InstanceFog.ZERO_TAIL_FULL
        lit = instance_vertex(generic, bits, full_tail)
        file = OUT/'nx'/instance_name(bits, full_tail)
        assert lit == file.with_suffix('.hlsl').read_text()
        assert 'out_var_TEXCOORD7' in file.with_suffix('.glsl').read_text()
        assert 'oTexCoord7.xyzw = r1.xyzw;' in lit
        assert 'oTexCoord7.xyzw = r1.xyzw;' not in dark
        prefix, body = dark.split('void main(')
        assert lit.replace('oTexCoord7.xyzw = r1.xyzw;', '') == (
            prefix + SHADOW_HELPERS + 'void main(' + project_shadow(body, True))
        n = INSTANCE_BITS.index(bits)
        assert dark.count('r8.xyz = (float3)0.0 + r8.xyz;') == (2 if n == 4 else 1)
        for point_shader in (lit, dark):
            for i in range(n):
                slot = f'PointLightPos({i})'
                assert point_shader.count(slot + '.w >') == 1
                if i >= n - (2 if n == 4 else 1):
                    assert f'{slot}.w > sqrt(abs(nxSq))' in point_shader
                    assert f'PointLightCol({i}).zyx' not in point_shader and f'PointLightAtt({i}).x' not in point_shader
                else:
                    assert f'PointLightCol({i}).zyx' in point_shader and f'PointLightAtt({i}).x' in point_shader
        assert f'PointLightPos({n-1}).w' in dark and f'PointLightCol({n-1}).zyx' not in dark
        if n > 1:
            assert 'PointLightCol(0).zyx' in dark
        try:
            instance_vertex(generic.replace('100 + min(INDEX, 155)', '101 + min(INDEX, 155)'), bits, mode)
        except AssertionError:
            pass
        else:
            raise AssertionError('accepted changed point-light color register')
    for program in (direct, host_direct, shadow, host_shadow):
        assert program.count('dotz(r0.wzxy,') == program.count('dotz(r7.wzxy,') == 3
        assert 'nxN == 0.0' in program and 'nxP == 0.0' in program
    for bad in (paired.replace('r0.x = ps;', 'r0.w = ps;'),
                paired.replace('mulz(r0.xxx, DirLightCol(0).xyz)', 'mulz(r0.xyx, DirLightCol(0).xyz)'),
                paired.replace('regs[67]', 'regs[68]')):
        try:
            directional_vertex(bad, int(INSTANCE_VS[:16], 16))
        except AssertionError:
            continue
        raise AssertionError("unguarded directional light accepted")
    try:
        paired_vertex(variant.replace('r1.xyzw;', 'r1.yxzw;'))
    except AssertionError:
        pass
    else:
        raise AssertionError('accepted a different TEXCOORD7 write')
    assert "SV_InstanceID" in variant and "rcp(instanceSize.x)" not in variant
    assert 'uint4 sc[1648];' in variant
    for row in range(112, 115):
        assert variant.count(f'asfloat(sc[{row}u + 3u * iInstanceId])') == 1
    smoke = instance_vertex((OUT/'hlsl'/f'{INSTANCE_VS}.hlsl').read_text(), bits)
    for source in (variant, smoke):
        main = source.split('void main(', 1)[1]
        assert 'oPos.xyzw = max(r6.xyzw, r6.xyzw);' in main
        for store in ('oTexCoord0.xy = r3.yz;', 'oTexCoord5.xyz = r0.xyz;',
                      'oTexCoord7.xyzw = r1.xyzw;', 'oColor0.xyz = r8.xyzz;',
                      'oColor1.xyzw = r4.xyzw;'):
            assert main.count(store) == 1
        assert 'vfetchRaw(' not in main and 'Guest.' not in main and 'g_GuestMemoryBase' not in main
        assert '[[vk::location(0)]] in uint4 mesh : TEXCOORD0,' in main
        assert '[[vk::location(1)]] in uint uv : TEXCOORD1,' in main
        assert main.count('asfloat(mesh.xyz)') == main.count('f16tof32(uint2(uv, uv >> 16)).yx') == 1
        assert 'vfetchNormalize(uint4(mesh.w & 0x7FF, (mesh.w >> 11) & 0x7FF, mesh.w >> 22, 0),' in main
        assert main.index('oPos = float4(2.0, 0.0, 0.0, 1.0);') < main.index('asfloat(mesh.xyz)')
    for row in range(1792, 1840, 16):
        assert smoke.count(f'SharedConstants + {row}u + 48u * iInstanceId, 16)') == 1
    assert 'float4 ViewProj[4] : packoffset(c29);' in variant
    assert 'uint word = (iInstanceId >> 5) & 15u;' in variant
    assert 'uint hidden = sc[92u + (word >> 2)][word & 3u];' in variant
    assert 'hidden & (1u << (iInstanceId & 31u))' in variant
    glsl = (OUT/'nx'/f'instance_{bits:x}_vs.glsl').read_text()
    assert 'gl_InstanceID' in glsl and 'BaseInstance' not in glsl
    assert glsl.splitlines()[1] == '// banjo-dk ubo=5 ssbo=0 tex=0 texb= vin=0,1'
    assert 'layout(location = 0) in uvec4 ' in glsl and 'layout(location = 1) in uint ' in glsl
    assert 'Guest' not in glsl and 'std430' not in glsl
    assert "SV_InstanceID" not in generic and "rcp(instanceSize.x)" in generic
    assert variant.count("g_Booleans(0) &") == generic.count("g_Booleans(0) & 1u")
    assert generic.count("if (uint(position) >= size)") == 1
    assert variant.count("if (p0)") == 10 and generic.count("if (p0)") == 50
    for flag in range(8192):
        if flag & INSTANCE_MASK == bits:
            for bit in (2, 32, 64, 128, 256, 512, 1024, 2048, 4096):
                assert flag & bit == bits & bit
try:
    instance_vertex(generic.replace('vfetchRaw(vfetchIndex, 95,', 'vfetchRaw(vfetchIndex, 91,'), INSTANCE_BITS[0])
except AssertionError:
    pass
else:
    raise AssertionError('a changed vertex stream must stop specialization')
try:
    instance_vertex(generic.replace('r1.x = dotz(r0.wzxy, r2.wzxy);', 'r1.x = r1.x + 1.0;'), INSTANCE_BITS[0])
except AssertionError:
    pass
else:
    raise AssertionError('renumbering visible matrices requires a dead instance ID')
print(f'{len(INSTANCE_BITS)} instancing variants match the literal streams and dynamic flags')

# Check the complete ABI against both default and alpha-tested consumers.
directory = OUT/'nx'
for path in (OUT/'hlsl').glob('*_ps.hlsl'):
    for suffix in ('.glsl', '.alpha.glsl'):
        check_inputs((directory / (path.stem + suffix)).read_text(), path.stem)
check_inputs((directory/'rect_list_gs.glsl').read_text(), 'rect_list_gs')
decls, stores = [], []
for i in range(18):
    decls.append(f'layout(location = {i}) out vec4 out_var_{i};\n')
    stores.append(f'    out_var_{i} = vec4(0.0);\n')
raw = ''.join(decls + stores)
for keep in (GAME_OUTPUTS, INSTANCE_OUTPUTS):
    assert trim_outputs(raw, keep) == ''.join(lines[i] for lines in (decls, stores) for i in sorted(keep))
    try:
        trim_outputs(raw.replace('out_var_17 = vec4(0.0)', 'out_var_17 = vec4(1.0)'), keep)
    except ValueError:
        pass
    else:
        raise AssertionError('a real varying was removed')
ps = (directory/f'{INSTANCE_PS}.glsl').read_text()
for location in (1, 10):
    try:
        check_inputs(ps + f'\nlayout(location = {location}) in vec4 in_var_new;\n', INSTANCE_PS)
    except ValueError:
        pass
    else:
        raise AssertionError('the paired PS now consumes a removed output')
print('Generic / paired vertex interfaces, alpha and rectangle inputs verified')
