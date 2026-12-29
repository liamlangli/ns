#!/bin/sh
# End-to-end packaging using Xcode's encoder and real PNGs, without Pillow.
set -eu
tool=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
root=$(CDPATH= cd -- "$tool/../.." && pwd)
launcher=${1:-"$tool/ns_cook"}
NS_EXECUTABLE=${NS_EXECUTABLE:-"$root/bin/ns"}
export NS_EXECUTABLE
if ! xcrun --find textureconverter >/dev/null 2>&1; then
    echo 'ns_cook integration: skipped (Xcode textureconverter unavailable)'
    exit 0
fi
temporary=$(mktemp -d "${TMPDIR:-/tmp}/ns_cook cook's test.XXXXXX")
trap 'rm -rf "$temporary"' EXIT HUP INT TERM
mkdir -p "$temporary/res/tex" "$temporary/bin/output/res/tex"
cp "$root/nscode/ns_vision/assets/ns_vision.png" "$temporary/res/tex/icon's name.png"
cp "$root/nscode/ns_vision/assets/ns_vision.png" "$temporary/res/tex/skip.png"
cp "$temporary/res/tex/skip.png" "$temporary/bin/output/res/tex/skip.png"
printf stale > "$temporary/bin/output/res/tex/skip.png.nstex"
cat > "$temporary/ns.mod" <<'EOF'
schema = "ns.mod/v2"
name = "ns-cook-run-test"
version = "0.1.0"
type = "app"
target = "exec"
source = "src"
entry = "main.ns"
assets = ["res"]
[cook.ios]
format = "astc_6x6"
max_size = 32
include = ["res/tex/*"]
exclude = ["res/tex/skip.png"]
[cook.macos]
format = "astc_4x4"
max_size = 0
srgb = true
include = ["res/tex/*"]
exclude = ["res/tex/skip.png"]
EOF
mkdir -p "$temporary/src"
cat > "$temporary/src/main.ns" <<'EOF'
use os
use std
fn main() {
    assert os_file_size("res/tex/icon's name.png.nstex") > 32
    assert os_file_size("res/tex/icon's name.png") < 0
    assert os_file_size("res/tex/skip.png") > 0
    print("ns_cook native run passed\n")
}
EOF
cp "$temporary/res/tex/icon's name.png" "$temporary/bin/output/res/tex/icon's name.png"
NS_ASTCENC=/missing/astcenc \
    "$launcher" "$temporary" iphonesimulator "$temporary/bin/output"
test -s "$temporary/bin/output/res/tex/icon's name.png.nstex"
test ! -e "$temporary/bin/output/res/tex/icon's name.png"
test ! -e "$temporary/bin/output/res/tex/skip.png.nstex"
test -s "$temporary/bin/output/res/tex/skip.png"
cmp "$root/nscode/ns_vision/assets/ns_vision.png" "$temporary/res/tex/icon's name.png"
cp "$temporary/bin/output/res/tex/icon's name.png.nstex" "$temporary/first.nstex"
"$launcher" "$temporary" ios "$temporary/bin/output" > "$temporary/cached.log"
test ! -s "$temporary/cached.log"
cmp "$temporary/first.nstex" "$temporary/bin/output/res/tex/icon's name.png.nstex"
"$launcher" "$temporary" macosx "$temporary/bin/mac-output"
format=$(od -An -tu4 -j8 -N4 "$temporary/bin/mac-output/res/tex/icon's name.png.nstex" | tr -d ' ')
test "$format" = 69
# Public ns cook and native app runs must reach the same tool.
NS_ASTCENC=/missing/astcenc \
    "$NS_EXECUTABLE" cook "$temporary" --platform macos --output "$temporary/bin/driver-output"
cmp "$temporary/bin/mac-output/res/tex/icon's name.png.nstex" "$temporary/bin/driver-output/res/tex/icon's name.png.nstex"
NS_ASTCENC=/missing/astcenc \
    "$NS_EXECUTABLE" run "$temporary" > "$temporary/run.log" 2>&1
grep -q 'ns_cook native run passed' "$temporary/run.log"
mkdir -p "$temporary/bin/linked-output"
ln -s "$temporary/res" "$temporary/bin/linked-output/res"
if "$launcher" "$temporary" ios "$temporary/bin/linked-output" > "$temporary/symlink.log" 2>&1; then
    echo 'Symlink into source assets unexpectedly accepted' >&2
    exit 1
