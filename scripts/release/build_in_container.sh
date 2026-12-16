#!/bin/sh
# Run inside a release builder image (scripts/release/*.Dockerfile) with the
# exported source at /work/src. Installs the release build into /work/home/.ns.
#
#   build_in_container.sh linux|windows
set -eu
target=${1:?target}
cd /work/src

case "$target" in
linux)
    # Debian's libshaderc.so is missing its glslang and SPIRV-Tools
    # dependencies; link the static libraries into gpu.so instead, which also
    # spares users a libshaderc install.
    shaderc='-Wl,--start-group -l:libshaderc_combined.a -l:libglslang.a -l:libMachineIndependent.a'
    shaderc="$shaderc -l:libGenericCodeGen.a -l:libOSDependent.a -l:libOGLCompiler.a -l:libHLSL.a"
    shaderc="$shaderc -l:libSPIRV.a -l:libSPIRV-Tools-opt.a -l:libSPIRV-Tools.a -Wl,--end-group -lstdc++ -lpthread"
    make NS_DEBUG=0 install NS_HOME=/work/home "NS_SHADERC_LIB=$shaderc"
    ;;
windows)
    make OS=Windows NS_DEBUG=0 install NS_HOME=/work/home
    root=/work/home/.ns
    # Smoke test the result the way a user would start it, without the
    # builder's /ucrt64 on the DLL search path.
    export WINEPATH=
    ns="$root/bin/ns.exe"
    cd "$(mktemp -d)"
    # Minimal Wine prefixes can lack the WIC factory registration.
    wine regsvr32 /s windowscodecs.dll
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
    curl -fs --retry 5 --retry-connrefused --max-time 10 http://127.0.0.1:18765/ -o index.html || { echo "Wasm server did not respond" >&2; exit 1; }
    test -s index.html
    kill "$server"
    ;;
*)
    echo "build_in_container: unknown target $target" >&2
    exit 2
    ;;
esac
