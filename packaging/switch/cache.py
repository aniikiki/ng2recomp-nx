"""Package validated DKSH and GLSL (for non-default specialization constants)."""
from pathlib import Path
import ctypes as c
import re
import struct
from shaders import instance_name, instance_bits, INSTANCE_TABLES, DIFFUSE_ONLY
from shaders import GREATER_NAMES, greater_pixel, FOG_VERTICES, particle_vertex
from shaders import PARTICLE_PROGRAMS, particle_table, check_particle_blob
from shaders import UNORM_INPUTS, unorm_table, check_unorm_blob
from shaders import TONE_INPUTS, tone_table, check_tone_blob
from shaders import SHADOW_VARIANTS, shadow_name, shadow_table, check_shadow_blob
from shaders import STATIC_DEPTH, geometry_table, geometry_vertex, check_geometry
from shaders import POST_FILTERS, COMPOSITE_PS, composite_pixel, lower_game
from shaders import PALETTE_PROGRAMS, palette_pixel, check_fmul_ftz
from shaders import (OUT, ROOT, STAGES, alpha_source, source_key, instance_vertex, INSTANCE_HASH,
                     LIGHT_PROGRAMS, lighting_name, lighting_vertex, lighting_table,
                     check_shared_reads, check_raw_fetch, MATERIAL_PIXELS, material_name, material_pixel, check_material_layout, material_table,
                     INSTANCE_VS, INSTANCE_PIXEL, INSTANCE_MASK, INSTANCE_BITS, INSTANCE_ENDIAN, check_inputs)

asm = ['.section .rodata.ng2_shaders,"a",%progbits']
cpp = ['#include "shader_cache.h"', 'ShaderCacheEntry g_shaderCacheEntries[] = {']
data = bytearray()

def shader(name):
    path = OUT / 'nx' / (name + '.blob')
    raw = path.read_bytes()
    magic, stage, nglsl, ndksh = struct.unpack_from('<4I', raw)
    assert magic == 0x334b4442 and stage == STAGES[name[-2:]][1]
    assert 16+nglsl+ndksh == len(raw) and raw[16+nglsl:20+nglsl] == b'DKSH'
    assert b'// banjo-dk ' in raw[:16+nglsl]
    return path, raw

def embed(symbol, path):
    asm.extend(('.balign 16', '.global '+symbol, symbol+':', f'.incbin "{path}"'))

entries = [line.split() for line in (OUT/'hlsl/entries.txt').read_text().splitlines()]
assert len(entries) == 625, 'expected World TU3 shader set'
assert [r[0] for r in entries] == sorted(set(r[0] for r in entries))
checks = set()
compact_count = 0
color_programs = {
    'c28f5e6d180958a2_vs': ('world', 'worldMask'),
    '0cb02484ca8c4f77_vs': ('view', 'viewMask'),
    '3fbfe20cd1cca7f5_ps': ('color', 'bit'),
    '6f7368cce12b52a9_ps': ('tint', 'bit'),
}


def color_registers(text):
    # Accept only constant indices. SPIRV-Cross sometimes assigns the
    # clamped literal to a temporary before accessing a matrix row.
    reads = re.findall(r'\bRegisters\.regs\[([^\]]+)\]', text)
    assert len(re.findall(r'\bRegisters\b', text)) == 1 + len(reads)
    mask = 0
    for index in set(reads):
        if re.fullmatch(r'_\d+', index):
            initializers = re.findall(rf'\bint {index} = ([^;]+);', text)
            assert len(initializers) == 1 and text.count(index + ' = ') == 1
            index = initializers[0]
        if index.isdecimal():
            row = int(index)
        else:
            m = re.fullmatch(r'(?:(\d+) \+ )?min\((\d+), (\d+)\)', index)
            assert m, index
            row = int(m[1] or 0) + min(int(m[2]), int(m[3]))
        mask |= 1 << row
    return mask


