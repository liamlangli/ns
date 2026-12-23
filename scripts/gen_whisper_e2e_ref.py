#!/usr/bin/env python3
"""Generate end-to-end mini Whisper checkpoint, byte-level BPE tokenizer, and Golden Reference."""

import json
import math
import os
import struct
import sys
import numpy as np

SAMPLE_RATE = 16000
N_FFT = 400
HOP_LENGTH = 160
N_MELS = 128
N_FRAMES = 64
N_SAMPLES = N_FRAMES * HOP_LENGTH  # 10240
SEQ_LEN = N_FRAMES // 2  # 32
D_MODEL = 128
N_HEADS = 2
HEAD_DIM = D_MODEL // N_HEADS  # 64
FFN_DIM = 512
ENC_LAYERS = 2
DEC_LAYERS = 2
VOCAB_SIZE = 64
MAX_POS = 24
EPS = 1e-5

TARGET_TOKENS = [1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11]  # "Hello, world!\n你好，Whisper！"
EOT_ID = 50
SOT_ID = 51
ZH_ID = 52
TRANSCRIBE_ID = 53
NO_TS_ID = 54
TS_BEGIN_ID = 55


def bytes_to_unicode():
    bs = list(range(ord("!"), ord("~") + 1)) + list(range(ord("¡"), ord("¬") + 1)) + list(range(ord("®"), ord("ÿ") + 1))
    cs = bs[:]
    n = 0
    for b in range(256):
        if b not in bs:
            bs.append(b)
            cs.append(256 + n)
            n += 1
    return dict(zip(bs, [chr(c) for c in cs]))


B2U = bytes_to_unicode()


def encode_bpe_bytes(data: bytes) -> str:
    return "".join(B2U[b] for b in data)


def build_vocab():
    # Intentionally split multi-byte UTF-8 for "你好" across 3 tokens:
    # "你" = E4 BD A0, "好" = E5 A5 BD
    vocab = {
        encode_bpe_bytes(b" "): 0,
        encode_bpe_bytes(b"Hello"): 1,
        encode_bpe_bytes(b", "): 2,
        encode_bpe_bytes(b"world"): 3,
        encode_bpe_bytes(b"!"): 4,
        encode_bpe_bytes(b"\n"): 5,
        encode_bpe_bytes(b"\xe4\xbd"): 6,       # first 2 bytes of "你"
        encode_bpe_bytes(b"\xa0\xe5"): 7,       # last byte of "你" + first byte of "好"
        encode_bpe_bytes(b"\xa5\xbd"): 8,       # last 2 bytes of "好"
        encode_bpe_bytes("，".encode("utf-8")): 9,
        encode_bpe_bytes(b"Whisper"): 10,
        encode_bpe_bytes("！".encode("utf-8")): 11,
        encode_bpe_bytes(b"foo"): 12,
        encode_bpe_bytes(b"bar"): 13,
    }
    for i in range(14, 50):
        vocab[encode_bpe_bytes(bytes([ord("a") + (i % 26)]) + str(i).encode("ascii"))] = i
    vocab["<|endoftext|>"] = EOT_ID
    vocab["<|startoftranscript|>"] = SOT_ID
    vocab["<|zh|>"] = ZH_ID
    vocab["<|transcribe|>"] = TRANSCRIBE_ID
    vocab["<|notimestamps|>"] = NO_TS_ID
    for i in range(TS_BEGIN_ID, VOCAB_SIZE):
        vocab[f"<|{(i - TS_BEGIN_ID) * 0.02:.2f}|>"] = i
    return vocab


def gelu_erf(x: np.ndarray) -> np.ndarray:
    v_erf = np.vectorize(math.erf, otypes=[np.float64])
    return 0.5 * x * (1.0 + v_erf(x / math.sqrt(2.0)))


def layer_norm(x: np.ndarray, w: np.ndarray, b: np.ndarray, eps: float = EPS) -> np.ndarray:
    mean = x.mean(axis=-1, keepdims=True)
    var = ((x - mean) ** 2).mean(axis=-1, keepdims=True)
    return (x - mean) / np.sqrt(var + eps) * w + b


