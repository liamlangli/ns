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
  line: 53 / 42, capCenter: UI_CANONICAL_MIDDLE,
  stack: '"Google Sans Code", "Google Sans Mono", ui-monospace, SFMono-Regular, Menlo, Consolas, monospace',
});

Object.assign(NSBrowserRuntime.prototype, {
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
  },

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
  },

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
  },

  uiColor(value) {
    const color = Number(value) >>> 0;
    const r = color & 255, g = (color >>> 8) & 255, b = (color >>> 16) & 255;
    return `rgba(${r},${g},${b},${((color >>> 24) & 255) / 255})`;
  },

  uiRenderer(pointer) { return this.uiRenderers.get(Number(pointer)); },

  // Clip a command is recorded under, the way lib/src/ui.c stores one clip per
  // draw command rather than replaying a stack: the innermost pushed rectangle,
  // already intersected with everything below it.
  uiClip(renderer) { return renderer.clips[renderer.clips.length - 1]; },

  uiCommand(pointer, command) {
    const renderer = this.uiRenderer(pointer);
    if (!renderer) return;
    const clip = command.clip || this.uiClip(renderer);
    if (!clip || clip.w <= 0 || clip.h <= 0) return;
    command.clip = clip;
    if (renderer.overlay) command.overlay = true;
    else if (renderer.world) command.world = renderer.world;
    renderer.commands.push(command);
  },

  uiFontMetrics(fontType) {
    if (this.uiGPU) {
      const font = this.uiGPU.font(fontType);
      return { line: font?.line || 1.2, capCenter: UI_CANONICAL_MIDDLE };
    }
    if (Number(fontType) === 3 && this.bitmapFont?.loaded) return { line: 1, capCenter: 0.55 };
    return Number(fontType) === 1 ? UI_FONT_MONO_METRICS : UI_FONT_MAIN_METRICS;
  },

  uiFont(px, fontType = 1) {
    return `${Math.max(1, Number(px))}px ${this.uiFontMetrics(fontType).stack}`;
  },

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
  },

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
  },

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
  },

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
  },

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
  },

  uiTextIndexAtX(text, px, fontType, x) {
    if (!text || px <= 0 || x <= 0) return 0;
    const { glyphs, end } = this.uiGlyphAdvances(text, px, fontType);
    let cursor = 0;
    for (const glyph of glyphs) {
      if (x < cursor + glyph.advance * 0.5) return glyph.offset;
      cursor += glyph.advance;
    }
    return end;
  },

  // Width of the first `end` UTF-8 bytes of a single line.
  uiPrefixWidth(text, end, px, fontType) {
    if (!text || end <= 0 || px <= 0) return 0;
    const line = String(text).split("\n")[0];
    const bytes = textEncoder.encode(line);
    if (end >= bytes.length) return this.uiTextWidth(line, px, fontType);
    return this.uiTextWidth(textDecoder.decode(bytes.subarray(0, end)), px, fontType);
  },

  uiLineHeight(px, fontType) { return Math.max(0, Number(px)) * this.uiFontMetrics(fontType).line; },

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
  },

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
  },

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
  },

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
  },

  uiAverageColor(colors) {
    let r = 0, g = 0, b = 0, a = 0;
    for (const value of colors) {
      const color = Number(value) >>> 0;
      r += color & 255; g += (color >>> 8) & 255; b += (color >>> 16) & 255; a += (color >>> 24) & 255;
    }
    const mean = value => Math.round(value / colors.length) & 255;
    return (mean(r) | (mean(g) << 8) | (mean(b) << 16) | (mean(a) << 24)) >>> 0;
  },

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
  },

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
  },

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
  },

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
  },

  // The drawable in drawing coordinates: the insets sit at negative
  // coordinates because the origin is the top-left of the safe rect.
  uiSurfaceClip(pointer) {
    const insets = this.uiInsets(pointer), [width, height] = this.uiSurfaceSize(pointer);
    // `0 - 0` is negative zero, which reaches ns code as a distinguishable value.
    return { x: insets.left ? -insets.left : 0, y: insets.top ? -insets.top : 0, w: width, h: height };
  },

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
  },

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
  },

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
  },

  writeRect(x, y, w, h) {
    const pointer = this.allocStruct(UI_RECT.size), view = this.view();
    view.setFloat64(pointer + UI_RECT.x, x, true);
    view.setFloat64(pointer + UI_RECT.y, y, true);
    view.setFloat64(pointer + UI_RECT.w, w, true);
    view.setFloat64(pointer + UI_RECT.h, h, true);
    return pointer;
  },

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
  },

  writeColor(color) {
    const pointer = this.uiStatic("color", UI_RECT.size), view = this.view();
    view.setFloat64(pointer, color.r, true);
    view.setFloat64(pointer + 8, color.g, true);
    view.setFloat64(pointer + 16, color.b, true);
    view.setFloat64(pointer + 24, color.a, true);
    return pointer;
  },

  readColor(pointer, fallback = { r: 1, g: 1, b: 1, a: 1 }) {
    const base = Number(pointer) >>> 0;
    if (!base || !this.memory) return fallback;
    const view = this.view();
    return {
      r: view.getFloat64(base, true), g: view.getFloat64(base + 8, true),
      b: view.getFloat64(base + 16, true), a: view.getFloat64(base + 24, true),
    };
  },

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
  },
});
