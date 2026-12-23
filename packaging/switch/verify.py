"""Structural checks of the actual homebrew executable, not a console test."""
from pathlib import Path
import ctypes as c
import os
import re
import struct
import subprocess
import sys
from shaders import alpha_source, source_key

root = Path(__file__).resolve().parents[2]
out = root / 'out/nx'
elf = out / 'switch/ng2-startup'
nm = Path(os.environ['DEVKITPRO']) / 'devkitA64/bin/aarch64-none-elf-nm'
subprocess.run([sys.executable, out/'ref/Lazarus/tools/check_switch_tls.py', elf], check=True)
assert not subprocess.check_output([nm, '-u', elf]).strip()
symbols = subprocess.check_output([nm, '-C', elf], text=True)
for sym in ['main','__libnx_exception_handler','sub_8366F4D0','__imp__sub_8366F4D0',
            'sub_8366FBC0', 'sub_823E8720', 'sub_83834818', 'RexSwitchPerfCount', 'RexSwitchPerfResolution',
            'sub_836FE9F8','sub_822F2E38','sub_822F0EF8','sub_83882778','sub_837EBBD0',
            'sub_82445080','sub_82412508','sub_82413B08','sub_8237C808','sub_83882878',
            'sub_837F11C8','sub_837F1918',
            'dkDeviceCreate','dkCmdBufDraw','dkCmdBufDrawIndexed','dkSwapchainCreate',
            'plume::CreateDeko3DInterface()', 'ng2::video::CreateHostDevice()']:
    assert f' T {sym}\n' in symbols, sym
assert 'plume::CreateVulkanInterface()' not in symbols
for method in ('Reserve', 'signaled_for'):
    assert f'rex::thread::PosixCondition<rex::thread::Semaphore>::{method}(' in symbols, method
nro = elf.with_suffix('.nro').read_bytes()
assert nro[16:20] == b'NRO0'
version = Path(__file__).with_name('VERSION').read_bytes().strip()
assert b'NG2 NX M4 - TU3, deko3d, 960x540, 60 Hz, v' + version in nro
assert b'NG2 NX FPS scene=' in nro, 'missing frame timing diagnostics'
assert b'perf.flag' in nro and b'switch_profile_report' in nro
calibration = re.search(rb'NG2 NX calibration format=2 source=\{\} build=([a-f0-9]{16}) ', nro)
assert calibration, 'missing CPU calibration header'
assert b'NG2 NX samples seq=' in nro and b'logic_ns,producer_ns,worker_ns,render_ns' in nro
for message in (b'NG2 NX intervals seq=', b'NG2 NX peak seq=', b'NG2 NX waits seq='):
    assert message in nro, message
assert b'over_budget=' in nro and b'max_ns=' in nro and b'peak_frame=' in nro
assert b'NG2 NX deko totals seq=' in nro
assert b'NG2 NX pipelines own=' in nro
assert b'NG2 NX: player hit target=' in nro and b'NG2 NX: scenario ' in nro
assert b'ring_reuses=' in nro and ' T ng2::nx::ReuseRenderRing(' in symbols
assert ' T ng2::dlc::InstallPackages(' in symbols and b'dlc_installed' in nro
assert b'switch.toml' in nro and b'NG2 NX: show_fps=' in nro
assert b'resolve_aliases=' in nro and ' T ng2::nx::ResolveReadAlias(' in symbols
assert b'sampled_alias_bytes=' in nro and ' T ng2::nx::ResolveSampleAlias(' in symbols
assert b'late_alias_bytes=' in nro and b'late_direct_bytes=' in nro
assert ' T ng2::nx::LateReadAlias(' in symbols and ' T RexGmShadowFor\n' in symbols
assert b'NG2 NX textures made=' in nro and 'ng2::video::OnTextureRelocated(' in symbols
assert b'/switch/ng2-runtime/ng2-startup.nro\0' in nro, 'missing default SD path'
end = struct.unpack_from('<I', nro, 24)[0]
assert nro[end:end+4] == b'ASET'
segments = struct.unpack_from('<6I', nro, 32)
assert all(x % 4096 == 0 for x in segments)
assert segments[0] == 0 and segments[1] == segments[2]
assert sum(segments[2:4]) == segments[4] and sum(segments[4:6]) == end
off, length = struct.unpack_from('<QQ', nro, end+8)
icon = Path(__file__).with_name('ng2.jpg').read_bytes()
assert length == len(icon) and nro[end+off:end+off+length] == icon, 'missing or incorrect NG2 icon'
off, length = struct.unpack_from('<QQ', nro, end+24)
assert length == 16384 and nro[end+off:end+off+length] == elf.with_suffix('.nacp').read_bytes()
assert b'NG2 Recompiled' in nro[end+off:end+off+length]
assert nro[end+off+0x3060:end+off+0x3070].split(b'\0', 1)[0] == version, 'NACP version mismatch'
def address(symbol):
    return int(next(line.split()[0] for line in symbols.splitlines() if line.endswith(' '+symbol)),16)
