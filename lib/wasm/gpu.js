Object.assign(NSBrowserRuntime.prototype, {
  gpu(name, a) {
    const view = () => this.view();
    if (name === "gpu_texture_new" || name === "gpu_texture_new_2d" || name === "gpu_texture_none") {
      const values = name === "gpu_texture_none" ? [0, 0, 0, 0, 1, 0, 0, 0] :
        name === "gpu_texture_new_2d" ? [0, a[0], a[1], 1, a[2], a[3], 1, 0] : [0, ...a.slice(0, 7)];
      const label = name === "gpu_texture_new_2d" ? a[4] : a[7];
      if (name !== "gpu_texture_none") values[0] = this.gpu("gpu_texture_create", [...values.slice(1), label]);
      const result = this.allocStruct(32);
      const v = this.view();
      values.forEach((value, i) => v.setUint32(result + i * 4, Number(value), true));
      return result;
    }
    if (name === "gpu_texture_valid") return view().getUint32(Number(a[0]), true) !== 0 ? 1 : 0;
    if (name === "gpu_texture_bytes") {
      const p = Number(a[0]);
      return BigInt(this.gpu("gpu_pixel_format_surface_pitch", [view().getInt32(p + 16, true), view().getInt32(p + 4, true), view().getInt32(p + 8, true), 1]));
    }
    if (name === "gpu_texture_update" || name === "gpu_texture_update_all") {
      const p = Number(a[0]), size = name === "gpu_texture_update_all" ? this.gpu("gpu_texture_bytes", [p]) : a[4];
      this.gpu("gpu_texture_upload", [view().getUint32(p, true), name === "gpu_texture_update_all" ? 0 : a[1], name === "gpu_texture_update_all" ? 0 : a[2], name === "gpu_texture_update_all" ? a[1] : a[3], size]);
      return;
    }
    if (name === "gpu_texture_release") { this.gpu("gpu_texture_destroy", [view().getUint32(Number(a[0]), true)]); return; }
    if (name === "gpu_sampler_new") {
      const id = this.gpu("gpu_sampler_create", a), result = this.allocStruct(36);
      const v = this.view();
      v.setUint32(result, Number(id), true);
      a.forEach((value, i) => v.setInt32(result + 4 + i * 4, Number(value), true));
      return result;
    }
    if (name === "gpu_sampler_valid") return view().getUint32(Number(a[0]), true) !== 0 ? 1 : 0;
    if (name === "gpu_sampler_release") { this.gpu("gpu_sampler_destroy", [view().getUint32(Number(a[0]), true)]); return; }
    if (name === "gpu_render_state_new") {
      const id = this.gpu("gpu_state_create", a), result = this.allocStruct(32);
      const v = this.view();
      v.setUint32(result, Number(id), true);
      a.forEach((value, i) => v.setInt32(result + 4 + i * 4, Number(value), true));
      return result;
    }
    if (name === "gpu_render_state_bind") { this.gpu("gpu_set_state", [view().getUint32(Number(a[0]), true)]); return; }
    if (name === "gpu_memory_alloc") {
      const address = this.gpu("gpu_malloc", a);
      const result = this.allocStruct(24);
      const v = this.view();
      v.setBigUint64(result, BigInt(address), true);
      v.setBigUint64(result + 8, BigInt(a[0]), true);
      v.setUint32(result + 16, Number(a[1]), true);
      return result;
    }
    if (name === "gpu_memory_valid") return view().getBigUint64(Number(a[0]), true) !== 0n ? 1 : 0;
    if (name === "gpu_memory_at") {
      const p = Number(a[0]), offset = BigInt(a[1]), size = view().getBigUint64(p + 8, true);
      return offset < size ? view().getBigUint64(p, true) + offset : 0n;
    }
    if (name === "gpu_memory_write" || name === "gpu_memory_read") {
      const p = Number(a[0]), offset = BigInt(a[1]), size = BigInt(a[3]), extent = view().getBigUint64(p + 8, true);
      if (offset + size > extent) return name === "gpu_memory_read" ? 0 : undefined;
      return this.gpu(name === "gpu_memory_read" ? "gpu_read" : "gpu_write", [view().getBigUint64(p, true) + offset, a[2], a[3]]);
    }
    if (name === "gpu_memory_free") { this.gpu("gpu_free", [view().getBigUint64(Number(a[0]), true)]); return; }
    if (name === "gpu_shader_graphics" || name === "gpu_shader_compute") {
      const compute = name === "gpu_shader_compute", first = this.shaders.get(Number(a[0])), second = compute ? null : this.shaders.get(Number(a[1]));
      if (!first || (!compute && !second)) return 0;
      const id = compute
        ? this.createComputeShader(first.wgsl, first.name)
        : this.createGraphicsShader(first.wgsl, second.wgsl, first.name, second.name);
      const result = this.allocStruct(64);
      const targetPtr = this.writeString("wgsl", true);
      const firstNamePtr = this.writeString(first.name, true);
      const secondNamePtr = this.writeString(second?.name || "", true);
      const v = this.view();
      v.setUint32(result, Number(id), true);
      v.setUint32(result + 4, compute ? 1 : 0, true);
      v.setUint32(result + 16, targetPtr, true);
      v.setUint32(result + 32, firstNamePtr, true);
      v.setUint32(result + 48, secondNamePtr, true);
      return result;
    }
    if (name === "gpu_shader_valid") return view().getUint32(Number(a[0]), true) !== 0 ? 1 : 0;
    if (name === "gpu_shader_bind") { this.gpu("gpu_set_shader", [view().getUint32(Number(a[0]), true)]); return; }
    if (name === "gpu_shader_release") { this.gpu("gpu_shader_destroy", [view().getUint32(Number(a[0]), true)]); return; }
    if (name === "gpu_pass_begin_target") {
      const color = Number(a[1]), depth = Number(a[2]);
      this.gpu("gpu_pass_begin", [a[0], view().getUint32(color, true), 0, 0, 0, view().getUint32(depth, true), a[3], ...a.slice(4)]);
      const width = view().getInt32(color + 4, true), height = view().getInt32(color + 8, true);
      if (width > 0 && height > 0) this.gpu("gpu_set_viewport", [0, 0, width, height]);
      return;
    }
    if (name === "gpu_request_default_device") return 0;
    if (name === "gpu_request_device") {
      const owner = Number(a[0] || 0);
      if (owner && !this.views.has(owner)) return 0;
      if (owner) { this.activeView = owner; this.syncView(owner); }
      return this.hasDevice() ? 1 : 0;
    }
    if (name === "gpu_destroy_device") {
      this.resources.clear();
      this.clearBindGroupCaches();
      this.resetPipelineCaches?.();
      this.frameBuffers.length = 0;
      this.frameRootPages.length = 0;
      return;
    }
    // MetalFX is optional; portable callers keep their normal rendering path.
    if (name === "gpu_fx_supported" || name === "gpu_fx_create" || name === "gpu_fx_encode") return 0;
    if (name === "gpu_fx_destroy") return;
    if (name === "gpu_shader_target") return this.writeString("wgsl");
    if (name === "gpu_caps") return this.device ? 2 | 4 | (this.nativeF16 ? 32 : 0) : 0;
    if (name === "gpu_storage_slot_count") return this.storageSlotCount();
    if (name === "gpu_texture_load_cooked") return 0; // Browser bundles retain source images.
    if (name === "gpu_texture_format_supported") {
      if (!this.device) return 0;
      const fmt = this.formatFor(a[0]);
      if (fmt.startsWith("bc")) return this.device.features?.has("texture-compression-bc") ? 1 : 0;
      if (fmt.startsWith("astc")) return this.device.features?.has("texture-compression-astc") ? 1 : 0;
      if (fmt.startsWith("etc2") || fmt.startsWith("eac")) return this.device.features?.has("texture-compression-etc2") ? 1 : 0;
      return 1;
    }
    if (name === "gpu_texture_generate_mipmaps") {
      const record = this.texture(a[0]);
      if (!this.device || !record || record.mipCount <= 1 || record.compressed || record.format.startsWith("depth")) return 0;
      if (!this.mipPipelineCache) this.mipPipelineCache = new Map();
      let pipeline = this.mipPipelineCache.get(record.format);
      if (!pipeline) {
        const vs = this.getOrCreateShaderModule(GPU_BLIT_VS, "vs_blit", "vertex");
        const fs = this.getOrCreateShaderModule(GPU_BLIT_FS, "fs_blit", "fragment");
        const key = `mip|${this.shaderModuleId(vs)}|${this.shaderModuleId(fs)}|${record.format}`;
        pipeline = this.renderPipelineCache.get(key);
        if (!pipeline) {
          pipeline = this.device.createRenderPipeline({
            label: `ns:mip:${record.format}`,
            layout: "auto",
            vertex: { module: vs, entryPoint: "vs_blit" },
            fragment: { module: fs, entryPoint: "fs_blit", targets: [{ format: record.format }] },
            primitive: { topology: "triangle-list" },
          });
          this.renderPipelineCache.set(key, pipeline);
        }
        this.mipPipelineCache.set(record.format, pipeline);
      }
      this.defaultSampler ||= this.device.createSampler({ minFilter: "linear", magFilter: "linear", mipmapFilter: "linear", addressModeU: "clamp-to-edge", addressModeV: "clamp-to-edge" });
      const enc = this.ensureEncoder();
      for (let mip = 1; mip < record.mipCount; mip++) {
        const srcView = record.texture.createView({ baseMipLevel: mip - 1, mipLevelCount: 1 });
        const dstView = record.texture.createView({ baseMipLevel: mip, mipLevelCount: 1 });
        const bg = this.device.createBindGroup({
          layout: pipeline.getBindGroupLayout(0),
          entries: [{ binding: 3, resource: srcView }, { binding: 4, resource: this.defaultSampler }],
        });
        const pass = enc.beginRenderPass({ label: "generate mipmaps", colorAttachments: [{ view: dstView, loadOp: "clear", storeOp: "store", clearValue: { r: 0, g: 0, b: 0, a: 0 } }] });
        pass.setPipeline(pipeline);
        pass.setBindGroup(0, bg);
        pass.draw(3);
        pass.end();
      }
      return 1;
    }
    if (name === "gpu_texture_copy_from_buffer") {
      const record = this.texture(a[0]);
      const mip = Number(a[1]), layer = Number(a[2]);
      const { id, offset } = this.addressParts(a[3]);
      const buffer = this.get(id, "buffer");
      if (!this.device || !record || !buffer || mip < 0 || mip >= record.mipCount) return 0;
      const w = Math.max(1, record.width >> mip), h = Math.max(1, record.height >> mip);
      const d = record.kind === 2 ? Math.max(1, record.depth >> mip) : 1;
      const rowPitch = Number(a[4]) || Math.max(4, w * 4);
      const isAstc6 = record.format.startsWith("astc-6x6");
      const rowsPerImage = isAstc6
        ? Math.ceil(h / 6)
        : record.compressed
          ? Math.ceil(h / 4)
          : h;
      const enc = this.ensureEncoder();
      enc.copyBufferToTexture(
        { buffer, offset: this.frameOffset(id, offset, false), bytesPerRow: rowPitch, rowsPerImage },
        { texture: record.texture, mipLevel: mip, origin: [0, 0, layer] },
        [w, h, d],
      );
      return 1;
    }
    if (name === "gpu_texture_create") {
      const label = this.readString(a[7]);
      if (!this.device || !label) return 0;
      const depth = Math.max(1, Number(a[2]));
      const formatArg = a[3];
      const usageFlags = Number(a[4] || 0);
      const width = Math.max(1, Number(a[0])), height = Math.max(1, Number(a[1]));
      const format = this.formatFor(formatArg);
      const compressed = format.startsWith("bc") || format.startsWith("astc") || format.startsWith("etc2") || format.startsWith("eac");
      if (compressed && !this.gpu("gpu_texture_format_supported", [formatArg])) return 0;
      const isDepth = format.startsWith("depth");
      const transient = !compressed && !!(usageFlags & 4) && !(usageFlags & 3);
      const mipCount = Math.max(1, Number(a[5]));
      const texture = this.device.createTexture({
        label,
        size: [width, height, depth],
        format,
        usage: compressed
          ? GPUTextureUsage.COPY_DST | GPUTextureUsage.TEXTURE_BINDING
          : transient
            ? GPUTextureUsage.RENDER_ATTACHMENT
            : isDepth
              ? GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.RENDER_ATTACHMENT
              : GPUTextureUsage.COPY_DST | GPUTextureUsage.COPY_SRC | GPUTextureUsage.TEXTURE_BINDING |
                (format === "r16float" || (format === "rg11b10ufloat" && !this.rg11Storage) ? 0 : GPUTextureUsage.STORAGE_BINDING) | GPUTextureUsage.RENDER_ATTACHMENT,
        mipLevelCount: mipCount,
      });
      const kind = Number(a[6] || 0);
      return this.put("texture", { texture, width, height, depth, kind, format, mipCount, compressed, sampleCount: 1, transient });
    }
    if (name === "gpu_texture_create_msaa") {
      const label = this.readString(a[4]);
      const width = Number(a[0]), height = Number(a[1]);
      const sampleCount = Number(a[3]);
      if (!this.device || !label || width <= 0 || height <= 0) return 0;
      if (sampleCount !== 1 && sampleCount !== 4) return 0;
      const format = this.formatFor(a[2]);
      const texture = this.device.createTexture({
        label,
        size: [width, height, 1],
        format,
        sampleCount,
        usage: GPUTextureUsage.RENDER_ATTACHMENT,
        mipLevelCount: 1,
      });
      return this.put("texture", { texture, width, height, depth: 1, format, sampleCount, transient: true });
    }
    if (name === "gpu_texture_destroy") {
      this.texture(a[0])?.texture.destroy(); this.drop(a[0]); this.clearBindGroupCaches(); return;
    }
    if (name === "gpu_texture_upload") {
      const record = this.texture(a[0]);
      if (!record || !this.device?.queue.writeTexture) return;
      const mipLevel = Number(a[1]);
      const slice = Number(a[2]);
      const dataArg = a[3];
      const sizeArg = a[4];
      const desc = Number(dataArg) >>> 0;
      if (desc && this.memory && this.pendingBitmapUploads?.size) {
        const ptr = this.view().getUint32(desc, true);
        const hit = ptr ? this.pendingBitmapUploads.get(ptr) : null;
        if (hit?.decoded?.bitmap) {
          this.pendingBitmapUploads.delete(ptr);
          const d = hit.decoded;
          if (!mipLevel && !slice && record.width === d.width && record.height === d.height &&
              this.device.queue.copyExternalImageToTexture) {
            try {
              this.device.queue.copyExternalImageToTexture(
                { source: d.bitmap },
                { texture: record.texture, premultipliedAlpha: false },
                [d.width, d.height],
              );
              this.releaseDecodedBitmap?.(d);
              return;
            } catch (_) { /* fall through to RGBA writeTexture */ }
          }
          const rgba = this.ensureImageRGBA?.(d) || new Uint8Array();
          this.device.queue.writeTexture(
            { texture: record.texture, mipLevel, origin: [0, 0, slice] },
            rgba, { bytesPerRow: Math.max(4, record.width * 4), rowsPerImage: record.height }, [record.width, record.height, 1],
          );
          return;
        }
      }
      const bytes = this.readBytes(dataArg, Number(sizeArg));
      const bytesPerRow = Math.max(4, record.width * 4);
      this.device.queue.writeTexture(
        { texture: record.texture, mipLevel, origin: [0, 0, slice] },
        bytes, { bytesPerRow, rowsPerImage: record.height }, [record.width, record.height, 1],
      );
      return;
    }
    if (name === "gpu_sampler_create") {
      if (!this.device) return 0;
      const filter = (v) => Number(v) ? "linear" : "nearest";
      return this.put("sampler", this.device.createSampler({ minFilter: filter(a[0]), magFilter: filter(a[1]), mipmapFilter: filter(a[2]) }));
    }
    if (name === "gpu_sampler_destroy") { this.drop(a[0]); return; }
    if (name === "gpu_shader_graphics_create") {
      return this.createGraphicsShader(this.readString(a[0]), this.readString(a[1]), this.readString(a[2]), this.readString(a[3]));
    }
    if (name === "gpu_shader_compute_create") {
      return this.createComputeShader(this.readString(a[0]), this.readString(a[1]));
    }
    if (name === "gpu_shader_destroy") { this.drop(a[0]); this.clearBindGroupCaches(); return; }
    if (name === "gpu_pipeline_set_concurrency") {
      this.pipelineConcurrency = Math.max(1, Math.min(32, Math.trunc(Number(a[0]) || 1)));
      this.pumpPipelineQueue?.();
      return;
    }
    if (name === "gpu_pipeline_prewarm_compute") {
      const shader = this.get(a[0], "shader");
      if (!shader?.compute || !this.device) return 0;
      const spec = this.computePipelineSpec(shader);
      return this.enqueuePipelineTask(spec, Number(a[1]), shader, "");
    }
    if (name === "gpu_pipeline_prewarm_graphics") {
      const shader = this.get(a[0], "shader");
      const state = this.get(a[1], "state");
      if (!shader?.vertex || !state || !this.device) return 0;
      const colorFormats = [];
      for (let i = 0; i < 4; i++) {
        const fmtVal = Number(a[2 + i]);
        if (fmtVal > 0 && fmtVal !== 1) colorFormats.push(this.formatFor(fmtVal));
      }
      const depthVal = Number(a[6]);
      const depthFormat = depthVal > 0 && depthVal !== 1 ? this.formatFor(depthVal, true) : null;
      const sampleCount = Math.max(1, Number(a[7]) || 1);
      const spec = this.renderPipelineSpec(shader, state, colorFormats, depthFormat, null, false, sampleCount);
      const fastKey = `${Number(a[1])}|${colorFormats.join(",")}|${depthFormat || ""}||0|${sampleCount}`;
      return this.enqueuePipelineTask(spec, Number(a[8]), shader, fastKey);
    }
    if (name === "gpu_pipeline_prewarm_pass") {
      const shader = this.get(a[0], "shader");
      const state = this.get(a[1], "state");
      if (!shader?.vertex || !state || !this.device) return 0;
      const colorFormats = [];
      for (let i = 0; i < 4; i++) {
        const tex = this.texture(a[2 + i]);
        if (tex) colorFormats.push(tex.format);
      }
      const depthTex = this.texture(a[6]);
      const depthFormat = depthTex?.format || null;
      let sampleCount = 1;
      for (let i = 0; i < 4; i++) {
        const tex = this.texture(a[2 + i]);
        if (tex?.sampleCount > 1) { sampleCount = tex.sampleCount; break; }
      }
      const spec = this.renderPipelineSpec(shader, state, colorFormats, depthFormat, null, false, sampleCount);
      const fastKey = `${Number(a[1])}|${colorFormats.join(",")}|${depthFormat || ""}||0|${sampleCount}`;
      return this.enqueuePipelineTask(spec, Number(a[7]), shader, fastKey);
    }
    if (name === "gpu_pipeline_prewarm_screen") {
      const shader = this.get(a[0], "shader");
      const state = this.get(a[1], "state");
      if (!shader?.vertex || !state || !this.device) return 0;
      const colorFormat = this.hdrActive ? "rgba16float" : this.format;
      const stencilFormat = typeof GPUTextureUsage !== "undefined" ? SCREEN_DEPTH_STENCIL_FORMAT : null;
      const screenDepthTest = !!Number(a[2]);
      const spec = this.renderPipelineSpec(shader, state, [colorFormat], null, stencilFormat, screenDepthTest, 1);
      const fastKey = `${Number(a[1])}|${colorFormat}||${stencilFormat}|${screenDepthTest ? 1 : 0}|1`;
      return this.enqueuePipelineTask(spec, Number(a[3]), shader, fastKey);
    }
    if (name === "gpu_pipeline_status") {
      const task = this.pipelineTasks[Number(a[0]) - 1];
      return task ? task.state : 0;
    }
    if (name === "gpu_pipeline_is_ready") {
      const task = this.pipelineTasks[Number(a[0]) - 1];
      return task?.state === 3 ? 1 : 0;
    }
    if (name === "gpu_pipeline_ready") return this.pipelineAllReady(Number(a[0])) ? 1 : 0;
    if (name === "gpu_pipeline_total") return this.pipelineTasks.length;
    if (name === "gpu_pipeline_completed") return this.pipelineCompletedCount();
    if (name === "gpu_pipeline_pending") return this.pipelinePendingCount();
    if (name === "gpu_pipeline_failed") return this.pipelineFailedCount();
    if (name === "gpu_pipeline_progress") return this.pipelineProgressValue();
    if (name === "gpu_pipeline_error") {
      const task = this.pipelineTasks[Number(a[0]) - 1];
      if (!task) return this.writeString("invalid pipeline handle");
      return this.writeString(task.error || "");
    }
    if (name === "gpu_pipeline_profile_enable") { this.profileEnabled = !!Number(a[0]); return; }
    if (name === "gpu_pipeline_profile_reset") { this.resetPipelineProfile(); return; }
    if (name === "gpu_pipeline_profile_count") return this.profileEntries.length;
    if (name === "gpu_pipeline_profile_name") {
      const rec = this.profileEntries[Number(a[0])];
      return this.writeString(rec?.label || "");
    }
    if (name === "gpu_pipeline_profile_compile_ms") return this.profileEntries[Number(a[0])]?.compileMs || 0;
    if (name === "gpu_pipeline_profile_wait_ms") return this.profileEntries[Number(a[0])]?.waitMs || 0;
    if (name === "gpu_pipeline_profile_metric") {
      const p = this.getPipelineProfile();
      switch (Number(a[0])) {
        case 0: return p.shaderModuleHits;
        case 1: return p.shaderModuleMisses;
        case 2: return p.pipelineHits;
        case 3: return p.pipelineMisses;
        case 4: return p.promiseReuses;
        case 5: return p.syncFallbacks;
        case 6: return p.totalCompileMs;
        case 7: return p.wallCompileMs;
        case 8: return p.firstUseWaitMs;
        case 9: return p.firstFrameReadyMs;
        case 10: return p.firstFrameQueueMs;
        case 11: return p.cacheHitRate;
        default: return 0;
      }
    }
    if (name === "gpu_pipeline_profile_report") {
      return this.writeString(JSON.stringify(this.getPipelineProfile()));
    }
    if (name === "gpu_state_create") {
      const desc = { primitive: Number(a[0]), cull: Number(a[1]), winding: Number(a[2]), depthCompare: Number(a[3]), depthWrite: !!a[4], blend: Number(a[5]), colorMask: Number(a[6]), stencilCompare: 0, stencilPassOp: 0 };
      return this.internState(desc);
    }
    if (name === "gpu_state_stencil") {
      const base = this.get(a[0], "state");
      return base ? this.internState({ ...base, stencilCompare: Number(a[1]), stencilPassOp: Number(a[2]) }) : 0;
    }
    if (name === "gpu_set_stencil_ref") {
      this.stencilRef = Number(a[0]) & 0xff;
      if (this.pass && this.activeStencilFormat) this.pass.setStencilReference(this.stencilRef);
      return;
    }
    if (name === "gpu_set_shader") { this.currentShader = Number(a[0]); return; }
    if (name === "gpu_set_state") { this.currentState = Number(a[0]); return; }
    if (name === "gpu_screen_pass_begin" || name === "gpu_screen_pass_begin_depth") {
      const xr = this.xrCurrentTarget;
      if (!this.device || (!this.context && !xr)) return;
      this.ensureEncoder();
      const depth = name === "gpu_screen_pass_begin_depth";
      let colorView, colorFormat, depthW, depthH, clearColor;
      if (xr) {
        colorView = xr.colorView;
        colorFormat = xr.colorFormat;
        depthW = xr.texWidth;
        depthH = xr.texHeight;
        clearColor = xr.clearColor;
      } else {
        const target = this.context.getCurrentTexture();
        colorView = target.createView();
        colorFormat = target.format || this.format;
        depthW = target.width;
        depthH = target.height;
        clearColor = true;
      }
      const screenDepth = this.screenDepthStencilView(depthW, depthH);
      const first = !this.screenPassCount;
      // The frame's first depth screen pass clears depth; a pass before it
      // clears it too (WebGPU has no don't-care load), every later one keeps it.
      const clearDepth = first || (depth && !this.screenDepthCleared);
      if (first) this.screenDepthCleared = false;
      if (depth && clearDepth) this.screenDepthCleared = true;
      this.pass = this.commandEncoder.beginRenderPass({ label: this.passLabel(a[0], "screen pass"), colorAttachments: [{
        view: colorView,
        clearValue: { r: a[1], g: a[2], b: a[3], a: a[4] }, loadOp: (first && clearColor) ? "clear" : "load", storeOp: "store",
      }], ...(screenDepth ? { depthStencilAttachment: {
        view: screenDepth,
        depthClearValue: depth ? Number(a[5]) : 0, depthLoadOp: clearDepth ? "clear" : "load", depthStoreOp: "store",
        stencilClearValue: 0, stencilLoadOp: first ? "clear" : "load", stencilStoreOp: "store",
      } } : {}) });
      if (xr?.viewport) {
        const vp = xr.viewport;
        this.pass.setViewport?.(vp.x, vp.y, vp.width, vp.height, 0, 1);
        this.pass.setScissorRect?.(vp.x, vp.y, vp.width, vp.height);
        this.xrPassViewport = vp;
      } else {
        this.xrPassViewport = null;
      }
      this.screenPassCount = (this.screenPassCount || 0) + 1;
      this.activeColorFormats = [colorFormat];
      this.activeDepthFormat = null;
      this.activeStencilFormat = screenDepth ? SCREEN_DEPTH_STENCIL_FORMAT : null;
      this.activeSampleCount = 1;
      this.activeScreenDepthTest = depth;
      this.updateActivePassFormatKey?.();
      this.boundPipeline = null;
      this.boundBindGroup = null;
      this.boundIndexBuf = null;
      this.boundStencilRef = -1;
      return;
    }
    if (name === "gpu_pass_begin" || name === "gpu_pass_begin_layer") {
      if (!this.device) return;
      this.ensureEncoder();
      const hasLayer = name === "gpu_pass_begin_layer";
      const layer = hasLayer ? Number(a[6] || 0) : 0;
      const base = hasLayer ? 7 : 6;
      const loadFlags = Number(a[base]);
      const colorAttachments = [];
      const colorFormats = [];
      for (let i = 0; i < 4; i++) {
        const texture = this.texture(a[1 + i]);
        const view = this.textureLayerView(texture, layer);
        if (view) {
          colorAttachments.push({ view, clearValue: { r: a[base + 1], g: a[base + 2], b: a[base + 3], a: a[base + 4] }, loadOp: ((loadFlags >> (i * 2)) & 3) === 1 ? "load" : "clear", storeOp: texture.transient ? "discard" : "store" });
          colorFormats.push(texture.format);
        }
      }
      const depthTexture = this.texture(a[5]);
      const depthView = this.textureLayerView(depthTexture, layer);
      this.activeColorFormats = colorFormats;
      this.activeDepthFormat = depthTexture?.format || null;
      this.activeStencilFormat = null;
      this.activeSampleCount = 1;
      this.updateActivePassFormatKey?.();
      this.pass = this.commandEncoder.beginRenderPass({ label: this.passLabel(a[0], "render pass"), colorAttachments, ...(depthView ? { depthStencilAttachment: { view: depthView, depthClearValue: a[base + 5], depthLoadOp: ((loadFlags >> 8) & 3) === 1 ? "load" : "clear", depthStoreOp: depthTexture.transient ? "discard" : "store" } } : {}) });
      this.boundPipeline = null;
      this.boundBindGroup = null;
      this.boundIndexBuf = null;
      this.boundStencilRef = -1;
      return;
    }
    if (name === "gpu_pass_begin_msaa") {
      if (!this.device) return;
      const msaa = this.texture(a[1]);
      const resolve = this.texture(a[2]);
      if (!msaa || !resolve || !(msaa.sampleCount > 1) || resolve.sampleCount !== 1) return;
      if (msaa.width !== resolve.width || msaa.height !== resolve.height || msaa.format !== resolve.format) return;
      const depthTexture = a[3] ? this.texture(a[3]) : null;
      if (a[3] && (!depthTexture || depthTexture.sampleCount !== msaa.sampleCount || depthTexture.width !== msaa.width || depthTexture.height !== msaa.height)) return;
      this.ensureEncoder();
      const depthView = this.textureDefaultView(depthTexture);
      this.activeColorFormats = [msaa.format];
      this.activeDepthFormat = depthTexture?.format || null;
      this.activeStencilFormat = null;
      this.activeSampleCount = msaa.sampleCount;
      this.updateActivePassFormatKey?.();
      this.pass = this.commandEncoder.beginRenderPass({
        label: this.passLabel(a[0], "msaa render pass"),
        colorAttachments: [{
          view: this.textureDefaultView(msaa),
          resolveTarget: this.textureDefaultView(resolve),
          clearValue: { r: a[5], g: a[6], b: a[7], a: a[8] },
          loadOp: "clear",
          storeOp: "discard",
        }],
        ...(depthView ? { depthStencilAttachment: {
          view: depthView,
          depthClearValue: a[9],
          depthLoadOp: "clear",
          depthStoreOp: "discard",
        } } : {}),
      });
      this.boundPipeline = null;
      this.boundBindGroup = null;
      this.boundIndexBuf = null;
      this.boundStencilRef = -1;
      return;
    }
    if (name === "gpu_set_viewport") {
      const vp = this.xrPassViewport;
      const x = Number(a[0]) + (vp ? vp.x : 0);
      const y = Number(a[1]) + (vp ? vp.y : 0);
      this.pass?.setViewport(x, y, Number(a[2]), Number(a[3]), 0, 1);
      return;
    }
    if (name === "gpu_set_scissor") {
      const vp = this.xrPassViewport;
      if (vp) {
        const x = Math.max(vp.x, vp.x + Number(a[0]));
        const y = Math.max(vp.y, vp.y + Number(a[1]));
        const right = Math.min(vp.x + vp.width, vp.x + Number(a[0]) + Number(a[2]));
        const bottom = Math.min(vp.y + vp.height, vp.y + Number(a[1]) + Number(a[3]));
        this.pass?.setScissorRect(x, y, Math.max(0, right - x), Math.max(0, bottom - y));
      } else {
        this.pass?.setScissorRect(Number(a[0]), Number(a[1]), Number(a[2]), Number(a[3]));
      }
      return;
    }
    if (name === "gpu_pass_end") {
      this.pass?.end();
      this.pass = null;
      this.xrPassViewport = null;
      this.activePassFormatKey = "";
      this.boundPipeline = null;
      this.boundBindGroup = null;
      this.boundIndexBuf = null;
      return;
    }
    if (name === "gpu_wait_idle") return;
    if (name === "gpu_set_hud") return;
    if (name === "gpu_commit") {
      if (this.pass) this.gpu("gpu_pass_end", []);
      this.flushActiveFrameRing();
      const submittedCmds = !!(this.commandEncoder && this.device);
      if (submittedCmds) {
        const stats = this.profileStats;
        const trackFirst = stats && !stats.firstFrameSubmitted;
        const submitAt = trackFirst ? this.pipelineNow() : 0;
        this.device.queue.submit([this.commandEncoder.finish()]);
        if (trackFirst) {
          stats.firstFrameSubmitted = true;
          stats.firstFrameCommitMs = submitAt - stats.bootStartMs;
          if (typeof this.device.queue.onSubmittedWorkDone === "function") {
            this.device.queue.onSubmittedWorkDone().then(() => {
              const doneAt = this.pipelineNow();
              stats.firstFrameQueueMs = Math.max(0, doneAt - submitAt);
              stats.firstFrameReadyMs = Math.max(0, doneAt - stats.bootStartMs);
            }, () => {});
          } else {
            stats.firstFrameQueueMs = 0;
            stats.firstFrameReadyMs = stats.firstFrameCommitMs;
          }
        }
      }
      this.commandEncoder = null;
      this.screenPassCount = 0;
      for (const framed of this.framedBuffers.values()) framed.wroteThisFrame = false;
      this.frameIndex++;
      const nextRing = this.frameIndex % 3;
      const nextFrame = this.frameBuffers[nextRing];
      if (nextFrame) nextFrame.offset = 0;
      for (const page of this.frameRootPages[nextRing] || []) page.offset = 0;
      return;
    }
    if (name === "gpu_draw_vertices") {
      const pipeline = this.graphicsPipeline(), shader = this.get(this.currentShader, "shader");
      if (pipeline && this.pass) {
        this.setGraphicsPipeline(pipeline);
        this.bindShaderResources(this.pass, pipeline, shader);
      }
      this.pass?.draw(Number(a[1]), Number(a[2]) || 1, Number(a[0]), 0); return;
    }
    if (name === "gpu_draw_indexed" || name === "gpu_draw_indexed_indirect") {
      const { id, offset } = this.addressParts(a[0]);
      const indexType = Number(a[1]);
      if ((indexType !== 1 && indexType !== 2) || offset % (indexType * 2)) return;
      const buffer = this.get(id, "buffer");
      const pipeline = this.graphicsPipeline(), shader = this.get(this.currentShader, "shader");
      if (pipeline && this.pass) {
        this.setGraphicsPipeline(pipeline);
        this.bindShaderResources(this.pass, pipeline, shader);
      }
      if (buffer && this.pass) {
        const idxFmt = indexType === 2 ? "uint32" : "uint16";
        const idxOff = this.frameOffset(id, offset, false);
        if (this.boundIndexBuf !== buffer || this.boundIndexFmt !== idxFmt || this.boundIndexOff !== idxOff) {
          this.pass.setIndexBuffer(buffer, idxFmt, idxOff);
          this.boundIndexBuf = buffer;
          this.boundIndexFmt = idxFmt;
          this.boundIndexOff = idxOff;
        }
        if (name === "gpu_draw_indexed") {
          this.pass.drawIndexed(Number(a[2]), Number(a[3]) || 1, 0, Number(a[4]), 0);
        } else {
          const args = this.addressParts(a[2]), count = Number(a[3]), stride = Number(a[4]) || 20;
          const commands = this.get(args.id, "buffer");
          if (!commands || count <= 0 || stride < 20 || stride % 4 || args.offset % 4) return;
          const size = this.framedBuffers.get(args.id)?.logical ?? commands.size;
          if (args.offset + (count - 1) * stride + 20 > size) return;
          const base = this.frameOffset(args.id, args.offset, false);
          for (let i = 0; i < count; i++) this.pass.drawIndexedIndirect(commands, base + i * stride);
        }
      }
      return;
    }
    if (name === "gpu_draw_indirect") {
      const { id, offset } = this.addressParts(a[0]);
      const buffer = this.get(id, "buffer"), count = Number(a[1]), stride = Math.max(16, Number(a[2]));
      const pipeline = this.graphicsPipeline(), shader = this.get(this.currentShader, "shader");
      if (pipeline && this.pass) {
        this.setGraphicsPipeline(pipeline);
        this.bindShaderResources(this.pass, pipeline, shader);
      }
      const base = this.frameOffset(id, offset, false);
      if (buffer && this.pass?.drawIndirect) for (let i = 0; i < count; i++) this.pass.drawIndirect(buffer, base + i * stride);
      return;
    }
    if (name === "gpu_dispatch") {
      const shader = this.get(this.currentShader, "shader");
      const extent = a.slice(1, 4).map(Number);
      if (!shader?.compute || !this.device || extent.some(axis => axis <= 0)) return;
      if (!shader.workgroupSize) {
        console.error("Nanoscript WebGPU: gpu_dispatch requires a literal @workgroup_size on the compute entry");
        return;
      }
      const groups = extent.map((axis, i) => Math.ceil(axis / shader.workgroupSize[i]));
      const pipeline = this.computePipeline(shader);
      if (!pipeline) return;
      const encoder = this.ensureEncoder(), pass = encoder.beginComputePass({ label: this.passLabel(a[0], "compute pass") });
      pass.setPipeline(pipeline);
      this.bindShaderResources(pass, pipeline, shader);
      pass.dispatchWorkgroups(...groups); pass.end(); return;
    }
    if (name === "gpu_dispatch_indirect") {
      const shader = this.get(this.currentShader, "shader"), address = this.addressParts(a[1]), buffer = this.get(address.id, "buffer");
      if (!shader?.compute || !buffer || !this.device) return;
      if (!shader.workgroupSize) {
        console.error("Nanoscript WebGPU: gpu_dispatch_indirect requires a literal @workgroup_size on the compute entry");
        return;
      }
      const pipeline = this.computePipeline(shader);
      if (!pipeline) return;
      const encoder = this.ensureEncoder(), pass = encoder.beginComputePass({ label: this.passLabel(a[0], "compute pass") });
      pass.setPipeline(pipeline);
      this.bindShaderResources(pass, pipeline, shader);
      pass.dispatchWorkgroupsIndirect(buffer, this.frameOffset(address.id, address.offset, false));
      pass.end();
      return;
    }
    if (name === "gpu_malloc") {
      const label = this.readString(a[2]);
      if (!label) return 0n;
      const frames = (Number(a[1]) & 2) !== 0;
      const logical = Number(a[0]);
      const stride = frames ? align(Math.max(4, logical), 256) : logical;
      const id = this.createBuffer(frames ? stride * 3 : logical, label);
      if (frames) this.framedBuffers.set(id, { logical, stride, lastSection: 0, wroteThisFrame: false });
      return BigInt(id) << 32n;
    }
    if (name === "gpu_frame_alloc") {
      return this.allocFrameRing(Number(a[0]), Number(a[1]) || 256);
    }
    if (name === "gpu_frame_write") {
      const address = this.allocFrameRing(a[1], 0);
      if (address) this.gpu("gpu_write", [address, a[0], a[1]]);
      return address || 0n;
    }
    if (name === "gpu_free") {
      const { id } = this.addressParts(a[0]);
      this.get(id, "buffer")?.destroy();
      this.framedBuffers.delete(id);
      this.drop(id);
      this.clearBindGroupCaches();
      return;
    }
    if (name === "gpu_write") {
      const { id, offset } = this.addressParts(a[0]);
      const byteLen = Number(a[2]);
      const activeRing = this.frameBuffers[this.frameIndex % 3];
      if (activeRing && id === activeRing.id && offset + byteLen <= FRAME_RING_BYTES) {
        activeRing.shadow.set(this.readBytes(a[1], byteLen), offset);
        activeRing.dirtyEnd = Math.max(activeRing.dirtyEnd, offset + byteLen);
        return;
      }
      const buffer = this.get(id, "buffer");
      if (buffer && this.device) this.device.queue.writeBuffer(buffer, this.frameOffset(id, offset, true), this.readBytes(a[1], byteLen)); return;
    }
    if (name === "gpu_set_root") {
      this.currentRoot = BigInt(a[0]);
      this.currentRootSize = 0;
      this.currentRootWords.fill(0);
      return;
    }
    if (name === "gpu_set_storage") {
      this.currentStorages ||= [];
      this.currentStorages[0] = BigInt(a[0]);
      return;
    }
    // WGSL has no ns_texture_table form yet; the browser's ui is Canvas 2D
    // and never asks for one, so the binding is accepted and ignored.
    if (name === "gpu_set_texture_table") return;
    if (name === "gpu_set_storage_at") {
      const index = Number(a[0]);
      if (index < 0 || index >= this.storageSlotCount()) return;
      this.currentStorages ||= [];
      this.currentStorages[index] = BigInt(a[1]);
      return;
    }
    if (name === "gpu_set_root_data") {
      if (!this.device) return;
      const byteLen = Number(a[1]);
      // The whole declared block is reserved even when the pass uploads less of
      // it, because the bind group covers the block the shader declares and a
      // range running past the ring would be refused.
      const address = this.writeFrameRoot(a[0], byteLen);
      const v = this.view();
      const desc = Number(a[0]) >>> 0;
      const dataPtr = desc ? v.getUint32(desc, true) : 0;
      const words = dataPtr ? Math.min(4, Math.floor(byteLen / 4)) : 0;
      for (let i = 0; i < words; i++) this.currentRootWords[i] = v.getFloat32(dataPtr + i * 4, true);
      for (let i = words; i < 4; i++) this.currentRootWords[i] = 0;
      this.currentRoot = address;
      this.currentRootSize = byteLen;
      return;
    }
    if (name === "gpu_stage_read" || name === "gpu_read") return 0;
    if (name === "gpu_draw_indirect" || name === "gpu_dispatch_indirect" ||
        name === "gpu_signal_after" || name === "gpu_wait_before" || name === "gpu_set_root" ||
        name === "gpu_set_root_data" || name === "gpu_set_viewport" || name === "gpu_set_scissor") return;
    if (name === "gpu_pixel_format_size") return pixelFormatSize(Number(a[0]));
    if (name === "gpu_pixel_format_row_pitch") return align(pixelFormatRowBytes(Number(a[0]), Number(a[1])), Math.max(1, Number(a[2])));
    if (name === "gpu_pixel_format_surface_pitch") {
      const format = Number(a[0]);
      return align(pixelFormatRowBytes(format, Number(a[1])), Math.max(1, Number(a[3]))) * pixelFormatRowCount(format, Number(a[2]));
    }
    if (name.startsWith("gpu_destroy_")) { this.drop(a[0]); return; }
    // Capability-dependent resource combinations are safe no-ops
    // when there is no device. A device-backed implementation must explicitly
    // add them above so accidental rendering omissions remain visible.
    if (!this.device) return name.includes("create") ? 0 : undefined;
    throw new Error(`WebGPU middleware does not implement ${name}`);
  },
});
