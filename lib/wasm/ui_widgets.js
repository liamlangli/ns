Object.assign(NSBrowserRuntime.prototype, {
  uiWidgets(pointer) { return this.uiWidgetLayers.get(Number(pointer)); },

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
  },

  emptyUIInput() {
    return {
      mouseX: 0, mouseY: 0, mouseDown: false, mousePressed: false, mouseReleased: false,
      mouseMiddleDown: false, mouseRightPressed: false, mouseRightDown: false,
      panDx: 0, panDy: 0, zoomFactor: 1, wheelY: 0, keyEnter: false, keyEscape: false,
      shift: false, ctrl: false, meta: false, alt: false, gizmoManipulating: false,
    };
  },

  // A widget id is a wasm string from the application, or a JS string the
  // integer-keyed entry points build for themselves. Neither reaches the bump
  // heap: the id only ever feeds the hash.
  uiWidgetId(value) { return typeof value === "string" ? value : this.readString(value); },

  // FNV-1a over the widget id, the hash ui.c keys its active widget on.
  uiWidgetHash(text) {
    let hash = 2166136261;
    for (const byte of textEncoder.encode(String(text))) {
      hash = Math.imul(hash ^ byte, 16777619) >>> 0;
    }
    return hash || 1;
  },

  uiWidgetHover(widgets, x, y, width, height) {
    const input = widgets?.input;
    return !!input && input.mouseX >= x && input.mouseY >= y &&
      input.mouseX < x + width && input.mouseY < y + height;
  },

  readTextSel(pointer) {
    const view = this.view(), base = Number(pointer);
    return {
      active: view.getInt32(base + UI_TEXT_SEL.active, true),
      anchor: view.getInt32(base + UI_TEXT_SEL.anchor, true),
      head: view.getInt32(base + UI_TEXT_SEL.head, true),
      dragging: view.getInt32(base + UI_TEXT_SEL.dragging, true),
    };
  },

  writeTextSel(pointer, selection) {
    const view = this.view(), base = Number(pointer);
    view.setInt32(base + UI_TEXT_SEL.active, selection.active, true);
    view.setInt32(base + UI_TEXT_SEL.anchor, selection.anchor, true);
    view.setInt32(base + UI_TEXT_SEL.head, selection.head, true);
    view.setInt32(base + UI_TEXT_SEL.dragging, selection.dragging ? 1 : 0, true);
  },

  uiWidget(name, a) {
    const n = value => Number(value);
    const clamp = (value, low, high) => Math.max(low, Math.min(high, value));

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
  },
});
