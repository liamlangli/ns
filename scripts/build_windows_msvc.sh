#!/bin/sh
# Build and install Windows x86_64 Nanoscript using MSVC (via msvc-wine on
# Linux/macOS container). Zero MinGW, zero LLVM, zero MSYS2 runtime DLLs.
#
# Usage (inside msvc-wine container):
#   sh scripts/build_windows_msvc.sh
set -eu

repo=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd -P)
cd "$repo"

ns_home=${NS_HOME:-/work/home}
install_root="$ns_home/.ns"
version=${NS_VERSION:-$(git describe --tags --always --dirty 2>/dev/null || echo dev)}
obj_dir="$repo/bin/msvc-obj"

# Keep wineserver alive across cl/lib/link/ml64 calls for speed, and guarantee
# a writable Windows temp directory so cl.exe does not fail with D8037.
mkdir -p /tmp/msvc-tmp
chmod 1777 /tmp/msvc-tmp || true
export TMP='Z:\tmp\msvc-tmp'
export TEMP='Z:\tmp\msvc-tmp'
if command -v wineserver >/dev/null 2>&1; then
    wineserver -p=120 >/dev/null 2>&1 || true
fi

CL=${CL:-cl}
LIBTOOL=${LIBTOOL:-lib}
LINK=${LINK:-link}
ML64=${ML64:-ml64}
PYTHON=${PYTHON:-python3}

# Locate Windows SDK / UCRT library directories (msvc-wine layout uses lowercase).
msvc_root=${MSVC_ROOT:-/opt/msvc}
sdk_lib_dirs=""
for d in "$msvc_root"/kits/10/lib/*/um/x64 "$msvc_root"/kits/10/lib/*/ucrt/x64; do
    if [ -d "$d" ]; then
        sdk_lib_dirs="$sdk_lib_dirs --sdk-lib-dir $d"
    fi
done
if [ -z "$sdk_lib_dirs" ]; then
    echo "build_windows_msvc: no Windows SDK x64 lib directories found under $msvc_root" >&2
    exit 1
fi

# Fetch pinned third-party pure-C dependencies if absent.
if [ ! -f third_party/zlib/zlib.h ]; then
    sh scripts/download_zlib.sh
fi

rm -rf "$obj_dir"
mkdir -p bin/win64 "$obj_dir/core" "$obj_dir/lib" "$obj_dir/zlib" "$obj_dir/crt" "$obj_dir/rt"

# Generate bin/ns_version.h and bin/ns_agents_md.h
printf '#define NS_VERSION_STRING "%s"\n' "$version" > bin/ns_version.h
{
    printf '%s\n' 'static const char ns_scaffold_agents_markdown[] ='
    sed 's/\\/\\\\/g; s/"/\\"/g; s/^/"/; s/$/\\n"/' AGENTS.md
    printf '%s\n' ';'
} > bin/ns_agents_md.h

COMMON_CFLAGS="/nologo /TC /std:c11 /experimental:c11atomics /O2 /MD /GS- /GL- /EHs-c- /DNS_WIN /D_CRT_SECURE_NO_WARNINGS /W2"
CORE_INC="/Iinclude /Iinclude/asm /Iinclude/os /Ibin"
LIB_INC="$CORE_INC /Ilib/include /Ibin/msvc-obj/webp/src"
ZLIB_DEFS="/DZ_PREFIX=1 /Ithird_party/zlib"

# Include the decoder in io.dll and libio.a even on hosts without the
# optional Windows WebP codec.
echo "[MSVC] compiling WebP decoder"
WEBP_SRCS=$($PYTHON scripts/prepare_windows_webp.py)
$CL /c $COMMON_CFLAGS /Ibin/msvc-obj/webp /Fo"$obj_dir/webp/" $WEBP_SRCS
WEBP_OBJS=$(echo "$obj_dir/webp/"*.obj)

