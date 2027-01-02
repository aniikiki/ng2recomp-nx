# NG2 Switch diagnostic build

This target builds the TU3 guest code with devkitA64, the NG2 native D3D hooks and plume's deko3d backend. It targets a 960×540 scene, 1280×720 output and 60 Hz gameplay. It uses the guest XMedia player, the Switch SDK's audio and input drivers, the upstream DLC installer and the shared FPS overlay. Detailed frame logging is opt-in via `perf.flag`.

The first ordinary 64 MiB texture allocation can map 128 MiB at startup
to avoid a mid-frame arena expansion. This uses up to 64 MiB more of
the existing arena early in a session. It requires one contiguous range
of at least 880 MiB, checked again under the allocator lock. The extra
space never comes from the process heap. Smaller arenas, render targets
and subsequent allocations keep the usual chunk policy.

## Build

Use a recursive checkout with the full history of the ReXGlue submodule. Put the extracted World game, including the World TU3 patch next to the XEX, in the repository's ignored `game_files/` directory. Use Docker with Linux containers. From the project root run

```sh
bash packaging/switch/build.sh
```

The Docker build uses the Dockerfile alone as its context. The two local build containers mount the checkout at `/work`. The scripts run ReXGlue and XenosRecomp on the host architecture, lower the shader resource bindings for deko3d, compile DKSH with UAM, and link the AArch64 NRO. The default parallelism is four jobs. Set `JOBS` to change it.

Run `python3 packaging/switch/shaders.py` and `python3 packaging/switch/cache.py`
in the prepared devkitA64 container after changing the translation or shader
layout. The build compiles a native UAM tool from the same pinned Lazarus
sources used by the NRO. This keeps the Maxwell instruction scheduling
and barrier fixes consistent across precompiled and runtime shaders.
The build compares vertex and pixel binaries with UAM's resident compiler
and repeats the geometry compilation before generating the cache.
For vertex programs using more than 32 registers the compiler compares
ways to share repeated expressions across branches. It reuses the same
input program and rejects candidates that require more scratch memory or
more groups of eight registers. The selection uses code size weighted by
register groups as a heuristic. The game still uses all light sources.
After selecting the sharing and texture settings, UAM tries folding
the first absolute value into a Maxwell floating-point comparison
combined with a predicate by OR. It keeps that version only if the
unpadded code shrinks without using more register groups or scratch
memory. The source comparisons and the small-value cutoff stay intact.

NG2's game vertex programs already use positive Y at the top under
deko3d's upper-left origin. Only the Vulkan fullscreen triangle needs Y inversion.
For specialized scene programs the Switch compiler folds SPIRV-Cross
min/max expressions with two identical sources and identical NaN selections
into register moves. The match requires the same swizzle on every read of
a local or a fixed uniform. Selected variants keep scalar comparisons to avoid
increasing the number of live registers on Maxwell.
For scalar products the compiler can evaluate both tiny-input tests
together, avoiding a short-circuit branch. This applies only to locals,
interpolated inputs and constant register indices. Both comparisons,
the zero result and the original product stay intact. If either alpha
variant needs more registers, that shader keeps the original form.
The vertex path combines these tests only when both operands use the
same 2^−126 constant. Where a local boolean already holds a comparison,
selected variants combine that result with the other local test at
the point of use. Joint loads and light branches stay in place.
The NRO includes precompiled pixel programs for both alpha-test settings.
Four particle programs and the 91c2 modulation program also have a
precompiled GREATER comparison for
listed single-sample draws with alpha testing enabled and alpha-to-coverage
off. The draw's own function selects the program and its threshold is
read from the same snapshot. All other comparisons use the original path.
For these five materials, the alpha-tested programs calculate opacity
before the independent RGB work so discarded fragments can exit early.
The modulation path keeps both tiny-operand checks in every lane.
The two batched variants use the same ordering. The rewrite checks the
exact translated shader body and preserves the opacity math and threshold.
Identical GLSL variants share one DKSH record.

Four particle vertex programs, including the instanced quad path, share
one fog decision across three consecutive blocks and the disabled case.
They keep the same camera axes, squared-distance sum, comparison boundaries
and color ramps. Disabled fog produces the original four zero components.
For the TU3 `192d3813b5783765` and `8c68b792aaddd9f8` pair, a single-sample
GREATER draw with alpha-to-coverage off can omit the fog varying when
the draw's own vertex flag has bit 1 clear. The vertex program retains
the independent UV scroll flag. The pixel program preserves the original
opacity (including the sign of zero) and tests against the live threshold.
Enabling fog restores the dynamic pair on that draw.
The `3fbfe20cd1cca7f5` quad and `8c68b792aaddd9f8` strip pixels read only
the opacity of the second vertex color. Their paired GREATER programs
retain the dynamic distance calculation and all opacity ramps. This lets
the compiler remove the unused RGB ramps on single draws and batches.
The other particle pixels still receive all four fog components.

Particle strips and world-space quads can use the same checked fog
ramps as the scene. Each draw checks the fog bit, three distances,
both slopes, middle opacity and colors in c43 through c46. The
specialized vertices keep each material's distance calculation,
UVs and lighting. A quad batch requires the same fog constants and
pipeline on every draw. The quad ramp variants can therefore omit the
redundant fog enable branch. For tinted quads and strips with a nonblack
far color, the checked vertex programs retain c46 and the original
subtraction order. The same color bounds as scene fog apply to single
draws, batches and lit strips. Black fog and opacity-only draws keep
their smaller programs. Other inputs keep the dynamic calculation.

The TU3 fullscreen composite vertex program decodes slot 95 once for
position and UV. Each float pair keeps its own word limit, the original
address mask, byte order and fallback values. The shader builder checks
the input layout before applying this specialization.

Two world-space particle materials can combine up to 29 adjacent quads in
one indexed draw. The queue must still belong to the producer. Sending a
batch or inserting any command ends the group. The draws share the same
pipeline, targets, depth buffer, viewport, scissor, index buffer,
camera and fog. Only implicit four-vertex
quads with single-sample GREATER testing are eligible. Each keeps its
two transforms and color in the first draw's private register upload.
The shader reads these in the original order and passes the color
without interpolation. Singletons, timing probes and other alpha modes
keep their original draws.

The quad fog variants also check the Xenos tiny-factor rules on the
worker for the first two world and projection rows. Projection c21.y
keeps its per-vertex check for horizontal billboards. The other live
coefficients must have a nonzero exponent. A failed check selects the
general quad transform and prevents merging with a specialized draw.

The GREATER programs for these two quad materials have an additional
variant for a regular UNORM color upload in slot 0 with a point or linear
sampler. This pair requires an implicit zero-based quad with a 32-byte
endian-2 vertex buffer in slot 95. The vertex input unit reads the two
packed half pairs as R32G32_UINT from guest memory at draw time. Their
original YX swizzle cancels the exchange
of the halves in each 32-bit word. Each draw checks pixel c20 and the reference.
RGB must be positive normal values at most one or positive zero. Both
opacity and the reference must be positive normal values at most one.
A tiny texture alpha then stays below the reference even after the
original fog fade. The shader keeps the test for tiny sampled RGB and
both operands of the fog blend. Only quads passing the same checks can
join a batch that uses these programs. A different vertex address or
extent starts a new batch. Adjacent game draws can share a slot-zero
binding when the guest address, size and stride all match. Texture
selection and the vertex reads still run for each draw. A list change
or any intervening operation invalidates the remembered binding.

The normalized fade material can switch between two texture and sampler
pairs in the same batch. The producer copies both bindings into a private
table and keeps the submission order. The sign of the flat, strictly
positive opacity selects the sampler. The pixel shader uses the original
magnitude, with gradients taken before the branch. This path requires
stencil disabled and depth writes off. It requests early depth testing
and can reject a fragment before sampling when even the maximum texture
alpha would fail the original test. Visible layers retain their blend,
fog, opacity and order. Other batches require identical bindings.
The normalized fade shader also requires a zero texture swap mask.
It uses that word as the positive zero addend for the three RGB
products. Both inputs are nonnegative and finite. Each FFMA rounds
once and converts negative zero to positive zero. The alpha tests,
texture gradients and the tinted shader are unchanged.

For a checked unit quad the producer tests the four corners against the
current homogeneous X and Y clip planes. It omits the draw only when
one plane excludes the whole quad with a rounding margin. The check
requires a stable vertex stream and uses the current projection on each
draw, including when a ground stain reuses its world transform.
The unorm color and tint paths and both instanced variants request early
depth tests only with read-only depth, no stencil, one sample and no
alpha-to-coverage. They preserve blending and discard. Four intact
skinned material variants use the current depth buffer before shading.
The generator checks that their joint deletion and texture tests are
inactive and the pipeline requires alpha testing to be off. Other material
variants retain their original tests. No previous-frame visibility or
occlusion query authorizes skipping a draw.

For particle strips with fog disabled, both depth variants use the
opacity product directly when GREATER has a finite, nonnegative
reference. Signed zero and unordered products both fail this test.
The Switch shader check verifies separate flush-to-zero multiplies.
Other references use the original pipeline.

Shadowed specular strips can use early depth tests with the original
vertex program, all five texture samples and the original shadow filter.
The draw must have single sampling, no alpha test or alpha-to-coverage,
clip disabled, doubled-base detail and checked UNORM samplers and images
in slots 0 through 2. Other draws keep their original selection. The
specular program reuses the three-component reflection dot and keeps
the zero checks on the unbounded light vectors.

For the early, fog-disabled `8c68b792aaddd9f8` strip, a finite UNORM
sample allows one of the two RGB zero tests to be omitted. The draw
checks its texture, sampler and the zero word in shared row 42. Three
flush-to-zero multiply-adds use that word to turn a flushed interpolant
of either sign into positive zero. The test on the sample itself stays
in place for non-finite interpolants. A missing variant or a failed
check keeps the original strip pipeline. The early, colored-fog
`c7f64b7edffa560e` strips use the same checks on their first RGB product.
The fog subtraction, both tiny-operand tests on the fog product and the
final color addition remain in their original order.

The screen distortion shader tests each coordinate's absolute float bits
against 1 in the offset mask. Values below 1 keep the three separately
rounded steps for the cubic falloff. Values at or beyond the edge,
infinities and NaNs give a zero offset before the screen coordinate is
added. The wave, texture lookups and alpha test keep their original order.
For the fixed GREATER strip shader a single-level BC3 mask with identity
channels can also omit the RGB modulation. Each block must prove every
selected color black. The proof expires when the descriptor is rewritten.
Only clamped coordinates or a proven black sampler border qualify.
Alpha, the displaced screen fetch and the final addition stay intact.

For the fixed, single-sample modulated quad the worker reads the same
96-byte vertex snapshot as the draw. It can discard the quad when all
four color alphas are zero under the original GREATER test or when
one clip plane excludes all four corners. Pending writes, a different
stream layout, stencil changes and depth writes disqualify the check.

The 20-byte `192d3813b5783765` strips paired with `8c68b792aaddd9f8`
or `c7f64b7edffa560e` can use integer vertex attributes for GREATER draws.
The same converted index snapshot supplies the maximum index. The full
base and maximum must fit the original stream. Position keeps its YZX
ordering, with byte color and UV decoded after fog to reduce register use.
Active scrolling requires finite c80.xy. Missing bounds, incompatible
input layouts and nonfinite scroll offsets use the original vertex fetch.

The lit `683d2523aedf6e8e` strips paired with `c7f64b7edffa560e` use the
same stream bounds and require `(flags & 0x1fe6) == 0x1ee2`. All four
point lights keep their per-vertex radius checks. `strip_light_tests`
counts lit strip draws checked for the shorter lighting program.
`strip_light_used` counts those with bounded point lights and validated
direction and color registers. A zero or subnormal W component in each
direction contributes +0 before the ZXY dot product. Other light settings
select the general strip program. Both paths combine the nonnegative
light clamp with the tiny-value test for the three active directional
lights and all four point lights. Attenuated RGB retains its per-channel
test even when the input light registers are bounded.

For a code-only iteration in the prepared devkitA64 container run

