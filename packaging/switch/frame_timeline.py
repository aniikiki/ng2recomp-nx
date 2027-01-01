"""Join a perf.flag capture by swap attempt. Times are in ns unless suffixed _us.

Keep CPU submission, GPU completion and application presentation separate.
An absent observation is never an inferred wait or a zero-length operation.
"""
import argparse
import bisect
import csv
import math
from pathlib import Path
import sys
import tempfile

from calibrate import read_capture
from mission09 import MILESTONES, stage_marks, telemetry
from opening_trace import ready_spans, timeline

DISPATCH = ("attempt has_transfer acquire_begin_ns acquire_end_ns probe_begin_ns "
            "device_clock_ns first_submit_ns submit_return_ns queue_top_ns "
            "transfer_begin_ns transfer_end_ns main_top_ns render_queued_ns render_dequeued_ns").split()
DELIVERY = "attempt present_begin_ns present_end_ns pacing_ns".split()
QUEUE_DELIVERY = DELIVERY + "kickoff_calls kickoff_ns window_calls window_ns".split()


def read_events(path):
    with path.open(errors="replace") as file:
        return parse_events(file)


def parse_events(lines):
    dispatch, delivery, route = {}, {}, {}
    for line in lines:
        _, marker, text = line.partition("NG2 NX ")
        if not marker or not line.endswith("\n"):
            continue
        for name, keys, table in (("dispatch v1=", DISPATCH, dispatch),
                                  ("delivery attempt_ns=", DELIVERY, delivery)):
            if not text.startswith(name):
                continue
            for item in text[len(name):].strip().split(","):
                values = list(map(int, item.split("/")))
                fields = QUEUE_DELIVERY if keys is DELIVERY and len(values) == len(QUEUE_DELIVERY) else keys
                if (len(values) != len(fields) or values[0] in table or values[0] <= 0 or
                        min(values) < 0 or (keys is DISPATCH and values[1] not in (0, 1))):
                    raise ValueError(f"invalid or repeated {name} row {values[0]}")
                table[values[0]] = dict(zip(fields[1:], values[1:]))
        if text.startswith("route tick_stage_xyz="):
            for item in text.split("=", 1)[1].strip().split(","):
                tick, stage, x, y, z = item.split("/")
                pos = tuple(map(float, (x, y, z)))
                if int(tick) in route or not all(map(math.isfinite, pos)):
                    raise ValueError(f"bad route sample {tick}")
                route[int(tick)] = dict(stage=int(stage), x=pos[0], y=pos[1], z=pos[2])
    return dispatch, delivery, route


def cut(start, end, point):
    return min(end, max(start, point))


def account(row, prefix, parts, total):
    if min(parts.values()) < 0 or sum(parts.values()) != total:
        raise ValueError(f"unbalanced {prefix} interval at {row['attempt']}")
    for name, value in parts.items():
        row[f"{prefix}_{name}_ns"] = value


