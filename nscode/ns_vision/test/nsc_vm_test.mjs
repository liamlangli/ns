import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join, resolve } from 'node:path';
import { createNscRunner, isNscBytes } from '../assets/nsc_vm.js';

const nsBin = process.env.NS_BIN || resolve('../../bin/ns');
const dir = mkdtempSync(join(tmpdir(), 'ns_vm_test_'));

function compileNsc(name, source) {
  const srcPath = join(dir, `${name}.ns`);
  const outPath = join(dir, `${name}.nsc`);
  writeFileSync(srcPath, source, 'utf8');
  execFileSync(nsBin, ['build', '--cpu', srcPath, '-o', outPath], { stdio: 'pipe' });
  const bytes = new Uint8Array(readFileSync(outPath));
  assert.ok(isNscBytes(bytes), `${name}.nsc should have valid NSCPU header`);
  return bytes;
}

try {
  // 1. Core language: arithmetic, floats, loops, arrays, strings, dict, struct, print, return code.
  const coreBytes = compileNsc('core', `
use std
struct pair { a: i32, b: i32 }
fn add_pair(p: pair) i32 { return p.a + p.b }
fn main() i32 {
    let arr = [i32](4)
    let sum = 0
    for i in 0 to 4 {
        arr[i] = (i + 1) * 10
        sum = sum + arr[i]
    }
    let m = [str: i32](8)
    m["ans"] = add_pair(pair { 20, 22 })
    let s = \`sum={sum} ans={m["ans"]}\`
    let f = sqrt(16.0)
    print(\`{s} sqrt={f as i32}\\n\`)
    return 7
}
`);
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
  const uiBytes = compileNsc('ui_app', `
use std
use view
use ui
let g_clicks = 0
fn main() {
    let v = view_create("Counter", 400, 300)
    let r = ui_renderer_create(v)
    v.on_frame({ fv in
        if fv.mouse_pressed { g_clicks = g_clicks + 1 }
        ui_begin_frame(r)
        ui_fill_round_rect(r, 10.0, 10.0, 120.0, 40.0, 4.0, 0xff202020, 0.0)
        ui_draw_text(r, 20.0, 20.0, \`clicks={g_clicks}\`, 14.0, 0xffeeeeee, UI_FONT_MAIN)
        ui_flush(r, ui_color_rgba { 0.071, 0.071, 0.071, 1.0 })
        view_input_reset(fv)
    })
    view_run(v)
}
`);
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
  const faultBytes = compileNsc('fault', `
fn main() {
    assert false
}
`);
  const fault = createNscRunner(faultBytes);
  assert.equal(fault.start(), 'fault');
  assert.match(fault.error, /assertion failed/);

  // 4. Real bundled demo/index.ns compiled to demo.nsc: overview + Canvas tab + ripple.
  const demoSrcCopy = join(dir, 'demo_index.ns');
  writeFileSync(demoSrcCopy, readFileSync(resolve('demo/index.ns')));
  const demoNscPath = join(dir, 'demo.nsc');
  execFileSync(nsBin, ['build', '--cpu', demoSrcCopy, '-o', demoNscPath], { stdio: 'pipe' });
  const demoBytes = new Uint8Array(readFileSync(demoNscPath));
  assert.ok(isNscBytes(demoBytes), 'demo.nsc should have valid NSCPU header');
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

  console.log('PASS: nsc_vm core execution, interactive view+ui Canvas2D, real demo.nsc, and fault handling.');
} finally {
  rmSync(dir, { recursive: true, force: true });
}
