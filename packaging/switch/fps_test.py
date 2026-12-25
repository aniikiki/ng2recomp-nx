"""Exercise the Switch timing CLI with synthetic windows."""
import subprocess
import re
import sys
import tempfile
import unittest
from pathlib import Path


DEVICE = "NG2 NX M4 - TU3, deko3d, 960x540, 60 Hz, v0.1.2"


def sample(second, scene="cutscene", frames=30, ms=1000, p95=33.33, peak=33.33, failures=0):
    fps = 1000 * frames / ms
    return (f"[2026-12-23 00:00:{second:02}.000] NG2 NX FPS scene={scene} fps={fps:.2f} "
            f"logic_hz=60 frames={frames} window_ms={ms} p95_ms={p95} max_ms={peak} "
            f"ge25ms={frames} ge50ms={int(peak >= 50)} repeats=0 failures={failures}")


class TimingTest(unittest.TestCase):
    def report(self, *records, code=0, banner=DEVICE, args=("--check-30",), exact=True):
        with tempfile.TemporaryDirectory() as directory:
            log = Path(directory) / "game.log"
            rows = [banner]
            seq, end = 0, 1
            for line in records:
                if "max_ns=" in line:
                    seq = int(re.search(r"seq=(\d+)", line)[1])
                    end = int(re.search(r"end_frame=(\d+)", line)[1])
                if exact and "NG2 NX FPS scene=" in line and "max_ns=" not in line:
                    n = int(re.search(r"frames=(\d+)", line)[1])
                    peak = round(float(re.search(r"max_ms=([\d.]+)", line)[1]) * 1e6)
                    seq += 1
                    end += n
                    line += (f" seq={seq} intervals={n} end_frame={end} peak_frame={end}"
                             f" max_ns={peak} over_budget={int(peak > 33_333_333)}")
                rows.append(line)
            log.write_text("\n".join(rows))
            result = subprocess.run([sys.executable, Path(__file__).with_name("fps.py"), *args, log],
                                    capture_output=True, text=True)
        self.assertEqual(result.returncode, code, result.stdout + result.stderr)
        return result.stdout + result.stderr

    def test_profile_coverage(self):
        def window(s, cpu):
            return (f"==== {s} s | mode: normal | game 35.2 fps | CPU total {cpu}% | "
                    "faults/s: emulated read 0, SDK handler 0")
        queue = "     libnx per second: window queue 35.2 (0 ms)"
        records = (window(10, 99), queue, window(10, 180),
                   "     audio: 1884 client blocks mixed, 4 requests without data",
                   "     audio gaps: 2 mix dropouts",
                   "     clocks: process cores 3 (mask 0x7)", queue,
                   '-- thread 1 "XMA Decoder (ABC)": CPU 4.0% | priority 0x2B',
                   '-- thread 2 "Log writer": CPU 0.0% | priority 0x3B',
                   '-- thread 3 "X83773EC8 (A)": CPU 23.2% | preferred core 1, mask 0x6',
                   '-- thread 4 "X822F27B8 (B)": CPU 21.0% | preferred core -1, mask 0x7',
                   '-- thread 5 "X822F27B8 (C)": CPU 25.4% | preferred core -1, mask 0x7',
                   '-- thread 6 "unnamed": CPU 0.0% | preferred core -1, mask 0xf',
                   window(5, 120), queue,
                   '-- thread 1 "XMA Decoder (ABC)": CPU 1.0% | priority 0x2B',
                   window(10, 200))
        text = self.report(*records, args=("--profile", "--last", "2"))
        self.assertIn("CPU total mean=160.0%", text)
        self.assertIn("process masks 0x7", text)
        self.assertIn("XMA Decoder mean=3.0%", text)
        self.assertIn("guest XAudio2 mean=23.2%", text)
        self.assertIn("guest job workers mean=46.4%", text)
        self.assertIn("CPU 3 allowed or preferred in sampled masks (execution unverified) unnamed", text)
        self.assertIn("Log writer mean=0.0% range=0.0–0.0% windows=1/2", text)
        self.assertIn("blocks=1884 requests_without_data=4 mix_dropouts=2 windows=1/2", text)
        self.assertNotIn("Audio Worker", text)

    def test_budget(self):
        partial = self.report(sample(1), sample(2, "gameplay"), code=1)
        self.assertIn("cutscene: OK", partial)
        self.assertIn("Missing the start of Chapter 1", partial)
        self.assertIn("gameplay: FAIL", self.report(sample(1), sample(2, "gameplay", ms=1000.1), code=1))

    def test_fast_windows_do_not_mask_slow_ones(self):
        output = self.report(sample(1, frames=60), sample(2, frames=20), sample(3, frames=24),
                             sample(4, "mixed"), sample(5, frames=22), sample(7, frames=23),
                             sample(8, frames=55), sample(9, "gameplay"), code=1)
        self.assertIn("fps=34.00", output)
        self.assertIn("below_30_s=4.000  longest_below_30_s=2.000 lines=3-4", output)
        self.assertIn("slowest_end=2026-12-23T00:00:02.000", output)

    def test_stutters_and_failures(self):
        for row in [sample(1, p95=34, peak=35), sample(1, peak=50), sample(1, failures=1)]:
            self.assertIn("cutscene: FAIL", self.report(row, sample(2, "gameplay"), code=1))

    def test_missing_or_wrong_source(self):
        self.assertIn("gameplay: missing", self.report(sample(1), code=1))
        self.assertIn("cutscene: missing", self.report(sample(1, "gameplay"), code=1))
        self.report(sample(1), sample(2, "gameplay"), banner="Linux smoke test", code=2)
        self.report(sample(1).replace("fps=30.00", "fps=nan"), code=2)
        self.report(sample(1), args=("--check-30", "--profile"), code=2)
        self.report(sample(1), DEVICE, sample(2, "gameplay"), code=2)

    def test_single_late_frame(self):
        # Both peaks print as 33.33. The nanosecond counts straddle the budget.
        a = sample(1, frames=55, p95=19) + " seq=1 intervals=55 end_frame=56 peak_frame=50"
        self.assertIn("cutscene: OK", self.report(a + " max_ns=33333333 over_budget=0",
                                                  sample(2, "gameplay"), code=1))
        out = self.report(a + " max_ns=33333334 over_budget=1", sample(2, "gameplay"), code=1)
        self.assertIn("peak_frame=50", out)
        self.assertIn("over_budget=1", out)
        self.assertIn("All presents  intervals=85  over_budget=1  slowest_scene=cutscene", out)
        self.assertIn("min_frame_fps=29.999999", out)
        self.report(a + " max_ns=33333334 over_budget=0", sample(2, "gameplay"), code=2)

    def test_sixty_hz_boundary(self):
        args = ("--check-60",)
        base = (sample(1, frames=60, p95=16.67, peak=16.67) +
                " seq=1 intervals=60 end_frame=61 peak_frame=17 budget_ns=16666666")
        ok = base + " max_ns=16666666 over_budget=0"
        late = base + " max_ns=16666667 over_budget=1"
        self.assertIn("cutscene: OK", self.report(ok, args=args, code=1))
        self.assertIn("cutscene: FAIL", self.report(late, args=args, code=1))
        self.report(late.replace("over_budget=1", "over_budget=0"), args=args, code=2)
        self.report(ok.replace("budget_ns=16666666", "budget_ns=16666667"), args=args, code=2)
        self.report(sample(1), args=args, code=2)

    def test_detailed_batches(self):
        row = (sample(1, frames=3, peak=500, p95=500) +
               " seq=1 intervals=3 end_frame=4 peak_frame=3 max_ns=500000000 over_budget=2"
               " peak_acquire_ns=20 peak_present_ns=50")
        batch = "NG2 NX intervals seq=1 first=2 ns=33333333,500000000,466666667"
        peak = ("NG2 NX peak seq=1 frame=3 scene=cutscene event=0003 tick=123 gap_ns=500000000"
                " draws=700 textures=2 pipelines=0 shaders=1 acquire_ns=20 present_ns=50"
                " draw_ns=14250000 fence_ns=2100000")
        args = ("--details",)
        output = self.report(row, batch, peak, args=args)
        legacy = self.report("NG2 NX perf.flag enabled format=2 budget_ns=33333333",
                             row, batch, peak, args=("--check-60",), code=1)
        self.assertIn("All presents  intervals=3  over_budget=3", legacy)
        newer = row.replace("over_budget=2", "over_budget=3 budget_ns=16666666")
        compat = self.report("NG2 NX perf.flag enabled format=2 budget_ns=16666666",
                             newer, batch, peak, code=1)
        self.assertIn("All presents  intervals=3  over_budget=2", compat)
        self.assertIn("Verified 3 ordered intervals", output)
        self.assertIn("frame=3 event=0003", output)
        self.assertIn("draw=14.250 fence=2.100", output)
        for bad in (batch.replace("33333333", "33333334"), batch.replace("first=2", "first=3"),
                    batch.replace("500000000", "499999999"), batch.rsplit(",", 1)[0], ""):
            self.report(row, bad, peak, args=args, code=2)
        for bad in (peak.replace("frame=3", "frame=2"), peak.replace("acquire_ns=20", "acquire_ns=2"),
                    peak.replace("scene=cutscene", "scene=menu"), ""):
            self.report(row, batch, bad, args=args, code=2)
        self.report(row, batch, peak, batch, args=args, code=2)
        self.report(row, batch, peak, peak, args=args, code=2)
        # The Switch acceptance check must fail closed on a truncated trace.
        self.report("NG2 NX perf.flag enabled format=1", row, batch, code=2)

    def test_transitions_and_missing_coverage(self):
        for scene in ("mixed", "menu", "other"):
            self.report(sample(1), sample(2, scene, frames=50, p95=20, peak=40),
                        sample(3, "gameplay"), code=1)
        self.assertIn("missing exact interval counts",
                      self.report(sample(1), sample(2, "gameplay"), exact=False, code=1))
        self.report(sample(1), sample(2, "gameplay") +
                    " seq=3 intervals=30 end_frame=61 peak_frame=32 max_ns=33330000 over_budget=0",
                    code=2)

    def test_command_deltas_are_per_window(self):
        def counters(seq, draws):
            return (f"NG2 NX deko totals seq={seq} draws={draws} full={seq * 2} "
                    f"fragments={seq} invalidate=5 uploads={seq * 3} compiles=326")

        def run(first, last):
            return self.report(sample(1), first, sample(2, frames=50, p95=20, peak=40),
                               last, sample(3, "gameplay"), code=1)

        text = run(counters(1, 7000), counters(2, 24500))
        self.assertIn("cutscene: FAIL", text)
        self.assertIn("deko3d peak window seq=2 frames=50 draws=17500 full=2 "
                      "fragments=1 invalidate=0 uploads=3 compiles=0", text)
        for first in ("", counters(1, 40000), "NG2 NX deko totals seq=1 draws="):
            self.assertNotIn("deko3d peak window", run(first, counters(2, 24500)))

    def test_chapter_one_skip_and_truncation(self):
        start = ["NG2 NX: scenario 9 entry FFFF", "NG2 NX: hud=false menu=false cutscene=true event=0003"]
        end = ["NG2 NX: hud=true menu=false cutscene=false event=FFFF",
               "NG2 NX: player hit target=1234ABCD segments=21->17", sample(3, "gameplay")]
        short = self.report(*start, sample(1), *end, code=1)
        self.assertIn("Insufficient coverage", short)
        full = [sample(i).replace("00:00:", f"00:{minute:02}:")
                for minute in range(2) for i in range(60)]
        self.report(*start, *full, sample(3, "gameplay"), code=1)
        self.assertIn("after a player hit",
                      self.report(*start, *full, end[0], end[2], end[1], code=1))
        self.report(*start, *full, end[0], end[1].replace("21->17", "21->21"), end[2], code=1)
        self.assertIn("logic_ticks=7200", self.report(*start, *full, *end))
        self.report(*start, *full, "NG2 NX: scenario 62 entry FFFF", *end, code=2)
        self.report(*start, *full, sample(1, "mixed", frames=60, peak=34), *end, code=1)

    def test_summary_remains_descriptive(self):
        self.assertIn("min_window_fps=20.00", self.report(sample(1, frames=20), args=()))


if __name__ == "__main__":
    unittest.main()
