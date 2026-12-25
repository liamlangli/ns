import { NSBrowserRuntime } from '../ns-wasm.js';
import { connectMeadowAudio } from './meadow_audio.js';
import { createPagesRuntime } from './pages_runtime.js';

const canvas = document.querySelector('#ns-canvas');
const loading = document.querySelector('#loading');
let failed = false;

function connectReload() {
  const host = location.hostname;
  if (host !== 'localhost' && host !== '127.0.0.1' && host !== '::1') return;
  const protocol = location.protocol === 'https:' ? 'wss:' : 'ws:';
  const socket = new WebSocket(`${protocol}//${location.host}/__ns/reload`);
  socket.onmessage = ({ data }) => {
    try {
      const msg = JSON.parse(data);
      if (msg.type === 'reload') location.reload();
    } catch {}
  };
  socket.onclose = () => setTimeout(connectReload, 500);
}

function fail(error) {
  if (failed) return;
  failed = true;
  loading.hidden = true;
  canvas.hidden = true;
  document.body.classList.add('fallback');
  document.querySelector('article').classList.remove('sr-only');
  console.error(error);
}

// NS currently exposes only non-indexed indirect draws. Meadow commands
// contain the five WebGPU indexed arguments, with the shared strip index
// buffer in slot 2. Preserve the SDK path for all other shaders.
function installMeadowDraw(runtime, gpu) {
  const draw = gpu.gpu_draw_indirect;
  gpu.gpu_draw_indirect = (address, count, stride) => {
    const shader = runtime.get(runtime.currentShader, 'shader');
    if (stride !== 20 || (shader?.vs !== 'vs_grass_near' && shader?.vs !== 'vs_grass_far' && shader?.vs !== 'vs_mobile_grass')) {
      return draw(address, count, stride);
    }
    const args = runtime.addressParts(address);
    const indices = runtime.addressParts(runtime.currentStorages[2]);
    const pipeline = runtime.graphicsPipeline();
    if (!pipeline || !runtime.pass) return;
    runtime.setGraphicsPipeline(pipeline);
    runtime.bindShaderResources(runtime.pass, pipeline, shader);
    const indexBuffer = runtime.get(indices.id, 'buffer');
    const commands = runtime.get(args.id, 'buffer');
    if (!indexBuffer || !commands) return;
    const indexOffset = runtime.frameOffset(indices.id, indices.offset, false);
    if (runtime.boundIndexBuf !== indexBuffer || runtime.boundIndexOff !== indexOffset || runtime.boundIndexFmt !== 'uint32') {
      runtime.pass.setIndexBuffer(indexBuffer, 'uint32', indexOffset);
      runtime.boundIndexBuf = indexBuffer;
      runtime.boundIndexOff = indexOffset;
      runtime.boundIndexFmt = 'uint32';
    }
    const argsOffset = runtime.frameOffset(args.id, args.offset, false);
    for (let i = 0; i < count; i++) runtime.pass.drawIndexedIndirect(commands, argsOffset + i * stride);
  };
}

// Allow renderable RG11B10F HDR targets (including 4x MSAA on mobile) whenever the
// adapter supports rg11b10ufloat-renderable, even without texture-formats-tier1.
function installRG11RenderableSupport(runtime) {
  runtime.rg11Renderable = false;
  const origFormatFor = runtime.formatFor.bind(runtime);
  runtime.formatFor = (value, depth = false) => {
    if (value === 30) return runtime.rg11Renderable ? 'rg11b10ufloat' : 'rgba16float';
    return origFormatFor(value, depth);
  };
  const origInit = runtime.initializeGPU.bind(runtime);
  runtime.initializeGPU = async () => {
    const gpu = navigator.gpu;
    const origRequestAdapter = gpu?.requestAdapter?.bind(gpu);
    if (origRequestAdapter) {
      gpu.requestAdapter = async (...args) => {
        const adapter = await origRequestAdapter(...args);
        if (adapter && !adapter._nsRg11Wrapped && adapter.features?.has?.('rg11b10ufloat-renderable')) {
          adapter._nsRg11Wrapped = true;
          const origRequestDevice = adapter.requestDevice.bind(adapter);
          adapter.requestDevice = (desc = {}) => {
            const feats = [...(desc.requiredFeatures || [])];
            if (!feats.includes('rg11b10ufloat-renderable')) feats.push('rg11b10ufloat-renderable');
            return origRequestDevice({ ...desc, requiredFeatures: feats });
          };
        }
        return adapter;
      };
    }
    let ok = false;
    try {
      ok = await origInit();
    } finally {
      if (origRequestAdapter) gpu.requestAdapter = origRequestAdapter;
    }
    runtime.rg11Renderable = !!(runtime.rg11Storage || runtime.device?.features?.has?.('rg11b10ufloat-renderable'));
    if (ok && runtime.device && runtime.rg11Renderable && !runtime.rg11Storage && typeof GPUTextureUsage !== 'undefined') {
      const origCreateTexture = runtime.device.createTexture.bind(runtime.device);
      runtime.device.createTexture = desc => (
        desc?.format === 'rg11b10ufloat' && (desc.usage & GPUTextureUsage.STORAGE_BINDING)
          ? origCreateTexture({ ...desc, usage: desc.usage & ~GPUTextureUsage.STORAGE_BINDING })
          : origCreateTexture(desc)
      );
    }
    return ok;
  };
}

