"""Summarize NG2 NX per-scene timing or Switch SDK sampling windows."""
import argparse
import math
import re
from collections import defaultdict
from datetime import datetime
from pathlib import Path


def summarize_profile(path, last=None):
    # Counters are rounded rates per second. Ignore the zero-duration startup
    # sample and a final header cut off before the queue counters were saved.
    windows = []
    header = re.compile(r"^==== ([\d.]+) s .*?\| game ([\d.]+) fps .*?emulated read (\d+),")
    queue = re.compile(r"\bwindow queue ([\d.]+) \(")
    cpu = re.compile(r"CPU total (\d+)%")
    mask = re.compile(r"process cores \d+ \(mask (0x[0-9a-fA-F]+)\)")
    audio = re.compile(r"audio: (\d+) client blocks mixed, (\d+) requests without data")
    gaps = re.compile(r"audio gaps: (\d+) mix dropouts")
    # TU3 worker entry points. Several threads share the job entry.
    # XAudio2 voice processing lives in the guest, separate from XMA and
    # the SDK's Audio Worker. The suffix in parentheses is the thread ID.
    roles = {"Main XThread": "guest main", "X822F16D0": "guest render",
             "X822F27B8": "guest job workers", "X83773EC8": "guest XAudio2",
             "XMA Decoder": "XMA Decoder", "Audio Worker": "Audio Worker",
             "Log writer": "Log writer"}
    thread = re.compile(r'^-- thread \d+ "([^"]+)": CPU ([\d.]+)%')
    affinity = re.compile(r'preferred core (-?\d+), mask (0x[0-9a-fA-F]+)')
    current = None
    counters = {}
    with path.open(errors="replace") as log:
        for line in log:
            if line.startswith("==== "):
                current = header.match(line)
                counters = {}
                if match := cpu.search(line):
                    counters["CPU total"] = int(match[1])
            elif current and (match := queue.search(line)):
                seconds, fps, reads = map(float, current.groups())
                if seconds > 0:
                    # Thread lines follow the queue line in the same report.
                    windows.append((seconds, fps, reads, float(match[1]), counters))
                current = None
            elif match := thread.match(line):
                name = match[1].partition(" (")[0]
                if role := roles.get(name):
                    counters[role] = counters.get(role, 0) + float(match[2])
                if (a := affinity.search(line)) and (int(a[1]) == 3 or int(a[2], 0) & 8):
                    counters.setdefault("CPU 3 allowed", set()).add(match[1])
            elif match := audio.search(line):
                counters["blocks"], counters["missing"] = map(int, match.groups())
            elif match := gaps.search(line):
                counters["gaps"] = int(match[1])
            elif match := mask.search(line):
                counters["mask"] = match[1]
    if not windows:
        raise ValueError(f"{path}: no complete Switch profile windows")
    if last is not None:
        windows = windows[-last:]
    seconds = sum(w[0] for w in windows)
    frames = sum(w[0] * w[1] for w in windows)
    reads = sum(w[0] * w[2] for w in windows)
    queued = sum(w[0] * w[3] for w in windows)
    # Older builds never incremented the game counter. Queue submissions
    # can include keep-alives, so always report the two rates separately.
    per_queue = f"{reads / queued:.1f}" if queued else "n/a"
    print(f"{path.name}  windows={len(windows)}  {seconds:.1f}s  game_fps={frames / seconds:.2f}  "
          f"queue_hz={queued / seconds:.2f}  reads_per_queue={per_queue}")
    masks = sorted({w[4]["mask"] for w in windows if "mask" in w[4]})
    if masks:
        print(f"process masks {', '.join(masks)}  100% = one CPU core")
    for name in ("CPU total", *roles.values()):
        seen = [(w[0], w[4][name]) for w in windows if name in w[4]]
        if seen:
            average = sum(t * v for t, v in seen) / sum(t for t, _ in seen)
            values = [v for _, v in seen]
            print(f"{name} mean={average:.1f}% range={min(values):.1f}–{max(values):.1f}% "
                  f"windows={len(seen)}/{len(windows)}")
    allowed = sorted({name for w in windows for name in w[4].get("CPU 3 allowed", ())})
    if allowed:
        print("CPU 3 allowed or preferred in sampled masks (execution unverified) " + ", ".join(allowed))
    # Absence of an audio record must not be counted as zero dropouts.
    covered = [w[4] for w in windows if {"blocks", "missing", "gaps"} <= w[4].keys()]
    if covered:
        blocks, missing, silence = (sum(c[k] for c in covered) for k in ("blocks", "missing", "gaps"))
        print(f"audio blocks={blocks} requests_without_data={missing} mix_dropouts={silence} "
              f"windows={len(covered)}/{len(windows)}")


