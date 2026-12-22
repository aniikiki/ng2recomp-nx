#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
root=$PWD/out/nx
cmake -S packaging/switch -B "$root/switch" -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_TOOLCHAIN_FILE="$root/ref/Lazarus/tools/switch/cmake/switch-devkitA64.cmake" \
    -DCMAKE_CXX_FLAGS_RELEASE="-O2 -DNDEBUG"
cmake --build "$root/switch" -j"${JOBS:-4}" --target "$@"
