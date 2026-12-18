#!/bin/sh
# Run inside a release builder image (scripts/release/*.Dockerfile) with the
# exported source at /work/src. Installs the release build into /work/home/.ns.
#
#   build_in_container.sh linux|windows
set -eu
target=${1:?target}
cd /work/src
jobs=$(nproc 2>/dev/null || echo 4)

case "$target" in
linux)
    # Debian's libshaderc.so is missing its glslang and SPIRV-Tools
    # dependencies; link the static libraries into gpu.so instead, which also
    # spares users a libshaderc install. SDK apps are plain ELFs that load
    # that one gpu.so from lib/, rather than an AppImage each.
    export NS_LINUX_SHARED_APP=1
    shaderc='-Wl,--start-group -l:libshaderc_combined.a -l:libglslang.a -l:libMachineIndependent.a'
    shaderc="$shaderc -l:libGenericCodeGen.a -l:libOSDependent.a -l:libOGLCompiler.a -l:libHLSL.a"
    shaderc="$shaderc -l:libSPIRV.a -l:libSPIRV-Tools-opt.a -l:libSPIRV-Tools.a -Wl,--end-group -lstdc++ -lpthread"
    make -j"$jobs" NS_DEBUG=0 NS_VERSION="${NS_VERSION:-}" install NS_HOME=/work/home "NS_SHADERC_LIB=$shaderc"
    ;;
windows)
    make -j"$jobs" OS=Windows NS_DEBUG=0 NS_VERSION="${NS_VERSION:-}" install NS_HOME=/work/home
    root=/work/home/.ns
    # Keep the Windows driver, assembler, linker and x64 libraries in a
    # directory managed by both the PowerShell installer and ns upgrade.
    python3 - "$root/share/llvm" <<'PYTHON'
from pathlib import Path
from zipfile import ZipFile
import sys

dest = Path(sys.argv[1])
with ZipFile('/work/llvm-mingw-20241217-ucrt-x86_64.zip') as sdk:
    for item in sdk.namelist():
        name = item.split('/', 1)[1]
        if name.endswith('/'):
            continue
        if (name in ('LICENSE.TXT', 'bin/clang.exe', 'bin/clang-19.exe',
                     'bin/x86_64-w64-mingw32-clang.exe', 'bin/ld.lld.exe',
                     'bin/x86_64-w64-windows-gnu.cfg', 'bin/mingw32-common.cfg',
                     'lib/clang/19/lib/windows/libclang_rt.builtins-x86_64.a')
                or name.startswith('x86_64-w64-mingw32/lib/')
                or (name.startswith('bin/') and name.endswith('.dll'))):
            path = dest / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(sdk.read(item))
PYTHON
    # Smoke test the result the way a user would start it, without the
    # builder's /ucrt64 on the DLL search path.
    export WINEPATH=
    ns="$root/bin/ns.exe"
    smoke_tmp=$(mktemp -d)
    cd "$smoke_tmp"
    wineserver -p=30 >/dev/null 2>&1 || true
    # Minimal Wine prefixes can lack the WIC factory registration.
    wine regsvr32 /s windowscodecs.dll
    mkdir -p native/src
    printf '%s\n' 'name = "probe"' 'type = "cli"' 'source = "src"' 'entry = "main.ns"' 'target = "exec"' >native/ns.mod
    printf '%s\n' 'use std' 'fn main() i32 {' '    print("native probe")' '    return 37' '}' >native/src/main.ns
    (cd native && {
        code=0
        wine "$ns" run --require-native >probe.log || code=$?
        cat probe.log
        test "$code" = 37 && test -s bin/probe.exe && grep -q 'native probe' probe.log
    })
    wine "$ns" create smoke >/dev/null
    cd smoke
    wine "$ns" run
    wine "$ns" build
    wine cmd /c 'bin\smoke.cmd'
    mkdir -p test
    cp "$root/ref/assets/latin_mono.png" atlas.png
    cat >test/modules_test.ns <<'NS'
use std
use io
use secure
use gpu

fn main() {
    secure_close(-1)
    let image = io_load_image("atlas.png")
    io_image_destroy(image)
    assert gpu_shader_target() == "hlsl"
    assert pow(2.0, 3.0) == 8.0
}
NS
    wine "$ns" test
    echo 'target = "wasm"' >>ns.mod
    wine "$ns" build
    wine "$ns" run --port 18765 &
    server=$!
    i=0
    while [ "$i" -lt 100 ]; do
        if curl -fs --max-time 2 http://127.0.0.1:18765/ -o index.html 2>/dev/null; then
            break
        fi
        i=$((i + 1))
        sleep 0.1
    done
    test -s index.html || { echo "Wasm server did not respond" >&2; kill "$server" 2>/dev/null || true; wineserver -k 2>/dev/null || true; exit 1; }
    kill "$server" 2>/dev/null || true
    wait "$server" 2>/dev/null || true
    wineserver -k 2>/dev/null || true
    rm -rf "$smoke_tmp"
    ;;
*)
    echo "build_in_container: unknown target $target" >&2
    exit 2
    ;;
esac
