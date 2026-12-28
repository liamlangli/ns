// Optional semantic counterparts for canvas content. Each frame names
// the same nodes again so a repaint preserves focus and open native menus.
Object.assign(NSBrowserRuntime.prototype, {
  pageInit() {
    const root = document.getElementById("ns-page");
    if (!root) throw new Error("Missing #ns-page for web_page_begin");
    const page = this.webPage = {root, nodes: new Map(), dirty: true, frame: 0};
    const changed = () => { page.dirty = true; };
    root.addEventListener("focusin", changed);
    root.addEventListener("focusout", changed);
    root.addEventListener("pointermove", event => {
      if (event.pointerType === "touch" || !this.activeView) return;
      const [x, y] = this.pointerPosition(event);
      this.viewImport("view_on_mouse_move", [this.activeView, x, y]);
      changed();
    });
    root.addEventListener("pointerleave", () => {
      if (this.activeView) this.viewImport("view_on_mouse_move", [this.activeView, -1, -1]);
      changed();
    });
    window.addEventListener("resize", changed);
    document.addEventListener("visibilitychange", changed);
    return page;
  },

  pageNode(id, tag) {
    const page = this.webPage;
    let node = page.nodes.get(id);
    if (!node || node.localName !== tag) {
      node?.remove();
      node = document.createElement(tag);
      node.id = id;
      page.nodes.set(id, node);
      if (tag === "button" || tag === "select") {
        node.addEventListener(tag === "button" ? "click" : "change", () => {
          node.nsAction = tag === "button" ? 0 : node.selectedIndex;
          page.dirty = true;
        });
      }
    }
    node.nsFrame = page.frame;
    const next = page.previous ? page.previous.nextSibling : page.root.firstChild;
    // Leave a focused element in place when only its preceding sibling
    // disappears. Unused siblings are removed at the end of the frame.
    if (next !== node && (!node.isConnected || (page.previous &&
        (page.previous.compareDocumentPosition(node) & Node.DOCUMENT_POSITION_PRECEDING)))) {
      page.root.insertBefore(node, next);
    }
    page.previous = node;
    return node;
  },

  web(name, a) {
    const str = i => this.readString(a[i]);
    if (name === "web_download_text") {
      const link = document.createElement("a");
      link.download = str(0);
      link.href = URL.createObjectURL(new Blob([str(2)], {type: str(1)}));
      link.click();
      setTimeout(() => URL.revokeObjectURL(link.href), 1000);
      return 1;
    }
    if (name === "web_page_visible") return document.hidden ? 0 : 1;
    if (name === "web_page_top") return Math.max(0, window.scrollY || 0);
    if (name === "web_page_changed") return this.webPage?.dirty === false ? 0 : 1;
    const page = this.webPage || this.pageInit();
    if (name === "web_page_begin") {
      page.frame++;
      page.dirty = false;
      page.previous = null;
      return;
    }
    if (name === "web_page_focus") {
      const active = document.activeElement;
      return active?.id === str(0) && active.matches(":focus-visible") ? 1 : 0;
    }
    if (name === "web_page_text") {
      const node = this.pageNode(str(0), ["p", "h1", "h2", "output"][a[2]] || "p");
      const text = str(1);
      if (node.textContent !== text) node.textContent = text;
      return;
    }
    if (name === "web_page_control") {
      const options = str(2);
      const node = this.pageNode(str(0), options ? "select" : "button");
      const label = str(1);
      if (node.getAttribute("aria-label") !== label) {
        node.setAttribute("aria-label", label);
        node.title = label;
      }
      if (options && node.nsOptions !== options) {
        node.replaceChildren(...options.split("\n").map((text, i) => new Option(text, String(i))));
        node.nsOptions = options;
      }
      const action = node.nsAction ?? -1;
      node.nsAction = -1;
      if (options && action < 0 && node.selectedIndex !== a[3]) node.selectedIndex = a[3];
      if (!options && a[3] >= 0) node.setAttribute("aria-pressed", String(!!a[3]));
      node.disabled = !a[4];
      node.style.left = a[5] + "px";
      node.style.top = a[6] + "px";
      node.style.width = a[7] + "px";
      node.style.height = a[8] + "px";
      return node.disabled ? -1 : action;
    }
    if (name === "web_page_end") {
      for (const [id, node] of page.nodes) {
        if (node.nsFrame === page.frame) continue;
        node.remove();
        page.nodes.delete(id);
      }
      page.root.style.height = Math.ceil(a[0]) + "px";
      if (a[1] >= 0) window.scrollTo(0, a[1]);
      return;
    }
    throw new Error("Unsupported web import " + name);
  },
});

// Declarative shell for canvas pages. Other applications call boot directly.
const nsPageCanvas = globalThis.document?.getElementById?.("ns-canvas");
if (nsPageCanvas?.dataset?.nsWasm) {
  const loading = document.getElementById("ns-loading");
  queueMicrotask(() => boot(nsPageCanvas.dataset.nsWasm, {
    reload: nsPageCanvas.dataset.nsReload !== "false",
    maxPixelRatio: 2,
  }).then(() => loading?.remove()).catch(error => {
    if (loading) loading.textContent = loading.dataset.error || String(error);
    console.error(error);
  }));
}
