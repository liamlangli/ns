#!/bin/sh
# Run only in a disposable project, including when testing an older ns.
set -eu
ns=${1:?ns executable}
root=$(mktemp -d "${TMPDIR:-/tmp}/ns-bundle-safety.XXXXXX")
root=$(CDPATH= cd -- "$root" && pwd -P)
trap 'rm -rf "$root"' EXIT
mkdir -p "$root/src" "$root/assets"
printf '%s\n' 'fn main() {}' >"$root/src/main.ns"
write_manifest() {
    printf '%s\n' 'schema = "ns.mod/v2"' 'name = "probe"' 'type = "app"' \
        'source = "src"' 'entry = "main.ns"' 'assets = ["assets"]' "target = \"$1\"" >"$root/ns.mod"
}
write_manifest wasm
awk 'BEGIN { for (i = 0; i < 256; i++) printf "%c", i }' >"$root/assets/tracked.bin"
git -C "$root" init -q
git -C "$root" add assets
dd if=/dev/urandom of="$root/assets/.untracked" bs=128 count=1 >/dev/null 2>&1
cp "$root/assets/tracked.bin" "$root/tracked.bin.orig"
cp "$root/assets/.untracked" "$root/untracked.bin.orig"

verify() {
    cmp -s "$root/assets/tracked.bin" "$root/tracked.bin.orig"
    cmp -s "$root/assets/.untracked" "$root/untracked.bin.orig"
    test ! -e "$root/index.html"
    test ! -e "$root/ns.svg"
    test ! -e "$root/ns-wasm.js"
}

expect_fail() {
    log=$root/fail.log
    if "$ns" "$@" >"$log" 2>&1; then
        echo "FAIL: expected failure: $*" >&2
        cat "$log" >&2
        exit 1
    fi
}

cd "$root"
for out in bin/winprobe.exe bad.wasm bin/../bad.wasm assets/bad.wasm src/bad.wasm; do
    expect_fail build src/main.ns -o "$out"
    grep -Eq 'overlap|\.wasm output' fail.log
    verify
done
expect_fail run --require-native
if [ "$(uname -s)" != "Windows_NT" ] && [ -z "${WINDIR:-}" ]; then
    ln -s "$root" "$root/linked"
    expect_fail build -o linked/bad.wasm
    rm -f "$root/linked"
    mkdir -p "$root/bin"
    ln -s "$root/assets" "$root/bin/assets"
    expect_fail build -o bin/bad.wasm
    rm -f "$root/bin/assets"
    verify
fi
"$ns" build -o bin/good.wasm >/dev/null
test -f "$root/bin/good.wasm"
verify

write_manifest eval
cat >"$root/src/main.ns" <<'NS'
let first = [i32](7)
let early = count_later()
let later = [i32](3)
fn count_later() i32 { return later.len }
fn read_at(i: i32) i32 { return later[i] }
fn main() {
    assert early == 0
    assert count_later() == 3
    assert read_at(8) == 0
}
NS
if "$ns" run >"$root/run.log" 2>&1; then
    echo "FAIL: expected array bounds failure" >&2
    exit 1
fi
grep -q 'index=8 length=3' "$root/run.log"
grep -q 'at read_at' "$root/run.log"
grep -q 'at main' "$root/run.log"

case $(uname -s) in
MINGW* | MSYS* | CYGWIN* | Windows_NT)
    write_manifest exec
    printf '%s\n' 'use std' 'fn main() i32 { print("native probe")' ' return 37 }' >"$root/src/main.ns"
    set +e
    "$ns" run --require-native >"$root/native.log" 2>&1
    code=$?
    set -e
    test "$code" = 37
    grep -q 'native probe' "$root/native.log"
    grep -q 'probe.exe' "$root/native.log"
    test "$(dd if="$root/bin/probe.exe" bs=2 count=1 2>/dev/null)" = "MZ"
    verify
    ;;
esac
echo 'PASS: bundle isolation, strict native run and array diagnostics'
