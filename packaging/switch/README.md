# NG2 Switch diagnostic build

This target builds the TU3 guest code with devkitA64, the NG2 native D3D hooks and plume's deko3d backend. It targets a 960×540 scene, 1280×720 output and 60 Hz gameplay. It uses the guest XMedia player, the Switch SDK's audio and input drivers, the upstream DLC installer and the shared FPS overlay. Detailed frame logging is opt-in via `perf.flag`.

## Build

Use a recursive checkout with the full history of the ReXGlue submodule. Put the extracted World game, including the World TU3 patch next to the XEX, in the repository's ignored `game_files/` directory. Use Docker with Linux containers. From the project root run

```sh
bash packaging/switch/build.sh
```

The Docker build uses the Dockerfile alone as its context. The two local build containers mount the checkout at `/work`. The scripts run ReXGlue and XenosRecomp on the host architecture, lower the shader resource bindings for deko3d, compile DKSH with UAM, and link the AArch64 NRO. The default parallelism is four jobs. Set `JOBS` to change it.

Run `python3 packaging/switch/shaders.py` and `python3 packaging/switch/cache.py`
in the prepared devkitA64 container after changing the translation or shader
layout. NG2's game vertex programs already use positive Y at the top under
deko3d's upper-left origin. Only the Vulkan fullscreen triangle needs Y inversion.
The NRO includes precompiled pixel programs for both alpha-test settings.
Identical GLSL variants share one DKSH record.

For a code-only iteration in the prepared devkitA64 container run

```sh
bash packaging/switch/target.sh ng2-startup
python3 packaging/switch/fps_test.py
python3 packaging/switch/calibrate_test.py
python3 packaging/switch/wait_test.py
python3 packaging/switch/verify.py
```

The wait test compiles the prepared Switch SDK's condition and wait functions
on the container CPU. It lets one of four workers signal readiness twice
before the other three run. Each worker must receive exactly one permit.
It also checks timeouts, callbacks and multi-object polls. The regular
Linux chapter test uses the desktop SDK, which already queues waiters.

The Linux host build runs a separate snapshot test. It changes the guest
buffer immediately after its first copy and checks that the GPU upload
still matches the saved bytes. This catches compiler optimizations that
can turn one snapshot into two reads of a changing stream.

The linked ELF and NRO are in `out/nx/switch/`. Keep the ELF that matches a test package for symbolizing crashes. The full build runs `bash packaging/switch/stage.sh` on the host. Run that command again after a code-only build to update the staged NRO. The script copies the repository's `game_files/` into `out/nx/sd/switch/ng2-runtime/disc/` on first use and checks the XEX and TU3 patch on subsequent runs. Refresh the staged disc if the input dump changes.

The Switch version lives in [VERSION](VERSION). The NRO metadata, startup log
and Linux test executable use the same value. Homebrew Menu uses [ng2.jpg](ng2.jpg),
the Microsoft Store's 256×256 JPEG of the [square Xbox 360 cover](../../THIRD_PARTY.md#artwork-and-credits).
It includes the full left-hand Xbox 360 strip without cropping or padding.
`verify.py` checks that the NRO embeds this exact file.

For a release, take only
`out/nx/switch/ng2-startup.nro` from the build and provide the license notices.
Keep the staged SD tree, extracted game, title update, generated sources,
shader intermediates, debug files, saves, logs and screenshots local.

## Docker menu test

After the TU3 build, run `bash packaging/switch/smoke.sh` from the project root.
The optional first argument is the time limit in seconds (default 100).
The Linux ARM64 executable uses the NRO's entry hooks, title handlers, guest
XMedia path, 960×540 scene, button prompts and paged memory shadow. It uses
the Linux ReXGlue runtime, scripted input, silent audio and plume Vulkan with
Mesa Lavapipe in Xvfb. The NRO, libnx input and DKSH shaders only run on the
console. Software render speed does not predict console performance.

