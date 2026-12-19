#pragma once

#include "ns_shader.h"

// Transpile WGSL compute shader source into MSL, Vulkan GLSL 450, or HLSL
// (or validate WGSL when target == NS_SHADER_WGSL). The returned ns_str is
// heap-owned (dynamic); the caller frees it with ns_array_free(s.data).
typedef struct ns_wgsl_options {
    ns_str entry_point; // optional; empty selects the sole @compute entry
    i32 workgroup_x;    // 0 keeps the WGSL @workgroup_size
    i32 workgroup_y;
    i32 workgroup_z;
    ns_bool ns_abi;     // map ns_* resources to ns GPU backend bindings
} ns_wgsl_options;

ns_return_str ns_wgsl_transpile(ns_str wgsl_source, ns_shader_target target, ns_wgsl_options opts);
