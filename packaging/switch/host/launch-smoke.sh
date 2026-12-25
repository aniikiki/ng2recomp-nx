# Sourced by the Xvfb runner inside its isolated Bash process.
# Leave the timeout PID in $game for the controller and screenshot driver.
ng2_launch_smoke() {
    local out=$1
    shift
    local cache helper
    # Serialize only cache setup and the first installation. Never pass
    # the lock into the game, or a long test would block later launches.
    cache="$PWD/out/nx/dlc-cache/v1"
    helper=packaging/switch/host/dlc_cache.py
    if [[ ${NG2_NX_DLC_CACHE:-1} != 0 && -d "$out/disc/dlc" ]]; then
        mkdir -p "$cache"
        exec 9>"$cache/lock"
        flock -x 9
        python3 "$helper" "$out" "$cache"
        if [[ ! -f "$out/dlc-pending.json" ]]; then exec 9>&-; fi
    fi
    start=$SECONDS
    "$@" >"$out/console.log" 2>&1 9>&- &
    game=$!
    trap "kill $game 2>/dev/null || true" EXIT
    if [[ -f "$out/dlc-pending.json" ]]; then
        python3 "$helper" "$out" "$cache" "$game"
        exec 9>&-
    fi
}
