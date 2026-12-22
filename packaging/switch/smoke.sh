#!/usr/bin/env bash
# Run after build.sh. The host test exercises shared game hooks under
# Lavapipe. The NRO still has to be tested separately on Horizon.
set -euo pipefail
cd "$(dirname "$0")/../.."
test -s out/nx/shaders/default.img && test -s generated/default/sources.cmake || {
    echo "Run packaging/switch/build.sh first to prepare TU3." >&2
    exit 1
}
out=out/nx/smoke/$(date +%Y%m%d-%H%M%S)
seconds=${1:-100}
if [[ $seconds == chapter ]]; then
    export NG2_NX_TEST=chapter
    seconds=${2:-3600}
fi
mkdir -p out/nx/smoke
docker build --target smoke -t ng2-nx:smoke - <packaging/switch/Dockerfile
echo "Test directory: $PWD/$out"
docker run --rm --network none -v "$PWD:/work" -w /work -e JOBS="${JOBS:-4}" \
    -e GIT_CONFIG_COUNT=1 -e GIT_CONFIG_KEY_0=safe.directory \
    -e GIT_CONFIG_VALUE_0=/work/thirdparty/rexglue-sdk \
    -e NG2_PAD_SCRIPT -e NG2_SHOTS -e LP_NUM_THREADS -e NG2_NX_TEST -e NG2_SKIP_CUTSCENES ng2-nx:smoke \
    bash -ec 'bash packaging/switch/host.sh smoke
              bash packaging/switch/host/run-smoke.sh "$1" "$2"' inner "$seconds" "$out"
