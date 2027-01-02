import assert from '/assert.js';
import { boot, computeWorkgroupSize, NSBrowserRuntime } from '/runtime.js';

const stages = ['vs_p', 'fs_low', 'fs_high', 'fs_err', 'fs_array', 'cs_p', 'cs_boot', 'cs_oversized'];
const wgsl = Object.fromEntries(await Promise.all(stages.map(async entry =>
  [entry, await (await fetch('/' + entry + '.txt')).text()]
)));

globalThis.GPUBufferUsage = { COPY_SRC: 1, COPY_DST: 2, STORAGE: 4, VERTEX: 8, INDEX: 16, INDIRECT: 32, UNIFORM: 64 };
globalThis.GPUTextureUsage = { COPY_DST: 1, COPY_SRC: 2, TEXTURE_BINDING: 4, STORAGE_BINDING: 8, RENDER_ATTACHMENT: 16 };

let configured = null;
let configureCount = 0;
const canvasEvents = new Map();
const windowEvents = new Map();
const capturedPointers = new Set();
const canvas = {
  clientWidth: 320,
  clientHeight: 180,
  width: 0,
  height: 0,
  style: {},
  setAttribute() {},
  addEventListener(name, handler) { canvasEvents.set(name, handler); },
  setPointerCapture(pointer) { capturedPointers.add(pointer); },
  hasPointerCapture(pointer) { return capturedPointers.has(pointer); },
  releasePointerCapture(pointer) { capturedPointers.delete(pointer); },
  getBoundingClientRect() { return { left: 0, top: 0 }; },
  focus() {},
  getContext(kind) {
    assert.equal(kind, 'webgpu');
    return { configure(value) { configured = value; configureCount += 1; }, getCurrentTexture() { return { createView() { return {}; } }; } };
  },
};

const writes = [];
const renderPasses = [];
let computeDispatch = null;
let computePassLabel = null;
const device = {
  lost: new Promise(() => {}),
  limits: { maxStorageBuffersPerShaderStage: 8, maxBindingsPerBindGroup: 1000 },
  queue: { writeBuffer(...args) { writes.push(args); }, submit() {} },
  createBuffer(desc) { return { desc, size: desc.size, destroy() {} }; },
  createTexture(desc) { return { desc, createView(viewDesc) { return { textureDesc: desc, viewDesc }; }, destroy() {} }; },
  createSampler(desc) { return { desc }; },
  createShaderModule(desc) { return { desc }; },
  createRenderPipeline(desc) { return { desc }; },
  createComputePipeline(desc) { return { desc, getBindGroupLayout() { return {}; } }; },
  createCommandEncoder() { return {
    beginRenderPass(desc) { renderPasses.push(desc); return { end() {}, draw() {}, setPipeline() {}, setVertexBuffer() {}, setIndexBuffer() {} }; },
    beginComputePass(desc) { computePassLabel = desc?.label ?? null; return { end() {}, setPipeline() {}, setBindGroup() {}, dispatchWorkgroups(...args) { computeDispatch = args; } }; },
    finish() { return {}; },
  }; },
};
let browserGamepads = [];
Object.defineProperty(globalThis, 'navigator', { configurable: true, value: {
  gpu: { async requestAdapter() { return { async requestDevice() { return device; } }; }, getPreferredCanvasFormat() { return 'bgra8unorm'; } },
  getGamepads() { return browserGamepads; },
} });
Object.defineProperty(globalThis, 'window', { configurable: true, value: {
  devicePixelRatio: 2,
  addEventListener(name, handler) { windowEvents.set(name, handler); },
} });
const safeAreaPadding = { getPropertyValue(key) { return this[key.slice('--ns-safe-'.length)] || '0px'; } };
Object.defineProperty(globalThis, 'document', { configurable: true, value: {
  title: 'Manifest project',
  body: { appendChild() {} },
  createElement() { return { style: { cssText: '' } }; },
} });
Object.defineProperty(globalThis, 'getComputedStyle', { configurable: true, value: () => safeAreaPadding });

const runtime = new NSBrowserRuntime(canvas);
assert.equal(runtime.viewImport('view_hands_start', []), -2);
assert.equal(runtime.viewImport('view_hands_snapshot', []), -2);
runtime.viewImport('view_hands_stop', []);
for (const hand of [-1, 0, 1, 2]) {
  assert.equal(runtime.viewImport('view_hand_tracked', [hand]), 0);
  assert.equal(runtime.viewImport('view_hand_joint_tracked', [hand, 0]), 0);
  assert.equal(runtime.viewImport('view_hand_joint_position', [hand, 0, 0]), 0);
}
assert.equal(runtime.viewImport('view_ar_start', []), -2);
assert.equal(runtime.viewImport('view_ar_snapshot', [390, 844]), -2);
runtime.viewImport('view_ar_stop', []);
assert.equal(runtime.viewImport('view_ar_value', [0]), 0);
assert.equal(runtime.viewImport('view_ar_camera_texture', [1, 2]), 0);
let contextMenuPrevented = false;
canvasEvents.get('contextmenu')({ preventDefault() { contextMenuPrevented = true; } });
assert.equal(contextMenuPrevented, true);
runtime.memory = new WebAssembly.Memory({ initial: 1 });
let heap = 1024;
runtime.instance = { exports: { __ns_alloc(size) { const p = heap; heap += Number(size); return p; } } };
assert.equal(await runtime.initializeGPU(), true);
assert.deepEqual([canvas.width, canvas.height], [640, 360]);
assert.equal(configured.format, 'bgra8unorm');
assert.equal(configureCount, 1);
runtime.resizeCanvas();
assert.equal(configureCount, 1);
canvas.clientWidth = 321;
runtime.resizeCanvas();
assert.equal(configureCount, 2);
canvas.clientWidth = 320;
runtime.resizeCanvas();
assert.equal(configureCount, 3);

// Display changes must switch the real screen target without affecting XR,
// explicit RGBA8 textures or applications that don't opt in.
{
  const display = { matches: true };
  const previous = globalThis.matchMedia;
  globalThis.matchMedia = query => {
    assert.equal(query, '(dynamic-range: high)');
    return display;
  };
  const modes = [];
  const hdr = new NSBrowserRuntime({ ...canvas, addEventListener() {} });
  hdr.device = device;
  hdr.format = 'bgra8unorm';
  let config, calls = 0;
  hdr.context = {
    configure(next) { config = next; calls++; },
    getConfiguration() { return config; },
    getCurrentTexture() {
      return { format: config.format, width: 640, height: 360, createView() { return {}; } };
    },
  };
  hdr.resizeCanvas();
  assert.equal(config.format, 'bgra8unorm');
  hdr.instance = { exports: { set_hdr_output: v => modes.push(v) } };
  hdr.resizeCanvas();
  assert.equal(config.format, 'rgba16float');
  assert.equal(config.toneMapping.mode, 'extended');
  assert.equal(hdr.formatFor(23), 'rgba8unorm');
  hdr.gpu('gpu_screen_pass_begin', [0, 0, 0, 0, 1]);
  assert.deepEqual(hdr.activeColorFormats, ['rgba16float']);
  hdr.gpu('gpu_pass_end', []);
  renderPasses.pop();
  hdr.resizeCanvas();
  assert.equal(calls, 2);
  display.matches = false;
  hdr.resizeCanvas();
  assert.equal(config.format, 'bgra8unorm');
  assert.deepEqual(modes, [1, 0]);
  display.matches = true;
  hdr.context.getConfiguration = () => ({ format: 'rgba16float' });
  hdr.resizeCanvas();
  assert.equal(config.format, 'bgra8unorm');
  const before = calls;
  hdr.resizeCanvas();
  assert.equal(calls, before);
  hdr.context.configure = next => {
    if (next.toneMapping) throw new TypeError('Unsupported HDR');
    config = next;
  };
  hdr.canvas.clientWidth++;
  hdr.resizeCanvas();
  assert.equal(config.format, 'bgra8unorm');
  assert.equal(hdr.hdrActive, false);
  if (previous === undefined) delete globalThis.matchMedia;
  else globalThis.matchMedia = previous;
}

const stringPointer = runtime.writeString('hello wasm');
assert.equal(runtime.readString(stringPointer), 'hello wasm');
const mobileKey = runtime.writeString('NS_MOBILE');
assert.equal(runtime.readString(runtime.os('os_env', [mobileKey])), '');
runtime.env = { NS_MOBILE: '1' };
assert.equal(runtime.readString(runtime.os('os_env', [mobileKey])), '1');
assert.equal(runtime.readString(runtime.os('os_env', [runtime.writeString('HOME')])), '/home/web');
assert.equal(runtime.readString(runtime.os('os_env', [runtime.writeString('toString')])), '');