# Compile bundled zlib for compress.dll
ZLIB_OBJS=""
if [ -f third_party/zlib/zlib.h ]; then
    echo "[MSVC] compiling zlib"
    ZLIB_SRCS=""
    for zc in third_party/zlib/*.c; do
        case "$(basename "$zc")" in
        gz*.c) continue ;;
        esac
        ZLIB_SRCS="$ZLIB_SRCS $zc"
    done
    $CL /c $COMMON_CFLAGS $ZLIB_DEFS /Fo"$obj_dir/zlib/" $ZLIB_SRCS
    ZLIB_OBJS=$(echo "$obj_dir/zlib/"*.obj)
fi

echo "[MSVC] compiling core runtime"
CORE_SRCS="src/ns_fmt.c src/ns_type.c src/ns_profile.c \
src/ns_os.c src/ns_token.c src/ns_ast.c src/ns_ast_stmt.c src/ns_ast_expr.c src/ns_ast_print.c \
src/ns_ssa.c src/ns_cpu.c src/ns_cpu_gen.c src/ns_aarch.c src/ns_macho.c \
src/ns_wasm.c src/ns_amd64.c src/ns_elf.c src/ns_pe.c src/ns_pe_link.c src/ns_coff.c \
src/ns_win_ffi.c src/ns_vm_parse.c src/ns_vm_eval.c src/ns_task.c src/ns_vm_lib.c \
src/ns_vm_print.c src/ns_shader.c src/ns_wgsl.c src/ns_lint.c src/ns_project.c \
src/ns_build_cache.c src/ns_project_xcode.c src/ns_project_vs.c src/ns_repl.c \
src/ns_def.c src/ns_asm.c src/ns.c"

$CL /c $COMMON_CFLAGS $CORE_INC /Fo"$obj_dir/core/" $CORE_SRCS
$CL /c $COMMON_CFLAGS $CORE_INC /DNS_HOST_TOOL /Fo"$obj_dir/core/ns_native_rt.obj" src/ns_native_rt.c

# Standalone runtime shipped for `ns build` output executables.
# Reuse the NS_HOST_TOOL object: Windows `ns build` links `libos.a` statically
# (which provides `ns_os.obj`), avoiding duplicate `ns_os_*` symbols.
echo "[MSVC] compiling ns_native_rt.o and ns_win_crt.lib"
cp "$obj_dir/core/ns_native_rt.obj" bin/ns_native_rt.o
$CL /c /nologo /TC /std:c11 /O2 /MD /GS- /GL- /Oi- /EHs-c- /DNS_WIN /D_CRT_SECURE_NO_WARNINGS /Fo"$obj_dir/crt/ns_win_crt.obj" src/ns_win_crt.c
$ML64 /nologo /c /Fo"$obj_dir/crt/ns_win_chkstk.obj" src/ns_win_chkstk.asm
$LIBTOOL /nologo /OUT:bin/win64/ns_win_crt.lib "$obj_dir/crt/ns_win_crt.obj" "$obj_dir/crt/ns_win_chkstk.obj"

# Link bin/ns.exe using static libvcruntime.lib + inbox UCRT so zero vcruntime140.dll is imported.
echo "[MSVC] linking bin/ns.exe"
$LINK /nologo /OUT:bin/ns.exe /SUBSYSTEM:CONSOLE /STACK:67108864 \
    /NODEFAULTLIB:vcruntime.lib /NODEFAULTLIB:vcruntime_1.lib \
    "$obj_dir/core/"*.obj \
    msvcrt.lib libvcruntime.lib ucrt.lib ws2_32.lib advapi32.lib kernel32.lib user32.lib shell32.lib ole32.lib

# Generate the shader sources with this build of the AST interpreter.
wine bin/ns.exe run lib/shaders

# Compile feature module sources.
echo "[MSVC] compiling feature modules"
$CL /c $COMMON_CFLAGS $LIB_INC /Fo"$obj_dir/lib/" \
    lib/src/io.c lib/src/io.image.win.c \
    lib/src/os.c lib/src/os.win.c \
    lib/src/net.c lib/src/http.c lib/src/wasm_dev.c \
    lib/src/view.c lib/src/view.win.c \
    lib/src/gpu.c lib/src/gpu.dx12.c lib/src/ui.c \
    lib/src/audio.stub.c lib/src/desktop.win.c lib/src/scope.c

$CL /c $COMMON_CFLAGS $LIB_INC $ZLIB_DEFS /Fo"$obj_dir/lib/compress.obj" lib/src/compress.c

# Helper: build both bin/<name>.dll (with generated .def) and bin/lib<name>.a (static archive).
# Usage: build_mod <name> "<export_objs>" "<extra_static_objs>" "<link_libs>" "<exclude_prefixes...>"
build_mod() {
    name=$1
    exp_objs=$2
    extra_objs=$3
    libs=$4
    shift 4
    def_file="$obj_dir/$name.def"
    excludes=""
    for p in "$@"; do
        excludes="$excludes --exclude-prefix $p"
    done
    $PYTHON scripts/win_coff_tools.py gen-def "$def_file" $excludes $exp_objs
    echo "[MSVC] linking bin/$name.dll and bin/lib$name.a"
    $LINK /nologo /DLL /OUT:"bin/$name.dll" /IMPLIB:"$obj_dir/$name.imp.lib" /DEF:"$def_file" \
        /NODEFAULTLIB:vcruntime.lib /NODEFAULTLIB:vcruntime_1.lib \
        $exp_objs $extra_objs \
        msvcrt.lib libvcruntime.lib ucrt.lib $libs
    static_objs=""
    for o in $exp_objs $extra_objs; do
        case "$o" in
        *.imp.lib) ;;
        *) static_objs="$static_objs $o" ;;
        esac
    done
    $LIBTOOL /nologo /OUT:"bin/lib$name.a" $static_objs
}

build_mod io "$obj_dir/lib/io.obj $obj_dir/lib/io.image.win.obj" "$WEBP_OBJS" \
    "windowscodecs.lib ole32.lib"
build_mod os "$obj_dir/lib/os.obj $obj_dir/lib/os.win.obj" "$obj_dir/core/ns_os.obj $obj_dir/core/ns_type.obj" \
    "comdlg32.lib shell32.lib ole32.lib user32.lib advapi32.lib ws2_32.lib"
build_mod net "$obj_dir/lib/net.obj" "" "ws2_32.lib bcrypt.lib"
build_mod http "$obj_dir/lib/http.obj" "$obj_dir/net.imp.lib" "ws2_32.lib"
build_mod wasm_dev "$obj_dir/lib/wasm_dev.obj" "" "ws2_32.lib"
build_mod view "$obj_dir/lib/view.obj $obj_dir/lib/view.win.obj" "" "user32.lib gdi32.lib xinput.lib ole32.lib"
build_mod gpu "$obj_dir/lib/gpu.obj $obj_dir/lib/gpu.dx12.obj" "$obj_dir/view.imp.lib" "d3d12.lib dxgi.lib d3dcompiler.lib gdi32.lib user32.lib"
build_mod compress "$obj_dir/lib/compress.obj" "$ZLIB_OBJS" "" "z_"
build_mod ui "$obj_dir/lib/ui.obj" "$obj_dir/io.imp.lib $obj_dir/gpu.imp.lib $obj_dir/view.imp.lib $obj_dir/compress.imp.lib" "user32.lib gdi32.lib"
build_mod audio "$obj_dir/lib/audio.stub.obj" "" ""
build_mod desktop "$obj_dir/lib/desktop.win.obj" "$obj_dir/gpu.imp.lib $obj_dir/view.imp.lib" \
    "user32.lib gdi32.lib shell32.lib ole32.lib comdlg32.lib advapi32.lib uuid.lib"

SCOPE_RT_OBJS="$obj_dir/core/ns_cpu.obj $obj_dir/core/ns_cpu_gen.obj $obj_dir/core/ns_ssa.obj \
$obj_dir/core/ns_ast.obj $obj_dir/core/ns_ast_stmt.obj $obj_dir/core/ns_ast_expr.obj $obj_dir/core/ns_ast_print.obj \
$obj_dir/core/ns_token.obj $obj_dir/core/ns_shader.obj $obj_dir/core/ns_wgsl.obj \
$obj_dir/core/ns_vm_parse.obj $obj_dir/core/ns_vm_eval.obj $obj_dir/core/ns_vm_lib.obj $obj_dir/core/ns_vm_print.obj \
$obj_dir/core/ns_task.obj $obj_dir/core/ns_type.obj $obj_dir/core/ns_os.obj $obj_dir/core/ns_profile.obj $obj_dir/core/ns_fmt.obj $obj_dir/core/ns_win_ffi.obj"
$PYTHON scripts/win_coff_tools.py gen-def "$obj_dir/scope.def" "$obj_dir/lib/scope.obj"
echo "[MSVC] linking bin/scope.dll and bin/libscope.a"
$LINK /nologo /DLL /OUT:"bin/scope.dll" /IMPLIB:"$obj_dir/scope.imp.lib" /DEF:"$obj_dir/scope.def" \
    /NODEFAULTLIB:vcruntime.lib /NODEFAULTLIB:vcruntime_1.lib \
    "$obj_dir/lib/scope.obj" $SCOPE_RT_OBJS "$obj_dir/core/ns_native_rt.obj" \
    "$obj_dir/view.imp.lib" "$obj_dir/gpu.imp.lib" "$obj_dir/ui.imp.lib" "$obj_dir/os.imp.lib" \
    msvcrt.lib libvcruntime.lib ucrt.lib ws2_32.lib advapi32.lib kernel32.lib user32.lib shell32.lib
SCOPE_STATIC_RT_OBJS=""
for o in $SCOPE_RT_OBJS; do
    case "$o" in
    */ns_type.obj|*/ns_os.obj) ;;
    *) SCOPE_STATIC_RT_OBJS="$SCOPE_STATIC_RT_OBJS $o" ;;
    esac
