"""Inspect one perf.flag capture or project a Docker CPU change onto that run."""
import argparse
import csv
import math
import re
import shutil
import sys
from collections import Counter, defaultdict
from dataclasses import dataclass
from pathlib import Path
from statistics import median

from fps import BUDGET_NS, recorded_budget, validate_intervals


PHASES = ("other", "menu", "cutscene", "gameplay")
CPU = ("logic_ns", "producer_ns", "worker_ns")
COUNTERS = ("dk_draws", "dk_full", "dk_fragments", "dk_invalidate", "dk_uploads",
            "dk_readbacks", "dk_compiles")
REQUIRED = set(("attempt tick scenario phase event buttons draws vertices signature render_ns "
                "age_us draw_us sync_us texture_us pipeline_us resolve_us wait_us submit_wait_us "
                "fence_us prep_us prep_bytes queue_us submit_us pace_us acquire_us present_us "
                "textures texture_bytes pipelines shaders create_texture_us create_pipeline_us "
                "create_shader_us").split()) | set(CPU) | set(COUNTERS)
MIN_SAMPLES = 12
MODELED = ("aligned", "nearby", "signature", "band", "assumption")
ARCHIVE = Path(__file__).resolve().parents[2] / "out" / "nx" / "calibration"


@dataclass
class Capture:
    path: Path
    meta: dict
    frames: list
    repeats: int
    failures: int
    hits: int
    finished: bool


def fields(line):
    return dict(part.split("=", 1) for part in line.split())