Each run writes to a new directory under `out/nx/smoke/`. A local `disc/` link
points to the staged disc so the test exercises the default runtime path.
The default driver
waits for the game's title and cursor logs, presses Start, selects Options,
presses A and B and verifies another cursor movement after returning. Check
`title.png`, `new-game.png`, `select-options.png`, `options.png`, `returned.png`
and `moved-up.png` alongside `ng2.log` and `pad`. The Options page should show
A for Confirm and B for Back. `game exit 124` records the test time limit.
Set `NG2_PAD_SCRIPT` to use a custom timed pad script in place of the default
sequence, or `NG2_SHOTS` to change the extra capture times in seconds.

The menu test checks that a normal launch emits no performance reports.
Use `NG2_NX_TEST=overlay bash packaging/switch/smoke.sh 120` to test Show FPS
without profiling, including adding the flag after launch. Set `NG2_NX_PERF=1`
for a profiled menu run. The chapter, opening and mission tests create the flag
in their isolated test directories because their drivers use the reports.

In an existing Linux build container with the smoke image dependencies, run
`bash packaging/switch/host.sh smoke` and
`bash packaging/switch/host/run-smoke.sh 100 out/nx/smoke/example`.
Use a new output path on each run so cached screenshots cannot pass a test.

## Docker Mission Mode test

With the player's four DLC packages staged under `disc/dlc/`, run
`bash packaging/switch/smoke.sh mission 480`. The test opens Recomp Settings,
enables Show FPS, selects Missions on the title, enters Mission 01 through
the costume screen and checks for scenario 62 and a live player. Inspect
`mission.png`, `mission-costume.png`, `mission-fight.png` and `mission-result`.

## Docker chapter 1 test

After building and staging, run `bash packaging/switch/smoke.sh chapter`. This
enables Show FPS on the title, starts a fresh game on Path of the Acolyte,
selects a costume if Mission Mode is installed, plays the opening, moves the
player and attacks at Muramasa's shop. It opens the in-game options with Back,
toggles Show FPS off and on via Y and A, returns with B twice, attacks again
and waits for at least 48 more swaps. The default time
limit is 3600 seconds. Software rendering can take substantially longer than
the cutscene's original duration. For a faster second pass, run
`NG2_SKIP_CUTSCENES=1 bash packaging/switch/smoke.sh chapter 600`. This uses
the game's skip option and an A press after capturing the opening.
The NRO keeps the default cutscene behavior.

An existing Linux build container can run the same test after `host.sh smoke`.

```sh
NG2_NX_TEST=chapter bash packaging/switch/host/run-smoke.sh 3600 out/nx/smoke/example-chapter
```

Check the command exit status, `chapter-result`, `result`, `pad`, `ng2.log` and
the PNGs. The test requires TU3, actual 960×540 color and depth targets,
60 FPS mode, 1280×720 output, scenario 9 with its original entry, the opening
event, movement without losing health, X and Y in the guest pad state, and a
decrease in an enemy's health segments both before and after opening the menu.
The first transient HUD at the chapter card is ignored. No chapter override,
teleport or invincibility is used. The guest can probe `\Device\Image` once
before the title when using an extracted disc. Any other error or critical
record fails the test.

The Switch and Linux smoke builds use the upstream draw worker at 60 Hz.
It records guest device changes on the game thread and replays them on a
second thread. The producer waits at Swap for the worker to finish the
current pass, including late vertex and bone uploads. Look for
`video: draw worker on` in the game log.
The worker queues a complete draw state and draw call together. The
render thread receives the mapped constants pointer, its GPU address and
the guest memory base. The frame fence protects the upload. On deko3d
consecutive barriers with no intervening GPU work use plume's merged wait
and retain every requested cache invalidation.
Set `NG2_DRAW_WORKER=0` in Docker for a direct comparison. Use
`NG2_PROFILE=1` to include CPU stage timings and texture traffic in that log.
Software Vulkan timing cannot establish Switch frame rates.

For shorter CPU comparisons run `bash packaging/switch/smoke.sh opening`.
It records at least 1,536 opening frames without skipping and leaves
`cost.csv`, `opening-result` and scene captures in a fresh test directory.
The producer and worker columns track scheduled CPU time via Linux
`/proc`. They overlap and exclude the separate graphics submission thread
and software rasterizer. Sampling follows the game's roughly one-second
reports, so frame boundaries are approximate. Run each build separately
with the same `LP_NUM_THREADS` setting. Use the full chapter test to check
the transition into gameplay.

