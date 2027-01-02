// Private to src/ns_shader.c.
// Direct SPIR-V 1.5 binary emitter for Nanoscript shaders.
// Output is encoded as "// ns-spirv-1\n" + standard base64 of the little-endian
// uint32_t word stream so it fits cleanly inside existing string APIs.
#pragma once

#include "ns_spirv.h"

typedef struct spv_buf {
    u32 *data;
    i32 len;
    i32 cap;
} spv_buf;

static void spv_buf_free(spv_buf *b) {
    free(b->data);
    b->data = ns_null;
    b->len = 0;
    b->cap = 0;
}

static void spv_buf_push(spv_buf *b, u32 w) {
    if (b->len >= b->cap) {
        i32 ncap = b->cap ? b->cap * 2 : 64;
        u32 *nd = (u32 *)realloc(b->data, (szt)ncap * sizeof(u32));
        if (!nd) return;
        b->data = nd;
        b->cap = ncap;
    }
    b->data[b->len++] = w;
}

static void spv_buf_append(spv_buf *dst, const spv_buf *src) {
    for (i32 i = 0; i < src->len; i++) spv_buf_push(dst, src->data[i]);
}

static void spv_emit_op(spv_buf *b, u32 op, i32 wc) {
    spv_buf_push(b, ((u32)wc << 16) | (op & 0xffffu));
}

static i32 spv_str_words(i32 len) {
    return (len / 4) + 1;
}

static void spv_emit_str(spv_buf *b, const char *s, i32 len) {
    i32 wc = spv_str_words(len);
    for (i32 w = 0; w < wc; w++) {
        u32 word = 0;
        for (i32 k = 0; k < 4; k++) {
            i32 idx = w * 4 + k;
            if (idx < len) word |= ((u32)(u8)s[idx]) << (k * 8);
        }
        spv_buf_push(b, word);
    }
}

typedef struct spv_type_entry {
    i32 kind; // 1=arr, 2=struct_vm, 3=ptr, 4=fn, 5=img, 6=sampled_img, 7=rt_arr
    u32 a, b, c, d, id;
} spv_type_entry;

typedef struct spv_const_entry {
    u32 type_id;
    u32 bits;
    u32 is_null;
    u32 id;
} spv_const_entry;

typedef struct spv_local {
    ns_str name;
    ns_type t;
    u32 ptr_id;
    u32 elem_tid;
    i32 array_len;
} spv_local;

typedef struct spv_fn_rec {
    i32 fn_index;
    u32 fn_id;
    u32 ret_tid;
    i32 param_count;
    u32 *param_tids;
} spv_fn_rec;

typedef struct spv_loop_lbl {
    u32 cont_lbl;
    u32 merge_lbl;
} spv_loop_lbl;

typedef struct spv_val {
    u32 id;
    ns_type t;
    u32 tid;
    ns_bool is_ptr;
    u32 base_ptr;
    u32 base_tid;
    ns_bool is_swiz;
    i32 swiz_len;
    i32 swiz[4];
} spv_val;

typedef struct spv_ctx {
    ns_shader_emit *e;
    u32 next_id;
    u32 glsl_ext;
    u32 exec_model;

    spv_buf caps;
    spv_buf ext;
    spv_buf entry;
    spv_buf modes;
    spv_buf names;
    spv_buf decs;
    spv_buf types;
    spv_buf funcs;

    spv_buf fn_vars;
    spv_buf fn_body;
    ns_bool terminated;
    u32 cur_ret_tid;
    ns_type cur_ret_t;

    ns_bool need_image_query;
    ns_bool need_ext_img_fmt;
    ns_bool need_depth_replacing;

    u32 t_void, t_bool, t_i32, t_u32, t_f32;
    u32 t_vec[5], t_ivec[5], t_uvec[5], t_bvec[5];
    u32 t_mat4;
    u32 c_true, c_false;

    spv_type_entry *type_cache;
    i32 type_count, type_cap;
    spv_const_entry *const_cache;
    i32 const_count, const_cap;

    // Globals & interface list.
    u32 *iface;
    i32 iface_count, iface_cap;

    u32 v_root, v_uniforms, v_shared;
    u32 v_read_tex, v_write_tex, v_write_tex2;
    u32 v_shadow_map, v_texture_map, v_mask_map;
    u32 v_global_id, v_local_id, v_workgroup_id;
    u32 v_vertex_id, v_instance_id;
    u32 v_per_vertex, v_frag_coord, v_frag_depth;
    u32 *v_storage;
    i32 *storage_ids;

    u32 fn_fp4_encode, fn_fp4_decode;
    u32 fn_decode_f16, fn_decode_bf16;
    u32 fn_root_f32;

    spv_fn_rec *fns;
    i32 fn_count;

    spv_local *locals;
    i32 local_count, local_cap;

    spv_loop_lbl *loops;
    i32 loop_depth, loop_cap;

    // Stage I/O tracking.
    u32 *io_in_vars;
    u32 *io_out_vars;
    i32 io_in_count, io_out_count;
} spv_ctx;

static u32 spv_id(spv_ctx *c) { return c->next_id++; }

static void spv_name(spv_ctx *c, u32 id, const char *s, i32 len) {
    i32 sw = spv_str_words(len);
    spv_emit_op(&c->names, SPV_OP_NAME, 2 + sw);
    spv_buf_push(&c->names, id);
    spv_emit_str(&c->names, s, len);
}

static void spv_name_c(spv_ctx *c, u32 id, const char *s) {
    spv_name(c, id, s, (i32)strlen(s));
}

static void spv_dec0(spv_ctx *c, u32 id, u32 dec) {
    spv_emit_op(&c->decs, SPV_OP_DECORATE, 3);
    spv_buf_push(&c->decs, id);
    spv_buf_push(&c->decs, dec);
}

static void spv_dec1(spv_ctx *c, u32 id, u32 dec, u32 val) {
    spv_emit_op(&c->decs, SPV_OP_DECORATE, 4);
    spv_buf_push(&c->decs, id);
    spv_buf_push(&c->decs, dec);
    spv_buf_push(&c->decs, val);
}

static void spv_mdec0(spv_ctx *c, u32 st_id, u32 mem, u32 dec) {
    spv_emit_op(&c->decs, SPV_OP_MEMBER_DECORATE, 4);
    spv_buf_push(&c->decs, st_id);
    spv_buf_push(&c->decs, mem);
    spv_buf_push(&c->decs, dec);
}

static void spv_mdec1(spv_ctx *c, u32 st_id, u32 mem, u32 dec, u32 val) {
    spv_emit_op(&c->decs, SPV_OP_MEMBER_DECORATE, 5);
    spv_buf_push(&c->decs, st_id);
    spv_buf_push(&c->decs, mem);
    spv_buf_push(&c->decs, dec);
    spv_buf_push(&c->decs, val);
}

static void spv_add_iface(spv_ctx *c, u32 var_id) {
    for (i32 i = 0; i < c->iface_count; i++) {
        if (c->iface[i] == var_id) return;
    }
    if (c->iface_count >= c->iface_cap) {
        i32 ncap = c->iface_cap ? c->iface_cap * 2 : 32;
        u32 *nd = (u32 *)realloc(c->iface, (szt)ncap * sizeof(u32));
        if (!nd) return;
        c->iface = nd;
        c->iface_cap = ncap;
    }
    c->iface[c->iface_count++] = var_id;
}

static u32 spv_cache_find(spv_ctx *c, i32 kind, u32 a, u32 b, u32 cc, u32 d) {
    for (i32 i = 0; i < c->type_count; i++) {
        spv_type_entry *te = &c->type_cache[i];
        if (te->kind == kind && te->a == a && te->b == b && te->c == cc && te->d == d) return te->id;
    }
    return 0;
}

static void spv_cache_add(spv_ctx *c, i32 kind, u32 a, u32 b, u32 cc, u32 d, u32 id) {
    if (c->type_count >= c->type_cap) {
        i32 ncap = c->type_cap ? c->type_cap * 2 : 64;
        spv_type_entry *nd = (spv_type_entry *)realloc(c->type_cache, (szt)ncap * sizeof(spv_type_entry));
        if (!nd) return;
        c->type_cache = nd;
        c->type_cap = ncap;
    }
    c->type_cache[c->type_count++] = (spv_type_entry){kind, a, b, cc, d, id};
}

static u32 spv_const_u32(spv_ctx *c, u32 tid, u32 bits) {
    for (i32 i = 0; i < c->const_count; i++) {
        if (!c->const_cache[i].is_null && c->const_cache[i].type_id == tid && c->const_cache[i].bits == bits) {
            return c->const_cache[i].id;
        }
    }
    u32 id = spv_id(c);
    spv_emit_op(&c->types, SPV_OP_CONSTANT, 4);
    spv_buf_push(&c->types, tid);
    spv_buf_push(&c->types, id);
    spv_buf_push(&c->types, bits);
    if (c->const_count >= c->const_cap) {
        i32 ncap = c->const_cap ? c->const_cap * 2 : 64;
        spv_const_entry *nd = (spv_const_entry *)realloc(c->const_cache, (szt)ncap * sizeof(spv_const_entry));
        if (!nd) return id;
        c->const_cache = nd;
        c->const_cap = ncap;
    }
    c->const_cache[c->const_count++] = (spv_const_entry){tid, bits, 0, id};
    return id;
}

static u32 spv_ci(spv_ctx *c, i32 v) { return spv_const_u32(c, c->t_i32, (u32)v); }
static u32 spv_cu(spv_ctx *c, u32 v) { return spv_const_u32(c, c->t_u32, v); }
static u32 spv_cf(spv_ctx *c, f32 v) {
    u32 bits = 0;
    memcpy(&bits, &v, 4);
    return spv_const_u32(c, c->t_f32, bits);
}

static u32 spv_cnull(spv_ctx *c, u32 tid) {
    for (i32 i = 0; i < c->const_count; i++) {
        if (c->const_cache[i].is_null && c->const_cache[i].type_id == tid) return c->const_cache[i].id;
    }
    u32 id = spv_id(c);
    spv_emit_op(&c->types, SPV_OP_CONSTANT_NULL, 3);
    spv_buf_push(&c->types, tid);
    spv_buf_push(&c->types, id);
    if (c->const_count >= c->const_cap) {
        i32 ncap = c->const_cap ? c->const_cap * 2 : 64;
        spv_const_entry *nd = (spv_const_entry *)realloc(c->const_cache, (szt)ncap * sizeof(spv_const_entry));
        if (!nd) return id;
        c->const_cache = nd;
        c->const_cap = ncap;
    }
    c->const_cache[c->const_count++] = (spv_const_entry){tid, 0, 1, id};
    return id;
}

static u32 spv_t_ptr(spv_ctx *c, u32 sc, u32 pointee) {
    u32 hit = spv_cache_find(c, 3, sc, pointee, 0, 0);
    if (hit) return hit;
    u32 id = spv_id(c);
    spv_emit_op(&c->types, SPV_OP_TYPE_POINTER, 4);
    spv_buf_push(&c->types, id);
    spv_buf_push(&c->types, sc);
    spv_buf_push(&c->types, pointee);
    spv_cache_add(c, 3, sc, pointee, 0, 0, id);
    return id;
}

static u32 spv_t_arr(spv_ctx *c, u32 elem_tid, u32 len, u32 stride) {
    u32 hit = spv_cache_find(c, 1, elem_tid, len, stride, 0);
    if (hit) return hit;
    u32 len_id = spv_cu(c, len);
    u32 id = spv_id(c);
    spv_emit_op(&c->types, SPV_OP_TYPE_ARRAY, 4);
    spv_buf_push(&c->types, id);
    spv_buf_push(&c->types, elem_tid);
    spv_buf_push(&c->types, len_id);
    if (stride) spv_dec1(c, id, SPV_DEC_ARRAY_STRIDE, stride);
    spv_cache_add(c, 1, elem_tid, len, stride, 0, id);
    return id;
}

static u32 spv_t_rt_arr(spv_ctx *c, u32 elem_tid, u32 stride) {
    u32 hit = spv_cache_find(c, 7, elem_tid, stride, 0, 0);
    if (hit) return hit;
    u32 id = spv_id(c);
    spv_emit_op(&c->types, SPV_OP_TYPE_RUNTIME_ARRAY, 3);
    spv_buf_push(&c->types, id);
    spv_buf_push(&c->types, elem_tid);
    if (stride) spv_dec1(c, id, SPV_DEC_ARRAY_STRIDE, stride);
    spv_cache_add(c, 7, elem_tid, stride, 0, 0, id);
    return id;
}

static u32 spv_t_img(spv_ctx *c, u32 depth, u32 arrayed, u32 sampled, u32 fmt) {
    u32 hit = spv_cache_find(c, 5, depth, arrayed, sampled, fmt);
    if (hit) return hit;
    u32 id = spv_id(c);
    spv_emit_op(&c->types, SPV_OP_TYPE_IMAGE, 9);
    spv_buf_push(&c->types, id);
    spv_buf_push(&c->types, c->t_f32);
    spv_buf_push(&c->types, SPV_DIM_2D);
    spv_buf_push(&c->types, depth);
    spv_buf_push(&c->types, arrayed);
    spv_buf_push(&c->types, 0u); // MS
    spv_buf_push(&c->types, sampled);
    spv_buf_push(&c->types, fmt);
    spv_cache_add(c, 5, depth, arrayed, sampled, fmt, id);
    return id;
}

static u32 spv_t_sampled_img(spv_ctx *c, u32 img_tid) {
    u32 hit = spv_cache_find(c, 6, img_tid, 0, 0, 0);
    if (hit) return hit;
    u32 id = spv_id(c);
    spv_emit_op(&c->types, SPV_OP_TYPE_SAMPLED_IMAGE, 3);
    spv_buf_push(&c->types, id);
    spv_buf_push(&c->types, img_tid);
    spv_cache_add(c, 6, img_tid, 0, 0, 0, id);
    return id;
}

static u32 spv_t_fn(spv_ctx *c, u32 ret_tid, const u32 *params, i32 nparams) {
    // Deduplicate all OpTypeFunction declarations (SPIR-V forbids duplicates).
    for (i32 i = 0; i < c->types.len;) {
        u32 hdr = c->types.data[i];
        i32 wc = (i32)(hdr >> 16);
        u32 op = hdr & 0xffffu;
        if (wc <= 0 || i + wc > c->types.len) break;
        if (op == SPV_OP_TYPE_FUNCTION && wc == 3 + nparams && c->types.data[i + 2] == ret_tid) {
            ns_bool match = true;
            for (i32 k = 0; k < nparams; k++) {
                if (c->types.data[i + 3 + k] != params[k]) { match = false; break; }
            }
            if (match) return c->types.data[i + 1];
        }
        i += wc;
    }
    u32 id = spv_id(c);
    spv_emit_op(&c->types, SPV_OP_TYPE_FUNCTION, 3 + nparams);
    spv_buf_push(&c->types, id);
    spv_buf_push(&c->types, ret_tid);
    for (i32 i = 0; i < nparams; i++) spv_buf_push(&c->types, params[i]);
    return id;
}

static u32 spv_global_var(spv_ctx *c, u32 sc, u32 pointee_tid, const char *name) {
    u32 ptr_t = spv_t_ptr(c, sc, pointee_tid);
    u32 id = spv_id(c);
    spv_emit_op(&c->types, SPV_OP_VARIABLE, 4);
    spv_buf_push(&c->types, ptr_t);
    spv_buf_push(&c->types, id);
    spv_buf_push(&c->types, sc);
    if (name) spv_name_c(c, id, name);
    spv_add_iface(c, id);
    return id;
}

static u32 spv_local_var(spv_ctx *c, u32 pointee_tid) {
    u32 ptr_t = spv_t_ptr(c, SPV_SC_FUNCTION, pointee_tid);
    u32 id = spv_id(c);
    spv_emit_op(&c->fn_vars, SPV_OP_VARIABLE, 4);
    spv_buf_push(&c->fn_vars, ptr_t);
    spv_buf_push(&c->fn_vars, id);
    spv_buf_push(&c->fn_vars, SPV_SC_FUNCTION);
    return id;
}

static void spv_init_core_types(spv_ctx *c) {
    c->t_void = spv_id(c);
    spv_emit_op(&c->types, SPV_OP_TYPE_VOID, 2);
    spv_buf_push(&c->types, c->t_void);

    c->t_bool = spv_id(c);
    spv_emit_op(&c->types, SPV_OP_TYPE_BOOL, 2);
    spv_buf_push(&c->types, c->t_bool);

    c->t_i32 = spv_id(c);
    spv_emit_op(&c->types, SPV_OP_TYPE_INT, 4);
    spv_buf_push(&c->types, c->t_i32);
    spv_buf_push(&c->types, 32u);
    spv_buf_push(&c->types, 1u);

    c->t_u32 = spv_id(c);
    spv_emit_op(&c->types, SPV_OP_TYPE_INT, 4);
    spv_buf_push(&c->types, c->t_u32);
    spv_buf_push(&c->types, 32u);
    spv_buf_push(&c->types, 0u);

    c->t_f32 = spv_id(c);
    spv_emit_op(&c->types, SPV_OP_TYPE_FLOAT, 3);
    spv_buf_push(&c->types, c->t_f32);
    spv_buf_push(&c->types, 32u);

    for (u32 n = 2; n <= 4; n++) {
        c->t_vec[n] = spv_id(c);
        spv_emit_op(&c->types, SPV_OP_TYPE_VECTOR, 4);
        spv_buf_push(&c->types, c->t_vec[n]);
        spv_buf_push(&c->types, c->t_f32);
        spv_buf_push(&c->types, n);

        c->t_ivec[n] = spv_id(c);
        spv_emit_op(&c->types, SPV_OP_TYPE_VECTOR, 4);
        spv_buf_push(&c->types, c->t_ivec[n]);
        spv_buf_push(&c->types, c->t_i32);
        spv_buf_push(&c->types, n);

        c->t_uvec[n] = spv_id(c);
        spv_emit_op(&c->types, SPV_OP_TYPE_VECTOR, 4);
        spv_buf_push(&c->types, c->t_uvec[n]);
        spv_buf_push(&c->types, c->t_u32);
        spv_buf_push(&c->types, n);

        c->t_bvec[n] = spv_id(c);
        spv_emit_op(&c->types, SPV_OP_TYPE_VECTOR, 4);
        spv_buf_push(&c->types, c->t_bvec[n]);
        spv_buf_push(&c->types, c->t_bool);
        spv_buf_push(&c->types, n);
    }

    c->t_mat4 = spv_id(c);
    spv_emit_op(&c->types, SPV_OP_TYPE_MATRIX, 4);
    spv_buf_push(&c->types, c->t_mat4);
    spv_buf_push(&c->types, c->t_vec[4]);
    spv_buf_push(&c->types, 4u);

    c->c_true = spv_id(c);
    spv_emit_op(&c->types, SPV_OP_CONSTANT_TRUE, 3);
    spv_buf_push(&c->types, c->t_bool);
    spv_buf_push(&c->types, c->c_true);

    c->c_false = spv_id(c);
    spv_emit_op(&c->types, SPV_OP_CONSTANT_FALSE, 3);
    spv_buf_push(&c->types, c->t_bool);
    spv_buf_push(&c->types, c->c_false);
}

static ns_bool spv_is_signed_int(spv_ctx *c, ns_type t) {
    t = ns_enum_underlying_type(c->e->vm, t);
    return !ns_type_is_array(t) && (ns_type_is(t, NS_TYPE_I8) || ns_type_is(t, NS_TYPE_I16) ||
                                    ns_type_is(t, NS_TYPE_I32) || ns_type_is(t, NS_TYPE_I64));
}

static ns_bool spv_is_unsigned_int(spv_ctx *c, ns_type t) {
    t = ns_enum_underlying_type(c->e->vm, t);
    return !ns_type_is_array(t) && (ns_type_is(t, NS_TYPE_U8) || ns_type_is(t, NS_TYPE_U16) ||
                                    ns_type_is(t, NS_TYPE_U32) || ns_type_is(t, NS_TYPE_U64) ||
                                    ns_type_is_fp4(t));
}

static ns_bool spv_is_int_tid(spv_ctx *c, u32 tid) {
    return tid == c->t_i32 || tid == c->t_u32 ||
           tid == c->t_ivec[2] || tid == c->t_ivec[3] || tid == c->t_ivec[4] ||
           tid == c->t_uvec[2] || tid == c->t_uvec[3] || tid == c->t_uvec[4];
}

static ns_bool spv_is_unsigned_tid(spv_ctx *c, u32 tid) {
    return tid == c->t_u32 || tid == c->t_uvec[2] || tid == c->t_uvec[3] || tid == c->t_uvec[4];
}

static ns_bool spv_is_float_tid(spv_ctx *c, u32 tid) {
    return tid == c->t_f32 || tid == c->t_vec[2] || tid == c->t_vec[3] || tid == c->t_vec[4];
}

