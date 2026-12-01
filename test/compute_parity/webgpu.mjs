import { spawn } from 'node:child_process';
import { mkdtemp, readFile, rm } from 'node:fs/promises';
import { createServer } from 'node:http';
import { tmpdir } from 'node:os';
import { join } from 'node:path';

const [chrome, bundle, bench] = process.argv.slice(2);
if (!chrome || !bundle) throw new Error('usage: webgpu.mjs <chrome executable> <Wasm bundle directory>');

const page = `<!doctype html><canvas width="64" height="64"></canvas><script type="module">
try {
  const { boot, specializeComputeSource } = await import('/ns-wasm.js');
  const { runtime, instance } = await boot('/vector_web.wasm');
  if (!runtime.device) throw new Error('WebGPU adapter unavailable');
  async function readback(dispatch, count) {
    runtime.device.pushErrorScope('validation');
    const address = dispatch();
    const { id, offset } = runtime.addressParts(address);
    const output = runtime.get(id, 'buffer');
    const size = count * Float32Array.BYTES_PER_ELEMENT;
    const buffer = runtime.device.createBuffer({ size, usage: GPUBufferUsage.COPY_DST | GPUBufferUsage.MAP_READ });
    const encoder = runtime.device.createCommandEncoder();
    encoder.copyBufferToBuffer(output, offset, buffer, 0, size);
    runtime.device.queue.submit([encoder.finish()]);
    const error = await runtime.device.popErrorScope();
    if (error) throw new Error(error.message);
    await buffer.mapAsync(GPUMapMode.READ);
    const values = new Float32Array(buffer.getMappedRange()).slice();
    buffer.unmap();
    buffer.destroy();
    return values;
  }
  const stride = 24, rows = 16, width = 17, height = 9;
  const values = await readback(instance.exports.vector_web_dispatch, stride * rows);
  for (let y = 0; y < rows; y++) {
    for (let x = 0; x < stride; x++) {
      const i = y * stride + x;
      const expected = x < width && y < height ? (i - 100) * 0.5 + (i % 7 - 3) : -4096;
      if (values[i] !== expected) throw new Error('vector (' + x + ', ' + y + '): ' + values[i] + ' != ' + expected);
    }
  }
  const partials = await readback(instance.exports.reduction_web_dispatch, 8);
  const sums = [0, 0, 0, 0, 0, 0, -4096, -4096];
  for (let y = 0; y < height; y++) {
    for (let x = 0; x < width; x++) {
      const group = Math.floor(y / 8) * 3 + Math.floor(x / 8);
      sums[group] += ((y * width + x) % 19 - 9) * 0.5;
    }
  }
  for (let i = 0; i < sums.length; i++) {
    if (partials[i] !== sums[i]) throw new Error('reduction ' + i + ': ' + partials[i] + ' != ' + sums[i]);
  }
  // Use the same independent f64 oracle as the CPU and Metal runners.
  const wasm = instance.exports;
  if (!wasm.low_precision_bits_valid()) throw new Error('IEEE f16/bf16 conversion regression');
  function arrayDescriptor(actual) {
    const count = actual.length;
    const descriptorSize = 12;
    const descriptor = runtime.allocStruct(descriptorSize + count * Float32Array.BYTES_PER_ELEMENT);
    const memory = runtime.view();
    memory.setUint32(descriptor, descriptor + descriptorSize, true);
    memory.setUint32(descriptor + 4, count, true);
    memory.setUint32(descriptor + 8, count, true);
    runtime.writeArray(descriptor, actual, 'f32');
    return descriptor;
  }
  for (const name of ['softmax', 'matmul']) {
    for (let test = 0; test < wasm.ml_web_case_count(); test++) {
      const count = wasm[name + '_web_count'](test);
      const actual = await readback(() => wasm[name + '_web_dispatch'](test), count);
      const mismatch = wasm[name + '_web_mismatch'](test, arrayDescriptor(actual));
      if (mismatch !== 0) throw new Error(name + ' case ' + test + ' mismatch at index ' + (mismatch - 1) + ': ' + actual[mismatch - 1]);
    }
  }
  const nativeF16 = runtime.device.features.has('shader-f16');
  if (Boolean(runtime.gpu('gpu_caps', []) & 32) !== nativeF16) throw new Error('native f16 capability mismatch');
  for (const variant of nativeF16 ? [true, false] : [false]) {
    runtime.nativeF16 = variant;
    const decoded = await readback(wasm.packed_decode_web_dispatch, 12);
    if (!wasm.packed_decode_valid(arrayDescriptor(decoded))) {
      throw new Error('packed decoding edge cases failed with native f16 ' + variant);
    }
    for (let test = 0; test < wasm.ml_web_case_count(); test++) {
      for (const format of variant ? [1] : [1, 2, 3]) {
        const actual = await readback(() => wasm.packed_web_dispatch(test, format), wasm.matmul_web_count(test));
        const mismatch = wasm.packed_web_mismatch(test, format, arrayDescriptor(actual));
        if (mismatch !== 0) throw new Error('packed matmul format ' + format + ', native f16 ' + variant + ', case ' + test + ' mismatch at index ' + (mismatch - 1));
      }
    }
  }
  runtime.nativeF16 = nativeF16;
  const fp4Decoded = await readback(wasm.fp4_decode_web_dispatch, 16);
  if (!wasm.fp4_decode_valid(arrayDescriptor(fp4Decoded))) {
    throw new Error('fp4 packed decoding failed');
  }
  const fp4Roundtrip = await readback(wasm.fp4_roundtrip_web_dispatch, 130);
  if (!wasm.fp4_roundtrip_valid(arrayDescriptor(fp4Roundtrip))) {
    throw new Error('fp4 shader roundtrip failed');
  }
  if (${Boolean(bench)}) {
    const { benchmarkMatmul } = await import('/bench/matmul.mjs');
    const benchmark = await benchmarkMatmul(runtime.shaders, specializeComputeSource);
    await fetch('/result', { method: 'POST', body: JSON.stringify({ benchmark }) });
  } else {
    const { vendor, architecture, isFallbackAdapter } = runtime.adapter.info;
    await fetch('/result', { method: 'POST', body: JSON.stringify({ vendor, architecture, isFallbackAdapter, nativeF16 }) });
  }
} catch (error) {
  await fetch('/result', { method: 'POST', body: JSON.stringify({ error: error.stack || String(error) }) });
}
</script>`;

