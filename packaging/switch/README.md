# NG2 Switch diagnostic build

This target builds the TU3 guest code with devkitA64, the NG2 native D3D hooks and plume's deko3d backend. It targets a 960×540 scene, 1280×720 output and 60 Hz gameplay. The M4 diagnostic build records first present, draws, title input, scenario changes, the HUD, player movement and enemy damage. It uses the guest XMedia player and the Switch SDK's audio and input drivers. The desktop settings overlay is excluded.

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
python3 packaging/switch/verify.py
```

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

In an existing Linux build container with the smoke image dependencies, run
`bash packaging/switch/host.sh smoke` and
`bash packaging/switch/host/run-smoke.sh 100 out/nx/smoke/example`.
Use a new output path on each run so cached screenshots cannot pass a test.

## Docker chapter 1 test

After building and staging, run `bash packaging/switch/smoke.sh chapter`. This
starts a fresh game on Path of the Acolyte, plays the opening, moves the player
and attacks at Muramasa's shop. It opens the in-game options with Back, returns
with B, attacks again and waits for at least 48 more swaps. The default time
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

Check the title, New Game, chapter card, opening, movement, X/Y attacks and
return from in-game options with B. Preserve `logs/`, including `logs/rex/`
if present. Look for scenario 9, the end of event 0003, player samples and
`player hit` records. Record the test clocks and frame rates during combat.
The target clocks are CPU 1785 MHz, GPU 921 MHz and memory 1600 MHz.

## Reading frame timing

The diagnostic build writes `NG2 NX FPS` entries to the normal game log,
by default `/switch/ng2-runtime/logs/ng2_001.log` and higher sequence numbers.
On a local copy of the log, run `python3 packaging/switch/fps.py ng2_001.log`.
It divides total frames by total time per scene and reports the slowest
sample window separately. Use `scene=gameplay` for the 60 FPS goal.
Windows crossing scene changes are marked `mixed`. A menu, cutscene or
loading transition can have very different timing.

- `fps` counts successful, non-keep-alive presents per elapsed second.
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

## Source provenance

The Switch SDK, toolchain file, plume backend and UAM library come from [Lazarus at b7d1253](https://github.com/VibePorter/Lazarus/tree/b7d1253d370dc90158a30d882d28b64347d218b7). See its [third-party notices](https://github.com/VibePorter/Lazarus/blob/b7d1253d370dc90158a30d882d28b64347d218b7/THIRD_PARTY_NOTICES.md), the SDK's BSD-3-Clause license and plume's MIT license. The pinned sources live under `out/nx/ref/`. The preparation script merges the NG2 intrinsics, dispatcher and spin backoff there. It applies the path and plume patches without modifying the desktop submodules. The existing NG2 submodules provide the game-specific code generator and shader translator.
