#include "ns_ast.h"
#include "ns_token.h"

typedef struct ns_ast_token_cache_entry {
    ns_bool valid;
    i32 offset, line, line_start, next;
    ns_token_t token;
} ns_ast_token_cache_entry;

struct ns_ast_token_cache {
    ns_ast_token_cache_entry entries[128];
};

void ns_restore_state(ns_ast_ctx *ctx, ns_ast_state state) {
    ctx->f = state.f;
    ctx->token.line = state.l;
}

ns_ast_state ns_save_state(ns_ast_ctx *ctx) { return (ns_ast_state){.f = ctx->f, .l = ctx->token.line, .o = ctx->f - ctx->token.line_start}; }

i32 ns_ast_push(ns_ast_ctx *ctx, ns_ast_t n) {
    ctx->current = ns_array_length(ctx->nodes);
    ns_array_push(ctx->nodes, n);
    return ctx->current;
}

ns_bool ns_parse_next_token(ns_ast_ctx *ctx) {
    do {
        ctx->last_f = ctx->f;
        ctx->last_token = ctx->token;
        ns_ast_token_cache_entry *entry = ctx->token_cache
            ? &ctx->token_cache->entries[(u32)ctx->f & 127u] : NULL;
        if (entry && entry->valid && entry->offset == ctx->f &&
            entry->line == ctx->token.line && entry->line_start == ctx->token.line_start) {
            ctx->f = entry->next;
            ctx->token = entry->token;
        } else {
            i32 offset = ctx->f, line = ctx->token.line, line_start = ctx->token.line_start;
            ctx->f = ns_next_token(&ctx->token, ctx->source, ctx->filename, ctx->f);
            // EOF/invalid-token paths may preserve the preceding token's val;
            // do not memoize those input-dependent results.
            if (entry && ctx->token.type != NS_TOKEN_EOF && ctx->token.type != NS_TOKEN_INVALID &&
                ctx->token.type != NS_TOKEN_UNKNOWN) {
                *entry = (ns_ast_token_cache_entry){.valid = true, .offset = offset,
                    .line = line, .line_start = line_start, .next = ctx->f, .token = ctx->token};
            }
        }
    } while (ctx->token.type == NS_TOKEN_COMMENT || ctx->token.type == NS_TOKEN_SPACE);
    return ctx->token.type != NS_TOKEN_EOF && ctx->f <= ctx->source.len;
}

ns_bool ns_token_require(ns_ast_ctx *ctx, ns_token_type t) {
    ns_ast_state state = ns_save_state(ctx);
    ns_parse_next_token(ctx);
    if (ctx->token.type == t) {
        return true;
    }
    ns_restore_state(ctx, state);
    return false;
}

ns_bool ns_token_can_be_type(ns_token_type t) {
    switch (t) {
    case NS_TOKEN_TYPE:
    case NS_TOKEN_TYPE_ANY:
    case NS_TOKEN_TYPE_VOID:
    case NS_TOKEN_TYPE_I8:
    case NS_TOKEN_TYPE_I16:
    case NS_TOKEN_TYPE_I32:
    case NS_TOKEN_TYPE_I64:
    case NS_TOKEN_TYPE_U8:
    case NS_TOKEN_TYPE_U16:
    case NS_TOKEN_TYPE_U32:
    case NS_TOKEN_TYPE_U64:
    case NS_TOKEN_TYPE_FP4:
    case NS_TOKEN_TYPE_F32:
    case NS_TOKEN_TYPE_F64:
    case NS_TOKEN_TYPE_BOOL:
    case NS_TOKEN_TYPE_STR:
    case NS_TOKEN_IDENTIFIER:
        return true;
    default:
        break;
    }
    return false;
}

ns_bool ns_token_require_type(ns_ast_ctx *ctx) {
    ns_ast_state state = ns_save_state(ctx);
    ns_parse_next_token(ctx);
    if (ns_token_can_be_type(ctx->token.type)) {
        return true;
    }
    ns_restore_state(ctx, state);
    return false;
}

ns_bool ns_token_skip_eol(ns_ast_ctx *ctx) {
    ns_ast_state state;
    do {
        state = ns_save_state(ctx);
        ns_parse_next_token(ctx);
    } while (ctx->token.type == NS_TOKEN_EOL || ctx->token.type == NS_TOKEN_COMMENT);
    ns_restore_state(ctx, state);
    return ctx->token.type == NS_TOKEN_EOF;
}

