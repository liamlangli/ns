import assert from '/assert.js';
import { NSBrowserRuntime } from '/ns-wasm.js';

const moduleObject = await WebAssembly.compileStreaming(fetch('/fp4.wasm'));
const imports = {};
for (const { module, name } of WebAssembly.Module.imports(moduleObject)) {
    (imports[module] ??= {})[name] = () => {
        throw new Error(`unexpected FP4 test import ${module}.${name}`);
    };
}
const instance = new WebAssembly.Instance(moduleObject, imports);
instance.exports.__ns_init?.();
instance.exports.main();

const runtime = new NSBrowserRuntime({});
const module = await WebAssembly.compileStreaming(fetch('/fp4_fmt.wasm'));
runtime.instance = await WebAssembly.instantiate(module, runtime.importsFor(module));
runtime.memory = runtime.instance.exports.memory;
const expected = await (await fetch('/expected.txt')).text();
let output = '';
console.log = text => { output += text + '\n'; };
runtime.instance.exports.__ns_init?.();
runtime.instance.exports.main();
assert.equal(output, expected);
