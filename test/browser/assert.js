// Shared assertions for browser and module worker probes.
function assert(ok, message = 'Assertion failed') {
    if (!ok) throw Error(message)
}
function same(actual, expected) {
    if (Object.is(actual, expected)) return true
    if (!actual || !expected || typeof actual !== 'object' || typeof expected !== 'object') return false
    if (Object.getPrototypeOf(actual) !== Object.getPrototypeOf(expected)) return false
    if (actual instanceof ArrayBuffer) return same(new Uint8Array(actual), new Uint8Array(expected))
    if (actual instanceof Set || actual instanceof Map) return same([...actual], [...expected])
    if (actual.length !== expected.length) return false
    const keys = Object.keys(actual)
    return keys.length === Object.keys(expected).length &&
        keys.every(key => Object.hasOwn(expected, key) && same(actual[key], expected[key]))
}
function caught(error, expected, message) {
    if (!expected) return
    if (expected instanceof RegExp) assert.match(String(error), expected, message)
    else assert(error instanceof expected, message ?? String(error))
}
assert.ok = assert
assert.strictEqual = assert.equal = (a, b, msg) => assert(Object.is(a, b), msg ?? `Expected ${b}, got ${a}`)
assert.notStrictEqual = assert.notEqual = (a, b, msg) => assert(!Object.is(a, b), msg)
assert.deepStrictEqual = assert.deepEqual = (a, b, msg) => {
    if (!same(a, b)) throw Error(msg ?? `Expected ${JSON.stringify(b)}, got ${JSON.stringify(a)}`)
}
assert.match = (text, pattern, msg) => assert(typeof text === 'string' && pattern.test(text), msg ?? `${text} did not match ${pattern}`)
assert.doesNotMatch = (text, pattern, msg) => assert(typeof text === 'string' && !pattern.test(text), msg)
assert.throws = (fn, expected, msg) => {
    try { fn() } catch (error) { return caught(error, expected, msg) }
    throw Error(msg ?? 'Expected exception')
}
assert.rejects = async (work, expected, msg) => {
    try { await (typeof work === 'function' ? work() : work) } catch (error) { return caught(error, expected, msg) }
    throw Error(msg ?? 'Expected rejection')
}
export default assert
