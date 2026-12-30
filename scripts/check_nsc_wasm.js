import assert from '/assert.js'
const module = await WebAssembly.compileStreaming(fetch('/program.wasm'))
const { exports: api } = new WebAssembly.Instance(module)
if (api.lerp_f) {
    assert.equal(api.main(), 36)
    assert.equal(api.lerp_f(10, 20, 0.5), 15)
} else {
    assert.equal(api.main(), 176)
    assert.equal(api.dot(3, 4, 1, 2), 11)
}
