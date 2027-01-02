"""The lowering may only combine two or four independent consecutive operations."""
import unittest

from pathlib import Path
from unittest.mock import Mock

from native_vmx import LOCAL_MOTION, REGISTER_CALLS, REGISTER_GROUPS, REGISTER_LEAVES, local_before_call, local_group, local_motion, motion
from native_vmx import (lower, matrix_inputs, normalize_planes, ortho_planes, visibility_slots, visibility_splats,
                        visibility_mode, visibility_vectors, narrow_left, matrix_transfers)
from tu3_jobs import READY_SITES, frame_publisher, job_counters
from tu3_material import EXPECTED as MATERIAL_FUNCS, material
from tu3_stages import EXPECTED as STAGE_FUNCS, STREAMS, TEXTURES, stage_updates


def dot(dest, a, b):
    x, y, z = (f"ctx.v{i}.f32" for i in (dest, a, b))
    return (f"simde_mm_store_ps({x}, simde_mm_dp_ps(simde_mm_load_ps({y}), "
            f"simde_mm_load_ps({z}), 0xFF));")


load = "simde_mm_load_ps(ctx.v8.f32)"
blend = (f"simde_mm_store_ps(ctx.v0.f32, simde_mm_add_ps(simde_mm_mul_ps({load}, "
         f"{load}), {load}));")
permute = ("simde_mm_shuffle_epi8(simde_mm_load_si128((simde__m128i*)REX_RAW_ADDR(ea)), "
           "simde_mm_load_si128((simde__m128i*)VectorMaskL))")


def block(*lines):
    return lower("\n".join([permute, blend, *lines]), "test")


