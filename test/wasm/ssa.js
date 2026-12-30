import assert from '/assert.js'
async function instantiate(path, imports = {}) {
    const bytes = await (await fetch(path)).arrayBuffer()
    assert(WebAssembly.validate(bytes))
    const {instance} = await WebAssembly.instantiate(bytes, imports)
    instance.exports.__ns_init()
    return instance.exports
}

const enums = await instantiate('/enum.wasm', {std: {sin: Math.sin}})
assert.equal(enums.main(), 0)
const before = enums.memory.buffer.byteLength
assert.equal(enums.widths(), 1)
assert.equal(enums.signed_math(), -33333n)
assert.equal(enums.float_value(), 2.75)
assert.equal(enums.portable_sin(), 0)
enums.__ns_alloc(before + 64)
assert(enums.memory.buffer.byteLength > before)

const shadow = await instantiate('/shadow.wasm')
assert.equal(shadow.main(), 21)
for (let n = 0; n <= 8; n++) {
    for (let skip = -1; skip <= n; skip++) {
        for (const outer of [-10, 0, 10]) {
            const expected = outer + n * (n - 1) - (skip >= 0 && skip < n ? skip : 0)
            assert.equal(shadow.shadow_check(n, skip, outer), expected)
        }
    }
}