ns_bool ns_parse_type_name(ns_ast_ctx *ctx) {
    ns_ast_state state = ns_save_state(ctx);
    // type
    ns_parse_next_token(ctx);
    if (ns_token_can_be_type(ctx->token.type)) {
        return true;
    }

    // identifier
    if (ctx->token.type == NS_TOKEN_IDENTIFIER) {
        return true;
    }

    ns_restore_state(ctx, state);
    return false;
}

// [ref] type_name
// [ref] [type_name]
// [ref] [key_type: value_type]
// [ref] set[type_name]
// (args_type) to type_name
ns_return_bool ns_parse_type_label(ns_ast_ctx *ctx) {
    ns_ast_state state = ns_save_state(ctx);
    ns_ast_t n = {.type = NS_AST_TYPE_LABEL, .state = state};

    if (ns_token_require(ctx, NS_TOKEN_REF)) {
        n.type_label.is_ref = true;
    } else {
        ns_restore_state(ctx, state);
    }

    // set type
    ns_ast_state set_state = ns_save_state(ctx);
    if (ns_parse_identifier(ctx) && ns_str_equals_STR(ctx->token.val, "set")) {
        if (!ns_token_require(ctx, NS_TOKEN_OPEN_BRACKET)) {
            ns_restore_state(ctx, set_state);
        } else {
            ns_return_bool ret = ns_parse_type_label(ctx);
            if (ns_return_is_error(ret)) return ret;
            if (!ret.r) {
                return ns_return_error(bool, ns_ast_state_loc(ctx, set_state), NS_ERR_SYNTAX, "expected type after 'set['");
            }
            n.type_label.elem = ctx->current;
            if (!ns_token_require(ctx, NS_TOKEN_CLOSE_BRACKET)) {
                return ns_return_error(bool, ns_ast_state_loc(ctx, set_state), NS_ERR_SYNTAX, "expected ']'");
            }
            n.type_label.is_set = true;
            ns_ast_push(ctx, n);
            return ns_return_ok(bool, true);
        }
    } else {
        ns_restore_state(ctx, set_state);
    }

    // array or dict type
    ns_ast_state array_state = ns_save_state(ctx);
    if (ns_token_require(ctx, NS_TOKEN_OPEN_BRACKET)) {
        ns_return_bool key_ret = ns_parse_type_label(ctx);
        if (ns_return_is_error(key_ret)) return key_ret;
        if (!key_ret.r) {
            ns_restore_state(ctx, array_state);
            return ns_return_ok(bool, false);
        }
        n.type_label.elem = ctx->current;
        n.type_label.key = ctx->current;

        ns_ast_state after_key = ns_save_state(ctx);
        if (ns_token_require(ctx, NS_TOKEN_COLON)) {
            ns_return_bool val_ret = ns_parse_type_label(ctx);
            if (ns_return_is_error(val_ret)) return val_ret;
            if (!val_ret.r) {
                return ns_return_error(bool, ns_ast_state_loc(ctx, after_key), NS_ERR_SYNTAX, "expected value type after ':'");
            }
            n.type_label.val = ctx->current;
            if (ns_token_require(ctx, NS_TOKEN_CLOSE_BRACKET)) {
                n.type_label.is_dict = true;
                ns_ast_push(ctx, n);
                return ns_return_ok(bool, true);
            } else {
                return ns_return_error(bool, ns_ast_state_loc(ctx, array_state), NS_ERR_SYNTAX, "expected ']'");
            }
        } else {
            ns_restore_state(ctx, after_key);
        }

        if (ns_token_require(ctx, NS_TOKEN_CLOSE_BRACKET)) {
            n.type_label.is_array = true;
            if (ctx->nodes[n.type_label.elem].type == NS_AST_TYPE_LABEL) {
                n.type_label.name = ctx->nodes[n.type_label.elem].type_label.name;
            }
            ns_ast_push(ctx, n);
            return ns_return_ok(bool, true);
        } else {
            return ns_return_error(bool, ns_ast_state_loc(ctx, array_state), NS_ERR_SYNTAX, "expected ']'");
        }
    } else {
        ns_restore_state(ctx, array_state);
    }

    // fn type
    ns_ast_state func_state = ns_save_state(ctx);
    if (ns_token_require(ctx, NS_TOKEN_OPEN_PAREN)) {
        n.type_label.is_fn = true;
        ns_token_skip_eol(ctx);
        i32 next = 0;
        do {
            ns_return_bool ret = ns_parse_type_label(ctx);
            if (ns_return_is_error(ret)) return ret;

            next = next == 0 ? n.next = ctx->current : (ctx->nodes[next].next = ctx->current);
            n.type_label.arg_count++;
            ns_token_skip_eol(ctx);
            ns_parse_next_token(ctx);
            if (ctx->token.type == NS_TOKEN_COMMA || ctx->token.type == NS_TOKEN_EOL) {
                continue;
            } else {
                break;
            }
        } while(1);

        if (ctx->token.type != NS_TOKEN_CLOSE_PAREN) {
            ns_restore_state(ctx, func_state);
            return ns_return_ok(bool, false);
        }

        ns_ast_state arrow = ns_save_state(ctx);
        ns_parse_next_token(ctx);
        if (ctx->token.type == NS_TOKEN_RETURN_TYPE) {
            ns_return_bool ret = ns_parse_type_label(ctx);
            if (ns_return_is_error(ret)) return ret;
            if (ret.r) {
                n.type_label.ret = ctx->current;
            }
        } else if (ctx->token.type == NS_TOKEN_IDENTIFIER && ns_str_equals_STR(ctx->token.val, "to")) {
            return ns_return_error(bool, ns_ast_state_loc(ctx, arrow), NS_ERR_SYNTAX, "use '->' in a function type.");
        } else {
            ns_restore_state(ctx, arrow);
        }

        n.type_label.is_fn = true;
        ns_ast_push(ctx, n);
        return ns_return_ok(bool, true);
    } else {
        ns_restore_state(ctx, func_state);
    }

    // type name
    if (ns_parse_type_name(ctx)) {
        n.type_label.name = ctx->token;
        ns_ast_push(ctx, n);
        return ns_return_ok(bool, true);
    }

    ns_restore_state(ctx, state);
    return ns_return_ok(bool, false);
}

