#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
mkdir -p assets
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
{
    cat ../../nsc/lexer.ns
    sed '/^use lexer$/d' ../../nsc/parser.ns
    cat ../ns_font/src/img_png.ns src/atlas_codec.ns scripts/receipts.ns scripts/pack.ns
} > "$tmp/pack.ns"
"${NS:-ns}" build "$tmp/pack.ns" -o "$tmp/pack"
"$tmp/pack"
