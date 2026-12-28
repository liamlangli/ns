#!/bin/sh
# Compare native ns with standalone nsc on the large scalar kernels that
# used to exhaust the Direct3D optimizers. Keep the bindings in the check
# even though the two compilers enumerate them in different orders.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
ns=${NS:-$root/bin/ns}
nsc=${NSC:-$root/bin/nsc}
run_host() {
    if [ "${NS_HLSL_WINE:-0}" = 1 ]; then wine "$@"; else "$@"; fi
}
tmp=$(mktemp -d "${TMPDIR:-/tmp}/nsc-hlsl-test.XXXXXXXX")
trap 'rm -rf "$tmp"' EXIT
trap 'exit 1' HUP INT TERM
cd "$tmp"
native="Lens's shaders & 输出"
mkdir "$native" nsc
if [ "${NS_HLSL_WINE:-0}" = 1 ]; then
    # Exercise ns.exe's DXC discovery and Windows argument handling too.
    sdk="${MSVC_ROOT:-/opt/msvc}/Windows Kits/10/bin"
    dxc=${DXC:-$(find "$sdk" -path '*/x64/dxc.exe' | sort | tail -n 1)}
    test -s "$dxc" || { echo 'Missing Windows SDK DXC' >&2; exit 1; }
    export WINEPATH="$(winepath -w "$(dirname "$dxc")")${WINEPATH:+;$WINEPATH}"
    export WINEDLLOVERRIDES=dxcompiler,dxil=n
