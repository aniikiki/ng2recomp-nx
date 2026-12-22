"""Package validated DKSH and GLSL (for non-default specialization constants)."""
from pathlib import Path
import ctypes as c
import struct
from shaders import OUT, ROOT, STAGES, alpha_source, source_key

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
for name,*values in entries:
    path,raw = shader(name)
    mask,*fields = map(int, values)
    vertex = ', '.join(hex(f) for f in fields[:3])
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
# The only non-default variant requested by MakePipeline is alpha test
# (constant 0, value 2). Give plume the compiled DKSH directly on a miss
# in its in-memory pipeline cache. Identical source text shares a record.
variants = {}
for name, *_ in entries:
    if not name.endswith('_ps'):
        continue
    path = OUT/'nx'/name
    text = alpha_source(path.with_suffix('.glsl').read_text())
    assert text == path.with_suffix('.alpha.glsl').read_text()
    dksh = path.with_suffix('.alpha.dksh').read_bytes()
    assert dksh.startswith(b'DKSH')
    assert variants.setdefault(source_key(text), dksh) == dksh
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
cpp.append(f'extern const size_t g_ng2AlphaCount = {len(variants)};')
cpp.extend(['const int g_shaderCacheHasMasks = 1;',
            f'const size_t g_shaderCacheEntryCount = {len(entries)};',
            f'const size_t g_spirvCacheCompressedSize = {size};',
            f'const size_t g_spirvCacheDecompressedSize = {len(data)};'])
internal = sorted((ROOT/'src/gpu/shaders').glob('*.hlsl'))
for f in internal:
    path, raw = shader(f.stem)
    embed('g_'+f.stem, path)
    cpp.append(f'extern const size_t g_{f.stem}_size = {len(raw)};')
(OUT/'ng2_cache.S').write_text('\n'.join(asm)+'\n')
(OUT/'ng2_cache.cpp').write_text('\n'.join(cpp)+'\n')
print(f'{len(entries)} shaders: {len(data)} -> {size} bytes, {len(variants)} alpha variants, {len(internal)} internal shaders')