class JobScheduling(unittest.TestCase):
    def test_publication(self):
        source = Mock()
        store = 'REX_STORE_U32(r11.u32 + 13364, r28.u32);'
        text = ('DEFINE_REX_FUNC(sub_822F3A98) {\n// li r28,1\n'
                'r11.s64 = -2067464192;\n' + store + '\nsub_822F2E38(ctx, base);\n}')
        source.read_text.return_value = text
        code = frame_publisher(source).split('REX_EXTERN(nx_sub_822F3A98) {')[1]
        self.assertLess(code.index('__ATOMIC_RELEASE'), code.index('Ng2NxNotifyFrameReady();'))
        self.assertLess(code.index('Ng2NxNotifyFrameReady();'), code.index('sub_822F2E38(ctx, base)'))
        for bad in (text.replace(store, store * 2), text.replace('13364', '13360'),
                    text.replace('r28,1', 'r28,0'), text.replace('4192', '4188')):
            source.read_text.return_value = bad
            with self.assertRaises(ValueError):
                frame_publisher(source)

    def test_changed_stack(self):
        for address in ('837F11C8', '837F1918'):
            with self.assertRaises(ValueError):
                visibility_slots('// addi r5,r1,144\n// lvlx v0,0,r5', address)

    def test_stage_calls(self):
        import json
        root = Path(__file__).resolve().parents[2] / 'generated/default'
        if not (root / 'codegen.partition.json').exists():
            self.skipTest('TU3 code not generated')
        parts = json.loads((root / 'codegen.partition.json').read_text())['assignments']
        inputs = [root / f'ng2_recomp.{parts[x]}.cpp' for x in STAGE_FUNCS]
        result = stage_updates(inputs)
        textures, streams = result.split('struct StreamBank')
        for prefix, code, group in [('stage', textures, TEXTURES), ('stream', streams, STREAMS)]:
            for x in group:
                self.assertEqual(code.count(f'{prefix}_{x}(ctx, bank, base);'), 1)
                index = list(STAGE_FUNCS).index(x)
                changed = Mock()
                changed.read_text.return_value = f'DEFINE_REX_FUNC(sub_{x}) {{\nreturn;\n}}'
                with self.assertRaisesRegex(ValueError, f'review changed TU3 {prefix} {x}'):
                    stage_updates([*inputs[:index], changed, *inputs[index + 1:]])
        for x in ('837E0E38', '83759978'):
            self.assertEqual(textures.count(f'bank.save(ctx); sub_{x}(ctx, base); bank.load(ctx);'), 1)
        self.assertEqual(textures.count('update.prepare(ng2::guest::GetBases(), bank.r3.u32, bank.r4.u32, bank.r5.u32, bank.r6.u64)'), 1)
        self.assertEqual(textures.count('ng2::nx::BindCheck(word);'), 1)
        self.assertIn('update.matches(bank.r3.u32)', textures)
        self.assertNotIn('StageTexture', streams)
        self.assertEqual(streams.count('bank.save(ctx); sub_837645C8(ctx, base); bank.load(ctx);'), 2)
        draw = 'bank.save(ctx); sub_83762290(ctx, base); bank.load(ctx);'
        self.assertEqual(streams.count(draw), 1)
        for x in ('8375C6D0', '8375C878'):
            self.assertLess(streams.index(f'stream_{x}(ctx, bank, base);'), streams.index(draw))
        self.assertIn('__imp__sub_837E4618(ctx, base);', streams)

    def test_sphere_comparisons(self):
        import json
        root = Path(__file__).resolve().parents[2] / 'generated/default'
        if not (root / 'codegen.partition.json').exists():
            self.skipTest('TU3 code not generated')
        parts = json.loads((root / 'codegen.partition.json').read_text())['assignments']
        for address in ('837F11C8', '837F1918'):
            part = root / f'ng2_recomp.{parts[address]}.cpp'
            body = part.read_text().split(f'DEFINE_REX_FUNC(sub_{address}) {{', 1)[1].split('\n}', 1)[0]
            old = lower(visibility_slots(body, address), address)
            out = visibility_splats(old, address)
            self.assertEqual(out.count(' ? ~0u : 0u)'), 6)
            self.assertEqual(out.count('.f32[0] >= '), 1)
            self.assertEqual(out.count('.f32[0] > '), 5)
            self.assertEqual(out.count('cr6.compare<'), old.count('cr6.compare<'))
            path = root / f"ng2_recomp.{parts['837F1120']}.cpp"
            helper = path.read_text().split('DEFINE_REX_FUNC(sub_837F1120) {', 1)[1].split('\n}', 1)[0]
            packed = visibility_vectors(out.replace('sub_837F1120(ctx, base);', helper), address)
            if address == '837F11C8':
                rows = normalize_planes(packed)
                self.assertEqual(rows.count('vsqrtq_f32(len)'), 1)
                self.assertEqual(rows.count('saveRow.template operator()'), 4)
                self.assertEqual(rows.split('loc_837F15DC:')[1], packed.split('loc_837F15DC:')[1])
                with self.assertRaisesRegex(ValueError, 'review changed'):
                    normalize_planes(packed.replace('REX_LOAD_U32(ctx.r4.u32 + 44)', '0'))
            else:
                rows = ortho_planes(packed)
                self.assertEqual(rows.count('ng2::nx::DotRows('), 2)
                self.assertEqual(rows.split('loc_837F1C84:')[1], packed.split('loc_837F1C84:')[1])
                self.assertLess(rows.index('store(160,'), rows.index('REX_LOAD_U32(r11.u32 + 36)'))
                self.assertLess(rows.index('REX_LOAD_U32(r11.u32 + 36)'), rows.index('store(176,'))
                with self.assertRaisesRegex(ValueError, 'review changed'):
                    ortho_planes(packed.replace('REX_LOAD_U32(r11.u32 + 36)', '0'))
            native = matrix_inputs(rows, address)
            vmx = visibility_mode(native, address)
            self.assertNotIn('disableFlushMode', vmx)
            self.assertNotIn('enableFlushModeUnconditional', vmx)
            self.assertIn('ctx.fpscr.enableFlushMode();', vmx)
            with self.assertRaisesRegex(ValueError, 'review TU3 visibility FP control'):
                visibility_mode(native + 'ctx.fpscr.disableFlushMode();', address)
            self.assertEqual(native.count('vld1q_u8(sourceMatrix'), 4)
            self.assertNotIn('#pragma GCC unroll 8', native)
            self.assertEqual(native.count('uint32x4_t{~0u, 0, 0, 0}'), 1)
            loop = 'loc_837F15DC:' if address == '837F11C8' else 'loc_837F1C84:'
            self.assertEqual(native.split(loop)[1], rows.split(loop)[1])
            with self.assertRaisesRegex(ValueError, 'review changed'):
                matrix_inputs(rows.replace('ctx.r1.u32 + 144', 'ctx.r1.u32 + 128'), address)
            self.assertEqual(out.count('sub_837F1120(ctx, base);'), 1)
            with self.assertRaises(ValueError):
                visibility_splats(old.replace('0x80;', '0x40;'), address)

    def test_all_ready_stores_preserve_guest_branches(self):
        import json
        root = Path(__file__).resolve().parents[2] / 'generated/default'
        if not (root / 'codegen.partition.json').exists():
            self.skipTest('TU3 code not generated')
        parts = json.loads((root / 'codegen.partition.json').read_text())['assignments']
        for address, (reg, count) in READY_SITES.items():
            part = root / f'ng2_recomp.{parts[address]}.cpp'
            src = part.read_text().split(f'DEFINE_REX_FUNC(sub_{address}) {{', 1)[1].split('\n}', 1)[0]
            out = frame_publisher(part, address)
            self.assertEqual(out.count('__ATOMIC_RELEASE'), count)
            store = f'REX_STORE_U32(r11.u32 + 13364, {reg}.u32);'
            replacement = ('__atomic_store_n(reinterpret_cast<uint32_t*>(REX_RAW_ADDR(r11.u32 + 13364)),\n'
                           f'                     __builtin_bswap32({reg}.u32), __ATOMIC_RELEASE);\n'
                           '    Ng2NxNotifyFrameReady();')
            self.assertIn(src, out.replace(replacement, store))

    def test_tu3_matrix_transfers(self):
        import json
        root = Path(__file__).resolve().parents[2] / 'generated/default'
        if not (root / 'codegen.partition.json').exists():
            self.skipTest('TU3 code not generated')
        parts = json.loads((root / 'codegen.partition.json').read_text())['assignments']
        for name, copies in [('837F22B8', 11), ('837F38D8', 1)]:
            source = root / f'ng2_recomp.{parts[name]}.cpp'
            body = source.read_text().split(f'DEFINE_REX_FUNC(sub_{name}) {{')[1].split('\n}')[0]
            result = matrix_transfers(body, name)
            old = lower(body, name)
            for op in ('REX_STORE_U64(', 'REX_LOAD_U64(', '--ctr.u64;', 'REX_LABEL_BARRIER();'):
                self.assertEqual(result.count(op) - old.count(op), copies * 7)
            self.assertEqual(result.count('REX_STORE_U64(ctx.r1.u32 + ') -
                             old.count('REX_STORE_U64(ctx.r1.u32 + '), copies * 8)
            self.assertNotIn('disableFlushModeUnconditional', result)
            if name == '837F22B8':
                self.assertEqual(result.count('> 0x7f800000u'), 8)
                self.assertIn('goto loc_837F2314;', result)
            else:
                self.assertIn('if (scalarExit) ctx.fpscr.disableFlushMode();', result)
                self.assertIn('temp.u32 = lightW;', result)
            with self.assertRaisesRegex(ValueError, 'unexpected TU3 matrix transfers'):
                matrix_transfers(body.replace(' + 8;', ' + 16;'), name)

    def test_import_cannot_become_a_register_leaf(self):
        from hashlib import sha256
        from unittest.mock import patch
        body = '\t__imp__RtlEnterCriticalSection(ctx, base);'
        digest = sha256(body.encode()).hexdigest()[:16]
        with patch.dict(REGISTER_LEAVES, {'example': digest}):
            with self.assertRaisesRegex(ValueError, 'motion leaf'):
                local_motion(body, 'example')

    def test_actual_tu3_motion_leaves(self):
        import json
        import re
        root = Path(__file__).resolve().parents[2] / 'generated/default'
        if not (root / 'codegen.partition.json').exists():
            self.skipTest('TU3 code not generated')
        parts = json.loads((root / 'codegen.partition.json').read_text())['assignments']
        for name in LOCAL_MOTION.keys() | REGISTER_LEAVES.keys():
            with self.subTest(address=name):
                source = root / f'ng2_recomp.{parts[name]}.cpp'
                body = source.read_text().split(f'DEFINE_REX_FUNC(sub_{name}) {{')[1].split('\n}')[0]
                expected = body if name in REGISTER_LEAVES else lower(body, name)
                generated = motion(name, source, wrapped=False)
                self.assertIn(f'REX_EXTERN(sub_{name}) {{', generated)
                self.assertIn(f'__imp__sub_{name}(ctx, base);', generated)
                init, after = generated.split('[&]() {\n')
                code, save = after.split('\n}();\n')
                reg = r'\bctx\.([rvf]\d+)\b'
                self.assertNotRegex(code, reg)
                for r in set(re.findall(reg, expected)):
                    self.assertEqual(init.count(f'auto loc{r} = ctx.{r};'), 1)
                    self.assertEqual(save.count(f'ctx.{r} = loc{r};'), 1)
                # Reversing the renames must recover the full function,
                # including each memory access, branch and early return.
                self.assertEqual(re.sub(r'\bloc([rvf]\d+)\b', r'ctx.\1', code), expected)
                with self.assertRaisesRegex(ValueError, 'motion leaf'):
                    local_motion(body + '\n\tsub_822F2750(ctx, base);', name)
                with self.assertRaisesRegex(ValueError, 'motion leaf'):
                    local_motion(body + '\n\treturn;', name)

    def test_actual_tu3_single_call(self):
        import json
        import re
        root = Path(__file__).resolve().parents[2] / 'generated/default'
        if not (root / 'codegen.partition.json').exists():
            self.skipTest('TU3 code not generated')
        parts = json.loads((root / 'codegen.partition.json').read_text())['assignments']
        for name, (child, _) in REGISTER_CALLS.items():
            with self.subTest(address=name):
                source = root / f'ng2_recomp.{parts[name]}.cpp'
                body = source.read_text().split(f'DEFINE_REX_FUNC(sub_{name}) {{')[1].split('\n}')[0]
                call = f'sub_{child}(ctx, base);'
                generated = motion(name, source, wrapped=False)
                self.assertIn(f'__imp__sub_{name}(ctx, base);', generated)
                code = local_before_call(body, name)
                self.assertIn(code, generated)
                init, rest = code.split('auto flush = [&]{\n')
                save, rest = rest.split('\n};\n', 1)
                before, after = rest.split('flush();\n' + call)
                prefix, suffix = body.split(call)
                reg = r'\bctx\.([rfv]\d+)\b'
                self.assertNotRegex(before, reg)
                for r in set(re.findall(reg, prefix)):
                    self.assertEqual(init.count(f'auto loc{r} = ctx.{r};'), 1)
                    self.assertEqual(save.count(f'ctx.{r} = loc{r};'), 1)
                self.assertEqual(before.count('{ flush(); return; }'), prefix.count('return;'))
                original = before.replace('{ flush(); return; }', 'return;')
                self.assertEqual(re.sub(r'\bloc([rvf]\d+)\b', r'ctx.\1', original), prefix)
                self.assertEqual(after, suffix)
                for altered in (body.replace(call, ''), body + call, body + '\n\treturn;'):
                    with self.assertRaisesRegex(ValueError, 'TU3 call'):
                        local_before_call(altered, name)

    def test_actual_tu3_call_groups(self):
        import json
        import re
        root = Path(__file__).resolve().parents[2] / 'generated/default'
        if not (root / 'codegen.partition.json').exists():
            self.skipTest('TU3 code not generated')
        parts = json.loads((root / 'codegen.partition.json').read_text())['assignments']
        for name, (count, _) in REGISTER_GROUPS.items():
            with self.subTest(address=name):
                path = root / f'ng2_recomp.{parts[name]}.cpp'
                body = path.read_text().split(f'DEFINE_REX_FUNC(sub_{name}) {{')[1].split('\n}')[0]
                generated = motion(name, path, wrapped=False)
                code = local_group(body, name)
                if name == '82444308':
                    from native_vmx import script_cursor
                    self.assertIn(script_cursor(code), generated)
                    self.assertIn('!defined(REX_GUEST_ACCESSES_VOLATILE)', generated)
                    self.assertIn('uint32_t(ctx.lr) == 0x82443eacu', generated)
                    self.assertIn('% 0x20cu == 0', generated)
                    self.assertIn('< REX_LOAD_U32(0x85028910u)', generated)
                    self.assertIn('op - 0x8006u <= 2u', generated)
                    self.assertIn('REX_STORE_U32(locr8.u32 + 20, r11.u32);', generated)
                    self.assertNotIn('sub_82444148(ctx, base);', generated)
                    self.assertIn('if (!locr7.u32) ++locr6.u64;', generated)
                    self.assertIn('locr3.u64 = word == 0x800fu;', generated)
                    self.assertIn('((word & 0x4000u) || word == 0x8005u)', generated)
                    self.assertIn('if (op == 0x8000u)', generated)
                    self.assertNotIn('goto loc_8244434C', generated)
                    with self.assertRaisesRegex(ValueError, 'script cursor'):
                        script_cursor(code.replace('loc_82444324:', 'loc_00000000:'))
                else:
                    self.assertIn(code, generated)
                self.assertIn(f'__imp__sub_{name}(ctx, base);', generated)
                init, rest = code.split('\nauto publish = [&]{\n')
                save, rest = rest.split('\n};\nauto reload = [&]{\n')
                loads, rest = rest.split('\n};\n[&]{\n')
                inner, end = rest.split('\n}();\npublish();\n')
                self.assertEqual(end, '')
                regs = sorted(set(re.findall(r'\bctx\.([rfv]\d+)\b', body)))
                self.assertTrue(regs)
                self.assertEqual(init.splitlines(), [f'auto loc{r} = ctx.{r};' for r in regs])
                self.assertEqual(save.splitlines(), [f'ctx.{r} = loc{r};' for r in regs])
                self.assertEqual(loads.splitlines(), [f'loc{r} = ctx.{r};' for r in regs])
                self.assertNotRegex(inner, r'\bctx\.[rfv]\d+\b')
                original, calls = re.subn(r'{ publish\(\); (sub_[0-9A-F]{8}\(ctx, base\);) reload\(\); }',
                                          r'\1', inner)
                self.assertEqual(calls, count)
                self.assertEqual(re.sub(r'\bloc([rfv]\d+)\b', r'ctx.\1', original), body)
                with self.assertRaisesRegex(ValueError, 'TU3 call group'):
                    local_group(body.replace('(ctx, base);', '(ctx, base); return;', 1), name)

    def test_actual_tu3_counters(self):
        import json
        root = Path(__file__).resolve().parents[2] / 'generated/default'
        if not (root / 'codegen.partition.json').exists():
            self.skipTest('TU3 code not generated')
        parts = json.loads((root / 'codegen.partition.json').read_text())['assignments']
        names = ('822F2750', '822F2870', '822F27B8')
        files = [root / f'ng2_recomp.{parts[n]}.cpp' for n in names]
        for source, name, code in zip(files, names, job_counters(files), strict=True):
            old = source.read_text().split(f'DEFINE_REX_FUNC(sub_{name}) {{')[1].split('\n}')[0]
            # All instructions from the load-reserve to the exit must
            # survive, including retries, event posts and indirect calls.
            mark = 'if (ng2::nx::perfEnabled) ng2::nx::ObserveJobPost();\n\t'
            self.assertEqual(code.count(mark), int(name == '822F2870'))
            if name == '822F2870':
                self.assertIn(mark + 'sub_83833380(ctx, base);', code)
            clean = code.replace(mark, '')
            self.assertEqual(old.split('// lwarx ')[1], clean.split('// lwarx ')[1].split('\n}')[0])
            self.assertEqual(code.count('REX_ENTER_GLOBAL_LOCK();'), 1)
            self.assertNotIn('REX_CHECK_GLOBAL_LOCK()', code)
            self.assertLess(code.index('REX_ENTER_GLOBAL_LOCK();'), code.index('ppc_global_lock_count_()'))


