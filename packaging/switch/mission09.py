"""Measure Mission 01 or 09 gameplay intervals from one TU3 perf.flag log."""
import argparse
import csv
import sys
from collections import Counter
from dataclasses import replace
from pathlib import Path
from statistics import median

from calibrate import CPU, MODELED, eligible, fields, paired_factors, project, read_capture

TARGET = 60
HEAVY = 700
# The reference has a gap between 68 and 301 calls. Use a fixed split
# across runs and count actual draw calls, without assigning a reason.
LIGHT = 100
NS = 1_000_000_000


def gameplay(capture, mission=9):
    # TU3 mission table, confirmed by the arena and scenario in the capture.
    scenario = {1: 62, 9: 61}[mission]
    rows = [r for r in capture.frames if r["scenario"] == scenario and r["scene"] == "gameplay"]
    if not rows:
        raise ValueError(f"no Mission {mission:02} gameplay intervals in this capture")
    return rows


def measure(rows):
    gaps = sorted(r["gap_ns"] for r in rows)
    total = sum(gaps)
    n = len(gaps)
    return (n * NS / total, total, gaps[(95 * n - 1) // 100],
            sum(interval * TARGET > NS for interval in gaps))


def meets_target(source, gaps):
    # A single late frame fails even when the average clears the budget.
    return source == "switch" and bool(gaps) and all(0 < ns * TARGET <= NS for ns in gaps)


def describe_minimum(rows, key):
    slow = max(rows, key=lambda row: row[key])
    ns = slow[key]
    misses = sum(r[key] * TARGET > NS for r in rows)
    return (f"minimum {NS / ns:.5f} FPS, longest {ns} ns at attempt {slow['attempt']}, "
            f"{misses}/{len(rows)} intervals below {TARGET} FPS")


def describe_estimate(rows):
    total = sum(r["full_ns"] for r in rows)
    counts = Counter(r["match"] for r in rows)
    matches = sum(counts[m] for m in MODELED)
    worst = max(rows, key=lambda row: row["full_ns"])
    over = max(0, worst["full_ns"] - NS // TARGET)
    return (f"matched {matches}/{len(rows)}, mean {len(rows)*NS / total:.5f} FPS, "
            f"{describe_minimum(rows, 'full_ns')}, peak match={worst['match']}, "
            f"need {over / 1e6:.6f} ms off that peak, "
            f"signature {counts['signature']}, band {counts['band']}, unmodeled {len(rows)-matches}")


def trace_bytes(path):
    # Host tracing is opt-in and separate from perf.flag. The usual smoke
    # layout stores these files beside ng2.log, even with verification off.
    # Other layouts can contain unrelated files, so only warn on detection.
    total = 0
    for name in ("layouts", "samplers", "loading", "producer", "worker", "stages", "textures"):
        sidecar = path.with_name(name + ".csv")
        if sidecar.is_file():
            total += sidecar.stat().st_size
    return total


def load_runs(paths):
    # Pool already measured costs only. Never splice timestamps across
    # launches, include verification instrumentation or mix source builds.
    runs = []
    seen = set()
    for path in paths:
        run = read_capture(path)
        if run.meta["source"] != "docker" or run.repeats or run.failures:
            raise ValueError(f"invalid Docker comparison run {path}")
        if "NG2 NX native verified " in path.read_text(errors="replace"):
            raise ValueError(f"disable native verification to measure CPU costs in {path}")
        traced = trace_bytes(path)
        if traced:
            print(f"warning: {traced:,} host trace bytes beside {path}. For comparable CPU costs "
                  "leave NG2_NX_TRACE_DIR unset on both runs.", file=sys.stderr)
        if path.resolve() in seen:
            raise ValueError(f"duplicate input {path}")
        seen.add(path.resolve())
        if runs and run.meta["build"] != runs[0].meta["build"]:
            raise ValueError("the runs within each comparison group must share a build")
        runs.append(replace(run, frames=gameplay(run)))
    return runs


def combined(runs):
    return replace(runs[0], frames=[row for run in runs for row in run.frames])


def pool_runs(paths):
    return combined(load_runs(paths))


def sensitivity(capture, baselines, candidates):
    """Omit one Docker launch at a time. Always keep every reference interval."""
    ref = replace(capture, frames=gameplay(capture))
    for name, runs in (("baseline", baselines), ("candidate", candidates)):
        if len(runs) < 2:
            continue
        for i in range(len(runs)):
            rest = runs[:i] + runs[i+1:]
            before = combined(rest if name == "baseline" else baselines)
            after = combined(rest if name == "candidate" else candidates)
            rows = project(ref, paired_factors(ref, before, after))
            peak = max(rows, key=lambda r: r["full_ns"])
            matched = sum(r["match"] in MODELED for r in rows)
            fps = len(rows) * NS / sum(r["full_ns"] for r in rows)
            yield (f"without Docker {name} {i+1}, matched {matched}/{len(rows)}, "
                   f"mean {fps:.5f} FPS, minimum {NS / peak['full_ns']:.5f} FPS "
                   f"at attempt {peak['attempt']} ({peak['match']})")


def projection(capture, before, after, csv_path=None):
    if capture.meta["source"] != "switch":
        raise ValueError("a Switch reference capture is required")
    # Retain the original timing of unmatched intervals, including outliers.
    capture = replace(capture, frames=gameplay(capture))
    factors = paired_factors(capture, before, after)
    rows = project(capture, factors)
    print(f"CPU projection {before.meta['build']} -> {after.meta['build']}, "
          "GPU and overlap held at reference timing")
    for label, data in (("all", rows), ("heavy", [r for r in rows if r["draws"] >= HEAVY])):
        if data:
            print(f"{label} {describe_estimate(data)}")
    optimistic = project(capture, scale=(0, 0, 0))
    print(f"Model bound if all tracked CPU work cost zero, {describe_minimum(optimistic, 'full_ns')}")
    print("This bound keeps the reference waits and unmeasured work. GPU changes require new device timings.")
    if csv_path:
        for row, limit in zip(rows, optimistic):
            row["zero_cpu_ns"] = limit["full_ns"]
            row["over_budget_ns"] = max(0, row["full_ns"] - NS // TARGET)
        samples, _, cuts, tails = telemetry(capture.path, rows)
        export_csv(csv_path, rows, samples, cuts, tails)


def workload(rows, samples):
    """Keep the observed cadence separate from work that can overlap it."""
    for heavy in (False, True):
        group = [r for r in rows if (r["draws"] >= HEAVY) == heavy]
        if not group:
            continue
        n = len(group)
        label = (">=" if heavy else "<") + str(HEAVY)
        elapsed = sum(r["gap_ns"] for r in group)
        line = f"draws {label} on {n} intervals, mean {elapsed / n / 1e6:.3f} ms"
        # CPU counters cover a single attempt. Missing counters, repeats and
        # failed attempts must not dilute the measured cost of a thread.
        cpu = [r for r in group if eligible(r)]
        if cpu:
            means = [sum(r[key] for r in cpu) / len(cpu) / 1e6 for key in CPU]
            line += f", CPU logic/producer/worker {'/'.join(f'{v:.3f}' for v in means)} ms ({len(cpu)}/{n})"
        gpu = [samples[r["attempt"]] for r in group if r["attempt"] in samples]
        if gpu:
            late = sum(ns * TARGET > NS for ns in gpu)
            line += (f", GPU main {sum(gpu) / len(gpu) / 1e6:.3f} ms ({len(gpu)}/{n}), "
                     f"{late}/{len(gpu)} GPU samples over budget")
        yield line


def budget_pressure(rows):
    # These counters can overlap. They are observations for the recorded
    # attempts, not a partition of frame time or an attribution of stalls.
    budget = NS // TARGET
    timings = sorted(r["gap_ns"] for r in rows)
    p99 = timings[(99 * len(rows) - 1) // 100]
    peak = max(rows, key=lambda r: r["gap_ns"])
    yield f"p99 {p99 / 1e6:.3f} ms, intervals >=50 ms {sum(t >= 50_000_000 for t in timings)}"
    if eligible(peak):
        times = "/".join(f"{peak[k]/1e6:.3f}" for k in CPU)
        yield f"longest interval attempt {peak['attempt']}, CPU logic/producer/worker {times} ms"
    for tag, group in (("all", rows), ("heavy", [r for r in rows if r["draws"] >= HEAVY])):
        paired = [r for r in group if eligible(r) and r.get("fence_us", -1) >= 0]
        if not paired:
            continue
        cpu_hits = [max(r[k] for k in CPU) > budget for r in paired]
        waits = [r["fence_us"] * 1000 > budget for r in paired]
        both = sum(a and b for a, b in zip(cpu_hits, waits))
        yield (f"{tag} attempts over {budget:,} ns, at least one CPU thread {sum(cpu_hits)}, "
               f"fence wait {sum(waits)}, both {both}, coverage {len(paired)}/{len(group)}")


def transitions(rows, samples, tails):
    """Compare the same heavy workload after low and high draw counts.

    Only directly adjacent submissions can form a pair. An unmatched
    interval still contributes to the overall FPS and long-frame count.
    """
    pairs = [(a, b) for a, b in zip(rows, rows[1:]) if a["contiguous"] and b["contiguous"]
             and b["attempt"] == a["attempt"] + 1]
    if not pairs:
        return
    long = sum(r["gap_ns"] >= 50_000_000 for r in rows)
    after = sum(b["gap_ns"] >= 50_000_000 and a["draws"] <= LIGHT for a, b in pairs)
    yield (f"adjacent attempts {len(pairs)}/{len(rows)-1}, intervals >=50 ms after "
           f"<={LIGHT} draws {after}/{long}")
    for tag, low, high in ((f"<={LIGHT}", 0, LIGHT), (f">={HEAVY}", HEAVY, float("inf"))):
        group = [b for a, b in pairs if low <= a["draws"] <= high and b["draws"] >= HEAVY]
        if not group:
            continue
        n = len(group)
        ms = [r["gap_ns"] / 1e6 for r in group]
        line = (f"draws {tag} to >={HEAVY} on {n} intervals, mean {sum(ms)/n:.3f} ms, "
                f"p95 {sorted(ms)[(95*n-1)//100]:.3f} ms, >=50 ms {sum(x >= 50 for x in ms)}")
        # GPU time belongs to its own attempt. A readback may be for an
        # older source. Keep both distinct from CPU and fence timings.
        for label, values in (
            ("max thread CPU", [max(r[k] for k in CPU) / 1e6 for r in group if eligible(r)]),
            ("fence", [r["fence_us"] / 1e3 for r in group if r.get("fence_us", -1) >= 0]),
            ("GPU", [samples[r["attempt"]] / 1e6 for r in group if r["attempt"] in samples]),
            ("readback wait", [tails[r["attempt"]][1] / 1e6 for r in group if r["attempt"] in tails]),
        ):
            if values:
                line += f", {label} median {median(values):.3f} ms ({len(values)}/{n})"
        yield line


def check_mesh_batch(p):
    # A native draw uploads one 3x4 matrix per instance and exactly one
    # local mesh. Old captures predate these counters and stay readable.
    if "mesh_draws" not in p and "mesh_copy_bytes" not in p:
        return
    keys = ("hardware_instances", "tested_instances", "hidden_instances", "hidden_indices",
            "matrix_bound_bytes", "matrix_copy_bytes", "mesh_draws", "mesh_copy_bytes",
            "instance_used", "instance_eligible", "instance_indices")
    if any(p.get(k, -1) < 0 for k in keys):
        raise ValueError("incomplete native mesh counters")
    draws, instances = p["mesh_draws"], p["hardware_instances"]
    compact = ("indirect_draws", "compacted_instances", "compacted_indices")
    if any(k in p for k in compact):
        commands, removed, indices = (p.get(k, -1) for k in compact)
        if not (0 <= commands <= draws and 0 <= removed <= min(p["hidden_instances"], 511 * commands)
                and removed <= indices <= p["hidden_indices"] and bool(removed) == bool(indices)):
            raise ValueError(f"inconsistent indirect draws at attempt {p['first_attempt']}")
    if not (2 * draws <= instances <= 512 * draws
            and p["matrix_copy_bytes"] == 48 * instances <= p["matrix_bound_bytes"]
            and p["mesh_copy_bytes"] % 20 == 0
            and 20 * draws <= p["mesh_copy_bytes"] <= 20 * 512 * draws
            and p["hidden_instances"] <= p["tested_instances"] <= instances
            and p["hidden_indices"] <= p["instance_used"] <= p["instance_eligible"] <= p["instance_indices"]):
        raise ValueError(f"inconsistent native mesh counters at attempt {p['first_attempt']}")


def swap_summary(path, rows, mission=9):
    """Align individual job events and whole worker groups by attempt, never by log order."""
    groups = {name: {} for name in ("handoff", "validation", "blocks")}
    events, placements = {}, {}
    stages = ("tail_ns", "ui_ns", "finish_ns", "release_ns", "wake_ns")
    ids = {r["attempt"] for r in rows}
    for line in path.open(errors="replace"):
        name, _, raw = line.partition("NG2 NX ")[2].partition(" ")
        if name not in groups and name not in ("jobs", "placement"):
            continue
        data = fields(raw)
        first, last = int(data.pop("first")), int(data.pop("last"))
        if last != first + 31:
            # Failed or unthreaded swaps can interrupt a worker window.
            continue
        attempts = range(first, last + 1)
        if name in ("jobs", "placement"):
            key, width, dst = (("count_jobAgeNs_readyAgeNs", 3, events) if name == "jobs" else
                               ("maxSmallNs_maxLargeNs", 2, placements))
            entries = data.get(key, "").rstrip("/").split("/")
            if len(entries) != 32:
                raise ValueError(f"incomplete {name} events at attempt {first}")
            for i, entry in zip(attempts, entries):
                if i not in ids:
                    continue
                event = tuple(map(int, entry.split(",")))
                if len(event) != width or min(event) < 0 or i in dst:
                    raise ValueError(f"invalid or repeated {name} event at attempt {i}")
                dst[i] = event
        elif ids.issuperset(attempts):
            p = {k: int(v) for k, v in data.items()}
            if first in groups[name] or min(p.values()) < 0:
                raise ValueError(f"invalid or repeated {name} at attempt {first}")
            if name == "handoff":
                parts = sum(p[k] for k in stages)
                if (p["early"] > 32 or p["peak_attempt"] not in attempts or
                        p["peak_ns"] > p["total_ns"] or parts > p["total_ns"] or
                        (p["early"] == 32 and parts != p["total_ns"]) or (not p["early"] and parts)):
                    raise ValueError(f"inconsistent handoff times at attempt {first}")
            groups[name][first] = p

    # Compare the same attempt span as the original 126-frame Mission 09
    # capture. Never splice another battle or menu across an interruption.
    spans = [("all", rows)]
    if mission == 9 and len(rows) > 126:
        opening = []
        for r in rows[:126]:
            if opening and (not r.get("contiguous", 1) or r["attempt"] != opening[-1]["attempt"] + 1):
                break
            opening.append(r)
        spans.insert(0, ("start", opening))

    for label, subset in spans:
        first, last = subset[0]["attempt"], subset[-1]["attempt"]
        prefix = f"{label} {first}-{last}"
        if label == "start":
            fps, total, _, _ = measure(subset)
            misses = sum(r["gap_ns"] * 45 > NS for r in subset)
            yield (f"{prefix} ({len(subset)} intervals) {fps:.2f} FPS, {total / len(subset) / 1e6:.3f} ms, "
                   f"{misses} below 45 FPS, peak {max(r['gap_ns'] for r in subset) / 1e6:.3f} ms")
        jobs = [events[i] for i in sorted(events) if first <= i <= last]
        if jobs:
            yield f"{prefix} TU3 completion posts {sum(e[0] for e in jobs)} over {len(jobs)}/{len(subset)} intervals"
            for k, field in ((1, "last completion"), (2, "frame ready")):
                ages = [e[k] for e in jobs if e[k]]
                if ages:
                    yield f"  {field} to swap median {median(ages)/1e6:.3f} ms on {len(ages)} events"

        # A completed placement loop can overlap the other worker and
        # other stages. Zero is missing, never a zero-cost placement.
        for lane, size in enumerate(("small", "large")):
            times = sorted((v[lane], i) for i, v in placements.items() if first <= i <= last and v[lane])
            if times:
                p95 = times[(len(times)*95-1)//100][0]
                peak, attempt = times[-1]
                yield (f"{prefix} {size} placement wall on {len(times)}/{len(subset)} intervals, "
                       f"median {median(t[0] for t in times)/1e6:.3f} ms, p95 {p95/1e6:.3f} ms, "
                       f"peak {peak/1e6:.3f} ms at attempt {attempt}")

        for name, windows in groups.items():
            samples = [p for i, p in windows.items() if first <= i and i + 31 <= last]
            if not samples:
                continue
            n = len(samples) * 32
            t = Counter()
            for sample in samples:
                t.update(sample)
            hdr = f"{prefix} {name} on {n}/{len(subset)} whole-window intervals"
            if name == "handoff":
                peak = max(samples, key=lambda p: p["peak_ns"])
                yield (f"{hdr}, mean {t['total_ns']/n/1e6:.3f} ms, peak "
                       f"{peak['peak_ns']/1e6:.3f} ms at {peak['peak_attempt']}")
                early = t["early"]
                if early:
                    yield f"  {early} early releases, mean ms " + ", ".join(
                        f"{k[:-3]} {t[k]/early/1e6:.3f}" for k in stages)
            elif name == "validation":
                yield (f"{hdr}, hashed {t['hash_bytes']/n/2**20:.3f} MiB/frame, "
                       f"block reuses {t['block_reuses']}, stream reuses {t['stream_reuses']}, "
                       f"upload bytes initial {t['first_upload']} changed {t['update']} late {t['late']}")
            else:
                yield f"{hdr}, " + ", ".join(
                    f"{fmt.upper()} changes {t[fmt+'_changes']}/{t[fmt+'_checks']}, {t[fmt+'_bytes']} bytes"
                    for fmt in ("bc1", "bc3"))


def telemetry(path, rows):
    ids = {r["attempt"] for r in rows}
    samples, groups, cuts, tails = {}, [], {}, {}
    for line in path.open(errors="replace"):
        if "NG2 NX gpu attempt_ns=" in line:
            for pair in line.partition("NG2 NX gpu attempt_ns=")[2].strip().split(","):
                attempt, ns, *mark = map(int, pair.split("/"))
                if attempt in ids:
                    if attempt in samples or ns < 0 or len(mark) > 1 or (mark and not 0 <= mark[0] <= ns):
                        raise ValueError(f"invalid GPU timing for attempt {attempt}")
                    samples[attempt] = ns
                    if mark:
                        cuts[attempt] = mark[0]
        elif "NG2 NX tail attempt_ns=" in line:
            for item in line.partition("NG2 NX tail attempt_ns=")[2].strip().split(","):
                attempt, source, total, submit, fence, early = map(int, item.split("/"))
                if attempt in ids:
                    # A source of zero indicates no timestamps for this slot.
                    if (attempt in tails or not 0 <= source < attempt or min(submit, fence) < 0
                            or submit + fence > total or early not in (0, 1)):
                        raise ValueError(f"invalid readback wait for attempt {attempt}")
                    tails[attempt] = (source or "", total, submit, fence, early)
        elif "NG2 NX pipeline first_attempt=" in line:
            p = {k: int(v) for k, v in fields(line.partition("NG2 NX pipeline ")[2]).items()}
            # Never estimate the counters for partial or mixed-scene batches.
            first, last = p["first_attempt"], p["last_attempt"]
            if last - first + 1 == p["frames"] == 32 and all(i in ids for i in range(first, last + 1)):
                check_mesh_batch(p)
                if "binding_reuses" in p or "game_draws" in p:
                    if not 0 <= p.get("binding_reuses", -1) <= p.get("game_draws", -1):
                        raise ValueError("invalid queued game draw binding counters")
                if p.keys() & {"shared_uploads", "shared_compact", "uniform_subset_vs", "uniform_subset_ps"}:
                    if not (0 <= p.get("shared_compact", -1) <= p.get("shared_uploads", -1)
                            and 0 <= p.get("uniform_subset_vs", -1) <= p.get("reuse_vs", -1)
                            and 0 <= p.get("uniform_subset_ps", -1) <= p.get("reuse_ps", -1)):
                        raise ValueError("invalid uniform upload counters")
                if "shared_reuse" in p:
                    if p["shared_reuse"] < 0 or min(p.get("shared_uploads", -1), p.get("shared_compact", -1)) < 0:
                        raise ValueError("invalid shared reuse counter")
                if p.get("packed_colors", 0) < 0:
                    raise ValueError("invalid packed color count")
                if p.keys() & {"sampler_queries", "sampler_shared"}:
                    if not 0 <= p.get("sampler_shared", -1) <= p.get("sampler_queries", -1):
                        raise ValueError("invalid shared sampler count")
                if p.keys() & {"layout_queries", "layout_hits"}:
                    if not 0 <= p.get("layout_hits", -1) <= p.get("layout_queries", -1):
                        raise ValueError("invalid texture layout count")
                if p.keys() & {"shader_queries", "shader_hits", "shader_requests", "shader_reused"}:
                    if not (0 <= p.get("shader_hits", -1) <= p.get("shader_queries", -1)
                            and 0 <= p.get("shader_reused", -1) <= p.get("shader_requests", -1) <= p["shader_queries"]):
                        raise ValueError("invalid shader reuse counters")
                if p.keys() & {"material_draws", "material_hits"}:
                    if not 0 <= p.get("material_hits", -1) <= p.get("material_draws", -1):
                        raise ValueError("invalid material pipeline counters")
                if p.keys() & {"lighting_draws", "lighting_hits", "lighting_inputs", "lighting_used"}:
                    if not (0 <= p.get("lighting_hits", -1) <= p.get("lighting_draws", -1)
                            and 0 <= p.get("lighting_used", -1) <= p.get("lighting_inputs", -1)
                            and (p["lighting_hits"] or not p["lighting_used"])
                            and (p["lighting_draws"] or not p["lighting_inputs"])):
                        raise ValueError("invalid lighting pipeline counters")
                if p.keys() & {"lighting_three", "lighting_three_inputs"}:
                    if not (0 <= p.get("lighting_three", -1) <= p.get("lighting_hits", -1)
                            and 0 <= p.get("lighting_three_inputs", -1) <= p.get("lighting_used", -1)
                            and (p["lighting_three"] or not p["lighting_three_inputs"])):
                        raise ValueError("invalid three-light counters")
                groups.append(p)
    # A log can end between the totals line and its corresponding tail
    # line. Never interpolate absent waits. If the line is present its
    # data must agree with the independently accumulated counters.
    for group in groups:
        batch = [tails[i] for i in range(group["first_attempt"], group["last_attempt"] + 1) if i in tails]
        if batch and "read_waits" in group:
            if (len(batch) != group["read_waits"] or sum(t[1] for t in batch) != group["read_ns"]
                    or sum(t[3] for t in batch) != group["read_fence_ns"]
                    or sum(t[4] for t in batch) != group["readback_early"]):
                raise ValueError(f"readback wait totals disagree at attempt {group['first_attempt']}")
    return samples, groups, cuts, tails


LEGACY_PHASES = ("shadow", "horizontal", "vertical", "scene", "tone", "composite", "ui", "present", "readback")
PHASES = (*LEGACY_PHASES, "blit")


def stage_marks(path, rows, samples, cuts):
    """Offsets from list start, reported every fourth frame. An absent pass stays absent."""
    selected = {row["attempt"] for row in rows}
    marks = {}
    for line in path.open(errors="replace"):
        if "NG2 NX stages attempt_ns=" not in line:
            continue
        for entry in line.partition("NG2 NX stages attempt_ns=")[2].strip().split(","):
            attempt, total, *offsets = entry.split("/")
            attempt, total = int(attempt), int(total)
            if attempt not in selected:
                continue
            if (attempt in marks or len(offsets) not in (len(LEGACY_PHASES), len(PHASES))
                    or total < 0 or samples.get(attempt, total) != total):
                raise ValueError(f"invalid stage sample at attempt {attempt}")
            data = {k: int(v) for k, v in zip(PHASES, offsets) if v != "-"}
            if "blit" in data and ("present" not in data or data["blit"] < data["present"]):
                raise ValueError(f"invalid display image timing at attempt {attempt}")
            if any(not 0 <= v <= total for v in data.values()) or (
                    attempt in samples and data.get("readback") != cuts.get(attempt)):
                raise ValueError(f"inconsistent stage mark at attempt {attempt}")
            marks[attempt] = dict(data, end=total)
    return marks


DRAW_CLASSES = ("skin", "mesh", "blend")


def draw_probes(path, rows, samples):
    """One rotating draw per class per sampled list. Never sum these as a frame."""
    selected = {row["attempt"] for row in rows}
    result = {}
    label = "NG2 NX draws skin_mesh_blend="
    for line in path.open(errors="replace"):
        if label not in line:
            continue
        for entry in line.partition(label)[2].strip().split(","):
            attempt, *classes = entry.split("/")
            attempt = int(attempt)
            if attempt not in selected:
                continue
            if attempt in result or len(classes) != len(DRAW_CLASSES):
                raise ValueError(f"invalid GPU draw group at attempt {attempt}")
            row = result[attempt] = {}
            for key, data in zip(DRAW_CLASSES, classes):
                count, *fields = data.split(":")
                count = int(count)
                if count < 0:
                    raise ValueError(f"negative draw count at attempt {attempt}")
                row[key + "_draws"] = count
                if fields == ["-"]:
                    continue
                index, shader, elapsed = fields
                index, elapsed = int(index), int(elapsed)
                if (not 0 <= index < count or len(shader) != 16 or not 0 < int(shader, 16) < (1 << 64)
                        or not 0 <= elapsed <= samples.get(attempt, elapsed)):
                    raise ValueError(f"invalid GPU draw sample at attempt {attempt}")
                row[key + "_index"] = index
                row[key + "_ps"] = shader
                row[key + "_ns"] = elapsed
    return result


def draw_summary(probes):
    for kind in DRAW_CLASSES:
        times = [d[kind + "_ns"] for d in probes.values() if kind + "_ns" in d]
        if times:
            yield (f"GPU {kind}, individual draws n={len(times)}, "
                   f"median={median(times)/1000:.2f} us, peak={max(times)/1000:.2f} us")


def stage_summary(marks):
    # Report actual adjacent boundaries. A mark is the first observed
    # occurrence of a pass. The interval may include intervening commands.
    groups = {}
    for data in marks.values():
        events = sorted(((ns, key) for key, ns in data.items() if key != "end"), key=lambda event: event[0])
        events = [(0, "begin"), *events, (data["end"], "end")]
        for (start, a), (stop, b) in zip(events, events[1:]):
            groups.setdefault((a, b), []).append(stop - start)
    for (a, b), values in sorted(groups.items()):
        yield (f"GPU {a} -> {b} n={len(values)} median={median(values)/1e6:.3f} ms "
               f"peak={max(values)/1e6:.3f} ms")


def export_csv(path, rows, samples, cuts, tails, stages=None, probes=None):
    # The GPU batch can trail the last present report. Missing timestamps
    # must not remove late frames from the comparison or become zero costs.
    with path.open("x", newline="") as out:
        columns = ("tail_source", "tail_ns", "tail_submit_ns", "tail_fence_ns", "tail_early")
        phase_columns = [f"gpu_{key}_offset_ns" for key in (*PHASES, "end")] if stages else []
        draw_columns = [f"{k}_{name}" for k in DRAW_CLASSES
                        for name in ("draws", "index", "ps", "ns")] if probes else []
        writer = csv.DictWriter(out, fieldnames=[*rows[0], "gpu_main_ns", "gpu_readback_mark_ns",
                                                 *columns, *phase_columns, *draw_columns])
        writer.writeheader()
        for row in rows:
            attempt = row["attempt"]
            writer.writerow(dict(row, gpu_main_ns=samples.get(attempt, ""),
                                 gpu_readback_mark_ns=cuts.get(attempt, ""),
                                 **dict(zip(columns, tails.get(attempt, ()))),
                                 **(probes or {}).get(attempt, {}),
                                 **{f"gpu_{k}_offset_ns": v for k, v in (stages or {}).get(attempt, {}).items()}))


def residency(path):
    """Group CPU time across whole sampling windows, never apportion it to a frame."""
    groups = {}
    rejected = {}
    def placement(mask, preferred, cpu3_ns=0):
        # Permission in the process descriptor is distinct from a thread's
        # allowed CPUs, and neither shows where the thread ran.
        flags = []
        if int(mask, 0) == 0:
            flags.append("thread mask unavailable")
        elif int(mask, 0) & 8:
            flags.append("thread allows CPU 3")
        if int(preferred) == 3:
            flags.append("prefers CPU 3")
        if cpu3_ns:
            flags.append(f"observed {cpu3_ns} ns on CPU 3")
        return " [check placement: " + ", ".join(flags) + "]" if flags else ""

    for line in path.read_text(errors="replace").splitlines():
        if "NG2 NX application_affinity " in line:
            body = line.partition("NG2 NX application_affinity ")[2].strip()
            data = fields(body)
            yield "application " + body + placement(data["main_mask"], data["preferred"])
        if "NG2 NX cpu_residency " not in line:
            continue
        body = line.partition("NG2 NX cpu_residency ")[2].strip()
        if body.endswith((" invalid_sample", " unavailable")):
            rejected[body] = rejected.get(body, 0) + 1
            continue
        data = fields(body)
        ns = list(map(int, data["core_ns"].split(",")))
        total = int(data["total_ns"])
        if (len(ns) != 4 or min(ns) < 0 or total <= 0 or not sum(ns) or
                abs(sum(ns) - total) > total // 100 + 100_000):
            raise ValueError("inconsistent per-core CPU time")
        key = (data["role"], data["mask"], data["preferred"])
        sums = groups.setdefault(key, [0] * 5)
        for i, value in enumerate(ns):
            sums[i] += value
        sums[4] += 1
    for (role, mask, preferred), (*ns, n) in sorted(groups.items()):
        shares = "/".join(f"{v/sum(ns):.1%}" for v in ns)
        yield (f"whole log {role} mask={mask} preferred={preferred} CPU 0/1/2/3 {shares}, "
               f"{sum(ns) / 1e6:.2f} ms across {n} complete windows"
               + placement(mask, preferred, ns[3]))
    for reason, n in sorted(rejected.items()):
        yield f"CPU residency {reason} count={n}"


def report(capture, expected, csv_path=None, mission=9):
    source = capture.meta["source"]
    build = capture.meta["build"]
    if expected and build != expected:
        raise ValueError(f"expected build {expected}, found {build}")
    rows = gameplay(capture, mission)
    n = len(rows)
    fps, elapsed, p95, late = measure(rows)
    print(f"Mission {mission:02} / {source} / {build} / {n} intervals over {elapsed / NS:.6f} s")
    print(f"mean {elapsed / n / 1e6:.3f} ms, p95 {p95 / 1e6:.3f} ms, "
          f"over {NS // TARGET:,} ns {late}/{n}, peak {max(r['gap_ns'] for r in rows) / 1e6:.3f} ms")
    print(f"whole log repeats={capture.repeats} failures={capture.failures}")
    decisions = Counter(r.get("tu3_scene", 0) for r in rows)
    print(f"TU3 adaptive scene decision, normal {decisions[1]}, restored {decisions[2]}, "
          f"reused {decisions[3]}, unobserved {decisions[0]}")
    for line in residency(capture.path):
        print(line)
    print(describe_minimum(rows, "gap_ns"))
    for line in swap_summary(capture.path, rows, mission):
        print(line)
    samples, groups, cuts, tails = telemetry(capture.path, rows)
    stages = stage_marks(capture.path, rows, samples, cuts)
    probes = draw_probes(capture.path, rows, samples)
    for line in draw_summary(probes):
        print(line)
    if stages:
        print(f"GPU stage offsets on {len(stages)}/{n} intervals")
        for line in stage_summary(stages):
            print(line)
    for line in workload(rows, samples):
        print(line)
    for line in budget_pressure(rows):
        print(line)
    for line in transitions(rows, samples, tails):
        print(line)
    if csv_path:
        export_csv(csv_path, rows, samples, cuts, tails, stages, probes)
    if tails:
        peak = max(tails, key=lambda i: tails[i][1])
        source_attempt, total, submit, fence, early = tails[peak]
        print(f"{len(tails)} readback waits after handoff, peak {total / 1e6:.3f} ms at attempt "
              f"{peak} waiting on {source_attempt or 'unknown'}, submit {submit / 1e6:.3f} ms, "
              f"fence {fence / 1e6:.3f} ms, early={early}")
        print(f"GPU source timings available for {sum(t[0] in samples for t in tails.values())} "
              f"of {len(tails)} readback waits")
    if cuts:
        tail = sum(samples[i] - ns for i, ns in cuts.items())
        print(f"GPU time after readback marker {tail / len(cuts) / 1e6:.3f} ms mean "
              f"on {len(cuts)}/{n} attempts (overlap opportunity)")
    if samples:
        print(f"GPU main list {sum(samples.values()) / len(samples) / 1e6:.3f} ms "
              f"on {len(samples)}/{n} matched attempts")
    if groups:
        totals = {k: sum(g.get(k, 0) for g in groups) for k in groups[0]}
        frames = totals["frames"]
        print(f"within {frames} whole-batch frames, early releases={totals['releases']}, "
              f"batched={totals['batched']}, ordered={totals['ordered']}, "
              f"uniform reuse VS={totals.get('reuse_vs', 0)} PS={totals.get('reuse_ps', 0)}")
        print(f"mean slot wait {totals['slot_ns'] / frames / 1e6:.3f} ms, "
              f"mean readback wait {totals['read_ns'] / frames / 1e6:.3f} ms")
        if totals.get("game_draws"):
            hits, draws = totals["binding_reuses"], totals["game_draws"]
            print(f"consecutive viewport, scissor and descriptor reuse {hits:,}/{draws:,} ({hits/draws:.1%})")
        if totals.get("shared_uploads"):
            hits, uploads = totals["shared_compact"], totals["shared_uploads"]
            reuse = totals.get("shared_reuse", 0)
            requests = uploads + reuse
            print(f"cross-shader uniform reuse VS={totals['uniform_subset_vs']:,} PS={totals['uniform_subset_ps']:,}")
            print(f"compact shared writes {hits:,}/{uploads:,} ({hits/uploads:.1%}), "
                  f"shared reuse {reuse:,}/{requests:,}, "
                  f"equivalent Switch bytes saved {hits * (1760 - 176) + reuse * 1760:,}/{requests * 1760:,} "
                  f"(host also writes 640 descriptor bytes per compact draw)")
        if "packed_colors" in totals:
            print(f"color constants in fresh vertex ranges {totals['packed_colors']:,}, "
                  f"{totals['packed_colors'] * 3584:,} fewer upload bytes reserved (16 bytes still written per color)")
        if totals.get("sampler_queries"):
            hits, requests = totals["sampler_shared"], totals["sampler_queries"]
            print(f"cross-texture sampler hits {hits:,}/{requests:,} ({hits / requests:.1%})")
        if totals.get("layout_queries"):
            hits, requests = totals["layout_hits"], totals["layout_queries"]
            print(f"cached texture byte ranges {hits:,}/{requests:,} ({hits / requests:.1%})")
        if totals.get("material_draws"):
            print(f"guarded pixel programs {totals['material_hits']:,}/{totals['material_draws']:,} paired draws, "
                  "fragment invocation count unavailable")
        if totals.get("lighting_inputs"):
            used, inputs = totals["lighting_used"], totals["lighting_inputs"]
            print(f"precompiled lighting {totals['lighting_hits']:,}/{totals['lighting_draws']:,} paired draws, "
                  f"{used:,}/{inputs:,} input entries ({used/inputs:.1%} of paired inputs)")
            if "lighting_three" in totals:
                print(f"first three lights active in {totals['lighting_three']:,} specialized draws, "
                      f"{totals['lighting_three_inputs']:,} inputs, fourth light dynamic")
        if totals.get("fetches"):
            print(f"texture hits {totals['fetch_hits']}/{totals['fetches']} "
                  f"({totals['fetch_hits'] / totals['fetches']:.1%}), "
                  f"sampler reuse {totals['sampler_hits']}")
        if totals.get("readback_copies"):
            print(f"batched readbacks {totals['readback_copies']} copies in "
                  f"{totals['readback_groups']} groups, early completions "
                  f"{totals.get('readback_early', 0)}/{totals.get('readback_cuts', 0)} eligible waits")
        if totals.get("index_probe_bytes"):
            reused = totals["index_reused_bytes"]
            print(f"static index reuse {reused:,}/{totals['index_probe_bytes']:,} bytes "
                  f"({reused / totals['index_probe_bytes']:.1%}), "
                  f"added {totals['index_added_bytes']:,} bytes")
        if totals.get("instance_indices"):
            print(f"instance indices eligible {totals['instance_eligible']}/{totals['instance_indices']}, "
                  f"used by specialized variants {totals['instance_used']}")
            if totals.get("hardware_instances"):
                saved = 2 * (totals["instance_used"] - totals["instance_templates"])
                print(f"{totals['hardware_instances']} hardware instances, "
                      f"{totals['instance_templates']} template indices, "
                      f"{saved:,} fewer index upload bytes")
        if totals.get("matrix_bound_bytes"):
            bound, used = totals["matrix_bound_bytes"], totals["matrix_copy_bytes"]
            print(f"instance matrix uploads {used:,} bytes of {bound:,} bound "
                  f"({1 - used / bound:.1%} smaller than the bound ranges)")
        if totals.get("mesh_draws"):
            print(f"native mesh uploads {totals['mesh_copy_bytes']:,} bytes for "
                  f"{totals['mesh_draws']:,} draws, {totals['mesh_copy_bytes'] / frames:,.0f} bytes/frame")
        if totals.get("tested_instances"):
            tested, hidden = totals["tested_instances"], totals["hidden_instances"]
            print(f"outside one common clip plane {hidden:,}/{tested:,} instances "
                  f"({hidden / tested:.1%}), {totals['hidden_indices']:,} index entries "
                  f"including restarts (no GPU time estimate)")
        if totals.get("indirect_draws"):
            print(f"ordered compaction in {totals['indirect_draws']:,} indirect draws, "
                  f"{totals['compacted_instances']:,} fewer GPU instances and "
                  f"{totals['compacted_indices']:,} fewer template index entries")
    if source != "switch":
        print("Docker functional test only. No Switch performance verdict.")
        return False
    complete = decisions[1] + decisions[2] == n and not capture.repeats and not capture.failures
    reached = complete and meets_target(source, [r["gap_ns"] for r in rows])
    if not complete:
        print("Full scene delivery could not be verified for all intervals.")
    print(f"Switch average {fps:.5f} FPS, minimum target >={TARGET} FPS, "
          f"{'PASS' if reached else 'BELOW TARGET'}")
    return reached


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--mission", type=int, choices=(1, 9), default=9)
    parser.add_argument("--build", help="require the matching NRO calibration ID")
    parser.add_argument("--csv", type=Path, help="export all matching intervals and available GPU timings")
    parser.add_argument("--check", action="store_true", help=f"require every measured Switch interval to meet {TARGET} FPS")
    parser.add_argument("--baseline", action="append", type=Path, help="matching Docker baseline log, repeatable")
    parser.add_argument("--candidate", action="append", type=Path, help="new Docker comparison log, repeatable")
    args = parser.parse_args()
    if args.mission != 9 and (args.baseline or args.candidate):
        parser.error("Docker CPU projection is calibrated only for Mission 09")
    if bool(args.baseline) != bool(args.candidate):
        parser.error("supply both --baseline and --candidate")
    try:
        capture = read_capture(args.log)
        passed = report(capture, args.build, None if args.baseline else args.csv, args.mission)
        if args.baseline:
            baselines, candidates = load_runs(args.baseline), load_runs(args.candidate)
            projection(capture, combined(baselines), combined(candidates), args.csv)
            for line in sensitivity(capture, baselines, candidates):
                print(line)
    except (KeyError, ValueError, OSError) as exc:
        parser.error(str(exc))
    sys.exit(int(args.check and not passed))