assert color_programs.keys() <= {r[0] for r in entries}
assert COMPOSITE_PS in {r[0] for r in entries}
assert POST_FILTERS.keys() <= {r[0] for r in entries}
assert FOG_VERTICES.keys() <= {r[0] for r in entries}
for name,*values in entries:
    path,raw = shader(name)
    glsl = raw[16:16+struct.unpack_from('<I', raw, 8)[0]].decode()
    mask,*fields = map(int, values)
    vertex = ', '.join(hex(f) for f in fields[:3])
    lo, mid, hi = fields[:3]
    pixel = name.endswith('_ps')
    if not pixel:
        vs = int(name[:16], 16)
        if name in FOG_VERTICES:
            src = (OUT/'hlsl'/f'{name}.hlsl').read_text()
            assert path.with_suffix('.hlsl').read_text() == lower_game(particle_vertex(src, name), 'vs')
            assert glsl == path.with_suffix('.glsl').read_text() and raw.endswith(path.with_suffix('.dksh').read_bytes())
        if any(vs == program[0] for program in STATIC_DEPTH):
            assert (fields[3] >> 21) & 0xf == 0xf
        if vs == INSTANCE_HASH or any(p[0] == vs for p in LIGHT_PROGRAMS):
            # The CPU guard and the vertex shader must see the same registers.
            assert (fields[4] >> 7) & 0xff == 0xff
            assert vs in DIFFUSE_ONLY or fields[4] & (1 << 3)
            assert vs != INSTANCE_HASH or fields[3] & (1 << 32)
            if vs == INSTANCE_HASH:
                assert fields[3] & (1 << 16) and (fields[3] >> 43) & 15 == 15
                assert (fields[4] >> 36) & 0xff == 0xff
    if name in POST_FILTERS:
        transform, taps = POST_FILTERS[name]
        base = (OUT/'hlsl'/f'{name}.hlsl').read_text()
        assert path.with_suffix('.hlsl').read_text() == lower_game(transform(base), 'ps')
        assert glsl.count('texture(') == taps and glsl == path.with_suffix('.glsl').read_text()
        assert raw.endswith(path.with_suffix('.dksh').read_bytes())
    if name in PALETTE_PROGRAMS:
        base = lower_game((OUT/'hlsl'/f'{name}.hlsl').read_text(), 'ps')
        assert path.with_suffix('.hlsl').read_text() == palette_pixel(base, name)
        _, taps, products = PALETTE_PROGRAMS[name]
        assert glsl.count('texture(') == taps and glsl == path.with_suffix('.glsl').read_text()
        binary = path.with_suffix('.dksh').read_bytes()
        assert raw.endswith(binary)
        assert check_fmul_ftz(binary, name, separate=True) == products
    if name == COMPOSITE_PS:
        base = (OUT/'hlsl'/f'{name}.hlsl').read_text()
        assert path.with_suffix('.hlsl').read_text() == lower_game(composite_pixel(base), 'ps')
        assert glsl.count(' = texture(') == 1 and 'max(' not in glsl
        assert glsl == path.with_suffix('.glsl').read_text()
        assert raw.endswith(path.with_suffix('.dksh').read_bytes())
    if name in color_programs:
        key, field = color_programs[name]
        assert not any(fields[4:7]) and color_registers(glsl) == fields[3], name
        if pixel:
            assert color_registers(path.with_suffix('.alpha.glsl').read_text()) == fields[3]
        checks.add(f'static_assert(ng2::nx::ColorRegister::{key} == 0x{name[:16]}ULL);')
        checks.add(f'static_assert(ng2::nx::ColorRegister::{field} == {fields[3]:#x}ULL);')
    if pixel:
        check_inputs(glsl, name)
        if lo or mid or hi:
            raise ValueError(f'{name}: pixel shader fetch in compact path')
    compact = not (lo or mid or hi & 0x01ffffff) and bool(hi & 0x80000000)
    checks.add(f'static_assert(ng2::nx::SharedUpload::raw({vertex}) == {str(compact).lower()});')
    if pixel or compact:
        check_shared_reads(glsl, name, fetch=not pixel)
        check_raw_fetch((OUT/'hlsl'/f'{name}.hlsl').read_text(), name, hi)
        compact_count += 1
    floating = ', '.join(hex(f)+'ULL' for f in fields[3:7])
    cpp.append(f'  {{ 0x{name[:16]}ULL, 0, 0, {len(data)}, {len(raw)}, {mask}, '
               f'{{{vertex}}}, {{{floating}}}, {hex(fields[7])}, 0, 0, nullptr }},')
    data.extend(raw)
