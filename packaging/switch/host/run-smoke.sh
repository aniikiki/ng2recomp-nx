#!/usr/bin/env bash
# Isolated Linux run of the Switch game hooks. All frames here use plume Vulkan.
set -euo pipefail
cd "$(dirname "$0")/../../.."
seconds=${1:-100}
out=$(realpath -m "${2:?supply a new test output directory}")
mkdir -p "$(dirname "$out")"
mkdir "$out"
mkdir -p "$out"/{home,userdata,xdg/{data,config,cache,runtime}}
chmod 700 "$out/xdg/runtime"
# Mirror the SD layout in the isolated test directory. Exercise the default
# disc path in OnConfigurePaths without a game_data_root override.
disc="$PWD/out/nx/sd/switch/ng2-runtime/disc"
test -s "$disc/default.xex" && test -s "$disc/default.xexp" || {
    echo "Missing staged disc. Run packaging/switch/stage.sh first." >&2
    exit 1
}
ln -sr "$disc" "$out/disc"
touch "$out/pad"
export HOME="$out/home" NG2_CONFIG="$out/ng2.toml" NG2_PAD_LIVE="$out/pad"
export XDG_DATA_HOME="$out/xdg/data" XDG_CONFIG_HOME="$out/xdg/config"
export XDG_CACHE_HOME="$out/xdg/cache" XDG_RUNTIME_DIR="$out/xdg/runtime"
export SDL_VIDEODRIVER=x11 SDL_VIDEO_DRIVER=x11 SDL_AUDIO_DRIVER=dummy SDL_AUDIODRIVER=dummy
export NG2_AUDIO=0 NG2_FPS_LOG=0 LP_NUM_THREADS=${LP_NUM_THREADS:-4}
export VK_DRIVER_FILES=/usr/share/vulkan/icd.d/lvp_icd.json
unset WAYLAND_DISPLAY DISPLAY
unset NG2_CHAPTER NG2_SCENARIO NG2_TEST_POS NG2_TEST_INVINCIBLE
if [[ ${NG2_NX_TEST:-menu} == opening ]]; then
    # Keep the cost measurement separate from the data validation run.
    export NG2_PROFILE=1 NG2_DRAW_WORKER=1 NG2_SKIP_CUTSCENES=0 NG2_NX_VERIFY_STATIC=0
fi
if [[ ${NG2_NX_TEST:-menu} =~ ^(chapter|mission|opening)$ ]]; then
    # The play-through driver checks the live scene, damage and frame reports.
    touch "$out/perf.flag"
    unset NG2_PAD_SCRIPT
    export NG2_SKIP_CUTSCENES=${NG2_SKIP_CUTSCENES:-0}
    # The alias regression needs the original read-only ring transitions.
    if [[ ${NG2_NX_CHECK_LATE:-0} == 1 ]]; then export NG2_KEEP_MM_PROTECT=1; fi
elif [[ ${NG2_NX_PERF:-0} == 1 ]]; then
    touch "$out/perf.flag"
else
    # Exercise a normal launch without any desktop profiling overrides.
    unset NG2_PROFILE NG2_HITCHES NG2_NX_TRACE_DIR
fi
for key in ${!REX_@}; do unset "$key"; done
# Capture the real X11 screen, including stalls or blank frames. Keep the
# live pad file alongside the screenshots for interactive diagnosis.
xvfb-run -a -s "-screen 0 1280x720x24 -nolisten tcp -noreset" bash -eu -c '
    out=$1
    seconds=$2
    options=()
    if [[ ${NG2_SKIP_CUTSCENES:-0} == 1 ]]; then options+=(--skip_cutscenes=true); fi
    source packaging/switch/host/launch-smoke.sh
    ng2_launch_smoke "$out" timeout --kill-after=6 "$seconds" "$PWD/out/nx/host/ng2_smoke" \
        --user_data_root="$out/userdata" \
        "${options[@]}" \
        --input_backend=none --log_file="$out/ng2.log"
    if [[ ${NG2_NX_TEST:-menu} =~ ^(chapter|mission|opening)$ ]]; then
        python3 packaging/switch/host/chapter-smoke.py "$out" "$game"
        kill -TERM "$game"
        rc=0
        wait "$game" || rc=$?
        trap - EXIT
        echo "stopped after $NG2_NX_TEST test, exit $rc" >"$out/result"
        if (( rc != 0 && rc != 143 )); then exit "$rc"; fi
        cat "$out/$NG2_NX_TEST-result"
        exit 0
    fi
    menu=
    if [[ -z ${NG2_PAD_SCRIPT:-} ]]; then
        bash packaging/switch/host/menu-smoke.sh "$out" "$game" &
        menu=$!
    fi
    for shot in ${NG2_SHOTS:-5 10 15 20 25 30 35 40 45 50 55 60 65 70 75 80 85 90 95}; do
        if (( shot >= seconds )); then break; fi
        while (( SECONDS - start < shot )); do
            if ! kill -0 "$game" 2>/dev/null; then break 2; fi
            sleep 0.25
        done
        scrot -z "$out/shot-$(printf "%03d" "$shot").png"
    done
    rc=0
    wait "$game" || rc=$?
    trap - EXIT
    if [[ -n $menu ]]; then
        wait "$menu"
        cat "$out/menu-result"
    fi
    echo "game exit $rc" >"$out/result"
    if (( rc != 0 && rc != 124 )); then exit "$rc"; fi
    grep -F "NG2 NX: first present" "$out"/ng2*.log
    if [[ -e "$out/perf.flag" ]]; then
        grep -qF "NG2 NX peak seq=" "$out"/ng2*.log
    elif grep -Eh "NG2 NX (perf[.]flag|calibration |columns |samples |FPS |intervals |peak |waits |deko totals |textures |pipelines? |gpu |tail |shadow storage |kick |picture |delivery |route |dispatch |milestones |stages |replay |ready |producer )|d3d: [0-9]+ swaps|video: hitch " "$out"/ng2*.log; then
        echo "Unexpected profiling output without perf.flag" >&2
        exit 1
    fi
' inner "$out" "$seconds"
