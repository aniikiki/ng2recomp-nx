"""Measure the two-pass budget in a complete hardware opening capture."""
import argparse
import csv
from dataclasses import dataclass
from pathlib import Path
from statistics import mean

from calibrate import comparable_work, read_capture
from opening_trace import print_replay, towers

DISPLAY_NS = 1e9 / 60
PERIOD_NS = DISPLAY_NS * 2


@dataclass(frozen=True)
class Capacity:
    first: float
    second: float
    gpu_first: float
    gpu_second: float

    @staticmethod
    def rate(first, second):
        if first >= PERIOD_NS:
            return 1e9 / first
        return 30 * (1 + min(1, (PERIOD_NS - first) / second))

    @property
    def fps(self):
        return min(self.rate(self.first, self.second), self.rate(self.gpu_first, self.gpu_second))

    @property
    def deficit_ms(self):
        return (max(self.first + self.second, self.gpu_first + self.gpu_second) - PERIOD_NS) / 1e6


def _cpu_intervals(r, scale):
    producer, worker = scale
    if not all(0 < x < float("inf") for x in scale):
        raise ValueError("need positive finite CPU service ratios")
    record, queue = r["record_ns"], r["replay_offset_ns"]
    if min(record, r["producer_ns"], r["worker_ns"]) <= 0 or queue < 0:
        raise ValueError("invalid CPU service sample")
    front = (producer - 1) * min(r["producer_ns"], record)
    back = (worker - 1) * min(r["worker_ns"], record + queue)
    a = r["gap_ns"] + max(front - queue, back)
    b = r["gap_ns"] + max(front - queue, back + front)
    if min(a, b) <= 0:
        raise ValueError("extrapolation exceeds the measured interval")
    return a, b


def project_intervals(rows, ratios=None):
    """Two queue sensitivities. Neither predicts horizon decisions or scanout.

    Keep the measured presentation interval, including the handoff, fences
    and pacing. Only change the critical path up to Swap replay. A shorter
    recording can disappear into an existing queue or advance replay by
    up to the time saved. CPU thread times are simultaneous, never added.
    A ratio applies only to measured CPU service, never to GPU time.
    """
    if ratios is not None and (len(ratios) != 2 or any(
            len(pair) != 2 or not all(0 < x < float("inf") for x in pair) for pair in ratios)):
        raise ValueError("need positive finite producer and worker ratios for both slots")
    samples = []
    for i, r in enumerate(rows):
        slot = r["slot"]
        if slot not in (0, 1) or not r.get("gpu_ns") or min(r["gap_ns"], r["gpu_ns"]) <= 0:
            raise ValueError("missing measured pass or GPU time")
        if (not i and slot) or (i and (
                r["attempt"] != rows[i-1]["attempt"] + 1 or
                r["update"] != rows[i-1]["update"] + (1 - slot) or
                (slot and rows[i-1]["slot"]))):
            raise ValueError("missing or duplicated presentation")
        a = b = r["gap_ns"]
        if ratios is not None:
            a, b = _cpu_intervals(r, ratios[slot])
        samples.append((a, b, r["gpu_ns"]))
    return samples


def envelope(rows, ratios=None):
    groups = [[], []]
    for row, sample in zip(rows, project_intervals(rows, ratios), strict=True):
        groups[row["slot"]].append(sample)
    if not all(groups):
        raise ValueError("no observed second-pass cost")
    first, second = [[mean(col) for col in zip(*group)] for group in groups]
    return tuple(Capacity(first[j], second[j], first[2], second[2]) for j in (0, 1))


def deadlines(rows, ratios=None):
    """Report individual CPU timeline and GPU overruns without aligning their clocks."""
    samples = project_intervals(rows, ratios)
    if not samples:
        raise ValueError("no presentations")
    for i in range(2):
        worst = max(range(len(rows)), key=lambda n: samples[n][i])
        yield dict(
            late=sum(s[i] > DISPLAY_NS for s in samples),
            gpu_late=sum(s[2] > DISPLAY_NS for s in samples),
            worst_ms=samples[worst][i] / 1e6,
            attempt=rows[worst]["attempt"],
            missing=sum(1 if not r["slot"] else -1 for r in rows),
        )


