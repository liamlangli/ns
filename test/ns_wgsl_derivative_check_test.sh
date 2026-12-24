#!/bin/sh
set -eu

ns=$1
tmp=$(mktemp -d "${TMPDIR:-/tmp}/ns-wgsl-deriv.XXXXXX")
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

cat > "$tmp/good.ns" <<'NS'
use simd
use shader

struct v_out { position: float4, uv: float2 }

fn helper_grad(v: f32) f32 {
    return ddx(v) + ddy(v)
}

fn fs_good(inp: v_out) float4 {
    let g = 0.0
    if shader_root_f32(0) > 0.5 {
        g = helper_grad(inp.uv.x)
    }
    if inp.uv.x < 0.0 {
        shader_discard()
    }
    let g2 = ddx(inp.uv.y)
    return float4 { g, g2, 0.0, 1.0 }
}

fn main() {}
NS

"$ns" check --target wasm "$tmp/good.ns"

bad_deriv() {
    name=$1
    body=$2
    cat > "$tmp/$name.ns" <<EOF_NS
use simd
use shader

struct v_out { position: float4, uv: float2 }

fn helper_grad(v: f32) f32 {
    return ddx(v)
}

$body

fn main() {}
EOF_NS
    if "$ns" check --target wasm --json "$tmp/$name.ns" > "$tmp/diag.json"; then
        echo "FAIL: wasm accepted invalid derivative in $name." >&2
        exit 1
    fi
    node - "$tmp/diag.json" "$name" <<'NODE'
const assert = require('node:assert/strict');
const fs = require('node:fs');
const result = JSON.parse(fs.readFileSync(process.argv[2], 'utf8'));
const name = process.argv[3];
assert.equal(result.ok, false);
const [diagnostic] = result.diagnostics;
assert.match(diagnostic.message, /WGSL ddx\/ddy must be called in uniform control flow|ddx\/ddy derivatives are only valid in fragment shaders/);
assert.ok(diagnostic.file.endsWith('/' + name + '.ns'));
assert.ok(diagnostic.line >= 1);
NODE
}

bad_deriv conditional 'fn fs_bad(inp: v_out) float4 {
    let g = 0.0
    if inp.uv.x > 0.5 {
        g = ddx(inp.uv.y)
    }
    return float4 { g, 0.0, 0.0, 1.0 }
}'

bad_deriv helper 'fn fs_bad(inp: v_out) float4 {
    let g = 0.0
    if inp.uv.x > 0.5 {
        g = helper_grad(inp.uv.y)
    }
    return float4 { g, 0.0, 0.0, 1.0 }
}'

bad_deriv early_return 'fn fs_bad(inp: v_out) float4 {
    if inp.uv.x > 0.5 {
        return float4 { 0.0, 0.0, 0.0, 1.0 }
    }
    let g = ddy(inp.uv.y)
    return float4 { g, 0.0, 0.0, 1.0 }
}'

bad_deriv varying_bound 'fn fs_bad(inp: v_out) float4 {
    let s = 0.0
    let n = (inp.uv.x * 4.0) as i32
    for i in 0 to n {
        s = s + ddx(inp.uv.y)
    }
    return float4 { s, 0.0, 0.0, 1.0 }
}'

bad_deriv loop_break 'fn fs_bad(inp: v_out) float4 {
    let s = 0.0
    for i in 0 to 4 {
        s = s + ddx(inp.uv.y)
        if inp.uv.x > 0.5 {
            break
        }
    }
    return float4 { s, 0.0, 0.0, 1.0 }
}'

bad_deriv short_circuit 'fn fs_bad(inp: v_out) float4 {
    let hit = inp.uv.x > 0.5 && ddx(inp.uv.y) > 0.0
    if hit { return float4 { 1.0, 1.0, 1.0, 1.0 } }
    return float4 { 0.0, 0.0, 0.0, 1.0 }
}'

bad_deriv vertex_stage 'struct v_in { position: float3, uv: float2 }
fn vs_bad(inp: v_in) v_out {
    let g = ddx(inp.uv.x)
    return v_out { float4 { inp.position.x, inp.position.y, inp.position.z, 1.0 }, float2 { g, inp.uv.y } }
}'

bad_deriv compute_stage 'fn cs_bad() void {
    let g = ddx(0.5)
    shader_write_texture(0, 0, float4 { g, 0.0, 0.0, 1.0 })
}'

echo 'PASS: ns check enforces WGSL ddx/ddy fragment stage and uniform control flow.'