assert.equal(runtime.readString(runtime.std('substr', [stringPointer, 6, 4])), 'wasm');
assert.equal(runtime.readString(runtime.std('unescape', [runtime.writeString('a\\00')])), 'a\x000');
const titlePointer = runtime.writeString('Canvas view');
const canvasView = runtime.invoke('view', 'view_create', [titlePointer, 960, 540]);
assert.equal(canvas.style.touchAction, 'none');
assert.equal(document.title, 'Manifest project');
assert.equal(runtime.view().getInt32(canvasView + 4, true), 320);
assert.equal(runtime.view().getInt32(canvasView + 12, true), 640);
assert.equal(runtime.view().getFloat64(canvasView + 88, true), 2);
assert.equal(runtime.gpu('gpu_request_device', [canvasView]), 1);
assert.equal(runtime.gpu('gpu_request_device', [canvasView + 4]), 0);
assert.equal(runtime.view().getUint32(canvasView + 144, true), 1);
canvasEvents.get('pointerdown')({ clientX: 10, clientY: 16, pointerType: 'mouse', pointerId: 7, button: 0 });
assert.equal(capturedPointers.has(7), true);
assert.equal(runtime.view().getInt32(canvasView + 52, true), 1);
canvasEvents.get('pointermove')({ clientX: 12, clientY: 18, pointerType: 'mouse', pointerId: 1, timeStamp: 10 });
assert.equal(runtime.view().getFloat64(canvasView + 20, true), 12);
assert.equal(runtime.viewImport('view_input_count', [canvasView]), 3);
canvasEvents.get('pointerup')({ clientX: 12, clientY: 18, pointerType: 'mouse', pointerId: 7, button: 0 });
assert.equal(capturedPointers.has(7), false);
assert.equal(runtime.view().getInt32(canvasView + 52, true), 0);
windowEvents.get('keydown')({ key: 'A' });
assert.equal(runtime.viewImport('view_is_key_pressed', [canvasView, 65]), 1);
assert.equal(runtime.viewImport('view_take_key_press', [canvasView, 65]), 0);
windowEvents.get('keydown')({ key: 'A', repeat: true });
assert.equal(runtime.viewImport('view_take_key_press', [canvasView, 65]), -1);
assert.equal(runtime.viewImport('view_is_key_pressed', [canvasView, 65]), 1);
browserGamepads = [{ mapping: 'standard', axes: [-0.25, -0.75, 0.5, 0.125],
  buttons: Array.from({ length: 17 }, (_, button) => ({ value: button === 0 ? 1 : 0, pressed: button === 0 })) }];
assert.equal(runtime.viewImport('view_gamepad_count', [canvasView]), 1);
assert.equal(runtime.viewImport('view_gamepad_connected', [canvasView, 0]), 1);
assert.equal(runtime.viewImport('view_gamepad_axis', [canvasView, 0, 1]), -0.75);
assert.equal(runtime.viewImport('view_gamepad_button', [canvasView, 0, 0]), 1);
assert.equal(runtime.viewImport('view_gamepad_button_pressed', [canvasView, 0, 0]), 1);
assert.equal(runtime.viewImport('view_take_gamepad_button_press', [canvasView, 0, 0]), 1);
assert.equal(runtime.viewImport('view_take_gamepad_button_press', [canvasView, 0, 0]), 0);
runtime.viewImport('view_input_reset', [canvasView]);
assert.equal(runtime.viewImport('view_take_gamepad_button_press', [canvasView, 0, 0]), 0);
browserGamepads[0].buttons[0] = { value: 0, pressed: false };
assert.equal(runtime.viewImport('view_gamepad_button_pressed', [canvasView, 0, 0]), 0);
browserGamepads[0].buttons[0] = { value: 1, pressed: true };
assert.equal(runtime.viewImport('view_take_gamepad_button_press', [canvasView, 0, 0]), 1);
assert.equal(runtime.viewImport('view_input_count', [canvasView]), 0);
canvasEvents.get('pointerdown')({ clientX: 20, clientY: 30, pointerType: 'touch', pointerId: 11, pressure: 0.5, timeStamp: 20 });
canvasEvents.get('pointerdown')({ clientX: 200, clientY: 130, pointerType: 'touch', pointerId: 22, pressure: 0.6, timeStamp: 21 });
assert.deepEqual([...capturedPointers], [11, 22]);
assert.equal(runtime.viewImport('view_input_count', [canvasView]), 2);
const firstTouch = runtime.viewImport('view_input_at', [canvasView, 0]);
const secondTouch = runtime.viewImport('view_input_at', [canvasView, 1]);
assert.deepEqual([
  runtime.view().getInt32(firstTouch, true), runtime.view().getInt32(firstTouch + 4, true), runtime.view().getInt32(firstTouch + 8, true),
], [1, 1, 11]);
assert.deepEqual([
  runtime.view().getInt32(secondTouch, true), runtime.view().getInt32(secondTouch + 4, true), runtime.view().getInt32(secondTouch + 8, true),
], [1, 1, 22]);
assert.equal(runtime.view().getInt32(canvasView + 52, true), 1);
canvasEvents.get('pointermove')({ clientX: 25, clientY: 34, pointerType: 'touch', pointerId: 11, pressure: 0.5, timeStamp: 22 });
canvasEvents.get('pointermove')({ clientX: 207, clientY: 139, pointerType: 'touch', pointerId: 22, pressure: 0.6, timeStamp: 23 });
const firstMove = runtime.viewImport('view_input_at', [canvasView, 2]);
const secondMove = runtime.viewImport('view_input_at', [canvasView, 3]);
assert.deepEqual([
  runtime.view().getFloat64(firstMove + 32, true), runtime.view().getFloat64(firstMove + 40, true),
], [5, 4]);
assert.deepEqual([
  runtime.view().getFloat64(secondMove + 32, true), runtime.view().getFloat64(secondMove + 40, true),
], [7, 9]);
// Those two fingers also spread apart, which every other backend reports as a
// pinch: the span between them grew from hypot(180, 100) to hypot(182, 105),
// and the gesture zoom factor is that ratio however many moves it took.
const pinchGesture = runtime.viewImport('view_gesture', [canvasView]);
assert(Math.abs(runtime.view().getFloat64(pinchGesture + 16, true) -
  Math.hypot(182, 105) / Math.hypot(180, 100)) < 1e-9);
canvasEvents.get('pointerup')({ clientX: 207, clientY: 139, pointerType: 'touch', pointerId: 22, timeStamp: 24 });
assert.equal(capturedPointers.has(22), false);
assert.equal(runtime.view().getInt32(canvasView + 52, true), 1);
assert.equal(runtime.view().getInt32(canvasView + 60, true), 1);
assert.equal(runtime.view().getInt32(runtime.viewImport('view_input_at', [canvasView, 4]) + 4, true), 3);
runtime.viewImport('view_input_reset', [canvasView]);
assert.equal(runtime.view().getInt32(canvasView + 52, true), 1);
assert.equal(runtime.view().getInt32(canvasView + 60, true), 0);
canvasEvents.get('pointercancel')({ clientX: 25, clientY: 34, pointerType: 'touch', pointerId: 11, timeStamp: 25 });
assert.equal(capturedPointers.size, 0);
assert.equal(runtime.view().getInt32(canvasView + 52, true), 0);
assert.equal(runtime.view().getInt32(canvasView + 60, true), 1);
assert.equal(runtime.view().getInt32(runtime.viewImport('view_input_at', [canvasView, 0]) + 4, true), 4);
runtime.viewImport('view_input_reset', [canvasView]);
// WebKit touch contacts stay available even when it cancels the Pointer Events stream.
globalThis.GestureEvent = class {};
navigator.maxTouchPoints = 2;
const webkitEvents = new Map();
const webkitView = new NSBrowserRuntime({ ...canvas, addEventListener(name, handler) { webkitEvents.set(name, handler); } });
webkitView.memory = runtime.memory;
webkitView.instance = runtime.instance;
const webkitPointer = webkitView.viewImport("view_create", [titlePointer, 320, 180]);
webkitView.viewImport("view_run", [webkitPointer]);
function sendWebkitTouches(name, changedTouches) {
  let prevented = false;
  webkitEvents.get(name)({ changedTouches, preventDefault() { prevented = true; } });
  assert(prevented);
}
const leftContact = { identifier: -12, clientX: 100, clientY: 100 };
const rightContact = { identifier: 50, clientX: 150, clientY: 100 };
sendWebkitTouches("touchstart", [leftContact, rightContact]);
webkitEvents.get("pointercancel")({ pointerType: "touch", pointerId: 1 });
const movedRight = { ...rightContact, clientX: 200 };
sendWebkitTouches("touchmove", [movedRight]);
const webkitGesture = webkitView.viewImport("view_gesture", [webkitPointer]);
assert.equal(webkitView.view().getFloat64(webkitGesture + 16, true), 2);
sendWebkitTouches("touchend", [leftContact]);
sendWebkitTouches("touchmove", [{ ...movedRight, clientX: 211 }]);
const survivorMove = webkitView.viewImport("view_input_at", [webkitPointer, 4]);
assert.equal(webkitView.view().getInt32(survivorMove + 4, true), 2);
assert.equal(webkitView.view().getInt32(survivorMove + 8, true), 2);
assert.equal(webkitView.view().getFloat64(survivorMove + 32, true), 11);
sendWebkitTouches("touchcancel", [movedRight]);
assert.equal(webkitView.view().getInt32(webkitPointer + 52, true), 0);
webkitView.viewImport("view_input_reset", [webkitPointer]);

const nativeGesture = { clientX: 112, clientY: 91, preventDefault() {} };
webkitEvents.get("gesturestart")({ ...nativeGesture, scale: 1 });
webkitEvents.get("wheel")({ ...nativeGesture, ctrlKey: true, deltaY: -40 });
webkitEvents.get("gesturechange")({ ...nativeGesture, scale: 1.5 });
webkitEvents.get("gesturechange")({ ...nativeGesture, scale: 2 });
webkitEvents.get("gestureend")(nativeGesture);
assert.equal(webkitView.view().getFloat64(webkitGesture + 16, true), 2);
assert.equal(webkitView.view().getFloat64(webkitPointer + 20, true), 112);
delete globalThis.GestureEvent;
delete navigator.maxTouchPoints;