static ns_bool spv_is_bool_tid(spv_ctx *c, u32 tid) {
    return tid == c->t_bool || tid == c->t_bvec[2] || tid == c->t_bvec[3] || tid == c->t_bvec[4];
}

static i32 spv_vec_dim(spv_ctx *c, u32 tid) {
    for (i32 n = 2; n <= 4; n++) {
        if (tid == c->t_vec[n] || tid == c->t_ivec[n] || tid == c->t_uvec[n] || tid == c->t_bvec[n]) return n;
    }
    return 1;
}

static u32 spv_vec_of(spv_ctx *c, u32 scalar_tid, i32 n) {
    if (n == 1) return scalar_tid;
    if (scalar_tid == c->t_f32) return c->t_vec[n];
    if (scalar_tid == c->t_i32) return c->t_ivec[n];
    if (scalar_tid == c->t_u32) return c->t_uvec[n];
    if (scalar_tid == c->t_bool) return c->t_bvec[n];
    return scalar_tid;
}

static u32 spv_elem_tid(spv_ctx *c, u32 tid) {
    for (i32 n = 2; n <= 4; n++) {
        if (tid == c->t_vec[n]) return c->t_f32;
        if (tid == c->t_ivec[n]) return c->t_i32;
        if (tid == c->t_uvec[n]) return c->t_u32;
        if (tid == c->t_bvec[n]) return c->t_bool;
    }
    return tid;
}

static u32 spv_type_id(spv_ctx *c, ns_type t) {
    t = ns_enum_underlying_type(c->e->vm, t);
    if (ns_type_is(t, NS_TYPE_VOID) || ns_type_is_unknown(t)) return c->t_void;
    if (ns_type_is(t, NS_TYPE_BOOL)) return c->t_bool;
    if (ns_type_is_fp4(t)) return c->t_u32;
    if (ns_type_is_float(t)) return c->t_f32;
    if (spv_is_signed_int(c, t)) return c->t_i32;
    if (spv_is_unsigned_int(c, t)) return c->t_u32;
    if (ns_type_is(t, NS_TYPE_STRUCT)) {
        i32 st_idx = (i32)ns_type_index(t);
        ns_symbol *s = &c->e->vm->symbols[st_idx];
        i32 dim = ns_shader_simd_dim(s->name);
        if (dim == 2) return c->t_vec[2];
        if (dim == 3) return c->t_vec[3];
        if (dim == 4) return c->t_vec[4];
        if (dim == 16) return c->t_mat4;
        u32 hit = spv_cache_find(c, 2, (u32)st_idx, 0, 0, 0);
        if (hit) return hit;
        i32 nf = (i32)ns_array_length(s->st.fields);
        u32 *ftids = (u32 *)malloc((szt)(nf ? nf : 1) * sizeof(u32));
        for (i32 f = 0; f < nf; f++) ftids[f] = spv_type_id(c, s->st.fields[f].t);
        u32 id = spv_id(c);
        spv_emit_op(&c->types, SPV_OP_TYPE_STRUCT, 2 + nf);
        spv_buf_push(&c->types, id);
        for (i32 f = 0; f < nf; f++) spv_buf_push(&c->types, ftids[f]);
        free(ftids);
        spv_name(c, id, (const char *)s->name.data, s->name.len);
        spv_cache_add(c, 2, (u32)st_idx, 0, 0, 0, id);
        return id;
    }
    return c->t_void;
}

// ---- Instruction emitters ---------------------------------------------------

static u32 spv_op1(spv_ctx *c, u32 op, u32 tid, u32 a) {
    u32 r = spv_id(c);
    spv_emit_op(&c->fn_body, op, 4);
    spv_buf_push(&c->fn_body, tid);
    spv_buf_push(&c->fn_body, r);
    spv_buf_push(&c->fn_body, a);
    return r;
}

static u32 spv_op2(spv_ctx *c, u32 op, u32 tid, u32 a, u32 b) {
    u32 r = spv_id(c);
    spv_emit_op(&c->fn_body, op, 5);
    spv_buf_push(&c->fn_body, tid);
    spv_buf_push(&c->fn_body, r);
    spv_buf_push(&c->fn_body, a);
    spv_buf_push(&c->fn_body, b);
    return r;
}

static u32 spv_op3(spv_ctx *c, u32 op, u32 tid, u32 a, u32 b, u32 d) {
    u32 r = spv_id(c);
    spv_emit_op(&c->fn_body, op, 6);
    spv_buf_push(&c->fn_body, tid);
    spv_buf_push(&c->fn_body, r);
    spv_buf_push(&c->fn_body, a);
    spv_buf_push(&c->fn_body, b);
    spv_buf_push(&c->fn_body, d);
    return r;
}

static u32 spv_glsl1(spv_ctx *c, u32 gop, u32 tid, u32 a) {
    u32 r = spv_id(c);
    spv_emit_op(&c->fn_body, SPV_OP_EXT_INST, 6);
    spv_buf_push(&c->fn_body, tid);
    spv_buf_push(&c->fn_body, r);
    spv_buf_push(&c->fn_body, c->glsl_ext);
    spv_buf_push(&c->fn_body, gop);
    spv_buf_push(&c->fn_body, a);
    return r;
}

static u32 spv_glsl2(spv_ctx *c, u32 gop, u32 tid, u32 a, u32 b) {
    u32 r = spv_id(c);
    spv_emit_op(&c->fn_body, SPV_OP_EXT_INST, 7);
    spv_buf_push(&c->fn_body, tid);
    spv_buf_push(&c->fn_body, r);
    spv_buf_push(&c->fn_body, c->glsl_ext);
    spv_buf_push(&c->fn_body, gop);
    spv_buf_push(&c->fn_body, a);
    spv_buf_push(&c->fn_body, b);
    return r;
}

static u32 spv_glsl3(spv_ctx *c, u32 gop, u32 tid, u32 a, u32 b, u32 d) {
    u32 r = spv_id(c);
    spv_emit_op(&c->fn_body, SPV_OP_EXT_INST, 8);
    spv_buf_push(&c->fn_body, tid);
    spv_buf_push(&c->fn_body, r);
    spv_buf_push(&c->fn_body, c->glsl_ext);
    spv_buf_push(&c->fn_body, gop);
    spv_buf_push(&c->fn_body, a);
    spv_buf_push(&c->fn_body, b);
    spv_buf_push(&c->fn_body, d);
    return r;
}

static void spv_store(spv_ctx *c, u32 ptr, u32 val) {
    spv_emit_op(&c->fn_body, SPV_OP_STORE, 3);
    spv_buf_push(&c->fn_body, ptr);
    spv_buf_push(&c->fn_body, val);
}

static u32 spv_load(spv_ctx *c, u32 tid, u32 ptr) {
    return spv_op1(c, SPV_OP_LOAD, tid, ptr);
}

static u32 spv_ac1(spv_ctx *c, u32 ptr_tid, u32 base, u32 i0) {
    u32 r = spv_id(c);
    spv_emit_op(&c->fn_body, SPV_OP_ACCESS_CHAIN, 5);
    spv_buf_push(&c->fn_body, ptr_tid);
    spv_buf_push(&c->fn_body, r);
    spv_buf_push(&c->fn_body, base);
    spv_buf_push(&c->fn_body, i0);
    return r;
}

static u32 spv_ac2(spv_ctx *c, u32 ptr_tid, u32 base, u32 i0, u32 i1) {
    u32 r = spv_id(c);
    spv_emit_op(&c->fn_body, SPV_OP_ACCESS_CHAIN, 6);
    spv_buf_push(&c->fn_body, ptr_tid);
    spv_buf_push(&c->fn_body, r);
    spv_buf_push(&c->fn_body, base);
    spv_buf_push(&c->fn_body, i0);
    spv_buf_push(&c->fn_body, i1);
    return r;
}

static u32 spv_extract(spv_ctx *c, u32 tid, u32 comp, u32 idx) {
    u32 r = spv_id(c);
    spv_emit_op(&c->fn_body, SPV_OP_COMPOSITE_EXTRACT, 5);
    spv_buf_push(&c->fn_body, tid);
    spv_buf_push(&c->fn_body, r);
    spv_buf_push(&c->fn_body, comp);
    spv_buf_push(&c->fn_body, idx);
    return r;
}

static u32 spv_construct(spv_ctx *c, u32 tid, const u32 *elems, i32 n) {
    u32 r = spv_id(c);
    spv_emit_op(&c->fn_body, SPV_OP_COMPOSITE_CONSTRUCT, 3 + n);
    spv_buf_push(&c->fn_body, tid);
    spv_buf_push(&c->fn_body, r);
    for (i32 i = 0; i < n; i++) spv_buf_push(&c->fn_body, elems[i]);
    return r;
}

static u32 spv_shuffle(spv_ctx *c, u32 tid, u32 v1, u32 v2, const i32 *idx, i32 n) {
    u32 r = spv_id(c);
    spv_emit_op(&c->fn_body, SPV_OP_VECTOR_SHUFFLE, 5 + n);
    spv_buf_push(&c->fn_body, tid);
    spv_buf_push(&c->fn_body, r);
    spv_buf_push(&c->fn_body, v1);
    spv_buf_push(&c->fn_body, v2);
    for (i32 i = 0; i < n; i++) spv_buf_push(&c->fn_body, (u32)idx[i]);
    return r;
}

static void spv_label(spv_ctx *c, u32 lbl) {
    spv_emit_op(&c->fn_body, SPV_OP_LABEL, 2);
    spv_buf_push(&c->fn_body, lbl);
    c->terminated = false;
}

static void spv_branch(spv_ctx *c, u32 lbl) {
    if (c->terminated) return;
    spv_emit_op(&c->fn_body, SPV_OP_BRANCH, 2);
    spv_buf_push(&c->fn_body, lbl);
    c->terminated = true;
}

static void spv_branch_cond(spv_ctx *c, u32 cond, u32 t_lbl, u32 f_lbl) {
    if (c->terminated) return;
    spv_emit_op(&c->fn_body, SPV_OP_BRANCH_CONDITIONAL, 4);
    spv_buf_push(&c->fn_body, cond);
    spv_buf_push(&c->fn_body, t_lbl);
    spv_buf_push(&c->fn_body, f_lbl);
    c->terminated = true;
}

static void spv_sel_merge(spv_ctx *c, u32 merge) {
    spv_emit_op(&c->fn_body, SPV_OP_SELECTION_MERGE, 3);
    spv_buf_push(&c->fn_body, merge);
    spv_buf_push(&c->fn_body, 0u);
}

static void spv_loop_merge(spv_ctx *c, u32 merge, u32 cont) {
    spv_emit_op(&c->fn_body, SPV_OP_LOOP_MERGE, 4);
    spv_buf_push(&c->fn_body, merge);
    spv_buf_push(&c->fn_body, cont);
    spv_buf_push(&c->fn_body, 0u);
}

static u32 spv_cast_val(spv_ctx *c, u32 val, u32 from_tid, u32 to_tid) {
    if (from_tid == to_tid || to_tid == c->t_void) return val;
    i32 fd = spv_vec_dim(c, from_tid);
    i32 td = spv_vec_dim(c, to_tid);
    if (fd == 1 && td > 1) {
        u32 sc = spv_cast_val(c, val, from_tid, spv_elem_tid(c, to_tid));
        u32 es[4] = {sc, sc, sc, sc};
        return spv_construct(c, to_tid, es, td);
    }
    if (from_tid == c->t_i32 && to_tid == c->t_u32) return spv_op1(c, SPV_OP_BITCAST, to_tid, val);
    if (from_tid == c->t_u32 && to_tid == c->t_i32) return spv_op1(c, SPV_OP_BITCAST, to_tid, val);
    if (from_tid == c->t_i32 && to_tid == c->t_f32) return spv_op1(c, SPV_OP_CONVERT_S_TO_F, to_tid, val);
    if (from_tid == c->t_u32 && to_tid == c->t_f32) return spv_op1(c, SPV_OP_CONVERT_U_TO_F, to_tid, val);
    if (from_tid == c->t_f32 && to_tid == c->t_i32) return spv_op1(c, SPV_OP_CONVERT_F_TO_S, to_tid, val);
    if (from_tid == c->t_f32 && to_tid == c->t_u32) return spv_op1(c, SPV_OP_CONVERT_F_TO_U, to_tid, val);
    if (from_tid == c->t_bool && to_tid == c->t_i32) return spv_op3(c, SPV_OP_SELECT, to_tid, val, spv_ci(c, 1), spv_ci(c, 0));
    if (from_tid == c->t_bool && to_tid == c->t_u32) return spv_op3(c, SPV_OP_SELECT, to_tid, val, spv_cu(c, 1u), spv_cu(c, 0u));
    if (from_tid == c->t_bool && to_tid == c->t_f32) return spv_op3(c, SPV_OP_SELECT, to_tid, val, spv_cf(c, 1.0f), spv_cf(c, 0.0f));
    if (from_tid == c->t_i32 && to_tid == c->t_bool) return spv_op2(c, SPV_OP_I_NOT_EQUAL, to_tid, val, spv_ci(c, 0));
    if (from_tid == c->t_u32 && to_tid == c->t_bool) return spv_op2(c, SPV_OP_I_NOT_EQUAL, to_tid, val, spv_cu(c, 0u));
    if (from_tid == c->t_f32 && to_tid == c->t_bool) return spv_op2(c, SPV_OP_F_ORD_NOT_EQUAL, to_tid, val, spv_cf(c, 0.0f));
    // Vector elementwise conversions.
    if (fd == td && fd > 1) {
        if (spv_is_int_tid(c, from_tid) && spv_is_int_tid(c, to_tid)) return spv_op1(c, SPV_OP_BITCAST, to_tid, val);
        if (from_tid == c->t_ivec[fd] && to_tid == c->t_vec[td]) return spv_op1(c, SPV_OP_CONVERT_S_TO_F, to_tid, val);
        if (from_tid == c->t_uvec[fd] && to_tid == c->t_vec[td]) return spv_op1(c, SPV_OP_CONVERT_U_TO_F, to_tid, val);
        if (from_tid == c->t_vec[fd] && to_tid == c->t_ivec[td]) return spv_op1(c, SPV_OP_CONVERT_F_TO_S, to_tid, val);
        if (from_tid == c->t_vec[fd] && to_tid == c->t_uvec[td]) return spv_op1(c, SPV_OP_CONVERT_F_TO_U, to_tid, val);
    }
    return val;
}

static spv_val spv_rval(u32 id, ns_type t, u32 tid) {
    spv_val v = {0};
    v.id = id;
    v.t = t;
    v.tid = tid;
    return v;
}

static u32 spv_read(spv_ctx *c, spv_val v) {
    if (v.is_swiz) {
        u32 vec = spv_load(c, v.base_tid, v.base_ptr);
        if (v.swiz_len == 1) return spv_extract(c, v.tid, vec, (u32)v.swiz[0]);
        return spv_shuffle(c, v.tid, vec, vec, v.swiz, v.swiz_len);
    }
    if (v.is_ptr) return spv_load(c, v.tid, v.id);
    return v.id;
}

static void spv_write(spv_ctx *c, spv_val dst, u32 rhs_id, u32 rhs_tid) {
    u32 val = spv_cast_val(c, rhs_id, rhs_tid, dst.tid);
    if (dst.is_swiz) {
        u32 vec = spv_load(c, dst.base_tid, dst.base_ptr);
        i32 bdim = spv_vec_dim(c, dst.base_tid);
        if (dst.swiz_len == 1) {
            u32 elems[4];
            for (i32 k = 0; k < bdim; k++) {
                elems[k] = (k == dst.swiz[0]) ? val : spv_extract(c, c->t_f32, vec, (u32)k);
            }
            spv_store(c, dst.base_ptr, spv_construct(c, dst.base_tid, elems, bdim));
        } else {
            u32 elems[4];
            for (i32 k = 0; k < bdim; k++) elems[k] = spv_extract(c, c->t_f32, vec, (u32)k);
            for (i32 k = 0; k < dst.swiz_len; k++) {
                elems[dst.swiz[k]] = spv_extract(c, c->t_f32, val, (u32)k);
            }
            spv_store(c, dst.base_ptr, spv_construct(c, dst.base_tid, elems, bdim));
        }
        return;
    }
    spv_store(c, dst.id, val);
}

static void spv_push_local(spv_ctx *c, ns_str name, ns_type t, u32 ptr_id, u32 elem_tid, i32 array_len) {
    if (c->local_count >= c->local_cap) {
        i32 ncap = c->local_cap ? c->local_cap * 2 : 32;
        spv_local *nd = (spv_local *)realloc(c->locals, (szt)ncap * sizeof(spv_local));
        if (!nd) return;
        c->locals = nd;
        c->local_cap = ncap;
    }
    c->locals[c->local_count++] = (spv_local){name, t, ptr_id, elem_tid, array_len};
}

static spv_local *spv_find_local(spv_ctx *c, ns_str name) {
    for (i32 i = c->local_count - 1; i >= 0; i--) {
        if (ns_str_equals(c->locals[i].name, name)) return &c->locals[i];
    }
    return ns_null;
}

static u32 spv_storage_var(spv_ctx *c, i32 slot) {
    for (i32 i = 0; i < (i32)ns_array_length(c->storage_ids); i++) {
        if (c->storage_ids[i] == slot) return c->v_storage[i];
    }
    return 0;
}

