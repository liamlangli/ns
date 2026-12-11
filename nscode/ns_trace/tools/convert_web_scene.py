"""Convert the McGuire Crytek Sponza archive to GLB with Blender."""

import hashlib
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
from zipfile import ZipFile

import bpy


archive, output = map(Path, sys.argv[sys.argv.index("--") + 1:])
with archive.open("rb") as file:
    digest = hashlib.file_digest(file, "sha256").hexdigest()
if digest != "da005cbee0be2df2abc8513f3ceb61bcb6f69aac112babcd9c00169a27c2770c":
    raise ValueError("Unexpected Crytek Sponza archive checksum")

with TemporaryDirectory() as directory:
    root = Path(directory)
    with ZipFile(archive) as file:
        file.extractall(root)
    material_file = root / "sponza.mtl"
    material_file.write_text(material_file.read_text().replace("\\", "/"))

    bpy.ops.wm.read_factory_settings(use_empty=True)
    bpy.ops.wm.obj_import(filepath=str(root / "sponza.obj"), forward_axis="NEGATIVE_Z", up_axis="Y",
                          use_split_objects=False, use_split_groups=False)
    # The renderer reads mesh accessor positions directly.
    bpy.ops.object.transform_apply(location=True, rotation=True, scale=True)
    for material in bpy.data.materials:
        if material.node_tree is None:
            continue
        nodes = material.node_tree.nodes
        links = material.node_tree.links
        surface = next(node for node in nodes if node.type == "BSDF_PRINCIPLED")
        color = surface.inputs["Base Color"].links
        if not color or color[0].from_node.type != "TEX_IMAGE":
            continue
        texture = color[0].from_node
        alpha = surface.inputs["Alpha"]
        if alpha.is_linked:
            links.remove(alpha.links[0])
            links.new(texture.outputs["Alpha"], alpha)
        for name in ("Normal", "Roughness", "Metallic", "Specular IOR Level"):
            for link in list(surface.inputs[name].links):
                links.remove(link)

    bpy.ops.export_scene.gltf(filepath=str(output), export_format="GLB", export_normals=False,
                              export_animations=False)
