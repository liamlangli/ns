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
    NS_HOME=/work/home NS_VERSION="${NS_VERSION:-}" sh /work/src/scripts/build_windows_msvc.sh
    root=/work/home/.ns
    # Smoke test the result the way a user would start it, with zero MSYS2/LLVM/MinGW DLLs.
    export WINEPATH=
    # Wine maps wide paths through the Unix locale. POSIX hides non-ASCII names.
    export LANG=C.UTF-8 LC_ALL=C.UTF-8
    ns="$root/bin/ns.exe"
    smoke_tmp=$(mktemp -d)
    cd "$smoke_tmp"
    wineserver -p=30 >/dev/null 2>&1 || true
    # Minimal Wine prefixes can lack the WIC factory registration.
    wine regsvr32 /s windowscodecs.dll
    wine "$root/bin/ns.exe" run /work/src/test/ns_windows_native_test.ns "$root"
    mkdir -p native/src
    printf '%s\n' 'name = "probe"' 'type = "cli"' 'source = "src"' 'entry = "main.ns"' 'target = "exec"' >native/ns.mod
    printf '%s\n' 'use std' 'fn main() i32 {' '    print("native probe")' '    return 37' '}' >native/src/main.ns
    (cd native && {
        code=0
        wine "$ns" run --require-native >probe.log || code=$?
        cat probe.log
        test "$code" = 37 && test -s bin/probe.exe && grep -q 'native probe' probe.log
        cpu_code=0
        wine "$ns" run --cpu >cpu.log || cpu_code=$?
        cat cpu.log
        test "$cpu_code" = 0 && grep -q 'native probe' cpu.log
    })
    wine "$ns" create smoke >/dev/null
    cd smoke
    wine "$ns" run
    wine "$ns" build
    wine cmd /c 'bin\smoke.cmd'
    mkdir -p test
    cat >test/modules_test.ns <<'NS'
use std
use io
use secure
use storage
use gpu

fn main() {
    secure_close(-1)
    let rnd = secure_random_hex(16)
    assert rnd.len == 32
    let h = secure_password_hash("correct-horse-battery")
    assert h.len == 100
    assert secure_password_verify("correct-horse-battery", h)
    assert !secure_password_verify("wrong-password-123", h)
    let db = storage_db_open(":memory:")
    assert storage_db_exec(db, "CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT); INSERT INTO t (name) VALUES ('ns');")
    let st = storage_db_prepare(db, "SELECT name FROM t;")
    assert storage_stmt_step(st) == STORAGE_STEP_ROW
    assert storage_stmt_column_str(st, 0) == "ns"
    storage_stmt_finalize(st)
    storage_db_close(db)
    let src_pixels = [u8](16)
    for i in 0 to 16 { src_pixels[i] = (i * 17) as u8 }
    let src_image = io_image { 2, 2, 4, src_pixels }
    assert io_save_image("atlas.png", ref src_image)
    let image = io_load_image("atlas.png")
    assert image.width == 2 && image.height == 2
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

    # Build and stage Windows executables and resources for ns_lens and ns_vision.
    cd /work/src
    for app in ns_lens ns_vision; do
        echo "[WIN] building nscode/$app"
        wine "$ns" build --force "nscode/$app"
        artifact=""
        for candidate in "nscode/$app/bin/$app/$app.exe" "nscode/$app/bin/$app.exe"; do
            if [ -f "$candidate" ]; then
                artifact="$candidate"
                break
            fi
        done
        test -n "$artifact" || { echo "build_in_container: nscode/$app produced no .exe" >&2; exit 1; }
        cp "$artifact" "$root/bin/$app.exe"
        share="$root/share/nscode/$app"
        rm -rf "$share"
        mkdir -p "$share"
        (cd "nscode/$app" && tar -cf - --exclude ./bin --exclude ./test .) | (cd "$share" && tar -xf -)
        : > "$share/.ns-resources"
    done
    wineserver -k 2>/dev/null || true
    ;;
*)
    echo "build_in_container: unknown target $target" >&2
    exit 2
    ;;
esac