// A browser reports how far the content should move and a native backend how
// far the wheel turned, so the sign is flipped on the way in. The line and page
// delta modes become pixels, the unit the pixel mode already uses.
canvasEvents.get('wheel')({ deltaX: 4, deltaY: 100, deltaMode: 0, preventDefault() {} });
assert.deepEqual([
  runtime.view().getFloat64(canvasView + 36, true), runtime.view().getFloat64(canvasView + 44, true),
], [-4, -100]);
canvasEvents.get('wheel')({ deltaX: 0, deltaY: -2, deltaMode: 1, preventDefault() {} });
assert.equal(runtime.view().getFloat64(canvasView + 44, true), -100 + 32);
canvasEvents.get('wheel')({ deltaX: 0, deltaY: -1, deltaMode: 2, preventDefault() {} });
assert.equal(runtime.view().getFloat64(canvasView + 44, true), -100 + 32 + 180);
runtime.viewImport('view_input_reset', [canvasView]);
// A trackpad pinch reaches a page as a ctrl-held wheel and as nothing else, so
// it becomes a gesture zoom rather than a scroll the application reads as a
// wheel. A hundred pixels of it doubles the factor.
canvasEvents.get('wheel')({ deltaX: 0, deltaY: -100, deltaMode: 0, ctrlKey: true, preventDefault() {} });
assert.equal(runtime.view().getFloat64(canvasView + 44, true), 0);
assert.equal(runtime.view().getFloat64(runtime.viewImport('view_gesture', [canvasView]) + 16, true), 2);
runtime.viewImport('view_input_reset', [canvasView]);
assert.equal(runtime.view().getFloat64(runtime.viewImport('view_gesture', [canvasView]) + 16, true), 1);
assert.equal(runtime.gpu('gpu_caps', []), 6);
assert.equal(runtime.gpu('gpu_fx_supported', [1]), 0);
assert.equal(runtime.gpu('gpu_fx_create', [1, 1, 0, 0, 2]), 0);
assert.equal(runtime.gpu('gpu_fx_encode', [1, 1, 0, 0, 0, 2, 0]), 0);
assert.equal(runtime.gpu('gpu_fx_destroy', [1]), undefined);
assert.equal(runtime.gpu('gpu_storage_slot_count', []), 8);
assert.equal(runtime.gpu('gpu_malloc', [32n, 0, runtime.writeString('')]), 0n);
const buffer = runtime.gpu('gpu_malloc', [32n, 0, runtime.writeString('wasm test storage')]);
assert(buffer > 0n);
assert.equal(runtime.get(runtime.addressParts(buffer).id, 'buffer').desc.label, 'wasm test storage');
{
  const commands = runtime.gpu('gpu_malloc', [48n, 2, runtime.writeString('framed indexed draws')]);
  const id = runtime.addressParts(commands).id;
  const calls = [];
  const previous = runtime.pass;
  runtime.framedBuffers.get(id).lastSection = 2;
  runtime.pass = {
    setIndexBuffer(indices, format, offset) { calls.push([format, offset]); },
    drawIndexedIndirect(args, offset) {
      assert.equal(args, runtime.get(id, 'buffer'));
      calls.push(offset);
    },
  };
  runtime.gpu('gpu_draw_indexed_indirect', [buffer + 4n, 2, commands + 4n, 2, 24]);
  runtime.gpu('gpu_draw_indexed_indirect', [buffer + 4n, 2, commands + 8n, 2, 0]);
  runtime.gpu('gpu_draw_indexed_indirect', [buffer + 4n, 2, commands + 8n, 2, 16]);
  runtime.gpu('gpu_draw_indexed_indirect', [buffer + 4n, 2, commands + 12n, 2, 20]);
  runtime.gpu('gpu_draw_indexed_indirect', [buffer + 1n, 2, commands, 1, 0]);
  assert.deepEqual(calls, [['uint32', 4], 516, 540, 520, 540]);
  runtime.pass = previous;
  runtime.gpu('gpu_free', [commands]);
}
assert.equal(runtime.gpu('gpu_texture_create', [8, 4, 1, 23, 0, 1, 0, runtime.writeString('')]), 0);
const texture = runtime.gpu('gpu_texture_new_2d', [8, 4, 23, 0, runtime.writeString('wasm test texture')]);
assert.equal(runtime.gpu('gpu_texture_valid', [texture]), 1);
assert.equal(runtime.texture(runtime.view().getUint32(texture, true)).texture.desc.label, 'wasm test texture');
assert.equal(runtime.gpu('gpu_texture_bytes', [texture]), 128n);
// Shadow targets keep their actual single-channel precision in the browser.
for (const [format, expected] of [[10, 'r16float'], [17, 'r32float'], [72, 'depth16unorm']]) {
  const handle = runtime.gpu('gpu_texture_create', [8, 4, 1, format, 5, 1, 0, runtime.writeString('wasm test shadow target')]);
  assert.equal(runtime.texture(handle).format, expected);
  if (format === 10) assert.equal(runtime.texture(handle).texture.desc.usage & GPUTextureUsage.STORAGE_BINDING, 0);
}
assert.equal(runtime.gpu('gpu_pixel_format_size', [72]), 2);

const allocation = runtime.gpu('gpu_memory_alloc', [64n, 0, runtime.writeString('wasm test allocation')]);
assert.equal(runtime.gpu('gpu_memory_valid', [allocation]), 1);
const allocationBase = runtime.view().getBigUint64(allocation, true);
assert.equal(runtime.get(runtime.addressParts(allocationBase).id, 'buffer').desc.label, 'wasm test allocation');
const allocationAddress = runtime.gpu('gpu_memory_at', [allocation, 16n]);
assert.equal(allocationAddress & 0xffffffffn, 16n);
const frameAddress = runtime.gpu('gpu_frame_alloc', [32n, 256]);
assert.equal(frameAddress & 255n, 0n);
assert.equal(runtime.get(runtime.addressParts(frameAddress).id, 'buffer').desc.label, 'ns frame ring 0');
runtime.gpu('gpu_commit', []);
const secondFrameAddress = runtime.gpu('gpu_frame_alloc', [32n, 256]);
assert.equal(runtime.get(runtime.addressParts(secondFrameAddress).id, 'buffer').desc.label, 'ns frame ring 1');
runtime.gpu('gpu_commit', []);
const thirdFrameAddress = runtime.gpu('gpu_frame_alloc', [32n, 256]);
assert.equal(runtime.get(runtime.addressParts(thirdFrameAddress).id, 'buffer').desc.label, 'ns frame ring 2');

const leb = value => {
  const result = [];
  do { let byte = value & 0x7f; value >>>= 7; if (value) byte |= 0x80; result.push(byte); } while (value);
  return result;
};
const bytes = value => [...leb(value.length), ...new TextEncoder().encode(value)];
const shaderPayload = [1, 1, ...leb(7), 1, ...bytes('vs_p'), ...bytes(wgsl.vs_p), ...leb(16), 1, ...leb(0), ...leb(12)];
const sectionName = bytes('ns.shaders');
const customContent = [...sectionName, ...shaderPayload];
const shaderModule = new WebAssembly.Module(Uint8Array.from([
  0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
  0x00, ...leb(customContent.length), ...customContent,
]));
runtime.loadShaders(shaderModule);
assert.deepEqual(runtime.shaders.get(7), {
  id: 7, stage: 1, name: 'vs_p', wgsl: wgsl.vs_p, stride: 16,
  attributes: [{ offset: 0, size: 12 }],
});
assert.equal(runtime.readString(runtime.shader('shader_transpile_stage', [7, 0, 0])), wgsl.vs_p);
assert.equal(runtime.readString(runtime.shader('shader_entry', [7, 0])), 'vs_p');
assert.equal(runtime.shader('shader_vertex_stride', [7]), 16);
assert.equal(runtime.shader('shader_vertex_attr_count', [7]), 1);
assert.equal(runtime.shader('shader_vertex_attr_size', [7, 0]), 12);
const vertexSource = runtime.writeString(wgsl.vs_p);
const fragmentSource = runtime.writeString(wgsl.fs_high);
assert(runtime.gpu('gpu_shader_graphics_create', [vertexSource, fragmentSource, runtime.writeString('vs_p'), runtime.writeString('fs_high')]) > 0);

const reverseShader = runtime.gpu('gpu_shader_graphics_create', [vertexSource, fragmentSource, runtime.writeString('vs_p'), runtime.writeString('fs_high')]);
const reverseState = runtime.gpu('gpu_state_create', [4, 0, 0, 5, true, 0, 15]);
runtime.activeDepthFormat = 'depth16unorm';
assert.equal(runtime.graphicsPipeline(reverseShader, reverseState).desc.depthStencil.depthCompare, 'greater');
// Depth-only pass keeps targets empty instead of forcing the swapchain format.
runtime.activeColorFormats = [];
assert.deepEqual(runtime.graphicsPipeline(reverseShader, reverseState).desc.fragment.targets, []);
// Alpha blend preset attaches a WebGPU blend configuration on color targets.
runtime.activeColorFormats = ['rgba8unorm'];
const alphaState = runtime.gpu('gpu_state_create', [4, 0, 0, 5, false, 1, 15]);
assert.equal(runtime.graphicsPipeline(reverseShader, alphaState).desc.fragment.targets[0].blend.color.srcFactor, 'src-alpha');
runtime.activeColorFormats = null;
runtime.activeDepthFormat = null;

// Transient single-sample targets keep RENDER_ATTACHMENT usage only and discard on store.
const transientColor = runtime.gpu('gpu_texture_create', [16, 8, 1, 23, 4, 1, 0, runtime.writeString('transient color')]);
const transientDepth = runtime.gpu('gpu_texture_create', [16, 8, 1, 43, 4, 1, 0, runtime.writeString('transient depth')]);
assert.equal(runtime.texture(transientColor).texture.desc.usage, GPUTextureUsage.RENDER_ATTACHMENT);
assert.equal(runtime.texture(transientDepth).texture.desc.usage, GPUTextureUsage.RENDER_ATTACHMENT);
runtime.gpu('gpu_pass_begin', [runtime.writeString('transient pass'), transientColor, 0, 0, 0, transientDepth, 0, 0, 0, 0, 1, 0]);
const transientPassDesc = renderPasses[renderPasses.length - 1];
assert.equal(transientPassDesc.colorAttachments[0].storeOp, 'discard');
assert.equal(transientPassDesc.depthStencilAttachment.depthStoreOp, 'discard');
runtime.gpu('gpu_pass_end', []);