def conv1d_k3_p1(x: np.ndarray, w: np.ndarray, b: np.ndarray, stride: int) -> np.ndarray:
    c_in, t_in = x.shape
    c_out = w.shape[0]
    t_out = (t_in + 2 - 3) // stride + 1
    padded = np.pad(x, ((0, 0), (1, 1)), mode="constant")
    out = np.zeros((c_out, t_out), dtype=np.float64)
    for t in range(t_out):
        window = padded[:, t * stride : t * stride + 3]
        out[:, t] = np.tensordot(w, window, axes=([1, 2], [0, 1])) + b
    return out


def mha_kv(q: np.ndarray, k: np.ndarray, v: np.ndarray, n_heads: int) -> np.ndarray:
    q_len, d = q.shape
    kv_len = k.shape[0]
    hd = d // n_heads
    qh = q.reshape(q_len, n_heads, hd).transpose(1, 0, 2)
    kh = k.reshape(kv_len, n_heads, hd).transpose(1, 0, 2)
    vh = v.reshape(kv_len, n_heads, hd).transpose(1, 0, 2)
    scores = (qh @ kh.transpose(0, 2, 1)) / math.sqrt(hd)
    scores = scores - scores.max(axis=-1, keepdims=True)
    probs = np.exp(scores)
    probs = probs / probs.sum(axis=-1, keepdims=True)
    return (probs @ vh).transpose(1, 0, 2).reshape(q_len, d)


def hz_to_mel_slaney(frequencies: np.ndarray) -> np.ndarray:
    f_sp = 200.0 / 3.0
    mels = frequencies / f_sp
    logstep = np.log(6.4) / 27.0
    return np.where(frequencies >= 1000.0, 15.0 + np.log(np.maximum(frequencies, 1000.0) / 1000.0) / logstep, mels)


def mel_to_hz_slaney(mels: np.ndarray) -> np.ndarray:
    f_sp = 200.0 / 3.0
    freqs = f_sp * mels
    logstep = np.log(6.4) / 27.0
    return np.where(mels >= 15.0, 1000.0 * np.exp(logstep * (mels - 15.0)), freqs)


def build_mel_filters() -> np.ndarray:
    n_freqs = N_FFT // 2 + 1
    weights = np.zeros((N_MELS, n_freqs), dtype=np.float64)
    fftfreqs = np.linspace(0.0, SAMPLE_RATE / 2.0, n_freqs, dtype=np.float64)
    mel_f = mel_to_hz_slaney(np.linspace(hz_to_mel_slaney(np.array(0.0)), hz_to_mel_slaney(np.array(8000.0)), N_MELS + 2))
    fdiff = np.diff(mel_f)
    ramps = mel_f[:, None] - fftfreqs[None, :]
    for i in range(N_MELS):
        weights[i] = np.maximum(0.0, np.minimum(-ramps[i] / fdiff[i], ramps[i + 2] / fdiff[i + 1]))
    weights *= (2.0 / (mel_f[2 : N_MELS + 2] - mel_f[:N_MELS]))[:, None]
    return weights.astype(np.float32)


