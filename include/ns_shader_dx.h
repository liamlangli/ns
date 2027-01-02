// Private to ns_shader.c. SM5 and SM6 optimizers normally inline every
// callee. For large scalar kernels retain the call graph as a compact
// per-thread program. See nsc/shader_dx.ns for the self-hosted emitter.
// Only the body is replaced. Resource collection and all ordinary shader
// validation have already run by the time we try this specialization.
#pragma once

enum { NS_DX_MIN_BRANCHES = 256, NS_DX_WORDS = 4096 * 4, NS_DX_OPS = 64, NS_DX_SLOTS = 4096 };

typedef struct {
    i32 reg; // negative for a constant
    u32 bits;
    ns_type t;
} ns_dx_value;

typedef struct {
    ns_str name;
    ns_dx_value v;
} ns_dx_local;

typedef struct {
    ns_symbol *fn;
    i32 pc, peak;
} ns_dx_function;

typedef struct {
    ns_shader_emit *e;
    ns_dx_local *locals;
    ns_dx_function *functions;
    ns_type result;
    i32 size, peak, breaks, continues;
    ns_bool entry, unsupported, local_arrays;
    ns_ast_t *first_stmt;
    ns_bool reused, retry;
    i32 pc, ops;
    u32 words[NS_DX_WORDS];
    char cases[NS_DX_OPS][96];
} ns_dx_ctx;

static ns_dx_value ns_dx_expr(ns_dx_ctx *c, i32 id, i32 dst);
static void ns_dx_stmt(ns_dx_ctx *c, i32 id);

static ns_dx_value ns_dx_imm(u32 x) { return (ns_dx_value){-1, x, ns_type_i32}; }

static ns_dx_value ns_dx_skip(ns_dx_ctx *c) {
    c->unsupported = true;
    return ns_dx_imm(0);
}

static ns_bool ns_dx_scalar(ns_type t) {
    return !ns_type_is_array(t) && (ns_type_is(t, NS_TYPE_I32) || ns_type_is(t, NS_TYPE_U32) ||
                                    ns_type_is(t, NS_TYPE_F32) || ns_type_is(t, NS_TYPE_BOOL));
}

static i32 ns_dx_width(ns_dx_ctx *c, ns_type t) {
    if (ns_dx_scalar(t)) return 1;
    if (ns_type_is(t, NS_TYPE_VOID)) return 0;
    if (!ns_type_is_array(t) && ns_type_is(t, NS_TYPE_STRUCT)) {
        ns_symbol *s = &c->e->vm->symbols[ns_type_index(t)];
        if (ns_shader_is_simd(s)) c->unsupported = true;
        i32 n = (i32)ns_array_length(s->st.fields);
        for (i32 i = 0; i < n; i++) {
            if (!ns_dx_scalar(s->st.fields[i].t)) c->unsupported = true;
        }
        return n;
    }
    c->unsupported = true;
    return 0;
}

static i32 ns_dx_alloc(ns_dx_ctx *c, i32 n) {
    i32 reg = c->size;
    if (n < 0 || n > NS_DX_SLOTS - reg) c->unsupported = true;
    else c->size += n;
    if (c->size > c->peak) c->peak = c->size;
    return reg;
}

static ns_dx_value ns_dx_out(ns_dx_ctx *c, i32 reg, ns_type t) {
    if (reg < 0) reg = ns_dx_alloc(c, ns_dx_width(c, t));
    return (ns_dx_value){reg, 0, t};
}

// Opcode:6, immediate:1, wide:1, then either three 8-bit operands or
// two 12-bit registers and a second word for the right-hand operand.
static void ns_dx_emit(ns_dx_ctx *c, const char *op, i32 dst, i32 lhs, ns_dx_value rhs) {
    if (c->unsupported) return;
    u32 y = rhs.reg < 0 ? rhs.bits : (u32)rhs.reg;
    ns_bool wide = dst > 255 || lhs > 255 || y > 255;
    i32 tag = 0;
    while (tag < c->ops && strcmp(c->cases[tag], op)) ++tag;
    if (tag >= NS_DX_OPS || c->pc + 1 + (i32)wide > NS_DX_WORDS || dst < 0 || lhs < 0 ||
        dst >= NS_DX_SLOTS || lhs >= NS_DX_SLOTS || strlen(op) >= sizeof(c->cases[0])) {
        c->unsupported = true;
        return;
    }
    if (tag == c->ops) memcpy(c->cases[c->ops++], op, strlen(op) + 1);
    u32 w = (u32)tag | (rhs.reg < 0 ? 64u : 0u) | ((u32)dst << 8);
    if (wide) {
        c->words[c->pc++] = w | 128u | ((u32)lhs << 20);
        c->words[c->pc++] = y;
    } else {
        c->words[c->pc++] = w | ((u32)lhs << 16) | (y << 24);
    }
}

