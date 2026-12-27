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
    const module = this.runtime.getOrCreateShaderModule
      ? this.runtime.getOrCreateShaderModule(GPU_UI_SOURCE, "ui_webgpu", "ui")
      : this.device.createShaderModule({ label: "Nanoscript UI shaders", code: GPU_UI_SOURCE });
    const blend = { srcFactor: "one", dstFactor: "one-minus-src-alpha", operation: "add" };
    this.pipelineDesc = {
      label: "Nanoscript UI pipeline", layout: "auto",
      vertex: { module, entryPoint: "ui_vertex" },
      fragment: { module, entryPoint: "ui_fragment", targets: [{ format: this.format, blend: { color: blend, alpha: blend } }] },
    };
    this.pipeline = null;
    this.pipelineReady = typeof this.device.createRenderPipelineAsync === "function"
      ? this.device.createRenderPipelineAsync(this.pipelineDesc).then(p => {
          this.pipeline ||= p;
          return this.pipeline;
        }, err => {
          console.error("Nanoscript UI pipeline async compile failed:", err);
          return null;
        })
      : Promise.resolve().then(() => (this.pipeline = this.device.createRenderPipeline(this.pipelineDesc)));
    this.sampler = this.device.createSampler({ magFilter: "linear", minFilter: "linear" });
    this.usage = GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST | GPUTextureUsage.RENDER_ATTACHMENT;
    this.white = this.device.createTexture({ label: "Nanoscript UI solid color texture", size: [1, 1], format: "rgba8unorm", usage: this.usage });
    this.device.queue.writeTexture({ texture: this.white }, new Uint8Array([255, 255, 255, 255]), {}, [1, 1]);
    this.textureGroups = new WeakMap();
    this.images = new WeakMap();
    this.frames = [[], [], []];
    this.data = new Float32Array(24 * 256);
    this.colors = new Uint32Array(this.data.buffer);
    this.fonts = new Map();
    this.runs = [];
  }

  async parseNSFont(bytes) {
    if (bytes.length < 32 ||
        bytes[0] !== 0x4e || bytes[1] !== 0x53 || bytes[2] !== 0x46 || bytes[3] !== 0x54) {
      throw new Error("Invalid .nsfont header");
    }
    const hv = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
    const version = hv.getUint16(4, true);
    if (version !== 1) throw new Error(`Unsupported .nsfont version: ${version}`);
    const flags = hv.getUint16(6, true);
    const atlasWidth = hv.getUint16(8, true);
    const atlasHeight = hv.getUint16(10, true);
    const imageCodec = bytes[13];
    const faceCount = hv.getUint16(14, true);
    const rawSize = hv.getUint32(20, true);
    const storedSize = hv.getUint32(24, true);
    const imageSize = hv.getUint32(28, true);
    if (32 + storedSize + imageSize > bytes.length) throw new Error("Truncated .nsfont file");
    let metaBytes = bytes.subarray(32, 32 + storedSize);
    if ((flags & 1) !== 0) {
      if (typeof DecompressionStream !== "function") {
        throw new Error("DecompressionStream is required to decode compressed .nsfont");
      }
      const stream = new Blob([metaBytes]).stream().pipeThrough(new DecompressionStream("deflate"));
      metaBytes = new Uint8Array(await new Response(stream).arrayBuffer());
      if (metaBytes.length !== rawSize) throw new Error("Corrupt .nsfont metadata size");
    }
    const mv = new DataView(metaBytes.buffer, metaBytes.byteOffset, metaBytes.byteLength);
    const decoder = new TextDecoder();
    const faces = new Map();
    const faceList = [];
    let pos = 0;
    for (let fi = 0; fi < faceCount; fi++) {
      const nameLen = mv.getUint16(pos, true);
      const sourceLen = mv.getUint16(pos + 2, true);
      pos += 4;
      const name = decoder.decode(metaBytes.subarray(pos, pos + nameLen));
      pos += nameLen + sourceLen;
      const size = mv.getFloat32(pos, true);
      const lineHeight = mv.getFloat32(pos + 4, true);
      const glyphCount = mv.getUint32(pos + 12, true);
      const kernCount = mv.getUint32(pos + 16, true);
      pos += 20;
      const pCp = pos;
      const pW = pCp + glyphCount * 4;
      const pH = pW + glyphCount * 2;
      const pX = pH + glyphCount * 2;
      const pY = pX + glyphCount * 2;
      const pXo = pY + glyphCount * 2;
      const pYo = pXo + glyphCount * 4;
      const pXa = pYo + glyphCount * 4;
      const glyphs = new Map();
      let cp = 0;
      for (let i = 0; i < glyphCount; i++) {
        cp += mv.getInt32(pCp + i * 4, true);
        glyphs.set(cp, {
          w: mv.getUint16(pW + i * 2, true),
          h: mv.getUint16(pH + i * 2, true),
          sx: mv.getUint16(pX + i * 2, true),
          sy: mv.getUint16(pY + i * 2, true),
          x: mv.getFloat32(pXo + i * 4, true),
          y: mv.getFloat32(pYo + i * 4, true),
          advance: mv.getFloat32(pXa + i * 4, true),
        });
      }
      pos = pXa + glyphCount * 4 + kernCount * 12;
      const entry = { name, size, lineHeight, glyphs };
      faces.set(name, entry);
      faceList.push(entry);
    }
    const imageBytes = bytes.slice(32 + storedSize, 32 + storedSize + imageSize);
    const imageMime = imageCodec === 2 ? "image/webp" : "image/png";
    return { atlasWidth, atlasHeight, imageCodec, faces, faceList, imageBytes, imageMime };
  }

  decodeMSDFImage(bytes, atlasWidth, atlasHeight, faceList) {
    if (bytes.length < 6) throw new Error("Truncated MSDF-RC image");
    const flags = bytes[0];
    if ((flags & ~3) !== 0) throw new Error(`Unsupported MSDF-RC flags: ${flags}`);
    const hasAlpha = (flags & 1) !== 0;
    const bgAlpha255 = (flags & 2) !== 0;
    const modeProbs = new Uint16Array(125 * 4).fill(1024);
    const resProbs = new Uint16Array(3 * 16 * 40).fill(1024);

    let range = 0xFFFFFFFF;
    let code = 0;
    let pos = 1;
    for (let i = 0; i < 5; i++) {
      code = ((code << 8) | (pos < bytes.length ? bytes[pos++] : 0)) >>> 0;
    }
    const decBit = (probs, idx) => {
      const p = probs[idx];
      const bound = (((range >>> 11) * p) >>> 0);
      let bit;
      if (code < bound) {
        range = bound;
        probs[idx] = p + ((2048 - p) >>> 5);
        bit = 0;
      } else {
        range = (range - bound) >>> 0;
        code = (code - bound) >>> 0;
        probs[idx] = p - (p >>> 5);
        bit = 1;
      }
      if (range < 0x01000000) {
        range = (range << 8) >>> 0;
        code = ((code << 8) | (pos < bytes.length ? bytes[pos++] : 0)) >>> 0;
      }
      return bit;
    };
    const decMode = ctx => {
      const base = ctx * 4;
      if (!decBit(modeProbs, base)) return 0;
      if (!decBit(modeProbs, base + 1)) return 1;
      if (!decBit(modeProbs, base + 2)) return 2;
      return decBit(modeProbs, base + 3) ? 4 : 3;
    };
    const decRes = (slot, ctx) => {
      const base = (slot * 16 + ctx) * 40;
      if (!decBit(resProbs, base)) return 0;
      const sign = decBit(resProbs, base + 1);
      let mag = 0;
      while (mag < 4 && decBit(resProbs, base + 2 + mag)) mag++;
      if (mag === 4) {
        let k = 2;
        while (k < 6 && decBit(resProbs, base + 6 + (k - 2))) k++;
        mag = 1 << k;
        for (let b = k - 1; b >= 0; b--) {
          if (decBit(resProbs, base + 12 + k * 4 + (b < 4 ? b : 3))) mag |= 1 << b;
        }
      }
      const s = sign ? -(mag + 1) : (mag + 1);
      return s & 255;
    };
    const cgrad = (a, b, c) => {
      const v = a + b - c;
      return v < 0 ? 0 : (v > 255 ? 255 : v);
    };
    const errAbs = e => (e >= 128 ? 256 - e : e);
    const resCtx = (a, b, c, d, pred, pe) => {
      const g = Math.abs(a - c) + Math.abs(b - c) + Math.abs(b - d) + pe * 2;
      const bk = g === 0 ? 0 : g <= 4 ? 1 : g <= 12 ? 2 : g <= 28 ? 3 :
                 g <= 64 ? 4 : g <= 140 ? 5 : g <= 280 ? 6 : 7;
      return bk * 2 + (pred === 0 || pred === 255 ? 1 : 0);
    };

    const rects = [];
    for (const face of faceList) {
      for (const g of face.glyphs.values()) {
        if (g.w > 0 && g.h > 0) rects.push([g.sx, g.sy, g.w, g.h]);
      }
    }
    if (rects.length === 0) rects.push([0, 0, atlasWidth, atlasHeight]);

    const rgba = new Uint8Array(atlasWidth * atlasHeight * 4);
    if (bgAlpha255) {
      for (let i = 3; i < rgba.length; i += 4) rgba[i] = 255;
    }
    let prevM = new Uint8Array(atlasWidth);
    let curM = new Uint8Array(atlasWidth);
    for (const [gx, gy, gw, gh] of rects) {
      prevM.fill(0, 0, gw);
      for (let y = 0; y < gh; y++) {
        let pe0 = 0, pe1 = 0, pea = 0;
        const row = ((gy + y) * atlasWidth + gx) * 4;
        const up = y > 0 ? row - atlasWidth * 4 : -1;
        for (let x = 0; x < gw; x++) {
          const ma = x > 0 ? curM[x - 1] : 0;
          const mb = prevM[x];
          const mc = (x > 0 && y > 0) ? prevM[x - 1] : 0;
          const m = decMode(ma * 25 + mb * 5 + mc);
          curM[x] = m;
          const xo = row + x * 4;
          const xl = row + (x - 1) * 4;
          const ux = up >= 0 ? up + x * 4 : -1;
          const ul = up >= 0 && x > 0 ? up + (x - 1) * 4 : -1;
          const ur = up >= 0 ? up + (x + 1 < gw ? x + 1 : x) * 4 : -1;
          const ra = x > 0 ? rgba[xl] : 0, rb = ux >= 0 ? rgba[ux] : 0, rcv = ul >= 0 ? rgba[ul] : 0, rd = ur >= 0 ? rgba[ur] : 0;
          const ga = x > 0 ? rgba[xl + 1] : 0, gb = ux >= 0 ? rgba[ux + 1] : 0, gcv = ul >= 0 ? rgba[ul + 1] : 0, gd = ur >= 0 ? rgba[ur + 1] : 0;
          const ba = x > 0 ? rgba[xl + 2] : 0, bb = ux >= 0 ? rgba[ux + 2] : 0, bcv = ul >= 0 ? rgba[ul + 2] : 0, bd = ur >= 0 ? rgba[ur + 2] : 0;
          const pr = cgrad(ra, rb, rcv), pg = cgrad(ga, gb, gcv), pb = cgrad(ba, bb, bcv);
          let rv, gv, bv;
          if (m === 0) {
            const er = decRes(0, resCtx(ra, rb, rcv, rd, pr, pe0));
            rv = gv = bv = (pr + er) & 255;
            pe0 = errAbs(er); pe1 = 0;
          } else if (m === 1) {
            const er = decRes(0, resCtx(ra, rb, rcv, rd, pr, pe0));
            const eb = decRes(1, resCtx(ba, bb, bcv, bd, pb, pe1));
            rv = gv = (pr + er) & 255; bv = (pb + eb) & 255;
            pe0 = errAbs(er); pe1 = errAbs(eb);
          } else if (m === 2) {
            const eg = decRes(0, resCtx(ga, gb, gcv, gd, pg, pe0));
            const er = decRes(1, resCtx(ra, rb, rcv, rd, pr, pe1));
            gv = bv = (pg + eg) & 255; rv = (pr + er) & 255;
            pe0 = errAbs(eg); pe1 = errAbs(er);
          } else if (m === 3) {
            const er = decRes(0, resCtx(ra, rb, rcv, rd, pr, pe0));
            const eg = decRes(1, resCtx(ga, gb, gcv, gd, pg, pe1));
            rv = bv = (pr + er) & 255; gv = (pg + eg) & 255;
            pe0 = errAbs(er); pe1 = errAbs(eg);
          } else {
            const er = decRes(0, resCtx(ra, rb, rcv, rd, pr, pe0));
            const eg = decRes(1, resCtx(ga, gb, gcv, gd, pg, pe1));
            const eb = decRes(1, resCtx(ba, bb, bcv, bd, pb, pe1));
            rv = (pr + er) & 255; gv = (pg + eg) & 255; bv = (pb + eb) & 255;
            pe0 = errAbs(er); pe1 = errAbs(eg);
          }
          rgba[xo] = rv;
          rgba[xo + 1] = gv;
          rgba[xo + 2] = bv;
          if (hasAlpha) {
            const aa = x > 0 ? rgba[xl + 3] : 0, ab = ux >= 0 ? rgba[ux + 3] : 0, acv = ul >= 0 ? rgba[ul + 3] : 0, ad = ur >= 0 ? rgba[ur + 3] : 0;
            const pa = cgrad(aa, ab, acv);
            const ea = decRes(2, resCtx(aa, ab, acv, ad, pa, pea));
            rgba[xo + 3] = (pa + ea) & 255;
            pea = errAbs(ea);
          } else {
            rgba[xo + 3] = 255;
          }
        }
        const tmp = prevM; prevM = curM; curM = tmp;
      }
    }
    return rgba;
  }

  async decodeFontImage(bytes, mime) {
    const blob = new Blob([bytes], { type: mime });
    if (typeof createImageBitmap === "function") {
      return await createImageBitmap(blob);
    }
    const url = URL.createObjectURL(blob);
    try {
      const image = new Image();
      image.src = url;
      await image.decode();
      return image;
    } finally {
      URL.revokeObjectURL(url);
    }
  }

  async loadFonts(paths) {
    const nsfontCache = new Map();
    const getNSFont = async url => {
      if (!nsfontCache.has(url)) {
        const pending = (async () => {
          const response = await fetch(url);
          if (!response.ok) throw new Error(`Could not load Nanoscript UI font: ${url}`);
          const bytes = new Uint8Array(await response.arrayBuffer());
          const parsed = await this.parseNSFont(bytes);
          let atlas = null;
          if (parsed.imageCodec === 3 && parsed.imageBytes.length) {
            const rgba = this.decodeMSDFImage(parsed.imageBytes, parsed.atlasWidth, parsed.atlasHeight, parsed.faceList);
            const texture = this.device.createTexture({ label: "Nanoscript UI MSDF atlas", size: [parsed.atlasWidth, parsed.atlasHeight], format: "rgba8unorm", usage: this.usage });
            this.device.queue.writeTexture({ texture }, rgba, { bytesPerRow: parsed.atlasWidth * 4 }, [parsed.atlasWidth, parsed.atlasHeight]);
            atlas = { texture, width: parsed.atlasWidth, height: parsed.atlasHeight };
          } else if (parsed.imageBytes.length) {
            const image = await this.decodeFontImage(parsed.imageBytes, parsed.imageMime);
            atlas = image ? this.imageAtlas(image) : null;
          }
          return { parsed, atlas };
        })();
        nsfontCache.set(url, pending);
      }
      return nsfontCache.get(url);
    };
    await Promise.all(Object.entries(paths).map(async ([type, spec]) => {
      const entry = Array.isArray(spec) ? spec : [spec];
      const metricsPath = entry[0];
      if (typeof metricsPath === "string" && metricsPath.endsWith(".nsfont")) {
        const face = entry.length === 2 ? entry[1] : entry[2];
        const { parsed, atlas } = await getNSFont(metricsPath);
        const font = face ? parsed.faces.get(face) : parsed.faceList[0];
        if (!font) throw new Error(`Missing font face "${face}" in ${metricsPath}`);
        const cap = font.glyphs.get(Number(type) === 2 ? 0x4e2d : 72);
        const center = cap ? (cap.y + cap.h * 0.5) / font.size : 0.6;
        this.fonts.set(Number(type), {
          glyphs: font.glyphs,
          size: font.size,
          line: Math.max(1.15, font.lineHeight / font.size),
          center,
          atlas,
        });
        return;
      }
      const [, imagePath, face] = entry;
      const image = new Image();
      image.src = imagePath;
      const response = await fetch(metricsPath);
      if (!response.ok) throw new Error(`Could not load Nanoscript UI font: ${metricsPath}`);
      const metrics = await response.json();
      await image.decode();
      const atlas = this.imageAtlas(image);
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
    const alternatives = [font, this.fonts.get(2), this.fonts.get(0), this.fonts.get(1)];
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
    const texture = this.device.createTexture({ label: "Nanoscript UI image atlas", size: [width, height], format: "rgba8unorm", usage: this.usage });
    if (image.rgba) {
      this.device.queue.writeTexture({ texture }, image.rgba, { bytesPerRow: width * 4 }, [width, height]);
    } else {
      this.device.queue.copyExternalImageToTexture({ source: image }, { texture, premultipliedAlpha: false }, [width, height]);
    }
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
          clip, 6, c.color, { texture, uv: [tx / width, ty / height, w / width, h / height] });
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
        const image = atlas?.gpu || this.imageAtlas(atlas?.image);
        if (!image) break;
        const { texture, width, height } = image;
        const sw = c.sw || width, sh = c.sh || height;
        this.item(box, clip, 4, c.color, { texture, uv: [c.sx / width, c.sy / height, sw / width, sh / height] });
        break;
      }
      case "text": this.text(c, x, y, clip); break;
      default: throw new Error(`Unsupported Nanoscript WebGPU UI command: ${c.kind}`);
    }
  }

  flush(renderer, pointer, clear) {
    const rt = this.runtime;
    if (!this.pipeline) this.pipeline = this.device.createRenderPipeline(this.pipelineDesc);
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
      const uniform = buffers?.uniform || this.device.createBuffer({ label: "Nanoscript UI viewport", size: 16, usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST });
      const items = this.device.createBuffer({ label: "Nanoscript UI per-frame geometry", size: this.data.byteLength, usage: GPUBufferUsage.STORAGE | GPUBufferUsage.COPY_DST });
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
    const pass = encoder.beginRenderPass({ label: "Nanoscript UI", colorAttachments: [{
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
    if (!this.device || !this.context) throw new Error("Nanoscript UI requires WebGPU");
    this.uiCanvas = this.createUIOverlay();
    const context = this.uiCanvas?.getContext("webgpu");
    if (!context) throw new Error("Could not create the Nanoscript WebGPU UI surface");
    this.uiGPU = new NSWebGPUUI(this, this.uiCanvas, context);
    this.safeAreaDirty = true;
    this.resizeCanvas();
    await Promise.all([this.uiGPU.loadFonts(fonts), this.uiGPU.pipelineReady]);
  },
});
