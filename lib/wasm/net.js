// Browser I/O for net_mesh.ns. Nanoscript owns membership, routing, ACKs,
// congestion control and reassembly. Only asynchronous browser primitives
// cross this boundary. Never retain a view into growable Wasm memory.
class NSMeshSocket {
  constructor(server, scope, port, id, relayICE) {
    const origin = new URL(server.includes("://") ? server : "wss://" + server);
    if (origin.protocol !== "wss:" && !(origin.protocol === "ws:" &&
        ["localhost", "127.0.0.1", "[::1]"].includes(origin.hostname))) throw Error("insecure signaling");
    this.url = origin.origin + "/v1/mesh";
    this.ice = origin.hostname + ":" + port;
    this.id = id;
    this.policy = relayICE ? "relay" : "all";
    this.peers = new Map();
    this.queue = [];
    this.pending = 0;
    this.derive(scope).then(() => this.connect()).catch(() => { this.failed = true; });
  }

  async derive(scope) {
    const input = textEncoder.encode(" " + scope);
    const hash = purpose => {
      input[0] = purpose;
      return crypto.subtle.digest("SHA-256", input);
    };
    this.tag = new Uint8Array(await hash(1)).subarray(0, 24);
    this.key = await crypto.subtle.importKey("raw", await hash(2), "AES-CTR", false, ["encrypt", "decrypt"]);
    this.mac = await crypto.subtle.importKey("raw", await hash(3),
      { name: "HMAC", hash: "SHA-256" }, false, ["sign"]);
  }

  connect() {
    if (this.closed) return;
    const socket = this.socket = new WebSocket(this.url);
    socket.binaryType = "arraybuffer";
    socket.onmessage = e => this.receive(e.data, 0);
    socket.onclose = () => {
      if (!this.closed) this.retry = setTimeout(() => this.connect(), 1000);
    };
  }

  close() {
    this.closed = true;
    clearTimeout(this.retry);
    this.socket?.close();
    for (const p of this.peers.values()) p.pc.close();
    this.peers.clear();
  }

  write(id, b) {
    const s = id ? this.peers.get(id)?.channel : this.socket;
    if (!s || s.bufferedAmount > 131072 || (id ? s.readyState !== "open" : s.readyState !== 1)) return -1;
    try { s.send(b); return b.length; } catch { return -1; }
  }

  async crypt(b, sending) {
    const counter = new Uint8Array(16);
    if (sending) crypto.getRandomValues(b.subarray(9, 21));
    counter.set(b.subarray(9, 21));
    const end = b.length - 16;
    const sign = async () => new Uint8Array(await crypto.subtle.sign("HMAC", this.mac, b.subarray(0, end)));
    if (!sending) {
      const tag = await sign();
      let diff = 0;
      for (let i = 0; i < 16; i++) diff |= tag[i] ^ b[end+i];
      if (diff) return null;
    }
    const body = await crypto.subtle[sending ? "encrypt" : "decrypt"](
      { name: "AES-CTR", counter, length: 32 }, this.key, b.subarray(21, end));
    b.set(new Uint8Array(body), 21);
    if (!sending) return b.subarray(0, end);
    b.set((await sign()).subarray(0, 16), end);
    return b;
  }

  send(id, data, secure) {
    if (!secure) return this.write(id, data);
    if (this.pending >= 256) return -1;
    const b = new Uint8Array(data.length + 16);
    b.set(data);
    this.pending++;
    this.crypt(b, true).then(packet => this.write(id, packet)).catch(() => {})
      .finally(() => this.pending--);
    return b.length;
  }

  async receive(raw, id) {
    if (!(raw instanceof ArrayBuffer) || raw.byteLength > 12000 || this.queue.length + this.pending >= 512) return;
    let data = new Uint8Array(raw);
    if (data[0] === 214) {
      if (data.length < 49 || data.length > 1200 || (id && new DataView(raw).getInt32(1) !== id)) return;
      this.pending++;
      try { data = await this.crypt(data, false); }
      catch { return; }
      finally { this.pending--; }
      if (!data) return;
    } else if (id) return;
    this.queue.push({data, direct: !!id});
  }

  signal(id, value) {
    const body = textEncoder.encode(JSON.stringify(value));
    const b = new Uint8Array(9 + body.length);
    b[0] = 213;
    const view = new DataView(b.buffer);
    view.setInt32(1, this.id);
    view.setInt32(5, id);
    b.set(body, 9);
    this.write(0, b);
  }

  channel(p, channel) {
    p.channel = channel;
    channel.binaryType = "arraybuffer";
    channel.onmessage = e => this.receive(e.data, p.id);
    channel.onopen = () => this.path(p).catch(() => {});
    channel.onclose = () => { p.path = 0; };
  }

  async path(p) {
    if (p.channel?.readyState !== "open") return;
    const reports = await p.pc.getStats();
    reports.forEach(rec => {
      if (rec.type !== "transport" || !rec.selectedCandidatePairId) return;
      const pair = reports.get(rec.selectedCandidatePairId);
      const local = reports.get(pair?.localCandidateId);
      const remote = reports.get(pair?.remoteCandidateId);
      p.path = [local, remote].some(c => c?.candidateType === "relay") ? 5 : 3;
    });
    if (!p.path) p.path = this.policy === "relay" ? 5 : 3;
  }

