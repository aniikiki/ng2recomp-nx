"""Synthetic records. No device measurements are used in these tests."""
import contextlib
import io
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import calibrate as cal


def records(source="switch", build="1111222233334444", worker=20_000_000, signature=1111,
            n=25, phase=2, repeats=0, scenario=9):
    columns = sorted(cal.REQUIRED)
    rows = []
    for frame in range(2, n + 2):
        r = dict.fromkeys(columns, 0)
        r.update(attempt=frame + (repeats if frame >= 5 else 0), tick=frame, scenario=scenario,
                 phase=phase, event=3, draws=600, vertices=600000, signature=signature,
                 logic_ns=10_000_000, producer_ns=6_000_000, worker_ns=worker,
                 render_ns=1_000_000, present_us=2000, fence_us=5000)
        rows.append(",".join(str(r[k]) for k in columns))
    backend = "TU3, deko3d" if source == "switch" else "Linux smoke test, TU3, Vulkan"
    return [
        f"NG2 NX M4 - {backend}, 960x540, 60 Hz, vTEST",
        f"NG2 NX calibration format=2 source={source} build={build} cpu_hz=0 gpu_hz=0 ram_hz=0",
        "NG2 NX columns " + ",".join(columns),
        f"NG2 NX FPS scene=cutscene seq=1 frames={n} window_ms={40 * n} fps=25 failures=0 "
        f"repeats={repeats} intervals={n} end_frame={n + 1} peak_frame=2 max_ns=40000000 "
        f"over_budget={n} max_ms=40",
        "NG2 NX intervals seq=1 first=2 ns=" + ",".join(["40000000"] * n),
        *[f"NG2 NX samples seq=1 first={2 + start} data=" + "/".join(rows[start:start + 8])
          for start in range(0, len(rows), 8)],
        "NG2 NX peak seq=1 frame=2 gap_ns=40000000 draws=600 textures=0 pipelines=0 shaders=0 "
        "draw_ns=0 wait_ns=0 acquire_ns=0 present_ns=2000000 queue_ns=0 fence_ns=5000000"]