zstd = c.CDLL('libzstd.so.1')
zstd.ZSTD_compressBound.restype = c.c_size_t
zstd.ZSTD_compress.restype = c.c_size_t
buf = c.create_string_buffer(zstd.ZSTD_compressBound(len(data)))
size = zstd.ZSTD_compress(buf,len(buf),bytes(data),len(data),7)
assert not zstd.ZSTD_isError(size) and size <= len(buf)
packed = OUT/'ng2.dksh.zst'
packed.write_bytes(buf.raw[:size])
embed('g_compressedSpirvCache', packed)
# Alpha uses ID 0, value 2. Four particle programs can additionally set
# ID 1 to 1. Give plume the matching DKSH directly on an in-memory miss.
# Identical source text shares one record.
variants = {}
for name in ([row[0] for row in entries if row[0].endswith('_ps')] +
             [material_name(program) for program in MATERIAL_PIXELS]):
    path = OUT/'nx'/name
    text = alpha_source(path.with_suffix('.glsl').read_text())
    assert text == path.with_suffix('.alpha.glsl').read_text()
    check_inputs(text, name)
    check_shared_reads(text, name + '.alpha', fetch=False)
    dksh = path.with_suffix('.alpha.dksh').read_bytes()
    assert dksh.startswith(b'DKSH')
    assert variants.setdefault(source_key(text), dksh) == dksh
    if name in GREATER_NAMES:
        src = lower_game((OUT/'hlsl'/f'{name}.hlsl').read_text(), 'ps')
        assert path.with_suffix('.hlsl').read_text() == greater_pixel(src)
        special = alpha_source(path.with_suffix('.glsl').read_text(), greater=True)
        assert special == path.with_suffix('.greater.glsl').read_text()
        check_shared_reads(special, name + '.greater', fetch=False)
        dksh = path.with_suffix('.greater.dksh').read_bytes()
        assert dksh.startswith(b'DKSH')
        assert variants.setdefault(source_key(special), dksh) == dksh
table = bytearray()
code = bytearray()
for key, dksh in sorted(variants.items()):
    table.extend(struct.pack('<QII', key, len(code), len(dksh)))
    code.extend(dksh)
for symbol, contents in [('g_ng2AlphaTable', table), ('g_ng2AlphaCode', code)]:
    path = OUT/(symbol+'.bin')
    path.write_bytes(contents)
    embed(symbol, path)
cpp.append('};')
cpp.append('#include "packaging/switch/frame_bindings.h"')
cpp.append('#include "packaging/switch/native_bank.h"')
cpp.extend(sorted(checks))
cpp.append('#include "packaging/switch/material_pixel.h"')
for name, *_ in entries:
    if name.endswith('_ps'):
        cpp.append(f'static_assert(ng2::nx::AlphaGreater::supports(0x{name[:16]}ULL) == {str(name in GREATER_NAMES).lower()});')
print(f'{compact_count} base programs and all alpha variants verified for compact shared writes')
# Keep variants separate from the generic shader and the player's saved keys.
cpp.append('#include "packaging/switch/instance_vertex.h"')
for field, value in [('hash', INSTANCE_HASH), ('pixel', INSTANCE_PIXEL), ('mask', INSTANCE_MASK),
                     ('count', len(INSTANCE_BITS)), ('endian', INSTANCE_ENDIAN)]:
    cpp.append(f'static_assert(ng2::nx::InstanceVertex::{field} == {value:#x}ULL);')
source = (OUT/'nx'/f'{INSTANCE_VS}.hlsl').read_text()
cpp.append('static_assert(ng2::nx::InstanceVertex::matrixOffset == 112 * 16);')
cpp.append('static_assert(ng2::nx::InstanceVertex::vertexStride == 20);')
cpp.append('static_assert(ng2::nx::InstanceVertex::maxInstances == 512);')
cpp.append('static_assert(ng2::nx::InstanceVertex::uniformBytes(512) == 1648 * 16);')
for mode, table in INSTANCE_TABLES:
    instance_programs = []
    for i, bits in enumerate(instance_bits(mode)):
        path, raw = shader(instance_name(bits, mode))
        assert path.with_suffix('.hlsl').read_text() == instance_vertex(source, bits, mode)
        assert raw[16:].split(b'\n', 2)[1] == b'// banjo-dk ubo=5 ssbo=0 tex=0 texb= vin=0,1'
        symbol = f'{table}Code{i}'
        embed(symbol, path)
        cpp.append(f'extern const uint8_t {symbol}[];')
        cpp.append(f'static_assert(ng2::nx::InstanceVertex::bits[{INSTANCE_BITS.index(bits)}] == {bits:#x});')
        instance_programs.append(f'{{{symbol}, {len(raw)}}}')
    cpp.append('extern const ng2::nx::InstanceProgram ' + table + '[] = {' + ','.join(instance_programs) + '};')
lighting = []
for i, program in enumerate(LIGHT_PROGRAMS):
    stem = f'{program[0]:016x}_vs'
    source = (OUT/'nx'/f'{stem}.hlsl').read_text()
    pair = []
    for three in (False, True):
        path, raw = shader(lighting_name(program, three))
        assert path.with_suffix('.hlsl').read_text() == lighting_vertex(source, program, three)
        check_shared_reads(raw[16:16+struct.unpack_from('<I', raw, 8)[0]].decode(), stem)
        symbol = f'g_ng2LightingCode{i}_{int(three)}'
        embed(symbol, path)
        cpp.append(f'extern const uint8_t {symbol}[];')
        pair.append((symbol, len(raw)))
    lighting.append(pair)
