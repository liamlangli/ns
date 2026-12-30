import assert from '/assert.js';
import { NSBrowserRuntime } from '/ns-wasm.js';

const wasm = await (await fetch('/wasm-ui.wasm')).arrayBuffer();
assert(WebAssembly.validate(wasm));

// Every ui import the program uses must be a real browser entry point, not a
// name the emitter accepted and the middleware throws on.
const module = new WebAssembly.Module(wasm);
const uiImports = WebAssembly.Module.imports(module).filter(item => item.module === 'ui').map(item => item.name);
assert(uiImports.length > 30, `expected the ui surface to be imported, got ${uiImports.length}`);

const painted = [];
const arcs = [];
const images = [];
const roundRects = [];
const canvasStates = [];
const context = {
  matrix: { a: 1, b: 0, c: 0, d: 1, e: 0, f: 0 }, shadowBlur: 0, shadowOffsetX: 0,
  save() { canvasStates.push({ matrix: this.matrix, shadowBlur: this.shadowBlur, shadowOffsetX: this.shadowOffsetX }); },
  restore() { Object.assign(this, canvasStates.pop()); },
  setTransform(a, b, c, d, e, f) { this.matrix = { a, b, c, d, e, f }; },
  getTransform() { return this.matrix; },
  translate() {}, beginPath() {}, clip() {}, rect() {},
  roundRect(...path) {
    roundRects.push({ path, blur: this.shadowBlur, offsetX: this.shadowOffsetX, translationX: this.matrix.e });
  },
  arc(...args) { arcs.push(args); }, moveTo() {}, lineTo() {}, closePath() {},
  fill() { painted.push('fill'); }, stroke() { painted.push('stroke'); },
  fillRect() { painted.push('fillRect'); }, strokeRect() { painted.push('strokeRect'); },
  clearRect() { painted.push('clearRect'); },
  drawImage(...args) { images.push({ args, smoothing: this.imageSmoothingEnabled }); }, rotate() {},
  transform(a, b, c, d, e, f) { painted.push(`transform:${[a, b, c, d, e, f].map(x => Math.round(x * 100) / 100).join(',')}`); },
  fillText(text) { painted.push(`text:${text}`); },
  // A fixed 8 px cell keeps the expected metrics arithmetic exact.
  measureText(text) { return { width: [...text].length * 8 }; },
};
const canvas = {
  clientWidth: 480, clientHeight: 270, width: 0, height: 0, style: {},
  setAttribute() {}, addEventListener() {}, focus() {},
  getBoundingClientRect() { return { left: 0, top: 0 }; },
  getContext(kind) { assert.equal(kind, '2d'); return context; },
};
Object.defineProperty(globalThis, 'window', { configurable: true, value: {
  devicePixelRatio: 1, addEventListener() {},
} });
const created = [];
Object.defineProperty(globalThis, 'document', { configurable: true, value: {
  title: 'ui',
  body: { appendChild(node) { created.push(node); } },
  createElement(tag) {
    return { tag, style: { cssText: '' }, width: 0, height: 0,
      getContext(kind) { return kind === '2d' ? context : null; } };
  },
} });
const padding = { getPropertyValue(key) { return this[key.slice('--ns-safe-'.length)] || '0px'; } };
Object.defineProperty(globalThis, 'getComputedStyle', { configurable: true, value: () => padding });

const runtime = new NSBrowserRuntime(canvas);
const instance = new WebAssembly.Instance(module, runtime.importsFor(module));
runtime.instance = instance;
runtime.memory = instance.exports.memory;
assert.equal(runtime.initializeCanvasUI(), true);
instance.exports.__ns_init();
instance.exports.main();

// Renderer metrics, read back through the same struct layout the module emits.
assert.equal(instance.exports.canvas_width(), 480);
assert.equal(instance.exports.surface_height(), 270);
assert.equal(instance.exports.safe_left(), 0);
assert.equal(instance.exports.layout_centered_x(), 40);
assert.equal(instance.exports.surface_rect_y(), 0);
assert.equal(instance.exports.clipped_after_push(), 1);
assert.equal(instance.exports.measure_width(), 48);
// The caret snaps to the nearer glyph edge, in UTF-8 byte offsets.
assert.equal(instance.exports.caret_at(0), 0);
assert.equal(instance.exports.caret_at(19), 2);
assert.equal(instance.exports.caret_at(20), 3);
assert.equal(instance.exports.packed() >>> 0, 0xff804020);
assert.equal(instance.exports.packed_floats() >>> 0, 0xff3f7fff);
assert.equal(instance.exports.wrapped_height(), instance.exports.line_height() * 2);