ns_bool ns_parse_identifier(ns_ast_ctx *ctx) {
    ns_ast_state state = ns_save_state(ctx);
    ns_parse_next_token(ctx);
    if (ctx->token.type == NS_TOKEN_IDENTIFIER) {
        return true;
    }
    ns_restore_state(ctx, state);
    return false;
}

// [a in b] [a in n to m]
ns_return_bool ns_parse_gen_expr(ns_ast_ctx *ctx) {
    ns_return_bool ret;
    ns_ast_state state = ns_save_state(ctx);

    if (!ns_parse_identifier(ctx)) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }

    ns_ast_t n = {.type = NS_AST_GEN_EXPR, .state = state, .gen_expr.name = ctx->token};
    if (!ns_token_require(ctx, NS_TOKEN_IN)) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }

    ret = ns_parse_expr(ctx);
    if (ns_return_is_error(ret)) return ret;
    if (ret.r) {
        n.gen_expr.from = ctx->current;
        if (ns_token_require(ctx, NS_TOKEN_RANGE)) {
            n.gen_expr.inclusive = ctx->token.val.len == 2;
            ns_token_skip_eol(ctx);
            ret = ns_parse_expr(ctx);
            if (ns_return_is_error(ret)) return ret;
            if (!ret.r) return ns_return_error(bool, ns_ast_code_loc(ctx), NS_ERR_SYNTAX, "expected range end.");
            n.gen_expr.to = ctx->current;
            n.gen_expr.range = true;
        }
        ns_ast_push(ctx, n);
        return ns_return_ok(bool, true);
    }

    ns_restore_state(ctx, state);
    return ns_return_ok(bool, false);
}

ns_return_bool ns_parse_arg(ns_ast_ctx *ctx, ns_bool type_required) {
    ns_return_bool ret;
    ns_ast_state state = ns_save_state(ctx);

    ns_ast_t n = {.type = NS_AST_ARG_DEF, .state = state, .arg.type = 0};

    if (!ns_parse_identifier(ctx)) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }
    n.arg.name = ctx->token;

    if (ns_token_require(ctx, NS_TOKEN_COLON) && !type_required) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }

    ns_ast_state type_state = ns_save_state(ctx);
    ret = ns_parse_type_label(ctx);
    if (ns_return_is_error(ret)) return ret;
    if (!ret.r && type_required) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }

    if (ret.r)
        n.arg.type = ctx->current;
    else
        ns_restore_state(ctx, type_state);

    // parse default value
    if (ns_token_require(ctx, NS_TOKEN_ASSIGN)) {
        ret = ns_parse_expr(ctx);
        if (ns_return_is_error(ret)) return ret;
        if (ret.r) {
            n.arg.val = ctx->current;
            ctx->current = ns_ast_push(ctx, n);
            return ns_return_ok(bool, true);
        }
    } else {
        ctx->current = ns_ast_push(ctx, n);
        return ns_return_ok(bool, true);
    }

    ns_restore_state(ctx, state);
    return ns_return_ok(bool, false);
}

