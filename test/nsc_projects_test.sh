#!/bin/sh
# Build the checked-in projects without a host compiler. Exercise the CLI
# programs and inspect the desktop frame loop without opening test windows.
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
nsc=${NSC:-$root/bin/nsc}
ns=$root/bin/ns
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
unset NS_EXECUTABLE NSC_TIMINGS NSC_FUNCTION_STATS
cd "$tmp"
mkdir scaffold
(cd scaffold && "$ns" init >init.log)
cmp "$root/AGENTS.md" scaffold/AGENTS.md
# All installed SDK sources must be reproducible from the typed functions.
mkdir -p host/lib/include host/lib/wasm
(cd host && "$ns" run "$root/lib/shaders")
for file in lib/include/ns_sdk_shaders.generated.h lib/wasm/gpu_shaders.generated.js \
            lib/wasm/ui_shaders.generated.js lib/wasm/xr_shaders.generated.js; do
    cmp "$root/$file" "host/$file"
done

cat >runtime <<'SH'
#!/bin/sh
set -eu
test "$1" = run
test "$(head -c 5 "$2")" = NSCPU
exec "$RUNTIME_NS" "$@"
SH
chmod +x runtime
export RUNTIME_NS=$ns NS_EXECUTABLE=$tmp/runtime

# Exercise the same generator used by make, including explicit WebGL2
# stages. Keep the alternate SDK output private to this test.
mkdir -p lib/include lib/wasm
NS_EXECUTABLE=/usr/bin/false "$nsc" build --cpu "$root/lib/shaders" -o sdk.nsc >sdk.log
grep -q 'host=standalone' sdk.log
"$nsc" run sdk.nsc
header=lib/include/ns_sdk_shaders.generated.h
for name in ui focus; do
    for backend in msl glsl hlsl; do
        for stage in vs fs; do grep -q "sdk_${name}_${backend}_${stage}" "$header"; done
    done
done
grep -q 'ns_storage_buffer_0' "$header"
grep -q 'ns_texture_map' "$header"
grep -q 'ns_mask_map' "$header"
grep -q 'ns_texture_sample_lod' lib/wasm/gpu_shaders.generated.js
grep -q 'vs_ui_web' lib/wasm/ui_shaders.generated.js
grep -q '#version 300 es' lib/wasm/xr_shaders.generated.js
grep -q 'gl_VertexID' lib/wasm/xr_shaders.generated.js
if [ -n "${NS_WEBGPU_CHROME:-}" ]; then
    node "$root/test/sdk_shaders_web_test.mjs" "$NS_WEBGPU_CHROME" "$tmp/lib/wasm"
fi

# Run the same data, dispatch dimensions and CPU oracle with nsc shaders.
parity=$root/test/compute_parity
if [ "$(uname -s)" = Darwin ] || [ -n "${NS_VULKAN_TESTS:-}" ]; then
    "$nsc" run --cpu --target vector_metal "$parity"
fi
for lang in wgsl glsl hlsl; do
    NS_EXECUTABLE=/usr/bin/false "$nsc" shaders --cpu "--$lang" "$parity" --target vector_web -o "parity-$lang" >shaders.log
    test -s "parity-$lang/cs_fp4_roundtrip.$lang"
    test -s "parity-$lang/cs_packed_decode.$lang"
done
# The ordinary project build must embed the standalone WGSL. Exercise the
# resulting Web package as served, without replacing modules in JavaScript.
mkdir parity
cp -R "$parity/src" "$parity/ns.mod" parity/
(cd parity && NS_EXECUTABLE="$ns" "$nsc" build vector_web)
python3 - <<'PYTHON'
from pathlib import Path

web = Path("parity/bin/vector_web")
wasm = (web / "vector_web.wasm").read_bytes()
assert wasm.startswith(b"\x00asm\x01\x00\x00\x00") and (web / "index.html").is_file()
for module in Path("parity-wgsl").glob("*.wgsl"):
    source = module.read_bytes()
    assert source and source in wasm, f"missing nsc WGSL for {module.name}"
PYTHON
if [ -n "${NS_WEBGPU_CHROME:-}" ]; then
    node "$parity/webgpu.mjs" "$NS_WEBGPU_CHROME" "$tmp/parity/bin/vector_web"
fi

# The WebGL2 target accepts the shared blit pair, and rejects compute.
mkdir webgl
cp "$root/lib/shaders/src/blit.ns" webgl/
NS_EXECUTABLE=/usr/bin/false "$nsc" shaders --cpu --gles webgl/blit.ns -o gles >shaders.log
grep -q 'gl_VertexID' gles/vs_blit.gles
grep -q 'sampler2D ns_texture_map' gles/fs_blit.gles
if "$nsc" shaders --cpu --gles "$root/test/ui_stroke_visual_test.ns" -o invalid >gles.log 2>&1; then
    echo "WebGL2 accepted a compute entry" >&2
    exit 1