```sh
bash packaging/switch/target.sh ng2-startup
g++ -std=c++20 -O2 -ffp-contract=off -pthread packaging/switch/native_test.cpp -o out/nx/native_test
out/nx/native_test
python3 packaging/switch/native_vmx_test.py
python3 packaging/switch/shaders_test.py
g++ -std=c++20 -O2 packaging/switch/frame_pipeline_test.cpp -o out/nx/frame_pipeline_test
out/nx/frame_pipeline_test
python3 packaging/switch/fps_test.py
python3 packaging/switch/calibrate_test.py
python3 packaging/switch/mission09_test.py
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

The Switch version lives in [VERSION](VERSION). Each successful NRO build
through `target.sh ng2-startup` or `build.sh` advances the patch number once.
The target script serializes builds and checks the embedded NACP and boot
message before saving the version. Failed builds and host-only tests leave
the counter unchanged. Build the Linux smoke executable after the NRO to
match its version and calibration ID. The NRO metadata, in-game overlay,
startup log and Linux test executable use the same value.
Homebrew Menu uses [ng2.jpg](ng2.jpg),
the Microsoft Store's 256×256 JPEG of the [square Xbox 360 cover](../../THIRD_PARTY.md#artwork-and-credits).
It includes the full left-hand Xbox 360 strip without cropping or padding.
`verify.py` checks that the NRO embeds this exact file.

For local test iterations under `out/nx/workN/`, finish with
`python3 -B packaging/switch/retain_tests.py --apply` after both opening
replays and one mission pass. Omit `--apply` to preview the rotation.
The helper checks that the current NRO matches the snapshot and requires
completed verification reports. It keeps the two newest verified test
packages and removes older test NROs, replay screenshots, raw Docker logs
and Mesa cache files. It also removes staged shader copies that match
the live build byte for byte. It leaves device logs, performance tables, DLC,
save data, source files and releases intact.

For a release, take only
`out/nx/switch/ng2-startup.nro` from the build and provide the license notices.
Keep the staged SD tree, extracted game, title update, generated sources,
shader intermediates, debug files, saves, logs and screenshots local.

## CPU affinity

NG2 keeps application threads on CPUs 0–2 even under a four-core launcher.
The Switch build narrows libnx's request for the process mask before each
pthread starts. It also checks the initial thread. Neither the game nor
the renderer requests CPU 3. XMA follows the standard audio affinity, CPUs
1–2. The normal launch path, clocks and priorities are unchanged.

With `perf.flag`, inspect `NG2 NX application_affinity` for the process
permission and the main thread mask. `NG2 NX cpu_residency` samples each
measured thread every 120 observations. `mission09.py` shows whole-session
time shares per CPU, separately from the game-only statistics. Missing or
inconsistent counters cannot establish usage. The report flags any permission,
preference or measured time on CPU 3 for these threads separately.
If the kernel does not provide consistent per-core durations, three
consecutive invalid windows or one unsupported call switch that thread
to `cpu_location`. It records the current core once per 31 observations
and reports eight observations together. The four counts describe only
where the thread ran at those boundaries. They cannot establish CPU time
shares. This fallback is also restricted to `perf.flag`.

Run `python3 packaging/switch/fps.py --profile --last 8 rex_profile.log` for
the SDK thread samples, aggregated guest workers, game and SDK audio costs
and mixer dropouts. Thread masks here only show where a thread could run.
The [scheduling notes](core3.md)
compare this decision with other Xbox 360 ports.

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
previews both button layouts and verifies another cursor movement after returning. Check
`title.png`, `new-game.png`, `select-options.png`, `options.png`,
`controller-a.png`, `controller-b.png`, `returned.png`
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

After building the smoke target in the ARM64 Linux container, run
`python3 -B packaging/switch/host/instance_oracle.py` to compare
the placement loop against the locally generated TU3 code. It needs
`out/nx/shaders/default.img` for the original math constants. The
test varies the camera, position, pose selection, part count and stream
capacity. It checks the output records, counters and returned PPC context
without launching the game or opening a save.

### Docker DLC cache

The first test installs the staged packages normally. After guest startup
the harness saves the extracted DLC under `out/nx/dlc-cache/v1/`. Subsequent
runs hard-link the read-only assets into fresh test directories. Each run
gets private headers, installation markers, saves, settings and pipeline
cache. Keep the test output on the same filesystem as the project.

The harness checks the size and timestamps of each package in `disc/dlc/`
and validates the cached file list, sizes, timestamps and metadata.
A replaced package or incomplete cache entry triggers a fresh installation
of that package. Concurrent tests share the first installation. To exercise
a completely fresh installation, run
`NG2_NX_DLC_CACHE=0 bash packaging/switch/smoke.sh mission 480`.
Run `python3 packaging/switch/host/dlc_cache_test.py` to test cache handling
with temporary fixtures. Keep the cache local along with the staged disc.

## Docker Mission Mode test

With the player's four DLC packages staged under `disc/dlc/`, run
`bash packaging/switch/smoke.sh mission 480`. The test opens Recomp Settings,
enables Show FPS, selects Missions on the title, enters Mission 01 through
the costume screen and checks for scenario 62 and a live player. Inspect
`mission.png`, `mission-costume.png`, `mission-fight.png` and `mission-result`.

Run `NG2_NX_MISSION=9 bash packaging/switch/smoke.sh mission 1100` for
Mission 09. The controller moves down two rows, selects the Coliseum
through the costume menu, checks TU3 scenario 61 and stage 83, dodges
towards the centre, turns the camera during combat and checks for damage. Check
`mission-selected.png`, `approach.png`, `attack-*.png` and `mission-result`.
Use `NG2_NX_VERIFY_STATIC=1` for the additional CPU comparisons. They
include checking the batched upload ranges against the original read list
and the reused uniforms against the current register bank.

## Docker chapter 1 test

After building and staging, run `bash packaging/switch/smoke.sh chapter`. This
enables Show FPS on the title, starts a fresh game on Path of the Acolyte,
selects a costume if Mission Mode is installed, plays the opening, moves the
player and attacks at Muramasa's shop. It opens the in-game options with Back,
toggles Show FPS off and on via X and A, returns with B twice, attacks again
and waits for at least 48 more swaps. The default time
limit is 3600 seconds. Software rendering can take substantially longer than
the cutscene's original duration. For a faster second pass, run
`NG2_SKIP_CUTSCENES=1 bash packaging/switch/smoke.sh chapter 600`. This uses
the game's skip option and an A press after capturing the opening.
The NRO keeps the default cutscene behavior.

The driver uses Switch button names. It compares the first guest button edge
with the expected TU3 mask for all four face buttons in menus and play, plus
Wind Run and Ninpo. The extra edge log only exists in the Docker executable.
Use `NG2_NX_VERIFY_PAD=1 NG2_SKIP_CUTSCENES=1 bash packaging/switch/smoke.sh chapter 1200`
to capture the inventory, Details, Techniques and two controller diagrams in
the manual. Leave this option off when recording a calibration baseline.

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
second thread. Three sets of storage let the worker record frame N while
the GPU finishes N−2. The worker retires N−2 before submitting N, with
at most two GPU submissions outstanding. At Swap the worker can release
the producer once it has captured all guest inputs, including late vertex
and bone uploads, if no prior readback is due. When the game needs the
previous frame's small resolves, the worker still applies them before
returning control to the producer. GPU callbacks and drains always wait
for completed replay. Look for `video: draw worker on` in the game log.

Static and first-use uploads are grouped at the front of the same submission.
A map of 256-byte blocks tracks guest buffer reads. Each distinct range
is registered once per frame. Each 16 KiB region has its own frame stamp.
The first write replaces stale bits without clearing neighbouring regions.
Repeated and overlapping copies and copies
following memory exports keep their position in the command list.
Uniform reuse is confined to one frame. A different shader or a changed
register the shader uses ends reuse. The packet carries a four-bit row
mask and all 64 bytes of each changed block. Full snapshots still mark
all four registers. For a Docker comparison, set
`NG2_NX_OVERLAP=0 NG2_PROLOGUE=0` to restore two slots and in-order uploads.

Draw records use a byte count separate from the initialized size of each
buffer. Clearing a batch resets just the count. The next frame reuses the
storage, including when the worker takes a batch or a delayed inline draw
changes buffers. Only the recorded bytes are copied or replayed.
AArch64 compares four vectors per device block and writes changed data
directly into the reserved batch span. Surface headers use three vectors.
The comparison run checks both surface masks, every live header and the
five translated surface pointers. The worker keeps pointers only when
the presence mask, backing headers and pointer block are unchanged.
Ordinary TU3 draw-state packets use native big-endian writes. The original
writer handles multi-target restores and any packet near the ring end.

The worker queues a complete draw state and draw call together. The render
thread receives the GPU addresses and a cached CPU copy of the 640 bytes
plume needs for texture and sampler binding. The frame fence protects both.
The worker compares all six fetch words for each texture. A resolve
invalidates every view at that address. A new logic frame or texture
unlock clears the table. Sampler reuse also checks normal map filtering,
LOD bias and anisotropy. The Docker static checks compare binding decisions
to the original maps and compare queued snapshots to the full upload.

Complete, unscaled R32 float readbacks can share one pair of deko3d
barriers. Each batch has up to 16 distinct images and disjoint buffer
regions. Rewriting a source forces its pending copy first. The worker
flushes remaining copies before the UI. When a larger resolve follows
the small ones, a fence can release the previous frame's CPU readback
before postprocessing finishes. Extra readbacks after the fence or a
failed wait restore the full wait. Only the final submission fence allows
command or upload storage to be reused. Guest visibility stays at Swap.

On a threaded 60 Hz swap with three independent slots, the worker can
queue frame N before retiring N−2 when N−1 has a required readback and
N−2 has none. It retires N−2 and delivers N−1 to the guest before waking
the producer. A full drain still waits for all replay work. With
`perf.flag`, `NG2 NX readback overlap` counts these submissions within
each 32-attempt window. A submission count cannot establish time saved.
When a complete 15-image batch starts after a gap and both older
slots have no pending readback, the worker publishes the present and
submission ticket before retiring N−2. On the next swap with a required
readback it can prepare private vertex data during the wait. The same
N−1 data must be visible to the game before release. `NG2 NX brightness`
counts the source submissions in `starts` and the following transitions
in `resumes`. Extra copies invalidate early fence coverage.
The producer flushes at 32 records or 32 KiB and checks for an idle
consumer every two records. A resolve after eight queued records also
flushes the batch. Up to twelve batches can exchange storage before the
producer has to append to the newest pending batch. The frame ring and
Swap completion condition stay unchanged. Replay publishes at most 16 consecutive
draw completions together and flushes before other records, at the
end of a batch and on observing a waiter.

The draw worker keeps 256 pipeline hints. It compares the complete key
before reusing a pipeline. Two keys that share the low seven bits of
the lookup index can now use separate entries. A collision still falls
back to the full pipeline map. The additional 16 KiB is fixed storage.
The cooldown for repeated misses and the draw order are unchanged.

The Switch 7e3 color resolve reads unfiltered RGBA16F samples.
Below 1/4 the RGB step is 1/512. Above that threshold, rounding
the binary32 representation to seven fraction bits also handles
exponent carries. The shader tests cover all 65,536 half encodings.
Multisample resolves still round each sample before averaging and
retain the original two-bit alpha conversion.
For a single sample stored in RGBA8 UNORM, both 7e3 intervals below
1/2 use the same 1/512 step. RGB above that threshold uses a 1/256
step until it saturates at one. HDR textures keep the full range.

For unscaled 32-bit big-endian tiled readbacks, the AArch64 worker writes
four adjacent texels with one NEON byte swap. Unaligned starts, partial
runs and other layouts use the scalar path. With `NG2_NX_VERIFY_STATIC=1`
Docker compares the active pixels to immediate Vulkan copies and checks
the entire guest level, including untouched padding. Vulkan always waits
for the full frame.

The final pass uses a precompiled single bilinear sample for single-sample
RGBA8 or RGBA16 UNORM game images at 960×540 or 1280×720 fitted to a full
1280×720 window. For
both sizes the original footprint filter evaluates to one sample at the
same coordinates. Both gamma paths saturate positive channel values
before scaling to 255. UNORM samples are finite. The general filter
also maps NaN and signed zeros to +0 with an ordered comparison.
White keeps the original last pair (254, 255) and interpolation weight 1.
Movie textures, other viewports or sources and a failed
pipeline preload keep the general footprint filter. The scene rendering,
postprocessing, overlay and original presentation order are unchanged.
When the single-sample copy overwrites the entire window it also replaces
the initial black clear. Letterboxing, movies and blank frames retain it.

On the threaded three-slot deko3d path, a game image of either size can
acquire its display slot and record the image-ready fence in the current
command list just before the first swapchain access. Offscreen scene work
and the guest readback can then proceed during the display wait. Each list
owns its fence through submission and retirement. The queue, submission
count and final frame fence stay the same. Movies, keep-alive frames and
tracing retain the original queue-wide wait.

TU3's placement loop in `8235E1A0` updates the shared poses before
emitting its instance rows. The ARM64 path reads the six frustum planes
prepared on the first iteration. Each pose supplies one conservative
bound for its children. A group entirely beyond a plane needs no matrix
products. A group entirely inside still writes all of its rows. At a
boundary, the original per-child test handles ambiguous sphere intersections.
Invalid matrices, unusual layouts and exhausted streams use the guest loop.
The last iteration always runs that loop to restore the outgoing register
and scratch state.

Two nonblocking caches (384 KiB of entry storage in total) reuse parent
matrices only on an exact match of the input vectors and TU3 trigonometry
constants. The camera and current animation are tested again on every
batch. No stage identifiers, actor classifications or previous-frame
visibility decisions are used. ARM64 smoke verification compares each
predicted stream cursor, count and 48-byte row with the original code,
and checks cached parent matrices against freshly computed values.

With `perf.flag`, `NG2 NX placement` groups 32 swap attempts per line.
Each pair gives the maximum elapsed nanoseconds for batches of up to
1,024 placements and for larger batches completed since the last swap.
Zero means no sample. These times overlap on the guest workers and
include scheduling delays. They exclude the preceding pose animation.

TU3 resets two fields in each of 13,056 render records in three places.
Both allocation paths claim records from the end of the array and call
`8232AB30`. After one complete sweep, the renderer clears the entire range
from the lowest index ever claimed to the end on every pass, including
released records and gaps. The original final iteration handles index zero.
Unknown or misaligned claims permanently enable full sweeps. With no
observed claims the full sweep remains in use. The build checks the TU3
allocators and initializers, and Docker verification scans every omitted
pair of words before each reset.

The Switch preloads five versions of vertex shader `928fe7bf0651686b`
for instanced geometry with zero to four consecutive point lights.
Selection checks the complete pipeline key, the masked vertex boolean
word and both stream endian fields. The first boolean remains dynamic.
Before using a hardware instance draw, the renderer checks the full
big-endian 16-bit triangle strip, including every restart, against the
first copy and the integral vertex stride in c200. Both streams must have
room for every referenced vertex and matrix. The worker captures each local
index as it checks the range and uploads this snapshot. The specialized
shader uses indexed vertex input for the mesh and the hardware instance
ID for the three matrix rows.
Adjacent statements with the same light predicate share one test and
preserve the original arithmetic order. The directional programs reuse
the masked normal for all active point lights. Each light computes its
inverse length and direction only inside the original radius gate.
A point inside the
original radius test has a finite squared distance and a normal,
positive clamped inverse length. The shader keeps the small-component
test on the delta and on its normalized direction. Each instance restarts the
strip with the original vertex order. Unknown states, malformed copies and
failed preloads use the full index buffer and generic shader. The Vulkan
test builds the same variants with the desktop shader interface and checks
the expanded indices in Mission 09 with `NG2_NX_VERIFY_STATIC=1`.

For this pair the synchronized slot-95 mesh is copied once per draw into
a 16-byte-padded vertex buffer range immediately after the uniform.
NEON swaps each 32-bit word before upload. Direct and indirect draws
use the same 20-byte stride and integer attributes at offsets 0 and 16.
The shader reinterprets the three position words and decodes the signed
11:11:10 normal and half-precision texture coordinates in the original
order. Its compiled code has no guest storage binding. Pending mesh uploads,
overlap with the matrix buffer, memory export or a mesh above 512
vertices keep the generic program and full guest memory binding.

For the validated pair, slot 94 can bind the remainder of a matrix pool.
If it is disjoint from slot 95, a hardware instance draw takes only
48 bytes per instance from the original Swap snapshot. NEON reverses
each 32-bit word once, storing three native rows per instance at offset
1792 in the frame-owned shared uniform buffer. The deko3d binding covers
the live extent rounded up to 256 bytes, up to 26,368 bytes. This draw
no longer needs to copy slot 94 into GPU guest memory. Other users of
the same range still synchronize their own bindings. The renderer uses
the same matrix snapshot and the mesh bounds to test the four side
planes. Only a box wholly beyond one plane by more than 0.125 clip units
can bypass the vertex shader's lighting and fetches.

Both the original pixel program and its specialized material can use
the checked directional light and matrix paths. For the original pixel
program the vertex shader keeps TEXCOORD7, including the dynamic shadow
matrix and the original disabled path. Only the paired material omits
this output. A missing variant uses the matching generic lighting path.

For paired mesh programs the shader generator can also remove the
projection that fed TEXCOORD7. It checks the TU3 instruction block
and every subsequent use of each written register component before
removing it. Unrecognized blocks, live components and programs with
higher register demand keep the original calculation. Shadow receivers
that consume the coordinates retain both branches.

When the vertex shadow bit is set and the pixel stage reads TEXCOORD7,
the draw worker checks c8 through c11 from the same register snapshot
as the lighting inputs. Normal matrix coefficients can share a single
zero test for the vertex component. The check leaves c9.x dynamic.
Hardware instances also require an effectively zero W on c8 through
c10 and normal c11 coefficients. An unsupported matrix keeps the
original multiplication and all shadow coordinates.

For each group of 32 instance IDs, the worker writes the visibility
and transform masks to the first two lanes of one shared register
starting at c92. The last pair ends before the NDC transform at byte
1720. Both masks use the final packed indices for indirect draws.
With directional lighting, an exceptional matrix keeps the original
Xenos arithmetic for that instance alone.
Mesh positions must be zero or have magnitudes in [2^-48, 8]. Matrix
coefficients must be zero or have magnitudes in [2^-48, 65536]. This
does not change the tighter limits used for visibility. Both signs of
zero pass through the existing masks in projection, shadow and light
calculations. The ambient term applies its small-component check to
the transformed Y normal. The reflection term checks the original
dot product before doubling. `transform_fast`
and `transform_indices` count eligible and total input indices after
indirect compaction. `transform_mixed` counts the fast subset in draws
that use both paths. These counters do not measure vertex invocations.

For a validated draw with at least 16,384 template index entries across
all instances, the worker packs visible matrices in order at Swap. The
shader generator verifies that lighting cannot read the original
instance number. The render thread records the address of a 20-byte
indexed indirect command at offset 1760 in unused uniform padding. The
worker fills the command together with the matrices before submission.
The original frame fence protects both. A completely clipped draw
retains one masked instance. Smaller draws keep their original count.
The smoke target gives its Vulkan upload buffer indirect usage and
submits the same five fields as deko3d. Both paths keep every draw.

The sixteen pairs start at shared byte offset 1472 with a 16-byte stride
in the unused vertex declaration table for this program. The first lane
holds up to 512 visibility bits across the table. A zero visibility bit
keeps the full shading computation. Nonidentity NDC transforms,
unsupported coefficients and ambiguous boxes keep
the bits clear. Larger draws use the generic shader and full binding.
The Docker comparison checks the order and bytes of retained matrices
against the source snapshot. It also transforms every vertex of each
rejected instance in double precision and requires a common clip plane.
The pipeline counters `indirect_draws`, `compacted_instances` and
`compacted_indices` distinguish the work removed from the GPU command
from instances that use a masked vertex return. Index counts include
strip restart markers.

Regular 16-bit index streams from 1 to 64 KiB can reuse a converted
index buffer. Without a current resident proof the worker compares every
byte against the CPU copy. Each pool holds sixteen 256 KiB pages, 4 MiB
in GPU memory and 4 MiB for the CPU copy. If either allocation fails,
the worker retries with twelve pages per pool before issuing any views.
An in-use page can only grow into previously unused
space. Only completed frame fences release its references. Cache misses,
collisions and allocation failures keep the normal upload path available.
`index_probe_bytes`, `index_reused_bytes` and `index_added_bytes` measure
this path independently of hardware instancing. The strip converter also
finds both ends of the vertex range while preserving restart markers.
On ARM64 it swaps two vectors of eight indices per iteration. The minimum
uses the original indices. For the maximum, adding one modulo 65536 maps
the restart marker to zero while preserving the order of all real indices.
The stored index stream only receives the byte swap.
A cached maximum is valid only for the exact bytes that produced the
index buffer. Non-indexed four-vertex quads with the same base can share
one immutable six-index upload until the worker starts the next frame.

The 102 additional geometry programs use integer vertex attributes on
validated TU3 strips. The nine static layouts cover strides of 20, 24,
28 and 32 bytes. Three 20-byte layouts and one 24-byte layout read
a packed normal and a single UV pair. These preserve the original
half order, including the unused final word of the 24-byte stride.
The 20-byte layouts share the integer attribute format used by the
instance program. Their vertex buffer and transform are independent.
The 20- and 24-byte colored strips with pixel shader `45fbd24ec456f394`
read the color bytes in order 1, 2, 3, 0 directly from the packed word.
This combines the guest byte swap and the ZYXW swizzle. Each channel
still uses the original unsigned 8-bit normalization.
The lit strip groups repeated tests of the same predicate during
light setup. Its color accumulations retain their original predicates
to preserve the result when multiple inputs carry different NaNs.
Four mesh programs use the same rule for directional and point lights.

For dynamic fog, the near and middle tests both select a zero base
color. They now share a single condition. Inside the near plane the
interpolation weight is already zero, so the Xenos zero multiply masks
the color difference even when it is nonfinite. These programs retain
the original ordered distance tests, opacity calculation and ramp
constants. They do not assume that the fog distances are sorted.

The four skinned pairs and one depth pass use 28, 32, 36,
44 or 48 bytes. The 32-byte skinned layout and a static mesh share a
stride. The program pair selects the layout. The skinned version reads
its two joint bytes in XY order, keeps its packed normal in XYZ order,
and reads the blend weight from the big-endian half at byte offset 24.
The vertex programs extract three signed 11/11/10 fields from one
word at bit offsets 0, 11 and 22. Normalization keeps the original
divisions and clamps each finite result with a maximum against −1.
On the first eligible bind the CPU converts slot 95 to native word and
half order. Byte indices, signed zeros, NaN payloads and strides stay
intact. Maxwell reads packed pairs directly. A lazily allocated 8 MiB
buffer holds eight pages, each reused only after all referencing frame
fences complete. A change to any covered 4 KiB shadow page invalidates
the entry. Dynamic streams, memory exports, overlapping late copies and
cache exhaustion fall back to the general vertex program.
The full D7/5e3a rigid mesh pair preserves lighting flag bit 8. This
allows detached rigid parts to use the 32-byte native stream. Bounds
cover the entire stream and track changes to its source pages. Reusing
a prior clip result also requires the same world matrix, projection
and NDC transform. A shadow pass uses its own transform.
The two position-only static caster layouts read c21. Streams larger
than 4,096 vertices can use a smaller interval when the validated base
and maximum index bound every referenced vertex. The complete source
range still has to pass the immutable shadow checks.
Two full D7 programs accept a native 32-byte rigid stream. The 8 MiB
conversion buffer keys that layout separately from 32-byte skins.
Five words and three UV pairs change byte order once per stream
generation. Dynamic sources and unavailable storage keep the original
program. The current matrices and lighting flag bit 8 remain live.

For four checked skinned color pairs and the matching orthographic
caster pair a shortened strip can omit a
triangle when all three vertices select the same deleted joint and
each X component of TEXCOORD6 lies in [0,1). Mixed edges keep the
original pixel test. The producer preserves strip winding and restarts,
and uses the original buffer if filtering would save no indices.
Cache entries include both buffer generations, vertex base and stride,
index range and all four deletion constants. A frame can scan up to
32,768 source indices on misses. Existing frame fences protect the
compacted buffer. The depth pass uses its own geometry and cut state.
Each entry retains the first and last remaining indices. It can select
an intact material only when the closed joint ID interval of every
remaining triangle excludes all active cut values. IDs are integers
and the shader tests a 0.0001 radius. Repeated-index bridges have no
coverage. Other mixed edges that span a cut keep the pixel test.
The four opaque intact shadow receivers can
test depth before shading. They require inactive alpha and coverage
tests, and use the depth buffer for the current camera and frame.

The renderer checks the end of the last referenced vertex using
64-bit arithmetic. A short stream or an incompatible layout takes the
original fetch path. Skinning keeps the two joint IDs, original half
weights and the pose captured at Swap. A positive or negative zero
weight contributes exactly +0 in Xenos arithmetic, so the shader reads
only the first three matrix rows in that case. Every other bit pattern,
including a NaN, evaluates both joints. The Switch uniform buffer reserves
space for 256 joints of three 16-byte rows each. Packing stops after the
highest joint ID across all draws sharing that pose, including zero-weight
IDs and unreferenced vertices in each converted stream. The shader computes the joint
address once and uses constant offsets within its 48 bytes. The checks
following the palette still start at byte 12,288.
The depth, d03a and e70e programs finish a zero-weight vertex inside
the branch. They use the positive zero stored at byte 12,296 for the
final add in the original operand order. Tangent programs retain the
shared final add for both branches.
Position, normal and tangent use
the original component order, tiny-value semantics and final addition.
On a cached draw the shader skips source normal and tangent unpacking
as well as the joint transforms. UVs, light inputs, view and cut data
remain live. A pose revision allows repeated lookups to reuse the last
byte comparison. Changing any active byte, recycling a slot or changing
the joint count invalidates that revision. The final Swap snapshot
selects the stream. The 28-byte caster keeps a separate joint history
and can use up to 64 of the 512 vertices before color work, then any
unused budget after it.

While byte-swapping a pose, the uploader records the first two joints
with any coefficient magnitude outside [2⁻⁴⁸, 2¹⁰]. It stores their
indices in X and Y of the trailing uint4, using 256 for a missing index.
The guest read stays at 12 KiB and the uniform allocation at 12,544 bytes.
The 36, 44 and 48 byte layouts omit redundant coefficient checks for
joint indices below Y and different from X. The 28 and 32 byte layouts
keep the single comparison against X. Both joints share the position
input's tiny tests and keep the
W, Z, X, Y sum order. Other joints use the original unmasked position
and full dot products.
A nonzero packed normal or tangent component has magnitude
at least 2^-10, so its products cannot underflow. Higher joint IDs
keep the original arithmetic. Weight tests and blending are unchanged.
The Docker check recomputes the count from the original big-endian bytes.

In one TU3 skinned lighting shader, three ordered comparisons use a
truncated joint ID. The generator verifies its unsigned byte source and
rejects intervening writes before folding those comparisons.

The skinned shadow caster has a separate orthographic projection path.
The worker checks c29 through c32 on each draw. It requires c29.w,
c30.xw and c31.w to be zero or subnormal, and all remaining entries
to be normal and finite. This includes c32.w so adding zero cannot
change a negative zero or quiet a signaling NaN. The shader still
checks each vertex factor and preserves the original sum order.
Other matrices use the original projection. Docker compares the
registers with the actual upload and checks the scalar decision.

For the depth-only skinned strip, the pixel program can only reject
missing joints. The special case requires a single D32_FLOAT_S8_UINT
attachment, one sample, no color writes, no alpha test or alpha to
coverage, the checked orthographic vertex program and all four c30
lanes equal to the unused ID 65535.1f. The interpolated joint ID starts
as a byte plus 0.1, so it cannot match an unused ID. In that case the
pipeline omits the fragment shader while preserving the 28-byte vertex
input, depth comparison, polygon offset and stencil state. Any cut,
missing register or unavailable pipeline keeps the original test.

Geometry and fragment shader generation checks reject any read of the
old fetch descriptors from these native input programs.

Forty-eight of those programs and ten additional instance programs omit
the output at location 7 only when the selected pixel shader has no
input there. The cache generator checks both alpha modes for the primary
and alternate consumers. A shader that uses the shadow coordinates retains
the full vertex program. Positions, light flags and all other outputs
are identical in both programs.

The draw worker can also validate uniform light components once for all
vertices in a draw. Separate versions keep location 7 when shadows
require it. This path requires normal finite xyz values in c71 through
c78, zero or subnormal w in c71 through c74, and a finite normal
specular color in c67 when read. The directional specular power c67.w
must be finite and at least 2⁻¹¹⁹. Instance draws also require
a finite c32.w. The instance and nine mesh profiles that select a
single light intensity before multiplying it by RGB also require
strictly positive normal c75 through c78 RGB values. This preserves
positive zero on tiny inputs. The remaining profiles keep per-channel
selection and allow negative channels.
On the same draw the worker checks the first three
projection rows starting at c21 or c29. The second row's x coefficient
remains dynamic. All other coefficients used by this specialization
must be normal and finite. Selected programs also validate c69.xyz and
the identity transform, its Y column or an upright basis in c4 through c6. The
per-program conditions are shared by the Vulkan and deko3d builds.
The selected shader still applies the Xenos tiny-factor
test to each vertex operand. The direction dot products keep their
original order and the fourth product adds positive zero. A failed
check, missing bank or unavailable pipeline keeps the ordinary shader.
The Docker test checks those register words against the actual upload.
When the generated instructions match, reflection reuses the first
three terms of the dot product and keeps the fourth tiny-factor check.
Three programs also reuse the squared distance from the fog calculation
for specular lighting. The camera's fourth component stays independent.
The generator verifies the operand order and rejects intervening writes.

For the checked shadow and specular programs the logarithm
feeds an exponential, either directly or via a finite normal exponent.
The closest binary32 inputs on each side of one already have an absolute
base-two logarithm above 8×10⁻⁸. Both signs of zero give the same
exponential. This lets the shader omit the tiny-factor test on this
intermediate result. The directional terms also omit the logarithm
clamp. After the ordered maximum with zero, the only exceptional log
values are infinities. Scaling either signed maximum finite value by
the minimum allowed power already puts the exponential outside the
binary32 range, giving the same zero or infinity. Other powers use
the original path. The variance shadow filter keeps its logarithm
clamp, exponent and sample positions.
The four instance and mesh specular terms test the sign of each dot product
together with the magnitude of its power. Positive subnormal dots
still enter the logarithm. The checked positive exponent makes the
fully masked contribution zero for any nonpositive or unordered dot.
Mesh programs with signed colors select zero after multiplication.
If consecutive exponent and color instructions have the same predicate
and leave it unchanged, one branch covers the complete term.
For the two mesh shaders that sample the shadow map conditionally,
one test controls both the sample and the fully lit fallback. The
three-texture shader keeps separate writes to its packed color.

The normal-mapped materials check tiny view components before
normalization and mask the reflection scalar once. Both reflected
dot products still use the original component order. The two detail
diffuse products combine the nonnegative clamp and the tiny test.
When the power in c8.w is finite and at least 2⁻¹¹⁹, both specular
products check the original dot together with its powered magnitude.
Only positive dots contribute, including positive subnormal inputs.
At zero and positive infinity the clamped and unclamped logarithms
lead to the same exponential endpoints.
All other powers use the original program. Each directional specular
intensity and both detail diffuse intensities now share one scalar
tiny-operand test across RGB. The finite light colors can only change
the sign of a masked zero. The next masked multiply consumes that
zero before any sign-sensitive use.

The directional mesh programs use an ordered comparison for the
nonnegative light intensity before the fog calculation. When a color
multiply immediately follows the clamp, one comparison against the
smallest positive normal handles both steps. In the four signed-color
programs each optional diffuse light evaluates its dot, clamp and color
under a single copy of the original predicate. The shader still selects
positive zero after the product for signed colors. Point colors retain the
per-channel mask. The specular logarithm still takes positive subnormals.

On the two normal-mapped character materials the reflection term
checks the dot product once before doubling it. This preserves the
zero result for a subnormal whose double would be normal. The component
checks for the decoded normal and both following dot products stay
in place. The latter treat either sign of zero as positive zero.

Two skinned vertex programs share the branch for directional lights 1
and 2 in the diffuse and specular calculations. Program d03a also shares
the branch for light 3. In c0a0 the last flag resets r0.w before testing
it, so that light keeps its own comparison. The generator checks for
writes to the flags and reads of the scalar temporary across each group.
Light 0 and the point lights keep their own tests.

Four skinned vertex programs normalize a point light direction inside
the existing range test. The distance and comparison still run for
every enabled light. Passing the test proves a finite squared length.
For a zero length the skinned and instanced shaders select the maximum
finite float. Other lengths take the same reciprocal square root, whose
result is already in range. Both attenuation formulas keep the original
color addition order. The generator checks all four translated light
blocks for each program and each attenuation formula.

Nine static vertex programs use the original distance plus a positive
1e-6 bias. The radius test excludes non-finite distances. For a light
inside its radius, the reciprocal and distance squared cannot be tiny.
The shader computes the direction inside this branch and keeps the
component checks on the delta and the active attenuation coefficients.
Vertices outside the light still evaluate the same distance and radius.
Four mesh layouts share the test for six consecutive operations. The
last RGB addition retains a separate test to preserve the selected NaN
when several operands are exceptional.

The deko3d translation removes eight constant zero outputs after the
locations are assigned. All TU3 pixel programs and the rectangle geometry
stage fit locations 0 through 9. The original five instance programs use
locations 0, 5, 7, 8 and 9. Their paired variants use 0, 5, 8 and 9. They are restricted to triangle strips with
pixel shader `1de6b1fa6435a056`. A changed input layout or a nonzero store
to a removed output stops the build.

On deko3d consecutive barriers with no intervening GPU work use plume's merged wait
and retain every requested cache invalidation.
For a color attachment about to be sampled, a previously issued fragment
or full barrier with image invalidation also covers earlier writes on
the same command list. A new attachment write cancels that coverage,
including partial clears and subsequent UI images. The worker still
ends the current draw batch. Copies, depth transitions, readbacks and
read-to-write barriers keep their original ordering. Docker checks
the command positions and still emits each Vulkan layout transition.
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

To cover the two Chapter 1 credit overlays and then enter combat in
the isolated Linux renderer, use a fresh directory and run one game
instance at a time.

```sh
NG2_NX_TEST=chapter NG2_NX_CHECK_CAPTIONS=1 NG2_SKIP_CUTSCENES=1 NG2_DRAW_WORKER=1 \
    bash packaging/switch/host/run-smoke.sh 1800 out/nx/smoke/chapter-credits
