"""Drive New Game or Mission Mode with the synthetic controller in Xvfb."""
import math
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from fps import validate_intervals

out = Path(sys.argv[1])
game = int(sys.argv[2])
skip = os.environ.get("NG2_SKIP_CUTSCENES") == "1"
check_late = os.environ.get("NG2_NX_CHECK_LATE") == "1"
guards = os.environ.get("NG2_KEEP_MM_PROTECT") == "1"
logfile = out / "ng2.log"
screens = set()
player = r"player stage=(\d+) hp=(\d+)/(\d+) pos=([-\d.]+),([-\d.]+),([-\d.]+) pad=([0-9A-F]+)"
hit = r"player hit target=([0-9A-F]+) segments=(\d+)->(\d+)"
live = "hud=true menu=false cutscene=false"


def log():
    os.kill(game, 0)
    text = logfile.read_text(errors="replace") if logfile.exists() else ""
    if "video: draw worker:" in text:
        raise RuntimeError("draw worker could not allocate or stage a draw")
    for line in re.findall(r"^.*\[(?:error|critical)\].*$", text, re.M):
        # The guest probes for a mounted image before it opens the extracted disc.
        if not line.endswith(r"ResolvePath(\Device) failed - device not found"):
            raise RuntimeError(line)
    return text


def check_intervals(text):
    """Exercise the same counter invariants without treating Lavapipe as Switch."""
    last = count = 0
    reports = re.findall(r"NG2 NX FPS scene=\w+ ([^\n]+)\n", text)
    for index, report in enumerate(reports, 1):
        row = {k: float(v) for k, v in (pair.split("=") for pair in report.split())}
        if not validate_intervals(row, index, last) or row["failures"]:
            raise RuntimeError(f"invalid presentation counters at report {index}")
        if row["peak_acquire_ns"] < 0 or row["peak_present_ns"] < 0:
            raise RuntimeError(f"negative present wait at report {index}")
        count += int(row["intervals"])
        last = int(row["end_frame"])
    if not count or count + 1 != last:
        raise RuntimeError(f"counted {count} intervals over {last} presented frames")
    return f"Verified {count} consecutive present intervals in {len(reports)} Linux reports\n"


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


def check_late_uploads(start):
    # TU3 rotates a 384 KiB ring. A 276 KiB stream appears first, then
    # another 372 KiB stream overlaps it as the camera enters the shop.
    seen = [0, 0]
    position = start
    deadline = time.monotonic() + 700
    pattern = re.compile(r"NG2 NX FPS scene=cutscene .*?frames=(\d+) .*?late_alias_bytes=(\d+) ")
    while time.monotonic() < deadline:
        text = log()
        for window in pattern.finditer(text, position):
            position = window.end()
            count, size = map(int, window.groups())
            if count and size == count * 276 * 1024:
                if not seen[0]:
                    shot("ring-first")
                seen[0] += count
            if count and size == count * (276 + 372) * 1024:
                if not seen[0]:
                    raise RuntimeError("missed the first read-only render stream")
                seen[1] += count
                if seen[1] >= 110:
                    shot("ring-shop")
                    return f"Verified late uploads at 276 and 648 KiB/frame for {seen[0]} and {seen[1]} frames\n"
        if live in text[start:]:
            break
        time.sleep(0.4)
    raise RuntimeError(f"missing late uploads in the opening, matched frames {seen}")


def press(button, ms=340):
    start = len(log())
    with (out / "pad").open("a") as pad:
        pad.write(f"{button}:{ms}\n")
    return wait(fr'pad: t=\d+ ms "{re.escape(button)}:{ms}"', start, 12).end()


def face(button, guest, ms=340):
    # Input names on the left are Switch labels. Check the first new TU3
    # edge so a pair cannot pass by emitting a stray single button first.
    start = press(button, ms)
    edge = wait(r"NG2 NX: guest face=([0-9A-F]+)", start, 8)
    if int(edge[1], 16) != guest:
        raise RuntimeError(f"Switch {button} produced {edge[1]}, expected {guest:02X}")
    return start


def attack(name):
    start = len(log())
    for _ in range(25):
        for button, mask in (("y", 0x40), ("y", 0x40), ("x", 0x80)):
            edge = face(button, mask, 390)
            # Slow software frames can span the entire gap between two
            # presses of Y. Require a neutral player sample after the hold.
            time.sleep(0.45)
            wait(r"player stage=\d+ .*? pad=00000000", max(edge, len(log())), 10)
        match = re.compile(hit).search(log(), start)
        if match and int(match[2]) > int(match[3]):
            shot(name)
            return match.group()
    raise RuntimeError(f"no player damage to an enemy during {name}")


