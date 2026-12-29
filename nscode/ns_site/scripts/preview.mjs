// Local preview of the release bundle, including HTTP content negotiation.
import { createServer } from 'node:http'
import { extname, join } from 'node:path'
import { fileURLToPath } from 'node:url'
import { readFile, stat } from 'node:fs/promises'

const root = fileURLToPath(new URL('../dist/', import.meta.url))
const types = {'.html': 'text/html', '.js': 'text/javascript', '.wasm': 'application/wasm',
    '.png': 'image/png', '.bin': 'application/octet-stream'}
await stat(join(root, 'index.html'))
const server = createServer(async (request, response) => {
    const url = request.url.split('?')[0]
    const name = url === '/' ? 'index.html' : url.slice(1)
    const ext = extname(name)
    if (!/^(assets\/)?[\w.-]+$/.test(name) || !types[ext]) return response.writeHead(404).end()
    const headers = {'Content-Type': types[ext], 'Cache-Control': ext === '.html'
        ? 'no-cache' : 'public, max-age=31536000, immutable'}
    let suffix = ''
    if (['.js', '.wasm', '.html', '.bin'].includes(ext)) {
        headers.Vary = 'Accept-Encoding'
        const accepts = (request.headers['accept-encoding'] || '').split(/,\s*/)
        if (accepts.includes('br')) suffix = '.br'
        else if (accepts.includes('gzip')) suffix = '.gz'
        if (suffix) headers['Content-Encoding'] = suffix === '.br' ? 'br' : 'gzip'
    }
    try {
        const body = await readFile(join(root, name + suffix))
        headers['Content-Length'] = body.length
        response.writeHead(200, headers).end(request.method === 'HEAD' ? undefined : body)
    } catch {
        response.writeHead(404).end()
    }
})
server.listen(Number(process.env.PORT ?? 9017), '127.0.0.1', () => {
    console.log('http://127.0.0.1:' + server.address().port + '/')
})
