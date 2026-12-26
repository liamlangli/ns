"""Convert FORMA OpenSim parts and atlas to little-endian runtime buffers."""
import json
import math
import struct
import sys
from pathlib import Path
from PIL import Image, ImageChops

source = Path(sys.argv[1])
out = Path(__file__).resolve().parents[1] / 'assets'
parts = json.loads((source / 'anatomy.json').read_bytes())
names = ['hat_spine', 'hat_ribs', 'hat_skull', 'hat_jaw', 'sacrum',
         'l_pelvis', 'l_clavicle', 'l_scapula', 'l_humerus', 'l_radius',
         'l_ulna', 'femur_l', 'tibia_l', 'fibula_l', 'patella_l',
         'talus_lv', 'l_foot', 'l_bofoot'] + [f'hand{i}' for i in range(20)]
assert set(names) == parts.keys()

# Bind landmarks in the original OpenSim coordinates, in metres.
forearm = (.002, 0, -.011, .061, -.22, -.012)
shin = (0, -.019, .006, .007, -.405, .003)
pivots = {
    'l_clavicle': (0, 0, 0, .121, .015, -.022),
    'l_humerus': (0, 0, 0, .042, -.272, .009),
    'l_radius': forearm, 'l_ulna': forearm,
    'femur_l': (.008, 0, 0, .005, -.408, 0),
    'tibia_l': shin, 'fibula_l': shin,
}


def finger_pivots(points, digit):
    """Find each phalanx's longitudinal axis once, including the oblique thumb."""
    mean = [sum(c) / len(c) for c in zip(*points)]
    offsets = [[x - m for x, m in zip(p, mean)] for p in points]
    axis = [.75, -1, .26] if digit >= 16 else [0, -1, 0]
    for _ in range(10):
        projections = [sum(x * y for x, y in zip(p, axis)) for p in offsets]
        v = [sum(x * y for x, y in zip(c, projections)) for c in zip(*offsets)]
        axis = [x / math.hypot(*v) for x in v]
    d = [sum(x * y for x, y in zip(p, axis)) for p in offsets]
    return [m + a * t for t in (min(d), max(d)) for a, m in zip(axis, mean)]


words = []
vertices = indices = 0
for i, name in enumerate(names):
    pos, tri, uv, ao, seam = parts[name]
    n = len(ao)
    assert len(pos) == 3*n and len(uv) == 2*n and len(seam) == n
    assert min(tri + seam) >= 0 and max(tri + seam) < n and len(tri) % 3 == 0
    vertices += n * (1 if i < 5 else 2)
    indices += len(tri) * (1 if i < 5 else 2)
    points = [[x * .0001 for x in pos[k:k+3]] for k in range(0, len(pos), 3)]
    ends = pivots.get(name, (0,) * 6)
    if 18 <= i < 37:
        ends = finger_pivots(points, i-18)
    words.extend([n, len(tri), *ends])
    for k, p in enumerate(points):
        words.extend([*p, ao[k]/255, uv[2*k]/65535, 1 - uv[2*k+1]/65535, seam[k]])
    words.extend(tri)
assert (vertices, indices) == (47467, 155499)
(out / 'anatomy.bin').write_bytes(b'NSA1' + struct.pack(f'<{len(words)}f', *words))

# Keep the albedo and modulate surface relief by roughness for a single RGBA fetch.
atlas = Image.open(source / 'bone-albedo.png').convert('RGB')
height = Image.open(source / 'bone-height.png').convert('L')
rough = Image.open(source / 'bone-roughness.png').convert('L')
assert atlas.size == height.size == rough.size == (1024, 1024)
atlas.putalpha(ImageChops.multiply(height, rough))
(out / 'bone.rgba').write_bytes(atlas.tobytes())
