"""Compare the exact scalar HLSL lowering with the translator's byte-index XOR."""
import re
from hashlib import sha256
from pathlib import Path
import struct
import subprocess
import tempfile
from unittest.mock import patch

from shaders import instance_lights, instance_transform, INSTANCE_HASH, projection_profile, project_shadow, SHADOW_HELPERS
from shaders import fog_selection, QUAD_TINT, QUAD_BATCH_TINT
from shaders import PARTICLE_KEYS, PARTICLE_VS, particle_shader, check_particle_blob, FOG_VERTICES, particle_vertex
from shaders import STRIP_NO_FOG, FADE_VERTICES, FADE_BATCH, FADE_STRIP
from shaders import PARTICLE_UNORM, PARTICLE_BATCH, QUAD_VERTICES, STRIP_VERTICES
from shaders import LIT_STRIP, LIT_STRIP_VS, BOUNDED_STRIP
from shaders import PARTICLE_PROGRAMS, RAMP_PARTICLES, particle_ramp
from shaders import UNORM_INPUTS, UNORM_SHADOWS, UNORM_NORMALS, UNORM_JOINTS, UNORM_INTACT, JOINT_MATERIAL, unorm_pixel, check_unorm_blob
from shaders import instance_name, InstanceFog, instance_scene, geometry_modes, paired_vertex, directional_vertex, VertexMode
from shaders import FETCH_GUARD, NX_FETCH_GUARD, NX_FETCH_SWAP, NX_SWAP, OUT, XENOS_SWAP, lower_game
from shaders import INSTANCE_VS, INSTANCE_BITS, INSTANCE_MASK, instance_vertex
from shaders import INSTANCE_PS, INSTANCE_OUTPUTS, GAME_OUTPUTS, trim_outputs, check_inputs
from shaders import check_shared_reads, check_raw_fetch
from shaders import LIGHT_PROGRAMS, LIGHT_MASK, THREE_LIGHT_MASK, LIGHT_OUTPUTS, lighting_name, lighting_vertex
from shaders import MESH_ACCUMULATOR, MESH_UV, group_mesh_lights
from shaders import STRIP_PIXELS, GEOMETRY_PIXELS, MATERIAL_PIXELS, MATERIAL_MASK, material_pixel, material_name, POST_VS, check_material_layout
from shaders import GEOMETRY, SKIN_DEPTH, STATIC_DEPTH, COLOR_STRIPS, LIGHT_ALTERNATES, check_geometry, geometry_name, geometry_vertex
from shaders import SECOND_JOINT_RUN
from shaders import ROOT, lower_internal
from shaders import source_key
from shaders import BLOOM_PS, bloom_pixel, COMPOSITE_PS, composite_pixel, vertex_outputs
from shaders import DOWNSAMPLE_PS, downsample_pixel, POST_FILTERS
from shaders import CLUSTER_TAG, SHADOW_VERTICAL, schedule_filter
from shaders import JOINT_BUMP_READS, PAIRED_READS, schedule_joint_reads
from shaders import GREATER_NAMES, greater_pixel, alpha_source
from shaders import TONE_INPUTS, tone_shader, check_tone_blob
from shaders import SHADOW_PIXELS, SHADOW_VARIANCE, shadow_name, shadow_pixel, check_shadow_blob
from shaders import ZERO_DETAIL_ALPHA, check_detail_alpha
from shaders import BUMP_SHADOW, JOINT_SHADOW, SHADOW_VARIANTS, check_joint_output
from shaders import scene_math, scene_pixel, SCENE_PIXELS, join_predicates, join_cuts
from shaders import fold_register_moves, fold_product_masks, fold_local_masks
from shaders import fold_row_masks, select_ordered
from shaders import BOUNDED_DIRECTION, point_direction_ftz, point_vector_ftz


def check_receiver_mask():
    from shaders import receiver_mask
    from itertools import product
    bound = '1.1754943508222875079687365372222e-38'
    expression = ('if ((!((_109 >= in_var_TEXCOORD7.z) || (_109 == _112))) && '
                  f'((in_var_TEXCOORD7.w >= {bound}) && (float(_101 >= 0.0) != 0.0)))')
    expected = (f'if (all(bvec4(_101 >= 0.0, in_var_TEXCOORD7.w >= {bound}, '
                '!(_109 >= in_var_TEXCOORD7.z), !(_109 == _112))))')
    assert receiver_mask(expression) == expected
    assert receiver_mask(expected) == expected
    for a, b in (('_109 ==', '_110 =='), (bound, '0.0'), ('!= 0.0', '== 0.0'),
                 ('_101', 'texture(samp, uv).x'), ('TEXCOORD7.z', 'TEXCOORD7.x')):
        changed = expression.replace(a, b)
        assert receiver_mask(changed) == changed
    values = (0., -0., -1., float(bound), 1., float('inf'), float('nan'))
    for x, y, z, w, mask in product(values, repeat=5):
        before = not (x >= z or x == y) and (w >= float(bound) and float(mask >= 0.) != 0.)
        assert before == all((mask >= 0., w >= float(bound), not x >= z, not x == y))


check_receiver_mask()


def check_product_masks():
    # A dynamic input, modified index or a different comparison must
    # retain short-circuit evaluation.
    bank = 'vec4 regs[256];\nfloat _9 = uintBitsToFloat(8388608u);\n'
    index = 'int _6 = 104 + min(2, 151);\n'
    pair = '(abs(_7.x) < _9) || (abs(Registers.regs[_6].y) < _9)'
    test = bank + index + pair
    name = 'geometry_736d6a13f0311afd_vs'
    assert fold_row_masks(test, name).endswith(
        'any(bvec2((abs(_7.x) < _9), (abs(Registers.regs[_6].y) < _9)))')
    for bad in (bank + pair, index + pair, bank + index + '_6 = next();\n' + pair,
                test.replace('104 +', '255 +'), test.replace('min(2', 'min(_7.x'),
                test.replace('8388608u', '8388609u'), test.replace('||', '&&')):
        assert fold_row_masks(bad, name) == bad
    assert fold_row_masks(test, '1cac2faf8846cce2_vs') == test
    shader = '9fcccc0c66a30bc3_ps'
    for op in ('min', 'max'):
        expr = f'isnan(_3) ? _1.x : (isnan(_1.x) ? _3 : {op}(_1.x, _3))'
        expected = f'mix(mix({op}(_1.x, _3), _3, isnan(_1.x)), _1.x, isnan(_3))'
        assert select_ordered(expr, shader) == expected
        assert select_ordered(expr, '13d190463f5d20e1_ps') == expr
        for bad in (expr.replace('_3', 'fetch()'), expr.replace('_1.x', 'regs[_6].x'),
                    expr.replace('_1.x, _3', '_3, _1.x')):
            assert select_ordered(bad, shader) == bad
    tiny = '1.1754943508222875079687365372222e-38'
    name = 'c7f64b7edffa560e_ps'
    first = f'(abs(_66) < {tiny})'
    for value in ('in_var_COLOR0.w', 'Registers.regs[20].w', '_13.x', '_14'):
        second = f'(abs({value}) < {tiny})'
        expr = f'({first} || {second}) ? 0.0 : _19'
        pair = f'(any(bvec2({first}, {second}))) ? 0.0 : _19'
        assert fold_product_masks(expr, name) == pair
        assert fold_product_masks(pair, name) == pair
        assert fold_product_masks(expr, '69a5e20f742a2289_ps') == expr
        for value2 in ('texture(tex, _9).w', 'Registers.regs[_5].x', 'next()', '_14++'):
            bad = expr.replace(value, value2)
            assert fold_product_masks(bad, name) == bad
        for old, new in ((' || ', ' && '), (' < ', ' <= '), (tiny, '0.0'), ('? 0.0', '? 1.0')):
            bad = expr.replace(old, new, 1)
            assert fold_product_masks(bad, name) == bad
    for suffix in ('', '.alpha', '.greater'):
        text = (OUT/'nx'/(name + suffix + '.glsl')).read_text()
        assert 'any(bvec2((abs(' in text
        assert fold_product_masks(text, name) == text
    vertex = 'fog_directional_geometry_e70e22c9b3ad0486_vs'
    decl = 'float _9 = uintBitsToFloat(8388608u);\n'
    left, right = '(abs(_11.y) < _9)', '(abs(Registers.regs[3].x) < _9)'
    expr = f'({left} || {right}) ? 0.0 : _19'
    pair = f'(any(bvec2({left}, {right}))) ? 0.0 : _19'
    assert fold_product_masks(decl + expr, vertex) == decl + pair
    for bad in (expr, decl.replace('8388608u', '8388607u') + expr,
                decl + expr.replace('[3]', '[_4]'), decl + expr.replace('_9', '_10', 1)):
        assert fold_product_masks(bad, vertex) == bad
    for shader in ('linear_instance_3e2_vs', '830189419c826ba7_vs'):
        assert fold_product_masks(decl + expr, shader) == decl + expr
    text = (OUT/'nx'/(vertex+'.glsl')).read_text()
    assert 'any(bvec2((abs(' in text and fold_product_masks(text, vertex) == text
    local = 'geometry_e70e22c9b3ad0486_vs'
    for a, b in ((left, '_15'), ('_15', left), ('_15', '_16'), (first, '_15')):
        expr = f'({a} || {b}) ? 0.0 : _17'
        pair = f'(any(bvec2({a}, {b}))) ? 0.0 : _17'
        assert fold_local_masks(decl + expr, local) == decl + pair
        assert fold_local_masks(decl + expr, 'instance_1e2_vs') == decl + expr
        for bad in ('next()', 'Registers.regs[_14].x', '_15++', '(abs(_1) < _10)'):
            text = decl + expr.replace('_15', bad)
            assert fold_local_masks(text, local) == text
    for base in (local, 'paired_instance_1e2_vs', 'material_2cb124864f1a4460_ps'):
        text = (OUT/'nx'/(base + '.glsl')).read_text()
        assert 'any(bvec2(_' in text and fold_local_masks(text, base) == text


check_product_masks()


def check_point_distances():
    # Check both coordinates of the attenuation product at every use.
    # The bounded simplification depends on the second being the root
    # of the first, and the constant term following immediately.
    count = 0
    for path in (OUT/'nx').glob('*_vs.hlsl'):
        text = path.read_text()
        if 'precise float nxPointDot(' not in text:
            continue
        assert 'precise float2 v = a * b;\n    return v.x + v.y;' in text
        assert text.count(' = nxPointDot(') == 4
        for i in range(4):
            block = text.split(f'PointLightPos({i}).xyz;')[1].split('\n\t}', 1)[0]
            reg, pair = re.search(r'nxPointDot\((r\d+)\.(xy|zw), PointLightAtt\('
                                  + str(i) + r'\)\.xy\) \+ PointLightAtt\(' + str(i) + r'\)\.z;', block).groups()
            square, root = (f'{reg}.{lane}' for lane in pair)
            rows = [line.strip() for line in block.splitlines() if line.strip()]
            assert rows[0].startswith(f'{square} = nxLengthSq3(')
            assert rows[1:3] == [f'ps = sqrt(abs({square}));', f'{root} = ps;']
            assert rows[3].endswith(f'PointLightPos({i}).w > {root};')
            index, = [j for j, row in enumerate(rows) if ' = nxPointDot(' in row]
            assert rows.index('if (p0)') < index
            assert not any(re.match(rf'{reg}(?:\.[xyzw]*[{pair}][xyzw]*)? = ', row)
                           for row in rows[3:index])
        count += 1
    assert count == 26


check_point_distances()


def check_point_ftz():
    programs = vectors = 0
    for path in (OUT/'nx').glob('*_vs.hlsl'):
        shader = path.read_text()
        text = path.with_suffix('.glsl').read_text()
        if BOUNDED_DIRECTION in shader and ' = nxPointDirection(' in shader:
            programs += 1
            blocks = shader.split(' = nxPointDirection(')[1:]
            assert point_direction_ftz(text) == text
        elif (re.search(r'vectorResult\.\w{3} = nxNonzero\(', shader) and
              re.search(r'int _\d+ = 96 \+ min\([0-3], 159\);', text)):
            vectors += 1
            blocks = re.split(r'vectorResult\.\w{3} = nxNonzero\(r\d+\.(?:xyz|yzw), r\d+\.[xyzw]{3}\);', shader)[1:]
            assert blocks and point_vector_ftz(text) == text
        else:
            continue
        for block in blocks:
            block = block.split('\n\t}', 1)[0]
            move = re.search(r'(r\d+)\.(xyz|xzw|yzw) = vectorResult\.\2;', block)
            reg, lanes = move.groups()
            reads = block[move.end():]
            zxy = lanes[-1] + lanes[:2]
            dot = re.search(r'(nxMeshDotZXY|nxDot|dotz)\(([^)]+)\)', reads)
            light = dot[2].split(', ')[-1 if dot[1] == 'dotz' else 0]
            assert light == reg + '.' + zxy or (dot[1] == 'dotz' and light == reg + '.' + lanes)
        blob = path.with_suffix('.dksh').read_bytes()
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
            if (op & 0xfff8) in (0x5c68, 0x4c68) or (op & 0xfef8) == 0x3868:
                shift = 44
            elif (op & 0xfe00) == 0x1e00:
                shift = 53
            else:
                continue
            assert (word >> shift) & 3 == 1, path.name
            count += 1
        assert count > 0
    assert programs == 120, programs
    assert vectors == 89, vectors


