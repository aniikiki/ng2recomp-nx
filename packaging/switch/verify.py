"""Structural checks of the actual homebrew executable, not a console test."""
from pathlib import Path
import ctypes as c
import os
import re
import struct
import subprocess
import sys
from native_vmx import LOCAL_MOTION, REGISTER_CALLS, REGISTER_GROUPS, REGISTER_LEAVES
from shaders import instance_name, instance_bits, INSTANCE_TABLES, InstanceFog, geometry_modes, instance_vertex, VertexMode
from shaders import alpha_source, source_key, INSTANCE_BITS, INSTANCE_VS, INSTANCE_HASH
from shaders import GAME_OUTPUTS, INSTANCE_OUTPUTS, check_inputs
from shaders import LIGHT_PROGRAMS, LIGHT_OUTPUTS, check_shared_reads, lighting_name, lighting_vertex
from shaders import TONE_INPUTS, check_tone_blob
from shaders import PARTICLE_PROGRAMS, check_particle_blob
from shaders import UNORM_INPUTS, check_unorm_blob
from shaders import SHADOW_VARIANTS, shadow_name, check_shadow_blob
from shaders import MATERIAL_PIXELS, material_name, material_pixel, check_material_layout, POST_VS, FADE_VS
from shaders import GREATER_NAMES, greater_pixel, FOG_VERTICES, particle_vertex
from shaders import OUT, SCENE_PIXELS, scene_pixel, lower_game, POST_FILTERS
from shaders import DUAL_UV, DUAL_PIXELS, check_fmul_ftz
from shaders import PALETTE_PROGRAMS, palette_pixel
from shaders import COMPOSITE_PS, GEOMETRY, SKIN_DEPTH, STATIC_DEPTH, COLOR_STRIPS, LIGHT_ALTERNATES, check_geometry, geometry_name, geometry_vertex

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
            'sub_82445080','sub_82412508','sub_82413B08','sub_8237C808','sub_83882878','sub_838828E0',
            'sub_822F3A98','sub_8235E1A0','sub_837F11C8','sub_837F1918', 'sub_837F22B8', 'sub_837F38D8',
            'sub_837E3FD0','sub_837E4278','sub_837E4618', 'ng2::rebind::ApplyPad()',
            'sub_82411598', 'sub_836DC4F0', 'sub_823A29D0', 'sub_836D1E78', 'sub_83694680',
            'dkDeviceCreate','dkCmdBufDraw','dkCmdBufDrawIndexed','dkCmdBufDrawIndexedIndirect','dkSwapchainCreate',
            'dkSwapchainAcquireImage','dkCmdBufWaitFence',
            'plume::CreateDeko3DInterface()', 'ng2::video::CreateHostDevice()']:
    assert f' T {sym}\n' in symbols, sym
assert 'plume::CreateVulkanInterface()' not in symbols
for addr in ('83759978', '83760980', '83761EA8', '83762290', '82333C20', '823280B0',
             '8377ACE0', '83751980', '83751AD0', '83751E00', '823C0F10',
             '83811270', '83811598', '838118B0', '83811BD8', '83811E18', '83812040',
             '823B8528', '823BC280', '824C1828', '8380D048', '83979B70', '83979FF8', '8397A0A0', '8377E890', '8377EAC8'):
    for prefix in ('', '__imp__'):
        assert f' T {prefix}sub_{addr}\n' in symbols, (prefix, addr)
# NativeEnabled() is constant on Switch. Unused original guest bodies
# can be discarded. Check the linked replacements and their operations.
scene = (elf.parent / 'visibility.cpp').read_text()
stage = scene.split('struct StageBank', 1)[1].split('REX_EXTERN(sub_837E4278)', 1)[0]
assert len(re.findall(r'stage_[A-F0-9]{8}\(ctx, bank, base\);', stage)) == 5
for addr in ('837E0E38', '83759978'):
    assert stage.count(f'bank.save(ctx); sub_{addr}(ctx, base); bank.load(ctx);') == 1
assert stage.count('ng2::nx::StageTexture update;') == 1
assert stage.count('ng2::nx::BindCheck(word);') == 1
stream = scene.split('struct StreamBank', 1)[1].split('REX_EXTERN(sub_837E4618)', 1)[0]
for addr in ('8375C6D0', '8375C878'):
    assert stream.count(f'stream_{addr}(ctx, bank, base);') == 1
assert stream.count('bank.save(ctx); sub_837645C8(ctx, base); bank.load(ctx);') == 2
assert stream.count('bank.save(ctx); sub_83762290(ctx, base); bank.load(ctx);') == 1
motion_ops = {'8233D3F8': (6, 3, 0), '82473628': (2, 2, 0), '82857FE8': (3, 1, 0),
              '837EDDE8': (2, 2, 0), '837EF210': (6, 2, 0), '83810208': (0, 0, 3)}
assert motion_ops.keys() == LOCAL_MOTION.keys()
assert not LOCAL_MOTION.keys() & REGISTER_LEAVES.keys()
for addr in LOCAL_MOTION.keys() | REGISTER_LEAVES.keys():
    assert f' T sub_{addr}\n' in symbols, addr
    leaf = scene.split(f'REX_EXTERN(sub_{addr}) {{', 1)[1].split('#endif', 1)[0]
    init, tail = leaf.split('[&]() {\n')
    code, save = tail.split('\n}();\n')
    assert tuple(code.count(f'ng2::nx::{op}(') for op in
                 ('MatrixRow', 'DotPair', 'BlendVector')) == motion_ops.get(addr, (0, 0, 0)), addr
    regs = set(re.findall(r'\bloc([rvf]\d+)\b', code))
    assert regs and not re.search(r'\bctx\.[rvf]\d+\b', code), addr
    for reg in regs:
        assert f'auto loc{reg} = ctx.{reg};' in init and f'ctx.{reg} = loc{reg};' in save, (addr, reg)
assert not REGISTER_CALLS.keys() & (LOCAL_MOTION.keys() | REGISTER_LEAVES.keys())
for addr, (child, _) in REGISTER_CALLS.items():
    assert f' T sub_{addr}\n' in symbols, addr
    body = scene.split(f'REX_EXTERN(sub_{addr}) {{', 1)[1].split('#endif', 1)[0]
    init, rest = body.split('auto flush = [&]{\n')
    save, rest = rest.split('\n};\n', 1)
    before, after = rest.split(f'flush();\nsub_{child}(ctx, base);')
    assert not re.search(r'\bctx\.[rvf]\d+\b', before) and not re.search(r'\bloc[rvf]\d+\b', after), addr
    assert before.count('return;') == before.count('{ flush(); return; }'), addr
    for reg in set(re.findall(r'\bloc([rvf]\d+)\b', before)):
        assert f'auto loc{reg} = ctx.{reg};' in init and f'ctx.{reg} = loc{reg};' in save, (addr, reg)
assert not REGISTER_GROUPS.keys() & (LOCAL_MOTION.keys() | REGISTER_LEAVES.keys() | REGISTER_CALLS.keys())
for addr, (count, _) in REGISTER_GROUPS.items():
    assert f' T sub_{addr}\n' in symbols, addr
    body = scene.split(f'REX_EXTERN(sub_{addr}) {{', 1)[1].split('#endif', 1)[0]
    init, rest = body.split('auto publish = [&]{\n')
    # The pinned scope walk inlines its sole child. It still publishes
    # every output at function exit, including the previous r9/r10.
    fused = addr == '82444308'
    attribute = '[[maybe_unused]] ' if fused else ''
    save, rest = rest.split(f'\n}};\n{attribute}auto reload = [&]{{\n')
    reloads, rest = rest.split('\n};\n[&]{\n')
    inner, end = rest.split('\n}();\npublish();\n')
    if fused:
        assert count == 1 and '82444148' in REGISTER_LEAVES
        assert 'uint32_t(ctx.lr) == 0x82443eacu' in init
        assert '(ctx.r3.u32 - 0x84168b00u) % 0x20cu == 0' in init
        assert '(ctx.r3.u32 - 0x84168b00u) / 0x20cu < REX_LOAD_U32(0x85028910u)' in init
        assert 'if (!locr6.u32 && op - 0x8006u <= 2u) goto loc_82444408;' in inner
        assert 'locr3.u64 = word == 0x800fu;' in inner
        assert 'if (!locr9.u32 && ((word & 0x4000u) || word == 0x8005u))' in inner
        assert inner.count('REX_STORE_U32(locr8.u32 + 20, r11.u32);') == 4
        assert inner.count('ng2::nx::MarkGuestStore(base, locr8.u32 + 20);') == 4
        count = 0
    calls = r'\bsub_[0-9A-F]{8}\(ctx, base\);'
    assert len(re.findall(calls, inner)) == count, addr
    assert len(re.findall(r'{ publish\(\); ' + calls + r' reload\(\); }', inner)) == count, addr
    assert not re.search(r'\bctx\.[rfv]\d+\b', inner), addr
    for reg in set(re.findall(r'\bloc([rfv]\d+)\b', inner)):
        assert f'auto loc{reg} = ctx.{reg};' in init, (addr, reg)
        assert f'ctx.{reg} = loc{reg};' in save and f'loc{reg} = ctx.{reg};' in reloads, (addr, reg)