def read_capture(path, recover_tail=False):
    """Only join rows belonging to the same completed window in the same run."""
    rows, meta, columns = [], {}, []
    banners, sequence, end, repeats, failures, hits = [], 0, 0, 0, 0, 0
    window = gaps = None
    samples = []
    last_attempt = last_tick = elapsed = 0
    in_opening = finished = False
    frames_in_scene = Counter()
    with path.open(errors="replace") as file:
        if recover_tail:
            # Recover only a single interrupted final report. Never skip a bad
            # batch between valid frames or alter the original device file.
            lines = file.readlines()
            if lines and not lines[-1].endswith("\n"):
                lines.pop()
            last = max((i for i, line in enumerate(lines) if "NG2 NX peak " in line), default=-1)
            tail = [i for i in range(last + 1, len(lines)) if "NG2 NX FPS " in lines[i]]
            if len(tail) == 1 and last >= 0:
                print(f"{path}: omitted incomplete tail from line {tail[0] + 1}", file=sys.stderr)
                lines = lines[:tail[0]]
            file = lines
        for line_no, line in enumerate(file, 1):
            _, marker, text = line.partition("NG2 NX ")
            if not marker:
                if "NG2 NX: hud=" in line:
                    if "cutscene=true event=0003" in line:
                        in_opening = True
                    elif in_opening and "cutscene=false" in line:
                        finished = True
                if finished and (hit := re.search(r"player hit .* segments=(\d+)->(\d+)", line)):
                    hits += int(hit[1]) > int(hit[2])
                continue
            try:
                if text.startswith("M4 - "):
                    banners.append(text.strip())
                elif text.startswith("calibration "):
                    if meta:
                        raise ValueError("more than one run")
                    meta = fields(text.partition(" ")[2])
                    if meta["format"] != "2" or not re.fullmatch("[a-f0-9]{16}", meta["build"]):
                        raise ValueError("unsupported calibration format or build identifier")
                    if meta.get("scene_policy") not in (None, "full"):
                        raise ValueError("unknown scene policy")
                    if meta.get("shadow_policy") not in (None, "steady"):
                        raise ValueError("unknown shadow policy")
                elif text.startswith("columns "):
                    if columns or not meta:
                        raise ValueError("missing or repeated trace header")
                    columns = text.strip().partition(" ")[2].split(",")
                    required = REQUIRED | ({"tu3_scene"} if "scene_policy" in meta else set())
                    if set(columns) != required or len(columns) != len(required):
                        raise ValueError("unknown sample layout")
                elif text.startswith("FPS "):
                    if window is not None or not columns:
                        raise ValueError("incomplete previous window or missing perf.flag format 2 header")
                    data = fields(text[4:])
                    data.pop("scene")
                    window = {k: float(v) for k, v in data.items()}
                    sequence += 1
                    if (not all(math.isfinite(v) and v >= 0 for v in window.values()) or
                            not validate_intervals(window, sequence, end) or window["window_ms"] <= 0 or
                            abs(window["fps"] - 1000 * window["frames"] / window["window_ms"]) > .01):
                        raise ValueError("invalid FPS summary")
                    end = int(window["end_frame"])
                    repeats += int(window["repeats"])
                    failures += int(window["failures"])
                    if not window["intervals"]:
                        window = None
                elif text.startswith(("intervals ", "samples ", "peak ")):
                    kind, _, payload = text.partition(" ")
                    data = fields(payload)
                    if window is None or int(data["seq"]) != sequence:
                        raise ValueError("missing or repeated window")
                    count = int(window["intervals"])
                    first = end - count + 1
                    if kind == "intervals":
                        if gaps is not None or int(data["first"]) != first:
                            raise ValueError("duplicate or misplaced interval batch")
                        gaps = [int(v) for v in data["ns"].split(",")]
                        if (len(gaps) != count or min(gaps) <= 0 or max(gaps) != window["max_ns"] or
                                sum(ns > recorded_budget(window) for ns in gaps) != window["over_budget"] or
                                first + gaps.index(max(gaps)) != window["peak_frame"]):
                            raise ValueError("intervals disagree with FPS summary")
                    elif kind == "samples":
                        if gaps is None or int(data["first"]) != first + len(samples):
                            raise ValueError("missing or repeated individual samples")
                        for encoded in data["data"].split("/"):
                            values = list(map(int, encoded.split(",")))
                            if len(values) != len(columns) or len(samples) >= count:
                                raise ValueError("incomplete or extra sample")
                            row = dict(zip(columns, values))
                            if (row["phase"] not in range(len(PHASES)) or
                                    row.get("tu3_scene", 0) not in range(4) or
                                    row["attempt"] <= last_attempt or row["tick"] < last_tick or
                                    any(value < (-1 if key.endswith("_ns") else 0)
                                        for key, value in row.items())):
                                raise ValueError("bad sample counters or ordering")
                            phase = PHASES[row["phase"]]
                            key = row["scenario"], phase, row["event"]
                            elapsed += gaps[len(samples)]
                            row.update(seq=sequence, frame=first + len(samples), elapsed_ns=elapsed, scene=phase,
                                       gap_ns=gaps[len(samples)], offset=frames_in_scene[key],
                                       contiguous=int(row["attempt"] == last_attempt + 1 and
                                                      row["tick"] == last_tick + 1))
                            frames_in_scene[key] += 1
                            last_attempt, last_tick = row["attempt"], row["tick"]
                            samples.append(row)
                    else:
                        if gaps is None or len(samples) != count:
                            raise ValueError("missing frame samples")
                        worst = samples[gaps.index(max(gaps))]
                        if (int(data["frame"]) != worst["frame"] or int(data["gap_ns"]) != max(gaps)
                                or any(worst[k] != int(data[k]) for k in ("draws", "textures", "pipelines", "shaders"))
                                or any(worst[k + "_us"] != int(data[k + "_ns"]) // 1000
                                       for k in ("draw", "wait", "acquire", "present", "queue", "fence"))):
                            raise ValueError("peak and per-frame records disagree")
                        rows.extend(samples)
                        window = gaps = None
                        samples = []
            except (KeyError, ValueError) as exc:
                raise ValueError(f"{path}:{line_no}: {exc}") from exc

    if window is not None:
        raise ValueError(f"{path}: interrupted final batch at seq={sequence}")
    if not rows or not meta or len(rows) != end - 1:
        raise ValueError(f"{path}: no complete perf.flag format 2 capture")
    source = meta.get("source")
    backend = {"switch": "TU3, deko3d", "docker": "Linux smoke test, TU3, Vulkan"}.get(source)
    if not backend or len(banners) != 1 or backend + ", 960x540, 60 Hz" not in banners[0]:
        raise ValueError(f"{path}: inconsistent source or multiple sessions")
    return Capture(path, meta, rows, repeats, failures, hits, finished)


