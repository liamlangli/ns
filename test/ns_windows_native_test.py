"""Run against an unpacked SDK, on Windows or under Wine."""
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time

sdk = Path(sys.argv[1]).resolve()
prefix = [] if os.name == 'nt' else ['wine']
ns = sdk / 'bin/ns.exe'
os.environ.pop('WINEPATH', None)
if not prefix:
    os.environ['PATH'] = os.environ['SystemRoot'] + r'\System32'


def run(*args, code=0):
    start = time.perf_counter()
    result = subprocess.run([*prefix, *args], stdout=subprocess.PIPE, timeout=120)
    print(*args, round(time.perf_counter() - start, 3), flush=True)
    assert result.returncode == code, result.stdout
    return result.stdout


with tempfile.TemporaryDirectory(prefix='ns 测试 probe ') as tmp:
    os.chdir(tmp)
    Path('simple.ns').write_text('fn main() { assert 2 + 2 == 4 }')
    run(ns, 'check', '--target', 'wasm', 'simple.ns')
    Path('src').mkdir()
    Path('ns.mod').write_text('name = "probe"\ntype = "cli"\ntarget = "exec"\nsource = "src"\nentry = "main.ns"\n')
    Path('src/main.ns').write_text('''use std
type unary = (i32) -> i32
let greeting = "native probe"
fn twice(x: i32) i32 {
    return x * 2
}
fn main() i32 {
    let f: unary = twice
    let a = [i32](4)
    a[1] = f(21)
    assert a[1] == 42
    assert 1.25 * 2.0 == 2.5
    print(greeting)
    return 37
}
''')
    run(ns, '--version')
    run(ns, '--help')
    run(ns, 'check', '--target', 'native')
    run(ns, 'build', '--force', '--profile')
    exe = Path('bin/probe.exe')
    data = exe.read_bytes()
    print('exe bytes', len(data))
    offset, = struct.unpack_from('<I', data, 60)
    assert data[:2] == b'MZ' and data[offset:offset+6] == b'PE\0\0\x64\x86'
    assert data[offset+24:offset+26] == b'\x0b\x02'
    # ASLR, NX, imports, sorted unwind ranges, base relocations, TLS and IAT.
    flags, = struct.unpack_from('<H', data, offset + 24 + 70)
    assert flags & 0x140 == 0x140
    for index in (1, 3, 5, 9, 12):
        rva, length = struct.unpack_from('<II', data, offset + 24 + 112 + index * 8)
        assert rva and length, index
        if index == 3:
            assert length % 12 == 0
            count, = struct.unpack_from('<H', data, offset + 6)
            for section in range(count):
                start = offset + 24 + 240 + 40 * section
                base, size, raw = struct.unpack_from('<III', data, start + 12)
                if base <= rva and rva + length <= base + size:
                    pos = raw + rva - base
                    ranges = list(struct.iter_unpack('<III', data[pos:pos + length]))
                    assert ranges == sorted(ranges)
                    assert all(a < b and c for a, b, c in ranges)
                    break
            else:
                raise ValueError('unmapped exception directory')
    for command in ((exe,), (ns, 'run', '--require-native')):
        assert b'native probe' in run(*command, code=37)
    # Force a frame spanning several guard pages and exercise stack arguments,
    # structs, global init order, closures, and multi-module native FFI links.
    chain = ''.join(f'    let v{i+1} = v{i} + 1\n' for i in range(1500))
    Path('src/main.ns').write_text('''use std
use task
use os
use simd
use compress
use io
use audio
use sono

struct vec2 {
    x: i32,
    y: i32
}

struct box_item {
    pos: vec2,
    weight: i32
}

type int_fn = (i32) -> i32

let base_seed = 10
let derived_seed = base_seed * 3 + 7
let label_a = "alpha"
let label_b = label_a + "-beta"

fn apply_twice(x: i32, f: int_fn) i32 {
    return f(f(x))
}

fn large(a: i32, b: i32, c: i32, d: i32, e: i32, f: i32) i32 {
    let v0 = a + b + c + d + e + f
''' + chain + '''    return v1500
}
fn main() i32 {
    assert derived_seed == 37
    assert label_b == "alpha-beta"

    let items = [box_item](3)
    items[1] = box_item { vec2 { 3, 4 }, 9 }
    assert items[1].pos.x + items[1].pos.y + items[1].weight == 16

    let factor = 5
    let adder: int_fn = { x in
        return x + factor
    }
    assert apply_twice(7, adder) == 17

    let v = float2(2.0, 3.0)
    assert dot(v, v) == 13.0
    assert large(1, 2, 3, 4, 5, 6) == 1521
    let job = dispatch(queue_worker) { in return 42 }
    assert (await job) == 42

    assert os_write_file_atomic("test.txt", "hello") == 1
    assert os_read_file("test.txt") == "hello"
    assert os_file_size("test.txt") == 5

    let raw = [u8](32)
    for i in 0 to 32 { raw[i] = ((i * 7 + 3) % 251) as u8 }
    let bound = compress_zlib_bound(32)
    let packed = [u8](bound)
    let plen = compress_zlib_deflate(raw, 32, packed, bound, COMPRESS_LEVEL_DEFAULT)
    assert plen > 0
    let unpacked = [u8](32)
    assert compress_zlib_inflate(packed, plen, unpacked, 32) == 32
    for i in 0 to 32 { assert unpacked[i] == raw[i] }

    let pixels = [u8](16)
    for i in 0 to 16 { pixels[i] = (i * 15 + 5) as u8 }
    let img = io_image { 2, 2, 4, pixels }
    assert io_save_image("probe.png", ref img)
    let loaded = io_load_image("probe.png")
    assert loaded.width == 2 && loaded.height == 2 && loaded.channels == 4
    let decoded = [u8](16)
    assert io_image_copy_data(loaded, decoded, 16) == 16
    for i in 0 to 16 { assert decoded[i] == pixels[i] }
    io_image_destroy(loaded)

    audio_init()
    audio_shutdown()

    let song = sono_new(SONO_RATE, 120.0)
    assert song > 0
    let lead = sono_track(song, SONO_LEAD)
    assert lead >= 0
    assert sono_play(song, lead, 0.0, "c4:0.25 e4:0.25") > 0.0
    let frames = sono_frames(song)
    assert frames > 0
    let pcm = [f32](frames * 2)
    assert sono_render(song, pcm, frames) == frames
    sono_free(song)

    return 23
}
''')
    run(ns, 'build', '--force')
    run(exe, code=23)
    os.chdir(Path(tmp).parent)
