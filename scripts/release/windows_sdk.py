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


if __name__ == '__main__':
    audit(Path(sys.argv[1]))