const assets = new Map([
  ['/', ['text/html', page]],
  ['/ns-wasm.js', ['text/javascript', await readFile(join(bundle, 'ns-wasm.js'))]],
  ['/vector_web.wasm', ['application/wasm', await readFile(join(bundle, 'vector_web.wasm'))]],
]);
if (bench) {
  assets.set('/bench/matmul.mjs', ['text/javascript', await readFile(new URL('../../bench/ml/webgpu.mjs', import.meta.url))]);
  assets.set('/bench/case.json', ['application/json', await readFile(join(bench, 'case.json'))]);
  for (const format of ['f32', 'f16', 'bf16', 'fp4']) {
    for (const field of ['a', 'b']) {
      const name = format + '-' + field + '.bin';
      assets.set('/bench/' + name, ['application/octet-stream', await readFile(join(bench, name))]);
    }
  }
}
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
  if (bench) {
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
const timeout = setTimeout(() => rejectResult(new Error('Timed out waiting for WebGPU readback')), bench ? 90000 : 30000);
try {
  const adapter = await result;
  if (bench) console.log(JSON.stringify(adapter.benchmark));
  else console.log(`PASS: WebGPU f32 vector, reduction, stable softmax, and f32/f16/bf16/fp4 tiled matmul (${JSON.stringify(adapter)})`);
} finally {
  clearTimeout(timeout);
  browser.kill();
  server.closeAllConnections();
  server.close();
  await closed;
  await rm(profile, { recursive: true, force: true, maxRetries: 3 });
}