```

The driver waits until both captions have appeared and the script
has returned to a single refresh before pressing the skip button.
Only during scenario 9, event 3 may a standalone layer 80 leave the
intermediate render enabled. A pause, another menu layer or a fullscreen
movie still blocks it. The simulation clock, input and actual menu
handling are unchanged. The Linux run tests eligibility. The deadlines
and queue depth still determine how many extra renders actually fit.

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

- For a separate texture validation capture, set `NG2_NX_VALIDATION_DIR`
  to an existing output directory. Only the Linux smoke build writes
  `validation.csv`. Each row records the render frame, logic frame, unlock
  sequence, base address and bytes, mip address and bytes, fetch format,
  top five texture key bits, flags and level count, in decimal. Flags
  from bit 0 to bit 7 indicate stable content, a new unlock stamp, a
  header texture, eligible single-level blocks, reused storage, no host
  texture, a differing hash and an active or pending memory export.
  Validation requests may share a hash. Use the renderer's byte counters
  for actual bytes hashed. Leave the variable unset for timing runs.
- Set `NG2_NX_MESH_DIR` to an existing directory to capture only static
  detail draws using the middle fog interval in the Linux smoke build.
  The columns in `mesh_streams.csv` are present attempt, guest address,
  stream size, stride, base vertex, minimum and maximum index, input
  count, gray lighting selected, last change frame, stable range and
  shared detail sample. The stable range flag checks the current draw.
  Reusing data in a later frame still requires a fresh source check.
- The Linux trace also records `layouts.csv` and `samplers.csv` in the
  first 16 of every 128 logic frames. Each row starts with the logic frame
  and six hexadecimal fetch words. The layout file adds the key, block
  dimensions, texture dimensions, base byte count, mip address, mip byte
  count and level count. The sampler file adds the normal map setting,
  LOD bias override, anisotropy override and resulting sampler index.
  These files cover cache misses throughout the run, including missions.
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
- Both builds embed the upstream pipeline list and add three states recorded
  in Missions 01 and 09 and when skipping the opening in the shop.
  Desktop color and depth formats are translated by name. The current list
  has 328 unique single-sample entries. `NG2 NX pipelines` records the number
  ready at startup and the preload time. Switch startup waits up to eight
  seconds. Docker verification gives the software Vulkan compiler up to
  twenty seconds and still requires all requested pipelines to be ready.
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

### TU3 native paths

The TU3 event interpreter can walk consecutive script records using a
local cursor on ARM64. It writes each new cursor back to the event and
reloads it across control operations. This requires the original caller,
an entry in the active event table and ordinary guest loads. Other
callers and volatile builds use the original interpreter.

The resource lookup at `822F4508` now scans the type-16 section and
its ID table in a single routine. Both scans keep guest order and the
first match wins. A miss still publishes the final guest registers.
The Linux test compares the original routine with the replacement,
including the stack frame, under the name `render-822F4508`.

On ARM64 the generator keeps the registers of selected TU3 leaf
functions in locals until return. It checks the source fingerprint and
rejects calls to other guest functions or SDK imports. Tests reconstruct
each original expression and guest memory access from the generated code.

The ARM64 generator also handles loops that call other recompiled functions.
For the TU3 bodies listed in `REGISTER_GROUPS`, it copies register values
to the PPC context before each child call and reads them back afterward.
An early return publishes the last values. The generator checks the digest
and call count before transforming a body. `native_vmx_test.py` reverses
the generated substitutions and checks the original code byte for byte.

- The Switch hooks handle ordinary SetTexture calls, vertex constant
  uploads and indexed and non-indexed draws. They retain shader binding,
  callbacks, packet bytes and ring accounting. Unbinding, deferred resource
  retirement, split draws and the alternate command format use TU3.
- Each draw takes its fetch mask before D3D clears it. The recorder checks
  a 24-byte descriptor's affected 64-byte blocks and always checks the two
  dynamic stream blocks. A device change resends the entire window.
  Inline draws with data written after BeginVertices rescan all 12
  fetch blocks and use the same register ranges as an ordinary draw.
  Both use snapshots for index headers, declarations and surfaces.
  Replay installs the snapshot pointers before drawing, so the recorder
  can omit the two blocks containing the original guest pointers.
  The producer builds each pending record in a private buffer
  until the vertices are ready. Clears, resolves and swaps retain the
  full register scan.
- The replay worker converts changed blocks to host order once, uploads
  consecutive constant registers together and indexes declarations by
  semantic and channel. Live strides and palette addresses are read again
  for each draw. Identical late palette copies can share one registration
  within a frame. The snapshot is still taken at the end of that frame.
- Frame submission, consumption and vblank use separate condition variables.
  Each waiter checks the corresponding guest words under the event mutex.
  The render thread checks for quit after 1 ms during handoff or 4 ms
  during vblank. The main thread starts at 1 ms and doubles the fallback
  timeout up to 16 ms while waiting for the same frame. Renderer
  notification wakes it immediately. Only an observed zero releases it.
- AArch64 uses NEON for sphere visibility, vector accumulation and
  64-byte pose reads. The local build also lowers independent VMX dot
  products and multiply/adds in two visibility tests, two scene transforms
  and six part, cloth, twist and spring routines. The segment test shares
  local registers with the two visibility callers. Two point transforms
  skip guest stack temporaries when all operands are aligned. The generated
  game files stay unchanged.
- The TU3 point stream tests zero-centered spheres against the current
  view before building their orientation. Only a strict rejection can
  bypass the transform, and only inside an active run with a following
  active record. The first active element supplies the view and radius.
  Edge cases, stream writes and full-buffer exits follow TU3. Each pass
  reads the live table again, including objects created between passes.
  The host comparison run checks rejected objects with the original code.
- The material setters keep PPC registers local across calls up to the
  device upload. They publish and reload the registers at that boundary.
  Nine common D3D state setters can run inline when both the live device
  callback address and its dispatch table entry still match TU3 and the
  device's first 16 KiB lie below the physical aliases. Direct device
  writes then need no asset page marks. Writes through loaded pointers
  retain their marks. Other callbacks see the full register bank.
  State tracking, restoration order
  and dirty masks remain live even on repeated values. The four VS reset
  rows reuse one broadcast, with a separate flag and mask write per row.
  The host can verify the setter leaves and the reset against TU3.
  The draw worker looks up the register bank once per draw. With static
  verification enabled the host checks each direct register read against
  the normal lookup.
- Six TU3 effect transforms share a lazy 512-entry cache on each calling
  thread. Each lookup checks the callback and every input vector by value.
  The cache holds only the world matrix. Camera, color, lifetime and
  draw lists stay live. The particle paths also accept the E0 heap via
  the guest address translator when the other range is in ordinary memory.
- NEON transforms the emitter attachment point and updates the common
  192-byte particle state. The native update handles delay, motion,
  rotation, scale and linear or quadratic opacity ramps. Sine ramps go
  back to TU3 before the first write. TU3 still controls emission, random
  numbers, collisions and removal. For particles with zero velocity
  and zero rates, a per-thread table records exact fixed points of
  the six transform vectors. All 96 bytes, drag and time inputs must
  match before reusing one. Tint, age, delay and opacity remain live.
- TU3 heap copies of at least 32 bytes and fills of at least 16 bytes use
  the host C library on ordinary virtual heaps. Overlapping copies and
  special mappings keep the guest routines.
- XAudio2 uses NEON for the 256-sample delay and three-tap stereo mix.
  Both keep the previous block's output sample, ring position updates
  and multiply-add rounding. Short dependent delays and aliased
  buffers keep the guest path. The comparison run checks every output byte
  and the complete effect state against TU3.

For a comparison run use
`NG2_NX_VERIFY_STATIC=1 NG2_SKIP_CUTSCENES=0 bash packaging/switch/smoke.sh chapter 3900`.
The checks cover actual draw packets, texture and constant writes, fetch
state, replay data, pose reads and arithmetic results. Side-effecting guest
operations run once. The comparison path checks the native result against
those operations. Always repeat the chapter test with the comparison
variable unset to exercise native writes and measure CPU time. A separate
Linux run with `NG2_NX_NATIVE=0` selects the guest implementations for
diagnosis. Neither variable is present in the NRO.

### Buffer reuse and checks

Mission Mode loading (TU3 scenarios 58 through 108) can prepare selected BC textures until the
first live HUD. Array prefixes use texture dimensions, formats and
relative page distances. Unknown packs load on demand. A prepared image
still has to pass the live key and content checks. Only the two missions
with measured early waves use the previous enemy and effect hints. Other
scenarios limit uploads to common equipment and confirmed scenery. A
24-descriptor prefix separates scenery from a large similar effect pack.
The scheduler does not use guest addresses or a mission-specific file list.
With `perf.flag`,
`NG2 NX mission pack` reports work completed and consumed by the first
HUD. The loader skips long runs unused by the starting camera. Ready
entries survive the next 24 swaps to cover enemy spawns. The mission
loader stops accepting work at the HUD. The later texture summary includes
hits during cleanup.

Room changes and scenario loads can separately queue relocated BC
descriptors, including packs outside the upload profiles. During loading
a candidate base level must start or end within eight pages of a confirmed
image boundary in the same scenario. This prevents a single large pack
from filling the cache before other resources arrive. Live room hints
can arrive independently of those boundaries. The game drops hints on
contention. Ordinary hints start before 11 ms of worker time with no
pending readback in the current slot. The cache normally holds 48 images
and 3 MiB for up to 180 displayed frames after the latest hint.

In the overlapping renderer, eight or more queued live relocations
enable a longer window for the current scenario. The draw worker handles
these after submission, required readbacks and release of the swap caller.
Only the CPU byte swap and tile conversion run ahead. The cache can then
hold up to 384 images and 16 MiB for 5,400 displayed frames after the
latest hint. Both paths examine up to six descriptors and convert at most
one candidate of up to 128 KiB per swap. A job exceeding 250 microseconds
pauses preparation for 60 displayed frames. The draw checks the live
layout and content before uploading. Scenario changes invalidate snapshots.
Normal image creation handles misses, inaccessible pages and changed
content. With profiling enabled, `NG2 NX room` reports the worker time,
peak job time, retained bytes, reused bytes and cooldowns.
Separately, the loader can retain up to 64 already uploaded BC images
within 6 MiB for up to 1,800 displayed frames. A live key and content
match is required. Shadow images keep their own lifetime.

BC1 and BC3 assets with an 8 KiB base level can use the same page
checks as larger textures. Each mip range must also be page aligned.
Writes through any of the three guest aliases invalidate the proof.
The hash worker keeps its 16 KiB threshold. The Linux test compares the
full content hash on reuse and counts these checks as
`resident-small-texture`.

A small directory caches stable texture map nodes. Every hit requires
all six fetch words to match and still follows the normal invalidation
and content checks. Stable BC1 and BC3 views may skip layout work between
checks. A content hash for a single-level block can cover another view
only within the same frame, unlock generation and resolve epoch, with
the exact same byte range. The binding table can retain immutable
samplers across frames. Image descriptors are looked up again on each
new frame or unlock. A frame-local page map filters late copies before
checking exact byte overlap for native vertices and fullscreen draws.

Large geometry buffers and mipmapped block-compressed textures that stay in
use for consecutive logic frames can enter the renderer's existing four-
and eight-frame check cycles earlier. For eligible BC images, the first
checked upload counts towards nine consecutive observations. A matching
loading snapshot and first live check can qualify the image immediately.
A gap restarts the warm-up period.
A detected change or unlock disables early reuse for that cache entry.
Inline vertices, late bone matrices and UI updates keep their normal checks.
An unannounced in-place write can still be visible a few frames late.

The Switch shadow compares data in place across its backing pages. During
the opening, many materials bind the same primary vertex stream (slot 95).
For streams of at least 64 KiB a full same-frame comparison can qualify
the third and subsequent binds for reuse. Each reuse checks the write
stamps on all overlapping 4 KiB pages. The worker also records the latest
write in each group of 16 pages. Ranges of five pages or more can pass
when all their groups are clean. A newer group stamp always falls back
to checking the original pages, including partially covered groups.
Memory exports, dynamic streams
and previously rewritten buffers disable this shortcut. An unreported
guest write between binds can escape those stamps, so the Linux verification
run also compares every such bind against live guest memory.

End-of-frame checks count stable visits to each vertex range. After a
second without changes the normal interval is eight visits. A verified
pack stream can be checked one visit early when doing so reduces the
larger of the current and predicted next check loads by more than
128 KiB. This is limited to two streams per frame and fifteen ordinary
checks must follow before that stream can move again. The prediction
only considers ranges visible now. Dynamic data, late copies and staged
uploads retain their checks.

Set `NG2_NX_VERIFY_STATIC=1` for a full Docker chapter run to compare the
extra reused ranges against guest memory. The render thread also checks
the 1,760-byte shared constant block against its hash at enqueue time.
Instance draws exclude the region updated at Swap. The worker separately
checks the uploaded visibility and transform bits against the matrix
snapshot. The test stops on stale data and requires the queued draw, geometry,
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
On Switch each read contained in one backing allocation uses one mapping
lock for the permission check and the shadow lookup. Every covered page
must be read-only. Spans crossing a backing boundary use the original
continuity checks. No mapping pointer survives the read.
With the SDK's xxHash 0.8.3, large resolves feed the initial 4 KiB and
the 64 intermediate spans directly to the XXH3 accumulator in their original
order. The streaming API finishes the last 4 KiB. Other library versions
use the streaming API throughout. `resolve_hash_test.cpp` compares the
hash and all 66 reads for distinct, potentially unaligned spans. In Docker
`NG2_NX_VERIFY_STATIC=1` also checks the direct path against the original
streaming calculation during rendering. When all 66 samples have aliases
and the last digest matched a zero-filled sample, the worker checks every
current byte across those mappings. Any nonzero sample takes the original
hash path. The same comparison with the streaming result covers both cases.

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
`ng2-runtime/logs/` and `ng2-runtime/userdata/`. In menus A confirms and B
returns. X (top) opens Techniques and Y (left) shows weapon Details. In play
the four buttons follow the Xbox layout by position. Type A maps Y to Quick
Attack, X to Strong Attack, B to Jump and A to Projectile Weapon. Y+B performs
Wind Run and X+A casts Ninpo. Type B and the shoulder layouts still follow
the game's Controller Settings. Plus maps to Start, Minus opens in-game
options, and ZL blocks by default.
Set the test clocks externally.

The title's Recomp Settings entry replaces Marketplace. In-game, use Minus
then X. A toggles Show FPS and B returns. The counter averages successful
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

### Inspect resource reuse

With `perf.flag`, `NG2 NX assets` reports batches of 32 attempts with
resource activity. Each `attempt_bytes` entry gives the attempt number,
then vertex, texture and index bytes that skipped a repeated content check.
Older logs omit the final field. The new `resident_index_bytes` counter is
already included in both `index_probe_bytes` and `index_reused_bytes`.
Subtract it from the latter to count verified index hits that reread the data.
`verify_bytes` and `dirty_bytes` cover the entire batch. The first counts
ranges selected for a full comparison. The second counts ranges that
lost their reuse proof. Each range can be counted more than once.
These counters measure CPU read traffic. Use the submission and present
timelines below to check whether a reduction affects frame time.

Page tracking remains active with logging disabled. The Switch build
and the Docker smoke build instrument copies of the generated partitions.
Only tagged, stable resources with a matching content check qualify.
A gap in visibility resets the consecutive-use count. A returning asset
can still reuse an existing check if the load, ranges and content match
and all relevant pages remain clean. The address determines the first
recheck slot so that assets loaded together spread their work over time.
Later full checks retain the 32-frame vertex and 64-frame texture windows.
A write through any physical memory view invalidates the affected pages.
The Docker mission test with `NG2_NX_VERIFY_STATIC=1` compares reused
vertices and 16-bit indices with their upload shadows and rechecks texture
contents. Index hits require the same allocation, draw slice, load and upload
generation. The first matching draw compares every byte. A write forces
comparison again, and the worker renews a clean proof after 16 logic frames.

### Inspect one frame

To check the slowest present interval in a recorded fight, use the actual
first and last attempt numbers from that Switch launch. For example,
`python3 packaging/switch/frame_timeline.py ng2_001.log --first 38048 --last 40793 --minimum-fps 55`
requires every interval in that range to be at most 18,181,818 ns. The first
interval counts too. Missing, filtered or discontinuous attempts invalidate
the check. Add `--check` to require complete CPU and GPU breakdowns as well.
For each timeline, the command also reports the uninterrupted run with the
largest total time over budget. Short intervals and missing samples end a
run. Only the present intervals determine the FPS result. CPU submission
cycles and GPU main lists overlap and cannot be added together.
Present intervals measure the game's calls returning from presentation.
They do not identify individual panel refreshes.

From 0.1.221 the same `perf.flag` enables a per-frame timeline in the game
log. No other flag is needed. Start recording before the slow area and
keep playing for a few seconds after leaving it so pending GPU slots and
log batches retire. Save every rotated part from that launch. Each file
can grow to 32 MiB while profiling. The SDK profile is optional for this
report.

```sh
python3 -B packaging/switch/frame_timeline.py ng2_001.log --html frames.html --csv frames.csv
python3 -B packaging/switch/frame_timeline.py ng2_001.1.log ng2_001.log \
    --first 34017 --last 34432 --html section.html --csv section.csv
