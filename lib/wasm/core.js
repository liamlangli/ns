Object.assign(NSBrowserRuntime.prototype, {
  async initializeGPU() {
    if (!navigator.gpu) return false;
    try {
      const xrProbe = this.probeXRSupport?.();
      this.adapter = null;
      if (navigator.xr && typeof globalThis.XRGPUBinding === "function") {
        try {
          this.adapter = await navigator.gpu.requestAdapter({ xrCompatible: true });
        } catch (_) {}
      }
      if (!this.adapter) this.adapter = await navigator.gpu.requestAdapter();
      if (!this.adapter) return false;
      this.rg11Storage = this.adapter.features?.has?.("texture-formats-tier1") || false;
      this.rg11Renderable = this.rg11Storage || this.adapter.features?.has?.("rg11b10ufloat-renderable") || false;
      const requiredFeatures = this.rg11Storage ? ["texture-formats-tier1"] : [];
      if (!this.rg11Storage && this.rg11Renderable) requiredFeatures.push("rg11b10ufloat-renderable");
      this.nativeF16 = this.adapter.features?.has?.("shader-f16") || false;
      if (this.nativeF16) requiredFeatures.push("shader-f16");
      this.device = await this.adapter.requestDevice({ requiredFeatures });
      this._storageSlotCount = -1;
      this.device.addEventListener?.("uncapturederror", event => {
        if (!this.gpuErrorLogged) {
          console.error("Nanoscript WebGPU validation:", event.error?.message || event.error || event);
          this.gpuErrorLogged = true;
        }
      });
      this.device.lost.then(() => {
        this.xrSession?.end?.().catch?.(() => {});
        this.adapter = this.device = null;
        this.configuredDevice = null;
        this.configuredFormat = "";
        this._storageSlotCount = -1;
        this.resources.clear();
        this.clearBindGroupCaches?.();
        this.resetPipelineCaches?.();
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
      this.resizeCanvas?.();
      if (xrProbe) {
        await Promise.race([xrProbe, new Promise(resolve => setTimeout(resolve, 100))]);
      }
      return true;
    } catch (error) {
      console.warn("Nanoscript: WebGPU initialization failed", error);
      this.adapter = this.device = null;
      return false;
    }
  },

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
  },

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
  },

  invoke(namespace, name, args) {
    if (namespace === "std") return this.std(name, args);
    if (namespace === "wasm") return this.wasm(name, args);
    if (namespace === "view") return this.viewImport(name, args);
    if (namespace === "gpu") return this.gpu(name, args);
    if (namespace === "os") return this.os(name, args);
    if (namespace === "net") return this.net(name, args);
    if (namespace === "http") return this.http(name, args);
    if (namespace === "web") return this.web(name, args);
    if (namespace === "compress") return this.compress(name, args);
    if (namespace === "io") return this.io(name, args);
    if (namespace === "shader") return this.shader(name, args);
    if (namespace === "ui") return this.ui(name, args);
    if (namespace === "audio") return this.audio(name, args);
    throw new Error(`unsupported Nanoscript Wasm import ${namespace}.${name}`);
  },
});

function reloadOverlay() {
  let overlay = document.getElementById("__ns-build-error");
  if (!overlay) {
    overlay = document.createElement("div");
    overlay.id = "__ns-build-error";
    overlay.style.cssText = "position:fixed;inset:0 auto auto 0;z-index:2147483647;background:#7f1d1d;color:white;padding:12px 16px;font:14px ui-monospace,monospace;white-space:pre-wrap";
    document.body.append(overlay);
  }
  overlay.textContent = "Nanoscript rebuild failed. See terminal diagnostics.";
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
  const contentType = response.headers?.get?.("content-type")?.split(";")[0];
  return contentType === "application/wasm" && WebAssembly.compileStreaming
    ? WebAssembly.compileStreaming(Promise.resolve(response))
    : WebAssembly.compile(await response.arrayBuffer());
}

