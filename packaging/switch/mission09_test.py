"""Boundary checks for Mission 09 rate calculations."""
import io
from contextlib import redirect_stdout
from types import SimpleNamespace
from pathlib import Path
from tempfile import TemporaryDirectory
from calibrate import Capture
from mission09 import draw_probes, draw_summary, swap_summary, trace_bytes
from mission09 import stage_marks, stage_summary, residency, budget_pressure, sensitivity, transitions, check_mesh_batch
from mission09 import describe_estimate, describe_minimum, gameplay, measure, meets_target, telemetry, export_csv, workload, report

capture = SimpleNamespace(frames=[
    dict(scenario=9, scene="gameplay", gap_ns=10),
    dict(scenario=61, scene="menu", gap_ns=100),
    dict(scenario=61, scene="gameplay", gap_ns=10_000_000),
    dict(scenario=61, scene="gameplay", gap_ns=40_000_000)])
assert measure(gameplay(capture)) == (40.0, 50_000_000, 40_000_000, 1)
assert meets_target("switch", [10_000_000, 16_666_666])
assert not meets_target("switch", [16_666_666] * 1000 + [16_666_667])
assert not meets_target("switch", [0])
assert not meets_target("switch", [])
assert not meets_target("docker", [16_666_666])
assert describe_minimum([dict(attempt=7, full_ns=20_000_000), dict(attempt=9, full_ns=25_000_000)], "full_ns") == (
    "minimum 40.00000 FPS, longest 25000000 ns at attempt 9, 2/2 intervals below 60 FPS")
estimate = describe_estimate([dict(attempt=7, full_ns=15_000_000, match="band"),
                              dict(attempt=9, full_ns=25_000_000, match="no_match")])
assert "matched 1/2, mean 50.00000 FPS, minimum 40.00000 FPS" in estimate
assert "peak match=no_match, need 8.333334 ms" in estimate
assert "signature 0, band 1, unmodeled 1" in estimate
row = dict(gap_ns=10_000_000, contiguous=1, logic_ns=1_000_000, producer_ns=2_000_000,
           worker_ns=3_000_000, draws=700, attempt=1)
assert not list(transitions([row], {}, {}))
adjacent = list(transitions([
    dict(row, draws=100), dict(row, attempt=2, fence_us=17500, gap_ns=50_000_000),
    dict(row, attempt=3), dict(row, attempt=4, draws=23),
    dict(row, attempt=6, gap_ns=53_000_000),
    dict(row, attempt=7, contiguous=0, draws=23), dict(row, attempt=8, gap_ns=67_000_000)
], {2: 31_000_000, 4: 2_000_000}, {2: (1, 13_000_000, 1, 2, 0)}))
assert len(adjacent) == 3 and '3/6' in adjacent[0] and '1/3' in adjacent[0]
assert "fence median 17.500 ms" in adjacent[1] and "GPU median 31.000 ms" in adjacent[1]
assert "readback wait median 13.000 ms" in adjacent[1]
assert ">=700 to >=700 on 1" in adjacent[2] and "GPU median" not in adjacent[2]
valid = dict(first_attempt=1, hardware_instances=512, tested_instances=512,
             hidden_instances=20, hidden_indices=140, matrix_bound_bytes=30000,
             matrix_copy_bytes=24576, mesh_draws=1, mesh_copy_bytes=10240,
             instance_used=4095, instance_eligible=4095, instance_indices=4095)
check_mesh_batch(valid)
check_mesh_batch(dict(instance_used=1))
check_mesh_batch(dict(valid, indirect_draws=1, compacted_instances=19, compacted_indices=133))
for change in (dict(mesh_copy_bytes=29), dict(mesh_copy_bytes=10260), dict(mesh_draws=0),
               dict(indirect_draws=1), dict(indirect_draws=2, compacted_instances=1, compacted_indices=7),
               dict(indirect_draws=1, compacted_instances=21, compacted_indices=133),
               dict(indirect_draws=1, compacted_instances=20, compacted_indices=141),
               dict(indirect_draws=0, compacted_instances=1, compacted_indices=1),
               dict(matrix_copy_bytes=24575), dict(matrix_bound_bytes=24575),
               dict(tested_instances=513), dict(hidden_instances=513), dict(hidden_indices=4096),
               dict(mesh_draws=257), dict(instance_eligible=-1)):
    try:
        check_mesh_batch({**valid, **change})
    except ValueError:
        pass
    else:
        raise AssertionError(change)