ns_bool ns_parse_ops_overridable(ns_token_t token) {
    switch (token.type) {
    case NS_TOKEN_ADD_OP:
    case NS_TOKEN_MUL_OP:
    case NS_TOKEN_SHIFT_OP:
    case NS_TOKEN_REL_OP:
    case NS_TOKEN_EQ_OP:
    case NS_TOKEN_BITWISE_OP:
        return true;
    default:
        return false;
    }
}

ns_fn_type ns_parse_fn_type(ns_ast_ctx *ctx) {
    ns_ast_state state = ns_save_state(ctx);
    ns_parse_next_token(ctx);
    switch (ctx->token.type) {
    case NS_TOKEN_ASYNC: return NS_FN_ASYNC;
    default:
        ns_restore_state(ctx, state);
        return NS_FN_GENERIC;
    }
}   

ns_return_bool ns_parse_op_fn_define(ns_ast_ctx *ctx) {
    ns_return_bool ret;
    ns_ast_state state = ns_save_state(ctx);
    // [async] fn identifier ( [type_declare identifier] ) [type_declare] { stmt }
    ns_bool is_ref = ns_token_require(ctx, NS_TOKEN_REF);
    ns_fn_type fn_type = ns_parse_fn_type(ctx);

    if (!ns_token_require(ctx, NS_TOKEN_FN)) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }

    if (!ns_token_require(ctx, NS_TOKEN_OPS)) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }

    if (!ns_token_require(ctx, NS_TOKEN_OPEN_PAREN)) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }

    ns_parse_next_token(ctx);
    if (!ns_parse_ops_overridable(ctx->token)) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }
    ns_token_t ops = ctx->token;

    if (!(ns_token_require(ctx, NS_TOKEN_CLOSE_PAREN) && ns_token_require(ctx, NS_TOKEN_OPEN_PAREN))) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }

    ns_ast_t fn = {.type = NS_AST_OP_FN_DEF, .state = state, .ops_fn_def = {.ops = ops, .type = fn_type, .is_ref = is_ref, .ret = 0, .body = 0, .arg_required = 2}};
    // parse parameters
    ns_token_skip_eol(ctx);
    ret = ns_parse_arg(ctx, true);
    if (ns_return_is_error(ret)) return ret;
    if (!ret.r) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }
    fn.ops_fn_def.left = ctx->current;

    if (!ns_token_require(ctx, NS_TOKEN_COMMA)) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }

    ns_token_skip_eol(ctx);

    ret = ns_parse_arg(ctx, true);
    if (ns_return_is_error(ret)) return ret;
    if (!ret.r) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }
    fn.ops_fn_def.right = ctx->current;

    if (!ns_token_require(ctx, NS_TOKEN_CLOSE_PAREN)) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }

    // optional return type; the colon before the result is accepted
    // (`fn ops(+)(...) : T` as well as `... T`).
    ns_ast_state type_state = ns_save_state(ctx);
    ns_token_require(ctx, NS_TOKEN_COLON);
    ret = ns_parse_type_label(ctx);
    if (ns_return_is_error(ret)) return ret;
    if (ret.r) {
        fn.ops_fn_def.ret = ctx->current;
    } else {
        ns_restore_state(ctx, type_state);
    }

    // ref type declare, no fn body
    if (is_ref) {
        ctx->current = ns_ast_push(ctx, fn);
        return ns_return_ok(bool, true);
    }

    ns_token_skip_eol(ctx);
    ret = ns_parse_compound_stmt(ctx, true);
    if (ns_return_is_error(ret)) return ret;
    if (ret.r) {
        fn.ops_fn_def.body = ctx->current;
        if (!is_ref && !ns_ast_return_tail(ctx, ctx->current, fn.ops_fn_def.ret))
            return ns_return_error(bool, ns_ast_state_loc(ctx, state), NS_ERR_SYNTAX, "non-void function must return a value on every path.");
        ctx->current = ns_ast_push(ctx, fn);
        return ns_return_ok(bool, true);
    }

    ns_restore_state(ctx, state);
    return ns_return_ok(bool, false);
}

