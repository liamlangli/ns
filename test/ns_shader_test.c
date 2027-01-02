#include "ns_test.h"
#include "ns_shader.h"
#include "ns_spirv.h"

#if NS_WIN
    #include <io.h>
    #define ns_shader_test_dup _dup
    #define ns_shader_test_dup2 _dup2
    #define ns_shader_test_close _close
    #define ns_shader_test_fileno _fileno
    #define ns_shader_test_null "NUL"
#else
    #include <unistd.h>
    #define ns_shader_test_dup dup
    #define ns_shader_test_dup2 dup2
    #define ns_shader_test_close close
    #define ns_shader_test_fileno fileno
    #define ns_shader_test_null "/dev/null"
#endif

// Transpiles the gui.ns-style vertex/fragment pair (over `use simd` structs) to
// every target and checks the stage-specific markers, then drives the runtime
// `use shader` intrinsics end to end. Run from the repo root so the debug
// NS_REF_PATH ("lib") resolves lib/simd.ns and lib/shader.ns.

static const char *ns_shader_test_src =
    "use std\n"
    "use simd\n"
    "use shader\n"
    "enum shade: u8 { dark = 2, light, }\n"
    "struct VertexData {\n"
    "    position: float3,\n"
    "    uv: float2\n"
    "}\n"
    "struct FragmentInput {\n"
    "    position: float4,\n"
    "    uv: float2,\n"
    "    color: float4\n"
    "}\n"
    "struct FragmentOutput {\n"
    "    color0: float4,\n"
    "    color1: float4\n"
    "}\n"
    "struct FragmentDepthOutput {\n"
    "    color0: float4,\n"
    "    color1: float4,\n"
    "    depth: f32\n"
    "}\n"
    "fn brighten(c: float4, gain: f32) float4 {\n"
    "    return float4 { x: c.x * gain, y: c.y * gain, z: c.z * gain, w: c.w }\n"
    "}\n"
    "fn half_gain(a: f32) f32 {\n"
    "    return a + 0.25h + 0.25hb\n"
    "}\n"
    "fn enum_gain() f32 {\n"
    "    return shade.light as f32\n"
    "}\n"
    "fn grouped_math(a: f32, b: f32, c: f32) f32 {\n"
    "    return (a + b) * c\n"
    "}\n"
    "fn vs_main(data: VertexData) FragmentInput {\n"
    "    let pos = data.position\n"
    "    return FragmentInput {\n"
    "        position: float4 { x: pos.x, y: pos.y, z: pos.z, w: 1.0 },\n"
    "        uv: data.uv,\n"
    "        color: float4 { x: 1.0, y: 1.0, z: 1.0, w: 1.0 },\n"
    "    }\n"
    "}\n"
    "fn fs_main(data: FragmentInput) float4 {\n"
    "    return brighten(data.color, grouped_math(half_gain(0.5 as f32), enum_gain(), 0.5))\n"
    "}\n"
    "fn fs_shadow(data: FragmentInput) float4 {\n"
    "    let uv = data.uv\n"
    "    let position = data.position\n"
    "    let visibility = shader_sample_shadow(float3 { uv.x, uv.y, position.z })\n"
    "    return brighten(data.color, visibility)\n"
    "}\n"
    "fn fs_shadow_array(data: FragmentInput) float4 {\n"
    "    let uv = data.uv\n"
    "    let position = data.position\n"
    "    let visibility = shader_sample_shadow_array(float3 { uv.x, uv.y, position.z }, 1)\n"
    "    return brighten(data.color, visibility)\n"
    "}\n"
    "fn fs_texture_array(data: FragmentInput) float4 {\n"
    "    return shader_sample_texture_array(data.uv, 2)\n"
    "}\n"
    "fn fs_shadow_mixed(data: FragmentInput) float4 {\n"
    "    let a = shader_sample_shadow(float3 { data.uv.x, data.uv.y, data.position.z })\n"
    "    let b = shader_sample_shadow_array(float3 { data.uv.x, data.uv.y, data.position.z }, 0)\n"
    "    return float4 { a, b, 0.0, 1.0 }\n"
    "}\n"
    "fn vs_scene(data: VertexData) FragmentInput {\n"
    "    let normal = shader_transform_normal(data.position)\n"
    "    let shadow_position = shader_shadow_clip_position(data.position)\n"
    "    return FragmentInput {\n"
    "        position: shader_transform_position(data.position),\n"
    "        uv: data.uv,\n"
    "        color: float4 { x: normal.x, y: normal.y, z: shadow_position.z, w: shader_scene_selected() },\n"
    "    }\n"
    "}\n"
    "fn fs_grad_texture(data: FragmentInput) float4 {\n"
    "    let size = shader_texture_size()\n"
    "    let dx = float2 { 1.0 / size.x, 0.0 }\n"
    "    let dy = float2 { 0.0, 1.0 / size.y }\n"
    "    return shader_sample_texture_grad(data.uv, dx, dy)\n"
    "}\n"
    "fn fs_grad_mask(data: FragmentInput) float4 {\n"
    "    return shader_sample_mask_grad(data.uv, data.uv, data.uv)\n"
    "}\n"
    "fn fs_texture(data: FragmentInput) float4 {\n"
    "    let texture_color = shader_sample_texture(data.uv)\n"
    "    let exact_color = shader_sample_texture_nearest(data.uv)\n"
    "    let gain = shader_scene_selected() + shader_scene_textured() + shader_scene_receives_shadow()\n"
    "    let mixed = float4 { x: texture_color.x, y: exact_color.y, z: texture_color.z, w: texture_color.w }\n"
    "    return brighten(mixed, gain)\n"
    "}\n"
    "fn fs_mrt(data: FragmentInput) FragmentOutput {\n"
    "    let mask = shader_sample_mask(data.uv)\n"
    "    return FragmentOutput { color0: data.color, color1: mask }\n"
    "}\n"
    "fn fs_depth(data: FragmentInput) FragmentDepthOutput {\n"
    "    return FragmentDepthOutput { color0: data.color, color1: data.color, depth: 0.25 }\n"
    "}\n"
    "fn fs_angle(data: FragmentInput) float4 {\n"
    "    return float4 { atan2(data.uv.y, data.uv.x), 0.0, 0.0, 1.0 }\n"
    "}\n"
    "fn fs_grad(data: FragmentInput) float4 {\n"
    "    let signed_d = data.uv.x - 0.5\n"
    "    let pixel = ddx(signed_d) * ddx(signed_d) + ddy(signed_d) * ddy(signed_d)\n"
    "    return float4 { pixel, pixel, pixel, 1.0 }\n"
    "}\n"
    "fn fs_discard(data: FragmentInput) float4 {\n"
    "    if data.uv.x < 0.0 { shader_discard() }\n"
    "    return data.color\n"
    "}\n"
    "fn fs_shadow_alpha(data: FragmentInput) void {\n"
    "    if shader_sample_texture_nearest(data.uv).w < 0.5 { shader_discard() }\n"
    "}\n"
    "lit ROW_STRIDE = 3 * 4\n"
    "lit GRAVITY: f32 = -10.0\n"
    "lit ENABLED = true\n"
    "fn shader_sqrt(radial_squared: f32) f32 {\n"
    "    return sqrt(1.0 - radial_squared) as f32\n"
    "}\n"
    "fn choose(n: i32) i32 {\n"
    "    match n { 3 { 8 } 2 { 5 } -1 { 2 } 4 { 6 } 1 { 3 } 0 { 1 } 6 { 9 } 7 { 0 } else { -1 } }\n"
    "}\n"
    "fn cs_dispatch() void {\n"
    "    let i = shader_global_id_x()\n"
    "    shader_buffer_store_i32(0, i, choose(i))\n"
    "}\n"
    "fn cs_main() void {\n"
    "    let n = 40 + 2\n"
    "    let front = shader_sqrt(0.25)\n"
    "    if n == 42 {\n"
    "        n += 1\n"
    "    }\n"
    "    loop n < 44 {\n"
    "        n += 1\n"
    "    }\n"
    "}\n"
    "fn shade_probe(x: i32, y: i32) float4 {\n"
    "    return shader_read_texture(x, y)\n"
    "}\n"
    "fn cs_helper() void {\n"
    "    let scratch = [float4](ROW_STRIDE / 3)\n"
    "    scratch[1] = shade_probe(shader_global_id_x(), shader_global_id_y())\n"
    "    shader_write_texture(shader_global_id_x(), shader_global_id_y(), scratch[1])\n"
    "}\n"
    "fn cs_lit() void {\n"
    "    let row = shader_global_id_y() % ROW_STRIDE\n"
    "    let fall = GRAVITY * 0.5\n"
    "    if ENABLED {\n"
    "        shader_write_texture(shader_global_id_x(), row, float4 { x: fall, y: 0.0, z: 0.0, w: 1.0 })\n"
    "    }\n"
    "}\n"
    "fn cs_texture() void {\n"
    "    let x = shader_global_id_x()\n"
    "    let y = shader_global_id_y()\n"
    "    let z = shader_global_id_z()\n"
    "    shader_write_texture(x, y, float4 { x: 0.25, y: 0.5, z: 0.75, w: (z + 1) as f32 })\n"
    "    shader_write_texture_secondary(x, y, float4 { x: 1.0, y: 0.75, z: 0.5, w: 0.25 })\n"
    "}\n"
    "fn cs_buffer() void {\n"
    "    let index = shader_global_id_x()\n"
    "    shader_buffer_store_i32(0, index, shader_buffer_i32(0, index) + 7)\n"
    "    shader_buffer_store_i32(1, index, shader_buffer_i32(1, index) + 11)\n"
    "    shader_buffer_store_i32(7, index, shader_buffer_i32(7, index) + 13)\n"
    "}\n"
    "fn cs_buffer2() void {\n"
    "    shader_buffer_store_i32(2, shader_global_id_x(), 1)\n"
    "}\n"
    "fn buffer_tint(index: i32) f32 {\n"
    "    return shader_buffer_i32(2, index) as f32\n"
    "}\n"
    "fn vertex_index() i32 {\n"
    "    let patch = shader_vertex_id() >> 1\n"
    "    return patch\n"
    "}\n"
    "fn vs_buffer(data: VertexData) FragmentInput {\n"
    "    let tint = buffer_tint(vertex_index())\n"
    "    return FragmentInput {\n"
    "        position: float4 { x: data.position.x, y: data.position.y, z: data.position.z, w: 1.0 },\n"
    "        uv: data.uv,\n"
    "        color: float4 { x: tint, y: tint, z: tint, w: 1.0 },\n"
    "    }\n"
    "}\n"
    "fn fs_ro_buf0(data: FragmentInput) float4 {\n"
    "    let v = shader_buffer_f32(0, 0)\n"
    "    return float4 { x: v, y: v, z: v, w: 1.0 }\n"
    "}\n"
    "fn cs_simd() void {\n"
    "    let a = float3 { 1.0, 2.0, 3.0 }\n"
    "    let b = float3 { 4.0, 5.0, 6.0 }\n"
    "    let sum = a + b\n"
    "    let scaled = sum * 0.5\n"
    "    let n = normalize(scaled)\n"
    "    let d = dot(n, b)\n"
    "    let c = cross(a, b)\n"
    "    let mixed = mix(a, b, 0.25)\n"
    "    let rgb = float4 { 0.1, 0.2, 0.3, 1.0 }.xyz\n"
    "    shader_write_texture(0, 0, float4 { d, c.x, n.y, mixed.z + rgb.x + scaled.z })\n"
    "}\n"
    "fn bad_print(data: FragmentInput) float4 {\n"
    "    print(\"no\")\n"
    "    return data.color\n"
    "}\n"
    "fn plain(a: f32) f32 {\n"
    "    return a\n"
    "}\n";

static ns_bool ns_shader_test_has(ns_str hay, const char *needle) { return ns_str_index_of(hay, ns_str_cstr(needle)) != -1; }

static i32 ns_shader_test_silence_stderr(void) {
    fflush(stderr);
    i32 saved = ns_shader_test_dup(ns_shader_test_fileno(stderr));
    FILE *null = fopen(ns_shader_test_null, "w");
    if (saved >= 0 && null) ns_shader_test_dup2(ns_shader_test_fileno(null), ns_shader_test_fileno(stderr));
    if (null) fclose(null);
    return saved;
}

static void ns_shader_test_restore_stderr(i32 saved) {
    fflush(stderr);
    if (saved >= 0) {
        ns_shader_test_dup2(saved, ns_shader_test_fileno(stderr));
        ns_shader_test_close(saved);
    }
}

#define ns_shader_expect_transpile_error(call, msg)                                                                                                 \
    do {                                                                                                                                             \
        i32 stderr_saved = ns_shader_test_silence_stderr();                                                                                          \
        ns_return_str ret = (call);                                                                                                                  \
        ns_shader_test_restore_stderr(stderr_saved);                                                                                                 \
        ns_expect(ns_return_is_error(ret), msg);                                                                                                     \
    } while (0)

static i32 ns_shader_test_fn(ns_vm *vm, const char *name) {
    for (i32 i = 0, l = (i32)ns_array_length(vm->symbols); i < l; ++i) {
        if (vm->symbols[i].type == NS_SYMBOL_FN && ns_str_equals(vm->symbols[i].name, ns_str_cstr(name))) return i;
    }
    return -1;
}

static ns_bool ns_shader_eval_bool(const char *src) {
    ns_vm vm = {0};
    ns_return_value r = ns_eval(&vm, ns_str_cstr((i8 *)src), ns_str_cstr("<ns_shader_test>"));
    if (ns_return_is_error(r)) {
        ns_warn("ns_shader_test", "eval error: %.*s\n", r.e.msg.len, r.e.msg.data);
        return false;
    }
    return ns_eval_bool(&vm, r.r);
}

