"""Join the opening's script, render, swap, GPU and present records by ID."""
import argparse
from bisect import bisect_right
from collections import Counter
import csv
from pathlib import Path
from statistics import mean

from calibrate import fields, read_capture, segment
from mission09 import telemetry


PICTURE = ("attempt tick pass_index alpha_ppm render_begin_ns pass_begin_ns "
           "prepared_ns request_ns predicted_ns frame_wait_ns guest_fence_ns").split()
KICK = "tick logic_begin_ns kick_ns handoff_wait_ns vblank_wait_ns".split()
DECISION = ("attempt decision residual_ns horizon_error_ns left_ns decision_elapsed_ns "
            "front_ns backend_ns step_ns queued margin_ns tolerance_ns in_flight").split()
REPLAY = ("attempt replay_records empty_waits last_wait_prefix replay_span_ns empty_ns tail_ns "
          "vertex_checked_bytes index_probe_bytes index_reused_bytes texture_check_bytes assist_bytes").split()
COSTS = "bounds strips lighting uv instances textures".split()
REASONS = "continue prepare queue horizon deadline quit".split()


def ready_spans(row):
    """Only the first signal after this kick and inside this wait can split it.

    A signal collected between swaps may belong to the previous update. Retain
    raw times even when we cannot associate the signal with this first pass.
    """
    signal = row.get("first_ready_ns")
    if row["slot"] or not signal or not row.get("kick_ns"):
        return {}
    kick, begin = row["kick_ns"], row["render_begin_ns"]
    if max(kick, begin - row["frame_wait_ns"]) <= signal <= begin:
        return {"kick_to_ready_ns": signal - kick, "ready_to_render_ns": begin - signal}
    return {}


def table(text, columns, target, ids):
    for item in text.strip().split(","):
        values = list(map(int, item.split("/")))
        index = values[0]
        if ids is not None and index not in ids:
            continue
        if index in target or len(values) != len(columns):
            raise ValueError(f"duplicate or incomplete {columns[1]} record {index}")
        target[index] = dict(zip(columns, values))


def replay_batch(data, target, ids):
    # Each attempt carries its own ID. Validate the full batch even when
    # only part of it belongs to the requested camera interval.
    batch = {}
    table(data, REPLAY, batch, None)
    if len(batch) != 32 or list(batch) != list(range(min(batch), min(batch) + 32)):
        raise ValueError("noncontiguous replay batch")
    for attempt, sample in batch.items():
        elapsed, idle, tail = (sample[k] for k in ("replay_span_ns", "empty_ns", "tail_ns"))
        if (min(sample.values()) < 0 or idle + tail > elapsed or
                sample["last_wait_prefix"] > sample["replay_records"] or
                (not sample["empty_waits"] and (sample["last_wait_prefix"] or idle or tail != elapsed)) or
                sample["index_reused_bytes"] > sample["index_probe_bytes"] or
                sample["assist_bytes"] > sample["texture_check_bytes"]):
            raise ValueError(f"inconsistent replay sample {attempt}")
        if attempt in ids:
            if attempt in target:
                raise ValueError(f"duplicate replay sample {attempt}")
            target[attempt] = sample


def replay_cpu_batch(data, target, ids):
    batch = {}
    table(data, "attempt replay_cpu_ns replay_tail_cpu_ns replay_probe_ns".split(), batch, None)
    if len(batch) != 32 or list(batch) != list(range(min(batch), min(batch) + 32)):
        raise ValueError("noncontiguous replay CPU batch")
    for attempt, sample in batch.items():
        cpu, tail, probe = (sample[k] for k in ("replay_cpu_ns", "replay_tail_cpu_ns", "replay_probe_ns"))
        if (cpu, tail, probe) != (-1, -1, -1) and (not 0 <= tail <= cpu or probe < 0):
            raise ValueError(f"inconsistent replay CPU sample {attempt}")
        if attempt in ids:
            if attempt in target:
                raise ValueError(f"duplicate replay CPU sample {attempt}")
            target[attempt] = sample


