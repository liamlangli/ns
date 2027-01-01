#include "ns_ssa.h"
#include "ns_os.h"
#include "ns_vm.h"
#include "ns_shader.h"
#include "ns_profile.h"
#include "ns_incremental.h"

typedef struct ns_ssa_binding {
    ns_str name;
    i32 value;
    ns_type type;
    ns_value literal;
} ns_ssa_binding;

typedef struct ns_ssa_global_const {
    ns_str name;
    ns_token_t token;
    ns_type type;
} ns_ssa_global_const;

typedef struct {
    u8 *bytes;
    int length;
} ns_ssa_shader_input;

typedef struct ns_ssa_shader_cache {
    i32 fn_index;
    ns_shader_target target;
    ns_shader_stage stage;
    ns_str source;
} ns_ssa_shader_cache;

typedef struct ns_ssa_loop_ctx {
    i32 break_block;
    i32 continue_block;
    i32 phi_block; /* header whose phis must be flushed on break */
    ns_str for_iter; /* range or foreach index: continue increments it */
    i32 for_iter_slot;
    i32 foreach_subject;
    ns_str foreach_elem;
    i32 foreach_stride;    /* >0: write the loop var back through ARRAY_STORE */
    i32 foreach_field_off; /* >=0: write the loop var back to subject.value */
} ns_ssa_loop_ctx;

static ns_ssa_loop_ctx ns_ssa_loop_ctx_init(i32 break_block, i32 continue_block) {
    return (ns_ssa_loop_ctx){
        .break_block = break_block,
        .continue_block = continue_block,
        .phi_block = continue_block,
        .for_iter = ns_str_null,
        .for_iter_slot = -1,
        .foreach_subject = -1,
        .foreach_elem = ns_str_null,
        .foreach_stride = 0,
        .foreach_field_off = -1,
    };
}

typedef struct ns_ssa_capture {
    ns_str name;
    i32 offset;
    ns_type type;
    i32 loaded; /* the value read from the env on entry */
} ns_ssa_capture;

// One parameter waiting to be bound, so that binding - which may allocate a
// box - happens after every PARAM has taken its argument out of its register.
typedef struct ns_ssa_param_box {
    ns_str name;
    i32 value;
    ns_type type;
    i32 ast;
} ns_ssa_param_box;

typedef struct ns_ssa_builder {
    ns_ast_ctx *ctx;
    ns_vm *vm;
    ns_ssa_module *m;
    ns_ssa_fn *fn;
    i32 block;
    i32 next_value;
    ns_ssa_binding *env;
    ns_ssa_global_const *globals;
    ns_ssa_shader_cache *shader_cache;
#ifdef NS_INCREMENTAL_DARWIN
    const char *incremental;
    ns_inc_digest interface_key;
    i32 shader_hits, shader_misses;
    i32 *body_imports, *body_blocks;
    ns_bool track_body, fresh_body;
#endif
    ns_str *import_seen;
    ns_ssa_loop_ctx *loops;
    i32 capture_env;
    ns_ssa_capture *captures;
    ns_str *ref_names;
    ns_str *local_ref_names;
    ns_str *shader_only;
    ns_return_str fold_error;
    // Lowering for the browser: WGSL shader metadata and the wasm32 struct
    // layout instead of the host C layout for lib-declared structs.
    ns_bool wasm_target;
} ns_ssa_builder;

static f64 ns_ssa_profile_begin(ns_str name, ns_str lib) {
    if (!ns_profile.enabled) return 0.0;
    f64 start_ms = ns_profile_now_ms();
    ns_profile_scope_enter(name, lib);
    return start_ms;
}

static void ns_ssa_profile_end(ns_str name, ns_str lib, f64 start_ms) {
    if (!ns_profile.enabled || start_ms == 0.0) return;
    ns_profile_record_scope(name, lib, 0, start_ms, ns_profile_now_ms() - start_ms);
}

static f64 ns_ssa_profile_phase_begin(const char *name) {
    return ns_ssa_profile_begin(ns_str_cstr((i8 *)name), ns_str_cstr("compiler.ssa"));
}

static void ns_ssa_profile_phase_end(const char *name, f64 start_ms) {
    ns_ssa_profile_end(ns_str_cstr((i8 *)name), ns_str_cstr("compiler.ssa"), start_ms);
}

#define NS_SSA_INST_INIT(kind, ast_i) ((ns_ssa_inst){ \
    .op = (kind), \
    .dst = -1, \
    .a = -1, \
    .b = -1, \
    .c = -1, \
    .target0 = -1, \
    .target1 = -1, \
    .ast = (ast_i), \
    .type = ns_type_unknown, \
    .name = ns_str_null, \
    .module = ns_str_null, \
    .token = (ns_token_t){0}, \
})

static i32 ns_ssa_lower_expr(ns_ssa_builder *b, i32 i);
static void ns_ssa_lower_stmt(ns_ssa_builder *b, i32 i);
static void ns_ssa_lower_compound(ns_ssa_builder *b, i32 i);
static i32 ns_ssa_emit_i32_const(ns_ssa_builder *b, i32 n, i32 ast);
static i32 ns_ssa_env_get_value(ns_ssa_binding *env, ns_str name, i32 fallback);
static ns_type ns_ssa_value_type(ns_ssa_builder *b, i32 value);
static i32 ns_ssa_wasm32_size(ns_ssa_builder *b, ns_type type);
static i32 ns_ssa_wasm32_align(i32 offset, i32 size);
static i32 ns_ssa_wasm32_field_offset(ns_ssa_builder *b, ns_symbol *st, i32 field);
static i32 ns_ssa_struct_field_size(ns_ssa_builder *b, ns_symbol *st, i32 field);
static i32 ns_ssa_clone_struct(ns_ssa_builder *b, i32 value, i32 ast);
static i32 ns_ssa_coerce_number(ns_ssa_builder *b, i32 value, ns_type target, i32 ast);
static i32 ns_ssa_global_index(ns_ssa_builder *b, ns_str name);
static i32 ns_ssa_env_find(ns_ssa_binding *env, ns_str name);
static i32 ns_ssa_emit_value(ns_ssa_builder *b, ns_ssa_op op, i32 a, i32 c,
                             ns_type t, ns_str name, ns_token_t token, i32 ast);
static void ns_ssa_env_bind(ns_ssa_builder *b, ns_str name, i32 value, ns_type t);
static void ns_ssa_flush_captures(ns_ssa_builder *b, i32 ast);
static ns_str ns_ssa_ensure_block_fn(ns_ssa_builder *b, i32 symbol_index);
static i32 ns_ssa_named_fn_value(ns_ssa_builder *b, ns_symbol *sym, i32 ast);
static i32 ns_ssa_emit_i32_const(ns_ssa_builder *b, i32 n, i32 ast);
static i32 ns_ssa_emit_named_call(ns_ssa_builder *b, const char *name, i32 *args, i32 nargs,
                                 ns_type ret, i32 ast);
static void ns_ssa_emit_store_off(ns_ssa_builder *b, i32 obj, i32 val, i32 off, ns_type t, i32 ast);

static ns_type ns_ssa_type_from_token(ns_token_type t) {
    switch (t) {
    case NS_TOKEN_TYPE_I8: return ns_type_i8;
    case NS_TOKEN_TYPE_I16: return ns_type_i16;
    case NS_TOKEN_TYPE_I32: return ns_type_i32;
    case NS_TOKEN_TYPE_I64: return ns_type_i64;
    case NS_TOKEN_TYPE_U8: return ns_type_u8;
    case NS_TOKEN_TYPE_U16: return ns_type_u16;
    case NS_TOKEN_TYPE_U32: return ns_type_u32;
    case NS_TOKEN_TYPE_U64: return ns_type_u64;
    case NS_TOKEN_TYPE_FP4: return ns_type_fp4;
    case NS_TOKEN_TYPE_F32: return ns_type_f32;
    case NS_TOKEN_TYPE_F64: return ns_type_f64;
    case NS_TOKEN_TYPE_BOOL: return ns_type_bool;
    case NS_TOKEN_TYPE_STR: return ns_type_str;
    case NS_TOKEN_TYPE_VOID: return ns_type_void;
    default: return ns_type_unknown;
    }
}

static ns_type ns_ssa_type_from_label(ns_ssa_builder *b, i32 type_label_ast) {
    if (type_label_ast <= 0) return ns_type_unknown;
    ns_ast_t *n = &b->ctx->nodes[type_label_ast];
    if (n->type != NS_AST_TYPE_LABEL) return ns_type_unknown;
    if (n->type_label.is_fn || n->type_label.is_array) return ns_type_unknown;
    ns_type t = ns_ssa_type_from_token(n->type_label.name.type);
    if (!ns_type_is(t, NS_TYPE_UNKNOWN)) return t;
    ns_symbol *s = ns_vm_find_symbol(b->vm, n->type_label.name.val, false);
    if (s && s->type == NS_SYMBOL_ENUM) return s->en.underlying;
    if (s && s->type == NS_SYMBOL_STRUCT) return s->st.st.t;
    if (s && s->type == NS_SYMBOL_UNION) return s->un.t;
    if (s && s->type == NS_SYMBOL_CONTAINER) return s->ct.t;
    if (s && s->type == NS_SYMBOL_FN) return s->fn.fn.t;
    return ns_type_unknown;
}

static ns_ast_t *ns_ssa_unwrap_expr(ns_ssa_builder *b, i32 i) {
    if (i <= 0) return ns_null;
    ns_ast_t *n = &b->ctx->nodes[i];
    while (n->type == NS_AST_EXPR) n = &b->ctx->nodes[n->expr.body];
    return n;
}

static i32 ns_ssa_ref_identifier(ns_ssa_builder *b, i32 i) {
    ns_ast_t *n = ns_ssa_unwrap_expr(b, i);
    if (!n || n->type != NS_AST_PRIMARY_EXPR ||
        n->primary_expr.token.type != NS_TOKEN_IDENTIFIER) return -1;
    ns_str name = n->primary_expr.token.val;
    i32 local = ns_ssa_env_find(b->env, name);
    if (local >= 0 && ns_type_is_ref(b->env[local].type)) {
        return b->env[local].value;
    }
    i32 global = ns_ssa_global_index(b, name);
    if (local < 0 && global >= 0 && ns_type_is_ref(b->m->globals[global].type)) {
        return ns_ssa_emit_value(b, NS_SSA_OP_GLOBAL_GET, -1, global,
                                 b->m->globals[global].type, name,
                                 n->primary_expr.token, i);
    }
    return -1;
}

static ns_symbol *ns_ssa_enum_from_expr(ns_ssa_builder *b, i32 i) {
    ns_ast_t *n = ns_ssa_unwrap_expr(b, i);
    if (!n || n->type != NS_AST_PRIMARY_EXPR || n->primary_expr.token.type != NS_TOKEN_IDENTIFIER) return ns_null;
    ns_symbol *s = ns_vm_find_symbol(b->vm, n->primary_expr.token.val, false);
    return s && s->type == NS_SYMBOL_ENUM ? s : ns_null;
}

static ns_str ns_ssa_enum_literal(ns_ssa_builder *b, ns_symbol *s, u64 value) {
    char buf[32];
    i32 len;
    ns_type t = s->en.underlying;
    if (ns_type_is(t, NS_TYPE_I8) || ns_type_is(t, NS_TYPE_I16) ||
        ns_type_is(t, NS_TYPE_I32) || ns_type_is(t, NS_TYPE_I64)) {
        len = snprintf(buf, sizeof(buf), "%lld", (long long)(i64)value);
    } else {
        len = snprintf(buf, sizeof(buf), "%llu", (unsigned long long)value);
    }
    ns_str owned = ns_str_range(ns_malloc((szt)len + 1), len);
    memcpy(owned.data, buf, (szt)len + 1);
    ns_array_push(b->m->owned_strings, owned);
    return owned;
}

ns_str ns_ssa_op_to_string(ns_ssa_op op) {
    switch (op) {
        ns_str_case(NS_SSA_OP_UNKNOWN)
        ns_str_case(NS_SSA_OP_UNDEF)
        ns_str_case(NS_SSA_OP_CONST)
        ns_str_case(NS_SSA_OP_PARAM)
        ns_str_case(NS_SSA_OP_COPY)
        ns_str_case(NS_SSA_OP_PHI)
        ns_str_case(NS_SSA_OP_CAST)
        ns_str_case(NS_SSA_OP_CALL)
        ns_str_case(NS_SSA_OP_ARG)
        ns_str_case(NS_SSA_OP_GLOBAL_GET)
        ns_str_case(NS_SSA_OP_GLOBAL_SET)
        ns_str_case(NS_SSA_OP_ALLOC)
        ns_str_case(NS_SSA_OP_CLONE)
        ns_str_case(NS_SSA_OP_SCOPE_ENTER)
        ns_str_case(NS_SSA_OP_SCOPE_LEAVE)
        ns_str_case(NS_SSA_OP_PIN)
        ns_str_case(NS_SSA_OP_LOAD)
        ns_str_case(NS_SSA_OP_STORE)
        ns_str_case(NS_SSA_OP_ARRAY_NEW)
        ns_str_case(NS_SSA_OP_ARRAY_STORE)
        ns_str_case(NS_SSA_OP_MEMBER)
        ns_str_case(NS_SSA_OP_INDEX)
        ns_str_case(NS_SSA_OP_NEG)
        ns_str_case(NS_SSA_OP_NOT)
        ns_str_case(NS_SSA_OP_ADD)
        ns_str_case(NS_SSA_OP_SUB)
        ns_str_case(NS_SSA_OP_MUL)
        ns_str_case(NS_SSA_OP_DIV)
        ns_str_case(NS_SSA_OP_MOD)
        ns_str_case(NS_SSA_OP_SHL)
        ns_str_case(NS_SSA_OP_SHR)
        ns_str_case(NS_SSA_OP_BAND)
        ns_str_case(NS_SSA_OP_BOR)
        ns_str_case(NS_SSA_OP_BXOR)
        ns_str_case(NS_SSA_OP_AND)
        ns_str_case(NS_SSA_OP_OR)
        ns_str_case(NS_SSA_OP_EQ)
        ns_str_case(NS_SSA_OP_NE)
        ns_str_case(NS_SSA_OP_LT)
        ns_str_case(NS_SSA_OP_LE)
        ns_str_case(NS_SSA_OP_GT)
        ns_str_case(NS_SSA_OP_GE)
        ns_str_case(NS_SSA_OP_ASSERT)
        ns_str_case(NS_SSA_OP_BR)
        ns_str_case(NS_SSA_OP_JMP)
        ns_str_case(NS_SSA_OP_RET)
        ns_str_case(NS_SSA_OP_TRAP)
        ns_str_case(NS_SSA_OP_FNADDR)
    default:
        return ns_str_cstr("NS_SSA_OP_UNKNOWN");
    }
}

static i32 ns_ssa_new_value(ns_ssa_builder *b) {
    i32 v = b->next_value;
    b->next_value++;
    return v;
}

static i32 ns_ssa_new_block(ns_ssa_builder *b, i32 ast) {
    ns_ssa_block block = {0};
    block.id = (i32)ns_array_length(b->fn->blocks);
    block.ast = ast;
    ns_array_push(b->fn->blocks, block);
    return block.id;
}

static void ns_ssa_connect(ns_ssa_builder *b, i32 from, i32 to) {
    ns_array_push(b->fn->blocks[from].succs, to);
    ns_array_push(b->fn->blocks[to].preds, from);
}

i32 ns_ssa_phi_incoming(ns_ssa_inst *phi, i32 pred) {
    if (!phi) return -1;
    for (i32 i = 0, l = (i32)ns_array_length(phi->phi_edges); i < l; ++i) {
        if (phi->phi_edges[i].pred == pred) return phi->phi_edges[i].value;
    }
    if (phi->target0 == pred) return phi->a;
    if (phi->target1 == pred) return phi->b;
    return -1;
}

void ns_ssa_phi_set_incoming(ns_ssa_inst *phi, i32 pred, i32 value) {
    if (!phi) return;
    for (i32 i = 0, l = (i32)ns_array_length(phi->phi_edges); i < l; ++i) {
        if (phi->phi_edges[i].pred == pred) {
            phi->phi_edges[i].value = value;
            if (phi->target0 == pred) phi->a = value;
            if (phi->target1 == pred) phi->b = value;
            return;
        }
    }
    ns_ssa_phi_edge edge = {.pred = pred, .value = value};
    ns_array_push(phi->phi_edges, edge);
    if (phi->target0 < 0 || phi->target0 == pred) {
        phi->target0 = pred;
        phi->a = value;
    } else if (phi->target1 < 0 || phi->target1 == pred) {
        phi->target1 = pred;
        phi->b = value;
    }
}

static void ns_ssa_note_use(i32 *last, i32 *def_block, i32 *def_idx, i32 nvalues,
                            i32 v, i32 block, i32 at) {
    if (v < 0 || v >= nvalues || last[v] == NS_SSA_LIVE_OUT) return;
    if (def_block[v] != block || at < def_idx[v]) { last[v] = NS_SSA_LIVE_OUT; return; }
    if (at > last[v]) last[v] = at;
}

static void ns_ssa_note_phi_use(ns_ssa_fn *fn, i32 *last, i32 *def_block, i32 *def_idx,
                                i32 nvalues, i32 v, i32 pred) {
    if (v < 0 || v >= nvalues) return;
    if (pred < 0 || pred >= (i32)ns_array_length(fn->blocks)) { last[v] = NS_SSA_LIVE_OUT; return; }
    i32 end = (i32)ns_array_length(fn->blocks[pred].insts);
    ns_ssa_note_use(last, def_block, def_idx, nvalues, v, pred, end);
}

i32 *ns_ssa_last_uses(ns_ssa_fn *fn, i32 nvalues) {
    i32 *last = NULL;
    i32 *def_block = NULL;
    i32 *def_idx = NULL;
    ns_array_set_length(last, nvalues);
    ns_array_set_length(def_block, nvalues);
    ns_array_set_length(def_idx, nvalues);
    for (i32 v = 0; v < nvalues; ++v) { last[v] = -1; def_block[v] = -1; def_idx[v] = 0; }
    for (i32 bi = 0, bl = (i32)ns_array_length(fn->blocks); bi < bl; ++bi) {
        ns_ssa_block *bb = &fn->blocks[bi];
        for (i32 ii = 0, il = (i32)ns_array_length(bb->insts); ii < il; ++ii) {
            i32 d = fn->insts[bb->insts[ii]].dst;
            if (d < 0 || d >= nvalues) continue;
            // A value defined twice is not SSA; keep it in its slot.
            if (def_block[d] >= 0) last[d] = NS_SSA_LIVE_OUT;
            def_block[d] = bi;
            def_idx[d] = ii;
        }
    }
    for (i32 v = 0; v < nvalues; ++v) {
        if (def_block[v] < 0) last[v] = NS_SSA_LIVE_OUT;
    }
    for (i32 bi = 0, bl = (i32)ns_array_length(fn->blocks); bi < bl; ++bi) {
        ns_ssa_block *bb = &fn->blocks[bi];
        i32 il = (i32)ns_array_length(bb->insts);
        for (i32 ii = 0; ii < il; ++ii) {
            ns_ssa_inst *inst = &fn->insts[bb->insts[ii]];
            if (inst->op == NS_SSA_OP_PHI) {
                // Read by the edge copies of the predecessor, past its last
                // instruction.
                ns_ssa_note_phi_use(fn, last, def_block, def_idx, nvalues, inst->a, inst->target0);
                ns_ssa_note_phi_use(fn, last, def_block, def_idx, nvalues, inst->b, inst->target1);
                for (i32 e = 0, el = (i32)ns_array_length(inst->phi_edges); e < el; ++e) {
                    ns_ssa_note_phi_use(fn, last, def_block, def_idx, nvalues,
                                        inst->phi_edges[e].value, inst->phi_edges[e].pred);
                }
                continue;
            }
            i32 at = ii;
            if (inst->op == NS_SSA_OP_ARG) {
                // A call collects its arguments again when it is emitted.
                for (i32 k = ii + 1; k < il; ++k) {
                    if (fn->insts[bb->insts[k]].op == NS_SSA_OP_CALL) { at = k; break; }
                }
            }
            ns_ssa_note_use(last, def_block, def_idx, nvalues, inst->a, bi, at);
            ns_ssa_note_use(last, def_block, def_idx, nvalues, inst->b, bi, at);
            if (inst->op == NS_SSA_OP_ARRAY_STORE) {
                ns_ssa_note_use(last, def_block, def_idx, nvalues, inst->target0, bi, at);
            }
        }
    }
    ns_array_free(def_block);
    ns_array_free(def_idx);
    return last;
}

static i32 ns_ssa_emit_raw(ns_ssa_builder *b, ns_ssa_inst inst) {
    i32 idx = (i32)ns_array_length(b->fn->insts);
    ns_array_push(b->fn->insts, inst);
    ns_array_push(b->fn->blocks[b->block].insts, idx);
    if (inst.op == NS_SSA_OP_BR || inst.op == NS_SSA_OP_JMP || inst.op == NS_SSA_OP_RET || inst.op == NS_SSA_OP_TRAP) {
        b->fn->blocks[b->block].terminated = true;
    }
    return idx;
}

static i32 ns_ssa_emit_value(ns_ssa_builder *b, ns_ssa_op op, i32 a, i32 c, ns_type t, ns_str name, ns_token_t token, i32 ast) {
    i32 dst = ns_ssa_new_value(b);
    ns_ssa_inst inst = NS_SSA_INST_INIT(op, ast);
    inst.dst = dst;
    inst.a = a;
    inst.c = c;
    inst.type = t;
    inst.name = name;
    inst.token = token;
    ns_ssa_emit_raw(b, inst);
    return dst;
}

static void ns_ssa_emit_branch(ns_ssa_builder *b, i32 cond, i32 if_true, i32 if_false, i32 ast) {
    ns_ssa_inst inst = NS_SSA_INST_INIT(NS_SSA_OP_BR, ast);
    inst.a = cond;
    inst.target0 = if_true;
    inst.target1 = if_false;
    inst.type = ns_type_void;
    ns_ssa_emit_raw(b, inst);
    ns_ssa_connect(b, b->block, if_true);
    ns_ssa_connect(b, b->block, if_false);
}

static void ns_ssa_emit_jump(ns_ssa_builder *b, i32 target, i32 ast) {
    ns_ssa_inst inst = NS_SSA_INST_INIT(NS_SSA_OP_JMP, ast);
    inst.target0 = target;
    inst.type = ns_type_void;
    ns_ssa_emit_raw(b, inst);
    ns_ssa_connect(b, b->block, target);
}

static const char *ns_ssa_cstr(ns_ssa_builder *b, ns_str s) {
    if (s.len == 0) return "";
    if (s.data && s.data[s.len] == 0) return s.data;
    ns_str owned = ns_str_range(ns_malloc((szt)s.len + 1), s.len);
    if (s.len > 0) memcpy(owned.data, s.data, (szt)s.len);
    owned.data[s.len] = 0;
    ns_array_push(b->m->owned_strings, owned);
    return owned.data;
}

static ns_str ns_ssa_to_str_symbol_name(ns_ssa_builder *b, ns_type t) {
    ns_symbol *s = ns_vm_find_fn_overload(b->vm, ns_str_cstr("to_str"), 1, t, true);
    if (s && s->type == NS_SYMBOL_FN && ns_type_is(s->fn.ret, NS_TYPE_STRING) &&
        !s->fn.fn.t.ref && s->fn.fn_type != NS_FN_ASYNC) {
        return s->name;
    }
    return ns_str_null;
}

static ns_str ns_ssa_ops_fn_name(ns_ssa_builder *b, ns_ast_t *n) {
    ns_ast_t *l = &b->ctx->nodes[n->ops_fn_def.left];
    ns_ast_t *r = &b->ctx->nodes[n->ops_fn_def.right];
    ns_type lt = ns_ssa_type_from_label(b, l->arg.type);
    ns_type rt = ns_ssa_type_from_label(b, r->arg.type);
    ns_str ln = ns_vm_get_type_name(b->vm, lt);
    ns_str rn = ns_vm_get_type_name(b->vm, rt);
    ns_str name = ns_ops_override_name(ln, rn, n->ops_fn_def.ops);
    if (name.data) ns_array_push(b->m->owned_strings, name);
    return name.len > 0 ? name : n->ops_fn_def.ops.val;
}

static ns_str ns_ssa_fresh_name(ns_ssa_builder *b, const char *prefix) {
    char buf[40];
    i32 n = snprintf(buf, sizeof(buf), "%s%d", prefix, b->next_value);
    if (n < 0) n = 0;
    ns_str owned = ns_str_range(ns_malloc((szt)n + 1), n);
    memcpy(owned.data, buf, (szt)n + 1);
    ns_array_push(b->m->owned_strings, owned);
    return owned;
}

static i32 ns_ssa_emit_add_i32(ns_ssa_builder *b, i32 v, i32 n, ns_str name, i32 ast) {
    i32 c = ns_ssa_emit_i32_const(b, n, ast);
    i32 dst = ns_ssa_emit_value(b, NS_SSA_OP_ADD, v, -1, ns_type_i32, name, (ns_token_t){0}, ast);
    b->fn->insts[ns_array_last(b->fn->blocks[b->block].insts)[0]].b = c;
    return dst;
}

static i32 ns_ssa_emit_lt(ns_ssa_builder *b, i32 lhs, i32 rhs, i32 ast) {
    i32 dst = ns_ssa_emit_value(b, NS_SSA_OP_LT, lhs, -1, ns_type_bool, ns_str_null, (ns_token_t){0}, ast);
    b->fn->insts[ns_array_last(b->fn->blocks[b->block].insts)[0]].b = rhs;
    return dst;
}

static i32 ns_ssa_emit_index(ns_ssa_builder *b, i32 table, i32 idx, i32 stride, ns_type elem, i32 ast) {
    i32 dst = ns_ssa_emit_value(b, NS_SSA_OP_INDEX, table, stride, elem, ns_str_null, (ns_token_t){0}, ast);
    b->fn->insts[ns_array_last(b->fn->blocks[b->block].insts)[0]].b = idx;
    return dst;
}

static void ns_ssa_foreach_writeback(ns_ssa_builder *b, ns_ssa_loop_ctx *loop, i32 ast) {
    if (loop->foreach_subject < 0 || loop->foreach_elem.len == 0) return;
    i32 elem = ns_ssa_env_get_value(b->env, loop->foreach_elem, -1);
    if (elem < 0) return;
    ns_type et = ns_ssa_value_type(b, elem);
    i32 subject = loop->foreach_subject;
    if (loop->foreach_stride > 0 && loop->for_iter.len > 0) {
        i32 idx = ns_ssa_env_get_value(b->env, loop->for_iter, -1);
        if (idx < 0) return;
        ns_ssa_inst store = NS_SSA_INST_INIT(NS_SSA_OP_ARRAY_STORE, ast);
        store.a = subject;
        store.b = elem;
        store.target0 = idx;
        store.c = loop->foreach_stride;
        store.type = et;
        ns_ssa_emit_raw(b, store);
    }
    if (loop->foreach_field_off >= 0) {
        ns_ssa_inst store = NS_SSA_INST_INIT(NS_SSA_OP_STORE, ast);
        store.a = subject;
        store.b = elem;
        store.c = loop->foreach_field_off;
        store.target0 = ns_ssa_wasm32_size(b, et);
        store.type = et;
        ns_ssa_emit_raw(b, store);
    }
}

static void ns_ssa_loop_flush_phis(ns_ssa_builder *b, i32 header) {
    if (header < 0 || header >= (i32)ns_array_length(b->fn->blocks)) return;
    ns_ssa_block *hb = &b->fn->blocks[header];
    i32 env_len = (i32)ns_array_length(b->env);
    for (i32 hi = 0, hl = (i32)ns_array_length(hb->insts); hi < hl; ++hi) {
        ns_ssa_inst *phi = &b->fn->insts[hb->insts[hi]];
        if (phi->op != NS_SSA_OP_PHI) break;
        i32 src = (hi < env_len) ? b->env[hi].value : -1;
        if (src < 0 || src == phi->dst) continue;
        ns_ssa_inst copy = NS_SSA_INST_INIT(NS_SSA_OP_COPY, phi->ast);
        copy.dst = phi->dst;
        copy.a = src;
        copy.type = phi->type;
        copy.name = phi->name;
        ns_ssa_emit_raw(b, copy);
    }
}

static void ns_ssa_foreach_assign_writeback(ns_ssa_builder *b, ns_str name, i32 ast) {
    for (i32 i = (i32)ns_array_length(b->loops) - 1; i >= 0; --i) {
        ns_ssa_loop_ctx *loop = &b->loops[i];
        if (loop->foreach_elem.len > 0 && ns_str_equals(loop->foreach_elem, name)) {
            ns_ssa_foreach_writeback(b, loop, ast);
            return;
        }
    }
}

static i32 ns_ssa_lower_struct_ctor(ns_ssa_builder *b, ns_ast_t *n, ns_symbol *st, i32 ast) {
    i32 object = ns_ssa_emit_value(b, NS_SSA_OP_ALLOC, -1, ns_ssa_wasm32_size(b, st->st.st.t),
                                   st->st.st.t, st->name, (ns_token_t){0}, ast);
    i32 next = n->next;
    i32 nfields = (i32)ns_array_length(st->st.fields);
    for (i32 fi = 0; fi < n->call_expr.arg_count && fi < nfields && next > 0; ++fi) {
        i32 val = ns_ssa_lower_expr(b, next);
        val = ns_ssa_clone_struct(b, val, next);
        val = ns_ssa_coerce_number(b, val, st->st.fields[fi].t, next);
        ns_ssa_inst store = NS_SSA_INST_INIT(NS_SSA_OP_STORE, next);
        store.a = object;
        store.b = val;
        store.c = ns_ssa_wasm32_field_offset(b, st, fi);
        store.target0 = ns_ssa_struct_field_size(b, st, fi);
        store.type = st->st.fields[fi].t;
        ns_ssa_emit_raw(b, store);
        next = b->ctx->nodes[next].next;
    }
    return object;
}

static i32 ns_ssa_emit_i32_const(ns_ssa_builder *b, i32 n, i32 ast) {
    char text[24];
    i32 len = snprintf(text, sizeof(text), "%d", n);
    ns_str owned = ns_str_range(ns_malloc((szt)len + 1), len);
    memcpy(owned.data, text, (szt)len + 1);
    ns_array_push(b->m->owned_strings, owned);
    return ns_ssa_emit_value(b, NS_SSA_OP_CONST, -1, -1, ns_type_i32, owned,
                             (ns_token_t){.type = NS_TOKEN_INT_LITERAL, .val = owned}, ast);
}

static i32 ns_ssa_emit_named_call(ns_ssa_builder *b, const char *name, i32 *args, i32 nargs,
                                  ns_type ret, i32 ast) {
    for (i32 i = 0; i < nargs; ++i) {
        ns_ssa_inst arg = NS_SSA_INST_INIT(NS_SSA_OP_ARG, ast);
        arg.a = args[i];
        ns_ssa_emit_raw(b, arg);
    }
    return ns_ssa_emit_value(b, NS_SSA_OP_CALL, -1, nargs, ret, ns_str_cstr((i8 *)name),
                             (ns_token_t){0}, ast);
}

static i32 ns_ssa_map_flags(ns_ssa_builder *b, ns_type t) {
    i32 flags = ns_type_is(t, NS_TYPE_SET) ? 1 : 0;
    i32 idx = ns_type_index(t);
    if (idx >= 0 && idx < (i32)ns_array_length(b->vm->symbols)) {
        ns_type key = b->vm->symbols[idx].ct.key;
        ns_type val = b->vm->symbols[idx].ct.val;
        if (ns_type_is(key, NS_TYPE_STRING)) flags |= 2;
        if (ns_type_is(val, NS_TYPE_STRING)) flags |= 4;
    }
    return flags;
}

static void ns_ssa_emit_ret(ns_ssa_builder *b, i32 value, i32 ast) {
    ns_ssa_flush_captures(b, ast);
    ns_ssa_inst inst = NS_SSA_INST_INIT(NS_SSA_OP_RET, ast);
    inst.a = value;
    inst.type = ns_type_void;
    ns_ssa_emit_raw(b, inst);
}

static i32 ns_ssa_env_find(ns_ssa_binding *env, ns_str name) {
    for (i32 i = (i32)ns_array_length(env) - 1; i >= 0; --i) {
        if (ns_str_equals(env[i].name, name)) {
            return i;
        }
    }
    return -1;
}

static ns_ssa_binding *ns_ssa_env_clone(ns_ssa_binding *env) {
    ns_ssa_binding *ret = NULL;
    for (i32 i = 0, l = (i32)ns_array_length(env); i < l; ++i) {
        ns_array_push(ret, env[i]);
    }
    return ret;
}

static i32 ns_ssa_env_get_value(ns_ssa_binding *env, ns_str name, i32 fallback) {
    i32 idx = ns_ssa_env_find(env, name);
    if (idx < 0) return fallback;
    return env[idx].value;
}

static void ns_ssa_env_bind(ns_ssa_builder *b, ns_str name, i32 value, ns_type t) {
    i32 idx = ns_ssa_env_find(b->env, name);
    ns_ssa_binding binding = {.name = name, .value = value, .type = t};
    if (idx >= 0) {
        b->env[idx] = binding;
    } else {
        ns_array_push(b->env, binding);
    }
}

static void ns_ssa_env_push(ns_ssa_builder *b, ns_str name, i32 value, ns_type t) {
    ns_ssa_binding binding = {.name = name, .value = value, .type = t};
    ns_array_push(b->env, binding);
}

static ns_bool ns_ssa_name_listed(ns_str *names, ns_str name) {
    for (i32 i = 0, l = (i32)ns_array_length(names); i < l; ++i) {
        if (ns_str_equals(names[i], name)) return true;
    }
    return false;
}

static void ns_ssa_add_ref_name(ns_ssa_builder *b, ns_str name) {
    if (name.len <= 0 || ns_ssa_name_listed(b->ref_names, name)) return;
    ns_array_push(b->ref_names, name);
}

static ns_bool ns_ssa_needs_box(ns_ssa_builder *b, ns_str name) {
    return ns_ssa_name_listed(b->ref_names, name);
}

static ns_bool ns_ssa_heap_payload(ns_type t) {
    t = ns_type_set_ref(t, false);
    return ns_type_is(t, NS_TYPE_STRUCT) || ns_type_is_array(t) ||
           ns_type_is(t, NS_TYPE_STRING) || ns_type_is(t, NS_TYPE_FN) ||
           ns_type_is(t, NS_TYPE_BLOCK) || ns_type_is(t, NS_TYPE_TASK) ||
           ns_type_is(t, NS_TYPE_DICT) || ns_type_is(t, NS_TYPE_SET) ||
           ns_type_is(t, NS_TYPE_UNION);
}

static i32 ns_ssa_type_tag(ns_type t) {
    _Static_assert(NS_TYPE_FP4 == 28, "NS_RT_T_FP4 must match NS_TYPE_FP4");
    t = ns_type_set_ref(t, false);
    if (ns_type_is(t, NS_TYPE_STRUCT) || ns_type_is(t, NS_TYPE_UNION) ||
        ns_type_is(t, NS_TYPE_FN) || ns_type_is(t, NS_TYPE_BLOCK) ||
        ns_type_is(t, NS_TYPE_TASK) || ns_type_is(t, NS_TYPE_DICT) ||
        ns_type_is(t, NS_TYPE_SET)) {
        return 1000 + (i32)ns_type_index(t);
    }
    return (i32)t.type;
}

static void ns_ssa_collect_ref_in(ns_ssa_builder *b, i32 i);

static void ns_ssa_collect_ref_chain(ns_ssa_builder *b, i32 i, i32 count) {
    for (i32 n = 0; n < count && i > 0; ++n) {
        ns_ssa_collect_ref_in(b, i);
        i = b->ctx->nodes[i].next;
    }
}

static void ns_ssa_collect_ref_in(ns_ssa_builder *b, i32 i) {
    if (i <= 0) return;
    ns_ast_t *n = &b->ctx->nodes[i];
    switch (n->type) {
    case NS_AST_EXPR:
        ns_ssa_collect_ref_in(b, n->expr.body);
        break;
    case NS_AST_UNARY_EXPR:
        if (n->unary_expr.op.type == NS_TOKEN_REF) {
            ns_ast_t *inner = ns_ssa_unwrap_expr(b, n->unary_expr.expr);
            if (inner && inner->type == NS_AST_PRIMARY_EXPR &&
                inner->primary_expr.token.type == NS_TOKEN_IDENTIFIER) {
                ns_ssa_add_ref_name(b, inner->primary_expr.token.val);
            }
        }
        ns_ssa_collect_ref_in(b, n->unary_expr.expr);
        break;
    case NS_AST_BINARY_EXPR:
        ns_ssa_collect_ref_in(b, n->binary_expr.left);
        ns_ssa_collect_ref_in(b, n->binary_expr.right);
        break;
    case NS_AST_CALL_EXPR:
        ns_ssa_collect_ref_in(b, n->call_expr.callee);
        ns_ssa_collect_ref_chain(b, n->next, n->call_expr.arg_count);
        break;
    case NS_AST_CAST_EXPR:
        ns_ssa_collect_ref_in(b, n->cast_expr.expr);
        break;
    case NS_AST_MEMBER_EXPR:
        ns_ssa_collect_ref_in(b, n->member_expr.left);
        ns_ssa_collect_ref_in(b, n->member_expr.right);
        break;
    case NS_AST_INDEX_EXPR:
        ns_ssa_collect_ref_in(b, n->index_expr.table);
        ns_ssa_collect_ref_in(b, n->index_expr.expr);
        break;
    case NS_AST_ARRAY_EXPR:
        ns_ssa_collect_ref_in(b, n->array_expr.count_expr);
        ns_ssa_collect_ref_chain(b, n->next, n->array_expr.elem_count);
        break;
    case NS_AST_DESIG_EXPR:
        ns_ssa_collect_ref_chain(b, n->next, n->desig_expr.count);
        break;
    case NS_AST_BLOCK_EXPR:
        ns_ssa_collect_ref_in(b, n->block_expr.body);
        break;
    case NS_AST_STR_FMT_EXPR:
        ns_ssa_collect_ref_chain(b, n->str_fmt.expr, n->str_fmt.expr_count);
        break;
    case NS_AST_VAR_DEF:
        ns_ssa_collect_ref_in(b, n->var_def.expr);
        break;
    case NS_AST_FN_DEF:
        ns_ssa_collect_ref_in(b, n->fn_def.body);
        break;
    case NS_AST_OP_FN_DEF:
        ns_ssa_collect_ref_in(b, n->ops_fn_def.body);
        break;
    case NS_AST_ASSERT_STMT:
        ns_ssa_collect_ref_in(b, n->assert_stmt.expr);
        break;
    case NS_AST_JUMP_STMT:
        ns_ssa_collect_ref_in(b, n->jump_stmt.expr);
        break;
    case NS_AST_IF_STMT:
        ns_ssa_collect_ref_in(b, n->if_stmt.condition);
        ns_ssa_collect_ref_in(b, n->if_stmt.body);
        ns_ssa_collect_ref_in(b, n->if_stmt.else_body);
        break;
    case NS_AST_LOOP_STMT:
        ns_ssa_collect_ref_in(b, n->loop_stmt.condition);
        ns_ssa_collect_ref_in(b, n->loop_stmt.body);
        break;
    case NS_AST_FOR_STMT:
        ns_ssa_collect_ref_in(b, n->for_stmt.generator);
        ns_ssa_collect_ref_in(b, n->for_stmt.body);
        break;
    case NS_AST_GEN_EXPR:
        ns_ssa_collect_ref_in(b, n->gen_expr.from);
        ns_ssa_collect_ref_in(b, n->gen_expr.to);
        break;
    case NS_AST_COMPOUND_STMT:
        ns_ssa_collect_ref_chain(b, n->next, n->compound_stmt.count);
        break;
    case NS_AST_LABELED_STMT:
        ns_ssa_collect_ref_in(b, n->label_stmt.condition);
        ns_ssa_collect_ref_in(b, n->label_stmt.stmt);
        break;
    default:
        break;
    }
}