def log_mel(pcm: np.ndarray) -> np.ndarray:
    padded = np.pad(pcm, (N_FFT // 2, N_FFT // 2), mode="reflect")
    win = (0.5 * (1.0 - np.cos(2.0 * np.pi * np.arange(N_FFT) / N_FFT))).astype(np.float32)
    frames = np.lib.stride_tricks.sliding_window_view(padded, N_FFT)[::HOP_LENGTH][:N_FRAMES] * win[None, :]
    sp = np.fft.rfft(frames, n=N_FFT, axis=1)
    power = (sp.real ** 2 + sp.imag ** 2).T.astype(np.float32)
    mel = build_mel_filters() @ power
    ls = np.log10(np.maximum(mel, np.float32(1e-10)))
    ls = np.maximum(ls, ls.max() - np.float32(8.0))
    return ((ls + np.float32(4.0)) / np.float32(4.0)).astype(np.float32)


def write_safetensors(path: str, tensors: dict[str, np.ndarray]) -> None:
    header: dict = {"__metadata__": {"format": "pt", "model": "whisper-e2e-mini"}}
    offset = 0
    blobs: list[bytes] = []
    for name, arr in tensors.items():
        raw = arr.astype("<f2").tobytes()
        header[name] = {"dtype": "F16", "shape": list(arr.shape), "data_offsets": [offset, offset + len(raw)]}
        blobs.append(raw)
        offset += len(raw)
    hb = json.dumps(header, separators=(",", ":")).encode("utf-8")
    pad = (-len(hb)) % 8
    if pad:
        hb += b" " * pad
    with open(path, "wb") as f:
        f.write(struct.pack("<Q", len(hb)))
        f.write(hb)
        for b in blobs:
            f.write(b)


def main() -> int:
    out_dir = sys.argv[1] if len(sys.argv) > 1 else "bin/whisper_e2e_ref"
    os.makedirs(out_dir, exist_ok=True)
    rng = np.random.default_rng(777)

    vocab = build_vocab()
    added_tokens = [
        {"id": EOT_ID, "content": "<|endoftext|>", "special": True},
        {"id": SOT_ID, "content": "<|startoftranscript|>", "special": True},
        {"id": ZH_ID, "content": "<|zh|>", "special": True},
        {"id": TRANSCRIBE_ID, "content": "<|transcribe|>", "special": True},
        {"id": NO_TS_ID, "content": "<|notimestamps|>", "special": True},
    ] + [{"id": i, "content": f"<|{(i - TS_BEGIN_ID) * 0.02:.2f}|>", "special": True} for i in range(TS_BEGIN_ID, VOCAB_SIZE)]

    # Escape non-ASCII in tokenizer.json to verify \uXXXX decoding in ns!
    tok_json = {"model": {"vocab": {k: v for k, v in vocab.items() if v < EOT_ID}}, "added_tokens": added_tokens}
    with open(os.path.join(out_dir, "tokenizer.json"), "w", encoding="utf-8") as f:
        json.dump(tok_json, f, ensure_ascii=True, separators=(",", ":"))
    with open(os.path.join(out_dir, "vocab.json"), "w", encoding="utf-8") as f:
        json.dump(vocab, f, ensure_ascii=False, separators=(",", ":"))

    def rand_f16(shape, scale):
        return (rng.standard_normal(shape) * scale).astype(np.float16).astype(np.float64)

    w: dict[str, np.ndarray] = {}
    w["model.encoder.conv1.weight"] = rand_f16((D_MODEL, N_MELS, 3), 0.05)
    w["model.encoder.conv1.bias"] = rand_f16((D_MODEL,), 0.02)
    w["model.encoder.conv2.weight"] = rand_f16((D_MODEL, D_MODEL, 3), 0.05)
    w["model.encoder.conv2.bias"] = rand_f16((D_MODEL,), 0.02)
    w["model.encoder.embed_positions.weight"] = rand_f16((SEQ_LEN, D_MODEL), 0.05)
    w["model.encoder.layer_norm.weight"] = (np.ones(D_MODEL) + rng.standard_normal(D_MODEL) * 0.05).astype(np.float16).astype(np.float64)
    w["model.encoder.layer_norm.bias"] = rand_f16((D_MODEL,), 0.02)
    for l in range(ENC_LAYERS):
        p = f"model.encoder.layers.{l}."
        for ln in ("self_attn_layer_norm", "final_layer_norm"):
            w[p + ln + ".weight"] = (np.ones(D_MODEL) + rng.standard_normal(D_MODEL) * 0.05).astype(np.float16).astype(np.float64)
            w[p + ln + ".bias"] = rand_f16((D_MODEL,), 0.02)
        for proj in ("q_proj", "k_proj", "v_proj", "out_proj"):
            w[p + f"self_attn.{proj}.weight"] = rand_f16((D_MODEL, D_MODEL), 0.06)
            if proj != "k_proj":
                w[p + f"self_attn.{proj}.bias"] = rand_f16((D_MODEL,), 0.02)
        w[p + "fc1.weight"] = rand_f16((FFN_DIM, D_MODEL), 0.05)
        w[p + "fc1.bias"] = rand_f16((FFN_DIM,), 0.02)
        w[p + "fc2.weight"] = rand_f16((D_MODEL, FFN_DIM), 0.03)
        w[p + "fc2.bias"] = rand_f16((D_MODEL,), 0.02)

    w["model.decoder.embed_tokens.weight"] = rand_f16((VOCAB_SIZE, D_MODEL), 0.1)
    w["model.decoder.embed_positions.weight"] = rand_f16((MAX_POS, D_MODEL), 0.05)
    w["model.decoder.layer_norm.weight"] = (np.ones(D_MODEL) + rng.standard_normal(D_MODEL) * 0.05).astype(np.float16).astype(np.float64)
    w["model.decoder.layer_norm.bias"] = rand_f16((D_MODEL,), 0.02)
    for l in range(DEC_LAYERS):
        p = f"model.decoder.layers.{l}."
        for ln in ("self_attn_layer_norm", "encoder_attn_layer_norm", "final_layer_norm"):
            w[p + ln + ".weight"] = (np.ones(D_MODEL) + rng.standard_normal(D_MODEL) * 0.05).astype(np.float16).astype(np.float64)
            w[p + ln + ".bias"] = rand_f16((D_MODEL,), 0.02)
        for attn in ("self_attn", "encoder_attn"):
            for proj in ("q_proj", "k_proj", "v_proj", "out_proj"):
                w[p + f"{attn}.{proj}.weight"] = rand_f16((D_MODEL, D_MODEL), 0.06)
                if proj != "k_proj":
                    w[p + f"{attn}.{proj}.bias"] = rand_f16((D_MODEL,), 0.02)
        w[p + "fc1.weight"] = rand_f16((FFN_DIM, D_MODEL), 0.05)
        w[p + "fc1.bias"] = rand_f16((FFN_DIM,), 0.02)
        w[p + "fc2.weight"] = rand_f16((D_MODEL, FFN_DIM), 0.03)
        w[p + "fc2.bias"] = rand_f16((D_MODEL,), 0.02)

    t = np.arange(N_SAMPLES, dtype=np.float64) / SAMPLE_RATE
    pcm = (0.4 * np.sin(2 * np.pi * 440.0 * t) + 0.25 * np.sin(2 * np.pi * 1200.0 * t)).astype(np.float32)

    # Full forward pass in float64 to capture exact greedy tokens & verify margins.
    mel = log_mel(pcm).astype(np.float64)
    x = gelu_erf(conv1d_k3_p1(mel, w["model.encoder.conv1.weight"], w["model.encoder.conv1.bias"], 1))
    x = gelu_erf(conv1d_k3_p1(x, w["model.encoder.conv2.weight"], w["model.encoder.conv2.bias"], 2))
    x = x.T + w["model.encoder.embed_positions.weight"]
    for l in range(ENC_LAYERS):
        p = f"model.encoder.layers.{l}."
        h = layer_norm(x, w[p + "self_attn_layer_norm.weight"], w[p + "self_attn_layer_norm.bias"])
        q = h @ w[p + "self_attn.q_proj.weight"].T + w[p + "self_attn.q_proj.bias"]
        k = h @ w[p + "self_attn.k_proj.weight"].T
        v = h @ w[p + "self_attn.v_proj.weight"].T + w[p + "self_attn.v_proj.bias"]
        x = x + (mha_kv(q, k, v, N_HEADS) @ w[p + "self_attn.out_proj.weight"].T + w[p + "self_attn.out_proj.bias"])
        h = layer_norm(x, w[p + "final_layer_norm.weight"], w[p + "final_layer_norm.bias"])
        h = gelu_erf(h @ w[p + "fc1.weight"].T + w[p + "fc1.bias"])
        x = x + (h @ w[p + "fc2.weight"].T + w[p + "fc2.bias"])
    enc_out = layer_norm(x, w["model.encoder.layer_norm.weight"], w["model.encoder.layer_norm.bias"])

    cross_k = [enc_out @ w[f"model.decoder.layers.{l}.encoder_attn.k_proj.weight"].T for l in range(DEC_LAYERS)]
    cross_v = [enc_out @ w[f"model.decoder.layers.{l}.encoder_attn.v_proj.weight"].T + w[f"model.decoder.layers.{l}.encoder_attn.v_proj.bias"] for l in range(DEC_LAYERS)]
    self_k = [np.zeros((MAX_POS, D_MODEL), dtype=np.float64) for _ in range(DEC_LAYERS)]
    self_v = [np.zeros((MAX_POS, D_MODEL), dtype=np.float64) for _ in range(DEC_LAYERS)]

    def step_dec(tok_id: int, pos: int) -> np.ndarray:
        h0 = w["model.decoder.embed_tokens.weight"][tok_id] + w["model.decoder.embed_positions.weight"][pos]
        for l in range(DEC_LAYERS):
            p = f"model.decoder.layers.{l}."
            h = layer_norm(h0, w[p + "self_attn_layer_norm.weight"], w[p + "self_attn_layer_norm.bias"])
            q = (h @ w[p + "self_attn.q_proj.weight"].T + w[p + "self_attn.q_proj.bias"])[None, :]
            self_k[l][pos] = h @ w[p + "self_attn.k_proj.weight"].T
            self_v[l][pos] = h @ w[p + "self_attn.v_proj.weight"].T + w[p + "self_attn.v_proj.bias"]
            a = mha_kv(q, self_k[l][: pos + 1], self_v[l][: pos + 1], N_HEADS)[0]
            h0 = h0 + (a @ w[p + "self_attn.out_proj.weight"].T + w[p + "self_attn.out_proj.bias"])
            h = layer_norm(h0, w[p + "encoder_attn_layer_norm.weight"], w[p + "encoder_attn_layer_norm.bias"])
            q = (h @ w[p + "encoder_attn.q_proj.weight"].T + w[p + "encoder_attn.q_proj.bias"])[None, :]
            a = mha_kv(q, cross_k[l], cross_v[l], N_HEADS)[0]
            h0 = h0 + (a @ w[p + "encoder_attn.out_proj.weight"].T + w[p + "encoder_attn.out_proj.bias"])
            h = layer_norm(h0, w[p + "final_layer_norm.weight"], w[p + "final_layer_norm.bias"])
            h = gelu_erf(h @ w[p + "fc1.weight"].T + w[p + "fc1.bias"])
            h0 = h0 + (h @ w[p + "fc2.weight"].T + w[p + "fc2.bias"])
        h0 = layer_norm(h0, w["model.decoder.layer_norm.weight"], w["model.decoder.layer_norm.bias"])
        return h0 @ w["model.decoder.embed_tokens.weight"].T

    prompt = [SOT_ID, ZH_ID, TRANSCRIBE_ID, NO_TS_ID]
    logits = None
    for pos, tid in enumerate(prompt):
        logits = step_dec(tid, pos)
    pos = len(prompt) - 1
    gen_ids = []
    min_margin = 1e9
    for step in range(8):
        masked = logits.copy()
        if step == 0:
            masked[EOT_ID] = -1e9
            masked[0] = -1e9  # space token
        for sid in range(EOT_ID, VOCAB_SIZE):
            if sid != EOT_ID:
                masked[sid] = -1e9
        order = np.argsort(masked)[::-1]
        margin = float(masked[order[0]] - masked[order[1]])
        min_margin = min(min_margin, margin)
        nxt = int(order[0])
        if nxt == EOT_ID:
            break
        gen_ids.append(nxt)
        if step + 1 < 8:
            pos += 1
            logits = step_dec(nxt, pos)

    st_path = os.path.join(out_dir, "mini_whisper.safetensors")
    write_safetensors(st_path, w)
    pcm.astype("<f4").tofile(os.path.join(out_dir, "pcm.bin"))
    np.array(gen_ids, dtype="<i4").tofile(os.path.join(out_dir, "golden_tokens.bin"))

    print(f"wrote {st_path} ({os.path.getsize(st_path)} bytes)")
    print(f"golden greedy tokens ({len(gen_ids)}): {gen_ids}  min_margin={min_margin:.6f}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