// A forward target is a chain of outstanding branches until bound.
// Short branches store the target in the unused upper half-word.
static i32 ns_dx_jump(ns_dx_ctx *c, const char *test, i32 reg, i32 chain) {
    char op[64];
    i32 pos = c->pc;
    snprintf(op, sizeof(op), "%spc=%s;", test, reg < 256 ? "int(w>>16)" : "y");
    ns_dx_emit(c, op, reg, 0, ns_dx_imm(0));
    if (c->unsupported) return 0;
    if (reg < 256) c->words[pos] |= (u32)chain << 16;
    else c->words[pos + 1] = (u32)chain;
    return pos + 1;
}

static void ns_dx_patch(ns_dx_ctx *c, i32 link) {
    while (link > 0) {
        u32 *p = &c->words[link - 1];
        if (*p & 128u) {
            link = (i32)p[1];
            p[1] = (u32)c->pc;
        } else {
            link = (i32)(*p >> 16);
            *p = (*p & 65535u) | ((u32)c->pc << 16);
        }
    }
}

static void ns_dx_move(ns_dx_ctx *c, i32 dst, ns_dx_value x) {
    if (dst == x.reg) return;
    i32 n = ns_dx_width(c, x.t);
    if (n == 1) ns_dx_emit(c, "r[d]=y;", dst, 0, x);
    if (n > 1) {
        const char *copy = (n & 1) ? "[loop] for(int i=0;i<y;++i)r[d+i]=r[a+i];"
                                  : "[loop] for(int i=0;i<y;i+=2){r[d+i]=r[a+i];r[d+i+1]=r[a+i+1];}";
        ns_dx_emit(c, copy, dst, x.reg, ns_dx_imm((u32)n));
    }
}

static i32 ns_dx_reg(ns_dx_ctx *c, ns_dx_value v) {
    if (v.reg >= 0) return v.reg;
    i32 reg = ns_dx_alloc(c, 1);
    ns_dx_move(c, reg, v);
    return reg;
}

static ns_dx_value ns_dx_cast(ns_dx_ctx *c, ns_dx_value x, ns_type t) {
    if (x.t.type == t.type && x.t.index == t.index) return x;
    if (!ns_dx_scalar(x.t) || !ns_dx_scalar(t)) return ns_dx_skip(c);
    const char *op = ns_null;
    if (ns_type_is(t, NS_TYPE_F32))
        op = ns_type_is(x.t, NS_TYPE_U32) ? "r[d]=asint(float(asuint(y)));" : "r[d]=asint(float(y));";
    else if (ns_type_is(t, NS_TYPE_BOOL))
        op = ns_type_is(x.t, NS_TYPE_F32) ? "r[d]=int(asfloat(y)!=0.0);" : "r[d]=int(y!=0);";
    else if (ns_type_is(x.t, NS_TYPE_F32))
        op = ns_type_is(t, NS_TYPE_U32) ? "r[d]=asint(uint(asfloat(y)));" : "r[d]=int(asfloat(y));";
    if (!op) return (ns_dx_value){x.reg, x.bits, t};
    ns_dx_value v = ns_dx_out(c, -1, t);
    ns_dx_emit(c, op, v.reg, 0, x);
    return v;
}

static ns_dx_value ns_dx_primary(ns_dx_ctx *c, i32 id, ns_token_t tok) {
    ns_shader_emit *e = c->e;
    if (tok.type == NS_TOKEN_TRUE || tok.type == NS_TOKEN_FALSE)
        return (ns_dx_value){-1, tok.type == NS_TOKEN_TRUE, ns_type_bool};
    ns_type t = tok.suffix == NS_NUM_SUFFIX_U32 ? ns_type_u32 : ns_type_i32;
    if (tok.type == NS_TOKEN_IDENTIFIER) {
        for (i32 i = (i32)ns_array_length(c->locals) - 1; i >= 0; --i) {
            if (!ns_str_equals(c->locals[i].name, tok.val)) continue;
            if (i == 0 && c->reused) c->retry = true;
            return c->locals[i].v;
        }
        ns_symbol *s = ns_shader_lit_symbol(e, tok.val);
        if (!s || !ns_dx_scalar(s->val.t)) return ns_dx_skip(c);
        t = s->val.t;
        if (ns_type_is(t, NS_TYPE_BOOL)) return (ns_dx_value){-1, s->val.b, t};
        if (!ns_type_is_float(t)) {
            i64 val;
            if (!ns_shader_const_integer(e->vm, s->val, &val)) return ns_dx_skip(c);
            return (ns_dx_value){-1, (u32)val, t};
        }
    }
    if (tok.type == NS_TOKEN_FLT_LITERAL || ns_type_is_float(t)) {
        f64 val;
        if (!ns_shader_try_const_f64(e, id, &val)) return ns_dx_skip(c);
        f32 f = (f32)val;
        u32 bits;
        memcpy(&bits, &f, sizeof(bits));
        return (ns_dx_value){-1, bits, ns_type_f32};
    }
    i64 val;
    if (!ns_shader_try_const_i64(e, id, &val)) return ns_dx_skip(c);
    return (ns_dx_value){-1, (u32)val, t};
}

