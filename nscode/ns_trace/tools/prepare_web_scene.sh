#!/bin/sh
set -eu
cd "$(dirname "$0")/.."

ns=${NS_BIN:-../../bin/ns}
blender=${BLENDER_BIN:-blender}
if [ -z "${BLENDER_BIN:-}" ] && ! command -v "$blender" >/dev/null 2>&1 &&
    [ -x /Applications/Blender.app/Contents/MacOS/Blender ]; then
    blender=/Applications/Blender.app/Contents/MacOS/Blender
fi
work=bin/sponza-public
mkdir -p "$work"
if [ ! -s "$work/sponza.zip" ]; then
    curl -fL --retry 2 -o "$work/sponza.zip.tmp" \
        https://casual-effects.com/g3d/data10/common/model/crytek_sponza/sponza.zip
    mv "$work/sponza.zip.tmp" "$work/sponza.zip"
fi
"$blender" -b --python-exit-code 1 --python tools/convert_web_scene.py -- "$work/sponza.zip" "$(pwd)/$work/sponza.glb"
"$ns" run ns_trace_bench --prepare "$work/sponza.glb" "$work/sponza.trace"
