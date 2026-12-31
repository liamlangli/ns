Object.assign(NSBrowserRuntime.prototype, {
  web(name, a) {
    if (name === "web_page_visible") return document.hidden ? 0 : 1;
    if (name === "web_download_text") {
      const link = document.createElement("a");
      link.download = this.readString(a[0]);
      link.href = URL.createObjectURL(new Blob([this.readString(a[2])], {type: this.readString(a[1])}));
      link.click();
      setTimeout(() => URL.revokeObjectURL(link.href), 1000);
      return 1;
    }
    throw new Error("Unsupported web import " + name);
  },
});

// Declarative launch for a full-window UI. The module script also works
// under a policy that disallows inline script and event handlers.
const nsPageCanvas = globalThis.document?.getElementById?.("ns-canvas");
if (nsPageCanvas?.dataset?.nsWasm) {
  const {nsWasm, nsUiFonts, nsUiFontMain, nsUiFontMono, nsUiFontZh, nsReload} = nsPageCanvas.dataset;
  const fonts = {};
  if (nsUiFonts) {
    fonts[0] = {url: nsUiFonts + "/latin_mono.nsfont", face: "FONT_MAIN", optional: true};
    fonts[1] = {url: nsUiFonts + "/latin_mono.nsfont", face: "FONT_MONO", optional: true};
    fonts[2] = {url: nsUiFonts + "/cjk_sc.nsfont", optional: true};
  }
  if (nsUiFontMain) fonts[0] = nsUiFontMain.endsWith(".nsfont") ? [nsUiFontMain, "FONT_MAIN"] : nsUiFontMain;
  if (nsUiFontMono) fonts[1] = nsUiFontMono.endsWith(".nsfont") ? [nsUiFontMono, "FONT_MONO"] : nsUiFontMono;
  if (nsUiFontZh) fonts[2] = nsUiFontZh;
  const webgpuUI = Object.keys(fonts).length ? {fonts} : {};
  queueMicrotask(() => boot(nsWasm, {
    reload: nsReload !== "false", maxPixelRatio: 2, webgpuUI,
  }).then(() => {
    delete document.body.dataset.loading;
    nsPageCanvas.focus({preventScroll: true});
  }).catch(error => {
    document.body.dataset.loading = nsPageCanvas.dataset.error || String(error);
    console.error(error);
  }));
}
