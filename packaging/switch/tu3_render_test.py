"""Guard the scope and calling convention of the TU3 render overrides."""
import re
import unittest

from pathlib import Path
from unittest.mock import Mock

from tu3_instances import point_stream
from tu3_angles import AXES, EXPECTED as ANGLES, axis_rotations
from tu3_lighting import EXPECTED as LIGHTS, lighting_queries
from tu3_bounds import EXPECTED as BOUNDS, bounds_update
from tu3_effects import EXPECTED as EFFECTS, effect_updates
from tu3_material import EXPECTED as MATERIAL, material
from tu3_states import EXPECTED as STATES, SETTERS, state_chain
from tu3_render import EXPECTED, POOL_AUDIT, WRITES, local_math, pool_reset, render_routine


class RenderTests(unittest.TestCase):
    def test_axis_rotations(self):
        root = Path(__file__).resolve().parents[2] / 'generated/default'
        parts = root / 'codegen.partition.json'
        if not parts.exists():
            self.skipTest('TU3 codegen unavailable')
        partitions = dict(re.findall(r'"([0-9A-F]+)"\s*:\s*(\d+)', parts.read_text()))
        files = [root / f'ng2_recomp.{partitions[a]}.cpp' for a in ANGLES]
        text = axis_rotations(files)
        self.assertEqual(text.count('axis_polynomial(ctx, bank, base);'), 3)
        self.assertEqual(text.count('VerifyRenderMath<208, 0, 64>'), 3)
        self.assertEqual(text.count('ctx.fpscr.getcsr() & (3u << 22)'), 3)
        self.assertEqual(text.count('magnitude < 0x3fa0000000000000ull'), 3)
        self.assertEqual(text.count('magnitude > 0x4018000000000000ull'), 3)
        for addr in AXES:
            self.assertIn(f'__imp__sub_{addr}(ctx, base);', text)
        self.assertNotIn('REX_EXTERN(sub_822F6620)', text)
        self.assertIn('REX_FMA_SINGLE(', text)
        self.assertEqual(text.count('REX_RAW_ADDR(ea), simde_mm_shuffle_epi8('), 18)
        for n, addr in enumerate(ANGLES):
            changed = Mock()
            changed.read_text.return_value = f'DEFINE_REX_FUNC(sub_{addr}) {{\nreturn;\n}}'
            with self.assertRaisesRegex(ValueError, 'review changed'):
                axis_rotations(files[:n] + [changed] + files[n+1:])

    def test_effects(self):
        src = Mock()
        src.read_text.return_value = 'DEFINE_REX_FUNC(sub_82346CC8) {\nreturn;\n}'
        with self.assertRaisesRegex(ValueError, 'review changed'):
            effect_updates([src, src])
        root = Path(__file__).resolve().parents[2] / 'generated/default'
        parts = root / 'codegen.partition.json'
        if not parts.exists():
            self.skipTest('TU3 codegen unavailable')
        partitions = dict(re.findall(r'"([0-9A-F]+)"\s*:\s*(\d+)', parts.read_text()))
        text = effect_updates([root / f'ng2_recomp.{partitions[a]}.cpp' for a in EFFECTS])
        self.assertIn('__imp__sub_82346CC8(ctx, base);', text)
        self.assertIn('!defined(REX_GUEST_ACCESSES_VOLATILE)', text)
        self.assertIn('r30.u32 >= limit || ctx.r1.u32 != sp', text)
        self.assertIn('if (active && !left) return false;', text)
        mark = text.index('ng2::nx::MarkGuestStore(base, dst);')
        self.assertLess(text.index('store(dst + 48, change);'), mark)
        self.assertLess(mark, text.index('effect_events(ctx, base);'))
        self.assertEqual(text.count('sub_82347790(ctx, base);'), 2)
        self.assertEqual(text.count('sub_837F2F38(ctx, base);'), 2)
        self.assertEqual(text.count('sub_82346840(ctx, base);'), 2)
        self.assertLess(text.index('sub_82346840(ctx, base);'), text.index('const uint32_t limit'))
        self.assertLess(text.index('!advance_effect('), text.rindex('REX_LOAD_U32(r31.u32 + 2656)'))
        self.assertLess(text.rindex('REX_LOAD_U32(r31.u32 + 2656)'), text.index('goto loc_82346DF8;'))

    def test_light_queries(self):
        src = Mock()
        src.read_text.return_value = 'DEFINE_REX_FUNC(sub_82326D48) {\nreturn;\n}'
        with self.assertRaisesRegex(ValueError, 'review changed'):
            lighting_queries([src] * len(LIGHTS))
        root = Path(__file__).resolve().parents[2] / 'generated/default'
        parts = root / 'codegen.partition.json'
        if not parts.exists():
            self.skipTest('TU3 codegen unavailable')
        partitions = dict(re.findall(r'"([0-9A-F]+)"\s*:\s*(\d+)', parts.read_text()))
        text = lighting_queries([root / f'ng2_recomp.{partitions[a]}.cpp' for a in LIGHTS])
        self.assertEqual(text.count('query_light_area(ctx, base, sphere);'), 2)
        self.assertEqual(text.count('bool previous_miss = false;'), 2)
        for label in ('82326E5C', '8232618C'):
            walk = text.split(f'loc_{label}:', 1)[1].split(f'goto loc_{label};', 1)[0]
            self.assertLess(walk.index('ctx.r5.u64 = REX_LOAD_U32('),
                            walk.index('try_next_light(ctx, base, sphere, r31, previous_miss)'))
            self.assertLess(walk.index('previous_miss = query_light_area('), walk.index(f'next_{label}:'))
            self.assertLess(walk.index(f'next_{label}:'), walk.index('REX_LOAD_U32(r28.u32 + 4)'))
        self.assertIn('words = {r25.u64, r26.u64}', text)
        self.assertIn('words = {r23.u64, r24.u64}', text)
        self.assertIn('if (generic) sub_82327CA8(ctx, base);', text)
        self.assertEqual(text.count('sub_82327210(ctx, base);'), 1)
        self.assertEqual(text.count('query_light_area(ctx, base, childSphere);'), 1)
        child = text.split('loc_8232736C:', 1)[1].split('goto loc_8232736C;', 1)[0]
        self.assertIn('ctx.r1.u32 < 0x10600 || ctx.r1.u32 > 0x9fffffc0u', child)
        self.assertIn('childWords = {r26.u64, r25.u64}', child)
        call = child.index('query_light_area(ctx, base, childSphere);')
        self.assertLess(child.index('ctx.r5.u64 = REX_LOAD_U32(r11.u32 + r31.u32);'), call)
        self.assertLess(child.index('ctx.lr = 0x8232738C;'), call)
        self.assertLess(call, child.index('r11.u64 = REX_LOAD_U32(r29.u32 + 24);'))
        self.assertEqual(text.count('light_82328D98(ctx, bank, base);'), 1)
        self.assertIn('REX_LOAD_U32(bank.r3.u32) != 5', text)
        self.assertIn('VerifyRenderMath<112, 0, 0>(ctx, base, sub_82328D98,', text)
        self.assertIn('light_82328D98(state, bank, memory);', text)
        self.assertIn('bank.save(state);', text)
        self.assertEqual(text.count('light_82327B88(ctx, bank, base);'), 2)
        self.assertEqual(text.count('light_8231F8C8(ctx, bank, base);'), 1)
        self.assertEqual(text.count('bank.distanceReady = false;'), 1)
        self.assertIn('bank.distanceReady = !(bank.r1.u32 & 15)', text)
        self.assertIn('(bank.v0.u32[3] & 0x7f800000u) != 0x7f800000u', text)
        self.assertIn('veorq_u32(center, vld1q_u32(bank.v12.u32))', text)
        self.assertIn('veorq_u32(query, vld1q_u32(bank.v0.u32))', text)
        self.assertIn('bank.distanceReady && !vmaxvq_u32(vsetq_lane_u32(0, different, 0))', text)
        self.assertEqual(text.count('bank.v0 = distance;'), 1)
        for center in (11, 12):
            self.assertIn(f'RegularLightInputs(bank.v0.u32, bank.v{center}.u32)', text)
        for mode in ('enable', 'disable'):
            self.assertEqual(text.count(f'if (flush) ctx.fpscr.{mode}FlushModeUnconditional();'), 2)
        self.assertIn('visit_light_area(ctx, base, scene, output, false);\n        previous_miss = false;', text)
        self.assertIn('ng2::nx::Compared("light-area-hit"', text)
        self.assertIn('ng2::nx::Compared("light-distance"', text)
        self.assertIn('else simde_mm_store_ps(bank.v0.f32, simde_mm_dp_ps(', text)
        for offset in (80, -32):
            self.assertIn('if (!(bank.r1.u32 & 15)) temp.u32 = bank.v0.u32[3];\n\t'
                          f'else temp.u32 = REX_LOAD_U32(bank.r1.u32 + {offset});', text)
        for offset in (-16, -12, -8):
            self.assertIn(f'temp.u32 = REX_LOAD_U32(bank.r1.u32 + {offset});', text)
        self.assertEqual(text.count('simde_mm_set_epi32(0, 0, 0, -1)'), 4)
        for vector, reg in ((12, 'bank.r8'), (8, 'r11'), (5, 'r11'), (9, 'r11')):
            fragment = text.split(f'// lvx128 v{vector},r0,r', 1)[1].split('//', 1)[0]
            self.assertIn(f'if (!({reg}.u32 & 15))', fragment)
            self.assertIn(f'bank.v{vector}.u8, simde_mm_set_epi32(0, 0, 0, -1)', fragment)
            self.assertIn('REX_RAW_ADDR(ea)', fragment)
        for addr in ('82327CA8', '8231F998', '82327E18', '8231E2C0', '83979B70'):
            self.assertEqual(text.count(f'bank.save(ctx); sub_{addr}(ctx, base); bank.load(ctx);'), 1)
        entry = text.index('LightBank bank;')
        self.assertLess(text.index('if (!cr6.gt) goto loc_82327354;'), entry)
        self.assertLess(entry, text.index('loc_82327264:'))
        self.assertIn('bank.save(ctx);\n}\nloc_82327354:', text)
        self.assertLess(text.index('loc_82327354:'), text.index('sub_82327210(ctx, base);'))
        self.assertLess(text.index('r29 = ctx.r5;'), text.index('if (generic)'))
        self.assertIn('box - (sp - 512) < 196', text)
        self.assertIn('!defined(REX_GUEST_ACCESSES_VOLATILE)', text)

    def test_bounds(self):
        src = Mock()
        src.read_text.return_value = 'DEFINE_REX_FUNC(sub_82473A60) {\nreturn;\n}'
        with self.assertRaisesRegex(ValueError, 'review changed'):
            bounds_update([src, src])
        root = Path(__file__).resolve().parents[2] / 'generated/default'
        parts = root / 'codegen.partition.json'
        if not parts.exists():
            self.skipTest('TU3 codegen unavailable')
        partitions = dict(re.findall(r'"([0-9A-F]+)"\s*:\s*(\d+)', parts.read_text()))
        text = bounds_update([root / f'ng2_recomp.{partitions[a]}.cpp' for a in BOUNDS])
        self.assertEqual(text.count('bounds_82473A60(ctx, bank, base);'), 1)
        self.assertEqual(text.count('bank.save(ctx); sub_823B8D78(ctx, base); bank.load(ctx);'), 1)
        self.assertEqual(text.count('#pragma GCC unroll 8'), 4)
        self.assertNotIn('loc_823D305C', text)
        self.assertIn('__imp__sub_823D2930(ctx, base);', text)
        self.assertIn('__imp__sub_823C08D8(ctx, base);', text)
        self.assertIn('vmaxvq_u32(vld1q_u32(ctx.v10.u32))', text)
        self.assertIn('segment_detail(ctx, base);', text)
        self.assertEqual(text.count('\n\tsub_823C0358(ctx, base);'), 1)
        self.assertEqual(text.count('\n\tsub_823C08D8(ctx, base);'), 1)
        self.assertEqual(text.count('\n\tsub_823C26E0(ctx, base);'), 1)
        self.assertIn('verify_tree_probe(ctx, base)', text)
        leaf = text.split('static void world_points(', 1)[1].split('REX_EXTERN(sub_823C0F10)', 1)[0]
        self.assertEqual(leaf.count('std::memcpy(REX_RAW_ADDR('), 5)
        self.assertEqual(leaf.count('ng2::nx::MarkGuestStore('), 10)
        self.assertEqual(leaf.count('ctr.u64 = 0;'), 5)
        self.assertNotIn('goto loc_', leaf)
        self.assertIn('m + 64 > sp - 128 && m < sp', text)
        self.assertIn('VerifyRenderMath<128, 0, 144>', text)
        self.assertIn('__imp__sub_823C0F10(ctx, base);', text)

    def test_wrong_body(self):
        for address in EXPECTED:
            src = Mock()
            src.read_text.return_value = 'DEFINE_REX_FUNC(sub_' + address + ') {\nreturn;\n}'
            with self.assertRaisesRegex(ValueError, 'review changed'):
                render_routine(address, src)

    def test_missing_or_duplicate_loop(self):
        for text in ('', 'loc_822F0778:\nloc_822F0778:'):
            with self.assertRaises(ValueError):
                pool_reset('822F0758', text)

    def test_unknown_call(self):
        with self.assertRaisesRegex(ValueError, 'nested call'):
            local_math('82324AD0', 'sub_00000000(ctx, base);')

    def test_point_material_and_state_chains(self):
        root = Path(__file__).resolve().parents[2] / 'generated/default'
        parts = root / 'codegen.partition.json'
        if not parts.exists():
            self.skipTest('TU3 codegen unavailable')
        partitions = dict(re.findall(r'"([0-9A-F]+)"\s*:\s*(\d+)', parts.read_text()))
        points = ['82346E38', '8233F768', '8233F5E0', '837F11C8', '837F1120']
        for fn, addresses in ((point_stream, points), (material, list(MATERIAL)),
                              (state_chain, list(STATES))):
            files = [root / f'ng2_recomp.{partitions[addr]}.cpp' for addr in addresses]
            code = fn(files)
            if fn is point_stream:
                self.assertEqual(code.count('points.classify('), 1)
                self.assertIn('r29.s32 + 1 < r28.s32', code)
                self.assertIn('REX_LOAD_U32(r30.u32 + 112 + 80)', code)
                self.assertIn('path == Path::Outside && !ng2::nx::CompareNative()', code)
                self.assertIn('path == Path::Inside && !ng2::nx::CompareNative()', code)
                self.assertIn('points.canAppend(REX_RAW_ADDR(r27.u32))', code)
                self.assertEqual(code.count('sub_837F11C8(ctx, base);'), 1)
                self.assertLess(code.index('sub_837F11C8(ctx, base);'), code.index('points.observe('))
                self.assertIn('sub_8234BF58(ctx, base);', code)
            elif fn is state_chain:
                from native_stores import native_stores
                self.assertEqual(code.count('bank.r3.u32 <= 0x9fffc000u'), len(SETTERS))
                instrumented = native_stores(code)
                self.assertEqual(instrumented.count('if (bank.r3.u32 > 0x9fffc000u)'), 50)
                self.assertIn('ng2::nx::MarkGuestStore(base, bank.r8.u32 + 28);', instrumented)
                self.assertEqual(code.count('set_state<'), 15)
                self.assertIn('bank.save(ctx); sub_837EF688(ctx, base); bank.load(ctx);', code)
                self.assertIn('bank.save(ctx); REX_CALL_INDIRECT_FUNC(target); bank.load(ctx);', code)
                restore = code.split('REX_EXTERN(sub_837EC688) {')[1]
                samplers = restore.split('loc_837EC704:')[1].split('\n}')[0]
                original = files[list(STATES).index('837EC688')].read_text()
                tail = original.split('loc_837EC704:')[1].split('\n}')[0]
                self.assertEqual(samplers, '\n    bank.save(ctx);' + tail)
                self.assertEqual(samplers.count('REX_CALL_INDIRECT_FUNC(ctr.u32);'), 1)
                self.assertLess(samplers.index('bank.save(ctx);'), samplers.index('loc_837EC710:'))
                self.assertNotIn('bank.load(ctx);', samplers)
                self.assertIn('set_state<68>', code)  # dynamic fallback
                self.assertEqual(code.count('bind_837685B8(ctx, bank, base);'), 3)
                self.assertEqual(code.count('bind_83768668(ctx, bank, base);'), 2)
                self.assertEqual(code.count('bind_837670D8(ctx, bank, base);'), 1)
                for name in ('sub_8375FB58', 'sub_83767B70', 'sub_83768448', '__imp__KeBugCheck'):
                    self.assertIn(f'bank.save(ctx); {name}(ctx, base); bank.load(ctx);', code)
                self.assertIn('REX_ENTER_GLOBAL_LOCK();', code)
                self.assertIn('REX_LEAVE_GLOBAL_LOCK();', code)
                lights = code.split('REX_EXTERN(sub_837EE640) {')[1]
                self.assertIn('~0x1fe0u', lights)
                self.assertIn('~0xf000000u', lights)
                self.assertEqual(lights.count('REX_STORE_U32(addr, word);'), 2)
                for label in ('837EE790', '837EE7F8'):
                    self.assertIn(f'goto loc_{label};', lights)
                for offset, addr in SETTERS.items():
                    self.assertIn(f'case {offset}: apply_state<{offset}>', code)
                    self.assertIn(f'REX_LOOKUP_FUNC(base, 0x{addr}u) == __imp__sub_{addr}', code)
            else:
                self.assertEqual(code.count('sub_837EE2A0(ctx, base);'), 1)
                self.assertIn('save();\n        upload_light_rows(ctx, base);', code)
                self.assertIn('REX_LOAD_U32(ctx.r3.u32 + 1280) - 1u < 4', code)
                self.assertEqual(code.count('sub_83760980(ctx, base);'), 2)
            changed = Mock()
            changed.read_text.return_value = f'DEFINE_REX_FUNC(sub_{addresses[-1]}) {{\nreturn;\n}}'
            with self.assertRaisesRegex(ValueError, 'review changed'):
                fn([*files[:-1], changed])

    def test_guest(self):
        root = Path(__file__).resolve().parents[2] / 'generated/default'
        parts = root / 'codegen.partition.json'
        if not parts.exists():
            self.skipTest('TU3 codegen unavailable')
        partitions = dict(re.findall(r'"([0-9A-F]+)"\s*:\s*(\d+)', parts.read_text()))
        for address in EXPECTED:
            src = root / f'ng2_recomp.{partitions[address]}.cpp'
            text = render_routine(address, src)
            if address in POOL_AUDIT:
                self.assertEqual(text, '')
            elif address == '8232AB30':
                self.assertLess(text.index('renderPool.claim'), text.index('__imp__sub_8232AB30'))
            elif address == '822F4508':
                self.assertIn('837E1778', POOL_AUDIT)
                self.assertNotIn('sub_837E1778(ctx, base);', text)
                self.assertIn('VerifyRenderMath<96, 0, 0>', text)
                self.assertIn('REX_LOAD_U16(item + 64)', text)
                self.assertIn('ctx.r10.u64 = index;', text)
                self.assertIn('if (int32_t(count) > 0)', text)
                self.assertIn('REX_GUEST_ACCESSES_VOLATILE', text)
            elif address == '837548F0':
                self.assertIn('REX_EXTERN(nx_sub_837548F0)', text)
                self.assertIn('#ifdef REX_GUEST_ACCESSES_VOLATILE', text)
                self.assertEqual(text.count('ng2::nx::PublishRenderRows(ctx, base, r28.u32);'), 3)
                self.assertEqual(text.count('if (r31.u64 <= 1)'), 3)
                self.assertEqual(text.count('sub_83979B70(ctx, base);'), 3)
                self.assertEqual(text.count('sub_836555D0(ctx, base);'), 1)
                self.assertEqual(text.count('sub_83834A80(ctx, base);'), 1)
                self.assertNotIn('loc_8375523C:', text)
            elif address in WRITES:
                self.assertIn(f'__imp__sub_{address}', text)
                self.assertIn('VerifyRenderMath<', text)
                if address != '82328D98':
                    body = text.split('    };', 1)[1].split('REX_EXTERN(', 1)[0]
                    self.assertNotRegex(body, r'\bctx\.[rvf]\d+')
            else:
                self.assertEqual(text.count('ResetRenderPool('), 1)
                self.assertIn('!defined(REX_GUEST_ACCESSES_VOLATILE)', text)
                self.assertIn('r11.s64 = r11.s64 + -144;', text)
            if address == '82328D98':
                self.assertIn('save();\n    sub_82327CA8(ctx, base);\n    local_', text)
                self.assertIn('REX_LOAD_U32(ctx.r3.u32) != 5', text)
            if address in ('82328D98', '82327B88'):
                self.assertIn('RegularLightInputs(local_v0.u32, local_v', text)
                self.assertEqual(text.count('simde_mm_set_epi32(0, 0, 0, -1)'),
                                 1 if address == '82328D98' else 3)


if __name__ == '__main__':
    unittest.main()