// WebGPU UI can sample a render target directly. Only a successful adoption
// transfers ownership to the renderer.
const cardTarget = runtime.gpu('gpu_texture_create', [96, 80, 1, 23, 5, 1, 0, runtime.writeString('card atlas')]);
const cardRenderer = runtime.ui('ui_renderer_create', [canvasView]);
assert.equal(runtime.ui('ui_atlas_adopt', [cardRenderer, cardTarget, 96, 80]), 0);
runtime.uiGPU = {};
assert.equal(runtime.ui('ui_atlas_adopt', [cardRenderer, transientColor, 16, 8]), 0);
assert.equal(runtime.ui('ui_atlas_adopt', [cardRenderer, cardTarget, 48, 80]), 0);
const cards = runtime.ui('ui_atlas_adopt', [cardRenderer, cardTarget, 96, 80]);
assert(cards > 0);
assert.equal(runtime.ui('ui_atlas_adopt', [cardRenderer, cardTarget, 96, 80]), 0);
assert.equal(runtime.ui('ui_atlas_width', [cardRenderer, cards]), 96);
assert.equal(runtime.ui('ui_atlas_height', [cardRenderer, cards]), 80);
assert.equal(runtime.uiAtlases.get(cards).gpu.texture, runtime.texture(cardTarget).texture);
runtime.ui('ui_renderer_destroy', [cardRenderer]);
assert(!runtime.uiAtlases.has(cards) && !runtime.texture(cardTarget));
delete runtime.uiGPU;

// 4x MSAA transient targets resolve in-tile into single-sample color and discard samples.
assert.equal(runtime.gpu('gpu_texture_create_msaa', [16, 8, 23, 2, runtime.writeString('invalid 2x')]), 0);
assert.equal(runtime.gpu('gpu_texture_create_msaa', [16, 8, 23, 8, runtime.writeString('invalid 8x')]), 0);
assert.equal(runtime.gpu('gpu_texture_create_msaa', [16, 8, 23, 4, runtime.writeString('')]), 0);
const msaaColor = runtime.gpu('gpu_texture_create_msaa', [16, 8, 23, 4, runtime.writeString('msaa color')]);
const msaaDepth = runtime.gpu('gpu_texture_create_msaa', [16, 8, 43, 4, runtime.writeString('msaa depth')]);
const resolveColor = runtime.gpu('gpu_texture_create', [16, 8, 1, 23, 5, 1, 0, runtime.writeString('resolve color')]);
assert.equal(runtime.texture(msaaColor).texture.desc.sampleCount, 4);
assert.equal(runtime.texture(msaaColor).texture.desc.usage, GPUTextureUsage.RENDER_ATTACHMENT);
assert.equal(runtime.texture(msaaDepth).texture.desc.sampleCount, 4);
assert.equal(runtime.texture(msaaDepth).texture.desc.usage, GPUTextureUsage.RENDER_ATTACHMENT);
runtime.gpu('gpu_pass_begin_msaa', [runtime.writeString('msaa pass'), msaaColor, resolveColor, msaaDepth, 0, 0.1, 0.2, 0.3, 1, 0]);
const msaaPassDesc = renderPasses[renderPasses.length - 1];
assert.equal(msaaPassDesc.colorAttachments[0].loadOp, 'clear');
assert.equal(msaaPassDesc.colorAttachments[0].storeOp, 'discard');
assert.equal(msaaPassDesc.colorAttachments[0].resolveTarget.textureDesc.label, 'resolve color');
assert.equal(msaaPassDesc.depthStencilAttachment.depthLoadOp, 'clear');
assert.equal(msaaPassDesc.depthStencilAttachment.depthStoreOp, 'discard');
assert.equal(runtime.activeSampleCount, 4);
const msaaPipeline = runtime.graphicsPipeline(reverseShader, reverseState);
const singlePipeline = (() => {
  runtime.gpu('gpu_pass_end', []);
  runtime.gpu('gpu_pass_begin', [runtime.writeString('single pass'), resolveColor, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0]);
  assert.equal(runtime.activeSampleCount, 1);
  return runtime.graphicsPipeline(reverseShader, reverseState);
})();
assert.equal(msaaPipeline.desc.multisample.count, 4);
assert.equal(singlePipeline.desc.multisample, undefined);
assert.notEqual(msaaPipeline, singlePipeline);
runtime.gpu('gpu_pass_end', []);

// GPU_TEXTURE_ARRAY depth/color attachments expose 2d-array default views for sampling
// and 2d slice views for gpu_pass_begin_layer.
const arrayDepth = runtime.gpu('gpu_texture_create', [32, 32, 3, 43, 5, 1, 3, runtime.writeString('csm array')]);
const arrayDepthRec = runtime.texture(arrayDepth);
assert.equal(arrayDepthRec.kind, 3);
assert.deepEqual(runtime.textureDefaultView(arrayDepthRec).viewDesc, { dimension: '2d-array', baseArrayLayer: 0, arrayLayerCount: 3 });
runtime.gpu('gpu_pass_begin_layer', [runtime.writeString('csm slice 2'), 0, 0, 0, 0, arrayDepth, 2, 0, 0, 0, 0, 0, 0]);
const arrayPassDesc = renderPasses[renderPasses.length - 1];
assert.deepEqual(arrayPassDesc.depthStencilAttachment.view.viewDesc, { dimension: '2d', baseArrayLayer: 2, arrayLayerCount: 1, baseMipLevel: 0, mipLevelCount: 1 });
runtime.gpu('gpu_pass_end', []);

const arraySampleFrag = runtime.writeString(wgsl.fs_array);
const arraySampleShader = runtime.gpu('gpu_shader_graphics_create', [vertexSource, arraySampleFrag, runtime.writeString('vs_p'), runtime.writeString('fs_array')]);
assert.equal(runtime.get(arraySampleShader, 'shader').usesShadowMap, true);
assert.equal(runtime.get(arraySampleShader, 'shader').usesTextureSampler, true);

runtime.gpu('gpu_commit', []);
// Test the reflection lexer on incomplete declarations only. No module is
// created from this input. It covers nested comments and trailing commas.
const attributes = `@workgroup_size(1) fn other(
  /* /* nested */ // still a block comment */ @workgroup_size(8, 8,) fn selected(`;
assert.deepEqual(computeWorkgroupSize(attributes, 'selected'), [8, 8, 1]);
assert.deepEqual(computeWorkgroupSize(attributes, 'other'), [1, 1, 1]);
const computeSource = runtime.writeString(wgsl.cs_p);
const computeEntry = runtime.writeString('cs_p');
const computeShader = runtime.gpu('gpu_shader_compute_create', [computeSource, computeEntry]);
runtime.gpu('gpu_set_shader', [computeShader]);
runtime.gpu('gpu_dispatch', [runtime.writeString('unit test dispatch'), 17, 9, 4]);
assert.deepEqual(computeDispatch, [3, 2, 4]);
runtime.gpu('gpu_dispatch', [runtime.writeString('empty dispatch'), 0, 9, 4]);
assert.deepEqual(computeDispatch, [3, 2, 4]);
// The pass label names the compute pass for frame capture tools.
assert.equal(computePassLabel, 'unit test dispatch');
const oversizedStorageSource = runtime.writeString(wgsl.cs_oversized);
const oldConsoleError = console.error;
let storageLimitError = '';
console.error = message => { storageLimitError = String(message); };
assert.equal(runtime.gpu('gpu_shader_compute_create', [oversizedStorageSource, runtime.writeString('cs_oversized')]), 0);
console.error = oldConsoleError;
assert.match(storageLimitError, /requires 9 storage slots.*supports 8/);