```

Use the first command for a single file. For a rotated session give all
parts in chronological order, oldest first. Replace the example range
with inclusive swap attempt numbers from this run. Open the HTML locally,
click the graph, type a swap attempt or use the arrow keys. Each graph
column keeps its longest interval. The CSV keeps raw values in ns or µs
as indicated by the suffix. `--gameplay` and `--scenario` are optional
filters. `--check` fails if a selected frame lacks required timing data.
The first cycle or trailing batches may be incomplete. The report keeps
those presentation intervals and marks uncovered time explicitly.

- `gap_ns` measures the time between two successful application present
  returns. The `delivery_` fields partition that interval. Panel scanout
  is unavailable.
- Starting with 0.1.229, Switch `delivery` rows append the kickoff count
  and duration, then the window queue count and duration in nanoseconds.
  With `perf.flag`, the renderer reads the SDK's existing process counters
  around present. A single matching pair yields `present_kickoff_ns`,
  `present_window_ns` and `present_other_ns` inside `delivery_present_ns`.
  These are elapsed call times including waits. They cannot distinguish
  driver execution from preemption or prove GPU saturation. Ambiguous
  counts or overlapping durations leave that subdivision blank.
- `cpu_cycle_ns` spans successive main submissions. Its `cycle_` fields
  include waiting and are clipped to that cycle. Thread CPU samples and
  nested timers use their own boundaries and can overlap.
- `gpu_cycle_ns` is the interval between consecutive main list completions.
  It equals `gpu_between_ns` plus `gpu_main_ns`. The `gap_` and `main_`
  durations subdivide those terms. Neither cycle is added to `gap_ns`.
- `dispatch v1` records the attempt, transfer flag, acquisition start and
  end, start of the device clock read, device timestamp, first submit,
  driver return, first queue front timestamp, prologue begin and end,
  main queue front timestamp, and render enqueue and dequeue times.
  `delivery` records the attempt, present call start and end, and pacing
  duration. `route` records the observed logic tick, stage and player XYZ
  during gameplay. The `kick` and `picture` records now cover gameplay too.
- Switch samples the GPU clock inside a CPU time bracket on each submit.
  Only the part definitely preceding submission is assigned to
  `gap_before_submit_ns`. The `pre_` fields show which CPU phases overlap
  that portion under all allowed clock offsets. Waiting can be part of a
  phase. The analyzer keeps the clock uncertainty, submission to queue
  front, front to execution markers, transfer commands including barriers,
  and time up to the main list separate. Queue markers can overlap the
  previous list. Missing or inconsistent samples leave an unknown interval.
  Docker exercises the joins and copy markers with Vulkan. Its software
  driver cannot validate the Switch clock or queue front.

### Other frame reports

On a local copy of the log, run `python3 packaging/switch/fps.py ng2_001.log`.
It reports the scene average, the slowest reporting window and the rate
corresponding to the longest individual interval. Keep the game at 60 Hz.

For Mission 09, select the Coliseum in Mission Mode, play through the busy
part of the fight and keep the complete log. Run
`python3 packaging/switch/mission09.py ng2_001.log --check`. Add
`--build <calibration-id>` to require a specific package. The check selects
all gameplay intervals in scenario 61 from the per-frame rows, including
slow frames and mixed reporting windows. The minimum rate is the reciprocal
of the longest interval. A Switch capture passes only if every interval
is at most 1/60 second, every gameplay submission has a full TU3 scene
decision and the capture has no failed or keep-alive presents.
The integer cutoff is 16,666,666 ns. The average
uses the total count divided by total elapsed time. Docker runs provide
workload and diagnostic coverage only. The report covers the recorded
portion of the fight.
Use `--csv mission09.csv` to export all the selected intervals to a new
file. Empty GPU columns mean timestamps were unavailable.
The report separates intervals below 700 draws from those at or above
700. Each group shows mean frame interval, per-thread CPU time and available
GPU samples with coverage counts. The CPU and GPU work can overlap. Only
the full set of gameplay intervals determines the minimum and average.

The adjacent-attempt report compares a heavy submission after at most
100 draws with a heavy submission after another heavy submission. In the
original Switch log the two clusters were separated by a gap from 68 to
301 draws. The report counts all intervals of at least 50 ms and shows how
many immediately followed the low-draw cluster. Missing attempts and
discontinuous ticks break a pair. This grouping cannot establish whether
the game intentionally changed its rendering workload.

TU3's render thread calls `822F2420` at `822F196C`. Its time-based
decision can suppress scene work and issue a blit from the previous
front buffer at `822F2020`. This still increments the normal Swap count.
The Switch path clears that fallback and its one-frame latch while
preserving the separate transition branch at `822F19B8`, the vblank
counter, logic updates and input sampling. With `perf.flag`, the producer
records the decision and checks the final control word before queueing
the swap. Calibration rows with `scene_policy=full` carry `tu3_scene`.

| Value | Observation |
| --- | --- |
| 0 | No render-thread decision available |
| 1 | Normal scene path |
| 2 | Adaptive fallback requested and full scene restored |
| 3 | Control word still set at Swap |

TU3 also fades its shadow map to zero after sustained slow ticks.
At the main loop call to `82333C20`, the Switch path lets TU3 update
the slot and resets only the timing counter when it reaches 20 at full
strength. The normal test for casters in `82333DC8`, cutscene flags,
map selection and the two filter passes are unchanged. With `perf.flag`,
look for `shadow_policy=steady` and `shadow timing fade prevented`. The
latter logs the first intervention and subsequent powers of two. This
can increase GPU work compared with earlier builds during prolonged
slowdowns. CPU projections reject groups with different shadow policies.

Older captures remain readable. Captures without a scene policy have
unknown scene decisions.
CPU projections require a common scene policy across the hardware
capture and both Docker groups. A cost ratio cannot restore work that
was never submitted in an older run.

The per-attempt `fence_us` snapshot precedes the end-of-Swap readback.
Readback waits therefore have their own timing and source attempt.
Keep these durations separate, since both can overlap other work.
When mesh counters are present, the analyzer checks the lengths and
instance counts of every complete 32-attempt gameplay window.

The Mission 09 report also separates the first 126 contiguous combat
intervals for comparison with the 0.1.123 recording. It never joins
intervals across a menu or counts a partial batch as a full sample.
Validation and handoff totals include only the complete 32-attempt
groups within each range. Handoff stages use early releases as their
denominator. Job timestamps are per attempt, with missing events
excluded from age medians. These times overlap other CPU and GPU work.
The full run and the strict 60 FPS check still include every combat
interval.

To estimate the CPU contribution, collect comparable Mission 09 runs in
Docker with native verification disabled and `NG2_NX_TRACE_DIR` unset.
The analyzer warns about nonempty host trace files beside a capture.
Layout and sampler tracing can add work even when verification is off.
Use a baseline from the same
build as the Switch capture. Repeat either option for multiple runs.

```sh
python3 packaging/switch/mission09.py ng2_001.log \
  --baseline old/ng2.log --candidate new/ng2.log --csv projection.csv
