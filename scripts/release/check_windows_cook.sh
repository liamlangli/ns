#!/bin/sh
# Exercise both Windows drive spellings on C: instead of Wine's Unix Z: alias.
set -eu
sdk=/work/home/.ns
ns="$sdk/bin/ns.exe"
nsc="$sdk/bin/nsc.exe"
cook="$sdk/bin/ns_cook.exe"
export NS_HOME=Z:/work/home
work=$(mktemp -d "${WINEPREFIX:-$HOME/.wine}/drive_c/NS cook 模型.XXXXXX")
trap 'rm -rf "$work"' EXIT
trap 'exit 1' INT TERM HUP
back="C:\\${work##*/}"
forward="C:/${work##*/}"
icon=/work/src/nscode/ns_vision/assets/ns_vision.png
asset="res/tex/icon.png"
mkdir -p "$work/art/res/tex" "$work/out/res/tex"
cp "$icon" "$work/art/$asset"
cp "$icon" "$work/out/$asset"
cat > "$work/art/ns.mod" <<'MOD'
schema = "ns.mod/v2"
name = "art"
assets = ["res\\tex"]
[cook.windows]
format = "bc3"
max_size = 32
include = ["res/tex/*"]
MOD

wine "$cook" "$back\\art\\" windows "$back\\out"
test ! -e "$work/out/$asset"
reference="$work/out/$asset.nstex"
test "$(wc -c < "$reference")" -eq 1056
test "$(head -c 4 "$reference")" = NSTX
rm -rf "$work/art/bin/.ns-cook"
wine "$ns" cook "$forward/art" --platform windows --output "$forward/art/bin/resources/"
cmp "$reference" "$work/art/bin/resources/$asset.nstex"
(cd "$work/art" && wine "$ns" cook --platform windows --output 'bin\relative')
cmp "$reference" "$work/art/bin/relative/$asset.nstex"

# Compile the shipped sources in a disposable project. Check a fresh standalone
# encode, followed by a cache hit through the compiled image.
cp -R "$sdk/share/nscode/ns_cook" "$work/cooker"
cd "$work"
export NS_COOK_ROOT="$forward/cooker"
rm -rf art/bin/.ns-cook
wine "$nsc" run cooker -- "$forward\\art" windows "$back/from-source"
wine "$nsc" build cooker -o cook.nsc > build.log
grep -q 'host=standalone' build.log
wine "$nsc" run cook.nsc -- "$back\\art" windows "$forward/from-image" > cached.log
test ! -s cached.log
cmp "$reference" "from-source/$asset.nstex"
cmp "$reference" "from-image/$asset.nstex"

reject() {
    if wine "$cook" "$1" windows "$2" > reject.log 2>&1 || ! grep -Fq "$3" reject.log; then
        cat reject.log >&2
        echo "Unexpected ns_cook result for '$1' -> '$2'" >&2
        exit 1
    fi
}
reject 'C:art' "$forward/out" 'absolute paths'
reject "$back\\art" "$forward/art\\..\\bad" 'absolute paths'
reject "$back\\art" "c:/${work##*/}/./ART/" 'separate generated'
reject "$back\\art" "$forward/art/res" 'separate generated'
reject "$back\\art" "$forward" 'separate generated'
reject "$back\\art" 'C:\' 'separate generated'
cmp "$icon" "art/$asset"
test ! -e "art/$asset.nstex"
mv art 'Art Ä'
reject "$back\\Art Ä" "$forward/art ä" 'separate generated'
reject "$back\\Art Ä" "$forward/art ä/new" 'separate generated'
rm -rf 'Art Ä/bin'
wine "$cook" "$back\\Art Ä" windows "$forward/art ä/bin/allowed"
cmp "$reference" "Art Ä/bin/allowed/$asset.nstex"
cmp "$icon" "Art Ä/$asset"
test ! -e "Art Ä/$asset.nstex"
echo 'PASS: Windows ns_cook drive paths, ns cook, standalone nsc, BC3 cache and source protection'