ns_return_bool ns_parse_fn_define(ns_ast_ctx *ctx) {
    ns_return_bool ret;
    ns_ast_state state = ns_save_state(ctx);
    // [async] fn identifier ( [type_declare identifier] ) [type_declare] { stmt }

    ns_bool is_ref = ns_token_require(ctx, NS_TOKEN_REF);
    ns_fn_type fn_type = ns_parse_fn_type(ctx);

    if (!ns_token_require(ctx, NS_TOKEN_FN)) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }

    if (!ns_parse_identifier(ctx)) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }
    ns_token_t name = ctx->token;

    if (!ns_token_require(ctx, NS_TOKEN_OPEN_PAREN)) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }

    ns_ast_t fn = {.type = NS_AST_FN_DEF, .state = state, .fn_def = {.name = name, .arg_count = 0, .type = fn_type, .is_ref = is_ref, .ret = 0, .body = 0}};
    // parse args
    ns_token_skip_eol(ctx);
    i32 val_assigned = 0;
    i32 next = 0;
    do {
        ret = ns_parse_arg(ctx, true);
        if (ns_return_is_error(ret)) return ret;
        if (!ret.r) break;

        next = next == 0 ? fn.next = ctx->current : (ctx->nodes[next].next = ctx->current);
        fn.fn_def.arg_count++;
        ns_ast_t *arg = &ctx->nodes[ctx->current];
        if (val_assigned > 0 && arg->arg.val == 0) {
            return ns_return_error(bool, ns_ast_state_loc(ctx, arg->state), NS_ERR_SYNTAX, "subscript arg value required.");
        }
        if (arg->arg.val != 0) val_assigned++;

        ns_token_skip_eol(ctx);
        ns_parse_next_token(ctx);
        if (ctx->token.type == NS_TOKEN_COMMA || ctx->token.type == NS_TOKEN_EOL) {
            continue;
        } else {
            break;
        }
    } while(1);
    // Every parameter is required: default expressions are parsed for syntax
    // but never evaluated, so accepting a missing argument would read an
    // uninitialized call frame (e.g. print() used to crash).
    fn.fn_def.arg_required = fn.fn_def.arg_count - val_assigned;

    if (fn.fn_def.arg_count == 0)
        ns_parse_next_token(ctx);

    if (ctx->token.type != NS_TOKEN_CLOSE_PAREN) {
        ns_restore_state(ctx, state);
        return ns_return_error(bool, ns_ast_state_loc(ctx, state), NS_ERR_SYNTAX, "expected ')'");
    }

    // optional return type: `fn f() T { }` or `fn f(): T { }` (the colon
    // before the result is accepted). Consume an optional `:` first, then the
    // type; on no type, back out to before the colon.
    ns_ast_state type_state = ns_save_state(ctx);
    ns_token_require(ctx, NS_TOKEN_COLON);
    ret = ns_parse_type_label(ctx);
    if (ns_return_is_error(ret)) return ret;
    if (ret.r) {
        fn.fn_def.ret = ctx->current;
    } else {
        ns_restore_state(ctx, type_state); //
    }

    // ref type declare, no fn body
    if (is_ref) {
        ctx->current = ns_ast_push(ctx, fn);
        return ns_return_ok(bool, true);
    }

    fn.fn_def.body_begin = (i32)ns_array_length(ctx->nodes);
    ret = ns_parse_compound_stmt(ctx, true);
    if (ns_return_is_error(ret)) return ret;
    if (ret.r) {
        fn.fn_def.body = ctx->current;
        if (!is_ref && !ns_ast_return_tail(ctx, ctx->current, fn.fn_def.ret))
            return ns_return_error(bool, ns_ast_state_loc(ctx, state), NS_ERR_SYNTAX, "non-void function must return a value on every path.");
        fn.fn_def.end_offset = ctx->f;
        ctx->current = ns_ast_push(ctx, fn);
        return ns_return_ok(bool, true);
    }

    return ns_return_error(bool, ns_ast_state_loc(ctx, state), NS_ERR_SYNTAX, "expected function body");
}

