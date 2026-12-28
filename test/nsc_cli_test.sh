#!/bin/sh
# Exercise the public launcher and native compiler from outside the checkout.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
nsc=$root/bin/nsc
ns=$root/bin/ns
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
unset NS_EXECUTABLE NSC_TIMINGS NSC_FUNCTION_STATS
cd "$tmp"

expect_failure() {
    if "$@" >"$tmp/error.log" 2>&1; then
        echo "unexpected success: $*" >&2
        exit 1
    fi
}

# Standalone compilation must work with the host disabled. During a run
# the runtime may only see a bytecode image, never the original source.
cat >runtime <<'SHIM'
#!/bin/sh
set -eu
test "$1" = run
test "$(head -c 5 "$2")" = NSCPU
exec "$RUNTIME_NS" "$@"
SHIM
chmod +x runtime
export RUNTIME_NS="$ns"
"$nsc" run --help | grep -q 'nsc run '
"$nsc" build --help | grep -q 'nsc build '
mkdir "loose files"
cd "loose files"
echo 'this sibling is not imported' >broken.ns
echo 'fn base() i32 { return 20 }' >base.ns
printf '%s\n' 'use base' 'fn double_base() i32 { return base() * 2 }' >math.ns
cat >main.ns <<'NS'
use std
use math
let value = double_base()
fn answer() i32 { return value + 1 }
print("{answer()}\n")
value = value + 1
let second = answer()
fn main() { print(`{second}\n`) }
NS
printf '41\n42\n' >expected
NS_EXECUTABLE=/usr/bin/false "$nsc" check main.ns
test ! -d bin
NS_EXECUTABLE="$tmp/runtime" "$nsc" run >actual
cmp expected actual
NS_EXECUTABLE=/usr/bin/false "$nsc" build --cpu main.ns
ln bin/main.nsc original
"$nsc" build --cpu main.ns
test original -ef bin/main.nsc
"$nsc" build --cpu --force main.ns
test ! original -ef bin/main.nsc
cmp original bin/main.nsc
"$nsc" run bin/main.nsc >actual
cmp expected actual
"$nsc" build main.ns --force --output "bin/other image"
cmp bin/main.nsc "bin/other image"
"$nsc" run "bin/other image" >actual
cmp expected actual
"$nsc" run --hybrid main.ns >actual
cmp expected actual
"$nsc" run "$root/sample/ns/main.ns" >actual
"$ns" run "$root/sample/ns/main.ns" >expected
cmp expected actual
printf '%s\n' 'use std' 'print("just a script\n")' >script.ns
test "$("$nsc" run script.ns)" = "just a script"
cat >stdin.ns <<'NS'
use os
use std
fn read_byte() i32 {
    let byte = os_stdin_byte()
    print("{byte}")
    return byte
}
let first = read_byte()
NS
test "$(printf 'X' | "$nsc" run stdin.ns)" = 88
printf '%s\n' 'fn helper() i32 { return 0 }' >helper.ns
"$nsc" run helper.ns
cat >constants.ns <<'NS'
use std
lit q: fp4 = (-0.25) as fp4
lit decoded = q as f32
lit size = (2 * 7 + 3) as u64
lit chained = ((3.5 as i32) * 2) as u64 as i32
assert fp4_bits(q) == 8ub
assert f32_bits(decoded) == 0x80000000u
assert size == 17ul
assert chained == 6
NS
"$nsc" run --cpu constants.ns
cat >shader_script.ns <<'NS'
use std
use shader
fn cs_main() void {
    let gid = shader_global_id_x()
    shader_buffer_store_f32(0, gid, 1.0)
}
assert shader_transpile_stage(cs_main, "msl", "compute").len > 100
let shader_text = shader_transpile_stage(cs_main, "msl", "compute")
assert shader_text.len > 100
print("shader linked\n")
NS
test "$("$nsc" run --cpu shader_script.ns)" = 'shader linked'
expect_failure "$nsc" run broken.ns
expect_failure "$nsc" run absent.ns
expect_failure "$nsc" build main.ns -o
expect_failure "$nsc" build --hybrid --standalone main.ns
expect_failure "$nsc" run --manifest main.ns
expect_failure "$nsc" check --target

cd "$tmp"
mkdir -p app/src/nested/test app/src/ignored app/test app/tool
cat >app/ns.mod <<'MOD'
schema = "ns.mod/v2"
name = "multi"
type = "cli"
source = "src"
exclude = ["src/ignored/*.ns"]

[[targets]]
name = "tool"
entry = "nested/tool.ns"
output = "named"
exclude = ["desktop.ns"]