const uiCalls = [];
const uiContext = {
  save() { uiCalls.push('save'); },
  restore() { uiCalls.push('restore'); },
  setTransform() {},
  translate(x, y) { uiCalls.push(`translate:${x},${y}`); },
  fillRect() { uiCalls.push('fillRect'); },
  clearRect() { uiCalls.push('clearRect'); },
  beginPath() {},
  rect() {},
  roundRect() {},
  clip() {},
  fill() { uiCalls.push('fill'); },
  stroke() {},
  strokeRect() {},
  arc() {},
  moveTo() {},
  lineTo() {},
  closePath() {},
  fillText(text) { uiCalls.push(`text:${text}`); },
  drawImage() {},
  measureText(text) { return { width: text.length * 8 }; },
};
const uiCanvas = {
  clientWidth: 480,
  clientHeight: 270,
  width: 0,
  height: 0,
  style: {},
  setAttribute() {},
  addEventListener() {},
  focus() {},
  getBoundingClientRect() { return { left: 0, top: 0 }; },
  getContext(kind) { assert.equal(kind, '2d'); return uiContext; },
};
const uiRuntime = new NSBrowserRuntime(uiCanvas);
uiRuntime.memory = new WebAssembly.Memory({ initial: 1 });
let uiHeap = 2048;
uiRuntime.instance = { exports: { __ns_alloc(size) { const p = uiHeap; uiHeap += Number(size); return p; } } };
assert.equal(uiRuntime.initializeCanvasUI(), true);
const uiTitle = uiRuntime.writeString('NSCode');
const uiView = uiRuntime.viewImport('view_create', [uiTitle, 480, 270]);
assert.equal(uiRuntime.gpu('gpu_request_device', [uiView]), 1);
const renderer = uiRuntime.ui('ui_renderer_create', [uiView]);
uiRuntime.ui('ui_begin_frame', [renderer]);
uiRuntime.ui('ui_fill_rect', [renderer, 4, 5, 30, 20, uiRuntime.ui('ui_pack_color', [uiRuntime.writeString('#112233')]), 0]);
uiRuntime.ui('ui_fill_gradient_rect', [renderer, 40, 5, 30, 20, 0xff0000ff, 0xff00ff00, 0xffff0000, 0xffffffff]);
assert.deepEqual(uiRuntime.uiRenderer(renderer).commands.slice(-2), [
  { kind: 'triangle', clip: { x: 0, y: 0, w: 480, h: 270 }, x0: 40, y0: 5, x1: 70, y1: 5,
    x2: 70, y2: 25, colors: [0xff0000ff, 0xff00ff00, 0xffff0000] },
  { kind: 'triangle', clip: { x: 0, y: 0, w: 480, h: 270 }, x0: 40, y0: 5, x1: 70, y1: 25,
    x2: 40, y2: 25, colors: [0xff0000ff, 0xffff0000, 0xffffffff] },
]);
uiRuntime.ui('ui_draw_text', [renderer, 8, 9, uiRuntime.writeString('native UI'), 14, 0xffffffff, 1]);
const clear = uiRuntime.allocStruct(32);
for (const [offset, value] of [[0, 0.1], [8, 0.2], [16, 0.3], [24, 1]]) uiRuntime.view().setFloat64(clear + offset, value, true);
uiRuntime.ui('ui_flush', [renderer, clear]);
assert(uiCalls.includes('fillRect'));
assert(uiCalls.includes('text:native UI'));

// Device safe areas: CSS env() insets shrink the canvas the application draws
// into, and the view publishes them for code that reads the metrics directly.
safeAreaPadding.top = '47px';
safeAreaPadding.bottom = '34px';
uiRuntime.syncView(uiView);
assert.equal(uiRuntime.view().getFloat64(uiView + 104, true), 47);
assert.equal(uiRuntime.view().getFloat64(uiView + 120, true), 34);
assert.equal(uiRuntime.ui('ui_canvas_width', [renderer]), 480);
assert.equal(uiRuntime.ui('ui_canvas_height', [renderer]), 270 - 47 - 34);
assert.equal(uiRuntime.ui('ui_surface_height', [renderer]), 270);
assert.equal(uiRuntime.ui('ui_content_y', [renderer, 50]), 3);
assert.equal(uiRuntime.ui('ui_surface_y', [renderer, 0]), 47);
const insets = uiRuntime.ui('ui_safe_area', [renderer]);
assert.deepEqual([0, 8, 16, 24].map(offset => uiRuntime.view().getFloat64(insets + offset, true)), [47, 0, 34, 0]);
// An application override replaces the device values; opting out restores the
// full drawable.
uiRuntime.ui('ui_set_safe_area_insets', [renderer, 10, 0, 0, 20]);
assert.equal(uiRuntime.ui('ui_canvas_width', [renderer]), 460);
assert.equal(uiRuntime.ui('ui_canvas_height', [renderer]), 260);
uiRuntime.ui('ui_reset_safe_area_insets', [renderer]);
assert.equal(uiRuntime.ui('ui_canvas_height', [renderer]), 189);
assert.equal(uiRuntime.ui('ui_safe_area_enabled', [renderer]), 1);
uiRuntime.ui('ui_set_safe_area_enabled', [renderer, 0]);
assert.equal(uiRuntime.ui('ui_safe_area_enabled', [renderer]), 0);
assert.equal(uiRuntime.ui('ui_canvas_height', [renderer]), 270);
assert.equal(uiRuntime.ui('ui_content_y', [renderer, 50]), 50);
uiRuntime.ui('ui_set_safe_area_enabled', [renderer, 1]);
safeAreaPadding.top = '0px';
safeAreaPadding.bottom = '0px';
const filePath = uiRuntime.writeString('/home/web/settings.db');
const writeMode = uiRuntime.writeString('wb');
const file = uiRuntime.std('open', [filePath, writeMode]);
uiRuntime.std('write', [file, uiRuntime.writeString('saved')]);
uiRuntime.std('close', [file]);
const readFile = uiRuntime.std('open', [filePath, uiRuntime.writeString('rb')]);
assert.equal(uiRuntime.readString(uiRuntime.std('read', [readFile])), 'saved');
uiRuntime.std('close', [readFile]);
for (const name of ['main.ns', 'editor.ns', 'render.ns', 'workspace.ns']) {
  uiRuntime.storeFile(`scan-fixture/${name}`, '// test source');
}
assert.equal(uiRuntime.os('os_dir_scan', [uiRuntime.writeString('scan-fixture')]), 4);
const scanRoot = uiRuntime.writeString('scan-fixture');
assert.equal(uiRuntime.os('os_dir_scan_limit', [scanRoot, 2]), 2);
assert.equal(uiRuntime.readString(uiRuntime.os('os_entry_name', [1])), 'main.ns');
assert.equal(uiRuntime.os('os_entry_size', [1]), 14n);
uiRuntime.storeFile('scan-fixture/main.ns', 'changed');
assert.equal(uiRuntime.os('os_entry_size', [1]), 14n);
assert.equal(uiRuntime.os('os_entry_size', [2]), -1n);
uiRuntime.os('os_dir_scan_cancel', []);
assert.equal(uiRuntime.os('os_entry_parent', [2]), -1);
assert.equal(uiRuntime.os('os_dir_scan_limit', [scanRoot, 16384]), 4);
assert.equal(uiRuntime.os('os_entry_size', [1]), 7n);
assert.equal(uiRuntime.os('os_dir_scan_limit', [scanRoot, 16385]), -1);
assert.equal(uiRuntime.os('os_dir_scan_limit', [scanRoot, 0]), -1);

const frameWriteArr = runtime.writeArray(new Float32Array([1, 2, 3, 4]), 'f32');
const frameWriteAddr = runtime.gpu('gpu_frame_write', [frameWriteArr, 16]);
assert(frameWriteAddr > 0n);

// A busy frame must keep distinct uniforms and texture IDs past the old 32-draw limit.
const rootRuntime = new NSBrowserRuntime(canvas);
rootRuntime.device = device;
rootRuntime.memory = runtime.memory;
const rootData = runtime.allocStruct(8);
const rootDataPointer = runtime.allocStruct(16);
runtime.view().setUint32(rootData, rootDataPointer, true);
runtime.view().setUint32(rootData + 4, 4, true);
const rootAddresses = [];
const rootBindings = [];
for (let draw = 0; draw < 70; draw++) {
  runtime.view().setFloat32(rootDataPointer, draw + 1, true);
  rootRuntime.gpu('gpu_set_root_data', [rootData, 16]);
  assert.equal(rootRuntime.currentRootWords[0], draw + 1);
  rootAddresses.push(rootRuntime.currentRoot);
  rootBindings.push(rootRuntime.rootBinding());
}
assert.equal(new Set(rootAddresses).size, rootAddresses.length);
const firstRootWrite = writes.length;
rootRuntime.gpu('gpu_commit', []);
const rootUploads = writes.slice(firstRootWrite);
for (const [draw, { buffer, offset, size }] of rootBindings.entries()) {
  assert.equal(size, 4096);
  const upload = rootUploads.find(([target]) => target === buffer);
  assert(upload && upload[4] >= offset + 16);
  const bytes = upload[2];
  assert.equal(new DataView(bytes.buffer, bytes.byteOffset).getFloat32(offset, true), draw + 1);
}
for (let frame = 1; frame <= 3; frame++) {
  rootRuntime.gpu('gpu_set_root_data', [rootData, 16]);
  if (frame < 3) {
    assert(!rootAddresses.includes(rootRuntime.currentRoot));
    rootRuntime.gpu('gpu_commit', []);
  } else {
    assert.equal(rootRuntime.currentRoot, rootAddresses[0]);
  }
}

Object.defineProperty(globalThis, 'navigator', { configurable: true, value: { gpu: { async requestAdapter() { return null; } } } });
const fallback = new NSBrowserRuntime(canvas);
assert.equal(await fallback.initializeGPU(), false);
assert.equal(fallback.gpu('gpu_request_device', [0]), 0);

const bootEvents = [];
let finishPreparation, signalInstantiation;
const preparation = new Promise(resolve => { finishPreparation = resolve; });
const instantiated = new Promise(resolve => { signalInstantiation = resolve; });
let finishAsset, signalFastAsset;
const assetResponse = new Promise(resolve => { finishAsset = resolve; });
const fastAssetLoaded = new Promise(resolve => { signalFastAsset = resolve; });
const originalFetch = globalThis.fetch;
const originalInstantiate = WebAssembly.instantiate;
document.getElementById = id => id === 'ns-canvas' ? canvas : null;
try {
  globalThis.fetch = async (url, options) => {
    bootEvents.push(`fetch:${url}:${options.cache}`);
    if (url === 'slow.txt') return assetResponse;
    if (url === 'fast.txt') return new Response('fast');
    return new Response(Uint8Array.of(0, 97, 115, 109, 1, 0, 0, 0), {
      headers: { 'Content-Type': 'application/wasm' },
    });
  };
  WebAssembly.instantiate = async () => {
    bootEvents.push('instantiate');
    signalInstantiation();
    return { exports: {
      memory: new WebAssembly.Memory({ initial: 1 }),
      __ns_init() { bootEvents.push('init'); },
      main() { bootEvents.push('main'); },
    } };
  };
  const startup = boot('app.wasm', { reload: false,
    wasmCache: 'default',
    assetCache: 'default',
    assets: ['slow.txt', 'fast.txt'],
    onAssetLoaded(path) {
      bootEvents.push(`loaded:${path}`);
      if (path === 'fast.txt') signalFastAsset();
    },
    prepare() {
      bootEvents.push('prepare');
      return preparation;
    },
  });
  await Promise.all([instantiated, fastAssetLoaded]);
  assert.deepEqual(bootEvents.slice(0, 4), [
    'fetch:app.wasm:default', 'fetch:slow.txt:default', 'fetch:fast.txt:default', 'prepare',
  ]);
  finishPreparation();
  assert(!bootEvents.includes('main'));
  finishAsset(new Response('slow'));
  const { runtime: startedRuntime } = await startup;
  assert.deepEqual(bootEvents.slice(-3), ['loaded:slow.txt', 'init', 'main']);
  assert.equal(new TextDecoder().decode(startedRuntime.virtualFiles.get('slow.txt')), 'slow');
} finally {
  globalThis.fetch = originalFetch;
  WebAssembly.instantiate = originalInstantiate;
}

