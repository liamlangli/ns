// End-to-end cover of the ui module on the wasm target: compile a project that
// drives the renderer, the widget layer, text metrics and the selectable-label
// helpers, then run the emitted module against lib/ns-wasm.js on a mocked
// canvas. Compiling proves the imports are accepted by the wasm validator;
// running proves the browser middleware implements them and reads every lib
// struct at the offsets the compiler emitted.
import assert from 'node:assert/strict';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { spawnSync } from 'node:child_process';

const ns = process.argv[2];
assert(ns, 'usage: node test/ns_wasm_ui_test.mjs /absolute/path/to/ns');

const root = fs.mkdtempSync(path.join(os.tmpdir(), 'ns-wasm-ui-'));
fs.writeFileSync(path.join(root, 'ns.mod'), `schema = "ns.mod/v1"
name = "wasm-ui"
version = "0.1.0"
type = "app"
target = "wasm"
source = "."
entry = "main.ns"
`);
fs.writeFileSync(path.join(root, 'main.ns'), `use view
use ui
use ui_icons

let v = view_create("Wasm ui", 480, 270)
let r = ui_renderer_create(v)
let w = ui_widgets_create(r)
let selection = ui_text_sel_create()
let slider_value: f64 = 0.25
let clicks = 0
let more_clicks = 0

fn icon_frame() i32 {
    let atlas = ui_icon_atlas_create(r)
    ui_begin_frame(r)
    ui_icon_draw(r, atlas, ui_icon_id("FolderOpen"), 20.0, 30.0, 18.0, 0xff123456)
    ui_icon_draw(r, atlas, UI_ICON_PLUS, 60.0, 30.0, 18.0, 0xff123456)
    ui_icon_draw(r, atlas, -1, 80.0, 30.0, 18.0, 0xffffffff)
    ui_flush(r, ui_clear_color())
    return atlas
}

fn invalid_mask() i32 {
    return ui_atlas_mask(r, [u8](3), 2, 2)
}

fn canvas_width() i32 { return ui_canvas_width(r) }
fn surface_height() i32 { return ui_surface_height(r) }

fn safe_left() f64 {
    let insets = ui_safe_area(r)
    return insets.left
}

fn layout_centered_x() f64 {
    let rect = ui_layout(0.0, 0.0, 100.0, 40.0, 20.0, 10.0, UI_ALIGN_CENTER_HORIZONTAL)
    return rect.x
}

fn surface_rect_y() f64 {
    let rect = ui_surface_rect(r)
    return rect.y
}

fn clipped_after_push() bool {
    ui_push_clip(r, 0.0, 0.0, 40.0, 40.0)
    let outside = ui_rect_clipped(r, 100.0, 100.0, 10.0, 10.0)
    ui_pop_clip(r)
    return outside
}

fn measure_width() f64 {
    let size = ui_measure_text(r, "widget", 14.0, UI_FONT_MONO)
    return size.w
}

fn caret_at(x: f64) i32 {
    return ui_text_index_at_x(r, "widget", 14.0, UI_FONT_MONO, x)
}

fn packed() u32 {
    return ui_pack_color("#204080")
}

fn packed_floats() u32 {
    return ui_pack_rgba_floats(1.0, 0.5, 0.25, 1.0)
}

// Ten mono cells wrapped into a five-cell column: two lines of line box.
fn wrapped_height() f64 {
    return ui_draw_text_wrapped(r, 0.0, 0.0, 40.0, "abcdefghij", 12.0, 0xffffffff, UI_FONT_MONO)
}

fn line_height() f64 {
    return ui_text_line_height(r, 12.0, UI_FONT_MONO)
}

fn v_center_y(y: f64, h: f64, px: f64, face: i32) f64 {
    return ui_text_v_center_y(r, y, h, px, face)
}

fn draw_frame() {
    ui_begin_frame(r)
    ui_fill_surface(r, ui_pack_color("#101418"))
    ui_fill_rect(r, 4.0, 5.0, 30.0, 20.0, ui_pack_color("#112233"), 0.0)
    ui_fill_gradient_rect(r, 40.0, 5.0, 30.0, 20.0, 0xff0000ff, 0xff00ff00, 0xffff0000, 0xffffffff)
    ui_fill_round_rect_per_corner(r, 8.0, 8.0, 40.0, 20.0, 4.0, 4.0, 0.0, 0.0, 0xff334455, 0.0)
    ui_fill_triangle(r, 0.0, 0.0, 10.0, 0.0, 0.0, 10.0, 0xff00ff00, 0.0)
    ui_fill_arc(r, 40.0, 40.0, 12.0, 3.0, 0.0, 1.5, 0xffff0000, 0.0)
    ui_fill_ring_sector(r, 40.0, 40.0, 10.0, 14.0, 0.1, 1.5, 0xffff0000)
    ui_stroke_circle(r, 60.0, 60.0, 8.0, 2.0, 0xff0000ff, 0.0)
    ui_draw_text(r, 8.0, 9.0, "native UI", 14.0, 0xffffffff, UI_FONT_MONO)
    ui_draw_text_scaled(r, 8.0, 20.0, "scaled UI", 14.0, 0xffffffff, UI_FONT_MONO, 0.8, 0.4)
    let used = ui_draw_text_wrapped(r, 8.0, 40.0, 60.0, "wrap this label across lines", 12.0, 0xffffffff, UI_FONT_MAIN)
    ui_draw_text_vertical(r, 200.0, 20.0, "天行健", 16.0, 0xffffffff, UI_FONT_MAIN)
    ui_draw_text_arc(r, 120.0, 120.0, 30.0, 0.0, "arc", 12.0, 0xffffffff, UI_FONT_MAIN)
    ui_draw_text_sel(r, 8.0, 90.0, 18.0, "selectable", 12.0, 0xffffffff, UI_FONT_MAIN, selection, 0, 0xff3355ff)
    if used > 0.0 {
        ui_stroke_line(r, 0.0, used, 10.0, used, 1.0, 0xffffffff, 0.0)
    }
    let batch = ui_rect_batch_create(r)
    ui_rect_batch_begin(r, batch)
    ui_rect_batch_add(r, batch, 0.0, 0.0, 4.0, 4.0, 0xffffffff)
    ui_rect_batch_end(r, batch)
    ui_rect_batch_draw_at(r, batch, 12.0, 12.0)
    ui_rect_batch_destroy(r, batch)
    let glyphs = ui_rect_batch_create(r)
    ui_rect_batch_begin(r, glyphs)
    ui_rect_batch_add_text(r, glyphs, 0.0, 0.0, "batched", 12.0, 0xffffffff, UI_FONT_MONO)
    ui_rect_batch_end(r, glyphs)
    ui_rect_batch_draw_scaled(r, glyphs, 20.0, 140.0, 0.5)
    ui_rect_batch_draw_range(r, glyphs, 0, ui_rect_batch_vertex_count(r, glyphs), 20.0, 150.0, 0.5, 0.4)
    ui_rect_batch_destroy(r, glyphs)
    ui_flush(r, ui_clear_color())
}

fn feather_frame() {
    ui_begin_frame(r)
    ui_fill_round_rect(r, 10.0, 12.0, 48.0, 20.0, 8.0, 0x80334455, 6.0)
    ui_fill_round_rect_per_corner(r, 10.0, 42.0, 48.0, 12.0, 4.0, 5.0, 0.0, 6.0, 0x80334455, 10.0)
    ui_fill_round_rect(r, 10.0, 62.0, 48.0, 20.0, 4.0, 0xff334455, 0.8)
    ui_flush(r, ui_clear_color())
}

// A panel one unit in front of an identity camera, covering the middle half of
// the screen.
let panel_view_proj = [f32](16)

fn panel_frame() {
    for i in 0 to 16 { panel_view_proj[i] = 0.0 }
    panel_view_proj[0] = 1.0
    panel_view_proj[5] = 1.0
    panel_view_proj[10] = 1.0
    panel_view_proj[15] = 1.0
    ui_set_panel(r, panel_view_proj, 0.0, 0.0, -1.0, 1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.5, 0.5)
    ui_begin_frame(r)
    ui_fill_rect(r, 4.0, 5.0, 30.0, 20.0, 0xff112233, 0.0)
    ui_flush(r, ui_clear_color())
}

fn panel_touch(z: f64) ui_panel_touch {
    return ui_panel_touch_update(r, 0, true, 0.25, 0.0, z)
}

fn panel_touch_x(z: f64) f64 { return panel_touch(z).x }
fn panel_touch_pressed(z: f64) bool { return panel_touch(z).pressed }
fn panel_clear() { ui_clear_panel(r) }

fn ui_clear_color() ui_color_rgba {
    return ui_color_rgba { r: 0.1, g: 0.2, b: 0.3, a: 1.0 }
}

// What a ui overlay above a gpu scene flushes: nothing of its own behind the
// chrome, so the scene below stays visible.
fn overlay_frame() {
    ui_begin_frame(r)
    ui_flush(r, ui_overlay_clear_color())
}

fn ui_overlay_clear_color() ui_color_rgba {
    return ui_color_rgba { r: 0.0, g: 0.0, b: 0.0, a: 0.0 }
}

fn widget_frame() {
    ui_widgets_begin_view(w, ui_theme_empty(), v, false)
    if ui_button(w, "ok", 10.0, 10.0, 80.0, 24.0, "OK", false) {
        clicks = clicks + 1
    }
    // A second button, drawn after the first, which is the one a panel of
    // several would have lost every click to.
    if ui_button(w, "more", 100.0, 10.0, 80.0, 24.0, "More", false) {
        more_clicks = more_clicks + 1
    }
    slider_value = ui_slider(w, "amount", 10.0, 60.0, 100.0, 20.0, slider_value, 0.0, 1.0, true)
    let hit = ui_hit_region(w, 0.0, 0.0, 200.0, 200.0)
    if hit.hovered {
        clicks = clicks + 0
    }
    ui_widgets_end_frame(w)
}

fn widget_mouse_x() f64 { return ui_widgets_mouse_x(w) }
fn click_count() i32 { return clicks }
fn more_click_count() i32 { return more_clicks }
fn slider_now() f64 { return slider_value }

fn select_range(begin_x: f64, end_x: f64) i32 {
    ui_text_sel_interact(r, selection, 0, "selectable", 0.0, 0.0, 200.0, 20.0, 12.0, UI_FONT_MAIN, begin_x, 10.0, true, true, false)
    ui_text_sel_interact(r, selection, 0, "selectable", 0.0, 0.0, 200.0, 20.0, 12.0, UI_FONT_MAIN, end_x, 10.0, false, true, true)
    return ui_text_sel_hi(selection) - ui_text_sel_lo(selection)
}

fn selected_text() str {
    return ui_text_sel_slice("selectable", selection)
}

fn main() {
    view_run(v)
}
`);