def capture(path):
    cap = read_capture(path)
    if cap.meta["source"] != "switch" or cap.failures or cap.repeats:
        raise ValueError("requires hardware data with successful distinct presents")
    return towers(cap)


def observed(rows):
    return 1e9 / mean(r["gap_ns"] for r in rows)


def replay_timeline(rows, stream):
    """Rebuild both sensitivities from service ratios, checking every hardware ID.

    Keep the original set of presents. Applying a GPU floor to each modeled
    CPU interval is a conservative throughput scenario, not a scanout clock.
    Do not fill in unobserved passes or infer changes to pacing decisions.
    """
    project_intervals(rows)  # Validate order and continuity across the whole capture.
    if not rows:
        raise ValueError("empty capture")
    result = []
    for r, item in zip(rows, csv.DictReader(stream), strict=True):
        if any(int(item[k]) != r[k] for k in ("attempt", "slot", "update", "gpu_ns")) or (
                int(item["original_ns"]) != r["gap_ns"]):
            raise ValueError(f"mismatched hardware interval at attempt {r['attempt']}")
        wait = int(item["first_wait_saving_ns"])
        if wait < 0 or (wait and (r["slot"] or wait > min(r["frame_wait_ns"], r["kick_to_render_ns"]))):
            raise ValueError("wait reduction exceeds observed first-pass wait")
        scale = float(item["fraction_producer"]), float(item["fraction_worker"])
        a, b = _cpu_intervals(r, scale)
        pair = round(a - wait), round(b - wait)
        if min(pair) <= 0 or pair != (int(item["cpu_serial_ns"]), int(item["cpu_shifted_ns"])):
            raise ValueError(f"inconsistent CPU projection at attempt {r['attempt']}")
        result.append(tuple(max(value, r["gpu_ns"]) for value in pair))
    return result


