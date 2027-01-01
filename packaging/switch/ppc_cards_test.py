import unittest

from ppc_cards import instrument
from native_stores import native_stores


class StoreCards(unittest.TestCase):
    def test_supported_writers_and_stack(self):
        lines = [
            'REX_STORE_U64(ea, temp.u64);',
            'REX_MM_STORE_U32(r3.u32 + 44, ctx.r6.u32);',
            'simde_mm_store_si128((simde__m128i*)REX_RAW_ADDR(ea), v);',
            'memset((void*)REX_RAW_ADDR(ea), 0, 32);',
            'cr0.eq = reinterpret_cast<std::atomic<uint32_t>*>(REX_RAW_ADDR(ea))->compare_exchange_strong(x, y);',
        ]
        frame = ['REX_STORE_U64(ctx.r1.u32 + -16, r12.u64);',
                 'ea = -168 + ctx.r1.u32;', 'REX_STORE_U32(ea, ctx.r1.u32);']
        for src, n in ((lines, 5), (frame, 0)):
            text = '\n'.join(src)
            for output in (instrument(text.encode()).decode(), native_stores(text)):
                for line in src:
                    self.assertIn(line, output)
                self.assertEqual(output.count('MarkGuestStore('), n)
                if n:
                    self.assertIn('MarkGuestStore(base, r3.u32 + 44)', output)

    @staticmethod
    def generated(*lines):
        return instrument((''.join('\t' + s + '\n' for s in lines)).encode()).decode()

    def test_spill_proof(self):
        vec = 'simde_mm_store_si128((simde__m128i*)REX_RAW_ADDR(ea), v);'
        write = 'ea = (ctx.r1.u32 + r12.u32) & ~0xF;'
        for offset in (-512, 0, 128):
            load = f'r12.s64 = {offset};'
            self.assertNotIn('MarkGuestStore', self.generated(load, '// stvx', write, vec))
            for barrier in ('r12.u64 = REX_LOAD_U32(r3.u32);', 'sub_123(ctx, base);',
                            'r12.u8 = r3.u8;', 'REX_LABEL_BARRIER();', 'ctx.r1.u32 = ea;'):
                self.assertIn('MarkGuestStore', self.generated(load, barrier, write, vec))
        self.assertIn('MarkGuestStore', self.generated(write, vec))
        self.assertIn('MarkGuestStore', self.generated('r12.s64 = 65536;', write, vec))
        self.assertNotIn('MarkGuestStore', self.generated(
            'r12.s64 = ctx.r1.s64 + 112;', 'ea = (r12.u32) & ~0xF;', vec))
        self.assertIn('MarkGuestStore', self.generated(
            'r12.s64 = ctx.r1.s64 + 112;', 'ea = (r12.u32 + r11.u32) & ~0xF;', vec))

    def test_paired_marks(self):
        store = lambda n: f'REX_STORE_U32(r8.u32 + {n}, r11.u32);'
        for first, last in [(0,4064), (4064,0), (-64,4000), (7,7)]:
            output = self.generated(store(first), store(last))
            self.assertEqual(output.count('MarkGuestStore'), 1)
            self.assertIn(f'MarkGuestStore(base, r8.u32 + {min(first,last)})', output)
            self.assertGreater(output.find('MarkGuestStore'), output.rfind(store(last)))
            for base in range(4096, 8192):
                mark = (base + min(first,last)) >> 12
                for addr in (base+first, base+last):
                    for start in (addr,addr & ~15):
                        self.assertLessEqual((start+31) >> 12, mark+1)
                        self.assertGreaterEqual(start >> 12, mark)
        self.assertEqual(self.generated(store(0),store(4065)).count('MarkGuestStore'), 2)
        for barrier in ('if (flag) goto loc_200;', 'sub_123(ctx, base);',
                        'ctx.r3.u32 = fn();', 'r8.u32 = r11.u32;', 'r8.u64 = 0;',
                        'REX_LABEL_BARRIER();', 'loc_200:', 'std::atomic_thread_fence(order);'):
            self.assertEqual(self.generated(store(0),barrier,store(4)).count('MarkGuestStore'), 2)
        self.assertEqual(self.generated(store(0),'REX_MM_STORE_U32(r8.u32 + 4, r3.u32);',
                                         store(8)).count('MarkGuestStore'), 3)

    def test_reject_unsupported(self):
        for line in (b'REX_STORE_U32(++x, 1);', b'new_store(REX_RAW_ADDR(ea));',
                     b'REX_STORE_U128(ea, v);'):
            with self.assertRaises(ValueError):
                instrument(line)


if __name__ == '__main__':
    unittest.main()
