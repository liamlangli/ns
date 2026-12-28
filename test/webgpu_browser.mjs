import { spawn } from 'node:child_process';
import { mkdtemp, rm } from 'node:fs/promises';
import { createServer } from 'node:http';
import { tmpdir } from 'node:os';
import { join } from 'node:path';

// Serve only the supplied fixtures to a disposable localhost browser.
export async function runWebGPU(chrome, assets, isolated = false) {
  let resolveResult, rejectResult;
  const result = new Promise((resolve, reject) => {
    resolveResult = resolve;
    rejectResult = reject;
  });
  const server = createServer(async (req, res) => {
    if (req.method === 'POST' && req.url === '/result') {
      try {
        let body = '';
        for await (const chunk of req) body += chunk;
        const report = JSON.parse(body);
        if (report.error) rejectResult(new Error(report.error));
        else resolveResult(report);
        res.writeHead(204).end();
      } catch (error) {
        rejectResult(error);
        res.writeHead(400).end();
      }
      return;
    }
    const asset = assets.get(req.url);
    if (!asset) {
      res.writeHead(404).end();
      return;
    }
    const headers = { 'Content-Type': asset[0] };
    if (isolated) {
      headers['Cross-Origin-Opener-Policy'] = 'same-origin';
      headers['Cross-Origin-Embedder-Policy'] = 'require-corp';
    }
    res.writeHead(200, headers).end(asset[1]);
  });
  await new Promise(resolve => server.listen(0, '127.0.0.1', resolve));
  const profile = await mkdtemp(join(tmpdir(), 'ns-webgpu-'));
  const browser = spawn(chrome, [
    '--headless', '--enable-unsafe-webgpu', '--no-first-run', '--no-default-browser-check',
    `--user-data-dir=${profile}`, `http://127.0.0.1:${server.address().port}/`,
  ], { stdio: ['ignore', 'ignore', 'inherit'] });
  const closed = new Promise(resolve => browser.once('close', resolve));
  browser.on('error', rejectResult);
  browser.on('exit', (code, signal) => rejectResult(new Error(`Chrome exited before reporting: ${signal ?? code}`)));
  const timeout = setTimeout(() => rejectResult(new Error('Timed out waiting for WebGPU readback')), isolated ? 90000 : 30000);
  try {
    return await result;
  } finally {
    clearTimeout(timeout);
    browser.kill();
    server.closeAllConnections();
    server.close();
    await closed;
    await rm(profile, { recursive: true, force: true, maxRetries: 3 });
  }
}
