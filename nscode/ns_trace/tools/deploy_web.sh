#!/bin/sh
# Stage and publish only /ns-trace/ on the personal website.
set -eu
cd "$(dirname "$0")/.."

ns=${NS_BIN:-../../bin/ns}
host=${DEPLOY_HOST:-lang}
origin=${DEPLOY_URL:-https://liamlangli.com}
bundle=bin/ns_trace_web
stage=bin/ns_trace_site

if [ "$#" -gt 1 ] || { [ "$#" -eq 1 ] && [ "$1" != "--stage-only" ]; }; then
    echo "usage: $0 [--stage-only]" >&2
    exit 2
fi

"$ns" build ns_trace_web
mkdir -p "$stage"
rm -f "$stage/sponza-credits.txt" "$stage/assets/sponza.trace" "$stage"/assets/sponza-*.trace.gz
for file in favicon.png ns-wasm.js ns_trace_web.wasm ns_trace_web.wasm.map; do
    test -s "$bundle/$file"
    cp "$bundle/$file" "$stage/$file"
done
runtime_digest=$(shasum -a 256 < "$stage/ns-wasm.js")
runtime_digest=${runtime_digest%% *}
sed -e "s|\"./ns-wasm.js\"|\"./ns-wasm.js?v=$runtime_digest\"|" "$bundle/index.html" > "$stage/index.html"
grep -Fq "ns-wasm.js?v=$runtime_digest" "$stage/index.html"
printf 'Public bundle: %s/%s\n' "$(pwd)" "$stage"
if [ "${1:-}" = "--stage-only" ]; then
    exit 0
fi

release_id=$(date -u +%Y%m%dT%H%M%SZ)
release="/var/www/personal-space/releases/ns-trace-$release_id"
ssh -o BatchMode=yes -o ConnectTimeout=10 "$host" "mkdir '$release'"
COPYFILE_DISABLE=1 tar -C "$stage" -czf - index.html favicon.png ns-wasm.js ns_trace_web.wasm ns_trace_web.wasm.map |
    ssh -o BatchMode=yes -o ConnectTimeout=10 "$host" "tar -xzf - -C '$release'"
ssh -o BatchMode=yes -o ConnectTimeout=10 "$host" "release='$release' sh -s" <<'EOF'
set -eu
wasm=$release/ns_trace_web.wasm
png=$release/favicon.png
html=$release/index.html
test "$(dd if="$wasm" bs=4 count=1 2>/dev/null)" = "$(printf '\0asm')"
test "$(dd if="$png" bs=8 count=1 2>/dev/null | od -An -tx1 | tr -d ' \n')" = "89504e470d0a1a0a"
grep -Fq favicon.png "$html"
grep -Fq ns_trace_web.wasm "$html"
if grep -Fq '{{wasm}}' "$html"; then
    echo "index.html still contains {{wasm}}" >&2
    exit 1
fi
live=/var/www/ns-trace
if [ -e "$live" ] && [ ! -L "$live" ]; then
    echo "Refusing to replace existing directory $live" >&2
    exit 1
fi
pending=/var/www/.$(basename "$release")-next
ln -s "$release" "$pending"
mv -T "$pending" "$live"
if [ -L "$pending" ]; then
    rm -f "$pending"
fi
EOF

# Compare what the origin serves against the staged files.
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
for file in index.html favicon.png ns-wasm.js ns_trace_web.wasm; do
    curl -fsS --compressed --max-time 120 "$origin/ns-trace/$file?release=$release_id" -o "$tmp/download"
    cmp "$stage/$file" "$tmp/download"
done
printf 'Published %s/ns-trace/\n' "$origin"