for addr, rows, blends in [('837F22B8', 14, 6), ('837F38D8', 1, 8), ('8235E1A0', 2, 0)]:
    body = scene.split(f'REX_EXTERN(sub_{addr}) {{', 1)[1].split('#endif', 1)[0]
    assert body.count('ng2::nx::MatrixRow(') == rows and body.count('ng2::nx::BlendVector(') == blends
assert scene.count('batch.placement(') == 1 and scene.count('batch.begin(') == 1
for addr, full, scalar in [('837F11C8', 8, 27), ('837F1918', 0, 20)]:
    body = scene.split(f'static REX_FUNC(local_sub_{addr}) {{', 1)[1].split(f'REX_EXTERN(sub_{addr})', 1)[0]
    assert body.count('scratch.LoadLeft<') == full
    assert body.count('vdupq_n_u32(scratch.words[') == scalar
    assert body.count('VisibilityScratch::regularInputs(') == 1
    assert body.count('vld1q_u8(sourceMatrix') == 4
    assert body.count('uint32x4_t{~0u, 0, 0, 0}') == 1
    assert 'sp >= 0x85a90400u' in body
    if addr == '837F11C8':
        assert body.count('vdivq_f32(vdupq_n_f32(1.f), vsqrtq_f32(len))') == 1
        assert body.count('saveRow.template operator()') == 4
        assert body.count('const auto len = vpaddq_f32(xy, zw)') == 1
    else:
        assert body.count('ng2::nx::DotRows(') == 2
        assert all(body.count(f'store({offset},') == 1 for offset in range(144, 256, 16))
    assert f' T __imp__sub_{addr}\n' in symbols
assert scene.count('ng2::nx::DotPair(') == 51 + sum(pairs for _, pairs, _ in motion_ops.values())
segments = scene.split('auto segment = [&]() __attribute__((always_inline)) {')[1:]
assert len(segments) == 2
for code in segments:
    helper = code.split('\n  };', 1)[0]
    assert helper.count('simde_mm_xor_ps(') == 2 and 'BlendVector(' not in helper
    assert 'ng2::nx::Compared("segment", checks,' in code
assert scene.count('ng2::nx::ResetRenderPool(') == 3
assert ' T sub_82346CC8\n' in symbols
assert scene.count('!advance_effect(ctx, base, sp, r29.u32, r28.u32, step, tick)') == 1
assert scene.count('effect_events(ctx, base);') == 1
assert scene.count('previous_miss && try_next_light(ctx, base, sphere, r31, previous_miss)') == 2
assert scene.count('query_light_area(ctx, base, childSphere);') == 1
assert scene.count('childWords = {r26.u64, r25.u64};') == 1
assert scene.count('bank.v0 = distance;') == 1
assert scene.count('bank.distanceReady && !vmaxvq_u32(vsetq_lane_u32(0, different, 0))') == 1
for addr, count in [('82328D98', 1), ('82327B88', 2), ('8231F8C8', 1)]:
    assert scene.count(f'light_{addr}(ctx, bank, base);') == count
for vector in (12, 8, 5, 9):
    for prefix in ('bank.', 'local_'):
        assert f'{prefix}v{vector}.u8, simde_mm_set_epi32(0, 0, 0, -1)' in scene
for addr in ('82327CA8', '8231F998', '82327E18', '8231E2C0', '83979B70'):
    assert scene.count(f'bank.save(ctx); sub_{addr}(ctx, base); bank.load(ctx);') == 1
assert scene.count('ng2::nx::renderPool.claim(ctx.r3.u32);') == 1
assert scene.count('ng2::nx::renderPool.begin(ctx.r10.u32)') == 3
assert ' T nx_sub_837548F0\n' in symbols
assert scene.count('ng2::nx::PublishRenderRows(ctx, base, r28.u32);') == 3
assert scene.count('axis_polynomial(ctx, bank, base);') == 3
for addr in ('822F6410', '822F64C0', '822F6570'):
    assert f' T sub_{addr}\n' in symbols, addr
    assert f'__imp__sub_{addr}(ctx, base);' in scene
for addr in ('822F0758', '822F07C8', '822F09D8', '82324AD0', '82328D98', '82327B88', '8231D720', '8232AB30', '822F4508'):
    assert f' T sub_{addr}\n' in symbols, addr
for addr in ('822F2750', '822F2870', '822F27B8'):
    assert f' T sub_{addr}\n' in symbols, addr
    body = scene.split(f'REX_EXTERN(sub_{addr}) {{', 1)[1].split('\n}', 1)[0]
    assert 'REX_CHECK_GLOBAL_LOCK()' not in body
    assert body.count('REX_ENTER_GLOBAL_LOCK()') == body.count('REX_LEAVE_GLOBAL_LOCK()') == 1
    assert body.count('compare_exchange_strong') == 1
assert ' T nx_sub_822F3A98\n' in symbols
publish = scene.split('REX_EXTERN(nx_sub_822F3A98) {', 1)[1].split('\n}', 1)[0]
assert publish.count('Ng2NxNotifyFrameReady();') == 1
assert publish.index('__ATOMIC_RELEASE') < publish.index('Ng2NxNotifyFrameReady();')
for addr, count in (('822F15F8', 4), ('8366C270', 1), ('83672EE8', 1)):
    assert f' T sub_{addr}\n' in symbols
    code = scene.split(f'REX_EXTERN(sub_{addr}) {{', 1)[1].split('\n}', 1)[0]
    assert code.count('__ATOMIC_RELEASE') == code.count('Ng2NxNotifyFrameReady();') == count
for addr in ('823FD810', '8247DAC8', '82482F80', '8371A9A0', '8371EE68', '83716C68'):
    assert f' T nx_sub_{addr}\n' in symbols, addr
for method in ('Reserve', 'signaled_for'):
    assert f'rex::thread::PosixCondition<rex::thread::Semaphore>::{method}(' in symbols, method