static i32 ns_ssa_make_ref(ns_ssa_builder *b, i32 value, ns_type type, i32 ast) {
    if (value < 0 || ns_type_is_ref(type)) return value;
    if (ns_ssa_heap_payload(type)) {
        // A heap value already lives behind its address, so the reference is
        // that address. Typing it as a ref keeps `let r = ref s` from copying
        // the struct the way binding a plain struct value does.
        return ns_ssa_emit_value(b, NS_SSA_OP_COPY, value, -1, ns_type_set_ref(type, true),
                                 ns_str_null, (ns_token_t){0}, ast);
    }
    i32 size = ns_ssa_wasm32_size(b, type);
    if (size < 1) size = 8;
    ns_type box_t = ns_type_set_ref(type, true);
    i32 box = ns_ssa_emit_value(b, NS_SSA_OP_ALLOC, -1, size, box_t, ns_str_null,
                                (ns_token_t){0}, ast);
    ns_ssa_emit_store_off(b, box, value, 0, type, ast);
    return box;
}

static i32 ns_ssa_load_ref(ns_ssa_builder *b, i32 box, ns_type type, i32 ast) {
    if (box < 0) return box;
    ns_type inner = ns_type_set_ref(type, false);
    if (ns_ssa_heap_payload(inner)) return box;
    i32 v = ns_ssa_emit_value(b, NS_SSA_OP_LOAD, box, 0, inner, ns_str_null,
                              (ns_token_t){0}, ast);
    b->fn->insts[ns_array_last(b->fn->blocks[b->block].insts)[0]].target0 =
        ns_ssa_wasm32_size(b, inner);
    return v;
}

static i32 ns_ssa_union_wrap(ns_ssa_builder *b, i32 value, ns_type union_t, i32 ast) {
    ns_type st = ns_ssa_value_type(b, value);
    if (ns_type_is(st, NS_TYPE_UNION) || !ns_type_is(union_t, NS_TYPE_UNION)) return value;
    i32 tag = ns_ssa_emit_i32_const(b, ns_ssa_type_tag(st), ast);
    i32 args[2] = {tag, value};
    return ns_ssa_emit_named_call(b, "ns_rt_union_new", args, 2, union_t, ast);
}

static i32 ns_ssa_union_unwrap(ns_ssa_builder *b, i32 value, ns_type dst, i32 ast) {
    ns_type st = ns_ssa_value_type(b, value);
    if (!ns_type_is(st, NS_TYPE_UNION)) return value;
    i32 want = ns_ssa_emit_i32_const(b, ns_ssa_type_tag(dst), ast);
    i32 args[2] = {value, want};
    return ns_ssa_emit_named_call(b, "ns_rt_union_as", args, 2, dst, ast);
}

static i32 ns_ssa_maybe_box_name(ns_ssa_builder *b, ns_str name, i32 value, ns_type type, i32 ast) {
    if (!ns_ssa_name_listed(b->local_ref_names, name) || ns_type_is_ref(type)) {
        ns_ssa_env_push(b, name, value, type);
        return value;
    }
    i32 boxed = ns_ssa_make_ref(b, value, type, ast);
    ns_ssa_env_push(b, name, boxed, ns_type_set_ref(type, true));
    return boxed;
}

static ns_bool ns_ssa_fn_exists(ns_ssa_builder *b, ns_str name) {
    for (i32 i = 0, l = (i32)ns_array_length(b->m->fns); i < l; ++i) {
        if (ns_str_equals(b->m->fns[i].name, name)) return true;
    }
    return false;
}

static ns_str ns_ssa_owned_fmt(ns_ssa_builder *b, const char *fmt, i32 n) {
    char buf[80];
    i32 len = snprintf(buf, sizeof(buf), fmt, n);
    if (len < 0) len = 0;
    ns_str owned = ns_str_range(ns_malloc((szt)len + 1), len);
    memcpy(owned.data, buf, (szt)len + 1);
    ns_array_push(b->m->owned_strings, owned);
    return owned;
}

static ns_str ns_ssa_owned_prefix(ns_ssa_builder *b, const char *prefix, ns_str rest) {
    char buf[160];
    i32 len = snprintf(buf, sizeof(buf), "%s%.*s", prefix, rest.len, rest.data);
    if (len < 0) len = 0;
    ns_str owned = ns_str_range(ns_malloc((szt)len + 1), len);
    memcpy(owned.data, buf, (szt)len + 1);
    ns_array_push(b->m->owned_strings, owned);
    return owned;
}

static void ns_ssa_emit_store_off(ns_ssa_builder *b, i32 obj, i32 val, i32 off, ns_type t, i32 ast) {
    ns_ssa_inst store = NS_SSA_INST_INIT(NS_SSA_OP_STORE, ast);
    store.a = obj;
    store.b = val;
    store.c = off;
    store.target0 = ns_type_is(t, NS_TYPE_I64) || ns_type_is(t, NS_TYPE_U64) ||
                    ns_type_is(t, NS_TYPE_F64) ? 8 : ns_ssa_wasm32_size(b, t);
    store.type = t;
    ns_ssa_emit_raw(b, store);
}

static void ns_ssa_flush_captures(ns_ssa_builder *b, i32 ast) {
    if (b->capture_env < 0) return;
    for (i32 i = 0, l = (i32)ns_array_length(b->captures); i < l; ++i) {
        ns_ssa_capture *c = &b->captures[i];
        i32 val = ns_ssa_env_get_value(b->env, c->name, -1);
        /* Writing back the value the env already holds changes nothing, and
         * would pin it - every capture of a block, on every return. */
        if (val < 0 || val == c->loaded) continue;
        ns_ssa_emit_store_off(b, b->capture_env, val, c->offset, c->type, ast);
    }
}

static i32 ns_ssa_block_payload(ns_ssa_builder *b, ns_symbol *sym) {
    if (!sym || sym->type != NS_SYMBOL_BLOCK) return 0;
    i32 off = 0;
    for (i32 i = 0, l = (i32)ns_array_length(sym->bc.st.fields); i < l; ++i) {
        i32 sz = ns_ssa_wasm32_size(b, sym->bc.st.fields[i].t);
        off = ns_ssa_wasm32_align(off, sz) + sz;
    }
    return off;
}

static i32 ns_ssa_block_field_off(ns_ssa_builder *b, ns_symbol *sym, i32 field) {
    i32 off = 8;
    for (i32 i = 0; i < field; ++i) {
        i32 sz = ns_ssa_wasm32_size(b, sym->bc.st.fields[i].t);
        off = ns_ssa_wasm32_align(off, sz) + sz;
    }
    i32 sz = ns_ssa_wasm32_size(b, sym->bc.st.fields[field].t);
    return ns_ssa_wasm32_align(off, sz);
}

static ns_type ns_ssa_callable_ret(ns_ssa_builder *b, ns_type t) {
    if (!ns_type_is(t, NS_TYPE_FN) && !ns_type_is(t, NS_TYPE_BLOCK)) return ns_type_unknown;
    i32 idx = ns_type_index(t);
    if (idx < 0 || idx >= (i32)ns_array_length(b->vm->symbols)) return ns_type_unknown;
    ns_symbol *s = &b->vm->symbols[idx];
    if (s->type != NS_SYMBOL_FN && s->type != NS_SYMBOL_BLOCK) return ns_type_unknown;
    ns_fn_symbol *fn = ns_symbol_get_fn(s);
    return fn ? ns_enum_underlying_type(b->vm, fn->ret) : ns_type_unknown;
}

static i32 ns_ssa_emit_callable(ns_ssa_builder *b, ns_str code, ns_symbol *cap_sym, ns_type t, i32 ast) {
    i32 extra = ns_ssa_block_payload(b, cap_sym);
    i32 obj = ns_ssa_emit_value(b, NS_SSA_OP_ALLOC, -1, 8 + extra, t, ns_str_null, (ns_token_t){0}, ast);
    i32 addr = ns_ssa_emit_value(b, NS_SSA_OP_FNADDR, -1, -1, ns_type_i64, code, (ns_token_t){0}, ast);
    ns_ssa_emit_store_off(b, obj, addr, 0, ns_type_i64, ast);
    if (cap_sym && cap_sym->type == NS_SYMBOL_BLOCK) {
        for (i32 i = 0, l = (i32)ns_array_length(cap_sym->bc.st.fields); i < l; ++i) {
            ns_struct_field *f = &cap_sym->bc.st.fields[i];
            i32 val = ns_ssa_env_get_value(b->env, f->name, -1);
            if (val < 0) {
                i32 g = ns_ssa_global_index(b, f->name);
                if (g >= 0) {
                    val = ns_ssa_emit_value(b, NS_SSA_OP_GLOBAL_GET, -1, g, b->m->globals[g].type,
                                            f->name, (ns_token_t){0}, ast);
                }
            }
            if (val < 0) continue;
            ns_ssa_emit_store_off(b, obj, val, ns_ssa_block_field_off(b, cap_sym, i), f->t, ast);
        }
    }
    return obj;
}

static ns_bool ns_ssa_str_seen(ns_str *items, ns_str name) {
    for (i32 i = 0, l = (i32)ns_array_length(items); i < l; ++i) {
        if (ns_str_equals(items[i], name)) return true;
    }
    return false;
}

static ns_bool ns_ssa_global_const_seen(ns_ssa_builder *b, ns_str name) {
    for (i32 i = 0, l = (i32)ns_array_length(b->globals); i < l; ++i) {
        if (ns_str_equals(b->globals[i].name, name)) return true;
    }
    return false;
}

static i32 ns_ssa_global_index(ns_ssa_builder *b, ns_str name) {
    for (i32 i = 0, l = (i32)ns_array_length(b->m->globals); i < l; ++i) {
        if (ns_str_equals(b->m->globals[i].name, name)) return i;
    }
    return -1;
}

static ns_type ns_ssa_value_type(ns_ssa_builder *b, i32 value) {
    if (value < 0) return ns_type_unknown;
    for (i32 i = (i32)ns_array_length(b->fn->insts) - 1; i >= 0; --i) {
        if (b->fn->insts[i].dst == value) return b->fn->insts[i].type;
    }
    return ns_type_unknown;
}

// The VM parse types a module-level `let` initializer only when the variable
// has no declared type, so `let scale: f64 = 1.0` reaches the lowering with an
// untyped literal that would be stored as the integer 1. Give such a literal
// the type the VM would have given it with the declared type as the expected
// one (ns_vm_parse_primary_expr), through a leading negation as well.
static ns_type ns_ssa_type_literal(ns_ssa_builder *b, i32 value, ns_type expect) {
    if (value < 0) return ns_type_unknown;
    ns_ssa_inst *def = ns_null;
    for (i32 i = (i32)ns_array_length(b->fn->insts) - 1; i >= 0; --i) {
        if (b->fn->insts[i].dst == value) {
            def = &b->fn->insts[i];
            break;
        }
    }
    if (!def || !ns_type_is_unknown(def->type)) return def ? def->type : ns_type_unknown;
    ns_type lt = ns_type_unknown;
    if (def->op == NS_SSA_OP_NEG) {
        lt = ns_ssa_type_literal(b, def->a, expect);
    } else if (def->op == NS_SSA_OP_CONST && def->token.type == NS_TOKEN_INT_LITERAL) {
        switch (def->token.suffix) {
        case NS_NUM_SUFFIX_I8: lt = ns_type_i8; break;
        case NS_NUM_SUFFIX_U8: lt = ns_type_u8; break;
        case NS_NUM_SUFFIX_I16: lt = ns_type_i16; break;
        case NS_NUM_SUFFIX_U16: lt = ns_type_u16; break;
        case NS_NUM_SUFFIX_U32: lt = ns_type_u32; break;
        case NS_NUM_SUFFIX_I64: lt = ns_type_i64; break;
        case NS_NUM_SUFFIX_U64: lt = ns_type_u64; break;
        default:
            lt = ns_type_is_number(expect) && !ns_type_is(expect, NS_TYPE_BOOL) ? (ns_type){.type = expect.type}
                                                                               : ns_type_i32;
            break;
        }
    } else if (def->op == NS_SSA_OP_CONST && def->token.type == NS_TOKEN_FLT_LITERAL) {
        if (def->token.suffix == NS_NUM_SUFFIX_F64) lt = ns_type_f64;
        else if (ns_type_is_float(expect)) lt = (ns_type){.type = expect.type};
        else lt = ns_type_f32;
    }
    if (!ns_type_is_unknown(lt)) def->type = lt;
    return lt;
}

static i32 ns_ssa_wasm32_size(ns_ssa_builder *b, ns_type type);

static i32 ns_ssa_wasm32_align(i32 offset, i32 size) {
    i32 alignment = ns_min(4, size);
    return alignment > 1 ? (offset + alignment - 1) & ~(alignment - 1) : offset;
}

// Whether a struct a native module declares keeps the C layout of its header.
// On a native target it always does: the library may allocate it and read it,
// and a value built in ns is handed to it by ref, so every access has to agree
// with the C header, not only accesses through a ref. The browser has no
// native library and keeps lib structs in the compact layout (see below).
static ns_bool ns_ssa_c_layout(ns_ssa_builder *b, ns_symbol *st) {
    return !b->wasm_target && st && st->type == NS_SYMBOL_STRUCT && st->lib.len > 0 && st->st.stride > 0;
}

// The compact layout: every field aligned to at most 4 bytes.
static i32 ns_ssa_compact_field_offset(ns_ssa_builder *b, ns_symbol *st, i32 field) {
    i32 offset = 0;
    for (i32 i = 0; i <= field; ++i) {
        i32 size = ns_ssa_wasm32_size(b, st->st.fields[i].t);
        offset = ns_ssa_wasm32_align(offset, size);
        if (i == field) return offset;
        offset += size;
    }
    return -1;
}

static i32 ns_ssa_wasm32_field_offset(ns_ssa_builder *b, ns_symbol *st, i32 field) {
    if (ns_ssa_c_layout(b, st) && field >= 0 && field < (i32)ns_array_length(st->st.fields)) {
        return (i32)st->st.fields[field].o;
    }
    return ns_ssa_compact_field_offset(b, st, field);
}

// The bytes a field occupies in its struct's layout.
static i32 ns_ssa_struct_field_size(ns_ssa_builder *b, ns_symbol *st, i32 field) {
    if (ns_ssa_c_layout(b, st) && field >= 0 && field < (i32)ns_array_length(st->st.fields)) {
        return (i32)st->st.fields[field].s;
    }
    return ns_ssa_wasm32_size(b, st->st.fields[field].t);
}

// Whether a reference to this struct reads the C layout its declaring module
// published. A struct a native module owns is one the library itself may have
// allocated, so its fields sit where the C header puts them and a pointer to it
// has to be read that way. A struct the project declares is allocated by ns in
// the compact layout every other access to it uses, and a reference to one that
// switched layouts would read its own fields from the wrong offsets.
//
// The browser has no native library: the middleware allocates every lib struct
// out of the module's own linear memory, so the C layout of whichever host
// compiled the bundle is the wrong answer there. A wasm target keeps lib
// structs in the same compact wasm32 layout as project structs.
static ns_bool ns_ssa_native_struct(ns_ssa_builder *b, ns_type t) {
    if (b->wasm_target) return false;
    if (!ns_type_is(t, NS_TYPE_STRUCT) || ns_type_is_array(t)) return false;
    i32 index = ns_type_index(t);
    if (index < 0 || index >= (i32)ns_array_length(b->vm->symbols)) return false;
    return ns_ssa_c_layout(b, &b->vm->symbols[index]);
}

static i32 ns_ssa_field_off(ns_ssa_builder *b, ns_symbol *st, i32 field, ns_bool native) {
    if (native && field >= 0 && field < (i32)ns_array_length(st->st.fields)) {
        return (i32)st->st.fields[field].o;
    }
    return ns_ssa_wasm32_field_offset(b, st, field);
}

static i32 ns_ssa_field_sz(ns_ssa_builder *b, ns_symbol *st, i32 field, ns_bool native) {
    if (native && field >= 0 && field < (i32)ns_array_length(st->st.fields)) {
        return st->st.fields[field].s;
    }
    return ns_ssa_wasm32_size(b, st->st.fields[field].t);
}

static i32 ns_ssa_wasm32_size(ns_ssa_builder *b, ns_type type) {
    type = ns_enum_underlying_type(b->vm, type);
    if (ns_type_is_ref(type) || ns_type_is(type, NS_TYPE_ANY)) return 8;
    if (ns_type_is_array(type) ||
        ns_type_is(type, NS_TYPE_STRING) || ns_type_is(type, NS_TYPE_FN) ||
        ns_type_is(type, NS_TYPE_BLOCK) || ns_type_is(type, NS_TYPE_UNION) ||
        ns_type_is(type, NS_TYPE_DICT) || ns_type_is(type, NS_TYPE_SET) ||
        ns_type_is(type, NS_TYPE_TASK)) return 4;
    if (ns_type_is(type, NS_TYPE_I8) || ns_type_is(type, NS_TYPE_U8) ||
        ns_type_is_fp4(type)) return 1;
    if (ns_type_is(type, NS_TYPE_I16) || ns_type_is(type, NS_TYPE_U16)) return 2;
    if (ns_type_is(type, NS_TYPE_I64) || ns_type_is(type, NS_TYPE_U64) ||
        ns_type_is(type, NS_TYPE_F64)) return 8;
    if (ns_type_is(type, NS_TYPE_STRUCT)) {
        ns_symbol *st = &b->vm->symbols[ns_type_index(type)];
        if (ns_ssa_c_layout(b, st)) return (i32)st->st.stride;
        i32 size = 0;
        for (i32 i = 0, l = (i32)ns_array_length(st->st.fields); i < l; ++i) {
            i32 field_size = ns_ssa_wasm32_size(b, st->st.fields[i].t);
            size = ns_ssa_wasm32_align(size, field_size) + field_size;
        }
        return size;
    }
    return 4;
}

// Native code reads a struct through the layout of the C header it declares,
// where an array field is a pointer to the elements themselves. A struct built
// in ns is laid out compactly instead, and an array field there is the handle
// of the array rather than its payload, so a value struct handed to a foreign
// function by ref is first copied into a box that carries the native layout.
// Structs without an array field already agree on both sides and are passed as
// they are, so a foreign function that writes back through the pointer keeps
// working; only the shape that cannot survive the crossing is copied.
static i32 ns_ssa_ffi_struct_box(ns_ssa_builder *b, i32 value, ns_type pt, i32 ast) {
    if (!ns_type_is(pt, NS_TYPE_STRUCT) || !ns_type_is_ref(pt)) return value;
    ns_type vt = ns_ssa_value_type(b, value);
    if (!ns_type_is(vt, NS_TYPE_STRUCT)) return value;
    // `ref image` and implicit ref arguments wrap a script-created struct in
    // COPY instructions. Follow those wrappers to its value before boxing.
    // A library-returned pointer (or an opaque ref parameter) already carries
    // the C layout and must not have its raw array pointers unwrapped again.
    while (ns_type_is_ref(vt)) {
        i32 source = -1;
        for (i32 i = (i32)ns_array_length(b->fn->insts) - 1; i >= 0; --i) {
            ns_ssa_inst *def = &b->fn->insts[i];
            if (def->dst != value) continue;
            if (def->op == NS_SSA_OP_COPY) source = def->a;
            break;
        }
        if (source < 0 || source == value) return value;
        value = source;
        vt = ns_ssa_value_type(b, value);
        if (!ns_type_is(vt, NS_TYPE_STRUCT)) return value;
    }
    i32 index = ns_type_index(pt);
    if (index < 0 || index >= (i32)ns_array_length(b->vm->symbols)) return value;
    ns_symbol *st = &b->vm->symbols[index];
    i32 nfields = (i32)ns_array_length(st->st.fields);
    i32 size = (i32)st->st.stride;
    if (nfields < 1 || size < 1) return value;
    ns_bool has_array = false;
    for (i32 i = 0; i < nfields; ++i) {
        ns_type ft = st->st.fields[i].t;
        // A nested struct field is inlined bytes rather than one loadable word,
        // so a field-by-field copy would not describe it. Leave it untouched.
        if (ns_type_is(ft, NS_TYPE_STRUCT) && !ns_type_is_ref(ft)) return value;
        if (ns_type_is_array(ft)) has_array = true;
    }
    if (!has_array) return value;
    i32 box = ns_ssa_emit_value(b, NS_SSA_OP_ALLOC, -1, size, pt, ns_str_null,
                                (ns_token_t){0}, ast);
    for (i32 i = 0; i < nfields; ++i) {
        ns_struct_field *f = &st->st.fields[i];
        i32 v = ns_ssa_emit_value(b, NS_SSA_OP_LOAD, value,
                                  ns_ssa_wasm32_field_offset(b, st, i), f->t,
                                  ns_str_null, (ns_token_t){0}, ast);
        b->fn->insts[ns_array_last(b->fn->blocks[b->block].insts)[0]].target0 =
            ns_ssa_struct_field_size(b, st, i);
        if (ns_type_is_array(f->t)) {
            i32 args[1] = {v};
            v = ns_ssa_emit_named_call(b, "ns_rt_array_ptr", args, 1, ns_type_i64, ast);
        }
        ns_ssa_inst store = NS_SSA_INST_INIT(NS_SSA_OP_STORE, ast);
        store.a = box;
        store.b = v;
        store.c = (i32)f->o;
        store.target0 = (i32)f->s;
        store.type = f->t;
        ns_ssa_emit_raw(b, store);
    }
    return box;
}

// Plain structs are values in Nanoscript. The Wasm ABI represents them by a
// linear-memory address, so copy their bytes whenever they cross an ordinary
// value boundary. Reference-backed fields remain shared, as they do natively.
static i32 ns_ssa_clone_struct(ns_ssa_builder *b, i32 value, i32 ast) {
    ns_type type = ns_ssa_value_type(b, value);
    if (!ns_type_is(type, NS_TYPE_STRUCT) || ns_type_is_ref(type) || ns_type_is_array(type)) return value;
    return ns_ssa_emit_value(b, NS_SSA_OP_CLONE, value, ns_ssa_wasm32_size(b, type),
                             type, ns_str_null, (ns_token_t){0}, ast);
}

// The semantic VM stores the decoded bytes of a string literal, while the
// native and Wasm backends decode the spelling carried by a CONST instruction.
// Re-escape a VM string before putting it back into that shared SSA form so a
// global `lit` behaves exactly like a string literal written at its use site.
static ns_str ns_ssa_escape_string_literal(ns_str value) {
    i32 len = value.len;
    for (i32 i = 0; i < value.len; ++i) {
        i8 ch = value.data[i];
        if (ch == '\\' || ch == '\n' || ch == '\t' || ch == '\r' || ch == '\0') len++;
    }
    ns_str escaped = ns_str_range(ns_malloc((szt)len + 1), len);
    i32 at = 0;
    for (i32 i = 0; i < value.len; ++i) {
        i8 ch = value.data[i];
        if (ch == '\\' || ch == '\n' || ch == '\t' || ch == '\r' || ch == '\0') {
            escaped.data[at++] = '\\';
            if (ch == '\\') escaped.data[at++] = '\\';
            else if (ch == '\n') escaped.data[at++] = 'n';
            else if (ch == '\t') escaped.data[at++] = 't';
            else if (ch == '\r') escaped.data[at++] = 'r';
            else escaped.data[at++] = '0';
        } else {
            escaped.data[at++] = ch;
        }
    }
    escaped.data[len] = '\0';
    return escaped;
}

static ns_bool ns_ssa_const_from_value(ns_ssa_builder *b, ns_value value, ns_token_t *token, ns_type *type) {
    if (ns_type_is(value.t, NS_TYPE_ENUM)) value = ns_eval_enum_underlying_value(b->vm, value);
    if (ns_type_is(value.t, NS_TYPE_STRING)) {
        token->type = NS_TOKEN_STR_LITERAL;
        token->val = ns_ssa_escape_string_literal(ns_eval_str(b->vm, value));
        ns_array_push(b->m->owned_strings, token->val);
        *type = ns_type_str;
        return true;
    }
    char text[96];
    i32 len = 0;
    token->type = NS_TOKEN_INT_LITERAL;
    switch (value.t.type) {
    case NS_TYPE_TYPE: {
        i32 id = ns_type_in_stack(value.t) ? *(i32 *)&b->vm->stack[value.o] : value.i32;
        len = snprintf(text, sizeof(text), "%d", id);
    } break;
    case NS_TYPE_I8: len = snprintf(text, sizeof(text), "%d", (i32)ns_eval_number_i8(b->vm, value)); break;
    case NS_TYPE_I16: len = snprintf(text, sizeof(text), "%d", (i32)ns_eval_number_i16(b->vm, value)); break;
    case NS_TYPE_I32: len = snprintf(text, sizeof(text), "%d", ns_eval_number_i32(b->vm, value)); break;
    case NS_TYPE_I64: len = snprintf(text, sizeof(text), "%lld", (long long)ns_eval_number_i64(b->vm, value)); break;
    case NS_TYPE_FP4:
    case NS_TYPE_U8: len = snprintf(text, sizeof(text), "%u", (u32)ns_eval_number_u8(b->vm, value)); break;
    case NS_TYPE_U16: len = snprintf(text, sizeof(text), "%u", (u32)ns_eval_number_u16(b->vm, value)); break;
    case NS_TYPE_U32: len = snprintf(text, sizeof(text), "%u", ns_eval_number_u32(b->vm, value)); break;
    case NS_TYPE_U64: len = snprintf(text, sizeof(text), "%llu", (unsigned long long)ns_eval_number_u64(b->vm, value)); break;
    case NS_TYPE_F32:
        token->type = NS_TOKEN_FLT_LITERAL;
        len = snprintf(text, sizeof(text), "%.9g", (double)ns_eval_number_f32(b->vm, value));
        break;
    case NS_TYPE_F64:
        token->type = NS_TOKEN_FLT_LITERAL;
        token->suffix = NS_NUM_SUFFIX_F64;
        len = snprintf(text, sizeof(text), "%.17g", ns_eval_number_f64(b->vm, value));
        break;
    case NS_TYPE_BOOL: len = snprintf(text, sizeof(text), "%d", ns_eval_bool(b->vm, value) ? 1 : 0); break;
    default:
        return false;
    }
    i8 *copy = ns_malloc((szt)len + 1);
    memcpy(copy, text, (szt)len + 1);
    token->val = ns_str_range(copy, len);
    ns_array_push(b->m->owned_strings, token->val);
    *type = value.t;
    return true;
}

static ns_ssa_global_const *ns_ssa_find_global_const(ns_ssa_builder *b, ns_str name) {
    for (i32 i = 0, l = (i32)ns_array_length(b->globals); i < l; ++i) {
        if (ns_str_equals(b->globals[i].name, name)) return &b->globals[i];
    }
    return ns_null;
}

static void ns_ssa_collect_module_consts(ns_ssa_builder *b, ns_ast_ctx *ctx);

static void ns_ssa_import_module_consts(ns_ssa_builder *b, ns_str lib_name) {
    if (ns_ssa_str_seen(b->import_seen, lib_name)) return;
    ns_array_push(b->import_seen, lib_name);

    // The semantic pass already loaded and checked the full import graph.
    // Read constants from that same snapshot, including nested imports.
    ns_lib *lib = ns_lib_find(b->vm, lib_name);
    if (!lib || !lib->ctx) return;
    ns_str previous_lib = b->vm->lib;
    b->vm->lib = lib_name;
    ns_ssa_collect_module_consts(b, lib->ctx);
    b->vm->lib = previous_lib;
}

static void ns_ssa_collect_module_consts(ns_ssa_builder *b, ns_ast_ctx *ctx) {
    for (i32 i = ctx->section_begin; i < ctx->section_end; ++i) {
        ns_ast_t *n = &ctx->nodes[ctx->sections[i]];
        if (n->type == NS_AST_USE_STMT) ns_ssa_import_module_consts(b, n->use_stmt.lib.val);
    }

    for (i32 i = ctx->section_begin; i < ctx->section_end; ++i) {
        ns_ast_t *n = &ctx->nodes[ctx->sections[i]];
        if (n->type != NS_AST_VAR_DEF) continue;
        if (ns_ssa_global_const_seen(b, n->var_def.name.val)) continue;

        ns_token_t token = {0};
        ns_type type = ns_type_unknown;
        if (n->var_def.is_lit) {
            ns_symbol *symbol = ns_vm_find_symbol(b->vm, n->var_def.name.val, false);
            if (!symbol || symbol->type != NS_SYMBOL_VALUE || !symbol->is_lit) continue;
            if (!ns_ssa_const_from_value(b, symbol->val, &token, &type)) continue;
        } else {
            continue;
        }

        ns_ssa_global_const global = {.name = n->var_def.name.val, .token = token, .type = type};
        ns_array_push(b->globals, global);
    }
}

static ns_bool ns_ssa_embed_fn_body(ns_ssa_builder *b, ns_str lib);

static void ns_ssa_collect_ctx_globals(ns_ssa_builder *b, ns_ast_ctx *ctx) {
    for (i32 i = ctx->section_begin; i < ctx->section_end; ++i) {
        ns_ast_t *n = &ctx->nodes[ctx->sections[i]];
        if (n->type != NS_AST_VAR_DEF || n->var_def.is_lit ||
            ns_ssa_global_const_seen(b, n->var_def.name.val) ||
            ns_ssa_global_index(b, n->var_def.name.val) >= 0) continue;
        ns_symbol *symbol = ns_vm_find_symbol(b->vm, n->var_def.name.val, false);
        ns_type type = symbol && symbol->type == NS_SYMBOL_VALUE ? symbol->val.t : ns_type_unknown;
        if (ns_type_is(type, NS_TYPE_UNKNOWN) && n->var_def.expr > 0) {
            ns_return_type parsed = ns_vm_parse_expr(b->vm, ctx, n->var_def.expr, ns_type_infer);
            if (!ns_return_is_error(parsed)) type = parsed.r;
        }
        if (ns_type_is(type, NS_TYPE_ENUM)) type = ns_enum_underlying_type(b->vm, type);
        ns_array_push(b->m->globals, ((ns_ssa_global){.name = n->var_def.name.val, .type = type}));
    }
}

static void ns_ssa_collect_module_globals(ns_ssa_builder *b) {
    ns_ssa_collect_ctx_globals(b, b->ctx);
    ns_str prev_lib = b->vm->lib;
    for (i32 i = 0, l = (i32)ns_array_length(b->vm->libs); i < l; ++i) {
        ns_lib *lib = &b->vm->libs[i];
        if (!lib->ctx || !ns_ssa_embed_fn_body(b, lib->name)) continue;
        b->vm->lib = lib->name;
        b->vm->symbol_gen++;
        ns_ssa_collect_ctx_globals(b, lib->ctx);
    }
    b->vm->lib = prev_lib;
    b->vm->symbol_gen++;
}

static ns_ssa_op ns_ssa_binary_op(ns_token_t op) {
    switch (op.type) {
    case NS_TOKEN_ADD_OP:
        return ns_str_equals_STR(op.val, "+") ? NS_SSA_OP_ADD : NS_SSA_OP_SUB;
    case NS_TOKEN_MUL_OP:
        if (ns_str_equals_STR(op.val, "*")) return NS_SSA_OP_MUL;
        if (ns_str_equals_STR(op.val, "/")) return NS_SSA_OP_DIV;
        return NS_SSA_OP_MOD;
    case NS_TOKEN_LOGIC_OP:
        return ns_str_equals_STR(op.val, "&&") ? NS_SSA_OP_AND : NS_SSA_OP_OR;
    case NS_TOKEN_SHIFT_OP:
        return ns_str_equals_STR(op.val, "<<") ? NS_SSA_OP_SHL : NS_SSA_OP_SHR;
    case NS_TOKEN_REL_OP: {
        if (ns_str_equals_STR(op.val, "<")) return NS_SSA_OP_LT;
        if (ns_str_equals_STR(op.val, "<=")) return NS_SSA_OP_LE;
        if (ns_str_equals_STR(op.val, ">")) return NS_SSA_OP_GT;
        return NS_SSA_OP_GE;
    }
    case NS_TOKEN_EQ_OP:
        return ns_str_equals_STR(op.val, "==") ? NS_SSA_OP_EQ : NS_SSA_OP_NE;
    case NS_TOKEN_BITWISE_OP: {
        if (ns_str_equals_STR(op.val, "&")) return NS_SSA_OP_BAND;
        if (ns_str_equals_STR(op.val, "|")) return NS_SSA_OP_BOR;
        return NS_SSA_OP_BXOR;
    }
    default:
        return NS_SSA_OP_UNKNOWN;
    }
}

static i32 ns_ssa_lower_primary(ns_ssa_builder *b, ns_ast_t *n, i32 i) {
    ns_token_t token = n->primary_expr.token;
    if (token.type == NS_TOKEN_TYPE || token.type == NS_TOKEN_TYPE_FP4 ||
        (token.type >= NS_TOKEN_TYPE_I8 && token.type <= NS_TOKEN_TYPE_VOID)) {
        ns_type represented = ns_vm_parse_generic_type(token);
        char literal[16];
        i32 len = snprintf(literal, sizeof(literal), "%d", (i32)represented.type);
        ns_str owned = ns_str_range(ns_malloc((szt)len + 1), len);
        memcpy(owned.data, literal, (szt)len);
        owned.data[len] = '\0';
        ns_array_push(b->m->owned_strings, owned);
        ns_token_t id_token = {.type = NS_TOKEN_INT_LITERAL, .val = owned};
        return ns_ssa_emit_value(b, NS_SSA_OP_CONST, -1, -1, ns_type_type, owned, id_token, i);
    }
    if (token.type == NS_TOKEN_IDENTIFIER) {
        i32 idx = ns_ssa_env_find(b->env, token.val);
        if (idx >= 0) {
            i32 v = b->env[idx].value;
            if (ns_type_is_ref(b->env[idx].type)) {
                return ns_ssa_load_ref(b, v, b->env[idx].type, i);
            }
            return v;
        }
        ns_ssa_global_const *constant = ns_ssa_find_global_const(b, token.val);
        if (constant) {
            return ns_ssa_emit_value(b, NS_SSA_OP_CONST, -1, -1, constant->type,
                                     constant->token.val, constant->token, i);
        }
        i32 global = ns_ssa_global_index(b, token.val);
        if (global >= 0) {
            i32 v = ns_ssa_emit_value(b, NS_SSA_OP_GLOBAL_GET, -1, global,
                                      b->m->globals[global].type, token.val, token, i);
            if (ns_ssa_needs_box(b, token.val) || ns_type_is_ref(b->m->globals[global].type)) {
                return ns_ssa_load_ref(b, v, b->m->globals[global].type, i);
            }
            return v;
        }
        for (i32 si = 0, sl = (i32)ns_array_length(b->m->shaders); si < sl; ++si) {
            if (!ns_str_equals(b->m->shaders[si].name, token.val)) continue;
            char literal[16];
            i32 len = snprintf(literal, sizeof(literal), "%u", b->m->shaders[si].id);
            ns_str owned = ns_str_range(ns_malloc((szt)len + 1), len);
            memcpy(owned.data, literal, (szt)len);
            owned.data[len] = '\0';
            ns_array_push(b->m->owned_strings, owned);
            ns_token_t id_token = {.type = NS_TOKEN_INT_LITERAL, .val = owned};
            return ns_ssa_emit_value(b, NS_SSA_OP_CONST, -1, -1, ns_type_i32, owned, id_token, i);
        }
        ns_symbol *fn_sym = ns_vm_find_symbol(b->vm, token.val, false);
        if (fn_sym && fn_sym->type == NS_SYMBOL_FN) {
            // These std intrinsics already use the internal calling convention
            // through the backend runtime maps, so they can be wrapped as values.
            ns_bool fp4_intrinsic = ns_str_equals_STR(fn_sym->lib, "std") &&
                (ns_str_equals_STR(fn_sym->name, "fp4_bits") ||
                 ns_str_equals_STR(fn_sym->name, "fp4_from_bits"));
            if (!fn_sym->fn.fn.t.ref || fp4_intrinsic) return ns_ssa_named_fn_value(b, fn_sym, i);
        }
        return ns_ssa_emit_value(b, NS_SSA_OP_PARAM, -1, -1, ns_type_unknown, token.val, token, i);
    }
    ns_type type = n->primary_expr.t;
    if (token.type == NS_TOKEN_STR_LITERAL || token.type == NS_TOKEN_STR_FORMAT) type = ns_type_str;
    if (token.type == NS_TOKEN_TRUE || token.type == NS_TOKEN_FALSE) type = ns_type_bool;
    return ns_ssa_emit_value(b, NS_SSA_OP_CONST, -1, -1, type, token.val, token, i);
}

static ns_bool ns_ssa_shader_name(ns_str name) {
    return ns_str_starts_with(name, ns_str_cstr("vs_")) ||
           ns_str_starts_with(name, ns_str_cstr("fs_")) ||
           ns_str_starts_with(name, ns_str_cstr("ps_")) ||
           ns_str_starts_with(name, ns_str_cstr("cs_"));
}