BUDGET_NS = 1_000_000_000 // 60
LEGACY_NS = 1_000_000_000 // 30
EXACT_FIELDS = {"seq", "intervals", "end_frame", "peak_frame", "max_ns", "over_budget"}
DEKO_COUNTERS = ("draws", "full", "fragments", "invalidate", "uploads", "compiles")


def command_delta(totals, seq):
    """Report command volume for the window, never attribute it to one frame."""
    prev, current = totals.get(seq - 1), totals.get(seq)
    if not prev or not current:
        return None
    delta = {key: current[key] - prev[key] for key in DEKO_COUNTERS}
    return delta if min(delta.values()) >= 0 else None


def recorded_budget(row):
    # Format 2 originally counted misses against 30 Hz. Recheck each
    # report against its own budget before applying any new threshold.
    value = row.get("budget_ns", LEGACY_NS)
    if value not in (BUDGET_NS, LEGACY_NS):
        raise ValueError("unknown frame budget")
    return value


def validate_intervals(row, index, last_frame):
    """Prove that the per-window maxima cover a contiguous sequence of real presents."""
    if not EXACT_FIELDS.issubset(row):
        return False
    if any(not row[key].is_integer() for key in EXACT_FIELDS | {"frames", "failures", "repeats"}):
        raise ValueError("fractional frame count or interval")
    end, count, peak = row["end_frame"], row["intervals"], row["max_ns"]
    if (row["seq"] != index or count != max(0, end - max(last_frame, 1)) or
            (index > 1 and row["frames"] != end - last_frame) or
            (index == 1 and end - row["frames"] not in (0, 1))):
        raise ValueError("missing or repeated frame reports")
    if (count > row["frames"] or row["over_budget"] > count or
            bool(row["over_budget"]) != (peak > recorded_budget(row)) or
            abs(row["max_ms"] - peak / 1e6) > 0.0051 or
            bool(count) != bool(peak) or
            (count and not end - count < row["peak_frame"] <= end)):
        raise ValueError("inconsistent peak frame")
    return True


def check_details(scenes, batches, peaks):
    """Match each ordered batch and its peak to the independent FPS counters."""
    expected = set()
    checked = 0
    worst = {}
    for scene, rows in scenes.items():
        for row in rows:
            if not row["exact"]:
                raise ValueError("missing exact interval counters")
            if not row["intervals"]:
                continue
            seq = row["index"]
            expected.add(seq)
            if seq not in batches or seq not in peaks:
                raise ValueError(f"incomplete perf.flag details at seq={seq}")
            first, gaps = batches[seq]
            peak = peaks[seq]
            if (len(gaps) != row["intervals"] or min(gaps) <= 0 or
                    first != row["end_frame"] - len(gaps) + 1 or
                    max(gaps) != row["max_ns"] or
                    first + gaps.index(max(gaps)) != row["peak_frame"] or
                    sum(ns > recorded_budget(row) for ns in gaps) != row["over_budget"] or
                    int(peak["frame"]) != row["peak_frame"] or
                    int(peak["gap_ns"]) != row["max_ns"] or
                    int(peak["acquire_ns"]) != row["peak_acquire_ns"] or
                    int(peak["present_ns"]) != row["peak_present_ns"] or
                    (scene != "mixed" and peak["scene"] != scene)):
                raise ValueError(f"inconsistent perf.flag details at seq={seq}")
            checked += len(gaps)
            if scene not in worst or int(worst[scene]["gap_ns"]) < max(gaps):
                worst[scene] = peak
    if not checked or set(batches) != expected or set(peaks) != expected:
        raise ValueError("missing or unmatched perf.flag details")
    print(f"Verified {checked} ordered intervals in {len(expected)} batches")
    for scene, peak in sorted(worst.items()):
        timing = " ".join(f"{k[:-3]}={int(v) / 1e6:.3f}" for k, v in peak.items() if k.endswith("_ns"))
        print(f"{scene} peak seq={peak['seq']} frame={peak['frame']} event={peak['event']} "
              f"tick={peak['tick']} draws={peak['draws']} textures={peak['textures']} "
              f"pipelines={peak['pipelines']} shaders={peak['shaders']}  ms: {timing}")