For per-frame diagnosis inside the Linux build container, use a fresh output
directory. Keep this separate from the run with static data checks enabled.

```sh
out=/work/out/nx/smoke/trace-opening
NG2_NX_TRACE_DIR="$out" NG2_HITCHES=1 NG2_NX_TEST=opening LP_NUM_THREADS=4 \
    bash packaging/switch/host/run-smoke.sh 3600 "$out"
```

To continue this measurement through the first fight and pause menu,
use `NG2_NX_TEST=chapter NG2_NX_MEASURE_OPENING=1 NG2_PROFILE=1` in
place of `NG2_NX_TEST=opening`. Leave extra data comparisons and cutscene
skips disabled. The same run produces both `opening-result` and `chapter-result`.

- `worker.csv` and `producer.csv` use one-based opening frame numbers local
  to each thread. Column two measures thread CPU time in nanoseconds. The
  worker's remaining fields are foreground texture count, guest bytes, elapsed
  texture creation time, synchronous pipeline count and elapsed pipeline time.
  Times are in nanoseconds. The threads overlap and run ahead of presentation.
  With tracing enabled, `opening-result` also includes each thread's peak,
  counts of CPU samples above 1/30 second and foreground texture totals
  over frames 1 through 1,500. It lists preparation batches separately
  because some of them run while the chapter is still loading.
- `loading.csv` records the presentation count, batch and cumulative counts
  of prepared textures, guest bytes, CPU time and elapsed time in nanoseconds.
  `textures.csv` lists foreground misses by frame, six fetch words, content
  hash, base bytes and mip bytes. `stages.csv` lists the frame, shader count
  and elapsed nanoseconds by stage in the order used by the hitch log.
  Some stages are nested. The maximum CPU time and the maximum interval
  between actual presents measure different things.
- During the Chapter 1 load the renderer recognizes TU3 packs by the shape
  and relative page offsets of their first descriptors. It prioritizes the
  first shot before the night exterior and prepares up to twelve textures
  per loading swap, or three during the event. Initial graphics setup
  prepares a full-size cleared shadow map and the exterior's two 1024×1024
  resolve targets before the first present. These three allocations use
  12 MiB before allocator padding. The cleared map requires matching bytes,
  dimensions, format and swizzle at first use. Only a real resolve
  records a guest address and memory hash. The interior and later streamed
  packs start at least 560 presents after the first pack hit and use at most
  one job per swap. Packs for later shots use idle swaps after
  1,800 presents. Packs with identical first descriptors require a
  distinguishing fifth or tenth descriptor before scheduling. Outstanding
  prepared textures are limited to 1,024
  entries and 52 MiB of source data and reserved target pixels, including
  that shadow map. GPU allocator padding is additional. The byte and
  time limits are checked between jobs. A single GPU allocation or driver
  call can overrun this budget. The first draw checks the live content hash
  including all mips. An unknown pack, changed texture or unavailable page
  falls back to creation on demand. `NG2 NX textures` records use and misses.
- Both builds embed the upstream pipeline list and add two states recorded
  in Mission 01's first fight and when skipping the opening in the shop.
  Desktop color and depth formats are translated by name. The current list
  has 327 unique single-sample entries. `NG2 NX pipelines` records the number
  ready at startup and the preload time. Startup waits up to eight seconds.
  A missing pipeline is built synchronously so the first draw is retained.
  An idle worker saves new keys once per batch. A fresh run covered entirely
  by the embedded list needs no personal cache file.

The Switch and smoke builds compile the renderer and the most frequently
sampled TU3 guest functions at `-O3`. The selected files come from the code
generator's address map. PPC floating-point contraction stays disabled.
`visibility.py` generates two visibility tests from the local TU3 sources
using local register variables between calls. The original routines stay
available for sampled comparisons on Linux with `NG2_NX_VERIFY_STATIC=1`.
The check compares the guest register context and all 480 bytes of stack
used by the test and its helper after running both on the same input.

