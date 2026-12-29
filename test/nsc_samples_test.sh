#!/bin/sh
# Build the samples with no host compiler available. Only execute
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
test -s http_server.nsc
test -s tcp_echo.nsc
platform=$(uname -s)
for name in gradient hilbert; do
    case "$platform" in
        Darwin) LC_ALL=C grep -aq 'metal_stdlib' "$name.nsc" ;;
        Linux) LC_ALL=C grep -aq 'gl_Position' "$name.nsc" ;;
    esac
    for target in glsl hlsl wgsl; do
        out="$name-$target"
        NS_EXECUTABLE=/usr/bin/false "$nsc" shaders --cpu "--$target" "$samples/$name.ns" -o "$out" >shaders.log
        test -s "$out/vs_main.$target"
        test -s "$out/fs_main.$target"
    done
done

# image_copy reads the PNG produced by ray_sphere.
for name in syntax tasks ray_sphere image_copy; do
    "$nsc" run "$name.nsc" >"$name.log" 2>&1 || {
        cat "$name.log" >&2
        exit 1
    }
done
test "$(cat syntax.log)" = 'sum = 3.00
fib(10) = 55
permission bits = 3
point sum = 4.00, 6.00
amy is 32
shifted = 16, doubled = 42'
grep -Fxq 'fib(10) = 55' tasks.log
grep -Fxq 'fib(20) = 6765' tasks.log
grep -Fxq 'fib(10) + fib(11) = 144' tasks.log
grep -Fxq 'dispatch result: 1337' tasks.log
grep -Eq '^cancelled: true task#[0-9]+\[cancelled\]$' tasks.log

grep -Fxq 'loaded 128x128, 4 channels' image_copy.log
cmp bin/sphere.png bin/copy.png
echo "PASS: nsc built $count standalone samples and ran the noninteractive cases"
