#!/bin/sh
# Build the original samples with no host compiler available. Only execute
# programs that finish without a display or a free system port in this test.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
nsc=${NSC:-$root/bin/nsc}
samples=${NSC_SAMPLES:-$root/sample/ns}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
unset NS_EXECUTABLE NSC_TIMINGS NSC_FUNCTION_STATS
cd "$tmp"
mkdir bin

count=0
for file in "$samples"/*.ns; do
    name=$(basename "$file" .ns)
    if ! NS_EXECUTABLE=/usr/bin/false "$nsc" build --cpu "$file" -o "$name.nsc" >build.log 2>&1 ||
       ! grep -q 'host=standalone' build.log || ! test "$(head -c 5 "$name.nsc")" = NSCPU; then
        echo "Standalone build failed for $file" >&2
        cat build.log >&2
        exit 1
    fi
    count=$((count + 1))
done
for name in gui shader transpile http_server tcp_echo; do
    test -s "$name.nsc"
done
platform=$(uname -s)
for name in gui shader transpile; do
    case "$platform" in
        Darwin) LC_ALL=C grep -aq 'metal_stdlib' "$name.nsc" ;;
        Linux) LC_ALL=C grep -aq 'gl_Position' "$name.nsc" ;;
    esac
done

# Named struct fields and vector components also occur in the portable shaders.
for target in glsl hlsl wgsl; do
    NS_EXECUTABLE=/usr/bin/false "$nsc" shaders --cpu "--$target" "$samples/shader.ns" -o "$target" >shaders.log
    test -s "$target/vs_main.$target"
    test -s "$target/fs_main.$target"
done

run_sample() {
    "$nsc" run "$1.nsc" >"$1.log" 2>&1 || {
        cat "$1.log" >&2
        exit 1
    }
}

for name in add block container enum expr fib main parse task token union rt; do
    run_sample "$name"
done
test "$(cat add.log)" = '3.00'
test "$(cat fib.log)" = '55'
test "$(cat expr.log)" = '1.00, 2.00'
test "$(cat main.log)" = '1.00, 1.00'
test "$(cat enum.log)" = '1'
test "$(cat block.log)" = 'add result: 8
sub result: 2
capture result: 16
doubled result: 42'
grep -Fxq 'fib(10) = 55' task.log
grep -Fxq 'fib(20) = 6765' task.log
grep -Fxq 'fib(10) + fib(11) = 144' task.log
grep -Fxq 'dispatch result: 1337' task.log
grep -Eq '^cancelled: true task#[0-9]+\[cancelled\]$' task.log

# The first assertion in this example intentionally fails.
status=0
"$nsc" run assert.nsc >assert.log 2>&1 || status=$?
test "$status" = 1
grep -q 'assertion failed' assert.log

mv bin/output.png bin/input.png
run_sample image_copy
grep -Fxq 'loaded 128x128, 4 channels' image_copy.log
grep -Fxq 'saved copy: true' image_copy.log
cmp bin/input.png bin/output.png
echo "PASS: nsc built $count standalone samples and ran all 14 noninteractive cases"