def inspect_controls():
    # Exercise both menu actions on a weapon. Keep these extra menu frames
    # out of uninterrupted calibration runs.
    wait("hud=true menu=true", press("start", 410))
    frames(75)
    shot("inventory")
    for button, mask, page in (("y", 0x40, "details"), ("x", 0x80, "techniques")):
        face(button, mask)
        frames(48)
        shot(page)
        face("b", 0x20)
        frames(40)
    wait(live, face("b", 0x20))
    wait("hud=true menu=true", press("back", 410))
    frames(42)
    face("a", 0x10)
    frames(58)
    shot("manual")
    press("down")
    frames(40)
    shot("manual-camera")
    face("b", 0x20)
    frames(38)
    wait(live, face("b", 0x20))
    frames(6)


def mission():
    number = int(os.environ.get("NG2_NX_MISSION", "1"))
    expected = {1: 62, 9: 61}[number]
    if not mission_installed:
        raise RuntimeError("Mission Mode package missing from disc/dlc or failed to install")
    for i in (1, 2):
        wait(f"NG2 NX: title draw, cursor {i}", press("down"))
        time.sleep(0.7)
    shot("missions-row")
    wait("hud=false menu=true", press("a"))
    frames(150)
    shot("mission")
    if number == 9:
        # Four columns. Select 09 via the actual DLC table, not a stage override.
        for _ in range(2):
            press("down", 140)
            time.sleep(0.8)
        frames(36)
        shot("mission-selected")
    press("a")
    frames(180)
    press("right")
    time.sleep(0.9)
    press("down")
    time.sleep(1.3)
    shot("mission-costume")
    start = len(log())
    for _ in range(6):
        press("a")
        time.sleep(2)
        if f"scenario {expected} entry FFFF" in log()[start:]:
            break
    scenario = wait(f"NG2 NX: scenario {expected} entry FFFF", start)
    wait("hud=false menu=true", scenario.end())
    frames(300)
    for _ in range(10):
        if live in log()[scenario.end():]:
            break
        press("a")
        time.sleep(3)
    ready = wait(live, scenario.end())
    spawn = wait(player, ready.end())
    # The first d3d report after spawn can include the entire preceding
    # black transition. Wait for 40 intervals actually reported as gameplay
    # before taking the arena screenshot. Keep every report for validation.
    deadline = time.monotonic() + 90
    while True:
        intervals = re.findall(r"NG2 NX FPS scene=gameplay [^\n]*?\bintervals=(\d+)\b",
                               log()[spawn.end():])
        if sum(map(int, intervals)) >= 40:
            break
        if time.monotonic() > deadline:
            raise TimeoutError("fewer than 40 gameplay intervals after spawn")
        time.sleep(0.2)
    shot("mission-fight")
    if number == 9:
        if spawn[1] != "83":
            raise RuntimeError(f"unexpected Mission 09 arena: {spawn.group()}")

        def current_pos():
            p = re.findall(player, log()[ready.end():])[-1]
            return int(p[1]), float(p[3]), float(p[5])

        def hold(key, ms):
            press(key, ms)
            time.sleep(ms / 1000 + 0.12)

        # Reach the middle of the arena via the controller. The length of a
        # dodge in wall time varies with the speed of the software renderer.
        for i in range(15):
            hp, x, z = current_pos()
            print("route", i, hp, x, z, flush=True)
            if x < -172:
                break
            if i in (5, 10):
                shot(f"dash-{i}")
            key = "lup" if i > 3 else "lup+lright"
            hold(key + "+lt", 1300)
            hold(key + "+b", 1550)
            hold(key, 1800)
        shot("approach")
        print("approach", current_pos(), flush=True)
        hits = 0
        for rep in range(8):
            # A fixed attack string can keep swinging away from the last
            # enemy or get interrupted in the corner. Use only normal pad
            # input to guard and approach again after two empty strings.
            if rep >= 2 and not hits:
                hold("lt", 1550)
                hold("y+b", 650)  # Wind Run toward a nearby target
                hold("y", 500)
                hold("x", 650)
                if rep % 2:
                    hold("x+a", 700)
                frames(12)
            if rep % 2:
                hold("rright@75", 1850)
            for button in ("lup+y", "y", "x", "lup+b", "lup+x", "y", "x", "y", "x"):
                hold(button, 420)
                time.sleep(0.12)
            frames(36)
            shot(f"attack-{rep}")
            combat = log()[ready.end():]
            hits = sum(int(a) > int(b) for _, a, b in re.findall(hit, combat))
            print("combat", current_pos(), hits, flush=True)
            if hits >= 5 and rep >= 6:
                break
            if current_pos()[1] > -168:
                hold("lup", 3300)
        if not hits:
            raise RuntimeError("no damage in arena")
        frames(90)
        shot("mission-finish")
        print(f"Mission 09 stage 83, {hits} damaging hits", flush=True)
    wait(r"NG2 NX FPS scene=gameplay .*?sampled_resolves=[1-9]", ready.end())
    text = log()
    if "scenario jump" in text:
        raise RuntimeError("unexpected stage override")
    comparisons = ""
    if (number == 9 and os.environ.get("NG2_NX_VERIFY_STATIC") == "1"
            and os.environ.get("NG2_NX_NATIVE", "1") != "0"):
        from native_checks import check_native
        comparisons = check_native(text, full_scan=os.environ.get("NG2_FULL_RECORD_SCAN") == "1",
                                   mission09=True)
    (out / "mission-result").write_text(
        f"PASS TU3 Mission {number:02} via title menu, scenario {expected}, {len(screens)} distinct screenshots\n"
        + check_intervals(text) + comparisons)


