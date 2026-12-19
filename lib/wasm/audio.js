Object.assign(NSBrowserRuntime.prototype, {
  unlockAudio() {
    const AudioCtx = globalThis.AudioContext || globalThis.webkitAudioContext;
    if (!AudioCtx) return;
    if (!this.audioContext) {
      this.audioContext = new AudioCtx();
      this.audioMasterGain = this.audioContext.createGain();
      this.audioMasterGain.gain.value = this.audioMasterVolume;
      this.audioMasterGain.connect(this.audioContext.destination);
      for (const entry of this.audioHandles.values()) {
        if (!entry.buffer && !entry.decoding && entry.bytes) this.decodeAudioEntry(entry);
      }
    }
    if (this.audioContext.state === "suspended") this.audioContext.resume().catch(() => {});
  },

  decodeAudioEntry(entry) {
    if (!this.audioContext || !entry?.bytes || entry.decoding) return;
    entry.decoding = true;
    const copy = entry.bytes.slice().buffer;
    this.audioContext.decodeAudioData(copy).then(buffer => {
      entry.buffer = buffer;
      entry.decoding = false;
    }).catch(err => {
      entry.decoding = false;
      this.audioError = String(err?.message || err);
    });
  },

  audio(name, a) {
    if (name === "audio_init") {
      this.unlockAudio();
      return (globalThis.AudioContext || globalThis.webkitAudioContext) ? 1 : 0;
    }
    if (name === "audio_shutdown") {
      this.audio("audio_stop_all", []);
      this.audioHandles.clear();
      return;
    }
    if (name === "audio_load" || name === "audio_load_music" || name === "audio_load_sfx") {
      const path = this.readString(a[0]);
      const bytes = this.storedBytes(path);
      if (!bytes) { this.audioError = `audio asset not found: ${path}`; return 0; }
      const id = this.nextAudioHandle++;
      const entry = { path, kind: name === "audio_load_music" ? 1 : 2, bytes, buffer: null, decoding: false, volume: 1, sources: new Set() };
      this.audioHandles.set(id, entry);
      if (this.audioContext) this.decodeAudioEntry(entry);
      return id;
    }
    if (name === "audio_unload") {
      this.audio("audio_stop", [a[0]]);
      this.audioHandles.delete(Number(a[0]));
      return;
    }
    if (name === "audio_play") {
      const entry = this.audioHandles.get(Number(a[0]));
      if (!entry) return 0;
      this.unlockAudio();
      if (!this.audioContext) return 0;
      if (!entry.buffer) { this.decodeAudioEntry(entry); return 0; }
      if (entry.kind === 1) this.audio("audio_stop", [a[0]]);
      const src = this.audioContext.createBufferSource();
      const gain = this.audioContext.createGain();
      src.buffer = entry.buffer;
      src.loop = !!Number(a[1]);
      gain.gain.value = entry.volume;
      src.connect(gain).connect(this.audioMasterGain);
      entry.sources.add(src);
      src.onended = () => entry.sources.delete(src);
      src.start();
      return 1;
    }
    if (name === "audio_stop") {
      const entry = this.audioHandles.get(Number(a[0]));
      if (entry) {
        for (const src of entry.sources) { try { src.stop(); } catch (_) {} }
        entry.sources.clear();
      }
      return;
    }
    if (name === "audio_stop_all") {
      for (const id of this.audioHandles.keys()) this.audio("audio_stop", [id]);
      return;
    }
    if (name === "audio_pause") { this.audioContext?.suspend?.().catch(() => {}); return; }
    if (name === "audio_resume") { this.audioContext?.resume?.().catch(() => {}); return this.audioContext ? 1 : 0; }
    if (name === "audio_set_volume") {
      const entry = this.audioHandles.get(Number(a[0]));
      if (entry) entry.volume = Math.max(0, Math.min(1, Number(a[1])));
      return;
    }
    if (name === "audio_set_master_volume") {
      this.audioMasterVolume = Math.max(0, Math.min(1, Number(a[0])));
      if (this.audioMasterGain) this.audioMasterGain.gain.value = this.audioMasterVolume;
      return;
    }
    if (name === "audio_is_playing") return (this.audioHandles.get(Number(a[0]))?.sources.size || 0) > 0 ? 1 : 0;
    if (name === "audio_duration") return this.audioHandles.get(Number(a[0]))?.buffer?.duration || 0;
    if (name === "audio_position") return 0;
    if (name === "audio_seek") return 0;
    if (name === "audio_last_error") return this.writeString(this.audioError);
    return 0;
  },
});