static void spv_declare_globals(spv_ctx *c) {
    ns_shader_emit *e = c->e;
    if (e->uses_read_texture) {
        u32 img = spv_t_img(c, 0, 0, 1, SPV_IMG_FMT_UNKNOWN);
        u32 si = spv_t_sampled_img(c, img);
        c->v_read_tex = spv_global_var(c, SPV_SC_UNIFORM_CONSTANT, si, "ns_read_texture");
        spv_dec1(c, c->v_read_tex, SPV_DEC_DESCRIPTOR_SET, 0u);
        spv_dec1(c, c->v_read_tex, SPV_DEC_BINDING, 0u);
    }
    if (e->uses_write_texture) {
        c->need_ext_img_fmt = true;
        u32 img = spv_t_img(c, 0, 0, 2, SPV_IMG_FMT_R11F_G11F_B10F);
        c->v_write_tex = spv_global_var(c, SPV_SC_UNIFORM_CONSTANT, img, "ns_write_texture");
        spv_dec1(c, c->v_write_tex, SPV_DEC_DESCRIPTOR_SET, 0u);
        spv_dec1(c, c->v_write_tex, SPV_DEC_BINDING, 1u);
        spv_dec0(c, c->v_write_tex, SPV_DEC_NON_READABLE);
    }
    if (e->uses_write_texture_secondary) {
        u32 img = spv_t_img(c, 0, 0, 2, SPV_IMG_FMT_RGBA8);
        c->v_write_tex2 = spv_global_var(c, SPV_SC_UNIFORM_CONSTANT, img, "ns_secondary_write_texture");
        spv_dec1(c, c->v_write_tex2, SPV_DEC_DESCRIPTOR_SET, 0u);
        spv_dec1(c, c->v_write_tex2, SPV_DEC_BINDING, 15u);
        spv_dec0(c, c->v_write_tex2, SPV_DEC_NON_READABLE);
    }
    if (e->uses_shadow_map || e->uses_shadow_map_array) {
        u32 img = spv_t_img(c, 1, e->uses_shadow_map_array ? 1u : 0u, 1, SPV_IMG_FMT_UNKNOWN);
        u32 si = spv_t_sampled_img(c, img);
        c->v_shadow_map = spv_global_var(c, SPV_SC_UNIFORM_CONSTANT, si, "ns_shadow_map");
        spv_dec1(c, c->v_shadow_map, SPV_DEC_DESCRIPTOR_SET, 0u);
        spv_dec1(c, c->v_shadow_map, SPV_DEC_BINDING, 0u);
    }
    if (e->uses_texture_map || e->uses_texture_map_array) {
        u32 img = spv_t_img(c, 0, e->uses_texture_map_array ? 1u : 0u, 1, SPV_IMG_FMT_UNKNOWN);
        u32 si = spv_t_sampled_img(c, img);
        c->v_texture_map = spv_global_var(c, SPV_SC_UNIFORM_CONSTANT, si, "ns_texture_map");
        spv_dec1(c, c->v_texture_map, SPV_DEC_DESCRIPTOR_SET, 0u);
        spv_dec1(c, c->v_texture_map, SPV_DEC_BINDING, 1u);
    }
    if (e->uses_mask_map) {
        u32 img = spv_t_img(c, 0, 0, 1, SPV_IMG_FMT_UNKNOWN);
        u32 si = spv_t_sampled_img(c, img);
        c->v_mask_map = spv_global_var(c, SPV_SC_UNIFORM_CONSTANT, si, "ns_mask_map");
        spv_dec1(c, c->v_mask_map, SPV_DEC_DESCRIPTOR_SET, 0u);
        spv_dec1(c, c->v_mask_map, SPV_DEC_BINDING, NS_SHADER_GLSL_MASK_BINDING);
    }
    if (e->uses_root) {
        u32 arr = spv_t_arr(c, c->t_vec[4], NS_SHADER_ROOT_BLOCK_VEC4S, 16u);
        u32 st = spv_id(c);
        spv_emit_op(&c->types, SPV_OP_TYPE_STRUCT, 3);
        spv_buf_push(&c->types, st);
        spv_buf_push(&c->types, arr);
        spv_name_c(c, st, "ns_root_block");
        spv_dec0(c, st, SPV_DEC_BLOCK);
        spv_mdec1(c, st, 0u, SPV_DEC_OFFSET, 0u);
        c->v_root = spv_global_var(c, SPV_SC_UNIFORM, st, "ns_root");
        spv_dec1(c, c->v_root, SPV_DEC_DESCRIPTOR_SET, 0u);
        spv_dec1(c, c->v_root, SPV_DEC_BINDING, 2u);
    }
    if (e->uses_scene_uniforms) {
        u32 st = spv_id(c);
        spv_emit_op(&c->types, SPV_OP_TYPE_STRUCT, 6);
        spv_buf_push(&c->types, st);
        spv_buf_push(&c->types, c->t_mat4);
        spv_buf_push(&c->types, c->t_mat4);
        spv_buf_push(&c->types, c->t_mat4);
        spv_buf_push(&c->types, c->t_vec[4]);
        spv_name_c(c, st, "ns_scene_uniform_block");
        spv_dec0(c, st, SPV_DEC_BLOCK);
        for (u32 m = 0; m < 3; m++) {
            spv_mdec0(c, st, m, SPV_DEC_COL_MAJOR);
            spv_mdec1(c, st, m, SPV_DEC_MATRIX_STRIDE, 16u);
            spv_mdec1(c, st, m, SPV_DEC_OFFSET, m * 64u);
        }
        spv_mdec1(c, st, 3u, SPV_DEC_OFFSET, 192u);
        c->v_uniforms = spv_global_var(c, SPV_SC_UNIFORM, st, "ns_uniforms");
        spv_dec1(c, c->v_uniforms, SPV_DEC_DESCRIPTOR_SET, 0u);
        spv_dec1(c, c->v_uniforms, SPV_DEC_BINDING, 2u);
    }
    for (i32 i = 0, l = (i32)ns_array_length(e->storage_buffers); i < l; i++) {
        i32 slot = e->storage_buffers[i];
        ns_bool ro = ns_shader_storage_is_const(e, slot);
        u32 rt = spv_t_rt_arr(c, c->t_i32, 4u);
        u32 st = spv_id(c);
        spv_emit_op(&c->types, SPV_OP_TYPE_STRUCT, 3);
        spv_buf_push(&c->types, st);
        spv_buf_push(&c->types, rt);
        char bname[64];
        snprintf(bname, sizeof(bname), "ns_storage_block_%d", slot);
        spv_name_c(c, st, bname);
        spv_dec0(c, st, SPV_DEC_BLOCK);
        spv_mdec1(c, st, 0u, SPV_DEC_OFFSET, 0u);
        if (ro) spv_mdec0(c, st, 0u, SPV_DEC_NON_WRITABLE);
        char vname[64];
        snprintf(vname, sizeof(vname), "ns_storage_buffer_%d", slot);
        u32 var = spv_global_var(c, SPV_SC_STORAGE_BUFFER, st, vname);
        spv_dec1(c, var, SPV_DEC_DESCRIPTOR_SET, 0u);
        spv_dec1(c, var, SPV_DEC_BINDING, (u32)(NS_SHADER_GLSL_STORAGE_BINDING_BASE + slot));
        ns_array_push(c->storage_ids, slot);
        ns_array_push(c->v_storage, var);
    }
    if (e->compute_use & NS_SHADER_USE_SHARED) {
        u32 arr = spv_t_arr(c, c->t_f32, NS_WORKGROUP_SHARED_F32_COUNT, 0u);
        c->v_shared = spv_global_var(c, SPV_SC_WORKGROUP, arr, "ns_shared_f32");
    }
    if (c->exec_model == SPV_EXEC_GL_COMPUTE) {
        if (e->uses_global_id || (e->compute_use & NS_SHADER_USE_GLOBAL_ID)) {
            c->v_global_id = spv_global_var(c, SPV_SC_INPUT, c->t_uvec[3], "gl_GlobalInvocationID");
            spv_dec1(c, c->v_global_id, SPV_DEC_BUILTIN, SPV_BI_GLOBAL_INVOCATION_ID);
        }
        if (e->compute_use & NS_SHADER_USE_LOCAL_ID) {
            c->v_local_id = spv_global_var(c, SPV_SC_INPUT, c->t_uvec[3], "gl_LocalInvocationID");
            spv_dec1(c, c->v_local_id, SPV_DEC_BUILTIN, SPV_BI_LOCAL_INVOCATION_ID);
        }
        if (e->compute_use & NS_SHADER_USE_WORKGROUP_ID) {
            c->v_workgroup_id = spv_global_var(c, SPV_SC_INPUT, c->t_uvec[3], "gl_WorkGroupID");
            spv_dec1(c, c->v_workgroup_id, SPV_DEC_BUILTIN, SPV_BI_WORKGROUP_ID);
        }
    }
    if (c->exec_model == SPV_EXEC_VERTEX) {
        u32 st = spv_id(c);
        spv_emit_op(&c->types, SPV_OP_TYPE_STRUCT, 3);
        spv_buf_push(&c->types, st);
        spv_buf_push(&c->types, c->t_vec[4]);
        spv_name_c(c, st, "gl_PerVertex");
        spv_dec0(c, st, SPV_DEC_BLOCK);
        spv_mdec1(c, st, 0u, SPV_DEC_BUILTIN, SPV_BI_POSITION);
        c->v_per_vertex = spv_global_var(c, SPV_SC_OUTPUT, st, "gl_out");
        if (e->uses_vertex_id) {
            c->v_vertex_id = spv_global_var(c, SPV_SC_INPUT, c->t_i32, "gl_VertexIndex");
            spv_dec1(c, c->v_vertex_id, SPV_DEC_BUILTIN, SPV_BI_VERTEX_INDEX);
        }
        if (e->uses_instance_id) {
            c->v_instance_id = spv_global_var(c, SPV_SC_INPUT, c->t_i32, "gl_InstanceIndex");
            spv_dec1(c, c->v_instance_id, SPV_DEC_BUILTIN, SPV_BI_INSTANCE_INDEX);
        }
    }
}

// ---- Helper SPIR-V functions (root, fp4, f16, bf16) -------------------------

static void spv_begin_fn(spv_ctx *c, u32 fn_id, u32 fn_tid, u32 ret_tid, ns_type ret_t,
                         const u32 *param_tids, i32 nparams, u32 *out_params) {
    spv_emit_op(&c->funcs, SPV_OP_FUNCTION, 5);
    spv_buf_push(&c->funcs, ret_tid);
    spv_buf_push(&c->funcs, fn_id);
    spv_buf_push(&c->funcs, 0u);
    spv_buf_push(&c->funcs, fn_tid);
    for (i32 i = 0; i < nparams; i++) {
        u32 pid = spv_id(c);
        spv_emit_op(&c->funcs, SPV_OP_FUNCTION_PARAMETER, 3);
        spv_buf_push(&c->funcs, param_tids[i]);
        spv_buf_push(&c->funcs, pid);
        if (out_params) out_params[i] = pid;
    }
    c->fn_vars.len = 0;
    c->fn_body.len = 0;
    c->terminated = false;
    c->cur_ret_tid = ret_tid;
    c->cur_ret_t = ret_t;
}

static void spv_end_fn(spv_ctx *c) {
    u32 entry_lbl = spv_id(c);
    spv_emit_op(&c->funcs, SPV_OP_LABEL, 2);
    spv_buf_push(&c->funcs, entry_lbl);
    spv_buf_append(&c->funcs, &c->fn_vars);
    spv_buf_append(&c->funcs, &c->fn_body);
    if (!c->terminated) {
        if (c->cur_ret_tid == c->t_void) {
            spv_emit_op(&c->funcs, SPV_OP_RETURN, 1);
        } else {
            spv_emit_op(&c->funcs, SPV_OP_RETURN_VALUE, 2);
            spv_buf_push(&c->funcs, spv_cnull(c, c->cur_ret_tid));
        }
    }
    spv_emit_op(&c->funcs, SPV_OP_FUNCTION_END, 1);
}

static void spv_emit_builtin_helpers(spv_ctx *c) {
    ns_shader_emit *e = c->e;
    if (e->uses_root) {
        u32 p = c->t_i32;
        u32 ft = spv_t_fn(c, c->t_f32, &p, 1);
        c->fn_root_f32 = spv_id(c);
        spv_name_c(c, c->fn_root_f32, "ns_root_f32");
        u32 pid = 0;
        spv_begin_fn(c, c->fn_root_f32, ft, c->t_f32, ns_type_f32, &p, 1, &pid);
        u32 uid = spv_op1(c, SPV_OP_BITCAST, c->t_u32, pid);
        u32 vidx = spv_op2(c, SPV_OP_SHIFT_RIGHT_LOGICAL, c->t_u32, uid, spv_cu(c, 2u));
        u32 lane = spv_op2(c, SPV_OP_BITWISE_AND, c->t_u32, uid, spv_cu(c, 3u));
        u32 ptr = spv_ac2(c, spv_t_ptr(c, SPV_SC_UNIFORM, c->t_vec[4]), c->v_root, spv_ci(c, 0), vidx);
        u32 v4 = spv_load(c, c->t_vec[4], ptr);
        u32 val = spv_op2(c, SPV_OP_VECTOR_EXTRACT_DYNAMIC, c->t_f32, v4, lane);
        spv_emit_op(&c->fn_body, SPV_OP_RETURN_VALUE, 2);
        spv_buf_push(&c->fn_body, val);
        c->terminated = true;
        spv_end_fn(c);
    }
    if (e->compute_use & NS_SHADER_USE_FP4_ENCODE) {
        u32 p = c->t_f32;
        u32 ft = spv_t_fn(c, c->t_u32, &p, 1);
        c->fn_fp4_encode = spv_id(c);
        spv_name_c(c, c->fn_fp4_encode, "ns_fp4_encode");
        u32 pid = 0;
        spv_begin_fn(c, c->fn_fp4_encode, ft, c->t_u32, ns_type_u32, &p, 1, &pid);
        u32 bits = spv_op1(c, SPV_OP_BITCAST, c->t_u32, pid);
        u32 mag = spv_op2(c, SPV_OP_BITWISE_AND, c->t_u32, bits, spv_cu(c, NS_FP4_F32_ABS_MASK));
        u32 is_nan = spv_op2(c, SPV_OP_U_GREATER_THAN, c->t_bool, mag, spv_cu(c, NS_FP4_F32_INFINITY));
        u32 t_lbl = spv_id(c), m_lbl = spv_id(c);
        spv_sel_merge(c, m_lbl);
        spv_branch_cond(c, is_nan, t_lbl, m_lbl);
        spv_label(c, t_lbl);
        spv_emit_op(&c->fn_body, SPV_OP_RETURN_VALUE, 2);
        spv_buf_push(&c->fn_body, spv_cu(c, 7u));
        c->terminated = true;
        spv_label(c, m_lbl);
        u32 code_ptr = spv_local_var(c, c->t_u32);
        u32 sign = spv_op2(c, SPV_OP_BITWISE_AND, c->t_u32,
                           spv_op2(c, SPV_OP_SHIFT_RIGHT_LOGICAL, c->t_u32, bits, spv_cu(c, 28u)), spv_cu(c, 8u));
        spv_store(c, code_ptr, sign);
        for (u32 i = 0; i < NS_FP4_MIDPOINT_COUNT; i++) {
            u32 cmp = spv_op2(c, (i & 1u) ? SPV_OP_U_GREATER_THAN_EQUAL : SPV_OP_U_GREATER_THAN,
                              c->t_bool, mag, spv_cu(c, ns_fp4_midpoint(i)));
            u32 inc_l = spv_id(c), end_l = spv_id(c);
            spv_sel_merge(c, end_l);
            spv_branch_cond(c, cmp, inc_l, end_l);
            spv_label(c, inc_l);
            u32 cur = spv_load(c, c->t_u32, code_ptr);
            spv_store(c, code_ptr, spv_op2(c, SPV_OP_I_ADD, c->t_u32, cur, spv_cu(c, 1u)));
            spv_branch(c, end_l);
            spv_label(c, end_l);
        }
        u32 res = spv_load(c, c->t_u32, code_ptr);
        spv_emit_op(&c->fn_body, SPV_OP_RETURN_VALUE, 2);
        spv_buf_push(&c->fn_body, res);
        c->terminated = true;
        spv_end_fn(c);
    }
    if (e->compute_use & (NS_SHADER_USE_FP4 | NS_SHADER_USE_FP4_DECODE)) {
        u32 p = c->t_u32;
        u32 ft = spv_t_fn(c, c->t_f32, &p, 1);
        c->fn_fp4_decode = spv_id(c);
        spv_name_c(c, c->fn_fp4_decode, "ns_fp4_decode");
        u32 pid = 0;
        spv_begin_fn(c, c->fn_fp4_decode, ft, c->t_f32, ns_type_f32, &p, 1, &pid);
        u32 sh = spv_op2(c, SPV_OP_I_MUL, c->t_u32,
                         spv_op2(c, SPV_OP_BITWISE_AND, c->t_u32, pid, spv_cu(c, 7u)), spv_cu(c, 4u));
        u32 units = spv_op2(c, SPV_OP_BITWISE_AND, c->t_u32,
                            spv_op2(c, SPV_OP_SHIFT_RIGHT_LOGICAL, c->t_u32, spv_cu(c, NS_FP4_HALF_UNITS), sh),
                            spv_cu(c, 15u));
        u32 mag = spv_op2(c, SPV_OP_F_MUL, c->t_f32, spv_op1(c, SPV_OP_CONVERT_U_TO_F, c->t_f32, units), spv_cf(c, 0.5f));
        u32 sbit = spv_op2(c, SPV_OP_SHIFT_LEFT_LOGICAL, c->t_u32,
                           spv_op2(c, SPV_OP_BITWISE_AND, c->t_u32, pid, spv_cu(c, 8u)), spv_cu(c, 28u));
        u32 out = spv_op1(c, SPV_OP_BITCAST, c->t_f32,
                          spv_op2(c, SPV_OP_BITWISE_OR, c->t_u32, spv_op1(c, SPV_OP_BITCAST, c->t_u32, mag), sbit));
        spv_emit_op(&c->fn_body, SPV_OP_RETURN_VALUE, 2);
        spv_buf_push(&c->fn_body, out);
        c->terminated = true;
        spv_end_fn(c);
    }
    if (e->compute_use & NS_SHADER_USE_F16) {
        u32 ps[2] = {c->t_u32, c->t_i32};
        u32 ft = spv_t_fn(c, c->t_f32, ps, 2);
        c->fn_decode_f16 = spv_id(c);
        spv_name_c(c, c->fn_decode_f16, "ns_decode_f16");
        u32 pids[2] = {0, 0};
        spv_begin_fn(c, c->fn_decode_f16, ft, c->t_f32, ns_type_f32, ps, 2, pids);
        u32 word = pids[0], lane = pids[1];
        u32 sh = spv_op1(c, SPV_OP_BITCAST, c->t_u32, spv_op2(c, SPV_OP_I_MUL, c->t_i32, lane, spv_ci(c, 16)));
        u32 bits = spv_op2(c, SPV_OP_SHIFT_RIGHT_LOGICAL, c->t_u32, word, sh);
        u32 exp_zero = spv_op2(c, SPV_OP_I_EQUAL, c->t_bool,
                               spv_op2(c, SPV_OP_BITWISE_AND, c->t_u32, bits, spv_cu(c, 31744u)), spv_cu(c, 0u));
        u32 sub_l = spv_id(c), m_l = spv_id(c);
        spv_sel_merge(c, m_l);
        spv_branch_cond(c, exp_zero, sub_l, m_l);
        spv_label(c, sub_l);
        u32 mant = spv_op1(c, SPV_OP_CONVERT_U_TO_F, c->t_f32,
                           spv_op2(c, SPV_OP_BITWISE_AND, c->t_u32, bits, spv_cu(c, 1023u)));
        u32 mag = spv_op2(c, SPV_OP_F_MUL, c->t_f32, mant, spv_cf(c, 5.9604644775390625e-8f));
        u32 sgn = spv_op2(c, SPV_OP_SHIFT_LEFT_LOGICAL, c->t_u32,
                          spv_op2(c, SPV_OP_BITWISE_AND, c->t_u32, bits, spv_cu(c, 32768u)), spv_cu(c, 16u));
        u32 sub_out = spv_op1(c, SPV_OP_BITCAST, c->t_f32,
                              spv_op2(c, SPV_OP_BITWISE_OR, c->t_u32, spv_op1(c, SPV_OP_BITCAST, c->t_u32, mag), sgn));
        spv_emit_op(&c->fn_body, SPV_OP_RETURN_VALUE, 2);
        spv_buf_push(&c->fn_body, sub_out);
        c->terminated = true;
        spv_label(c, m_l);
        u32 v2 = spv_glsl1(c, SPV_GLSL_UNPACK_HALF2X16, c->t_vec[2], word);
        u32 res = spv_op2(c, SPV_OP_VECTOR_EXTRACT_DYNAMIC, c->t_f32, v2, lane);
        spv_emit_op(&c->fn_body, SPV_OP_RETURN_VALUE, 2);
        spv_buf_push(&c->fn_body, res);
        c->terminated = true;
        spv_end_fn(c);
    }
    if (e->compute_use & NS_SHADER_USE_BF16) {
        u32 ps[2] = {c->t_u32, c->t_i32};
        u32 ft = spv_t_fn(c, c->t_f32, ps, 2);
        c->fn_decode_bf16 = spv_id(c);
        spv_name_c(c, c->fn_decode_bf16, "ns_decode_bf16");
        u32 pids[2] = {0, 0};
        spv_begin_fn(c, c->fn_decode_bf16, ft, c->t_f32, ns_type_f32, ps, 2, pids);
        u32 sh = spv_op1(c, SPV_OP_BITCAST, c->t_u32, spv_op2(c, SPV_OP_I_MUL, c->t_i32, pids[1], spv_ci(c, 16)));
        u32 hi = spv_op2(c, SPV_OP_SHIFT_LEFT_LOGICAL, c->t_u32,
                         spv_op2(c, SPV_OP_SHIFT_RIGHT_LOGICAL, c->t_u32, pids[0], sh), spv_cu(c, 16u));
        u32 out = spv_op1(c, SPV_OP_BITCAST, c->t_f32, hi);
        spv_emit_op(&c->fn_body, SPV_OP_RETURN_VALUE, 2);
        spv_buf_push(&c->fn_body, out);
        c->terminated = true;
        spv_end_fn(c);
    }
}

// ---- Forward declarations ---------------------------------------------------
static ns_return_void spv_emit_expr(spv_ctx *c, i32 i, spv_val *out);
static ns_return_void spv_emit_stmt(spv_ctx *c, i32 i);

static u32 spv_eval_rval(spv_ctx *c, i32 i, ns_type *out_t, u32 *out_tid, ns_return_void *err) {
    spv_val v = {0};
    ns_return_void r = spv_emit_expr(c, i, &v);
    if (ns_return_is_error(r)) {
        *err = r;
        return 0;
    }
    if (out_t) *out_t = v.t;
    if (out_tid) *out_tid = v.tid;
    return spv_read(c, v);
}

static u32 spv_call1(spv_ctx *c, u32 fn_id, u32 ret_tid, u32 a0) {
    u32 r = spv_id(c);
    spv_emit_op(&c->fn_body, SPV_OP_FUNCTION_CALL, 5);
    spv_buf_push(&c->fn_body, ret_tid);
    spv_buf_push(&c->fn_body, r);
    spv_buf_push(&c->fn_body, fn_id);
    spv_buf_push(&c->fn_body, a0);
    return r;
}

static u32 spv_call2(spv_ctx *c, u32 fn_id, u32 ret_tid, u32 a0, u32 a1) {
    u32 r = spv_id(c);
    spv_emit_op(&c->fn_body, SPV_OP_FUNCTION_CALL, 6);
    spv_buf_push(&c->fn_body, ret_tid);
    spv_buf_push(&c->fn_body, r);
    spv_buf_push(&c->fn_body, fn_id);
    spv_buf_push(&c->fn_body, a0);
    spv_buf_push(&c->fn_body, a1);
    return r;
}

