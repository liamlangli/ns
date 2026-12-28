// No npm dependencies. Start a private local HTTP origin and a fresh
// Chromium profile. The only implementation under test is the built Wasm.
import assert from "node:assert/strict";
import {randomBytes} from "node:crypto";
import {spawn} from "node:child_process";
import {once} from "node:events";
import {mkdtempSync, readFileSync, rmSync} from "node:fs";
import {createServer} from "node:http";
import {tmpdir} from "node:os";
import {join} from "node:path";

const chrome = process.env.CHROME || (process.platform === "darwin" ?
  "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome" : "chromium");
const server = process.env.NS_SERVER || "127.0.0.1";
const addr = server === "127.0.0.1" ? "ws://127.0.0.1:8787" : server;
const origin = mkdtempSync(join(tmpdir(), "ns-mesh-"));
const runtime = ["abi", "net", "host", "core"].map(x => readFileSync("lib/wasm/"+x+".js", "utf8")).join("\n");
const binary = readFileSync("bin/mesh/probe.wasm");
const code = () => Array.from(randomBytes(20), v => "ABCDEFGHJKLMNPQRSTUVWXYZ23456789"[v&31]).join("");
const invitation = code();
let done;
const result = new Promise(resolve => { done = resolve; });
const testPage = async (server, invitation) => {
  try {
    const {NSBrowserRuntime} = await import("/runtime.js");
    const mod = await WebAssembly.compile(await (await fetch("/peer.wasm")).arrayBuffer());
    const start = async (code, policy = "all") => {
      const r = new NSBrowserRuntime(null);
      r.env = {NS_SERVER:server, NS_CODE:code, NS_CREATE:"1", NS_MESH_ICE:policy};
      const i = await WebAssembly.instantiate(mod,r.importsFor(mod));
      r.instance = i;
      r.memory = i.exports.memory;
      i.exports.__ns_init();
      i.exports.main();
      if (code === invitation[2]) {
        const socket = r.meshSockets.values().next().value;
        setTimeout(() => socket.socket?.close(), 3500);
      }
      if (policy === "blocked") {
        // Withhold direct candidates at the test boundary. Both browsers
        // still negotiate real ICE, TURN and encrypted data channels.
        const socket = r.meshSockets.values().next().value;
        const signal = socket.signal.bind(socket);
        socket.signal = (id, value) => {
          if (value.candidate && value.candidate.type !== "relay") return;
          if (value.description) {
            const {type, sdp} = value.description;
            value.description = {type, sdp:sdp.split("\r\n")
              .filter(line=>!line.startsWith("a=candidate:") || line.includes(" typ relay ")).join("\r\n")};
          }
          signal(id,value);
        };
      }
      return i.exports;
    };
    const peers = [await start(invitation[0]),await start(invitation[0]),
      await start(invitation[1],"relay"),await start(invitation[1],"relay"),await start(invitation[2]),
      await start(invitation[3],"blocked"),await start(invitation[3],"blocked")];
    const begin = performance.now();
    let state;
    let before = 0;
    do {
      for (const e of peers) e.frame(performance.now(),640,480);
      await new Promise(r=>setTimeout(r,10));
      state = peers.map(e=>[e.probe_path(),e.probe_count(),e.probe_modes()]);
      if (performance.now()-begin < 7000) before = state[4][1];
    } while (performance.now()-begin < 13000);
    for (const e of peers) e.probe_close();
    if (state[4][1] < before + 10) throw Error("no native deliveries after WebSocket reconnect");
    await fetch("/result",{method:"POST",body:JSON.stringify(state)});
  } catch(e) {
    await fetch("/result",{method:"POST",body:JSON.stringify(String(e)+" "+e.stack)});
  }
};
const http = createServer((req,res)=>{
  if (req.url === "/runtime.js") { res.setHeader("Content-Type","text/javascript"); return res.end(runtime); }
  if (req.url === "/peer.wasm") return res.end(binary);
  if (req.url === "/result" && req.method === "POST") {
    let b = "";
    req.on("data", chunk => { b+=chunk; });
    req.on("end", ()=>{ done(JSON.parse(b)); res.end(); });
    return;
  }
  res.setHeader("Content-Type","text/html");
  res.end(`<script type="module">(${testPage})(${JSON.stringify(addr)},${JSON.stringify([code(),code(),invitation,code()])})</script>`);
});
http.listen(0,"127.0.0.1");
await once(http,"listening");
const browser = spawn(chrome,["--headless","--no-first-run","--no-default-browser-check",
  "--disable-background-networking","--user-data-dir="+origin,"http://127.0.0.1:"+http.address().port+"/"],{stdio:"ignore"});
const native = spawn("bin/mesh/probe",[],{env:{...process.env,NS_CODE:invitation,NS_CREATE:"1",NS_SERVER:server},stdio:"inherit"});
const exit = once(native,"exit");
const timeout = setTimeout(()=>done("browser timeout"),21000);
try {
  const state=await result;
  console.log("Chrome [path,received,modes]",state);
  assert(Array.isArray(state));
  assert.deepEqual(state.map(s=>s[0]),[3,3,5,5,4,5,5]);
  assert(state.every(([,count,modes])=>count>=10 && modes===15));
  assert.equal((await exit)[0],0);
} finally {
  clearTimeout(timeout);
  http.close();
  if (native.exitCode===null) native.kill();
  browser.kill();
  if (browser.exitCode===null && !browser.signalCode) await once(browser,"exit");
  rmSync(origin,{recursive:true,force:true,maxRetries:4});
}
