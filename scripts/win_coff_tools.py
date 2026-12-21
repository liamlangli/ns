#!/usr/bin/env python3
"""COFF helpers for native MSVC Windows builds (zero MinGW/LLVM dependency).

Subcommands:
  gen-def <out.def> [--exclude-prefix P ...] <obj...>
      Emit a module-definition (.def) EXPORTS file for link.exe /DLL from the
      defined external symbols of the given AMD64 COFF object files.

  gen-imports <out_imports.txt> --sdk-lib-dir <dir>... [--extra-sym S ...] -- <inputs...>
      Scan undefined external symbols across COFF .obj / .lib / .a inputs,
      resolve them against Windows SDK import .lib archives at build time, and
      emit a plain-text #ns-win-imports-v1 manifest (no Microsoft binaries are
      redistributed).
"""

import os
import re
import struct
import sys


IMAGE_FILE_MACHINE_AMD64 = 0x8664
IMAGE_SYM_CLASS_EXTERNAL = 2
IMAGE_SYM_CLASS_WEAK_EXTERNAL = 105

EXCLUDED_EXPORTS = {
    "_fltused",
    "__security_cookie",
    "__security_check_cookie",
    "__report_rangecheckfailure",
    "__GSHandlerCheck",
    "__chkstk",
    "___chkstk_ms",
    "_tls_index",
    "_tls_start",
    "_tls_end",
    "_tls_used",
    "__xc_a",
    "__xc_z",
    "mainCRTStartup",
    "main",
    "atexit",
    "memcpy",
    "memmove",
    "memset",
    "memcmp",
}

EXCLUDED_EXPORT_PREFIXES = (
    "__real@",
    "__xmm@",
    "__ymm@",
    "__local_stdio_",
    "__imp_",
    "__ct__",
    "??",
    "IID_",
    "CLSID_",
    "LIBID_",
    "GUID_",
    "CATID_",
    "FMTID_",
    "FOLDERID_",
    "BHID_",
    "PKEY_",
    "DIID_",
    "SID_",
    "KSDATAFORMAT_",
    "DXGI_",
    "D3D",
    "WKPDID_",
    "WIC",
    "_RTC_",
    "$",
    "?",
    ".",
)

# Symbols that ns_amd64.c or ns_win_crt.c / generated programs may reference.
DEFAULT_EXTRA_SYMS = [
    "GetLastError",
    "ExitProcess",
    "_configure_narrow_argv",
    "_initialize_narrow_environment",
    "__p___argc",
    "__p___argv",
    "_crt_atexit",
    "_exit",
    "exit",
    "fflush",
    "abort",
    "malloc",
    "calloc",
    "realloc",
    "free",
    "strlen",
    "strcmp",
    "strncmp",
    "strcpy",
    "strncpy",
    "strchr",
    "strrchr",
    "strstr",
    "memchr",
    "getenv",
    "printf",
    "fprintf",
    "snprintf",
    "vsnprintf",
    "fopen",
    "fclose",
    "fread",
    "fwrite",
    "fseek",
    "ftell",
    "fgetc",
    "fputc",
    "fputs",
    "fgets",
    "remove",
    "__acrt_iob_func",
    "__stdio_common_vfprintf",
    "__stdio_common_vsprintf",
    "__C_specific_handler",
]

# Well-known named exports that MSVC SDK .lib files omit from short-import
# name records (e.g., ordinal-only members in ws2_32.lib or stub objects in
# d3d12.lib / xinput.lib). Every Windows 10/11 and Wine DLL exports these by name.
EXTRA_NAMED_IMPORTS = {
    "D3D12CreateDevice": ("d3d12.dll", False),
    "D3D12GetDebugInterface": ("d3d12.dll", False),
    "XInputGetState": ("xinput1_4.dll", False),
    "XInputSetState": ("xinput1_4.dll", False),
    "__C_specific_handler": ("ntdll.dll", False),
}