  config(credential, turn) {
    const iceServers = [{urls: "stun:" + this.ice}];
    if (turn) iceServers.push({urls: "turn:" + this.ice + "?transport=udp",
      username: this.id.toString(16).padStart(8, "0"), credential});
    return {iceTransportPolicy: this.policy, iceServers};
  }

  enableTurn(p) {
    if (p.turn) return;
    p.pc.setConfiguration(this.config(p.credential, true));
    p.turn = true;
  }

  add(id, hello) {
    if (!globalThis.RTCPeerConnection) return;
    const credential = Array.from(hello.subarray(45, 61), x => x.toString(16).padStart(2, "0")).join("");
    const old = this.peers.get(id);
    if (old && old.credential === credential && !old.failed) {
      // Try direct candidates first. If still disconnected on a later
      // roster, the offerer enables TURN on both sides via an ICE restart.
      if (this.id < id && (!old.path || old.path === 5) && performance.now() >= old.retryAt &&
          this.policy !== "relay") {
        if (old.pc.signalingState === "have-local-offer") {
          this.signal(id, {description: old.pc.localDescription, turn: old.turn});
        } else if (old.pc.signalingState === "stable") {
          old.retryAt = performance.now() + 30000;
          old.chain = old.chain.then(() => this.offer(old, true)).catch(() => { old.failed = true; });
        }
      }
      return;
    }
    old?.pc.close();
    const turn = this.policy === "relay" || !!old?.failed;
    const pc = new RTCPeerConnection(this.config(credential, turn));
    const p = { id, pc, credential, turn, path: 0, retryAt: performance.now() + 3000, chain: Promise.resolve(), ice: [] };
    this.peers.set(id, p);
    pc.onicecandidate = e => { if (e.candidate) this.signal(id, {candidate: e.candidate}); };
    pc.ondatachannel = e => this.channel(p, e.channel);
    pc.onconnectionstatechange = () => {
      if (pc.connectionState === "failed") p.failed = true;
      if (pc.connectionState !== "connected") p.path = 0;
      else this.path(p).catch(() => {});
    };
    if (this.id < id) {
      this.channel(p, pc.createDataChannel("ns", { ordered: false, maxRetransmits: 0 }));
      p.chain = this.offer(p).catch(() => { p.failed = true; });
    }
  }

  async offer(p, iceRestart = false) {
    if (iceRestart) this.enableTurn(p);
    await p.pc.setLocalDescription(await p.pc.createOffer({iceRestart}));
    this.signal(p.id, {description: p.pc.localDescription, turn: p.turn});
  }

  async apply(p, msg) {
    const pc = p.pc;
    if (msg.description) {
      if (msg.description.type === "offer" && msg.turn) this.enableTurn(p);
      await pc.setRemoteDescription(msg.description);
      if (msg.description.type === "offer") {
        await pc.setLocalDescription(await pc.createAnswer());
        this.signal(p.id, {description: pc.localDescription});
      }
      for (const candidate of p.ice) await pc.addIceCandidate(candidate);
      p.ice.length = 0;
    } else if (msg.candidate) {
      if (pc.remoteDescription) await pc.addIceCandidate(msg.candidate);
      else if (p.ice.length < 32) p.ice.push(msg.candidate);
    }
  }

  peer(id, action, b) {
    const p = this.peers.get(id);
    if (action === -1) { p?.pc.close(); this.peers.delete(id); }
    if (action === 1) {
      try { this.add(id, b); } catch { return 0; }
    }
    if (!p) return 0;
    if (action > 9) {
      const raw = textDecoder.decode(b.subarray(9, action));
      p.chain = p.chain.then(() => this.apply(p, JSON.parse(raw))).catch(() => {});
    }
    if (p.channel?.readyState !== "open" || p.pc.connectionState !== "connected") return 0;
    if (!p.checked || performance.now() - p.checked > 2000) {
      p.checked = performance.now();
      this.path(p).catch(() => {});
    }
    return p.path;
  }
}

Object.assign(NSBrowserRuntime.prototype, {
  meshImport(name, a) {
    if (name === "net_rtc_open") {
      if (!globalThis.crypto?.subtle || !globalThis.WebSocket) return -1;
      const id = this.nextHandle++;
      this.meshSockets ??= new Map();
      try {
        this.meshSockets.set(id, new NSMeshSocket(this.readString(a[0]), this.readString(a[1]), a[2], a[3],
          this.env?.NS_MESH_ICE === "relay"));
      } catch { return -1; }
      return id;
    }
    const s = this.meshSockets?.get(a[0]);
    if (!s) return -1;
    if (name === "net_rtc_close") { s.close(); this.meshSockets.delete(a[0]); return 0; }
    if (s.failed) return name === "net_rtc_recv" ? 0 : -1;
    if (name === "net_rtc_ready") {
      if (s.socket?.readyState !== 1) return 0;
      this.readBytes(a[1]).set(s.tag, 5);
      return 1;
    }
    if (name === "net_rtc_send") return s.send(a[1], this.readBytes(a[2]).subarray(0, a[3]), a[4]);
    if (name === "net_rtc_recv") {
      const item = s.queue.shift();
      if (!item || item.data.length > a[2]) return 0;
      this.readBytes(a[1]).set(item.data);
      return item.direct ? item.data.length : -item.data.length;
    }
    if (name === "net_rtc_peer") return s.peer(a[1], a[2], this.readBytes(a[3]));
    return -1;
  }
});