nro = elf.with_suffix('.nro').read_bytes()
assert nro[16:20] == b'NRO0'
for required in (b'NG2 NX action ninpo_spend tick=', b'izuna_candidate', b'NG2 NX fx groups=',
                 b'NG2 NX scenery first=', b'NG2 NX coverage attempt_kind_path_ps_ns_samples=',
                 b'NG2 NX strip_blocks first=', b'NG2 NX modulate first=', b'NG2 NX prologue first=',
                 b'NG2 NX rest_ranges first=', b'mesh_reused_bytes={}',
                 b'NG2 NX readback overlap first=', b'NG2 NX rest first=', b'NG2 NX rigid first=', b'NG2 NX pieces first=', b'NG2 NX settled first=',
                 b'NG2 NX brightness first=', b'NG2 NX casters first=', b'NG2 NX debris first=', b'NG2 NX clip first=', b'NG2 NX copy first=',
                 b'NG2 NX archive hit offset=', b'NG2 NX async completed=', b'NG2 NX placement first=', b'NG2 NX handoff first=', b'NG2 NX validation first=', b'NG2 NX jobs first=',
                 b'NG2 NX late first=', b'palette_ns={} upload_ns={}',
                 b'NG2 NX milestones attempt_ns=', b'NG2 NX streaming first=', b'diff_ns={} cleanup_ns={}',
                 b'NG2 NX dispatch v1=', b'NG2 NX delivery attempt_ns=', b'NG2 NX route tick_stage_xyz=',
                 b'NG2 NX blocks first=', b'only80={}', b'NG2 NX opening tick=', b'NG2 NX opening renders ticks=',
                 b'NG2 NX streams first=', b'NG2 NX opening phase near=',
                 b'NG2 NX kick tick_ns=', b'NG2 NX picture attempt_ns=', b'NG2 NX cadence attempt_ns=',
                 b'NG2 NX producer first=', b'NG2 NX draw_cost attempt=',
                 b'NG2 NX skin cache first=', b'NG2 NX mission pack made=',
                 b'NG2 NX remains attempt_path_ps_ns=', b'NG2 NX lighting first=',
                 b'uncompressed.flag', b'NG2 NX resident read offset=', b'NG2 NX draws skin_mesh_blend_other=',
                 b'pyramid_cuts={}', b'rgb_swaps={}', b'particle_greater={}', b'directional_used={}', b'point_none={}', b'point_one={}', b'point_dark={}', b'curve_used={}', b'color_unorm={}', b'detail_unorm={}', b'shadow_unorm={}', b'shadow_used={}', b'joint_intact={}', b'bump_used={}',
                 b'instance_light_used={}', b'instance_points={}', b'instance_curve={}', b'tail_shadow={}', b'small_swaps={}',
                 b'particle_ramp={}', b'depth_replaced={}', b'depth_restored={}',
                 b'detail_pairs={}', b'detail_fallbacks={}', b'direct_depth={}', b'focus_depth={}', b'shadow_replaced={}', b'shadow_restored={}',
                 b'nozcull.flag', b'intact_casters={}', b'solid_filters={}', b'focus_overwrites={}',
                 b'focus_exports={}', b'focus_mirrors={}', b'focus_hits={}',
                 b'equal_moments={}', b'reused_points={}', b'short_curve_inputs={}', b'dual_fog_inputs={}', b'dual_projected_inputs={}', b'middle_uv_inputs={}', b'middle_color_inputs={}', b'gray_inputs={}', b'native_uv_inputs={}', b'native_uv_written={}', b'native_uv_draws={}',
                 b'focus_tests={}', b'focus_used={}', b'point_scans={}', b'point_refined={}',
                 b'view_zero={}', b'view_pair={}', b'view_many={}', b'shared_detail_inputs={}'):
    assert required in nro, required
assert b'NG2 NX resident verified' not in nro and b'NXREADY' not in nro
for test_control in (b'NG2_NX_NATIVE', b'NG2_NX_VERIFY_STATIC', b'NG2 NX native verified', b'NG2 NX: guest face='):
    assert test_control not in nro, test_control
version = os.environ.get('NG2_NX_PENDING_VERSION', Path(__file__).with_name('VERSION').read_text().strip()).encode()
assert b'NG2 NX M4 - TU3, deko3d, 960x540, 60 Hz, v' + version in nro
assert b'NG2 NX FPS scene=' in nro, 'missing frame timing diagnostics'
assert b'perf.flag' in nro and b'switch_profile_report' in nro
calibration = re.search(rb'NG2 NX calibration format=2 source=\{\} build=([a-f0-9]{16}) ', nro)
assert calibration, 'missing CPU calibration header'
assert b'NG2 NX samples seq=' in nro and b'logic_ns,producer_ns,worker_ns,render_ns' in nro
assert b'scene_policy=full shadow_policy=steady' in nro and b'dk_compiles,tu3_scene' in nro
for message in (b'NG2 NX intervals seq=', b'NG2 NX peak seq=', b'NG2 NX waits seq='):
    assert message in nro, message
assert b'over_budget=' in nro and b'max_ns=' in nro and b'peak_frame=' in nro
assert b'NG2 NX deko totals seq=' in nro
assert ' T ng2::nx::ConfigureAppCores()' in symbols
assert 'ng2_nx_log_writer' not in symbols and 'ConfigureDrawAffinity' not in symbols
assert b'NG2 NX application_affinity process=' in nro and b'NG2 NX cpu_residency role=' in nro
assert b'core3-log.flag' not in nro and b'switch_xma_core_mask' in nro
# A wrapper symbol alone does not prove newlib used it before threadStart.
objdump = nm.with_name('aarch64-none-elf-objdump')
create = subprocess.check_output([objdump, '-d', '--disassemble=__syscall_thread_create', elf], text=True)
assert 0 < create.index('<__wrap_svcSetThreadCoreMask>') < create.index('<threadStart>')
assert '<svcSetThreadCoreMask>' not in create
assert b'instance_templates={} hardware_instances={}' in nro
assert b'index_reused_bytes={}' in nro and b'budget_ns={}' in nro
assert b'fetches={} fetch_hits={} sampler_hits={}' in nro
assert b'readback_copies={} readback_groups={} readback_cuts={} readback_early={}' in nro
assert b'instance_indices={} instance_eligible={} instance_used={}' in nro
assert b'matrix_bound_bytes={} matrix_copy_bytes={}' in nro
assert b'tested_instances={} hidden_instances={} hidden_indices={}' in nro
assert b'mesh_copy_bytes={} mesh_draws={}' in nro
assert b'indirect_draws={} compacted_instances={} compacted_indices={}' in nro
assert b'game_draws={} binding_reuses={}' in nro
assert b'shared_uploads={} shared_compact={} uniform_subset_vs={} uniform_subset_ps={}' in nro
assert b'lighting_three={} lighting_three_inputs={}' in nro
assert b'lighting_three_inputs={} shared_reuse={}' in nro
assert b'material_draws={} material_hits={} packed_colors={}' in nro
assert b'sampler_queries={} sampler_shared={}' in nro
assert b'layout_queries={} layout_hits={}' in nro
assert b'shader_queries={} shader_hits={} shader_requests={} shader_reused={}' in nro
assert b'lighting_draws={} lighting_hits={} lighting_inputs={} lighting_used={}' in nro
assert b'NG2 NX tail attempt_ns=' in nro
assert b'NG2 NX pipelines own=' in nro
assert b'NG2 NX: player hit target=' in nro and b'NG2 NX: scenario ' in nro
assert b'ring_reuses=' in nro and ' T ng2::nx::ReuseRenderRing(' in symbols
assert ' T ng2::dlc::InstallPackages(' in symbols and b'dlc_installed' in nro
assert b'switch.toml' in nro and b'NG2 NX: show_fps=' in nro
assert b'resolve_aliases=' in nro and ' T ng2::nx::ResolveReadAlias(' in symbols
assert b'sampled_batches=' in nro and ' T RexGmReadOnlyBatch\n' in symbols
assert b'sampled_alias_bytes=' in nro and ' T ng2::nx::ResolveSampleAlias(' in symbols
assert b'late_alias_bytes=' in nro and b'late_direct_bytes=' in nro
assert ' T ng2::nx::LateReadAlias(' in symbols and ' T RexGmShadowFor\n' in symbols
assert ' T RexGmReadOnlyAlias\n' in symbols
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
def output_locations(glsl):
    return {int(i) for i in re.findall(r'layout\(location = (\d+)\) out vec4 out_var_', glsl)}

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
    if name in FOG_VERTICES:
        src = (OUT/'hlsl'/f'{name}.hlsl').read_text()
        assert (OUT/'nx'/f'{name}.hlsl').read_text() == lower_game(particle_vertex(src, name), 'vs')
    if name in SCENE_PIXELS:
        assert (OUT/'nx'/f'{name}.hlsl').read_text() == lower_game(scene_pixel((OUT/'hlsl'/f'{name}.hlsl').read_text()), 'ps')
    if name in POST_FILTERS:
        transform, taps = POST_FILTERS[name]
        assert expected == ['0:0:512'] and text.count('texture(') == taps and 'discard;' in text
        base = (OUT/'hlsl'/f'{name}.hlsl').read_text()
        assert (OUT/'nx'/f'{name}.hlsl').read_text() == lower_game(transform(base), 'ps')
    if name == COMPOSITE_PS:
        assert expected == ['0:0:512'] and text.count(' = texture(') == 1
        assert 'max(' not in text and 'isnan(' not in text and 'discard;' in text
    if stage == 'vs':
        assert output_locations(text) == GAME_OUTPUTS, name
        assert meta['ubo'] == '5' and meta['ssbo'] == '8000', name
        assert 'vec4 regs[256];' in text, name
        assert 'SPIRV_CROSS_CONSTANT_ID_' not in text, name
        # The unflipped guest clip-space position goes straight to deko3d.
        assert 'gl_Position = param_var_oPos;' in text, name
    else:
        check_inputs(text, name)
        check_shared_reads(text, name, fetch=False)
        assert meta['ubo'] in ('4', '6') and meta['ssbo'] == '0', name
        if meta['ubo'] == '6':
            assert 'vec4 regs[224];' in text, name
        key = source_key(alpha_source(text))
        assert keys[key] == path.with_suffix('.alpha.dksh').read_bytes(), name
        if name in PALETTE_PROGRAMS:
            src = lower_game((OUT/'hlsl'/f'{name}.hlsl').read_text(), 'ps')
            assert path.with_suffix('.hlsl').read_text() == palette_pixel(src, name)
            _, taps, products = PALETTE_PROGRAMS[name]
            assert text.count('texture(') == taps
            for raw in (blob[16 + len(text.encode()):], keys[key]):
                assert check_fmul_ftz(raw, name, separate=True) == products
        used_variants.add(key)
        if name in GREATER_NAMES:
            src = lower_game((OUT/'hlsl'/f'{name}.hlsl').read_text(), 'ps')
            assert path.with_suffix('.hlsl').read_text() == greater_pixel(src)
            fast = alpha_source(text, greater=True)
            assert fast == path.with_suffix('.greater.glsl').read_text()
            check_shared_reads(fast, name + '.greater', fetch=False)
            fast_key = source_key(fast)
            assert keys[fast_key] == path.with_suffix('.greater.dksh').read_bytes()
            assert keys[fast_key] != keys[key]
            used_variants.add(fast_key)
        else:
            assert '#define SPIRV_CROSS_CONSTANT_ID_1 ' not in text
        alpha.add(shader_id)
