// Browser-side instrumentation for a disposable dashboard target. The
// Nanoscript driver owns both processes, the test fixtures and the timeout.
import assert from "/assert.js";
const [endpoint, remote, downloads, capture] = await (await fetch("/options.json")).json();
const local = !remote, url = remote || "http://127.0.0.1:8787/";
const delay = ms => new Promise(resolve => setTimeout(resolve, ms));
const notes = [];
const report = value => fetch("/result", {method:"POST", body:JSON.stringify(value)});
const socket = new WebSocket(endpoint);
const pending = new Map(), errors = [], activity = [], assets = [];
const filenames = new Map(), completed = new Set();
let id = 0, sessionId, noGPU = false, nextDay = false, fault = "", exportsStarted = 0;
const policy = "default-src 'none'; script-src 'self' 'wasm-unsafe-eval'; style-src 'self'; img-src 'self'; connect-src 'self'; base-uri 'none'; frame-ancestors 'none'; form-action 'none'";
const encode = bytes => {
  let text = "";
  for (let i = 0; i < bytes.length; i += 16384) text += String.fromCharCode(...bytes.subarray(i, i+16384));
  return btoa(text);
};

// Load exactly the seven deployment files at the relay origin. Real API
// requests reach the running relay. Inject faults only at its response.
async function fixture({requestId, request, responseStatusCode}) {
  const u = new URL(request.url);
  const fulfill = (responseCode, body, headers) => send("Fetch.fulfillRequest", {
    requestId, responseCode, body, responseHeaders:Object.entries(headers).map(([name,value])=>({name,value}))
  });
  if (u.pathname !== "/v1/activity") {
    const path = u.pathname === "/" ? "/index.html" : u.pathname;
    const file = await fetch("/dashboard" + path);
    const body = encode(new Uint8Array(await file.arrayBuffer()));
    return fulfill(file.status, body, {"Content-Type":file.headers.get("content-type") || "text/plain", "Content-Security-Policy":policy});
  }
  if (!responseStatusCode) return send("Fetch.continueRequest", {requestId, interceptResponse:true});
  const respond = (text, code = 200) => fulfill(code, btoa(text), {"Content-Type":"application/json"});
  if (fault === "limited") return respond("", 429);
  if (fault === "invalid") return respond('{"now":1,"days":[');
  if (fault === "late") {
    fault = "";
    await delay(250);
    // The client can cancel the superseded request before we reply.
    try { return await respond('{"late":true}'); } catch (e) {
      if (!/Invalid InterceptionId|Invalid requestId/i.test(e.message)) throw e;
      return;
    }
  }
  if (fault !== "archive" && !nextDay) return send("Fetch.continueResponse", {requestId});
  const {body,base64Encoded} = await send("Fetch.getResponseBody", {requestId});
  const d = JSON.parse(base64Encoded ? atob(body) : body);
  if (fault === "archive") {
    d.storage = 2;
    d.days[0][1] = d.limit + 22;
  }
  if (nextDay) {
    d.days.unshift([d.days[0][0] + 1, 0, 0]);
    d.days.pop();
    if (!u.searchParams.has("day")) {
      d.day = d.days[0][0];
      d.count = 0;
      d.pages = d.page = 1;
      d.anchor = 0;
      d.rows = [];
      d.hours = d.hours.map(() => [0,0]);
    }
  }
  return respond(JSON.stringify(d));
}
socket.onmessage = ({data}) => {
  const {id, method, error, params, result} = JSON.parse(data);
  if (method === "Fetch.requestPaused") fixture(params).catch(error => errors.push(error.stack));
  if (method === "Browser.downloadWillBegin") {
    filenames.set(params.guid, params.suggestedFilename);
    if (params.suggestedFilename.endsWith(".csv")) exportsStarted++;
  }
  if (method === "Browser.downloadProgress" && params.state === "completed") completed.add(filenames.get(params.guid));
  if (method === "Network.responseReceived") {
    const {response, requestId} = params;
    const u = new URL(response.url);
    if (u.pathname === "/v1/activity") activity.push({requestId, query: u.searchParams, status: response.status});
    else assets.push([u.pathname, response.mimeType]);
  }
  if (method === "Runtime.exceptionThrown") errors.push(params.exceptionDetails);
  if (method === "Runtime.consoleAPICalled" && params.type === "error" && !noGPU) {
    errors.push(params.args.map(a => a.value ?? a.description));
  }
  if (method === "Log.entryAdded" && params.entry.level === "error" &&
      !(local && params.entry.text.includes("429") && params.entry.url?.includes("/v1/activity?"))) errors.push(params.entry.text);
  if (!pending.has(id)) return;
  const cb = pending.get(id);
  pending.delete(id);
  error ? cb.reject(Error(error.message)) : cb.resolve(result);
};
function send(method, params = {}) {
  return new Promise((resolve, reject) => {
    const key = ++id;
    const timeout = setTimeout(() => reject(Error("CDP timeout " + method)), 10000);
    pending.set(key, {resolve: x => { clearTimeout(timeout); resolve(x); },
      reject: x => { clearTimeout(timeout); reject(x); }});
    socket.send(JSON.stringify({id: key, method, params, sessionId}));
  });
}
async function evaluate(expression) {
  const out = await send("Runtime.evaluate", {expression, awaitPromise: true, returnByValue: true});
  if (out.exceptionDetails) throw Error(JSON.stringify(out.exceptionDetails));
  return out.result.value;
}
const date = d => new Date(d * 86400000).toISOString().slice(0, 10);
const stamp = t => new Date(t * 1000).toISOString().slice(11, 19);
const tag = id => id ? id.toString(36).toUpperCase().padStart(6, "0") : "—";
const zh = ["", "服务启动", "创建房间", "加入房间", "恢复连接", "连接中断", "离开房间", "会话超时",
  "分配 TURN", "游戏中继", "TURN 转发", "房间不存在", "容量已满", "凭证校验失败", "限流丢弃", "信令汇总",
  "升级前累计", "目标不在线", "目标不匹配", "STUN 响应", "正常停机", "TURN 无会话"];
