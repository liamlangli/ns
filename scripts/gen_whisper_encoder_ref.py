#!/usr/bin/env python3
"""Generate a deterministic mini Whisper Encoder safetensors checkpoint and Golden Reference."""

import json
import math
import os
import struct
import sys
import numpy as np

N_MELS = 128
N_FRAMES = 64
SEQ_LEN = N_FRAMES // 2  # 32
D_MODEL = 128
N_HEADS = 2
HEAD_DIM = D_MODEL // N_HEADS  # 64
FFN_DIM = 512
N_LAYERS = 2
EPS = 1e-5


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
        window = padded[:, t * stride : t * stride + 3]  # (C_in, 3)
        out[:, t] = np.tensordot(w, window, axes=([1, 2], [0, 1])) + b
    return out


def mha_self(q: np.ndarray, k: np.ndarray, v: np.ndarray, n_heads: int) -> np.ndarray:
    t, d = q.shape
    hd = d // n_heads
    qh = q.reshape(t, n_heads, hd).transpose(1, 0, 2)
    kh = k.reshape(t, n_heads, hd).transpose(1, 0, 2)
    vh = v.reshape(t, n_heads, hd).transpose(1, 0, 2)
    scores = (qh @ kh.transpose(0, 2, 1)) / math.sqrt(hd)
    scores = scores - scores.max(axis=-1, keepdims=True)
    probs = np.exp(scores)
    probs = probs / probs.sum(axis=-1, keepdims=True)
    out = (probs @ vh).transpose(1, 0, 2).reshape(t, d)
    return out


def write_safetensors(path: str, tensors: dict[str, np.ndarray]) -> None:
    header: dict = {"__metadata__": {"format": "pt", "model": "whisper-mini-encoder-test"}}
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
    out_dir = sys.argv[1] if len(sys.argv) > 1 else "bin/whisper_encoder_ref"
    os.makedirs(out_dir, exist_ok=True)
    rng = np.random.default_rng(42)

    def rand_f16(shape, scale):
        return (rng.standard_normal(shape) * scale).astype(np.float16).astype(np.float64)

    weights: dict[str, np.ndarray] = {}
    weights["model.encoder.conv1.weight"] = rand_f16((D_MODEL, N_MELS, 3), 0.05)
    weights["model.encoder.conv1.bias"] = rand_f16((D_MODEL,), 0.02)
    weights["model.encoder.conv2.weight"] = rand_f16((D_MODEL, D_MODEL, 3), 0.05)
    weights["model.encoder.conv2.bias"] = rand_f16((D_MODEL,), 0.02)
    weights["model.encoder.embed_positions.weight"] = rand_f16((SEQ_LEN, D_MODEL), 0.05)
    weights["model.encoder.layer_norm.weight"] = (np.ones(D_MODEL) + rng.standard_normal(D_MODEL) * 0.05).astype(np.float16).astype(np.float64)
    weights["model.encoder.layer_norm.bias"] = rand_f16((D_MODEL,), 0.02)

    for layer in range(N_LAYERS):
        p = f"model.encoder.layers.{layer}."
        weights[p + "self_attn_layer_norm.weight"] = (np.ones(D_MODEL) + rng.standard_normal(D_MODEL) * 0.05).astype(np.float16).astype(np.float64)
        weights[p + "self_attn_layer_norm.bias"] = rand_f16((D_MODEL,), 0.02)
        weights[p + "self_attn.q_proj.weight"] = rand_f16((D_MODEL, D_MODEL), 0.06)
        weights[p + "self_attn.q_proj.bias"] = rand_f16((D_MODEL,), 0.02)
        weights[p + "self_attn.k_proj.weight"] = rand_f16((D_MODEL, D_MODEL), 0.06)
        # Note: official Whisper has no k_proj.bias!
        weights[p + "self_attn.v_proj.weight"] = rand_f16((D_MODEL, D_MODEL), 0.06)
        weights[p + "self_attn.v_proj.bias"] = rand_f16((D_MODEL,), 0.02)
        weights[p + "self_attn.out_proj.weight"] = rand_f16((D_MODEL, D_MODEL), 0.06)
        weights[p + "self_attn.out_proj.bias"] = rand_f16((D_MODEL,), 0.02)
        weights[p + "final_layer_norm.weight"] = (np.ones(D_MODEL) + rng.standard_normal(D_MODEL) * 0.05).astype(np.float16).astype(np.float64)
        weights[p + "final_layer_norm.bias"] = rand_f16((D_MODEL,), 0.02)
        weights[p + "fc1.weight"] = rand_f16((FFN_DIM, D_MODEL), 0.05)
        weights[p + "fc1.bias"] = rand_f16((FFN_DIM,), 0.02)
        weights[p + "fc2.weight"] = rand_f16((D_MODEL, FFN_DIM), 0.03)
        weights[p + "fc2.bias"] = rand_f16((D_MODEL,), 0.02)

    mel = (rng.standard_normal((N_MELS, N_FRAMES)) * 0.5).astype(np.float32)

    # Forward pass in float64 using the exact quantized float16 weights.
    x = gelu_erf(conv1d_k3_p1(mel.astype(np.float64), weights["model.encoder.conv1.weight"], weights["model.encoder.conv1.bias"], 1))
    x = gelu_erf(conv1d_k3_p1(x, weights["model.encoder.conv2.weight"], weights["model.encoder.conv2.bias"], 2))
    x = x.T + weights["model.encoder.embed_positions.weight"]

    for layer in range(N_LAYERS):
        p = f"model.encoder.layers.{layer}."
        residual = x
        h = layer_norm(x, weights[p + "self_attn_layer_norm.weight"], weights[p + "self_attn_layer_norm.bias"])
        q = h @ weights[p + "self_attn.q_proj.weight"].T + weights[p + "self_attn.q_proj.bias"]
        k = h @ weights[p + "self_attn.k_proj.weight"].T
        v = h @ weights[p + "self_attn.v_proj.weight"].T + weights[p + "self_attn.v_proj.bias"]
        attn = mha_self(q, k, v, N_HEADS)
        x = residual + (attn @ weights[p + "self_attn.out_proj.weight"].T + weights[p + "self_attn.out_proj.bias"])

        residual = x
        h = layer_norm(x, weights[p + "final_layer_norm.weight"], weights[p + "final_layer_norm.bias"])
        h = gelu_erf(h @ weights[p + "fc1.weight"].T + weights[p + "fc1.bias"])
        x = residual + (h @ weights[p + "fc2.weight"].T + weights[p + "fc2.bias"])

    golden = layer_norm(x, weights["model.encoder.layer_norm.weight"], weights["model.encoder.layer_norm.bias"]).astype(np.float32)

    st_path = os.path.join(out_dir, "mini_encoder.safetensors")
    write_safetensors(st_path, weights)
    mel.astype("<f4").tofile(os.path.join(out_dir, "input_mel.bin"))
    golden.astype("<f4").tofile(os.path.join(out_dir, "golden_enc.bin"))

    print(f"wrote {st_path} ({os.path.getsize(st_path)} bytes, {len(weights)} tensors)")
    print(f"input_mel: shape={mel.shape} min={mel.min():.4f} max={mel.max():.4f}")
    print(f"golden:    shape={golden.shape} min={golden.min():.4f} max={golden.max():.4f} mean={golden.mean():.4f}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