static ns_bool ns_ssa_shader_stage_intrinsic(ns_str name) {
    return ns_str_starts_with(name, ns_str_cstr("shader_local_id_")) ||
           ns_str_starts_with(name, ns_str_cstr("shader_workgroup_")) ||
           ns_str_equals_STR(name, "shader_shared_f32") ||
           ns_str_equals_STR(name, "shader_shared_store_f32") ||
           ns_str_equals_STR(name, "ddx") ||
           ns_str_equals_STR(name, "ddy") ||
           ns_str_equals_STR(name, "shader_discard") ||
           ns_str_equals_STR(name, "shader_buffer_i32") ||
           ns_str_equals_STR(name, "shader_buffer_f32") ||
           ns_str_equals_STR(name, "shader_buffer_f16") ||
           ns_str_equals_STR(name, "shader_buffer_bf16") ||
           ns_str_equals_STR(name, "shader_buffer_fp4") ||
           ns_str_equals_STR(name, "kernel_buffer_store_f32") ||
           ns_str_equals_STR(name, "shader_buffer_store_f32") ||
           ns_str_equals_STR(name, "kernel_buffer_store_i32") ||
           ns_str_equals_STR(name, "shader_buffer_store_i32") ||
           ns_str_equals_STR(name, "shader_buffer_atomic_add_i32") ||
           ns_str_equals_STR(name, "shader_texture_size") ||
           ns_str_equals_STR(name, "shader_sample_texture_grad") ||
           ns_str_equals_STR(name, "shader_sample_mask_grad") ||
           ns_str_equals_STR(name, "shader_sample_mask") ||
           ns_str_equals_STR(name, "shader_sample_mask_lod") ||
           ns_str_equals_STR(name, "shader_sample_texture") ||
           ns_str_equals_STR(name, "shader_sample_texture_lod") ||
           ns_str_equals_STR(name, "shader_fetch_texture_mip") ||
           ns_str_equals_STR(name, "shader_sample_texture_nearest") ||
           ns_str_equals_STR(name, "shader_sample_texture_array") ||
           ns_str_equals_STR(name, "shader_sample_shadow") ||
           ns_str_equals_STR(name, "shader_sample_shadow_array") ||
           ns_str_equals_STR(name, "shader_global_id_x") ||
           ns_str_equals_STR(name, "shader_global_id_y") ||
           ns_str_equals_STR(name, "shader_global_id_z") ||
           ns_str_equals_STR(name, "shader_vertex_id") ||
           ns_str_equals_STR(name, "shader_instance_id") ||
           ns_str_equals_STR(name, "shader_root_f32") ||
           ns_str_equals_STR(name, "shader_read_texture") ||
           ns_str_equals_STR(name, "shader_read_texture_width") ||
           ns_str_equals_STR(name, "shader_read_texture_height") ||
           ns_str_equals_STR(name, "shader_write_texture") ||
           ns_str_equals_STR(name, "shader_write_texture_secondary") ||
           ns_str_equals_STR(name, "shader_transform_position") ||
           ns_str_equals_STR(name, "shader_transform_normal") ||
           ns_str_equals_STR(name, "shader_shadow_clip_position") ||
           ns_str_equals_STR(name, "shader_scene_selected") ||
           ns_str_equals_STR(name, "shader_scene_textured") ||
           ns_str_equals_STR(name, "shader_scene_receives_shadow");
}

static ns_bool ns_ssa_calls_shader_stage(ns_ssa_builder *b, i32 i);

static ns_bool ns_ssa_calls_shader_stage_chain(ns_ssa_builder *b, i32 i, i32 count) {
    for (i32 n = 0; n < count && i > 0; ++n) {
        if (ns_ssa_calls_shader_stage(b, i)) return true;
        i = b->ctx->nodes[i].next;
    }
    return false;
}

static ns_bool ns_ssa_calls_shader_stage(ns_ssa_builder *b, i32 i) {
    if (i <= 0) return false;
    ns_ast_t *n = &b->ctx->nodes[i];
    switch (n->type) {
    case NS_AST_EXPR:
        return ns_ssa_calls_shader_stage(b, n->expr.body);
    case NS_AST_UNARY_EXPR:
        return ns_ssa_calls_shader_stage(b, n->unary_expr.expr);
    case NS_AST_BINARY_EXPR:
        return ns_ssa_calls_shader_stage(b, n->binary_expr.left) ||
               ns_ssa_calls_shader_stage(b, n->binary_expr.right);
    case NS_AST_CALL_EXPR: {
        ns_ast_t *callee = ns_ssa_unwrap_expr(b, n->call_expr.callee);
        if (callee && callee->type == NS_AST_PRIMARY_EXPR &&
            callee->primary_expr.token.type == NS_TOKEN_IDENTIFIER &&
            ns_ssa_shader_stage_intrinsic(callee->primary_expr.token.val)) {
            return true;
        }
        if (ns_ssa_calls_shader_stage(b, n->call_expr.callee)) return true;
        return ns_ssa_calls_shader_stage_chain(b, n->next, n->call_expr.arg_count);
    }
    case NS_AST_CAST_EXPR:
        return ns_ssa_calls_shader_stage(b, n->cast_expr.expr);
    case NS_AST_MEMBER_EXPR:
        return ns_ssa_calls_shader_stage(b, n->member_expr.left) ||
               ns_ssa_calls_shader_stage(b, n->member_expr.right);
    case NS_AST_INDEX_EXPR:
        return ns_ssa_calls_shader_stage(b, n->index_expr.table) ||
               ns_ssa_calls_shader_stage(b, n->index_expr.expr);
    case NS_AST_ARRAY_EXPR:
        return ns_ssa_calls_shader_stage(b, n->array_expr.count_expr) ||
               ns_ssa_calls_shader_stage_chain(b, n->next, n->array_expr.elem_count);
    case NS_AST_DESIG_EXPR:
        return ns_ssa_calls_shader_stage_chain(b, n->next, n->desig_expr.count);
    case NS_AST_BLOCK_EXPR:
        return ns_ssa_calls_shader_stage(b, n->block_expr.body);
    case NS_AST_STR_FMT_EXPR:
        return ns_ssa_calls_shader_stage_chain(b, n->str_fmt.expr, n->str_fmt.expr_count);
    case NS_AST_VAR_DEF:
        return ns_ssa_calls_shader_stage(b, n->var_def.expr);
    case NS_AST_FN_DEF:
        return ns_ssa_calls_shader_stage(b, n->fn_def.body);
    case NS_AST_OP_FN_DEF:
        return ns_ssa_calls_shader_stage(b, n->ops_fn_def.body);
    case NS_AST_ASSERT_STMT:
        return ns_ssa_calls_shader_stage(b, n->assert_stmt.expr);
    case NS_AST_JUMP_STMT:
        return ns_ssa_calls_shader_stage(b, n->jump_stmt.expr);
    case NS_AST_IF_STMT:
        return ns_ssa_calls_shader_stage(b, n->if_stmt.condition) ||
               ns_ssa_calls_shader_stage(b, n->if_stmt.body) ||
               ns_ssa_calls_shader_stage(b, n->if_stmt.else_body);
    case NS_AST_LOOP_STMT:
        return ns_ssa_calls_shader_stage(b, n->loop_stmt.condition) ||
               ns_ssa_calls_shader_stage(b, n->loop_stmt.body);
    case NS_AST_FOR_STMT:
        return ns_ssa_calls_shader_stage(b, n->for_stmt.generator) ||
               ns_ssa_calls_shader_stage(b, n->for_stmt.body);
    case NS_AST_GEN_EXPR:
        return ns_ssa_calls_shader_stage(b, n->gen_expr.from) ||
               ns_ssa_calls_shader_stage(b, n->gen_expr.to);
    case NS_AST_COMPOUND_STMT:
        return ns_ssa_calls_shader_stage_chain(b, n->next, n->compound_stmt.count);
    case NS_AST_LABELED_STMT:
        return ns_ssa_calls_shader_stage(b, n->label_stmt.condition) ||
               ns_ssa_calls_shader_stage(b, n->label_stmt.stmt);
    default:
        return false;
    }
}

static void ns_ssa_collect_callees(ns_ssa_builder *b, i32 i, ns_str **names);

static void ns_ssa_collect_callees_chain(ns_ssa_builder *b, i32 i, i32 count, ns_str **names) {
    for (i32 n = 0; n < count && i > 0; ++n) {
        ns_ssa_collect_callees(b, i, names);
        i = b->ctx->nodes[i].next;
    }
}

static void ns_ssa_collect_callees(ns_ssa_builder *b, i32 i, ns_str **names) {
    if (i <= 0) return;
    ns_ast_t *n = &b->ctx->nodes[i];
    switch (n->type) {
    case NS_AST_EXPR:
        ns_ssa_collect_callees(b, n->expr.body, names);
        break;
    case NS_AST_UNARY_EXPR:
        ns_ssa_collect_callees(b, n->unary_expr.expr, names);
        break;
    case NS_AST_BINARY_EXPR:
        ns_ssa_collect_callees(b, n->binary_expr.left, names);
        ns_ssa_collect_callees(b, n->binary_expr.right, names);
        break;
    case NS_AST_CALL_EXPR: {
        ns_ast_t *callee = ns_ssa_unwrap_expr(b, n->call_expr.callee);
        if (callee && callee->type == NS_AST_PRIMARY_EXPR &&
            callee->primary_expr.token.type == NS_TOKEN_IDENTIFIER) {
            ns_str name = callee->primary_expr.token.val;
            // Native builds already emit all ordinary functions. Only
            // direct calls to shader entries can add new reachable bodies.
            if ((b->wasm_target || ns_ssa_shader_name(name)) && !ns_ssa_name_listed(*names, name))
                ns_array_push(*names, name);
        }
        ns_ssa_collect_callees(b, n->call_expr.callee, names);
        ns_ssa_collect_callees_chain(b, n->next, n->call_expr.arg_count, names);
        break;
    }
    case NS_AST_CAST_EXPR:
        ns_ssa_collect_callees(b, n->cast_expr.expr, names);
        break;
    case NS_AST_MEMBER_EXPR:
        ns_ssa_collect_callees(b, n->member_expr.left, names);
        ns_ssa_collect_callees(b, n->member_expr.right, names);
        break;
    case NS_AST_INDEX_EXPR:
        ns_ssa_collect_callees(b, n->index_expr.table, names);
        ns_ssa_collect_callees(b, n->index_expr.expr, names);
        break;
    case NS_AST_ARRAY_EXPR:
        ns_ssa_collect_callees(b, n->array_expr.count_expr, names);
        ns_ssa_collect_callees_chain(b, n->next, n->array_expr.elem_count, names);
        break;
    case NS_AST_DESIG_EXPR:
        ns_ssa_collect_callees_chain(b, n->next, n->desig_expr.count, names);
        break;
    case NS_AST_BLOCK_EXPR:
        ns_ssa_collect_callees(b, n->block_expr.body, names);
        break;
    case NS_AST_STR_FMT_EXPR:
        ns_ssa_collect_callees_chain(b, n->str_fmt.expr, n->str_fmt.expr_count, names);
        break;
    case NS_AST_VAR_DEF:
        ns_ssa_collect_callees(b, n->var_def.expr, names);
        break;
    case NS_AST_FN_DEF:
        ns_ssa_collect_callees(b, n->fn_def.body, names);
        break;
    case NS_AST_OP_FN_DEF:
        ns_ssa_collect_callees(b, n->ops_fn_def.body, names);
        break;
    case NS_AST_ASSERT_STMT:
        ns_ssa_collect_callees(b, n->assert_stmt.expr, names);
        break;
    case NS_AST_JUMP_STMT:
        ns_ssa_collect_callees(b, n->jump_stmt.expr, names);
        break;
    case NS_AST_IF_STMT:
        ns_ssa_collect_callees(b, n->if_stmt.condition, names);
        ns_ssa_collect_callees(b, n->if_stmt.body, names);
        ns_ssa_collect_callees(b, n->if_stmt.else_body, names);
        break;
    case NS_AST_LOOP_STMT:
        ns_ssa_collect_callees(b, n->loop_stmt.condition, names);
        ns_ssa_collect_callees(b, n->loop_stmt.body, names);
        break;
    case NS_AST_FOR_STMT:
        ns_ssa_collect_callees(b, n->for_stmt.generator, names);
        ns_ssa_collect_callees(b, n->for_stmt.body, names);
        break;
    case NS_AST_GEN_EXPR:
        ns_ssa_collect_callees(b, n->gen_expr.from, names);
        ns_ssa_collect_callees(b, n->gen_expr.to, names);
        break;
    case NS_AST_COMPOUND_STMT:
        ns_ssa_collect_callees_chain(b, n->next, n->compound_stmt.count, names);
        break;
    case NS_AST_LABELED_STMT:
        ns_ssa_collect_callees(b, n->label_stmt.condition, names);
        ns_ssa_collect_callees(b, n->label_stmt.stmt, names);
        break;
    default:
        break;
    }
}

static void ns_ssa_collect_shader_only_fns(ns_ssa_builder *b) {
    typedef struct { ns_str name; i32 body; } ns_ssa_fn_seed;
    ns_ssa_fn_seed *fns = ns_null;
    for (i32 i = b->ctx->section_begin; i < b->ctx->section_end; ++i) {
        ns_ast_t *n = &b->ctx->nodes[b->ctx->sections[i]];
        if (n->type != NS_AST_FN_DEF) continue;
        ns_str name = n->fn_def.name.val;
        ns_ssa_fn_seed seed = {.name = name, .body = n->fn_def.body};
        ns_array_push(fns, seed);
        if (ns_ssa_shader_name(name) || (b->wasm_target && ns_ssa_calls_shader_stage(b, n->fn_def.body))) {
            if (!ns_ssa_name_listed(b->shader_only, name)) ns_array_push(b->shader_only, name);
        }
    }

    // Only Wasm excludes transitive callers of stage intrinsics.
    ns_bool changed = b->wasm_target;
    while (changed) {
        changed = false;
        for (i32 fi = 0, fl = (i32)ns_array_length(fns); fi < fl; ++fi) {
            if (ns_ssa_name_listed(b->shader_only, fns[fi].name)) continue;
            ns_str *callees = ns_null;
            ns_ssa_collect_callees(b, fns[fi].body, &callees);
            for (i32 ci = 0, cl = (i32)ns_array_length(callees); ci < cl; ++ci) {
                if (!ns_ssa_name_listed(b->shader_only, callees[ci])) continue;
                ns_array_push(b->shader_only, fns[fi].name);
                changed = true;
                break;
            }
            ns_array_free(callees);
        }
    }

    // A native program runs shader code it calls on the CPU through the host
    // intrinsics (ns_ssa_lower_shader_intrinsic), as the interpreter does. So
    // every fn that is not itself a shader entry (vs_/fs_/ps_/cs_) compiles,
    // including one that merely calls shader code (a test's main), and a
    // shader entry compiles when ordinary code reaches it. Unreached entries
    // stay out: they only exist as transpiled source.
    if (!b->wasm_target && ns_array_length(b->shader_only) > 0) {
        ns_str *reached = ns_null;
        for (i32 fi = 0, fl = (i32)ns_array_length(fns); fi < fl; ++fi) {
            if (ns_ssa_shader_name(fns[fi].name)) continue;
            ns_ssa_collect_callees(b, fns[fi].body, &reached);
        }
        for (i32 i = b->ctx->section_begin; i < b->ctx->section_end; ++i) {
            ns_ast_t *n = &b->ctx->nodes[b->ctx->sections[i]];
            if (n->type != NS_AST_FN_DEF && n->type != NS_AST_OP_FN_DEF && n->type != NS_AST_STRUCT_DEF) {
                ns_ssa_collect_callees(b, b->ctx->sections[i], &reached);
            }
        }
        for (i32 r = 0; r < (i32)ns_array_length(reached); ++r) {
            for (i32 fi = 0, fl = (i32)ns_array_length(fns); fi < fl; ++fi) {
                if (!ns_str_equals(fns[fi].name, reached[r])) continue;
                ns_ssa_collect_callees(b, fns[fi].body, &reached);
            }
        }
        ns_str *kept = ns_null;
        for (i32 i = 0, l = (i32)ns_array_length(b->shader_only); i < l; ++i) {
            if (!ns_ssa_name_listed(reached, b->shader_only[i])) ns_array_push(kept, b->shader_only[i]);
        }
        ns_array_free(b->shader_only);
        b->shader_only = kept;
        ns_array_free(reached);
    }
    ns_array_free(fns);
}

static ns_bool ns_ssa_alloc_shader_from_bundle(ns_str fn_name, ns_shader_target target,
                                               ns_shader_stage stage, ns_str *out_owned);

static ns_return_bool ns_ssa_collect_shaders(ns_ssa_builder *b) {
    for (i32 i = 0, l = (i32)ns_array_length(b->vm->symbols); i < l; ++i) {
        ns_symbol *symbol = &b->vm->symbols[i];
        if (symbol->type != NS_SYMBOL_FN || !ns_ssa_shader_name(symbol->name) ||
            (!ns_str_is_empty(symbol->lib) && !ns_str_equals(symbol->lib, ns_str_cstr("main")))) continue;
        ns_shader_stage stage = ns_shader_stage_infer(b->vm, b->ctx, i);
        if (stage == NS_SHADER_STAGE_AUTO) continue;
        ns_str profile_lib = ns_str_cstr("compiler.ssa.wgsl_shader");
        f64 profile_start = ns_ssa_profile_begin(symbol->name, profile_lib);
        ns_str wgsl = ns_str_null;
        if (!ns_ssa_alloc_shader_from_bundle(symbol->name, NS_SHADER_WGSL, stage, &wgsl)) {
            ns_return_str source = ns_shader_transpile(b->vm, b->ctx, i, NS_SHADER_WGSL, stage);
            if (ns_return_is_error(source)) return ns_return_change_type(bool, source);
            wgsl = source.r;
        }
        ns_ssa_profile_end(symbol->name, profile_lib, profile_start);
        ns_ssa_shader shader = {.id = (u32)ns_array_length(b->m->shaders) + 1,
                                .stage = stage, .name = symbol->name, .wgsl = wgsl};
        if (stage == NS_SHADER_STAGE_VERTEX && ns_array_length(symbol->fn.args) > 0 &&
            ns_type_is(symbol->fn.args[0].val.t, NS_TYPE_STRUCT)) {
            ns_symbol *input = &b->vm->symbols[ns_type_index(symbol->fn.args[0].val.t)];
            shader.vertex_stride = ns_ssa_wasm32_size(b, symbol->fn.args[0].val.t);
            for (i32 f = 0, fl = (i32)ns_array_length(input->st.fields); f < fl; ++f) {
                ns_array_push(shader.vertex_offsets, ns_ssa_compact_field_offset(b, input, f));
                ns_array_push(shader.vertex_sizes, ns_ssa_wasm32_size(b, input->st.fields[f].t));
            }
        }
        ns_array_push(b->m->shaders, shader);
    }
    return ns_return_ok(bool, true);
}

// Modules whose regular (non `ref`) fn bodies are lowered into this object by
// ns_ssa_lower_imported_fns. Every other module keeps its wrappers as host
// imports, because nothing else compiles their bodies in.
static ns_bool ns_ssa_embed_module(ns_str lib) {
    return ns_str_equals(lib, ns_str_cstr("simd")) ||
           ns_str_equals(lib, ns_str_cstr("json")) ||
           ns_str_equals(lib, ns_str_cstr("net_wire")) ||
           ns_str_equals(lib, ns_str_cstr("net_rudp")) ||
           ns_str_equals(lib, ns_str_cstr("net_mesh")) ||
           ns_str_equals(lib, ns_str_cstr("ui")) ||
           ns_str_equals(lib, ns_str_cstr("ui_icons")) ||
           ns_str_equals(lib, ns_str_cstr("font")) ||
           ns_str_equals(lib, ns_str_cstr("nsfont")) ||
           ns_str_equals(lib, ns_str_cstr("view")) ||
           ns_str_equals(lib, ns_str_cstr("std")) ||
           ns_str_equals(lib, ns_str_cstr("task"));
}

// Whether a module's ordinary (non-`ref`) fn bodies compile into the program.
// A native library exports only its `ref fn`s, so a native build compiles the
// ns wrappers a module declares (gpu_frame_write, ...) from their source. The
// browser middleware implements a module's wrappers in JavaScript, so a Wasm
// build keeps calling those as imports.
static ns_bool ns_ssa_embed_fn_body(ns_ssa_builder *b, ns_str lib) {
    return ns_ssa_embed_module(lib) || (!b->wasm_target && lib.len > 0);
}

static void ns_ssa_record_import(ns_ssa_builder *b, ns_symbol *symbol) {
    if (!symbol || symbol->type != NS_SYMBOL_FN || ns_str_is_empty(symbol->lib)) return;
#ifdef NS_INCREMENTAL_DARWIN
    if (b->track_body) ns_array_push(b->body_imports, (i32)(symbol - b->vm->symbols));
#endif
    for (i32 i = 0, l = (i32)ns_array_length(b->m->imports); i < l; ++i) {
        ns_ssa_import *import = &b->m->imports[i];
        if (ns_str_equals(import->module, symbol->lib) && ns_str_equals(import->name, symbol->name)) return;
    }
    ns_ssa_import import = {.module = symbol->lib, .name = symbol->name,
                            .ret = ns_enum_underlying_type(b->vm, symbol->fn.ret)};
    for (i32 i = 0, l = (i32)ns_array_length(symbol->fn.args); i < l; ++i) {
        ns_array_push(import.params, ns_enum_underlying_type(b->vm, symbol->fn.args[i].val.t));
    }
    ns_array_push(b->m->imports, import);
}

static void ns_ssa_record_wasm_import(ns_ssa_builder *b, ns_str name, ns_type a, ns_type c, ns_type ret) {
    if (!b->wasm_target) return;
    ns_str module = ns_str_cstr("wasm");
    for (i32 i = 0, l = (i32)ns_array_length(b->m->imports); i < l; ++i) {
        ns_ssa_import *import = &b->m->imports[i];
        if (ns_str_equals(import->module, module) && ns_str_equals(import->name, name)) return;
    }
    ns_ssa_import import = {.module = module, .name = name, .ret = ret};
    if (!ns_type_is(a, NS_TYPE_VOID)) ns_array_push(import.params, a);
    if (!ns_type_is(c, NS_TYPE_VOID)) ns_array_push(import.params, c);
    ns_array_push(b->m->imports, import);
}

// Match `gpu_shader_target()` in lib/src/gpu.c: the folded source must be the
// language the host backend compiles. The host GPU backend is Metal on Apple,
// DirectX 12 on Windows, and Vulkan SPIR-V everywhere else.
static ns_shader_target ns_ssa_native_shader_target(void) {
#if defined(__APPLE__)
    return NS_SHADER_MSL;
#elif defined(_WIN32)
    return NS_SHADER_HLSL;
#else
    return NS_SHADER_SPIRV;
#endif
}

static ns_str ns_ssa_unquote(ns_str s) {
    if (s.len >= 2 && s.data[0] == '"' && s.data[s.len - 1] == '"') {
        return (ns_str){.data = s.data + 1, .len = s.len - 2};
    }
    return s;
}

static ns_ast_t *ns_ssa_call_arg(ns_ssa_builder *b, ns_ast_t *n, i32 arg_index) {
    i32 next = n->next;
    for (i32 ai = 0; ai < arg_index && next > 0; ++ai) {
        next = b->ctx->nodes[next].next;
    }
    return ns_ssa_unwrap_expr(b, next);
}

static ns_str ns_ssa_call_arg_token(ns_ssa_builder *b, ns_ast_t *n, i32 arg_index) {
    ns_ast_t *arg = ns_ssa_call_arg(b, n, arg_index);
    if (!arg || arg->type != NS_AST_PRIMARY_EXPR) return ns_str_null;
    return ns_ssa_unquote(arg->primary_expr.token.val);
}

static i32 ns_ssa_emit_str_const_value(ns_ssa_builder *b, ns_str text, i32 ast) {
    return ns_ssa_emit_value(b, NS_SSA_OP_CONST, -1, -1, ns_type_str, text,
                             (ns_token_t){.type = NS_TOKEN_STR_LITERAL, .val = text}, ast);
}

static i32 ns_ssa_emit_str_const(ns_ssa_builder *b, ns_str text, i32 ast) {
    ns_str owned = ns_str_range(ns_malloc((szt)text.len + 1), text.len);
    if (text.len > 0 && text.data) memcpy(owned.data, text.data, (szt)text.len);
    owned.data[text.len] = 0;
    ns_array_push(b->m->owned_strings, owned);
    return ns_ssa_emit_str_const_value(b, owned, ast);
}

static i32 ns_ssa_shader_source_const(ns_ssa_builder *b, ns_symbol *fn_sym, ns_shader_target target,
                                      ns_shader_stage stage, i32 ast);

// Fold shader_transpile / shader_transpile_stage / shader_entry when the first
// argument is a known fn. Compiled builds have no VM, so these must become
// string constants. Browser builds always use WGSL; native builds use the
// host shader language.
static i32 ns_ssa_fold_shader_call(ns_ssa_builder *b, ns_ast_t *n, i32 ast,
                                   ns_str callee_name, ns_str callee_module) {
    if (!ns_str_equals(callee_module, ns_str_cstr("shader"))) return -1;
    // Ordinary shader intrinsics and layout queries depend on the declared
    // interface. Only a transpiled source constant needs a late binding.
    ns_bool is_transpile = ns_str_equals_STR(callee_name, "shader_transpile");
    ns_bool is_transpile_stage = ns_str_equals_STR(callee_name, "shader_transpile_stage");
    ns_bool is_entry = ns_str_equals_STR(callee_name, "shader_entry");
    ns_bool is_name = ns_str_equals_STR(callee_name, "shader_name");
    ns_bool is_stride = ns_str_equals_STR(callee_name, "shader_vertex_stride");
    ns_bool is_attr_count = ns_str_equals_STR(callee_name, "shader_vertex_attr_count");
    ns_bool is_attr_offset = ns_str_equals_STR(callee_name, "shader_vertex_attr_offset");
    ns_bool is_attr_size = ns_str_equals_STR(callee_name, "shader_vertex_attr_size");
    ns_bool is_layout = is_stride || is_attr_count || is_attr_offset || is_attr_size;
    if (!is_transpile && !is_transpile_stage && !is_entry && !is_name && !is_layout) return -1;

    ns_str fn_name = ns_ssa_call_arg_token(b, n, 0);
    if (fn_name.len == 0) return -1;
    ns_symbol *fn_sym = ns_vm_find_symbol(b->vm, fn_name, false);
    if (!fn_sym || fn_sym->type != NS_SYMBOL_FN) return -1;
    i32 fn_index = (i32)(fn_sym - b->vm->symbols);

    if (is_name) return ns_ssa_emit_str_const(b, fn_sym->name, ast);
    if (is_layout) {
        i32 offsets[64], sizes[64], stride = 0, count = 0;
        ns_return_bool layout = ns_shader_vertex_layout(b->vm, fn_index, &stride, &count, offsets, sizes, 64);
        if (ns_return_is_error(layout)) return -1;
        i32 value = is_stride ? stride : count;
        if (is_attr_offset || is_attr_size) {
            // Every attribute's value, indexed by the argument at run time.
            i32 n_attr = count < 64 ? count : 64;
            i32 table = ns_ssa_emit_value(b, NS_SSA_OP_ARRAY_NEW, ns_ssa_emit_i32_const(b, n_attr, ast), 4,
                                          (ns_type){.type = NS_TYPE_I32, .array = true}, ns_str_null,
                                          (ns_token_t){0}, ast);
            for (i32 a = 0; a < n_attr; ++a) {
                ns_ssa_inst store = NS_SSA_INST_INIT(NS_SSA_OP_ARRAY_STORE, ast);
                store.a = table;
                store.target0 = ns_ssa_emit_i32_const(b, a, ast);
                store.b = ns_ssa_emit_i32_const(b, is_attr_offset ? offsets[a] : sizes[a], ast);
                store.c = 4;
                store.type = ns_type_i32;
                ns_ssa_emit_raw(b, store);
            }
            ns_ast_t *index_arg = ns_ssa_call_arg(b, n, 1);
            i32 index = index_arg ? ns_ssa_lower_expr(b, (i32)(index_arg - b->ctx->nodes)) : -1;
            if (index < 0) return -1;
            i32 dst = ns_ssa_emit_value(b, NS_SSA_OP_INDEX, table, 4, ns_type_i32, ns_str_null, (ns_token_t){0}, ast);
            b->fn->insts[ns_array_last(b->fn->blocks[b->block].insts)[0]].b = index;
            return dst;
        }
        return ns_ssa_emit_i32_const(b, value, ast);
    }

    // An explicit target literal wins; otherwise the target the build runs on.
    ns_shader_target target = b->wasm_target ? NS_SHADER_WGSL : ns_ssa_native_shader_target();
    ns_str target_arg = ns_ssa_call_arg_token(b, n, 1);
    if (target_arg.len > 0) {
        ns_shader_target named = ns_shader_target_from_str(target_arg);
        if (named != NS_SHADER_TARGET_UNKNOWN) target = named;
    }

    if (is_entry) {
        return ns_ssa_emit_str_const(b, ns_shader_entry_name(target, fn_sym->name), ast);
    }

    ns_shader_stage stage = NS_SHADER_STAGE_AUTO;
    if (is_transpile_stage) {
        ns_str stage_s = ns_ssa_call_arg_token(b, n, 2);
        if (ns_str_equals(stage_s, ns_str_cstr("vertex"))) stage = NS_SHADER_STAGE_VERTEX;
        else if (ns_str_equals(stage_s, ns_str_cstr("fragment"))) stage = NS_SHADER_STAGE_FRAGMENT;
        else if (ns_str_equals(stage_s, ns_str_cstr("compute"))) stage = NS_SHADER_STAGE_COMPUTE;
        else return -1;
    }

    return ns_ssa_shader_source_const(b, fn_sym, target, stage, ast);
}

