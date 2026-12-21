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
    if (value === 30) return this.rg11Storage ? "rg11b10ufloat" : "rgba16float";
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
    if (record.kind !== 3 && record.depth <= 1) return this.textureDefaultView(record);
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

  graphicsPipeline(shaderHandle = this.currentShader, stateHandle = this.currentState) {
    const shader = this.get(shaderHandle, "shader");
    if (!shader?.vertex || !this.device) return null;
    shader.pipelines ||= new Map();
    const state = this.get(stateHandle, "state") || {};
    const colorFormats = this.activeColorFormats != null ? this.activeColorFormats : [this.format];
    const depthFormat = this.activeDepthFormat || null;
    const stencilFormat = this.activeStencilFormat || null;
    const sampleCount = this.activeSampleCount || 1;
    const screenDepthTest = !!(stencilFormat && this.activeScreenDepthTest);
    const key = `${stateHandle}:${colorFormats.join(",")}:${depthFormat || ""}:${stencilFormat || ""}:${screenDepthTest}:${sampleCount}`;
    if (!shader.pipelines.has(key)) {
      const topology = state.primitive === 1 ? "line-list" : "triangle-list";
      const blend = state.blend === 1
        ? { color: { srcFactor: "src-alpha", dstFactor: "one-minus-src-alpha", operation: "add" },
            alpha: { srcFactor: "one", dstFactor: "one-minus-src-alpha", operation: "add" } }
        : state.blend === 2
          ? { color: { srcFactor: "one", dstFactor: "one-minus-src-alpha", operation: "add" },
              alpha: { srcFactor: "one", dstFactor: "one-minus-src-alpha", operation: "add" } }
          : state.blend === 3
            ? { color: { srcFactor: "src-alpha", dstFactor: "one", operation: "add" },
                alpha: { srcFactor: "one", dstFactor: "one", operation: "add" } }
            : undefined;
      const writeMask = state.colorMask !== undefined ? state.colorMask : 15;
      const targets = colorFormats.map(format => ({ format, ...(blend ? { blend } : {}), ...(writeMask !== 15 ? { writeMask } : {}) }));
      shader.pipelines.set(key, this.device.createRenderPipeline({
        layout: "auto",
        vertex: { module: shader.vertex, entryPoint: shader.vs || "main" },
        ...(shader.fragment ? { fragment: { module: shader.fragment, entryPoint: shader.fs || "main", targets } } : {}),
        primitive: { topology, frontFace: state.winding === 1 ? "cw" : "ccw", cullMode: state.cull === 2 ? "back" : "none" },
        ...(sampleCount > 1 ? { multisample: { count: sampleCount } } : {}),
        ...(depthFormat ? { depthStencil: { format: depthFormat, depthWriteEnabled: !!state.depthWrite, depthCompare: COMPARE_FUNCTIONS[state.depthCompare || 0] || "always" } } : {}),
        ...(stencilFormat ? { depthStencil: { format: stencilFormat,
          depthWriteEnabled: screenDepthTest && !!state.depthWrite,
          depthCompare: screenDepthTest ? COMPARE_FUNCTIONS[state.depthCompare || 0] || "always" : "always",
          stencilFront: this.stencilFace(state), stencilBack: this.stencilFace(state),
          stencilReadMask: 0xff, stencilWriteMask: 0xff } } : {}),
      }));
    }
    return shader.pipelines.get(key);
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