rows = [row, dict(row, attempt=2, gap_ns=50_000_000, contiguous=0, worker_ns=90_000_000),
        dict(row, attempt=3, logic_ns=-1), dict(row, attempt=4, draws=699)]
light, heavy = workload(rows, {1: 16_666_666, 3: 16_666_667})
assert "draws <700 on 1" in light and "GPU" not in light
assert "draws >=700 on 3 intervals, mean 23.333 ms" in heavy
assert "1.000/2.000/3.000 ms (1/3)" in heavy
assert "(2/3), 1/2 GPU samples over budget" in heavy
assert not list(workload([], {}))
pressure = list(budget_pressure([
    dict(row, fence_us=16666, worker_ns=16_666_666),
    dict(row, fence_us=16667, worker_ns=16_666_667),
    dict(row, fence_us=20000, draws=100),
    dict(row, fence_us=20000, contiguous=0, attempt=99, gap_ns=70_000_000)]))
assert len(pressure) == 3 and "p99 70.000 ms" in pressure[0]
assert "thread 1, fence wait 2, both 1, coverage 3/4" in pressure[1]
assert "thread 1, fence wait 1, both 1, coverage 2/3" in pressure[2]


def launch(source, count, cost):
    frames = [dict(row, scenario=61, scene="gameplay", event=65535, signature=19, vertices=1200000,
                   frame=i, attempt=i, producer_ns=cost, render_ns=0, fence_us=0, acquire_us=0,
                   present_us=0, pace_us=0, gap_ns=40_000_000 if i == 2 else 20_000_000)
              for i in range(count)]
    return Capture(None, dict(build="test", source=source), frames, 0, 0, 0, True)


reference = launch("switch", 3, 10_000_000)
baseline = launch("docker", 12, 10_000_000)
short = launch("docker", 11, 5_000_000)
fast = launch("docker", 12, 5_000_000)
checks = list(sensitivity(reference, [baseline], [short, fast]))
assert len(checks) == 2
assert "candidate 1, matched 3/3" in checks[0] and "minimum 28.57143 FPS at attempt 2 (signature)" in checks[0]
assert "candidate 2, matched 0/3" in checks[1] and "minimum 25.00000 FPS at attempt 2 (no_match)" in checks[1]
assert not list(sensitivity(reference, [baseline], [fast]))
assert [len(c.frames) for c in (reference, baseline, short, fast)] == [3, 12, 11, 12]
with TemporaryDirectory() as folder:
    log = Path(folder) / "swap.log"
    assert trace_bytes(log) == 0
    (log.parent / "layouts.csv").write_bytes(b"123")
    (log.parent / "samplers.csv").write_bytes(b"45")
    assert trace_bytes(log) == 5
    # This starts inside a job group. Handoff stages apply only to early
    # releases, validation covers the whole 32, and totals do not mix.
    rows = [dict(attempt=i, gap_ns=22_222_222) for i in range(3, 131)]
    rows[125]["gap_ns"] += 1
    jobs = "NG2 NX jobs first=1 last=32 count_jobAgeNs_readyAgeNs=" + (
        "9,99,99/" * 2 + "1,500000,0/" * 29 + "0,0,2000000/")
    handoff = ("NG2 NX handoff first=33 last=64 early=16 total_ns=32000000 tail_ns=8000000 "
               "ui_ns=0 finish_ns=0 release_ns=0 wake_ns=4000000 peak_attempt=48 peak_ns=3000000")
    valid = ("NG2 NX validation first=33 last=64 hash_bytes=33554432 block_reuses=3 block_bytes=32 "
             "stream_reuses=0 stream_bytes=0 first_upload=32 update=0 late=0")
    blocks = ("NG2 NX blocks first=33 last=64 bc1_checks=3 bc1_bytes=32 bc1_changes=0 "
              "bc3_checks=1 bc3_bytes=16 bc3_changes=1")
    placement = ("NG2 NX placement first=1 last=32 maxSmallNs_maxLargeNs="
                 + "9,99/"*2 + "0,500000/"*29 + "2000000,6500000/")
    log.write_text(placement)
    evidence = "\n".join(swap_summary(log, rows))
    assert "small placement wall on 1/126 intervals, median 2.000" in evidence
    assert "large placement wall on 30/126 intervals, median 0.500 ms, p95 0.500 ms" in evidence
    assert "peak 6.500 ms at attempt 32" in evidence
    log.write_text("\n".join((valid, blocks, jobs, handoff)))
    lines = "\n".join(swap_summary(log, rows))
    for part in ("start 3-128", "1 below 45 FPS", "29 over 30/126", "frame ready to swap median 2.000",
                 "last completion to swap median 0.500", "16 early releases, mean ms tail 0.500",
                 "wake 0.250", "handoff on 32/126", "hashed 1.000", "BC3 changes 1/1", "all 3-130"):
        assert part in lines, (part, lines)
    cut = [r for r in rows if r["attempt"] != 44]
    lines = "\n".join(swap_summary(log, cut))
    assert "start 3-43" in lines and "handoff" not in lines and "hashed" not in lines
    for invalid in (placement[:-12], placement + "\n" + placement, placement.replace("6500000", "-1"),
                    jobs[:-12], jobs + "\n" + jobs, handoff.replace("early=16", "early=32"),
                    handoff.replace("peak_attempt=48", "peak_attempt=99")):
        log.write_text(invalid)
        try:
            list(swap_summary(log, rows))
        except ValueError:
            continue
        raise AssertionError("invalid swap telemetry accepted")


