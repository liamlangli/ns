#!/bin/sh
# Compare a native nsc build to the same build performed by its NSCPU image.
set -eu
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
export NS_EXECUTABLE=/usr/bin/false
bin/nsc check nsc
bin/nsc build nsc --standalone --verify -o "$tmp/first.nsc"
bin/ns run "$tmp/first.nsc" -- build nsc --standalone --gpu -o "$tmp/second.nsc"
cmp "$tmp/first.nsc" "$tmp/second.nsc"
bin/nsc shaders nsc --cpu --hlsl -o "$tmp/host"
bin/ns run "$tmp/second.nsc" -- shaders nsc --cpu --hlsl -o "$tmp/self"
diff -qr "$tmp/host" "$tmp/self"
unset NS_EXECUTABLE
printf 'let value = 40\nvalue + 2\n' >"$tmp/input"
bin/ns run "$tmp/second.nsc" <"$tmp/input" >"$tmp/result"
bin/nsc <"$tmp/input" >"$tmp/reference"
cmp "$tmp/reference" "$tmp/result"
grep -x '42' "$tmp/result"
echo "nsc bootstrap passed"
