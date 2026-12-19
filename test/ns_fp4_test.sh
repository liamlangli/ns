#!/bin/sh
set -eu

if [ "$#" -ne 1 ]; then
    echo "usage: $0 /absolute/path/to/ns" >&2
    exit 2
fi

ns=$1
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
source_file="$root/test/parity_fp4.ns"
tmp=$(mktemp -d "${TMPDIR:-/tmp}/ns-fp4.XXXXXX")
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

"$ns" run "$source_file"
"$ns" build --cpu "$source_file" -o "$tmp/fp4.nsc" >/dev/null
"$ns" run "$tmp/fp4.nsc"
case "$(uname -s)-$(uname -m)" in
Darwin-arm64|Linux-x86_64)
    "$ns" build --exe "$source_file" -o "$tmp/fp4-native" >/dev/null
    "$tmp/fp4-native"
    ;;
*)
    echo "SKIP: native FP4 execution requires Darwin arm64 or Linux x86_64."
    ;;
esac

# The local constant includes a global FP4-to-f32 cast, arithmetic and
# re-quantization. Its SSA body should contain a constant and a return.
"$ns" --ssa "$source_file" > "$tmp/colored.ssa"
sed -E "s/$(printf '\033')\\[[0-9;]*m//g" "$tmp/colored.ssa" > "$tmp/fp4.ssa"
awk '
    /^fn local_constant / { inside = 1; found = 1; next }
    /^fn / { inside = 0 }
    inside && /NS_SSA_OP_CONST.*literal=3 / { folded = 1 }
    inside && /NS_SSA_OP_(CAST|CALL|ADD)/ { exit 1 }
    END { if (!found || !folded) exit 1 }
' "$tmp/fp4.ssa"

mkdir -p "$tmp/wasm_parity"
cat > "$tmp/wasm_parity/ns.mod" <<'TOML'
schema = "ns.mod/v2"
name = "fp4"
type = "app"
target = "wasm"
source = "."
entry = "main.ns"
TOML
cp "$source_file" "$tmp/wasm_parity/main.ns"
"$ns" build "$tmp/wasm_parity" >/dev/null
node - "$tmp/wasm_parity/bin/fp4.wasm" <<'NODE'
const fs = require('node:fs');
const moduleObject = new WebAssembly.Module(fs.readFileSync(process.argv[2]));
const imports = {};
for (const { module, name } of WebAssembly.Module.imports(moduleObject)) {
    (imports[module] ??= {})[name] = () => {
        throw new Error(`unexpected FP4 test import ${module}.${name}`);
    };
}
const instance = new WebAssembly.Instance(moduleObject, imports);
instance.exports.__ns_init?.();
instance.exports.main();
NODE

cat > "$tmp/host_extended.ns" <<'NS'
use std
use shader

type cell = fp4 | f32
type fp4_reader = (fp4) -> u8
type fp4_decoder = (u8) -> fp4

fn decode_with(decoder: fp4_decoder, bits: u8) fp4 {
    return decoder(bits)
}

fn main() {
    let a = 0.0 as fp4
    let b = 0.5 as fp4
    let c = 1.5 as fp4
    let d = (-6.0) as fp4
    print(`{a} {b} {c} {d}\n`)

    let u0: cell = c
    let u1: cell = 2.0
    assert fp4_bits(u0 as fp4) == 3ub
    assert (u0 as f32) == 1.5
    assert fp4_bits(u1 as fp4) == 4ub
    assert (u1 as f32) == 2.0

    let by_name = [str: fp4](8)
    by_name["a"] = b
    by_name["c"] = c
    assert has(by_name, "a") && fp4_bits(by_name["a"]) == 1ub
    assert fp4_bits(by_name["c"]) == 3ub

    let counts = [fp4: i32](8)
    counts[b] = 10
    counts[d] = 20
    assert has(counts, 0.5 as fp4) && counts[b] == 10 && counts[d] == 20
    assert remove(counts, b) && !has(counts, b)

    let seen = set[fp4](8)
    assert insert(seen, c) && !insert(seen, 1.5 as fp4)
    assert has(seen, c) && remove(seen, c) && !has(seen, c)

    let captured = c
    let read_captured: fp4_reader = { x in
        return fp4_bits(captured) + fp4_bits(x)
    }
    assert read_captured(b) == 4ub

    let read_bits: fp4_reader = fp4_bits
    let decode_bits: fp4_decoder = fp4_from_bits
    assert read_bits(c) == 3ub
    assert read_bits(decode_bits(0xf7ub)) == 7ub
    let signed_zero = decode_with(fp4_from_bits, 0xf8ub)
    assert read_bits(signed_zero) == 8ub
    assert f32_bits(signed_zero as f32) == 0x80000000u

    let words = fp4_pack_u32([a, b, c, d])
    assert shader_host_buffer_u32(0, words)
    assert f32_bits(shader_buffer_fp4(0, 0)) == 0u
    assert shader_buffer_fp4(0, 1) == 0.5
    assert shader_buffer_fp4(0, 2) == 1.5
    assert shader_buffer_fp4(0, 3) == -6.0
    shader_host_release()
}
NS