with TemporaryDirectory() as folder:
    log = Path(folder) / "test.log"
    log.write_text("NG2 NX application_affinity process=0xf main_mask=0x7 preferred=-1 limit=0x7\n"
                   "NG2 NX cpu_residency role=worker mask=0xf preferred=3 core_ns=1000000,0,0,0 total_ns=1000000\n"
                   "NG2 NX cpu_residency role=worker mask=0xf preferred=3 core_ns=0,0,0,3000000 total_ns=3000000\n"
                   "NG2 NX cpu_residency role=worker invalid_sample\n"
                   "NG2 NX cpu_residency role=render unavailable\n")
    lines = list(residency(log))
    assert len(lines) == 4 and "main_mask=0x7" in lines[0]
    assert "25.0%/0.0%/0.0%/75.0%" in lines[1] and "2 complete windows" in lines[1]
    assert "check placement" not in lines[0]
    assert "thread allows CPU 3, prefers CPU 3, observed 3000000 ns on CPU 3" in lines[1]
    log.write_text(log.read_text().replace("total_ns=3000000", "total_ns=1"))
    try:
        list(residency(log))
    except ValueError:
        pass
    else:
        raise AssertionError("accepted inconsistent CPU counters")
    log.write_text("NG2 NX application_affinity process=0xf main_mask=0xf preferred=-1 limit=0x7\n"
                   "NG2 NX cpu_residency role=logic mask=0x0 preferred=-1 core_ns=0,5,0,0 total_ns=5\n"
                   "NG2 NX cpu_residency role=worker mask=0x7 preferred=-1 core_ns=0,999999,0,1 total_ns=1000000\n")
    main, logic, worker = residency(log)
    assert "thread allows CPU 3" in main and "observed" not in main
    assert "thread mask unavailable" in logic
    assert "observed 1 ns on CPU 3" in worker and "allows" not in worker
    log.write_text("NG2 NX pipeline first_attempt=1 last_attempt=32 frames=32 batched=15\n"
                   "NG2 NX pipeline first_attempt=33 last_attempt=64 frames=32 batched=42 "
                   "read_waits=2 read_ns=20123 read_fence_ns=18010 readback_early=1 game_draws=32 binding_reuses=21 "
                   "shared_uploads=35 shared_compact=28 reuse_vs=12 uniform_subset_vs=4 reuse_ps=15 uniform_subset_ps=6 "
                   "lighting_draws=18 lighting_hits=10 lighting_inputs=4800 lighting_used=4000 "
                   "lighting_three=6 lighting_three_inputs=1500 shared_reuse=7 material_draws=14 material_hits=12 packed_colors=9 "
                   "sampler_queries=12 sampler_shared=10 layout_queries=16 layout_hits=12\n"
                   "NG2 NX gpu attempt_ns=32/23456,33/11111,34/22222/17000\n"
                   "NG2 NX tail attempt_ns=32/31/4000/100/3800/0,33/0/123/3/10/0,35/34/20000/100/18000/1\n")
    gpu, batches, cuts, tails = telemetry(log, [{"attempt": n} for n in range(33, 65)])
    assert gpu == {33: 11111, 34: 22222}
    assert cuts == {34: 17000}
    assert tails == {33: ("", 123, 3, 10, 0), 35: (34, 20000, 100, 18000, 1)}
    assert len(batches) == 1 and batches[0]["batched"] == 42
    assert batches[0]["game_draws"] == 32 and batches[0]["binding_reuses"] == 21
    assert batches[0]["shared_compact"] == 28 and batches[0]["uniform_subset_ps"] == 6
    assert batches[0]["shared_reuse"] == 7
    saved = log.read_text()
    assert batches[0]["material_hits"] == 12
    assert batches[0]["packed_colors"] == 9
    assert batches[0]["sampler_queries"] == 12 and batches[0]["sampler_shared"] == 10
    assert batches[0]["layout_queries"] == 16 and batches[0]["layout_hits"] == 12
    # Old captures omit the shader fields. Newer captures must include
    # both pairs and can only reuse a handle after an object lookup.
    shader = " shader_queries=57 shader_hits=50 shader_requests=55 shader_reused=53"
    sample = saved.replace("layout_hits=12", "layout_hits=12" + shader)
    log.write_text(sample)
    assert telemetry(log, [{"attempt": n} for n in range(33, 65)])[1][0]["shader_reused"] == 53
    for broken in (shader.replace("=50", "=58"), shader.replace("=55", "=60"),
                   shader.replace("=53", "=56"), shader.replace("=53", "=-1"),
                   shader.replace(" shader_reused=53", ""), " shader_requests=7"):
        log.write_text(sample.replace(shader, broken))
        try:
            telemetry(log, [{"attempt": n} for n in range(33, 65)])
        except ValueError as error:
            assert "shader reuse" in str(error)
        else:
            raise AssertionError("accepted invalid shader reuse counters")
    for pair in ("layout_queries=16", "layout_hits=12", "layout_queries=9 layout_hits=12",
                 "layout_queries=16 layout_hits=-1"):
        log.write_text(saved.replace("layout_queries=16 layout_hits=12", pair))
        try:
            telemetry(log, [{"attempt": n} for n in range(33, 65)])
        except ValueError as error:
            assert "texture layout" in str(error)
        else:
            raise AssertionError("accepted invalid layout count")
    log.write_text(saved.replace(" layout_queries=16 layout_hits=12", ""))
    assert "layout_queries" not in telemetry(log, [{"attempt": n} for n in range(33, 65)])[1][0]
    for pair in ("sampler_queries=12", "sampler_shared=10", "sampler_queries=9 sampler_shared=10",
                 "sampler_queries=12 sampler_shared=-1"):
        log.write_text(saved.replace("sampler_queries=12 sampler_shared=10", pair))
        try:
            telemetry(log, [{"attempt": n} for n in range(33, 65)])
        except ValueError as error:
            assert "shared sampler" in str(error)
        else:
            raise AssertionError("accepted invalid shared sampler count")
    log.write_text(saved.replace(" sampler_queries=12 sampler_shared=10", ""))
    assert "sampler_queries" not in telemetry(log, [{"attempt": n} for n in range(33, 65)])[1][0]
    log.write_text(saved.replace("packed_colors=9", "packed_colors=-1"))
    try:
        telemetry(log, [{"attempt": n} for n in range(33, 65)])
    except ValueError as e:
        assert "packed color" in str(e)
    else:
        raise AssertionError("accepted invalid color count")
    log.write_text(saved.replace(" packed_colors=9", ""))
    assert "packed_colors" not in telemetry(log, [{"attempt": n} for n in range(33, 65)])[1][0]
    for key, value in (("material_draws=14", ""), ("material_hits=12", ""),
                       ("material_hits=12", "material_hits=15"), ("material_hits=12", "material_hits=-1")):
        log.write_text(saved.replace(key, value))
        try:
            telemetry(log, [{"attempt": n} for n in range(33, 65)])
        except ValueError as e:
            assert "material" in str(e)
        else:
            raise AssertionError("accepted invalid material counters")
    log.write_text(saved.replace("shared_reuse=7", "shared_reuse=-1"))
    try:
        telemetry(log, [{"attempt": n} for n in range(33, 65)])
    except ValueError as e:
        assert "reuse counter" in str(e)
    else:
        raise AssertionError("accepted negative reuse")
    assert batches[0]["lighting_hits"] == 10 and batches[0]["lighting_used"] == 4000
    for key, value in (("lighting_three=6", ""), ("lighting_three=6", "lighting_three=11"),
                       ("lighting_three_inputs=1500", "lighting_three_inputs=4001")):
        log.write_text(saved.replace(key, value))
        try:
            telemetry(log, [{"attempt": n} for n in range(33, 65)])
        except ValueError as e:
            assert "three-light" in str(e)
        else:
            raise AssertionError("accepted inconsistent three-light counters")
    for key, value in (("lighting_draws=18", ""), ("lighting_hits=10", "lighting_hits=0"),
                       ("lighting_hits=10", "lighting_hits=19"), ("lighting_inputs=4800", "lighting_inputs=1"),
                       ("lighting_used=4000", "lighting_used=-1")):
        log.write_text(saved.replace(key, value))
        try:
            telemetry(log, [{"attempt": n} for n in range(33, 65)])
        except ValueError as e:
            assert "lighting pipeline" in str(e)
        else:
            raise AssertionError("accepted inconsistent lighting counters")
    for key, value in (("shared_uploads=35", ""), ("shared_compact=28", "shared_compact=36"),
                       ("uniform_subset_vs=4", "uniform_subset_vs=13"), ("uniform_subset_ps=6", ""),
                       ("uniform_subset_ps=6", "uniform_subset_ps=-1")):
        log.write_text(saved.replace(key, value))
        try:
            telemetry(log, [{"attempt": n} for n in range(33, 65)])
        except ValueError as e:
            assert "upload counters" in str(e)
        else:
            raise AssertionError("accepted inconsistent upload counters")
    for counters in ("binding_reuses=33", "binding_reuses=-1", ""):
        log.write_text(saved.replace("binding_reuses=21", counters))
        try:
            telemetry(log, [{"attempt": n} for n in range(33, 65)])
        except ValueError as e:
            assert "binding counters" in str(e)
        else:
            raise AssertionError("accepted inconsistent draw binding counters")
    log.write_text(saved)
    csv_path = log.with_suffix(".csv")
    export_csv(csv_path, [{"attempt": n} for n in (33, 34, 35)], gpu, cuts, tails)
    assert csv_path.read_text().splitlines() == [
        "attempt,gpu_main_ns,gpu_readback_mark_ns,tail_source,tail_ns,tail_submit_ns,tail_fence_ns,tail_early",
        "33,11111,,,123,3,10,0", "34,22222,17000,,,,,", "35,,,34,20000,100,18000,1"]
    # Synthetic boundaries exercise the complete report with a readback
    # source ID. It must not overwrite the capture's platform.
    sample = dict(row, attempt=35, scenario=61, scene="gameplay", tu3_scene=1)
    fixture = SimpleNamespace(path=log, frames=[sample], repeats=0, failures=0,
                              meta=dict(source="switch", build="unit-test"))
    for platform, ns, expected in (("switch", 16_666_666, True), ("switch", 16_666_667, False),
                                   ("docker", 16_666_666, False)):
        fixture.meta["source"] = platform
        sample["gap_ns"] = ns
        with redirect_stdout(io.StringIO()) as output:
            assert report(fixture, "unit-test") is expected
        assert ("Docker functional" in output.getvalue()) == (platform == "docker")
    fixture.meta["source"] = "switch"
    for state, repeats, failures, expected in ((2, 0, 0, True), (3, 0, 0, False), (0, 0, 0, False),
                                                (1, 1, 0, False), (1, 0, 1, False)):
        sample["tu3_scene"] = state
        fixture.repeats, fixture.failures = repeats, failures
        with redirect_stdout(io.StringIO()):
            assert report(fixture, "unit-test") is expected
    log.write_text(log.read_text().replace("read_ns=20123", "read_ns=20122"))
    try:
        telemetry(log, [{"attempt": n} for n in range(33, 65)])
    except ValueError as exc:
        assert "totals disagree" in str(exc)
    else:
        raise AssertionError("accepted an inconsistent batch of readback waits")
    for samples in ("34/34/55/10/25/0", "34/33/20/11/12/1", "34/33/30/10/11/2",
                    "34/33/30/10/11/1,34/33/30/10/11/1"):
        log.write_text(f"NG2 NX tail attempt_ns={samples}\n")
        try:
            telemetry(log, [{"attempt": 34}])
        except ValueError:
            pass
        else:
            raise AssertionError("accepted invalid tail timing")
    log.write_text("NG2 NX gpu attempt_ns=34/10/11\n")
    try:
        telemetry(log, [{"attempt": 34}])
    except ValueError:
        pass
    else:
        raise AssertionError("GPU marker past the end of the list")
