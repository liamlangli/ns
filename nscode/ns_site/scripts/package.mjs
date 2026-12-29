// Optional release pass. Development uses the stock "ns build" bundle.
import { createHash } from 'node:crypto'
import { mkdir, readFile, writeFile, readdir, unlink } from 'node:fs/promises'
import { brotliCompressSync, gzipSync, gunzipSync } from 'node:zlib'
import { dirname, extname } from 'node:path'
import { fileURLToPath } from 'node:url'
import binaryen from 'binaryen'
import { build } from 'esbuild'

process.chdir(fileURLToPath(new URL('..', import.meta.url)))
const input = file => readFile('bin/' + file)

// The development compiler exposes every NS function. Keep the browser ABI,
// then let Binaryen eliminate unreachable CPU copies of shader helpers.
function compactWasm(source) {
    const keep = new Set(['memory', 'main', 'frame', 'gpu_frame_time', 'activate',
        'press', 'release', 'cancel_press', 'copied', 'fullscreen_changed', 'language_tag'])
    const initial = new WebAssembly.Module(source)
    const mod = binaryen.readBinary(source)
    try {
        const f = binaryen.Features
        mod.setFeatures(f.MutableGlobals | f.BulkMemory | f.BulkMemoryOpt | f.NontrappingFPToInt | f.SignExt)
        for (const {name} of WebAssembly.Module.exports(initial)) {
            if (!name.startsWith('__ns_') && !keep.has(name)) mod.removeExport(name)
        }
        binaryen.setOptimizeLevel(3)
        binaryen.setShrinkLevel(1)
        mod.runPasses(['strip-debug'])
        mod.optimize()
        if (!mod.validate()) throw new Error('invalid optimized Wasm')
        const output = Buffer.from(mod.emitBinary())
        const result = new WebAssembly.Module(output)
        const shaders = m => Buffer.from(WebAssembly.Module.customSections(m, 'ns.shaders')[0])
        if (!shaders(initial).equals(shaders(result))) throw new Error('ns_shader output changed')
        for (const {name} of WebAssembly.Module.exports(result)) keep.delete(name)
        if (keep.size) throw new Error('missing exports ' + [...keep].join(', '))
        return output
    } finally {
        mod.dispose()
    }
}

const stats = []
const current = new Set()
async function publish(file, bytes, compress = true) {
    const ext = extname(file)
    const digest = createHash('sha256').update(bytes).digest('hex').slice(0, 12)
    const name = file === 'index.html' ? file : file.slice(0, -ext.length) + '.' + digest + ext
    await mkdir('dist/' + dirname(name), { recursive: true })
    const save = (suffix, data) => {
        current.add(name + suffix)
        return writeFile('dist/' + name + suffix, data)
    }
    const br = compress ? brotliCompressSync(bytes) : bytes
    const gzip = compress ? gzipSync(bytes, {level: 9}) : bytes
    if (compress) await Promise.all([save('.br', br), save('.gz', gzip)])
    await save('', bytes)
    stats.push({file: name, raw: bytes.length, gzip: gzip.length, brotli: br.length})
    return name
}

let shell = (await input('index.html')).toString()
const wasm = compactWasm(await input('Nanoscript.wasm'))
const assets = [
    ['Nanoscript.wasm', await publish('Nanoscript.wasm', wasm)],
    ['assets/plate.bin', await publish('assets/plate.bin', gunzipSync(await input('assets/plate.bin')))],
    ['favicon.png', await publish('favicon.png', await input('favicon.png'), false)]
]
for (const [from, to] of assets) shell = shell.replaceAll(from, to)

const moduleScript = /<script type="module">([\s\S]*?)<\/script>/
const entry = shell.match(moduleScript)[1]
const bundled = await build({
    stdin: {contents: entry, resolveDir: fileURLToPath(new URL('../bin/', import.meta.url))},
    define: {NS_RELEASE: 'true'},
    write: false, bundle: true, format: 'esm', minify: true, legalComments: 'none', target: 'es2022'
})
const loader = await publish('ns-wasm.js', bundled.outputFiles[0].contents)
shell = shell.replace(moduleScript, '<script type="module" src="./' + loader + '"></script>')
await publish('index.html', Buffer.from(shell))

// Only retire older fingerprints produced by this script.
for (const dir of ['', 'assets/']) {
    for (const file of await readdir('dist/' + dir)) {
        if (!/^(Nanoscript|ns-wasm|favicon|plate)\.[0-9a-f]{12}\.(wasm|js|bin|png)(\.(br|gz))?$/.test(file)) continue
        if (!current.has(dir + file)) await unlink('dist/' + dir + file)
    }
}
const sum = key => stats.reduce((n, asset) => n + asset[key], 0)
console.table([...stats, {file: 'Total bytes', raw: sum('raw'), gzip: sum('gzip'), brotli: sum('brotli')}])