```

The projection scales CPU work only. Unmatched intervals keep their
measured duration. The output separates matching draw signatures from
similar draw and vertex counts. With multiple runs on a side, the extra
rows omit each Docker launch in command-line order to show how the choice
of runs affects coverage, average and worst interval. Every row keeps the
complete Switch sample. The CSV always uses all runs.
`zero_cpu_ns` retains delays that CPU scaling cannot
remove under this model. `over_budget_ns` gives each estimated interval's
excess over the exact integer cutoff. The Switch GPU, fence and queue
timings can change together. Only the measured input is used by `--check`.

- `NG2 NX pipeline` groups 32 swaps by attempt number. It separates slot
  retirement from end-of-swap readbacks, including time spent waiting on
  each GPU fence. It counts early producer releases, grouped and in-order
  copies and reuse of vertex and pixel uniform buffers. `fetch_hits` counts
  texture descriptor hits out of `fetches`. A resolve can change a descriptor
  while its sampler remains usable, so `sampler_hits` is an independent count.
  `sampler_queries` counts requests that still need a sampler after this
  check. Of those, `sampler_shared` records exact matches across texture
  bindings. Each hit reuses a successfully created descriptor with matching
  clamp, filter, LOD, base presence, smoothing and anisotropy inputs.
  `layout_hits` out of `layout_queries` counts exact six-word fetch matches
  that reuse the texture byte ranges. Content hashing, unlock stamps,
  resolve lookups and texture replacement keep their existing schedules.
  A replacement always computes the complete mip layout before uploading.
  `shader_hits` out of `shader_queries` counts nonzero guest object lookups
  served from the 128-slot cache. Recreating an object replaces its slot.
  `shader_reused` out of `shader_requests` counts successful host shader
  handles already held by the guest object. Failed creations are retried.
  The per-object skin profile still checks the bound pixel shader on each draw.
  `binding_reuses` counts how many of `game_draws` kept the previous viewport,
  scissor and four descriptor sets. Only immediately consecutive queued game
  draws with identical viewport bits, rectangles and viewport count qualify.
  A descriptor write, internal pass or any other queued operation breaks the
  sequence. Every draw retains its own pipeline selection, constants, texture
  indices and geometry.
  `shared_compact` counts the subset of `shared_uploads` whose Switch UBO
  writes cover 176 of 1,760 bytes. Plume gets texture and sampler words
  from its CPU snapshot. Host Vulkan also needs those 640 bytes in the UBO.
  Draws using only texture slot zero can reuse a snapshot from the same
  frame when the descriptor and sampler indices match and 1D aliases 2D.
  A collision leaves queued snapshots intact. The host test compares all
  640 bytes on every such draw, including inactive slots.
  The cache build checks raw fetch slots, generated GLSL and alpha variants.
  Declared fetches and instanced draws keep the full copy. `shared_reuse`
  counts requests served by an existing upload within the frame. These
  are excluded from `shared_uploads`. The renderer checks each live
  uniform range against the original upload, bit for bit. On Switch a
  texture change can use a fresh CPU descriptor snapshot with the same
  GPU constants. A hardware vertex input and its separate pose binding
  have no dependency on the raw fetch descriptors. The next raw draw
  still checks all seven descriptors against the original snapshot.
  ARM64 checks the eight boolean words first. When they agree, a
  second NEON reduction checks the remaining live bytes, including
  the seven fetch descriptors only if the shader reads them.
  The draw worker compares two CPU buffers and never reads the uncached
  GPU upload on the console. Each buffer tracks the texture slots its
  last draw could have modified, including the menu palette. Only those
  slots need resetting. The worker reads textures directly from its
  decoded bank. Compact draws copy vertex slots 89 through 95 and all
  boolean words. The host comparison checks descriptor defaults and
  verifies the lifetime of all queued uploads.
  `uniform_subset_vs`
  and `uniform_subset_ps` count cross-shader hits within `reuse_vs` and
  `reuse_ps`. All requested registers must be present and unchanged in
  the same stage and register bank since the last upload.
  `packed_colors` counts new pixel uploads that placed the 16-byte color
  parameter at register c20 in the current draw's fresh vertex range.
  Two verified pixel programs use only c20, and the two compatible
  vertex programs never read it. Both bind the same address with the
  original offsets and sizes. The stage caches keep independent masks,
  and a cache hit never grants permission to modify the old range. Each
  match saves 3,584 bytes of reserved upload space. The color itself
  still takes one 16-byte write.
  `material_draws` counts selections between the original pixel program
  and a precompiled variant for 15 TU3 materials. The variants include
  eleven pixel programs for static or skinned geometry and four for
  the other strips or instances. One instance material can also draw
  static meshes. A separate strip material handles the full-screen fade. `material_hits` counts draws where
  pixel booleans 0 and 1 are both clear. In this case the shadow sample
  feeds a guaranteed zero product and the guest disables its texture
  alpha cut. Other flag patterns select the original program. All paths
  retain the pipeline alpha test and live sampler assignments. Four
  consecutive body-part cuts sharing one predicate use a single discard
  after the same four ordered comparisons. The counters describe draw
  calls and cannot measure fragment work.
  Four static or skinned materials receive a zero opacity contribution
  from TEXCOORD5.w. The build checks every paired geometry variant before
  folding that input. The base texture still controls opacity, and the
  shader keeps the detail color, original addition and alpha test.
  Seven pixel programs issue independent texture reads together. The
  compiler checks the sampler slots and unmodified input coordinates
  and keeps each read inside its original straight-line block. One
  material issues its specular read later to limit register usage.
  `lighting_hits` out of `lighting_draws` counts the draws using a preloaded
  vertex variant within thirteen original pairs and four additional
  pixel shader matches. `lighting_used` and
  `lighting_inputs` weight these draws by input count, including repeated
  indices. One variant keeps the first two light flags dynamic with the
  last two off. The other requires the first three on and keeps the fourth
  dynamic. `lighting_three` and `lighting_three_inputs` count the second
  variant within the totals. Both variants require a triangle strip and
  omit only constant zero outputs unused by both fragment variants.
  On bounded detail meshes using shared UVs and middle fog, a full
  mesh or strip bound can prove a light is outside the entire draw.
  When one or two lights remain, including a higher slot, compatible
  material programs can consume their position, color and attenuation
  in the original slot order. Shared rows 96 through 101 hold those
  values with a disabled second slot for a single remapped light.
  Only the draw's private flags change. The original shader constants
  and pixel shader stay intact. `packed_lights` counts remapped index
  inputs and `packed_single` counts the one-light subset. `pair_writes`
  and `pair_reuses` also include draws already using the low slots.
  For static and skinned meshes the directional version checks each
  enabled point-light slot in the live mask. A normal squared-distance
  coefficient and a zero or subnormal linear coefficient let it replace
  the second product with +0 at its original position in the sum.
  The full curve retains both products. With a valid light basis,
  `point_checks` counts mesh draws that also test the active radii,
  RGB colors and attenuation coefficients. `reused_points` counts the
  subset that reused a check for the same mask and register contents.
  Writes invalidate the affected checks. `point_bounded` counts
  draws with the checked values and absolute Y and Z light coordinates
  in [2^-16, 2^16], allowing positive zero for colors and the linear
  coefficient. Subtracting either coordinate from a binary32 value
  then yields zero or a magnitude of at least 2^-40 for finite inputs.
  Inside the radius the attenuation denominator has a finite, normal
  reciprocal. The bounded curve multiplies squared distance and
  distance by their original coefficients in order. When the square
  is subnormal, even the largest allowed coefficients leave both
  products too small to change the sum with the constant term.
  A static strip may also use a negative linear term in a·d² + b·d + c
  when the absolute coefficients pass the range checks, a and c are
  positive and b² ≤ 2ac. This keeps the denominator at least c/2 before
  rounding. The check leaves the sign of b in the shader unchanged.
  For static meshes, the positive distance bias bounds
  the inverse distance and packed normals are finite. The ZXY dot
  product checks the X direction after scaling. On Switch, the vertex
  multiply flushes tiny inputs to signed zero and the dot product
  restores positive zero. The build checks the GM107 multiply flags.
  The portable shader keeps both checks. The other two bounded lanes
  are zero or normal. Without the position bounds the dot product
  still checks all three scaled lanes inside the radius. The resulting
  intensity is checked once before applying all three color channels.
  For skinned models each bounded light checks positive intensity
  and retains the individual zero color channels. Two skinned programs
  also reuse a masked normal across the four range tests. The tangent
  programs retain the original dot products and component masks. A failed
  bounds check uses the directional or general geometry program for the draw.
  The directional static mesh programs keep all three direction tests
  for unrestricted point lights. They can still use packed normals
  directly for diffuse lighting and identity transforms. The identity
  programs normalize the packed Y component with a finite scale even
  for the zero vector, keeping the WZXY sum and the RGB mask. The build
  verifies the normal register remains unchanged through those reads.
  The 7769 and d7a4 programs require all three rows of c4 through
  c6 to pass the identity test too. The d7a4 shader keeps its ZXY input
  order and the full per-channel ambient test. The cf9d and 628d programs
  accept rotations around Y. Their XZ coefficients remain dynamic, and
  the worker verifies the other eight coefficients before each draw.
  Where specular lighting reuses a packed normal, the reflection still
  tests the eye dot product for tiny values before doubling it. The
  builder checks that the normal survives the fog calculation unchanged.
  When a packed mesh projects a shadow, the worker checks c150.xyz for
  zero or magnitudes from 2^-48 to 2^10. The vertex shader can then
  multiply the packed normal by the shadow direction directly. It keeps
  the ZXY reduction and positive zero on cancellation. Paired programs
  and draws without projected shadows skip the check.
  For repeated dot products the vertex shader checks tiny normal or
  reflection components once per vector. All four light directions,
  ordered comparisons, color sums and specular powers are preserved.
  For diffuse lighting, the tangent-space programs 7d7b and c0a0 reuse
  the first light's three tiny-component tests. Each light still masks
  its product after multiplication, preserving the texture coordinate
  calculations that also use the tangent basis.
  Two normal-map programs also use the checked directional vectors for
  the tangent basis. Light range, shadow coordinates and all active
  color contributions are preserved.
  These lighting and hardware instance variants copy a register directly
  to a final color or texture coordinate when both MAX operands select
  the same lanes of the same register. The generator checks that the
  shader never reads these outputs. A duplicate read of the same
  ambient alpha component also becomes a move. Position and intermediate
  register MAX instructions stay intact. Repeated squares keep their
  original addition order and mixed products keep the Xenos zero rule.
  The renderer uses the original program on other flags, byte order,
  topology or an unavailable variant. These counters describe work
  submitted to the GPU and carry no timing information.
  `readback_copies` and `readback_groups` count grouped copies and batches.
  `readback_cuts` counts waits covered by a marker and `readback_early`
  counts successful waits on the shorter deko3d fence. `instance_indices`,
  `instance_eligible` and `instance_used` count the shader's index traffic,
  matching inputs and actual variant use. `instance_templates` counts the
  uploaded 16-bit template indices and `hardware_instances` counts all
  instances in those draws. These counters describe input traffic only.
  An optional instance program shares the squared camera distance
  between fog and reflection. It requires a unit camera W, negative
  near distance, validated fog ramps and a black far color. Other
  values keep the original directional program. The active point
  lights must also meet the mesh bounds for the radius, Y and Z
  coordinates, RGB and attenuation. This lets each instance share the
  same draw-level checks. With zero linear attenuation, a subnormal
  squared distance contributes less than 2⁻¹¹⁰ before the addition
  of a constant of at least 2⁻¹⁶. That sum rounds to the constant.
  A positive bounded linear term uses the complete polynomial with
  the same distance reuse. All paths use the same pixel shader,
  shadow policy and visibility decisions. Of the input indices on
  directionally lit instances, `instance_points` counts those with active
  point lights and `instance_curve` counts the subset that used the
  shared distance with complete attenuation.
  On validated fog draws the near interval scales its color directly.
  The middle and far calculations run on the other branch. Both original
  thresholds are strict, including at the end of the middle interval.
  The middle ramp computes the distance weight once for color and
  opacity when the second slope is between 2^-26 and 2^32 inclusive.
  This makes the middle weight finite and either zero or normal.
  Other slopes use the original fog arithmetic.
  A negative middle color retains the general path.
  Twenty middle fog programs share the RGB difference between
  c46 and c45 and the opacity difference between one and c43.w.
  These four subtractions use round-to-nearest and the validated
  fog inputs. Other rounding modes keep the general program.
  A fresh shared upload writes the result to row 104 (16 bytes).
  The version of these four inputs participates in reuse checks.
  `fog_writes` counts these writes and `fog_reuses` counts draws
  that use the same upload again. Distance, slope and the order of
  the final multiply and add stay unchanged for each vertex.
  Static and skinned meshes can also simplify the fog ramps after
  validating c43 through c46. They retain their own distance and
  light calculations. The full shadow paths for 63db and 7769 keep
  the original fog code to avoid higher register use on Maxwell.
  For a bounded static detail mesh with identical UV pairs, the
  `gray_inputs` counter tracks a subset of `middle_uv_inputs`.
  The shared UV programs pass the first pair through directly. Their
  existing input check excludes non-finite half values and negative
  zero, so taking the maximum of the pair with itself has no effect.
  The second texture coordinate and all sampler choices stay independent.
  A static detail stream can keep a native 24-byte copy of the indexed
  subrange. The decoder swaps four 32-bit words and four 16-bit lanes
  and drops the redundant final UV pair. The original index stream,
  restart positions and drawing order stay intact. The 6 MiB cache is
  allocated on reuse. It converts up to 2,688 vertices (63 KiB) per
  frame and pins completed ranges until every referencing frame retires.
  Incomplete, changed or unavailable ranges use the original 28-byte
  input. `native_uv_inputs` counts indices drawn from the converted
  buffer, `native_uv_draws` counts those draws, and `native_uv_written`
  also includes bytes written toward incomplete subranges.
  The fog interval test uses the nearest point on the enclosing box
  when no single axis proves separation. It keeps the 1/32 distance
  margin and the far bound on all three axes. Draws crossing a fog
  transition continue to select the interval per vertex.
  Each of c68 and c69 must have three bit-identical finite RGB lanes.
  The absolute values of c68.x and the three enabled light directions
  in c71–73 must be between 2^-48 and 65,536 per component. The absolute
  value of c69.x must be at most 65,536. These checks allow Maxwell to
  use a zero clamp for diffuse light. The paired program also clamps
  the reflection dot before the logarithm for positive finite powers.
  A failed check keeps the original middle fog lighting calculation.
  The packed normals also have to be nonzero and avoid the most
  negative signed value in each component. This lets the shader
  compute the initial ambient term once and broadcast it. Directional
  and point lights continue to use their individual RGB channels.
  With or without shadows, a second instance check tests the last
  active point light (the final two with four lights). Only when every
  RGB channel on those lights is zero or subnormal does the vertex
  shader fold their zero products. The camera, radius tests, other
  lights and final additions remain in the original order. The linear
  coefficient check then covers only the surviving lights.
  The shadow variant still sends the full shadow coordinates. For the
  eligible index count `tail_inputs`, `tail_used` counts indices drawn
  with these programs and `tail_shadow` counts the shadowed subset.
  These are input indices, including repeated references to a vertex.
  The five instance flag sets all enable four directional lights.
  When the direction and color registers pass validation, the vertex
  shader prepares the normal and reflection vector once. Each diffuse
  dot uses one ordered comparison against the smallest positive normal
  before multiplying by positive RGB. The point lights use the same
  threshold inside each radius test and retain their per-channel mask.
  The shader tests the Z coordinate once for the first projection add. Later
  projection terms keep their component tests. The specular dot
  preserves every positive input to the logarithm, including subnormals.
  The per-light powers, channel order and accumulation order are unchanged.
  `matrix_bound_bytes` and `matrix_copy_bytes` compare the declared matrix
  ranges to the uploaded prefixes. Cached ranges in older builds may not
  have required a copy. `mesh_draws` counts local instance meshes.
  `mesh_copy_bytes` measures their new uploads before padding and
  `mesh_reused_bytes` counts bytes served by pinned mesh buffers. Each
  draw still uses its own projection, matrices and lighting.
  `tested_instances` and `hidden_instances` count
  the bounds tests and the instances wholly outside the frustum.
  `hidden_indices` counts their template entries including restarts.
  `indirect_draws` counts large validated instance draws. Their indirect
  commands omit `compacted_instances` and `compacted_indices` from the GPU
  input, preserving the original order. An entirely clipped batch retains
  one masked instance so the original draw command remains in place.
  Actual vertex invocations and GPU time require separate measurements.
- `NG2 NX strip_blocks` counts eligible fixed-position strips, input indices,
  bounds built and blocks tested. `reduced` includes the fully clipped
  subset counted by `omitted`. `saved` measures net index savings after
  restoring strip winding and restart boundaries. `uploaded_bytes` counts new packed
  streams before alignment. A repeated mask can reuse the pinned output
  after a fresh visibility test. Groups of eight blocks share a parent
  bound. Fully inside parents keep every index. Intersecting groups
  still test children individually. Each rendered frame allows up to 32
  new block bounds and 1,536 tests. Any untested region stays visible.
  An unchanged matrix, viewport adjustment, index allocation and
  vertex generation allow the previous mask to be used again.
- `NG2 NX scenery` records materials skipped before texture lookup
  (`early`), blocks excluded by a parent (`parent`), mask decisions
  reused (`reused`), grouped static draws (`grouped`) and modulated
  quads proven empty (`quads`). `inside` counts blocks retained as a group.
  `blended` counts consecutive indexed blends sharing a command packet.
  Each keeps its own draw, geometry, constants, textures and ordering.
  The worker postpones material setup
  only for checked fixed-position, single-target strips with no vertex
  texture fetches or memory exports. `views` counts stable texture
  lookups. `hashes` and `bytes` measure avoided scans. `prepared` and
  `used` count preprocessed room textures and live cache hits in the reporting window.
  `prefix` counts copies encoded early for gameplay. `submits` counts
  complete lists scheduled before the oldest slot retires. The ring
  depth and submission count stay fixed. `pose` counts opportunities
  to prepare private mesh data during an existing readback wait.
- `NG2 NX rest_ranges` records tests, shorter ranges and saved indices
  for unchanged, associated poses. The depth pass uses its own projection.
  Each strip block covers 128 triangle positions. A prior cut suggests
  up to eight neighboring blocks to check together. NEON merges their
  bounds from the current pose. The worker tests the result against the
  current pass before removing any part of a strip. The budget remains
  192 tests per frame. These are draw counts. A single actor can have
  several materials.
- `NG2 NX modulate` counts adjacent transparent quads merged into a
  preceding draw. Compare with the same window's `association` modulation
  count. The original blending order and pixel coverage still apply.
- `NG2 NX prologue` reports adjacent copies joined, restart candidates,
  the largest prefix at restart and copies encoded early. Early encoding
  keeps the same submission and readback fences.
- `NG2 NX rest` reports pose matches by address, draws using cached
  vertices, their fully clipped subset and newly prepared vertices.
  This covers all unchanged models, including living characters. Only
  the final swap snapshot can validate a predicted cull. Shadow draws
  use their own projection. The worker prepares up to 512 vertices
  per frame. The original 6 MiB holds variable contiguous runs of 4 KiB
  pages. In-flight frames pin the pages until their fences retire.
  A cache hit reads native positions, normals and tangents directly.
  The Switch vertex programs share one word offset across these reads.
  The original index bounds include the base vertex and each cached mesh
  fits one source page. Position-only depth draws retain their single load.
  A miss uses the original skinned draw. Bounds cover the union of
  ready parts for a pose and up to 64 ranges per mesh. Groups of eight
  ranges share parent bounds. Both the view
  and the final mesh snapshot must match before excluding any range.
- `NG2 NX settled` counts eligible draws matching stationary, depleted
  non-player slots (`candidates`) and their cache hits (`ready`). The
  producer samples slots at Swap. Ambiguous matches, live segments,
  moving roots and gaps prevent direct identification. A previously
  matched pose can retain preparation priority across slot reuse if
  its address, size and bytes remain unchanged and gaps are at most
  six frames. Direct matches precede historical matches within the
  color and caster queues. History breaks ties within each remaining
  size class. The caster reservation and shared 512-vertex budget
  are unchanged. All poses and streams are still verified.
  `large` and `large_ready` measure the independent subset above the old
  192 KiB limit, and may overlap the candidate counts. `depth` counts
  cached 28-byte draws and `depth_culled` the rejected subset. `whole`
  counts rejected draws using the combined bound. `pages` is a recent
  allocation sample. These numbers count draws. `ready_culled` and
  `submitted` partition `ready` after the final pose check. Submitted
  draws can still fail hardware depth tests. `depth_draws`, `depth_warm`
  and `depth_stable` separate eligibility, prior history and final
  confirmation. `joined` counts ordered skin commands appended to a
  compatible group. Each part retains its own palette binding.
- `NG2 NX association` partitions ready draws into direct matches
  (`settled.ready`), prior matches (`history`) and others (`no_slot`).
  A ready mesh follows the same generation and exact palette prefix
  across rotating addresses for gaps up to six frames. `history_culled`
  counts rejected historical draws. `crowded` separately counts
  ambiguous roots and can overlap other counts. These are draw counts,
  so multiple pieces may refer to one actor. `distortion` and
  `modulation` count blended draws for c50a636d6a7246ea and
  91c2a24292abb82d respectively. Either shader may also render
  unrelated effects. `modulation_greater` counts specialized selections
  out of `modulation_tests` before batching and final visibility checks.
  `mission09.py` reports the highest 32-frame mean
  for direct submissions and the longest continuous run of windows
  averaging at least 30 such draws per frame. A gap ends the run.
  The separate historical count keeps the direct metric comparable
  with older captures.
- `NG2 NX lighting` records independent material and shadow selections
  for full lighting. `intact` is a subset. The direction, projection
  and attenuation rejection counts include other lit geometry too.
- `NG2 NX remains` annotates existing sampled GPU draws. The analysis
  tool joins each tag by attempt, pixel program and elapsed nanoseconds.
  `settled` and `settling` refer to a stationary actor candidate with
  a ready or pending mesh. `history` indicates a prior match.
  `baked` includes other stable poses, `skin`
  uses live joints and `culled` has zero final indices. `rigid_same`
  and `quad_same` indicate matching transforms. These classes can
  contain objects unrelated to dismemberment. A query can include
  queued GPU work. Never total the samples as a frame time.
- `NG2 NX casters` counts independently tested and culled unskinned
  depth draws. `NG2 NX pieces` counts rigid bounds tests, adjacent
  commands joined and newly packed or reused native rigid streams.
  Groups hold up to five compatible draws. Each draw keeps its own
  indices, vertex range, constants and order.
- `NG2 NX rigid` reports eligible D7/5e3a streams. `stationary` counts
  unchanged world matrices on a matching stream last seen one to six
  frames ago. `culled` counts fully clipped draws, including moving
  pieces. These material counts can include other rigid objects.
- `NG2 NX debris` covers all eligible effects and meshes. `stable`
  counts repeated world rows on checked quads. `outside` counts quads
  entirely beyond a single view plane. `paired` counts appends from
  the second texture's introduction through the end of each batch,
  including later uses of the first texture. It overlaps `particle_merged`.
  `cut_hits` includes cached decisions to keep the original strip.
  `cut_draws` and `saved_indices` measure actual reductions. `cut_material`
  counts proven unaffected strips and `narrowed` counts tighter index
  ranges. Compatible effects stream seven rows directly from the current
  register bank into frame-owned storage in submission order. None of
  these counters identifies blood or detached limbs by object type.
- `NG2 NX geometry` covers the same 32 attempts. `intact_casters` counts
  depth-only draws that used the intact joint path. `skin` and `depth`
  count skinned draws, and `palettes` counts palette uploads. Parts sharing
  a matrix address have one final pose observation per pass per swap. Each part
  checks its own joint range before using cached vertices. `NG2 NX skin cache` reports
  converted and reused streams and compares packed joint counts with
  full 256-joint palettes over the same attempts. `mesh` counts static draws using
  20-, 24-, 28- or 32-byte integer vertex inputs. This includes two
  depth-only strips that read just XYZ at a 20- or 32-byte stride when
  c21–c24 match the orthographic projection. Other projections retain
  the original vertex shader. Two more strips read packed color and
  UV pairs with the original byte order. They require the standard fog
  path. The lit strip also checks the directional light flags. Both keep
  point lights, scroll and shadow projection dynamic. They omit the
  shadow coordinate only with the matching shadow-free material.
  `alternate` counts selections using
  the four added shader pairs and can overlap `mesh`. `filters` covers
  512×512 and 1024×1024 shadow filter selections. The programs use the
  resolved source size for all five horizontal and four vertical taps.
  The vertical program requires an R16G16_SNORM input.
  `solid_filters` counts full filter passes filled with (1, 1) after
  verifying the untouched zero depth clear or its horizontal result,
  the source binding, sampling coordinates and target coverage.
  `equal_moments` counts f7be and 855d draws that can reuse the
  shadow-free material with the matching vertical result and sampler.
  A write to the texture revokes the guarantee.
  `tone` covers tone mapping and `fades` counts the
  guarded full-screen material. Within the `tone` draws, `exposure` counts
  quads with two single-level 1×1 R32 resolves sampled at the center.
  The vertex shader evaluates their exposure terms and masks tiny
  inverse white factors once per vertex. The pixel shader still tests
  the per-pixel luminance product. The masked quotient and the clamped
  second reciprocal can be multiplied directly before the RGB mask.
  The pixel shader issues the scene and bloom reads together at the
  original UV before evaluating luminance. It keeps the bloom sum and
  alpha test after the highlight clamp.
  Luminance and the final scale share the zero and subnormal
  tests for scene RGB. The following multiply masks a tiny tone
  numerator. The highlight clamp retains the ordered comparison and
  the original minimum, which only runs on non-NaN inputs.
  The brightness downsample prepares six coordinates up front and
  then one more per sum until all sixteen are ready. It preserves the
  original sampling and accumulation order. The separate
  bloom blur accumulates six RGB pairs in sequence.
  It keeps all twelve texture samples, the reversed operands of the
  last pair, each tiny-product mask and the original alpha test.
  Only these two filters and the vertical shadow blur opt into UAM
  texture clustering. The vertical blur prepares all four coordinates
  ahead of the reads. The same scheduling applies to their alpha variants.
  The tone pass applies the same bloom scale to four channels
  and adds the original scene alpha. With a normal finite c15.y and a
  zero texture swap mask, the exposure shader uses four FFMA.FTZ
  products with a positive zero addend. Tiny bloom inputs become
  positive zero. Each product still rounds before adding the scene.
  Other layouts and unsupported scales retain all four pixel samples.
  The count of single-sample particle draws
  using the GREATER comparison is `particle_greater` out of `particle_tests`.
  `particle_no_fog` counts uses of the paired strip programs when the
  game has already disabled fog on that draw.
  `particle_unorm` counts eligible color products on the two world-space
  quad materials, including the individual inputs to an instanced draw.
  The fading quad uses its nonnegative opacity directly for the tiny
  input test. The fog term keeps its magnitude check, and the alpha
  comparison uses the original threshold after the fade.
  `particle_stream` counts strips using integer vertex attributes. This
  can overlap with `particle_no_fog` on a strip.
  `particle_ramp` counts draws from `particle_stream` and `particle_unorm`
  that selected the checked ramp program, before batching.
  `vertex_reuses` counts repeated slot-zero bindings omitted for adjacent
  draw records. `quad_reuses` counts the subset using the 8-byte quad
  stream. Neither counter measures eliminated draws.
  `particle_candidates` counts eligible quads and `particle_merged` counts
  submissions saved by instancing adjacent quads.
  `NG2 NX fx discard` counts UNORM quads whose maximum possible opacity
  fails the original GREATER test. Fade shaders require fog disabled
  for this bound. Commands with stencil or export effects remain intact.
  `particle_saved` counts merged world or view quads that also avoided a fresh
  4 KiB vertex constant allocation. The allocation size includes
  unused registers. Only live rows would have been written. A change
  in framebuffer, incompatible bindings, camera, fog or profiling boundaries still
  commits the original constants before publishing the next draw.
  `directional_used` out of `directional_inputs` and `instance_light_used`
  out of `instance_light_inputs` count input indices on eligible
  pipelines with the uniform light check, before instance compaction.
  These counts include strip restarts and repeated indices.
  `color_unorm` out of `color_tests` and `detail_unorm` out of
  `detail_tests` count draws using a shorter color product for a bound
  RGBA8 or BC1/2/3 UNORM image. It uses the same sample and moves the
  tiny input check to the product, since a multiplier in [0,1] cannot
  increase its magnitude. Slot 0 supplies the packed color material and
  slot 1 supplies the second texture of the detail material. The draw
  must use a single sample, no alpha test, no alpha-to-coverage and a
  regular non-anisotropic sampler. Resolves keep the general shader.
  `detail_pairs` and `detail_fallbacks` count successful and failed
  checks of the base image in slot 0 after the detail image in slot 1
  qualifies. Both descriptors and their samplers must still be valid
  on this draw. For these seven programs the base stays finite even
  when doubled. The Switch compiler checks that the separate Maxwell
  products flush subnormal inputs to zero. Alpha, the remaining color
  checks and the portable shader retain their original behavior.
  With shadows disabled, `normal_material_used` out of
  `normal_material_tests` counts draws using the shorter normal-mapped
  program. Two checks cover the normal map in slot 2 and the color
  texture in slot 0 (c977 and 7f43) or slot 1 (5e3a). These draws also
  validate the active light and specular factors in c8, c10 and c12.
  The 5e3a shadow and normal material programs test the detail mode
  once. When enabled, the brightness adjustment still doubles the base
  RGB before multiplying by the detail sample. Alpha stays independent.
  For the c977 and 7f43 skinned pairs, `normal_joint_tests` counts
  draws that also check the four hidden joint IDs. `normal_joint_used`
  counts the subset with all four IDs unused. A live ID selects the
  same normal-mapped material with the joint clip enabled.
  The general material keeps the same reflection dot product reuse
  when a check fails.
  With shadows enabled the same descriptor checks apply to the second
  texture for f7be, 855d and 6a0b and the first for 1de6 and 981c. Each
  program retains the complete alpha product, variance tap and fog
  calculation. The worker reports these draws separately as `shadow_unorm`
  out of `shadow_texture_tests`. The 6a0b shader doubles the first color
  before the mix. Only the second texture provides a bounded multiplier
  and both optional blend flags must be off.
  For mesh and skin draws with validated light and fog constants,
  `point_inputs` counts input indices and `point_none` and `point_one`
  count indices using the no-light and slot-0-only programs. A separate
  `point_dark` count covers slot 0 when every c100 RGB exponent is zero.
  The shader keeps the range check and the conditional addition of +0.
  If a point light uses a nonzero linear term or an unusual quadratic
  coefficient, `curve_used` counts indices using full attenuation with
  checked directional lights and fog. This count belongs to `directional_used`
  and excludes the `point_inputs` draws above.
  For eligible static strips, the renderer checks the distance from
  each light to the current geometry bounds. It expands the light
  radius by 1/1024 of the radius plus 1/64 unit. If every active
  light falls outside, `point_none` also includes those inputs.
  `short_curve_inputs` counts the subset of `curve_used` where slots
  2 and 3 are disabled or out of reach. Slots 0 and 1 retain their
  original flags and attenuation. Neither path changes guest registers.
  With all four slots active, a static strip whose bounds intersect a
  light can still have every vertex outside its radius. The renderer
  checks up to 16 block boxes and scans at most four blocks of 130
  indices per frame, including the two preceding indices. It uses the
  expanded radii above and keeps the coarse result until the entire
  strip is covered. A vertex or index update or a change to c96–99
  invalidates the result. With `perf.flag`, `point_scans` counts blocks
  scanned and `point_refined` counts input indices with a tighter mask.
  The final shader selection still checks the material and fog.
  The dual-UV vertex program checks the active projection and fog
  parameters. With direct UVs and bounded nonnegative vertex color
  scales, it keeps the two half-precision coordinate pairs and removes
  the scroll branches. A draw with scrolling, negative zero or an
  out-of-range scale retains the original path. The shadow coordinates
  remain available to every pixel program that reads them.
  With `perf.flag`, compare `dual_fog_inputs` with `dual_inputs`.
  All these input counts include repeated indices.
  Without a bounds proof the no-light, slot-0 and dark variants require
  an enable mask of 0 or 1. When the only enabled point light has zero
  RGB, two UV programs share the same radius predicate for the zero
  assignment and color addition. Other masks, both
  tangent-space skin programs and unavailable variants keep the dynamic
  tests. Directional lights, attenuation, shadow and joint tests remain
  active wherever the original shader used them.
  At the same cadence, `shadow_used` counts draws using one of eleven
  pixel programs with the shadow flag set. `shadow_inputs` counts draws
  that pass the flag checks. On these draws the worker checks pixel c1.y
  for a finite normal number and c1.z for exactly 1. Three normal-mapped
  programs also check the light colors and bump factors in c8, c10 and
  c12. These three require a regular UNORM upload in slot 2 with a
  point or linear sampler. `bump_used` out of `bump_tests` reports this
  subset. A missing constant or a failed check selects the original
  program. The decoded normal uses the same component order and inverse
  square root. Adding 2⁻¹²⁶ to the squared length preserves every nonzero
  binary32 sum, since the smallest possible nonzero sum is 2⁻⁴⁸.
  A zero-length vector stays zero. Both light directions
  retain the tiny-component masks. Their diffuse and specular dot
  products select positive values with an ordered comparison, giving
  zero for an overflowed length even with infinite inputs. Reflection checks the
  dot product for tiny values before doubling it. The logarithm,
  exponential and texture samples remain per pixel.
  With shadows disabled on the guest draw, the three normal-mapped
  UNORM programs keep the tiny-color checks without multiplying by
  one. The single-albedo pair combines the sample and product tests
  before accumulation. Fog and opacity retain separate tests.
  With shadows active the same materials apply their tiny-factor
  masks after multiplying the rounded RGB product by the evaluated
  shadow factor. They keep the intermediate magnitude test and all
  texture samples.
  Five other UNORM shadow programs carry RGB masks through consecutive
  texture and light products. Each stage retains its own rounding and
  tiny-value comparisons. The opacity channel keeps its original multiply.
  The 3a55 and 5d68 intact-joint programs also combine their RGB masks
  before adding the detail color, with a separate test of the shadow
  factor on shadowed draws. Draws with hidden joints keep their clip.
  The detail shader with two
  color textures keeps the original shadow calculation. `shadow_draws` counts candidate
  draws on the full directional path, including hardware instances.
  These programs require one sample,
  no coverage or pipeline alpha test, and the draw's optional clip bit
  clear. Two mesh shaders also check texture blend flags. They keep the
  shadow map, its coordinates, per-pixel tests and all texture taps.
  After the fetches, pixels for which TU3 selects a factor of one can
  bypass the variance, reciprocal, logarithm and exponential. This
  includes positive subnormal weights where the original multiply
  returns zero and the final shadow factor is one. Two terrain shaders
  test for positive weights before reading the shadow map. Their
  additional tiny-weight check follows the read, keeping the same
  texture derivatives. The other pixels keep the guest's calculation
  order. A non-tiny bias limits
  the reciprocal to 2^126. The variance exponent is exactly one, so
  clamping the logarithm to [−128, 128] preserves the subsequent
  tiny-value test. Specular highlights keep their original bounds.
  The shader build checks each original instruction sequence before
  selecting this path.
  On four skinned shader pairs, `joint_tests` counts checks of the four
  hidden joint IDs in pixel c30. `joint_intact` counts draws with four
  exact 65535.1f sentinels. The vertex shader exports a byte index plus
  0.1, so the joint clip cannot match on these draws. A live ID in any
  lane keeps the original clip. Texture alpha and shadow tests still run.
  The c977 and 7f43 programs issue independent diffuse and normal reads
  together after any joint clip. The shadow variants also start the
  moment read there. Without shadows, 7f43 starts the specular read
  alongside reflection math to limit the number of live registers.
  Of these intact draws, only `joint_color` also passed the regular
  UNORM texture and sampler test in slot 0 for the shorter program.
  For the 3a55 and 5d68 materials with shadows disabled, the worker
  reports `joint_material_used` out of `joint_material_tests`. Both
  programs require the matching skinned vertex shader, the same four
  unused IDs and a regular UNORM color texture in slot 0. The paired
  vertex shader always writes zero to the detail opacity channel.
  Main texture opacity, detail RGB and fog keep their original order.
  These counters measure draw selection only. They cannot tell how many
  pixels took the branch.
  Each filter retains its sample offsets
  and weights. A different source size selects the original shader.
  `depth_replaced` counts full 960×540 scene depth conversions superseded
  before a read. A full depth clear can rotate to one spare D32S8 image
  when neither attachment has ever used stencil. This retains the old
  depth until the next resolve. `depth_restored` counts deferred conversions
  performed on demand, including before a partial overwrite, sampling
  or reuse of a live source. Multisampling stays on the original path.
  `focus_depth` counts depth-of-field draws that read the saved scene
  depth directly. The source must be a single-sample 960×540 D32S8
  surface with unused stencil, independent of the live depth attachment.
  The shader reads only the depth channel with the original linear
  clamp sampler. An incompatible read still materializes the R32 copy.
  Use `depth_replaced` and `depth_restored` to check how many copies
  were ultimately avoided. A direct read alone leaves the snapshot live.
  `direct_depth` counts horizontal shadow draws bound to the original
  512×512 or 1024×1024 depth view, including eligible solid fills.
  The renderer keeps separate depth histories for the two sizes.
  A spare D32S8 image for the larger size can use an additional
  8 MiB before alignment when allocated. `shadow_replaced` counts
  superseded conversions and `shadow_restored` counts those performed
  on demand for other reads or writes. These counters require `perf.flag`.
  `target_swaps` counts copies avoided once the old surface has been
  cleared or completely overwritten. `restored` counts copies that proved
  necessary. A full replacement requires exact vertex positions, matching
  viewport and scissor, opaque writes to all channels and no depth test.
  `early_copies` counts completion points recorded before tone mapping or
  a larger resolve, including chains already flushed for another use.
  `deferred_copies` counts markers invalidated by later work. The full
  submission fence still protects the command storage.
  `pyramid_cuts` counts 15-image RGB batches signaled immediately after
  the last copy. `rgb_swaps` is the subset of `target_swaps` for the
  64, 16, 4 and 1 pixel square R32 targets. Each qualifying draw must cover
  all three targets with blending disabled. The 1×1 measurement and
  adaptation draws still sample the resolved images, including the
  previous exposure. The readback batch retains all 15 values and its
  original completion point. Only the redundant EDRAM copy can be elided.
  The 64×64 pass reuses the same luminance dot product for each tap.
  The reduction pass retains all 48 reads. Full, unscaled R32 transfers
  at 64×64 and 16×16 write contiguous 8×2 blocks in guest tile order.
  Smaller and incompatible layouts use the general conversion path.
  `small_swaps` counts the separate subset for 128×128 R32 and RGBA8
  passes, the 242×137, 160×135, 160×90, 240×540 and 240×135 RGBA8
  passes and the 1280×720 depth-of-field composite. `focus_overwrites`
  counts the composites that avoid restoring the previous target.
  `focus_used` out of `focus_tests` measures a separate optimization
  for ordered near and far distances with bounded positive scales.
  The shader selects one ramp before scaling. Both color samples,
  depth, the animated focal distances and the alpha test remain live.
  On a complete unblended RGBA8 rectangle with the alpha test disabled,
  the composite can write a second identical target for a later restore.
  `focus_exports` counts the extra outputs, `focus_mirrors` counts the
  matching target swaps and `focus_hits` counts the restores that use
  that result. Each hit avoids reading and writing the 1280×720 image
  in a separate copy. Account for the extra color write when comparing
  traffic. The ordinary restore remains available for all other draws.
  The original draws and texture samples remain. The Gaussian pass
  uses source alpha and a zero destination factor on all channels.
  Before discarding the saved surface the renderer checks the specific
  shader pair, output mask, vertex declaration and submitted corners.
  A partial write or a later use needing the old target restores it.
- `NG2 NX draws skin_mesh_blend_other` samples up to one draw per category every
  fourth frame on 960×540 targets before tone mapping. The categories
  cover palette-driven skinning, streamed or instanced meshes, blended
  draws and other draws with a pixel shader, including those that fetch
  their own vertices. Blending takes precedence. The coverage counter
  rotates across the four categories. The reader also accepts earlier
  three-category logs. Each field contains the number of eligible draws,
  zero-based sampled index, pixel shader hash and elapsed GPU nanoseconds.
  A count followed by `:-` means the index was absent or timing unavailable.
  These durations already lie inside the GPU list. They describe individual
  draws and cannot be summed or multiplied to recover a whole pass.
  Run `python3 packaging/switch/mission09.py ng2_001.log --mission 1 --csv m01.csv`
  for Mission 01. Mission 09 is the default. Use `--mission 20 --csv m20.csv`
  for the arena in scenario 81. Docker CPU projection remains limited to Mission 09.
- `NG2 NX coverage` optionally records samples passed for one rotating
  category on a sampled Switch list. The CSV joins
  the class, path, pixel shader and duration to the same attempt.
  Missing queries leave their cells empty. A zero count alone cannot
  distinguish depth rejection, clipping, alpha discard or empty geometry.
- With `perf.flag`, `NG2 NX action` includes the TU3 player's charge
  transitions. `charge_begin` is the first nonzero counter observed,
  `charge_level` marks a level change, and `charge_end` reports the
  previous count and level when the counter clears. Cancellation and
  interruption also clear the counter. Check damage events separately.
- `NG2 NX action` records a charge decrease (`ninpo_spend`), a rapid
  drop (`fall`), or a matching combo followed by a rise and landing
  (`izuna_candidate`). The last is a candidate because the observer has
  no authoritative move ID. The CSV joins observations by logic tick.
- `NG2 NX fx groups` samples four particle programs and other blended
  scene geometry on the same fourth-frame cadence. Each tuple gives
  attempt, pixel and vertex shader hashes, texture slot 0 descriptor,
  class command count, sampled index, adjacent commands in the group,
  original draws, summed scissor area, GPU nanoseconds and optional
  samples passed. A different program or texture, a barrier, or queue
  publication ends a group. The scissor area only bounds the region
  for each draw. The deko3d counter includes overdraw. Its absence
  leaves the CSV cell empty. These groups cover only part of a pass
  and their times are already included in the GPU list duration.
- `NG2 NX stages` records the first occurrence of each pass on every
  profiled frame from 0.1.221. Older builds sample every fourth frame.
  Individual draw and coverage probes still rotate every fourth frame.
  Each record gives the attempt, list duration, and
  nanosecond offsets for shadow geometry, horizontal and vertical filters,
  the scene, tone mapping, composite, UI, presentation, readback and
  (since 0.1.43) the display copy. Version 0.1.147 appends
  `composite_done` for the end of the first composite draw. This separates
  that draw from overlays before the UI. Starting with 0.1.157,
  `focus` and `focus_done` bracket the first depth-of-field draw on
  either shader path. This time is already part of the list duration.
  On deko3d, the interval from
  `present` to `blit` brackets the recorded image wait including marker
  overhead. It is already in the list duration. Vulkan smoke tests exercise
  the markers with the original semaphore, so they cannot time this wait.
  `-` means no mark. The order of execution can change, so `mission09.py`
  sorts the observed boundaries for each frame and reports adjacent
  intervals, including any intervening work. `--csv` keeps all frames,
  leaving unsampled offsets blank. Query results are collected at normal
  slot retirement. All extra marks and counters require `perf.flag`.
- `NG2 NX gpu between_ns` reports the time from the previous main
  list's final GPU timestamp to the next list's initial timestamp.
  The worker uses the existing timestamps after retirement. This
  interval can include transfer work and queue waits. For consecutive
  attempts the CSV adds `gpu_between_ns` to `gpu_main_ns` to compute
  `gpu_end_interval_ns`, the time between GPU list completions.
  Missing, reordered or discontinuous samples leave blank cells.
  CPU present intervals and panel scanout are separate measurements.
- `NG2 NX tail` logs each wait for a guest readback after handing off
  the present command. Each record gives the worker attempt, the GPU source
  attempt (zero if unavailable), total, submit and fence nanoseconds, and
  whether the early fence succeeded. A wait can overlap presentation or
  affect subsequent frames. Keep it separate from the GPU duration and
  from the inter-present interval. The CSV leaves absent samples blank.
- `NG2 NX gpu` pairs each swap attempt with the elapsed GPU nanoseconds
  from the start of its main command list through the final blit. This
  excludes the upload prologue and host present call. A third number in
  `attempt/total_ns/mark_ns` measures the time from the same start to the
  readback marker. The remaining work may overlap CPU work. Timestamps are read
  when the frame slot is reclaimed and logged in batches of 32. A partial
  final batch can remain in memory. The detailed desktop `NG2_PROFILE`
  mode uses its own timestamp queries.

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

The Switch uses lossless depth compression and hardware ZCull. The first
bind of each new physical depth image invalidates the queue's previous
depth hierarchy, including when the allocator reuses a GPU address.
Depth copies keep plume's invalidation. The stencil state, depth bias,
shader tests and draw order stay unchanged. For a hardware comparison,
place `nozcull.flag` beside the NRO to disable ZCull at launch or
`uncompressed.flag` to disable depth compression. Remove the corresponding
file to restore the default. The desktop Vulkan smoke run checks the
first bind but cannot exercise either hardware feature.

After DLC installation the launcher preloads the mission sprite and one
menu range from `other.ng2` (11.63 MiB total). Only exact read-only file
and range matches can use the data. Missing, short or writable resources
continue through the SDK. The smoke renderer compares each matched read
with the original file and reports any mismatch.

The SDK still lists the DLC directory each time. A process-local cache
holds up to eight successful common TU3 Marketplace header reads. Size,
file identity, timestamps and SDK writes guard reuse. Saves and license
reads keep their original behavior. The Chapter 1 reader waits until
360 opening ticks have elapsed before loading the five existing first
fight ranges. An early exit wakes it for cancellation. Game data stays
on the SD card.

With `perf.flag` active, use the swap attempt numbers to align the
following records with the existing frame and GPU reports.

- `validation` counts normal texture hash bytes, initial and changed
  upload bytes and the original late requests per 32 attempts. `blocks` separates single-level
  BC1 and BC3 validation. The smoke runtime can independently compare
  skipped data with `NG2_NX_VERIFY_STATIC=1`.
- `NG2 NX late` breaks each window with late requests down by real frame
  slot. `requested` includes every distinct stream. `covered` counts
  overlapping bytes already supplied by an earlier Swap snapshot.
  `trimmed` counts unused trailing bytes excluded after the final
  consumer and alias checks. `transferred` counts actual DMA bytes.
  `compared` records exact byte
  comparisons and can overlap `transferred`. Divide each slot's
  `check_ns`, `palette_ns` and `upload_ns` by its own `frames` to measure
  the three portions of final memory processing. All three are included
  in frame completion. `diff_ns` and `cleanup_ns` are included in
  `upload_ns`. `pending` counts comparisons and `spans` counts the
  resulting copies. The first upload covers the required range. Four
  verified vertex programs use two or four unsigned byte indices into
  a palette of 256 joints of 48 bytes each. This includes raw draws
  selected after a native skinning fallback. The four-index programs
  start computing dot products as their matrix rows arrive. They keep
  every register write after the loads to preserve aliased inputs.
  When every draw sharing a large ring uses a verified layout, compare
  and upload only its first 12 KiB. Keep the original range for overlap
  checks and a separate timestamp for the last full upload. An unknown
  index or a pixel-stage read of slot 94 restores the full range. On later
  Swaps, compare the bytes of each 4 KiB page with an intact baseline
  and always resend the part of any invalidated page inside the range.
  Trim equal outer chunks in 64-byte steps. Adjacent dirty pages can
  share a copy, with at most eight spans per eligible stream. GPU exports,
  intervening writes during this Swap and uncertain ordering keep
  the original copy path.
- `NG2 NX milestones` pairs each threaded swap with the CPU request time,
  replay offset, memory finish start and end offsets, queue submit offset
  and GPU main-list start. The offsets are relative to the CPU request in
  nanoseconds. CPU and GPU clocks have independent origins. The CSV leaves
  missing entries blank and checks consecutive GPU starts against the
  preceding duration plus the measured gap.
- `NG2 NX streaming` counts queued descriptors, budget and lock deferrals,
  skips, failures and expirations. `held`, `matched` and `stale` track
  already uploaded images. `lookups` and `hits` count live buffer directory
  probes. `warm_checks` and `warm_bytes` cover BC checks before stable reuse.
- `jobs` lists the number of TU3 completion events, age of the latest
  completion and age of the latest ready store per swap. Ages are in
  nanoseconds. Zero denotes no new event since the previous observation.
  Jobs may span a window boundary.
- `handoff` reports the total elapsed time from capturing each threaded
  swap to resuming the producer, plus the peak and its attempt. The five
  stage totals cover only early releases. They measure the replay backlog,
  swap setup and UI, final guest memory updates, work until release and
  the producer wake delay. They overlap the other CPU timing records.
- `opening renders` groups 120 eligible script ticks. Extra passes are
  counted separately from preparation, queue, prediction horizon, deadline
  and quit rejections. The 60 Hz cap permits at most two passes per tick.

### Chapter 1 tower timing

Use the empty `perf.flag` beside `ng2-startup.nro` and start New Game.
Let the opening run without skipping through the two towers and the next
camera cut. Wait another ten seconds for the batches to finish, then exit
normally. Keep the entire current launch, including any rotated log files.
For a split run concatenate the parts in chronological order before analysis.

```sh
python3 -B packaging/switch/opening_trace.py ng2_001.log --csv towers.csv
python3 -B packaging/switch/opening_budget.py ng2_001.log --prior previous.log
```

The report selects opening updates 1294 through 1429 inclusive, starting at
one for the first observed scenario 9, phase 2, event 3 tick. One row is one
presentation interval. A missing second picture has no measured duration.
Older recordings leave unavailable columns empty. Only compare like workloads
and pass counts. A Linux Vulkan replay cannot measure deko3d frame times.

The budget report keeps long intervals and checks for gaps in the hardware
capture. It reports measured throughput and the time still needed to fit a
first and second picture in each 33.333 ms logic period. The capacity estimate
uses the measured mean cost of the observed second pictures for missing ones.
An optional previous capture provides a backtest over the same camera motion.
Use both `--reference baseline.log` and `--prior intervening.log` to track
which intervals slowed down between those two recordings. The history rows
separate missing pictures, remaining losses, recoveries and new slowdowns.
The similar-workload subset requires each pair of captures to agree within
2% on draws and 0.5% on vertices. All intervals stay in the overall totals.
For three hardware captures, the measured rows split the same intervals
at each Swap request. A negative first part means the request preceded
the previous presentation. The second part includes queueing and replay.
The GPU time overlaps these intervals. The total excess counts only time
above each individual 60 Hz budget. Faster intervals cannot cancel a missed
deadline, and missing second pictures have no measured cost.
An observed first-ready signal must be inside the current render wait and
at or after that update's logic kick. Only then does the CSV split time
into kick-to-ready and ready-to-render. The last write logged by older builds
can follow the start of rendering and cannot measure wake-up latency.
The first-picture sensitivity check removes the entire handoff, the Swap
queue, or both, holding other costs fixed and retaining the measured GPU
floor. It includes single-picture updates. This describes how many first
pictures would still be late under each assumption. It predicts no change
in scheduling or in the number of pictures produced.
The first-minus-second report pairs two actual pictures of one update.
Handoff, recording, the queue at Swap and a signed remainder account for
the difference in intervals. Texture and memory sync timers can overlap
this work. Use them to locate costs without adding them to the intervals.
A recovery in a forecast is still a prediction. The full comparison also
reports intervals outside the workload thresholds.
This estimate cannot guarantee that a future build meets every 16.667 ms
display deadline. Check the interval counts, worst interval and cadence
decisions too. GPU and CPU work overlap.

The observed pair report uses only two consecutive presentations belonging
to the same logic update. It gives the mean and worst difference from
33.333 ms and identifies the worst update. Positive values are overruns.
Single presentations stay in the frame statistics. No duration is assigned
to their missing second pictures in the observed pair report. A pair that
fits can still contain one interval longer than 16.667 ms.

Use `--reference older.log` to check a previous hardware run with different
second-pass coverage. It compares each matching update and pass ordinal,
counts how many meet the draw and vertex tolerances, and keeps every paired
interval in the timing comparison. Passes seen in only one run are counted
separately. Matching ordinals can still have different interpolation or
effects. The total and peak for each full capture include unpaired intervals.

With a per-picture CPU forecast, use `--timeline candidate.csv`. The report
checks the original hardware times, IDs and service ratios and retains the
measured GPU floor. Add `--compare-timeline previous.csv` only for forecasts
based on the same hardware capture. A faster mean can hide individual
slowdowns, new deadline misses and lost second pictures.

For an experiment on that fixed workload, add `--require-improvement` to
the two timeline options. The command exits with status 1 if either CPU
model fails the comparison. Both the full capture and the first pictures
must take less total time, with no increase in P95 or the maximum. The
slowest window, total time above individual budgets and worst observed
pair must also hold or improve. A newly late picture or a pair that no
longer fits its budget fails even when a different picture recovers.
Check the measured picture count separately. Passing this comparison
cannot establish that a missing second picture will be produced or that
the Switch will sustain 60 Hz. Also check image correctness and repeated
control runs before attributing a change to the renderer.

For sensitivity checks, `--cpu-ratios` takes four new/old CPU service ratios
in order, producer and worker for the first picture, then producer and
worker for the second. Use 1 for unchanged or unmeasured work. Weight each
function's paired timings by its share of that thread before applying a
ratio. The report keeps both assumptions about when the worker can start.
It also keeps the captured GPU work, handoff delays and scheduling gaps.
Each scenario counts late intervals, identifies the worst attempt and
reports missing second pictures separately. Even a capacity of 60 fps
can include late pictures.
Neither scenario measures a new build on the console.

The following buffered records use the same `perf.flag`. Times are nanoseconds.
CPU absolute times use the steady clock. GPU timestamps use a separate clock.

- `kick` records the logic tick, logic boundary, time just before TU3 starts
  the handoff, and time spent parked on the preceding handoff and vblank
  since the previous kick. Both pictures can refer to the same logic row.
- `ready` records the first observed ready store between consecutive samples.
  Zero means no new store. The CSV reports a wake delay only when that
  timestamp falls inside the wait leading into the first picture. TU3 can
  write the flag again after rendering has already started.
- `picture` records the swap attempt, tick, zero-based pass, interpolation
  fraction in millionths, render entry, paced pass start, setup completion,
  swap request, predicted present, frame wait and guest fence wait. The last
  two are render-thread totals since the preceding request. A zero pass
  start or prediction means VFR was inactive.
- `cadence` records the first attempt and the decision code (0 continue,
  1 preparation stopped, 2 queue full, 3 horizon, 4 deadline, 5 quit).
  Remaining fields are signed phase residual, next slot minus horizon,
  time left in the logic window, elapsed pass time, smoothed front cost,
  backend cost, slot step, total queued, margin, horizon tolerance and
  in-flight presents. Code 1 has no prediction check. Its unused fields
  are zero. The in-flight count is part of the total queued count.
- `producer` records request-to-resume duration, outstanding draw records
  including locally buffered work and early release status. Each batch
  corresponds to the same 32 swaps as `handoff`.
- `replay` records 32 consecutive Swap attempts. Each row contains the
  attempt, records before Swap, count of waits on an empty queue after
  taking the first batch, records processed before the last such wait,
  elapsed time from taking the first batch to reaching Swap, time spent in
  those waits and time since the last wake. All three durations use ns.
  The last duration equals the full span if the queue never ran dry.
  The initial wait and execution of Swap itself are excluded. The waits
  include wake-up and mutex reacquisition. The span includes scheduling,
  command processing and any empty waits. These times overlap the CPU
  intervals already reported. Inline rendering has no replay span.
  The other five values are checked primary vertex bytes, index bytes
  probed, index bytes reused, texture validation bytes and texture bytes
  already validated by the helper. A reuse or assist is a subset of the
  corresponding total. These counters describe requests and can cover
  the same memory multiple times. The opening CSV includes signed offsets
  from the Swap request to first batch and last wake when observed.
  Previous builds have no such rows.
- `draw_cost` samples one replay in eleven. Each elapsed time and call
  count pair covers bounds, strip blocks, lighting selection, static UV
  stream lookup, instancing or texture binding, in that order. These
  measurements overlap other stage timers. Never add them to the frame
  time. Unsampled frames have no cost record.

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

With `perf.flag`, the worker formats each frame's numeric replay records
as it collects them. The log still groups them in windows of 32 frames.
Time spent collecting diagnostics can influence the measured intervals.

With `perf.flag`, `replay_cpu` measures only the command intervals from
the first batch to the start of Swap. The timeline joins it to `replay`
by attempt. For valid counters, `replay_span_ns` equals `empty_ns` plus
`replay_cpu_ns` plus `replay_non_cpu_ns`. The residual can include
blocking, preemption and clock skew. `replay_probe_ns` sums the clock
read windows already inside that span. The tail covers the last continuous
interval and is also included. Missing or invalid counters leave the
CPU split blank and preserve the frame's present interval.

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

## Checking the 60 FPS floor on hardware

Record a full, unskipped Chapter 1 opening through the first fight at the
clocks above. Run `python3 packaging/switch/fps.py --check-60 ng2_001.log`.
Older captures with complete interval batches can be recounted against
60 Hz. `--check-30` remains available for historical comparisons.
For flagged runs this also validates the interval batches and peak records.
The check covers the recorded deko3d windows only. It requires a fresh
Chapter 1 start, the end of event 0003 and at least 6,000
logic ticks in its cutscene windows. An uninterrupted TU3 opening has
about 6,500. The log must also include a successful player hit and a subsequent
gameplay timing report. This catches skips and short logs even at a high frame rate.
For each `seq`, `NG2 NX deko totals` reports cumulative draw, barrier,
texture upload and shader compilation counts. When both snapshots are
available, `--check-60` subtracts adjacent totals for the window containing
each scene's slowest frame. The command counts cover the whole window.
These counters do not require an extra GPU wait.

- Every interval between successive successful game presents must fit
  within 1/60 second (16,666,666 whole nanoseconds). Every scene counts,
  including transitions, menus and loading. Keep-alive swaps never split
  an interval. A failed present or a slow window also fails the test.
- `over_budget` counts all misses against the window's `budget_ns`.
  Exact 60 Hz timestamps can differ by 16,666,667 ns due to rounding.
  The strict count includes those one-nanosecond misses. `peak_frame`, `max_ns`,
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
  count bytes inspected at the end of the frame from the alternate and normal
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
