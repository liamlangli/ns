// Measure editor-style rebuild latency including source discovery, IPC and
// writing the image. Only the temporary copies of the projects are edited.
import { spawn, spawnSync } from 'node:child_process'
import { cpSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { basename, join, resolve } from 'node:path'
import { createInterface } from 'node:readline'
import { fileURLToPath } from 'node:url'
import { performance } from 'node:perf_hooks'

const root = fileURLToPath(new URL('../', import.meta.url))
const ns = process.env.NSC_BENCH_C ? resolve(process.env.NSC_BENCH_C) : join(root, 'bin/ns')
const nsc = join(root, 'bin/nsc')
const env = { ...process.env, NS_EXECUTABLE: ns }
delete env.NS_SHADER_BUNDLE
delete env.NS_NCPU_SKIP
const rounds = Number(process.env.REPEATS ?? 5)
if (!Number.isInteger(rounds) || rounds < 1) throw Error('Invalid REPEATS')
const cases = [
    ['nscode/ns_gen', 'native', 'src/cards.ns', 'motion_starts[group_index] + 2) / 3'],
    ['nscode/ns_vision', 'ns_vision', 'src/state.ns', 'return row + 1'],
    ['nscode/ns_lens', '.', 'src/history.ns', 'g_lens_history_del[f] + 8'],
    ['nsc', '.', 'ncpu_splice.ns', 'return p + 1\n']
]

function median(values) {
    const sorted = [...values].sort((a,b) => a-b)
    return +((sorted[(rounds-1)>>1] + sorted[rounds>>1]) / 2).toFixed(2)
}

async function compare(tmp, project, target, file, search) {
    const cwd = join(tmp, basename(project))
    cpSync(join(root, project), cwd, {
        recursive: true, filter: p => !['bin', '.git', 'assets', 'demo', 'test'].includes(basename(p))
    })
    const src = join(cwd, file)
    const initial = readFileSync(src, 'utf8')
    if (initial.split(search).length !== 2) throw Error('Update fixture ' + file)
    const edited = initial.replace(search, search.replace(/\d(?=\s*$)/, d => +d + 1))
    if (edited === initial) throw Error('Missing numeric literal')
    const hot = join(cwd, 'hot.nsc')
    const cold = join(cwd, 'cold.nsc')
    const c = join(cwd, 'c.nsc')
    const opts = { cwd, env, timeout: 300000 }
    const independent = { ...opts, env: { ...env, NS_EXECUTABLE: '/usr/bin/false' } }
    const args = ['build', target, '-o']
    const server = spawn(nsc, [...args, hot, '--session'], { ...independent, stdio: ['pipe','pipe','inherit'] })
    const lines = createInterface({input: server.stdout})[Symbol.asyncIterator]()
    async function request(first = false) {
        const start = performance.now()
        if (!first) server.stdin.write('\n')
        let log = ''
        while (true) {
            const {value, done} = await lines.next()
            if (done || value === 'nsc ready status=1') throw Error('session failed ' + log)
            if (value === 'nsc ready status=0') return [performance.now()-start, log]
            log += value
        }
    }
    function build(tool, output, ...flags) {
        const start = performance.now()
        const run = spawnSync(tool, [...args, output, ...flags], tool === nsc ? independent : opts)
        if (run.status !== 0) throw run.error ?? Error(String(run.stdout) + String(run.stderr))
        return performance.now()-start
    }
    const samples = { c_edit: [], session_edit: [], c_noop: [], session_noop: [] }
    let last
    try {
        await request(true)
        build(ns, c, '--cpu')
        let previous = readFileSync(c)
        for (let i = 0; i <= rounds; ++i) {
            writeFileSync(src, i % 2 ? initial : edited)
            const [edit, log] = await request()
            last = log.match(/host=\w+ dispatched=\d+ shader_hit=\w+/)?.[0]
            if (!log.includes('gpu=true') || !log.includes('dispatched=1 ')) throw Error(log)
            const cEdit = build(ns, c, '--cpu')
            const next = readFileSync(c)
            if (next.equals(previous)) throw Error('C build did not reflect edit ' + project)
            previous = next
            const cNoop = build(ns, c, '--cpu')
            const [noop, hit] = await request()
            if (!hit.includes('dispatched=0 ')) throw Error(hit)
            build(nsc, cold, '--verify')
            if (!readFileSync(hot).equals(readFileSync(cold))) throw Error('stale image ' + project)
            if (i) {
                samples.c_edit.push(cEdit)
                samples.session_edit.push(edit)
                samples.c_noop.push(cNoop)
                samples.session_noop.push(noop)
            }
        }
        const median_ms = Object.fromEntries(Object.entries(samples).map(([k,v]) => [k,median(v)]))
        console.log(JSON.stringify({project, rounds, median_ms, last, samples}))
    } finally {
        server.stdin.end()
        if (server.exitCode === null) await new Promise(resolve => server.once('exit', resolve))
    }
}

const selected = new Set(process.argv.slice(2))
for (const name of selected) {
    if (!cases.some(([project]) => project === name)) throw Error('Unknown session fixture ' + name)
}
const tmp = mkdtempSync(join(tmpdir(), 'nsc-session-'))
try {
    for (const spec of cases) {
        if (!selected.size || selected.has(spec[0])) await compare(tmp, ...spec)
    }
} finally {
    rmSync(tmp, {recursive:true, force:true})
}
