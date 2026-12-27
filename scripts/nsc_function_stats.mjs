// Report the distribution of work in a complete standalone project. The
// application and its generated helpers count. SDK declarations do not.
import { spawnSync } from 'node:child_process'
import { mkdtempSync, rmSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { join, resolve } from 'node:path'
import { fileURLToPath } from 'node:url'

const nsc = fileURLToPath(new URL('../bin/nsc', import.meta.url))
const args = process.argv.slice(2)
const check = args.includes('--check')
const cpu = args.includes('--cpu')
const json = args.includes('--json')
const targets = args.filter(arg => !['--check', '--cpu', '--json'].includes(arg))
if (!targets.length || targets.some(t => !t || t.startsWith('-'))) {
    console.error('Usage: node scripts/nsc_function_stats.mjs [--check] [--cpu] [--json] project[:target] ...')
    process.exit(2)
}
const limits = { bytes: 4096, insts: 256, globals: 48 }

function quantiles(values) {
    if (!values.length) return null
    values.sort((a, b) => a - b)
    const at = p => values[Math.floor(p * values.length)]
    return { p50: at(0.50), p95: at(0.95), p99: at(0.99), max: values.at(-1) }
}

function analyze(spec, image) {
    const [path, target = '.'] = spec.split(':')
    const result = spawnSync(nsc, ['build', target, '--standalone', cpu ? '--cpu' : '--gpu', '-o', image], {
        cwd: resolve(path), encoding: 'utf8', maxBuffer: 32 * 1024 * 1024,
        env: { ...process.env, NS_EXECUTABLE: '/usr/bin/false', NSC_FUNCTION_STATS: '1' }
    })
    if (result.error) throw result.error
    const log = result.stdout + result.stderr
    if (result.status !== 0 || !log.includes('host=standalone')) throw Error(spec + '\n' + log)
    const rows = []
    for (const line of log.split(/\r?\n/)) {
        if (!line.startsWith('nsc fn\t') || line.startsWith('nsc fn\tname\tbytes\t')) continue
        const [, name, ...values] = line.split('\t')
        const fields = values.map(Number)
        if (!name || fields.length !== 6 || !fields.every(Number.isSafeInteger))
            throw Error('Invalid nsc function record: ' + line)
        const [bytes, insts, regs, reads, writes, live] = fields
        rows.push({ name, bytes, insts, regs, reads, writes, globals: reads + writes, live })
    }
    if (!rows.length) throw Error('Missing function records for ' + spec + '. Rebuild with make nsc.')
    const host = rows.filter(row => row.insts >= 0)
    const outliers = rows.filter(row => Object.keys(limits).some(k => row[k] >= limits[k]))
    const stats = {}
    for (const k of ['bytes', 'insts', 'globals', 'reads', 'writes', 'regs']) {
        const group = k === 'bytes' ? rows : host
        stats[k] = quantiles(group.map(row => row[k]))
    }
    return { project: spec, functions: rows.length, host: host.length, stats, limits, outliers }
}

function print(report) {
    if (json) return console.log(JSON.stringify(report))
    const { project, functions, host, stats, outliers } = report
    console.log(`${project}   ${functions} functions   ${host} with NSCPU code   ${outliers.length} to review`)
    for (const [key, s] of Object.entries(stats)) {
        if (s) console.log(`  ${key.padEnd(8)} p50 ${s.p50}  p95 ${s.p95}  p99 ${s.p99}  max ${s.max}`)
    }
    for (const row of outliers) {
        const counts = row.insts < 0 ? 'no NSCPU code' :
            `${row.insts} insts, ${row.reads} global reads, ${row.writes} global writes`
        console.log(`  ${row.name}   ${row.bytes} bytes, ${counts}`)
    }
}

const dir = mkdtempSync(join(tmpdir(), 'nsc-functions-'))
try {
    for (const spec of targets) {
        const report = analyze(spec, join(dir, 'image.nsc'))
        print(report)
        if (check && report.outliers.length) process.exitCode = 1
    }
} finally {
    rmSync(dir, { recursive: true, force: true })
}