def eligible(row):
    # A real interval may span a failed swap, a repeat or multiple logic ticks.
    # Never price that whole interval using just the final swap's CPU counters.
    return row["contiguous"] and all(row[k] > 0 for k in CPU)


def group_keys(row):
    # Cutscene edits are local to a shot. A menu left open or a different route
    # through combat has no stable time origin, so use its command mix instead.
    phase = (row["scenario"], row["scene"], row["event"])
    if row["scene"] == "cutscene":
        phase += (row["offset"] // 120,)
    exact = phase + ("signature", row["signature"], row["draws"], row["vertices"])

    def band(n):
        return int(4 * math.log2(n)) if n > 0 else -1

    return exact, phase + ("band", band(row["draws"]), band(row["vertices"]))


def groups(capture):
    buckets = defaultdict(list)
    for row in capture.frames:
        if eligible(row) and segment(row) != "opening":
            for key in group_keys(row):
                buckets[key].append(row)
    # Use median per-thread CPU costs, never Vulkan wall time or Docker FPS.
    return {key: tuple(median(r[lane] for r in rows) for lane in CPU)
            for key, rows in buckets.items() if len(rows) >= MIN_SAMPLES}


def comparable_work(a, b):
    # The same shot can vary by a few draws between two runs. Require
    # close counts in both dimensions. In particular, keep zero distinct.
    return all(abs(a[k] - b[k]) * divisor <= max(a[k], b[k])
               for k, divisor in (("draws", 50), ("vertices", 200)))


def align_opening(reference, other, approximate=False):
    # Frame numbers before New Game depend on when the user pressed Start.
    # Anchor at the opening, then require the same ordered draw stream within
    # four frames. Only relax the draw test at the exact event position.
    frames = [r for r in other.frames if segment(r) == "opening"]
    last = -1
    result = {}
    for row in reference.frames:
        if segment(row) != "opening" or not eligible(row):
            continue
        at = row["offset"]
        if at >= len(frames):
            break
        key = group_keys(row)[0]
        candidates = range(max(last + 1, at - 4), min(len(frames), at + 5))
        match = min((i for i in candidates if eligible(frames[i]) and
                     frames[i]["buttons"] == row["buttons"] and group_keys(frames[i])[0] == key),
                    key=lambda i: abs(i - at), default=None)
        if (match is None and approximate and at > last and eligible(frames[at]) and
                frames[at]["buttons"] == row["buttons"] and comparable_work(row, frames[at])):
            match = at
        if match is not None:
            result[row["frame"]] = frames[match]
            last = match
    return result


def paired_factors(reference, before, after):
    if before.meta["source"] != "docker" or after.meta["source"] != "docker":
        raise ValueError("the baseline and candidate must be Docker runs")
    if reference.meta["build"] != before.meta["build"]:
        raise ValueError("the Docker baseline must match the captured source build")
    # The original render thread sometimes blits a previous front buffer.
    # A ratio of CPU costs for similar draws cannot price the missing scene
    # or replace the GPU time of those intervals.
    if len({run.meta.get("scene_policy") for run in (reference, before, after)}) != 1:
        raise ValueError("incompatible TU3 scene policies for CPU projection")
    # Earlier TU3 runs could fade out casters and both shadow filters
    # under load. CPU scaling cannot reconstruct their missing GPU work.
    if len({run.meta.get("shadow_policy") for run in (reference, before, after)}) != 1:
        raise ValueError("incompatible TU3 shadow policies for CPU projection")
    if before.failures or after.failures:
        raise ValueError("a Docker run contains failed presents")
    a, b = groups(before), groups(after)
    ratios = {key: tuple(y / x for x, y in zip(a[key], b[key])) for key in a.keys() & b.keys()}
    # Many opening frames have a unique signature. Use the median of the
    # paired CPU ratios in a short time block, not one noisy timing ratio.
    left, right = (align_opening(reference, run, approximate=True) for run in (before, after))
    paired = defaultdict(list)
    for row in reference.frames:
        index = row["frame"]
        if index in left and index in right:
            key = group_keys(row)[0]
            exact = all(group_keys(run[index])[0] == key for run in (left, right))
            paired[row["offset"] // 120, "aligned" if exact else "nearby"].append(index)
    for (_, label), indices in paired.items():
        if len(indices) < MIN_SAMPLES:
            continue
        factors = tuple(median(right[i][k] / left[i][k] for i in indices) for k in CPU)
        for index in indices:
            ratios[index] = factors, label
    return ratios


def impact(row, factors):
    """Estimated change in the CPU-sensitive part of this submission interval."""
    # The threads pipeline work. Summing them would count parallel time twice.
    old = max(row[key] for key in CPU)
    new = max(row[key] * factor for key, factor in zip(CPU, factors))
    # Keep the observed driver, pacing and fence delays. They can overlap
    # each other, too. None of these readings is direct GPU execution time.
    protected = max(row["render_ns"], 1000 * row["fence_us"],
                    1000 * (row["acquire_us"] + row["present_us"] + row["pace_us"]))
    available = max(0, row["gap_ns"] - protected)
    return min(old, available) * (new / old - 1.0)


def project(reference, paired=None, scale=None):
    projected = []
    for row in reference.frames:
        factors, match = None, "no_match"
        if not eligible(row):
            match = "discontinuous_or_missing_cpu"
        elif scale is not None:
            factors, match = scale, "assumption"
        elif row["frame"] in paired:
            factors, match = paired[row["frame"]]
        elif segment(row) != "opening":
            for key, label in zip(group_keys(row), ("signature", "band")):
                if key in paired:
                    factors, match = paired[key], label
                    break
        delta = impact(row, factors) if factors is not None else 0
        # Keep every real interval. Unmatched rows retain their observed cost
        # and are explicitly marked, including the slowest frame in a scene.
        half = max(1, round(row["gap_ns"] + delta * 0.5))
        full = max(1, round(row["gap_ns"] + delta))
        ratios = factors if factors is not None else ("", "", "")
        projected.append(dict(row, match=match, logic_ratio=ratios[0], producer_ratio=ratios[1],
                              worker_ratio=ratios[2], half_ns=half, full_ns=full))
    return projected


def segment(row):
    if row["scenario"] == 9 and row["scene"] == "cutscene" and row["event"] == 3:
        return "opening"
    return row["scene"]


def complete_chapter(capture):
    return (sum(segment(row) == "opening" for row in capture.frames) >= 6000 and
            capture.finished and capture.hits and not capture.failures)


def baseline_path(capture):
    return ARCHIVE / capture.meta["build"] / "chapter.log"


def save_baseline(capture):
    if capture.meta["source"] != "docker" or not complete_chapter(capture):
        raise ValueError("archive requires a complete Docker opening and a post-opening hit")
    if not any(eligible(row) and segment(row) == "opening" for row in capture.frames):
        raise ValueError("missing CPU counters in the opening")
    path = baseline_path(capture)
    path.parent.mkdir(parents=True, exist_ok=True)
    # An accidental second run must not overwrite the original baseline.
    with capture.path.open("rb") as original, path.open("xb") as dest:
        shutil.copyfileobj(original, dest)
    print(f"Archived {path}")


def rates(rows, key):
    total = sum(row[key] for row in rows)
    slowest = max(rows, key=lambda r: r[key])
    missed = sum(r[key] > BUDGET_NS for r in rows)
    return (f"avg={len(rows) * 1e9 / total:.2f} min={1e9 / slowest[key]:.6f} "
            f"peak_ms={slowest[key] / 1e6:.3f} frame={slowest['frame']} over_budget={missed}")


def report(capture, rows, projected):
    meta = capture.meta
    print(f"source={meta['source']} build={meta['build']} intervals={len(rows)} "
          f"repeats={capture.repeats} failures={capture.failures}")
    if meta["source"] == "docker":
        print("DOCKER ONLY. Software-renderer data. No Switch FPS projection.")
    else:
        clocks = [int(meta[k]) for k in ("cpu_hz", "gpu_hz", "ram_hz")]
        print("Startup MHz (CPU/GPU/RAM):", "/".join(f"{v / 1e6:g}" if v else "unknown" for v in clocks))
    if projected:
        print("CPU sensitivity only. Half/full are 50%/100% transfer assumptions, not acceptance tests.")
    by_scene = defaultdict(list)
    for row in rows:
        by_scene[segment(row)].append(row)
    if not complete_chapter(capture):
        print("Incomplete Chapter 1 coverage, failed presents or missing post-opening hit.")
    print(f"CPU-eligible={sum(bool(eligible(r)) for r in rows)}/{len(rows)}")
    for name, group in [("all", rows), *sorted(by_scene.items())]:
        print(f"{name} n={len(group)} measured {rates(group, 'gap_ns')}")
        peak = max(group, key=lambda r: r["gap_ns"])
        print(f"  peak seq={peak['seq']} tick={peak['tick']} time_s={peak['elapsed_ns'] / 1e9:.3f} "
              + " ".join(f"{k[:-3]}_ms={peak[k] / 1e6:.3f}" if peak[k] >= 0 else f"{k[:-3]}_ms=n/a"
                         for k in (*CPU, "render_ns"))
              + f" fence_ms={peak['fence_us'] / 1000:.3f} present_ms={peak['present_us'] / 1000:.3f}")
        if projected:
            matches = Counter(r["match"] for r in group)
            matched = sum(matches[key] for key in MODELED)
            print(f"  modeled={matched}/{len(group)} " + " ".join(f"{k}={v}" for k, v in sorted(matches.items())))
            if matched:
                print("  half", rates(group, "half_ns"))
                print("  full", rates(group, "full_ns"))
                worst = max(group, key=lambda r: r["full_ns"])
                print(f"  full peak match={worst['match']} scenario={worst['scenario']} "
                      f"event={worst['event']:04X} draws={worst['draws']}")
    if projected and not any(r["match"] in MODELED for r in rows):
        raise ValueError("no compatible CPU samples. No projection possible")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("capture", type=Path, help="format 2 game log")
    parser.add_argument("--baseline", type=Path, help="override the archived Docker log for this source build")
    parser.add_argument("--save-baseline", action="store_true", help="archive this complete Docker capture")
    parser.add_argument("--candidate", type=Path, help="Docker log after changing the CPU implementation")
    parser.add_argument("--scale", metavar="ROLE=FACTOR", action="append", default=[],
                        help="what-if multiplier for logic, producer or worker CPU time")
    parser.add_argument("--csv", type=Path, help="export all measured and modeled frame rows")
    parser.add_argument("--host-test", action="store_true", help="permit Docker input for a dry run")
    parser.add_argument("--recover-tail", action="store_true", help="ignore one unfinished last report in a crash log")
    args = parser.parse_args()
    if (args.baseline and not args.candidate) or (args.candidate and args.scale):
        parser.error("use --candidate with an optional --baseline, or use --scale")
    if args.save_baseline and (args.candidate or args.scale or args.recover_tail):
        parser.error("--save-baseline requires an unmodified Docker run")
    try:
        ref = read_capture(args.capture, args.recover_tail)
        if ref.meta["source"] != "switch" and not (args.host_test or args.save_baseline):
            parser.error("a real Switch log is required. Use --host-test for a Docker dry run")
        rows = ref.frames
        if args.save_baseline:
            save_baseline(ref)
        if args.candidate:
            before, after = map(read_capture, (args.baseline or baseline_path(ref), args.candidate))
            factors = paired_factors(ref, before, after)
            print(f"Docker {before.meta['build']} -> {after.meta['build']}")
            if before.meta["build"] == after.meta["build"]:
                print("Same-build control. Differences may reflect run-to-run noise.")
            rows = project(ref, paired=factors)
        if args.scale:
            factors = [1.] * len(CPU)
            for option in args.scale:
                key, value = option.split("=")
                factor = float(value)
                if not math.isfinite(factor) or factor < 0:
                    raise ValueError("expected a nonnegative, finite CPU time multiplier")
                factors[CPU.index(key + "_ns")] = factor
            print("What-if time multipliers:", dict(zip(CPU, factors)))
            rows = project(ref, scale=factors)
        report(ref, rows, rows is not ref.frames)
        if args.csv:
            with args.csv.open("x", newline="") as output:
                writer = csv.DictWriter(output, fieldnames=list(rows[0]))
                writer.writeheader()
                writer.writerows(rows)
    except (ValueError, OSError, KeyError, OverflowError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
