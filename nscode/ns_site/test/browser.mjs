import { execFileSync } from 'node:child_process'
import { existsSync } from 'node:fs'
import { mkdtemp, readFile, readdir, rm, writeFile } from 'node:fs/promises'
import { tmpdir } from 'node:os'
import { join, extname } from 'node:path'
import { fileURLToPath } from 'node:url'
import { gunzipSync } from 'node:zlib'
import { runWebGPU } from '../../../test/webgpu_browser.mjs'
import { checkSamples } from './gpu.mjs'

process.chdir(fileURLToPath(new URL('..', import.meta.url)))
const chrome = process.env.CHROME || [
    '/Applications/Google Chrome.app/Contents/MacOS/Google Chrome',
    '/usr/bin/google-chrome', '/usr/bin/chromium', '/usr/bin/chromium-browser'
].find(existsSync)
if (!chrome) throw new Error('Set CHROME to the Chrome executable')
const ns = process.env.NS || 'ns'
const realtime = process.argv.includes('--realtime')
const profile = realtime || process.argv.includes('--profile')
const files = ['fibonacci', 'halton', 'gelu']
const examples = await Promise.all(files.map(name => readFile('examples/' + name + '.ns', 'utf8')))
const fixtures = new Map()
const tmp = await mkdtemp(join(tmpdir(), 'site-examples-'))
try {
    const source = join(tmp, 'check.ns')
    const exe = join(tmp, 'check')
    await writeFile(source, [...examples, await readFile('test/samples.ns', 'utf8')].join('\n'))
    execFileSync(ns, ['run', source], {stdio: 'inherit'})
    execFileSync(ns, ['build', source, '-o', exe], {stdio: 'inherit'})
    execFileSync(exe, [], {stdio: 'inherit'})
    const curves = ['math', 'routes', 'conveyor_path', 'shots', 'tour', 'stream', 'atlas_codec', 'paper_path', 'links']
    const units = await Promise.all(curves.map(name => readFile('src/' + name + '.ns', 'utf8')))
    const sweep = join(tmp, 'clearance.ns')
    const checks = await Promise.all(['motion', 'clearance'].map(name => readFile('test/' + name + '.ns', 'utf8')))
    await writeFile(sweep, [...units, ...checks].join('\n'))
    execFileSync(ns, ['build', sweep, '-o', exe], {stdio: 'inherit'})
    execFileSync(exe, [], {stdio: 'inherit'})
    // The SDK supplies the stage explicitly, so the example names are free.
    for (const [name, stage, entry] of [['vertex', 'vertex', 'vs_strip'],
        ['halton', 'fragment', 'halton'], ['gelu', 'compute', 'gelu']]) {
        const program = name === 'vertex' ? await readFile('test/vertex.ns', 'utf8') : examples[files.indexOf(name)]
        const emit = `fn main() { print(shader_transpile_stage(${entry}, "wgsl", "${stage}")) }`
        await writeFile(source, program + '\n' + emit + '\n')
        fixtures.set('/' + name, ['text/plain', execFileSync(ns, ['run', source])])
    }
} finally {
    await rm(tmp, {recursive: true, force: true})
}

