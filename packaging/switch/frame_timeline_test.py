"""Tiny independent CPU/GPU clocks. No console, game files or prior run required."""
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest

from frame_timeline import (
    DISPATCH, interval_floor, missing, read_events, split_cpu, split_gap, split_main, split_overlap,
    split_present, worst_run, write_html
)


def sample(**changes):
    row = dict(attempt=8, cpu_submit_ns=1060, cpu_swap_request_ns=1030,
               logic_begin_ns=993, kick_ns=1002, first_ready_ns=1004, ready_to_render_ns=3,
               render_begin_ns=1007, prepared_ns=1010, cpu_replay_offset_ns=2,
               cpu_finish_begin_offset_ns=3, cpu_finish_end_offset_ns=5,
               render_queued_ns=1038, render_dequeued_ns=1045,
               acquire_begin_ns=1048, acquire_end_ns=1052, probe_begin_ns=1058,
               first_submit_ns=1060, submit_return_ns=1063, present_begin_ns=1070,
               present_end_ns=1080, pacing_ns=5, gap_ns=45,
               gpu_list_begin_ns=10090, gpu_between_ns=90, device_clock_ns=10040,
               has_transfer=1, queue_top_ns=10051, transfer_begin_ns=10058,
               transfer_end_ns=10077, main_top_ns=10086)
    row.update(changes)
    return row