def check_scene(scene, rows, totals, target):
    if not rows:
        print(f"{scene}: missing samples")
        return False
    worst = min(rows, key=lambda row: row["frames"] / row["window_ms"])
    total_ms = run_ms = longest_ms = 0
    previous = start = longest_start = longest_end = None
    for row in rows:
        # Compare the unrounded rate. A rounded display can hide a small miss.
        if row["frames"] * 1000 < target * row["window_ms"]:
            if (previous is None or row["index"] != previous["index"] + 1 or
                    abs((row["end"] - previous["end"]).total_seconds() * 1000
                        - row["window_ms"]) > 500):
                start, run_ms = row, 0
            total_ms += row["window_ms"]
            run_ms += row["window_ms"]
            if run_ms > longest_ms:
                longest_ms, longest_start, longest_end = run_ms, start, row
            previous = row
        else:
            previous = None
    location = (f" lines={longest_start['line']}-{longest_end['line']}" if longest_ms else "")
    over = sum(row["p95_ms"] > round(1000 / target, 2) for row in rows)
    hitches = sum(row["ge50ms"] for row in rows)
    failed = sum(row["failures"] for row in rows)
    exact = all(row["exact"] for row in rows)
    misses = int(sum(row.get("over_budget", 0) for row in rows))
    peak = max(rows, key=lambda row: row.get("max_ns", row["max_ms"] * 1e6))
    peak_ns = peak.get("max_ns", peak["max_ms"] * 1e6)
    ok = exact and not (total_ms or over or hitches or failed or misses or peak_ns * target > 1_000_000_000)
    detail = (f"intervals={sum(r['intervals'] for r in rows):.0f} over_budget={misses} "
              f"peak_frame={peak['peak_frame']:.0f}" if exact else "missing exact interval counts")
    print(f"{scene}: {'OK' if ok else 'FAIL'}  frames={sum(r['frames'] for r in rows):.0f}  "
          f"slowest_end={worst['end'].isoformat(timespec='milliseconds')} line={worst['line']}  "
          f"below_{target}_s={total_ms / 1000:.3f}  longest_below_{target}_s={longest_ms / 1000:.3f}{location}  "
          f"p95_over_budget_windows={over}  worst_p95_ms={max(r['p95_ms'] for r in rows):.2f}  "
          f"{detail} peak_ns={peak_ns:.0f} peak_line={peak['line']} "
          f"min_frame_fps={1e9 / peak_ns if peak_ns else 0:.6f}")
    if exact and (delta := command_delta(totals, peak["index"])):
        commands = " ".join(f"{k}={v}" for k, v in delta.items())
        print(f"  deko3d peak window seq={peak['index']} frames={peak['frames']:.0f} {commands}")
    return ok