static u32 ns_ssa_read_le_u32(const u8 *p) {
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

// Look up a pre-transpiled shader source produced by nsc's GPU shader compiler
// (NS_SHADER_BUNDLE="path/to/bundle.nsshdr", formats "NSSHDR\0\x02" and "NSSHDR\0\x01").
static ns_bool ns_ssa_alloc_shader_from_bundle(ns_str fn_name, ns_shader_target target,
                                               ns_shader_stage stage, ns_str *out_owned) {
    const char *bundle_path = getenv("NS_SHADER_BUNDLE");
    if (!bundle_path || !bundle_path[0]) return false;

    static char *loaded_path = ns_null;
    static u8 *loaded_data = ns_null;
    static u32 loaded_size = 0;
    static u32 loaded_count = 0;
    static u32 loaded_slices = 0;
    static u32 loaded_poff = 0;
    static u32 loaded_ver = 0;

    if (!loaded_path || strcmp(loaded_path, bundle_path) != 0) {
        if (loaded_path) { free(loaded_path); loaded_path = ns_null; }
        if (loaded_data) { free(loaded_data); loaded_data = ns_null; }
        loaded_size = 0;
        loaded_count = 0;
        loaded_slices = 0;
        loaded_poff = 0;
        loaded_ver = 0;

        szt path_len = strlen(bundle_path);
        loaded_path = (char *)malloc(path_len + 1);
        if (!loaded_path) return false;
        memcpy(loaded_path, bundle_path, path_len + 1);

        FILE *fp = fopen(bundle_path, "rb");
        if (!fp) return false;
        if (fseek(fp, 0, SEEK_END) == 0) {
            long fsz = ftell(fp);
            if (fsz >= 16 && fsz <= 268435456L && fseek(fp, 0, SEEK_SET) == 0) {
                u8 *buf = (u8 *)malloc((szt)fsz);
                if (buf && fread(buf, 1, (szt)fsz, fp) == (szt)fsz) {
                    if (fsz >= 24 && memcmp(buf, "NSSHDR\0\x02", 8) == 0) {
                        u32 cnt = ns_ssa_read_le_u32(buf + 8);
                        u32 scnt = ns_ssa_read_le_u32(buf + 12);
                        u32 poff = ns_ssa_read_le_u32(buf + 16);
                        u32 tot = ns_ssa_read_le_u32(buf + 20);
                        if (tot <= (u32)fsz && (u64)poff <= (u64)tot &&
                            24ULL + (u64)cnt * 28ULL + (u64)scnt * 8ULL <= (u64)poff) {
                            loaded_data = buf;
                            loaded_size = tot;
                            loaded_count = cnt;
                            loaded_slices = scnt;
                            loaded_poff = poff;
                            loaded_ver = 2;
                            buf = ns_null;
                        }
                    } else if (memcmp(buf, "NSSHDR\0\x01", 8) == 0) {
                        u32 cnt = ns_ssa_read_le_u32(buf + 8);
                        u32 tot = ns_ssa_read_le_u32(buf + 12);
                        if (tot <= (u32)fsz && 16ULL + (u64)cnt * 24ULL <= (u64)fsz) {
                            loaded_data = buf;
                            loaded_size = tot;
                            loaded_count = cnt;
                            loaded_ver = 1;
                            buf = ns_null;
                        }
                    }
                }
                if (buf) free(buf);
            }
        }
        fclose(fp);
    }

    if (!loaded_data || loaded_count == 0) return false;

    if (loaded_ver == 2) {
        const u8 *recipe_base = loaded_data + 24 + (szt)loaded_count * 28;
        for (u32 i = 0; i < loaded_count; ++i) {
            const u8 *rec = loaded_data + 24 + (szt)i * 28;
            u32 rec_target = ns_ssa_read_le_u32(rec + 0);
            u32 rec_stage = ns_ssa_read_le_u32(rec + 4);
            u32 name_poff = ns_ssa_read_le_u32(rec + 8);
            u32 name_len = ns_ssa_read_le_u32(rec + 12);
            u32 first_slice = ns_ssa_read_le_u32(rec + 16);
            u32 num_slices = ns_ssa_read_le_u32(rec + 20);
            u32 total_slen = ns_ssa_read_le_u32(rec + 24);
            if (rec_target != (u32)target || rec_stage != (u32)stage) continue;
            if (name_len != (u32)fn_name.len) continue;
            if ((u64)loaded_poff + (u64)name_poff + (u64)name_len > (u64)loaded_size) continue;
            if (memcmp(loaded_data + loaded_poff + name_poff, fn_name.data, (szt)name_len) != 0) continue;
            if ((u64)first_slice + (u64)num_slices > (u64)loaded_slices) return false;

            u64 sum_len = 0;
            for (u32 s = 0; s < num_slices; ++s) {
                const u8 *sp = recipe_base + (szt)(first_slice + s) * 8;
                u32 spoff = ns_ssa_read_le_u32(sp + 0);
                u32 slen = ns_ssa_read_le_u32(sp + 4);
                if ((u64)loaded_poff + (u64)spoff + (u64)slen > (u64)loaded_size) return false;
                sum_len += (u64)slen;
            }
            if (sum_len != (u64)total_slen) return false;

            i8 *dst = ns_null;
            ns_array_set_length(dst, (szt)total_slen + 1);
            szt pos = 0;
            for (u32 s = 0; s < num_slices; ++s) {
                const u8 *sp = recipe_base + (szt)(first_slice + s) * 8;
                u32 spoff = ns_ssa_read_le_u32(sp + 0);
                u32 slen = ns_ssa_read_le_u32(sp + 4);
                if (slen > 0) {
                    memcpy(dst + pos, loaded_data + loaded_poff + spoff, (szt)slen);
                    pos += (szt)slen;
                }
            }
            dst[total_slen] = 0;
            *out_owned = ns_str_range(dst, (i32)total_slen);
            return true;
        }
        return false;
    }

    for (u32 i = 0; i < loaded_count; ++i) {
        const u8 *rec = loaded_data + 16 + (szt)i * 24;
        u32 rec_target = ns_ssa_read_le_u32(rec + 0);
        u32 rec_stage = ns_ssa_read_le_u32(rec + 4);
        u32 name_off = ns_ssa_read_le_u32(rec + 8);
        u32 name_len = ns_ssa_read_le_u32(rec + 12);
        u32 src_off = ns_ssa_read_le_u32(rec + 16);
        u32 src_len = ns_ssa_read_le_u32(rec + 20);
        if (rec_target != (u32)target || rec_stage != (u32)stage) continue;
        if (name_len != (u32)fn_name.len) continue;
        if ((u64)name_off + (u64)name_len > (u64)loaded_size) continue;
        if ((u64)src_off + (u64)src_len > (u64)loaded_size) continue;
        if (memcmp(loaded_data + name_off, fn_name.data, (szt)name_len) != 0) continue;
        i8 *dst = ns_null;
        ns_array_set_length(dst, (szt)src_len + 1);
        if (src_len > 0) memcpy(dst, loaded_data + src_off, (szt)src_len);
        dst[src_len] = 0;
        *out_owned = ns_str_range(dst, (i32)src_len);
        return true;
    }
    return false;
}

#ifdef NS_INCREMENTAL_DARWIN
// Keep each nonempty line separately framed: EOL can end a statement.
// Trim only horizontal padding. A semicolon is also a statement boundary.
static void ns_ssa_inc_line(ns_inc_hash *h, const i8 *data, i32 begin, i32 end) {
    while (begin < end && (data[begin] == ' ' || data[begin] == '\t' || data[begin] == '\v')) ++begin;
    while (end > begin && (data[end - 1] == ' ' || data[end - 1] == '\t' || data[end - 1] == '\v')) --end;
    if (end > begin) ns_inc_bytes(h, data + begin, end - begin);
}

// Use the same lexer as the parser so // inside strings and format literals
// remains part of the key. Leave source positions and diagnostics untouched.
static void ns_ssa_inc_source(ns_inc_hash *h, ns_ast_ctx *ctx, i32 begin, i32 end) {
    ns_token_t token = {0};
    ns_str src = ctx->source;
    i32 line = begin, stop = begin;
    for (i32 at = begin; at < end;) {
        i32 next = ns_next_token(&token, src, ctx->filename, at);
        if (next <= at || next > end || token.type == NS_TOKEN_EOF) {
            // Retain the exact remaining bytes if a span splits a token.
            ns_inc_bytes(h, src.data + line, end - line);
            line = stop = end;
            break;
        }
        if (token.type == NS_TOKEN_EOL && src.data[at] != ';') {
            ns_ssa_inc_line(h, src.data, line, stop);
            line = stop = next;
        } else if (token.type != NS_TOKEN_COMMENT) {
            stop = next;
        }
        at = next;
    }
    ns_ssa_inc_line(h, src.data, line, stop);
    ns_inc_bytes(h, NULL, 0); // delimiter between declaration spans
}

// Hash all top-level declarations (including signatures, constants and types)
// conservatively. For bodies use the exact transitive call graph which the
// shader emitter resolved on the previous build. No filename heuristics.
static void ns_ssa_inc_prepare(ns_ssa_builder *b) {
    const char *dir = ns_inc_dir();
    if (!dir || b->wasm_target) return;
    ns_ast_ctx *ctx = b->ctx;
    ns_inc_hash h = ns_inc_begin();
    ns_inc_string(&h, ns_str_cstr("source-lines-v2"));
    i32 offset = 0;
    for (i32 i = ctx->section_begin; i < ctx->section_end; ++i) {
        ns_ast_t *node = &ctx->nodes[ctx->sections[i]];
        if (node->type != NS_AST_FN_DEF || !node->fn_def.body) continue;
        i32 begin = ctx->nodes[node->fn_def.body].state.f;
        i32 end = node->fn_def.end_offset;
        if (node->state.f < offset || begin < node->state.f || end <= begin || end > ctx->source.len ||
            node->fn_def.body_begin <= 0 || node->fn_def.body_begin > node->fn_def.body ||
            node->fn_def.body >= ctx->sections[i]) return;
        ns_ssa_inc_source(&h, ctx, offset, begin);
        offset = end;
    }
    ns_ssa_inc_source(&h, ctx, offset, ctx->source.len);
    for (i32 i = 0; i < (i32)ns_array_length(b->vm->libs); ++i) {
        ns_lib *lib = &b->vm->libs[i];
        ns_inc_string(&h, lib->name);
        if (lib->ctx && lib->ctx != ctx) ns_ssa_inc_source(&h, lib->ctx, 0, lib->ctx->source.len);
    }
    b->incremental = dir;
    if (ns_shader_mesh_enabled()) ns_inc_string(&h, ns_str_cstr("frame-mesh-v1"));
    if (ns_shader_debug_enabled()) ns_inc_string(&h, ns_str_cstr("frame-debug-v2"));
    b->interface_key = ns_inc_end(h);
}

static void ns_ssa_fn_free(ns_ssa_fn *fn);
static ns_str ns_ssa_shader_source(ns_ssa_builder *b, i32 fn_index, ns_shader_target target,
                                   ns_shader_stage stage, ns_ssa_shader_input *input);
#include "ns_front_cache.h"

static int ns_ssa_shader_key(ns_ssa_builder *b, i32 entry, ns_shader_stage stage,
                             const u8 *deps, i32 count, ns_inc_digest *out) {
    ns_inc_hash h = ns_inc_begin();
    ns_inc_bytes(&h, &b->interface_key, sizeof(b->interface_key));
    ns_inc_bytes(&h, &stage, sizeof(stage));
    ns_bool debug = ns_shader_debug_enabled();
    for (i32 i = -1; i < count; ++i) {
        i32 index = entry;
        if (i >= 0) memcpy(&index, deps + i * 4, 4);
        if (index < 0 || index >= (i32)ns_array_length(b->vm->symbols)) return 0;
        ns_symbol *s = &b->vm->symbols[index];
        if (s->type != NS_SYMBOL_FN || !s->fn.body) return 0;
        ns_ast_ctx *unit = s->fn.ctx ? s->fn.ctx : b->ctx;
        if (s->fn.ast <= 0 || s->fn.ast >= (i32)ns_array_length(unit->nodes)) return 0;
        ns_ast_t *n = &unit->nodes[s->fn.ast];
        if (n->type != NS_AST_FN_DEF || n->state.f < 0 || n->fn_def.end_offset <= n->state.f ||
            n->fn_def.end_offset > unit->source.len) return 0;
        ns_inc_string(&h, s->lib);
        ns_inc_string(&h, s->name);
        if (debug) {
            // Frame captures embed original source text and mapped lines.
            ns_code_loc loc = ns_ctx_loc(unit, n->fn_def.name.line, 0);
            i32 base = loc.f.len;
            while (base > 0 && loc.f.data[base - 1] != '/' && loc.f.data[base - 1] != '\\') --base;
            if (base) loc.f = ns_str_range(loc.f.data + base, loc.f.len - base);
            ns_inc_string(&h, loc.f);
            ns_inc_bytes(&h, &loc.l, sizeof(loc.l));
            i32 start = n->fn_def.name.line_start;
            if (start < 0 || start > n->state.f) start = n->state.f;
            ns_inc_bytes(&h, unit->source.data + start, n->fn_def.end_offset - start);
        } else {
            ns_front_hash_source(&h, b->m->front, index, unit, n);
        }
    }
    *out = ns_inc_end(h);
    return 1;
}

static ns_return_str ns_ssa_inc_shader(ns_ssa_builder *b, ns_ast_ctx *ctx, i32 index, ns_shader_stage stage,
                                        ns_ssa_shader_input *input, ns_bool *borrowed) {
    ns_str name = b->vm->symbols[index].name;
    char path[PATH_MAX];
    if (!ns_inc_path(path, b->incremental, "msl", name, stage))
        return ns_shader_transpile(b->vm, ctx, index, NS_SHADER_MSL, stage);
    int length = 0;
    u8 *bytes;
    if (input && input->bytes) {
        bytes = input->bytes;
        length = input->length;
        input->bytes = NULL;
    } else bytes = ns_inc_load(path, &length);
    ns_inc_digest key;
    if (length > 36) {
        i32 n;
        memcpy(&n, bytes + 32, 4);
        if (n >= 0 && n <= (length - 37) / 4 &&
            ns_ssa_shader_key(b, index, stage, bytes + 36, n, &key) && !memcmp(bytes, &key, 32)) {
            i32 size = length - 36 - n * 4;
            if (b->m->front) {
                // The verified payload is followed by the file's digest.
                // Reuse its first byte as a terminator in our private buffer.
                bytes[length] = 0;
                ns_array_push(b->m->front->msl_buffers, bytes);
                *borrowed = true;
                ++b->shader_hits;
                return ns_return_ok(str, ((ns_str){.data = (i8 *)bytes + length - size, .len = size}));
            }
            i8 *text = NULL;
            ns_array_set_length(text, size + 1);
            memcpy(text, bytes + 36 + n * 4, size);
            text[size] = 0;
            free(bytes);
            ++b->shader_hits;
            return ns_return_ok(str, ns_str_range(text, size));
        }
    }
    free(bytes);
    ++b->shader_misses;
    i32 *deps = NULL;
    ns_shader_entry_desc entry = {.fn_index = index, .stage = stage};
    ns_return_str src = ns_shader_transpile_program_deps(b->vm, ctx, &entry, 1, NS_SHADER_MSL, &deps);
    i32 n = (i32)ns_array_length(deps);
    if (!ns_return_is_error(src) && ns_ssa_shader_key(b, index, stage, (u8 *)deps, n, &key)) {
        length = 36 + n * 4 + src.r.len;
        bytes = malloc(length);
        if (bytes) {
            memcpy(bytes, &key, 32);
            memcpy(bytes + 32, &n, 4);
            if (n) memcpy(bytes + 36, deps, n * 4);
            memcpy(bytes + 36 + n * 4, src.r.data, src.r.len);
            ns_inc_store(path, bytes, length);
            free(bytes);
        }
    }
    ns_array_free(deps);
    return src;
}
#endif

// Cold lowering and restored SSA resolve the same shader exactly once per
// (function, target, stage), including the transitive dependency check.
static ns_str ns_ssa_shader_source(ns_ssa_builder *b, i32 fn_index, ns_shader_target target,
                                   ns_shader_stage stage, ns_ssa_shader_input *input) {
    ns_unused(input);
    ns_symbol *fn_sym = &b->vm->symbols[fn_index];
    ns_ast_ctx *fn_ctx = fn_sym->fn.ctx ? fn_sym->fn.ctx : b->ctx;
    if (stage == NS_SHADER_STAGE_AUTO) {
        ns_shader_stage inferred = ns_shader_stage_infer(b->vm, fn_ctx, fn_index);
        if (inferred != NS_SHADER_STAGE_AUTO) stage = inferred;
    }
    for (i32 i = 0, l = (i32)ns_array_length(b->shader_cache); i < l; ++i) {
        ns_ssa_shader_cache *cached = &b->shader_cache[i];
        if (cached->fn_index == fn_index && cached->target == target && cached->stage == stage) {
            return cached->source;
        }
    }

    ns_return_str src = ns_return_ok(str, ns_str_null);
    ns_bool borrowed = false;
    if (!ns_ssa_alloc_shader_from_bundle(fn_sym->name, target, stage, &src.r)) {
        ns_str profile_lib = ns_str_cstr("compiler.ssa.shader");
        f64 profile_start = ns_ssa_profile_begin(fn_sym->name, profile_lib);
#ifdef NS_INCREMENTAL_DARWIN
        if (b->incremental && target == NS_SHADER_MSL)
            src = ns_ssa_inc_shader(b, fn_ctx, fn_index, stage, input, &borrowed);
        else
#endif
            src = ns_shader_transpile(b->vm, fn_ctx, fn_index, target, stage);
        ns_ssa_profile_end(fn_sym->name, profile_lib, profile_start);
        if (ns_return_is_error(src)) {
            b->fold_error = src;
            return ns_str_null;
        }
    }
    ns_str owned = src.r;
    if (!borrowed) {
        owned = ns_str_range(ns_malloc((szt)src.r.len + 1), src.r.len);
        if (src.r.len > 0) memcpy(owned.data, src.r.data, (szt)src.r.len);
        owned.data[src.r.len] = 0;
        ns_array_free(src.r.data);
        ns_array_push(b->m->owned_strings, owned);
    }
    ns_array_push(b->shader_cache, ((ns_ssa_shader_cache){
        .fn_index = fn_index,
        .target = target,
        .stage = stage,
        .source = owned,
    }));
    return owned;
}

static i32 ns_ssa_shader_source_const(ns_ssa_builder *b, ns_symbol *fn_sym, ns_shader_target target,
                                      ns_shader_stage stage, i32 ast) {
    i32 index = (i32)(fn_sym - b->vm->symbols);
    ns_str source = ns_ssa_shader_source(b, index, target, stage, NULL);
    if (ns_return_is_error(b->fold_error)) return -1;
    return ns_ssa_emit_str_const_value(b, source, ast);
}

// A shader stage intrinsic a native program calls outside a transpiled
// shader: the same host execution the interpreter gives it (ns_shader.c),
// through the ns_rt_shader_* helpers. An intrinsic with no CPU meaning traps
// when reached, as it errors in the interpreter.
static i32 ns_ssa_lower_shader_intrinsic(ns_ssa_builder *b, ns_str name, i32 *args, i32 nargs,
                                         ns_type ret, i32 ast) {
    if (ns_str_equals_STR(name, "shader_host_workgroup")) {
        b->fold_error = ns_return_error(str, ns_ast_state_loc(b->ctx, b->ctx->nodes[ast].state), NS_ERR_EVAL,
                                        "shader: shader_host_workgroup requires the AST interpreter.");
        return -1;
    }
    static const char *const host[][2] = {
        {"shader_host_bind", "ns_rt_shader_host_bind"},
        {"shader_host_buffer", "ns_rt_shader_host_buffer"},
        {"shader_host_buffer_u32", "ns_rt_shader_host_buffer_u32"},
        {"shader_buffer_f16", "ns_rt_shader_buffer_f16"},
        {"shader_buffer_bf16", "ns_rt_shader_buffer_bf16"},
        {"shader_buffer_fp4", "ns_rt_shader_buffer_fp4"},
        {"shader_buffer_i32", "ns_rt_shader_buffer_i32"},
        {"kernel_buffer_store_i32", "ns_rt_shader_buffer_store_i32"},
        {"shader_buffer_store_i32", "ns_rt_shader_buffer_store_i32"},
        {"shader_buffer_f32", "ns_rt_shader_buffer_f32"},
        {"kernel_buffer_store_f32", "ns_rt_shader_buffer_store_f32"},
        {"shader_buffer_store_f32", "ns_rt_shader_buffer_store_f32"},
        {"shader_buffer_atomic_add_i32", "ns_rt_shader_buffer_atomic_add_i32"},
        {"shader_host_bind_secondary", "ns_rt_shader_host_bind_secondary"},
        {"shader_host_root", "ns_rt_shader_host_root"},
        {"shader_host_invocation", "ns_rt_shader_host_invocation"},
        {"shader_host_swap", "ns_rt_shader_host_swap"},
        {"shader_host_release", "ns_rt_shader_host_release"},
        {"shader_root_f32", "ns_rt_shader_root_f32"},
        {"shader_read_texture", "ns_rt_shader_read_texture"},
        {"shader_read_texture_width", "ns_rt_shader_read_texture_width"},
        {"shader_read_texture_height", "ns_rt_shader_read_texture_height"},
        {"shader_source_hash", "ns_rt_shader_source_hash"},
    };
    for (szt h = 0; h < sizeof(host) / sizeof(host[0]); ++h) {
        if (ns_str_equals_STR(name, host[h][0])) {
            return ns_ssa_emit_named_call(b, host[h][1], args, nargs, ret, ast);
        }
    }
    if (ns_str_starts_with(name, ns_str_cstr("shader_global_id_")) && name.len == 18) {
        i32 axis[1] = {ns_ssa_emit_i32_const(b, name.data[17] - 'x', ast)};
        return ns_ssa_emit_named_call(b, "ns_rt_shader_global_id", axis, 1, ns_type_i32, ast);
    }
    ns_bool write = ns_str_equals_STR(name, "shader_write_texture");
    ns_bool write_secondary = ns_str_equals_STR(name, "shader_write_texture_secondary");
    if ((write || write_secondary) && nargs == 3) {
        i32 call_args[4] = {args[0], args[1], args[2], ns_ssa_emit_i32_const(b, write_secondary ? 1 : 0, ast)};
        return ns_ssa_emit_named_call(b, "ns_rt_shader_write_texture", call_args, 4, ns_type_void, ast);
    }
    if (ns_str_equals_STR(name, "shader_discard")) return -1;
    if (ns_str_equals_STR(name, "ddx") || ns_str_equals_STR(name, "ddy")) {
        // Fragment derivatives have no host meaning; a CPU call is a zero.
        ns_str zero = ns_str_cstr("0.0");
        return ns_ssa_emit_value(b, NS_SSA_OP_CONST, -1, -1, ns_type_f32, zero,
                                 (ns_token_t){.type = NS_TOKEN_FLT_LITERAL, .val = zero}, ast);
    }
    i32 label[1] = {ns_ssa_emit_str_const(b, name, ast)};
    ns_ssa_emit_named_call(b, "ns_rt_shader_unsupported", label, 1, ns_type_void, ast);
    return ns_ssa_emit_value(b, NS_SSA_OP_UNDEF, -1, -1, ret, ns_str_null, (ns_token_t){0}, ast);
}

// `gpu_shader_graphics(vs, fs)` / `gpu_shader_compute(f)` transpile the fns
// they are given when they run, which a compiled program cannot do: it has no
// VM. Every caller names its shader fns, so the call is specialized where it
// is made, with the sources transpiled now for the host the build targets.
// Returns -1 when an argument does not name a fn.
static i32 ns_ssa_lower_gpu_shader_ctor(ns_ssa_builder *b, ns_ast_t *n, i32 ast, ns_bool compute) {
    ns_symbol *fns[2] = {ns_null, ns_null};
    i32 count = compute ? 1 : 2;
    for (i32 a = 0; a < count; ++a) {
        ns_str name = ns_ssa_call_arg_token(b, n, a);
        if (name.len == 0) return -1;
        fns[a] = ns_vm_find_symbol(b->vm, name, false);
        if (!fns[a] || fns[a]->type != NS_SYMBOL_FN) return -1;
    }
    ns_symbol *create = ns_vm_find_symbol(b->vm, ns_str_cstr(compute ? "gpu_shader_compute_create"
                                                                      : "gpu_shader_graphics_create"), false);
    ns_symbol *st = ns_vm_find_symbol(b->vm, ns_str_cstr("gpu_shader"), false);
    if (!create || create->type != NS_SYMBOL_FN || !st || st->type != NS_SYMBOL_STRUCT) return -1;

    ns_shader_target target = ns_ssa_native_shader_target();
    i32 args[4];
    i32 entries[2] = {-1, -1};
    if (compute) {
        args[0] = ns_ssa_shader_source_const(b, fns[0], target, NS_SHADER_STAGE_COMPUTE, ast);
        entries[0] = ns_ssa_emit_str_const(b, ns_shader_entry_name(target, fns[0]->name), ast);
        args[1] = entries[0];
    } else {
        args[0] = ns_ssa_shader_source_const(b, fns[0], target, NS_SHADER_STAGE_VERTEX, ast);
        args[1] = ns_ssa_shader_source_const(b, fns[1], target, NS_SHADER_STAGE_FRAGMENT, ast);
        entries[0] = ns_ssa_emit_str_const(b, ns_shader_entry_name(target, fns[0]->name), ast);
        entries[1] = ns_ssa_emit_str_const(b, ns_shader_entry_name(target, fns[1]->name), ast);
        args[2] = entries[0];
        args[3] = entries[1];
    }
    if (ns_return_is_error(b->fold_error)) return -1;
    for (i32 a = 0; a < (compute ? 2 : 4); ++a) {
        ns_ssa_inst arg = NS_SSA_INST_INIT(NS_SSA_OP_ARG, ast);
        arg.a = args[a];
        ns_ssa_emit_raw(b, arg);
    }
    ns_ssa_record_import(b, create);
    i32 id = ns_ssa_emit_value(b, NS_SSA_OP_CALL, -1, compute ? 2 : 4, ns_type_u32, create->name,
                               (ns_token_t){0}, ast);
    b->fn->insts[ns_array_last(b->fn->blocks[b->block].insts)[0]].module = create->lib;

    i32 values[5] = {
        id,
        ns_ssa_emit_value(b, NS_SSA_OP_CONST, -1, -1, ns_type_bool, ns_str_cstr(compute ? "true" : "false"),
                          (ns_token_t){.type = compute ? NS_TOKEN_TRUE : NS_TOKEN_FALSE}, ast),
        ns_ssa_emit_str_const(b, ns_shader_target_name(target), ast),
        entries[0],
        compute ? ns_ssa_emit_str_const(b, ns_str_cstr(""), ast) : entries[1],
    };
    i32 object = ns_ssa_emit_value(b, NS_SSA_OP_ALLOC, -1, ns_ssa_wasm32_size(b, st->st.st.t), st->st.st.t,
                                   st->name, (ns_token_t){0}, ast);
    for (i32 f = 0; f < 5 && f < (i32)ns_array_length(st->st.fields); ++f) {
        ns_ssa_inst store = NS_SSA_INST_INIT(NS_SSA_OP_STORE, ast);
        store.a = object;
        store.b = values[f];
        store.c = ns_ssa_wasm32_field_offset(b, st, f);
        store.target0 = ns_ssa_struct_field_size(b, st, f);
        store.type = st->st.fields[f].t;
        ns_ssa_emit_raw(b, store);
    }
    return object;
}

// The arithmetic a compound assignment (`+=`, `<<=`, ...) performs, or
// NS_SSA_OP_UNKNOWN for a plain `=`.
static ns_ssa_op ns_ssa_compound_op(ns_token_t op, ns_token_t *arith_out) {
    if (op.type != NS_TOKEN_ASSIGN_OP || op.val.len < 2) return NS_SSA_OP_UNKNOWN;
    ns_token_t arith = op;
    arith.val.len -= 1;
    if (arith_out) *arith_out = arith;
    if (ns_str_equals_STR(arith.val, "+")) return NS_SSA_OP_ADD;
    if (ns_str_equals_STR(arith.val, "-")) return NS_SSA_OP_SUB;
    if (ns_str_equals_STR(arith.val, "*")) return NS_SSA_OP_MUL;
    if (ns_str_equals_STR(arith.val, "/")) return NS_SSA_OP_DIV;
    if (ns_str_equals_STR(arith.val, "%")) return NS_SSA_OP_MOD;
    if (ns_str_equals_STR(arith.val, "&")) return NS_SSA_OP_BAND;
    if (ns_str_equals_STR(arith.val, "|")) return NS_SSA_OP_BOR;
    if (ns_str_equals_STR(arith.val, "^")) return NS_SSA_OP_BXOR;
    if (ns_str_equals_STR(arith.val, "<<")) return NS_SSA_OP_SHL;
    if (ns_str_equals_STR(arith.val, ">>")) return NS_SSA_OP_SHR;
    return NS_SSA_OP_UNKNOWN;
}

// `cur op rhs` for a compound assignment, typed as the target it updates.
static i32 ns_ssa_compound_value(ns_ssa_builder *b, ns_ast_t *n, i32 cur, i32 rhs, i32 i) {
    ns_token_t arith = {0};
    ns_ssa_op op = ns_ssa_compound_op(n->binary_expr.op, &arith);
    if (op == NS_SSA_OP_UNKNOWN || cur < 0) return rhs;
    ns_type ct = ns_ssa_value_type(b, cur);
    i32 next = ns_ssa_emit_value(b, op, cur, -1, ct, ns_str_null, arith, i);
    b->fn->insts[ns_array_last(b->fn->blocks[b->block].insts)[0]].b = rhs;
    return next;
}

// A number stored into a place of another number type takes that type, as the
// interpreter converts on assignment: an f32 result written to an f64 global
// has to be widened, not stored as its bit pattern. `return` does the same.
static i32 ns_ssa_coerce_number(ns_ssa_builder *b, i32 value, ns_type target, i32 ast) {
    if (value < 0 || ns_type_is_ref(target) || ns_type_is_array(target) || ns_type_is(target, NS_TYPE_ENUM)) {
        return value;
    }
    ns_type vt = ns_ssa_value_type(b, value);
    if (ns_type_is_ref(vt) || ns_type_is_array(vt)) return value;
    if (!ns_type_is_number(ns_enum_underlying_type(b->vm, target)) ||
        !ns_type_is_number(ns_enum_underlying_type(b->vm, vt)) || ns_type_equals(target, vt)) {
        return value;
    }
    return ns_ssa_emit_value(b, NS_SSA_OP_CAST, value, -1, target, ns_str_null, (ns_token_t){0}, ast);
}

static i32 ns_ssa_lower_assign(ns_ssa_builder *b, ns_ast_t *n, i32 i) {
    i32 rhs = ns_ssa_lower_expr(b, n->binary_expr.right);
    // A plain identifier read normally dereferences a ref. On the right side
    // of a simple assignment to another ref, however, the interpreter copies
    // the reference itself (for example `cursor = value_ref`). Preserve that
    // address here so the native path rebinds instead of copying through the
    // destination's current pointee.
    if (n->binary_expr.op.type == NS_TOKEN_ASSIGN) {
        i32 ref_rhs = ns_ssa_ref_identifier(b, n->binary_expr.right);
        if (ref_rhs >= 0) rhs = ref_rhs;
    }
    i32 left = n->binary_expr.left;
    ns_ast_t *ln = &b->ctx->nodes[left];
    if (ln->type == NS_AST_EXPR) {
        ln = &b->ctx->nodes[ln->expr.body];
    }

    if (ns_ssa_compound_op(n->binary_expr.op, ns_null) != NS_SSA_OP_UNKNOWN &&
        ln->type == NS_AST_PRIMARY_EXPR && ln->primary_expr.token.type == NS_TOKEN_IDENTIFIER) {
        i32 cur = -1;
        i32 local = ns_ssa_env_find(b->env, ln->primary_expr.token.val);
        i32 global = ns_ssa_global_index(b, ln->primary_expr.token.val);
        if (local >= 0) {
            cur = b->env[local].value;
            if (ns_type_is_ref(b->env[local].type)) {
                cur = ns_ssa_load_ref(b, cur, b->env[local].type, i);
            }
        } else if (global >= 0) {
            cur = ns_ssa_emit_value(b, NS_SSA_OP_GLOBAL_GET, -1, global, b->m->globals[global].type,
                                    ln->primary_expr.token.val, ln->primary_expr.token, i);
            if (ns_ssa_needs_box(b, ln->primary_expr.token.val) ||
                ns_type_is_ref(b->m->globals[global].type)) {
                cur = ns_ssa_load_ref(b, cur, b->m->globals[global].type, i);
            }
        }
        rhs = ns_ssa_compound_value(b, n, cur, rhs, i);
    }

    if (ln->type == NS_AST_PRIMARY_EXPR && ln->primary_expr.token.type == NS_TOKEN_IDENTIFIER) {
        rhs = ns_ssa_clone_struct(b, rhs, i);
        i32 local = ns_ssa_env_find(b->env, ln->primary_expr.token.val);
        i32 global = ns_ssa_global_index(b, ln->primary_expr.token.val);
        if (local >= 0 && ns_type_is(b->env[local].type, NS_TYPE_UNION)) {
            rhs = ns_ssa_union_wrap(b, rhs, b->env[local].type, i);
        } else if (local < 0 && global >= 0 && ns_type_is(b->m->globals[global].type, NS_TYPE_UNION)) {
            rhs = ns_ssa_union_wrap(b, rhs, b->m->globals[global].type, i);
        } else if (local >= 0) {
            rhs = ns_ssa_coerce_number(b, rhs, ns_type_set_ref(b->env[local].type, false), i);
        } else if (global >= 0) {
            rhs = ns_ssa_coerce_number(b, rhs, ns_type_set_ref(b->m->globals[global].type, false), i);
        }
        if (local >= 0 && ns_type_is_ref(b->env[local].type)) {
            if (ns_type_is_ref(ns_ssa_value_type(b, rhs))) {
                ns_ssa_env_bind(b, ln->primary_expr.token.val, rhs,
                                b->env[local].type);
                return rhs;
            }
            ns_type inner = ns_type_set_ref(b->env[local].type, false);
            if (ns_ssa_heap_payload(inner) && ns_type_is(inner, NS_TYPE_STRUCT)) {
                ns_ssa_inst copy = NS_SSA_INST_INIT(NS_SSA_OP_STORE, i);
                copy.a = b->env[local].value;
                copy.b = rhs;
                copy.c = 0;
                copy.target0 = ns_ssa_wasm32_size(b, inner);
                copy.type = inner;
                ns_ssa_emit_raw(b, copy);
            } else {
                ns_ssa_emit_store_off(b, b->env[local].value, rhs, 0, inner, i);
            }
            return rhs;
        }
        if (local < 0 && global >= 0) {
            // A ref to a heap payload -- a struct, an array, a string -- is the
            // pointer itself: ns_ssa_load_ref hands a read the global's value
            // unchanged. Writing through such a global would disagree with
            // every read of it, and a handle a native module returned (an
            // opaque `ref ui_renderer`, say) has no contents to write through
            // in the first place, so the assignment rebinds. A ref to a scalar
            // is a box, which reads and writes go through as doc/ref.md says.
            ns_bool ref_global = ns_type_is_ref(b->m->globals[global].type);
            ns_bool handle_global = ref_global &&
                ns_ssa_heap_payload(ns_type_set_ref(b->m->globals[global].type, false));
            ns_bool ref_rhs = ns_type_is_ref(ns_ssa_value_type(b, rhs));
            if (!ref_rhs && !handle_global &&
                (ns_ssa_needs_box(b, ln->primary_expr.token.val) || ref_global)) {
                i32 box = ns_ssa_emit_value(b, NS_SSA_OP_GLOBAL_GET, -1, global,
                                            b->m->globals[global].type,
                                            ln->primary_expr.token.val, ln->primary_expr.token, i);
                ns_type inner = ns_type_set_ref(b->m->globals[global].type, false);
                ns_ssa_emit_store_off(b, box, rhs, 0, inner, i);
                return rhs;
            }
            ns_ssa_inst store = NS_SSA_INST_INIT(NS_SSA_OP_GLOBAL_SET, i);
            store.a = rhs;
            store.c = global;
            store.type = b->m->globals[global].type;
            store.name = ln->primary_expr.token.val;
            ns_ssa_emit_raw(b, store);
            return rhs;
        }
        ns_type rhs_type = ns_ssa_value_type(b, rhs);
        i32 dst = ns_ssa_emit_value(b, NS_SSA_OP_COPY, rhs, -1, rhs_type, ln->primary_expr.token.val, ln->primary_expr.token, i);
        ns_ssa_env_bind(b, ln->primary_expr.token.val, dst, rhs_type);
        ns_ssa_foreach_assign_writeback(b, ln->primary_expr.token.val, i);
        if (b->capture_env >= 0) {
            for (i32 ci = 0, cl = (i32)ns_array_length(b->captures); ci < cl; ++ci) {
                if (ns_str_equals(b->captures[ci].name, ln->primary_expr.token.val)) {
                    ns_ssa_emit_store_off(b, b->capture_env, dst, b->captures[ci].offset,
                                          b->captures[ci].type, i);
                    break;
                }
            }
        }
        return dst;
    }

    if (ln->type == NS_AST_INDEX_EXPR) {
        i32 table = ns_ssa_lower_expr(b, ln->index_expr.table);
        i32 index = ns_ssa_lower_expr(b, ln->index_expr.expr);
        ns_type table_type = ns_ssa_value_type(b, table);
        if (ns_type_is_array(table_type)) {
            ns_type element = table_type;
            element.array = false;
            if (ns_ssa_compound_op(n->binary_expr.op, ns_null) != NS_SSA_OP_UNKNOWN) {
                i32 cur = ns_ssa_emit_value(b, NS_SSA_OP_INDEX, table, ns_ssa_wasm32_size(b, element), element,
                                            ns_str_null, (ns_token_t){0}, i);
                b->fn->insts[ns_array_last(b->fn->blocks[b->block].insts)[0]].b = index;
                rhs = ns_ssa_compound_value(b, n, cur, rhs, i);
            }
            rhs = ns_ssa_coerce_number(b, rhs, element, i);
            ns_ssa_inst store = NS_SSA_INST_INIT(NS_SSA_OP_ARRAY_STORE, i);
            store.a = table;
            store.b = rhs;
            store.target0 = index;
            store.c = ns_ssa_wasm32_size(b, element);
            store.type = element;
            ns_ssa_emit_raw(b, store);
            return rhs;
        }
        if (ns_type_is(table_type, NS_TYPE_DICT)) {
            if (ns_ssa_compound_op(n->binary_expr.op, ns_null) != NS_SSA_OP_UNKNOWN) {
                i32 get_args[2] = {table, index};
                ns_type val = ns_type_unknown;
                i32 tidx = ns_type_index(table_type);
                if (tidx >= 0 && tidx < (i32)ns_array_length(b->vm->symbols)) val = b->vm->symbols[tidx].ct.val;
                i32 cur = ns_ssa_emit_named_call(b, "ns_rt_map_get", get_args, 2, val, i);
                rhs = ns_ssa_compound_value(b, n, cur, rhs, i);
            }
            {
                i32 tidx = ns_type_index(table_type);
                if (tidx >= 0 && tidx < (i32)ns_array_length(b->vm->symbols)) {
                    rhs = ns_ssa_coerce_number(b, rhs, b->vm->symbols[tidx].ct.val, i);
                }
            }
            i32 args[3] = {table, index, rhs};
            ns_ssa_emit_named_call(b, "ns_rt_map_set", args, 3, ns_type_void, i);
            return rhs;
        }
    }

    if (ln->type == NS_AST_MEMBER_EXPR) {
        i32 object = ns_ssa_lower_expr(b, ln->member_expr.left);
        ns_type object_type = ns_ssa_value_type(b, object);
        ns_ast_t *member = ns_ssa_unwrap_expr(b, ln->member_expr.right);
        if (ns_type_is(object_type, NS_TYPE_STRUCT) && member && member->type == NS_AST_PRIMARY_EXPR) {
            ns_symbol *st = &b->vm->symbols[ns_type_index(object_type)];
            i32 field = ns_struct_field_index(st, member->primary_expr.token.val);
            if (field >= 0) {
                ns_bool native = ns_ssa_native_struct(b, object_type);
                if (ns_ssa_compound_op(n->binary_expr.op, ns_null) != NS_SSA_OP_UNKNOWN) {
                    i32 cur = ns_ssa_emit_value(b, NS_SSA_OP_LOAD, object, ns_ssa_field_off(b, st, field, native),
                                                st->st.fields[field].t, member->primary_expr.token.val,
                                                member->primary_expr.token, i);
                    b->fn->insts[ns_array_last(b->fn->blocks[b->block].insts)[0]].target0 =
                        ns_ssa_field_sz(b, st, field, native);
                    rhs = ns_ssa_compound_value(b, n, cur, rhs, i);
                }
                rhs = ns_ssa_coerce_number(b, rhs, st->st.fields[field].t, i);
                ns_ssa_inst store = NS_SSA_INST_INIT(NS_SSA_OP_STORE, i);
                store.a = object;
                store.b = rhs;
                store.c = ns_ssa_field_off(b, st, field, native);
                store.target0 = ns_ssa_field_sz(b, st, field, native);
                store.type = st->st.fields[field].t;
                ns_ssa_emit_raw(b, store);
                return rhs;
            }
        }
    }

    ns_ssa_inst trap = NS_SSA_INST_INIT(NS_SSA_OP_TRAP, i);
    trap.a = rhs;
    ns_ssa_emit_raw(b, trap);
    return rhs;
}

static i32 ns_ssa_lower_expr(ns_ssa_builder *b, i32 i) {
    if (i <= 0) return -1;
    ns_ast_t *n = &b->ctx->nodes[i];
    switch (n->type) {
    case NS_AST_EXPR:
        return ns_ssa_lower_expr(b, n->expr.body);
    case NS_AST_PRIMARY_EXPR:
        return ns_ssa_lower_primary(b, n, i);
    case NS_AST_BINARY_EXPR: {
        if (n->binary_expr.op.type == NS_TOKEN_ASSIGN || n->binary_expr.op.type == NS_TOKEN_ASSIGN_OP) {
            return ns_ssa_lower_assign(b, n, i);
        }
        i32 lhs = ns_ssa_lower_expr(b, n->binary_expr.left);
        ns_ssa_op op = ns_ssa_binary_op(n->binary_expr.op);
        ns_type lhs_type = ns_ssa_value_type(b, lhs);
        if ((op == NS_SSA_OP_AND || op == NS_SSA_OP_OR) && ns_type_is(lhs_type, NS_TYPE_BOOL)) {
            i32 rhs_block = ns_ssa_new_block(b, n->binary_expr.right);
            i32 merge = ns_ssa_new_block(b, i);
            i32 lhs_exit = b->block;
            if (op == NS_SSA_OP_AND) ns_ssa_emit_branch(b, lhs, rhs_block, merge, i);
            else ns_ssa_emit_branch(b, lhs, merge, rhs_block, i);
            b->block = rhs_block;
            b->fn->blocks[rhs_block].terminated = false;
            i32 rhs = ns_ssa_lower_expr(b, n->binary_expr.right);
            i32 rhs_exit = b->block;
            if (!b->fn->blocks[rhs_exit].terminated) ns_ssa_emit_jump(b, merge, i);
            b->block = merge;
            b->fn->blocks[merge].terminated = false;
            i32 dst = ns_ssa_emit_value(b, NS_SSA_OP_PHI, lhs, -1, ns_type_bool,
                                        ns_str_null, n->binary_expr.op, i);
            ns_ssa_inst *phi = &b->fn->insts[ns_array_last(b->fn->blocks[merge].insts)[0]];
            ns_ssa_phi_set_incoming(phi, lhs_exit, lhs);
            ns_ssa_phi_set_incoming(phi, rhs_exit, rhs);
            return dst;
        }
        i32 rhs = ns_ssa_lower_expr(b, n->binary_expr.right);
        ns_type rhs_type = ns_ssa_value_type(b, rhs);
        if (ns_type_is(lhs_type, NS_TYPE_STRUCT) || ns_type_is(rhs_type, NS_TYPE_STRUCT)) {
            ns_str ln = ns_vm_get_type_name(b->vm, lhs_type);
            ns_str rn = ns_vm_get_type_name(b->vm, rhs_type);
            ns_str fname = ns_ops_override_name(ln, rn, n->binary_expr.op);
            if (fname.data) ns_array_push(b->m->owned_strings, fname);
            ns_symbol *fn = fname.len > 0 ? ns_vm_find_symbol(b->vm, fname, true) : ns_null;
            if (fn && fn->type == NS_SYMBOL_FN) {
                i32 a0 = ns_ssa_clone_struct(b, lhs, n->binary_expr.left);
                i32 a1 = ns_ssa_clone_struct(b, rhs, n->binary_expr.right);
                i32 args[2] = {a0, a1};
                return ns_ssa_emit_named_call(b, fname.data, args, 2, fn->fn.ret, i);
            }
            ns_ssa_inst trap = NS_SSA_INST_INIT(NS_SSA_OP_TRAP, i);
            trap.a = lhs;
            trap.b = rhs;
            ns_ssa_emit_raw(b, trap);
            return -1;
        }
        if (op == NS_SSA_OP_UNKNOWN) {
            ns_ssa_inst trap = NS_SSA_INST_INIT(NS_SSA_OP_TRAP, i);
            trap.a = lhs;
            trap.b = rhs;
            ns_ssa_emit_raw(b, trap);
            return -1;
        }
        if (lhs_type.type != rhs_type.type &&
            ns_type_is_number(lhs_type) && ns_type_is_number(rhs_type)) {
            ns_type up = ns_vm_number_type_upgrade(lhs_type, rhs_type);
            if (!ns_type_is(up, NS_TYPE_UNKNOWN) && up.type != lhs_type.type) {
                lhs = ns_ssa_emit_value(b, NS_SSA_OP_CAST, lhs, -1, up, ns_str_null,
                                        n->binary_expr.op, i);
                lhs_type = up;
            }
            if (!ns_type_is(up, NS_TYPE_UNKNOWN) && up.type != rhs_type.type) {
                rhs = ns_ssa_emit_value(b, NS_SSA_OP_CAST, rhs, -1, up, ns_str_null,
                                        n->binary_expr.op, i);
                rhs_type = up;
            }
        }
        ns_type result_type = lhs_type;
        if (op == NS_SSA_OP_EQ || op == NS_SSA_OP_NE || op == NS_SSA_OP_LT || op == NS_SSA_OP_LE ||
            op == NS_SSA_OP_GT || op == NS_SSA_OP_GE || op == NS_SSA_OP_AND || op == NS_SSA_OP_OR) {
            result_type = ns_type_bool;
        }
        i32 dst = ns_ssa_emit_value(b, op, lhs, -1, result_type, ns_str_null, n->binary_expr.op, i);
        ns_ssa_inst *inst = &b->fn->insts[ns_array_last(b->fn->blocks[b->block].insts)[0]];
        inst->b = rhs;
        return dst;
    }
    case NS_AST_UNARY_EXPR: {
        i32 v = ns_ssa_lower_expr(b, n->unary_expr.expr);
        ns_type vt = ns_ssa_value_type(b, v);
        if (ns_str_equals_STR(n->unary_expr.op.val, "~")) {
            ns_str owned = ns_str_range(ns_malloc(3), 2);
            memcpy(owned.data, "-1", 3);
            ns_array_push(b->m->owned_strings, owned);
            i32 ones = ns_ssa_emit_value(b, NS_SSA_OP_CONST, -1, -1, ns_type_i64, owned,
                                        (ns_token_t){.type = NS_TOKEN_INT_LITERAL, .val = owned}, i);
            i32 dst = ns_ssa_emit_value(b, NS_SSA_OP_BXOR, v, -1, vt, ns_str_null, n->unary_expr.op, i);
            b->fn->insts[ns_array_last(b->fn->blocks[b->block].insts)[0]].b = ones;
            return dst;
        }
        if (n->unary_expr.op.type == NS_TOKEN_REF) {
            ns_ast_t *inner = ns_ssa_unwrap_expr(b, n->unary_expr.expr);
            if (inner && inner->type == NS_AST_PRIMARY_EXPR &&
                inner->primary_expr.token.type == NS_TOKEN_IDENTIFIER) {
                ns_str name = inner->primary_expr.token.val;
                i32 local = ns_ssa_env_find(b->env, name);
                if (local >= 0) {
                    if (ns_type_is_ref(b->env[local].type)) return b->env[local].value;
                    i32 boxed = ns_ssa_make_ref(b, b->env[local].value, b->env[local].type, i);
                    ns_ssa_env_bind(b, name, boxed, ns_type_set_ref(b->env[local].type, true));
                    return boxed;
                }
                i32 global = ns_ssa_global_index(b, name);
                if (global >= 0) {
                    i32 gv = ns_ssa_emit_value(b, NS_SSA_OP_GLOBAL_GET, -1, global,
                                               b->m->globals[global].type, name,
                                               inner->primary_expr.token, i);
                    if (ns_type_is_ref(b->m->globals[global].type)) return gv;
                    i32 boxed = ns_ssa_make_ref(b, gv, b->m->globals[global].type, i);
                    ns_ssa_inst store = NS_SSA_INST_INIT(NS_SSA_OP_GLOBAL_SET, i);
                    store.a = boxed;
                    store.c = global;
                    store.type = ns_type_set_ref(b->m->globals[global].type, true);
                    store.name = name;
                    ns_ssa_emit_raw(b, store);
                    b->m->globals[global].type = store.type;
                    return boxed;
                }
            }
            if (ns_type_is_ref(vt)) return v;
            return ns_ssa_make_ref(b, v, vt, i);
        }
        if (n->unary_expr.op.type == NS_TOKEN_AWAIT) {
            ns_type result = (ns_type){.type = NS_TYPE_ANY};
            if (ns_type_is(vt, NS_TYPE_TASK)) {
                i32 tidx = ns_type_index(vt);
                if (tidx >= 0 && tidx < (i32)ns_array_length(b->vm->symbols)) {
                    result = b->vm->symbols[tidx].ct.val;
                }
            }
            i32 args[1] = {v};
            return ns_ssa_emit_named_call(b, "ns_rt_task_await", args, 1, result, i);
        }
        ns_ssa_op op = NS_SSA_OP_UNKNOWN;
        if (ns_str_equals_STR(n->unary_expr.op.val, "-")) op = NS_SSA_OP_NEG;
        if (ns_str_equals_STR(n->unary_expr.op.val, "!")) op = NS_SSA_OP_NOT;
        if (op == NS_SSA_OP_UNKNOWN) {
            ns_ssa_inst trap = NS_SSA_INST_INIT(NS_SSA_OP_TRAP, i);
            trap.a = v;
            ns_ssa_emit_raw(b, trap);
            return -1;
        }
        if (op == NS_SSA_OP_NOT) vt = ns_type_bool;
        return ns_ssa_emit_value(b, op, v, -1, vt, ns_str_null, n->unary_expr.op, i);
    }
    case NS_AST_CALL_EXPR: {
        ns_ast_t *cb_callee = ns_ssa_unwrap_expr(b, n->call_expr.callee);
        ns_ast_t *cb_arg = n->call_expr.arg_count == 1 ? ns_ssa_unwrap_expr(b, n->next) : ns_null;
        if (cb_callee && cb_callee->type == NS_AST_MEMBER_EXPR &&
            cb_arg && cb_arg->type == NS_AST_BLOCK_EXPR) {
            i32 obj = ns_ssa_lower_expr(b, cb_callee->member_expr.left);
            i32 closure = ns_ssa_lower_expr(b, n->next);
            i32 cb_args[1] = {closure};
            i32 tramp = ns_ssa_emit_named_call(b, "ns_rt_callback", cb_args, 1, ns_type_i64, i);
            ns_type ot = ns_ssa_value_type(b, obj);
            ns_ast_t *member = ns_ssa_unwrap_expr(b, cb_callee->member_expr.right);
            if (ns_type_is(ot, NS_TYPE_STRUCT) && member && member->type == NS_AST_PRIMARY_EXPR) {
                ns_symbol *st = &b->vm->symbols[ns_type_index(ot)];
                i32 field = ns_struct_field_index(st, member->primary_expr.token.val);
                if (field >= 0) {
                    ns_bool native = ns_ssa_native_struct(b, ot);
                    ns_ssa_inst store = NS_SSA_INST_INIT(NS_SSA_OP_STORE, i);
                    store.a = obj;
                    store.b = tramp;
                    store.c = ns_ssa_field_off(b, st, field, native);
                    store.target0 = ns_ssa_field_sz(b, st, field, native);
                    store.type = st->st.fields[field].t;
                    ns_ssa_emit_raw(b, store);
                    return tramp;
                }
            }
            ns_ssa_inst trap = NS_SSA_INST_INIT(NS_SSA_OP_TRAP, i);
            trap.a = tramp;
            ns_ssa_emit_raw(b, trap);
            return tramp;
        }
        ns_ast_t *builtin = ns_ssa_unwrap_expr(b, n->call_expr.callee);
        if (builtin && builtin->type == NS_AST_PRIMARY_EXPR &&
            builtin->primary_expr.token.type == NS_TOKEN_IDENTIFIER &&
            n->call_expr.arg_count == 2) {
            ns_str bname = builtin->primary_expr.token.val;
            ns_bool is_insert = ns_str_equals_STR(bname, "insert");
            ns_bool is_has = ns_str_equals_STR(bname, "has");
            ns_bool is_remove = ns_str_equals_STR(bname, "remove");
            ns_symbol *user = ns_vm_find_symbol(b->vm, bname, false);
            if ((is_insert || is_has || is_remove) && (!user || user->type != NS_SYMBOL_FN)) {
                i32 a0n = n->next;
                i32 a1n = a0n > 0 ? b->ctx->nodes[a0n].next : 0;
                i32 c = ns_ssa_lower_expr(b, a0n);
                i32 k = ns_ssa_lower_expr(b, a1n);
                i32 args[2] = {c, k};
                const char *rt = is_insert ? "ns_rt_map_insert" : is_has ? "ns_rt_map_has" : "ns_rt_map_remove";
                return ns_ssa_emit_named_call(b, rt, args, 2, ns_type_bool, i);
            }
        }
        ns_type result_type = ns_type_unknown;
        ns_str callee_name = ns_str_null;
        ns_str callee_module = ns_str_null;
        ns_ast_t *callee_node = ns_ssa_unwrap_expr(b, n->call_expr.callee);
        ns_symbol *callee_sym = ns_null;
        ns_bool value_call = false;
        if (callee_node && callee_node->type == NS_AST_PRIMARY_EXPR &&
            callee_node->primary_expr.token.type == NS_TOKEN_IDENTIFIER) {
            ns_str cname = callee_node->primary_expr.token.val;
            if (ns_ssa_env_find(b->env, cname) >= 0) value_call = true;
            else {
                i32 gi = ns_ssa_global_index(b, cname);
                if (gi >= 0 && (ns_type_is(b->m->globals[gi].type, NS_TYPE_FN) ||
                                ns_type_is(b->m->globals[gi].type, NS_TYPE_BLOCK))) {
                    value_call = true;
                }
            }
        }
        if (!value_call) {
            if (n->call_expr.rt >= 0 && n->call_expr.rt < (i32)ns_array_length(b->vm->symbols)) {
                callee_sym = &b->vm->symbols[n->call_expr.rt];
            } else if (callee_node && callee_node->type == NS_AST_PRIMARY_EXPR &&
                       callee_node->primary_expr.token.type == NS_TOKEN_IDENTIFIER) {
                callee_sym = ns_vm_find_symbol(b->vm, callee_node->primary_expr.token.val, false);
            }
        }
        if (callee_sym && callee_sym->type == NS_SYMBOL_STRUCT) {
            return ns_ssa_lower_struct_ctor(b, n, callee_sym, i);
        }
        ns_bool skip_clone = false;
        ns_bool async_call = false;
        if (callee_sym && callee_sym->type == NS_SYMBOL_FN) {
            result_type = ns_enum_underlying_type(b->vm, callee_sym->fn.ret);
            callee_name = callee_sym->name;
            callee_module = callee_sym->lib;
            i32 folded = ns_ssa_fold_shader_call(b, n, i, callee_name, callee_module);
            if (folded >= 0) return folded;
            if (ns_return_is_error(b->fold_error)) return -1;
            ns_bool gpu_graphics = ns_str_equals_STR(callee_name, "gpu_shader_graphics");
            ns_bool gpu_compute = ns_str_equals_STR(callee_name, "gpu_shader_compute");
            if (!b->wasm_target && ns_str_equals_STR(callee_module, "gpu") && (gpu_graphics || gpu_compute)) {
                i32 specialized = ns_ssa_lower_gpu_shader_ctor(b, n, i, gpu_compute);
                if (specialized >= 0) return specialized;
                if (ns_return_is_error(b->fold_error)) return -1;
            }
            // `ref fn` always crosses the FFI boundary, and so do the regular
            // wrappers of host modules like gpu.ns: only simd/std/task bodies
            // are compiled into this object, so anything else stays an import.
            if (callee_sym->fn.fn.t.ref ||
                (!ns_str_is_empty(callee_sym->lib) && !ns_ssa_embed_fn_body(b, callee_sym->lib))) {
                ns_ssa_record_import(b, callee_sym);
            } else {
                callee_module = ns_str_null;
            }
            skip_clone = ns_str_equals_STR(callee_sym->name, "next");
            async_call = callee_sym->fn.fn_type == NS_FN_ASYNC && !callee_sym->fn.fn.t.ref;
        }
        i32 callee = -1;
        if (value_call || callee_name.len == 0) {
            callee = ns_ssa_lower_expr(b, n->call_expr.callee);
        }
        if (value_call || callee_name.len == 0) {
            ns_type ct = ns_ssa_value_type(b, callee);
            if (ns_type_is(ct, NS_TYPE_FN) || ns_type_is(ct, NS_TYPE_BLOCK)) {
                value_call = true;
                result_type = ns_ssa_callable_ret(b, ct);
                callee_name = ns_str_null;
            }
        }
        i32 next = n->next;
        i32 *avals = ns_null;
        if (value_call) ns_array_push(avals, callee);
        ns_bool is_dispatch = ns_str_equals_STR(callee_name, "dispatch") &&
                              ns_str_equals(callee_module, ns_str_cstr("task"));
        for (i32 ai = 0; ai < n->call_expr.arg_count && next > 0; ++ai) {
            i32 av = -1;
            ns_bool by_ref = callee_sym && callee_sym->type == NS_SYMBOL_FN &&
                             ai < (i32)ns_array_length(callee_sym->fn.args) &&
                             ns_type_is_ref(callee_sym->fn.args[ai].val.t);
            if (is_dispatch && ai == 0) {
                ns_ast_t *qn = ns_ssa_unwrap_expr(b, next);
                if (qn && qn->type == NS_AST_PRIMARY_EXPR &&
                    qn->primary_expr.token.type == NS_TOKEN_IDENTIFIER) {
                    ns_str qn_name = qn->primary_expr.token.val;
                    i32 qv = -1;
                    if (ns_str_equals_STR(qn_name, "queue_main")) qv = 0;
                    else if (ns_str_equals_STR(qn_name, "queue_worker")) qv = 1;
                    else if (ns_str_equals_STR(qn_name, "queue_idle")) qv = 2;
                    if (qv >= 0) av = ns_ssa_emit_i32_const(b, qv, next);
                }
            }
            if (av < 0 && by_ref) av = ns_ssa_ref_identifier(b, next);
            if (av < 0) av = ns_ssa_lower_expr(b, next);
            // A plain struct is copied where it crosses a value boundary, but a
            // parameter declared `ref` is not such a boundary: the callee is
            // being handed the caller's own storage to write through, and a
            // copy here would leave every write it makes in the copy.
            if (!skip_clone && !by_ref) av = ns_ssa_clone_struct(b, av, next);
            if (callee_sym && callee_sym->type == NS_SYMBOL_FN &&
                ai < (i32)ns_array_length(callee_sym->fn.args)) {
                ns_type pt = callee_sym->fn.args[ai].val.t;
                ns_type at = ns_ssa_value_type(b, av);
                if (ns_type_is_unknown(at)) {
                    at = ns_ssa_type_literal(b, av, pt);
                }
                if (!ns_type_is_ref(pt) && !ns_type_is(pt, NS_TYPE_ENUM) &&
                    ns_type_is_number(ns_enum_underlying_type(b->vm, pt)) &&
                    ns_type_is_number(ns_enum_underlying_type(b->vm, at)) &&
                    !ns_type_equals(pt, at)) {
                    av = ns_ssa_emit_value(b, NS_SSA_OP_CAST, av, -1, pt,
                                           ns_str_null, (ns_token_t){0}, next);
                }
                if (ns_type_is(pt, NS_TYPE_UNION)) av = ns_ssa_union_wrap(b, av, pt, next);
                if (ns_type_is_ref(pt) && !ns_type_is_ref(ns_ssa_value_type(b, av))) {
                    av = ns_ssa_make_ref(b, av, ns_ssa_value_type(b, av), next);
                }
                if (!b->wasm_target && !ns_str_is_empty(callee_module)) {
                    av = ns_ssa_ffi_struct_box(b, av, pt, next);
                }
            }
            ns_array_push(avals, av);
            next = b->ctx->nodes[next].next;
        }
        i32 nargs = (i32)ns_array_length(avals);
        if (!b->wasm_target && ns_str_equals_STR(callee_module, "shader")) {
            i32 lowered = ns_ssa_lower_shader_intrinsic(b, callee_name, avals, nargs, result_type, i);
            ns_array_free(avals);
            return lowered;
        }
        if (async_call && !value_call) {
            i32 fnaddr = ns_ssa_emit_value(b, NS_SSA_OP_FNADDR, -1, -1, ns_type_i64, callee_name,
                                           (ns_token_t){0}, i);
            i32 zero = ns_ssa_emit_i32_const(b, 0, i);
            i32 nconst = ns_ssa_emit_i32_const(b, nargs, i);
            i32 qconst = ns_ssa_emit_i32_const(b, 1, i);
            i32 spawn_args[8];
            spawn_args[0] = fnaddr;
            spawn_args[1] = zero;
            spawn_args[2] = nconst;
            spawn_args[3] = nargs > 0 ? avals[0] : zero;
            spawn_args[4] = nargs > 1 ? avals[1] : zero;
            spawn_args[5] = nargs > 2 ? avals[2] : zero;
            spawn_args[6] = nargs > 3 ? avals[3] : zero;
            spawn_args[7] = qconst;
            ns_array_free(avals);
#ifdef NS_INCREMENTAL_DARWIN
            b->fresh_body = true;
#endif
            ns_type handle_t = ns_task_type(b->vm, result_type);
            return ns_ssa_emit_named_call(b, "ns_rt_task_spawn", spawn_args, 8, handle_t, i);
        }
        for (i32 ai = 0; ai < nargs; ++ai) {
            ns_ssa_inst arg = NS_SSA_INST_INIT(NS_SSA_OP_ARG, i);
            arg.a = avals[ai];
            ns_ssa_emit_raw(b, arg);
        }
        ns_array_free(avals);
        i32 value = ns_ssa_emit_value(b, NS_SSA_OP_CALL, callee, nargs,
                                      result_type, callee_name, (ns_token_t){0}, i);
        ns_ssa_inst *call = &b->fn->insts[ns_array_last(b->fn->blocks[b->block].insts)[0]];
        call->module = callee_module;
        return value;
    }
    case NS_AST_CAST_EXPR: {
        i32 src = ns_ssa_lower_expr(b, n->cast_expr.expr);
        ns_return_type parsed = ns_vm_parse_type_by_token(b->vm, n->cast_expr.type,
                                                          ns_ast_state_loc(b->ctx, n->state));
        ns_type dst = ns_return_is_error(parsed) ? ns_type_unknown : parsed.r;
        dst = ns_enum_underlying_type(b->vm, dst);
        ns_type src_t = ns_ssa_value_type(b, src);
        if (ns_type_is_unknown(src_t)) {
            src_t = ns_ssa_type_literal(b, src, ns_type_unknown);
        }
        if (ns_type_is_ref(src_t) && !ns_type_is_array(src_t) &&
            ns_type_is_number(ns_type_set_ref(src_t, false)) && ns_type_is_number(dst)) {
            src = ns_ssa_load_ref(b, src, src_t, i);
            src_t = ns_ssa_value_type(b, src);
        }
        if (!b->wasm_target && ns_type_is_fp4(dst) && ns_type_is(src_t, NS_TYPE_F32)) {
            return ns_ssa_emit_named_call(b, "ns_rt_fp4_encode", &src, 1, dst, i);
        }
        if (!b->wasm_target && ns_type_is_fp4(src_t) && ns_type_is(dst, NS_TYPE_F32)) {
            return ns_ssa_emit_named_call(b, "ns_rt_fp4_decode", &src, 1, dst, i);
        }
        if (ns_type_is(dst, NS_TYPE_UNION)) return ns_ssa_union_wrap(b, src, dst, i);
        if (ns_type_is(src_t, NS_TYPE_UNION) && !ns_type_is(dst, NS_TYPE_UNION)) {
            return ns_ssa_union_unwrap(b, src, dst, i);
        }
        return ns_ssa_emit_value(b, NS_SSA_OP_CAST, src, -1, dst, ns_str_null, n->cast_expr.type, i);
    }
    case NS_AST_MEMBER_EXPR: {
        ns_symbol *en = ns_ssa_enum_from_expr(b, n->member_expr.left);
        ns_ast_t *member = ns_ssa_unwrap_expr(b, n->member_expr.right);
        if (en && member && member->type == NS_AST_PRIMARY_EXPR) {
            i32 mi = ns_enum_member_index(en, member->primary_expr.token.val);
            if (mi >= 0) {
                ns_str literal = ns_ssa_enum_literal(b, en, en->en.members[mi].value);
                ns_token_t token = {.type = NS_TOKEN_INT_LITERAL, .val = literal};
                return ns_ssa_emit_value(b, NS_SSA_OP_CONST, -1, -1, en->en.underlying,
                                         literal, token, i);
            }
        }
        i32 obj = ns_ssa_lower_expr(b, n->member_expr.left);
        ns_type object_type = ns_ssa_value_type(b, obj);
        if (member && member->type == NS_AST_PRIMARY_EXPR &&
            (ns_type_is_array(object_type) || ns_type_is(object_type, NS_TYPE_STRING) ||
             ns_type_is(object_type, NS_TYPE_DICT) || ns_type_is(object_type, NS_TYPE_SET)) &&
            (ns_str_equals_STR(member->primary_expr.token.val, "len") ||
             ns_str_equals_STR(member->primary_expr.token.val, "size") ||
             ns_str_equals_STR(member->primary_expr.token.val, "cap"))) {
            i32 offset = ns_str_equals_STR(member->primary_expr.token.val, "cap") ? 8 : 4;
            return ns_ssa_emit_value(b, NS_SSA_OP_LOAD, obj, offset, ns_type_i32,
                                     member->primary_expr.token.val, member->primary_expr.token, i);
        }
        if (ns_type_is(object_type, NS_TYPE_STRUCT) && member && member->type == NS_AST_PRIMARY_EXPR) {
            ns_symbol *st = &b->vm->symbols[ns_type_index(object_type)];
            i32 field = ns_struct_field_index(st, member->primary_expr.token.val);
            if (field >= 0) {
                ns_bool native = ns_ssa_native_struct(b, object_type);
                i32 result = ns_ssa_emit_value(b, NS_SSA_OP_LOAD, obj,
                                               ns_ssa_field_off(b, st, field, native),
                                               st->st.fields[field].t, member->primary_expr.token.val,
                                               member->primary_expr.token, i);
                b->fn->insts[ns_array_last(b->fn->blocks[b->block].insts)[0]].target0 =
                    ns_ssa_field_sz(b, st, field, native);
                return result;
            }
        }
        i32 field = ns_ssa_lower_expr(b, n->member_expr.right);
        i32 dst = ns_ssa_emit_value(b, NS_SSA_OP_MEMBER, obj, -1, ns_type_unknown, ns_str_null, (ns_token_t){0}, i);
        b->fn->insts[ns_array_last(b->fn->blocks[b->block].insts)[0]].b = field;
        return dst;
    }
    case NS_AST_INDEX_EXPR: {
        i32 table = ns_ssa_lower_expr(b, n->index_expr.table);
        i32 idx = ns_ssa_lower_expr(b, n->index_expr.expr);
        ns_type table_type = ns_ssa_value_type(b, table);
        ns_type element = ns_type_unknown;
        i32 stride = 0;
        if (ns_type_is_array(table_type)) {
            element = table_type;
            element.array = false;
            stride = ns_ssa_wasm32_size(b, element);
        } else if (ns_type_is(table_type, NS_TYPE_STRING)) {
            element = ns_type_i32;
            stride = 1;
        } else if (ns_type_is(table_type, NS_TYPE_DICT)) {
            i32 args[2] = {table, idx};
            ns_type val = ns_type_unknown;
            i32 tidx = ns_type_index(table_type);
            if (tidx >= 0 && tidx < (i32)ns_array_length(b->vm->symbols)) val = b->vm->symbols[tidx].ct.val;
            return ns_ssa_emit_named_call(b, "ns_rt_map_get", args, 2, val, i);
        }
        i32 dst = ns_ssa_emit_value(b, NS_SSA_OP_INDEX, table, stride, element, ns_str_null, (ns_token_t){0}, i);
        ns_ssa_inst *inst = &b->fn->insts[ns_array_last(b->fn->blocks[b->block].insts)[0]];
        inst->b = idx;
        return dst;
    }
    case NS_AST_DESIG_EXPR: {
        ns_symbol *st = ns_vm_find_symbol(b->vm, n->desig_expr.name.val, true);
        if (!st || st->type != NS_SYMBOL_STRUCT) break;
        i32 object = ns_ssa_emit_value(b, NS_SSA_OP_ALLOC, -1, ns_ssa_wasm32_size(b, st->st.st.t),
                                       st->st.st.t, n->desig_expr.name.val, n->desig_expr.name, i);
        ns_ast_t *field_node = n;
        for (i32 field_i = 0; field_i < n->desig_expr.count; ++field_i) {
            field_node = &b->ctx->nodes[field_node->next];
            i32 resolved = field_node->field_def.rt.index;
            i32 value = ns_ssa_lower_expr(b, field_node->field_def.expr);
            value = ns_ssa_coerce_number(b, value, st->st.fields[resolved].t, field_node->field_def.expr);
            ns_ssa_inst store = NS_SSA_INST_INIT(NS_SSA_OP_STORE, field_node->field_def.expr);
            store.a = object;
            store.b = value;
            store.c = ns_ssa_wasm32_field_offset(b, st, resolved);
            store.target0 = ns_ssa_struct_field_size(b, st, resolved);
            store.type = st->st.fields[resolved].t;
            ns_ssa_emit_raw(b, store);
        }
        return object;
    }
    case NS_AST_ARRAY_EXPR: {
        ns_type array_type = n->array_expr.rt;
        if (ns_type_is(array_type, NS_TYPE_DICT) || ns_type_is(array_type, NS_TYPE_SET)) {
            i32 count = n->array_expr.literal
                ? ns_ssa_emit_i32_const(b, n->array_expr.elem_count, i)
                : ns_ssa_lower_expr(b, n->array_expr.count_expr);
            i32 flags = ns_ssa_emit_i32_const(b, ns_ssa_map_flags(b, array_type), i);
            i32 args[2] = {count, flags};
            return ns_ssa_emit_named_call(b, "ns_rt_map_new", args, 2, array_type, i);
        }
        ns_type element = array_type;
        element.array = false;
        i32 stride = ns_ssa_wasm32_size(b, element);
        i32 count;
        if (n->array_expr.literal) {
            char count_text[24];
            i32 count_len = snprintf(count_text, sizeof(count_text), "%d", n->array_expr.elem_count);
            ns_str owned = ns_str_range(ns_malloc((szt)count_len + 1), count_len);
            memcpy(owned.data, count_text, (szt)count_len + 1);
            ns_array_push(b->m->owned_strings, owned);
            count = ns_ssa_emit_value(b, NS_SSA_OP_CONST, -1, -1, ns_type_i32, owned,
                                      (ns_token_t){.type = NS_TOKEN_INT_LITERAL, .val = owned}, i);
        } else {
            count = ns_ssa_lower_expr(b, n->array_expr.count_expr);
        }
        i32 array = ns_ssa_emit_value(b, NS_SSA_OP_ARRAY_NEW, count, stride, array_type,
                                      ns_str_null, (ns_token_t){0}, i);
        if (n->array_expr.literal) {
            i32 next = n->next;
            for (i32 element_i = 0; element_i < n->array_expr.elem_count; ++element_i) {
                i32 value = ns_ssa_lower_expr(b, next);
                char index_text[24];
                i32 index_len = snprintf(index_text, sizeof(index_text), "%d", element_i);
                ns_str owned = ns_str_range(ns_malloc((szt)index_len + 1), index_len);
                memcpy(owned.data, index_text, (szt)index_len + 1);
                ns_array_push(b->m->owned_strings, owned);
                i32 index = ns_ssa_emit_value(b, NS_SSA_OP_CONST, -1, -1, ns_type_i32, owned,
                                              (ns_token_t){.type = NS_TOKEN_INT_LITERAL, .val = owned}, next);
                ns_ssa_inst store = NS_SSA_INST_INIT(NS_SSA_OP_ARRAY_STORE, next);
                store.a = array;
                store.b = value;
                store.target0 = index;
                store.c = stride;
                store.type = element;
                ns_ssa_emit_raw(b, store);
                next = b->ctx->nodes[next].next;
            }
        }
        return array;
    }
    case NS_AST_STR_FMT_EXPR: {
        ns_str fmt = n->str_fmt.fmt;
        i32 acc = -1;
        i32 expr = n->str_fmt.expr;
        i32 remaining = n->str_fmt.expr_count;
        i32 lit_start = 0;
        i32 j = 0;
        while (j <= fmt.len) {
            ns_bool hole = j < fmt.len && fmt.data[j] == '{' &&
                           (j == 0 || fmt.data[j - 1] != '\\');
            if (!hole && j < fmt.len) {
                j++;
                continue;
            }
            if (j > lit_start) {
                ns_str chunk = ns_str_range(ns_malloc((szt)(j - lit_start) + 1), j - lit_start);
                memcpy(chunk.data, fmt.data + lit_start, (szt)(j - lit_start));
                chunk.data[j - lit_start] = 0;
                ns_array_push(b->m->owned_strings, chunk);
                i32 lit = ns_ssa_emit_value(b, NS_SSA_OP_CONST, -1, -1, ns_type_str, chunk,
                                            (ns_token_t){.type = NS_TOKEN_STR_LITERAL, .val = chunk}, i);
                if (acc < 0) {
                    acc = lit;
                } else {
                    ns_ssa_inst a0 = NS_SSA_INST_INIT(NS_SSA_OP_ARG, i);
                    a0.a = acc;
                    ns_ssa_emit_raw(b, a0);
                    ns_ssa_inst a1 = NS_SSA_INST_INIT(NS_SSA_OP_ARG, i);
                    a1.a = lit;
                    ns_ssa_emit_raw(b, a1);
                    ns_str concat = b->wasm_target ? ns_str_cstr("strcat") : ns_str_cstr("ns_rt_strcat");
                    acc = ns_ssa_emit_value(b, NS_SSA_OP_CALL, -1, 2, ns_type_str,
                                            concat, (ns_token_t){0}, i);
                    if (b->wasm_target) {
                        b->fn->insts[ns_array_last(b->fn->blocks[b->block].insts)[0]].module = ns_str_cstr("wasm");
                        ns_ssa_record_wasm_import(b, concat, ns_type_str, ns_type_str, ns_type_str);
                    }
                }
            }
            if (j >= fmt.len) break;
            j++;
            while (j < fmt.len && fmt.data[j] != '}') j++;
            if (j < fmt.len) j++;
            lit_start = j;
            if (remaining <= 0) continue;
            if (expr == 0) continue;
            remaining--;
            i32 val = ns_ssa_lower_expr(b, expr);
            expr = b->ctx->nodes[expr].next;
            ns_type vt = ns_ssa_value_type(b, val);
            i32 piece = val;
            if (!ns_type_is(vt, NS_TYPE_STRING)) {
                ns_str callee = ns_ssa_to_str_symbol_name(b, vt);
                if (callee.len == 0) {
                    if (ns_type_is_fp4(vt)) {
                        val = b->wasm_target
                            ? ns_ssa_emit_value(b, NS_SSA_OP_CAST, val, -1, ns_type_f32, ns_str_null, (ns_token_t){0}, i)
                            : ns_ssa_emit_named_call(b, "ns_rt_fp4_decode", &val, 1, ns_type_f32, i);
                        vt = ns_type_f32;
                    }
                    const char *helper = ns_type_is_float(vt) ? (b->wasm_target ? "ftos" : "ns_rt_fmtf") :
                                         ns_type_is(vt, NS_TYPE_BOOL) ? (b->wasm_target ? "btos" : "ns_rt_btos") :
                                         ns_type_is(vt, NS_TYPE_STRUCT) ? NULL :
                                         ns_type_unsigned(vt) ? (b->wasm_target ? "utos" : "ns_rt_utos") :
                                         (b->wasm_target ? "itos" : "ns_rt_itos");
                    if (!helper) {
                        ns_str nils = ns_str_cstr("nil");
                        piece = ns_ssa_emit_value(b, NS_SSA_OP_CONST, -1, -1, ns_type_str, nils,
                                                  (ns_token_t){.type = NS_TOKEN_STR_LITERAL, .val = nils}, i);
                    } else {
                        ns_type helper_type = vt;
                        if (!b->wasm_target && ns_type_is(vt, NS_TYPE_F32)) {
                            // The helper reads an f64 bit pattern.
                            helper_type = ns_type_f64;
                            val = ns_ssa_emit_value(b, NS_SSA_OP_CAST, val, -1, helper_type,
                                                    ns_str_null, (ns_token_t){0}, i);
                        }
                        if (b->wasm_target) {
                            helper_type = ns_type_is_float(vt) ? ns_type_f64 :
                                          ns_type_is(vt, NS_TYPE_BOOL) ? ns_type_bool :
                                          ns_type_unsigned(vt) ? ns_type_u64 : ns_type_i64;
                            if (!ns_type_equals(helper_type, vt)) {
                                val = ns_ssa_emit_value(b, NS_SSA_OP_CAST, val, -1, helper_type,
                                                        ns_str_null, (ns_token_t){0}, i);
                            }
                        }
                        ns_ssa_inst a0 = NS_SSA_INST_INIT(NS_SSA_OP_ARG, i);
                        a0.a = val;
                        ns_ssa_emit_raw(b, a0);
                        piece = ns_ssa_emit_value(b, NS_SSA_OP_CALL, -1, 1, ns_type_str,
                                                  ns_str_cstr((i8 *)helper), (ns_token_t){0}, i);
                        if (b->wasm_target) {
                            b->fn->insts[ns_array_last(b->fn->blocks[b->block].insts)[0]].module = ns_str_cstr("wasm");
                            ns_ssa_record_wasm_import(b, ns_str_cstr((i8 *)helper), helper_type,
                                                      ns_type_void, ns_type_str);
                        }
                    }
                } else {
                    ns_ssa_inst a0 = NS_SSA_INST_INIT(NS_SSA_OP_ARG, i);
                    a0.a = val;
                    ns_ssa_emit_raw(b, a0);
                    piece = ns_ssa_emit_value(b, NS_SSA_OP_CALL, -1, 1, ns_type_str,
                                              callee, (ns_token_t){0}, i);
                }
            }
            if (acc < 0) {
                acc = piece;
            } else {
                ns_ssa_inst a0 = NS_SSA_INST_INIT(NS_SSA_OP_ARG, i);
                a0.a = acc;
                ns_ssa_emit_raw(b, a0);
                ns_ssa_inst a1 = NS_SSA_INST_INIT(NS_SSA_OP_ARG, i);
                a1.a = piece;
                ns_ssa_emit_raw(b, a1);
                ns_str concat = b->wasm_target ? ns_str_cstr("strcat") : ns_str_cstr("ns_rt_strcat");
                acc = ns_ssa_emit_value(b, NS_SSA_OP_CALL, -1, 2, ns_type_str,
                                        concat, (ns_token_t){0}, i);
                if (b->wasm_target) {
                    b->fn->insts[ns_array_last(b->fn->blocks[b->block].insts)[0]].module = ns_str_cstr("wasm");
                    ns_ssa_record_wasm_import(b, concat, ns_type_str, ns_type_str, ns_type_str);
                }
            }
        }
        if (acc < 0) {
            return ns_ssa_emit_value(b, NS_SSA_OP_CONST, -1, -1, ns_type_str, ns_str_cstr(""),
                                     (ns_token_t){0}, i);
        }
        return acc;
    }
    case NS_AST_BLOCK_EXPR: {
        i32 idx = n->block_expr.rt.index;
        if (idx < 0 || idx >= (i32)ns_array_length(b->vm->symbols)) {
            ns_ssa_inst trap = NS_SSA_INST_INIT(NS_SSA_OP_TRAP, i);
            ns_ssa_emit_raw(b, trap);
            return -1;
        }
        ns_symbol *sym = &b->vm->symbols[idx];
        ns_str code = ns_ssa_ensure_block_fn(b, idx);
        ns_type t = (sym->type == NS_SYMBOL_BLOCK) ? sym->bc.val.t : sym->fn.fn.t;
        ns_symbol *caps = sym->type == NS_SYMBOL_BLOCK ? sym : ns_null;
        return ns_ssa_emit_callable(b, code, caps, t, i);
    }
    default: {
        ns_ssa_inst trap = NS_SSA_INST_INIT(NS_SSA_OP_TRAP, i);
        ns_ssa_emit_raw(b, trap);
        return -1;
    }
    }
    ns_ssa_inst trap = NS_SSA_INST_INIT(NS_SSA_OP_TRAP, i);
    ns_ssa_emit_raw(b, trap);
    return -1;
}

// A phi records where each of its two inputs flows in from so a native backend
// can materialize it with copies on the incoming edges. The source blocks are
// stashed in the otherwise-unused target0/target1 fields (a phi is never a
// terminator): target0 is the predecessor for input a, target1 for input b.
static void ns_ssa_merge_env(ns_ssa_builder *b, ns_ssa_binding *base, ns_ssa_binding *then_env, ns_bool then_reach, ns_ssa_binding *else_env, ns_bool else_reach, i32 ast, i32 then_block, i32 else_block) {
    b->env = ns_ssa_env_clone(base);
    if (!then_reach && !else_reach) return;
    i32 base_len = (i32)ns_array_length(base);
    if (then_reach && !else_reach) {
        i32 lim = (i32)ns_array_length(then_env) < base_len ? (i32)ns_array_length(then_env) : base_len;
        for (i32 i = 0; i < lim; ++i) b->env[i].value = then_env[i].value;
        return;
    }
    if (!then_reach && else_reach) {
        i32 lim = (i32)ns_array_length(else_env) < base_len ? (i32)ns_array_length(else_env) : base_len;
        for (i32 i = 0; i < lim; ++i) b->env[i].value = else_env[i].value;
        return;
    }

    i32 then_len = (i32)ns_array_length(then_env);
    i32 else_len = (i32)ns_array_length(else_env);
    for (i32 i = 0; i < base_len; ++i) {
        ns_ssa_binding *binding = &b->env[i];
        i32 v_then = (i < then_len) ? then_env[i].value : binding->value;
        i32 v_else = (i < else_len) ? else_env[i].value : binding->value;
        if (v_then == v_else) {
            binding->value = v_then;
            continue;
        }

        i32 phi = ns_ssa_emit_value(b, NS_SSA_OP_PHI, v_then, -1, binding->type, binding->name, (ns_token_t){0}, ast);
        ns_ssa_inst *inst = &b->fn->insts[ns_array_last(b->fn->blocks[b->block].insts)[0]];
        ns_ssa_phi_set_incoming(inst, then_block, v_then);
        ns_ssa_phi_set_incoming(inst, else_block, v_else);
        binding->value = phi;
    }
}

static void ns_ssa_lower_if(ns_ssa_builder *b, i32 i) {
    ns_ast_t *n = &b->ctx->nodes[i];
    i32 cond = ns_ssa_lower_expr(b, n->if_stmt.condition);
    i32 entry_block = b->block;
    i32 then_block = ns_ssa_new_block(b, n->if_stmt.body);
    i32 else_block = n->if_stmt.else_body ? ns_ssa_new_block(b, n->if_stmt.else_body) : -1;
    i32 merge_block = ns_ssa_new_block(b, i);
    if (else_block < 0) else_block = merge_block;

    ns_ssa_binding *base = ns_ssa_env_clone(b->env);
    ns_ssa_emit_branch(b, cond, then_block, else_block, i);

    b->block = then_block;
    b->env = ns_ssa_env_clone(base);
    ns_ssa_lower_compound(b, n->if_stmt.body);
    ns_bool then_reach = !b->fn->blocks[b->block].terminated;
    // The block that actually reaches the merge may be a nested block created
    // while lowering the then/else body, not the region's first block.
    i32 then_exit = b->block;
    if (then_reach) ns_ssa_emit_jump(b, merge_block, i);
    ns_ssa_binding *then_env = ns_ssa_env_clone(b->env);

    ns_ssa_binding *else_env = NULL;
    ns_bool else_reach = true;
    // With no else body the false edge flows straight from the condition block.
    i32 else_exit = entry_block;
    if (n->if_stmt.else_body) {
        b->block = else_block;
        b->env = ns_ssa_env_clone(base);
        ns_ssa_lower_compound(b, n->if_stmt.else_body);
        else_reach = !b->fn->blocks[b->block].terminated;
        else_exit = b->block;
        if (else_reach) ns_ssa_emit_jump(b, merge_block, i);
        else_env = ns_ssa_env_clone(b->env);
    } else {
        else_env = ns_ssa_env_clone(base);
    }

    b->block = merge_block;
    b->fn->blocks[merge_block].terminated = false;
    ns_array_free(b->env);
    ns_ssa_merge_env(b, base, then_env, then_reach, else_env, else_reach, i, then_exit, else_exit);

    ns_array_free(base);
    ns_array_free(then_env);
    ns_array_free(else_env);
}

// Seed the loop header with a phi for every live binding: input a is the value
// coming from the preheader, input b the value produced on the back edge. Body
// code reads the phi values, so a variable reassigned in the loop is observed
// with its updated value on the next iteration instead of its pre-loop value.
static i32 *ns_ssa_loop_header_phis(ns_ssa_builder *b, i32 header, i32 preheader, i32 body_block, i32 ast) {
    (void)body_block;
    ns_ssa_binding *pre_env = ns_ssa_env_clone(b->env);
    i32 nbind = (i32)ns_array_length(b->env);
    i32 *phi_inst = ns_null;
    ns_array_set_length(phi_inst, nbind > 0 ? nbind : 0);
    for (i32 k = 0; k < nbind; ++k) {
        ns_ssa_binding *bd = &b->env[k];
        i32 phi = ns_ssa_emit_value(b, NS_SSA_OP_PHI, pre_env[k].value, -1, bd->type, bd->name, (ns_token_t){0}, ast);
        i32 idx = ns_array_last(b->fn->blocks[header].insts)[0];
        ns_ssa_phi_set_incoming(&b->fn->insts[idx], preheader, pre_env[k].value);
        phi_inst[k] = idx;
        bd->value = phi;
    }
    ns_array_free(pre_env);
    return phi_inst;
}

// After the body is lowered, wire each header phi's back-edge input (b) to the
// binding's current value and record the block the back edge leaves from.
static void ns_ssa_loop_close_phis(ns_ssa_builder *b, i32 *phi_inst, i32 body_exit) {
    i32 env_len = (i32)ns_array_length(b->env);
    for (i32 k = 0, l = (i32)ns_array_length(phi_inst); k < l; ++k) {
        ns_ssa_inst *phi = &b->fn->insts[phi_inst[k]];
        i32 value = (k < env_len) ? b->env[k].value : phi->dst;
        ns_ssa_phi_set_incoming(phi, body_exit, value);
    }
}

static void ns_ssa_lower_loop(ns_ssa_builder *b, i32 i) {
    ns_ast_t *n = &b->ctx->nodes[i];
    i32 preheader = b->block;
    i32 cond_block = ns_ssa_new_block(b, n->loop_stmt.condition);
    i32 body_block = ns_ssa_new_block(b, n->loop_stmt.body);
    i32 exit_block = ns_ssa_new_block(b, i);
    ns_bool do_first = n->loop_stmt.do_first;

    if (do_first) ns_ssa_emit_jump(b, body_block, i);
    else ns_ssa_emit_jump(b, cond_block, i);

    i32 phi_block = do_first ? body_block : cond_block;
    i32 back_hint = do_first ? cond_block : body_block;
    b->block = phi_block;
    b->fn->blocks[phi_block].terminated = false;
    i32 *phi_inst = ns_ssa_loop_header_phis(b, phi_block, preheader, back_hint, i);
    ns_ssa_binding *header_env = ns_ssa_env_clone(b->env);

    ns_ssa_loop_ctx loop = ns_ssa_loop_ctx_init(exit_block, cond_block);
    loop.phi_block = phi_block;
    ns_array_push(b->loops, loop);

    if (!do_first) {
        if (n->loop_stmt.condition > 0) {
            i32 cond = ns_ssa_lower_expr(b, n->loop_stmt.condition);
            ns_ssa_emit_branch(b, cond, body_block, exit_block, i);
        } else {
            ns_ssa_emit_jump(b, body_block, i);
        }
        b->block = body_block;
        b->fn->blocks[body_block].terminated = false;
        ns_array_free(b->env);
        b->env = ns_ssa_env_clone(header_env);
        ns_ssa_lower_compound(b, n->loop_stmt.body);
        if (!b->fn->blocks[b->block].terminated) {
            ns_ssa_loop_close_phis(b, phi_inst, b->block);
            ns_ssa_emit_jump(b, cond_block, i);
        }
        (void)ns_array_pop(b->loops);
        ns_array_free(phi_inst);
        b->block = exit_block;
        b->fn->blocks[b->block].terminated = false;
        ns_array_free(b->env);
        b->env = header_env;
        return;
    }

    ns_ssa_lower_compound(b, n->loop_stmt.body);
    ns_ssa_binding *body_env = ns_ssa_env_clone(b->env);
    if (!b->fn->blocks[b->block].terminated) ns_ssa_emit_jump(b, cond_block, i);

    b->block = cond_block;
    b->fn->blocks[cond_block].terminated = false;
    ns_array_free(b->env);
    b->env = ns_ssa_env_clone(body_env);
    if (n->loop_stmt.condition > 0) {
        i32 cond = ns_ssa_lower_expr(b, n->loop_stmt.condition);
        ns_ssa_emit_branch(b, cond, body_block, exit_block, i);
    } else {
        ns_ssa_emit_jump(b, body_block, i);
    }
    ns_array_free(b->env);
    b->env = body_env;
    ns_ssa_loop_close_phis(b, phi_inst, cond_block);

    (void)ns_array_pop(b->loops);
    ns_array_free(phi_inst);
    ns_array_free(header_env);
    b->block = exit_block;
    b->fn->blocks[b->block].terminated = false;
}

static void ns_ssa_foreach_step(ns_ssa_builder *b, ns_ssa_loop_ctx *loop, i32 ast) {
    if (loop->for_iter.len == 0) return;
    i32 slot = loop->for_iter_slot;
    i32 env_len = (i32)ns_array_length(b->env);
    i32 iter = (slot >= 0 && slot < env_len)
        ? b->env[slot].value
        : ns_ssa_env_get_value(b->env, loop->for_iter, -1);
    if (iter < 0) return;
    i32 next = ns_ssa_emit_add_i32(b, iter, 1, loop->for_iter, ast);
    if (slot >= 0 && slot < env_len) {
        b->env[slot].value = next;
        b->env[slot].type = ns_type_i32;
    } else {
        ns_ssa_env_bind(b, loop->for_iter, next, ns_type_i32);
    }
}

static void ns_ssa_lower_foreach(ns_ssa_builder *b, i32 i) {
    ns_ast_t *n = &b->ctx->nodes[i];
    ns_ast_t *g = &b->ctx->nodes[n->for_stmt.generator];
    i32 subject = ns_ssa_lower_expr(b, g->gen_expr.from);
    ns_type subject_type = ns_ssa_value_type(b, subject);
    ns_ast_t *from_n = ns_ssa_unwrap_expr(b, g->gen_expr.from);
    if (from_n && from_n->type == NS_AST_PRIMARY_EXPR &&
        from_n->primary_expr.token.type == NS_TOKEN_IDENTIFIER) {
        i32 cur = ns_ssa_env_get_value(b->env, from_n->primary_expr.token.val, subject);
        if (cur >= 0) subject = cur;
    }

    ns_bool is_array = ns_type_is_array(subject_type);
    ns_bool is_string = !is_array && ns_type_is(subject_type, NS_TYPE_STRING);
    ns_bool is_map = !is_array && (ns_type_is(subject_type, NS_TYPE_DICT) || ns_type_is(subject_type, NS_TYPE_SET));
    ns_bool is_struct = !is_array && ns_type_is(subject_type, NS_TYPE_STRUCT);

    i32 outer_len = (i32)ns_array_length(b->env);
    i32 idx_slot = -1;
    ns_str idx_name = ns_str_null;
    if (is_array || is_string || is_map) {
        idx_name = ns_ssa_fresh_name(b, "$fi");
        i32 zero = ns_ssa_emit_i32_const(b, 0, i);
        idx_slot = (i32)ns_array_length(b->env);
        ns_ssa_env_push(b, idx_name, zero, ns_type_i32);
    }

    i32 preheader = b->block;
    i32 cond_block = ns_ssa_new_block(b, g->gen_expr.from);
    i32 body_block = ns_ssa_new_block(b, n->for_stmt.body);
    i32 probe_block = is_map ? ns_ssa_new_block(b, i) : -1;
    i32 dead_block = is_map ? ns_ssa_new_block(b, i) : -1;
    i32 exit_block = ns_ssa_new_block(b, i);
    ns_ssa_emit_jump(b, cond_block, i);

    b->block = cond_block;
    b->fn->blocks[cond_block].terminated = false;
    i32 *phi_inst = ns_ssa_loop_header_phis(b, cond_block, preheader, body_block, i);
    ns_ssa_binding *header_env = ns_ssa_env_clone(b->env);
    if (from_n && from_n->type == NS_AST_PRIMARY_EXPR &&
        from_n->primary_expr.token.type == NS_TOKEN_IDENTIFIER) {
        i32 cur = ns_ssa_env_get_value(b->env, from_n->primary_expr.token.val, subject);
        if (cur >= 0) subject = cur;
    }

    ns_ssa_loop_ctx loop = ns_ssa_loop_ctx_init(exit_block, cond_block);
    loop.for_iter = idx_name;
    loop.for_iter_slot = idx_slot;
    loop.foreach_subject = subject;
    loop.foreach_elem = g->gen_expr.name.val;

    if (is_struct) {
        ns_symbol *st = &b->vm->symbols[ns_type_index(subject_type)];
        i32 field = g->gen_expr.rt.value_field;
        if (field < 0) field = ns_struct_field_index(st, ns_str_cstr("value"));
        ns_str next_name = ns_str_cstr("next");
        ns_symbol *next_fn = ns_vm_find_fn_overload(b->vm, next_name, 1, subject_type, true);
        if (next_fn && next_fn->type == NS_SYMBOL_FN) next_name = next_fn->name;
        i32 args[1] = {subject};
        i32 ok = ns_ssa_emit_named_call(b, ns_ssa_cstr(b, next_name), args, 1, ns_type_bool, i);
        ns_ssa_emit_branch(b, ok, body_block, exit_block, i);
        if (field >= 0) loop.foreach_field_off = ns_ssa_wasm32_field_offset(b, st, field);
    } else if (is_map) {
        i32 idx = ns_ssa_env_get_value(b->env, idx_name, -1);
        i32 cap = ns_ssa_emit_value(b, NS_SSA_OP_LOAD, subject, 8, ns_type_i32,
                                    ns_str_null, (ns_token_t){0}, i);
        i32 cond = ns_ssa_emit_lt(b, idx, cap, i);
        ns_ssa_emit_branch(b, cond, probe_block, exit_block, i);
        b->block = probe_block;
        b->fn->blocks[probe_block].terminated = false;
        i32 live_args[2] = {subject, idx};
        i32 live = ns_ssa_emit_named_call(b, "ns_rt_map_slot_live", live_args, 2, ns_type_bool, i);
        ns_ssa_emit_branch(b, live, body_block, dead_block, i);
        b->block = dead_block;
        b->fn->blocks[dead_block].terminated = false;
        ns_array_free(b->env);
        b->env = ns_ssa_env_clone(header_env);
        ns_ssa_foreach_step(b, &loop, i);
        ns_ssa_loop_close_phis(b, phi_inst, b->block);
        ns_ssa_emit_jump(b, cond_block, i);
    } else {
        i32 idx = ns_ssa_env_get_value(b->env, idx_name, -1);
        i32 len = ns_ssa_emit_value(b, NS_SSA_OP_LOAD, subject, 4, ns_type_i32,
                                    ns_str_null, (ns_token_t){0}, i);
        i32 cond = ns_ssa_emit_lt(b, idx, len, i);
        ns_ssa_emit_branch(b, cond, body_block, exit_block, i);
        if (is_array) {
            ns_type elem = subject_type;
            elem.array = false;
            loop.foreach_stride = ns_ssa_wasm32_size(b, elem);
        }
    }

    ns_array_push(b->loops, loop);

    b->block = body_block;
    ns_array_free(b->env);
    b->env = ns_ssa_env_clone(header_env);
    if (from_n && from_n->type == NS_AST_PRIMARY_EXPR &&
        from_n->primary_expr.token.type == NS_TOKEN_IDENTIFIER) {
        i32 cur = ns_ssa_env_get_value(b->env, from_n->primary_expr.token.val, subject);
        if (cur >= 0) subject = cur;
    }

    ns_type elem_t = ns_type_unknown;
    i32 elem = -1;
    if (is_struct) {
        ns_symbol *st = &b->vm->symbols[ns_type_index(subject_type)];
        i32 field = g->gen_expr.rt.value_field;
        if (field < 0) field = ns_struct_field_index(st, ns_str_cstr("value"));
        if (field >= 0) {
            elem_t = st->st.fields[field].t;
            elem = ns_ssa_emit_value(b, NS_SSA_OP_LOAD, subject,
                                     ns_ssa_wasm32_field_offset(b, st, field),
                                     elem_t, g->gen_expr.name.val, g->gen_expr.name, i);
            b->fn->insts[ns_array_last(b->fn->blocks[b->block].insts)[0]].target0 =
                ns_ssa_struct_field_size(b, st, field);
        }
    } else if (is_map) {
        i32 tidx = ns_type_index(subject_type);
        if (tidx >= 0 && tidx < (i32)ns_array_length(b->vm->symbols)) {
            elem_t = b->vm->symbols[tidx].ct.key;
        }
        i32 idx = ns_ssa_env_get_value(b->env, idx_name, -1);
        i32 key_args[2] = {subject, idx};
        elem = ns_ssa_emit_named_call(b, "ns_rt_map_slot_key", key_args, 2, elem_t, i);
    } else if (is_string) {
        elem_t = ns_type_i32;
        i32 idx = ns_ssa_env_get_value(b->env, idx_name, -1);
        elem = ns_ssa_emit_index(b, subject, idx, 1, elem_t, i);
    } else {
        elem_t = subject_type;
        elem_t.array = false;
        i32 stride = ns_ssa_wasm32_size(b, elem_t);
        i32 idx = ns_ssa_env_get_value(b->env, idx_name, -1);
        elem = ns_ssa_emit_index(b, subject, idx, stride, elem_t, i);
    }
    if (elem >= 0) ns_ssa_env_push(b, g->gen_expr.name.val, elem, elem_t);

    ns_ssa_lower_compound(b, n->for_stmt.body);
    if (!b->fn->blocks[b->block].terminated) {
        ns_ssa_foreach_writeback(b, ns_array_last(b->loops), i);
        ns_ssa_foreach_step(b, ns_array_last(b->loops), i);
        ns_ssa_loop_close_phis(b, phi_inst, b->block);
        ns_ssa_emit_jump(b, cond_block, i);
    }

    (void)ns_array_pop(b->loops);
    ns_array_free(phi_inst);
    b->block = exit_block;
    b->fn->blocks[b->block].terminated = false;
    ns_array_free(b->env);
    if ((i32)ns_array_length(header_env) > outer_len) ns_array_set_length(header_env, outer_len);
    b->env = header_env;
}

static void ns_ssa_lower_for(ns_ssa_builder *b, i32 i) {
    ns_ast_t *n = &b->ctx->nodes[i];
    ns_ast_t *g = &b->ctx->nodes[n->for_stmt.generator];
    if (!g->gen_expr.range) {
        ns_ssa_lower_foreach(b, i);
        return;
    }

    i32 outer_len = (i32)ns_array_length(b->env);
    i32 from = ns_ssa_lower_expr(b, g->gen_expr.from);
    ns_ssa_env_push(b, g->gen_expr.name.val, from, ns_type_i32);
    i32 preheader = b->block;

    i32 cond_block = ns_ssa_new_block(b, g->gen_expr.to);
    i32 body_block = ns_ssa_new_block(b, n->for_stmt.body);
    i32 exit_block = ns_ssa_new_block(b, i);
    ns_ssa_emit_jump(b, cond_block, i);

    b->block = cond_block;
    b->fn->blocks[cond_block].terminated = false;
    i32 *phi_inst = ns_ssa_loop_header_phis(b, cond_block, preheader, body_block, i);
    ns_ssa_binding *header_env = ns_ssa_env_clone(b->env);

    i32 iter = b->env[outer_len].value;
    i32 to = ns_ssa_lower_expr(b, g->gen_expr.to);
    i32 cond = ns_ssa_emit_value(b, NS_SSA_OP_LT, iter, -1, ns_type_bool, ns_str_null, (ns_token_t){0}, i);
    ns_ssa_inst *cond_inst = &b->fn->insts[ns_array_last(b->fn->blocks[b->block].insts)[0]];
    cond_inst->b = to;
    ns_ssa_emit_branch(b, cond, body_block, exit_block, i);

    ns_ssa_loop_ctx loop = ns_ssa_loop_ctx_init(exit_block, cond_block);
    loop.for_iter = g->gen_expr.name.val;
    loop.for_iter_slot = outer_len;
    ns_array_push(b->loops, loop);

    b->block = body_block;
    ns_array_free(b->env);
    b->env = ns_ssa_env_clone(header_env);
    ns_ssa_lower_compound(b, n->for_stmt.body);
    if (!b->fn->blocks[b->block].terminated) {
        // The increment is the tail of the back edge: iter = iter + 1.
        iter = b->env[outer_len].value;
        i32 one = ns_ssa_emit_value(b, NS_SSA_OP_CONST, -1, -1, ns_type_i32, ns_str_cstr("1"), (ns_token_t){0}, i);
        i32 next = ns_ssa_emit_value(b, NS_SSA_OP_ADD, iter, -1, ns_type_i32, g->gen_expr.name.val, (ns_token_t){0}, i);
        ns_ssa_inst *next_inst = &b->fn->insts[ns_array_last(b->fn->blocks[b->block].insts)[0]];
        next_inst->b = one;
        b->env[outer_len].value = next;
        b->env[outer_len].type = ns_type_i32;
        ns_ssa_loop_close_phis(b, phi_inst, b->block);
        ns_ssa_emit_jump(b, cond_block, i);
    }

    (void)ns_array_pop(b->loops);
    ns_array_free(phi_inst);
    b->block = exit_block;
    b->fn->blocks[b->block].terminated = false;
    ns_array_free(b->env);
    if ((i32)ns_array_length(header_env) > outer_len) ns_array_set_length(header_env, outer_len);
    b->env = header_env;
}

// Reuse the interpreter's constant evaluator with the literal bindings
// visible at this statement. The semantic pass has already checked purity.
static ns_value ns_ssa_fold_local_lit(ns_ssa_builder *b, i32 ast) {
    ns_vm *vm = b->vm;
    ns_call call = {.scope_top = ns_array_length(vm->scope_stack)};
    ns_scope_enter(vm);
    ns_array_push(vm->call_stack, call);
    for (i32 j = 0, n = (i32)ns_array_length(b->env); j < n; ++j) {
        ns_ssa_binding *binding = &b->env[j];
        if (ns_type_is_unknown(binding->literal.t)) continue;
        ns_symbol symbol = {.type = NS_SYMBOL_VALUE, .name = binding->name,
                            .val = binding->literal, .parsed = true, .is_lit = true};
        ns_array_push(vm->symbol_stack, symbol);
    }
    ns_return_value result = ns_eval_local_var_def(vm, b->ctx, ast);
    (void)ns_array_pop(vm->call_stack);
    ns_scope_exit(vm);
    if (ns_return_is_error(result)) {
        b->fold_error = ns_return_change_type(str, result);
        return (ns_value){0};
    }
    return result.r;
}

static void ns_ssa_lower_stmt(ns_ssa_builder *b, i32 i) {
    if (i <= 0) return;
    ns_ast_t *n = &b->ctx->nodes[i];
    switch (n->type) {
    case NS_AST_VAR_DEF: {
        if (n->var_def.is_lit) {
            ns_value literal = ns_ssa_fold_local_lit(b, i);
            if (ns_return_is_error(b->fold_error)) break;
            ns_token_t token = {0};
            ns_type type;
            if (ns_ssa_const_from_value(b, literal, &token, &type)) {
                i32 value = ns_ssa_emit_value(b, NS_SSA_OP_CONST, -1, -1, type, token.val, token, i);
                ns_ssa_env_push(b, n->var_def.name.val, value, type);
                ns_array_last(b->env)->literal = literal;
                break;
            }
        }
        i32 value = -1;
        if (n->var_def.expr > 0) {
            value = ns_ssa_lower_expr(b, n->var_def.expr);
            value = ns_ssa_clone_struct(b, value, n->var_def.expr);
        } else {
            ns_type undef_t = !ns_type_is_unknown(n->var_def.rt) ? n->var_def.rt : ns_type_unknown;
            value = ns_ssa_emit_value(b, NS_SSA_OP_UNDEF, -1, -1, undef_t, n->var_def.name.val, n->var_def.name, i);
        }
        i32 global = ns_ssa_global_index(b, n->var_def.name.val);
        if (global >= 0 && ns_str_equals(b->fn->name, ns_str_cstr("__module_init"))) {
            ns_ssa_type_literal(b, value, b->m->globals[global].type);
        }
        ns_type value_type = ns_ssa_value_type(b, value);
        ns_type dest_t = n->var_def.rt;
        if (ns_type_is(dest_t, NS_TYPE_UNION)) {
            value = ns_ssa_union_wrap(b, value, dest_t, i);
            value_type = dest_t;
        } else {
            ns_bool module_level = global >= 0 && ns_str_equals(b->fn->name, ns_str_cstr("__module_init"));
            ns_type want = module_level ? b->m->globals[global].type : dest_t;
            value = ns_ssa_coerce_number(b, value, ns_type_set_ref(want, false), i);
            value_type = ns_ssa_value_type(b, value);
        }
        if (ns_str_equals(b->fn->name, ns_str_cstr("__module_init")) && global >= 0) {
            if (ns_ssa_needs_box(b, n->var_def.name.val) && !ns_type_is_ref(value_type)) {
                value = ns_ssa_make_ref(b, value, value_type, i);
                value_type = ns_type_set_ref(value_type, true);
                b->m->globals[global].type = value_type;
            }
            ns_ssa_inst store = NS_SSA_INST_INIT(NS_SSA_OP_GLOBAL_SET, i);
            store.a = value;
            store.c = global;
            store.type = b->m->globals[global].type;
            store.name = n->var_def.name.val;
            ns_ssa_emit_raw(b, store);
        } else {
            ns_ssa_maybe_box_name(b, n->var_def.name.val, value, value_type, i);
        }
    } break;
    case NS_AST_ASSERT_STMT: {
        i32 cond = ns_ssa_lower_expr(b, n->assert_stmt.expr);
        ns_ssa_inst inst = NS_SSA_INST_INIT(NS_SSA_OP_ASSERT, i);
        inst.a = cond;
        ns_ssa_emit_raw(b, inst);
    } break;
    case NS_AST_JUMP_STMT: {
        switch (n->jump_stmt.label.type) {
        case NS_TOKEN_RETURN: {
            i32 ret = n->jump_stmt.expr > 0 ? ns_ssa_lower_expr(b, n->jump_stmt.expr) : -1;
            ret = ns_ssa_clone_struct(b, ret, n->jump_stmt.expr);
            ns_type ret_type = ns_ssa_value_type(b, ret);
            if (ret >= 0 && !ns_type_is_ref(b->fn->ret) &&
                !ns_type_is(b->fn->ret, NS_TYPE_ENUM) &&
                ns_type_is_number(ns_enum_underlying_type(b->vm, b->fn->ret)) &&
                ns_type_is_number(ns_enum_underlying_type(b->vm, ret_type)) &&
                !ns_type_equals(b->fn->ret, ret_type)) {
                ret = ns_ssa_emit_value(b, NS_SSA_OP_CAST, ret, -1, b->fn->ret,
                                        ns_str_null, (ns_token_t){0}, i);
            }
            if (ret >= 0 && ns_type_is(b->fn->ret, NS_TYPE_UNION)) {
                ret = ns_ssa_union_wrap(b, ret, b->fn->ret, i);
            }
            ns_ssa_emit_ret(b, ret, i);
        } break;
        case NS_TOKEN_BREAK: {
            if (ns_array_length(b->loops) > 0) {
                ns_ssa_loop_ctx *loop = ns_array_last(b->loops);
                ns_ssa_foreach_writeback(b, loop, i);
                ns_ssa_loop_flush_phis(b, loop->phi_block);
                ns_ssa_emit_jump(b, loop->break_block, i);
            } else {
                ns_ssa_inst trap = NS_SSA_INST_INIT(NS_SSA_OP_TRAP, i);
                ns_ssa_emit_raw(b, trap);
            }
        } break;
        case NS_TOKEN_CONTINUE: {
            if (ns_array_length(b->loops) > 0) {
                ns_ssa_loop_ctx *loop = ns_array_last(b->loops);
                ns_ssa_foreach_writeback(b, loop, i);
                ns_ssa_foreach_step(b, loop, i);
                ns_ssa_block *hb = &b->fn->blocks[loop->continue_block];
                i32 env_len = (i32)ns_array_length(b->env);
                for (i32 hi = 0, hl = (i32)ns_array_length(hb->insts); hi < hl; ++hi) {
                    ns_ssa_inst *phi = &b->fn->insts[hb->insts[hi]];
                    if (phi->op != NS_SSA_OP_PHI) break;
                    i32 src = (hi < env_len) ? b->env[hi].value : -1;
                    if (src >= 0) ns_ssa_phi_set_incoming(phi, b->block, src);
                }
                ns_ssa_emit_jump(b, loop->continue_block, i);
            } else {
                ns_ssa_inst trap = NS_SSA_INST_INIT(NS_SSA_OP_TRAP, i);
                ns_ssa_emit_raw(b, trap);
            }
        } break;
        default: {
            ns_ssa_inst trap = NS_SSA_INST_INIT(NS_SSA_OP_TRAP, i);
            ns_ssa_emit_raw(b, trap);
        } break;
        }
    } break;
    case NS_AST_USE_STMT:
    case NS_AST_MODULE_STMT:
    case NS_AST_TYPE_DEF:
    case NS_AST_STRUCT_DEF:
    case NS_AST_ENUM_DEF:
    case NS_AST_FN_DEF:
    case NS_AST_OP_FN_DEF:
        break;
    case NS_AST_IF_STMT:
        ns_ssa_lower_if(b, i);
        break;
    case NS_AST_FOR_STMT:
        ns_ssa_lower_for(b, i);
        break;
    case NS_AST_LOOP_STMT:
        ns_ssa_lower_loop(b, i);
        break;
    case NS_AST_COMPOUND_STMT:
        ns_ssa_lower_compound(b, i);
        break;
    default:
        ns_ssa_lower_expr(b, i);
        break;
    }
}

static void ns_ssa_lower_compound(ns_ssa_builder *b, i32 i) {
    if (i <= 0) return;
    i32 saved_len = (i32)ns_array_length(b->env);
    ns_ast_t *n = &b->ctx->nodes[i];
    if (n->type != NS_AST_COMPOUND_STMT) {
        ns_ssa_lower_stmt(b, i);
        if ((i32)ns_array_length(b->env) > saved_len) ns_array_set_length(b->env, saved_len);
        return;
    }

    i32 stmt = n->next;
    for (i32 c = 0; c < n->compound_stmt.count && stmt > 0; ++c) {
        if (b->fn->blocks[b->block].terminated) break;
        ns_ssa_lower_stmt(b, stmt);
        stmt = b->ctx->nodes[stmt].next;
    }
    if ((i32)ns_array_length(b->env) > saved_len) ns_array_set_length(b->env, saved_len);
}

static ns_str ns_ssa_ensure_block_fn(ns_ssa_builder *b, i32 symbol_index) {
    ns_str name = ns_ssa_owned_fmt(b, "$b%d", symbol_index);
    if (ns_ssa_fn_exists(b, name)) return name;
    ns_symbol *sym = &b->vm->symbols[symbol_index];
#ifdef NS_INCREMENTAL_DARWIN
    if (b->track_body) ns_array_push(b->body_blocks, symbol_index);
#endif
    ns_fn_symbol *fn = ns_symbol_get_fn(sym);
    if (!fn) return name;
    ns_str profile_lib = ns_str_cstr("compiler.ssa.fn");
    f64 profile_start = ns_ssa_profile_begin(name, profile_lib);

    i32 saved_fn = (i32)(b->fn ? (b->fn - b->m->fns) : -1);
    i32 saved_block = b->block;
    i32 saved_next = b->next_value;
    ns_ssa_binding *saved_env = b->env;
    ns_ssa_loop_ctx *saved_loops = b->loops;
    i32 saved_cap_env = b->capture_env;
    ns_ssa_capture *saved_caps = b->captures;

    ns_ssa_fn sfn = {0};
    sfn.name = name;
    sfn.ast = fn->body;
    sfn.entry = 0;
    sfn.ret = ns_enum_underlying_type(b->vm, fn->ret);
    if (ns_type_is(sfn.ret, NS_TYPE_INFER) || ns_type_is(sfn.ret, NS_TYPE_UNKNOWN)) sfn.ret = ns_type_void;
    ns_array_push(b->m->fns, sfn);
    b->fn = &b->m->fns[ns_array_length(b->m->fns) - 1];
    b->block = ns_ssa_new_block(b, fn->body);
    b->next_value = 0;
    b->env = NULL;
    b->loops = NULL;
    b->captures = NULL;
    b->capture_env = -1;

    ns_str env_name = ns_str_cstr("$env");
    ns_array_push(b->fn->params, ns_type_i64);
    i32 env = ns_ssa_emit_value(b, NS_SSA_OP_PARAM, -1, 0, ns_type_i64, env_name, (ns_token_t){0}, fn->body);
    ns_ssa_env_bind(b, env_name, env, ns_type_i64);
    b->capture_env = env;

    i32 nargs = (i32)ns_array_length(fn->args);
    for (i32 ai = 0; ai < nargs; ++ai) {
        ns_type at = ns_enum_underlying_type(b->vm, fn->args[ai].val.t);
        ns_array_push(b->fn->params, at);
        i32 v = ns_ssa_emit_value(b, NS_SSA_OP_PARAM, -1, ai + 1, at, fn->args[ai].name,
                                  (ns_token_t){0}, fn->body);
        ns_ssa_env_bind(b, fn->args[ai].name, v, at);
    }

    if (sym->type == NS_SYMBOL_BLOCK) {
        for (i32 fi = 0, fl = (i32)ns_array_length(sym->bc.st.fields); fi < fl; ++fi) {
            ns_struct_field *f = &sym->bc.st.fields[fi];
            i32 off = ns_ssa_block_field_off(b, sym, fi);
            ns_type cap_t = f->t;
            if (ns_ssa_name_listed(b->local_ref_names, f->name)) cap_t = ns_type_set_ref(f->t, true);
            i32 v = ns_ssa_emit_value(b, NS_SSA_OP_LOAD, env, off, cap_t, f->name,
                                      (ns_token_t){0}, fn->body);
            b->fn->insts[ns_array_last(b->fn->blocks[b->block].insts)[0]].target0 =
                ns_ssa_wasm32_size(b, cap_t);
            ns_ssa_env_bind(b, f->name, v, cap_t);
            i32 outer = ns_ssa_env_find(saved_env, f->name);
            i32 inner = ns_ssa_env_find(b->env, f->name);
            if (outer >= 0) b->env[inner].literal = saved_env[outer].literal;
            ns_ssa_capture cap = {.name = f->name, .offset = off, .type = cap_t, .loaded = v};
            ns_array_push(b->captures, cap);
        }
    }

    ns_ssa_lower_compound(b, fn->body);
    if (!b->fn->blocks[b->block].terminated) ns_ssa_emit_ret(b, -1, fn->body);

    ns_array_free(b->env);
    ns_array_free(b->loops);
    ns_array_free(b->captures);

    b->env = saved_env;
    b->loops = saved_loops;
    b->captures = saved_caps;
    b->capture_env = saved_cap_env;
    b->next_value = saved_next;
    b->block = saved_block;
    b->fn = saved_fn >= 0 ? &b->m->fns[saved_fn] : ns_null;
    ns_ssa_profile_end(name, profile_lib, profile_start);
    return name;
}

static i32 ns_ssa_named_fn_value(ns_ssa_builder *b, ns_symbol *sym, i32 ast) {
#ifdef NS_INCREMENTAL_DARWIN
    b->fresh_body = true;
#endif
    ns_str wrap = ns_ssa_owned_prefix(b, "$v", sym->name);
    if (!ns_ssa_fn_exists(b, wrap)) {
        i32 saved_fn = (i32)(b->fn ? (b->fn - b->m->fns) : -1);
        i32 saved_block = b->block;
        i32 saved_next = b->next_value;
        ns_ssa_binding *saved_env = b->env;
        ns_ssa_loop_ctx *saved_loops = b->loops;
        i32 saved_cap_env = b->capture_env;
        ns_ssa_capture *saved_caps = b->captures;

        ns_ssa_fn sfn = {0};
        sfn.name = wrap;
        sfn.ast = ast;
        sfn.ret = ns_enum_underlying_type(b->vm, sym->fn.ret);
        if (ns_type_is(sfn.ret, NS_TYPE_INFER) || ns_type_is(sfn.ret, NS_TYPE_UNKNOWN)) sfn.ret = ns_type_void;
        ns_array_push(b->m->fns, sfn);
        b->fn = &b->m->fns[ns_array_length(b->m->fns) - 1];
        b->block = ns_ssa_new_block(b, ast);
        b->next_value = 0;
        b->env = NULL;
        b->loops = NULL;
        b->captures = NULL;
        b->capture_env = -1;

        ns_array_push(b->fn->params, ns_type_i64);
        (void)ns_ssa_emit_value(b, NS_SSA_OP_PARAM, -1, 0, ns_type_i64, ns_str_cstr("$env"),
                                (ns_token_t){0}, ast);
        i32 nargs = (i32)ns_array_length(sym->fn.args);
        i32 *avals = ns_null;
        for (i32 ai = 0; ai < nargs; ++ai) {
            ns_type at = ns_enum_underlying_type(b->vm, sym->fn.args[ai].val.t);
            ns_array_push(b->fn->params, at);
            i32 v = ns_ssa_emit_value(b, NS_SSA_OP_PARAM, -1, ai + 1, at, sym->fn.args[ai].name,
                                      (ns_token_t){0}, ast);
            ns_array_push(avals, v);
        }
        for (i32 ai = 0; ai < nargs; ++ai) {
            ns_ssa_inst arg = NS_SSA_INST_INIT(NS_SSA_OP_ARG, ast);
            arg.a = avals[ai];
            ns_ssa_emit_raw(b, arg);
        }
        i32 ret = ns_ssa_emit_value(b, NS_SSA_OP_CALL, -1, nargs, sfn.ret, sym->name,
                                    (ns_token_t){0}, ast);
        if (sym->fn.fn.t.ref) {
            b->fn->insts[ns_array_last(b->fn->blocks[b->block].insts)[0]].module = sym->lib;
        }
        ns_ssa_emit_ret(b, ret, ast);
        ns_array_free(avals);
        ns_array_free(b->env);
        ns_array_free(b->loops);

        b->env = saved_env;
        b->loops = saved_loops;
        b->captures = saved_caps;
        b->capture_env = saved_cap_env;
        b->next_value = saved_next;
        b->block = saved_block;
        b->fn = saved_fn >= 0 ? &b->m->fns[saved_fn] : ns_null;
    }
    return ns_ssa_emit_callable(b, wrap, ns_null, ns_type_set_ref(sym->fn.fn.t, false), ast);
}

// Look up whether `fn_name` is listed in `NS_NCPU_SKIP` (produced by `nsc`):
//   bit 1 ('S'): GPU-compiled function whose body lowering & scope pass host ns_ssa skips
//   bit 2 ('R'): imported SDK function transitively reached by GPU-compiled functions
static u8 ns_ssa_ncpu_skip_lookup(ns_str fn_name) {
    const char *skip_path = getenv("NS_NCPU_SKIP");
    if (!skip_path || !skip_path[0] || fn_name.len <= 0) return 0;

    typedef struct {
        u32 off;
        u32 len;
        u32 hash;
        u8 flags;
    } ns_ncpu_skip_slot;

    static char *loaded_path = ns_null;
    static char *loaded_text = ns_null;
    static ns_ncpu_skip_slot *htab = ns_null;
    static u32 hmask = 0;

    if (!loaded_path || strcmp(loaded_path, skip_path) != 0) {
        if (loaded_path) { free(loaded_path); loaded_path = ns_null; }
        if (loaded_text) { free(loaded_text); loaded_text = ns_null; }
        if (htab) { free(htab); htab = ns_null; }
        hmask = 0;

        szt plen = strlen(skip_path);
        loaded_path = (char *)malloc(plen + 1);
        if (!loaded_path) return 0;
        memcpy(loaded_path, skip_path, plen + 1);

        FILE *fp = fopen(skip_path, "rb");
        if (!fp) return 0;
        if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return 0; }
        long fsz = ftell(fp);
        if (fsz <= 0 || fsz > 16 * 1024 * 1024 || fseek(fp, 0, SEEK_SET) != 0) {
            fclose(fp);
            return 0;
        }
        loaded_text = (char *)malloc((szt)fsz + 1);
        if (!loaded_text) { fclose(fp); return 0; }
        if (fread(loaded_text, 1, (szt)fsz, fp) != (szt)fsz) {
            fclose(fp);
            free(loaded_text);
            loaded_text = ns_null;
            return 0;
        }
        fclose(fp);
        loaded_text[fsz] = '\0';

        u32 lines = 1;
        for (long k = 0; k < fsz; ++k) {
            if (loaded_text[k] == '\n') lines++;
        }
        u32 cap = 64;
        while (cap < lines * 4) cap <<= 1;
        htab = (ns_ncpu_skip_slot *)calloc(cap, sizeof(ns_ncpu_skip_slot));
        if (!htab) return 0;
        hmask = cap - 1;

        long p = 0;
        while (p < fsz) {
            long le = p;
            while (le < fsz && loaded_text[le] != '\n' && loaded_text[le] != '\r') le++;
            if (le - p >= 3 && (loaded_text[p] == 'S' || loaded_text[p] == 'R') && loaded_text[p + 1] == ' ') {
                u8 bit = loaded_text[p] == 'S' ? 1 : 2;
                u32 noff = (u32)(p + 2);
                u32 nlen = (u32)(le - (p + 2));
                u32 h = 2166136261u;
                for (u32 k = 0; k < nlen; ++k) {
                    h = (h ^ (u8)loaded_text[noff + k]) * 16777619u;
                }
                if (h == 0) h = 1;
                u32 slot = h & hmask;
                for (u32 st = 0; st <= hmask; ++st) {
                    if (htab[slot].flags == 0) {
                        htab[slot].off = noff;
                        htab[slot].len = nlen;
                        htab[slot].hash = h;
                        htab[slot].flags = bit;
                        break;
                    }
                    if (htab[slot].hash == h && htab[slot].len == nlen &&
                        memcmp(loaded_text + htab[slot].off, loaded_text + noff, nlen) == 0) {
                        htab[slot].flags |= bit;
                        break;
                    }
                    slot = (slot + 1) & hmask;
                }
            }
            p = le + 1;
            while (p < fsz && (loaded_text[p] == '\n' || loaded_text[p] == '\r')) p++;
        }
    }

    if (!htab || !loaded_text) return 0;
    u32 h = 2166136261u;
    for (i32 k = 0; k < fn_name.len; ++k) {
        h = (h ^ (u8)fn_name.data[k]) * 16777619u;
    }
    if (h == 0) h = 1;
    u32 slot = h & hmask;
    for (u32 st = 0; st <= hmask; ++st) {
        if (htab[slot].flags == 0) return 0;
        if (htab[slot].hash == h && htab[slot].len == (u32)fn_name.len &&
            memcmp(loaded_text + htab[slot].off, fn_name.data, (szt)fn_name.len) == 0) {
            return htab[slot].flags;
        }
        slot = (slot + 1) & hmask;
    }
    return 0;
}

