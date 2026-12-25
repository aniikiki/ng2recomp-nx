"""The lowering may only combine four independent consecutive operations."""
import unittest

from native_vmx import lower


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
            self.assertEqual(body.count("simde_mm_dp_ps("), 4)

    def test_boundary(self):
        for barrier in ("target:", "REX_STORE_U32(addr, val);", "ctx.fpscr.enableFlushMode();",
                        "sub_12345678(ctx, base);", "if (skip) return;"):
            body = block(dot(0, 8, 9), dot(1, 8, 9), barrier, dot(2, 8, 9), dot(3, 8, 9))
            self.assertNotIn("MatrixRow(", body)
            self.assertIn(barrier, body)

    def test_non_reversing_shuffle(self):
        line = permute.replace("VectorMaskL", "(VectorMaskL + shift)")
        self.assertIn(line, block(line))

    def test_unrecognized(self):
        with self.assertRaises(ValueError):
            lower("return;", "unknown")


if __name__ == "__main__":
    unittest.main()