const channel = (r, cn) => (r[1] === 16 ? [cn ? "信令" : "Signaling", "UDP / WS", "—", "TURN"] : ["—", "UDP", "WebSocket", "TURN"])[r[2]];
const frames = () => evaluate("new Promise(r => requestAnimationFrame(() => requestAnimationFrame(() => r(true))))");
async function until(test) {
  for (let i = 0; i < 125; i++) {
    if (errors.length) throw Error(JSON.stringify(errors).slice(0, 1000));
    if (await test()) return;
    await delay(80);
  }
  throw Error("Timeout " + test + " " + await evaluate("JSON.stringify([document.body.dataset,window.shot?.slice(0,12)])"));
}
const en = ["", "Service started", "Room created", "Joined room", "Reconnected", "Disconnected", "Left room",
  "Timed out", "TURN allocated", "Game relay", "TURN traffic", "No such room", "Capacity full", "Auth failed",
  "Rate limited", "Signaling", "Prior total", "Peer offline", "Peer mismatch", "STUN reply", "Shut down", "No TURN session"];

// Observe the actual Wasm -> ui command stream in the test process. The
// deployed page needs no test API, DOM shadow of the UI or JS event logic.
function observe() {
  // Advance the polling clock through the runtime frame loop. Calling
  // wasm.frame by itself would leave a WebGPU command buffer unsubmitted.
  window.jump = 0;
  const raf = requestAnimationFrame;
  window.requestAnimationFrame = f => raf(t => f(t + jump));
  window.contexts = [];
  window.submits = 0;
  window.shot = [];
  const context = HTMLCanvasElement.prototype.getContext;
  HTMLCanvasElement.prototype.getContext = function (type, ...args) {
    contexts.push(type);
    return context.call(this, type, ...args);
  };
  if (globalThis.GPUQueue) {
    const submit = GPUQueue.prototype.submit;
    GPUQueue.prototype.submit = function (...args) { submits++; return submit.apply(this, args); };
  }
  const instantiate = WebAssembly.instantiate;
  WebAssembly.instantiate = async (module, imports) => {
    let commands = [];
    const decoder = new TextDecoder();
    function text(p) {
      const m = new DataView(wasm.memory.buffer);
      return decoder.decode(new Uint8Array(m.buffer, m.getUint32(p, true), m.getUint32(p + 4, true)));
    }
    const on = (name, read) => {
      const draw = imports.ui[name];
      imports.ui[name] = (...args) => { read(...args); return draw(...args); };
    };
    on("ui_draw_text", (_, x, y, p, px) => commands.push({label:text(p), x, y:y + px * 0.56, px}));
    on("ui_draw_text_wrapped", (_, x, y, width, p) => commands.push({label:text(p), x, y}));
    on("ui_atlas_draw_region", (_, atlas, x, y, width, h, sx, sy, sw, sh) => {
      commands.push({icon: sx / sw + 8 * sy / sh, x:x + width / 2, y:y + h / 2, width});
    });
    on("ui_fill_rect", (_, x, y, w, h) => {
      if (w === 13 && h === 13) commands.push({checked:true, x, y});
    });
    on("ui_stroke_round_rect", (_, x, y, width, h, radius, weight, rgba) => {
      if ((rgba >>> 0) === 0xffeeeeee) commands.push({focus:true, x, y, width, h});
    });
    on("ui_flush", () => { window.shot = commands; commands = []; });
    const instance = await instantiate(module, imports);
    window.wasm = instance.exports;
    return instance;
  };
}

