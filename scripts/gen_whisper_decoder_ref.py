#!/usr/bin/env python3
"""Generate a deterministic mini Whisper Decoder safetensors checkpoint and 5-step KV-cache Golden Reference."""

import json
import math
import os
import struct
import sys
import numpy as np

VOCAB_SIZE = 256
MAX_POS = 16
ENC_SEQ = 32
D_MODEL = 128
N_HEADS = 2
HEAD_DIM = D_MODEL // N_HEADS  # 64
FFN_DIM = 512
N_LAYERS = 2
EPS = 1e-5
TOKENS = [10, 42, 7, 199, 3]


def gelu_erf(x: np.ndarray) -> np.ndarray:
    v_erf = np.vectorize(math.erf, otypes=[np.float64])
    return 0.5 * x * (1.0 + v_erf(x / math.sqrt(2.0)))


def layer_norm(x: np.ndarray, w: np.ndarray, b: np.ndarray, eps: float = EPS) -> np.ndarray:
    mean = x.mean(axis=-1, keepdims=True)
    var = ((x - mean) ** 2).mean(axis=-1, keepdims=True)
    return (x - mean) / np.sqrt(var + eps) * w + b


def mha_kv(q: np.ndarray, k: np.ndarray, v: np.ndarray, n_heads: int) -> np.ndarray:
    hd = q.shape[0] // n_heads
    kv_len = k.shape[0]
    qh = q.reshape(n_heads, hd)
    kh = k.reshape(kv_len, n_heads, hd).transpose(1, 0, 2)
    vh = v.reshape(kv_len, n_heads, hd).transpose(1, 0, 2)
    scores = np.einsum("hd,hkd->hk", qh, kh) / math.sqrt(hd)
    scores = scores - scores.max(axis=-1, keepdims=True)
    probs = np.exp(scores)
    probs = probs / probs.sum(axis=-1, keepdims=True)
    out = np.einsum("hk,hkd->hd", probs, vh).reshape(q.shape[0])
    return out


def write_safetensors(path: str, tensors: dict[str, np.ndarray]) -> None:
    header: dict = {"__metadata__": {"format": "pt", "model": "whisper-mini-decoder-test"}}
    offset = 0
    blobs: list[bytes] = []
    for name, arr in tensors.items():
        raw = arr.astype("<f2").tobytes()
        header[name] = {
            "dtype": "F16",
            "shape": list(arr.shape),
            "data_offsets": [offset, offset + len(raw)],
        }
        blobs.append(raw)
        offset += len(raw)
    header_bytes = json.dumps(header, separators=(",", ":")).encode("utf-8")
    pad = (-len(header_bytes)) % 8
    if pad:
        header_bytes += b" " * pad
    with open(path, "wb") as f:
        f.write(struct.pack("<Q", len(header_bytes)))
        f.write(header_bytes)
        for blob in blobs:
            f.write(blob)


