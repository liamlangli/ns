#!/usr/bin/env python3
"""Generate mini Q4/Q8 safetensors and NumPy Golden References for whisper_quant_test.ns."""

import os
import struct
import sys
import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from quantize_whisper import quantize_group_affine, write_safetensors

OUT_DIR = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "bin", "whisper_quant_test")


def dequant_affine(packed, scales_f16, biases_f16, bits, group_size=64):
    rows = packed.shape[0]
    if bits == 4:
        cols = packed.shape[1] * 8
        q = np.zeros((rows, cols // 8, 8), dtype=np.float32)
        for i in range(8):
            q[:, :, i] = ((packed >> (i * 4)) & 0xF).astype(np.float32)
        q = q.reshape(rows, cols)
    else:
        cols = packed.shape[1] * 4
        q = np.zeros((rows, cols // 4, 4), dtype=np.float32)
        for i in range(4):
            q[:, :, i] = ((packed >> (i * 8)) & 0xFF).astype(np.float32)
        q = q.reshape(rows, cols)
    s = scales_f16.astype(np.float32)
    b = biases_f16.astype(np.float32)
    qg = q.reshape(rows, cols // group_size, group_size)
    return (qg * s[:, :, None] + b[:, :, None]).reshape(rows, cols)


def write_f32(path, arr):
    with open(path, "wb") as f:
        f.write(np.ascontiguousarray(arr, dtype=np.float32).tobytes())


def main():
    os.makedirs(OUT_DIR, exist_ok=True)
    rng = np.random.default_rng(42)
    m, n, k = 12, 72, 128
    x = rng.normal(0.0, 0.5, size=(m, k)).astype(np.float32)
    w = rng.normal(0.0, 0.3, size=(n, k)).astype(np.float32)
    b = rng.normal(0.0, 0.1, size=(n,)).astype(np.float32)
    pos = rng.normal(0.0, 0.2, size=(16, k)).astype(np.float32)

    tensors = []
    # Q4 weight
    q4_p, q4_s, q4_z = quantize_group_affine(w, 4, 64)
    w_q4_ref = dequant_affine(q4_p, q4_s, q4_z, 4, 64)
    tensors.append(("w_q4", q4_p, "U32"))
    tensors.append(("w_q4.scales", q4_s, "F16"))
    tensors.append(("w_q4.biases", q4_z, "F16"))

    # Q8 weight
    q8_p, q8_s, q8_z = quantize_group_affine(w, 8, 64)
    w_q8_ref = dequant_affine(q8_p, q8_s, q8_z, 8, 64)
    tensors.append(("w_q8", q8_p, "U32"))
    tensors.append(("w_q8.scales", q8_s, "F16"))
    tensors.append(("w_q8.biases", q8_z, "F16"))

    tensors.append(("bias", b.astype(np.float16), "F16"))
    tensors.append(("pos", pos.astype(np.float16), "F16"))

    st_path = os.path.join(OUT_DIR, "quant_test.safetensors")
    write_safetensors(st_path, tensors, metadata={"format": "test"})

    y_q4_lin = x @ w_q4_ref.T + b[None, :]
    y_q8_lin = x @ w_q8_ref.T + b[None, :]
    y_q4_mv = x[0] @ w_q4_ref.T + b
    y_q8_mv = x[0] @ w_q8_ref.T + b
    y_q4_emb = w_q4_ref[5] + pos[3]

    write_f32(os.path.join(OUT_DIR, "x.f32"), x)
    write_f32(os.path.join(OUT_DIR, "y_q4_lin.f32"), y_q4_lin)
    write_f32(os.path.join(OUT_DIR, "y_q8_lin.f32"), y_q8_lin)
    write_f32(os.path.join(OUT_DIR, "y_q4_mv.f32"), y_q4_mv)
    write_f32(os.path.join(OUT_DIR, "y_q8_mv.f32"), y_q8_mv)
    write_f32(os.path.join(OUT_DIR, "y_q4_emb.f32"), y_q4_emb)

    # Also verify quantization error relative to FP32 weight
    q4_rmse = float(np.sqrt(np.mean((w - w_q4_ref) ** 2)))
    q8_rmse = float(np.sqrt(np.mean((w - w_q8_ref) ** 2)))
    print(f"Generated {st_path} (q4_rmse={q4_rmse:.5f}, q8_rmse={q8_rmse:.5f})")


if __name__ == "__main__":
    main()
