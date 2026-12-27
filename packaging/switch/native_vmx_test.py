"""The lowering may only combine two or four independent consecutive operations."""
import unittest

from pathlib import Path
from unittest.mock import Mock

from native_vmx import lower, visibility_slots
from tu3_jobs import frame_publisher, job_counters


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
