import { boot } from '../ns-wasm.js';
import { connectMeadowAudio } from './meadow_audio.js';
import { createPagesRuntime } from './pages_runtime.js';

const canvas = document.querySelector('#ns-canvas');
const loading = document.querySelector('#loading');
let failed = false;

function fail(error) {
  if (failed) return;
  failed = true;
  loading.hidden = true;
  canvas.hidden = true;
  document.body.classList.add('fallback');
  document.querySelector('article').classList.remove('sr-only');
  console.error(error);
}

async function start() {
  if (!isSecureContext || !navigator.gpu) {
    throw new Error('This space requires WebGPU and a secure HTTPS connection.');
  }

  const params = new URLSearchParams(location.search);
  const isMobile = params.get('mobile') === '1'
    || matchMedia('(pointer: coarse)').matches
    || /Mobi|Android|iPhone|iPad|iPod/i.test(navigator.userAgent);
  const wasmURL = document.querySelector('script[data-wasm]').dataset.wasm;

  const errors = [];
  let xrGpuErrorShown = false;
  let api = null;
  let runtimeRef = null;
  let pagesRuntime = null;
  let firstFrame = false;
  let deferredMask = 0;

  let xrDiagEl = null;
  let xrDiagTimer = 0;
  const hideXRDiag = () => {
    clearTimeout(xrDiagTimer);
    if (xrDiagEl) xrDiagEl.hidden = true;
  };
  const showXRDiag = (msg, autoHide = false) => {
    try {
      if (typeof api?.notify === 'function' && typeof runtimeRef?.writeString === 'function') {
        api.notify(runtimeRef.writeString(msg, true));
      }
    } catch {}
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

  const xrEnterBtn = document.createElement('button');
  xrEnterBtn.id = 'xr-enter-btn';
  xrEnterBtn.type = 'button';
  xrEnterBtn.setAttribute('aria-label', 'Enter VR');
  xrEnterBtn.hidden = true;
  xrEnterBtn.style.cssText = 'position:fixed;z-index:4;opacity:0;border:0;padding:0;margin:0;background:transparent;cursor:pointer;touch-action:manipulation;-webkit-tap-highlight-color:transparent';
  document.body.appendChild(xrEnterBtn);
  let lastXRBtnStyle = '';

  function syncXRButton() {
    const show = Boolean(runtimeRef?.xrSupported && !runtimeRef.isImmersiveActive?.() && api?.xr_pill_visible?.() === 1);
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

  function loadOptional(bit, files, onReady) {
    if (deferredMask & bit) return;
    deferredMask |= bit;
    runtimeRef.preloadFiles(files, { cache: 'default' })
      .then(onReady)
      .catch(err => { deferredMask &= ~bit; console.warn('Optional asset load skipped:', err); });
  }
  function maybeLoadDeferredAssets() {
    if (deferredMask === 13) return;
    const mask = api.deferred_assets_mask?.() ?? 0;
    if (mask & 1) loadOptional(1, ['assets/roboto.nsfont'], () => api.on_roboto_ready());
    if (mask & 4) loadOptional(4, ['assets/icon_settings.png', 'assets/icon_avp.png'], () => api.on_launcher_icons_ready());
    if (mask & 8) loadOptional(8, ['assets/cjk_sc.nsfont'], () => api.on_cjk_ready());
  }

  const { instance, runtime } = await boot(wasmURL, {
    gpu: true,
    assets: ['assets/oxanium.nsfont'],
    assetCache: 'default',
    wasmCache: 'default',
    maxPixelRatio: isMobile ? 2 : undefined,
    prewarmShaders: false,
    prewarmCompute: false,
    reload: typeof __DEV__ === 'undefined' || __DEV__,
    configure(rt) {
      runtimeRef = rt;
      rt.xrWebGPUOnly = true;
      rt.xrWatchdogMs = 5000;
      rt.directBitmapUpload = true;
      rt.onXRDiag = showXRDiag;
      rt.onXRDiagHide = hideXRDiag;
    },
    beforeMain({ instance: inst, runtime: rt }) {
      if (!rt.device) throw new Error('Unable to create a WebGPU device.');
      api = inst.exports;
      rt.device.addEventListener('uncapturederror', e => {
        const msg = String(e.error?.message || e.error || 'Unknown WebGPU error');
        errors.push(msg);
        console.error('WebGPU error:', e.error);
        if ((rt.xrStatus ?? 0) >= 1 && !xrGpuErrorShown) {
          xrGpuErrorShown = true;
          showXRDiag(`GPU ERR: ${msg.slice(0, 140)}`, true);
        }
      });
      canvas.addEventListener('contextmenu', e => e.preventDefault());
      api.set_mobile_mode(isMobile ? 1 : 0);
      const reducedMotion = matchMedia('(prefers-reduced-motion: reduce)');
      api.launcher_set_reduced_motion(Number(reducedMotion.matches));
      if (!reducedMotion.matches) api.intro_arm?.();
      reducedMotion.addEventListener('change', event => {
        api.launcher_set_reduced_motion(Number(event.matches));
        if (event.matches) api.intro_finish?.();
      });
    },
    afterMain({ runtime: rt }) {
      connectMeadowAudio(api, () => failed || rt.closed);
      pagesRuntime = createPagesRuntime({ api, runtime: rt, canvas, isMobile });
      pagesRuntime.restoreFromDB().catch(err => console.warn('Pages restore skipped:', err));
      rt.xrFrameCallback = (time, width, height) => api.frame(time, width, height);
    },
    onFrame({ runtime: rt }) {
      pagesRuntime?.syncFrame();
      syncXRButton();
      if (!firstFrame) {
        firstFrame = true;
        rt.device.queue.onSubmittedWorkDone().then(() => {
          requestAnimationFrame(() => {
            const reduced = matchMedia('(prefers-reduced-motion: reduce)').matches;
            if (!reduced) {
              api.intro_begin?.();
              loading.classList.add('done');
              setTimeout(() => { loading.hidden = true; }, 360);
            } else {
              api.intro_finish?.();
              loading.hidden = true;
            }
            canvas.setAttribute('aria-busy', 'false');
            maybeLoadDeferredAssets();
          });
        }).catch(fail);
      } else {
        maybeLoadDeferredAssets();
      }
    },
  });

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
    if (runtime.xrSupported && !runtime.isImmersiveActive?.()) enterVRFromGesture();
  });

  runtime.onImmersiveStateChange = () => {
    syncXRButton();
    pagesRuntime?.syncFrame();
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
  const resetTouches = () => {
    api.launcher_cancel_pointer();
    activeTouches.clear();
    twoFingerMidY = null;
    twoFingerSpan = null;
    syncTouchCount(0);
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
        if (Math.abs(dy) > 0.5 && Math.abs(dy) > Math.abs(dSpan) * 0.75) api.touch_dolly(dy);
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
      const drift = clickStart ? Math.hypot(touch.clientX - clickStart.x, touch.clientY - clickStart.y) : Infinity;
      const dt = clickStart ? performance.now() - clickStart.time : Infinity;
      if (drift <= 36 && dt <= 1500 && api.xr_button_at_screen?.(touch.clientX - rect.left, touch.clientY - rect.top) === 1) {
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
  canvas.addEventListener('touchcancel', resetTouches, { capture: true, passive: true });
  window.addEventListener('blur', () => { resetTouches(); clickStart = null; });
  canvas.addEventListener('pointerdown', e => {
    if (e.pointerType !== 'mouse') {
      activeTouches.add(e.pointerId);
      syncTouchCount(activeTouches.size);
      if (activeTouches.size >= 2) return;
    }
    if (e.pointerType === 'mouse' && e.button !== 0) return;
    if (!directTouchEvents || e.pointerType !== 'touch') forwardLauncherPosition(e, api.launcher_pointer_origin);
    clickStart = { x: e.clientX, y: e.clientY, time: performance.now(), moved: false };
  });
  canvas.addEventListener('pointermove', e => {
    if (clickStart && Math.hypot(e.clientX - clickStart.x, e.clientY - clickStart.y) > 6) clickStart.moved = true;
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
    if (link === 2) window.open(document.getElementById('ns-website').href, '_blank', 'noopener,noreferrer');
  });

  window.vision = { api: instance.exports, runtime, pagesRuntime, errors, canvas };
}

start().catch(fail);
