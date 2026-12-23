#!/usr/bin/env python3
"""Generate test .safetensors fixtures for zero-copy mmap + Metal GPU verification."""

import json
import os
import struct
import sys
import numpy as np


def write_safetensors(path: str, tensors: list, metadata: dict | None = None) -> None:
    header: dict = {}
    if metadata is not None:
        header["__metadata__"] = metadata
    offset = 0
    blobs: list[bytes] = []
    for name, dtype_str, shape, raw in tensors:
        end = offset + len(raw)
        header[name] = {
            "dtype": dtype_str,
            "shape": list(shape),
            "data_offsets": [offset, end],
        }
        blobs.append(raw)
        offset = end
    header_bytes = json.dumps(header, separators=(",", ":")).encode("utf-8")
    # Match HuggingFace safetensors writer: pad JSON header with spaces to 8-byte alignment.
    pad = (-len(header_bytes)) % 8
    if pad:
        header_bytes += b" " * pad
    with open(path, "wb") as f:
        f.write(struct.pack("<Q", len(header_bytes)))
        f.write(header_bytes)
        for b in blobs:
            f.write(b)


def f32_to_bf16_bytes(arr: np.ndarray) -> bytes:
    u32 = arr.astype("<f4").view("<u4")
    bf16 = (u32 >> 16).astype("<u2")
    return bf16.tobytes()


def main() -> int:
    out_dir = sys.argv[1] if len(sys.argv) > 1 else "bin/safetensors_test"
    os.makedirs(out_dir, exist_ok=True)

    # 1. F16 conv1.weight [4, 3, 3] (36 elems, 72 bytes, aligned % 4 == 0)
    conv1_w = np.array([(i - 18) * 0.125 for i in range(36)], dtype="<f2")
    # 2. F16 conv1.bias [3] (3 elems, 6 bytes -> intentionally leaves offset % 4 == 2!)
    conv1_b = np.array([0.5, -1.25, 2.0], dtype="<f2")
    # 3. F16 q_proj.weight [4, 4] (starts at byte_offset % 4 == 2 -> elem_bias == 1!)
    q_proj_w = np.array([(i + 1) * 0.25 for i in range(16)], dtype="<f2")
    # 4. BF16 layer_norm.weight [8] (exact bf16 powers/halves)
    ln_w = np.array([1.0, 2.0, -0.5, 0.25, 4.0, -8.0, 0.125, 3.5], dtype="<f4")
    # 5. F32 embed_positions.weight [4, 4]
    emb_w = np.array([(i - 7) * 0.5 for i in range(16)], dtype="<f4")
    # 6. Large 16 MiB F16 tensor [2048, 4096] (exercises multi-page demand-paged mmap)
    large_w = np.zeros((2048, 4096), dtype="<f2")
    large_w[0, 0] = np.float16(1.5)
    large_w[0, 1] = np.float16(-2.5)
    large_w[1024, 2048] = np.float16(3.25)
    large_w[2047, 4094] = np.float16(-4.75)
    large_w[2047, 4095] = np.float16(6.5)

    good_path = os.path.join(out_dir, "test.safetensors")
    metadata = {
        "format": "pt",
        "model": "whisper-large-v3-turbo-test",
        "escaped": 'a"b\\c',
    }
    write_safetensors(
        good_path,
        [
            ("model.encoder.conv1.weight", "F16", [4, 3, 3], conv1_w.tobytes()),
            ("model.encoder.embed_positions.weight", "F32", [4, 4], emb_w.tobytes()),
            ("model.encoder.conv1.bias", "F16", [3], conv1_b.tobytes()),
            ("model.encoder.layers.0.self_attn.q_proj.weight", "F16", [4, 4], q_proj_w.tobytes()),
            ("model.encoder.layer_norm.weight", "BF16", [8], f32_to_bf16_bytes(ln_w)),
            ("model.large_weight", "F16", [2048, 4096], large_w.tobytes()),
        ],
        metadata=metadata,
    )

    # Corrupt fixture: data_offsets go past EOF.
    bad_path = os.path.join(out_dir, "bad.safetensors")
    bad_header = json.dumps(
        {"bad": {"dtype": "F32", "shape": [4], "data_offsets": [0, 16]}},
        separators=(",", ":"),
    ).encode("utf-8")
    with open(bad_path, "wb") as f:
        f.write(struct.pack("<Q", len(bad_header)))
        f.write(bad_header)
        f.write(b"\x00" * 8)  # truncated

    print(f"wrote {good_path} ({os.path.getsize(good_path)} bytes)")
    print(f"wrote {bad_path} ({os.path.getsize(bad_path)} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