lighting_table(cpp, lighting)


def embed_geometry(name, program, three, mode):
    path, raw = shader(name)
    base = (OUT/'nx'/f'{program[0]:016x}_vs.hlsl').read_text()
    assert path.with_suffix('.hlsl').read_text() == geometry_vertex(base, program, three, mode)
    check_geometry(raw[16:16+struct.unpack_from('<I', raw, 8)[0]].decode(), program, mode, three)
    embed(name, path)
    cpp.append(f'extern const uint8_t {name}[];')
    return name, len(raw)


geometry_table(cpp, embed_geometry)
materials = []
for i, program in enumerate(MATERIAL_PIXELS):
    name = material_name(program)
    path, raw = shader(name)
    base = OUT/'nx'/f'{program[1]:016x}_ps'
    assert path.with_suffix('.hlsl').read_text() == material_pixel(
        lower_game((OUT/'hlsl'/base.with_suffix('.hlsl').name).read_text(), 'ps'), program)
    text = raw[16:16+struct.unpack_from('<I', raw, 8)[0]].decode()
    assert text == path.with_suffix('.glsl').read_text()
    check_material_layout(program, text, base.with_suffix('.glsl').read_text())
    check_shared_reads(text, name, fetch=False)
    symbol = f'g_ng2MaterialCode{i}'
    embed(symbol, path)
    cpp.append(f'extern const uint8_t {symbol}[];')
    materials.append((symbol, len(raw)))
material_table(cpp, materials)
shadows = []
for i, (ps, intact) in enumerate(SHADOW_VARIANTS):
    path, raw = shader(shadow_name(ps, intact))
    check_shadow_blob(ps, raw, intact)
    symbol = f'g_ng2ShadowCode{i}'
    embed(symbol, path)
    cpp.append(f'extern const uint8_t {symbol}[];')
    shadows.append((symbol, len(raw)))
shadow_table(cpp, shadows)
tone = []
for i, name in enumerate(TONE_INPUTS):
    path, raw = shader('tone_' + name)
    check_tone_blob(name, raw)
    symbol = f'g_ng2ToneCode{i}'
    embed(symbol, path)
    cpp.append(f'extern const uint8_t {symbol}[];')
    tone.append((symbol, len(raw)))
tone_table(cpp, tone)
particles = []
for i, name in enumerate(PARTICLE_PROGRAMS):
    path, raw = shader('particle_' + name)
    check_particle_blob(name, raw)
    symbol = f'g_ng2ParticleCode{i}'
    embed(symbol, path)
    cpp.append(f'extern const uint8_t {symbol}[];')
    particles.append((symbol, len(raw)))
particle_table(cpp, particles)
unorm = []
for i, name in enumerate(UNORM_INPUTS):
    path, raw = shader('unorm_' + name)
    check_unorm_blob(name, raw)
    symbol = f'g_ng2UnormCode{i}'
    embed(symbol, path)
    cpp.append(f'extern const uint8_t {symbol}[];')
    unorm.append((symbol, len(raw)))
unorm_table(cpp, unorm)
cpp.append(f'extern const size_t g_ng2AlphaCount = {len(variants)};')
cpp.extend(['const int g_shaderCacheHasMasks = 1;',
            f'const size_t g_shaderCacheEntryCount = {len(entries)};',
            f'const size_t g_spirvCacheCompressedSize = {size};',
            f'const size_t g_spirvCacheDecompressedSize = {len(data)};'])
internal = sorted((ROOT/'src/gpu/shaders').glob('*.hlsl'))
for f in internal:
    path, raw = shader(f.stem)
    if f.stem.endswith('_gs'):
        check_inputs(raw[16:16+struct.unpack_from('<I', raw, 8)[0]].decode(), f.stem)
        if b'binding = 2,' in raw[16:16+struct.unpack_from('<I', raw, 8)[0]]:
            raise ValueError(f'{f.stem}: unexpected shared constants in geometry shader')
    embed('g_'+f.stem, path)
    cpp.append(f'extern const size_t g_{f.stem}_size = {len(raw)};')
(OUT/'ng2_cache.S').write_text('\n'.join(asm)+'\n')
(OUT/'ng2_cache.cpp').write_text('\n'.join(cpp)+'\n')
print(f'{len(entries)} shaders: {len(data)} -> {size} bytes, {len(variants)} alpha variants, {len(internal)} internal shaders')
