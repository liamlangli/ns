#!/bin/sh
set -eu

ns=$1
tmp=$(mktemp -d "${TMPDIR:-/tmp}/ns-workgroup.XXXXXX")
trap 'rm -rf "$tmp"' EXIT HUP INT TERM

cat > "$tmp/good.ns" <<'NS'
use shader

fn sync_group() void {
    shader_workgroup_barrier()
}

fn cs_good() void {
    let group = shader_workgroup_id_x()
    let lane = shader_local_id_x()
    if group == 0 {
        for step in 0 to 3 {
            if lane == step {
                shader_shared_store_f32(lane, 0.0)
            }
            sync_group()
            if lane == step {
                continue
            }
        }
    }
}

fn main() {}
NS

for target in eval native cpu wasm; do
    "$ns" check --target "$target" "$tmp/good.ns"
done

bad_barrier() {
    name=$1
    body=$2
    cat > "$tmp/$name.ns" <<EOF_NS
use shader

fn sync_group() void {
    shader_workgroup_barrier()
}

fn cs_bad() void {
$body
}

fn main() {}
EOF_NS
    for target in eval native cpu wasm; do
        if "$ns" check --target "$target" --json "$tmp/$name.ns" > "$tmp/diag.json"; then
            echo "FAIL: $target accepted divergent barrier in $name." >&2
            exit 1
        fi
        node - "$tmp/diag.json" "$name" <<'NODE'
const assert = require('node:assert/strict');
const fs = require('node:fs');
const result = JSON.parse(fs.readFileSync(process.argv[2], 'utf8'));
const name = process.argv[3];
assert.equal(result.ok, false);
const [diagnostic] = result.diagnostics;
assert.match(diagnostic.message, /workgroup barrier.*uniform control flow/);
assert.ok(diagnostic.file.endsWith('/' + name + '.ns'));
assert.ok(diagnostic.line >= 8);
NODE
    done
}

bad_barrier conditional '    if shader_local_id_x() == 0 {
        shader_workgroup_barrier()
    }'
bad_barrier helper '    let lane = shader_local_id_x()
    if lane == 0 {
        sync_group()
    }'
bad_barrier early_return '    if shader_global_id_y() > 8 {
        return
    }
    shader_workgroup_barrier()'
bad_barrier loop_latch '    for step in 0 to 3 {
        sync_group()
        if shader_local_id_x() == 0 {
            break
        }
    }'
bad_barrier skip_barrier '    for step in 0 to 3 {
        if shader_local_id_x() == 0 {
            continue
        }
        sync_group()
    }'
bad_barrier varying_bound '    for step in 0 to shader_local_id_x() {
        sync_group()
    }'
bad_barrier reassigned '    let condition = shader_workgroup_id_x()
    if shader_local_id_x() != 0 {
        condition = 0
    }
    if condition == 0 {
        sync_group()
    }'

echo 'PASS: ns check proves uniform barriers and rejects divergent calls, exits, loop bounds and latches.'
