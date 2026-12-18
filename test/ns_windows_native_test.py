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


with tempfile.TemporaryDirectory(prefix='ns probe ') as tmp:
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
    for command in ((exe,), (ns, 'run', '--require-native')):
        assert b'native probe' in run(*command, code=37)