def split_gap(row):
    """Partition the GPU gap, in the GPU clock domain only.

    The device timestamp was read inside [probe_begin, first_submit].
    Keep the entire sampling span as uncertainty, independently of how
    quickly the driver returned. Never extrapolate an offset across frames.
    """
    gap = row["gpu_between_ns"]
    p = {}
    def finish(reason):
        row["gap_status"] = reason
        account(row, "gap", p, gap)

    if not row.get("gpu_list_begin_ns") or "has_transfer" not in row:
        p["unknown"] = gap
        return finish("no_dispatch")
    end = row["gpu_list_begin_ns"]
    start = end - gap
    work = end
    if row["has_transfer"]:
        a, b = row["transfer_begin_ns"], row["transfer_end_ns"]
        if not (0 < a <= b <= end and start <= a):
            p["unknown"] = gap
            return finish("missing_or_invalid_transfer")
        work = a
        p["transfer"] = b - a
        main_top = row.get("main_top_ns", 0)
        if 0 < main_top <= end:
            p["to_main_top"] = max(0, main_top - b)
            p["main_top_to_begin"] = end - max(main_top, b)
        else:
            p["after_transfer"] = end - b
    top = row["queue_top_ns"]
    valid_top = 0 < top <= work
    # Pipelined front-end processing can occur before the previous final
    # timestamp. Only the portion inside this gap counts towards it.
    seen = max(top, start) if valid_top else work
    if valid_top:
        p["top_to_begin"] = work - seen
    stamp = row["device_clock_ns"]
    width = row["first_submit_ns"] - row["probe_begin_ns"]
    if not (0 < stamp <= (top if valid_top else work) and row["probe_begin_ns"] and width >= 0):
        p["unknown"] = seen - start
        return finish("no_clock" if not stamp else "invalid_clock")
    lo, hi = cut(start, seen, stamp), cut(start, seen, stamp + width)
    p["before_submit"] = lo - start
    p["clock_uncertain"] = hi - lo
    p["submit_to_top" if valid_top else "post_submit"] = seen - hi
    row["clock_bracket_ns"] = width
    # Reference all lanes to the CPU's first submission. Compute deltas
    # here so a long system uptime cannot lose ns in browser floats.
    row["main_start_min_ns"] = end - stamp - width
    row["main_start_max_ns"] = end - stamp
    if not valid_top:
        return finish("bracketed_no_top")
    row["submit_to_top_min_ns"] = max(0, top - stamp - width)
    row["submit_to_top_max_ns"] = top - stamp
    finish("bracketed")


def split_main(row, stages):
    # Event wire order is not execution order. Each segment begins at the
    # indicated mark and ends at the next actual mark, not at a guessed pass.
    total = row["gpu_main_ns"]
    if not stages:
        return account(row, "main", {"unknown": total}, total)
    events = sorted((ns, key) for key, ns in stages.items() if key != "end")
    row["gpu_marks"] = len(events)
    p = {}
    last, name = 0, "initial"
    for ns, key in events:
        p[name] = ns - last
        last, name = ns, key
    p[name if events else "unknown"] = total - last
    account(row, "main", p, total)


def split_cpu(row, previous):
    """Attribute elapsed time inside successive CPU queue submissions only."""
    if not previous or not previous.get("cpu_submit_ns"):
        return
    start, end = previous["cpu_submit_ns"], row["cpu_submit_ns"]
    request = row["cpu_swap_request_ns"]
    if end < start:
        raise ValueError(f"reversed CPU submits at {row['attempt']}")
    row["cpu_cycle_ns"] = end - start
    p = {}
    segments = []
    position = start

    def until(name, timestamp):
        nonlocal position
        stop = cut(start, end, timestamp)
        p[name] = stop - position
        segments.append((name, position, stop))
        position = stop

    if row.get("render_begin_ns") and row["render_begin_ns"] <= row["prepared_ns"] <= request:
        if row.get("kick_ns") and not row.get("pass_index"):
            until("until_logic", row["logic_begin_ns"])
            until("logic", row["kick_ns"])
            if "ready_to_render_ns" in row:
                until("until_ready", row["first_ready_ns"])
                until("wake", row["render_begin_ns"])
            else:
                until("handoff", row["render_begin_ns"])
        else:
            until("until_render", row["render_begin_ns"])
        until("setup", row["prepared_ns"])
        until("record", request)
    else:
        until("before_request_unknown", request)
    until("backlog", request + row["cpu_replay_offset_ns"])
    until("ui", request + row["cpu_finish_begin_offset_ns"])
    finish = request + row["cpu_finish_end_offset_ns"]
    until("finish", finish)
    if (row.get("acquire_begin_ns") and finish <= row["acquire_begin_ns"] <=
            row["acquire_end_ns"] <= (row["probe_begin_ns"] or row["first_submit_ns"])
            <= row["first_submit_ns"] <= end <= row["submit_return_ns"]):
        if finish <= row.get("render_queued_ns", 0) <= row.get("render_dequeued_ns", 0) <= row["acquire_begin_ns"]:
            until("until_queue", row["render_queued_ns"])
            until("queue", row["render_dequeued_ns"])
        until("before_acquire", row["acquire_begin_ns"])
        until("acquire", row["acquire_end_ns"])
        until("before_clock", row["probe_begin_ns"] or row["first_submit_ns"])
        until("clock", row["first_submit_ns"])
        until("split_submit", end)
    else:
        until("after_finish_unknown", end)
    account(row, "cycle", p, end - start)
    return segments