ns_return_bool ns_parse_struct_def(ns_ast_ctx *ctx) {
    ns_return_bool ret;
    ns_ast_state state = ns_save_state(ctx);

    if (!ns_token_require(ctx, NS_TOKEN_STRUCT)) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }

    if (!ns_parse_identifier(ctx)) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }
    ns_token_t name = ctx->token;

    if (!ns_token_require(ctx, NS_TOKEN_OPEN_BRACE)) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }

    ns_ast_t n = {.type = NS_AST_STRUCT_DEF, .state = state, .struct_def = {.name = name, .count = 0}};
    i32 next = 0;
    ns_token_skip_eol(ctx);
    do {
        ret = ns_parse_arg(ctx, true);
        if (ns_return_is_error(ret)) return ret;
        if (!ret.r) return ns_return_error(bool, ns_ast_code_loc(ctx), NS_ERR_SYNTAX, "struct field definition expected.");

        ns_token_skip_eol(ctx);
        next = next == 0 ? n.next = ctx->current : (ctx->nodes[next].next = ctx->current);

        n.struct_def.count++;
        ns_parse_next_token(ctx);
        if (ctx->token.type == NS_TOKEN_COMMA) {
            ns_token_skip_eol(ctx);
            continue;
        } else {
            break;
        }
    } while(1);

    if (ctx->token.type == NS_TOKEN_CLOSE_BRACE) {
        ns_ast_push(ctx, n);
        return ns_return_ok(bool, true);
    }

    ns_restore_state(ctx, state);
    return ns_return_ok(bool, false);
}

static ns_bool ns_enum_underlying_token(ns_token_type t) {
    switch (t) {
    case NS_TOKEN_TYPE_I8:
    case NS_TOKEN_TYPE_U8:
    case NS_TOKEN_TYPE_I16:
    case NS_TOKEN_TYPE_U16:
    case NS_TOKEN_TYPE_I32:
    case NS_TOKEN_TYPE_U32:
    case NS_TOKEN_TYPE_I64:
    case NS_TOKEN_TYPE_U64:
        return true;
    default:
        return false;
    }
}

ns_return_bool ns_parse_enum_def(ns_ast_ctx *ctx) {
    ns_ast_state state = ns_save_state(ctx);
    if (!ns_token_require(ctx, NS_TOKEN_ENUM)) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }
    if (!ns_parse_identifier(ctx)) {
        return ns_return_error(bool, ns_ast_code_loc(ctx), NS_ERR_SYNTAX, "expected enum name.");
    }

    ns_ast_t def = {.type = NS_AST_ENUM_DEF, .state = state,
                    .enum_def = {.name = ctx->token, .count = 0}};
    def.enum_def.underlying = (ns_token_t){.type = NS_TOKEN_TYPE_I32, .val = ns_str_cstr("i32"),
                                           .line = ctx->token.line, .line_start = ctx->token.line_start};

    ns_ast_state type_state = ns_save_state(ctx);
    if (ns_token_require(ctx, NS_TOKEN_COLON)) {
        ns_parse_next_token(ctx);
        if (!ns_enum_underlying_token(ctx->token.type)) {
            return ns_return_error(bool, ns_ast_code_loc(ctx), NS_ERR_SYNTAX,
                                   "enum underlying type must be an integer type.");
        }
        def.enum_def.underlying = ctx->token;
    } else {
        ns_restore_state(ctx, type_state);
    }

    if (!ns_token_require(ctx, NS_TOKEN_OPEN_BRACE)) {
        return ns_return_error(bool, ns_ast_code_loc(ctx), NS_ERR_SYNTAX, "expected '{' after enum name.");
    }

    ns_token_skip_eol(ctx);
    i32 tail = 0;
    for (;;) {
        ns_ast_state member_state = ns_save_state(ctx);
        if (!ns_parse_identifier(ctx)) {
            return ns_return_error(bool, ns_ast_code_loc(ctx), NS_ERR_SYNTAX,
                                   def.enum_def.count == 0 ? "enum must define at least one member."
                                                           : "expected enum member name.");
        }
        ns_ast_t member = {.type = NS_AST_ENUM_MEMBER, .state = member_state,
                           .enum_member = {.name = ctx->token, .expr = 0}};

        ns_ast_state assign_state = ns_save_state(ctx);
        if (ns_token_require(ctx, NS_TOKEN_ASSIGN)) {
            ns_return_bool expr = ns_parse_expr(ctx);
            if (ns_return_is_error(expr)) return expr;
            if (!expr.r) {
                return ns_return_error(bool, ns_ast_code_loc(ctx), NS_ERR_SYNTAX,
                                       "expected integer constant expression after '='.");
            }
            member.enum_member.expr = ctx->current;
        } else {
            ns_restore_state(ctx, assign_state);
        }

        i32 member_i = ns_ast_push(ctx, member);
        if (tail == 0) def.next = member_i;
        else ctx->nodes[tail].next = member_i;
        tail = member_i;
        def.enum_def.count++;

        ns_parse_next_token(ctx);
        if (ctx->token.type == NS_TOKEN_CLOSE_BRACE) break;
        if (ctx->token.type != NS_TOKEN_COMMA) {
            return ns_return_error(bool, ns_ast_code_loc(ctx), NS_ERR_SYNTAX,
                                   "expected ',' or '}' after enum member.");
        }

        ns_token_skip_eol(ctx);
        ns_ast_state trailing = ns_save_state(ctx);
        if (ns_token_require(ctx, NS_TOKEN_CLOSE_BRACE)) break;
        ns_restore_state(ctx, trailing);
    }

    ns_ast_push(ctx, def);
    return ns_return_ok(bool, true);
}

