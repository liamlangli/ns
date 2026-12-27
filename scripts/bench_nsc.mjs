// Compare complete NSCPU image builds, including startup, shader translation,
// host lowering, splicing and writes. No time from verification is charged.
import { spawnSync } from 'node:child_process'
import { mkdtempSync, readFileSync, rmSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { join, resolve } from 'node:path'
import { fileURLToPath } from 'node:url'
import { performance } from 'node:perf_hooks'

const root = fileURLToPath(new URL('../', import.meta.url))
const ns = join(root, 'bin/ns')
const nsc = join(root, 'bin/nsc')
const rounds = Number(process.env.REPEATS ?? 5)
if (!Number.isInteger(rounds) || rounds < 1) throw Error('REPEATS must be a positive integer')
const standalone = process.env.NSC_STANDALONE !== '0'
const projects = process.argv.slice(2)
if (!projects.length) projects.push('nscode/ns_gen:native', 'nscode/ns_vision:ns_vision', 'nscode/ns_lens', 'nsc')
const env = { ...process.env, NS_EXECUTABLE: ns }
delete env.NS_SHADER_BUNDLE
delete env.NS_NCPU_SKIP
const tmp = mkdtempSync(join(tmpdir(), 'nsc-bench-'))

function median(samples) {
    const sorted = [...samples].sort((a, b) => a - b)
    const i = Math.floor(sorted.length / 2)
    return sorted.length % 2 ? sorted[i] : (sorted[i-1] + sorted[i]) / 2
}

function build(cwd, target, name, tool, flags) {
    const output = join(tmp, name + '.nsc')
    rmSync(output, { force: true })
    const direct = standalone && tool === nsc
    const args = ['build', ...flags, ...(tool === nsc ? [direct ? '--standalone' : '--hybrid'] : []), target, '-o', output]
    const start = performance.now()
    const runEnv = direct ? { ...env, NS_EXECUTABLE: '/usr/bin/false' } : env
    const run = spawnSync(tool, args, { cwd, env: runEnv, encoding: 'utf8', timeout: 300000 })
    const ms = performance.now() - start
    const log = run.stdout + run.stderr
    if (run.error || run.status !== 0) throw run.error ?? Error(tool + ' ' + args.join(' ') + '\n' + log)
    if (direct && !log.includes('host=standalone')) throw Error('Expected standalone image: ' + log)
    const image = readFileSync(output)
    if (image.length < 40 || !image.subarray(0, 8).equals(Buffer.from('NSCPU\x00\x01\x00')))
        throw Error('Invalid NSCPU image from ' + name)
    if (name === 'gpu' && !log.includes('gpu=true')) throw Error('GPU codegen unavailable: ' + log)
    return { ms, image, log }
}

function compare(spec) {
    const [path, target = '.'] = spec.split(':')
    const cwd = resolve(path)
    const tools = [
        ['c', ns, ['--cpu', '--force']],
        ['gpu', nsc, ['--gpu']],
        ['cpu', nsc, ['--cpu']]
    ]
    if (process.env.OLD_NSC) tools.push(['old', resolve(process.env.OLD_NSC), ['--gpu']])
    const samples = Object.fromEntries(tools.map(([name]) => [name, []]))
    const reference = build(cwd, target, 'verify', nsc, ['--verify']).image
    let stats
    const stages = {}
    // One unmeasured warm-up per tool. Rotate the starting tool each round.
    for (let round = 0; round <= rounds; ++round) {
        for (let i = 0; i < tools.length; ++i) {
            const [name, tool, flags] = tools[(round + i) % tools.length]
            const result = build(cwd, target, name, tool, flags)
            if ((name === 'cpu' || name === 'gpu') && !reference.equals(result.image))
                throw Error(spec + ' ' + name + ' differs from --verify')
            if (name === 'gpu') {
                stats = result.log.match(/spliced=\d+\/\d+ shaders=\d+ worker_fns=\d+/)?.[0]
                const jobs = result.log.match(/dispatched=(\d+) .*?fns=(\d+) .*?worker_fns=(\d+)/)
                if (!jobs || !stats || Number(jobs[1]) + Number(jobs[3]) !== Number(jobs[2]))
                    throw Error('Incomplete full-build dispatch: ' + result.log)
                if (round && env.NSC_TIMINGS === '1') {
                    const line = result.log.match(/^nsc stages .*$/m)?.[0]
                    if (!line) throw Error('Missing stage timings: ' + result.log)
                    for (const [,stage,ms] of line.matchAll(/(\w+)=([\d.]+)ms/g)) {
                        (stages[stage] ??= []).push(Number(ms))
                    }
                }
            }
            if (round) samples[name].push(result.ms)
        }
    }
    const ms = Object.fromEntries(Object.entries(samples).map(([k,v]) => [k, +median(v).toFixed(2)]))
    const gpu_stages_ms = Object.fromEntries(Object.entries(stages).map(([k,v]) => [k, +median(v).toFixed(2)]))
    console.log(JSON.stringify({ project: spec, standalone, rounds, median_ms: ms, c_over_gpu: +(ms.c/ms.gpu).toFixed(3), stats, gpu_stages_ms, samples }))
}

try {
    for (const spec of projects) compare(spec)
} finally {
    rmSync(tmp, { recursive: true, force: true })
}
