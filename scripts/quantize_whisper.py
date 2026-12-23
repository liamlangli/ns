#!/usr/bin/env python3
"""Offline affine group quantizer for Whisper safetensors (Q4 / Q8, group=64).

Reads F32/F16/BF16 safetensors and writes an 8-byte header-padded safetensors
where eligible 2D weight tensors (dim1 % 64 == 0 and dim0 * dim1 >= 65536) are
packed little-endian into U32 under their original name, with sibling F16
`<name>.scales` and `<name>.biases` (minimum value per group) tensors.

Other tensors (1D norms/biases, Conv1D weights, embed_positions) are stored as F16.
Zero third-party dependencies beyond NumPy.
"""

import argparse
import json
import os
import struct
import sys
import numpy as np

GROUP_SIZE = 64


def read_safetensors(path):
    with open(path, "rb") as f:
        header_len_bytes = f.read(8)
        if len(header_len_bytes) != 8:
            raise ValueError("Truncated safetensors header length")
        header_len = struct.unpack("<Q", header_len_bytes)[0]
        header_json = f.read(header_len)
        header = json.loads(header_json.decode("utf-8"))
        data_start = 8 + header_len
        data = f.read()
    return header, data, data_start


def decode_tensor(raw, dtype, shape):
    if dtype == "F32":
        return np.frombuffer(raw, dtype=np.float32).reshape(shape).copy()
    if dtype == "F16":
        return np.frombuffer(raw, dtype=np.float16).reshape(shape).astype(np.float32)
    if dtype == "BF16":
        u16 = np.frombuffer(raw, dtype=np.uint16).reshape(shape)
        u32 = u16.astype(np.uint32) << 16
        return u32.view(np.float32).copy()
    raise ValueError(f"Unsupported input dtype: {dtype}")


def quantize_group_affine(w_f32, bits, group_size=GROUP_SIZE):
    rows, cols = w_f32.shape
    if cols % group_size != 0:
        raise ValueError(f"cols={cols} not divisible by group_size={group_size}")
    n_groups = cols // group_size
    qmax = float((1 << bits) - 1)
    wg = w_f32.reshape(rows, n_groups, group_size)
    w_min = np.min(wg, axis=2)
    w_max = np.max(wg, axis=2)
    scale = (w_max - w_min) / qmax
    scale = np.maximum(scale, 1e-8).astype(np.float32)
    # Match F16 scale/bias round-trip during quantization to minimize error
    scale_f16 = scale.astype(np.float16)
    bias_f16 = w_min.astype(np.float16)
    s_eff = np.maximum(scale_f16.astype(np.float32), 1e-8)
    b_eff = bias_f16.astype(np.float32)
    q = np.rint((wg - b_eff[:, :, None]) / s_eff[:, :, None])
    q = np.clip(q, 0.0, qmax).astype(np.uint32).reshape(rows, cols)

    if bits == 4:
        q_view = q.reshape(rows, cols // 8, 8)
        packed = np.zeros((rows, cols // 8), dtype=np.uint32)
        for i in range(8):
            packed |= (q_view[:, :, i] & 0xF) << (i * 4)
    elif bits == 8:
        q_view = q.reshape(rows, cols // 4, 4)
        packed = np.zeros((rows, cols // 4), dtype=np.uint32)
        for i in range(4):
            packed |= (q_view[:, :, i] & 0xFF) << (i * 8)
    else:
        raise ValueError(f"Unsupported bits: {bits}")

    return packed, scale_f16, bias_f16


def should_quantize(name, dtype, shape):
    if dtype not in ("F32", "F16", "BF16"):
        return False
    if len(shape) != 2:
        return False
    rows, cols = shape
    if cols % GROUP_SIZE != 0 or rows * cols < 65536:
        return False
    if name.endswith("embed_positions.weight"):
        return False
    return True


def write_safetensors(path, tensors, metadata=None):
    # Ensure every tensor starts on a 4-byte boundary (and pad JSON header to 8 bytes)
    offset = 0
    header = {}
    if metadata:
        header["__metadata__"] = metadata
    chunks = []
    for name, arr, dtype_str in tensors:
        raw = np.ascontiguousarray(arr).tobytes()
        pad = (4 - (len(raw) % 4)) % 4
        start = offset
        end = offset + len(raw)
        header[name] = {
            "dtype": dtype_str,
            "shape": list(arr.shape),
            "data_offsets": [start, end],
        }
        chunks.append(raw)
        if pad:
            chunks.append(b"\x00" * pad)
        offset = end + pad

    header_bytes = json.dumps(header, separators=(",", ":")).encode("utf-8")
    hpad = (8 - ((len(header_bytes) + 8) % 8)) % 8
    header_bytes += b" " * hpad

    tmp_path = path + ".tmp"
    with open(tmp_path, "wb") as f:
        f.write(struct.pack("<Q", len(header_bytes)))
        f.write(header_bytes)
        for chunk in chunks:
            f.write(chunk)
    os.replace(tmp_path, path)


def main():
    parser = argparse.ArgumentParser(description="Quantize Whisper safetensors to Q4/Q8")
    parser.add_argument("--bits", type=int, choices=[4, 8], default=4)
    parser.add_argument("--group-size", type=int, default=GROUP_SIZE)
    parser.add_argument("input", help="Input .safetensors path")
    parser.add_argument("output", help="Output .safetensors path")
    args = parser.parse_args()

    if args.group_size != GROUP_SIZE:
        raise ValueError(f"Only group_size={GROUP_SIZE} is currently supported")

    header, data, _ = read_safetensors(args.input)
    out_tensors = []
    q_count = 0
    f16_count = 0

    for name in sorted(header.keys()):
        if name == "__metadata__":
            continue
        meta = header[name]
        dtype = meta["dtype"]
        shape = meta["shape"]
        start, end = meta["data_offsets"]
        raw = data[start:end]

        if should_quantize(name, dtype, shape):
            w = decode_tensor(raw, dtype, shape)
            packed, scales, biases = quantize_group_affine(w, args.bits, args.group_size)
            out_tensors.append((name, packed, "U32"))
            out_tensors.append((name + ".scales", scales, "F16"))
            out_tensors.append((name + ".biases", biases, "F16"))
            q_count += 1
        elif dtype in ("F32", "F16", "BF16"):
            w = decode_tensor(raw, dtype, shape).astype(np.float16)
            out_tensors.append((name, w, "F16"))
            f16_count += 1
        else:
            out_tensors.append((name, np.frombuffer(raw, dtype=np.uint8), dtype))
            f16_count += 1

    metadata = {
        "format": f"ns_whisper_q{args.bits}",
        "group_size": str(args.group_size),
    }
    write_safetensors(args.output, out_tensors, metadata=metadata)
    in_mb = os.path.getsize(args.input) / (1024 * 1024)
    out_mb = os.path.getsize(args.output) / (1024 * 1024)
    print(f"Quantized Q{args.bits} (g={args.group_size}): {q_count} tensors quantized, {f16_count} kept F16")
    print(f"Size: {in_mb:.2f} MB -> {out_mb:.2f} MB ({in_mb / max(out_mb, 1e-6):.2f}x smaller)")


if __name__ == "__main__":
    main()