const build = spawnSync(ns, ['build', root], { encoding: 'utf8' });
assert.strictEqual(build.status, 0, `ui wasm build failed:\n${build.stdout}${build.stderr}`);

const wasm = fs.readFileSync(path.join(root, 'bin', 'wasm-ui.wasm'));
assert(WebAssembly.validate(wasm));

// Every ui import the program uses must be a real browser entry point, not a
// name the emitter accepted and the middleware throws on.
const module = new WebAssembly.Module(wasm);
const uiImports = WebAssembly.Module.imports(module).filter(item => item.module === 'ui').map(item => item.name);
assert(uiImports.length > 30, `expected the ui surface to be imported, got ${uiImports.length}`);

const source = fs.readFileSync(path.join(root, 'bin', 'ns-wasm.js'), 'utf8');
assert(!source.includes('graphicsPipeline'), 'UI-only bundle should not include GPU pipeline code');
const { NSBrowserRuntime } = await import(`data:text/javascript;base64,${Buffer.from(source).toString('base64')}`);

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

// Real .nsfont loading: both FONT_MAIN and FONT_MONO come from one fetch and one MSDF-RC decode.
const nsfontPath = path.resolve(path.dirname(new URL(import.meta.url).pathname), '../lib/assets/latin_mono.nsfont');
const nsfontBytes = new Uint8Array(fs.readFileSync(nsfontPath));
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

fs.rmSync(root, { recursive: true, force: true });
console.log('PASS: the ui module compiles to wasm and runs on the browser middleware (renderer, widgets, text metrics, selection).');