static ns_dx_value ns_dx_buffer(ns_dx_ctx *c, ns_ast_t *call, ns_str name, i32 dst) {
    ns_shader_emit *e = c->e;
    i32 slot = -1;
    if (ns_return_is_error(ns_shader_storage_buffer_index(e, call->next, &slot, ns_shader_loc(e, call)))) return ns_dx_skip(c);
    i32 index = e->ctx->nodes[call->next].next;
    ns_dx_value address = ns_dx_expr(c, index, -1);
    ns_type t = ns_str_equals_STR(name, "shader_buffer_f32") || ns_str_equals_STR(name, "kernel_buffer_store_f32")
                    ? ns_type_f32 : ns_type_i32;
    char op[96];
    if (ns_str_equals_STR(name, "shader_buffer_i32") || ns_str_equals_STR(name, "shader_buffer_f32")) {
        ns_dx_value out = ns_dx_out(c, dst, t);
        snprintf(op, sizeof(op), "r[d]=asint(ns_storage_buffer_%d.Load(4*y));", slot);
        ns_dx_emit(c, op, out.reg, 0, address);
        return out;
    }
    if (!ns_str_equals_STR(name, "kernel_buffer_store_i32") && !ns_str_equals_STR(name, "kernel_buffer_store_f32"))
        return ns_dx_skip(c);
    ns_dx_value v = ns_dx_cast(c, ns_dx_expr(c, e->ctx->nodes[index].next, -1), t);
    snprintf(op, sizeof(op), "ns_storage_buffer_%d.Store(4*r[a],asuint(y));", slot);
    ns_dx_emit(c, op, 0, ns_dx_reg(c, address), v);
    return (ns_dx_value){-1, 0, ns_type_void};
}

static ns_dx_value ns_dx_call(ns_dx_ctx *c, ns_ast_t *n, i32 dst) {
    ns_shader_emit *e = c->e;
    ns_ast_t *callee = &e->ctx->nodes[n->call_expr.callee];
    if (callee->type != NS_AST_PRIMARY_EXPR) return ns_dx_skip(c);
    ns_str name = ns_shader_intrinsic_name(callee->primary_expr.token.val);
    if (ns_str_equals_STR(name, "shader_global_id_x")) {
        ns_dx_value v = ns_dx_out(c, dst, ns_type_i32);
        ns_dx_emit(c, "r[d]=int(ns_gid.x);", v.reg, 0, ns_dx_imm(0));
        return v;
    }
    if (ns_str_starts_with(name, ns_str_cstr("shader_buffer_")) ||
        ns_str_starts_with(name, ns_str_cstr("kernel_buffer_store_"))) return ns_dx_buffer(c, n, name, dst);
    if (ns_str_equals_STR(name, "f32_bits") || ns_str_equals_STR(name, "f32_from_bits")) {
        ns_dx_value x = ns_dx_expr(c, n->next, dst);
        x.t = ns_str_equals_STR(name, "f32_bits") ? ns_type_u32 : ns_type_f32;
        return x;
    }
    ns_symbol *fn = ns_shader_callee(e, n, name);
    i32 i = (i32)ns_array_length(c->functions) - 1;
    while (i >= 0 && c->functions[i].fn != fn) --i;
    if (i < 0 || n->call_expr.arg_count != (i32)ns_array_length(fn->fn.args) || n->call_expr.arg_count > 64)
        return ns_dx_skip(c);
    ns_dx_function f = c->functions[i];
    // Evaluate each argument into its final slot, then discard that
    // expression's scratch before the next argument or nested call.
    i32 base = ns_dx_alloc(c, 2);
    i32 p = n->next;
    for (i32 k = 0; k < n->call_expr.arg_count; k++) {
        ns_type t = fn->fn.args[k].val.t;
        i32 reg = ns_dx_alloc(c, ns_dx_width(c, t));
        i32 mark = c->size;
        ns_dx_move(c, reg, ns_dx_cast(c, ns_dx_expr(c, p, reg), t));
        c->size = mark;
        p = e->ctx->nodes[p].next;
    }
    // A callee saves the caller base and return PC before the parameters.
    // Only its result, starting at the first parameter, survives the call.
    c->size = base;
    ns_dx_alloc(c, f.peak);
    ns_dx_emit(c, "r[d]=b; r[d+1]=pc; b=d; pc=y;", base, 0, ns_dx_imm((u32)f.pc));
    c->size = base + 2;
    return ns_dx_out(c, -1, fn->fn.ret);
}

static ns_dx_value ns_dx_struct(ns_dx_ctx *c, ns_ast_t *n) {
    ns_shader_emit *e = c->e;
    i32 id = ns_shader_struct_index(e->vm, n->desig_expr.name.val);
    if (id < 0) return ns_dx_skip(c);
    ns_symbol *s = &e->vm->symbols[id];
    i32 width = ns_dx_width(c, s->st.st.t);
    if (width != n->desig_expr.count || width > 64) return ns_dx_skip(c);
    ns_dx_value v = ns_dx_out(c, -1, s->st.st.t);
    i32 mark = c->size, p = n->next;
    for (i32 k = 0; k < width; ++k) {
        ns_ast_t *field = &e->ctx->nodes[p];
        i32 j = k;
        if (!n->desig_expr.positional) {
            for (j = 0; j < width && !ns_str_equals(s->st.fields[j].name, field->field_def.name.val); ++j) {}
            if (j == width) return ns_dx_skip(c);
        }
        ns_dx_value x = ns_dx_expr(c, field->field_def.expr, v.reg + j);
        ns_dx_move(c, v.reg + j, ns_dx_cast(c, x, s->st.fields[j].t));
        c->size = mark;
        p = field->next;
    }
    return v;
}