static u32 spv_shadow_cmp(spv_ctx *c, u32 coord, u32 layer, ns_bool is_array) {
    u32 x = spv_extract(c, c->t_f32, coord, 0u);
    u32 y = spv_extract(c, c->t_f32, coord, 1u);
    u32 z = spv_extract(c, c->t_f32, coord, 2u);
    u32 c0 = spv_cf(c, 0.0f), c1 = spv_cf(c, 1.0f);
    u32 in_b = spv_op2(c, SPV_OP_LOGICAL_AND, c->t_bool,
                       spv_op2(c, SPV_OP_LOGICAL_AND, c->t_bool,
                               spv_op2(c, SPV_OP_F_ORD_GREATER_THAN, c->t_bool, x, c0),
                               spv_op2(c, SPV_OP_F_ORD_LESS_THAN, c->t_bool, x, c1)),
                       spv_op2(c, SPV_OP_LOGICAL_AND, c->t_bool,
                               spv_op2(c, SPV_OP_F_ORD_GREATER_THAN, c->t_bool, y, c0),
                               spv_op2(c, SPV_OP_F_ORD_LESS_THAN, c->t_bool, y, c1)));
    in_b = spv_op2(c, SPV_OP_LOGICAL_AND, c->t_bool, in_b,
                   spv_op2(c, SPV_OP_LOGICAL_AND, c->t_bool,
                           spv_op2(c, SPV_OP_F_ORD_GREATER_THAN, c->t_bool, z, c0),
                           spv_op2(c, SPV_OP_F_ORD_LESS_THAN, c->t_bool, z, c1)));
    u32 img_t = spv_t_img(c, 1, is_array ? 1u : 0u, 1, SPV_IMG_FMT_UNKNOWN);
    u32 si_t = spv_t_sampled_img(c, img_t);
    u32 si = spv_load(c, si_t, c->v_shadow_map);
    u32 uv = 0;
    if (is_array) {
        c->need_image_query = true;
        u32 img = spv_op1(c, SPV_OP_IMAGE, img_t, si);
        u32 sz3 = spv_op2(c, SPV_OP_IMAGE_QUERY_SIZE_LOD, c->t_ivec[3], img, spv_ci(c, 0));
        u32 layers = spv_extract(c, c->t_i32, sz3, 2u);
        u32 max_l = spv_glsl2(c, SPV_GLSL_SMAX, c->t_i32, spv_op2(c, SPV_OP_I_SUB, c->t_i32, layers, spv_ci(c, 1)), spv_ci(c, 0));
        u32 idx = spv_glsl3(c, SPV_GLSL_SCLAMP, c->t_i32, layer, spv_ci(c, 0), max_l);
        u32 fidx = spv_op1(c, SPV_OP_CONVERT_S_TO_F, c->t_f32, idx);
        u32 es[3] = {x, y, fidx};
        uv = spv_construct(c, c->t_vec[3], es, 3);
    } else {
        u32 es[2] = {x, y};
        uv = spv_construct(c, c->t_vec[2], es, 2);
    }
    u32 res_ptr = spv_local_var(c, c->t_f32);
    u32 then_l = spv_id(c), else_l = spv_id(c), merge_l = spv_id(c);
    spv_sel_merge(c, merge_l);
    spv_branch_cond(c, in_b, then_l, else_l);
    spv_label(c, then_l);
    u32 r = spv_id(c);
    spv_emit_op(&c->fn_body, SPV_OP_IMAGE_SAMPLE_DREF_EXPLICIT, 8);
    spv_buf_push(&c->fn_body, c->t_f32);
    spv_buf_push(&c->fn_body, r);
    spv_buf_push(&c->fn_body, si);
    spv_buf_push(&c->fn_body, uv);
    spv_buf_push(&c->fn_body, z);
    spv_buf_push(&c->fn_body, SPV_IMG_OP_LOD);
    spv_buf_push(&c->fn_body, c0);
    spv_store(c, res_ptr, r);
    spv_branch(c, merge_l);
    spv_label(c, else_l);
    spv_store(c, res_ptr, c1);
    spv_branch(c, merge_l);
    spv_label(c, merge_l);
    return spv_load(c, c->t_f32, res_ptr);
}

static u32 spv_sample_img(spv_ctx *c, u32 var_id, ns_bool is_array, u32 coord, u32 lod, ns_bool has_lod) {
    u32 img_t = spv_t_img(c, 0, is_array ? 1u : 0u, 1, SPV_IMG_FMT_UNKNOWN);
    u32 si_t = spv_t_sampled_img(c, img_t);
    u32 si = spv_load(c, si_t, var_id);
    if (!has_lod && c->exec_model == SPV_EXEC_FRAGMENT) {
        return spv_op2(c, SPV_OP_IMAGE_SAMPLE_IMPLICIT_LOD, c->t_vec[4], si, coord);
    }
    u32 lod_id = has_lod ? lod : spv_cf(c, 0.0f);
    u32 r = spv_id(c);
    spv_emit_op(&c->fn_body, SPV_OP_IMAGE_SAMPLE_EXPLICIT_LOD, 7);
    spv_buf_push(&c->fn_body, c->t_vec[4]);
    spv_buf_push(&c->fn_body, r);
    spv_buf_push(&c->fn_body, si);
    spv_buf_push(&c->fn_body, coord);
    spv_buf_push(&c->fn_body, SPV_IMG_OP_LOD);
    spv_buf_push(&c->fn_body, lod_id);
    return r;
}

static u32 spv_sample_grad(spv_ctx *c, u32 var_id, u32 coord, u32 dx, u32 dy) {
    u32 img_t = spv_t_img(c, 0, 0, 1, SPV_IMG_FMT_UNKNOWN);
    u32 si_t = spv_t_sampled_img(c, img_t);
    u32 si = spv_load(c, si_t, var_id);
    u32 r = spv_id(c);
    spv_emit_op(&c->fn_body, SPV_OP_IMAGE_SAMPLE_EXPLICIT_LOD, 8);
    spv_buf_push(&c->fn_body, c->t_vec[4]);
    spv_buf_push(&c->fn_body, r);
    spv_buf_push(&c->fn_body, si);
    spv_buf_push(&c->fn_body, coord);
    spv_buf_push(&c->fn_body, SPV_IMG_OP_GRAD);
    spv_buf_push(&c->fn_body, dx);
    spv_buf_push(&c->fn_body, dy);
    return r;
}

static u32 spv_storage_elem_ptr(spv_ctx *c, i32 slot, u32 idx_id) {
    u32 var = spv_storage_var(c, slot);
    return spv_ac2(c, spv_t_ptr(c, SPV_SC_STORAGE_BUFFER, c->t_i32), var, spv_ci(c, 0), idx_id);
}