check_point_ftz()

for operation in ('min', 'max'):
    scalar = f'isnan(_6) ? _6 : (isnan(_6) ? _6 : {operation}(_6, _6))'
    vector = f'mix(mix({operation}(_8.yx, _8.yx), _8.yx, isnan(_8.yx)), _8.yx, isnan(_8.yx))'
    assert fold_register_moves('v + (' + scalar + ')') == 'v + (_6)'
    assert fold_register_moves(scalar, vectors_only=True) == scalar
    assert fold_register_moves(vector, vectors_only=True) == '_8.yx'
    reg = 'Registers.regs[68].w'
    assert fold_register_moves(scalar.replace('_6', reg)) == reg
    for expression, token, other in ((scalar, '_6', '_7'), (vector, '_8.yx', '_8.xy')):
        for match in re.finditer(re.escape(token), expression):
            bad = expression[:match.start()] + other + expression[match.end():]
            assert fold_register_moves(bad) == bad
        for read in ('a[i++]', 'sampleValue()', 'Registers.regs[i].z', '_6 + _7'):
            bad = expression.replace(token, read)
            assert fold_register_moves(bad) == bad

for name in ('shadow_7f43728b7abae8fc_ps', 'fog_directional_geometry_c0a01b9997dac5c8_vs',
             'particle_strip_lit_683d2523aedf6e8e_vs', 'material_f7bec68d4b861b81_ps.alpha'):
    text = (OUT/'nx'/(name+'.glsl')).read_text()
    assert fold_register_moves(text, vectors_only=name.startswith('particle_')) == text
    if name.startswith('particle_'):
        assert fold_register_moves(text) != text
    if name.startswith('shadow_'):
        assert 'isnan(' not in text

