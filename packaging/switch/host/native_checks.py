"""Validate actual guest comparisons in a Linux ARM64 chapter test."""
from pathlib import Path
import platform
import re
import sys


def check_native(log, full_scan=False, mission09=False):
    if "NG2 NX native mismatch" in log:
        raise RuntimeError("native result differs from TU3")
    required = {"texture", "vertices", "indexed", "vs-copy", "pose", "alternate", "root",
                "register", "constants", "declaration", "uniform", "binding", "sampler", "resolve-batch",
                "draw-defaults"}
    if not full_scan:
        required.add("fetch")
    if mission09:
        if not full_scan:
            required.update(("register-blocks", "inline-blocks", "draw-state", "inline-state"))
            required.update(("resident-vertex", "resident-texture", "resident-index"))
            required.update(("strip-early-plain", "distort-greater"))
            required.update(("index-snapshot", "index-mirror", "declaration-snapshot", "declaration-mirror"))
        required.update(("skin-input", "geometry-material", "geometry-original", "strip-material",
                         "paired-instance", "paired-geometry", "full-geometry",
                         "directional-instance", "directional-geometry", "light-paired", "light-full",
                         "single-texture", "particle-greater",
                         "compact-fetch", "quad-index", "uniform-separate", "uniform-native"))
        required.update(("instance-strip", "instance-matrix", "instance-mask", "instance-rows",
                         "instance-mesh", "instance-indirect", "mesh-direct", "mesh-indirect",
                         "index-cache", "shared-ranges", "uniform-subset", "present-single",
                         "packed-color", "queued-color", "shared-sampler", "texture-layout",
                         "lighting", "lighting-three", "lighting-base", "shared-reuse", "material"))
    if platform.machine().lower() in ("aarch64", "arm64"):
        required.update(("bounds", "matrix", "blend", "accumulate", "readback"))
        if mission09:
            required.update(("group-reject", "group-mixed", "group-inside", "group-placement",
                             "dot_pair", "render-82324AD0", "render-82328D98",
                             "render-82327B88", "render-8231D720"))
    # The log is sampled at powers of two independently on each thread.
    counts = {}
    for name, count in re.findall(r"NG2 NX native verified ([\w-]+) count=(\d+)", log):
        counts[name] = max(counts.get(name, 0), int(count))
    missing = required.difference(counts)
    if missing:
        raise RuntimeError(f"unexercised native paths {sorted(missing)}")
    # At normal 60 Hz the guest may never arm its own vblank limiter.
    waits = {}
    for kind, count, ready in re.findall(r"NG2 NX frame wait kind=(\d+) parked=(\d+) ready=(\d+)", log):
        if int(ready) > int(count):
            raise RuntimeError("invalid frame wait counters")
        waits[kind] = max(waits.get(kind, 0), int(ready))
    if not waits.get("0") or not waits.get("1"):
        raise RuntimeError("missing main or render thread handoff")
    checks = ", ".join(f"{k}>={v}" for k, v in sorted(counts.items()))
    return (f"Native comparisons {checks}\n"
            f"Frame predicates became ready in wait, main>={waits['0']} render>={waits['1']}\n")


if __name__ == "__main__":
    print(check_native(Path(sys.argv[1]).read_text(errors="replace")), end="")