static ns_return_void spv_emit_builtin_call(spv_ctx *c, ns_ast_t *n, ns_str name,
                                            const ns_shader_builtin *b, spv_val *out) {
    ns_shader_emit *e = c->e;
    ns_code_loc loc = ns_shader_loc(e, n);
    ns_return_void err = ns_return_ok_void;
    i32 a0 = n->next;
    i32 a1 = n->call_expr.arg_count > 1 ? e->ctx->nodes[a0].next : 0;
    i32 a2 = n->call_expr.arg_count > 2 ? e->ctx->nodes[a1].next : 0;

    if (ns_str_equals_STR(name, "shader_discard")) {
        spv_emit_op(&c->fn_body, SPV_OP_KILL, 1);
        c->terminated = true;
        *out = spv_rval(0, ns_type_void, c->t_void);
        return ns_return_ok_void;
    }
    if (ns_str_equals_STR(name, "shader_workgroup_barrier")) {
        spv_emit_op(&c->fn_body, SPV_OP_CONTROL_BARRIER, 4);
        spv_buf_push(&c->fn_body, spv_cu(c, SPV_SCOPE_WORKGROUP));
        spv_buf_push(&c->fn_body, spv_cu(c, SPV_SCOPE_WORKGROUP));
        spv_buf_push(&c->fn_body, spv_cu(c, SPV_SEM_ACQUIRE_RELEASE | SPV_SEM_WORKGROUP_MEMORY));
        *out = spv_rval(0, ns_type_void, c->t_void);
        return ns_return_ok_void;
    }
    if (ns_str_starts_with(name, ns_str_cstr("shader_global_id_")) ||
        ns_str_starts_with(name, ns_str_cstr("shader_local_id_")) ||
        ns_str_starts_with(name, ns_str_cstr("shader_workgroup_id_"))) {
        u32 var = ns_str_starts_with(name, ns_str_cstr("shader_global_id_")) ? c->v_global_id :
                  ns_str_starts_with(name, ns_str_cstr("shader_local_id_"))  ? c->v_local_id  : c->v_workgroup_id;
        char axis = (char)name.data[name.len - 1];
        u32 comp = axis == 'y' ? 1u : axis == 'z' ? 2u : 0u;
        u32 v3 = spv_load(c, c->t_uvec[3], var);
        u32 uc = spv_extract(c, c->t_u32, v3, comp);
        *out = spv_rval(spv_op1(c, SPV_OP_BITCAST, c->t_i32, uc), ns_type_i32, c->t_i32);
        return ns_return_ok_void;
    }
    if (ns_str_equals_STR(name, "shader_vertex_id")) {
        *out = spv_rval(spv_load(c, c->t_i32, c->v_vertex_id), ns_type_i32, c->t_i32);
        return ns_return_ok_void;
    }
    if (ns_str_equals_STR(name, "shader_instance_id")) {
        *out = spv_rval(spv_load(c, c->t_i32, c->v_instance_id), ns_type_i32, c->t_i32);
        return ns_return_ok_void;
    }
    if (ns_str_equals_STR(name, "shader_root_f32")) {
        u32 it = 0;
        u32 iv = spv_eval_rval(c, a0, ns_null, &it, &err);
        if (ns_return_is_error(err)) return err;
        iv = spv_cast_val(c, iv, it, c->t_i32);
        *out = spv_rval(spv_call1(c, c->fn_root_f32, c->t_f32, iv), ns_type_f32, c->t_f32);
        return ns_return_ok_void;
    }
    if (ns_str_equals_STR(name, "shader_shared_f32") || ns_str_equals_STR(name, "shader_shared_store_f32")) {
        u32 it = 0;
        u32 iv = spv_eval_rval(c, a0, ns_null, &it, &err);
        if (ns_return_is_error(err)) return err;
        iv = spv_cast_val(c, iv, it, c->t_i32);
        u32 ptr = spv_ac1(c, spv_t_ptr(c, SPV_SC_WORKGROUP, c->t_f32), c->v_shared, iv);
        if (ns_str_equals_STR(name, "shader_shared_store_f32")) {
            u32 vt = 0;
            u32 vv = spv_eval_rval(c, a1, ns_null, &vt, &err);
            if (ns_return_is_error(err)) return err;
            spv_store(c, ptr, spv_cast_val(c, vv, vt, c->t_f32));
            *out = spv_rval(0, ns_type_void, c->t_void);
        } else {
            *out = spv_rval(spv_load(c, c->t_f32, ptr), ns_type_f32, c->t_f32);
        }
        return ns_return_ok_void;
    }
    if (ns_str_equals_STR(name, "fp4_bits") || ns_str_equals_STR(name, "fp4_from_bits")) {
        u32 vt = 0;
        u32 vv = spv_eval_rval(c, a0, ns_null, &vt, &err);
        if (ns_return_is_error(err)) return err;
        u32 uv = spv_op2(c, SPV_OP_BITWISE_AND, c->t_u32, spv_cast_val(c, vv, vt, c->t_u32), spv_cu(c, 15u));
        *out = spv_rval(uv, ns_str_equals_STR(name, "fp4_bits") ? ns_type_u8 : ns_type_fp4, c->t_u32);
        return ns_return_ok_void;
    }
    if (ns_shader_packed_use(name)) {
        i32 slot = 0;
        ns_shader_try(ns_shader_storage_buffer_index(e, a0, &slot, loc));
        u32 it = 0;
        u32 iv = spv_eval_rval(c, a1, ns_null, &it, &err);
        if (ns_return_is_error(err)) return err;
        iv = spv_cast_val(c, iv, it, c->t_i32);
        if (ns_str_equals_STR(name, "shader_buffer_fp4")) {
            u32 widx = spv_op2(c, SPV_OP_S_DIV, c->t_i32, iv, spv_ci(c, 8));
            u32 ptr = spv_storage_elem_ptr(c, slot, widx);
            u32 raw = spv_op1(c, SPV_OP_BITCAST, c->t_u32, spv_load(c, c->t_i32, ptr));
            u32 sh = spv_op1(c, SPV_OP_BITCAST, c->t_u32,
                             spv_op2(c, SPV_OP_I_MUL, c->t_i32,
                                     spv_op2(c, SPV_OP_BITWISE_AND, c->t_i32, iv, spv_ci(c, 7)), spv_ci(c, 4)));
            u32 nib = spv_op2(c, SPV_OP_BITWISE_AND, c->t_u32,
                              spv_op2(c, SPV_OP_SHIFT_RIGHT_LOGICAL, c->t_u32, raw, sh), spv_cu(c, 15u));
            *out = spv_rval(spv_call1(c, c->fn_fp4_decode, c->t_f32, nib), ns_type_f32, c->t_f32);
        } else {
            u32 widx = spv_op2(c, SPV_OP_S_DIV, c->t_i32, iv, spv_ci(c, 2));
            u32 ptr = spv_storage_elem_ptr(c, slot, widx);
            u32 raw = spv_op1(c, SPV_OP_BITCAST, c->t_u32, spv_load(c, c->t_i32, ptr));
            u32 lane = spv_op2(c, SPV_OP_BITWISE_AND, c->t_i32, iv, spv_ci(c, 1));
            u32 fn_id = ns_str_equals_STR(name, "shader_buffer_f16") ? c->fn_decode_f16 : c->fn_decode_bf16;
            *out = spv_rval(spv_call2(c, fn_id, c->t_f32, raw, lane), ns_type_f32, c->t_f32);
        }
        return ns_return_ok_void;
    }
    if (ns_str_equals_STR(name, "shader_buffer_i32") || ns_str_equals_STR(name, "shader_buffer_f32") ||
        ns_str_equals_STR(name, "kernel_buffer_store_i32") || ns_str_equals_STR(name, "kernel_buffer_store_f32") ||
        ns_str_equals_STR(name, "shader_buffer_atomic_add_i32")) {
        i32 slot = 0;
        ns_shader_try(ns_shader_storage_buffer_index(e, a0, &slot, loc));
        u32 it = 0;
        u32 iv = spv_eval_rval(c, a1, ns_null, &it, &err);
        if (ns_return_is_error(err)) return err;
        iv = spv_cast_val(c, iv, it, c->t_i32);
        u32 ptr = spv_storage_elem_ptr(c, slot, iv);
        if (ns_str_equals_STR(name, "shader_buffer_i32")) {
            *out = spv_rval(spv_load(c, c->t_i32, ptr), ns_type_i32, c->t_i32);
        } else if (ns_str_equals_STR(name, "shader_buffer_f32")) {
            u32 bits = spv_load(c, c->t_i32, ptr);
            *out = spv_rval(spv_op1(c, SPV_OP_BITCAST, c->t_f32, bits), ns_type_f32, c->t_f32);
        } else if (ns_str_equals_STR(name, "shader_buffer_atomic_add_i32")) {
            u32 vt = 0;
            u32 vv = spv_eval_rval(c, a2, ns_null, &vt, &err);
            if (ns_return_is_error(err)) return err;
            vv = spv_cast_val(c, vv, vt, c->t_i32);
            u32 r = spv_id(c);
            spv_emit_op(&c->fn_body, SPV_OP_ATOMIC_I_ADD, 7);
            spv_buf_push(&c->fn_body, c->t_i32);
            spv_buf_push(&c->fn_body, r);
            spv_buf_push(&c->fn_body, ptr);
            spv_buf_push(&c->fn_body, spv_cu(c, SPV_SCOPE_DEVICE));
            spv_buf_push(&c->fn_body, spv_cu(c, SPV_SEM_NONE));
            spv_buf_push(&c->fn_body, vv);
            *out = spv_rval(r, ns_type_i32, c->t_i32);
        } else {
            u32 vt = 0;
            u32 vv = spv_eval_rval(c, a2, ns_null, &vt, &err);
            if (ns_return_is_error(err)) return err;
            if (ns_str_equals_STR(name, "kernel_buffer_store_f32")) {
                vv = spv_op1(c, SPV_OP_BITCAST, c->t_i32, spv_cast_val(c, vv, vt, c->t_f32));
            } else {
                vv = spv_cast_val(c, vv, vt, c->t_i32);
            }
            spv_store(c, ptr, vv);
            *out = spv_rval(0, ns_type_void, c->t_void);
        }
        return ns_return_ok_void;
    }
    if (ns_str_equals_STR(name, "shader_read_texture") ||
        ns_str_equals_STR(name, "shader_read_texture_width") ||
        ns_str_equals_STR(name, "shader_read_texture_height")) {
        u32 img_t = spv_t_img(c, 0, 0, 1, SPV_IMG_FMT_UNKNOWN);
        u32 si_t = spv_t_sampled_img(c, img_t);
        u32 si = spv_load(c, si_t, c->v_read_tex);
        u32 img = spv_op1(c, SPV_OP_IMAGE, img_t, si);
        if (ns_str_equals_STR(name, "shader_read_texture")) {
            u32 xt = 0, yt = 0;
            u32 xv = spv_eval_rval(c, a0, ns_null, &xt, &err);
            if (ns_return_is_error(err)) return err;
            u32 yv = spv_eval_rval(c, a1, ns_null, &yt, &err);
            if (ns_return_is_error(err)) return err;
            u32 es[2] = {spv_cast_val(c, xv, xt, c->t_i32), spv_cast_val(c, yv, yt, c->t_i32)};
            u32 coord = spv_construct(c, c->t_ivec[2], es, 2);
            u32 r = spv_id(c);
            spv_emit_op(&c->fn_body, SPV_OP_IMAGE_FETCH, 7);
            spv_buf_push(&c->fn_body, c->t_vec[4]);
            spv_buf_push(&c->fn_body, r);
            spv_buf_push(&c->fn_body, img);
            spv_buf_push(&c->fn_body, coord);
            spv_buf_push(&c->fn_body, SPV_IMG_OP_LOD);
            spv_buf_push(&c->fn_body, spv_ci(c, 0));
            *out = spv_rval(r, ns_simd_type_for_dim(e->vm, 4), c->t_vec[4]);
        } else {
            c->need_image_query = true;
            u32 sz = spv_op2(c, SPV_OP_IMAGE_QUERY_SIZE_LOD, c->t_ivec[2], img, spv_ci(c, 0));
            u32 dim = spv_extract(c, c->t_i32, sz, ns_str_equals_STR(name, "shader_read_texture_width") ? 0u : 1u);
            *out = spv_rval(dim, ns_type_i32, c->t_i32);
        }
        return ns_return_ok_void;
    }
    if (ns_str_equals_STR(name, "shader_write_texture") || ns_str_equals_STR(name, "shader_write_texture_secondary")) {
        ns_bool sec = ns_str_equals_STR(name, "shader_write_texture_secondary");
        u32 img_t = spv_t_img(c, 0, 0, 2, sec ? SPV_IMG_FMT_RGBA8 : SPV_IMG_FMT_R11F_G11F_B10F);
        u32 img = spv_load(c, img_t, sec ? c->v_write_tex2 : c->v_write_tex);
        u32 xt = 0, yt = 0, ct = 0;
        u32 xv = spv_eval_rval(c, a0, ns_null, &xt, &err);
        if (ns_return_is_error(err)) return err;
        u32 yv = spv_eval_rval(c, a1, ns_null, &yt, &err);
        if (ns_return_is_error(err)) return err;
        u32 cv = spv_eval_rval(c, a2, ns_null, &ct, &err);
        if (ns_return_is_error(err)) return err;
        u32 es[2] = {spv_cast_val(c, xv, xt, c->t_i32), spv_cast_val(c, yv, yt, c->t_i32)};
        u32 coord = spv_construct(c, c->t_ivec[2], es, 2);
        spv_emit_op(&c->fn_body, SPV_OP_IMAGE_WRITE, 4);
        spv_buf_push(&c->fn_body, img);
        spv_buf_push(&c->fn_body, coord);
        spv_buf_push(&c->fn_body, spv_cast_val(c, cv, ct, c->t_vec[4]));
        *out = spv_rval(0, ns_type_void, c->t_void);
        return ns_return_ok_void;
    }
    if (ns_str_equals_STR(name, "shader_scene_selected") ||
        ns_str_equals_STR(name, "shader_scene_textured") ||
        ns_str_equals_STR(name, "shader_scene_receives_shadow")) {
        u32 lane = ns_str_equals_STR(name, "shader_scene_selected") ? 0u :
                   ns_str_equals_STR(name, "shader_scene_textured") ? 1u : 2u;
        u32 ptr = spv_ac2(c, spv_t_ptr(c, SPV_SC_UNIFORM, c->t_f32), c->v_uniforms, spv_ci(c, 3), spv_cu(c, lane));
        *out = spv_rval(spv_load(c, c->t_f32, ptr), ns_type_f32, c->t_f32);
        return ns_return_ok_void;
    }
    if (ns_str_equals_STR(name, "shader_transform_position") ||
        ns_str_equals_STR(name, "shader_transform_normal") ||
        ns_str_equals_STR(name, "shader_shadow_clip_position")) {
        u32 vt = 0;
        u32 vv = spv_eval_rval(c, a0, ns_null, &vt, &err);
        if (ns_return_is_error(err)) return err;
        ns_bool is_nrm = ns_str_equals_STR(name, "shader_transform_normal");
        u32 es[4] = {spv_extract(c, c->t_f32, vv, 0u), spv_extract(c, c->t_f32, vv, 1u),
                     spv_extract(c, c->t_f32, vv, 2u), spv_cf(c, is_nrm ? 0.0f : 1.0f)};
        u32 v4 = spv_construct(c, c->t_vec[4], es, 4);
        u32 mp = spv_ac1(c, spv_t_ptr(c, SPV_SC_UNIFORM, c->t_mat4), c->v_uniforms, spv_ci(c, 0));
        u32 mv = spv_op2(c, SPV_OP_MATRIX_TIMES_VECTOR, c->t_vec[4], spv_load(c, c->t_mat4, mp), v4);
        if (is_nrm) {
            i32 sw[3] = {0, 1, 2};
            u32 v3 = spv_shuffle(c, c->t_vec[3], mv, mv, sw, 3);
            *out = spv_rval(spv_glsl1(c, SPV_GLSL_NORMALIZE, c->t_vec[3], v3), ns_simd_type_for_dim(e->vm, 3), c->t_vec[3]);
        } else {
            i32 m_idx = ns_str_equals_STR(name, "shader_shadow_clip_position") ? 2 : 1;
            u32 vp = spv_ac1(c, spv_t_ptr(c, SPV_SC_UNIFORM, c->t_mat4), c->v_uniforms, spv_ci(c, m_idx));
            u32 clip = spv_op2(c, SPV_OP_MATRIX_TIMES_VECTOR, c->t_vec[4], spv_load(c, c->t_mat4, vp), mv);
            *out = spv_rval(clip, ns_simd_type_for_dim(e->vm, 4), c->t_vec[4]);
        }
        return ns_return_ok_void;
    }
    if (ns_str_equals_STR(name, "shader_texture_size")) {
        c->need_image_query = true;
        u32 img_t = spv_t_img(c, 0, e->uses_texture_map_array ? 1u : 0u, 1, SPV_IMG_FMT_UNKNOWN);
        u32 si = spv_load(c, spv_t_sampled_img(c, img_t), c->v_texture_map);
        u32 img = spv_op1(c, SPV_OP_IMAGE, img_t, si);
        u32 sz = spv_op2(c, SPV_OP_IMAGE_QUERY_SIZE_LOD, c->t_ivec[2], img, spv_ci(c, 0));
        *out = spv_rval(spv_op1(c, SPV_OP_CONVERT_S_TO_F, c->t_vec[2], sz), ns_simd_type_for_dim(e->vm, 2), c->t_vec[2]);
        return ns_return_ok_void;
    }
    if (ns_str_equals_STR(name, "shader_sample_texture") || ns_str_equals_STR(name, "shader_sample_mask")) {
        u32 vt = 0;
        u32 uv = spv_eval_rval(c, a0, ns_null, &vt, &err);
        if (ns_return_is_error(err)) return err;
        u32 var = ns_str_equals_STR(name, "shader_sample_mask") ? c->v_mask_map : c->v_texture_map;
        *out = spv_rval(spv_sample_img(c, var, false, uv, 0, false), ns_simd_type_for_dim(e->vm, 4), c->t_vec[4]);
        return ns_return_ok_void;
    }
    if (ns_str_equals_STR(name, "shader_sample_texture_lod") || ns_str_equals_STR(name, "shader_sample_mask_lod")) {
        u32 uvt = 0, lt = 0;
        u32 uv = spv_eval_rval(c, a0, ns_null, &uvt, &err);
        if (ns_return_is_error(err)) return err;
        u32 lv = spv_eval_rval(c, a1, ns_null, &lt, &err);
        if (ns_return_is_error(err)) return err;
        u32 var = ns_str_equals_STR(name, "shader_sample_mask_lod") ? c->v_mask_map : c->v_texture_map;
        *out = spv_rval(spv_sample_img(c, var, false, uv, spv_cast_val(c, lv, lt, c->t_f32), true),
                        ns_simd_type_for_dim(e->vm, 4), c->t_vec[4]);
        return ns_return_ok_void;
    }
    if (ns_str_equals_STR(name, "shader_sample_texture_grad") || ns_str_equals_STR(name, "shader_sample_mask_grad")) {
        u32 uv = spv_eval_rval(c, a0, ns_null, ns_null, &err);
        if (ns_return_is_error(err)) return err;
        u32 dx = spv_eval_rval(c, a1, ns_null, ns_null, &err);
        if (ns_return_is_error(err)) return err;
        u32 dy = spv_eval_rval(c, a2, ns_null, ns_null, &err);
        if (ns_return_is_error(err)) return err;
        u32 var = ns_str_equals_STR(name, "shader_sample_mask_grad") ? c->v_mask_map : c->v_texture_map;
        *out = spv_rval(spv_sample_grad(c, var, uv, dx, dy), ns_simd_type_for_dim(e->vm, 4), c->t_vec[4]);
        return ns_return_ok_void;
    }
    if (ns_str_equals_STR(name, "shader_sample_texture_nearest")) {
        c->need_image_query = true;
        u32 uv = spv_eval_rval(c, a0, ns_null, ns_null, &err);
        if (ns_return_is_error(err)) return err;
        u32 img_t = spv_t_img(c, 0, 0, 1, SPV_IMG_FMT_UNKNOWN);
        u32 si = spv_load(c, spv_t_sampled_img(c, img_t), c->v_texture_map);
        u32 img = spv_op1(c, SPV_OP_IMAGE, img_t, si);
        u32 sz = spv_op2(c, SPV_OP_IMAGE_QUERY_SIZE_LOD, c->t_ivec[2], img, spv_ci(c, 0));
        u32 fsz = spv_op1(c, SPV_OP_CONVERT_S_TO_F, c->t_vec[2], sz);
        u32 z2_es[2] = {spv_cf(c, 0.0f), spv_cf(c, 0.0f)};
        u32 o2_es[2] = {spv_cf(c, 1.0f), spv_cf(c, 1.0f)};
        u32 cl = spv_glsl3(c, SPV_GLSL_FCLAMP, c->t_vec[2], uv,
                           spv_construct(c, c->t_vec[2], z2_es, 2), spv_construct(c, c->t_vec[2], o2_es, 2));
        u32 texel = spv_op1(c, SPV_OP_CONVERT_F_TO_S, c->t_ivec[2], spv_op2(c, SPV_OP_F_MUL, c->t_vec[2], cl, fsz));
        u32 i1_es[2] = {spv_ci(c, 1), spv_ci(c, 1)};
        u32 max_p = spv_op2(c, SPV_OP_I_SUB, c->t_ivec[2], sz, spv_construct(c, c->t_ivec[2], i1_es, 2));
        u32 pix = spv_glsl2(c, SPV_GLSL_SMIN, c->t_ivec[2], texel, max_p);
        u32 r = spv_id(c);
        spv_emit_op(&c->fn_body, SPV_OP_IMAGE_FETCH, 7);
        spv_buf_push(&c->fn_body, c->t_vec[4]);
        spv_buf_push(&c->fn_body, r);
        spv_buf_push(&c->fn_body, img);
        spv_buf_push(&c->fn_body, pix);
        spv_buf_push(&c->fn_body, SPV_IMG_OP_LOD);
        spv_buf_push(&c->fn_body, spv_ci(c, 0));
        *out = spv_rval(r, ns_simd_type_for_dim(e->vm, 4), c->t_vec[4]);
        return ns_return_ok_void;
    }
    if (ns_str_equals_STR(name, "shader_fetch_texture_mip")) {
        c->need_image_query = true;
        u32 xv = spv_eval_rval(c, a0, ns_null, ns_null, &err);
        if (ns_return_is_error(err)) return err;
        u32 yv = spv_eval_rval(c, a1, ns_null, ns_null, &err);
        if (ns_return_is_error(err)) return err;
        u32 mv = spv_eval_rval(c, a2, ns_null, ns_null, &err);
        if (ns_return_is_error(err)) return err;
        u32 img_t = spv_t_img(c, 0, 0, 1, SPV_IMG_FMT_UNKNOWN);
        u32 si = spv_load(c, spv_t_sampled_img(c, img_t), c->v_texture_map);
        u32 img = spv_op1(c, SPV_OP_IMAGE, img_t, si);
        u32 lvls = spv_op1(c, SPV_OP_IMAGE_QUERY_LEVELS, c->t_i32, img);
        u32 max_m = spv_glsl2(c, SPV_GLSL_SMAX, c->t_i32, spv_op2(c, SPV_OP_I_SUB, c->t_i32, lvls, spv_ci(c, 1)), spv_ci(c, 0));
        u32 m = spv_glsl3(c, SPV_GLSL_SCLAMP, c->t_i32, mv, spv_ci(c, 0), max_m);
        u32 sz = spv_op2(c, SPV_OP_IMAGE_QUERY_SIZE_LOD, c->t_ivec[2], img, m);
        u32 i0_es[2] = {spv_ci(c, 0), spv_ci(c, 0)};
        u32 i1_es[2] = {spv_ci(c, 1), spv_ci(c, 1)};
        u32 xy_es[2] = {xv, yv};
        u32 pix = spv_glsl3(c, SPV_GLSL_SCLAMP, c->t_ivec[2], spv_construct(c, c->t_ivec[2], xy_es, 2),
                            spv_construct(c, c->t_ivec[2], i0_es, 2),
                            spv_op2(c, SPV_OP_I_SUB, c->t_ivec[2], sz, spv_construct(c, c->t_ivec[2], i1_es, 2)));
        u32 r = spv_id(c);
        spv_emit_op(&c->fn_body, SPV_OP_IMAGE_FETCH, 7);
        spv_buf_push(&c->fn_body, c->t_vec[4]);
        spv_buf_push(&c->fn_body, r);
        spv_buf_push(&c->fn_body, img);
        spv_buf_push(&c->fn_body, pix);
        spv_buf_push(&c->fn_body, SPV_IMG_OP_LOD);
        spv_buf_push(&c->fn_body, m);
        *out = spv_rval(r, ns_simd_type_for_dim(e->vm, 4), c->t_vec[4]);
        return ns_return_ok_void;
    }
    if (ns_str_equals_STR(name, "shader_sample_texture_array")) {
        c->need_image_query = true;
        u32 uv = spv_eval_rval(c, a0, ns_null, ns_null, &err);
        if (ns_return_is_error(err)) return err;
        u32 lv = spv_eval_rval(c, a1, ns_null, ns_null, &err);
        if (ns_return_is_error(err)) return err;
        u32 img_t = spv_t_img(c, 0, 1u, 1, SPV_IMG_FMT_UNKNOWN);
        u32 si = spv_load(c, spv_t_sampled_img(c, img_t), c->v_texture_map);
        u32 img = spv_op1(c, SPV_OP_IMAGE, img_t, si);
        u32 sz3 = spv_op2(c, SPV_OP_IMAGE_QUERY_SIZE_LOD, c->t_ivec[3], img, spv_ci(c, 0));
        u32 max_l = spv_glsl2(c, SPV_GLSL_SMAX, c->t_i32,
                              spv_op2(c, SPV_OP_I_SUB, c->t_i32, spv_extract(c, c->t_i32, sz3, 2u), spv_ci(c, 1)),
                              spv_ci(c, 0));
        u32 idx = spv_glsl3(c, SPV_GLSL_SCLAMP, c->t_i32, lv, spv_ci(c, 0), max_l);
        u32 es[3] = {spv_extract(c, c->t_f32, uv, 0u), spv_extract(c, c->t_f32, uv, 1u),
                     spv_op1(c, SPV_OP_CONVERT_S_TO_F, c->t_f32, idx)};
        u32 c3 = spv_construct(c, c->t_vec[3], es, 3);
        *out = spv_rval(spv_sample_img(c, c->v_texture_map, true, c3, 0, false), ns_simd_type_for_dim(e->vm, 4), c->t_vec[4]);
        return ns_return_ok_void;
    }
    if (ns_str_equals_STR(name, "shader_sample_shadow")) {
        u32 coord = spv_eval_rval(c, a0, ns_null, ns_null, &err);
        if (ns_return_is_error(err)) return err;
        *out = spv_rval(spv_shadow_cmp(c, coord, 0, false), ns_type_f32, c->t_f32);
        return ns_return_ok_void;
    }
    if (ns_str_equals_STR(name, "shader_sample_shadow_array")) {
        u32 coord = spv_eval_rval(c, a0, ns_null, ns_null, &err);
        if (ns_return_is_error(err)) return err;
        u32 layer = spv_eval_rval(c, a1, ns_null, ns_null, &err);
        if (ns_return_is_error(err)) return err;
        *out = spv_rval(spv_shadow_cmp(c, coord, layer, true), ns_type_f32, c->t_f32);
        return ns_return_ok_void;
    }

    // Standard math/packing builtins.
    i32 argc = n->call_expr.arg_count;
    u32 vals[4] = {0}, tids[4] = {0};
    ns_type ts[4] = {0};
    i32 cur = n->next;
    for (i32 k = 0; k < argc && k < 4; k++) {
        vals[k] = spv_eval_rval(c, cur, &ts[k], &tids[k], &err);
        if (ns_return_is_error(err)) return err;
        cur = e->ctx->nodes[cur].next;
    }
    ns_unused(b);
    if (ns_str_equals_STR(name, "f32_bits")) {
        *out = spv_rval(spv_op1(c, SPV_OP_BITCAST, c->t_u32, spv_cast_val(c, vals[0], tids[0], c->t_f32)), ns_type_u32, c->t_u32);
    } else if (ns_str_equals_STR(name, "f32_from_bits")) {
        *out = spv_rval(spv_op1(c, SPV_OP_BITCAST, c->t_f32, spv_cast_val(c, vals[0], tids[0], c->t_u32)), ns_type_f32, c->t_f32);
    } else if (ns_str_equals_STR(name, "pack_f16x2")) {
        *out = spv_rval(spv_glsl1(c, SPV_GLSL_PACK_HALF2X16, c->t_u32, vals[0]), ns_type_u32, c->t_u32);
    } else if (ns_str_equals_STR(name, "unpack_f16x2")) {
        *out = spv_rval(spv_glsl1(c, SPV_GLSL_UNPACK_HALF2X16, c->t_vec[2], spv_cast_val(c, vals[0], tids[0], c->t_u32)),
                        ns_simd_type_for_dim(e->vm, 2), c->t_vec[2]);
    } else if (ns_str_equals_STR(name, "dot")) {
        *out = spv_rval(spv_op2(c, SPV_OP_DOT, c->t_f32, vals[0], vals[1]), ns_type_f32, c->t_f32);
    } else if (ns_str_equals_STR(name, "length")) {
        *out = spv_rval(spv_glsl1(c, SPV_GLSL_LENGTH, c->t_f32, vals[0]), ns_type_f32, c->t_f32);
    } else if (ns_str_equals_STR(name, "distance")) {
        *out = spv_rval(spv_glsl2(c, SPV_GLSL_DISTANCE, c->t_f32, vals[0], vals[1]), ns_type_f32, c->t_f32);
    } else if (ns_str_equals_STR(name, "cross")) {
        *out = spv_rval(spv_glsl2(c, SPV_GLSL_CROSS, c->t_vec[3], vals[0], vals[1]), ts[0], c->t_vec[3]);
    } else if (ns_str_equals_STR(name, "normalize")) {
        *out = spv_rval(spv_glsl1(c, SPV_GLSL_NORMALIZE, tids[0], vals[0]), ts[0], tids[0]);
    } else if (ns_str_equals_STR(name, "ddx")) {
        *out = spv_rval(spv_op1(c, SPV_OP_DPDX, tids[0], vals[0]), ts[0], tids[0]);
    } else if (ns_str_equals_STR(name, "ddy")) {
        *out = spv_rval(spv_op1(c, SPV_OP_DPDY, tids[0], vals[0]), ts[0], tids[0]);
    } else if (ns_str_equals_STR(name, "abs")) {
        u32 gop = spv_is_int_tid(c, tids[0]) ? SPV_GLSL_SABS : SPV_GLSL_FABS;
        *out = spv_rval(spv_glsl1(c, gop, tids[0], vals[0]), ts[0], tids[0]);
    } else if (ns_str_equals_STR(name, "sqrt") || ns_str_equals_STR(name, "sin") ||
               ns_str_equals_STR(name, "cos") || ns_str_equals_STR(name, "tan") ||
               ns_str_equals_STR(name, "floor") || ns_str_equals_STR(name, "ceil") ||
               ns_str_equals_STR(name, "fract") || ns_str_equals_STR(name, "exp") ||
               ns_str_equals_STR(name, "exp2") || ns_str_equals_STR(name, "log2")) {
        u32 gop = ns_str_equals_STR(name, "sqrt")  ? SPV_GLSL_SQRT  :
                  ns_str_equals_STR(name, "sin")   ? SPV_GLSL_SIN   :
                  ns_str_equals_STR(name, "cos")   ? SPV_GLSL_COS   :
                  ns_str_equals_STR(name, "tan")   ? SPV_GLSL_TAN   :
                  ns_str_equals_STR(name, "floor") ? SPV_GLSL_FLOOR :
                  ns_str_equals_STR(name, "ceil")  ? SPV_GLSL_CEIL  :
                  ns_str_equals_STR(name, "fract") ? SPV_GLSL_FRACT :
                  ns_str_equals_STR(name, "exp")   ? SPV_GLSL_EXP   :
                  ns_str_equals_STR(name, "exp2")  ? SPV_GLSL_EXP2  : SPV_GLSL_LOG2;
        u32 rt = tids[0];
        if (spv_is_int_tid(c, rt)) {
            rt = spv_vec_of(c, c->t_f32, spv_vec_dim(c, rt));
            vals[0] = spv_cast_val(c, vals[0], tids[0], rt);
        }
        *out = spv_rval(spv_glsl1(c, gop, rt, vals[0]), ts[0], rt);
    } else if (ns_str_equals_STR(name, "pow") || ns_str_equals_STR(name, "atan2")) {
        u32 gop = ns_str_equals_STR(name, "pow") ? SPV_GLSL_POW : SPV_GLSL_ATAN2;
        u32 rt = spv_is_float_tid(c, tids[0]) ? tids[0] : c->t_f32;
        u32 x = spv_cast_val(c, vals[0], tids[0], rt);
        u32 y = spv_cast_val(c, vals[1], tids[1], rt);
        *out = spv_rval(spv_glsl2(c, gop, rt, x, y), ts[0], rt);
    } else if (ns_str_equals_STR(name, "min") || ns_str_equals_STR(name, "max")) {
        ns_bool is_min = ns_str_equals_STR(name, "min");
        u32 rt = (spv_is_float_tid(c, tids[0]) || spv_is_float_tid(c, tids[1])) ?
                 spv_vec_of(c, c->t_f32, spv_vec_dim(c, spv_is_float_tid(c, tids[0]) ? tids[0] : tids[1])) : tids[0];
        u32 gop = spv_is_float_tid(c, rt) ? (is_min ? SPV_GLSL_FMIN : SPV_GLSL_FMAX) :
                  spv_is_unsigned_tid(c, rt) ? (is_min ? SPV_GLSL_UMIN : SPV_GLSL_UMAX) :
                                               (is_min ? SPV_GLSL_SMIN : SPV_GLSL_SMAX);
        u32 x = spv_cast_val(c, vals[0], tids[0], rt);
        u32 y = spv_cast_val(c, vals[1], tids[1], rt);
        *out = spv_rval(spv_glsl2(c, gop, rt, x, y), ts[0], rt);
    } else if (ns_str_equals_STR(name, "clamp")) {
        u32 rt = spv_is_float_tid(c, tids[0]) ? tids[0] :
                 (spv_is_float_tid(c, tids[1]) || spv_is_float_tid(c, tids[2])) ? spv_vec_of(c, c->t_f32, spv_vec_dim(c, tids[0])) : tids[0];
        u32 gop = spv_is_float_tid(c, rt) ? SPV_GLSL_FCLAMP :
                  spv_is_unsigned_tid(c, rt) ? SPV_GLSL_UCLAMP : SPV_GLSL_SCLAMP;
        u32 x = spv_cast_val(c, vals[0], tids[0], rt);
        u32 lo = spv_cast_val(c, vals[1], tids[1], rt);
        u32 hi = spv_cast_val(c, vals[2], tids[2], rt);
        *out = spv_rval(spv_glsl3(c, gop, rt, x, lo, hi), ts[0], rt);
    } else if (ns_str_equals_STR(name, "mix") || ns_str_equals_STR(name, "lerp")) {
        u32 rt = spv_is_float_tid(c, tids[0]) ? tids[0] : c->t_f32;
        u32 x = spv_cast_val(c, vals[0], tids[0], rt);
        u32 y = spv_cast_val(c, vals[1], tids[1], rt);
        u32 a = spv_cast_val(c, vals[2], tids[2], rt);
        *out = spv_rval(spv_glsl3(c, SPV_GLSL_FMIX, rt, x, y, a), ts[0], rt);
    } else {
        snprintf(ns_shader_err, sizeof(ns_shader_err), "spirv: unsupported builtin `%.*s`.", name.len, name.data);
        return ns_return_error(void, loc, NS_ERR_EVAL, ns_shader_err);
    }
    return ns_return_ok_void;
}

