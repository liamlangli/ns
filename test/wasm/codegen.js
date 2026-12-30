import assert from '/assert.js';
import { decodeMappings } from '/mappings.js';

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
        const len = uleb(), name = new TextDecoder().decode(bytes.subarray(pos, pos + len));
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

const bytes = new Uint8Array(await (await fetch('/codegen.wasm')).arrayBuffer());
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
const teeAndRead = [0x22, 2, 0x20, 2];
const hits = reuse.filter((_, i) => teeAndRead.every((v, j) => reuse[i+j] === v));
assert.ok(hits.length >= 2);
assert.equal(e.straight(17, -4, 3), 29);
assert.equal(e.reuse(3, 5), 3481);
assert.equal(e.mixed(-3, 4n, 5.5, 6.25), 12.25);
for (const n of [0, 1, 8, 51, 99]) {
  let sum = 0;
  for (let i = 0; i < n && i <= 50; ++i) if (i % 3 !== 1) sum += i * i;
  assert.equal(e.loop_sum(n), sum);
}
assert.equal(e.many(7), 140 * 141 / 2 + 140 * 7);
assert.equal(e.checked(23, 4), 18);
assert.throws(() => e.checked(23, 0), WebAssembly.RuntimeError);
assert.equal(e.guarded(22, 0), 23);
assert.equal(e.guarded(22, 4), 5);
assert.equal(e.unused_load(2), 2);
assert.throws(() => e.unused_load(3), WebAssembly.RuntimeError);
// Look up the division after all the changing local and body LEB widths.
const map = await (await fetch('/codegen.wasm.map')).json();
const {offset, code} = bodies.get('checked');
const div = code.indexOf(0x6d);
assert.ok(div >= 0);
const entry = decodeMappings(map).findLast(m => m.generated <= offset + div);
assert.match(map.sourcesContent[entry.sourceIndex].split('\n')[entry.line], /x \/ y/);