class TestTimeline(unittest.TestCase):
    def test_worst_run(self):
        # Select by summed excess. Count neither missing observations nor
        # the shorter gap immediately following a delayed presentation.
        rows = [dict(attempt=i, gpu_main_ns=ns) for i, ns in enumerate(
            [19_000_000, 19_000_000, 18_181_818, 21_000_000, None,
             20_000_000, 20_000_000, 7_000_000], 1)]
        self.assertEqual(worst_run(rows, "gpu_main_ns", 55), (6, 7, 200_000_000))
        self.assertIsNone(worst_run(rows, "gap_ns", 55))
        self.assertIsNone(worst_run(rows, "gpu_main_ns", 45))
        self.assertEqual(worst_run([dict(attempt=1, gap_ns=18_181_819)], "gap_ns", 55),
                         (1, 1, 45))

    def test_interval_floor(self):
        rows = [dict(attempt=a, gap_ns=18_181_818, contiguous=1) for a in range(41, 44)]
        self.assertEqual(interval_floor(rows, "switch", 41, 43, 55), (18_181_818, 0))
        rows[0]["gap_ns"] += 1
        rows[1]["gap_ns"] = 1_000_000
        self.assertEqual(interval_floor(rows, "switch", 41, 43, 55), (18_181_819, 1))
        self.assertEqual(interval_floor(rows[:1], "switch", 41, 41, 55), (18_181_819, 1))
        for invalid in [rows[1:], rows[::2], rows[::-1], [rows[0]] * 3,
                        [dict(rows[0], contiguous=0), *rows[1:]],
                        [*rows[:-1], dict(rows[-1], gap_ns=0)]]:
            with self.assertRaises(ValueError):
                interval_floor(invalid, "switch", 41, 43, 55)
        for args in [("docker", 41, 43, 55), ("switch", 41, 43, 0),
                     ("switch", None, 43, 55), ("switch", 41, None, 55)]:
            with self.assertRaises(ValueError):
                interval_floor(rows, *args)

    def test_bounded_clock(self):
        r = sample()
        split_gap(r)
        self.assertEqual(r["gap_status"], "bracketed")
        self.assertEqual([r[f"gap_{k}_ns"] for k in
                          ("before_submit", "clock_uncertain", "submit_to_top", "top_to_begin",
                           "transfer", "to_main_top", "main_top_to_begin")], [40, 2, 9, 7, 19, 9, 4])
        self.assertEqual((r["submit_to_top_min_ns"], r["submit_to_top_max_ns"]), (9, 11))
        self.assertEqual((r["main_start_min_ns"], r["main_start_max_ns"]), (48, 50))
        self.assertNotIn("gap_unknown_ns", r)

    def test_queue_ahead_of_previous_completion(self):
        r = sample(queue_top_ns=9998, device_clock_ns=9990, main_top_ns=10069)
        split_gap(r)
        self.assertEqual(r["gap_before_submit_ns"], 0)
        self.assertEqual(r["gap_submit_to_top_ns"], 0)
        self.assertEqual(r["gap_top_to_begin_ns"], 58)
        self.assertEqual(r["gap_main_top_to_begin_ns"], 13)

    def test_no_copy_and_zero_gap(self):
        r = sample(has_transfer=0, queue_top_ns=10086)
        split_gap(r)
        self.assertNotIn("gap_transfer_ns", r)
        self.assertEqual(r["gap_top_to_begin_ns"], 4)
        r = sample(has_transfer=0, gpu_between_ns=0)
        split_gap(r)
        self.assertEqual(r["gap_before_submit_ns"], 0)

    def test_missing_or_invalid_counter(self):
        for stamp in (0, 12000):
            r = sample(queue_top_ns=0, device_clock_ns=stamp, main_top_ns=0)
            split_gap(r)
            self.assertEqual((r["gap_unknown_ns"], r["gap_transfer_ns"], r["gap_after_transfer_ns"]),
                             (58, 19, 13))
            self.assertNotIn("gap_before_submit_ns", r)
            self.assertNotIn("main_start_min_ns", r)
            self.assertTrue(missing(r, "switch"))
        r = sample(queue_top_ns=0)
        split_gap(r)
        self.assertEqual(r["gap_status"], "bracketed_no_top")
        self.assertEqual(r["gap_post_submit_ns"], 16)
        r = sample(transfer_end_ns=10091)
        split_gap(r)
        self.assertEqual(r["gap_unknown_ns"], 90)
        self.assertNotIn("gap_transfer_ns", r)
        r = sample()
        del r["has_transfer"]
        split_gap(r)
        self.assertEqual(r["gap_status"], "no_dispatch")
        self.assertEqual(r["gap_unknown_ns"], 90)

    def test_clip_overlap(self):
        r = sample()
        split_gap(r)
        segments = split_cpu(r, dict(cpu_submit_ns=1000))
        self.assertEqual(r["cpu_cycle_ns"], 60)
        self.assertEqual(r["cycle_logic_ns"], 2)
        self.assertEqual(r["cycle_wake_ns"], 3)
        self.assertEqual(r["cycle_queue_ns"], 7)
        self.assertEqual(r["cycle_clock_ns"], 2)
        self.assertEqual(r["cycle_record_ns"], 20)
        split_overlap(r, segments)
        self.assertEqual(r["pre_record_ns"], 10)
        self.assertEqual(r["pre_queue_ns"], 7)
        self.assertEqual(r["pre_unassigned_ns"], 2)
        self.assertEqual(r["pre_clock_ns"], 0)
        split_present(r)
        self.assertEqual(r["delivery_to_request_ns"], 0)
        self.assertEqual(r["delivery_to_submit_ns"], 25)
        self.assertEqual(r["delivery_driver_ns"], 3)
        self.assertEqual(r["delivery_to_present_ns"], 2)
        self.assertEqual(r["delivery_pacing_ns"], 5)
        self.assertEqual(r["delivery_present_ns"], 10)

    def test_incomplete_frames_and_reordered_phases(self):
        r = sample(gpu_main_ns=38)
        split_main(r, dict(composite=10, ui=30, focus=17, focus_done=19, end=38))
        self.assertEqual(r["main_composite_ns"], 7)
        self.assertEqual(r["main_focus_ns"], 2)
        self.assertEqual(r["main_ui_ns"], 8)
        self.assertNotIn("main_shadow_ns", r)
        r = sample(gpu_main_ns=66)
        split_main(r, {})
        self.assertEqual(r["main_unknown_ns"], 66)
        self.assertIsNone(split_cpu(r, None))
        self.assertNotIn("cpu_cycle_ns", r)
        with self.assertRaises(ValueError):
            split_cpu(r, dict(cpu_submit_ns=1061))
        with self.assertRaises(ValueError):
            split_main(r, dict(ui=80, end=66))

    def test_present_queue_counters(self):
        with TemporaryDirectory() as d:
            log = Path(d) / "ng2.log"
            log.write_text("NG2 NX delivery attempt_ns=8/1070/1080/5/1/2/1/7,9/1082/1094/0\n")
            _, delivery, _ = read_events(log)
            self.assertNotIn("kickoff_calls", delivery[9])
            row = sample(**delivery[8])
            split_present(row)
            self.assertEqual(row["present_status"], "single_pair")
            self.assertEqual(row["present_kickoff_ns"], 2)
            self.assertEqual(row["present_window_ns"], 7)
            self.assertEqual(row["present_other_ns"], 1)
            self.assertEqual(row["delivery_present_ns"], 10)
            html = log.with_suffix(".html")
            write_html(html, [row], "switch", "mock")
            self.assertIn('"present_status"', html.read_text().split("keys=")[1].split(",data=")[0])
            for changes in [dict(kickoff_calls=2), dict(window_calls=0),
                            dict(window_ns=0), dict(window_ns=10)]:
                row = sample(**(delivery[8] | changes))
                split_present(row)
                self.assertNotEqual(row["present_status"], "single_pair")
                self.assertNotIn("present_other_ns", row)
                self.assertEqual(row["delivery_present_ns"], 10)
            log.write_text("NG2 NX delivery attempt_ns=8/1070/1080/5/1/2/1\n")
            with self.assertRaises(ValueError):
                read_events(log)

    def test_wire_format(self):
        r = sample()
        dispatch = "NG2 NX dispatch v1=" + "/".join(str(r[k]) for k in DISPATCH) + "\n"
        with TemporaryDirectory() as d:
            log = Path(d) / "ng2.log"
            log.write_text(dispatch + "NG2 NX delivery attempt_ns=8/1070/1080/5\n"
                           "NG2 NX route tick_stage_xyz=7/83/-1/2/3.5\n")
            records, returns, positions = read_events(log)
            self.assertEqual(records[8]["main_top_ns"], 10086)
            self.assertEqual(returns[8]["pacing_ns"], 5)
            self.assertEqual(positions[7]["z"], 3.5)
            for text in (dispatch*2, "NG2 NX dispatch v1=8/0/1\n",
                         "NG2 NX route tick_stage_xyz=7/83/0/nan/1\n"):
                log.write_text(text)
                with self.assertRaises(ValueError):
                    read_events(log)


if __name__ == "__main__":
    unittest.main()