Large geometry buffers and mipmapped block-compressed textures that stay in
use for consecutive logic frames can enter the renderer's existing four-
and eight-frame check cycles earlier. A gap restarts the warm-up period.
A detected change or unlock disables early reuse for that cache entry.
Inline vertices, late bone matrices and UI updates keep their normal checks.
An unannounced in-place write can still be visible a few frames late.

The Switch shadow compares data in place across its backing pages. During
the opening, many materials bind the same primary vertex stream (slot 95).
For streams of at least 64 KiB a full same-frame comparison can qualify
the third and subsequent binds for reuse. Each reuse checks the write
stamps on all overlapping 4 KiB pages. Memory exports, dynamic streams
and previously rewritten buffers disable this shortcut. An unreported
guest write between binds can escape those stamps, so the Linux verification
run also compares every such bind against live guest memory.

Set `NG2_NX_VERIFY_STATIC=1` for a full Docker chapter run to compare the
extra reused ranges against guest memory. The render thread also checks
the complete 1,760-byte shared constant block against its hash at enqueue
time. The test stops on stale data and requires the queued draw, geometry,
texture and preloading checks to run. Leave this unset when
measuring CPU time. `NG2_NX_AUDIO_STATS=1` logs the number of 256-sample
blocks consumed and empty ticks in each 938-tick interval of the silent
test driver. This checks queue timing without testing speaker output.
For TU3's normal two-worker mask the Switch build uses one XAudio2 mixing
worker. Set `NG2_AUDIO_ONE_THREAD=0` in Docker to compare the original pair.

The test compares resolve hashes from a second mapping against the original
physical view on each hit. It checks both small 128×128 targets and the
24 KiB spread across each large surface. Horizon uses SDK shadow memory
only for fully read-only, contiguous samples. Missing aliases fall back to
the physical view. A mismatch or zero hits in the opening fails the test.
For a sample contained within a 4 KiB page, one backing lookup suffices.
During texture preparation on Switch the SDK checks uniform permissions
on up to 64 pages per call. Copies stop at permission boundaries and use
separate page lookups if two backing blocks are nonadjacent. An inaccessible
page cancels that speculative texture.

By default the native renderer keeps five transient TU3 render buffers
writable between passes. The first protection request for each buffer runs
normally. Only known call sites with a matching size, address and writable
range qualify for reuse. Set `NG2_KEEP_MM_PROTECT=1` in Docker to test the
original transitions. The late-upload regression below selects that mode.

To cover both render ring transitions before skipping to the first fight, run

```sh
NG2_NX_CHECK_LATE=1 NG2_SKIP_CUTSCENES=1 bash packaging/switch/smoke.sh chapter 1100
```

The driver waits for a 276 KiB stream and then at least 110 frames with
both the 276 and 372 KiB streams. It saves `ring-first.png` and `ring-shop.png`.
The Linux build compares each read-only alias against the physical view and
the completed uploads against the renderer's CPU copy. On Switch the render
thread reads each piece into the cached CPU copy, then fills the upload
buffer from there. The CPU never reads back from GPU upload memory on Switch.

In the devkitA64 container, pass the same test directory to the NRO checks.

```sh
python3 packaging/switch/verify.py out/nx/smoke/example-chapter
```

This checks each recorded shader pair and alpha-test selection against the
embedded DKSH. A pixel-stage value of 1 is the guest renderer's null stage.
Keep Linux and Switch pipeline files separate. Their plume format numbers can
differ. GPU execution, controller mapping, audio output and sustained 60 FPS
still require hardware validation.

## Console test

Copy `out/nx/sd/switch/ng2-runtime/` to `/switch/ng2-runtime/` on the SD card.
Keep the extracted disc contents together beside the NRO in this layout.

```text
SD/
└── switch/
    └── ng2-runtime/
        ├── ng2-startup.nro
        └── disc/
            ├── default.xex
            ├── default.xexp
            ├── dlc/
            ├── NinjaVI.wmv
            └── …
```

Use title takeover to launch `ng2-startup.nro` with full application memory.
The game resolves `disc/` relative to the NRO. Logs and user data go under
`ng2-runtime/logs/` and `ng2-runtime/userdata/`. Face buttons match by letter.
Plus maps to Start, Minus opens in-game options, and ZL blocks.
Set the test clocks externally.

