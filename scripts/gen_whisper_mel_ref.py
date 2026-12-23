#!/usr/bin/env python3
"""Generate Whisper Large v3 Turbo Log-Mel spectrogram Golden Reference fixtures.

Uses official `openai-whisper` / `torch` when available; otherwise uses an
exact numpy reference matching OpenAI Whisper's `log_mel_spectrogram` and
librosa's Slaney-normalized 128-bin Mel filterbank:
  1. Pad/truncate 16 kHz mono f32 PCM to 480,000 samples (30 s).
  2. Reflect-pad 200 samples on each side (PyTorch center=True).
  3. Periodic Hann window of length 400.
  4. 400-point rFFT on 3,000 frames (hop=160, dropping the 3,001st STFT frame).
  5. Power spectrum Re^2 + Im^2 -> (201, 3000).
  6. Multiply by (128, 201) Slaney Mel filterbank -> (128, 3000).
  7. log10(max(x, 1e-10)) -> max(x, global_max - 8.0) -> (x + 4.0) / 4.0.

Outputs little-endian float32 raw binary files into <out_dir>:
  - pcm.bin         (200,000 x f32, deliberately < 480,000 to exercise zero-pad)
  - mel_filters.bin (128 * 201 x f32, row-major)
  - golden_mel.bin  (128 * 3000 x f32, row-major)
"""

import os
import sys
import numpy as np

SAMPLE_RATE = 16000
N_FFT = 400
HOP_LENGTH = 160
N_MELS = 128
N_SAMPLES = 480000
N_FRAMES = N_SAMPLES // HOP_LENGTH  # 3000
N_FREQS = N_FFT // 2 + 1  # 201
TEST_PCM_LEN = 200000  # 12.5 s -> exercises active signal + zero-padding


def hz_to_mel_slaney(frequencies: np.ndarray) -> np.ndarray:
    f_min = 0.0
    f_sp = 200.0 / 3.0
    mels = (frequencies - f_min) / f_sp
    min_log_hz = 1000.0
    min_log_mel = (min_log_hz - f_min) / f_sp
    logstep = np.log(6.4) / 27.0
    log_mask = frequencies >= min_log_hz
    mels = np.where(log_mask, min_log_mel + np.log(np.maximum(frequencies, min_log_hz) / min_log_hz) / logstep, mels)
    return mels


def mel_to_hz_slaney(mels: np.ndarray) -> np.ndarray:
    f_min = 0.0
    f_sp = 200.0 / 3.0
    freqs = f_min + f_sp * mels
    min_log_hz = 1000.0
    min_log_mel = (min_log_hz - f_min) / f_sp
    logstep = np.log(6.4) / 27.0
    log_mask = mels >= min_log_mel
    freqs = np.where(log_mask, min_log_hz * np.exp(logstep * (mels - min_log_mel)), freqs)
    return freqs


def build_mel_filters(sr: int = SAMPLE_RATE, n_fft: int = N_FFT, n_mels: int = N_MELS,
                      f_min: float = 0.0, f_max: float = 8000.0) -> np.ndarray:
    n_freqs = n_fft // 2 + 1
    weights = np.zeros((n_mels, n_freqs), dtype=np.float64)
    fftfreqs = np.linspace(0.0, sr / 2.0, n_freqs, dtype=np.float64)
    min_mel = hz_to_mel_slaney(np.array(f_min, dtype=np.float64))
    max_mel = hz_to_mel_slaney(np.array(f_max, dtype=np.float64))
    mel_points = np.linspace(min_mel, max_mel, n_mels + 2, dtype=np.float64)
    mel_f = mel_to_hz_slaney(mel_points)
    fdiff = np.diff(mel_f)
    ramps = mel_f[:, None] - fftfreqs[None, :]
    for i in range(n_mels):
        lower = -ramps[i] / fdiff[i]
        upper = ramps[i + 2] / fdiff[i + 1]
        weights[i] = np.maximum(0.0, np.minimum(lower, upper))
    enorm = 2.0 / (mel_f[2 : n_mels + 2] - mel_f[:n_mels])
    weights *= enorm[:, None]
    return weights.astype(np.float32)


