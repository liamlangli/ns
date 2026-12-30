import assert from '/assert.js';
import { decodeMappings } from '/mappings.js';

const customSectionString = (wasm, sectionName) => {
  const sections = WebAssembly.Module.customSections(new WebAssembly.Module(wasm), sectionName);
  assert.strictEqual(sections.length, 1, `missing ${sectionName} custom section`);
  const data = new Uint8Array(sections[0]);
  let cursor = 0, length = 0, shift = 0, byte;
  do { byte = data[cursor++]; length |= (byte & 0x7f) << shift; shift += 7; } while (byte & 0x80);
  assert.strictEqual(cursor + length, data.length);
  return new TextDecoder().decode(data.subarray(cursor));
};
const relocatedWasm = new Uint8Array(await (await fetch('/custom.wasm')).arrayBuffer());
const helperSource = await (await fetch('/helper.ns')).text();
const source = await (await fetch('/main.ns')).text();
assert.strictEqual(customSectionString(relocatedWasm, 'sourceMappingURL'), 'custom.wasm.map');
const relocatedMap = await (await fetch('/custom.wasm.map')).json();
assert.strictEqual(relocatedMap.version, 3);
assert.strictEqual(relocatedMap.file, 'custom.wasm');
for (const file of ['helper.ns', 'main.ns']) assert(relocatedMap.sources.includes(file), `source map missing ${file}`);
assert.strictEqual(relocatedMap.sourcesContent[relocatedMap.sources.indexOf('helper.ns')], helperSource);
assert.strictEqual(relocatedMap.sourcesContent[relocatedMap.sources.indexOf('main.ns')], source);
const relocatedMappings = decodeMappings(relocatedMap);
assert(relocatedMappings.length > 0);
for (let i = 0; i < relocatedMappings.length; ++i) {
  const mapping = relocatedMappings[i];
  assert(mapping.generated < relocatedWasm.length);
  assert(mapping.sourceIndex >= 0 && mapping.sourceIndex < relocatedMap.sources.length);
  assert(mapping.line >= 0 && mapping.line < relocatedMap.sourcesContent[mapping.sourceIndex].split('\n').length);
  if (i > 0) assert(mapping.generated > relocatedMappings[i - 1].generated);
}

const shaderWasmBytes = await (await fetch('/shader-metadata.wasm')).arrayBuffer();
assert.match(new TextDecoder().decode(shaderWasmBytes), /@vertex/);
assert.doesNotMatch(new TextDecoder().decode(shaderWasmBytes), /metal_stdlib/);
const shaderModule = new WebAssembly.Module(shaderWasmBytes);
assert.strictEqual(WebAssembly.Module.customSections(shaderModule, 'sourceMappingURL').length, 0);
const shaderSections = WebAssembly.Module.customSections(shaderModule, 'ns.shaders');
assert.strictEqual(shaderSections.length, 1);
assert.match(new TextDecoder().decode(shaderSections[0]), /@vertex/);
{
  const data = new Uint8Array(shaderSections[0]);
  let cursor = 0;
  const leb = () => { let value = 0, shift = 0, byte; do { byte = data[cursor++]; value |= (byte & 0x7f) << shift; shift += 7; } while (byte & 0x80); return value >>> 0; };
  const string = () => { const length = leb(), value = new TextDecoder().decode(data.subarray(cursor, cursor + length)); cursor += length; return value; };
  assert.strictEqual(leb(), 1);
  assert(leb() >= 2);
  leb(); cursor++; string(); string();
  assert.strictEqual(leb(), 24);
  assert.strictEqual(leb(), 3);
  assert.deepStrictEqual([[leb(), leb()], [leb(), leb()], [leb(), leb()]], [[0, 12], [12, 8], [20, 4]]);
}

const wasm = await (await fetch('/wasm-e2e.wasm')).arrayBuffer();
assert(WebAssembly.validate(wasm));
const instance = await WebAssembly.instantiate(wasm, {
  view: { view_create: () => 512 },
  gpu: { gpu_request_device: pointer => pointer === 512 ? 1 : 0 },
});
instance.instance.exports.__ns_init();
assert.strictEqual(instance.instance.exports.main(), 0);
assert.strictEqual(instance.instance.exports.handle_ops(), 0);
assert.strictEqual(instance.instance.exports.ref_ops(), 55);
assert.strictEqual(instance.instance.exports.byte_ref_ops(), 250);
assert.strictEqual(instance.instance.exports.string_ops(), 10);
