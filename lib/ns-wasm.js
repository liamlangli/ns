// Nano Script browser middleware. This file is copied beside project Wasm
// artifacts by `ns build` and intentionally has no package/runtime dependency.

const textDecoder = new TextDecoder();
const textEncoder = new TextEncoder();
const UNARY_MATH = {
  sin: Math.sin, cos: Math.cos, tan: Math.tan, asin: Math.asin,
  acos: Math.acos, atan: Math.atan, sqrt: Math.sqrt, floor: Math.floor,
  ceil: Math.ceil, round: Math.round, exp: Math.exp, exp2: x => Math.pow(2, x), log: Math.log, log2: Math.log2,
};

// Generated sources are valid on the baseline WGSL profile. Only specialize
// the marked internal decoder when the device enabled native f16 types.
export function specializeComputeSource(source, nativeF16) {
  const portable = "unpack2x16float(word)[lane]; // ns optional shader-f16";
  if (!nativeF16 || !source.includes(portable)) return source;
  return "enable f16;\n" + source.replace(portable, "f32(bitcast<vec2<f16>>(word)[lane]);");
}

function align(value, n) { return Math.ceil(value / n) * n; }

// Pixel-format layout, as lib/src/gpu.c lays it out (gpu_pixel_format, by
// its value): bytes per pixel, 0 for block-compressed formats; bytes in one
// 4x4 block of those; bytes in a row of `width` pixels; and rows of texel
// data in `height` pixel rows (one per block row). PVRTC keeps its own
// footprint. Without a device the wasm runtime has no depth-stencil format
// of its own and takes the Vulkan size.
function pixelFormatSize(format) {
  if (format >= 2 && format <= 5) return 1;
  if ((format >= 6 && format <= 14) || format === 72) return 2;
  if ((format >= 15 && format <= 31) || format === 43 || format === 44) return 4;
  if (format >= 32 && format <= 39) return 8;
  if (format >= 40 && format <= 42) return 16;
  return 0;
}
function pixelFormatBlockSize(format) {
  if (format === 45 || format === 49 || format === 50 || (format >= 61 && format <= 63)) return 8;
  if ((format >= 46 && format <= 48) || (format >= 51 && format <= 56) || (format >= 64 && format <= 71)) return 16;
  return 0;
}
function pixelFormatRowBytes(format, width) {
  const block = pixelFormatBlockSize(format);
  if (block > 0) {
    const footprint = format === 70 || format === 71 ? 6 : 4;
    return Math.max(Math.ceil(width / footprint) * block, block);
  }
  if (format === 58 || format === 60) return Math.floor(Math.max(width, 8) * 4 / 8);
  if (format === 57 || format === 59) return Math.floor(Math.max(width, 16) * 2 / 8);
  return pixelFormatSize(format) * width;
}
function pixelFormatRowCount(format, height) {
  if (format === 70 || format === 71) return Math.ceil(height / 6);
  if (pixelFormatBlockSize(format) > 0) return Math.floor((height + 3) / 4);
  if (format >= 57 && format <= 60) return Math.floor((Math.max(height, 8) + 7) / 8) * 8;
  return height;
}

// Bindings 0...6 are reserved by the portable shader prelude for textures,
// samplers and root uniforms. Storage slots start after that range.
const STORAGE_BINDING_BASE = 7;

// The root block src/ns_shader.c declares in generated WGSL, in bytes. WebGPU
// refuses a uniform binding smaller than the block the shader declares, and a
// pass may upload fewer words than that - the shader only reads the ones it
// wrote - so a root allocation is reserved and bound at the full block size and
// the upload fills its front. Keep this in step with
// NS_SHADER_ROOT_BLOCK_VEC4S.
const ROOT_BLOCK_BYTES = 256 * 16;
// gpu_compare_func order; COMPARE_AUTO (0) is always.
const COMPARE_FUNCTIONS = ["always", "never", "less", "equal", "less-equal", "greater", "not-equal", "greater-equal", "always"];
const SCREEN_DEPTH_STENCIL_FORMAT = "depth24plus-stencil8";
// Transient storage uses a fixed ring. Root uniforms use reusable pages so a
// frame can bind more roots as its draw count grows.
const FRAME_RING_BYTES = 4 * 1024 * 1024;
const ROOT_PAGE_BYTES = 128 * 1024;

// The wasm32 struct layout a browser target compiles to: fields are laid out in
// declaration order, each aligned to its own size capped at four bytes. Strings,
// arrays and function values are four-byte handles, an `any` handle takes eight,
// a bool takes a four-byte slot, and f64 keeps its eight-byte payload at
// four-byte alignment. `ns build` gives lib structs this same layout rather than
// the C layout of the host that compiled the bundle, because nothing allocates
// them natively here (see ns_ssa_native_struct).

// lib/view.ns::view.
const VIEW = Object.freeze({
  size: 172, title: 0, width: 4, height: 8, framebufferWidth: 12,
  framebufferHeight: 16, mouseX: 20, mouseY: 28, scrollX: 36, scrollY: 44,
  mouseDown: 52, mousePressed: 56, mouseReleased: 60,
  rightDown: 64, rightPressed: 68, rightReleased: 72,
  middleDown: 76, middlePressed: 80, middleReleased: 84,
  displayRatio: 88, uiScale: 96,
  safeAreaTop: 104, safeAreaRight: 112, safeAreaBottom: 120, safeAreaLeft: 128,
  nativeWindow: 136, gpuDevice: 144,
  captureRequired: 152, captureStarted: 156,
});

// lib/ui.ns::ui_rect, and ui_color_rgba with the same four f64 fields.
const UI_RECT = Object.freeze({ x: 0, y: 8, w: 16, h: 24, size: 32 });
// lib/ui.ns::ui_insets, four logical-point margins.
const UI_INSETS = Object.freeze({ top: 0, right: 8, bottom: 16, left: 24, size: 32 });
// lib/ui.ns::ui_text_size and ui_hit.
const UI_TEXT_SIZE = Object.freeze({ w: 0, h: 8, size: 16 });
const UI_HIT = Object.freeze({ hovered: 0, pressed: 4, size: 8 });
const UI_PANEL_TOUCH = Object.freeze({
  x: 0, y: 8, depth: 16, inside: 24, hover: 28, down: 32, pressed: 36, released: 40, size: 48,
});
// lib/src/ui.c UI_PANEL_*: hover reach and release margin as fractions of the
// panel's smaller half extent, and how far past an edge a press may slide.
const UI_PANEL_HOVER_RANGE = 0.5;
const UI_PANEL_RELEASE_MARGIN = 0.04;
const UI_PANEL_DRAG_SLACK = 1.25;
// lib/ui.ns::ui_text_sel, the shared selection of read-only labels.
const UI_TEXT_SEL = Object.freeze({ active: 0, anchor: 4, head: 8, dragging: 12, size: 16 });
// An opaque handle struct: ui_renderer, ui_widgets, ui_theme.
const UI_HANDLE_SIZE = 8;
// lib/ui.ns::ui_input, the per-frame pointer and keyboard snapshot.
const UI_INPUT = Object.freeze({
  mouseX: 0, mouseY: 8, mouseDown: 16, mousePressed: 20, mouseReleased: 24,
  mouseMiddleDown: 28, mouseRightPressed: 32, mouseRightDown: 36,
  panDx: 40, panDy: 48, zoomFactor: 56, wheelY: 64,
  typedText: 72, imeComposition: 76,
  keyBackspace: 80, keyDelete: 84, keyEnter: 88, keyEscape: 92,
  keyLeft: 96, keyRight: 100, keyUp: 104, keyDown: 108,
  keyHome: 112, keyEnd: 116, keyPageUp: 120, keyPageDown: 124,
  keyA: 128, keyC: 132, shift: 136, ctrl: 140, meta: 144, alt: 148,
  gizmoManipulating: 152, size: 156,
});
// Texture ids 0..2 are the white and font textures a renderer reserves;
// application atlases start after them.
const UI_FIRST_ATLAS = 3;

// Ratios of the px size for non-bitmap UI text: all non-bitmap faces align
// their visual midpoint (cap/ideograph center) to UI_CANONICAL_MIDDLE * px,
// matching lib/src/ui.c. Browser text draws using system/page font stacks
// whose top-to-ink offset differs across sans, mono, and CJK faces, so
// paintUICommand shifts each face from its measured center to UI_CANONICAL_MIDDLE.
const UI_CANONICAL_MIDDLE = 0.56;
const UI_FONT_MAIN_METRICS = Object.freeze({
  line: 50 / 42, capCenter: UI_CANONICAL_MIDDLE,
  stack: 'Lato, -apple-system, "Segoe UI", Roboto, Helvetica, Arial, sans-serif',
});
const UI_FONT_MONO_METRICS = Object.freeze({
  line: 55 / 42, capCenter: UI_CANONICAL_MIDDLE,
  stack: "ui-monospace, SFMono-Regular, Menlo, Consolas, monospace",
});

const VIEW_INPUT_EVENT_SIZE = 84;
const VIEW_GESTURE_SIZE = 56;

// A wheel event carries its travel in one of three units. Only the pixel mode
// matches what the native backends publish, so the other two are converted:
// one line is a text row, and one page is the canvas the wheel scrolled over.
const VIEW_WHEEL_LINE_PIXELS = 16;
const VIEW_WHEEL_PAGE_PIXELS = 800;
// A trackpad pinch reaches a page as a ctrl-held wheel rather than as a gesture
// of its own. This is the pixel travel that doubles the zoom factor, which is
// the browser convention every map view uses.
const VIEW_WHEEL_PINCH_PIXELS = 100;

