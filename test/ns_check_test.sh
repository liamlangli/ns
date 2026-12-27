#!/bin/sh
set -eu

ns=$1
tmp=$(mktemp -d "${TMPDIR:-/tmp}/ns-check.XXXXXX")
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
cat > "$tmp/cycle.ns" <<'NS'
struct first_node { child: second_node }
struct second_node { parent: first_node }
fn main() {}
NS
if "$ns" check "$tmp/cycle.ns" >"$tmp/cycle.log" 2>&1; then
    echo "FAIL: recursive value layout was accepted." >&2
    exit 1
fi
grep -q "recursive struct value layout" "$tmp/cycle.log"

mkdir -p "$tmp/project/src"
cd "$tmp/project"

cat > ns.mod <<'MOD'
schema = "ns.mod/v2"
name = "check_fixture"
type = "cli"
source = "src"

[[targets]]
name = "host"
target = "eval"
entry = "host.ns"
default = true

[[targets]]
name = "browser"
target = "wasm"
entry = "browser.ns"
exclude = ["host_helper.ns"]
MOD

cat > src/host.ns <<'NS'
fn main() {
    assert answer() == 42
    assert false
}
NS
cat > src/host_helper.ns <<'NS'
use task
fn answer() i32 { return 42 }
NS
cat > src/browser.ns <<'NS'
fn main() {}
NS

"$ns" check
"$ns" check --target native host
"$ns" check browser --json > success.json
if "$ns" check --target wasm --json host > failure.json; then
    echo 'FAIL: ns check accepted a host-only module for Wasm.' >&2
    exit 1
fi
test ! -e bin

cat > "$tmp/bad_kernel.ns" <<'NS'
use gpu
use shader

fn cs_bad() void {
    let index = shader_global_id_x()
    shader_buffer_store_f32(-1, index, 0.0)
}

fn main() {
    let shader = gpu_shader_compute(cs_bad)
}
NS
if "$ns" check --target wasm --json "$tmp/bad_kernel.ns" > shader.json; then
    echo 'FAIL: ns check accepted an invalid shader storage slot.' >&2
    exit 1
fi

cat > "$tmp/half.ns" <<'NS'
fn main() {
    let half = 1h
}
NS
"$ns" check --target eval --json "$tmp/half.ns" > warning.json 2> warning.log
grep -q 'half-float literal fallback' warning.log

node --input-type=module <<'NODE'
import assert from 'node:assert/strict';
import fs from 'node:fs';
const result = file => JSON.parse(fs.readFileSync(file, 'utf8'));
assert.deepEqual(result('success.json'), { target: 'wasm', ok: true, diagnostics: [] });
assert.deepEqual(result('warning.json'), { target: 'eval', ok: true, diagnostics: [] });
const failure = result('failure.json');
assert.equal(failure.target, 'wasm');
assert.equal(failure.ok, false);
assert.equal(failure.diagnostics.length, 1);
const [diagnostic] = failure.diagnostics;
assert.match(diagnostic.message, /wasm target does not support module `task`/);
assert.match(diagnostic.file, /\/src\/host_helper\.ns$/);
assert.equal(diagnostic.line, 1);
assert.ok(diagnostic.column >= 0 && diagnostic.code > 0);
const shader = result('shader.json');
assert.equal(shader.ok, false);
assert.match(shader.diagnostics[0].message, /storage buffer index/);
assert.match(shader.diagnostics[0].file, /bad_kernel\.ns$/);
assert.equal(shader.diagnostics[0].line, 6);
NODE
echo 'PASS: ns check honors selected targets, checks shader resources, and reports source-mapped JSON.'