const sceneBytes = new Uint8Array([78, 84, 82, 67, 0, 255]);
const packedScene = new Uint8Array(await new Response(
  new Blob([sceneBytes]).stream().pipeThrough(new CompressionStream('gzip'))
).arrayBuffer());
const scene = { url: 'sponza-hash.trace.gz', path: 'assets/sponza.trace', gzipBytes: sceneBytes.length };
const progress = [];
try {
  globalThis.fetch = async (url, { cache }) => {
    assert.equal(url, scene.url);
    assert.equal(cache, 'force-cache');
    return new Response(packedScene, { headers: { 'Content-Length': String(packedScene.length) } });
  };
  const options = { cache: 'force-cache', onAssetProgress(url, received, total) {
    assert.equal(url, scene.url);
    assert.equal(total, packedScene.length);
    progress.push(received);
  } };
  await runtime.preloadFiles([scene], options);
  assert.deepEqual(runtime.storedBytes(scene.path), sceneBytes);
  assert.equal(runtime.virtualFiles.has(scene.url), false);
  assert.equal(progress[0], 0);
  assert.equal(progress.at(-1), packedScene.length);
  for (const length of [sceneBytes.length - 1, sceneBytes.length + 1]) {
    const invalid = { ...scene, path: 'bad.trace', gzipBytes: length };
    await assert.rejects(runtime.preloadFiles([invalid], options), /decoded asset is (larger|smaller) than expected/);
    assert.equal(runtime.virtualFiles.has(invalid.path), false);
  }
} finally {
  globalThis.fetch = originalFetch;
}

const navigatorBeforePacing = Object.getOwnPropertyDescriptor(globalThis, 'navigator');
const rafBeforePacing = globalThis.requestAnimationFrame;
const frameCallbacks = [];
const pacedFrames = [];
const gpuTimings = [];
let pacedRuntime, finishGPU;
try {
  globalThis.requestAnimationFrame = callback => frameCallbacks.push(callback);
  Object.defineProperty(globalThis, 'navigator', {
    configurable: true, value: { gpu: { async requestAdapter() { return { async requestDevice() { return device; } }; },
      getPreferredCanvasFormat() { return 'bgra8unorm'; } } },
  });
  device.queue.onSubmittedWorkDone = () => new Promise(resolve => { finishGPU = resolve; });
  globalThis.fetch = async () => new Response(Uint8Array.of(0, 97, 115, 109, 1, 0, 0, 0), {
    headers: { 'Content-Type': 'application/wasm' },
  });
  WebAssembly.instantiate = async () => ({ exports: {
    memory: new WebAssembly.Memory({ initial: 1 }),
    frame(time, width, height) {
      pacedFrames.push([time, width, height]);
      pacedRuntime.gpu('gpu_commit', []);
    },
    gpu_frame_time(time) { gpuTimings.push(time); },
  } });
  ({ runtime: pacedRuntime } = await boot('app.wasm', { reload: false, paceGPU: true, maxPixelRatio: 1 }));
  frameCallbacks.shift()(0);
  frameCallbacks.shift()(16);
  assert.deepEqual(pacedFrames, [[0, 320, 180]]);
  assert.deepEqual(gpuTimings, []);
  finishGPU();
  await new Promise(resolve => setTimeout(resolve));
  assert.equal(gpuTimings.length, 1);
  assert(gpuTimings[0] >= 0);
  frameCallbacks.shift()(32);
  assert.deepEqual(pacedFrames, [[0, 320, 180], [32, 320, 180]]);
  finishGPU();
  await new Promise(resolve => setTimeout(resolve));
} finally {
  Object.defineProperty(globalThis, 'navigator', navigatorBeforePacing);
  globalThis.requestAnimationFrame = rafBeforePacing;
  delete device.queue.onSubmittedWorkDone;
  globalThis.fetch = originalFetch;
  WebAssembly.instantiate = originalInstantiate;
}

// --- Pipeline prewarm, caching, async compilation, profiling & memory.grow regression tests ---
{
  // 1. memory.grow(1) stale DataView stress test: force memory growth on every __ns_alloc.
  const growRt = new NSBrowserRuntime(canvas);
  growRt.memory = new WebAssembly.Memory({ initial: 1 });
  let growHeap = 2048;
  growRt.instance = { exports: { __ns_alloc(size) {
    growRt.memory.grow(1);
    const p = growHeap;
    growHeap += Math.max(8, Number(size));
    return p;
  } } };
  growRt.device = device;
  const gTitle = growRt.writeString('Grow view');
  const gView = growRt.invoke('view', 'view_create', [gTitle, 640, 480]);
  assert.equal(growRt.view().getInt32(gView + 4, true), 320);
  const gGest = growRt.viewImport('view_gesture', [gView]);
  assert(gGest > 0);
  const gVs = growRt.writeString(wgsl.vs_p);
  const gFs = growRt.writeString(wgsl.fs_high);
  const gCs = growRt.writeString(wgsl.cs_p);
  assert(growRt.gpu('gpu_shader_graphics_create', [gVs, gFs, growRt.writeString('vs_p'), growRt.writeString('fs_high')]) > 0);
  assert(growRt.gpu('gpu_shader_compute_create', [gCs, growRt.writeString('cs_p')]) > 0);
  assert(growRt.gpu('gpu_texture_create', [4, 4, 1, 23, 1, 1, 0, growRt.writeString('g_tex')]) > 0);
  assert(growRt.gpu('gpu_state_create', [4, 0, 0, 5, true, 0, 15]) > 0);
  const gAllocPtr = growRt.gpu('gpu_memory_alloc', [16]);
  assert(gAllocPtr > 0);
  assert.equal(growRt.readString(growRt.writeString('survives grow')), 'survives grow');
}