static void ns_ssa_lower_fn(ns_ssa_builder *b, ns_symbol *fn_symbol, i32 ast, ns_str name, i32 body, i32 arg_head, i32 arg_count) {
    ns_str profile_lib = ns_str_cstr("compiler.ssa.fn");
    f64 profile_start = ns_ssa_profile_begin(name, profile_lib);
    ns_ssa_fn fn = {0};
    fn.name = name;
    fn.ast = ast;
    fn.entry = 0;
    if (!fn_symbol) fn_symbol = ns_vm_find_symbol(b->vm, name, false);
    fn.ret = fn_symbol && fn_symbol->type == NS_SYMBOL_FN
        ? ns_enum_underlying_type(b->vm, fn_symbol->fn.ret) : ns_type_void;
    ns_ast_t *definition = &b->ctx->nodes[ast];
    i32 ret_ast = definition->type == NS_AST_FN_DEF ? definition->fn_def.ret :
                  definition->type == NS_AST_OP_FN_DEF ? definition->ops_fn_def.ret : 0;
    ns_type declared_ret = ns_ssa_type_from_label(b, ret_ast);
    if (!ns_type_is(declared_ret, NS_TYPE_UNKNOWN)) fn.ret = declared_ret;
    if (ns_type_is(fn.ret, NS_TYPE_INFER) || ns_type_is(fn.ret, NS_TYPE_UNKNOWN)) fn.ret = ns_type_void;
    ns_array_push(b->m->fns, fn);
    b->fn = &b->m->fns[ns_array_length(b->m->fns) - 1];
    b->block = ns_ssa_new_block(b, ast);
    b->next_value = 0;

    ns_array_free(b->env);
    b->env = NULL;
    b->loops = NULL;
    b->captures = NULL;
    b->capture_env = -1;
    ns_bool skip_body = !ns_str_equals_STR(name, "__module_init") &&
                        (ns_ssa_ncpu_skip_lookup(name) & 1) != 0;
    // Only references in this function can require boxing its locals.
    // Globals still need the union of references across the module.
    if (!skip_body) {
        ns_str *module_refs = b->ref_names;
        b->ref_names = NULL;
        ns_ssa_collect_ref_in(b, body);
        b->local_ref_names = b->ref_names;
        b->ref_names = module_refs;
    } else {
        b->local_ref_names = NULL;
    }
    i32 arg = arg_head;
    ns_ssa_param_box *boxes = NULL;
    for (i32 ai = 0; ai < arg_count && arg > 0; ++ai) {
        ns_ast_t *an = &b->ctx->nodes[arg];
        ns_type arg_type = fn_symbol && fn_symbol->type == NS_SYMBOL_FN &&
                           ai < (i32)ns_array_length(fn_symbol->fn.args)
            ? ns_enum_underlying_type(b->vm, fn_symbol->fn.args[ai].val.t)
            : ns_ssa_type_from_label(b, an->arg.type);
        if (ns_type_is(arg_type, NS_TYPE_UNKNOWN) && an->arg.type > 0) {
            ns_ast_t *tl = &b->ctx->nodes[an->arg.type];
            if (tl->type == NS_AST_TYPE_LABEL) {
                ns_symbol *st = ns_vm_find_symbol(b->vm, tl->type_label.name.val, false);
                if (st && st->type == NS_SYMBOL_STRUCT) arg_type = st->st.st.t;
            }
        }
        ns_array_push(b->fn->params, arg_type);
        i32 v = ns_ssa_emit_value(b, NS_SSA_OP_PARAM, -1, ai, arg_type, an->arg.name.val, an->arg.name, arg);
        if (!skip_body) {
            ns_ssa_param_box box = {.name = an->arg.name.val, .value = v, .type = arg_type, .ast = arg};
            ns_array_push(boxes, box);
        }
        if (definition->type == NS_AST_OP_FN_DEF && ai == 0) arg = definition->ops_fn_def.right;
        else arg = an->next;
    }
    if (skip_body) {
        ns_ssa_emit_ret(b, -1, ast);
        ns_ssa_profile_end(name, profile_lib, profile_start);
        return;
    }
    // Every argument is still in the register the caller left it in until its
    // PARAM has stored it, and boxing one allocates. Binding the names only
    // once the last PARAM has run keeps that allocation from overwriting the
    // arguments that have not been taken yet.
    for (i32 bi = 0, bl = (i32)ns_array_length(boxes); bi < bl; ++bi) {
        ns_ssa_maybe_box_name(b, boxes[bi].name, boxes[bi].value, boxes[bi].type, boxes[bi].ast);
    }
    ns_array_free(boxes);
    ns_ssa_lower_compound(b, body);
    if (!b->fn->blocks[b->block].terminated) {
        ns_ssa_emit_ret(b, -1, ast);
    }

    ns_array_free(b->env);
    ns_array_free(b->loops);
    b->env = NULL;
    b->loops = NULL;
    ns_array_free(b->local_ref_names);
    b->local_ref_names = NULL;
    ns_ssa_profile_end(name, profile_lib, profile_start);
}

