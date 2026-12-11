#!/bin/sh
# Stage and publish only /ns-trace/ on the personal website.
set -eu
cd "$(dirname "$0")/.."

ns=${NS_BIN:-../../bin/ns}
host=${DEPLOY_HOST:-lang}
origin=${DEPLOY_URL:-https://liamlangli.com}
bundle=bin/ns_trace_web
stage=bin/ns_trace_site
scene=bin/sponza-public/sponza.trace

if [ "$#" -gt 1 ] || { [ "$#" -eq 1 ] && [ "$1" != "--stage-only" ]; }; then
    echo "usage: $0 [--stage-only]" >&2
    exit 2
fi

if [ ! -s "$scene" ]; then
    sh tools/prepare_web_scene.sh
fi
"$ns" build ns_trace_web
mkdir -p "$stage/assets"
# Publish a losslessly compressed cache under a content-addressed URL.
packed=$(mktemp "$stage/assets/.sponza.XXXXXXXX")
trap 'rm -f "$packed"' EXIT
trap 'exit 1' HUP INT TERM
gzip -n -9 -c "$scene" > "$packed"
digest=$(shasum -a 256 < "$packed")
digest=${digest%% *}
scene_asset="assets/sponza-$digest.trace.gz"
scene_bytes=$(wc -c < "$scene" | tr -d '[:space:]')
chmod 644 "$packed"
mv "$packed" "$stage/$scene_asset"
cp web/sponza-credits.txt "$stage/sponza-credits.txt"
for file in favicon.png ns-wasm.js ns_trace_web.wasm ns_trace_web.wasm.map; do
    test -s "$bundle/$file"
    cp "$bundle/$file" "$stage/$file"
done
runtime_digest=$(shasum -a 256 < "$stage/ns-wasm.js")
runtime_digest=${runtime_digest%% *}
sed -e "s|data-scene=\"auto\" data-scene-bytes=\"0\"|data-scene=\"./$scene_asset\" data-scene-bytes=\"$scene_bytes\"|" \
    -e "s|\"./ns-wasm.js\"|\"./ns-wasm.js?v=$runtime_digest\"|" "$bundle/index.html" > "$stage/index.html"
grep -Fq "data-scene=\"./$scene_asset\"" "$stage/index.html"
grep -Fq "ns-wasm.js?v=$runtime_digest" "$stage/index.html"
# Old generated scene files aren't part of the staged bundle.
for old in "$stage/assets/sponza.trace" "$stage"/assets/sponza-*.trace.gz; do
    if [ "$old" != "$stage/$scene_asset" ]; then rm -f "$old"; fi
done
printf 'Public bundle: %s/%s\n' "$(pwd)" "$stage"
if [ "${1:-}" = "--stage-only" ]; then
    exit 0
fi

release_id=$(date -u +%Y%m%dT%H%M%SZ)
release="/var/www/personal-space/releases/ns-trace-$release_id"
ssh -o BatchMode=yes -o ConnectTimeout=10 "$host" "mkdir '$release'"
COPYFILE_DISABLE=1 tar -C "$stage" -czf - index.html favicon.png ns-wasm.js ns_trace_web.wasm ns_trace_web.wasm.map sponza-credits.txt "$scene_asset" |
    ssh -o BatchMode=yes -o ConnectTimeout=10 "$host" "tar -xzf - -C '$release'"
ssh -o BatchMode=yes -o ConnectTimeout=10 "$host" python3 - "$release" "$scene_asset" "$scene_bytes" <<'PY'
from pathlib import Path
import gzip
import os
import sys

release = Path(sys.argv[1])
scene, decoded_size = sys.argv[2], int(sys.argv[3])
assert (release / "ns_trace_web.wasm").read_bytes().startswith(b"\0asm")
assert (release / "favicon.png").read_bytes().startswith(b"\x89PNG\r\n\x1a\n")
html = (release / "index.html").read_text()
assert "favicon.png" in html and "ns_trace_web.wasm" in html and "{{wasm}}" not in html
assert f'data-scene="./{scene}" data-scene-bytes="{decoded_size}"' in html
assert (release / "sponza-credits.txt").stat().st_size > 0
with gzip.open(release / scene, "rb") as cache:
    cache.seek(decoded_size - 96)
    assert cache.read(4) == b"NTRC"
    assert len(cache.read(93)) == 92
live = Path("/var/www/ns-trace")
if live.exists() and not live.is_symlink():
    raise SystemExit(f"Refusing to replace existing directory {live}")
pending = Path("/var/www") / f".{release.name}-next"
pending.symlink_to(release, target_is_directory=True)
try:
    os.replace(pending, live)
finally:
    if pending.is_symlink():
        pending.unlink()
PY

# Compare what the origin serves against the staged files.
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
for file in index.html favicon.png ns-wasm.js ns_trace_web.wasm sponza-credits.txt "$scene_asset"; do
    curl -fsS --compressed --max-time 120 "$origin/ns-trace/$file?release=$release_id" -o "$tmp/download"
    cmp "$stage/$file" "$tmp/download"
done
printf 'Published %s/ns-trace/\n' "$origin"