The title's Recomp Settings entry replaces Marketplace. In-game, use Minus
then Y. A toggles Show FPS and B returns. The counter averages successful
game presents over half a second. Only this preference is saved in
`userdata/switch.toml`. This setting is independent of `perf.flag`.

Optional STFS packages in `disc/dlc/` are installed on startup. Nested
directories work too. Look for `DLC: installed` on first use, Missions on the
title and the costume prompt after choosing a difficulty. Keep `userdata/`
on updates to avoid installing unchanged packages again.

For a diagnostic run, enable logging as described below. Check the title,
New Game, chapter card, opening, movement, X/Y attacks and
return from in-game options with B. Preserve `logs/`, including `logs/rex/`
if present. Look for scenario 9, the end of event 0003, player samples and
`player hit` records. Record the test clocks and frame rates during combat.
The target clocks are CPU 1785 MHz, GPU 921 MHz and memory 1600 MHz.

## Reading frame timing

Create an empty file named `/switch/ng2-runtime/perf.flag` beside
`ng2-startup.nro` before launch. Check the exact filename, including any
hidden .txt extension. Remove the file and restart the game to stop recording.
The game checks for a regular file once at startup. Normal launches keep the
basic log and errors, skip detailed timing and disable the SDK profile report.
The scheduler and the on-screen counter still track real presents.

With the flag, look for `NG2 NX perf.flag enabled` in the newest game log,
by default `/switch/ng2-runtime/logs/ng2_001.log` or a higher sequence number.
Keep the default file logging and info level. Profiling adds CPU and logging
work. No extra GPU fences are inserted. The SDK also writes
`logs/rex/rex_profile.log` after warm-up. An old report may remain on disk
after a normal launch.

On a local copy of the log, run `python3 packaging/switch/fps.py ng2_001.log`.
It reports the scene average, the slowest reporting window and the rate
corresponding to the longest individual interval. Keep the game at 60 Hz.

Use `python3 packaging/switch/fps.py --details ng2_001.log` to cross-check
the individual intervals and print the worst frame in each scene. Each
completed reporting window has a common `seq` number.

- `NG2 NX FPS` summarizes the window. `NG2 NX intervals` lists the exact
  nanoseconds in submission order, starting with the frame numbered `first`.
  Failed presents and repeats never reset the clock. A window with no
  intervals has no interval or peak line. Exiting mid-window can leave the
  last partial second unreported.
- `NG2 NX peak` describes the frame ending the longest interval. It includes
  the scene, event and logic tick at present, draw count, texture preparation,
  pipeline and shader creation, resolve work, queue delay, submit, pacing,
  acquire, present and fence waits. Durations ending in `_ns` are elapsed
  host times. Work can overlap across frames and threads. Draw includes sync,
  texture and pipeline work. Wait includes submit and fence waits. Adding
  these times together would double count work. They do not measure GPU
  execution time directly.
- On Switch, `NG2 NX waits` reports accumulated guest waits for the handoff,
  frame, vblank and fence over the window. Match `NG2 NX deko totals` by
  sequence number to inspect backend activity.

## Reusing one Switch capture

For a reference recording, place the empty `perf.flag` next to the NRO,
use the target clocks above, start New Game on Path of the Acolyte and let
the Chapter 1 opening play without skipping. In the first fight, land hits
and play for about 30 more seconds. Exit normally. Preserve the entire
`ng2_*.log` for that launch including its header. This is the only file
needed by the estimator. Remove the flag for normal play.

The header includes `NG2 NX calibration format=2 source=switch`, a shared
source fingerprint and a read-only clock snapshot at startup. Zero indicates
an unavailable clock reading. This is not a measurement of sustained clocks.
The fingerprint covers the port's source inputs and selected build scripts.
Keep the exact NRO, matching Docker binary, runtime library and build settings
together. The fingerprint alone cannot identify changes to the compiler,
the local SDK or runtime settings.

