"""Compare Linux thread CPU time in the same parts of TU3's unskipped opening."""

import csv
from pathlib import Path
import re
import time

THREAD_BUDGET_NS = 1_000_000_000 // 30


def check_captions(text):
    """Check both caption runs by event transitions, independent of renderer speed."""
    caption = None
    spans = []
    for fields in re.findall(r'NG2 NX opening tick=([^\n]+)', text):
        row = dict(re.findall(r'(\w+)=([\w-]+)', 'tick=' + fields))
        tick = int(row['tick'])
        if row.get('only80') == 'true' and row['interval'] == '2':
            if (row['menu'], row['other_menu'], row['pause_depth'], row['interpolation']) != (
                    'true', 'false', '0', 'true'):
                raise RuntimeError(f'caption blocked interpolation on opening tick {tick}')
            if caption is None:
                caption = tick
        elif caption is not None:
            if row['interval'] != '2' or row['interpolation'] != 'true':
                raise RuntimeError(f'caption ended with an unexpected mode on opening tick {tick}')
            spans.append((caption, tick - 1))
            caption = None
        if len(spans) == 2 and row['interval'] == '1' and row['interpolation'] == 'false':
            return spans
    raise RuntimeError('missing two complete opening captions or return to the 60 Hz script')


def report(samples):
    # One row per FPS report. Interpolate the few frames straddling a boundary.
    def at(frame, column):
        for a, b in zip(samples, samples[1:]):
            if a[0] <= frame <= b[0]:
                return a[column] + (b[column] - a[column]) * (frame - a[0]) / (b[0] - a[0])
        raise ValueError(f"missing CPU samples around opening frame {frame}")

    lines = ["Linux CPU ms/frame, unskipped opening only (no Switch FPS measurement)",
             "frames       producer   worker    total"]
    for start, end in [(15, 150), (15, 520), (520, 1000), (550, 620),
                       (1000, 1400), (15, 1400), (1400, 1530)]:
        p, w = [(at(end, col) - at(start, col)) / (end - start) / 1e6 for col in (1, 2)]
        lines.append(f"{start:4d}-{end:<4d} {p:10.2f} {w:8.2f} {p + w:8.2f}")
    return "\n".join(lines) + "\n"


def trace_report(out):
    lines = []
    for thread in ("producer", "worker"):
        path = out / f"{thread}.csv"
        if not path.exists():
            continue
        # The game is still running. Read only complete, flushed records.
        with path.open() as f:
            rows = [list(map(int, r)) for r in csv.reader(line for line in f if line.endswith("\n"))
                    if int(r[0]) <= 1500]
        if [r[0] for r in rows] != list(range(1, 1501)):
            raise RuntimeError(f"incomplete or repeated opening trace in {path}")
        peak = max(rows, key=lambda r: r[1])
        expensive = [r[0] for r in rows if r[1] > THREAD_BUDGET_NS]
        lines.append(f"{thread} CPU peak 1-1500 = {peak[1] / 1e6:.2f} ms at frame {peak[0]}")
        lines.append(f"{thread} CPU above 1/30 s = {len(expensive)}/{len(rows)}"
                     + (f", first frames {expensive[:8]}" if expensive else ""))
        if thread == "worker":
            lines.append(f"foreground textures 1-1500 = {sum(r[2] for r in rows)}, "
                         f"{sum(r[3] for r in rows) / 2**20:.2f} MiB")
    loading = out / "loading.csv"
    if loading.exists():
        with loading.open() as f:
            batches = [list(map(int, r)) for r in csv.reader(line for line in f if line.endswith("\n"))]
        if batches:
            peak = max(batches, key=lambda r: r[4])
            lines.append(f"preparation CPU peak so far = {peak[4] / 1e6:.2f} ms "
                         f"at present {peak[0]}, above 1/30 s = "
                         f"{sum(r[4] > THREAD_BUDGET_NS for r in batches)}/{len(batches)} batches")
    return "".join(line + "\n" for line in lines)


def measure_opening(out, log, start, shot):
    text = log()

    def thread(marker):
        match = re.search(r"\[t(\d+)\] " + marker, text)
        if not match:
            raise RuntimeError(f"no thread found for {marker}")
        return match[1]

    task = Path("/proc") / thread("NG2 NX: loaded show_fps=") / "task"
    producer = task / thread(r"d3d: \d+ swaps")
    worker = task / thread(r"video: \d+ frames, ms: draw ")
    if producer == worker or (worker / "comm").read_text().strip() != "Draw Worker":
        raise RuntimeError("the producer and draw worker must be separate threads")

    def runtime(path):
        return int((path / "schedstat").read_text().split()[0])

    count = 0
    samples = [(0, runtime(producer), runtime(worker))]
    targets = [80, 165, 300, 565, 610, 790, 960, 1220, 1390, 1490]
    window = re.compile(r"NG2 NX FPS scene=cutscene .*?frames=(\d+) .*?failures=(\d+) ")
    deadline = time.monotonic() + 90
    with (out / "cost.csv").open("w", newline="", buffering=1) as f:
        writer = csv.writer(f)
        writer.writerow(["frames", "guest_ns", "worker_ns"])
        writer.writerow(samples[0])
        while count < 1536:
            if time.monotonic() > deadline:
                raise TimeoutError(f"no new opening frames after {count}")
            match = window.search(log(), start)
            if not match:
                time.sleep(0.08)
                continue
            if int(match[2]) or not int(match[1]):
                raise RuntimeError(f"invalid frame window at {count}")
            count += int(match[1])
            start = match.end()
            samples.append((count, runtime(producer), runtime(worker)))
            writer.writerow(samples[-1])
            deadline = time.monotonic() + 90
            if targets and count >= targets[0]:
                shot(f"frame-{targets.pop(0):04d}")
    (out / "opening-result").write_text(report(samples) + trace_report(out))