static ns_dx_value ns_dx_assign(ns_dx_ctx *c, i32 lhs, i32 rhs) {
    ns_ast_ctx *ctx = c->e->ctx;
    ns_ast_t *n = &ctx->nodes[ns_shader_unwrap_expr(ctx, lhs)];
    if (n->type == NS_AST_INDEX_EXPR) {
        ns_dx_value arr = ns_dx_expr(c, n->index_expr.table, -1);
        i32 idx = ns_dx_reg(c, ns_dx_expr(c, n->index_expr.expr, -1));
        ns_dx_value x = ns_dx_cast(c, ns_dx_expr(c, rhs, -1), arr.t);
        ns_dx_emit(c, "r[d+r[a]]=y;", arr.reg, idx, x);
        return x;
    }
    ns_dx_value v = ns_dx_expr(c, lhs, -1);
    if (v.reg < 0) return ns_dx_skip(c);
    ns_dx_move(c, v.reg, ns_dx_cast(c, ns_dx_expr(c, rhs, v.reg), v.t));
    return v;
}

// Frame slots 0 and 1 belong to the call stack and cannot be expression
// destinations. A comparison targeting either slot consumes the following
// jump when its result matches that bit, otherwise it skips the jump.
static void ns_dx_compare(ns_dx_ctx *c, const char *expr, i32 dst, i32 lhs, ns_dx_value rhs) {
    char code[128];
    snprintf(code, sizeof(code), "int v=int(%s);if(d>b+1)r[d]=v;else pc=v==d-b?int(ns_word(pc)>>16):pc+1;", expr);
    ns_dx_emit(c, code, dst, lhs, rhs);
}

static ns_dx_value ns_dx_binary(ns_dx_ctx *c, ns_ast_t *n, i32 dst) {
    ns_token_t tok = n->binary_expr.op;
    ns_str op = tok.val;
    i32 l = n->binary_expr.left, r = n->binary_expr.right;
    if (ns_str_equals_STR(op, "=")) return ns_dx_assign(c, l, r);
    ns_bool cmp = tok.type == NS_TOKEN_EQ_OP || tok.type == NS_TOKEN_REL_OP;
    if (op.len < 1 || op.len > 2 || (!cmp && op.data[op.len - 1] == '=')) return ns_dx_skip(c);
    ns_dx_value x = ns_dx_expr(c, l, -1);
    if (ns_str_equals_STR(op, "&&") || ns_str_equals_STR(op, "||")) {
        ns_dx_value v = ns_dx_out(c, -1, ns_type_bool);
        ns_dx_move(c, v.reg, x);
        i32 done = ns_dx_jump(c, ns_str_equals_STR(op, "&&") ? "if(r[d]==0)" : "if(r[d]!=0)", v.reg, 0);
        ns_dx_move(c, v.reg, ns_dx_expr(c, r, v.reg));
        ns_dx_patch(c, done);
        return v;
    }
    ns_dx_value y = ns_dx_expr(c, r, -1);
    if (!ns_dx_scalar(x.t) || !ns_dx_scalar(y.t)) return ns_dx_skip(c);
    ns_type t = x.t;
    if (!ns_str_equals_STR(op, "<<") && !ns_str_equals_STR(op, ">>")) {
        if (ns_type_is(y.t, NS_TYPE_F32) || (ns_type_is(t, NS_TYPE_I32) && ns_type_is(y.t, NS_TYPE_U32))) t = y.t;
        x = ns_dx_cast(c, x, t);
        y = ns_dx_cast(c, y, t);
    }
    const char *read = "";
    if (ns_type_is(t, NS_TYPE_F32)) read = "asfloat";
    if (ns_type_is(t, NS_TYPE_U32) && (cmp || ns_str_equals_STR(op, "/") || ns_str_equals_STR(op, "%") || ns_str_equals_STR(op, ">>")))
        read = "asuint";
    char expr[48];
    if (*read) snprintf(expr, sizeof(expr), "%s(r[a])%.*s%s(y)", read, op.len, op.data, read);
    else snprintf(expr, sizeof(expr), "r[a]%.*sy", op.len, op.data);
    ns_dx_value v = ns_dx_out(c, dst, cmp ? ns_type_bool : t);
    if (cmp) {
        ns_dx_compare(c, expr, v.reg, ns_dx_reg(c, x), y);
        return v;
    }
    const char *cast = ns_type_is(v.t, NS_TYPE_F32) || ns_type_is(v.t, NS_TYPE_U32) ? "asint" : "int";
    char code[96];
    snprintf(code, sizeof(code), "r[d]=%s(%s);", cast, expr);
    ns_dx_emit(c, code, v.reg, ns_dx_reg(c, x), y);
    return v;
}