// A whole frame of draw calls reaches the canvas.
instance.exports.draw_frame();
assert(painted.includes('fillRect'), 'rectangles are painted');
assert(painted.includes('text:native UI'), 'text is painted');
assert(painted.includes('text:scaled UI'), 'scaled text is painted');
assert(painted.includes('transform:0.8,0,0,0.4,0,0'), 'text preserves independent x/y scale');
assert(painted.filter(entry => entry.startsWith('text:天') || entry.startsWith('text:行')).length >= 2,
  'vertical text paints one glyph per cell');
assert(painted.includes('stroke'), 'strokes are painted');
assert(arcs.some(args => JSON.stringify(args) === '[40,40,14,0.1,1.5]'));
assert(arcs.some(args => JSON.stringify(args) === '[40,40,10,1.5,0.1,true]'));

// Both Wasm imports carry the feather to the canvas. The blur scales with DPR,
// wide feathers fit within the shape, and the next fill keeps its normal edge.
window.devicePixelRatio = 2;
roundRects.length = 0;
instance.exports.feather_frame();
window.devicePixelRatio = 1;
assert.deepEqual(roundRects, [
  { path: [13, 15, 42, 14, 5], blur: 12, offsetX: 117, translationX: -117 },
  { path: [13, 45, 42, 6, [1, 2, 3, 0]], blur: 12, offsetX: 117, translationX: -117 },
  { path: [10, 62, 48, 20, 4], blur: 0, offsetX: 0, translationX: 0 },
]);

// UI_FONT_MAIN (0), UI_FONT_MONO (1), and UI_FONT_ZH (2) return identical
// ui_text_v_center_y values and shift Canvas 2D fillText from each face's
// measured ink center so side-by-side labels share the same visual midline.
const tyMain = instance.exports.v_center_y(10, 30, 16, 0);
const tyMono = instance.exports.v_center_y(10, 30, 16, 1);
const tyZh = instance.exports.v_center_y(10, 30, 16, 2);
assert(Math.abs(tyMain - tyMono) < 1e-6 && Math.abs(tyMono - tyZh) < 1e-6,
  'MSDF faces must share ui_text_v_center_y');
const alignCalls = [];
const alignCtx = {
  font: '',
  textBaseline: 'alphabetic',
  save() { alignCtx._savedFont = alignCtx.font; alignCtx._savedBase = alignCtx.textBaseline; },
  restore() { alignCtx.font = alignCtx._savedFont; alignCtx.textBaseline = alignCtx._savedBase; },
  measureText(text) {
    // At 100px with textBaseline='top', simulate distinct ink centers:
    // monospace=0.45*px, main=0.52*px, chinese=0.61*px.
    if (String(alignCtx.font).includes('monospace')) {
      return { width: [...text].length * 8, actualBoundingBoxAscent: -10, actualBoundingBoxDescent: 80 };
    }
    if (text === '中') {
      return { width: [...text].length * 10, actualBoundingBoxAscent: -16, actualBoundingBoxDescent: 106 };
    }
    return { width: [...text].length * 8, actualBoundingBoxAscent: -17, actualBoundingBoxDescent: 87 };
  },
  fillText(text, x, y) { alignCalls.push({ text, x, y, font: alignCtx.font }); },
};
const inkCenterFor = (face, drawY, px) => {
  const ratio = face === 1 ? 0.45 : (face === 2 ? 0.61 : 0.52);
  return drawY + ratio * px;
};
[0, 1, 2].forEach((face) => {
  const ty = instance.exports.v_center_y(10, 30, 16, face);
  runtime.paintUICommand(alignCtx, { kind: 'text', fontType: face, text: face === 2 ? '中' : '0',
    x: 0, y: ty, px: 16, color: 0xffffffff });
  const call = alignCalls[alignCalls.length - 1];
  assert(Math.abs(inkCenterFor(face, call.y, 16) - 25.0) < 1e-6,
    `centered face ${face} visual midpoint landed at ${inkCenterFor(face, call.y, 16)}`);
});
const rawBefore = alignCalls.length;
[0, 1, 2].forEach((face) => {
  runtime.paintUICommand(alignCtx, { kind: 'text', fontType: face, text: face === 2 ? '中' : 'H',
    x: 0, y: 12, px: 20, color: 0xffffffff });
});
const rawMids = [0, 1, 2].map((face, idx) => inkCenterFor(face, alignCalls[rawBefore + idx].y, 20));
assert(Math.abs(rawMids[0] - rawMids[1]) < 1e-6 && Math.abs(rawMids[1] - rawMids[2]) < 1e-6,
  `side-by-side raw-y midpoints diverged: ${rawMids.join(', ')}`);