def generate_test_pcm(length: int = TEST_PCM_LEN) -> np.ndarray:
    t = np.arange(length, dtype=np.float64) / float(SAMPLE_RATE)
    # Multi-tone speech-like signal with chirp, AM envelope, and transients.
    env = 0.5 + 0.5 * np.sin(2.0 * np.pi * 0.8 * t)
    sig = (
        0.35 * np.sin(2.0 * np.pi * 180.0 * t)
        + 0.25 * np.sin(2.0 * np.pi * 440.0 * t + 0.3)
        + 0.20 * np.sin(2.0 * np.pi * 1200.0 * t + 1.1)
        + 0.12 * np.sin(2.0 * np.pi * 3400.0 * t + 2.0)
        + 0.08 * np.sin(2.0 * np.pi * 6500.0 * t + 0.7)
    ) * env
    # Frequency sweep from 200 Hz to 5000 Hz over the clip.
    duration = float(length) / float(SAMPLE_RATE)
    sweep_phase = 2.0 * np.pi * (200.0 * t + 0.5 * (4800.0 / duration) * t * t)
    sig += 0.15 * np.sin(sweep_phase)
    # Short impulses to exercise transient STFT behavior.
    for idx in (0, 1, 159, 160, 5000, 50000, 120000, length - 2, length - 1):
        sig[idx] += 0.4
    # Carve out a silent segment (3.0 s .. 4.0 s) to test the -8.0 floor clamp.
    sig[48000:64000] = 0.0
    return np.clip(sig, -1.0, 1.0).astype(np.float32)


def log_mel_numpy(pcm: np.ndarray, filters: np.ndarray) -> np.ndarray:
    audio = np.zeros(N_SAMPLES, dtype=np.float32)
    copy_len = min(len(pcm), N_SAMPLES)
    audio[:copy_len] = pcm[:copy_len]

    pad = N_FFT // 2
    padded = np.pad(audio, (pad, pad), mode="reflect")
    window = (0.5 * (1.0 - np.cos(2.0 * np.pi * np.arange(N_FFT, dtype=np.float64) / N_FFT))).astype(np.float32)

    frames = np.lib.stride_tricks.sliding_window_view(padded, N_FFT)[::HOP_LENGTH][:N_FRAMES]
    windowed = frames * window[None, :]
    spectrum = np.fft.rfft(windowed, n=N_FFT, axis=1)
    magnitudes = (spectrum.real ** 2 + spectrum.imag ** 2).T.astype(np.float32)  # (201, 3000)

    mel_spec = filters @ magnitudes  # (128, 3000)
    log_spec = np.log10(np.maximum(mel_spec, np.float32(1e-10)))
    log_spec = np.maximum(log_spec, log_spec.max() - np.float32(8.0))
    log_spec = (log_spec + np.float32(4.0)) / np.float32(4.0)
    return log_spec.astype(np.float32)


def try_official_whisper(pcm: np.ndarray):
    try:
        import torch  # type: ignore
        import whisper  # type: ignore
    except Exception:
        return None, None
    padded = whisper.pad_or_trim(torch.from_numpy(pcm))
    mel = whisper.log_mel_spectrogram(padded, n_mels=N_MELS).numpy().astype(np.float32)
    filters = whisper.audio.mel_filters(torch.device("cpu"), N_MELS).numpy().astype(np.float32)
    return filters, mel


def main() -> int:
    out_dir = sys.argv[1] if len(sys.argv) > 1 else "bin/whisper_mel_ref"
    os.makedirs(out_dir, exist_ok=True)

    pcm = generate_test_pcm(TEST_PCM_LEN)
    filters, golden = try_official_whisper(pcm)
    if golden is not None and filters is not None:
        backend = "openai-whisper/torch"
    else:
        backend = "numpy (Slaney + reflect + periodic Hann + rfft)"
        filters = build_mel_filters()
        golden = log_mel_numpy(pcm, filters)

    assert filters.shape == (N_MELS, N_FREQS), filters.shape
    assert golden.shape == (N_MELS, N_FRAMES), golden.shape

    pcm.astype("<f4").tofile(os.path.join(out_dir, "pcm.bin"))
    filters.astype("<f4").tofile(os.path.join(out_dir, "mel_filters.bin"))
    golden.astype("<f4").tofile(os.path.join(out_dir, "golden_mel.bin"))

    print(f"backend: {backend}")
    print(f"out_dir: {out_dir}")
    print(f"pcm:     shape={pcm.shape} min={pcm.min():.6f} max={pcm.max():.6f}")
    print(f"filters: shape={filters.shape} min={filters.min():.6f} max={filters.max():.6f} sum={filters.sum():.6f}")
    print(f"golden:  shape={golden.shape} min={golden.min():.6f} max={golden.max():.6f} mean={golden.mean():.6f}")
    print(f"golden[0, :5]: {golden[0, :5].tolist()}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