def split_overlap(row, segments):
    # The GPU clock reading could have occurred anywhere in the CPU probe.
    # Intersect all possible mappings of the guaranteed pre-submit portion.
    # Never extend this attribution beyond the current CPU submission cycle.
    if not segments or row.get("gap_status") not in ("bracketed", "bracketed_no_top"):
        return
    total = row["gap_before_submit_ns"]
    lo = row["first_submit_ns"] - total
    hi = row["probe_begin_ns"]
    parts = {k: max(0, min(hi, b) - max(lo, a)) for k, a, b in segments}
    parts["unassigned"] = total - sum(parts.values())
    account(row, "pre", parts, total)


def split_present(row):
    # Include all intervals in the actual application-present budget. A
    # previous submit or acquisition may already have been in flight.
    if not row.get("present_end_ns"):
        return
    end = row["present_end_ns"]
    start = end - row["gap_ns"]
    present = row["present_begin_ns"]
    if not 0 < present <= end:
        raise ValueError(f"invalid present boundary at {row['attempt']}")
    if "kickoff_calls" in row:
        # Process-wide counters. Never assign another submission or a
        # missing driver call to a frame, or clip the original interval.
        kick, window = row["kickoff_ns"], row["window_ns"]
        if row["kickoff_calls"] != 1 or row["window_calls"] != 1:
            row["present_status"] = "ambiguous_counts"
        elif not kick or not window or kick + window > end - present or present < start:
            row["present_status"] = "unresolved"
        else:
            row["present_status"] = "single_pair"
            account(row, "present", dict(kickoff=kick, window=window, other=end-present-kick-window),
                    end - present)
    if not row.get("cpu_submit_ns") or not row.get("submit_return_ns"):
        account(row, "delivery", dict(unknown=max(0, present-start),
                                      present=end-max(start, present)), end-start)
        return
    submit, request = row["cpu_submit_ns"], row["cpu_swap_request_ns"]
    returned = row["submit_return_ns"]
    if not request <= submit <= returned <= present <= end:
        raise ValueError(f"out-of-order present at {row['attempt']}")
    marks = (start, max(start, request), max(start, submit), max(start, returned),
             max(start, present), end)
    names = ("to_request", "to_submit", "driver", "to_present", "present")
    if 0 <= row.get("pacing_ns", -1) <= present - returned and start <= returned:
        marks = (*marks[:4], present - row["pacing_ns"], present, end)
        names = (*names[:4], "pacing", "present")
    account(row, "delivery", dict(zip(names, (b-a for a, b in zip(marks, marks[1:])))), end-start)


def cross_check(row):
    # Compare against the independently batched, microsecond v2 samples.
    for field, end, start in (("age_us", "present_end_ns", "cpu_swap_request_ns"),
                              ("present_us", "present_end_ns", "present_begin_ns"),
                              ("acquire_us", "acquire_end_ns", "acquire_begin_ns"),
                              ("queue_us", "render_dequeued_ns", "render_queued_ns"),
                              ("pace_us", "pacing_ns", None)):
        if end not in row or (start and not row.get(start)):
            continue
        if row[field] != (row[end] - row.get(start, 0)) // 1000:
            raise ValueError(f"{field} disagrees with timestamp batch at {row['attempt']}")


