import assert from '/assert.js';
import { createNscRunner, isNscBytes } from './nsc_vm_runtime.js';

async function image(name) {
  const bytes = new Uint8Array(await (await fetch(name + '.nsc')).arrayBuffer());
  assert.ok(isNscBytes(bytes), name + ' has invalid NSCPU header');
  return bytes;
}

// 1. Core language: arithmetic, floats, loops, arrays, strings, dict, struct, print, return code.
const coreBytes = await image('core');
const core = createNscRunner(coreBytes);
assert.equal(core.start(), 'exited', core.error);
assert.equal(core.exitStatus, 7);
assert.equal(core.consoleText, 'sum=100 ans=42 sqrt=4\n');

// 2. Interactive view + ui (Canvas 2D) lifecycle + pointer click.
const ops = [];
const mockCtx = {
  font: '', fillStyle: '', strokeStyle: '', lineWidth: 1, textBaseline: 'top',
  save() {}, restore() {}, setTransform() {}, beginPath() {}, rect() {}, clip() {},
  roundRect() {}, moveTo() {}, lineTo() {}, quadraticCurveTo() {}, arc() {},
  fill() { ops.push(['fill', this.fillStyle]); },
  stroke() { ops.push(['stroke', this.strokeStyle]); },
  fillRect(x, y, w, h) { ops.push(['fillRect', x, y, w, h]); },
  strokeRect() {},
  fillText(t, x, y) { ops.push(['text', t, x, y]); },
  measureText(t) { return { width: t.length * 8 }; },
};
const mockCanvas = { width: 400, height: 300, getContext: () => mockCtx };
const uiBytes = await image('ui_app');
const ui = createNscRunner(uiBytes, { canvas: mockCanvas, width: 400, height: 300 });
assert.equal(ui.start(), 'running', ui.error);
assert.equal(ui.title, 'Counter');
assert.equal(ui.stepFrame(1.0), true);
assert.ok(ops.some(o => o[0] === 'text' && o[1] === 'clicks=0'));
ops.length = 0;
ui.setPointer(50, 30, true, true, false);
assert.equal(ui.stepFrame(1.016), true);
assert.ok(ops.some(o => o[0] === 'text' && o[1] === 'clicks=1'));
ui.dispose();
assert.equal(ui.state, 'idle');

// 3. Assertion fault handling.
const faultBytes = await image('fault');
const fault = createNscRunner(faultBytes);
assert.equal(fault.start(), 'fault');
assert.match(fault.error, /assertion failed/);

// 4. Real bundled demo/index.ns compiled to demo.nsc: overview + Canvas tab + ripple.
const demoBytes = await image('demo');
const demoCanvas = { width: 820, height: 600, getContext: () => mockCtx };
const demo = createNscRunner(demoBytes, { canvas: demoCanvas, width: 820, height: 600 });
ops.length = 0;
assert.equal(demo.start(), 'running', demo.error);
assert.equal(demo.title, 'ns_vision demo');
assert.equal(demo.stepFrame(1.0), true, demo.error);
assert.ok(ops.some(o => o[0] === 'text' && o[1] === 'ns_vision .nsc demo'), 'Expected demo header text.');
// Click "Canvas" tab button: x0 = (820 - 720)/2 = 50, tab_y = 24 + 94 = 118, Canvas btn x = 50 + 96 + 8 = 154..250.
ops.length = 0;
demo.setPointer(190, 130, true, true, false);
assert.equal(demo.stepFrame(1.016), true, demo.error);
demo.setPointer(190, 130, false, false, true);
assert.equal(demo.stepFrame(1.032), true, demo.error);
// Click inside Canvas tab to spawn a ripple.
ops.length = 0;
demo.setPointer(400, 320, true, true, false);
assert.equal(demo.stepFrame(1.048), true, demo.error);
assert.ok(ops.some(o => o[0] === 'stroke'), 'Expected Canvas tab polyline/circle strokes.');
demo.dispose();
assert.equal(demo.state, 'idle');
