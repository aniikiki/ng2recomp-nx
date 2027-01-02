"""Compare the exact scalar HLSL lowering with the translator's byte-index XOR."""
import re
from hashlib import sha256
from pathlib import Path
import struct
import subprocess
import tempfile
from unittest.mock import patch

from shaders import prune_projection
from shaders import UNORM_PLAIN, UNORM_STRIP_TINT, EARLY_STRIP_TINT, strip_unorm_rgb, check_strip_rgb
from shaders import quad_fade_rgb_program, quad_fade_rgb, check_fade_rgb
from shaders import FOG_TINTS, quad_fog_rgb, dksh_instructions, fold_fog_opacity, select_distortion_coordinates
from shaders import BLACK_DISTORT, black_distortion, POSITIVE_PLAIN, POSITIVE_TINT
from shaders import instance_lights, instance_transform, INSTANCE_HASH, projection_profile, project_shadow, SHADOW_HELPERS
from shaders import fog_selection, QUAD_TINT, QUAD_BATCH_TINT
from shaders import PARTICLE_KEYS, PARTICLE_VS, particle_shader, check_particle_blob, FOG_VERTICES, particle_vertex
from shaders import STRIP_NO_FOG, FADE_VERTICES, FADE_BATCH, FADE_STRIP
from shaders import PARTICLE_UNORM, PARTICLE_BATCH, QUAD_VERTICES, STRIP_VERTICES
from shaders import QUAD_COLOR, QUAD_BATCH_COLOR, STRIP_FADE
from shaders import LIT_STRIP, LIT_STRIP_VS, BOUNDED_STRIP
from shaders import PARTICLE_PROGRAMS, ALL_PARTICLE_RAMPS, COLORED_RAMPS, particle_ramp, PAIRED_FADE, PAIRED_TINT, EARLY_QUADS
from shaders import improves_game, game_cost, EARLY_EFFECTS, EARLY_PLAIN, GREATER_DISTORT, DISTORT_PS, STRIP_NO_FOG
from shaders import DETAIL_PRODUCTS, LAYERED_RGB, STRIP_SPEC, UNORM_SOURCES, unorm_source
from shaders import early_opaque, CUTOUT_DETAIL, UNORM_INPUTS, UNORM_SHADOWS, UNORM_NORMALS, UNORM_JOINTS, UNORM_INTACT, JOINT_MATERIAL, unorm_pixel, check_unorm_blob
from shaders import instance_name, InstanceFog, instance_scene, geometry_modes, paired_vertex, directional_vertex, VertexMode
from shaders import FETCH_GUARD, NX_FETCH_GUARD, NX_FETCH_SWAP, NX_SWAP, OUT, XENOS_SWAP, lower_game
from shaders import INSTANCE_VS, INSTANCE_BITS, INSTANCE_MASK, instance_vertex
from shaders import INSTANCE_PS, INSTANCE_OUTPUTS, GAME_OUTPUTS, trim_outputs, check_inputs
from shaders import check_shared_reads, check_raw_fetch, check_byte_palette
from shaders import PALETTE_ROWS, palette_rows
from shaders import LIGHT_PROGRAMS, LIGHT_MASK, THREE_LIGHT_MASK, LIGHT_OUTPUTS, lighting_name, lighting_vertex
from shaders import MESH_ACCUMULATOR, MESH_UV, group_mesh_lights, group_skin_lights
from shaders import STRIP_PIXELS, GEOMETRY_PIXELS, MATERIAL_PIXELS, MATERIAL_MASK, material_pixel, material_name, POST_VS, check_material_layout
from shaders import GEOMETRY, SKIN_DEPTH, STATIC_DEPTH, COLOR_STRIPS, LIGHT_ALTERNATES, check_geometry, geometry_name, geometry_vertex
from shaders import cached_skin_words
from shaders import SECOND_JOINT_RUN
from shaders import ROOT, lower_internal
from shaders import source_key, BOUNDED_VIEWS, bounded_view, SHARED_DETAIL
from shaders import BLOOM_PS, bloom_pixel, COMPOSITE_PS, composite_pixel, vertex_outputs
from shaders import DOWNSAMPLE_PS, downsample_pixel, POST_FILTERS
from shaders import CLUSTER_TAG, SHADOW_VERTICAL, schedule_filter
from shaders import JOINT_BUMP_READS, PAIRED_READS, schedule_joint_reads
from shaders import GREATER_NAMES, greater_pixel, alpha_source
from shaders import TONE_INPUTS, tone_shader, check_tone_blob, check_tone_bloom
from shaders import SHADOW_PIXELS, SHADOW_VARIANCE, shadow_name, shadow_pixel, check_shadow_blob
from shaders import ZERO_DETAIL_ALPHA, check_detail_alpha
from shaders import BUMP_SHADOW, JOINT_SHADOW, SHADOW_VARIANTS, check_joint_output
from shaders import scene_math, scene_pixel, SCENE_PIXELS, join_predicates, join_cuts
from shaders import DISTORT_LAYOUT, DISTORT_STREAM, distortion_pixel
from shaders import LUMINANCE_PS, REDUCE_PS, exposure_pixel
from shaders import PALETTE_PROGRAMS, palette_pixel, alpha_source
from shaders import fold_register_moves, fold_product_masks, fold_local_masks
from shaders import broadcast_masks, better_broadcast, choose_broadcast
from shaders import fold_row_masks, select_ordered
from shaders import BOUNDED_DIRECTION, point_direction_ftz, point_vector_ftz, check_fmul_ftz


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


def check_fog_opacity():
    tiny = '1.1754943508222875079687365372222e-38'
    test = f'    bvec3 _162 = lessThan(abs(in_var_COLOR1.www), vec3({tiny}));'
    product = '    precise vec3 _32 = _28.xyz * in_var_COLOR1.www;'
    mask = 'bvec3(_160.x || _162.x, _160.y || _162.y, _160.z || _162.z)'
    text = f'{test}\n{product}\n    vec3 _165 = mix(_32, vec3(0.0), {mask}) + _26.xyz;'
    expected = text.replace(test, f'    bool nxZero = abs(in_var_COLOR1.w) < {tiny};').replace(
        mask, 'bvec3(nxZero || _160.x, nxZero || _160.y, nxZero || _160.z)')
    assert fold_fog_opacity(text) == fold_fog_opacity(expected) == expected
    for old, new in (('COLOR1.www', 'COLOR1.xyz'), ('_162.y', '_162.x'), ('_160.z', '_161.z'),
                     ('precise vec3', 'vec3'), ('mix(_32,', 'mix(_31,'), ('e-38', 'e-39')):
        changed = text.replace(old, new)
        assert changed != text and fold_fog_opacity(changed) == changed
    for suffix in ('\n    bool other = _162.x;', '\n    bool nxZero = true;'):
        assert fold_fog_opacity(text + suffix) == text + suffix


check_fog_opacity()


def check_broadcast_masks():
    bound = 'float _6 = uintBitsToFloat(8388608u);\n'
    for n in (2, 3, 4):
        lanes = 'xyzw'[:n]
        declarations = (bound + f'vec{n} _7 = vec{n}(_6);\n'
                        f'bvec{n} _2 = lessThan(abs(_9.{"z"*n}), _7);\n')
        def mask(a, b):
            return f'bvec{n}(' + ', '.join(f'{a}.{c} || {b}.{c}' for c in lanes) + ')'
        src = declarations + mask('_1', '_2')
        dst = declarations + mask('_2', '_1')
        assert broadcast_masks(src) == broadcast_masks(dst) == dst
        for a, b in (('zz', 'zx'), ('8388608u', '1u'), ('_2.x', '_2.w'), ('_1.y', 'read()')):
            bad = src.replace(a, b)
            assert bad != src and broadcast_masks(bad) == bad
        t = f'vec{n}(1.1754943508222875079687365372222e-38)'
        assert broadcast_masks(src.replace(', _7);', f', {t});')) == dst.replace(', _7);', f', {t});')
    base = (24, 0, 768)
    def compare(ops, cost=base):
        old = [0x50b0, 0xd820, 0x5980, 0x1234, 0x1234, 0xe300]
        with patch('shaders.game_cost', side_effect=[base, cost]), \
             patch('shaders.dksh_instructions', side_effect=[[x << 48 for x in seq] for seq in (old, ops)]):
            return better_broadcast(b'old', b'new')
    good = [0xd820, 0x5980, 0x1234, 0xe300]
    assert compare(good)
    assert not compare(good, (25, 0, 768))
    assert not compare(good, (24, 32, 768))
    assert not compare(good, (24, 0, 1024))
    assert not compare([0x1234] + good)
    assert not compare([0xd82c] + good[1:])
    assert not compare([0xd820, 0x1234, 0xe300])


check_broadcast_masks()


def check_mask_family():
    # A rejected alpha program must leave the other emitted files alone.
    with tempfile.TemporaryDirectory() as temp:
        main = Path(temp) / 'main.glsl'
        alpha = main.with_suffix('.alpha.glsl')
        outputs = [main, main.with_suffix('.dksh'), alpha, alpha.with_suffix('.dksh')]
        for path in outputs:
            path.write_bytes(b'original')
        def fake_uam(*args):
            Path(args[-2]).write_bytes(b'compiled')
        with patch('shaders.run', fake_uam), patch('shaders.broadcast_masks', return_value='new'), \
             patch('shaders.alpha_source', return_value='alpha'), \
             patch('shaders.better_broadcast', side_effect=[True, False, True, True]):
            assert choose_broadcast('frag', 'original', main, [(alpha, False)]) == 'original'
            assert all(path.read_bytes() == b'original' for path in outputs)
            assert choose_broadcast('frag', 'original', main, [(alpha, False)]) == 'new'
            assert [path.read_bytes() for path in outputs] == [b'new', b'compiled', b'alpha', b'compiled']


check_mask_family()


def check_point_distances():
    # Check both coordinates of the attenuation product at every use.
    # The bounded simplification depends on the second being the root
    # of the first, and the constant term following immediately.
    checked = set()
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
        checked.add(path.stem)
    assert len(checked) == 27
    assert {name for name in checked if name.startswith('particle_')} == {
        'particle_' + prefix + BOUNDED_STRIP for prefix in ('', 'ramp_', 'colored_')}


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
        check_fmul_ftz(path.with_suffix('.dksh').read_bytes(), path.name)
    assert programs == 145, programs
    assert vectors == 93, vectors


check_point_ftz()


def check_specular_code():
    # Each mock group starts with a scheduling word. One valid FMUL
    # must not hide another multiply with the wrong mode or a fusion.
    header = struct.pack('<12I', 0, 0, 48, 112, 24, 1, 0, 0, 0, 0, 0, 0)
    def check(op):
        code = struct.pack('<4Q', 0, 0x5c68100000000000, op << 40, 0)
        check_fmul_ftz(header + bytes(80) + code, 'test', separate=True)
    for op in (0x5c6810, 0x4c6810, 0x386810, 0x1e2000):
        check(op)
    for op in (0x5c6800, 0x4c6820, 0x386830, 0x1e0000, 0x598000, 0x518000, 0x328000, 0x0c0000):
        try:
            check(op)
        except AssertionError:
            continue
        raise AssertionError(hex(op))