export async function boot(wasmURL, options = {}) {
  const canvas = document.getElementById("ns-canvas") || document.querySelector("canvas");
  if (!canvas) throw new Error("Nanoscript Wasm shell requires a canvas");
  // Connect before compiling so a page that loaded a temporarily invalid
  // artifact can still recover after the next successful rebuild.
  if (isLoopbackPage() && options.reload !== false) connectReloadSocket();
  const runtime = new NSBrowserRuntime(canvas);
  runtime.env = options.env;
  runtime.maxPixelRatio = options.maxPixelRatio;
  if (Number.isFinite(options.pipelineConcurrency) && options.pipelineConcurrency > 0) {
    runtime.pipelineConcurrency = Math.max(1, Math.min(32, Math.trunc(options.pipelineConcurrency)));
  }
  if (typeof options.onPipelineProgress === "function") {
    runtime.onPipelineProgress = options.onPipelineProgress;
  }
  if (typeof options.autoPrewarmCompute === "boolean") {
    runtime.autoPrewarmCompute = options.autoPrewarmCompute;
  }
  options.configure?.(runtime);
  const gpuPromise = options.gpu === true ? runtime.initializeGPU() : null;
  const initialize = async () => {
    const module = await compileBrowserModule(wasmURL, options.wasmCache ?? "no-store");
    runtime.loadShaders(module);
    const imports = WebAssembly.Module.imports(module);
    const usesUI = imports.some(item => item.module === "ui");
    const usesGPU = imports.some(item => item.module === "gpu");
    if (gpuPromise) await gpuPromise;
    const instance = await WebAssembly.instantiate(module, runtime.importsFor(module));
    runtime.instance = instance;
    runtime.memory = instance.exports.memory;
    runtime.usesGPU = usesGPU;
    if (!gpuPromise && (usesGPU || !usesUI || options.webgpuUI)) await runtime.initializeGPU();
    if (runtime.device && (usesGPU || options.prewarmShaders)) {
      // Kick off shader module creation and compute pipeline async compilation
      // immediately so it overlaps asset downloads and scene initialization.
      if (options.prewarmShaders !== false) runtime.prewarmEmbeddedShaders?.();
      if (options.prewarmCompute !== false) runtime.prewarmEmbeddedComputePipelines?.(1);
    }
    if (usesUI && options.webgpuUI) await runtime.initializeWebGPUUI(options.webgpuUI.fonts);
    else if (usesUI) runtime.initializeCanvasUI();
    return { module, instance };
  };
  // Asset loading and host preparation can overlap Wasm and WebGPU startup.
  const [{ module, instance }] = await Promise.all([
    initialize(),
    runtime.preloadFiles
      ? runtime.preloadFiles(options.assets || [], {
          cache: options.assetCache,
          onAssetLoaded: options.onAssetLoaded,
          onAssetProgress: options.onAssetProgress,
        })
      : Promise.resolve(),
    Promise.resolve().then(() => options.prepare?.()),
  ]);
  instance.exports.__ns_init?.();
  options.beforeMain?.({ module, instance, runtime });
  const status = instance.exports.main?.();
  if (typeof status === "number" && status !== 0) console.warn(`Nanoscript main returned ${status}`);
  options.afterMain?.({ module, instance, runtime });
  if (typeof instance.exports.frame === "function") {
    let gpuPending = false;
    const frame = (time) => {
      if (runtime.closed) return;
      const hidden = typeof document !== "undefined" && document.hidden;
      if (!hidden && !gpuPending && !runtime.isImmersiveActive?.()) {
        const started = options.paceGPU ? performance.now() : 0;
        const submitted = runtime.frameIndex;
        const [width, height] = runtime.resizeCanvas ? runtime.resizeCanvas() : [canvas.width || 1, canvas.height || 1];
        instance.exports.frame(time, width, height);
        options.onFrame?.({ time, width, height, runtime, instance });
        if (runtime.uiGPU && runtime.commandEncoder) {
          if (runtime.gpu) runtime.gpu("gpu_commit", []);
          else {
            runtime.device.queue.submit([runtime.commandEncoder.finish()]);
            runtime.commandEncoder = null;
            runtime.frameIndex++;
          }
        }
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
