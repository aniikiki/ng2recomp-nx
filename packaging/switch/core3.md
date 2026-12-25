# CPU placement on Switch

Keep the game on CPUs 0–2. The evidence below comes from the TU3 Mission 09
reference run and the linked Switch ports. The performance figures belong
to each game's own test conditions.

## Observations from NG2

The December 23 capture (build `94b98237af86201c`, CPU 1785 MHz, GPU 921.6 MHz,
RAM 1600 MHz) ran with process mask `0x7`. The last eight complete profiler
windows span about 80 seconds near the end of Mission 09. They are a subset
of the run, separate from the frame-by-frame analysis of all 2,998 gameplay
intervals. No four-core NG2 comparison was available.

| Counter | Observations |
|---|---|
| CPU time across profiled NG2 threads | 144–198% per window, time-weighted mean 167.2%. One core is 100%. |
| Guest main and render threads | 27.3% and 28.0% respectively. |
| Guest job workers, TU3 entry `822F27B8` | 51.0% combined. The shared queue includes frame work such as [cloth simulation](../../docs/cutscene-eyes.md#L97). |
| Guest XAudio2, TU3 entry `83773EC8` | 21.1–23.5% of one core, mean 22.2%. This worker calls `837746C8` for voice processing, including the [audio barrier](../../src/gpu/d3d_hooks.cpp#L657). |
| XMA decoder | 3.8–4.6% of one core, mean 4.2%, on mask `0x6` |
| SDK audio worker | 0.9–1.1% of one core, mean 1.0%, on mask `0x6` |
| Buffered SD log writer | 0.0% at the profiler's one-decimal precision in all eight windows |
| Audio | 15,076 client blocks mixed, zero requests without data, zero reported mix dropouts |
| XMA completion | The eight complete ten-second decoder reports following the first stage 83 position cover 16,962 measurements. The highest reported latency was 2.06 ms. |

Run `python3 packaging/switch/fps.py --profile --last 8 rex_profile.log` for
the CPU and mixer counters. The decoder latency is reported separately
in the game's XMA log.

Thread entries are components of the total. The three audio entries account
for about 27.4% of one core together, with the largest share on the guest's
deadline-bound mixing path. The CPU numbers are window averages over
profiled threads. They cannot rule
out a short scheduling stall, a dependency on one thread or GPU work.
The two logs report on independent clocks. They cannot establish the CPU
core that caused an individual late frame. The initial Mission 09 playback
and every long interval stay in the separate presentation analysis.

The reference measured 32.249 FPS across 2,998 gameplay intervals. The
longest was 77.234 ms at attempt 23936. Compare each interval's counters
with the 16,666,666 ns budget using `mission09.py`.

| Reference attempts | Total | At least one measured CPU thread over budget | GPU fence wait over budget | Both |
|---|---:|---:|---:|---:|
| All | 2,998 | 87 | 598 | 12 |
| At least 700 draws | 1,626 | 29 | 395 | 6 |

These three CPU counters cover logic, the draw producer and the draw worker.
The longest attempt used 7.896, 35.303 and 23.517 ms on those threads.
The times overlap. A fence may be for work from a previous submission.
The build did not capture GPU execution timestamps, and its counters omit
some waits after presentation. These counts cannot identify which processor
limited each frame.

The producer can block in [WaitForWorker](../../src/gpu/video_draw_worker.cpp)
until the draw worker captures the current swap. The renderer can also
need a previous GPU readback. Moving these threads onto a core shared with
system services would put extra scheduling variability on a frame dependency.
XMA has an audio deadline. Moving the file writer would relieve very little
CPU pressure at the measured rate. The deko3d shader compilation counter
recorded zero compilations across all 2,998 attempts. The one pipeline
creation was outside the 284 intervals of at least 50 ms. There is little
compilation work to offload during this fight.

## Xbox 360 recompilation projects

| Project | Report or implementation | Relevance |
|---|---|---|
| [reNut, Banjo-Kazooie Nuts & Bolts](https://github.com/ChanseyIsTheBest/renut-nx/blob/bfa19fd9d6f41cb63894095053a144b602a9a085/sdk/src/core/threading_switch.cpp#L42-L59) | The first four-core run had audio stutter with 1–2% idle on CPU 3. The SDK leaves XMA off that core by default. | A small additional task can exhaust the remaining time. |
| [Black Ops II](https://github.com/AlvaroEPena/bo2-360-nx/blob/dd189961e8876079087d6f0843af8013bd154277/sdk/src/ui/switch_core3.cpp#L2-L24) | Restricts the initial thread and new pthreads. Specific named threads can opt in. The [load monitor](https://github.com/AlvaroEPena/bo2-360-nx/blob/dd189961e8876079087d6f0843af8013bd154277/sdk/src/ui/switch_core3.cpp#L340-L383) moves them back if their share exceeds its limit for successive seconds. | Launcher permission alone can change the scheduling of ordinary workers. |
| [LEGO Star Wars, The Complete Saga](https://github.com/lswtcs-nx/lswtcs-nx/blob/189a70658636dbb0dfae626a11468c804ae561da/README.md#L140-L146) | Offloads buffered I/O, XMA and speculative shader work. A monitor can revert the placement. | Check that the current frame never waits for the specific work. |
| [Forza Horizon](https://github.com/KazekiKitten/fh1-nx/blob/2edd7ac6e2caf3b45fe6d274fb75d05b1a5fee4a/docs/performance-round-2026-11-16.md#L286-L291) | Allows lower-priority background jobs while keeping the main thread, GPU commands and XMA off CPU 3. [A later run](https://github.com/KazekiKitten/fh1-nx/blob/2edd7ac6e2caf3b45fe6d274fb75d05b1a5fee4a/docs/performance-round-2026-11-16.md#L373-L380) also changed rendering. | The combined FPS result cannot isolate the core change. |
| [Fight Night Champion](https://github.com/berio23/FightingNX/blob/5059800310f73cdc100175ced8bb4570fbc2d429/README.md#L150-L156) | At 30 FPS in a scripted fight, late frames per ten seconds fell from 7–21 to 0–1 and audio dropouts from 5–17 to 0–1. It uses [game-specific thread preferences](https://github.com/berio23/FightingNX/blob/5059800310f73cdc100175ced8bb4570fbc2d429/sdk/src/system/xthread.cpp#L67-L101). | Separate frame pacing and audio results from average throughput. |
| [Naruto, Rise of a Ninja](https://github.com/malinkin-s/naruto-rise-of-a-ninja-nx/blob/bc33c8f67e4380d5c6c008303056a3d6679c2c08/README.md#L36-L55) | Reports an extra 0.5–1.2 FPS in a heavy scene and smoother audio after moving the mixer, decoder and thread pool. | A gain in one location does not set a minimum gain for a different game. |
| [Need for Speed Carbon](https://github.com/Kaays/nfscarbon-nx/blob/ae9f36bbc660a15260f3334f2c36bb145430d781/README.md#L192-L202) | Same build, stock clocks and 720p. Busy starts improved from 27 to 29–30 FPS when game threads could use all four cores. Most of the race was already near its 30 FPS limit. | The effect depends on the scene and CPU load. |
| [Lazarus, Mass Effect 2](https://github.com/VibePorter/Lazarus/blob/b7d1253d370dc90158a30d882d28b64347d218b7/sdk/src/system/xthread.cpp#L63-L81) | Real-time mixing experienced gaps on CPU 3. The SDK later assigned its asynchronous XMA decoder separately, with fewer dropouts in an ME2 run. | The inherited XMA preference came from another game's timing profile. |

[Ounce2NX](https://github.com/traumzip/Ounce2NX/blob/61aaa691c87f34bd940b708667a2b52ea0f2db83/src/runtime/gate.c#L817-L827)
is a separate scheduling reference. It keeps the guest's reported CPU mask
at three cores. Its [optional graphics service](https://github.com/traumzip/Ounce2NX/blob/61aaa691c87f34bd940b708667a2b52ea0f2db83/src/runtime/gfx_service.c#L558-L581)
can prefer CPU 3 with migration allowed. Its workload differs from NG2's.

## Conditions for revisiting CPU 3

A proposed task should have measurable CPU cost and no immediate frame or
audio deadline. Gate it by process permissions and an explicit opt-in.
Measure its core time and the system's available capacity, and provide a
return to CPUs 0–2 under load. Compare repeated matched routes at the same
clocks, build, graphics settings and warm-up state. Track all presentation
intervals, p95, p99, worst frame, late counts, audio gaps and missing
requests. Keep runs with stalls. Do not apply a fixed uplift to a projection.