The game joins `NG2 NX samples` to the interval batch using `seq` and
`first`. The `NG2 NX columns` line declares the ordered fields. A slash
separates frames. The producer captures the scenario, phase, event, latest
button edges, logic tick and swap attempt before handing work to the draw
worker. Phase values 0 through 3 mean other, menu, cutscene and gameplay.
The worker fingerprints primitive types, indexed flags and vertex counts
in draw order. The command thread adds queue, submit, acquire, pacing,
present and backend counters. The `dk_*` fields are deltas between real
presents. Docker has no deko3d counters and records zero in these fields.
The `*_us` fields are elapsed microseconds or stage totals, while the four
CPU lanes are nanoseconds of thread CPU time between consecutive boundaries
on the same thread. The logic sample is the latest completed tick when the
swap was captured. A value of -1 marks an unavailable CPU delta.

On the development machine, inspect the capture, export per-frame data or
try a hypothetical 20% reduction in worker CPU time.

```sh
python3 packaging/switch/calibrate.py ng2_001.log --csv measured.csv
python3 packaging/switch/calibrate.py ng2_001.log --scale worker=0.8
```

For each reference build, run the full Docker chapter test once with the
same settings. Preserve the original log before trying changes. Use fresh
output paths. For subsequent CPU changes repeat the Docker test and compare
its new log against the same device recording.

```sh
python3 packaging/switch/calibrate.py out/nx/smoke/REFERENCE/ng2.log --save-baseline
python3 packaging/switch/calibrate.py ng2_001.log --candidate out/nx/smoke/NEW/ng2.log --csv estimate.csv
```

Baselines are stored locally in `out/nx/calibration/<build>/chapter.log`.
An explicit `--baseline PATH` selects a different Docker log with the same
source fingerprint. `--host-test` permits software-only checks of the tool.
For an interrupted capture, `--recover-tail` can omit one incomplete final
batch. Missing interior samples, mixed sessions and mismatched baseline
builds fail validation. The script refuses to overwrite a baseline or CSV.

### Interpreting estimates

- For the opening, `aligned` requires matching ordered draw signatures within
  four frames of the event position. When signatures differ, `nearby` requires
  the same event position, draw counts within 2% and vertex counts within
  0.5%. Both require matching button edges and preserve order. The tool
  takes the median of paired CPU ratios separately for each match type in
  each 120-frame block. It leaves unsampled sections unchanged.
- Outside the opening, repeated work can match by identical draw signature.
  The looser `band` match groups draw and vertex counts by quarter octaves
  within each scenario, phase and event. Every method requires at least
  12 samples on each side. The tool reports each method's coverage. Frame
  position and draw counts cannot establish identical combat AI, cache
  state, shader cost or visual output.
- The model scales the observed logic, producer and worker CPU times and
  compares the busiest lane before and after. It protects the larger of
  render-thread CPU, fence time and the combined acquire, present and pacing
  waits. Only the remaining portion of the interval, capped at the original
  busiest lane's CPU time, is scaled. Repeats, skipped ticks, missing CPU
  samples and unmatched workloads retain their original intervals. Inspect
  `match` in the CSV, especially for slow frames.
- `half` and `full` assume that 50% or 100% of the relative change transfers.
  They are sensitivity scenarios with no statistical confidence bound.
  A same-build repeat helps measure noise. This method does not transfer
  Lavapipe FPS or GPU timings to Tegra. A different backend, synchronization
  policy, clock profile or unrecorded scene may require a new device sample.
  Predictions cannot certify a lowest frame rate.

## Checking the 30 FPS floor on hardware

Record a full, unskipped Chapter 1 opening through the first fight at the
clocks above. Run `python3 packaging/switch/fps.py --check-30 ng2_001.log`.
For flagged runs this also validates the interval batches and peak records.
The check covers the recorded deko3d windows only. It requires a fresh
Chapter 1 start, the end of event 0003 and at least 6,000
logic ticks in its cutscene windows. An uninterrupted TU3 opening has
about 6,500. The log must also include a successful player hit and a subsequent
gameplay timing report. This catches skips and short logs even at a high frame rate.
For each `seq`, `NG2 NX deko totals` reports cumulative draw, barrier,
texture upload and shader compilation counts. When both snapshots are
available, `--check-30` subtracts adjacent totals for the window containing
each scene's slowest frame. The command counts cover the whole window.
These counters do not require an extra GPU wait.