static ns_dx_value ns_dx_expr(ns_dx_ctx *c, i32 id, i32 dst) {
    if (!id || c->unsupported) return ns_dx_skip(c);
    ns_shader_emit *e = c->e;
    id = ns_shader_unwrap_expr(e->ctx, id);
    ns_ast_t *n = &e->ctx->nodes[id];
    switch (n->type) {
    case NS_AST_PRIMARY_EXPR: return ns_dx_primary(c, id, n->primary_expr.token);
    case NS_AST_CALL_EXPR: return ns_dx_call(c, n, dst);
    case NS_AST_DESIG_EXPR: return ns_dx_struct(c, n);
    case NS_AST_BINARY_EXPR: return ns_dx_binary(c, n, dst);
    case NS_AST_CAST_EXPR: {
        ns_type t = ns_shader_infer(e, id);
        return ns_dx_cast(c, ns_dx_expr(c, n->cast_expr.expr, -1), t);
    }
    case NS_AST_UNARY_EXPR: {
        ns_dx_value x = ns_dx_expr(c, n->unary_expr.expr, -1);
        ns_str op = n->unary_expr.op.val;
        if (ns_str_equals_STR(op, "-") && x.reg < 0) {
            x.bits = ns_type_is(x.t, NS_TYPE_F32) ? x.bits ^ 0x80000000u : 0u - x.bits;
            return x;
        }
        const char *code;
        if (ns_str_equals_STR(op, "-")) code = ns_type_is(x.t, NS_TYPE_F32) ? "r[d]=asint(-asfloat(y));" : "r[d]=int(-y);";
        else if (ns_str_equals_STR(op, "!")) code = "r[d]=int(!y);";
        else if (ns_str_equals_STR(op, "~")) code = "r[d]=int(~y);";
        else return ns_dx_skip(c);
        ns_dx_value v = ns_dx_out(c, dst, x.t);
        ns_dx_emit(c, code, v.reg, 0, x);
        return v;
    }
    case NS_AST_MEMBER_EXPR: {
        ns_dx_value obj = ns_dx_expr(c, n->member_expr.left, -1);
        if (!ns_type_is(obj.t, NS_TYPE_STRUCT)) return ns_dx_skip(c);
        ns_symbol *s = &e->vm->symbols[ns_type_index(obj.t)];
        ns_str key = e->ctx->nodes[n->member_expr.right].primary_expr.token.val;
        for (i32 i = 0; i < (i32)ns_array_length(s->st.fields); ++i)
            if (ns_str_equals(s->st.fields[i].name, key)) return (ns_dx_value){obj.reg + i, 0, s->st.fields[i].t};
        return ns_dx_skip(c);
    }
    case NS_AST_INDEX_EXPR: {
        ns_dx_value x = ns_dx_expr(c, n->index_expr.table, -1);
        ns_dx_value idx = ns_dx_expr(c, n->index_expr.expr, -1);
        ns_dx_value out = ns_dx_out(c, dst, x.t);
        ns_dx_emit(c, "r[d]=r[a+y];", out.reg, x.reg, idx);
        return out;
    }
    default: return ns_dx_skip(c);
    }
}

static i32 ns_dx_condition(ns_dx_ctx *c, i32 id, ns_bool truth, i32 chain) {
    if (c->unsupported) return 0;
    ns_ast_ctx *ctx = c->e->ctx;
    ns_ast_t *n = &ctx->nodes[ns_shader_unwrap_expr(ctx, id)];
    if (n->type == NS_AST_BINARY_EXPR && n->binary_expr.op.type == NS_TOKEN_LOGIC_OP) {
        i32 l = n->binary_expr.left, r = n->binary_expr.right;
        if (ns_str_equals_STR(n->binary_expr.op.val, "||") == truth) {
            i32 left = ns_dx_condition(c, l, truth, chain);
            return ns_dx_condition(c, r, truth, left);
        }
        i32 skip = ns_dx_condition(c, l, !truth, 0);
        i32 right = ns_dx_condition(c, r, truth, chain);
        ns_dx_patch(c, skip);
        return right;
    }
    i32 mark = c->size;
    if (n->type == NS_AST_BINARY_EXPR &&
        (n->binary_expr.op.type == NS_TOKEN_EQ_OP || n->binary_expr.op.type == NS_TOKEN_REL_OP)) {
        ns_dx_binary(c, n, truth ? 1 : 0);
        c->size = mark;
        return ns_dx_jump(c, "", 0, chain);
    }
    i32 cond = ns_dx_reg(c, ns_dx_expr(c, id, -1));
    c->size = mark;
    return ns_dx_jump(c, truth ? "if(r[d]!=0)" : "if(r[d]==0)", cond, chain);
}