{
  // 2–7. State dedup, ShaderModule cache, async concurrency/priority, promise reuse, error handling, sync fallback, profiling.
  let moduleCreations = 0;
  let inFlight = 0;
  let maxInFlight = 0;
  const startedOrder = [];
  const resolvers = new Map();
  let syncRenderCalls = 0;
  let syncComputeCalls = 0;
  let resolveFirstWorkDone;

  const asyncDevice = {
    lost: new Promise(() => {}),
    limits: { maxStorageBuffersPerShaderStage: 8, maxBindingsPerBindGroup: 1000 },
    queue: {
      writeBuffer() {},
      submit() {},
      onSubmittedWorkDone() { return new Promise(r => { resolveFirstWorkDone = r; }); },
    },
    createBuffer(desc) { return { desc, size: desc.size, destroy() {} }; },
    createTexture(desc) { return { desc, createView() { return { textureDesc: desc }; }, destroy() {} }; },
    createSampler(desc) { return { desc }; },
    createShaderModule(desc) { moduleCreations++; return { desc, getCompilationInfo: async () => ({ messages: [] }) }; },
    createRenderPipeline(desc) { syncRenderCalls++; return { desc, kind: 'render-sync', getBindGroupLayout() { return {}; } }; },
    createComputePipeline(desc) { syncComputeCalls++; return { desc, kind: 'compute-sync', getBindGroupLayout() { return {}; } }; },
    createRenderPipelineAsync(desc) {
      inFlight++;
      if (inFlight > maxInFlight) maxInFlight = inFlight;
      startedOrder.push(desc.label);
      return new Promise((resolve, reject) => {
        resolvers.set(desc.label, {
          ok: () => { inFlight--; resolve({ desc, kind: 'render-async', getBindGroupLayout() { return {}; } }); },
          fail: (err) => { inFlight--; reject(err); },
        });
      });
    },
    createComputePipelineAsync(desc) {
      inFlight++;
      if (inFlight > maxInFlight) maxInFlight = inFlight;
      startedOrder.push(desc.label);
      return new Promise((resolve, reject) => {
        resolvers.set(desc.label, {
          ok: () => { inFlight--; resolve({ desc, kind: 'compute-async', getBindGroupLayout() { return {}; } }); },
          fail: (err) => { inFlight--; reject(err); },
        });
      });
    },
    createCommandEncoder() {
      return {
        beginRenderPass() { return { end() {}, draw() {}, setPipeline() {}, setBindGroup() {}, setStencilReference() {} }; },
        beginComputePass() { return { end() {}, setPipeline() {}, setBindGroup() {}, dispatchWorkgroups() {} }; },
        finish() { return {}; },
      };
    },
    createBindGroup() { return {}; },
  };

  const pipeRt = new NSBrowserRuntime(canvas);
  pipeRt.device = asyncDevice;
  pipeRt.format = 'bgra8unorm';
  pipeRt.memory = runtime.memory;
  pipeRt.instance = runtime.instance;
  pipeRt.autoPrewarmCompute = false;
  pipeRt.gpu('gpu_pipeline_profile_enable', [1]);
  pipeRt.gpu('gpu_pipeline_profile_reset', []);
  pipeRt.gpu('gpu_pipeline_set_concurrency', [2]);

  // State dedup
  const sA = pipeRt.gpu('gpu_state_create', [4, 2, 0, 5, true, 0, 15]);
  const sB = pipeRt.gpu('gpu_state_create', [4, 2, 0, 5, true, 0, 15]);
  const sC = pipeRt.gpu('gpu_state_create', [4, 0, 0, 5, false, 1, 15]);
  assert.equal(sA, sB);
  assert.notEqual(sA, sC);
  const sSt1 = pipeRt.gpu('gpu_state_stencil', [sA, 3, 2]);
  const sSt2 = pipeRt.gpu('gpu_state_stencil', [sA, 3, 2]);
  const sSt3 = pipeRt.gpu('gpu_state_stencil', [sA, 4, 2]);
  assert.equal(sSt1, sSt2);
  assert.notEqual(sSt1, sSt3);

  // ShaderModule caching
  const vs1 = pipeRt.writeString(wgsl.vs_p);
  const fsLow = pipeRt.writeString(wgsl.fs_low);
  const fsHigh = pipeRt.writeString(wgsl.fs_high);
  const fsErr = pipeRt.writeString(wgsl.fs_err);
  const cs1 = pipeRt.writeString(wgsl.cs_p);
  const shLow = pipeRt.gpu('gpu_shader_graphics_create', [vs1, fsLow, pipeRt.writeString('vs_p'), pipeRt.writeString('fs_low')]);
  const shLowDup = pipeRt.gpu('gpu_shader_graphics_create', [vs1, fsLow, pipeRt.writeString('vs_p'), pipeRt.writeString('fs_low')]);
  const shHigh = pipeRt.gpu('gpu_shader_graphics_create', [vs1, fsHigh, pipeRt.writeString('vs_p'), pipeRt.writeString('fs_high')]);
  const shErr = pipeRt.gpu('gpu_shader_graphics_create', [vs1, fsErr, pipeRt.writeString('vs_p'), pipeRt.writeString('fs_err')]);
  const shCs = pipeRt.gpu('gpu_shader_compute_create', [cs1, pipeRt.writeString('cs_p')]);
  assert.equal(moduleCreations, 5); // vs_p, fs_low, fs_high, fs_err, cs_p (dup reused!)
  assert.equal(pipeRt.gpu('gpu_pipeline_profile_metric', [0]), 4); // shLowDup hits 2 + shHigh hits 1 + shErr hits 1 = 4.
  assert.equal(pipeRt.gpu('gpu_pipeline_profile_metric', [1]), 5);

  // Enqueue: concurrency=2. Enqueue 2 LOW first (they start immediately), then 1 HIGH, 1 ERROR, 1 COMPUTE, and 1 duplicate of LOW.
  const tLow1 = pipeRt.gpu('gpu_pipeline_prewarm_graphics', [shLow, sA, 39, 0, 0, 0, 43, 1, 2]);
  const tLowDup = pipeRt.gpu('gpu_pipeline_prewarm_graphics', [shLowDup, sA, 39, 0, 0, 0, 43, 1, 2]);
  assert.equal(tLow1, tLowDup); // in-flight promise reuse!
  const tErr = pipeRt.gpu('gpu_pipeline_prewarm_graphics', [shErr, sA, 39, 0, 0, 0, 43, 1, 2]);
  const tLow2 = pipeRt.gpu('gpu_pipeline_prewarm_graphics', [shLow, sC, 39, 0, 0, 0, 43, 1, 2]);
  const tHigh = pipeRt.gpu('gpu_pipeline_prewarm_graphics', [shHigh, sA, 39, 0, 0, 0, 43, 1, 0]);
  const tComp = pipeRt.gpu('gpu_pipeline_prewarm_compute', [shCs, 0]);
  const tScreen = pipeRt.gpu('gpu_pipeline_prewarm_screen', [shHigh, sA, 0, 1]);

  assert.equal(inFlight, 2);
  assert.equal(maxInFlight, 2);
  assert.equal(pipeRt.gpu('gpu_pipeline_status', [tLow1]), 2); // compiling
  assert.equal(pipeRt.gpu('gpu_pipeline_status', [tHigh]), 1); // queued
  assert.equal(pipeRt.gpu('gpu_pipeline_ready', [0]), 0); // HIGH not ready
  assert.equal(pipeRt.gpu('gpu_pipeline_total', []), 6);
  assert.equal(pipeRt.gpu('gpu_pipeline_profile_metric', [4]), 1); // promiseReuses == 1

  // Sync fallback on early draw before tHigh finishes
  pipeRt.activeColorFormats = ['rgba16float'];
  pipeRt.activeDepthFormat = 'depth32float';
  pipeRt.activeStencilFormat = null;
  pipeRt.activeSampleCount = 1;
  const earlyPipe = pipeRt.graphicsPipeline(shHigh, sA);
  assert.equal(earlyPipe.kind, 'render-sync');
  assert.equal(syncRenderCalls, 1);
  assert.equal(pipeRt.gpu('gpu_pipeline_status', [tHigh]), 3); // marked ready immediately!

  // Resolve tLow1 and reject tErr -> queue should pick tComp (HIGH) before tLow2 (LOW)
  resolvers.get('ns:render:vs_p+fs_low').ok();
  const origConsoleError = console.error;
  console.error = () => {};
  try {
    resolvers.get('ns:render:vs_p+fs_err').fail(new Error('synthetic wgsl failure'));
    await new Promise(r => setTimeout(r));
    assert.equal(pipeRt.gpu('gpu_pipeline_status', [tErr]), 4); // failed
    assert.match(pipeRt.readString(pipeRt.gpu('gpu_pipeline_error', [tErr])), /synthetic wgsl failure/);
    assert.equal(pipeRt.gpu('gpu_pipeline_failed', []), 1);
    assert.equal(startedOrder[2], 'ns:compute:cs_p'); // HIGH compute ran before MEDIUM tScreen and LOW tLow2
    assert.equal(startedOrder[3], 'ns:render:vs_p+fs_high'); // tScreen (priority 1), NOT tHigh (already sync-resolved!)
    assert.equal(startedOrder.filter(x => x === 'ns:render:vs_p+fs_high').length, 1);
    assert.equal(pipeRt.gpu('gpu_pipeline_status', [tScreen]), 2); // compiling
    assert(!startedOrder.includes('ns:render:vs_p+fs_low') || startedOrder.filter(x => x === 'ns:render:vs_p+fs_low').length === 1);

    // Sync fallback for compute before async finishes
    const earlyComp = pipeRt.computePipeline(pipeRt.get(shCs, 'shader'));
    assert.equal(earlyComp.kind, 'compute-sync');
    assert.equal(syncComputeCalls, 1);
    assert.equal(pipeRt.gpu('gpu_pipeline_status', [tComp]), 3);

    // Drain remaining tasks
    for (let guard = 0; guard < 10 && pipeRt.gpu('gpu_pipeline_pending', []) > 0; guard++) {
      for (const [label, ctrl] of [...resolvers.entries()]) {
        resolvers.delete(label);
        ctrl.ok();
      }
      await new Promise(r => setTimeout(r));
    }
    await pipeRt.waitForPrewarm(2);
  } finally {
    console.error = origConsoleError;
  }

  assert.equal(maxInFlight, 2);
  assert.equal(pipeRt.gpu('gpu_pipeline_pending', []), 0);
  assert.equal(pipeRt.gpu('gpu_pipeline_progress', []), 1);
  assert.equal(pipeRt.gpu('gpu_pipeline_ready', [0]), 1);
  assert.equal(pipeRt.gpu('gpu_pipeline_ready', [2]), 1); // failed task does NOT deadlock ready()!
  assert.equal(pipeRt.gpu('gpu_pipeline_is_ready', [tLow1]), 1);
  assert.equal(pipeRt.gpu('gpu_pipeline_is_ready', [tErr]), 0);

  // First-frame GPU queue timing & JSON report
  pipeRt.ensureEncoder();
  pipeRt.gpu('gpu_commit', []);
  resolveFirstWorkDone?.();
  await new Promise(r => setTimeout(r));
  const report = JSON.parse(pipeRt.readString(pipeRt.gpu('gpu_pipeline_profile_report', [])));
  assert.equal(report.backend, 'webgpu');
  assert.equal(report.concurrency, 2);
  assert.equal(report.total, 6);
  assert.equal(report.failed, 1);
  assert.equal(report.syncFallbacks, 2);
  assert.equal(report.promiseReuses, 1);
  assert(report.firstFrameReadyMs >= 0);
  assert(report.firstFrameQueueMs >= 0);
  assert(report.cacheHitRate >= 0 && report.cacheHitRate <= 1);
  assert(Array.isArray(report.entries) && report.entries.length > 0);
  assert(pipeRt.gpu('gpu_pipeline_profile_count', []) > 0);
  assert(pipeRt.readString(pipeRt.gpu('gpu_pipeline_profile_name', [0])).startsWith('ns:'));
  assert(pipeRt.gpu('gpu_pipeline_profile_compile_ms', [0]) >= 0);
  assert(pipeRt.gpu('gpu_pipeline_profile_wait_ms', [0]) >= 0);
}