done
$LIBTOOL /nologo /OUT:"bin/libscope.a" "$obj_dir/lib/scope.obj" $SCOPE_STATIC_RT_OBJS

# Generate plain-text Windows import manifest (zero Microsoft binary redistribution).
echo "[MSVC] generating bin/win64/imports.txt"
$PYTHON scripts/win_coff_tools.py gen-imports bin/win64/imports.txt $sdk_lib_dirs -- \
    bin/ns_native_rt.o bin/win64/ns_win_crt.lib bin/lib*.a

# Both tools use a wide-argument launcher beside their native program.
$CL /c $COMMON_CFLAGS /Fo"$obj_dir/ns_tool_launcher.obj" scripts/ns_tool_launcher_win.c
$LINK /nologo /OUT:bin/nsc.exe /SUBSYSTEM:CONSOLE /NODEFAULTLIB:vcruntime.lib /NODEFAULTLIB:vcruntime_1.lib \
    "$obj_dir/ns_tool_launcher.obj" msvcrt.lib libvcruntime.lib ucrt.lib kernel32.lib
cp bin/nsc.exe bin/ns_cook.exe
wine bin/ns.exe build --force --exe nsc -o bin/.nsc.exe
$PYTHON scripts/prepare_nsc_dx12.py
wine bin/ns.exe build --force --exe nscode/ns_cook -o bin/.ns_cook.exe