// No test accessors in the app. Drive its real input handlers and its
// requestAnimationFrame callback, with a clock independent of monitor Hz.
async function exercise(examples, profile, realtime, checkSamples) {
    const report = value => fetch('/result', {method: 'POST', body: JSON.stringify(value)})
    const fail = error => report({error: String(error?.stack || error)})
    const check = (ok, message) => { if (!ok) throw new Error(message) }
    const errors = []
    const clipboard = []
    const urls = []
    let adapter, device, app, tick
    let submits = 0
    window.alert = fail
    window.open = url => urls.push(url)
    Object.defineProperty(navigator, 'clipboard', {value: {writeText: async text => clipboard.push(text)}})
    Object.defineProperty(window, 'devicePixelRatio', {value: profile ? 2 : 1})
    Object.defineProperty(navigator, 'language', {value: 'zh-CN'})
    const instantiate = WebAssembly.instantiate
    WebAssembly.instantiate = async (...args) => {
        const result = await instantiate(...args)
        app = (result.instance || result).exports
        return result
    }
    const requestDevice = GPUAdapter.prototype.requestDevice
    GPUAdapter.prototype.requestDevice = async function (options) {
        adapter = this
        device = await requestDevice.call(this, options)
        device.addEventListener('uncapturederror', e => errors.push(e.error.message))
        device.pushErrorScope('validation')
        const submit = device.queue.submit.bind(device.queue)
        device.queue.submit = commands => { submits++; submit(commands) }
        return device
    }
    // Synthetic pointers have no OS capture.
    HTMLCanvasElement.prototype.setPointerCapture = () => {}
    window.addEventListener('error', e => fail(e.error || e.message))
    window.addEventListener('unhandledrejection', e => fail(e.reason))
    const started = performance.now()
    const ready = new Promise(resolve => {
        window.requestAnimationFrame = callback => { tick = callback; resolve() }
    })
    await ready
    const canvas = document.querySelector('canvas')
    check(document.querySelectorAll('canvas').length === 1 && !document.querySelector('button,input,div'), 'unexpected UI')
    const resize = (width, height) => {
        canvas.style.width = width + 'px'
        canvas.style.height = height + 'px'
    }
    const pointer = (type, x, y, pointerType = 'mouse') => canvas.dispatchEvent(new PointerEvent(type,
        {pointerType, isPrimary: true, pointerId: 1, button: 0, clientX: x, clientY: y, bubbles: true}))
    const click = (x, y, type) => {
        pointer('pointerdown', x, y, type)
        pointer('pointerup', x, y, type)
    }
    const key = key => {
        for (const event of ['keydown', 'keyup']) {
            canvas.dispatchEvent(new KeyboardEvent(event, {key, bubbles: true, cancelable: true}))
        }
    }
    const sleep = ms => new Promise(resolve => setTimeout(resolve, ms))
    let now = performance.now()
    const frame = async (dt = 40) => {
        const before = submits
        const start = performance.now()
        tick(now += dt)
        const cpu = performance.now() - start
        check(submits === before + 1, 'expected one GPU submission per frame at ' + now)
        await device.queue.onSubmittedWorkDone()
        await Promise.resolve()
        await Promise.resolve()
        return [cpu, performance.now() - start]
    }
    const settle = async () => { for (let i = 0; i < 9; i++) await frame(78) }
    const size = () => [canvas.width, canvas.height]
    const checkpoints = []
    const dt = 1000 / (profile ? 90 : 15)
    function summarize(stage, frames, extra = {}) {
        const cpu = frames.map(([t]) => t).sort((a, b) => a - b)
        const total = frames.map(([,t]) => t).sort((a, b) => a - b)
        const percentile = (arr, p) => +arr[Math.floor(arr.length * p)].toFixed(3)
        checkpoints.push({stage, ...extra, frames: frames.length,
            cpuP95: percentile(cpu, .95), p50: percentile(total, .5), p95: percentile(total, .95),
            p99: percentile(total, .99), max: +total.at(-1).toFixed(3),
            overBudget: total.filter(t => t > 1000 / 90).length})
    }
    // Schedule against a monotonic wall clock independently of display Hz.
    // Finish every GPU submission before the next sample, including stalls.
    async function measure(stage, count) {
        const samples = []
        const [width, height] = size()
        const start = performance.now()
        let late = 0
        for (let i = 0; i < count; i++) {
            const due = start + dt * i
            if (realtime && due > performance.now()) await sleep(Math.round(due - performance.now()))
            samples.push(await frame(dt))
            if (realtime && performance.now() > due + dt) late++
        }
        const fps = +((count - 1) * 1000 / (performance.now() - start)).toFixed(2)
        summarize(stage, samples, {width, height, heap: app.memory.buffer.byteLength,
            ...(realtime ? {fps, late} : {})})
        return samples
    }
    resize(profile ? 1920 : 1360, profile ? 1080 : 840)
    await frame()
    const cold = performance.now() - started
    const output = {gpu: [adapter.info?.vendor, adapter.info?.architecture], coldMs: +cold.toFixed(2)}
    check(document.documentElement.lang === 'en', 'default language')
    if (profile) {
        await measure('typing', 522)
        resize(1360, 840)
        await frame()
    }
    click(1175, 68)
    await frame()
    check(document.documentElement.lang === 'zh-CN', 'switch to Chinese')
    click(1185, 68)
    await frame()
    check(document.documentElement.lang === 'en', 'switch back to English')
    if (!profile) {
        click(680, 420) // Skip the prologue without activating compile.
        await frame()
    }
    // The three entry points share the opening frame. A click on any
    // program opens that file, including the helpers outside its excerpt.
    const anchors = [[353,450], [936,227], [1000,548]]
    for (let i = 0; i < 3; i++) {
        click(...anchors[i])
        await settle()
        click(1250, 770)
        await frame()
        check(clipboard.at(-1) === examples[i], 'source copy mismatch ' + i)
        key('Home')
        await settle()
    }
    key('End')
    await frame()
    click(120, 432)
    check(clipboard.at(-1) === 'curl -fsSL https://liamlangli.com/ns/install.sh | sh', 'shell command')
    click(244, 365)
    await frame()
    click(120, 432)
    check(clipboard.at(-1) === 'irm https://liamlangli.com/ns/install.ps1 | iex', 'PowerShell command')
    click(75, 524)
    click(176, 524)
    click(300, 524)
    const root = 'https://github.com/liamlangli/ns'
    check(urls[0] === root + '/tree/main/doc' && urls[1] === root && urls[2]?.startsWith(root + '/blob/main/nsc/README.md#'), 'links ' + urls)
    click(85, 65)
    await frame()
    click(680, 420)
    await settle()
    pointer('pointerdown', 410, 780)
    pointer('pointermove', 120, 780)
    await frame()
    pointer('pointermove', 900, 780)
    await frame()
    pointer('pointerup', 1240, 780)
    await frame()
    click(120, 432)
    check(clipboard.length === 6, 'scrubbing across both endpoints')
    resize(390, 844)
    key('Home')
    await settle()
    click(205, 716, 'touch')
    await settle()
    click(319, 805, 'touch')
    check(clipboard.at(-1) === examples[2], 'mobile kernel source')
    click(345, 38, 'touch')
    await settle()
    click(60, 506, 'touch')
    await frame()
    click(100, 578, 'touch')
    check(clipboard.at(-1).startsWith('curl '), 'mobile install')
    output.samples = await checkSamples(device, check)
    if (profile) resize(1920, 1080)
    else resize(1280, 800)
    const stages = ['source', 'coupons', 'receipts', 'code', 'link', 'pullback', 'compare', 'install']
    const times = [0, 3.44, 8.747, 14.027, 19.907, 26.027, 32.86, 38.36, 40]
    key('Home')
    await settle()
    const heap = app.memory.buffer.byteLength
    click(profile ? 960 : 640, profile ? 540 : 400)
    const timeline = await measure('all', Math.round(times.at(-1) * 1000 / dt) + 1)
    check(app.memory.buffer.byteLength === heap, 'Wasm heap grew during playback')
    if (profile) {
        for (const [i, stage] of stages.entries()) {
            const end = i + 1 === stages.length ? timeline.length : Math.ceil(times[i + 1] * 90)
            summarize(stage, timeline.slice(Math.ceil(times[i] * 90), end))
        }
    }
    const before = clipboard.length
    click(170, profile ? 560 : 420)
    check(clipboard.length === before + 1 && clipboard.at(-1).startsWith('curl '), 'did not reach installation')
    const error = await device.popErrorScope()
    check(!error && !errors.length, error?.message || errors.join('\n'))
    await report({...output, checkpoints})
}