{
  // 8. boot() early prewarmEmbeddedShaders + prewarmEmbeddedComputePipelines overlapping preloadFiles()
  const navBefore = Object.getOwnPropertyDescriptor(globalThis, 'navigator');
  const fetchBefore = globalThis.fetch;
  const instantiateBefore = WebAssembly.instantiate;
  const compileBefore = WebAssembly.compile;
  const events = [];
  const progressEvents = [];
  const csWgsl = wgsl.cs_boot;
  const payload = [1, 1, ...leb(1), 3, ...bytes('cs_boot'), ...bytes(csWgsl), ...leb(0), 0];
  const sec = [...bytes('ns.shaders'), ...payload];
  const wasmBytes = Uint8Array.of(0, 97, 115, 109, 1, 0, 0, 0, 0, ...leb(sec.length), ...sec);
  let finishBootAsset;
  const bootAssetPromise = new Promise(r => { finishBootAsset = r; });

  const bootDevice = {
    lost: new Promise(() => {}),
    limits: { maxStorageBuffersPerShaderStage: 8, maxBindingsPerBindGroup: 1000 },
    queue: { writeBuffer() {}, submit() {} },
    createBuffer(desc) { return { desc, size: desc.size, destroy() {} }; },
    createTexture(desc) { return { desc, createView() { return {}; }, destroy() {} }; },
    createSampler(desc) { return { desc }; },
    createShaderModule(desc) { events.push(`mod:${desc.label}`); return { desc }; },
    createComputePipelineAsync(desc) { events.push(`prewarm:${desc.label}`); return Promise.resolve({ desc }); },
    createComputePipeline(desc) { return { desc }; },
    createRenderPipeline(desc) { return { desc }; },
    createCommandEncoder() { return { finish() { return {}; } }; },
  };
  try {
    Object.defineProperty(globalThis, 'navigator', {
      configurable: true,
      value: { gpu: { async requestAdapter() { return { async requestDevice() { return bootDevice; } }; },
        getPreferredCanvasFormat() { return 'bgra8unorm'; } } },
    });
    globalThis.fetch = async url => {
      if (url === 'slow-asset.bin') return bootAssetPromise;
      return new Response(wasmBytes, { headers: { 'Content-Type': 'application/wasm' } });
    };
    WebAssembly.compile = async () => new WebAssembly.Module(wasmBytes);
    WebAssembly.instantiate = async () => ({ exports: { memory: new WebAssembly.Memory({ initial: 1 }) } });
    const pBoot = boot('prewarm.wasm', { reload: false,
      assets: ['slow-asset.bin'],
      pipelineConcurrency: 3,
      prewarmShaders: true,
      prewarmCompute: true,
      onPipelineProgress(info) { progressEvents.push(info); },
    });
    await new Promise(r => setTimeout(r, 20));
    assert(events.includes('mod:ns:compute:cs_boot'));
    assert(events.includes('prewarm:ns:compute:cs_boot'));
    finishBootAsset(new Response('ok'));
    const { runtime: bootRt } = await pBoot;
    assert.equal(bootRt.pipelineConcurrency, 3);
    assert(progressEvents.length > 0);
  } finally {
    Object.defineProperty(globalThis, 'navigator', navBefore);
    globalThis.fetch = fetchBefore;
    WebAssembly.instantiate = instantiateBefore;
    WebAssembly.compile = compileBefore;
  }
}

// Run the same bounded parser, UTF-8 and nested-array assertions as the
// interpreter and NSCPU tests, using only the generated Wasm imports.
{
  const mod = await WebAssembly.compileStreaming(fetch('/document.wasm'));
  const rt = new NSBrowserRuntime({});
  rt.instance = await WebAssembly.instantiate(mod, rt.importsFor(mod));
  rt.memory = rt.instance.exports.memory;
  rt.instance.exports.__ns_init();
  rt.instance.exports.main();
}

// Browser HTTP requests use the same poll/release API as the Apple host.
// No socket or external origin is involved in this unit test.
{
  const fetchBefore = globalThis.fetch;
  const call = (name, ...args) => runtime.invoke('http', 'http_fetch_' + name, args);
  const str = text => runtime.writeString(text);
  const bom = str('\uFEFF');
  assert.equal(runtime.readString(runtime.wasm('strcat', [bom, str('中文')])), '\uFEFF中文');
  const start = ms => call('start', str('POST'), str('/example'), str('X-Test: one\nX-Two: two'), str('事件'), ms);
  let last;
  try {
    globalThis.fetch = async (url, init) => {
      last = {url, ...init};
      return new Response('请重试', {status: 429});
    };
    const h = start(1000);
    assert(h > 0);
    assert.equal(last.url, '/example');
    assert.equal(last.method, 'POST');
    assert.equal(last.headers.get('X-Two'), 'two');
    assert.equal(last.body, '事件');
    assert.equal(call('status', h), 0);
    // Reading a Response body can take multiple browser task turns.
    const end = performance.now() + 1000;
    while (!call('status', h) && performance.now() < end) await new Promise(resolve => setTimeout(resolve, 1));
    assert.equal(call('status', h), 429);
    assert.equal(runtime.readString(call('body', h)), '请重试');
    call('release', h);
    assert.equal(call('status', h), -2);
    globalThis.fetch = (_, {signal}) => new Promise((_, reject) => {
      last = signal;
      signal.addEventListener('abort', () => reject(signal.reason), {once: true});
    });
    const cancelled = start(1000);
    call('release', cancelled);
    assert(last.aborted);
    const timeout = start(1);
    await new Promise(resolve => setTimeout(resolve, 20));
    assert.equal(call('status', timeout), -1);
    call('release', timeout);
    assert.equal(runtime.httpRequests.size, 0);
  } finally {
    globalThis.fetch = fetchBefore;
  }
}

// --- RG11 renderable, mip0 layer views, and opt-in direct ImageBitmap upload ---
{
  // 1. rg11b10ufloat-renderable without texture-formats-tier1
  const navBefore = Object.getOwnPropertyDescriptor(globalThis, 'navigator');
  const created = [];
  const requested = [];
  const testDevice = {
    lost: new Promise(() => {}),
    features: new Set(['rg11b10ufloat-renderable']),
    limits: { maxStorageBuffersPerShaderStage: 8, maxBindingsPerBindGroup: 1000 },
    queue: { writeBuffer() {}, writeTexture() {}, submit() {} },
    createTexture(desc) {
      created.push(desc);
      return { desc, createView(v) { return { v }; }, destroy() {} };
    },
  };
  try {
    Object.defineProperty(globalThis, 'navigator', {
      configurable: true,
      value: {
        gpu: {
          async requestAdapter() {
            return {
              features: new Set(['rg11b10ufloat-renderable']),
              async requestDevice(opts) { requested.push(opts); return testDevice; },
            };
          },
          getPreferredCanvasFormat() { return 'bgra8unorm'; },
        },
      },
    });
    const rt = new NSBrowserRuntime(canvas);
    assert.equal(await rt.initializeGPU(), true);
    assert.equal(rt.rg11Storage, false);
    assert.equal(rt.rg11Renderable, true);
    assert.deepEqual(requested[0].requiredFeatures, ['rg11b10ufloat-renderable']);
    assert.equal(rt.formatFor(30), 'rg11b10ufloat');
    rt.memory = new WebAssembly.Memory({ initial: 1 });
    rt.instance = { exports: { __ns_alloc: () => 256 } };
    const lbl = rt.writeString('hdr-target');
    const id = rt.gpu('gpu_texture_create', [64, 64, 1, 30, 0, 3, 0, lbl]);
    assert(id > 0);
    assert.equal(created[0].format, 'rg11b10ufloat');
    assert.equal(created[0].usage & GPUTextureUsage.STORAGE_BINDING, 0);
    const layerView = rt.textureLayerView(rt.texture(id), 0);
    assert.deepEqual(layerView.v, { dimension: '2d', baseMipLevel: 0, mipLevelCount: 1 });
  } finally {
    Object.defineProperty(globalThis, 'navigator', navBefore);
  }

  // 2. Opt-in directBitmapUpload uses copyExternalImageToTexture without RGBA readback
  const copied = [];
  let closed = false;
  const rt = new NSBrowserRuntime(canvas);
  rt.directBitmapUpload = true;
  rt.memory = new WebAssembly.Memory({ initial: 1 });
  let bump = 512;
  rt.instance = { exports: { __ns_alloc(sz) { const p = bump; bump += Number(sz) + 16; return p; } } };
  rt.device = {
    queue: {
      copyExternalImageToTexture(src, dst, size) { copied.push({ src, dst, size }); },
      writeTexture() { throw new Error('unexpected writeTexture fallback'); },
    },
  };
  const fakeBitmap = { width: 4, height: 2, close() { closed = true; } };
  const fakeTex = { createView() { return {}; }, destroy() {} };
  const texId = rt.put('texture', { texture: fakeTex, width: 4, height: 2, depth: 1, kind: 0, format: 'rgba8unorm', mipCount: 1 });
  rt.decodedImages.set('assets/test.png', { width: 4, height: 2, bitmap: fakeBitmap, rgba: null });
  const imgPtr = rt.io('io_load_image', [rt.writeString('assets/test.png')]);
  const arrPtr = 2048;
  rt.view().setUint32(arrPtr, 4096, true);
  assert.equal(rt.io('io_image_copy_data', [imgPtr, arrPtr, 32]), 32);
  rt.gpu('gpu_texture_upload', [texId, 0, 0, arrPtr, 32]);
  rt.io('io_image_destroy', [imgPtr]);
  assert.equal(copied.length, 1);
  assert.equal(copied[0].src.source, fakeBitmap);
  assert.equal(copied[0].dst.texture, fakeTex);
  assert.deepEqual(copied[0].size, [4, 2]);
  assert.equal(closed, true);
}
