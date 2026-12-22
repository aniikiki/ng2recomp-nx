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
for i in 1 2 3 4; do
    press_button down
    wait_for_log "NG2 NX: title draw, cursor $i"
    sleep 0.7
done
take_shot select-options
press_button a
sleep 5
take_shot options
press_button b
sleep 5
take_shot returned
# A fresh movement after leaving Options confirms the menu accepts input again.
press_button up
wait_for_log "NG2 NX: title draw, cursor 3" 2
sleep 1
take_shot moved-up
echo "Title menu, cursor 0 to 4, A, B and second cursor 3 recorded" >"$out/menu-result"