fi
grep -q 'gles supports graphics' gles.log

# FXC keeps loop counters in the enclosing scope and rejects one-argument
# vector constructors. Exercise both cases in one SM 5.1 function.
mkdir portable
cat >portable/scale.ns <<'NS'
use shader
fn cs_scale() void {
    let acc = float2 { 0.0, 1.0 }
    for j in 0 to 2 { acc = acc * shader_root_f32(j) }
    let value = acc.x + acc.y
    shader_buffer_store_f32(0, 0, value)
}
NS
NS_EXECUTABLE=/usr/bin/false "$nsc" shaders --cpu --hlsl portable/scale.ns -o dx >shaders.log
grep -Fq '((float2)(ns_root_f32(' dx/cs_scale.hlsl
counter=$(sed -n 's/.*for (int \(v[0-9]*\)=.*/\1/p' dx/cs_scale.hlsl)
test -n "$counter"
if grep -q "^float $counter " dx/cs_scale.hlsl; then
    echo "HLSL reused the loop counter name" >&2
    exit 1
fi

# The path tracer reads its accumulation texture and writes a different one.
for lang in wgsl glsl hlsl; do
    NS_EXECUTABLE=/usr/bin/false "$nsc" shaders --cpu "--$lang" "$root/sample/wasm" -o "$lang" >shaders.log
    grep -q 'ns_write_texture' "$lang/cs_path_trace.$lang"
    grep -q 'ns_read_texture' "$lang/cs_path_trace.$lang"
    grep -q 'ns_texture_map' "$lang/fs_tonemap.$lang"
done
grep -q 'uniform sampler2D ns_read_texture' glsl/cs_path_trace.glsl
grep -q 'texelFetch(ns_read_texture' glsl/cs_path_trace.glsl

count=0
for manifest in "$root"/nscode/*/ns.mod; do
    project=$(dirname "$manifest")
    name=$(basename "$project")
    mkdir "$name"
    cp -R "$project/src" "$manifest" "$name/"
    if ! NS_EXECUTABLE=/usr/bin/false "$nsc" build --cpu "$name" >build.log 2>&1 ||
       ! grep -q 'host=standalone' build.log; then
        cat build.log >&2
        exit 1
    fi
    expected=$(grep -c '^\[\[targets\]\]' "$manifest" || true)
    if [ "$expected" -eq 0 ]; then expected=1; fi
    actual=$(find "$name/bin" -type f -name '*.nsc' | wc -l)
    test "$actual" -eq "$expected"
    count=$((count + actual))
done

for image in ns_cook/bin/ns_cook ns_font/bin/ns_font ns_gen/bin/native/ns_gen \
             ns_gen/bin/wasm/ns_gen ns_lens/bin/ns_lens ns_os/bin/ns_os \
             ns_vision/bin/ns_vision/ns_vision ns_vision/bin/wasm/liamlangli; do
    test "$(head -c 5 "$image.nsc")" = NSCPU
done
for image in ns_gen/bin/wasm/ns_gen ns_vision/bin/wasm/liamlangli; do
    "$ns" --cpu-dis "$image.nsc" >dis
    grep -Eq 'CALL +r[0-9]+ frame \(' dis
    grep -Eq 'CALL +r[0-9]+ (editor_frame|vision_frame) \(' dis
done
grep -q 'gpu.gpu_draw_indexed_indirect' dis

"$nsc" run ns_font -- --help >font.log
"$nsc" run ns_os/bin/ns_os.nsc -- --help >os.log
grep -iq usage font.log
grep -iq usage os.log
"$nsc" run --cpu "$root/nscode/ns_gen/test/studio_test.ns"

# Cook twice. The first run frees a decoded image through an inferred
# reference alias. The built image must then reuse the cached output.
mkdir -p artwork/assets
cp "$root/nscode/ns_vision/assets/ns_vision.png" artwork/assets/icon.png
cat >artwork/ns.mod <<'MOD'
schema = "ns.mod/v2"
name = "artwork"
assets = ["assets"]
[cook.windows]
format = "bc3"
max_size = 32
MOD
export NS_COOK_ROOT=$tmp/ns_cook
"$nsc" run ns_cook -- "$tmp/artwork" windows "$tmp/output"
test -s output/assets/icon.png.nstex
"$nsc" run ns_cook/bin/ns_cook.nsc -- "$tmp/artwork" windows "$tmp/cached"
cmp output/assets/icon.png.nstex cached/assets/icon.png.nstex
echo "PASS: standalone nscode projects ($count targets), resource lookup and desktop frame callbacks."