def join_replay_cpu(replay, samples):
    for attempt, sample in samples.items():
        if attempt not in replay:
            raise ValueError(f"missing replay span {attempt}")
        if sample["replay_cpu_ns"] < 0:
            continue  # Counter failure is not a zero-cost frame.
        r = replay[attempt]
        active = r["replay_span_ns"] - r["empty_ns"]
        tail = r["tail_ns"]
        other = active - sample["replay_cpu_ns"]
        tail_other = tail - sample["replay_tail_cpu_ns"]
        if (not 0 <= tail_other <= other or sample["replay_probe_ns"] > active or
                (not r["empty_waits"] and other != tail_other)):
            raise ValueError(f"replay CPU outside span {attempt}")
        # Includes blocking, preemption and clock skew. These overlap GPU
        # execution and are not additional time to add to a present interval.
        r.update(sample, replay_non_cpu_ns=other, replay_tail_non_cpu_ns=tail_other)


def stream_batch(data, target, ids):
    columns = ("attempt", "stream_eligible_bytes", "stream_assist_bytes")
    if data.partition(",")[0].count("/") == 3:
        columns += ("stream_queued_bytes",)
    batch = {}
    table(data, columns, batch, None)
    if len(batch) != 32 or list(batch) != list(range(min(batch), min(batch) + 32)):
        raise ValueError("noncontiguous primary stream batch")
    for index, s in batch.items():
        if (not 0 <= s["stream_assist_bytes"] <= s["stream_eligible_bytes"] or
                not 0 <= s.get("stream_queued_bytes", 0) <= (3 << 20)):
            raise ValueError(f"inconsistent primary stream counters at {index}")
        if index in ids:
            if index in target:
                raise ValueError(f"duplicate primary stream record {index}")
            target[index] = s


def asset_batch(data, target, ids):
    batch = {}
    columns = ("attempt", "resident_vertex_bytes", "resident_texture_bytes")
    if data.partition(",")[0].count("/") == 3:
        columns += ("resident_index_bytes",)
    table(data, columns, batch, None)
    if len(batch) != 32 or list(batch) != list(range(min(batch), min(batch) + 32)):
        raise ValueError("noncontiguous asset batch")
    for index, sample in batch.items():
        if min(sample.values()) < 0 or index in target:
            raise ValueError(f"invalid asset counters at {index}")
        if index in ids:
            target[index] = sample


def replay_summary(rows):
    """Keep the number of unobserved samples visible in either cadence."""
    for slot in (0, 1):
        group = [r for r in rows if r["slot"] == slot]
        active = [r for r in group if r.get("replay_span_ns", 0) > 0]
        if not active:
            continue
        def avg(key):
            return mean(r[key] for r in active)
        yield dict(slot=slot, observed=len(active), total=len(group),
                   span_ms=avg("replay_span_ns") / 1e6, idle_ms=avg("empty_ns") / 1e6,
                   tail_ms=avg("tail_ns") / 1e6, waits=sum(r["empty_waits"] > 0 for r in active),
                   vertex_mb=avg("vertex_checked_bytes") / 1e6,
                   indices_mb=avg("index_probe_bytes") / 1e6, reused_mb=avg("index_reused_bytes") / 1e6,
                   texture_mb=avg("texture_check_bytes") / 1e6, assist_mb=avg("assist_bytes") / 1e6)


def print_replay(rows):
    for r in replay_summary(rows):
        print(("  replay slot {slot}, {observed}/{total} observed, mean span {span_ms:.3f} ms, "
               "empty-queue waits in {waits}, mean empty {idle_ms:.3f} ms, "
               "tail {tail_ms:.3f} ms").format(**r))
        print(("  mean checked MB per picture, primary vertices {vertex_mb:.3f}, "
               "indices {indices_mb:.3f} including reused {reused_mb:.3f}, "
               "textures {texture_mb:.3f} including assisted {assist_mb:.3f}").format(**r))