static void ns_dx_declare(ns_dx_ctx *c, ns_ast_t *n) {
    ns_shader_emit *e = c->e;
    ns_ast_t *rhs = &e->ctx->nodes[n->var_def.expr];
    ns_dx_value v;
    if (rhs->type == NS_AST_ARRAY_EXPR) {
        c->local_arrays = true;
        i32 length = 0;
        ns_type t = ns_shader_array_element(rhs->array_expr.rt);
        ns_return_void r = ns_shader_const_i32(e, rhs->array_expr.count_expr, rhs->array_expr.literal, &length, ns_shader_loc(e, n));
        if (ns_return_is_error(r) || !ns_dx_scalar(t)) {
            c->unsupported = true;
            return;
        }
        v = ns_dx_out(c, ns_dx_alloc(c, length), t);
        ns_dx_emit(c, "[loop] for(int i=0;i<y;++i)r[d+i]=0;", v.reg, 0, ns_dx_imm((u32)length));
    } else {
        i32 mark = c->size;
        ns_dx_value x = ns_dx_expr(c, n->var_def.expr, mark);
        if (n->var_def.type) {
            ns_return_type t = ns_vm_parse_type(e->vm, e->ctx, &e->ctx->nodes[n->var_def.type]);
            if (ns_return_is_error(t)) {
                c->unsupported = true;
                return;
            }
            x = ns_dx_cast(c, x, t.r);
        }
        c->size = mark;
        if (n == c->first_stmt && rhs->type == NS_AST_PRIMARY_EXPR && x.reg == 2 && ns_dx_width(c, x.t) > 1) {
            c->reused = true;
            v = x;
        } else {
            v = ns_dx_out(c, -1, x.t);
            ns_dx_move(c, v.reg, x);
        }
    }
    ns_array_push(c->locals, ((ns_dx_local){n->var_def.name.val, v}));
}

static void ns_dx_loop(ns_dx_ctx *c, ns_ast_t *n) {
    i32 old_break = c->breaks, old_continue = c->continues, start = c->pc, counter = -1;
    c->continues = 0;
    if (n->type == NS_AST_FOR_STMT) {
        ns_ast_t *gen = &c->e->ctx->nodes[n->for_stmt.generator];
        counter = ns_dx_alloc(c, 1);
        i32 mark = c->size;
        ns_dx_move(c, counter, ns_dx_expr(c, gen->gen_expr.from, counter));
        c->size = mark;
        ns_array_push(c->locals, ((ns_dx_local){gen->gen_expr.name.val, {counter, 0, ns_type_i32}}));
        start = c->pc;
        ns_dx_value high = ns_dx_expr(c, gen->gen_expr.to, -1);
        ns_dx_compare(c, gen->gen_expr.inclusive ? "r[a]<=y" : "r[a]<y", 0, counter, high);
        c->breaks = ns_dx_jump(c, "", 0, 0);
        c->size = mark;
        ns_dx_stmt(c, n->for_stmt.body);
    } else {
        if (n->loop_stmt.do_first) {
            c->unsupported = true;
            return;
        }
        c->breaks = ns_dx_condition(c, n->loop_stmt.condition, false, 0);
        ns_dx_stmt(c, n->loop_stmt.body);
    }
    ns_dx_patch(c, c->continues);
    if (counter >= 0 && c->e->ctx->nodes[n->for_stmt.generator].gen_expr.inclusive)
        c->breaks = ns_dx_jump(c, "if(r[d]==2147483647)", counter, c->breaks);
    if (counter >= 0) ns_dx_emit(c, "r[d]=int(r[a]+y);", counter, counter, ns_dx_imm(1));
    ns_dx_emit(c, "pc=y;", 0, 0, ns_dx_imm((u32)start));
    ns_dx_patch(c, c->breaks);
    c->breaks = old_break;
    c->continues = old_continue;
}

static void ns_dx_return(ns_dx_ctx *c, i32 expr);

// An explicit "return match" stores each arm's value into an AST slot.
// Emit that store as a return, just like the portable source lowerer.
static void ns_dx_return_tree(ns_dx_ctx *c, i32 id) {
    ns_ast_ctx *ctx = c->e->ctx;
    ns_ast_t *n = &ctx->nodes[id];
    i32 mark = c->size;
    szt top = ns_array_length(c->locals);
    if (n->type == NS_AST_IF_STMT) {
        i32 other = ns_dx_condition(c, n->if_stmt.condition, false, 0);
        ns_dx_return_tree(c, n->if_stmt.body);
        i32 done = ns_dx_jump(c, "", 0, 0);
        ns_dx_patch(c, other);
        ns_dx_return_tree(c, n->if_stmt.else_body);
        ns_dx_patch(c, done);
    } else {
        i32 stmt = n->next;
        for (i32 left = n->compound_stmt.count; left > 0; --left) {
            if (left == 1 && ctx->nodes[stmt].type == NS_AST_BINARY_EXPR)
                ns_dx_return(c, ctx->nodes[stmt].binary_expr.right);
            else ns_dx_stmt(c, stmt);
            stmt = ctx->nodes[stmt].next;
        }
    }
    c->size = mark;
    ns_array_set_length(c->locals, top);
}

