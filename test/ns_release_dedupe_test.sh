#!/bin/sh
set -eu

ns=$1
tmp=$(mktemp -d "${TMPDIR:-/tmp}/ns-release-dedupe.XXXXXX")
trap 'rm -rf "$tmp"' EXIT
root="$tmp/SDK tree"
app="$root/bin/App/Resources"
src="$root/share/nscode/app/assets"
mkdir -p "$app" "$src"

# The bundle is scanned before the preferred project files. Each group
# has equal-sized entries, but the two groups have different contents.
dd if=/dev/zero of="$tmp/base" bs=1048576 count=1 2>/dev/null
for name in first second; do
    cp "$tmp/base" "$tmp/$name"
    printf '%-8s' "$name" >>"$tmp/$name"
    cp "$tmp/$name" "$app/$name"
    cp "$tmp/$name" "$src/$name"
done
cp "$tmp/first" "$app/another copy"
cp "$tmp/base" "$src/unique"

"$ns" run scripts/release/dedupe_tree.ns "$root"
for name in first second; do
    cmp "$tmp/$name" "$src/$name"
    cmp "$tmp/$name" "$app/$name"
    test ! -L "$src/$name"
    test -L "$app/$name"
done
cmp "$tmp/first" "$app/another copy"
test -L "$app/another copy"
cmp "$tmp/base" "$src/unique"
test ! -L "$src/unique"
echo 'PASS: SDK deduplication preserves each asset and links only matching files'
