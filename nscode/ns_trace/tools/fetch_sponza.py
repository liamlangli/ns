#!/usr/bin/env python3
"""Fetch the pinned Khronos Sponza sample and package its assets as one GLB."""

import argparse
import concurrent.futures
import json
import mimetypes
from pathlib import Path
import struct
from urllib.parse import quote
from urllib.request import urlopen

REVISION = "e124e8d8d7330a5372bc2b4d00d39a4a9d7997ea"
BASE = f"https://raw.githubusercontent.com/KhronosGroup/glTF-Sample-Assets/{REVISION}/Models/Sponza"
ASSETS = Path(__file__).resolve().parents[1] / "bin" / "optional-scene"


def fetch(path):
    with urlopen(f"{BASE}/{quote(path)}", timeout=45) as response:
        return response.read()


def pad(value, byte):
    value.extend(byte * (-len(value) % 4))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--geometry-only", action="store_true", help="skip material textures")
    options = parser.parse_args()

    scene = json.loads(fetch("glTF/Sponza.gltf"))
    asset_license = fetch("LICENSE.md")
    source = scene["buffers"][0].pop("uri")
    binary = bytearray(fetch(f"glTF/{source}"))
    if options.geometry_only:
        for key in ("materials", "textures", "images", "samplers"):
            scene.pop(key, None)
        for mesh in scene["meshes"]:
            for primitive in mesh["primitives"]:
                primitive.pop("material", None)
    else:
        uris = [image["uri"] for image in scene["images"]]
        with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
            images = list(pool.map(lambda uri: fetch(f"glTF/{uri}"), uris))
        for image, uri, data in zip(scene["images"], uris, images, strict=True):
            pad(binary, b"\0")
            image.pop("uri")
            image["mimeType"] = mimetypes.guess_type(uri)[0]
            image["bufferView"] = len(scene["bufferViews"])
            scene["bufferViews"].append({"buffer": 0, "byteOffset": len(binary), "byteLength": len(data)})
            binary.extend(data)

    # The app normalizes scene bounds uniformly. The Khronos sample has one
    # mesh and one node with a uniform scale, so no relative transform is lost.
    scene["buffers"][0]["byteLength"] = len(binary)
    encoded = bytearray(json.dumps(scene, separators=(",", ":")).encode())
    pad(encoded, b" ")
    pad(binary, b"\0")
    size = 12 + 8 + len(encoded) + 8 + len(binary)
    ASSETS.mkdir(parents=True, exist_ok=True)
    output = ASSETS / "sponza.glb"
    temporary = output.with_suffix(".tmp")
    with temporary.open("wb") as file:
        file.write(struct.pack("<4sII", b"glTF", 2, size))
        file.write(struct.pack("<I4s", len(encoded), b"JSON"))
        file.write(encoded)
        file.write(struct.pack("<I4s", len(binary), b"BIN\0"))
        file.write(binary)
    temporary.replace(output)
    (ASSETS / "Sponza-LICENSE.md").write_bytes(asset_license)
    print(f"{output} ({size:,} bytes, Khronos {REVISION})")


if __name__ == "__main__":
    main()