static ns_bool ns_ssa_skip_imported_fn(ns_str name) {
    // These wrappers call shader_transpile with `any` fn values, which the
    // native backend cannot fold. Call sites should use shader_transpile_stage
    // plus gpu_shader_*_create instead.
    return ns_str_equals_STR(name, "gpu_shader_graphics") ||
           ns_str_equals_STR(name, "gpu_shader_compute");
}

// Index names once as functions are appended. Keep lookup exact and keep
// the original symbol order, including newly reachable transitive callees.
#define NS_SSA_REF_BUCKETS 2048
static u32 ns_ssa_ref_bucket(ns_str name) {
    u32 h = (u32)name.len;
    for (i32 i = 0; i < name.len && i < 32; ++i) h = (h ^ (u8)name.data[i]) * 16777619u;
    return h % NS_SSA_REF_BUCKETS;
}

static ns_bool ns_ssa_has_ref(ns_str *bucket, ns_str name) {
    for (i32 i = 0; i < (i32)ns_array_length(bucket); ++i)
        if (ns_str_equals(bucket[i], name)) return true;
    return false;
}

static void ns_ssa_index_refs(ns_str **refs, ns_ssa_fn *fn) {
    for (i32 i = 0; i < (i32)ns_array_length(fn->insts); ++i) {
        ns_ssa_inst *inst = &fn->insts[i];
        if (!ns_str_is_empty(inst->module) || ns_str_is_empty(inst->name)) continue;
        u32 slot = ns_ssa_ref_bucket(inst->name);
        if (!ns_ssa_has_ref(refs[slot], inst->name)) ns_array_push(refs[slot], inst->name);
    }
}