shaders = out / 'shaders'
compressed = (shaders/'ng2.dksh.zst').read_bytes()
start = address('g_compressedSpirvCache')
assert nro[start:start+len(compressed)] == compressed
zstd = c.CDLL('libzstd.so.1')
zstd.ZSTD_getFrameContentSize.restype = c.c_ulonglong
length = zstd.ZSTD_getFrameContentSize(compressed,len(compressed))
assert 0 < length < 512*1024*1024
unpacked = c.create_string_buffer(length)
zstd.ZSTD_decompress.restype = c.c_size_t
assert zstd.ZSTD_decompress(unpacked,length,compressed,len(compressed)) == length
data = unpacked.raw
pos = 0
entries = (shaders/'hlsl/entries.txt').read_text().splitlines()
assert len(entries) == 625
count = struct.unpack_from('<Q', nro, address('g_ng2AlphaCount'))[0]
table = address('g_ng2AlphaTable')
code = address('g_ng2AlphaCode')
keys = {}
for i in range(count):
    key, offset, size = struct.unpack_from('<QII', nro, table + 16*i)
    assert not keys or key > next(reversed(keys)), 'alpha table must be sorted'
    assert size > 0 and code + offset + size <= end
    keys[key] = nro[code+offset:code+offset+size]
    assert keys[key][:4] == b'DKSH'
by_stage = {'vs': set(), 'ps': set()}
alpha = set()
used_variants = set()
for line in entries:
    name = line.split()[0]
    path = shaders/'nx'/name
    stage = name[-2:]
    shader_id = int(name[:16], 16)
    by_stage[stage].add(shader_id)
    blob = path.with_suffix('.blob').read_bytes()
    assert data[pos:pos+len(blob)] == blob, name
    pos += len(blob)
    text = blob[16:16+struct.unpack_from('<I', blob, 8)[0]].decode()
    # Check the byte offsets plume reads from SharedConstants against the
    # actual texture and sampler pairs emitted by SPIRV-Cross.
    meta = dict(field.split('=', 1) for field in text.splitlines()[1].split()[2:])
    expected = []
    for binding, texture, sampler in re.findall(
            r'layout\(binding = (\d+)\) uniform \w*sampler\w* SPIRV_Cross_CombinednxTexture(\d+)'
            r'(?:nxSampler(\d+)|SPIRV_Cross_DummySampler);', text):
        slot = int(texture)
        assert int(binding) == len(expected) and 0 <= slot < 128, name
        assert not sampler or int(sampler) == slot % 32, name
        expected.append(f'{binding}:{4*slot}:{512+4*(slot%32)}')
    assert meta['texb'] == ','.join(expected) and len(expected) <= 32, name
    assert int(meta['tex']) == bool(expected)
    if stage == 'vs':
        assert meta['ubo'] == '5' and meta['ssbo'] == '8000', name
        assert 'vec4 regs[256];' in text, name
        assert 'SPIRV_CROSS_CONSTANT_ID_' not in text, name
        # The unflipped guest clip-space position goes straight to deko3d.
        assert 'gl_Position = param_var_oPos;' in text, name
    else:
        assert meta['ubo'] in ('4', '6') and meta['ssbo'] == '0', name
        if meta['ubo'] == '6':
            assert 'vec4 regs[224];' in text, name
        key = source_key(alpha_source(text))
        assert keys[key] == path.with_suffix('.alpha.dksh').read_bytes(), name
        used_variants.add(key)
        alpha.add(shader_id)