[[targets]]
name = "desktop"
default = true
entry = "app.ns"
target = "exec"
exclude = ["src/nested/"]
MOD
echo 'not source' >app/src/nested/test/bad.ns
echo 'not source' >app/src/ignored/bad.ns
echo 'fn label() str { return "tool" }' >app/src/nested/common.ns
echo 'fn label() str { return "desktop" }' >app/src/desktop.ns
echo 'fn shared() i32 { return 42 }' >app/src/shared.ns
cat >app/src/app.ns <<'NS'
use std
use os
fn main() {
    assert shared() == 42
    print(label() + "|" + os_env("NS_ARGC") + "|")
    print(os_env("NS_ARG0") + "|" + os_env("NS_ARG1") + "|")
    print(os_env("NS_ARG2") + "|" + os_env("NS_ARG3") + "|" + os_env("NS_ARG4"))
}
NS
cat >app/src/nested/tool.ns <<'NS'
use std
use os
fn main() {
    assert shared() == 42
    print(label() + "|" + os_env("NS_ARG0"))
}
NS
cd app
"$nsc" check
"$nsc" check tool
"$nsc" check . --target tool
test ! -d bin
test "$("$nsc" run)" = 'desktop|0|||||'
test "$("$nsc" run --cpu -- --gpu 'a b' '' '测')" = 'desktop|4|--gpu|a b||测|'
test "$("$nsc" run --target tool -- --session)" = 'tool|--session'
test "$("$nsc" run tool -- --verify)" = 'tool|--verify'
test "$("$nsc" run tool -- --)" = 'tool|--'
test "$("$nsc" run tool --help)" = 'tool|--help'
test "$("$nsc" run ./src/../src/nested/tool.ns hello)" = 'tool|hello'
test "$(cd src/nested && "$nsc" run tool)" = 'tool|'
expect_failure "$nsc" run missing
grep -q 'unknown target `missing`' "$tmp/error.log"
grep -q 'tool, desktop' "$tmp/error.log"
expect_failure "$nsc" build -o bin/ambiguous
expect_failure "$nsc" check --target missing
expect_failure "$nsc" run --target missing .
test ! -e bin/desktop/desktop.nsc
"$nsc" build src/nested/tool.ns --cpu
test -f bin/tool/named.nsc
test ! -e bin/desktop/desktop.nsc
"$nsc" build --target tool -o bin/chosen.nsc
cmp bin/tool/named.nsc bin/chosen.nsc
"$nsc" build
test -f bin/desktop/desktop.nsc
"$nsc" build tool -o bin/bare.nsc
cmp bin/bare.nsc bin/chosen.nsc
"$nsc" run bin/desktop/desktop.nsc -- --cpu 'two words' '' 'x
y' >actual
printf 'desktop|4|--cpu|two words||x\ny|' >expected
cmp expected actual

# An undeclared file must never silently select the project's main.
printf '%s\n' 'use std' 'fn main() { print("explicit") }' >extra.ns
test "$("$nsc" run extra.ns)" = explicit
printf '%s\n' 'use std' 'fn main() { assert false }' >extra.ns
"$nsc" check extra.ns
expect_failure "$nsc" run extra.ns
grep -q 'assertion failed' "$tmp/error.log"
echo 'fn main() i32 { return "bad" }' >extra.ns
expect_failure "$nsc" run extra.ns
expect_failure "$nsc" build extra.ns -o bin/chosen.nsc
cmp bin/bare.nsc bin/chosen.nsc
test -z "$(find bin -name '.nsc-run-*' -print)"

echo 'fn main() i32 { return shared() - 42 }' >test/ok_test.ns
(cd src/nested && "$nsc" test --cpu)
echo 'fn main() i32 { return 7 }' >test/fail_test.ns
expect_failure "$nsc" test --cpu test/fail_test.ns
grep -q 'fail_test.ns: FAIL' "$tmp/error.log"
"$nsc" build test/fail_test.ns -o bin/test-image
"$nsc" run bin/test-image
expect_failure "$nsc" test bin/test-image
"$nsc" build test/ok_test.ns -o bin/test-image
"$nsc" test bin/test-image
mkdir child
(cd child && expect_failure "$nsc" run)
printf '%s\n' 'use std' 'fn main() { print("local") }' >child/main.ns
test "$(cd child && "$nsc" run)" = local
cd "$tmp"
test "$("$nsc" run --target tool app hi)" = 'tool|hi'
"$nsc" profile app >profile.log
test -s app/bin/ns.profile

# An app with packaged resources must resolve them identically from the
# source tree and its default image. A CLI still resolves caller paths.
mkdir -p resources/src resources/data
printf project >resources/data/marker
printf caller >marker
cat >resources/ns.mod <<'MOD'
schema = "ns.mod/v2"
name = "resources"
type = "app"
source = "src"
assets = ["data"]
[[targets]]
name = "desktop"
entry = "desktop.ns"
default = true
[[targets]]
name = "tool"
type = "cli"
entry = "tool.ns"
MOD
cat >resources/src/desktop.ns <<'NS'
use os
use std
fn main() { print(os_read_file("data/marker")) }
NS
cat >resources/src/tool.ns <<'NS'
use os
use std
fn main() { print(os_read_file("marker")) }
NS
NS_EXECUTABLE=/usr/bin/false "$nsc" build resources
test "$(NS_EXECUTABLE=./runtime "$nsc" run resources)" = project
test "$(NS_EXECUTABLE=./runtime "$nsc" run resources/bin/desktop/desktop.nsc)" = project
test "$(NS_EXECUTABLE=./runtime "$nsc" run --target tool resources)" = caller
test "$(NS_EXECUTABLE=./runtime "$nsc" run resources/bin/tool/tool.nsc)" = caller

# These targets exercise host-side shader invocation, constant casts and
# the generated Metal kernels against the project's reference results.
cd "$root/test/compute_parity"
"$nsc" run --cpu vector_cpu
expect_failure "$nsc" run --cpu reduction_cpu
grep -q 'shader_host_workgroup.*AST interpreter' "$tmp/error.log"
if [ "$(uname -s)" = Darwin ]; then
    "$nsc" run --cpu vector_metal
fi
echo 'PASS: nsc run, build, check, profile and test use the selected NSCPU program.'
