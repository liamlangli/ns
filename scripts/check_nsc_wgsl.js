// Compile generated WGSL modules with a real WebGPU device.
const errors = []
try {
    const device = await (await navigator.gpu.requestAdapter()).requestDevice()
    for (const [file, path] of await (await fetch('/modules.json')).json()) {
        const response = await fetch(path)
        if (!response.ok) throw Error('Missing shader ' + file)
        const code = await response.text()
        device.pushErrorScope('validation')
        const shader = device.createShaderModule({ code, label:file })
        const info = await shader.getCompilationInfo()
        const validation = await device.popErrorScope()
        const messages = info.messages.filter(m => m.type === 'error')
        for (const m of messages) errors.push(file + ':' + m.lineNum + ' ' + m.message)
        if (!messages.length && validation) errors.push(file + ' ' + validation.message)
    }
} catch (e) { errors.push(String(e)) }
await fetch('/result', { method:'POST', body:JSON.stringify(errors.length ? {error: errors.join('\n')} : {}) })