assert pos == length and len(alpha) == 214
for i, program in enumerate(MATERIAL_PIXELS):
    vs, ps, _ = program
    assert vs in by_stage['vs'] and ps in alpha
    name = material_name(program)
    base = shaders/'nx'/f'{ps:016x}_ps'
    path = shaders/'nx'/name
    blob = path.with_suffix('.blob').read_bytes()
    start = address(f'g_ng2MaterialCode{i}')
    assert nro[start:start+len(blob)] == blob, name
    magic, stage, size, code_size = struct.unpack_from('<4I', blob)
    assert magic == 0x334b4442 and stage == 4 and len(blob) == 16 + size + code_size
    assert blob[16+size:20+size] == b'DKSH'
    text = blob[16:16+size].decode()
    assert text == path.with_suffix('.glsl').read_text()
    assert path.with_suffix('.hlsl').read_text() == material_pixel(
        lower_game((OUT/'hlsl'/base.with_suffix('.hlsl').name).read_text(), 'ps'), program)
    check_material_layout(program, text, base.with_suffix('.glsl').read_text())
    check_inputs(text, name)
    check_shared_reads(text, name, fetch=False)
    key = source_key(alpha_source(text))
    assert keys[key] == path.with_suffix('.alpha.dksh').read_bytes()
    used_variants.add(key)
assert used_variants == keys.keys()
print(f'{len(MATERIAL_PIXELS)} guarded pixel programs with alpha variants, original pixel shaders retained')
for i, (ps, intact) in enumerate(SHADOW_VARIANTS):
    assert ps in alpha
    blob = (shaders/'nx'/shadow_name(ps, intact)).with_suffix('.blob').read_bytes()
    start = address(f'g_ng2ShadowCode{i}')
    assert nro[start:start+len(blob)] == blob, shadow_name(ps, intact)
    check_shadow_blob(ps, blob, intact)
print(f'{len(SHADOW_VARIANTS)} guarded shadow programs with full texture bindings')
for i, name in enumerate(TONE_INPUTS):
    blob = (shaders/'nx'/('tone_' + name)).with_suffix('.blob').read_bytes()
    start = address(f'g_ng2ToneCode{i}')
    assert nro[start:start+len(blob)] == blob, name
    check_tone_blob(name, blob)
print('Checked flat exposure pair, source slots and embedded DKSH')
for i, name in enumerate(PARTICLE_PROGRAMS):
    blob = (shaders/'nx'/('particle_' + name + '.blob')).read_bytes()
    start = address(f'g_ng2ParticleCode{i}')
    assert nro[start:start+len(blob)] == blob, name
    check_particle_blob(name, blob)
print('Checked world-particle transforms, strip fog selection and alpha threshold in DKSH')
for i, name in enumerate(UNORM_INPUTS):
    blob = (shaders/'nx'/('unorm_' + name + '.blob')).read_bytes()
    start = address(f'g_ng2UnormCode{i}')
    assert nro[start:start+len(blob)] == blob, name
    check_unorm_blob(name, blob)
print('Checked UNORM color products, input locations and embedded code')
def fragment_resources(name):
    # DKSH program header, not a count of registers in the HLSL source.
    binary = (shaders/'nx'/f'{name}_ps.dksh').read_bytes()
    magic, _, _, size, offset, count = struct.unpack_from('<4s5I', binary)
    stage, _, regs, _, _, scratch = struct.unpack_from('<6I', binary, offset)
    assert magic == b'DKSH' and count == stage == 1 and regs, name
    return regs, scratch, size

base = fragment_resources('shadow_6b73ef334f5b4ae3')
compact = fragment_resources('unorm_6b73ef334f5b4ae3')
assert all(x <= y for x, y in zip(compact, base)), (compact, base)
print(f'Checked opaque scene receiver resources {base} -> {compact}')
for ps in ('3a55802bc9c3d94f', '5d68da19b900e295', '7f43728b7abae8fc', 'c977b75fe38d1382'):
    # Compare each full-lighting pixel route against its own fallback.
    # The detail pair keeps its regular material for this lighting mode.
    routes = [(ps, f'shadow_{ps}'), (ps, f'intact_shadow_{ps}')]
    if ps != '3a55802bc9c3d94f':
        routes.append((f'material_{ps}', f'unorm_{ps}'))
    if ps in ('7f43728b7abae8fc', 'c977b75fe38d1382'):
        routes.append((f'material_{ps}', f'unorm_{ps}_intact'))
    for base, variant in routes:
        reference, actual = fragment_resources(base), fragment_resources(variant)
        assert all(x <= y for x, y in zip(actual, reference)), (variant, actual, base, reference)
print('Checked full-lighting skin fragment GPRs, per-warp scratch and code size')
generic = (shaders/'nx'/f'{INSTANCE_VS}.glsl').read_text()
assert generic.splitlines()[1] == '// banjo-dk ubo=5 ssbo=8000 tex=0 texb= vin='
for mode, table in INSTANCE_TABLES:
    for i, bits in enumerate(instance_bits(mode)):
        start = address(f'{table}Code{i}')
        name = instance_name(bits, mode)
        src = (shaders/'nx'/f'{INSTANCE_VS}.hlsl').read_text()
        assert instance_vertex(src, bits, mode) == (shaders/'nx'/f'{name}.hlsl').read_text()
        blob = (shaders/'nx'/f'{name}.blob').read_bytes()
        assert nro[start:start+len(blob)] == blob, name
        magic, stage, size, code_size = struct.unpack_from('<4I', blob)
        assert magic == 0x334b4442 and stage == 0 and len(blob) == 16 + size + code_size
        assert blob[16+size:20+size] == b'DKSH'
        text = blob[16:16+size].decode()
        assert output_locations(text) == (INSTANCE_OUTPUTS - {7} if mode.paired else INSTANCE_OUTPUTS), name
        assert 'gl_InstanceID' in text and 'gl_VertexID' in text and 'gl_InstanceID' not in generic
        assert 'uvec4 sc[1648];' in text
        assert all(f'Shared.sc[{i}u +' in text for i in range(112, 115))
        pair, = re.findall(r'uvec2 (\w+) = Shared\.sc\[92u \+ \w+\]\.xy;', text)
        assert f'if (({pair}.x & ' in text
        assert (f'if (({pair}.y & ' in text) == (
            isinstance(mode, InstanceFog) or mode in (VertexMode.DIRECTIONAL, VertexMode.DIRECTIONAL_FULL))
        assert 'BaseInstance' not in text
        assert text.splitlines()[1] == '// banjo-dk ubo=5 ssbo=0 tex=0 texb= vin=0,1'
        assert 'layout(location = 0) in uvec4 ' in text and 'layout(location = 1) in uint ' in text
        assert 'Guest' not in text and 'std430' not in text and 'gl_Position = param_var_oPos;' in text