const snapshot = () => evaluate("shot");
const labels = async () => (await snapshot()).map(c => c.label).filter(Boolean);
const has = async text => (await labels()).includes(text);
const icon = (code, index = 0) => async () => (await snapshot()).filter(c => c.icon === code && c.width === 18)[index];
const refresh = icon(10), prevDay = icon(36), tomorrow = icon(37), prev = icon(36, 1), next = icon(37, 1);

async function point(target) {
  if (typeof target === "function") {
    const p = await target();
    assert(p, "missing icon");
    return {x:p.x, y:p.y};
  }
  if (target.x !== undefined) return target;
  const command = (await snapshot()).findLast(c => c.label && (typeof target === "string" ?
    c.label === target : target.test(c.label)));
  assert(command, "missing " + target + " among " + (await labels()).slice(-30));
  return {x:command.x + 4, y:command.y};
}
async function touch(points) {
  await send("Emulation.setTouchEmulationEnabled", {enabled: true});
  for (const [i, p] of points.entries()) {
    await send("Input.dispatchTouchEvent", {type: i ? "touchMove" : "touchStart", touchPoints: [p]});
    await frames();
  }
  await send("Input.dispatchTouchEvent", {type: "touchEnd", touchPoints: []});
  await send("Emulation.setTouchEmulationEnabled", {enabled: false});
}
async function mouse(type, pos, buttons = 0) {
  await send("Input.dispatchMouseEvent", {type, ...pos, button:"left", buttons, clickCount:1});
}
async function tap(target, finger = false) {
  const pos = await point(target);
  if (finger) await touch([pos]);
  else {
    await mouse("mouseMoved", pos);
    await mouse("mousePressed", pos, 1);
    await mouse("mouseReleased", pos);
  }
  await frames();
  await frames();
}
async function key(name, modifiers = 0) {
  for (const type of ["keyDown", "keyUp"]) await send("Input.dispatchKeyEvent", {type, key:name, modifiers});
  await frames();
}
async function wheel(deltaY, x, y) {
  await send("Input.dispatchMouseEvent", {type:"mouseWheel",x,y,deltaX:0,deltaY});
  await frames();
  await frames();
}
async function viewport(width, height, scale = 1) {
  await send("Emulation.setDeviceMetricsOverride", {width, height, deviceScaleFactor: scale, mobile: width < 600});
  await frames();
  await frames();
  assert.deepEqual(await evaluate(`(() => {
    const canvas = document.querySelector("canvas");
    return [[...document.body.children].map(n=>n.tagName), contexts, canvas.width, canvas.height,
      innerWidth, document.documentElement.scrollHeight, scrollY, document.activeElement === canvas];
  })()`), [["CANVAS"],["webgpu"],width * Math.min(2, scale),height * Math.min(2, scale),width,height,0,true]);
  for (const c of await snapshot()) {
    assert(c.x >= -1 && c.x < width, JSON.stringify(c));
    if (c.label) assert(!c.label.includes("undefined"), c.label);
  }
}
async function screenshot(name) {
  if (!capture) return;
  const filename = name + ".png";
  const snap = await send("Page.captureScreenshot", {format:"png"});
  await evaluate(`(() => {
    const bytes = Uint8Array.from(atob("${snap.data}"), ch => ch.charCodeAt(0));
    const a = document.createElement("a");
    a.href = URL.createObjectURL(new Blob([bytes], {type:"image/png"}));
    a.download = "${filename}";
    a.click();
  })()`);
  await until(() => completed.has(filename));
}

