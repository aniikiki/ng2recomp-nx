#!/usr/bin/env bash
# Build the stock plume Vulkan shaders from the exact TU3 image used for DKSH.
set -euo pipefail
cd "$(dirname "$0")/../../.."
d=$PWD/thirdparty/XenosRecomp
x=$d/XenosRecomp
out=$PWD/out/nx/host/shaders
arch=arm64
if [[ $(uname -m) == x86_64 ]]; then arch=x64; fi
export LD_LIBRARY_PATH="$d/thirdparty/dxc-bin/lib/$arch"
mkdir -p "$out/input"
ln -sfn "$PWD/out/nx/shaders/default.img" "$out/input/default.img"
# Internal shader changes must not recompile the much larger game set.
cache="$out/ng2_shader_cache.cpp"
for input in "$out/input/default.img" "$x"/*.cpp "$x"/*.h "$d/thirdparty/smol-v/source/smolv.cpp" "$LD_LIBRARY_PATH/libdxcompiler.so"; do
    if [[ ! -s $cache || $input -nt $cache ]]; then
        clang++-19 -O2 -DNDEBUG -std=c++17 -fms-extensions -Wno-switch -Wno-null-arithmetic \
           -I"$x" -I"$d/thirdparty/dxc-bin/inc" -I"$d/thirdparty/smol-v/source" \
           -include "$x/pch.h" "$x/main.cpp" "$x/dxc_compiler.cpp" "$x/shader_recompiler.cpp" \
           "$d/thirdparty/smol-v/source/smolv.cpp" -L"$LD_LIBRARY_PATH" -ldxcompiler -lfmt -lxxhash -lzstd \
           -o "$out/XenosRecomp"
        XENOS_NAN_SAFE_OFF=1 "$out/XenosRecomp" "$out/input" "$cache.tmp" "$x/shader_common.h"
        mv "$cache.tmp" "$cache"
        break
    fi
done
for hlsl in src/gpu/shaders/*.hlsl; do
    name=$(basename "$hlsl" .hlsl)
    "$d/thirdparty/dxc-bin/bin/$arch/dxc-linux" -T "${name: -2}_6_0" -E main -DNG2_NX_GAMMA_PAIRS -DNG2_NX_FP16_7E3 -spirv \
        -fvk-use-dx-layout -HV 2021 -Qstrip_debug -Fo "$out/$name.spv" "$hlsl"
    cmake -DINPUT="$out/$name.spv" -DOUTPUT="$out/$name.cpp" -DNAME=g_"$name" -P cmake/embed_spirv.cmake
done