print(f'{sum(len(instance_bits(mode)) for mode, _ in INSTANCE_TABLES)} specialized vertex programs with integer vertex inputs in NRO, generic shader retained')
for i, program in enumerate(LIGHT_PROGRAMS):
    vs, ps, flags, matrix = program
    assert vs in by_stage['vs'] and ps in by_stage['ps']
    base = shaders/'nx'/f'{vs:016x}_vs'
    for three in (False, True):
        path = base.with_name(lighting_name(program, three))
        blob = path.with_suffix('.blob').read_bytes()
        start = address(f'g_ng2LightingCode{i}_{int(three)}')
        assert nro[start:start+len(blob)] == blob
        magic, stage, size, code_size = struct.unpack_from('<4I', blob)
        assert magic == 0x334b4442 and stage == 0 and len(blob) == 16 + size + code_size
        assert blob[16+size:20+size] == b'DKSH'
        assert blob[16+size:] == path.with_suffix('.dksh').read_bytes()
        text = blob[16:16+size].decode()
        check_shared_reads(text, path.name)
        assert text.splitlines()[1] == base.with_suffix('.glsl').read_text().splitlines()[1]
        assert output_locations(text) == LIGHT_OUTPUTS[ps] and 'gl_Position = param_var_oPos;' in text
        src = lighting_vertex(base.with_suffix('.hlsl').read_text(), program, three)
        assert src == path.with_suffix('.hlsl').read_text()
print(f'{2 * len(LIGHT_PROGRAMS)} lighting programs in NRO with generic vertex and pixel pairs intact')
native_count = 0
for program in GEOMETRY:
    vs, ps, _, _ = program
    base = shaders/'nx'/f'{vs:016x}_vs.hlsl'
    assert vs in by_stage['vs'] and (ps == 1 if program in STATIC_DEPTH else ps in by_stage['ps'])
    for three, mode in geometry_modes(program):
        name = geometry_name(program, three, mode)
        path = shaders/'nx'/name
        blob = path.with_suffix('.blob').read_bytes()
        start = address(name)
        assert nro[start:start+len(blob)] == blob, name
        magic, stage, size, code_size = struct.unpack_from('<4I', blob)
        assert magic == 0x334b4442 and stage == 0 and len(blob) == 16 + size + code_size
        assert blob[16+size:20+size] == b'DKSH'
        assert blob[16+size:] == path.with_suffix('.dksh').read_bytes()
        text = blob[16:16+size].decode()
        assert text == path.with_suffix('.glsl').read_text()
        check_geometry(text, program, mode, three)
        if mode.middle_base is not None and mode.middle_base.uv_base is not None:
            check_fmul_ftz(blob[16+size:], name, separate=True)
        keep = frozenset() if program in STATIC_DEPTH else (GAME_OUTPUTS if program == SKIN_DEPTH else LIGHT_OUTPUTS[ps])
        if (mode.middle_base or mode).uv_base is not None:
            keep = keep - {1}
        assert output_locations(text) == (keep - {7} if mode.paired else keep)
        if mode.middle_base is not None:
            # Without the identity viewport multiply the compiler forwards
            # the exact SSA value used to initialize the position output.
            position = re.findall(r'\bvec4 param_var_oPos = (_\d+);', text)
            assert len(position) == 1 and text.count('param_var_oPos') == 1, name
            assert re.findall(r'\bgl_Position\s*=\s*([^;]+);', text) == position, name
        else:
            assert 'gl_Position = param_var_oPos;' in text, name
        assert geometry_vertex(base.read_text(), program, three, mode) == path.with_suffix('.hlsl').read_text()
        native_count += 1
assert native_count == 307 and b'NG2 NX stages attempt_ns=' in nro and b'NG2 NX geometry first=' in nro
print(f'{native_count} native geometry programs in NRO with original variants retained')
internal = list((root/'src/gpu/shaders').glob('*.hlsl'))
assert len(internal) == 13 and any(f.stem == 'copy_7e3_unorm_ps' for f in internal)
for f in internal:
    start = address('g_'+f.stem)
    blob = (shaders/'nx'/(f.stem+'.blob')).read_bytes()
    assert nro[start:start+len(blob)] == blob, f.stem
    if f.stem.endswith('_gs'):
        check_inputs(blob[16:16+struct.unpack_from('<I', blob, 8)[0]].decode(), f.stem)
    if f.stem == 'fullscreen_vs':
        text = blob[16:16+struct.unpack_from('<I', blob, 8)[0]].decode()
        assert re.search(r'(\w+)\.y = -\w+\.y;\s+gl_Position = \1;', text), 'fullscreen Y'
    if f.stem in ('present_ps', 'present_single_ps'):
        text = blob[16:16+struct.unpack_from('<I', blob, 8)[0]].decode()
        assert text.count('texelFetch(') == 3 and 'GammaTableIndex' in text
        assert text.count('textureLod(') == 1 and ('textureSize(' in text) == (f.stem == 'present_ps')
        if f.stem == 'present_single_ps':
            assert text.splitlines()[1].endswith(' texb=0:0:4,1:8:65535 vin=')
            assert 'dFdx' not in text and 'dFdy' not in text and 'for (' not in text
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
assert any(vs == INSTANCE_HASH for (vs,) in struct.iter_unpack('<Q88x', seed[12:]))
assert {(v, p, 6) for v, p, _, _ in LIGHT_PROGRAMS} <= set(struct.iter_unpack('<QQI76x', seed[12:]))
pairs = set(struct.iter_unpack('<QQI76x', seed[12:]))
assert {(v, p, 13 if v == POST_VS else 8 if mode in ('focus', 'focus_mirror') else 6)
        for v, p, mode in MATERIAL_PIXELS} <= pairs
assert (FADE_VS, MATERIAL_PIXELS[0][1], 13) in pairs
assert {(v, p, 6) for v, p in LIGHT_ALTERNATES.items()} <= pairs
assert (SKIN_DEPTH[0], SKIN_DEPTH[1], 6) in pairs
assert all((v, p, 6) in pairs and p == 1 for v, p, _, _ in STATIC_DEPTH)
assert len(COLOR_STRIPS) == 3 and COLOR_STRIPS[-1] == DUAL_UV
assert all((v, p, 6) in pairs and p == 0x45fbd24ec456f394 for v, p, _, _ in COLOR_STRIPS[:-1])
# The two-UV stream has nine consumers. Keep the exact topology check
# and reject either an unlisted consumer or a missing shader pair.
assert DUAL_UV[1] == 0xf4ed35005ad35885 and len(DUAL_PIXELS) == 8
assert {(p, topology) for v, p, topology in pairs if v == DUAL_UV[0]} == {
    (p, 6) for p in (DUAL_UV[1], *DUAL_PIXELS)
}
# The console uses one sample. The seed has a few duplicate keys after
# converting the desktop MSAA field at byte offset 40.
formats = {0: 0, 10: 10, 20: 22, 29: 31, 33: 35, 34: 36}
keys = set()
for (row,) in struct.iter_unpack('<96s', seed[12:]):
    color_depth = struct.unpack_from('<5I', row, 20)
    native = struct.pack('<5I', *(formats[v] for v in color_depth))
    keys.add(row[:20] + native + struct.pack('<I', 1) + row[44:])
extras = [(0x731438F38B9C283A, 0xE466F6B7C7058F89, 6, 10, 35, 0x10001, 0x700766, 2),
          (0x731438F38B9C283A, 0xE466F6B7C7058F89, 6, 10, 35, 0x07060706, 0x700766, 2),
          (0x341AC6AC336BE2A9, 0x7330F6BA70B8DA70, 13, 22, 0, 0x10001, 0x700760, 0)]
for vs, ps, primitive, color, depth, blend, control, cull in extras:
    assert vs in by_stage['vs'] and ps in by_stage['ps']
    key = struct.pack('<QQ20I', vs, ps, primitive, color, 0, 0, 0, depth,
                      1, blend, 0, 0, 0, 15, control, 0xFFFF00, cull, 0, 0, 0, 0, 0)
    assert key in nro and key not in keys, (hex(vs), hex(ps))
    keys.add(key)