def timeline(path, rows):
    ids = {r["attempt"] for r in rows}
    pictures, kicks, decisions, costs, waits, batches = {}, {}, {}, {}, {}, {}
    ready, replay, streams, assets = {}, {}, {}, {}
    replay_cpu = {}
    with path.open(errors="replace") as log:
        for line in log:
            _, marker, payload = line.partition("NG2 NX ")
            if not marker:
                continue
            kind, _, data = payload.partition(" ")
            if kind == "picture":
                table(fields(data)["attempt_ns"], PICTURE, pictures, ids)
            elif kind == "kick":
                table(fields(data)["tick_ns"], KICK, kicks, None)
            elif kind == "cadence":
                table(fields(data)["attempt_ns"], DECISION, decisions, ids)
            elif kind == "replay":
                replay_batch(fields(data)["attempt_ns_bytes"], replay, ids)
            elif kind == "replay_cpu":
                replay_cpu_batch(fields(data)["attempt_ns"], replay_cpu, ids)
            elif kind == "assets":
                asset_batch(fields(data)["attempt_bytes"], assets, ids)
            elif kind == "stream_assist":
                stream_batch(fields(data)["attempt_bytes"], streams, ids)
            elif kind == "ready":
                b = fields(data)
                first, last = int(b["first"]), int(b["last"])
                stamps = list(map(int, b["first_ns"].split(",")))
                if last - first + 1 != len(stamps) or len(stamps) != 32:
                    raise ValueError(f"noncontiguous ready batch {first}")
                for attempt, ns in enumerate(stamps, first):
                    if attempt in ready or ns < 0:
                        raise ValueError(f"invalid ready sample {attempt}")
                    ready[attempt] = ns
            elif kind == "producer":
                b = fields(data)
                first, last = int(b["first"]), int(b["last"])
                if first > max(ids) or last < min(ids):
                    continue
                events = [list(map(int, e.split("/"))) for e in b["ns_pending_early"].split(",")]
                if last - first + 1 != len(events) or len(events) != 32:
                    raise ValueError(f"noncontiguous producer batch {first}")
                for attempt, (ns, pending, early) in enumerate(events, first):
                    if attempt in waits or min(ns, pending) < 0 or early not in (0, 1):
                        raise ValueError(f"invalid producer sample {attempt}")
                    waits[attempt] = dict(resume_delay_ns=ns, pending_records=pending, early=early)
                batches[first] = sum(e[0] for e in events), max(e[0] for e in events), sum(e[2] for e in events)
            elif kind == "handoff":
                b = fields(data)
                first = int(b["first"])
                if first in batches and batches.pop(first) != tuple(
                        int(b[k]) for k in ("total_ns", "peak_ns", "early")):
                    raise ValueError(f"handoff totals disagree at {first}")
            elif kind == "draw_cost":
                b = fields(data)
                index = int(b["attempt"])
                if index not in ids:
                    continue
                parts = b["ns_calls"].split(",")
                if index in costs or len(parts) != len(COSTS):
                    raise ValueError(f"invalid draw cost sample {index}")
                costs[index] = {}
                for name, item in zip(COSTS, parts):
                    ns, calls = map(int, item.split("/"))
                    if min(ns, calls) < 0:
                        raise ValueError(f"negative draw cost {index}")
                    costs[index].update({name + "_cost_ns": ns, name + "_calls": calls})
    if batches:
        raise ValueError("missing handoff totals")
    join_replay_cpu(replay, replay_cpu)
    for index, sample in replay.items():
        if index in assets:
            sample.update(assets[index])
        if index in streams:
            s = streams[index]
            if not 0 <= s["stream_assist_bytes"] <= s["stream_eligible_bytes"] <= sample["vertex_checked_bytes"]:
                raise ValueError(f"inconsistent primary stream assist at {index}")
            sample.update(s)
        costs.setdefault(index, {}).update(sample)
    return pictures, kicks, decisions, costs, waits, ready


