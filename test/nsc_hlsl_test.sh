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
test "$(thread_shape standalone/cs_ncpu_compile.hlsl)" = 8,1,1
grep -q '^groupshared int r\[' standalone/cs_ncpu_compile.hlsl
grep -q '^int r\[' standalone/cs_compile_block.hlsl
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

# A leading struct copy may use the parameter's slots in bumped, while
# inspect_pair needs independent slots because it reads the original again.
# Nested arguments must also keep earlier arguments alive across calls.
# Cross two group boundaries and keep enough scalar locals live to use the
# shared stack. Exercise comparisons as values, short-circuit tests and loops.
cat >slots.ns <<'NS'
use std
use shader
use gpu
struct sample_pair { x: i32, y: i32 }
fn add_pair_values(a: i32, b: i32) i32 { return a + b }
fn bumped(p: sample_pair, amount: i32) sample_pair {
    let local = p
    local.x = local.x + amount
    return local
}
fn inspect_pair(p: sample_pair, amount: i32) i32 {
    let local = p
    local.x = local.x + amount
    return local.x * 100 + p.x * 10 + p.y
}
fn cs_slots() void {
    let id = shader_global_id_x()
    if id >= 19 { return }
    let p = sample_pair { 7 + id, 4 }
    let x = inspect_pair(bumped(p, add_pair_values(1, 2)), add_pair_values(p.y, 0)) + p.x
    let even = (id & 1) == 0
    if (id < 10 || id >= 16) && even {
        for j in 0 to 3 { x = x + j }
    }
    if (id as u32) < 8u && (x as f32) >= 1000.0 { x = x + 5 }
NS
awk 'BEGIN {
    for (i = 0; i < 64; i++) print "    let t" i " = id + " i
    for (i = 0; i < 64; i++) print "    x = x + t" i
    for (i = 0; i < 256; i++) print "    if x < " i " { x = x + " i " }"
}' >>slots.ns
cat >>slots.ns <<'NS'
    shader_buffer_store_i32(0, id, x)
}
fn main() {
    assert gpu_request_default_device()
    let addr = gpu_malloc(76ul, GPU_MEM_DEVICE, "slots")
    let shader_id = gpu_shader_compute(cs_slots).resource_id
    assert addr != 0ul && shader_id != 0u
    gpu_set_shader(shader_id)
    gpu_set_storage(addr)
    gpu_dispatch("slots", 19, 1, 1)
    gpu_stage_read(addr, 76ul)
    gpu_wait_idle()
    let value = [i32](19)
    assert gpu_read(addr, value, 76ul)
    for id in 0 to 19 {
        let expected = 1511 + 111 * id + 2016 + 64 * id
        if (id < 10 || id >= 16) && (id & 1) == 0 { expected = expected + 3 }
        if id < 8 { expected = expected + 5 }
        assert value[id] == expected
    }
    gpu_shader_destroy(shader_id)
    gpu_free(addr)
    gpu_destroy_device()
    print("slots: PASS\n")
}
NS
run_host "$ns" --shader hlsl --entry cs_slots slots.ns -o slots.hlsl
run_host "$nsc" shaders slots.ns --cpu --hlsl -o slots
grep -q '^static const uint4 ns_prog' slots.hlsl
grep -q '^groupshared int r\[' slots.hlsl
grep -q 'ns_word(pc)>>16' slots.hlsl
normalize slots.hlsl >expected
normalize slots/cs_slots.hlsl >actual
cmp expected actual
if [ "${NS_DX12_RUNTIME_TESTS:-0}" = 1 ]; then
    if [ "${NS_HLSL_WINE:-0}" = 1 ]; then
        # Wine resolves D3DCompiler from the program directory before its
        # built-in system DLL. Keep the native compiler local to this probe.
        run_host "$ns" build --exe slots.ns -o slots.exe
        cp "$(dirname "$dxc")/d3dcompiler_47.dll" .
        WINEDLLOVERRIDES=d3dcompiler_47=n run_host "$tmp/slots.exe" >slots.log
    else
        run_host "$ns" run slots.ns >slots.log
    fi
    grep -q 'slots: PASS' slots.log
    if [ -s "$(dirname "$nsc")/.nsc.exe.dx12" ]; then
        # A dynamic target links all four dialects. Check that a clean
        # verified build takes every compiler kernel from the SDK.
        cat >dialects.ns <<'NS'
use shader
fn cs_dialects() void { shader_buffer_store_i32(0, 0, 2) }
fn lower(target: str) str { return shader_transpile(cs_dialects, target) }
fn main() { assert lower("wgsl").len > 64 }
NS
        run_host "$nsc" build --cpu dialects.ns -o cpu.nsc >cpu.log
        NS_GPU_SHADER_PERF=1 NS_SHADER_CACHE=0 NSC_TIMINGS=0 NS_COLOR=1 NO_COLOR=1 \
            run_host "$nsc" build --verify dialects.ns -o verified.nsc >verify.log 2>&1
        cmp cpu.nsc verified.nsc
        grep -q 'CPU (base).*GPU .*Delta .*Delta %  *Speedup' verify.log
        grep -q '^  Overall .*% .*%' verify.log
        for kernel in ncpu_compile ncpu_index ncpu_lex shader_analyze shader_count_msl \
                      shader_emit_msl scan_local scan_chunks scan_add wgsl_emit; do
            grep -q "cs_$kernel cs_5_1 packed" verify.log
        done
        if grep -q '^\[dx12 dispatch\]' verify.log; then
            for label in 'symbol index' 'token lookup' 'ncpu compile'; do
                grep -q "^\[dx12 dispatch\] nsc $label [0-9].*ms" verify.log
            done
        fi
        echo 'PASS: verified Windows build uses all precompiled kernels'
    fi
fi
echo 'PASS: matching compact calls, comparisons and per-thread stack slots'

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
    sh "$root/scripts/check_nsc_hlsl.sh" standalone "$native" depth-hlsl slots
fi
