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
    # that one gpu.so from lib/, rather than bundling modules per app.
    export NS_LINUX_SHARED_APP=1
    shaderc='-Wl,--start-group -l:libshaderc_combined.a -l:libglslang.a -l:libMachineIndependent.a'
    shaderc="$shaderc -l:libGenericCodeGen.a -l:libOSDependent.a -l:libOGLCompiler.a -l:libHLSL.a"
    shaderc="$shaderc -l:libSPIRV.a -l:libSPIRV-Tools-opt.a -l:libSPIRV-Tools.a -Wl,--end-group -lstdc++ -lpthread"
    make -j"$jobs" NS_DEBUG=0 NS_VERSION="${NS_VERSION:-}" install NS_HOME=/work/home "NS_SHADERC_LIB=$shaderc"
    ;;
windows)
    NS_HOME=/work/home NS_VERSION="${NS_VERSION:-}" sh /work/src/scripts/build_windows_msvc.sh
    root=/work/home/.ns
    test -s "$root/bin/.nsc.exe.dx12"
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
    # Exercise SDK lookup and linking outside the active ANSI code page.
    portable="$smoke_tmp/独立 SDK"
    cp -R "$root" "$portable"
    wine "$portable/bin/ns.exe" run /work/src/test/ns_windows_native_test.ns "$portable"
    wine "$ns" test /work/src/nscode/ns_cook
    (cd /work/src && wine "$ns" run test/io_image_test.ns)
    nsc="$root/bin/nsc.exe"
    printf 'let answer = 40\nanswer + 2\n' >repl.txt
    wine "$nsc" <repl.txt >repl.log
    tr -d '\r' <repl.log | grep -q '> 42$'
    wine "$nsc" --help | grep -q 'nsc lens'
    sh /work/src/scripts/release/check_windows_cook.sh
    NS="$ns" NSC="$root/bin/nsc.exe" NS_HLSL_WINE=1 sh /work/src/test/nsc_hlsl_test.sh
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
    # A private installed app keeps the console, Unicode argv and status.
    cat >echo_args.ns <<'NS'
use std
use os
fn main() i32 {
    assert os_env("NS_ARGC") == "3"
    assert os_env("NS_ARG0") == "中文 path"
    assert os_env("NS_ARG1") == ""
    assert os_env("NS_ARG2") == "--help"
    print("argument probe passed\n")
    return 7
}
NS
    wine "$ns" build --exe echo_args.ns -o ns_argsprobe.exe
    cp ns_argsprobe.exe "$root/bin/"
    code=0
    wine "$nsc" argsprobe '中文 path' '' --help >app.log || code=$?
    rm -f "$root/bin/ns_argsprobe.exe"
    test "$code" = 7 && grep -q 'argument probe passed' app.log || exit 1
    wine "$ns" create smoke >/dev/null
    cd smoke
    wine "$ns" run
    wine "$ns" build
    wine cmd /c 'bin\smoke.cmd'
    NO_COLOR= NS_COLOR=1 wine "$nsc" build --cpu -o color.nsc >color.log
    NO_COLOR=1 NS_COLOR=1 wine "$nsc" build --cpu -o plain.nsc >plain.log
    grep -Fq "$(printf '\033')[1;32mnsc build" color.log
    grep -q '^  Output .*plain.nsc' plain.log
    if grep -Fq "$(printf '\033')" plain.log; then exit 1; fi
    cmp color.nsc plain.nsc
    mkdir -p test
    cat >test/modules_test.ns <<'NS'
use std
use io
use gpu

fn main() {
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
    wine "$nsc" check --target wasm
    wine "$nsc" build
    for driver in "$ns" "$nsc"; do
        port=18765
        if [ "$driver" = "$nsc" ]; then port=18766; fi
        wine "$driver" run --port "$port" &
        server=$!
        i=0
        while [ "$i" -lt 100 ]; do
            if curl -fs --max-time 2 "http://127.0.0.1:$port/" -o "index-$port.html" 2>/dev/null; then
                break
            fi
            i=$((i + 1))
            sleep 0.1
        done
        test -s "index-$port.html" || { echo "$driver Web server did not respond" >&2; wineserver -k 2>/dev/null || true; exit 1; }
        curl -fs --max-time 5 "http://127.0.0.1:$port/smoke.wasm" -o "smoke-$port.wasm"
        cmp bin/smoke.wasm "smoke-$port.wasm"
        kill "$server" 2>/dev/null || true
        wait "$server" 2>/dev/null || true
    done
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
        (cd "nscode/$app" && tar -cf - --exclude ./bin --exclude ./dist --exclude ./node_modules --exclude ./test .) | (cd "$share" && tar -xf -)
        : > "$share/.ns-resources"
    done
    wineserver -k 2>/dev/null || true
    cl /nologo /TC /std:c11 /experimental:c11atomics /O2 /MD /DNS_WIN /D_CRT_SECURE_NO_WARNINGS \
        /Iinclude /Iinclude/asm /Iinclude/os /Ibin /Ilib/include test/desktop_win_capture_test.c \
        /Fobin/desktop_win_capture_test.obj /Febin/test_capture.exe /link bin/msvc-obj/view.imp.lib user32.lib gdi32.lib shell32.lib comdlg32.lib
    wine bin/test_capture.exe
    wineserver -k 2>/dev/null || true
    xvfb-run -a wine "$ns" run test/gpu_dx12_test.ns
    # Start a new Wine session on a display so the keyboard tests exercise
    # real window events. Only the test process gets the MinGit search path.
    xvfb-run -a -s "-screen 0 1600x1000x24" sh scripts/release/check_windows_lens.sh
    ;;
*)
    echo "build_in_container: unknown target $target" >&2
    exit 2
    ;;
esac