async function page(after, expectError = false) {
  await until(async () => activity.length > after && await has(expectError ? "Offline" : "Online"));
  await frames();
  if (expectError) return;
  const record = activity.at(-1);
  assert.equal(record.status, 200);
  const {body} = await send("Network.getResponseBody", {requestId:record.requestId});
  const data = JSON.parse(body), scene = await snapshot(), all = scene.map(c => c.label).filter(Boolean);
  assert(all.includes(date(data.day)) && all.includes(stamp(data.now) + " UTC"), all.slice(0, 15));
  assert(all.includes(data.page + " / " + data.pages), all.slice(-8));
  assert(all.includes(data.count.toLocaleString("en-US") + (data.count === 1 ? " event" : " events")));
  assert.equal(all.some(s => s.startsWith("No events") || s.startsWith("No matching")), !data.rows.length);
  assert(all.some(s => s.startsWith(["In memory only", "Compressed archive", "Archive error"][data.storage])));
  const rows = scene.filter(c => /^\d\d:\d\d:\d\d$/.test(c.label) && c.x < 220);
  assert.equal(rows.length, data.rows.length);
  for (const [i, r] of data.rows.entries()) {
    const cells = scene.filter(c => c.label && Math.abs(c.y - rows[i].y) < 0.1).map(c => c.label);
    assert.deepEqual(cells.slice(0, 5), [stamp(r[0]), en[r[1]], channel(r), tag(r[3]), tag(r[4])]);
  }
  const total = data.hours.flat().reduce((a, b) => a + b, 0);
  const unit = total ? Math.min(5, Math.floor(Math.log2(total) / 10)) : 0;
  const start = all.indexOf("Daily traffic");
  assert.deepEqual(all.slice(start+1,start+3), [String(Math.round(total * 100 / 1024**unit)/100), ["B","KiB","MiB","GiB","TiB","PiB"][unit]]);
  return data;
}
async function action(doIt, expectError = false) {
  if (!local) await delay(550);
  const before = activity.length;
  await doIt();
  return page(before, expectError);
}
const click = (target, finger = false) => action(() => tap(target, finger));
async function select(control, choice) {
  await tap(control);
  return click(choice);
}
async function csv(data, cn = false) {
  await tap(cn ? "导出本页" : "Export CSV");
  const filename = `ns_relay-` + date(data.day) + "-p" + data.page + ".csv";
  await until(() => completed.has(filename));
  const expected = ["\uFEFFutc,event,transport,room_tag,session_tag,session_seconds,count,bytes"];
  for (const r of data.rows) expected.push([date(data.day) + "T" + stamp(r[0]) + "Z", (cn ? zh : en)[r[1]], channel(r, cn),
    tag(r[3]), tag(r[4]), r[7], r[6], r[5]].join(","));
  const response = await fetch("/downloads/" + filename);
  assert(response.ok);
  const actual = new TextDecoder("utf-8", {ignoreBOM:true}).decode(await response.arrayBuffer());
  assert.equal(actual, expected.join("\r\n"));
}