static void ns_dx_return(ns_dx_ctx *c, i32 expr) {
    ns_ast_ctx *ctx = c->e->ctx;
    ns_ast_t *n = &ctx->nodes[ns_shader_unwrap_expr(ctx, expr)];
    if (n->type == NS_AST_MATCH_EXPR) {
        // Mirror match_lower's direct returns, including the final default.
        ns_dx_stmt(c, n->match_expr.key);
        if (n->match_expr.tree) {
            if (n->match_expr.result) ns_dx_return_tree(c, n->match_expr.tree);
            else ns_dx_stmt(c, n->match_expr.tree);
            return;
        }
        i32 mark = c->size;
        szt top = ns_array_length(c->locals);
        for (i32 arm = n->match_expr.branch; arm && !c->unsupported; ) {
            ns_ast_t *a = &ctx->nodes[arm];
            ns_bool guarded = a->type == NS_AST_IF_STMT;
            i32 other = guarded ? ns_dx_condition(c, a->if_stmt.condition, false, 0) : 0;
            i32 body = guarded ? a->if_stmt.body : arm;
            i32 stmt = ctx->nodes[body].next;
            for (i32 left = ctx->nodes[body].compound_stmt.count; left > 0; --left) {
                if (left == 1 && n->match_expr.result && ctx->nodes[stmt].type == NS_AST_BINARY_EXPR)
                    ns_dx_return(c, ctx->nodes[stmt].binary_expr.right);
                else ns_dx_stmt(c, stmt);
                stmt = ctx->nodes[stmt].next;
            }
            ns_array_set_length(c->locals, top);
            c->size = mark;
            ns_dx_patch(c, other);
            arm = guarded ? a->if_stmt.else_body : 0;
        }
        return;
    }
    if (expr) ns_dx_move(c, 2, ns_dx_cast(c, ns_dx_expr(c, expr, 2), c->result));
    ns_dx_emit(c, c->entry ? "return;" : "pc=r[b+1]; b=r[b];", 0, 0, ns_dx_imm(0));
}

static void ns_dx_stmt(ns_dx_ctx *c, i32 id) {
    if (c->unsupported) return;
    ns_ast_t *n = &c->e->ctx->nodes[id];
    i32 mark = c->size;
    szt top = ns_array_length(c->locals);
    if (n->type == NS_AST_EXPR) {
        ns_ast_t *inner = &c->e->ctx->nodes[n->expr.body];
        if (inner->type == NS_AST_MATCH_EXPR && !inner->match_expr.result) {
            if (inner->match_expr.returns) {
                ns_dx_return(c, n->expr.body);
                return;
            }
            ns_dx_stmt(c, inner->match_expr.key);
            ns_dx_stmt(c, inner->match_expr.tree ? inner->match_expr.tree : inner->match_expr.branch);
            return;
        }
    }
    switch (n->type) {
    case NS_AST_VAR_DEF:
        ns_dx_declare(c, n);
        return;
    case NS_AST_COMPOUND_STMT: {
        i32 p = n->next;
        for (i32 i = 0; i < n->compound_stmt.count && !c->unsupported; ++i) {
            ns_dx_stmt(c, p);
            p = c->e->ctx->nodes[p].next;
        }
        break;
    }
    case NS_AST_IF_STMT: {
        i32 other = ns_dx_condition(c, n->if_stmt.condition, false, 0);
        ns_dx_stmt(c, n->if_stmt.body);
        if (n->if_stmt.else_body) {
            i32 done = ns_dx_jump(c, "", 0, 0);
            ns_dx_patch(c, other);
            ns_dx_stmt(c, n->if_stmt.else_body);
            ns_dx_patch(c, done);
        } else ns_dx_patch(c, other);
        break;
    }
    case NS_AST_FOR_STMT:
    case NS_AST_LOOP_STMT: ns_dx_loop(c, n); break;
    case NS_AST_JUMP_STMT:
        if (ns_str_equals_STR(n->jump_stmt.label.val, "return")) ns_dx_return(c, n->jump_stmt.expr);
        else if (ns_str_equals_STR(n->jump_stmt.label.val, "break")) c->breaks = ns_dx_jump(c, "", 0, c->breaks);
        else if (ns_str_equals_STR(n->jump_stmt.label.val, "continue")) c->continues = ns_dx_jump(c, "", 0, c->continues);
        else c->unsupported = true;
        break;
    default: ns_dx_expr(c, id, -1); break;
    }
    c->size = mark;
    ns_array_set_length(c->locals, top);
}

static void ns_dx_function_body(ns_dx_ctx *c, i32 index, ns_bool entry) {
    ns_symbol *s = &c->e->vm->symbols[index];
    ns_ast_ctx *prev = ns_shader_enter_unit(c->e, s);
    i32 start = c->pc;
    c->entry = entry;
    c->result = s->fn.ret;
    c->size = 2;
    c->peak = 2 + ns_dx_width(c, c->result);
    ns_array_set_length(c->locals, 0);
    for (i32 i = 0; i < (i32)ns_array_length(s->fn.args); ++i) {
        ns_dx_value p = ns_dx_out(c, -1, s->fn.args[i].val.t);
        ns_array_push(c->locals, ((ns_dx_local){s->fn.args[i].name, p}));
    }
    // The caller already passed an independent struct. A leading local
    // copy can live in the parameter/result slots if it is the last use
    // of the parameter. Re-emit with distinct storage on any later use.
    ns_ast_t *body = &c->e->ctx->nodes[s->fn.body];
    c->first_stmt = body->type == NS_AST_COMPOUND_STMT && body->compound_stmt.count
        ? &c->e->ctx->nodes[body->next] : NULL;
    c->reused = c->retry = false;
    i32 size = c->size, peak = c->peak;
    ns_dx_stmt(c, s->fn.body);
    if (c->retry && !c->unsupported) {
        c->first_stmt = NULL;
        c->reused = false;
        c->pc = start;
        c->size = size;
        c->peak = peak;
        ns_dx_stmt(c, s->fn.body);
    }
    if (ns_type_is(c->result, NS_TYPE_VOID)) ns_dx_return(c, 0);
    ns_array_push(c->functions, ((ns_dx_function){s, start, c->peak}));
    c->e->ctx = prev;
}