SDK_LIB_NAMES = [
    "kernel32.lib",
    "ucrt.lib",
    "user32.lib",
    "gdi32.lib",
    "advapi32.lib",
    "shell32.lib",
    "ole32.lib",
    "comdlg32.lib",
    "ws2_32.lib",
    "d3d12.lib",
    "dxgi.lib",
    "d3dcompiler.lib",
    "xinput.lib",
    "xinput1_4.lib",
    "windowscodecs.lib",
    "psapi.lib",
    "secur32.lib",
    "crypt32.lib",
    "bcrypt.lib",
    "ntdll.lib",
    "uuid.lib",
    "dxguid.lib",
]


def read_cstr(data: bytes, offset: int) -> str:
    end = data.find(b"\x00", offset)
    if end < 0:
        end = len(data)
    return data[offset:end].decode("utf-8", errors="replace")


def parse_coff_symbols(data: bytes):
    """Return (defined_externals, undefined_externals, import_records).

    import_records is a list of (sym_name, dll_name, is_data).
    """
    if len(data) < 20:
        return set(), set(), []
    sig1, sig2 = struct.unpack_from("<HH", data, 0)
    if sig1 == 0 and sig2 == 0xFFFF:
        # COFF short import header
        if len(data) < 22:
            return set(), set(), []
        flags = struct.unpack_from("<H", data, 18)[0]
        name_type = (flags >> 2) & 7
        imp_type = flags & 3
        if name_type not in (0, 1, 2, 3):
            return set(), set(), []
        raw_sym = read_cstr(data, 20)
        dll = read_cstr(data, 21 + len(raw_sym))
        export_sym = raw_sym
        if name_type in (2, 3) and export_sym and export_sym[0] in ("?", "@", "_"):
            export_sym = export_sym[1:]
        if name_type == 3 and "@" in export_sym:
            export_sym = export_sym.split("@", 1)[0]
        if not re.match(r"^[A-Za-z_][A-Za-z0-9_]*$", export_sym):
            return set(), set(), []
        is_data = imp_type != 0
        return set(), set(), [(raw_sym, export_sym, dll, is_data)]

    machine, nsec, _ts, sym_off, nsym, opt_sz, _chars = struct.unpack_from("<HHIIIHH", data, 0)
    if machine != IMAGE_FILE_MACHINE_AMD64 or opt_sz != 0 or nsym == 0:
        return set(), set(), []
    if sym_off + nsym * 18 > len(data):
        return set(), set(), []
    str_off = sym_off + nsym * 18
    str_end = len(data)
    if str_off + 4 <= len(data):
        pool_sz = struct.unpack_from("<I", data, str_off)[0]
        str_end = min(len(data), str_off + pool_sz)
    str_pool = data[str_off:str_end]

    defined = set()
    undefined = set()
    i = 0
    while i < nsym:
        off = sym_off + i * 18
        name_bytes = data[off : off + 8]
        val, sec, _typ, sclass, naux = struct.unpack_from("<IhHBB", data, off + 8)
        zero, s_off = struct.unpack_from("<II", name_bytes, 0)
        if zero == 0:
            name = read_cstr(str_pool, s_off)
        else:
            name = name_bytes.split(b"\x00", 1)[0].decode("utf-8", errors="replace")
        if sclass in (IMAGE_SYM_CLASS_EXTERNAL, IMAGE_SYM_CLASS_WEAK_EXTERNAL):
            if sec == 0:
                if val == 0:  # not a COMMON symbol
                    undefined.add(name)
                else:
                    defined.add(name)
            else:
                defined.add(name)
        i += 1 + naux
    return defined, undefined, []