- Every interval between successive successful game presents must fit
  within 1/30 second (33,333,333 whole nanoseconds). Every scene counts,
  including transitions, menus and loading. Keep-alive swaps never split
  an interval. A failed present or a slow window also fails the test.
- `over_budget` counts all misses in the window. `peak_frame`, `max_ns`,
  `peak_acquire_ns` and `peak_present_ns` identify its worst frame.
  The frame number counts new game presents starting at one. `seq`,
  `end_frame` and `intervals` check continuity across reporting windows.
- The clock measures submissions, not panel scanout. Older logs with
  only rounded timings remain useful for diagnosis but cannot pass.
  Missing coverage or timing failures return 1. Unusable input returns 2.

When the game log is incomplete, run
`python3 packaging/switch/fps.py --profile --last 11 rex_profile.log`.
Omit `--last 11` for the full recording. The tool weights complete windows by
duration and reports successful game presents separately from the system's
queue rate, which can include repeats. Older NROs leave `game_fps` at zero.
The SDK profile alone cannot identify which scene was playing.

- `fps` counts successful, non-keep-alive presents per elapsed second.
  The same presents feed the SDK's `game` rate in `logs/rex/rex_profile.log`.
  `frames` and `window_ms` give the raw sample. Each window lasts about
  one second at 60 Hz. A stopped renderer reports its gap when it resumes.
- `logic_hz` counts the guest's frame loop independently. The older
  `d3d: ... swaps` count includes requests suppressed by the renderer.
- `avg_ms`, `p95_ms` and `max_ms` describe intervals between game presents.
  At 60 FPS the budget is 16.67 ms. `ge25ms` counts intervals at least 25 ms
  long, including those in `ge50ms`. Check these for stalls even at 60 FPS.
- `repeats` counts successful keep-alive presents. `failures` counts missed
  acquires and failed presents. Neither contributes to `fps`.
- `acquire_ms` and `present_ms` are mean CPU times spent in the two
  swapchain calls for game frames. The backend queues images asynchronously.
  These counters cannot measure GPU execution duration or panel scanout.
- `resolve_aliases` and `resolve_alias_bytes` count small resolve checks and
  bytes read through the alternate mapping in each reporting window. Sum
  them over the same scene and divide by its frame count. For the opening,
  expect about six checks and 384 KiB per frame. Compare the system log's
  emulated reads per frame at the same point with the same sampling settings.
- `sampled_resolves` counts large resolve hashes using the alternate mapping.
  `sampled_alias_bytes` should reach 24 KiB per full hit, typically three hits
  per opening frame and one per frame during the first fight.
- `ring_reuses` counts redundant protection changes skipped, normally ten per
  render pass after warm-up. `late_alias_bytes` and `late_direct_bytes`
  count bytes copied at the end of the frame from the alternate and normal
  guest views. With reuse enabled the writable streams contribute direct
  bytes. The original protected path has 276 then 648 KiB of alias reads per
  frame around the first shop scene, including overlapping uploads.

## Source provenance

The Switch SDK, toolchain file, plume backend and UAM library come from [Lazarus at b7d1253](https://github.com/VibePorter/Lazarus/tree/b7d1253d370dc90158a30d882d28b64347d218b7). See its [third-party notices](https://github.com/VibePorter/Lazarus/blob/b7d1253d370dc90158a30d882d28b64347d218b7/THIRD_PARTY_NOTICES.md), the SDK's BSD-3-Clause license and plume's MIT license. The pinned sources live under `out/nx/ref/`. The preparation script merges the NG2 intrinsics, dispatcher and spin backoff there. It applies the path, plume and threading patches without modifying the desktop submodules. The existing NG2 submodules provide the game-specific code generator and shader translator.

[`threading.patch`](threading.patch) adapts the semaphore handoff from
[ReXGlue f11370af](https://github.com/gamboozino/rexglue-sdk/commit/f11370af5d36d733e1fa4c85e30d381fe23a4e6b)
to Lazarus's event-driven waits. `SignalAndWait` reserves a place before
signaling readiness. This keeps a returning worker from taking another
worker's permit during the Chapter 1 opening.
