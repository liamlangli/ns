#!/bin/sh
# Exercise the optimizers shipped in the Windows SDK. Set NS_HLSL_WINE=1
# in the MSVC release container, or run under a Windows developer shell.
set -eu
if [ "$#" -eq 0 ]; then
    echo "usage: $0 hlsl-directory [...]" >&2
    exit 2
fi
if [ "${NS_HLSL_WINE:-0}" = 1 ]; then
    sdk="${MSVC_ROOT:-/opt/msvc}/Windows Kits/10/bin"
    fxc=${FXC:-$(find "$sdk" -path '*/x64/fxc.exe' | sort | tail -n 1)}
    dxc=${DXC:-$(find "$sdk" -path '*/x64/dxc.exe' | sort | tail -n 1)}
    test -s "$fxc" && test -s "$dxc" || { echo 'Missing Windows SDK FXC or DXC' >&2; exit 1; }
    export WINEDLLOVERRIDES=d3dcompiler_47,dxcompiler,dxil=n
    run_compiler() { timeout -k 5 180 wine "$@"; }
else
    fxc=${FXC:-fxc.exe}
    dxc=${DXC:-dxc.exe}
    # Git Bash must leave /T, /Fo and other Windows options unchanged.
    export MSYS2_ARG_CONV_EXCL='*'
    run_compiler() { "$@"; }
fi
tmp=$(mktemp -d "${TMPDIR:-/tmp}/nsc-hlsl.XXXXXXXX")
trap 'rm -rf "$tmp"' EXIT
trap 'exit 1' HUP INT TERM

compile() {
    rm -f output.bin
    if ! run_compiler "$1" /nologo /T "$2" /E "$entry" /O3 /Fo output.bin input.hlsl >compile.log 2>&1 ||
        ! test -s output.bin; then
        echo "$entry failed $2 /O3" >&2
        cat compile.log >&2
        exit 1
    fi
}

for dir in "$@"; do
    count=0
    for src in "$dir"/*.hlsl; do
        test -s "$src" || { echo "Empty or missing HLSL in $dir" >&2; exit 1; }
        name=${src##*/}
        entry=${name%.hlsl}
        case "$entry" in
            cs_*) stage=cs ;;
            vs_*) stage=vs ;;
            fs_*|ps_*) stage=ps ;;
            *) echo "Unknown HLSL stage in $src" >&2; exit 1 ;;
        esac
        cp "$src" "$tmp/input.hlsl"
        (
            cd "$tmp"
            compile "$fxc" "${stage}_5_1"
            compile "$dxc" "${stage}_6_0"
        )
        count=$((count + 1))
    done
    echo "FXC SM5.1 and DXC SM6.0 /O3 compiled $count entries in $dir"
done