def frame_times(intervals):
    if not intervals or any(not 0 < t < float("inf") for t in intervals):
        raise ValueError("need positive finite frame intervals")
    # Nearest rank. Even a single long frame remains in the separate maximum.
    return dict(total_ms=sum(intervals) / 1e6, mean_ms=mean(intervals) / 1e6,
                p95_ms=sorted(intervals)[(95 * len(intervals) - 1) // 100] / 1e6,
                worst_ms=max(intervals) / 1e6)


def fixed_work(rows, intervals):
    """Summarize one hypothesis over all captured pictures, including hitches."""
    if len(intervals) != len(rows) or not rows:
        raise ValueError("need one interval per picture")
    times = frame_times(intervals)
    worst = max(range(len(rows)), key=intervals.__getitem__)
    # Only observed, consecutive presentations of the same update have a
    # measured pair cost. A single picture can never pay for a missing one.
    pairs = {}
    for i, row in enumerate(rows):
        if row["slot"] == 0:
            continue
        if (row["slot"] != 1 or not i or rows[i-1]["slot"] != 0 or
                rows[i-1]["update"] != row["update"] or rows[i-1]["attempt"] + 1 != row["attempt"] or
                row["update"] in pairs):
            raise ValueError("expected a consecutive first and second picture of one update")
        pairs[row["update"]] = intervals[i-1] + intervals[i]
    peak = max(pairs, key=pairs.get) if pairs else None
    window = min(120, len(rows))
    slowest = max(sum(intervals[i:i+window]) for i in range(len(rows)-window+1))
    over = [max(0, v - DISPLAY_NS) for v in intervals]
    return dict(fps=1e9 / mean(intervals), window=window, slowest_fps=1e9 * window / slowest,
                over_ms=sum(over) / 1e6, peak_over_ms=max(over) / 1e6,
                late=sum(v > DISPLAY_NS for v in intervals),
                **times, attempt=rows[worst]["attempt"],
                pairs=len(pairs), fitting=sum(v <= PERIOD_NS for v in pairs.values()),
                pair_mean_delta_ms=(mean(pairs.values()) - PERIOD_NS) / 1e6 if pairs else None,
                pair_peak_delta_ms=(pairs[peak] - PERIOD_NS) / 1e6 if pairs else None,
                pair_peak_update=peak,
                missing=len(rows)-2*len(pairs))


def print_pair_budget(report):
    print("  all recorded pictures, total {total_ms:.3f} ms, mean {mean_ms:.3f} ms, "
          "P95 {p95_ms:.3f} ms, worst {worst_ms:.3f} ms".format(**report))
    print("  total excess over individual budgets {over_ms:.3f} ms, "
          "largest excess {peak_over_ms:.3f} ms, {missing} unobserved".format(**report))
    if report["pairs"]:
        print("  {pairs} observed pairs versus 33.333 ms, mean {pair_mean_delta_ms:+.3f} ms, "
              "worst {pair_peak_delta_ms:+.3f} ms at update {pair_peak_update}".format(**report))


def paired_changes(rows, before, after):
    """Compare two forecasts calibrated against the exact same presentations."""
    if not rows or len(rows) != len(before) or len(before) != len(after):
        raise ValueError("need both forecasts for every presentation")
    old, new = frame_times(before), frame_times(after)
    shifts = {key: new[key] - old[key] for key in new}
    changes = [b - a for a, b in zip(before, after, strict=True)]
    worst = max(range(len(rows)), key=changes.__getitem__)
    return dict(**shifts, faster=sum(v < 0 for v in changes), slower=sum(v > 0 for v in changes),
                unchanged=changes.count(0), mean_us=mean(changes) / 1000,
                largest_us=changes[worst] / 1000, attempt=rows[worst]["attempt"],
                new_late=sum(a <= DISPLAY_NS < b for a, b in zip(before, after, strict=True)))


def improvement_checks(rows, before, after):
    """Screen a paired projection for regressions. This does not certify frame rate."""
    project_intervals(rows)
    delta = paired_changes(rows, before, after)
    old, new = fixed_work(rows, before), fixed_work(rows, after)
    first = [i for i, r in enumerate(rows) if not r["slot"]]
    first_delta = paired_changes([rows[i] for i in first], [before[i] for i in first],
                                 [after[i] for i in first])
    lost_pairs = sum(before[i-1] + before[i] <= PERIOD_NS < after[i-1] + after[i]
                     for i, r in enumerate(rows) if r["slot"])
    failures = []
    for name, changes in (("all", delta), ("first", first_delta)):
        if changes["total_ms"] >= 0:
            failures.append(f"{name} total did not fall")
        for field in ("p95_ms", "worst_ms"):
            if changes[field] > 0:
                failures.append(f"{name} {field} increased")
    if new["slowest_fps"] < old["slowest_fps"]:
        failures.append("slowest window regressed")
    if delta["new_late"]:
        failures.append(f"newly late pictures {delta['new_late']}")
    if new["over_ms"] > old["over_ms"]:
        failures.append("individual budget excess increased")
    if lost_pairs:
        failures.append(f"lost on-time pairs {lost_pairs}")
    if old["pairs"] and new["pair_peak_delta_ms"] > old["pair_peak_delta_ms"]:
        failures.append("worst pair increased")
    return failures


def reference_changes(reference, rows, intervals):
    """Match camera updates and pass ordinals across captures with different cadence."""
    project_intervals(reference)
    project_intervals(rows)
    if not rows or len(intervals) != len(rows) or any(not 0 < v < float("inf") for v in intervals):
        raise ValueError("need one positive interval per picture")
    if [r["update"] for r in reference if not r["slot"]] != [
            r["update"] for r in rows if not r["slot"]]:
        raise ValueError("different opening update ranges")
    for slot in (0, 1):
        old = {r["update"]: r for r in reference if r["slot"] == slot}
        new = {r["update"]: (r, v) for r, v in zip(rows, intervals, strict=True)
               if r["slot"] == slot}
        keys = sorted(old.keys() & new.keys())
        result = dict(slot=slot, common=len(keys), lost=len(old)-len(keys), added=len(new)-len(keys),
                      comparable=sum(comparable_work(old[k], new[k][0]) for k in keys))
        if keys:
            result.update(paired_changes([new[k][0] for k in keys],
                                         [old[k]["gap_ns"] for k in keys], [new[k][1] for k in keys]))
        yield result


def first_pass_limits(rows):
    """Remove selected waits in isolation, holding every other cost fixed.

    An optimistic sensitivity test on recorded first pictures. Neither wait
    can generally be eliminated. Subtracting an entire wait may even include
    time before the preceding present. Keep the measured GPU cost as a floor.
    """
    project_intervals(rows)
    first = [r for r in rows if r["slot"] == 0]
    waits = ("frame_wait_ns", "replay_offset_ns")
    if not first or any(r.get(k) is None for r in first for k in waits):
        return
    if any(r[k] < 0 for r in first for k in waits):
        raise ValueError("negative first-pass wait")
    for label, remove in (("handoff", waits[:1]), ("queue", waits[1:]), ("both", waits)):
        times = [max(r["gpu_ns"], r["gap_ns"] - sum(r[k] for k in remove)) for r in first]
        slow = max(range(len(times)), key=times.__getitem__)
        yield dict(removed=label, count=len(times), late=sum(t > DISPLAY_NS for t in times),
                   mean_ms=mean(times) / 1e6, worst_ms=times[slow] / 1e6,
                   worst_update=first[slow]["update"])


def pass_differences(rows):
    """Use only measured pairs from the same update to locate extra first-pass cost."""
    project_intervals(rows)
    detail = ("frame_wait_ns", "record_ns", "replay_offset_ns", "sync_us", "texture_us")
    pairs = [(rows[i-1], row) for i, row in enumerate(rows) if row["slot"]]
    if not pairs or any(r.get(k) is None for pair in pairs for r in pair for k in detail):
        return
    for label, group in (("all", pairs), ("similar", [pair for pair in pairs if comparable_work(*pair)])):
        if not group:
            continue
        delta = {k.rsplit("_", 1)[0] + "_ms": mean(a[k] - b[k] for a, b in group) /
                 (1e3 if k.endswith("_us") else 1e6) for k in ("gap_ns", *detail)}
        # Phase timers may overlap the command stream. Keep them outside
        # the decomposition of elapsed time. The remainder can be negative.
        delta["remainder_ms"] = delta["gap_ms"] - sum(
            delta[k] for k in ("frame_wait_ms", "record_ms", "replay_offset_ms"))
        yield dict(group=label, count=len(group),
                   heavier=sum(a["sync_us"] > b["sync_us"] and a["texture_us"] > b["texture_us"]
                               for a, b in group), **delta)


def measured_swap_intervals(reference, prior, rows):
    """Split measured intervals at the CPU Swap request, never at a GPU timestamp."""
    for run in (prior, rows):
        list(reference_changes(reference, run, [r["gap_ns"] for r in run]))
    for slot in (0, 1):
        runs = [{r["update"]: r for r in run if r["slot"] == slot}
                for run in (reference, prior, rows)]
        keys = sorted(runs[0].keys() & runs[1].keys() & runs[2].keys())
        matched = [k for k in keys if all(comparable_work(runs[i][k], runs[j][k])
                                          for i, j in ((0, 1), (0, 2), (1, 2)))]
        for label, group in (("all", keys), ("similar", matched)):
            for name, run in zip(("reference", "prior", "current"), runs):
                if not group:
                    continue
                intervals = [run[k] for k in group]
                # A Swap can be recorded before the preceding presentation.
                # Keep negative offsets. Age has microsecond precision and
                # includes replay, queueing and the remaining presentation work.
                age = [r["age_us"] * 1000 for r in intervals]
                if any(n < 0 for n in age):
                    raise ValueError("negative Swap age")
                before = [r["gap_ns"] - n for r, n in zip(intervals, age)]
                yield dict(slot=slot, workload=label, source=name, matched=len(group),
                           before_ms=mean(before) / 1e6, after_ms=mean(age) / 1e6,
                           gap_ms=mean(r["gap_ns"] for r in intervals) / 1e6,
                           gpu_ms=mean(r["gpu_ns"] for r in intervals) / 1e6)


def regression_history(reference, prior, rows, intervals):
    """Track the very same intervals that got slower in the intervening run."""
    # Validate complete timelines before joining. Never replace a missing
    # second picture with a nearby tick or with a first picture.
    list(reference_changes(reference, prior, [r["gap_ns"] for r in prior]))
    list(reference_changes(reference, rows, intervals))
    for slot in (0, 1):
        base, previous, current = (
            {r["update"]: r for r in capture_rows if r["slot"] == slot}
            for capture_rows in (reference, prior, rows))
        times = {r["update"]: v for r, v in zip(rows, intervals, strict=True) if r["slot"] == slot}
        older = base.keys() & previous.keys()
        lost = {k for k in older if previous[k]["gap_ns"] > base[k]["gap_ns"]}
        common = older & current.keys()
        matches = {k for k in common if comparable_work(base[k], previous[k])
                   and comparable_work(base[k], current[k]) and comparable_work(previous[k], current[k])}
        for workload, keys in (("all", common), ("similar", matches)):
            regressed = keys & lost
            slower = {k for k in keys if times[k] > base[k]["gap_ns"]}
            outstanding = regressed & slower
            yield dict(slot=slot, workload=workload, common=len(keys),
                       previous_losses=len(lost), absent=len(lost - current.keys()),
                       dissimilar=len((lost & common) - keys), recovered=len(regressed - slower),
                       remaining=len(outstanding), improved=sum(times[k] < previous[k]["gap_ns"]
                                                                for k in outstanding),
                       new=len(slower - regressed),
                       worst_update=max(sorted(outstanding), default=None,
                                        key=lambda k: times[k] - base[k]["gap_ns"]))


def print_regressions(reference, prior, rows, intervals):
    for result in regression_history(reference, prior, rows, intervals):
        print(("  history slot {slot} {workload}, {common} shared, {previous_losses} previous losses, "
               "{absent} missing now, {dissimilar} different workload, {recovered} recovered, "
               "{remaining} remaining ({improved} partly improved, worst update {worst_update}), "
               "{new} new losses").format(**result))


def print_reference(reference, rows, intervals):
    for change in reference_changes(reference, rows, intervals):
        summary = ("  reference slot {slot}, {common} paired by update, {comparable} similar workloads, "
                   "{lost} reference only, {added} current only").format(**change)
        if change["common"]:
            summary += (", {slower} slower, {new_late} newly late, mean {mean_us:+.2f} us, "
                        "largest change {largest_us:+.2f} us at {attempt}").format(**change)
        print(summary)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--reference", type=Path, help="hardware opening for a per-update regression comparison")
    parser.add_argument("--prior", type=Path, help="previous hardware run for a fixed-cost backtest")
    parser.add_argument("--timeline", type=Path, help="audit per-picture CPU service assumptions against this run")
    parser.add_argument("--compare-timeline", type=Path,
                        help="previous forecast using the same hardware run, compared picture by picture")
    parser.add_argument("--require-improvement", action="store_true",
                        help="exit 1 unless both projections improve without a timing regression")
    parser.add_argument("--cpu-ratios", type=float, nargs=4,
                        metavar=("PRODUCER0", "WORKER0", "PRODUCER1", "WORKER1"),
                        help="hypothetical CPU service ratios relative to this capture, one per role and pass")
    args = parser.parse_args()
    if args.compare_timeline and not args.timeline:
        parser.error("--compare-timeline requires --timeline")
    if args.require_improvement and not args.compare_timeline:
        parser.error("--require-improvement requires --compare-timeline and --timeline")
    rows = capture(args.log)
    prior = capture(args.prior) if args.prior else None
    reference = capture(args.reference) if args.reference else None
    cap = envelope(rows)[0]
    second = sum(r["slot"] for r in rows)
    print(f"measured {observed(rows):.3f} fps, {len(rows)} presents, {136-second} unobserved second passes")
    print(f"first {cap.first/1e6:.3f} ms, second {cap.second/1e6:.3f} ms, "
          f"pair deficit {cap.deficit_ms:.3f} ms, capacity {cap.fps:.3f} fps")
    print("measured over 60 Hz budget",
          {k: sum(r[k] > DISPLAY_NS for r in rows) for k in ("gap_ns", "gpu_ns")},
          f"worst interval {max(r['gap_ns'] for r in rows)/1e6:.3f} ms")
    print_pair_budget(fixed_work(rows, [r["gap_ns"] for r in rows]))
    print_replay(rows)
    for limit in first_pass_limits(rows):
        print(("  first pictures without {removed} (hypothetical), {late}/{count} late, "
               "mean {mean_ms:.3f} ms, worst {worst_ms:.3f} ms at update {worst_update}").format(**limit))
    for parts in pass_differences(rows):
        print(("  first minus second ({group}, {count} pairs), interval {gap_ms:+.3f} ms, "
               "handoff {frame_wait_ms:+.3f}, recording {record_ms:+.3f}, "
               "queue {replay_offset_ms:+.3f}, remainder {remainder_ms:+.3f}").format(**parts))
        print(("  overlapping stage differences (ms), textures {texture_ms:+.3f}, "
               "memory sync {sync_ms:+.3f}, both higher in {heavier}/{count}").format(**parts))
    if reference:
        print(f"reference measured {observed(reference):.3f} fps, {len(reference)} presents, "
              f"worst interval {max(r['gap_ns'] for r in reference)/1e6:.3f} ms")
        print_reference(reference, rows, [r["gap_ns"] for r in rows])
        if prior:
            print_regressions(reference, prior, rows, [r["gap_ns"] for r in rows])
            for split in measured_swap_intervals(reference, prior, rows):
                print(("  measured slot {slot} {workload} {source}, {matched} matched, "
                       "before Swap {before_ms:+.3f} ms, Swap to present {after_ms:.3f} ms, "
                       "interval {gap_ms:.3f} ms, concurrent GPU {gpu_ms:.3f} ms").format(**split))
    if args.cpu_ratios:
        ratios = args.cpu_ratios[:2], args.cpu_ratios[2:]
        for mode, estimate, timing in zip(("independent", "shifted"), envelope(rows, ratios),
                                          deadlines(rows, ratios), strict=True):
            print(f"CPU scenario ({mode} worker start, unchanged GPU) "
                  f"first {estimate.first/1e6:.3f} ms, second {estimate.second/1e6:.3f} ms, "
                  f"pair deficit {estimate.deficit_ms:+.3f} ms, capacity {estimate.fps:.3f} fps")
            print(f"  intervals over budget {timing['late']}/{len(rows)}, "
                  f"worst {timing['worst_ms']:.3f} ms at attempt {timing['attempt']}, "
                  f"GPU over budget {timing['gpu_late']}, missing second passes {timing['missing']}")
    rejected = False
    if args.timeline:
        with args.timeline.open(newline="") as stream:
            replay = replay_timeline(rows, stream)
        if args.compare_timeline:
            with args.compare_timeline.open(newline="") as stream:
                baseline = list(zip(*replay_timeline(rows, stream)))
        for index, label in enumerate(("independent", "shifted")):
            series = [pair[index] for pair in replay]
            report = fixed_work(rows, series)
            print(f"Fixed workload ({label}, measured GPU floor), "
                  "{fps:.2f} fps, slowest {window} at {slowest_fps:.2f} fps, "
                  "{late} late, worst {worst_ms:.3f} ms at {attempt}, "
                  "{fitting}/{pairs} observed pairs fit, {missing} unobserved".format(**report))
            print_pair_budget(report)
            if reference:
                print_reference(reference, rows, series)
                if prior:
                    print_regressions(reference, prior, rows, series)
            if args.compare_timeline:
                delta = paired_changes(rows, baseline[index], series)
                print("  vs. previous forecast (ms), total {total_ms:+.3f}, mean {mean_ms:+.3f}, "
                      "P95 {p95_ms:+.3f}, worst {worst_ms:+.3f}".format(**delta))
                print("  vs. previous forecast, {faster} faster, {unchanged} unchanged, {slower} slower, "
                      "{new_late} newly late, mean change {mean_us:+.2f} us, "
                      "largest change {largest_us:+.2f} us at {attempt}".format(**delta))
                issues = improvement_checks(rows, baseline[index], series)
                rejected |= bool(issues)
                print("  forecast comparison", label, ", ".join(issues) if issues else "improved")
        if args.compare_timeline:
            print("Paired forecast", "hold" if rejected else "improved in both models",
                  f"({len(rows)}/272 pictures observed, no change to cadence assumed)")
    if prior:
        for length in (17, 34, 68, 136):
            errors = []
            for start in range(1294, 1430, length):
                ref, held = ([r for r in source if start <= r["update"] < start+length]
                             for source in (prior, rows))
                errors.append(envelope(ref)[0].fps - observed(held))
            print(f"{length} updates, previous-run forecast minus measured (fps)",
                  *(f"{e:+.3f}" for e in errors))

    return int(args.require_improvement and rejected)


if __name__ == "__main__":
    raise SystemExit(main())