/**
 * let name = expr
 * lit name = constant_expr
 * ref name = expr
 */
ns_return_bool ns_parse_var_define(ns_ast_ctx *ctx) {
    ns_return_bool ret;
    ns_ast_state state = ns_save_state(ctx);

    // identifier [type_declare] = expression
    ns_parse_next_token(ctx);
    if (!(ctx->token.type == NS_TOKEN_REF || ctx->token.type == NS_TOKEN_LET || ctx->token.type == NS_TOKEN_LIT)) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }

    ns_bool is_ref = ctx->token.type == NS_TOKEN_REF;
    ns_bool is_lit = ctx->token.type == NS_TOKEN_LIT;
    if (!ns_parse_identifier(ctx)) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }

    ns_ast_t n = {.type = NS_AST_VAR_DEF, .state = state, .var_def = {.name = ctx->token, .expr = 0, .is_ref = is_ref, .is_lit = is_lit, .type = 0}};

    ns_ast_state type_state = ns_save_state(ctx);
    ns_bool has_type = true;
    if (ns_token_require(ctx, NS_TOKEN_COLON)) {
        ret = ns_parse_type_label(ctx);
        if (ns_return_is_error(ret)) return ret;
        if (ret.r) {
            n.var_def.type = ctx->current;
        } else {
            ns_restore_state(ctx, type_state);
        }
    } else {
        ns_restore_state(ctx, type_state);
        has_type = false;
    }

    ns_ast_state assign_state = ns_save_state(ctx);
    if (ns_token_require(ctx, NS_TOKEN_ASSIGN)) {
        i32 before = ctx->match_count;
        ret = ns_parse_expr(ctx);
        n.var_def.has_match = before != ctx->match_count;
        if (ns_return_is_error(ret)) return ret;

        if (ret.r) {
            n.var_def.expr = ctx->current;
            ns_ast_push(ctx, n);
            return ns_return_ok(bool, true);
        }
    } else {
        if (is_lit) {
            return ns_return_error(bool, ns_ast_state_loc(ctx, state), NS_ERR_SYNTAX, "lit definition requires an initializer.");
        }
        if (!has_type) {
            ns_restore_state(ctx, assign_state);
            return ns_return_error(bool, ns_ast_code_loc(ctx), NS_ERR_SYNTAX, "variable type must be specified");
        }
        ns_ast_push(ctx, n);
        return ns_return_ok(bool, true);
    }
    ns_restore_state(ctx, state);
    return ns_return_ok(bool, false);
}

// Does `i` read any of the still-unordered lit names in `pending`? Only the
// expression shapes a lit initializer may take are walked; anything else is
// rejected later by the semantic lit check, so it needs no ordering.
static ns_bool ns_ast_expr_uses_lit(ns_ast_ctx *ctx, i32 i, ns_str *pending) {
    if (i <= 0) return false;
    ns_ast_t *n = &ctx->nodes[i];
    switch (n->type) {
    case NS_AST_EXPR:
        return ns_ast_expr_uses_lit(ctx, n->expr.body, pending);
    case NS_AST_PRIMARY_EXPR: {
        if (n->primary_expr.token.type != NS_TOKEN_IDENTIFIER) return false;
        ns_str name = n->primary_expr.token.val;
        for (i32 j = 0, l = ns_array_length(pending); j < l; ++j) {
            if (pending[j].len != 0 && ns_str_equals(pending[j], name)) return true;
        }
        return false;
    }
    case NS_AST_UNARY_EXPR:
        return ns_ast_expr_uses_lit(ctx, n->unary_expr.expr, pending);
    case NS_AST_BINARY_EXPR:
        return ns_ast_expr_uses_lit(ctx, n->binary_expr.left, pending) ||
               ns_ast_expr_uses_lit(ctx, n->binary_expr.right, pending);
    case NS_AST_CAST_EXPR:
        return ns_ast_expr_uses_lit(ctx, n->cast_expr.expr, pending);
    case NS_AST_MEMBER_EXPR:
        return ns_ast_expr_uses_lit(ctx, n->member_expr.left, pending) ||
               ns_ast_expr_uses_lit(ctx, n->member_expr.right, pending);
    case NS_AST_INDEX_EXPR:
        return ns_ast_expr_uses_lit(ctx, n->index_expr.table, pending) ||
               ns_ast_expr_uses_lit(ctx, n->index_expr.expr, pending);
    default:
        return false;
    }
}

