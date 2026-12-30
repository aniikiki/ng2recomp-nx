"""Run with python3 -B packaging/switch/retain_tests_test.py."""
import struct
import tempfile
import unittest
from pathlib import Path

from retain_tests import package, rotate


def make_test(root, n):
    folder = root / f'work{n}'
    folder.mkdir()
    image = bytearray(128 + 0x4000)
    image[16:20] = b'NRO0'
    struct.pack_into('<I', image, 24, 64)
    image[64:68] = b'ASET'
    struct.pack_into('<QQ', image, 88, 64, 0x4000)
    version = f'0.1.{n}'.encode()
    image[0x30e0:0x30e0 + len(version)] = version
    package(folder, n).write_bytes(image)
    for run in (f'cg{n}', f'verify{n}', f'v{n}-09'):
        (folder / run).mkdir()
        (folder / run / 'ng2.log').write_text('Linux')
        (folder / run / 'tower.png').write_bytes(b'png')
        (folder / f'{run}.verified').write_text(
            f'out/nx/work{n}/{run}: all 328 seed pipelines ready, no additional keys\n')
    return folder


class Retention(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.old, self.previous, self.now = [make_test(self.root, n) for n in (9, 10, 12)]
        (self.root / 'switch').mkdir()
        self.live = self.root / 'switch/ng2-startup.nro'
        self.live.write_bytes(package(self.now, 12).read_bytes())

    def test_retire_verified_only(self):
        self.assertEqual(rotate(self.root, 12)[0], [12, 10])
        self.assertTrue(package(self.old, 9).exists())
        run = self.old / 'cg9'
        cache = run / 'xdg/cache/mesa_shader_cache_db/part0'
        cache.mkdir(parents=True)
        (cache / 'mesa_cache.db').touch()
        (run / 'userdata').mkdir()
        (run / 'userdata/save').touch()
        (run / 'validation.csv').touch()
        (run / 'userdata/validation.csv').touch()
        (self.old / 'timing.csv').touch()
        rotate(self.root, 12, apply=True)
        self.assertFalse((cache / 'mesa_cache.db').exists())
        self.assertFalse(package(self.old, 9).exists())
        self.assertFalse((run / 'tower.png').exists())
        self.assertFalse((run / 'validation.csv').exists())
        self.assertTrue((run / 'userdata/validation.csv').exists())
        for p in (run / 'userdata/save', self.old / 'timing.csv', package(self.previous, 10),
                  package(self.now, 12), self.previous / 'cg10/tower.png'):
            self.assertTrue(p.exists())
        self.assertEqual(rotate(self.root, 12, apply=True)[1], 0)

    def test_staged_copies_and_experiments(self):
        shaders = self.root / 'shaders/nx'
        stage = self.old / 'stage/nx'
        survey = self.old / 'survey/nx'
        cache = self.old / 'focus/cache/mesa_shader_cache_db/part0'
        for directory in (shaders, stage, survey, cache):
            directory.mkdir(parents=True)
        (shaders / 'pair_vs.blob').write_bytes(b'compiled')
        (stage / 'pair_vs.blob').write_bytes(b'compiled')
        (survey / 'pair_vs.blob').hardlink_to(stage / 'pair_vs.blob')
        (shaders / 'pair_vs.glsl').write_text('stable')
        (stage / 'pair_vs.glsl').write_text('experiment')
        (stage / 'new_ps.dksh').write_bytes(b'only copy')
        (stage / 'link_ps.dksh').symlink_to(shaders / 'pair_vs.blob')
        (cache / 'mesa_cache.db').write_bytes(b'cache')
        (cache / 'other.db').touch()
        preview = rotate(self.root, 12)
        self.assertEqual(rotate(self.root, 12, apply=True), preview)
        self.assertFalse((cache / 'mesa_cache.db').exists())
        self.assertFalse((stage / 'pair_vs.blob').exists())
        self.assertFalse((survey / 'pair_vs.blob').exists())
        self.assertEqual((shaders / 'pair_vs.blob').read_bytes(), b'compiled')
        self.assertEqual((stage / 'pair_vs.glsl').read_text(), 'experiment')
        self.assertTrue((stage / 'new_ps.dksh').exists())
        self.assertTrue((stage / 'link_ps.dksh').is_symlink())
        self.assertTrue((cache / 'other.db').exists())

    def test_discard_only_matching_arm64_lab_programs(self):
        header = b'\x7fELF\x02\x01\x01' + bytes(9) + b'\x03\0\xb7\0'
        for folder in (self.old, self.previous, self.now):
            (folder / 'ng2_lab').write_bytes(header)
            (folder / 'lab-game.sh').write_text(f'"$PWD/out/nx/{folder.name}/ng2_lab"')
        rotate(self.root, 12, apply=True)
        self.assertFalse((self.old / 'ng2_lab').exists())
        self.assertTrue((self.old / 'lab-game.sh').exists())
        for other in (self.previous, self.now):
            self.assertEqual((other / 'ng2_lab').read_bytes(), header)

    def test_preserve_unrecognized_lab_program(self):
        (self.old / 'lab-game.sh').write_text('"$PWD/out/nx/work9/ng2_lab"')
        (self.old / 'ng2_lab').write_bytes(b'other')
        rotate(self.root, 12, apply=True)
        self.assertTrue((self.old / 'ng2_lab').exists())

    def test_discard_only_matching_arm64_arena_programs(self):
        header = b'\x7fELF\x02\x01\x01' + bytes(9) + b'\x03\0\xb7\0'
        for folder in (self.old, self.previous, self.now):
            (folder / 'ng2_arena').write_bytes(header)
            (folder / 'arena-game.sh').write_text(f'"$PWD/out/nx/{folder.name}/ng2_arena"')
        rotate(self.root, 12, apply=True)
        self.assertFalse((self.old / 'ng2_arena').exists())
        self.assertTrue((self.old / 'arena-game.sh').exists())
        for other in (self.previous, self.now):
            self.assertEqual((other / 'ng2_arena').read_bytes(), header)

    def test_preserve_unrecognized_arena_program(self):
        (self.old / 'arena-game.sh').write_text('"$PWD/out/nx/work9/ng2_arena"')
        (self.old / 'ng2_arena').write_bytes(b'other')
        rotate(self.root, 12, apply=True)
        self.assertTrue((self.old / 'ng2_arena').exists())

    def test_partial_or_failed(self):
        (self.now / 'cg12.verified').write_text('Traceback')
        with self.assertRaises(ValueError):
            rotate(self.root, 12, apply=True)
        self.assertTrue(package(self.old, 9).exists())

    def test_tower_only_requires_matching_build_and_capture(self):
        (self.now / 'v12-09.verified').unlink()
        image = package(self.now, 12)
        image.write_bytes(image.read_bytes() +
                          b'NG2 NX calibration format=2 source={} build=1234567890abcdef ')
        self.live.write_bytes(image.read_bytes())
        report = self.now / 'cg12.tower'
        report.write_text('docker 1234567890abcdef updates=136 pictures=136 mean_ms=200\n')
        (self.now / 'cg12/chapter-result').write_text('Chapter 1 opening sampled through tick 1512\n')
        with self.assertRaises(ValueError):
            rotate(self.root, 12)
        (self.now / 'cg12/tower-1341.png').write_bytes(bytes(12500))
        self.assertEqual(rotate(self.root, 12)[0], [12, 10])
        report.write_text('docker 1234567890abcde0 updates=136 pictures=136 mean_ms=200\n')
        with self.assertRaises(ValueError):
            rotate(self.root, 12)

    def test_stale_snapshot(self):
        self.live.write_bytes(package(self.previous, 10).read_bytes())
        with self.assertRaises(ValueError):
            rotate(self.root, 12, apply=True)
        self.assertTrue(package(self.old, 9).exists())

    def test_wrong_version_does_not_replace_fallback(self):
        package(self.previous, 10).write_bytes(self.live.read_bytes())
        self.assertEqual(rotate(self.root, 12, apply=True)[0], [12, 9])
        self.assertTrue(package(self.old, 9).exists())

    def test_links(self):
        saved = self.root / 'saved'
        saved.mkdir()
        (saved / 'ng2.log').touch()
        (saved / 'tower.png').touch()
        (self.old / 'cg9-retry').symlink_to(saved)
        (self.old / 'verify9/other.png').symlink_to(saved / 'tower.png')
        (self.old / 'v9-09/xdg').symlink_to(saved)
        rotate(self.root, 12, apply=True)
        self.assertTrue((saved / 'ng2.log').exists())
        self.assertTrue((saved / 'tower.png').exists())
        self.assertTrue((self.old / 'verify9/other.png').is_symlink())


if __name__ == '__main__':
    unittest.main()