// WebGPU dispatches whole workgroups. Resolve the literal size of the selected
// WGSL entry so the public API can take a logical invocation extent.
function computeWorkgroupSize(source, entry) {
  let uncommented = "", start = 0, depth = 0;
  for (let i = 0; i < source.length - 1; i++) {
    const a = source[i], b = source[i + 1];
    if (a === "/" && b === "*") {
      if (depth === 0) uncommented += source.slice(start, i) + " ";
      depth++;
      i++;
    } else if (depth > 0 && a === "*" && b === "/") {
      depth--;
      i++;
      if (depth === 0) start = i + 1;
    } else if (depth === 0 && a === "/" && b === "/") {
      uncommented += source.slice(start, i) + " ";
      i += 2;
      while (i < source.length && source[i] !== "\n" && source[i] !== "\r") i++;
      start = i;
    }
  }
  if (depth === 0) uncommented += source.slice(start);
  const declarations = /((?:@\w+(?:\s*\([^()]*\))?\s*)+)fn\s+([\p{ID_Start}_][\p{ID_Continue}]*)\s*\(/gu;
  for (const [, attributes, name] of uncommented.matchAll(declarations)) {
    if (name !== entry) continue;
    const size = attributes.match(/@workgroup_size\s*\(([^()]*)\)/)?.[1];
    if (!size) return null;
    const axes = size.trim().replace(/,$/, "").split(",").map(axis => axis.trim());
    if (axes.length > 3 || axes.some(axis => !/^(?:0[xX][\da-fA-F]+|\d+)[iu]?$/.test(axis))) return null;
    const values = axes.map(axis => Number(axis.replace(/[iu]$/, "")));
    if (values.some(value => value <= 0 || value > 0xffffffff)) return null;
    return [values[0], values[1] ?? 1, values[2] ?? 1];
  }
  return null;
}

// WebGPU backend for the built-in UI command stream. The UI surface is retained
// independently of the scene, so an unchanged scene never needs a new pass.
const GPU_UI_SOURCE = /* wgsl */ `
struct Item {
  box: vec4f,
  clip: vec4f,
  shape: vec4f,
  uv: vec4f,
  colors: vec4u,
  style: vec4f,
}
struct Vertex {
  @builtin(position) position: vec4f,
  @location(0) point: vec2f,
  @location(1) color: vec4f,
  @location(2) @interpolate(flat) index: u32,
  @location(3) uv: vec2f,
}
@group(0) @binding(0) var<uniform> viewport: vec4f;
@group(0) @binding(1) var<storage, read> items: array<Item>;
@group(1) @binding(0) var atlas: texture_2d<f32>;
@group(1) @binding(1) var linearSampler: sampler;

@vertex fn ui_vertex(@builtin(vertex_index) vertex: u32, @builtin(instance_index) index: u32) -> Vertex {
  let item = items[index];
  let corners = array<vec2f, 6>(vec2f(0,0), vec2f(1,0), vec2f(1,1), vec2f(0,0), vec2f(1,1), vec2f(0,1));
  let unit = corners[vertex];
  let pad = item.style.w;
  let point = item.box.xy - vec2f(pad) + unit * (item.box.zw + vec2f(2 * pad));
  var out: Vertex;
  out.index = index;
  out.color = unpack4x8unorm(item.colors.x);
  out.uv = item.uv.xy + unit * item.uv.zw;
  out.point = point;
  if item.style.x == 5 {
    let corner = min(vertex, 2u);
    let points = array<vec2f, 3>(item.box.xy, item.box.zw, item.shape.xy);
    out.point = points[corner];
    out.color = unpack4x8unorm(item.colors[corner]);
  }
  out.position = vec4f(out.point / viewport.xy * vec2f(2, -2) + vec2f(-1, 1), 0, 1);
  return out;
}

@fragment fn ui_fragment(in: Vertex) -> @location(0) vec4f {
  let item = items[in.index];
  var color = in.color;
  let kind = item.style.x;
  if any(in.point < item.clip.xy) || any(in.point >= item.clip.zw) { discard; }
  if kind == 1 || kind == 2 {
    let half = item.box.zw * 0.5;
    let p = in.point - item.box.xy - half;
    var radius = select(item.shape.x, item.shape.y, p.x > 0);
    if p.y > 0 { radius = select(item.shape.w, item.shape.z, p.x > 0); }
    radius = min(radius, min(half.x, half.y));
    let q = abs(p) - half + radius;
    var distance = length(max(q, vec2f(0))) + min(max(q.x, q.y), 0) - radius;
    if kind == 2 { distance = abs(distance) - item.style.y * 0.5; }
    let aa = max(item.style.z * 0.5, 0.5 / viewport.z);
    color.a *= 1 - smoothstep(-aa, aa, distance);
  } else if kind == 3 {
    let segment = item.shape.zw - item.shape.xy;
    let rel = in.point - item.shape.xy;
    let t = clamp(dot(rel, segment) / max(dot(segment, segment), 0.0001), 0, 1);
    let distance = length(rel - t * segment) - item.style.y * 0.5;
    let aa = max(item.style.z * 0.5, 0.5 / viewport.z);
    color.a *= 1 - smoothstep(-aa, aa, distance);
  } else if kind == 4 {
    color *= textureSampleLevel(atlas, linearSampler, in.uv, 0);
  } else if kind == 6 {
    let sample = textureSampleLevel(atlas, linearSampler, in.uv, 0);
    let msdf = max(min(sample.r, sample.g), min(max(sample.r, sample.g), sample.b));
    let ratio = abs(item.uv.zw) * vec2f(textureDimensions(atlas)) / (item.box.zw * viewport.z);
    let aa = clamp(max(ratio.x, ratio.y) * 0.125, 0.015, 0.25);
    color.a *= smoothstep(0.5 - aa, 0.5 + aa, msdf);
  } else if kind == 7 {
    let s = (in.point - item.box.xy) / item.box.zw;
    color = mix(unpack4x8unorm(item.colors.x), unpack4x8unorm(item.colors.y), select(s.x, s.y, item.style.y != 0));
  } else if kind == 8 {
    color.a *= textureSampleLevel(atlas, linearSampler, in.uv, 0).r;
  }
  return vec4f(color.rgb * color.a, color.a);
}
`;

class NSWebGPUUI {
  constructor(runtime, canvas, context) {
    this.runtime = runtime;
    this.canvas = canvas;
    this.context = context;
    this.device = runtime.device;
    this.format = runtime.format;
    this.context.configure({ device: this.device, format: this.format, alphaMode: "premultiplied" });
    const module = this.device.createShaderModule({ label: "Nano Script UI shaders", code: GPU_UI_SOURCE });
    const blend = { srcFactor: "one", dstFactor: "one-minus-src-alpha", operation: "add" };
    this.pipeline = this.device.createRenderPipeline({
      label: "Nano Script UI pipeline", layout: "auto",
      vertex: { module, entryPoint: "ui_vertex" },
      fragment: { module, entryPoint: "ui_fragment", targets: [{ format: this.format, blend: { color: blend, alpha: blend } }] },
    });
    this.sampler = this.device.createSampler({ magFilter: "linear", minFilter: "linear" });
    this.usage = GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST | GPUTextureUsage.RENDER_ATTACHMENT;
    this.white = this.device.createTexture({ label: "Nano Script UI solid color texture", size: [1, 1], format: "rgba8unorm", usage: this.usage });
    this.device.queue.writeTexture({ texture: this.white }, new Uint8Array([255, 255, 255, 255]), {}, [1, 1]);
    this.textureGroups = new WeakMap();
    this.images = new WeakMap();
    this.frames = [[], [], []];
    this.data = new Float32Array(24 * 256);
    this.colors = new Uint32Array(this.data.buffer);
    this.fonts = new Map();
    this.runs = [];
  }

  async loadFonts(paths) {
    await Promise.all(Object.entries(paths).map(async ([type, [metricsPath, imagePath, face]]) => {
      const image = new Image();
      image.src = imagePath;
      const response = await fetch(metricsPath);
      if (!response.ok) throw new Error(`Could not load Nano Script UI font: ${metricsPath}`);
      const metrics = await response.json();
      await image.decode();
      const atlas = this.imageAtlas(image);
      if (face === "bitmap") {
        const glyphs = new Map(Object.entries(metrics).map(([id, [sx, sy, w, h]]) =>
          [Number(id), { w, h, x: 0, y: 0, advance: 10, sx, sy }]));
        this.fonts.set(Number(type), { glyphs, size: 10, line: 1.2, center: 0.5, atlas, bitmap: true });
        return;
      }
      const font = face ? metrics.fonts[face] : metrics;
      const glyphs = new Map(font.chars.map(([id,w,h,x,y,advance,sx,sy]) => [id, {w,h,x,y,advance,sx,sy}]));
      const cap = glyphs.get(Number(type) === 2 ? 0x4e2d : 72);
      const center = cap ? (cap.y + cap.h * 0.5) / font.size : 0.6;
      this.fonts.set(Number(type), { glyphs, size: font.size, line: Math.max(1.15, font.line_height / font.size), center, atlas });
    }));
  }

  font(type) { return this.fonts.get(Number(type)) || this.fonts.get(0) || this.fonts.get(1); }

  glyph(font, char) {
    const code = char.codePointAt(0);
    const substitute = ({ 0x2022: 0xb7, 0x300c: 91, 0x300d: 93, 0x2039: 60, 0x203a: 62, 0x2019: 39, 0x201c: 34, 0x201d: 34 })[code] ?? code;
    const alternatives = [font, this.fonts.get(2), this.fonts.get(0), this.fonts.get(1), this.fonts.get(3)];
    for (const id of code === substitute ? [code] : [code, substitute]) {
      for (const face of alternatives) {
        const glyph = face?.glyphs.get(id);
        if (glyph) return [face, glyph];
      }
    }
    return [font, font.glyphs.get(63)];
  }

  textWidth(text, px, type) {
    const font = this.font(type);
    if (!font) return 0;
    let advance = 0;
    for (const char of text) {
      const [face, glyph] = this.glyph(font, char);
      advance += glyph ? glyph.advance / face.size : 0.55;
    }
    return advance * px;
  }

  imageAtlas(image) {
    if (!image) return null;
    const cached = this.images.get(image);
    if (cached) return cached;
    if (image.complete === false) return null;
    const width = image.naturalWidth || image.width;
    const height = image.naturalHeight || image.height;
    if (!width || !height) return null;
    const texture = this.device.createTexture({ label: "Nano Script UI image atlas", size: [width, height], format: "rgba8unorm", usage: this.usage });
    this.device.queue.copyExternalImageToTexture({ source: image }, { texture, premultipliedAlpha: false }, [width, height]);
    const atlas = { texture, width, height };
    this.images.set(image, atlas);
    return atlas;
  }

  item(box, clip, kind, color, { shape = [0,0,0,0], uv = [0,0,0,0], thickness = 0, feather = 0, pad = 0, texture = this.white } = {}) {
    const index = this.count++;
    const offset = index * 24;
    if (offset + 24 > this.data.length) {
      const next = new Float32Array(this.data.length * 2);
      new Uint32Array(next.buffer).set(this.colors);
      this.data = next;
      this.colors = new Uint32Array(next.buffer);
    }
    this.data.set(box, offset);
    this.data.set(clip, offset + 4);
    this.data.set(shape, offset + 8);
    this.data.set(uv, offset + 12);
    this.colors.set(Array.isArray(color) ? color : [color, 0, 0, 0], offset + 16);
    this.data.set([kind, thickness, feather, pad], offset + 20);
    const run = this.runs[this.runs.length - 1];
    if (run?.texture === texture) run.count++;
    else this.runs.push({ texture, first: index, count: 1 });
  }

  text(c, x, y, clip) {
    const font = this.font(c.fontType);
    if (!font) return;
    const sx = c.px * (c.scaleX ?? 1);
    const sy = c.px * (c.scaleY ?? 1);
    for (const char of c.text) {
      const [face, glyph] = this.glyph(font, char);
      if (!glyph) { x += sx * 0.55; continue; }
      const { w, h, sx: tx, sy: ty } = glyph;
      const { texture, width, height } = face.atlas;
      if (w > 0 && h > 0) {
        this.item([x + glyph.x * sx / face.size, y + (glyph.y / face.size - face.center + UI_CANONICAL_MIDDLE) * sy, w * sx / face.size, h * sy / face.size],
          clip, face.bitmap ? 8 : 6, c.color, { texture, uv: [tx / width, ty / height, w / width, h / height] });
      }
      x += glyph.advance * sx / face.size;
    }
  }

  command(c, insets) {
    const { left, top } = insets;
    const x = c.x + left, y = c.y + top;
    const clip = [c.clip.x + left, c.clip.y + top, c.clip.x + c.clip.w + left, c.clip.y + c.clip.h + top];
    const box = [x, y, c.w, c.h];
    switch (c.kind) {
      case "fillRect": this.item(box, clip, 0, c.color); break;
      case "fillRoundRect":
      case "strokeRect":
      case "strokeRoundRect": {
        if (c.w <= 0 || c.h <= 0) break;
        const radius = c.radius || 0;
        const thickness = c.thickness || 0;
        const feather = c.feather || 0;
        this.item(box, clip, thickness ? 2 : 1, c.color, {
          shape: Array.isArray(radius) ? radius : [radius,radius,radius,radius],
          thickness, feather, pad: Math.max(1, thickness * 0.5, feather * 0.5) + 1,
        });
        break;
      }
      case "fillCircle":
      case "strokeCircle": {
        const r = c.radius, thickness = c.thickness || 0;
        this.item([c.cx + left - r, c.cy + top - r, 2*r, 2*r], clip, thickness ? 2 : 1, c.color,
          { shape: [r,r,r,r], thickness, feather: c.feather || 0, pad: thickness * 0.5 + 1 });
        break;
      }
      case "strokeLine": {
        const x0 = c.x0 + left, y0 = c.y0 + top, x1 = c.x1 + left, y1 = c.y1 + top;
        this.item([Math.min(x0,x1), Math.min(y0,y1), Math.abs(x1-x0), Math.abs(y1-y0)], clip, 3, c.color,
          { shape: [x0,y0,x1,y1], thickness: c.thickness, feather: c.feather || 0, pad: c.thickness * 0.5 + 1 });
        break;
      }
      case "triangle":
        this.item([c.x0 + left, c.y0 + top, c.x1 + left, c.y1 + top], clip, 5,
          [...(c.colors || [c.color,c.color,c.color]),0], { shape: [c.x2+left,c.y2+top,0,0] });
        break;
      case "axialGradient":
        if (c.triangle) {
          const [x1,y1,x2,y2] = c.triangle;
          this.item([x,y,x1+left,y1+top], clip, 5, [c.first,c.first,c.last,0], { shape: [x2+left,y2+top,0,0] });
        } else {
          this.item(box, clip, 7, [c.first,c.last,0,0], { thickness: c.vertical ? 1 : 0 });
        }
        break;
      case "image": {
        const atlas = this.runtime.uiAtlases.get(c.atlas);
        const image = this.imageAtlas(atlas?.image);
        if (!image) break;
        const { texture, width, height } = image;
        const sw = c.sw || width, sh = c.sh || height;
        this.item(box, clip, 4, c.color, { texture, uv: [c.sx / width, c.sy / height, sw / width, sh / height] });
        break;
      }
      case "text": this.text(c, x, y, clip); break;
      default: throw new Error(`Unsupported Nano Script WebGPU UI command: ${c.kind}`);
    }
  }

  flush(renderer, pointer, clear) {
    const rt = this.runtime;
    this.count = 0;
    this.runs.length = 0;
    const insets = rt.uiInsets(pointer);
    for (const command of renderer.commands) this.command(command, insets);
    renderer.commands.length = 0;

    const frameIndex = rt.frameIndex;
    if (this.lastFrame !== frameIndex) { this.lastFrame = frameIndex; this.passIndex = 0; }
    const frames = this.frames[frameIndex % this.frames.length];
    const index = this.passIndex++;
    const length = Math.max(24, this.count * 24);
    const [width, height] = rt.uiSurfaceSize(pointer);
    let buffers = frames[index];
    if (!buffers || buffers.items.size < length * 4) {
      buffers?.items.destroy();
      const uniform = buffers?.uniform || this.device.createBuffer({ label: "Nano Script UI viewport", size: 16, usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST });
      const items = this.device.createBuffer({ label: "Nano Script UI per-frame geometry", size: this.data.byteLength, usage: GPUBufferUsage.STORAGE | GPUBufferUsage.COPY_DST });
      const bind = this.device.createBindGroup({ layout: this.pipeline.getBindGroupLayout(0), entries: [
        { binding: 0, resource: { buffer: uniform } }, { binding: 1, resource: { buffer: items } },
      ] });
      buffers = frames[index] = { uniform, items, bind };
    }
    if (this.count) {
      this.device.queue.writeBuffer(buffers.uniform, 0, new Float32Array([width, height, this.canvas.width / width, 0]));
      this.device.queue.writeBuffer(buffers.items, 0, this.data, 0, length);
    }
    const pass = rt.ensureEncoder().beginRenderPass({ label: "Nano Script UI", colorAttachments: [{
      view: this.context.getCurrentTexture().createView(), loadOp: "clear", storeOp: "store", clearValue: clear,
    }] });
    if (this.count) {
      pass.setPipeline(this.pipeline);
      pass.setBindGroup(0, buffers.bind);
      for (const run of this.runs) {
        let bind = this.textureGroups.get(run.texture);
        if (!bind) {
          bind = this.device.createBindGroup({ layout: this.pipeline.getBindGroupLayout(1), entries: [
            { binding: 0, resource: run.texture.createView() }, { binding: 1, resource: this.sampler },
          ] });
          this.textureGroups.set(run.texture, bind);
        }
        pass.setBindGroup(1, bind);
        pass.draw(6, run.count, 0, run.first);
      }
    }
    pass.end();
  }
}

class NSBrowserRuntime {
  constructor(canvas) {
    this.canvas = canvas;
    this.instance = null;
    this.memory = null;
    this.adapter = null;
    this.device = null;
    this.context = null;
    this.uiContext = null;
    // The canvas the ui module paints on. It is the application canvas itself
    // unless WebGPU already holds that one's context; see initializeCanvasUI.
    this.uiCanvas = null;
    // Whether the loaded module imports `gpu`, which decides what a device
    // request is asking about; see hasDevice.
    this.usesGPU = false;
    this.format = "rgba8unorm";
    this.configuredDevice = null;
    this.configuredFormat = "";
    this.resources = new Map();
    this.nextHandle = 1;
    this.commandEncoder = null;
    this.pass = null;
    this.boundPipeline = null;
    this.boundBindGroup = null;
    this.boundIndexBuf = null;
    this.boundIndexFmt = "";
    this.boundIndexOff = -1;
    this.currentShader = 0;
    this.currentState = 0;
    this.currentRoot = 0n;
    this.currentRootSize = 0;
    this.currentRootWords = new Float32Array(4);
    this.activeSampleCount = 1;
    this.defaultSampler = null;
    this.nearestSampler = null;
    this.shadowSampler = null;
    this.rg11Storage = false;
    this.gpuErrorLogged = false;
    this.frameBuffers = [];
    this.frameRootPages = [];
    this.frameIndex = 0;
    this.frameBindGroups = [new Map(), new Map(), new Map()];
    this.bindGroupLayouts = new WeakMap();
    this.pipelineIds = new WeakMap();
    this.nextPipelineId = 1;
    this.framedBuffers = new Map();
    this.shaders = new Map();
    this.currentMesh = 0;
    this.views = new Map();
    this.activeView = 0;
    this.viewEventsInstalled = false;
    this._viewBuf = null;
    this._view = null;
    this.lastClientW = -1;
    this.lastClientH = -1;
    this.lastDpr = -1;
    this.safeAreaDirty = true;
    this._storageSlotCount = -1;
    this.keysDown = new Set();
    this.keyPresses = new Map();
    this.clipboard = "";
    this.closed = false;
    this.uiRenderers = new Map();
    this.uiWidgetLayers = new Map();
    this.uiStatics = new Map();
    this.uiAtlases = new Map();
    this.nextUIAtlas = UI_FIRST_ATLAS;
    this.uiBatches = new Map();
    this.nextUIBatch = 1;
    this.bitmapFont = { glyphs: new Map(), atlases: [null, null], tinted: new Map(), loaded: false };
    this.virtualFiles = new Map();
    this.fileDescriptors = new Map();
    this.nextFileDescriptor = 1;
    this.scanEntries = [];
    this.predecodedGzip = [];
    this.decodedImages = new Map();
    this.decodedGLBImages = new Map();
    this.loadedImages = new Map();
    this.glbs = new Map();
    this.meshes = new Map();
    this.nextIOHandle = 1;
    this.audioContext = null;
    this.audioMasterGain = null;
    this.audioMasterVolume = 1;
    this.audioHandles = new Map();
    this.nextAudioHandle = 1;
    this.audioError = "";
    this.storageApp = "ns";
    this.storageError = "";
    this.storageValues = new Map();
    this.storageCache = new Map();
    this.canvas?.addEventListener?.("contextmenu", event => event.preventDefault?.());
    this.canvas?.addEventListener?.("pointerdown", () => this.unlockAudio());
  }

  view() {
    const buffer = this.memory.buffer;
    if (this._viewBuf !== buffer) {
      this._viewBuf = buffer;
      this._view = new DataView(buffer);
    }
    return this._view;
  }

  readString(pointer) {
    const p = Number(pointer) >>> 0;
    if (!p || !this.memory) return "";
    const view = this.view();
    const bytes = view.getUint32(p, true);
    const length = view.getUint32(p + 4, true);
    return textDecoder.decode(new Uint8Array(this.memory.buffer, bytes, length));
  }

  writeString(value, pinned = false) {
    const bytes = textEncoder.encode(String(value));
    const alloc = (pinned && this.instance.exports.__ns_alloc_pinned) || this.instance.exports.__ns_alloc;
    const descriptor = alloc(bytes.length + 8) >>> 0;
    const data = (descriptor + 8) >>> 0;
    new Uint8Array(this.memory.buffer, data, bytes.length).set(bytes);
    const view = this.view();
    view.setUint32(descriptor, data, true);
    view.setUint32(descriptor + 4, bytes.length, true);
    return descriptor;
  }

  allocStruct(size) {
    const alloc = this.instance.exports.__ns_alloc_pinned || this.instance.exports.__ns_alloc;
    const pointer = alloc(size) >>> 0;
    new Uint8Array(this.memory.buffer, pointer, size).fill(0);
    return pointer;
  }

  readBytes(descriptor, requested = 0) {
    const d = Number(descriptor) >>> 0;
    if (!d || !this.memory) return new Uint8Array();
    const view = this.view();
    const data = view.getUint32(d, true);
    const length = requested || view.getUint32(d + 4, true);
    return new Uint8Array(this.memory.buffer, data, length);
  }

  readF64Array(descriptor, count) {
    const d = Number(descriptor) >>> 0;
    if (!d || !this.memory || count <= 0) return [];
    const data = this.view().getUint32(d, true);
    return Array.from(new Float64Array(this.memory.buffer, data, Number(count)));
  }

  readF32Array(descriptor, count) {
    const d = Number(descriptor) >>> 0;
    if (!d || !this.memory || count <= 0) return [];
    const data = this.view().getUint32(d, true);
    return Array.from(new Float32Array(this.memory.buffer, data, Number(count)));
  }

  readI32Array(descriptor, count) {
    const d = Number(descriptor) >>> 0;
    if (!d || !this.memory || count <= 0) return [];
    const data = this.view().getUint32(d, true);
    return Array.from(new Int32Array(this.memory.buffer, data, Number(count)));
  }

  writeArray(descriptor, values, kind = "u8", capacity = values.length) {
    const d = Number(descriptor) >>> 0;
    if (!d || !this.memory) return 0;
    const pointer = this.view().getUint32(d, true);
    const count = Math.min(Number(capacity), values.length);
    const constructors = { u8: Uint8Array, i32: Int32Array, u32: Uint32Array, f32: Float32Array };
    const ArrayType = constructors[kind] || Uint8Array;
    new ArrayType(this.memory.buffer, pointer, count).set(values.subarray ? values.subarray(0, count) : values.slice(0, count));
    return count;
  }

  addressParts(address) {
    const value = BigInt(address);
    return { id: Number(value >> 32n), offset: Number(value & 0xffffffffn) };
  }

  frameOffset(id, offset, writing) {
    const framed = this.framedBuffers.get(Number(id));
    if (!framed) return offset;
    const section = this.frameIndex % 3;
    if (writing) {
      framed.wroteThisFrame = true;
      framed.lastSection = section;
      return section * framed.logical + offset;
    }
    return (framed.wroteThisFrame ? section : framed.lastSection) * framed.logical + offset;
  }

  put(kind, value) {
    const id = this.nextHandle++;
    this.resources.set(id, { kind, value });
    return id;
  }

  get(id, kind) {
    const resource = this.resources.get(Number(id));
    return resource && (!kind || resource.kind === kind) ? resource.value : null;
  }

  drop(id) { this.resources.delete(Number(id)); }

  async initializeGPU() {
    if (!navigator.gpu) return false;
    try {
      this.adapter = await navigator.gpu.requestAdapter();
      if (!this.adapter) return false;
      this.rg11Storage = this.adapter.features?.has?.("texture-formats-tier1") || false;
      const requiredFeatures = this.rg11Storage ? ["texture-formats-tier1"] : [];
      this.nativeF16 = this.adapter.features?.has?.("shader-f16") || false;
      if (this.nativeF16) requiredFeatures.push("shader-f16");
      this.device = await this.adapter.requestDevice({ requiredFeatures });
      this._storageSlotCount = -1;
      this.device.addEventListener?.("uncapturederror", event => {
        if (!this.gpuErrorLogged) {
          console.error("Nano Script WebGPU validation:", event.error?.message || event.error || event);
          this.gpuErrorLogged = true;
        }
      });
      this.device.lost.then(() => {
        this.adapter = this.device = null;
        this.configuredDevice = null;
        this.configuredFormat = "";
        this._storageSlotCount = -1;
        this.resources.clear();
        this.clearBindGroupCaches();
        this.frameBuffers.length = 0;
        this.frameRootPages.length = 0;
        for (const pointer of this.views.keys()) this.view().setUint32(pointer + VIEW.gpuDevice, 0, true);
        if (globalThis.location?.reload) globalThis.location.reload();
        else this.initializeGPU();
      });
      this.context = this.canvas.getContext("webgpu");
      // The swapchain must use the browser/device preference. Asking for an
      // RGBA canvas on the usual BGRA device inserts a copy on every frame and
      // some implementations fail to present it reliably. Explicit RGBA8
      // textures remain RGBA through formatFor(GPU_PIXELFORMAT_RGBA8).
      this.format = navigator.gpu.getPreferredCanvasFormat?.() || "rgba8unorm";
      this.safeAreaDirty = true;
      this.resizeCanvas();
      return true;
    } catch (error) {
      console.warn("Nano Script: WebGPU initialization failed", error);
      this.adapter = this.device = null;
      return false;
    }
  }

  // A canvas has one context. An application that draws its scene with `gpu`
  // and its chrome with `ui` therefore cannot have both on the application
  // canvas, so the ui module gets a transparent canvas of its own laid over
  // that one. It carries no pointer events, so input still reaches the view
  // through the canvas underneath, and a ui-only application keeps drawing
  // straight onto the application canvas as before.
  createUIOverlay() {
    const document = globalThis.document;
    const overlay = document?.createElement?.("canvas");
    if (!overlay) return null;
    overlay.id = "ns-ui-overlay";
    if (overlay.style) {
      overlay.style.position = "fixed";
      overlay.style.margin = "0";
      overlay.style.padding = "0";
      overlay.style.border = "0";
      overlay.style.background = "transparent";
      overlay.style.pointerEvents = "none";
    }
    (this.canvas?.parentNode || document.body)?.appendChild?.(overlay);
    return overlay;
  }

  initializeCanvasUI() {
    try {
      // `this.context` is the WebGPU context of the application canvas, so its
      // presence is exactly the case that needs an overlay of its own.
      this.uiCanvas = this.context ? this.createUIOverlay() || this.canvas : this.canvas;
      this.uiContext = this.uiCanvas.getContext("2d");
      this.safeAreaDirty = true;
      this.resizeCanvas();
      return !!this.uiContext;
    } catch (error) {
      console.warn("Nano Script: Canvas UI initialization failed", error);
      this.uiCanvas = null;
      this.uiContext = null;
      return false;
    }
  }

  async initializeWebGPUUI(fonts) {
    if (!this.device || !this.context) throw new Error("Nano Script UI requires WebGPU");
    this.uiCanvas = this.createUIOverlay();
    const context = this.uiCanvas?.getContext("webgpu");
    if (!context) throw new Error("Could not create the Nano Script WebGPU UI surface");
    this.uiGPU = new NSWebGPUUI(this, this.uiCanvas, context);
    this.safeAreaDirty = true;
    this.resizeCanvas();
    await this.uiGPU.loadFonts(fonts);
  }

  // A ui-only application never holds a WebGPU device: the canvas it paints on
  // is what ui_renderer_create asks a view for, so that canvas answers as the
  // device. An application that imports `gpu` is asking about the real device
  // instead, and only the real device answers for it - it has a scene to draw
  // and needs to hear that it cannot.
  hasDevice() {
    return !!(this.device || (!this.usesGPU && this.uiContext));
  }

  // Keep the overlay on top of the application canvas: the same box on the
  // page, and the same backing-store size so one point is one point on both.
  syncUIOverlay(width, height) {
    const overlay = this.uiCanvas;
    if (!overlay || overlay === this.canvas) return;
    const rect = this.canvas.getBoundingClientRect?.();
    if (rect && overlay.style) {
      const box = `${rect.left}|${rect.top}|${rect.width}|${rect.height}`;
      if (overlay.nsOverlayBox !== box) {
        overlay.nsOverlayBox = box;
        overlay.style.left = `${rect.left}px`;
        overlay.style.top = `${rect.top}px`;
        overlay.style.width = `${rect.width}px`;
        overlay.style.height = `${rect.height}px`;
      }
    }
    // Assigning either dimension clears the canvas, so only a real change.
    if (overlay.width !== width) overlay.width = width;
    if (overlay.height !== height) overlay.height = height;
  }

  canvasPixelRatio() {
    return Math.min(globalThis.window?.devicePixelRatio || 1, this.maxPixelRatio ?? Infinity);
  }

  resizeCanvas() {
    const dpr = this.canvasPixelRatio();
    const clientW = this.canvas.clientWidth;
    const clientH = this.canvas.clientHeight;
    const width = Math.max(1, Math.round(clientW * dpr));
    const height = Math.max(1, Math.round(clientH * dpr));
    const resized = this.canvas.width !== width || this.canvas.height !== height;
    const layoutChanged = resized || clientW !== this.lastClientW || clientH !== this.lastClientH || dpr !== this.lastDpr || this.safeAreaDirty;
    if (resized) {
      this.canvas.width = width;
      this.canvas.height = height;
    }
    if (layoutChanged) {
      this.lastClientW = clientW;
      this.lastClientH = clientH;
      this.lastDpr = dpr;
      this.safeAreaDirty = false;
      this.syncUIOverlay(width, height);
    }
    if (this.device && this.context &&
        (resized || this.configuredDevice !== this.device || this.configuredFormat !== this.format)) {
      this.context.configure({ device: this.device, format: this.format, alphaMode: "premultiplied" });
      this.configuredDevice = this.device;
      this.configuredFormat = this.format;
    }
    if (layoutChanged) {
      for (const pointer of this.views.keys()) this.syncView(pointer);
    }
    return [width, height];
  }

  // CSS env(safe-area-inset-*) reports the display chrome of the whole viewport
  // (the iOS notch and home indicator, an Android cutout). Only the part of a
  // margin the canvas actually reaches into applies to this view.
  safeAreaInsets() {
    const styles = globalThis.getComputedStyle;
    if (!styles || !globalThis.document?.body) return { top: 0, right: 0, bottom: 0, left: 0 };
    if (!this.safeAreaProbe) {
      const probe = globalThis.document.createElement("div");
      probe.style.cssText = "position:fixed;top:0;left:0;width:0;height:0;visibility:hidden;pointer-events:none;" +
        "padding-top:env(safe-area-inset-top);padding-right:env(safe-area-inset-right);" +
        "padding-bottom:env(safe-area-inset-bottom);padding-left:env(safe-area-inset-left);";
      globalThis.document.body.appendChild(probe);
      this.safeAreaProbe = probe;
    }
    const style = styles(this.safeAreaProbe);
    const px = value => Math.max(0, parseFloat(value) || 0);
    const viewport = { top: px(style.paddingTop), right: px(style.paddingRight), bottom: px(style.paddingBottom), left: px(style.paddingLeft) };
    const rect = this.canvas?.getBoundingClientRect?.();
    if (!rect) return viewport;
    const clip = (inset, gap) => Math.max(0, inset - (Number.isFinite(gap) && gap > 0 ? gap : 0));
    return {
      top: clip(viewport.top, rect.top),
      right: clip(viewport.right, (globalThis.innerWidth || rect.right) - rect.right),
      bottom: clip(viewport.bottom, (globalThis.innerHeight || rect.bottom) - rect.bottom),
      left: clip(viewport.left, rect.left),
    };
  }

  syncView(pointer) {
    const record = this.views.get(Number(pointer) >>> 0);
    if (!record || !this.memory) return;
    const dpr = this.canvasPixelRatio();
    const width = Math.max(1, Math.round(this.canvas.clientWidth || record.requestedWidth || this.canvas.width / dpr || 1));
    const height = Math.max(1, Math.round(this.canvas.clientHeight || record.requestedHeight || this.canvas.height / dpr || 1));
    const view = this.view(), p = record.pointer;
    view.setInt32(p + VIEW.width, width, true);
    view.setInt32(p + VIEW.height, height, true);
    view.setInt32(p + VIEW.framebufferWidth, this.canvas.width || Math.round(width * dpr), true);
    view.setInt32(p + VIEW.framebufferHeight, this.canvas.height || Math.round(height * dpr), true);
    view.setFloat64(p + VIEW.displayRatio, dpr, true);
    view.setFloat64(p + VIEW.uiScale, dpr, true);
    const insets = this.safeAreaInsets();
    view.setFloat64(p + VIEW.safeAreaTop, insets.top, true);
    view.setFloat64(p + VIEW.safeAreaRight, insets.right, true);
    view.setFloat64(p + VIEW.safeAreaBottom, insets.bottom, true);
    view.setFloat64(p + VIEW.safeAreaLeft, insets.left, true);
    view.setUint32(p + VIEW.nativeWindow, 1, true); // browser canvas handle
    view.setUint32(p + VIEW.gpuDevice, this.hasDevice() ? 1 : 0, true);
  }

  createView(title, width, height) {
    const pointer = this.allocStruct(VIEW.size);
    this.view().setUint32(pointer + VIEW.title, this.writeString(this.readString(title), true), true);
    this.views.set(pointer, {
      pointer, requestedWidth: Number(width), requestedHeight: Number(height),
      events: [], eventStorage: [], pointerPositions: new Map(), activePointers: new Set(),
      mousePointerDown: false, gamepads: [], gamepadPresses: new Set(),
      gesture: 0, closed: false, touchPoints: new Map(), pinchSpan: 0,
    });
    this.activeView = pointer;
    this.closed = false;
    if (this.canvas) {
      this.canvas.tabIndex = 0;
      this.canvas.setAttribute?.("aria-label", this.readString(title) || "Nano Script canvas");
    }
    this.syncView(pointer);
    this.installViewEvents();
    return pointer;
  }

  eventModifiers(event) {
    return (event?.shiftKey ? 1 : 0) | (event?.ctrlKey ? 2 : 0) |
      (event?.altKey ? 4 : 0) | (event?.metaKey ? 8 : 0);
  }

  browserKey(event) {
    const key = event?.key || "";
    if (key.length === 1) {
      const code = key.toUpperCase().charCodeAt(0);
      if ((code >= 48 && code <= 57) || (code >= 65 && code <= 90)) return code;
    }
    return ({ Escape: 256, Enter: 257, Tab: 258, Backspace: 259, Insert: 260,
      Delete: 261, ArrowRight: 262, ArrowLeft: 263, ArrowDown: 264, ArrowUp: 265,
      PageUp: 266, PageDown: 267, Home: 268, End: 269, CapsLock: 280,
      ScrollLock: 281, NumLock: 282, PrintScreen: 283, Pause: 284,
      Shift: 340, Control: 341, Alt: 342, Meta: 343, " ": 32 })[key] ?? Number(event?.keyCode || 0);
  }

  pushViewEvent(pointer, values) {
    const record = this.views.get(Number(pointer) >>> 0);
    if (!record || record.events.length >= 512) return 0;
    const index = record.events.length;
    const eventPointer = record.eventStorage[index] || this.allocStruct(VIEW_INPUT_EVENT_SIZE);
    record.eventStorage[index] = eventPointer;
    new Uint8Array(this.memory.buffer, eventPointer, VIEW_INPUT_EVENT_SIZE).fill(0);
    const view = this.view();
    [values.device, values.phase, values.pointerId, values.modifiers].forEach((value, i) =>
      view.setInt32(eventPointer + i * 4, Number(value || 0), true));
    [values.x, values.y, values.dx, values.dy, values.pressure, values.altitude,
      values.azimuth, values.timestamp].forEach((value, i) =>
      view.setFloat64(eventPointer + 16 + i * 8, Number(value || 0), true));
    view.setInt32(eventPointer + 80, Number(values.toolAction || 0), true);
    record.events.push(eventPointer);
    return eventPointer;
  }

  refreshGamepads(record) {
    const pads = globalThis.navigator?.getGamepads?.() || [];
    const next = [];
    for (let slot = 0; slot < 4; slot++) {
      const pad = pads[slot];
      if (!pad || (pad.mapping && pad.mapping !== "standard")) {
        for (let button = 0; button < 17; button++) record.gamepadPresses.delete(`${slot}:${button}`);
        next[slot] = null;
        continue;
      }
      const previous = record.gamepads[slot];
      const buttons = Array.from({ length: 17 }, (_, button) => {
        const source = pad.buttons?.[button];
        const value = Math.max(0, Math.min(1, Number(source?.value ?? (source?.pressed ? 1 : 0)) || 0));
        const pressed = Boolean(source?.pressed) || value > 0.5;
        if (pressed && !previous?.buttons?.[button]?.pressed) {
          record.gamepadPresses.add(`${slot}:${button}`);
        }
        return { value, pressed };
      });
      const axes = Array.from({ length: 4 }, (_, axis) =>
        Math.max(-1, Math.min(1, Number(pad.axes?.[axis]) || 0)));
      next[slot] = { axes, buttons };
    }
    record.gamepads = next;
    return next;
  }

  pointerPosition(event) {
    const rect = this.canvas.getBoundingClientRect?.() || { left: 0, top: 0 };
    return [Number(event.clientX || 0) - rect.left, Number(event.clientY || 0) - rect.top];
  }

  installViewEvents() {
    if (this.viewEventsInstalled) return;
    this.viewEventsInstalled = true;
    const canvas = this.canvas;
    // WebKit can take an in-progress Pointer Events sequence over for a page
    // gesture. A non-passive Touch Events listener owns the full contact stream.
    const webkitGestures = typeof globalThis.GestureEvent === "function";
    const directTouchEvents = webkitGestures && Number(globalThis.navigator?.maxTouchPoints) > 0;
    // Keep two-finger controls in the application instead of handing their
    // gesture to browser scrolling or zooming, which sends pointercancel.
    if (canvas.style) canvas.style.touchAction = "none";
    const device = event => event.pointerType === "touch" ? 1 : event.pointerType === "pen" ? 2 : 0;
    const pointer = (event, phase) => {
      if (!this.activeView) return;
      const [x, y] = this.pointerPosition(event);
      this.viewImport("view_on_pointer_event", [this.activeView, device(event), phase,
        event.pointerType === "mouse" ? 0 : event.pointerId || 0,
        x, y, event.pressure || 0, event.altitudeAngle || 0, event.azimuthAngle || 0,
        event.timeStamp || performance.now(), this.eventModifiers(event)]);
    };
    const touchMouseCompatibility = (event, phase) => {
      if (!this.activeView) return;
      const record = this.views.get(Number(this.activeView));
      if (!record) return;
      const id = Number(event.pointerId || 0);
      const [x, y] = this.pointerPosition(event);
      const view = this.view(), p = record.pointer;
      view.setFloat64(p + VIEW.mouseX, x, true);
      view.setFloat64(p + VIEW.mouseY, y, true);
      if (phase === 1) {
        record.activePointers.add(id);
        view.setInt32(p + VIEW.mousePressed, 1, true);
      } else if (phase === 3 || phase === 4) {
        record.activePointers.delete(id);
        view.setInt32(p + VIEW.mouseReleased, 1, true);
      }
      view.setInt32(p + VIEW.mouseDown, record.activePointers.size || record.mousePointerDown ? 1 : 0, true);
    };
    // Two fingers spreading or closing is a pinch on every other backend: iOS
    // recognizes one itself and a trackpad sends a ctrl-held wheel. A browser
    // only delivers the raw touches, so the factor is measured from the span
    // between them here and published through the same gesture state, leaving
    // the pointer stream untouched for whatever else owns those fingers.
    const pinch = (event, phase) => {
      const record = this.views.get(Number(this.activeView));
      if (!record) return;
      const id = Number(event.pointerId || 0);
      if (phase === 3 || phase === 4) {
        record.touchPoints.delete(id);
        record.pinchSpan = 0;
        return;
      }
      record.touchPoints.set(id, this.pointerPosition(event));
      if (record.touchPoints.size !== 2) {
        record.pinchSpan = 0;
        return;
      }
      const points = Array.from(record.touchPoints.values());
      const span = Math.hypot(points[0][0] - points[1][0], points[0][1] - points[1][1]);
      const previous = record.pinchSpan;
      record.pinchSpan = span;
      // The first frame with two fingers down only measures: a factor needs a
      // span to compare against.
      if (previous > 0 && span > 0) {
        this.viewImport("view_on_gesture", [this.activeView, 0, 0, span / previous, 0]);
      }
    };
    if (directTouchEvents) {
      const touchIds = new Map();
      let nextTouchId = 0;
      const touchInput = (event, phase) => {
        event.preventDefault();
        for (const touch of event.changedTouches) {
          let id = touchIds.get(touch.identifier);
          if (phase === 1 && id === undefined) {
            id = ++nextTouchId;
            touchIds.set(touch.identifier, id);
          }
          if (id === undefined) continue;
          const contact = {
            pointerType: "touch", pointerId: id, clientX: touch.clientX, clientY: touch.clientY,
            pressure: touch.force, timeStamp: event.timeStamp,
          };
          pointer(contact, phase);
          touchMouseCompatibility(contact, phase);
          pinch(contact, phase);
          if (phase === 3 || phase === 4) touchIds.delete(touch.identifier);
        }
      };
      canvas.addEventListener?.("touchstart", event => touchInput(event, 1), { passive: false });
      canvas.addEventListener?.("touchmove", event => touchInput(event, 2), { passive: false });
      canvas.addEventListener?.("touchend", event => touchInput(event, 3), { passive: false });
      canvas.addEventListener?.("touchcancel", event => touchInput(event, 4), { passive: false });
    }
    canvas.addEventListener?.("pointermove", event => {
      if (directTouchEvents && event.pointerType === "touch") return;
      if (event.pointerType === "mouse") {
        if (!this.activeView) return;
        const [x, y] = this.pointerPosition(event);
        this.viewImport("view_on_mouse_move", [this.activeView, x, y]);
        return;
      }
      pointer(event, 2);
      touchMouseCompatibility(event, 2);
      if (event.pointerType === "touch") pinch(event, 2);
    });
    const button = (event, action) => {
      if (!this.activeView) return;
      const [x, y] = this.pointerPosition(event);
      this.viewImport("view_on_mouse_move", [this.activeView, x, y]);
      this.viewImport("view_on_mouse_btn", [this.activeView, event.button === 2 ? 1 : event.button === 1 ? 2 : 0, action]);
      canvas.focus?.();
    };
    canvas.addEventListener?.("pointerdown", event => {
      if (directTouchEvents && event.pointerType === "touch") return;
      canvas.setPointerCapture?.(event.pointerId);
      if (event.pointerType === "mouse") button(event, 0);
      else {
        pointer(event, 1);
        touchMouseCompatibility(event, 1);
        if (event.pointerType === "touch") pinch(event, 1);
        canvas.focus?.();
      }
    });
    const release = (event, phase) => {
      if (directTouchEvents && event.pointerType === "touch") return;
      if (event.pointerType === "mouse") button(event, 1);
      else {
        pointer(event, phase);
        touchMouseCompatibility(event, phase);
        if (event.pointerType === "touch") pinch(event, phase);
      }
      if (canvas.hasPointerCapture?.(event.pointerId)) canvas.releasePointerCapture?.(event.pointerId);
    };
    canvas.addEventListener?.("pointerup", event => release(event, 3));
    canvas.addEventListener?.("pointercancel", event => release(event, 4));
    // WebKit also exposes trackpad pinch as a cumulative gesture scale.
    // Use one source at a time if the browser supplies both gesture and wheel.
    let webkitScale = 0;
    if (webkitGestures) {
      canvas.addEventListener?.("gesturestart", event => {
        event.preventDefault();
        webkitScale = Number(event.scale) || 1;
      }, { passive: false });
      canvas.addEventListener?.("gesturechange", event => {
        event.preventDefault();
        const scale = Number(event.scale);
        const record = this.views.get(Number(this.activeView));
        if (record && !record.touchPoints.size && webkitScale > 0 && scale > 0) {
          const [x, y] = this.pointerPosition(event);
          this.viewImport("view_on_mouse_move", [this.activeView, x, y]);
          this.viewImport("view_on_gesture", [this.activeView, 0, 0, scale / webkitScale, 0]);
        }
        if (scale > 0) webkitScale = scale;
      }, { passive: false });
      canvas.addEventListener?.("gestureend", event => {
        event.preventDefault();
        webkitScale = 0;
      }, { passive: false });
    }
    // A browser reports how far the content should move; AppKit and Win32
    // report how far the wheel turned, which is the opposite sign. Negating
    // here leaves scroll_x and scroll_y meaning one thing on every backend:
    // positive is the wheel turning away from the hand.
    const wheelPixels = (delta, mode) => {
      if (mode === 1) return delta * VIEW_WHEEL_LINE_PIXELS;
      if (mode === 2) return delta * (this.canvas?.clientHeight || VIEW_WHEEL_PAGE_PIXELS);
      return delta;
    };
    canvas.addEventListener?.("wheel", event => {
      if (this.activeView) {
        const mode = Number(event.deltaMode) || 0;
        const dx = wheelPixels(Number(event.deltaX) || 0, mode);
        const dy = wheelPixels(Number(event.deltaY) || 0, mode);
        // A trackpad pinch arrives as a ctrl-held wheel and as nothing else, so
        // it becomes the gesture zoom the native backends publish rather than a
        // scroll the application would read as a wheel.
        if (Number.isFinite(event.clientX) && Number.isFinite(event.clientY)) {
          const [x, y] = this.pointerPosition(event);
          this.viewImport("view_on_mouse_move", [this.activeView, x, y]);
        }
        if (event.ctrlKey) {
          if (!webkitScale) this.viewImport("view_on_gesture", [this.activeView, 0, 0, Math.pow(2, -dy / VIEW_WHEEL_PINCH_PIXELS), 0]);
        } else {
          this.viewImport("view_on_scroll", [this.activeView, -dx, -dy]);
        }
      }
      event.preventDefault?.();
    }, { passive: false });
    const markResize = () => { this.safeAreaDirty = true; this.resizeCanvas(); };
    globalThis.window?.addEventListener?.("resize", markResize);
    globalThis.window?.addEventListener?.("orientationchange", markResize);
    globalThis.visualViewport?.addEventListener?.("resize", markResize);
    globalThis.window?.addEventListener?.("keydown", event => {
      if (this.activeView) this.viewImport("view_on_key_action", [this.activeView, this.browserKey(event), 0, this.eventModifiers(event)]);
    });
    globalThis.window?.addEventListener?.("keyup", event => {
      if (this.activeView) this.viewImport("view_on_key_action", [this.activeView, this.browserKey(event), 1, this.eventModifiers(event)]);
    });
    globalThis.window?.addEventListener?.("paste", event => {
      this.clipboard = event.clipboardData?.getData("text/plain") || this.clipboard;
    });
  }

  viewImport(name, a) {
    if (name === "view_hands_start" || name === "view_hands_snapshot") return -2;
    if (name === "view_hands_stop") return;
    if (name === "view_hand_tracked" || name === "view_hand_joint_tracked" ||
        name === "view_hand_joint_position") return 0;
    if (name === "view_ar_start" || name === "view_ar_snapshot") return -2;
    if (name === "view_ar_stop") return;
    if (name === "view_ar_value" || name === "view_ar_camera_texture") return 0;
    const pointer = Number(a[0] || 0) >>> 0, record = this.views.get(pointer), view = () => this.view();
    if (name === "view_create" || name === "view_create_no_title") return this.createView(a[0], a[1], a[2]);
    if (name === "view_run") { if (record) { this.activeView = pointer; this.syncView(pointer); } return; }
    if (name === "view_close") { if (record) record.closed = true; if (pointer === this.activeView) this.closed = true; return; }
    if (name === "view_set_app_name") return;
    if (name === "view_set_title") {
      const title = this.readString(a[1]);
      if (globalThis.document) globalThis.document.title = title;
      this.canvas?.setAttribute?.("aria-label", title || "Nano Script canvas");
      return;
    }
    if (name === "view_set_cursor") {
      const shapes = ["default", "text", "pointer", "ew-resize", "ns-resize", "nwse-resize", "nesw-resize", "move"];
      const shape = shapes[Number(a[1])] || "default";
      for (const target of [this.canvas, this.uiCanvas]) if (target?.style) target.style.cursor = shape;
      return;
    }
    if (name === "view_set_fullscreen") {
      // The page owns fullscreen; a request without a user gesture is rejected,
      // so a startup call is best-effort rather than an error.
      const on = Number(a[1]) !== 0, root = globalThis.document?.documentElement;
      if (!root) return;
      if (on && root.requestFullscreen) root.requestFullscreen().catch(() => {});
      else if (!on && globalThis.document.exitFullscreen) globalThis.document.exitFullscreen().catch(() => {});
      return;
    }
    if (name === "view_capture_require") { if (record) view().setInt32(pointer + VIEW.captureRequired, 1, true); return; }
    if (name === "view_set_safe_area") {
      if (!record) return;
      const inset = value => Math.max(0, Number(value) || 0);
      view().setFloat64(pointer + VIEW.safeAreaTop, inset(a[1]), true);
      view().setFloat64(pointer + VIEW.safeAreaRight, inset(a[2]), true);
      view().setFloat64(pointer + VIEW.safeAreaBottom, inset(a[3]), true);
      view().setFloat64(pointer + VIEW.safeAreaLeft, inset(a[4]), true);
      return;
    }
    if (!record) {
      if (name === "view_get_clipboard") return this.writeString("");
      return name === "view_take_key_press" ? -1 : 0;
    }
    if (name === "view_on_resize") {
      const width = Math.max(1, Number(a[1])), height = Math.max(1, Number(a[2]));
      const dpr = this.canvasPixelRatio();
      record.requestedWidth = width; record.requestedHeight = height;
      view().setInt32(pointer + VIEW.width, width, true);
      view().setInt32(pointer + VIEW.height, height, true);
      view().setInt32(pointer + VIEW.framebufferWidth, Math.round(width * dpr), true);
      view().setInt32(pointer + VIEW.framebufferHeight, Math.round(height * dpr), true);
      return;
    }
    if (name === "view_on_scroll") {
      view().setFloat64(pointer + VIEW.scrollX, view().getFloat64(pointer + VIEW.scrollX, true) + Number(a[1]), true);
      view().setFloat64(pointer + VIEW.scrollY, view().getFloat64(pointer + VIEW.scrollY, true) + Number(a[2]), true);
      return;
    }
    if (name === "view_on_pointer_event") {
      if (!record) return;
      const pointerId = Number(a[3]);
      const previous = record.pointerPositions.get(pointerId);
      const x = Number(a[4]), y = Number(a[5]), phase = Number(a[2]);
      const dx = previous ? x - previous[0] : 0, dy = previous ? y - previous[1] : 0;
      if (phase === 3 || phase === 4) record.pointerPositions.delete(pointerId);
      else record.pointerPositions.set(pointerId, [x, y]);
      this.pushViewEvent(pointer, { device: a[1], phase: a[2], pointerId: a[3], modifiers: a[10],
        x, y, dx, dy, pressure: a[6], altitude: a[7],
        azimuth: a[8], timestamp: a[9] });
      return;
    }
    if (name === "view_on_mouse_move") {
      view().setFloat64(pointer + VIEW.mouseX, Number(a[1]), true);
      view().setFloat64(pointer + VIEW.mouseY, Number(a[2]), true);
      const dragging = view().getInt32(pointer + VIEW.mouseDown, true) ||
        view().getInt32(pointer + VIEW.rightDown, true) || view().getInt32(pointer + VIEW.middleDown, true);
      return this.viewImport("view_on_pointer_event", [pointer, 0, dragging ? 2 : 0, 0, a[1], a[2], 0, 0, 0,
        globalThis.performance?.now?.() || 0, 0]);
    }
    if (name === "view_on_mouse_btn") {
      const button = Number(a[1]);
      const offsets = button === 1
        ? [VIEW.rightDown, VIEW.rightPressed, VIEW.rightReleased]
        : button === 2
          ? [VIEW.middleDown, VIEW.middlePressed, VIEW.middleReleased]
          : [VIEW.mouseDown, VIEW.mousePressed, VIEW.mouseReleased];
      const pressed = Number(a[2]) === 0;
      if (record && button === 0) record.mousePointerDown = pressed;
      const down = button === 0 && record ? record.activePointers.size || record.mousePointerDown : pressed;
      view().setInt32(pointer + offsets[0], down ? 1 : 0, true);
      view().setInt32(pointer + offsets[pressed ? 1 : 2], 1, true);
      return this.viewImport("view_on_pointer_event", [pointer, 0, pressed ? 1 : 3, 0,
        view().getFloat64(pointer + VIEW.mouseX, true), view().getFloat64(pointer + VIEW.mouseY, true),
        pressed ? 1 : 0, 0, 0, globalThis.performance?.now?.() || 0, 0]);
    }
    if (name === "view_on_key_action") {
      const key = Number(a[1]), pressed = Number(a[2]) === 0;
      if (pressed) { this.keysDown.add(key); this.keyPresses.set(key, Number(a[3] || 0)); }
      else this.keysDown.delete(key);
      return;
    }
    if (name === "view_is_key_pressed") return this.keysDown.has(Number(a[1])) ? 1 : 0;
    if (name === "view_take_key_press") {
      const key = Number(a[1]);
      if (!this.keyPresses.has(key)) return -1;
      const modifiers = this.keyPresses.get(key); this.keyPresses.delete(key); return modifiers;
    }
    if (name === "view_clear_key_presses") { this.keyPresses.clear(); return; }
    if (name.startsWith("view_gamepad_") || name === "view_take_gamepad_button_press") {
      const gamepads = this.refreshGamepads(record);
      const slot = Number(a[1]), item = gamepads[slot];
      if (name === "view_gamepad_count") return gamepads.filter(Boolean).length;
      if (name === "view_gamepad_connected") return item ? 1 : 0;
      if (!item) return 0;
      if (name === "view_gamepad_axis") return item.axes[Number(a[2])] || 0;
      const button = Number(a[2]), state = item.buttons[button];
      if (name === "view_gamepad_button") return state?.value || 0;
      if (name === "view_gamepad_button_pressed") return state?.pressed ? 1 : 0;
      const edge = `${slot}:${button}`;
      if (!record.gamepadPresses.has(edge)) return 0;
      record.gamepadPresses.delete(edge);
      return 1;
    }
    // The shell already drives a frame per requestAnimationFrame tick, so an
    // application asking for a redraw burst, a delayed redraw, or a frame-rate
    // cap is already served.
    if (name === "view_request_frame" || name === "view_request_frame_after" ||
        name === "view_set_frame_per_second") return;
    if (name === "view_on_tool_action") {
      this.pushViewEvent(pointer, { device: 4, phase: 5, timestamp: a[2], toolAction: a[1] }); return;
    }
    if (name === "view_on_gesture") {
      const gesture = this.viewImport("view_gesture", [pointer]) >>> 0;
      view().setFloat64(gesture, view().getFloat64(gesture, true) + Number(a[1]), true);
      view().setFloat64(gesture + 8, view().getFloat64(gesture + 8, true) + Number(a[2]), true);
      if (Number(a[3]) > 0) view().setFloat64(gesture + 16, view().getFloat64(gesture + 16, true) * Number(a[3]), true);
      view().setFloat64(gesture + 24, view().getFloat64(gesture + 24, true) + Number(a[4]), true);
      return;
    }
    if (name === "view_input_count") return record.events.length;
    if (name === "view_input_at") return record.events[Number(a[1])] || 0;
    if (name === "view_gesture") {
      if (!record.gesture) { record.gesture = this.allocStruct(VIEW_GESTURE_SIZE); view().setFloat64(record.gesture + 16, 1, true); }
      return record.gesture;
    }
    if (name === "view_is_active") return !document.hidden && document.hasFocus() ? 1 : 0;
    if (name === "view_input_pending") {
      this.refreshGamepads(record);
      return record.events.length || this.keyPresses.size || view().getFloat64(pointer + VIEW.scrollX, true) ||
        view().getFloat64(pointer + VIEW.scrollY, true) || record.gamepadPresses.size ? 1 : 0;
    }
    if (name === "view_input_reset") {
      record.events.length = 0;
      [VIEW.scrollX, VIEW.scrollY].forEach(offset => view().setFloat64(pointer + offset, 0, true));
      [VIEW.mousePressed, VIEW.mouseReleased, VIEW.rightPressed, VIEW.rightReleased,
        VIEW.middlePressed, VIEW.middleReleased].forEach(offset => view().setInt32(pointer + offset, 0, true));
      this.keyPresses.clear();
      record.gamepadPresses.clear();
      if (record.gesture) { new Uint8Array(this.memory.buffer, record.gesture, VIEW_GESTURE_SIZE).fill(0); view().setFloat64(record.gesture + 16, 1, true); }
      return;
    }
    if (name === "view_get_clipboard") return this.writeString(this.clipboard);
    if (name === "view_set_clipboard") {
      this.clipboard = this.readString(a[1]);
      globalThis.navigator?.clipboard?.writeText?.(this.clipboard).catch?.(() => {});
      return;
    }
    throw new Error(`browser view backend does not implement ${name}`);
  }

  importsFor(module) {
    const imports = {};
    for (const item of WebAssembly.Module.imports(module)) {
      if (item.kind !== "function") continue;
      const mod = (imports[item.module] ||= {});
      if (item.module === "std") {
        if (UNARY_MATH[item.name]) { mod[item.name] = UNARY_MATH[item.name]; continue; }
        if (item.name === "pow") { mod[item.name] = Math.pow; continue; }
        if (item.name === "atan2") { mod[item.name] = Math.atan2; continue; }
        if (item.name === "abs") { mod[item.name] = Math.abs; continue; }
        if (item.name === "min") { mod[item.name] = Math.min; continue; }
        if (item.name === "max") { mod[item.name] = Math.max; continue; }
      }
      if (item.module === "view") {
        if (item.name === "view_take_key_press") {
          mod[item.name] = (v, key) => {
            if (!this.keyPresses.size || !this.views.has(Number(v || 0) >>> 0)) return -1;
            const k = Number(key);
            const m = this.keyPresses.get(k);
            if (m === undefined) return -1;
            this.keyPresses.delete(k);
            return m;
          };
          continue;
        }
        if (item.name === "view_is_key_pressed") {
          mod[item.name] = (v, key) => (this.views.has(Number(v || 0) >>> 0) && this.keysDown.has(Number(key))) ? 1 : 0;
          continue;
        }
      }
      if (item.module === "gpu") {
        if (item.name === "gpu_set_shader") { mod[item.name] = (id) => { this.currentShader = Number(id); }; continue; }
        if (item.name === "gpu_set_state") { mod[item.name] = (id) => { this.currentState = Number(id); }; continue; }
        if (item.name === "gpu_set_storage") {
          mod[item.name] = (addr) => { (this.currentStorages ||= [])[0] = BigInt(addr); };
          continue;
        }
        if (item.name === "gpu_set_storage_at") {
          mod[item.name] = (index, addr) => {
            const idx = Number(index);
            if (idx >= 0 && idx < this.storageSlotCount()) (this.currentStorages ||= [])[idx] = BigInt(addr);
          };
          continue;
        }
      }
      mod[item.name] = (...args) => this.invoke(item.module, item.name, args);
    }
    return imports;
  }

  loadShaders(module) {
    const sections = WebAssembly.Module.customSections(module, "ns.shaders");
    if (!sections.length) return;
    const bytes = new Uint8Array(sections[0]);
    let offset = 0;
    const leb = () => {
      let value = 0, shift = 0, byte;
      do { byte = bytes[offset++]; value |= (byte & 0x7f) << shift; shift += 7; } while (byte & 0x80);
      return value >>> 0;
    };
    const string = () => { const n = leb(); const value = textDecoder.decode(bytes.subarray(offset, offset + n)); offset += n; return value; };
    const version = leb();
    if (version !== 1) throw new Error(`unsupported ns.shaders version ${version}`);
    const count = leb();
    for (let i = 0; i < count; i++) {
      const id = leb(), stage = bytes[offset++], name = string(), wgsl = string();
      const stride = leb(), attributeCount = leb(), attributes = [];
      for (let a = 0; a < attributeCount; a++) attributes.push({ offset: leb(), size: leb() });
      this.shaders.set(id, { id, stage, name, wgsl, stride, attributes });
    }
  }

  invoke(namespace, name, args) {
    if (namespace === "std") return this.std(name, args);
    if (namespace === "wasm") return this.wasm(name, args);
    if (namespace === "view") return this.viewImport(name, args);
    if (namespace === "gpu") return this.gpu(name, args);
    if (namespace === "os") return this.os(name, args);
    if (namespace === "net") return this.net(name, args);
    if (namespace === "storage") return this.storage(name, args);
    if (namespace === "compress") return this.compress(name, args);
    if (namespace === "io") return this.io(name, args);
    if (namespace === "shader") return this.shader(name, args);
    if (namespace === "ui") return this.ui(name, args);
    if (namespace === "audio") return this.audio(name, args);
    throw new Error(`unsupported Nano Script Wasm import ${namespace}.${name}`);
  }

  storedFile(path) {
    if (this.virtualFiles.has(path)) {
      const value = this.virtualFiles.get(path);
      return value instanceof Uint8Array ? textDecoder.decode(value) : value;
    }
    try {
      const value = globalThis.localStorage?.getItem?.(`ns:file:${path}`);
      return value === null || value === undefined ? null : value;
    } catch (_) {
      return null;
    }
  }

  storeFile(path, value) {
    const text = String(value);
    this.virtualFiles.set(path, text);
    try { globalThis.localStorage?.setItem?.(`ns:file:${path}`, text); } catch (_) { /* storage is optional */ }
  }

  storedBytes(path) {
    const value = this.virtualFiles.get(path);
    if (value instanceof Uint8Array) return value;
    if (typeof value === "string") return textEncoder.encode(value);
    try {
      const encoded = globalThis.localStorage?.getItem?.(`ns:bytes:${path}`);
      if (encoded) return Uint8Array.from(atob(encoded), ch => ch.charCodeAt(0));
    } catch (_) { /* storage is optional */ }
    const text = this.storedFile(path);
    return text === null ? null : textEncoder.encode(text);
  }

  storeBytes(path, value) {
    const bytes = Uint8Array.from(value);
    this.virtualFiles.set(path, bytes);
    try {
      let binary = "";
      for (let offset = 0; offset < bytes.length; offset += 0x8000) {
        binary += String.fromCharCode(...bytes.subarray(offset, offset + 0x8000));
      }
      globalThis.localStorage?.setItem?.(`ns:bytes:${path}`, btoa(binary));
    } catch (_) { /* storage is optional */ }
  }

  async preloadFiles(paths = [], { cache = "no-store", onAssetLoaded, onAssetProgress } = {}) {
    await Promise.all(Array.from(paths, async asset => {
      const compressed = typeof asset !== "string";
      const path = compressed ? asset.url : asset;
      const name = compressed ? asset.path : path.replace(/^\.\//, "");
      const response = await fetch(path, { cache });
      if (!response.ok) throw new Error(`failed to load asset ${path}: ${response.status}`);
      const encoding = response.headers.get("Content-Encoding");
      const total = !encoding || encoding === "identity" ? Number(response.headers.get("Content-Length")) : 0;
      let data = response;
      if (onAssetProgress && total > 0 && response.body && typeof TransformStream === "function") {
        let received = 0;
        onAssetProgress(path, received, total);
        data = new Response(response.body.pipeThrough(new TransformStream({
          transform(chunk, controller) {
            received += chunk.byteLength;
            onAssetProgress(path, received, total);
            controller.enqueue(chunk);
          },
        })));
      }
      const bytes = compressed
        ? await this.inflateAsset(data, path, asset.gzipBytes)
        : new Uint8Array(await data.arrayBuffer());
      this.virtualFiles.set(name, bytes);
      if (path.endsWith(".anim") && bytes.length > 32 && typeof DecompressionStream === "function") {
        const stream = new Blob([bytes.subarray(32)]).stream().pipeThrough(new DecompressionStream("gzip"));
        const decoded = new Uint8Array(await new Response(stream).arrayBuffer());
        this.predecodedGzip.push({ encoded: bytes.slice(32), decoded });
      }
      if (name.endsWith(".glb")) await this.predecodeGLBImage(name, bytes);
      if (/\.(jpg|jpeg|png|webp)$/i.test(name)) await this.predecodeImage(name, bytes);
      onAssetLoaded?.(path);
    }));
  }

  async inflateAsset(response, url, size) {
    if (!Number.isSafeInteger(size) || size <= 0) throw new Error(`invalid decoded asset size: ${url}`);
    const bytes = new Uint8Array(size);
    const reader = response.body.pipeThrough(new DecompressionStream("gzip")).getReader();
    let offset = 0;
    try {
      for (;;) {
        const { value, done } = await reader.read();
        if (done) break;
        if (value.length > size - offset) throw new Error(`decoded asset is larger than expected: ${url}`);
        bytes.set(value, offset);
        offset += value.length;
      }
    } catch (error) {
      await reader.cancel().catch(() => {});
      throw error;
    } finally {
      reader.releaseLock();
    }
    if (offset !== size) throw new Error(`decoded asset is smaller than expected: ${url}`);
    return bytes;
  }

  parseGLB(bytes) {
    if (bytes.length < 20 || new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength).getUint32(0, true) !== 0x46546c67) return null;
    const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
    let offset = 12, jsonBytes = null, data = new Uint8Array();
    while (offset + 8 <= bytes.length) {
      const length = view.getUint32(offset, true), type = view.getUint32(offset + 4, true);
      const chunk = bytes.slice(offset + 8, offset + 8 + length);
      if (type === 0x4e4f534a) jsonBytes = chunk;
      if (type === 0x004e4942) data = chunk;
      offset += 8 + length;
    }
    if (!jsonBytes) return null;
    const text = textDecoder.decode(jsonBytes).replace(/[\u0000\s]+$/, "");
    return { json: JSON.parse(text), jsonBytes, data, image: null };
  }

  glbAccessor(glb, index) {
    const accessor = glb.json.accessors?.[Number(index)];
    if (!accessor) return new Float32Array();
    const bufferView = glb.json.bufferViews?.[accessor.bufferView];
    if (!bufferView) return new Float32Array();
    const components = { SCALAR: 1, VEC2: 2, VEC3: 3, VEC4: 4, MAT4: 16 }[accessor.type] || 1;
    const info = {
      5120: [1, "getInt8", true], 5121: [1, "getUint8", true],
      5122: [2, "getInt16", true], 5123: [2, "getUint16", true],
      5125: [4, "getUint32", true], 5126: [4, "getFloat32", false],
    }[accessor.componentType];
    if (!info) return new Float32Array();
    const [size, getter, integer] = info;
    const stride = bufferView.byteStride || size * components;
    const base = (bufferView.byteOffset || 0) + (accessor.byteOffset || 0);
    const result = new Float64Array(accessor.count * components);
    const view = new DataView(glb.data.buffer, glb.data.byteOffset, glb.data.byteLength);
    for (let item = 0; item < accessor.count; item++) {
      for (let component = 0; component < components; component++) {
        let value = view[getter](base + item * stride + component * size, true);
        if (accessor.normalized && integer) {
          const signed = accessor.componentType === 5120 || accessor.componentType === 5122;
          const bits = size * 8;
          value = signed ? Math.max(-1, value / (2 ** (bits - 1) - 1)) : value / (2 ** bits - 1);
        }
        result[item * components + component] = value;
      }
    }
    return result;
  }

  // lib/io.ns::io_image - three counts and the pixel array's handle - expanded
  // to the four channels every consumer here works in.
  readIOImage(pointer) {
    if (!pointer || !this.memory) return null;
    const view = this.view();
    const width = view.getInt32(Number(pointer), true);
    const height = view.getInt32(Number(pointer) + 4, true);
    const channels = view.getInt32(Number(pointer) + 8, true);
    if (width <= 0 || height <= 0 || channels < 1 || channels > 4) return null;
    const source = this.readBytes(view.getUint32(Number(pointer) + 12, true));
    const pixels = width * height;
    if (source.length < pixels * channels) return null;
    const rgba = new Uint8Array(pixels * 4);
    for (let index = 0; index < pixels; index++) {
      const base = index * channels;
      rgba[index * 4] = source[base];
      rgba[index * 4 + 1] = channels > 1 ? source[base + 1] : source[base];
      rgba[index * 4 + 2] = channels > 2 ? source[base + 2] : source[base];
      rgba[index * 4 + 3] = channels > 3 ? source[base + 3] : 255;
    }
    return { width, height, rgba };
  }

  // A decoded image as something drawImage takes. A canvas is not an <img>, so
  // it carries the two properties the paint path tests before it draws.
  imageFromPixels(image) {
    if (typeof document?.createElement !== "function") return null;
    const canvas = document.createElement("canvas");
    canvas.width = image.width;
    canvas.height = image.height;
    const context = canvas.getContext("2d");
    if (!context) return null;
    context.putImageData(new ImageData(new Uint8ClampedArray(image.rgba), image.width, image.height), 0, 0);
    canvas.complete = true;
    canvas.naturalWidth = image.width;
    canvas.naturalHeight = image.height;
    return canvas;
  }

  async predecodeGLBImage(path, bytes) {
    const glb = this.parseGLB(bytes);
    const images = glb?.json.images || [];
    if (!images.length || typeof createImageBitmap !== "function") return;
    const decodedList = [];
    for (let i = 0; i < images.length; i++) {
      const image = images[i];
      const bufferView = image && glb.json.bufferViews?.[image.bufferView];
      if (!bufferView) { decodedList.push(null); continue; }
      const encoded = glb.data.slice(bufferView.byteOffset || 0, (bufferView.byteOffset || 0) + bufferView.byteLength);
      const bitmap = await createImageBitmap(new Blob([encoded], { type: image.mimeType || "image/png" }));
      const canvas = document.createElement("canvas");
      canvas.width = bitmap.width; canvas.height = bitmap.height;
      const context = canvas.getContext("2d", { willReadFrequently: true });
      context.drawImage(bitmap, 0, 0);
      const rgba = new Uint8Array(context.getImageData(0, 0, bitmap.width, bitmap.height).data);
      decodedList.push({ width: bitmap.width, height: bitmap.height, rgba });
      bitmap.close?.();
    }
    this.decodedGLBImages.set(path, decodedList);
    if (decodedList[0]) this.decodedImages.set(path, decodedList[0]);
  }

  async predecodeImage(path, bytes) {
    if (typeof createImageBitmap !== "function") return;
    const type = path.endsWith(".png") ? "image/png" : path.endsWith(".webp") ? "image/webp" : "image/jpeg";
    const bitmap = await createImageBitmap(new Blob([bytes], { type }));
    const canvas = document.createElement("canvas");
    canvas.width = bitmap.width;
    canvas.height = bitmap.height;
    const context = canvas.getContext("2d", { willReadFrequently: true });
    context.drawImage(bitmap, 0, 0);
    const rgba = new Uint8Array(context.getImageData(0, 0, bitmap.width, bitmap.height).data);
    this.decodedImages.set(path, { width: bitmap.width, height: bitmap.height, rgba });
    bitmap.close?.();
  }

  wasm(name, a) {
    if (name === "strcat") return this.writeString(this.readString(a[0]) + this.readString(a[1]));
    // A float in a format string prints with two decimals, as `ns run` does.
    if (name === "ftos") return this.writeString(Number(a[0]).toFixed(2));
    if (name === "itos" || name === "utos") return this.writeString(BigInt(a[0]).toString());
    if (name === "btos") return this.writeString(a[0] ? "true" : "false");
    throw new Error(`unsupported Nano Script Wasm helper ${name}`);
  }

  net(name) {
    if (name === "net_close" || name === "net_set_nonblocking" || name === "net_udp_set_broadcast") return 0;
    if (name === "net_recv_try") return 0;
    if (name === "net_buf_read") return 0;
    if (name === "net_udp_sender_address_byte" || name === "net_udp_sender_port") return 0;
    return -1;
  }

  storageKey(key) { return `ns:storage:${this.storageApp}:${key}`; }

  storageValue(key) {
    if (this.storageValues.has(key)) return this.storageValues.get(key);
    try {
      const raw = globalThis.localStorage?.getItem?.(this.storageKey(key));
      return raw === null || raw === undefined ? undefined : JSON.parse(raw);
    } catch (_) { return undefined; }
  }

  setStorageValue(key, value) {
    this.storageValues.set(key, value);
    try { globalThis.localStorage?.setItem?.(this.storageKey(key), JSON.stringify(value)); } catch (_) { /* optional */ }
    return 1;
  }

  cacheKey(name, hash) { return `${name}:${BigInt(hash).toString(16)}`; }

  storage(name, a) {
    if (name === "storage_init") { this.storageApp = this.readString(a[0]) || "ns"; return 1; }
    if (name === "storage_last_error") return this.writeString(this.storageError);
    if (name.startsWith("storage_kv_set_")) {
      const key = this.readString(a[0]);
      const value = name.endsWith("str") ? { type: "str", value: this.readString(a[1]) } :
        name.endsWith("i64") ? { type: "i64", value: BigInt(a[1]).toString() } :
        name.endsWith("bool") ? { type: "bool", value: !!a[1] } : { type: "f64", value: Number(a[1]) };
      return this.setStorageValue(key, value);
    }
    if (name.startsWith("storage_kv_get_")) {
      const value = this.storageValue(this.readString(a[0]));
      if (!value) return name.endsWith("str") ? a[1] : a[1];
      if (name.endsWith("str")) return this.writeString(String(value.value));
      if (name.endsWith("i64")) return BigInt(value.value);
      if (name.endsWith("bool")) return value.value ? 1 : 0;
      return Number(value.value);
    }
    if (name === "storage_kv_remove") {
      const key = this.readString(a[0]); this.storageValues.delete(key);
      try { globalThis.localStorage?.removeItem?.(this.storageKey(key)); } catch (_) { /* optional */ }
      return 1;
    }
    if (name === "storage_kv_sync") return 1;
    if (name === "storage_cache_hash_str") {
      let hash = 1469598103934665603n;
      for (const byte of textEncoder.encode(this.readString(a[0]))) hash = BigInt.asUintN(64, (hash ^ BigInt(byte)) * 1099511628211n);
      return hash;
    }
    if (name === "storage_cache_path") return this.writeString(`.ns-cache/${this.cacheKey(this.readString(a[0]), a[1])}`);
    if (name === "storage_cache_has") return this.storageCache.has(this.cacheKey(this.readString(a[0]), a[1])) ? 1 : 0;
    if (name === "storage_cache_size") return this.storageCache.get(this.cacheKey(this.readString(a[0]), a[1]))?.length ?? -1;
    if (name === "storage_cache_read") {
      const bytes = this.storageCache.get(this.cacheKey(this.readString(a[0]), a[1]));
      if (!bytes || bytes.length > Number(a[3])) return -1;
      return this.writeArray(a[2], bytes, "u8", Number(a[3]));
    }
    if (name === "storage_cache_write") {
      this.storageCache.set(this.cacheKey(this.readString(a[0]), a[1]), Uint8Array.from(this.readBytes(a[2], Number(a[3]))));
      return 1;
    }
    if (name === "storage_cache_adopt") {
      const bytes = this.storedBytes(this.readString(a[2]));
      if (!bytes) return 0;
      this.storageCache.set(this.cacheKey(this.readString(a[0]), a[1]), Uint8Array.from(bytes));
      return 1;
    }
    if (name === "storage_cache_remove") {
      const prefix = `${this.readString(a[0])}:`;
      for (const key of this.storageCache.keys()) if (key.startsWith(prefix)) this.storageCache.delete(key);
      return 1;
    }
    if (name === "storage_db_open" || name === "storage_db_prepare") return this.allocStruct(8);
    if (name === "storage_db_exec") { this.storageError = "structured storage is unavailable in the browser"; return 0; }
    if (name === "storage_stmt_step") return -1;
    if (name === "storage_stmt_column_i64") return 0n;
    if (name === "storage_stmt_column_blob_size" || name === "storage_stmt_column_blob") return 0;
    if (name.startsWith("storage_stmt_bind_")) return 0;
    if (name === "storage_stmt_reset" || name === "storage_stmt_clear_bindings") return 0;
    if (name === "storage_db_close" || name === "storage_stmt_finalize") return;
    throw new Error(`browser storage backend does not implement ${name}`);
  }

  compress(name, a) {
    if (name.endsWith("_bound")) return Number(a[0]) + 64;
    if (name === "compress_gzip_decoded_size") {
      const bytes = this.readBytes(a[0], Number(a[1]));
      if (bytes.length < 4) return -3;
      return new DataView(bytes.buffer, bytes.byteOffset + bytes.length - 4, 4).getUint32(0, true);
    }
    if (name === "compress_gzip_inflate") {
      const encoded = this.readBytes(a[0], Number(a[1]));
      const found = this.predecodedGzip.find(item => item.encoded.length === encoded.length &&
        item.encoded.every((byte, index) => byte === encoded[index]));
      if (!found || found.decoded.length > Number(a[3])) return -3;
      return this.writeArray(a[2], found.decoded, "u8", Number(a[3]));
    }
    if (name.endsWith("_decode") || name.endsWith("_encode") || name.endsWith("_deflate")) return -5;
    return -5;
  }

  io(name, a) {
    const handle = value => this.nextIOHandle++ && this.nextIOHandle - 1;
    // A browser has no encoder to write a PNG with and nowhere to put the file
    // if it had one, so the image is kept decoded under the path it was saved
    // to. That is the form the one reader of a saved image wants anyway:
    // ui_atlas_load picks it up from here, which is what lets a program that
    // rasterizes its own icons and loads them back as an atlas - a round trip
    // through the file system on a desktop - work unchanged in a tab.
    if (name === "io_load_image") {
      const path = this.readString(a[0]);
      const decoded = this.decodedImages.get(path);
      if (!path || !decoded) return 0;
      const pointer = this.allocStruct(16);
      const view = this.view();
      view.setInt32(pointer, decoded.width, true);
      view.setInt32(pointer + 4, decoded.height, true);
      view.setInt32(pointer + 8, 4, true);
      this.loadedImages.set(pointer, decoded);
      return pointer;
    }
    if (name === "io_image_copy_data") {
      const decoded = this.loadedImages.get(Number(a[0]));
      const pixels = decoded?.rgba || new Uint8Array();
      return this.writeArray(a[1], pixels, "u8", Number(a[2]));
    }
    if (name === "io_image_destroy") {
      this.loadedImages.delete(Number(a[0]));
      return;
    }
    if (name === "io_save_image") {
      const path = this.readString(a[0]);
      const image = this.readIOImage(a[1]);
      if (!path || !image) return 0;
      this.decodedImages.set(path, image);
      return 1;
    }
    if (name === "io_glb_read") {
      const path = this.readString(a[0]), glb = this.parseGLB(this.storedBytes(path) || new Uint8Array());
      if (!glb) return 0n;
      glb.path = path;
      glb.images = this.decodedGLBImages.get(path) || [];
      glb.image = glb.images[0] || this.decodedImages.get(path) || null;
      const id = handle(glb); this.glbs.set(id, glb); return BigInt(id);
    }
    if (name === "io_glb_valid") return this.glbs.has(Number(a[0])) ? 1 : 0;
    if (name === "io_glb_json_size") return this.glbs.get(Number(a[0]))?.jsonBytes.length || 0;
    if (name === "io_glb_data_size") return this.glbs.get(Number(a[0]))?.data.length || 0;
    if (name === "io_glb_copy_json" || name === "io_glb_copy_data") {
      const glb = this.glbs.get(Number(a[0]));
      const bytes = name.endsWith("json") ? glb?.jsonBytes : glb?.data;
      return bytes ? this.writeArray(a[1], bytes, "u8", Number(a[2])) : 0;
    }
    if (name === "io_glb_image_count") return this.glbs.get(Number(a[0]))?.json.images?.length || 0;
    if (name === "io_glb_image_width") return this.glbs.get(Number(a[0]))?.images?.[Number(a[1])]?.width || 0;
    if (name === "io_glb_image_height") return this.glbs.get(Number(a[0]))?.images?.[Number(a[1])]?.height || 0;
    if (name === "io_glb_copy_image") {
      const img = this.glbs.get(Number(a[0]))?.images?.[Number(a[1])];
      const values = img?.rgba || new Uint8Array();
      return values.length ? this.writeArray(a[2], values, "u8", Number(a[3])) : 0;
    }
    if (name === "io_glb_destroy") { this.glbs.delete(Number(a[0])); return; }
    if (name === "io_glb_mesh_read") {
      const glb = this.glbs.get(Number(a[0]));
      const primitive = glb?.json.meshes?.[Number(a[1])]?.primitives?.[Number(a[2])];
      if (!glb || !primitive) return 0n;
      const material = glb.json.materials?.[primitive.material];
      const texIndex = material?.pbrMetallicRoughness?.baseColorTexture?.index;
      const sourceIndex = texIndex !== undefined ? glb.json.textures?.[texIndex]?.source : undefined;
      const image = sourceIndex !== undefined ? (glb.images?.[sourceIndex] || null) : null;
      const id = handle(primitive); this.meshes.set(id, { glb, primitive, image }); return BigInt(id);
    }
    const mesh = this.meshes.get(Number(a[0]));
    if (name === "io_glb_mesh_valid") return mesh ? 1 : 0;
    if (name === "io_glb_mesh_vertex_count") return mesh ? this.glbAccessor(mesh.glb, mesh.primitive.attributes.POSITION).length / 3 : 0;
    if (name === "io_glb_mesh_index_count") return mesh ? this.glbAccessor(mesh.glb, mesh.primitive.indices).length : 0;
    if (name === "io_glb_mesh_image_width") return (mesh?.image || mesh?.glb.image)?.width || 0;
    if (name === "io_glb_mesh_image_height") return (mesh?.image || mesh?.glb.image)?.height || 0;
    const copies = {
      io_glb_mesh_copy_positions: ["POSITION", "f32"], io_glb_mesh_copy_normals: ["NORMAL", "f32"],
      io_glb_mesh_copy_texcoords: ["TEXCOORD_0", "f32"], io_glb_mesh_copy_joints: ["JOINTS_0", "i32"],
      io_glb_mesh_copy_weights: ["WEIGHTS_0", "f32"],
    };
    if (copies[name]) {
      if (!mesh) return 0;
      const [attribute, kind] = copies[name];
      const values = this.glbAccessor(mesh.glb, mesh.primitive.attributes[attribute]);
      const typed = kind === "f32" ? Float32Array.from(values) : Int32Array.from(values);
      return this.writeArray(a[1], typed, kind, Number(a[2]));
    }
    if (name === "io_glb_mesh_copy_indices") {
      const values = mesh ? Uint32Array.from(this.glbAccessor(mesh.glb, mesh.primitive.indices)) : new Uint32Array();
      return this.writeArray(a[1], values, "u32", Number(a[2]));
    }
    if (name === "io_glb_mesh_copy_image") {
      const values = (mesh?.image || mesh?.glb.image)?.rgba || new Uint8Array();
      return this.writeArray(a[1], values, "u8", Number(a[2]));
    }
    if (name === "io_glb_mesh_destroy") { this.meshes.delete(Number(a[0])); return; }
    throw new Error(`browser io backend does not implement ${name}`);
  }

  std(name, a) {
    if (name === "print") { console.log(this.readString(a[0]).replace(/\n$/, "")); return; }
    if (name === "open") {
      const path = this.readString(a[0]), mode = this.readString(a[1]);
      const current = this.storedFile(path);
      if (mode.includes("r") && current === null) return 0n;
      const descriptor = this.nextFileDescriptor++;
      this.fileDescriptors.set(descriptor, {
        path, mode, text: mode.includes("a") && current !== null ? current : current || "",
      });
      return BigInt(descriptor);
    }
    if (name === "read") {
      const file = this.fileDescriptors.get(Number(a[0]));
      return this.writeString(file?.text || "");
    }
    if (name === "write") {
      const file = this.fileDescriptors.get(Number(a[0]));
      if (!file) return 0n;
      const text = this.readString(a[1]);
      file.text = file.mode.includes("a") ? file.text + text : text;
      return BigInt(textEncoder.encode(text).length);
    }
    if (name === "close") {
      const descriptor = Number(a[0]), file = this.fileDescriptors.get(descriptor);
      if (file?.mode && !file.mode.includes("r")) this.storeFile(file.path, file.text);
      this.fileDescriptors.delete(descriptor);
      return;
    }
    if (UNARY_MATH[name]) return UNARY_MATH[name](a[0]);
    if (name === "pow") return Math.pow(a[0], a[1]);
    if (name === "atan2") return Math.atan2(a[0], a[1]);
    if (name === "abs") return Math.abs(a[0]);
    if (name === "min") return Math.min(a[0], a[1]);
    if (name === "max") return Math.max(a[0], a[1]);
    if (name === "ftos" || name === "itos") return this.writeString(a[0]);
    if (name === "stof" || name === "stoi") return Number(this.readString(a[0]));
    if (name === "substr") {
      const descriptor = Number(a[0]) >>> 0, view = this.view();
      const bytes = view.getUint32(descriptor, true), length = view.getUint32(descriptor + 4, true);
      const start = Math.max(0, Math.min(length, Number(a[1])));
      const count = Math.max(0, Math.min(length - start, Number(a[2])));
      return this.writeString(textDecoder.decode(new Uint8Array(this.memory.buffer, bytes + start, count)));
    }
    if (name === "utf8_len") return Array.from(this.readString(a[0])).length;
    if (name === "unescape") return this.writeString(this.readString(a[0]));
    throw new Error(`unsupported portable std import ${name}`);
  }

  os(name, a) {
    const string = value => this.writeString(value);
    if (name === "os_platform") return 0;
    if (name === "os_time") return (globalThis.performance?.now?.() || Date.now()) / 1000;
    if (name === "os_time_ms") return BigInt(Date.now());
    if (name === "os_date_now") {
      const date = new Date(), pointer = this.allocStruct(40), view = this.view();
      const values = [date.getFullYear(), date.getMonth() + 1, date.getDate(), date.getHours(), date.getMinutes(),
        date.getSeconds(), date.getMilliseconds(), 0, 0, -date.getTimezoneOffset()];
      values.forEach((value, index) => view.setInt32(pointer + index * 4, value, true));
      return pointer;
    }
    if (name === "os_cwd") return string("/");
    if (name === "os_env") {
      const key = this.readString(a[0]);
      if (this.env && Object.hasOwn(this.env, key)) return string(this.env[key]);
      return string(key === "HOME" || key === "USERPROFILE" ? "/home/web" : "");
    }
    // A browser bundle is served fresh on every load and never takes patches.
    if (name === "os_patch_version") return 0;
    if (name === "os_patch_label") return string("");
    if (name === "os_make_dirs") return 1;
    if (name === "os_file_size") {
      const value = this.storedBytes(this.readString(a[0]));
      return value === null ? -1n : BigInt(value.length);
    }
    if (name === "os_read_file") return string(this.storedFile(this.readString(a[0])) || "");
    if (name === "os_read_file_bytes") {
      const bytes = this.storedBytes(this.readString(a[0]));
      return bytes === null ? -1n : BigInt(this.writeArray(a[1], bytes, "u8", Number(a[2])));
    }
    if (name === "os_write_file_atomic") {
      this.storeFile(this.readString(a[0]), this.readString(a[1]));
      return 1;
    }
    if (name === "os_write_file_bytes_atomic") {
      this.storeBytes(this.readString(a[0]), this.readBytes(a[1], Number(a[2])));
      return 1;
    }
    if (name === "os_dir_scan") {
      const root = this.readString(a[0]).replace(/\/+$/, "");
      const prefix = `${root}/`;
      this.scanEntries = [...this.virtualFiles.keys()]
        .filter(path => path.startsWith(prefix) && !path.slice(prefix.length).includes("/"))
        .sort()
        .map(path => ({ name: path.slice(prefix.length), path, depth: 0, parent: -1, directory: false }));
      return this.scanEntries.length;
    }
    if (name === "os_entry_name") return string(this.scanEntries[Number(a[0])]?.name || "");
    if (name === "os_entry_path") return string(this.scanEntries[Number(a[0])]?.path || "");
    if (name === "os_entry_depth") return this.scanEntries[Number(a[0])]?.depth ?? 0;
    if (name === "os_entry_parent") return this.scanEntries[Number(a[0])]?.parent ?? -1;
    if (name === "os_entry_is_dir") return this.scanEntries[Number(a[0])]?.directory ? 1 : 0;
    if (name === "os_watch_start") return 1;
    if (name === "os_watch_poll") return 0;
    if (name === "os_watch_stop") return;
    if (name === "os_open_folder_dialog") return string("");
    if (name === "os_launch_ns_project") return 0;
    throw new Error(`browser OS backend does not implement ${name}`);
  }

  uiColor(value) {
    const color = Number(value) >>> 0;
    const r = color & 255, g = (color >>> 8) & 255, b = (color >>> 16) & 255;
    return `rgba(${r},${g},${b},${((color >>> 24) & 255) / 255})`;
  }

  uiRenderer(pointer) { return this.uiRenderers.get(Number(pointer)); }

  // Clip a command is recorded under, the way lib/src/ui.c stores one clip per
  // draw command rather than replaying a stack: the innermost pushed rectangle,
  // already intersected with everything below it.
  uiClip(renderer) { return renderer.clips[renderer.clips.length - 1]; }

  uiCommand(pointer, command) {
    const renderer = this.uiRenderer(pointer);
    if (!renderer) return;
    const clip = command.clip || this.uiClip(renderer);
    if (!clip || clip.w <= 0 || clip.h <= 0) return;
    command.clip = clip;
    if (renderer.overlay) command.overlay = true;
    else if (renderer.world) command.world = renderer.world;
    renderer.commands.push(command);
  }

  uiFontMetrics(fontType) {
    if (this.uiGPU) {
      const font = this.uiGPU.font(fontType);
      return { line: font?.line || 1.2, capCenter: UI_CANONICAL_MIDDLE };
    }
    if (Number(fontType) === 3 && this.bitmapFont?.loaded) return { line: 1, capCenter: 0.55 };
    return Number(fontType) === 1 ? UI_FONT_MONO_METRICS : UI_FONT_MAIN_METRICS;
  }

  uiFont(px, fontType = 1) {
    return `${Math.max(1, Number(px))}px ${this.uiFontMetrics(fontType).stack}`;
  }

  uiMeasuredCapCenter(fontType, context = null) {
    const type = Number(fontType);
    if (type === 3 && this.bitmapFont?.loaded) return this.uiFontMetrics(type).capCenter;
    if (!this._uiCapCenterCache) {
      this._uiCapCenterCache = new WeakMap();
      if (!this._uiCapCenterFontListener && typeof document !== "undefined") {
        this._uiCapCenterFontListener = true;
        document.fonts?.addEventListener?.("loadingdone", () => {
          this._uiCapCenterCache = new WeakMap();
        });
      }
    }
    const ctx = context || this.uiContext;
    if (!ctx || typeof ctx.measureText !== "function") return this.uiFontMetrics(type).capCenter;
    let ctxCache = this._uiCapCenterCache.get(ctx);
    if (!ctxCache) {
      ctxCache = new Map();
      this._uiCapCenterCache.set(ctx, ctxCache);
    }
    const fontKey = `${type}:${this.uiFont(100, type)}`;
    if (ctxCache.has(fontKey)) return ctxCache.get(fontKey);

    let result = this.uiFontMetrics(type).capCenter;
    ctx.save?.();
    ctx.font = this.uiFont(100, type);
    ctx.textBaseline = "top";
    const probe = (ch) => {
      const m = ctx.measureText(ch);
      if (m && Number.isFinite(m.actualBoundingBoxAscent) && Number.isFinite(m.actualBoundingBoxDescent)) {
        const mid = (m.actualBoundingBoxDescent - m.actualBoundingBoxAscent) * 0.5 / 100;
        if (mid > 0.15 && mid < 1.2) return mid;
      }
      return null;
    };
    const measured = type === 2 ? (probe("中") ?? probe("H")) : probe("H");
    ctx.restore?.();
    if (measured !== null) result = measured;
    ctxCache.set(fontKey, result);
    return result;
  }

  loadBitmapAtlas(jsonPath, imagePath, isChinese) {
    const rawJson = this.storedFile(jsonPath);
    const decoded = this.decodedImages.get(imagePath);
    if (!rawJson || !decoded || typeof document?.createElement !== "function") return 0;
    try {
      const parsed = JSON.parse(rawJson);
      const canvas = document.createElement("canvas");
      canvas.width = decoded.width;
      canvas.height = decoded.height;
      const context = canvas.getContext("2d", { willReadFrequently: true });
      const pixels = context.createImageData(decoded.width, decoded.height);
      const src = decoded.rgba;
      for (let i = 0; i < src.length; i += 4) {
        pixels.data[i] = 255;
        pixels.data[i + 1] = 255;
        pixels.data[i + 2] = 255;
        pixels.data[i + 3] = src[i];
      }
      const rects = isChinese ? Object.values(parsed) : parsed.map(g => g.uv);
      for (const [x, y, width, height] of rects) {
        if (height <= 1) continue;
        for (let row = 1; row < height; row++) {
          const shade = 1 - 0.16 * row / (height - 1);
          const offset = ((y + row) * decoded.width + x) * 4 + 3;
          for (let col = 0; col < width; col++) pixels.data[offset + col * 4] = Math.round(pixels.data[offset + col * 4] * shade);
        }
      }
      context.putImageData(pixels, 0, 0);
      const slot = isChinese ? 1 : 0;
      this.bitmapFont.atlases[slot] = canvas;
      this.bitmapFont.tinted.clear();
      if (isChinese) {
        for (const [key, uv] of Object.entries(parsed)) {
          const cp = Number(key);
          if (!this.bitmapFont.glyphs.has(cp)) {
            this.bitmapFont.glyphs.set(cp, { uv, x: 0, y: 0, advance: 10, atlas: 1 });
          }
        }
      } else {
        for (const { c, uv, xo, yo, xa } of parsed) {
          this.bitmapFont.glyphs.set(c, { uv, x: xo || 0, y: yo || 0, advance: xa || 10, atlas: 0 });
        }
      }
      this.bitmapFont.loaded = true;
      return 1;
    } catch (_) {
      return 0;
    }
  }

  bitmapGlyphFor(glyph, color) {
    const [x, y, width, height] = glyph.uv;
    if (width <= 0 || height <= 0) return null;
    const key = `${glyph.atlas}:${x}:${y}:${width}:${height}:${Number(color) >>> 0}`;
    if (this.bitmapFont.tinted.has(key)) return this.bitmapFont.tinted.get(key);
    const source = this.bitmapFont.atlases[glyph.atlas];
    if (!source) return null;
    const canvas = document.createElement("canvas");
    canvas.width = width;
    canvas.height = height;
    const context = canvas.getContext("2d");
    // Crop at 1:1 so scaled draws cannot sample neighboring atlas pixels.
    context.imageSmoothingEnabled = false;
    context.drawImage(source, x, y, width, height, 0, 0, width, height);
    context.globalCompositeOperation = "source-in";
    context.fillStyle = this.uiColor(color);
    context.fillRect(0, 0, width, height);
    this.bitmapFont.tinted.set(key, canvas);
    return canvas;
  }

  // ui_text_width measures one line: it stops at the first newline.
  uiTextWidth(text, px, fontType) {
    const line = String(text).split("\n")[0];
    if (!line) return 0;
    if (this.uiGPU) return this.uiGPU.textWidth(line, px, fontType);
    if (Number(fontType) === 3 && this.bitmapFont?.loaded) {
      const fallback = this.bitmapFont.glyphs.get(63) || { advance: 10 };
      let width = 0;
      for (const ch of line) width += (this.bitmapFont.glyphs.get(ch.codePointAt(0)) || fallback).advance;
      return width * Math.max(0, Number(px)) / 10;
    }
    const context = this.uiContext;
    // ui_missing_glyph_advance, the width a native renderer uses for a glyph
    // with no atlas entry, is the honest fallback with no context to measure in.
    if (!context) return [...line].length * Math.max(0, Number(px)) * 0.55;
    context.font = this.uiFont(px, fontType);
    return context.measureText(line).width;
  }

  // Per-code-point advances of one line, with the UTF-8 byte offset each glyph
  // starts at. Caret offsets at the ns surface are byte offsets so that they
  // compose with substr.
  uiGlyphAdvances(text, px, fontType) {
    const line = String(text).split("\n")[0];
    const glyphs = [];
    let prefix = "", offset = 0, width = 0;
    for (const glyph of line) {
      const next = this.uiTextWidth(prefix + glyph, px, fontType);
      glyphs.push({ offset, advance: next - width });
      offset += textEncoder.encode(glyph).length;
      prefix += glyph;
      width = next;
    }
    return { glyphs, end: offset, width };
  }

  uiTextIndexAtX(text, px, fontType, x) {
    if (!text || px <= 0 || x <= 0) return 0;
    const { glyphs, end } = this.uiGlyphAdvances(text, px, fontType);
    let cursor = 0;
    for (const glyph of glyphs) {
      if (x < cursor + glyph.advance * 0.5) return glyph.offset;
      cursor += glyph.advance;
    }
    return end;
  }

  // Width of the first `end` UTF-8 bytes of a single line.
  uiPrefixWidth(text, end, px, fontType) {
    if (!text || end <= 0 || px <= 0) return 0;
    const line = String(text).split("\n")[0];
    const bytes = textEncoder.encode(line);
    if (end >= bytes.length) return this.uiTextWidth(line, px, fontType);
    return this.uiTextWidth(textDecoder.decode(bytes.subarray(0, end)), px, fontType);
  }

  uiLineHeight(px, fontType) { return Math.max(0, Number(px)) * this.uiFontMetrics(fontType).line; }

  uiPathRoundRect(context, x, y, w, h, radii) {
    const limit = Math.min(Math.abs(w), Math.abs(h)) / 2;
    const clamp = value => Math.max(0, Math.min(Number(value) || 0, limit));
    context.beginPath();
    if (context.roundRect) {
      context.roundRect(x, y, w, h, Array.isArray(radii)
        ? radii.map(clamp)
        : clamp(radii));
      return;
    }
    context.rect(x, y, w, h);
  }

  uiPaintRoundRect(context, c, color) {
    const { x, y, w, h, radius } = c;
    if (w <= 0 || h <= 0) return;
    const radiusLimit = Math.min(w, h) * 0.5;
    const feather = Math.min(c.feather || 0, radiusLimit);
    // Canvas already antialiases ordinary edges. Use a blur for wider fades.
    if (feather <= 1) {
      context.fillStyle = color;
      this.uiPathRoundRect(context, x, y, w, h, radius);
      context.fill();
      return;
    }

    const { a, b, c: skewX, d, e, f } = context.getTransform();
    const right = e + Math.max(a * x, a * (x + w)) + Math.max(skewX * y, skewX * (y + h));
    const offset = Math.ceil(Math.max(0, right)) + 1;
    const inset = feather * 0.5;
    const insetRadius = r => Math.max(0, Math.min(r, radiusLimit) - inset);
    // Move the inset source off the canvas and offset its shadow back into place.
    // Canvas shadow parameters use device pixels regardless of the transform.
    context.save();
    context.shadowColor = color;
    context.shadowBlur = feather * Math.hypot(a, b);
    context.shadowOffsetX = offset;
    context.shadowOffsetY = 0;
    context.fillStyle = "#000";
    context.setTransform(a, b, skewX, d, e - offset, f);
    this.uiPathRoundRect(context, x + inset, y + inset, w - feather, h - feather,
      Array.isArray(radius) ? radius.map(insetRadius) : insetRadius(radius));
    context.fill();
    context.restore();
  }

  executeUICommand(context, command, baseClip) {
    const c = command, color = c.color === undefined ? null : this.uiColor(c.color);
    // A command clipped to the whole drawable needs no canvas clip of its own.
    const guarded = c.clip && c.clip !== baseClip;
    if (guarded) {
      context.save();
      context.beginPath();
      context.rect(c.clip.x, c.clip.y, c.clip.w, c.clip.h);
      context.clip();
    }
    this.paintUICommand(context, c, color);
    if (guarded) context.restore();
  }

  paintUICommand(context, c, color) {
    if (c.kind === "fillRect") {
      context.fillStyle = color; context.fillRect(c.x, c.y, c.w, c.h); return;
    }
    if (c.kind === "fillRoundRect") {
      this.uiPaintRoundRect(context, c, color); return;
    }
    if (c.kind === "strokeRect") {
      context.strokeStyle = color; context.lineWidth = c.thickness;
      context.strokeRect(c.x, c.y, c.w, c.h); return;
    }
    if (c.kind === "strokeRoundRect") {
      context.strokeStyle = color; context.lineWidth = c.thickness;
      this.uiPathRoundRect(context, c.x, c.y, c.w, c.h, c.radius); context.stroke(); return;
    }
    if (c.kind === "fillCircle") {
      context.fillStyle = color; context.beginPath();
      context.arc(c.cx, c.cy, Math.max(0, c.radius), 0, Math.PI * 2); context.fill(); return;
    }
    if (c.kind === "strokeCircle") {
      context.strokeStyle = color; context.lineWidth = c.thickness; context.beginPath();
      context.arc(c.cx, c.cy, Math.max(0, c.radius), 0, Math.PI * 2); context.stroke(); return;
    }
    if (c.kind === "arc") {
      context.strokeStyle = color; context.lineWidth = Math.max(0, c.thickness);
      context.lineCap = "round"; context.beginPath();
      context.arc(c.cx, c.cy, Math.max(0, c.radius), c.start, c.end); context.stroke(); return;
    }
    if (c.kind === "ringSector") {
      context.fillStyle = color; context.beginPath();
      context.arc(c.cx, c.cy, c.outer, c.start, c.end);
      if (c.inner > 0) context.arc(c.cx, c.cy, c.inner, c.end, c.start, true);
      else context.lineTo(c.cx, c.cy);
      context.closePath(); context.fill(); return;
    }
    if (c.kind === "strokeLine") {
      context.strokeStyle = color; context.lineWidth = c.thickness; context.lineCap = "round";
      context.beginPath(); context.moveTo(c.x0, c.y0); context.lineTo(c.x1, c.y1); context.stroke(); return;
    }
    if (c.kind === "polyline") {
      if (c.points.length < 4) return;
      context.strokeStyle = color; context.lineWidth = c.thickness;
      context.lineCap = "round"; context.lineJoin = "round";
      context.beginPath();
      context.moveTo(c.points[0], c.points[1]);
      for (let i = 2; i + 1 < c.points.length; i += 2) context.lineTo(c.points[i], c.points[i + 1]);
      context.stroke(); return;
    }
    if (c.kind === "triangle") {
      context.beginPath();
      context.moveTo(c.x0, c.y0); context.lineTo(c.x1, c.y1); context.lineTo(c.x2, c.y2);
      context.closePath();
      if (c.colors) {
        // One flat fill per vertex colour is the closest a 2D context gets to
        // the GPU's interpolated triangle; the average keeps the primitive's
        // overall tone right.
        context.fillStyle = this.uiColor(this.uiAverageColor(c.colors));
      } else {
        context.fillStyle = color;
      }
      context.fill(); return;
    }
    if (c.kind === "axialGradient") {
      const gradient = context.createLinearGradient(c.x, c.y, c.vertical ? c.x : c.x + c.w, c.vertical ? c.y + c.h : c.y);
      gradient.addColorStop(0, this.uiColor(c.first));
      gradient.addColorStop(1, this.uiColor(c.last));
      context.fillStyle = gradient;
      if (c.triangle) {
        const [x1, y1, x2, y2] = c.triangle;
        context.beginPath();
        context.moveTo(c.x, c.y);
        context.lineTo(x1, y1);
        context.lineTo(x2, y2);
        context.closePath();
        context.fill();
      } else {
        context.fillRect(c.x, c.y, c.w, c.h);
      }
      return;
    }
    if (c.kind === "text") {
      if (Number(c.fontType) === 3 && this.bitmapFont?.loaded) {
        const fallback = this.bitmapFont.glyphs.get(63);
        const scale = c.px / 10;
        let x = 0;
        context.save();
        context.translate(c.x, c.y);
        if (c.scaleX !== undefined) context.scale(c.scaleX, c.scaleY);
        context.imageSmoothingEnabled = false;
        for (const ch of String(c.text).split("\n")[0]) {
          const glyph = this.bitmapFont.glyphs.get(ch.codePointAt(0)) || fallback;
          if (!glyph) continue;
          const sprite = this.bitmapGlyphFor(glyph, c.color);
          if (sprite) {
            context.drawImage(sprite, x + glyph.x * scale, glyph.y * scale, sprite.width * scale, sprite.height * scale);
          }
          x += glyph.advance * scale;
        }
        context.restore();
        return;
      }
      context.fillStyle = color;
      context.font = this.uiFont(c.px, c.fontType);
      context.textBaseline = "top";
      const dy = (UI_CANONICAL_MIDDLE - this.uiMeasuredCapCenter(c.fontType, context)) * c.px;
      if (c.scaleX !== undefined) {
        context.save();
        context.translate(c.x, c.y);
        context.transform(c.scaleX, 0, 0, c.scaleY, 0, 0);
        context.fillText(c.text, 0, dy);
        context.restore();
      } else context.fillText(c.text, c.x, c.y + dy);
      return;
    }
    if (c.kind === "textArc") {
      this.paintUITextArc(context, c, color); return;
    }
    if (c.kind === "image") {
      const atlas = this.uiAtlases.get(Number(c.atlas));
      const image = atlas?.image;
      if (!image?.complete || !image.naturalWidth) return;
      const sw = c.sw > 0 ? c.sw : image.naturalWidth, sh = c.sh > 0 ? c.sh : image.naturalHeight;
      context.globalAlpha = ((Number(c.color) >>> 24) & 255) / 255;
      context.drawImage(image, c.sx, c.sy, sw, sh, c.x, c.y, c.w, c.h);
      context.globalAlpha = 1;
    }
  }

  uiAverageColor(colors) {
    let r = 0, g = 0, b = 0, a = 0;
    for (const value of colors) {
      const color = Number(value) >>> 0;
      r += color & 255; g += (color >>> 8) & 255; b += (color >>> 16) & 255; a += (color >>> 24) & 255;
    }
    const mean = value => Math.round(value / colors.length) & 255;
    return (mean(r) | (mean(g) << 8) | (mean(b) << 16) | (mean(a) << 24)) >>> 0;
  }

  // ui_draw_text_arc centers the run on a circular baseline: a glyph sits at
  // its own angle around the circle and rotates to the local tangent, and the
  // cap band is what the baseline runs through.
  paintUITextArc(context, c, color) {
    if (c.radius <= 0 || c.px <= 0) return;
    const capCenter = this.uiMeasuredCapCenter(c.fontType, context) * c.px;
    const { glyphs, width } = this.uiGlyphAdvances(c.text, c.px, c.fontType);
    const characters = [...String(c.text).split("\n")[0]];
    context.fillStyle = color;
    context.font = this.uiFont(c.px, c.fontType);
    context.textBaseline = "top";
    let cursor = -width * 0.5;
    characters.forEach((glyph, index) => {
      const advance = glyphs[index]?.advance || 0;
      const angle = c.centerAngle + (cursor + advance * 0.5) / c.radius;
      context.save();
      context.translate(c.cx + Math.cos(angle) * c.radius, c.cy + Math.sin(angle) * c.radius);
      context.rotate(angle + Math.PI * 0.5);
      context.fillText(glyph, -advance * 0.5, -capCenter);
      context.restore();
      cursor += advance;
    });
  }

  // Effective insets of a renderer: the display safe area unless the
  // application overrode or disabled it. Mirrors ui_resolve_safe_area.
  uiInsets(pointer) {
    const renderer = this.uiRenderer(pointer);
    const zero = { top: 0, right: 0, bottom: 0, left: 0 };
    if (!renderer || !renderer.safeAreaEnabled) return zero;
    const source = renderer.insets || this.uiViewInsets(renderer);
    const inset = value => Math.max(0, Number(value) || 0);
    const [width, height] = this.uiSurfaceSize(pointer);
    const top = inset(source.top), right = inset(source.right);
    const bottom = inset(source.bottom), left = inset(source.left);
    return {
      top: top + bottom < height ? top : 0,
      bottom: top + bottom < height ? bottom : 0,
      left: left + right < width ? left : 0,
      right: left + right < width ? right : 0,
    };
  }

  // Insets the renderer's view reports, the way ui_sync_view_metrics reads them.
  uiViewInsets(renderer) {
    const pointer = Number(renderer?.view || 0);
    if (!pointer || !this.views.has(pointer) || !this.memory) return this.safeAreaInsets();
    const view = this.view();
    return {
      top: view.getFloat64(pointer + VIEW.safeAreaTop, true),
      right: view.getFloat64(pointer + VIEW.safeAreaRight, true),
      bottom: view.getFloat64(pointer + VIEW.safeAreaBottom, true),
      left: view.getFloat64(pointer + VIEW.safeAreaLeft, true),
    };
  }

  // The whole drawable in logical points. ui_resize_to overrides it the way a
  // native renderer detaches r->rect from the view metrics.
  uiSurfaceSize(pointer) {
    const renderer = pointer === undefined ? null : this.uiRenderer(pointer);
    if (renderer?.size) return renderer.size;
    const dpr = this.canvasPixelRatio();
    return [
      Math.max(1, Math.round(this.canvas.clientWidth || this.canvas.width / dpr || 1)),
      Math.max(1, Math.round(this.canvas.clientHeight || this.canvas.height / dpr || 1)),
    ];
  }

  // The drawable in drawing coordinates: the insets sit at negative
  // coordinates because the origin is the top-left of the safe rect.
  uiSurfaceClip(pointer) {
    const insets = this.uiInsets(pointer), [width, height] = this.uiSurfaceSize(pointer);
    // `0 - 0` is negative zero, which reaches ns code as a distinguishable value.
    return { x: insets.left ? -insets.left : 0, y: insets.top ? -insets.top : 0, w: width, h: height };
  }

  uiWidgets(pointer) { return this.uiWidgetLayers.get(Number(pointer)); }

  // Multiply the context by the affine map from canvas units to the screen
  // that ui_set_panel's corners project to; false when a corner is behind the
  // camera.
  // The legacy 2D UI fallback only supports an affine approximation;
  // full perspective is provided by WebGPU consumers of the recorded world.
  uiWorldTransform(context, world, width, height) {
    const multiply = (m, p) => [0, 1, 2, 3].map(r => p.reduce((v, x, c) => v + m[c * 4 + r] * x, 0));
    const project = (x, y) => {
      const p = multiply(world.viewProj, multiply(world.model, [x, y, 0, 1]));
      return p[3] > 1e-6 ? [(p[0] / p[3] + 1) * width / 2, (1 - p[1] / p[3]) * height / 2] : null;
    };
    const a = project(0, 0), b = project(1, 0), c = project(0, 1);
    if (!a || !b || !c) return false;
    context.transform(b[0] - a[0], b[1] - a[1], c[0] - a[0], c[1] - a[1], a[0], a[1]);
    return true;
  }

  uiPanelTransform(context, panel, [canvasWidth, canvasHeight], screenWidth, screenHeight) {
    const m = panel.viewProj;
    const corner = (u, v) => {
      const p = [0, 1, 2].map(i => panel.center[i] + panel.right[i] * u * panel.halfWidth + panel.up[i] * v * panel.halfHeight);
      const clip = [0, 1, 3].map(row => m[row] * p[0] + m[4 + row] * p[1] + m[8 + row] * p[2] + m[12 + row]);
      if (clip[2] <= 1e-6) return null;
      return [(clip[0] / clip[2] + 1) * 0.5 * screenWidth, (1 - clip[1] / clip[2]) * 0.5 * screenHeight];
    };
    const topLeft = corner(-1, 1), topRight = corner(1, 1), bottomLeft = corner(-1, -1);
    if (!topLeft || !topRight || !bottomLeft) return false;
    context.transform(
      (topRight[0] - topLeft[0]) / canvasWidth, (topRight[1] - topLeft[1]) / canvasWidth,
      (bottomLeft[0] - topLeft[0]) / canvasHeight, (bottomLeft[1] - topLeft[1]) / canvasHeight,
      topLeft[0], topLeft[1]);
    return true;
  }

  // lib/src/ui.c returns a pointer to a static for these results, so the value
  // is only good until the next call. Reuse one slot per entry point rather
  // than growing the bump heap by a struct on every widget of every frame.
  uiStatic(key, size) {
    let pointer = this.uiStatics.get(key);
    if (!pointer) {
      pointer = this.allocStruct(size);
      this.uiStatics.set(key, pointer);
    } else {
      new Uint8Array(this.memory.buffer, pointer, size).fill(0);
    }
    return pointer;
  }

  writeRect(x, y, w, h) {
    const pointer = this.allocStruct(UI_RECT.size), view = this.view();
    view.setFloat64(pointer + UI_RECT.x, x, true);
    view.setFloat64(pointer + UI_RECT.y, y, true);
    view.setFloat64(pointer + UI_RECT.w, w, true);
    view.setFloat64(pointer + UI_RECT.h, h, true);
    return pointer;
  }

  readRect(pointer) {
    const p = Number(pointer) >>> 0;
    if (!p || !this.memory) return { x: 0, y: 0, w: 0, h: 0 };
    const view = this.view();
    return {
      x: view.getFloat64(p + UI_RECT.x, true),
      y: view.getFloat64(p + UI_RECT.y, true),
      w: view.getFloat64(p + UI_RECT.w, true),
      h: view.getFloat64(p + UI_RECT.h, true),
    };
  }

  writeColor(color) {
    const pointer = this.uiStatic("color", UI_RECT.size), view = this.view();
    view.setFloat64(pointer, color.r, true);
    view.setFloat64(pointer + 8, color.g, true);
    view.setFloat64(pointer + 16, color.b, true);
    view.setFloat64(pointer + 24, color.a, true);
    return pointer;
  }

  readColor(pointer, fallback = { r: 1, g: 1, b: 1, a: 1 }) {
    const base = Number(pointer) >>> 0;
    if (!base || !this.memory) return fallback;
    const view = this.view();
    return {
      r: view.getFloat64(base, true), g: view.getFloat64(base + 8, true),
      b: view.getFloat64(base + 16, true), a: view.getFloat64(base + 24, true),
    };
  }

  // lib/ui.ns::ui_input, the host-supplied snapshot a widget frame runs on.
  readUIInput(pointer) {
    const view = this.view(), base = Number(pointer) >>> 0;
    const f64 = offset => view.getFloat64(base + offset, true);
    const flag = offset => view.getInt32(base + offset, true) !== 0;
    return {
      mouseX: f64(UI_INPUT.mouseX), mouseY: f64(UI_INPUT.mouseY),
      mouseDown: flag(UI_INPUT.mouseDown), mousePressed: flag(UI_INPUT.mousePressed),
      mouseReleased: flag(UI_INPUT.mouseReleased), mouseMiddleDown: flag(UI_INPUT.mouseMiddleDown),
      mouseRightPressed: flag(UI_INPUT.mouseRightPressed), mouseRightDown: flag(UI_INPUT.mouseRightDown),
      panDx: f64(UI_INPUT.panDx), panDy: f64(UI_INPUT.panDy),
      zoomFactor: f64(UI_INPUT.zoomFactor), wheelY: f64(UI_INPUT.wheelY),
      keyEnter: flag(UI_INPUT.keyEnter), keyEscape: flag(UI_INPUT.keyEscape),
      shift: flag(UI_INPUT.shift), ctrl: flag(UI_INPUT.ctrl),
      meta: flag(UI_INPUT.meta), alt: flag(UI_INPUT.alt),
      gizmoManipulating: flag(UI_INPUT.gizmoManipulating),
    };
  }

  emptyUIInput() {
    return {
      mouseX: 0, mouseY: 0, mouseDown: false, mousePressed: false, mouseReleased: false,
      mouseMiddleDown: false, mouseRightPressed: false, mouseRightDown: false,
      panDx: 0, panDy: 0, zoomFactor: 1, wheelY: 0, keyEnter: false, keyEscape: false,
      shift: false, ctrl: false, meta: false, alt: false, gizmoManipulating: false,
    };
  }

  // A widget id is a wasm string from the application, or a JS string the
  // integer-keyed entry points build for themselves. Neither reaches the bump
  // heap: the id only ever feeds the hash.
  uiWidgetId(value) { return typeof value === "string" ? value : this.readString(value); }

  // FNV-1a over the widget id, the hash ui.c keys its active widget on.
  uiWidgetHash(text) {
    let hash = 2166136261;
    for (const byte of textEncoder.encode(String(text))) {
      hash = Math.imul(hash ^ byte, 16777619) >>> 0;
    }
    return hash || 1;
  }

  uiWidgetHover(widgets, x, y, width, height) {
    const input = widgets?.input;
    return !!input && input.mouseX >= x && input.mouseY >= y &&
      input.mouseX < x + width && input.mouseY < y + height;
  }

  ui(name, a) {
    const n = value => Number(value);
    const clamp = (value, low, high) => Math.max(low, Math.min(high, value));

    // ── renderer lifecycle ────────────────────────────────────────────────
    if (name === "ui_renderer_create") {
      const pointer = this.allocStruct(UI_HANDLE_SIZE);
      this.uiRenderers.set(pointer, {
        view: n(a[0]), commands: [], clips: [], size: null,
        insets: null, safeAreaEnabled: true, baseClip: null,
      });
      // ui_renderer_create requests the device itself natively, so a view+ui
      // application never imports gpu; publish the canvas as that device.
      if (this.views.has(n(a[0]))) this.syncView(a[0]);
      this.ui("ui_begin_frame", [pointer]);
      return pointer;
    }
    if (name === "ui_renderer_destroy") { this.uiRenderers.delete(n(a[0])); return; }
    if (name === "ui_resize") { const r = this.uiRenderer(a[0]); if (r) r.size = null; this.resizeCanvas(); return; }
    if (name === "ui_resize_to") {
      const renderer = this.uiRenderer(a[0]);
      if (renderer) renderer.size = [Math.max(1, n(a[1])), Math.max(1, n(a[2]))];
      return;
    }
    // The browser shell drives every frame through requestAnimationFrame, so a
    // redraw burst is already scheduled; forward it for a view that throttles.
    if (name === "ui_request_render") {
      this.viewImport("view_request_frame", [this.uiRenderer(a[0])?.view || 0, a[1]]); return;
    }
    if (name === "ui_request_render_after") {
      this.viewImport("view_request_frame_after", [this.uiRenderer(a[0])?.view || 0, a[1]]); return;
    }
    if (name === "ui_begin_frame") {
      const renderer = this.uiRenderer(a[0]);
      if (!renderer) return;
      renderer.commands.length = 0;
      renderer.overlay = false;
      renderer.world = null;
      renderer.worldCount = 0;
      renderer.baseClip = this.uiSurfaceClip(a[0]);
      renderer.clips = [renderer.baseClip];
      return;
    }
    // Commands between these stay flat on the screen while the renderer has
    // a 3D panel.
    if (name === "ui_begin_overlay" || name === "ui_end_overlay") {
      const renderer = this.uiRenderer(a[0]);
      if (renderer) renderer.overlay = name === "ui_begin_overlay";
      return;
    }
    if (name === "ui_flush" || name === "ui_flush_overlay") {
      const renderer = this.uiRenderer(a[0]), context = this.uiContext;
      if (!renderer) return;
      if (this.uiGPU) {
        const clear = n(a[1]), view = this.view();
        const alpha = name === "ui_flush_overlay" ? 0 : clear ? clamp(view.getFloat64(clear + 24, true), 0, 1) : 1;
        const channel = offset => clear && alpha ? clamp(view.getFloat64(clear + offset, true), 0, 1) * alpha : 0;
        this.uiGPU.flush(renderer, a[0], { r: channel(0), g: channel(8), b: channel(16), a: alpha });
        return;
      }
      if (!context) { renderer.commands.length = 0; return; }
      const [pixelWidth, pixelHeight] = this.resizeCanvas();
      const dpr = this.canvasPixelRatio();
      const width = pixelWidth / dpr, height = pixelHeight / dpr;
      context.save();
      context.setTransform(dpr, 0, 0, dpr, 0, 0);
      const clear = n(a[1]);
      const channel = offset => Math.round(clamp(this.view().getFloat64(clear + offset, true), 0, 1) * 255);
      const alpha = clear ? clamp(this.view().getFloat64(clear + 24, true), 0, 1) : 1;
      // The clear replaces the target rather than painting over it: a
      // transparent clear is what leaves a `gpu` scene visible under a ui
      // overlay, and painting `rgba(...,0)` over the last frame would leave
      // that frame exactly where it was.
      context.clearRect(0, 0, width, height);
      if (alpha > 0) {
        context.fillStyle = clear ? `rgba(${channel(0)},${channel(8)},${channel(16)},${alpha})` : "rgba(18,20,23,1)";
        context.fillRect(0, 0, width, height);
      }
      // Commands are recorded in content space, whose origin is the top-left of
      // the safe rect. Nothing is clipped to the safe area on its own: a
      // background laid out against the surface rect reaches under the chrome.
      // Canvas 2D has no perspective: a 3D panel is drawn with the affine map
      // through its projected top-left, top-right and bottom-left corners, and
      // without depth, so nothing in the scene hides it.
      // An overlay command (ui_begin_overlay) is drawn flat even then.
      const insets = this.uiInsets(a[0]);
      let layer = null, activeWorld = null, visible = false;
      for (const command of renderer.commands) {
        if (!!command.overlay !== layer || command.world !== activeWorld) {
          layer = !!command.overlay;
          activeWorld = command.world;
          context.setTransform(dpr, 0, 0, dpr, 0, 0);
          visible = activeWorld ? this.uiWorldTransform(context, activeWorld, width, height) :
                    (layer || !renderer.panel || this.uiPanelTransform(context, renderer.panel, this.uiSurfaceSize(a[0]), width, height));
          if (!activeWorld) context.translate(insets.left, insets.top);
        }
        if (visible) this.executeUICommand(context, command, renderer.baseClip);
      }
      context.restore();
      renderer.commands.length = 0;
      return;
    }

    // ── font faces ────────────────────────────────────────────────────────
    if (name === "ui_load_bitmap_font") return this.loadBitmapAtlas(this.readString(a[1]), this.readString(a[2]), false);
    if (name === "ui_load_bitmap_chinese_font") return this.loadBitmapAtlas(this.readString(a[1]), this.readString(a[2]), true);
    if (name === "ui_load_font" || name === "ui_load_chinese_font" ||
        name === "ui_load_builtin_bitmap_font" ||
        name === "ui_load_builtin_chinese_font") return 0;

    // ── canvas, safe area and layout ──────────────────────────────────────
    if (name === "ui_canvas_width") {
      const insets = this.uiInsets(a[0]);
      return Math.max(1, Math.round(this.uiSurfaceSize(a[0])[0] - insets.left - insets.right));
    }
    if (name === "ui_canvas_height") {
      const insets = this.uiInsets(a[0]);
      return Math.max(1, Math.round(this.uiSurfaceSize(a[0])[1] - insets.top - insets.bottom));
    }
    if (name === "ui_surface_width") return this.uiSurfaceSize(a[0])[0];
    if (name === "ui_surface_height") return this.uiSurfaceSize(a[0])[1];
    // A page draws into one canvas: there is no immersive panel to project the
    // overlay onto and no head pose to aim at it, so the gaze is never active
    // and reports the middle of the drawable, as it does on a desktop window.
    if (name === "ui_hud_gaze_active") return 0;
    if (name === "ui_hud_gaze_x") return this.uiSurfaceSize(a[0])[0] * 0.5;
    if (name === "ui_hud_gaze_y") return this.uiSurfaceSize(a[0])[1] * 0.5;
    if (name === "ui_safe_rect") {
      return this.writeRect(0, 0, this.ui("ui_canvas_width", a), this.ui("ui_canvas_height", a));
    }
    if (name === "ui_surface_rect") {
      const clip = this.uiSurfaceClip(a[0]);
      return this.writeRect(clip.x, clip.y, clip.w, clip.h);
    }
    if (name === "ui_safe_area") {
      const insets = this.uiInsets(a[0]), pointer = this.allocStruct(UI_INSETS.size), view = this.view();
      view.setFloat64(pointer + UI_INSETS.top, insets.top, true);
      view.setFloat64(pointer + UI_INSETS.right, insets.right, true);
      view.setFloat64(pointer + UI_INSETS.bottom, insets.bottom, true);
      view.setFloat64(pointer + UI_INSETS.left, insets.left, true);
      return pointer;
    }
    if (name === "ui_safe_area_enabled") return this.uiRenderer(a[0])?.safeAreaEnabled ? 1 : 0;
    if (name === "ui_set_safe_area_enabled") {
      const renderer = this.uiRenderer(a[0]);
      if (renderer) renderer.safeAreaEnabled = !!n(a[1]);
      return;
    }
    if (name === "ui_set_safe_area_insets") {
      const renderer = this.uiRenderer(a[0]);
      if (renderer) renderer.insets = { top: n(a[1]), right: n(a[2]), bottom: n(a[3]), left: n(a[4]) };
      return;
    }
    if (name === "ui_reset_safe_area_insets") {
      const renderer = this.uiRenderer(a[0]);
      if (renderer) renderer.insets = null;
      return;
    }
    if (name === "ui_content_x") return n(a[1]) - this.uiInsets(a[0]).left;
    if (name === "ui_content_y") return n(a[1]) - this.uiInsets(a[0]).top;
    if (name === "ui_surface_x") return n(a[1]) + this.uiInsets(a[0]).left;
    if (name === "ui_surface_y") return n(a[1]) + this.uiInsets(a[0]).top;
    if (name === "ui_layout") {
      const x = n(a[0]), y = n(a[1]), w = n(a[2]), h = n(a[3]);
      const childW = n(a[4]), childH = n(a[5]), align = n(a[6]);
      const left = align & 16 ? x + (w - childW) * 0.5 : align & 2 ? x + w - childW : x;
      const top = align & 32 ? y + (h - childH) * 0.5 : align & 8 ? y + h - childH : y;
      return this.writeRect(left, top, childW, childH);
    }

    // ── image atlases ─────────────────────────────────────────────────────
    if (name === "ui_atlas_adopt") return 0; // Native GPU textures cannot be used by Canvas2D.
    if (name === "ui_atlas_load") {
      const path = this.readString(a[1]);
      if (!path) return 0;
      // An image the program itself produced and "saved" is already decoded, so
      // it becomes an atlas here and now: a caller that checks the size it just
      // loaded gets an answer on the same call rather than several frames later.
      const decoded = this.decodedImages.get(path);
      if (decoded) {
        const canvas = this.imageFromPixels(decoded);
        if (!canvas) return 0;
        const id = this.nextUIAtlas++;
        this.uiAtlases.set(id, { image: canvas });
        return id;
      }
      if (typeof globalThis.Image !== "function") return 0;
      const image = new Image();
      image.src = path;
      // Texture ids 0..2 are the white and font textures a native renderer
      // reserves; application atlases start at 3.
      const id = this.nextUIAtlas++;
      this.uiAtlases.set(id, { image });
      return id;
    }
    if (name === "ui_atlas_destroy") { this.uiAtlases.delete(n(a[1])); return; }
    if (name === "ui_atlas_width") return this.uiAtlases.get(n(a[1]))?.image?.naturalWidth || 0;
    if (name === "ui_atlas_height") return this.uiAtlases.get(n(a[1]))?.image?.naturalHeight || 0;
    if (name === "ui_atlas_draw") {
      const atlas = n(a[1]);
      return this.ui("ui_atlas_draw_region", [a[0], atlas, a[2], a[3], a[4], a[5], 0, 0,
        this.ui("ui_atlas_width", [a[0], atlas]), this.ui("ui_atlas_height", [a[0], atlas]), 0xffffffff]);
    }
    // A canvas has no texture budget: a preview is an atlas of its own, drawn
    // whole and scaled down by the canvas.
    if (name === "ui_preview_load") return this.ui("ui_atlas_load", a);
    if (name === "ui_preview_release") return this.ui("ui_atlas_destroy", a);
    if (name === "ui_preview_width") return this.ui("ui_atlas_width", a);
    if (name === "ui_preview_height") return this.ui("ui_atlas_height", a);
    if (name === "ui_preview_draw") {
      const preview = n(a[1]);
      return this.ui("ui_atlas_draw_region", [a[0], preview, a[2], a[3], a[4], a[5], 0, 0,
        this.ui("ui_atlas_width", [a[0], preview]), this.ui("ui_atlas_height", [a[0], preview]), a[6]]);
    }
    if (name === "ui_atlas_draw_region") {
      if (n(a[4]) <= 0 || n(a[5]) <= 0) return;
      this.uiCommand(a[0], { kind: "image", atlas: n(a[1]), x: n(a[2]), y: n(a[3]), w: n(a[4]), h: n(a[5]),
        sx: n(a[6]), sy: n(a[7]), sw: n(a[8]), sh: n(a[9]), color: a[10] });
      return;
    }

    // ── shapes ────────────────────────────────────────────────────────────
    if (name === "ui_fill_rect") {
      if (n(a[3]) <= 0 || n(a[4]) <= 0) return;
      this.uiCommand(a[0], { kind: "fillRect", x: n(a[1]), y: n(a[2]), w: n(a[3]), h: n(a[4]), color: a[5] }); return;
    }
    if (name === "ui_fill_gradient_rect") {
      const x = n(a[1]), y = n(a[2]), w = n(a[3]), h = n(a[4]);
      if (w <= 0 || h <= 0) return;
      const tl = a[5], tr = a[6], br = a[7], bl = a[8];
      const vertical = Number(tl) === Number(tr) && Number(bl) === Number(br);
      const horizontal = Number(tl) === Number(bl) && Number(tr) === Number(br);
      if (vertical || horizontal) {
        this.uiCommand(a[0], { kind: "axialGradient", x, y, w, h, vertical, first: tl, last: br });
        return;
      }
      this.uiCommand(a[0], { kind: "triangle", x0: x, y0: y, x1: x + w, y1: y,
        x2: x + w, y2: y + h, colors: [a[5], a[6], a[7]] });
      this.uiCommand(a[0], { kind: "triangle", x0: x, y0: y, x1: x + w, y1: y + h,
        x2: x, y2: y + h, colors: [a[5], a[7], a[8]] });
      return;
    }
    if (name === "ui_fill_round_rect") {
      this.uiCommand(a[0], { kind: "fillRoundRect", x: n(a[1]), y: n(a[2]), w: n(a[3]), h: n(a[4]),
        radius: n(a[5]), color: a[6], feather: n(a[7]) }); return;
    }
    if (name === "ui_fill_round_rect_per_corner") {
      this.uiCommand(a[0], { kind: "fillRoundRect", x: n(a[1]), y: n(a[2]), w: n(a[3]), h: n(a[4]),
        radius: [n(a[5]), n(a[6]), n(a[8]), n(a[7])], color: a[9], feather: n(a[10]) }); return;
    }
    if (name === "ui_stroke_rect") {
      this.uiCommand(a[0], { kind: "strokeRect", x: n(a[1]), y: n(a[2]), w: n(a[3]), h: n(a[4]), thickness: n(a[5]), color: a[6] }); return;
    }
    if (name === "ui_stroke_round_rect") {
      this.uiCommand(a[0], { kind: "strokeRoundRect", x: n(a[1]), y: n(a[2]), w: n(a[3]), h: n(a[4]),
        radius: n(a[5]), thickness: n(a[6]), color: a[7] }); return;
    }
    if (name === "ui_stroke_round_rect_per_corner") {
      this.uiCommand(a[0], { kind: "strokeRoundRect", x: n(a[1]), y: n(a[2]), w: n(a[3]), h: n(a[4]),
        radius: [n(a[5]), n(a[6]), n(a[8]), n(a[7])], thickness: n(a[9]), color: a[10] }); return;
    }
    if (name === "ui_fill_surface") {
      // Ignores the pushed clip stack the way ui_fill_surface resets it.
      const clip = this.uiSurfaceClip(a[0]);
      this.uiCommand(a[0], { kind: "fillRect", clip, x: clip.x, y: clip.y, w: clip.w, h: clip.h, color: a[1] });
      return;
    }
    if (name === "ui_fill_triangle") {
      this.uiCommand(a[0], { kind: "triangle", x0: n(a[1]), y0: n(a[2]), x1: n(a[3]), y1: n(a[4]),
        x2: n(a[5]), y2: n(a[6]), color: a[7] }); return;
    }
    if (name === "ui_fill_triangle_colors") {
      const x0 = n(a[1]), y0 = n(a[2]), x1 = n(a[4]), y1 = n(a[5]), x2 = n(a[7]), y2 = n(a[8]);
      if (y0 === y1 && y0 !== y2 && Number(a[3]) === Number(a[6])) {
        this.uiCommand(a[0], { kind: "axialGradient", x: x0, y: y0, w: 0, h: y2 - y0, vertical: true,
          first: a[3], last: a[9], triangle: [x1, y1, x2, y2] });
        return;
      }
      this.uiCommand(a[0], { kind: "triangle", x0, y0, x1, y1,
        x2, y2, colors: [a[3], a[6], a[9]] }); return;
    }
    if (name === "ui_fill_arc") {
      this.uiCommand(a[0], { kind: "arc", cx: n(a[1]), cy: n(a[2]), radius: n(a[3]), thickness: n(a[4]),
        start: n(a[5]), end: n(a[6]), color: a[7] }); return;
    }
    if (name === "ui_fill_ring_sector") {
      const inner = n(a[3]), outer = n(a[4]), start = n(a[5]), end = n(a[6]);
      if (inner < 0 || outer <= inner || end <= start) return;
      this.uiCommand(a[0], { kind: "ringSector", cx: n(a[1]), cy: n(a[2]), inner, outer,
        start, end: Math.min(end, start + Math.PI * 2), color: a[7] }); return;
    }
    if (name === "ui_fill_circle") {
      this.uiCommand(a[0], { kind: "fillCircle", cx: n(a[1]), cy: n(a[2]), radius: n(a[3]), color: a[4] }); return;
    }
    if (name === "ui_stroke_circle") {
      this.uiCommand(a[0], { kind: "strokeCircle", cx: n(a[1]), cy: n(a[2]), radius: n(a[3]),
        thickness: n(a[4]), color: a[5] }); return;
    }
    if (name === "ui_stroke_line") {
      this.uiCommand(a[0], { kind: "strokeLine", x0: n(a[1]), y0: n(a[2]), x1: n(a[3]), y1: n(a[4]),
        thickness: n(a[5]), color: a[6] }); return;
    }
    if (name === "ui_stroke_polyline") {
      const points = this.readF64Array(a[1], n(a[2]) * 2);
      this.uiCommand(a[0], { kind: "polyline", points, thickness: n(a[3]), color: a[4] }); return;
    }

    // World matrices are immutable recording snapshots, not renderer-global
    // state replayed at flush. WebGPU UI consumers bind them per geometry run.
    if (name === "ui_begin_world") {
      const renderer = this.uiRenderer(a[0]);
      if (!renderer || renderer.world || (renderer.worldCount || 0) >= 8) return 0;
      if (!a[1] || !a[2] || this.view().getUint32(Number(a[1]) + 4, true) < 16 ||
          this.view().getUint32(Number(a[2]) + 4, true) < 16) return 0;
      renderer.world = { viewProj: this.readF32Array(a[1], 16), model: this.readF32Array(a[2], 16) };
      renderer.worldCount = (renderer.worldCount || 0) + 1;
      renderer.clips.push({ x: -1e7, y: -1e7, w: 2e7, h: 2e7 });
      return 1;
    }
    if (name === "ui_end_world") {
      const renderer = this.uiRenderer(a[0]);
      if (renderer?.world) { renderer.world = null; if (renderer.clips.length > 1) renderer.clips.pop(); }
      return;
    }

    // ── 3D panel ───────────────────────────────────────────────────────────
    if (name === "ui_set_panel") {
      const renderer = this.uiRenderer(a[0]);
      const unit = v => { const l = Math.hypot(v[0], v[1], v[2]); return l > 1e-9 ? v.map(x => x / l) : null; };
      const right = unit([n(a[5]), n(a[6]), n(a[7])]), up = unit([n(a[8]), n(a[9]), n(a[10])]);
      const halfWidth = n(a[11]), halfHeight = n(a[12]);
      if (!renderer || !right || !up || halfWidth <= 0 || halfHeight <= 0) return;
      const normal = unit([right[1] * up[2] - right[2] * up[1], right[2] * up[0] - right[0] * up[2], right[0] * up[1] - right[1] * up[0]]);
      const viewProj = this.readF32Array(a[1], 16);
      if (!normal || viewProj.length < 16) return;
      renderer.panel = { viewProj, center: [n(a[2]), n(a[3]), n(a[4])], right, up, normal, halfWidth, halfHeight };
      renderer.touches ||= [];
      return;
    }
    if (name === "ui_clear_panel") { const renderer = this.uiRenderer(a[0]); if (renderer) renderer.panel = null; return; }
    if (name === "ui_panel_touch_update") {
      const renderer = this.uiRenderer(a[0]), touch = n(a[1]), tracked = !!n(a[2]);
      const pointer = this.uiStatic("panel_touch", UI_PANEL_TOUCH.size), view = this.view();
      const panel = renderer?.panel;
      if (!panel || touch < 0 || touch >= 4) return pointer;
      const state = renderer.touches[touch] ||= { tracked: false, down: false, depth: 0 };
      const offset = [n(a[3]) - panel.center[0], n(a[4]) - panel.center[1], n(a[5]) - panel.center[2]];
      const dot = (p, q) => p[0] * q[0] + p[1] * q[1] + p[2] * q[2];
      const u = dot(offset, panel.right) / panel.halfWidth, v = dot(offset, panel.up) / panel.halfHeight;
      const depth = dot(offset, panel.normal), extent = Math.min(panel.halfWidth, panel.halfHeight);
      const [width, height] = this.uiSurfaceSize(a[0]), insets = this.uiInsets(a[0]);
      const inside = tracked && Math.abs(u) <= 1 && Math.abs(v) <= 1;
      const near = tracked && Math.abs(u) <= UI_PANEL_DRAG_SLACK && Math.abs(v) <= UI_PANEL_DRAG_SLACK;
      let pressed = false, released = false;
      if (state.down) {
        if (!near || depth > extent * UI_PANEL_RELEASE_MARGIN) { state.down = false; released = true; }
      } else if (inside && state.tracked && state.depth > 0 && depth <= 0) {
        state.down = true; pressed = true;
      }
      const hover = inside && !state.down && depth > 0 && depth <= extent * UI_PANEL_HOVER_RANGE;
      state.tracked = tracked;
      state.depth = depth;
      view.setFloat64(pointer + UI_PANEL_TOUCH.x, (u + 1) * 0.5 * width - insets.left, true);
      view.setFloat64(pointer + UI_PANEL_TOUCH.y, (1 - v) * 0.5 * height - insets.top, true);
      view.setFloat64(pointer + UI_PANEL_TOUCH.depth, depth, true);
      view.setInt32(pointer + UI_PANEL_TOUCH.inside, inside ? 1 : 0, true);
      view.setInt32(pointer + UI_PANEL_TOUCH.hover, hover ? 1 : 0, true);
      view.setInt32(pointer + UI_PANEL_TOUCH.down, state.down ? 1 : 0, true);
      view.setInt32(pointer + UI_PANEL_TOUCH.pressed, pressed ? 1 : 0, true);
      view.setInt32(pointer + UI_PANEL_TOUCH.released, released ? 1 : 0, true);
      return pointer;
    }

    // ── clipping and retained rectangle batches ───────────────────────────
    if (name === "ui_push_clip" || name === "ui_push_clip_round") {
      const renderer = this.uiRenderer(a[0]);
      if (!renderer) return;
      const current = this.uiClip(renderer);
      const x0 = Math.max(current.x, n(a[1])), y0 = Math.max(current.y, n(a[2]));
      const x1 = Math.min(current.x + current.w, n(a[1]) + n(a[3]));
      const y1 = Math.min(current.y + current.h, n(a[2]) + n(a[4]));
      renderer.clips.push({ x: x0, y: y0, w: Math.max(0, x1 - x0), h: Math.max(0, y1 - y0) });
      return;
    }
    if (name === "ui_pop_clip") {
      const renderer = this.uiRenderer(a[0]);
      if (renderer && renderer.clips.length > 1) renderer.clips.pop();
      return;
    }
    if (name === "ui_pixel_scale") return this.canvasPixelRatio();
    if (name === "ui_rect_clipped") {
      const renderer = this.uiRenderer(a[0]);
      if (!renderer) return 1;
      const c = this.uiClip(renderer), x = n(a[1]), y = n(a[2]), w = n(a[3]), h = n(a[4]);
      return x + w <= c.x || y + h <= c.y || x >= c.x + c.w || y >= c.y + c.h ? 1 : 0;
    }
    if (name === "ui_rect_batch_create") {
      const id = this.nextUIBatch++;
      this.uiBatches.set(id, []);
      return id;
    }
    if (name === "ui_rect_batch_destroy") { this.uiBatches.delete(n(a[1])); return; }
    if (name === "ui_rect_batch_begin") {
      const batch = this.uiBatches.get(n(a[1]));
      if (batch) batch.length = 0;
      return;
    }
    // Canvas fills are antialiased already, so a smooth rect is a plain one.
    if (name === "ui_rect_batch_add" || name === "ui_rect_batch_add_smooth") {
      const batch = this.uiBatches.get(n(a[1]));
      if (!batch || n(a[4]) <= 0 || n(a[5]) <= 0) return;
      batch.push({ kind: "fillRect", x: n(a[2]), y: n(a[3]), w: n(a[4]), h: n(a[5]), color: a[6] });
      return;
    }
    if (name === "ui_rect_batch_add_text") {
      const batch = this.uiBatches.get(n(a[1]));
      if (!batch || n(a[5]) <= 0) return;
      const lineHeight = this.uiLineHeight(n(a[5]), a[7]);
      String(this.readString(a[4])).split("\n").forEach((line, index) => {
        if (line) batch.push({ kind: "text", x: n(a[2]), y: n(a[3]) + index * lineHeight,
          text: line, px: n(a[5]), color: a[6], fontType: n(a[7]) });
      });
      return;
    }
    if (name === "ui_rect_batch_end") return this.uiBatches.has(n(a[1])) ? 1 : 0;
    if (name === "ui_rect_batch_draw") return this.ui("ui_rect_batch_draw_scaled", [a[0], a[1], 0, 0, 1]);
    if (name === "ui_rect_batch_draw_at") return this.ui("ui_rect_batch_draw_scaled", [a[0], a[1], a[2], a[3], 1]);
    // The canvas backend keeps runs, not vertices: each item counts as one
    // quad (6 vertices), so ranges read from ui_rect_batch_vertex_count line up.
    // Canvas 2D has no perspective; a tilted plane draws flat.
    if (name === "ui_begin_plane" || name === "ui_end_plane" || name === "ui_set_plane_focus") return;
    if (name === "ui_rect_batch_vertex_count") return (this.uiBatches.get(n(a[1])) || []).length * 6;
    if (name === "ui_rect_batch_draw_scaled") {
      const items = (this.uiBatches.get(n(a[1])) || []).length * 6;
      return this.ui("ui_rect_batch_draw_range", [a[0], a[1], 0, items, a[2], a[3], a[4], a[4]]);
    }
    if (name === "ui_rect_batch_draw_range") {
      const dx = n(a[4]), dy = n(a[5]), sx = n(a[6]), sy = n(a[7]);
      if (!(sx > 0) || !(sy > 0)) return;
      const items = this.uiBatches.get(n(a[1])) || [];
      const first = Math.max(0, Math.floor(n(a[2]) / 6)), end = Math.min(items.length, first + Math.floor(n(a[3]) / 6));
      for (let i = first; i < end; i++) {
        const item = items[i];
        if (item.kind === "text") {
          this.uiCommand(a[0], { ...item, clip: null, x: item.x * sx + dx, y: item.y * sy + dy, px: item.px * sy });
        } else {
          this.uiCommand(a[0], { ...item, clip: null, x: item.x * sx + dx, y: item.y * sy + dy, w: item.w * sx, h: item.h * sy });
        }
      }
      return;
    }

    // ── text ──────────────────────────────────────────────────────────────
    if (name === "ui_draw_text_scaled") {
      const sx = n(a[7]), sy = n(a[8]);
      if (sx <= 0 || sy <= 0) return;
      const lineHeight = this.uiLineHeight(n(a[4]), a[6]);
      String(this.readString(a[3])).split("\n").forEach((line, index) => {
        if (line) this.uiCommand(a[0], { kind: "text", x: n(a[1]), y: n(a[2]) + index * lineHeight * sy,
          text: line, px: n(a[4]), color: a[5], fontType: n(a[6]), scaleX: sx, scaleY: sy });
      });
      return;
    }
    if (name === "ui_draw_text") {
      const lineHeight = this.uiLineHeight(n(a[4]), a[6]);
      String(this.readString(a[3])).split("\n").forEach((line, index) => {
        if (line) this.uiCommand(a[0], { kind: "text", x: n(a[1]), y: n(a[2]) + index * lineHeight,
          text: line, px: n(a[4]), color: a[5], fontType: n(a[6]) });
      });
      return;
    }
    if (name === "ui_draw_text_arc") {
      this.uiCommand(a[0], { kind: "textArc", cx: n(a[1]), cy: n(a[2]), radius: n(a[3]),
        centerAngle: n(a[4]), text: this.readString(a[5]), px: n(a[6]), color: a[7], fontType: n(a[8]) });
      return;
    }
    if (name === "ui_draw_text_wrapped") {
      const width = n(a[3]), px = n(a[5]);
      if (width <= 0 || px <= 0) return 0;
      const lineHeight = this.uiLineHeight(px, a[7]);
      const lines = this.uiWrapText(this.readString(a[4]), px, width, a[7]);
      lines.forEach((line, index) => {
        if (line) this.uiCommand(a[0], { kind: "text", x: n(a[1]), y: n(a[2]) + index * lineHeight,
          text: line, px, color: a[6], fontType: n(a[7]) });
      });
      return lines.length * lineHeight;
    }
    if (name === "ui_draw_text_vertical") {
      const px = n(a[4]);
      if (px <= 0) return;
      const columnWidth = this.ui("ui_text_vertical_column_width", [a[0], a[4], a[6]]);
      const stepY = this.uiLineHeight(px, a[6]);
      let columnX = n(a[1]) - columnWidth, y = n(a[2]);
      for (const glyph of this.readString(a[3])) {
        if (glyph === "\n" || glyph === "\r") { columnX -= columnWidth; y = n(a[2]); continue; }
        if (glyph === " " || glyph === "\t") continue;
        const width = this.uiTextWidth(glyph, px, a[6]);
        this.uiCommand(a[0], { kind: "text", x: columnX + (columnWidth - width) * 0.5, y,
          text: glyph, px, color: a[5], fontType: n(a[6]) });
        y += stepY;
      }
      return;
    }
    if (name === "ui_text_line_height") return this.uiLineHeight(n(a[1]), a[2]);
    if (name === "ui_text_v_center_y") {
      // The top that centers the cap band in the rect, not the line box.
      return n(a[1]) + n(a[2]) * 0.5 - this.uiFontMetrics(a[4]).capCenter * n(a[3]);
    }
    if (name === "ui_text_width") return this.uiTextWidth(this.readString(a[1]), n(a[2]), a[3]);
    if (name === "ui_text_index_at_x") {
      return this.uiTextIndexAtX(this.readString(a[1]), n(a[2]), a[3], n(a[4]));
    }
    if (name === "ui_text_prefix_width") {
      return this.uiPrefixWidth(this.readString(a[1]), n(a[2]), n(a[3]), a[4]);
    }
    if (name === "ui_measure_text") {
      const pointer = this.allocStruct(UI_TEXT_SIZE.size), view = this.view();
      view.setFloat64(pointer + UI_TEXT_SIZE.w, this.uiTextWidth(this.readString(a[1]), n(a[2]), a[3]), true);
      view.setFloat64(pointer + UI_TEXT_SIZE.h, this.uiLineHeight(n(a[2]), a[3]), true);
      return pointer;
    }
    // ui_mono_char_width always measures the mono face, whatever face is asked for.
    if (name === "ui_mono_char_width") return this.uiTextWidth("0", n(a[1]), 1);
    if (name === "ui_text_vertical_column_count") {
      const text = this.readString(a[0]);
      if (!text) return 0;
      let columns = 1, sawGlyph = false;
      for (const glyph of text) {
        if (glyph === "\n" || glyph === "\r") { if (sawGlyph) columns += 1; sawGlyph = false; }
        else if (glyph !== " " && glyph !== "\t") sawGlyph = true;
      }
      return !sawGlyph && columns > 1 ? columns - 1 : columns;
    }
    if (name === "ui_text_vertical_max_run") {
      let longest = 0, run = 0;
      for (const glyph of this.readString(a[0])) {
        if (glyph === "\n" || glyph === "\r") { longest = Math.max(longest, run); run = 0; }
        else if (glyph !== " " && glyph !== "\t") run += 1;
      }
      return Math.max(longest, run);
    }
    if (name === "ui_text_vertical_column_width") {
      const px = n(a[1]);
      return this.uiTextWidth("国", px, a[2]) || this.uiTextWidth("M", px, a[2]) || px;
    }
    if (name === "ui_text_vertical_size") {
      const pointer = this.allocStruct(UI_TEXT_SIZE.size), view = this.view();
      const columns = this.ui("ui_text_vertical_column_count", [a[1]]);
      const rows = this.ui("ui_text_vertical_max_run", [a[1]]);
      view.setFloat64(pointer + UI_TEXT_SIZE.w, this.ui("ui_text_vertical_column_width", [a[0], a[2], a[3]]) * columns, true);
      view.setFloat64(pointer + UI_TEXT_SIZE.h, this.uiLineHeight(n(a[2]), a[3]) * rows, true);
      return pointer;
    }

    // ── colours ───────────────────────────────────────────────────────────
    if (name === "ui_pack_color") {
      // ui_pack_color takes `#rrggbb`, treats a missing or short value as
      // opaque black, and always packs full alpha.
      const hex = this.readString(a[0]);
      if (hex[0] !== "#") return 0xff000000;
      const digit = index => {
        const value = parseInt(hex[index] || "", 16);
        return Number.isNaN(value) ? 0 : value;
      };
      const byte = index => (digit(index) << 4) | digit(index + 1);
      return (byte(1) | (byte(3) << 8) | (byte(5) << 16) | (255 << 24)) >>> 0;
    }
    if (name === "ui_pack_rgba_floats") {
      // The native cast truncates a clamped channel rather than rounding it.
      const byte = value => Math.trunc(clamp(n(value) * 255, 0, 255));
      return (byte(a[0]) | (byte(a[1]) << 8) | (byte(a[2]) << 16) | (byte(a[3]) << 24)) >>> 0;
    }

    // ── immediate-mode widgets ────────────────────────────────────────────
    if (name === "ui_input_empty") {
      const pointer = this.uiStatic("input", UI_INPUT.size);
      this.view().setFloat64(pointer + UI_INPUT.zoomFactor, 1, true);
      return pointer;
    }
    if (name === "ui_theme_empty") return this.uiStatic("theme", UI_HANDLE_SIZE);
    if (name === "ui_widgets_create") {
      if (!this.uiRenderer(a[0])) return 0;
      const pointer = this.allocStruct(UI_HANDLE_SIZE);
      this.uiWidgetLayers.set(pointer, {
        renderer: n(a[0]), light: false, activeId: 0, input: this.emptyUIInput(),
      });
      return pointer;
    }
    if (name === "ui_widgets_destroy") { this.uiWidgetLayers.delete(n(a[0])); return; }
    if (name === "ui_widgets_set_light") {
      const widgets = this.uiWidgets(a[0]);
      if (widgets) widgets.light = !!n(a[1]);
      return;
    }
    if (name === "ui_widgets_begin_frame") {
      const widgets = this.uiWidgets(a[0]);
      if (!widgets || !n(a[2])) return;
      const input = this.readUIInput(a[2]);
      // Pointer positions arrive in drawable space; widgets lay out in content space.
      input.mouseX = this.ui("ui_content_x", [widgets.renderer, input.mouseX]);
      input.mouseY = this.ui("ui_content_y", [widgets.renderer, input.mouseY]);
      widgets.input = input;
      return;
    }
    if (name === "ui_widgets_begin_view") {
      const widgets = this.uiWidgets(a[0]), pointer = n(a[2]);
      if (!widgets || !pointer) return;
      const view = this.view(), input = this.emptyUIInput();
      input.mouseX = this.ui("ui_content_x", [widgets.renderer, view.getFloat64(pointer + VIEW.mouseX, true)]);
      input.mouseY = this.ui("ui_content_y", [widgets.renderer, view.getFloat64(pointer + VIEW.mouseY, true)]);
      input.mouseDown = view.getInt32(pointer + VIEW.mouseDown, true) !== 0;
      input.mousePressed = view.getInt32(pointer + VIEW.mousePressed, true) !== 0;
      input.mouseReleased = view.getInt32(pointer + VIEW.mouseReleased, true) !== 0;
      input.mouseMiddleDown = view.getInt32(pointer + VIEW.middleDown, true) !== 0;
      input.mouseRightPressed = view.getInt32(pointer + VIEW.rightPressed, true) !== 0;
      input.mouseRightDown = view.getInt32(pointer + VIEW.rightDown, true) !== 0;
      input.wheelY = view.getFloat64(pointer + VIEW.scrollY, true);
      input.gizmoManipulating = !!n(a[3]);
      widgets.input = input;
      return;
    }
    if (name === "ui_widgets_end_frame") return;
    if (name === "ui_widgets_mouse_x") return this.uiWidgets(a[0])?.input.mouseX || 0;
    if (name === "ui_widgets_mouse_y") return this.uiWidgets(a[0])?.input.mouseY || 0;
    if (name === "ui_is_mouse_down") return this.uiWidgets(a[0])?.input.mouseDown ? 1 : 0;
    if (name === "ui_is_mouse_pressed") return this.uiWidgets(a[0])?.input.mousePressed ? 1 : 0;
    if (name === "ui_is_escape_pressed") return this.uiWidgets(a[0])?.input.keyEscape ? 1 : 0;
    if (name === "ui_is_enter_pressed") return this.uiWidgets(a[0])?.input.keyEnter ? 1 : 0;
    if (name === "ui_has_keyboard_focus") return 0;
    if (name === "ui_button") {
      const widgets = this.uiWidgets(a[0]);
      if (!widgets) return 0;
      const renderer = widgets.renderer;
      const x = n(a[2]), y = n(a[3]), width = n(a[4]), height = n(a[5]), active = !!n(a[7]);
      const hover = this.uiWidgetHover(widgets, x, y, width, height);
      const background = widgets.light
        ? (active ? 0xffffe4db : hover ? 0xfffff5e7 : 0xfffaf9f8)
        : (active ? 0xff4b805f : hover ? 0xff343b45 : 0xff262c34);
      const border = widgets.light ? (active ? 0xfff56e4c : 0xffe6e2de) : (active ? 0xff61d394 : 0xff48515d);
      const label = widgets.light ? 0xff292521 : 0xffedf2f7;
      this.ui("ui_fill_round_rect", [renderer, x, y, width, height, 7, background, 0]);
      this.ui("ui_stroke_round_rect", [renderer, x, y, width, height, 7, 1, border, 0]);
      const textY = this.ui("ui_text_v_center_y", [renderer, y, height, 13, 0]);
      this.ui("ui_draw_text", [renderer, x + 9, textY, a[6], 13, label, 0]);
      const hash = this.uiWidgetHash(this.uiWidgetId(a[1]));
      if (hover && widgets.input.mousePressed) widgets.activeId = hash;
      const clicked = hover && widgets.input.mouseReleased && widgets.activeId === hash;
      // Only the button the press belongs to lets go of it, as in lib/src/ui.c:
      // releasing it for whichever button was drawn first would take it away
      // from every later one in the same frame.
      if (widgets.input.mouseReleased && widgets.activeId === hash) widgets.activeId = 0;
      return clicked ? 1 : 0;
    }
    if (name === "ui_slider") {
      const widgets = this.uiWidgets(a[0]);
      const x = n(a[2]), y = n(a[3]), width = n(a[4]), height = n(a[5]);
      const min = n(a[7]), max = n(a[8]);
      let value = n(a[6]);
      if (!widgets || max <= min) return value;
      const hash = this.uiWidgetHash(this.uiWidgetId(a[1]));
      const hover = this.uiWidgetHover(widgets, x, y, width, height);
      if (hover && widgets.input.mousePressed) widgets.activeId = hash;
      if (widgets.activeId === hash && widgets.input.mouseDown) {
        value = min + clamp((widgets.input.mouseX - x) / width, 0, 1) * (max - min);
      }
      if (widgets.input.mouseReleased && widgets.activeId === hash) widgets.activeId = 0;
      const t = clamp((value - min) / (max - min), 0, 1);
      const renderer = widgets.renderer;
      this.ui("ui_fill_round_rect", [renderer, x, y + height * 0.4, width, height * 0.2, height * 0.1, 0xff414a55, 0]);
      this.ui("ui_fill_round_rect", [renderer, x, y + height * 0.4, width * t, height * 0.2, height * 0.1, 0xff61d394, 0]);
      this.ui("ui_fill_circle", [renderer, x + width * t, y + height * 0.5, height * 0.28, 0xffedf2f7, 0]);
      return value;
    }
    if (name === "ui_slider_rect" || name === "ui_slider_id") {
      const rect = this.readRect(a[2]);
      const id = name === "ui_slider_id" ? `slider-${n(a[1])}` : a[1];
      return this.ui("ui_slider", [a[0], id, rect.x, rect.y, rect.w, rect.h, a[3], a[4], a[5], 0]);
    }
    if (name === "ui_color_picker") {
      const widgets = this.uiWidgets(a[0]);
      const value = this.readColor(a[6]);
      if (!widgets) return this.writeColor(value);
      const x = n(a[2]), y = n(a[3]), width = n(a[4]), height = n(a[5]);
      const hash = this.uiWidgetHash(this.uiWidgetId(a[1]));
      const hover = this.uiWidgetHover(widgets, x, y, width, height);
      if (hover && widgets.input.mousePressed) widgets.activeId = hash;
      if (widgets.activeId === hash && widgets.input.mouseDown) {
        value.r = clamp((widgets.input.mouseX - x) / width, 0, 1);
        value.g = clamp(1 - (widgets.input.mouseY - y) / height, 0, 1);
        value.b = clamp(1 - Math.abs(value.r - value.g), 0, 1);
      }
      if (widgets.input.mouseReleased && widgets.activeId === hash) widgets.activeId = 0;
      const cells = 12, renderer = widgets.renderer;
      for (let iy = 0; iy < cells; iy++) for (let ix = 0; ix < cells; ix++) {
        const r = ix / (cells - 1), g = 1 - iy / (cells - 1);
        this.ui("ui_fill_rect", [renderer, x + width * ix / cells, y + height * iy / cells,
          width / cells + 1, height / cells + 1, this.ui("ui_pack_rgba_floats", [r, g, 1 - Math.abs(r - g), 1]), 0]);
      }
      this.ui("ui_stroke_circle", [renderer, x + value.r * width, y + (1 - value.g) * height, 5, 2, 0xffffffff, 0]);
      return this.writeColor(value);
    }
    if (name === "ui_color_picker_rect" || name === "ui_color_picker_id") {
      const rect = this.readRect(a[2]);
      const id = name === "ui_color_picker_id" ? `color-${n(a[1])}` : a[1];
      return this.ui("ui_color_picker", [a[0], id, rect.x, rect.y, rect.w, rect.h, a[3]]);
    }
    if (name === "ui_hit_region") {
      const widgets = this.uiWidgets(a[0]);
      const hovered = this.uiWidgetHover(widgets, n(a[1]), n(a[2]), n(a[3]), n(a[4]));
      const pointer = this.uiStatic("hit", UI_HIT.size), view = this.view();
      view.setInt32(pointer + UI_HIT.hovered, hovered ? 1 : 0, true);
      view.setInt32(pointer + UI_HIT.pressed, hovered && widgets?.input.mousePressed ? 1 : 0, true);
      return pointer;
    }

    // ── selectable read-only labels ───────────────────────────────────────
    if (name === "ui_text_sel_create") {
      const pointer = this.allocStruct(UI_TEXT_SEL.size);
      this.view().setInt32(pointer + UI_TEXT_SEL.active, -1, true);
      return pointer;
    }
    if (name === "ui_text_sel_clear") { this.writeTextSel(a[0], { active: -1, anchor: 0, head: 0, dragging: 0 }); return; }
    if (name === "ui_text_sel_has") {
      const selection = this.readTextSel(a[0]);
      return selection.active >= 0 && selection.anchor !== selection.head ? 1 : 0;
    }
    if (name === "ui_text_sel_lo") {
      const selection = this.readTextSel(a[0]);
      return Math.min(selection.anchor, selection.head);
    }
    if (name === "ui_text_sel_hi") {
      const selection = this.readTextSel(a[0]);
      return Math.max(selection.anchor, selection.head);
    }
    if (name === "ui_text_sel_slice") {
      if (!this.ui("ui_text_sel_has", [a[1]])) return this.writeString("");
      const bytes = textEncoder.encode(this.readString(a[0]));
      const lo = clamp(this.ui("ui_text_sel_lo", [a[1]]), 0, bytes.length);
      const hi = clamp(this.ui("ui_text_sel_hi", [a[1]]), 0, bytes.length);
      return this.writeString(hi > lo ? textDecoder.decode(bytes.subarray(lo, hi)) : "");
    }
    if (name === "ui_text_sel_interact") {
      const selection = this.readTextSel(a[1]), field = n(a[2]), text = this.readString(a[3]);
      const x = n(a[4]), y = n(a[5]), w = n(a[6]), h = n(a[7]), px = n(a[8]), fontType = a[9];
      const mx = n(a[10]), my = n(a[11]);
      const pressed = !!n(a[12]), down = !!n(a[13]), released = !!n(a[14]);
      const inside = mx >= x && mx < x + w && my >= y && my < y + h;
      if (pressed) {
        if (inside) {
          const index = this.uiTextIndexAtX(text, px, fontType, mx - x);
          selection.active = field; selection.anchor = index; selection.head = index; selection.dragging = 1;
        } else if (selection.active === field && !selection.dragging) {
          selection.active = -1; selection.anchor = 0; selection.head = 0; selection.dragging = 0;
        }
      }
      if (selection.dragging && selection.active === field) {
        if (down) selection.head = this.uiTextIndexAtX(text, px, fontType, clamp(mx - x, 0, w));
        if (released) selection.dragging = 0;
      }
      if (released && selection.active === field) selection.dragging = 0;
      this.writeTextSel(a[1], selection);
      return selection.active === field ? 1 : 0;
    }
    if (name === "ui_draw_text_sel") {
      const text = this.readString(a[4]), px = n(a[5]), fontType = a[7];
      const selection = this.readTextSel(a[8]), field = n(a[9]);
      const x = n(a[1]), y = n(a[2]), h = n(a[3]);
      if (selection.active === field && selection.anchor !== selection.head) {
        const lo = Math.min(selection.anchor, selection.head), hi = Math.max(selection.anchor, selection.head);
        const x0 = x + this.uiPrefixWidth(text, lo, px, fontType);
        const width = this.uiPrefixWidth(text, hi, px, fontType) - (x0 - x);
        if (width > 0) this.ui("ui_fill_rect", [a[0], x0, y, width, h, a[10], 0]);
      }
      this.ui("ui_draw_text", [a[0], x, this.ui("ui_text_v_center_y", [a[0], y, h, px, fontType]),
        a[4], px, a[6], fontType]);
      return;
    }
    if (name === "ui_text_sel_copy") {
      if (!this.ui("ui_text_sel_has", [a[1]])) return 0;
      // VIEW_KEY_C with control or super held, the way ui_text_sel_copy reads it.
      const modifiers = this.viewImport("view_take_key_press", [a[0], 67]);
      if (modifiers < 0 || (modifiers & 2) === 0 && (modifiers & 8) === 0) return 0;
      const slice = this.readString(this.ui("ui_text_sel_slice", [a[2], a[1]]));
      if (!slice) return 0;
      this.viewImport("view_set_clipboard", [a[0], this.writeString(slice)]);
      return 1;
    }
    throw new Error(`browser UI backend does not implement ${name}`);
  }

  readTextSel(pointer) {
    const view = this.view(), base = Number(pointer);
    return {
      active: view.getInt32(base + UI_TEXT_SEL.active, true),
      anchor: view.getInt32(base + UI_TEXT_SEL.anchor, true),
      head: view.getInt32(base + UI_TEXT_SEL.head, true),
      dragging: view.getInt32(base + UI_TEXT_SEL.dragging, true),
    };
  }

  writeTextSel(pointer, selection) {
    const view = this.view(), base = Number(pointer);
    view.setInt32(base + UI_TEXT_SEL.active, selection.active, true);
    view.setInt32(base + UI_TEXT_SEL.anchor, selection.anchor, true);
    view.setInt32(base + UI_TEXT_SEL.head, selection.head, true);
    view.setInt32(base + UI_TEXT_SEL.dragging, selection.dragging ? 1 : 0, true);
  }

  // The lines ui_draw_text_wrapped would draw: a newline always starts one,
  // even an empty one, an overlong line breaks at the last space that fit, and
  // a line with no space breaks before the glyph that overflowed. Text that
  // ends on a newline adds no trailing line, so the count is also the number of
  // line heights the call advances by.
  uiWrapText(text, px, maxWidth, fontType) {
    const lines = [];
    let line = "", width = 0, lastSpace = -1;
    for (const glyph of String(text)) {
      if (glyph === "\n") {
        lines.push(line);
        line = ""; width = 0; lastSpace = -1;
        continue;
      }
      const advance = this.uiTextWidth(line + glyph, px, fontType) - width;
      if (glyph === " " || glyph === "\t") lastSpace = line.length;
      if (width + advance > maxWidth && line.length > 0) {
        const cut = lastSpace >= 0 ? lastSpace : line.length;
        lines.push(line.slice(0, cut));
        line = line.slice(cut).replace(/^[ \t]+/, "") + glyph;
        width = this.uiTextWidth(line, px, fontType);
        lastSpace = -1;
        continue;
      }
      line += glyph;
      width += advance;
    }
    if (line.length > 0) lines.push(line);
    return lines;
  }

  unlockAudio() {
    const AudioCtx = globalThis.AudioContext || globalThis.webkitAudioContext;
    if (!AudioCtx) return;
    if (!this.audioContext) {
      this.audioContext = new AudioCtx();
      this.audioMasterGain = this.audioContext.createGain();
      this.audioMasterGain.gain.value = this.audioMasterVolume;
      this.audioMasterGain.connect(this.audioContext.destination);
      for (const entry of this.audioHandles.values()) {
        if (!entry.buffer && !entry.decoding && entry.bytes) this.decodeAudioEntry(entry);
      }
    }
    if (this.audioContext.state === "suspended") this.audioContext.resume().catch(() => {});
  }

  decodeAudioEntry(entry) {
    if (!this.audioContext || !entry?.bytes || entry.decoding) return;
    entry.decoding = true;
    const copy = entry.bytes.slice().buffer;
    this.audioContext.decodeAudioData(copy).then(buffer => {
      entry.buffer = buffer;
      entry.decoding = false;
    }).catch(err => {
      entry.decoding = false;
      this.audioError = String(err?.message || err);
    });
  }

  audio(name, a) {
    if (name === "audio_init") {
      this.unlockAudio();
      return (globalThis.AudioContext || globalThis.webkitAudioContext) ? 1 : 0;
    }
    if (name === "audio_shutdown") {
      this.audio("audio_stop_all", []);
      this.audioHandles.clear();
      return;
    }
    if (name === "audio_load" || name === "audio_load_music" || name === "audio_load_sfx") {
      const path = this.readString(a[0]);
      const bytes = this.storedBytes(path);
      if (!bytes) { this.audioError = `audio asset not found: ${path}`; return 0; }
      const id = this.nextAudioHandle++;
      const entry = { path, kind: name === "audio_load_music" ? 1 : 2, bytes, buffer: null, decoding: false, volume: 1, sources: new Set() };
      this.audioHandles.set(id, entry);
      if (this.audioContext) this.decodeAudioEntry(entry);
      return id;
    }
    if (name === "audio_unload") {
      this.audio("audio_stop", [a[0]]);
      this.audioHandles.delete(Number(a[0]));
      return;
    }
    if (name === "audio_play") {
      const entry = this.audioHandles.get(Number(a[0]));
      if (!entry) return 0;
      this.unlockAudio();
      if (!this.audioContext) return 0;
      if (!entry.buffer) { this.decodeAudioEntry(entry); return 0; }
      if (entry.kind === 1) this.audio("audio_stop", [a[0]]);
      const src = this.audioContext.createBufferSource();
      const gain = this.audioContext.createGain();
      src.buffer = entry.buffer;
      src.loop = !!Number(a[1]);
      gain.gain.value = entry.volume;
      src.connect(gain).connect(this.audioMasterGain);
      entry.sources.add(src);
      src.onended = () => entry.sources.delete(src);
      src.start();
      return 1;
    }
    if (name === "audio_stop") {
      const entry = this.audioHandles.get(Number(a[0]));
      if (entry) {
        for (const src of entry.sources) { try { src.stop(); } catch (_) {} }
        entry.sources.clear();
      }
      return;
    }
    if (name === "audio_stop_all") {
      for (const id of this.audioHandles.keys()) this.audio("audio_stop", [id]);
      return;
    }
    if (name === "audio_pause") { this.audioContext?.suspend?.().catch(() => {}); return; }
    if (name === "audio_resume") { this.audioContext?.resume?.().catch(() => {}); return this.audioContext ? 1 : 0; }
    if (name === "audio_set_volume") {
      const entry = this.audioHandles.get(Number(a[0]));
      if (entry) entry.volume = Math.max(0, Math.min(1, Number(a[1])));
      return;
    }
    if (name === "audio_set_master_volume") {
      this.audioMasterVolume = Math.max(0, Math.min(1, Number(a[0])));
      if (this.audioMasterGain) this.audioMasterGain.gain.value = this.audioMasterVolume;
      return;
    }
    if (name === "audio_is_playing") return (this.audioHandles.get(Number(a[0]))?.sources.size || 0) > 0 ? 1 : 0;
    if (name === "audio_duration") return this.audioHandles.get(Number(a[0]))?.buffer?.duration || 0;
    if (name === "audio_position") return 0;
    if (name === "audio_seek") return 0;
    if (name === "audio_last_error") return this.writeString(this.audioError);
    return 0;
  }

  shader(name, a) {
    const metadata = this.shaders.get(Number(a[0]));
    if (name === "shader_entry") return this.writeString(metadata?.name || "main");
    if (name === "shader_transpile" || name === "shader_transpile_stage") return this.writeString(metadata?.wgsl || "");
    if (name === "shader_vertex_stride") return metadata?.stride || 0;
    if (name === "shader_vertex_attr_count") return metadata?.attributes.length || 0;
    if (name === "shader_vertex_attr_offset") return metadata?.attributes[Number(a[1])]?.offset || 0;
    if (name === "shader_vertex_attr_size") return metadata?.attributes[Number(a[1])]?.size || 0;
    throw new Error(`shader intrinsic ${name} may only execute inside pre-transpiled WGSL`);
  }

  bufferUsage() {
    if (!globalThis.GPUBufferUsage) return 0;
    return GPUBufferUsage.COPY_SRC | GPUBufferUsage.COPY_DST | GPUBufferUsage.STORAGE |
      GPUBufferUsage.VERTEX | GPUBufferUsage.INDEX | GPUBufferUsage.INDIRECT;
  }

  createBuffer(size, label, uniform = false) {
    if (!this.device) return 0;
    const usage = uniform
      ? GPUBufferUsage.COPY_DST | GPUBufferUsage.UNIFORM
      : this.bufferUsage();
    return this.put("buffer", this.device.createBuffer({ label, size: align(Math.max(4, Number(size)), 4), usage }));
  }

  ensureEncoder() {
    if (this.device && !this.commandEncoder) this.commandEncoder = this.device.createCommandEncoder();
    return this.commandEncoder;
  }

  formatFor(value, depth = false) {
    if (value === 72) return "depth16unorm";
    if (depth || value === 43) return "depth32float";
    if (value === 10) return "r16float";
    if (value === 17) return "r32float";
    if (value === 23) return "rgba8unorm";
    if (value === 30) return this.rg11Storage ? "rg11b10ufloat" : "rgba16float";
    if (value === 39) return "rgba16float";
    return this.format;
  }

  texture(id) { return this.get(id, "texture"); }

  // The screen pass's depth-stencil buffer, kept at the canvas texture's size.
  screenDepthStencilView(width, height) {
    if (!this.device || typeof GPUTextureUsage === "undefined") return null;
    const current = this.screenDepthStencil;
    if (!current || current.width !== width || current.height !== height) {
      current?.destroy?.();
      this.screenDepthStencil = this.device.createTexture({ label: "screen depth stencil", size: [width, height],
        format: SCREEN_DEPTH_STENCIL_FORMAT, usage: GPUTextureUsage.RENDER_ATTACHMENT });
      this.screenDepthStencilTextureView = this.screenDepthStencil.createView();
    }
    return this.screenDepthStencilTextureView;
  }

  clearBindGroupCaches() {
    if (this.frameBindGroups) {
      for (let i = 0; i < this.frameBindGroups.length; i++) this.frameBindGroups[i].clear();
    }
    this.boundBindGroup = null;
  }

  textureDefaultView(record) {
    if (!record) return null;
    if (record.kind === 3) {
      return (record.defaultView ||= record.texture.createView({ dimension: "2d-array", baseArrayLayer: 0, arrayLayerCount: record.depth }));
    }
    return (record.defaultView ||= record.texture.createView());
  }

  textureLayerView(record, layer) {
    if (!record) return null;
    if (record.kind !== 3 && record.depth <= 1) return this.textureDefaultView(record);
    const idx = Math.max(0, Math.min(record.depth - 1, Math.trunc(Number(layer) || 0)));
    record.layerViews ||= [];
    return (record.layerViews[idx] ||= record.texture.createView({
      dimension: "2d",
      baseArrayLayer: idx,
      arrayLayerCount: 1,
      baseMipLevel: 0,
      mipLevelCount: 1,
    }));
  }

  pipelineId(pipeline) {
    let id = this.pipelineIds.get(pipeline);
    if (!id) {
      id = this.nextPipelineId++;
      this.pipelineIds.set(pipeline, id);
    }
    return id;
  }

  bindGroupLayout0(pipeline) {
    let layout = this.bindGroupLayouts.get(pipeline);
    if (!layout) {
      layout = pipeline.getBindGroupLayout(0);
      this.bindGroupLayouts.set(pipeline, layout);
    }
    return layout;
  }

  flushActiveFrameRing() {
    if (!this.device) return;
    const ring = this.frameIndex % 3;
    for (const page of this.frameRootPages[ring] || []) {
      if (page.dirtyEnd > 0) {
        this.device.queue.writeBuffer(page.buffer, 0, page.shadow, 0, align(page.dirtyEnd, 4));
        page.dirtyEnd = 0;
      }
    }
    const frame = this.frameBuffers[ring];
    if (frame?.dirtyEnd > 0) {
      this.device.queue.writeBuffer(frame.buffer, 0, frame.shadow, 0, align(frame.dirtyEnd, 4));
      frame.dirtyEnd = 0;
    }
  }

  writeFrameRoot(descriptor, byteLen) {
    const ring = this.frameIndex % 3;
    const pages = (this.frameRootPages[ring] ||= []);
    const reserved = Math.max(byteLen, ROOT_BLOCK_BYTES);
    // Keep every root bound by this frame intact until its commands submit.
    let page = pages.find(candidate => align(candidate.offset, 256) + reserved <= candidate.shadow.length);
    if (!page) {
      const size = align(Math.max(ROOT_PAGE_BYTES, reserved), 256);
      const label = `ns frame root page ${ring}:${pages.length}`;
      const buffer = this.device.createBuffer({ label, size, usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST });
      page = { id: this.put("buffer", buffer), buffer, shadow: new Uint8Array(size), offset: 0, dirtyEnd: 0 };
      pages.push(page);
    }
    const offset = align(page.offset, 256);
    page.offset = offset + reserved;
    if (byteLen > 0) {
      page.shadow.set(this.readBytes(descriptor, byteLen), offset);
      page.dirtyEnd = offset + byteLen;
    }
    return (BigInt(page.id) << 32n) | BigInt(offset);
  }

  allocFrameRing(bytes, alignment) {
    if (!this.device) return 0n;
    const ring = this.frameIndex % 3;
    let frame = this.frameBuffers[ring];
    if (!frame) {
      const usage = this.bufferUsage() | GPUBufferUsage.UNIFORM;
      const label = `ns frame ring ${ring}`;
      const buffer = this.device.createBuffer({ label, size: FRAME_RING_BYTES, usage });
      frame = {
        id: this.put("buffer", buffer),
        buffer,
        shadow: new Uint8Array(FRAME_RING_BYTES),
        offset: 0,
        dirtyEnd: 0,
      };
      this.frameBuffers[ring] = frame;
    }
    const alignBytes = alignment || 256;
    frame.offset = align(frame.offset, alignBytes);
    const offset = frame.offset;
    frame.offset += Number(bytes);
    if (frame.offset > FRAME_RING_BYTES) return 0n;
    return (BigInt(frame.id) << 32n) | BigInt(offset);
  }

  setGraphicsPipeline(pipeline) {
    if (!this.pass) return;
    if (this.boundPipeline !== pipeline) {
      this.pass.setPipeline(pipeline);
      this.boundPipeline = pipeline;
      this.boundBindGroup = null;
      this.boundStencilRef = -1;
    }
    if (this.activeStencilFormat) {
      const ref = this.stencilRef || 0;
      if (this.boundStencilRef !== ref) {
        this.pass.setStencilReference(ref);
        this.boundStencilRef = ref;
      }
    }
  }

  stencilFace(state) {
    const ops = ["keep", "zero", "replace", "increment-clamp", "decrement-clamp", "invert", "increment-wrap", "decrement-wrap"];
    return { compare: COMPARE_FUNCTIONS[state.stencilCompare || 0] || "always", passOp: ops[state.stencilPassOp || 0] || "keep",
      failOp: "keep", depthFailOp: "keep" };
  }

  textureView(id) { return this.textureDefaultView(this.texture(id)); }

  graphicsPipeline(shaderHandle = this.currentShader, stateHandle = this.currentState) {
    const shader = this.get(shaderHandle, "shader");
    if (!shader?.vertex || !this.device) return null;
    shader.pipelines ||= new Map();
    const state = this.get(stateHandle, "state") || {};
    const colorFormats = this.activeColorFormats != null ? this.activeColorFormats : [this.format];
    const depthFormat = this.activeDepthFormat || null;
    const stencilFormat = this.activeStencilFormat || null;
    const sampleCount = this.activeSampleCount || 1;
    const screenDepthTest = !!(stencilFormat && this.activeScreenDepthTest);
    const key = `${stateHandle}:${colorFormats.join(",")}:${depthFormat || ""}:${stencilFormat || ""}:${screenDepthTest}:${sampleCount}`;
    if (!shader.pipelines.has(key)) {
      const topology = state.primitive === 1 ? "line-list" : "triangle-list";
      const blend = state.blend === 1
        ? { color: { srcFactor: "src-alpha", dstFactor: "one-minus-src-alpha", operation: "add" },
            alpha: { srcFactor: "one", dstFactor: "one-minus-src-alpha", operation: "add" } }
        : state.blend === 2
          ? { color: { srcFactor: "one", dstFactor: "one-minus-src-alpha", operation: "add" },
              alpha: { srcFactor: "one", dstFactor: "one-minus-src-alpha", operation: "add" } }
          : state.blend === 3
            ? { color: { srcFactor: "src-alpha", dstFactor: "one", operation: "add" },
                alpha: { srcFactor: "one", dstFactor: "one", operation: "add" } }
            : undefined;
      const writeMask = state.colorMask !== undefined ? state.colorMask : 15;
      const targets = colorFormats.map(format => ({ format, ...(blend ? { blend } : {}), ...(writeMask !== 15 ? { writeMask } : {}) }));
      shader.pipelines.set(key, this.device.createRenderPipeline({
        layout: "auto",
        vertex: { module: shader.vertex, entryPoint: shader.vs || "main" },
        ...(shader.fragment ? { fragment: { module: shader.fragment, entryPoint: shader.fs || "main", targets } } : {}),
        primitive: { topology, frontFace: state.winding === 1 ? "cw" : "ccw", cullMode: state.cull === 2 ? "back" : "none" },
        ...(sampleCount > 1 ? { multisample: { count: sampleCount } } : {}),
        ...(depthFormat ? { depthStencil: { format: depthFormat, depthWriteEnabled: !!state.depthWrite, depthCompare: COMPARE_FUNCTIONS[state.depthCompare || 0] || "always" } } : {}),
        ...(stencilFormat ? { depthStencil: { format: stencilFormat,
          depthWriteEnabled: screenDepthTest && !!state.depthWrite,
          depthCompare: screenDepthTest ? COMPARE_FUNCTIONS[state.depthCompare || 0] || "always" : "always",
          stencilFront: this.stencilFace(state), stencilBack: this.stencilFace(state),
          stencilReadMask: 0xff, stencilWriteMask: 0xff } } : {}),
      }));
    }
    return shader.pipelines.get(key);
  }

  rootBinding() {
    if (!this.currentRoot) return null;
    const { id, offset } = this.addressParts(this.currentRoot);
    const buffer = this.get(id, "buffer");
    if (!buffer) return null;
    const framedOffset = this.frameOffset(id, offset, false);
    // The block the shader declares, or the rest of the buffer when the program
    // bound a root of its own that is smaller than one; a shader reading past
    // what it was given is the program's own bug either way.
    const size = Math.min(ROOT_BLOCK_BYTES, Math.max(0, (buffer.size || ROOT_BLOCK_BYTES) - framedOffset));
    return { id, buffer, offset: framedOffset, size: align(Math.max(size, 16), 16) };
  }

  storageSlotCount() {
    if (!this.device) return 0;
    if (this._storageSlotCount >= 0) return this._storageSlotCount;
    const perStage = Number(this.device.limits?.maxStorageBuffersPerShaderStage ?? 8);
    const bindings = Number(this.device.limits?.maxBindingsPerBindGroup ?? 1000) - STORAGE_BINDING_BASE;
    this._storageSlotCount = Math.max(0, Math.min(perStage, bindings));
    return this._storageSlotCount;
  }

  shaderStorageSlots(source) {
    const slots = new Set();
    for (const match of String(source).matchAll(/ns_storage_buffer_(\d+)/g)) slots.add(Number(match[1]));
    return [...slots].sort((a, b) => a - b);
  }

  shaderCalls(source, name) {
    const calls = source.match(new RegExp(`\\b${name}\\s*\\(`, "g"))?.length || 0;
    const definitions = source.match(new RegExp(`\\bfn\\s+${name}\\s*\\(`, "g"))?.length || 0;
    return calls > definitions;
  }

  validateShaderStorageSlots(source, operation) {
    const slots = this.shaderStorageSlots(source);
    const required = slots.length ? slots[slots.length - 1] + 1 : 0;
    const available = this.storageSlotCount();
    if (required <= available) return slots;
    console.error(`Nano Script ${operation}: shader requires ${required} storage slots, but this WebGPU device supports ${available}.`);
    return null;
  }

  bindShaderResources(pass, pipeline, shader) {
    if (!pass || !pipeline || !shader || !this.device?.createBindGroup) return;
    let key = String(this.pipelineId(pipeline));
    let texReadRec = null, texShadowRec = null, texWriteRec = null, texWrite2Rec = null, texMapRec = null, texMaskRec = null;
    if (shader.usesReadTexture) {
      const id = Math.round(this.currentRootWords[0] || 0);
      texReadRec = this.texture(id);
      if (!texReadRec) return;
      key += `|r${id}`;
    }
    if (shader.usesShadowMap) {
      const shadowWord = (shader.usesTextureMap || (this.currentRootWords[2] || 0) > 0)
        ? this.currentRootWords[2]
        : this.currentRootWords[0];
      const id = Math.round(shadowWord || 0);
      texShadowRec = this.texture(id);
      if (!texShadowRec) return;
      key += `|s${id}`;
    }
    if (shader.usesWriteTexture) {
      const id = Math.round(this.currentRootWords[1] || 0);
      texWriteRec = this.texture(id);
      if (!texWriteRec) return;
      key += `|w${id}`;
    }
    if (shader.usesWriteTextureSecondary) {
      const id = Math.round(this.currentRootWords[2] || 0);
      texWrite2Rec = this.texture(id);
      if (!texWrite2Rec) return;
      key += `|W${id}`;
    }
    let root = null;
    if (shader.usesRoot) {
      root = this.rootBinding();
      if (!root) return;
      key += `|u${root.id}:${root.offset}:${root.size}`;
    }
    const slots = shader.storageSlots;
    const slotCount = slots ? slots.length : 0;
    let storages = null;
    if (slotCount > 0) {
      storages = [];
      for (let i = 0; i < slotCount; i++) {
        const slot = slots[i];
        const addr = this.currentStorages?.[slot];
        if (!addr) return;
        const { id, offset } = this.addressParts(addr);
        const buffer = this.get(id, "buffer");
        if (!buffer) return;
        const framedOffset = this.frameOffset(id, offset, false);
        storages.push({ binding: STORAGE_BINDING_BASE + slot, buffer, offset: framedOffset });
        key += `|b${slot}:${id}:${framedOffset}`;
      }
    }
    if (shader.usesTextureMap) {
      const id = Math.round(this.currentRootWords[0] || 0);
      texMapRec = this.texture(id);
      if (!texMapRec) return;
      key += `|t${id}`;
    }
    if (shader.usesMaskMap) {
      const id = Math.round(this.currentRootWords[1] || 0);
      texMaskRec = this.texture(id);
      if (!texMaskRec) return;
      key += `|m${id}`;
    }
    if (key.indexOf("|") === -1 && !shader.usesShadowSampler && !shader.usesTextureSampler && !shader.usesMaskSampler) return;

    const ringCache = this.frameBindGroups[this.frameIndex % 3];
    let bindGroup = ringCache.get(key);
    if (!bindGroup) {
      const entries = [];
      if (texReadRec) entries.push({ binding: 0, resource: this.textureDefaultView(texReadRec) });
      if (texShadowRec) entries.push({ binding: 0, resource: this.textureDefaultView(texShadowRec) });
      if (shader.usesShadowSampler) {
        this.shadowSampler ||= this.device.createSampler({
          compare: "greater-equal",
          minFilter: "linear",
          magFilter: "linear",
          addressModeU: "clamp-to-edge",
          addressModeV: "clamp-to-edge",
        });
        entries.push({ binding: 1, resource: this.shadowSampler });
      }
      if (texWriteRec) entries.push({ binding: 1, resource: this.textureDefaultView(texWriteRec) });
      if (texWrite2Rec) entries.push({ binding: 15, resource: this.textureDefaultView(texWrite2Rec) });
      if (root) entries.push({ binding: 2, resource: { buffer: root.buffer, offset: root.offset, size: root.size } });
      if (storages) {
        for (let i = 0; i < storages.length; i++) {
          const item = storages[i];
          entries.push({ binding: item.binding, resource: { buffer: item.buffer, offset: item.offset } });
        }
      }
      if (texMapRec) entries.push({ binding: 3, resource: this.textureDefaultView(texMapRec) });
      if (shader.usesTextureSampler) {
        this.defaultSampler ||= this.device.createSampler({ minFilter: "linear", magFilter: "linear", addressModeU: "clamp-to-edge", addressModeV: "clamp-to-edge" });
        entries.push({ binding: 4, resource: this.defaultSampler });
      }
      if (texMaskRec) entries.push({ binding: 5, resource: this.textureDefaultView(texMaskRec) });
      if (shader.usesMaskSampler) {
        this.nearestSampler ||= this.device.createSampler({ minFilter: "nearest", magFilter: "nearest", addressModeU: "clamp-to-edge", addressModeV: "clamp-to-edge" });
        entries.push({ binding: 6, resource: this.nearestSampler });
      }
      if (!entries.length) return;
      bindGroup = this.device.createBindGroup({ layout: this.bindGroupLayout0(pipeline), entries });
      if (ringCache.size >= 2048) ringCache.clear();
      ringCache.set(key, bindGroup);
    }
    if (pass === this.pass) {
      if (this.boundBindGroup === bindGroup) return;
      this.boundBindGroup = bindGroup;
    }
    pass.setBindGroup(0, bindGroup);
  }

  // A pass label states what the pass does; WebGPU carries it into error
  // messages and capture tools, so keep a placeholder rather than drop it.
  passLabel(pointer, fallback) {
    return this.readString(Number(pointer || 0)) || fallback;
  }

  gpu(name, a) {
    const view = () => this.view();
    if (name === "gpu_texture_new" || name === "gpu_texture_new_2d" || name === "gpu_texture_none") {
      const values = name === "gpu_texture_none" ? [0, 0, 0, 0, 1, 0, 0, 0] :
        name === "gpu_texture_new_2d" ? [0, a[0], a[1], 1, a[2], a[3], 1, 0] : [0, ...a.slice(0, 7)];
      const label = name === "gpu_texture_new_2d" ? a[4] : a[7];
      if (name !== "gpu_texture_none") values[0] = this.gpu("gpu_texture_create", [...values.slice(1), label]);
      const result = this.allocStruct(32);
      values.forEach((value, i) => view().setUint32(result + i * 4, Number(value), true));
      return result;
    }
    if (name === "gpu_texture_valid") return view().getUint32(Number(a[0]), true) !== 0 ? 1 : 0;
    if (name === "gpu_texture_bytes") {
      const p = Number(a[0]);
      return BigInt(this.gpu("gpu_pixel_format_surface_pitch", [view().getInt32(p + 16, true), view().getInt32(p + 4, true), view().getInt32(p + 8, true), 1]));
    }
    if (name === "gpu_texture_update" || name === "gpu_texture_update_all") {
      const p = Number(a[0]), size = name === "gpu_texture_update_all" ? this.gpu("gpu_texture_bytes", [p]) : a[4];
      this.gpu("gpu_texture_upload", [view().getUint32(p, true), name === "gpu_texture_update_all" ? 0 : a[1], name === "gpu_texture_update_all" ? 0 : a[2], name === "gpu_texture_update_all" ? a[1] : a[3], size]);
      return;
    }
    if (name === "gpu_texture_release") { this.gpu("gpu_texture_destroy", [view().getUint32(Number(a[0]), true)]); return; }
    if (name === "gpu_sampler_new") {
      const id = this.gpu("gpu_sampler_create", a), result = this.allocStruct(36);
      view().setUint32(result, Number(id), true);
      a.forEach((value, i) => view().setInt32(result + 4 + i * 4, Number(value), true));
      return result;
    }
    if (name === "gpu_sampler_valid") return view().getUint32(Number(a[0]), true) !== 0 ? 1 : 0;
    if (name === "gpu_sampler_release") { this.gpu("gpu_sampler_destroy", [view().getUint32(Number(a[0]), true)]); return; }
    if (name === "gpu_render_state_new") {
      const id = this.gpu("gpu_state_create", a), result = this.allocStruct(32);
      view().setUint32(result, Number(id), true);
      a.forEach((value, i) => view().setInt32(result + 4 + i * 4, Number(value), true));
      return result;
    }
    if (name === "gpu_render_state_bind") { this.gpu("gpu_set_state", [view().getUint32(Number(a[0]), true)]); return; }
    if (name === "gpu_memory_alloc") {
      const result = this.allocStruct(24), address = this.gpu("gpu_malloc", a);
      view().setBigUint64(result, BigInt(address), true); view().setBigUint64(result + 8, BigInt(a[0]), true); view().setUint32(result + 16, Number(a[1]), true);
      return result;
    }
    if (name === "gpu_memory_valid") return view().getBigUint64(Number(a[0]), true) !== 0n ? 1 : 0;
    if (name === "gpu_memory_at") {
      const p = Number(a[0]), offset = BigInt(a[1]), size = view().getBigUint64(p + 8, true);
      return offset < size ? view().getBigUint64(p, true) + offset : 0n;
    }
    if (name === "gpu_memory_write" || name === "gpu_memory_read") {
      const p = Number(a[0]), offset = BigInt(a[1]), size = BigInt(a[3]), extent = view().getBigUint64(p + 8, true);
      if (offset + size > extent) return name === "gpu_memory_read" ? 0 : undefined;
      return this.gpu(name === "gpu_memory_read" ? "gpu_read" : "gpu_write", [view().getBigUint64(p, true) + offset, a[2], a[3]]);
    }
    if (name === "gpu_memory_free") { this.gpu("gpu_free", [view().getBigUint64(Number(a[0]), true)]); return; }
    if (name === "gpu_shader_graphics" || name === "gpu_shader_compute") {
      const compute = name === "gpu_shader_compute", first = this.shaders.get(Number(a[0])), second = compute ? null : this.shaders.get(Number(a[1]));
      if (!first || (!compute && !second)) return 0;
      const id = compute ? this.gpu("gpu_shader_compute_create", [this.writeString(first.wgsl), this.writeString(first.name)]) :
        this.gpu("gpu_shader_graphics_create", [this.writeString(first.wgsl), this.writeString(second.wgsl), this.writeString(first.name), this.writeString(second.name)]);
      const result = this.allocStruct(64);
      view().setUint32(result, Number(id), true); view().setUint32(result + 4, compute ? 1 : 0, true);
      view().setUint32(result + 16, this.writeString("wgsl", true), true);
      view().setUint32(result + 32, this.writeString(first.name, true), true);
      view().setUint32(result + 48, this.writeString(second?.name || "", true), true);
      return result;
    }
    if (name === "gpu_shader_valid") return view().getUint32(Number(a[0]), true) !== 0 ? 1 : 0;
    if (name === "gpu_shader_bind") { this.gpu("gpu_set_shader", [view().getUint32(Number(a[0]), true)]); return; }
    if (name === "gpu_shader_release") { this.gpu("gpu_shader_destroy", [view().getUint32(Number(a[0]), true)]); return; }
    if (name === "gpu_pass_begin_target") {
      const color = Number(a[1]), depth = Number(a[2]);
      this.gpu("gpu_pass_begin", [a[0], view().getUint32(color, true), 0, 0, 0, view().getUint32(depth, true), a[3], ...a.slice(4)]);
      const width = view().getInt32(color + 4, true), height = view().getInt32(color + 8, true);
      if (width > 0 && height > 0) this.gpu("gpu_set_viewport", [0, 0, width, height]);
      return;
    }
    if (name === "gpu_request_default_device") return 0;
    if (name === "gpu_request_device") {
      const owner = Number(a[0] || 0);
      if (owner && !this.views.has(owner)) return 0;
      if (owner) { this.activeView = owner; this.syncView(owner); }
      return this.hasDevice() ? 1 : 0;
    }
    if (name === "gpu_destroy_device") {
      this.resources.clear();
      this.clearBindGroupCaches();
      this.frameBuffers.length = 0;
      this.frameRootPages.length = 0;
      return;
    }
    // MetalFX is optional; portable callers keep their normal rendering path.
    if (name === "gpu_fx_supported" || name === "gpu_fx_create" || name === "gpu_fx_encode") return 0;
    if (name === "gpu_fx_destroy") return;
    if (name === "gpu_shader_target") return this.writeString("wgsl");
    if (name === "gpu_caps") return this.device ? 2 | 4 | (this.nativeF16 ? 32 : 0) : 0;
    if (name === "gpu_storage_slot_count") return this.storageSlotCount();
    if (name === "gpu_texture_load_cooked") return 0; // Browser bundles retain source images.
    if (name === "gpu_texture_create") {
      const label = this.readString(a[7]);
      if (!this.device || !label) return 0;
      const depth = Math.max(1, Number(a[2]));
      const formatArg = a[3];
      const usageFlags = Number(a[4] || 0);
      const width = Math.max(1, Number(a[0])), height = Math.max(1, Number(a[1]));
      const format = this.formatFor(formatArg);
      const isDepth = format.startsWith("depth");
      const transient = !!(usageFlags & 4) && !(usageFlags & 3);
      const texture = this.device.createTexture({
        label,
        size: [width, height, depth],
        format,
        usage: transient
          ? GPUTextureUsage.RENDER_ATTACHMENT
          : isDepth
            ? GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.RENDER_ATTACHMENT
            : GPUTextureUsage.COPY_DST | GPUTextureUsage.COPY_SRC | GPUTextureUsage.TEXTURE_BINDING |
              (format === "r16float" ? 0 : GPUTextureUsage.STORAGE_BINDING) | GPUTextureUsage.RENDER_ATTACHMENT,
        mipLevelCount: Math.max(1, Number(a[5])),
      });
      const kind = Number(a[6] || 0);
      return this.put("texture", { texture, width, height, depth, kind, format, sampleCount: 1, transient });
    }
    if (name === "gpu_texture_create_msaa") {
      const label = this.readString(a[4]);
      const width = Number(a[0]), height = Number(a[1]);
      const sampleCount = Number(a[3]);
      if (!this.device || !label || width <= 0 || height <= 0) return 0;
      if (sampleCount !== 1 && sampleCount !== 4) return 0;
      const format = this.formatFor(a[2]);
      const texture = this.device.createTexture({
        label,
        size: [width, height, 1],
        format,
        sampleCount,
        usage: GPUTextureUsage.RENDER_ATTACHMENT,
        mipLevelCount: 1,
      });
      return this.put("texture", { texture, width, height, depth: 1, format, sampleCount, transient: true });
    }
    if (name === "gpu_texture_destroy") {
      this.texture(a[0])?.texture.destroy(); this.drop(a[0]); this.clearBindGroupCaches(); return;
    }
    if (name === "gpu_texture_upload") {
      const record = this.texture(a[0]);
      if (!record || !this.device?.queue.writeTexture) return;
      const dataArg = a[3];
      const sizeArg = a[4];
      const bytes = this.readBytes(dataArg, Number(sizeArg));
      const bytesPerRow = Math.max(4, record.width * 4);
      this.device.queue.writeTexture(
        { texture: record.texture, mipLevel: Number(a[1]), origin: [0, 0, Number(a[2])] },
        bytes, { bytesPerRow, rowsPerImage: record.height }, [record.width, record.height, 1],
      );
      return;
    }
    if (name === "gpu_sampler_create") {
      if (!this.device) return 0;
      const filter = (v) => Number(v) ? "linear" : "nearest";
      return this.put("sampler", this.device.createSampler({ minFilter: filter(a[0]), magFilter: filter(a[1]), mipmapFilter: filter(a[2]) }));
    }
    if (name === "gpu_sampler_destroy") { this.drop(a[0]); return; }
    if (name === "gpu_shader_graphics_create") {
      if (!this.device) return 0;
      const vertexSource = this.readString(a[0]), fragmentSource = this.readString(a[1]);
      const vertexStorages = this.validateShaderStorageSlots(vertexSource, "gpu_shader_graphics_create");
      const fragmentStorages = fragmentSource ? this.validateShaderStorageSlots(fragmentSource, "gpu_shader_graphics_create") : [];
      if (!vertexStorages || !fragmentStorages) return 0;
      const vertex = this.device.createShaderModule({ code: vertexSource });
      const fragment = fragmentSource ? this.device.createShaderModule({ code: fragmentSource }) : null;
      const stages = [["vertex", vertex, vertexSource]];
      if (fragment) stages.push(["fragment", fragment, fragmentSource]);
      for (const [stage, module, stageSource] of stages) {
        module.getCompilationInfo?.().then(info => {
          for (const message of info.messages || []) {
            if (message.type === "error") {
              const context = stageSource.split("\n").slice(Math.max(0, message.lineNum - 2), message.lineNum + 1).join("\n");
              console.error(`Nano Script ${stage} WGSL ${message.lineNum}:${message.linePos}: ${message.message}\n${context}`);
            }
            else if (message.type === "warning") console.warn(`Nano Script ${stage} WGSL ${message.lineNum}:${message.linePos}: ${message.message}`);
          }
        });
      }
      const source = `${vertexSource}\n${fragmentSource}`;
      return this.put("shader", {
        vertex, fragment, source,
        vs: this.readString(a[2]) || "main", fs: this.readString(a[3]) || "main",
        usesRoot: source.includes("ns_root_block"),
        usesReadTexture: source.includes("ns_read_texture"),
        usesWriteTexture: source.includes("ns_write_texture"),
        usesWriteTextureSecondary: source.includes("ns_secondary_write_texture"),
        storageSlots: [...new Set([...vertexStorages, ...fragmentStorages])].sort((x, y) => x - y),
        usesShadowMap: source.includes("ns_shadow_map"),
        usesShadowSampler: source.includes("ns_shadow_sampler"),
        usesTextureMap: source.includes("ns_texture_map"),
        usesTextureSampler: this.shaderCalls(source, "ns_texture_sample") || this.shaderCalls(source, "ns_texture_array_sample"),
        usesMaskMap: source.includes("ns_mask_map"),
        usesMaskSampler: this.shaderCalls(source, "ns_mask_sample"),
      });
    }
    if (name === "gpu_shader_compute_create") {
      if (!this.device) return 0;
      let source = this.readString(a[0]);
      if (!this.rg11Storage) {
        source = source.replace("requires texture_formats_tier1;", "").replaceAll("rg11b10ufloat", "rgba16float");
      }
      const storageSlots = this.validateShaderStorageSlots(source, "gpu_shader_compute_create");
      if (!storageSlots) return 0;
      const entry = this.readString(a[1]) || "main";
      const workgroupSize = computeWorkgroupSize(source, entry);
      source = specializeComputeSource(source, this.nativeF16);
      const compute = this.device.createShaderModule({ code: source });
      compute.getCompilationInfo?.().then(info => {
        for (const message of info.messages || []) {
          if (message.type === "error") {
            const context = source.split("\n").slice(Math.max(0, message.lineNum - 2), message.lineNum + 1).join("\n");
            console.error(`Nano Script WGSL ${message.lineNum}:${message.linePos}: ${message.message}\n${context}`);
          }
          else if (message.type === "warning") console.warn(`Nano Script WGSL ${message.lineNum}:${message.linePos}: ${message.message}`);
        }
      });
      return this.put("shader", {
        compute, source,
        cs: entry, workgroupSize,
        usesRoot: source.includes("ns_root_block"),
        usesReadTexture: source.includes("ns_read_texture"),
        usesWriteTexture: source.includes("ns_write_texture"),
        usesWriteTextureSecondary: source.includes("ns_secondary_write_texture"),
        storageSlots,
        usesTextureMap: source.includes("ns_texture_map"),
        usesTextureSampler: this.shaderCalls(source, "ns_texture_sample") || this.shaderCalls(source, "ns_texture_array_sample"),
        usesMaskMap: source.includes("ns_mask_map"),
        usesMaskSampler: this.shaderCalls(source, "ns_mask_sample"),
      });
    }
    if (name === "gpu_shader_destroy") { this.drop(a[0]); this.clearBindGroupCaches(); return; }
    if (name === "gpu_state_create") return this.put("state", { primitive: Number(a[0]), cull: Number(a[1]), winding: Number(a[2]), depthCompare: Number(a[3]), depthWrite: !!a[4], blend: Number(a[5]), colorMask: Number(a[6]), stencilCompare: 0, stencilPassOp: 0 });
    if (name === "gpu_state_stencil") {
      const base = this.get(a[0], "state");
      return base ? this.put("state", { ...base, stencilCompare: Number(a[1]), stencilPassOp: Number(a[2]) }) : 0;
    }
    if (name === "gpu_set_stencil_ref") {
      this.stencilRef = Number(a[0]) & 0xff;
      if (this.pass && this.activeStencilFormat) this.pass.setStencilReference(this.stencilRef);
      return;
    }
    if (name === "gpu_set_shader") { this.currentShader = Number(a[0]); return; }
    if (name === "gpu_set_state") { this.currentState = Number(a[0]); return; }
    if (name === "gpu_screen_pass_begin" || name === "gpu_screen_pass_begin_depth") {
      if (!this.device || !this.context) return;
      this.ensureEncoder();
      const depth = name === "gpu_screen_pass_begin_depth";
      const target = this.context.getCurrentTexture();
      const screenDepth = this.screenDepthStencilView(target.width, target.height);
      const first = !this.screenPassCount;
      // The frame's first depth screen pass clears depth; a pass before it
      // clears it too (WebGPU has no don't-care load), every later one keeps it.
      const clearDepth = first || (depth && !this.screenDepthCleared);
      if (first) this.screenDepthCleared = false;
      if (depth && clearDepth) this.screenDepthCleared = true;
      this.pass = this.commandEncoder.beginRenderPass({ label: this.passLabel(a[0], "screen pass"), colorAttachments: [{
        view: target.createView(),
        clearValue: { r: a[1], g: a[2], b: a[3], a: a[4] }, loadOp: "clear", storeOp: "store",
      }], ...(screenDepth ? { depthStencilAttachment: {
        view: screenDepth,
        depthClearValue: depth ? Number(a[5]) : 0, depthLoadOp: clearDepth ? "clear" : "load", depthStoreOp: "store",
        stencilClearValue: 0, stencilLoadOp: first ? "clear" : "load", stencilStoreOp: "store",
      } } : {}) });
      this.screenPassCount = (this.screenPassCount || 0) + 1;
      this.activeColorFormats = [this.format];
      this.activeDepthFormat = null;
      this.activeStencilFormat = screenDepth ? SCREEN_DEPTH_STENCIL_FORMAT : null;
      this.activeSampleCount = 1;
      this.activeScreenDepthTest = depth;
      this.boundPipeline = null;
      this.boundBindGroup = null;
      this.boundIndexBuf = null;
      this.boundStencilRef = -1;
      return;
    }
    if (name === "gpu_pass_begin" || name === "gpu_pass_begin_layer") {
      if (!this.device) return;
      this.ensureEncoder();
      const hasLayer = name === "gpu_pass_begin_layer";
      const layer = hasLayer ? Number(a[6] || 0) : 0;
      const base = hasLayer ? 7 : 6;
      const loadFlags = Number(a[base]);
      const colorAttachments = [];
      const colorFormats = [];
      for (let i = 0; i < 4; i++) {
        const texture = this.texture(a[1 + i]);
        const view = this.textureLayerView(texture, layer);
        if (view) {
          colorAttachments.push({ view, clearValue: { r: a[base + 1], g: a[base + 2], b: a[base + 3], a: a[base + 4] }, loadOp: ((loadFlags >> (i * 2)) & 3) === 1 ? "load" : "clear", storeOp: texture.transient ? "discard" : "store" });
          colorFormats.push(texture.format);
        }
      }
      const depthTexture = this.texture(a[5]);
      const depthView = this.textureLayerView(depthTexture, layer);
      this.activeColorFormats = colorFormats;
      this.activeDepthFormat = depthTexture?.format || null;
      this.activeStencilFormat = null;
      this.activeSampleCount = 1;
      this.pass = this.commandEncoder.beginRenderPass({ label: this.passLabel(a[0], "render pass"), colorAttachments, ...(depthView ? { depthStencilAttachment: { view: depthView, depthClearValue: a[base + 5], depthLoadOp: ((loadFlags >> 8) & 3) === 1 ? "load" : "clear", depthStoreOp: depthTexture.transient ? "discard" : "store" } } : {}) });
      this.boundPipeline = null;
      this.boundBindGroup = null;
      this.boundIndexBuf = null;
      this.boundStencilRef = -1;
      return;
    }
    if (name === "gpu_pass_begin_msaa") {
      if (!this.device) return;
      const msaa = this.texture(a[1]);
      const resolve = this.texture(a[2]);
      if (!msaa || !resolve || !(msaa.sampleCount > 1) || resolve.sampleCount !== 1) return;
      if (msaa.width !== resolve.width || msaa.height !== resolve.height || msaa.format !== resolve.format) return;
      const depthTexture = a[3] ? this.texture(a[3]) : null;
      if (a[3] && (!depthTexture || depthTexture.sampleCount !== msaa.sampleCount || depthTexture.width !== msaa.width || depthTexture.height !== msaa.height)) return;
      this.ensureEncoder();
      const depthView = this.textureDefaultView(depthTexture);
      this.activeColorFormats = [msaa.format];
      this.activeDepthFormat = depthTexture?.format || null;
      this.activeStencilFormat = null;
      this.activeSampleCount = msaa.sampleCount;
      this.pass = this.commandEncoder.beginRenderPass({
        label: this.passLabel(a[0], "msaa render pass"),
        colorAttachments: [{
          view: this.textureDefaultView(msaa),
          resolveTarget: this.textureDefaultView(resolve),
          clearValue: { r: a[5], g: a[6], b: a[7], a: a[8] },
          loadOp: "clear",
          storeOp: "discard",
        }],
        ...(depthView ? { depthStencilAttachment: {
          view: depthView,
          depthClearValue: a[9],
          depthLoadOp: "clear",
          depthStoreOp: "discard",
        } } : {}),
      });
      this.boundPipeline = null;
      this.boundBindGroup = null;
      this.boundIndexBuf = null;
      this.boundStencilRef = -1;
      return;
    }
    if (name === "gpu_set_viewport") { this.pass?.setViewport(Number(a[0]), Number(a[1]), Number(a[2]), Number(a[3]), 0, 1); return; }
    if (name === "gpu_set_scissor") { this.pass?.setScissorRect(Number(a[0]), Number(a[1]), Number(a[2]), Number(a[3])); return; }
    if (name === "gpu_pass_end") {
      this.pass?.end();
      this.pass = null;
      this.boundPipeline = null;
      this.boundBindGroup = null;
      this.boundIndexBuf = null;
      return;
    }
    if (name === "gpu_wait_idle") return;
    if (name === "gpu_set_hud") return;
    if (name === "gpu_commit") {
      if (this.pass) this.gpu("gpu_pass_end", []);
      this.flushActiveFrameRing();
      if (this.commandEncoder && this.device) this.device.queue.submit([this.commandEncoder.finish()]);
      this.commandEncoder = null;
      this.screenPassCount = 0;
      for (const framed of this.framedBuffers.values()) framed.wroteThisFrame = false;
      this.frameIndex++;
      const nextRing = this.frameIndex % 3;
      const nextFrame = this.frameBuffers[nextRing];
      if (nextFrame) nextFrame.offset = 0;
      for (const page of this.frameRootPages[nextRing] || []) page.offset = 0;
      return;
    }
    if (name === "gpu_draw_vertices") {
      const pipeline = this.graphicsPipeline(), shader = this.get(this.currentShader, "shader");
      if (pipeline && this.pass) {
        this.setGraphicsPipeline(pipeline);
        this.bindShaderResources(this.pass, pipeline, shader);
      }
      this.pass?.draw(Number(a[1]), Number(a[2]) || 1, Number(a[0]), 0); return;
    }
    if (name === "gpu_draw_indexed") {
      const { id, offset } = this.addressParts(a[0]);
      const buffer = this.get(id, "buffer");
      const pipeline = this.graphicsPipeline(), shader = this.get(this.currentShader, "shader");
      if (pipeline && this.pass) {
        this.setGraphicsPipeline(pipeline);
        this.bindShaderResources(this.pass, pipeline, shader);
      }
      if (buffer && this.pass) {
        const idxFmt = Number(a[1]) === 2 ? "uint32" : "uint16";
        const idxOff = this.frameOffset(id, offset, false);
        if (this.boundIndexBuf !== buffer || this.boundIndexFmt !== idxFmt || this.boundIndexOff !== idxOff) {
          this.pass.setIndexBuffer(buffer, idxFmt, idxOff);
          this.boundIndexBuf = buffer;
          this.boundIndexFmt = idxFmt;
          this.boundIndexOff = idxOff;
        }
        this.pass.drawIndexed(Number(a[2]), Number(a[3]) || 1, 0, Number(a[4]), 0);
      }
      return;
    }
    if (name === "gpu_draw_indirect") {
      const { id, offset } = this.addressParts(a[0]);
      const buffer = this.get(id, "buffer"), count = Number(a[1]), stride = Math.max(16, Number(a[2]));
      const pipeline = this.graphicsPipeline(), shader = this.get(this.currentShader, "shader");
      if (pipeline && this.pass) {
        this.setGraphicsPipeline(pipeline);
        this.bindShaderResources(this.pass, pipeline, shader);
      }
      const base = this.frameOffset(id, offset, false);
      if (buffer && this.pass?.drawIndirect) for (let i = 0; i < count; i++) this.pass.drawIndirect(buffer, base + i * stride);
      return;
    }
    if (name === "gpu_dispatch") {
      const shader = this.get(this.currentShader, "shader");
      const extent = a.slice(1, 4).map(Number);
      if (!shader?.compute || !this.device || extent.some(axis => axis <= 0)) return;
      if (!shader.workgroupSize) {
        console.error("Nano Script WebGPU: gpu_dispatch requires a literal @workgroup_size on the compute entry");
        return;
      }
      const groups = extent.map((axis, i) => Math.ceil(axis / shader.workgroupSize[i]));
      shader.pipeline ||= this.device.createComputePipeline({ layout: "auto", compute: { module: shader.compute, entryPoint: shader.cs } });
      const encoder = this.ensureEncoder(), pass = encoder.beginComputePass({ label: this.passLabel(a[0], "compute pass") });
      pass.setPipeline(shader.pipeline);
      this.bindShaderResources(pass, shader.pipeline, shader);
      pass.dispatchWorkgroups(...groups); pass.end(); return;
    }
    if (name === "gpu_dispatch_indirect") {
      const shader = this.get(this.currentShader, "shader"), address = this.addressParts(a[1]), buffer = this.get(address.id, "buffer");
      if (!shader?.compute || !buffer || !this.device) return;
      if (!shader.workgroupSize) {
        console.error("Nano Script WebGPU: gpu_dispatch_indirect requires a literal @workgroup_size on the compute entry");
        return;
      }
      shader.pipeline ||= this.device.createComputePipeline({ layout: "auto", compute: { module: shader.compute, entryPoint: shader.cs } });
      const encoder = this.ensureEncoder(), pass = encoder.beginComputePass({ label: this.passLabel(a[0], "compute pass") });
      pass.setPipeline(shader.pipeline);
      this.bindShaderResources(pass, shader.pipeline, shader);
      pass.dispatchWorkgroupsIndirect(buffer, this.frameOffset(address.id, address.offset, false));
      pass.end();
      return;
    }
    if (name === "gpu_malloc") {
      const label = this.readString(a[2]);
      if (!label) return 0n;
      const frames = (Number(a[1]) & 2) !== 0;
      const logical = frames ? align(Math.max(4, Number(a[0])), 256) : Number(a[0]);
      const id = this.createBuffer(frames ? logical * 3 : logical, label);
      if (frames) this.framedBuffers.set(id, { logical, lastSection: 0, wroteThisFrame: false });
      return BigInt(id) << 32n;
    }
    if (name === "gpu_frame_alloc") {
      return this.allocFrameRing(Number(a[0]), Number(a[1]) || 256);
    }
    if (name === "gpu_frame_write") {
      const address = this.allocFrameRing(a[1], 0);
      if (address) this.gpu("gpu_write", [address, a[0], a[1]]);
      return address || 0n;
    }
    if (name === "gpu_free") {
      const { id } = this.addressParts(a[0]);
      this.get(id, "buffer")?.destroy();
      this.framedBuffers.delete(id);
      this.drop(id);
      this.clearBindGroupCaches();
      return;
    }
    if (name === "gpu_write") {
      const { id, offset } = this.addressParts(a[0]);
      const byteLen = Number(a[2]);
      const activeRing = this.frameBuffers[this.frameIndex % 3];
      if (activeRing && id === activeRing.id && offset + byteLen <= FRAME_RING_BYTES) {
        activeRing.shadow.set(this.readBytes(a[1], byteLen), offset);
        activeRing.dirtyEnd = Math.max(activeRing.dirtyEnd, offset + byteLen);
        return;
      }
      const buffer = this.get(id, "buffer");
      if (buffer && this.device) this.device.queue.writeBuffer(buffer, this.frameOffset(id, offset, true), this.readBytes(a[1], byteLen)); return;
    }
    if (name === "gpu_set_root") {
      this.currentRoot = BigInt(a[0]);
      this.currentRootSize = 0;
      this.currentRootWords.fill(0);
      return;
    }
    if (name === "gpu_set_storage") {
      this.currentStorages ||= [];
      this.currentStorages[0] = BigInt(a[0]);
      return;
    }
    // WGSL has no ns_texture_table form yet; the browser's ui is Canvas 2D
    // and never asks for one, so the binding is accepted and ignored.
    if (name === "gpu_set_texture_table") return;
    if (name === "gpu_set_storage_at") {
      const index = Number(a[0]);
      if (index < 0 || index >= this.storageSlotCount()) return;
      this.currentStorages ||= [];
      this.currentStorages[index] = BigInt(a[1]);
      return;
    }
    if (name === "gpu_set_root_data") {
      if (!this.device) return;
      const byteLen = Number(a[1]);
      // The whole declared block is reserved even when the pass uploads less of
      // it, because the bind group covers the block the shader declares and a
      // range running past the ring would be refused.
      const address = this.writeFrameRoot(a[0], byteLen);
      const v = this.view();
      const desc = Number(a[0]) >>> 0;
      const dataPtr = desc ? v.getUint32(desc, true) : 0;
      const words = dataPtr ? Math.min(4, Math.floor(byteLen / 4)) : 0;
      for (let i = 0; i < words; i++) this.currentRootWords[i] = v.getFloat32(dataPtr + i * 4, true);
      for (let i = words; i < 4; i++) this.currentRootWords[i] = 0;
      this.currentRoot = address;
      this.currentRootSize = byteLen;
      return;
    }
    if (name === "gpu_read") return 0;
    if (name === "gpu_draw_indirect" || name === "gpu_dispatch_indirect" ||
        name === "gpu_signal_after" || name === "gpu_wait_before" || name === "gpu_set_root" ||
        name === "gpu_set_root_data" || name === "gpu_set_viewport" || name === "gpu_set_scissor") return;
    if (name === "gpu_pixel_format_size") return pixelFormatSize(Number(a[0]));
    if (name === "gpu_pixel_format_row_pitch") return align(pixelFormatRowBytes(Number(a[0]), Number(a[1])), Math.max(1, Number(a[2])));
    if (name === "gpu_pixel_format_surface_pitch") {
      const format = Number(a[0]);
      return align(pixelFormatRowBytes(format, Number(a[1])), Math.max(1, Number(a[3]))) * pixelFormatRowCount(format, Number(a[2]));
    }
    if (name.startsWith("gpu_destroy_")) { this.drop(a[0]); return; }
    // Capability-dependent resource combinations are safe no-ops
    // when there is no device. A device-backed implementation must explicitly
    // add them above so accidental rendering omissions remain visible.
    if (!this.device) return name.includes("create") ? 0 : undefined;
    throw new Error(`WebGPU middleware does not implement ${name}`);
  }
}

function reloadOverlay() {
  let overlay = document.getElementById("__ns-build-error");
  if (!overlay) {
    overlay = document.createElement("div");
    overlay.id = "__ns-build-error";
    overlay.style.cssText = "position:fixed;inset:0 auto auto 0;z-index:2147483647;background:#7f1d1d;color:white;padding:12px 16px;font:14px ui-monospace,monospace;white-space:pre-wrap";
    document.body.append(overlay);
  }
  overlay.textContent = "Nano Script rebuild failed. See terminal diagnostics.";
}

function connectReloadSocket() {
  const protocol = location.protocol === "https:" ? "wss:" : "ws:";
  const socket = new WebSocket(`${protocol}//${location.host}/__ns/reload`);
  socket.onmessage = ({ data }) => {
    try {
      const message = JSON.parse(data);
      if (message.type === "reload") location.reload();
      if (message.type === "build-error") reloadOverlay();
    } catch (_) { /* Ignore application WebSocket traffic on this private route. */ }
  };
  socket.onclose = () => setTimeout(connectReloadSocket, 500);
}

function isLoopbackPage() {
  return location.hostname === "localhost" || location.hostname === "127.0.0.1" || location.hostname === "::1";
}

async function compileBrowserModule(wasmURL, cache) {
  const response = await fetch(wasmURL, { cache });
  if (!response.ok) throw new Error(`failed to fetch ${wasmURL}: ${response.status}`);
  return WebAssembly.compileStreaming
    ? WebAssembly.compileStreaming(Promise.resolve(response))
    : WebAssembly.compile(await response.arrayBuffer());
}

export async function boot(wasmURL, options = {}) {
  const canvas = document.getElementById("ns-canvas") || document.querySelector("canvas");
  if (!canvas) throw new Error("Nano Script Wasm shell requires a canvas");
  // Connect before compiling so a page that loaded a temporarily invalid
  // artifact can still recover after the next successful rebuild.
  if (isLoopbackPage()) connectReloadSocket();
  const runtime = new NSBrowserRuntime(canvas);
  runtime.env = options.env;
  runtime.maxPixelRatio = options.maxPixelRatio;
  const initialize = async () => {
    const module = await compileBrowserModule(wasmURL, options.wasmCache ?? "no-store");
    runtime.loadShaders(module);
    const imports = WebAssembly.Module.imports(module);
    const usesUI = imports.some(item => item.module === "ui");
    const usesGPU = imports.some(item => item.module === "gpu");
    const instance = await WebAssembly.instantiate(module, runtime.importsFor(module));
    runtime.instance = instance;
    runtime.memory = instance.exports.memory;
    runtime.usesGPU = usesGPU;
    if (usesGPU || !usesUI || options.webgpuUI) await runtime.initializeGPU();
    if (usesUI && options.webgpuUI) await runtime.initializeWebGPUUI(options.webgpuUI.fonts);
    else if (usesUI) runtime.initializeCanvasUI();
    return { module, instance };
  };
  // Asset loading and host preparation can overlap Wasm and WebGPU startup.
  const [{ module, instance }] = await Promise.all([
    initialize(),
    runtime.preloadFiles(options.assets || [], {
      cache: options.assetCache,
      onAssetLoaded: options.onAssetLoaded,
      onAssetProgress: options.onAssetProgress,
    }),
    Promise.resolve().then(() => options.prepare?.()),
  ]);
  instance.exports.__ns_init?.();
  const status = instance.exports.main?.();
  if (typeof status === "number" && status !== 0) console.warn(`Nano Script main returned ${status}`);
  if (typeof instance.exports.frame === "function") {
    let gpuPending = false;
    const frame = (time) => {
      if (runtime.closed) return;
      if (!gpuPending) {
        const started = options.paceGPU ? performance.now() : 0;
        const submitted = runtime.frameIndex;
        const [width, height] = runtime.resizeCanvas();
        instance.exports.frame(time, width, height);
        if (runtime.uiGPU && runtime.commandEncoder) runtime.gpu("gpu_commit", []);
        if (options.paceGPU && runtime.frameIndex !== submitted && runtime.device?.queue.onSubmittedWorkDone) {
          gpuPending = true;
          runtime.device.queue.onSubmittedWorkDone().then(() => {
            instance.exports.gpu_frame_time?.(performance.now() - started);
          }, () => {}).finally(() => { gpuPending = false; });
        }
      }
      requestAnimationFrame(frame);
    };
    requestAnimationFrame(frame);
  }
  return { module, instance, runtime };
}

export { NSBrowserRuntime };
