#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
root=$PWD/out/nx
mkdir -p "$root/switch"
exec 8>"$root/switch/package.lock"
flock -x 8
# An incremental build may use a checkout prepared before the compact
# descriptor layout. Keep the deko3d consumer in sync with the draw worker.
plume_commands="$root/ref/Lazarus/app/thirdparty/plume/plume_deko3d_commands.cpp"
if ! grep -qF 'ng2::nx::DrawWords::handle(' "$plume_commands"; then
    git -C "$root/ref/Lazarus" apply "$PWD/packaging/switch/draw_words.patch"
fi
if ! grep -qF 'RexSwitchPerfReadQueue(' "$root/ref/Lazarus/sdk/src/ui/switch_perf.cpp"; then
    git -C "$root/ref/Lazarus" apply "$PWD/packaging/switch/present_times.patch"
fi
if ! grep -qF 'bool RexGmReadOnlyAlias(' "$root/ref/Lazarus/sdk/src/core/guest_memory_switch.cpp"; then
    git -C "$root/ref/Lazarus" apply "$PWD/packaging/switch/resolve_alias.patch"
fi
if ! grep -qF 'bool RexGmReadOnlyBatch(' "$root/ref/Lazarus/sdk/src/core/guest_memory_switch.cpp"; then
    git -C "$root/ref/Lazarus" apply "$PWD/packaging/switch/resolve_spans.patch"
fi
if ! grep -qF 'ng2::nx::ImageHeap::allocate(' "$root/ref/Lazarus/app/thirdparty/plume/plume_deko3d.cpp"; then
    git -C "$root/ref/Lazarus" apply "$PWD/packaging/switch/image_heap.patch"
fi
unset NG2_NX_PENDING_VERSION
if (($# == 0)); then set -- ng2-startup; fi
for target in "$@"; do
    if [[ $target == ng2-startup || $target == all ]]; then
        current=$(<packaging/switch/VERSION)
        if [[ ! $current =~ ^(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)$ ]]; then
            echo "Invalid Switch version $current" >&2
            exit 1
        fi
        next="${current%.*}.$((${current##*.} + 1))"
        if ((${#next} > 15)); then
            echo "Switch version $next is too long for the NACP" >&2
            exit 1
        fi
        export NG2_NX_PENDING_VERSION=$next
        break
    fi
done
if [[ -n ${NG2_NX_PENDING_VERSION:-} ]]; then
    # The assembler does not report .incbin inputs to Ninja. Refresh both
    # the assembly and the C++ size table after incremental shader builds.
    cache="$root/shaders/ng2_cache"
    for input in packaging/switch/{cache,shaders}.py "$root/shaders/hlsl/entries.txt" "$root"/shaders/nx/*.blob; do
        if [[ ! -s "$cache.S" || ! -s "$cache.cpp" || "$input" -nt "$cache.S" || "$input" -nt "$cache.cpp" ]]; then
            python3 -B packaging/switch/cache.py
            break
        fi
    done
fi
cmake -S packaging/switch -B "$root/switch" -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_TOOLCHAIN_FILE="$root/ref/Lazarus/tools/switch/cmake/switch-devkitA64.cmake" \
    -DCMAKE_CXX_FLAGS_RELEASE="-O2 -DNDEBUG"
cmake --build "$root/switch" -j"${JOBS:-4}" --target "$@"
if [[ -n ${NG2_NX_PENDING_VERSION:-} ]]; then
    # The boot message and NACP must agree before advancing the counter.
    python3 -B packaging/switch/verify.py
    [[ $(<packaging/switch/VERSION) == "$current" ]] || {
        echo "Switch VERSION changed during packaging" >&2
        exit 1
    }
    printf '%s\n' "$next" >packaging/switch/VERSION.next
    mv packaging/switch/VERSION.next packaging/switch/VERSION
    echo "Packaged ng2-startup.nro v$next"
fi
