"""Drive New Game with the synthetic controller in run-smoke.sh's Xvfb."""
import math
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import time

out = Path(sys.argv[1])
game = int(sys.argv[2])
skip = os.environ.get("NG2_SKIP_CUTSCENES") == "1"
logfile = out / "ng2.log"
screens = set()
player = r"player stage=(\d+) hp=(\d+)/(\d+) pos=([-\d.]+),([-\d.]+),([-\d.]+) pad=([0-9A-F]+)"
hit = r"player hit target=([0-9A-F]+) segments=(\d+)->(\d+)"
live = "hud=true menu=false cutscene=false"


def log():
    os.kill(game, 0)
    text = logfile.read_text(errors="replace") if logfile.exists() else ""
    for line in re.findall(r"^.*\[(?:error|critical)\].*$", text, re.M):
        # The guest probes for a mounted image before it opens the extracted disc.
        if not line.endswith(r"ResolvePath(\Device) failed - device not found"):
            raise RuntimeError(line)
    return text


def wait(pattern, start=0, limit=60):
    deadline = time.monotonic() + limit
    while time.monotonic() < deadline:
        found = re.compile(pattern).search(log(), start)
        if found:
            return found
        time.sleep(0.15)
    raise TimeoutError(pattern)


def frames(count):
    start = len(log())
    deadline = time.monotonic() + 90
    while time.monotonic() < deadline:
        swaps = [int(n) for n in re.findall(r"d3d: (\d+) swaps, [1-9]\d* draws", log()[start:])]
        if sum(swaps) >= count:
            return
        time.sleep(0.2)
    raise TimeoutError(f"fewer than {count} rendered frames")


def shot(name):
    path = out / (name + ".png")
    subprocess.run(["scrot", "-z", path], check=True)
    png = path.read_bytes()
    if len(png) < 12000 or png[:8] != b"\x89PNG\r\n\x1a\n" or struct.unpack_from(">II", png, 16) != (1280, 720):
        raise RuntimeError(f"missing or blank frame at {name}")
    if png in screens:
        raise RuntimeError(f"duplicate screen at {name}")
    screens.add(png)
    print(name, flush=True)


def press(button, ms=340):
    start = len(log())
    with (out / "pad").open("a") as pad:
        pad.write(f"{button}:{ms}\n")
    return wait(fr'pad: t=\d+ ms "{button}:{ms}"', start, 12).end()


def attack(name):
    start = len(log())
    for _ in range(25):
        for button in ("x", "x", "y"):
            press(button, 390)
            time.sleep(0.55)
        match = re.compile(hit).search(log(), start)
        if match and int(match[2]) > int(match[3]):
            shot(name)
            return match.group()
    raise RuntimeError(f"no player damage to an enemy during {name}")


wait(r"XEX patch applied successfully: .*new version: 0\.0\.3\.4")
wait("NG2 NX: first present, 1280x720")
wait("high_fps: frame rate mode -> 60 FPS")
wait("video: color target 960x540")
wait("video: depth target 960x540")
wait("NG2 NX: title draw, cursor 0", limit=100)
time.sleep(7)
shot("title")
wait("NG2 NX: title menu built", press("start"))
time.sleep(3)
shot("new-game")
press("a")
time.sleep(4)
shot("difficulty")
scenario = wait("NG2 NX: scenario 9 entry FFFF", press("a"))
wait("hud=false menu=true", scenario.end())
frames(405)
shot("chapter")
for _ in range(12):
    press("a")
    time.sleep(3)
    if "cutscene=true event=0003" in log()[scenario.end():]:
        break
opening = wait("cutscene=true event=0003", scenario.end())
frames(165)
shot("opening")
if skip:
    press("a", 600)
    # The guest may still be fading in when the first press arrives.
    for _ in range(8):
        time.sleep(6)
        if "menu=true cutscene=true" in log()[opening.end():] or "cutscene=false" in log()[opening.end():]:
            break
        press("a", 600)
else:
    # Capture the uninterrupted opening, including any black fades.
    for i in range(1, 61):
        deadline = time.monotonic() + 60
        while live not in log()[opening.end():] and time.monotonic() < deadline:
            time.sleep(2)
        if live in log()[opening.end():]:
            break
        subprocess.run(["scrot", "-z", out / f"scene-{i:02}.png"], check=True)
ready = wait(live, opening.end(), limit=140)
wait(player, ready.end())
frames(48)
shot("fight")
origin = list(re.finditer(player, log()[ready.end():]))[-1]
start = press("lup", 1800)
time.sleep(2.2)
progress = list(re.finditer(player, log()[start:]))
move = max((math.hypot(float(p[4]) - float(origin[4]), float(p[6]) - float(origin[6]))
            for p in progress if p[1] == origin[1] and p[2] == origin[2]), default=0)
if move < 0.15:
    raise RuntimeError(f"no level movement with unchanged HP during stick input ({move:.3f})")
shot("move")
first = attack("combat")
frames(12)
wait("hud=true menu=true cutscene=false", press("back", 410))
frames(32)
shot("options")
resumed = wait(live, press("b", 410))
wait(player, resumed.end())
shot("resume")
second = attack("combat-after-menu")
frames(48)
shot("continued")
text = log()
for scene in ("cutscene", "gameplay"):
    windows = re.findall(rf"NG2 NX FPS scene={scene} (.*)", text)
    if not windows:
        raise RuntimeError(f"missing {scene} frame timing")
    for window in windows:
        metrics = {k: float(v) for k, v in (pair.split("=") for pair in window.split())}
        expected = 1000 * metrics["frames"] / metrics["window_ms"]
        if not math.isclose(expected, metrics["fps"], abs_tol=0.01) or metrics["failures"]:
            raise RuntimeError(f"invalid frame report: {window}")
    if not any(re.search(r"logic_hz=[1-9]", w) for w in windows):
        raise RuntimeError(f"logic frame counter stalled during {scene}")
for mask in ("00000040", "00000080"):
    if "pad=" + mask not in text[ready.end():]:
        raise RuntimeError(f"missing guest button {mask}")
if r"ResolvePath(\Device)" in text:
    if text.count(r"ResolvePath(\Device)") != 1 or r"FAILED: path='\Device\Image'" not in text[:scenario.start()]:
        raise RuntimeError("unexpected device lookup failure")
if "scenario jump" in text or "story test:" in text:
    raise RuntimeError("unexpected stage or actor override")
summary = (f"PASS TU3 New Game / chapter 1, skip_cutscenes={skip}\n"
           f"Stick movement {move:.3f} on stage {origin[1]}, X and Y seen by guest\n"
           f"Before menu: {first}\nAfter menu: {second}\n"
           f"{len(screens)} distinct 1280x720 screenshots, 48+ swaps after the recorded post-menu hit\n")
(out / "chapter-result").write_text(summary)
