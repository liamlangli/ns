// Called after the eight-peer test. Pass an HTTPS origin to exercise the
// deployed dashboard instead of serving the same files on loopback.
import assert from "node:assert/strict";
import {spawn} from "node:child_process";
import {once} from "node:events";
import {mkdtempSync, readFileSync, readdirSync, rmSync, writeFileSync} from "node:fs";
import {createServer} from "node:http";
import {tmpdir} from "node:os";
import {join} from "node:path";
import {setTimeout as delay} from "node:timers/promises";

let url = process.argv[2], local, nextDay = false, fault = "";
if (!url) {
  const types = new Map([["/index.html", "text/html; charset=utf-8"], ["/favicon.svg", "image/svg+xml"],
    ["/ns-wasm.js", "application/javascript; charset=utf-8"], ["/assets/page.css", "text/css"],
    ["/relay_dashboard.wasm", "application/wasm"]]);
  local = createServer(async (req, res) => {
    if (req.url.startsWith("/v1/activity?")) {
      try {
        if (fault === "limited") return res.writeHead(429).end();
        if (fault === "invalid") return res.end('{"now": 1, "days": [');
        if (fault === "late") {
          fault = "";
          await delay(250);
          return res.end('{"late":true}');
        }
        const upstream = await fetch("http://127.0.0.1:8787" + req.url);
        res.writeHead(upstream.status, {"Content-Type": "application/json"});
        if (fault === "archive") {
          const d = await upstream.json();
          d.storage = 2;
          d.days[0][1] = d.limit + 22;
          return res.end(JSON.stringify(d));
        }
        if (nextDay) {
          const d = await upstream.json();
          d.days.unshift([d.days[0][0] + 1, 0, 0]);
          d.days.pop();
          if (!new URL(req.url, url).searchParams.has("day")) {
            d.day = d.days[0][0];
            d.count = 0;
            d.pages = d.page = 1;
            d.anchor = 0;
            d.rows = [];
            d.hours = d.hours.map(() => [0, 0]);
          }
          return res.end(JSON.stringify(d));
        }
        return res.end(await upstream.text());
      } catch { return res.destroy(); }
    }
    const path = req.url === "/" ? "/index.html" : req.url;
    if (!types.has(path)) return res.writeHead(404).end();
    res.setHeader("Content-Security-Policy", "default-src 'none'; script-src 'self' 'wasm-unsafe-eval'; style-src 'self'; img-src 'self'; connect-src 'self'; base-uri 'none'; frame-ancestors 'none'; form-action 'none'");
    res.setHeader("Content-Type", types.get(path));
    res.end(readFileSync("nscode/ns_relay/dashboard/bin" + path));
  });
  local.listen(0, "127.0.0.1");
  await once(local, "listening");
  url = "http://127.0.0.1:" + local.address().port + "/";
}
const chrome = process.env.CHROME || (process.platform === "darwin" ?
  "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome" : "chromium");
const profile = mkdtempSync(join(tmpdir(), "ns-dashboard-"));
const browser = spawn(chrome, ["--headless", "--no-first-run", "--no-default-browser-check",
  "--disable-background-networking", "--remote-debugging-pipe", "--user-data-dir=" + profile],
  {stdio: ["ignore", "ignore", "ignore", "pipe", "pipe"]});