wait(r"XEX patch applied successfully: .*new version: 0\.0\.3\.4")
wait("NG2 NX: first present, 1280x720")
if (os.environ.get("NG2_DRAW_WORKER") or "1") == "1":
    wait(r"video: draw worker on \(mirror")
wait("high_fps: frame rate mode -> 60 FPS")
wait("video: color target 960x540")
wait("video: depth target 960x540")
wait("NG2 NX: title draw, cursor 0", limit=100)
time.sleep(7)
shot("title")
wait("NG2 NX: title menu built", press("start"))
time.sleep(3)
shot("new-game")
row = int(wait(r"NG2 NX: Recomp Settings row (\d+)")[1])
wait(f"NG2 NX: title draw, cursor {row}", press("up"))
time.sleep(0.8)
shot("recomp")
wait("NG2 NX: title settings opened", face("a", 0x10))
time.sleep(0.8)
shot("fps-off")
face("x", 0x80)
face("y", 0x40)
wait("NG2 NX: show_fps=true", press("a"))
time.sleep(1.2)
shot("fps-on")
wait("NG2 NX: settings closed", face("b", 0x20))
time.sleep(0.7)
wait("NG2 NX: title draw, cursor 0", press("down"))
time.sleep(0.8)
mission_installed = any((out / "userdata" / "0000000000000000" / "544307D5" / "00000002").glob("*/spa.bin"))
if os.environ.get("NG2_NX_TEST") == "mission":
    mission()
    sys.exit(0)
press("a")
time.sleep(4)
shot("difficulty")
selection = press("a")
if mission_installed:
    # Mission Mode adds a costume picker after the difficulty selection.
    frames(240)
    shot("costume")
    press("a")
scenario = wait("NG2 NX: scenario 9 entry FFFF", selection)
wait("hud=false menu=true", scenario.end())
frames(405)
shot("chapter")
for _ in range(12):
    press("a")
    time.sleep(3)
    if "cutscene=true event=0003" in log()[scenario.end():]:
        break
opening = wait("cutscene=true event=0003", scenario.end())
opening_only = os.environ.get("NG2_NX_TEST") == "opening"
if opening_only or os.environ.get("NG2_NX_MEASURE_OPENING") == "1":
    if skip or check_late or os.environ.get("NG2_NX_VERIFY_STATIC") == "1":
        raise RuntimeError("opening CPU measurement requires uninterrupted playback without extra checks")
    from opening_cpu import measure_opening
    measure_opening(out, log, opening.end(), shot)
    with (out / "opening-result").open("a") as result:
        result.write(check_intervals(log()))
    if opening_only:
        sys.exit(0)
elif os.environ.get("NG2_NX_CHECK_CAPTIONS") == "1":
    from opening_cpu import check_captions
    # Synthetic skip input is held until both credits and the transition
    # out of the 30 Hz segment have actually run.
    for i in range(10):
        frames(165)
        shot(f"check-scene-{i}")
    wait(r"NG2 NX opening tick=.*interval=1 interpolation=false",
         wait(r"NG2 NX opening tick=.*interval=2 ", opening.end()).end(), 480)
    print("Verified opening caption ticks", check_captions(log()[opening.end():]), flush=True)
    frames(8)
    shot("opening")
else:
    frames(165)
    shot("opening")
late_result = check_late_uploads(opening.end()) if check_late else ""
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
wait("NG2 NX: pause settings opened", face("x", 0x80, 450))
frames(6)
shot("pause-settings")
wait("NG2 NX: show_fps=false", press("a", 450))
time.sleep(0.55)
frames(6)
shot("pause-off")
wait("NG2 NX: show_fps=true", press("a", 450))
frames(6)
wait("NG2 NX: settings closed", press("b", 450))
time.sleep(0.55)
frames(6)
resumed = wait(live, press("b", 410))
wait(player, resumed.end())
shot("resume")
second = attack("combat-after-menu")
frames(48)
shot("continued")
for button, mask in (("b", 0x10), ("a", 0x20), ("y+b", 0x50), ("x+a", 0xA0)):
    face(button, mask, 450)
    time.sleep(0.9)
