// WebXR immersive session, stereo eye presentation, spatial pointer, and hand
// tracking for Nanoscript browser builds. Included automatically when a .wasm
// module imports view_immersive_* or view_hand*.

const XR_HAND_JOINTS = [
  "wrist",
  "thumb-metacarpal",
  "thumb-phalanx-proximal",
  "thumb-phalanx-distal",
  "thumb-tip",
  "index-finger-metacarpal",
  "index-finger-phalanx-proximal",
  "index-finger-phalanx-intermediate",
  "index-finger-phalanx-distal",
  "index-finger-tip",
  "middle-finger-metacarpal",
  "middle-finger-phalanx-proximal",
  "middle-finger-phalanx-intermediate",
  "middle-finger-phalanx-distal",
  "middle-finger-tip",
  "ring-finger-metacarpal",
  "ring-finger-phalanx-proximal",
  "ring-finger-phalanx-intermediate",
  "ring-finger-phalanx-distal",
  "ring-finger-tip",
  "pinky-finger-metacarpal",
  "pinky-finger-phalanx-proximal",
  "pinky-finger-phalanx-intermediate",
  "pinky-finger-phalanx-distal",
  "pinky-finger-tip",
];

const XR_HAND_SAMPLE_MAX_AGE_SECONDS = 0.20;

// Convert a column-major WebXR projection matrix (right-handed, looking down -Z)
// into Nanoscript's reverse-Z [1, 0] convention (near = 1, far = 0).
function xrNormalizeProjection(src, isZeroToOne, dst, offset) {
  for (let i = 0; i < 16; i++) dst[offset + i] = Number(src[i]) || 0;
  const m10 = dst[offset + 10];
  const m14 = dst[offset + 14];
  // Already reverse-Z: m14 > 0 and m10 >= 0.
  if (m14 > 0 && m10 >= -1e-6) return;
  if (isZeroToOne) {
    dst[offset + 10] = -(1 + m10);
    dst[offset + 14] = -m14;
  } else {
    dst[offset + 10] = -0.5 * (m10 + 1);
    dst[offset + 14] = -0.5 * m14;
  }
}

function xrCreateHandState() {
  return {
    tracked: false,
    timestamp: -Infinity,
    jointTracked: new Uint8Array(27),
    positions: new Float64Array(27 * 3),
  };
}

function xrResetHandState(state) {
  state.tracked = false;
  state.timestamp = -Infinity;
  state.jointTracked.fill(0);
  state.positions.fill(0);
}

function xrCopyHandState(dst, src) {
  dst.tracked = src.tracked;
  dst.timestamp = src.timestamp;
  dst.jointTracked.set(src.jointTracked);
  dst.positions.set(src.positions);
}