const pending = new Map(), errors = [], activity = [], assets = [];
let buffer = "", id = 0, sessionId;
browser.stdio[4].setEncoding("utf8");
browser.stdio[4].on("data", part => {
  const frames = (buffer + part).split("\0");
  buffer = frames.pop();
  for (const frame of frames) {
    const {id, method, error, params, result} = JSON.parse(frame);
    if (method === "Network.responseReceived") {
      const {response, requestId} = params;
      const u = new URL(response.url);
      if (u.pathname === "/v1/activity") activity.push({requestId, query: u.searchParams, status: response.status});
      else assets.push([u.pathname, response.mimeType]);
    }
    if (method === "Runtime.exceptionThrown") errors.push(params.exceptionDetails);
    if (method === "Log.entryAdded" && params.entry.level === "error" &&
        !(local && params.entry.text.includes("429") && params.entry.url?.includes("/v1/activity?"))) errors.push(params.entry.text);
    if (!pending.has(id)) continue;
    const cb = pending.get(id);
    pending.delete(id);
    error ? cb.reject(Error(error.message)) : cb.resolve(result);
  }
});
function send(method, params = {}) {
  return new Promise((resolve, reject) => {
    const key = ++id;
    const timeout = setTimeout(() => reject(Error("CDP timeout " + method)), 10000);
    pending.set(key, {resolve: x => { clearTimeout(timeout); resolve(x); },
      reject: x => { clearTimeout(timeout); reject(x); }});
    browser.stdio[3].write(JSON.stringify({id: key, method, params, sessionId}) + "\0");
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
const names = ["", "服务启动", "创建房间", "加入房间", "恢复连接", "连接中断", "离开房间", "会话超时",
  "分配 TURN", "游戏中继", "TURN 转发", "房间不存在", "容量已满", "凭证校验失败", "限流丢弃", "信令汇总",
  "升级前累计", "目标不在线", "目标不匹配", "STUN 响应", "正常停机", "TURN 无会话"];
const channel = r => (r[1] === 16 ? ["信令", "UDP / WS", "—", "TURN"] : ["—", "UDP", "WebSocket", "TURN"])[r[2]];
const frames = () => evaluate("new Promise(r => requestAnimationFrame(() => requestAnimationFrame(() => r(true))))");
async function until(test) {
  for (let i = 0; i < 125; i++) {
    if (errors.length) throw Error(JSON.stringify(errors).slice(0, 1000));
    if (await test()) return;
    await delay(80);
  }
  throw Error("Timeout waiting for " + test + " " + await evaluate("document.body.innerText.slice(0,180)"));
}
async function page(after, expectError = false) {
  const status = expectError ? "连接异常" : "服务在线";
  await until(async () => activity.length > after && await evaluate(`el("status")?.textContent === "${status}"`));
  await frames();
  if (expectError) return;
  const record = activity.at(-1);
  assert.equal(record.status, 200);
  const {body} = await send("Network.getResponseBody", {requestId: record.requestId});
  const data = JSON.parse(body);
  const actual = await evaluate(`({
    day: el("day").selectedOptions[0].text,
    rows: Array.from(document.querySelectorAll("p[id^='row-']"), e => e.textContent),
    page: el("page").textContent, count: el("count").textContent, total: el("total").textContent,
    clock: el("clock").textContent, storage: el("storage").textContent, empty: !!el("empty"),
    selected: document.querySelectorAll("button[id^='hour-'][aria-pressed='true']").length,
  })`);
  assert.equal(actual.day, date(data.day));
  assert.equal(actual.clock, stamp(data.now) + " UTC");
  assert.equal(actual.page, data.page + " / " + data.pages);
  assert.equal(actual.count, "共 " + data.count.toLocaleString("en-US") + " 条");
  assert.equal(actual.empty, !data.rows.length);
  assert.equal(actual.rows.length, data.rows.length);
  assert.equal(actual.selected, +record.query.get("hour") ? 1 : 0);
  const total = data.hours.flat().reduce((a, b) => a + b, 0);
  assert(actual.total.endsWith(total.toLocaleString("en-US") + " B"));
  assert(actual.storage.startsWith(["仅内存记录", "当日压缩归档", "归档异常"][data.storage]));
  data.rows.forEach((r, i) => {
    const prefix = [stamp(r[0]) + " UTC", names[r[1]], channel(r), "房间 " + tag(r[3]), "会话 " + tag(r[4])].join(" · ");
    assert(actual.rows[i].startsWith(prefix) && actual.rows[i].endsWith(`(${r[5]} B)`), actual.rows[i]);
  });
  return data;
}
async function action(expression, expectError = false) {
  if (!local) await delay(550);
  const before = activity.length;
  await evaluate(expression);
  return page(before, expectError);
}
const click = key => action(`el("${key}").click()`);
const select = (key, index) => action(`el("${key}").selectedIndex=${index}; el("${key}").dispatchEvent(new Event("change"))`);
async function viewport(width, height, scale = 1) {
  await send("Emulation.setDeviceMetricsOverride", {width, height, deviceScaleFactor: scale, mobile: width < 600});
  await frames();
  await frames();
  assert.equal(await evaluate("innerWidth"), width);
  assert(await evaluate("document.documentElement.scrollWidth <= document.documentElement.clientWidth"));
  assert.deepEqual(await evaluate(`Array.from(document.querySelectorAll("select,button")).filter(e => {
    const r = e.getBoundingClientRect();
    return r.left < 0 || r.right > innerWidth + 1 || r.width < 1 || r.height < 1;
  }).map(x => x.id)`), []);
  assert.equal(await evaluate('el("ns-canvas").width'), Math.round(await evaluate('el("ns-canvas").clientWidth') * Math.min(2, scale)));
  if (process.env.NS_SCREENSHOT_DIR) {
    const snap = await send("Page.captureScreenshot", {format: "png"});
    writeFileSync(join(process.env.NS_SCREENSHOT_DIR, width + ".png"), Buffer.from(snap.data, "base64"));
  }
}
async function point(key) {
  await evaluate(`el("${key}").scrollIntoView({block:"center"})`);
  await frames();
  return evaluate(`(() => {
    const b = el("${key}").getBoundingClientRect();
    const x = b.x + b.width/2, y = b.y + b.height/2;
    if (document.elementFromPoint(x,y)?.id !== "${key}") throw Error("Hit region ${key}");
    return {x,y};
  })()`);
}
async function pointerClick(key, touch = false) {
  if (!local) await delay(550);
  const pos = await point(key), before = activity.length;
  if (touch) {
    await send("Emulation.setTouchEmulationEnabled", {enabled: true});
    await send("Input.dispatchTouchEvent", {type: "touchStart", touchPoints: [pos]});
    await send("Input.dispatchTouchEvent", {type: "touchEnd", touchPoints: []});
    await send("Emulation.setTouchEmulationEnabled", {enabled: false});
  } else {
    await send("Input.dispatchMouseEvent", {type: "mouseMoved", ...pos});
    await frames();
    if (key.startsWith("hour-")) {
      assert((await evaluate('el("hourData").textContent')).startsWith(key.slice(5).padStart(2, "0") + ":00"));
    }
    await send("Input.dispatchMouseEvent", {type: "mousePressed", ...pos, button: "left", clickCount: 1});
    await send("Input.dispatchMouseEvent", {type: "mouseReleased", ...pos, button: "left", clickCount: 1});
  }
  return page(before);
}
async function csv(data) {
  await evaluate('el("export").click()');
  const filename = `ns_relay-${date(data.day)}-p${data.page}.csv`;
  await until(() => readdirSync(profile).includes(filename));
  const expected = ["\uFEFFutc,event,transport,room_tag,session_tag,session_seconds,count,bytes"];
  for (const r of data.rows) expected.push([date(data.day) + "T" + stamp(r[0]) + "Z", names[r[1]], channel(r),
    tag(r[3]), tag(r[4]), r[7], r[6], r[5]].join(","));
  assert.equal(readFileSync(join(profile, filename), "utf8"), expected.join("\r\n"));
}
async function key(name, code) {
  for (const type of ["keyDown", "keyUp"]) {
    await send("Input.dispatchKeyEvent", {type, key: name, code: name, windowsVirtualKeyCode: code,
      text: code === 13 && type === "keyDown" ? "\r" : ""});
  }
  await frames();
}
async function measure() {
  const samples = await evaluate(`(() => {
    const w = testModule.exports;
    const read = () => [w.__ns_alloc(0), w.memory.buffer.byteLength];
    const sample = [];
    for (let i = 0; i < 155; i++) {
      document.dispatchEvent(new Event("visibilitychange"));
      w.frame(performance.now(), el("ns-canvas").width, el("ns-canvas").height);
      if (i === 4 || i === 154) sample.push(read());
    }
    return sample;
  })()`);
  assert.deepEqual(samples[0], samples[1], "redraw retained WASM temporaries");
  console.log("150 repaints, stable WASM heap and memory", ...samples[1]);
  if (local) {
    for (let i = 0; i < 6; ++i) await click("refresh");
    assert.equal(await evaluate("testModule.exports.__ns_alloc(0)"), samples[1][0], "poll retained response memory");
  }
}

try {
  await send("Browser.setDownloadBehavior", {behavior: "allow", downloadPath: profile});
  const {targetId} = await send("Target.createTarget", {url: "about:blank"});
  ({sessionId} = await send("Target.attachToTarget", {targetId, flatten: true}));
  for (const domain of ["Page", "Network", "Runtime", "Log"]) await send(domain + ".enable");
  await send("Page.addScriptToEvaluateOnNewDocument", {source: `
    window.el = id => document.getElementById(id);
    const instantiate = WebAssembly.instantiate;
    WebAssembly.instantiate = async (...args) => {
      const result = await instantiate(...args);
      window.testModule = result.instance || result;
      return result;
    };
  `});
  await send("Page.navigate", {url});
  let first = await page(0);
  const advance = 'testModule.exports.frame(performance.now() + 16000, el("ns-canvas").width, el("ns-canvas").height)';
  if (local) first = await action(advance);
  const bytes = first.hours.flat().reduce((x, y) => x + y, 0);
  console.log("Dashboard", date(first.day), first.count, "events,", bytes, "bytes");
  assert(first.count > 10 && bytes > 0, "run the mesh browser test first");
  assert(assets.some(([p, t]) => p === "/relay_dashboard.wasm" && t === "application/wasm"));
  assert(assets.some(([p]) => p === "/ns-wasm.js"));
  assert(!assets.some(([p]) => p === "/dashboard.js" || p === "/style.css"));
  assert(await evaluate('testModule instanceof WebAssembly.Instance && !el("ns-loading")'));
  assert(await evaluate('el("day").options.length === 30 && el("kind").options.length === 24'));
  await viewport(1440, 1080);
  await viewport(390, 1700);
  await viewport(320, 770, 2);
  await key("Tab", 9);
  assert.equal(await evaluate("document.activeElement.id"), "auto");
  await key("Enter", 13);
  assert(await evaluate('el("auto").getAttribute("aria-pressed")==="false"'));
  await key("Tab", 9);
  assert.equal(await evaluate("document.activeElement.id"), "refresh");
  const second = await pointerClick("next", true);
  assert.equal(second.page, 2);
  assert.equal(+activity.at(-1).query.get("anchor"), first.anchor);
  assert.equal(+activity.at(-1).query.get("day"), first.day);
  assert(await evaluate('!!el("paused") && !el("auto")'));
  assert.equal((await click("prev")).page, 1);
  assert.equal((await select("size", 1)).size, 25);
  assert.equal((await select("size", 2)).size, 50);
  await measure();
  await viewport(1032, 720);
  const ordered = await select("order", 1);
  assert(ordered.rows.every((r, i, a) => !i || r[5] <= a[i-1][5]));
  const large = await select("min", 2);
  assert(large.rows.length > 0 && large.rows.every(r => r[5] >= 1024));
  const forwarded = await select("kind", 1);
  assert(forwarded.rows.every(r => [9, 10].includes(r[1])));
  const chosen = forwarded.rows.findIndex(r => r[3]);
  assert(chosen >= 0);
  const room = await pointerClick("room-" + chosen);
  assert(room.rows.length > 0 && room.rows.every(r => r[3] === forwarded.rows[chosen][3]));
  await csv(room);
  await click("roomFilter");
  await click("reset");
  const hr = Math.floor(forwarded.rows[chosen][0] / 3600);
  const hourly = await pointerClick("hour-" + hr);
  assert(hourly.rows.length > 0 && hourly.rows.every(r => Math.floor(r[0] / 3600) === hr));
  await click("hourFilter");
  const events = await select("kind", 11);
  assert(events.rows.length > 0 && events.rows.every(r => r[1] === 9));
  await click("reset");
  assert.equal((await click("prevDay")).day, first.day - 1);
  assert.equal((await select("day", 29)).day, first.days[0][0] - 29);
  assert(await evaluate('el("prevDay").disabled && !!el("paused")'));
  await click("nextDay");
  assert.equal((await click("today")).day, first.days[0][0]);
  await evaluate('el("help").click()');
  await frames();
  assert(await evaluate('el("guide-2").textContent.includes("临时凭证")'));
  await evaluate('el("help").click()');
  await frames();
  assert(await evaluate('!el("guide-0")'));
  if (local) {
    const previous = activity.length;
    await evaluate(advance);
    await frames();
    assert.equal(activity.length, previous, "automatic refresh was disabled");
    fault = "late";
    await evaluate('el("refresh").click()');
    await until(() => !fault);
    await select("order", 1);
    await delay(280);
    assert(await evaluate('!el("error") && el("order").selectedIndex === 1'));
    await click("reset");
    fault = "limited";
    await action('el("refresh").click()', true);
    assert(await evaluate('el("error").textContent.includes("频繁") && el("export").disabled'));
    fault = "invalid";
    await action('el("refresh").click()', true);
    assert(await evaluate('el("error").textContent.includes("暂时") && !el("row-0")'));
    fault = "archive";
    await click("refresh");
    assert(await evaluate('el("warning").textContent.includes("4,096")'));
    fault = "";
    await click("refresh");
    assert(await evaluate('!el("warning") && !el("error")'));
    nextDay = true;
    const n = activity.length;
    await send("Page.reload", {ignoreCache: true});
    const last = await page(n + 1);
    assert.equal(last.day, first.day);
    assert(await evaluate('!!el("recent") && !!el("row-0")'));
    const quiet = await click("today");
    assert.equal(quiet.day, first.day + 1);
    assert(await evaluate('!el("recent") && !!el("empty") && el("export").disabled'));
  }
  assert.deepEqual(errors, []);
  console.log("WASM, CSP, desktop, mobile, touch, keyboard, date, hour, paging, order, room, filters and CSV passed");
} finally {
  local?.close();
  browser.kill();
  if (browser.exitCode === null && !browser.signalCode) await once(browser, "exit");
  rmSync(profile, {recursive: true, force: true, maxRetries: 4});
}
