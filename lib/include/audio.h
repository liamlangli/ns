#pragma once

#include "ns_type.h"

typedef enum audio_kind {
    AUDIO_MUSIC = 1,
    AUDIO_SFX = 2,
} audio_kind;

ns_bool audio_init(void);
void audio_shutdown(void);

i32 audio_load(const char *path, i32 kind);
i32 audio_load_music(const char *path);
i32 audio_load_sfx(const char *path);
void audio_unload(i32 handle);

ns_bool audio_play(i32 handle, ns_bool loop);
void audio_pause(i32 handle);
ns_bool audio_resume(i32 handle);
void audio_stop(i32 handle);
void audio_stop_all(void);

void audio_set_volume(i32 handle, f64 volume);
void audio_set_master_volume(f64 volume);
ns_bool audio_is_playing(i32 handle);

f64 audio_duration(i32 handle);
f64 audio_position(i32 handle);
ns_bool audio_seek(i32 handle, f64 seconds);

const char *audio_last_error(void);
void audio_speak(const char *text, const char *lang, f64 rate);

// Microphone recording into a mono float32 ring/capture buffer (e.g. 16 kHz).
ns_bool audio_rec_start(i32 sample_rate, i32 max_seconds);
i32 audio_rec_stop(void);
ns_bool audio_rec_is_recording(void);
f64 audio_rec_level(void);
f64 audio_rec_duration(void);
i32 audio_rec_read(f32 *out, i32 max_samples);
ns_bool audio_rec_save_wav(const char *path);

// Low-latency live mono Float32 microphone capture (Apple AudioUnit).
ns_bool audio_mic_start(i32 sample_rate, i32 buffer_frames, ns_bool raw_mode);
void audio_mic_stop(void);
void audio_mic_set_standby(ns_bool enabled);
ns_bool audio_mic_is_running(void);
i32 audio_mic_read(f32 *out, i32 max_samples);
i32 audio_mic_wait(i32 min_samples, i32 timeout_ms);
i32 audio_mic_available(void);
i32 audio_mic_sample_rate(void);
i32 audio_mic_overruns(void);
const char *audio_mic_device_name(void);

// macOS Core Audio AudioServerPlugIn virtual microphone bridge (ns_mic).
ns_bool audio_vmic_available(void);
ns_bool audio_vmic_is_default_input(void);
ns_bool audio_vmic_set_default_input(void);
i32 audio_vmic_push(const f32 *samples, i32 count);
ns_bool audio_vmic_flush(void);
i32 audio_vmic_clients(void);
i32 audio_vmic_buffered_frames(void);
i64 audio_vmic_total_read(void);
i32 audio_vmic_underruns(void);
