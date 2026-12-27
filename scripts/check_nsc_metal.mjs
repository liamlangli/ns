// Validate every entry, including shaders with no literal slot in a host image.
import { execFileSync } from 'node:child_process'
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { join } from 'node:path'

function* modules(bytes) {
    // NSSHDR v2 stores absolute table offsets and pool-relative byte ranges.
    if (bytes.length < 24 || !bytes.subarray(0, 8).equals(Buffer.from('NSSHDR\x00\x02')))
        throw Error('Expected an NSSHDR v2 bundle')
    const u32 = offset => bytes.readUInt32LE(offset)
    const count = u32(8)
    const slices = u32(12)
    const pool = u32(16)
    const table = 24 + count * 28
    if (!count || table + slices * 8 > pool || pool > bytes.length || u32(20) !== bytes.length)
        throw Error('Invalid shader directory')
    function part(record) {
        const offset = pool + u32(record)
        const end = offset + u32(record + 4)
        if (end > bytes.length) throw Error('Invalid shader source range')
        return bytes.subarray(offset, end)
    }
    for (let i = 0; i < count; ++i) {
        const d = 24 + i * 28
        const name = part(d + 8).toString()
        const first = u32(d + 16)
        const n = u32(d + 20)
        if (!name || u32(d) !== 1 || u32(d + 4) < 1 || u32(d + 4) > 3 || !n || first + n > slices)
            throw Error('Invalid Metal entry ' + i)
        const parts = []
        let length = 0
        for (let j = first; j < first + n; ++j) {
            const slice = part(table + j * 8)
            length += slice.length
            parts.push(slice)
        }
        if (!length || length !== u32(d + 24)) throw Error('Incorrect source length for ' + name)
        yield { name, source: Buffer.concat(parts) }
    }
}

const paths = process.argv.slice(2)
if (!paths.length) throw Error('Usage: node scripts/check_nsc_metal.mjs bundle.nsshdr [...]')
const compiler = execFileSync('xcrun', ['--find', 'metal'], { encoding: 'utf8' }).trim()
const tmp = mkdtempSync(join(tmpdir(), 'nsc-metal-'))
try {
    const input = join(tmp, 'shader.metal')
    for (const path of paths) {
        let count = 0
        for (const { name, source } of modules(readFileSync(path))) {
            writeFileSync(input, source)
            try {
                execFileSync(compiler, ['-c', input, '-o', join(tmp, 'shader.air')], { stdio: 'pipe' })
            } catch (cause) {
                throw Error(path + ' (' + name + '): ' + (cause.stderr || cause.message))
            }
            ++count
        }
        console.log('Metal compiled ' + count + ' modules from ' + path)
    }
} finally {
    rmSync(tmp, { recursive: true, force: true })
}
