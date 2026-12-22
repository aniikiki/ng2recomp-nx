"""Summarize NG2 NX frame timing by scene from one or more local logs."""
import argparse
from collections import defaultdict
from pathlib import Path


def summarize(files):
    scenes = defaultdict(list)
    for path in files:
        with path.open(errors="replace") as log:
            for lineno, line in enumerate(log, 1):
                _, marker, fields = line.partition("NG2 NX FPS scene=")
                if not marker:
                    continue
                try:
                    scene, *values = fields.split()
                    row = {k: float(v) for k, v in (item.split("=") for item in values)}
                    if row["window_ms"] <= 0 or abs(row["fps"] - 1000 * row["frames"] / row["window_ms"]) > 0.01:
                        raise ValueError("inconsistent FPS")
                    scenes[scene].append(row)
                except (ValueError, KeyError) as error:
                    raise ValueError(f"{path}:{lineno}: invalid frame report") from error
    if not scenes:
        raise ValueError("no NG2 NX FPS records found")
    for scene, rows in sorted(scenes.items()):
        def total(key):
            return sum(row[key] for row in rows)

        seconds = total("window_ms") / 1000
        fps = total("frames") / seconds
        logic = sum(row["logic_hz"] * row["window_ms"] for row in rows) / 1000 / seconds
        print(f"{scene:9s} {seconds:6.1f}s  fps={fps:.2f}  min_window_fps={min(r['fps'] for r in rows):.2f}  "
              f"logic_hz={logic:.2f}  max_ms={max(r['max_ms'] for r in rows):.2f}  "
              f"ge25ms={total('ge25ms'):.0f}  ge50ms={total('ge50ms'):.0f}  "
              f"repeats={total('repeats'):.0f}  failures={total('failures'):.0f}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("logs", nargs="+", type=Path)
    try:
        summarize(parser.parse_args().logs)
    except (OSError, KeyError, ValueError) as exc:
        parser.error(str(exc))
