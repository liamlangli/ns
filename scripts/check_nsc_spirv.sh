#!/bin/sh
# Compile and validate the modules emitted by nsc shaders --glsl / --hlsl.
set -eu
if [ "$#" -eq 0 ]; then
    echo "usage: $0 shader-dir [...]" >&2
    exit 2
fi
glslang=${GLSLANG:-glslang}
validator=${SPIRV_VAL:-spirv-val}
if [ -z "${GLSLANG:-}" ] && ! command -v "$glslang" >/dev/null 2>&1; then
    glslang=glslangValidator
fi
tmp=$(mktemp -d "${TMPDIR:-/tmp}/nsc-spirv.XXXXXXXX")
trap 'rm -rf "$tmp"' EXIT
trap 'exit 1' HUP INT TERM
for dir in "$@"; do
    count=0
    for file in "$dir"/*.glsl "$dir"/*.hlsl; do
        [ -f "$file" ] || continue
        name=${file##*/}
        case "$name" in
            cs_*) stage=comp ;;
            vs_*) stage=vert ;;
            fs_*|ps_*) stage=frag ;;
            *) echo "Unknown stage for $file" >&2; exit 1 ;;
        esac
        # Validation needs SPIR-V, without expensive HLSL inlining of
        # the compiler's own compute kernels.
        case "$name" in
            *.hlsl) "$glslang" -V -S "$stage" -D -Od -e "${name%.*}" "$file" -o "$tmp/module.spv" ;;
            *) "$glslang" -V -S "$stage" "$file" -o "$tmp/module.spv" ;;
        esac
        "$validator" "$tmp/module.spv"
        count=$((count + 1))
    done
    if [ "$count" -eq 0 ]; then
        echo "No GLSL or HLSL modules in $dir" >&2
        exit 1
    fi
    echo "Validated $count modules in $dir"
done
