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
    const encoder = rt.ensureEncoder ? rt.ensureEncoder() : (rt.commandEncoder ||= this.device.createCommandEncoder());
    const pass = encoder.beginRenderPass({ label: "Nano Script UI", colorAttachments: [{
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

Object.assign(NSBrowserRuntime.prototype, {
  async initializeWebGPUUI(fonts) {
    if (!this.device || !this.context) throw new Error("Nano Script UI requires WebGPU");
    this.uiCanvas = this.createUIOverlay();
    const context = this.uiCanvas?.getContext("webgpu");
    if (!context) throw new Error("Could not create the Nano Script WebGPU UI surface");
    this.uiGPU = new NSWebGPUUI(this, this.uiCanvas, context);
    this.safeAreaDirty = true;
    this.resizeCanvas();
    await this.uiGPU.loadFonts(fonts);
  },
});