"$ns" run "$tmp/host_extended.ns" > "$tmp/ext.int.out"
"$ns" build --cpu "$tmp/host_extended.ns" -o "$tmp/ext.nsc" >/dev/null
"$ns" run "$tmp/ext.nsc" > "$tmp/ext.cpu.out"
cmp -s "$tmp/ext.int.out" "$tmp/ext.cpu.out"
case "$(uname -s)-$(uname -m)" in
Darwin-arm64|Linux-x86_64)
    "$ns" build --exe "$tmp/host_extended.ns" -o "$tmp/ext-native" >/dev/null
    "$tmp/ext-native" > "$tmp/ext.native.out"
    cmp -s "$tmp/ext.int.out" "$tmp/ext.native.out"
    ;;
esac
grep -qx "0.00 0.50 1.50 -6.00" "$tmp/ext.int.out"

mkdir -p "$tmp/wasm_fmt"
cat > "$tmp/wasm_fmt/ns.mod" <<'TOML'
schema = "ns.mod/v2"
name = "fp4_fmt"
type = "app"
target = "wasm"
source = "."
entry = "main.ns"
TOML
cat > "$tmp/wasm_fmt/main.ns" <<'NS'
use std

fn main() {
    let a = 0.0 as fp4
    let b = 0.5 as fp4
    let c = 1.5 as fp4
    let d = (-6.0) as fp4
    print(`{a} {b} {c} {d}\n`)
}
NS
"$ns" build "$tmp/wasm_fmt" >/dev/null
node - "$tmp/wasm_fmt/bin/ns-wasm.js" "$tmp/wasm_fmt/bin/fp4_fmt.wasm" <<'NODE' > "$tmp/ext.wasm.out"
const assert = require('node:assert/strict');
const fs = require('node:fs');
(async () => {
    const source = fs.readFileSync(process.argv[2], 'utf8');
    const { NSBrowserRuntime } = await import(`data:text/javascript;base64,${Buffer.from(source).toString('base64')}`);
    const runtime = new NSBrowserRuntime({});
    const bytes = fs.readFileSync(process.argv[3]);
    const moduleObject = await WebAssembly.compile(bytes);
    const instance = await WebAssembly.instantiate(moduleObject, runtime.importsFor(moduleObject));
    runtime.instance = instance;
    runtime.memory = instance.exports.memory;
    instance.exports.__ns_init?.();
    instance.exports.main();
})();
NODE
cmp -s "$tmp/ext.int.out" "$tmp/ext.wasm.out"

expect_fail() {
    printf 'use std\nfn main() {\n    %s\n}\n' "$1" > "$tmp/fail.ns"
    if "$ns" run "$tmp/fail.ns" > /dev/null 2>&1; then
        echo "FP4 runtime unexpectedly succeeded: $1" >&2
        exit 1
    fi
    "$ns" build --cpu "$tmp/fail.ns" -o "$tmp/fail.nsc" >/dev/null
    if "$ns" run "$tmp/fail.nsc" > /dev/null 2>&1; then
        echo "FP4 ns_cpu unexpectedly succeeded: $1" >&2
        exit 1
    fi
}
expect_fail 'let bad = fp4_unpack([0ub], -1)'
expect_fail 'let bad = fp4_unpack([0ub], 3)'
expect_fail 'let bad = fp4_unpack_u32([0u], -1)'
expect_fail 'let bad = fp4_unpack_u32([0u], 9)'

reject() {
    printf 'fn main() {\n    %s\n}\n' "$1" > "$tmp/invalid.ns"
    if "$ns" check --target eval "$tmp/invalid.ns" > "$tmp/error" 2>&1; then
        echo "FP4 check accepted invalid source: $1" >&2
        exit 1
    fi
    if ! grep -q "$2" "$tmp/error"; then
        cat "$tmp/error" >&2
        exit 1
    fi
}
reject 'let value: fp4 = 1.0' 'type mismatch'
reject 'let value = 2 as fp4' 'cast expr type mismatch'
reject 'let value = (1.0 as fp4) + (2.0 as fp4)' 'fp4 operators'
reject 'let value = 1.0 as fp4
    value += 2.0 as fp4' 'fp4 arithmetic'
reject 'let value: fp4 = [1.0 as fp4]' 'type mismatch'
reject 'let value = -(1.0 as fp4)' 'unary expr type mismatch'
reject 'let value = (1.0 as fp4) == (1.0 as fp4)' 'fp4 operators'
reject 'let value = (1.0 as fp4) < (2.0 as fp4)' 'fp4 operators'
reject 'let value = (1.0 as fp4) as i32' 'cast expr type mismatch'
reject 'let value = (1.0 as fp4) as f64' 'cast expr type mismatch'
reject 'let value = 1.0d as fp4' 'cast expr type mismatch'

printf 'enum bad: fp4 {\n    a = 0,\n}\nfn main() {}\n' > "$tmp/invalid_enum.ns"
if "$ns" check --target eval "$tmp/invalid_enum.ns" > "$tmp/error" 2>&1; then
    echo "FP4 check accepted enum bad: fp4" >&2
    exit 1
fi
grep -q 'integer type' "$tmp/error"

cat > "$tmp/function_value.ns" <<'NS'
use std
type fp4_reader = (fp4) -> u8
fn main() {
    let read_bits: fp4_reader = fp4_bits
    assert read_bits(1.0 as fp4) == 2ub
}
NS
if "$ns" check --target wasm "$tmp/function_value.ns" > "$tmp/error" 2>&1 ||
    ! grep -q 'wasm target does not support' "$tmp/error"; then
    cat "$tmp/error" >&2
    exit 1
fi

echo "PASS: E2M1 FP4 interpreter, ns_cpu, native and Wasm parity."
