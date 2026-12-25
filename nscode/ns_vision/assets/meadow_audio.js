// Overlap the ends inside the recording to exclude codec padding and
// make the loop boundary continuous even at non-integer playback rates.
function seamlessLoop(ctx, clip) {
  const fade = Math.round(clip.sampleRate * 1.5);
  const pad = Math.round(clip.sampleRate * 0.25);
  const length = clip.length - 2 * pad - fade;
  const loop = ctx.createBuffer(clip.numberOfChannels, length, clip.sampleRate);
  for (let c = 0; c < clip.numberOfChannels; c++) {
    const input = clip.getChannelData(c);
    const out = loop.getChannelData(c);
    out.set(input.subarray(pad, pad + length));
    for (let i = 0; i < fade; i++) {
      const a = i / fade * Math.PI / 2;
      out[i] = input[pad + length + i] * Math.cos(a) + out[i] * Math.sin(a);
    }
  }
  return loop;
}

function windLayer(ctx, buffer, type, frequency, offset) {
  const source = ctx.createBufferSource();
  source.buffer = buffer;
  source.loop = true;
  const filter = ctx.createBiquadFilter();
  filter.type = type;
  filter.frequency.value = frequency;
  filter.Q.value = -3;
  const gain = ctx.createGain();
  gain.gain.value = 0;
  const pan = ctx.createStereoPanner();
  source.connect(filter).connect(gain).connect(pan).connect(ctx.destination);
  source.start(0, offset);
  return { level: gain.gain, rate: source.playbackRate, cutoff: filter.frequency, pan: pan.pan };
}

export function connectMeadowAudio(api, stopped) {
  if (!window.AudioContext) return;
  let ctx, air, grass, loading, timer;
  let windFailed = false;
  let music, musicGain, musicBlocked = false;
  let muted = false;

  // Stream the long track instead of decoding the whole song into RAM.
  function playMusic() {
    if (musicBlocked || (music && !music.paused)) return;
    if (!music) {
      music = new Audio('assets/north-of-home.mp3');
      music.loop = true;
      musicGain = ctx.createGain();
      musicGain.gain.value = 0;
      ctx.createMediaElementSource(music).connect(musicGain).connect(ctx.destination);
    }
    music.play().catch(error => {
      if (error.name === 'AbortError') return;
      musicBlocked = true;
      console.warn('Meadow music unavailable', error);
    });
  }

  let silentSince = null;

  async function load() {
    const response = await fetch('assets/meadow.mp3');
    if (!response.ok) throw Error(response.statusText);
    const buffer = seamlessLoop(ctx, await ctx.decodeAudioData(await response.arrayBuffer()));
    air = windLayer(ctx, buffer, 'lowpass', 800, 0);
    grass = windLayer(ctx, buffer, 'highpass', 650, 8);
  }

  // Control only the envelopes at 20 Hz. Web Audio interpolates between
  // samples on the audio thread, independent of the graphics frame rate.
  function update() {
    const weight = muted || document.hidden || stopped() ? 0 : api.meadow_audio_weight();
    const master = weight * api.audio_volume(0);
    const soundtrack = master * api.audio_volume(1);
    const effects = master * api.audio_volume(2);
    const now = ctx.currentTime;
    if (soundtrack > 0) playMusic();
    musicGain?.gain.setTargetAtTime(soundtrack, now, 0.08);
    if (!soundtrack && musicGain?.gain.value < 0.001 && !music.paused) music.pause();
    if (!master || (!effects && !soundtrack)) {
      if (silentSince === null) {
        silentSince = now;
        air?.level.setTargetAtTime(0, now, 0.04);
        grass?.level.setTargetAtTime(0, now, 0.04);
      }
      if (now - silentSince > 0.4 && ctx.state === 'running') {
        music?.pause();
        ctx.suspend().catch(() => {});
      }
      return;
    }
    if (silentSince !== null && ctx.state === 'suspended') ctx.resume().catch(() => {});
    silentSince = null;
    if (!air) {
      if (!effects || windFailed) return;
      loading ??= load().catch(error => {
        loading = null;
        windFailed = true;
        console.warn('Meadow audio unavailable', error);
      });
      return;
    }
    const upwind = api.meadow_audio_wind(0);
    const local = api.meadow_audio_wind(1);
    const direction = api.meadow_audio_wind(2);
    const breeze = 0.6 * upwind + 0.4 * local;
    air.level.setTargetAtTime(effects * (0.07 + 0.54 * breeze ** 2), now, 0.16);
    air.cutoff.setTargetAtTime(420 + 1250 * breeze, now, 0.18);
    air.rate.setTargetAtTime(0.81 + 0.18 * breeze, now, 0.24);
    air.pan.setTargetAtTime(-0.22 * direction, now, 0.22);
    grass.level.setTargetAtTime(effects * (0.025 + 0.83 * local ** 2), now, 0.075);
    grass.rate.setTargetAtTime(0.94 + 0.23 * local, now, 0.12);
    grass.pan.setTargetAtTime(0.32 * direction * local, now, 0.14);
  }

  function activate(event) {
    if (event.type === 'keydown') {
      if (event.repeat || event.metaKey || event.ctrlKey || event.altKey || event.target.isContentEditable ||
          event.target.matches?.('input,textarea,select')) return;
      if (event.code === 'KeyM') muted = !muted;
    }
    if (muted || document.hidden || stopped() || (ctx && !api.meadow_audio_weight())) return;
    try {
      ctx ??= new AudioContext();
      if (ctx.state !== 'running') ctx.resume().catch(() => {});
      timer ??= setInterval(update, 50);
      musicBlocked = false;
      windFailed = false;
      if (api.meadow_audio_weight() && api.audio_volume(0) && api.audio_volume(1)) playMusic();
    } catch (error) {
      console.warn('Meadow audio unavailable', error);
    }
  }
  window.addEventListener('pointerdown', activate);
  window.addEventListener('touchend', activate);
  window.addEventListener('keydown', activate);
  document.addEventListener('visibilitychange', () => {
    if (document.hidden && ctx) {
      music?.pause();
      silentSince = ctx.currentTime;
      ctx.suspend().catch(() => {});
    } else if (timer) update();
  });
}