def iter_archive_members(data: bytes):
    """Yield (member_name, member_bytes) for an ar / COFF .lib archive."""
    if not data.startswith(b"!<arch>\n"):
        yield ("<obj>", data)
        return
    pos = 8
    longnames = b""
    while pos + 60 <= len(data):
        hdr = data[pos : pos + 60]
        if hdr[58:60] != b"`\n":
            break
        raw_name = hdr[0:16].decode("ascii", errors="replace").rstrip(" ")
        size_str = hdr[48:58].decode("ascii", errors="replace").strip()
        try:
            size = int(size_str)
        except ValueError:
            break
        body_start = pos + 60
        body_end = body_start + size
        if body_end > len(data):
            break
        body = data[body_start:body_end]
        pos = body_end + (body_end & 1)
        if raw_name in ("/", "/ "):
            continue
        if raw_name in ("//", "// "):
            longnames = body
            continue
        name = raw_name
        if raw_name.startswith("/") and raw_name[1:].isdigit():
            no = int(raw_name[1:])
            end = longnames.find(b"\x00", no)
            if end < 0:
                end = longnames.find(b"\n", no)
            name = longnames[no:end].decode("utf-8", errors="replace") if end > no else raw_name
        yield (name, body)


def should_export(name: str, exclude_prefixes) -> bool:
    if not name or name in EXCLUDED_EXPORTS:
        return False
    for prefix in EXCLUDED_EXPORT_PREFIXES:
        if name.startswith(prefix):
            return False
    for prefix in exclude_prefixes:
        if name.startswith(prefix):
            return False
    # Never export D3D/DXGI/WIC globals or __scrt/__vcrt compiler helpers.
    if name.startswith(("_scrt", "__scrt", "_vcrt", "__vcrt", "_CRT", "__CRT")):
        return False
    # Only export clean C identifier symbols.
    if not re.match(r"^[A-Za-z_][A-Za-z0-9_]*$", name):
        return False
    return True


def cmd_gen_def(args):
    if len(args) < 2:
        sys.exit("usage: gen-def <out.def> [--exclude-prefix P ...] <obj...>")
    out_path = args[0]
    exclude_prefixes = []
    objs = []
    i = 1
    while i < len(args):
        if args[i] == "--exclude-prefix" and i + 1 < len(args):
            exclude_prefixes.append(args[i + 1])
            i += 2
        else:
            objs.append(args[i])
            i += 1
    exports = set()
    for path in objs:
        with open(path, "rb") as f:
            data = f.read()
        defined, _undef, _imps = parse_coff_symbols(data)
        for name in defined:
            if should_export(name, exclude_prefixes):
                exports.add(name)
    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    with open(out_path, "w", encoding="ascii", newline="\n") as f:
        f.write("EXPORTS\n")
        for name in sorted(exports):
            f.write(f"    {name}\n")


def find_sdk_libs(dirs):
    wanted = {n.lower() for n in SDK_LIB_NAMES}
    found = []
    seen = set()
    for d in dirs:
        if not os.path.isdir(d):
            continue
        for entry in sorted(os.listdir(d)):
            low = entry.lower()
            if low in wanted and low not in seen:
                seen.add(low)
                found.append(os.path.join(d, entry))
    return found


