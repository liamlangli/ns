#include "ns_test.h"
#include "ns_wgsl.h"

#include <stdlib.h>
#include <string.h>

static ns_bool has(ns_str s, const char *needle) {
    if (!s.data || s.len <= 0) return false;
    i32 nl = (i32)strlen(needle);
    if (nl <= 0 || nl > s.len) return false;
    for (i32 i = 0; i <= s.len - nl; ++i) {
        if (memcmp(s.data + i, needle, (szt)nl) == 0) return true;
    }
    return false;
}

static const char *wgsl_full_src =
    "struct ns_root_block { values: array<vec4<f32>, 256>, };\n"
    "@group(0) @binding(0) var ns_read_texture: texture_2d<f32>;\n"
    "@group(0) @binding(2) var<uniform> ns_root: ns_root_block;\n"
    "@group(0) @binding(7) var<storage, read> ns_storage_buffer_0: array<f32>;\n"
    "@group(0) @binding(8) var<storage, read_write> ns_storage_buffer_1: array<u32>;\n"
    "@group(0) @binding(9) var<storage, read_write> ns_storage_buffer_2: array<atomic<u32>>;\n"
    "var<workgroup> partial: array<vec3<f32>, 64>;\n"
    "fn r_f32(idx: u32) -> f32 { return ns_root.values[idx >> 2u][idx & 3u]; }\n"
    "fn nested_root(sample: u32) -> f32 { return r_f32(sample); }\n"
    "fn mip_offset(m: u32) -> u32 {\n"
    "  switch (m) {\n"
    "    case 0u: { return 0u; }\n"
    "    case 1u: { return 64u; }\n"
    "    default: { return 128u; }\n"
    "  }\n"
    "}\n"
    "fn push_one(grp: u32, v: f32) {\n"
    "  let slot = atomicAdd(&ns_storage_buffer_2[grp], 1u);\n"
    "  let bits = bitcast<u32>(v);\n"
    "  ns_storage_buffer_1[slot] = bits | 0xffffu;\n"
    "}\n"
    "@compute @workgroup_size(8, 8, 1)\n"
    "fn cs_sample(@builtin(global_invocation_id) gid: vec3<u32>,\n"
    "             @builtin(local_invocation_id) lid: vec3<u32>,\n"
    "             @builtin(local_invocation_index) lane: u32) {\n"
    "  var corners: array<vec3<f32>, 8>;\n"
    "  let sz = vec2<f32>(textureDimensions(ns_read_texture));\n"
    "  let px = textureLoad(ns_read_texture, vec2<i32>(0, 0), 0).rgb;\n"
    "  let line = nested_root(0u) + ns_storage_buffer_0[gid.x];\n"
    "  let s = select(0.0, 1.0, line > 0.0);\n"
    "  let sat = saturate(s);\n"
    "  corners[0] = vec3<f32>(sat) + px + vec3<f32>(sz, 1.0);\n"
    "  partial[lane] = corners[0];\n"
    "  for (var n = 32u; n > 0u; n >>= 1u) {\n"
    "    workgroupBarrier();\n"
    "    if (lane < n) { partial[lane] += partial[lane + n]; }\n"
    "  }\n"
    "  if (lid.x == 0u && lid.y == 0u) {\n"
    "    let off = mip_offset(1u);\n"
    "    push_one(off & 1u, mix(0.0, partial[0].x, 0.5));\n"
    "  }\n"
    "}\n";

static const char *wgsl_simple_64 =
    "struct ns_root_block { values: array<vec4<f32>, 256>, };\n"
    "@group(0) @binding(2) var<uniform> ns_root: ns_root_block;\n"
    "@group(0) @binding(7) var<storage, read_write> ns_storage_buffer_0: array<u32>;\n"
    "@compute @workgroup_size(64, 1, 1)\n"
    "fn cs_simple(@builtin(global_invocation_id) gid: vec3<u32>) {\n"
    "  var i: u32 = 0u;\n"
    "  while (i < 4u) {\n"
    "    ns_storage_buffer_0[gid.x + i] = i;\n"
    "    i = i + 1u;\n"
    "  }\n"
    "  loop { break; }\n"
    "}\n";