// A 3D panel maps the canvas affinely onto its projected corners: with an
// identity camera the panel spans the middle half of the 480 x 270 screen.
painted.length = 0;
instance.exports.panel_frame();
assert(painted.includes('transform:0.5,0,0,0.5,120,67.5'), `panel transform: ${painted.filter(e => e.startsWith('transform'))}`);
assert(painted.includes('fillRect'), 'the panel content is painted');
// A fingertip a quarter unit right of centre lands three quarters across the
// canvas; it presses once it crosses the panel plane from in front.
assert.equal(instance.exports.panel_touch_x(-0.9), 360);
assert.equal(instance.exports.panel_touch_pressed(-1.1), 1);
assert.equal(instance.exports.panel_touch_pressed(-1.2), 0, 'a held touch presses once');
instance.exports.panel_clear();

// A device safe area moves the content origin and shrinks the canvas.
padding.top = '47px';
padding.bottom = '34px';
runtime.syncView(runtime.activeView);
assert.equal(instance.exports.canvas_width(), 480);
assert.equal(instance.exports.surface_height(), 270);
assert.equal(instance.exports.safe_left(), 0);
assert.equal(instance.exports.surface_rect_y(), -47);
padding.top = '0px';
padding.bottom = '0px';
runtime.syncView(runtime.activeView);

// Widgets read the pointer state out of the view record the middleware keeps.
const view = runtime.activeView;
runtime.viewImport('view_on_mouse_move', [view, 40, 20]);
instance.exports.widget_frame();
assert.equal(instance.exports.widget_mouse_x(), 40);
assert.equal(instance.exports.click_count(), 0);
runtime.viewImport('view_on_mouse_btn', [view, 0, 0]);
instance.exports.widget_frame();
runtime.viewImport('view_input_reset', [view]);
runtime.viewImport('view_on_mouse_move', [view, 40, 20]);
runtime.viewImport('view_on_mouse_btn', [view, 0, 1]);
instance.exports.widget_frame();
assert.equal(instance.exports.click_count(), 1, 'press then release inside the button clicks it');
runtime.viewImport('view_input_reset', [view]);

// A button that is not the first one drawn is still clickable: the press is
// held by the widget it landed on, not released by whichever came first.
runtime.viewImport('view_on_mouse_move', [view, 130, 20]);
runtime.viewImport('view_on_mouse_btn', [view, 0, 0]);
instance.exports.widget_frame();
runtime.viewImport('view_input_reset', [view]);
runtime.viewImport('view_on_mouse_move', [view, 130, 20]);
runtime.viewImport('view_on_mouse_btn', [view, 0, 1]);
instance.exports.widget_frame();
assert.equal(instance.exports.more_click_count(), 1, 'a later button in the same frame clicks too');
assert.equal(instance.exports.click_count(), 1, 'and the first one is not clicked with it');
runtime.viewImport('view_input_reset', [view]);

// Dragging the slider writes its value back through the same widget state.
runtime.viewImport('view_on_mouse_move', [view, 10, 70]);
runtime.viewImport('view_on_mouse_btn', [view, 0, 0]);
instance.exports.widget_frame();
runtime.viewImport('view_on_mouse_move', [view, 60, 70]);
instance.exports.widget_frame();
assert.equal(Math.round(instance.exports.slider_now() * 100), 50, 'the slider tracks the drag');

// A drag across a read-only label selects the bytes under it.
assert.equal(instance.exports.select_range(0, 24), 3);
assert.equal(runtime.readString(instance.exports.selected_text()), 'sel');

// A transparent clear empties the target instead of painting a colour over the
// last frame, which is what leaves a gpu scene visible under a ui overlay.
painted.length = 0;
instance.exports.overlay_frame();
assert.deepEqual(painted, ['clearRect'], 'a zero-alpha clear paints nothing of its own');