static ns_return_void spv_emit_lit(spv_ctx *c, ns_symbol *lit, ns_code_loc loc, spv_val *out) {
    ns_type t = ns_enum_underlying_type(c->e->vm, lit->val.t);
    if (ns_type_is(t, NS_TYPE_BOOL)) {
        *out = spv_rval(lit->val.b ? c->c_true : c->c_false, ns_type_bool, c->t_bool);
    } else if (ns_type_is_fp4(t)) {
        *out = spv_rval(spv_cu(c, (u32)(lit->val.u8 & 15u)), ns_type_fp4, c->t_u32);
    } else if (ns_type_is(t, NS_TYPE_F32)) {
        *out = spv_rval(spv_cf(c, lit->val.f32), ns_type_f32, c->t_f32);
    } else if (ns_type_is(t, NS_TYPE_F64)) {
        *out = spv_rval(spv_cf(c, (f32)lit->val.f64), ns_type_f32, c->t_f32);
    } else if (ns_type_is(t, NS_TYPE_I8)) {
        *out = spv_rval(spv_ci(c, (i32)lit->val.i8), ns_type_i32, c->t_i32);
    } else if (ns_type_is(t, NS_TYPE_I16)) {
        *out = spv_rval(spv_ci(c, (i32)lit->val.i16), ns_type_i32, c->t_i32);
    } else if (ns_type_is(t, NS_TYPE_I32)) {
        *out = spv_rval(spv_ci(c, lit->val.i32), ns_type_i32, c->t_i32);
    } else if (ns_type_is(t, NS_TYPE_I64)) {
        *out = spv_rval(spv_ci(c, (i32)lit->val.i64), ns_type_i32, c->t_i32);
    } else if (ns_type_is(t, NS_TYPE_U8)) {
        *out = spv_rval(spv_cu(c, (u32)lit->val.u8), ns_type_u32, c->t_u32);
    } else if (ns_type_is(t, NS_TYPE_U16)) {
        *out = spv_rval(spv_cu(c, (u32)lit->val.u16), ns_type_u32, c->t_u32);
    } else if (ns_type_is(t, NS_TYPE_U32)) {
        *out = spv_rval(spv_cu(c, lit->val.u32), ns_type_u32, c->t_u32);
    } else if (ns_type_is(t, NS_TYPE_U64)) {
        *out = spv_rval(spv_cu(c, (u32)lit->val.u64), ns_type_u32, c->t_u32);
    } else {
        return ns_return_error(void, loc, NS_ERR_EVAL, "spirv: unsupported lit constant type.");
    }
    return ns_return_ok_void;
}

static ns_return_void spv_emit_binary_op(spv_ctx *c, ns_str op, u32 lv, u32 lt, u32 rv, u32 rt,
                                         ns_type lns, ns_type rns, spv_val *out, ns_code_loc loc) {
    // Handle vector/scalar promotion.
    i32 ld = spv_vec_dim(c, lt), rd = spv_vec_dim(c, rt);
    ns_bool is_mul = ns_str_equals_STR(op, "*");
    ns_bool is_cmp = ns_str_equals_STR(op, "==") || ns_str_equals_STR(op, "!=") ||
                     ns_str_equals_STR(op, "===") || ns_str_equals_STR(op, "!==") ||
                     ns_str_equals_STR(op, "<") || ns_str_equals_STR(op, "<=") ||
                     ns_str_equals_STR(op, ">") || ns_str_equals_STR(op, ">=");
    if (is_mul && lt == c->t_mat4 && rt == c->t_vec[4]) {
        *out = spv_rval(spv_op2(c, SPV_OP_MATRIX_TIMES_VECTOR, c->t_vec[4], lv, rv), rns, c->t_vec[4]);
        return ns_return_ok_void;
    }
    if (is_mul && lt == c->t_mat4 && rt == c->t_mat4) {
        *out = spv_rval(spv_op2(c, SPV_OP_MATRIX_TIMES_MATRIX, c->t_mat4, lv, rv), lns, c->t_mat4);
        return ns_return_ok_void;
    }
    if (is_mul && ld > 1 && rd == 1 && spv_is_float_tid(c, lt)) {
        rv = spv_cast_val(c, rv, rt, c->t_f32);
        *out = spv_rval(spv_op2(c, SPV_OP_VECTOR_TIMES_SCALAR, lt, lv, rv), lns, lt);
        return ns_return_ok_void;
    }
    if (is_mul && ld == 1 && rd > 1 && spv_is_float_tid(c, rt)) {
        lv = spv_cast_val(c, lv, lt, c->t_f32);
        *out = spv_rval(spv_op2(c, SPV_OP_VECTOR_TIMES_SCALAR, rt, rv, lv), rns, rt);
        return ns_return_ok_void;
    }
    ns_bool is_shift = ns_str_equals_STR(op, "<<") || ns_str_equals_STR(op, ">>");
    u32 ct = lt;
    ns_type cns = lns;
    if (!is_shift && lt != rt) {
        i32 dim = ld > rd ? ld : rd;
        if (spv_is_float_tid(c, lt) || spv_is_float_tid(c, rt)) {
            ct = spv_vec_of(c, c->t_f32, dim);
            cns = spv_is_float_tid(c, lt) && ld == dim ? lns : rns;
        } else if (spv_is_unsigned_tid(c, lt) || spv_is_unsigned_tid(c, rt)) {
            ct = spv_vec_of(c, c->t_u32, dim);
            cns = ns_type_u32;
        } else {
            ct = spv_vec_of(c, c->t_i32, dim);
            cns = ns_type_i32;
        }
        lv = spv_cast_val(c, lv, lt, ct);
        rv = spv_cast_val(c, rv, rt, ct);
    }
    ns_bool flt = spv_is_float_tid(c, ct);
    ns_bool uns = spv_is_unsigned_tid(c, ct);
    ns_bool bln = spv_is_bool_tid(c, ct);
    if (is_cmp) {
        u32 bt = spv_vec_of(c, c->t_bool, spv_vec_dim(c, ct));
        u32 opc = 0;
        if (ns_str_equals_STR(op, "==") || ns_str_equals_STR(op, "===")) {
            opc = bln ? SPV_OP_LOGICAL_EQUAL : flt ? SPV_OP_F_ORD_EQUAL : SPV_OP_I_EQUAL;
        } else if (ns_str_equals_STR(op, "!=") || ns_str_equals_STR(op, "!==")) {
            opc = bln ? SPV_OP_LOGICAL_NOT_EQUAL : flt ? SPV_OP_F_ORD_NOT_EQUAL : SPV_OP_I_NOT_EQUAL;
        } else if (ns_str_equals_STR(op, "<")) {
            opc = flt ? SPV_OP_F_ORD_LESS_THAN : uns ? SPV_OP_U_LESS_THAN : SPV_OP_S_LESS_THAN;
        } else if (ns_str_equals_STR(op, "<=")) {
            opc = flt ? SPV_OP_F_ORD_LESS_THAN_EQUAL : uns ? SPV_OP_U_LESS_THAN_EQUAL : SPV_OP_S_LESS_THAN_EQUAL;
        } else if (ns_str_equals_STR(op, ">")) {
            opc = flt ? SPV_OP_F_ORD_GREATER_THAN : uns ? SPV_OP_U_GREATER_THAN : SPV_OP_S_GREATER_THAN;
        } else {
            opc = flt ? SPV_OP_F_ORD_GREATER_THAN_EQUAL : uns ? SPV_OP_U_GREATER_THAN_EQUAL : SPV_OP_S_GREATER_THAN_EQUAL;
        }
        *out = spv_rval(spv_op2(c, opc, bt, lv, rv), ns_type_bool, bt);
        return ns_return_ok_void;
    }
    u32 opc = 0;
    if (ns_str_equals_STR(op, "+")) opc = flt ? SPV_OP_F_ADD : SPV_OP_I_ADD;
    else if (ns_str_equals_STR(op, "-")) opc = flt ? SPV_OP_F_SUB : SPV_OP_I_SUB;
    else if (ns_str_equals_STR(op, "*")) opc = flt ? SPV_OP_F_MUL : SPV_OP_I_MUL;
    else if (ns_str_equals_STR(op, "/")) opc = flt ? SPV_OP_F_DIV : uns ? SPV_OP_U_DIV : SPV_OP_S_DIV;
    else if (ns_str_equals_STR(op, "%")) opc = flt ? SPV_OP_F_REM : uns ? SPV_OP_U_MOD : SPV_OP_S_REM;
    else if (ns_str_equals_STR(op, "&")) opc = SPV_OP_BITWISE_AND;
    else if (ns_str_equals_STR(op, "|")) opc = SPV_OP_BITWISE_OR;
    else if (ns_str_equals_STR(op, "^")) opc = SPV_OP_BITWISE_XOR;
    else if (ns_str_equals_STR(op, "<<")) opc = SPV_OP_SHIFT_LEFT_LOGICAL;
    else if (ns_str_equals_STR(op, ">>")) opc = uns ? SPV_OP_SHIFT_RIGHT_LOGICAL : SPV_OP_SHIFT_RIGHT_ARITHMETIC;
    else {
        snprintf(ns_shader_err, sizeof(ns_shader_err), "spirv: unsupported operator `%.*s`.", op.len, op.data);
        return ns_return_error(void, loc, NS_ERR_EVAL, ns_shader_err);
    }
    *out = spv_rval(spv_op2(c, opc, ct, lv, rv), cns, ct);
    return ns_return_ok_void;
}

static ns_bool spv_is_assign_op(ns_str op) {
    return ns_str_equals_STR(op, "=") || ns_str_equals_STR(op, "+=") || ns_str_equals_STR(op, "-=") ||
           ns_str_equals_STR(op, "*=") || ns_str_equals_STR(op, "/=") || ns_str_equals_STR(op, "%=") ||
           ns_str_equals_STR(op, "&=") || ns_str_equals_STR(op, "|=") || ns_str_equals_STR(op, "^=") ||
           ns_str_equals_STR(op, "<<=") || ns_str_equals_STR(op, ">>=");
}

static ns_return_void spv_emit_desig(spv_ctx *c, ns_ast_t *n, spv_val *out) {
    ns_shader_emit *e = c->e;
    ns_code_loc loc = ns_shader_loc(e, n);
    ns_return_void err = ns_return_ok_void;
    i32 st_idx = ns_shader_struct_index(e->vm, n->desig_expr.name.val);
    if (st_idx < 0) return ns_return_error(void, loc, NS_ERR_EVAL, "spirv: unknown struct in literal.");
    ns_symbol *st = &e->vm->symbols[st_idx];
    ns_type st_t = st->st.st.t;
    u32 st_tid = spv_type_id(c, st_t);
    i32 dim = ns_shader_simd_dim(st->name);
    i32 count = n->desig_expr.count;

    if (dim == 2 || dim == 3 || dim == 4) {
        u32 comps[4] = {0, 0, 0, 0};
        i32 filled = 0;
        if (!n->desig_expr.positional) {
            for (i32 k = 0; k < dim; k++) comps[k] = spv_cf(c, 0.0f);
            for (i32 k = 0, p = n->next; k < count; k++, p = e->ctx->nodes[p].next) {
                ns_ast_t *fld = &e->ctx->nodes[p];
                u32 vt = 0;
                u32 vv = spv_eval_rval(c, fld->field_def.expr, ns_null, &vt, &err);
                if (ns_return_is_error(err)) return err;
                vv = spv_cast_val(c, vv, vt, c->t_f32);
                i32 slot = fld->field_def.name.val.data[0] == 'x' ? 0 : fld->field_def.name.val.data[0] == 'y' ? 1 :
                           fld->field_def.name.val.data[0] == 'z' ? 2 : 3;
                if (slot < dim) comps[slot] = vv;
            }
        } else if (count == 0) {
            for (i32 k = 0; k < dim; k++) comps[k] = spv_cf(c, 0.0f);
        } else if (count == 1) {
            u32 vt = 0;
            u32 vv = spv_eval_rval(c, e->ctx->nodes[n->next].field_def.expr, ns_null, &vt, &err);
            if (ns_return_is_error(err)) return err;
            i32 vd = spv_vec_dim(c, vt);
            if (vd == dim) {
                *out = spv_rval(spv_cast_val(c, vv, vt, st_tid), st_t, st_tid);
                return ns_return_ok_void;
            }
            u32 sc = spv_cast_val(c, vv, vt, c->t_f32);
            for (i32 k = 0; k < dim; k++) comps[k] = sc;
        } else {
            for (i32 k = 0, p = n->next; k < count && filled < dim; k++, p = e->ctx->nodes[p].next) {
                u32 vt = 0;
                u32 vv = spv_eval_rval(c, e->ctx->nodes[p].field_def.expr, ns_null, &vt, &err);
                if (ns_return_is_error(err)) return err;
                i32 vd = spv_vec_dim(c, vt);
                if (vd == 1) {
                    comps[filled++] = spv_cast_val(c, vv, vt, c->t_f32);
                } else {
                    for (i32 j = 0; j < vd && filled < dim; j++) {
                        comps[filled++] = spv_extract(c, c->t_f32, vv, (u32)j);
                    }
                }
            }
            while (filled < dim) comps[filled++] = spv_cf(c, 0.0f);
        }
        *out = spv_rval(spv_construct(c, st_tid, comps, dim), st_t, st_tid);
        return ns_return_ok_void;
    }

    if (dim == 16) {
        u32 cols[4];
        if (count == 4) {
            for (i32 k = 0, p = n->next; k < 4; k++, p = e->ctx->nodes[p].next) {
                u32 vt = 0;
                u32 vv = spv_eval_rval(c, e->ctx->nodes[p].field_def.expr, ns_null, &vt, &err);
                if (ns_return_is_error(err)) return err;
                cols[k] = spv_cast_val(c, vv, vt, c->t_vec[4]);
            }
        } else {
            for (i32 k = 0; k < 4; k++) cols[k] = spv_cnull(c, c->t_vec[4]);
        }
        *out = spv_rval(spv_construct(c, c->t_mat4, cols, 4), st_t, c->t_mat4);
        return ns_return_ok_void;
    }

    // User struct constructor.
    i32 nf = (i32)ns_array_length(st->st.fields);
    u32 *fvals = (u32 *)malloc((szt)(nf ? nf : 1) * sizeof(u32));
    for (i32 f = 0; f < nf; f++) fvals[f] = spv_cnull(c, spv_type_id(c, st->st.fields[f].t));
    for (i32 k = 0, p = n->next; k < count; k++, p = e->ctx->nodes[p].next) {
        ns_ast_t *fld = &e->ctx->nodes[p];
        i32 fi = k;
        if (!n->desig_expr.positional) {
            fi = -1;
            for (i32 f = 0; f < nf; f++) {
                if (ns_str_equals(st->st.fields[f].name, fld->field_def.name.val)) { fi = f; break; }
            }
            if (fi < 0) {
                free(fvals);
                return ns_return_error(void, loc, NS_ERR_EVAL, "spirv: unknown struct field in literal.");
            }
        }
        if (fi >= 0 && fi < nf) {
            u32 vt = 0;
            u32 vv = spv_eval_rval(c, fld->field_def.expr, ns_null, &vt, &err);
            if (ns_return_is_error(err)) { free(fvals); return err; }
            fvals[fi] = spv_cast_val(c, vv, vt, spv_type_id(c, st->st.fields[fi].t));
        }
    }
    u32 res = spv_construct(c, st_tid, fvals, nf);
    free(fvals);
    *out = spv_rval(res, st_t, st_tid);
    return ns_return_ok_void;
}

static ns_return_void spv_emit_switch(spv_ctx *c, spv_local key, ns_match_plan *p) {
    u32 labels[256];
    u32 value = spv_load(c, spv_type_id(c, key.t), key.ptr_id);
    u32 merge = spv_id(c), fallback = spv_id(c);
    spv_sel_merge(c, merge);
    spv_emit_op(&c->fn_body, SPV_OP_SWITCH, 3 + 2 * p->count);
    spv_buf_push(&c->fn_body, value);
    spv_buf_push(&c->fn_body, fallback);
    for (i32 i = 0; i < p->count; ++i) {
        labels[i] = spv_id(c);
        spv_buf_push(&c->fn_body, (u32)p->cases[i].lo);
        spv_buf_push(&c->fn_body, labels[i]);
    }
    c->terminated = true;
    for (i32 i = 0; i < p->count; ++i) {
        spv_label(c, labels[i]);
        ns_shader_try(spv_emit_stmt(c, p->cases[i].arm));
        spv_branch(c, merge);
    }
    spv_label(c, fallback);
    ns_shader_try(spv_emit_stmt(c, p->fallback));
    spv_branch(c, merge);
    spv_label(c, merge);
    return ns_return_ok_void;
}

