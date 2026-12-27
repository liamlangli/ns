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
bin/ns run "$tmp/second.nsc" >"$tmp/result"
bin/nsc demo >"$tmp/reference"
cmp "$tmp/reference" "$tmp/result"
grep 'gpu=true, parity=true' "$tmp/result"
echo "nsc bootstrap passed"
