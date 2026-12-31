Object.assign(NSBrowserRuntime.prototype, {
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
    if (name === "ui_renderer_destroy") {
      for (const [id, atlas] of this.uiAtlases) {
        if (atlas.owner === n(a[0])) this.ui("ui_atlas_destroy", [a[0], id]);
      }
      this.uiRenderers.delete(n(a[0]));
      return;
    }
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
    if (name === "ui_set_font_path") {
      const slot = n(a[0]);
      const path = this.readString(a[1]);
      if (slot < 0 || slot > 2) return;
      this.uiFontPaths ||= {};
      if (!path) {
        delete this.uiFontPaths[slot];
        this.uiGPU?.clearFont(slot);
        return;
      }
      const face = slot === 0 ? "FONT_MAIN" : slot === 1 ? "FONT_MONO" : null;
      this.uiFontPaths[slot] = face && path.endsWith(".nsfont") ? [path, face] : path;
      return;
    }
    if (name === "ui_load_font_file" || name === "ui_load_font" || name === "ui_load_chinese_font" ||
        name === "ui_load_builtin_font" || name === "ui_load_builtin_chinese_font") {
      if (!this.uiGPU) return 0;
      const rendererHandle = a[0];
      const redraw = () => {
        const view = this.uiRenderer(rendererHandle)?.view || 0;
        this.viewImport("view_request_frame", [view, 1]);
      };
      const loadSpec = spec => {
        this.uiGPU.loadFonts(spec).then(redraw, () => {});
        return 1;
      };
      if (name === "ui_load_font_file") {
        const slot = n(a[1]);
        const path = this.readString(a[2]);
        if (slot < 0 || slot > 2) return 0;
        if (!path) { this.uiGPU.clearFont(slot); redraw(); return 1; }
        const face = slot === 0 ? "FONT_MAIN" : slot === 1 ? "FONT_MONO" : null;
        return loadSpec({ [slot]: face && path.endsWith(".nsfont") ? [path, face] : path });
      }
      if (name === "ui_load_font") {
        const jsonPath = this.readString(a[1]);
        const imagePath = this.readString(a[2]);
        if (!jsonPath) return 0;
        if (jsonPath.endsWith(".nsfont")) {
          return loadSpec({ 0: [jsonPath, "FONT_MAIN"], 1: [jsonPath, "FONT_MONO"] });
        }
        if (!imagePath) return 0;
        return loadSpec({ 0: [jsonPath, imagePath, "FONT_MAIN"], 1: [jsonPath, imagePath, "FONT_MONO"] });
      }
      if (name === "ui_load_chinese_font") {
        const jsonPath = this.readString(a[1]);
        const imagePath = this.readString(a[2]);
        if (!jsonPath) return 0;
        return loadSpec({ 2: jsonPath.endsWith(".nsfont") ? jsonPath : [jsonPath, imagePath] });
      }
      const base = this.uiFontBase || globalThis.document?.getElementById?.("ns-canvas")?.dataset?.nsUiFonts || "";
      if (!base) return 0;
      if (name === "ui_load_builtin_font") {
        const url = base + "/latin_mono.nsfont";
        return loadSpec({ 0: { url, face: "FONT_MAIN", optional: true }, 1: { url, face: "FONT_MONO", optional: true } });
      }
      return loadSpec({ 2: { url: base + "/cjk_sc.nsfont", optional: true } });
    }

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
    if (name === "ui_atlas_adopt") {
      if (!this.uiGPU || !this.uiRenderer(a[0])) return 0;
      const handle = n(a[1]), gpu = this.texture(handle);
      if (!gpu || gpu.transient || gpu.sampleCount !== 1 || gpu.depth !== 1 ||
          gpu.width !== n(a[2]) || gpu.height !== n(a[3]) || gpu.format.startsWith("depth")) return 0;
      for (const atlas of this.uiAtlases.values()) if (atlas.handle === handle) return 0;
      const id = this.nextUIAtlas++;
      this.uiAtlases.set(id, { owner: n(a[0]), handle, gpu });
      return id;
    }
    if (name === "ui_atlas_mask") return this.ui("ui_atlas_mask_raw", [a[0], a[1], n(a[2]) * n(a[3]), a[2], a[3]]);
    if (name === "ui_atlas_mask_raw") {
      const count = n(a[2]), width = n(a[3]), height = n(a[4]);
      if (width <= 0 || height <= 0 || width * height !== count) return 0;
      const alpha = this.readBytes(a[1]);
      if (alpha.length !== count) return 0;
      const rgba = new Uint8ClampedArray(count * 4).fill(255);
      for (let i = 0; i < count; ++i) rgba[i * 4 + 3] = alpha[i];
      const image = this.uiGPU ? { rgba, naturalWidth: width, naturalHeight: height }
        : this.imageFromPixels({ width, height, rgba });
      if (!image) return 0;
      const id = this.nextUIAtlas++;
      this.uiAtlases.set(id, { image, tints: new Map() });
      return id;
    }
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
    if (name === "ui_atlas_destroy") {
      const atlas = this.uiAtlases.get(n(a[1]));
      if (atlas?.gpu) {
        if (atlas.owner !== n(a[0])) return;
        this.gpu("gpu_texture_destroy", [atlas.handle]);
      }
      this.uiAtlases.delete(n(a[1]));
      return;
    }
    if (name === "ui_atlas_width" || name === "ui_atlas_height") {
      const atlas = this.uiAtlases.get(n(a[1]));
      if (name === "ui_atlas_width") return atlas?.gpu?.width || atlas?.image?.naturalWidth || 0;
      return atlas?.gpu?.height || atlas?.image?.naturalHeight || 0;
    }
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
    if (name === "ui_pixel_scale") {
      const renderer = this.uiRenderer(a[0]);
      return renderer && renderer.pixelScaleOverride > 0 ? renderer.pixelScaleOverride : this.canvasPixelRatio();
    }
    if (name === "ui_set_pixel_snap") {
      const renderer = this.uiRenderer(a[0]);
      if (renderer) renderer.pixelSnapDisabled = !a[1];
      return;
    }
    if (name === "ui_pixel_snap") {
      const renderer = this.uiRenderer(a[0]);
      return renderer && renderer.pixelSnapDisabled ? 0 : 1;
    }
    if (name === "ui_set_pixel_scale") {
      const renderer = this.uiRenderer(a[0]);
      if (renderer) renderer.pixelScaleOverride = n(a[1]) > 0 ? n(a[1]) : 0;
      return;
    }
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
    if (this.uiWidget) return this.uiWidget(name, a);
    throw new Error(`browser UI backend does not implement ${name}`);
  },
});
