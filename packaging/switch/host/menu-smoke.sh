#!/usr/bin/env bash
# Invoked inside Xvfb by run-smoke.sh. Wait for the game's real menu state
# before driving it, as the speed of software rendering varies by machine.
set -euo pipefail
out=$1
game=$2
wait_for_log() {
    local line=$1 count=${2:-1} seen
    while kill -0 "$game" 2>/dev/null; do
        seen=$(grep -Fc "$line" "$out/ng2.log" 2>/dev/null || true)
        if (( seen >= count )); then return; fi
        sleep 0.25
    done
    echo "Test ended before $line ($count)" >&2
    return 1
}
take_shot() {
    scrot -z "$out/$1.png"
}
press_button() {
    echo "$1:150" >>"$out/pad"
}
wait_for_log "NG2 NX: title draw, cursor 0"
sleep 7
take_shot title
press_button start
wait_for_log "NG2 NX: title menu built"
sleep 3
take_shot new-game
if [[ ${NG2_NX_TEST:-menu} == overlay ]]; then
    # Changing the file during a run must not switch profiling on mid-frame.
    test ! -e "$out/perf.flag"
    touch "$out/perf.flag"
    row=$(awk '/NG2 NX: Recomp Settings row / {print $NF; exit}' "$out/ng2.log")
    [[ $row =~ ^[1-9][0-9]*$ ]]
    press_button up
    wait_for_log "NG2 NX: title draw, cursor $row"
    sleep 1
    press_button a
    wait_for_log "NG2 NX: title settings opened"
    sleep 1
    take_shot fps-off
    press_button a
    wait_for_log "NG2 NX: show_fps=true"
    sleep 3
    take_shot fps-on
    press_button a
    wait_for_log "NG2 NX: show_fps=false"
    sleep 1
    take_shot fps-hidden
    mv "$out/perf.flag" "$out/created-after-launch.flag"
    press_button b
    wait_for_log "NG2 NX: settings closed"
    echo "Show FPS toggled on and off without a launch flag" >"$out/menu-result"
    exit 0
fi
# Mission Mode adds a row. The title hook reports the actual guest actions.
options=$(awk '/NG2 NX: Options row / {print $NF; exit}' "$out/ng2.log")
[[ $options =~ ^[1-9][0-9]*$ ]]
for (( i = 1; i <= options; ++i )); do
    press_button down
    wait_for_log "NG2 NX: title draw, cursor $i"
    sleep 0.7
done
take_shot select-options
press_button a
sleep 5
take_shot options
press_button down
sleep 1
press_button a
sleep 5
take_shot controller-a
press_button right
sleep 4
take_shot controller-b
press_button left
sleep 4
press_button b
sleep 3
press_button b
sleep 5
take_shot returned
# A fresh movement after leaving Options confirms the menu accepts input again.
press_button up
wait_for_log "NG2 NX: title draw, cursor $((options - 1))" 2
sleep 1
take_shot moved-up
echo "Title menu, Options at $options, A, B and second cursor $((options - 1)) recorded" >"$out/menu-result"
