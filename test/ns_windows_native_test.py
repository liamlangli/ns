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
    # Force a frame spanning several guard pages and exercise stack arguments.
    chain = ''.join(f'    let v{i+1} = v{i} + 1\n' for i in range(1500))
    Path('src/main.ns').write_text('''use std
use task
use os
use simd
fn large(a: i32, b: i32, c: i32, d: i32, e: i32, f: i32) i32 {
    let v0 = a + b + c + d + e + f
''' + chain + '''    return v1500
}
fn main() i32 {
    let v = float2(2.0, 3.0)
    assert dot(v, v) == 13.0
    assert large(1, 2, 3, 4, 5, 6) == 1521
    let job = dispatch(queue_worker) { in return 42 }
    assert (await job) == 42
    assert os_write_file_atomic("test.txt", "hello") == 1
    assert os_read_file("test.txt") == "hello"
    return 23
}
''')
    run(ns, 'build', '--force')
    run(exe, code=23)
    os.chdir(Path(tmp).parent)
