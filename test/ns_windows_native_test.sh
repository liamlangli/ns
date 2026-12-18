#!/bin/sh
# Run against an unpacked SDK, on Windows or under Wine.
set -eu
sdk=$(CDPATH= cd -- "$1" && pwd)
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
if [ -x "$sdk/bin/ns.exe" ]; then
    ns=$sdk/bin/ns.exe
else
    ns=$sdk/bin/ns
fi
tmp=$(mktemp -d "${TMPDIR:-/tmp}/ns-win-native.XXXXXX")
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"
if [ -n "${WINDIR:-}" ] || [ "$(uname -s)" = "Windows_NT" ]; then
    "$ns" run "$root/test/ns_windows_native_test.ns" "$sdk"
else
    LANG=C.UTF-8 LC_ALL=C.UTF-8 wine "$ns" run "$root/test/ns_windows_native_test.ns" "$sdk"
fi
