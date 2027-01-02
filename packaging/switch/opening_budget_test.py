import io
import unittest

from opening_trace import ready_spans, replay_batch, replay_summary, stream_batch, asset_batch
from opening_trace import replay_cpu_batch, join_replay_cpu
from opening_budget import (Capacity, deadlines, envelope, first_pass_limits, fixed_work, improvement_checks,
                            measured_swap_intervals, paired_changes, pass_differences, reference_changes,
                            regression_history, replay_timeline)


def frame(i, update, slot, gap, queued, gpu=13):
    return dict(attempt=i, update=update, slot=slot, gap_ns=gap*10**6, gpu_ns=gpu*10**6,
                replay_offset_ns=queued*10**6, record_ns=15*10**6, producer_ns=15*10**6,
                worker_ns=12*10**6)


class Opening(unittest.TestCase):
    def setUp(self):
        self.rows = [frame(1, 1, 0, 25, 4), frame(2, 1, 1, 16, 0), frame(3, 2, 0, 27, 4)]

    def test_aligned_replay_cpu(self):
        def batch(sample="620/90/8"):
            return ",".join(f"{i}/{sample if i != 8 else '-1/-1/-1'}" for i in range(1, 33))
        rows = {i: dict(replay_span_ns=1000, empty_ns=300, tail_ns=120, empty_waits=1) for i in (7, 8)}
        join_replay_cpu(rows, {})
        self.assertNotIn("replay_cpu_ns", rows[7])
        samples = {}
        replay_cpu_batch(batch(), samples, rows)
        join_replay_cpu(rows, samples)
        self.assertNotIn("replay_cpu_ns", rows[8])
        self.assertEqual((rows[7]["replay_non_cpu_ns"], rows[7]["replay_tail_non_cpu_ns"]), (80, 30))
        with self.assertRaises(ValueError):
            replay_cpu_batch(batch(), samples, rows)
        for invalid in (batch("12/13/0"), batch("5/-1/2"), batch("620/121/1"),
                        batch("681/90/1"), batch("620/90/701"), batch().rsplit(",", 1)[0]):
            with self.assertRaises(ValueError):
                samples = {}
                replay_cpu_batch(invalid, samples, rows)
                join_replay_cpu(rows, samples)

    def test_asset_batches(self):
        batch = ",".join(f"{i}/8192/65536" for i in range(1, 33))
        items = {}
        asset_batch(batch, items, {1})
        self.assertEqual(items, {1: dict(attempt=1, resident_vertex_bytes=8192, resident_texture_bytes=65536)})
        recent = ",".join(f"{i}/8192/65536/1234" for i in range(1, 33))
        new = {}
        asset_batch(recent, new, {2})
        self.assertEqual(new[2]["resident_index_bytes"], 1234)
        for malformed in (recent[:-5], recent.replace("/1234", "/-1", 1)):
            with self.assertRaises(ValueError):
                asset_batch(malformed, {}, {1})
        for malformed in (batch.split(",", 1)[1], batch.replace("32/8192", "32/-1"),
                          batch.replace("32/8192", "29/8192")):
            with self.assertRaises(ValueError):
                asset_batch(malformed, {}, {1})
        with self.assertRaises(ValueError):
            asset_batch(batch, items, {1})

    def test_primary_stream_batches(self):
        def batch(counts):
            return ",".join(f"{i}/{counts}" for i in range(1, 33))
        new, old = {}, {}
        stream_batch(batch("8192/2048/4096"), new, {1})
        stream_batch(batch("8192/2048"), old, {1})
        self.assertEqual(new[1].pop("stream_queued_bytes"), 4096)
        self.assertEqual(new, old)
        for bad in ("8192/-1", "2048/8192", "8192/0/3145729"):
            with self.assertRaises(ValueError):
                stream_batch(batch(bad), {}, {2})
        with self.assertRaises(ValueError):
            stream_batch(batch("0/0/0"), old, {1})

    def test_replay_rows_validate_every_attempt_before_selection(self):
        def batch(first=1, sample="900/2/40/9000/1500/6000/70/80/50/100/25"):
            return ",".join(f"{i}/{sample}" for i in range(first, first + 32))

        target = {}
        ids = {32, 33}
        replay_batch(batch(), target, ids)
        replay_batch(batch(33, "24/0/0/500/0/500/0/0/0/0/0"), target, ids)
        self.assertEqual(list(target), [32, 33])
        self.assertEqual(target[32]["last_wait_prefix"], 40)
        self.assertEqual(target[33]["empty_ns"], 0)
        rows = [dict(target[32], slot=0), dict(target[33], slot=1), dict(slot=0)]
        a, b = replay_summary(rows)
        self.assertEqual((a["observed"], a["total"], a["waits"]), (1, 2, 1))
        self.assertEqual((b["observed"], b["total"], b["waits"]), (1, 1, 0))
        self.assertEqual((a["tail_ms"], a["vertex_mb"]), (.006, .00007))
        self.assertEqual(list(replay_summary(self.rows)), [])
        with self.assertRaises(ValueError):
            replay_batch(batch(), target, ids)
        for invalid in (batch().replace("3/900/", "13/900/", 1), batch().split(",", 1)[1],
                        batch().replace("/6000/", "/8000/", 1), batch().replace("/40/", "/910/", 1),
                        batch().replace("/50/", "/90/", 1), batch().replace("/100/", "/10/", 1),
                        batch().replace("/1500/", "/-1/", 1), batch().replace("/2/40/", "/0/40/", 1)):
            with self.assertRaises(ValueError):
                replay_batch(invalid, {}, ids)

    def test_ready_must_belong_to_this_kick_and_wait(self):
        row = dict(slot=0, first_ready_ns=105, render_begin_ns=110, frame_wait_ns=20)
        self.assertEqual(ready_spans(row), {})
        row["kick_ns"] = 100
        self.assertEqual(ready_spans(row), dict(kick_to_ready_ns=5, ready_to_render_ns=5))
        for ns in (0, 99, 111):
            self.assertEqual(ready_spans(dict(row, first_ready_ns=ns)), {})
        self.assertEqual(ready_spans(dict(row, frame_wait_ns=4)), {})
        self.assertEqual(ready_spans(dict(row, slot=1)), {})
        self.assertEqual(ready_spans(dict(row, first_ready_ns=110))["ready_to_render_ns"], 0)

    def test_limits_keep_single_pictures_long_frames_and_gpu_floor(self):
        rows = [dict(r, frame_wait_ns=5_000_000) for r in self.rows]
        rows[0]["gpu_ns"] = 18_000_000
        rows[1]["gap_ns"] = 100_000_000  # Second picture is outside this test.
        handoff, queue, both = first_pass_limits(rows)
        self.assertEqual([x["mean_ms"] for x in (handoff, queue, both)], [21, 22, 18])
        self.assertEqual((both["count"], both["late"], both["worst_ms"]), (2, 2, 18))
        self.assertEqual(queue["worst_update"], 2)
        self.assertEqual(list(first_pass_limits(self.rows)), [])
        rows[2]["frame_wait_ns"] = -1
        with self.assertRaises(ValueError):
            list(first_pass_limits(rows))

    def test_first_pass_cost_uses_observed_pairs_only(self):
        first, second, single = [dict(r, draws=1000, vertices=20000, frame_wait_ns=0,
                                      sync_us=200, texture_us=800) for r in self.rows]
        first.update(frame_wait_ns=5500000, texture_us=3100, sync_us=2000)
        single.update(gap_ns=90000000, texture_us=9000)
        all_pairs, similar = pass_differences([first, second, single])
        for report in (all_pairs, similar):
            self.assertEqual((report["count"], report["heavier"]), (1, 1))
            self.assertEqual(report["gap_ms"], 9)
            self.assertEqual(report["texture_ms"], 2.3)
            self.assertEqual(report["sync_ms"], 1.8)
            self.assertEqual(report["remainder_ms"], -0.5)
        second["draws"] = 600
        self.assertEqual(len(list(pass_differences([first, second, single]))), 1)
        del first["frame_wait_ns"]
        self.assertEqual(list(pass_differences([first, second, single])), [])
        self.assertEqual(list(pass_differences([first])), [])

    def test_swap_interval_join_preserves_sign_and_order(self):
        ref = [dict(r, draws=1000, vertices=20000, age_us=8000) for r in self.rows]
        prior = [dict(r, age_us=10000) for r in ref]
        current = [dict(ref[0], age_us=27000), dict(ref[2], draws=800, attempt=2)]
        splits = list(measured_swap_intervals(ref, prior, current))
        self.assertEqual(len(splits), 6)  # No matched second pass.
        self.assertEqual([s["matched"] for s in splits], [2]*3 + [1]*3)
        self.assertEqual([s["after_ms"] for s in splits], [8, 10, 17.5, 8, 10, 27])
        self.assertEqual(splits[-1]["before_ms"], -2)
        for entry in splits:
            self.assertEqual(entry["before_ms"] + entry["after_ms"], entry["gap_ms"])
            self.assertEqual(entry["gpu_ms"], 13)
        current[1]["age_us"] = -1
        with self.assertRaises(ValueError):
            list(measured_swap_intervals(ref, prior, current))

    def test_fast_frame_cannot_cancel_missed_budget(self):
        summary = fixed_work(self.rows, [25000000, 5000000, 12000000])
        self.assertGreater(summary["fps"], 60)
        self.assertEqual(summary["late"], 1)
        self.assertAlmostEqual(summary["over_ms"], 25 - 1000 / 60)
        self.assertEqual(summary["peak_over_ms"], summary["over_ms"])
        self.assertEqual(summary["missing"], 1)

    def test_shared_losses_and_new_losses(self):
        base = [dict(r, draws=1000, vertices=20000) for r in self.rows]
        previous = [dict(r, gap_ns=n * 10**6) for r, n in zip(base, (27, 20, 24))]
        current = [dict(r) for r in base]
        current[-1]["draws"] = 980
        current[1]["vertices"] = 20101
        items = list(regression_history(base, previous, current, [26e6, 16e6, 28e6]))
        self.assertEqual(len(items), 4)
        a, b, c, d = items
        self.assertEqual((a["remaining"], a["improved"], a["new"], a["worst_update"]), (1, 1, 1, 1))
        self.assertEqual((b["common"], b["new"]), (2, 1))
        self.assertEqual((c["recovered"], c["remaining"]), (1, 0))
        self.assertEqual((d["common"], d["dissimilar"], d["recovered"]), (0, 1, 0))

    def test_missing_second_is_unresolved(self):
        base = [dict(r, draws=1000, vertices=20000) for r in self.rows]
        previous = [dict(r, gap_ns=r["gap_ns"] + 1) for r in base]
        current = [base[0], dict(base[2], attempt=2)]
        intervals = [25e6, 27e6]
        for item in regression_history(base, previous, current, intervals):
            self.assertEqual(item["previous_losses"], item["absent"] + item["dissimilar"] +
                             item["recovered"] + item["remaining"])
            self.assertEqual(item["absent"], item["slot"])
        with self.assertRaises(ValueError):
            list(regression_history(base, previous[:-1], current, intervals))
        with self.assertRaises(ValueError):
            list(regression_history(base, previous, current, [25e6, float("nan")]))

    def test_measured(self):
        a, b = envelope(self.rows, ((1, 1), (1, 1)))
        self.assertEqual(a, b)
        self.assertEqual(a, envelope(self.rows)[0])
        self.assertEqual(a.first, 26_000_000)
        self.assertEqual(a.second, 16_000_000)
        self.assertAlmostEqual(a.fps, 43.75)
        self.assertAlmostEqual(a.deficit_ms, 8 + 2/3)

    def test_queue_absorbs_savings(self):
        independent, serial = envelope(self.rows, ((.8, 1), (.8, 1)))
        self.assertEqual(independent.first, 26_000_000)
        self.assertEqual(serial.first, 23_000_000)
        self.assertEqual(independent.second, 16_000_000)
        self.assertEqual(serial.second, 13_000_000)
        self.assertEqual(independent.gpu_first, serial.gpu_first)
        self.assertEqual(serial.gpu_second, 13_000_000)

    def test_worker_waits_for_producer(self):
        a, b = envelope(self.rows, ((1, .5), (1, .5)))
        self.assertEqual(a, b)
        self.assertEqual(a.first, 22_000_000)
        self.assertEqual(a.second, 16_000_000)

    def test_hitch_and_gpu_limit(self):
        self.rows[2]["gap_ns"] = 75_000_000
        self.assertAlmostEqual(envelope(self.rows)[0].fps, 20)
        self.assertEqual(Capacity(5e6, 5e6, 25e6, 25e6).fps, 40)
        self.assertEqual(Capacity(5e6, 5e6, 8e6, 8e6).fps, 60)

    def test_capacity_can_hide_late_intervals(self):
        rows = [frame(40, 5, 0, 19, 3), frame(41, 5, 1, 10, 0, gpu=17),
                frame(42, 6, 0, 20, 3)]
        self.assertEqual(envelope(rows)[0].fps, 60)
        slow, fast = deadlines(rows, ((.8, 1), (.8, 1)))
        self.assertEqual(slow, dict(late=2, gpu_late=1, worst_ms=20, attempt=42, missing=1))
        self.assertEqual(fast, dict(late=1, gpu_late=1, worst_ms=17, attempt=42, missing=1))

    def test_incomplete(self):
        for rows in (self.rows[:1], self.rows[::2], self.rows[1:], [*self.rows, self.rows[-1]],
                     [self.rows[0], dict(self.rows[1], gpu_ns=None)]):
            with self.assertRaises(ValueError):
                envelope(rows)
        with self.assertRaises(ValueError):
            envelope(self.rows, ((1, 1), (1, float("nan"))))

    def test_replay_checks_every_picture(self):
        self.rows[0].update(frame_wait_ns=2_000_000, kick_to_render_ns=1_000_000)
        self.rows[1]["gpu_ns"] = 18_000_000
        lines = [
            "attempt,update,slot,gpu_ns,original_ns,first_wait_saving_ns,"
            "fraction_producer,fraction_worker,cpu_serial_ns,cpu_shifted_ns",
            "1,1,0,13000000,25000000,1000000,0.8,1,24000000,21000000",
            "2,1,1,18000000,16000000,0,1,1,16000000,16000000",
            "3,2,0,13000000,27000000,0,1,1,27000000,27000000",
        ]

        def replay(text):
            return replay_timeline(self.rows, io.StringIO("\n".join(text)))

        result = replay(lines)
        self.assertEqual(result, [(24e6, 21e6), (18e6, 18e6), (27e6, 27e6)])
        summary = fixed_work(self.rows, [a for a, _ in result])
        self.assertAlmostEqual(summary["fps"], 1e3 / 23)
        self.assertEqual((summary["pairs"], summary["fitting"], summary["missing"]), (1, 0, 1))
        self.assertEqual((summary["late"], summary["worst_ms"], summary["attempt"]), (3, 27, 3))
        for bad in (lines[:-1], lines + [lines[-1]], [lines[0], lines[2], lines[1], lines[3]]):
            with self.assertRaises(ValueError):
                replay(bad)
        for old, new in (("18000000", "17000000"), ("25000000", "24999999"),
                         (",1000000,", ",1000001,"), (",0.8,", ",nan,"),
                         (",0,1,1,", ",1,1,1,"), ("24000000", "23000000")):
            with self.subTest(old=old), self.assertRaises(ValueError):
                replay([line.replace(old, new) for line in lines])

    def test_tower_totals_and_slow_tail_are_independent(self):
        rows = [frame(i, i, 0, 25, 4) for i in range(20)]
        before = [20_000_000] * 20
        after = [17_000_000] * 18 + [21_000_000, 24_000_000]
        report = fixed_work(rows, after)
        self.assertEqual((report["total_ms"], report["p95_ms"], report["worst_ms"]), (351, 21, 24))
        delta = paired_changes(rows, before, after)
        self.assertEqual((delta["total_ms"], delta["p95_ms"], delta["worst_ms"]), (-49, 1, 4))
        self.assertEqual(delta["new_late"], 0)
        for invalid in (0, -1, float("nan"), float("inf")):
            with self.assertRaises(ValueError):
                paired_changes(rows, before, [*after[:-1], invalid])

    def test_paired_changes_expose_hitch_despite_lower_mean(self):
        before = [25_000_000, 16_666_666, 27_000_000]
        after = [22_000_000, 16_666_667, 27_000_000]
        delta = paired_changes(self.rows, before, after)
        self.assertLess(delta["mean_us"], 0)
        self.assertEqual((delta["faster"], delta["slower"], delta["unchanged"]), (1, 1, 1))
        self.assertEqual((delta["new_late"], delta["attempt"], delta["largest_us"]), (1, 2, .001))
        with self.assertRaises(ValueError):
            paired_changes(self.rows, before, after[:-1])

    def test_improvement_needs_both_totals_and_no_new_misses(self):
        before = [25e6, 16e6, 27e6]
        self.assertEqual(improvement_checks(self.rows, before, [23e6, 16e6, 26e6]), [])
        self.assertIn("first total did not fall", improvement_checks(self.rows, before, [25e6, 15e6, 27e6]))
        self.assertIn("all total did not fall", improvement_checks(self.rows, before, before))
        self.assertIn("newly late pictures 1", improvement_checks(self.rows, before, [21e6, 17e6, 25e6]))
        with self.assertRaises(ValueError):
            improvement_checks(self.rows, before, before[:-1])

    def test_improvement_preserves_slow_frames_and_each_observed_pair(self):
        # Both second pictures are already late. Swapping a pair miss for a
        # different one cannot pass merely because the total and peak fell.
        rows = self.rows + [frame(4, 2, 1, 20, 0)]
        before = [14e6, 18e6, 27e6, 20e6]
        changes = improvement_checks(rows, before, [16e6, 18e6, 14e6, 19e6])
        self.assertEqual(changes, ["lost on-time pairs 1"])
        changes = improvement_checks(self.rows, [25e6, 16e6, 27e6], [19e6, 15e6, 28e6])
        self.assertIn("all worst_ms increased", changes)
        self.assertIn("first p95_ms increased", changes)

    def test_improvement_keeps_the_slowest_window(self):
        rows = [frame(i, i + 1, 0, 20, 0) for i in range(121)]
        before = [20e6] * 121
        after = [14e6] + [20e6] * 119 + [21e6]
        self.assertIn("slowest window regressed", improvement_checks(rows, before, after))

    def test_reference_alignment_preserves_mismatched_work_and_missing_slots(self):
        before = [dict(r, draws=100, vertices=200) for r in self.rows]
        after = [dict(r, draws=100, vertices=200) for r in (
            frame(15, 1, 0, 24, 4), frame(16, 2, 0, 26, 4), frame(17, 2, 1, 14, 0))]
        after[1]["vertices"] = 210
        first, second = reference_changes(before, after, [24_000_000, 30_000_000, 14_000_000])
        self.assertEqual((first["common"], first["comparable"], first["slower"]), (2, 1, 1))
        self.assertEqual((first["largest_us"], first["attempt"]), (3000, 16))
        self.assertEqual((second["common"], second["lost"], second["added"]), (0, 1, 1))
        self.assertNotIn("slower", second)
        for bad in (after[:1], after + [after[-1]], after[::2]):
            with self.assertRaises(ValueError):
                list(reference_changes(before, bad, [1] * len(bad)))

    def test_reference_includes_only_same_pass_ordinal(self):
        rows = [dict(r, draws=100, vertices=200) for r in self.rows]
        first, second = reference_changes(rows, rows, [24_000_000, 17_000_000, 27_000_000])
        self.assertEqual((first["faster"], first["unchanged"]), (1, 1))
        self.assertEqual((second["common"], second["new_late"]), (1, 1))
        with self.assertRaises(ValueError):
            list(reference_changes(rows, rows, [1, 2]))

    def test_observed_pair_budget(self):
        rows = self.rows + [frame(4, 3, 0, 13, 0), frame(5, 3, 1, 16, 0)]
        summary = fixed_work(rows, [r["gap_ns"] for r in rows])
        self.assertEqual((summary["pairs"], summary["fitting"], summary["missing"]), (2, 1, 1))
        self.assertAlmostEqual(summary["pair_mean_delta_ms"], 35 - 100/3)
        self.assertAlmostEqual(summary["pair_peak_delta_ms"], 41 - 100/3)
        self.assertEqual(summary["pair_peak_update"], 1)
        self.assertEqual(summary["worst_ms"], 27)
        single = fixed_work(rows[:1], [25_000_000])
        self.assertIsNone(single["pair_mean_delta_ms"])
        self.assertIsNone(single["pair_peak_update"])
        for pair in ([rows[1]], [rows[0], rows[4]], [rows[0], dict(rows[1], attempt=4)],
                     [rows[0], dict(rows[1], slot=2)], rows[:2] * 2):
            with self.assertRaisesRegex(ValueError, "consecutive"):
                fixed_work(pair, [r["gap_ns"] for r in pair])

    def test_fixed_work_sliding_window_keeps_hitch(self):
        rows = [frame(i, i // 2, i % 2, 15, 0) for i in range(122)]
        gaps = [r["gap_ns"] for r in rows]
        gaps[-1] = 75_000_000
        report = fixed_work(rows, gaps)
        self.assertEqual(report["window"], 120)
        self.assertAlmostEqual(report["slowest_fps"], 120e3 / (119*15+75))
        self.assertEqual((report["late"], report["attempt"], report["fitting"]), (1, 121, 60))


if __name__ == "__main__":
    unittest.main()