int main() {
    // error paths return ns_return_error, which asserts in debug builds unless
    // the repl-recover escape hatch is set
    setenv("NS_REPL_RECOVER", "1", 1);

    ns_expect(ns_shader_eval_bool(
                  "use simd\n"
                  "fn main() bool {\n"
                  "    let v = float2 { x: 1.0, y: 2.0 }\n"
                  "    let q: quatf = float4 { x: 0.0, y: 0.0, z: 0.0, w: 1.0 }\n"
                  "    let m = mat4 { col0: q, col1: q, col2: q, col3: q }\n"
                  "    return v.x == 1.0 && q.w == 1.0\n"
                  "}\n"),
              "simd exposes snake-case float vectors, quatf, and mat4.");

    ns_expect(ns_shader_eval_bool(
                  "use simd\n"
                  "fn main() bool {\n"
                  "    let a = float3 { 1.0, 2.0, 3.0 }\n"
                  "    let b = float3 { 4.0, 5.0, 6.0 }\n"
                  "    let s = a + b\n"
                  "    let p = a * 2.0\n"
                  "    let q = 3.0 * a\n"
                  "    let n = -a\n"
                  "    let xy = a.xy\n"
                  "    let d = dot(a, b)\n"
                  "    let i = float3 { 1.0, 0.0, 0.0 }\n"
                  "    let j = float3 { 0.0, 1.0, 0.0 }\n"
                  "    let c = cross(i, j)\n"
                  "    return s.x == 5.0 && s.y == 7.0 && s.z == 9.0 && p.x == 2.0 && q.z == 9.0 &&\n"
                  "           n.x == -1.0 && n.y == -2.0 && n.z == -3.0 && xy.x == 1.0 && xy.y == 2.0 &&\n"
                  "           d == 32.0 && c.x == 0.0 && c.y == 0.0 && c.z == 1.0 &&\n"
                  "           min(3.0, 1.0) == 1.0 && max(3.0, 1.0) == 3.0 && abs(-2.0) == 2.0 &&\n"
                  "           clamp(1.5, 0.0, 1.0) == 1.0\n"
                  "}\n"),
              "simd operators, swizzles, and math fns evaluate on the host.");

    ns_vm vm = {0};
    ns_ast_ctx ctx = {0};
    ns_return_bool parsed = ns_ast_parse(&ctx, ns_str_cstr((i8 *)ns_shader_test_src), ns_str_cstr("<ns_shader_test>"));
    ns_expect(!ns_return_is_error(parsed) && parsed.r, "shader test source parses.");
    ns_return_bool vm_ok = ns_vm_parse(&vm, &ctx);
    ns_expect(!ns_return_is_error(vm_ok) && vm_ok.r, "shader test source type-checks.");

    i32 vs = ns_shader_test_fn(&vm, "vs_main");
    i32 fs = ns_shader_test_fn(&vm, "fs_main");
    i32 fs_shadow = ns_shader_test_fn(&vm, "fs_shadow");
    i32 vs_scene = ns_shader_test_fn(&vm, "vs_scene");
    i32 fs_texture = ns_shader_test_fn(&vm, "fs_texture");
    i32 fs_mrt = ns_shader_test_fn(&vm, "fs_mrt");
    i32 fs_depth = ns_shader_test_fn(&vm, "fs_depth");
    i32 fs_grad = ns_shader_test_fn(&vm, "fs_grad");
    i32 fs_discard = ns_shader_test_fn(&vm, "fs_discard");
    i32 cs = ns_shader_test_fn(&vm, "cs_main");
    i32 cs_texture = ns_shader_test_fn(&vm, "cs_texture");
    i32 cs_buffer = ns_shader_test_fn(&vm, "cs_buffer");
    i32 vs_buffer = ns_shader_test_fn(&vm, "vs_buffer");
    i32 cs_buffer2 = ns_shader_test_fn(&vm, "cs_buffer2");
    i32 cs_simd = ns_shader_test_fn(&vm, "cs_simd");
    ns_expect(vs >= 0 && fs >= 0 && fs_shadow >= 0 && vs_scene >= 0 && fs_texture >= 0 && fs_mrt >= 0 && fs_depth >= 0 && fs_grad >= 0 && fs_discard >= 0 && cs >= 0 &&
                  cs_texture >= 0 && cs_buffer >= 0 && vs_buffer >= 0 && cs_buffer2 >= 0 && cs_simd >= 0,
              "shader entry symbols exist.");

    // --- target/stage helpers ---
    ns_expect(ns_shader_target_from_str(ns_str_cstr("msl")) == NS_SHADER_MSL, "target msl resolves.");
    ns_expect(ns_shader_target_from_str(ns_str_cstr("glsl")) == NS_SHADER_GLSL_VULKAN, "target glsl resolves.");
    ns_expect(ns_shader_target_from_str(ns_str_cstr("hlsl")) == NS_SHADER_HLSL, "target hlsl resolves.");
    ns_expect(ns_shader_target_from_str(ns_str_cstr("wgsl")) == NS_SHADER_WGSL, "target wgsl resolves.");
    ns_expect(ns_shader_stage_infer(&vm, &ctx, vs) == NS_SHADER_STAGE_VERTEX, "vs_main infers vertex stage.");
    ns_expect(ns_shader_stage_infer(&vm, &ctx, fs) == NS_SHADER_STAGE_FRAGMENT, "fs_main infers fragment stage.");
    ns_expect(ns_shader_stage_infer(&vm, &ctx, cs) == NS_SHADER_STAGE_COMPUTE, "cs_main infers compute stage.");
    ns_str glsl_entry = ns_shader_entry_name(NS_SHADER_GLSL_VULKAN, ns_str_cstr("vs_main"));
    ns_expect(ns_str_equals(glsl_entry, ns_str_cstr("main")), "glsl entry name is main.");
    ns_str msl_entry = ns_shader_entry_name(NS_SHADER_MSL, ns_str_cstr("vs_main"));
    ns_expect(ns_str_equals(msl_entry, ns_str_cstr("vs_main")), "msl entry name is the fn name.");

    {
        ns_shader_target es = ns_shader_target_from_str(ns_str_cstr("gles"));
        ns_expect(es == NS_SHADER_GLSL_ES && ns_str_equals(ns_shader_entry_name(es, ns_str_cstr("vs_main")), glsl_entry),
                  "WebGL2 resolves to a main wrapper.");
        ns_return_str v = ns_shader_transpile(&vm, &ctx, vs, es, NS_SHADER_STAGE_VERTEX);
        ns_return_str f = ns_shader_transpile(&vm, &ctx, ns_shader_test_fn(&vm, "fs_grad_texture"), es, NS_SHADER_STAGE_FRAGMENT);
        ns_expect(!ns_return_is_error(v) && ns_str_starts_with(v.r, ns_str_cstr("#version 300 es\nprecision highp float;")) &&
                  ns_shader_test_has(v.r, "out vec2 ns_varying_uv;"), "WebGL2 vertex uses named varyings.");
        ns_expect(!ns_return_is_error(f) && ns_shader_test_has(f.r, "in vec2 ns_varying_uv;") &&
                  ns_shader_test_has(f.r, "textureGrad(ns_texture_map") && !ns_shader_test_has(f.r, "layout(set") &&
                  !ns_shader_test_has(f.r, "textureQueryLevels"), "WebGL2 fragment uses ES-compatible texture operations.");
        if (!ns_return_is_error(v)) ns_array_free(v.r.data);
        if (!ns_return_is_error(f)) ns_array_free(f.r.data);
        ns_return_str bad = ns_shader_transpile(&vm, &ctx, cs, es, NS_SHADER_STAGE_COMPUTE);
        ns_expect(ns_return_is_error(bad), "WebGL2 rejects compute entries.");
        bad = ns_shader_transpile(&vm, &ctx, vs_buffer, es, NS_SHADER_STAGE_VERTEX);
        ns_expect(ns_return_is_error(bad), "WebGL2 rejects storage buffers.");
    }
    {
        ns_shader_target targets[] = {NS_SHADER_MSL, NS_SHADER_GLSL_VULKAN, NS_SHADER_HLSL, NS_SHADER_WGSL};
        const char *gradient[] = {"gradient2d(", "textureGrad(", ".SampleGrad(", "textureSampleGrad("};
        for (i32 i = 0; i < 4; ++i) {
            ns_return_str t = ns_shader_transpile(&vm, &ctx, ns_shader_test_fn(&vm, "fs_grad_texture"), targets[i], NS_SHADER_STAGE_FRAGMENT);
            ns_return_str m = ns_shader_transpile(&vm, &ctx, ns_shader_test_fn(&vm, "fs_grad_mask"), targets[i], NS_SHADER_STAGE_FRAGMENT);
            ns_expect(!ns_return_is_error(t) && ns_shader_test_has(t.r, gradient[i]) && ns_shader_test_has(t.r, "ns_texture_size("),
                      "sampled texture size and gradients lower to each target.");
            ns_expect(!ns_return_is_error(m) && ns_shader_test_has(m.r, gradient[i]) && ns_shader_test_has(m.r, "ns_mask_sample_grad("),
                      "gradient sampling also works with a standalone mask.");
            if (!ns_return_is_error(t)) ns_array_free(t.r.data);
            if (!ns_return_is_error(m)) ns_array_free(m.r.data);
        }
    }

    // --- WGSL: WebGPU stage IO and entry annotations ---
    {
        ns_shader_entry_desc entries[2] = {{.fn_index = vs, .stage = NS_SHADER_STAGE_AUTO}, {.fn_index = fs, .stage = NS_SHADER_STAGE_AUTO}};
        ns_return_str r = ns_shader_transpile_program(&vm, &ctx, entries, 2, NS_SHADER_WGSL);
        ns_expect(!ns_return_is_error(r), "wgsl program transpiles.");
        if (!ns_return_is_error(r)) {
            ns_expect(ns_shader_test_has(r.r, "@vertex fn vs_main") && ns_shader_test_has(r.r, "@fragment fn fs_main"),
                      "wgsl stage entry annotations are present.");
            ns_expect(ns_shader_test_has(r.r, "@location(0) position: vec3<f32>") &&
                          ns_shader_test_has(r.r, "@builtin(position) position: vec4<f32>"),
                      "wgsl vertex inputs and clip position use WebGPU attributes.");
            ns_expect(ns_shader_test_has(r.r, "-> @location(0) vec4<f32>"), "wgsl fragment result has a color location.");
            ns_expect(ns_shader_test_has(r.r, "return (a + b) * c;"),
                      "shader binary expressions preserve AST grouping.");
            ns_array_free(r.r.data);
        }
    }

    // --- random-access storage buffer reads and writes ---
    {
        ns_return_str r = ns_shader_transpile(&vm, &ctx, cs_buffer, NS_SHADER_MSL, NS_SHADER_STAGE_AUTO);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "device int* ns_storage_buffer_0 [[buffer(3)]]") &&
                      ns_shader_test_has(r.r, "ns_storage_buffer_0[index] =") &&
                      ns_shader_test_has(r.r, "device int* ns_storage_buffer_1 [[buffer(4)]]") &&
                      ns_shader_test_has(r.r, "ns_storage_buffer_1[index] =") &&
                      ns_shader_test_has(r.r, "device int* ns_storage_buffer_7 [[buffer(10)]]"),
                  "msl storage-buffer intrinsics transpile.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        r = ns_shader_transpile(&vm, &ctx, cs_buffer, NS_SHADER_HLSL, NS_SHADER_STAGE_AUTO);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "[numthreads(64, 1, 1)]"),
                  "hlsl X-only buffer kernels run once per index.");
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "RWByteAddressBuffer ns_storage_buffer_0 : register(u3)") &&
                      ns_shader_test_has(r.r, "ns_storage_buffer_0.Store(") &&
                      ns_shader_test_has(r.r, "RWByteAddressBuffer ns_storage_buffer_1 : register(u4)") &&
                      ns_shader_test_has(r.r, "ns_storage_buffer_1.Store(") &&
                      ns_shader_test_has(r.r, "RWByteAddressBuffer ns_storage_buffer_7 : register(u10)"),
                  "hlsl storage-buffer intrinsics transpile.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        r = ns_shader_transpile(&vm, &ctx, cs_buffer, NS_SHADER_GLSL_VULKAN, NS_SHADER_STAGE_AUTO);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "buffer ns_storage_block_0") &&
                      ns_shader_test_has(r.r, "ns_storage_buffer_0[index] =") &&
                      ns_shader_test_has(r.r, "buffer ns_storage_block_1") &&
                      ns_shader_test_has(r.r, "ns_storage_buffer_1[index] =") &&
                      ns_shader_test_has(r.r, "binding = 15") && ns_shader_test_has(r.r, "buffer ns_storage_block_7"),
                  "glsl storage-buffer intrinsics transpile.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        r = ns_shader_transpile(&vm, &ctx, cs_buffer, NS_SHADER_WGSL, NS_SHADER_STAGE_AUTO);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "var<storage, read_write> ns_storage_buffer_0") &&
                      ns_shader_test_has(r.r, "ns_storage_buffer_0[index] =") &&
                      ns_shader_test_has(r.r, "var<storage, read_write> ns_storage_buffer_1") &&
                      ns_shader_test_has(r.r, "ns_storage_buffer_1[index] =") &&
                      ns_shader_test_has(r.r, "@group(0) @binding(14) var<storage, read_write> ns_storage_buffer_7"),
                  "wgsl storage-buffer intrinsics transpile.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);
    }

    // --- a buffer nothing stores to is declared read-only ---
    // MSL warns about a writable resource in a non-void vertex fn, and WGSL
    // rejects a read_write storage buffer in a vertex stage outright.
    {
        ns_return_str r = ns_shader_transpile(&vm, &ctx, vs_buffer, NS_SHADER_MSL, NS_SHADER_STAGE_AUTO);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "device const int* ns_storage_buffer_2 [[buffer(5)]]") &&
                      ns_shader_test_has(r.r, "buffer_tint(int index, device const int* ns_storage_buffer_2)"),
                  "msl read-only storage buffers are const in the entry and in the helpers it threads them through.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        r = ns_shader_transpile(&vm, &ctx, vs_buffer, NS_SHADER_WGSL, NS_SHADER_STAGE_AUTO);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "@group(0) @binding(9) var<storage, read> ns_storage_buffer_2"),
                  "wgsl read-only storage buffers use the read access mode.");
        if (!ns_return_is_error(r)) {
            ns_expect(ns_shader_test_has(r.r, "fn vertex_index(ns_vertex_id: u32)") &&
                          ns_shader_test_has(r.r, "vertex_index(ns_vertex_id)") &&
                          ns_shader_test_has(r.r, "let ns_patch: i32 = i32(ns_vertex_id) >> u32(1)"),
                      "wgsl threads vertex indices, casts shift counts, and escapes reserved identifiers.");
        }
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        r = ns_shader_transpile(&vm, &ctx, vs_buffer, NS_SHADER_GLSL_VULKAN, NS_SHADER_STAGE_AUTO);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "binding = 10, std430) readonly buffer ns_storage_block_2"),
                  "glsl read-only storage buffers are readonly and clear of the root block.");
        if (!ns_return_is_error(r)) {
            ns_expect(ns_shader_test_has(r.r, "uint ns_vertex_id;") &&
                          ns_shader_test_has(r.r, "ns_vertex_id = uint(gl_VertexIndex);") &&
                          ns_shader_test_has(r.r, "ns_patch"),
                      "glsl publishes the vertex id and escapes reserved identifiers.");
        }
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        // A program that also writes the buffer keeps it writable everywhere.
        ns_shader_entry_desc mixed[2] = {{.fn_index = vs_buffer, .stage = NS_SHADER_STAGE_AUTO}, {.fn_index = cs_buffer2, .stage = NS_SHADER_STAGE_AUTO}};
        r = ns_shader_transpile_program(&vm, &ctx, mixed, 2, NS_SHADER_MSL);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "device int* ns_storage_buffer_2 [[buffer(5)]]") &&
                      !ns_shader_test_has(r.r, "device const int* ns_storage_buffer_2"),
                  "a buffer any entry in the program stores to stays writable.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        // Read-only HLSL storage buffer 0 binds as ByteAddressBuffer at t19, not UAV u3.
        i32 fs_ro_buf0 = ns_shader_test_fn(&vm, "fs_ro_buf0");
        r = ns_shader_transpile(&vm, &ctx, fs_ro_buf0, NS_SHADER_HLSL, NS_SHADER_STAGE_AUTO);
        ns_expect(!ns_return_is_error(r) &&
                      ns_shader_test_has(r.r, "ByteAddressBuffer ns_storage_buffer_0 : register(t19);") &&
                      !ns_shader_test_has(r.r, "register(u3)"),
                  "hlsl read-only storage buffer 0 uses ByteAddressBuffer at register(t19).");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);
    }

    // --- SIMD operators and math fns lower to native vector ops ---
    {
        ns_return_str r = ns_shader_transpile(&vm, &ctx, cs_simd, NS_SHADER_MSL, NS_SHADER_STAGE_AUTO);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "(a + b)") && ns_shader_test_has(r.r, "* 0.5") &&
                      ns_shader_test_has(r.r, "normalize(") && ns_shader_test_has(r.r, "dot(") &&
                      ns_shader_test_has(r.r, "cross(") && ns_shader_test_has(r.r, "mix(") &&
                      ns_shader_test_has(r.r, ".xyz") && !ns_shader_test_has(r.r, "a.x + b.x"),
                  "msl simd operators and math fns emit native vector ops.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        r = ns_shader_transpile(&vm, &ctx, cs_simd, NS_SHADER_WGSL, NS_SHADER_STAGE_AUTO);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "a + b") && ns_shader_test_has(r.r, "normalize(") &&
                      ns_shader_test_has(r.r, "dot(") && ns_shader_test_has(r.r, "mix("),
                  "wgsl simd operators and math fns emit native vector ops.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        r = ns_shader_transpile(&vm, &ctx, cs_simd, NS_SHADER_HLSL, NS_SHADER_STAGE_AUTO);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "lerp(") && ns_shader_test_has(r.r, "(a + b)"),
                  "hlsl mix lowers to lerp and keeps vector arithmetic.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);
    }

    // atan2 uses two-argument atan only in GLSL; WGSL keeps atan2.
    {
        i32 angle = ns_shader_test_fn(&vm, "fs_angle");
        ns_shader_target targets[] = {NS_SHADER_MSL, NS_SHADER_GLSL_VULKAN, NS_SHADER_HLSL, NS_SHADER_WGSL};
        const char *names[] = {"atan2(", "atan(", "atan2(", "atan2("};
        for (int i = 0; i < 4; ++i) {
            ns_return_str r = ns_shader_transpile(&vm, &ctx, angle, targets[i], NS_SHADER_STAGE_AUTO);
            ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, names[i]), "atan2 lowers to the target's two-argument angular intrinsic.");
            if (!ns_return_is_error(r)) ns_array_free(r.r.data);
        }
    }

    // --- fragment derivatives lower to each target's intrinsic ---
    {
        ns_return_str r = ns_shader_transpile(&vm, &ctx, fs_grad, NS_SHADER_MSL, NS_SHADER_STAGE_AUTO);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "dfdx(") && ns_shader_test_has(r.r, "dfdy("),
                  "msl ddx/ddy lower to dfdx/dfdy.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        r = ns_shader_transpile(&vm, &ctx, fs_grad, NS_SHADER_GLSL_VULKAN, NS_SHADER_STAGE_AUTO);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "dFdx(") && ns_shader_test_has(r.r, "dFdy("),
                  "glsl ddx/ddy lower to dFdx/dFdy.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        r = ns_shader_transpile(&vm, &ctx, fs_grad, NS_SHADER_HLSL, NS_SHADER_STAGE_AUTO);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "ddx(") && ns_shader_test_has(r.r, "ddy("),
                  "hlsl ddx/ddy keep their names.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        r = ns_shader_transpile(&vm, &ctx, fs_grad, NS_SHADER_WGSL, NS_SHADER_STAGE_AUTO);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "dpdx(") && ns_shader_test_has(r.r, "dpdy("),
                  "wgsl ddx/ddy lower to dpdx/dpdy.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);
    }

    // --- fragment discard lowers to a statement, not a transparent return ---
    {
        ns_return_str r = ns_shader_transpile(&vm, &ctx, fs_discard, NS_SHADER_MSL, NS_SHADER_STAGE_AUTO);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "discard_fragment();"), "msl fragment discard lowers correctly.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        r = ns_shader_transpile(&vm, &ctx, fs_discard, NS_SHADER_GLSL_VULKAN, NS_SHADER_STAGE_AUTO);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "discard;"), "glsl fragment discard lowers correctly.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        r = ns_shader_transpile(&vm, &ctx, fs_discard, NS_SHADER_HLSL, NS_SHADER_STAGE_AUTO);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "discard;"), "hlsl fragment discard lowers correctly.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        r = ns_shader_transpile(&vm, &ctx, fs_discard, NS_SHADER_WGSL, NS_SHADER_STAGE_AUTO);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "discard;"), "wgsl fragment discard lowers correctly.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);
    }

    // --- MSL: both stages in one source ---
    {
        ns_shader_entry_desc entries[2] = {{.fn_index = vs, .stage = NS_SHADER_STAGE_AUTO}, {.fn_index = fs, .stage = NS_SHADER_STAGE_AUTO}};
        ns_return_str r = ns_shader_transpile_program(&vm, &ctx, entries, 2, NS_SHADER_MSL);
        ns_expect(!ns_return_is_error(r), "msl program transpiles.");
        if (!ns_return_is_error(r)) {
            ns_expect(ns_shader_test_has(r.r, "#include <metal_stdlib>"), "msl header present.");
            ns_expect(ns_shader_test_has(r.r, "vertex FragmentInput vs_main(VertexData data [[stage_in]])"), "msl vertex entry signature.");
            ns_expect(ns_shader_test_has(r.r, "fragment float4 fs_main(FragmentInput data [[stage_in]])"), "msl fragment entry signature.");
            ns_expect(ns_shader_test_has(r.r, "[[attribute(0)]]"), "msl vertex input attributes.");
            ns_expect(ns_shader_test_has(r.r, "float4 position [[position]]"), "msl stage-io position attribute.");
            ns_expect(ns_shader_test_has(r.r, "float4(pos.x, pos.y, pos.z, 1.0)"), "msl float4 literal becomes a constructor.");
            ns_expect(ns_shader_test_has(r.r, "float4 brighten(float4 c, float gain)"), "msl helper fn emitted.");
            ns_expect(ns_shader_test_has(r.r, "half(0.25)"), "msl half and brain-float suffixes lower to half.");
            ns_expect(ns_shader_test_has(r.r, "float(3)"), "msl enum members lower to their integer constants.");
            ns_expect(ns_shader_test_has(r.r, "float3 pos = data.position"), "msl let binding types are inferred.");
            ns_array_free(r.r.data);
        }
    }

    // --- GPU-resident scene intrinsics: matrices, flags, and material texture ---
    {
        ns_return_str r = ns_shader_transpile(&vm, &ctx, vs_scene, NS_SHADER_MSL, NS_SHADER_STAGE_VERTEX);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "struct ns_scene_uniforms") &&
                      ns_shader_test_has(r.r, "[[buffer(1)]]") && ns_shader_test_has(r.r, "ns_uniforms.view_projection") &&
                      ns_shader_test_has(r.r, "ns_uniforms.light_view_projection") && ns_shader_test_has(r.r, "ns_uniforms.model"),
                  "msl scene vertex intrinsics use the shared transform uniform buffer.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        r = ns_shader_transpile(&vm, &ctx, vs_scene, NS_SHADER_GLSL_VULKAN, NS_SHADER_STAGE_VERTEX);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "uniform ns_scene_uniform_block") &&
                      ns_shader_test_has(r.r, "ns_uniforms.view_projection") && ns_shader_test_has(r.r, "ns_uniforms.model"),
                  "glsl scene vertex intrinsics use the shared transform uniform block.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        r = ns_shader_transpile(&vm, &ctx, vs_scene, NS_SHADER_HLSL, NS_SHADER_STAGE_VERTEX);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "cbuffer ns_uniforms") &&
                      ns_shader_test_has(r.r, "mul(ns_view_projection") && ns_shader_test_has(r.r, "mul(ns_model"),
                  "hlsl scene vertex intrinsics use the shared transform constant buffer.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        r = ns_shader_transpile(&vm, &ctx, fs_texture, NS_SHADER_MSL, NS_SHADER_STAGE_FRAGMENT);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "texture2d<float> ns_texture_map [[texture(1)]]") &&
                      ns_shader_test_has(r.r, "ns_texture_sample(ns_texture_map") &&
                      ns_shader_test_has(r.r, "ns_texture_sample_nearest(ns_texture_map") &&
                      ns_shader_test_has(r.r, "map.read(pixel)") && ns_shader_test_has(r.r, "ns_uniforms.params"),
                  "msl material texture and scene flags lower to GPU resources.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);
    }

    // --- the point fetch scales by the texture size, never by size - 1 ---
    //
    // A normalized coordinate spans the texture, so the texel it names is
    // floor(coord * size) and the last texel is reached by clamping the result.
    // Scaling by size - 1 also stays in range, which is why it survived, but it
    // spreads one texel of slack over the whole axis: the accumulated half texel
    // tips the floor over at the midpoint, so every fetch past the middle comes
    // back one texel early and a one-to-one copy grows a seam down the centre of
    // the image. Each backend is checked for the scale it multiplies by, because
    // the mistake reads as correct in all four. Clamping the *result* to size - 1
    // is correct and expected, so each pattern below is the multiply itself
    // rather than the constant.
    {
        ns_shader_target targets[4] = {NS_SHADER_MSL, NS_SHADER_GLSL_VULKAN, NS_SHADER_HLSL, NS_SHADER_WGSL};
        const char *wrong_scale[4] = {"* float2(map.get_width() - 1, map.get_height() - 1)", "* vec2(size - ivec2(1))",
                                      "saturate(coord) * float2(w - 1, h - 1)", "* vec2<f32>(size - vec2<u32>(1u))"};
        const char *right_scale[4] = {"float2(1.0)) * size", "* vec2(size);", "saturate(coord) * float2(w, h)",
                                      "bounded * vec2<f32>(size)"};
        for (int i = 0; i < 4; i++) {
            ns_return_str t = ns_shader_transpile(&vm, &ctx, fs_texture, targets[i], NS_SHADER_STAGE_FRAGMENT);
            ns_expect(!ns_return_is_error(t) && !ns_shader_test_has(t.r, wrong_scale[i]) &&
                          ns_shader_test_has(t.r, right_scale[i]),
                      "the point fetch scales a normalized coordinate by the texture size.");
            if (!ns_return_is_error(t)) ns_array_free(t.r.data);
        }
    }

    // --- fragment MRT output structs and the regular R8 mask sampler ---
    {
        ns_return_str r = ns_shader_transpile(&vm, &ctx, fs_mrt, NS_SHADER_MSL, NS_SHADER_STAGE_FRAGMENT);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "color0 [[color(0)]]") &&
                      ns_shader_test_has(r.r, "color1 [[color(1)]]") &&
                      ns_shader_test_has(r.r, "texture2d<float> ns_mask_map [[texture(2)]]"),
                  "msl fragment output struct maps to MRT slots and binds the mask.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        r = ns_shader_transpile(&vm, &ctx, fs_mrt, NS_SHADER_HLSL, NS_SHADER_STAGE_FRAGMENT);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "color0 : SV_Target0") &&
                      ns_shader_test_has(r.r, "color1 : SV_Target1") &&
                      ns_shader_test_has(r.r, "Texture2D<float4> ns_mask_map : register(t2)"),
                  "hlsl fragment output struct maps to MRT targets and binds the mask.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        r = ns_shader_transpile(&vm, &ctx, fs_mrt, NS_SHADER_GLSL_VULKAN, NS_SHADER_STAGE_FRAGMENT);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "layout(location = 0) out vec4 ns_frag_color0") &&
                      ns_shader_test_has(r.r, "layout(location = 1) out vec4 ns_frag_color1") &&
                      ns_shader_test_has(r.r, "ns_frag_color1 = ns_ret.color1"),
                  "glsl fragment wrapper writes both MRT locations.");
        // The mask map shares binding 2 with the root block on MSL/HLSL/WGSL,
        // which have separate namespaces; GLSL does not, so it moves aside.
        if (!ns_return_is_error(r)) {
            ns_expect(ns_shader_test_has(r.r, "layout(set = 0, binding = 4) uniform sampler2D ns_mask_map"),
                      "glsl binds the mask map clear of the root block.");
        }
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        r = ns_shader_transpile(&vm, &ctx, fs_mrt, NS_SHADER_WGSL, NS_SHADER_STAGE_FRAGMENT);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "@location(0) color0") &&
                      ns_shader_test_has(r.r, "@location(1) color1"),
                  "wgsl fragment output struct maps to both color locations.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);
    }

    // --- fragment MRT output with an explicit hardware depth ---
    {
        ns_return_str r = ns_shader_transpile(&vm, &ctx, fs_depth, NS_SHADER_MSL, NS_SHADER_STAGE_FRAGMENT);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "depth [[depth(any)]]") &&
                      ns_shader_test_has(r.r, "color1 [[color(1)]]"),
                  "msl fragment output maps the trailing depth field to hardware depth.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        r = ns_shader_transpile(&vm, &ctx, fs_depth, NS_SHADER_HLSL, NS_SHADER_STAGE_FRAGMENT);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "depth : SV_Depth") &&
                      ns_shader_test_has(r.r, "color1 : SV_Target1"),
                  "hlsl fragment output maps the trailing depth field to SV_Depth.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        r = ns_shader_transpile(&vm, &ctx, fs_depth, NS_SHADER_GLSL_VULKAN, NS_SHADER_STAGE_FRAGMENT);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "gl_FragDepth = ns_ret.depth") &&
                      !ns_shader_test_has(r.r, "layout(location = 2) out"),
                  "glsl fragment wrapper writes depth without consuming an MRT location.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        r = ns_shader_transpile(&vm, &ctx, fs_depth, NS_SHADER_WGSL, NS_SHADER_STAGE_FRAGMENT);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "@builtin(frag_depth) depth") &&
                      ns_shader_test_has(r.r, "@location(1) color1"),
                  "wgsl fragment output maps the trailing depth field to frag_depth.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);
    }

    // --- shadow-map intrinsic: one hardware-filtered 2x2 PCF comparison ---
    {
        ns_return_str r = ns_shader_transpile(&vm, &ctx, fs_shadow, NS_SHADER_MSL, NS_SHADER_STAGE_FRAGMENT);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "depth2d<float> ns_shadow_map [[texture(0)]]") &&
                      ns_shader_test_has(r.r, "sample_compare") && ns_shader_test_has(r.r, "compare_func::greater_equal") &&
                      !ns_shader_test_has(r.r, "for (int y") && !ns_shader_test_has(r.r, "lit / 9.0"),
                  "msl shadow sampling binds a depth texture and emits one hardware 2x2 PCF comparison.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        r = ns_shader_transpile(&vm, &ctx, fs_shadow, NS_SHADER_GLSL_VULKAN, NS_SHADER_STAGE_FRAGMENT);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "uniform sampler2DShadow ns_shadow_map") &&
                      ns_shader_test_has(r.r, "return texture(ns_shadow_map, coord)") && !ns_shader_test_has(r.r, "lit / 9.0"),
                  "glsl shadow sampling uses one hardware-filtered comparison.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        r = ns_shader_transpile(&vm, &ctx, fs_shadow, NS_SHADER_HLSL, NS_SHADER_STAGE_FRAGMENT);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "SamplerComparisonState ns_shadow_sampler") &&
                      ns_shader_test_has(r.r, "SampleCmpLevelZero") && !ns_shader_test_has(r.r, "lit / 9.0"),
                  "hlsl shadow sampling uses one hardware-filtered comparison.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        r = ns_shader_transpile(&vm, &ctx, fs_shadow, NS_SHADER_WGSL, NS_SHADER_STAGE_FRAGMENT);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "textureSampleCompareLevel(ns_shadow_map, ns_shadow_sampler") &&
                      ns_shader_test_has(r.r, "select(1.0, vis, in_bounds)"),
                  "wgsl shadow sampling avoids non-uniform control flow with textureSampleCompareLevel.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        i32 fs_shadow_alpha = ns_shader_test_fn(&vm, "fs_shadow_alpha");
        ns_expect(fs_shadow_alpha >= 0, "void alpha-discard fragment entry exists.");
        r = ns_shader_transpile(&vm, &ctx, fs_shadow_alpha, NS_SHADER_WGSL, NS_SHADER_STAGE_FRAGMENT);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "@fragment fn fs_shadow_alpha") &&
                      !ns_shader_test_has(r.r, "@location(0) void") && ns_shader_test_has(r.r, "discard;"),
                  "wgsl void fragment entry transpiles for alpha-tested depth-only passes.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);
    }

    // --- compute: zero-parameter void fns become native compute entries ---
    {
        ns_return_str r = ns_shader_transpile(&vm, &ctx, cs, NS_SHADER_MSL, NS_SHADER_STAGE_AUTO);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "kernel void cs_main()") &&
                      ns_shader_test_has(r.r, "if (n == 42)") && !ns_shader_test_has(r.r, "if ((n == 42))") &&
                      ns_shader_test_has(r.r, "while (n < 44)") &&
                      ns_shader_test_has(r.r, "float(sqrt(1.0 - radial_squared))") &&
                      !ns_shader_test_has(r.r, "sqrt((1.0 - radial_squared))"),
                  "msl compute entry transpiles without redundant delimiter parentheses.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        r = ns_shader_transpile(&vm, &ctx, cs, NS_SHADER_HLSL, NS_SHADER_STAGE_AUTO);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "[numthreads(8, 8, 1)]"), "hlsl compute entry transpiles.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        r = ns_shader_transpile(&vm, &ctx, cs, NS_SHADER_GLSL_VULKAN, NS_SHADER_STAGE_AUTO);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "layout(local_size_x = 8") &&
                      ns_shader_test_has(r.r, "cs_main();"),
                  "glsl compute entry transpiles.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        r = ns_shader_transpile(&vm, &ctx, cs, NS_SHADER_WGSL, NS_SHADER_STAGE_AUTO);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "@compute @workgroup_size(8, 8, 1)"),
                  "wgsl compute entry transpiles.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);
    }

    // --- lit constants fold into the emitted source ---
    {
        i32 cs_lit = ns_shader_test_fn(&vm, "cs_lit");
        ns_expect(cs_lit >= 0, "cs_lit entry symbol exists.");

        ns_return_str r = ns_shader_transpile(&vm, &ctx, cs_lit, NS_SHADER_WGSL, NS_SHADER_STAGE_AUTO);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "% 12") && ns_shader_test_has(r.r, "-10.0 * 0.5") &&
                      ns_shader_test_has(r.r, "if (true)") && !ns_shader_test_has(r.r, "ROW_STRIDE"),
                  "wgsl folds int, float and bool lit values.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        // GLSL has no implicit int-to-float conversion, so a float lit always
        // carries a decimal point.
        r = ns_shader_transpile(&vm, &ctx, cs_lit, NS_SHADER_GLSL_VULKAN, NS_SHADER_STAGE_AUTO);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "-10.0 * 0.5") && !ns_shader_test_has(r.r, "GRAVITY"),
                  "glsl folds a float lit with a decimal point.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);
    }

    // --- helper fns: local arrays, and resources threaded where a target
    // --- binds them per entry rather than at module scope ---
    {
        i32 cs_helper = ns_shader_test_fn(&vm, "cs_helper");
        ns_expect(cs_helper >= 0, "cs_helper entry symbol exists.");

        ns_return_str r = ns_shader_transpile(&vm, &ctx, cs_helper, NS_SHADER_MSL, NS_SHADER_STAGE_AUTO);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "float4 scratch[4]") &&
                      ns_shader_test_has(r.r, "float4 shade_probe(int x, int y, texture2d<float, access::read> ns_read_texture)") &&
                      ns_shader_test_has(r.r, "shade_probe(int(ns_global_id.x), int(ns_global_id.y), ns_read_texture)"),
                  "msl declares local arrays and threads entry-bound resources through helper fns.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        r = ns_shader_transpile(&vm, &ctx, cs_helper, NS_SHADER_WGSL, NS_SHADER_STAGE_AUTO);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "var scratch: array<vec4<f32>, 4>") &&
                      ns_shader_test_has(r.r, "fn shade_probe(x: i32, y: i32) -> vec4<f32>") &&
                      ns_shader_test_has(r.r, "shade_probe(i32(ns_global_id.x), i32(ns_global_id.y))"),
                  "wgsl declares local arrays and reaches module-scope resources without threading.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        r = ns_shader_transpile(&vm, &ctx, cs_helper, NS_SHADER_GLSL_VULKAN, NS_SHADER_STAGE_AUTO);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "vec4 scratch[4]"), "glsl declares local arrays.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        r = ns_shader_transpile(&vm, &ctx, cs_helper, NS_SHADER_HLSL, NS_SHADER_STAGE_AUTO);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "float4 scratch[4]"), "hlsl declares local arrays.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);
    }

    // --- compute texture output and invocation coordinates ---
    {
        ns_return_str r = ns_shader_transpile(&vm, &ctx, cs_texture, NS_SHADER_MSL, NS_SHADER_STAGE_AUTO);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "[[thread_position_in_grid]]") &&
                      ns_shader_test_has(r.r, "texture2d<float, access::write>") && ns_shader_test_has(r.r, "ns_write_texture.write(") &&
                      ns_shader_test_has(r.r, "ns_secondary_write_texture [[texture(15)]]") && ns_shader_test_has(r.r, "ns_secondary_write_texture.write("),
                  "msl compute texture intrinsics transpile.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        r = ns_shader_transpile(&vm, &ctx, cs_texture, NS_SHADER_HLSL, NS_SHADER_STAGE_AUTO);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "[numthreads(8, 8, 1)]"),
                  "hlsl multidimensional kernels retain the standard workgroup.");
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "RWTexture2D<float4>") &&
                      ns_shader_test_has(r.r, "SV_DispatchThreadID") && ns_shader_test_has(r.r, "ns_write_texture[int2(") &&
                      ns_shader_test_has(r.r, "ns_secondary_write_texture : register(u15)") && ns_shader_test_has(r.r, "ns_secondary_write_texture[int2("),
                  "hlsl compute texture intrinsics transpile.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        r = ns_shader_transpile(&vm, &ctx, cs_texture, NS_SHADER_GLSL_VULKAN, NS_SHADER_STAGE_AUTO);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "writeonly image2D ns_write_texture") &&
                      ns_shader_test_has(r.r, "gl_GlobalInvocationID.x") && ns_shader_test_has(r.r, "imageStore(") &&
                      ns_shader_test_has(r.r, "writeonly image2D ns_secondary_write_texture") && ns_shader_test_has(r.r, "binding = 15, rgba8"),
                  "glsl compute texture intrinsics transpile.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        r = ns_shader_transpile(&vm, &ctx, cs_texture, NS_SHADER_WGSL, NS_SHADER_STAGE_AUTO);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "texture_storage_2d<rg11b10ufloat, write>") &&
                      ns_shader_test_has(r.r, "@builtin(global_invocation_id)") && ns_shader_test_has(r.r, "textureStore(") &&
                      ns_shader_test_has(r.r, "@binding(15) var ns_secondary_write_texture: texture_storage_2d<rgba8unorm, write>"),
                  "wgsl compute resources and invocation coordinates transpile.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);
    }

    // --- HLSL: both stages in one source ---
    {
        ns_shader_entry_desc entries[2] = {{.fn_index = vs, .stage = NS_SHADER_STAGE_AUTO}, {.fn_index = fs, .stage = NS_SHADER_STAGE_AUTO}};
        ns_return_str r = ns_shader_transpile_program(&vm, &ctx, entries, 2, NS_SHADER_HLSL);
        ns_expect(!ns_return_is_error(r), "hlsl program transpiles.");
        if (!ns_return_is_error(r)) {
            ns_expect(ns_shader_test_has(r.r, "float3 position : POSITION"), "hlsl vertex input semantics.");
            ns_expect(ns_shader_test_has(r.r, "float2 uv : TEXCOORD0"), "hlsl texcoord semantics.");
            ns_expect(ns_shader_test_has(r.r, "float4 position : SV_Position"), "hlsl stage-io position semantic.");
            ns_expect(ns_shader_test_has(r.r, "float4 fs_main(FragmentInput data) : SV_Target"), "hlsl fragment entry signature.");
            ns_expect(ns_shader_test_has(r.r, "half(0.25)"), "hlsl half and brain-float suffixes lower to half.");
            ns_array_free(r.r.data);
        }
    }

    // --- GLSL: one source per stage ---
    {
        ns_return_str r = ns_shader_transpile(&vm, &ctx, vs, NS_SHADER_GLSL_VULKAN, NS_SHADER_STAGE_AUTO);
        ns_expect(!ns_return_is_error(r), "glsl vertex stage transpiles.");
        if (!ns_return_is_error(r)) {
            ns_expect(ns_shader_test_has(r.r, "#version 450"), "glsl version header.");
            ns_expect(ns_shader_test_has(r.r, "layout(location = 0) in vec3 ns_in_position"), "glsl vertex attributes.");
            ns_expect(ns_shader_test_has(r.r, "layout(location = 0) out vec2 ns_out_uv"), "glsl varyings.");
            ns_expect(ns_shader_test_has(r.r, "gl_Position = ns_ret.position"), "glsl wrapper writes gl_Position.");
            ns_expect(ns_shader_test_has(r.r, "vec4(pos.x, pos.y, pos.z, 1.0)"), "glsl vec4 constructor.");
            ns_array_free(r.r.data);
        }

        r = ns_shader_transpile(&vm, &ctx, fs, NS_SHADER_GLSL_VULKAN, NS_SHADER_STAGE_AUTO);
        ns_expect(!ns_return_is_error(r), "glsl fragment stage transpiles.");
        if (!ns_return_is_error(r)) {
            ns_expect(ns_shader_test_has(r.r, "layout(location = 0) out vec4 ns_frag_color"), "glsl fragment output.");
            ns_expect(ns_shader_test_has(r.r, "gl_FragCoord"), "glsl fragment position feeds from gl_FragCoord.");
            ns_expect(ns_shader_test_has(r.r, "ns_frag_color = fs_main(ns_in)"), "glsl wrapper calls the ns fn.");
            ns_array_free(r.r.data);
        }

        ns_shader_entry_desc entries[2] = {{.fn_index = vs, .stage = NS_SHADER_STAGE_AUTO}, {.fn_index = fs, .stage = NS_SHADER_STAGE_AUTO}};
        ns_shader_expect_transpile_error(ns_shader_transpile_program(&vm, &ctx, entries, 2, NS_SHADER_GLSL_VULKAN),
                                         "glsl rejects multi-entry programs.");
    }

    // --- error paths ---
    {
        i32 bad = ns_shader_test_fn(&vm, "bad_print");
        ns_shader_expect_transpile_error(ns_shader_transpile(&vm, &ctx, bad, NS_SHADER_MSL, NS_SHADER_STAGE_FRAGMENT),
                                         "fn calling print fails to transpile.");

        i32 plain = ns_shader_test_fn(&vm, "plain");
        ns_shader_expect_transpile_error(ns_shader_transpile(&vm, &ctx, plain, NS_SHADER_MSL, NS_SHADER_STAGE_AUTO),
                                         "uninferable stage fails.");

        ns_shader_expect_transpile_error(ns_shader_transpile(&vm, &ctx, vs, NS_SHADER_TARGET_UNKNOWN, NS_SHADER_STAGE_AUTO),
                                         "unknown target fails.");
    }

    // --- runtime dispatch through `use shader` ---
    {
        const char *src =
            "use shader\n"
            "struct material_group { albedo: shader_texture, vertices: shader_buffer }\n"
            "fn main() bool {\n"
            "    let group = material_group {\n"
            "        albedo: shader_texture { object: 17u, slot: 3, value_type: u8 },\n"
            "        vertices: shader_buffer { object: 4096ul, slot: 1, value_type: i8 },\n"
            "    }\n"
            "    return shader_group_binding_count(group) == 2 &&\n"
            "           shader_group_binding_object(group, 0) == 17ul &&\n"
            "           shader_group_binding_slot(group, 0) == 3 &&\n"
            "           shader_group_binding_value_type(group, 0) == u8 &&\n"
            "           shader_group_binding_is_texture(group, 0) &&\n"
            "           shader_group_binding_object(group, 1) == 4096ul &&\n"
            "           shader_group_binding_slot(group, 1) == 1 &&\n"
            "           shader_group_binding_value_type(group, 1) == i8 &&\n"
            "           !shader_group_binding_is_texture(group, 1)\n"
            "}\n";
        ns_expect(ns_shader_eval_bool(src),
                  "strong bind-group structs reflect explicit objects, slots and first-class value types.");
    }

    // --- runtime dispatch through `use shader` ---
    {
        const char *src =
            "use simd\n"
            "use shader\n"
            "struct VertexData { position: float3, uv: float2 }\n"
            "struct FragmentInput { position: float4, uv: float2, color: float4 }\n"
            "fn vs_main(data: VertexData) FragmentInput {\n"
            "    let pos = data.position\n"
            "    return FragmentInput {\n"
            "        position: float4 { x: pos.x, y: pos.y, z: pos.z, w: 1.0 },\n"
            "        uv: data.uv,\n"
            "        color: float4 { x: 1.0, y: 1.0, z: 1.0, w: 1.0 },\n"
            "    }\n"
            "}\n"
            "fn main() bool {\n"
            "    let msl = shader_transpile(vs_main, \"msl\")\n"
            "    let glsl = shader_transpile_stage(vs_main, \"glsl\", \"vertex\")\n"
            "    let entry = shader_entry(vs_main, \"glsl\")\n"
            "    return msl.len > 0 && glsl.len > 0 && entry == \"main\"\n"
            "}\n";
        ns_expect(ns_shader_eval_bool(src), "runtime shader_transpile via use shader.");
    }

    // --- vertex-layout reflection intrinsics over the vertex input struct ---
    {
        const char *src =
            "use simd\n"
            "use shader\n"
            "struct VertexData { position: float3, uv: float2, weight: f32 }\n"
            "struct FragmentInput { position: float4, uv: float2 }\n"
            "fn vs_main(data: VertexData) FragmentInput {\n"
            "    let pos = data.position\n"
            "    return FragmentInput {\n"
            "        position: float4 { x: pos.x, y: pos.y, z: pos.z, w: data.weight },\n"
            "        uv: data.uv,\n"
            "    }\n"
            "}\n"
            "fn main() bool {\n"
            "    let stride_ok = shader_vertex_stride(vs_main) == 24 && shader_vertex_attr_count(vs_main) == 3\n"
            "    let offsets_ok = shader_vertex_attr_offset(vs_main, 0) == 0 && shader_vertex_attr_offset(vs_main, 1) == 12 && shader_vertex_attr_offset(vs_main, 2) == 20\n"
            "    let sizes_ok = shader_vertex_attr_size(vs_main, 0) == 3 && shader_vertex_attr_size(vs_main, 1) == 2 && shader_vertex_attr_size(vs_main, 2) == 1\n"
            "    return stride_ok && offsets_ok && sizes_ok\n"
            "}\n";
        ns_expect(ns_shader_eval_bool(src), "vertex-layout reflection packs f32/float2/3/4 fields.");
    }

    // --- gpu module owns persistent v2 compute shaders; without a requested
    // device shader creation returns an invalid handle and submission no-ops ---
    {
        const char *src =
            "use gpu\n"
            "fn cs_noop() void {}\n"
            "fn main() bool {\n"
            "    let compute = gpu_shader_compute(cs_noop)\n"
            "    gpu_shader_bind(compute)\n"
            "    gpu_dispatch(\"test\", 1, 1, 1)\n"
            "    return !gpu_shader_valid(compute)\n"
            "}\n";
        ns_expect(ns_shader_eval_bool(src), "gpu v2 compute path transpiles once and safely reaches the headless backend.");
    }

    // --- fp4 in compute and graphics shaders across all 4 targets ---
    {
        const char *fp4_shader_src =
            "use std\n"
            "use simd\n"
            "use shader\n"
            "lit bias_q: fp4 = 0.5 as fp4\n"
            "struct q_pair { a: fp4, b: fp4 }\n"
            "struct vs_in { position: float3 }\n"
            "struct vs_out { position: float4, q: fp4 }\n"
            "fn quantize_pair(x: f32) q_pair {\n"
            "    return q_pair { a: x as fp4, b: bias_q }\n"
            "}\n"
            "fn widen_fp4(q: fp4) f32 {\n"
            "    return q as f32\n"
            "}\n"
            "fn vs_fp4(input: vs_in) vs_out {\n"
            "    let p = input.position\n"
            "    return vs_out {\n"
            "        position: float4 { x: p.x, y: p.y, z: p.z, w: 1.0 },\n"
            "        q: p.x as fp4,\n"
            "    }\n"
            "}\n"
            "fn fs_fp4(input: vs_out) float4 {\n"
            "    let v = widen_fp4(input.q)\n"
            "    return float4 { x: v, y: 0.0, z: 0.0, w: 1.0 }\n"
            "}\n"
            "fn cs_fp4_all() void {\n"
            "    let idx = shader_global_id_x()\n"
            "    let local_q = [fp4](4)\n"
            "    local_q[0] = fp4_from_bits(3ub)\n"
            "    let loaded = shader_buffer_fp4(0, idx)\n"
            "    let pair = quantize_pair(loaded)\n"
            "    let bits = fp4_bits(pair.a)\n"
            "    let sum = (fp4_from_bits(bits) as f32) + widen_fp4(pair.b) + (local_q[0] as f32)\n"
            "    shader_buffer_store_f32(1, idx, sum)\n"
            "}\n"
            "fn cs_fp4_constant() void {\n"
            "    let folded = [i32]((((99 as f32) as fp4) as f32) as i32)\n"
            "    folded[0] = 42\n"
            "    shader_buffer_store_i32(((bias_q as f32) + ((5.0 as fp4) as f32)) as i32, 0, folded[0])\n"
            "}\n"
            "fn cs_fp4_bad_length() void {\n"
            "    let folded = [i32]((((99 as f32) as fp4) as f32) as i32 / (2 - 2))\n"
            "    folded[0] = 42\n"
            "}\n";
        ns_ast_ctx fp4_ctx = {0};
        ns_return_bool fp4_parsed = ns_ast_parse(&fp4_ctx, ns_str_cstr((i8 *)fp4_shader_src), ns_str_cstr("<fp4_shader_test>"));
        ns_expect(!ns_return_is_error(fp4_parsed) && fp4_parsed.r, "fp4 shader test source parses.");
        ns_vm fp4_vm = {0};
        ns_return_bool fp4_sem = ns_vm_parse(&fp4_vm, &fp4_ctx);
        ns_expect(!ns_return_is_error(fp4_sem) && fp4_sem.r, "fp4 shader test source type-checks.");
        i32 cs_fn = ns_shader_test_fn(&fp4_vm, "cs_fp4_all");
        i32 cs_constant = ns_shader_test_fn(&fp4_vm, "cs_fp4_constant");
        i32 cs_bad_length = ns_shader_test_fn(&fp4_vm, "cs_fp4_bad_length");
        ns_return_str bad = ns_shader_transpile(&fp4_vm, &fp4_ctx, cs_bad_length,
                                               NS_SHADER_WGSL, NS_SHADER_STAGE_COMPUTE);
        ns_expect(ns_return_is_error(bad), "fp4 shader lengths still reject integer division by zero.");
        if (!ns_return_is_error(bad)) ns_array_free(bad.r.data);
        i32 vs_fn = ns_shader_test_fn(&fp4_vm, "vs_fp4");
        i32 fs_fn = ns_shader_test_fn(&fp4_vm, "fs_fp4");
        ns_shader_target targets[4] = {NS_SHADER_MSL, NS_SHADER_WGSL, NS_SHADER_GLSL_VULKAN, NS_SHADER_HLSL};
        for (i32 t = 0; t < 4; ++t) {
            ns_return_str r = ns_shader_transpile(&fp4_vm, &fp4_ctx, cs_fn, targets[t], NS_SHADER_STAGE_COMPUTE);
            ns_expect(!ns_return_is_error(r) &&
                          ns_shader_test_has(r.r, "ns_fp4_encode") &&
                          ns_shader_test_has(r.r, "ns_fp4_decode") &&
                          ns_shader_test_has(r.r, "<< 28u));") &&
                          ns_shader_test_has(r.r, "ns_read_fp4"),
                      "fp4 compute shader transpiles encode, decode, and packed loads across all 4 targets.");
            if (!ns_return_is_error(r)) ns_array_free(r.r.data);

            r = ns_shader_transpile(&fp4_vm, &fp4_ctx, cs_constant, targets[t], NS_SHADER_STAGE_COMPUTE);
            ns_expect(!ns_return_is_error(r) &&
                          ns_shader_test_has(r.r, targets[t] == NS_SHADER_WGSL ? "array<i32, 6>" : "folded[6]") &&
                          ns_shader_test_has(r.r, "ns_storage_buffer_4") &&
                          !ns_shader_test_has(r.r, "ns_storage_buffer_5"),
                      "fp4 casts fold in shader array lengths and storage bindings.");
            if (!ns_return_is_error(r)) ns_array_free(r.r.data);
        }
        {
            ns_shader_entry_desc gfx[2] = {{.fn_index = vs_fn, .stage = NS_SHADER_STAGE_VERTEX},
                                           {.fn_index = fs_fn, .stage = NS_SHADER_STAGE_FRAGMENT}};
            ns_return_str wgsl = ns_shader_transpile_program(&fp4_vm, &fp4_ctx, gfx, 2, NS_SHADER_WGSL);
            ns_expect(!ns_return_is_error(wgsl) &&
                          ns_shader_test_has(wgsl.r, "@interpolate(flat) q: u32") &&
                          ns_shader_test_has(wgsl.r, "ns_fp4_encode") &&
                          ns_shader_test_has(wgsl.r, "ns_fp4_decode"),
                      "fp4 inter-stage struct fields in WGSL emit @interpolate(flat) u32.");
            if (!ns_return_is_error(wgsl)) ns_array_free(wgsl.r.data);
        }
        {
            ns_return_str vertex = ns_shader_transpile(&fp4_vm, &fp4_ctx, vs_fn,
                                                      NS_SHADER_GLSL_VULKAN, NS_SHADER_STAGE_VERTEX);
            ns_return_str fragment = ns_shader_transpile(&fp4_vm, &fp4_ctx, fs_fn,
                                                        NS_SHADER_GLSL_VULKAN, NS_SHADER_STAGE_FRAGMENT);
            ns_expect(!ns_return_is_error(vertex) && !ns_return_is_error(fragment) &&
                          ns_shader_test_has(vertex.r, "layout(location = 0) flat out uint ns_out_q;") &&
                          ns_shader_test_has(fragment.r, "layout(location = 0) flat in uint ns_in_q;"),
                      "Vulkan FP4 stage varyings are flat at both ends.");
            if (!ns_return_is_error(vertex)) ns_array_free(vertex.r.data);
            if (!ns_return_is_error(fragment)) ns_array_free(fragment.r.data);
        }
    }

    // --- fp4 bind group value_type and CPU host execution ---
    {
        const char *src =
            "use std\n"
            "use shader\n"
            "struct q_group { weights: shader_buffer }\n"
            "lit output_slot = 1.5 as fp4\n"
            "fn cs_unpack_fp4() void {\n"
            "    let i = shader_global_id_x()\n"
            "    let w = shader_buffer_fp4(0, i)\n"
            "    let q = (w + 0.5) as fp4\n"
            "    shader_buffer_store_f32((output_slot as f32) as i32, i, q as f32)\n"
            "}\n"
            "fn main() bool {\n"
            "    let group = q_group { weights: shader_buffer { object: 99ul, slot: 0, value_type: fp4 } }\n"
            "    if shader_group_binding_value_type(group, 0) != fp4 { return false }\n"
            "    assert shader_transpile_stage(cs_unpack_fp4, \"wgsl\", \"compute\").len > 0\n"
            "    let packed = fp4_pack_u32([0.0 as fp4, 1.0 as fp4, (-1.5) as fp4])\n"
            "    let out = [f32](3)\n"
            "    assert shader_host_buffer_u32(0, packed)\n"
            "    assert shader_host_buffer(1, out)\n"
            "    for i in 0 ..< 3 {\n"
            "        shader_host_invocation(i, 0, 0)\n"
            "        cs_unpack_fp4()\n"
            "    }\n"
            "    shader_host_release()\n"
            "    return out[0] == 0.5 && out[1] == 1.5 && out[2] == -1.0\n"
            "}\n";
        ns_expect(ns_shader_eval_bool(src),
                  "shader_group_binding_value_type accepts fp4 and CPU host executes shader_buffer_fp4 + fp4 casts.");
    }

    // --- Texture2DArray shadow and regular array sampling across all 4 targets ---
    {
        i32 fs_shadow_arr = ns_shader_test_fn(&vm, "fs_shadow_array");
        i32 fs_tex_arr = ns_shader_test_fn(&vm, "fs_texture_array");
        i32 fs_shadow_mix = ns_shader_test_fn(&vm, "fs_shadow_mixed");
        ns_expect(fs_shadow_arr >= 0 && fs_tex_arr >= 0 && fs_shadow_mix >= 0, "texture2d_array test fns exist.");

        ns_shader_target targets[4] = {NS_SHADER_MSL, NS_SHADER_GLSL_VULKAN, NS_SHADER_HLSL, NS_SHADER_WGSL};
        const char *shadow_decls[4] = {
            "depth2d_array<float> ns_shadow_map",
            "sampler2DArrayShadow ns_shadow_map",
            "Texture2DArray<float> ns_shadow_map",
            "texture_depth_2d_array",
        };
        const char *tex_decls[4] = {
            "texture2d_array<float> ns_texture_map",
            "sampler2DArray ns_texture_map",
            "Texture2DArray<float4> ns_texture_map",
            "texture_2d_array<f32>",
        };
        for (i32 t = 0; t < 4; ++t) {
            ns_return_str sr = ns_shader_transpile(&vm, &ctx, fs_shadow_arr, targets[t], NS_SHADER_STAGE_FRAGMENT);
            ns_expect(!ns_return_is_error(sr) && ns_shader_test_has(sr.r, shadow_decls[t]) &&
                          ns_shader_test_has(sr.r, "ns_shadow_array_compare"),
                      "shader_sample_shadow_array transpiles across all 4 targets.");
            if (targets[t] == NS_SHADER_WGSL && !ns_return_is_error(sr)) {
                ns_expect(ns_shader_test_has(sr.r, "textureSampleCompareLevel"),
                          "wgsl shadow array uses textureSampleCompareLevel.");
            }
            if (!ns_return_is_error(sr)) ns_array_free(sr.r.data);

            ns_return_str tr = ns_shader_transpile(&vm, &ctx, fs_tex_arr, targets[t], NS_SHADER_STAGE_FRAGMENT);
            ns_expect(!ns_return_is_error(tr) && ns_shader_test_has(tr.r, tex_decls[t]) &&
                          ns_shader_test_has(tr.r, "ns_texture_array_sample"),
                      "shader_sample_texture_array transpiles across all 4 targets.");
            if (targets[t] == NS_SHADER_WGSL && !ns_return_is_error(tr)) {
                ns_expect(ns_shader_test_has(tr.r, "textureSampleLevel"),
                          "wgsl texture array uses textureSampleLevel.");
            }
            if (!ns_return_is_error(tr)) ns_array_free(tr.r.data);
        }
        ns_shader_expect_transpile_error(
            ns_shader_transpile(&vm, &ctx, fs_shadow_mix, NS_SHADER_WGSL, NS_SHADER_STAGE_FRAGMENT),
            "mixing shader_sample_shadow and shader_sample_shadow_array in one stage is rejected.");
    }

    // --- explicit mipmap sampling and compute mip fetch across all 4 targets ---
    {
        const char *mip_src =
            "use std\n"
            "use simd\n"
            "use shader\n"
            "struct mip_io { position: float4, uv: float2 }\n"
            "fn fs_mip(data: mip_io) float4 {\n"
            "    let a = shader_sample_texture_lod(data.uv, 2.0)\n"
            "    let b = shader_sample_mask_lod(data.uv, 1.5)\n"
            "    return float4 { a.x + b.x, a.y + b.y, a.z + b.z, a.w }\n"
            "}\n"
            "fn cs_mip() void {\n"
            "    let c = shader_fetch_texture_mip(shader_global_id_x(), shader_global_id_y(), shader_root_f32(1) as i32)\n"
            "    shader_buffer_store_f32(0, 0, c.x)\n"
            "}\n";
        ns_ast_ctx mip_ctx = {0};
        ns_return_bool mip_parsed = ns_ast_parse(&mip_ctx, ns_str_cstr((i8 *)mip_src), ns_str_cstr("<mip_shader_test>"));
        ns_expect(!ns_return_is_error(mip_parsed) && mip_parsed.r, "mip shader test source parses.");
        ns_vm mip_vm = {0};
        ns_return_bool mip_sem = ns_vm_parse(&mip_vm, &mip_ctx);
        ns_expect(!ns_return_is_error(mip_sem) && mip_sem.r, "mip shader test source type-checks.");
        i32 fs_mip = ns_shader_test_fn(&mip_vm, "fs_mip");
        i32 cs_mip = ns_shader_test_fn(&mip_vm, "cs_mip");
        ns_shader_target targets[4] = {NS_SHADER_MSL, NS_SHADER_GLSL_VULKAN, NS_SHADER_HLSL, NS_SHADER_WGSL};
        for (i32 t = 0; t < 4; ++t) {
            ns_return_str fr = ns_shader_transpile(&mip_vm, &mip_ctx, fs_mip, targets[t], NS_SHADER_STAGE_FRAGMENT);
            ns_expect(!ns_return_is_error(fr) && ns_shader_test_has(fr.r, "ns_texture_sample_lod") &&
                          ns_shader_test_has(fr.r, "ns_mask_sample_lod"),
                      "shader_sample_texture_lod and shader_sample_mask_lod transpile across all 4 targets.");
            if (targets[t] == NS_SHADER_MSL && !ns_return_is_error(fr)) {
                ns_expect(ns_shader_test_has(fr.r, "mip_filter::linear"), "msl lod sampler enables linear mip filter.");
            }
            if (!ns_return_is_error(fr)) ns_array_free(fr.r.data);

            ns_return_str cr = ns_shader_transpile(&mip_vm, &mip_ctx, cs_mip, targets[t], NS_SHADER_STAGE_COMPUTE);
            ns_expect(!ns_return_is_error(cr) && ns_shader_test_has(cr.r, "ns_texture_fetch_mip"),
                      "shader_fetch_texture_mip transpiles in compute across all 4 targets.");
            if (targets[t] == NS_SHADER_WGSL && !ns_return_is_error(cr)) {
                ns_expect(!ns_shader_test_has(cr.r, "ns_texture_sampler"),
                          "wgsl compute mip fetch omits unused ns_texture_sampler.");
            }
            if (!ns_return_is_error(cr)) ns_array_free(cr.r.data);
        }
    }

    // --- HLSL reserved-word escaping across locals, params, structs, loops, and helpers ---
    {
        const char *hlsl_kw_src =
            "use std\n"
            "use simd\n"
            "use shader\n"
            "struct probe_in { position: float4, uv: float2 }\n"
            "struct point { line: f32, sample: f32 }\n"
            "struct stage_out { position: float4, patch: i32, uv: float2 }\n"
            "fn pass(Matrix: f32, half2: f32, out: f32, inout: f32) f32 {\n"
            "    return Matrix + half2 + out + inout\n"
            "}\n"
            "fn vs_kw(inp: probe_in) stage_out {\n"
            "    return stage_out {\n"
            "        position: inp.position,\n"
            "        patch: 1,\n"
            "        uv: inp.uv,\n"
            "    }\n"
            "}\n"
            "fn fs_probe(inp: probe_in) float4 {\n"
            "    let line = inp.uv.x\n"
            "    return float4 { line, line, line, 1.0 }\n"
            "}\n"
            "fn fs_collision(inp: probe_in) float4 {\n"
            "    let line = inp.uv.x\n"
            "    let ns_hlsl_line = inp.uv.y\n"
            "    return float4 { line, ns_hlsl_line, 0.0, 1.0 }\n"
            "}\n"
            "fn fs_hlsl_keywords(inp: stage_out) float4 {\n"
            "    let linear = [f32](2)\n"
            "    linear[0] = inp.uv.x\n"
            "    linear[1] = inp.uv.y\n"
            "    let frac = pass(linear[0], linear[1], 1.0, 2.0)\n"
            "    let pt = point { line: frac, sample: inp.uv.x }\n"
            "    let acc = pt.line + pt.sample\n"
            "    for pass_idx in 0 ..< 2 {\n"
            "        acc += linear[pass_idx]\n"
            "    }\n"
            "    for line in 0 ..< 2 {\n"
            "        acc += (line as f32)\n"
            "    }\n"
            "    let d = ddx(inp.uv.x)\n"
            "    let b = mix(float3 { acc, 0.0, 0.0 }, float3 { d, 1.0, 1.0 }, 0.5)\n"
            "    if inp.patch == 0 { shader_discard() }\n"
            "    return float4 { b.x, b.y, b.z, 1.0 }\n"
            "}\n";
        ns_ast_ctx kw_ctx = {0};
        ns_return_bool kw_parsed = ns_ast_parse(&kw_ctx, ns_str_cstr((i8 *)hlsl_kw_src), ns_str_cstr("<hlsl_kw_test>"));
        ns_expect(!ns_return_is_error(kw_parsed) && kw_parsed.r, "hlsl keyword test source parses.");
        ns_vm kw_vm = {0};
        ns_return_bool kw_sem = ns_vm_parse(&kw_vm, &kw_ctx);
        ns_expect(!ns_return_is_error(kw_sem) && kw_sem.r, "hlsl keyword test source type-checks.");

        i32 fs_probe = ns_shader_test_fn(&kw_vm, "fs_probe");
        i32 fs_collision = ns_shader_test_fn(&kw_vm, "fs_collision");
        i32 vs_kw = ns_shader_test_fn(&kw_vm, "vs_kw");
        i32 fs_kw = ns_shader_test_fn(&kw_vm, "fs_hlsl_keywords");
        ns_expect(fs_probe >= 0 && fs_collision >= 0 && vs_kw >= 0 && fs_kw >= 0, "hlsl keyword test fns exist.");

        ns_return_str r = ns_shader_transpile(&kw_vm, &kw_ctx, fs_probe, NS_SHADER_HLSL, NS_SHADER_STAGE_FRAGMENT);
        ns_expect(!ns_return_is_error(r) &&
                      ns_shader_test_has(r.r, "float ns_hlsl_line = inp.uv.x;") &&
                      ns_shader_test_has(r.r, "return float4(ns_hlsl_line, ns_hlsl_line, ns_hlsl_line, 1.0);") &&
                      !ns_shader_test_has(r.r, "float line ="),
                  "hlsl escapes `line` local declaration and references consistently.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        r = ns_shader_transpile(&kw_vm, &kw_ctx, fs_collision, NS_SHADER_HLSL, NS_SHADER_STAGE_FRAGMENT);
        ns_expect(!ns_return_is_error(r) &&
                      ns_shader_test_has(r.r, "float ns_hlsl_line = inp.uv.x;") &&
                      ns_shader_test_has(r.r, "float ns_hlsl_ns_hlsl_line = inp.uv.y;") &&
                      ns_shader_test_has(r.r, "return float4(ns_hlsl_line, ns_hlsl_ns_hlsl_line, 0.0, 1.0);"),
                  "hlsl escaping is injective and avoids collision with ns_hlsl_* user names.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        ns_shader_entry_desc prog[2] = {{.fn_index = vs_kw, .stage = NS_SHADER_STAGE_VERTEX},
                                        {.fn_index = fs_kw, .stage = NS_SHADER_STAGE_FRAGMENT}};
        r = ns_shader_transpile_program(&kw_vm, &kw_ctx, prog, 2, NS_SHADER_HLSL);
        ns_expect(!ns_return_is_error(r) &&
                      ns_shader_test_has(r.r, "struct ns_hlsl_point {") &&
                      ns_shader_test_has(r.r, "float ns_hlsl_line;") &&
                      ns_shader_test_has(r.r, "float ns_hlsl_sample;") &&
                      ns_shader_test_has(r.r, "nointerpolation int ns_hlsl_patch : TEXCOORD0;") &&
                      ns_shader_test_has(r.r, "float4 position : SV_Position;") &&
                      ns_shader_test_has(r.r, "float ns_hlsl_pass(float ns_hlsl_Matrix, float ns_hlsl_half2, float ns_hlsl_out, float ns_hlsl_inout)") &&
                      ns_shader_test_has(r.r, "float ns_hlsl_linear[2];") &&
                      ns_shader_test_has(r.r, "float ns_hlsl_frac = ns_hlsl_pass(ns_hlsl_linear[0], ns_hlsl_linear[1], 1.0, 2.0);") &&
                      ns_shader_test_has(r.r, "ns_hlsl_point ns_t") &&
                      ns_shader_test_has(r.r, ".ns_hlsl_line = ns_hlsl_frac;") &&
                      ns_shader_test_has(r.r, ".ns_hlsl_sample = inp.uv.x;") &&
                      ns_shader_test_has(r.r, "pt.ns_hlsl_line + pt.ns_hlsl_sample") &&
                      ns_shader_test_has(r.r, "for (int ns_hlsl_line = 0; ns_hlsl_line < 2; ++ns_hlsl_line)") &&
                      ns_shader_test_has(r.r, "float d = ddx(inp.uv.x);") &&
                      ns_shader_test_has(r.r, "lerp(float3(acc, 0.0, 0.0), float3(d, 1.0, 1.0), 0.5)") &&
                      ns_shader_test_has(r.r, "discard;") &&
                      ns_shader_test_has(r.r, "float4 fs_hlsl_keywords(stage_out inp) : SV_Target"),
                  "hlsl escapes reserved structs, fields, params, loops, arrays, and helpers while keeping HLSL syntax intact.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);
    }

    // --- MSL reserved-word escaping across locals, params, structs, loops, and helpers ---
    {
        const char *msl_kw_src =
            "use std\n"
            "use simd\n"
            "use shader\n"
            "struct msl_out { position: float4, uv: float2 }\n"
            "struct device { kernel: f32, fragment: f32 }\n"
            "fn thread(half: f32) f32 {\n"
            "    return half + 1.0\n"
            "}\n"
            "fn vs_msl_kw() msl_out {\n"
            "    let vertex = shader_vertex_id()\n"
            "    let x = -1.0\n"
            "    let y = -1.0\n"
            "    if vertex == 1 { x = 3.0 }\n"
            "    if vertex == 2 { y = 3.0 }\n"
            "    return msl_out {\n"
            "        position: float4 { x: x, y: y, z: 0.0, w: 1.0 },\n"
            "        uv: float2 { x: (x + 1.0) * 0.5, y: (y + 1.0) * 0.5 },\n"
            "    }\n"
            "}\n"
            "fn vs_msl_collision() msl_out {\n"
            "    let vertex = shader_vertex_id()\n"
            "    let ns_msl_vertex = vertex\n"
            "    return msl_out {\n"
            "        position: float4 { x: ns_msl_vertex as f32, y: 0.0, z: 0.0, w: 1.0 },\n"
            "        uv: float2 { x: vertex as f32, y: 0.0 },\n"
            "    }\n"
            "}\n"
            "fn saturate(x: f32) f32 { return x * 0.5 }\n"
            "fn quad(x: f32) f32 { return x * x }\n"
            "fn winding(x: f32) f32 { return 1.0 - x }\n"
            "fn fs_msl_keywords(inp: msl_out) float4 {\n"
            "    let d = device { kernel: thread(inp.uv.x), fragment: inp.uv.y }\n"
            "    let acc = d.kernel + d.fragment\n"
            "    for vertex in 0 ..< 2 {\n"
            "        acc += (vertex as f32)\n"
            "    }\n"
            "    return float4 { saturate(acc), lerp(quad(inp.uv.x), winding(inp.uv.y), 0.5), inp.uv.y, 1.0 }\n"
            "}\n";
        ns_ast_ctx mkw_ctx = {0};
        ns_return_bool mkw_parsed = ns_ast_parse(&mkw_ctx, ns_str_cstr((i8 *)msl_kw_src), ns_str_cstr("<msl_kw_test>"));
        ns_expect(!ns_return_is_error(mkw_parsed) && mkw_parsed.r, "msl keyword test source parses.");
        ns_vm mkw_vm = {0};
        ns_return_bool mkw_sem = ns_vm_parse(&mkw_vm, &mkw_ctx);
        ns_expect(!ns_return_is_error(mkw_sem) && mkw_sem.r, "msl keyword test source type-checks.");

        i32 vs_mkw = ns_shader_test_fn(&mkw_vm, "vs_msl_kw");
        i32 vs_mcol = ns_shader_test_fn(&mkw_vm, "vs_msl_collision");
        i32 fs_mkw = ns_shader_test_fn(&mkw_vm, "fs_msl_keywords");
        ns_expect(vs_mkw >= 0 && vs_mcol >= 0 && fs_mkw >= 0, "msl keyword test fns exist.");

        ns_return_str r = ns_shader_transpile(&mkw_vm, &mkw_ctx, vs_mkw, NS_SHADER_MSL, NS_SHADER_STAGE_VERTEX);
        ns_expect(!ns_return_is_error(r) &&
                      ns_shader_test_has(r.r, "vertex msl_out vs_msl_kw(") &&
                      ns_shader_test_has(r.r, "int ns_msl_vertex = int(ns_vertex_id);") &&
                      ns_shader_test_has(r.r, "if (ns_msl_vertex == 1)") &&
                      !ns_shader_test_has(r.r, "int vertex ="),
                  "msl escapes `vertex` local declaration and references while keeping stage qualifier intact.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        r = ns_shader_transpile(&mkw_vm, &mkw_ctx, vs_mcol, NS_SHADER_MSL, NS_SHADER_STAGE_VERTEX);
        ns_expect(!ns_return_is_error(r) &&
                      ns_shader_test_has(r.r, "int ns_msl_vertex = int(ns_vertex_id);") &&
                      ns_shader_test_has(r.r, "int ns_msl_ns_msl_vertex = ns_msl_vertex;"),
                  "msl escaping is injective and avoids collision with ns_msl_* user names.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);

        r = ns_shader_transpile(&mkw_vm, &mkw_ctx, fs_mkw, NS_SHADER_MSL, NS_SHADER_STAGE_FRAGMENT);
        ns_expect(!ns_return_is_error(r) &&
                      ns_shader_test_has(r.r, "struct ns_msl_device {") &&
                      ns_shader_test_has(r.r, "float ns_msl_kernel;") &&
                      ns_shader_test_has(r.r, "float ns_msl_fragment;") &&
                      ns_shader_test_has(r.r, "float ns_msl_thread(float ns_msl_half)") &&
                      ns_shader_test_has(r.r, "float ns_msl_saturate(float x)") &&
                      ns_shader_test_has(r.r, "ns_msl_saturate(acc)") &&
                      ns_shader_test_has(r.r, "float ns_msl_quad(float x)") &&
                      ns_shader_test_has(r.r, "float ns_msl_winding(float x)") &&
                      ns_shader_test_has(r.r, "mix(ns_msl_quad(inp.uv.x), ns_msl_winding(inp.uv.y),") &&
                      !ns_shader_test_has(r.r, "lerp(") &&
                      ns_shader_test_has(r.r, "d.ns_msl_kernel + d.ns_msl_fragment") &&
                      ns_shader_test_has(r.r, "for (int ns_msl_vertex = 0; ns_msl_vertex < 2; ++ns_msl_vertex)"),
                  "msl escapes reserved structs, fields, params, loops, and helpers while keeping MSL syntax intact.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);
    }

    {
        const char *src =
            "use shader\n"
            "fn lerp(x: i32) i32 { return x + 1 }\n"
            "fn cs_custom() void { kernel_buffer_store_i32(0, 0, lerp(3)) }\n";
        ns_ast_ctx custom_ctx = {0};
        ns_vm custom_vm = {0};
        ns_return_bool parsed = ns_ast_parse(&custom_ctx, ns_str_cstr((i8 *)src), ns_str_cstr("<custom_lerp>"));
        ns_expect(!ns_return_is_error(parsed) && parsed.r, "custom lerp parses.");
        ns_return_bool sem = ns_vm_parse(&custom_vm, &custom_ctx);
        ns_expect(!ns_return_is_error(sem) && sem.r, "custom lerp type-checks.");
        i32 entry = ns_shader_test_fn(&custom_vm, "cs_custom");
        ns_expect(entry >= 0, "custom lerp entry exists.");
        ns_return_str r = ns_shader_transpile(&custom_vm, &custom_ctx, entry, NS_SHADER_MSL, NS_SHADER_STAGE_COMPUTE);
        ns_expect(!ns_return_is_error(r) && ns_shader_test_has(r.r, "int lerp_i32(int x)") &&
                      ns_shader_test_has(r.r, "lerp_i32(3)") && !ns_shader_test_has(r.r, "mix(3)"),
                  "msl keeps calls to user-defined lerp.");
        if (!ns_return_is_error(r)) ns_array_free(r.r.data);
    }

    // Native compute atomic add, read-texture dims, log2, and exp2 across all 4 targets + host.
    {
        const char *ext_src =
            "use std\n"
            "use simd\n"
            "use shader\n"
            "fn cs_ext_test() void {\n"
            "    let w = shader_read_texture_width()\n"
            "    let h = shader_read_texture_height()\n"
            "    let old = shader_buffer_atomic_add_i32(0, 0, 1)\n"
            "    let v = exp2(log2((w + h + old) as f64)) as f32\n"
            "    shader_buffer_store_f32(1, 0, v)\n"
            "}\n";
        ns_ast_ctx ectx = {0};
        ns_vm evm = {0};
        ns_return_bool pr = ns_ast_parse(&ectx, ns_str_cstr(ext_src), ns_str_cstr("<ext_shader_test>"));
        ns_expect(!ns_return_is_error(pr), "ext compute shader parses.");
        ns_return_bool tr = ns_vm_parse(&evm, &ectx);
        ns_expect(!ns_return_is_error(tr), "ext compute shader type-checks.");
        i32 fn_idx = -1;
        for (i32 i = 0; i < (i32)ns_array_length(evm.symbols); ++i) {
            if (evm.symbols[i].type == NS_SYMBOL_FN && ns_str_equals_STR(evm.symbols[i].name, "cs_ext_test")) {
                fn_idx = i;
                break;
            }
        }
        ns_expect(fn_idx >= 0, "cs_ext_test symbol exists.");
        ns_return_str wg = ns_shader_transpile(&evm, &ectx, fn_idx, NS_SHADER_WGSL, NS_SHADER_STAGE_COMPUTE);
        ns_expect(!ns_return_is_error(wg) &&
                      ns_shader_test_has(wg.r, "array<atomic<i32>>") &&
                      ns_shader_test_has(wg.r, "atomicAdd(&ns_storage_buffer_0[0], 1)") &&
                      ns_shader_test_has(wg.r, "textureDimensions(ns_read_texture).x") &&
                      ns_shader_test_has(wg.r, "textureDimensions(ns_read_texture).y") &&
                      ns_shader_test_has(wg.r, "exp2(log2("),
                  "wgsl emits atomicAdd, textureDimensions, log2, exp2.");
        if (!ns_return_is_error(wg)) ns_array_free(wg.r.data);

        ns_return_str ms = ns_shader_transpile(&evm, &ectx, fn_idx, NS_SHADER_MSL, NS_SHADER_STAGE_COMPUTE);
        ns_expect(!ns_return_is_error(ms) &&
                      ns_shader_test_has(ms.r, "device atomic_int* ns_storage_buffer_0 [[buffer(3)]]") &&
                      ns_shader_test_has(ms.r, "atomic_fetch_add_explicit(&ns_storage_buffer_0[0], 1, memory_order_relaxed)") &&
                      ns_shader_test_has(ms.r, "ns_read_texture.get_width()") &&
                      ns_shader_test_has(ms.r, "ns_read_texture.get_height()") &&
                      ns_shader_test_has(ms.r, "exp2(log2("),
                  "msl emits atomic_int, atomic_fetch_add_explicit, get_width/height, log2, exp2.");
        if (!ns_return_is_error(ms)) ns_array_free(ms.r.data);

        ns_return_str gl = ns_shader_transpile(&evm, &ectx, fn_idx, NS_SHADER_GLSL_VULKAN, NS_SHADER_STAGE_COMPUTE);
        ns_expect(!ns_return_is_error(gl) &&
                      !ns_shader_test_has(gl.r, "image2D ns_read_texture") &&
                      ns_shader_test_has(gl.r, "atomicAdd(ns_storage_buffer_0[0], 1)") &&
                      ns_shader_test_has(gl.r, "uniform sampler2D ns_read_texture") &&
                      ns_shader_test_has(gl.r, "textureSize(ns_read_texture, 0).x") &&
                      ns_shader_test_has(gl.r, "textureSize(ns_read_texture, 0).y") &&
                      ns_shader_test_has(gl.r, "exp2(log2("),
                  "glsl reads sampled texture dimensions and emits atomicAdd, log2 and exp2.");
        if (!ns_return_is_error(gl)) ns_array_free(gl.r.data);

        ns_return_str hl = ns_shader_transpile(&evm, &ectx, fn_idx, NS_SHADER_HLSL, NS_SHADER_STAGE_COMPUTE);
        ns_expect(!ns_return_is_error(hl) &&
                      ns_shader_test_has(hl.r, ".InterlockedAdd((0) * 4, (1), ns_atomic_") &&
                      ns_shader_test_has(hl.r, "ns_read_texture_width()") &&
                      ns_shader_test_has(hl.r, "ns_read_texture_height()") &&
                      ns_shader_test_has(hl.r, "exp2(log2("),
                  "hlsl emits InterlockedAdd, tex dim helpers, log2, exp2.");
        if (!ns_return_is_error(hl)) ns_array_free(hl.r.data);
    }

    // --- WGSL optimization & ddx/ddy uniformity tests ---
    {
        const char *opt_src =
            "use std\n"
            "use simd\n"
            "use shader\n"
            "struct opt_in { position: float4, uv: float2 }\n"
            "struct opt_vin { position: float3, uv: float2 }\n"
            "struct opt_pair { a: f32, b: f32 }\n"
            "fn min_f32(a: f32, b: f32) f32 { if a < b { return a } return b }\n"
            "fn max_f32(a: f32, b: f32) f32 { if a > b { return a } return b }\n"
            "fn abs_f32(a: f32) f32 { if a < 0.0 { return -a } return a }\n"
            "fn clamp_f32(x: f32, lo: f32, hi: f32) f32 { if x < lo { return lo } if x > hi { return hi } return x }\n"
            "fn fract_f32(x: f32) f32 { return x - floor(x) }\n"
            "fn mix_f32(a: f32, b: f32, t: f32) f32 { return a + (b - a) * t }\n"
            "fn helper_mut(x: f32, y: f32) f32 {\n"
            "    x = x + y\n"
            "    let imm: f32 = y * 2.0\n"
            "    let mut_s: float2 = float2 { imm, x }\n"
            "    mut_s.x = imm + 1.0\n"
            "    let arr = [f32](2)\n"
            "    arr[0] = mut_s.x\n"
            "    return arr[0] + x\n"
            "}\n"
            "fn make_pair(u: f32, v: f32) opt_pair {\n"
            "    return opt_pair { u, v }\n"
            "}\n"
            "fn fs_wgsl_const_root(inp: opt_in) float4 {\n"
            "    let r0 = shader_root_f32(0)\n"
            "    let r5 = shader_root_f32(5)\n"
            "    let c = clamp_f32(inp.uv.x, 0.0, 1.0)\n"
            "    let cd = clamp_f32(inp.uv.x, r0, r5)\n"
            "    let m = min_f32(max_f32(abs_f32(inp.uv.y), 0.1), 0.9)\n"
            "    let f = fract_f32(inp.uv.x * 3.0)\n"
            "    let x = mix_f32(c, m, f)\n"
            "    let same = x as f32\n"
            "    let lit_cast = 1.0 as f32\n"
            "    let p = make_pair(same, lit_cast)\n"
            "    let q = helper_mut(p.a, p.b + cd)\n"
            "    return float4 { q, p.a, p.b, 1.0 }\n"
            "}\n"
            "fn fs_wgsl_paren_edge(inp: opt_in) float4 {\n"
            "    let a = inp.uv.x\n"
            "    let b = inp.uv.y\n"
            "    let c = 2\n"
            "    let d0 = (a - b) / (c as f32)\n"
            "    let d1 = -(a + b)\n"
            "    let d2 = ((a + b) as f32) * d0\n"
            "    let flag = !(a > 0.0 && b > 0.0)\n"
            "    let v1 = float2 { a, b }\n"
            "    let v2 = float2 { d0, d1 }\n"
            "    let vx = (v1 + v2).x\n"
            "    let s0 = (c + 1) << 2\n"
            "    let u0 = ((c as u32) >> 8u) & 255u\n"
            "    if flag { return float4 { vx, d2, s0 as f32, u0 as f32 } }\n"
            "    return float4 { d0, d1, d2, vx }\n"
            "}\n"
            "fn fs_wgsl_dyn_root(inp: opt_in) float4 {\n"
            "    let idx = (inp.uv.x * 4.0) as i32\n"
            "    let v = shader_root_f32(idx)\n"
            "    return float4 { v, v, v, 1.0 }\n"
            "}\n"
            "fn fs_ddx_ok(inp: opt_in) float4 {\n"
            "    let g = 0.0\n"
            "    if shader_root_f32(0) > 0.5 {\n"
            "        g = ddx(inp.uv.x) + ddy(inp.uv.y)\n"
            "    }\n"
            "    if inp.uv.x < 0.0 { shader_discard() }\n"
            "    let g2 = ddx(inp.uv.y)\n"
            "    return float4 { g, g2, 0.0, 1.0 }\n"
            "}\n"
            "fn helper_ddx(x: f32) f32 { return ddx(x) }\n"
            "fn fs_ddx_bad_if(inp: opt_in) float4 {\n"
            "    let g = 0.0\n"
            "    if inp.uv.x > 0.5 { g = ddx(inp.uv.y) }\n"
            "    return float4 { g, 0.0, 0.0, 1.0 }\n"
            "}\n"
            "fn fs_ddx_bad_helper(inp: opt_in) float4 {\n"
            "    let g = 0.0\n"
            "    if inp.uv.x > 0.5 { g = helper_ddx(inp.uv.y) }\n"
            "    return float4 { g, 0.0, 0.0, 1.0 }\n"
            "}\n"
            "fn fs_ddx_bad_ret(inp: opt_in) float4 {\n"
            "    if inp.uv.x > 0.5 { return float4 { 0.0, 0.0, 0.0, 1.0 } }\n"
            "    let g = ddx(inp.uv.y)\n"
            "    return float4 { g, 0.0, 0.0, 1.0 }\n"
            "}\n"
            "fn fs_ddx_bad_loop(inp: opt_in) float4 {\n"
            "    let s = 0.0\n"
            "    let n = (inp.uv.x * 4.0) as i32\n"
            "    for i in 0 ..< n { s = s + ddx(inp.uv.y) }\n"
            "    return float4 { s, 0.0, 0.0, 1.0 }\n"
            "}\n"
            "fn fs_ddx_bad_break(inp: opt_in) float4 {\n"
            "    let s = 0.0\n"
            "    for i in 0 ..< 4 {\n"
            "        s = s + ddx(inp.uv.y)\n"
            "        if inp.uv.x > 0.5 { break }\n"
            "    }\n"
            "    return float4 { s, 0.0, 0.0, 1.0 }\n"
            "}\n"
            "fn fs_ddx_bad_short_circuit(inp: opt_in) float4 {\n"
            "    let hit = inp.uv.x > 0.5 && ddx(inp.uv.y) > 0.0\n"
            "    if hit { return float4 { 1.0, 1.0, 1.0, 1.0 } }\n"
            "    return float4 { 0.0, 0.0, 0.0, 1.0 }\n"
            "}\n"
            "fn vs_ddx_bad(inp: opt_vin) opt_in {\n"
            "    let g = ddx(inp.uv.x)\n"
            "    return opt_in { float4 { inp.position.x, inp.position.y, inp.position.z, 1.0 }, float2 { g, inp.uv.y } }\n"
            "}\n"
            "fn cs_ddx_bad() void {\n"
            "    let g = ddx(0.5)\n"
            "    shader_write_texture(0, 0, float4 { g, 0.0, 0.0, 1.0 })\n"
            "}\n";
        ns_ast_ctx octx = {0};
        ns_vm ovm = {0};
        ns_return_bool opr = ns_ast_parse(&octx, ns_str_cstr(opt_src), ns_str_cstr("<wgsl_opt_test>"));
        ns_expect(!ns_return_is_error(opr), "wgsl opt test source parses.");
        ns_return_bool otr = ns_vm_parse(&ovm, &octx);
        ns_expect(!ns_return_is_error(otr), "wgsl opt test source type-checks.");

        i32 fn_const = ns_shader_test_fn(&ovm, "fs_wgsl_const_root");
        ns_return_str wg_const = ns_shader_transpile(&ovm, &octx, fn_const, NS_SHADER_WGSL, NS_SHADER_STAGE_FRAGMENT);
        ns_expect(!ns_return_is_error(wg_const), "fs_wgsl_const_root transpiles to WGSL.");
        if (!ns_return_is_error(wg_const)) {
            ns_expect(ns_shader_test_has(wg_const.r, "fn helper_mut(ns_arg_x: f32, y: f32)") &&
                          ns_shader_test_has(wg_const.r, "var x = ns_arg_x;") &&
                          ns_shader_test_has(wg_const.r, "let imm: f32 =") &&
                          ns_shader_test_has(wg_const.r, "var mut_s: vec2<f32> =") &&
                          ns_shader_test_has(wg_const.r, "var arr: array<f32, 2>"),
                      "wgsl distinguishes immutable let/params from mutated var/ns_arg_ and local arrays.");
            ns_expect(ns_shader_test_has(wg_const.r, "return opt_pair(u, v);") &&
                          !ns_shader_test_has(wg_const.r, "var ns_t"),
                      "wgsl emits inline struct constructors without hoisted ns_t temporaries.");
            ns_expect(ns_shader_test_has(wg_const.r, "ns_root.values[0u].x") &&
                          ns_shader_test_has(wg_const.r, "ns_root.values[1u].y") &&
                          !ns_shader_test_has(wg_const.r, "fn ns_root_f32("),
                      "wgsl lowers constant shader_root_f32 reads and drops dead ns_root_f32 helper.");
            ns_expect(!ns_shader_test_has(wg_const.r, "fn ns_texture_sample(") &&
                          !ns_shader_test_has(wg_const.r, "ns_texture_sampler") &&
                          !ns_shader_test_has(wg_const.r, "fn ns_mask_sample(") &&
                          !ns_shader_test_has(wg_const.r, "fn ns_shadow_compare("),
                      "wgsl drops unused prelude texture/mask/shadow helpers and samplers.");
            ns_expect(ns_shader_test_has(wg_const.r, "let same: f32 = x;") &&
                          ns_shader_test_has(wg_const.r, "let lit_cast: f32 = f32(1.0);"),
                      "wgsl elides identity scalar casts on typed exprs while preserving literal casts.");
            ns_expect(ns_shader_test_has(wg_const.r, "clamp(inp.uv.x, 0.0, 1.0)") &&
                          ns_shader_test_has(wg_const.r, "min(max(inp.uv.x, r0), r5)") &&
                          ns_shader_test_has(wg_const.r, "min(") &&
                          ns_shader_test_has(wg_const.r, "max(") &&
                          ns_shader_test_has(wg_const.r, "abs(") &&
                          ns_shader_test_has(wg_const.r, "fract(") &&
                          ns_shader_test_has(wg_const.r, "mix(") &&
                          !ns_shader_test_has(wg_const.r, "fn min_f32(") &&
                          !ns_shader_test_has(wg_const.r, "fn max_f32(") &&
                          !ns_shader_test_has(wg_const.r, "fn abs_f32(") &&
                          !ns_shader_test_has(wg_const.r, "fn clamp_f32(") &&
                          !ns_shader_test_has(wg_const.r, "fn fract_f32(") &&
                          !ns_shader_test_has(wg_const.r, "fn mix_f32("),
                      "wgsl lowers pure scalar math helpers to builtins and drops dead helper definitions.");
            ns_array_free(wg_const.r.data);
        }

        i32 fn_parens = ns_shader_test_fn(&ovm, "fs_wgsl_paren_edge");
        ns_return_str wg_parens = ns_shader_transpile(&ovm, &octx, fn_parens, NS_SHADER_WGSL, NS_SHADER_STAGE_FRAGMENT);
        ns_expect(!ns_return_is_error(wg_parens) &&
                      ns_shader_test_has(wg_parens.r, "let d0: f32 = (a - b) / f32(c);") &&
                      ns_shader_test_has(wg_parens.r, "let d1: f32 = -(a + b);") &&
                      ns_shader_test_has(wg_parens.r, "let d2: f32 = (a + b) * d0;") &&
                      ns_shader_test_has(wg_parens.r, "let flag: bool = !(a > 0.0 && b > 0.0);") &&
                      ns_shader_test_has(wg_parens.r, "let vx: f32 = (v1 + v2).x;") &&
                      ns_shader_test_has(wg_parens.r, "let s0: i32 = (c + 1) << u32(2);") &&
                      ns_shader_test_has(wg_parens.r, "let u0: u32 = (u32(c) >> u32(8)) & 255;"),
                  "wgsl preserves balanced parens across binary, unary, cast, member, shift, and bitwise ops.");
        if (!ns_return_is_error(wg_parens)) ns_array_free(wg_parens.r.data);

        i32 fn_dyn = ns_shader_test_fn(&ovm, "fs_wgsl_dyn_root");
        ns_return_str wg_dyn = ns_shader_transpile(&ovm, &octx, fn_dyn, NS_SHADER_WGSL, NS_SHADER_STAGE_FRAGMENT);
        ns_expect(!ns_return_is_error(wg_dyn) && ns_shader_test_has(wg_dyn.r, "fn ns_root_f32("),
                  "wgsl retains ns_root_f32 when shader_root_f32 uses a dynamic index.");
        if (!ns_return_is_error(wg_dyn)) ns_array_free(wg_dyn.r.data);

        i32 fn_ddx_ok = ns_shader_test_fn(&ovm, "fs_ddx_ok");
        ns_return_str wg_ddx_ok = ns_shader_transpile(&ovm, &octx, fn_ddx_ok, NS_SHADER_WGSL, NS_SHADER_STAGE_FRAGMENT);
        ns_expect(!ns_return_is_error(wg_ddx_ok), "wgsl accepts ddx/ddy in uniform if and after shader_discard().");
        if (!ns_return_is_error(wg_ddx_ok)) ns_array_free(wg_ddx_ok.r.data);

        ns_shader_expect_transpile_error(
            ns_shader_transpile(&ovm, &octx, ns_shader_test_fn(&ovm, "fs_ddx_bad_if"), NS_SHADER_WGSL, NS_SHADER_STAGE_FRAGMENT),
            "wgsl rejects ddx in non-uniform if branch.");
        ns_shader_expect_transpile_error(
            ns_shader_transpile(&ovm, &octx, ns_shader_test_fn(&ovm, "fs_ddx_bad_helper"), NS_SHADER_WGSL, NS_SHADER_STAGE_FRAGMENT),
            "wgsl rejects helper calling ddx in non-uniform if branch.");
        ns_shader_expect_transpile_error(
            ns_shader_transpile(&ovm, &octx, ns_shader_test_fn(&ovm, "fs_ddx_bad_ret"), NS_SHADER_WGSL, NS_SHADER_STAGE_FRAGMENT),
            "wgsl rejects ddx after non-uniform early return.");
        ns_shader_expect_transpile_error(
            ns_shader_transpile(&ovm, &octx, ns_shader_test_fn(&ovm, "fs_ddx_bad_loop"), NS_SHADER_WGSL, NS_SHADER_STAGE_FRAGMENT),
            "wgsl rejects ddx in non-uniform loop bound.");
        ns_shader_expect_transpile_error(
            ns_shader_transpile(&ovm, &octx, ns_shader_test_fn(&ovm, "fs_ddx_bad_break"), NS_SHADER_WGSL, NS_SHADER_STAGE_FRAGMENT),
            "wgsl rejects ddx in loop with divergent break.");
        ns_shader_expect_transpile_error(
            ns_shader_transpile(&ovm, &octx, ns_shader_test_fn(&ovm, "fs_ddx_bad_short_circuit"), NS_SHADER_WGSL, NS_SHADER_STAGE_FRAGMENT),
            "wgsl rejects ddx on short-circuit RHS after non-uniform LHS.");
        ns_shader_expect_transpile_error(
            ns_shader_transpile(&ovm, &octx, ns_shader_test_fn(&ovm, "vs_ddx_bad"), NS_SHADER_WGSL, NS_SHADER_STAGE_VERTEX),
            "wgsl rejects ddx in vertex shader stage.");
        ns_shader_expect_transpile_error(
            ns_shader_transpile(&ovm, &octx, ns_shader_test_fn(&ovm, "cs_ddx_bad"), NS_SHADER_WGSL, NS_SHADER_STAGE_COMPUTE),
            "wgsl rejects ddx in compute shader stage.");
    }

    {
        // --- SPIR-V native target ---
        ns_shader_target spv_target = ns_shader_target_from_str(ns_str_cstr("spirv"));
        ns_expect(spv_target == NS_SHADER_SPIRV && ns_str_equals(ns_shader_entry_name(spv_target, ns_str_cstr("vs_main")), ns_str_cstr("main")),
                  "spirv target resolves with main entry.");
        const char *spv_names[] = {
            "vs_main", "fs_main", "fs_shadow", "vs_scene", "fs_texture",
            "fs_mrt", "fs_depth", "fs_grad", "fs_grad_texture", "fs_grad_mask",
            "fs_discard", "cs_main", "cs_texture", "cs_buffer", "vs_buffer",
            "cs_buffer2", "cs_simd", "cs_dispatch"
        };
        const char *dump_dir = getenv("NS_SPIRV_DUMP_DIR");
        for (szt i = 0; i < sizeof(spv_names) / sizeof(spv_names[0]); ++i) {
            i32 fn_idx = ns_shader_test_fn(&vm, spv_names[i]);
            ns_expect(fn_idx >= 0, "spirv test entry exists.");
            ns_return_str spv = ns_shader_transpile(&vm, &ctx, fn_idx, NS_SHADER_SPIRV, NS_SHADER_STAGE_AUTO);
            ns_expect(!ns_return_is_error(spv), "spirv entry transpiles.");
            if (!ns_return_is_error(spv)) {
                char *z = malloc((szt)spv.r.len + 1);
                memcpy(z, spv.r.data, (szt)spv.r.len);
                z[spv.r.len] = '\0';
                u32 *words = ns_null;
                size_t wc = 0;
                ns_expect(ns_spirv_is_encoded(z) && ns_spirv_decode(z, &words, &wc), "spirv decodes cleanly.");
                ns_spirv_info info = {0};
                if (words) {
                    ns_expect(ns_spirv_reflect(words, wc, &info), "spirv reflects cleanly.");
                    if (strcmp(spv_names[i], "cs_dispatch") == 0) {
                        ns_bool found = false;
                        for (size_t at = 5; at < wc && words[at] >> 16; at += words[at] >> 16) {
                            if ((words[at] & 0xffff) == SPV_OP_SWITCH && (words[at] >> 16) == 19) found = true;
                        }
                        ns_expect(found, "dense integer match emits an eight-way OpSwitch.");
                    } else if (strcmp(spv_names[i], "cs_buffer") == 0) {
                        ns_expect(info.storage_slot_count >= 8u, "spirv reflects storage buffer slots.");
                    } else if (strcmp(spv_names[i], "fs_shadow") == 0) {
                        ns_expect((info.usage & NS_SPIRV_USE_SHADOW) != 0, "spirv reflects shadow map.");
                    } else if (strcmp(spv_names[i], "vs_scene") == 0) {
                        ns_expect((info.usage & NS_SPIRV_USE_SCENE) != 0, "spirv reflects scene uniforms.");
                    } else if (strcmp(spv_names[i], "fs_grad_mask") == 0) {
                        ns_expect((info.usage & (NS_SPIRV_USE_MASK_MAP | NS_SPIRV_USE_MASK_LINEAR)) ==
                                      (NS_SPIRV_USE_MASK_MAP | NS_SPIRV_USE_MASK_LINEAR),
                                  "spirv reflects linear mask map.");
                    }
                    if (dump_dir && dump_dir[0]) {
                        char path[512];
                        snprintf(path, sizeof(path), "%s/tst_%s.spv", dump_dir, spv_names[i]);
                        FILE *fp = fopen(path, "wb");
                        if (fp) {
                            (void)fwrite(words, 4, wc, fp);
                            fclose(fp);
                        }
                    }
                    free(words);
                }
                free(z);
                ns_array_free(spv.r.data);
            }
        }
    }

    ns_expect(ns_shader_eval_bool(
                  "use std\n"
                  "use shader\n"
                  "fn main() bool {\n"
                  "    let img = [f32](6 * 4 * 4)\n"
                  "    let dst = [f32](6 * 4 * 4)\n"
                  "    let cnt = [u32](2)\n"
                  "    assert shader_host_bind(img, dst, 6, 4)\n"
                  "    assert shader_host_buffer_u32(0, cnt)\n"
                  "    let w = shader_read_texture_width()\n"
                  "    let h = shader_read_texture_height()\n"
                  "    let a = shader_buffer_atomic_add_i32(0, 0, 3)\n"
                  "    let b = shader_buffer_atomic_add_i32(0, 0, 2)\n"
                  "    let e = exp2(log2(8.0d))\n"
                  "    shader_host_release()\n"
                  "    return w == 6 && h == 4 && a == 0 && b == 3 && cnt[0] == 5u && e > 7.99d && e < 8.01d\n"
                  "}\n"),
              "host executes shader_read_texture_width/height, shader_buffer_atomic_add_i32, log2, exp2.");

    return 0;
}
