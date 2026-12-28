"""Bake the typed nsc compute kernels with the SDK's own shader emitter.

The optional file beside the executable is a sequence of little-endian
records, each followed by its SM 5.1 bytecode and optional constant buffer.
See dx12_packed_shader in lib/src/gpu.dx12.c.
"""

import os
from pathlib import Path
import re
import shutil
import struct
import subprocess


KERNELS = (
    "cs_ncpu_compile", "cs_ncpu_index", "cs_ncpu_lex", "cs_shader_analyze",
    "cs_shader_count_msl", "cs_shader_emit_msl", "cs_scan_local", "cs_scan_chunks", "cs_scan_add",
    "cs_wgsl_emit",
)
ROOT = Path("bin/msvc-obj/nsc-dx12")
OUTPUT = Path("bin/.nsc.exe.dx12")


def fnv(data, bits):
    h, prime = (2166136261, 16777619) if bits == 32 else (14695981039346656037, 1099511628211)
    mask = (1 << bits) - 1
    for byte in data:
        h = ((h ^ byte) * prime) & mask
    return h


def compiler():
    if os.environ.get("FXC"):
        return os.environ["FXC"]
    if os.name == "nt":
        fxc = shutil.which("fxc.exe")
        if fxc:
            return fxc
        version_bin = os.environ.get("WindowsSdkVerBinPath")
        if version_bin:
            fxc = Path(version_bin) / "x64/fxc.exe"
            if fxc.is_file():
                return fxc
        sdk = Path(os.environ.get("WindowsSdkDir", r"C:\Program Files (x86)\Windows Kits\10")) / "bin"
    else:
        sdk = Path(os.environ.get("MSVC_ROOT", "/opt/msvc")) / "Windows Kits/10/bin"
    return next(iter(sorted(sdk.glob("*/x64/fxc.exe"), reverse=True)), None)


def program(source):
    # Match only the compact emitter's complete initializer. An ordinary
    # kernel keeps its own uniform bindings.
    if b"#ifdef NS_DX12_PROGRAM" not in source:
        return b""
    match = re.search(rb"static const uint4 ns_prog\[(\d+)\]=\{\n(.*?)\};\n#endif", source, re.S)
    if not match:
        raise ValueError("Missing compact shader table")
    count = int(match[1])
    words = [int(x) for x in re.findall(rb"(\d+)u", match[2])]
    if not 0 < count <= 4096 or len(words) != count * 4:
        raise ValueError("Invalid compact shader table")
    return struct.pack(f"<{len(words)}I", *words)


def bake(fxc, executable):
    # ns --shader accepts a single source file. Inline the typed modules
    # and check against the exact constant embedded by the native compiler.
    merged = ROOT / "compiler.ns"
    files = sorted(Path("nsc").glob("*.ns"))
    source = "\n".join(path.read_text(encoding="utf-8") for path in files)
    imports = re.compile(r"^use (\w+)[ \t]*$", re.M)
    sdk = set(imports.findall(source)) - {path.stem for path in files}
    header = "".join(f"use {name}\n" for name in sorted(sdk))
    merged.write_text(header + imports.sub("", source), encoding="utf-8")
    runner = [] if os.name == "nt" else ["wine"]
    env = dict(os.environ, WINEDLLOVERRIDES="d3dcompiler_47=n")
    for entry in KERNELS:
        text = ROOT / (entry + ".hlsl")
        out = ROOT / (entry + ".dxbc")
        subprocess.run([*runner, "bin/ns.exe", "--shader", "hlsl", "--entry", entry, merged, "-o", text], check=True)
        hlsl = text.read_bytes().replace(b"\r\n", b"\n")
        if not hlsl or hlsl + b"\0" not in executable:
            raise ValueError(f"{entry} does not match the native compiler's shader")
        table = program(hlsl)
        flags = ["/D", "NS_DX12_PROGRAM=1"] if table else []
        subprocess.run([*runner, fxc, "/nologo", "/T", "cs_5_1", "/E", entry, "/O3", *flags,
                        "/Fo", out, text], env=env, check=True, timeout=180)
        code = out.read_bytes()
        if not code.startswith(b"DXBC"):
            raise ValueError(f"Invalid bytecode for {entry}")
        key = fnv(entry.encode() + b"\0" + hlsl, 64)
        data = code + table
        yield struct.pack("<QIIII", key, len(code), len(table), fnv(data, 32), 0x3150534E) + data


def main():
    fxc = compiler()
    ROOT.mkdir(parents=True, exist_ok=True)
    if not fxc:
        print("No Windows SDK FXC found. nsc will compile its kernels at runtime.")
        OUTPUT.unlink(missing_ok=True)
        return
    exe = Path("bin/.nsc.exe").read_bytes()
    data = b"".join(bake(fxc, exe))
    OUTPUT.write_bytes(data)
    print(f"[MSVC] precompiled {len(KERNELS)} compute shaders ({len(data)} bytes)")


if __name__ == "__main__":
    main()