const types = {'.js': 'text/javascript', '.wasm': 'application/wasm', '.bin': 'application/octet-stream', '.png': 'image/png'}
for (const file of await readdir('dist', {recursive: true})) {
    const type = types[extname(file)]
    if (!type) continue
    const data = await readFile('dist/' + file)
    if (extname(file) === '.bin' && !data.equals(gunzipSync(await readFile('assets/plate.bin')))) {
        throw new Error('Stale printing plate. Run npm run build.')
    }
    fixtures.set('/' + file, [type, data])
}
const shell = await readFile('dist/index.html', 'utf8')
const icon = shell.match(/<link rel="icon" href="\.\/(favicon\.[0-9a-f]{12}\.png)">/)?.[1]
if (!icon || !fixtures.get('/' + icon)?.[1].equals(await readFile('icon.png'))) {
    throw new Error('The site favicon must match the black ns icon')
}
const invoke = '(' + exercise + ')(' + JSON.stringify(examples) + ',' + profile + ',' + realtime + ',' + checkSamples + ')'
const boot = '<script>' + invoke + '.catch(e=>fetch("/result",{method:"POST",body:JSON.stringify({error:String(e.stack||e)})}))</script>'
fixtures.set('/', ['text/html', shell.replace('<script type="module"', () => boot + '<script type="module"')])
const result = await runWebGPU(chrome, fixtures, true)
console.log({gpu: result.gpu, firstCompletedFrameMs: result.coldMs, ...result.samples})
console.table(result.checkpoints)
