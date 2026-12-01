#!/usr/bin/env python3
"""Compare timed dispatch with a prepacked upload/dispatch/readback round trip."""
import argparse
import json
import platform
import statistics
import struct
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
FIXTURE = ROOT / "test/compute_parity"


def run(*args, cwd=ROOT):
    return subprocess.check_output(args, cwd=cwd, text=True)


FP4_MIDPOINTS = (
    0x3E800000,
    0x3F400000,
    0x3FA00000,
    0x3FE00000,
    0x40200000,
    0x40600000,
    0x40A00000,
)


def encode_fp4(bits):
    magnitude = bits & 0x7FFFFFFF
    if magnitude > 0x7F800000:
        return 7
    code = (bits >> 28) & 8
    for idx, midpoint in enumerate(FP4_MIDPOINTS):
        if magnitude > midpoint or (magnitude == midpoint and (idx & 1)):
            code += 1
    return code


def pack_fp4(f32_bytes):
    codes = [encode_fp4(bits) for bits, in struct.iter_unpack("<I", f32_bytes)]
    words = []
    for base in range(0, len(codes), 8):
        word = 0
        for lane, code in enumerate(codes[base : base + 8]):
            word |= code << (lane * 4)
        words.append(struct.pack("<I", word))
    return b"".join(words)


def write_matrix(out, suffix, rows, columns, stride, seed):
    f32 = b"".join(
        struct.pack("<f", ((row * 13 + col * seed) % 29 - 14) / 19 if col < columns else 8192)
        for row in range(rows)
        for col in range(stride)
    )
    (out / f"f32-{suffix}.bin").write_bytes(f32)
    half = b"".join(struct.pack("<e", value) for value, in struct.iter_unpack("<f", f32))
    brain = b"".join(
        struct.pack("<H", (bits + 0x7FFF + ((bits >> 16) & 1)) >> 16)
        for bits, in struct.iter_unpack("<I", f32)
    )
    fp4 = pack_fp4(f32)
    for kind, packed in (("f16", half), ("bf16", brain), ("fp4", fp4)):
        (out / f"{kind}-{suffix}.bin").write_bytes(packed + bytes((-len(packed)) % 4))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ns", type=Path, default=ROOT / "bin/ns")
    parser.add_argument("--chrome", type=Path, required=True)
    parser.add_argument("--rounds", type=int, default=11)
    args = parser.parse_args()
    if args.rounds < 3:
        parser.error("--rounds must be at least 3")
    ns = args.ns.resolve()
    out = ROOT / "bin/matmul-bench"
    out.mkdir(parents=True, exist_ok=True)
    rows, inner, columns = 513, 519, 509
    a_stride, b_stride, c_stride = 525, 515, 517
    variants = [
        {"format": fmt, "entry": "cs_tiled_matmul" + suffix}
        for fmt, suffix in (("f32", ""), ("f16", "_f16"), ("bf16", "_bf16"), ("fp4", "_fp4"))
    ]
    spec = {"dims": [rows, inner, columns, a_stride, b_stride, c_stride],
            "variants": variants, "rounds": args.rounds}
    (out / "case.json").write_text(json.dumps(spec))
    write_matrix(out, "a", rows, inner, a_stride, 7)
    write_matrix(out, "b", inner, columns, b_stride, 11)

    results = {}
    if platform.system() == "Darwin":
        combined = out / "matmul.ns"
        combined.write_text("\n".join((FIXTURE / "src" / name).read_text()
                                     for name in ("workgroup_reduce.ns", "ml_kernels.ns")))
        for variant in variants:
            run(ns, "--shader", "msl", "--entry", variant["entry"], combined,
                "-o", out / f'{variant["format"]}.msl')
        harness = out / "matmul-metal"
        run("xcrun", "clang", "-O2", "-fobjc-arc", "-framework", "Metal", "-framework", "Foundation",
            ROOT / "bench/ml/metal.m", "-o", harness)
        results["Metal"] = json.loads(run(harness, out))

    run(ns, "build", "vector_web", cwd=FIXTURE)
    browser = run("node", FIXTURE / "webgpu.mjs", args.chrome, FIXTURE / "bin/vector_web", out)
    results["WebGPU"] = json.loads(browser.splitlines()[-1])
    report = {**spec, "results": results}
    (out / "results.json").write_text(json.dumps(report, indent=2) + "\n")
    print(f"{rows}x{inner} · {inner}x{columns}, {args.rounds} measured rounds per variant")
    print(f"{'backend':<8} {'input':<6} {'decode':<18} {'GPU ms':>10} {'wall ms':>10}")
    for backend, result in results.items():
        for job in result["results"]:
            samples = [sample for sample in job["gpu_ms"] if sample is not None]
            gpu = f"{statistics.median(samples):.3f}" if samples else "n/a"
            wall = statistics.median(job["e2e_ms"])
            print(f'{backend:<8} {job["format"]:<6} {job["decode"]:<18} {gpu:>10} {wall:10.3f}')


if __name__ == "__main__":
    main()