def cmd_gen_imports(args):
    out_path = None
    sdk_dirs = []
    extra_syms = list(DEFAULT_EXTRA_SYMS)
    inputs = []
    i = 0
    while i < len(args):
        a = args[i]
        if a == "--sdk-lib-dir" and i + 1 < len(args):
            sdk_dirs.append(args[i + 1])
            i += 2
        elif a == "--extra-sym" and i + 1 < len(args):
            extra_syms.append(args[i + 1])
            i += 2
        elif a == "--":
            inputs.extend(args[i + 1 :])
            break
        elif out_path is None:
            out_path = a
            i += 1
        else:
            inputs.append(a)
            i += 1
    if not out_path or not sdk_dirs:
        sys.exit("usage: gen-imports <out.txt> --sdk-lib-dir <dir>... -- <inputs...>")

    # 1. Index all short import records from the Windows SDK import archives.
    # Also index any normal COFF obj members inside those archives (e.g. ucrt.lib
    # stubs) so we can follow transitive imports if needed.
    sym_to_import = {}  # raw_sym -> (dll, export_sym, is_data)
    sdk_obj_syms = {}   # sym -> set of undefs
    sdk_libs = find_sdk_libs(sdk_dirs)
    if not sdk_libs:
        sys.exit(f"gen-imports: no Windows SDK .lib files found in {sdk_dirs}")

    for lib_path in sdk_libs:
        with open(lib_path, "rb") as f:
            data = f.read()
        for _mname, member in iter_archive_members(data):
            defined, undef, imps = parse_coff_symbols(member)
            for raw_sym, export_sym, dll, is_data in imps:
                if raw_sym not in sym_to_import:
                    sym_to_import[raw_sym] = (dll, export_sym, is_data)
            if defined and undef:
                for d in defined:
                    sdk_obj_syms.setdefault(d, set()).update(undef)

    # 2. Collect defined & undefined external symbols from all NS SDK inputs.
    ns_defined = set()
    ns_undef = set(extra_syms)
    for path in inputs:
        if not os.path.isfile(path):
            continue
        with open(path, "rb") as f:
            data = f.read()
        for _mname, member in iter_archive_members(data):
            defined, undef, _imps = parse_coff_symbols(member)
            ns_defined.update(defined)
            ns_undef.update(undef)

    # 3. Walk undefined symbols (normalizing __imp_<sym> -> <sym>) and follow
    # any transitively needed SDK object stub symbols.
    needed = {}  # (dll.lower(), export_sym) -> (dll, export_sym, is_data)
    worklist = list(ns_undef)
    seen = set()
    unresolved = set()
    while worklist:
        raw = worklist.pop()
        if raw in seen:
            continue
        seen.add(raw)
        if raw in ns_defined:
            continue
        base = raw[6:] if raw.startswith("__imp_") else raw
        if base in ns_defined and not raw.startswith("__imp_"):
            continue
        if base in sym_to_import:
            dll, export_sym, is_data = sym_to_import[base]
            needed[(dll.lower(), export_sym)] = (dll, export_sym, is_data)
            continue
        if base in EXTRA_NAMED_IMPORTS:
            dll, is_data = EXTRA_NAMED_IMPORTS[base]
            needed[(dll.lower(), base)] = (dll, base, is_data)
            continue
        if base in sdk_obj_syms:
            worklist.extend(sdk_obj_syms[base])
            continue
        unresolved.add(raw)

    # Group by DLL name (case-insensitive) for compact output.
    by_dll = {}
    for _key, (dll, sym, is_data) in sorted(needed.items()):
        by_dll.setdefault(dll, []).append((sym, is_data))

    os.makedirs(os.path.dirname(os.path.abspath(out_path)), exist_ok=True)
    with open(out_path, "w", encoding="ascii", newline="\n") as f:
        f.write("#ns-win-imports-v1\n")
        for dll in sorted(by_dll.keys(), key=lambda s: s.lower()):
            f.write(f"dll {dll}\n")
            for sym, is_data in sorted(by_dll[dll]):
                kind = "data" if is_data else "code"
                f.write(f"{kind} {sym}\n")

    print(
        f"gen-imports: wrote {len(needed)} symbols from {len(by_dll)} DLLs "
        f"({len(sdk_libs)} SDK libs scanned) -> {out_path}"
    )
    if unresolved:
        sample = sorted(unresolved)[:40]
        print(f"gen-imports: note: {len(unresolved)} unresolved external(s) (sample): {', '.join(sample)}")


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    cmd = sys.argv[1]
    if cmd == "gen-def":
        cmd_gen_def(sys.argv[2:])
    elif cmd == "gen-imports":
        cmd_gen_imports(sys.argv[2:])
    else:
        sys.exit(f"unknown subcommand: {cmd}\n{__doc__}")


if __name__ == "__main__":
    main()