def collect(path):
    capture = read_capture(path, recover_tail=True)
    rows = capture.frames
    if not rows:
        raise ValueError("no completed perf.flag frames")
    between, clocks = {}, {}
    gpu, _, cuts, tails = telemetry(path, rows, between=between, milestones=clocks)
    stages = stage_marks(path, rows, gpu, cuts)
    pictures, kicks, _, costs, waits, ready = timeline(path, rows)
    dispatch, deliveries, route = read_events(path)
    ordered = sorted(kicks.values(), key=lambda k: k["kick_ns"])
    kick_times = [k["kick_ns"] for k in ordered]
    previous, last_render, kick = None, 0, None
    for r in rows:
        a = r["attempt"]
        segments = None
        if previous and previous["attempt"] + 1 != a:
            previous = kick = None
        r.update(dispatch.get(a, {}))
        r.update(deliveries.get(a, {}))
        r.update(costs.get(a, {}))
        if "tail_ns" in r:
            r["replay_tail_ns"] = r.pop("tail_ns")
        r.update(waits.get(a, {}))
        if a in ready:
            r["first_ready_ns"] = ready[a]
        if a in tails:
            r.update(zip(("tail_source", "tail_ns", "tail_submit_ns",
                          "tail_fence_ns", "tail_early"), tails[a]))
        if a in pictures:
            picture = pictures[a]
            if picture["tick"] != r["tick"] or (a in clocks and picture["request_ns"] != clocks[a][0]):
                raise ValueError(f"picture disagrees with swap {a}")
            r.update(picture)
            begin = r["render_begin_ns"]
            if not r["pass_index"]:
                i = bisect.bisect_right(kick_times, begin)-1
                kick = ordered[i] if i >= 0 and kick_times[i] > last_render else None
            last_render = begin
            if kick and 0 < kick["logic_begin_ns"] <= kick["kick_ns"] <= begin:
                r["kick_tick"] = kick["tick"]
                r.update({k: v for k, v in kick.items() if k != "tick"})
                r["logic_to_kick_ns"] = kick["kick_ns"] - kick["logic_begin_ns"]
                r["kick_to_render_ns"] = begin - kick["kick_ns"]
                r.update(ready_spans(dict(r, slot=r["pass_index"])))
            if 0 < begin <= r["prepared_ns"] <= r["request_ns"]:
                r["setup_ns"] = r["prepared_ns"] - begin
                r["record_ns"] = r["request_ns"] - r["prepared_ns"]
        else:
            kick = None
        tick = r.get("kick_tick", r["tick"])
        if tick in route:
            r.update(route[tick], route_tick=tick)
        if a in clocks:
            r.update(zip(MILESTONES, clocks[a]))
            r["cpu_submit_ns"] = r["cpu_swap_request_ns"] + r["cpu_submit_offset_ns"]
            segments = split_cpu(r, previous)
        split_present(r)
        cross_check(r)
        if previous and r.get("present_end_ns") and previous.get("present_end_ns"):
            if r["present_end_ns"] - previous["present_end_ns"] != r["gap_ns"]:
                raise ValueError(f"present interval disagrees with log at {a}")
        if a in gpu or a in stages:
            # The eight-frame series can be ahead of the 32-frame totals
            # when the process exits. Keep its measured main list duration.
            r["gpu_main_ns"] = gpu[a] if a in gpu else stages[a]["end"]
            r.update({f"gpu_{k}_offset_ns": n for k, n in stages.get(a, {}).items()})
            split_main(r, stages.get(a))
            if a in between and a in gpu:
                r["gpu_between_ns"] = between[a]
                r["gpu_cycle_ns"] = gpu[a] + between[a]
                split_gap(r)
                split_overlap(r, segments)
        if r.get("first_submit_ns"):
            if r.get("present_end_ns"):
                r["present_from_submit_ns"] = r["present_end_ns"] - r["first_submit_ns"]
            if r.get("cpu_submit_ns"):
                r["main_from_submit_ns"] = r["cpu_submit_ns"] - r["first_submit_ns"]
        previous = r
    return capture