with TemporaryDirectory() as tmp:
    log = Path(tmp)/"stages.log"
    rows = [{"attempt": i} for i in (32, 33, 34)]
    good = "NG2 NX stages attempt_ns=33/200/-/12/14/6/60/120/150/170/50"
    log.write_text(good)
    data = stage_marks(log, rows, {33: 200}, {33: 50})
    assert set(data) == {33} and "shadow" not in data[33] and data[33]["horizontal"] == 12
    assert any("scene -> horizontal" in text for text in stage_summary(data))
    path = Path(tmp)/"marks.csv"
    export_csv(path, rows, {33: 200}, {33: 50}, {}, data)
    assert len(path.read_text().splitlines()) == 4 and "gpu_tone_offset_ns" in path.read_text()
    for blit in (170, 180, 200):
        log.write_text(f"{good}/{blit}")
        data = stage_marks(log, rows, {33: 200}, {33: 50})
        assert data[33]["blit"] == blit
        assert any("present -> blit" in text for text in stage_summary(data))
        assert any("blit -> end" in text for text in stage_summary(data))
    for bad in (good + "\n" + good, good[:-3], good.replace("/170/", "/201/"),
                good + "/169", good + "/201", good + "/190/200", good.replace("/170/", "/-/") + "/190",
                good.replace("/200/", "/201/"), good.replace("/50", "/51")):
        log.write_text(bad)
        try:
            stage_marks(log, rows, {33: 200}, {33: 50})
        except ValueError:
            continue
        raise AssertionError("accepted invalid stage data")
