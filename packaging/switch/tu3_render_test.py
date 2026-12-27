"""Guard the scope and calling convention of the TU3 render overrides."""
import re
import unittest

from pathlib import Path
from unittest.mock import Mock

from tu3_render import EXPECTED, WRITES, local_math, pool_reset, render_routine


class RenderTests(unittest.TestCase):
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

    def test_guest(self):
        root = Path(__file__).resolve().parents[2] / 'generated/default'
        parts = root / 'codegen.partition.json'
        if not parts.exists():
            self.skipTest('TU3 codegen unavailable')
        partitions = dict(re.findall(r'"([0-9A-F]+)"\s*:\s*(\d+)', parts.read_text()))
        for address in EXPECTED:
            src = root / f'ng2_recomp.{partitions[address]}.cpp'
            text = render_routine(address, src)
            if address in WRITES:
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


if __name__ == '__main__':
    unittest.main()