class CalibrationTest(unittest.TestCase):
    def load(self, lines, recover_tail=False):
        with tempfile.TemporaryDirectory() as folder:
            p = Path(folder) / "capture.log"
            p.write_text("\n".join(lines) + "\n")
            return cal.read_capture(p, recover_tail)

    def compare(self, candidate, **kwargs):
        ref = self.load(records(**kwargs))
        base = self.load(records("docker"))
        ratios = cal.paired_factors(ref, base, self.load(candidate))
        return cal.project(ref, paired=ratios)

    def test_unchanged_code_and_first_interval(self):
        rows = self.compare(records("docker"))
        self.assertEqual(len(rows), 25)
        self.assertTrue(all(r["gap_ns"] == r["full_ns"] == r["half_ns"] for r in rows))
        self.assertEqual(rows[0]["match"], "discontinuous_or_missing_cpu")
        self.assertEqual(rows[-1]["match"], "aligned")

    def test_full_scene_header_and_legacy_projection(self):
        def full(state):
            lines = records("docker")
            lines[1] += " scene_policy=full"
            lines[2] += ",tu3_scene"
            for i, line in enumerate(lines):
                if " samples " in line:
                    lines[i] = line.replace("/", f",{state}/") + f",{state}"
            return lines
        for state in range(4):
            self.assertEqual([r["tu3_scene"] for r in self.load(full(state)).frames], [state] * 25)
        with self.assertRaisesRegex(ValueError, "bad sample"):
            self.load(full(4))
        lost = full(1)
        lost[1] = lost[1].split(" scene_policy=")[0]
        with self.assertRaisesRegex(ValueError, "sample layout"):
            self.load(lost)
        with self.assertRaisesRegex(ValueError, "scene policies"):
            self.compare(full(2))
        steady = full(1)
        steady[1] += " shadow_policy=steady"
        ref = self.load(steady)
        ref.meta["source"] = "switch"
        self.assertTrue(cal.paired_factors(ref, self.load(steady), self.load(steady)))
        with self.assertRaisesRegex(ValueError, "shadow policies"):
            cal.paired_factors(ref, self.load(steady), self.load(full(1)))
        with self.assertRaisesRegex(ValueError, "shadow policies"):
            cal.paired_factors(ref, self.load(full(1)), self.load(steady))
        steady[1] = steady[1].replace("shadow_policy=steady", "shadow_policy=unknown")
        with self.assertRaisesRegex(ValueError, "unknown shadow policy"):
            self.load(steady)

    def test_unique_opening_alignment(self):
        original = self.load(records())
        replay = self.load(records("docker"))
        for i, row in enumerate(original.frames):
            row["signature"] = 100 + i
            replay.frames[i]["signature"] = 98 + i
        aligned = cal.align_opening(original, replay)
        self.assertEqual(len(aligned), 22)
        self.assertEqual(aligned[3]["frame"], 5)
        self.assertEqual(len({r["frame"] for r in aligned.values()}), len(aligned))
        for row in replay.frames:
            row["signature"] -= 5
        self.assertFalse(cal.align_opening(original, replay))

    def test_tail_recovery_never_skips_an_interior_gap(self):
        good = records()
        end = good + ["NG2 NX FPS scene=gameplay seq=2 frames=1"]
        with self.assertRaises(ValueError):
            self.load(end)
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(len(self.load(end, True).frames), 25)
        with self.assertRaises(ValueError):
            self.load(end + good, True)

    def test_paired_cpu_speedup_overlap_and_wait_floor(self):
        candidate = records("docker", build="a" * 16, worker=5_000_000)
        row = self.compare(candidate)[2]
        # Worker drops 20 to 5, but logic still occupies 10 ms.
        self.assertEqual((row["half_ns"], row["full_ns"]), (35_000_000, 30_000_000))
        self.assertEqual(row["worker_ratio"], 0.25)
        self.assertEqual(cal.impact(dict(row, present_us=40_000), (1, 1, .25)), 0)
        self.assertEqual(cal.impact(dict(row, fence_us=30_000), (1, 1, .25)), -5_000_000)
        self.assertEqual(cal.impact(row, (1, .1, 1)), 0)
        self.assertEqual(cal.impact(row, (1, 1, 1.25)), 5_000_000)

    def test_explicit_relaxed_match_and_missing_coverage(self):
        row = self.compare(records("docker", signature=2222))[3]
        self.assertEqual(row["match"], "nearby")
        for other in [records("docker", phase=3), records("docker", scenario=62),
                      records("docker", n=6), records("docker", worker=-1)]:
            rows = self.compare(other)
            self.assertEqual(rows[-1]["match"], "no_match")
            self.assertTrue(all(r["full_ns"] == r["gap_ns"] for r in rows))
        a = dict(row, offset=119)
        b = dict(row, offset=120)
        self.assertFalse(set(cal.group_keys(a)) & set(cal.group_keys(b)))

    def test_opening_rejects_different_work_inputs_and_unsampled_tail(self):
        ref = self.load(records(n=55))
        base = self.load(records("docker", n=55))
        candidate = self.load(records("docker", n=36, signature=1234, worker=12_000_000))
        for row in candidate.frames:
            row.update(draws=604, vertices=601000)
        candidate.frames[4]["draws"] = 620
        candidate.frames[5]["vertices"] = 605000
        candidate.frames[6]["buttons"] = 16
        rows = cal.project(ref, paired=cal.paired_factors(ref, base, candidate))
        for i in range(1, len(rows)):
            with self.subTest(offset=i):
                if i >= 36 or i in (4, 5, 6):
                    self.assertEqual(rows[i]["match"], "no_match")
                    self.assertEqual(rows[i]["full_ns"], rows[i]["gap_ns"])
                else:
                    self.assertEqual(rows[i]["match"], "nearby")
                    self.assertEqual(rows[i]["full_ns"], 32_000_000)

    def test_combat_can_use_bands_without_scripted_positions(self):
        ref = self.load(records(phase=3))
        base = self.load(records("docker", phase=3))
        candidate = self.load(records("docker", phase=3, signature=3333))
        rows = cal.project(ref, paired=cal.paired_factors(ref, base, candidate))
        self.assertEqual(rows[2]["match"], "band")

    def test_exclude_repeats_and_missing_cpu(self):
        rows = self.compare(records("docker", worker=10_000_000), repeats=2)
        self.assertEqual(rows[3]["match"], "discontinuous_or_missing_cpu")
        self.assertEqual(rows[3]["full_ns"], rows[3]["gap_ns"])
        capture = self.load(records(worker=-1))
        self.assertFalse(any(cal.eligible(row) for row in capture.frames))
        with self.assertRaisesRegex(ValueError, "no compatible"):
            with contextlib.redirect_stdout(io.StringIO()):
                cal.report(capture, cal.project(capture, scale=(1, 1, .5)), True)

    def test_reject_wrong_source_and_bad_build(self):
        ref, base = self.load(records()), self.load(records("docker"))
        with self.assertRaisesRegex(ValueError, "source build"):
            cal.paired_factors(ref, self.load(records("docker", build="b" * 16)), base)
        with self.assertRaisesRegex(ValueError, "Docker runs"):
            cal.paired_factors(ref, base, ref)
        bad = records()
        bad[0] = records("docker")[0]
        with self.assertRaises(ValueError):
            self.load(bad)

    def test_archive_uses_reference_build_and_rejects_overwrite(self):
        with tempfile.TemporaryDirectory() as tmp, patch.object(cal, "ARCHIVE", Path(tmp)):
            host = self.load(records("docker"))
            device = self.load(records())
            with self.assertRaises(ValueError):
                cal.save_baseline(host)
            with self.assertRaises(ValueError):
                cal.save_baseline(device)
            host.frames *= 240
            host.finished, host.hits = True, 1
            host.path = Path(tmp) / "input.log"
            host.path.write_bytes(b"recorded")
            with contextlib.redirect_stdout(io.StringIO()):
                cal.save_baseline(host)
            self.assertEqual(cal.baseline_path(device).read_bytes(), b"recorded")
            with self.assertRaises(FileExistsError):
                cal.save_baseline(host)

    def test_reject_damage_or_loss(self):
        good = records()
        for lines in (good[:-1], good[:5] + good[6:], good[:6] + good[5:],
                      good + good, [r.replace("40000000,", "33333333,", 1) for r in good],
                      good[:-1] + [good[-1].replace("draws=600", "draws=601")],
                      good[:5] + [good[5].rsplit(",", 1)[0]] + good[6:]):
            with self.assertRaises(ValueError):
                self.load(lines)


if __name__ == "__main__":
    unittest.main()
