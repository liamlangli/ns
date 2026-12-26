import assert from 'node:assert/strict';
import {execFileSync} from 'node:child_process';
import fs from 'node:fs';
import {SourceMap} from 'node:module';
import os from 'node:os';
import path from 'node:path';

const ns = process.argv[2];
const root = fs.mkdtempSync(path.join(os.tmpdir(), 'ns-wasm-codegen-'));

// Keep enough values live simultaneously to require multi-byte local indices.
const live = Array.from({length: 140}, (_, i) => i + 1);
const source = `fn straight(a: i32, b: i32, c: i32) i32 {
    return a - b * c
}
fn reuse(a: i32, b: i32) i32 {
    let x = a + b
    let y = x * x
    let z = y - b
    return z * z
}
fn mixed(a: i32, b: i64, c: f32, d: f64) f64 {
    let x = a * a
    let y = b + (x as i64)
    let z = c + (y as f32)
    return (z as f64) - d
}
fn loop_sum(n: i32) i32 {
    let result = 0
    for i in 0 to n {
        if i % 3 == 1 { continue }
        if i > 50 { break }
        result = result + i * i
    }
    return result
}
fn many(x: i32) i32 {
${live.map(i => `    let v${i} = x + ${i}`).join('\n')}
    return ${live.map(i => `v${i}`).join(' +\n        ')}
}
fn checked(x: i32, y: i32) i32 {
    return x - (x / y)
}
fn guarded(x: i32, y: i32) i32 {
    let saved = x + 1
    if y == 0 { return saved }
    let result = checked(saved, y)
    return saved - result
}
fn unused_load(i: i32) i32 {
    let data = [32, 33, 34]
    let value = data[i]
    return i
}
fn main() i32 {
    return straight(5, 2, 3)
}
`;

// Read the export and code sections of this import-free fixture. Checking
// behavior alone would also pass with all four optimizations disabled.
function functionBodies(bytes) {
  let pos = 8;
  const names = [], bodies = new Map();
  function uleb() {
    let value = 0, shift = 0, byte;
    do {
      byte = bytes[pos++];
      value |= (byte & 127) << shift;
      shift += 7;
    } while (byte & 128);
    return value;
  }
  while (pos < bytes.length) {
    const id = bytes[pos++], size = uleb(), end = pos + size;
    if (id === 7) {
      for (let n = uleb(); n; --n) {
        const len = uleb(), name = bytes.toString('utf8', pos, pos + len);
        pos += len;
        const kind = bytes[pos++], index = uleb();
        if (kind === 0) names[index] = name;
      }
    } else if (id === 10) {
      const count = uleb();
      for (let i = 0; i < count; ++i) {
        const len = uleb();
        bodies.set(names[i], {offset: pos, code: bytes.subarray(pos, pos + len)});
        pos += len;
      }
    }
    pos = end;
  }
  return bodies;
}

try {
  fs.writeFileSync(path.join(root, 'ns.mod'), `schema = "ns.mod/v2"
name = "codegen"
type = "app"
target = "wasm"
source = "."
entry = "main.ns"
`);
  fs.writeFileSync(path.join(root, 'main.ns'), source);
  execFileSync(ns, ['build', root]);
  const wasm = path.join(root, 'bin', 'codegen.wasm');
  const bytes = fs.readFileSync(wasm);
  const module = new WebAssembly.Module(bytes);
  assert.deepEqual(WebAssembly.Module.imports(module), []);
  const e = new WebAssembly.Instance(module).exports;
  e.__ns_init();
  const bodies = functionBodies(bytes);
  // No locals or dispatcher. The product stays on the operand stack.
  assert.deepEqual([...bodies.get('straight').code], [
    0, 0x20, 0, 0x20, 1, 0x20, 2, 0x6c, 0x6b, 0x0f, 0x0b,
  ]);
  // One i32 slot serves both squares, with local.tee for their first reads.
  const reuse = bodies.get('reuse').code;
  assert.deepEqual([...reuse.subarray(0, 3)], [1, 1, 0x7f]);
  const teeAndRead = Buffer.from([0x22, 2, 0x20, 2]);
  const first = reuse.indexOf(teeAndRead);
  assert.ok(first >= 0 && reuse.indexOf(teeAndRead, first + teeAndRead.length) >= 0);
  assert.equal(e.straight(17, -4, 3), 29);
  assert.equal(e.reuse(3, 5), 3481);
  assert.equal(e.mixed(-3, 4n, 5.5, 6.25), 12.25);
  for (const n of [0, 1, 8, 51, 99]) {
    let sum = 0;
    for (let i = 0; i < n && i <= 50; ++i) if (i % 3 !== 1) sum += i * i;
    assert.equal(e.loop_sum(n), sum);
  }
  assert.equal(e.many(7), live.reduce((sum, i) => sum + i + 7, 0));
  assert.equal(e.checked(23, 4), 18);
  assert.throws(() => e.checked(23, 0), WebAssembly.RuntimeError);
  assert.equal(e.guarded(22, 0), 23);
  assert.equal(e.guarded(22, 4), 5);
  assert.equal(e.unused_load(2), 2);
  assert.throws(() => e.unused_load(3), WebAssembly.RuntimeError);
  // Look up the division after all the changing local and body LEB widths.
  const map = new SourceMap(JSON.parse(fs.readFileSync(wasm + '.map', 'utf8')));
  const {offset, code} = bodies.get('checked');
  const div = code.indexOf(0x6d);
  assert.ok(div >= 0);
  const entry = map.findEntry(0, offset + div);
  assert.match(source.split('\n')[entry.originalLine], /x \/ y/);
  console.log('PASS: Wasm stack operands, local.tee, typed slot reuse, direct returns, PHIs, traps and source maps.');
} finally {
  fs.rmSync(root, {recursive: true, force: true});
}
