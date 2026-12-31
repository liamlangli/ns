Object.assign(NSBrowserRuntime.prototype, {
  shader(name, a) {
    const metadata = this.shaders.get(Number(a[0]));
    if (name === "shader_entry") return this.writeString(metadata?.name || "main");
    if (name === "shader_transpile" || name === "shader_transpile_stage") return this.writeString(metadata?.wgsl || "");
    if (name === "shader_vertex_stride") return metadata?.stride || 0;
    if (name === "shader_vertex_attr_count") return metadata?.attributes.length || 0;
    if (name === "shader_vertex_attr_offset") return metadata?.attributes[Number(a[1])]?.offset || 0;
    if (name === "shader_vertex_attr_size") return metadata?.attributes[Number(a[1])]?.size || 0;
    throw new Error(`shader intrinsic ${name} may only execute inside pre-transpiled WGSL`);
  },

  bufferUsage() {
    if (!globalThis.GPUBufferUsage) return 0;
    return GPUBufferUsage.COPY_SRC | GPUBufferUsage.COPY_DST | GPUBufferUsage.STORAGE |
      GPUBufferUsage.VERTEX | GPUBufferUsage.INDEX | GPUBufferUsage.INDIRECT;
  },

  createBuffer(size, label, uniform = false) {
    if (!this.device) return 0;
    const usage = uniform
      ? GPUBufferUsage.COPY_DST | GPUBufferUsage.UNIFORM
      : this.bufferUsage();
    return this.put("buffer", this.device.createBuffer({ label, size: align(Math.max(4, Number(size)), 4), usage }));
  },

  ensureEncoder() {
    if (this.device && !this.commandEncoder) this.commandEncoder = this.device.createCommandEncoder();
    return this.commandEncoder;
  },

  formatFor(value, depth = false) {
    if (value === 72) return "depth16unorm";
    if (depth || value === 43) return "depth32float";
    if (value === 10) return "r16float";
    if (value === 17) return "r32float";
    if (value === 23) return "rgba8unorm";
    if (value === 30) return (this.rg11Renderable || this.rg11Storage) ? "rg11b10ufloat" : "rgba16float";
    if (value === 39) return "rgba16float";
    if (value === 45) return "bc1-rgba-unorm";
    if (value === 47) return "bc3-rgba-unorm";
    if (value === 48) return "bc3-rgba-unorm-srgb";
    if (value === 49) return "bc4-r-unorm";
    if (value === 51) return "bc5-rg-unorm";
    if (value === 55) return "bc7-rgba-unorm";
    if (value === 56) return "bc7-rgba-unorm-srgb";
    if (value === 68) return "astc-4x4-unorm";
    if (value === 69) return "astc-4x4-unorm-srgb";
    if (value === 70) return "astc-6x6-unorm";
    if (value === 71) return "astc-6x6-unorm-srgb";
    return this.format;
  },

  texture(id) { return this.get(id, "texture"); },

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
  },

  clearBindGroupCaches() {
    if (this.frameBindGroups) {
      for (let i = 0; i < this.frameBindGroups.length; i++) this.frameBindGroups[i].clear();
    }
    this.boundBindGroup = null;
  },

  textureDefaultView(record) {
    if (!record) return null;
    if (record.kind === 3) {
      return (record.defaultView ||= record.texture.createView({ dimension: "2d-array", baseArrayLayer: 0, arrayLayerCount: record.depth }));
    }
    return (record.defaultView ||= record.texture.createView());
  },

  textureLayerView(record, layer) {
    if (!record) return null;
    if (record.kind !== 3 && record.depth <= 1) {
      if (record.mipCount > 1) {
        return (record.mip0View ||= record.texture.createView({ dimension: "2d", baseMipLevel: 0, mipLevelCount: 1 }));
      }
      return this.textureDefaultView(record);
    }
    const idx = Math.max(0, Math.min(record.depth - 1, Math.trunc(Number(layer) || 0)));
    record.layerViews ||= [];
    return (record.layerViews[idx] ||= record.texture.createView({
      dimension: "2d",
      baseArrayLayer: idx,
      arrayLayerCount: 1,
      baseMipLevel: 0,
      mipLevelCount: 1,
    }));
  },

  pipelineId(pipeline) {
    let id = this.pipelineIds.get(pipeline);
    if (!id) {
      id = this.nextPipelineId++;
      this.pipelineIds.set(pipeline, id);
    }
    return id;
  },

  bindGroupLayout0(pipeline) {
    let layout = this.bindGroupLayouts.get(pipeline);
    if (!layout) {
      layout = pipeline.getBindGroupLayout(0);
      this.bindGroupLayouts.set(pipeline, layout);
    }
    return layout;
  },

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
  },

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
  },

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
  },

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
  },

  stencilFace(state) {
    const ops = ["keep", "zero", "replace", "increment-clamp", "decrement-clamp", "invert", "increment-wrap", "decrement-wrap"];
    return { compare: COMPARE_FUNCTIONS[state.stencilCompare || 0] || "always", passOp: ops[state.stencilPassOp || 0] || "keep",
      failOp: "keep", depthFailOp: "keep" };
  },

  textureView(id) { return this.textureDefaultView(this.texture(id)); },

  internState(desc) {
    const key = `${desc.primitive}|${desc.cull}|${desc.winding}|${desc.depthCompare}|${desc.depthWrite ? 1 : 0}|${desc.blend}|${desc.colorMask}|${desc.stencilCompare || 0}|${desc.stencilPassOp || 0}`;
    const existing = this.stateCache.get(key);
    if (existing) return existing;
    const id = this.put("state", desc);
    this.stateCache.set(key, id);
    return id;
  },

  createGraphicsShader(vertexSource, fragmentSource, vsEntry, fsEntry) {
    if (!this.device) return 0;
    const vertexStorages = this.validateShaderStorageSlots(vertexSource, "gpu_shader_graphics_create");
    const fragmentStorages = fragmentSource ? this.validateShaderStorageSlots(fragmentSource, "gpu_shader_graphics_create") : [];
    if (!vertexStorages || !fragmentStorages) return 0;
    const vs = vsEntry || "main";
    const fs = fsEntry || "main";
    const vertex = this.getOrCreateShaderModule(vertexSource, vs, "vertex");
    const fragment = fragmentSource ? this.getOrCreateShaderModule(fragmentSource, fs, "fragment") : null;
    const source = `${vertexSource}\n${fragmentSource}`;
    return this.put("shader", {
      vertex, fragment, source,
      vs, fs,
      usesRoot: source.includes("ns_root_block"),
      usesReadTexture: source.includes("ns_read_texture"),
      usesWriteTexture: source.includes("ns_write_texture"),
      usesWriteTextureSecondary: source.includes("ns_secondary_write_texture"),
      storageSlots: [...new Set([...vertexStorages, ...fragmentStorages])].sort((x, y) => x - y),
      usesShadowMap: source.includes("ns_shadow_map"),
      usesShadowSampler: source.includes("ns_shadow_sampler"),
      usesTextureMap: source.includes("ns_texture_map"),
      usesTextureSampler: this.shaderCalls(source, "ns_texture_sample") || this.shaderCalls(source, "ns_texture_sample_lod") || this.shaderCalls(source, "ns_texture_sample_grad") || this.shaderCalls(source, "ns_texture_array_sample"),
      usesMaskMap: source.includes("ns_mask_map"),
      usesMaskLinear: this.shaderCalls(source, "ns_mask_sample_lod") || this.shaderCalls(source, "ns_mask_sample_grad"),
      usesMaskSampler: this.shaderCalls(source, "ns_mask_sample") || this.shaderCalls(source, "ns_mask_sample_lod") || this.shaderCalls(source, "ns_mask_sample_grad"),
    });
  },

  createComputeShader(rawSource, entryName) {
    if (!this.device) return 0;
    const source = specializeComputeSource(rawSource, this.nativeF16, this.rg11Storage);
    const storageSlots = this.validateShaderStorageSlots(source, "gpu_shader_compute_create");
    if (!storageSlots) return 0;
    const entry = entryName || "main";
    const workgroupSize = computeWorkgroupSize(source, entry);
    const compute = this.getOrCreateShaderModule(source, entry, "compute");
    const shader = {
      compute, source,
      cs: entry, workgroupSize,
      usesRoot: source.includes("ns_root_block"),
      usesReadTexture: source.includes("ns_read_texture"),
      usesWriteTexture: source.includes("ns_write_texture"),
      usesWriteTextureSecondary: source.includes("ns_secondary_write_texture"),
      storageSlots,
      usesTextureMap: source.includes("ns_texture_map"),
      usesTextureSampler: this.shaderCalls(source, "ns_texture_sample") || this.shaderCalls(source, "ns_texture_sample_lod") || this.shaderCalls(source, "ns_texture_sample_grad") || this.shaderCalls(source, "ns_texture_array_sample"),
      usesMaskMap: source.includes("ns_mask_map"),
      usesMaskLinear: this.shaderCalls(source, "ns_mask_sample_lod") || this.shaderCalls(source, "ns_mask_sample_grad"),
      usesMaskSampler: this.shaderCalls(source, "ns_mask_sample") || this.shaderCalls(source, "ns_mask_sample_lod") || this.shaderCalls(source, "ns_mask_sample_grad"),
    };
    const handle = this.put("shader", shader);
    if (this.autoPrewarmCompute && workgroupSize) {
      this.enqueuePipelineTask(this.computePipelineSpec(shader), 1, shader, "");
    }
    return handle;
  },

  pipelineNow() {
    return typeof performance !== "undefined" && performance.now ? performance.now() : Date.now();
  },

  resetPipelineCaches() {
    this.shaderModuleCache.clear();
    this.shaderModuleIds = new WeakMap();
    this.nextShaderModuleId = 1;
    this.stateCache.clear();
    this.renderPipelineCache.clear();
    this.renderPipelinePending.clear();
    this.computePipelineCache.clear();
    this.computePipelinePending.clear();
    this.pipelineTasks.length = 0;
    this.pipelineTasksByKey.clear();
    this.pipelineQueue.length = 0;
    this.pipelineInFlight = 0;
    this.activePassFormatKey = "";
    this.mipPipelineCache?.clear?.();
    for (const entry of this.resources.values()) {
      if (entry.kind === "shader" && entry.value) {
        entry.value._fastPipelines?.clear?.();
        entry.value.pipeline = null;
      }
    }
  },

  resetPipelineProfile() {
    this.profileEntries.length = 0;
    this.profileEntriesByKey.clear();
    const s = this.profileStats;
    s.shaderModuleHits = 0;
    s.shaderModuleMisses = 0;
    s.pipelineHits = 0;
    s.pipelineMisses = 0;
    s.promiseReuses = 0;
    s.syncFallbacks = 0;
    s.totalCompileMs = 0;
    s.wallCompileStartMs = -1;
    s.wallCompileEndMs = -1;
    s.firstUseWaitMs = 0;
    s.firstFrameCommitMs = -1;
    s.firstFrameReadyMs = -1;
    s.firstFrameQueueMs = -1;
    s.firstFrameSubmitted = false;
  },

  profileEntry(key, label) {
    let rec = this.profileEntriesByKey.get(key);
    if (!rec) {
      rec = { key, label, compileMs: 0, waitMs: 0, cached: false, syncFallback: false, error: "" };
      this.profileEntriesByKey.set(key, rec);
      this.profileEntries.push(rec);
    }
    return rec;
  },

  recordPipelineCompile(key, label, startMs, endMs, { error = "", sync = false } = {}) {
    if (!this.profileEnabled) return;
    const dt = Math.max(0, endMs - startMs);
    const s = this.profileStats;
    s.totalCompileMs += dt;
    if (s.wallCompileStartMs < 0 || startMs < s.wallCompileStartMs) s.wallCompileStartMs = startMs;
    if (endMs > s.wallCompileEndMs) s.wallCompileEndMs = endMs;
    const rec = this.profileEntry(key, label);
    rec.compileMs = dt;
    if (sync) {
      rec.syncFallback = true;
      rec.waitMs += dt;
      s.syncFallbacks++;
      s.firstUseWaitMs += dt;
    }
    if (error) rec.error = String(error);
  },

  getOrCreateShaderModule(source, label = "", stage = "") {
    if (!this.device || !source) return null;
    const cached = this.shaderModuleCache.get(source);
    if (cached) {
      if (this.profileEnabled) this.profileStats.shaderModuleHits++;
      return cached;
    }
    if (this.profileEnabled) this.profileStats.shaderModuleMisses++;
    const desc = label ? { label: `ns:${stage || "wgsl"}:${label}`, code: source } : { code: source };
    const module = this.device.createShaderModule(desc);
    const moduleId = this.nextShaderModuleId++;
    this.shaderModuleIds.set(module, moduleId);
    this.shaderModuleCache.set(source, module);
    module.getCompilationInfo?.().then(info => {
      for (const message of info.messages || []) {
        if (message.type === "error") {
          const context = source.split("\n").slice(Math.max(0, message.lineNum - 2), message.lineNum + 1).join("\n");
          console.error(`Nanoscript ${stage || "shader"} WGSL ${message.lineNum}:${message.linePos}: ${message.message}\n${context}`);
        } else if (message.type === "warning") {
          console.warn(`Nanoscript ${stage || "shader"} WGSL ${message.lineNum}:${message.linePos}: ${message.message}`);
        }
      }
    }).catch?.(() => {});
    return module;
  },

  shaderModuleId(module) {
    if (!module) return 0;
    let id = this.shaderModuleIds.get(module);
    if (!id) {
      id = this.nextShaderModuleId++;
      this.shaderModuleIds.set(module, id);
    }
    return id;
  },

  computeActivePassFormatKey() {
    const colorFormats = this.activeColorFormats != null ? this.activeColorFormats : [this.format];
    const depthFormat = this.activeDepthFormat || "";
    const stencilFormat = this.activeStencilFormat || "";
    const screenDepthTest = stencilFormat && this.activeScreenDepthTest ? 1 : 0;
    const sampleCount = this.activeSampleCount || 1;
    return `${colorFormats.join(",")}|${depthFormat}|${stencilFormat}|${screenDepthTest}|${sampleCount}`;
  },

  updateActivePassFormatKey() {
    this.activePassFormatKey = this.computeActivePassFormatKey();
    return this.activePassFormatKey;
  },

  computePipelineSpec(shader) {
    if (!shader?.compute) return null;
    const modId = this.shaderModuleId(shader.compute);
    const entry = shader.cs || "main";
    const key = `c|${modId}|${entry}`;
    const label = `ns:compute:${entry}`;
    const descriptor = {
      label,
      layout: "auto",
      compute: { module: shader.compute, entryPoint: entry },
    };
    return { kind: "compute", key, label, descriptor };
  },

  renderPipelineSpec(shader, state, colorFormats, depthFormat, stencilFormat, screenDepthTest, sampleCount) {
    if (!shader?.vertex) return null;
    const vsEntry = shader.vs || "main";
    const fsEntry = shader.fragment ? (shader.fs || "main") : "";
    const vsId = this.shaderModuleId(shader.vertex);
    const fsId = shader.fragment ? this.shaderModuleId(shader.fragment) : 0;
    const topology = state.primitive === 1 ? "line-list" : "triangle-list";
    const frontFace = state.winding === 1 ? "cw" : "ccw";
    const cullMode = state.cull === 2 ? "back" : "none";
    const blendMode = shader.fragment ? (state.blend || 0) : 0;
    const writeMask = state.colorMask !== undefined ? (state.colorMask & 15) : 15;
    const count = sampleCount > 1 ? sampleCount : 1;
    const hasDepth = !!depthFormat;
    const hasStencil = !!stencilFormat;
    const effDepthTest = hasDepth || (hasStencil && !!screenDepthTest);
    const depthWrite = effDepthTest && !!state.depthWrite;
    const depthCompare = effDepthTest ? (COMPARE_FUNCTIONS[state.depthCompare || 0] || "always") : "always";
    const stencilCompare = hasStencil ? (state.stencilCompare || 0) : 0;
    const stencilPassOp = hasStencil ? (state.stencilPassOp || 0) : 0;

    const blend = blendMode === 1
      ? { color: { srcFactor: "src-alpha", dstFactor: "one-minus-src-alpha", operation: "add" },
          alpha: { srcFactor: "one", dstFactor: "one-minus-src-alpha", operation: "add" } }
      : blendMode === 2
        ? { color: { srcFactor: "one", dstFactor: "one-minus-src-alpha", operation: "add" },
            alpha: { srcFactor: "one", dstFactor: "one-minus-src-alpha", operation: "add" } }
        : blendMode === 3
          ? { color: { srcFactor: "src-alpha", dstFactor: "one", operation: "add" },
              alpha: { srcFactor: "one", dstFactor: "one", operation: "add" } }
          : undefined;
    const targets = shader.fragment
      ? colorFormats.map(format => ({ format, ...(blend ? { blend } : {}), ...(writeMask !== 15 ? { writeMask } : {}) }))
      : [];

    const key = `r|${vsId}:${vsEntry}|${fsId}:${fsEntry}|${topology}|${frontFace}|${cullMode}|${blendMode}|${writeMask}|${colorFormats.join(",")}|${depthFormat || ""}|${stencilFormat || ""}|${effDepthTest ? 1 : 0}|${depthWrite ? 1 : 0}|${depthCompare}|${stencilCompare}|${stencilPassOp}|${count}`;
    const label = shader.fragment ? `ns:render:${vsEntry}+${fsEntry}` : `ns:render:${vsEntry}`;
    const descriptor = {
      label,
      layout: "auto",
      vertex: { module: shader.vertex, entryPoint: vsEntry },
      ...(shader.fragment ? { fragment: { module: shader.fragment, entryPoint: fsEntry, targets } } : {}),
      primitive: { topology, frontFace, cullMode },
      ...(count > 1 ? { multisample: { count } } : {}),
      ...(hasDepth ? { depthStencil: { format: depthFormat, depthWriteEnabled: depthWrite, depthCompare } } : {}),
      ...(hasStencil ? { depthStencil: { format: stencilFormat,
        depthWriteEnabled: depthWrite,
        depthCompare,
        stencilFront: this.stencilFace(state), stencilBack: this.stencilFace(state),
        stencilReadMask: 0xff, stencilWriteMask: 0xff } } : {}),
    };
    return { kind: "render", key, label, descriptor };
  },

  emitPipelineProgress() {
    if (!this.onPipelineProgress) return;
    this.onPipelineProgress({
      total: this.pipelineTasks.length,
      completed: this.pipelineCompletedCount(),
      pending: this.pipelinePendingCount(),
      failed: this.pipelineFailedCount(),
      progress: this.pipelineProgressValue(),
    });
  },

  pipelineCompletedCount() {
    let n = 0;
    for (let i = 0; i < this.pipelineTasks.length; i++) {
      const st = this.pipelineTasks[i].state;
      if (st === 3 || st === 4) n++;
    }
    return n;
  },

  pipelinePendingCount() {
    let n = 0;
    for (let i = 0; i < this.pipelineTasks.length; i++) {
      const st = this.pipelineTasks[i].state;
      if (st === 1 || st === 2) n++;
    }
    return n;
  },

  pipelineFailedCount() {
    let n = 0;
    for (let i = 0; i < this.pipelineTasks.length; i++) {
      if (this.pipelineTasks[i].state === 4) n++;
    }
    return n;
  },

  pipelineProgressValue() {
    return this.pipelineTasks.length === 0 ? 1 : this.pipelineCompletedCount() / this.pipelineTasks.length;
  },

  pipelineAllReady(minPriority = 2) {
    for (let i = 0; i < this.pipelineTasks.length; i++) {
      const task = this.pipelineTasks[i];
      if (task.priority <= minPriority && (task.state === 1 || task.state === 2)) return false;
    }
    return true;
  },

  enqueuePipelineTask(spec, priority = 1, shader = null, fastKey = "") {
    if (!spec || !this.device) return 0;
    const clampedPriority = Math.max(0, Math.min(2, Math.trunc(Number(priority) || 0)));
    const existing = this.pipelineTasksByKey.get(spec.key);
    if (existing) {
      if (clampedPriority < existing.priority) {
        existing.priority = clampedPriority;
        if (existing.state === 1) {
          this.pipelineQueue.sort((a, b) => (a.priority - b.priority) || (a.handle - b.handle));
        }
      }
      if (existing.state === 1 || existing.state === 2) {
        if (this.profileEnabled) this.profileStats.promiseReuses++;
      } else if (existing.state === 3 && this.profileEnabled) {
        this.profileStats.pipelineHits++;
      }
      if (shader && fastKey && existing.pipeline) {
        shader._fastPipelines ||= new Map();
        shader._fastPipelines.set(fastKey, existing.pipeline);
      }
      return existing.handle;
    }

    const cache = spec.kind === "compute" ? this.computePipelineCache : this.renderPipelineCache;
    const cached = cache.get(spec.key);
    const handle = this.pipelineTasks.length + 1;
    if (cached) {
      if (this.profileEnabled) this.profileStats.pipelineHits++;
      const task = {
        handle, kind: spec.kind, key: spec.key, label: spec.label, priority: clampedPriority,
        state: 3, descriptor: null, shader, fastKey, pipeline: cached, error: "",
        compileMs: 0, promise: Promise.resolve(cached), resolve: null,
      };
      this.pipelineTasks.push(task);
      this.pipelineTasksByKey.set(spec.key, task);
      if (shader && fastKey) {
        shader._fastPipelines ||= new Map();
        shader._fastPipelines.set(fastKey, cached);
      }
      return handle;
    }

    if (this.profileEnabled) this.profileStats.pipelineMisses++;
    let resolveFn = null;
    const promise = new Promise(resolve => { resolveFn = resolve; });
    const task = {
      handle, kind: spec.kind, key: spec.key, label: spec.label, priority: clampedPriority,
      state: 1, descriptor: spec.descriptor, shader, fastKey, pipeline: null, error: "",
      compileMs: 0, promise, resolve: resolveFn,
    };
    this.pipelineTasks.push(task);
    this.pipelineTasksByKey.set(spec.key, task);
    this.pipelineQueue.push(task);
    this.pipelineQueue.sort((a, b) => (a.priority - b.priority) || (a.handle - b.handle));
    this.pumpPipelineQueue();
    return handle;
  },

  pumpPipelineQueue() {
    if (!this.device) return;
    const limit = Math.max(1, this.pipelineConcurrency || 4);
    while (this.pipelineInFlight < limit && this.pipelineQueue.length > 0) {
      const task = this.pipelineQueue.shift();
      if (task.state !== 1) continue;
      const cache = task.kind === "compute" ? this.computePipelineCache : this.renderPipelineCache;
      const pending = task.kind === "compute" ? this.computePipelinePending : this.renderPipelinePending;
      const already = cache.get(task.key);
      if (already) {
        task.pipeline = already;
        task.state = 3;
        if (task.shader && task.fastKey) {
          task.shader._fastPipelines ||= new Map();
          task.shader._fastPipelines.set(task.fastKey, already);
        }
        task.resolve?.(already);
        this.emitPipelineProgress();
        continue;
      }
      task.state = 2;
      this.pipelineInFlight++;
      const t0 = this.pipelineNow();
      let p;
      try {
        if (task.kind === "compute") {
          p = typeof this.device.createComputePipelineAsync === "function"
            ? this.device.createComputePipelineAsync(task.descriptor)
            : Promise.resolve().then(() => this.device.createComputePipeline(task.descriptor));
        } else {
          p = typeof this.device.createRenderPipelineAsync === "function"
            ? this.device.createRenderPipelineAsync(task.descriptor)
            : Promise.resolve().then(() => this.device.createRenderPipeline(task.descriptor));
        }
      } catch (err) {
        p = Promise.reject(err);
      }
      pending.set(task.key, p);
      p.then(pipeline => {
        const t1 = this.pipelineNow();
        pending.delete(task.key);
        if (pipeline && !cache.has(task.key)) cache.set(task.key, pipeline);
        const resolved = cache.get(task.key) || pipeline;
        if (task.state !== 3) {
          task.pipeline = resolved;
          task.state = 3;
          task.compileMs = Math.max(0, t1 - t0);
          this.recordPipelineCompile(task.key, task.label, t0, t1);
        }
        if (task.shader) {
          if (task.kind === "compute") task.shader.pipeline = resolved;
          else if (task.fastKey) {
            task.shader._fastPipelines ||= new Map();
            task.shader._fastPipelines.set(task.fastKey, resolved);
          }
        }
        task.resolve?.(resolved);
      }, err => {
        const t1 = this.pipelineNow();
        pending.delete(task.key);
        if (task.state !== 3) {
          task.state = 4;
          task.error = String(err?.message || err);
          task.compileMs = Math.max(0, t1 - t0);
          this.recordPipelineCompile(task.key, task.label, t0, t1, { error: task.error });
          console.error(`Nanoscript pipeline async compile failed (${task.label}): ${task.error}`);
        }
        task.resolve?.(null);
      }).finally(() => {
        this.pipelineInFlight = Math.max(0, this.pipelineInFlight - 1);
        this.emitPipelineProgress();
        this.pumpPipelineQueue();
      });
    }
  },

  waitForPrewarm(minPriority = 2) {
    const pending = [];
    for (let i = 0; i < this.pipelineTasks.length; i++) {
      const task = this.pipelineTasks[i];
      if (task.priority <= minPriority && task.promise) pending.push(task.promise);
    }
    return Promise.all(pending);
  },

  prewarmEmbeddedShaders() {
    if (!this.device || !this.shaders?.size) return 0;
    let count = 0;
    for (const meta of this.shaders.values()) {
      if (!meta?.wgsl) continue;
      const code = meta.stage === 3 ? specializeComputeSource(meta.wgsl, this.nativeF16, this.rg11Storage) : meta.wgsl;
      const stageName = meta.stage === 1 ? "vertex" : meta.stage === 2 ? "fragment" : meta.stage === 3 ? "compute" : "wgsl";
      if (this.getOrCreateShaderModule(code, meta.name, stageName)) count++;
    }
    return count;
  },

  prewarmEmbeddedComputePipelines(priority = 1) {
    if (!this.device || !this.shaders?.size) return 0;
    let count = 0;
    for (const meta of this.shaders.values()) {
      if (meta?.stage !== 3 || !meta.wgsl) continue;
      const code = specializeComputeSource(meta.wgsl, this.nativeF16, this.rg11Storage);
      if (this.shaderStorageSlots(code).length > this.storageSlotCount()) continue;
      const entry = meta.name || "main";
      if (!computeWorkgroupSize(code, entry)) continue;
      const module = this.getOrCreateShaderModule(code, entry, "compute");
      if (!module) continue;
      const modId = this.shaderModuleId(module);
      const key = `c|${modId}|${entry}`;
      const label = `ns:compute:${entry}`;
      this.enqueuePipelineTask({
        kind: "compute", key, label,
        descriptor: { label, layout: "auto", compute: { module, entryPoint: entry } },
      }, priority);
      count++;
    }
    return count;
  },

  getPipelineProfile() {
    const s = this.profileStats;
    const totalLookups = s.shaderModuleHits + s.shaderModuleMisses + s.pipelineHits + s.pipelineMisses;
    const hits = s.shaderModuleHits + s.pipelineHits + s.promiseReuses;
    const wallMs = s.wallCompileStartMs >= 0 && s.wallCompileEndMs >= s.wallCompileStartMs
      ? s.wallCompileEndMs - s.wallCompileStartMs
      : 0;
    return {
      backend: "webgpu",
      concurrency: this.pipelineConcurrency,
      total: this.pipelineTasks.length,
      completed: this.pipelineCompletedCount(),
      pending: this.pipelinePendingCount(),
      failed: this.pipelineFailedCount(),
      shaderModuleHits: s.shaderModuleHits,
      shaderModuleMisses: s.shaderModuleMisses,
      pipelineHits: s.pipelineHits,
      pipelineMisses: s.pipelineMisses,
      promiseReuses: s.promiseReuses,
      syncFallbacks: s.syncFallbacks,
      totalCompileMs: Number(s.totalCompileMs.toFixed(2)),
      wallCompileMs: Number(wallMs.toFixed(2)),
      firstUseWaitMs: Number(s.firstUseWaitMs.toFixed(2)),
      firstFrameReadyMs: s.firstFrameReadyMs >= 0 ? Number(s.firstFrameReadyMs.toFixed(2)) : -1,
      firstFrameQueueMs: s.firstFrameQueueMs >= 0 ? Number(s.firstFrameQueueMs.toFixed(2)) : -1,
      cacheHitRate: totalLookups > 0 ? Number((hits / (totalLookups + s.promiseReuses)).toFixed(4)) : 1,
      entries: this.profileEntries.map(e => ({
        name: e.label,
        compileMs: Number(e.compileMs.toFixed(2)),
        waitMs: Number(e.waitMs.toFixed(2)),
        syncFallback: e.syncFallback,
        ...(e.error ? { error: e.error } : {}),
      })),
    };
  },

  computePipeline(shader) {
    if (!shader?.compute || !this.device) return null;
    if (shader.pipeline) return shader.pipeline;
    const spec = this.computePipelineSpec(shader);
    if (!spec) return null;
    const cached = this.computePipelineCache.get(spec.key);
    if (cached) {
      if (this.profileEnabled) this.profileStats.pipelineHits++;
      shader.pipeline = cached;
      return cached;
    }
    const t0 = this.pipelineNow();
    const pipeline = this.device.createComputePipeline(spec.descriptor);
    const t1 = this.pipelineNow();
    this.computePipelineCache.set(spec.key, pipeline);
    shader.pipeline = pipeline;
    const existing = this.pipelineTasksByKey.get(spec.key);
    if (existing) {
      existing.pipeline = pipeline;
      if (existing.state !== 3) {
        existing.state = 3;
        existing.compileMs = Math.max(0, t1 - t0);
        existing.resolve?.(pipeline);
      }
    }
    this.recordPipelineCompile(spec.key, spec.label, t0, t1, { sync: true });
    return pipeline;
  },

  graphicsPipeline(shaderHandle = this.currentShader, stateHandle = this.currentState) {
    const shader = this.get(shaderHandle, "shader");
    if (!shader?.vertex || !this.device) return null;
    const fmtKey = (this.pass && this.activePassFormatKey) ? this.activePassFormatKey : this.computeActivePassFormatKey();
    const fastKey = `${stateHandle}|${fmtKey}`;
    if (shader._fastPipelines) {
      const hit = shader._fastPipelines.get(fastKey);
      if (hit) return hit;
    } else {
      shader._fastPipelines = new Map();
    }
    const state = this.get(stateHandle, "state") || {};
    const colorFormats = this.activeColorFormats != null ? this.activeColorFormats : [this.format];
    const depthFormat = this.activeDepthFormat || null;
    const stencilFormat = this.activeStencilFormat || null;
    const sampleCount = this.activeSampleCount || 1;
    const screenDepthTest = !!(stencilFormat && this.activeScreenDepthTest);
    const spec = this.renderPipelineSpec(shader, state, colorFormats, depthFormat, stencilFormat, screenDepthTest, sampleCount);
    if (!spec) return null;

    const cached = this.renderPipelineCache.get(spec.key);
    if (cached) {
      if (this.profileEnabled) this.profileStats.pipelineHits++;
      shader._fastPipelines.set(fastKey, cached);
      return cached;
    }
    const t0 = this.pipelineNow();
    const pipeline = this.device.createRenderPipeline(spec.descriptor);
    const t1 = this.pipelineNow();
    this.renderPipelineCache.set(spec.key, pipeline);
    shader._fastPipelines.set(fastKey, pipeline);
    const existing = this.pipelineTasksByKey.get(spec.key);
    if (existing) {
      existing.pipeline = pipeline;
      if (existing.state !== 3) {
        existing.state = 3;
        existing.compileMs = Math.max(0, t1 - t0);
        existing.resolve?.(pipeline);
      }
    }
    this.recordPipelineCompile(spec.key, spec.label, t0, t1, { sync: true });
    return pipeline;
  },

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
  },

  storageSlotCount() {
    if (!this.device) return 0;
    if (this._storageSlotCount >= 0) return this._storageSlotCount;
    const perStage = Number(this.device.limits?.maxStorageBuffersPerShaderStage ?? 8);
    const bindings = Number(this.device.limits?.maxBindingsPerBindGroup ?? 1000) - STORAGE_BINDING_BASE;
    this._storageSlotCount = Math.max(0, Math.min(perStage, bindings));
    return this._storageSlotCount;
  },

  shaderStorageSlots(source) {
    const slots = new Set();
    for (const match of String(source).matchAll(/ns_storage_buffer_(\d+)/g)) slots.add(Number(match[1]));
    return [...slots].sort((a, b) => a - b);
  },

  shaderCalls(source, name) {
    const calls = source.match(new RegExp(`\\b${name}\\s*\\(`, "g"))?.length || 0;
    const definitions = source.match(new RegExp(`\\bfn\\s+${name}\\s*\\(`, "g"))?.length || 0;
    return calls > definitions;
  },

  validateShaderStorageSlots(source, operation) {
    const slots = this.shaderStorageSlots(source);
    const required = slots.length ? slots[slots.length - 1] + 1 : 0;
    const available = this.storageSlotCount();
    if (required <= available) return slots;
    console.error(`Nanoscript ${operation}: shader requires ${required} storage slots, but this WebGPU device supports ${available}.`);
    return null;
  },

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
        this.defaultSampler ||= this.device.createSampler({ minFilter: "linear", magFilter: "linear", mipmapFilter: "linear", addressModeU: "clamp-to-edge", addressModeV: "clamp-to-edge" });
        entries.push({ binding: 4, resource: this.defaultSampler });
      }
      if (texMaskRec) entries.push({ binding: 5, resource: this.textureDefaultView(texMaskRec) });
      if (shader.usesMaskSampler) {
        if (shader.usesMaskLinear) {
          this.defaultSampler ||= this.device.createSampler({ minFilter: "linear", magFilter: "linear", mipmapFilter: "linear", addressModeU: "clamp-to-edge", addressModeV: "clamp-to-edge" });
          entries.push({ binding: 6, resource: this.defaultSampler });
        } else {
          this.nearestSampler ||= this.device.createSampler({ minFilter: "nearest", magFilter: "nearest", addressModeU: "clamp-to-edge", addressModeV: "clamp-to-edge" });
          entries.push({ binding: 6, resource: this.nearestSampler });
        }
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
  },

  // A pass label states what the pass does; WebGPU carries it into error
  // messages and capture tools, so keep a placeholder rather than drop it.
  passLabel(pointer, fallback) {
    return this.readString(Number(pointer || 0)) || fallback;
  },
});