fi
cp "$root/nsc/ns.mod" "$root"/nsc/*.ns nsc/
run_host "$nsc" shaders nsc --cpu --hlsl -o standalone
set -- standalone/cs_*.hlsl
test "$#" -ge 20
# A one-row dispatch must claim each symbol slot exactly once.
thread_shape() {
    awk -F'[()]' '/numthreads/ { gsub(/ /, "", $2); print $2 }' "$1"
}
for kernel in cs_ncpu_index cs_ncpu_lex; do
    test "$(thread_shape "standalone/$kernel.hlsl")" = 64,1,1
done
normalize() {
    grep ' : register(' "$1" | LC_ALL=C sort
    sed -n '/^static const uint4 ns_prog/,$p' "$1"
}
for family in block ncpu shader; do
    case "$family" in
        block) entries=cs_compile_block ;;
        ncpu) entries=cs_ncpu_compile ;;
        shader) entries='cs_shader_count_msl cs_shader_emit_msl' ;;
    esac
    # ns --shader takes one source file. Inline only the module imports.
    {
        echo 'use std'
        echo 'use shader'
        sed '/^use /d' nsc/block_ir.ns
        if [ "$family" != block ]; then sed '/^use /d' "nsc/${family}_ir.ns"; fi
        sed '/^use /d' "nsc/${family}_kernel.ns"
    } >kernel.ns
    for entry in $entries; do
        file="$entry.hlsl"
        set -- --shader hlsl --entry "$entry"
        if [ "${NS_HLSL_WINE:-0}" = 1 ]; then set -- "$@" --shader-bin; fi
        run_host "$ns" "$@" kernel.ns -o "$native/$file"
        if [ "${NS_HLSL_WINE:-0}" = 1 ]; then
            binary="$native/$file.$entry.dxil"
            test -s "$binary" && test "$(head -c 4 "$binary")" = DXBC || {
                echo "Missing or invalid DXIL from ns --shader-bin for $entry" >&2
                exit 1
            }
        fi
        grep -q '^static const uint4 ns_prog' "standalone/$file"
        normalize "standalone/$file" >expected
        normalize "$native/$file" >actual
        cmp expected actual || { echo "$entry HLSL mismatch" >&2; exit 1; }
    done
done
echo 'PASS: ns and nsc generated matching HLSL programs and bindings'

# Exercise the branch threshold and both fallback paths with typed kernels.
# Y indexing requires the original thread shape. 4000 branches overflow the
# SM5 immediate constant buffer even though the source uses only two slots.
for sample in 255:x 256:x 300:y 4000:x; do
    {
        echo 'use shader'
        echo 'fn cs_check() void {'
        echo "    let id = shader_global_id_${sample#*:}()"
        echo '    let x = shader_buffer_i32(0, id)'
        awk -v n="${sample%:*}" 'BEGIN {
            for (i = 0; i < n; i++) print "    if x > " i " { x = x + " i " }"
        }'
        echo '    shader_buffer_store_i32(1, id, x)'
        echo '}'
    } >branch.ns
    run_host "$ns" --shader hlsl --entry cs_check branch.ns -o check.hlsl
    run_host "$nsc" shaders branch.ns --cpu --hlsl -o branch
    for file in check.hlsl branch/cs_check.hlsl; do
        grep -q '\.Store(' "$file"
        case "$sample" in
            256:x) shape='8,1,1' ;;
            *:x) shape='64,1,1' ;;
            *:y) shape='8,8,1' ;;
        esac
        test "$(thread_shape "$file")" = "$shape"
        if [ "$sample" = 256:x ]; then
            grep -q '^static const uint4 ns_prog' "$file"
        elif grep -q '^static const uint4 ns_prog' "$file"; then
            echo "Unexpected compact HLSL for $sample in $file" >&2
            exit 1
        fi
    done
done
echo 'PASS: HLSL branch threshold, multidimensional and table-size fallbacks'
# Two fragment entries share a helper signature but need different depth
# resources. Cross-check the binding shape on each backend.
cat >shadow.ns <<'NS'
use shader
struct fragment_in { position: float4, uv: float2 }
fn sample_visibility(p: float3) f32 { return shader_sample_shadow(p) }
fn fs_depth(data: fragment_in) float4 {
    let v = sample_visibility(float3 { data.uv.x, data.uv.y, 0.25 })
    return float4 { v, v, v, 1.0 }
}
fn fs_layers(data: fragment_in) float4 {
    let v = shader_sample_shadow_array(float3 { data.uv.x, data.uv.y, 0.25 }, 3)
    return float4 { v, v, v, 1.0 }
}
NS
for lang in hlsl wgsl glsl; do
    run_host "$nsc" shaders shadow.ns --cpu "--$lang" -o "depth-$lang"
done
grep -q 'Texture2D<float> ns_shadow_map' depth-hlsl/fs_depth.hlsl
grep -q 'Texture2DArray<float> ns_shadow_map' depth-hlsl/fs_layers.hlsl
grep -q 'SampleCmpLevelZero' depth-hlsl/fs_layers.hlsl
grep -q 'texture_depth_2d;' depth-wgsl/fs_depth.wgsl
grep -q 'texture_depth_2d_array;' depth-wgsl/fs_layers.wgsl
grep -q 'textureSampleCompareLevel' depth-wgsl/fs_layers.wgsl
grep -q 'sampler2DShadow' depth-glsl/fs_depth.glsl
grep -q 'sampler2DArrayShadow' depth-glsl/fs_layers.glsl
if [ -n "${NS_WEBGPU_CHROME:-}" ]; then
    node "$root/scripts/check_nsc_wgsl.mjs" "$tmp/depth-wgsl"
fi
cat >>shadow.ns <<'NS'
fn fs_conflict(data: fragment_in) float4 {
    return fs_depth(data) + fs_layers(data)
}
NS
for lang in hlsl wgsl glsl; do
    if run_host "$nsc" shaders shadow.ns --cpu "--$lang" -o conflict >error.log 2>&1; then
        echo "Accepted incompatible depth texture declarations in $lang" >&2
        exit 1
    fi
    grep -q 'conflicting texture types' error.log
done
if [ "${NS_HLSL_WINE:-0}" = 1 ] || [ "${NS_HLSL_TESTS:-0}" = 1 ]; then
    sh "$root/scripts/check_nsc_hlsl.sh" standalone "$native" depth-hlsl
fi