def summarize(files, target=None, details=False):
    scenes = defaultdict(list)
    totals = {}
    batches, peaks = {}, {}
    device = False
    chapter_one = in_opening = finished = False
    hit = combat_window = False
    opening_ticks = 0
    index = last_frame = 0
    for path in files:
        with path.open(errors="replace") as log:
            for lineno, line in enumerate(log, 1):
                if target and "NG2 NX perf.flag enabled " in line:
                    details = True
                if details and ("NG2 NX intervals " in line or "NG2 NX peak " in line):
                    try:
                        kind, *fields = line.partition("NG2 NX ")[2].split()
                        data = dict(item.split("=") for item in fields)
                        seq = int(data["seq"])
                        if kind == "intervals":
                            if seq in batches:
                                raise ValueError("duplicate intervals")
                            batches[seq] = int(data["first"]), [int(v) for v in data["ns"].split(",")]
                        else:
                            if seq in peaks:
                                raise ValueError("duplicate peak")
                            peaks[seq] = data
                    except (KeyError, ValueError) as error:
                        raise ValueError(f"{path}:{lineno}: invalid trace ({error})") from error
                    continue
                if target:
                    if "NG2 NX deko totals " in line:
                        # Adjacent samples are needed for a delta. A partial log
                        # can lose the final line, so keep frame validation independent.
                        fields = line.partition("NG2 NX deko totals ")[2].split()
                        try:
                            data = {k: int(v) for k, v in (item.split("=") for item in fields)}
                            if all(data[key] >= 0 for key in DEKO_COUNTERS):
                                totals[data["seq"]] = data
                        except (ValueError, KeyError):
                            pass
                        continue
                    if "NG2 NX M4 - " in line:
                        if device or index or "TU3, deko3d, 960x540, 60 Hz" not in line:
                            raise ValueError("expected one Switch deko3d run at 960x540, 60 Hz")
                        device = True
                    if "NG2 NX: scenario " in line and not combat_window:
                        if chapter_one:
                            raise ValueError("scenario changed before Chapter 1 combat")
                        chapter_one = "NG2 NX: scenario 9 entry FFFF" in line
                    if chapter_one and not finished and "NG2 NX: hud=" in line:
                        if "cutscene=true event=0003" in line:
                            in_opening = True
                        elif in_opening and "cutscene=false" in line:
                            in_opening, finished = False, True
                    if finished and (damage := re.search(
                            r"NG2 NX: player hit target=[0-9a-fA-F]+ segments=(\d+)->(\d+)", line)):
                        hit |= int(damage[1]) > int(damage[2])
                _, marker, fields = line.partition("NG2 NX FPS scene=")
                if not marker:
                    continue
                try:
                    scene, *values = fields.split()
                    row = {k: float(v) for k, v in (item.split("=") for item in values)}
                    if (not all(math.isfinite(v) and v >= 0 for v in row.values()) or
                            row["window_ms"] <= 0 or abs(row["fps"] - 1000 * row["frames"] / row["window_ms"]) > 0.01):
                        raise ValueError("inconsistent FPS")
                    if target or details:
                        if row["p95_ms"] > row["max_ms"] or row["ge50ms"] > row["frames"]:
                            raise ValueError("inconsistent frame intervals")
                        index += 1
                        row["exact"] = validate_intervals(row, index, last_frame)
                        last_frame = row.get("end_frame", last_frame + row["frames"])
                        row.update(index=index, line=lineno, end=datetime.fromisoformat(line[1:24]))
                        if in_opening and scene == "cutscene":
                            opening_ticks += round(row["logic_hz"] * row["window_ms"] / 1000)
                        if hit and scene == "gameplay" and row["frames"]:
                            combat_window = True
                    scenes[scene].append(row)
                except (ValueError, KeyError) as error:
                    raise ValueError(f"{path}:{lineno}: invalid frame report ({error})") from error
    if not scenes:
        raise ValueError("no NG2 NX FPS records found. Launch with perf.flag next to ng2-startup.nro")
    if details:
        check_details(scenes, batches, peaks)
    for scene, rows in sorted(scenes.items()):
        def total(key):
            return sum(row[key] for row in rows)

        seconds = total("window_ms") / 1000
        fps = total("frames") / seconds
        logic = sum(row["logic_hz"] * row["window_ms"] for row in rows) / 1000 / seconds
        peak_ns = max(row.get("max_ns", row["max_ms"] * 1e6) for row in rows)
        minimum = f"{1e9 / peak_ns:.6f}" if peak_ns else "n/a"
        print(f"{scene:9s} {seconds:6.1f}s  fps={fps:.2f}  min_window_fps={min(r['fps'] for r in rows):.2f}  "
              f"min_frame_fps={minimum}  "
              f"logic_hz={logic:.2f}  max_ms={max(r['max_ms'] for r in rows):.2f}  "
              f"ge25ms={total('ge25ms'):.0f}  ge50ms={total('ge50ms'):.0f}  "
              f"repeats={total('repeats'):.0f}  failures={total('failures'):.0f}")
    if target:
        if not device:
            raise ValueError("need a Switch game log containing the 960x540 deko3d startup record")
        records = [(s, r) for s, rows in scenes.items() for r in rows]
        # A legacy summary alone cannot recover a different miss count.
        # Recount only from batches already verified by check_details.
        for _, row in records:
            if not row["exact"] or recorded_budget(row) == 1_000_000_000 // target:
                continue
            if row["intervals"] and not details:
                raise ValueError(f"need perf.flag intervals to recompute {target} FPS misses")
            raw = batches[row["index"]][1] if row["intervals"] else ()
            row["over_budget"] = sum(ns * target > 1_000_000_000 for ns in raw)
        if all(row["exact"] for _, row in records):
            scene, peak = max(records, key=lambda pair: pair[1]["max_ns"])
            gaps = sum(row["intervals"] for _, row in records)
            misses = sum(row["over_budget"] for _, row in records)
            print(f"All presents  intervals={gaps:.0f}  over_budget={misses:.0f}  "
                  f"slowest_scene={scene}  peak_frame={peak['peak_frame']:.0f}  line={peak['line']}  "
                  f"max_ns={peak['max_ns']:.0f}  "
                  f"min_frame_fps={1e9 / peak['max_ns'] if peak['max_ns'] else 0:.6f}")
            if "peak_acquire_ns" in peak and "peak_present_ns" in peak:
                print(f"Slowest interval  acquire_ms={peak['peak_acquire_ns'] / 1e6:.3f}  "
                      f"present_ms={peak['peak_present_ns'] / 1e6:.3f}")
        # Include loading, menus and transitions. One missed interval fails
        # even when the scene changes in the middle of a reporting window.
        results = [check_scene(scene, scenes[scene], totals, target)
                   for scene in sorted(set(scenes) | {"cutscene", "gameplay"})]
        if not chapter_one:
            print("Missing the start of Chapter 1 (scenario 9 entry FFFF)")
            return False
        # TU3 event 0003 spans about 6,500 logic ticks. Exclude a skip
        # or partial capture even if all the surviving windows are fast.
        print(f"Chapter 1 opening: logic_ticks={opening_ticks}  finished={finished}")
        if not finished or opening_ticks < 6000:
            print("Insufficient coverage of event 0003")
            return False
        if not combat_window:
            print("Missing a gameplay timing report after a player hit")
            return False
        return all(results)
    return True


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("logs", nargs="+", type=Path)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--profile", action="store_true", help="read rex_profile.log instead of game logs")
    mode.add_argument("--check-60", action="store_true", help="require every new Switch frame within 1/60 second")
    mode.add_argument("--check-30", action="store_true", help="require every new Switch frame within 1/30 second")
    mode.add_argument("--details", action="store_true", help="verify perf.flag intervals and show peak stage times")
    parser.add_argument("--last", type=int, help="last N complete windows of each profile")
    args = parser.parse_args()
    if args.last is not None and (args.last < 1 or not args.profile):
        parser.error("--last requires --profile and a positive window count")
    target = 60 if args.check_60 else 30 if args.check_30 else None
    if (target or args.details) and len(args.logs) != 1:
        parser.error("--check-60, --check-30 and --details require one game log per run")
    try:
        if args.profile:
            for path in args.logs:
                summarize_profile(path, args.last)
        else:
            if not summarize(args.logs, target, args.details):
                raise SystemExit(1)
    except (OSError, KeyError, ValueError) as exc:
        parser.error(str(exc))
