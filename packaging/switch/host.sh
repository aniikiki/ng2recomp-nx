#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
export CC=clang-19 CXX=clang++-19
export PATH=/usr/lib/llvm-19/bin:$PATH
root=$PWD/out/nx
mkdir -p "$root"
"$CXX" -std=c++20 -O1 -I. packaging/switch/snapshot_test.cpp -Wl,--wrap=memcpy -o "$root/snapshot_test"
"$root/snapshot_test"
jobs=${JOBS:-4}
smoke=OFF
if [[ ${1:-} == smoke ]]; then smoke=ON; fi
# The SDK derives the codegen ABI from git tags, even when added as a subdirectory.
export GIT_DIR="$(git -C thirdparty/rexglue-sdk rev-parse --absolute-git-dir)"
export GIT_WORK_TREE="$PWD/thirdparty/rexglue-sdk"
cmake -S packaging/switch/host -B "$root/host" -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_CXX_FLAGS_RELEASE="-O1 -DNDEBUG" -DCMAKE_EXE_LINKER_FLAGS="-fuse-ld=lld" \
    -DCMAKE_SHARED_LINKER_FLAGS="-fuse-ld=lld" -DNG2_NX_SMOKE="$smoke"
if [[ $smoke == ON ]]; then
    unset GIT_DIR GIT_WORK_TREE
    cmake --build "$root/host" -j"$jobs" --target ng2_smoke
    exit
fi
cmake --build "$root/host" -j"$jobs" --target rexglue ng2_dump_image
unset GIT_DIR GIT_WORK_TREE
mkdir -p "$root/shaders"
thirdparty/rexglue-sdk/out/linux-arm64/rexglue codegen ng2_manifest.toml
"$root/host/ng2_dump_image" "$PWD/game_files" default.xex "$root/shaders/default.img"