expected = len(keys)
for run in sys.argv[1:]:
    path = Path(run)/'userdata/cache/ng2-pipelines.bin'
    log = (Path(run)/'ng2.log').read_text(errors='replace')
    if (Path(run)/'created-after-launch.flag').is_file():
        # The overlay test creates then renames a flag during play. No
        # profiling metadata or per-frame records may appear in this run.
        assert not (Path(run)/'perf.flag').exists(), run
        assert 'Show FPS toggled on and off without a launch flag' in (Path(run)/'menu-result').read_text()
        assert not re.search(r'NG2 NX (?:dispatch|delivery|route|kick|picture|replay|ready|producer) ', log), run
        assert not re.search(r'NG2 NX (?:milestones |streaming |scenery |coverage |strip_blocks |modulate |prologue |rest_ranges |action |fx |opaque |footprint |rigid |pieces |brightness |settled |association |casters |rest |debris |remains |lighting |readback overlap |perf\.flag|calibration |columns |samples |FPS |pipeline|gpu |tail |geometry |stages |draws |resident |preload |handoff |validation |late |blocks |jobs |dlc header |opening )', log)
        changes = re.findall(r'NG2 NX: show_fps=(true|false)', log)
        assert changes == ['true', 'false'] and 'NG2 NX: settings closed' in log, run
        print(f'{run}: overlay toggled, no profiling output, no calibration ID expected')
        if not path.exists():
            continue
    if 'NG2 NX perf.flag enabled format=2 ' in log:
        from calibrate import read_capture
        capture = read_capture(Path(run)/'ng2.log')
        assert capture.meta['source'] == 'docker' and not capture.failures, run
        assert capture.meta['build'] == calibration[1].decode(), 'Docker and Switch source inputs differ'
        assert capture.meta.get("shadow_policy") == "steady", run
        print(f'{run}: {len(capture.frames)} matched interval/sample pairs, build {capture.meta["build"]}')
        if 'NG2 NX stages attempt_ns=' in log:
            from mission09 import stage_marks, telemetry, draw_probes, effect_probes
            between, milestones = {}, {}
            gpu, _, cuts, _ = telemetry(Path(run)/'ng2.log', capture.frames, between=between,
                                         milestones=milestones)
            if 'NG2 NX milestones attempt_ns=' in log:
                assert milestones and milestones.keys() <= gpu.keys(), run
                print(f'{run}: {len(milestones)} ordered CPU milestones and GPU list starts checked')
            if 'NG2 NX gpu between_ns=' in log:
                assert between, run
                print(f'{run}: {len(between)} consecutive GPU list intervals checked')
            marks = stage_marks(Path(run)/'ng2.log', capture.frames, gpu, cuts)
            assert marks and any('present' in row for row in marks.values()), run
            if gpu:
                from frame_timeline import collect, missing
                assert gpu.keys() <= marks.keys(), 'missing structural GPU phase records'
                frames = collect(Path(run)/'ng2.log').frames
                traced = [r for r in frames if r['attempt'] in gpu]
                assert all('has_transfer' in r for r in traced), 'missing queue dispatch'
                complete = sum(not missing(r, 'docker') for r in frames)
                if milestones:
                    assert complete, 'no complete CPU/GPU timelines'
                print(f'{run}: {complete}/{len(frames)} complete timelines, partial rows retained')
            print(f'{run}: {len(marks)} sampled GPU lists, stage and readback marks validated')
            effects = effect_probes(Path(run)/'ng2.log', capture.frames, gpu)
            if "NG2 NX fx groups=" in log:
                assert any(k.endswith("_ns") for row in effects.values() for k in row), run
                print(f"{run}: {len(effects)} GPU effects or action records validated")
            draws = draw_probes(Path(run)/'ng2.log', capture.frames, gpu)
            if draws:
                assert all(i not in marks or sum(probe.get(kind + '_ns', 0)
                           for kind in ('skin', 'mesh', 'blend')) <= marks[i]['end'] for i, probe in draws.items())
                print(f'{run}: {len(draws)} scene probe groups validated')
        assert 'NG2 NX resident mismatch' not in log, run
        paired = {}
        compare = 'NG2 NX native verified skin-snapshot ' in log
        for line in re.findall(r'NG2 NX streaming first=.+', log):
            values = {k: int(v) for k, v in re.findall(r'(\w+)=(\d+)', line)}
            assert values['hits'] <= values['lookups'], line
            assert bool(values['warm_bytes']) == bool(values['warm_checks']), line
        late = {}
        for line in re.findall(r'NG2 NX late first=.+', log):
            vals = {k: int(v) for k, v in re.findall(r'(\w+)=(\d+)', line)}
            window = late.setdefault((vals['first'], vals['last']), {})
            slot = vals['slot']
            assert slot < 3 and slot not in window and 0 < vals['frames'] <= 32, line
            unique = vals['requested'] - vals['covered'] - vals.get('trimmed', 0)
            if 'diff_ns' in vals:
                assert vals['diff_ns'] + vals['cleanup_ns'] <= vals['upload_ns'], line
                assert vals['spans'] <= vals['pending'] * 8, line
            assert max(vals['compared'], vals['transferred']) <= unique <= vals['compared'] + vals['transferred'], line
            if compare and vals['compared']:
                assert 'NG2 NX native verified late-dma ' in log, line
            window[slot] = vals
        for first, last, requested in re.findall(r'NG2 NX validation first=(\d+) last=(\d+) .* late=(\d+)', log):
            if int(requested):
                window = late[int(first), int(last)]
                assert sum(s['requested'] for s in window.values()) == int(requested), first
                assert sum(s['frames'] for s in window.values()) == 32, first
        if compare and re.search(r'NG2 NX rest .* baked_vertices=[1-9]', log):
            assert 'NG2 NX native verified rest-source ' in log, run
        def windows(tag):
            for text in re.findall(r'NG2 NX ' + tag + r' first=.+', log):
                values = {k: int(v) for k, v in re.findall(r'(\w+)=(\d+)', text)}
                yield (values['first'], values['last']), values
        rest = dict(windows('rest'))
        if compare:
            if any(v.get('used') for _, v in windows('scenery')):
                assert 'NG2 NX native verified room-blocks ' in log, run
            if any(v.get('hits') for _, v in windows('streaming')):
                assert 'NG2 NX native verified range-directory ' in log, run
            if any(v.get('blended') for _, v in windows('scenery')):
                assert 'NG2 NX native verified draw-bindings ' in log, run
        for key, data in windows('settled'):
            assert data['pages'] <= 1536 and data['ready'] <= data['candidates'], data
            assert data['large_ready'] <= data['large'] and data['depth_culled'] <= data['depth'], data
            frame = rest.get(key, {'draws': 0, 'culled': 0})
            assert max(data['depth'], data['ready'], data['large_ready']) <= frame['draws'], data
            assert max(data['depth_culled'], data['whole']) <= frame['culled'] <= frame['draws'], data
            if 'submitted' in data:
                assert data['ready_culled'] <= frame['culled'], data
                assert data['submitted'] + data['ready_culled'] == data['ready'], data
                assert data['depth'] <= data['depth_stable'] <= data['depth_warm'] <= data['depth_draws'], data
        settled = dict(windows('settled'))
        for key, data in windows('association'):
            frame = rest.get(key, {'draws': 0, 'culled': 0})
            current = settled.get(key, {'ready': 0, 'ready_culled': 0})
            assert current['ready'] + data['history'] + data['no_slot'] == frame['draws'], data
            assert data['history_culled'] <= data['history'], data
            if 'modulation_tests' in data:
                assert data['modulation_greater'] <= data['modulation_tests'], data
            other_culled = frame['culled'] - data['history_culled'] - current['ready_culled']
            assert 0 <= other_culled <= data['no_slot'], data
        for key, data in windows('lighting'):
            assert data['intact'] <= data['shadow'] + data['material'] <= data['general'], data
        for key, data in windows('brightness'):
            assert 0 < data['resumes'] + data.get('starts',0) <= key[1] - key[0] + 1, data
            if 'start_mask' in data:
                assert data['start_mask'].bit_count() == data['starts'], data
                assert data['resume_mask'].bit_count() == data['resumes'], data
                assert not (data['start_mask'] & data['resume_mask']), data
        geometry = dict(windows('geometry'))
        for key, data in windows('skin shared'):
            assert 0 < data['uploads_saved'] <= geometry[key]['palettes'], data
            assert data['uploads_saved'] <= data['joints_saved'] <= 256 * data['uploads_saved'], data
        omitted = 0
        for key, data in windows('reuse'):
            omitted += data['retired_omissions']
            if compare:
                for field, tag in (('lights', 'light-reuse'), ('materials', 'material-reuse'),
                                   ('retired_omissions', 'rest-omit')):
                    if data[field]:
                        assert f'NG2 NX native verified {tag} ' in log, data
        # Retirement counts can trail the corresponding draw by several slots.
        assert omitted <= sum(r['culled'] for r in rest.values()), run
        for key, data in windows('casters'):
            assert data['culled'] <= data['tested'], data
            if compare and data['culled']:
                assert 'NG2 NX native verified caster-clip ' in log, data
        rigid = dict(windows('rigid'))
        for key, data in windows('pieces'):
            frame = rigid[key]
            assert max(frame['stationary'], frame['culled']) <= data['tested'] <= frame['streams'], data
            assert data['joined'] + frame['culled'] <= frame['streams'], data
            assert data.get('packed',0) + data.get('reused',0) <= frame['streams'], data
            if compare:
                for field, tag in [('packed','rigid-pack'),('reused','rigid-reuse')]:
                    if data.get(field):
                        assert f'NG2 NX native verified {tag} ' in log, data
        for line in re.findall(r'NG2 NX rigid (.+)', log):
            vals = {k: int(v) for k, v in re.findall(r'(\w+)=(\d+)', line)}
            # Moving and stationary draws can both be culled.
            assert max(vals['stationary'], vals['culled']) <= vals['streams'], line
            if compare and vals['streams']:
                assert 'NG2 NX native verified rigid-stream ' in log, line
        for line in re.findall(r'NG2 NX debris (.+)', log):
            vals = {k: int(v) for k, v in re.findall(r'(\w+)=(\d+)', line)}
            assert vals['saved_indices'] >= vals['cut_draws'], line
            assert bool(vals['saved_indices']) == bool(vals['cut_draws']), line
            paired[vals['first'], vals['last']] = vals['paired']
            if compare:
                for key, check in (('cut_draws', 'cut-strip'), ('outside', 'quad-clip'),
                                   ('paired', 'particle-merge')):
                    if vals[key]:
                        assert f'NG2 NX native verified {check} ' in log, line
        for line in re.findall(r'NG2 NX geometry (.+)', log):
            counts = dict(re.findall(r'(\w+)=(\d+)', line))
            if paired:
                window = (int(counts['first']), int(counts['last']))
                assert paired.get(window, 0) <= int(counts['particle_merged']), line
            if 'small_swaps' in counts:
                assert int(counts['small_swaps']) + int(counts['rgb_swaps']) <= int(counts['target_swaps']), line
            if 'focus_used' in counts:
                assert 0 <= int(counts['focus_used']) <= int(counts['focus_tests']), line
                if compare and int(counts['focus_used']):
                    assert 'NG2 NX native verified focus-ramp ' in log, line
            if 'dual_fog_inputs' in counts:
                assert 0 <= int(counts['dual_fog_inputs']) <= int(counts['dual_inputs']), line
                if compare and int(counts['dual_fog_inputs']):
                    assert 'NG2 NX native verified dual-fog ' in log, line
            if 'dual_projected_inputs' in counts:
                assert 0 <= int(counts['dual_projected_inputs']) <= int(counts['dual_fog_inputs']), line
                if compare and int(counts['dual_projected_inputs']):
                    assert 'NG2 NX native verified dual-projection ' in log, line
            if 'point_refined' in counts:
                frames = int(counts['last']) - int(counts['first']) + 1
                assert 0 <= int(counts['point_scans']) <= frames * 4, line
                if compare and int(counts['point_refined']):
                    assert 'NG2 NX native verified mesh-point-range ' in log, line
            if 'short_curve_inputs' in counts:
                assert 0 <= int(counts['short_curve_inputs']) <= int(counts['curve_used']), line
                if compare and int(counts['short_curve_inputs']):
                    assert 'NG2 NX native verified short-curve ' in log, line
            if 'view_zero' in counts:
                zero, pair, many = (int(counts[k]) for k in ('view_zero', 'view_pair', 'view_many'))
                assert 0 <= zero <= int(counts['point_none']), line
                assert pair >= 0 and many >= 0 and pair + many <= int(counts['curve_used']), line
                if compare and zero + pair + many:
                    assert 'NG2 NX native verified bounded-view ' in log, line
                if 'low_point_inputs' in counts:
                    lows = int(counts['low_point_inputs'])
                    last = int(counts['last_point_inputs'])
                    assert 0 <= lows <= pair and 0 <= last <= many, line
                    assert 0 <= int(counts['point_upload_reuses']) * 256 <= lows + last, line
                    if compare and lows + last:
                        assert 'NG2 NX native verified point-upload ' in log, line
                if 'shared_detail_inputs' in counts:
                    same = int(counts['shared_detail_inputs'])
                    draws = int(counts['shared_detail_draws'])
                    shared = int(counts['shared_uv_inputs'])
                    assert 0 <= draws * 256 <= same <= shared <= zero + pair + many and bool(same) == bool(draws), line
                    if compare and shared > same:
                        assert 'NG2 NX native verified shared-uv ' in log, line
                    if compare and same:
                        assert 'NG2 NX native verified shared-detail ' in log, line
                    if 'material_detail_inputs' in counts:
                        used = int(counts['material_detail_inputs'])
                        missed = int(counts['material_detail_fallback'])
                        assert 0 <= used <= shared and 0 <= missed <= zero + pair + many - shared, line
                        if compare and used:
                            assert 'NG2 NX native verified material-detail ' in log, line
            if 'detail_pairs' in counts:
                assert int(counts['detail_pairs']) >= 0 and int(counts['detail_fallbacks']) >= 0, line
                if compare and int(counts['detail_pairs']):
                    assert 'NG2 NX native verified unorm-source ' in log, line
            if 'middle_uv_inputs' in counts:
                uv = int(counts['middle_uv_inputs'])
                color = int(counts['middle_color_inputs'])
                assert 0 <= uv <= int(counts['shared_uv_inputs']), line
                if 'gray_inputs' in counts:
                    gray = int(counts['gray_inputs'])
                    assert 0 <= gray <= uv, line
                    if compare and gray:
                        assert 'NG2 NX native verified gray-ambient ' in log, line
                    if 'native_uv_inputs' in counts:
                        native = int(counts['native_uv_inputs'])
                        written, calls = int(counts['native_uv_written']), int(counts['native_uv_draws'])
                        duration = int(counts['last']) - int(counts['first']) + 1
                        assert 0 <= calls * 256 <= native <= gray and bool(native) == bool(calls), line
                        assert written % 24 == 0 and 0 <= written <= duration * 2688 * 24, line
                        if native and compare:
                            assert 'NG2 NX native verified static-uv ' in log, line
                            assert 'NG2 NX native verified static-uv-base ' in log, line
                assert 0 <= color <= int(counts['dual_projected_inputs']), line
                if compare and uv + color:
                    assert 'NG2 NX native verified middle-fog ' in log, line
                if 'fog_writes' in counts:
                    writes, reuses = int(counts['fog_writes']), int(counts['fog_reuses'])
                    assert min(writes, reuses) >= 0 and (writes + reuses) * 256 <= uv + color, line
                    if compare and writes:
                        assert 'NG2 NX native verified fog-steps ' in log, line
                    if compare and reuses:
                        assert 'NG2 NX native verified fog-step-reuse ' in log, line
                    if 'packed_lights' in counts:
                        packed, single = int(counts['packed_lights']), int(counts['packed_single'])
                        pairs, shared = int(counts['pair_writes']), int(counts['pair_reuses'])
                        assert 0 <= single <= packed <= min(uv, int(counts['view_many'])), line
                        assert min(pairs, shared) >= 0 and 256*(pairs + shared) <= uv, line
                        if compare and packed:
                            assert 'NG2 NX native verified light-remap ' in log, line
                        if compare and pairs + shared:
                            assert 'NG2 NX native verified light-pair ' in log or 'NG2 NX native verified light-remap ' in log, line
            if 'solid_filters' in counts:
                if 'focus_depth' in counts:
                    assert int(counts['focus_depth']) >= 0, line
                    if compare and int(counts['focus_depth']):
                        assert 'NG2 NX native verified focus-depth ' in log, line
                if 'focus_exports' in counts:
                    exports = int(counts['focus_exports'])
                    mirrors = int(counts['focus_mirrors'])
                    # The saved image can outlive this reporting window.
                    assert 0 <= mirrors <= exports and 0 <= int(counts['focus_hits']), line
                    if compare and mirrors:
                        assert 'NG2 NX native verified focus-mirror ' in log, line
                assert 0 <= int(counts['solid_filters']) <= int(counts['filters']), line
                assert 0 <= int(counts['focus_overwrites']) <= int(counts['small_swaps']), line
                assert 0 <= int(counts['equal_moments']) <= int(counts['mesh']), line
                assert 0 <= int(counts['reused_points']) <= int(counts['point_checks']), line
                if compare:
                    if int(counts['solid_filters']):
                        assert 'NG2 NX native verified clear-moments-h ' in log, line
                    for field, tag in (('equal_moments', 'equal-moments'), ('reused_points', 'point-reuse')):
                        if int(counts[field]):
                            assert f'NG2 NX native verified {tag} ' in log, line
            if 'transform_indices' in counts:
                assert 0 <= int(counts['transform_fast']) <= int(counts['transform_indices']), line
            if 'exposure' in counts:
                assert 0 <= int(counts['exposure']) <= int(counts['tone']), line
            if 'particle_saved' in counts:
                assert 0 <= int(counts['particle_saved']) <= int(counts['particle_merged']), line
            if 'point_inputs' in counts:
                used = int(counts['point_none']) + int(counts['point_one']) + int(counts.get('point_dark', 0))
                assert 0 <= used <= int(counts['point_inputs']) <= int(counts['directional_used']), line
                curve = int(counts.get('curve_used', 0))
                assert 0 <= curve <= int(counts['directional_used']) - int(counts['point_inputs']), line
            if 'shadow_unorm' in counts:
                assert 0 <= int(counts['shadow_unorm']) <= int(counts['shadow_texture_tests']) <= int(counts['shadow_used']), line
            if 'normal_material_tests' in counts:
                assert 0 <= int(counts['normal_material_used']) <= int(counts['normal_material_tests']), line
            if 'joint_material_tests' in counts:
                assert 0 <= int(counts['joint_material_used']) <= int(counts['joint_material_tests']), line
                assert 0 <= int(counts['joint_color']) <= int(counts['joint_intact']), line
            if 'normal_joint_tests' in counts:
                assert 0 <= int(counts['normal_joint_used']) <= int(counts['normal_joint_tests']) <= int(counts['normal_material_used']), line
            if 'point_checks' in counts:
                assert 0 <= int(counts['point_bounded']) <= int(counts['point_checks']), line
            if 'strip_light_tests' in counts:
                assert 0 <= int(counts['strip_light_used']) <= int(counts['strip_light_tests']) <= int(counts['particle_stream']), line
            if 'quad_reuses' in counts:
                assert 0 <= int(counts['quad_reuses']) <= int(counts['particle_unorm']), line
                assert int(counts['quad_reuses']) <= int(counts['vertex_reuses']), line
            if 'instance_points' in counts:
                points = int(counts['instance_points'])
                used = int(counts['instance_curve']) + int(counts['tail_used'])
                assert 0 <= used <= points <= int(counts['instance_light_used']), line
                assert int(counts['tail_inputs']) <= points, line
            if 'particle_candidates' in counts:
                assert 0 <= int(counts['particle_merged']) <= int(counts['particle_candidates']) <= int(counts['particle_greater'])
            if 'particle_no_fog' in counts:
                assert 0 <= int(counts['particle_no_fog']) <= int(counts['particle_greater']), line
            if 'particle_unorm' in counts:
                assert 0 <= int(counts['particle_unorm']) + int(counts['particle_no_fog']) <= int(counts['particle_greater']), line
            if 'particle_stream' in counts:
                assert 0 <= int(counts['particle_stream']) <= int(counts['particle_greater']) - int(counts['particle_unorm']), line
            if 'particle_ramp' in counts:
                assert int(counts['particle_ramp']) <= int(counts['particle_unorm']) + int(counts['particle_stream']), line
            for total, hit in (('particle_tests', 'particle_greater'), ('shadow_draws', 'shadow_used'),
                               ('joint_tests', 'joint_intact'), ('shadow_used', 'joint_tests'),
                               ('shadow_draws', 'shadow_inputs'), ('shadow_inputs', 'shadow_used'),
                               ('shadow_inputs', 'bump_tests'), ('bump_tests', 'bump_used'),
                               ('shadow_used', 'bump_used'),
                               ('color_tests', 'color_unorm'), ('detail_tests', 'detail_unorm'),
                               ('directional_inputs', 'directional_used'),
                               ('instance_light_inputs', 'instance_light_used'),
                               ('instance_light_used', 'tail_inputs'), ('tail_inputs', 'tail_used'),
                               ('tail_used', 'tail_shadow'),
                               ('transform_indices', 'transform_fast'), ('transform_fast', 'transform_mixed')):
                assert 0 <= int(counts[hit]) <= int(counts[total]), line
        if 'NG2 NX native verified skin-snapshot ' in log:
            assert ('NG2 NX native verified skin-prefix ' in log or
                    'NG2 NX native verified skin-empty ' in log), 'missing independent pose check'
        if ('NG2 NX native verified skin-snapshot ' in log and
                any(r['scenario'] == 62 and r['scene'] == 'gameplay' for r in capture.frames)):
            if ('vertex shaders round toward zero: no' in log and ' exposure=' in log):
                assert 'NG2 NX native verified tone-exposure ' in log, 'no eligible tone pair exercised'
            for name in ('compact-fetch', 'quad-index', 'uniform-separate', 'inline-blocks',
                         'draw-state', 'inline-state',
                         'mesh-input', 'skin-input', 'geometry-material', 'shadow-pixel', 'tone-map', 'filter-512', 'resolve-exchange',
                         'filter-overwrite', 'composite-overwrite', 'register-blocks', 'rgb-overwrite',
                         'small-overwrite', 'exposure-overwrite', 'depth-replace', 'depth-rotate', 'unorm-resolve',
                         'direct-depth', 'shadow-replace', 'shadow-rotate'):
                assert f'NG2 NX native verified {name} ' in log, name
            if re.search(r'\bdepth_restored=[1-9]', log):
                assert 'NG2 NX native verified depth-materialize ' in log
        combat = [r for r in capture.frames if r['scenario'] == 61 and r['scene'] == 'gameplay']
        if combat:
            assert capture.meta.get('scene_policy') == 'full', run
            assert all(r['tu3_scene'] in (1, 2) for r in combat), 'TU3 scene reuse or missing decision'
            restored = sum(r['tu3_scene'] == 2 for r in combat)
            print(f'{run}: {len(combat)} Mission 09 scene decisions, {restored} adaptive requests restored')
            if ('NG2 NX native verified instance-indirect ' in log and
                    re.search(r'\bbinding_reuses=[1-9]', log)):
                if ' transform_indices=' in log:
                    assert 'NG2 NX native verified instance-capture ' in log
                    assert 'NG2 NX native verified instance-transform ' in log
                assert 'NG2 NX native verified draw-bindings ' in log, 'missing queued state checks'
                assert 'NG2 NX native verified draw-register ' in log, 'missing register bank checks'
                assert 'TU3 composite shader uses the sampled color directly' in log
                assert re.search(r'NG2 NX: composite input \d+x\d+ format \d+', log)
                for name in ("skin-input", "geometry-material", "geometry-original", "strip-material",
                             "paired-instance", "paired-geometry", "full-geometry",
                             "directional-instance", "directional-geometry", "light-paired", "light-full",
                             "single-texture", "particle-greater", "stage-texture",
                             "compact-fetch", "quad-index", "uniform-separate", "uniform-native",
                             "lighting", "lighting-three", "lighting-base", "shared-ranges", "shared-reuse",
                             "uniform-subset", "draw-defaults", "pipeline-key", "binding-node", "material", "mesh-direct", "mesh-indirect",
                             "present-single", "packed-color", "queued-color", "shared-sampler", "texture-layout"):
                    assert f'NG2 NX native verified {name} ' in log, name
                assert re.search(r'\blighting_hits=[1-9]', log), 'no guarded lighting program selected'
                assert re.search(r'\bshared_reuse=[1-9]', log), 'no shared upload reused'
                assert re.search(r'\bmaterial_hits=[1-9]', log), 'no guarded pixel program selected'
                assert re.search(r'\bpacked_colors=[1-9]', log), 'no packed color uploads'
    if 'NG2 NX pipelines own=' in log:
        assert f'own=0 embedded={expected} ready={expected} requested={expected} ' in log, run
        if not path.exists():
            print(f'{run}: all {expected} seed pipelines ready, no additional keys')
            continue
    check_keys(path.read_bytes(), run)
