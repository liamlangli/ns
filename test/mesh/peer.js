try {
  const [server, ...invitation] = await (await fetch("/peers.json")).json();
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
  await fetch("/result",{method:"POST",body:JSON.stringify({error:String(e)+" "+e.stack})});
}