async function start() {
  if (!isSecureContext || !navigator.gpu) {
    throw new Error('This space requires WebGPU and a secure HTTPS connection.');
  }
  if (typeof __DEV__ === 'undefined' || __DEV__) connectReload();

  const params = new URLSearchParams(location.search);
  const isMobile = params.get('mobile') === '1'
    || matchMedia('(pointer: coarse)').matches
    || /Mobi|Android|iPhone|iPad|iPod/i.test(navigator.userAgent);

  const runtime = new NSBrowserRuntime(canvas);
  installRG11RenderableSupport(runtime);
  const origTextureLayerView = runtime.textureLayerView.bind(runtime);
  runtime.textureLayerView = (record, layer) => {
    if (record && record.kind !== 3 && record.depth <= 1 && record.mipCount > 1) {
      return (record.mip0View ||= record.texture.createView({ dimension: '2d', baseMipLevel: 0, mipLevelCount: 1 }));
    }
    return origTextureLayerView(record, layer);
  };
  runtime.hasXRBindingSupport = () => typeof globalThis.XRGPUBinding === 'function';
  if (isMobile) runtime.maxPixelRatio = 2;
  // Keep ImageBitmaps for direct copyExternalImageToTexture without WebGL2 readPixels.
  runtime.predecodeImage = async (path, bytes) => {
    if (typeof createImageBitmap !== 'function') return;
    const type = path.endsWith('.png') ? 'image/png' : path.endsWith('.webp') ? 'image/webp' : 'image/jpeg';
    const bitmap = await createImageBitmap(new Blob([bytes], { type }), { premultiplyAlpha: 'none', colorSpaceConversion: 'none' });
    runtime.decodedImages.set(path, { width: bitmap.width, height: bitmap.height, bitmap, rgba: null });
  };
  function installDirectBitmapUpload(rt, { io, gpu }) {
    if (!io || !gpu) return;
    const pending = new Map();
    const ptrOf = d => ((d = Number(d) >>> 0) && rt.memory ? rt.view().getUint32(d, true) : 0);
    const toRgba = b => {
      const c = document.createElement('canvas');
      c.width = b.width; c.height = b.height;
      const x = c.getContext('2d', { willReadFrequently: true });
      x.drawImage(b, 0, 0);
      return new Uint8Array(x.getImageData(0, 0, b.width, b.height).data);
    };
    const drop = d => {
      d.bitmap?.close?.(); d.bitmap = null;
      for (const [k, v] of rt.decodedImages) if (v === d) rt.decodedImages.delete(k);
    };
    const oCopy = io.io_image_copy_data, oDel = io.io_image_destroy, oUp = gpu.gpu_texture_upload;
    if (oCopy) io.io_image_copy_data = (img, desc, size) => {
      const d = rt.loadedImages.get(Number(img));
      if (d?.bitmap && !d.rgba) {
        const p = ptrOf(desc), n = d.width * d.height * 4;
        if (p && size >= n) { pending.set(p, { img: Number(img), d }); return n; }
        d.rgba = toRgba(d.bitmap); drop(d);
      }
      return oCopy(img, desc, size);
    };
    if (oUp) gpu.gpu_texture_upload = (id, mip, slice, desc, size) => {
      const p = ptrOf(desc), hit = p && pending.get(p);
      if (hit?.d?.bitmap) {
        pending.delete(p);
        const { d } = hit, r = rt.texture(id);
        if (r && !mip && !slice && r.width === d.width && r.height === d.height && rt.device?.queue?.copyExternalImageToTexture) {
          try {
            rt.device.queue.copyExternalImageToTexture({ source: d.bitmap }, { texture: r.texture, premultipliedAlpha: false }, [d.width, d.height]);
            return drop(d);
          } catch {}
        }
        d.rgba = toRgba(d.bitmap); drop(d);
        if (r && rt.device?.queue?.writeTexture) {
          return rt.device.queue.writeTexture({ texture: r.texture, mipLevel: +mip, origin: [0, 0, +slice] },
            d.rgba, { bytesPerRow: Math.max(4, r.width * 4), rowsPerImage: r.height }, [r.width, r.height, 1]);
        }
      }
      return oUp(id, mip, slice, desc, size);
    };
    if (oDel) io.io_image_destroy = img => {
      for (const [p, e] of pending) if (e.img === Number(img)) pending.delete(p);
      return oDel(img);
    };
  }
  const wasmURL = document.querySelector('script[data-wasm]').dataset.wasm;

  const moduleReady = fetch(wasmURL).then(response => {
    if (!response.ok) throw new Error('Unable to load WebAssembly.');
    const contentType = response.headers.get('content-type')?.split(';')[0];
    return contentType === 'application/wasm' && WebAssembly.compileStreaming
      ? WebAssembly.compileStreaming(Promise.resolve(response))
      : response.arrayBuffer().then(bytes => WebAssembly.compile(bytes));
  });

  const gpuReady = runtime.initializeGPU();
  const criticalAssetsReady = runtime.preloadFiles([
    'assets/oxanium.nsfont',
  ], { cache: 'default' });

  const [module, gpuOK] = await Promise.all([moduleReady, gpuReady, criticalAssetsReady]);
  if (!gpuOK || !runtime.device) {
    throw new Error('Unable to create a WebGPU device.');
  }

  runtime.loadShaders(module);
  const imports = runtime.importsFor(module);
  installDirectBitmapUpload(runtime, imports);
  installMeadowDraw(runtime, imports.gpu);
  const instance = await WebAssembly.instantiate(module, imports);
  runtime.instance = instance;
  runtime.memory = instance.exports.memory;
  runtime.usesGPU = true;

  const errors = [];
  let xrGpuErrorShown = false;
  runtime.device.addEventListener('uncapturederror', e => {
    const msg = String(e.error?.message || e.error || 'Unknown WebGPU error');
    errors.push(msg);
    console.error('WebGPU error:', e.error);
    if ((runtime.xrStatus ?? 0) >= 1 && !xrGpuErrorShown) {
      xrGpuErrorShown = true;
      showXRDiag(`GPU ERR: ${msg.slice(0, 140)}`, true);
    }
  });

  canvas.addEventListener('contextmenu', e => e.preventDefault());

  const api = instance.exports;
  api.__ns_init();
  api.set_mobile_mode(isMobile ? 1 : 0);
  const reducedMotion = matchMedia('(prefers-reduced-motion: reduce)');
  api.launcher_set_reduced_motion(Number(reducedMotion.matches));
  reducedMotion.addEventListener('change', event => api.launcher_set_reduced_motion(Number(event.matches)));
  api.main();
  connectMeadowAudio(api, () => failed || runtime.closed);
  const pagesRuntime = createPagesRuntime({ api, runtime, canvas, isMobile });
  pagesRuntime.restoreFromDB().catch(err => console.warn('Pages restore skipped:', err));
  runtime.xrFrameCallback = (time, width, height) => {
    api.frame(time, width, height);
  };

  const hasSessionFeature = (s, n) => s?.enabledFeatures ? [...s.enabledFeatures].includes(n) : null;

  function notifyUser(message) {
    try {
      if (typeof api.notify === 'function' && typeof runtime.writeString === 'function') {
        api.notify(runtime.writeString(message, true));
      }
    } catch {}
  }

  let xrDiagEl = null;
  let xrDiagTimer = 0;
  const hideXRDiag = () => {
    clearTimeout(xrDiagTimer);
    if (xrDiagEl) xrDiagEl.hidden = true;
  };
  const showXRDiag = (msg, autoHide = false) => {
    notifyUser(msg);
    if (!document?.createElement) return;
    if (!xrDiagEl) {
      xrDiagEl = document.createElement('div');
      xrDiagEl.style.cssText = 'position:fixed;left:12px;right:12px;bottom:max(28px,env(safe-area-inset-bottom));z-index:9999;padding:8px;border-radius:8px;background:#111d;color:#fff;font:12px monospace;text-align:center;cursor:pointer';
      xrDiagEl.addEventListener('click', hideXRDiag);
      document.body.appendChild(xrDiagEl);
    }
    xrDiagEl.textContent = msg;
    xrDiagEl.hidden = false;
    clearTimeout(xrDiagTimer);
    if (autoHide) xrDiagTimer = setTimeout(hideXRDiag, 20000);
  };

  function normalizeXRProjection(src, isZeroToOne, dst, offset) {
    for (let i = 0; i < 16; i++) dst[offset + i] = Number(src[i]) || 0;
    const m10 = dst[offset + 10];
    const m14 = dst[offset + 14];
    if (m14 > 0 && m10 >= -1e-6) return;
    if (isZeroToOne) {
      dst[offset + 10] = -(1 + m10);
      dst[offset + 14] = -m14;
    } else {
      dst[offset + 10] = -0.5 * (m10 + 1);
      dst[offset + 14] = -0.5 * m14;
    }
  }

  function installWebGPUXRSupport(rt) {
    let rafCount = 0;
    let poseCount = 0;
    let stage = 'idle';
    let lastFeats = '';
    let lastDiagDims = '';
    let watchdog = 0;
    const clearWatchdog = () => { clearTimeout(watchdog); watchdog = 0; };
    const armWatchdog = (ms, sess) => {
      clearWatchdog();
      watchdog = setTimeout(() => {
        if (rt.xrStatus === 1 || (rt.xrStatus === 2 && rafCount === 0)) {
          const msg = `XR STALL [${stage}] (mode=${rt.xrMode || 'none'} feats=${lastFeats || 'none'})`;
          if (sess || rt.xrSession) (sess || rt.xrSession).end?.().catch(() => {});
          if (rt.xrSession === sess || rt.xrStatus >= 1) rt.cleanupXRSession(0);
          showXRDiag(msg, true);
        }
      }, ms);
    };

    const failXR = (at, error, session) => {
      clearWatchdog();
      const s = session || rt.xrSession;
      if (s) s.end?.().catch(() => {});
      if (rt.xrSession === s || rt.xrStatus === 1 || rt.xrStatus === 2) rt.cleanupXRSession(0);
      const name = error?.name || 'Error';
      const detail = error?.message ? `: ${String(error.message).slice(0, 90)}` : '';
      showXRDiag(`VR [${at}] ${name}${detail} (m=${rt.xrMode || 'none'} f=${lastFeats || 'none'})`, true);
    };

    rt.onXRFrame = (session, time, frame, tick) => {
      if (rt.xrSession !== session || rt.xrStatus !== 2 || rt.closed) return;
      session.requestAnimationFrame(tick);
      try {
        rafCount += 1;
        if (rafCount === 1) clearWatchdog();
        if (!rt.xrRefSpace || !rt.device || !rt.xrBinding || !rt.xrLayer) return;
        const pose = frame.getViewerPose(rt.xrRefSpace);
        if (!pose?.views?.length) return;
        poseCount += 1;

        rt.xrFrame = frame;
        rt.xrHandsSampledFrame = null;
        const headMatrix = pose.transform.matrix;
        for (let i = 0; i < 16; i++) rt.xrPose[32 + i] = Number(headMatrix[i]) || 0;

        if (rt.xrHandsEnabled && rt.xrHandsStatus === 2) {
          rt.sampleXRHands();
        }

        const frameFn = rt.xrFrameCallback || rt.instance?.exports?.frame;
        if (typeof frameFn !== 'function') {
          rt.xrFrame = null;
          rt.xrHandsSampledFrame = null;
          return;
        }

        let lastTex = null;
        let lastLayer = -1;
        for (let eye = 0; eye < pose.views.length; eye++) {
          const xrView = pose.views[eye];
          const eyeMatrix = xrView.transform.matrix;
          for (let i = 0; i < 16; i++) rt.xrPose[i] = Number(eyeMatrix[i]) || 0;
          normalizeXRProjection(xrView.projectionMatrix, true, rt.xrPose, 16);

          let subImage = null;
          try {
            if (typeof rt.xrBinding.getViewSubImage === 'function') {
              subImage = rt.xrBinding.getViewSubImage(rt.xrLayer, xrView);
            } else if (typeof rt.xrBinding.getSubImage === 'function') {
              subImage = rt.xrBinding.getSubImage(rt.xrLayer, frame, xrView.eye || (eye === 1 ? 'right' : 'left'));
            }
          } catch (err) {
            if (err?.name === 'AbortError' && rafCount <= 10) continue;
            throw err;
          }
          if (!subImage?.colorTexture) continue;

          const tex = subImage.colorTexture;
          const viewDesc = typeof subImage.getViewDescriptor === 'function'
            ? subImage.getViewDescriptor()
            : ((tex.depthOrArrayLayers || 1) > 1
                ? { dimension: '2d', baseArrayLayer: Number(subImage.imageIndex ?? eye), arrayLayerCount: 1 }
                : undefined);
          const colorView = viewDesc ? tex.createView(viewDesc) : tex.createView();
          const layerIndex = viewDesc?.baseArrayLayer ?? Number(subImage.imageIndex ?? 0);
          const sameTarget = tex === lastTex && layerIndex === lastLayer;
          lastTex = tex;
          lastLayer = layerIndex;

          const rawVp = subImage.viewport || { x: 0, y: 0, width: tex.width, height: tex.height };
          const texW = Math.max(1, Math.round(tex.width || rawVp.width || 1));
          const texH = Math.max(1, Math.round(tex.height || rawVp.height || 1));
          if (eye === 0) {
            lastDiagDims = `t=${texW}x${texH} vp=${Math.round(rawVp.x || 0)},${Math.round(rawVp.y || 0)},${Math.round(rawVp.width || 0)}x${Math.round(rawVp.height || 0)}`;
          }
          const isSubRect = (rawVp.x || 0) > 0 || (rawVp.y || 0) > 0
            || ((rawVp.width || texW) <= texW * 0.55 && (rawVp.height || texH) >= texH * 0.85);
          let passVp = null;
          let renderW = Math.max(texW, Math.round(rawVp.width || texW));
          let renderH = Math.max(texH, Math.round(rawVp.height || texH));
          if (isSubRect) {
            const vx = Math.max(0, Math.min(texW - 1, Math.floor(rawVp.x || 0)));
            const vy = Math.max(0, Math.min(texH - 1, Math.floor(rawVp.y || 0)));
            const vw = Math.max(1, Math.min(texW - vx, Math.round(rawVp.width || texW)));
            const vh = Math.max(1, Math.min(texH - vy, Math.round(rawVp.height || texH)));
            passVp = { x: vx, y: vy, width: vw, height: vh };
            renderW = vw;
            renderH = vh;
          }

          rt.xrCurrentTarget = {
            colorTexture: tex,
            colorView,
            colorFormat: tex.format || rt.xrColorFormat || rt.format,
            viewport: passVp,
            clearColor: !sameTarget,
            imageIndex: layerIndex,
            texWidth: texW,
            texHeight: texH,
          };

          rt.screenPassCount = 0;
          rt.screenDepthCleared = false;
          rt.xrEye = eye;
          rt.syncXRViewMetrics(renderW, renderH);
          if (eye === 0) {
            rt.updateXRPointer(session, frame, eyeMatrix, xrView.projectionMatrix, renderW, renderH);
          }
          frameFn(time, renderW, renderH);
        }

        if (rt.commandEncoder) rt.gpu?.('gpu_commit', []);
        rt.xrEye = -1;
        rt.xrCurrentTarget = null;
        rt.xrPassViewport = null;
        rt.xrFrame = null;
        rt.xrHandsSampledFrame = null;

        if (rafCount === 1 || rafCount === 5) {
          showXRDiag(`6:raf=${rafCount} p=${poseCount} ${lastDiagDims}`);
        }
      } catch (error) {
        rt.commandEncoder = null;
        rt.pass = null;
        rt.screenPassCount = 0;
        rt.screenDepthCleared = false;
        rt.xrEye = -1;
        rt.xrCurrentTarget = null;
        rt.xrPassViewport = null;
        rt.xrFrame = null;
        rt.xrHandsSampledFrame = null;
        failXR('frame', error, session);
      }
    };

    rt.requestImmersive = enabled => {
      rt.ensureXRState();
      if (!enabled) {
        clearWatchdog();
        hideXRDiag();
        if (rt.xrSession) {
          rt.setXRStatus(3);
          const ending = rt.xrSession;
          Promise.resolve().then(() => ending.end()).catch(() => {
            if (rt.xrSession === ending) rt.cleanupXRSession(0);
          });
        } else if (rt.xrStatus !== 0) {
          rt.setXRStatus(0);
        }
        return true;
      }

      const xr = globalThis.navigator?.xr;
      if (!xr?.requestSession || !rt.device || typeof globalThis.XRGPUBinding !== 'function') {
        showXRDiag('WebGPU WebXR unavailable', true);
        return false;
      }
      if (rt.xrStatus === 1 || rt.xrStatus === 2) return true;

      xrGpuErrorShown = false;
      rafCount = 0;
      poseCount = 0;
      lastFeats = '';
      stage = 'req';
      showXRDiag('1:req gpu=1');
      rt.setXRStatus(1);
      armWatchdog(5000, null);

      // Single synchronous requestSession preserves user activation on visionOS Safari.
      let sessionPromise;
      try {
        sessionPromise = xr.requestSession('immersive-vr', {
          requiredFeatures: ['webgpu'],
          optionalFeatures: ['layers', 'local-floor', 'local'],
        });
      } catch (error) {
        failXR(stage, error, null);
        return false;
      }

      sessionPromise.then(async session => {
        try {
          if (rt.xrStatus !== 1) return session.end?.().catch(() => {});
          rt.xrSession = session;
          lastFeats = session.enabledFeatures ? [...session.enabledFeatures].join(',') : 'unknown';
          showXRDiag(`2:sess feats=${lastFeats}`);
          armWatchdog(5000, session);
          session.addEventListener('end', () => {
            clearWatchdog();
            const early = rt.xrStatus !== 3 && rafCount === 0;
            const prevMode = rt.xrMode || 'none';
            if (rt.xrSession === session) rt.cleanupXRSession(0);
            if (early) {
              showXRDiag(`VR ended before rAF (m=${prevMode} f=${lastFeats} s=${stage})`, true);
            } else {
              hideXRDiag();
            }
          });
          rt.installXRInputListeners(session);

          stage = 'gpu';
          showXRDiag('3:gpu');
          try {
            const binding = new globalThis.XRGPUBinding(session, rt.device);
            const colorFormat = binding.getPreferredColorFormat?.() || rt.format || 'rgba8unorm';
            let layer;
            try { layer = binding.createProjectionLayer({ colorFormat }); } catch { layer = binding.createProjectionLayer(); }
            await session.updateRenderState({ layers: [layer] });
            Object.assign(rt, { xrBinding: binding, xrLayer: layer, xrColorFormat: colorFormat, xrMode: 'webgpu', xrZeroToOne: true });
          } catch (error) {
            return failXR('gpu', error, session);
          }

          stage = 'ref';
          showXRDiag('4:ref');
          let refSpace = null;
          for (const spaceType of ['local-floor', 'local', 'viewer']) {
            try { refSpace = await session.requestReferenceSpace(spaceType); if (refSpace) break; } catch {}
          }
          if (!refSpace || rt.xrSession !== session) return failXR('ref', { name: 'NoRefSpace' }, session);

          stage = 'loop';
          showXRDiag('5:loop mode=webgpu');
          armWatchdog(5000, session);
          rt.xrRefSpace = refSpace;
          rt.xrSupported = true;
          rt.setXRStatus(2);
          const tick = (time, frame) => rt.onXRFrame(session, time, frame, tick);
          session.requestAnimationFrame(tick);
        } catch (error) {
          failXR(stage, error, session);
        }
      }).catch(error => {
        failXR('session', error, null);
      });
      return true;
    };
  }
  installWebGPUXRSupport(runtime);

  const xrEnterBtn = document.createElement('button');
  xrEnterBtn.id = 'xr-enter-btn';
  xrEnterBtn.type = 'button';
  xrEnterBtn.setAttribute('aria-label', 'Enter VR');
  xrEnterBtn.hidden = true;
  xrEnterBtn.style.cssText = 'position:fixed;z-index:4;opacity:0;border:0;padding:0;margin:0;background:transparent;cursor:pointer;touch-action:manipulation;-webkit-tap-highlight-color:transparent';
  document.body.appendChild(xrEnterBtn);
  let lastXRBtnStyle = '';

  function syncXRButton() {
    const show = Boolean(runtime.xrSupported && !runtime.isImmersiveActive?.() && api.xr_pill_visible?.() === 1);
    if (!show) {
      if (!xrEnterBtn.hidden) {
        xrEnterBtn.hidden = true;
        lastXRBtnStyle = '';
      }
      return;
    }
    const rect = canvas.getBoundingClientRect();
    const x = rect.left + (api.xr_pill_css?.(0) ?? 0);
    const y = rect.top + (api.xr_pill_css?.(1) ?? 0);
    const w = Math.max(1, api.xr_pill_css?.(2) ?? 0);
    const h = Math.max(1, api.xr_pill_css?.(3) ?? 0);
    const key = `${x.toFixed(1)},${y.toFixed(1)},${w.toFixed(1)},${h.toFixed(1)}`;
    if (key !== lastXRBtnStyle || xrEnterBtn.hidden) {
      lastXRBtnStyle = key;
      xrEnterBtn.style.left = `${x}px`;
      xrEnterBtn.style.top = `${y}px`;
      xrEnterBtn.style.width = `${w}px`;
      xrEnterBtn.style.height = `${h}px`;
      xrEnterBtn.style.borderRadius = `${h * 0.5}px`;
      xrEnterBtn.hidden = false;
    }
  }

  function enterVRFromGesture() {
    if (!runtime.isImmersiveActive?.() && (runtime.xrStatus ?? 0) <= 0) {
      api.xr_enter_from_gesture?.();
      runtime.requestImmersive(true);
    }
  }

  xrEnterBtn.addEventListener('click', () => enterVRFromGesture());
  window.addEventListener('resize', syncXRButton);
  window.addEventListener('keydown', e => {
    if (e.repeat || e.ctrlKey || e.metaKey || e.altKey) return;
    if (e.key !== 'x' && e.key !== 'X') return;
    const tag = document.activeElement?.tagName;
    if (tag === 'INPUT' || tag === 'TEXTAREA') return;
    if (runtime.xrSupported && !runtime.isImmersiveActive?.()) {
      enterVRFromGesture();
    }
  });

  runtime.onImmersiveStateChange = () => {
    syncXRButton();
    pagesRuntime.syncFrame();
  };

  let clickStart = null;
  // The SDK reads native Touch Events in WebKit to keep the whole gesture.
  const directTouchEvents = typeof window.GestureEvent === 'function' && navigator.maxTouchPoints > 0;
  function forwardLauncherPosition({ clientX, clientY }, handler) {
    const rect = canvas.getBoundingClientRect();
    handler((clientX - rect.left) / rect.width, (clientY - rect.top) / rect.height);
  }
  const activeTouches = new Set();
  let twoFingerMidY = null;
  let twoFingerSpan = null;
  const syncTouchCount = eventCount => {
    const count = Math.max(eventCount || 0, activeTouches.size);
    api.set_touch_count(count);
    if (count >= 2) clickStart = null;
  };
  canvas.addEventListener('touchstart', e => {
    syncTouchCount(e.touches.length);
    if (directTouchEvents && e.touches.length === 1) {
      forwardLauncherPosition(e.changedTouches[0], api.launcher_pointer_origin);
    }
    if (e.touches.length === 2) {
      const [a, b] = [e.touches[0], e.touches[1]];
      twoFingerMidY = (a.clientY + b.clientY) * 0.5;
      twoFingerSpan = Math.hypot(b.clientX - a.clientX, b.clientY - a.clientY);
    } else {
      twoFingerMidY = null;
      twoFingerSpan = null;
    }
  }, { capture: true, passive: true });
  canvas.addEventListener('touchmove', e => {
    if (e.touches.length === 2) {
      const [a, b] = [e.touches[0], e.touches[1]];
      const midY = (a.clientY + b.clientY) * 0.5;
      const span = Math.hypot(b.clientX - a.clientX, b.clientY - a.clientY);
      if (twoFingerMidY !== null && twoFingerSpan !== null) {
        const dy = midY - twoFingerMidY;
        const dSpan = span - twoFingerSpan;
        if (Math.abs(dy) > 0.5 && Math.abs(dy) > Math.abs(dSpan) * 0.75) {
          api.touch_dolly(dy);
        }
      }
      twoFingerMidY = midY;
      twoFingerSpan = span;
    }
  }, { capture: true, passive: true });
  canvas.addEventListener('touchend', e => {
    if (directTouchEvents && e.touches.length === 0 && e.changedTouches.length === 1) {
      forwardLauncherPosition(e.changedTouches[0], api.launcher_pointer_release);
    }
    if (e.touches.length === 0 && e.changedTouches.length === 1 && typeof runtime.requestImmersive === 'function') {
      const touch = e.changedTouches[0];
      const rect = canvas.getBoundingClientRect();
      const sx = touch.clientX - rect.left;
      const sy = touch.clientY - rect.top;
      const drift = clickStart ? Math.hypot(touch.clientX - clickStart.x, touch.clientY - clickStart.y) : Infinity;
      const dt = clickStart ? performance.now() - clickStart.time : Infinity;
      if (drift <= 36 && dt <= 1500 && api.xr_button_at_screen?.(sx, sy) === 1) {
        clickStart = null;
        enterVRFromGesture();
      }
    }
    if (e.touches.length === 0) activeTouches.clear();
    if (e.touches.length !== 2) {
      twoFingerMidY = null;
      twoFingerSpan = null;
    }
    syncTouchCount(e.touches.length);
  }, { capture: true, passive: true });
  canvas.addEventListener('touchcancel', e => {
    api.launcher_cancel_pointer();
    activeTouches.clear();
    twoFingerMidY = null;
    twoFingerSpan = null;
    syncTouchCount(e.touches.length);
  }, { capture: true, passive: true });
  window.addEventListener('blur', () => {
    api.launcher_cancel_pointer();
    activeTouches.clear();
    twoFingerMidY = null;
    twoFingerSpan = null;
    api.set_touch_count(0);
    clickStart = null;
  });
  canvas.addEventListener('pointerdown', e => {
    if (e.pointerType !== 'mouse') {
      activeTouches.add(e.pointerId);
      syncTouchCount(activeTouches.size);
      if (activeTouches.size >= 2) return;
    }
    if (e.pointerType === 'mouse' && e.button !== 0) return;
    if (!directTouchEvents || e.pointerType !== 'touch') {
      forwardLauncherPosition(e, api.launcher_pointer_origin);
    }
    clickStart = { x: e.clientX, y: e.clientY, time: performance.now(), moved: false };
  });
  canvas.addEventListener('pointermove', e => {
    if (clickStart && Math.hypot(e.clientX - clickStart.x, e.clientY - clickStart.y) > 6) {
      clickStart.moved = true;
    }
  });
  canvas.addEventListener('pointercancel', e => {
    if (!directTouchEvents || e.pointerType !== 'touch') api.launcher_cancel_pointer();
    if (e.pointerType !== 'mouse') {
      activeTouches.delete(e.pointerId);
      syncTouchCount(activeTouches.size);
    }
    clickStart = null;
  });
  canvas.addEventListener('pointerup', e => {
    if (e.isPrimary && e.button === 0 && (!directTouchEvents || e.pointerType !== 'touch')) {
      forwardLauncherPosition(e, api.launcher_pointer_release);
    }
    if (e.pointerType !== 'mouse') {
      activeTouches.delete(e.pointerId);
      syncTouchCount(activeTouches.size);
    }
    const rect = canvas.getBoundingClientRect();
    const sx = e.clientX - rect.left;
    const sy = e.clientY - rect.top;
    const drift = clickStart ? Math.hypot(e.clientX - clickStart.x, e.clientY - clickStart.y) : Infinity;
    const elapsed = clickStart ? performance.now() - clickStart.time : Infinity;
    if (drift <= 36 && elapsed <= 1500 && api.xr_button_at_screen?.(sx, sy) === 1 && typeof runtime.requestImmersive === 'function') {
      clickStart = null;
      enterVRFromGesture();
      return;
    }
    if (!clickStart || clickStart.moved || elapsed > 500) {
      clickStart = null;
      return;
    }
    const link = api.link_at_screen(sx, sy);
    clickStart = null;
    if (link === 1) window.open('https://x.com/liam_langli', '_blank', 'noopener,noreferrer');
    if (link === 2) window.open('https://github.com/liamlangli/ns', '_blank', 'noopener,noreferrer');
  });

  let firstFrame = false;
  let deferredMask = 0;
  function loadOptional(bit, files, onReady) {
    if (deferredMask & bit) return;
    deferredMask |= bit;
    runtime.preloadFiles(files, { cache: 'default' })
      .then(onReady)
      .catch(err => { deferredMask &= ~bit; console.warn('Optional asset load skipped:', err); });
  }
  function maybeLoadDeferredAssets() {
    if (deferredMask === 13) return;
    const mask = api.deferred_assets_mask?.() ?? 0;
    if (mask & 1) loadOptional(1, ['assets/roboto.nsfont'], () => api.on_roboto_ready());
    if (mask & 4) loadOptional(4, ['assets/icon_settings.webp', 'assets/icon_avp.webp'], () => api.on_launcher_icons_ready());
    if (mask & 8) loadOptional(8, ['assets/pingfang_sc.nsfont'], () => api.on_cjk_ready());
  }

  function loop(time) {
    if (failed || runtime.closed) return;
    if (!document.hidden && !runtime.isImmersiveActive?.()) {
      const [width, height] = runtime.resizeCanvas();
      api.frame(time, width, height);
      pagesRuntime.syncFrame();
      syncXRButton();
      if (!firstFrame) {
        firstFrame = true;
        runtime.device.queue.onSubmittedWorkDone().then(() => {
          requestAnimationFrame(() => {
            loading.hidden = true;
            canvas.setAttribute('aria-busy', 'false');
            maybeLoadDeferredAssets();
          });
        }).catch(fail);
      } else {
        maybeLoadDeferredAssets();
      }
    }
    requestAnimationFrame(loop);
  }
  requestAnimationFrame(loop);
  window.vision = { api, runtime, pagesRuntime, errors, canvas };
}

start().catch(fail);
