#!/usr/bin/env bash
# Docker gets only the Dockerfile during image construction. Player files
# remain local and are read from the bind mount at build time.
set -euo pipefail
cd "$(dirname "$0")/../.."
mkdir -p out/nx/logs
bash packaging/switch/prepare.sh
jobs=${JOBS:-4}
for target in host switch; do
    docker build --target "$target" -t "ng2-nx:$target" - <packaging/switch/Dockerfile
done
run_ng2_build() {
    local target=$1
    shift
    docker run --rm --network none -v "$PWD:/work" -w /work -e JOBS="$jobs" \
        -e GIT_CONFIG_COUNT=1 -e GIT_CONFIG_KEY_0=safe.directory \
        -e GIT_CONFIG_VALUE_0=/work/thirdparty/rexglue-sdk "ng2-nx:$target" "$@"
}
run_ng2_build host bash -ec '
    echo "6505f2f4171461ef596f1bf8b77c8feb04ad4e3a  game_files/default.xex
e9df578781355d9a25e1c0adba8fbb859333456a  game_files/default.xexp" | sha1sum --check
    bash packaging/switch/host.sh
    bash packaging/switch/translate.sh
' 2>&1 | tee out/nx/logs/host-build.log
run_ng2_build switch bash -ec '
    python3 packaging/switch/shaders.py
    python3 packaging/switch/shaders_test.py
    python3 packaging/switch/cache.py
    bash packaging/switch/target.sh ng2-startup
    g++ -std=c++17 -O2 -I. packaging/switch/shadow_test.cpp -o out/nx/shadow_test
    out/nx/shadow_test
    g++ -std=c++17 -O2 packaging/switch/resolve_read_test.cpp -o out/nx/resolve_read_test
    out/nx/resolve_read_test
    g++ -std=c++17 -O2 -Ithirdparty/rexglue-sdk/thirdparty/xxHash packaging/switch/resolve_hash_test.cpp -o out/nx/resolve_hash_test
    out/nx/resolve_hash_test
    g++ -std=c++17 -O2 packaging/switch/render_rings_test.cpp -o out/nx/render_rings_test
    out/nx/render_rings_test
    g++ -std=c++17 -O2 packaging/switch/steady_use_test.cpp -o out/nx/steady_use_test
    out/nx/steady_use_test
    g++ -std=c++20 -O2 packaging/switch/texture_schedule_test.cpp -o out/nx/texture_schedule_test
    out/nx/texture_schedule_test
    g++ -std=c++20 -O2 packaging/switch/frame_stats_test.cpp -o out/nx/frame_stats_test
    out/nx/frame_stats_test
    # Compare the two separately rounded focus-ramp expressions on ARM too.
    g++ -std=c++20 -O2 -ffp-contract=off packaging/switch/frame_pipeline_test.cpp -o out/nx/frame_pipeline_test
    out/nx/frame_pipeline_test
    python3 packaging/switch/frame_checks_test.py
    python3 -B packaging/switch/ppc_cards_test.py
    g++ -std=c++20 -O2 -pthread packaging/switch/asset_pages_test.cpp -o out/nx/asset_pages_test
    out/nx/asset_pages_test
    g++ -std=c++20 -O2 -ffp-contract=off packaging/switch/rest_mesh_test.cpp -o out/nx/rest_mesh_test
    out/nx/rest_mesh_test
    g++ -std=c++20 -O2 -ffp-contract=off packaging/switch/tu3_kernels_test.cpp -o out/nx/tu3_kernels_test
    out/nx/tu3_kernels_test
    g++ -std=c++20 -O3 -ffp-contract=off packaging/switch/instance_batch_test.cpp -o out/nx/instance_batch_test
    out/nx/instance_batch_test
    g++ -std=c++20 -O2 packaging/switch/render_pool_test.cpp -o out/nx/render_pool_test
    out/nx/render_pool_test
    python3 packaging/switch/tu3_render_test.py
    g++ -std=c++20 -O2 packaging/switch/mission_reads_test.cpp -o out/nx/mission_reads_test
    out/nx/mission_reads_test
    g++ -std=c++20 -O2 -pthread packaging/switch/dlc_headers_test.cpp -o out/nx/dlc_headers_test
    out/nx/dlc_headers_test
    g++ -std=c++20 -O2 -ffp-contract=off -pthread packaging/switch/native_test.cpp -o out/nx/native_test
    out/nx/native_test
    python3 packaging/switch/native_vmx_test.py
    python3 packaging/switch/fps_test.py
    python3 packaging/switch/calibrate_test.py
    python3 packaging/switch/opening_budget_test.py
    python3 packaging/switch/mission09_test.py
    python3 packaging/switch/frame_timeline_test.py
    python3 packaging/switch/wait_test.py
    python3 packaging/switch/verify.py
' 2>&1 | tee out/nx/logs/target-build.log
bash packaging/switch/stage.sh
