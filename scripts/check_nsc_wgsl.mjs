// Compile generated WGSL modules with a real WebGPU device in headless Chrome.
import { spawn } from 'node:child_process'
import { mkdtemp, readFile, readdir, rm } from 'node:fs/promises'
import { createServer } from 'node:http'
import { tmpdir } from 'node:os'
import { join } from 'node:path'

const chrome = process.env.NS_WEBGPU_CHROME
const dirs = process.argv.slice(2)
if (!chrome || !dirs.length) throw Error('Set NS_WEBGPU_CHROME and supply one or more WGSL directories')
const shaders = []
for (const dir of dirs) {
    const files = (await readdir(dir)).filter(f => f.endsWith('.wgsl'))
    if (!files.length) throw Error('No WGSL in ' + dir)
    for (const file of files) shaders.push([file, await readFile(join(dir, file), 'utf8')])
}

const page = `<!doctype html><script type="module">
const errors = []
try {
    const device = await (await navigator.gpu.requestAdapter()).requestDevice()
    for (const [file, code] of await (await fetch('/modules')).json()) {
        device.pushErrorScope('validation')
        const shader = device.createShaderModule({ code, label:file })
        const info = await shader.getCompilationInfo()
        const validation = await device.popErrorScope()
        const messages = info.messages.filter(m => m.type === 'error')
        for (const m of messages) errors.push(file + ':' + m.lineNum + ' ' + m.message)
        if (!messages.length && validation) errors.push(file + ' ' + validation.message)
    }
} catch (e) { errors.push(String(e)) }
await fetch('/result', { method:'POST', body:JSON.stringify(errors) })
</script>`

const { promise, resolve, reject } = Promise.withResolvers()
const server = createServer(async (req, res) => {
    if (req.url === '/modules') return res.writeHead(200, {'Content-Type':'application/json'}).end(JSON.stringify(shaders))
    if (req.url === '/result' && req.method === 'POST') {
        let body = ''
        for await (const chunk of req) body += chunk
        res.end()
        try { resolve(JSON.parse(body)) } catch (e) { reject(e) }
        return
    }
    res.writeHead(200, {'Content-Type':'text/html'}).end(page)
})
await new Promise(ready => server.listen(0, '127.0.0.1', ready))
const profile = await mkdtemp(join(tmpdir(), 'nsc-wgsl-'))
const browser = spawn(chrome, [
    '--headless','--enable-unsafe-webgpu','--no-first-run','--no-default-browser-check',
    '--user-data-dir=' + profile,'http://127.0.0.1:' + server.address().port
], {stdio:'ignore'})
const closed = new Promise(done => browser.once('close', done))
browser.on('error', reject)
browser.on('exit', () => reject(Error('Chrome exited before validation completed')))
const timeout = setTimeout(() => reject(Error('WebGPU validation timed out')), 60000)
try {
    const errors = await promise
    if (errors.length) {
        for (const error of errors) console.error(error)
        process.exitCode = 1
    } else console.log('WebGPU compiled ' + shaders.length + ' WGSL modules')
} finally {
    clearTimeout(timeout)
    browser.kill()
    server.closeAllConnections()
    server.close()
    await closed
    await rm(profile, { recursive:true, force:true, maxRetries:3 })
}