assert pos == length and len(alpha) == 214 and used_variants == keys.keys()
internal = list((root/'src/gpu/shaders').glob('*.hlsl'))
assert len(internal) == 11
for f in internal:
    start = address('g_'+f.stem)
    blob = (shaders/'nx'/(f.stem+'.blob')).read_bytes()
    assert nro[start:start+len(blob)] == blob, f.stem
    if f.stem == 'fullscreen_vs':
        text = blob[16:16+struct.unpack_from('<I', blob, 8)[0]].decode()
        assert re.search(r'(\w+)\.y = -\w+\.y;\s+gl_Position = \1;', text), 'fullscreen Y'
print(f'OK: {len(nro)} byte NRO, entry points, NG2 icon, NACP, deko3d, {len(entries)} game + {len(internal)} internal shaders, {count} alpha variants')

def check_keys(data, source):
    # PipelineKey in src/gpu/video.cpp.
    assert struct.unpack_from('<III', data) == (0x4E473250, 1, 96), source
    records = list(struct.iter_unpack('<QQ60xI16x', data[12:]))
    assert records, source
    for vs, ps, test in records:
        # MakeListedPipelines uses 1 for a null pixel stage (depth-only
        # rendering). There is still a real vertex shader to verify.
        assert vs in by_stage['vs'] and (ps == 1 or ps in by_stage['ps']), (hex(vs), hex(ps))
        assert test in (0, 1, 2) and (ps == 1 or not test or ps in alpha)
    print(f'{source}: {len(records)} pipelines covered by the NRO, '
          f'{sum(ps == 1 for _, ps, _ in records)} without a pixel shader, '
          f'{sum(ps != 1 and bool(test) for _, ps, test in records)} using alpha test')


seed = (root/'packaging/ng2-pipelines-seed.bin').read_bytes()
assert seed in nro, 'missing embedded pipeline list'
check_keys(seed, 'embedded seed')
# The console uses one sample. The seed has a few duplicate keys after
# converting the desktop MSAA field at byte offset 40.
formats = {0: 0, 10: 10, 20: 22, 29: 31, 33: 35, 34: 36}
keys = set()
for (row,) in struct.iter_unpack('<96s', seed[12:]):
    color_depth = struct.unpack_from('<5I', row, 20)
    native = struct.pack('<5I', *(formats[v] for v in color_depth))
    keys.add(row[:20] + native + struct.pack('<I', 1) + row[44:])
extras = [(0x731438F38B9C283A, 0xE466F6B7C7058F89, 6, 10, 35, 0x700766, 2),
          (0x341AC6AC336BE2A9, 0x7330F6BA70B8DA70, 13, 22, 0, 0x700760, 0)]
for vs, ps, primitive, color, depth, control, cull in extras:
    assert vs in by_stage['vs'] and ps in by_stage['ps']
    key = struct.pack('<QQ20I', vs, ps, primitive, color, 0, 0, 0, depth,
                      1, 0x10001, 0, 0, 0, 15, control, 0xFFFF00, cull, 0, 0, 0, 0, 0)
    assert key in nro and key not in keys, (hex(vs), hex(ps))
    keys.add(key)
expected = len(keys)
for run in sys.argv[1:]:
    path = Path(run)/'userdata/cache/ng2-pipelines.bin'
    log = (Path(run)/'ng2.log').read_text(errors='replace')
    if 'NG2 NX perf.flag enabled format=2 ' in log:
        from calibrate import read_capture
        capture = read_capture(Path(run)/'ng2.log')
        assert capture.meta['source'] == 'docker' and not capture.failures, run
        assert capture.meta['build'] == calibration[1].decode(), 'Docker and Switch source inputs differ'
        print(f'{run}: {len(capture.frames)} matched interval/sample pairs, build {capture.meta["build"]}')
    if 'NG2 NX pipelines own=' in log:
        assert f'own=0 embedded={expected} ready={expected} requested={expected} ' in log, run
        if not path.exists():
            print(f'{run}: all {expected} seed pipelines ready, no additional keys')
            continue
    check_keys(path.read_bytes(), run)