class Vmx(unittest.TestCase):
    def test_material_chain(self):
        import json
        root = Path(__file__).resolve().parents[2] / 'generated/default'
        if not (root / 'codegen.partition.json').exists():
            self.skipTest('TU3 code not generated')
        parts = json.loads((root / 'codegen.partition.json').read_text())['assignments']
        sources = [root / f'ng2_recomp.{parts[addr]}.cpp' for addr in MATERIAL_FUNCS]
        out = material(sources)
        self.assertEqual(out.count('ng2::nx::MaterialEqual('), 2)
        self.assertEqual(out.count('simde_mm_cmpeq_ps('), 1)
        self.assertEqual(out.count('sub_837EE2A0(ctx, base);'), 1)
        self.assertEqual(out.count('upload_light_rows(ctx, base);'), 1)
        upload = out.split('static REX_FUNC(upload_light_rows) {')[1].split('static REX_FUNC(material_chain)')[0]
        self.assertEqual(upload.count('temp.u32 = colorWords['), 4)
        self.assertEqual(upload.count('asm volatile("" : "+w"('), 3)
        before, middle, after = upload.split('sub_83760980(ctx, base);')
        self.assertIn('+ 89u) << 4;', before)
        self.assertIn('+ 97u) << 4;', middle)
        self.assertIn('REX_LOAD_U32(r30.u32 + 1300)', middle)
        self.assertIn('sub_837EE2A0(ctx, base);', after)
        self.assertEqual(out.count('simde_mm_add_ps('), 2)
        self.assertEqual(out.count('simde_mm_sub_ps('), 2)
        self.assertEqual(out.count('ng2::nx::RegularLightInputs('), 6)
        self.assertEqual(out.count('if (flush) ctx.fpscr.disableFlushModeUnconditional();'), 2)
        self.assertEqual(out.count('ng2::nx::ReverseVmx('), 33)
        self.assertEqual(out.count('save();'), 2)
        for marker in ('simde_mm_add_ps(', 'simde_mm_sub_ps('):
            for part in out.split(marker)[:-1]:
                mode = part.rsplit('.fpscr.', 1)[-1]
                self.assertTrue(mode.startswith('enableFlushModeUnconditional();'))
        bad = Mock()
        bad.read_text.return_value = sources[0].read_text().replace(
            'sub_837F3580(ctx, base);', 'sub_837F3668(ctx, base);')
        with self.assertRaises(ValueError):
            material([bad, *sources[1:]])

    def test_left_lanes(self):
        left = 'scratch.LoadLeft<20>(ctx.v0.u8);'
        def shuffle(ctrl, src=0, dst=0):
            return (f'simde_mm_store_si128((simde__m128i*)ctx.v{dst}.u32, simde_mm_shuffle_epi32('
                    f'simde_mm_load_si128((simde__m128i*)ctx.v{src}.u32), {ctrl}));')
        for ctrl in ('0x0', '0x55', '0xAA', '0xE7', '0x4E', '0x1B'):
            src = left + '\n' + shuffle(ctrl)
            self.assertEqual(narrow_left(src), src)
        src = left + '\n' + shuffle('0xFF')
        self.assertIn('vdupq_n_u32(scratch.words[5])', narrow_left(src))
        for barrier in ('loc_1234:', 'if (x) goto other;', 'sub_1234(ctx, base);',
                        'use(ctx.v0.f32);', '{ save(); return; }'):
            body = left + '\n' + barrier + '\n' + shuffle('0xFF')
            self.assertEqual(narrow_left(body), body)
        # A read by another register leaves the original live at exit.
        body = left + '\n' + shuffle('0xFF', dst=1)
        self.assertEqual(narrow_left(body), body)

    def test_independent(self):
        body = block(*(dot(i, i, 9) for i in range(4)))
        self.assertEqual(body.count("MatrixRow("), 1)
        self.assertIn("ctx.v0.f32, ctx.v1.f32, ctx.v2.f32, ctx.v3.f32);", body)
        self.assertEqual(body.count("BlendVector("), 1)
        self.assertEqual(body.count("ReverseVmx("), 1)

    def test_dependency(self):
        for line in (dot(1, 0, 4), dot(1, 4, 0), dot(0, 4, 9)):
            body = block(dot(0, 8, 9), line, dot(2, 8, 9), dot(3, 8, 9))
            self.assertNotIn("MatrixRow(", body)
            self.assertEqual(body.count("simde_mm_dp_ps("), 2)
            self.assertEqual(body.count("DotPair("), 1)
            self.assertLess(body.index(dot(0, 8, 9)), body.index("DotPair("))

    def test_pair(self):
        body = block(dot(0, 0, 9), dot(1, 1, 9), dot(2, 3, 4))
        self.assertIn("DotPair(ctx.v0.f32, ctx.v9.f32, ctx.v1.f32, ctx.v9.f32,", body)
        self.assertIn("ctx.v0.f32, ctx.v1.f32);", body)
        self.assertIn(dot(2, 3, 4), body)
        self.assertNotIn("DotPair(", block(dot(0, 8, 9), dot(1, 0, 2)))

    def test_boundary(self):
        for barrier in ("target:", "REX_STORE_U32(addr, val);", "ctx.fpscr.enableFlushMode();",
                        "sub_12345678(ctx, base);", "if (skip) return;"):
            body = block(dot(0, 8, 9), dot(1, 8, 9), barrier, dot(2, 8, 9), dot(3, 8, 9))
            self.assertNotIn("MatrixRow(", body)
            self.assertIn(barrier, body)
            self.assertEqual(body.count("DotPair("), 2)
            self.assertLess(body.index("DotPair("), body.index(barrier))
            self.assertGreater(body.rindex("DotPair("), body.index(barrier))

    def test_non_reversing_shuffle(self):
        line = permute.replace("VectorMaskL", "(VectorMaskL + shift)")
        self.assertIn(line, block(line))

    def test_unrecognized(self):
        with self.assertRaises(ValueError):
            lower("return;", "unknown")


if __name__ == "__main__":
    unittest.main()
