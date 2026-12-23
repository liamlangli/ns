# Audio module

`audio` loads local music and sound effects and plays them through Apple's
AVFAudio framework (`lib/src/audio.apple.m`) on macOS, iOS, and visionOS. On
the Wasm target, `lib/wasm/audio.js` provides a Web Audio backend (where
`audio_position` and `audio_seek` return `0` and `audio_pause` suspends the
`AudioContext`). On Linux and Windows, `lib/src/audio.stub.c` provides a silent
fallback stub.

```ns
use audio

fn main() {
    if !audio_init() {
        print(`audio init failed: {audio_last_error()}`)
        return
    }

    let music = audio_load_music("assets/theme.m4a")
    let click = audio_load_sfx("assets/click.wav")
    if music == 0 || click == 0 {
        print(`audio load failed: {audio_last_error()}`)
        audio_shutdown()
        return
    }

    audio_set_volume(music, 0.7)
    audio_play(music, true)
    audio_play(click, false)

    // SFX calls may overlap. Music supports pause/resume, seek, and looping.
    audio_pause(music)
    audio_seek(music, 10.0)
    audio_resume(music)

    audio_unload(click)
    audio_unload(music)
    audio_shutdown()
}
```

Paths can be absolute or relative. Relative paths first use the process working
directory, then the application bundle's resource directory. Supported file
formats are those decoded by `AVAudioPlayer`, including common WAV, AIFF, CAF,
MP3, AAC/M4A, and Apple Lossless files.

Music handles own one player, so `audio_play` restarts that track. SFX handles
retain source data and allocate an independent player per call, allowing the
same effect to overlap. The backend currently supports up to 255 loaded assets
and 64 simultaneous SFX voices.

On iOS and visionOS, `audio_init` activates an ambient, mix-with-others audio
session (async activate/deactivate on OS 27+, otherwise `setActive` off the
main thread). The session is tracked across interruptions, media-services
resets and backgrounding; a play or resume while it is inactive reactivates it
and starts the player on a background queue, so `-[AVAudioPlayer play]` never
activates the session on the main thread. On macOS it is a lightweight no-op. All other calls initialize
their native storage lazily, but explicit initialization is recommended so
session errors can be handled at startup.

## API Reference

Constants: `AUDIO_MUSIC = 1`, `AUDIO_SFX = 2`.

| Function | Description |
| --- | --- |
| `audio_init() bool` | Initialize platform audio services. |
| `audio_shutdown()` | Release audio resources. |
| `audio_load(path, kind) i32` | Load an asset with `AUDIO_MUSIC` or `AUDIO_SFX`; returns handle or 0. |
| `audio_load_music(path) i32` | Load a music asset. |
| `audio_load_sfx(path) i32` | Load an SFX asset. |
| `audio_unload(handle)` | Unload an asset handle. |
| `audio_play(handle, looping) bool` | Start playback (SFX voices may overlap; music restarts). |
| `audio_pause(handle)` | Pause playback. |
| `audio_resume(handle) bool` | Resume paused playback. |
| `audio_stop(handle)` | Stop playback for one handle. |
| `audio_stop_all()` | Stop all active playback. |
| `audio_set_volume(handle, volume)` | Set per-asset volume (`0.0`..`1.0`). |
| `audio_set_master_volume(volume)` | Set master volume (`0.0`..`1.0`). |
| `audio_is_playing(handle) bool` | True while the handle has active playback. |
| `audio_duration(handle) f64` | Asset duration in seconds. |
| `audio_position(handle) f64` | Current playback position in seconds. |
| `audio_seek(handle, seconds) bool` | Seek music playback to `seconds`. |
| `audio_last_error() str` | Last load, session, handle, or playback error message. |
| `audio_speak(text, lang, rate)` | Speak UTF-8 text (`AVSpeechSynthesizer` on Apple platforms). |

## Whisper Log-Mel Frontend (Pure `ns`, GPU Compute)

`audio` also includes a zero-dependency, pure Nanoscript GPU Log-Mel
spectrogram frontend aligned with Whisper Large v3 Turbo (`16 kHz` mono `f32`
PCM → row-major `(128, 3000)` spectrogram). It runs entirely through `ns`
compute shaders (Metal / Vulkan / DX12) without platform DSP libraries such as
Accelerate/vDSP.

```ns
use audio
use gpu

let cfg = audio_mel_config_whisper()
if gpu_request_default_device() {
    let plan = audio_mel_create(cfg)

    // Zero-copy path: result stays in plan.mel_buf for downstream GPU encoders.
    audio_mel_run(plan, pcm, pcm.len)

    // Or wait and read the (128, 3000) spectrogram back to CPU memory.
    let out = [f32](audio_mel_output_len(cfg))
    audio_mel_compute(plan, pcm, pcm.len, out)

    audio_mel_destroy(plan)
    gpu_destroy_device()
}
```

| Symbol | Description |
| --- | --- |
| `AUDIO_WHISPER_*` | Standard Whisper constants (`SAMPLE_RATE=16000`, `N_FFT=400`, `HOP_LENGTH=160`, `N_MELS=128`, `CHUNK_SECONDS=30`, `N_SAMPLES=480000`, `N_FRAMES=3000`, `N_FREQS=201`). |
| `audio_mel_config` | Frontend parameters (`sample_rate`, `n_fft`, `hop_length`, `n_mels`, `n_samples`, `f_min`, `f_max`). |
| `audio_mel_config_whisper() audio_mel_config` | Default Whisper Large v3 Turbo configuration. |
| `audio_mel_n_freqs` / `audio_mel_n_frames` / `audio_mel_output_len` | Derived dimensions for a configuration. |
| `audio_mel_plan` | Precompiled shaders and persistent GPU buffers (output resides in `plan.mel_buf`). |
| `audio_mel_create(cfg)` | Compile compute shaders and upload precomputed window, DFT basis, and Slaney Mel filterbank to the active GPU device. |
| `audio_mel_set_filters(plan, filters)` | Upload custom Mel filter weights (`n_mels * n_freqs` row-major) to the plan. |
| `audio_mel_run(plan, pcm, pcm_len) i32` | Upload PCM and encode all 6 compute passes, leaving `(n_mels, n_frames)` in `plan.mel_buf` with no wait or readback. |
| `audio_mel_compute(plan, pcm, pcm_len, out) i32` | Run `audio_mel_run`, wait for completion, and read `(n_mels, n_frames)` back into `out`. |
| `audio_mel_extract(cfg, pcm, pcm_len, out) i32` | One-shot helper (creates a plan, computes once, destroys the plan). |
| `audio_mel_destroy(plan)` | Destroy compute shaders and free GPU buffers owned by the plan. |
| `audio_mel_last_error() str` | Most recent Log-Mel configuration, device, shader, or buffer error. |