// Lower the module fns this object actually reaches. Bodies pull in further
// bodies, so repeat until no new fn is added; lowering every simd/std/task fn
// would bloat the artifact and import host symbols the module never calls.
static void ns_ssa_lower_imported_fns(ns_ssa_builder *b) {
    ns_str *refs[NS_SSA_REF_BUCKETS] = {0};
    i32 indexed = 0;
    ns_ast_ctx *saved = b->ctx;
    i32 nsymbols = (i32)ns_array_length(b->vm->symbols);
    for (ns_bool lowered = true; lowered && !ns_return_is_error(b->fold_error);) {
        lowered = false;
        for (i32 i = 0; i < nsymbols; ++i) {
            ns_symbol *sym = &b->vm->symbols[i];
            if (sym->type != NS_SYMBOL_FN) continue;
            if (sym->fn.fn.t.ref) continue;
            if (sym->fn.body <= 0 || sym->fn.ast <= 0) continue;
            if (!ns_ssa_embed_fn_body(b, sym->lib)) continue;
            if (ns_ssa_shader_name(sym->name)) continue;
            if (ns_ssa_skip_imported_fn(sym->name)) continue;
            if (ns_ssa_fn_exists(b, sym->name)) continue;
            u8 skip_flags = ns_ssa_ncpu_skip_lookup(sym->name);
            while (indexed < (i32)ns_array_length(b->m->fns))
                ns_ssa_index_refs(refs, &b->m->fns[indexed++]);
            if (!(skip_flags & 2) && !ns_ssa_has_ref(refs[ns_ssa_ref_bucket(sym->name)], sym->name)) continue;

            ns_ast_ctx *fn_ctx = sym->fn.ctx ? sym->fn.ctx : saved;
            if (!fn_ctx || sym->fn.ast >= (i32)ns_array_length(fn_ctx->nodes)) continue;
            ns_ast_t *n = &fn_ctx->nodes[sym->fn.ast];
            b->ctx = fn_ctx;
            if ((skip_flags & 1) == 0) ns_ssa_collect_ref_in(b, sym->fn.body);
            if (n->type == NS_AST_FN_DEF) {
                ns_ssa_lower_fn(b, NULL, sym->fn.ast, sym->name, n->fn_def.body, n->next, n->fn_def.arg_count);
                lowered = true;
            } else if (n->type == NS_AST_OP_FN_DEF) {
                ns_ssa_lower_fn(b, NULL, sym->fn.ast, sym->name, n->ops_fn_def.body, n->ops_fn_def.left, 2);
                lowered = true;
            }
            if (ns_return_is_error(b->fold_error)) break;
        }
    }
    for (i32 i = 0; i < NS_SSA_REF_BUCKETS; ++i) ns_array_free(refs[i]);
    b->ctx = saved;
}

/* ── heap reclamation ─────────────────────────────────────────────────────────
 *
 * The native heap is a bump allocator with no free (see ns_native_rt.c): every
 * struct, string and closure a compiled program builds stays where it was put
 * for the life of the process. A program that computes per frame therefore
 * grows without bound and eventually exhausts the heap's 4 GiB of addresses,
 * which is a crash rather than a slowdown.
 *
 * This pass makes a call give back what it did not publish. Each function that
 * allocates records the heap top on entry and releases back to it on return,
 * which turns its temporaries into stack-like storage; a struct result is moved
 * down to the release point on the way out so the caller still reads live
 * bytes. Because a released address must not be reachable from anywhere else,
 * every instruction that hands an address to something outliving the call -
 * a global, a container, a foreign library - pins it first, and a release stops
 * at the highest pinned address. Pinning a value the caller already owned is
 * free: its address is already below the mark being released to.
 *
 * Soundness is therefore local to one function: nothing has to be known about
 * what a callee does, because a callee pins whatever it publishes.
 */

/* A value of this type is a heap address rather than an immediate. */
static ns_bool ns_ssa_scope_heap_type(ns_type t) {
    if (ns_type_is_ref(t) || ns_type_is_array(t)) return true;
    switch (t.type) {
    case NS_TYPE_STRING:
    case NS_TYPE_STRUCT:
    case NS_TYPE_DICT:
    case NS_TYPE_SET:
    case NS_TYPE_FN:
    case NS_TYPE_BLOCK:
    case NS_TYPE_UNION:
    case NS_TYPE_ANY:
    case NS_TYPE_TASK:
        return true;
    default:
        return false;
    }
}

/* A struct value: bytes rather than a handle, so storing one copies it. */
static ns_bool ns_ssa_scope_struct_value(ns_type t) {
    return ns_type_is(t, NS_TYPE_STRUCT) && !ns_type_is_ref(t) && !ns_type_is_array(t);
}

/* Whether the bytes of this value hold no further address, so that keeping the
 * block they occupy keeps the whole value. */
static ns_bool ns_ssa_scope_flat(ns_ssa_builder *b, ns_type t, i32 depth) {
    if (!ns_ssa_scope_heap_type(t)) return true;
    if (!ns_ssa_scope_struct_value(t) || depth > 8) return false;
    i32 index = ns_type_index(t);
    if (index < 0 || index >= (i32)ns_array_length(b->vm->symbols)) return false;
    ns_symbol *st = &b->vm->symbols[index];
    if (st->type != NS_SYMBOL_STRUCT) return false;
    for (i32 i = 0, l = (i32)ns_array_length(st->st.fields); i < l; ++i) {
        if (!ns_ssa_scope_flat(b, st->st.fields[i].t, depth + 1)) return false;
    }
    return true;
}

/* Bytes a struct occupies, taking whichever of the two layouts is larger: a pin
 * only has to cover the value, never to describe it. */
static i32 ns_ssa_scope_struct_bytes(ns_ssa_builder *b, ns_type t) {
    ns_type value = ns_type_set_ref(t, false);
    i32 size = ns_ssa_wasm32_size(b, value);
    i32 index = ns_type_index(t);
    if (index >= 0 && index < (i32)ns_array_length(b->vm->symbols)) {
        ns_symbol *st = &b->vm->symbols[index];
        if (st->type == NS_SYMBOL_STRUCT && (i32)st->st.stride > size) size = (i32)st->st.stride;
    }
    return size;
}

typedef enum {
    NS_SSA_PIN_BLOCK = 0, /* a flat block of `size` bytes */
    NS_SSA_PIN_STR = 1,
    NS_SSA_PIN_ARRAY = 2, /* elements of `size` bytes each */
    NS_SSA_PIN_ALL = 3,   /* extent unknown: keep everything allocated so far */
    NS_SSA_PIN_REF = 4,   /* complex ref: pin the heap only for an ns address */
} ns_ssa_pin_kind;

/* How to pin a published value of this type, or false when publishing it puts
 * no address anywhere. */
static ns_bool ns_ssa_scope_pin_kind(ns_ssa_builder *b, ns_type t, i32 *kind, i32 *size) {
    *kind = NS_SSA_PIN_ALL;
    *size = 0;
    if (!ns_ssa_scope_heap_type(t)) return false;
    if (ns_type_is_array(t)) {
        ns_type element = t;
        element.array = false;
        if (ns_type_is_ref(t) || !ns_ssa_scope_flat(b, element, 0)) return true;
        *kind = NS_SSA_PIN_ARRAY;
        *size = ns_ssa_wasm32_size(b, element);
        return true;
    }
    if (ns_type_is_ref(t)) {
        ns_type pointee = ns_type_set_ref(t, false);
        if (!ns_ssa_scope_flat(b, pointee, 0)) { *kind = NS_SSA_PIN_REF; return true; }
        *kind = NS_SSA_PIN_BLOCK;
        *size = ns_type_is(t, NS_TYPE_STRUCT) ? ns_ssa_scope_struct_bytes(b, t)
                                              : ns_ssa_wasm32_size(b, pointee);
        if (*size < 8) *size = 8;
        return true;
    }
    if (ns_type_is(t, NS_TYPE_STRING)) {
        *kind = NS_SSA_PIN_STR;
        return true;
    }
    if (ns_ssa_scope_struct_value(t) && ns_ssa_scope_flat(b, t, 0)) {
        *kind = NS_SSA_PIN_BLOCK;
        *size = ns_ssa_scope_struct_bytes(b, t);
        return true;
    }
    return true;
}

/* Writing one of these into memory writes an address. A plain struct field or
 * array element is a byte copy instead, and one whose bytes hold no address
 * publishes nothing. */
static ns_bool ns_ssa_scope_copies_bytes(ns_ssa_builder *b, ns_type t) {
    return ns_ssa_scope_struct_value(t) && ns_ssa_scope_flat(b, t, 0);
}

// Re-evaluate escape and allocation effects across the *current* call graph
// even on a cache hit. Resolve names in original declaration order.
typedef struct {
    ns_ssa_fn *fns;
    i32 heads[NS_SSA_REF_BUCKETS];
    i32 *next;
} ns_ssa_scope_index;

static i32 ns_ssa_scope_lookup(ns_ssa_scope_index *index, ns_str name) {
    for (i32 slot = index->heads[ns_ssa_ref_bucket(name)]; slot; slot = index->next[slot - 1])
        if (ns_str_equals(index->fns[slot - 1].name, name)) return slot - 1;
    return -1;
}

/* Whether a call runs ns code that pins for itself. `std` is a fixed set of
 * leaf helpers that keep no address. Everything a native library owns may hold
 * on to what it is given, `task` hands values to another thread, and the
 * runtime's own container helpers store what they are passed, so an argument
 * that crosses one of those is pinned first. */
static ns_bool ns_ssa_scope_call_pins_itself(ns_ssa_scope_index *index, ns_ssa_inst *inst) {
    if (ns_str_equals(inst->module, ns_str_cstr("std"))) return true;
    /* A task's closure and arguments are held by the runtime while it runs
     * (ns_rt_task_start); pinning them kept every caller's region for good. */
    if (ns_str_equals(inst->module, ns_str_cstr("task"))) return true;
    if (inst->module.len > 0 && !ns_str_equals(inst->module, ns_str_cstr("simd")) &&
        !ns_str_equals(inst->module, ns_str_cstr("shader"))) {
        return false;
    }
    if (inst->name.len == 0) return false;
    if (inst->name.len > 6 && memcmp(inst->name.data, "ns_rt_", 6) == 0) {
        /* These runtime helpers read their arguments and keep none of them.
         * Pinning what they are passed - both halves of every concatenation
         * and interpolation - kept each call's temporaries for good. */
        static const char *const keep_nothing[] = {
            "ns_rt_strcat", "ns_rt_itos", "ns_rt_utos", "ns_rt_btos", "ns_rt_fmtf",
            "ns_rt_map_new", "ns_rt_map_new_persist", "ns_rt_map_get", "ns_rt_map_has", "ns_rt_map_remove",
            "ns_rt_map_slot_live", "ns_rt_map_slot_key", "ns_rt_union_new_persist", "ns_rt_union_as",
            "ns_rt_task_await", "ns_rt_task_spawn",
            "ns_rt_shader_source_hash",
        };
        for (szt k = 0; k < sizeof(keep_nothing) / sizeof(keep_nothing[0]); ++k) {
            if (ns_str_equals(inst->name, ns_str_cstr((char *)keep_nothing[k]))) return true;
        }
        return false;
    }
    return ns_ssa_scope_lookup(index, inst->name) >= 0;
}

/* Whether argument `index` of a native library call crosses the boundary as a
 * copy. The native backends hand a `str` parameter over as a fresh C string
 * (ns_rt_to_cstr), so the callee never sees the ns address and keeping the
 * string - and with the floor, everything allocated before it - is pure waste:
 * a frame that measures or draws a freshly built label would otherwise retain
 * the whole frame's temporaries for good. By-value flat structs (e.g.
 * `ui_color_rgba` passed to `ui_flush`) carry value semantics and are never
 * retained past the FFI call either. The parameter type decides, as it does
 * in the backends: an `any` parameter still receives the ns address. */
static ns_bool ns_ssa_scope_arg_copied(ns_ssa_builder *b, ns_ssa_module *m, ns_ssa_inst *call,
                                       i32 index, ns_type value_type) {
    if (index < 0 || call->name.len == 0 || call->module.len == 0) return false;
    if (ns_str_equals(call->module, ns_str_cstr("std")) || ns_str_equals(call->module, ns_str_cstr("task")) ||
        ns_str_equals(call->module, ns_str_cstr("simd")) || ns_str_equals(call->module, ns_str_cstr("shader"))) {
        return false;
    }
    ns_type param = value_type;
    for (i32 i = 0, l = (i32)ns_array_length(m->imports); i < l; ++i) {
        ns_ssa_import *im = &m->imports[i];
        if (!ns_str_equals(im->module, call->module) || !ns_str_equals(im->name, call->name)) continue;
        if (index < (i32)ns_array_length(im->params)) param = im->params[index];
        break;
    }
    /* The browser allocates each view, renderer, widget layer and theme in
     * pinned storage once. Using the handle again must not pin every temporary
     * since its creation. The other arguments of these imports keep their
     * usual lifetime rules. */
    if (b->wasm_target && ns_type_is_ref(param) && ns_type_is(param, NS_TYPE_STRUCT) &&
        (ns_str_equals_STR(call->module, "ui") || ns_str_equals_STR(call->module, "view"))) {
        i32 type = ns_type_index(param);
        if (type >= 0 && type < (i32)ns_array_length(b->vm->symbols)) {
            ns_str name = b->vm->symbols[type].name;
            if (ns_str_equals_STR(name, "view") || ns_str_equals_STR(name, "ui_renderer") ||
                ns_str_equals_STR(name, "ui_widgets") || ns_str_equals_STR(name, "ui_theme")) return true;
        }
    }
    return (ns_type_is(param, NS_TYPE_STRING) && !ns_type_is_array(param) && !ns_type_is_ref(param)) ||
           (ns_ssa_scope_struct_value(param) && ns_ssa_scope_flat(b, param, 0));
}

/* `container`, when not -1, is the object the value is being stored into. A
 * container this call built and has not published yet dies with the call or
 * is pinned whole when it escapes (every container that holds an address pins
 * as NS_SSA_PIN_ALL), so the runtime skips the pin for it (ns_rt_pin_in).
 * Without that, filling a fresh struct or dictionary kept everything the call
 * had allocated before it for the life of the process. */
static ns_ssa_inst ns_ssa_scope_pin_inst(i32 value, i32 kind, i32 size, i32 container, i32 ast) {
    ns_ssa_inst pin = NS_SSA_INST_INIT(NS_SSA_OP_PIN, ast);
    pin.a = value;
    pin.b = container;
    pin.c = size;
    pin.target0 = kind;
    pin.type = ns_type_void;
    return pin;
}

/* Type of every value the function defines, so a call argument can be pinned
 * according to what it holds. */
static ns_type *ns_ssa_scope_value_types(ns_ssa_fn *fn, i32 nvalues) {
    ns_type *types = ns_malloc((szt)nvalues * sizeof(ns_type));
    for (i32 i = 0; i < nvalues; ++i) types[i] = ns_type_unknown;
    for (i32 i = 0, l = (i32)ns_array_length(fn->insts); i < l; ++i) {
        i32 dst = fn->insts[i].dst;
        if (dst >= 0 && dst < nvalues) types[dst] = fn->insts[i].type;
    }
    return types;
}

/* Opcode that defines every value, so a store can tell a block the function
 * just allocated from an address it was handed. */
static ns_ssa_op *ns_ssa_scope_value_ops(ns_ssa_fn *fn, i32 nvalues) {
    ns_ssa_op *ops = ns_malloc((szt)nvalues * sizeof(ns_ssa_op));
    for (i32 i = 0; i < nvalues; ++i) ops[i] = NS_SSA_OP_PIN;
    for (i32 i = 0, l = (i32)ns_array_length(fn->insts); i < l; ++i) {
        i32 dst = fn->insts[i].dst;
        if (dst >= 0 && dst < nvalues) ops[dst] = fn->insts[i].op;
    }
    return ops;
}

/* A call to a proved allocation-free ns function needs no heap scope. This
 * matters for native parallel loops: marking/releasing every scalar helper
 * would otherwise serialize those loops on the runtime heap mutex. Constants
 * are interned and pinned by the runtime, so they need no temporary scope.
 * Unknown/indirect/foreign calls remain conservative. */
static ns_bool ns_ssa_scope_call_allocates(ns_ssa_scope_index *index, ns_ssa_inst *inst,
                                          const ns_bool *allocation_free) {
    if (inst->name.len == 0 || !ns_ssa_scope_call_pins_itself(index, inst)) return true;
    i32 i = ns_ssa_scope_lookup(index, inst->name);
    return i < 0 || !allocation_free[i];
}

static ns_bool ns_ssa_scope_allocates(ns_ssa_scope_index *index, ns_ssa_fn *fn,
                                     const ns_bool *allocation_free) {
    for (i32 i = 0, l = (i32)ns_array_length(fn->insts); i < l; ++i) {
        ns_ssa_inst *inst = &fn->insts[i];
        switch (inst->op) {
        case NS_SSA_OP_ALLOC:
        case NS_SSA_OP_CLONE:
        case NS_SSA_OP_ARRAY_NEW:
            return true;
        case NS_SSA_OP_CALL:
            if (ns_ssa_scope_call_allocates(index, inst, allocation_free)) return true;
            break;
        case NS_SSA_OP_ADD:
            if (ns_type_is(inst->type, NS_TYPE_STRING)) return true;
            break;
        default:
            break;
        }
    }
    return false;
}

/* Post-dominator-based unconditional escape analysis for native/ns_cpu targets.
 * Marks mutable/heap allocations born directly in Tier 2 (persistent heap) when
 * they unconditionally flow to a global or already-persistent container. */
static ns_bool ns_ssa_is_persist_alloc_inst(const ns_ssa_inst *inst) {
    if (inst->op == NS_SSA_OP_ALLOC || inst->op == NS_SSA_OP_CLONE ||
        inst->op == NS_SSA_OP_ARRAY_NEW) {
        return true;
    }
    if (inst->op == NS_SSA_OP_CALL && inst->module.len == 0 &&
        (ns_str_equals_STR(inst->name, "ns_rt_map_new") ||
         ns_str_equals_STR(inst->name, "ns_rt_union_new"))) {
        return true;
    }
    return false;
}

static u64 *ns_ssa_compute_pdom(ns_ssa_fn *fn) {
    i32 nblocks = (i32)ns_array_length(fn->blocks);
    if (nblocks <= 0 || nblocks > 2048) return NULL;
    i32 words = (nblocks + 63) / 64;
    u64 *pdom = ns_malloc((szt)nblocks * words * sizeof(u64));
    uint8_t *is_exit = ns_malloc((szt)nblocks);
    for (i32 bi = 0; bi < nblocks; ++bi) {
        ns_ssa_block *bb = &fn->blocks[bi];
        i32 n = (i32)ns_array_length(bb->insts);
        is_exit[bi] = !ns_array_length(bb->succs);
        if (n) {
            ns_ssa_op last = fn->insts[bb->insts[n - 1]].op;
            if (last == NS_SSA_OP_RET || last == NS_SSA_OP_TRAP) is_exit[bi] = 1;
        }
        u64 *row = pdom + bi * words;
        memset(row, is_exit[bi] ? 0 : 0xff, words * sizeof(u64));
        row[bi / 64] |= (u64)1 << (bi % 64);
    }
    // Post-dominators propagate backwards. Intersect entire words, keeping
    // the same fixed point for loops, multiple exits and unreachable blocks.
    ns_bool changed = true;
    while (changed) {
        changed = false;
        for (i32 bi = nblocks - 1; bi >= 0; --bi) {
            if (is_exit[bi]) continue;
            ns_ssa_block *bb = &fn->blocks[bi];
            u64 *row = pdom + bi * words;
            for (i32 k = 0; k < words; ++k) {
                u64 mask = ~(u64)0;
                ns_bool any = false;
                for (i32 j = 0; j < (i32)ns_array_length(bb->succs); ++j) {
                    i32 succ = bb->succs[j];
                    if (succ < 0 || succ >= nblocks) continue;
                    any = true;
                    mask &= pdom[succ * words + k];
                }
                if (!any) mask = 0;
                if (k == bi / 64) mask |= (u64)1 << (bi % 64);
                if (row[k] != mask) {
                    row[k] = mask;
                    changed = true;
                }
            }
        }
    }
    ns_free(is_exit);
    return pdom;
}

static void ns_ssa_try_mark_persist(ns_ssa_fn *fn, const u64 *pdom, i32 nblocks,
                                    const i32 *def_block, const i32 *def_inst, i32 nvalues,
                                    ns_bool *uncond_persist, uint8_t *visiting,
                                    i32 val, i32 esc_block, ns_bool *changed) {
    if (val < 0 || val >= nvalues || uncond_persist[val] || visiting[val]) return;
    i32 db = def_block[val];
    i32 di = def_inst[val];
    if (db < 0 || db >= nblocks || di < 0) return;
    i32 word = db * ((nblocks + 63) / 64) + esc_block / 64;
    if (!(pdom[word] & ((u64)1 << (esc_block % 64)))) return;
    visiting[val] = 1;
    ns_ssa_inst *inst = &fn->insts[di];
    if (ns_ssa_is_persist_alloc_inst(inst)) {
        uncond_persist[val] = true;
        *changed = true;
        visiting[val] = 0;
        return;
    }
    if (inst->op == NS_SSA_OP_COPY) {
        ns_ssa_try_mark_persist(fn, pdom, nblocks, def_block, def_inst, nvalues,
                                uncond_persist, visiting, inst->a, esc_block, changed);
    } else if (inst->op == NS_SSA_OP_PHI) {
        ns_ssa_try_mark_persist(fn, pdom, nblocks, def_block, def_inst, nvalues,
                                uncond_persist, visiting, inst->a, esc_block, changed);
        ns_ssa_try_mark_persist(fn, pdom, nblocks, def_block, def_inst, nvalues,
                                uncond_persist, visiting, inst->b, esc_block, changed);
        for (i32 e = 0, el = (i32)ns_array_length(inst->phi_edges); e < el; ++e) {
            ns_ssa_try_mark_persist(fn, pdom, nblocks, def_block, def_inst, nvalues,
                                    uncond_persist, visiting, inst->phi_edges[e].value, esc_block, changed);
        }
    }
    visiting[val] = 0;
}

static ns_bool *ns_ssa_compute_persist_clean(ns_ssa_builder *b, ns_ssa_fn *fn,
                                             const ns_type *types, const ns_ssa_op *ops,
                                             i32 nvalues) {
    ns_bool *clean = ns_malloc((szt)nvalues * sizeof(ns_bool));
    memset(clean, 0, (szt)nvalues * sizeof(ns_bool));
    i32 nblocks = (i32)ns_array_length(fn->blocks);
    if (nblocks <= 0) return clean;
    u64 *pdom = ns_ssa_compute_pdom(fn);
    if (!pdom) return clean;

    i32 *def_block = ns_malloc((szt)nvalues * sizeof(i32));
    i32 *def_inst = ns_malloc((szt)nvalues * sizeof(i32));
    ns_bool *uncond_persist = ns_malloc((szt)nvalues * sizeof(ns_bool));
    uint8_t *visiting = ns_malloc((szt)nvalues);
    memset(visiting, 0, (szt)nvalues);
    for (i32 v = 0; v < nvalues; ++v) {
        def_block[v] = -1;
        def_inst[v] = -1;
        uncond_persist[v] = false;
    }
    for (i32 bi = 0; bi < nblocks; ++bi) {
        ns_ssa_block *bb = &fn->blocks[bi];
        for (i32 ii = 0, il = (i32)ns_array_length(bb->insts); ii < il; ++ii) {
            i32 idx = bb->insts[ii];
            i32 dst = fn->insts[idx].dst;
            if (dst < 0 || dst >= nvalues) continue;
            if (def_block[dst] >= 0) {
                // Defined multiple times: keep conservative.
                def_block[dst] = -2;
                def_inst[dst] = -1;
            } else if (def_block[dst] == -1) {
                def_block[dst] = bi;
                def_inst[dst] = idx;
            }
        }
    }

    ns_bool changed = true;
    while (changed) {
        changed = false;
        for (i32 bi = 0; bi < nblocks; ++bi) {
            ns_ssa_block *bb = &fn->blocks[bi];
            i32 count = (i32)ns_array_length(bb->insts);
            for (i32 ii = 0; ii < count; ++ii) {
                ns_ssa_inst *inst = &fn->insts[bb->insts[ii]];
                if (inst->op == NS_SSA_OP_GLOBAL_SET) {
                    ns_ssa_try_mark_persist(fn, pdom, nblocks, def_block, def_inst, nvalues,
                                            uncond_persist, visiting, inst->a, bi, &changed);
                } else if (inst->op == NS_SSA_OP_STORE || inst->op == NS_SSA_OP_ARRAY_STORE) {
                    i32 ctr = inst->a;
                    if (ctr >= 0 && ctr < nvalues &&
                        (ops[ctr] == NS_SSA_OP_GLOBAL_GET || uncond_persist[ctr])) {
                        ns_ssa_try_mark_persist(fn, pdom, nblocks, def_block, def_inst, nvalues,
                                                uncond_persist, visiting, inst->b, bi, &changed);
                    }
                } else if (inst->op == NS_SSA_OP_CALL && inst->module.len == 0 &&
                           (ns_str_equals_STR(inst->name, "ns_rt_map_set") ||
                            ns_str_equals_STR(inst->name, "ns_rt_map_insert"))) {
                    i32 start = ii;
                    while (start > 0 && fn->insts[bb->insts[start - 1]].op == NS_SSA_OP_ARG) --start;
                    if (start < ii) {
                        i32 map = fn->insts[bb->insts[start]].a;
                        if (map >= 0 && map < nvalues &&
                            (ops[map] == NS_SSA_OP_GLOBAL_GET || uncond_persist[map])) {
                            for (i32 a = start + 1; a < ii; ++a) {
                                ns_ssa_try_mark_persist(fn, pdom, nblocks, def_block, def_inst, nvalues,
                                                        uncond_persist, visiting,
                                                        fn->insts[bb->insts[a]].a, bi, &changed);
                            }
                        }
                    }
                }
            }
        }
    }

    for (i32 v = 0; v < nvalues; ++v) {
        if (!uncond_persist[v] || def_inst[v] < 0) continue;
        ns_ssa_inst *inst = &fn->insts[def_inst[v]];
        if (inst->op == NS_SSA_OP_ALLOC || inst->op == NS_SSA_OP_CLONE ||
            inst->op == NS_SSA_OP_ARRAY_NEW) {
            inst->target1 = 1;
        } else if (inst->op == NS_SSA_OP_CALL && inst->module.len == 0) {
            if (ns_str_equals_STR(inst->name, "ns_rt_map_new")) {
                inst->name = ns_str_cstr("ns_rt_map_new_persist");
            } else if (ns_str_equals_STR(inst->name, "ns_rt_union_new")) {
                inst->name = ns_str_cstr("ns_rt_union_new_persist");
            }
        }
        if (!(inst->op == NS_SSA_OP_CLONE && !ns_ssa_scope_flat(b, types[v], 0))) {
            clean[v] = true;
        }
    }
    ns_bool prop = true;
    while (prop) {
        prop = false;
        for (i32 v = 0; v < nvalues; ++v) {
            if (clean[v] || def_inst[v] < 0) continue;
            ns_ssa_inst *inst = &fn->insts[def_inst[v]];
            if (inst->op == NS_SSA_OP_COPY && inst->a >= 0 && inst->a < nvalues && clean[inst->a]) {
                clean[v] = true;
                prop = true;
            }
        }
    }

    ns_free(visiting);
    ns_free(def_block);
    ns_free(def_inst);
    ns_free(uncond_persist);
    ns_free(pdom);
    return clean;
}

// A cache view has room for a few new instructions. If more are needed,
// detach once before growing: realloc must never see a group interior.
static void ns_ssa_scope_append(ns_ssa_fn *fn, ns_ssa_inst inst) {
    if (fn->cached_ir && !fn->detached_insts &&
        ns_array_length(fn->insts) == ns_array_capacity(fn->insts)) {
        ns_ssa_inst *copy = NULL;
        szt count = ns_array_length(fn->insts);
        ns_array_ensure(copy, count + 8);
        if (count) memcpy(copy, fn->insts, count * sizeof(*copy));
        ns_array_header(copy)->len = count;
        fn->insts = copy;
        fn->detached_insts = true;
    }
    ns_array_push(fn->insts, inst);
}

// A block keeps its original execution order until the first insertion.
// Copy the prefix just once. Deferred prologue instructions use prefix 0.
static void ns_ssa_scope_insert(i32 **out, i32 *old, i32 prefix, i32 index) {
    if (!*out && prefix) {
        ns_array_ensure(*out, ns_array_length(old) + 2);
        memcpy(*out, old, (size_t)prefix * sizeof(**out));
        ns_array_header(*out)->len = prefix;
    }
    ns_array_push(*out, index);
}

/* Rewrite one function: a mark on entry, a release before every return, and a
 * pin/promotion around every instruction that publishes an address. */
