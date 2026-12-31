import {
  deletePageRecord,
  insertPageRecord,
  loadAllPages,
  markDemoNscSeeded,
  saveLayoutBatch,
  savePageFavicon,
  savePageDetails,
  swapPageOrder,
} from './pages_db.js';
let nscVmPromise = null;
const loadNscVm = () => (nscVmPromise ||= import(resolvePageUrl('assets/nsc_vm.js')));

const KIND_WEB = 1;
const KIND_HTML = 2;
const KIND_NSC = 3;
const isNscUrl = url => /\.nsc(?:[?#].*)?$/i.test(String(url || ''));
const isRelativeUrl = url => Boolean(url) && !/^https?:\/\//i.test(url);
const resolvePageUrl = url => new URL(url, document.baseURI).href;
const URL_MAX_LENGTH = 4096;
const TITLE_MAX_LENGTH = 80;

// Authored in the same coordinates as the field drawn in src/add_page.ns.
const ADD_FIELD = { x: 32, y: 76, w: 476, h: 44, panelW: 540, panelH: 210, scale: 1.8 };
const EDIT_TITLE_FIELD = { ...ADD_FIELD, panelH: 278 };
const EDIT_URL_FIELD = { ...EDIT_TITLE_FIELD, y: 144 };

function injectStyles() {
  if (document.getElementById('pages-runtime-style')) return;
  const style = document.createElement('style');
  style.id = 'pages-runtime-style';
  style.textContent = `
#web-pages-layer{position:fixed;inset:0;z-index:2;pointer-events:none;overflow:hidden}
.wp-frame{position:absolute;left:0;top:0;transform-origin:0 0;display:flex;flex-direction:column;border-radius:14px;overflow:hidden;border:1px solid rgba(255,255,255,.16);background:rgba(14,16,21,.92);box-shadow:0 22px 60px rgba(0,0,0,.45);will-change:transform}
.wp-bar{height:34px;flex:0 0 34px;display:flex;align-items:center;justify-content:space-between;padding:0 10px 0 14px;background:rgba(16,18,24,.78);border-bottom:1px solid rgba(255,255,255,.08);color:#e5e9f0;font:500 12px/1 system-ui,-apple-system,sans-serif;pointer-events:none;user-select:none}
.wp-title{overflow:hidden;text-overflow:ellipsis;white-space:nowrap;max-width:72%;opacity:.88}
.wp-actions{display:flex;flex:none;gap:5px;pointer-events:auto}
.wp-btn{appearance:none;border:1px solid rgba(255,255,255,.14);background:rgba(255,255,255,.07);color:#eef2f7;border-radius:6px;padding:3px 8px;font:500 11px/1.2 system-ui,sans-serif;cursor:pointer;text-decoration:none}
.wp-btn:hover{background:rgba(255,255,255,.18);border-color:rgba(255,255,255,.4)}
.wp-body{position:relative;flex:1;min-height:0;background:#0f1218;pointer-events:auto}
.wp-body iframe{width:100%;height:100%;border:0;display:block;background:#fff}
.wp-nsc-canvas{width:100%;height:100%;display:block;background:#121212;outline:0}
.wp-nsc-log{position:absolute;left:0;right:0;bottom:0;max-height:42%;margin:0;padding:8px 10px;overflow:auto;background:rgba(11,12,16,.92);border-top:1px solid rgba(255,255,255,.12);color:#ddd;font:12px/1.4 ui-monospace,monospace;white-space:pre-wrap}
.wp-external{height:100%;display:grid;place-content:center;justify-items:center;gap:12px;padding:20px;color:#e5e9f0;text-align:center;font:16px system-ui,sans-serif}
.wp-external .wp-btn{font:inherit;padding:8px 12px}
.wp-page-input{position:absolute;left:0;top:0;z-index:1;transform-origin:0 0;width:${ADD_FIELD.w}px;height:${ADD_FIELD.h}px;padding:0 14px;border:0;outline:0;background:none;color:#f5f5f5;font:16px system-ui,sans-serif;pointer-events:auto}
.wp-page-input::placeholder{color:#aaa;opacity:1}
`;
  document.head.appendChild(style);
}

function isLocalHostname(hostname) {
  const host = hostname.replace(/\.$/, '');
  if (host.includes(':')) return /^\[(?:::1\]|f[cd][0-9a-f]{2}:|fe[89ab][0-9a-f]:)/.test(host);
  if (!host.includes('.') || /\.(localhost|local)$/.test(host)) return true;
  if (!/^\d+(?:\.\d+){3}$/.test(host)) return false;
  const [first, second] = host.split('.').map(Number);
  return first === 127 || first === 10
    || (first === 192 && second === 168)
    || (first === 172 && second >= 16 && second <= 31)
    || (first === 169 && second === 254);
}

export function parsePageUrl(raw) {
  const trimmed = raw.trim();
  if (!trimmed || /[\s\\\x00-\x1f\x7f]/u.test(trimmed)) return null;
  if (/^\/?(?:assets\/)?demo\.nsc$/i.test(trimmed)) {
    return { url: 'assets/demo.nsc', httpFallback: false };
  }
  const scheme = trimmed.match(/^https?:\/\//i)?.[0];
  const address = scheme ? trimmed.slice(scheme.length) : trimmed.replace(/^\/\//, '');
  const authority = address.split(/[/?#]/, 1)[0];
  if (!authority) return null;
  const port = Number(authority.match(/:(\d+)$/)?.[1]);
  if (!scheme && /^[a-z][\w+.-]*:/i.test(address) && Number.isNaN(port)) return null;

  try {
    const parsed = new URL(scheme ? trimmed : `https://${address}`);
    if (!parsed.hostname || parsed.username || parsed.password) return null;
    if (scheme) return { url: parsed.href, httpFallback: false };

    // Use the port and hostname as hints without probing or downgrading other HTTPS URLs.
    const useHttp = port === 80 || (port !== 443 && isLocalHostname(parsed.hostname));
    const url = useHttp ? new URL(`http://${address}`).href : parsed.href;
    return { url, httpFallback: !useHttp && port !== 443 };
  } catch {
    return null;
  }
}

function externalPageLink(url, text, title = text) {
  const link = document.createElement('a');
  link.className = 'wp-btn';
  link.href = url;
  link.target = '_blank';
  link.rel = 'noopener noreferrer';
  link.title = title;
  link.textContent = text;
  return link;
}

function deriveTitle(url) {
  try {
    const parsed = new URL(url, document.baseURI);
    if (isNscUrl(url)) {
      const seg = parsed.pathname.split('/').pop() || 'App';
      return seg.replace(/\.nsc$/i, '').slice(0, 22) || 'NS App';
    }
    return parsed.hostname.replace(/^www\./, '').slice(0, 22) || 'Page';
  } catch {
    return 'Page';
  }
}

function solveLinear8(a, b) {
  const n = 8;
  for (let col = 0; col < n; col++) {
    let pivot = col;
    for (let r = col + 1; r < n; r++) {
      if (Math.abs(a[r][col]) > Math.abs(a[pivot][col])) pivot = r;
    }
    if (Math.abs(a[pivot][col]) < 1e-9) return null;
    if (pivot !== col) {
      [a[col], a[pivot]] = [a[pivot], a[col]];
      [b[col], b[pivot]] = [b[pivot], b[col]];
    }
    const inv = 1 / a[col][col];
    for (let j = col; j < n; j++) a[col][j] *= inv;
    b[col] *= inv;
    for (let r = 0; r < n; r++) {
      if (r === col) continue;
      const f = a[r][col];
      if (!f) continue;
      for (let j = col; j < n; j++) a[r][j] -= f * a[col][j];
      b[r] -= f * b[col];
    }
  }
  return b;
}

function quadToMatrix3d(w, h, pts) {
  const src = [
    [0, 0],
    [w, 0],
    [w, h],
    [0, h],
  ];
  const a = [];
  const b = [];
  for (let i = 0; i < 4; i++) {
    const [x, y] = src[i];
    const [u, v] = pts[i];
    a.push([x, y, 1, 0, 0, 0, -u * x, -u * y]);
    b.push(u);
    a.push([0, 0, 0, x, y, 1, -v * x, -v * y]);
    b.push(v);
  }
  const sol = solveLinear8(a, b);
  if (!sol) return '';
  const [h11, h12, h13, h21, h22, h23, h31, h32] = sol;
  return `matrix3d(${h11},${h21},0,${h31},${h12},${h22},0,${h32},0,0,1,0,${h13},${h23},0,1)`;
}

function projectPanelQuad(panel, cam, viewW, viewH, field) {
  const { a, e, r: radius, w, h } = panel;
  const bend = cam.curve < 0.001 ? 0 : 1010 / cam.curve;
  const sinA = Math.sin(a), cosA = Math.cos(a);
  const sinE = Math.sin(e), cosE = Math.cos(e);
  const nx = sinA * cosE, ny = sinE, nz = cosA * cosE;
  const rx = cosA, rz = -sinA;
  const ux = -sinA * sinE, uy = cosE, uz = -cosA * sinE;
  const sinY = Math.sin(cam.yaw), cosY = Math.cos(cam.yaw);
  const sinP = Math.sin(cam.pitch), cosP = Math.cos(cam.pitch);
  const {panini, scaleY, aspect} = cam;

  const curvePt = s => {
    if (bend <= 1) return [s, 0];
    return [bend * Math.sin(s / bend), -bend * (1 - Math.cos(s / bend))];
  };

  const scale = field?.scale ?? 1;
  const left = field ? (field.x - field.panelW * 0.5) * scale : -w * 0.5;
  const top = field ? (field.panelH * 0.5 - field.y) * scale : h * 0.5 - 10;
  const right = left + w * scale;
  const bottom = top - h * scale;
  const authored = [[left, top], [right, top], [right, bottom], [left, bottom]];

  const screenPts = [];
  let sumZ = 0;
  for (const [sxLocal, syLocal] of authored) {
    const [cxCurve, cyCurve] = curvePt(sxLocal);
    const dist = radius + cyCurve;
    const wx = nx * dist + rx * cxCurve + ux * syLocal;
    const wy = ny * dist + uy * syLocal;
    const wz = nz * dist + rz * cxCurve + uz * syLocal;
    const camX = cosY * wx - sinY * wz;
    const camZ0 = sinY * wx + cosY * wz;
    const camY = cosP * wy - sinP * camZ0;
    const camZ = sinP * wy + cosP * camZ0;
    if (camZ <= 25) return null;
    sumZ += camZ;
    // Match camera_clip at the four DOM corners, including wide off-axis panels.
    const clipW = panini > 0.0001
      ? (panini * Math.hypot(camX, camZ) + camZ) / (panini + 1)
      : camZ;
    const ndcX = camX / (scaleY * aspect * clipW);
    const ndcY = camY / (scaleY * clipW);
    screenPts.push([(ndcX * 0.5 + 0.5) * viewW, (0.5 - ndcY * 0.5) * viewH]);
  }
  const matrix = quadToMatrix3d(w, h, screenPts);
  if (!matrix) return null;
  return { matrix, depth: sumZ * 0.25 };
}

async function decodeImageBytes64(bytes) {
  const blob = bytes instanceof Blob ? bytes : new Blob([bytes]);
  if (typeof createImageBitmap !== 'function') return null;
  const bitmap = await createImageBitmap(blob);
  const c = document.createElement('canvas');
  c.width = 64;
  c.height = 64;
  const ctx = c.getContext('2d');
  ctx.clearRect(0, 0, 64, 64);
  ctx.drawImage(bitmap, 0, 0, 64, 64);
  bitmap.close?.();
  const rgba = new Uint8Array(ctx.getImageData(0, 0, 64, 64).data);
  const pngBlob = await new Promise(resolve => c.toBlob(resolve, 'image/png'));
  const pngBytes = pngBlob ? await pngBlob.arrayBuffer() : null;
  return { rgba, pngBytes };
}

function renderMonogram64(title) {
  const ch = (String(title || 'P').trim()[0] || 'P').toUpperCase();
  const c = document.createElement('canvas');
  c.width = 64;
  c.height = 64;
  const ctx = c.getContext('2d');
  ctx.fillStyle = '#1f2633';
  ctx.fillRect(0, 0, 64, 64);
  ctx.fillStyle = '#d7e2f0';
  ctx.font = '600 32px system-ui, -apple-system, sans-serif';
  ctx.textAlign = 'center';
  ctx.textBaseline = 'middle';
  ctx.fillText(ch, 32, 34);
  return new Uint8Array(ctx.getImageData(0, 0, 64, 64).data);
}

export function createPagesRuntime({ api, runtime, canvas, isMobile }) {
  injectStyles();

  const layer = document.createElement('div');
  layer.id = 'web-pages-layer';
  document.body.appendChild(layer);

  const urlInput = document.createElement('input');
  urlInput.className = 'wp-page-input';
  urlInput.type = 'text';
  urlInput.inputMode = 'url';
  urlInput.enterKeyHint = 'go';
  urlInput.autocomplete = 'off';
  urlInput.autocapitalize = 'off';
  urlInput.autocorrect = 'off';
  urlInput.spellcheck = false;
  urlInput.maxLength = URL_MAX_LENGTH;
  urlInput.placeholder = 'example.com or demo.nsc';
  urlInput.ariaLabel = 'Page URL';
  urlInput.hidden = true;
  const formMessage = document.createElement('div');
  formMessage.className = 'sr-only';
  formMessage.setAttribute('role', 'status');
  urlInput.setAttribute('aria-describedby', 'add-page-message');
  const titleInput = urlInput.cloneNode();
  titleInput.inputMode = 'text';
  titleInput.enterKeyHint = 'done';
  titleInput.maxLength = TITLE_MAX_LENGTH;
  titleInput.placeholder = 'Page title';
  titleInput.ariaLabel = 'Page title';
  formMessage.id = 'add-page-message';
  layer.append(titleInput, urlInput, formMessage);

  const records = new Map();
  const surfaces = new Map();
  const deleting = new Set();
  let lastRevision = -1;
  let flushTimer = null;
  let aboutPose = { a: 0, e: 0, radius: 2050, open: true };
  let wasAddOpen = false;
  let saving = false;
  let editingPageId = null;
  let lastBlocked = false;
  let cmdCtrlHeld = false;

  const applyPointerPassThrough = () => {
    const mode = (lastBlocked || cmdCtrlHeld) ? 'none' : 'auto';
    for (const surf of surfaces.values()) surf.body.style.pointerEvents = mode;
  };
  const setCmdCtrl = next => {
    const held = Boolean(next);
    if (held !== cmdCtrlHeld) {
      cmdCtrlHeld = held;
      applyPointerPassThrough();
    }
  };
  window.addEventListener('keydown', e => setCmdCtrl(e.metaKey || e.ctrlKey), true);
  window.addEventListener('keyup', e => setCmdCtrl(e.metaKey || e.ctrlKey), true);
  window.addEventListener('blur', () => setCmdCtrl(false));
  window.addEventListener('pointermove', e => setCmdCtrl(e.metaKey || e.ctrlKey), true);
  window.addEventListener('pointerdown', e => setCmdCtrl(e.metaKey || e.ctrlKey), true);
  window.addEventListener('wheel', e => {
    if (!(e.metaKey || e.ctrlKey) || e.target === canvas || !layer.contains(e.target)) return;
    e.preventDefault();
    e.stopImmediatePropagation();
    canvas.dispatchEvent(new WheelEvent('wheel', {
      deltaX: e.deltaX,
      deltaY: e.deltaY,
      deltaMode: e.deltaMode,
      clientX: e.clientX,
      clientY: e.clientY,
      ctrlKey: e.ctrlKey,
      metaKey: e.metaKey,
      shiftKey: e.shiftKey,
      altKey: e.altKey,
      bubbles: false,
      cancelable: true,
    }));
  }, { capture: true, passive: false });

  const writeStr = value => runtime.writeString(value, true);
  const errorStrings = new Map();

  function showPageError(message, invalidInput = null) {
    if (!errorStrings.has(message)) errorStrings.set(message, writeStr(message));
    api.add_window_set_error(errorStrings.get(message));
    formMessage.textContent = message;
    for (const input of [titleInput, urlInput]) {
      input.setAttribute('aria-invalid', String(input === invalidInput));
    }
    if (invalidInput && !isMobile) invalidInput.focus({ preventScroll: true });
  }

  for (const input of [titleInput, urlInput]) {
    input.addEventListener('focus', () => {
      api.add_window_set_focused(input === urlInput && editingPageId !== null ? 4 : 1);
    });
    input.addEventListener('blur', () => api.add_window_set_focused(0));
    input.addEventListener('input', () => showPageError(''));
    input.addEventListener('keydown', e => {
      e.stopPropagation();
      if (e.isComposing || e.keyCode === 229) return;
      if (e.key === 'Enter') {
        e.preventDefault();
        if (!e.repeat) api.add_window_submit();
      } else if (e.key === 'Escape') {
        e.preventDefault();
        api.add_window_close();
      }
    });
  }

  function uploadIconRgba(pageId, rgba) {
    if (!rgba || rgba.byteLength !== 64 * 64 * 4 || !runtime.device?.queue) return;
    const handle = api.page_icon_texture_handle(pageId);
    const texRec = runtime.texture(handle);
    if (!texRec?.texture) return;
    runtime.device.queue.writeTexture(
      { texture: texRec.texture },
      rgba,
      { bytesPerRow: 64 * 4, rowsPerImage: 64 },
      [64, 64, 1],
    );
    api.page_set_icon_ready(pageId, 1);
  }

  function uploadPageTitle(rec) {
    const needsBrowserFont = /[^\x20-\x7e]/.test(rec.title);
    const handle = api.page_title_texture_handle(rec.id, Number(needsBrowserFont));
    if (!handle) return;
    const texture = runtime.texture(handle)?.texture;
    if (!texture) return;
    const width = 256;
    const height = 48;
    const image = document.createElement('canvas');
    image.width = width;
    image.height = height;
    const ctx = image.getContext('2d');
    ctx.font = '26px system-ui, sans-serif';
    ctx.fillStyle = '#fff';
    ctx.textBaseline = 'middle';
    const chars = [...rec.title];
    let text = rec.title;
    while (ctx.measureText(text).width > width - 8) {
      chars.pop();
      text = chars.join('') + '…';
    }
    const x = (width - ctx.measureText(text).width) / 2;
    ctx.fillText(text, x, height / 2);
    const rgba = ctx.getImageData(0, 0, width, height).data;
    runtime.device.queue.writeTexture({ texture }, rgba, { bytesPerRow: width * 4 }, [width, height, 1]);
  }

  async function ensureFavicon(rec) {
    if (rec.faviconBytes) {
      try {
        const decoded = await decodeImageBytes64(rec.faviconBytes);
        if (decoded?.rgba && records.get(rec.id) === rec) {
          uploadIconRgba(rec.id, decoded.rgba);
          return;
        }
      } catch {}
    }

    const mono = renderMonogram64(rec.title);
    if (records.get(rec.id) !== rec) return;
    uploadIconRgba(rec.id, mono);
    if (!rec.url || isRelativeUrl(rec.url) || isLocalHostname(new URL(rec.url).hostname)) return;

    let fetched = null;
    const ctrl = new AbortController();
    const timer = setTimeout(() => ctrl.abort(), 5000);
    try {
      const host = new URL(rec.url).hostname;
      const res = await fetch(`https://icon.horse/icon/${encodeURIComponent(host)}`, {
        mode: 'cors',
        signal: ctrl.signal,
      });
      if (res.ok) {
        const buf = await res.arrayBuffer();
        fetched = await decodeImageBytes64(buf);
      }
    } catch {
      // The monogram remains available when the favicon cannot be fetched.
    } finally {
      clearTimeout(timer);
    }

    if (fetched?.rgba && records.get(rec.id) === rec) {
      uploadIconRgba(rec.id, fetched.rgba);
      if (fetched.pngBytes) {
        rec.faviconBytes = fetched.pngBytes;
        await savePageFavicon(rec.id, rec.url, fetched.pngBytes);
      }
    }
  }

  function mountSurface(rec) {
    unmountSurface(rec.id);

    const frame = document.createElement('div');
    frame.className = 'wp-frame';
    frame.dataset.pageId = String(rec.id);
    frame.style.width = `${rec.width}px`;
    frame.style.height = `${rec.height}px`;

    const bar = document.createElement('div');
    bar.className = 'wp-bar';
    const titleSpan = document.createElement('span');
    titleSpan.className = 'wp-title';
    titleSpan.textContent = rec.title;
    const actions = document.createElement('div');
    actions.className = 'wp-actions';

    const reloadBtn = document.createElement('button');
    reloadBtn.className = 'wp-btn';
    reloadBtn.type = 'button';
    reloadBtn.title = 'Reload';
    reloadBtn.textContent = '↻';

    const editBtn = document.createElement('button');
    editBtn.className = 'wp-btn';
    editBtn.type = 'button';
    editBtn.title = 'Edit page';
    editBtn.textContent = 'Edit';
    editBtn.onclick = () => {
      if (saving || deleting.has(rec.id)) return;
      editingPageId = rec.id;
      api.edit_page_open(records.get(rec.id).kind);
    };

    const closeBtn = document.createElement('button');
    closeBtn.className = 'wp-btn';
    closeBtn.type = 'button';
    closeBtn.title = 'Close window';
    closeBtn.textContent = '×';
    closeBtn.onclick = () => api.page_close(rec.id);

    actions.appendChild(reloadBtn);
    if (rec.url) {
      actions.appendChild(externalPageLink(resolvePageUrl(rec.url), '↗', 'Open in new tab'));
      if (rec.httpFallback && rec.url.startsWith('https:')) {
        const fallback = new URL(rec.url);
        fallback.protocol = 'http:';
        actions.appendChild(externalPageLink(fallback.href, 'HTTP', 'Try HTTP in a new tab'));
      }
    }
    actions.append(editBtn, closeBtn);
    bar.append(titleSpan, actions);

    const body = document.createElement('div');
    body.className = 'wp-body';
    let dispose = null;
    if (rec.kind === KIND_NSC) {
      const cv = document.createElement('canvas');
      cv.className = 'wp-nsc-canvas';
      cv.tabIndex = 0;
      const logEl = document.createElement('pre');
      logEl.className = 'wp-nsc-log';
      logEl.hidden = true;
      const logBtn = document.createElement('button');
      logBtn.className = 'wp-btn';
      logBtn.type = 'button';
      logBtn.textContent = 'Log';
      logBtn.onclick = () => { logEl.hidden = !logEl.hidden; };
      actions.insertBefore(logBtn, editBtn);
      body.append(cv, logEl);

      let runner = null, raf = 0, alive = true, runToken = 0;
      const setLog = text => { logEl.textContent = text; logEl.scrollTop = logEl.scrollHeight; };
      const stop = () => {
        if (raf) { cancelAnimationFrame(raf); raf = 0; }
        if (runner) { runner.dispose(); runner = null; }
      };
      const tick = now => {
        if (!alive || !runner) return;
        if (runner.state === 'running') {
          runner.stepFrame(now * 0.001);
          if (runner.state === 'fault') { setLog(`${runner.consoleText}\n[fault] ${runner.error}`); logEl.hidden = false; }
          else if (runner.closeRequested) { api.page_close(rec.id); return; }
          raf = requestAnimationFrame(tick);
        }
      };
      const load = async () => {
        stop();
        const tok = ++runToken;
        setLog(`Fetching ${rec.url}...`);
        try {
          const [{ createNscRunner, isNscBytes }, res] = await Promise.all([
            loadNscVm(),
            fetch(resolvePageUrl(rec.url)),
          ]);
          if (!res.ok) throw new Error(`HTTP ${res.status}`);
          const buf = new Uint8Array(await res.arrayBuffer());
          if (!alive || tok !== runToken) return;
          if (!isNscBytes(buf)) throw new Error('Not a valid .nsc bytecode image');
          const r = cv.getBoundingClientRect();
          runner = createNscRunner(buf, {
            canvas: cv,
            width: Math.max(1, Math.round(r.width || rec.width)),
            height: Math.max(1, Math.round(r.height || rec.height - 34)),
            title: rec.title,
            onPrint: () => setLog(runner?.consoleText || ''),
            onTitle: t => { titleSpan.textContent = t; },
          });
          runner.resize(Math.max(1, Math.round(rec.width)), Math.max(1, Math.round(rec.height - 34)));
          const st = runner.start();
          setLog(runner.consoleText || (st === 'fault' ? `[fault] ${runner.error}` : ''));
          if (st === 'fault' || st === 'exited') logEl.hidden = false;
          if (st === 'running') raf = requestAnimationFrame(tick);
        } catch (err) {
          if (alive && tok === runToken) { setLog(`Error: ${err?.message || err}`); logEl.hidden = false; }
        }
      };
      const pt = ev => {
        const b = cv.getBoundingClientRect();
        return [(ev.clientX - b.left) * cv.width / Math.max(1, b.width), (ev.clientY - b.top) * cv.height / Math.max(1, b.height)];
      };
      cv.addEventListener('pointermove', e => { if (runner) { const [x, y] = pt(e); runner.setPointer(x, y, (e.buttons & 1) !== 0, false, false); } });
      cv.addEventListener('pointerdown', e => { cv.focus({ preventScroll: true }); if (runner) { const [x, y] = pt(e); runner.setPointer(x, y, e.button === 0, e.button === 0, false, e.button === 2, e.button === 2, false); } });
      cv.addEventListener('pointerup', e => { if (runner) { const [x, y] = pt(e); runner.setPointer(x, y, false, false, e.button === 0, false, false, e.button === 2); } });
      cv.addEventListener('wheel', e => { if (e.metaKey || e.ctrlKey) return; if (runner) { e.preventDefault(); runner.onWheel(-e.deltaX * 0.1, -e.deltaY * 0.1); } }, { passive: false });
      cv.addEventListener('keydown', e => { if (runner) { e.stopPropagation(); runner.onKey(e.keyCode, true, (e.shiftKey ? 1 : 0) | (e.ctrlKey ? 2 : 0) | (e.altKey ? 4 : 0) | (e.metaKey ? 8 : 0), e.key.length === 1 ? e.key : ''); } });
      cv.addEventListener('keyup', e => { if (runner) runner.onKey(e.keyCode, false, 0, ''); });
      reloadBtn.onclick = load;
      dispose = () => { alive = false; stop(); };
      void load();
    } else if (location.protocol === 'https:' && rec.url?.startsWith('http:')) {
      const message = document.createElement('div');
      message.className = 'wp-external';
      const label = document.createElement('span');
      label.textContent = 'This page uses HTTP.';
      message.append(label, externalPageLink(rec.url, 'Open in a new tab'));
      body.appendChild(message);
      reloadBtn.hidden = true;
    } else {
      const iframe = document.createElement('iframe');
      iframe.title = rec.title;
      iframe.referrerPolicy = 'no-referrer';
      let sandbox = 'allow-scripts allow-forms allow-popups';
      if (rec.kind === KIND_WEB) {
        if (new URL(rec.url).origin !== location.origin) {
          sandbox += ' allow-same-origin allow-popups-to-escape-sandbox';
        }
        iframe.allow = 'fullscreen; autoplay; clipboard-write';
      }
      iframe.setAttribute('sandbox', sandbox);
      const load = () => {
        if (rec.kind === KIND_WEB) {
          iframe.src = rec.url;
        } else {
          const snippet = rec.html || '';
          iframe.srcdoc = /<html[\s>]/i.test(snippet)
            ? snippet
            : `<!doctype html><html><body style="margin:0;height:100vh;overflow:auto;background:#0e1015">${snippet}</body></html>`;
        }
      };
      load();
      reloadBtn.onclick = load;
      body.appendChild(iframe);
    }
    frame.append(bar, body);
    layer.appendChild(frame);

    surfaces.set(rec.id, { frame, body, titleSpan, dispose });
  }

  function unmountSurface(pageId) {
    const existing = surfaces.get(pageId);
    if (existing) {
      existing.dispose?.();
      existing.frame.remove();
      surfaces.delete(pageId);
    }
  }

  function registerPage(rec, focus) {
    const hasPose = [rec.a, rec.e, rec.radius].every(Number.isFinite);
    const slot = api.page_upsert(
      rec.id,
      rec.kind,
      writeStr(rec.title),
      writeStr(rec.url || ''),
      rec.width,
      rec.height,
      Number(hasPose),
      rec.a ?? 0,
      rec.e ?? 0,
      rec.radius ?? 2050,
      Number(rec.open !== false),
      Number(focus),
    );
    if (slot < 0) return false;
    records.set(rec.id, rec);
    uploadPageTitle(rec);
    ensureFavicon(rec).catch(() => {});
    return true;
  }

  async function editSavedPage(rec, title, address) {
    const saved = await savePageDetails(rec.id, title, address);
    if (!saved) {
      showPageError('This page has been removed.');
      return false;
    }

    const updated = { ...rec, title: saved.title, updatedAt: saved.updatedAt, faviconBytes: saved.faviconBytes };
    if (rec.kind === KIND_WEB || rec.kind === KIND_NSC) {
      updated.url = saved.url;
      updated.kind = isNscUrl(saved.url) ? KIND_NSC : KIND_WEB;
      updated.httpFallback = saved.httpFallback;
    }
    records.set(rec.id, updated);
    api.page_update_details(rec.id, writeStr(updated.title), writeStr(updated.url || ''));
    uploadPageTitle(updated);
    if (updated.url !== rec.url || Boolean(updated.httpFallback) !== Boolean(rec.httpFallback)) {
      unmountSurface(rec.id);
    } else {
      const surface = surfaces.get(rec.id);
      if (surface) {
        surface.titleSpan.textContent = updated.title;
        const iframe = surface.body.querySelector('iframe');
        if (iframe) iframe.title = updated.title;
      }
    }
    if (!updated.faviconBytes) api.page_set_icon_ready(rec.id, 0);
    ensureFavicon(updated).catch(() => {});
    return true;
  }

  async function addPageByUrl(address) {
    const now = Date.now();
    const record = await insertPageRecord({
      kind: isNscUrl(address.url) ? KIND_NSC : KIND_WEB,
      title: deriveTitle(address.url),
      ...address,
      width: 820,
      height: 560,
      open: true,
      createdAt: now,
      updatedAt: now,
    }, api.saved_page_capacity());
    if (record) {
      if (registerPage(record, true)) return true;
      await deletePageRecord(record.id);
    }
    showPageError('Pages is full. Remove a saved page first.');
    return false;
  }

  async function submitPageForm() {
    if (saving) return;
    const editing = editingPageId !== null;
    const rec = records.get(editingPageId);
    if (editing && !rec) {
      showPageError('This page has been removed.');
      return;
    }
    const title = titleInput.value.trim();
    if (editing && !title) {
      showPageError('Enter a page title.', titleInput);
      return;
    }

    let address;
    if (rec?.kind !== KIND_HTML) {
      address = parsePageUrl(urlInput.value);
      if (!address) {
        showPageError('Enter a valid HTTP or HTTPS URL.', urlInput);
        return;
      }
      if (rec && urlInput.value.trim() === rec.url) {
        address.httpFallback = Boolean(rec.httpFallback);
      }
    }

    saving = true;
    titleInput.readOnly = true;
    urlInput.readOnly = true;
    api.add_window_set_saving(1);
    showPageError('');
    let saved = false;
    try {
      saved = editing ? await editSavedPage(rec, title, address) : await addPageByUrl(address);
    } catch {
      showPageError('Could not save the page. Try again.');
    } finally {
      saving = false;
      titleInput.readOnly = false;
      urlInput.readOnly = false;
      api.add_window_set_saving(0);
      if (saved) api.add_window_close();
    }
  }

  async function flushLayoutToDB() {
    flushTimer = null;
    const n = api.open_panel_count();
    let aboutOpen = false;
    const openMap = new Map();
    for (let i = 0; i < n; i++) {
      const pid = api.open_panel_page_id(i);
      const pose = {
        a: api.open_panel_a(i),
        e: api.open_panel_e(i),
        radius: api.open_panel_r(i),
      };
      if (pid === 0) {
        aboutOpen = true;
        aboutPose = { ...pose, open: true };
      } else {
        openMap.set(pid, pose);
      }
    }
    if (!aboutOpen) aboutPose = { ...aboutPose, open: false };

    const layouts = Array.from(records.keys(), id => ({
      id,
      ...openMap.get(id),
      open: openMap.has(id),
    }));
    await saveLayoutBatch(aboutPose, layouts);
  }

  function scheduleLayoutSave() {
    if (flushTimer) clearTimeout(flushTimer);
    flushTimer = setTimeout(() => {
      flushLayoutToDB().catch(err => console.warn('Could not save Pages layout:', err));
    }, 250);
  }

  function applyPageOrder(order) {
    let index = 1;
    const seen = new Set();
    for (const id of [...order, ...records.keys()]) {
      if (records.has(id) && !seen.has(id)) {
        api.launcher_place_page(id, index++);
        seen.add(id);
      }
    }
  }

  async function restoreFromDB() {
    const loaded = await loadAllPages();
    if (loaded.aboutLayout) {
      aboutPose = loaded.aboutLayout;
      api.page_set_about_pose(
        Number(aboutPose.a || 0),
        Number(aboutPose.e || 0),
        Number(aboutPose.radius || 2050),
        aboutPose.open === false ? 0 : 1,
      );
    }
    for (const rec of loaded.pages) {
      const kind = rec.kind === KIND_HTML ? KIND_HTML : rec.kind === KIND_NSC ? KIND_NSC : KIND_WEB;
      const url = kind === KIND_HTML ? '' : parsePageUrl(rec.url || '')?.url;
      if (kind !== KIND_HTML && !url) continue;
      if (!registerPage({
        ...rec,
        kind,
        url,
        title: rec.title || (url ? deriveTitle(url) : 'HTML Page'),
        width: Math.min(1280, Math.max(360, Number(rec.width) || 820)),
        height: Math.min(960, Math.max(300, Number(rec.height) || 560)),
      }, false)) break;
    }
    const hasNscPage = [...records.values()].some(r => r.kind === KIND_NSC || isNscUrl(r.url));
    if (!loaded.demoNscSeeded && !hasNscPage) {
      const now = Date.now();
      const baseDemo = {
        kind: KIND_NSC,
        title: 'NS Demo',
        url: 'assets/demo.nsc',
        httpFallback: false,
        width: 820,
        height: 600,
        open: false,
        createdAt: now,
        updatedAt: now,
      };
      let seeded = null;
      try {
        seeded = await insertPageRecord(baseDemo, api.saved_page_capacity());
        await markDemoNscSeeded();
      } catch {
        seeded = { ...baseDemo, id: 1 };
      }
      if (seeded) registerPage(seeded, false);
    }
    applyPageOrder(loaded.pageOrder);
    lastRevision = api.layout_revision();
  }

  async function removeSavedPage(id) {
    if (deleting.has(id)) return;
    deleting.add(id);
    try {
      await deletePageRecord(id);
      records.delete(id);
      unmountSurface(id);
      api.launcher_finish_removal(id, 1);
    } catch {
      api.launcher_finish_removal(id, 0);
      api.notify(writeStr('Could not remove the saved page.'));
    } finally {
      deleting.delete(id);
    }
  }

  async function reorderSavedPages(first, second) {
    try {
      const order = await swapPageOrder(first, second);
      if (order) {
        api.launcher_begin_swap_animation();
        applyPageOrder(order);
        api.launcher_finish_swap_animation(first, 1);
        return;
      }
    } catch {
      // Only apply the swap after the new order has been saved.
    }
    api.launcher_finish_swap_animation(first, 0);
    api.notify(writeStr('Could not save the page order.'));
  }

  function syncFrame() {
    const rect = canvas.getBoundingClientRect();
    const viewW = Math.max(rect.width, 1);
    const viewH = Math.max(rect.height, 1);
    const aspect = viewW / viewH;
    const tangent = Math.tan((api.render_fov?.() ?? api.camera_fov()) * 0.5);
    const panini = api.active_camera_d(tangent, aspect);
    const cam = {
      yaw: api.camera_yaw(),
      pitch: api.camera_pitch(),
      aspect,
      panini,
      scaleY: api.camera_panini_scale(tangent, aspect, panini),
      curve: api.curve_arc(),
    };
    const addOpen = api.add_window_open() === 1;

    if (addOpen) {
      const editing = editingPageId !== null;
      const rec = records.get(editingPageId);
      const editWeb = rec?.kind === KIND_WEB || rec?.kind === KIND_NSC;
      if (!wasAddOpen) {
        titleInput.value = rec?.title || '';
        urlInput.value = rec?.url || '';
        showPageError('');
      }
      const pose = { a: api.add_window_a(), e: api.add_window_e(), r: api.add_window_r() };
      positionField(titleInput, editing ? (editWeb ? EDIT_TITLE_FIELD : ADD_FIELD) : null);
      positionField(urlInput, editing ? (editWeb ? EDIT_URL_FIELD : null) : ADD_FIELD);
      if (!wasAddOpen && !isMobile) {
        const firstInput = editing ? titleInput : urlInput;
        if (!firstInput.hidden) firstInput.focus({ preventScroll: true });
      }
      if (api.take_add_submit() === 1) void submitPageForm();

      function positionField(input, field) {
        const projection = field && projectPanelQuad({ ...pose, w: field.w, h: field.h }, cam, viewW, viewH, field);
        input.hidden = !projection;
        if (projection) {
          input.style.transform = `translate3d(${rect.left}px,${rect.top}px,0) ${projection.matrix}`;
        }
      }
    } else if (wasAddOpen) {
      titleInput.hidden = true;
      urlInput.hidden = true;
      editingPageId = null;
      canvas.focus({ preventScroll: true });
    }
    wasAddOpen = addOpen;

    const delId = api.take_deleted_page_id();
    if (delId > 0) void removeSavedPage(delId);
    const movedId = api.take_launcher_moved_page_id();
    if (movedId > 0) void reorderSavedPages(movedId, api.launcher_swap_target_id());

    const rev = api.layout_revision();
    if (rev !== lastRevision) {
      lastRevision = rev;
      scheduleLayoutSave();
    }

    const introAlpha = api.intro_hud_alpha?.() ?? 1;
    if (introAlpha < 0.999) {
      layer.style.opacity = String(introAlpha);
    } else if (layer.style.opacity) {
      layer.style.opacity = '';
    }

    if (api.overlay_hidden() !== 0) {
      for (const { frame } of surfaces.values()) frame.style.display = 'none';
      return;
    }

    const blocked = api.overlay_blocked() !== 0;
    lastBlocked = blocked;
    const visibleIds = new Set();
    const n = api.open_panel_count();
    for (let i = 0; i < n; i++) {
      const pid = api.open_panel_page_id(i);
      if (pid === 0) continue;
      let surf = surfaces.get(pid);
      if (!surf && records.has(pid)) {
        mountSurface(records.get(pid));
        surf = surfaces.get(pid);
      }
      if (!surf) continue;

      const proj = projectPanelQuad(
        {
          a: api.open_panel_a(i),
          e: api.open_panel_e(i),
          r: api.open_panel_r(i),
          w: api.open_panel_w(i),
          h: api.open_panel_h(i),
        },
        cam,
        viewW,
        viewH,
      );
      if (!proj) continue;
      visibleIds.add(pid);
      surf.frame.style.display = 'flex';
      surf.frame.style.transform = `translate3d(${rect.left}px,${rect.top}px,0) ${proj.matrix}`;
      surf.frame.style.zIndex = String(Math.max(1, Math.round(10000 - proj.depth)));
      surf.body.style.pointerEvents = (blocked || cmdCtrlHeld) ? 'none' : 'auto';
    }
    for (const [pid, surf] of surfaces.entries()) {
      if (!visibleIds.has(pid)) surf.frame.style.display = 'none';
    }
  }

  return {
    restoreFromDB,
    syncFrame,
    get pageCount() {
      return records.size;
    },
  };
}
