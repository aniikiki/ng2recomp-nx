#!/usr/bin/env bash
# Place only the launchable NRO and the player's extracted disc under switch/.
set -euo pipefail
cd "$(dirname "$0")/../.."
dest=out/nx/sd/switch/ng2-runtime
nro=out/nx/switch/ng2-startup.nro
test -s "$nro"
mkdir -p "$dest"
if [[ ! -d "$dest/disc" ]]; then
    if [[ $(uname) == Darwin ]]; then
        cp -cR game_files "$dest/disc"
    else
        cp -R --reflink=auto game_files "$dest/disc"
    fi
fi
for file in default.xex default.xexp; do
    cmp "game_files/$file" "$dest/disc/$file"
done
cp "$nro" "$dest/"
echo "$PWD/$dest"