check_specular_code()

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
        assert 'precise vec4 _27 = fma(_143, Registers.regs[15].yyyy, vec4(uintBitsToFloat(Shared.sc[42].x)))' in glsl
        assert 'precise vec4 _158 = _27 + vec4(_138.xyz, _85.w);' in glsl
        blob = path.with_suffix('.dksh').read_bytes()
        _, _, control, _, offset, _ = struct.unpack_from('<6I', blob)
        _, entry = struct.unpack_from('<2I', blob, offset)
        start = control + entry + 0x50
        ops = [(start + i * 8, op) for i, (op,) in enumerate(struct.iter_unpack('<Q', blob[start:])) if i % 4]
        zero, = [j for j, (_, op) in enumerate(ops) if op == 0x4c9807900a870000]
        for j, (pos, op) in enumerate(ops[zero:zero+9]):
            for bit in ((0, 20, 34) if not j else (20, 34, 39, 53) if j < 5 else (8, 44, 53)):
                altered = bytearray(blob)
                altered[pos + bit // 8] ^= 1 << (bit % 8)
                try:
                    check_tone_bloom(altered)
                except AssertionError:
                    pass
                else:
                    raise AssertionError((j, bit))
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

def check_strip_unorm(tinted):
    path = OUT/'nx'/('particle_' + (UNORM_STRIP_TINT if tinted else UNORM_PLAIN))
    base = EARLY_STRIP_TINT if tinted else EARLY_PLAIN
    source = (OUT/'nx'/('particle_' + base + '.glsl')).read_text()
    text = path.with_suffix('.glsl').read_text()
    assert strip_unorm_rgb(source, tinted=tinted) == text
    assert text.split('discard;')[0] == source.split('discard;')[0]
    if tinted:
        fog = '    precise vec3 _16 = (-_80) + in_var_COLOR1.xyz;'
        assert text.split(fog)[1] == source.split(fog)[1]
    try:
        strip_unorm_rgb(source.replace('abs(in_var_COLOR0.xyz)', 'abs(in_var_COLOR0.yxz)'), tinted=tinted)
    except AssertionError:
        pass
    else:
        raise AssertionError('accepted a different color interpolation')
    blob = path.with_suffix('.dksh').read_bytes()
    check_strip_rgb(blob, tinted=tinted)
    # Require the real +0 word, nearest rounding and FTZ on every RGB
    # lane. A changed buffer, offset, rounding mode or sign is unsafe.
    _, _, control, _, offset, _ = struct.unpack_from('<6I', blob)
    _, entry = struct.unpack_from('<2I', blob, offset)
    first = control + entry + 0x50
    words = [first + i * 8 for i, (op,) in enumerate(struct.iter_unpack('<Q', blob[first:]))
             if i % 4 and op >> 48 == 0x51a0]
    assert len(words) == 3
    for pos in words:
        for bit in (20, 34, 49, 51, 53):
            altered = bytearray(blob)
            altered[pos + bit // 8] ^= 1 << (bit % 8)
            try:
                check_strip_rgb(altered, tinted=tinted)
            except AssertionError:
                continue
            raise AssertionError('accepted a changed GM107 strip multiply-add')


check_strip_unorm(False)
check_strip_unorm(True)


def check_quad_unorm(name):
    path = OUT/'nx'/('particle_' + name)
    text = path.with_suffix('.glsl').read_text()
    pair = re.search(r'precise vec3 (_\d+) = fma\((\S+), (\S+), vec3\(uintBitsToFloat\(Shared.sc\[42\].x\)\)\);',
                     text)
    assert pair
    output, sample, rgb = pair.groups()
    old = text.replace(pair[0], f'precise vec3 _999 = {sample} * {rgb};\n    vec3 {output} = abs(_999);')
    assert quad_fade_rgb(old, name) == text
    for invalid in [old.replace(rgb, rgb[:-3] + 'yxz'), old.replace(sample, sample[:-3] + 'zxy'),
                    old.replace('abs(_999)', 'abs(-_999)')]:
        try:
            quad_fade_rgb(invalid, name)
        except AssertionError:
            pass
        else:
            raise AssertionError(name)
    blob = path.with_suffix('.dksh').read_bytes()
    check_fade_rgb(blob, name)
    _, _, control, _, offset, _ = struct.unpack_from('<6I', blob)
    _, entry = struct.unpack_from('<2I', blob, offset)
    first = control + entry + 0x50
    for i, (op,) in enumerate(struct.iter_unpack('<Q', blob[first:])):
        if not i % 4 or (op >> 48 not in (0x49a0, 0x51a0) and op != 0x4c9807900a870004):
            continue
        for bit in (20, 34, 49, 51, 53):
            altered = bytearray(blob)
            altered[first + i * 8 + bit // 8] ^= 1 << (bit % 8)
            try:
                check_fade_rgb(altered, name)
            except AssertionError:
                pass
            else:
                raise AssertionError((name, i, bit))


quad_fades = [key for key in PARTICLE_PROGRAMS if quad_fade_rgb_program(key)]
assert len(quad_fades) == 5 and PAIRED_FADE in quad_fades and PAIRED_TINT not in quad_fades
for key in quad_fades:
    check_quad_unorm(key)


def check_pixel_cost(name, baseline):
    code = (OUT/'nx'/(name + '.dksh')).read_bytes()
    cost = game_cost(code)
    ops = [op >> 48 for op in dksh_instructions(code) if op >> 48 != 0x50b0]
    count = ops.index(0xe300) + 1
    assert all(x <= y for x, y in zip(cost, baseline[:3])), (name, cost, baseline)
    assert count < baseline[3], (name, count, baseline)


def check_particle_cost(name, baseline):
    check_pixel_cost('particle_' + name, baseline)


for name, baseline in (
        ('7f43728b7abae8fc_ps', (39, 0, 4864, 435)),
        ('7f43728b7abae8fc_ps.alpha', (39, 0, 5376, 483)),
        ('material_3a55802bc9c3d94f_ps', (16, 0, 1536, 122)),
        ('material_3a55802bc9c3d94f_ps.alpha', (16, 0, 2048, 170)),
        ('intact_shadow_7f43728b7abae8fc_ps', (27, 0, 3328, 285)),
        ('shadow_c977b75fe38d1382_ps', (24, 0, 3840, 328)),
        ('unorm_7f43728b7abae8fc_intact_ps', (23, 0, 2816, 232))):
    text = (OUT/'nx'/(name + '.glsl')).read_text()
    assert text.count('bool nxZero = abs(in_var_COLOR1.w) < ') == 1
    assert fold_fog_opacity(text) == text
    check_pixel_cost(name, baseline)


for name, parent in FOG_TINTS.items():
    original = (OUT/'nx'/('particle_' + parent + '.glsl')).read_text()
    path = OUT/'nx'/('particle_' + name)
    text = path.with_suffix('.glsl').read_text()
    assert text == quad_fog_rgb(original, name)
    assert text.rsplit('discard;', 1)[0] == original.rsplit('discard;', 1)[0]
    assert text.split('out_var_SV_Target0 = ')[1] == original.split('out_var_SV_Target0 = ')[1]
    check_particle_blob(name, path.with_suffix('.blob').read_bytes())
    old = (OUT/'nx'/('particle_' + parent + '.dksh')).read_bytes()
    old_ops = [op >> 48 for op in dksh_instructions(old) if op >> 48 != 0x50b0]
    check_particle_cost(name, (*game_cost(old), old_ops.index(0xe300) + 1))
    for before, after in (('in_var_COLOR1.www', 'in_var_COLOR1.xxx'), (' < 1.175', ' <= 1.175')):
        assert before in original
        try:
            quad_fog_rgb(original.replace(before, after), name)
        except AssertionError:
            continue
        raise AssertionError((name, before))

for name, count in ((EARLY_STRIP_TINT, 47), (UNORM_STRIP_TINT, 44), (POSITIVE_TINT, 38)):
    text = (OUT/'nx'/('particle_' + name + '.glsl')).read_text()
    assert 'bool nxZero = abs(in_var_COLOR1.w) < 1.1754943508222875079687365372222e-38;' in text
    assert 'bvec3(nxZero || _85.x, nxZero || _85.y, nxZero || _85.z)' in text
    check_particle_cost(name, (11, 0, 768, count))

greater = (OUT/'nx'/('particle_' + GREATER_DISTORT + '.glsl')).read_text()
black = (OUT/'nx'/('particle_' + BLACK_DISTORT + '.glsl')).read_text()
check_particle_cost(GREATER_DISTORT, (13, 0, 1024, 73))
check_particle_cost(BLACK_DISTORT, (10, 0, 768, 58))
original, edits = re.subn(r'_119\.([xy]) = mix\((_\d+), 0\.0, (any\(bvec2\([^\n]+\)\))\);',
                          r'_119.\1 = \3 ? 0.0 : \2;', greater)
assert edits == 2 and select_distortion_coordinates(original) == greater
assert greater.index('texture(') < greater.index('_119.x = mix(') < greater.index('_119.y = mix(')
assert greater.index('_119.y = mix(') < greater.index('vec4 _137 = texture(') < greater.index('discard;')
assert black == black_distortion(greater)
assert black.split('vec3 _154 = ')[0] == greater.split('vec3 _154 = ')[0]
assert black.split(' + _137.xyz;')[1] == greater.split(' + _137.xyz;')[1]
for old, new in (('vec4 _93 = _78;', 'vec4 _93 = _78.wwww;'),
                 ('_148.x || _150.x', '_148.y || _150.x'),
                 ('_92 > uintBitsToFloat', '_92 < uintBitsToFloat'),
                 ('nxTexture0nxSampler0', 'nxTexture1nxSampler1')):
    try:
        black_distortion(greater.replace(old, new))
    except AssertionError:
        pass
    else:
        raise AssertionError(old)
for name in [*EARLY_EFFECTS, EARLY_PLAIN, UNORM_PLAIN, UNORM_STRIP_TINT, BLACK_DISTORT, POSITIVE_PLAIN, POSITIVE_TINT]:
    check_particle_blob(name, (OUT/'nx'/('particle_' + name + '.blob')).read_bytes())
    assert game_cost((OUT/'nx'/('particle_' + name + '.dksh')).read_bytes())[0] > 0
for fast, old in ((BLACK_DISTORT, GREATER_DISTORT), (GREATER_DISTORT, 'early_' + DISTORT_PS), (EARLY_PLAIN, STRIP_NO_FOG[1]),
                  (UNORM_PLAIN, EARLY_PLAIN), (UNORM_STRIP_TINT, EARLY_STRIP_TINT),
                  (POSITIVE_PLAIN, UNORM_PLAIN), (POSITIVE_TINT, UNORM_STRIP_TINT)):
    def particle_cost(name):
        return game_cost((OUT/'nx'/('particle_' + name + '.dksh')).read_bytes())
    costs = particle_cost(fast), particle_cost(old)
    assert all(x <= y for x, y in zip(*costs)), (fast, costs)
    print(f'Particle {fast} registers, scratch and code {costs[1]} -> {costs[0]}')
baseline_cost = [(32, 0, 4096), (32, 0, 4096)]
assert improves_game([(31, 0, 4096), (32, 0, 4096)], baseline_cost)
assert not improves_game([(31, 0, 4096), (33, 0, 4096)], baseline_cost)
assert not improves_game([(31, 0, 4096), (32, 256, 4096)], baseline_cost)
assert not improves_game([(31, 0, 8192), (32, 0, 4096)], baseline_cost)
assert not improves_game([(31, 0, 4096)], baseline_cost)
assert not improves_game(baseline_cost, baseline_cost)
assert len(set(GREATER_NAMES)) == 5 and not set(GREATER_NAMES).intersection(SCENE_PIXELS)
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
    elif name == '91c2a24292abb82d_ps':
        alpha = '\toC0.w = mulz(r0.w, r1.w);\n'
        assert prefix.endswith(alpha) and color == '\toC0.xyz = mulz(r0.xyz, r1.xyz);\n'
        prefix = prefix[:-len(alpha)] + '\toC0.xyzw = mulz(r0.xyzw, r1.xyzw);\n'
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
                src.replace('oC0.w = mulz(', 'oC0.w = oC0.x + mulz(').replace(
                    'oC0.xyzw = mulz(r0.xyzw, r1.xyzw);', 'oC0.xyzw = mulz(r0.xyzw, r1.wxyz);')):
        try:
            greater_pixel(bad)
        except AssertionError:
            continue
        raise AssertionError('unsupported alpha comparison accepted')
print('Five blend shaders keep the dynamic threshold, general alpha test and disabled path')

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
    opaque = name.startswith('intact_shadow_') or (name.startswith('unorm_') and 'intact' in name)
    assert ('discard;' in text[text.rindex('texture('):]) != opaque
    assert ('layout(early_fragment_tests) in;' in text) == opaque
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

def check_distortion_edge():
    def f32(x):
        try:
            return struct.unpack('<f', struct.pack('<f', x))[0]
        except OverflowError:
            return float('-inf') if x < 0 else float('inf')

    def edge(x):
        return f32(1.0 - f32(f32(x * x) * x))

    tiny = 2.0**-126
    # Sign, subnormal boundaries, unit edge, square and cube overflow,
    # infinity, signaling and quiet NaNs, plus the adjacent bit patterns.
    values = [struct.unpack('<f', struct.pack('<I', sign | (bits + delta)))[0]
              for sign in (0, 0x80000000)
              for bits in (1, 0x00800000, 0x3f000000, 0x3f800000, 0x54800000,
                           0x55000000, 0x5f800000, 0x7f800000, 0x7fc00000)
              for delta in (-1, 0, 1)]
    for x in values:
        old = edge(min(1.0, abs(x)))
        magnitude, = struct.unpack('<I', struct.pack('<f', abs(x)))
        new = edge(abs(x))
        for factor in values:
            for (a, b), (left, right) in (((factor, old), (factor, new)),
                                         ((old, factor), (new, factor))):
                reference = 0.0 if abs(a) < tiny or abs(b) < tiny else f32(a * b)
                result = 0.0 if magnitude >= 0x3f800000 or abs(factor) < tiny else f32(left * right)
                assert struct.pack('<f', reference) == struct.pack('<f', result), (x, factor)


check_distortion_edge()

base = (OUT/'hlsl'/(DISTORT_PS+'.hlsl')).read_text()
path = OUT/'nx'/DISTORT_PS
optimized = distortion_pixel(base)
assert lower_game(optimized, 'ps') == distortion_pixel(lower_game(base, 'ps')) == path.with_suffix('.hlsl').read_text()
assert 'ps = nxWave;' in optimized and 'r0.z = mulz(r0.x, r3.w);' in optimized
for program, predicate in [('early_' + DISTORT_PS, 'alphaTestPasses(r3.w)'),
                           (GREATER_DISTORT, '(r3.w > g_AlphaThreshold)')]:
    changed = particle_shader(base, program).split('void main(')[1]
    reference = optimized.split('void main(')[1]
    check = 'if (!' + predicate + ') discard;'
    assert changed.count(check) == 1
    assert changed.rindex('tfetch2D(') < changed.index(check) < changed.index('r3.xyz = mulz(r3.xyz, r2.xyz)')
    # Apart from the alpha branch, every original instruction is retained.
    original_test = reference.index('[branch] if (g_SpecConstants() & SPEC_CONSTANT_ALPHA_TEST)')
    end_test = reference.index('}', original_test) + 1
    assert changed.replace(check, '').split() == (reference[:original_test] + reference[end_test:]).split()
# An ordered float comparison of the unclamped edge is unsafe here.
# UAM can contract !(edge >= tiny) to an ordered less-than comparison.
for program in (DISTORT_PS, DISTORT_PS + '.alpha', 'particle_early_' + DISTORT_PS,
                'particle_masked_' + DISTORT_PS, 'particle_' + GREATER_DISTORT):
    text = (OUT/'nx'/(program+'.glsl')).read_text()
    edge, = re.findall(r'uvec2 (_\d+) = floatBitsToUint\(_\d+\);', text)
    for axis in 'xy':
        assert text.count(f'{edge}.{axis} >= 1065353216u') == 1
    assert text.count('sin(') == 1
for pattern in (r'tfetch2D\([^\n]+', r'if \(!alphaTestPasses[^\n]+', r'memExport\([^\n]+'):
    assert re.findall(pattern, base) == re.findall(pattern, optimized)
for suffix in ('.glsl', '.alpha.glsl'):
    glsl = path.with_suffix(suffix).read_text()
    assert glsl.count('texture(') == 2 and glsl.count('sin(') == 1
    check_inputs(glsl, DISTORT_PS)
print('Screen distortion retains both texture reads, phase, edge falloff and alpha test')

for name in (LUMINANCE_PS, REDUCE_PS):
    base = (OUT/'hlsl'/(name+'.hlsl')).read_text()
    path = OUT/'nx'/name
    optimized = exposure_pixel(base, name)
    assert lower_game(optimized, 'ps') == exposure_pixel(lower_game(base, 'ps'), name)
    assert lower_game(optimized, 'ps') == path.with_suffix('.hlsl').read_text()
    for pattern in (r'tfetch2D\([^\n]+', r'if \(!alphaTestPasses[^\n]+', r'memExport\([^\n]+',
                    r'for \(aL[^\n]+', r'g_avSampleOffsets\([^\n]+', r'log2\(abs\([^\n]+'):
        assert re.findall(pattern, base) == re.findall(pattern, optimized)
    if name == LUMINANCE_PS:
        assert optimized.count('precise float nxLum') == optimized.count(' + c255.w)') == 9
    for suffix in ('.glsl', '.alpha.glsl'):
        glsl = path.with_suffix(suffix).read_text()
        assert glsl.count('texture(') == (9 if name == LUMINANCE_PS else 3)
        for i in range(3):
            assert f'out_var_SV_Target{i} =' in glsl
        check_inputs(glsl, name)
print('TU3 luminance and reduction retain all three outputs, original taps and adaptation inputs')


def check_palette_index():
    def f32(value):
        return struct.unpack('<f', struct.pack('<f', value))[0]

    def mulz(a, b):
        return 0.0 if abs(a) < 2**-126 or abs(b) < 2**-126 else f32(a*b)

    # Include both signs of zero, the normal boundary, exact cancellation
    # near the bias and the complete 8-bit index range.
    indices = [f32(i/255) for i in range(256)]
    for sign in (-1, 1):
        for x in (0., 2**-149, 2**-126 - 2**-149, 2**-126, 1/510, 1., float('inf')):
            indices.append(f32(sign*x))
    for index in indices:
        ftz = index*0.0 if abs(index) < 2**-126 else index
        a = mulz(1/256, f32(mulz(index, 255.) + 0.5))
        b = f32(f32(f32(ftz*255.) + 0.5)/256)
        c = f32(mulz(index, 255/256) + 1/512)
        d = f32(f32(ftz*(255/256)) + 1/512)
        assert struct.pack('<ff', a, c) == struct.pack('<ff', b, d)


check_palette_index()
for name, (_, taps, products) in PALETTE_PROGRAMS.items():
    base = lower_game((OUT/'hlsl'/f'{name}.hlsl').read_text(), 'ps')
    path = OUT/'nx'/name
    optimized = palette_pixel(base, name)
    assert optimized == path.with_suffix('.hlsl').read_text()
    for pattern in (r'tfetch[12]D\([^\n]+', r'if \(!alphaTestPasses[^\n]+', r'floor\([^\n]+'):
        assert re.findall(pattern, base) == re.findall(pattern, optimized)
    for variant in ('', '.alpha'):
        text = path.with_suffix(variant+'.glsl').read_text()
        assert text.count('texture(') == taps
        assert 'discard;' in text
        if variant:
            assert text == alpha_source(path.with_suffix('.glsl').read_text())
        binary = path.with_suffix(variant+'.dksh').read_bytes()
        assert check_fmul_ftz(binary, name, separate=True) == products
print('Palette index arithmetic preserves the sample positions, colour reads and alpha tests')

def restore_normal_dots(body, detail):
    # Undo only the exact lowered instructions. This comparison checks
    # both multiplication order and left-to-right dot accumulation.
    pairs = [('r5.w', '-r4', 'r5'), ('r0.z', 'r5', 'r3'), ('r0.w', 'r5', 'r2')] if detail else [
        ('r1.w', 'r4', 'r1')]
    unit = 'r5' if detail else 'r1'
    for i, (dst, a, b) in enumerate(pairs):
        v = f'nxBumpDot{i}'
        code = (f'precise float3 {v} = select(abs({unit}.zxy) < asfloat(0x00800000), '
                f'(float3)0.0, {a}.zxy * {b}.zxy);\n\t'
                f'{dst} = ({v}.x + {v}.y) + {v}.z;')
        assert body.count(code) == 1
        body = body.replace(code, f'{dst} = dotz({a}.zxy, {b}.zxy);')
    assert 'nxBumpDot' not in body
    return body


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
    lowered = path.with_suffix('.hlsl').read_text()
    if ps in BUMP_SHADOW:
        lowered = restore_normal_dots(lowered, ps == 0x5e3a666b748e4ab2)
    assert mask & 3 == 3 and lower_game(fast, 'ps') == lowered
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
    lowered = path.with_suffix('.hlsl').read_text()
    if ps in BUMP_SHADOW:
        lowered = restore_normal_dots(lowered, ps == 0x5e3a666b748e4ab2)
    assert lower_game(fast, 'ps') == lowered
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
    assert fast == early_opaque(expected)
    # The active cut version must still be rejected by the early path.
    try:
        early_opaque(shadow_pixel(src, ps))
    except AssertionError:
        pass
    else:
        raise AssertionError('early depth admitted an active severance discard')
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
        for old, new in [(')).yx * exp2(float(0))', ')).xy * exp2(float(0))'),
                         ('packed0.w >> 24u', 'packed0.w >> 16u'),
                         ('0x3DCCCCCD', '0x7F800000'), ('oTexCoord6.xy =', 'oTexCoord6.yx =')]:
            try:
                check_joint_output(vs_src.replace(old, new), profile)
            except AssertionError:
                continue
            raise AssertionError(f'accepted changed joint output in {vs:x}')
print(f'{len(JOINT_SHADOW)} skinned shadow pairs retain all taps with an empty joint mask')

def check_empty_shadows():
    # A change to the filters, slot, moment equality test or final select
    # invalidates the exact-clear proof in PictureWrite and MaterialPixel.
    for name, signature in {
        '1a99b35e6c14aab7_ps': 'f2b81ad940f1f1d0',
        '1b603bc72ee58a7c_ps': '228eb880c4661887',
        '855d739ccff31104_ps': '3d1cc937052130e0',
        'f7bec68d4b861b81_ps': '47e946dea6167420',
    }.items():
        text = (OUT/'hlsl'/f'{name}.hlsl').read_text()
        body = text.split('void main(')[1]
        assert sha256(body.encode()).hexdigest()[:16] == signature, name
        if name[0] != '1':
            assert 'ShadowMapSamp_Texture2DDescriptorIndex : packoffset(c3.z)' in text
            assert body.count('tfetch2D(ShadowMapSamp_') == 1
            assert body.count('g_Booleans(4) & 1u') == 1


check_empty_shadows()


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
        '9fca50359d3f1717_ps': '8f8ed2a97c0a096b',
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

assert len(MATERIAL_PIXELS) == len({material_name(p) for p in MATERIAL_PIXELS}) == 22
assert len({p for v, p, r in MATERIAL_PIXELS}) == 19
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
    if vs == POST_VS or register in ('focus', 'focus_mirror'):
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
        large = register.endswith('_1024')
        register = register.removesuffix('_1024')
        if register in ("horizontal", "vertical"):
            side = 1024 if large else 512
            assert f"offset * (1.0 / {side}.0)" in optimized
            if large:
                original512 = material_pixel(original, (vs, ps, register))
                assert optimized == original512.replace('1.0 / 512.0', '1.0 / 1024.0')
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
        if register in ('focus', 'focus_mirror'):
            if register == 'focus_mirror':
                assert optimized.count('nxMirror = oC0;') == 1
                regular = material_pixel(original, (vs, ps, 'focus'))
                plain = optimized.replace(', out float4 nxMirror : SV_Target1', '')
                assert plain.split('precise float nxWeight')[0] == regular.split('precise float nxWeight')[0]
                assert 'nxAmount < nxLimit' in plain and 'nxSpan > 0.0, nxDelta * nxWeight.xxxx' in plain
                assert 'mulz(r2.xyzw + -r1.xyzw, nxWeight.xxxx)' in regular
                assert 'precise float nxEye = DOFParam4.x * nxInv;' in regular
                try:
                    check_material_layout(program, text.replace('out_var_SV_Target1 = ', 'bad = '), generic)
                except AssertionError:
                    pass
                else:
                    raise AssertionError('accepted a missing second color export')
            assert optimized.count('nxSpan * nxLimit') == 1
            assert text.count('texture(') == 3
            for suffix in ('.dksh', '.alpha.dksh'):
                before = game_cost((OUT/'nx'/name).with_suffix(suffix).read_bytes())
                after = game_cost(path.with_suffix(suffix).read_bytes())
                assert improves_game([after], [before]), (after, before)
            for old, new in [('DOFParam4.wz', 'DOFParam4.zw'), ('Constants + 480', 'Constants + 448')]:
                assert old in base
                try:
                    material_pixel(base.replace(old, new), program)
                except AssertionError:
                    pass
                else:
                    raise AssertionError('accepted changed focus constants')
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
print("15 materials and 6 post programs verified with both alpha variants")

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
        if vs in (0xc0a01b9997dac5c8, 0xd03a50e8a124940e):
            with patch('shaders.group_skin_lights', lambda body, vs: body):
                separate = directional_vertex(original, vs)
            assert group_skin_lights(separate, vs) == optimized
            reset = vs == 0xc0a01b9997dac5c8
            assert optimized.count('if (p0)') == separate.count('if (p0)') - (2 if reset else 4)
            if reset:
                assert optimized.count('p0 = r0.w != 0.0;') == 2
            assert optimized.count('ps = abs(r0.w) >= 0.0;') == 3
            gate = '\tp0 = r2.w != 0.0;'
            start = separate.index('\tif (((256u) != 0) == true)')
            prefix, tail = separate[:start], separate[start:]
            for bad in (
                tail.replace('256u', '0u', 1),
                tail.replace(gate, '\tr2.yzw = 0.0;\n' + gate, 1),
                tail.replace(gate, '\tp0 = r2.y != 0.0;', 1),
                tail.replace('\tif (p0)\n\t{\n', '\tif (p0)\n\t{\n\t\tr9.x = ps;\n', 1),
                tail.replace('ps = log2(abs(nxBase));', 'ps = log2(abs(ps));'),
            ):
                assert bad != tail
                try:
                    group_skin_lights(prefix + bad, vs)
                except AssertionError:
                    continue
                raise AssertionError('merged directional lights with a different condition or live scalar')
        if vs != INSTANCE_HASH:
            with patch('shaders.positive_lighting', lambda body, vs: body), \
                 patch('shaders.group_skin_lights', lambda body, vs: body), \
                 patch('shaders.mesh_specular', lambda body, vs: body), \
                 patch('shaders.skinned_point_products', lambda body, *args: body), \
                 patch('shaders.mesh_normal_products', lambda body, *args: body):
                prefix, before = directional_vertex(original, vs).split('void main(')
            after = positive_lighting(before, vs)
            spec = after if vs in DIFFUSE_ONLY else mesh_specular(after, vs)
            final = mesh_normal_products(spec, vs, hemi, False) if vs in MESH_POINTS else spec
            if vs in POINT_DIRECTIONS:
                final = skinned_point_products(spec, vs, False)
            assert prefix + 'void main(' + group_skin_lights(final, vs) == optimized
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
    if name == STRIP_SPEC:
        raw = (OUT/'hlsl'/(UNORM_SOURCES[name] + '.hlsl')).read_text()
        for src in (raw, lower_game(raw, 'ps')):
            code = unorm_pixel(src, name)
            main = code.split('void main(')[1]
            assert re.findall(r'tfetch2D\([^\n]+', src) == re.findall(r'tfetch2D\([^\n]+', code)
            assert 'g_Booleans(4)' not in main and 'discard;' not in main
            assert 'r5.w + mulz(r5.w, 1.0)' in main and 'r5.w = dotz(-r4.zxy, r5.zxy);' in main
            assert 'dotz(r5.zxy, r3.zxy)' in main and 'dotz(r5.zxy, r2.zxy)' in main
            assert ('r8.xzw = r8.xzw * r0.zyx;' in main) == ('cbuffer Registers {' in src)
            for old in ('#define NormalSampler_Texture2DDescriptorIndex ',
                        '#define TextureSampler2_SamplerDescriptorIndex ',
                        'g_Booleans(4) & 512u', 'dotz(r5.zxyw, r10.xyzw)', 'clip(any(c255.x > r2.w)'):
                assert old in src
                try:
                    unorm_pixel(src.replace(old, 'unexpected'), name)
                except AssertionError:
                    continue
                raise AssertionError(f'changed strip input accepted {old}')
        continue
    if name in DETAIL_PRODUCTS or name in LAYERED_RGB:
        raw = (OUT/'hlsl'/(SHARED_DETAIL.get(name, name) + '.hlsl')).read_text()
        assert unorm_pixel(raw, name) == unorm_source(raw, name)
        src = lower_game(raw, 'ps')
        for idx, slot in enumerate(('TextureSampler', 'TextureSampler2')):
            for kind in ('Texture2D', 'Sampler'):
                binding = f'#define {slot}_{kind}DescriptorIndex nx{kind.removesuffix("2D")}{idx}'
                assert binding in src
                try:
                    unorm_pixel(src.replace(binding, binding[:-1] + '3'), name)
                except (AssertionError, ValueError):
                    continue
                raise AssertionError('accepted a different UNORM product binding')
        reference = unorm_source(src, name)
        fast = unorm_pixel(src, name)
        assert reference != fast
        if name in LAYERED_RGB:
            assert 'nxDark = or(' not in fast
            count = 2 if name.startswith('855d') else 1
            if name.startswith('6a0b'):
                assert 'nxDark' not in fast
                assert 'or(abs(r5.xzw) < asfloat(0x00800000), abs(r3.xyz) < asfloat(0x00800000))' in fast
            else:
                product = 'r5.yzw' if count == 2 else 'r1.xyz'
                assert fast.count(f'bool3 nxDark = abs({product}) < asfloat(0x00800000);') == count
                assert fast.count('or(nxDark, abs(') == count
            assert re.findall(r'clip\([^\n]+', fast) == re.findall(r'clip\([^\n]+', reference)
        else:
            for x in 'xyz':
                token = f'abs(nxMix{x})' if name in (UNORM_INPUTS[1], CUTOUT_DETAIL) else f'abs(nxRaw.{x})'
                assert token + ' < asfloat(0x00800000)' in fast
        assert re.findall(r'tfetch2D\([^\n]+', fast) == re.findall(r'tfetch2D\([^\n]+', reference)
    if name in SHARED_DETAIL:
        base = (OUT/'hlsl'/(SHARED_DETAIL[name]+'.hlsl')).read_text()
        for src in (base, lower_game(base, 'ps')):
            result = unorm_pixel(src, name).split('void main(')[1]
            assert result.count('tfetch2D(TextureSampler3_') == int(name.startswith('uv_'))
            assert result.count('tfetch2D(TextureSampler_') == 1
            assert result.count('tfetch2D(TextureSampler2_') == 1
            if name.endswith('_material_ps'):
                size = 3 if 'cbuffer Registers {' in src else 4
                assert result.count(f'any(bool{size}(') == 3
                assert 'precise float3 nxRaw = r1.xyz * r7.xyz;' in result
                assert 'precise float3 nxLit = nxRaw * r4.xyz;' in result
                for x in 'xyz':
                    assert f'abs(nxLit.{x}) < asfloat(0x00800000)' in result
                for token in ('TextureSampler2_SamplerDescriptorIndex', 'TextureSampler2_Texture2DDescriptorIndex'):
                    try:
                        unorm_pixel(src.replace('#define ' + token + ' ', '#define Other '), name)
                    except (ValueError, AssertionError):
                        continue
                    raise AssertionError('changed detail slot accepted')
            for changed in (src.replace('#define TextureSampler3_SamplerDescriptorIndex ', '#define Other '),
                            src.replace('TextureSampler3_SamplerDescriptorIndex, r1.xy,',
                                        'TextureSampler3_SamplerDescriptorIndex, r1.yx,')):
                try:
                    unorm_pixel(changed, name)
                except (AssertionError, ValueError):
                    continue
                raise AssertionError('changed shared texture coordinates or sampler accepted')
        continue
    if name == CUTOUT_DETAIL:
        raw = (OUT/'hlsl'/(name+'.hlsl')).read_text()
        for src in (raw, lower_game(raw, 'ps')):
            result = unorm_pixel(src, name)
            assert re.findall(r'tfetch2D\([^\n]+', result) == re.findall(r'tfetch2D\([^\n]+', src)
            assert 'ps = -AlphaRef.x - -r1.w;' in result and 'if (c255.x > r4.x) discard;' in result
            assert 'oC0.w = mulz(r1.w, r2.w);' in result
            assert 'oC0.xyz = mulz(r0.xyz, r3.www) + r2.xyz;' in result
            for x in 'xyz':
                assert f'precise float nxMix{x} = r1.{x} * r0.{x};' in result
                assert f'precise float nxLit{x} = nxMix{x} * r2.{x};' in result
            for change in ('#define TextureSampler2_SamplerDescriptorIndex ', 'c255.x > r4.x',
                           'ps = -AlphaRef.x - -r1.w;', 'TextureSampler2_SamplerDescriptorIndex, r0.zw,'):
                assert change in src
                try:
                    unorm_pixel(src.replace(change, 'changed'), name)
                except (AssertionError, ValueError):
                    continue
                raise AssertionError(f'changed cutout input accepted {change}')
        continue
    if name == UNORM_INPUTS[1]:
        src = lower_game((OUT/'hlsl'/(name + '.hlsl')).read_text(), 'ps')
        body = unorm_pixel(src, name)
        assert re.findall(r'tfetch2D\([^\n]+', body) == re.findall(r'tfetch2D\([^\n]+', src)
        assert 'oC0.w = mulz(r0.w, r2.w);' in body
        assert 'oC0.xyz = mulz(r0.xyz, r3.www) + r2.xyz;' in body
        for x in 'xyz':
            assert f'precise float nxMix{x} = r0.{x} * r1.{x};' in body
            assert f'precise float nxLit{x} = nxMix{x} * r2.{x};' in body
            assert (f'r2.{x} = select(any(bool2('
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
    if name == 'ea0d6bca49ac35f4_ps':
        host = (OUT/'hlsl'/(name + '.hlsl')).read_text()
        unorm_pixel(host, name)
        for offset in (4, 516):
            try:
                unorm_pixel(host.replace(f'SharedConstants + {offset})', f'SharedConstants + {offset+4})'), name)
            except AssertionError:
                continue
            raise AssertionError('accepted changed host detail input')
        src = lower_game(host, 'ps')
        body = unorm_pixel(src, name)
        assert re.findall(r'tfetch2D\([^\n]+', body) == re.findall(r'tfetch2D\([^\n]+', src)
        assert 'oC0.xyz = mulz(r0.xyz, r5.www) + r4.xyz;' in body and 'oC0.w = ps;' in body
        for a, b in (('DescriptorIndex nxTexture1\n', 'DescriptorIndex nxTexture2\n'),
                     ('DescriptorIndex nxSampler1\n', 'DescriptorIndex nxSampler2\n'),
                     ('r1.xyz = mulz(r1.xyz, r3.xyz);', 'r1.xyz = mulz(r1.xyz, r6.xyz);')):
            try:
                unorm_pixel(src.replace(a, b), name)
            except AssertionError:
                continue
            raise AssertionError('accepted changed static detail input')
        continue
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
            assert early_opaque(base.replace(clip, '')) == unorm_pixel(src, name)
            try:
                early_opaque(base)
            except AssertionError:
                pass
            else:
                raise AssertionError('enabled early write on a severance clip')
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
            original = (OUT/'hlsl'/(source + '.hlsl')).read_text()
            assert restore_normal_dots(body, detail) == lower_game(unorm_pixel(original, name), 'ps')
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
            assert '[earlydepthstencil]' in body and 'discard;' not in body and 'SV_Depth' not in body
            assert re.findall(r'tfetch2D\([^\n]+', ref) == re.findall(r'tfetch2D\([^\n]+', body)
            assert re.findall(r'clip\([^\n]+', ref) == re.findall(r'clip\([^\n]+', body)
            if name.startswith('6b73'):
                assert 'bool4(abs(r3.w) < asfloat(0x00800000), false, false, false)' in body
                assert 'select(or(abs(r5.yxzw)' in body and 'mulz(r5.yzw, r3.xxx)' in body
                continue
            if name not in LAYERED_RGB:
                assert body.count('bool3 nxDark = abs(') == 1
            if name.startswith(('855d', 'f7be')):
                assert name in LAYERED_RGB
            elif name.startswith('6a0b'):
                assert 'r5.xzw = r5.xzw + r5.xzw;' in body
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

for name, base in ALL_PARTICLE_RAMPS.items():
    raw = (OUT/'hlsl'/(PARTICLE_PROGRAMS[name] + '.hlsl')).read_text()
    generic = particle_shader(raw, base)
    fast = particle_shader(raw, name)
    colored = name in COLORED_RAMPS
    assert fast == particle_ramp(generic, base, colored)
    if base in (QUAD_COLOR, QUAD_BATCH_COLOR, STRIP_FADE):
        export = 'oColor1.w = max(r0.w, r0.w);'
        for extra in ('oColor1.x = r0.x;', 'oPos.xyz += r0.xyz;', 'oColor1 = r0;'):
            try:
                particle_ramp(generic.replace(export, extra + export), base)
            except AssertionError:
                continue
            raise AssertionError('accepted an RGB dependency in a fade-only fog program')
    if base in QUAD_VERTICES:
        assert fast.count('r1.w == 0.0') == fast.count('r1.z == 0.0') == 2
        assert fast.count('bool4(false, abs(') == 1
        gate = 'if (((g_Booleans(0) & 2u) != 0) == true)'
        assert gate not in fast and 'r0.xyzw = 0.0;' not in fast.split('void main(', 1)[1]
        for term in (gate, 'r1.zw = f16tof32(', 'mulz(r1.zzzz, ', 'mulz(r1.www, '):
            assert generic.count(term) == 1
            try:
                particle_ramp(generic.replace(term, 'unexpected('), base, colored)
            except AssertionError:
                continue
            raise AssertionError('accepted a changed quad position transform')
    assert fast.count('precise float nxD = sqrt(abs(r0.x));') == 1
    if colored:
        assert fast.count('nxY * (FogFarCol.xyz + -FogMiddleCol.xyz) + FogMiddleCol.xyz') == 1
        assert fast.count('r0.xyz = select(nxMiddle, nxMid, FogFarCol.xyz);') == 1
        assert fast.count('FogFarCol.') == 2
    else:
        assert 'nxY * -FogMiddleCol.xyz + FogMiddleCol.xyz' in fast and 'FogFarCol.' not in fast
    assert 'nxFarFog = nxY * (-FogNearMiddleFar.w + 1.0) + FogNearMiddleFar.w;' in fast
    assert fast[fast.rindex('oPos.xyzw ='):] == generic[generic.rindex('oPos.xyzw ='):]
    for old, new in (('FogNMFdist.xy', 'FogNMFdist.yx'), ('#define FogFarCol ', '#define BogusFar '),
                     ('FogNearMiddleFar.xyz >', 'FogNearMiddleFar.xyz >=')):
        assert old in generic
        try:
            particle_ramp(generic.replace(old, new), base, colored)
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

# Distortion uses XYZ and the reverse UV swizzle of the usual lit strip.
# Restore each original fetch and its order. All projection and phase
# arithmetic must be identical, including both live scroll branches.
distort_vs = PARTICLE_PROGRAMS[DISTORT_STREAM]
assert DISTORT_LAYOUT[0] == int(distort_vs[:16], 16) and DISTORT_LAYOUT[1] == int(DISTORT_PS[:16], 16)
raw = (OUT/'hlsl'/(distort_vs + '.hlsl')).read_text()
for generic, swap in ((raw, 'memExportSwap32'), (lower_game(raw, 'vs'), 'nxFetchSwap')):
    packed = particle_shader(generic, DISTORT_STREAM)
    assert packed.count('r1.xyzw * VColParam.xyzw') == generic.count('mulz(r1.xyzw, VColParam.xyzw)') == 1
    restored = packed.replace('r1.xyzw * VColParam.xyzw', 'mulz(r1.xyzw, VColParam.xyzw)')
    cut = 'vfetchIndex = r0.x;'
    original = generic.split(cut)[1].splitlines()
    direct = restored.split(cut)[1].splitlines()
    guest = [x for x in original if 'vfetchRaw(' in x]
    fields = [x for x in direct if 'packed' in x]
    assert len(fields) == len(guest) == 3
    assert 'asfloat(uint3(' + ','.join(f'{swap}(packed0.{c}, 2u)' for c in 'xyz') + '))' in fields[0]
    assert 'uint4(packed0.w >> 8, packed0.w >> 16, packed0.w >> 24, packed0.w) & 0xFF, 8, false, false' in fields[1]
    assert f'f16tof32(uint2({swap}(packed1.x, 1u), {swap}(packed1.x, 1u) >> 16)).xy' in fields[2]
    direct.remove(fields[2])
    direct.insert(direct.index(fields[1]) + 1, fields[2])
    assert [guest[fields.index(x)] if x in fields else x for x in direct] == original
    assert 'Scroll0.xy' in packed and packed.count('g_Booleans(0) & 4u') == 2
    try:
        particle_shader(generic.replace('95, 5, 4, 31', '95, 5, 3, 31'), DISTORT_STREAM)
    except AssertionError:
        pass
    else:
        raise AssertionError('unexpected distortion UV layout accepted')
distort_path = OUT/'nx'/('particle_' + DISTORT_STREAM)
check_particle_blob(DISTORT_STREAM, distort_path.with_suffix('.blob').read_bytes())
assert improves_game([game_cost(distort_path.with_suffix('.dksh').read_bytes())],
                     [game_cost((OUT/'nx'/(distort_vs + '.dksh')).read_bytes())])
print('Distortion inputs and original projection, scroll and phase matched')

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
    assert code.count('r1.xyzw * ColorParam.xyzw') == raw.count('mulz(r1.xyzw, ColorParam.xyzw)') == 1
    for token, bad in (('ColorParam : packoffset(c201)', 'ColorParam : packoffset(c200)'),
                       ('VertexShaderConstants + 3216,', 'VertexShaderConstants + 3200,')):
        assert token in raw
        try:
            particle_shader(raw.replace(token, bad), name)
        except AssertionError:
            continue
        raise AssertionError('accepted a changed strip color register')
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

pair = particle_shader((OUT/'hlsl'/(PARTICLE_PROGRAMS[PAIRED_FADE]+'.hlsl')).read_text(), PAIRED_FADE)
assert pair.index('ddx(r0.xy)') < pair.index('discard;') < pair.index('.SampleGrad(')
assert pair.count('.SampleGrad(') == 2 and '[earlydepthstencil]' in pair
assert 'nxOpacity = abs(iColor0.w) * r0.x;' in pair
check_particle_blob(PAIRED_FADE, (OUT/'nx'/('particle_' + PAIRED_FADE + '.blob')).read_bytes())
pair = particle_shader((OUT/'hlsl'/(PARTICLE_PROGRAMS[PAIRED_TINT]+'.hlsl')).read_text(), PAIRED_TINT)
assert pair.count('.SampleGrad(') == 2 and 'nxOpacity = r0.w * abs(iColor0.w);' in pair
assert 'if (abs(iColor0.w) <= g_AlphaThreshold) discard;' in pair and 'r1.w >= 1.0' not in pair
check_particle_blob(PAIRED_TINT, (OUT/'nx'/('particle_' + PAIRED_TINT + '.blob')).read_bytes())
for early, base in EARLY_QUADS.items():
    raw = (OUT/'hlsl'/(PARTICLE_PROGRAMS[early]+'.hlsl')).read_text()
    assert particle_shader(raw, early) == particle_shader(raw, base).replace(
        'void main(', '[earlydepthstencil]\nvoid main(')
    check_particle_blob(early, (OUT/'nx'/('particle_' + early + '.blob')).read_bytes())

for name, ps in PARTICLE_UNORM.items():
    raw = (OUT/'hlsl'/(ps + '.hlsl')).read_text()
    code = particle_shader(raw, name)
    assert code.count('precise float nxOpacity = ') == code.count('precise float3 nxTint = ') == 1
    assert code.index('precise float nxOpacity') < code.index('if (!(oC0.w > g_AlphaThreshold)) discard;') < code.index('precise float3 nxTint')
    assert ('nointerpolation in float4 iColor0' in code) == (name in PARTICLE_BATCH)
    if ps.startswith('3fbf'):
        assert ('r0.x = ps;\n\tprecise float nxFalloff = -r0.x * r1.w;\n\t'
                'oC0.w = nxFalloff + r0.x;' in code)
        assert 'oC0.xyz = abs(nxTint);' in code
    else:
        fog = code.index('[branch] if (!(abs(r1.w) < asfloat(0x00800000)))')
        assert code.index('precise float3 nxFog = (float3)0.0;') < fog < code.index('r2.xyz = -r0.xyz + r1.xyz;')
        assert 'nxFog = select(abs(r2.xyz) < asfloat(0x00800000), (float3)0.0, r2.xyz * r1.www);' in code
        assert 'oC0.xyz = nxFog + r0.xyz;' in code
        assert 'r0.xyz = abs(nxTint);' in code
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

assert len(GEOMETRY) == 19 and len(COLOR_STRIPS) == 3 and len(STATIC_DEPTH) == 2 and len(LIGHT_ALTERNATES) == 4
def check_cached_words(program, code):
    gate = 'if (Palette.boneMeta.w != 0u)'
    if not program[3] or program == SKIN_DEPTH:
        assert cached_skin_words(code, program) == code
        return 0
    words = 9 if program[0] in (0x7d7b9634653fdb27, 0xc0a01b9997dac5c8) else 6
    head, tail = code.split(gate)
    body, rest = tail.split('    }', 1)
    index, = re.findall(r'uint (_\d+) = \(Palette\.boneMeta\.w >> 2u\) \+ uint\(gl_VertexID\) \* \d+u;', body)
    line = f'uint {index} = (Palette.boneMeta.w >> 2u) + uint(gl_VertexID) * {words}u;'
    assert body.count(line) == 1 and body.count('>> 2u') == 1
    # Recover the byte-addressed Load3 input and check the entire program,
    # including all output swizzles and the unmodified moving-pose path.
    original = body.replace(line, f'uint _987654 = Palette.boneMeta.w + (uint(gl_VertexID) * {4 * words}u);\n'
                                  f'        uint {index} = _987654 >> 2u;')
    for off in range(3, words, 3):
        term = f'{index} + {off}u;'
        assert original.count(term) == 1
        original = original.replace(term, f'(_987654 + {off * 4}u) >> 2u;')
    raw = head + gate + original + '    }' + rest
    assert cached_skin_words(raw, program) == code
    for bad in (raw.replace('_987654 + 12u', '_987654 + 8u'),
                raw.replace('uint(gl_VertexID) *', 'uint(gl_VertexID + 1) *'),
                raw.replace('Guest._m0[', 'Other._m0[', 1)):
        try:
            cached_skin_words(bad, program)
        except (AssertionError, ValueError):
            continue
        raise AssertionError('accepted changed cached mesh addressing')
    return 1


bounded_gates = cached_programs = 0
for program in GEOMETRY:
    base = (OUT/'nx'/f"{program[0]:016x}_vs.hlsl").read_text()
    for three, mode in geometry_modes(program):
        path = OUT/'nx'/geometry_name(program, three, mode)
        assert geometry_vertex(base, program, three, mode) == path.with_suffix('.hlsl').read_text()
        checked_glsl = path.with_suffix('.glsl').read_text()
        check_geometry(checked_glsl, program, mode, three)
        cached_programs += check_cached_words(program, checked_glsl)
        if program in COLOR_STRIPS:
            expected = int(program == COLOR_STRIPS[0] or mode == VertexMode.FULL)
            if program == COLOR_STRIPS[2]:
                expected = 2 * int(mode in (VertexMode.FULL, VertexMode.PAIRED, VertexMode.MIDDLE_COLOR))
            code = path.with_suffix('.glsl').read_text()
            assert len(re.findall(r'unpackHalf2x16\(_\d+\)\.y', code)) == expected, path
        if program[0] == 0x736d6a13f0311afd and not mode.native_uv:
            expected = 0 if (mode.middle_base or mode).uv_base is not None else 3 if mode == VertexMode.FOG and three else 2
            code = path.with_suffix('.glsl').read_text()
            assert len(re.findall(r'unpackHalf2x16\(_\d+\)\.y', code)) == expected, path
        emitted = path.with_suffix('.hlsl').read_text().split('void main(')[1]
        # BoundedView::inactivePoints uses only dynamic point gates
        # on these exact vertex programs. Keep all other word-0 users.
        view = mode.middle_base or mode
        view = view.uv_base or view
        if view.view_base is not None and view.view_base.curve:
            assert program[0] in BOUNDED_VIEWS
            dynamic = [4096] if three else [512, 1024]
            code = path.with_suffix('.glsl').read_text()
            for text, flag in ((emitted, 'g_Booleans(0)'), (code, 'Shared.sc[40].x')):
                reads = [int(x) for x in re.findall(re.escape(flag) + r' & (\d+)u', text)]
                assert text.count(flag) == len(reads)
                assert [x for x in reads if x != 1] == dynamic, (path, reads)
            bounded_gates += 1
        if mode.middle_base is not None:
            parent = mode.middle_base
            ref = OUT/'nx'/geometry_name(program, three, parent)
            new = game_cost(path.with_suffix('.dksh').read_bytes())
            old = game_cost(ref.with_suffix('.dksh').read_bytes())
            assert all(x <= y for x, y in zip(new, old)), (path, old, new)
            if mode.native_uv:
                assert mode.gray_ambient and 'in uint2 packed1 : TEXCOORD1' in emitted
                assert 'packed1.z' not in emitted and 'nxFetchSwap(packed' not in emitted
                assert emitted.count('r5.xy = r4.yx;') == 1
                source = geometry_name(program, three, VertexMode(int(mode) - 4))
                base_cost = game_cost((OUT/'nx'/(source + '.dksh')).read_bytes())
                assert all(x <= y for x, y in zip(new, base_cost)), (path, new, base_cost)
            assert mode.paired == parent.paired and 'nxMiddle' not in emitted and 'nxX =' not in emitted
            if parent.uv_base is not None:
                check_fmul_ftz(path.with_suffix('.dksh').read_bytes(), path.name, separate=True)
                assert emitted.count('rsqrt(nxCameraSq)') == 1
                if mode.gray_ambient:
                    assert emitted.count('rsqrt(r0.x)') == 1
                    assert emitted.count('((r0.x * AmbientLightP2.x) + AmbientLightP1.x).xxx') == 1
                    assert 'AmbientLightP2.xyz' not in emitted
                    assert 'vec3(-1.0)' not in path.with_suffix('.glsl').read_text()
                else:
                    assert 'rsqrt(select(r0.x > 0.0, r0.x, 1.0))' in emitted
                    assert 'AmbientLightP2.xyz' in emitted
                assert emitted.count('and(nxBase > 0.0, r0.x >= asfloat(0x00800000))') == 4
                assert emitted.count('nxNonzero(r4.xyz, SpeqObjCol.xyz)') == 1
                code = path.with_suffix('.glsl').read_text()
                if mode.gray_ambient:
                    assert len(re.findall(r'Registers\.regs\[_\d+\]\.xyz \* max\(_\d+,0\.0\);', code)) == 4
                    assert code.count('log2(max(') == (4 if mode.paired else 0)
                if not (mode.gray_ambient and mode.paired):
                    assert len(re.findall(r'Registers\.regs\[_\d+\]\.xyz \* \(\(_\d+ > 0\.0\) \?', code)) == 4
            assert emitted.count('nxD = sqrt(abs(r0.x))') == 1
            assert emitted.count('nxY = (nxD + -FogNearMiddleFar.y) * FogNMFdist.y;') == 1
            assert emitted.count('precise float4 nxDelta = asfloat(sc[104]);') == 1
            assert emitted.count('nxY * nxDelta.xyz + FogMiddleCol.xyz;') == 1
            assert emitted.count('nxY * nxDelta.w + FogNearMiddleFar.w;') == 1
            for raw in (base, (OUT/'hlsl'/f'{program[0]:016x}_vs.hlsl').read_text()):
                original = geometry_vertex(raw, program, three, parent)
                variant = geometry_vertex(raw, program, three, mode)
                assert original != variant and 'bool nxMiddle =' in original
                load = ('asfloat(sc[104])' if 'cbuffer Shared {' in raw else
                        'vk::RawBufferLoad<float4>(g_PushConstants.SharedConstants + 1664, 0x10)')
                assert variant.count(f'precise float4 nxDelta = {load};') == 1
                if mode.light_pair(three):
                    main = variant.split('void main(')[1]
                    for slot in range(2):
                        for field, reads in enumerate((2, 1, 3)):
                            row = 96 + slot * 3 + field
                            source = (f'asfloat(sc[{row}])' if 'cbuffer Shared {' in raw else
                                      f'vk::RawBufferLoad<float4>(g_PushConstants.SharedConstants + {row*16}, 0x10)')
                            assert main.count(source) == reads
                    assert not any(f'PointLight{field}({slot})' in main
                                   for field in ('Pos', 'Col', 'Att') for slot in range(2))
                assert 'bool nxMiddle =' not in variant
                assert 'oPos.xy = oPos.xy * g_NdcTransform.xy + g_NdcTransform.zw * oPos.w;' in original
                assert 'g_NdcTransform' not in variant.split('void main(')[1]
                assert original.count('VcolMultiple.wxyz') == variant.count('VcolMultiple.wxyz')
            continue
        if mode.projected_base is not None:
            assert program == COLOR_STRIPS[2] and mode.paired == mode.projected_base.paired
            old = OUT/'nx'/geometry_name(program, False, mode.projected_base)
            assert improves_game([game_cost(path.with_suffix('.dksh').read_bytes())],
                                 [game_cost(old.with_suffix('.dksh').read_bytes())])
            for raw in (base, (OUT/'hlsl'/f'{program[0]:016x}_vs.hlsl').read_text()):
                reference = geometry_vertex(raw, program, False, mode.projected_base)
                variant = geometry_vertex(raw, program, False, mode)
                pattern = r'(?:nxProjectY?|mulz)\((r7\.\w{4}), ((?:WorldViewProj|ShadowMat_WLPB)\(\d\).xyzw)\)'
                expected, count = re.subn(pattern, r'(\1 * \2)', reference)
                assert count == (3 if mode.paired else 6) and expected == variant
                for bad in (raw.replace('ShadowMat_WLPB(3).xyzw', 'ShadowMat_WLPB(2).xyzw'),
                            raw.replace('r7.yyyy, WorldViewProj(1)', 'r7.zzzz, WorldViewProj(1)'),
                            raw.replace('r7.xxxx, ShadowMat_WLPB(0)', 'r7.xxxy, ShadowMat_WLPB(0)')):
                    assert bad != raw
                    try:
                        geometry_vertex(bad, program, False, mode)
                    except (AssertionError, ValueError):
                        continue
                    raise AssertionError('accepted an altered static projection')
            continue
        if mode.uv_base is not None:
            ref = OUT/'nx'/geometry_name(program, three, mode.uv_base)
            assert improves_game([game_cost(path.with_suffix('.dksh').read_bytes())],
                                 [game_cost(ref.with_suffix('.dksh').read_bytes())])
            stores = 'oTexCoord1.xy = r5.yx;\n\toTexCoord1.z = 0.0;\n\toTexCoord1.w = 0.0;'
            for raw in (base, (OUT/'hlsl'/f'{program[0]:016x}_vs.hlsl').read_text()):
                original = geometry_vertex(raw, program, three, mode.uv_base)
                variant = geometry_vertex(raw, program, three, mode)
                uv = 'r1.zw = max(r4.xy, r4.xy);'
                assert uv in original and uv not in variant
                assert original.replace(stores, '').replace(uv, 'r1.zw = r4.xy;') == variant
                source = geometry_vertex(raw, program, three, mode.uv_base.view_base)
                assert bounded_view(source, program[0]) == original
                for changed in (source.replace('r1.zw = max(r4.xy,', 'r1.zw = max(r4.yx,'),
                                source.replace('oTexCoord1.xy = r5.yx;', 'oTexCoord1.xy = r5.xy;')):
                    assert changed != source
                    try:
                        bounded_view(changed, program[0])
                    except (AssertionError, ValueError):
                        continue
                    raise AssertionError('changed output mapping accepted')
            continue
        if mode.view_base is not None:
            assert program[0] in BOUNDED_VIEWS and not program[3] and mode.paired == mode.view_base.paired
            old = OUT/'nx'/geometry_name(program, three, mode.view_base)
            assert improves_game([game_cost(path.with_suffix('.dksh').read_bytes())],
                                 [game_cost(old.with_suffix('.dksh').read_bytes())])
            for raw in (base, (OUT/'hlsl'/f'{program[0]:016x}_vs.hlsl').read_text()):
                original = geometry_vertex(raw, program, three, mode.view_base)
                variant = geometry_vertex(raw, program, three, mode)
                assert variant.count('rsqrt(select(nxCameraSq > 0.0, nxCameraSq, 1.0))') == 1
                text = variant.split('void main(')[1]
                assert text.count(' * WorldViewProj(') == 3 and 'nxProject' not in text
                assert text.count(' * ShadowMat_LPB(') == (0 if mode.paired else 3)
                tail = original.split('precise float3 nxProduct1_0')[1]
                for row, op in enumerate(('nxColor', 'nxShadowY', 'nxColor')):
                    pattern = rf'{op}\((r[23]\.\w{{3}}), (ShadowMat_LPB\({row}\)\.\w{{3}})\)'
                    tail, count = re.subn(pattern, r'(\1 * \2)', tail)
                    assert count == int(not mode.paired)
                assert variant.split('precise float3 nxProduct1_0')[1] == tail
                assert variant.split('PointLightPos(0).xyz;')[1].split('nxCameraSq = r0.x;')[0] == \
                       original.split('PointLightPos(0).xyz;')[1].split('nxCameraSq = r0.x;')[0]
                for changed in (original.replace('#define CamPos ', '#define Other '),
                                original.replace('nxProjectY(', 'nxProject('),
                                original.replace('vectorResult.y = nxCameraSq;', 'vectorResult.y = 0.0;'),
                                original.replace('r9.w + r9.w', 'r9.w - r9.w')):
                    try:
                        bounded_view(changed, program[0])
                    except (AssertionError, ValueError):
                        continue
                    raise AssertionError('changed view math passed the range proof')
            continue
        if mode == VertexMode.RIGID:
            assert program[0] == 0xd7a4920fb48702d3
            for src, swap in ((base, 'nxFetchSwap'), ((OUT/'hlsl'/f'{program[0]:016x}_vs.hlsl').read_text(), 'memExportSwap32')):
                full = geometry_vertex(src, program, three).split('void main(')[1]
                native = geometry_vertex(src, program, three, mode).split('void main(')[1]
                assert native == re.sub(rf'{swap}\((packed[01]\.\w), [12]u\)', r'\1', full)
                assert native.count('f16tof32(') == 3 and native.count('nxDecodeNormal(') == 2
            continue
        if program[0] == 0xd7a4920fb48702d3 and mode == VertexMode.FULL:
            assert emitted.count('g_Booleans(0) & 256u') == 1
            assert emitted.replace('g_Booleans(0) & 256u', '0u') == geometry_vertex(
                base, program, three, rigid=False).split('void main(')[1]
        if program[0] in MESH_POINTS:
            host = (OUT/'hlsl'/f'{program[0]:016x}_vs.hlsl').read_text()
            preview = geometry_vertex(host, program, three, mode).split('void main(')[1]
            assert 'nxDecodeNormal(memExportSwap32(packed0.w, 2u))' in preview
            for op in ('nxMeshDotZXY(', 'nxPointDirection(', 'nxDot(', 'nxLightVector0 = '):
                assert preview.count(op) == emitted.count(op)
            if three and mode.curve:
                # Static strip bounds can prove lights 2 and 3 out of range.
                # The smaller variant must differ only in the four gates.
                for source, high in ((base, emitted), (host, preview)):
                    low = geometry_vertex(source, program, False, mode).split('void main(')[1]
                    assert len(low.splitlines()) == len(high.splitlines())
                    changes = [(a.strip(), b.strip()) for a, b in zip(low.splitlines(), high.splitlines()) if a != b]
                    assert changes == [
                        ('if ((g_Booleans(0) & 512u) != 0)', 'if ((512u) != 0)'),
                        ('if ((g_Booleans(0) & 1024u) != 0)', 'if ((1024u) != 0)'),
                        ('if ((0u) != 0)', 'if ((2048u) != 0)'),
                        ('if ((0u) != 0)', 'if ((g_Booleans(0) & 4096u) != 0)'),
                    ], (program, mode, changes)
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
            assert not three and (mode in (VertexMode.FULL, VertexMode.PAIRED) or
                                  (program == COLOR_STRIPS[2] and mode in (VertexMode.FOG, VertexMode.FOG_FULL)))
            text = path.with_suffix('.hlsl').read_text()
            word = 'packed1.x' if program == COLOR_STRIPS[1] else 'packed0.w'
            if program == COLOR_STRIPS[2]:
                assert emitted.count('f16tof32(') == 2 and 'nxDecodeNormal(' not in emitted
                for lane in 'xy':
                    assert emitted.count(f'nxFetchSwap(packed1.{lane}, 1u)') == 2
            assert f'uint4({word} >> 8, {word} >> 16, {word} >> 24, {word}) & 0xFF' in emitted
            assert f'nxFetchSwap({word},' not in emitted
            for b in (1, 4, 8, 512, 1024, 2048, 4096):
                read = f'g_Booleans(0) & {b}u'
                if b == 1 and mode.paired:
                    assert base.count(read) == 2 and text.count(read) == 0
                    assert 'oTexCoord7.xyzw =' not in emitted
                    assert 'ShadowMat_WLPB(' not in emitted
                elif program == COLOR_STRIPS[2] and mode.fog and b in (4, 8):
                    assert base.count(read) > 0 and text.count(read) == 0
                else:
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
                check_geometry(bad, program, mode, three)
            except AssertionError:
                pass
            else:
                raise AssertionError("accepted altered skin weight branch")
            text = path.with_suffix('.glsl').read_text()
            # A cache hit publishes the selector only. No palette row
            # may be read before or after the dynamic fallback branch.
            branch = re.search(r'(?ms)^    if \(Palette\.boneMeta\.w != 0u\)\n    \{\n'
                               r'(.*?)^    \}\n    else\n    \{\n(.*?)^    \}', text)
            assert branch and 'Guest.' in branch[1] and 'gl_VertexID' in branch[1]
            assert 'Guest.' not in branch[2] and 'Palette.boneRow[' in branch[2]
            assert text.count('Palette.boneRow[') == branch[2].count('Palette.boneRow[')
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
                    check_geometry(changed, program, mode, three)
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
            from shaders import DEAD_PROJECTIONS
            complete = geometry_vertex(base, program, three)
            specialized = paired_vertex(complete, program[0])
            assert specialized == path.with_suffix('.hlsl').read_text()
            if program[0] in DEAD_PROJECTIONS:
                untrimmed = paired_vertex(complete).split('void main(')[1]
                reduced = specialized.split('void main(')[1]
                matrix = 'ShadowMat_WLPB' if program in COLOR_STRIPS else 'ShadowMat_LPB'
                assert matrix + '(' in untrimmed and matrix + '(' not in reduced
                assert reduced == prune_projection(untrimmed, program[0])
                assert 'oTexCoord7.xyzw =' in complete
                # A changed source, a late use of any projection lane,
                # or a different profile must retain the whole block.
                altered = untrimmed.replace(matrix + '(3)', matrix + '(4)')
                assert altered != untrimmed and prune_projection(altered, program[0]) == altered
                assert prune_projection(untrimmed, 0x9373e6b1b65c15fb) == untrimmed
                for reg, lanes in re.findall(r'(r\d+)\.([xyzw]+) = [^;]*' + matrix, untrimmed):
                    for lane in lanes:
                        read = untrimmed + f'\noColor0.x = {reg}.{lane};'
                        assert prune_projection(read, program[0]) == read
            else:
                assert specialized == paired_vertex(complete)
        if program == COLOR_STRIPS[2] and mode.fog:
            prior = VertexMode.PAIRED if mode.paired else VertexMode.FULL
            old = OUT/'nx'/geometry_name(program, False, prior)
            before = game_cost(old.with_suffix('.dksh').read_bytes())
            after = game_cost(path.with_suffix('.dksh').read_bytes())
            assert all(a <= b for a, b in zip(after, before)) and after[2] < before[2], (mode, before, after)
            for src in (base, (OUT/'hlsl'/f'{program[0]:016x}_vs.hlsl').read_text()):
                text = geometry_vertex(src, program, False, mode)
                original = geometry_vertex(src, program, False, prior)
                gate = 'ps = -abs(r0.x) > 0.0;'
                assert text.rsplit(gate, 1)[1] == original.rsplit(gate, 1)[1]
                assert 'r5.xy = max(r2.xy, r2.xy);' in text and 'r0.x = nxLengthSq3(r0.zxy);' in text
                assert 'r1.wxyz * VcolMultiple.wxyz' in text and 'AmbientLight.w * r1.x' in text
                body = text.split('void main(')[1]
                assert 'Scroll0' not in body and 'Scroll1' not in body
                assert 'nxY * (FogFarCol.xyz + -FogMiddleCol.xyz) + FogMiddleCol.xyz' in text
                assert 'nxD = sqrt(abs(r0.x))' in text and 'nxProjectY(r7.yyyy, WorldViewProj(1).xyzw)' in text
                for bad in (src.replace('FogFarCol.xzy', 'FogFarCol.xyz'),
                            src.replace('Scroll1.xy', 'Scroll1.yx'),
                            src.replace('VcolMultiple.wxyz', 'VcolMultiple.xyzw'),
                            src.replace('dotz(r0.zxy, r0.zxy)', 'dotz(r0.xyz, r0.xyz)')):
                    assert bad != src
                    try:
                        geometry_vertex(bad, program, False, mode)
                    except (AssertionError, ValueError):
                        continue
                    raise AssertionError("accepted changed dual UV fog input")
        elif mode == VertexMode.PLANAR_LIGHT:
            assert program[3] and not three and not mode.paired
            ref = geometry_vertex(base, program, False, VertexMode.DIRECTIONAL_FULL)
            expected = ref
            for n in range(2):
                p = f'nxProduct{n}_3'
                tangent = not n and program[0] in (0x7d7b9634653fdb27, 0xc0a01b9997dac5c8)
                rhs = f'{p}.x + {p}.y + 0.0' if tangent else f'0.0 + {p}.y + {p}.z'
                expected = expected.replace(f'{p}.x + {p}.y + {p}.z', rhs)
            assert expected != ref and path.with_suffix('.hlsl').read_text() == expected
            reference = OUT/'nx'/geometry_name(program, False, VertexMode.FULL)
            before = game_cost(reference.with_suffix('.dksh').read_bytes())
            after = game_cost(path.with_suffix('.dksh').read_bytes())
            assert after[0] <= before[0] and after[1] == before[1] == 0 and after[2] < before[2]
        elif mode in (VertexMode.DIRECTIONAL, VertexMode.DIRECTIONAL_FULL) or mode.fog:
            # Both fog variants must start at the original TU3 block.
            with patch('shaders.fog_selection', lambda source, vs: source), \
                 patch('shaders.group_mesh_lights', lambda source, vs: source):
                ref = geometry_vertex(base, program, three, VertexMode.PAIRED if mode.paired else VertexMode.FULL, rigid=False)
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
                colored = program[0] in MESH_POINTS and (mode.curve or mode.points == 0)
                if colored:
                    assert 'nxY * (FogFarCol.xyz + -FogMiddleCol.xyz) + FogMiddleCol.xyz' in compiled
                    assert 'select(nxMiddle, nxMid, FogFarCol.xyz)' in compiled
                    assert compiled.count('FogFarCol.') == 2
                else:
                    assert 'nxY * -FogMiddleCol.xyz + FogMiddleCol.xyz' in compiled
                    assert 'FogFarCol.' not in compiled
                assert 'nxFarFog = nxY * (-FogNearMiddleFar.w + 1.0) + FogNearMiddleFar.w;' in compiled
                assert 'FogMiddleCol.xyz' in compiled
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
geometry_count = sum(len(geometry_modes(p)) for p in GEOMETRY)
assert geometry_count == 307
assert cached_programs == 80
print(f"{geometry_count} geometry programs verified with guarded byte indices and integer vertex inputs")

assert bounded_gates == 24, bounded_gates
for name in ('ea0d6bca49ac35f4', 'f7bec68d4b861b81', '6b73ef334f5b4ae3', '6a0b41f22f54ebfd'):
    assert 'g_Booleans(0)' not in (OUT/'hlsl'/(name + '_ps.hlsl')).read_text()
    for pixel in (OUT/'nx').glob('*' + name + '_ps*.glsl'):
        assert 'Shared.sc[40]' not in pixel.read_text()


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
check_shared_reads(shared + 'x = Shared.sc[104];', 'fog', fetch=False, fog=True)
full = shared + ''.join(f'x = Shared.sc[{i}];' for i in (96, 97, 98, 99, 100, 101, 104))
check_shared_reads(full, 'lamps', fetch=False, fog=True, lamps=True)
for row in (96, 97, 98, 99, 100, 101, 104):
    for code, enabled in ((full.replace(f'x = Shared.sc[{row}];', ''), True), (full, False)):
        try:
            check_shared_reads(code, 'invalid lamp inputs', fetch=False, fog=True, lamps=enabled)
        except ValueError:
            continue
        raise AssertionError(row)
for fetch, row in ((True, 104), (False, 108), (False, 105), (False, 91)):
    try:
        check_shared_reads(shared + f'x = Shared.sc[{row}];', 'invalid fog', fetch=fetch, fog=True)
    except ValueError:
        continue
    raise AssertionError((fetch, row))
for read in ("sc[104]", "sc[0]", "sc[39u]", "sc[43]", "sc[87]", "sc[92]", "sc[106]", "sc[109]",
             "sc[i]", "sc[88 + i]", "sc [42u]", "other[40]"):
    try:
        check_shared_reads(shared + f"x = Shared.{read};", "invalid")
    except ValueError:
        continue
    raise AssertionError(read)
raw = "void main() { vfetchRaw(vfetchIndex, 95, 6); }"
check_raw_fetch(raw, "valid", 1 << 31)
palette = 'void main() {\nr1.xyzw = vfetchRaw(vfetchIndex, 95, 11, 3, 6, false, true, 0, false).xyzw;\n'
for channel in 'xyzw':
    palette += f'vfetchIndex = r1.{channel};\n'
    for row in (0, 4, 8):
        palette += f'r6.xyzw = vfetchRaw(vfetchIndex, 94, 12, {row}, 38, false, true, 0, false).xyzw;\n'
check_byte_palette(palette, 'r1', 11)
for lanes in ('xy', 'yz'):
    pair = palette.split('vfetchIndex = r1.z;', 1)[0]
    pair = pair.replace('r1.xyzw =', f'r1.{lanes} =').replace('false).xyzw;', 'false).xy;', 1)
    pair = pair.replace('r1.y;', f'r1.{lanes[1]};').replace('r1.x;', f'r1.{lanes[0]};')
    check_byte_palette(pair, 'r1', 11, lanes)
    for changed in (pair.replace('.xy;', '.zw;'), pair.replace(f'r1.{lanes[1]};', 'r1.w;'),
                    pair.replace('r6.xyzw', 'r1.xyzw', 1), pair + 'vfetchRaw(other, 94, 12);'):
        try:
            check_byte_palette(changed, 'r1', 11, lanes)
        except AssertionError:
            continue
        raise AssertionError(changed)
for source in (palette.replace('3, 6,', '3, 7,'), palette.replace('12, 4,', '12, 8,'),
               palette.replace('r1.x;', 'r9.x;'), palette.replace('r6.xyzw', 'r1.xyzw', 1),
               palette.replace('12, 8,', '16, 8,'), palette + palette.splitlines()[-1]):
    try:
        check_byte_palette(source, 'r1', 11)
    except AssertionError:
        continue
    raise AssertionError(source)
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
    if path.stem in PALETTE_ROWS:
        original = lowered
        lowered = palette_rows(original, path.stem)
        # Undo only the new temporaries. Fetches, every dot operand and
        # the order of guest register writes must agree with the original.
        temps = re.findall(r'\tprecise float (nxDot\d+) = (dotz\(.*?\));\n', lowered)
        assert len(temps) == PALETTE_ROWS[path.stem][2] == len(dict(temps))
        rebuilt = re.sub(r'\tprecise float nxDot\d+ = dotz\(.*?\);\n', '', lowered)
        for name, value in temps:
            assert rebuilt.count(f' = {name};') == 1
            rebuilt = rebuilt.replace(f' = {name};', f' = {value};')
        assert rebuilt == original
        first = original.index(' = dotz(', original.index('vfetchRaw(vfetchIndex, 94,'))
        try:
            palette_rows(original[:first] + original[first:].replace('.wzxy', '.xyzw', 1), path.stem)
        except AssertionError:
            pass
        else:
            raise AssertionError(path)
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
# The generic, non-instanced draw can bound slot 94 by the highest
# converted index. Check the *actual* programs named by the runtime.
matrix_header = (ROOT/'packaging/switch/instance_vertex.h').read_text()
matrix_programs = re.findall(r'case 0x([0-9a-f]{16})ull:',
                             matrix_header.split('bool indexedMatrices(')[1].split('default:')[0])
assert len(set(matrix_programs)) == 8
for program in matrix_programs:
    shader = (OUT/'nx'/f'{program}_vs.hlsl').read_text()
    assert '#define instanceSize regs[200]' in shader
    assert 'int index = int(floor(isIndexRounded ? indexValue + 0.5 : indexValue));' in shader
    main = shader.split('void main(', 1)[1]
    assert main.count('iVertexId') == 2 and 'in uint iVertexId : SV_VertexID,' in main
    assert 'float4 c255 = asfloat(uint4(0x0, 0x3F800000, 0x3F000000, 0x0));' in main
    assert 'vfetch(' not in main and 'vfetchElement(' not in main
    before, after = main.split('vectorResult.z = r0.x + c255.z;')
    assert re.findall(r'\br0\b[^;]*;', before) == ['r0 = float4(iVertexId, 0.0, 0.0, 0.0);']
    quotient = re.match(r'\s*ps = clamp\(rcp\(instanceSize.x\), FLT_MIN, FLT_MAX\);\s*'
                        r'r0.z = vectorResult.z;\s*r0.y = ps;\s*(r\d+\.[xyzw]) = mulz\(r0.z, r0.y\);', after)
    assert quotient and main.count('vfetchRaw(') == main.count('vfetchRaw(vfetchIndex, 95,') + 3
    reg, lane = quotient[1].split('.')
    index, offsets = None, []
    for line in after[quotient.end():].splitlines():
        if 'vfetchIndex = ' in line:
            index = line.split(' = ')[1].rstrip(';')
        if 'vfetchRaw(vfetchIndex, 94,' in line:
            assert index == quotient[1]
            offsets.append(re.search(r'94, 12, (\d+), 38, false, true, 0, false\)', line)[1])
            if len(offsets) == 3:
                break
        write = re.match(rf'\s*{reg}\.([xyzw]+) = ', line)
        assert not write or lane not in write[1]
    assert offsets == ['0', '4', '8']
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
    unprojected = variant.replace('oTexCoord7.xyzw = r1.xyzw;', '')
    assert paired == prune_projection(unprojected, INSTANCE_HASH) == path.with_suffix('.hlsl').read_text()
    assert 'ShadowMat_WLPB(' not in paired.split('void main(')[1]
    assert 'ShadowMat_WLPB(' in unprojected.split('void main(')[1]
    assert prune_projection(unprojected + 'oColor0.x = r1.y;', INSTANCE_HASH) == unprojected + 'oColor0.x = r1.y;'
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
    with patch('shaders.prune_projection', lambda source, vs: source):
        reference = instance_vertex(generic, bits, VertexMode.DIRECTIONAL)
        host_reference = instance_vertex((OUT/'hlsl'/f'{INSTANCE_VS}.hlsl').read_text(), bits, VertexMode.DIRECTIONAL)
    for a, b, trimmed in ((shadow, reference, direct), (host_shadow, host_reference, host_direct)):
        assert prune_projection(b, INSTANCE_HASH) == trimmed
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
        with patch('shaders.prune_projection', lambda source, vs: source):
            untrimmed = instance_vertex(generic, bits, mode)
        assert dark == prune_projection(untrimmed, INSTANCE_HASH)
        prefix, body = untrimmed.split('void main(')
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