def read_logs(paths):
    """Concatenate only consecutive parts of the same run, oldest first."""
    if len(paths) == 1:
        with paths[0].open("rb") as f:
            if f.seek(0, 2):
                f.seek(-1, 2)
                if f.read(1) == b"\n":
                    return collect(paths[0])
    with tempfile.TemporaryDirectory() as folder:
        joined = Path(folder) / "run.log"
        with joined.open("wb") as target:
            for path in paths:
                with path.open("rb") as source:
                    for line in source:
                        if not line.endswith(b"\n"):
                            if path != paths[-1]:
                                raise ValueError(f"{path}: interrupted rotation")
                            print(f"{path}: ignored an interrupted final line", file=sys.stderr)
                        else:
                            target.write(line)
        capture = collect(joined)
        capture.path = paths[-1]
        return capture


def write_csv(path, rows):
    columns = list(dict.fromkeys(k for r in rows for k in r))
    with path.open("w", newline="", encoding="utf-8") as file:
        writer = csv.DictWriter(file, fieldnames=columns)
        writer.writeheader()
        writer.writerows(rows)


def write_html(path, rows, source, build):
    import json
    template = Path(__file__).with_name("frame_timeline.html").read_text(encoding="utf-8")
    # Avoid repeating field names for every frame of a long console capture.
    keys = list(dict.fromkeys(k for r in rows for k in r
                              if (k.endswith(("_ns", "_us")) and "offset" not in k)
                              or k in ("frame", "attempt", "tick", "scenario", "scene", "stage",
                                       "x", "y", "z", "gap_status", "has_transfer", "draws",
                                       "vertices", "pass_index", "kick_tick", "gpu_marks", "present_status")))
    with path.open("w", encoding="utf-8") as f:
        head, tail = template.split("/*FRAME_DATA*/")
        f.write(head)
        def encode(val):
            return json.dumps(val, ensure_ascii=False, allow_nan=False, separators=(",", ":")).replace("<", "\\u003c")
        f.write("const source=" + encode(source) + ",build=" + encode(build))
        f.write(",keys=" + encode(keys) + ",data=[\n")
        for row in rows:
            f.write(encode([row.get(k) for k in keys]) + ",\n")
        f.write("];\n")
        f.write(tail)


def missing(row, source):
    required = ("delivery_present_ns", "cpu_cycle_ns", "cycle_record_ns", "cycle_queue_ns",
                "gpu_cycle_ns", "gpu_marks", "has_transfer")
    absent = [k for k in required if k not in row or (k == "gpu_marks" and not row[k])]
    if source == "switch" and row.get("gap_status") != "bracketed":
        absent.append(row.get("gap_status", "no_clock"))
    if row.get("has_transfer") and "gap_transfer_ns" not in row:
        absent.append("transfer")
    return absent


def summarize(rows, source):
    missing_rows = [(r["attempt"], m) for r in rows if (m := missing(r, source))]
    print(f"{source} attempts {rows[0]['attempt']}..{rows[-1]['attempt']}  frames {len(rows)}  "
          f"complete {len(rows)-len(missing_rows)}  incomplete {len(missing_rows)}")
    if missing_rows:
        print("missing " + ", ".join(f"{n}({'+'.join(m)})" for n, m in missing_rows[:3]))
    if source == "docker":
        print("Vulkan software test. No Switch queue timestamps or CPU/GPU clock correlation.")
    worst = max(rows, key=lambda r: r["gap_ns"])
    print(f"longest present interval  #{worst['attempt']}  {worst['gap_ns']/1e6:.3f} ms")
    return len(missing_rows)


def interval_floor(rows, source, first, last, fps):
    """Require one complete sequence of Switch present intervals, including the first gap."""
    if source != "switch":
        raise ValueError("minimum FPS requires Switch capture timings")
    if fps <= 0 or first is None or last is None or first < 1 or last < first:
        raise ValueError("minimum FPS requires a positive target and an explicit --first/--last range")
    if len(rows) != last - first + 1:
        raise ValueError("missing or filtered intervals in requested FPS range")
    peak = 0
    misses = 0
    for attempt, row in enumerate(rows, first):
        ns = row["gap_ns"]
        if row["attempt"] != attempt or not row["contiguous"] or ns <= 0:
            raise ValueError(f"incomplete present interval at attempt {attempt}")
        misses += ns * fps > 1_000_000_000
        peak = max(peak, ns)
    return peak, misses