// And an application that draws with gpu as well keeps WebGPU on its own
// canvas: the ui module is handed a transparent overlay above it.
const sceneCanvas = {
  clientWidth: 320, clientHeight: 200, width: 0, height: 0, style: {},
  setAttribute() {}, addEventListener() {}, focus() {},
  getBoundingClientRect() { return { left: 12, top: 8, width: 320, height: 200 }; },
  getContext(kind) {
    assert.notEqual(kind, '2d', 'the ui module must not claim the WebGPU canvas');
    return {};
  },
};
const overlayRuntime = new NSBrowserRuntime(sceneCanvas);
overlayRuntime.context = sceneCanvas.getContext('webgpu');
assert.equal(overlayRuntime.initializeCanvasUI(), true);
const overlay = overlayRuntime.uiCanvas;
assert.notEqual(overlay, sceneCanvas, 'the overlay is a canvas of its own');
assert.equal(overlay.tag, 'canvas');
assert(created.includes(overlay), 'the overlay is added to the page');
assert.equal(overlay.style.pointerEvents, 'none', 'pointer events still reach the canvas underneath');
assert.equal(overlay.style.left, '12px', 'the overlay tracks the application canvas box');
assert.equal(overlay.style.width, '320px');
assert.equal(overlay.width, 320, 'one overlay point is one application-canvas point');
assert.equal(overlay.height, 200);

// Coverage uploads are synchronous and a repeated tint reuses the canvas.
let uploadedMask;
globalThis.ImageData = class {
  constructor(data, width, height) { Object.assign(this, { data, width, height }); }
};
context.putImageData = image => { uploadedMask = image; };
images.length = 0;
assert.equal(instance.exports.invalid_mask(), 0);
const atlasId = instance.exports.icon_frame();
assert(atlasId >= 3);
assert.equal(uploadedMask.width, 384);
assert(uploadedMask.data.some((v, i) => i % 4 === 3 && v > 0 && v < 255));
const tintCanvas = runtime.uiAtlases.get(atlasId).tints.get(0x123456);
assert(tintCanvas);
assert.equal(images.filter(draw => draw.args[0] === tintCanvas).length, 2);
assert.deepEqual(images.at(-2).args.slice(1), [0, 48, 48, 48, 20, 30, 18, 18]);
runtime.ui('ui_atlas_destroy', [0, atlasId]);
assert(!runtime.uiAtlases.has(atlasId));

// WebGPU UI keeps the same ui imports and records all flat geometry in one pass.
globalThis.GPUTextureUsage = { TEXTURE_BINDING: 1, COPY_DST: 2, RENDER_ATTACHMENT: 4 };
globalThis.GPUBufferUsage = { UNIFORM: 1, STORAGE: 2, COPY_DST: 4 };
const gpuPasses = [];
const gpuContext = { configure() {}, getCurrentTexture() { return { createView() { return {}; } }; } };
const createElement = document.createElement;
document.createElement = tag => {
  const element = createElement(tag);
  if (tag === 'canvas') element.getContext = kind => {
    assert.equal(kind, 'webgpu', 'built-in WebGPU UI does not create a Canvas 2D context');
    return gpuContext;
  };
  return element;
};
const gpuRuntime = new NSBrowserRuntime(sceneCanvas);
gpuRuntime.context = gpuContext;
gpuRuntime.format = 'rgba8unorm';
gpuRuntime.device = {
  createShaderModule() { return {}; },
  createRenderPipeline() { return { getBindGroupLayout() { return {}; } }; },
  createSampler() { return {}; },
  createTexture() { return gpuContext.getCurrentTexture(); },
  createBindGroup() { return {}; },
  createBuffer({ size }) { return { size }; },
  queue: { writeTexture() {}, writeBuffer() {}, copyExternalImageToTexture() {} },
  createCommandEncoder() {
    return { beginRenderPass(descriptor) {
      const draws = [];
      gpuPasses.push({ descriptor, draws });
      return { setPipeline() {}, setBindGroup() {}, draw(...args) { draws.push(args); }, end() {} };
    } };
  },
};
const gpuInstance = new WebAssembly.Instance(module, gpuRuntime.importsFor(module));
gpuRuntime.instance = gpuInstance;
gpuRuntime.memory = gpuInstance.exports.memory;
const children = created.length;
gpuRuntime.usesGPU = false;
await gpuRuntime.initializeWebGPUUI({});
assert.equal(gpuRuntime.uiCanvas, sceneCanvas, 'UI alone reuses the configured WebGPU surface');
assert.equal(created.length, children, 'no overlay or safe area probe for UI-only rendering');
const mixed = new NSBrowserRuntime(sceneCanvas);
mixed.device = gpuRuntime.device;
mixed.format = gpuRuntime.format;
mixed.context = gpuContext;
mixed.usesGPU = true;
await mixed.initializeWebGPUUI({});
assert.notEqual(mixed.uiCanvas, sceneCanvas);
assert.equal(created.at(-1), mixed.uiCanvas, 'a GPU scene keeps its independent UI overlay');
const gpuUI = gpuRuntime.ui('ui_renderer_create', [0]);
gpuRuntime.ui('ui_fill_rect', [gpuUI, 2, 3, 20, 18, 0xff626262]);
gpuRuntime.ui('ui_fill_round_rect', [gpuUI, 5, 8, 28, 22, 4, 0xff334455, 1]);
gpuRuntime.ui('ui_fill_triangle', [gpuUI, 1, 1, 10, 10, 12, 0, 0xffffffff]);
gpuRuntime.ui('ui_flush_overlay', [gpuUI, 0]);
assert.equal(gpuPasses.length, 1);
assert.equal(gpuPasses[0].descriptor.colorAttachments[0].clearValue.a, 0);
assert.deepEqual(gpuPasses[0].draws, [[6, 3, 0, 0]], 'solid UI commands are batched together');