for name in TONE_INPUTS:
    src = (OUT/'hlsl'/(name + '.hlsl')).read_text()
    path = OUT/'nx'/('tone_' + name)
    check_tone_blob(name, path.with_suffix('.blob').read_bytes())
    body = tone_shader(src, name).split('void main(', 1)[1]
    assert body.count('tfetch2D(') == 2
    if name.endswith('_vs'):
        assert body.count('nxExposure') == 3 and 'g_PushConstants.PixelShaderConstants + 240' in body
        assert body.count('select(abs(nxInverse) < asfloat(0x00800000), 0.0, nxInverse)') == 1
        assert 'oTexCoord1 = float4(nxExposure, nxWhiteFactor, 0.0, 0.0);' in body
        assert 'nointerpolation out float4 oTexCoord1' in body and body.count('vfetchRaw(') == 2
    else:
        assert 'nointerpolation in float4 iTexCoord1' in body and 'g_fMiddleGray.x' not in body
        assert body.count('g_fMiddleGray.yyyy') == 1 and body.count('if (!alphaTestPasses(oC0.w)) discard;') == 1
        assert 'mulz(r0, g_fMiddleGray.yyyy) + float4(r2.xyz, r1.w)' in body
        assert body.count('nxTiny') == 3 and 'nxLuma.x + nxLuma.y + nxLuma.z' in body
        glsl = path.with_suffix('.glsl').read_text()
        samples = re.findall(r' = texture\(SPIRV_Cross_CombinednxTexture(\d+)nxSampler\1, ([^)]*)\)', glsl)
        assert samples == [('0', '_79.xy'), ('1', '_79.xy')]
        assert glsl.rindex('texture(') < glsl.index('lessThan(abs(_86)') < glsl.index('if (_121 > _103)')
        assert body.count('precise float nxNumerator = r2.y * r3.z;') == 1
        assert body.count('vectorResult.z = mulz(r0.w, r0.z);') == 1
        assert body.count('r2.z = select(abs(r2.y) < asfloat(0x00800000), 0.0, r2.y * r0.z);') == 1
        assert body.count('r0.w = r0.z * r0.w;') == 1
        assert body.count('bool nxLimit = r0.z > r2.y;') == 1 and body.count('if (nxLimit)') == 1
        for old, new in (('0x3DE978D5', '0x00000000'), ('mulz(r0.www, r1.xyz)', 'mulz(r0.www, r1.xzy)'),
                         ('0x3A83126F, 0x3F800000', '0x3A83126F, 0x00000000'),
                         ('r0.z = r0.z > r2.y;', 'r0.z = r0.z >= r2.y;'),
                         ('mulz(r0.w, r0.z)', 'r0.w * r0.z'),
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
    restored = specialized.replace('[[vk::constant_id(1)]] const uint nxAlphaGreater = 0;\n', '').replace(
        '    if (nxAlphaGreater != 0u) return alpha > g_AlphaThreshold;\n', '')
    # Move just the original instructions. Assert exact source equality
    # after undoing the schedule, including the dynamic alpha comparison.
    begin = restored.index('\t[branch] if (g_SpecConstants()')
    end = restored.index('\n\t}', begin) + 3
    assert restored.index('tfetch2D(', restored.index('void main(')) < restored.index('\toC0.w =') < begin
    assert end < restored.index('\toC0.xyz =') < restored.index('\tmemExport(eA,')
    end_rgb = restored.index('\tmemExport(eA,')
    color = restored[end+1:end_rgb]
    prefix = restored[:begin]
    if name in (GREATER_NAMES[0], GREATER_NAMES[2]):
        cut = prefix.index('\toC0.w =')
        prefix = prefix[:cut] + color + prefix[cut:]
    else:
        prefix += color
    assert prefix + restored[begin:end] + restored[end_rgb:] == src
    glsl = path.with_suffix('.glsl').read_text()
    fast = alpha_source(glsl, greater=True)
    assert fast == path.with_suffix('.greater.glsl').read_text()
    assert fast.replace('#define SPIRV_CROSS_CONSTANT_ID_1 1u\n', '') == alpha_source(glsl)
    assert path.with_suffix('.alpha.dksh').read_bytes() != path.with_suffix('.greater.dksh').read_bytes()
    for bad in (src.replace('case 4: return alpha >', 'case 4: return alpha >='),
                src.replace('float reference = g_AlphaThreshold;', 'float reference = 0;'),
                src + '[[vk::constant_id(1)]] const uint conflict = 0;',
                src.replace('oC0.w = mulz(', 'oC0.w = oC0.x + mulz(')):
        try:
            greater_pixel(bad)
        except AssertionError:
            continue
        raise AssertionError('unsupported alpha comparison accepted')
print('Four particle shaders keep the dynamic threshold, general alpha test and disabled path')

for name in FOG_VERTICES:
    raw = (OUT/'hlsl'/f'{name}.hlsl').read_text()
    fast = particle_vertex(raw, name)
    compiled = (OUT/'nx'/f'{name}.hlsl').read_text()
    assert compiled == lower_game(fast, 'vs') == particle_vertex(lower_game(raw, 'vs'), name)
    enabled = 'if (((g_Booleans(0) & 2u) != 0) == true)'
    assert fast.count('g_Booleans(0) & 2u') == 1 and fast.count(enabled) == 1
    original = raw.split(enabled, 1)[1].split(enabled.replace('true', 'false'))[0]
    restored = fast.split(enabled)[1].split('else')[0].replace('nxLengthSq3(r0.xzy)', 'dotz(r0.xzy, r0.xzy)')
    assert restored == original.replace('\t}\n\t' + enabled + '\n\t{\n', '')
    assert '\telse\n\t{\n\t\tr0.xyzw = 0.0;\n\t}\n' in fast
    for changed in (raw.replace('2u) != 0) == false', '4u) != 0) == false'),
                    raw.replace('dotz(r0.xzy, r0.xzy)', 'dotz(r0.xzy, r0.xyz)'),
                    raw.replace('FogNearMiddleFar.xyz >', 'FogNearMiddleFar.xyz >=')):
        assert changed != raw
        try:
            particle_vertex(changed, name)
        except AssertionError:
            continue
        raise AssertionError('accepted a change to particle distance or fog gates')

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

base = (OUT/'hlsl'/f'{BLOOM_PS}.hlsl').read_text()
original = lower_game(base, 'ps')
optimized = bloom_pixel(original)
path = OUT/'nx'/BLOOM_PS
assert lower_game(bloom_pixel(base), 'ps') == optimized == path.with_suffix('.hlsl').read_text()
samples = r'tfetch2D\(TextureSampler_[^\n]+\.xyz;'
assert len(re.findall(samples, original)) == 12
assert re.findall(samples, original) == re.findall(samples, optimized)
assert 'nxPair5 = t11 + t10;' in optimized and 'oC0.xyz = total;' in optimized
assert optimized[optimized.index('oC0.w = 1.0;'):] == original[original.index('oC0.w = 1.0;'):]
for suffix in ('.glsl', '.alpha.glsl'):
    text = path.with_suffix(suffix).read_text()
    assert text.count('texture(') == 12 and text.count('discard;') == 1
    assert text.count(CLUSTER_TAG) == 1
    check_inputs(text, BLOOM_PS)
for bad in (base.replace('WeightParam0.yyy', 'WeightParam0.xxx'),
            base.replace('r4.xyz + r2.xyz', 'r2.xyz + r4.xyz')):
    try:
        bloom_pixel(bad)
    except AssertionError:
        continue
    raise AssertionError('accepted a changed blur kernel')
print('TU3 blur pairs, twelve samples, output alpha and kernel checks passed')

base = (OUT/'hlsl'/f'{DOWNSAMPLE_PS}.hlsl').read_text()
optimized = downsample_pixel(lower_game(base, 'ps'))
path = OUT/'nx'/DOWNSAMPLE_PS
assert lower_game(downsample_pixel(base), 'ps') == optimized == path.with_suffix('.hlsl').read_text()
offsets = [1, 0] + list(range(2, 16))
coords = re.findall(r'tfetch2D\(s0_[^,]+, s0_SamplerDescriptorIndex, u(\d+),', optimized)
assert list(map(int, coords)) == offsets
assert re.findall(r'nxSum = nxSum \+ t(\d+);', optimized) == list(map(str, range(1, 16)))
assert 'oC0.xyz = mulz(nxSum, c255.xxx);' in optimized
for suffix in ('.glsl', '.alpha.glsl'):
    text = path.with_suffix(suffix).read_text()
    assert text.count('texture(') == POST_FILTERS[DOWNSAMPLE_PS][1] == 16
    assert text.count(CLUSTER_TAG) == 1
    assert text[:text.index('texture(')].count('precise vec2 ') == 6
    assert text.count('discard;') == 1
    check_inputs(text, DOWNSAMPLE_PS)
for bad in (base.replace('g_avSampleOffsets(7).x', 'g_avSampleOffsets(8).x'),
            base.replace('r15.xyz + r14.xyz', 'r14.xyz + r15.xyz')):
    try:
        downsample_pixel(bad)
    except AssertionError:
        continue
    raise AssertionError('accepted a changed downsample kernel')
print('TU3 downsample coordinates, sixteen samples and accumulation order checked')

marked = {p.name for p in (OUT/'nx').glob('*.glsl') if CLUSTER_TAG in p.read_text()}
assert marked == {n + e for n in (BLOOM_PS, DOWNSAMPLE_PS, SHADOW_VERTICAL)
                  for e in ('.glsl', '.alpha.glsl')}
for suffix in ('.glsl', '.alpha.glsl'):
    text = (OUT/'nx'/(SHADOW_VERTICAL + suffix)).read_text()
    assert text[:text.index('texture(')].count('precise vec2 coord') == 4
    assert schedule_filter(text, 'other_ps') == text
print('Filter scheduling confined to three kernels and their alpha variants')

assert len(JOINT_BUMP_READS) == 8
for name, (shadow, specular) in JOINT_BUMP_READS.items():
    text = (OUT/'nx'/(name + '.glsl')).read_text()
    lines = text.splitlines()
    reads = [i for i, line in enumerate(lines) if 'texture(' in line]
    order = [int(re.search(r'nxTexture(\d+)nxSampler', lines[i])[1]) for i in reads]
    expected = ([14, 3, 0, 2] if specular else [2, 0, 14]) if shadow else ([0, 2, 3] if specular else [0, 2])
    assert order == expected and reads[1] == reads[0] + 1
    assert ('discard;' in text[:text.index('texture(')]) == ('intact' not in name)
    assert 'discard;' in text[text.rindex('texture('):]
    if shadow:
        assert reads[-1] == reads[0] + len(reads) - 1
    elif specular:
        assert reads[-1] > reads[1] + 1 and ' = mix(' in lines[reads[-1] + 1]
        assert 'log2(' in '\n'.join(lines[reads[-1]:])
    assert schedule_joint_reads(text, 'other_ps') == text
print('Skinned lighting reads scheduled within the joint and alpha tests')

assert len(PAIRED_READS) == 7 and JOINT_BUMP_READS.keys().isdisjoint(PAIRED_READS)
for name, slots in PAIRED_READS.items():
    for suffix in (('.glsl',) if name.startswith('unorm_') else ('.glsl', '.alpha.glsl')):
        text = (OUT/'nx'/(name + suffix)).read_text()
        lines = text.splitlines()
        reads = [i for i, line in enumerate(lines) if 'texture(' in line]
        assert tuple(int(re.search(r'nxTexture(\d+)nxSampler', lines[i])[1]) for i in reads) == slots
        if slots[-1] == 3:
            assert reads[2] > reads[1] + 1 and lines[reads[2] + 1].endswith(').zxy;')
            reads.pop()
        assert reads == list(range(reads[0], reads[0] + len(reads)))
        # A new control-flow boundary invalidates the schedule.
        lines.insert(reads[1], '    discard;')
        try:
            schedule_joint_reads('\n'.join(lines) + '\n', name)
        except AssertionError:
            pass
        else:
            raise AssertionError(name)
print('Independent texture reads verified on seven additional pixel programs')

# The RGB reduction and exposure programs write all three MRTs. Keeping the
# history input live is independent of replacing the old EDRAM contents.
for program in ('40bd4f8dc5aa241e', '13d190463f5d20e1', '69dcc063de116419', '8f7edf526f96292c'):
    code = (OUT/'nx'/(program+'_ps.hlsl')).read_text().split('void main(')[1]
    assert 'clip(' not in code and code.count('discard;') == 1
    assert 'if (!alphaTestPasses(oC0.w)) discard;' in code
    body = code.split('[branch] if (g_SpecConstants()')[0]
    assert 'if (' not in body and 'return;' not in body
    for i in range(3):
        assert re.search(rf'oC{i}\.xyzw? = ', body)
    if program in ('69dcc063de116419', '8f7edf526f96292c'):
        glsl = (OUT/'nx'/(program+'_ps.glsl')).read_text()
        assert '#define SPIRV_CROSS_CONSTANT_ID_0 0u' in glsl and 'g_SpecConstants & 2u' in glsl
        assert glsl.count('discard;') == 1 and glsl.count('texture(') == (3 if program[0] == '6' else 6)
        for i in range(3):
            assert f'out_var_SV_Target{i} = ' in glsl
print('Three-channel brightness shaders overwrite all RGB targets without alpha testing')

step = '\tif (p0)\n\t{\n\t\tr0.x = r1.y;\n\t}\n'
assert join_predicates(step * 3).count("if (p0)") == 1
add = '\tif (p0)\n\t{\n\t\tr1.xyz = mulz(r3.xyz, r2.www) + r1.xyz;\n\t}\n'
merged = join_predicates(step * 2 + add + step * 2, color_accumulator='r1.xyz')
assert merged == join_predicates(step * 2) + add + join_predicates(step * 2)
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

def check_normal_lights(body, detail):
    length = 'r0.x' if detail else 'r1.x'
    assert body.count(f'rsqrt({length} + asfloat(0x00800000))') == 1
    assert body.count('precise float3 nxUnit =') == 1
    factor = 'r0.yyy' if detail else 'r1.yyy'
    for light in ('r2', 'r3'):
        assert body.count(f'select(abs({light}.xyz) < asfloat(0x00800000), '
                          f'(float3)0.0, {factor} * {light}.xyz)') == 1
    dots = 'r0.yx' if detail else 'r1.yx'
    assert body.count(f'precise float2 nxBase = {dots};') == 1
    assert body.count('r4.xyz = select(abs(r4.xyz) < asfloat(0x00800000)') == 1
    unit = 'r5' if detail else 'r1'
    assert body.count(f'nxTwice = select(abs({unit}.w) < asfloat(0x00800000), 0.0, {unit}.w + {unit}.w);') == 1
    empty = 'abs(r5.xyz) < asfloat(0x00800000)' if detail else 'r1.xyz == 0.0'
    assert f'nxScaled = select({empty}, (float3)0.0, -{unit}.xyz * nxTwice);' in body
    assert body.count('precise float2 nxDiffuse = r0.zw;') == int(detail)
    for i, c in enumerate('yx'):
        assert body.count(f'nxDiffuse.{c} >= asfloat(0x00800000), nxDiffuse.{c}, 0.0) * DirLightCol{i}.xyz') == int(detail)
        value = ('r6.x' if detail else 'r7.x') if i else 'r0.w'
        lane = 'xy'[i]
        assert body.count(f'select(and(nxBase.{lane} > 0.0, {value} >= asfloat(0x00800000)), '
                          f'{value}, 0.0) * DirLightCol{i}.xyz') == 1
    specular = body.split('nxScaled + ', 1)[1].split(' * BumpFactor.ww;')[0]
    assert specular.count('log2(') == 2
    assert re.findall(r'ps = log2\(abs\(nxBase\.(\w)\)\);', specular) == ['x', 'y']


assert len(SHADOW_PIXELS) == 11
# The two-texture detail shader keeps its original shadow calculations.
assert 0x69a5e20f742a2289 not in SHADOW_PIXELS
assert SHADOW_PIXELS.keys() | {0x69a5e20f742a2289} == (
    {p for _, p, _ in GEOMETRY_PIXELS} | {int(INSTANCE_PS[:16], 16)})
for ps, (mask, left, right) in SHADOW_PIXELS.items():
    path = OUT/'nx'/shadow_name(ps)
    src = (OUT/'hlsl'/f'{ps:016x}_ps.hlsl').read_text()
    fast = shadow_pixel(src, ps)
    if ps in ZERO_DETAIL_ALPHA:
        assert 'float4 r1 = float4(iTexCoord5.xyz, 0.0);' in fast
        assert 'float4 r1 = iTexCoord5;' in src
    if ps in (0xf7bec68d4b861b81, 0x6a0b41f22f54ebfd):
        reg = SHADOW_VARIANCE[ps][3]
        assert 'if (!p0)' not in fast
        if ps == 0xf7bec68d4b861b81:
            assert f'{reg} = nxShadow;\n\t}}\n\telse' in fast
        else:
            assert f'{reg} = 1.0;\n\tif (p0)' in fast
        assert fast.index('if (p0)') < fast.index('tfetch2D(ShadowMapSamp_') < fast.index(f'{reg} = nxShadow;')
    assert mask & 3 == 3 and lower_game(fast, 'ps') == path.with_suffix('.hlsl').read_text()
    original = scene_pixel(src)
    for pattern in (r'tfetch2D\([^\n]+', r'clip\([^\n]+', r'if \(!alphaTestPasses[^\n]+', r'memExport\([^\n]+'):
        assert re.findall(pattern, original) == re.findall(pattern, fast)
    for bit in (1, 2, 512, 1024):
        token = f'g_Booleans(4) & {bit}u'
        if ps == 0x5e3a666b748e4ab2 and bit == 1024:
            assert original.count(token) == 2 and fast.count(token) == 1
            bright, single = fast.split(f'if (({token}) == 0)')[1].split('tfetch2D(')[0].split('else')
            mul = 'r1.xzw = mulz(r1.xzw, r0.zyx);'
            assert bright.index('r1.xzw = r1.xzw + r1.xzw;') < bright.index(mul)
            assert single.count(mul) == 1 and 'r1.xzw +' not in single
        else:
            assert fast.count(token) == (0 if mask & bit else original.count(token))
    check_shadow_blob(ps, path.with_suffix('.blob').read_bytes())
    product = f'mulz({left}, {right})'
    assert fast.count('float nxShadow = 1.0;') == 1
    assert fast.rindex('tfetch2D(') < fast.index('float nxShadow = 1.0;')
    assert fast.count('nxRatio = mulz(nxBias, clamp(rcp(nxSum), FLT_MIN, asfloat(0x7f800000)))') == 1
    assert fast.count('nxLog = clamp(log2(abs(nxRatio)), -128.0, 128.0)') == 1
    glsl = path.with_suffix('.glsl').read_text()
    assert 'exp2(clamp(log2(abs(' in glsl and ', -128.0, 128.0)' in glsl
    pos = SHADOW_VARIANCE[ps][2]
    if ps in (0xf7bec68d4b861b81, 0x6a0b41f22f54ebfd):
        short = f'{pos}.w < asfloat(0x00800000)'
        assert fast.count(short) == 1
        assert (fast.index(f'ps = {pos}.w > 0.0;') < fast.index('if (p0)')
                < fast.index('= tfetch2D(ShadowMapSamp_') < fast.index(short))
    else:
        assert fast.count(f'and({pos}.w >= asfloat(0x00800000), {right} != 0.0)') == 1
    assert re.search(r'nxShadow = nxUniform\([^,]+, ' + re.escape(pos) + r'\.w\) \+ 1\.0;', fast)
    assert 'nxPower' not in fast
    assert 'nxExp = nxUniform(exp2(nxLog), ShadowData.y) + ShadowData.w' in fast
    assert 'ShadowData.z' not in fast.split('void main(')[1].split('float nxShadow = 1.0;')[1].split('nxShadow = ')[0]
    fields = ['ShadowData']
    if ps in BUMP_SHADOW:
        fields += ['BumpFactor', 'DirLightCol0', 'DirLightCol1']
        assert fast.count(' * BumpFactor.ww;') == 1
        assert not re.search(r'mulz\([^,]+, (?:BumpFactor|DirLightCol)', fast)
        check_normal_lights(fast, ps == 0x5e3a666b748e4ab2)
        albedo, factor = ('r1.xzw', 'r6') if ps == 0x5e3a666b748e4ab2 else ('r0.xzw', 'r7')
        assert fast.count(f'precise float3 nxAlbedo = {albedo};') == 1
        assert fast.count(f'bool3 nxEmpty = or(abs(nxAlbedo) < asfloat(0x00800000), '
                          f'abs({factor}.xyz) < asfloat(0x00800000));') == 1
        assert fast.count(f'select(or(abs(r0.xyz) < asfloat(0x00800000), or(abs({factor}.www) '
                          f'< asfloat(0x00800000), nxEmpty)), (float3)0.0, r0.xyz * {factor}.www)') == 1
        assert fast.count('precise float nxTwice =') == fast.count('nxScaled + ') == 1
        # The four-lane dot reuses its three-lane prefix. All actual
        # lighting and reflection dot products keep their input order.
        triples = r'dotz\(-?r\d+\.zxy, r\d+\.(?:zxy|wyz)\)'
        assert re.findall(triples, fast) == re.findall(triples, original)
        assert fast.count('dotz(') == original.count('dotz(') - 1
        for field, offset in (('Texture2D', 8), ('Sampler', 520)):
            ref = f'#define NormalSampler_{field}DescriptorIndex vk::RawBufferLoad<uint>(g_PushConstants.SharedConstants + {offset})'
            assert src.count(ref) == 1
            try:
                shadow_pixel(src.replace(ref, ref.replace(f'+ {offset})', f'+ {offset+4})')), ps)
            except AssertionError:
                continue
            raise AssertionError(f'accepted changed normal map slot for {ps:x}')
    else:
        assert 'nxUnit' not in fast and 'nxTwice' not in fast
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
    expected = shadow_pixel(src, ps).replace(removed, '')
    if ps in JOINT_MATERIAL:
        expected = expected.replace('float4 r1 = float4(iTexCoord5.xyz, 0.0);', 'float4 r1 = iTexCoord5;')
    if ps in BUMP_SHADOW:
        expected = expected.replace('bool3 nxEmpty = or(abs(nxAlbedo) < asfloat(0x00800000), '
                                    'abs(r7.xyz) < asfloat(0x00800000));',
                                    'bool3 nxEmpty = abs(nxAlbedo) < asfloat(0x00800000);')
    else:
        expected = expected.replace('vectorResult.xyzw = mulz(r2.yxzw, r4.wxyz);',
                                    'vectorResult.x = mulz(r2.y, r4.w);\n\t'
                                    'bool3 nxDark = abs(r2.xzw) < asfloat(0x00800000);\n\t'
                                    'vectorResult.yzw = r2.xzw * r4.xyz;')
        if ps == 0x3a55802bc9c3d94f:
            rgb = 'r2.yzw'
            guard = 'or(abs(r4.xxx) < asfloat(0x00800000), or(nxDark, abs(r2.yzw) < asfloat(0x00800000)))'
            expected = expected.replace('vectorResult.xyzw = mulz(r0.xyzw, r1.wxyz);',
                                        'vectorResult.x = 0.0;\n\tvectorResult.yzw = mulz(r0.yzw, r1.xyz);')
        else:
            rgb = 'r4.yzw'
            guard = 'or(abs(r4.yzw) < asfloat(0x00800000), or(abs(r4.xxx) < asfloat(0x00800000), nxDark))'
            expected = expected.replace('oC0.w = r4.x + r1.w;', 'oC0.w = r4.x + 0.0;')
        expected = expected.replace(f'mulz({rgb}, r4.xxx)', f'select({guard}, (float3)0.0, {rgb} * r4.xxx)')
    assert fast == expected
    try:
        shadow_pixel(src.replace('#define TextureSampler_Texture2DDescriptorIndex ',
                                 '#define Other_Texture2DDescriptorIndex '), ps, True)
    except AssertionError:
        pass
    else:
        raise AssertionError('accepted a different skinned color texture')
    check_shadow_blob(ps, path.with_suffix('.blob').read_bytes(), True)
    try:
        shadow_pixel(src.replace('#define SupDel ', '#define Other '), ps, True)
    except (AssertionError, ValueError):
        pass
    else:
        raise AssertionError('accepted a different joint mask')
    profile, = [p for p in GEOMETRY if p[:2] == (vs, ps)]
    for three, mode in geometry_modes(profile):
        if mode != VertexMode.DIRECTIONAL_FULL and not mode.fog:
            continue
        vs_src = (OUT/'nx'/geometry_name(profile, three, mode)).with_suffix('.hlsl').read_text()
        check_joint_output(vs_src, profile)
        if ps in JOINT_MATERIAL:
            try:
                check_joint_output(vs_src.replace('oTexCoord5.w = 0.0;', 'oTexCoord5.w = 1.0;'), profile)
            except AssertionError:
                pass
            else:
                raise AssertionError(f'accepted nonzero detail factor in {vs:x}')
        for old, new in [('packed0.w >> 24u', 'packed0.w >> 16u'),
                         ('0x3DCCCCCD', '0x7F800000'), ('oTexCoord6.xy =', 'oTexCoord6.yx =')]:
            try:
                check_joint_output(vs_src.replace(old, new), profile)
            except AssertionError:
                continue
            raise AssertionError(f'accepted changed joint output in {vs:x}')
print(f'{len(JOINT_SHADOW)} skinned shadow pairs retain all taps with an empty joint mask')

def check_small_passes():
    # The CPU accepts full coverage only for this TU3 code. Changes to
    # position, discard, or conditional writes require a new review.
    for name, signature in {
        '815df1b3ccbfaa4e_vs': '455de3594e36e79b',
        '5d014164b39c2c53_vs': 'd18ea2b17b062731',
        '76cb6fe60adce638_vs': '7d15f47ae7eb7bd4',
        '0c1a522c8a587c92_ps': '3f20a564b5525214',
        '940e2516ad982497_ps': '9322cd5651b9eb8d',
        'c3da37c2489a55e0_ps': '1448908d95f33757',
        'f2e4130ec264aa3d_ps': '14f7590df729808b',
        '9fcccc0c66a30bc3_ps': '4fdae5bf05f6d447',
        'a810695033f9e534_ps': '5bdd38080687796a',
    }.items():
        body = (OUT/'hlsl'/f'{name}.hlsl').read_text().split('void main(')[1]
        assert sha256(body.encode()).hexdigest()[:16] == signature, name
        if name.endswith('_vs'):
            assert 'oPos.xy = oPos.xy * g_NdcTransform.xy + g_NdcTransform.zw * oPos.w;' in body
        else:
            assert 'clip(' not in body and body.count('discard;') == 1
            assert 'if (!alphaTestPasses(oC0.w)) discard;' in body
            assert 'g_SpecConstants() & SPEC_CONSTANT_ALPHA_TEST' in body
            glsl = (OUT/'nx'/f'{name}.glsl').read_text()
            assert '#define SPIRV_CROSS_CONSTANT_ID_0 0u' in glsl and 'g_SpecConstants & 2u' in glsl
            assert glsl.count('discard;') == 1


check_small_passes()


def check_half_resolve():
    # Test every source word, including the two signs of zero, NaNs,
    # infinities, exact midpoints, denormals and exponent carries.
    for word in range(65536):
        x, = struct.unpack('<e', struct.pack('<H', word))
        unorm = x if x > 0.0 else 0.0
        x = min(x, 31.875) if x > 0.0 else 0.0
        f, = struct.unpack('<I', struct.pack('<f', x))
        denorm = ((f & 0x7fffff) | 0x800000) >> min(125 - (f >> 23), 24) if f < 0x3e800000 else 0
        biased = denorm if f < 0x3e800000 else f - (124 << 23)
        q = ((biased + 0x7fff + ((biased >> 16) & 1)) >> 16) & 1023
        e, m = divmod(q, 128)
        expected = (1.0 + m / 128) * 2**(e - 3) if e else m / 512
        raw = (f + 0x7fff + ((f >> 16) & 1)) & 0xffff0000
        actual = struct.pack('<f', round(x * 512) / 512) if x < 0.25 else struct.pack('<I', raw)
        assert actual == struct.pack('<f', expected), hex(word)
        scale = 512 if unorm < 0.5 else 256
        normalized = min(1.0, round(min(unorm, 65504.0) * scale) / scale)
        assert normalized == min(1.0, expected), hex(word)
    name = 'copy_7e3_unorm_ps'
    original = (ROOT/'src/gpu/shaders'/f'{name}.hlsl').read_text()
    shader = OUT/'nx'/name
    assert lower_internal(original, name) == shader.with_suffix('.hlsl').read_text()
    glsl = shader.with_suffix('.glsl').read_text()
    assert glsl.count('texelFetch(') == 1 and glsl.count('roundEven(') == 7
    assert glsl.count('0.001953125') == glsl.count('0.00390625') == 3
    assert glsl.count('< 0.5') == glsl.count('> 0.0') == 3 and 'textureSamples(' not in glsl
    for name in ('copy_7e3_ps', 'copy_7e3_ms_ps'):
        original = (ROOT/'src/gpu/shaders'/f'{name}.hlsl').read_text()
        shader = OUT/'nx'/name
        assert lower_internal(original, name) == shader.with_suffix('.hlsl').read_text()
        glsl = shader.with_suffix('.glsl').read_text()
        assert glsl.count('texelFetch(') == 1 and glsl.count('roundEven(') == 4
        assert glsl.count('1107230720u') == glsl.count('32767u') == glsl.count('4294901760u') == 3
        assert glsl.count('0.001953125') == 3 and 'exp2(' not in glsl
        assert ('textureSamples(' in glsl) == (name == 'copy_7e3_ms_ps')
        try:
            lower_internal(original.replace('.Load(', '.Sample('), name)
        except AssertionError:
            continue
        raise AssertionError('accepted a filtered 7e3 input')


check_half_resolve()
print('All 65536 half inputs and three 7e3 resolve programs verified')

for name in ('present_ps', 'present_single_ps'):
    original = (ROOT/'src/gpu/shaders'/f'{name}.hlsl').read_text()
    shader = OUT/'nx'/name
    assert shader.with_suffix('.hlsl').read_text() == lower_internal(original, name)
    glsl = shader.with_suffix('.glsl').read_text()
    assert 'GammaTableIndex' in glsl and glsl.count('texelFetch(') == 3
    # The single-tap path reads finite UNORM values directly. The general
    # filter also handles NaNs and -0. Both preserve the upper knot (254,255).
    if name == 'present_single_ps':
        positions = re.findall(
            r'float (_\d+) = clamp\((_\d+\.[xyz]), 0\.0, 1\.0\) \* 255\.0;', glsl)
        assert [v[-1] for _, v in positions] == list('xyz')
    else:
        positions = re.findall(
            r'float (_\d+) = \(\((_\d+) > 0\.0\) \? clamp\(\2, 0\.0, 1\.0\) : 0\.0\) \* 255\.0;', glsl)
    assert len(positions) == 3
    for position, _ in positions:
        index = re.search(r'int (_\d+) = min\(int\(' + position + r'\), 254\);', glsl)[1]
        assert f', {position} - float({index}));' in glsl
    assert glsl.count(' = mix(') == 3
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
            if register == 'horizontal':
                altered, count = re.subn(r'(tfetch2D\([^\n]+?\)\))\.x;', r'\1.y;', base, count=1)
                assert count == 1
                try:
                    material_pixel(altered, program)
                except AssertionError:
                    pass
                else:
                    raise AssertionError('accepted non-depth shadow tap')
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
    if ps in ZERO_DETAIL_ALPHA:
        assert program[0] == ZERO_DETAIL_ALPHA[ps]
        assert expected.count('float4 r1 = iTexCoord5;') == 1
        expected = expected.replace('float4 r1 = iTexCoord5;', 'float4 r1 = float4(iTexCoord5.xyz, 0.0);')
    if ps in BUMP_SHADOW:
        unit, packed = {0x5e3a666b748e4ab2: ('r5', 'r9'), 0xc977b75fe38d1382: ('r1', 'r5'),
                        0x7f43728b7abae8fc: ('r1', 'r10')}[ps]
        dot = f'dotz({unit}.zxyw, {packed}.xyzw)'
        assert expected.count(dot) == 1
        expected = expected.replace(dot, f'{unit}.w + mulz({unit}.w, 1.0)')
        try:
            material_pixel(base.replace(dot, dot.replace('.zxyw', '.xyzw')), program)
        except AssertionError:
            pass
        else:
            raise AssertionError('accepted changed reflection order')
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

from shaders import SIGNED_LIGHT_RGB, positive_rgb, positive_lighting, POINT_DIRECTIONS, MESH_POINTS, MESH_UV
from shaders import skinned_point_products, mesh_specular, DIFFUSE_ONLY
from shaders import mesh_point_products, mesh_normal, mesh_normal_products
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
        # Test the directional pass before the final grouping of predicates.
        with patch('shaders.group_mesh_lights', lambda source, vs: source):
            original = (instance_vertex(src, INSTANCE_BITS[0], VertexMode.FULL) if vs == INSTANCE_HASH else
                        geometry_vertex(src, next(p for p in GEOMETRY if p[0] == vs), False))
        optimized = directional_vertex(original, vs)
        if vs != INSTANCE_HASH:
            with patch('shaders.positive_lighting', lambda body, vs: body), \
                 patch('shaders.mesh_specular', lambda body, vs: body), \
                 patch('shaders.skinned_point_products', lambda body, *args: body), \
                 patch('shaders.mesh_normal_products', lambda body, *args: body):
                prefix, before = directional_vertex(original, vs).split('void main(')
            after = positive_lighting(before, vs)
            spec = after if vs in DIFFUSE_ONLY else mesh_specular(after, vs)
            final = mesh_normal_products(spec, vs, hemi, False) if vs in MESH_POINTS else spec
            if vs in POINT_DIRECTIONS:
                final = skinned_point_products(spec, vs, False)
            assert prefix + 'void main(' + final == optimized
            assert before.split('FogNearMiddleFar.', 1)[1] == after.split('FogNearMiddleFar.', 1)[1]
            assert before.count('DirLightCol(') == after.count('DirLightCol(')
            assert before.count('PointLightCol(') == after.count('PointLightCol(')
            assert before.count('log2(') == after.count('log2(')
            signed = vs in SIGNED_LIGHT_RGB
            diffuse = 2 if vs == 0xd7a4920fb48702d3 else 4
            point = 4 if vs in (0x7d7b9634653fdb27, 0xc0a01b9997dac5c8) else 0
            assert after.count('precise float nxPositive = ') == diffuse + point
            assert after.count('nxPositive >= asfloat(0x00800000)') == diffuse + point
            assert after.count('!(nxPositive >=') == point
            assert after.count('nxPositive * DirLightCol(') == (diffuse if signed else 0)
            if signed:
                for old, new in (('nxProduct0_2.z;', 'nxProduct0_2.z; p0 = !p0;'),
                                 ('nxProduct0_1.x +', 'nxProduct0_3.x +')):
                    assert old in before
                    try:
                        positive_lighting(before.replace(old, new), vs)
                    except AssertionError:
                        continue
                    raise AssertionError('accepted a changed diffuse dot or predicate')
            assert after.count('nxPositive, 0.0) * DirLightCol(') == (0 if signed else diffuse)
            for invalid in (before.replace('float4 c255 = asfloat', 'float4 c254 = asfloat'),
                            before.replace('DirLightCol(', 'DirLightVec(')):
                assert invalid != before
                try:
                    positive_lighting(invalid, vs)
                except AssertionError:
                    continue
                raise AssertionError('accepted a mismatched lighting input')
            expected = 4 if vs == 0x50fbc464c050f4dc else 6 if vs == 0xd7a4920fb48702d3 else 8
            if vs in SIGNED_LIGHT_RGB:
                expected = 0
            assert before.count('nxLightColor(') == expected
            powers = original.count('mulz(SpeqObjCol.w, r0.x)')
            assert optimized.count('nxLightColor(') + (0 if signed else diffuse + powers) == expected + 1
            assert optimized.count('ps = SpeqObjCol.w * r0.x;') == powers
            assert optimized.count('ps = log2(abs(nxBase));') == powers
            assert optimized.count('and(nxBase > 0.0, r0.x >= asfloat(0x00800000))') == powers
            if powers:
                assert powers == 4
                for i in range(4):
                    rgb = f'DirLightCol({i}).xyz'
                    suffix = f'r0.x * {rgb}, (float3)0.0)' if signed else f'r0.x, 0.0) * {rgb})'
                    assert spec.count(suffix) == 1
                for old, new in (('r0.xxx, DirLightCol(2)', 'r0.xxx, DirLightCol(3)'),
                                 ('ps = exp2(r0.x);', 'p0 = !p0; ps = exp2(r0.x);')):
                    assert old in after
                    try:
                        mesh_specular(after.replace(old, new), vs)
                    except AssertionError:
                        continue
                    raise AssertionError('accepted an altered specular color or predicate')
        body = optimized.split('void main(')[1]
        assert body.count('nxProject(') == 2 and body.count('nxProjectY(') == 1
        assert ('HemisphereMat(' in body) == (hemi in ('Dynamic', 'Upright'))
        assert ('AmbientLightP2.xyz' in body and
                bool(re.search(r'nxColor\(r\d+\.[xyzw]+, AmbientLightP2\.xyz\)', body)) == ambient)
        assert body.count('nxShadowY(') == 1
        matrix = 'ShadowMat_WLPB' if vs == INSTANCE_HASH else 'ShadowMat_LPB'
        assert body.count(matrix + '(') == 4
        mutations = [original.replace(matrix + '(2)', matrix + '(1)'),
                     original.replace('g_Booleans(0) & 1u', 'g_Booleans(0) & 8u')]
        if vs == INSTANCE_HASH:
            mutations.append(original.replace('r7.w = 1.0;', 'r7.w = 0.0;'))
        if vs in MESH_POINTS:
            reg, normal = mesh_normal(body)
            assert f'precise float3 nxShadowDot = {normal} * ShadowDirection.zxy;' in body
            assert body.count('nxShadowDot.x + nxShadowDot.y + nxShadowDot.z + 0.0;') == 1
            mutations.append(original.replace('ShadowDirection.zxy', 'ShadowDirection.xyz'))
            mutations.append(original.replace('#define ShadowDirection ', '#define OtherDirection '))
            if vs != 0xd7a4920fb48702d3:
                assert f'nxLightVector0 = {normal};' in body
            if hemi == 'Upright':
                assert body.count('HemisphereMat(') == 2
                assert 'HemisphereMat(0).xz' in body and 'HemisphereMat(2).xz' in body
                assert f'mulz({reg}.y, 1.0)' not in body
                mutations.append(original.replace('HemisphereMat(2).xyzw', 'HemisphereMat(0).xyzw'))
            if hemi == 'Identity':
                for axis in 'xyz':
                    assert f'mulz({reg}.{axis}, 1.0)' not in body
                temp, length, scale = {
                    0x50fbc464c050f4dc: ('r1', 'r0.w', 'r0.w'),
                    0x776907c0bbff3a2c: ('r1', 'r0.w', 'r0.w'),
                    0xd7a4920fb48702d3: ('r0', 'r1.x', 'r0.x'),
                }.get(vs, ('r4', 'r0.x', 'r0.x'))
                assert body.count(f'{length} = nxLengthSq4({temp}.wzxy);') == 1
                assert body.count(f'rsqrt(select({length} > 0.0, {length}, 1.0))') == 1
                assert body.count(f' = ({temp}.y * {scale});') == 1
                if vs == 0xd7a4920fb48702d3:
                    assert 'r0.xyzw = float4(r10.yzx, 0.0);' in body
                mutations.append(original.replace('HemisphereMat(2).xyzw', 'HemisphereMat(0).xyzw'))
            assert 'precise float3 v = nxNonzero(a,b);' in optimized
            for curve in (False, True):
                variant = directional_vertex(original, vs, curve=curve)
                for i in range(4):
                    block = variant.split(f'PointLightPos({i}).xyz')[1].split('\n\t}', 1)[0]
                    outside, inside, *last = block.split('if (p0)')
                    assert len(last) == int(vs in MESH_UV)
                    if last:
                        assert last[0].count('mulz(') == 1 and 'PointLight' not in last[0]
                        if vs in (0x18161e8508c7fb4d, 0x776907c0bbff3a2c):
                            assert 'nxPointRGB = mulz(' in inside
                            assert 'mulz(nxPointRGB.zyx, r0.xxx)' in last[0]
                    assert outside.index('sqrt(abs(') < outside.index('ps = c255.z +') < outside.index(f'PointLightPos({i}).w >')
                    assert 'rcp(' not in outside
                    assert inside.index('rcp(') < inside.index('nxNonzero(') < inside.index('r0.x = nxDot(')
                    assert f', {normal});' in inside
                    assert inside.count(f'PointLightCol({i})') == 1
            mutations.append(original.replace('PointLightPos(2).w > ', 'PointLightPos(2).w >= '))
            if vs == 0xd7a4920fb48702d3:
                assert variant.count('g_Booleans(0) & 1u') == 1
                assert '\n\telse\n\t{\n\t\tr1.yzw = ' in variant
            mutations.append(original.replace('0x358637BD', '0x0'))
        if vs in POINT_DIRECTIONS:
            for curve in (False, True):
                variant = directional_vertex(original, vs, curve=curve)
                for i in range(4):
                    pos = f'PointLightPos({i}).w > '
                    block = variant.split(pos)[1].split('\n\t}', 1)[0]
                    outside, inside = block.split('if (p0)')
                    assert 'rsqrt(' not in outside
                    sq, = re.findall(r'rsqrt\(abs\((r\d+\.[xyzw])\)\)', inside)
                    assert f'({sq} > 0.0) ? rsqrt(abs({sq})) : FLT_MAX;' in inside
                    shared = vs in (0xd03a50e8a124940e, 0xe70e22c9b3ad0486)
                    dot = 'nxDot(' if shared else 'dotz('
                    assert inside.index('rsqrt(') < inside.index('nxNonzero(') < inside.index(dot)
                    assert inside.count('nxLightNormal') == int(shared)
                    assert variant.count('precise float3 nxLightNormal = ') == int(shared)
                    assert inside.count(f'PointLightCol({i})') == 1
                if vs == 0xc0a01b9997dac5c8:
                    assert variant.count('g_Booleans(0) & 1u') == 1
                    assert '\n\telse\n\t{\n\t\tr0.yzw = ' in variant
            mutations.append(original.replace('PointLightPos(2).w > ', 'PointLightPos(2).w >= '))
        if vs in (INSTANCE_HASH, 0x63dba211f09cfa2e, 0x736d6a13f0311afd,
                  0xcf9def7451f09e23, 0xd7a4920fb48702d3):
            assert len(re.findall(r'(r\d+)\.w \+ mulz\(\1\.w, 1\.0\)', body)) == 1
            mutations.append(original.replace(', c255.yyyy);', ', c255.xxxx);'))
            if vs != INSTANCE_HASH:
                assert body.count('precise float3 nxView = ') == int(vs != 0xd7a4920fb48702d3)
                xyz = reg + ('.yzx' if normal.endswith('.xyz') else '.xyz')
                assert body.count(f'{xyz} == 0.0), (float3)0.0, (') == 1
                reflection = f'mulz(r0.xxx, {xyz}) + -'
                assert original.count(reflection) == 1
                mutations.append(original.replace(reflection, f'mulz(r0.yyy, {xyz}) + -'))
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
            masked = vs in (0x7d7b9634653fdb27, 0xc0a01b9997dac5c8)
            assert body.count('precise float3 nxProduct') == 4 * (shared + masked)
            assert body.count('nxMask = abs(') == int(masked)
            if masked:
                basis = 'r0.xyz' if vs == 0xc0a01b9997dac5c8 else 'r3.xyz'
                init = f'nxMask = abs({basis}) < asfloat(0x00800000);'
                assert body.count(init) == 1 and 'nxLightVector0' not in body
                for i in range(4):
                    expr = f'nxProduct0_{i} = select(nxMask, (float3)0.0, {basis} * -DirLightVec({i}).xyz);'
                    assert body.index(init) < body.index(expr)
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
            if vs in MESH_POINTS:
                assert len(re.findall(r'\(r\d+\.[xyzw] \* PointLightAtt\([0-3]\)\.x\)', body)) == 4
            else:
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
    if name == UNORM_INPUTS[1]:
        src = lower_game((OUT/'hlsl'/(name + '.hlsl')).read_text(), 'ps')
        body = unorm_pixel(src, name)
        assert re.findall(r'tfetch2D\([^\n]+', body) == re.findall(r'tfetch2D\([^\n]+', src)
        assert 'oC0.w = mulz(r0.w, r2.w);' in body
        assert 'oC0.xyz = mulz(r0.xyz, r3.www) + r2.xyz;' in body
        for x in 'xyz':
            assert f'precise float nxMix{x} = r0.{x} * r1.{x};' in body
            assert f'precise float nxLit{x} = nxMix{x} * r2.{x};' in body
            assert (f'r2.{x} = select(any(bool3(abs(r1.{x}) < asfloat(0x00800000), '
                    f'abs(nxMix{x}) < asfloat(0x00800000), abs(r2.{x}) < asfloat(0x00800000))), '
                    f'0.0, nxLit{x});') in body
        for kind in ('Texture2D', 'Sampler'):
            decl = f'#define TextureSampler2_{kind}DescriptorIndex nx{kind.removesuffix("2D")}1'
            assert decl in src
            try:
                unorm_pixel(src.replace(decl, decl[:-1] + '0'), name)
            except AssertionError:
                continue
            raise AssertionError('accepted a different detail binding')
    if name in UNORM_INPUTS[2:]:
        detail = name in UNORM_INPUTS[2:5] or name.startswith('5e3a')
        slot = int(detail)
        sampler = 'TextureSampler2' if detail else 'TextureSampler'
        source = UNORM_INTACT.get(name, name)
        src = lower_game((OUT/'hlsl'/(source + '.hlsl')).read_text(), 'ps')
        for kind in ('Texture2D', 'Sampler'):
            decl = f'#define {sampler}_{kind}DescriptorIndex nx{kind.removesuffix("2D")}{slot}'
            assert decl in src
            try:
                unorm_pixel(src.replace(decl, decl[:-1] + str(1 - slot)), name)
            except AssertionError:
                continue
            raise AssertionError('unverified material texture binding')
        if name in UNORM_JOINTS:
            body = unorm_pixel(src, name)
            assert body.count('clip(') == 1 and 'mulz(r2.y, r4.w)' in body
            rgb = 'r2.yzw' if name.startswith('3a55') else 'r4.yzw'
            assert 'bool3 nxDark = abs(r2.xzw) < asfloat(0x00800000);' in body
            assert f'select(or(abs({rgb}) < asfloat(0x00800000), nxDark), (float3)0.0, {rgb})' in body
            assert 'mulz(r0.xyz, r5.www)' in body
            assert re.findall(r'tfetch2D\([^\n]+', src) == re.findall(r'tfetch2D\([^\n]+', body)
            for old, new in [('SupDel regs[30]', 'SupDel regs[29]'), ('0x3F800000, 0x0));', '0x3F800001, 0x0));'),
                             ('-r2.yyyy + SupDel.xyzw', '-r2.xxxx + SupDel.xyzw')]:
                assert old in src
                try:
                    unorm_pixel(src.replace(old, new), name)
                except AssertionError:
                    continue
                raise AssertionError('accepted altered joint or blend inputs')
        if name in UNORM_INTACT:
            base = unorm_pixel(src, source)
            clip = 'clip(any(c255.xxxx > r5.xyzw) ? -1 : 1);'
            assert base.count(clip) == 1 and base.count('clip(') == 2
            assert base.replace(clip, '') == unorm_pixel(src, name)
            for old, new in [('SupDel regs[30]', 'SupDel regs[29]'), ('-r5.yyyy + SupDel', '-r5.xxxx + SupDel')]:
                assert old in src
                try:
                    unorm_pixel(src.replace(old, new), name)
                except AssertionError:
                    continue
                raise AssertionError('accepted altered normal material joint test')
        if source in UNORM_NORMALS:
            body = unorm_pixel(src, name)
            check_normal_lights(body, detail)
            assert body.count('precise float3 nxUnit =') == body.count('precise float nxTwice =') == 1
            assert ' * BumpFactor.ww;' in body
            if detail:
                assert body.count('g_Booleans(4) & 1024u') == body.count('select(abs(r0.zyx)') == 1
                assert 'if ((g_Booleans(4) & 1024u) == 0) r1.xzw = r1.xzw + r1.xzw;' in body
                assert body.index('g_Booleans(4) & 1024u') < body.index('select(abs(r0.zyx)')
                for rgb in ('r1.xzw', 'r0.xyz'):
                    assert body.count(f'select(abs({rgb}) < asfloat(0x00800000), (float3)0.0, {rgb})') == 1
                assert 'mulz(r0.xyz, r7.www) + r6.xyz' in body
            else:
                assert body.count('precise float3 nxAlbedo = r0.xzw;') == 1
                assert body.count('select(or(abs(r0.xyz) < asfloat(0x00800000), '
                                  'abs(nxAlbedo) < asfloat(0x00800000)), (float3)0.0, r0.xyz)') == 1
                assert 'mulz(r0.xyz, r8.www) + r7.xyz' in body
            for kind in ('Texture2D', 'Sampler'):
                decl = f'#define NormalSampler_{kind}DescriptorIndex nx{kind.removesuffix("2D")}2'
                assert decl in src
                try:
                    unorm_pixel(src.replace(decl, decl[:-1] + '0'), name)
                except AssertionError:
                    continue
                raise AssertionError('accepted changed material normal map binding')
        if int(name[:16], 16) in UNORM_SHADOWS:
            body = unorm_pixel(src, name)
            ref = shadow_pixel(src, int(name[:16], 16))
            assert re.findall(r'tfetch2D\([^\n]+', ref) == re.findall(r'tfetch2D\([^\n]+', body)
            assert re.findall(r'clip\([^\n]+', ref) == re.findall(r'clip\([^\n]+', body)
            count = 2 if name.startswith('855d') else 1
            assert body.count('bool3 nxDark = abs(') == count
            if name.startswith(('855d', 'f7be')):
                assert body.count('nxDark = or(') == count
                assert body.count('or(nxDark, abs(') == 2 * count
            elif name.startswith('6a0b'):
                assert 'r5.xzw = r5.xzw + r5.xzw;' in body
                assert 'bool3 nxDark = abs(r0.zyx) < asfloat(0x00800000);' in body
                assert 'r3.xyzw = float4(mulz(r5.y, r3.w), select(' in body
            elif name.startswith('981c'):
                assert 'oC0.w = mulz(r0.y, r2.w);' in body
                assert 'r0.xyz * r2.xxx)' in body
            else:
                assert 'float4(mulz(r5.y, r3.w), r5.xzw * r3.xyz)' in body
                assert 'r5.yzw * r3.xxx)' in body
print('UNORM material texture bindings and input ranges verified')
for vs in set(ZERO_DETAIL_ALPHA.values()):
    source = (OUT/'nx'/f'{vs:016x}_vs.hlsl').read_text()
    check_detail_alpha(source)
    for change in ('oTexCoord5.w = 1.0;', 'oTexCoord5 = 0.0;', 'oTexCoord5.w = 0.0;\noTexCoord5.zw = 1.0;'):
        try:
            check_detail_alpha(source.replace('oTexCoord5.w = 0.0;', change))
        except AssertionError:
            continue
        raise AssertionError(f'accepted changed detail opacity on {vs:016x}')
for name in PARTICLE_KEYS:
    vertex = name == PARTICLE_VS
    src = (OUT/'hlsl'/(name + '.hlsl')).read_text()
    code = particle_shader(src, name)
    if name == STRIP_NO_FOG[0]:
        assert 'g_Booleans(0) & 2u' not in code and 'g_Booleans(0) & 4u' in code
        assert code.count('oColor1 = 0.0;') == 1 and 'oColor1.xyzw =' not in code
        changes = (('g_Booleans(0) & 2u', 'g_Booleans(0) & 4u'), ('oColor1 = 0.0;', 'oColor1 = 1.0;'))
    elif name == STRIP_NO_FOG[1]:
        assert 'r0.x = mulz(r0.x, r1.w);' in code
        assert 'oC0.w = (asuint(r0.x) == 0x80000000u) ? 0.0 : r0.x;' in code
        assert 'if (!(oC0.w > g_AlphaThreshold)) discard;' in code
        assert 'oC0.xyz = mulz(r0.yzw, r1.xyz);' in code and 'r2.w' not in code
        changes = (('mulz(-r0.x, r2.w)', 'mulz(-r0.x, r2.x)'), ('alpha > reference;', 'alpha >= reference;'))
    elif vertex:
        assert 'nointerpolation out float4 oColor0' in code and code.count('7u * iInstanceId') == 7
        changes = (('WorldMtx(1)', 'WorldMtx(2)'), ('WorldViewProj(3)', 'WorldViewProj(2)'),
                   ('oColor0 = 0.0;', 'oColor0 = 1.0;'))
    else:
        assert 'nointerpolation in float4 iColor0' in code and 'oC0.w > g_AlphaThreshold' in code
        assert code.index('\toC0.w =') < code.index('if (!(oC0.w >') < code.index('\toC0.xyz =')
        changes = (('ColorParam.w', 'ColorParam.y'), ('alpha > reference;', 'alpha >= reference;'))
    for before, after in changes:
        assert before in src
        try:
            particle_shader(src.replace(before, after), name)
        except AssertionError:
            continue
        raise AssertionError('accepted changed particle transform, color or alpha comparison')
    check_particle_blob(name, (OUT/'nx'/('particle_' + name + '.blob')).read_bytes())

for name, base in RAMP_PARTICLES.items():
    raw = (OUT/'hlsl'/(PARTICLE_PROGRAMS[name] + '.hlsl')).read_text()
    generic = particle_shader(raw, base)
    fast = particle_shader(raw, name)
    assert fast == particle_ramp(generic, base)
    if base in QUAD_VERTICES:
        assert fast.count('r1.w == 0.0') == fast.count('r1.z == 0.0') == 2
        assert fast.count('bool4(false, abs(') == 1
        gate = 'if (((g_Booleans(0) & 2u) != 0) == true)'
        assert gate not in fast and 'r0.xyzw = 0.0;' not in fast.split('void main(', 1)[1]
        for term in (gate, 'r1.zw = f16tof32(', 'mulz(r1.zzzz, ', 'mulz(r1.www, '):
            assert generic.count(term) == 1
            try:
                particle_ramp(generic.replace(term, 'unexpected('), base)
            except AssertionError:
                continue
            raise AssertionError('accepted a changed quad position transform')
    assert fast.count('precise float nxD = sqrt(abs(r0.x));') == 1
    assert 'nxY * -FogMiddleCol.xyz + FogMiddleCol.xyz' in fast and 'FogFarCol.' not in fast
    assert 'nxFarFog = nxY * (-FogNearMiddleFar.w + 1.0) + FogNearMiddleFar.w;' in fast
    assert fast[fast.rindex('oPos.xyzw ='):] == generic[generic.rindex('oPos.xyzw ='):]
    for old, new in (('FogNMFdist.xy', 'FogNMFdist.yx'), ('#define FogFarCol ', '#define BogusFar '),
                     ('FogNearMiddleFar.xyz >', 'FogNearMiddleFar.xyz >=')):
        assert old in generic
        try:
            particle_ramp(generic.replace(old, new), base)
        except AssertionError:
            continue
        raise AssertionError(f'accepted changed particle fog data in {name}')
    check_particle_blob(name, (OUT/'nx'/('particle_' + name + '.blob')).read_bytes())

for name, vs in FADE_VERTICES.items():
    # Compare the entire vertex program before the compiler drops unused
    # color math. Prove the paired TU3 consumer uses no other fog lane.
    src = (OUT/'hlsl'/(vs + '.hlsl')).read_text()
    original = particle_shader(src, vs) if name == FADE_BATCH else particle_vertex(src, vs)
    code = particle_shader(src, name)
    assert code.count('oColor1.w = max(r0.w, r0.w);') == 1
    assert code.replace('oColor1.w = max(r0.w, r0.w);', 'oColor1.xyzw = max(r0.xyzw, r0.xyzw);') == original
    ps, fog = (STRIP_NO_FOG[1], 'r2') if name == FADE_STRIP else ('3fbfe20cd1cca7f5_ps', 'r1')
    pixel = (OUT/'hlsl'/(ps + '.hlsl')).read_text()
    if name == FADE_BATCH:
        pixel = particle_shader(pixel, ps)
    body = pixel.split('void main(')[1]
    assert body.count('iColor1') == 2 and body.count(f'float4 {fog} = iColor1;') == 1
    assert re.findall(rf'\b{fog}\b(?:\.\w+)?', body) == [fog, fog + '.w']
    assert f'oC0.w = mulz(-r0.x, {fog}.w) + r0.x;' in body
    check_particle_blob(name, (OUT/'nx'/('particle_' + name + '.blob')).read_bytes())

lit = (OUT/'hlsl'/(LIT_STRIP_VS + '.hlsl')).read_text()
body = particle_shader(lit, LIT_STRIP).split('void main(')[1]
assert 'vfetchRaw(' not in body and 'g_Booleans(' not in body
assert 'nxDecodeNormal(memExportSwap32(packed0.w, 2u)).zyx' in body and 'in uint4 packed0' in body
assert body.count('nxNonzero(r4.xyz, r1.zzz)') == 4
for light in range(4):
    pos = body.index(f'PointLightPos({light}).w > r1.y;')
    branch = body.index('if (p0)', pos)
    assert pos < branch < body.index('rsqrt(abs(r1.x))', pos) < body.index(f'PointLightAtt({light})', pos)
    assert body.count(f'PointLightCol({light})') == 1
for before, after in (('PointLightPos(1).w', 'PointLightPos(2).w'), ('16, true, false', '16, false, false'),
                      ('g_Booleans(0) & 4u', 'g_Booleans(0) & 8u')):
    assert before in lit
    try:
        particle_shader(lit.replace(before, after), LIT_STRIP)
    except AssertionError:
        continue
    raise AssertionError('unknown lit strip program')
check_particle_blob(LIT_STRIP, (OUT/'nx'/('particle_' + LIT_STRIP + '.blob')).read_bytes())
short = particle_shader(lit, BOUNDED_STRIP).split('void main(')[1]
assert short.count('nxPointDirection(r4.xyz, r1.zzz)') == 4 and 'nxPointDirection(' not in body
assert short.count('nxPointDot(') == 4 and short.count(' * PointLightCol(') == 4
assert short.count('nxStripDot(') == 3
for strip in (short, body):
    assert strip.count('nxPositive >= asfloat(0x00800000)') == 3
    assert strip.count('abs(r1.zyx) < asfloat(0x00800000)') == 4
    assert strip.count('nxScale >= asfloat(0x00800000)') == 4
    for i, c in enumerate('zyx'):
        assert strip.count(f'precise float nxPositive = r1.{c};') == 1
        assert strip.count(f'nxPositive * DirLightCol({i}).xyz') == 1
        assert strip.count(f'abs(DirLightCol({i}).xyz)') == int(strip == body)
    for i in range(4):
        point = strip.split(f'PointLightPos({i}).w > r1.y;')[1].split('r1.zyx * nxScale')[0]
        assert point.index('precise float nxScale = r0.w;') < point.index(f'PointLightCol({i})')
assert short.count('clamp(rsqrt(') == body.count('clamp(rsqrt(')
assert short[short.index('PointLightPos(3).w'):].split('PointLightCol(3)')[1] == body.split('PointLightCol(3)')[1]
for name in ('DirLightVec', 'DirLightCol', 'PointLightPos', 'PointLightCol', 'PointLightAtt'):
    changed = lit.replace(f'#define {name}(INDEX)', '#define Wrong(INDEX)')
    assert changed != lit
    try:
        particle_shader(changed, BOUNDED_STRIP)
    except AssertionError:
        continue
    raise AssertionError('unknown lit strip register')
check_particle_blob(BOUNDED_STRIP, (OUT/'nx'/('particle_' + BOUNDED_STRIP + '.blob')).read_bytes())

for name in STRIP_VERTICES:
    raw = (OUT/'hlsl'/(STRIP_NO_FOG[0] + '.hlsl')).read_text()
    code = particle_shader(raw, name).split('void main(')[1]
    assert 'vfetchRaw(' not in code and 'in uint4 packed0' in code and 'in uint packed1' in code
    assert 'memExportSwap32(packed1.x, 1u)' in code and '>> 16)).yx' in code
    assert code.index('r5.xyzw = mulz(') < code.index('r1.xyzw = (vfetchNormalize') < code.index('r3.xy = r3.xy + Scroll0.yx;')
    assert '0xFF, 8, false, false)' in code and '))).yzx * exp2(float(0))' in code
    for token in ('0, 57, false, true, 0, false).yzx', '3, 6, false, false, 0, false).zyxw', '4, 31, false, true, 0, false).xy'):
        assert token in raw
        try:
            particle_shader(raw.replace(token, token + 'x'), name)
        except AssertionError:
            continue
        raise AssertionError('unexpected particle strip swizzle')
    check_particle_blob(name, (OUT/'nx'/('particle_' + name + '.blob')).read_bytes())

for name, parent in QUAD_VERTICES.items():
    raw = (OUT/'hlsl'/(PARTICLE_VS + '.hlsl')).read_text()
    code = particle_shader(raw, name)
    old = particle_shader(raw, parent) if parent else particle_vertex(raw, PARTICLE_VS)
    if name in (QUAD_TINT, QUAD_BATCH_TINT):
        assert 'r0.xw = select(r7.xx == 0.0, r0.xy, c255.xx);' in old
        assert 'r0.xyz = mulz(r3.xyz, r0.xxx) + r2.xyz;' in old
        for bad in (old.replace('r0.xy, c255.xx);', 'r0.xy, c255.yy);'),
                    old.replace('r3.xyz, r0.xxx)', 'r3.xyz, r0.www)'),
                    old.replace('uint4(0x0, 0x3F800000, 0x0, 0x0)', 'uint4(0x1, 0x3F800000, 0x0, 0x0)')):
            assert bad != old
            try:
                fog_selection(bad, int(PARTICLE_VS[:16], 16))
            except (ValueError, AssertionError):
                continue
            raise AssertionError('accepted changed near weight or fog color product')
        old = fog_selection(old, int(PARTICLE_VS[:16], 16))
        assert 'select((r7.x == 0.0) && (r7.y == 0.0), r0.yzw, c255.xxx)' in old
    attr = '\n    [[vk::location(0)]] in uint2 packedQuad : TEXCOORD0,'
    assert code.count(attr) == 1
    assert code.replace(attr, '').split('\tuint nxPos =')[0] == old.split('\tvfetchIndex = r0.x;')[0]
    assert code.split('uint2(nxUv, nxUv >> 16));')[1] == old.split('2, 1, 31, false, true, 0, false).yx;')[1]
    assert 'uint nxPos = memExportSwap32(packedQuad.x, 1u)' in code
    assert 'uint nxUv = memExportSwap32(packedQuad.y, 1u)' in code
    assert 'vfetchLoad(' not in code.split('void main(')[1]
    check_particle_blob(name, (OUT/'nx'/('particle_' + name + '.blob')).read_bytes())

for name, ps in PARTICLE_UNORM.items():
    raw = (OUT/'hlsl'/(ps + '.hlsl')).read_text()
    code = particle_shader(raw, name)
    assert code.count('precise float nxOpacity = ') == code.count('precise float3 nxTint = ') == 1
    assert code.index('precise float nxOpacity') < code.index('if (!(oC0.w > g_AlphaThreshold)) discard;') < code.index('precise float3 nxTint')
    assert ('nointerpolation in float4 iColor0' in code) == (name in PARTICLE_BATCH)
    if ps.startswith('3fbf'):
        assert ('r0.x = ps;\n\tprecise float nxFalloff = select(or(abs(r1.w) < asfloat(0x00800000), '
                'r0.x < asfloat(0x00800000)), 0.0, -r0.x * r1.w);\n\t'
                'oC0.w = nxFalloff + r0.x;' in code)
        assert 'oC0.xyz = select(abs(r0.yzw) < asfloat(0x00800000), (float3)0.0, nxTint);' in code
    else:
        assert 'oC0.xyz = mulz(r2.xyz, r1.www) + r0.xyz;' in code
        assert 'r0.xyz = select(abs(r0.xyz) < asfloat(0x00800000), (float3)0.0, nxTint);' in code
    check_particle_blob(name, (OUT/'nx'/('particle_' + name + '.blob')).read_bytes())

for folder in ('nx', 'hlsl'):
    def source(vs):
        return (OUT/folder/f'{vs:016x}_vs.hlsl').read_text()
    depth = geometry_vertex(source(SKIN_DEPTH[0]), SKIN_DEPTH, False)
    ortho = directional_vertex(depth, SKIN_DEPTH[0])
    assert SKIN_DEPTH[:2] == (0x14ea8c032640b5d7, 0x218e6ea759a50b39)
    caster = (OUT/'hlsl/218e6ea759a50b39_ps.hlsl').read_text()
    assert source_key(caster.split('void main(')[1]) == 0x589adcefd7573e12
    assert 'float4 SupDel : packoffset(c30);' in caster
    assert '#define SupDel vk::RawBufferLoad<float4>(g_PushConstants.PixelShaderConstants + 480, 0x10)' in caster
    assert 'r1.x = (c255.x + r1.w) + 0.0;' in ortho and 'r0.w = ps;' in ortho
    assert 'oTexCoord6.xy = max(r0.xw, r0.xw);' in ortho
    assert ortho.count('ViewProj(') == depth.count('ViewProj(')
    assert 'nxP = nxAP + nxDP;' in ortho
    assert 'mulz(' not in ortho.split('nxP = nxAP + nxDP;', 1)[1]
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
        emitted = path.with_suffix('.hlsl').read_text().split('void main(')[1]
        if program[0] in MESH_POINTS:
            host = (OUT/'hlsl'/f'{program[0]:016x}_vs.hlsl').read_text()
            preview = geometry_vertex(host, program, three, mode).split('void main(')[1]
            assert 'nxDecodeNormal(memExportSwap32(packed0.w, 2u))' in preview
            for op in ('nxMeshDotZXY(', 'nxPointDirection(', 'nxDot(', 'nxLightVector0 = '):
                assert preview.count(op) == emitted.count(op)
        halves = re.findall(r'f16tof32\(uint2\(nxFetchSwap\(packed\d+\.\w, (\du)\)', emitted)
        if program[3]:
            assert 'nxFetchSwap(' not in emitted
            assert emitted.count('f16tof32(') == emitted.count('f16tof32(uint2(packed')
        else:
            assert halves == ['1u'] * emitted.count('f16tof32(')
        if 'nxDecodeNormal(' in emitted:
            # The original normalize performs a division. A pre-rounded
            # reciprocal can change a component by one binary32 ULP.
            glsl = path.with_suffix('.glsl').read_text()
            assert re.search(r'precise vec3 \w+ = [^;]+ / vec3\(1023\.0, 1023\.0, 511\.0\);', glsl)
        if program in COLOR_STRIPS:
            if program[0] == 0x1cac2faf8846cce2:
                assert emitted.count('if (p0)') < base.count('if (p0)')
                assert re.findall(r'if \(p0\)\n\s*\{\n\s*r1\.xyz = mulz\([^\n]+ \+ r1\.xyz;', emitted) == \
                       re.findall(r'if \(p0\)\n\s*\{\n\s*r1\.xyz = mulz\([^\n]+ \+ r1\.xyz;', base)
            assert not three and mode in (VertexMode.FULL, VertexMode.PAIRED)
            text = path.with_suffix('.hlsl').read_text()
            word = 'packed0.w' if program == COLOR_STRIPS[0] else 'packed1.x'
            assert f'uint4({word} >> 8, {word} >> 16, {word} >> 24, {word}) & 0xFF' in emitted
            assert f'nxFetchSwap({word},' not in emitted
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
            position = re.findall(r'precise float3 nxPosition = select\(abs\((r\d+)\.xyz\) '
                                  r'< asfloat\(0x00800000\), \(float3\)0.0, \1\.xyz\);', source)
            assert len(position) == 1
            assert source.count(f'dotz({position[0]}.wzxy, ') == 6
            assert source.count('nxPosition.') == 6
            for joint in ('A', 'B'):
                expression, = re.findall(rf'\bnx{joint}P = (.+nxPosition.+);', source)
                assert expression.startswith('float3(') and expression.count('.w') == 3
                assert re.findall(r'nxPosition\.(\w) \* float3\(', expression) == list('zxy')
            assert source.count('[branch] if ((asuint(') == 1
            additions = re.findall(r'nx[PN] = (.*asfloat\(boneMeta\.z\).*);', source)
            if program == SKIN_DEPTH:
                assert additions == ['nxAP + asfloat(boneMeta.z)']
            elif program[0] in (0xd03a50e8a124940e, 0xe70e22c9b3ad0486):
                assert additions == ['asfloat(boneMeta.z) + nxAP', 'asfloat(boneMeta.z) + nxAN']
            else:
                assert not additions
            bad = path.with_suffix('.glsl').read_text().replace('<< 1u) != 0u)', '<< 1u) > 1u)')
            try:
                check_geometry(bad, program, mode)
            except AssertionError:
                pass
            else:
                raise AssertionError("accepted altered skin weight branch")
            text = path.with_suffix('.glsl').read_text()
            two = program[0] in SECOND_JOINT_RUN
            assert ('Palette.boneMeta.y' in text) == two
            op = '!=' if two else '<'
            upper = 'Palette.boneMeta.y' if two else 'Palette.boneMeta.x'
            for changed in (text.replace(f' {op} Palette.boneMeta.x', ' == Palette.boneMeta.x'),
                            text.replace(f' < {upper}', f' <= {upper}'),
                            text.replace(f'24u) < {upper}', f'16u) < {upper}'),
                            text.replace(f'255u) {op} Palette.boneMeta.x', f'127u) {op} Palette.boneMeta.x'),
                            text.replace('boneRow[256]', 'boneRow[255]'),
                            text.replace('boneRow[256][3]', 'boneRow[256][4]'),
                            text.replace('24u][0]', '24u][1]'),
                            text.replace('255u][2]', '255u][0]')):
                assert changed != text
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
            # Both fog variants must start at the original TU3 block.
            with patch('shaders.fog_selection', lambda source, vs: source), \
                 patch('shaders.group_mesh_lights', lambda source, vs: source):
                ref = geometry_vertex(base, program, three, VertexMode.PAIRED if mode.paired else VertexMode.FULL)
            compiled = path.with_suffix('.hlsl').read_text()
            expected = directional_vertex(ref, program[0], mode.fog, mode.curve, mode.points)
            if not mode.fog and program in LIGHT_PROGRAMS:
                expected = fog_selection(expected, program[0])
            if mode.fog and mode.points is None:
                assert compiled.count('p.x = select(abs(delta.x) < asfloat(0x00800000), 0.0, p.x);') == 1
                assert 'nxPointDirection(' not in ref
                mesh = program[0] in MESH_POINTS
                if mesh:
                    assert compiled.count('p.y = select(abs(light.y) < asfloat(0x00800000), 0.0, p.y);') == 1
                    with patch('shaders.mesh_point_products', lambda body: body):
                        raw = directional_vertex(ref, program[0], True, mode.curve).split('void main(')[1]
                    assert mesh_point_products(raw) == compiled.split('void main(')[1]
                    normal = re.search(r'(r\d+)\.xyz = \(nxDecodeNormal\(nxFetchSwap\(packed0\.w', raw)[1]
                    # 9373 also uses dotz for a different input before light 0.
                    entry = raw.index('PointLightPos(0).xyz')
                    pos = raw.index('r0.x = dotz(', entry)
                    lane = re.match(r'r0\.x = dotz\((r\d+\.[xyzw])', raw[pos:])[1]
                    for changed in (raw.replace('nxDecodeNormal(nxFetchSwap(packed0.w', 'nxDecodeNormal(nxFetchSwap(packed0.z'),
                                    raw[:pos] + f'{normal}.x = 0.0; ' + raw[pos:],
                                    raw[:pos] + f'{lane} = 0.0; ' + raw[pos:],
                                    raw[:pos] + raw[pos:].replace('r0.x = dotz(', 'r0.x = dot(', 1)):
                        assert changed != raw
                        try:
                            mesh_point_products(changed)
                        except (AssertionError, ValueError):
                            continue
                        raise AssertionError(f'accepted a changed mesh direction or normal in {path.stem}')
                else:
                    assert 'nxMeshDotZXY' not in compiled
                for i in range(4):
                    block = compiled.split(f'PointLightPos({i}).xyz')[1].split('\n\t}', 1)[0]
                    assert block.count('nxPointDirection(') == 1
                    shared = program[0] in (0xd03a50e8a124940e, 0xe70e22c9b3ad0486)
                    dot = 'nxMeshDotZXY(' if mesh else 'nxDot(' if shared else 'dotz('
                    assert block.count('nxLightNormal') == int(shared)
                    assert block.index('if (p0)') < block.index('nxPointDirection(') < block.index(dot)
                    assert 'clamp(rcp(' not in block
                    assert block.count(f' * PointLightCol({i}).') == 1
                    tail = block.split(f'PointLightCol({i}).')[1]
                    if mesh:
                        assert ' * select(r0.x >= asfloat(0x00800000), r0.x, 0.0)) +' in tail
                    elif program[0] in (0x7d7b9634653fdb27, 0xc0a01b9997dac5c8):
                        rgb = 'r5.xyz' if program[0] == 0xc0a01b9997dac5c8 else 'r3.xyz'
                        assert 'precise float nxPositive = r0.x;' in tail
                        assert (f'select({rgb} > 0.0, {rgb} * select(nxPositive >= asfloat(0x00800000), '
                                'nxPositive, 0.0), (float3)0.0)') in tail
                    else:
                        assert shared and ('select(r0.yzw > 0.0, r0.yzw * select(r0.xxx >= '
                                           'asfloat(0x00800000), r0.xxx, 0.0), (float3)0.0)') in tail
                for name in ('PointLightPos', 'PointLightCol'):
                    altered = ref.replace(f'#define {name}(INDEX)', '#define Wrong(INDEX)')
                    assert altered != ref
                    try:
                        directional_vertex(altered, program[0], mode.fog, mode.curve)
                    except AssertionError:
                        continue
                    raise AssertionError('accepted a changed light register')
            if mode.curve:
                assert mode.fog and mode.points is None
                for i in range(4):
                    name = f'PointLightAtt({i}).'
                    rows = [line.strip() for line in ref.splitlines() if name in line]
                    assert rows and any(name + x in line for x in ('xy', 'y') for line in rows)
                    if program[0] in MESH_POINTS:
                        rows = [re.sub(r'mulz\((r\d+\.[xyzw]), (PointLightAtt\(\d\)\.[xy])\)',
                                       r'(\1 * \2)', row)
                                for row in rows]
                    else:
                        rows = [row.replace('dotz(', 'nxPointDot(') for row in rows]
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
                    if program[0] in (0x628d7474badf8c87, 0x9373e6b1b65c15fb):
                        zero = orig.split(' = ')[0] + ' = (float3)0.0;'
                        split = zero + '\n\t\t}\n\t\tif (p0)\n\t\t{'
                        assert expected.count(split) == 1
                        expected = expected.replace(split, zero)
                        assert zero + '\n\t\t\tr' in compiled
                for bit in (512, 1024, 2048, 4096):
                    assert f'g_Booleans(0) & {bit}u' not in compiled
            if mode.points == 1:
                expected = group_mesh_lights(expected, program[0])
            assert expected == compiled
            if mode.fog:
                assert compiled.count('precise float nxFarFog =') == 1
                assert compiled.count('[branch] if (FogNearMiddleFar.y > nxD)') == 1
                assert 'precise float nxY = (nxD + -FogNearMiddleFar.y) * FogNMFdist.y;' in compiled
                assert 'nxY * -FogMiddleCol.xyz + FogMiddleCol.xyz' in compiled
                assert 'nxFarFog = nxY * (-FogNearMiddleFar.w + 1.0) + FogNearMiddleFar.w;' in compiled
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
            expected = scene_math(expected, merge_predicates=not keep)
            if keep:
                assert set(MESH_ACCUMULATOR) == set(MESH_UV)
                accum = MESH_ACCUMULATOR[v]
                additions = re.compile(r'if \(p0\)\n\s*\{\n\s*' + re.escape(accum) + r' = mulz\([^\n]+;')
                assert additions.findall(expected) and additions.findall(fast) == additions.findall(expected)
                assert fast.count('if (p0)') < expected.count('if (p0)')
                expected = join_predicates(expected, color_accumulator=accum)
            assert fast == expected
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

from shaders import PACKED_NORMAL, normal_lanes, HALF_HIGH, half_pairs
pair_example = '''uint _3 = _1;
uint _4 = _3 >> 16u;
vec2 _5 = vec2(unpackHalf2x16(_1).x, unpackHalf2x16(_4).x).yx;'''
assert half_pairs(pair_example, 1, (0,)) == pair_example.replace('(_4).x', '(_3).y')
for changed in (pair_example.replace('16u', '15u'), pair_example.replace('vec2 _5', '_3 = _2;\nvec2 _5')):
    try:
        half_pairs(changed, 1, (0,))
    except AssertionError:
        continue
    raise AssertionError('accepted a changed upper half source')
for count, slots in HALF_HIGH.values():
    assert tuple(sorted(set(slots))) == slots and 0 <= slots[0] <= slots[-1] < count
assert 'asint(word.xxx << uint3(21, 10, 0)) >> int3(21, 21, 22)' in PACKED_NORMAL
assert 'precise float3 value = float3(raw) / float3(1023.0, 1023.0, 511.0);' in PACKED_NORMAL
assert 'select(value < -1.0, (float3)-1.0, value)' in PACKED_NORMAL
packed = '''ivec3 _3 = ivec3(uvec3(_2) << uvec3(21u, 10u, 0u)) >> ivec3(21, 21, 22);
precise vec3 _4 = vec3(_3) / vec3(1023.0, 1023.0, 511.0);
vec3 _5 = mix(_4, vec3(-1.0), lessThan(_4, vec3(-1.0)));'''
for word in ('_2', 'param_var_mesh.w'):
    fields = normal_lanes(packed.replace('_2', word))
    assert fields.count('bitfieldExtract(') == 3
    assert 'precise vec3 _4 = vec3(_3) / vec3(1023.0, 1023.0, 511.0);' in fields
    assert 'vec3 _5 = max(_4, vec3(-1.0));' in fields
    for start, width in ((0, 11), (11, 11), (22, 10)):
        assert fields.count(f'bitfieldExtract(int({word}), {start}, {width})') == 1
for changed in (packed.replace('10u', '11u'), packed.replace('511.0', '512.0'),
                packed.replace('lessThan(_4', 'lessThan(_5')):
    try:
        normal_lanes(changed)
    except AssertionError:
        continue
    raise AssertionError('accepted altered signed normal extraction')
for bits, offset, shift in ((11, 0, 21), (11, 11, 10), (10, 22, 0)):
    mask = (1 << bits) - 1
    sign = 1 << (bits - 1)
    for lane in range(mask + 1):
        for adjacent in (0, 0xffffffff):
            word = (lane << offset) | (adjacent & ~(mask << offset))
            shifted = (word << shift) & 0xffffffff
            raw = (shifted - ((shifted >> 31) << 32)) >> (32 - bits)
            assert raw == (lane ^ sign) - sign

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
    for (uint lo = 0; lo < 65536; ++lo) {
        const uint word = (lo << 16) | (65535 - lo);
        const auto before = nxFetchSwap(word, 2u);
        assert(nxFetchSwap(word, 1u) == ((before << 16) | (before >> 16)));
    }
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
from shaders import COMPOSITE_VS, composite_vertex
vertices = list((OUT / "hlsl").glob("*_vs.hlsl"))
assert vertices
for path in vertices:
    src = path.read_text()
    assert src.count(XENOS_SWAP) == 1, path
    lowered = lower_game(src, "vs")
    if path.stem in FOG_VERTICES:
        lowered = particle_vertex(lowered, path.stem)
    if path.stem == COMPOSITE_VS:
        for token in ("95, 4, 0, 37", "95, 4, 2, 37", "uint endian = constant.y & 3;",
                      "uint size = (constant.y >> 2) & 0xFFFFFFu;"):
            assert lowered.count(token) == 1
            try:
                composite_vertex(lowered.replace(token, "invalid"))
            except AssertionError:
                continue
            raise AssertionError("accepted a different composite vertex layout")
        lowered = composite_vertex(lowered)
        body = lowered.split("void main(", 1)[1]
        assert body.count("g_VertexFetch(95)") == 1 and body.count("vfetchLoad(") == 4
        assert "if (nxIndex < nxWords)" in body and "if (nxIndex + 2u < nxWords)" in body
        assert "vfetchRaw(" not in body and "nxStream.y & 3u" in body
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
    assert direct.count('nxBits.y & (1u << (iInstanceId & 31u))') == 1
    assert direct.count('precise float3 nxNrm =') == direct.count('precise float3 nxRef =') == 1
    assert direct.count('nxNrm * -DirLightVec(') == direct.count('nxRef * -DirLightVec(') == 4
    assert direct.count('nxDot(r0.zxy, nxNrm)') == 1
    assert direct.count('nxDot(r2.zxy, nxNrm)') == 3
    for i in range(4):
        block = direct.split(f'PointLightPos({i}).xyz')[1].split('\n\t}', 1)[0]
        assert block.index('sqrt(abs(') < block.index(f'PointLightPos({i}).w >') < block.index('if (p0)')
        assert block.index('if (p0)') < block.index('rsqrt(') < block.index('nxNonzero(') < block.index('nxDot(')
        sq = 'r0.x' if i else 'r2.x'
        assert f'({sq} > 0.0) ? rsqrt(abs({sq})) : FLT_MAX;' in block
    assert direct.count('nxNonzero(r4.xyz, r0.xxx)') == 1
    assert direct.count('nxNonzero(r2.xyz, r0.www)') == 3
    with patch('shaders.fog_selection', lambda source, vs: source):
        original_pair = instance_vertex(generic, bits, VertexMode.PAIRED)
    assert fog_selection(original_pair, INSTANCE_HASH) == paired
    ordered = instance_transform(directional_vertex(original_pair, INSTANCE_HASH))
    assert fog_selection(instance_lights(ordered), INSTANCE_HASH) == direct
    assert direct.count("nxLightColor(") == 1
    assert direct.count('!(r0.x >= asfloat(0x00800000))') == 4
    for i in range(4):
        assert direct.count(f'select(nxD{i} >= asfloat(0x00800000), nxD{i}, 0.0) * DirLightCol({i}).xyz') == 1
        assert direct.count(f'log2(abs(nxSum{i}))') == 1
        assert direct.count(f'nxPow{i}, 0.0) * DirLightCol({i}).xyz') == 1
    assert direct.count('exp2(SpeqObjCol.w * nxL') == 4
    assert direct.count('= log2(abs(nxS') == 4
    for before, after in (('DirLightVec(2).zxyw', 'DirLightVec(2).xyzw'),
                          ('dotz(r2.zxy, r1.xyz)', 'dotz(r2.zyx, r1.xyz)'),
                          ('mulz(r4.xyz, r0.xxx)', 'mulz(r4.xyz, r0.yyy)'),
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
    assert 'Shared.sc[92u + ' in directional.with_suffix('.glsl').read_text()
    host_direct = instance_vertex((OUT/'hlsl'/f'{INSTANCE_VS}.hlsl').read_text(), bits, VertexMode.DIRECTIONAL)
    assert 'RawBufferLoad<uint2>(g_PushConstants.SharedConstants + 1472u + word * 16u, 8)' in host_direct
    assert 'nxBits.y & (1u << (iInstanceId & 31u))' in host_direct
    full = OUT/'nx'/instance_name(bits, VertexMode.DIRECTIONAL_FULL)
    shadow = instance_vertex(generic, bits, VertexMode.DIRECTIONAL_FULL)
    assert shadow == full.with_suffix('.hlsl').read_text()
    assert 'out_var_TEXCOORD7' in full.with_suffix('.glsl').read_text()
    assert 'Shared.sc[92u + ' in full.with_suffix('.glsl').read_text()
    host_shadow = instance_vertex((OUT/'hlsl'/f'{INSTANCE_VS}.hlsl').read_text(), bits, VertexMode.DIRECTIONAL_FULL)
    for a, b in ((shadow, direct), (host_shadow, host_direct)):
        assert a.count('oTexCoord7.xyzw = r1.xyzw;') == 1
        decl, body = b.split('void main(')
        expected = decl + SHADOW_HELPERS + 'void main(' + project_shadow(body, True)
        assert a.replace('oTexCoord7.xyzw = r1.xyzw;', '') == expected
    def dynamic_reference(dynamic, ref, host_ref):
        with patch('shaders.fog_selection', lambda source, vs: source):
            original = instance_vertex(generic, bits, dynamic)
            host_original = instance_vertex((OUT/'hlsl'/f'{INSTANCE_VS}.hlsl').read_text(), bits, dynamic)
        assert fog_selection(original, INSTANCE_HASH) == ref
        assert fog_selection(host_original, INSTANCE_HASH) == host_ref
        return original, host_original

    dynamic_pair = dynamic_reference(VertexMode.DIRECTIONAL, direct, host_direct)
    dynamic_full = dynamic_reference(VertexMode.DIRECTIONAL_FULL, shadow, host_shadow)
    for mode, ref, host_ref in ((InstanceFog.PAIRED, *dynamic_pair), (InstanceFog.FULL, *dynamic_full)):
        fog = instance_vertex(generic, bits, mode)
        assert instance_scene(ref) == fog == (OUT/'nx'/(instance_name(bits, mode)+'.hlsl')).read_text()
        assert fog.count(' = (r0.yyy * PointLightCol(') == 4
        assert fog.count(' = nxPointDirection(') == 4
        for i in range(4):
            block = fog.split(f'PointLightPos({i}).xyz')[1].split('\n\t}', 1)[0]
            assert block.index('if (p0)') < block.index('rsqrt(') < block.index('nxPointDirection(')
        assert fog.count('rcp(r0.y)') == 4 and 'clamp(rcp(r0.y)' not in fog
        assert fog.count(' + 0.0) + PointLightAtt(') == 4
        assert instance_scene(host_ref) == instance_vertex((OUT/'hlsl'/f'{INSTANCE_VS}.hlsl').read_text(), bits, mode)
        assert 'r0.x = nxCameraSq;' in fog and 'r0.x = nxLengthSq4(r10.wzxy);' not in fog
        for bad in (ref.replace('regs[16]', 'regs[15]'), ref.replace('regs[45]', 'regs[46]'),
                    ref.replace('r0.x = nxLengthSq4(r10.wzxy);', 'r0.x = nxLengthSq4(r10.wxyz);'),
                    ref.replace('PointLightAtt(0).xy', 'PointLightAtt(0).yx'),
                    ref.replace('96 + min(INDEX, 159)', '97 + min(INDEX, 159)'),
                    ref.replace('100 + min(INDEX, 155)', '101 + min(INDEX, 155)')):
            assert bad != ref
            try:
                instance_scene(bad)
            except (ValueError, AssertionError):
                continue
            raise AssertionError("accepted changed fog or point-light arithmetic")
    if bits != INSTANCE_BITS[0]:
        for mode, ref, host_ref in ((InstanceFog.LINEAR, *dynamic_pair), (InstanceFog.LINEAR_FULL, *dynamic_full)):
            complete = instance_vertex(generic, bits, mode)
            assert complete == instance_scene(ref, True)
            assert complete.count(' = nxPointDot(') == 4
            assert complete.count('select(r0.x >= asfloat(0x00800000), r0.x, 0.0)') == 4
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
        assert 'r1.yzx = nxN;' in program and 'r5.xyz = nxP;' in program
        assert program.count('nxColor(r1.zzz, AmbientLightP2.xyz)') == 1
        assert program.count('select(abs(r5.z) < asfloat(0x00800000), 0.0, r5.z) * ViewProj(2).xyzw') == 1
        assert program.count('nxProject(r5.xxxx, ViewProj(0).xyzw)') == 1
        assert all(program.count(f'and(nxSum{i} > 0.0, nxPow{i} >= asfloat(0x00800000))') == 1 for i in range(4))
        assert program.count('(r0.www + r0.www) * r1.yzx') == 1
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
        assert main.count('nxDecodeNormal(mesh.w).xyz') == 1
        assert main.index('oPos = float4(2.0, 0.0, 0.0, 1.0);') < main.index('asfloat(mesh.xyz)')
    for row in range(1792, 1840, 16):
        assert smoke.count(f'SharedConstants + {row}u + 48u * iInstanceId, 16)') == 1
    assert 'float4 ViewProj[4] : packoffset(c29);' in variant
    assert 'uint word = (iInstanceId >> 5) & 15u;' in variant
    assert 'uint2 nxBits = sc[92u + word].xy;' in variant
    assert 'uint hidden = nxBits.x;' in variant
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
