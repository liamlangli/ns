#!/bin/sh
# From the repository root, assemble a renderer-only project. No Scope VM,
# desktop capture, network, audio, app launcher or settings UI.
set -eu
dest=${1:?destination}
vision=nscode/ns_vision
mkdir -p "$dest/src"
for file in main benchmark camera environment math render scene shaders state storm_blades \
    storm_grass storm_meadow storm_motion storm_sky text warehouse_sky warehouse_tex; do
    cp "$vision/src/$file.ns" "$dest/src/"
done
cp "$vision/scripts/portable.ns" "$dest/src/portable.ns"
cat > "$dest/ns.mod" <<'MOD'
name = "ns_vision"
type = "cli"
source = "src"
entry = "main.ns"
target = "exec"
MOD