static ns_return_void spv_emit_expr(spv_ctx *c, i32 i, spv_val *out) {
    ns_shader_emit *e = c->e;
    ns_ast_t *n = &e->ctx->nodes[i];
    ns_code_loc loc = ns_shader_loc(e, n);
    ns_return_void err = ns_return_ok_void;

    switch (n->type) {
    case NS_AST_EXPR:
        return spv_emit_expr(c, n->expr.body, out);
    case NS_AST_MATCH_EXPR: {
        i32 mark = c->local_count, emark = (i32)ns_array_length(e->locals);
        i32 result = n->match_expr.result;
        ns_shader_try(spv_emit_stmt(c, n->match_expr.key));
        if (result) ns_shader_try(spv_emit_stmt(c, result));
        if (ns_shader_can_switch(e, n)) {
            ns_shader_try(spv_emit_switch(c, c->locals[mark], n->match_expr.plan));
        } else {
            ns_shader_try(spv_emit_stmt(c, n->match_expr.tree ? n->match_expr.tree : n->match_expr.branch));
        }
        if (result) {
            spv_local slot = c->locals[mark + 1];
            u32 tid = spv_type_id(c, slot.t);
            *out = spv_rval(spv_load(c, tid, slot.ptr_id), slot.t, tid);
        } else *out = (spv_val){0};
        c->local_count = mark;
        ns_array_set_length(e->locals, emark);
        return ns_return_ok_void;
    }
    case NS_AST_PRIMARY_EXPR: {
        ns_token_t tok = n->primary_expr.token;
        switch (tok.type) {
        case NS_TOKEN_INT_LITERAL: {
            ns_str body = ns_shader_literal_body(tok);
            char tmp[64];
            i32 bl = body.len < 63 ? body.len : 63;
            memcpy(tmp, body.data, (szt)bl);
            tmp[bl] = '\0';
            if (tok.suffix == NS_NUM_SUFFIX_U32 || tok.suffix == NS_NUM_SUFFIX_U8 ||
                tok.suffix == NS_NUM_SUFFIX_U16 || tok.suffix == NS_NUM_SUFFIX_U64) {
                u32 uv = (u32)strtoull(tmp, ns_null, 0);
                *out = spv_rval(spv_cu(c, uv), ns_type_u32, c->t_u32);
            } else {
                i32 iv = (i32)strtoll(tmp, ns_null, 0);
                *out = spv_rval(spv_ci(c, iv), ns_type_i32, c->t_i32);
            }
            return ns_return_ok_void;
        }
        case NS_TOKEN_FLT_LITERAL: {
            ns_str body = ns_shader_literal_body(tok);
            char tmp[64];
            i32 bl = body.len < 63 ? body.len : 63;
            memcpy(tmp, body.data, (szt)bl);
            tmp[bl] = '\0';
            f32 fv = (f32)strtod(tmp, ns_null);
            *out = spv_rval(spv_cf(c, fv), ns_type_f32, c->t_f32);
            return ns_return_ok_void;
        }
        case NS_TOKEN_TRUE:
            *out = spv_rval(c->c_true, ns_type_bool, c->t_bool);
            return ns_return_ok_void;
        case NS_TOKEN_FALSE:
            *out = spv_rval(c->c_false, ns_type_bool, c->t_bool);
            return ns_return_ok_void;
        case NS_TOKEN_IDENTIFIER: {
            spv_local *loc_v = spv_find_local(c, tok.val);
            if (loc_v) {
                spv_val v = {0};
                v.id = loc_v->ptr_id;
                v.t = loc_v->t;
                v.tid = spv_type_id(c, loc_v->t);
                v.is_ptr = true;
                *out = v;
                return ns_return_ok_void;
            }
            ns_symbol *lit = ns_shader_lit_symbol(e, tok.val);
            if (lit) return spv_emit_lit(c, lit, loc, out);
            snprintf(ns_shader_err, sizeof(ns_shader_err), "spirv: unknown identifier `%.*s`.", tok.val.len, tok.val.data);
            return ns_return_error(void, loc, NS_ERR_EVAL, ns_shader_err);
        }
        default:
            return ns_return_error(void, loc, NS_ERR_EVAL, "spirv: unsupported literal.");
        }
    }
    case NS_AST_UNARY_EXPR: {
        ns_str op = n->unary_expr.op.val;
        ns_type vt = ns_type_unknown;
        u32 vtid = 0;
        u32 v = spv_eval_rval(c, n->unary_expr.expr, &vt, &vtid, &err);
        if (ns_return_is_error(err)) return err;
        if (ns_str_equals_STR(op, "-")) {
            u32 opc = spv_is_float_tid(c, vtid) ? SPV_OP_F_NEGATE : SPV_OP_S_NEGATE;
            *out = spv_rval(spv_op1(c, opc, vtid, v), vt, vtid);
        } else if (ns_str_equals_STR(op, "!")) {
            *out = spv_rval(spv_op1(c, SPV_OP_LOGICAL_NOT, vtid, spv_cast_val(c, v, vtid, c->t_bool)), ns_type_bool, c->t_bool);
        } else if (ns_str_equals_STR(op, "~")) {
            *out = spv_rval(spv_op1(c, SPV_OP_NOT, vtid, v), vt, vtid);
        } else if (ns_str_equals_STR(op, "+")) {
            *out = spv_rval(v, vt, vtid);
        } else {
            return ns_return_error(void, loc, NS_ERR_EVAL, "spirv: unsupported unary operator.");
        }
        return ns_return_ok_void;
    }
    case NS_AST_BINARY_EXPR: {
        ns_str op = n->binary_expr.op.val;
        if (spv_is_assign_op(op)) {
            spv_val dst = {0};
            ns_shader_try(spv_emit_expr(c, n->binary_expr.left, &dst));
            if (ns_str_equals_STR(op, "=")) {
                u32 rt = 0;
                u32 rv = spv_eval_rval(c, n->binary_expr.right, ns_null, &rt, &err);
                if (ns_return_is_error(err)) return err;
                spv_write(c, dst, rv, rt);
            } else {
                u32 cur = spv_read(c, dst);
                ns_type rns = ns_type_unknown;
                u32 rt = 0;
                u32 rv = spv_eval_rval(c, n->binary_expr.right, &rns, &rt, &err);
                if (ns_return_is_error(err)) return err;
                ns_str base_op = ns_str_range(op.data, op.len - 1);
                spv_val tmp = {0};
                ns_shader_try(spv_emit_binary_op(c, base_op, cur, dst.tid, rv, rt, dst.t, rns, &tmp, loc));
                spv_write(c, dst, tmp.id, tmp.tid);
            }
            *out = spv_rval(0, ns_type_void, c->t_void);
            return ns_return_ok_void;
        }
        if (ns_str_equals_STR(op, "&&") || ns_str_equals_STR(op, "||")) {
            ns_bool is_and = ns_str_equals_STR(op, "&&");
            u32 lt = 0;
            u32 lv = spv_eval_rval(c, n->binary_expr.left, ns_null, &lt, &err);
            if (ns_return_is_error(err)) return err;
            lv = spv_cast_val(c, lv, lt, c->t_bool);
            u32 res_ptr = spv_local_var(c, c->t_bool);
            spv_store(c, res_ptr, lv);
            u32 rhs_l = spv_id(c), merge_l = spv_id(c);
            spv_sel_merge(c, merge_l);
            spv_branch_cond(c, lv, is_and ? rhs_l : merge_l, is_and ? merge_l : rhs_l);
            spv_label(c, rhs_l);
            u32 rt = 0;
            u32 rv = spv_eval_rval(c, n->binary_expr.right, ns_null, &rt, &err);
            if (ns_return_is_error(err)) return err;
            spv_store(c, res_ptr, spv_cast_val(c, rv, rt, c->t_bool));
            spv_branch(c, merge_l);
            spv_label(c, merge_l);
            *out = spv_rval(spv_load(c, c->t_bool, res_ptr), ns_type_bool, c->t_bool);
            return ns_return_ok_void;
        }
        ns_type lns = ns_type_unknown, rns = ns_type_unknown;
        u32 lt = 0, rt = 0;
        u32 lv = spv_eval_rval(c, n->binary_expr.left, &lns, &lt, &err);
        if (ns_return_is_error(err)) return err;
        u32 rv = spv_eval_rval(c, n->binary_expr.right, &rns, &rt, &err);
        if (ns_return_is_error(err)) return err;
        return spv_emit_binary_op(c, op, lv, lt, rv, rt, lns, rns, out, loc);
    }
    case NS_AST_MEMBER_EXPR: {
        ns_ast_t *r = &e->ctx->nodes[n->member_expr.right];
        ns_str field = r->primary_expr.token.val;
        ns_type lt = ns_shader_infer(e, n->member_expr.left);
        if (ns_type_is(lt, NS_TYPE_ENUM)) {
            ns_symbol *en = &e->vm->symbols[ns_type_index(lt)];
            i32 member = ns_enum_member_index(en, field);
            if (member < 0) return ns_return_error(void, loc, NS_ERR_EVAL, "spirv: unknown enum member.");
            ns_type ut = en->en.underlying;
            if (spv_is_unsigned_int(c, ut)) *out = spv_rval(spv_cu(c, (u32)en->en.members[member].value), lt, c->t_u32);
            else *out = spv_rval(spv_ci(c, (i32)en->en.members[member].value), lt, c->t_i32);
            return ns_return_ok_void;
        }
        if (ns_type_is_array(lt) && (ns_str_equals_STR(field, "len") || ns_str_equals_STR(field, "size") || ns_str_equals_STR(field, "cap"))) {
            ns_ast_t *tab = &e->ctx->nodes[n->member_expr.left];
            spv_local *loc_v = tab->type == NS_AST_PRIMARY_EXPR ? spv_find_local(c, tab->primary_expr.token.val) : ns_null;
            if (loc_v && loc_v->array_len > 0) {
                *out = spv_rval(spv_ci(c, loc_v->array_len), ns_type_i32, c->t_i32);
                return ns_return_ok_void;
            }
            return ns_return_error(void, loc, NS_ERR_EVAL, "spirv: unsupported container member.");
        }
        spv_val base = {0};
        ns_shader_try(spv_emit_expr(c, n->member_expr.left, &base));
        ns_symbol *s = &e->vm->symbols[ns_type_index(ns_enum_underlying_type(e->vm, base.t))];
        if (ns_shader_is_simd(s)) {
            i32 dim = ns_shader_simd_dim(s->name);
            if (dim == 16 && field.len == 4 && strncmp((const char *)field.data, "col", 3) == 0) {
                u32 col = (u32)(field.data[3] - '0');
                if (base.is_ptr) {
                    u32 ptr = spv_ac1(c, spv_t_ptr(c, SPV_SC_FUNCTION, c->t_vec[4]), base.id, spv_ci(c, (i32)col));
                    spv_val v = {0};
                    v.id = ptr; v.t = ns_simd_type_for_dim(e->vm, 4); v.tid = c->t_vec[4]; v.is_ptr = true;
                    *out = v;
                } else {
                    *out = spv_rval(spv_extract(c, c->t_vec[4], base.id, col), ns_simd_type_for_dim(e->vm, 4), c->t_vec[4]);
                }
                return ns_return_ok_void;
            }
            i32 swiz[4] = {0, 0, 0, 0};
            i32 sn = field.len;
            if (sn < 1 || sn > 4) return ns_return_error(void, loc, NS_ERR_EVAL, "spirv: invalid swizzle.");
            for (i32 k = 0; k < sn; k++) {
                char ch = (char)field.data[k];
                swiz[k] = (ch == 'x' || ch == 'r') ? 0 : (ch == 'y' || ch == 'g') ? 1 :
                          (ch == 'z' || ch == 'b') ? 2 : (ch == 'w' || ch == 'a') ? 3 : -1;
                if (swiz[k] < 0) return ns_return_error(void, loc, NS_ERR_EVAL, "spirv: invalid swizzle component.");
            }
            ns_type rt = sn == 1 ? ns_type_f32 : ns_simd_type_for_dim(e->vm, sn);
            u32 rtid = sn == 1 ? c->t_f32 : c->t_vec[sn];
            if (base.is_ptr && !base.is_swiz) {
                spv_val v = {0};
                v.t = rt; v.tid = rtid; v.is_swiz = true; v.swiz_len = sn;
                v.base_ptr = base.id; v.base_tid = base.tid;
                for (i32 k = 0; k < sn; k++) v.swiz[k] = swiz[k];
                *out = v;
            } else {
                u32 vec = spv_read(c, base);
                u32 r = sn == 1 ? spv_extract(c, c->t_f32, vec, (u32)swiz[0]) : spv_shuffle(c, rtid, vec, vec, swiz, sn);
                *out = spv_rval(r, rt, rtid);
            }
            return ns_return_ok_void;
        }
        // User struct field.
        i32 fi = -1;
        for (i32 f = 0, l = (i32)ns_array_length(s->st.fields); f < l; f++) {
            if (ns_str_equals(s->st.fields[f].name, field)) { fi = f; break; }
        }
        if (fi < 0) return ns_return_error(void, loc, NS_ERR_EVAL, "spirv: unknown struct field.");
        ns_type ft = s->st.fields[fi].t;
        u32 ftid = spv_type_id(c, ft);
        if (base.is_ptr) {
            u32 ptr = spv_ac1(c, spv_t_ptr(c, SPV_SC_FUNCTION, ftid), base.id, spv_ci(c, fi));
            spv_val v = {0};
            v.id = ptr; v.t = ft; v.tid = ftid; v.is_ptr = true;
            *out = v;
        } else {
            *out = spv_rval(spv_extract(c, ftid, base.id, (u32)fi), ft, ftid);
        }
        return ns_return_ok_void;
    }
    case NS_AST_INDEX_EXPR: {
        spv_val tab = {0};
        ns_shader_try(spv_emit_expr(c, n->index_expr.table, &tab));
        u32 it = 0;
        u32 iv = spv_eval_rval(c, n->index_expr.expr, ns_null, &it, &err);
        if (ns_return_is_error(err)) return err;
        iv = spv_cast_val(c, iv, it, c->t_i32);
        ns_type elem_t = ns_shader_array_element(tab.t);
        u32 elem_tid = spv_type_id(c, elem_t);
        u32 ptr = spv_ac1(c, spv_t_ptr(c, SPV_SC_FUNCTION, elem_tid), tab.id, iv);
        spv_val v = {0};
        v.id = ptr; v.t = elem_t; v.tid = elem_tid; v.is_ptr = true;
        *out = v;
        return ns_return_ok_void;
    }
    case NS_AST_DESIG_EXPR:
        return spv_emit_desig(c, n, out);
    case NS_AST_CAST_EXPR: {
        ns_return_type rt = ns_vm_parse_type_by_token(e->vm, n->cast_expr.type, loc);
        if (ns_return_is_error(rt)) return ns_return_change_type(void, rt);
        ns_type dst_t = ns_enum_underlying_type(e->vm, rt.r);
        ns_type src_t = ns_type_unknown;
        u32 stid = 0;
        u32 sv = spv_eval_rval(c, n->cast_expr.expr, &src_t, &stid, &err);
        if (ns_return_is_error(err)) return err;
        src_t = ns_enum_underlying_type(e->vm, src_t);
        if (ns_type_is_fp4(dst_t) && ns_type_is(src_t, NS_TYPE_F32)) {
            *out = spv_rval(spv_call1(c, c->fn_fp4_encode, c->t_u32, sv), dst_t, c->t_u32);
            return ns_return_ok_void;
        }
        if (ns_type_is_fp4(src_t) && ns_type_is(dst_t, NS_TYPE_F32)) {
            *out = spv_rval(spv_call1(c, c->fn_fp4_decode, c->t_f32, sv), dst_t, c->t_f32);
            return ns_return_ok_void;
        }
        u32 dtid = spv_type_id(c, dst_t);
        *out = spv_rval(spv_cast_val(c, sv, stid, dtid), dst_t, dtid);
        return ns_return_ok_void;
    }
    case NS_AST_CALL_EXPR: {
        ns_ast_t *callee = &e->ctx->nodes[n->call_expr.callee];
        ns_str name = ns_shader_intrinsic_name(callee->primary_expr.token.val);
        const ns_shader_builtin *b = ns_shader_find_builtin(name);
        if (b) return spv_emit_builtin_call(c, n, name, b, out);
        ns_symbol *s = ns_null;
        if (n->call_expr.rt >= 0 && n->call_expr.rt < (i32)ns_array_length(e->vm->symbols)) {
            s = &e->vm->symbols[n->call_expr.rt];
        }
        if (!s || s->type != NS_SYMBOL_FN) s = ns_shader_find_fn(e->vm, e->ctx, name);
        i32 fn_idx = s ? (i32)(s - e->vm->symbols) : -1;
        spv_fn_rec *rec = ns_null;
        for (i32 k = 0; k < c->fn_count; k++) {
            if (c->fns[k].fn_index == fn_idx) { rec = &c->fns[k]; break; }
        }
        if (!rec) {
            snprintf(ns_shader_err, sizeof(ns_shader_err), "spirv: cannot call `%.*s`.", name.len, name.data);
            return ns_return_error(void, loc, NS_ERR_EVAL, ns_shader_err);
        }
        i32 argc = n->call_expr.arg_count;
        u32 *args = (u32 *)malloc((szt)(argc ? argc : 1) * sizeof(u32));
        for (i32 k = 0, p = n->next; k < argc; k++, p = e->ctx->nodes[p].next) {
            u32 vt = 0;
            u32 vv = spv_eval_rval(c, p, ns_null, &vt, &err);
            if (ns_return_is_error(err)) { free(args); return err; }
            args[k] = spv_cast_val(c, vv, vt, rec->param_tids[k]);
        }
        u32 res = spv_id(c);
        spv_emit_op(&c->fn_body, SPV_OP_FUNCTION_CALL, 4 + argc);
        spv_buf_push(&c->fn_body, rec->ret_tid);
        spv_buf_push(&c->fn_body, res);
        spv_buf_push(&c->fn_body, rec->fn_id);
        for (i32 k = 0; k < argc; k++) spv_buf_push(&c->fn_body, args[k]);
        free(args);
        *out = spv_rval(rec->ret_tid == c->t_void ? 0 : res, s->fn.ret, rec->ret_tid);
        return ns_return_ok_void;
    }
    default:
        return ns_return_error(void, loc, NS_ERR_EVAL, "spirv: unsupported expression.");
    }
}

static void spv_push_loop(spv_ctx *c, u32 cont, u32 merge) {
    if (c->loop_depth >= c->loop_cap) {
        i32 ncap = c->loop_cap ? c->loop_cap * 2 : 8;
        spv_loop_lbl *nd = (spv_loop_lbl *)realloc(c->loops, (szt)ncap * sizeof(spv_loop_lbl));
        if (!nd) return;
        c->loops = nd;
        c->loop_cap = ncap;
    }
    c->loops[c->loop_depth++] = (spv_loop_lbl){cont, merge};
}