// A `lit` is a compile-time binding, so neither its position in the file nor
// the order a project links its source files should decide whether the lits
// it reads are already known. Move every lit definition to the front of the
// section list, ordered so a lit follows the lits it references. Constant
// initializers have no side effects, so hoisting them past the rest of the
// module changes nothing else. A lit that stays unresolved (a cycle, or an
// unknown name) keeps its source position and is reported by the semantic
// pass as before.
static void ns_ast_order_lit_sections(ns_ast_ctx *ctx) {
    i32 begin = ctx->section_begin, count = ctx->section_end - begin;
    if (count <= 1) return;

    ns_str *pending = ns_null; // one slot per section, named for unordered lits
    i32 lit_count = 0;
    for (i32 i = 0; i < count; ++i) {
        ns_ast_t *n = &ctx->nodes[ctx->sections[begin + i]];
        ns_bool is_lit = n->type == NS_AST_VAR_DEF && n->var_def.is_lit;
        ns_array_push(pending, is_lit ? n->var_def.name.val : ns_str_null);
        lit_count += is_lit ? 1 : 0;
    }
    if (lit_count == 0) {
        ns_array_free(pending);
        return;
    }

    ns_bool *ordered = ns_null;
    i32 *sections = ns_null;
    for (i32 i = 0; i < count; ++i) ns_array_push(ordered, (ns_bool)false);

    ns_bool progress = true;
    while (progress) {
        progress = false;
        for (i32 i = 0; i < count; ++i) {
            if (ordered[i] || pending[i].len == 0) continue;
            i32 s = ctx->sections[begin + i];
            if (ns_ast_expr_uses_lit(ctx, ctx->nodes[s].var_def.expr, pending)) continue;
            ns_array_push(sections, s);
            pending[i] = ns_str_null;
            ordered[i] = true;
            progress = true;
        }
    }
    for (i32 i = 0; i < count; ++i) {
        if (!ordered[i]) ns_array_push(sections, ctx->sections[begin + i]);
    }
    for (i32 i = 0; i < count; ++i) ctx->sections[begin + i] = sections[i];

    ns_array_free(sections);
    ns_array_free(ordered);
    ns_array_free(pending);
}

static ns_return_bool ns_ast_parse_impl(ns_ast_ctx *ctx, ns_str source, ns_str filename) {
    // Check for empty input
    if (source.data == ns_null || source.len == 0) {
        return ns_return_error(bool, ns_code_loc_nil, NS_ERR_SYNTAX, "empty source input");
    }

    ctx->source = source;
    ctx->filename = filename;
    ctx->token.line = 1; // start from 1
    ctx->current = 0;
    ctx->f = 0;

    if (ns_array_length(ctx->nodes) == 0) {
        ns_ast_push(ctx, (ns_ast_t){.type = NS_AST_PROGRAM, .next = 0});
    }

    ctx->section_begin = ctx->section_end;
    ns_return_bool loop;
    do {
        if(ns_token_skip_eol(ctx)) break; // EOF
        loop = ns_parse_global_define(ctx);
        if (ns_return_is_error(loop)) return loop;
        if (loop.r) {
            ns_array_push(ctx->sections, ctx->current);
            ctx->section_end++;
        }
        if (ctx->token.type == NS_TOKEN_EOF) break;
    } while (loop.r);

    if (ctx->f < ctx->source.len) {
        return ns_return_error(bool, ns_ast_code_loc(ctx), NS_ERR_SYNTAX, "unexpected parse error");
    }
    ns_ast_order_lit_sections(ctx);
    return ns_return_ok(bool, true);
}

ns_return_bool ns_ast_parse(ns_ast_ctx *ctx, ns_str source, ns_str filename) {
    struct ns_ast_token_cache cache = {0};
    struct ns_ast_token_cache *previous = ctx->token_cache;
    const char *setting = getenv("NS_PARSE_TOKEN_CACHE");
    ctx->token_cache = setting && strcmp(setting, "0") == 0 ? NULL : &cache;
    ns_return_bool result = ns_ast_parse_impl(ctx, source, filename);
    ctx->token_cache = previous;
    return result;
}