int main(void) {
    setenv("NS_REPL_RECOVER", "1", 1);
    ns_str src = ns_str_cstr(wgsl_full_src);
    ns_wgsl_options opts = {.ns_abi = true};

    // MSL
    ns_return_str msl = ns_wgsl_transpile(src, NS_SHADER_MSL, opts);
    ns_expect(!ns_return_is_error(msl), "wgsl -> msl succeeds");
    if (!ns_return_is_error(msl)) {
        ns_expect(has(msl.r, "#include <metal_stdlib>"), "msl header");
        ns_expect(has(msl.r, "// ns_workgroup_size(8, 8, 1)"), "msl workgroup marker");
        ns_expect(has(msl.r, "kernel void cs_sample("), "msl kernel signature");
        ns_expect(has(msl.r, "ns_root [[buffer(0)]]"), "msl root binding 0");
        ns_expect(has(msl.r, "ns_read_texture [[texture(0)]]"), "msl read texture binding 0");
        ns_expect(has(msl.r, "device const float* ns_storage_buffer_0 [[buffer(3)]]"), "msl storage 0 const buffer 3");
        ns_expect(has(msl.r, "device uint* ns_storage_buffer_1 [[buffer(4)]]"), "msl storage 1 buffer 4");
        ns_expect(has(msl.r, "device atomic_uint* ns_storage_buffer_2 [[buffer(5)]]"), "msl storage 2 atomic buffer 5");
        ns_expect(has(msl.r, "threadgroup float3 partial[64];"), "msl workgroup array inside kernel");
        ns_expect(has(msl.r, "atomic_fetch_add_explicit("), "msl atomicAdd lowering");
        ns_expect(has(msl.r, "as_type<uint>("), "msl bitcast lowering");
        ns_expect(has(msl.r, "threadgroup_barrier(mem_flags::mem_threadgroup)"), "msl workgroupBarrier");
        ns_expect(has(msl.r, "float3 corners[8] = {};"), "msl zero-init local array");
        ns_expect(has(msl.r, "ns_u_sample"), "msl reserved param escaped");
        ns_expect(has(msl.r, "ns_u_line"), "msl reserved local escaped");
        ns_expect(has(msl.r, "nested_root(") && has(msl.r, "ns_root)"), "msl transitive helper resource threading");
        ns_array_free(msl.r.data);
    }

    // GLSL
    ns_return_str glsl = ns_wgsl_transpile(src, NS_SHADER_GLSL_VULKAN, opts);
    ns_expect(!ns_return_is_error(glsl), "wgsl -> glsl succeeds");
    if (!ns_return_is_error(glsl)) {
        ns_expect(has(glsl.r, "#version 450"), "glsl version 450");
        ns_expect(has(glsl.r, "layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;"), "glsl local_size");
        ns_expect(has(glsl.r, "layout(set = 0, binding = 0, rgba16f) readonly uniform image2D ns_read_texture;"), "glsl image binding 0");
        ns_expect(has(glsl.r, "layout(set = 0, binding = 2, std140) uniform ns_root_ubo"), "glsl root binding 2");
        ns_expect(has(glsl.r, "layout(set = 0, binding = 8, std430) readonly buffer ns_storage_block_0"), "glsl ssbo 0 binding 8");
        ns_expect(has(glsl.r, "layout(set = 0, binding = 10, std430) buffer ns_storage_block_2"), "glsl ssbo 2 binding 10");
        ns_expect(has(glsl.r, "shared vec3 partial[64];"), "glsl shared array");
        ns_expect(has(glsl.r, "floatBitsToUint("), "glsl bitcast f32->u32");
        ns_expect(has(glsl.r, "imageLoad(ns_read_texture, ivec2("), "glsl imageLoad");
        ns_expect(has(glsl.r, "uvec2(imageSize(ns_read_texture))"), "glsl imageSize");
        ns_expect(has(glsl.r, "atomicAdd(ns_storage_buffer_2["), "glsl atomicAdd");
        ns_expect(has(glsl.r, "memoryBarrierShared(); barrier()"), "glsl barrier");
        ns_expect(has(glsl.r, "clamp("), "glsl saturate -> clamp");
        ns_array_free(glsl.r.data);
    }

    // GLSL workgroup normalization for non-local-work 64x1x1 shader
    ns_return_str glsl64 = ns_wgsl_transpile(ns_str_cstr(wgsl_simple_64), NS_SHADER_GLSL_VULKAN, opts);
    ns_expect(!ns_return_is_error(glsl64), "wgsl 64x1x1 -> glsl succeeds");
    if (!ns_return_is_error(glsl64)) {
        ns_expect(has(glsl64.r, "layout(local_size_x = 8, local_size_y = 1, local_size_z = 1) in;"), "glsl normalizes 64x1x1 -> 8x1x1");
        ns_expect(has(glsl64.r, "while ("), "glsl while loop");
        ns_array_free(glsl64.r.data);
    }

    // HLSL
    ns_return_str hlsl = ns_wgsl_transpile(src, NS_SHADER_HLSL, opts);
    ns_expect(!ns_return_is_error(hlsl), "wgsl -> hlsl succeeds");
    if (!ns_return_is_error(hlsl)) {
        ns_expect(has(hlsl.r, "Texture2D<float4> ns_read_texture : register(t0);"), "hlsl read texture t0");
        ns_expect(has(hlsl.r, "cbuffer RootConstants : register(b2)"), "hlsl RootConstants b2");
        ns_expect(has(hlsl.r, "RWByteAddressBuffer ns_storage_buffer_0 : register(u3);"), "hlsl ssbo 0 u3");
        ns_expect(has(hlsl.r, "RWByteAddressBuffer ns_storage_buffer_2 : register(u5);"), "hlsl ssbo 2 u5");
        ns_expect(has(hlsl.r, "groupshared float3 partial[64];"), "hlsl groupshared array");
        ns_expect(has(hlsl.r, "ns_storage_buffer_2.InterlockedAdd("), "hlsl InterlockedAdd hoisted");
        ns_expect(has(hlsl.r, "ns_storage_buffer_1.Store("), "hlsl ByteAddressBuffer Store");
        ns_expect(has(hlsl.r, "asfloat(ns_storage_buffer_0.Load("), "hlsl ByteAddressBuffer Load f32");
        ns_expect(has(hlsl.r, "((float3)("), "hlsl scalar-to-vector splat");
        ns_expect(has(hlsl.r, "{ (float3)0, (float3)0"), "hlsl braced array zero-init");
        ns_expect(has(hlsl.r, "lerp("), "hlsl mix -> lerp");
        ns_expect(has(hlsl.r, "asuint("), "hlsl bitcast u32 -> asuint");
        ns_expect(has(hlsl.r, "GroupMemoryBarrierWithGroupSync()"), "hlsl barrier");
        ns_expect(has(hlsl.r, "ns_wgsl_tex_dims_2d("), "hlsl textureDimensions helper");
        ns_expect(has(hlsl.r, "[numthreads(8, 8, 1)]"), "hlsl numthreads");
        ns_expect(has(hlsl.r, "void cs_sample("), "hlsl entry name");
        ns_array_free(hlsl.r.data);
    }

    // WGSL validation & error handling
    ns_return_str wgsl_ok = ns_wgsl_transpile(src, NS_SHADER_WGSL, opts);
    ns_expect(!ns_return_is_error(wgsl_ok), "wgsl -> wgsl validates");
    if (!ns_return_is_error(wgsl_ok)) ns_array_free(wgsl_ok.r.data);

    ns_return_str bad = ns_wgsl_transpile(ns_str_cstr("fn broken( {"), NS_SHADER_MSL, opts);
    ns_expect(ns_return_is_error(bad), "invalid wgsl returns error");

    ns_return_str miss = ns_wgsl_transpile(src, NS_SHADER_MSL, (ns_wgsl_options){.entry_point = ns_str_cstr("nope"), .ns_abi = true});
    ns_expect(ns_return_is_error(miss), "missing entry point returns error");

    return 0;
}