def worst_run(rows, field, fps):
    """Largest summed excess within a consecutive run of over-budget samples.

    Keep the numerator integral, even at rates with a fractional ns period.
    A missing observation breaks the run. An on-time frame never cancels
    an earlier miss. Call after validating the contiguous attempt range.
    """
    first = None
    excess = 0
    best = None
    for row in rows:
        ns = row.get(field)
        delta = ns * fps - 1_000_000_000 if ns is not None else 0
        if delta <= 0:
            first = None
            excess = 0
            continue
        if first is None:
            first = row["attempt"]
        excess += delta
        if best is None or excess > best[2]:
            best = (first, row["attempt"], excess)
    return best


def report_runs(rows, fps):
    for label, field in (("present intervals", "gap_ns"), ("CPU submission cycles", "cpu_cycle_ns"),
                         ("GPU main lists", "gpu_main_ns")):
        n = sum(row.get(field) is not None for row in rows)
        burst = worst_run(rows, field, fps)
        if not burst:
            print(f"{label}  measured {n}/{len(rows)}  no measured overruns")
            continue
        first, last, excess = burst
        print(f"{label}  measured {n}/{len(rows)}  largest consecutive excess "
              f"#{first}..{last}  {last-first+1} frames  {excess / fps / 1e6:.3f} ms")


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("log", type=Path, nargs="+", help="one launch, oldest rotated file first")
    ap.add_argument("--first", type=int, help="first swap attempt, inclusive")
    ap.add_argument("--last", type=int, help="last swap attempt, inclusive")
    ap.add_argument("--gameplay", action="store_true")
    ap.add_argument("--scenario", type=int, help="raw TU3 scenario number")
    ap.add_argument("--csv", type=Path)
    ap.add_argument("--html", type=Path)
    ap.add_argument("--check", action="store_true", help="require all selected frames to have complete timings")
    ap.add_argument("--minimum-fps", type=int, help="fail if any Switch present interval in --first..--last "
                    "misses this rate or is absent, including filtered frames")
    args = ap.parse_args()
    paths = [p.resolve() for p in (*args.log, args.csv, args.html) if p]
    if len(set(paths)) != len(paths):
        ap.error("select distinct input and output files")
    try:
        capture = read_logs(args.log)
        rows = [r for r in capture.frames
                if (args.first is None or args.first <= r["attempt"])
                and (args.last is None or r["attempt"] <= args.last)
                and (not args.gameplay or r["scene"] == "gameplay")
                and (args.scenario is None or r["scenario"] == args.scenario)]
        if not rows:
            raise ValueError("no matching frames")
        source = capture.meta["source"]
        incomplete = summarize(rows, source)
        if args.csv:
            write_csv(args.csv, rows)
        if args.html:
            write_html(args.html, rows, source, capture.meta["build"])
        if args.minimum_fps is not None:
            fps = args.minimum_fps
            peak, misses = interval_floor(rows, source, args.first, args.last, fps)
            print(f"minimum {1e9 / peak:.5f} FPS  peak {peak} ns  "
                  f"over {1_000_000_000 // fps} ns: {misses}/{len(rows)}")
            report_runs(rows, fps)
            if misses:
                return 1
        if args.check:
            if ((args.first is not None and args.first < capture.frames[0]["attempt"]) or
                    (args.last is not None and args.last > capture.frames[-1]["attempt"])):
                raise ValueError("requested range extends outside the capture")
            if incomplete:
                return 1
        return 0
    except (ValueError, OSError, KeyError) as exc:
        ap.error(str(exc))


if __name__ == "__main__":
    sys.exit(main())