fi
test ! -e "$temporary/res/tex/icon's name.png.nstex"
cmp "$root/nscode/ns_vision/assets/ns_vision.png" "$temporary/res/tex/icon's name.png"
# One source atlas, one uploadable picture, one exact CPU data image.
# The two Web packs can have different resolutions but must cover the same set.
cp "$temporary/res/tex/skip.png" "$temporary/res/input.PNG"
printf metadata > "$temporary/res/manifest.json"
cat > "$temporary/ns.mod" <<'EOF'
assets = ["res"]
[cook.package]
strict = true
source_only = ["res/input.PNG"]
allow_raw = ["res/tex/skip.png"]
[cook.wasm]
max_size = 32
[cook.wasm_mobile]
max_size = 16
[cook.macos]
max_size = 32
EOF
out="$temporary/bin/web"
mkdir -p "$out"
cp -R "$temporary/res" "$out/"
original="res/tex/icon's name.png"
cp "$out/$original" "$out/$original.nstex"
# A failure in the second encoder must leave the whole staged input set intact.
if NS_ASTCENC=/missing/astcenc "$launcher" "$temporary" web "$out" > "$temporary/encoder.log" 2>&1; then
    echo 'missing ASTC encoder unexpectedly accepted' >&2
    exit 1
fi
cmp "$temporary/$original" "$out/$original"
cmp "$temporary/res/input.PNG" "$out/res/input.PNG"
"$NS_EXECUTABLE" cook "$temporary" --platform web --output "$out"
test "$(od -An -tu4 -j8 -N4 "$out/bc/$original.nstex" | tr -d ' ')" = 47
test "$(od -An -tu4 -j8 -N4 "$out/astc/$original.nstex" | tr -d ' ')" = 68
test "$(od -An -tu4 -j12 -N4 "$out/astc/$original.nstex" | tr -d ' ')" = 16
test ! -e "$out/res/input.PNG"
test ! -e "$out/$original"
test ! -e "$out/$original.nstex"
test ! -e "$out/bc/res/input.PNG.nstex"
test ! -e "$out/astc/res/tex/skip.png.nstex"
cmp "$temporary/res/tex/skip.png" "$out/res/tex/skip.png"
cmp "$temporary/res/manifest.json" "$out/res/manifest.json"
cmp "$temporary/res/input.PNG" "$temporary/$original"
# A cache file with a valid-looking header but no payload must be regenerated.
for cached in "$temporary"/bin/.ns-cook/wasm/*.nstex; do
    head -c 32 "$cached" > "$temporary/header"
    cp "$temporary/header" "$cached"
done
"$launcher" "$temporary" wasm "$temporary/bin/repaired"
cmp "$out/bc/$original.nstex" "$temporary/bin/repaired/$original.nstex"
mac="$temporary/bin/strict"
mkdir -p "$mac"
cp -R "$temporary/res" "$mac/"
"$launcher" "$temporary" macos "$mac"
test ! -e "$mac/$original"
test ! -e "$mac/res/input.PNG"
test -s "$mac/$original.nstex"
test -s "$mac/res/tex/skip.png"
# The Web target must refuse variant symlinks and asymmetric selections.
mkdir "$temporary/bin/unsafe"
ln -s "$temporary" "$temporary/bin/unsafe/astc"
if "$launcher" "$temporary" web "$temporary/bin/unsafe" > "$temporary/variant.log" 2>&1; then exit 1; fi
grep -q 'symlink' "$temporary/variant.log"
cat > "$temporary/ns.mod" <<'EOF'
assets = ["res"]
[cook.wasm]
[cook.wasm_mobile]
exclude = ["res/tex/skip.png"]
EOF
if "$launcher" "$temporary" web "$out" > "$temporary/different.log" 2>&1; then exit 1; fi
grep -q 'web texture sets differ' "$temporary/different.log"
cat > "$temporary/ns.mod" <<'EOF'
assets = ["res"]
[cook.package]
strict = true
[cook.macos]
include = ["res/tex/*"]
EOF
if "$launcher" "$temporary" macos "$mac" > "$temporary/strict.log" 2>&1; then exit 1; fi
grep -q 'image has no package rule: res/input.PNG' "$temporary/strict.log"
cat > "$temporary/ns.mod" <<'EOF'
assets = ["res"]
[cook.package]
strict = true
source_only = ["res/input.PNG"]
[cook.macos]
include = ["res/tex/*", "res/packed/*"]
EOF
cp "$temporary/res/input.PNG" "$mac/res/input.PNG"
if "$launcher" "$temporary" macos "$mac" > "$temporary/missing.log" 2>&1; then exit 1; fi
grep -q 'no texture matched required include' "$temporary/missing.log"
cmp "$temporary/res/input.PNG" "$mac/res/input.PNG"
cmp "$temporary/res/input.PNG" "$temporary/$original"
echo 'native and dual Web texture cooking: all assertions passed'