def main() -> int:
    out_dir = sys.argv[1] if len(sys.argv) > 1 else "bin/whisper_decoder_ref"
    os.makedirs(out_dir, exist_ok=True)
    rng = np.random.default_rng(123)

    def rand_f16(shape, scale):
        return (rng.standard_normal(shape) * scale).astype(np.float16).astype(np.float64)

    w: dict[str, np.ndarray] = {}
    w["model.decoder.embed_tokens.weight"] = rand_f16((VOCAB_SIZE, D_MODEL), 0.1)
    w["model.decoder.embed_positions.weight"] = rand_f16((MAX_POS, D_MODEL), 0.05)
    w["model.decoder.layer_norm.weight"] = (np.ones(D_MODEL) + rng.standard_normal(D_MODEL) * 0.05).astype(np.float16).astype(np.float64)
    w["model.decoder.layer_norm.bias"] = rand_f16((D_MODEL,), 0.02)

    for layer in range(N_LAYERS):
        p = f"model.decoder.layers.{layer}."
        for ln in ("self_attn_layer_norm", "encoder_attn_layer_norm", "final_layer_norm"):
            w[p + ln + ".weight"] = (np.ones(D_MODEL) + rng.standard_normal(D_MODEL) * 0.05).astype(np.float16).astype(np.float64)
            w[p + ln + ".bias"] = rand_f16((D_MODEL,), 0.02)
        for attn in ("self_attn", "encoder_attn"):
            w[p + attn + ".q_proj.weight"] = rand_f16((D_MODEL, D_MODEL), 0.06)
            w[p + attn + ".q_proj.bias"] = rand_f16((D_MODEL,), 0.02)
            w[p + attn + ".k_proj.weight"] = rand_f16((D_MODEL, D_MODEL), 0.06)
            # Note: official Whisper has no k_proj.bias!
            w[p + attn + ".v_proj.weight"] = rand_f16((D_MODEL, D_MODEL), 0.06)
            w[p + attn + ".v_proj.bias"] = rand_f16((D_MODEL,), 0.02)
            w[p + attn + ".out_proj.weight"] = rand_f16((D_MODEL, D_MODEL), 0.06)
            w[p + attn + ".out_proj.bias"] = rand_f16((D_MODEL,), 0.02)
        w[p + "fc1.weight"] = rand_f16((FFN_DIM, D_MODEL), 0.05)
        w[p + "fc1.bias"] = rand_f16((FFN_DIM,), 0.02)
        w[p + "fc2.weight"] = rand_f16((D_MODEL, FFN_DIM), 0.03)
        w[p + "fc2.bias"] = rand_f16((D_MODEL,), 0.02)

    enc_out = (rng.standard_normal((ENC_SEQ, D_MODEL)) * 0.5).astype(np.float32)
    enc64 = enc_out.astype(np.float64)

    cross_k = [enc64 @ w[f"model.decoder.layers.{l}.encoder_attn.k_proj.weight"].T for l in range(N_LAYERS)]
    cross_v = [enc64 @ w[f"model.decoder.layers.{l}.encoder_attn.v_proj.weight"].T + w[f"model.decoder.layers.{l}.encoder_attn.v_proj.bias"] for l in range(N_LAYERS)]
    self_k = [np.zeros((MAX_POS, D_MODEL), dtype=np.float64) for _ in range(N_LAYERS)]
    self_v = [np.zeros((MAX_POS, D_MODEL), dtype=np.float64) for _ in range(N_LAYERS)]

    golden_logits = np.zeros((len(TOKENS), VOCAB_SIZE), dtype=np.float32)
    for pos, tok in enumerate(TOKENS):
        x = w["model.decoder.embed_tokens.weight"][tok] + w["model.decoder.embed_positions.weight"][pos]
        for l in range(N_LAYERS):
            p = f"model.decoder.layers.{l}."
            h = layer_norm(x, w[p + "self_attn_layer_norm.weight"], w[p + "self_attn_layer_norm.bias"])
            q = h @ w[p + "self_attn.q_proj.weight"].T + w[p + "self_attn.q_proj.bias"]
            self_k[l][pos] = h @ w[p + "self_attn.k_proj.weight"].T
            self_v[l][pos] = h @ w[p + "self_attn.v_proj.weight"].T + w[p + "self_attn.v_proj.bias"]
            a = mha_kv(q, self_k[l][: pos + 1], self_v[l][: pos + 1], N_HEADS)
            x = x + (a @ w[p + "self_attn.out_proj.weight"].T + w[p + "self_attn.out_proj.bias"])

            h = layer_norm(x, w[p + "encoder_attn_layer_norm.weight"], w[p + "encoder_attn_layer_norm.bias"])
            q = h @ w[p + "encoder_attn.q_proj.weight"].T + w[p + "encoder_attn.q_proj.bias"]
            a = mha_kv(q, cross_k[l], cross_v[l], N_HEADS)
            x = x + (a @ w[p + "encoder_attn.out_proj.weight"].T + w[p + "encoder_attn.out_proj.bias"])

            h = layer_norm(x, w[p + "final_layer_norm.weight"], w[p + "final_layer_norm.bias"])
            h = gelu_erf(h @ w[p + "fc1.weight"].T + w[p + "fc1.bias"])
            x = x + (h @ w[p + "fc2.weight"].T + w[p + "fc2.bias"])

        x = layer_norm(x, w["model.decoder.layer_norm.weight"], w["model.decoder.layer_norm.bias"])
        logits = x @ w["model.decoder.embed_tokens.weight"].T
        golden_logits[pos] = logits.astype(np.float32)

    st_path = os.path.join(out_dir, "mini_decoder.safetensors")
    write_safetensors(st_path, w)
    enc_out.astype("<f4").tofile(os.path.join(out_dir, "enc_out.bin"))
    golden_logits.astype("<f4").tofile(os.path.join(out_dir, "golden_logits.bin"))

    print(f"wrote {st_path} ({os.path.getsize(st_path)} bytes, {len(w)} tensors)")
    print(f"argmax per step: {[int(golden_logits[i].argmax()) for i in range(len(TOKENS))]}")
    print(f"logits min={golden_logits.min():.4f} max={golden_logits.max():.4f}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