async function measure() {
  const samples = await evaluate(`new Promise(resolve => {
    const canvas = document.querySelector("canvas"), read = () => [wasm.__ns_alloc(0), wasm.memory.buffer.byteLength];
    let samples=[], start = submits;
    function tick() {
      const n = submits - start;
      if (n === 4 || n === 154) samples.push(read());
      if (n >= 154) return resolve(samples);
      canvas.dispatchEvent(new PointerEvent("pointermove", {pointerType:"mouse",clientX:30+n,clientY:84}));
      requestAnimationFrame(tick);
    }
    tick();
  })`);
  assert.equal(samples.length, 2);
  assert.deepEqual(samples[0], samples[1], "redraw retained WASM temporaries");
  notes.push("150 WebGPU repaints, stable WASM heap and memory", ...samples[1]);
  if (local) {
    for (let i = 0; i < 6; ++i) await click(refresh);
    assert.equal(await evaluate("wasm.__ns_alloc(0)"), samples[1][0], "poll retained response memory");
  }
}

async function interactions(first) {
  const before = activity.length;
  assert((await snapshot()).some(c => c.checked));
  await key("Tab");
  assert((await snapshot()).some(c => c.focus && c.width > 110));
  await key("Enter");
  assert(!(await snapshot()).some(c => c.checked));
  await key("Tab");
  await key("Tab");
  await key(" ");
  await frames();
  assert(await has("实时概览") && await has("EN"));
  await screenshot("zh");
  await csv(first, true);
  await tap("EN", true);
  assert(await has("Overview") && await has("中文"));
  await key("Tab", 8);
  assert((await snapshot()).some(c => c.focus && c.width === 35));
  await viewport(390, 844);
  await screenshot(390);
  await tap("中文", true);
  assert(await has("流量与记录"));
  await screenshot("zh390");
  await tap("EN", true);
  await viewport(320, 770, 2);
  await screenshot(320);
  await touch([{x:60,y:590},{x:60,y:450},{x:60,y:220}]);
  // Session rows are twice as high as summaries. One swipe should move
  // the view, while End must reach the footer for either kind of data.
  await until(async () => !(await has("Activity")));
  assert(!await has("All traffic"), "pan starting on picker opened a menu");
  assert.equal(await evaluate("scrollY"), 0);
  await key("Home");
  assert(await has("Overview"));
  await key("PageDown");
  assert(!await has("Overview"));
  await key("End");
  assert(await has("Reading the log"));
  await key("Home");
  await viewport(1280, 720);
  await tap(date(first.day));
  const yesterday = first.days[1][1];
  assert(await has(date(first.day-1) + "  ·  " + yesterday.toLocaleString("en-US") + (yesterday === 1 ? " row" : " rows")));
  await wheel(900,1100,465);
  assert((await labels()).some(t => t.startsWith(date(first.day-29))));
  assert(await has("Overview"), "menu wheel leaked to page");
  await screenshot("calendar");
  await tap(refresh);
  assert(!(await labels()).some(t => / rows?$/.test(t)), "outside press did not dismiss");
  assert.equal(activity.length, before, "pointer or keyboard event leaked through popup");
  await tap("All events");
  await key("End");
  assert(await has(en.at(-1)));
  await key("Home");
  assert(await has("All traffic"));
  await key("Escape");
  assert(!await has("All traffic"));
  await wheel(240,500,650);
  assert(!await has("Overview"));
  await wheel(-500,500,400);
  assert(await has("Overview"));
  await mouse("mousePressed",{x:1275,y:200},1);
  await mouse("mouseMoved",{x:1275,y:684},1);
  await mouse("mouseReleased",{x:1275,y:684});
  await frames();
  assert(await has("Reading the log"));
  await key("Home");
  await viewport(1280, 1200);
}