static void ns_dx_program(ns_dx_ctx *c, i32 prefix) {
    ns_str *out = &c->e->out;
    ns_array_set_length(out->data, prefix);
    out->len = prefix;
    ns_dx_function f = c->functions[ns_array_length(c->functions) - 1];
    i32 count = (c->pc + 3) / 4;
    char line[192];
    // Compact kernels have no uniforms. The SDK packer can move the table
    // to b0, keeping the driver from optimizing thousands of immediates.
    snprintf(line, sizeof(line), "#ifdef NS_DX12_PROGRAM\ncbuffer ns_program : register(b0){uint4 ns_prog[%d];};\n"
                                "#else\nstatic const uint4 ns_prog[%d]={\n", count, count);
    ns_shader_cstr(out, line);
    for (i32 i = 0; i < count; ++i) {
        const u32 *p = &c->words[i * 4];
        snprintf(line, sizeof(line), "uint4(%uu,%uu,%uu,%uu)%s\n", p[0], p[1], p[2], p[3], i + 1 < count ? "," : "");
        ns_shader_cstr(out, line);
    }
    // FXC fails internally for early returns inside a switch at entry scope.
    ns_shader_cstr(out, "};\n#endif\nuint ns_word(int i){return ns_prog[i>>2][i&3];}\n");
    // An indexed private array can spill every stack access. Give each
    // of the eight threads a disjoint slice of SM5's 32 KiB shared store.
    // Odd strides spread equal offsets across banks. No barrier is needed.
    // Keep user-indexed arrays private even for an out-of-range index.
    if (!c->local_arrays && f.peak >= 64 && f.peak <= 1024) {
        i32 stride = f.peak < 1024 ? f.peak | 1 : f.peak;
        snprintf(line, sizeof(line), "groupshared int r[%d];\nvoid ns_run(uint3 ns_gid){\n"
                                     "int pc=%d; int b=int(ns_gid.x&7u)*%d;\n", stride * 8, f.pc, stride);
    } else {
        snprintf(line, sizeof(line), "void ns_run(uint3 ns_gid){\nint r[%d]; int pc=%d; int b=0;\n", f.peak, f.pc);
    }
    ns_shader_cstr(out, line);
    ns_shader_cstr(out,
        "[loop] for(;;){\nuint w=ns_word(pc++);\n"
        "int d=b+int((w>>8)&255u),a=b+int((w>>16)&255u),y=int(w>>24);\n"
        "if((w&128u)!=0u){a=b+int(w>>20);d=b+int((w>>8)&4095u);y=asint(ns_word(pc++));}\n"
        "if((w&64u)==0u)y=r[b+y];\nswitch(w&63u){\n");
    for (i32 i = 0; i < c->ops; ++i) {
        snprintf(line, sizeof(line), "case %du: {%sbreak;}\n", i, c->cases[i]);
        ns_shader_cstr(out, line);
    }
    ns_shader_cstr(out, "default: return;\n}\n}\n}\n[numthreads(8,1,1)]\nvoid ");
    ns_shader_str(out, f.fn->name);
    ns_shader_cstr(out, "(uint3 g:SV_DispatchThreadID){ns_run(g);}\n");
}

static void ns_shader_compact_hlsl(ns_shader_emit *e, i32 prefix) {
    if (e->branches < NS_DX_MIN_BRANCHES || ns_array_length(e->entries) != 1 ||
        e->entries[0].stage != NS_SHADER_STAGE_COMPUTE || ns_array_length(e->storage_atomics) ||
        ns_shader_use_mask(e) != (NS_SHADER_USE_GLOBAL_ID | NS_SHADER_USE_STORAGE_BUFFER)) return;
    ns_dx_ctx *c = ns_malloc(sizeof(*c));
    if (!c) return;
    memset(c, 0, sizeof(*c));
    c->e = e;
    for (i32 i = 0; i < (i32)ns_array_length(e->fns) && !c->unsupported; ++i)
        ns_dx_function_body(c, e->fns[i], false);
    if (!c->unsupported) ns_dx_function_body(c, e->entries[0].fn_index, true);
    if (!c->unsupported && c->pc > 0) ns_dx_program(c, prefix);
    ns_array_free(c->locals);
    ns_array_free(c->functions);
    ns_free(c);
}