Object.assign(NSBrowserRuntime.prototype, {
  ensureXRState() {
    if (this._xrInit) return;
    this._xrInit = true;
    this.xrSupported = false;
    this.xrProbed = false;
    this.xrProbePromise = null;
    this.xrDeviceChangeInstalled = false;
    this.xrStatus = 0; // 0 closed, 1 opening, 2 active, 3 closing, -1 failed
    this.xrSession = null;
    this.xrBinding = null;
    this.xrLayer = null;
    this.xrRefSpace = null;
    this.xrMode = ""; // "webgpu" | "webgl"
    this.xrColorFormat = "";
    this.xrEye = -1;
    this.xrPose = new Float64Array(48);
    this.xrCurrentTarget = null;
    this.xrPassViewport = null;
    this.xrFrame = null;
    this.xrFrameCallback = null;
    this.xrPrimaryInput = null;
    this.xrSelecting = false;
    this.xrPointerX = 0.5;
    this.xrPointerY = 0.5;
    this.xrHandsEnabled = false;
    this.xrHandsStatus = 0; // 0 stopped, 1 starting, 2 running, -1 failed, -2 unsupported
    this.xrHandsGeneration = 0;
    this.xrHandsSampledFrame = null;
    this.xrHandsUnsupportedSession = null;
    this.xrHandsLive = [xrCreateHandState(), xrCreateHandState()];
    this.xrHands = [xrCreateHandState(), xrCreateHandState()];
    this.xrGL = null;
  },

  isImmersiveActive() {
    return this.xrStatus === 2;
  },

  hasXRBindingSupport() {
    return typeof globalThis.XRGPUBinding === "function" || typeof globalThis.XRWebGLLayer === "function";
  },

  probeXRSupport() {
    this.ensureXRState();
    const xr = globalThis.navigator?.xr;
    if (!xr || typeof xr.isSessionSupported !== "function" || !this.hasXRBindingSupport()) {
      this.xrSupported = false;
      this.xrProbed = true;
      return Promise.resolve(false);
    }
    if (!this.xrDeviceChangeInstalled && typeof xr.addEventListener === "function") {
      this.xrDeviceChangeInstalled = true;
      xr.addEventListener("devicechange", () => {
        this.xrProbePromise = null;
        this.probeXRSupport();
      });
    }
    if (this.xrProbePromise) return this.xrProbePromise;
    this.xrProbePromise = Promise.resolve()
      .then(() => xr.isSessionSupported("immersive-vr"))
      .then(supported => {
        this.xrSupported = Boolean(supported);
        this.xrProbed = true;
        return this.xrSupported;
      })
      .catch(() => {
        this.xrSupported = false;
        this.xrProbed = true;
        return false;
      });
    return this.xrProbePromise;
  },

  setXRStatus(status) {
    this.ensureXRState();
    this.xrStatus = status;
    if (status === 1 && this.xrHandsEnabled && this.xrHandsStatus >= 0) {
      this.xrHandsStatus = 1;
    } else if (status === 2) {
      if (this.hasXRHandTrackingFeature(this.xrSession) === false) {
        this.xrHandsEnabled = false;
        this.xrHandsStatus = -2;
        this.xrHandsGeneration += 1;
        this.resetXRHands();
      } else if (this.xrHandsEnabled) {
        this.xrHandsStatus = 2;
      }
    } else if (status <= 0) {
      this.xrEye = -1;
      this.xrCurrentTarget = null;
      this.xrPassViewport = null;
      this.xrFrame = null;
      this.xrHandsSampledFrame = null;
      this.xrSelecting = false;
      this.xrPrimaryInput = null;
      if (status < 0 && (this.xrHandsEnabled || this.xrHandsStatus === 1)) {
        this.xrHandsStatus = -1;
      } else {
        this.xrHandsStatus = 0;
      }
      this.xrHandsEnabled = false;
      this.xrHandsGeneration += 1;
      this.xrHandsUnsupportedSession = null;
      this.resetXRHands();
      if (this.activeView) {
        this.resizeCanvas?.();
        this.syncView?.(this.activeView);
        this.viewImport?.("view_input_reset", [this.activeView]);
      }
    }
    this.onImmersiveStateChange?.(status);
  },

  xrNowSeconds() {
    const nowMs = typeof globalThis.performance?.now === "function"
      ? globalThis.performance.now()
      : Date.now();
    return nowMs * 0.001;
  },

  hasXRHandTrackingFeature(session) {
    const features = session?.enabledFeatures;
    if (features == null) return null;
    if (typeof features.has === "function") return features.has("hand-tracking");
    if (typeof features[Symbol.iterator] === "function") {
      for (const feature of features) {
        if (feature === "hand-tracking") return true;
      }
      return false;
    }
    return null;
  },

  resetXRHandsSnapshot() {
    if (!this.xrHands) return;
    for (let h = 0; h < 2; h++) xrResetHandState(this.xrHands[h]);
  },

  resetXRHands() {
    this.xrHandsSampledFrame = null;
    if (this.xrHandsLive) {
      for (let h = 0; h < 2; h++) xrResetHandState(this.xrHandsLive[h]);
    }
    this.resetXRHandsSnapshot();
  },

  cleanupXRSession(finalStatus = 0) {
    this.xrSession = null;
    this.xrBinding = null;
    this.xrLayer = null;
    this.xrRefSpace = null;
    this.xrMode = "";
    this.xrColorFormat = "";
    this.setXRStatus(finalStatus);
  },

  ensureXRWebGLBlit() {
    if (this.xrGL) return this.xrGL;
    if (typeof globalThis.document?.createElement !== "function") return null;
    const glCanvas = globalThis.document.createElement("canvas");
    const gl = glCanvas.getContext("webgl2", { xrCompatible: true, alpha: true, antialias: false, depth: false });
    if (!gl) return null;
    const gpuCanvas = globalThis.document.createElement("canvas");
    const gpuContext = gpuCanvas.getContext("webgpu");
    if (!gpuContext) return null;

    const compile = (type, src) => {
      const sh = gl.createShader(type);
      gl.shaderSource(sh, src);
      gl.compileShader(sh);
      if (!gl.getShaderParameter(sh, gl.COMPILE_STATUS)) {
        const log = gl.getShaderInfoLog(sh);
        gl.deleteShader(sh);
        throw new Error(`WebXR blit shader failed to compile: ${log}`);
      }
      return sh;
    };
    const vs = compile(gl.VERTEX_SHADER, XR_BLIT_VS);
    const fs = compile(gl.FRAGMENT_SHADER, XR_BLIT_FS);
    const program = gl.createProgram();
    gl.attachShader(program, vs);
    gl.attachShader(program, fs);
    gl.linkProgram(program);
    gl.deleteShader(vs);
    gl.deleteShader(fs);
    if (!gl.getProgramParameter(program, gl.LINK_STATUS)) {
      const log = gl.getProgramInfoLog(program);
      gl.deleteProgram(program);
      throw new Error(`WebXR blit program failed to link: ${log}`);
    }
    const texture = gl.createTexture();
    gl.bindTexture(gl.TEXTURE_2D, texture);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
    const vao = gl.createVertexArray();
    this.xrGL = { glCanvas, gl, gpuCanvas, gpuContext, program, texture, vao, width: 0, height: 0, configured: false };
    return this.xrGL;
  },

  blitXRWebGL(viewport) {
    const b = this.xrGL;
    if (!b || !this.xrLayer) return;
    const gl = b.gl;
    gl.bindFramebuffer(gl.FRAMEBUFFER, this.xrLayer.framebuffer);
    gl.viewport(viewport.x, viewport.y, viewport.width, viewport.height);
    gl.disable(gl.DEPTH_TEST);
    gl.disable(gl.BLEND);
    gl.useProgram(b.program);
    gl.activeTexture(gl.TEXTURE0);
    gl.bindTexture(gl.TEXTURE_2D, b.texture);
    gl.pixelStorei(gl.UNPACK_FLIP_Y_WEBGL, false);
    gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, b.gpuCanvas);
    gl.bindVertexArray(b.vao);
    gl.drawArrays(gl.TRIANGLES, 0, 3);
    gl.bindVertexArray(null);
  },

  // Must be callable synchronously inside a DOM user gesture (pointerup/click)
  // as well as from view_immersive_request in Wasm.
  requestImmersive(enabled) {
    this.ensureXRState();
    const want = Boolean(enabled);
    if (!want) {
      if (this.xrSession) {
        this.setXRStatus(3);
        const ending = this.xrSession;
        Promise.resolve().then(() => ending.end()).catch(() => {
          if (this.xrSession === ending) this.cleanupXRSession(0);
        });
      } else if (this.xrStatus !== 0) {
        this.setXRStatus(0);
      }
      return true;
    }

    const xr = globalThis.navigator?.xr;
    if (!xr || typeof xr.requestSession !== "function" || !this.device || !this.hasXRBindingSupport()) {
      return false;
    }
    if (this.xrStatus === 1 || this.xrStatus === 2) return true;

    this.setXRStatus(1);
    const preferWebGPU = typeof globalThis.XRGPUBinding === "function";
    const optionalFeatures = ["local-floor", "local", "hand-tracking"];

    // Invoke requestSession synchronously on this call stack so browser
    // transient user activation is preserved (critical on Safari visionOS).
    let sessionPromise;
    let requestedWebGPUFeature = false;
    if (preferWebGPU) {
      requestedWebGPUFeature = true;
      sessionPromise = xr.requestSession("immersive-vr", {
        requiredFeatures: ["webgpu"],
        optionalFeatures,
      }).catch(error => {
        if (error?.name === "NotSupportedError") {
          requestedWebGPUFeature = false;
          return xr.requestSession("immersive-vr", { optionalFeatures });
        }
        throw error;
      });
    } else {
      sessionPromise = xr.requestSession("immersive-vr", { optionalFeatures });
    }

    sessionPromise.then(async session => {
      if (this.xrStatus !== 1) {
        try { await session.end(); } catch (_) {}
        return;
      }
      this.xrSession = session;
      session.addEventListener("end", () => {
        if (this.xrSession === session) this.cleanupXRSession(0);
      });
      this.installXRInputListeners(session);

      let configured = false;
      if (preferWebGPU) {
        try {
          const binding = new globalThis.XRGPUBinding(session, this.device);
          const colorFormat = binding.getPreferredColorFormat?.() || this.format || "rgba8unorm";
          const layer = binding.createProjectionLayer({ colorFormat });
          session.updateRenderState({ layers: [layer] });
          this.xrBinding = binding;
          this.xrLayer = layer;
          this.xrColorFormat = colorFormat;
          this.xrMode = "webgpu";
          this.xrZeroToOne = requestedWebGPUFeature;
          configured = true;
        } catch (error) {
          console.warn("Nanoscript WebXR: XRGPUBinding setup failed, trying fallback", error);
        }
      }

      if (!configured && typeof globalThis.XRWebGLLayer === "function") {
        const blit = this.ensureXRWebGLBlit();
        if (blit) {
          await blit.gl.makeXRCompatible?.();
          const layer = new globalThis.XRWebGLLayer(session, blit.gl);
          session.updateRenderState({ baseLayer: layer });
          this.xrLayer = layer;
          this.xrColorFormat = this.format || "rgba8unorm";
          this.xrMode = "webgl";
          this.xrZeroToOne = false;
          configured = true;
        }
      }

      if (!configured) {
        try { await session.end(); } catch (_) {}
        if (this.xrSession === session) this.cleanupXRSession(-1);
        return;
      }

      let refSpace = null;
      for (const spaceType of ["local-floor", "local", "viewer"]) {
        try {
          refSpace = await session.requestReferenceSpace(spaceType);
          if (refSpace) break;
        } catch (_) {}
      }
      if (!refSpace || this.xrSession !== session) {
        try { await session.end(); } catch (_) {}
        if (this.xrSession === session) this.cleanupXRSession(-1);
        return;
      }

      this.xrRefSpace = refSpace;
      this.xrSupported = true;
      this.setXRStatus(2);
      const tick = (time, frame) => this.onXRFrame(session, time, frame, tick);
      session.requestAnimationFrame(tick);
    }).catch(error => {
      console.warn("Nanoscript WebXR: session request failed", error);
      if (this.xrStatus === 1) this.cleanupXRSession(-1);
    });
    return true;
  },

  installXRInputListeners(session) {
    const pushPhase = (phase, inputSource) => {
      if (inputSource) this.xrPrimaryInput = inputSource;
      this.xrSelecting = phase !== 2;
      if (!this.activeView || !this.memory) return;
      const view = this.view(), p = this.activeView;
      const w = view.getInt32(p + VIEW.width, true) || 1;
      const h = view.getInt32(p + VIEW.height, true) || 1;
      view.setFloat64(p + VIEW.mouseX, this.xrPointerX * w, true);
      view.setFloat64(p + VIEW.mouseY, this.xrPointerY * h, true);
      if (phase === 0) view.setInt32(p + VIEW.mousePressed, 1, true);
      if (phase === 2) view.setInt32(p + VIEW.mouseReleased, 1, true);
      view.setInt32(p + VIEW.mouseDown, phase !== 2 ? 1 : 0, true);
    };
    session.addEventListener("selectstart", event => pushPhase(0, event.inputSource));
    session.addEventListener("selectend", event => pushPhase(2, event.inputSource));
    session.addEventListener("squeezestart", event => {
      if (!this.activeView || !this.memory) return;
      const view = this.view(), p = this.activeView;
      view.setInt32(p + VIEW.rightPressed, 1, true);
      view.setInt32(p + VIEW.rightDown, 1, true);
      if (event.inputSource) this.xrPrimaryInput = event.inputSource;
    });
    session.addEventListener("squeezeend", () => {
      if (!this.activeView || !this.memory) return;
      const view = this.view(), p = this.activeView;
      view.setInt32(p + VIEW.rightReleased, 1, true);
      view.setInt32(p + VIEW.rightDown, 0, true);
    });
  },

  updateXRPointer(session, frame, eyeMatrix, projMatrix, width, height) {
    if (!this.activeView || !this.memory || !this.xrRefSpace) return;
    const sources = session.inputSources ? Array.from(session.inputSources) : [];
    let source = this.xrPrimaryInput && sources.includes(this.xrPrimaryInput) ? this.xrPrimaryInput : null;
    if (!source) {
      source = sources.find(s => s.targetRayMode === "tracked-pointer" && s.handedness === "right")
        || sources.find(s => s.targetRayMode === "tracked-pointer")
        || sources.find(s => s.targetRayMode === "gaze")
        || sources[0]
        || null;
    }
    if (source?.targetRaySpace) {
      const rayPose = frame.getPose(source.targetRaySpace, this.xrRefSpace);
      if (rayPose?.transform?.matrix) {
        const rm = rayPose.transform.matrix;
        // Ray direction is -Z of targetRaySpace in reference space.
        const dx = -rm[8], dy = -rm[9], dz = -rm[10];
        // Transform direction into eye 0 local space (transpose of eye 3x3 rotation).
        const lx = eyeMatrix[0] * dx + eyeMatrix[1] * dy + eyeMatrix[2] * dz;
        const ly = eyeMatrix[4] * dx + eyeMatrix[5] * dy + eyeMatrix[6] * dz;
        const lz = eyeMatrix[8] * dx + eyeMatrix[9] * dy + eyeMatrix[10] * dz;
        if (lz < -0.001) {
          const clipX = projMatrix[0] * lx + projMatrix[8] * lz;
          const clipY = projMatrix[5] * ly + projMatrix[9] * lz;
          const clipW = -lz;
          const u = (clipX / clipW + 1) * 0.5;
          const v = (1 - clipY / clipW) * 0.5;
          if (Number.isFinite(u) && Number.isFinite(v)) {
            this.xrPointerX = Math.max(0, Math.min(1, u));
            this.xrPointerY = Math.max(0, Math.min(1, v));
          }
        }
      }
    }
    const view = this.view(), p = this.activeView;
    view.setFloat64(p + VIEW.mouseX, this.xrPointerX * width, true);
    view.setFloat64(p + VIEW.mouseY, this.xrPointerY * height, true);
    view.setInt32(p + VIEW.mouseDown, this.xrSelecting ? 1 : 0, true);
  },

  syncXRViewMetrics(width, height) {
    if (!this.activeView || !this.memory) return;
    const view = this.view(), p = this.activeView;
    view.setInt32(p + VIEW.width, width, true);
    view.setInt32(p + VIEW.height, height, true);
    view.setInt32(p + VIEW.framebufferWidth, width, true);
    view.setInt32(p + VIEW.framebufferHeight, height, true);
    view.setFloat64(p + VIEW.displayRatio, 1, true);
    view.setFloat64(p + VIEW.uiScale, 1, true);
    view.setFloat64(p + VIEW.safeAreaTop, 0, true);
    view.setFloat64(p + VIEW.safeAreaRight, 0, true);
    view.setFloat64(p + VIEW.safeAreaBottom, 0, true);
    view.setFloat64(p + VIEW.safeAreaLeft, 0, true);
  },

  onXRFrame(session, time, frame, tick) {
    if (this.xrSession !== session || this.xrStatus !== 2 || this.closed) return;
    session.requestAnimationFrame(tick);
    if (!this.xrRefSpace || !this.device) return;
    const pose = frame.getViewerPose(this.xrRefSpace);
    if (!pose || !pose.views || !pose.views.length) return;

    this.xrFrame = frame;
    this.xrHandsSampledFrame = null;
    const headMatrix = pose.transform.matrix;
    for (let i = 0; i < 16; i++) this.xrPose[32 + i] = Number(headMatrix[i]) || 0;

    if (this.xrHandsEnabled && this.xrHandsStatus === 2) {
      this.sampleXRHands();
    }

    let lastTex = null;
    let lastIndex = -1;
    const frameFn = this.xrFrameCallback || this.instance?.exports?.frame;
    if (typeof frameFn !== "function") {
      this.xrFrame = null;
      this.xrHandsSampledFrame = null;
      return;
    }

    for (let eye = 0; eye < pose.views.length; eye++) {
      const xrView = pose.views[eye];
      const eyeMatrix = xrView.transform.matrix;
      for (let i = 0; i < 16; i++) this.xrPose[i] = Number(eyeMatrix[i]) || 0;
      xrNormalizeProjection(xrView.projectionMatrix, Boolean(this.xrZeroToOne), this.xrPose, 16);

      let vp;
      let glViewport = null;
      if (this.xrMode === "webgpu") {
        const subImage = this.xrBinding.getViewSubImage(this.xrLayer, xrView);
        if (!subImage?.colorTexture) continue;
        vp = subImage.viewport;
        const tex = subImage.colorTexture;
        const imageIndex = Number(subImage.imageIndex || 0);
        const sameTarget = tex === lastTex && imageIndex === lastIndex;
        lastTex = tex;
        lastIndex = imageIndex;
        const isArray = (tex.depthOrArrayLayers || 1) > 1;
        const colorView = isArray
          ? tex.createView({ dimension: "2d", baseArrayLayer: imageIndex, arrayLayerCount: 1 })
          : tex.createView();
        this.xrCurrentTarget = {
          colorTexture: tex,
          colorView,
          colorFormat: tex.format || this.xrColorFormat || this.format,
          viewport: { x: vp.x, y: vp.y, width: vp.width, height: vp.height },
          clearColor: !sameTarget,
          imageIndex,
          texWidth: tex.width,
          texHeight: tex.height,
        };
      } else {
        glViewport = this.xrLayer.getViewport(xrView);
        if (!glViewport || glViewport.width <= 0 || glViewport.height <= 0) continue;
        const blit = this.xrGL;
        if (!blit) continue;
        if (blit.width !== glViewport.width || blit.height !== glViewport.height || !blit.configured) {
          blit.gpuCanvas.width = glViewport.width;
          blit.gpuCanvas.height = glViewport.height;
          blit.gpuContext.configure({ device: this.device, format: this.format, alphaMode: "premultiplied" });
          blit.width = glViewport.width;
          blit.height = glViewport.height;
          blit.configured = true;
        }
        const tex = blit.gpuContext.getCurrentTexture();
        vp = { x: 0, y: 0, width: glViewport.width, height: glViewport.height };
        this.xrCurrentTarget = {
          colorTexture: tex,
          colorView: tex.createView(),
          colorFormat: this.format,
          viewport: vp,
          clearColor: true,
          imageIndex: 0,
          texWidth: tex.width || glViewport.width,
          texHeight: tex.height || glViewport.height,
        };
      }

      const w = Math.max(1, Math.round(vp.width));
      const h = Math.max(1, Math.round(vp.height));
      this.xrEye = eye;
      this.syncXRViewMetrics(w, h);
      if (eye === 0) {
        this.updateXRPointer(session, frame, eyeMatrix, xrView.projectionMatrix, w, h);
      }
      frameFn(time, w, h);
      if (this.commandEncoder) this.gpu?.("gpu_commit", []);
      if (this.xrMode === "webgl" && glViewport) {
        this.blitXRWebGL(glViewport);
      }
    }

    this.xrEye = -1;
    this.xrCurrentTarget = null;
    this.xrPassViewport = null;
    this.xrFrame = null;
    this.xrHandsSampledFrame = null;
  },

  startXRHands() {
    this.ensureXRState();
    if (!this.xrProbed) this.probeXRSupport();
    if (this.xrHandsStatus === -1) return -1;
    if (this.xrHandsStatus === 1 || this.xrHandsStatus === 2) return this.xrHandsStatus;
    if (!this.xrSupported && !this.xrSession) {
      this.xrHandsEnabled = false;
      this.xrHandsStatus = -2;
      this.resetXRHands();
      return -2;
    }
    if (this.xrSession && (
      this.hasXRHandTrackingFeature(this.xrSession) === false ||
      this.xrHandsUnsupportedSession === this.xrSession
    )) {
      this.xrHandsEnabled = false;
      this.xrHandsStatus = -2;
      this.xrHandsGeneration += 1;
      this.resetXRHands();
      return -2;
    }
    this.xrHandsGeneration += 1;
    this.resetXRHands();
    this.xrHandsEnabled = true;
    this.xrHandsStatus = this.xrStatus === 2 ? 2 : this.xrStatus === 1 ? 1 : 0;
    return this.xrHandsStatus;
  },

  stopXRHands() {
    this.ensureXRState();
    this.xrHandsGeneration += 1;
    this.xrHandsEnabled = false;
    this.xrHandsStatus = 0;
    this.resetXRHands();
  },

  sampleXRHands() {
    this.ensureXRState();
    if (!this.xrHandsEnabled || this.xrHandsStatus !== 2 || this.xrStatus !== 2 ||
        !this.xrSession || !this.xrFrame || !this.xrRefSpace) {
      return;
    }
    const frame = this.xrFrame;
    if (this.xrHandsSampledFrame === frame) return;
    this.xrHandsSampledFrame = frame;

    if (this.hasXRHandTrackingFeature(this.xrSession) === false ||
        typeof frame.getJointPose !== "function") {
      this.xrHandsUnsupportedSession = this.xrSession;
      this.xrHandsEnabled = false;
      this.xrHandsStatus = -2;
      this.xrHandsGeneration += 1;
      this.resetXRHands();
      return;
    }

    const generation = this.xrHandsGeneration;
    const now = this.xrNowSeconds();
    for (let h = 0; h < 2; h++) {
      xrResetHandState(this.xrHandsLive[h]);
      this.xrHandsLive[h].timestamp = now;
    }

    const sources = this.xrSession.inputSources ? Array.from(this.xrSession.inputSources) : [];
    for (const source of sources) {
      if (!source?.hand) continue;
      const handIndex = source.handedness === "left" ? 0 : source.handedness === "right" ? 1 : -1;
      if (handIndex < 0) continue;
      const slot = this.xrHandsLive[handIndex];
      if (slot.tracked) continue;
      let anyJoint = false;
      for (let j = 0; j < XR_HAND_JOINTS.length; j++) {
        const space = source.hand.get?.(XR_HAND_JOINTS[j]);
        if (!space) continue;
        const jointPose = frame.getJointPose(space, this.xrRefSpace);
        const pos = jointPose?.transform?.position;
        if (!pos || !Number.isFinite(pos.x) || !Number.isFinite(pos.y) || !Number.isFinite(pos.z)) continue;
        slot.jointTracked[j] = 1;
        slot.positions[j * 3] = pos.x;
        slot.positions[j * 3 + 1] = pos.y;
        slot.positions[j * 3 + 2] = pos.z;
        anyJoint = true;
      }
      if (anyJoint) slot.tracked = true;
    }

    if (generation !== this.xrHandsGeneration) {
      this.resetXRHands();
    }
  },

  snapshotXRHands() {
    this.ensureXRState();
    if (!this.xrSupported && !this.xrSession && this.xrHandsStatus !== -1) {
      this.resetXRHandsSnapshot();
      return -2;
    }
    if (this.xrSession && (
      this.hasXRHandTrackingFeature(this.xrSession) === false ||
      this.xrHandsUnsupportedSession === this.xrSession
    )) {
      this.xrHandsEnabled = false;
      this.xrHandsStatus = -2;
      this.xrHandsGeneration += 1;
      this.resetXRHands();
      return -2;
    }
    if (this.xrHandsStatus === 2 && this.xrHandsEnabled && this.xrStatus === 2 && this.xrSession && this.xrFrame) {
      this.sampleXRHands();
    }
    if (this.xrHandsStatus !== 2 || !this.xrHandsEnabled || this.xrStatus !== 2 || !this.xrSession) {
      this.resetXRHandsSnapshot();
      if (!this.xrSupported && !this.xrSession && this.xrHandsStatus === 0) return -2;
      return this.xrHandsStatus;
    }
    const now = this.xrNowSeconds();
    for (let h = 0; h < 2; h++) {
      const live = this.xrHandsLive[h];
      const snap = this.xrHands[h];
      if (!live.tracked || now - live.timestamp > XR_HAND_SAMPLE_MAX_AGE_SECONDS) {
        xrResetHandState(snap);
      } else {
        xrCopyHandState(snap, live);
      }
    }
    return 2;
  },

  xrViewImport(name, a) {
    this.ensureXRState();
    if (name === "view_immersive_supported") {
      if (!this.xrProbed) this.probeXRSupport();
      return this.xrSupported ? 1 : 0;
    }
    if (name === "view_immersive_request") {
      return this.requestImmersive(Number(a[0]) !== 0) ? 1 : 0;
    }
    if (name === "view_immersive_status") return this.xrStatus;
    if (name === "view_immersive_eye") return this.xrEye;
    if (name === "view_immersive_value") {
      const idx = Number(a[0]);
      return idx >= 0 && idx < 48 && this.xrEye >= 0 ? this.xrPose[idx] : 0;
    }
    if (name === "view_hands_start") {
      return this.startXRHands();
    }
    if (name === "view_hands_stop") {
      this.stopXRHands();
      return;
    }
    if (name === "view_hands_snapshot") {
      return this.snapshotXRHands();
    }
    if (name === "view_hand_tracked") {
      const h = Number(a[0]);
      return this.xrHandsEnabled && this.xrHandsStatus === 2 && (h === 0 || h === 1) && this.xrHands[h].tracked ? 1 : 0;
    }
    if (name === "view_hand_joint_tracked") {
      const h = Number(a[0]), j = Number(a[1]);
      return this.xrHandsEnabled && this.xrHandsStatus === 2 && (h === 0 || h === 1) &&
        Number.isInteger(j) && j >= 0 && j < 27 &&
        this.xrHands[h].tracked && this.xrHands[h].jointTracked[j] ? 1 : 0;
    }
    if (name === "view_hand_joint_position") {
      const h = Number(a[0]), j = Number(a[1]), axis = Number(a[2]);
      if (!this.xrHandsEnabled || this.xrHandsStatus !== 2 || (h !== 0 && h !== 1) ||
          !Number.isInteger(j) || j < 0 || j >= 27 ||
          !Number.isInteger(axis) || axis < 0 || axis >= 3) return 0;
      const slot = this.xrHands[h];
      if (!slot.tracked || !slot.jointTracked[j]) return 0;
      return slot.positions[j * 3 + axis];
    }
    return undefined;
  },
});
