"""Prepare the pinned WebP decoder for both Windows MSVC build scripts."""

import hashlib
from pathlib import Path
import subprocess
import tarfile


VERSION = "1.6.0"
SHA256 = "e4ab7009bf0629fd11982d4c2aa83964cf244cffba7347ecd39019a9e38c4564"
ARCHIVE = Path("bin") / f"libwebp-{VERSION}.tar.gz"
ROOT = Path("bin/msvc-obj/webp")
URL = f"https://storage.googleapis.com/downloads.webmproject.org/releases/webp/{ARCHIVE.name}"


def prepare():
    # Keep the archive across rebuilds, including offline ones. Never
    # extract unverified content or use an unpinned system codec.
    ROOT.mkdir(parents=True, exist_ok=True)
    if not ARCHIVE.is_file():
        tmp = ARCHIVE.with_suffix(".tmp")
        subprocess.run(["curl", "-fsSL", "--retry", "3", "-o", str(tmp), URL], check=True)
        tmp.replace(ARCHIVE)
    if hashlib.sha256(ARCHIVE.read_bytes()).hexdigest() != SHA256:
        raise SystemExit(f"Invalid checksum for {ARCHIVE}. Remove it before retrying.")

    with tarfile.open(ARCHIVE, "r:gz") as archive:
        for member in archive:
            if not member.isfile():
                continue
            rel = Path(member.name).relative_to(f"libwebp-{VERSION}")
            if rel.name in ("COPYING", "PATENTS", "AUTHORS") or (
                rel.parts[0] == "src" and rel.suffix in (".c", ".h")
            ):
                dest = ROOT / rel
                dest.parent.mkdir(parents=True, exist_ok=True)
                dest.write_bytes(archive.extractfile(member).read())

    # Decoder-only objects from upstream Makefile.vc for x64.
    src = ROOT / "src"
    for file in sorted((src / "dec").glob("*.c")):
        print(file)
    for name in ("alpha_processing", "cpu", "dec", "dec_clip_tables", "filters",
                 "lossless", "rescaler", "upsampling", "yuv"):
        for suffix in ("", "_sse2", "_sse41", "_avx2"):
            file = src / "dsp" / (name + suffix + ".c")
            if file.exists():
                print(file)
    for name in ("bit_reader_utils", "color_cache_utils", "filters_utils",
                 "huffman_utils", "palette", "quant_levels_dec_utils",
                 "rescaler_utils", "random_utils", "thread_utils", "utils"):
        print(src / "utils" / (name + ".c"))


if __name__ == "__main__":
    prepare()