if os.environ.get("NG2_NX_VERIFY_PAD") == "1":
    inspect_controls()
text = log()
alias_checks = sum(int(n) for n in re.findall(
    r"NG2 NX FPS scene=cutscene .*?resolve_aliases=(\d+)", text))
ring_reuses = sum(int(n) for n in re.findall(r"NG2 NX FPS scene=gameplay .*?ring_reuses=(\d+)", text))
if not alias_checks:
    raise RuntimeError("opening did not exercise read-only resolve hashing")
if not guards and not ring_reuses:
    raise RuntimeError("missing TU3 render ring reuse in gameplay")
reuse_result = ""
if os.environ.get("NG2_NX_VERIFY_STATIC") == "1":
    queued = re.findall(r"NG2 NX verified queued draws count=(\d+)", text)
    if not queued or "queued draw has stale shared constants" in text:
        raise RuntimeError("missing or failed queued draw checks")
    reuse_result += f"At least {queued[-1]} queued draw constant blocks checked\n"
    primary = re.findall(r"NG2 NX verified primary streams count=(\d+)", text)
    if not primary or "NG2 NX stale primary stream" in text:
        raise RuntimeError("missing or failed primary vertex stream checks")
    reuse_result += f"At least {primary[-1]} repeated primary vertex streams checked\n"
    prepared = re.search(r"NG2 NX textures made=(\d+) used=(\d+).*?peak_ready_bytes=(\d+) "
                         r"shadow=(\d+) shadow_resolves=(\d+)", text)
    if not prepared or not 0 < int(prepared[2]) <= int(prepared[1]) or int(prepared[3]) > 52 * 2**20:
        raise RuntimeError("unused or over-budget chapter texture queue")
    if (not skip or check_late) and (prepared[4] != "1" or prepared[5] != "2"):
        raise RuntimeError("opening missed the cleared shadow or its two resolve destinations")
    reuse_result += (f"Used {prepared[2]} of {prepared[1]} prepared textures, "
                     f"peak {prepared[3]} bytes, cleared shadow {prepared[4]}, "
                     f"shadow resolves {prepared[5]}\n")
    for kind in ("geometry", "texture"):
        counts = re.findall(rf"NG2 NX verified {kind} reuse count=(\d+)", text)
        if not counts or "NG2 NX stale " in text:
            raise RuntimeError(f"missing or failed {kind} reuse checks")
        reuse_result += f"At least {counts[-1]} {kind} reuse checks passed\n"
    if os.environ.get("NG2_NX_NATIVE", "1") != "0":
        for address in ("837F11C8", "837F1918"):
            calls = re.findall(rf"NG2 NX verified visibility {address} calls=(\d+)", text)
            if not calls or "NG2 NX visibility mismatch" in text:
                raise RuntimeError(f"missing or failed visibility checks for {address}")
            reuse_result += f"Compared visibility outputs through {max(map(int, calls))} calls to {address}\n"
        from native_checks import check_native
        reuse_result += check_native(text, full_scan=os.environ.get("NG2_FULL_RECORD_SCAN") == "1")
if (out / "userdata/switch.toml").read_text().strip() != "show_fps = true":
    raise RuntimeError("FPS setting was not saved")
sample_checks = 0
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
    counts = [tuple(map(int, pair)) for pair in re.findall(
        r"sampled_resolves=(\d+) sampled_alias_bytes=(\d+)", "\n".join(windows))]
    if not any(n and size == n * 24576 for n, size in counts):
        raise RuntimeError(f"missing 24 KiB per sampled resolve in {scene}")
    sample_checks += sum(n for n, _ in counts)
for mask in ("00000040", "00000080"):
    if "pad=" + mask not in text[ready.end():]:
        raise RuntimeError(f"missing guest button {mask}")
if r"ResolvePath(\Device)" in text:
    if text.count(r"ResolvePath(\Device)") != 1 or r"FAILED: path='\Device\Image'" not in text[:scenario.start()]:
        raise RuntimeError("unexpected device lookup failure")
if "scenario jump" in text or "story test:" in text:
    raise RuntimeError("unexpected stage or actor override")
summary = (f"PASS TU3 New Game / chapter 1, skip_cutscenes={skip}\n"
           f"{check_intervals(text)}"
           f"{alias_checks} small and {sample_checks} sampled resolve hashes checked, "
           f"{ring_reuses} gameplay ring transitions saved\n"
           f"{late_result}"
           f"{reuse_result}"
           f"Stick movement {move:.3f} on stage {origin[1]}\n"
           "Verified Switch A/B/X/Y in menus and play, Y+B Wind Run and X+A Ninpo edges\n"
           f"Before menu: {first}\nAfter menu: {second}\n"
           f"{len(screens)} distinct 1280x720 screenshots, 48+ swaps after the recorded post-menu hit\n")
(out / "chapter-result").write_text(summary)