static void ns_ssa_scope_rewrite(ns_ssa_builder *b, ns_ssa_module *m, ns_ssa_fn *fn, ns_bool allocates,
                                 ns_ssa_scope_index *scope_index) {
    i32 nvalues = 0;
    for (i32 i = 0, l = (i32)ns_array_length(fn->insts); i < l; ++i) {
        if (fn->insts[i].dst + 1 > nvalues) nvalues = fn->insts[i].dst + 1;
    }
    if (nvalues < 1) return;

    /* A result the release cannot move keeps the whole call's memory instead;
     * leaving such a function unscoped lets its caller reclaim the same bytes
     * once it is done with the value. */
    ns_bool string_result = ns_type_is(fn->ret, NS_TYPE_STRING) && !ns_type_is_ref(fn->ret) &&
        !ns_type_is_array(fn->ret);
    ns_bool scoped = allocates &&
        (!ns_ssa_scope_heap_type(fn->ret) || ns_ssa_scope_copies_bytes(b, fn->ret) || string_result);
    i32 next_value = nvalues;
    i32 mark = -1;
    i32 enter_index = -1;
    if (scoped) {
        ns_ssa_inst enter = NS_SSA_INST_INIT(NS_SSA_OP_SCOPE_ENTER, fn->ast);
        enter.dst = next_value++;
        enter.type = ns_type_i64;
        mark = enter.dst;
        enter_index = (i32)ns_array_length(fn->insts);
        ns_ssa_scope_append(fn, enter);
    }
    /* A string result moves down as a descriptor and its bytes (size -1). */
    i32 result_size = scoped && ns_ssa_scope_struct_value(fn->ret)
        ? ns_ssa_wasm32_size(b, fn->ret) : (scoped && string_result ? -1 : 0);
    ns_type *types = ns_ssa_scope_value_types(fn, nvalues);
    ns_ssa_op *ops = ns_ssa_scope_value_ops(fn, nvalues);
    ns_bool *persist_clean = NULL;
    if (!b->wasm_target) {
        persist_clean = ns_ssa_compute_persist_clean(b, fn, types, ops, nvalues);
    }

    for (i32 bi = 0, bl = (i32)ns_array_length(fn->blocks); bi < bl; ++bi) {
        i32 *old = fn->blocks[bi].insts;
        i32 count = (i32)ns_array_length(old);
        i32 *out = NULL;
        i32 *deferred = NULL;
        i32 pinned_call = -1;
        /* An argument sits in the register the caller left it in until its
         * PARAM has stored it, so nothing of ours may be emitted before the
         * last one. Only the prologue counts: an unresolved name lowers to a
         * PARAM with no argument index of its own, anywhere in the body. */
        i32 last_param = -1;
        if (bi == fn->entry) {
            for (i32 i = 0; i < count; ++i) {
                ns_ssa_inst *inst = &fn->insts[old[i]];
                if (inst->op == NS_SSA_OP_PARAM) {
                    if (inst->c >= 0) last_param = i;
                    continue;
                }
                if (inst->op == NS_SSA_OP_CALL || inst->op == NS_SSA_OP_RET ||
                    inst->op == NS_SSA_OP_BR || inst->op == NS_SSA_OP_JMP ||
                    inst->op == NS_SSA_OP_TRAP) {
                    break;
                }
            }
        }
        for (i32 i = 0; i < count; ++i) {
            i32 index = old[i];
            i32 **into = i <= last_param ? &deferred : &out;

            /* The mark is taken once every argument has left its register, and
             * anything held back until then follows it. */
            if (bi == fn->entry && i == last_param + 1) {
                if (enter_index >= 0) {
                    ns_ssa_scope_insert(&out, old, i, enter_index);
                    enter_index = -1;
                }
                for (i32 d = 0, dl = (i32)ns_array_length(deferred); d < dl; ++d) {
                    ns_ssa_scope_insert(&out, old, i, deferred[d]);
                }
                ns_array_free(deferred);
                deferred = NULL;
            }

            /* Arguments sit in a run directly before their call and the backend
             * reads that run backwards, so pins go in front of the whole run. */
            if (fn->insts[index].op == NS_SSA_OP_ARG) {
                i32 call = i;
                while (call < count && fn->insts[old[call]].op == NS_SSA_OP_ARG) ++call;
                if (call < count && call != pinned_call &&
                    fn->insts[old[call]].op == NS_SSA_OP_CALL &&
                    !ns_ssa_scope_call_pins_itself(scope_index, &fn->insts[old[call]])) {
                    pinned_call = call;
                    /* A copy: pushing pins below may move fn->insts. */
                    ns_ssa_inst callee = fn->insts[old[call]];
                    i32 nargs = callee.c > 0 ? callee.c : 0;
                    /* The runtime's dictionary and set writers store their
                     * key and value into the map, their first argument. */
                    i32 map = -1;
                    if (ns_str_equals(callee.name, ns_str_cstr("ns_rt_map_set")) ||
                        ns_str_equals(callee.name, ns_str_cstr("ns_rt_map_insert"))) {
                        map = fn->insts[old[i]].a;
                    }
                    for (i32 a = i; a < call; ++a) {
                        i32 value = fn->insts[old[a]].a;
                        if (value < 0 || value >= nvalues) continue;
                        /* Mutating a dict/set in place does not publish the map itself. */
                        if (map >= 0 && value == map) continue;
                        if (persist_clean && persist_clean[value]) continue;
                        if (ns_ssa_scope_arg_copied(b, m, &callee, nargs - (call - a), types[value])) continue;
                        i32 kind = 0, size = 0;
                        /* A value whose type the IR does not carry may still be
                         * an address the callee keeps, so it is pinned whole. */
                        if (ns_type_is(types[value], NS_TYPE_UNKNOWN)) kind = NS_SSA_PIN_ALL;
                        else if (!ns_ssa_scope_pin_kind(b, types[value], &kind, &size)) continue;
                        ns_ssa_inst pin = ns_ssa_scope_pin_inst(value, kind, size, value == map ? -1 : map,
                                                                fn->insts[index].ast);
                        if (!b->wasm_target && map >= 0 && value != map && kind == NS_SSA_PIN_STR) {
                            pin.dst = next_value++;
                            pin.type = types[value];
                            fn->insts[old[a]].a = pin.dst;
                            i32 pin_index = (i32)ns_array_length(fn->insts);
                            ns_ssa_scope_append(fn, pin);
                            ns_ssa_scope_insert(&out, old, i, pin_index);
                            continue;
                        }
                        i32 pin_index = (i32)ns_array_length(fn->insts);
                        ns_ssa_scope_append(fn, pin);
                        ns_ssa_scope_insert(into, old, into == &out ? i : 0, pin_index);
                    }
                }
            }

            if (scoped && fn->insts[index].op == NS_SSA_OP_RET) {
                ns_ssa_inst leave = NS_SSA_INST_INIT(NS_SSA_OP_SCOPE_LEAVE, fn->insts[index].ast);
                leave.a = mark;
                leave.c = 0;
                leave.type = fn->ret;
                if (result_size != 0 && fn->insts[index].a >= 0) {
                    leave.b = fn->insts[index].a;
                    leave.c = result_size;
                    leave.dst = next_value++;
                    fn->insts[index].a = leave.dst;
                }
                i32 leave_index = (i32)ns_array_length(fn->insts);
                ns_ssa_scope_append(fn, leave);
                ns_ssa_scope_insert(into, old, into == &out ? i : 0, leave_index);
            }

            i32 published = -1;
            i32 container = -1;
            ns_type type = fn->insts[index].type;
            ns_ssa_op op = fn->insts[index].op;
            switch (op) {
            case NS_SSA_OP_GLOBAL_SET:
                published = fn->insts[index].a;
                break;
            case NS_SSA_OP_STORE:
            case NS_SSA_OP_ARRAY_STORE:
                if (!ns_ssa_scope_copies_bytes(b, type)) published = fn->insts[index].b;
                /* An array element store addresses the array itself; a field
                 * store only counts when its base is a block allocated here,
                 * since any other base may sit inside an older object. */
                container = fn->insts[index].a;
                if (container < 0 || container >= nvalues ||
                    (op == NS_SSA_OP_STORE && ops[container] != NS_SSA_OP_ALLOC)) {
                    container = -1;
                }
                break;
            default:
                break;
            }
            ns_bool promoted_before = false;
            if (!b->wasm_target && published >= 0 && published < nvalues) {
                if (persist_clean && persist_clean[published]) {
                    promoted_before = true;
                } else {
                    i32 kind = 0, size = 0;
                    if (ns_ssa_scope_pin_kind(b, type, &kind, &size)) {
                        ns_bool can_promote =
                            (op == NS_SSA_OP_GLOBAL_SET && (kind == NS_SSA_PIN_STR ||
                                (kind == NS_SSA_PIN_BLOCK && !ns_type_is_ref(type)))) ||
                            ((op == NS_SSA_OP_STORE || op == NS_SSA_OP_ARRAY_STORE) && kind == NS_SSA_PIN_STR);
                        if (can_promote) {
                            ns_ssa_inst pin = ns_ssa_scope_pin_inst(published, kind, size,
                                                                    op == NS_SSA_OP_GLOBAL_SET ? -1 :
                                                                    (published == container ? -1 : container),
                                                                    fn->insts[index].ast);
                            pin.dst = next_value++;
                            pin.type = type;
                            if (op == NS_SSA_OP_GLOBAL_SET) fn->insts[index].a = pin.dst;
                            else fn->insts[index].b = pin.dst;
                            i32 pin_index = (i32)ns_array_length(fn->insts);
                            ns_ssa_scope_append(fn, pin);
                            ns_ssa_scope_insert(&out, old, i, pin_index);
                            promoted_before = true;
                        }
                    }
                }
            }

            if (out) ns_array_push(out, index);

            if (!promoted_before && published >= 0 && published < nvalues) {
                if (!(persist_clean && persist_clean[published])) {
                    i32 kind = 0, size = 0;
                    if (ns_ssa_scope_pin_kind(b, type, &kind, &size)) {
                        i32 pin_index = (i32)ns_array_length(fn->insts);
                        ns_ssa_scope_append(fn,
                                      ns_ssa_scope_pin_inst(published, kind, size,
                                                            published == container ? -1 : container,
                                                            fn->insts[index].ast));
                        ns_ssa_scope_insert(into, old, into == &out ? i + 1 : 0, pin_index);
                    }
                }
            }
        }
        if (bi == fn->entry) {
            if (enter_index >= 0) {
                ns_ssa_scope_insert(&out, old, count, enter_index);
                enter_index = -1;
            }
            for (i32 d = 0, dl = (i32)ns_array_length(deferred); d < dl; ++d) {
                ns_ssa_scope_insert(&out, old, count, deferred[d]);
            }
        }
        ns_array_free(deferred);
        if (out) {
            if (!fn->cached_ir) ns_array_free(fn->blocks[bi].insts);
            fn->blocks[bi].insts = out;
            fn->blocks[bi].detached_order = true;
        }
    }
    ns_free(persist_clean);
    ns_free(types);
    ns_free(ops);
}

// NS_NO_SCOPE=1 compiles without any of this, which keeps the old behaviour of
// a heap that only ever grows: an escape hatch for telling a miscompile apart
// from a bug of the program's own.
static void ns_ssa_scope_pass(ns_ssa_builder *b, ns_ssa_module *m) {
    if (getenv("NS_NO_SCOPE")) return;
    i32 count = (i32)ns_array_length(m->fns);
    if (!count) return;
    ns_ssa_scope_index index = {.fns = m->fns, .next = ns_malloc((szt)count * sizeof(i32))};
    for (i32 i = count - 1; i >= 0; --i) {
        u32 bucket = ns_ssa_ref_bucket(m->fns[i].name);
        index.next[i] = index.heads[bucket];
        index.heads[bucket] = i + 1;
    }
    ns_bool *allocation_free = ns_malloc((szt)count * sizeof(ns_bool));
    memset(allocation_free, 0, (szt)count * sizeof(ns_bool));
    ns_bool changed = true;
    while (changed) {
        changed = false;
        for (i32 i = 0; i < count; ++i) {
            if (ns_ssa_ncpu_skip_lookup(m->fns[i].name) & 1) continue;
            if (!allocation_free[i] && !ns_ssa_scope_allocates(&index, &m->fns[i], allocation_free)) {
                allocation_free[i] = true;
                changed = true;
            }
        }
    }
    for (i32 i = 0; i < count; ++i) {
        if (ns_ssa_ncpu_skip_lookup(m->fns[i].name) & 1) continue;
        ns_ssa_scope_rewrite(b, m, &m->fns[i], !allocation_free[i], &index);
    }
    ns_free(index.next);
    ns_free(allocation_free);
}

ns_return_ptr ns_ssa_build_with_runtime_paths_options(ns_ast_ctx *ctx, ns_str ref_path,
                                                      ns_str lib_path, ns_str lib_fallback_path,
                                                      ns_bool wasm_target) {
    if (ctx == NULL || ns_array_length(ctx->nodes) == 0) {
        return ns_return_error(ptr, ns_code_loc_nil, NS_ERR_SYNTAX, "ast ctx is empty");
    }

    ns_ssa_module *m = ns_malloc(sizeof(ns_ssa_module));
    memset(m, 0, sizeof(*m));
    m->ctx = ctx;

    ns_ssa_builder b = {0};
    b.ctx = ctx;
    b.m = m;
    b.capture_env = -1;
    b.wasm_target = wasm_target;

    // The VM semantic pass is shared by interpretation and compilation. It
    // resolves enum values once, enforces nominal typing, and gives SSA the
    // underlying integer representation used by every native backend.
    ns_vm semantic_vm = {0};
    ns_vm_set_ref_path(&semantic_vm, ref_path);
    ns_vm_set_lib_path(&semantic_vm, lib_path);
    ns_vm_set_lib_fallback_path(&semantic_vm, lib_fallback_path);
    f64 semantic_start = ns_ssa_profile_phase_begin("semantic_analysis");
    b.vm = &semantic_vm;
    ns_body_cache *cache = NULL;
#ifdef NS_INCREMENTAL_DARWIN
    ns_body_cache native_cache = {&b, ns_front_prepare, ns_front_restore_type, ns_front_checked};
    if (!wasm_target && ns_inc_dir()) cache = &native_cache;
#endif
    ns_return_bool semantic = ns_vm_parse_cached(&semantic_vm, ctx, cache);
    ns_ssa_profile_phase_end("semantic_analysis", semantic_start);
    if (ns_return_is_error(semantic)) {
        ns_ssa_module_free(m);
        return ns_return_change_type(ptr, semantic);
    }
    // Imported units were checked conventionally by ns_vm_parse.

    // Evaluate only declared literals. Their semantic checker excludes calls
    // and mutable data, so this has no runtime side effects and turns constant
    // expressions into one canonical value for all native backends.
    f64 literals_start = ns_ssa_profile_phase_begin("evaluate_literals");
    for (i32 i = ctx->section_begin; i < ctx->section_end; ++i) {
        i32 s = ctx->sections[i];
        ns_ast_t *n = &ctx->nodes[s];
        if (n->type != NS_AST_VAR_DEF || !n->var_def.is_lit) continue;
        ns_return_value evaluated = ns_eval_var_def(&semantic_vm, ctx, s);
        if (ns_return_is_error(evaluated)) {
            ns_ssa_profile_phase_end("evaluate_literals", literals_start);
            ns_ssa_module_free(m);
            return ns_return_change_type(ptr, evaluated);
        }
    }
    ns_ssa_profile_phase_end("evaluate_literals", literals_start);

    f64 metadata_start = ns_ssa_profile_phase_begin("collect_metadata");
    ns_ssa_collect_module_consts(&b, ctx);
    ns_ssa_collect_module_globals(&b);
    f64 reachability_start = ns_ssa_profile_phase_begin("shader_reachability");
    ns_ssa_collect_shader_only_fns(&b);
    ns_ssa_profile_phase_end("shader_reachability", reachability_start);
    ns_ssa_profile_phase_end("collect_metadata", metadata_start);

    f64 references_start = ns_ssa_profile_phase_begin("collect_references");
    for (i32 i = ctx->section_begin; i < ctx->section_end; ++i) {
        ns_ssa_collect_ref_in(&b, ctx->sections[i]);
    }
    for (i32 li = 0, ll = (i32)ns_array_length(b.vm->libs); li < ll; ++li) {
        ns_lib *lib = &b.vm->libs[li];
        if (!lib->ctx || !ns_ssa_embed_fn_body(&b, lib->name)) continue;
        b.ctx = lib->ctx;
        for (i32 i = lib->ctx->section_begin; i < lib->ctx->section_end; ++i) {
            i32 s = lib->ctx->sections[i];
            ns_ast_t *n = &lib->ctx->nodes[s];
            if (n->type == NS_AST_VAR_DEF && !n->var_def.is_lit) {
                ns_ssa_collect_ref_in(&b, s);
            }
        }
    }
    b.ctx = ctx;
    ns_ssa_profile_phase_end("collect_references", references_start);

    if (wasm_target) {
        f64 shaders_start = ns_ssa_profile_phase_begin("collect_shaders");
        ns_return_bool shaders = ns_ssa_collect_shaders(&b);
        ns_ssa_profile_phase_end("collect_shaders", shaders_start);
        if (ns_return_is_error(shaders)) {
            ns_ssa_module_free(m);
            return ns_return_change_type(ptr, shaders);
        }
    }

    ns_bool has_init = false;
    i32 init_ast = 0;
    f64 functions_start = ns_ssa_profile_phase_begin("lower_functions");
#ifdef NS_INCREMENTAL_DARWIN
    ns_front_open_ir(&b);
#endif
    // Match by definition, since overloads can share a source name. Store
    // indices so the table remains valid if the symbol array moves.
    i32 node_count = (i32)ns_array_length(ctx->nodes);
    i32 *by_ast = ns_malloc(sizeof(*by_ast) * node_count);
    memset(by_ast, 0, sizeof(*by_ast) * node_count);
    for (i32 i = 0; i < (i32)ns_array_length(b.vm->symbols); ++i) {
        ns_symbol *sym = &b.vm->symbols[i];
        if (sym->type != NS_SYMBOL_FN || (sym->fn.ctx && sym->fn.ctx != ctx)) continue;
        i32 ast = sym->fn.ast;
        if (ast > 0 && ast < node_count && !by_ast[ast]) by_ast[ast] = i + 1;
    }
    for (i32 i = ctx->section_begin; i < ctx->section_end; ++i) {
        i32 s = ctx->sections[i];
        ns_ast_t *n = &ctx->nodes[s];
        switch (n->type) {
        case NS_AST_FN_DEF: {
            if (n->fn_def.is_ref) break;
            if (ns_ssa_name_listed(b.shader_only, n->fn_def.name.val)) break;
            ns_symbol *sym = by_ast[s] ? &b.vm->symbols[by_ast[s] - 1] : NULL;
#ifdef NS_INCREMENTAL_DARWIN
            i32 id = by_ast[s] - 1;
            if (ns_front_restore_ir(&b, id)) break;
#endif
            ns_ssa_lower_fn(&b, sym, s, sym ? sym->name : n->fn_def.name.val,
                            n->fn_def.body, n->next, n->fn_def.arg_count);
#ifdef NS_INCREMENTAL_DARWIN
            ns_front_record_ir(&b, id);
#endif
            break;
        }
        case NS_AST_OP_FN_DEF:
            ns_ssa_lower_fn(&b, NULL, s, ns_ssa_ops_fn_name(&b, n), n->ops_fn_def.body, n->ops_fn_def.left, 2);
            break;
        default:
            if (!has_init) {
                init_ast = s;
                has_init = true;
            }
            break;
        }
    }
    ns_free(by_ast);
#ifdef NS_INCREMENTAL_DARWIN
    // All restored instructions still occupy stable group storage here.
    // Bind shader constants in one batch before any scope rewrite.
    ns_front_bind_shaders(&b);
#endif
    ns_ssa_profile_phase_end("lower_functions", functions_start);

    if (!has_init) {
        for (i32 li = 0, ll = (i32)ns_array_length(b.vm->libs); li < ll && !has_init; ++li) {
            ns_lib *lib = &b.vm->libs[li];
            if (!lib->ctx || !ns_ssa_embed_fn_body(&b, lib->name)) continue;
            for (i32 i = lib->ctx->section_begin; i < lib->ctx->section_end; ++i) {
                i32 s = lib->ctx->sections[i];
                ns_ast_t *n = &lib->ctx->nodes[s];
                if (n->type == NS_AST_VAR_DEF && !n->var_def.is_lit &&
                    !ns_ssa_global_const_seen(&b, n->var_def.name.val)) {
                    has_init = true;
                    break;
                }
            }
        }
    }

    if (has_init) {
        f64 init_start = ns_ssa_profile_phase_begin("lower_module_init");
        ns_ssa_fn fn = {0};
        fn.name = ns_str_cstr("__module_init");
        fn.ast = init_ast;
        fn.entry = 0;
        fn.ret = ns_type_void;
        ns_array_push(m->fns, fn);
        b.fn = &m->fns[ns_array_length(m->fns) - 1];
        b.block = ns_ssa_new_block(&b, init_ast);
        b.next_value = 0;
        b.env = NULL;
        b.loops = NULL;
        b.captures = NULL;
        b.capture_env = -1;
        ns_str prev_lib = b.vm->lib;
        for (i32 li = 0, ll = (i32)ns_array_length(b.vm->libs); li < ll; ++li) {
            ns_lib *lib = &b.vm->libs[li];
            if (!lib->ctx || !ns_ssa_embed_fn_body(&b, lib->name)) continue;
            b.ctx = lib->ctx;
            b.vm->lib = lib->name;
            b.vm->symbol_gen++;
            for (i32 i = lib->ctx->section_begin; i < lib->ctx->section_end; ++i) {
                i32 s = lib->ctx->sections[i];
                ns_ast_t *n = &lib->ctx->nodes[s];
                if (n->type != NS_AST_VAR_DEF || n->var_def.is_lit ||
                    ns_ssa_global_const_seen(&b, n->var_def.name.val)) continue;
                if (b.fn->blocks[b.block].terminated) break;
                ns_ssa_lower_stmt(&b, s);
            }
        }
        b.ctx = ctx;
        b.vm->lib = prev_lib;
        b.vm->symbol_gen++;
        for (i32 i = ctx->section_begin; i < ctx->section_end; ++i) {
            i32 s = ctx->sections[i];
            ns_ast_t *n = &ctx->nodes[s];
            if (n->type == NS_AST_FN_DEF || n->type == NS_AST_OP_FN_DEF ||
                (n->type == NS_AST_VAR_DEF && n->var_def.is_lit)) continue;
            if (b.fn->blocks[b.block].terminated) break;
            ns_ssa_lower_stmt(&b, s);
        }

        if (!b.fn->blocks[b.block].terminated) {
            ns_ssa_emit_ret(&b, -1, init_ast);
        }
        ns_array_free(b.env);
        ns_array_free(b.loops);
        ns_ssa_profile_phase_end("lower_module_init", init_start);
    }

    if (ns_return_is_error(b.fold_error)) {
        ns_ssa_module_free(m);
        return ns_return_change_type(ptr, b.fold_error);
    }

    f64 imports_start = ns_ssa_profile_phase_begin("lower_imported_functions");
    ns_ssa_lower_imported_fns(&b);
    ns_ssa_profile_phase_end("lower_imported_functions", imports_start);
    if (ns_return_is_error(b.fold_error)) {
        ns_ssa_module_free(m);
        return ns_return_change_type(ptr, b.fold_error);
    }

    (void)wasm_target;
    f64 scope_start = ns_ssa_profile_phase_begin("scope_reclaim");
    ns_ssa_scope_pass(&b, m);
    ns_ssa_profile_phase_end("scope_reclaim", scope_start);

    ns_array_free(b.globals);
#ifdef NS_INCREMENTAL_DARWIN
    if (m->front) {
        f64 publish = ns_ssa_profile_phase_begin("publish_front_cache");
        ns_front_publish(&m->front->types, b.incremental);
        ns_front_publish(&m->front->ir, b.incremental);
        if (ns_profile.enabled) printf("incremental ssa hits=%d lowered=%d\n", m->front->ir.hits, m->front->ir.misses);
        ns_ssa_profile_phase_end("publish_front_cache", publish);
        if (ns_profile.enabled) {
            ns_front_cache *c = m->front;
            i32 detached = 0, orders = 0, bodies = 0;
            for (szt i = 0; i < ns_array_length(m->fns); ++i) {
                ns_ssa_fn *fn = &m->fns[i];
                if (!fn->cached_ir) continue;
                ++bodies;
                detached += !!fn->detached_insts;
                for (szt j = 0; j < ns_array_length(fn->blocks); ++j)
                    orders += !!fn->blocks[j].detached_order;
            }
            printf("ir profile blocks=%d instructions=%d blocks_ms=%.3f instructions_ms=%.3f shader_bind_ms=%.3f "
                   "bodies=%d detached=%d changed_orders=%d\n",
                   c->blocks_count, c->inst_count, c->bb_ms, c->inst_ms, c->shader_ms, bodies, detached, orders);
            printf("front cache ms type_keys=%.3f annotations=%.3f ir_keys=%.3f decode_with_shaders=%.3f imports=%.3f lexical_hits=%d\n",
                   c->type_key_ms, c->annotations_ms, c->ir_key_ms, c->decode_ms, c->imports_ms, c->lexical_hits);
        }
        if (ns_profile.enabled) printf("incremental types hits=%d checked=%d\n", m->front->types.hits, m->front->types.misses);
    }
    if (b.incremental && ns_profile.enabled) printf("incremental msl hits=%d compiled=%d\n", b.shader_hits, b.shader_misses);
#endif
    ns_array_free(b.shader_cache);
    ns_array_free(b.import_seen);
    ns_array_free(b.ref_names);
    ns_array_free(b.shader_only);

    return ns_return_ok(ptr, m);
}

ns_return_ptr ns_ssa_build_with_runtime_paths(ns_ast_ctx *ctx, ns_str ref_path,
                                              ns_str lib_path, ns_str lib_fallback_path) {
    return ns_ssa_build_with_runtime_paths_options(ctx, ref_path, lib_path, lib_fallback_path, true);
}

ns_code_loc ns_ssa_inst_loc(ns_ssa_module *m, ns_ssa_inst *inst) {
    ns_ast_ctx *ctx = m ? m->ctx : ns_null;
    if (ctx && inst->ast >= 0 && inst->ast < (i32)ns_array_length(ctx->nodes)) {
        return ns_ast_state_loc(ctx, ctx->nodes[inst->ast].state);
    }
    if (ctx && inst->token.line > 0) return ns_ctx_loc(ctx, inst->token.line, 0);
    return (ns_code_loc){0};
}

ns_str ns_ssa_assert_loc(ns_ssa_module *m, ns_ssa_inst *inst) {
    ns_code_loc loc = ns_ssa_inst_loc(m, inst);
    if (loc.f.len <= 0 || loc.l <= 0) return ns_str_null;
#ifdef NS_INCREMENTAL_DARWIN
    // Drop only the ephemeral staging prefix from assertion diagnostics.
    const char *stage = getenv("NS_DEV_STAGE");
    if (stage && ns_inc_dir()) {
        i32 n = (i32)strlen(stage);
        if (n && loc.f.len > n + 5 && !memcmp(loc.f.data, stage, n) &&
            !memcmp(loc.f.data + n, "/src/", 5)) {
            loc.f.data += n + 1;
            loc.f.len -= n + 1;
        }
    }
#endif
    i32 cap = loc.f.len + 16;
    i8 *data = ns_malloc((szt)cap);
    i32 n = snprintf((char *)data, (szt)cap, "%.*s:%d", loc.f.len, loc.f.data, loc.l);
    return ns_str_range(data, n);
}

typedef struct ns_native_strtab_slot {
    u64 hash;
    i32 id_plus_one;
} ns_native_strtab_slot;

typedef struct ns_native_strtab {
    char **strings;
    i32 *lengths;
    ns_native_strtab_slot *slots;
    szt capacity;
} ns_native_strtab;

static void ns_native_strtab_grow(ns_native_strtab *tab) {
    szt capacity = tab->capacity ? tab->capacity * 2 : 16;
    ns_native_strtab_slot *slots = ns_malloc(capacity * sizeof(*slots));
    memset(slots, 0, capacity * sizeof(*slots));
    for (szt i = 0; i < tab->capacity; ++i) {
        ns_native_strtab_slot slot = tab->slots[i];
        if (!slot.id_plus_one) continue;
        szt index = (szt)slot.hash & (capacity - 1);
        while (slots[index].id_plus_one) index = (index + 1) & (capacity - 1);
        slots[index] = slot;
    }
    ns_free(tab->slots);
    tab->slots = slots;
    tab->capacity = capacity;
}

// Takes ownership of value. Append order determines IDs, including after a
// grow. The index stays at most half full so every probe reaches an empty slot.
static i32 ns_native_strtab_intern(ns_native_strtab *tab, ns_str value) {
    szt count = ns_array_length(tab->strings);
    if (count >= tab->capacity / 2) ns_native_strtab_grow(tab);
    u64 hash = 14695981039346656037ULL;
    for (i32 i = 0; i < value.len; ++i) {
        hash = (hash ^ (u8)value.data[i]) * 1099511628211ULL;
    }
    szt mask = tab->capacity - 1;
    szt index = (szt)hash & mask;
    while (tab->slots[index].id_plus_one) {
        i32 id = tab->slots[index].id_plus_one - 1;
        if (tab->slots[index].hash == hash && tab->lengths[id] == value.len &&
            memcmp(tab->strings[id], value.data, (szt)value.len) == 0) {
            ns_str_free(value);
            return id;
        }
        index = (index + 1) & mask;
    }
    ns_array_push(tab->strings, (char *)value.data);
    ns_array_push(tab->lengths, value.len);
    tab->slots[index] = (ns_native_strtab_slot){hash, (i32)count + 1};
    return (i32)count;
}

void ns_ssa_native_strtab(ns_ssa_module *m, char ***strings, i32 **lengths, i32 *count) {
    ns_native_strtab tab = {0};
    ns_bool debug = getenv("NS_DEBUG_SESSION") != ns_null;
    for (i32 i = 0, nf = (i32)ns_array_length(m->fns); i < nf; ++i) {
        ns_ssa_fn *fn = &m->fns[i];
        for (i32 j = 0, ni = (i32)ns_array_length(fn->insts); j < ni; ++j) {
            ns_ssa_inst *inst = &fn->insts[j];
            inst->debug_location = -1;
            if (debug || inst->op == NS_SSA_OP_ASSERT) {
                ns_str loc = ns_ssa_assert_loc(m, inst);
                i32 id = loc.len > 0 ? ns_native_strtab_intern(&tab, loc) : -1;
                if (debug) inst->debug_location = id;
                if (inst->op == NS_SSA_OP_ASSERT) inst->c = id;
            }
            if (inst->op == NS_SSA_OP_CONST && ns_type_is(inst->type, NS_TYPE_STRING)) {
                inst->c = ns_native_strtab_intern(&tab, ns_str_unescape(inst->name));
            }
        }
    }
    ns_free(tab.slots);
    *strings = tab.strings;
    *lengths = tab.lengths;
    *count = (i32)ns_array_length(tab.strings);
}

ns_return_bool ns_ssa_write_native_strtab(ns_str path, char **strings, const i32 *lens, i32 n) {
    ns_code_loc loc = {.f = path};
    FILE *f = fopen(path.data, "w");
    if (!f) return ns_return_error(bool, loc, NS_ERR_RUNTIME, "failed to open native string table");
    fprintf(f, "void ns_rt_set_strtab(const char **tab, const int *lens, int n);\n");
    fprintf(f, "static const char *ns_rt_strtab_data[] = {\n");
    if (n == 0) fprintf(f, "    \"\"\n");
    // Three-digit octal escapes keep following ASCII digits separate.
    for (i32 i = 0; i < n; ++i) {
        fprintf(f, "    \"");
        for (i32 k = 0; k < lens[i]; ++k) {
            unsigned char ch = (unsigned char)strings[i][k];
            if (ch == '\\' || ch == '"' || ch == '?') fprintf(f, "\\%c", ch);
            else if (ch == '\n') fputs("\\n", f);
            else if (ch == '\t') fputs("\\t", f);
            else if (ch < 32 || ch > 126) fprintf(f, "\\%03o", ch);
            else fputc(ch, f);
        }
        fprintf(f, "\",\n");
    }
    fprintf(f, "};\nstatic const int ns_rt_strlen_data[] = {");
    if (n == 0) fprintf(f, "0");
    for (i32 i = 0; i < n; ++i) fprintf(f, "%s%d", i ? ", " : "", lens[i]);
    fprintf(f, "};\n");
    fprintf(f, "static void ns_rt_strtab_ctor(void) __attribute__((constructor));\n");
    fprintf(f, "static void ns_rt_strtab_ctor(void) { ns_rt_set_strtab(ns_rt_strtab_data, ns_rt_strlen_data, %d); }\n", n);
    ns_bool failed = ferror(f) != 0;
    if (fclose(f) != 0 || failed) {
        return ns_return_error(bool, loc, NS_ERR_RUNTIME, "failed to write native string table");
    }
    return ns_return_ok(bool, true);
}

ns_return_ptr ns_ssa_build(ns_ast_ctx *ctx) {
    return ns_ssa_build_with_runtime_paths(ctx, ns_str_null, ns_str_null, ns_str_null);
}

static void ns_ssa_fn_free(ns_ssa_fn *fn) {
    if (fn->cached_ir) {
        for (i32 i = 0; i < (i32)ns_array_length(fn->blocks); ++i)
            if (fn->blocks[i].detached_order) ns_array_free(fn->blocks[i].insts);
        if (fn->detached_insts) ns_array_free(fn->insts);
        return;
    }
    for (i32 bi = 0, bl = (i32)ns_array_length(fn->blocks); bi < bl; ++bi) {
        ns_array_free(fn->blocks[bi].insts);
        ns_array_free(fn->blocks[bi].preds);
        ns_array_free(fn->blocks[bi].succs);
    }
    ns_array_free(fn->blocks);
    for (i32 ii = 0, il = (i32)ns_array_length(fn->insts); ii < il; ++ii) {
        ns_array_free(fn->insts[ii].phi_edges);
    }
    ns_array_free(fn->insts);
    ns_array_free(fn->params);
}

void ns_ssa_module_free(ns_ssa_module *m) {
    if (!m) return;
    for (i32 i = 0, l = (i32)ns_array_length(m->fns); i < l; ++i)
        ns_ssa_fn_free(&m->fns[i]);
#ifdef NS_INCREMENTAL_DARWIN
    ns_front_free(m->front);
#endif
    ns_array_free(m->fns);
    for (i32 i = 0, l = (i32)ns_array_length(m->imports); i < l; ++i) {
        ns_array_free(m->imports[i].params);
    }
    ns_array_free(m->imports);
    ns_array_free(m->globals);
    for (i32 i = 0, l = (i32)ns_array_length(m->shaders); i < l; ++i) {
        ns_array_free(m->shaders[i].wgsl.data);
        ns_array_free(m->shaders[i].vertex_offsets);
        ns_array_free(m->shaders[i].vertex_sizes);
    }
    ns_array_free(m->shaders);
    for (i32 i = 0, l = (i32)ns_array_length(m->owned_strings); i < l; ++i) {
        ns_free(m->owned_strings[i].data);
    }
    ns_array_free(m->owned_strings);
    ns_free(m);
}

static void ns_ssa_print_value(i32 v) {
    if (v >= 0) {
        printf(ns_color_wrn "n%d" ns_color_nil, v);
    } else {
        printf(ns_color_log "void" ns_color_nil);
    }
}

static ns_str ns_ssa_type_to_str(ns_type t) {
    switch (t.type) {
    case NS_TYPE_I8: return ns_str_cstr("i8");
    case NS_TYPE_I16: return ns_str_cstr("i16");
    case NS_TYPE_I32: return ns_str_cstr("i32");
    case NS_TYPE_I64: return ns_str_cstr("i64");
    case NS_TYPE_U8: return ns_str_cstr("u8");
    case NS_TYPE_U16: return ns_str_cstr("u16");
    case NS_TYPE_U32: return ns_str_cstr("u32");
    case NS_TYPE_U64: return ns_str_cstr("u64");
    case NS_TYPE_FP4: return ns_str_cstr("fp4");
    case NS_TYPE_F32: return ns_str_cstr("f32");
    case NS_TYPE_F64: return ns_str_cstr("f64");
    case NS_TYPE_BOOL: return ns_str_cstr("bool");
    case NS_TYPE_TYPE: return ns_str_cstr("type");
    case NS_TYPE_STRING: return ns_str_cstr("str");
    case NS_TYPE_VOID: return ns_str_cstr("void");
    default: return ns_str_cstr("unknown");
    }
}

static ns_bool ns_ssa_is_binary_op(ns_ssa_op op) {
    switch (op) {
    case NS_SSA_OP_ADD:
    case NS_SSA_OP_SUB:
    case NS_SSA_OP_MUL:
    case NS_SSA_OP_DIV:
    case NS_SSA_OP_MOD:
    case NS_SSA_OP_SHL:
    case NS_SSA_OP_SHR:
    case NS_SSA_OP_BAND:
    case NS_SSA_OP_BOR:
    case NS_SSA_OP_BXOR:
    case NS_SSA_OP_AND:
    case NS_SSA_OP_OR:
    case NS_SSA_OP_EQ:
    case NS_SSA_OP_NE:
    case NS_SSA_OP_LT:
    case NS_SSA_OP_LE:
    case NS_SSA_OP_GT:
    case NS_SSA_OP_GE:
        return true;
    default:
        return false;
    }
}

static void ns_ssa_print_inst_detail(ns_ssa_inst *inst) {
    switch (inst->op) {
    case NS_SSA_OP_PARAM:
        if (inst->c >= 0) {
            printf(ns_color_ign "name=" ns_color_nil "%.*s " ns_color_ign "index=" ns_color_nil "%d", inst->name.len, inst->name.data, inst->c);
        } else {
            printf(ns_color_ign "symbol=" ns_color_nil "%.*s", inst->name.len, inst->name.data);
        }
        break;
    case NS_SSA_OP_CONST:
        printf(ns_color_ign "literal=" ns_color_nil "%.*s", inst->name.len, inst->name.data);
        break;
    case NS_SSA_OP_COPY:
        printf(ns_color_ign "src=" ns_color_nil);
        ns_ssa_print_value(inst->a);
        if (inst->name.len > 0) {
            printf(" " ns_color_ign "name=" ns_color_nil "%.*s", inst->name.len, inst->name.data);
        }
        break;
    case NS_SSA_OP_PHI:
        printf(ns_color_ign "incoming0=" ns_color_nil);
        ns_ssa_print_value(inst->a);
        printf(" " ns_color_ign "incoming1=" ns_color_nil);
        ns_ssa_print_value(inst->b);
        if (inst->name.len > 0) {
            printf(" " ns_color_ign "name=" ns_color_nil "%.*s", inst->name.len, inst->name.data);
        }
        break;
    case NS_SSA_OP_CAST:
        printf(ns_color_ign "value=" ns_color_nil);
        ns_ssa_print_value(inst->a);
        break;
    case NS_SSA_OP_CALL:
        printf(ns_color_ign "callee=" ns_color_nil);
        ns_ssa_print_value(inst->a);
        if (inst->module.len > 0) {
            printf(" " ns_color_ign "module=" ns_color_nil "%.*s", inst->module.len, inst->module.data);
        }
        if (inst->name.len > 0) {
            printf(" " ns_color_ign "name=" ns_color_nil "%.*s", inst->name.len, inst->name.data);
        }
        printf(" " ns_color_ign "arg_count=" ns_color_nil "%d", inst->c);
        break;
    case NS_SSA_OP_ARG:
        printf(ns_color_ign "value=" ns_color_nil);
        ns_ssa_print_value(inst->a);
        break;
    case NS_SSA_OP_MEMBER:
        printf(ns_color_ign "object=" ns_color_nil);
        ns_ssa_print_value(inst->a);
        printf(" " ns_color_ign "field=" ns_color_nil);
        ns_ssa_print_value(inst->b);
        break;
    case NS_SSA_OP_INDEX:
        printf(ns_color_ign "table=" ns_color_nil);
        ns_ssa_print_value(inst->a);
        printf(" " ns_color_ign "index=" ns_color_nil);
        ns_ssa_print_value(inst->b);
        break;
    case NS_SSA_OP_NEG:
    case NS_SSA_OP_NOT:
    case NS_SSA_OP_ASSERT:
    case NS_SSA_OP_RET:
        printf(ns_color_ign "value=" ns_color_nil);
        ns_ssa_print_value(inst->a);
        break;
    case NS_SSA_OP_BR:
        printf(ns_color_ign "cond=" ns_color_nil);
        ns_ssa_print_value(inst->a);
        printf(" " ns_color_ign "then=" ns_color_nil ns_color_cmt "b%d" ns_color_nil, inst->target0);
        printf(" " ns_color_ign "else=" ns_color_nil ns_color_cmt "b%d" ns_color_nil, inst->target1);
        break;
    case NS_SSA_OP_JMP:
        printf(ns_color_ign "target=" ns_color_nil ns_color_cmt "b%d" ns_color_nil, inst->target0);
        break;
    case NS_SSA_OP_TRAP:
        if (inst->a >= 0 || inst->b >= 0) {
            printf(ns_color_ign "a=" ns_color_nil);
            ns_ssa_print_value(inst->a);
            printf(" " ns_color_ign "b=" ns_color_nil);
            ns_ssa_print_value(inst->b);
        }
        break;
    default:
        if (ns_ssa_is_binary_op(inst->op)) {
            printf(ns_color_ign "lhs=" ns_color_nil);
            ns_ssa_print_value(inst->a);
            printf(" " ns_color_ign "rhs=" ns_color_nil);
            ns_ssa_print_value(inst->b);
        } else if (inst->a >= 0 || inst->b >= 0 || inst->c >= 0) {
            printf(ns_color_ign "a=" ns_color_nil "%d " ns_color_ign "b=" ns_color_nil "%d " ns_color_ign "c=" ns_color_nil "%d", inst->a, inst->b, inst->c);
        }
        break;
    }
}

void ns_ssa_print(ns_ssa_module *m) {
    if (!m) return;
    for (i32 fi = 0, fl = (i32)ns_array_length(m->fns); fi < fl; ++fi) {
        ns_ssa_fn *fn = &m->fns[fi];
        printf(ns_color_log "fn " ns_color_nil "%.*s " ns_color_ign "(ast=%d)" ns_color_nil "\n", fn->name.len, fn->name.data, fn->ast);
        for (i32 bi = 0, bl = (i32)ns_array_length(fn->blocks); bi < bl; ++bi) {
            ns_ssa_block *bb = &fn->blocks[bi];
            printf("  " ns_color_cmt "b%d:" ns_color_nil "\n", bb->id);
            for (i32 ii = 0, il = (i32)ns_array_length(bb->insts); ii < il; ++ii) {
                ns_ssa_inst *inst = &fn->insts[bb->insts[ii]];
                ns_str op = ns_ssa_op_to_string(inst->op);
                printf("    ");
                if (inst->dst >= 0) printf(ns_color_wrn "n%d" ns_color_nil " = ", inst->dst);
                printf(ns_color_log "%.*s" ns_color_nil " ", op.len, op.data);
                ns_ssa_print_inst_detail(inst);
                if (inst->op == NS_SSA_OP_PARAM) {
                    ns_str type_name = ns_ssa_type_to_str(inst->type);
                    printf(" " ns_color_ign "type=" ns_color_nil "%.*s", type_name.len, type_name.data);
                }
                printf(" " ns_color_ign "(ast=%d)" ns_color_nil "\n", inst->ast);
            }
        }
    }
}
