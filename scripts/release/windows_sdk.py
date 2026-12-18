"""Inspect Windows x64 SDK archives without loading their code."""
from pathlib import Path
from struct import unpack_from
import hashlib
import sys
from zipfile import ZipFile


def imports(data):
    def word(pos):
        return unpack_from('<I', data, pos)[0]

    pe = word(60)
    if data[pe:pe+6] != b'PE\0\0\x64\x86' or data[pe+24:pe+26] != b'\x0b\x02':
        raise ValueError('expected AMD64 PE32+')
    count, size = unpack_from('<H12xH', data, pe+6)
    sections = [unpack_from('<III', data, pe+24+size+i*40+12) for i in range(count)]

    def offset(rva):
        for base, length, raw in sections:
            if base <= rva < base + length:
                return raw + rva - base
        raise ValueError(f'unmapped RVA {rva}')

    for index, stride, field in ((1, 20, 12), (13, 32, 4)):
        if index >= word(pe+132):
            continue
        table = word(pe+136+8*index)
        if not table:
            continue
        pos = offset(table)
        while word(pos+field):
            if index == 13 and not word(pos) & 1:
                raise ValueError('unsupported VA delay import')
            start = offset(word(pos+field))
            yield data[start:data.index(b'\0', start)].decode('ascii').lower()
            pos += stride


def audit(path):
    print('sha256', hashlib.sha256(path.read_bytes()).hexdigest(), 'zip', path.stat().st_size)
    with ZipFile(path) as sdk:
        print('unpacked', sum(i.file_size for i in sdk.infolist()))
        for item in sdk.infolist():
            name = item.filename
            deps = sorted(imports(sdk.read(item))) if name.lower().endswith(('.exe', '.dll')) else []
            print(item.compress_size, item.file_size, name, *deps)


def stage(archive, dest, mode="native"):
    """Select the pinned x64 driver defaults plus ns_win_link's explicit inputs."""
    libraries = """mingw32 unwind moldname mingwex msvcrt advapi32 shell32 user32 kernel32
        d3d12 dxgi dxguid d3dcompiler xinput1_4 gdi32 windowscodecs ole32 uuid comdlg32 ws2_32"""
    lib = 'x86_64-w64-mingw32/lib/'
    pending = [lib + 'lib' + name + '.a' for name in libraries.split()]
    pending.append(lib + 'crt2.o')
    pending += ['LICENSE.TXT',
                'x86_64-w64-mingw32/share/mingw32/COPYING.MinGW-w64.txt',
                'x86_64-w64-mingw32/share/mingw32/COPYING.MinGW-w64-runtime.txt',
                'lib/clang/19/lib/windows/libclang_rt.builtins-x86_64.a']
    if mode in ('lld', 'clang'):
        pending += ['bin/ld.lld.exe', lib + 'crtbegin.o', lib + 'crtend.o']
    if mode == 'clang':
        # The wrapper starts clang-19 as a child, outside the PE import graph.
        pending += ['bin/clang.exe', 'bin/clang-19.exe', 'bin/x86_64-w64-mingw32-clang.exe',
                    'bin/x86_64-w64-windows-gnu.cfg', 'bin/mingw32-common.cfg']
    dest.mkdir(parents=True, exist_ok=False)
    with ZipFile(archive) as sdk:
        paths = {p.split('/', 1)[1].lower(): p for p in sdk.namelist() if '/' in p}
        seen = set()
        while pending:
            key = pending.pop().lower()
            if key in seen:
                continue
            seen.add(key)
            item = paths[key]
            data = sdk.read(item)
            if key.endswith(('.exe', '.dll')):
                for dll in imports(data):
                    if 'bin/' + dll in paths:
                        pending.append('bin/' + dll)
                    elif dll.startswith('lib'):
                        raise ValueError(f'missing dependency of {key}: {dll}')
            out = dest / (Path(item).name if mode == 'native' else item.split('/', 1)[1])
            out.parent.mkdir(parents=True, exist_ok=True)
            out.write_bytes(data)


def verify(path):
    digest = Path(str(path) + '.sha256').read_text().split()[0]
    if hashlib.sha256(path.read_bytes()).hexdigest() != digest:
        raise ValueError('Windows SDK digest mismatch')
    system = set('''advapi32 bcrypt comdlg32 crypt32 d3d12 d3dcompiler_47 dxgi gdi32
        kernel32 ntdll ole32 shell32 user32 ws2_32 xinput1_4'''.split())
    with ZipFile(path) as sdk:
        size = sum(i.file_size for i in sdk.infolist())
        print('Windows SDK bytes', path.stat().st_size, 'unpacked', size)
        if path.stat().st_size > 20_000_000 or size > 40_000_000:
            raise ValueError('Windows SDK exceeds size budget')
        files = {p.lower(): p for p in sdk.namelist()}
        for name in ('bin/ns.exe', 'lib/win64/crt2.o', 'lib/win64/license.txt',
                     'lib/win64/copying.mingw-w64.txt', 'lib/win64/copying.mingw-w64-runtime.txt',
                     'lib/ns_native_rt.o'):
            if name not in files:
                raise ValueError('missing ' + name)
        for name, item in files.items():
            if name.startswith('share/llvm/') or (name.endswith('.exe') and name != 'bin/ns.exe'):
                raise ValueError('unexpected toolchain or executable ' + name)
            if not name.endswith(('.exe', '.dll')):
                continue
            if 'llvm' in name or 'clang' in name:
                raise ValueError('compiler library ' + name)
            for dep in imports(sdk.read(item)):
                if dep.startswith('api-ms-win-') or dep.removesuffix('.dll') in system:
                    continue
                if 'bin/' + dep in files or (name.startswith('lib/') and 'lib/' + dep in files):
                    continue
                raise ValueError(f'{name}: missing {dep}')


if __name__ == '__main__':
    if sys.argv[1] == '--verify':
        verify(Path(sys.argv[2]))
    elif sys.argv[1] == '--stage':
        stage(Path(sys.argv[2]), Path(sys.argv[3]), *sys.argv[4:])
    else:
        audit(Path(sys.argv[1]))
