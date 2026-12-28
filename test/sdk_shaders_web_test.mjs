// Run the shipping UI, mipmap and WebXR render paths on a real browser device.
import { readFile } from 'node:fs/promises';
import { join } from 'node:path';
import { ALL_WASM_PARTS } from './ns_wasm_loader.mjs';
import { runWebGPU } from './webgpu_browser.mjs';

async function check() {
  const { NSBrowserRuntime, NSWebGPUUI } = await import('/ns-wasm.js');
  const canvas = document.querySelector('canvas');
  const rt = new NSBrowserRuntime(canvas);
  const device = rt.device = await (await navigator.gpu.requestAdapter()).requestDevice();
  const format = rt.format = 'rgba8unorm';
  const usage = GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.RENDER_ATTACHMENT |
    GPUTextureUsage.COPY_DST | GPUTextureUsage.COPY_SRC;
  const pixel = (data, x, y, expected, label) => {
    const offset = y * 256 + x * 4;
    const got = data.slice(offset, offset + 4);
    if (expected.some((v, i) => Math.abs(got[i] - v) > 2)) throw Error(`${label} got ${got}, expected ${expected}`);
  };
  async function read(texture, mipLevel = 0) {
    const width = Math.max(1, texture.width >> mipLevel);
    const height = Math.max(1, texture.height >> mipLevel);
    const buffer = device.createBuffer({ size: height * 256, usage: GPUBufferUsage.COPY_DST | GPUBufferUsage.MAP_READ });
    rt.ensureEncoder().copyTextureToBuffer({ texture, mipLevel }, { buffer, bytesPerRow: 256 }, [width, height]);
    device.queue.submit([rt.commandEncoder.finish()]);
    rt.commandEncoder = null;
    const error = await device.popErrorScope();
    if (error) throw Error(error.message);
    await buffer.mapAsync(GPUMapMode.READ);
    const data = new Uint8Array(buffer.getMappedRange()).slice();
    buffer.destroy();
    return data;
  }

  for (const width of [4, 5]) {
    device.pushErrorScope('validation');
    const texture = device.createTexture({ size: [width, 2], format, usage, mipLevelCount: 3 });
    const id = rt.put('texture', { texture, format, mipCount: 3 });
    const data = new Uint8Array(width * 2 * 4);
    for (let i = 0; i < 2 * width; i++) data.set([40 * (i % width), i < width ? 0 : 200, 40, 255], i * 4);
    device.queue.writeTexture({ texture }, data, { bytesPerRow: width * 4 }, [width, 2]);
    if (!rt.gpu('gpu_texture_generate_mipmaps', [id])) throw Error('mipmap generation failed');
    const mip = await read(texture, 1);
    pixel(mip, 0, 0, [width * 10 - 20, 100, 40, 255], 'mip left');
    pixel(mip, 1, 0, [width * 30 - 20, 100, 40, 255], 'mip right');
    device.pushErrorScope('validation');
    pixel(await read(texture, 2), 0, 0, [(width - 1) * 20, 100, 40, 255], 'final mip');
  }

  device.pushErrorScope('validation');
  const output = device.createTexture({ size: [64, 32], format, usage });
  rt.uiInsets = () => ({ left: 0, top: 0 });
  rt.uiSurfaceSize = () => [64, 32];
  const ui = new NSWebGPUUI(rt, canvas, { configure() {}, getCurrentTexture() { return output; } });
  await ui.pipelineReady;
  const green = 0xff00ff00, blue = 0xffff0000, red = 0xff0000ff, white = 0xffffffff;
  const clip = { x: 0, y: 0, w: 64, h: 32 };
  const glyph = ui.imageAtlas({ width: 1, height: 1, rgba: new Uint8Array([255, 255, 0, 255]) });
  rt.uiAtlases.set(4, { gpu: ui.imageAtlas({ width: 1, height: 1, rgba: new Uint8Array([32, 80, 96, 255]) }) });
  const commands = [
    { kind: 'fillRect', x: 0, y: 0, w: 12, h: 12, color: 0x800000ff, clip: { ...clip, w: 7 } },
    { kind: 'fillRoundRect', x: 16, y: 0, w: 12, h: 12, radius: 6, color: green, clip },
    { kind: 'strokeRect', x: 32, y: 2, w: 12, h: 10, thickness: 3, color: blue, clip },
    { kind: 'strokeLine', x0: 48, y0: 1, x1: 60, y1: 13, thickness: 3, color: red, clip },
    { kind: 'image', atlas: 4, x: 0, y: 16, w: 12, h: 12, color: white, sx: 0, sy: 0, clip },
    { kind: 'triangle', x0: 16, y0: 16, x1: 28, y1: 16, x2: 16, y2: 28, color: blue, clip },
    { kind: 'text', x: 32, y: 16, clip },
    { kind: 'axialGradient', x: 48, y: 16, w: 12, h: 12, first: red, last: blue, clip },
  ];
  // A synthetic MSDF texel exercises the median and the atlas binding independently of font decoding.
  ui.text = () => ui.item([32, 16, 12, 12], [0, 0, 64, 32], 6, green,
    { texture: glyph.texture, uv: [0, 0, 1, 1], shape: [4, 42, 0, 0] });
  ui.flush({ commands }, 0, { r: 0, g: 0, b: 0, a: 0 });
  const pixels = await read(output);
  pixel(pixels, 5, 5, [128, 0, 0, 128], 'premultiplied color');
  pixel(pixels, 8, 5, [0, 0, 0, 0], 'clip');
  pixel(pixels, 16, 0, [0, 0, 0, 0], 'rounded corner');
  pixel(pixels, 22, 6, [0, 255, 0, 255], 'rounded fill');
  pixel(pixels, 32, 7, [0, 0, 255, 255], 'stroke');
  pixel(pixels, 33, 7, [0, 0, 128, 128], 'antialiased stroke');
  pixel(pixels, 38, 7, [0, 0, 0, 0], 'stroke interior');
  pixel(pixels, 54, 7, [255, 0, 0, 255], 'line');
  pixel(pixels, 6, 22, [32, 80, 96, 255], 'atlas');
  pixel(pixels, 18, 18, [0, 0, 255, 255], 'triangle');
  pixel(pixels, 38, 22, [0, 255, 0, 255], 'MSDF');
  pixel(pixels, 50, 22, [202, 0, 53, 255], 'gradient');

  // A stem and a dot from the actual atlas must keep their ink as they
  // move between pixels, including text scaled down to 12 physical pixels.
  delete ui.text;
  device.pushErrorScope('validation');
  await ui.loadFonts({ 0: ['/latin_mono.nsfont', 'FONT_MAIN'] });
  const letters = [];
  for (let i = 0; i < 8; ++i) {
    const x = i * 8 + 2 + i / 8, y = 1 + (i % 4) / 4;
    letters.push({ kind: 'text', x, y, text: 'l', px: 12, fontType: 0, color: white, clip });
    letters.push({ kind: 'text', x, y: y + 16, text: '.', px: 24, scaleX: 0.5, scaleY: 0.5, fontType: 0, color: white, clip });
  }
  ui.flush({ commands: letters }, 0, { r: 0, g: 0, b: 0, a: 0 });
  const text = await read(output);
  for (const top of [0, 16]) {
    const ink = Array(8).fill(0);
    for (let y = top; y < top + 16; ++y) for (let x = 0; x < 64; ++x) {
      ink[x >> 3] += text[y * 256 + x * 4 + 3];
    }
    const low = Math.min(...ink);
    if (low <= 255 || Math.max(...ink) >= low * 1.10) throw Error(`Unstable 12px MSDF coverage: ${ink}`);
  }

  const xr = rt.ensureXRWebGLBlit();
  if (!xr) throw Error('WebGL2 unavailable');
  const { gl, gpuContext, gpuCanvas, glCanvas } = xr;
  glCanvas.width = glCanvas.height = gpuCanvas.width = gpuCanvas.height = 2;
  gpuContext.configure({ device, format, usage });
  const rows = new Uint32Array([red, red, blue, blue]);
  device.queue.writeTexture({ texture: gpuContext.getCurrentTexture() }, rows, { bytesPerRow: 8 }, [2, 2]);
  rt.xrLayer = { framebuffer: null };
  rt.blitXRWebGL({ x: 0, y: 0, width: 2, height: 2 });
  const rgba = new Uint8Array(4);
  gl.readPixels(0, 0, 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, rgba);
  pixel(rgba, 0, 0, [0, 0, 255, 255], 'WebXR lower row');
  gl.readPixels(1, 1, 1, 1, gl.RGBA, gl.UNSIGNED_BYTE, rgba);
  pixel(rgba, 0, 0, [255, 0, 0, 255], 'WebXR upper row');
}

// An alternate generated directory exercises the standalone nsc build with
// the same runtime and pixel expectations as the SDK build.
const parts = await Promise.all(ALL_WASM_PARTS.map(name => {
  const path = process.argv[3] && name.endsWith('.generated.js')
    ? join(process.argv[3], name) : new URL('../lib/wasm/' + name, import.meta.url);
  return readFile(path, 'utf8');
}));
const page = `<!doctype html><canvas width="64" height="32"></canvas><script type="module">
const report = {};
try { await (${check.toString()})(); } catch (e) { report.error = e.stack || String(e); }
await fetch('/result', { method: 'POST', body: JSON.stringify(report) });
</script>`;
await runWebGPU(process.argv[2], new Map([
  ['/', ['text/html', page]],
  ['/ns-wasm.js', ['text/javascript', parts.join('\n') + '\nexport { NSWebGPUUI };']],
  ['/latin_mono.nsfont', ['application/octet-stream', await readFile(new URL('../lib/assets/latin_mono.nsfont', import.meta.url))]],
]));
console.log('PASS: SDK WebGPU UI, even/odd mipmaps and WebXR WebGL2 blit pixel readback.');
