// No test accessors in the app. Drive its real input handlers and its
// requestAnimationFrame callback, with a clock independent of monitor Hz.
async function exercise(profile, realtime) {
    const report = value => fetch('/result', {method: 'POST', body: JSON.stringify(value)})
    const fail = error => report({error: String(error?.stack || error)})
    const check = (ok, message) => { if (!ok) throw new Error(message) }
    const errors = []
    const clipboard = []
    const urls = []
    // Observe the real decoded buffers and offsets without playing audio
    // through the test computer's speakers.
    const tracks = new Map()
    let effectStart = 0
    let effectStarts = 0
    const source = AudioBufferSourceNode.prototype
    const startSource = source.start
    const stopSource = source.stop
    source.start = function (when, offset) {
        startSource.call(this, when, offset)
        if (this.context instanceof AudioContext) {
            const latency = (this.context.baseLatency || 0) + (this.context.outputLatency || 0)
            tracks.set(this, offset - latency)
            if (!this.loop) {
                effectStart = when
                effectStarts++
            }
        }
    }
    source.stop = function (when) {
        stopSource.call(this, when)
        tracks.delete(this)
    }
    const effectsOffset = () => [...tracks].find(([node]) => !node.loop)?.[1]
    // Check the actual decoded transients against the visual motion, not
    // just the playhead reported by Wasm. Include AAC priming and resampling.
    function checkAttacks(buffer, program) {
        const rate = buffer.sampleRate
        const samples = buffer.getChannelData(0)
        const errors = []
        function attack(time, name, threshold = .015) {
            const center = Math.round((5.78 + time) * rate)
            const range = Math.ceil(.005 * rate)
            let index = center - range
            while (index <= center + range && Math.abs(samples[index]) < threshold) index++
            check(index > center - range && index <= center + range, 'missing or early ' + name + ' at ' + time)
            errors.push(Math.abs(index - center) * 1000 / rate)
        }
        const count = program.trimEnd().length
        attack(5.25 * (Math.sqrt(.38 ** 2 + 2.48 / count) - .38) / 1.24 - 5.78, 'first cursor')
        const letters = program.indexOf('\n')
        for (let i = 0; i < letters; i++) {
            attack((1.4 + (i + .5) * 2.06 / letters) / .75, 'typewriter ' + i)
        }
        // Invert the smoothstep used by the two conveyor drives.
        const travel = u => .5 - Math.sin(Math.asin(1 - 2 * u) / 3)
        for (const distance of [141, 435, 729]) {
            attack((7.13 + 2.42 * travel(distance / 914)) / .75, 'receipt')
        }
        attack(10.875 / .75, 'winder')
        attack((10.875 + 3 * .352 + 1.49) / .75, 'reel brake')
        for (const delay of [0, .347]) {
            for (const distance of [137, 411]) {
                attack((15.76 + delay + 2.81 * travel(distance / 655)) / .75, 'carton')
            }
        }
        // The camera accelerates and brakes twice. Measure the air around
        // each glide midpoint, clear of the release and latch transients.
        function rms(t) {
            const mid = Math.round((5.78 + t / .75) * rate)
            const radius = Math.round(.05 * rate)
            let sum = 0
            for (let i = mid - radius; i < mid + radius; i++) sum += samples[i] ** 2
            return Math.sqrt(sum / (2 * radius))
        }
        for (const [begin, end] of [[19.10, 21.43], [21.67, 24.04]]) {
            const rush = rms((begin + end) / 2)
            check(rush > .01 && rush > 4 * Math.max(rms(begin), rms(end)), 'camera sweep at ' + begin)
        }
        attack(22.14 / .75, 'cover release', .06)
        attack(22.92 / .75, 'cover latch', .12)
        attack(33.36, 'benchmark')
        attack(38.36, 'installation', .002)
        const ending = samples.subarray(Math.floor((5.78 + 38.36) * rate))
        check(ending.every(x => Math.abs(x) < .05), 'unexpected loud installation cue')
        return {attacks:errors.length, maxErrorMs:+Math.max(...errors).toFixed(2)}
    }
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
        const module = result.module || args[0]
        check(WebAssembly.Module.customSections(module, 'ns.shaders')[0]?.byteLength, 'missing ns.shaders')
        app = (result.instance || result).exports
        for (const name of ['memory','main','frame','gpu_frame_time','activate','press','release',
            'cancel_press','copied','fullscreen_changed','language_tag','sound_changed','effects_time','music_level'])
            check(app[name], 'missing export ' + name)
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
    const examples = await Promise.all(['fibonacci','halton','gelu'].map(async name =>
        (await fetch('/' + name + '.ns')).text()))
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
        let drift = 0
        const starts = effectStarts
        for (let i = 0; i < count; i++) {
            const due = start + dt * i
            if (realtime && due > performance.now()) await sleep(Math.round(due - performance.now()))
            samples.push(await frame(dt))
            if (realtime && stage === 'all' && app.effects_time() >= 0) {
                const node = [...tracks.keys()].find(track => !track.loop)
                check(node, 'missing effects during playback')
                const position = tracks.get(node) + node.context.currentTime - effectStart
                drift = Math.max(drift, Math.abs(position - app.effects_time()))
            }
            if (realtime && performance.now() > due + dt) late++
        }
        const fps = +((count - 1) * 1000 / (performance.now() - start)).toFixed(2)
        if (realtime && stage === 'all') {
            output.sync.restarts = effectStarts - starts
            output.sync.maxDriftMs = +(drift * 1000).toFixed(2)
        }
        summarize(stage, samples, {width, height, heap: app.memory.buffer.byteLength,
            ...(realtime ? {fps, late} : {})})
        return samples
    }
    resize(profile ? 1920 : 1360, profile ? 1080 : 840)
    await frame()
    const cold = performance.now() - started
    const output = {gpu: [adapter.info?.vendor, adapter.info?.architecture], coldMs: +cold.toFixed(2)}
    check(document.documentElement.lang === 'en', 'default language')
    for (let i = 0; i < 200 && tracks.size < 2; i++) {
        await sleep(20)
        await frame(0)
    }
    check(tracks.size === 2 && Math.abs(effectsOffset()) < .001, 'opening music and typing')
    for (const node of tracks.keys()) {
        check(Math.abs(node.buffer.duration - (node.loop ? 40 : 46)) < .1, 'audio duration')
        if (!node.loop) output.sync = checkAttacks(node.buffer, examples[0])
    }
    const speaker = profile ? [1840, 87] : [1298, 68]
    click(...speaker)
    await frame(0)
    check(!tracks.size && localStorage.getItem('ns_site.muted') === '1', 'mute both tracks')
    click(...speaker)
    await frame(0)
    check(tracks.size === 2 && localStorage.getItem('ns_site.muted') === '0', 'restore both tracks')
    for (let i = 0; i < 3; i++) {
        key('Tab')
        await frame(0)
    }
    key('Enter')
    check(!tracks.size, 'keyboard mute')
    key('Enter')
    check(tracks.size === 2, 'keyboard restore')
    key('m')
    check(!tracks.size, 'mute shortcut')
    key('m')
    check(tracks.size === 2, 'unmute shortcut')
    if (profile) {
        await measure('typing', 522)
        resize(1360, 840)
        await frame()
    }
    click(1129, 68)
    await frame()
    check(document.documentElement.lang === 'zh-CN', 'switch to Chinese')
    click(1139, 68)
    await frame()
    check(document.documentElement.lang === 'en', 'switch back to English')
    if (!profile) {
        click(680, 420) // Skip the prologue without activating compile.
        await frame()
    }
    check(tracks.size === 1 && effectsOffset() === undefined, 'typing stopped')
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
    check(tracks.size === 2 && effectsOffset() >= 5.77, 'compile starts machinery')
    key(' ')
    await frame()
    check(!tracks.size, 'pause both tracks')
    key('ArrowRight')
    await frame()
    key(' ')
    check(Math.abs(effectsOffset() - (5.78 + .702 + 1.5)) < .012, 'resume at seek position')
    await frame()
    Object.defineProperty(document, 'hidden', {value:true, configurable:true})
    document.dispatchEvent(new Event('visibilitychange'))
    check(!tracks.size, 'hidden tab')
    delete document.hidden
    document.dispatchEvent(new Event('visibilitychange'))
    check(tracks.size === 2 && Math.abs(effectsOffset() - app.effects_time()) < .01, 'visible tab')
    pointer('pointerdown', 410, 780)
    pointer('pointermove', 120, 780)
    await frame()
    check(!tracks.size, 'silent scrub')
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
    click(359, 38, 'touch')
    await frame()
    check(!tracks.size, 'mobile mute')
    click(359, 38, 'touch')
    await frame()
    check(tracks.size === 1, 'mobile restore music')
    click(303, 38, 'touch')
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
    check(tracks.size === 1 && effectsOffset() === undefined, 'only music at installation')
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

const mode = document.currentScript.dataset.mode
exercise(mode !== '', mode === 'realtime').catch(error =>
    fetch('/result', {method:'POST', body: JSON.stringify({error: String(error.stack || error)})}))