static ns_return_void spv_emit_stmt(spv_ctx *c, i32 i) {
    if (c->terminated) return ns_return_ok_void;
    ns_shader_emit *e = c->e;
    ns_ast_t *n = &e->ctx->nodes[i];
    ns_code_loc loc = ns_shader_loc(e, n);
    ns_return_void err = ns_return_ok_void;

    switch (n->type) {
    case NS_AST_COMPOUND_STMT: {
        i32 mark = c->local_count;
        i32 emark = (i32)ns_array_length(e->locals);
        ns_ast_t *s = n;
        for (i32 k = 0; k < n->compound_stmt.count && !c->terminated; k++) {
            ns_shader_try(spv_emit_stmt(c, s->next));
            s = &e->ctx->nodes[s->next];
        }
        c->local_count = mark;
        ns_array_set_length(e->locals, emark);
        return ns_return_ok_void;
    }
    case NS_AST_VAR_DEF: {
        if (n->var_def.expr != 0 && e->ctx->nodes[n->var_def.expr].type == NS_AST_ARRAY_EXPR) {
            ns_ast_t *arr = &e->ctx->nodes[n->var_def.expr];
            i32 len = 0;
            ns_shader_try(ns_shader_const_i32(e, arr->array_expr.count_expr, arr->array_expr.literal, &len, loc));
            ns_type elem = ns_shader_array_element(arr->array_expr.rt);
            u32 etid = spv_type_id(c, elem);
            u32 atid = spv_t_arr(c, etid, (u32)len, 0u);
            u32 ptr = spv_local_var(c, atid);
            spv_store(c, ptr, spv_cnull(c, atid));
            spv_push_local(c, n->var_def.name.val, arr->array_expr.rt, ptr, etid, len);
            ns_array_push(e->locals, ((ns_shader_local){.name = n->var_def.name.val, .t = arr->array_expr.rt, .array_len = len}));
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
        u32 tid = spv_type_id(c, t);
        u32 ptr = spv_local_var(c, tid);
        if (n->var_def.expr != 0) {
            u32 rt = 0;
            u32 rv = spv_eval_rval(c, n->var_def.expr, ns_null, &rt, &err);
            if (ns_return_is_error(err)) return err;
            spv_store(c, ptr, spv_cast_val(c, rv, rt, tid));
        } else {
            spv_store(c, ptr, spv_cnull(c, tid));
        }
        spv_push_local(c, n->var_def.name.val, t, ptr, 0, 0);
        ns_array_push(e->locals, ((ns_shader_local){.name = n->var_def.name.val, .t = t}));
        return ns_return_ok_void;
    }
    case NS_AST_JUMP_STMT: {
        ns_str label = n->jump_stmt.label.val;
        if (ns_str_equals_STR(label, "return")) {
            if (n->jump_stmt.expr != 0 && c->cur_ret_tid != c->t_void) {
                u32 rt = 0;
                u32 rv = spv_eval_rval(c, n->jump_stmt.expr, ns_null, &rt, &err);
                if (ns_return_is_error(err)) return err;
                rv = spv_cast_val(c, rv, rt, c->cur_ret_tid);
                spv_emit_op(&c->fn_body, SPV_OP_RETURN_VALUE, 2);
                spv_buf_push(&c->fn_body, rv);
            } else {
                spv_emit_op(&c->fn_body, SPV_OP_RETURN, 1);
            }
            c->terminated = true;
        } else if (ns_str_equals_STR(label, "break")) {
            if (c->loop_depth <= 0) return ns_return_error(void, loc, NS_ERR_EVAL, "spirv: break outside loop.");
            spv_branch(c, c->loops[c->loop_depth - 1].merge_lbl);
        } else if (ns_str_equals_STR(label, "continue")) {
            if (c->loop_depth <= 0) return ns_return_error(void, loc, NS_ERR_EVAL, "spirv: continue outside loop.");
            spv_branch(c, c->loops[c->loop_depth - 1].cont_lbl);
        }
        return ns_return_ok_void;
    }
    case NS_AST_IF_STMT: {
        u32 ct = 0;
        u32 cond = spv_eval_rval(c, n->if_stmt.condition, ns_null, &ct, &err);
        if (ns_return_is_error(err)) return err;
        cond = spv_cast_val(c, cond, ct, c->t_bool);
        u32 then_l = spv_id(c), merge_l = spv_id(c);
        u32 else_l = n->if_stmt.else_body ? spv_id(c) : merge_l;
        spv_sel_merge(c, merge_l);
        spv_branch_cond(c, cond, then_l, else_l);
        spv_label(c, then_l);
        ns_shader_try(spv_emit_stmt(c, n->if_stmt.body));
        spv_branch(c, merge_l);
        if (n->if_stmt.else_body) {
            spv_label(c, else_l);
            ns_shader_try(spv_emit_stmt(c, n->if_stmt.else_body));
            spv_branch(c, merge_l);
        }
        spv_label(c, merge_l);
        return ns_return_ok_void;
    }
    case NS_AST_FOR_STMT: {
        ns_ast_t *gen = &e->ctx->nodes[n->for_stmt.generator];
        if (gen->type != NS_AST_GEN_EXPR || !gen->gen_expr.range) {
            return ns_return_error(void, loc, NS_ERR_EVAL, "spirv: expected `for i in lo ..< hi`.");
        }
        i32 mark = c->local_count;
        i32 emark = (i32)ns_array_length(e->locals);
        u32 lt = 0, ht = 0;
        u32 lo = spv_eval_rval(c, gen->gen_expr.from, ns_null, &lt, &err);
        if (ns_return_is_error(err)) return err;
        u32 hi = spv_eval_rval(c, gen->gen_expr.to, ns_null, &ht, &err);
        if (ns_return_is_error(err)) return err;
        u32 i_ptr = spv_local_var(c, c->t_i32);
        u32 hi_ptr = spv_local_var(c, c->t_i32);
        spv_store(c, i_ptr, spv_cast_val(c, lo, lt, c->t_i32));
        spv_store(c, hi_ptr, spv_cast_val(c, hi, ht, c->t_i32));
        spv_push_local(c, gen->gen_expr.name.val, ns_type_i32, i_ptr, 0, 0);
        ns_array_push(e->locals, ((ns_shader_local){.name = gen->gen_expr.name.val, .t = ns_type_i32}));
        u32 hdr_l = spv_id(c), body_l = spv_id(c), cont_l = spv_id(c), merge_l = spv_id(c);
        spv_push_loop(c, cont_l, merge_l);
        spv_branch(c, hdr_l);
        spv_label(c, hdr_l);
        u32 cond = spv_op2(c, gen->gen_expr.inclusive ? SPV_OP_S_LESS_THAN_EQUAL : SPV_OP_S_LESS_THAN, c->t_bool, spv_load(c, c->t_i32, i_ptr), spv_load(c, c->t_i32, hi_ptr));
        spv_loop_merge(c, merge_l, cont_l);
        spv_branch_cond(c, cond, body_l, merge_l);
        spv_label(c, body_l);
        ns_shader_try(spv_emit_stmt(c, n->for_stmt.body));
        spv_branch(c, cont_l);
        spv_label(c, cont_l);
        u32 current = spv_load(c, c->t_i32, i_ptr);
        spv_store(c, i_ptr, spv_op2(c, SPV_OP_I_ADD, c->t_i32, current, spv_ci(c, 1)));
        if (gen->gen_expr.inclusive) {
            u32 more = spv_op2(c, SPV_OP_S_LESS_THAN, c->t_bool, current, spv_load(c, c->t_i32, hi_ptr));
            spv_branch_cond(c, more, hdr_l, merge_l);
        } else {
            spv_branch(c, hdr_l);
        }
        spv_label(c, merge_l);
        c->loop_depth--;
        c->local_count = mark;
        ns_array_set_length(e->locals, emark);
        return ns_return_ok_void;
    }
    case NS_AST_LOOP_STMT: {
        u32 hdr_l = spv_id(c), body_l = spv_id(c), cont_l = spv_id(c), merge_l = spv_id(c);
        spv_push_loop(c, cont_l, merge_l);
        spv_branch(c, hdr_l);
        spv_label(c, hdr_l);
        if (n->loop_stmt.do_first) {
            spv_loop_merge(c, merge_l, cont_l);
            spv_branch(c, body_l);
            spv_label(c, body_l);
            ns_shader_try(spv_emit_stmt(c, n->loop_stmt.body));
            spv_branch(c, cont_l);
            spv_label(c, cont_l);
            if (n->loop_stmt.condition != 0) {
                u32 ct = 0;
                u32 cond = spv_eval_rval(c, n->loop_stmt.condition, ns_null, &ct, &err);
                if (ns_return_is_error(err)) return err;
                spv_branch_cond(c, spv_cast_val(c, cond, ct, c->t_bool), hdr_l, merge_l);
            } else {
                spv_branch(c, hdr_l);
            }
        } else if (n->loop_stmt.condition != 0) {
            u32 cond_l = spv_id(c);
            spv_loop_merge(c, merge_l, cont_l);
            spv_branch(c, cond_l);
            spv_label(c, cond_l);
            u32 ct = 0;
            u32 cond = spv_eval_rval(c, n->loop_stmt.condition, ns_null, &ct, &err);
            if (ns_return_is_error(err)) return err;
            spv_branch_cond(c, spv_cast_val(c, cond, ct, c->t_bool), body_l, merge_l);
            spv_label(c, body_l);
            ns_shader_try(spv_emit_stmt(c, n->loop_stmt.body));
            spv_branch(c, cont_l);
            spv_label(c, cont_l);
            spv_branch(c, hdr_l);
        } else {
            spv_loop_merge(c, merge_l, cont_l);
            spv_branch(c, body_l);
            spv_label(c, body_l);
            ns_shader_try(spv_emit_stmt(c, n->loop_stmt.body));
            spv_branch(c, cont_l);
            spv_label(c, cont_l);
            spv_branch(c, hdr_l);
        }
        spv_label(c, merge_l);
        c->loop_depth--;
        return ns_return_ok_void;
    }
    default: {
        spv_val ignored = {0};
        return spv_emit_expr(c, i, &ignored);
    }
    }
}

static ns_return_void spv_emit_user_fn(spv_ctx *c, i32 fn_idx, u32 *out_id) {
    ns_shader_emit *e = c->e;
    ns_symbol *s = &e->vm->symbols[fn_idx];
    ns_ast_ctx *outer = ns_shader_enter_unit(e, s);
    i32 nparams = (i32)ns_array_length(s->fn.args);
    u32 *ptids = (u32 *)malloc((szt)(nparams ? nparams : 1) * sizeof(u32));
    for (i32 p = 0; p < nparams; p++) ptids[p] = spv_type_id(c, s->fn.args[p].val.t);
    u32 ret_tid = spv_type_id(c, s->fn.ret);
    u32 fn_tid = spv_t_fn(c, ret_tid, ptids, nparams);
    u32 fn_id = spv_id(c);
    spv_name(c, fn_id, (const char *)s->name.data, s->name.len);

    spv_fn_rec rec = {fn_idx, fn_id, ret_tid, nparams, ptids};
    ns_array_push(c->fns, rec);
    c->fn_count = (i32)ns_array_length(c->fns);
    if (out_id) *out_id = fn_id;

    u32 *pids = (u32 *)malloc((szt)(nparams ? nparams : 1) * sizeof(u32));
    c->local_count = 0;
    ns_array_set_length(e->locals, 0);
    c->loop_depth = 0;
    spv_begin_fn(c, fn_id, fn_tid, ret_tid, s->fn.ret, ptids, nparams, pids);
    for (i32 p = 0; p < nparams; p++) {
        u32 lptr = spv_local_var(c, ptids[p]);
        spv_store(c, lptr, pids[p]);
        spv_push_local(c, s->fn.args[p].name, s->fn.args[p].val.t, lptr, 0, 0);
        ns_array_push(e->locals, ((ns_shader_local){.name = s->fn.args[p].name, .t = s->fn.args[p].val.t}));
    }
    free(pids);
    ns_return_void r = spv_emit_stmt(c, s->fn.body);
    spv_end_fn(c);
    ns_array_set_length(e->locals, 0);
    e->ctx = outer;
    return r;
}

static ns_return_void spv_emit_main_wrapper(spv_ctx *c, ns_shader_entry_desc *entry, u32 entry_fn_id, u32 *out_main_id) {
    ns_shader_emit *e = c->e;
    ns_symbol *s = &e->vm->symbols[entry->fn_index];
    u32 main_tid = spv_t_fn(c, c->t_void, ns_null, 0);
    u32 main_id = spv_id(c);
    *out_main_id = main_id;
    spv_name_c(c, main_id, "main");
    spv_begin_fn(c, main_id, main_tid, c->t_void, ns_type_void, ns_null, 0, ns_null);

    if (entry->stage == NS_SHADER_STAGE_COMPUTE) {
        u32 call_r = spv_id(c);
        spv_emit_op(&c->fn_body, SPV_OP_FUNCTION_CALL, 4);
        spv_buf_push(&c->fn_body, c->t_void);
        spv_buf_push(&c->fn_body, call_r);
        spv_buf_push(&c->fn_body, entry_fn_id);
        spv_end_fn(c);
        return ns_return_ok_void;
    }

    ns_symbol *in_st = ns_array_length(s->fn.args) > 0 ? &e->vm->symbols[ns_type_index(s->fn.args[0].val.t)] : ns_null;
    if (entry->stage == NS_SHADER_STAGE_VERTEX) {
        ns_symbol *io_st = &e->vm->symbols[ns_type_index(s->fn.ret)];
        u32 in_val = 0;
        if (in_st) {
            i32 nf = (i32)ns_array_length(in_st->st.fields);
            u32 *fvals = (u32 *)malloc((szt)(nf ? nf : 1) * sizeof(u32));
            for (i32 f = 0; f < nf; f++) {
                u32 ftid = spv_type_id(c, in_st->st.fields[f].t);
                u32 var = spv_global_var(c, SPV_SC_INPUT, ftid, ns_null);
                spv_dec1(c, var, SPV_DEC_LOCATION, (u32)f);
                char nm[128];
                snprintf(nm, sizeof(nm), "ns_in_%.*s", in_st->st.fields[f].name.len, in_st->st.fields[f].name.data);
                spv_name_c(c, var, nm);
                fvals[f] = spv_load(c, ftid, var);
            }
            u32 in_tid = spv_type_id(c, s->fn.args[0].val.t);
            in_val = spv_construct(c, in_tid, fvals, nf);
            free(fvals);
        }
        u32 io_tid = spv_type_id(c, s->fn.ret);
        u32 ret = in_st ? spv_call1(c, entry_fn_id, io_tid, in_val) : 0;
        if (!in_st) {
            ret = spv_id(c);
            spv_emit_op(&c->fn_body, SPV_OP_FUNCTION_CALL, 4);
            spv_buf_push(&c->fn_body, io_tid);
            spv_buf_push(&c->fn_body, ret);
            spv_buf_push(&c->fn_body, entry_fn_id);
        }
        u32 out_loc = 0;
        for (i32 f = 0, l = (i32)ns_array_length(io_st->st.fields); f < l; f++) {
            ns_struct_field *fld = &io_st->st.fields[f];
            u32 ftid = spv_type_id(c, fld->t);
            u32 fval = spv_extract(c, ftid, ret, (u32)f);
            if (ns_shader_is_position_field(e->vm, fld)) {
                u32 pptr = spv_ac1(c, spv_t_ptr(c, SPV_SC_OUTPUT, c->t_vec[4]), c->v_per_vertex, spv_ci(c, 0));
                spv_store(c, pptr, fval);
            } else {
                u32 var = spv_global_var(c, SPV_SC_OUTPUT, ftid, ns_null);
                spv_dec1(c, var, SPV_DEC_LOCATION, out_loc++);
                if (ns_shader_flat_io(e->vm, fld->t)) spv_dec0(c, var, SPV_DEC_FLAT);
                char nm[128];
                snprintf(nm, sizeof(nm), "ns_out_%.*s", fld->name.len, fld->name.data);
                spv_name_c(c, var, nm);
                spv_store(c, var, fval);
            }
        }
        spv_end_fn(c);
        return ns_return_ok_void;
    }

    // Fragment stage.
    i32 nf = in_st ? (i32)ns_array_length(in_st->st.fields) : 0;
    u32 *fvals = (u32 *)malloc((szt)(nf ? nf : 1) * sizeof(u32));
    u32 in_loc = 0;
    for (i32 f = 0; f < nf; f++) {
        ns_struct_field *fld = &in_st->st.fields[f];
        u32 ftid = spv_type_id(c, fld->t);
        if (ns_shader_is_position_field(e->vm, fld)) {
            if (!c->v_frag_coord) {
                c->v_frag_coord = spv_global_var(c, SPV_SC_INPUT, c->t_vec[4], "gl_FragCoord");
                spv_dec1(c, c->v_frag_coord, SPV_DEC_BUILTIN, SPV_BI_FRAG_COORD);
            }
            fvals[f] = spv_load(c, c->t_vec[4], c->v_frag_coord);
        } else {
            u32 var = spv_global_var(c, SPV_SC_INPUT, ftid, ns_null);
            spv_dec1(c, var, SPV_DEC_LOCATION, in_loc++);
            if (ns_shader_flat_io(e->vm, fld->t)) spv_dec0(c, var, SPV_DEC_FLAT);
            char nm[128];
            snprintf(nm, sizeof(nm), "ns_in_%.*s", fld->name.len, fld->name.data);
            spv_name_c(c, var, nm);
            fvals[f] = spv_load(c, ftid, var);
        }
    }
    u32 in_tid = spv_type_id(c, s->fn.args[0].val.t);
    u32 in_val = spv_construct(c, in_tid, fvals, nf);
    free(fvals);

    ns_bool is_void = ns_type_is(s->fn.ret, NS_TYPE_VOID);
    ns_bool mrt = !is_void && ns_type_is(s->fn.ret, NS_TYPE_STRUCT) &&
                  ns_shader_is_fragment_output(e->vm, (i32)ns_type_index(s->fn.ret));
    if (is_void) {
        spv_call1(c, entry_fn_id, c->t_void, in_val);
    } else if (mrt) {
        ns_symbol *out_st = &e->vm->symbols[ns_type_index(s->fn.ret)];
        u32 out_tid = spv_type_id(c, s->fn.ret);
        u32 ret = spv_call1(c, entry_fn_id, out_tid, in_val);
        for (i32 f = 0, l = (i32)ns_array_length(out_st->st.fields); f < l; f++) {
            ns_struct_field *fld = &out_st->st.fields[f];
            i32 target = ns_shader_fragment_target(fld->name);
            if (target >= 0) {
                u32 var = spv_global_var(c, SPV_SC_OUTPUT, c->t_vec[4], ns_null);
                spv_dec1(c, var, SPV_DEC_LOCATION, (u32)target);
                char nm[64];
                snprintf(nm, sizeof(nm), "ns_frag_color%d", target);
                spv_name_c(c, var, nm);
                spv_store(c, var, spv_extract(c, c->t_vec[4], ret, (u32)f));
            } else if (ns_shader_is_fragment_depth(fld)) {
                c->need_depth_replacing = true;
                c->v_frag_depth = spv_global_var(c, SPV_SC_OUTPUT, c->t_f32, "gl_FragDepth");
                spv_dec1(c, c->v_frag_depth, SPV_DEC_BUILTIN, SPV_BI_FRAG_DEPTH);
                spv_store(c, c->v_frag_depth, spv_extract(c, c->t_f32, ret, (u32)f));
            }
        }
    } else {
        u32 ret = spv_call1(c, entry_fn_id, c->t_vec[4], in_val);
        u32 var = spv_global_var(c, SPV_SC_OUTPUT, c->t_vec[4], "ns_frag_color");
        spv_dec1(c, var, SPV_DEC_LOCATION, 0u);
        spv_store(c, var, ret);
    }
    spv_end_fn(c);
    return ns_return_ok_void;
}

static ns_return_str ns_shader_emit_spirv(ns_shader_emit *e) {
    spv_ctx c = {0};
    c.e = e;
    c.next_id = 1u;
    ns_shader_entry_desc *entry = &e->entries[0];
    c.exec_model = entry->stage == NS_SHADER_STAGE_VERTEX   ? SPV_EXEC_VERTEX :
                   entry->stage == NS_SHADER_STAGE_FRAGMENT ? SPV_EXEC_FRAGMENT : SPV_EXEC_GL_COMPUTE;
    c.glsl_ext = spv_id(&c);
    spv_init_core_types(&c);
    spv_declare_globals(&c);
    spv_emit_builtin_helpers(&c);

    ns_return_void r = ns_return_ok_void;
    for (i32 i = 0, l = (i32)ns_array_length(e->fns); i < l; i++) {
        r = spv_emit_user_fn(&c, e->fns[i], ns_null);
        if (ns_return_is_error(r)) break;
    }
    u32 entry_fn_id = 0, main_id = 0;
    if (!ns_return_is_error(r)) r = spv_emit_user_fn(&c, entry->fn_index, &entry_fn_id);
    if (!ns_return_is_error(r)) r = spv_emit_main_wrapper(&c, entry, entry_fn_id, &main_id);

    ns_return_str out_ret = ns_return_change_type(str, r);
    if (!ns_return_is_error(r)) {
        // Assemble final SPIR-V module in logical section order.
        spv_buf mod = {0};
        spv_buf_push(&mod, NS_SPIRV_MAGIC);
        spv_buf_push(&mod, NS_SPIRV_VERSION);
        spv_buf_push(&mod, 0u); // generator
        spv_buf_push(&mod, c.next_id);
        spv_buf_push(&mod, 0u); // schema

        // Capabilities
        spv_emit_op(&mod, SPV_OP_CAPABILITY, 2);
        spv_buf_push(&mod, SPV_CAP_SHADER);
        if (c.need_image_query) {
            spv_emit_op(&mod, SPV_OP_CAPABILITY, 2);
            spv_buf_push(&mod, SPV_CAP_IMAGE_QUERY);
        }
        if (c.need_ext_img_fmt) {
            spv_emit_op(&mod, SPV_OP_CAPABILITY, 2);
            spv_buf_push(&mod, SPV_CAP_STORAGE_IMAGE_EXTENDED_FORMATS);
        }
        // ExtInstImport
        i32 gsw = spv_str_words(12);
        spv_emit_op(&mod, SPV_OP_EXT_INST_IMPORT, 2 + gsw);
        spv_buf_push(&mod, c.glsl_ext);
        spv_emit_str(&mod, "GLSL.std.450", 12);
        // MemoryModel
        spv_emit_op(&mod, SPV_OP_MEMORY_MODEL, 3);
        spv_buf_push(&mod, SPV_ADDR_LOGICAL);
        spv_buf_push(&mod, SPV_MEM_GLSL450);
        // EntryPoint
        i32 msw = spv_str_words(4);
        spv_emit_op(&mod, SPV_OP_ENTRY_POINT, 3 + msw + c.iface_count);
        spv_buf_push(&mod, c.exec_model);
        spv_buf_push(&mod, main_id);
        spv_emit_str(&mod, "main", 4);
        for (i32 i = 0; i < c.iface_count; i++) spv_buf_push(&mod, c.iface[i]);
        // ExecutionMode
        if (c.exec_model == SPV_EXEC_FRAGMENT) {
            spv_emit_op(&mod, SPV_OP_EXECUTION_MODE, 3);
            spv_buf_push(&mod, main_id);
            spv_buf_push(&mod, SPV_MODE_ORIGIN_UPPER_LEFT);
            if (c.need_depth_replacing) {
                spv_emit_op(&mod, SPV_OP_EXECUTION_MODE, 3);
                spv_buf_push(&mod, main_id);
                spv_buf_push(&mod, SPV_MODE_DEPTH_REPLACING);
            }
        } else if (c.exec_model == SPV_EXEC_GL_COMPUTE) {
            spv_emit_op(&mod, SPV_OP_EXECUTION_MODE, 6);
            spv_buf_push(&mod, main_id);
            spv_buf_push(&mod, SPV_MODE_LOCAL_SIZE);
            spv_buf_push(&mod, NS_WORKGROUP_X);
            spv_buf_push(&mod, NS_WORKGROUP_Y);
            spv_buf_push(&mod, NS_WORKGROUP_Z);
        }
        spv_buf_append(&mod, &c.names);
        spv_buf_append(&mod, &c.decs);
        spv_buf_append(&mod, &c.types);
        spv_buf_append(&mod, &c.funcs);

        char *enc = ns_null;
        size_t enc_len = 0;
        if (ns_spirv_encode(mod.data, (size_t)mod.len, &enc, &enc_len)) {
            ns_str res = {.data = ns_null, .len = 0, .dynamic = true};
            ns_str_append_len(&res, (const i8 *)enc, (i32)enc_len);
            free(enc);
            out_ret = ns_return_ok(str, res);
        } else {
            out_ret = ns_return_error(str, ns_code_loc_nil, NS_ERR_EVAL, "spirv: failed to encode module.");
        }
        spv_buf_free(&mod);
    }

    spv_buf_free(&c.caps);
    spv_buf_free(&c.ext);
    spv_buf_free(&c.entry);
    spv_buf_free(&c.modes);
    spv_buf_free(&c.names);
    spv_buf_free(&c.decs);
    spv_buf_free(&c.types);
    spv_buf_free(&c.funcs);
    spv_buf_free(&c.fn_vars);
    spv_buf_free(&c.fn_body);
    free(c.type_cache);
    free(c.const_cache);
    free(c.iface);
    ns_array_free(c.v_storage);
    ns_array_free(c.storage_ids);
    for (i32 i = 0; i < c.fn_count; i++) free(c.fns[i].param_tids);
    ns_array_free(c.fns);
    free(c.locals);
    free(c.loops);
    return out_ret;
}
