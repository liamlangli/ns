// Portable audio fallback.
//
// Platforms without a native audio backend (Linux, Windows) still resolve the
// `audio` module so a program that plays music on Apple hosts runs here with
// silent playback: every load fails, so callers guard on the handle they
// already check for a missing file.
#include "audio.h"

#include <string.h>

static const char *audio_stub_error = "audio playback is not available on this platform";

ns_bool audio_init(void) {
    return false;
}

void audio_shutdown(void) {}

i32 audio_load(const char *path, i32 kind) {
    ns_unused(path);
    ns_unused(kind);
    return 0;
}

i32 audio_load_music(const char *path) {
    ns_unused(path);
    return 0;
}

i32 audio_load_sfx(const char *path) {
    ns_unused(path);
    return 0;
}

void audio_unload(i32 handle) {
    ns_unused(handle);
}

ns_bool audio_play(i32 handle, ns_bool loop) {
    ns_unused(handle);
    ns_unused(loop);
    return false;
}

void audio_pause(i32 handle) {
    ns_unused(handle);
}

ns_bool audio_resume(i32 handle) {
    ns_unused(handle);
    return false;
}

void audio_stop(i32 handle) {
    ns_unused(handle);
}

void audio_stop_all(void) {}

void audio_set_volume(i32 handle, f64 volume) {
    ns_unused(handle);
    ns_unused(volume);
}

void audio_set_master_volume(f64 volume) {
    ns_unused(volume);
}

ns_bool audio_is_playing(i32 handle) {
    ns_unused(handle);
    return false;
}

f64 audio_duration(i32 handle) {
    ns_unused(handle);
    return 0.0;
}

f64 audio_position(i32 handle) {
    ns_unused(handle);
    return 0.0;
}

ns_bool audio_seek(i32 handle, f64 seconds) {
    ns_unused(handle);
    ns_unused(seconds);
    return false;
}

const char *audio_last_error(void) {
    return audio_stub_error;
}

void audio_speak(const char *text, const char *lang, f64 rate) {
    ns_unused(text);
    ns_unused(lang);
    ns_unused(rate);
}

ns_bool audio_rec_start(i32 sample_rate, i32 max_seconds) {
    ns_unused(sample_rate);
    ns_unused(max_seconds);
    return false;
}

i32 audio_rec_stop(void) {
    return 0;
}

ns_bool audio_rec_is_recording(void) {
    return false;
}

f64 audio_rec_level(void) {
    return 0.0;
}

f64 audio_rec_duration(void) {
    return 0.0;
}

i32 audio_rec_read(f32 *out, i32 max_samples) {
    ns_unused(out);
    ns_unused(max_samples);
    return 0;
}

ns_bool audio_rec_save_wav(const char *path) {
    ns_unused(path);
    return false;
}

ns_bool audio_mic_start(i32 sample_rate, i32 buffer_frames, ns_bool raw_mode) {
    ns_unused(sample_rate);
    ns_unused(buffer_frames);
    ns_unused(raw_mode);
    return false;
}

void audio_mic_stop(void) {}
void audio_mic_set_standby(ns_bool enabled) { (void)enabled; }

ns_bool audio_mic_is_running(void) {
    return false;
}

i32 audio_mic_read(f32 *out, i32 max_samples) {
    ns_unused(out);
    ns_unused(max_samples);
    return 0;
}

i32 audio_mic_wait(i32 min_samples, i32 timeout_ms) {
    ns_unused(min_samples);
    ns_unused(timeout_ms);
    return 0;
}

i32 audio_mic_available(void) {
    return 0;
}

i32 audio_mic_sample_rate(void) {
    return 0;
}

i32 audio_mic_overruns(void) {
    return 0;
}

const char *audio_mic_device_name(void) {
    return "";
}

ns_bool audio_vmic_available(void) {
    return false;
}

ns_bool audio_vmic_is_default_input(void) { return false; }
ns_bool audio_vmic_set_default_input(void) { return false; }

i32 audio_vmic_push(const f32 *samples, i32 count) {
    ns_unused(samples);
    ns_unused(count);
    return 0;
}

ns_bool audio_vmic_flush(void) {
    return false;
}

i32 audio_vmic_clients(void) {
    return 0;
}

i32 audio_vmic_buffered_frames(void) {
    return 0;
}

i64 audio_vmic_total_read(void) {
    return 0;
}

i32 audio_vmic_underruns(void) {
    return 0;
}
