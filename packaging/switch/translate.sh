#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
d=thirdparty/XenosRecomp
x=$d/XenosRecomp
out=out/nx/shaders
mkdir -p "$out"
clang++-19 -O2 -DNDEBUG -std=c++17 -fms-extensions -Wno-switch -Wno-null-arithmetic \
   -I"$x" -I"$d/thirdparty/dxc-bin/inc" -I"$d/thirdparty/smol-v/source" \
   -include "$x/pch.h" packaging/switch/host/translate.cpp "$x/shader_recompiler.cpp" \
   -lfmt -lxxhash -o "$out/translate"
"$out/translate" "$out/default.img" "$x/shader_common.h" "$out/hlsl"