gpuInstance.exports.__ns_init();
const gpuAtlas = gpuInstance.exports.icon_frame();
assert(gpuRuntime.uiAtlases.get(gpuAtlas).image.rgba.length > 0);
assert.deepEqual(gpuPasses.at(-1).draws, [[6, 2, 0, 0]], 'icons share one WebGPU texture and draw');
assert.equal(gpuInstance.exports.pie_frame(), 1, 'rightward flick selects the second swatch');
assert(gpuPasses.at(-1).draws.length > 0, 'the custom pie submits a draw');

// Real .nsfont loading: both FONT_MAIN and FONT_MONO come from one fetch and one MSDF-RC decode.
const nsfontBytes = new Uint8Array(await (await fetch('/latin_mono.nsfont')).arrayBuffer());
const prevFetch = globalThis.fetch;
const prevWriteTexture = gpuRuntime.device.queue.writeTexture;
let fetchCount = 0;
let uploadBytes = 0;
let uploadedNonZero = 0;
globalThis.fetch = async url => {
  fetchCount++;
  assert.equal(url, 'latin_mono.nsfont');
  return { ok: true, async arrayBuffer() { return nsfontBytes.buffer.slice(nsfontBytes.byteOffset, nsfontBytes.byteOffset + nsfontBytes.byteLength); } };
};
gpuRuntime.device.queue.writeTexture = (dest, data, layout, size) => {
  if (layout?.bytesPerRow === 512 * 4 && size?.[0] === 512 && size?.[1] === 512) {
    uploadBytes = data.length;
    for (let i = 0; i < data.length; i++) if (data[i] !== 0) uploadedNonZero++;
  }
};
try {
  await gpuRuntime.uiGPU.loadFonts({
    0: ['latin_mono.nsfont', 'FONT_MAIN'],
    1: ['latin_mono.nsfont', 'FONT_MONO'],
  });
} finally {
  globalThis.fetch = prevFetch;
  gpuRuntime.device.queue.writeTexture = prevWriteTexture;
}
assert.equal(fetchCount, 1, '.nsfont is fetched once for multiple faces');
assert.equal(uploadBytes, 512 * 512 * 4, '.nsfont MSDF-RC image decodes to full 512x512 RGBA8');
assert(uploadedNonZero > 100000, '.nsfont MSDF-RC decoded pixels are non-empty');
assert(gpuRuntime.uiGPU.fonts.get(0).glyphs.size > 50);
assert(gpuRuntime.uiGPU.fonts.get(1).glyphs.size > 50);
assert(gpuRuntime.uiGPU.fonts.get(0).glyphs.has(65));
assert(gpuRuntime.uiGPU.fonts.get(1).glyphs.has(48));
const mainFont = gpuRuntime.uiGPU.fonts.get(0);
for (const c of '·–—、。，') {
  const [, glyph] = gpuRuntime.uiGPU.glyph(mainFont, c);
  assert(glyph && glyph !== mainFont.glyphs.get(63), 'missing punctuation ' + c);
}