# Install SDK tree into $install_root.
echo "[MSVC] installing SDK into $install_root"
rm -rf "$install_root"
mkdir -p "$install_root/bin" "$install_root/lib/win64" "$install_root/ref" \
    "$install_root/share/nsc" "$install_root/share/nscode/ns_cook" \
    "$install_root/share/ns-runtime/src" "$install_root/share/ns-runtime/include" \
    "$install_root/share/ns-runtime/ref" "$install_root/share/ns-runtime/feature/src" \
    "$install_root/share/ns-runtime/feature/include" "$install_root/share/licenses/zlib"

cp bin/ns.exe bin/nsc.exe bin/.nsc.exe bin/ns_cook.exe bin/.ns_cook.exe "$install_root/bin/"
if [ -f bin/.nsc.exe.dx12 ]; then cp bin/.nsc.exe.dx12 "$install_root/bin/"; fi
sed 's/\r*$/\r/' scripts/bench_nsc_windows.ps1 > "$install_root/bin/bench_nsc_windows.ps1"
cp -R nscode/ns_cook/ns.mod nscode/ns_cook/src "$install_root/share/nscode/ns_cook/"
cp nsc/ns.mod nsc/*.ns "$install_root/share/nsc/"
sed 's/\r*$/\r/' scripts/nsc_launcher.cmd > "$install_root/bin/nsc.cmd"
printf '%s\n' "$version" > "$install_root/VERSION"
cp -r lib/*.ns "$install_root/ref/"
cp -r lib/wasm "$install_root/ref/"
cp -r lib/assets "$install_root/ref/"
cp sample/ns.svg "$install_root/ref/ns.svg"
cp bin/ns_native_rt.o "$install_root/lib/ns_native_rt.o"
cp bin/win64/ns_win_crt.lib "$install_root/lib/win64/ns_win_crt.lib"
cp bin/win64/imports.txt "$install_root/lib/win64/imports.txt"
cp bin/*.dll bin/lib*.a "$install_root/lib/"
cp -r include/. "$install_root/share/ns-runtime/include/"
cp third_party/zlib/LICENSE "$install_root/share/licenses/zlib/LICENSE"
mkdir -p "$install_root/share/licenses/libwebp"
for notice in COPYING PATENTS AUTHORS; do
    cp "$obj_dir/webp/$notice" "$install_root/share/licenses/libwebp/"
done

cp src/ns_fmt.c src/ns_type.c src/ns_profile.c src/ns_os.c \
   src/ns_token.c src/ns_ast.c src/ns_ast_stmt.c src/ns_ast_expr.c src/ns_ast_print.c \
   src/ns_vm_parse.c src/ns_vm_eval.c src/ns_task.c src/ns_vm_lib.c src/ns_embedded_ffi.c \
   src/ns_vm_print.c src/ns_shader.c src/ns_wgsl.c src/ns_native_rt.c src/ns_cpu.c \
   "$install_root/share/ns-runtime/src/"

cp lib/std.ns lib/nn.ns lib/shader.ns lib/simd.ns lib/task.ns lib/view.ns lib/ui.ns lib/ui_icons.ns \
   lib/os.ns lib/gpu.ns lib/io.ns lib/net.ns lib/net_wire.ns lib/net_rudp.ns lib/net_mesh.ns lib/compress.ns \
   lib/audio.ns lib/json.ns lib/archive.ns lib/nsfont.ns lib/font.ns \
   "$install_root/share/ns-runtime/ref/"

cp lib/src/io.c lib/src/io.image.win.c lib/src/net.c lib/src/os.c lib/src/os.win.c \
   lib/src/view.c lib/src/view.win.c lib/src/gpu.c lib/src/gpu.dx12.c lib/src/ui.c \
   lib/src/compress.c \
   lib/src/audio.stub.c lib/src/desktop.win.c \
   "$install_root/share/ns-runtime/feature/src/"

cp lib/include/io.internal.h lib/include/io.webp.internal.h \
   lib/include/net.h lib/include/os.h lib/include/os_regex_win.h \
   lib/include/view.h lib/include/gpu.h lib/include/gpu_const.h \
   lib/include/ns_sdk_shaders.generated.h lib/include/compress.h lib/include/audio.h \
   "$install_root/share/ns-runtime/feature/include/"

mkdir -p "$install_root/share/ns-runtime/feature/include/webp"
cp "$obj_dir/webp/src/webp/types.h" "$obj_dir/webp/src/webp/decode.h" \
   "$install_root/share/ns-runtime/feature/include/webp/"

echo "[MSVC] done -> $install_root"
