#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
ref=out/nx/ref/Lazarus
rev=b7d1253d370dc90158a30d882d28b64347d218b7
if [[ ! -d $ref/.git ]]; then
    git init -q "$ref"
    git -C "$ref" fetch --depth 1 https://github.com/VibePorter/Lazarus.git "$rev"
    git -C "$ref" checkout -q --detach "$rev"
fi
[[ $(git -C "$ref" rev-parse HEAD) == "$rev" ]] || { echo "Unexpected Switch SDK revision" >&2; exit 1; }
if ! [[ -f $ref/sdk/thirdparty/FFmpeg/config.h ]]; then
    python3 "$ref/tools/fetch_thirdparty.py" --source thirdparty/rexglue-sdk
fi
if ! grep -q 'config_switch_aarch64' "$ref/sdk/thirdparty/FFmpeg/config.h"; then
    git -C "$ref" apply --directory=sdk/thirdparty/FFmpeg --include='*/config.h' patches/ffmpeg-0604b46.patch
    grep -q 'config_switch_aarch64' "$ref/sdk/thirdparty/FFmpeg/config.h"
fi

# The console fork and NG2 share ReXGlue 0.10. Bring the game-specific ABI
# changes across without modifying the desktop submodule.
sdk=thirdparty/rexglue-sdk
overlay=out/nx/ng2-runtime.patch
intrinsics=include/rex/ppc/intrinsics.h
git -C "$sdk" show "c94f5eb:$intrinsics" >out/nx/base.h
git -C "$ref" show "HEAD:sdk/$intrinsics" >out/nx/console.h
git merge-file -p out/nx/console.h out/nx/base.h "$sdk/$intrinsics" >out/nx/merged.h
cmp -s out/nx/merged.h "$ref/sdk/$intrinsics" || cp out/nx/merged.h "$ref/sdk/$intrinsics"
git -C "$sdk" diff c94f5eb HEAD -- \
    include/rex/system/function_dispatcher.h src/system/function_dispatcher.cpp \
    src/system/spin_backoff.cpp src/system/CMakeLists.txt > "$overlay"
if ! git -C "$ref" apply --directory=sdk --reverse --check "$PWD/$overlay" 2>/dev/null; then
    git -C "$ref" apply --directory=sdk "$PWD/$overlay"
fi

for patch in "$PWD"/packaging/switch/{paths,plume,indirect,image_wait,threading,input,uam,filter,async_file,texture_checks,draw_words,present_times,resolve_alias,resolve_spans,image_heap}.patch; do
    if ! git -C "$ref" apply --reverse --check "$patch" 2>/dev/null; then
        git -C "$ref" apply "$patch"
    fi
done