try {
  if (socket.readyState !== WebSocket.OPEN) await new Promise((resolve,reject) => {
    socket.onopen = resolve;
    socket.onerror = () => reject(Error("Dashboard debugger failed to open"));
  });
  await send("Browser.setDownloadBehavior", {behavior:"allow", downloadPath:downloads, eventsEnabled:true});
  const {targetId} = await send("Target.createTarget", {url:"about:blank"});
  ({sessionId} = await send("Target.attachToTarget", {targetId, flatten:true}));
  for (const domain of ["Page", "Network", "Runtime", "Log"]) await send(domain + ".enable");
  await send("Page.addScriptToEvaluateOnNewDocument", {source:"(" + observe.toString() + ")()"});
  await send("Emulation.setDeviceMetricsOverride", {width:1440, height:1100, deviceScaleFactor:1, mobile:false});
  if (local) await send("Fetch.enable", {patterns:[{urlPattern:url + "*"}]});
  await send("Page.navigate", {url});
  let first = await page(0);
  const advance = () => evaluate("jump += 16000");
  if (local) first = await action(advance);
  const bytes = first.hours.flat().reduce((x, y) => x + y, 0);
  notes.push("Dashboard", date(first.day), first.count, "events,", bytes, "bytes");
  assert(first.count > 10 && bytes > 0, "run the mesh browser test first");
  assert(assets.some(([p,t]) => p === "/relay_dashboard.wasm" && t === "application/wasm"));
  assert(assets.some(([p]) => p === "/ns-wasm.js"));
  assert.equal(assets.filter(([p]) => p.endsWith(".nsfont")).length, 2);
  assert(!assets.some(([p]) => p === "/dashboard.js" || p === "/style.css"));
  assert(await evaluate("submits > 0 && document.documentElement.lang === 'en' && !document.body.dataset.loading"));
  await viewport(1440,1100);
  await screenshot(1440);
  await interactions(first);
  notes.push("Single canvas, WebGPU, language, touch, keyboard, menu dismissal and scrolling passed");
  const second = await click(next, true);
  assert.equal(second.page, 2);
  assert.equal(+activity.at(-1).query.get("anchor"), first.anchor);
  assert.equal(+activity.at(-1).query.get("day"), first.day);
  assert(await has("Snapshot") && !await has("Auto refresh 15s"));
  assert.equal((await click(prev)).page, 1);
  await viewport(1280, 2700);
  assert.equal((await select("10 / page", "25 / page")).size, 25);
  assert.equal((await select("25 / page", "50 / page")).size, 50);
  await measure();
  const ordered = await select("Newest first", "Largest first");
  assert(ordered.rows.every((r,i,a) => !i || r[5] <= a[i-1][5]));
  const large = await select("All sizes", "1 KiB+");
  assert(large.rows.length > 0 && large.rows.every(r => r[5] >= 1024));
  const forwarded = await select("All events", "All traffic");
  assert(forwarded.rows.every(r => [9, 10].includes(r[1])));
  const chosen = forwarded.rows.find(r => r[3]);
  assert(chosen);
  const room = await click(tag(chosen[3]));
  assert(room.rows.length > 0 && room.rows.every(r => r[3] === chosen[3]));
  await csv(room);
  const count = activity.length;
  await tap("中文");
  assert(await has("全部转发") && await has("房间 " + tag(chosen[3])));
  await tap("EN");
  assert.equal(activity.length, count);
  await click("Room " + tag(chosen[3]));
  await click("Reset");
  const hr = Math.floor(chosen[0] / 3600);
  const bar = {x:56 + 282 + (1168-304) * (hr + 0.5)/24, y:390};
  await mouse("mouseMoved",bar);
  await frames();
  assert((await labels()).some(s => s.startsWith(String(hr).padStart(2,"0") + ":00 · ")));
  const hourly = await click(bar);
  assert(hourly.rows.length > 0 && hourly.rows.every(r => Math.floor(r[0]/3600) === hr));
  await click(/:00 – /);
  await tap("All events");
  await key("Home");
  await key("PageDown");
  for (let i = 0; i < 3; i++) await key("ArrowDown");
  const events = await action(() => key("Enter"));
  assert(events.rows.length && events.rows.every(r => r[1] === 9));
  await click("Reset");
  assert.equal((await click(prevDay)).day, first.day - 1);
  await tap(date(first.day - 1));
  await key("End");
  assert.equal((await action(() => key("Enter"))).day, first.days[0][0] - 29);
  assert(await has("Snapshot"));
  const atLimit = activity.length;
  await tap(prevDay);
  assert.equal(activity.length, atLimit);
  await click(tomorrow);
  assert.equal((await click("Today")).day, first.days[0][0]);
  await tap("Reading the log");
  assert((await labels()).some(s => s.includes("credentials")));
  await tap("Reading the log");
  assert(!(await labels()).some(s => s.includes("credentials")));
  notes.push("Paging, sorting, filters, room, hour, calendar, help and exact CSV exports passed");
  if (local) {
    const previous = activity.length;
    await advance();
    await frames();
    assert.equal(activity.length, previous, "automatic refresh was disabled");
    fault = "late";
    await tap(refresh);
    await until(() => !fault);
    await select("Newest first", "Largest first");
    await delay(280);
    assert(await has("Online") && await has("Largest first"));
    await click("Reset");
    fault = "limited";
    await action(() => tap(refresh), true);
    assert((await labels()).some(s => s.includes("Too many requests")));
    {
      const before = exportsStarted;
      await tap("Export CSV");
      assert.equal(exportsStarted, before);
    }
    fault = "invalid";
    await action(() => tap(refresh), true);
    assert(await has("Could not load data. Try refreshing.") && await has("Could not load events"));
    fault = "archive";
    await click(refresh);
    assert((await labels()).some(s => s.startsWith("Only the latest 4,096")));
    fault = "";
    await click(refresh);
    assert(!(await labels()).some(s => s.startsWith("Only the latest")));
    nextDay = true;
    const n = activity.length;
    await send("Page.reload", {ignoreCache:true});
    const last = await page(n + 1);
    assert.equal(last.day, first.day);
    assert(await has("No activity today. Showing the last active day."));
    const quiet = await click("Today");
    assert.equal(quiet.day, first.day + 1);
    assert(await has("No events for this day"));
    {
      const before = exportsStarted;
      await tap("Export CSV");
      assert.equal(exportsStarted, before);
    }
    noGPU = true;
    await send("Page.addScriptToEvaluateOnNewDocument", {source:"Object.defineProperty(navigator,'gpu',{value:undefined})"});
    await send("Page.reload", {ignoreCache:true});
    await until(() => evaluate("document.body?.dataset.loading?.includes('WebGPU')"));
    assert.deepEqual(await evaluate("[contexts,submits,document.body.children.length]"), [[],0,1]);
    notes.push("Late, malformed, rate-limited and empty responses, retention limits and missing WebGPU passed");
  }
  assert.deepEqual(errors, []);
  await report({passed:true, notes});
} catch (error) {
  await screenshot("failed").catch(() => {});
  await report({error:String(error), stack:error.stack, errors, notes});
} finally {
  socket.close();
}