print("Mission 09 scene, averaging, strict target and GPU association passed")


assert gameplay(SimpleNamespace(frames=[dict(scenario=62, scene="gameplay")]), 1)[0]["scenario"] == 62
with TemporaryDirectory() as tmp:
    path = Path(tmp) / "probes.log"
    data = "121/12:3:ff00112233445566:113/20:-/4:0:abababababababab:37"
    marker = "NG2 NX draws skin_mesh_blend="
    frames = [dict(attempt=121), dict(attempt=122)]
    path.write_text(marker + data + "\n")
    probes = draw_probes(path, frames, {121: 170})
    assert probes[121]["mesh_draws"] == 20 and "mesh_ns" not in probes[121]
    assert probes[121]["skin_index"] == 3 and probes[121]["blend_ns"] == 37
    assert len(list(draw_summary(probes))) == 2 and 122 not in probes
    for invalid in (data + "," + data, data.replace("12:3", "12:12"), data.replace(":113", ":171"),
                    data.replace("/20:-", "/-1:-"), data.replace("ff00", "gg00"), data[:-3]):
        path.write_text(marker + invalid + "\n")
        try:
            draw_probes(path, frames, {121: 170})
        except ValueError:
            pass
        else:
            raise AssertionError(f"invalid draw probe accepted {invalid}")
print("Rotating GPU draw samples and both TU3 arena selectors verified")