def towers(capture):
    opening = [r for r in capture.frames if segment(r) == "opening"]
    if not opening:
        raise ValueError("opening missing")
    start = opening[0]["tick"] - 1
    rows = [dict(r, update=r["tick"]-start) for r in opening if 1294 <= r["tick"]-start <= 1429]
    counts = Counter(r["tick"] for r in rows)
    if len(counts) != 136 or max(counts.values()) > 2 or any(
            b["attempt"] != a["attempt"] + 1 for a, b in zip(rows, rows[1:])):
        raise ValueError("incomplete or discontinuous tower shot")
    pictures, kicks, decisions, costs, waits, ready = timeline(capture.path, rows)
    gpu_gaps, clocks = {}, {}
    gpu, _, _, _ = telemetry(capture.path, opening, between=gpu_gaps, milestones=clocks)
    # CaptureSwap reads the live logic counter. It can already be on the
    # next tick. Pair the render thread with the preceding handoff in the
    # same clock domain and retain that association for the second pass.
    ordered = sorted(kicks.values(), key=lambda k: k["kick_ns"])
    times = [k["kick_ns"] for k in ordered]
    index = Counter()
    kick = None
    previous = 0
    for r in rows:
        a, t = r["attempt"], r["tick"]
        slot = index[t]
        index[t] += 1
        if not slot:
            kick = None
        r.update(slot=slot, gpu_ns=gpu.get(a), between_ns=gpu_gaps.get(a))
        if a in pictures:
            p = pictures[a]
            if (p["tick"] != t or p["pass_index"] != slot or
                    not 0 <= p["alpha_ppm"] <= 1000000 or
                    not 0 < p["render_begin_ns"] <= p["prepared_ns"] <= p["request_ns"] or
                    (p["pass_begin_ns"] and not p["render_begin_ns"] <= p["pass_begin_ns"] <= p["prepared_ns"])):
                raise ValueError(f"picture disagrees with presentation {a}")
            r.update(p)
            r["setup_ns"] = p["prepared_ns"] - p["render_begin_ns"]
            r["record_ns"] = p["request_ns"] - p["prepared_ns"]
            if a in ready:
                r["first_ready_ns"] = ready[a]
            if not slot:
                i = bisect_right(times, p["render_begin_ns"]) - 1
                if i >= 0 and times[i] > previous:
                    kick = ordered[i]
                previous = p["render_begin_ns"]
            if kick:
                r.update(kick_tick=kick["tick"], **{k: kick[k] for k in KICK[1:]})
                if not slot:
                    r["kick_to_render_ns"] = p["render_begin_ns"] - kick["kick_ns"]
                    r.update(ready_spans(r))
        if a in clocks:
            request, replay, begin, end, submit, gpu_start = clocks[a]
            if request != r.get("request_ns", request):
                raise ValueError(f"CPU clocks disagree at {a}")
            r.update(request_ns=request, replay_offset_ns=replay, finish_begin_offset_ns=begin,
                     finish_end_offset_ns=end, submit_offset_ns=submit, gpu_start_ns=gpu_start)
        if a in decisions:
            d = decisions[a]
            code = d["decision"]
            if slot or not 0 <= code < len(REASONS) or (code == 0) != (counts[t] == 2):
                raise ValueError(f"decision disagrees with number of passes at {a}")
            r.update(d, reason=REASONS[code])
        for source, key in ((costs, a), (waits, a)):
            r.update(source.get(key, {}))
        # age_us is truncated to microseconds. CPU/GPU intervals run in
        # parallel. Never sum these observations to manufacture a frame.
        r["before_request_ns"] = r["gap_ns"] - 1000 * r["age_us"]
        if r.get("replay_span_ns") and "replay_offset_ns" in r:
            # Negative values place the event before the request. The
            # unbroken tail includes any preemption after the last wait.
            r["first_batch_offset_ns"] = r["replay_offset_ns"] - r["replay_span_ns"]
            if r["empty_waits"]:
                r["last_wake_offset_ns"] = r["replay_offset_ns"] - r["tail_ns"]
    return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--csv", type=Path)
    args = parser.parse_args()
    cap = read_capture(args.log, recover_tail=True)
    rows = towers(cap)
    print(cap.meta["source"], cap.meta["build"], "updates=136", f"pictures={len(rows)}",
          f"mean_ms={mean(r['gap_ns'] for r in rows) / 1e6:.3f}",
          f"max_ms={max(r['gap_ns'] for r in rows) / 1e6:.3f}")
    print("coverage", {k: sum(k in r for r in rows) for k in
                       ("render_begin_ns", "kick_ns", "first_ready_ns", "ready_to_render_ns",
                        "resume_delay_ns", "reason", "bounds_cost_ns", "replay_span_ns")})
    print("first-pass decisions", dict(Counter(r.get("reason", "missing") for r in rows if not r["slot"])))
    print_replay(rows)
    if args.csv:
        with args.csv.open("w", newline="") as out:
            writer = csv.DictWriter(out, fieldnames=list(dict.fromkeys(k for r in rows for k in r)))
            writer.writeheader()
            writer.writerows(rows)


if __name__ == "__main__":
    main()
