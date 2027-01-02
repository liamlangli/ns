#include "ns_shader.h"
#include "ns_wgsl.h"
#include "ns_workgroup.h"
#include "ns_native_rt.h"
#include "ns_fp4.h"

ns_bool ns_shader_debug_enabled(void) {
    const char *flag = getenv("NS_FRAME_DEBUG");
    return flag && !strcmp(flag, "1");
}

ns_bool ns_shader_mesh_enabled(void) {
    const char *flag = getenv("NS_FRAME_MESH");
    return (flag && !strcmp(flag, "1")) || ns_shader_debug_enabled();
}

// ns fn -> shader source transcoder. The emitter walks the fn-body AST directly
// (like ns_ast_print.c) because shader source needs structured control flow;
// type facts come from the VM symbol table populated by ns_vm_parse. Only the
// shader subset of ns is accepted: scalars, simd vectors (float2/3/4 and mat4), user
// structs, arithmetic/logic, if/for/loop and calls to other user fns. Anything
// else produces a source-located error instead of silently emitting bad code.
//
// SIMD: float2/3/4 map to native vectors. Binary operators stay operators in
// the AST (`a + b`, `v * s`) and are emitted as native SIMD ops. Calls whose
// names are in ns_shader_builtins (dot, cross, normalize, length, mix, min,
// max, clamp, abs, ddx, ddy, ...) become the target's matching intrinsic rather than
// the host-side simd.ns body. Swizzles such as `.xyz` pass through as-is.

#define NS_SHADER_MAX_DEPTH 64
// Local arrays live in a shader's register/stack budget, so the length stays
// small enough that every backend can hold one.
#define NS_SHADER_MAX_ARRAY_LEN 256
#define NS_SHADER_STORAGE_BINDING_BASE 3
#define NS_SHADER_WGSL_STORAGE_BINDING_BASE 7
// GLSL has one binding namespace for every resource kind, so the mask map and
// the storage buffers move out of the way of the root block at binding 2. The
// Vulkan backend builds its descriptor set layout from these numbers.
#define NS_SHADER_GLSL_MASK_BINDING 4
#define NS_SHADER_GLSL_STORAGE_BINDING_BASE 8
// The root block a generated shader declares, in float4s. Metal takes the root
// as a pointer and reads whatever the program uploaded, so a Metal shader has
// never been bounded by a declared length. Every other backend declares the
// block as a fixed-size uniform array, and an index past its end is clamped to
// the last element rather than reported - a program whose root outgrew the
// declaration then reads a neighbouring word and draws with it. The declared
// block therefore covers the largest root any pass uploads: 256 float4s is 4 KB,
// well inside the 64 KB uniform binding every device guarantees, and the runtime
// pads a root allocation out to the same size so the binding stays valid.
#define NS_SHADER_ROOT_BLOCK_VEC4S 256
// The root words the CPU shader host holds for `shader_host_root`, which is the
// whole of that block rather than a smaller number of its own: a pass whose root
// outgrew sixteen words - which is every pass carrying a table - could be
// dispatched by a device but not run by the interpreter, so the half of it that
// reads a later word had no way to be tested without one. A shorter binding is
// still accepted and the words past its end read as zero.
#define NS_SHADER_ROOT_WORDS (NS_SHADER_ROOT_BLOCK_VEC4S * 4)

static char ns_shader_err[512];

typedef struct ns_shader_local {
    ns_str name;
    ns_type t;
    // Length of a fixed-capacity local array, 0 for every other binding.
    i32 array_len;
    ns_bool uniform, iterator;
} ns_shader_local;

// Resources a fn reaches through the stage intrinsics. GLSL and WGSL declare
// them at module scope, so any fn can name them; MSL binds them as entry-point
// parameters, and HLSL binds the invocation ids as entry semantics. A helper
// fn therefore receives what it (or anything it calls) uses as extra
// parameters, and its call sites pass them along.
enum ns_shader_use {
    NS_SHADER_USE_GLOBAL_ID = 1 << 0,
    NS_SHADER_USE_VERTEX_ID = 1 << 1,
    NS_SHADER_USE_WRITE_TEXTURE = 1 << 2,
    NS_SHADER_USE_READ_TEXTURE = 1 << 3,
    NS_SHADER_USE_ROOT = 1 << 4,
    NS_SHADER_USE_SHADOW_MAP = 1 << 5,
    NS_SHADER_USE_TEXTURE_MAP = 1 << 6,
    NS_SHADER_USE_MASK_MAP = 1 << 7,
    NS_SHADER_USE_SCENE_UNIFORMS = 1 << 8,
    NS_SHADER_USE_STORAGE_BUFFER = 1 << 9,
    NS_SHADER_USE_WRITE_TEXTURE_SECONDARY = 1 << 10,
    NS_SHADER_USE_INSTANCE_ID = 1 << 11,
    NS_SHADER_USE_LOCAL_ID = 1 << 12,
    NS_SHADER_USE_WORKGROUP_ID = 1 << 13,
    NS_SHADER_USE_SHARED = 1 << 14,
    NS_SHADER_USE_BARRIER = 1 << 15,
    NS_SHADER_USE_F16 = 1 << 16,
    NS_SHADER_USE_BF16 = 1 << 17,
    NS_SHADER_USE_FP4 = 1 << 18,
    NS_SHADER_USE_FP4_ENCODE = 1 << 19,
    NS_SHADER_USE_FP4_DECODE = 1 << 20,
    NS_SHADER_USE_SHADOW_MAP_ARRAY = 1 << 21,
    NS_SHADER_USE_TEXTURE_MAP_ARRAY = 1 << 22,
    NS_SHADER_USE_DERIVATIVE = 1 << 23,
    NS_SHADER_USE_F16_PAIR = 1 << 24,
    NS_SHADER_USE_GRID_YZ = 1 << 25,
    NS_SHADER_USE_WORKGROUP = NS_SHADER_USE_LOCAL_ID | NS_SHADER_USE_WORKGROUP_ID |
                             NS_SHADER_USE_SHARED | NS_SHADER_USE_BARRIER,
};

typedef struct ns_shader_resource_binding {
    u32 bit;
    const char *msl_param;  // null when MSL does not bind it per entry
    const char *hlsl_param; // null when HLSL declares it at module scope
    const char *name;
} ns_shader_resource_binding;

// Declaration order, shared by entry signatures, helper signatures and calls.
static const ns_shader_resource_binding ns_shader_resources[] = {
    {NS_SHADER_USE_GLOBAL_ID, "uint3 ns_global_id", "uint3 ns_global_id", "ns_global_id"},
    {NS_SHADER_USE_LOCAL_ID, "uint3 ns_local_id", "uint3 ns_local_id", "ns_local_id"},
    {NS_SHADER_USE_WORKGROUP_ID, "uint3 ns_workgroup_id", "uint3 ns_workgroup_id", "ns_workgroup_id"},
    {NS_SHADER_USE_SHARED, "threadgroup float* ns_shared_f32", ns_null, "ns_shared_f32"},
    {NS_SHADER_USE_VERTEX_ID, "uint ns_vertex_id", "uint ns_vertex_id", "ns_vertex_id"},
    {NS_SHADER_USE_INSTANCE_ID, "uint ns_instance_id", "uint ns_instance_id", "ns_instance_id"},
    {NS_SHADER_USE_WRITE_TEXTURE, "texture2d<float, access::write> ns_write_texture", ns_null, "ns_write_texture"},
    {NS_SHADER_USE_WRITE_TEXTURE_SECONDARY, "texture2d<float, access::write> ns_secondary_write_texture", ns_null, "ns_secondary_write_texture"},
    {NS_SHADER_USE_READ_TEXTURE, "texture2d<float, access::read> ns_read_texture", ns_null, "ns_read_texture"},
    {NS_SHADER_USE_ROOT, "constant float4* ns_root", ns_null, "ns_root"},
    {NS_SHADER_USE_SHADOW_MAP, "depth2d<float> ns_shadow_map", ns_null, "ns_shadow_map"},
    {NS_SHADER_USE_SHADOW_MAP_ARRAY, "depth2d_array<float> ns_shadow_map", ns_null, "ns_shadow_map"},
    {NS_SHADER_USE_TEXTURE_MAP, "texture2d<float> ns_texture_map", ns_null, "ns_texture_map"},
    {NS_SHADER_USE_TEXTURE_MAP_ARRAY, "texture2d_array<float> ns_texture_map", ns_null, "ns_texture_map"},
    {NS_SHADER_USE_MASK_MAP, "texture2d<float> ns_mask_map", ns_null, "ns_mask_map"},
    {NS_SHADER_USE_SCENE_UNIFORMS, "constant ns_scene_uniforms& ns_uniforms", ns_null, "ns_uniforms"},
};

// Per-fn record of the resources it and its callees reach.
typedef struct ns_shader_fn_use {
    i32 fn_index;
    i32 max_calls; // longest path from this function to a leaf, in call edges
    u32 mask;
    i32 *storage_buffers;
} ns_shader_fn_use;

typedef struct ns_shader_emit {
    ns_vm *vm;
    ns_ast_ctx *ctx;
    ns_shader_target target;
    ns_bool control_only;
    ns_bool glsl_es;

    ns_str out; // final shader source
    ns_str pre; // hoisted lines (struct-literal temps) for the current statement
    i32 indent;
    i32 tmp_id;
    i32 branches;

    i32 *structs;  // user struct symbol indices, dependency order
    i32 *fns;      // helper fn symbol indices, callees first
    i32 *fn_visit; // fn DFS stack for recursion detection
    i32 max_calls; // longest callee path seen in the current function
    ns_shader_fn_use *fn_uses; // resources each collected fn reaches

    ns_shader_entry_desc *entries;

    i32 *vs_inputs; // struct symbol indices used as vertex input
    i32 *stage_ios; // struct symbol indices used as stage io (vs out == fs in)

    ns_shader_local *locals;
    ns_str *assigned_names;
    ns_bool collecting_assignments;
    ns_bool record_vertex;
    ns_symbol *debug_entry;
    ns_bool debug_compute;
    ns_str debug_map;
    i32 debug_words, debug_steps, debug_loop_line;
    ns_bool uses_shadow_map;
    ns_bool uses_shadow_map_array;
    ns_bool uses_texture_map;
    ns_bool uses_texture_sample;
    ns_bool uses_texture_sample_lod;
    ns_bool uses_texture_size;
    ns_bool uses_texture_grad;
    ns_bool uses_texture_sample_nearest;
    ns_bool uses_texture_fetch_mip;
    ns_bool uses_texture_map_array;
    ns_bool uses_mask_map;
    ns_bool uses_mask_sample;
    ns_bool uses_mask_lod;
    ns_bool uses_mask_grad;
    ns_bool uses_scene_uniforms;
    u32 compute_use;
    ns_bool uses_global_id;
    ns_bool uses_vertex_id;
    ns_bool uses_instance_id;
    ns_bool uses_root;
    ns_bool uses_root_dynamic;
    ns_bool uses_read_texture;
    ns_bool uses_read_texture_dims;
    ns_bool uses_write_texture;
    ns_bool uses_write_texture_secondary;
    i32 *storage_buffers;
    // Storage buffer indices some fn in the program stores to. A buffer absent
    // from this list is declared read-only, which every backend wants: MSL warns
    // about a writable resource in a non-void vertex fn, and WGSL forbids a
    // read_write storage buffer in a vertex stage outright. The set is
    // program-wide, not per fn, so the type of `ns_storage_buffer_<n>` stays the
    // same in an entry, in a helper's parameter list and at its call sites.
    i32 *storage_writes;
    i32 *storage_atomics;
} ns_shader_emit;

#define ns_shader_try(x)                                                                                                                             \
    do {                                                                                                                                             \
        ns_return_void _r = (x);                                                                                                                     \
        if (ns_return_is_error(_r)) return _r;                                                                                                       \
    } while (0)

#define ns_shader_loc(e, n) ns_ast_state_loc((e)->ctx, (n)->state)

static ns_return_void ns_shader_emit_expr(ns_shader_emit *e, i32 i, ns_str *dst);
static ns_return_void ns_shader_emit_delimited_expr(ns_shader_emit *e, i32 i, ns_str *dst);
static ns_return_void ns_shader_emit_stmt(ns_shader_emit *e, i32 i);
static ns_return_void ns_shader_collect_stmt(ns_shader_emit *e, i32 i, i32 depth);
static ns_bool ns_shader_name_assigned(ns_shader_emit *e, ns_str name);
static void ns_shader_collect_fn_mutations(ns_shader_emit *e, i32 body);

// ---------------------------------------------------------------------------
// small string helpers
// ---------------------------------------------------------------------------
static void ns_shader_cstr(ns_str *dst, const char *s) { ns_str_append_len(dst, (const i8 *)s, (i32)strlen(s)); }
static void ns_shader_str(ns_str *dst, ns_str s) { ns_str_append_len(dst, s.data, s.len); }
static void ns_shader_i32(ns_str *dst, i32 n) { ns_str_append_i32(dst, n); }
static void ns_shader_pad(ns_str *dst, i32 indent) {
    for (i32 i = 0; i < indent; ++i) ns_shader_cstr(dst, "    ");
}

static ns_bool ns_shader_ident_char(i8 c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

static ns_bool ns_shader_wgsl_reserved(ns_str token) {
    static const char *words[] = {
        "NULL", "Self", "abstract", "active", "alignas", "alignof", "asm", "asm_fragment", "async", "attribute", "auto", "await",
        "become", "bf16", "binding_array", "cast", "catch", "class", "co_await", "co_return", "co_yield", "coherent", "column_major",
        "common", "compile", "compile_fragment", "concept", "const_cast", "consteval", "constexpr", "constinit", "crate", "debug", "decltype",
        "delete", "demote", "demote_to_helper", "do", "dynamic_cast", "enum", "explicit", "export", "extends", "extern", "external", "f16",
        "f64", "fallthrough", "filter", "final", "finally", "friend", "from", "fxgroup", "get", "goto", "groupshared", "handle", "highp",
        "i8", "i16", "i64", "impl", "implements", "import", "inline", "instanceof", "interface", "layout", "lowp", "macro", "macro_rules",
        "mat", "match", "mediump", "meta", "mod", "module", "move", "mut", "mutable", "namespace", "new", "nil", "noexport", "noexcept",
        "noinline", "nointerpolation", "noperspective", "null", "nullptr", "of", "operator", "package", "packoffset", "partition", "pass", "patch",
        "pixelfragment", "precise", "precision", "premerge", "priv", "protected", "pub", "public", "readonly", "ref", "regardless", "register",
        "reinterpret_cast", "require", "resource", "restrict", "self", "set", "shared", "sizeof", "smooth", "snorm", "static", "static_assert",
        "static_cast", "std", "subroutine", "super", "target", "template", "this", "thread_local", "throw", "trait", "try", "type", "typedef",
        "typeid", "typename", "typeof", "u8", "u16", "u64", "union", "unless", "unorm", "unsafe", "unsized", "use", "using", "varying",
        "vec", "virtual", "void", "volatile", "wgsl", "where", "with", "writeonly", "yield",
    };
    for (szt i = 0; i < sizeof(words) / sizeof(words[0]); ++i) {
        if (ns_str_equals(token, ns_str_cstr(words[i]))) return true;
    }
    return false;
}

// GLSL reserves words the WGSL list does not, and ns code uses some of them
// (`patch`, `sample`). Only words the emitter itself never writes belong here:
// `readonly`, `writeonly`, `layout`, `buffer` and the built-in type names are
// emitted as GLSL syntax and must survive the pass untouched.
static ns_bool ns_shader_glsl_reserved(ns_str token) {
    static const char *words[] = {
        "active", "attribute", "atomic_uint", "cast", "centroid", "class", "coherent",
        "column_major", "common", "dvec2", "dvec3", "dvec4", "double", "early_fragment_tests",
        "enum", "extern", "external", "f16vec2", "f16vec3", "f16vec4", "filter", "fixed",
        "fvec2", "fvec3", "fvec4", "goto", "half", "highp", "hvec2", "hvec3", "hvec4",
        "i16vec2", "i16vec3", "i16vec4", "inline", "input", "interface", "invariant", "long",
        "lowp", "lvec2", "lvec3", "lvec4", "mediump", "namespace", "noinline",
        "noperspective", "output", "packed", "partition", "patch", "precise", "precision",
        "public", "resource", "restrict", "row_major", "sample", "sampler3DRect", "short",
        "sizeof", "static", "subroutine", "superp", "template", "this", "typedef", "u16vec2",
        "u16vec3", "u16vec4", "union", "unsigned", "using", "varying", "volatile",
    };
    for (szt i = 0; i < sizeof(words) / sizeof(words[0]); ++i) {
        if (ns_str_equals(token, ns_str_cstr(words[i]))) return true;
    }
    return false;
}

// Nanoscript deliberately permits several names which WGSL and GLSL reserve
// for future language features. Prefix only whole reserved identifiers after
// emission so declarations and all their references stay in sync.
static ns_str ns_shader_escape_identifiers(ns_str source, ns_bool (*reserved)(ns_str)) {
    ns_str out = {.data = ns_null, .len = 0, .dynamic = true};
    for (i32 i = 0; i < source.len;) {
        i8 c = source.data[i];
        if (c == '/' && i + 1 < source.len && source.data[i + 1] == '/') {
            // Preserve compiler annotations and optional device variants.
            i32 start = i;
            while (i < source.len && source.data[i] != '\n') ++i;
            ns_str_append_len(&out, source.data + start, i - start);
            continue;
        }
        if (!ns_shader_ident_char(c) || (c >= '0' && c <= '9')) {
            ns_str_append_len(&out, source.data + i, 1);
            i++;
            continue;
        }
        i32 end = i + 1;
        while (end < source.len && ns_shader_ident_char(source.data[end])) end++;
        ns_str token = ns_str_range(source.data + i, end - i);
        if (reserved(token)) ns_shader_cstr(&out, "ns_");
        ns_shader_str(&out, token);
        i = end;
    }
    ns_array_free(source.data);
    return out;
}

static ns_str ns_shader_escape_wgsl_identifiers(ns_str source) {
    return ns_shader_escape_identifiers(source, ns_shader_wgsl_reserved);
}

static ns_str ns_shader_escape_glsl_identifiers(ns_str source) {
    return ns_shader_escape_identifiers(source, ns_shader_glsl_reserved);
}

#define NS_SHADER_HLSL_ESCAPE_PREFIX "ns_hlsl_"

static ns_bool ns_shader_str_iequals(ns_str a, const char *b) {
    i32 len = (i32)strlen(b);
    if (a.len != len) return false;
    for (i32 i = 0; i < len; ++i) {
        char ca = a.data[i];
        char cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb + ('a' - 'A'));
        if (ca != cb) return false;
    }
    return true;
}

static ns_bool ns_shader_hlsl_is_vec_or_mat(ns_str token) {
    static const struct {
        const char *name;
        ns_bool case_insensitive;
    } bases[] = {
        {"bool", true},
        {"int", true},
        {"half", true},
        {"float", true},
        {"double", true},
        {"dword", true},
        {"uint", false},
        {"min16float", false},
        {"min10float", false},
        {"min16int", false},
        {"min12int", false},
        {"min16uint", false},
    };
    for (szt i = 0; i < sizeof(bases) / sizeof(bases[0]); ++i) {
        i32 blen = (i32)strlen(bases[i].name);
        if (token.len != blen + 1 && token.len != blen + 3) continue;
        ns_str prefix = ns_str_range(token.data, blen);
        ns_bool match = bases[i].case_insensitive
            ? ns_shader_str_iequals(prefix, bases[i].name)
            : ns_str_equals(prefix, ns_str_cstr(bases[i].name));
        if (!match) continue;
        i8 d0 = token.data[blen];
        if (d0 < '1' || d0 > '4') continue;
        if (token.len == blen + 1) return true;
        i8 x = token.data[blen + 1];
        i8 d1 = token.data[blen + 2];
        if ((x == 'x' || (bases[i].case_insensitive && x == 'X')) && d1 >= '1' && d1 > '0' && d1 <= '4') {
            return true;
        }
    }
    return false;
}

static ns_bool ns_shader_hlsl_reserved(ns_str token) {
    if (ns_shader_hlsl_is_vec_or_mat(token)) return true;

    // Legacy FXC treats a subset of HLSL keywords case-insensitively.
    static const char *ci_words[] = {
        "asm", "asm_fragment", "bool", "compile", "compile_fragment", "const", "decl", "do", "double",
        "dword", "else", "extern", "false", "float", "for", "half", "if", "in", "inline", "inout",
        "int", "matrix", "out", "pass", "pixelfragment", "pixelshader", "return", "sampler",
        "sampler1d", "sampler2d", "sampler3d", "samplercube", "sampler_state", "shared",
        "stateblock", "stateblock_state", "static", "string", "struct", "technique", "texture",
        "texture1d", "texture2d", "texture3d", "texturecube", "true", "typedef", "uniform",
        "vector", "vertexfragment", "vertexshader", "void", "volatile", "while",
    };
    for (szt i = 0; i < sizeof(ci_words) / sizeof(ci_words[0]); ++i) {
        if (ns_shader_str_iequals(token, ci_words[i])) return true;
    }

    // Case-sensitive HLSL keywords, primitive/patch/stream types, object types,
    // C/C++ reserved keywords, and intrinsics emitted by ns_shader.c.
    static const char *words[] = {
        "AppendStructuredBuffer", "BlendState", "Buffer", "ByteAddressBuffer", "CompileShader",
        "ComputeShader", "ConsumeStructuredBuffer", "DepthStencilState", "DepthStencilView",
        "DomainShader", "GeometryShader", "GroupMemoryBarrierWithGroupSync", "HullShader",
        "InputPatch", "LineStream", "NULL", "OutputPatch", "PixelShader", "PointStream",
        "RWBuffer", "RWByteAddressBuffer", "RWStructuredBuffer", "RWTexture1D", "RWTexture1DArray",
        "RWTexture2D", "RWTexture2DArray", "RWTexture3D", "RasterizerOrderedBuffer",
        "RasterizerOrderedByteAddressBuffer", "RasterizerOrderedStructuredBuffer",
        "RasterizerOrderedTexture1D", "RasterizerOrderedTexture1DArray",
        "RasterizerOrderedTexture2D", "RasterizerOrderedTexture2DArray",
        "RasterizerOrderedTexture3D", "RasterizerState", "RenderTargetView",
        "SamplerComparisonState", "SamplerState", "StructuredBuffer", "Texture1D",
        "Texture1DArray", "Texture2D", "Texture2DArray", "Texture2DMS", "Texture2DMSArray",
        "Texture3D", "TextureCube", "TextureCubeArray", "TriangleStream", "VertexShader",
        "abs", "alignas", "alignof", "asfloat", "asint", "asuint", "atan2", "auto", "break",
        "case", "cast", "catch", "cbuffer", "ceil", "centroid", "char", "clamp", "class", "clip",
        "column_major", "const_cast", "constexpr", "continue", "cos", "cross", "ddx", "ddy",
        "decltype", "default", "delete", "discard", "distance", "dot", "dst", "dynamic_cast",
        "enum", "exp", "exp2", "explicit", "export", "f16tof32", "final", "floor", "frac",
        "friend", "fxgroup", "globallycoherent", "goto", "groupshared", "interface", "length",
        "lerp", "line", "lineadj", "linear", "lit", "log", "log2", "long", "mad", "max", "min",
        "min10float", "min12int", "min16float", "min16int", "min16uint", "mul", "mutable",
        "namespace", "new", "noexcept", "noinline", "nointerpolation", "noperspective",
        "normalize", "nullptr", "operator", "packoffset", "patch", "point", "pow", "precise",
        "private", "protected", "public", "rcp", "register", "reinterpret_cast", "restrict",
        "row_major", "rsqrt", "sample", "sampler1D", "sampler2D", "sampler3D", "samplerCUBE",
        "saturate", "short", "signed", "sin", "sizeof", "snorm", "sqrt", "static_assert",
        "static_cast", "switch", "tan", "tbuffer", "technique10", "technique11", "template",
        "texture1D", "texture2D", "texture3D", "textureCUBE", "this", "thread_local", "throw",
        "triangle", "triangleadj", "try", "typeid", "typename", "uint", "union", "unorm",
        "unsigned", "using", "virtual",
    };
    for (szt i = 0; i < sizeof(words) / sizeof(words[0]); ++i) {
        if (ns_str_equals(token, ns_str_cstr(words[i]))) return true;
    }
    return false;
}

#define NS_SHADER_MSL_ESCAPE_PREFIX "ns_msl_"

static ns_bool ns_shader_msl_is_vec_or_mat(ns_str token) {
    static const char *vec_bases[] = {
        "bool", "char", "uchar", "short", "ushort", "int", "uint",
        "long", "ulong", "half", "float",
    };
    ns_str body = token;
    if (ns_str_starts_with(body, ns_str_cstr("packed_"))) {
        body = ns_str_range(body.data + 7, body.len - 7);
    }
    for (szt i = 0; i < sizeof(vec_bases) / sizeof(vec_bases[0]); ++i) {
        i32 blen = (i32)strlen(vec_bases[i]);
        if (body.len != blen + 1 && body.len != blen + 3) continue;
        ns_str prefix = ns_str_range(body.data, blen);
        if (!ns_str_equals(prefix, ns_str_cstr(vec_bases[i]))) continue;
        i8 d0 = body.data[blen];
        if (d0 < '2' || d0 > '4') continue;
        if (body.len == blen + 1) return true;
        if (body.len == blen + 3 && body.data[blen + 1] == 'x' &&
            body.data[blen + 2] >= '2' && body.data[blen + 2] <= '4' &&
            (ns_str_equals(prefix, ns_str_cstr("half")) || ns_str_equals(prefix, ns_str_cstr("float")))) {
            return true;
        }
    }
    return false;
}

static ns_bool ns_shader_msl_reserved(ns_str token) {
    if (ns_shader_msl_is_vec_or_mat(token)) return true;

    static const char *words[] = {
        /* MSL stage, address-space, scalar, and built-in object keywords */
        "vertex", "fragment", "kernel", "device", "constant", "thread",
        "threadgroup", "threadgroup_imageblock", "ray_data", "object_data",
        "half", "bfloat", "uchar", "ushort", "uint", "ulong",
        "size_t", "ptrdiff_t", "intptr_t", "uintptr_t",
        "sampler", "texture1d", "texture2d", "texture3d", "texturecube",
        "depth2d", "metal", "quad", "winding", "saturate",
        /* C++14 reserved keywords inherited by MSL */
        "alignas", "alignof", "and", "and_eq", "asm", "auto", "bitand", "bitor",
        "bool", "break", "case", "catch", "char", "char16_t", "char32_t",
        "class", "compl", "const", "constexpr", "const_cast", "continue",
        "decltype", "default", "delete", "do", "double", "dynamic_cast", "else",
        "enum", "explicit", "export", "extern", "false", "float", "for",
        "friend", "goto", "if", "inline", "int", "long", "mutable", "namespace",
        "new", "noexcept", "not", "not_eq", "nullptr", "operator", "or",
        "or_eq", "private", "protected", "public", "register",
        "reinterpret_cast", "return", "short", "signed", "sizeof", "static",
        "static_assert", "static_cast", "struct", "switch", "template", "this",
        "thread_local", "throw", "true", "try", "typedef", "typeid", "typename",
        "union", "unsigned", "using", "virtual", "void", "volatile", "wchar_t",
        "while", "xor", "xor_eq",
    };
    for (szt i = 0; i < sizeof(words) / sizeof(words[0]); ++i) {
        if (ns_str_equals(token, ns_str_cstr(words[i]))) return true;
    }
    return false;
}

// Emit a user-defined identifier, escaping HLSL and MSL reserved words and
// colliding prefix names injectively at emission time so target syntax emitted
// by ns_shader.c is never rewritten.
static void ns_shader_emit_ident(ns_shader_emit *e, ns_str *dst, ns_str name) {
    if (e->target == NS_SHADER_HLSL &&
        (ns_shader_hlsl_reserved(name) || ns_str_starts_with(name, ns_str_cstr(NS_SHADER_HLSL_ESCAPE_PREFIX)))) {
        ns_shader_cstr(dst, NS_SHADER_HLSL_ESCAPE_PREFIX);
    } else if (e->target == NS_SHADER_MSL &&
               (ns_shader_msl_reserved(name) || ns_str_starts_with(name, ns_str_cstr(NS_SHADER_MSL_ESCAPE_PREFIX)) ||
                (ns_str_starts_with(name, ns_str_cstr("ns_frame_")) && ns_shader_mesh_enabled()))) {
        ns_shader_cstr(dst, NS_SHADER_MSL_ESCAPE_PREFIX);
    }
    ns_shader_str(dst, name);
}

static ns_str ns_shader_literal_body(ns_token_t t) {
    i32 suffix_len = 0;
    switch (t.suffix) {
    case NS_NUM_SUFFIX_U8:
    case NS_NUM_SUFFIX_U16:
    case NS_NUM_SUFFIX_U64:
    case NS_NUM_SUFFIX_BF16: suffix_len = 2; break;
    case NS_NUM_SUFFIX_I8:
    case NS_NUM_SUFFIX_I16:
    case NS_NUM_SUFFIX_U32:
    case NS_NUM_SUFFIX_I64:
    case NS_NUM_SUFFIX_F64:
    case NS_NUM_SUFFIX_F16: suffix_len = 1; break;
    default: break;
    }
    if (suffix_len <= 0 || t.val.len < suffix_len) return t.val;
    return ns_str_range(t.val.data, t.val.len - suffix_len);
}

static const char *ns_shader_half_type(ns_shader_target target) {
    if (target == NS_SHADER_WGSL) return "f32";
    return target == NS_SHADER_GLSL_VULKAN ? "float16_t" : "half";
}

static ns_bool ns_shader_index_in(i32 *arr, i32 v) {
    for (i32 i = 0, l = (i32)ns_array_length(arr); i < l; ++i) {
        if (arr[i] == v) return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// target / stage naming
// ---------------------------------------------------------------------------
ns_shader_target ns_shader_target_from_str(ns_str s) {
    if (ns_str_equals(s, ns_str_cstr("msl")) || ns_str_equals(s, ns_str_cstr("metal"))) return NS_SHADER_MSL;
    if (ns_str_equals(s, ns_str_cstr("spirv"))) return NS_SHADER_SPIRV;
    if (ns_str_equals(s, ns_str_cstr("glsl")) || ns_str_equals(s, ns_str_cstr("vulkan"))) return NS_SHADER_GLSL_VULKAN;
    if (ns_str_equals(s, ns_str_cstr("hlsl")) || ns_str_equals(s, ns_str_cstr("dx12")) || ns_str_equals(s, ns_str_cstr("dxil"))) return NS_SHADER_HLSL;
    if (ns_str_equals(s, ns_str_cstr("wgsl")) || ns_str_equals(s, ns_str_cstr("webgpu"))) return NS_SHADER_WGSL;
    if (ns_str_equals(s, ns_str_cstr("gles"))) return NS_SHADER_GLSL_ES;
    return NS_SHADER_TARGET_UNKNOWN;
}

ns_str ns_shader_target_name(ns_shader_target t) {
    switch (t) {
    case NS_SHADER_MSL: return ns_str_cstr("msl");
    case NS_SHADER_GLSL_VULKAN: return ns_str_cstr("glsl");
    case NS_SHADER_HLSL: return ns_str_cstr("hlsl");
    case NS_SHADER_WGSL: return ns_str_cstr("wgsl");
    case NS_SHADER_GLSL_ES: return ns_str_cstr("gles");
    case NS_SHADER_SPIRV: return ns_str_cstr("spirv");
    default: return ns_str_cstr("unknown");
    }
}

ns_str ns_shader_entry_name(ns_shader_target t, ns_str fn_name) {
    // GLSL and SPIR-V entry points are always the generated `main` wrapper.
    if (t == NS_SHADER_GLSL_VULKAN || t == NS_SHADER_GLSL_ES || t == NS_SHADER_SPIRV) return ns_str_cstr("main");
    return fn_name;
}

u64 ns_shader_source_hash(ns_str source) {
    // FNV-1a 64, matching the content hash `ns build` stamps its inputs with.
    u64 hash = 14695981039346656037ull;
    for (i32 i = 0; i < source.len; ++i) {
        hash ^= (u64)(u8)source.data[i];
        hash *= 1099511628211ull;
    }
    return hash;
}

// ---------------------------------------------------------------------------
// symbol helpers
// ---------------------------------------------------------------------------
static ns_bool ns_shader_is_main_tu(ns_symbol *s) { return s->lib.len == 0 || ns_str_equals(s->lib, ns_str_cstr("main")); }

// Node indices are relative to the translation unit that parsed them, so a
// transpiled fn and every fn it calls must live in the unit being walked.
// That unit is the caller's file for an application shader and the module's
// own file for a shader shipped by a `use`d module.
static ns_bool ns_shader_in_unit(ns_ast_ctx *ctx, ns_symbol *s) {
    return s->fn.ctx == ns_null || s->fn.ctx == ctx;
}

// A helper fn may come from another unit, such as a `use`d module (simd's
// reverse-Z helpers). Its AST indices only mean something in the context it
// was parsed in, so it is collected and emitted there; callees it names
// resolve in that unit first. Returns the context to restore.
static ns_ast_ctx *ns_shader_enter_unit(ns_shader_emit *e, ns_symbol *s) {
    ns_ast_ctx *outer = e->ctx;
    if (s->fn.ctx) e->ctx = s->fn.ctx;
    return outer;
}

// float2/3/4 -> component count, mat4 -> 16, otherwise 0.
static i32 ns_shader_simd_dim(ns_str name) {
    if (ns_str_equals(name, ns_str_cstr("float2"))) return 2;
    if (ns_str_equals(name, ns_str_cstr("float3"))) return 3;
    if (ns_str_equals(name, ns_str_cstr("float4"))) return 4;
    if (ns_str_equals(name, ns_str_cstr("mat4"))) return 16;
    return 0;
}

static ns_bool ns_shader_is_simd(ns_symbol *s) {
    return s->type == NS_SYMBOL_STRUCT && ns_str_equals(s->lib, ns_str_cstr("simd")) && ns_shader_simd_dim(s->name) != 0;
}

static const char *ns_shader_simd_name(ns_shader_target target, i32 dim) {
    if (target == NS_SHADER_WGSL) {
        switch (dim) {
        case 2: return "vec2<f32>";
        case 3: return "vec3<f32>";
        case 4: return "vec4<f32>";
        case 16: return "mat4x4<f32>";
        default: return "f32";
        }
    }
    switch (dim) {
    case 2: return target == NS_SHADER_GLSL_VULKAN ? "vec2" : "float2";
    case 3: return target == NS_SHADER_GLSL_VULKAN ? "vec3" : "float3";
    case 4: return target == NS_SHADER_GLSL_VULKAN ? "vec4" : "float4";
    case 16: return target == NS_SHADER_GLSL_VULKAN ? "mat4" : "float4x4";
    default: return "float";
    }
}

// Global symbol lookup that skips the eval symbol stack (a runtime transpile
// happens inside an active call, whose locals must not shadow type names).
// Prefers a main-TU match so user symbols win over same-named lib symbols.
static ns_symbol *ns_shader_find_global(ns_vm *vm, ns_str name) {
    for (i32 i = 0, l = (i32)ns_array_length(vm->symbols); i < l; ++i) {
        if (ns_str_equals(vm->symbols[i].name, name) && ns_shader_is_main_tu(&vm->symbols[i])) return &vm->symbols[i];
    }
    for (i32 i = 0, l = (i32)ns_array_length(vm->symbols); i < l; ++i) {
        if (ns_str_equals(vm->symbols[i].name, name)) return &vm->symbols[i];
    }
    return ns_null;
}

// Callee lookup. The unit being collected or emitted (ns_shader_enter_unit)
// wins over a same-named fn anywhere else.
static ns_symbol *ns_shader_find_fn(ns_vm *vm, ns_ast_ctx *ctx, ns_str name) {
    for (i32 i = 0, l = (i32)ns_array_length(vm->symbols); i < l; ++i) {
        ns_symbol *s = &vm->symbols[i];
        if (s->type == NS_SYMBOL_FN && s->fn.ctx == ctx && ns_str_equals(s->name, name)) return s;
    }
    return ns_shader_find_global(vm, name);
}

// Resolve a struct name (or a type alias of one, e.g. quatf) to its struct
// symbol index in vm->symbols, or -1.
static i32 ns_shader_struct_index(ns_vm *vm, ns_str name) {
    ns_symbol *s = ns_shader_find_global(vm, name);
    if (!s) return -1;
    if (s->type == NS_SYMBOL_TYPE && ns_type_is(s->val.t, NS_TYPE_STRUCT)) return (i32)ns_type_index(s->val.t);
    if (s->type == NS_SYMBOL_STRUCT) return (i32)(s - vm->symbols);
    return -1;
}

static ns_bool ns_shader_flat_io(ns_vm *vm, ns_type t) {
    ns_type ft = ns_enum_underlying_type(vm, t);
    return ns_type_is(ft, NS_TYPE_I8) || ns_type_is(ft, NS_TYPE_I16) || ns_type_is(ft, NS_TYPE_I32) ||
           ns_type_is(ft, NS_TYPE_U8) || ns_type_is(ft, NS_TYPE_U16) || ns_type_is(ft, NS_TYPE_U32) ||
           ns_type_is(ft, NS_TYPE_FP4);
}

// The stage-io position field: `position: float4`.
static ns_bool ns_shader_is_position_field(ns_vm *vm, ns_struct_field *f) {
    if (!ns_str_equals(f->name, ns_str_cstr("position"))) return false;
    if (!ns_type_is(f->t, NS_TYPE_STRUCT)) return false;
    ns_symbol *s = &vm->symbols[ns_type_index(f->t)];
    return ns_shader_is_simd(s) && ns_shader_simd_dim(s->name) == 4;
}

// ---------------------------------------------------------------------------
// type naming
// ---------------------------------------------------------------------------
static ns_return_void ns_shader_type_name(ns_shader_emit *e, ns_type t, ns_str *dst, ns_code_loc loc) {
    t = ns_enum_underlying_type(e->vm, t);
    if (ns_type_is_ref(t)) return ns_return_error(void, loc, NS_ERR_EVAL, "shader: ref types are not supported in shader fns.");
    if (ns_type_is_array(t)) return ns_return_error(void, loc, NS_ERR_EVAL, "shader: array types are not supported in shader fns.");
    switch (t.type) {
    case NS_TYPE_FP4: ns_shader_cstr(dst, e->target == NS_SHADER_WGSL ? "u32" : "uint"); break;
    case NS_TYPE_F32:
    case NS_TYPE_F64: ns_shader_cstr(dst, e->target == NS_SHADER_WGSL ? "f32" : "float"); break; // f64 demoted: shaders are f32
    case NS_TYPE_I8:
    case NS_TYPE_I16:
    case NS_TYPE_I32: ns_shader_cstr(dst, e->target == NS_SHADER_WGSL ? "i32" : "int"); break;
    case NS_TYPE_U8:
    case NS_TYPE_U16:
    case NS_TYPE_U32: ns_shader_cstr(dst, e->target == NS_SHADER_WGSL ? "u32" : "uint"); break;
    case NS_TYPE_BOOL: ns_shader_cstr(dst, "bool"); break;
    case NS_TYPE_VOID: ns_shader_cstr(dst, "void"); break;
    case NS_TYPE_STRUCT: {
        ns_symbol *s = &e->vm->symbols[ns_type_index(t)];
        if (ns_shader_is_simd(s)) {
            ns_shader_cstr(dst, ns_shader_simd_name(e->target, ns_shader_simd_dim(s->name)));
        } else {
            ns_shader_emit_ident(e, dst, s->name);
        }
    } break;
    default:
        return ns_return_error(void, loc, NS_ERR_EVAL, "shader: unsupported type in shader fn (str, containers, fn and 64-bit ints are not allowed).");
    }
    return ns_return_ok_void;
}

static ns_return_void ns_shader_zero_value(ns_shader_emit *e, ns_type t, ns_str *dst, ns_code_loc loc) {
    t = ns_enum_underlying_type(e->vm, t);
    switch (t.type) {
    case NS_TYPE_F32:
    case NS_TYPE_F64: ns_shader_cstr(dst, "0.0"); break;
    case NS_TYPE_I8:
    case NS_TYPE_I16:
    case NS_TYPE_I32:
    case NS_TYPE_U8:
    case NS_TYPE_U16:
    case NS_TYPE_U32: ns_shader_cstr(dst, "0"); break;
    case NS_TYPE_FP4: ns_shader_cstr(dst, "0u"); break;
    case NS_TYPE_BOOL: ns_shader_cstr(dst, "false"); break;
    case NS_TYPE_STRUCT: {
        ns_symbol *s = &e->vm->symbols[ns_type_index(t)];
        i32 dim = ns_shader_is_simd(s) ? ns_shader_simd_dim(s->name) : 0;
        if (dim < 2 || dim > 4) return ns_return_error(void, loc, NS_ERR_EVAL, "shader: struct field must be explicitly initialized.");
        ns_shader_cstr(dst, ns_shader_simd_name(e->target, dim));
        ns_shader_cstr(dst, "(");
        for (i32 c = 0; c < dim; ++c) ns_shader_cstr(dst, c == 0 ? "0.0" : ", 0.0");
        ns_shader_cstr(dst, ")");
    } break;
    default: return ns_return_error(void, loc, NS_ERR_EVAL, "shader: cannot zero-initialize this type.");
    }
    return ns_return_ok_void;
}

// ---------------------------------------------------------------------------
// builtin math fns
// ---------------------------------------------------------------------------
typedef struct ns_shader_builtin {
    const char *name;
    const char *msl;
    const char *glsl;
    const char *hlsl;
    ns_bool scalar_ret; // dot/length/distance return f32; others follow arg0
} ns_shader_builtin;

static const ns_shader_builtin ns_shader_builtins[] = {
    {"sqrt", "sqrt", "sqrt", "sqrt", false},       {"sin", "sin", "sin", "sin", false},
    {"cos", "cos", "cos", "cos", false},           {"tan", "tan", "tan", "tan", false},
    {"atan2", "atan2", "atan", "atan2", false},
    {"abs", "abs", "abs", "abs", false},           {"floor", "floor", "floor", "floor", false},
    {"ceil", "ceil", "ceil", "ceil", false},       {"pow", "pow", "pow", "pow", false},
    {"exp", "exp", "exp", "exp", false},
    {"exp2", "exp2", "exp2", "exp2", false},
    {"log2", "log2", "log2", "log2", false},
    {"min", "min", "min", "min", false},           {"max", "max", "max", "max", false},
    {"clamp", "clamp", "clamp", "clamp", false},   {"normalize", "normalize", "normalize", "normalize", false},
    {"cross", "cross", "cross", "cross", false},   {"dot", "dot", "dot", "dot", true},
    {"length", "length", "length", "length", true}, {"distance", "distance", "distance", "distance", true},
    {"lerp", "mix", "mix", "lerp", false},         {"mix", "mix", "mix", "lerp", false},
    {"fract", "fract", "fract", "frac", false},
    // Fragment derivatives. WGSL names are remapped in ns_shader_builtin_name.
    {"ddx", "dfdx", "dFdx", "ddx", false},         {"ddy", "dfdy", "dFdy", "ddy", false},
    {"shader_discard", "discard_fragment", "discard", "discard", false},
    {"shader_sample_shadow", "ns_shadow_compare", "ns_shadow_compare", "ns_shadow_compare", true},
    {"shader_sample_shadow_array", "ns_shadow_array_compare", "ns_shadow_array_compare", "ns_shadow_array_compare", true},
    {"shader_sample_texture", "ns_texture_sample", "ns_texture_sample", "ns_texture_sample", false},
    {"shader_sample_texture_lod", "ns_texture_sample_lod", "ns_texture_sample_lod", "ns_texture_sample_lod", false},
    {"shader_sample_texture_grad", "ns_texture_sample_grad", "ns_texture_sample_grad", "ns_texture_sample_grad", false},
    {"shader_texture_size", "ns_texture_size", "ns_texture_size", "ns_texture_size", false},
    {"shader_fetch_texture_mip", "ns_texture_fetch_mip", "ns_texture_fetch_mip", "ns_texture_fetch_mip", false},
    {"shader_sample_texture_nearest", "ns_texture_sample_nearest", "ns_texture_sample_nearest", "ns_texture_sample_nearest", false},
    {"shader_sample_texture_array", "ns_texture_array_sample", "ns_texture_array_sample", "ns_texture_array_sample", false},
    {"shader_sample_mask", "ns_mask_sample", "ns_mask_sample", "ns_mask_sample", false},
    {"shader_sample_mask_lod", "ns_mask_sample_lod", "ns_mask_sample_lod", "ns_mask_sample_lod", false},
    {"shader_sample_mask_grad", "ns_mask_sample_grad", "ns_mask_sample_grad", "ns_mask_sample_grad", false},
    {"shader_transform_position", "ns_transform_position", "ns_transform_position", "ns_transform_position", false},
    {"shader_transform_normal", "ns_transform_normal", "ns_transform_normal", "ns_transform_normal", false},
    {"shader_shadow_clip_position", "ns_shadow_clip_position", "ns_shadow_clip_position", "ns_shadow_clip_position", false},
    {"shader_scene_selected", "ns_scene_selected", "ns_scene_selected", "ns_scene_selected", true},
    {"shader_scene_textured", "ns_scene_textured", "ns_scene_textured", "ns_scene_textured", true},
    {"shader_scene_receives_shadow", "ns_scene_receives_shadow", "ns_scene_receives_shadow", "ns_scene_receives_shadow", true},
    {"shader_local_id_x", "ns_local_id", "gl_LocalInvocationID", "ns_local_id", true},
    {"shader_local_id_y", "ns_local_id", "gl_LocalInvocationID", "ns_local_id", true},
    {"shader_local_id_z", "ns_local_id", "gl_LocalInvocationID", "ns_local_id", true},
    {"shader_workgroup_id_x", "ns_workgroup_id", "gl_WorkGroupID", "ns_workgroup_id", true},
    {"shader_workgroup_id_y", "ns_workgroup_id", "gl_WorkGroupID", "ns_workgroup_id", true},
    {"shader_workgroup_id_z", "ns_workgroup_id", "gl_WorkGroupID", "ns_workgroup_id", true},
    {"shader_shared_f32", "ns_shared_f32", "ns_shared_f32", "ns_shared_f32", true},
    {"shader_shared_store_f32", "ns_shared_f32", "ns_shared_f32", "ns_shared_f32", true},
    {"shader_workgroup_barrier", "threadgroup_barrier", "barrier", "GroupMemoryBarrierWithGroupSync", true},
    {"shader_global_id_x", "ns_global_id_x", "ns_global_id_x", "ns_global_id_x", true},
    {"shader_global_id_y", "ns_global_id_y", "ns_global_id_y", "ns_global_id_y", true},
    {"shader_global_id_z", "ns_global_id_z", "ns_global_id_z", "ns_global_id_z", true},
    {"shader_vertex_id", "ns_vertex_id", "ns_vertex_id", "ns_vertex_id", true},
    {"shader_instance_id", "ns_instance_id", "ns_instance_id", "ns_instance_id", true},
    {"shader_root_f32", "ns_root_f32", "ns_root_f32", "ns_root_f32", true},
    {"shader_buffer_i32", "ns_storage_buffer", "ns_storage_buffer", "ns_storage_buffer", true},
    {"kernel_buffer_store_i32", "ns_storage_buffer", "ns_storage_buffer", "ns_storage_buffer", true},
    {"shader_buffer_atomic_add_i32", "ns_storage_buffer", "ns_storage_buffer", "ns_storage_buffer", true},
    {"shader_buffer_f16", "ns_read_f16", "ns_read_f16", "ns_read_f16", true},
    {"shader_buffer_bf16", "ns_read_bf16", "ns_read_bf16", "ns_read_bf16", true},
    {"shader_buffer_fp4", "ns_read_fp4", "ns_read_fp4", "ns_read_fp4", true},
    {"pack_f16x2", "pack_f16x2", "packHalf2x16", "pack_f16x2", true},
    {"unpack_f16x2", "unpack_f16x2", "unpackHalf2x16", "unpack_f16x2", false},
    {"f32_bits", "as_type<uint>", "floatBitsToUint", "asuint", true},
    {"f32_from_bits", "as_type<float>", "uintBitsToFloat", "asfloat", true},
    {"fp4_bits", "fp4_bits", "fp4_bits", "fp4_bits", true},
    {"fp4_from_bits", "fp4_from_bits", "fp4_from_bits", "fp4_from_bits", true},
    {"shader_buffer_f32", "ns_storage_buffer", "ns_storage_buffer", "ns_storage_buffer", true},
    {"kernel_buffer_store_f32", "ns_storage_buffer", "ns_storage_buffer", "ns_storage_buffer", true},
    {"shader_read_texture", "ns_read_texture", "ns_read_texture", "ns_read_texture", false},
    {"shader_read_texture_width", "ns_read_texture", "ns_read_texture", "ns_read_texture", true},
    {"shader_read_texture_height", "ns_read_texture", "ns_read_texture", "ns_read_texture", true},
    {"shader_write_texture", "ns_write_texture", "ns_write_texture", "ns_write_texture", false},
    {"shader_write_texture_secondary", "ns_secondary_write_texture", "ns_secondary_write_texture", "ns_secondary_write_texture", false},
};

// Normalize earlier storage-write spellings at intrinsic lookup, leaving
// the original identifier in the AST for resolution and diagnostics.
static ns_str ns_shader_intrinsic_name(ns_str name) {
    if (ns_str_equals_STR(name, "shader_buffer_store_i32")) return ns_str_cstr("kernel_buffer_store_i32");
    if (ns_str_equals_STR(name, "shader_buffer_store_f32")) return ns_str_cstr("kernel_buffer_store_f32");
    return name;
}

static ns_symbol *ns_shader_callee(ns_shader_emit *e, ns_ast_t *call, ns_str name) {
    i32 index = call->call_expr.rt;
    if (index >= 0 && index < (i32)ns_array_length(e->vm->symbols) &&
        e->vm->symbols[index].type == NS_SYMBOL_FN) return &e->vm->symbols[index];
    return ns_shader_find_fn(e->vm, e->ctx, name);
}

static const ns_shader_builtin *ns_shader_find_builtin(ns_shader_emit *e, ns_ast_t *call, ns_str name) {
    name = ns_shader_intrinsic_name(name);
    // Only simd.lerp is an alias for mix. A shader may define its own lerp.
    if (ns_str_equals_STR(name, "lerp")) {
        ns_symbol *s = ns_shader_callee(e, call, name);
        if (s && s->type == NS_SYMBOL_FN && !ns_str_equals_STR(s->lib, "simd")) return ns_null;
    }
    for (szt i = 0; i < sizeof(ns_shader_builtins) / sizeof(ns_shader_builtins[0]); ++i) {
        if (ns_str_equals(name, ns_str_cstr(ns_shader_builtins[i].name))) return &ns_shader_builtins[i];
    }
    return ns_null;
}

static const char *ns_shader_builtin_name(const ns_shader_builtin *b, ns_shader_target t) {
    if (t == NS_SHADER_WGSL) {
        if (strcmp(b->name, "pack_f16x2") == 0) return "pack2x16float";
        if (strcmp(b->name, "unpack_f16x2") == 0) return "unpack2x16float";
        if (strcmp(b->name, "f32_bits") == 0) return "bitcast<u32>";
        if (strcmp(b->name, "f32_from_bits") == 0) return "bitcast<f32>";
        if (ns_str_equals(ns_str_cstr(b->name), ns_str_cstr("atan2"))) return "atan2";
        if (ns_str_equals(ns_str_cstr(b->name), ns_str_cstr("ddx"))) return "dpdx";
        if (ns_str_equals(ns_str_cstr(b->name), ns_str_cstr("ddy"))) return "dpdy";
        return b->glsl;
    }
    switch (t) {
    case NS_SHADER_MSL: return b->msl;
    case NS_SHADER_GLSL_VULKAN: return b->glsl;
    case NS_SHADER_HLSL: return b->hlsl;
    default: return b->glsl;
    }
}

// ---------------------------------------------------------------------------
// local type inference (shader subset only; unknown on anything else)
// ---------------------------------------------------------------------------
static ns_type ns_shader_local_type(ns_shader_emit *e, ns_str name) {
    for (i32 i = (i32)ns_array_length(e->locals) - 1; i >= 0; --i) {
        if (ns_str_equals(e->locals[i].name, name)) return e->locals[i].t;
    }
    return ns_type_unknown;
}

// Declared length of a fixed-capacity local array, or 0.
static i32 ns_shader_local_array_len(ns_shader_emit *e, ns_str name) {
    for (i32 i = (i32)ns_array_length(e->locals) - 1; i >= 0; --i) {
        if (ns_str_equals(e->locals[i].name, name)) return e->locals[i].array_len;
    }
    return 0;
}

// Element type of an array type, or unknown. An array type carries its
// element's type and symbol index with the array flag set.
static ns_type ns_shader_array_element(ns_type t) {
    if (!ns_type_is_array(t)) return ns_type_unknown;
    return (ns_type){.type = t.type, .ref = t.ref, .array = false, .mut = t.mut, .stack = true, .index = t.index};
}

// A global `lit` is a compile-time constant with no counterpart in any shader
// language, so it folds to its value. Locals shadow globals, so a name bound
// inside the shader fn is never folded.
static ns_symbol *ns_shader_lit_symbol(ns_shader_emit *e, ns_str name) {
    if (!ns_type_is_unknown(ns_shader_local_type(e, name))) return ns_null;
    ns_symbol *s = ns_shader_find_global(e->vm, name);
    return s && s->type == NS_SYMBOL_VALUE && s->is_lit ? s : ns_null;
}

// Admit only scalar constants and built-in arithmetic before entering the
// evaluator. Snapshot each global lit into the isolated evaluation scope so
// a caller's locals cannot affect shader source generation.
static ns_bool ns_shader_const_operand(ns_shader_emit *e, i32 node, i32 depth) {
    if (node <= 0 || depth > NS_SHADER_MAX_DEPTH) return false;
    ns_ast_t *n = &e->ctx->nodes[node];
    switch (n->type) {
    case NS_AST_EXPR:
        return ns_shader_const_operand(e, n->expr.body, depth + 1);
    case NS_AST_CAST_EXPR: {
        ns_return_type target = ns_vm_parse_type(e->vm, e->ctx, n);
        if (ns_return_is_error(target)) return false;
        ns_type t = ns_enum_underlying_type(e->vm, target.r);
        return !ns_type_is_ref(t) && !ns_type_is_array(t) &&
               (ns_type_is_number(t) || ns_type_is_fp4(t)) &&
               ns_shader_const_operand(e, n->cast_expr.expr, depth + 1);
    }
    case NS_AST_UNARY_EXPR:
        return n->unary_expr.op.type == NS_TOKEN_ADD_OP &&
               ns_shader_const_operand(e, n->unary_expr.expr, depth + 1);
    case NS_AST_BINARY_EXPR: {
        ns_token_type op = n->binary_expr.op.type;
        return (op == NS_TOKEN_ADD_OP || op == NS_TOKEN_MUL_OP) &&
               ns_shader_const_operand(e, n->binary_expr.left, depth + 1) &&
               ns_shader_const_operand(e, n->binary_expr.right, depth + 1);
    }
    case NS_AST_PRIMARY_EXPR: {
        ns_token_t token = n->primary_expr.token;
        if (token.type == NS_TOKEN_INT_LITERAL || token.type == NS_TOKEN_FLT_LITERAL) return true;
        if (token.type != NS_TOKEN_IDENTIFIER) return false;
        ns_symbol *symbol = ns_shader_lit_symbol(e, token.val);
        if (!symbol) return false;
        ns_type t = ns_enum_underlying_type(e->vm, symbol->val.t);
        if (ns_type_is_ref(t) || ns_type_is_array(t) ||
            (!ns_type_is_number(t) && !ns_type_is_fp4(t))) return false;
        ns_array_push(e->vm->symbol_stack, *symbol);
        return true;
    }
    default:
        return false;
    }
}

static ns_bool ns_shader_const_integer(ns_vm *vm, ns_value v, i64 *out) {
    v = ns_eval_enum_underlying_value(vm, v);
    switch (v.t.type) {
    case NS_TYPE_I8: *out = ns_eval_number_i8(vm, v); return true;
    case NS_TYPE_I16: *out = ns_eval_number_i16(vm, v); return true;
    case NS_TYPE_I32: *out = ns_eval_number_i32(vm, v); return true;
    case NS_TYPE_I64: *out = ns_eval_number_i64(vm, v); return true;
    case NS_TYPE_U8: *out = ns_eval_number_u8(vm, v); return true;
    case NS_TYPE_U16: *out = ns_eval_number_u16(vm, v); return true;
    case NS_TYPE_U32: *out = ns_eval_number_u32(vm, v); return true;
    case NS_TYPE_U64: {
        u64 value = ns_eval_number_u64(vm, v);
        if (value > INT64_MAX) return false;
        *out = (i64)value;
        return true;
    }
    default:
        return false;
    }
}

static ns_bool ns_shader_try_const_i64(ns_shader_emit *e, i32 node, i64 *out) {
    if (node <= 0) return false;
    ns_vm *vm = e->vm;
    ns_call call = {.scope_top = ns_array_length(vm->scope_stack)};
    ns_scope_enter(vm);
    ns_array_push(vm->call_stack, call);
    ns_bool integer = false;
    if (ns_shader_const_operand(e, node, 0)) {
        ns_return_type type = ns_vm_parse_expr(vm, e->ctx, node, ns_type_i32);
        if (!ns_return_is_error(type) &&
            (ns_type_signed(type.r) || ns_type_unsigned(type.r) || ns_type_is(type.r, NS_TYPE_ENUM))) {
            ns_return_value evaluated = ns_eval_expr(vm, e->ctx, node);
            if (!ns_return_is_error(evaluated)) {
                integer = ns_shader_const_integer(vm, evaluated.r, out);
            }
        }
    }
    (void)ns_array_pop(vm->call_stack);
    ns_scope_exit(vm);
    return integer;
}

static ns_bool ns_shader_try_const_f64(ns_shader_emit *e, i32 node, f64 *out) {
    if (node <= 0) return false;
    while (e->ctx->nodes[node].type == NS_AST_EXPR) node = e->ctx->nodes[node].expr.body;
    ns_ast_t *n = &e->ctx->nodes[node];
    ns_bool neg = false;
    if (n->type == NS_AST_UNARY_EXPR && n->unary_expr.op.type == NS_TOKEN_ADD_OP) {
        neg = ns_str_equals_STR(n->unary_expr.op.val, "-");
        node = n->unary_expr.expr;
        while (e->ctx->nodes[node].type == NS_AST_EXPR) node = e->ctx->nodes[node].expr.body;
        n = &e->ctx->nodes[node];
    }
    if (n->type != NS_AST_PRIMARY_EXPR) return false;
    ns_token_t tok = n->primary_expr.token;
    f64 v = 0.0;
    if (tok.type == NS_TOKEN_INT_LITERAL || tok.type == NS_TOKEN_FLT_LITERAL) {
        ns_str body = ns_shader_literal_body(tok);
        char buf[64];
        i32 len = body.len < 63 ? body.len : 63;
        memcpy(buf, body.data, (szt)len);
        buf[len] = '\0';
        char *endp = ns_null;
        v = strtod(buf, &endp);
        if (!endp || endp == buf) return false;
    } else if (tok.type == NS_TOKEN_IDENTIFIER) {
        ns_symbol *lit = ns_shader_lit_symbol(e, tok.val);
        if (!lit) return false;
        ns_type t = ns_enum_underlying_type(e->vm, lit->val.t);
        ns_value val = lit->val;
        val.t = t;
        if (ns_type_is_float(t)) v = ns_eval_number_f64(e->vm, val);
        else if (ns_type_signed(t)) v = (f64)ns_eval_number_i64(e->vm, val);
        else if (ns_type_unsigned(t)) v = (f64)ns_eval_number_u64(e->vm, val);
        else return false;
    } else {
        return false;
    }
    *out = neg ? -v : v;
    return true;
}

// Evaluate with Nanoscript's scalar rules, including the intermediate FP4
// rounding and saturation, then require an integer for the shader operand.
static ns_return_void ns_shader_const_expr(ns_shader_emit *e, i32 node, i64 *out, ns_code_loc loc) {
    ns_vm *vm = e->vm;
    ns_call call = {.scope_top = ns_array_length(vm->scope_stack)};
    ns_scope_enter(vm);
    ns_array_push(vm->call_stack, call);
    ns_return_void result = ns_return_ok_void;
    ns_bool integer = false;
    if (ns_shader_const_operand(e, node, 0)) {
        // Array constructors can leave the length AST untyped.
        ns_return_type type = ns_vm_parse_expr(vm, e->ctx, node, ns_type_i32);
        if (ns_return_is_error(type)) {
            result = ns_return_change_type(void, type);
        } else if (ns_type_signed(type.r) || ns_type_unsigned(type.r) || ns_type_is(type.r, NS_TYPE_ENUM)) {
            ns_return_value evaluated = ns_eval_expr(vm, e->ctx, node);
            if (ns_return_is_error(evaluated)) {
                result = ns_return_change_type(void, evaluated);
            } else {
                integer = ns_shader_const_integer(vm, evaluated.r, out);
            }
        }
    }
    (void)ns_array_pop(vm->call_stack);
    ns_scope_exit(vm);
    if (integer || ns_return_is_error(result)) return result;
    return ns_return_error(void, loc, NS_ERR_EVAL,
                           "shader: a local array needs a constant length, for example [float3](4).");
}

// Constant length of a local array declaration. A shader array is sized at
// compile time on every backend.
static ns_return_void ns_shader_const_i32(ns_shader_emit *e, i32 node, ns_bool literal, i32 *out, ns_code_loc loc) {
    if (literal) {
        return ns_return_error(void, loc, NS_ERR_EVAL,
                               "shader: an array literal is not supported in a shader fn; declare a length, for example [float3](4).");
    }
    i64 value = 0;
    ns_shader_try(ns_shader_const_expr(e, node, &value, loc));
    if (value <= 0 || value > NS_SHADER_MAX_ARRAY_LEN) {
        snprintf(ns_shader_err, sizeof(ns_shader_err), "shader: a local array length must be between 1 and %d.", NS_SHADER_MAX_ARRAY_LEN);
        return ns_return_error(void, loc, NS_ERR_EVAL, ns_shader_err);
    }
    *out = (i32)value;
    return ns_return_ok_void;
}

static ns_return_void ns_shader_storage_buffer_index(ns_shader_emit *e, i32 node, i32 *out, ns_code_loc loc) {
    i64 value = 0;
    ns_return_void parsed = ns_shader_const_expr(e, node, &value, loc);
    // Keep the largest emitted binding (WGSL reserves 0...6) representable;
    // the active GPU backend validates its own, much smaller, platform limit
    // when the shader is created.
    if (ns_return_is_error(parsed) || value < 0 || value > 0x7ffffff8LL) {
        snprintf(ns_shader_err, sizeof(ns_shader_err),
                 "shader: storage buffer index must be a compile-time integer from 0 to 2147483640.");
        return ns_return_error(void, loc, NS_ERR_EVAL, ns_shader_err);
    }
    *out = (i32)value;
    return ns_return_ok_void;
}

static void ns_shader_add_storage_buffer(i32 **buffers, i32 index) {
    if (!ns_shader_index_in(*buffers, index)) ns_array_push(*buffers, index);
}

static void ns_shader_merge_storage_buffers(i32 **dst, i32 *src) {
    for (i32 i = 0, l = (i32)ns_array_length(src); i < l; ++i) ns_shader_add_storage_buffer(dst, src[i]);
}

// A buffer nothing in the program stores to is declared read-only.
static ns_bool ns_shader_storage_is_const(ns_shader_emit *e, i32 index) {
    return !ns_shader_index_in(e->storage_writes, index);
}

static ns_bool ns_shader_storage_is_atomic(ns_shader_emit *e, i32 index) {
    return ns_shader_index_in(e->storage_atomics, index);
}

static ns_type ns_shader_infer(ns_shader_emit *e, i32 i) {
    ns_ast_t *n = &e->ctx->nodes[i];
    switch (n->type) {
    case NS_AST_EXPR: return ns_shader_infer(e, n->expr.body);
    case NS_AST_MATCH_EXPR:
        return n->match_expr.result ? e->ctx->nodes[n->match_expr.result].var_def.rt : ns_type_void;
    case NS_AST_PRIMARY_EXPR: {
        switch (n->primary_expr.token.type) {
        case NS_TOKEN_INT_LITERAL: return ns_type_i32;
        case NS_TOKEN_FLT_LITERAL: return ns_type_f32;
        case NS_TOKEN_TRUE:
        case NS_TOKEN_FALSE: return ns_type_bool;
        case NS_TOKEN_IDENTIFIER: {
            ns_type local = ns_shader_local_type(e, n->primary_expr.token.val);
            if (!ns_type_is_unknown(local)) return local;
            ns_symbol *lit = ns_shader_lit_symbol(e, n->primary_expr.token.val);
            if (lit) return lit->val.t;
            ns_symbol *s = ns_vm_find_symbol(e->vm, n->primary_expr.token.val, false);
            return s && s->type == NS_SYMBOL_ENUM ? s->en.t : ns_type_unknown;
        }
        default: return ns_type_unknown;
        }
    }
    case NS_AST_INDEX_EXPR: return ns_shader_array_element(ns_shader_infer(e, n->index_expr.table));
    case NS_AST_MEMBER_EXPR: {
        ns_type lt = ns_shader_infer(e, n->member_expr.left);
        if (ns_type_is(lt, NS_TYPE_ENUM)) return lt;
        if (ns_type_is_array(lt)) return ns_type_i32; // `.len` of a fixed array
        if (!ns_type_is(lt, NS_TYPE_STRUCT)) return ns_type_unknown;
        ns_ast_t *r = &e->ctx->nodes[n->member_expr.right];
        if (r->type != NS_AST_PRIMARY_EXPR) return ns_type_unknown;
        ns_symbol *s = &e->vm->symbols[ns_type_index(lt)];
        for (i32 f = 0, l = (i32)ns_array_length(s->st.fields); f < l; ++f) {
            if (ns_str_equals(s->st.fields[f].name, r->primary_expr.token.val)) return s->st.fields[f].t;
        }
        i32 swizzle = ns_simd_swizzle(e->vm, lt, r->primary_expr.token.val, ns_null);
        if (swizzle == 1) return ns_type_f32;
        if (swizzle >= 2) return ns_simd_type_for_dim(e->vm, swizzle);
        return ns_type_unknown;
    }
    case NS_AST_CALL_EXPR: {
        ns_ast_t *callee = &e->ctx->nodes[n->call_expr.callee];
        if (callee->type != NS_AST_PRIMARY_EXPR) return ns_type_unknown;
        ns_str name = callee->primary_expr.token.val;
        const ns_shader_builtin *b = ns_shader_find_builtin(e, n, name);
        if (b) {
            if (ns_str_equals_STR(name, "f32_bits") || ns_str_equals_STR(name, "pack_f16x2")) return ns_type_u32;
            if (ns_str_equals_STR(name, "f32_from_bits")) return ns_type_f32;
            if (ns_str_equals_STR(name, "fp4_bits")) return ns_type_u8;
            if (ns_str_equals_STR(name, "fp4_from_bits")) return ns_type_fp4;
            if (ns_str_starts_with(name, ns_str_cstr("shader_")) || ns_str_starts_with(name, ns_str_cstr("kernel_buffer_store_")) ||
                ns_str_equals_STR(name, "unpack_f16x2")) {
                ns_symbol *decl = ns_shader_find_global(e->vm, name);
                if (decl && decl->type == NS_SYMBOL_FN) return decl->fn.ret;
            }
            if (b->scalar_ret) return ns_type_f32;
            return n->call_expr.arg_count > 0 ? ns_shader_infer(e, n->next) : ns_type_unknown;
        }
        ns_symbol *s = ns_shader_find_global(e->vm, name);
        if (s && s->type == NS_SYMBOL_FN) return s->fn.ret;
        return ns_type_unknown;
    }
    case NS_AST_DESIG_EXPR: {
        i32 st = ns_shader_struct_index(e->vm, n->desig_expr.name.val);
        if (st < 0) return ns_type_unknown;
        return e->vm->symbols[st].st.st.t;
    }
    case NS_AST_BINARY_EXPR: {
        switch (n->binary_expr.op.type) {
        case NS_TOKEN_LOGIC_OP:
        case NS_TOKEN_EQ_OP:
        case NS_TOKEN_REL_OP: return ns_type_bool;
        default: break;
        }
        ns_type lt = ns_shader_infer(e, n->binary_expr.left);
        ns_type rt = ns_shader_infer(e, n->binary_expr.right);
        lt = ns_enum_underlying_type(e->vm, lt);
        rt = ns_enum_underlying_type(e->vm, rt);
        if (ns_type_is(lt, NS_TYPE_STRUCT)) return lt;
        if (ns_type_is(rt, NS_TYPE_STRUCT)) return rt;
        if (ns_type_is_float(lt) || ns_type_is_float(rt)) return ns_type_f32;
        if (!ns_type_is_unknown(lt)) return lt;
        return rt;
    }
    case NS_AST_UNARY_EXPR: {
        if (n->unary_expr.op.type == NS_TOKEN_CMP_OP) return ns_type_bool;
        return ns_shader_infer(e, n->unary_expr.expr);
    }
    case NS_AST_CAST_EXPR: {
        ns_return_type rt = ns_vm_parse_type_by_token(e->vm, n->cast_expr.type, ns_shader_loc(e, n));
        return ns_return_is_error(rt) ? ns_type_unknown : rt.r;
    }
    default: return ns_type_unknown;
    }
}

// ---------------------------------------------------------------------------
// dependency collection
// ---------------------------------------------------------------------------
static ns_return_void ns_shader_collect_struct(ns_shader_emit *e, i32 st_index, ns_code_loc loc, i32 depth) {
    if (depth > NS_SHADER_MAX_DEPTH) return ns_return_error(void, loc, NS_ERR_EVAL, "shader: struct nesting too deep.");
    ns_symbol *s = &e->vm->symbols[st_index];
    if (s->type != NS_SYMBOL_STRUCT) return ns_return_error(void, loc, NS_ERR_EVAL, "shader: expected a struct type.");
    if (ns_shader_is_simd(s)) return ns_return_ok_void; // maps to a native vector type
    if (ns_shader_index_in(e->structs, st_index)) return ns_return_ok_void;
    for (i32 f = 0, l = (i32)ns_array_length(s->st.fields); f < l; ++f) {
        ns_type t = s->st.fields[f].t;
        if (ns_type_is_fp4(t)) e->compute_use |= NS_SHADER_USE_FP4_DECODE;
        if (ns_type_is(t, NS_TYPE_STRUCT)) {
            ns_shader_try(ns_shader_collect_struct(e, (i32)ns_type_index(t), loc, depth + 1));
        }
    }
    ns_array_push(e->structs, st_index); // post-order: dependencies first
    return ns_return_ok_void;
}

static ns_return_void ns_shader_collect_type(ns_shader_emit *e, ns_type t, ns_code_loc loc) {
    if (ns_type_is_fp4(t) || (ns_type_is_array(t) && ns_type_is(t, NS_TYPE_FP4))) {
        e->compute_use |= NS_SHADER_USE_FP4_DECODE;
    }
    if (ns_type_is(t, NS_TYPE_STRUCT)) return ns_shader_collect_struct(e, (i32)ns_type_index(t), loc, 0);
    return ns_return_ok_void;
}

static u32 ns_shader_use_mask(ns_shader_emit *e) {
    u32 mask = e->compute_use;
    if (e->uses_global_id) mask |= NS_SHADER_USE_GLOBAL_ID;
    if (e->uses_vertex_id) mask |= NS_SHADER_USE_VERTEX_ID;
    if (e->uses_instance_id) mask |= NS_SHADER_USE_INSTANCE_ID;
    if (e->uses_write_texture) mask |= NS_SHADER_USE_WRITE_TEXTURE;
    if (e->uses_write_texture_secondary) mask |= NS_SHADER_USE_WRITE_TEXTURE_SECONDARY;
    if (e->uses_read_texture) mask |= NS_SHADER_USE_READ_TEXTURE;
    if (e->uses_root) mask |= NS_SHADER_USE_ROOT;
    if (e->uses_shadow_map) mask |= NS_SHADER_USE_SHADOW_MAP;
    if (e->uses_shadow_map_array) mask |= NS_SHADER_USE_SHADOW_MAP_ARRAY;
    if (e->uses_texture_map) mask |= NS_SHADER_USE_TEXTURE_MAP;
    if (e->uses_texture_map_array) mask |= NS_SHADER_USE_TEXTURE_MAP_ARRAY;
    if (e->uses_mask_map) mask |= NS_SHADER_USE_MASK_MAP;
    if (e->uses_scene_uniforms) mask |= NS_SHADER_USE_SCENE_UNIFORMS;
    if (ns_array_length(e->storage_buffers) != 0) mask |= NS_SHADER_USE_STORAGE_BUFFER;
    return mask;
}

static void ns_shader_set_use_mask(ns_shader_emit *e, u32 mask) {
    e->compute_use = mask & (NS_SHADER_USE_WORKGROUP | NS_SHADER_USE_F16 | NS_SHADER_USE_BF16 |
                             NS_SHADER_USE_FP4 | NS_SHADER_USE_FP4_ENCODE | NS_SHADER_USE_FP4_DECODE |
                             NS_SHADER_USE_DERIVATIVE | NS_SHADER_USE_F16_PAIR | NS_SHADER_USE_GRID_YZ);
    e->uses_global_id = (mask & NS_SHADER_USE_GLOBAL_ID) != 0;
    e->uses_vertex_id = (mask & NS_SHADER_USE_VERTEX_ID) != 0;
    e->uses_instance_id = (mask & NS_SHADER_USE_INSTANCE_ID) != 0;
    e->uses_write_texture = (mask & NS_SHADER_USE_WRITE_TEXTURE) != 0;
    e->uses_write_texture_secondary = (mask & NS_SHADER_USE_WRITE_TEXTURE_SECONDARY) != 0;
    e->uses_read_texture = (mask & NS_SHADER_USE_READ_TEXTURE) != 0;
    e->uses_root = (mask & NS_SHADER_USE_ROOT) != 0;
    e->uses_shadow_map = (mask & NS_SHADER_USE_SHADOW_MAP) != 0;
    e->uses_shadow_map_array = (mask & NS_SHADER_USE_SHADOW_MAP_ARRAY) != 0;
    e->uses_texture_map = (mask & NS_SHADER_USE_TEXTURE_MAP) != 0;
    e->uses_texture_map_array = (mask & NS_SHADER_USE_TEXTURE_MAP_ARRAY) != 0;
    e->uses_mask_map = (mask & NS_SHADER_USE_MASK_MAP) != 0;
    e->uses_scene_uniforms = (mask & NS_SHADER_USE_SCENE_UNIFORMS) != 0;
}

static const ns_shader_fn_use *ns_shader_find_use(ns_shader_emit *e, i32 fn_index) {
    for (i32 i = 0, l = (i32)ns_array_length(e->fn_uses); i < l; ++i) {
        if (e->fn_uses[i].fn_index == fn_index) return &e->fn_uses[i];
    }
    return ns_null;
}

static u32 ns_shader_fn_mask(ns_shader_emit *e, i32 fn_index) {
    const ns_shader_fn_use *use = ns_shader_find_use(e, fn_index);
    return use ? use->mask : 0;
}

static i32 *ns_shader_fn_storage_buffers(ns_shader_emit *e, i32 fn_index) {
    const ns_shader_fn_use *use = ns_shader_find_use(e, fn_index);
    return use ? use->storage_buffers : ns_null;
}

static void ns_shader_free_fn_uses(ns_shader_fn_use *uses) {
    for (i32 i = 0, l = (i32)ns_array_length(uses); i < l; ++i) ns_array_free(uses[i].storage_buffers);
    ns_array_free(uses);
}

// The parameter (declaration) or argument (call) a target threads for `bit`,
// or null when the target reaches it without one.
static const char *ns_shader_resource_param(ns_shader_target target, const ns_shader_resource_binding *r) {
    if (target == NS_SHADER_MSL) return r->msl_param;
    if (target == NS_SHADER_HLSL) return r->hlsl_param;
    if (target == NS_SHADER_WGSL && r->bit == NS_SHADER_USE_GLOBAL_ID) return "ns_global_id: vec3<u32>";
    if (target == NS_SHADER_WGSL && r->bit == NS_SHADER_USE_LOCAL_ID) return "ns_local_id: vec3<u32>";
    if (target == NS_SHADER_WGSL && r->bit == NS_SHADER_USE_WORKGROUP_ID) return "ns_workgroup_id: vec3<u32>";
    if (target == NS_SHADER_WGSL && r->bit == NS_SHADER_USE_VERTEX_ID) return "ns_vertex_id: u32";
    if (target == NS_SHADER_WGSL && r->bit == NS_SHADER_USE_INSTANCE_ID) return "ns_instance_id: u32";
    return ns_null;
}

// Append the threaded parameters or arguments of `mask`. `declare` emits typed
// parameters, otherwise the resource names.
static void ns_shader_emit_resource_list(ns_shader_emit *e, ns_str *dst, u32 mask, ns_bool declare, ns_bool *first) {
    for (szt i = 0; i < sizeof(ns_shader_resources) / sizeof(ns_shader_resources[0]); ++i) {
        const ns_shader_resource_binding *r = &ns_shader_resources[i];
        const char *param = ns_shader_resource_param(e->target, r);
        if (!param || !(mask & r->bit)) continue;
        if (!*first) ns_shader_cstr(dst, ", ");
        ns_shader_cstr(dst, declare ? param : r->name);
        *first = false;
    }
}

static void ns_shader_emit_storage_buffer_list(ns_shader_emit *e, ns_str *dst, i32 *storage_buffers, ns_bool declare, ns_bool *first) {
    if (e->target != NS_SHADER_MSL) return;
    for (i32 i = 0, l = (i32)ns_array_length(storage_buffers); i < l; ++i) {
        i32 index = storage_buffers[i];
        if (!*first) ns_shader_cstr(dst, ", ");
        if (declare) {
            ns_shader_cstr(dst, ns_shader_storage_is_atomic(e, index) ? "device atomic_int* " :
                                ns_shader_storage_is_const(e, index) ? "device const int* " : "device int* ");
        }
        ns_shader_cstr(dst, "ns_storage_buffer_");
        ns_shader_i32(dst, index);
        *first = false;
    }
}

static ns_return_void ns_shader_collect_fn(ns_shader_emit *e, i32 fn_index, i32 call_site);
static ns_return_void ns_shader_collect_fn_body(ns_shader_emit *e, i32 fn_index, ns_bool is_entry);

static u32 ns_shader_workgroup_use(ns_str name) {
    if (name.len > 0 && name.data[name.len - 1] >= 'x' && name.data[name.len - 1] <= 'z') {
        if (name.len == sizeof("shader_local_id_x") - 1 &&
            ns_str_starts_with(name, ns_str_cstr("shader_local_id_"))) return NS_SHADER_USE_LOCAL_ID;
        if (name.len == sizeof("shader_workgroup_id_x") - 1 &&
            ns_str_starts_with(name, ns_str_cstr("shader_workgroup_id_"))) return NS_SHADER_USE_WORKGROUP_ID;
    }
    if (ns_str_equals_STR(name, "shader_shared_f32") ||
        ns_str_equals_STR(name, "shader_shared_store_f32")) return NS_SHADER_USE_SHARED;
    if (ns_str_equals_STR(name, "shader_workgroup_barrier")) return NS_SHADER_USE_BARRIER;
    return 0;
}

static u32 ns_shader_packed_use(ns_str name) {
    if (ns_str_equals_STR(name, "shader_buffer_f16")) return NS_SHADER_USE_F16;
    if (ns_str_equals_STR(name, "shader_buffer_bf16")) return NS_SHADER_USE_BF16;
    if (ns_str_equals_STR(name, "shader_buffer_fp4")) return NS_SHADER_USE_FP4;
    return 0;
}

static ns_return_void ns_shader_collect_expr(ns_shader_emit *e, i32 i, i32 depth) {
    if (i == 0) return ns_return_ok_void;
    if (depth > NS_SHADER_MAX_DEPTH) return ns_return_error(void, ns_shader_loc(e, &e->ctx->nodes[i]), NS_ERR_EVAL, "shader: expression nesting too deep.");
    ns_ast_t *n = &e->ctx->nodes[i];
    switch (n->type) {
    case NS_AST_MATCH_EXPR:
        if (ns_type_is(e->ctx->nodes[n->match_expr.key].var_def.rt, NS_TYPE_STRING))
            return ns_return_error(void, ns_shader_loc(e, n), NS_ERR_EVAL, "shader: match requires an integer or enum subject.");
        // The key binding and the if chain are synthetic. Count the subject
        // and each arm at the same depth as an ordinary if condition/body.
        ns_shader_try(ns_shader_collect_stmt(e, n->match_expr.key, depth));
        return ns_shader_collect_stmt(e, (n->match_expr.tree ? n->match_expr.tree : n->match_expr.branch), depth);
    case NS_AST_PRIMARY_EXPR: {
        if (!e->control_only && n->primary_expr.token.type == NS_TOKEN_IDENTIFIER) {
            ns_symbol *lit = ns_shader_lit_symbol(e, n->primary_expr.token.val);
            if (lit && ns_type_is_fp4(lit->val.t)) e->compute_use |= NS_SHADER_USE_FP4_DECODE;
        }
        return ns_return_ok_void;
    }
    case NS_AST_EXPR: return ns_shader_collect_expr(e, n->expr.body, depth + 1);
    case NS_AST_BINARY_EXPR:
        ns_shader_try(ns_shader_collect_expr(e, n->binary_expr.left, depth + 1));
        return ns_shader_collect_expr(e, n->binary_expr.right, depth + 1);
    case NS_AST_UNARY_EXPR: return ns_shader_collect_expr(e, n->unary_expr.expr, depth + 1);
    case NS_AST_MEMBER_EXPR: return ns_shader_collect_expr(e, n->member_expr.left, depth + 1);
    case NS_AST_CAST_EXPR: {
        if (!e->control_only) {
            ns_return_type rt = ns_vm_parse_type_by_token(e->vm, n->cast_expr.type, ns_shader_loc(e, n));
            if (!ns_return_is_error(rt) && ns_type_is_fp4(rt.r)) {
                e->compute_use |= NS_SHADER_USE_FP4_ENCODE | NS_SHADER_USE_FP4_DECODE;
            }
        }
        return ns_shader_collect_expr(e, n->cast_expr.expr, depth + 1);
    }
    case NS_AST_CALL_EXPR: {
        ns_ast_t *callee = &e->ctx->nodes[n->call_expr.callee];
        if (callee->type == NS_AST_PRIMARY_EXPR) {
            e->compute_use |= ns_shader_workgroup_use(callee->primary_expr.token.val);
        }
        if (callee->type == NS_AST_PRIMARY_EXPR) {
            e->compute_use |= ns_shader_packed_use(callee->primary_expr.token.val);
            if (ns_str_equals_STR(callee->primary_expr.token.val, "pack_f16x2") ||
                ns_str_equals_STR(callee->primary_expr.token.val, "unpack_f16x2")) {
                e->compute_use |= NS_SHADER_USE_F16_PAIR;
            }
            if (ns_str_equals_STR(callee->primary_expr.token.val, "ddx") ||
                ns_str_equals_STR(callee->primary_expr.token.val, "ddy")) {
                e->compute_use |= NS_SHADER_USE_DERIVATIVE;
            }
            if (!e->control_only && ns_str_equals_STR(callee->primary_expr.token.val, "fp4_from_bits")) {
                e->compute_use |= NS_SHADER_USE_FP4_DECODE;
            }
        }
        if (!e->control_only) {
            if (callee->type == NS_AST_PRIMARY_EXPR &&
                ns_str_equals(callee->primary_expr.token.val, ns_str_cstr("shader_sample_shadow"))) {
                e->uses_shadow_map = true;
            }
            if (callee->type == NS_AST_PRIMARY_EXPR &&
                ns_str_equals(callee->primary_expr.token.val, ns_str_cstr("shader_sample_shadow_array"))) {
                e->uses_shadow_map_array = true;
            }
            if (callee->type == NS_AST_PRIMARY_EXPR &&
                (ns_str_equals(callee->primary_expr.token.val, ns_str_cstr("shader_sample_texture")) ||
                 ns_str_equals(callee->primary_expr.token.val, ns_str_cstr("shader_sample_texture_nearest")) ||
                 ns_str_equals(callee->primary_expr.token.val, ns_str_cstr("shader_sample_texture_grad")) ||
                 ns_str_equals(callee->primary_expr.token.val, ns_str_cstr("shader_texture_size")) ||
                 ns_str_equals(callee->primary_expr.token.val, ns_str_cstr("shader_sample_texture_lod")) ||
                 ns_str_equals(callee->primary_expr.token.val, ns_str_cstr("shader_fetch_texture_mip")))) {
                e->uses_texture_map = true;
                if (ns_str_equals(callee->primary_expr.token.val, ns_str_cstr("shader_sample_texture"))) {
                    e->uses_texture_sample = true;
                }
                if (ns_str_equals(callee->primary_expr.token.val, ns_str_cstr("shader_sample_texture_nearest"))) {
                    e->uses_texture_sample_nearest = true;
                }
                if (ns_str_equals(callee->primary_expr.token.val, ns_str_cstr("shader_sample_texture_lod"))) {
                    e->uses_texture_sample_lod = true;
                }
                if (ns_str_equals(callee->primary_expr.token.val, ns_str_cstr("shader_sample_texture_grad"))) {
                    e->uses_texture_grad = true;
                }
                if (ns_str_equals(callee->primary_expr.token.val, ns_str_cstr("shader_texture_size"))) {
                    e->uses_texture_size = true;
                }
                if (ns_str_equals(callee->primary_expr.token.val, ns_str_cstr("shader_fetch_texture_mip"))) {
                    e->uses_texture_fetch_mip = true;
                }
            }
            if (callee->type == NS_AST_PRIMARY_EXPR &&
                ns_str_equals(callee->primary_expr.token.val, ns_str_cstr("shader_sample_texture_array"))) {
                e->uses_texture_map_array = true;
            }
            if (callee->type == NS_AST_PRIMARY_EXPR &&
                (ns_str_equals(callee->primary_expr.token.val, ns_str_cstr("shader_sample_mask")) ||
                 ns_str_equals(callee->primary_expr.token.val, ns_str_cstr("shader_sample_mask_grad")) ||
                 ns_str_equals(callee->primary_expr.token.val, ns_str_cstr("shader_sample_mask_lod")))) {
                e->uses_mask_map = true;
                if (ns_str_equals(callee->primary_expr.token.val, ns_str_cstr("shader_sample_mask"))) {
                    e->uses_mask_sample = true;
                }
                if (ns_str_equals(callee->primary_expr.token.val, ns_str_cstr("shader_sample_mask_lod"))) {
                    e->uses_mask_lod = true;
                }
                if (ns_str_equals(callee->primary_expr.token.val, ns_str_cstr("shader_sample_mask_grad"))) {
                    e->uses_mask_grad = true;
                }
            }
            if (callee->type == NS_AST_PRIMARY_EXPR &&
                ns_str_starts_with(callee->primary_expr.token.val, ns_str_cstr("shader_global_id_"))) {
                e->uses_global_id = true;
                if (!ns_str_equals_STR(callee->primary_expr.token.val, "shader_global_id_x"))
                    e->compute_use |= NS_SHADER_USE_GRID_YZ;
            }
            if (callee->type == NS_AST_PRIMARY_EXPR &&
                ns_str_equals(callee->primary_expr.token.val, ns_str_cstr("shader_vertex_id"))) {
                e->uses_vertex_id = true;
            }
            if (callee->type == NS_AST_PRIMARY_EXPR &&
                ns_str_equals(callee->primary_expr.token.val, ns_str_cstr("shader_instance_id"))) {
                e->uses_instance_id = true;
            }
            if (callee->type == NS_AST_PRIMARY_EXPR &&
                ns_str_equals(callee->primary_expr.token.val, ns_str_cstr("shader_root_f32"))) {
                e->uses_root = true;
                i64 k = -1;
                if (!(n->call_expr.arg_count == 1 && ns_shader_try_const_i64(e, n->next, &k) && k >= 0 && k < NS_SHADER_ROOT_WORDS)) {
                    e->uses_root_dynamic = true;
                }
            }
            if (callee->type == NS_AST_PRIMARY_EXPR &&
                (ns_str_equals(callee->primary_expr.token.val, ns_str_cstr("shader_read_texture")) ||
                 ns_str_equals(callee->primary_expr.token.val, ns_str_cstr("shader_read_texture_width")) ||
                 ns_str_equals(callee->primary_expr.token.val, ns_str_cstr("shader_read_texture_height")))) {
                e->uses_read_texture = true;
                if (!ns_str_equals(callee->primary_expr.token.val, ns_str_cstr("shader_read_texture"))) {
                    e->uses_read_texture_dims = true;
                }
            }
            if (callee->type == NS_AST_PRIMARY_EXPR &&
                ns_str_equals(callee->primary_expr.token.val, ns_str_cstr("shader_write_texture"))) {
                e->uses_write_texture = true;
            }
            if (callee->type == NS_AST_PRIMARY_EXPR &&
                ns_str_equals(callee->primary_expr.token.val, ns_str_cstr("shader_write_texture_secondary"))) {
                e->uses_write_texture_secondary = true;
            }
            ns_str storage = callee->type == NS_AST_PRIMARY_EXPR ? ns_shader_intrinsic_name(callee->primary_expr.token.val) : ns_str_null;
            ns_bool atomic = ns_str_equals_STR(storage, "shader_buffer_atomic_add_i32");
            ns_bool writes = atomic || ns_str_equals_STR(storage, "kernel_buffer_store_i32") ||
                            ns_str_equals_STR(storage, "kernel_buffer_store_f32");
            if (writes || ns_str_equals_STR(storage, "shader_buffer_i32") ||
                ns_str_equals_STR(storage, "shader_buffer_f32") || ns_shader_packed_use(storage)) {
                i32 buffer_index = 0;
                ns_shader_try(ns_shader_storage_buffer_index(e, n->next, &buffer_index, ns_shader_loc(e, n)));
                ns_shader_add_storage_buffer(&e->storage_buffers, buffer_index);
                // Writability is a property of the whole program, including helpers.
                if (writes) ns_shader_add_storage_buffer(&e->storage_writes, buffer_index);
                if (atomic) ns_shader_add_storage_buffer(&e->storage_atomics, buffer_index);
            }
            if (callee->type == NS_AST_PRIMARY_EXPR &&
                (ns_str_starts_with(callee->primary_expr.token.val, ns_str_cstr("shader_transform_")) ||
                 ns_str_equals(callee->primary_expr.token.val, ns_str_cstr("shader_shadow_clip_position")) ||
                 ns_str_starts_with(callee->primary_expr.token.val, ns_str_cstr("shader_scene_")))) {
                e->uses_scene_uniforms = true;
            }
        }
        if (callee->type == NS_AST_PRIMARY_EXPR && !ns_shader_find_builtin(e, n, callee->primary_expr.token.val)) {
            ns_symbol *s = ns_shader_callee(e, n, callee->primary_expr.token.val);
            if (s && s->type == NS_SYMBOL_FN && (!e->control_only || !s->fn.fn.t.ref)) {
                ns_shader_try(ns_shader_collect_fn(e, (i32)(s - e->vm->symbols), i));
            }
            // unresolved callees fail later in ns_shader_emit_expr with a location
        }
        i32 next = n->next;
        for (i32 a = 0; a < n->call_expr.arg_count; ++a) {
            ns_shader_try(ns_shader_collect_expr(e, next, depth + 1));
            next = e->ctx->nodes[next].next;
        }
        return ns_return_ok_void;
    }
    case NS_AST_INDEX_EXPR:
        ns_shader_try(ns_shader_collect_expr(e, n->index_expr.table, depth + 1));
        return ns_shader_collect_expr(e, n->index_expr.expr, depth + 1);
    case NS_AST_DESIG_EXPR: {
        i32 st = ns_shader_struct_index(e->vm, n->desig_expr.name.val);
        if (!e->control_only && st >= 0) {
            ns_shader_try(ns_shader_collect_struct(e, st, ns_shader_loc(e, n), 0));
        }
        i32 fi = n->next;
        for (i32 f = 0; f < n->desig_expr.count; ++f) {
            ns_ast_t *field = &e->ctx->nodes[fi];
            ns_shader_try(ns_shader_collect_expr(e, field->field_def.expr, depth + 1));
            fi = field->next;
        }
        return ns_return_ok_void;
    }
    default: return ns_return_ok_void; // unsupported nodes are rejected at emission
    }
}

static ns_return_void ns_shader_collect_stmt(ns_shader_emit *e, i32 i, i32 depth) {
    if (i == 0) return ns_return_ok_void;
    if (depth > NS_SHADER_MAX_DEPTH) return ns_return_error(void, ns_shader_loc(e, &e->ctx->nodes[i]), NS_ERR_EVAL, "shader: statement nesting too deep.");
    ns_ast_t *n = &e->ctx->nodes[i];
    switch (n->type) {
    case NS_AST_COMPOUND_STMT: {
        ns_ast_t *stmt = n;
        for (i32 s = 0; s < n->compound_stmt.count; ++s) {
            ns_shader_try(ns_shader_collect_stmt(e, stmt->next, depth + 1));
            stmt = &e->ctx->nodes[stmt->next];
        }
        return ns_return_ok_void;
    }
    case NS_AST_EXPR: return ns_shader_collect_expr(e, n->expr.body, depth);
    case NS_AST_ASSERT_STMT: return ns_shader_collect_expr(e, n->assert_stmt.expr, depth + 1);
    case NS_AST_VAR_DEF: {
        if (!e->control_only && n->var_def.type != 0) {
            ns_return_type rt = ns_vm_parse_type(e->vm, e->ctx, &e->ctx->nodes[n->var_def.type]);
            if (!ns_return_is_error(rt)) {
                ns_shader_try(ns_shader_collect_type(e, rt.r, ns_shader_loc(e, n)));
            }
        }
        if (!e->control_only && n->var_def.expr != 0 && e->ctx->nodes[n->var_def.expr].type == NS_AST_ARRAY_EXPR) {
            ns_type element = ns_shader_array_element(e->ctx->nodes[n->var_def.expr].array_expr.rt);
            if (!ns_type_is_unknown(element)) {
                ns_shader_try(ns_shader_collect_type(e, element, ns_shader_loc(e, n)));
            }
        }
        return ns_shader_collect_expr(e, n->var_def.expr, depth + 1);
    }
    case NS_AST_JUMP_STMT: return ns_shader_collect_expr(e, n->jump_stmt.expr, depth + 1);
    case NS_AST_IF_STMT: {
        // A match lowers to an else-if chain. Its arms are siblings, so a
        // long lookup table must not consume the shader nesting budget.
        for (;;) {
            ns_shader_try(ns_shader_collect_expr(e, n->if_stmt.condition, depth + 1));
            ns_shader_try(ns_shader_collect_stmt(e, n->if_stmt.body, depth + 1));
            i32 next = n->if_stmt.else_body;
            if (!next || e->ctx->nodes[next].type != NS_AST_IF_STMT)
                return ns_shader_collect_stmt(e, next, depth + 1);
            n = &e->ctx->nodes[next];
        }
    }
    case NS_AST_FOR_STMT: {
        ns_ast_t *gen = &e->ctx->nodes[n->for_stmt.generator];
        ns_shader_try(ns_shader_collect_expr(e, gen->gen_expr.from, depth + 1));
        ns_shader_try(ns_shader_collect_expr(e, gen->gen_expr.to, depth + 1));
        return ns_shader_collect_stmt(e, n->for_stmt.body, depth + 1);
    }
    case NS_AST_LOOP_STMT:
        ns_shader_try(ns_shader_collect_expr(e, n->loop_stmt.condition, depth + 1));
        return ns_shader_collect_stmt(e, n->loop_stmt.body, depth + 1);
    default: return ns_shader_collect_expr(e, i, depth + 1); // expression statement
    }
}

static ns_return_void ns_shader_collect_fn(ns_shader_emit *e, i32 fn_index, i32 call_site) {
    ns_symbol *s = &e->vm->symbols[fn_index];
    ns_bool is_entry = call_site == 0;
    const ns_shader_fn_use *cached = ns_null;
    if (!is_entry) {
        for (i32 k = 0, l = (i32)ns_array_length(e->entries); k < l; ++k) {
            if (e->entries[k].fn_index == fn_index)
                return ns_return_error(void, ns_shader_loc(e, &e->ctx->nodes[call_site]), NS_ERR_EVAL, "shader: a shader entry fn cannot be called from another shader fn.");
        }
        if (ns_shader_index_in(e->fn_visit, fn_index))
            return ns_return_error(void, ns_shader_loc(e, &e->ctx->nodes[call_site]), NS_ERR_EVAL, "shader: recursive fn calls are not supported in shaders.");

        // Each active caller contributes one edge. Include the cached suffix
        // so visiting a shared helper first cannot hide an overlong path.
        cached = ns_shader_find_use(e, fn_index);
        if (ns_array_length(e->fn_visit) + (cached ? cached->max_calls : 0) > NS_SHADER_MAX_DEPTH)
            return ns_return_error(void, ns_shader_loc(e, &e->ctx->nodes[call_site]), NS_ERR_EVAL, "shader: call nesting too deep.");
    }

    i32 calls;
    if (cached) {
        ns_shader_set_use_mask(e, ns_shader_use_mask(e) | cached->mask);
        ns_shader_merge_storage_buffers(&e->storage_buffers, cached->storage_buffers);
        calls = cached->max_calls;
    } else {
        if (s->type != NS_SYMBOL_FN || s->fn.fn.t.ref || s->fn.body == 0) {
            snprintf(ns_shader_err, sizeof(ns_shader_err), "shader: `%.*s` is not a transpilable fn (native ref fns have no body).", s->name.len, s->name.data);
            return ns_return_error(void, ns_code_loc_nil, NS_ERR_EVAL, ns_shader_err);
        }
        i32 outer = e->max_calls;
        e->max_calls = 0;
        ns_ast_ctx *outer_ctx = ns_shader_enter_unit(e, s);
        ns_return_void collected = ns_shader_collect_fn_body(e, fn_index, is_entry);
        e->ctx = outer_ctx;
        calls = e->max_calls;
        e->max_calls = outer;
        if (ns_return_is_error(collected)) return collected;
    }
    if (!is_entry && calls + 1 > e->max_calls) e->max_calls = calls + 1;
    return ns_return_ok_void;
}

static ns_return_void ns_shader_collect_fn_body(ns_shader_emit *e, i32 fn_index, ns_bool is_entry) {
    ns_symbol *s = &e->vm->symbols[fn_index];
    if (!e->control_only) {
        ns_ast_t *fn_node = &e->ctx->nodes[s->fn.ast];
        ns_code_loc loc = ns_shader_loc(e, fn_node);
        ns_shader_try(ns_shader_collect_type(e, s->fn.ret, loc));
        for (i32 a = 0, l = (i32)ns_array_length(s->fn.args); a < l; ++a) {
            ns_shader_try(ns_shader_collect_type(e, s->fn.args[a].val.t, loc));
        }
    }

    // Collect this fn's resource usage on its own, then fold it back into the
    // caller's: what a callee reaches, its caller has to thread through.
    u32 outer = ns_shader_use_mask(e);
    i32 *outer_storage_buffers = e->storage_buffers;
    ns_shader_set_use_mask(e, 0);
    e->storage_buffers = ns_null;
    ns_array_push(e->fn_visit, fn_index);
    // AST nesting is local to the function, independent of its callers.
    ns_return_void body = ns_shader_collect_stmt(e, s->fn.body, 1);
    ns_array_set_length(e->fn_visit, ns_array_length(e->fn_visit) - 1);
    u32 used = ns_shader_use_mask(e);
    i32 *used_storage_buffers = e->storage_buffers;
    ns_shader_set_use_mask(e, outer | used);
    e->storage_buffers = outer_storage_buffers;
    ns_shader_merge_storage_buffers(&e->storage_buffers, used_storage_buffers);
    if (ns_return_is_error(body)) {
        ns_array_free(used_storage_buffers);
        return body;
    }
    ns_array_push(e->fn_uses, ((ns_shader_fn_use){.fn_index = fn_index, .max_calls = e->max_calls,
                                                   .mask = used, .storage_buffers = used_storage_buffers}));

    if (!is_entry) ns_array_push(e->fns, fn_index); // post-order: callees first
    return ns_return_ok_void;
}

// ---------------------------------------------------------------------------
// expression emission
// ---------------------------------------------------------------------------
static ns_return_void ns_shader_emit_desig(ns_shader_emit *e, ns_ast_t *n, ns_str *dst) {
    ns_code_loc loc = ns_shader_loc(e, n);
    i32 st_index = ns_shader_struct_index(e->vm, n->desig_expr.name.val);
    if (st_index < 0) {
        snprintf(ns_shader_err, sizeof(ns_shader_err), "shader: unknown struct `%.*s`.", n->desig_expr.name.val.len, n->desig_expr.name.val.data);
        return ns_return_error(void, loc, NS_ERR_EVAL, ns_shader_err);
    }
    ns_symbol *s = &e->vm->symbols[st_index];
    i32 dim = ns_shader_is_simd(s) ? ns_shader_simd_dim(s->name) : 0;
    if (dim == 16) return ns_return_error(void, loc, NS_ERR_EVAL, "shader: mat4 designated init is not supported yet.");

    // per struct field (declaration order): the matching field expr node, or 0
    i32 field_count = (i32)ns_array_length(s->st.fields);
    i32 provided[64];
    if (field_count > 64) return ns_return_error(void, loc, NS_ERR_EVAL, "shader: too many struct fields.");
    for (i32 f = 0; f < field_count; ++f) provided[f] = 0;
    i32 fi = n->next;
    for (i32 f = 0; f < n->desig_expr.count; ++f) {
        ns_ast_t *field = &e->ctx->nodes[fi];
        ns_bool found = false;
        if (n->desig_expr.positional) {
            if (f < field_count) {
                provided[f] = field->field_def.expr;
                found = true;
            }
        } else {
            for (i32 k = 0; k < field_count; ++k) {
                if (ns_str_equals(s->st.fields[k].name, field->field_def.name.val)) {
                    provided[k] = field->field_def.expr;
                    found = true;
                    break;
                }
            }
        }
        if (!found) {
            snprintf(ns_shader_err, sizeof(ns_shader_err), "shader: `%.*s` has no field `%.*s`.", s->name.len, s->name.data, field->field_def.name.val.len,
                     field->field_def.name.val.data);
            return ns_return_error(void, loc, NS_ERR_EVAL, ns_shader_err);
        }
        fi = field->next;
    }

    if (dim >= 2 && dim <= 4) {
        // simd vector: native constructor, fields reordered to declaration order,
        // missing components zero-filled.
        ns_shader_cstr(dst, ns_shader_simd_name(e->target, dim));
        ns_shader_cstr(dst, "(");
        for (i32 f = 0; f < field_count; ++f) {
            if (f > 0) ns_shader_cstr(dst, ", ");
            if (provided[f]) {
                ns_shader_try(ns_shader_emit_expr(e, provided[f], dst));
            } else {
                ns_shader_cstr(dst, "0.0");
            }
        }
        ns_shader_cstr(dst, ")");
        return ns_return_ok_void;
    }

    // WGSL supports native struct value constructors directly inline, avoiding
    // hoisted mutable `var ns_tN` temporaries and field-by-field writes.
    if (e->target == NS_SHADER_WGSL) {
        ns_shader_emit_ident(e, dst, s->name);
        ns_shader_cstr(dst, "(");
        for (i32 f = 0; f < field_count; ++f) {
            if (f > 0) ns_shader_cstr(dst, ", ");
            if (provided[f]) {
                ns_shader_try(ns_shader_emit_delimited_expr(e, provided[f], dst));
            } else {
                ns_shader_try(ns_shader_zero_value(e, s->st.fields[f].t, dst, loc));
            }
        }
        ns_shader_cstr(dst, ")");
        return ns_return_ok_void;
    }

    // user struct: hoist a temp (HLSL has no struct constructors), assign fields.
    i32 tmp = e->tmp_id++;
    ns_str decl = {.data = ns_null, .len = 0, .dynamic = true};
    ns_shader_pad(&decl, e->indent);
    if (e->target == NS_SHADER_WGSL) ns_shader_cstr(&decl, "var ns_t");
    else ns_shader_emit_ident(e, &decl, s->name);
    if (e->target != NS_SHADER_WGSL) ns_shader_cstr(&decl, " ns_t");
    ns_shader_i32(&decl, tmp);
    if (e->target == NS_SHADER_WGSL) {
        ns_shader_cstr(&decl, ": ");
        ns_shader_emit_ident(e, &decl, s->name);
    }
    ns_shader_cstr(&decl, ";\n");
    for (i32 f = 0; f < field_count; ++f) {
        ns_shader_pad(&decl, e->indent);
        ns_shader_cstr(&decl, "ns_t");
        ns_shader_i32(&decl, tmp);
        ns_shader_cstr(&decl, ".");
        ns_shader_emit_ident(e, &decl, s->st.fields[f].name);
        ns_shader_cstr(&decl, " = ");
        if (provided[f]) {
            ns_return_void r = ns_shader_emit_expr(e, provided[f], &decl);
            if (ns_return_is_error(r)) {
                ns_array_free(decl.data);
                return r;
            }
        } else {
            ns_return_void r = ns_shader_zero_value(e, s->st.fields[f].t, &decl, loc);
            if (ns_return_is_error(r)) {
                ns_array_free(decl.data);
                return r;
            }
        }
        ns_shader_cstr(&decl, ";\n");
    }
    ns_shader_str(&e->pre, decl);
    ns_array_free(decl.data);

    ns_shader_cstr(dst, "ns_t");
    ns_shader_i32(dst, tmp);
    return ns_return_ok_void;
}

// Emit a folded `lit` constant. Enums lower to their underlying integer, and
// floats always carry a decimal point because GLSL does not convert an integer
// literal to float implicitly.
static ns_return_void ns_shader_emit_lit(ns_shader_emit *e, ns_symbol *s, ns_code_loc loc, ns_str *dst) {
    ns_type t = ns_enum_underlying_type(e->vm, s->val.t);
    char literal[64];
    i32 len;
    if (ns_type_is(t, NS_TYPE_BOOL)) {
        ns_shader_cstr(dst, s->val.b ? "true" : "false");
        return ns_return_ok_void;
    }
    // Each width reads its own union member; the value carries no wider
    // representation to convert from.
    ns_value v = s->val;
    v.t = t;
    switch (t.type) {
    case NS_TYPE_I8: len = snprintf(literal, sizeof(literal), "%d", (i32)ns_eval_number_i8(e->vm, v)); break;
    case NS_TYPE_I16: len = snprintf(literal, sizeof(literal), "%d", (i32)ns_eval_number_i16(e->vm, v)); break;
    case NS_TYPE_I32: len = snprintf(literal, sizeof(literal), "%d", ns_eval_number_i32(e->vm, v)); break;
    case NS_TYPE_I64: len = snprintf(literal, sizeof(literal), "%lld", (long long)ns_eval_number_i64(e->vm, v)); break;
    case NS_TYPE_U8: len = snprintf(literal, sizeof(literal), "%u", (u32)ns_eval_number_u8(e->vm, v)); break;
    case NS_TYPE_FP4: len = snprintf(literal, sizeof(literal), "%uu", (u32)ns_eval_number_u8(e->vm, v)); break;
    case NS_TYPE_U16: len = snprintf(literal, sizeof(literal), "%u", (u32)ns_eval_number_u16(e->vm, v)); break;
    case NS_TYPE_U32: len = snprintf(literal, sizeof(literal), "%u", ns_eval_number_u32(e->vm, v)); break;
    case NS_TYPE_U64: len = snprintf(literal, sizeof(literal), "%llu", (unsigned long long)ns_eval_number_u64(e->vm, v)); break;
    case NS_TYPE_F32: len = snprintf(literal, sizeof(literal), "%.9g", (f64)ns_eval_number_f32(e->vm, v)); break;
    case NS_TYPE_F64: len = snprintf(literal, sizeof(literal), "%.17g", ns_eval_number_f64(e->vm, v)); break;
    default:
        return ns_return_error(void, loc, NS_ERR_EVAL, "shader: only number, bool and enum lit values are supported in shader fns.");
    }
    // GLSL has no implicit int-to-float conversion, so a float value always
    // carries a decimal point.
    if (ns_type_is(t, NS_TYPE_F32) || ns_type_is(t, NS_TYPE_F64)) {
        if (len > 0 && !strpbrk(literal, ".eEnN") && len + 2 < (i32)sizeof(literal)) {
            len += snprintf(literal + len, sizeof(literal) - (szt)len, ".0");
        }
    }
    ns_str_append_len(dst, literal, len);
    return ns_return_ok_void;
}

static ns_bool ns_shader_wgsl_is_bitwise(ns_str op) {
    return ns_str_equals_STR(op, "&") || ns_str_equals_STR(op, "|") || ns_str_equals_STR(op, "^");
}

static ns_bool ns_shader_wgsl_is_shift(ns_str op) {
    return ns_str_equals_STR(op, "<<") || ns_str_equals_STR(op, ">>");
}

static i32 ns_shader_wgsl_prec(ns_str op) {
    if (ns_str_equals_STR(op, "||")) return 1;
    if (ns_str_equals_STR(op, "&&")) return 2;
    if (ns_str_equals_STR(op, "|")) return 3;
    if (ns_str_equals_STR(op, "^")) return 4;
    if (ns_str_equals_STR(op, "&")) return 5;
    if (ns_str_equals_STR(op, "==") || ns_str_equals_STR(op, "!=") ||
        ns_str_equals_STR(op, "===") || ns_str_equals_STR(op, "!==")) return 6;
    if (ns_str_equals_STR(op, "<") || ns_str_equals_STR(op, "<=") ||
        ns_str_equals_STR(op, ">") || ns_str_equals_STR(op, ">=")) return 7;
    if (ns_str_equals_STR(op, "<<") || ns_str_equals_STR(op, ">>")) return 8;
    if (ns_str_equals_STR(op, "+") || ns_str_equals_STR(op, "-")) return 9;
    if (ns_str_equals_STR(op, "*") || ns_str_equals_STR(op, "/") || ns_str_equals_STR(op, "%")) return 10;
    return 0;
}

static ns_bool ns_shader_wgsl_same_scalar(ns_vm *vm, ns_type a, ns_type b) {
    a = ns_enum_underlying_type(vm, a);
    b = ns_enum_underlying_type(vm, b);
    if (ns_type_is_float(a) && ns_type_is_float(b)) return true;
    if ((a.type == NS_TYPE_I8 || a.type == NS_TYPE_I16 || a.type == NS_TYPE_I32) &&
        (b.type == NS_TYPE_I8 || b.type == NS_TYPE_I16 || b.type == NS_TYPE_I32)) return true;
    if ((a.type == NS_TYPE_U8 || a.type == NS_TYPE_U16 || a.type == NS_TYPE_U32) &&
        (b.type == NS_TYPE_U8 || b.type == NS_TYPE_U16 || b.type == NS_TYPE_U32)) return true;
    if (ns_type_is(a, NS_TYPE_BOOL) && ns_type_is(b, NS_TYPE_BOOL)) return true;
    return false;
}

typedef enum ns_shader_trivial_builtin {
    NS_SHADER_TRIVIAL_NONE = 0,
    NS_SHADER_TRIVIAL_MIN,
    NS_SHADER_TRIVIAL_MAX,
    NS_SHADER_TRIVIAL_ABS,
    NS_SHADER_TRIVIAL_CLAMP,
    NS_SHADER_TRIVIAL_FRACT,
    NS_SHADER_TRIVIAL_MIX,
} ns_shader_trivial_builtin;

static i32 ns_shader_unwrap_expr(ns_ast_ctx *ctx, i32 node) {
    while (node > 0 && ctx->nodes[node].type == NS_AST_EXPR) node = ctx->nodes[node].expr.body;
    return node;
}

static ns_bool ns_shader_wgsl_can_elide_cast(ns_shader_emit *e, i32 node) {
    if (e->target != NS_SHADER_WGSL || node <= 0) return false;
    ns_ast_t *n = &e->ctx->nodes[node];
    if (n->type != NS_AST_CAST_EXPR) return false;
    ns_return_type rt = ns_vm_parse_type_by_token(e->vm, n->cast_expr.type, ns_shader_loc(e, n));
    if (ns_return_is_error(rt)) return false;
    ns_type t = ns_enum_underlying_type(e->vm, rt.r);
    ns_type src_t = ns_enum_underlying_type(e->vm, ns_shader_infer(e, n->cast_expr.expr));
    if (ns_type_is_fp4(t) || ns_type_is_fp4(src_t)) return false;
    if (!ns_type_is_number(t) && !ns_type_is(t, NS_TYPE_BOOL)) return false;
    if (ns_type_is_unknown(src_t) || !ns_shader_wgsl_same_scalar(e->vm, src_t, t)) return false;
    i32 inner = ns_shader_unwrap_expr(e->ctx, n->cast_expr.expr);
    ns_ast_t *in_node = &e->ctx->nodes[inner];
    ns_bool is_lit = in_node->type == NS_AST_PRIMARY_EXPR &&
                     (in_node->primary_expr.token.type == NS_TOKEN_INT_LITERAL ||
                      in_node->primary_expr.token.type == NS_TOKEN_FLT_LITERAL ||
                      in_node->primary_expr.token.type == NS_TOKEN_TRUE ||
                      in_node->primary_expr.token.type == NS_TOKEN_FALSE ||
                      (in_node->primary_expr.token.type == NS_TOKEN_IDENTIFIER &&
                       ns_shader_lit_symbol(e, in_node->primary_expr.token.val) != ns_null));
    return !is_lit;
}

static i32 ns_shader_wgsl_unwrap_transparent(ns_shader_emit *e, i32 node) {
    while (node > 0) {
        if (e->ctx->nodes[node].type == NS_AST_EXPR) {
            node = e->ctx->nodes[node].expr.body;
        } else if (ns_shader_wgsl_can_elide_cast(e, node)) {
            node = e->ctx->nodes[node].cast_expr.expr;
        } else {
            break;
        }
    }
    return node;
}

static ns_bool ns_shader_wgsl_needs_parens(ns_shader_emit *e, i32 child_node, ns_str parent_op, ns_bool is_right) {
    child_node = ns_shader_wgsl_unwrap_transparent(e, child_node);
    ns_ast_t *child = &e->ctx->nodes[child_node];
    if (child->type != NS_AST_BINARY_EXPR) return false;
    ns_str cop = child->binary_expr.op.val;
    if (ns_str_equals_STR(cop, "===")) cop = ns_str_cstr("==");
    else if (ns_str_equals_STR(cop, "!==")) cop = ns_str_cstr("!=");
    i32 pp = ns_shader_wgsl_prec(parent_op);
    i32 cp = ns_shader_wgsl_prec(cop);
    if (pp == 0 || cp == 0) return true;
    // WGSL requires explicit parens whenever bitwise ops mix with other binary ops.
    if (ns_shader_wgsl_is_bitwise(parent_op) || ns_shader_wgsl_is_bitwise(cop)) {
        if (!ns_str_equals(parent_op, cop) || is_right) return true;
        return false;
    }
    // WGSL shift_expression operands must be unary_expression (cannot contain
    // unparenthesized binary/shift subexpressions, nor sit unparenthesized in
    // surrounding binary ops).
    if (ns_shader_wgsl_is_shift(parent_op) || ns_shader_wgsl_is_shift(cop)) {
        return true;
    }
    // WGSL forbids unparenthesized chained equality/relational comparisons.
    if ((pp == 6 || pp == 7) && (cp == 6 || cp == 7)) return true;
    // Mixing && and || requires parens in WGSL for clarity and spec compliance.
    if ((ns_str_equals_STR(parent_op, "&&") && ns_str_equals_STR(cop, "||")) ||
        (ns_str_equals_STR(parent_op, "||") && ns_str_equals_STR(cop, "&&"))) return true;
    if (cp < pp) return true;
    if (cp == pp && is_right) {
        // Only +, *, &&, || are safely associative without changing grouping.
        if (!ns_str_equals_STR(parent_op, "+") && !ns_str_equals_STR(parent_op, "*") &&
            !ns_str_equals_STR(parent_op, "&&") && !ns_str_equals_STR(parent_op, "||")) {
            return true;
        }
        // Keep parens when mixing + and - at the same precedence on RHS.
        if (!ns_str_equals(parent_op, cop)) return true;
    }
    if (cp == pp && !is_right && ns_str_equals_STR(parent_op, "/") && ns_str_equals_STR(cop, "*")) return false;
    if (cp == pp && !is_right && !ns_str_equals(parent_op, cop) &&
        (ns_str_equals_STR(parent_op, "-") || ns_str_equals_STR(parent_op, "/") || ns_str_equals_STR(parent_op, "%"))) {
        return false;
    }
    return false;
}

static i32 ns_shader_unwrap_identity_float(ns_shader_emit *e, i32 node) {
    node = ns_shader_unwrap_expr(e->ctx, node);
    while (node > 0 && e->ctx->nodes[node].type == NS_AST_CAST_EXPR) {
        ns_ast_t *c = &e->ctx->nodes[node];
        ns_return_type rt = ns_vm_parse_type_by_token(e->vm, c->cast_expr.type, ns_code_loc_nil);
        if (ns_return_is_error(rt) || !ns_type_is_float(ns_enum_underlying_type(e->vm, rt.r))) break;
        ns_type st = ns_enum_underlying_type(e->vm, ns_shader_infer(e, c->cast_expr.expr));
        if (!ns_type_is_float(st)) break;
        node = ns_shader_unwrap_expr(e->ctx, c->cast_expr.expr);
    }
    return node;
}

static ns_bool ns_shader_is_ident_named(ns_ast_ctx *ctx, i32 node, ns_str name) {
    node = ns_shader_unwrap_expr(ctx, node);
    if (node <= 0) return false;
    ns_ast_t *n = &ctx->nodes[node];
    return n->type == NS_AST_PRIMARY_EXPR && n->primary_expr.token.type == NS_TOKEN_IDENTIFIER &&
           ns_str_equals(n->primary_expr.token.val, name);
}

static ns_bool ns_shader_is_zero_lit(ns_ast_ctx *ctx, i32 node) {
    node = ns_shader_unwrap_expr(ctx, node);
    if (node <= 0) return false;
    ns_ast_t *n = &ctx->nodes[node];
    if (n->type != NS_AST_PRIMARY_EXPR) return false;
    ns_token_t t = n->primary_expr.token;
    if (t.type == NS_TOKEN_INT_LITERAL) return ns_str_equals_STR(ns_shader_literal_body(t), "0");
    if (t.type == NS_TOKEN_FLT_LITERAL) {
        ns_str b = ns_shader_literal_body(t);
        return ns_str_equals_STR(b, "0.0") || ns_str_equals_STR(b, "0.");
    }
    return false;
}

static ns_bool ns_shader_is_neg_ident(ns_ast_ctx *ctx, i32 node, ns_str name) {
    node = ns_shader_unwrap_expr(ctx, node);
    if (node <= 0) return false;
    ns_ast_t *n = &ctx->nodes[node];
    if (n->type == NS_AST_UNARY_EXPR && ns_str_equals_STR(n->unary_expr.op.val, "-")) {
        return ns_shader_is_ident_named(ctx, n->unary_expr.expr, name);
    }
    if (n->type == NS_AST_BINARY_EXPR && ns_str_equals_STR(n->binary_expr.op.val, "-")) {
        return ns_shader_is_zero_lit(ctx, n->binary_expr.left) &&
               ns_shader_is_ident_named(ctx, n->binary_expr.right, name);
    }
    return false;
}

static i32 ns_shader_single_return_expr(ns_ast_ctx *ctx, i32 stmt) {
    if (stmt <= 0) return 0;
    ns_ast_t *n = &ctx->nodes[stmt];
    if (n->type == NS_AST_COMPOUND_STMT) {
        if (n->compound_stmt.count != 1) return 0;
        n = &ctx->nodes[n->next];
    }
    if (n->type == NS_AST_JUMP_STMT && ns_str_equals_STR(n->jump_stmt.label.val, "return")) {
        return n->jump_stmt.expr;
    }
    return 0;
}

static ns_shader_trivial_builtin ns_shader_match_wgsl_builtin(ns_shader_emit *e, i32 fn_index) {
    if (e->target != NS_SHADER_WGSL) return NS_SHADER_TRIVIAL_NONE;
    if (ns_shader_fn_mask(e, fn_index) != 0) return NS_SHADER_TRIVIAL_NONE;
    if (ns_array_length(ns_shader_fn_storage_buffers(e, fn_index)) != 0) return NS_SHADER_TRIVIAL_NONE;
    ns_symbol *s = &e->vm->symbols[fn_index];
    if (s->type != NS_SYMBOL_FN || s->fn.fn.t.ref || s->fn.body == 0) return NS_SHADER_TRIVIAL_NONE;
    ns_type ret = ns_enum_underlying_type(e->vm, s->fn.ret);
    if (!ns_type_is_number(ret) || ns_type_is_fp4(ret) || ret.type == NS_TYPE_I64 || ret.type == NS_TYPE_U64) {
        return NS_SHADER_TRIVIAL_NONE;
    }
    i32 argc = (i32)ns_array_length(s->fn.args);
    if (argc < 1 || argc > 3) return NS_SHADER_TRIVIAL_NONE;
    for (i32 a = 0; a < argc; ++a) {
        ns_type at = ns_enum_underlying_type(e->vm, s->fn.args[a].val.t);
        if (!ns_shader_wgsl_same_scalar(e->vm, at, ret)) return NS_SHADER_TRIVIAL_NONE;
    }

    ns_ast_ctx *outer = ns_shader_enter_unit(e, s);
    ns_shader_local *saved_locals = e->locals;
    e->locals = ns_null;
    for (i32 a = 0; a < argc; ++a) {
        ns_array_push(e->locals, ((ns_shader_local){.name = s->fn.args[a].name, .t = s->fn.args[a].val.t}));
    }

    ns_shader_trivial_builtin matched = NS_SHADER_TRIVIAL_NONE;
    ns_ast_t *body = &e->ctx->nodes[s->fn.body];
    if (body->type == NS_AST_COMPOUND_STMT) {
        i32 sc = body->compound_stmt.count;
        i32 st[3] = {0, 0, 0};
        i32 cur = body->next;
        for (i32 k = 0; k < sc && k < 3; ++k) {
            st[k] = cur;
            cur = e->ctx->nodes[cur].next;
        }
        if (argc == 1 && sc == 1) {
            // fn fract_f32(x) { return x - floor(x) }
            i32 rx = ns_shader_single_return_expr(e->ctx, st[0]);
            rx = ns_shader_unwrap_identity_float(e, rx);
            if (ns_type_is_float(ret) && rx > 0 && e->ctx->nodes[rx].type == NS_AST_BINARY_EXPR &&
                ns_str_equals_STR(e->ctx->nodes[rx].binary_expr.op.val, "-")) {
                ns_ast_t *bin = &e->ctx->nodes[rx];
                ns_str x = s->fn.args[0].name;
                i32 rhs = ns_shader_unwrap_identity_float(e, bin->binary_expr.right);
                if (ns_shader_is_ident_named(e->ctx, bin->binary_expr.left, x) && rhs > 0 &&
                    e->ctx->nodes[rhs].type == NS_AST_CALL_EXPR && e->ctx->nodes[rhs].call_expr.arg_count == 1) {
                    ns_ast_t *callee = &e->ctx->nodes[e->ctx->nodes[rhs].call_expr.callee];
                    if (callee->type == NS_AST_PRIMARY_EXPR && ns_str_equals_STR(callee->primary_expr.token.val, "floor")) {
                        i32 arg0 = ns_shader_unwrap_identity_float(e, e->ctx->nodes[rhs].next);
                        if (ns_shader_is_ident_named(e->ctx, arg0, x)) matched = NS_SHADER_TRIVIAL_FRACT;
                    }
                }
            }
        } else if (argc == 1 && sc == 2 && e->ctx->nodes[st[0]].type == NS_AST_IF_STMT &&
                   e->ctx->nodes[st[0]].if_stmt.else_body == 0) {
            // fn abs_f32(x) { if x < 0 { return -x } return x }
            ns_ast_t *ifs = &e->ctx->nodes[st[0]];
            i32 cond = ns_shader_unwrap_expr(e->ctx, ifs->if_stmt.condition);
            i32 r_then = ns_shader_single_return_expr(e->ctx, ifs->if_stmt.body);
            i32 r_end = ns_shader_single_return_expr(e->ctx, st[1]);
            ns_str x = s->fn.args[0].name;
            if (cond > 0 && r_then > 0 && r_end > 0 && e->ctx->nodes[cond].type == NS_AST_BINARY_EXPR) {
                ns_str op = e->ctx->nodes[cond].binary_expr.op.val;
                i32 cl = e->ctx->nodes[cond].binary_expr.left;
                i32 cr = e->ctx->nodes[cond].binary_expr.right;
                ns_bool lt_zero = (ns_str_equals_STR(op, "<") || ns_str_equals_STR(op, "<=")) &&
                                  ns_shader_is_ident_named(e->ctx, cl, x) && ns_shader_is_zero_lit(e->ctx, cr);
                ns_bool zero_gt = (ns_str_equals_STR(op, ">") || ns_str_equals_STR(op, ">=")) &&
                                  ns_shader_is_zero_lit(e->ctx, cl) && ns_shader_is_ident_named(e->ctx, cr, x);
                if ((lt_zero || zero_gt) && ns_shader_is_neg_ident(e->ctx, r_then, x) &&
                    ns_shader_is_ident_named(e->ctx, r_end, x)) {
                    matched = NS_SHADER_TRIVIAL_ABS;
                }
            }
        } else if (argc == 2 && sc == 2 && e->ctx->nodes[st[0]].type == NS_AST_IF_STMT &&
                   e->ctx->nodes[st[0]].if_stmt.else_body == 0) {
            // fn min/max(a, b) { if a < b { return a } return b }
            ns_ast_t *ifs = &e->ctx->nodes[st[0]];
            i32 cond = ns_shader_unwrap_expr(e->ctx, ifs->if_stmt.condition);
            i32 r_then = ns_shader_single_return_expr(e->ctx, ifs->if_stmt.body);
            i32 r_end = ns_shader_single_return_expr(e->ctx, st[1]);
            ns_str a = s->fn.args[0].name;
            ns_str b = s->fn.args[1].name;
            if (cond > 0 && r_then > 0 && r_end > 0 && e->ctx->nodes[cond].type == NS_AST_BINARY_EXPR) {
                ns_str op = e->ctx->nodes[cond].binary_expr.op.val;
                i32 cl = e->ctx->nodes[cond].binary_expr.left;
                i32 cr = e->ctx->nodes[cond].binary_expr.right;
                ns_bool a_op_b = ns_shader_is_ident_named(e->ctx, cl, a) && ns_shader_is_ident_named(e->ctx, cr, b);
                ns_bool b_op_a = ns_shader_is_ident_named(e->ctx, cl, b) && ns_shader_is_ident_named(e->ctx, cr, a);
                ns_bool is_lt = ns_str_equals_STR(op, "<") || ns_str_equals_STR(op, "<=");
                ns_bool is_gt = ns_str_equals_STR(op, ">") || ns_str_equals_STR(op, ">=");
                ns_bool ret_a_then_b = ns_shader_is_ident_named(e->ctx, r_then, a) && ns_shader_is_ident_named(e->ctx, r_end, b);
                ns_bool ret_b_then_a = ns_shader_is_ident_named(e->ctx, r_then, b) && ns_shader_is_ident_named(e->ctx, r_end, a);
                if ((a_op_b && is_lt && ret_a_then_b) || (b_op_a && is_gt && ret_a_then_b) ||
                    (a_op_b && is_gt && ret_b_then_a) || (b_op_a && is_lt && ret_b_then_a)) {
                    matched = NS_SHADER_TRIVIAL_MIN;
                } else if ((a_op_b && is_gt && ret_a_then_b) || (b_op_a && is_lt && ret_a_then_b) ||
                           (a_op_b && is_lt && ret_b_then_a) || (b_op_a && is_gt && ret_b_then_a)) {
                    matched = NS_SHADER_TRIVIAL_MAX;
                }
            }
        } else if (argc == 3 && sc == 1 && ns_type_is_float(ret)) {
            // fn mix_f32(a, b, t) { return a + (b - a) * t }
            i32 rx = ns_shader_unwrap_expr(e->ctx, ns_shader_single_return_expr(e->ctx, st[0]));
            ns_str a = s->fn.args[0].name, b = s->fn.args[1].name, t = s->fn.args[2].name;
            if (rx > 0 && e->ctx->nodes[rx].type == NS_AST_BINARY_EXPR &&
                ns_str_equals_STR(e->ctx->nodes[rx].binary_expr.op.val, "+")) {
                i32 al = e->ctx->nodes[rx].binary_expr.left;
                i32 ar = ns_shader_unwrap_expr(e->ctx, e->ctx->nodes[rx].binary_expr.right);
                if (ns_shader_is_ident_named(e->ctx, al, a) && ar > 0 && e->ctx->nodes[ar].type == NS_AST_BINARY_EXPR &&
                    ns_str_equals_STR(e->ctx->nodes[ar].binary_expr.op.val, "*")) {
                    i32 ml = ns_shader_unwrap_expr(e->ctx, e->ctx->nodes[ar].binary_expr.left);
                    i32 mr = ns_shader_unwrap_expr(e->ctx, e->ctx->nodes[ar].binary_expr.right);
                    i32 sub = 0;
                    if (ns_shader_is_ident_named(e->ctx, mr, t)) sub = ml;
                    else if (ns_shader_is_ident_named(e->ctx, ml, t)) sub = mr;
                    if (sub > 0 && e->ctx->nodes[sub].type == NS_AST_BINARY_EXPR &&
                        ns_str_equals_STR(e->ctx->nodes[sub].binary_expr.op.val, "-") &&
                        ns_shader_is_ident_named(e->ctx, e->ctx->nodes[sub].binary_expr.left, b) &&
                        ns_shader_is_ident_named(e->ctx, e->ctx->nodes[sub].binary_expr.right, a)) {
                        matched = NS_SHADER_TRIVIAL_MIX;
                    }
                }
            }
        } else if (argc == 3 && sc == 3 &&
                   e->ctx->nodes[st[0]].type == NS_AST_IF_STMT && e->ctx->nodes[st[0]].if_stmt.else_body == 0 &&
                   e->ctx->nodes[st[1]].type == NS_AST_IF_STMT && e->ctx->nodes[st[1]].if_stmt.else_body == 0) {
            // fn clamp_f32(v, lo, hi) { if v < lo { return lo } if v > hi { return hi } return v }
            ns_str v = s->fn.args[0].name, lo = s->fn.args[1].name, hi = s->fn.args[2].name;
            ns_ast_t *i0 = &e->ctx->nodes[st[0]], *i1 = &e->ctx->nodes[st[1]];
            i32 c0 = ns_shader_unwrap_expr(e->ctx, i0->if_stmt.condition);
            i32 c1 = ns_shader_unwrap_expr(e->ctx, i1->if_stmt.condition);
            i32 r0 = ns_shader_single_return_expr(e->ctx, i0->if_stmt.body);
            i32 r1 = ns_shader_single_return_expr(e->ctx, i1->if_stmt.body);
            i32 r2 = ns_shader_single_return_expr(e->ctx, st[2]);
            if (c0 > 0 && c1 > 0 && r0 > 0 && r1 > 0 && r2 > 0 &&
                e->ctx->nodes[c0].type == NS_AST_BINARY_EXPR && e->ctx->nodes[c1].type == NS_AST_BINARY_EXPR &&
                ns_shader_is_ident_named(e->ctx, r2, v)) {
                ns_str o0 = e->ctx->nodes[c0].binary_expr.op.val;
                ns_str o1 = e->ctx->nodes[c1].binary_expr.op.val;
                ns_bool ok_lo = (ns_str_equals_STR(o0, "<") || ns_str_equals_STR(o0, "<=")) &&
                                ns_shader_is_ident_named(e->ctx, e->ctx->nodes[c0].binary_expr.left, v) &&
                                ns_shader_is_ident_named(e->ctx, e->ctx->nodes[c0].binary_expr.right, lo) &&
                                ns_shader_is_ident_named(e->ctx, r0, lo);
                ns_bool ok_hi = (ns_str_equals_STR(o1, ">") || ns_str_equals_STR(o1, ">=")) &&
                                ns_shader_is_ident_named(e->ctx, e->ctx->nodes[c1].binary_expr.left, v) &&
                                ns_shader_is_ident_named(e->ctx, e->ctx->nodes[c1].binary_expr.right, hi) &&
                                ns_shader_is_ident_named(e->ctx, r1, hi);
                if (ok_lo && ok_hi) matched = NS_SHADER_TRIVIAL_CLAMP;
            }
        }
    }

    ns_array_free(e->locals);
    e->locals = saved_locals;
    e->ctx = outer;
    return matched;
}

// A switch would capture an enclosing loop's break. Restrict it to
// single-return arms. Other control flow uses the checked decision tree.
static ns_bool ns_shader_can_switch(ns_shader_emit *e, ns_ast_t *n) {
    ns_match_plan *p = n->match_expr.plan;
    if (!p || p->ranges || p->strings || !p->width || p->count > 256 || e->debug_entry) return false;
    ns_type t = ns_enum_underlying_type(e->vm, e->ctx->nodes[n->match_expr.key].var_def.rt);
    if (t.type != NS_TYPE_I32 && t.type != NS_TYPE_U32) return false;
    if (!ns_shader_single_return_expr(e->ctx, p->fallback)) return false;
    for (i32 i = 0; i < p->count; ++i)
        if (!ns_shader_single_return_expr(e->ctx, p->cases[i].arm)) return false;
    return true;
}

static ns_return_void ns_shader_emit_block(ns_shader_emit *e, i32 i);

static ns_return_void ns_shader_emit_switch(ns_shader_emit *e, ns_ast_t *n) {
    ns_match_plan *p = n->match_expr.plan;
    ns_ast_t *key = &e->ctx->nodes[n->match_expr.key];
    ns_type t = ns_enum_underlying_type(e->vm, key->var_def.rt);
    ns_shader_pad(&e->out, e->indent);
    ns_shader_cstr(&e->out, "switch (");
    ns_shader_emit_ident(e, &e->out, key->var_def.name.val);
    ns_shader_cstr(&e->out, ") {\n");
    e->indent++;
    for (i32 i = 0; i <= p->count; ++i) {
        ns_shader_pad(&e->out, e->indent);
        i32 body = p->fallback;
        if (i < p->count) {
            u32 bits = (u32)p->cases[i].lo;
            char label[48];
            if (t.type == NS_TYPE_U32) snprintf(label, sizeof(label), "case %uu: ", bits);
            else if (bits == 0x80000000u) snprintf(label, sizeof(label), "case (-2147483647 - 1): ");
            else snprintf(label, sizeof(label), "case %d: ", (i32)bits);
            ns_shader_cstr(&e->out, label);
            body = p->cases[i].arm;
        } else ns_shader_cstr(&e->out, "default: ");
        ns_shader_try(ns_shader_emit_block(e, body));
        ns_shader_cstr(&e->out, "\n");
    }
    e->indent--;
    ns_shader_pad(&e->out, e->indent);
    ns_shader_cstr(&e->out, "}\n");
    return ns_return_ok_void;
}

static ns_return_void ns_shader_emit_match(ns_shader_emit *e, ns_ast_t *n) {
    i32 mark = (i32)ns_array_length(e->locals);
    ns_return_void r = ns_shader_emit_stmt(e, n->match_expr.key);
    if (!ns_return_is_error(r) && n->match_expr.result) r = ns_shader_emit_stmt(e, n->match_expr.result);
    if (!ns_return_is_error(r)) {
        if (ns_shader_can_switch(e, n)) r = ns_shader_emit_switch(e, n);
        else r = ns_shader_emit_stmt(e, n->match_expr.tree ? n->match_expr.tree : n->match_expr.branch);
    }
    ns_array_set_length(e->locals, mark);
    return r;
}

// A match on the right of && or || may emit statements. Keep those
// statements under the same short-circuit guard as the value they produce.
static ns_return_void ns_shader_emit_logic(ns_shader_emit *e, ns_ast_binary_expr op, ns_str *dst) {
    ns_str left = {.dynamic = true}, right = {.dynamic = true};
    ns_return_void r = ns_shader_emit_expr(e, op.left, &left);
    ns_str outer = e->pre;
    e->pre = (ns_str){.dynamic = true};
    e->indent++;
    if (!ns_return_is_error(r)) r = ns_shader_emit_expr(e, op.right, &right);
    e->indent--;
    ns_str inner = e->pre;
    e->pre = outer;
    if (!ns_return_is_error(r) && inner.len) {
        char name[48];
        snprintf(name, sizeof(name), "ns_cond_%d", e->tmp_id++);
        ns_shader_pad(&e->pre, e->indent);
        ns_shader_cstr(&e->pre, e->target == NS_SHADER_WGSL ? "var " : "bool ");
        ns_shader_cstr(&e->pre, name);
        ns_shader_cstr(&e->pre, " = ");
        ns_shader_str(&e->pre, left);
        ns_shader_cstr(&e->pre, ";\n");
        ns_shader_pad(&e->pre, e->indent);
        ns_shader_cstr(&e->pre, op.op.val.data[0] == '|' ? "if (!" : "if (");
        ns_shader_cstr(&e->pre, name);
        ns_shader_cstr(&e->pre, ") {\n");
        ns_shader_str(&e->pre, inner);
        ns_shader_pad(&e->pre, e->indent + 1);
        ns_shader_cstr(&e->pre, name);
        ns_shader_cstr(&e->pre, " = ");
        ns_shader_str(&e->pre, right);
        ns_shader_cstr(&e->pre, ";\n");
        ns_shader_pad(&e->pre, e->indent);
        ns_shader_cstr(&e->pre, "}\n");
        ns_shader_cstr(dst, name);
    } else if (!ns_return_is_error(r)) {
        ns_shader_cstr(dst, "((");
        ns_shader_str(dst, left);
        ns_shader_cstr(dst, ") ");
        ns_shader_str(dst, op.op.val);
        ns_shader_cstr(dst, " (");
        ns_shader_str(dst, right);
        ns_shader_cstr(dst, "))");
    }
    ns_array_free(left.data);
    ns_array_free(right.data);
    ns_array_free(inner.data);
    return r;
}

static ns_return_void ns_shader_emit_expr(ns_shader_emit *e, i32 i, ns_str *dst) {
    ns_ast_t *n = &e->ctx->nodes[i];
    ns_code_loc loc = ns_shader_loc(e, n);
    switch (n->type) {
    case NS_AST_EXPR: {
        if (n->expr.atomic) return ns_shader_emit_expr(e, n->expr.body, dst);
        ns_shader_cstr(dst, "(");
        ns_shader_try(ns_shader_emit_expr(e, n->expr.body, dst));
        ns_shader_cstr(dst, ")");
        return ns_return_ok_void;
    }
    case NS_AST_MATCH_EXPR: {
        // Emit the conditional into this statement's prelude. Nested matches
        // in an arm flush inside that arm, preserving lazy evaluation.
        ns_str outer = e->out;
        e->out = e->pre;
        e->pre = (ns_str){.dynamic = true};
        ns_return_void r = ns_shader_emit_match(e, n);
        ns_array_free(e->pre.data);
        e->pre = e->out;
        e->out = outer;
        if (!ns_return_is_error(r) && n->match_expr.result)
            ns_shader_emit_ident(e, dst, e->ctx->nodes[n->match_expr.result].var_def.name.val);
        return r;
    }
    case NS_AST_PRIMARY_EXPR: {
        switch (n->primary_expr.token.type) {
        case NS_TOKEN_INT_LITERAL:
            ns_shader_str(dst, ns_shader_literal_body(n->primary_expr.token));
            return ns_return_ok_void;
        case NS_TOKEN_FLT_LITERAL: {
            ns_token_t tok = n->primary_expr.token;
            if (tok.suffix == NS_NUM_SUFFIX_F16 || tok.suffix == NS_NUM_SUFFIX_BF16) {
                if (tok.suffix == NS_NUM_SUFFIX_BF16) ns_warn_to(stderr, "shader", "brain-float literal fallback to half.\n");
                ns_shader_cstr(dst, ns_shader_half_type(e->target));
                ns_shader_cstr(dst, "(");
                ns_shader_str(dst, ns_shader_literal_body(tok));
                ns_shader_cstr(dst, ")");
            } else {
                ns_shader_str(dst, ns_shader_literal_body(tok));
            }
            return ns_return_ok_void;
        }
        case NS_TOKEN_IDENTIFIER: {
            ns_symbol *lit = ns_shader_lit_symbol(e, n->primary_expr.token.val);
            if (lit) return ns_shader_emit_lit(e, lit, loc, dst);
            ns_shader_emit_ident(e, dst, n->primary_expr.token.val);
            return ns_return_ok_void;
        }
        case NS_TOKEN_TRUE:
        case NS_TOKEN_FALSE:
            ns_shader_str(dst, n->primary_expr.token.val);
            return ns_return_ok_void;
        default: return ns_return_error(void, loc, NS_ERR_EVAL, "shader: string and nil literals are not supported in shader fns.");
        }
    }
    case NS_AST_BINARY_EXPR: {
        ns_type lt = ns_shader_infer(e, n->binary_expr.left);
        ns_type rt = ns_shader_infer(e, n->binary_expr.right);
        if (ns_type_is(lt, NS_TYPE_STRING) || ns_type_is(rt, NS_TYPE_STRING)) {
            return ns_return_error(void, loc, NS_ERR_EVAL, "shader: string operations are not supported in shader fns.");
        }
        // mat4 math needs per-target rewriting (mul() on HLSL); deferred.
        if ((ns_type_is(lt, NS_TYPE_STRUCT) && ns_shader_simd_dim(e->vm->symbols[ns_type_index(lt)].name) == 16) ||
            (ns_type_is(rt, NS_TYPE_STRUCT) && ns_shader_simd_dim(e->vm->symbols[ns_type_index(rt)].name) == 16)) {
            return ns_return_error(void, loc, NS_ERR_EVAL, "shader: mat4 operators are not supported yet.");
        }
        ns_str op = n->binary_expr.op.val;
        if (e->ctx->match_count && n->binary_expr.op.type == NS_TOKEN_LOGIC_OP)
            return ns_shader_emit_logic(e, n->binary_expr, dst);
        ns_bool assignment =
            ns_str_equals(op, ns_str_cstr("=")) ||
            ns_str_equals(op, ns_str_cstr("+=")) ||
            ns_str_equals(op, ns_str_cstr("-=")) ||
            ns_str_equals(op, ns_str_cstr("*=")) ||
            ns_str_equals(op, ns_str_cstr("/=")) ||
            ns_str_equals(op, ns_str_cstr("%=")) ||
            ns_str_equals(op, ns_str_cstr("&=")) ||
            ns_str_equals(op, ns_str_cstr("|=")) ||
            ns_str_equals(op, ns_str_cstr("^=")) ||
            ns_str_equals(op, ns_str_cstr("<<=")) ||
            ns_str_equals(op, ns_str_cstr(">>="));
        // Preserve the Nanoscript AST exactly. Target shader languages do
        // not necessarily reconstruct the same grouping when a nested binary
        // expression is emitted as a flat token stream. Assignment is already
        // a statement in the supported subset and cannot be parenthesized in
        // WGSL.
        ns_bool wrap_outer = !assignment && e->target != NS_SHADER_WGSL;
        if (wrap_outer) ns_shader_cstr(dst, "(");
        ns_str norm_op = op;
        if (ns_str_equals(norm_op, ns_str_cstr("==="))) norm_op = ns_str_cstr("==");
        else if (ns_str_equals(norm_op, ns_str_cstr("!=="))) norm_op = ns_str_cstr("!=");
        ns_bool wrap_l = !assignment && e->target == NS_SHADER_WGSL &&
                         ns_shader_wgsl_needs_parens(e, n->binary_expr.left, norm_op, false);
        ns_bool wrap_r = !assignment && e->target == NS_SHADER_WGSL &&
                         ns_shader_wgsl_needs_parens(e, n->binary_expr.right, norm_op, true);
        if (wrap_l) ns_shader_cstr(dst, "(");
        ns_shader_try(e->target == NS_SHADER_WGSL
                          ? ns_shader_emit_delimited_expr(e, n->binary_expr.left, dst)
                          : ns_shader_emit_expr(e, n->binary_expr.left, dst));
        if (wrap_l) ns_shader_cstr(dst, ")");
        ns_shader_cstr(dst, " ");
        ns_shader_str(dst, norm_op);
        ns_shader_cstr(dst, " ");
        ns_bool wgsl_shift = e->target == NS_SHADER_WGSL &&
            (ns_str_equals(norm_op, ns_str_cstr("<<")) || ns_str_equals(norm_op, ns_str_cstr(">>")) ||
             ns_str_equals(norm_op, ns_str_cstr("<<=")) || ns_str_equals(norm_op, ns_str_cstr(">>=")));
        if (wgsl_shift) ns_shader_cstr(dst, "u32(");
        else if (wrap_r) ns_shader_cstr(dst, "(");
        ns_shader_try(e->target == NS_SHADER_WGSL
                          ? ns_shader_emit_delimited_expr(e, n->binary_expr.right, dst)
                          : ns_shader_emit_expr(e, n->binary_expr.right, dst));
        if (wgsl_shift || wrap_r) ns_shader_cstr(dst, ")");
        if (wrap_outer) ns_shader_cstr(dst, ")");
        return ns_return_ok_void;
    }
    case NS_AST_UNARY_EXPR: {
        if (n->unary_expr.op.type == NS_TOKEN_REF) {
            return ns_return_error(void, loc, NS_ERR_EVAL, "shader: ref expressions are not supported in shader fns.");
        }
        ns_shader_str(dst, n->unary_expr.op.val);
        ns_bool wrap = false;
        if (e->target == NS_SHADER_WGSL) {
            i32 inner = ns_shader_wgsl_unwrap_transparent(e, n->unary_expr.expr);
            ns_ast_type it = e->ctx->nodes[inner].type;
            wrap = (it == NS_AST_BINARY_EXPR || it == NS_AST_UNARY_EXPR);
        }
        if (wrap) ns_shader_cstr(dst, "(");
        ns_shader_try(ns_shader_emit_expr(e, n->unary_expr.expr, dst));
        if (wrap) ns_shader_cstr(dst, ")");
        return ns_return_ok_void;
    }
    case NS_AST_MEMBER_EXPR: {
        ns_ast_t *r = &e->ctx->nodes[n->member_expr.right];
        if (r->type != NS_AST_PRIMARY_EXPR) {
            return ns_return_error(void, loc, NS_ERR_EVAL, "shader: unsupported member expression.");
        }
        ns_str field = r->primary_expr.token.val;
        ns_type lt = ns_shader_infer(e, n->member_expr.left);
        if (ns_type_is(lt, NS_TYPE_ENUM)) {
            ns_symbol *en = &e->vm->symbols[ns_type_index(lt)];
            i32 member = ns_enum_member_index(en, field);
            if (member < 0) return ns_return_error(void, loc, NS_ERR_EVAL, "shader: unknown enum member.");
            char literal[32];
            ns_type underlying = en->en.underlying;
            i32 len;
            if (ns_type_is(underlying, NS_TYPE_I8) || ns_type_is(underlying, NS_TYPE_I16) ||
                ns_type_is(underlying, NS_TYPE_I32) || ns_type_is(underlying, NS_TYPE_I64)) {
                len = snprintf(literal, sizeof(literal), "%lld", (long long)(i64)en->en.members[member].value);
            } else {
                len = snprintf(literal, sizeof(literal), "%llu", (unsigned long long)en->en.members[member].value);
            }
            ns_str_append_len(dst, literal, len);
            return ns_return_ok_void;
        }
        // mat4 columns (col0..col3) index the matrix in every target.
        if (ns_type_is(lt, NS_TYPE_STRUCT) && ns_shader_simd_dim(e->vm->symbols[ns_type_index(lt)].name) == 16) {
            if (field.len == 4 && strncmp(field.data, "col", 3) == 0 && field.data[3] >= '0' && field.data[3] <= '3') {
                ns_bool wrap = false;
                if (e->target == NS_SHADER_WGSL) {
                    i32 inner = ns_shader_wgsl_unwrap_transparent(e, n->member_expr.left);
                    ns_ast_type it = e->ctx->nodes[inner].type;
                    wrap = (it == NS_AST_BINARY_EXPR || it == NS_AST_UNARY_EXPR);
                }
                if (wrap) ns_shader_cstr(dst, "(");
                ns_shader_try(ns_shader_emit_expr(e, n->member_expr.left, dst));
                if (wrap) ns_shader_cstr(dst, ")");
                ns_shader_cstr(dst, "[");
                ns_str_append_len(dst, field.data + 3, 1);
                ns_shader_cstr(dst, "]");
                return ns_return_ok_void;
            }
            return ns_return_error(void, loc, NS_ERR_EVAL, "shader: unknown mat4 member.");
        }
        if (ns_str_equals(field, ns_str_cstr("len")) || ns_str_equals(field, ns_str_cstr("size")) || ns_str_equals(field, ns_str_cstr("cap"))) {
            // A fixed-capacity local array knows its length at transpile time.
            ns_ast_t *table = &e->ctx->nodes[n->member_expr.left];
            if (ns_type_is_array(lt) && table->type == NS_AST_PRIMARY_EXPR) {
                i32 len = ns_shader_local_array_len(e, table->primary_expr.token.val);
                if (len > 0) {
                    ns_shader_i32(dst, len);
                    return ns_return_ok_void;
                }
            }
            return ns_return_error(void, loc, NS_ERR_EVAL, "shader: container members are not supported in shader fns.");
        }
        ns_bool wrap_left = false;
        if (e->target == NS_SHADER_WGSL) {
            i32 inner = ns_shader_wgsl_unwrap_transparent(e, n->member_expr.left);
            ns_ast_type it = e->ctx->nodes[inner].type;
            wrap_left = (it == NS_AST_BINARY_EXPR || it == NS_AST_UNARY_EXPR);
        }
        if (wrap_left) ns_shader_cstr(dst, "(");
        ns_shader_try(ns_shader_emit_expr(e, n->member_expr.left, dst));
        if (wrap_left) ns_shader_cstr(dst, ")");
        ns_shader_cstr(dst, ".");
        if (ns_type_is(lt, NS_TYPE_STRUCT) && !ns_shader_is_simd(&e->vm->symbols[ns_type_index(lt)])) {
            ns_shader_emit_ident(e, dst, field);
        } else {
            ns_shader_str(dst, field);
        }
        return ns_return_ok_void;
    }
    case NS_AST_CALL_EXPR: {
        ns_ast_t *callee = &e->ctx->nodes[n->call_expr.callee];
        if (callee->type != NS_AST_PRIMARY_EXPR) {
            return ns_return_error(void, loc, NS_ERR_EVAL, "shader: only direct fn calls are supported in shader fns.");
        }
        ns_str name = ns_shader_intrinsic_name(callee->primary_expr.token.val);
        u32 callee_mask = 0;
        i32 *callee_storage_buffers = ns_null;
        const ns_shader_builtin *b = ns_shader_find_builtin(e, n, name);
        if (b) {
            u32 group_use = ns_shader_workgroup_use(name);
            if (group_use == NS_SHADER_USE_LOCAL_ID || group_use == NS_SHADER_USE_WORKGROUP_ID) {
                ns_shader_cstr(dst, e->target == NS_SHADER_WGSL ? "i32(" : "int(");
                ns_shader_cstr(dst, e->target == NS_SHADER_WGSL ? b->msl : ns_shader_builtin_name(b, e->target));
                ns_shader_cstr(dst, ".");
                ns_str_append_len(dst, name.data + name.len - 1, 1);
                ns_shader_cstr(dst, ")");
                return ns_return_ok_void;
            }
            if (group_use == NS_SHADER_USE_BARRIER) {
                if (e->target == NS_SHADER_WGSL) ns_shader_cstr(dst, "workgroupBarrier()");
                else if (e->target == NS_SHADER_MSL) ns_shader_cstr(dst, "threadgroup_barrier(mem_flags::mem_threadgroup)");
                else if (e->target == NS_SHADER_GLSL_VULKAN) ns_shader_cstr(dst, "memoryBarrierShared(); barrier()");
                else {
                    ns_shader_cstr(dst, ns_shader_builtin_name(b, e->target));
                    ns_shader_cstr(dst, "()");
                }
                return ns_return_ok_void;
            }
            if (group_use == NS_SHADER_USE_SHARED) {
                ns_shader_cstr(dst, "ns_shared_f32[");
                ns_shader_try(ns_shader_emit_expr(e, n->next, dst));
                ns_shader_cstr(dst, "]");
                if (ns_str_equals_STR(name, "shader_shared_store_f32")) {
                    ns_shader_cstr(dst, " = ");
                    if (e->debug_compute) ns_shader_cstr(dst, "ns_frame_stored_f = ");
                    ns_shader_try(ns_shader_emit_expr(e, e->ctx->nodes[n->next].next, dst));
                }
                return ns_return_ok_void;
            }
            ns_bool transform_position = ns_str_equals(name, ns_str_cstr("shader_transform_position"));
            ns_bool transform_normal = ns_str_equals(name, ns_str_cstr("shader_transform_normal"));
            ns_bool shadow_position = ns_str_equals(name, ns_str_cstr("shader_shadow_clip_position"));
            ns_bool selected = ns_str_equals(name, ns_str_cstr("shader_scene_selected"));
            ns_bool textured = ns_str_equals(name, ns_str_cstr("shader_scene_textured"));
            ns_bool receives_shadow = ns_str_equals(name, ns_str_cstr("shader_scene_receives_shadow"));
            ns_bool sample_texture = ns_str_equals(name, ns_str_cstr("shader_sample_texture"));
            ns_bool sample_texture_lod = ns_str_equals(name, ns_str_cstr("shader_sample_texture_lod"));
            ns_bool fetch_texture_mip = ns_str_equals(name, ns_str_cstr("shader_fetch_texture_mip"));
            ns_bool sample_texture_nearest = ns_str_equals(name, ns_str_cstr("shader_sample_texture_nearest"));
            ns_bool sample_texture_array = ns_str_equals(name, ns_str_cstr("shader_sample_texture_array"));
            ns_bool sample_shadow_array = ns_str_equals(name, ns_str_cstr("shader_sample_shadow_array"));
            ns_bool sample_mask = ns_str_equals(name, ns_str_cstr("shader_sample_mask"));
            ns_bool sample_mask_lod = ns_str_equals(name, ns_str_cstr("shader_sample_mask_lod"));
            ns_bool discard = ns_str_equals(name, ns_str_cstr("shader_discard"));
            ns_bool global_x = ns_str_equals(name, ns_str_cstr("shader_global_id_x"));
            ns_bool global_y = ns_str_equals(name, ns_str_cstr("shader_global_id_y"));
            ns_bool global_z = ns_str_equals(name, ns_str_cstr("shader_global_id_z"));
            ns_bool vertex_id = ns_str_equals(name, ns_str_cstr("shader_vertex_id"));
            ns_bool instance_id = ns_str_equals(name, ns_str_cstr("shader_instance_id"));
            ns_bool root_f32 = ns_str_equals(name, ns_str_cstr("shader_root_f32"));
            ns_bool buffer_f32 = ns_str_equals(name, ns_str_cstr("shader_buffer_f32"));
            ns_bool buffer_store_f32 = ns_str_equals(name, ns_str_cstr("kernel_buffer_store_f32"));
            ns_bool buffer_i32 = ns_str_equals(name, ns_str_cstr("shader_buffer_i32"));
            ns_bool buffer_store_i32 = ns_str_equals(name, ns_str_cstr("kernel_buffer_store_i32"));
            ns_bool buffer_atomic_add_i32 = ns_str_equals(name, ns_str_cstr("shader_buffer_atomic_add_i32"));
            ns_bool read_texture = ns_str_equals(name, ns_str_cstr("shader_read_texture"));
            ns_bool read_texture_width = ns_str_equals(name, ns_str_cstr("shader_read_texture_width"));
            ns_bool read_texture_height = ns_str_equals(name, ns_str_cstr("shader_read_texture_height"));
            ns_bool write_texture = ns_str_equals(name, ns_str_cstr("shader_write_texture"));
            ns_bool write_texture_secondary = ns_str_equals(name, ns_str_cstr("shader_write_texture_secondary"));
            if (discard) {
                if (n->call_expr.arg_count != 0) return ns_return_error(void, loc, NS_ERR_EVAL, "shader: shader_discard takes no arguments.");
                ns_shader_cstr(dst, e->target == NS_SHADER_MSL ? "discard_fragment()" : "discard");
                return ns_return_ok_void;
            }
            if (global_x || global_y || global_z) {
                if (n->call_expr.arg_count != 0) return ns_return_error(void, loc, NS_ERR_EVAL, "shader: global id intrinsic takes no arguments.");
                const char component = global_x ? 'x' : global_y ? 'y' : 'z';
                if (e->target == NS_SHADER_GLSL_VULKAN) {
                    ns_shader_cstr(dst, "int(gl_GlobalInvocationID.");
                    ns_str_append_len(dst, (const i8 *)&component, 1);
                    ns_shader_cstr(dst, ")");
                } else {
                    ns_shader_cstr(dst, e->target == NS_SHADER_WGSL ? "i32(ns_global_id." : "int(ns_global_id.");
                    ns_str_append_len(dst, (const i8 *)&component, 1);
                    ns_shader_cstr(dst, ")");
                }
                return ns_return_ok_void;
            }
            if (vertex_id) {
                if (n->call_expr.arg_count != 0) return ns_return_error(void, loc, NS_ERR_EVAL, "shader: vertex id intrinsic takes no arguments.");
                ns_shader_cstr(dst, e->target == NS_SHADER_WGSL ? "i32(ns_vertex_id)" : "int(ns_vertex_id)");
                return ns_return_ok_void;
            }
            if (instance_id) {
                if (n->call_expr.arg_count != 0) return ns_return_error(void, loc, NS_ERR_EVAL, "shader: instance id intrinsic takes no arguments.");
                ns_shader_cstr(dst, e->target == NS_SHADER_WGSL ? "i32(ns_instance_id)" : "int(ns_instance_id)");
                return ns_return_ok_void;
            }
            if (root_f32) {
                if (n->call_expr.arg_count != 1) return ns_return_error(void, loc, NS_ERR_EVAL, "shader: shader_root_f32 expects one word index.");
                if (e->target == NS_SHADER_WGSL) {
                    i64 k = -1;
                    if (ns_shader_try_const_i64(e, n->next, &k) && k >= 0 && k < NS_SHADER_ROOT_WORDS) {
                        static const char lanes[4] = {'x', 'y', 'z', 'w'};
                        ns_shader_cstr(dst, "ns_root.values[");
                        ns_shader_i32(dst, (i32)(k / 4));
                        ns_shader_cstr(dst, "u].");
                        ns_str_append_len(dst, &lanes[k % 4], 1);
                        return ns_return_ok_void;
                    }
                    ns_shader_cstr(dst, "ns_root_f32(");
                    ns_shader_try(ns_shader_emit_delimited_expr(e, n->next, dst));
                    ns_shader_cstr(dst, ")");
                    return ns_return_ok_void;
                }
                ns_shader_cstr(dst, e->target == NS_SHADER_MSL ? "ns_root_f32(ns_root, " : "ns_root_f32(");
                ns_shader_try(ns_shader_emit_expr(e, n->next, dst));
                ns_shader_cstr(dst, ")");
                return ns_return_ok_void;
            }
            if (ns_str_equals_STR(name, "fp4_bits") || ns_str_equals_STR(name, "fp4_from_bits")) {
                if (n->call_expr.arg_count != 1) {
                    return ns_return_error(void, loc, NS_ERR_EVAL, "shader: fp4 bit conversion expects one argument.");
                }
                ns_shader_cstr(dst, e->target == NS_SHADER_WGSL ? "(u32(" : "(uint(");
                ns_shader_try(ns_shader_emit_expr(e, n->next, dst));
                ns_shader_cstr(dst, ") & 15u)");
                return ns_return_ok_void;
            }
            if (ns_shader_packed_use(name)) {
                i32 slot;
                ns_shader_try(ns_shader_storage_buffer_index(e, n->next, &slot, loc));
                ns_shader_cstr(dst, b->msl);
                if (e->target == NS_SHADER_MSL) {
                    ns_shader_cstr(dst, "(ns_storage_buffer_");
                    ns_shader_i32(dst, slot);
                    ns_shader_cstr(dst, ", ");
                } else {
                    ns_shader_cstr(dst, "_");
                    ns_shader_i32(dst, slot);
                    ns_shader_cstr(dst, "(");
                }
                ns_shader_try(ns_shader_emit_expr(e, e->ctx->nodes[n->next].next, dst));
                ns_shader_cstr(dst, ")");
                return ns_return_ok_void;
            }
            if (buffer_atomic_add_i32) {
                if (n->call_expr.arg_count != 3) return ns_return_error(void, loc, NS_ERR_EVAL, "shader: shader_buffer_atomic_add_i32 expects a buffer index, element index and value.");
                i32 buffer_arg = n->next;
                i32 index = e->ctx->nodes[buffer_arg].next;
                i32 value = e->ctx->nodes[index].next;
                i32 buffer_index = 0;
                ns_shader_try(ns_shader_storage_buffer_index(e, buffer_arg, &buffer_index, loc));
                if (e->target == NS_SHADER_HLSL) {
                    i32 tmp = e->tmp_id++;
                    ns_shader_pad(&e->pre, e->indent);
                    ns_shader_cstr(&e->pre, "int ns_atomic_");
                    ns_shader_i32(&e->pre, tmp);
                    ns_shader_cstr(&e->pre, ";\n");
                    ns_shader_pad(&e->pre, e->indent);
                    ns_shader_cstr(&e->pre, "ns_storage_buffer_");
                    ns_shader_i32(&e->pre, buffer_index);
                    ns_shader_cstr(&e->pre, ".InterlockedAdd((");
                    ns_shader_try(ns_shader_emit_expr(e, index, &e->pre));
                    ns_shader_cstr(&e->pre, ") * 4, (");
                    ns_shader_try(ns_shader_emit_expr(e, value, &e->pre));
                    ns_shader_cstr(&e->pre, "), ns_atomic_");
                    ns_shader_i32(&e->pre, tmp);
                    ns_shader_cstr(&e->pre, ");\n");
                    ns_shader_cstr(dst, "ns_atomic_");
                    ns_shader_i32(dst, tmp);
                } else if (e->target == NS_SHADER_MSL) {
                    ns_shader_cstr(dst, "atomic_fetch_add_explicit(&ns_storage_buffer_");
                    ns_shader_i32(dst, buffer_index);
                    ns_shader_cstr(dst, "[");
                    ns_shader_try(ns_shader_emit_expr(e, index, dst));
                    ns_shader_cstr(dst, "], ");
                    ns_shader_try(ns_shader_emit_expr(e, value, dst));
                    ns_shader_cstr(dst, ", memory_order_relaxed)");
                } else if (e->target == NS_SHADER_WGSL) {
                    ns_shader_cstr(dst, "atomicAdd(&ns_storage_buffer_");
                    ns_shader_i32(dst, buffer_index);
                    ns_shader_cstr(dst, "[");
                    ns_shader_try(ns_shader_emit_expr(e, index, dst));
                    ns_shader_cstr(dst, "], ");
                    ns_shader_try(ns_shader_emit_expr(e, value, dst));
                    ns_shader_cstr(dst, ")");
                } else {
                    ns_shader_cstr(dst, "atomicAdd(ns_storage_buffer_");
                    ns_shader_i32(dst, buffer_index);
                    ns_shader_cstr(dst, "[");
                    ns_shader_try(ns_shader_emit_expr(e, index, dst));
                    ns_shader_cstr(dst, "], ");
                    ns_shader_try(ns_shader_emit_expr(e, value, dst));
                    ns_shader_cstr(dst, ")");
                }
                return ns_return_ok_void;
            }
            if (read_texture_width || read_texture_height) {
                if (n->call_expr.arg_count != 0) return ns_return_error(void, loc, NS_ERR_EVAL, "shader: read texture dimension intrinsic takes no arguments.");
                if (e->target == NS_SHADER_MSL) {
                    ns_shader_cstr(dst, read_texture_width ? "int(ns_read_texture.get_width())" : "int(ns_read_texture.get_height())");
                } else if (e->target == NS_SHADER_GLSL_VULKAN) {
                    ns_shader_cstr(dst, read_texture_width ? "textureSize(ns_read_texture, 0).x" : "textureSize(ns_read_texture, 0).y");
                } else if (e->target == NS_SHADER_WGSL) {
                    ns_shader_cstr(dst, read_texture_width ? "i32(textureDimensions(ns_read_texture).x)" : "i32(textureDimensions(ns_read_texture).y)");
                } else {
                    ns_shader_cstr(dst, read_texture_width ? "ns_read_texture_width()" : "ns_read_texture_height()");
                }
                return ns_return_ok_void;
            }
            if (buffer_i32 || buffer_f32) {
                if (n->call_expr.arg_count != 2) return ns_return_error(void, loc, NS_ERR_EVAL, "shader: shader_buffer_i32 expects a buffer index and element index.");
                i32 buffer_index = 0;
                i32 buffer_arg = n->next;
                i32 element_index = e->ctx->nodes[buffer_arg].next;
                ns_shader_try(ns_shader_storage_buffer_index(e, buffer_arg, &buffer_index, loc));
                ns_bool is_atomic = ns_shader_storage_is_atomic(e, buffer_index);
                if (buffer_f32 && e->target != NS_SHADER_HLSL) {
                    ns_shader_cstr(dst, e->target == NS_SHADER_MSL ? "as_type<float>(" :
                                       e->target == NS_SHADER_WGSL ? "bitcast<f32>(" : "intBitsToFloat(");
                }
                if (e->target == NS_SHADER_HLSL) {
                    ns_shader_cstr(dst, buffer_f32 ? "asfloat(" : "asint(");
                    ns_shader_cstr(dst, "ns_storage_buffer_");
                    ns_shader_i32(dst, buffer_index);
                    ns_shader_cstr(dst, ".Load((");
                    ns_shader_try(ns_shader_emit_expr(e, element_index, dst));
                    ns_shader_cstr(dst, ") * 4))");
                } else if (is_atomic && e->target == NS_SHADER_MSL) {
                    ns_shader_cstr(dst, "atomic_load_explicit(&ns_storage_buffer_");
                    ns_shader_i32(dst, buffer_index);
                    ns_shader_cstr(dst, "[");
                    ns_shader_try(ns_shader_emit_expr(e, element_index, dst));
                    ns_shader_cstr(dst, "], memory_order_relaxed)");
                } else if (is_atomic && e->target == NS_SHADER_WGSL) {
                    ns_shader_cstr(dst, "atomicLoad(&ns_storage_buffer_");
                    ns_shader_i32(dst, buffer_index);
                    ns_shader_cstr(dst, "[");
                    ns_shader_try(ns_shader_emit_expr(e, element_index, dst));
                    ns_shader_cstr(dst, "])");
                } else {
                    ns_shader_cstr(dst, "ns_storage_buffer_");
                    ns_shader_i32(dst, buffer_index);
                    ns_shader_cstr(dst, "[");
                    ns_shader_try(ns_shader_emit_expr(e, element_index, dst));
                    ns_shader_cstr(dst, "]");
                }
                if (buffer_f32 && e->target != NS_SHADER_HLSL) ns_shader_cstr(dst, ")");
                return ns_return_ok_void;
            }
            if (buffer_store_i32 || buffer_store_f32) {
                if (n->call_expr.arg_count != 3) return ns_return_error(void, loc, NS_ERR_EVAL, "shader: kernel_buffer_store_i32 expects a buffer index, element index and value.");
                i32 buffer_arg = n->next;
                i32 index = e->ctx->nodes[buffer_arg].next;
                i32 value = e->ctx->nodes[index].next;
                i32 buffer_index = 0;
                ns_shader_try(ns_shader_storage_buffer_index(e, buffer_arg, &buffer_index, loc));
                ns_bool is_atomic = ns_shader_storage_is_atomic(e, buffer_index);
                if (e->target == NS_SHADER_HLSL) {
                    ns_shader_cstr(dst, "ns_storage_buffer_");
                    ns_shader_i32(dst, buffer_index);
                    ns_shader_cstr(dst, ".Store((");
                    ns_shader_try(ns_shader_emit_expr(e, index, dst));
                    ns_shader_cstr(dst, ") * 4, asuint(");
                    ns_shader_try(ns_shader_emit_expr(e, value, dst));
                    ns_shader_cstr(dst, "))");
                } else if (is_atomic && e->target == NS_SHADER_MSL) {
                    ns_shader_cstr(dst, "atomic_store_explicit(&ns_storage_buffer_");
                    ns_shader_i32(dst, buffer_index);
                    ns_shader_cstr(dst, "[");
                    ns_shader_try(ns_shader_emit_expr(e, index, dst));
                    ns_shader_cstr(dst, "], ");
                    if (buffer_store_f32) ns_shader_cstr(dst, "as_type<int>(");
                    if (e->debug_compute) ns_shader_cstr(dst, buffer_store_f32 ? "ns_frame_stored_f = " : "ns_frame_stored_i = ");
                    ns_shader_try(ns_shader_emit_expr(e, value, dst));
                    if (buffer_store_f32) ns_shader_cstr(dst, ")");
                    ns_shader_cstr(dst, ", memory_order_relaxed)");
                } else if (is_atomic && e->target == NS_SHADER_WGSL) {
                    ns_shader_cstr(dst, "atomicStore(&ns_storage_buffer_");
                    ns_shader_i32(dst, buffer_index);
                    ns_shader_cstr(dst, "[");
                    ns_shader_try(ns_shader_emit_expr(e, index, dst));
                    ns_shader_cstr(dst, "], ");
                    if (buffer_store_f32) ns_shader_cstr(dst, "bitcast<i32>(");
                    ns_shader_try(ns_shader_emit_expr(e, value, dst));
                    if (buffer_store_f32) ns_shader_cstr(dst, ")");
                    ns_shader_cstr(dst, ")");
                } else {
                    ns_shader_cstr(dst, "ns_storage_buffer_");
                    ns_shader_i32(dst, buffer_index);
                    ns_shader_cstr(dst, "[");
                    ns_shader_try(ns_shader_emit_expr(e, index, dst));
                    ns_shader_cstr(dst, "] = ");
                    if (buffer_store_f32) {
                        ns_shader_cstr(dst, e->target == NS_SHADER_MSL ? "as_type<int>(" :
                                           e->target == NS_SHADER_WGSL ? "bitcast<i32>(" : "floatBitsToInt(");
                    }
                    if (e->debug_compute) ns_shader_cstr(dst, buffer_store_f32 ? "ns_frame_stored_f = " : "ns_frame_stored_i = ");
                    ns_shader_try(ns_shader_emit_expr(e, value, dst));
                    if (buffer_store_f32) ns_shader_cstr(dst, ")");
                }
                return ns_return_ok_void;
            }
            if (read_texture) {
                if (n->call_expr.arg_count != 2) return ns_return_error(void, loc, NS_ERR_EVAL, "shader: shader_read_texture expects x and y.");
                i32 x = n->next;
                i32 y = e->ctx->nodes[x].next;
                if (e->target == NS_SHADER_MSL) {
                    ns_shader_cstr(dst, "ns_read_texture.read(uint2(");
                } else if (e->target == NS_SHADER_GLSL_VULKAN) {
                    ns_shader_cstr(dst, "texelFetch(ns_read_texture, ivec2(");
                } else if (e->target == NS_SHADER_WGSL) {
                    ns_shader_cstr(dst, "textureLoad(ns_read_texture, vec2<i32>(");
                } else {
                    ns_shader_cstr(dst, "ns_read_texture.Load(int3(");
                }
                ns_shader_try(ns_shader_emit_expr(e, x, dst));
                ns_shader_cstr(dst, ", ");
                ns_shader_try(ns_shader_emit_expr(e, y, dst));
                if (e->target == NS_SHADER_HLSL) ns_shader_cstr(dst, ", 0))");
                else if (e->target == NS_SHADER_WGSL || e->target == NS_SHADER_GLSL_VULKAN) ns_shader_cstr(dst, "), 0)");
                else ns_shader_cstr(dst, "))");
                return ns_return_ok_void;
            }
            if (write_texture || write_texture_secondary) {
                if (n->call_expr.arg_count != 3) return ns_return_error(void, loc, NS_ERR_EVAL, "shader: write texture intrinsic expects x, y and float4 color arguments.");
                i32 x = n->next;
                i32 y = e->ctx->nodes[x].next;
                i32 color = e->ctx->nodes[y].next;
                const char *texture_name = write_texture_secondary ? "ns_secondary_write_texture" : "ns_write_texture";
                if (e->target == NS_SHADER_MSL) {
                    ns_shader_cstr(dst, texture_name);
                    ns_shader_cstr(dst, ".write(");
                    ns_shader_try(ns_shader_emit_expr(e, color, dst));
                    ns_shader_cstr(dst, ", uint2(");
                    ns_shader_try(ns_shader_emit_expr(e, x, dst));
                    ns_shader_cstr(dst, ", ");
                    ns_shader_try(ns_shader_emit_expr(e, y, dst));
                    ns_shader_cstr(dst, "))");
                } else if (e->target == NS_SHADER_GLSL_VULKAN) {
                    ns_shader_cstr(dst, "imageStore(");
                    ns_shader_cstr(dst, texture_name);
                    ns_shader_cstr(dst, ", ivec2(");
                    ns_shader_try(ns_shader_emit_expr(e, x, dst));
                    ns_shader_cstr(dst, ", ");
                    ns_shader_try(ns_shader_emit_expr(e, y, dst));
                    ns_shader_cstr(dst, "), ");
                    ns_shader_try(ns_shader_emit_expr(e, color, dst));
                    ns_shader_cstr(dst, ")");
                } else if (e->target == NS_SHADER_WGSL) {
                    ns_shader_cstr(dst, "textureStore(");
                    ns_shader_cstr(dst, texture_name);
                    ns_shader_cstr(dst, ", vec2<i32>(");
                    ns_shader_try(ns_shader_emit_expr(e, x, dst));
                    ns_shader_cstr(dst, ", ");
                    ns_shader_try(ns_shader_emit_expr(e, y, dst));
                    ns_shader_cstr(dst, "), ");
                    ns_shader_try(ns_shader_emit_expr(e, color, dst));
                    ns_shader_cstr(dst, ")");
                } else {
                    ns_shader_cstr(dst, texture_name);
                    ns_shader_cstr(dst, "[int2(");
                    ns_shader_try(ns_shader_emit_expr(e, x, dst));
                    ns_shader_cstr(dst, ", ");
                    ns_shader_try(ns_shader_emit_expr(e, y, dst));
                    ns_shader_cstr(dst, ")] = ");
                    ns_shader_try(ns_shader_emit_expr(e, color, dst));
                }
                return ns_return_ok_void;
            }
            if (selected || textured || receives_shadow) {
                if (n->call_expr.arg_count != 0) return ns_return_error(void, loc, NS_ERR_EVAL, "shader: scene parameter intrinsic takes no arguments.");
                if (e->target == NS_SHADER_HLSL) {
                    ns_shader_cstr(dst, selected ? "ns_scene_params.x" : textured ? "ns_scene_params.y" : "ns_scene_params.z");
                } else {
                    ns_shader_cstr(dst, selected ? "ns_uniforms.params.x" : textured ? "ns_uniforms.params.y" : "ns_uniforms.params.z");
                }
                return ns_return_ok_void;
            }
            if (transform_position || transform_normal || shadow_position) {
                if (n->call_expr.arg_count != 1) return ns_return_error(void, loc, NS_ERR_EVAL, "shader: transform intrinsic expects one float3 argument.");
                if (e->target == NS_SHADER_HLSL) {
                    if (transform_position) ns_shader_cstr(dst, "mul(ns_view_projection, mul(ns_model, float4(");
                    if (transform_normal) ns_shader_cstr(dst, "normalize((mul(ns_model, float4(");
                    if (shadow_position) ns_shader_cstr(dst, "mul(ns_light_view_projection, mul(ns_model, float4(");
                    ns_shader_try(ns_shader_emit_expr(e, n->next, dst));
                    if (transform_position || shadow_position) ns_shader_cstr(dst, ", 1.0)))");
                    if (transform_normal) ns_shader_cstr(dst, ", 0.0))).xyz)");
                } else {
                    if (transform_position) ns_shader_cstr(dst, "(ns_uniforms.view_projection * (ns_uniforms.model * ");
                    if (transform_normal) ns_shader_cstr(dst, "normalize((ns_uniforms.model * ");
                    if (shadow_position) ns_shader_cstr(dst, "(ns_uniforms.light_view_projection * (ns_uniforms.model * ");
                    ns_shader_cstr(dst, e->target == NS_SHADER_WGSL ? "vec4<f32>(" : e->target == NS_SHADER_GLSL_VULKAN ? "vec4(" : "float4(");
                    ns_shader_try(ns_shader_emit_expr(e, n->next, dst));
                    if (transform_position || shadow_position) ns_shader_cstr(dst, ", 1.0)))");
                    if (transform_normal) ns_shader_cstr(dst, ", 0.0)).xyz)");
                }
                return ns_return_ok_void;
            }
            if (sample_texture) {
                if (n->call_expr.arg_count != 1) return ns_return_error(void, loc, NS_ERR_EVAL, "shader: shader_sample_texture expects one float2 argument.");
                ns_shader_cstr(dst, e->target == NS_SHADER_MSL ? "ns_texture_sample(ns_texture_map, " : "ns_texture_sample(");
                ns_shader_try(ns_shader_emit_expr(e, n->next, dst));
                ns_shader_cstr(dst, ")");
                return ns_return_ok_void;
            }
            if (ns_str_equals(name, ns_str_cstr("shader_texture_size"))) {
                ns_shader_cstr(dst, e->target == NS_SHADER_MSL ? "ns_texture_size(ns_texture_map)" : "ns_texture_size()");
                return ns_return_ok_void;
            }
            ns_bool mask_grad = ns_str_equals(name, ns_str_cstr("shader_sample_mask_grad"));
            if (mask_grad || ns_str_equals(name, ns_str_cstr("shader_sample_texture_grad"))) {
                if (n->call_expr.arg_count != 3) return ns_return_error(void, loc, NS_ERR_EVAL, "shader: gradient sampling expects (float2, float2, float2).");
                ns_shader_cstr(dst, mask_grad ? "ns_mask_sample_grad(" : "ns_texture_sample_grad(");
                if (e->target == NS_SHADER_MSL) ns_shader_cstr(dst, mask_grad ? "ns_mask_map, " : "ns_texture_map, ");
                i32 arg = n->next;
                for (i32 k = 0; k < 3; ++k) {
                    if (k) ns_shader_cstr(dst, ", ");
                    ns_shader_try(ns_shader_emit_delimited_expr(e, arg, dst));
                    arg = e->ctx->nodes[arg].next;
                }
                ns_shader_cstr(dst, ")");
                return ns_return_ok_void;
            }
            if (sample_texture_lod) {
                if (n->call_expr.arg_count != 2) return ns_return_error(void, loc, NS_ERR_EVAL, "shader: shader_sample_texture_lod expects (float2, f32).");
                i32 arg0 = n->next;
                i32 arg1 = e->ctx->nodes[arg0].next;
                ns_shader_cstr(dst, e->target == NS_SHADER_MSL ? "ns_texture_sample_lod(ns_texture_map, " : "ns_texture_sample_lod(");
                ns_shader_try(ns_shader_emit_delimited_expr(e, arg0, dst));
                ns_shader_cstr(dst, ", ");
                ns_shader_try(ns_shader_emit_delimited_expr(e, arg1, dst));
                ns_shader_cstr(dst, ")");
                return ns_return_ok_void;
            }
            if (fetch_texture_mip) {
                if (n->call_expr.arg_count != 3) return ns_return_error(void, loc, NS_ERR_EVAL, "shader: shader_fetch_texture_mip expects (i32, i32, i32).");
                i32 arg0 = n->next;
                i32 arg1 = e->ctx->nodes[arg0].next;
                i32 arg2 = e->ctx->nodes[arg1].next;
                ns_shader_cstr(dst, e->target == NS_SHADER_MSL ? "ns_texture_fetch_mip(ns_texture_map, " : "ns_texture_fetch_mip(");
                ns_shader_try(ns_shader_emit_delimited_expr(e, arg0, dst));
                ns_shader_cstr(dst, ", ");
                ns_shader_try(ns_shader_emit_delimited_expr(e, arg1, dst));
                ns_shader_cstr(dst, ", ");
                ns_shader_try(ns_shader_emit_delimited_expr(e, arg2, dst));
                ns_shader_cstr(dst, ")");
                return ns_return_ok_void;
            }
            if (sample_texture_nearest) {
                if (n->call_expr.arg_count != 1) return ns_return_error(void, loc, NS_ERR_EVAL, "shader: shader_sample_texture_nearest expects one float2 argument.");
                ns_shader_cstr(dst, e->target == NS_SHADER_MSL ? "ns_texture_sample_nearest(ns_texture_map, " : "ns_texture_sample_nearest(");
                ns_shader_try(ns_shader_emit_expr(e, n->next, dst));
                ns_shader_cstr(dst, ")");
                return ns_return_ok_void;
            }
            if (sample_texture_array) {
                if (n->call_expr.arg_count != 2) return ns_return_error(void, loc, NS_ERR_EVAL, "shader: shader_sample_texture_array expects (float2, i32).");
                i32 arg0 = n->next;
                i32 arg1 = e->ctx->nodes[arg0].next;
                ns_shader_cstr(dst, e->target == NS_SHADER_MSL ? "ns_texture_array_sample(ns_texture_map, " : "ns_texture_array_sample(");
                ns_shader_try(ns_shader_emit_delimited_expr(e, arg0, dst));
                ns_shader_cstr(dst, ", ");
                ns_shader_try(ns_shader_emit_delimited_expr(e, arg1, dst));
                ns_shader_cstr(dst, ")");
                return ns_return_ok_void;
            }
            if (sample_shadow_array) {
                if (n->call_expr.arg_count != 2) return ns_return_error(void, loc, NS_ERR_EVAL, "shader: shader_sample_shadow_array expects (float3, i32).");
                i32 arg0 = n->next;
                i32 arg1 = e->ctx->nodes[arg0].next;
                ns_shader_cstr(dst, e->target == NS_SHADER_MSL ? "ns_shadow_array_compare(ns_shadow_map, " : "ns_shadow_array_compare(");
                ns_shader_try(ns_shader_emit_delimited_expr(e, arg0, dst));
                ns_shader_cstr(dst, ", ");
                ns_shader_try(ns_shader_emit_delimited_expr(e, arg1, dst));
                ns_shader_cstr(dst, ")");
                return ns_return_ok_void;
            }
            if (sample_mask) {
                if (n->call_expr.arg_count != 1) return ns_return_error(void, loc, NS_ERR_EVAL, "shader: shader_sample_mask expects one float2 argument.");
                ns_shader_cstr(dst, e->target == NS_SHADER_MSL ? "ns_mask_sample(ns_mask_map, " : "ns_mask_sample(");
                ns_shader_try(ns_shader_emit_expr(e, n->next, dst));
                ns_shader_cstr(dst, ")");
                return ns_return_ok_void;
            }
            if (sample_mask_lod) {
                if (n->call_expr.arg_count != 2) return ns_return_error(void, loc, NS_ERR_EVAL, "shader: shader_sample_mask_lod expects (float2, f32).");
                i32 arg0 = n->next;
                i32 arg1 = e->ctx->nodes[arg0].next;
                ns_shader_cstr(dst, e->target == NS_SHADER_MSL ? "ns_mask_sample_lod(ns_mask_map, " : "ns_mask_sample_lod(");
                ns_shader_try(ns_shader_emit_delimited_expr(e, arg0, dst));
                ns_shader_cstr(dst, ", ");
                ns_shader_try(ns_shader_emit_delimited_expr(e, arg1, dst));
                ns_shader_cstr(dst, ")");
                return ns_return_ok_void;
            }
            ns_shader_cstr(dst, ns_shader_builtin_name(b, e->target));
            if (ns_str_equals(name, ns_str_cstr("shader_sample_shadow")) && e->target == NS_SHADER_MSL) {
                ns_shader_cstr(dst, "(ns_shadow_map, ");
                if (n->call_expr.arg_count != 1) {
                    return ns_return_error(void, loc, NS_ERR_EVAL, "shader: shader_sample_shadow expects one float3 argument.");
                }
                ns_shader_try(ns_shader_emit_expr(e, n->next, dst));
                ns_shader_cstr(dst, ")");
                return ns_return_ok_void;
            }
        } else {
            ns_symbol *s = ns_shader_callee(e, n, name);
            if (!s || s->type != NS_SYMBOL_FN || s->fn.fn.t.ref || !ns_shader_index_in(e->fns, (i32)(s - e->vm->symbols))) {
                snprintf(ns_shader_err, sizeof(ns_shader_err), "shader: cannot call `%.*s` from a shader fn (not a transpilable ns fn).", name.len, name.data);
                return ns_return_error(void, loc, NS_ERR_EVAL, ns_shader_err);
            }
            i32 fn_idx = (i32)(s - e->vm->symbols);
            ns_shader_trivial_builtin tb = ns_shader_match_wgsl_builtin(e, fn_idx);
            if (tb != NS_SHADER_TRIVIAL_NONE) {
                i32 a0 = n->next;
                i32 a1 = n->call_expr.arg_count > 1 ? e->ctx->nodes[a0].next : 0;
                i32 a2 = n->call_expr.arg_count > 2 ? e->ctx->nodes[a1].next : 0;
                if (tb == NS_SHADER_TRIVIAL_CLAMP && n->call_expr.arg_count == 3) {
                    f64 lo_v = 0.0, hi_v = 0.0;
                    if (ns_shader_try_const_f64(e, a1, &lo_v) && ns_shader_try_const_f64(e, a2, &hi_v) && lo_v <= hi_v) {
                        ns_shader_cstr(dst, "clamp(");
                        ns_shader_try(ns_shader_emit_delimited_expr(e, a0, dst));
                        ns_shader_cstr(dst, ", ");
                        ns_shader_try(ns_shader_emit_delimited_expr(e, a1, dst));
                        ns_shader_cstr(dst, ", ");
                        ns_shader_try(ns_shader_emit_delimited_expr(e, a2, dst));
                        ns_shader_cstr(dst, ")");
                    } else {
                        ns_shader_cstr(dst, "min(max(");
                        ns_shader_try(ns_shader_emit_delimited_expr(e, a0, dst));
                        ns_shader_cstr(dst, ", ");
                        ns_shader_try(ns_shader_emit_delimited_expr(e, a1, dst));
                        ns_shader_cstr(dst, "), ");
                        ns_shader_try(ns_shader_emit_delimited_expr(e, a2, dst));
                        ns_shader_cstr(dst, ")");
                    }
                    return ns_return_ok_void;
                }
                const char *bname = tb == NS_SHADER_TRIVIAL_MIN ? "min" :
                                    tb == NS_SHADER_TRIVIAL_MAX ? "max" :
                                    tb == NS_SHADER_TRIVIAL_ABS ? "abs" :
                                    tb == NS_SHADER_TRIVIAL_FRACT ? "fract" : "mix";
                ns_shader_cstr(dst, bname);
                ns_shader_cstr(dst, "(");
                i32 next_a = n->next;
                for (i32 a = 0; a < n->call_expr.arg_count; ++a) {
                    if (a > 0) ns_shader_cstr(dst, ", ");
                    ns_shader_try(ns_shader_emit_delimited_expr(e, next_a, dst));
                    next_a = e->ctx->nodes[next_a].next;
                }
                ns_shader_cstr(dst, ")");
                return ns_return_ok_void;
            }
            ns_shader_emit_ident(e, dst, s->name);
            callee_mask = ns_shader_fn_mask(e, fn_idx);
            callee_storage_buffers = ns_shader_fn_storage_buffers(e, fn_idx);
        }
        ns_shader_cstr(dst, "(");
        i32 next = n->next;
        for (i32 a = 0; a < n->call_expr.arg_count; ++a) {
            if (a > 0) ns_shader_cstr(dst, ", ");
            ns_shader_try(ns_shader_emit_delimited_expr(e, next, dst));
            next = e->ctx->nodes[next].next;
        }
        // Pass on whatever the callee reaches through the stage intrinsics.
        ns_bool first_resource = n->call_expr.arg_count == 0;
        ns_shader_emit_resource_list(e, dst, callee_mask, false, &first_resource);
        ns_shader_emit_storage_buffer_list(e, dst, callee_storage_buffers, false, &first_resource);
        ns_shader_cstr(dst, ")");
        return ns_return_ok_void;
    }
    case NS_AST_DESIG_EXPR: return ns_shader_emit_desig(e, n, dst);
    case NS_AST_CAST_EXPR: {
        ns_return_type rt = ns_vm_parse_type_by_token(e->vm, n->cast_expr.type, loc);
        if (ns_return_is_error(rt)) return ns_return_change_type(void, rt);
        ns_type t = ns_enum_underlying_type(e->vm, rt.r);
        ns_type src_t = ns_enum_underlying_type(e->vm, ns_shader_infer(e, n->cast_expr.expr));
        if (ns_type_is_fp4(t) || ns_type_is_fp4(src_t)) {
            if (ns_type_is_fp4(t) && ns_type_is_fp4(src_t)) {
                return ns_shader_emit_expr(e, n->cast_expr.expr, dst);
            }
            if (ns_type_is_fp4(t) && ns_type_is(src_t, NS_TYPE_F32)) {
                ns_shader_cstr(dst, "ns_fp4_encode(");
                ns_shader_try(ns_shader_emit_expr(e, n->cast_expr.expr, dst));
                ns_shader_cstr(dst, ")");
                return ns_return_ok_void;
            }
            if (ns_type_is_fp4(src_t) && ns_type_is(t, NS_TYPE_F32)) {
                ns_shader_cstr(dst, "ns_fp4_decode(");
                ns_shader_try(ns_shader_emit_expr(e, n->cast_expr.expr, dst));
                ns_shader_cstr(dst, ")");
                return ns_return_ok_void;
            }
            return ns_return_error(void, loc, NS_ERR_EVAL, "shader: fp4 only casts to and from f32.");
        }
        if (!ns_type_is_number(t) && !ns_type_is(t, NS_TYPE_BOOL)) {
            return ns_return_error(void, loc, NS_ERR_EVAL, "shader: only numeric casts are supported in shader fns.");
        }
        if (ns_shader_wgsl_can_elide_cast(e, i)) {
            return ns_shader_emit_expr(e, n->cast_expr.expr, dst);
        }
        ns_str tn = {.data = ns_null, .len = 0, .dynamic = true};
        ns_return_void r = ns_shader_type_name(e, t, &tn, loc);
        if (ns_return_is_error(r)) {
            ns_array_free(tn.data);
            return r;
        }
        if (e->target == NS_SHADER_HLSL) {
            ns_shader_cstr(dst, "((");
            ns_shader_str(dst, tn);
            ns_shader_cstr(dst, ")(");
            ns_array_free(tn.data);
            ns_shader_try(ns_shader_emit_expr(e, n->cast_expr.expr, dst));
            ns_shader_cstr(dst, "))");
        } else {
            ns_shader_str(dst, tn);
            ns_array_free(tn.data);
            ns_shader_cstr(dst, "(");
            ns_shader_try(ns_shader_emit_expr(e, n->cast_expr.expr, dst));
            ns_shader_cstr(dst, ")");
        }
        return ns_return_ok_void;
    }
    case NS_AST_STR_FMT_EXPR: return ns_return_error(void, loc, NS_ERR_EVAL, "shader: string formatting is not supported in shader fns.");
    case NS_AST_INDEX_EXPR: {
        // Only the fixed-capacity local arrays declared below are indexable;
        // every other container is still rejected by its declaration.
        ns_type table = ns_shader_infer(e, n->index_expr.table);
        if (!ns_type_is_array(table)) {
            return ns_return_error(void, loc, NS_ERR_EVAL, "shader: only fixed-length local arrays can be indexed in shader fns.");
        }
        ns_shader_try(ns_shader_emit_expr(e, n->index_expr.table, dst));
        ns_shader_cstr(dst, "[");
        ns_shader_try(e->target == NS_SHADER_WGSL
                          ? ns_shader_emit_delimited_expr(e, n->index_expr.expr, dst)
                          : ns_shader_emit_expr(e, n->index_expr.expr, dst));
        ns_shader_cstr(dst, "]");
        return ns_return_ok_void;
    }
    case NS_AST_ARRAY_EXPR:
        // An array constructor only appears as a local declaration's
        // initializer, which the var-def statement emits as a declared length.
        return ns_return_error(void, loc, NS_ERR_EVAL, "shader: an array value can only initialize a local array binding in a shader fn.");
    case NS_AST_BLOCK_EXPR: return ns_return_error(void, loc, NS_ERR_EVAL, "shader: closures are not supported in shader fns.");
    default: return ns_return_error(void, loc, NS_ERR_EVAL, "shader: unsupported expression in shader fn.");
    }
}

// Call arguments and control-flow syntax already delimit their expression. A
// binary expression also carries an outer pair to preserve its AST grouping,
// so emitting it normally produces forms such as `sqrt((a - b))` and
// `if ((a == b))`. Strip only that redundant outer pair; nested binary
// expressions keep their own grouping.
static ns_return_void ns_shader_emit_delimited_expr(ns_shader_emit *e, i32 i, ns_str *dst) {
    if (e->target == NS_SHADER_WGSL) return ns_shader_emit_expr(e, i, dst);
    while (e->ctx->nodes[i].type == NS_AST_EXPR) i = e->ctx->nodes[i].expr.body;
    if (e->ctx->nodes[i].type != NS_AST_BINARY_EXPR) return ns_shader_emit_expr(e, i, dst);

    ns_str expr = {.data = ns_null, .len = 0, .dynamic = true};
    ns_return_void r = ns_shader_emit_expr(e, i, &expr);
    if (ns_return_is_error(r)) {
        ns_array_free(expr.data);
        return r;
    }
    ns_bool wrapped = expr.len >= 2 && expr.data[0] == '(' && expr.data[expr.len - 1] == ')';
    if (wrapped) {
        i32 depth = 0;
        for (i32 k = 0; k < expr.len - 1; ++k) {
            if (expr.data[k] == '(') ++depth;
            else if (expr.data[k] == ')') --depth;
            if (depth == 0) {
                wrapped = false;
                break;
            }
        }
    }
    if (wrapped) {
        ns_str_append_len(dst, expr.data + 1, expr.len - 2);
    } else {
        ns_shader_str(dst, expr);
    }
    ns_array_free(expr.data);
    return ns_return_ok_void;
}

// ---------------------------------------------------------------------------
// statement emission
// ---------------------------------------------------------------------------
static void ns_shader_flush_pre(ns_shader_emit *e) {
    if (e->pre.len > 0) {
        ns_shader_str(&e->out, e->pre);
        ns_array_set_length(e->pre.data, 0);
        e->pre.len = 0;
    }
}

static ns_str ns_shader_lhs_root_ident(ns_shader_emit *e, i32 node);

// Private to ns_shader.c. Instrument Metal entry points in the normal AST
// emitter, so a sample, condition or return expression is evaluated once.
// One event contains its static site ID followed by the lane bit patterns.
static ns_bool ns_shader_debug_position(ns_shader_emit *e) {
    ns_symbol *s = e->debug_entry;
    if (!ns_array_length(s->fn.args) || !ns_type_is(s->fn.args[0].val.t, NS_TYPE_STRUCT)) return false;
    ns_symbol *io = &e->vm->symbols[ns_type_index(s->fn.args[0].val.t)];
    for (i32 i = 0; i < (i32)ns_array_length(io->st.fields); ++i)
        if (ns_shader_is_position_field(e->vm, &io->st.fields[i])) return true;
    return false;
}

static void ns_shader_debug_lanes(ns_shader_emit *e, i32 line, ns_str name, ns_str expr, const char *kind, i32 width) {
    ns_str *map = &e->debug_map;
    ns_shader_i32(map, line);
    ns_shader_cstr(map, " ");
    ns_shader_i32(map, e->indent);
    ns_shader_cstr(map, " ");
    ns_shader_cstr(map, kind);
    ns_shader_i32(map, width);
    ns_shader_cstr(map, " ");
    ns_shader_str(map, name);
    ns_shader_cstr(map, "\n");
    e->debug_words += width + 1;
    ns_str *out = &e->out;
    ns_shader_pad(out, e->indent);
    ns_shader_cstr(out, "if (ns_frame_row_id) { if (ns_frame_cursor + ");
    ns_shader_i32(out, width + 1);
    ns_shader_cstr(out, "u <= ns_frame_stride) {\n");
    for (i32 k = -1; k < width; k++) {
        ns_shader_pad(out, e->indent + 1);
        ns_shader_cstr(out, "atomic_store_explicit(ns_frame_debug + ns_frame_row_id + ns_frame_cursor++, ");
        if (k < 0) {
            ns_shader_i32(out, ++e->debug_steps);
            ns_shader_cstr(out, "u");
        } else {
            ns_shader_cstr(out, kind[0] == 'f' ? "as_type<uint>(" : "uint(");
            ns_shader_str(out, expr);
            if (width > 1) {
                ns_shader_cstr(out, "[");
                ns_shader_i32(out, k);
                ns_shader_cstr(out, "]");
            }
            ns_shader_cstr(out, ")");
        }
        ns_shader_cstr(out, ", memory_order_relaxed);\n");
    }
    ns_shader_cstr(out, "} else { ns_frame_cursor = ns_frame_stride + 1u; }\n");
    ns_shader_cstr(out, "atomic_store_explicit(ns_frame_debug + ns_frame_row_id, ns_frame_cursor, memory_order_relaxed); }\n");
}

static void ns_shader_debug_event(ns_shader_emit *e, i32 line, ns_str name, ns_str expr, ns_type t) {
    const char *kind;
    i32 width = 1;
    t = ns_enum_underlying_type(e->vm, t);
    if (ns_type_is_array(t) || ns_type_is_ref(t)) return;
    switch (t.type) {
    case NS_TYPE_F32: case NS_TYPE_F64: kind = "f"; break;
    case NS_TYPE_BOOL: kind = "b"; break;
    case NS_TYPE_I8: case NS_TYPE_I16: case NS_TYPE_I32: kind = "i"; break;
    case NS_TYPE_U8: case NS_TYPE_U16: case NS_TYPE_U32: kind = "u"; break;
    case NS_TYPE_STRUCT: {
        ns_symbol *s = &e->vm->symbols[ns_type_index(t)];
        if (!ns_shader_is_simd(s)) return;
        width = ns_shader_simd_dim(s->name);
        if (width < 2 || width > 4) return;
        kind = "f";
        break;
    }
    default: return;
    }
    ns_shader_debug_lanes(e, line, name, expr, kind, width);
}

static void ns_shader_debug_value(ns_shader_emit *e, i32 line, ns_str name, ns_str expr, ns_type t) {
    if (ns_type_is_array(t) || ns_type_is_ref(t)) return;
    if (!ns_type_is(t, NS_TYPE_STRUCT) || ns_shader_is_simd(&e->vm->symbols[ns_type_index(t)])) {
        ns_shader_debug_event(e, line, name, expr, t);
        return;
    }
    ns_symbol *s = &e->vm->symbols[ns_type_index(t)];
    for (i32 i = 0; i < (i32)ns_array_length(s->st.fields); i++) {
        ns_struct_field *field = &s->st.fields[i];
        ns_str label = {.dynamic = true}, access = {.dynamic = true};
        ns_shader_str(&label, name);
        ns_shader_cstr(&label, ".");
        ns_shader_str(&label, field->name);
        ns_shader_str(&access, expr);
        ns_shader_cstr(&access, ".");
        ns_shader_emit_ident(e, &access, field->name);
        ns_shader_debug_event(e, line, label, access, field->t);
        ns_array_free(label.data);
        ns_array_free(access.data);
    }
}

static void ns_shader_debug_local(ns_shader_emit *e, i32 line, ns_str name, ns_type t) {
    ns_str expr = {.dynamic = true};
    ns_shader_emit_ident(e, &expr, name);
    ns_shader_debug_value(e, line, name, expr, t);
    ns_array_free(expr.data);
}

static void ns_shader_debug_assignment(ns_shader_emit *e, i32 i) {
    ns_ast_t *n = &e->ctx->nodes[i];
    while (n->type == NS_AST_EXPR) n = &e->ctx->nodes[n->expr.body];
    if (e->debug_compute && n->type == NS_AST_CALL_EXPR) {
        ns_token_t token = e->ctx->nodes[n->call_expr.callee].primary_expr.token;
        ns_str call = ns_shader_intrinsic_name(token.val);
        i32 line = ns_ctx_loc(e->ctx, token.line, 0).l;
        // Use the value consumed by the write, never reload shared storage
        // or re-evaluate an expression which could contain an atomic.
        if (ns_str_equals_STR(call, "kernel_buffer_store_i32"))
            ns_shader_debug_event(e, line, ns_str_cstr("buffer.store"), ns_str_cstr("ns_frame_stored_i"), ns_type_i32);
        else if (ns_str_equals_STR(call, "kernel_buffer_store_f32") || ns_str_equals_STR(call, "shader_shared_store_f32"))
            ns_shader_debug_event(e, line, ns_shader_workgroup_use(call) ? ns_str_cstr("shared.store") : ns_str_cstr("buffer.store"),
                                  ns_str_cstr("ns_frame_stored_f"), ns_type_f32);
        else
            ns_shader_debug_lanes(e, line, token.val, ns_str_cstr("1u"), "e", 1);
        return;
    }
    if (n->type != NS_AST_BINARY_EXPR) return;
    ns_token_t op = n->binary_expr.op;
    if (op.type != NS_TOKEN_ASSIGN && op.type != NS_TOKEN_ASSIGN_OP) return;
    ns_str name = ns_shader_lhs_root_ident(e, n->binary_expr.left);
    if (!name.len) return;
    ns_type t = ns_shader_local_type(e, name);
    if (ns_type_is_unknown(t) || ns_type_is_ref(t) || ns_type_is_array(t)) return;
    ns_ast_t *lhs = &e->ctx->nodes[n->binary_expr.left];
    i32 line = ns_ctx_loc(e->ctx, op.line, 0).l;
    if (lhs->type == NS_AST_PRIMARY_EXPR) {
        ns_shader_debug_local(e, line, name, t);
        return;
    }
    // Only reread the written field. Its siblings may still be undefined,
    // and replaying an index expression could repeat a side effect.
    if (lhs->type != NS_AST_MEMBER_EXPR || e->ctx->nodes[lhs->member_expr.left].type != NS_AST_PRIMARY_EXPR) return;
    ns_ast_t *field = &e->ctx->nodes[lhs->member_expr.right];
    if (field->type != NS_AST_PRIMARY_EXPR) return;
    ns_str label = {.dynamic = true}, access = {.dynamic = true};
    ns_shader_str(&label, name);
    ns_shader_cstr(&label, ".");
    ns_shader_str(&label, field->primary_expr.token.val);
    ns_return_void result = ns_shader_emit_expr(e, n->binary_expr.left, &access);
    if (!ns_return_is_error(result)) ns_shader_debug_value(e, line, label, access, ns_shader_infer(e, n->binary_expr.left));
    ns_array_free(label.data);
    ns_array_free(access.data);
}

static void ns_shader_debug_load(ns_str *out, i32 word) {
    ns_shader_cstr(out, "atomic_load_explicit(ns_frame_debug + ");
    ns_shader_i32(out, word);
    ns_shader_cstr(out, ", memory_order_relaxed)");
}

// Compute rows are group-major, then Metal's x-fastest local index.
// Recording predicates never gate the actual kernel or its barriers.
static void ns_shader_debug_group(ns_str *out) {
    ns_shader_cstr(out, "        uint3 ns_frame_group = ns_workgroup_id - uint3(");
    for (i32 k = 3; k <= 8; ++k) {
        if (k == 6) ns_shader_cstr(out, ");\n        uint3 ns_frame_span = uint3(");
        else if (k != 3) ns_shader_cstr(out, ", ");
        ns_shader_debug_load(out, k);
    }
    ns_shader_cstr(out, ");\n        if (all(ns_frame_group < ns_frame_span)) {\n"
                       "            uint ns_frame_idx = (ns_frame_group.z * ns_frame_span.y + ns_frame_group.y)"
                       " * ns_frame_span.x + ns_frame_group.x;\n            ns_frame_row_id = ");
    ns_shader_debug_load(out, 2);
    ns_shader_cstr(out, " + (ns_frame_idx * ");
    ns_shader_debug_load(out, 10);
    ns_shader_cstr(out, " + ns_frame_lane) * ns_frame_stride;\n        }\n");
}

static void ns_shader_debug_begin(ns_shader_emit *e) {
    ns_str *out = &e->out;
    ns_symbol *s = e->debug_entry;
    ns_ast_t *fn = &e->ctx->nodes[s->fn.ast];
    ns_code_loc loc = ns_ctx_loc(e->ctx, fn->fn_def.name.line, 0);
    e->debug_map = (ns_str){.dynamic = true};
    e->debug_steps = 0;
    e->debug_words = 3;
    ns_shader_cstr(out, "    uint ns_frame_row_id = 0u, ns_frame_cursor = 3u, ns_frame_stride = ");
    ns_shader_debug_load(out, 1);
    ns_shader_cstr(out, ";\n    if (ns_frame_stride) {\n");
    if (e->debug_compute) {
        ns_shader_debug_group(out);
    } else if (e->record_vertex) {
        ns_shader_cstr(out, "        uint ns_frame_idx = atomic_fetch_add_explicit(ns_frame_debug + 10, 1u, memory_order_relaxed);\n");
        ns_shader_cstr(out, "        if (ns_frame_idx < ");
        ns_shader_debug_load(out, 3);
        ns_shader_cstr(out, ") { ns_frame_row_id = ");
        ns_shader_debug_load(out, 2);
        ns_shader_cstr(out, " + ns_frame_idx * ns_frame_stride;\n");
        ns_shader_cstr(out, "        atomic_store_explicit(ns_frame_debug + ns_frame_row_id + 1, ns_vertex_id, memory_order_relaxed);\n");
        ns_shader_cstr(out, "        atomic_store_explicit(ns_frame_debug + ns_frame_row_id + 2, ns_instance_id, memory_order_relaxed); }\n");
    } else {
        ns_shader_cstr(out, "        uint2 ns_frame_pixel = uint2(");
        if (ns_shader_debug_position(e)) {
            ns_shader_emit_ident(e, out, s->fn.args[0].name);
            ns_shader_cstr(out, ".position");
        } else ns_shader_cstr(out, "ns_frame_coord");
        ns_shader_cstr(out, ".xy) - uint2(");
        ns_shader_debug_load(out, 4);
        ns_shader_cstr(out, ", ");
        ns_shader_debug_load(out, 5);
        ns_shader_cstr(out, ");\n        uint ns_frame_width = ");
        ns_shader_debug_load(out, 6);
        ns_shader_cstr(out, ";\n        if (ns_frame_pixel.x < ns_frame_width && ns_frame_pixel.y < ");
        ns_shader_debug_load(out, 7);
        ns_shader_cstr(out, ") {\n            uint ns_frame_hits = ");
        ns_shader_debug_load(out, 8);
        ns_shader_cstr(out, ";\n            uint ns_frame_base = ");
        ns_shader_debug_load(out, 2);
        ns_shader_cstr(out, " + (ns_frame_pixel.y * ns_frame_width + ns_frame_pixel.x) * (1u + ns_frame_stride * ns_frame_hits);\n");
        ns_shader_cstr(out, "            uint ns_frame_hit = atomic_fetch_add_explicit(ns_frame_debug + ns_frame_base, 1u, memory_order_relaxed);\n");
        ns_shader_cstr(out, "            if (ns_frame_hit < ns_frame_hits) ns_frame_row_id = ns_frame_base + 1u + ns_frame_hit * ns_frame_stride;\n        }\n");
    }
    ns_shader_cstr(out, "    }\n");
    if (e->debug_compute) {
        ns_shader_cstr(out, "    int ns_frame_stored_i; float ns_frame_stored_f;\n");
        ns_shader_debug_lanes(e, loc.l, ns_str_cstr("group_id"), ns_str_cstr("ns_workgroup_id"), "u", 3);
        ns_shader_debug_lanes(e, loc.l, ns_str_cstr("local_id"), ns_str_cstr("ns_local_id"), "u", 3);
        ns_shader_debug_lanes(e, loc.l, ns_str_cstr("global_id"), ns_str_cstr("ns_global_id"), "u", 3);
    } else if (e->record_vertex) {
        ns_shader_debug_value(e, loc.l, ns_str_cstr("vertex_id"), ns_str_cstr("ns_vertex_id"), ns_type_u32);
        ns_shader_debug_value(e, loc.l, ns_str_cstr("instance_id"), ns_str_cstr("ns_instance_id"), ns_type_u32);
    }
    for (i32 i = 0; i < (i32)ns_array_length(s->fn.args); ++i)
        ns_shader_debug_local(e, loc.l, s->fn.args[i].name, s->fn.args[i].val.t);
}

// Keep the entry source in the capture, independent of later local edits.
// Hex avoids injecting source comments or identifiers into the Metal lexer.
static void ns_shader_debug_finish(ns_shader_emit *e) {
    ns_ast_t *fn = &e->ctx->nodes[e->debug_entry->fn.ast];
    ns_code_loc loc = ns_ctx_loc(e->ctx, fn->fn_def.name.line, 0);
    ns_str source = e->ctx->source, payload = {.dynamic = true};
    i32 start = fn->fn_def.name.line_start, end = fn->fn_def.end_offset;
    while (start >= 0 && start < source.len && (source.data[start] == '\n' || source.data[start] == '\r')) ++start;
    i32 basename = 0;
    for (i32 i = 0; i < loc.f.len; i++)
        if (loc.f.data[i] == '/' || loc.f.data[i] == '\\') basename = i + 1;
    if (loc.f.len > basename) ns_str_append_len(&payload, loc.f.data + basename, loc.f.len - basename);
    ns_shader_cstr(&payload, "\n");
    ns_shader_i32(&payload, loc.l);
    ns_shader_cstr(&payload, "\n");
    ns_shader_i32(&payload, e->debug_steps);
    ns_shader_cstr(&payload, "\n");
    ns_shader_str(&payload, e->debug_map);
    if (start >= 0 && end > start && end <= source.len)
        ns_str_append_len(&payload, source.data + start, end - start);
    ns_shader_cstr(&e->out, e->debug_compute ? "\n// NSDBG1C " : e->record_vertex ? "\n// NSDBG1V " : "\n// NSDBG1F ");
    ns_shader_i32(&e->out, e->debug_words > 256 ? 256 : e->debug_words);
    ns_shader_cstr(&e->out, " ");
    const char *hex = "0123456789abcdef";
    for (i32 i = 0; i < payload.len; ++i) {
        u8 byte = (u8)payload.data[i];
        char pair[2] = {hex[byte >> 4], hex[byte & 15]};
        ns_str_append_len(&e->out, pair, 2);
    }
    ns_array_free(payload.data);
}

static ns_return_void ns_shader_emit_block_with_prefix(ns_shader_emit *e, i32 i, const char *prefix) {
    ns_ast_t *n = &e->ctx->nodes[i];
    i32 mark = (i32)ns_array_length(e->locals);
    ns_shader_cstr(&e->out, "{\n");
    e->indent++;
    if (e->debug_entry && e->indent == 1) ns_shader_debug_begin(e);
    if (e->debug_entry && e->debug_loop_line) {
        ns_shader_local var = e->locals[ns_array_length(e->locals) - 1];
        ns_shader_debug_local(e, e->debug_loop_line, var.name, var.t);
        e->debug_loop_line = 0;
    }
    if (prefix) {
        ns_shader_pad(&e->out, e->indent);
        ns_shader_cstr(&e->out, prefix);
    }
    if (n->type == NS_AST_COMPOUND_STMT) {
        ns_ast_t *stmt = n;
        for (i32 count = 0; count < n->compound_stmt.count; ++count) {
            ns_shader_try(ns_shader_emit_stmt(e, stmt->next));
            stmt = &e->ctx->nodes[stmt->next];
        }
    } else {
        ns_shader_try(ns_shader_emit_stmt(e, i));
    }
    e->indent--;
    ns_shader_pad(&e->out, e->indent);
    ns_shader_cstr(&e->out, "}");
    ns_array_set_length(e->locals, mark);
    return ns_return_ok_void;
}

static ns_return_void ns_shader_emit_block(ns_shader_emit *e, i32 i) {
    return ns_shader_emit_block_with_prefix(e, i, ns_null);
}

// Capture the actual result of each return once. Metal can reorder,
// elide or repeat indexed invocations, so store both built-in IDs
// and give each invocation its own record, even for shared vertices.
static void ns_shader_emit_vertex_record(ns_shader_emit *e) {
    ns_shader_cstr(&e->out, ";\n");
    ns_shader_pad(&e->out, e->indent + 1);
    ns_shader_cstr(&e->out, "uint ns_frame_limit = atomic_load_explicit(ns_frame_mesh + 1, memory_order_relaxed);\n");
    ns_shader_pad(&e->out, e->indent + 1);
    ns_shader_cstr(&e->out, "if (ns_frame_limit) {\n");
    ns_shader_pad(&e->out, e->indent + 2);
    ns_shader_cstr(&e->out, "uint ns_frame_row = atomic_fetch_add_explicit(ns_frame_mesh, 1u, memory_order_relaxed);\n");
    ns_shader_pad(&e->out, e->indent + 2);
    ns_shader_cstr(&e->out, "if (ns_frame_row < ns_frame_limit) {\n");
    for (i32 lane = 0; lane < 6; ++lane) {
        ns_shader_pad(&e->out, e->indent + 3);
        ns_shader_cstr(&e->out, "atomic_store_explicit(ns_frame_mesh + 6u * ns_frame_row + ");
        ns_shader_i32(&e->out, 32 + lane);
        ns_shader_cstr(&e->out, ", ");
        if (lane < 2) ns_shader_cstr(&e->out, lane ? "ns_instance_id" : "ns_vertex_id");
        else {
            ns_shader_cstr(&e->out, "as_type<uint>(ns_frame_result.position[");
            ns_shader_i32(&e->out, lane - 2);
            ns_shader_cstr(&e->out, "])");
        }
        ns_shader_cstr(&e->out, ", memory_order_relaxed);\n");
    }
    ns_shader_pad(&e->out, e->indent + 1);
    ns_shader_cstr(&e->out, "} }\n");
    ns_shader_pad(&e->out, e->indent + 1);
    ns_shader_cstr(&e->out, "return ns_frame_result; }");
}

static ns_return_void ns_shader_emit_stmt(ns_shader_emit *e, i32 i) {
    ns_ast_t *n = &e->ctx->nodes[i];
    if (n->type == NS_AST_EXPR && e->ctx->nodes[n->expr.body].type == NS_AST_MATCH_EXPR)
        return ns_shader_emit_match(e, &e->ctx->nodes[n->expr.body]);
    if (n->type == NS_AST_IF_STMT || n->type == NS_AST_FOR_STMT || n->type == NS_AST_LOOP_STMT) e->branches++;
    ns_code_loc loc = ns_shader_loc(e, n);
    switch (n->type) {
    case NS_AST_VAR_DEF: {
        if (n->var_def.is_ref) return ns_return_error(void, loc, NS_ERR_EVAL, "shader: ref bindings are not supported in shader fns.");
        // `let name = [T](N)` with a constant N is the one container shape a
        // shader accepts: a fixed-capacity local array, which every target
        // declares by value with no initializer. Element writes come from
        // ordinary indexed assignments.
        if (n->var_def.expr != 0 && e->ctx->nodes[n->var_def.expr].type == NS_AST_ARRAY_EXPR) {
            ns_ast_t *array = &e->ctx->nodes[n->var_def.expr];
            i32 length = 0;
            ns_shader_try(ns_shader_const_i32(e, array->array_expr.count_expr, array->array_expr.literal, &length, loc));
            ns_type element = ns_shader_array_element(array->array_expr.rt);
            if (ns_type_is_unknown(element)) {
                return ns_return_error(void, loc, NS_ERR_EVAL, "shader: cannot infer the element type of a local array.");
            }
            ns_shader_try(ns_shader_collect_type(e, element, loc));

            ns_str line = {.data = ns_null, .len = 0, .dynamic = true};
            ns_return_void r = ns_return_ok_void;
            if (e->target == NS_SHADER_WGSL) {
                ns_shader_cstr(&line, "var ");
                ns_shader_emit_ident(e, &line, n->var_def.name.val);
                ns_shader_cstr(&line, ": array<");
                r = ns_shader_type_name(e, element, &line, loc);
                ns_shader_cstr(&line, ", ");
                ns_shader_i32(&line, length);
                ns_shader_cstr(&line, ">");
            } else {
                r = ns_shader_type_name(e, element, &line, loc);
                ns_shader_cstr(&line, " ");
                ns_shader_emit_ident(e, &line, n->var_def.name.val);
                ns_shader_cstr(&line, "[");
                ns_shader_i32(&line, length);
                ns_shader_cstr(&line, "]");
            }
            if (ns_return_is_error(r)) {
                ns_array_free(line.data);
                return r;
            }
            ns_shader_flush_pre(e);
            ns_shader_pad(&e->out, e->indent);
            ns_shader_str(&e->out, line);
            ns_shader_cstr(&e->out, ";\n");
            ns_array_free(line.data);
            ns_array_push(e->locals, ((ns_shader_local){.name = n->var_def.name.val, .t = array->array_expr.rt, .array_len = length}));
            return ns_return_ok_void;
        }
        ns_type t = ns_type_unknown;
        if (n->var_def.type != 0) {
            ns_return_type rt = ns_vm_parse_type(e->vm, e->ctx, &e->ctx->nodes[n->var_def.type]);
            if (ns_return_is_error(rt)) return ns_return_change_type(void, rt);
            t = rt.r;
        } else if (n->var_def.expr != 0) {
            t = ns_shader_infer(e, n->var_def.expr);
        } else {
            t = n->var_def.rt;
        }
        if (ns_type_is_unknown(t)) {
            snprintf(ns_shader_err, sizeof(ns_shader_err), "shader: cannot infer the type of `%.*s`; add a type label.", n->var_def.name.val.len,
                     n->var_def.name.val.data);
            return ns_return_error(void, loc, NS_ERR_EVAL, ns_shader_err);
        }

        ns_str line = {.data = ns_null, .len = 0, .dynamic = true};
        ns_return_void r = ns_return_ok_void;
        if (e->target == NS_SHADER_WGSL) {
            ns_bool is_mut = n->var_def.expr == 0 || ns_shader_name_assigned(e, n->var_def.name.val);
            ns_shader_cstr(&line, is_mut ? "var " : "let ");
            ns_shader_emit_ident(e, &line, n->var_def.name.val);
            ns_shader_cstr(&line, ": ");
            r = ns_shader_type_name(e, t, &line, loc);
        } else {
            r = ns_shader_type_name(e, t, &line, loc);
        }
        if (!ns_return_is_error(r)) {
            if (e->target != NS_SHADER_WGSL) {
                ns_shader_cstr(&line, " ");
                ns_shader_emit_ident(e, &line, n->var_def.name.val);
            }
            if (n->var_def.expr != 0) {
                ns_shader_cstr(&line, " = ");
                r = e->target == NS_SHADER_WGSL
                        ? ns_shader_emit_delimited_expr(e, n->var_def.expr, &line)
                        : ns_shader_emit_expr(e, n->var_def.expr, &line);
            }
        }
        if (ns_return_is_error(r)) {
            ns_array_free(line.data);
            return r;
        }
        ns_shader_flush_pre(e);
        ns_shader_pad(&e->out, e->indent);
        ns_shader_str(&e->out, line);
        ns_shader_cstr(&e->out, ";\n");
        ns_array_free(line.data);
        ns_array_push(e->locals, ((ns_shader_local){.name = n->var_def.name.val, .t = t}));
        if (e->debug_entry && n->var_def.expr)
            ns_shader_debug_local(e, ns_ctx_loc(e->ctx, n->var_def.name.line, 0).l, n->var_def.name.val, t);
        return ns_return_ok_void;
    }
    case NS_AST_JUMP_STMT: {
        ns_str label = n->jump_stmt.label.val;
        if (e->debug_compute) ns_shader_debug_lanes(e, loc.l, label, ns_str_cstr("1u"), "e", 1);
        ns_str line = {.data = ns_null, .len = 0, .dynamic = true};
        ns_bool record = e->record_vertex && n->jump_stmt.expr && ns_str_equals_STR(label, "return");
        ns_bool debug_return = e->debug_entry && n->jump_stmt.expr && ns_str_equals_STR(label, "return");
        if (record || debug_return) ns_shader_cstr(&line, "{ auto ns_frame_result =");
        else ns_shader_str(&line, label);
        if (n->jump_stmt.expr != 0) {
            ns_shader_cstr(&line, " ");
            ns_return_void r = e->target == NS_SHADER_WGSL
                                   ? ns_shader_emit_delimited_expr(e, n->jump_stmt.expr, &line)
                                   : ns_shader_emit_expr(e, n->jump_stmt.expr, &line);
            if (ns_return_is_error(r)) {
                ns_array_free(line.data);
                return r;
            }
        }
        ns_shader_flush_pre(e);
        ns_shader_pad(&e->out, e->indent);
        ns_shader_str(&e->out, line);
        if (debug_return) {
            ns_shader_cstr(&e->out, ";\n");
            ns_shader_debug_value(e, loc.l, ns_str_cstr("return"), ns_str_cstr("ns_frame_result"), e->debug_entry->fn.ret);
        }
        if (record) ns_shader_emit_vertex_record(e);
        else if (debug_return) ns_shader_cstr(&e->out, "return ns_frame_result; }");
        ns_shader_cstr(&e->out, ";\n");
        ns_array_free(line.data);
        return ns_return_ok_void;
    }
    case NS_AST_IF_STMT: {
        ns_str cond = {.data = ns_null, .len = 0, .dynamic = true};
        ns_return_void r = ns_shader_emit_delimited_expr(e, n->if_stmt.condition, &cond);
        if (ns_return_is_error(r)) {
            ns_array_free(cond.data);
            return r;
        }
        ns_shader_flush_pre(e);
        ns_shader_pad(&e->out, e->indent);
        if (e->debug_entry) {
            ns_shader_cstr(&e->out, "{ bool ns_frame_branch = bool(");
            ns_shader_str(&e->out, cond);
            ns_shader_cstr(&e->out, ");\n");
            ns_shader_debug_value(e, loc.l, ns_str_cstr("if"), ns_str_cstr("ns_frame_branch"), ns_type_bool);
        }
        ns_shader_cstr(&e->out, "if (");
        if (e->debug_entry) ns_shader_cstr(&e->out, "ns_frame_branch");
        else ns_shader_str(&e->out, cond);
        ns_shader_cstr(&e->out, ") ");
        ns_array_free(cond.data);
        ns_shader_try(ns_shader_emit_block(e, n->if_stmt.body));
        if (n->if_stmt.else_body != 0) {
            ns_shader_cstr(&e->out, " else ");
            ns_shader_try(ns_shader_emit_block(e, n->if_stmt.else_body));
        }
        if (e->debug_entry) ns_shader_cstr(&e->out, " }");
        ns_shader_cstr(&e->out, "\n");
        return ns_return_ok_void;
    }
    case NS_AST_FOR_STMT: {
        ns_ast_t *gen = &e->ctx->nodes[n->for_stmt.generator];
        if (gen->type != NS_AST_GEN_EXPR || !gen->gen_expr.range) {
            return ns_return_error(void, loc, NS_ERR_EVAL, "shader: only `for i in a .. b` and `for i in a ..< b` range loops are supported in shader fns.");
        }
        ns_str from = {.data = ns_null, .len = 0, .dynamic = true};
        ns_str to = {.data = ns_null, .len = 0, .dynamic = true};
        ns_return_void r = ns_shader_emit_expr(e, gen->gen_expr.from, &from);
        if (!ns_return_is_error(r)) r = ns_shader_emit_expr(e, gen->gen_expr.to, &to);
        if (ns_return_is_error(r)) {
            ns_array_free(from.data);
            ns_array_free(to.data);
            return r;
        }
        ns_str name = gen->gen_expr.name.val;
        ns_shader_flush_pre(e);
        ns_shader_pad(&e->out, e->indent);
        // A zero step exits a closed loop at INT_MAX, even after continue.
        ns_bool closed = gen->gen_expr.inclusive;
        ns_bool wgsl = e->target == NS_SHADER_WGSL;
        char step[48];
        if (closed) {
            snprintf(step, sizeof(step), "ns_step_%d", i);
            ns_shader_cstr(&e->out, wgsl ? "var " : "int ");
            ns_shader_cstr(&e->out, step);
            ns_shader_cstr(&e->out, " = 1; ");
        }
        ns_shader_cstr(&e->out, wgsl ? "for (var " : "for (int ");
        ns_shader_emit_ident(e, &e->out, name);
        if (e->target == NS_SHADER_WGSL) ns_shader_cstr(&e->out, ": i32");
        ns_shader_cstr(&e->out, " = ");
        ns_shader_str(&e->out, from);
        ns_shader_cstr(&e->out, "; ");
        if (closed) {
            ns_shader_cstr(&e->out, step);
            ns_shader_cstr(&e->out, " != 0 && ");
        }
        ns_shader_emit_ident(e, &e->out, name);
        ns_shader_cstr(&e->out, closed ? " <= " : " < ");
        ns_shader_str(&e->out, to);
        ns_shader_cstr(&e->out, "; ");
        if (closed) {
            ns_shader_emit_ident(e, &e->out, name);
            ns_shader_cstr(&e->out, " += ");
            ns_shader_cstr(&e->out, step);
        } else if (wgsl) {
            ns_shader_emit_ident(e, &e->out, name);
            ns_shader_cstr(&e->out, "++");
        } else {
            ns_shader_cstr(&e->out, "++");
            ns_shader_emit_ident(e, &e->out, name);
        }
        ns_shader_cstr(&e->out, ") ");
        ns_array_free(from.data);
        ns_array_free(to.data);
        i32 mark = (i32)ns_array_length(e->locals);
        ns_array_push(e->locals, ((ns_shader_local){.name = name, .t = ns_type_i32}));
        if (e->debug_entry) {
            e->debug_loop_line = loc.l;
            e->debug_words = 256;
        }
        if (closed) {
            ns_shader_cstr(&e->out, "{ if (");
            ns_shader_emit_ident(e, &e->out, name);
            ns_shader_cstr(&e->out, " == 2147483647) { ");
            ns_shader_cstr(&e->out, step);
            ns_shader_cstr(&e->out, " = 0; } ");
        }
        ns_shader_try(ns_shader_emit_block(e, n->for_stmt.body));
        if (closed) ns_shader_cstr(&e->out, " }");
        ns_array_set_length(e->locals, mark);
        ns_shader_cstr(&e->out, "\n");
        return ns_return_ok_void;
    }
    case NS_AST_LOOP_STMT: {
        if (e->debug_entry) e->debug_words = 256;
        ns_str cond = {.data = ns_null, .len = 0, .dynamic = true};
        ns_return_void r = ns_shader_emit_delimited_expr(e, n->loop_stmt.condition, &cond);
        if (ns_return_is_error(r)) {
            ns_array_free(cond.data);
            return r;
        }
        if (e->pre.len && e->ctx->match_count) {
            // Evaluate the condition on each trip, including after continue.
            // A post-test loop skips the condition on its first trip.
            char first[48];
            snprintf(first, sizeof(first), "ns_first_%d", e->tmp_id++);
            ns_shader_pad(&e->out, e->indent);
            if (n->loop_stmt.do_first) {
                ns_shader_cstr(&e->out, e->target == NS_SHADER_WGSL ? "var " : "bool ");
                ns_shader_cstr(&e->out, first);
                ns_shader_cstr(&e->out, " = true;\n");
                ns_shader_pad(&e->out, e->indent);
            }
            ns_shader_cstr(&e->out, "while (true) {\n");
            e->indent++;
            if (n->loop_stmt.do_first) {
                ns_shader_pad(&e->out, e->indent);
                ns_shader_cstr(&e->out, "if (!");
                ns_shader_cstr(&e->out, first);
                ns_shader_cstr(&e->out, ") {\n");
                e->indent++;
            }
            ns_shader_flush_pre(e);
            ns_shader_pad(&e->out, e->indent);
            ns_shader_cstr(&e->out, "if (!(");
            ns_shader_str(&e->out, cond);
            ns_shader_cstr(&e->out, ")) { break; }\n");
            ns_array_free(cond.data);
            if (n->loop_stmt.do_first) {
                ns_shader_pad(&e->out, --e->indent);
                ns_shader_cstr(&e->out, "}\n");
                ns_shader_pad(&e->out, e->indent);
                ns_shader_cstr(&e->out, first);
                ns_shader_cstr(&e->out, " = false;\n");
            }
            ns_shader_pad(&e->out, e->indent);
            ns_shader_try(ns_shader_emit_block(e, n->loop_stmt.body));
            ns_shader_cstr(&e->out, "\n");
            ns_shader_pad(&e->out, --e->indent);
            ns_shader_cstr(&e->out, "}\n");
            return ns_return_ok_void;
        }
        ns_shader_flush_pre(e);
        ns_shader_pad(&e->out, e->indent);
        if (n->loop_stmt.do_first) {
            ns_shader_cstr(&e->out, "do ");
            ns_return_void rb = ns_shader_emit_block(e, n->loop_stmt.body);
            if (ns_return_is_error(rb)) {
                ns_array_free(cond.data);
                return rb;
            }
            ns_shader_cstr(&e->out, " while (");
            ns_shader_str(&e->out, cond);
            ns_shader_cstr(&e->out, ");\n");
        } else {
            ns_shader_cstr(&e->out, "while (");
            ns_shader_str(&e->out, cond);
            ns_shader_cstr(&e->out, ") ");
            ns_return_void rb = ns_shader_emit_block(e, n->loop_stmt.body);
            if (ns_return_is_error(rb)) {
                ns_array_free(cond.data);
                return rb;
            }
            ns_shader_cstr(&e->out, "\n");
        }
        ns_array_free(cond.data);
        return ns_return_ok_void;
    }
    case NS_AST_COMPOUND_STMT: {
        ns_shader_pad(&e->out, e->indent);
        ns_shader_try(ns_shader_emit_block(e, i));
        ns_shader_cstr(&e->out, "\n");
        return ns_return_ok_void;
    }
    case NS_AST_ASSERT_STMT: return ns_return_error(void, loc, NS_ERR_EVAL, "shader: assert is not supported in shader fns.");
    case NS_AST_FN_DEF:
    case NS_AST_STRUCT_DEF: return ns_return_error(void, loc, NS_ERR_EVAL, "shader: nested definitions are not supported in shader fns.");
    default: { // expression statement (assignment, call, ...)
        ns_str line = {.data = ns_null, .len = 0, .dynamic = true};
        ns_return_void r = ns_shader_emit_expr(e, i, &line);
        if (ns_return_is_error(r)) {
            ns_array_free(line.data);
            return r;
        }
        ns_shader_flush_pre(e);
        ns_shader_pad(&e->out, e->indent);
        ns_shader_str(&e->out, line);
        ns_shader_cstr(&e->out, ";\n");
        if (e->debug_entry) ns_shader_debug_assignment(e, i);
        ns_array_free(line.data);
        return ns_return_ok_void;
    }
    }
}

// ---------------------------------------------------------------------------
// struct emission with per-target stage annotations
// ---------------------------------------------------------------------------
static const char *ns_shader_hlsl_input_semantic(ns_str name, i32 *texcoord) {
    if (ns_str_equals(name, ns_str_cstr("position"))) return "POSITION";
    if (ns_str_equals(name, ns_str_cstr("normal"))) return "NORMAL";
    if (ns_str_equals(name, ns_str_cstr("tangent"))) return "TANGENT";
    if (ns_str_equals(name, ns_str_cstr("color"))) return "COLOR";
    ns_unused(texcoord);
    return ns_null; // TEXCOORD{n}, appended by the caller
}

static i32 ns_shader_fragment_target(ns_str name) {
    if (name.len != 6 || strncmp(name.data, "color", 5) != 0 || name.data[5] < '0' || name.data[5] > '3') return -1;
    return name.data[5] - '0';
}

// A fragment output may carry one explicit hardware depth beside its colour
// targets. Keeping the spelling structural, like `position` and `color0`,
// makes depth available without adding another shader-only intrinsic.
static ns_bool ns_shader_is_fragment_depth(ns_struct_field *field) {
    return ns_str_equals(field->name, ns_str_cstr("depth")) && ns_type_is(field->t, NS_TYPE_F32);
}

static ns_bool ns_shader_is_fragment_output(ns_vm *vm, i32 st_index) {
    if (st_index < 0 || st_index >= (i32)ns_array_length(vm->symbols)) return false;
    ns_symbol *s = &vm->symbols[st_index];
    if (s->type != NS_SYMBOL_STRUCT) return false;
    if (ns_shader_is_simd(s)) return false;
    i32 field_count = (i32)ns_array_length(s->st.fields);
    if (field_count < 1 || field_count > 5) return false;
    i32 color_count = field_count;
    if (ns_shader_is_fragment_depth(&s->st.fields[field_count - 1])) color_count--;
    if (color_count < 1 || color_count > 4) return false;
    for (i32 f = 0; f < color_count; ++f) {
        ns_struct_field *field = &s->st.fields[f];
        if (ns_shader_fragment_target(field->name) != f || !ns_type_is(field->t, NS_TYPE_STRUCT)) return false;
        ns_symbol *field_type = &vm->symbols[ns_type_index(field->t)];
        if (!ns_shader_is_simd(field_type) || ns_shader_simd_dim(field_type->name) != 4) return false;
    }
    if (color_count < field_count && !ns_shader_is_fragment_depth(&s->st.fields[color_count])) return false;
    return true;
}

static ns_return_void ns_shader_emit_struct(ns_shader_emit *e, i32 st_index) {
    ns_symbol *s = &e->vm->symbols[st_index];
    // A struct imported from a lib module has its ast index in that module's
    // transient parse ctx, so the node cannot be dereferenced here; its fields
    // (names, types) live in vm->symbols and are all the emission needs.
    ns_code_loc loc = ns_shader_is_main_tu(s) ? ns_shader_loc(e, &e->ctx->nodes[s->st.ast]) : ns_code_loc_nil;
    ns_bool is_vs_in = ns_shader_index_in(e->vs_inputs, st_index);
    ns_bool is_io = ns_shader_index_in(e->stage_ios, st_index);
    ns_bool is_fragment_output = ns_shader_is_fragment_output(e->vm, st_index);

    ns_shader_cstr(&e->out, "struct ");
    ns_shader_emit_ident(e, &e->out, s->name);
    ns_shader_cstr(&e->out, " {\n");
    i32 texcoord = 0;
    for (i32 f = 0, l = (i32)ns_array_length(s->st.fields); f < l; ++f) {
        ns_struct_field *field = &s->st.fields[f];
        i32 fragment_target = is_fragment_output ? ns_shader_fragment_target(field->name) : -1;
        ns_bool fragment_depth = is_fragment_output && ns_shader_is_fragment_depth(field);
        ns_shader_cstr(&e->out, "    ");
        if (e->target == NS_SHADER_WGSL) {
            if (fragment_target >= 0) {
                ns_shader_cstr(&e->out, "@location("); ns_shader_i32(&e->out, fragment_target); ns_shader_cstr(&e->out, ") ");
            } else if (fragment_depth) {
                ns_shader_cstr(&e->out, "@builtin(frag_depth) ");
            } else if (is_vs_in) {
                ns_shader_cstr(&e->out, "@location("); ns_shader_i32(&e->out, f); ns_shader_cstr(&e->out, ") ");
            } else if (is_io && ns_shader_is_position_field(e->vm, field)) {
                ns_shader_cstr(&e->out, "@builtin(position) ");
            } else if (is_io) {
                ns_shader_cstr(&e->out, "@location("); ns_shader_i32(&e->out, texcoord++); ns_shader_cstr(&e->out, ") ");
                if (ns_shader_flat_io(e->vm, field->t)) {
                    ns_shader_cstr(&e->out, "@interpolate(flat) ");
                } else if (ns_str_starts_with(s->name, ns_str_cstr("centroid_"))) {
                    ns_shader_cstr(&e->out, "@interpolate(perspective, centroid) ");
                }
            }
            ns_shader_emit_ident(e, &e->out, field->name);
            ns_shader_cstr(&e->out, ": ");
            ns_shader_try(ns_shader_type_name(e, field->t, &e->out, loc));
        } else {
            if (e->target == NS_SHADER_HLSL && is_io && !is_vs_in && !is_fragment_output &&
                !ns_shader_is_position_field(e->vm, field)) {
                if (ns_shader_flat_io(e->vm, field->t)) {
                    ns_shader_cstr(&e->out, "nointerpolation ");
                }
            }
            ns_shader_try(ns_shader_type_name(e, field->t, &e->out, loc));
            ns_shader_cstr(&e->out, " ");
            ns_shader_emit_ident(e, &e->out, field->name);
        }
        if (e->target == NS_SHADER_MSL) {
            if (fragment_target >= 0) {
                ns_shader_cstr(&e->out, " [[color(");
                ns_shader_i32(&e->out, fragment_target);
                ns_shader_cstr(&e->out, ")]]");
            } else if (fragment_depth) {
                ns_shader_cstr(&e->out, " [[depth(any)]]");
            } else if (is_vs_in) {
                ns_shader_cstr(&e->out, " [[attribute(");
                ns_shader_i32(&e->out, f);
                ns_shader_cstr(&e->out, ")]]");
            } else if (is_io && ns_shader_is_position_field(e->vm, field)) {
                ns_shader_cstr(&e->out, " [[position]]");
            } else if (is_io && ns_shader_flat_io(e->vm, field->t)) {
                ns_shader_cstr(&e->out, " [[flat]]");
            }
        } else if (e->target == NS_SHADER_HLSL) {
            if (fragment_target >= 0) {
                ns_shader_cstr(&e->out, " : SV_Target");
                ns_shader_i32(&e->out, fragment_target);
            } else if (fragment_depth) {
                ns_shader_cstr(&e->out, " : SV_Depth");
            } else if (is_vs_in) {
                const char *sem = ns_shader_hlsl_input_semantic(field->name, &texcoord);
                ns_shader_cstr(&e->out, " : ");
                if (sem) {
                    ns_shader_cstr(&e->out, sem);
                } else {
                    ns_shader_cstr(&e->out, "TEXCOORD");
                    ns_shader_i32(&e->out, texcoord++);
                }
            } else if (is_io) {
                if (ns_shader_is_position_field(e->vm, field)) {
                    ns_shader_cstr(&e->out, " : SV_Position");
                } else {
                    ns_shader_cstr(&e->out, " : TEXCOORD");
                    ns_shader_i32(&e->out, texcoord++);
                }
            }
        }
        ns_shader_cstr(&e->out, e->target == NS_SHADER_WGSL ? ",\n" : ";\n");
    }
    ns_shader_cstr(&e->out, "};\n\n");
    return ns_return_ok_void;
}

// ---------------------------------------------------------------------------
// fn emission
// ---------------------------------------------------------------------------
static ns_bool ns_shader_emit_compute_ids(ns_shader_emit *e, u32 mask) {
    ns_bool first = true;
    static const struct {
        u32 bit;
        const char *wgsl, *msl, *hlsl;
    } ids[] = {
        {NS_SHADER_USE_GLOBAL_ID, "@builtin(global_invocation_id) ns_global_id: vec3<u32>",
            "uint3 ns_global_id [[thread_position_in_grid]]", "uint3 ns_global_id : SV_DispatchThreadID"},
        {NS_SHADER_USE_LOCAL_ID, "@builtin(local_invocation_id) ns_local_id: vec3<u32>",
            "uint3 ns_local_id [[thread_position_in_threadgroup]]", "uint3 ns_local_id : SV_GroupThreadID"},
        {NS_SHADER_USE_WORKGROUP_ID, "@builtin(workgroup_id) ns_workgroup_id: vec3<u32>",
            "uint3 ns_workgroup_id [[threadgroup_position_in_grid]]", "uint3 ns_workgroup_id : SV_GroupID"},
    };
    for (szt i = 0; i < sizeof(ids) / sizeof(ids[0]); ++i) {
        if (!(mask & ids[i].bit)) continue;
        if (!first) ns_shader_cstr(&e->out, ", ");
        ns_shader_cstr(&e->out, e->target == NS_SHADER_WGSL ? ids[i].wgsl :
                               e->target == NS_SHADER_MSL ? ids[i].msl : ids[i].hlsl);
        first = false;
    }
    return !first;
}

static ns_return_void ns_shader_emit_fn_body(ns_shader_emit *e, i32 fn_index, ns_shader_stage stage);

static ns_return_void ns_shader_emit_fn(ns_shader_emit *e, i32 fn_index, ns_shader_stage stage) {
    ns_ast_ctx *outer_ctx = ns_shader_enter_unit(e, &e->vm->symbols[fn_index]);
    ns_return_void emitted = ns_shader_emit_fn_body(e, fn_index, stage);
    e->ctx = outer_ctx;
    return emitted;
}

static ns_return_void ns_shader_emit_fn_body(ns_shader_emit *e, i32 fn_index, ns_shader_stage stage) {
    ns_symbol *s = &e->vm->symbols[fn_index];
    e->record_vertex = false;
    e->debug_entry = ns_null;
    e->debug_compute = e->target == NS_SHADER_MSL && stage == NS_SHADER_STAGE_COMPUTE && ns_shader_debug_enabled();
    if (e->target == NS_SHADER_MSL && stage == NS_SHADER_STAGE_VERTEX &&
        ns_shader_mesh_enabled() && ns_type_is(s->fn.ret, NS_TYPE_STRUCT)) {
        ns_symbol *io = &e->vm->symbols[ns_type_index(s->fn.ret)];
        for (i32 f = 0; f < (i32)ns_array_length(io->st.fields); ++f) {
            if (ns_shader_is_position_field(e->vm, &io->st.fields[f])) e->record_vertex = true;
        }
    }
    if (e->target == NS_SHADER_MSL && ns_shader_debug_enabled() &&
        ((e->record_vertex && !e->uses_scene_uniforms) || stage == NS_SHADER_STAGE_FRAGMENT || e->debug_compute))
        e->debug_entry = s;
    ns_ast_t *fn_node = &e->ctx->nodes[s->fn.ast];
    ns_code_loc loc = ns_shader_loc(e, fn_node);

    ns_array_set_length(e->locals, 0);
    for (i32 a = 0, l = (i32)ns_array_length(s->fn.args); a < l; ++a) {
        ns_array_push(e->locals, ((ns_shader_local){.name = s->fn.args[a].name, .t = s->fn.args[a].val.t}));
    }

    u32 mask = ns_shader_fn_mask(e, fn_index);
    if (e->target == NS_SHADER_WGSL) {
        ns_array_free(e->assigned_names);
        e->assigned_names = ns_null;
        ns_shader_collect_fn_mutations(e, s->fn.body);
        if (stage == NS_SHADER_STAGE_VERTEX) ns_shader_cstr(&e->out, "@vertex ");
        if (stage == NS_SHADER_STAGE_FRAGMENT) ns_shader_cstr(&e->out, "@fragment ");
        if (stage == NS_SHADER_STAGE_COMPUTE) ns_shader_cstr(&e->out, "@compute @workgroup_size(" NS_WORKGROUP_SIZE_TEXT ") ");
        ns_shader_cstr(&e->out, "fn ");
        ns_shader_str(&e->out, s->name);
        ns_shader_cstr(&e->out, "(");
        for (i32 a = 0, l = (i32)ns_array_length(s->fn.args); a < l; ++a) {
            if (a > 0) ns_shader_cstr(&e->out, ", ");
            if (ns_shader_name_assigned(e, s->fn.args[a].name)) {
                ns_shader_cstr(&e->out, "ns_arg_");
            }
            ns_shader_str(&e->out, s->fn.args[a].name);
            ns_shader_cstr(&e->out, ": ");
            ns_shader_try(ns_shader_type_name(e, s->fn.args[a].val.t, &e->out, loc));
        }
        if (stage == NS_SHADER_STAGE_AUTO) {
            ns_bool first_resource = ns_array_length(s->fn.args) == 0;
            ns_shader_emit_resource_list(e, &e->out, ns_shader_fn_mask(e, fn_index), true, &first_resource);
        }
        if (stage == NS_SHADER_STAGE_COMPUTE) ns_shader_emit_compute_ids(e, mask);
        if (stage == NS_SHADER_STAGE_VERTEX && e->uses_vertex_id) {
            if (ns_array_length(s->fn.args) > 0) ns_shader_cstr(&e->out, ", ");
            ns_shader_cstr(&e->out, "@builtin(vertex_index) ns_vertex_id: u32");
        }
        if (stage == NS_SHADER_STAGE_VERTEX && e->uses_instance_id) {
            if (ns_array_length(s->fn.args) > 0 || e->uses_vertex_id) ns_shader_cstr(&e->out, ", ");
            ns_shader_cstr(&e->out, "@builtin(instance_index) ns_instance_id: u32");
        }
        ns_shader_cstr(&e->out, ")");
        if (!ns_type_is(s->fn.ret, NS_TYPE_VOID)) {
            ns_shader_cstr(&e->out, " -> ");
            if (stage == NS_SHADER_STAGE_FRAGMENT &&
                !(ns_type_is(s->fn.ret, NS_TYPE_STRUCT) && ns_shader_is_fragment_output(e->vm, (i32)ns_type_index(s->fn.ret)))) {
                ns_shader_cstr(&e->out, "@location(0) ");
            }
            ns_shader_try(ns_shader_type_name(e, s->fn.ret, &e->out, loc));
        }
        ns_shader_cstr(&e->out, " ");
        e->indent = 0;
        ns_ast_t *body = &e->ctx->nodes[s->fn.body];
        ns_shader_cstr(&e->out, "{\n");
        e->indent++;
        for (i32 a = 0, l = (i32)ns_array_length(s->fn.args); a < l; ++a) {
            if (!ns_shader_name_assigned(e, s->fn.args[a].name)) continue;
            ns_shader_pad(&e->out, e->indent);
            ns_shader_cstr(&e->out, "var ");
            ns_shader_str(&e->out, s->fn.args[a].name);
            ns_shader_cstr(&e->out, " = ns_arg_");
            ns_shader_str(&e->out, s->fn.args[a].name);
            ns_shader_cstr(&e->out, ";\n");
        }
        ns_return_void body_res = ns_return_ok_void;
        if (body->type == NS_AST_COMPOUND_STMT) {
            ns_ast_t *stmt = body;
            for (i32 bi = 0; bi < body->compound_stmt.count; ++bi) {
                body_res = ns_shader_emit_stmt(e, stmt->next);
                if (ns_return_is_error(body_res)) break;
                stmt = &e->ctx->nodes[stmt->next];
            }
        } else {
            body_res = ns_shader_emit_stmt(e, s->fn.body);
        }
        ns_array_free(e->assigned_names);
        e->assigned_names = ns_null;
        if (ns_return_is_error(body_res)) return body_res;
        e->indent--;
        ns_shader_pad(&e->out, e->indent);
        ns_shader_cstr(&e->out, "}");
        ns_shader_cstr(&e->out, "\n\n");
        return ns_return_ok_void;
    }
    if (e->target == NS_SHADER_MSL) {
        if (stage == NS_SHADER_STAGE_VERTEX) ns_shader_cstr(&e->out, "vertex ");
        if (stage == NS_SHADER_STAGE_FRAGMENT) ns_shader_cstr(&e->out, "fragment ");
        if (stage == NS_SHADER_STAGE_COMPUTE) ns_shader_cstr(&e->out, "kernel ");
    }
    if (e->target == NS_SHADER_HLSL && stage == NS_SHADER_STAGE_COMPUTE) {
        // Padding Y to eight repeats every X-only operation, including
        // atomic updates. Preserve the 2D layout for workgroup intrinsics.
        u32 grid = mask & (NS_SHADER_USE_GLOBAL_ID | NS_SHADER_USE_GRID_YZ | NS_SHADER_USE_WORKGROUP);
        ns_shader_cstr(&e->out, grid == NS_SHADER_USE_GLOBAL_ID ? "[numthreads(64, 1, 1)]\n"
                                                               : "[numthreads(" NS_WORKGROUP_SIZE_TEXT ")]\n");
    }
    ns_shader_try(ns_shader_type_name(e, s->fn.ret, &e->out, loc));
    ns_shader_cstr(&e->out, " ");
    if (stage == NS_SHADER_STAGE_AUTO) ns_shader_emit_ident(e, &e->out, s->name);
    else ns_shader_str(&e->out, s->name);
    ns_shader_cstr(&e->out, "(");
    for (i32 a = 0, l = (i32)ns_array_length(s->fn.args); a < l; ++a) {
        if (a > 0) ns_shader_cstr(&e->out, ", ");
        ns_shader_try(ns_shader_type_name(e, s->fn.args[a].val.t, &e->out, loc));
        ns_shader_cstr(&e->out, " ");
        ns_shader_emit_ident(e, &e->out, s->fn.args[a].name);
        if (e->target == NS_SHADER_MSL && stage != NS_SHADER_STAGE_AUTO) ns_shader_cstr(&e->out, " [[stage_in]]");
    }
    ns_bool has_hidden_arg = false;
    if (stage == NS_SHADER_STAGE_COMPUTE) {
        u32 ids = mask;
        if (e->debug_compute) ids |= NS_SHADER_USE_GLOBAL_ID | NS_SHADER_USE_LOCAL_ID | NS_SHADER_USE_WORKGROUP_ID;
        has_hidden_arg = ns_shader_emit_compute_ids(e, ids);
    }
    if (e->target == NS_SHADER_MSL && stage == NS_SHADER_STAGE_VERTEX && (e->uses_vertex_id || e->record_vertex)) {
        if (ns_array_length(s->fn.args) > 0 || has_hidden_arg) ns_shader_cstr(&e->out, ", ");
        ns_shader_cstr(&e->out, "uint ns_vertex_id [[vertex_id]]");
        has_hidden_arg = true;
    }
    if (e->target == NS_SHADER_MSL && stage == NS_SHADER_STAGE_VERTEX && (e->uses_instance_id || e->record_vertex)) {
        if (ns_array_length(s->fn.args) > 0 || has_hidden_arg) ns_shader_cstr(&e->out, ", ");
        ns_shader_cstr(&e->out, "uint ns_instance_id [[instance_id]]");
        has_hidden_arg = true;
    }
    if (e->record_vertex) ns_shader_cstr(&e->out, ", device atomic_uint* ns_frame_mesh [[buffer(2)]]");
    if (e->debug_entry) {
        if (ns_array_length(s->fn.args) > 0 || has_hidden_arg) ns_shader_cstr(&e->out, ", ");
        if (e->debug_compute)
            ns_shader_cstr(&e->out, "uint ns_frame_lane [[thread_index_in_threadgroup]], device atomic_uint* ns_frame_debug [[buffer(2)]]");
        else if (e->record_vertex) ns_shader_cstr(&e->out, "device atomic_uint* ns_frame_debug [[buffer(1)]]");
        else {
            if (!ns_shader_debug_position(e)) ns_shader_cstr(&e->out, "float4 ns_frame_coord [[position]], ");
            ns_shader_cstr(&e->out, "device atomic_uint* ns_frame_debug [[buffer(2)]]");
        }
        has_hidden_arg = true;
    }
    if (e->target == NS_SHADER_MSL && stage == NS_SHADER_STAGE_COMPUTE && e->uses_write_texture) {
        if (ns_array_length(s->fn.args) > 0 || has_hidden_arg) ns_shader_cstr(&e->out, ", ");
        ns_shader_cstr(&e->out, "texture2d<float, access::write> ns_write_texture [[texture(1)]]");
        has_hidden_arg = true;
    }
    if (e->target == NS_SHADER_MSL && stage == NS_SHADER_STAGE_COMPUTE && e->uses_write_texture_secondary) {
        if (ns_array_length(s->fn.args) > 0 || has_hidden_arg) ns_shader_cstr(&e->out, ", ");
        ns_shader_cstr(&e->out, "texture2d<float, access::write> ns_secondary_write_texture [[texture(15)]]");
        has_hidden_arg = true;
    }
    if (e->target == NS_SHADER_MSL && stage == NS_SHADER_STAGE_COMPUTE && e->uses_read_texture) {
        if (ns_array_length(s->fn.args) > 0 || has_hidden_arg) ns_shader_cstr(&e->out, ", ");
        ns_shader_cstr(&e->out, "texture2d<float, access::read> ns_read_texture [[texture(0)]]");
        has_hidden_arg = true;
    }
    if (e->target == NS_SHADER_MSL && stage == NS_SHADER_STAGE_COMPUTE && e->uses_texture_map) {
        if (ns_array_length(s->fn.args) > 0 || has_hidden_arg) ns_shader_cstr(&e->out, ", ");
        ns_shader_cstr(&e->out, "texture2d<float> ns_texture_map [[texture(2)]]");
        has_hidden_arg = true;
    }
    if (e->target == NS_SHADER_MSL && stage != NS_SHADER_STAGE_AUTO && e->uses_root) {
        if (ns_array_length(s->fn.args) > 0 || has_hidden_arg) ns_shader_cstr(&e->out, ", ");
        ns_shader_cstr(&e->out, "constant float4* ns_root [[buffer(0)]]");
        has_hidden_arg = true;
    }
    if (e->target == NS_SHADER_MSL && stage != NS_SHADER_STAGE_AUTO) {
        for (i32 i = 0, l = (i32)ns_array_length(e->storage_buffers); i < l; ++i) {
            i32 index = e->storage_buffers[i];
            if (ns_array_length(s->fn.args) > 0 || has_hidden_arg) ns_shader_cstr(&e->out, ", ");
            ns_shader_cstr(&e->out, ns_shader_storage_is_atomic(e, index) ? "device atomic_int* ns_storage_buffer_" :
                                    ns_shader_storage_is_const(e, index) ? "device const int* ns_storage_buffer_" : "device int* ns_storage_buffer_");
            ns_shader_i32(&e->out, index);
            ns_shader_cstr(&e->out, " [[buffer(");
            ns_shader_i32(&e->out, NS_SHADER_STORAGE_BINDING_BASE + index);
            ns_shader_cstr(&e->out, ")]]");
            has_hidden_arg = true;
        }
    }
    if (e->target == NS_SHADER_MSL && stage == NS_SHADER_STAGE_FRAGMENT && e->uses_shadow_map) {
        ns_shader_cstr(&e->out, ", depth2d<float> ns_shadow_map [[texture(0)]]");
    }
    if (e->target == NS_SHADER_MSL && stage == NS_SHADER_STAGE_FRAGMENT && e->uses_shadow_map_array) {
        ns_shader_cstr(&e->out, ", depth2d_array<float> ns_shadow_map [[texture(0)]]");
    }
    if (e->target == NS_SHADER_MSL && stage == NS_SHADER_STAGE_FRAGMENT && e->uses_texture_map) {
        ns_shader_cstr(&e->out, ", texture2d<float> ns_texture_map [[texture(1)]]");
    }
    if (e->target == NS_SHADER_MSL && stage == NS_SHADER_STAGE_FRAGMENT && e->uses_texture_map_array) {
        ns_shader_cstr(&e->out, ", texture2d_array<float> ns_texture_map [[texture(1)]]");
    }
    if (e->target == NS_SHADER_MSL && stage == NS_SHADER_STAGE_FRAGMENT && e->uses_mask_map) {
        ns_shader_cstr(&e->out, ", texture2d<float> ns_mask_map [[texture(2)]]");
    }
    if (e->target == NS_SHADER_MSL && stage == NS_SHADER_STAGE_VERTEX && e->uses_scene_uniforms) {
        ns_shader_cstr(&e->out, ", constant ns_scene_uniforms& ns_uniforms [[buffer(1)]]");
    }
    if (e->target == NS_SHADER_HLSL && stage == NS_SHADER_STAGE_VERTEX && e->uses_vertex_id) {
        if (ns_array_length(s->fn.args) > 0) ns_shader_cstr(&e->out, ", ");
        ns_shader_cstr(&e->out, "uint ns_vertex_id : SV_VertexID");
    }
    if (e->target == NS_SHADER_HLSL && stage == NS_SHADER_STAGE_VERTEX && e->uses_instance_id) {
        if (ns_array_length(s->fn.args) > 0 || e->uses_vertex_id) ns_shader_cstr(&e->out, ", ");
        ns_shader_cstr(&e->out, "uint ns_instance_id : SV_InstanceID");
    }
    // A helper fn takes the resources it reaches as plain parameters, in the
    // same order its call sites pass them.
    if (stage == NS_SHADER_STAGE_AUTO) {
        ns_bool first = ns_array_length(s->fn.args) == 0;
        ns_shader_emit_resource_list(e, &e->out, ns_shader_fn_mask(e, fn_index), true, &first);
        ns_shader_emit_storage_buffer_list(e, &e->out, ns_shader_fn_storage_buffers(e, fn_index), true, &first);
    }
    ns_shader_cstr(&e->out, ")");
    if (e->target == NS_SHADER_HLSL && stage == NS_SHADER_STAGE_FRAGMENT &&
        !ns_type_is(s->fn.ret, NS_TYPE_VOID) &&
        !(ns_type_is(s->fn.ret, NS_TYPE_STRUCT) && ns_shader_is_fragment_output(e->vm, (i32)ns_type_index(s->fn.ret)))) {
        ns_shader_cstr(&e->out, " : SV_Target");
    }
    ns_shader_cstr(&e->out, " ");
    e->indent = 0;
    const char *shared = e->target == NS_SHADER_MSL && stage == NS_SHADER_STAGE_COMPUTE &&
                         (mask & NS_SHADER_USE_SHARED)
        ? "threadgroup float ns_shared_f32[" NS_WORKGROUP_TEXT(NS_WORKGROUP_SHARED_F32_COUNT) "];\n"
        : ns_null;
    ns_return_void result = ns_shader_emit_block_with_prefix(e, s->fn.body, shared);
    if (e->debug_entry) {
        if (!ns_return_is_error(result)) ns_shader_debug_finish(e);
        ns_array_free(e->debug_map.data);
        e->debug_map = ns_str_null;
        e->debug_entry = ns_null;
    }
    if (ns_return_is_error(result)) return result;
    ns_shader_cstr(&e->out, "\n\n");
    return ns_return_ok_void;
}

// GLSL entry wrapper: flatten struct IO to layout(location=N) globals and call
// the ns fn (emitted verbatim as an ordinary GLSL function) from `void main()`.
static ns_return_void ns_shader_emit_glsl_wrapper(ns_shader_emit *e, ns_shader_entry_desc *entry) {
    ns_symbol *s = &e->vm->symbols[entry->fn_index];
    ns_ast_t *fn_node = &e->ctx->nodes[s->fn.ast];
    ns_code_loc loc = ns_shader_loc(e, fn_node);
    if (entry->stage == NS_SHADER_STAGE_COMPUTE) {
        ns_shader_cstr(&e->out, "layout(local_size_x = " NS_WORKGROUP_TEXT(NS_WORKGROUP_X) ", local_size_y = " NS_WORKGROUP_TEXT(NS_WORKGROUP_Y) ", local_size_z = " NS_WORKGROUP_TEXT(NS_WORKGROUP_Z) ") in;\n\nvoid main() {\n    ");
        ns_shader_str(&e->out, s->name);
        ns_shader_cstr(&e->out, "();\n}\n");
        return ns_return_ok_void;
    }
    // A vertex entry may take no input struct: it builds its own vertices from
    // the vertex id, so the wrapper declares no attributes and calls it bare.
    ns_symbol *in_st = ns_array_length(s->fn.args) > 0
                           ? &e->vm->symbols[ns_type_index(s->fn.args[0].val.t)]
                           : ns_null;

    if (entry->stage == NS_SHADER_STAGE_VERTEX) {
        ns_symbol *io_st = &e->vm->symbols[ns_type_index(s->fn.ret)];
        for (i32 f = 0; in_st && f < (i32)ns_array_length(in_st->st.fields); ++f) {
            ns_shader_cstr(&e->out, "layout(location = ");
            ns_shader_i32(&e->out, f);
            ns_shader_cstr(&e->out, ") in ");
            ns_shader_try(ns_shader_type_name(e, in_st->st.fields[f].t, &e->out, loc));
            ns_shader_cstr(&e->out, " ns_in_");
            ns_shader_str(&e->out, in_st->st.fields[f].name);
            ns_shader_cstr(&e->out, ";\n");
        }
        i32 out_loc = 0;
        for (i32 f = 0, l = (i32)ns_array_length(io_st->st.fields); f < l; ++f) {
            if (ns_shader_is_position_field(e->vm, &io_st->st.fields[f])) continue;
            if (!e->glsl_es) {
                ns_shader_cstr(&e->out, "layout(location = ");
                ns_shader_i32(&e->out, out_loc++);
                ns_shader_cstr(&e->out, ") ");
            }
            ns_shader_cstr(&e->out, ns_shader_flat_io(e->vm, io_st->st.fields[f].t) ? "flat out " : "out ");
            ns_shader_try(ns_shader_type_name(e, io_st->st.fields[f].t, &e->out, loc));
            ns_shader_cstr(&e->out, e->glsl_es ? " ns_varying_" : " ns_out_");
            ns_shader_str(&e->out, io_st->st.fields[f].name);
            ns_shader_cstr(&e->out, ";\n");
        }
        ns_shader_cstr(&e->out, "\nvoid main() {\n");
        if (e->uses_vertex_id) ns_shader_cstr(&e->out, e->glsl_es ? "    ns_vertex_id = uint(gl_VertexID);\n" :
                                            "    ns_vertex_id = uint(gl_VertexIndex);\n");
        if (e->uses_instance_id) ns_shader_cstr(&e->out, e->glsl_es ? "    ns_instance_id = uint(gl_InstanceID);\n" :
                                            "    ns_instance_id = uint(gl_InstanceIndex);\n");
        ns_shader_cstr(&e->out, "    ");
        if (in_st) {
            ns_shader_str(&e->out, in_st->name);
            ns_shader_cstr(&e->out, " ns_in = ");
            ns_shader_str(&e->out, in_st->name);
            ns_shader_cstr(&e->out, "(");
            for (i32 f = 0, l = (i32)ns_array_length(in_st->st.fields); f < l; ++f) {
                if (f > 0) ns_shader_cstr(&e->out, ", ");
                ns_shader_cstr(&e->out, "ns_in_");
                ns_shader_str(&e->out, in_st->st.fields[f].name);
            }
            ns_shader_cstr(&e->out, ");\n    ");
        }
        ns_shader_str(&e->out, io_st->name);
        ns_shader_cstr(&e->out, " ns_ret = ");
        ns_shader_str(&e->out, s->name);
        ns_shader_cstr(&e->out, in_st ? "(ns_in);\n    gl_Position = ns_ret.position;\n"
                                      : "();\n    gl_Position = ns_ret.position;\n");
        for (i32 f = 0, l = (i32)ns_array_length(io_st->st.fields); f < l; ++f) {
            if (ns_shader_is_position_field(e->vm, &io_st->st.fields[f])) continue;
            ns_shader_cstr(&e->out, e->glsl_es ? "    ns_varying_" : "    ns_out_");
            ns_shader_str(&e->out, io_st->st.fields[f].name);
            ns_shader_cstr(&e->out, " = ns_ret.");
            ns_shader_str(&e->out, io_st->st.fields[f].name);
            ns_shader_cstr(&e->out, ";\n");
        }
        ns_shader_cstr(&e->out, "}\n");
    } else {
        // Fragment varyings in; the stage-io position field (if any) is fed
        // from gl_FragCoord. A color0..color3 output struct maps to MRT slots.
        ns_bool is_void_ret = ns_type_is(s->fn.ret, NS_TYPE_VOID);
        ns_bool mrt = !is_void_ret && ns_type_is(s->fn.ret, NS_TYPE_STRUCT) && ns_shader_is_fragment_output(e->vm, (i32)ns_type_index(s->fn.ret));
        ns_symbol *out_st = mrt ? &e->vm->symbols[ns_type_index(s->fn.ret)] : ns_null;
        i32 in_loc = 0;
        for (i32 f = 0, l = (i32)ns_array_length(in_st->st.fields); f < l; ++f) {
            if (ns_shader_is_position_field(e->vm, &in_st->st.fields[f])) continue;
            if (!e->glsl_es) {
                ns_shader_cstr(&e->out, "layout(location = ");
                ns_shader_i32(&e->out, in_loc++);
                ns_shader_cstr(&e->out, ") ");
            }
            ns_shader_cstr(&e->out, ns_shader_flat_io(e->vm, in_st->st.fields[f].t) ? "flat in " : "in ");
            ns_shader_try(ns_shader_type_name(e, in_st->st.fields[f].t, &e->out, loc));
            ns_shader_cstr(&e->out, e->glsl_es ? " ns_varying_" : " ns_in_");
            ns_shader_str(&e->out, in_st->st.fields[f].name);
            ns_shader_cstr(&e->out, ";\n");
        }
        if (mrt) {
            for (i32 f = 0, l = (i32)ns_array_length(out_st->st.fields); f < l; ++f) {
                i32 target = ns_shader_fragment_target(out_st->st.fields[f].name);
                if (target < 0) continue;
                ns_shader_cstr(&e->out, "layout(location = ");
                ns_shader_i32(&e->out, target);
                ns_shader_cstr(&e->out, ") out vec4 ns_frag_color");
                ns_shader_i32(&e->out, target);
                ns_shader_cstr(&e->out, ";\n");
            }
        } else if (!is_void_ret) {
            ns_shader_cstr(&e->out, "layout(location = 0) out vec4 ns_frag_color;\n");
        }
        ns_shader_cstr(&e->out, "\nvoid main() {\n    ");
        ns_shader_str(&e->out, in_st->name);
        ns_shader_cstr(&e->out, " ns_in = ");
        ns_shader_str(&e->out, in_st->name);
        ns_shader_cstr(&e->out, "(");
        for (i32 f = 0, l = (i32)ns_array_length(in_st->st.fields); f < l; ++f) {
            if (f > 0) ns_shader_cstr(&e->out, ", ");
            if (ns_shader_is_position_field(e->vm, &in_st->st.fields[f])) {
                ns_shader_cstr(&e->out, "gl_FragCoord");
            } else {
                ns_shader_cstr(&e->out, e->glsl_es ? "ns_varying_" : "ns_in_");
                ns_shader_str(&e->out, in_st->st.fields[f].name);
            }
        }
        ns_shader_cstr(&e->out, ");\n    ");
        if (is_void_ret) {
            ns_shader_str(&e->out, s->name);
            ns_shader_cstr(&e->out, "(ns_in);\n}\n");
        } else if (mrt) {
            ns_shader_str(&e->out, out_st->name);
            ns_shader_cstr(&e->out, " ns_ret = ");
            ns_shader_str(&e->out, s->name);
            ns_shader_cstr(&e->out, "(ns_in);\n");
            for (i32 f = 0, l = (i32)ns_array_length(out_st->st.fields); f < l; ++f) {
                i32 target = ns_shader_fragment_target(out_st->st.fields[f].name);
                if (target < 0) {
                    if (ns_shader_is_fragment_depth(&out_st->st.fields[f])) {
                        ns_shader_cstr(&e->out, "    gl_FragDepth = ns_ret.depth;\n");
                    }
                    continue;
                }
                ns_shader_cstr(&e->out, "    ns_frag_color");
                ns_shader_i32(&e->out, target);
                ns_shader_cstr(&e->out, " = ns_ret.");
                ns_shader_str(&e->out, out_st->st.fields[f].name);
                ns_shader_cstr(&e->out, ";\n");
            }
            ns_shader_cstr(&e->out, "}\n");
        } else {
            ns_shader_cstr(&e->out, "ns_frag_color = ");
            ns_shader_str(&e->out, s->name);
            ns_shader_cstr(&e->out, "(ns_in);\n}\n");
        }
    }
    return ns_return_ok_void;
}

// ---------------------------------------------------------------------------
// stage inference and entry validation
// ---------------------------------------------------------------------------
ns_shader_stage ns_shader_stage_infer(ns_vm *vm, ns_ast_ctx *ctx, i32 fn_index) {
    ns_unused(ctx);
    if (fn_index < 0 || fn_index >= (i32)ns_array_length(vm->symbols)) return NS_SHADER_STAGE_AUTO;
    ns_symbol *s = &vm->symbols[fn_index];
    if (s->type != NS_SYMBOL_FN) return NS_SHADER_STAGE_AUTO;
    if (ns_str_starts_with(s->name, ns_str_cstr("vs_")) || ns_str_equals(s->name, ns_str_cstr("vs"))) return NS_SHADER_STAGE_VERTEX;
    if (ns_str_starts_with(s->name, ns_str_cstr("fs_")) || ns_str_starts_with(s->name, ns_str_cstr("ps_")) || ns_str_equals(s->name, ns_str_cstr("fs")))
        return NS_SHADER_STAGE_FRAGMENT;
    if (ns_str_starts_with(s->name, ns_str_cstr("cs_")) || ns_str_equals(s->name, ns_str_cstr("cs"))) return NS_SHADER_STAGE_COMPUTE;

    ns_type ret = s->fn.ret;
    if (!ns_type_is(ret, NS_TYPE_STRUCT)) return NS_SHADER_STAGE_AUTO;
    ns_symbol *rs = &vm->symbols[ns_type_index(ret)];
    if (ns_shader_is_simd(rs)) {
        return ns_shader_simd_dim(rs->name) == 4 ? NS_SHADER_STAGE_FRAGMENT : NS_SHADER_STAGE_AUTO;
    }
    for (i32 f = 0, l = (i32)ns_array_length(rs->st.fields); f < l; ++f) {
        if (ns_shader_is_position_field(vm, &rs->st.fields[f])) return NS_SHADER_STAGE_VERTEX;
    }
    return NS_SHADER_STAGE_AUTO;
}

// Validate an entry signature for its stage and record struct roles.
static ns_return_void ns_shader_classify_entry(ns_shader_emit *e, ns_shader_entry_desc *entry) {
    ns_symbol *s = &e->vm->symbols[entry->fn_index];
    ns_ast_t *fn_node = &e->ctx->nodes[s->fn.ast];
    ns_code_loc loc = ns_shader_loc(e, fn_node);

    if (entry->stage == NS_SHADER_STAGE_COMPUTE) {
        if (ns_array_length(s->fn.args) != 0 || !ns_type_is(s->fn.ret, NS_TYPE_VOID)) {
            return ns_return_error(void, loc, NS_ERR_EVAL, "shader: a compute entry must take no parameters and return void.");
        }
        return ns_return_ok_void;
    }

    if (entry->stage == NS_SHADER_STAGE_VERTEX && ns_array_length(s->fn.args) == 0) {
        if (!ns_type_is(s->fn.ret, NS_TYPE_STRUCT) || ns_shader_is_simd(&e->vm->symbols[ns_type_index(s->fn.ret)])) {
            return ns_return_error(void, loc, NS_ERR_EVAL, "shader: a vertex entry must return a user struct (the stage io).");
        }
        i32 io_index = (i32)ns_type_index(s->fn.ret);
        ns_symbol *io = &e->vm->symbols[io_index];
        ns_bool has_position = false;
        for (i32 f = 0, l = (i32)ns_array_length(io->st.fields); f < l; ++f) {
            if (ns_shader_is_position_field(e->vm, &io->st.fields[f])) has_position = true;
        }
        if (!has_position) {
            return ns_return_error(void, loc, NS_ERR_EVAL, "shader: a vertex entry's return struct needs a `position: float4` field.");
        }
        if (!ns_shader_index_in(e->stage_ios, io_index)) ns_array_push(e->stage_ios, io_index);
        return ns_return_ok_void;
    }

    if ((i32)ns_array_length(s->fn.args) != 1 || !ns_type_is(s->fn.args[0].val.t, NS_TYPE_STRUCT)) {
        return ns_return_error(void, loc, NS_ERR_EVAL, "shader: an entry fn must take exactly one struct parameter.");
    }
    i32 in_index = (i32)ns_type_index(s->fn.args[0].val.t);
    if (ns_shader_is_simd(&e->vm->symbols[in_index])) {
        return ns_return_error(void, loc, NS_ERR_EVAL, "shader: an entry fn parameter must be a user struct, not a simd type.");
    }

    if (entry->stage == NS_SHADER_STAGE_VERTEX) {
        if (!ns_type_is(s->fn.ret, NS_TYPE_STRUCT) || ns_shader_is_simd(&e->vm->symbols[ns_type_index(s->fn.ret)])) {
            return ns_return_error(void, loc, NS_ERR_EVAL, "shader: a vertex entry must return a user struct (the stage io).");
        }
        i32 io_index = (i32)ns_type_index(s->fn.ret);
        ns_symbol *io = &e->vm->symbols[io_index];
        ns_bool has_position = false;
        for (i32 f = 0, l = (i32)ns_array_length(io->st.fields); f < l; ++f) {
            if (ns_shader_is_position_field(e->vm, &io->st.fields[f])) has_position = true;
        }
        if (!has_position) {
            return ns_return_error(void, loc, NS_ERR_EVAL, "shader: a vertex entry's return struct needs a `position: float4` field.");
        }
        if (!ns_shader_index_in(e->vs_inputs, in_index)) ns_array_push(e->vs_inputs, in_index);
        if (!ns_shader_index_in(e->stage_ios, io_index)) ns_array_push(e->stage_ios, io_index);
    } else {
        ns_bool ret_ok = ns_type_is(s->fn.ret, NS_TYPE_VOID) ||
                         (ns_type_is(s->fn.ret, NS_TYPE_STRUCT) && ns_shader_is_simd(&e->vm->symbols[ns_type_index(s->fn.ret)]) &&
                          ns_shader_simd_dim(e->vm->symbols[ns_type_index(s->fn.ret)].name) == 4);
        if (!ret_ok && ns_type_is(s->fn.ret, NS_TYPE_STRUCT)) {
            ret_ok = ns_shader_is_fragment_output(e->vm, (i32)ns_type_index(s->fn.ret));
        }
        if (!ret_ok) return ns_return_error(void, loc, NS_ERR_EVAL, "shader: a fragment entry must return void, float4, or a color0..color3 float4 output struct with optional trailing `depth: f32`.");
        if (!ns_shader_index_in(e->stage_ios, in_index)) ns_array_push(e->stage_ios, in_index);
    }
    return ns_return_ok_void;
}

// ---------------------------------------------------------------------------
// program transpile
// ---------------------------------------------------------------------------
// A conservative proof of workgroup-uniform control. Constants and immutable
// locals used here are independent of lanes; ordinary mutable variables,
// memory loads and arbitrary helper results need a separate dataflow proof.
static const ns_shader_local *ns_shader_control_local(ns_shader_emit *e, ns_str name) {
    for (i32 i = (i32)ns_array_length(e->locals) - 1; i >= 0; --i) {
        if (ns_str_equals(e->locals[i].name, name)) return &e->locals[i];
    }
    return ns_null;
}

static ns_bool ns_shader_name_assigned(ns_shader_emit *e, ns_str name) {
    for (szt i = 0; i < ns_array_length(e->assigned_names); ++i) {
        if (ns_str_equals(e->assigned_names[i], name)) return true;
    }
    return false;
}

static ns_bool ns_shader_is_pure_math_builtin(ns_str name) {
    static const char *names[] = {
        "abs", "min", "max", "clamp", "floor", "ceil", "sqrt",
        "sin", "cos", "tan", "atan2", "pow", "exp", "exp2", "log2",
        "mix", "lerp", "fract", "dot", "length", "distance",
        "normalize", "cross", "f32_bits", "f32_from_bits",
    };
    for (szt i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        if (ns_str_equals_STR(name, names[i])) return true;
    }
    return false;
}

static ns_bool ns_shader_uniform_expr(ns_shader_emit *e, i32 i) {
    if (!i) return false;
    ns_ast_t *n = &e->ctx->nodes[i];
    switch (n->type) {
    case NS_AST_EXPR: return ns_shader_uniform_expr(e, n->expr.body);
    case NS_AST_UNARY_EXPR: return ns_shader_uniform_expr(e, n->unary_expr.expr);
    case NS_AST_CAST_EXPR: return ns_shader_uniform_expr(e, n->cast_expr.expr);
    case NS_AST_BINARY_EXPR:
        if (n->binary_expr.op.type == NS_TOKEN_ASSIGN || n->binary_expr.op.type == NS_TOKEN_ASSIGN_OP) return false;
        return ns_shader_uniform_expr(e, n->binary_expr.left) && ns_shader_uniform_expr(e, n->binary_expr.right);
    case NS_AST_PRIMARY_EXPR: {
        ns_token_t token = n->primary_expr.token;
        if (token.type == NS_TOKEN_INT_LITERAL || token.type == NS_TOKEN_FLT_LITERAL ||
            token.type == NS_TOKEN_TRUE || token.type == NS_TOKEN_FALSE) return true;
        if (token.type != NS_TOKEN_IDENTIFIER) return false;
        const ns_shader_local *local = ns_shader_control_local(e, token.val);
        return local ? local->uniform : ns_shader_lit_symbol(e, token.val) != ns_null;
    }
    case NS_AST_MEMBER_EXPR:
        if (n->member_expr.rt.kind == NS_MEMBER_CACHE_ENUM) return true;
        return ns_shader_uniform_expr(e, n->member_expr.left);
    case NS_AST_DESIG_EXPR: {
        i32 field = n->next;
        for (i32 f = 0; f < n->desig_expr.count; ++f) {
            ns_ast_t *arg = &e->ctx->nodes[field];
            if (!ns_shader_uniform_expr(e, arg->field_def.expr)) return false;
            field = arg->next;
        }
        return true;
    }
    case NS_AST_CALL_EXPR: {
        ns_ast_t *callee = &e->ctx->nodes[n->call_expr.callee];
        if (callee->type != NS_AST_PRIMARY_EXPR) return false;
        ns_str name = callee->primary_expr.token.val;
        if (ns_shader_workgroup_use(name) == NS_SHADER_USE_WORKGROUP_ID ||
            ns_str_equals_STR(name, "shader_scene_selected") ||
            ns_str_equals_STR(name, "shader_scene_textured") ||
            ns_str_equals_STR(name, "shader_scene_receives_shadow") ||
            (ns_str_equals_STR(name, "shader_root_f32") && ns_shader_uniform_expr(e, n->next))) {
            return true;
        }
        if ((ns_str_equals_STR(name, "shader_buffer_i32") || ns_str_equals_STR(name, "shader_buffer_f32")) &&
            n->next && e->ctx->nodes[n->next].next) {
            i32 buf_idx = 0;
            ns_return_void parsed = ns_shader_storage_buffer_index(e, n->next, &buf_idx, ns_shader_loc(e, n));
            if (!ns_return_is_error(parsed) && ns_shader_storage_is_const(e, buf_idx) &&
                ns_shader_uniform_expr(e, e->ctx->nodes[n->next].next)) {
                return true;
            }
        }
        if (ns_shader_is_pure_math_builtin(name) && ns_shader_find_builtin(e, n, name)) {
            i32 arg = n->next;
            for (i32 a = 0; a < n->call_expr.arg_count; ++a) {
                if (!ns_shader_uniform_expr(e, arg)) return false;
                arg = e->ctx->nodes[arg].next;
            }
            return true;
        }
        return false;
    }
    default: return false;
    }
}

typedef struct ns_shader_control {
    i32 site;
    ns_bool divergent_return, divergent_break, divergent_continue;
    ns_bool writes_iterator;
} ns_shader_control;

static ns_return_void ns_shader_divergent_control(ns_shader_emit *e, i32 i, u32 check_bit) {
    const char *msg = check_bit == NS_SHADER_USE_DERIVATIVE
                          ? "shader: WGSL ddx/ddy must be called in uniform control flow."
                          : "shader: workgroup barrier must be reached in uniform control flow by every lane.";
    return ns_return_error(void, ns_shader_loc(e, &e->ctx->nodes[i]), NS_ERR_EVAL, msg);
}

static ns_str ns_shader_lhs_root_ident(ns_shader_emit *e, i32 node) {
    while (node > 0) {
        ns_ast_t *lhs = &e->ctx->nodes[node];
        if (lhs->type == NS_AST_EXPR) node = lhs->expr.body;
        else if (lhs->type == NS_AST_MEMBER_EXPR) node = lhs->member_expr.left;
        else if (lhs->type == NS_AST_INDEX_EXPR) node = lhs->index_expr.table;
        else if (lhs->type == NS_AST_PRIMARY_EXPR && lhs->primary_expr.token.type == NS_TOKEN_IDENTIFIER) {
            return lhs->primary_expr.token.val;
        } else {
            break;
        }
    }
    return ns_str_null;
}

static ns_return_void ns_shader_check_uniform_stmt(ns_shader_emit *e, i32 i, ns_bool varying, ns_shader_control *flow, u32 check_bit);

static ns_return_void ns_shader_check_uniform_expr(ns_shader_emit *e, i32 i, ns_bool varying, ns_shader_control *flow, u32 check_bit) {
    if (!i) return ns_return_ok_void;
    ns_ast_t *n = &e->ctx->nodes[i];
    switch (n->type) {
    case NS_AST_EXPR: return ns_shader_check_uniform_expr(e, n->expr.body, varying, flow, check_bit);
    case NS_AST_MATCH_EXPR: {
        i32 mark = (i32)ns_array_length(e->locals);
        ns_shader_try(ns_shader_check_uniform_stmt(e, n->match_expr.key, varying, flow, check_bit));
        ns_shader_try(ns_shader_check_uniform_stmt(e, (n->match_expr.tree ? n->match_expr.tree : n->match_expr.branch), varying, flow, check_bit));
        ns_array_set_length(e->locals, mark);
        return ns_return_ok_void;
    }
    case NS_AST_CAST_EXPR: return ns_shader_check_uniform_expr(e, n->cast_expr.expr, varying, flow, check_bit);
    case NS_AST_UNARY_EXPR: return ns_shader_check_uniform_expr(e, n->unary_expr.expr, varying, flow, check_bit);
    case NS_AST_MEMBER_EXPR: return ns_shader_check_uniform_expr(e, n->member_expr.left, varying, flow, check_bit);
    case NS_AST_INDEX_EXPR:
        ns_shader_try(ns_shader_check_uniform_expr(e, n->index_expr.table, varying, flow, check_bit));
        return ns_shader_check_uniform_expr(e, n->index_expr.expr, varying, flow, check_bit);
    case NS_AST_BINARY_EXPR: {
        if (n->binary_expr.op.type == NS_TOKEN_ASSIGN || n->binary_expr.op.type == NS_TOKEN_ASSIGN_OP) {
            ns_str name = ns_shader_lhs_root_ident(e, n->binary_expr.left);
            if (name.len > 0) {
                if (e->collecting_assignments) {
                    if (!ns_shader_name_assigned(e, name)) ns_array_push(e->assigned_names, name);
                } else {
                    const ns_shader_local *local = ns_shader_control_local(e, name);
                    if (local && local->iterator) flow->writes_iterator = true;
                }
            }
        }
        ns_shader_try(ns_shader_check_uniform_expr(e, n->binary_expr.left, varying, flow, check_bit));
        ns_bool short_circuit = n->binary_expr.op.type == NS_TOKEN_LOGIC_OP &&
                                !ns_shader_uniform_expr(e, n->binary_expr.left);
        return ns_shader_check_uniform_expr(e, n->binary_expr.right, varying || short_circuit, flow, check_bit);
    }
    case NS_AST_CALL_EXPR: {
        ns_ast_t *callee = &e->ctx->nodes[n->call_expr.callee];
        if (callee->type == NS_AST_PRIMARY_EXPR) {
            ns_str name = callee->primary_expr.token.val;
            u32 use = ns_shader_workgroup_use(name);
            if (ns_str_equals_STR(name, "ddx") || ns_str_equals_STR(name, "ddy")) {
                use |= NS_SHADER_USE_DERIVATIVE;
            }
            if (!ns_shader_find_builtin(e, n, name)) {
                ns_symbol *symbol = ns_shader_callee(e, n, name);
                if (symbol) use |= ns_shader_fn_mask(e, (i32)(symbol - e->vm->symbols));
            }
            if (!e->collecting_assignments && (use & check_bit)) {
                if (varying) return ns_shader_divergent_control(e, i, check_bit);
                if (!flow->site) flow->site = i;
            }
        }
        i32 arg = n->next;
        for (i32 a = 0; a < n->call_expr.arg_count; ++a) {
            ns_shader_try(ns_shader_check_uniform_expr(e, arg, varying, flow, check_bit));
            arg = e->ctx->nodes[arg].next;
        }
        return ns_return_ok_void;
    }
    case NS_AST_DESIG_EXPR: {
        i32 field = n->next;
        for (i32 f = 0; f < n->desig_expr.count; ++f) {
            ns_ast_t *arg = &e->ctx->nodes[field];
            ns_shader_try(ns_shader_check_uniform_expr(e, arg->field_def.expr, varying, flow, check_bit));
            field = arg->next;
        }
        return ns_return_ok_void;
    }
    default: return ns_return_ok_void;
    }
}

static void ns_shader_merge_control(ns_shader_control *flow, ns_shader_control child) {
    if (!flow->site) flow->site = child.site;
    flow->divergent_return |= child.divergent_return;
    flow->divergent_break |= child.divergent_break;
    flow->divergent_continue |= child.divergent_continue;
    flow->writes_iterator |= child.writes_iterator;
}

static ns_return_void ns_shader_check_uniform_stmt(ns_shader_emit *e, i32 i, ns_bool varying, ns_shader_control *flow, u32 check_bit) {
    if (!i) return ns_return_ok_void;
    varying |= flow->divergent_return || flow->divergent_break || flow->divergent_continue;
    ns_ast_t *n = &e->ctx->nodes[i];
    i32 mark = (i32)ns_array_length(e->locals);
    switch (n->type) {
    case NS_AST_COMPOUND_STMT: {
        i32 stmt = n->next;
        for (i32 j = 0; j < n->compound_stmt.count; ++j) {
            ns_shader_try(ns_shader_check_uniform_stmt(e, stmt, varying, flow, check_bit));
            stmt = e->ctx->nodes[stmt].next;
        }
        ns_array_set_length(e->locals, mark);
        return ns_return_ok_void;
    }
    case NS_AST_VAR_DEF: {
        ns_shader_try(ns_shader_check_uniform_expr(e, n->var_def.expr, varying, flow, check_bit));
        ns_str name = n->var_def.name.val;
        ns_bool uniform = !ns_shader_name_assigned(e, name) && ns_shader_uniform_expr(e, n->var_def.expr);
        ns_array_push(e->locals, ((ns_shader_local){.name = name, .uniform = n->var_def.is_lit || uniform}));
        return ns_return_ok_void;
    }
    case NS_AST_ASSERT_STMT:
        return ns_shader_check_uniform_expr(e, n->assert_stmt.expr, varying, flow, check_bit);
    case NS_AST_JUMP_STMT:
        ns_shader_try(ns_shader_check_uniform_expr(e, n->jump_stmt.expr, varying, flow, check_bit));
        flow->divergent_return |= varying && n->jump_stmt.label.type == NS_TOKEN_RETURN;
        flow->divergent_break |= varying && n->jump_stmt.label.type == NS_TOKEN_BREAK;
        flow->divergent_continue |= varying && n->jump_stmt.label.type == NS_TOKEN_CONTINUE;
        return ns_return_ok_void;
    case NS_AST_IF_STMT: {
        i32 cond = n->if_stmt.condition;
        ns_shader_try(ns_shader_check_uniform_expr(e, cond, varying, flow, check_bit));
        ns_bool branch_varying = varying || !ns_shader_uniform_expr(e, cond);
        ns_shader_control then_flow = {0}, else_flow = {0};
        ns_shader_try(ns_shader_check_uniform_stmt(e, n->if_stmt.body, branch_varying, &then_flow, check_bit));
        ns_array_set_length(e->locals, mark);
        ns_shader_try(ns_shader_check_uniform_stmt(e, n->if_stmt.else_body, branch_varying, &else_flow, check_bit));
        ns_array_set_length(e->locals, mark);
        ns_shader_merge_control(flow, then_flow);
        ns_shader_merge_control(flow, else_flow);
        return ns_return_ok_void;
    }
    case NS_AST_FOR_STMT:
    case NS_AST_LOOP_STMT: {
        ns_shader_control loop = {0};
        ns_bool uniform;
        i32 body;
        if (n->type == NS_AST_FOR_STMT) {
            ns_ast_t *gen = &e->ctx->nodes[n->for_stmt.generator];
            ns_shader_try(ns_shader_check_uniform_expr(e, gen->gen_expr.from, varying, flow, check_bit));
            uniform = ns_shader_uniform_expr(e, gen->gen_expr.from) && ns_shader_uniform_expr(e, gen->gen_expr.to);
            ns_shader_try(ns_shader_check_uniform_expr(e, gen->gen_expr.to, varying || !uniform, &loop, check_bit));
            ns_str name = gen->gen_expr.name.val;
            ns_array_push(e->locals, ((ns_shader_local){.name = name, .iterator = true,
                .uniform = uniform && !ns_shader_name_assigned(e, name)}));
            body = n->for_stmt.body;
        } else {
            uniform = ns_shader_uniform_expr(e, n->loop_stmt.condition);
            ns_shader_try(ns_shader_check_uniform_expr(e, n->loop_stmt.condition, varying || !uniform, &loop, check_bit));
            body = n->loop_stmt.body;
        }
        ns_shader_try(ns_shader_check_uniform_stmt(e, body, varying || !uniform, &loop, check_bit));
        ns_array_set_length(e->locals, mark);
        if (loop.site && (loop.divergent_return || loop.divergent_break || loop.writes_iterator)) {
            return ns_shader_divergent_control(e, loop.site, check_bit);
        }
        // A break or continue stays inside this loop. A return can prevent
        // a lane from reaching a later uniform site in the containing function.
        loop.divergent_break = false;
        loop.divergent_continue = false;
        ns_shader_merge_control(flow, loop);
        return ns_return_ok_void;
    }
    default: return ns_shader_check_uniform_expr(e, i, varying, flow, check_bit);
    }
}

static void ns_shader_collect_fn_mutations(ns_shader_emit *e, i32 body) {
    ns_shader_control flow = {0};
    e->collecting_assignments = true;
    (void)ns_shader_check_uniform_stmt(e, body, false, &flow, 0);
    e->collecting_assignments = false;
}

static ns_return_void ns_shader_check_uniform_fn(ns_shader_emit *e, i32 fn_index, u32 check_bit) {
    ns_symbol *fn = &e->vm->symbols[fn_index];
    ns_ast_ctx *outer = ns_shader_enter_unit(e, fn);
    ns_array_set_length(e->locals, 0);
    for (szt i = 0; i < ns_array_length(fn->fn.args); ++i) {
        ns_array_push(e->locals, ((ns_shader_local){.name = fn->fn.args[i].name}));
    }
    ns_shader_control flow = {0};
    e->collecting_assignments = true;
    ns_return_void checked = ns_shader_check_uniform_stmt(e, fn->fn.body, false, &flow, check_bit);
    e->collecting_assignments = false;
    if (!ns_return_is_error(checked)) {
        flow = (ns_shader_control){0};
        checked = ns_shader_check_uniform_stmt(e, fn->fn.body, false, &flow, check_bit);
    }
    ns_array_free(e->assigned_names);
    e->assigned_names = ns_null;
    e->ctx = outer;
    ns_array_set_length(e->locals, 0);
    return checked;
}

static ns_return_void ns_shader_check_barriers(ns_shader_emit *e) {
    for (szt i = 0; i < ns_array_length(e->fn_uses); ++i) {
        if (e->fn_uses[i].mask & NS_SHADER_USE_BARRIER) {
            ns_shader_try(ns_shader_check_uniform_fn(e, e->fn_uses[i].fn_index, NS_SHADER_USE_BARRIER));
        }
    }
    return ns_return_ok_void;
}

static ns_return_void ns_shader_check_derivatives(ns_shader_emit *e) {
    for (szt i = 0; i < ns_array_length(e->fn_uses); ++i) {
        if (e->fn_uses[i].mask & NS_SHADER_USE_DERIVATIVE) {
            ns_shader_try(ns_shader_check_uniform_fn(e, e->fn_uses[i].fn_index, NS_SHADER_USE_DERIVATIVE));
        }
    }
    return ns_return_ok_void;
}

static void ns_shader_emit_fp4_helpers(ns_shader_emit *e) {
    ns_shader_target target = e->target;
    const char *bitcast = target == NS_SHADER_MSL ? "as_type<float>" :
                          target == NS_SHADER_GLSL_VULKAN ? "uintBitsToFloat" :
                          target == NS_SHADER_WGSL ? "bitcast<f32>" : "asfloat";
    const char *to_bits = target == NS_SHADER_MSL ? "as_type<uint>" :
                          target == NS_SHADER_GLSL_VULKAN ? "floatBitsToUint" :
                          target == NS_SHADER_WGSL ? "bitcast<u32>" : "asuint";
    char buf[512];
    if (e->compute_use & NS_SHADER_USE_FP4_ENCODE) {
        if (target == NS_SHADER_WGSL) {
            ns_shader_cstr(&e->out, "fn ns_fp4_encode(value: f32) -> u32 {\n"
                                    "    let bits = bitcast<u32>(value);\n");
        } else {
            ns_shader_cstr(&e->out, "uint ns_fp4_encode(float value) {\n"
                                    "    uint bits = ");
            ns_shader_cstr(&e->out, to_bits);
            ns_shader_cstr(&e->out, "(value);\n");
        }
        snprintf(buf, sizeof(buf),
                 "    %s magnitude = bits & 0x%08xu;\n"
                 "    if (magnitude > 0x%08xu) { return 7u; }\n"
                 "    %s code = (bits >> 28u) & 8u;\n",
                 target == NS_SHADER_WGSL ? "let" : "uint", NS_FP4_F32_ABS_MASK,
                 NS_FP4_F32_INFINITY, target == NS_SHADER_WGSL ? "var" : "uint");
        ns_shader_cstr(&e->out, buf);
        for (u32 i = 0; i < NS_FP4_MIDPOINT_COUNT; ++i) {
            snprintf(buf, sizeof(buf),
                     "    if (magnitude %s 0x%08xu) { code = code + 1u; }\n",
                     (i & 1u) ? ">=" : ">", ns_fp4_midpoint(i));
            ns_shader_cstr(&e->out, buf);
        }
        ns_shader_cstr(&e->out, "    return code;\n}\n");
    }
    if (e->compute_use & (NS_SHADER_USE_FP4 | NS_SHADER_USE_FP4_DECODE)) {
        if (target == NS_SHADER_WGSL) {
            snprintf(buf, sizeof(buf),
                     "fn ns_fp4_decode(code: u32) -> f32 {\n"
                     "    let units = (0x%08xu >> ((code & 7u) * 4u)) & 15u;\n"
                     "    let magnitude = f32(units) * 0.5;\n"
                     "    return bitcast<f32>(bitcast<u32>(magnitude) | ((code & 8u) << 28u));\n"
                     "}\n",
                     NS_FP4_HALF_UNITS);
            ns_shader_cstr(&e->out, buf);
        } else {
            snprintf(buf, sizeof(buf),
                     "float ns_fp4_decode(uint code) {\n"
                     "    uint units = (0x%08xu >> ((code & 7u) * 4u)) & 15u;\n"
                     "    float magnitude = float(units) * 0.5;\n"
                     "    return %s(%s(magnitude) | ((code & 8u) << 28u));\n"
                     "}\n",
                     NS_FP4_HALF_UNITS, bitcast, to_bits);
            ns_shader_cstr(&e->out, buf);
        }
    }
    if (e->compute_use & NS_SHADER_USE_FP4) {
        if (target == NS_SHADER_MSL) {
            ns_shader_cstr(&e->out,
                "float ns_read_fp4(device const int* data, int i) {\n"
                "    return ns_fp4_decode((uint(data[i / 8]) >> uint((i & 7) * 4)) & 15u);\n"
                "}\n");
        } else {
            for (i32 slot = 0, count = (i32)ns_array_length(e->storage_buffers); slot < count; ++slot) {
                i32 index = e->storage_buffers[slot];
                ns_shader_cstr(&e->out, target == NS_SHADER_WGSL ? "fn ns_read_fp4_" : "float ns_read_fp4_");
                ns_shader_i32(&e->out, index);
                ns_shader_cstr(&e->out, target == NS_SHADER_WGSL ? "(i: i32) -> f32 { return ns_fp4_decode((u32(ns_storage_buffer_" :
                                                                   "(int i) { return ns_fp4_decode((uint(ns_storage_buffer_");
                ns_shader_i32(&e->out, index);
                ns_shader_cstr(&e->out, target == NS_SHADER_HLSL ? ".Load((i / 8) * 4)) >> uint((i & 7) * 4)) & 15u); }\n" :
                               target == NS_SHADER_WGSL ? "[i / 8]) >> u32((i & 7) * 4)) & 15u); }\n" :
                               "[i / 8]) >> uint((i & 7) * 4)) & 15u); }\n");
            }
        }
    }
}

#include "ns_shader_dx.h"
#include "ns_shader_spirv.h"

ns_return_str ns_shader_transpile_program(ns_vm *vm, ns_ast_ctx *ctx, ns_shader_entry_desc *entries, i32 count, ns_shader_target target) {
    return ns_shader_transpile_program_deps(vm, ctx, entries, count, target, NULL);
}

ns_return_str ns_shader_transpile_program_deps(ns_vm *vm, ns_ast_ctx *ctx, ns_shader_entry_desc *entries, i32 count, ns_shader_target target, i32 **deps) {
    if (target == NS_SHADER_TARGET_UNKNOWN) {
        return ns_return_error(str, ns_code_loc_nil, NS_ERR_EVAL, "shader: unknown target, expected msl | glsl | gles | hlsl | wgsl | spirv.");
    }
    if (count <= 0) return ns_return_error(str, ns_code_loc_nil, NS_ERR_EVAL, "shader: no entry fns to transpile.");
    ns_bool glsl_es = target == NS_SHADER_GLSL_ES;
    if (glsl_es) target = NS_SHADER_GLSL_VULKAN;
    if ((target == NS_SHADER_GLSL_VULKAN || target == NS_SHADER_SPIRV) && count > 1) {
        return ns_return_error(str, ns_code_loc_nil, NS_ERR_EVAL, "shader: glsl/spirv emits one source per stage; transpile entries one at a time.");
    }

    // `lit` bindings fold into the emitted source, so their values must exist
    // before any expression is emitted. Callers that only type-check the main
    // translation unit (the shader CLI, transpiler tests) never evaluate them.
    // Their semantic checker excludes calls and mutable data, so evaluating a
    // literal constant expression here has no runtime side effects.
    for (i32 i = ctx->section_begin; i < ctx->section_end; ++i) {
        i32 node = ctx->sections[i];
        if (ctx->nodes[node].type != NS_AST_VAR_DEF || !ctx->nodes[node].var_def.is_lit) continue;
        ns_return_value evaluated = ns_eval_var_def(vm, ctx, node);
        if (ns_return_is_error(evaluated)) return ns_return_change_type(str, evaluated);
    }

    ns_shader_emit e = {0};
    e.vm = vm;
    e.ctx = ctx;
    e.target = target;
    e.glsl_es = glsl_es;
    e.out = (ns_str){.data = ns_null, .len = 0, .dynamic = true};
    e.pre = (ns_str){.data = ns_null, .len = 0, .dynamic = true};

#define ns_shader_fail(r)                                                                                                                            \
    do {                                                                                                                                             \
        ns_array_free(e.out.data);                                                                                                                   \
        ns_array_free(e.pre.data);                                                                                                                   \
        ns_array_free(e.structs);                                                                                                                    \
        ns_array_free(e.fns);                                                                                                                        \
        ns_array_free(e.fn_visit);                                                                                                                   \
        ns_shader_free_fn_uses(e.fn_uses);                                                                                                         \
        ns_array_free(e.entries);                                                                                                                    \
        ns_array_free(e.vs_inputs);                                                                                                                  \
        ns_array_free(e.stage_ios);                                                                                                                  \
        ns_array_free(e.locals);                                                                                                                     \
        ns_array_free(e.assigned_names);                                                                                                             \
        ns_array_free(e.storage_buffers);                                                                                                            \
        ns_array_free(e.storage_writes);                                                                                                             \
        ns_array_free(e.storage_atomics);                                                                                                            \
        return ns_return_change_type(str, r);                                                                                                        \
    } while (0)

    // resolve stages, validate entries, classify struct roles
    for (i32 i = 0; i < count; ++i) {
        ns_shader_entry_desc entry = entries[i];
        if (entry.fn_index < 0 || entry.fn_index >= (i32)ns_array_length(vm->symbols)) {
            ns_return_void r = ns_return_error(void, ns_code_loc_nil, NS_ERR_EVAL, "shader: invalid fn.");
            ns_shader_fail(r);
        }
        ns_symbol *s = &vm->symbols[entry.fn_index];
        if (s->type != NS_SYMBOL_FN || s->fn.fn.t.ref || s->fn.body == 0 || !ns_shader_in_unit(ctx, s)) {
            snprintf(ns_shader_err, sizeof(ns_shader_err), "shader: `%.*s` is not a transpilable fn (must be a non-ref fn defined in the transpiled file).",
                     s->name.len, s->name.data);
            ns_return_void r = ns_return_error(void, ns_code_loc_nil, NS_ERR_EVAL, ns_shader_err);
            ns_shader_fail(r);
        }
        if (entry.stage == NS_SHADER_STAGE_AUTO) entry.stage = ns_shader_stage_infer(vm, ctx, entry.fn_index);
        if (entry.stage == NS_SHADER_STAGE_AUTO) {
            snprintf(ns_shader_err, sizeof(ns_shader_err), "shader: cannot infer the stage of `%.*s`; name it vs_*/fs_* or pass the stage explicitly.",
                     s->name.len, s->name.data);
            ns_return_void r = ns_return_error(void, ns_code_loc_nil, NS_ERR_EVAL, ns_shader_err);
            ns_shader_fail(r);
        }
        ns_array_push(e.entries, entry);
        ns_return_void rc = ns_shader_classify_entry(&e, ns_array_last(e.entries));
        if (ns_return_is_error(rc)) ns_shader_fail(rc);
    }

    // a struct cannot be both a vertex input and the stage io (annotations clash)
    for (i32 i = 0, l = (i32)ns_array_length(e.vs_inputs); i < l; ++i) {
        if (ns_shader_index_in(e.stage_ios, e.vs_inputs[i])) {
            ns_return_void r =
                ns_return_error(void, ns_code_loc_nil, NS_ERR_EVAL, "shader: the same struct cannot be both a vertex input and the stage io.");
            ns_shader_fail(r);
        }
    }

    // collect struct/helper-fn dependencies
    for (i32 i = 0, l = (i32)ns_array_length(e.entries); i < l; ++i) {
        ns_return_void r = ns_shader_collect_fn(&e, e.entries[i].fn_index, 0);
        if (ns_return_is_error(r)) ns_shader_fail(r);
    }

    for (i32 i = 0, l = (i32)ns_array_length(e.entries); i < l; ++i) {
        ns_shader_entry_desc entry = e.entries[i];
        u32 mask = ns_shader_fn_mask(&e, entry.fn_index);
        // WebGL2 only needs the graphics subset. Reject unsupported bindings
        // here so a Vulkan-only declaration can never reach a browser.
        u32 es_mask = NS_SHADER_USE_VERTEX_ID | NS_SHADER_USE_INSTANCE_ID | NS_SHADER_USE_TEXTURE_MAP | NS_SHADER_USE_DERIVATIVE;
        if (glsl_es && (entry.stage == NS_SHADER_STAGE_COMPUTE || (mask & ~es_mask) || e.uses_texture_fetch_mip)) {
            ns_return_void r = ns_return_error(void, ns_code_loc_nil, NS_ERR_EVAL,
                                               "shader: gles supports graphics stages with a sampled 2D texture only.");
            ns_shader_fail(r);
        }
        if ((mask & NS_SHADER_USE_WORKGROUP) && entry.stage != NS_SHADER_STAGE_COMPUTE) {
            ns_symbol *fn = &vm->symbols[entry.fn_index];
            ns_return_void r = ns_return_error(void, ns_ast_state_loc(ctx, ctx->nodes[fn->fn.ast].state),
                                               NS_ERR_EVAL, "shader: workgroup intrinsics require a compute entry.");
            ns_shader_fail(r);
        }
        if ((mask & NS_SHADER_USE_DERIVATIVE) && entry.stage != NS_SHADER_STAGE_FRAGMENT) {
            ns_symbol *fn = &vm->symbols[entry.fn_index];
            ns_return_void r = ns_return_error(void, ns_ast_state_loc(ctx, ctx->nodes[fn->fn.ast].state),
                                               NS_ERR_EVAL, "shader: ddx/ddy derivatives are only valid in fragment shaders.");
            ns_shader_fail(r);
        }
    }
    ns_return_void checked = ns_shader_check_barriers(&e);
    if (ns_return_is_error(checked)) ns_shader_fail(checked);
    if (target == NS_SHADER_WGSL) {
        checked = ns_shader_check_derivatives(&e);
        if (ns_return_is_error(checked)) ns_shader_fail(checked);
    }
    if (e.uses_shadow_map && e.uses_shadow_map_array) {
        ns_return_void r = ns_return_error(void, ns_code_loc_nil, NS_ERR_EVAL,
                                           "shader: cannot mix shader_sample_shadow and shader_sample_shadow_array in one stage.");
        ns_shader_fail(r);
    }
    if (e.uses_texture_map && e.uses_texture_map_array) {
        ns_return_void r = ns_return_error(void, ns_code_loc_nil, NS_ERR_EVAL,
                                           "shader: cannot mix shader_sample_texture and shader_sample_texture_array in one stage.");
        ns_shader_fail(r);
    }

    if (target == NS_SHADER_SPIRV) {
        ns_return_str spv = ns_shader_emit_spirv(&e);
        if (ns_return_is_error(spv)) ns_shader_fail(spv);
        ns_array_free(e.out.data);
        ns_array_free(e.pre.data);
        ns_array_free(e.structs);
        ns_array_free(e.fns);
        ns_array_free(e.fn_visit);
        ns_shader_free_fn_uses(e.fn_uses);
        ns_array_free(e.entries);
        ns_array_free(e.vs_inputs);
        ns_array_free(e.stage_ios);
        ns_array_free(e.locals);
        ns_array_free(e.assigned_names);
        ns_array_free(e.storage_buffers);
        ns_array_free(e.storage_writes);
        ns_array_free(e.storage_atomics);
        return spv;
    }

    // header
    ns_shader_cstr(&e.out, "// generated by ns_shader (");
    ns_shader_str(&e.out, ns_shader_target_name(glsl_es ? NS_SHADER_GLSL_ES : target));
    ns_shader_cstr(&e.out, ")\n");
    if (target == NS_SHADER_MSL) ns_shader_cstr(&e.out, "#include <metal_stdlib>\nusing namespace metal;\n\n");
    if (target == NS_SHADER_GLSL_VULKAN && !glsl_es) ns_shader_cstr(&e.out, "#version 450\n\n");
    if (target == NS_SHADER_MSL && (e.compute_use & NS_SHADER_USE_WORKGROUP)) ns_shader_cstr(&e.out, NS_WORKGROUP_METAL_MARKER "\n");
    if (target == NS_SHADER_WGSL) {
        ns_shader_cstr(&e.out, "\n");
        // Both decoder variants come from the compiler. The browser only
        // selects the marked lines after negotiating shader-f16.
        if (e.compute_use & NS_SHADER_USE_F16) ns_shader_cstr(&e.out, "// ns:shader-f16 enable f16;\n");
        if (e.uses_write_texture) ns_shader_cstr(&e.out, "requires texture_formats_tier1; // ns:tier1\n\n");
    }
    if (e.compute_use & NS_SHADER_USE_SHARED) {
        if (target == NS_SHADER_WGSL) {
            ns_shader_cstr(&e.out, "var<workgroup> ns_shared_f32: array<f32, "
                           NS_WORKGROUP_TEXT(NS_WORKGROUP_SHARED_F32_COUNT) ">;\n\n");
        } else if (target == NS_SHADER_GLSL_VULKAN) {
            ns_shader_cstr(&e.out, "shared float ns_shared_f32["
                           NS_WORKGROUP_TEXT(NS_WORKGROUP_SHARED_F32_COUNT) "];\n\n");
        } else if (target == NS_SHADER_HLSL) {
            ns_shader_cstr(&e.out, "groupshared float ns_shared_f32["
                           NS_WORKGROUP_TEXT(NS_WORKGROUP_SHARED_F32_COUNT) "];\n\n");
        }
    }
    // A GLSL vertex fn reads the vertex id through the same name MSL declares
    // as a hidden entry parameter; here it is a file-scope value the wrapper's
    // main fills in before the call.
    if (target == NS_SHADER_GLSL_VULKAN && e.uses_vertex_id) {
        ns_shader_cstr(&e.out, "uint ns_vertex_id;\n\n");
    }
    if (target == NS_SHADER_GLSL_VULKAN && e.uses_instance_id) {
        ns_shader_cstr(&e.out, "uint ns_instance_id;\n\n");
    }
    if (target == NS_SHADER_HLSL) ns_shader_cstr(&e.out, "\n");
    if (e.uses_read_texture && target == NS_SHADER_GLSL_VULKAN) {
        ns_shader_cstr(&e.out, "layout(set = 0, binding = 0) uniform sampler2D ns_read_texture;\n\n");
    }
    if (e.uses_read_texture && target == NS_SHADER_HLSL) {
        ns_shader_cstr(&e.out, "Texture2D<float4> ns_read_texture : register(t0);\n\n");
        if (e.uses_read_texture_dims) {
            ns_shader_cstr(&e.out,
                "int ns_read_texture_width() { uint w = 0u, h = 0u, lv = 0u; ns_read_texture.GetDimensions(0u, w, h, lv); return int(w); }\n"
                "int ns_read_texture_height() { uint w = 0u, h = 0u, lv = 0u; ns_read_texture.GetDimensions(0u, w, h, lv); return int(h); }\n\n");
        }
    }
    if (e.uses_read_texture && target == NS_SHADER_WGSL) {
        ns_shader_cstr(&e.out, "@group(0) @binding(0) var ns_read_texture: texture_2d<f32>;\n\n");
    }
    if (e.uses_write_texture && target == NS_SHADER_GLSL_VULKAN) {
        ns_shader_cstr(&e.out, "layout(set = 0, binding = 1, r11f_g11f_b10f) uniform writeonly image2D ns_write_texture;\n\n");
    }
    if (e.uses_write_texture && target == NS_SHADER_HLSL) {
        ns_shader_cstr(&e.out, "RWTexture2D<float4> ns_write_texture : register(u1);\n\n");
    }
    if (e.uses_write_texture && target == NS_SHADER_WGSL) {
        ns_shader_cstr(&e.out,
            "@group(0) @binding(1) var ns_write_texture: texture_storage_2d<rg11b10ufloat, write>; // ns:tier1\n"
            "// ns:baseline @group(0) @binding(1) var ns_write_texture: texture_storage_2d<rgba16float, write>;\n\n");
    }
    if (e.uses_write_texture_secondary && target == NS_SHADER_GLSL_VULKAN) {
        ns_shader_cstr(&e.out, "layout(set = 0, binding = 15, rgba8) uniform writeonly image2D ns_secondary_write_texture;\n\n");
    }
    if (e.uses_write_texture_secondary && target == NS_SHADER_HLSL) {
        ns_shader_cstr(&e.out, "RWTexture2D<float4> ns_secondary_write_texture : register(u15);\n\n");
    }
    if (e.uses_write_texture_secondary && target == NS_SHADER_WGSL) {
        ns_shader_cstr(&e.out, "@group(0) @binding(15) var ns_secondary_write_texture: texture_storage_2d<rgba8unorm, write>;\n\n");
    }
    for (i32 i = 0, l = (i32)ns_array_length(e.storage_buffers); i < l; ++i) {
        i32 index = e.storage_buffers[i];
        ns_bool read_only = ns_shader_storage_is_const(&e, index);
        if (target == NS_SHADER_GLSL_VULKAN) {
            ns_shader_cstr(&e.out, "layout(set = 0, binding = ");
            ns_shader_i32(&e.out, NS_SHADER_GLSL_STORAGE_BINDING_BASE + index);
            ns_shader_cstr(&e.out, ", std430) ");
            if (read_only) ns_shader_cstr(&e.out, "readonly ");
            ns_shader_cstr(&e.out, "buffer ns_storage_block_");
            ns_shader_i32(&e.out, index);
            ns_shader_cstr(&e.out, " { int values[]; } ns_storage_");
            ns_shader_i32(&e.out, index);
            ns_shader_cstr(&e.out, ";\n#define ns_storage_buffer_");
            ns_shader_i32(&e.out, index);
            ns_shader_cstr(&e.out, " ns_storage_");
            ns_shader_i32(&e.out, index);
            ns_shader_cstr(&e.out, ".values\n\n");
        }
        if (target == NS_SHADER_HLSL) {
            if (index == 0 && read_only && !ns_shader_storage_is_atomic(&e, index)) {
                ns_shader_cstr(&e.out, "ByteAddressBuffer ns_storage_buffer_0 : register(t19);\n\n");
            } else {
                ns_shader_cstr(&e.out, "RWByteAddressBuffer ns_storage_buffer_");
                ns_shader_i32(&e.out, index);
                ns_shader_cstr(&e.out, " : register(u");
                ns_shader_i32(&e.out, NS_SHADER_STORAGE_BINDING_BASE + index);
                ns_shader_cstr(&e.out, ");\n\n");
            }
        }
        if (target == NS_SHADER_WGSL) {
            ns_bool is_atomic = ns_shader_storage_is_atomic(&e, index);
            ns_shader_cstr(&e.out, "@group(0) @binding(");
            ns_shader_i32(&e.out, NS_SHADER_WGSL_STORAGE_BINDING_BASE + index);
            ns_shader_cstr(&e.out, read_only ? ") var<storage, read> ns_storage_buffer_" : ") var<storage, read_write> ns_storage_buffer_");
            ns_shader_i32(&e.out, index);
            ns_shader_cstr(&e.out, is_atomic ? ": array<atomic<i32>>;\n\n" : ": array<i32>;\n\n");
        }
    }
    if (e.uses_root && target == NS_SHADER_MSL) {
        ns_shader_cstr(&e.out, "inline float ns_root_f32(constant float4* root, int index) { return root[index / 4][index % 4]; }\n\n");
    }
    if (e.uses_root && target == NS_SHADER_GLSL_VULKAN) {
        ns_shader_cstr(&e.out, "layout(set = 0, binding = 2, std140) uniform ns_root_block { vec4 values[");
        ns_shader_i32(&e.out, NS_SHADER_ROOT_BLOCK_VEC4S);
        ns_shader_cstr(&e.out,
            "]; } ns_root;\n"
            "float ns_root_f32(int index) { return ns_root.values[index / 4][index % 4]; }\n\n");
    }
    if (e.uses_root && target == NS_SHADER_HLSL) {
        ns_shader_cstr(&e.out, "cbuffer ns_root : register(b2) { float4 ns_root_values[");
        ns_shader_i32(&e.out, NS_SHADER_ROOT_BLOCK_VEC4S);
        ns_shader_cstr(&e.out,
            "]; };\n"
            "float ns_root_f32(int index) { return ns_root_values[index / 4][index % 4]; }\n\n");
    }
    if (e.uses_root && target == NS_SHADER_WGSL) {
        ns_shader_cstr(&e.out, "struct ns_root_block { values: array<vec4<f32>, ");
        ns_shader_i32(&e.out, NS_SHADER_ROOT_BLOCK_VEC4S);
        ns_shader_cstr(&e.out,
            ">, };\n"
            "@group(0) @binding(2) var<uniform> ns_root: ns_root_block;\n");
        if (e.uses_root_dynamic) {
            ns_shader_cstr(&e.out,
                "fn ns_root_f32(index: i32) -> f32 { return ns_root.values[u32(index) >> 2u][u32(index) & 3u]; }\n");
        }
        ns_shader_cstr(&e.out, "\n");
    }
    if (e.uses_scene_uniforms && target == NS_SHADER_MSL) {
        ns_shader_cstr(&e.out,
            "struct ns_scene_uniforms {\n"
            "    float4x4 model;\n"
            "    float4x4 view_projection;\n"
            "    float4x4 light_view_projection;\n"
            "    float4 params;\n"
            "};\n\n");
    }
    if (e.uses_scene_uniforms && target == NS_SHADER_GLSL_VULKAN) {
        ns_shader_cstr(&e.out,
            "layout(set = 0, binding = 2, std140) uniform ns_scene_uniform_block {\n"
            "    mat4 model; mat4 view_projection; mat4 light_view_projection; vec4 params;\n"
            "} ns_uniforms;\n\n");
    }
    if (e.uses_scene_uniforms && target == NS_SHADER_HLSL) {
        ns_shader_cstr(&e.out,
            "cbuffer ns_uniforms : register(b0) {\n"
            "    column_major float4x4 ns_model;\n"
            "    column_major float4x4 ns_view_projection;\n"
            "    column_major float4x4 ns_light_view_projection;\n"
            "    float4 ns_scene_params;\n"
            "};\n\n");
    }
    if (e.uses_scene_uniforms && target == NS_SHADER_WGSL) {
        ns_shader_cstr(&e.out,
            "struct ns_scene_uniforms {\n"
            "    model: mat4x4<f32>,\n"
            "    view_projection: mat4x4<f32>,\n"
            "    light_view_projection: mat4x4<f32>,\n"
            "    params: vec4<f32>,\n"
            "};\n"
            "@group(0) @binding(2) var<uniform> ns_uniforms: ns_scene_uniforms;\n\n");
    }
    if (e.uses_shadow_map && target == NS_SHADER_MSL) {
        ns_shader_cstr(&e.out,
            "inline float ns_shadow_compare(depth2d<float> map, float3 coord) {\n"
            "    if (coord.x <= 0.0 || coord.x >= 1.0 || coord.y <= 0.0 || coord.y >= 1.0 || coord.z <= 0.0 || coord.z >= 1.0) return 1.0;\n"
            "    constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear, compare_func::greater_equal);\n"
            "    return map.sample_compare(s, coord.xy, coord.z);\n"
            "}\n\n");
    }
    if (e.uses_shadow_map && target == NS_SHADER_GLSL_VULKAN) {
        ns_shader_cstr(&e.out,
            "layout(set = 0, binding = 0) uniform sampler2DShadow ns_shadow_map;\n"
            "float ns_shadow_compare(vec3 coord) {\n"
            "    if (coord.x <= 0.0 || coord.x >= 1.0 || coord.y <= 0.0 || coord.y >= 1.0 || coord.z <= 0.0 || coord.z >= 1.0) return 1.0;\n"
            "    return texture(ns_shadow_map, coord);\n"
            "}\n\n");
    }
    if (e.uses_shadow_map && target == NS_SHADER_HLSL) {
        ns_shader_cstr(&e.out,
            "Texture2D<float> ns_shadow_map : register(t0);\n"
            "SamplerComparisonState ns_shadow_sampler : register(s0);\n"
            "float ns_shadow_compare(float3 coord) {\n"
            "    if (coord.x <= 0.0 || coord.x >= 1.0 || coord.y <= 0.0 || coord.y >= 1.0 || coord.z <= 0.0 || coord.z >= 1.0) return 1.0;\n"
            "    return ns_shadow_map.SampleCmpLevelZero(ns_shadow_sampler, coord.xy, coord.z);\n"
            "}\n\n");
    }
    if (e.uses_shadow_map && target == NS_SHADER_WGSL) {
        ns_shader_cstr(&e.out,
            "@group(0) @binding(0) var ns_shadow_map: texture_depth_2d;\n"
            "@group(0) @binding(1) var ns_shadow_sampler: sampler_comparison;\n"
            "fn ns_shadow_compare(coord: vec3<f32>) -> f32 {\n"
            "    let in_bounds = coord.x > 0.0 && coord.x < 1.0 && coord.y > 0.0 && coord.y < 1.0 && coord.z > 0.0 && coord.z < 1.0;\n"
            "    let clamped = clamp(coord, vec3<f32>(0.0), vec3<f32>(1.0));\n"
            "    let vis = textureSampleCompareLevel(ns_shadow_map, ns_shadow_sampler, clamped.xy, clamped.z);\n"
            "    return select(1.0, vis, in_bounds);\n"
            "}\n\n");
    }
    if (e.uses_shadow_map_array && target == NS_SHADER_MSL) {
        ns_shader_cstr(&e.out,
            "inline float ns_shadow_array_compare(depth2d_array<float> map, float3 coord, int layer) {\n"
            "    if (coord.x <= 0.0 || coord.x >= 1.0 || coord.y <= 0.0 || coord.y >= 1.0 || coord.z <= 0.0 || coord.z >= 1.0) return 1.0;\n"
            "    int max_layer = max(int(map.get_array_size()) - 1, 0);\n"
            "    int idx = clamp(layer, 0, max_layer);\n"
            "    constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear, compare_func::greater_equal);\n"
            "    return map.sample_compare(s, coord.xy, uint(idx), coord.z);\n"
            "}\n\n");
    }
    if (e.uses_shadow_map_array && target == NS_SHADER_GLSL_VULKAN) {
        ns_shader_cstr(&e.out,
            "layout(set = 0, binding = 0) uniform sampler2DArrayShadow ns_shadow_map;\n"
            "float ns_shadow_array_compare(vec3 coord, int layer) {\n"
            "    if (coord.x <= 0.0 || coord.x >= 1.0 || coord.y <= 0.0 || coord.y >= 1.0 || coord.z <= 0.0 || coord.z >= 1.0) return 1.0;\n"
            "    int max_layer = max(textureSize(ns_shadow_map, 0).z - 1, 0);\n"
            "    int idx = clamp(layer, 0, max_layer);\n"
            "    return texture(ns_shadow_map, vec4(coord.xy, float(idx), coord.z));\n"
            "}\n\n");
    }
    if (e.uses_shadow_map_array && target == NS_SHADER_HLSL) {
        ns_shader_cstr(&e.out,
            "Texture2DArray<float> ns_shadow_map : register(t0);\n"
            "SamplerComparisonState ns_shadow_sampler : register(s0);\n"
            "float ns_shadow_array_compare(float3 coord, int layer) {\n"
            "    if (coord.x <= 0.0 || coord.x >= 1.0 || coord.y <= 0.0 || coord.y >= 1.0 || coord.z <= 0.0 || coord.z >= 1.0) return 1.0;\n"
            "    uint w, h, layers; ns_shadow_map.GetDimensions(w, h, layers);\n"
            "    int idx = clamp(layer, 0, max((int)layers - 1, 0));\n"
            "    return ns_shadow_map.SampleCmpLevelZero(ns_shadow_sampler, float3(coord.xy, (float)idx), coord.z);\n"
            "}\n\n");
    }
    if (e.uses_shadow_map_array && target == NS_SHADER_WGSL) {
        ns_shader_cstr(&e.out,
            "@group(0) @binding(0) var ns_shadow_map: texture_depth_2d_array;\n"
            "@group(0) @binding(1) var ns_shadow_sampler: sampler_comparison;\n"
            "fn ns_shadow_array_compare(coord: vec3<f32>, layer: i32) -> f32 {\n"
            "    let in_bounds = coord.x > 0.0 && coord.x < 1.0 && coord.y > 0.0 && coord.y < 1.0 && coord.z > 0.0 && coord.z < 1.0;\n"
            "    let clamped = clamp(coord, vec3<f32>(0.0), vec3<f32>(1.0));\n"
            "    let max_layer = max(i32(textureNumLayers(ns_shadow_map)) - 1, 0);\n"
            "    let idx = clamp(layer, 0, max_layer);\n"
            "    let vis = textureSampleCompareLevel(ns_shadow_map, ns_shadow_sampler, clamped.xy, idx, clamped.z);\n"
            "    return select(1.0, vis, in_bounds);\n"
            "}\n\n");
    }
    if (e.uses_texture_map && target == NS_SHADER_MSL) {
        ns_shader_cstr(&e.out,
            "inline float4 ns_texture_sample(texture2d<float> map, float2 coord) {\n"
            "    constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear, mip_filter::linear);\n"
            "    return map.sample(s, coord);\n"
            "}\n"
            "inline float4 ns_texture_sample_lod(texture2d<float> map, float2 coord, float lod) {\n"
            "    constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear, mip_filter::linear);\n"
            "    return map.sample(s, coord, level(lod));\n"
            "}\n"
            "inline float4 ns_texture_fetch_mip(texture2d<float> map, int x, int y, int mip) {\n"
            "    int max_mip = max(int(map.get_num_mip_levels()) - 1, 0);\n"
            "    uint m = uint(clamp(mip, 0, max_mip));\n"
            "    int max_x = max(int(map.get_width(m)) - 1, 0);\n"
            "    int max_y = max(int(map.get_height(m)) - 1, 0);\n"
            "    return map.read(uint2(uint(clamp(x, 0, max_x)), uint(clamp(y, 0, max_y))), m);\n"
            "}\n"
            // A normalized coordinate spans the texture, so the texel it names is
            // floor(coord * size); the last texel is reached only by clamping the
            // result. Scaling by size - 1 instead spreads that one texel of slack
            // across the whole axis, and the accumulated half texel tips the floor
            // over exactly halfway along it: every fetch past the middle comes back
            // one texel early, so the two rows and the two columns either side of
            // the centre read the same texel and a one-to-one copy grows a seam
            // down the middle of the image.
            "inline float4 ns_texture_sample_nearest(texture2d<float> map, float2 coord) {\n"
            "    float2 size = float2(map.get_width(), map.get_height());\n"
            "    float2 texel = clamp(coord, float2(0.0), float2(1.0)) * size;\n"
            "    uint2 pixel = uint2(min(texel, size - 1.0));\n"
            "    return map.read(pixel);\n"
            "}\n\n");
    }
    if (e.uses_texture_map && target == NS_SHADER_GLSL_VULKAN) {
        if (!glsl_es) ns_shader_cstr(&e.out, "layout(set = 0, binding = 1) ");
        ns_shader_cstr(&e.out,
            "uniform sampler2D ns_texture_map;\n"
            "vec4 ns_texture_sample(vec2 coord) { return texture(ns_texture_map, coord); }\n"
            "vec4 ns_texture_sample_lod(vec2 coord, float lod) { return textureLod(ns_texture_map, coord, lod); }\n");
        if (!glsl_es) ns_shader_cstr(&e.out,
            "vec4 ns_texture_fetch_mip(int x, int y, int mip) {\n"
            "    int max_mip = max(textureQueryLevels(ns_texture_map) - 1, 0);\n"
            "    int m = clamp(mip, 0, max_mip);\n"
            "    ivec2 size = textureSize(ns_texture_map, m);\n"
            "    ivec2 pixel = clamp(ivec2(x, y), ivec2(0), size - ivec2(1));\n"
            "    return texelFetch(ns_texture_map, pixel, m);\n"
            "}\n");
        ns_shader_cstr(&e.out,
            "vec4 ns_texture_sample_nearest(vec2 coord) {\n"
            "    ivec2 size = textureSize(ns_texture_map, 0);\n"
            "    vec2 texel = clamp(coord, vec2(0.0), vec2(1.0)) * vec2(size);\n"
            "    ivec2 pixel = min(ivec2(texel), size - ivec2(1));\n"
            "    return texelFetch(ns_texture_map, pixel, 0);\n"
            "}\n\n");
    }
    if (e.uses_texture_map && target == NS_SHADER_HLSL) {
        ns_shader_cstr(&e.out,
            "Texture2D<float4> ns_texture_map : register(t1);\n"
            "SamplerState ns_texture_sampler : register(s1);\n"
            "float4 ns_texture_sample(float2 coord) {\n"
            "    return ns_texture_map.SampleLevel(ns_texture_sampler, coord, 0.0);\n"
            "}\n"
            "float4 ns_texture_sample_lod(float2 coord, float lod) {\n"
            "    return ns_texture_map.SampleLevel(ns_texture_sampler, coord, lod);\n"
            "}\n"
            "float4 ns_texture_fetch_mip(int x, int y, int mip) {\n"
            "    uint w0, h0, levels; ns_texture_map.GetDimensions(0, w0, h0, levels);\n"
            "    int m = clamp(mip, 0, max((int)levels - 1, 0));\n"
            "    uint w, h; ns_texture_map.GetDimensions((uint)m, w, h, levels);\n"
            "    int cx = clamp(x, 0, max((int)w - 1, 0));\n"
            "    int cy = clamp(y, 0, max((int)h - 1, 0));\n"
            "    return ns_texture_map.Load(int3(cx, cy, m));\n"
            "}\n"
            "float4 ns_texture_sample_nearest(float2 coord) {\n"
            "    uint w, h; ns_texture_map.GetDimensions(w, h);\n"
            "    float2 texel = saturate(coord) * float2(w, h);\n"
            "    return ns_texture_map.Load(int3(min(int2(texel), int2(w - 1, h - 1)), 0));\n"
            "}\n\n");
    }
    if (e.uses_texture_map && target == NS_SHADER_WGSL) {
        ns_shader_cstr(&e.out,
            "@group(0) @binding(3) var ns_texture_map: texture_2d<f32>;\n");
        if (e.uses_texture_sample || e.uses_texture_sample_lod || e.uses_texture_grad) {
            ns_shader_cstr(&e.out,
                "@group(0) @binding(4) var ns_texture_sampler: sampler;\n");
        }
        if (e.uses_texture_sample) {
            ns_shader_cstr(&e.out,
                "fn ns_texture_sample(coord: vec2<f32>) -> vec4<f32> {\n"
                "    return textureSampleLevel(ns_texture_map, ns_texture_sampler, coord, 0.0);\n"
                "}\n");
        }
        if (e.uses_texture_sample_lod) {
            ns_shader_cstr(&e.out,
                "fn ns_texture_sample_lod(coord: vec2<f32>, lod: f32) -> vec4<f32> {\n"
                "    return textureSampleLevel(ns_texture_map, ns_texture_sampler, coord, lod);\n"
                "}\n");
        }
        if (e.uses_texture_fetch_mip) {
            ns_shader_cstr(&e.out,
                "fn ns_texture_fetch_mip(x: i32, y: i32, mip: i32) -> vec4<f32> {\n"
                "    let max_mip = max(i32(textureNumLevels(ns_texture_map)) - 1, 0);\n"
                "    let m = clamp(mip, 0, max_mip);\n"
                "    let size = vec2<i32>(textureDimensions(ns_texture_map, m));\n"
                "    let pixel = clamp(vec2<i32>(x, y), vec2<i32>(0), size - vec2<i32>(1));\n"
                "    return textureLoad(ns_texture_map, pixel, m);\n"
                "}\n");
        }
        if (e.uses_texture_sample_nearest) {
            ns_shader_cstr(&e.out,
                "fn ns_texture_sample_nearest(coord: vec2<f32>) -> vec4<f32> {\n"
                "    let size = vec2<i32>(textureDimensions(ns_texture_map));\n"
                "    let bounded = clamp(coord, vec2<f32>(0.0), vec2<f32>(1.0));\n"
                "    let pixel = min(vec2<i32>(bounded * vec2<f32>(size)), size - vec2<i32>(1));\n"
                "    return textureLoad(ns_texture_map, pixel, 0);\n"
                "}\n");
        }
        ns_shader_cstr(&e.out, "\n");
    }
    if (e.uses_texture_map_array && target == NS_SHADER_MSL) {
        ns_shader_cstr(&e.out,
            "inline float4 ns_texture_array_sample(texture2d_array<float> map, float2 coord, int layer) {\n"
            "    int max_layer = max(int(map.get_array_size()) - 1, 0);\n"
            "    int idx = clamp(layer, 0, max_layer);\n"
            "    constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear);\n"
            "    return map.sample(s, coord, uint(idx));\n"
            "}\n\n");
    }
    if (e.uses_texture_map_array && target == NS_SHADER_GLSL_VULKAN) {
        ns_shader_cstr(&e.out,
            "layout(set = 0, binding = 1) uniform sampler2DArray ns_texture_map;\n"
            "vec4 ns_texture_array_sample(vec2 coord, int layer) {\n"
            "    int max_layer = max(textureSize(ns_texture_map, 0).z - 1, 0);\n"
            "    int idx = clamp(layer, 0, max_layer);\n"
            "    return texture(ns_texture_map, vec3(coord, float(idx)));\n"
            "}\n\n");
    }
    if (e.uses_texture_map_array && target == NS_SHADER_HLSL) {
        ns_shader_cstr(&e.out,
            "Texture2DArray<float4> ns_texture_map : register(t1);\n"
            "SamplerState ns_texture_sampler : register(s1);\n"
            "float4 ns_texture_array_sample(float2 coord, int layer) {\n"
            "    uint w, h, layers; ns_texture_map.GetDimensions(w, h, layers);\n"
            "    int idx = clamp(layer, 0, max((int)layers - 1, 0));\n"
            "    return ns_texture_map.SampleLevel(ns_texture_sampler, float3(coord, (float)idx), 0.0);\n"
            "}\n\n");
    }
    if (e.uses_texture_map_array && target == NS_SHADER_WGSL) {
        ns_shader_cstr(&e.out,
            "@group(0) @binding(3) var ns_texture_map: texture_2d_array<f32>;\n"
            "@group(0) @binding(4) var ns_texture_sampler: sampler;\n"
            "fn ns_texture_array_sample(coord: vec2<f32>, layer: i32) -> vec4<f32> {\n"
            "    let max_layer = max(i32(textureNumLayers(ns_texture_map)) - 1, 0);\n"
            "    let idx = clamp(layer, 0, max_layer);\n"
            "    return textureSampleLevel(ns_texture_map, ns_texture_sampler, coord, idx, 0.0);\n"
            "}\n\n");
    }
    if (e.uses_mask_map && target == NS_SHADER_MSL) {
        ns_shader_cstr(&e.out,
            "inline float4 ns_mask_sample(texture2d<float> map, float2 coord) {\n"
            "    constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::nearest);\n"
            "    return map.sample(s, coord);\n"
            "}\n");
        if (e.uses_mask_lod) {
            ns_shader_cstr(&e.out,
                "inline float4 ns_mask_sample_lod(texture2d<float> map, float2 coord, float lod) {\n"
                "    constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear, mip_filter::linear);\n"
                "    return map.sample(s, coord, level(lod));\n"
                "}\n");
        }
        ns_shader_cstr(&e.out, "\n");
    }
    if (e.uses_mask_map && target == NS_SHADER_GLSL_VULKAN) {
        ns_shader_cstr(&e.out,
            "layout(set = 0, binding = 4) uniform sampler2D ns_mask_map;\n"
            "vec4 ns_mask_sample(vec2 coord) { return texture(ns_mask_map, coord); }\n");
        if (e.uses_mask_lod) {
            ns_shader_cstr(&e.out,
                "vec4 ns_mask_sample_lod(vec2 coord, float lod) { return textureLod(ns_mask_map, coord, lod); }\n");
        }
        ns_shader_cstr(&e.out, "\n");
    }
    if (e.uses_mask_map && target == NS_SHADER_HLSL) {
        ns_shader_cstr(&e.out,
            "Texture2D<float4> ns_mask_map : register(t2);\n"
            "SamplerState ns_mask_sampler : register(s2);\n"
            "float4 ns_mask_sample(float2 coord) {\n"
            "    return ns_mask_map.SampleLevel(ns_mask_sampler, coord, 0.0);\n"
            "}\n");
        if ((e.uses_mask_lod || e.uses_mask_grad) && !e.uses_texture_map && !e.uses_texture_map_array) {
            ns_shader_cstr(&e.out, "SamplerState ns_texture_sampler : register(s1);\n");
        }
        if (e.uses_mask_lod) {
            ns_shader_cstr(&e.out,
                "float4 ns_mask_sample_lod(float2 coord, float lod) {\n"
                "    return ns_mask_map.SampleLevel(ns_texture_sampler, coord, lod);\n"
                "}\n");
        }
        ns_shader_cstr(&e.out, "\n");
    }
    if (e.uses_mask_map && target == NS_SHADER_WGSL) {
        ns_shader_cstr(&e.out,
            "@group(0) @binding(5) var ns_mask_map: texture_2d<f32>;\n"
            "@group(0) @binding(6) var ns_mask_sampler: sampler;\n");
        if (e.uses_mask_sample) {
            ns_shader_cstr(&e.out,
                "fn ns_mask_sample(coord: vec2<f32>) -> vec4<f32> {\n"
                "    return textureSampleLevel(ns_mask_map, ns_mask_sampler, coord, 0.0);\n"
                "}\n");
        }
        if (e.uses_mask_lod) {
            ns_shader_cstr(&e.out,
                "fn ns_mask_sample_lod(coord: vec2<f32>, lod: f32) -> vec4<f32> {\n"
                "    return textureSampleLevel(ns_mask_map, ns_mask_sampler, coord, lod);\n"
                "}\n");
        }
        ns_shader_cstr(&e.out, "\n");
    }

    if (e.uses_texture_size) {
        if (target == NS_SHADER_MSL) ns_shader_cstr(&e.out,
            "inline float2 ns_texture_size(texture2d<float> map) { return float2(map.get_width(), map.get_height()); }\n\n");
        if (target == NS_SHADER_GLSL_VULKAN) ns_shader_cstr(&e.out,
            "vec2 ns_texture_size() { return vec2(textureSize(ns_texture_map, 0)); }\n\n");
        if (target == NS_SHADER_HLSL) ns_shader_cstr(&e.out,
            "float2 ns_texture_size() { uint w, h; ns_texture_map.GetDimensions(w, h); return float2(w, h); }\n\n");
        if (target == NS_SHADER_WGSL) ns_shader_cstr(&e.out,
            "fn ns_texture_size() -> vec2<f32> { return vec2<f32>(textureDimensions(ns_texture_map, 0)); }\n\n");
    }
    for (i32 slot = 0; slot < 2; ++slot) {
        if (!(slot ? e.uses_mask_grad : e.uses_texture_grad)) continue;
        const char *name = slot ? "ns_mask_sample_grad" : "ns_texture_sample_grad";
        const char *map = slot ? "ns_mask_map" : "ns_texture_map";
        if (target == NS_SHADER_MSL) {
            ns_shader_cstr(&e.out, "inline float4 ");
            ns_shader_cstr(&e.out, name);
            ns_shader_cstr(&e.out,
                "(texture2d<float> map, float2 uv, float2 dx, float2 dy) {\n"
                "    constexpr sampler s(coord::normalized, address::clamp_to_edge, filter::linear, mip_filter::linear);\n"
                "    return map.sample(s, uv, gradient2d(dx, dy));\n}\n\n");
        } else if (target == NS_SHADER_WGSL) {
            ns_shader_cstr(&e.out, "fn ");
            ns_shader_cstr(&e.out, name);
            ns_shader_cstr(&e.out, "(uv: vec2<f32>, dx: vec2<f32>, dy: vec2<f32>) -> vec4<f32> { return textureSampleGrad(");
            ns_shader_cstr(&e.out, map);
            ns_shader_cstr(&e.out, slot ? ", ns_mask_sampler" : ", ns_texture_sampler");
            ns_shader_cstr(&e.out, ", uv, dx, dy); }\n\n");
        } else {
            ns_shader_cstr(&e.out, target == NS_SHADER_HLSL ? "float4 " : "vec4 ");
            ns_shader_cstr(&e.out, name);
            ns_shader_cstr(&e.out, target == NS_SHADER_HLSL ? "(float2 uv, float2 dx, float2 dy) { return "
                                                             : "(vec2 uv, vec2 dx, vec2 dy) { return textureGrad(");
            ns_shader_cstr(&e.out, map);
            if (target == NS_SHADER_HLSL) ns_shader_cstr(&e.out, ".SampleGrad(ns_texture_sampler");
            ns_shader_cstr(&e.out, ", uv, dx, dy); }\n\n");
        }
    }
    if (e.compute_use & NS_SHADER_USE_F16_PAIR) {
        if (target == NS_SHADER_MSL) {
            ns_shader_cstr(&e.out, "inline uint pack_f16x2(float2 v) { return as_type<uint>(half2(v)); }\n"
                "inline float2 unpack_f16x2(uint w) { return float2(as_type<half2>(w)); }\n");
        } else if (target == NS_SHADER_HLSL) {
            ns_shader_cstr(&e.out, "uint pack_f16x2(float2 v) { uint2 h = f32tof16(v); return h.x | (h.y << 16); }\n"
                "float2 unpack_f16x2(uint w) { return f16tof32(uint2(w & 65535u, w >> 16)); }\n");
        }
    }
    if (e.compute_use & NS_SHADER_USE_F16) {
        if (target == NS_SHADER_WGSL) {
            ns_shader_cstr(&e.out,
                "fn ns_decode_f16(word: u32, lane: i32) -> f32 {\n"
                "    let bits = word >> u32(lane * 16);\n"
                "    if ((bits & 31744u) == 0u) {\n"
                "        let magnitude = f32(bits & 1023u) * 0.000000059604644775390625;\n"
                "        return bitcast<f32>(bitcast<u32>(magnitude) | ((bits & 32768u) << 16u));\n"
                "    }\n"
                "    // ns:shader-f16 return f32(bitcast<vec2<f16>>(word)[lane]);\n"
                "    return unpack2x16float(word)[lane]; // ns:portable-f16\n"
                "}\n");
        } else {
            const char *bitcast = target == NS_SHADER_MSL ? "as_type<float>" :
                                  target == NS_SHADER_GLSL_VULKAN ? "uintBitsToFloat" : "asfloat";
            const char *to_bits = target == NS_SHADER_MSL ? "as_type<uint>" :
                                  target == NS_SHADER_GLSL_VULKAN ? "floatBitsToUint" : "asuint";
            ns_shader_cstr(&e.out, "float ns_decode_f16(uint word, int lane) {\n"
                "    uint bits = word >> (lane * 16);\n"
                "    if ((bits & 31744u) == 0u) {\n"
                "        float magnitude = float(bits & 1023u) * 0.000000059604644775390625;\n"
                "        return ");
            ns_shader_cstr(&e.out, bitcast);
            ns_shader_cstr(&e.out, "(");
            ns_shader_cstr(&e.out, to_bits);
            ns_shader_cstr(&e.out, "(magnitude) | ((bits & 32768u) << 16));\n"
                "    }\n    return ");
            if (target == NS_SHADER_MSL) ns_shader_cstr(&e.out, "float(as_type<half2>(word)[lane])");
            else if (target == NS_SHADER_GLSL_VULKAN) ns_shader_cstr(&e.out, "unpackHalf2x16(word)[lane]");
            else ns_shader_cstr(&e.out, "f16tof32(bits & 65535u)");
            ns_shader_cstr(&e.out, ";\n}\n");
        }
    }
    if (e.compute_use & NS_SHADER_USE_BF16) {
        if (target == NS_SHADER_WGSL) {
            ns_shader_cstr(&e.out, "fn ns_decode_bf16(word: u32, lane: i32) -> f32 { "
                "return bitcast<f32>((word >> u32(lane * 16)) << 16u); }\n");
        } else {
            const char *bitcast = target == NS_SHADER_MSL ? "as_type<float>" :
                                  target == NS_SHADER_GLSL_VULKAN ? "uintBitsToFloat" : "asfloat";
            ns_shader_cstr(&e.out, "float ns_decode_bf16(uint word, int lane) { return ");
            ns_shader_cstr(&e.out, bitcast);
            ns_shader_cstr(&e.out, "((word >> (lane * 16)) << 16); }\n");
        }
    }
    for (i32 format = 0; format < 2; ++format) {
        u32 mask = format == 0 ? NS_SHADER_USE_F16 : NS_SHADER_USE_BF16;
        if (!(e.compute_use & mask)) continue;
        const char *load = format == 0 ? "ns_read_f16" : "ns_read_bf16";
        const char *decode = format == 0 ? "ns_decode_f16" : "ns_decode_bf16";
        if (target == NS_SHADER_MSL) {
            ns_shader_cstr(&e.out, "float ");
            ns_shader_cstr(&e.out, load);
            ns_shader_cstr(&e.out, "(device const int* data, int i) { return ");
            ns_shader_cstr(&e.out, decode);
            ns_shader_cstr(&e.out, "(uint(data[i / 2]), i & 1); }\n");
            continue;
        }
        for (i32 slot = 0, count = (i32)ns_array_length(e.storage_buffers); slot < count; ++slot) {
            i32 index = e.storage_buffers[slot];
            ns_shader_cstr(&e.out, target == NS_SHADER_WGSL ? "fn " : "float ");
            ns_shader_cstr(&e.out, load);
            ns_shader_cstr(&e.out, "_");
            ns_shader_i32(&e.out, index);
            ns_shader_cstr(&e.out, target == NS_SHADER_WGSL ? "(i: i32) -> f32 { return " : "(int i) { return ");
            ns_shader_cstr(&e.out, decode);
            ns_shader_cstr(&e.out, target == NS_SHADER_WGSL ? "(u32(ns_storage_buffer_" : "(uint(ns_storage_buffer_");
            ns_shader_i32(&e.out, index);
            ns_shader_cstr(&e.out, target == NS_SHADER_HLSL ? ".Load((i / 2) * 4)), i & 1); }\n" :
                           "[i / 2]), i & 1); }\n");
        }
    }
    ns_shader_emit_fp4_helpers(&e);

    i32 body_start = e.out.len;
    // structs (dependency order), helper fns (callees first), entries
    for (i32 i = 0, l = (i32)ns_array_length(e.structs); i < l; ++i) {
        ns_return_void r = ns_shader_emit_struct(&e, e.structs[i]);
        if (ns_return_is_error(r)) ns_shader_fail(r);
    }
    for (i32 i = 0, l = (i32)ns_array_length(e.fns); i < l; ++i) {
        if (ns_shader_match_wgsl_builtin(&e, e.fns[i]) != NS_SHADER_TRIVIAL_NONE) continue;
        ns_return_void r = ns_shader_emit_fn(&e, e.fns[i], NS_SHADER_STAGE_AUTO);
        if (ns_return_is_error(r)) ns_shader_fail(r);
    }
    for (i32 i = 0, l = (i32)ns_array_length(e.entries); i < l; ++i) {
        // GLSL entries are plain fns called from the generated main() wrapper
        ns_shader_stage adorn = target == NS_SHADER_GLSL_VULKAN ? NS_SHADER_STAGE_AUTO : e.entries[i].stage;
        ns_return_void r = ns_shader_emit_fn(&e, e.entries[i].fn_index, adorn);
        if (ns_return_is_error(r)) ns_shader_fail(r);
        if (target == NS_SHADER_GLSL_VULKAN) {
            r = ns_shader_emit_glsl_wrapper(&e, &e.entries[i]);
            if (ns_return_is_error(r)) ns_shader_fail(r);
        }
    }
#undef ns_shader_fail
    if (target == NS_SHADER_HLSL) ns_shader_compact_hlsl(&e, body_start);

    ns_str out = target == NS_SHADER_WGSL ? ns_shader_escape_wgsl_identifiers(e.out)
               : target == NS_SHADER_GLSL_VULKAN ? ns_shader_escape_glsl_identifiers(e.out)
                                                 : e.out;
    if (glsl_es) {
        // Add the mandatory preamble after escaping user identifiers such as
        // "precision" and "highp", which are themselves GLSL keywords.
        ns_str es = {.dynamic = true};
        ns_shader_cstr(&es, "#version 300 es\nprecision highp float;\nprecision highp int;\n");
        ns_shader_str(&es, out);
        ns_array_free(out.data);
        out = es;
    }
    if (deps) { *deps = e.fns; e.fns = NULL; }
    ns_array_free(e.pre.data);
    ns_array_free(e.structs);
    ns_array_free(e.fns);
    ns_array_free(e.fn_visit);
    ns_shader_free_fn_uses(e.fn_uses);
    ns_array_free(e.entries);
    ns_array_free(e.vs_inputs);
    ns_array_free(e.stage_ios);
    ns_array_free(e.locals);
    ns_array_free(e.assigned_names);
    ns_array_free(e.storage_buffers);
    ns_array_free(e.storage_writes);
    ns_array_free(e.storage_atomics);
    return ns_return_ok(str, out);
}

ns_return_str ns_shader_transpile(ns_vm *vm, ns_ast_ctx *ctx, i32 fn_index, ns_shader_target target, ns_shader_stage stage) {
    ns_shader_entry_desc entry = {.fn_index = fn_index, .stage = stage};
    return ns_shader_transpile_program(vm, ctx, &entry, 1, target);
}

ns_return_bool ns_shader_check_workgroups(ns_vm *vm, ns_ast_ctx *ctx) {
    const ns_str barrier = ns_str_cstr("shader_workgroup_barrier");
    if (!ns_vm_find_symbol(vm, barrier, false)) return ns_return_ok(bool, true);

    ns_shader_emit e = {.vm = vm, .ctx = ctx, .control_only = true};
    ns_return_void checked = ns_return_ok_void;
    for (i32 i = 0, count = (i32)ns_array_length(vm->symbols); i < count; ++i) {
        ns_symbol *fn = &vm->symbols[i];
        if (fn->type != NS_SYMBOL_FN || fn->fn.fn.t.ref || !ns_shader_in_unit(ctx, fn) ||
            !ns_str_starts_with(fn->name, ns_str_cstr("cs_"))) continue;
        checked = ns_shader_collect_fn(&e, i, 0);
        if (ns_return_is_error(checked)) break;
    }
    if (!ns_return_is_error(checked)) checked = ns_shader_check_barriers(&e);
    ns_array_free(e.fns);
    ns_array_free(e.fn_visit);
    ns_shader_free_fn_uses(e.fn_uses);
    ns_array_free(e.locals);
    if (ns_return_is_error(checked)) return ns_return_change_type(bool, checked);
    return ns_return_ok(bool, true);
}

// ---------------------------------------------------------------------------
// `mod shader` intrinsic dispatch (mirrors ns_vm_call_std)
// ---------------------------------------------------------------------------
// Packed component count of one vertex-input field: f32 -> 1, float2/3/4 ->
// 2/3/4. Vertex buffers driven through the scalar-ID gpu helpers are tightly
// packed 32-bit float data, so any other field type is rejected.
static ns_return_bool ns_shader_vertex_field_components(ns_vm *vm, ns_struct_field *field, i32 *dim) {
    ns_type t = ns_enum_underlying_type(vm, field->t);
    if (ns_type_is(t, NS_TYPE_F32) || ns_type_is(t, NS_TYPE_F64)) {
        *dim = 1;
        return ns_return_ok(bool, true);
    }
    if (ns_type_is(t, NS_TYPE_STRUCT)) {
        ns_symbol *s = &vm->symbols[ns_type_index(t)];
        if (ns_shader_is_simd(s)) {
            i32 d = ns_shader_simd_dim(s->name);
            if (d >= 2 && d <= 4) {
                *dim = d;
                return ns_return_ok(bool, true);
            }
        }
    }
    return ns_return_error(bool, vm->loc, NS_ERR_EVAL, "shader: vertex input fields must be f32 or float2/3/4 to reflect a vertex layout.");
}

typedef struct ns_shader_group_resource {
    u64 object;
    i32 slot;
    ns_value_type value_type;
    ns_bool texture;
} ns_shader_group_resource;

static ns_struct_field *ns_shader_struct_field_named(ns_symbol *st, const char *name) {
    ns_str field_name = ns_str_cstr((i8 *)name);
    for (i32 i = 0, l = (i32)ns_array_length(st->st.fields); i < l; ++i) {
        if (ns_str_equals(st->st.fields[i].name, field_name)) return &st->st.fields[i];
    }
    return ns_null;
}

// Resource definitions are recognized structurally; no application texture
// name or slot is built into the shader runtime.
static ns_return_bool ns_shader_group_resource_at(ns_vm *vm, ns_value group, i32 index,
                                                   ns_shader_group_resource *out) {
    if (!ns_type_is(group.t, NS_TYPE_STRUCT)) {
        return ns_return_error(bool, vm->loc, NS_ERR_EVAL,
                               "shader: a bind group must be a strongly typed user struct.");
    }
    ns_symbol *group_st = &vm->symbols[ns_type_index(group.t)];
    i32 count = (i32)ns_array_length(group_st->st.fields);
    if (index < 0 || index >= count) {
        return ns_return_error(bool, vm->loc, NS_ERR_EVAL,
                               "shader: bind-group resource index out of range.");
    }

    ns_struct_field *group_field = &group_st->st.fields[index];
    if (!ns_type_is(group_field->t, NS_TYPE_STRUCT)) {
        return ns_return_error(bool, vm->loc, NS_ERR_EVAL,
                               "shader: every bind-group field must be a typed resource definition struct.");
    }
    ns_symbol *resource_st = &vm->symbols[ns_type_index(group_field->t)];
    ns_struct_field *object = ns_shader_struct_field_named(resource_st, "object");
    ns_struct_field *slot = ns_shader_struct_field_named(resource_st, "slot");
    ns_struct_field *value_type = ns_shader_struct_field_named(resource_st, "value_type");
    ns_bool texture = object && ns_type_is(object->t, NS_TYPE_U32);
    ns_bool buffer = object && ns_type_is(object->t, NS_TYPE_U64);
    if ((!texture && !buffer) || !slot || !ns_type_is(slot->t, NS_TYPE_I32) ||
        !value_type || !ns_type_is(value_type->t, NS_TYPE_TYPE)) {
        return ns_return_error(bool, vm->loc, NS_ERR_EVAL,
                               "shader: resource definition requires object: u32|u64, slot: i32, value_type: type.");
    }

    i8 *group_data = ns_type_in_stack(group.t) ? &vm->stack[group.o] : (i8 *)group.o;
    i8 *resource_data = group_data + group_field->o;
    ns_shader_group_resource resource = {0};
    resource.texture = texture;
    memcpy(&resource.slot, resource_data + slot->o, sizeof(resource.slot));
    i32 type_id = 0;
    memcpy(&type_id, resource_data + value_type->o, sizeof(type_id));
    if ((type_id < NS_TYPE_I8 || type_id > NS_TYPE_BOOL) && type_id != NS_TYPE_FP4) {
        return ns_return_error(bool, vm->loc, NS_ERR_EVAL,
                               "shader: resource value_type must be a concrete builtin scalar type.");
    }
    resource.value_type = (ns_value_type)type_id;
    if (resource.slot < 0) {
        return ns_return_error(bool, vm->loc, NS_ERR_EVAL,
                               "shader: resource slot must be non-negative.");
    }
    if (texture) {
        u32 id = 0;
        memcpy(&id, resource_data + object->o, sizeof(id));
        resource.object = id;
    } else {
        memcpy(&resource.object, resource_data + object->o, sizeof(resource.object));
    }

    // Buffer and texture slots are separate namespaces.
    for (i32 i = 0; i < index; ++i) {
        ns_shader_group_resource previous = {0};
        ns_return_bool decoded = ns_shader_group_resource_at(vm, group, i, &previous);
        if (ns_return_is_error(decoded)) return decoded;
        if (previous.texture == resource.texture && previous.slot == resource.slot) {
            return ns_return_error(bool, vm->loc, NS_ERR_EVAL,
                                   "shader: duplicate resource slot in bind group.");
        }
    }
    *out = resource;
    return ns_return_ok(bool, true);
}

// ---------------------------------------------------------------------------
// host execution of compute fns
// ---------------------------------------------------------------------------
//
// The stage intrinsics a compute fn calls are ordinary VM fns, so binding the
// resources they read lets the interpreter run the fn one invocation at a
// time. Textures are plain f32 arrays of four components per texel.
typedef struct ns_shader_host {
    f32 *read;
    f32 *write;
    f32 *write_secondary;
    f32 *buffers[32];
    u32 *packed[32];
    szt buffer_lengths[32];
    i32 width, height;
    f32 root[NS_SHADER_ROOT_WORDS];
    i32 global_id[3];
    ns_bool bound;
} ns_shader_host;

static ns_shader_host _host = {0};

static i32 ns_shader_host_texel(i32 x, i32 y) {
    if (!_host.bound || x < 0 || y < 0 || x >= _host.width || y >= _host.height) return -1;
    return (y * _host.width + x) * 4;
}

static ns_return_bool ns_shader_host_vm_call(ns_vm *vm, ns_str name, ns_call *call) {
    u32 use = ns_shader_workgroup_use(name);
    i32 local[3], group[3];
    f32 *shared = ns_task_shader_lane(vm, local, group);
    if (use) {
        if (!shared) return ns_return_error(bool, vm->loc, NS_ERR_EVAL, "shader: workgroup intrinsics need shader_host_workgroup on CPU.");
        if (use == NS_SHADER_USE_LOCAL_ID || use == NS_SHADER_USE_WORKGROUP_ID) {
            i32 axis = name.data[name.len - 1] - 'x';
            call->ret = (ns_value){.t = ns_type_i32, .i32 = use == NS_SHADER_USE_LOCAL_ID ? local[axis] : group[axis]};
        } else if (use == NS_SHADER_USE_SHARED) {
            i32 index = ns_eval_number_i32(vm, vm->symbol_stack[call->arg_offset].val);
            if (index < 0 || index >= NS_WORKGROUP_SHARED_F32_COUNT) {
                return ns_return_error(bool, vm->loc, NS_ERR_EVAL, "shader: workgroup shared index is out of bounds.");
            }
            if (ns_str_equals_STR(name, "shader_shared_f32")) {
                call->ret = (ns_value){.t = ns_type_f32, .f32 = shared[index]};
            } else {
                shared[index] = ns_eval_number_f32(vm, vm->symbol_stack[call->arg_offset + 1].val);
                call->ret = ns_nil;
            }
        } else {
            // Suspending may reallocate the call-stack array on another lane.
            // The task runtime restores this lane before we access vm again.
            if (!ns_task_shader_barrier(vm)) {
                return ns_return_error(bool, vm->loc, NS_ERR_EVAL, "shader: workgroup lanes did not reach the same barrier.");
            }
            ns_array_last(vm->call_stack)->ret = ns_nil;
        }
        return ns_return_ok(bool, true);
    }
    if (ns_str_equals(name, ns_str_cstr("shader_host_buffer"))) {
        i32 index = ns_eval_number_i32(vm, vm->symbol_stack[call->arg_offset].val);
        f32 *values = (f32 *)ns_eval_array_raw(vm, vm->symbol_stack[call->arg_offset + 1].val);
        ns_bool ok = index >= 0 && index < 32 && values;
        if (ok) { _host.buffers[index] = values; _host.packed[index] = ns_null; _host.buffer_lengths[index] = ns_array_length(values); }
        call->ret = (ns_value){.t = ns_type_bool, .b = ok};
        return ns_return_ok(bool, true);
    }
    if (ns_str_equals_STR(name, "shader_host_buffer_u32")) {
        i32 slot = ns_eval_number_i32(vm, vm->symbol_stack[call->arg_offset].val);
        u32 *words = (u32 *)ns_eval_array_raw(vm, vm->symbol_stack[call->arg_offset + 1].val);
        ns_bool ok = slot >= 0 && slot < 32 && words;
        if (ok) {
            _host.packed[slot] = words;
            _host.buffers[slot] = ns_null;
            _host.buffer_lengths[slot] = ns_array_length(words);
        }
        call->ret = (ns_value){.t = ns_type_bool, .b = ok};
        return ns_return_ok(bool, true);
    }
    u32 packed_use = ns_shader_packed_use(name);
    if (packed_use) {
        i32 slot = ns_eval_number_i32(vm, vm->symbol_stack[call->arg_offset].val);
        i32 index = ns_eval_number_i32(vm, vm->symbol_stack[call->arg_offset + 1].val);
        u32 word;
        if (packed_use == NS_SHADER_USE_FP4) {
            u32 bits = 0;
            if (slot >= 0 && slot < 32 && _host.packed[slot] && index >= 0 &&
                (szt)(index / 8) < _host.buffer_lengths[slot]) {
                bits = (_host.packed[slot][index / 8] >> ((index & 7) * 4)) & 15u;
            }
            word = ns_fp4_decode((u8)bits);
        } else {
            u32 bits = 0;
            if (slot >= 0 && slot < 32 && _host.packed[slot] && index >= 0 &&
                (szt)(index / 2) < _host.buffer_lengths[slot]) {
                bits = (_host.packed[slot][index / 2] >> ((index & 1) * 16)) & 0xffffu;
            }
            word = ns_rt_widen_storage16((u16)bits, packed_use == NS_SHADER_USE_BF16);
        }
        f32 value;
        memcpy(&value, &word, sizeof(value));
        call->ret = (ns_value){.t = ns_type_f32, .f32 = value};
        return ns_return_ok(bool, true);
    }
    ns_bool store_i32 = ns_str_equals_STR(name, "kernel_buffer_store_i32");
    ns_bool store_f32 = ns_str_equals_STR(name, "kernel_buffer_store_f32");
    ns_bool read_i32 = ns_str_equals_STR(name, "shader_buffer_i32");
    if (store_i32 || store_f32 || read_i32 || ns_str_equals_STR(name, "shader_buffer_f32")) {
        i32 slot = ns_eval_number_i32(vm, vm->symbol_stack[call->arg_offset].val);
        i32 index = ns_eval_number_i32(vm, vm->symbol_stack[call->arg_offset + 1].val);
        // Storage is addressed in 32-bit words regardless of the host view.
        // Copy bytes so integer and float accesses preserve the same bits.
        void *cell = ns_null;
        if (slot >= 0 && slot < 32 && index >= 0 && (szt)index < _host.buffer_lengths[slot]) {
            if (_host.packed[slot]) cell = &_host.packed[slot][index];
            else if (_host.buffers[slot]) cell = &_host.buffers[slot][index];
        }
        if (store_i32 || store_f32) {
            if (cell) {
                ns_value word = vm->symbol_stack[call->arg_offset + 2].val;
                if (store_i32) {
                    i32 value = ns_eval_number_i32(vm, word);
                    memcpy(cell, &value, sizeof(value));
                } else {
                    f32 value = ns_eval_number_f32(vm, word);
                    memcpy(cell, &value, sizeof(value));
                }
            }
            call->ret = ns_nil;
        } else if (read_i32) {
            i32 value = 0;
            if (cell) memcpy(&value, cell, sizeof(value));
            call->ret = (ns_value){.t = ns_type_i32, .i32 = value};
        } else {
            f32 value = 0.0f;
            if (cell) memcpy(&value, cell, sizeof(value));
            call->ret = (ns_value){.t = ns_type_f32, .f32 = value};
        }
        return ns_return_ok(bool, true);
    }
    if (ns_str_equals(name, ns_str_cstr("shader_host_bind"))) {
        f32 *read = (f32 *)ns_eval_array_raw(vm, vm->symbol_stack[call->arg_offset].val);
        f32 *write = (f32 *)ns_eval_array_raw(vm, vm->symbol_stack[call->arg_offset + 1].val);
        i32 width = ns_eval_number_i32(vm, vm->symbol_stack[call->arg_offset + 2].val);
        i32 height = ns_eval_number_i32(vm, vm->symbol_stack[call->arg_offset + 3].val);
        szt texels = (szt)(width > 0 ? width : 0) * (szt)(height > 0 ? height : 0);
        ns_bool ok = read && write && width > 0 && height > 0 &&
                     ns_array_length(read) >= texels * 4 && ns_array_length(write) >= texels * 4;
        if (ok) {
            _host.read = read;
            _host.write = write;
            _host.write_secondary = ns_null;
            _host.width = width;
            _host.height = height;
            _host.bound = true;
        }
        call->ret = (ns_value){.t = ns_type_bool, .b = ok};
        return ns_return_ok(bool, true);
    }
    if (ns_str_equals(name, ns_str_cstr("shader_host_bind_secondary"))) {
        f32 *write = (f32 *)ns_eval_array_raw(vm, vm->symbol_stack[call->arg_offset].val);
        szt texels = (szt)(_host.width > 0 ? _host.width : 0) * (szt)(_host.height > 0 ? _host.height : 0);
        ns_bool ok = _host.bound && write && ns_array_length(write) >= texels * 4;
        if (ok) _host.write_secondary = write;
        call->ret = (ns_value){.t = ns_type_bool, .b = ok};
        return ns_return_ok(bool, true);
    }
    if (ns_str_equals(name, ns_str_cstr("shader_host_root"))) {
        f32 *words = (f32 *)ns_eval_array_raw(vm, vm->symbol_stack[call->arg_offset].val);
        szt length = words ? (szt)ns_array_length(words) : 0;
        ns_bool ok = length > 0;
        if (ok) {
            // A program binds the root it actually uploads, which is shorter
            // than the block for every pass but the largest. The rest is
            // cleared rather than left holding the last binding's words, so a
            // fn that reads past what was bound reads the zero a cleared root
            // would give it instead of another test's value.
            szt taken = length < NS_SHADER_ROOT_WORDS ? length : (szt)NS_SHADER_ROOT_WORDS;
            memset(_host.root, 0, sizeof(_host.root));
            memcpy(_host.root, words, taken * sizeof(f32));
        }
        call->ret = (ns_value){.t = ns_type_bool, .b = ok};
        return ns_return_ok(bool, true);
    }
    if (ns_str_equals(name, ns_str_cstr("shader_host_invocation"))) {
        for (i32 i = 0; i < 3; ++i) {
            _host.global_id[i] = ns_eval_number_i32(vm, vm->symbol_stack[call->arg_offset + i].val);
        }
        call->ret = ns_nil;
        return ns_return_ok(bool, true);
    }
    if (ns_str_equals(name, ns_str_cstr("shader_host_swap"))) {
        f32 *read = _host.read;
        _host.read = _host.write;
        _host.write = read;
        call->ret = ns_nil;
        return ns_return_ok(bool, true);
    }
    if (ns_str_equals(name, ns_str_cstr("shader_host_release"))) {
        memset(&_host, 0, sizeof(_host));
        call->ret = ns_nil;
        return ns_return_ok(bool, true);
    }

    ns_bool global_x = ns_str_equals(name, ns_str_cstr("shader_global_id_x"));
    ns_bool global_y = ns_str_equals(name, ns_str_cstr("shader_global_id_y"));
    ns_bool global_z = ns_str_equals(name, ns_str_cstr("shader_global_id_z"));
    if (global_x || global_y || global_z) {
        i32 axis = global_x ? 0 : global_y ? 1 : 2;
        const i32 size[] = {NS_WORKGROUP_X, NS_WORKGROUP_Y, NS_WORKGROUP_Z};
        i32 id = shared ? group[axis] * size[axis] + local[axis] : _host.global_id[axis];
        call->ret = (ns_value){.t = ns_type_i32, .i32 = id};
        return ns_return_ok(bool, true);
    }
    if (ns_str_equals(name, ns_str_cstr("shader_root_f32"))) {
        i32 index = ns_eval_number_i32(vm, vm->symbol_stack[call->arg_offset].val);
        f32 word = index >= 0 && index < NS_SHADER_ROOT_WORDS ? _host.root[index] : 0.0f;
        call->ret = (ns_value){.t = ns_type_f32, .f32 = word};
        return ns_return_ok(bool, true);
    }
    if (ns_str_equals(name, ns_str_cstr("shader_buffer_atomic_add_i32"))) {
        i32 slot = ns_eval_number_i32(vm, vm->symbol_stack[call->arg_offset].val);
        i32 index = ns_eval_number_i32(vm, vm->symbol_stack[call->arg_offset + 1].val);
        i32 delta = ns_eval_number_i32(vm, vm->symbol_stack[call->arg_offset + 2].val);
        i32 old = 0;
        if (slot >= 0 && slot < 32 && _host.packed[slot] && index >= 0 && (szt)index < _host.buffer_lengths[slot]) {
            i32 *cell = (i32 *)(void *)&_host.packed[slot][index];
            old = *cell;
            *cell = old + delta;
        }
        call->ret = (ns_value){.t = ns_type_i32, .i32 = old};
        return ns_return_ok(bool, true);
    }
    if (ns_str_equals(name, ns_str_cstr("shader_read_texture_width"))) {
        call->ret = (ns_value){.t = ns_type_i32, .i32 = _host.bound ? _host.width : 0};
        return ns_return_ok(bool, true);
    }
    if (ns_str_equals(name, ns_str_cstr("shader_read_texture_height"))) {
        call->ret = (ns_value){.t = ns_type_i32, .i32 = _host.bound ? _host.height : 0};
        return ns_return_ok(bool, true);
    }
    if (ns_str_equals(name, ns_str_cstr("shader_read_texture")) || ns_str_equals(name, ns_str_cstr("shader_write_texture")) ||
        ns_str_equals(name, ns_str_cstr("shader_write_texture_secondary"))) {
        if (!_host.bound) {
            return ns_return_error(bool, vm->loc, NS_ERR_EVAL,
                                   "shader: texture intrinsics need shader_host_bind outside a transpiled shader.");
        }
        i32 x = ns_eval_number_i32(vm, vm->symbol_stack[call->arg_offset].val);
        i32 y = ns_eval_number_i32(vm, vm->symbol_stack[call->arg_offset + 1].val);
        i32 texel = ns_shader_host_texel(x, y);
        ns_type float4_t = call->callee->fn.ret;
        if (ns_str_equals(name, ns_str_cstr("shader_write_texture")) || ns_str_equals(name, ns_str_cstr("shader_write_texture_secondary"))) {
            ns_value color = vm->symbol_stack[call->arg_offset + 2].val;
            f32 *destination = ns_str_equals(name, ns_str_cstr("shader_write_texture_secondary")) ? _host.write_secondary : _host.write;
            if (!destination) return ns_return_error(bool, vm->loc, NS_ERR_EVAL, "shader: secondary write texture is not bound.");
            if (texel >= 0) {
                // A float4 is four f32 fields in declaration order.
                for (i32 i = 0; i < 4; ++i) {
                    ns_value field = (ns_value){.t = ns_type_set_stack(ns_type_f32, true), .o = color.o + (u64)i * sizeof(f32)};
                    destination[texel + i] = ns_eval_number_f32(vm, field);
                }
            }
            call->ret = ns_nil;
            return ns_return_ok(bool, true);
        }
        i32 size = 4 * (i32)sizeof(f32);
        ns_value out = (ns_value){.t = ns_type_set_stack(float4_t, true), .o = ns_eval_alloc(vm, size)};
        for (i32 i = 0; i < 4; ++i) {
            f32 value = texel >= 0 ? _host.read[texel + i] : 0.0f;
            memcpy(&vm->stack[out.o + (u64)i * sizeof(f32)], &value, sizeof(f32));
        }
        ns_array_set_length(vm->stack, out.o + (u64)size);
        call->ret = out;
        return ns_return_ok(bool, true);
    }
    return ns_return_error(bool, vm->loc, NS_ERR_EVAL, "unknown shader fn.");
}

ns_return_bool ns_shader_vertex_layout(ns_vm *vm, i32 fn_index, i32 *stride, i32 *count,
                                       i32 *offsets, i32 *sizes, i32 max) {
    ns_symbol *s = &vm->symbols[fn_index];
    if (s->type != NS_SYMBOL_FN || (i32)ns_array_length(s->fn.args) != 1 || !ns_type_is(s->fn.args[0].val.t, NS_TYPE_STRUCT) ||
        ns_shader_is_simd(&vm->symbols[ns_type_index(s->fn.args[0].val.t)])) {
        return ns_return_error(bool, vm->loc, NS_ERR_EVAL, "shader: vertex layout reflection needs a vertex fn taking one user struct parameter.");
    }
    ns_symbol *in = &vm->symbols[ns_type_index(s->fn.args[0].val.t)];
    i32 n = (i32)ns_array_length(in->st.fields);
    i32 offset = 0;
    for (i32 f = 0; f < n; ++f) {
        i32 dim = 0;
        ns_return_bool rd = ns_shader_vertex_field_components(vm, &in->st.fields[f], &dim);
        if (ns_return_is_error(rd)) return rd;
        if (f < max) {
            offsets[f] = offset;
            sizes[f] = dim;
        }
        offset += dim * 4;
    }
    *stride = offset;
    *count = n;
    return ns_return_ok(bool, true);
}

ns_return_bool ns_shader_vm_call(ns_vm *vm, ns_ast_ctx *ctx) {
    ns_call *call = ns_array_last(vm->call_stack);
    ns_str name = ns_shader_intrinsic_name(call->callee->name);

    if (ns_str_equals_STR(name, "shader_host_workgroup")) {
        ns_value f = vm->symbol_stack[call->arg_offset].val;
        if (!ns_type_is(f.t, NS_TYPE_FN)) {
            return ns_return_error(bool, vm->loc, NS_ERR_EVAL, "shader: shader_host_workgroup requires a compute fn.");
        }
        i32 fn = (i32)ns_type_index(f.t);
        if (fn < 0 || fn >= (i32)ns_array_length(vm->symbols) || vm->symbols[fn].type != NS_SYMBOL_FN) {
            return ns_return_error(bool, vm->loc, NS_ERR_EVAL, "shader: shader_host_workgroup requires a concrete compute fn.");
        }
        const i32 size[] = {NS_WORKGROUP_X, NS_WORKGROUP_Y, NS_WORKGROUP_Z};
        i32 id[3];
        for (i32 i = 0; i < 3; ++i) {
            id[i] = ns_eval_number_i32(vm, vm->symbol_stack[call->arg_offset + 1 + i].val);
            if (id[i] < 0 || id[i] > (INT32_MAX - size[i] + 1) / size[i]) {
                return ns_return_error(bool, vm->loc, NS_ERR_EVAL, "shader: workgroup ID is out of bounds.");
            }
        }
        ns_ast_ctx *unit = vm->symbols[fn].fn.ctx ? vm->symbols[fn].fn.ctx : ctx;
        ns_return_str shader = ns_shader_transpile(vm, unit, fn, NS_SHADER_WGSL, NS_SHADER_STAGE_COMPUTE);
        if (ns_return_is_error(shader)) return ns_return_change_type(bool, shader);
        ns_array_free(shader.r.data);
        ns_bool ok = ns_task_run_shader_workgroup(vm, unit, fn, id);
        ns_array_last(vm->call_stack)->ret = (ns_value){.t = ns_type_bool, .b = ok};
        return ns_return_ok(bool, true);
    }

    if (ns_shader_workgroup_use(name) || ns_shader_packed_use(name) || ns_str_starts_with(name, ns_str_cstr("shader_host_")) || ns_str_starts_with(name, ns_str_cstr("shader_global_id_")) ||
        ns_str_equals(name, ns_str_cstr("shader_root_f32")) || ns_str_equals(name, ns_str_cstr("shader_read_texture")) ||
        ns_str_equals(name, ns_str_cstr("shader_read_texture_width")) || ns_str_equals(name, ns_str_cstr("shader_read_texture_height")) ||
        ns_str_equals(name, ns_str_cstr("shader_write_texture")) || ns_str_equals(name, ns_str_cstr("shader_write_texture_secondary")) || ns_str_equals(name, ns_str_cstr("shader_buffer_i32")) ||
        ns_str_equals(name, ns_str_cstr("kernel_buffer_store_i32")) || ns_str_equals(name, ns_str_cstr("shader_buffer_atomic_add_i32")) ||
        ns_str_equals(name, ns_str_cstr("shader_buffer_f32")) || ns_str_equals(name, ns_str_cstr("kernel_buffer_store_f32"))) {
        return ns_shader_host_vm_call(vm, name, call);
    }

    ns_bool texture_size = ns_str_equals(name, ns_str_cstr("shader_texture_size"));
    if (texture_size || ns_str_equals(name, ns_str_cstr("shader_sample_texture_lod")) ||
        ns_str_equals(name, ns_str_cstr("shader_sample_texture_grad")) ||
        ns_str_equals(name, ns_str_cstr("shader_sample_mask_grad")) ||
        ns_str_equals(name, ns_str_cstr("shader_sample_mask_lod")) ||
        ns_str_equals(name, ns_str_cstr("shader_fetch_texture_mip"))) {
        i32 size = (texture_size ? 2 : 4) * (i32)sizeof(f32);
        ns_value out = (ns_value){.t = ns_type_set_stack(call->callee->fn.ret, true), .o = ns_eval_alloc(vm, size)};
        memset(&vm->stack[out.o], 0, (szt)size);
        ns_array_set_length(vm->stack, out.o + (u64)size);
        call->ret = out;
        return ns_return_ok(bool, true);
    }
    if (ns_str_equals(name, ns_str_cstr("ddx")) || ns_str_equals(name, ns_str_cstr("ddy"))) {
        // Fragment derivatives have no host meaning; a CPU call is a zero.
        call->ret = (ns_value){.t = ns_type_f32, .f32 = 0.0f};
        return ns_return_ok(bool, true);
    }
    if (ns_str_equals(name, ns_str_cstr("shader_discard"))) {
        call->ret = (ns_value){.t = ns_type_void};
        return ns_return_ok(bool, true);
    }

    if (ns_str_equals(name, ns_str_cstr("shader_source_hash"))) {
        ns_str source = ns_eval_str(vm, vm->symbol_stack[call->arg_offset].val);
        call->ret = (ns_value){.t = ns_type_u64, .u64 = ns_shader_source_hash(source)};
        return ns_return_ok(bool, true);
    }

    if (ns_str_equals(name, ns_str_cstr("shader_transpile_wgsl"))) {
        ns_str wgsl_src = ns_eval_str(vm, vm->symbol_stack[call->arg_offset].val);
        ns_str target_s = ns_eval_str(vm, vm->symbol_stack[call->arg_offset + 1].val);
        ns_shader_target target = ns_shader_target_from_str(target_s);
        if (target == NS_SHADER_TARGET_UNKNOWN) {
            return ns_return_error(bool, vm->loc, NS_ERR_EVAL,
                                   "shader: unknown target, expected msl | glsl | gles | hlsl | wgsl | spirv.");
        }
        ns_return_str src = ns_wgsl_transpile(wgsl_src, target, (ns_wgsl_options){.ns_abi = true});
        if (ns_return_is_error(src)) return ns_return_change_type(bool, src);
        ns_array_last(vm->call_stack)->ret = (ns_value){.t = ns_type_str, .o = ns_vm_push_string(vm, src.r)};
        ns_array_free(src.r.data);
        return ns_return_ok(bool, true);
    }

    ns_bool is_group_count = ns_str_equals(name, ns_str_cstr("shader_group_binding_count"));
    ns_bool is_group_object = ns_str_equals(name, ns_str_cstr("shader_group_binding_object"));
    ns_bool is_group_slot = ns_str_equals(name, ns_str_cstr("shader_group_binding_slot"));
    ns_bool is_group_value_type = ns_str_equals(name, ns_str_cstr("shader_group_binding_value_type"));
    ns_bool is_group_texture = ns_str_equals(name, ns_str_cstr("shader_group_binding_is_texture"));
    if (is_group_count || is_group_object || is_group_slot || is_group_value_type || is_group_texture) {
        ns_value group = vm->symbol_stack[call->arg_offset].val;
        if (!ns_type_is(group.t, NS_TYPE_STRUCT)) {
            return ns_return_error(bool, vm->loc, NS_ERR_EVAL,
                                   "shader: a bind group must be a strongly typed user struct.");
        }
        ns_symbol *group_st = &vm->symbols[ns_type_index(group.t)];
        i32 count = (i32)ns_array_length(group_st->st.fields);
        for (i32 i = 0; i < count; ++i) {
            ns_shader_group_resource ignored = {0};
            ns_return_bool decoded = ns_shader_group_resource_at(vm, group, i, &ignored);
            if (ns_return_is_error(decoded)) return decoded;
        }
        if (is_group_count) {
            call->ret = (ns_value){.t = ns_type_i32, .i32 = count};
            return ns_return_ok(bool, true);
        }
        i32 index = ns_eval_number_i32(vm, vm->symbol_stack[call->arg_offset + 1].val);
        ns_shader_group_resource resource = {0};
        ns_return_bool decoded = ns_shader_group_resource_at(vm, group, index, &resource);
        if (ns_return_is_error(decoded)) return decoded;
        if (is_group_object) call->ret = (ns_value){.t = ns_type_u64, .u64 = resource.object};
        else if (is_group_slot) call->ret = (ns_value){.t = ns_type_i32, .i32 = resource.slot};
        else if (is_group_value_type) call->ret = (ns_value){.t = ns_type_type, .i32 = (i32)resource.value_type};
        else call->ret = (ns_value){.t = ns_type_bool, .b = resource.texture};
        return ns_return_ok(bool, true);
    }

    ns_bool is_name = ns_str_equals(name, ns_str_cstr("shader_name"));
    ns_bool is_transpile = ns_str_equals(name, ns_str_cstr("shader_transpile"));
    ns_bool is_transpile_stage = ns_str_equals(name, ns_str_cstr("shader_transpile_stage"));
    ns_bool is_entry = ns_str_equals(name, ns_str_cstr("shader_entry"));
    ns_bool is_vertex_stride = ns_str_equals(name, ns_str_cstr("shader_vertex_stride"));
    ns_bool is_attr_count = ns_str_equals(name, ns_str_cstr("shader_vertex_attr_count"));
    ns_bool is_attr_offset = ns_str_equals(name, ns_str_cstr("shader_vertex_attr_offset"));
    ns_bool is_attr_size = ns_str_equals(name, ns_str_cstr("shader_vertex_attr_size"));
    if (!is_name && !is_transpile && !is_transpile_stage && !is_entry && !is_vertex_stride && !is_attr_count && !is_attr_offset && !is_attr_size) {
        return ns_return_error(bool, vm->loc, NS_ERR_EVAL, "unknown shader fn.");
    }

    ns_value fv = vm->symbol_stack[call->arg_offset].val;
    if (!ns_type_is(fv.t, NS_TYPE_FN)) {
        return ns_return_error(bool, vm->loc, NS_ERR_EVAL, "shader: the first argument must be a fn.");
    }
    i32 fn_index = (i32)ns_type_index(fv.t);

    // Transpile/reflection walk the target fn's AST, which lives in the
    // context the fn was parsed from — not necessarily the caller's (e.g. a
    // script fn handed to a lib fn like gpu_shader_graphics).
    {
        ns_symbol *fsym = &vm->symbols[fn_index];
        if (fsym->type == NS_SYMBOL_FN && fsym->fn.ctx) ctx = fsym->fn.ctx;
    }

    if (is_name) {
        call->ret = (ns_value){.t = ns_type_str, .o = ns_vm_push_string(vm, vm->symbols[fn_index].name)};
        return ns_return_ok(bool, true);
    }

    if (is_vertex_stride || is_attr_count || is_attr_offset || is_attr_size) {
        i32 offsets[64], sizes[64], stride = 0, count = 0;
        ns_return_bool layout = ns_shader_vertex_layout(vm, fn_index, &stride, &count, offsets, sizes, 64);
        if (ns_return_is_error(layout)) return layout;
        i32 result = is_vertex_stride ? stride : count;
        if (is_attr_offset || is_attr_size) {
            i32 attr = ns_eval_number_i32(vm, vm->symbol_stack[call->arg_offset + 1].val);
            if (attr < 0 || attr >= count || attr >= 64) {
                return ns_return_error(bool, vm->loc, NS_ERR_EVAL, "shader: vertex attribute index out of range.");
            }
            result = is_attr_offset ? offsets[attr] : sizes[attr];
        }
        call->ret = (ns_value){.t = ns_type_i32, .i32 = result};
        return ns_return_ok(bool, true);
    }

    ns_str target_s = ns_eval_str(vm, vm->symbol_stack[call->arg_offset + 1].val);
    ns_shader_target target = ns_shader_target_from_str(target_s);

    if (is_entry) {
        ns_str fn_name = vm->symbols[fn_index].name;
        call->ret = (ns_value){.t = ns_type_str, .o = ns_vm_push_string(vm, ns_shader_entry_name(target, fn_name))};
        return ns_return_ok(bool, true);
    }

    ns_shader_stage stage = NS_SHADER_STAGE_AUTO;
    if (is_transpile_stage) {
        ns_str stage_s = ns_eval_str(vm, vm->symbol_stack[call->arg_offset + 2].val);
        if (ns_str_equals(stage_s, ns_str_cstr("vertex"))) stage = NS_SHADER_STAGE_VERTEX;
        else if (ns_str_equals(stage_s, ns_str_cstr("fragment"))) stage = NS_SHADER_STAGE_FRAGMENT;
        else if (ns_str_equals(stage_s, ns_str_cstr("compute"))) stage = NS_SHADER_STAGE_COMPUTE;
        else return ns_return_error(bool, vm->loc, NS_ERR_EVAL, "shader: unknown stage, expected vertex | fragment | compute.");
    }

    ns_return_str src = ns_shader_transpile(vm, ctx, fn_index, target, stage);
    if (ns_return_is_error(src)) return ns_return_change_type(bool, src);
    ns_array_last(vm->call_stack)->ret = (ns_value){.t = ns_type_str, .o = ns_vm_push_string(vm, src.r)};
    ns_array_free(src.r.data);
    return ns_return_ok(bool, true);
}
