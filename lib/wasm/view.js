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

Object.assign(NSBrowserRuntime.prototype, {
  canvasPixelRatio() {
    return Math.min(globalThis.window?.devicePixelRatio || 1, this.maxPixelRatio ?? Infinity);
  },

  // An exported setter opts a GPU app into extended sRGB output. Keep
  // the preferred 8-bit format separate for XR and offscreen defaults.
  configureCanvas(resized) {
    const notify = this.instance?.exports?.set_hdr_output;
    const optIn = typeof notify === "function" && !this.uiGPU;
    if (optIn && this.hdrDisplay === undefined) {
      this.hdrDisplay = globalThis.matchMedia?.("(dynamic-range: high)") ?? null;
    }
    // resizeCanvas runs before each frame. MediaQueryList also changes
    // when moving between monitors without any change in canvas size.
    const requested = !!(optIn && this.hdrDisplay?.matches && this.context.getConfiguration);
    if (!resized && this.configuredDevice === this.device && this.configuredFormat === this.format &&
        this.hdrRequested === requested) return;
    const base = { device: this.device, format: this.format, alphaMode: "premultiplied" };
    let active = false;
    if (requested) {
      try {
        this.context.configure({ ...base, format: "rgba16float", colorSpace: "srgb", toneMapping: { mode: "extended" } });
        const config = this.context.getConfiguration();
        active = config?.format === "rgba16float" && config.toneMapping?.mode === "extended";
      } catch {
        // A display may support HDR even if the browser cannot present it.
      }
    }
    if (!active) this.context.configure(base);
    this.configuredDevice = this.device;
    this.configuredFormat = this.format;
    this.hdrRequested = requested;
    if (this.hdrActive !== active) {
      this.hdrActive = active;
      if (optIn) notify(Number(active));
    }
  },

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
      this.syncUIOverlay?.(width, height);
    }
    if (this.device && this.context) this.configureCanvas(resized);
    if (layoutChanged) {
      for (const pointer of this.views.keys()) this.syncView(pointer);
    }
    return [width, height];
  },

  // CSS env(safe-area-inset-*) reports the display chrome of the whole viewport
  // (the iOS notch and home indicator, an Android cutout). Only the part of a
  // margin the canvas actually reaches into applies to this view.
  safeAreaInsets() {
    const styles = globalThis.getComputedStyle;
    if (!styles || !this.canvas) return { top: 0, right: 0, bottom: 0, left: 0 };
    const style = styles(this.canvas);
    const px = edge => Math.max(0, parseFloat(style.getPropertyValue("--ns-safe-" + edge)) || 0);
    const viewport = { top: px("top"), right: px("right"), bottom: px("bottom"), left: px("left") };
    const rect = this.canvas?.getBoundingClientRect?.();
    if (!rect) return viewport;
    const clip = (inset, gap) => Math.max(0, inset - (Number.isFinite(gap) && gap > 0 ? gap : 0));
    return {
      top: clip(viewport.top, rect.top),
      right: clip(viewport.right, (globalThis.innerWidth || rect.right) - rect.right),
      bottom: clip(viewport.bottom, (globalThis.innerHeight || rect.bottom) - rect.bottom),
      left: clip(viewport.left, rect.left),
    };
  },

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
  },

  createView(title, width, height) {
    const titleText = this.readString(title);
    const pointer = this.allocStruct(VIEW.size);
    const titlePtr = this.writeString(titleText, true);
    this.view().setUint32(pointer + VIEW.title, titlePtr, true);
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
      this.canvas.setAttribute?.("aria-label", this.readString(title) || "Nanoscript canvas");
      // Read CSS environment values on the surface itself, without adding
      // a probe element or changing its padding and content dimensions.
      for (const edge of ["top", "right", "bottom", "left"]) {
        this.canvas.style?.setProperty?.("--ns-safe-" + edge, "env(safe-area-inset-" + edge + ", 0px)");
      }
    }
    this.syncView(pointer);
    this.installViewEvents();
    return pointer;
  },

  eventModifiers(event) {
    return (event?.shiftKey ? 1 : 0) | (event?.ctrlKey ? 2 : 0) |
      (event?.altKey ? 4 : 0) | (event?.metaKey ? 8 : 0);
  },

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
  },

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
  },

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
  },

  pointerPosition(event) {
    const rect = this.canvas.getBoundingClientRect?.() || { left: 0, top: 0 };
    return [Number(event.clientX || 0) - rect.left, Number(event.clientY || 0) - rect.top];
  },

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
    const button = (event, action, cancelled = false) => {
      if (!this.activeView) return;
      const [x, y] = this.pointerPosition(event);
      this.viewImport("view_on_mouse_move", [this.activeView, x, y]);
      this.viewImport("view_on_mouse_btn", [this.activeView, event.button === 2 ? 1 : event.button === 1 ? 2 : 0, action, cancelled]);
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
      if (event.pointerType === "mouse") button(event, 1, phase === 4);
      else {
        pointer(event, phase);
        touchMouseCompatibility(event, phase);
        if (event.pointerType === "touch") pinch(event, phase);
      }
      if (canvas.hasPointerCapture?.(event.pointerId)) canvas.releasePointerCapture?.(event.pointerId);
    };
    canvas.addEventListener?.("pointerup", event => release(event, 3));
    canvas.addEventListener?.("pointercancel", event => release(event, 4));
    canvas.addEventListener?.("pointerleave", event => {
      if (this.activeView && event.pointerType === "mouse" && !event.buttons) {
        this.viewImport("view_on_mouse_move", [this.activeView, -1, -1]);
      }
    });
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
      if (!this.activeView) return;
      const key = this.browserKey(event);
      if (canvas.dataset?.nsWasm && event.target === canvas) {
        if (event.ctrlKey || event.metaKey || event.altKey) return;
        if (key === 32 || key === 258 || (key >= 262 && key <= 269)) event.preventDefault();
      }
      if (!event.repeat) this.viewImport("view_on_key_action", [this.activeView, key, 0, this.eventModifiers(event)]);
    });
    globalThis.window?.addEventListener?.("blur", () => {
      this.keysDown.clear();
      this.keyPresses.clear();
    });
    globalThis.window?.addEventListener?.("keyup", event => {
      if (this.activeView) this.viewImport("view_on_key_action", [this.activeView, this.browserKey(event), 1, this.eventModifiers(event)]);
    });
    globalThis.window?.addEventListener?.("paste", event => {
      this.clipboard = event.clipboardData?.getData("text/plain") || this.clipboard;
    });
  },

  viewImport(name, a) {
    if (name.startsWith("view_immersive_") || name.startsWith("view_hand")) {
      if (typeof this.xrViewImport === "function") return this.xrViewImport(name, a);
      if (name === "view_immersive_eye") return -1;
      if (name === "view_hands_start" || name === "view_hands_snapshot") return -2;
      if (name === "view_hands_stop") return;
      return 0;
    }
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
      this.canvas?.setAttribute?.("aria-label", title || "Nanoscript canvas");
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
    if (name === "view_titlebar_height" || name === "view_titlebar_inset_left" ||
        name === "view_titlebar_inset_right" || name === "view_titlebar_hovered_button" ||
        name === "view_titlebar_pressed_button" || name === "view_window_is_maximized" ||
        name === "view_window_is_fullscreen") {
      return 0;
    }
    if (name === "view_set_titlebar_height" || name === "view_titlebar_clear_rects" ||
        name === "view_titlebar_add_no_drag" || name === "view_window_minimize" ||
        name === "view_window_toggle_maximize") {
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
      // Match native view_on_mouse_btn. Only the primary button produces
      // a pointer gesture. A cancelled capture must never become a click.
      if (button !== 0) return;
      return this.viewImport("view_on_pointer_event", [pointer, 0, a[3] ? 4 : pressed ? 1 : 3, 0,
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
      if (!record.gesture) {
        const g = this.allocStruct(VIEW_GESTURE_SIZE);
        record.gesture = g;
        this.view().setFloat64(g + 16, 1, true);
      }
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
  },
});
