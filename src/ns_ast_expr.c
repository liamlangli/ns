#include "ns_ast.h"
#include "ns_token.h"
#include "ns_type.h"

i32 ns_ast_push_expr(ns_ast_ctx *ctx, ns_ast_state state, i32 i) {
    ns_ast_t expr = {.type = NS_AST_EXPR, .state = state, .expr = {.body = i, .atomic = 1}};
    return ns_ast_push(ctx, expr);
}

ns_bool ns_parse_stack_push_operand(ns_ast_ctx *ctx, i32 i) {
    ns_ast_expr_scope *scope = ns_array_last(ctx->scopes);
    scope->pre = i;
    ns_array_push(ctx->stack, i);
    return true;
}

// Binding strength of a binary operator: the order of the operator tokens,
// except that compound assignment (`+=`, ...) binds as loosely as `=`, so
// `t += k + k` adds the whole right-hand side.
static i32 ns_parse_op_precedence(ns_token_type t) {
    return t == NS_TOKEN_ASSIGN_OP ? (i32)NS_TOKEN_ASSIGN : (i32)t;
}

ns_bool ns_parse_stack_push_operator(ns_ast_ctx *ctx, i32 i) {
    ns_ast_t n = ctx->nodes[i];
    ns_ast_expr_scope *scope = ns_array_last(ctx->scopes);
    scope->pre = i;

    i32 op_len = ns_array_length(ctx->op_stack);
    if (op_len <= scope->op_top) { // empty
        ns_array_push(ctx->op_stack, i);
    } else {
        i32 top = op_len - 1;
        while (top >= scope->op_top && ns_parse_op_precedence(n.binary_expr.op.type) <=
                                            ns_parse_op_precedence(ctx->nodes[ctx->op_stack[top]].binary_expr.op.type)) {
            ns_array_push(ctx->stack, ns_array_pop(ctx->op_stack));
            top--;
        }
        ns_array_push(ctx->op_stack, i);
    }
    return true;
}

i32 ns_parse_stack_pop(ns_ast_ctx *ctx) {
    ns_ast_expr_scope *scope = ns_array_last(ctx->scopes);
    if (scope->stack_top >= (i32)ns_array_length(ctx->stack)) {
        return -1;
    }
    return ns_array_pop(ctx->stack);
}

ns_bool ns_parse_is_operand(ns_ast_t n) {
    switch (n.type) {
    case NS_AST_PRIMARY_EXPR:
    case NS_AST_CALL_EXPR:
    case NS_AST_MEMBER_EXPR:
    case NS_AST_CAST_EXPR:
    case NS_AST_INDEX_EXPR:
    case NS_AST_UNARY_EXPR:
    case NS_AST_DESIG_EXPR:
    case NS_AST_ARRAY_EXPR:
    case NS_AST_BLOCK_EXPR:
    case NS_AST_MATCH_EXPR:
    case NS_AST_STR_FMT_EXPR:
    case NS_AST_EXPR:
        return true;
    default:
        return false;
    }
}

ns_bool ns_parse_stack_empty(ns_ast_ctx *ctx) {
    ns_ast_expr_scope *scope = ns_array_last(ctx->scopes);
    return scope->stack_top == (i32)ns_array_length(ctx->stack);
}

ns_bool ns_parse_stack_leading_operand(ns_ast_ctx *ctx) {
    ns_ast_expr_scope *scope = ns_array_last(ctx->scopes);
    if (scope->pre == 0) {
        return false;
    }
    return ns_parse_is_operand(ctx->nodes[scope->pre]);
}

ns_bool ns_parse_stack_leading_operator(ns_ast_ctx *ctx) {
    ns_ast_expr_scope *scope = ns_array_last(ctx->scopes);
    if (scope->pre == 0) {
        return false;
    }
    return !ns_parse_is_operand(ctx->nodes[scope->pre]);
}

// Shunting Yard Algorithm
ns_return_bool ns_parse_expr_rewind(ns_ast_ctx *ctx) {
    ns_ast_expr_scope *scope = ns_array_last(ctx->scopes);
    
    i32 op_len = ns_array_length(ctx->op_stack);
    for (i32 i = scope->op_top; i < op_len; ++i) {
        i32 op = ns_array_pop(ctx->op_stack);
        ns_array_push(ctx->stack, op);
    }

    i32 len = ns_array_length(ctx->stack);
    if (len == scope->stack_top + 1) {
        ctx->current = ns_array_pop(ctx->stack);
        return ns_return_ok(bool, true);
    }

    for (i32 i = scope->stack_top; i < len; ++i) {
        i32 o = ctx->stack[i];
        if (ns_parse_is_operand(ctx->nodes[o])) {
            ns_array_push(ctx->expr_stack, o);
        } else {
            i32 right = ns_array_pop(ctx->expr_stack);
            i32 left = ns_array_pop(ctx->expr_stack);
            ns_ast_t *n = &ctx->nodes[o];
            n->binary_expr.left = left;
            n->binary_expr.right = right;
            ns_array_push(ctx->expr_stack, o);
        }
    }

    if (ctx->expr_stack == NULL || ns_array_length(ctx->expr_stack) == 0) {
        ns_ast_state state = ns_save_state(ctx);
        return ns_return_error(bool, ns_ast_state_loc(ctx, state), NS_ERR_SYNTAX, "unexpected expr.");
    }

    ctx->current = ns_array_pop(ctx->expr_stack);
    return ns_return_ok(bool, true);
}

static ns_bool ns_parse_trailing_block_ahead(ns_ast_ctx *ctx) {
    ns_ast_state state = ns_save_state(ctx);
    ns_bool result = false;

    if (!ns_token_require(ctx, NS_TOKEN_OPEN_BRACE)) goto done;
    ns_token_skip_eol(ctx);
    if (!ns_parse_next_token(ctx)) goto done;

    if (ctx->token.type == NS_TOKEN_IN) {
        result = true;
        goto done;
    }

    while (ctx->token.type == NS_TOKEN_IDENTIFIER) {
        if (!ns_parse_next_token(ctx)) goto done;
        if (ctx->token.type == NS_TOKEN_IN) {
            result = true;
            goto done;
        }
        if (ctx->token.type != NS_TOKEN_COMMA && ctx->token.type != NS_TOKEN_EOL) goto done;
        ns_token_skip_eol(ctx);
        if (!ns_parse_next_token(ctx)) goto done;
    }

done:
    ns_restore_state(ctx, state);
    return result;
}

static ns_bool ns_parse_named_designated_ahead(ns_ast_ctx *ctx) {
    ns_ast_state state = ns_save_state(ctx);
    ns_bool result = false;
    if (!ns_token_require(ctx, NS_TOKEN_OPEN_BRACE)) goto done;
    ns_token_skip_eol(ctx);
    if (!ns_token_require(ctx, NS_TOKEN_IDENTIFIER)) goto done;
    result = ns_token_require(ctx, NS_TOKEN_COLON);

done:
    ns_restore_state(ctx, state);
    return result;
}

// `print` interpolates `{expr}` in a literal argument, so a literal that holds
// such a placeholder is parsed as the backtick format string it spells: every
// backend then sees an ordinary format expression. A `{` that is escaped,
// never closed, or closed on a later line stays literal. Runtime strings are
// printed verbatim; print never re-parses its argument as source.
ns_return_bool ns_parse_str_format(ns_ast_ctx *ctx);

static ns_bool ns_parse_literal_has_interp(ns_str s) {
    for (i32 i = 0; i < s.len; ++i) {
        if (s.data[i] != '{' || (i > 0 && s.data[i - 1] == '\\')) continue;
        i32 j = i + 1;
        while (j < s.len && s.data[j] != '}' && s.data[j] != '\n' &&
               !(s.data[j] == '\\' && j + 1 < s.len && s.data[j + 1] == 'n')) j++;
        if (j < s.len && s.data[j] == '}' && j > i + 1) return true;
    }
    return false;
}

static ns_bool ns_parse_callee_is_print(ns_ast_ctx *ctx, i32 callee) {
    if (callee <= 0) return false;
    ns_ast_t *c = &ctx->nodes[callee];
    if (c->type == NS_AST_EXPR) c = &ctx->nodes[c->expr.body];
    return c->type == NS_AST_PRIMARY_EXPR && c->primary_expr.token.type == NS_TOKEN_IDENTIFIER &&
           ns_str_equals_STR(c->primary_expr.token.val, "print");
}

// Parse the argument at the cursor as a format string when it is a lone
// interpolating string literal. Returns false, cursor untouched, otherwise.
static ns_bool ns_parse_print_literal(ns_ast_ctx *ctx, ns_return_bool *ret) {
    ns_ast_state start = ns_save_state(ctx);
    if (!ns_parse_next_token(ctx) || ctx->token.type != NS_TOKEN_STR_LITERAL ||
        !ns_parse_literal_has_interp(ctx->token.val)) {
        ns_restore_state(ctx, start);
        return false;
    }
    ns_bool alone = ns_parse_next_token(ctx) &&
                    (ctx->token.type == NS_TOKEN_CLOSE_PAREN || ctx->token.type == NS_TOKEN_COMMA);
    if (!alone) {
        ns_restore_state(ctx, start);
        return false;
    }
    ns_restore_state(ctx, start);
    ns_parse_next_token(ctx);
    ctx->token.type = NS_TOKEN_STR_FORMAT;
    *ret = ns_parse_str_format(ctx);
    return true;
}

ns_return_bool ns_parse_call_expr(ns_ast_ctx *ctx, int callee) {
    ns_return_bool ret;
    ns_ast_state state = ns_save_state(ctx);
    ns_ast_t n = {.type = NS_AST_CALL_EXPR, .state = state, .call_expr = { .callee = callee, .arg_count = 0, .rt = -1}};
    ns_bool print_call = ns_parse_callee_is_print(ctx, callee);
    // an empty arg list still falls through to the trailing-block check below,
    // so `f() { in ... }` attaches the block as the only argument
    if (!ns_token_require(ctx, NS_TOKEN_CLOSE_PAREN)) {
        i32 next = 0;
        do {
            if (!print_call || !ns_parse_print_literal(ctx, &ret)) ret = ns_parse_expr(ctx);
            if (ns_return_is_error(ret)) return ret;
            if (!ret.r) break;

            next = next == 0 ? n.next = ctx->current : (ctx->nodes[next].next = ctx->current);
            n.call_expr.arg_count++;

            ns_parse_next_token(ctx);
            if (ctx->token.type == NS_TOKEN_COMMA) {
                continue;
            } else if (ctx->token.type == NS_TOKEN_CLOSE_PAREN) {
                break;
            } else {
                return ns_return_error(bool, ns_ast_code_loc(ctx), NS_ERR_SYNTAX, "expected ',' or ')'");
            }
        } while (ret.r);

        if (ctx->token.type != NS_TOKEN_CLOSE_PAREN) {
            return ns_return_error(bool, ns_ast_code_loc(ctx), NS_ERR_SYNTAX, "expected ')'");
        }
    }

    ns_ast_push(ctx, n);
    i32 call_index = ctx->current;

    // check for trailing block
    ns_ast_state block_state = ns_save_state(ctx);
    if (ns_parse_trailing_block_ahead(ctx)) {
        ns_return_bool block_ret = ns_parse_block_expr(ctx);
        if (ns_return_is_error(block_ret)) return block_ret;
        if (block_ret.r) {
            i32 block_node = ctx->current;
            i32 block_expr = ns_ast_push_expr(ctx, block_state, block_node);
            ns_ast_t *call = &ctx->nodes[call_index];
            assert(call != NULL && call->type == NS_AST_CALL_EXPR);
            if (call->next == 0) {
                call->next = block_expr;
            } else {
                i32 arg = call->next;
                while (ctx->nodes[arg].next != 0) {
                    arg = ctx->nodes[arg].next;
                }
                ctx->nodes[arg].next = block_expr;
            }
            call->call_expr.arg_count++;
            ctx->current = call_index;
            return ns_return_ok(bool, true);
        }
    }
    ns_restore_state(ctx, block_state);

    ctx->current = call_index;
    return ns_return_ok(bool, true);
}

ns_return_bool ns_parse_str_format(ns_ast_ctx *ctx) {
    ns_ast_state state = (ns_ast_state){.f = ctx->last_f, .l = ctx->token.line, .o = ctx->last_f - ctx->token.line_start};

    ns_str fmt = ctx->token.val;
    ns_ast_t n = {.type = NS_AST_STR_FMT_EXPR, .state = state, .str_fmt = {.expr_count = 0, .fmt = fmt, .expr = 0}};
    ns_ast_state end_state = (ns_ast_state){.f = state.f + fmt.len + 2, .l = state.l, .o = state.o + fmt.len + 2};
    i32 source_len = ctx->source.len;

    // parse format string. Track the previous embedded-expr node by index, not
    // pointer: pushing nodes can realloc ctx->nodes and invalidate pointers.
    i32 prev = -1; // -1 links into the (local) str_fmt node n
    i32 i = 0;
    while (i < fmt.len) {
        if (fmt.data[i] == '{' && (i == 0 || (i > 0 && fmt.data[i - 1] != '\\'))) {
            i32 start = ++i;
            ns_ast_state expr_state = (ns_ast_state){.f = state.f + start + 1, .l = state.l, .o = state.o + start + 1};
            ns_restore_state(ctx, expr_state);

            // Let the parser consume nested braces in match expressions and
            // struct literals before reading the interpolation's closing brace.
            ctx->source.len = state.f + 1 + fmt.len;
            ns_return_bool ret = ns_parse_expr(ctx);
            ctx->source.len = source_len;
            if (ns_return_is_error(ret)) return ret;
            if (!ns_token_require(ctx, NS_TOKEN_CLOSE_BRACE) || ctx->f >= end_state.f)
                return ns_return_error(bool, ns_ast_state_loc(ctx, expr_state), NS_ERR_SYNTAX, "missing '}'.");
            i = ctx->f - state.f - 1;
            if (ret.r) {
                n.str_fmt.expr_count++;
                ns_ast_push_expr(ctx, expr_state, ctx->current);
                i32 cur = ctx->current;
                ctx->nodes[cur].expr.format_end = i;
                if (prev < 0) n.str_fmt.expr = cur;
                else ctx->nodes[prev].next = cur;
                prev = cur;
            } else {
                return ns_return_error(bool, ns_ast_state_loc(ctx, expr_state), NS_ERR_SYNTAX, "expected expression.");
            }
        } else {
            i++;
        }
    }
    ctx->source.len = source_len;

    if (n.str_fmt.expr_count == 0) {
        // No interpolation: the format string is a plain literal operand.
        n = (ns_ast_t){.type = NS_AST_PRIMARY_EXPR, .state = state, .primary_expr = {.token = ctx->token}};
        ns_ast_push(ctx, n);
        return ns_return_ok(bool, true);
    }

    ns_ast_push(ctx, n);
    ns_restore_state(ctx, end_state);
    return ns_return_ok(bool, true);
}

ns_bool ns_ast_type_label_is_container(ns_ast_t *n) {
    return n->type == NS_AST_TYPE_LABEL &&
           (n->type_label.is_array || n->type_label.is_dict || n->type_label.is_set);
}

ns_bool ns_parse_bracket_container_ctor_ahead(ns_ast_ctx *ctx) {
    ns_ast_state state = ns_save_state(ctx);
    ns_bool ret = false;
    i32 depth = 0;

    if (ns_parse_next_token(ctx) && ctx->token.type == NS_TOKEN_OPEN_BRACKET) {
        depth = 1;
        while (depth > 0 && ns_parse_next_token(ctx)) {
            if (ctx->token.type == NS_TOKEN_OPEN_BRACKET) depth++;
            else if (ctx->token.type == NS_TOKEN_CLOSE_BRACKET) depth--;
            else if (ctx->token.type == NS_TOKEN_EOF) break;
        }
        if (depth == 0 && ns_parse_next_token(ctx) && ctx->token.type == NS_TOKEN_OPEN_PAREN) {
            ret = true;
        }
    }

    ns_restore_state(ctx, state);
    return ret;
}

ns_return_bool ns_parse_array_expr(ns_ast_ctx *ctx) {
    ns_return_bool ret;
    // [type](expr), [key: value](expr), set[type](expr)
    ns_ast_state state = ns_save_state(ctx);
    ns_bool try_container_ctor = ns_parse_bracket_container_ctor_ahead(ctx);
    if (!try_container_ctor) {
        ns_ast_state set_state = ns_save_state(ctx);
        if (ns_parse_identifier(ctx) && ns_str_equals_STR(ctx->token.val, "set")) {
            try_container_ctor = true;
        }
        ns_restore_state(ctx, set_state);
    }

    if (try_container_ctor) {
        ret = ns_parse_type_label(ctx);
        if (ns_return_is_error(ret)) return ret;
        if (!ret.r || !ns_ast_type_label_is_container(&ctx->nodes[ctx->current])) {
            ns_restore_state(ctx, state);
            return ns_return_ok(bool, false);
        }

        ns_ast_t n = {.type = NS_AST_ARRAY_EXPR, .state = state, .array_expr = {.type = ctx->current}};
        if (ns_token_require(ctx, NS_TOKEN_OPEN_PAREN)) {
            ret = ns_parse_expr(ctx);
            if (ns_return_is_error(ret)) return ret;
            if (!ret.r) {
                return ns_return_error(bool, ns_ast_state_loc(ctx, state), NS_ERR_SYNTAX, "expected expression after '('");
            }

            n.array_expr.count_expr = ctx->current;
            if (!ns_token_require(ctx, NS_TOKEN_CLOSE_PAREN)) {
                return ns_return_error(bool, ns_ast_state_loc(ctx, state), NS_ERR_SYNTAX, "expected ')' after expression");
            }

            ns_ast_push(ctx, n);
            return ns_return_ok(bool, true);
        }

        return ns_return_error(bool, ns_ast_state_loc(ctx, state), NS_ERR_SYNTAX, "expected '(' after container type");
    }

    // [expr, expr, ...]
    if (!ns_token_require(ctx, NS_TOKEN_OPEN_BRACKET)) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }

    ns_ast_t n = {.type = NS_AST_ARRAY_EXPR, .state = state, .array_expr = {.literal = true}};
    ns_token_skip_eol(ctx);
    if (ns_token_require(ctx, NS_TOKEN_CLOSE_BRACKET)) {
        ns_ast_push(ctx, n);
        return ns_return_ok(bool, true);
    }

    i32 next = 0;
    do {
        ret = ns_parse_expr(ctx);
        if (ns_return_is_error(ret)) return ret;
        if (!ret.r) {
            return ns_return_error(bool, ns_ast_state_loc(ctx, state), NS_ERR_SYNTAX, "expected expression in array literal");
        }

        next = next == 0 ? n.next = ctx->current : (ctx->nodes[next].next = ctx->current);
        n.array_expr.elem_count++;

        ns_token_skip_eol(ctx);
        ns_ast_state sep_state = ns_save_state(ctx);
        ns_parse_next_token(ctx);
        if (ctx->token.type == NS_TOKEN_COMMA) {
            ns_token_skip_eol(ctx);
            ns_ast_state close_state = ns_save_state(ctx);
            if (ns_token_require(ctx, NS_TOKEN_CLOSE_BRACKET)) {
                ns_ast_push(ctx, n);
                return ns_return_ok(bool, true);
            }
            ns_restore_state(ctx, close_state);
            continue;
        }
        if (ctx->token.type == NS_TOKEN_CLOSE_BRACKET) break;

        ns_restore_state(ctx, sep_state);
        if (!ns_token_require(ctx, NS_TOKEN_CLOSE_BRACKET)) {
            return ns_return_error(bool, ns_ast_state_loc(ctx, state), NS_ERR_SYNTAX, "expected ',' or ']' in array literal");
        }
        break;
    } while (1);

    ns_ast_push(ctx, n);
    return ns_return_ok(bool, true);
}

ns_return_bool ns_parse_primary_expr(ns_ast_ctx *ctx) {
    ns_ast_state state = ns_save_state(ctx);
    if (ns_parse_next_token(ctx)) {
        switch (ctx->token.type) {
        case NS_TOKEN_INT_LITERAL:
        case NS_TOKEN_FLT_LITERAL:
        case NS_TOKEN_STR_LITERAL:
        case NS_TOKEN_TRUE:
        case NS_TOKEN_FALSE:
        case NS_TOKEN_NIL:
        case NS_TOKEN_TYPE:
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
        case NS_TOKEN_TYPE_ANY:
        case NS_TOKEN_TYPE_VOID: {
            ns_ast_t n = {.type = NS_AST_PRIMARY_EXPR, .state = state, .primary_expr = {.token = ctx->token}};
            ns_ast_push(ctx, n);
            return ns_return_ok(bool, true);
        } break;
        case NS_TOKEN_STR_FORMAT: {
            return ns_parse_str_format(ctx);
        } break;
        case NS_TOKEN_IDENTIFIER: {
            ns_ast_t n = {.type = NS_AST_PRIMARY_EXPR, .state = state, .primary_expr = {.token = ctx->token}};
            ns_ast_push(ctx, n);
            return ns_return_ok(bool, true);
        } break;

        default:
            ns_restore_state(ctx, state);
            return ns_return_ok(bool, false);
        }
    }

    ns_restore_state(ctx, state);
    return ns_return_ok(bool, false);
}

ns_return_bool ns_parse_cast_expr(ns_ast_ctx *ctx, i32 operand) {
    ns_ast_state state = ns_save_state(ctx);
    if (ns_token_require(ctx, NS_TOKEN_AS)) {
        if (ns_token_require_type(ctx)) {
            ns_ast_t n = {.type = NS_AST_CAST_EXPR, .state = state, .cast_expr = {.expr = operand, .type = ctx->token}};
            ns_ast_push(ctx, n);
            return ns_return_ok(bool, true);
        } else {
            return ns_return_error(bool, ns_ast_state_loc(ctx, state), NS_ERR_SYNTAX, "expected type after 'as'");
        }
    }

    ns_restore_state(ctx, state);
    return ns_return_ok(bool, false);
}

ns_return_bool ns_parse_designated_field(ns_ast_ctx *ctx) {
    ns_return_bool ret;
    ns_ast_state state = ns_save_state(ctx);
    ns_ast_t n = {.type = NS_AST_FIELD_DEF, .state = state, .field_def = {.name = ctx->token}};
    if (ns_parse_identifier(ctx)) {
        if (ns_token_require(ctx, NS_TOKEN_COLON)) {
            ret = ns_parse_expr(ctx);
            if (ns_return_is_error(ret)) return ret;
            if (ret.r) {
                n.field_def.expr = ctx->current;
                ns_ast_push(ctx, n);
                return ns_return_ok(bool, true);
            } else {
                return ns_return_error(bool, ns_ast_state_loc(ctx, state), NS_ERR_SYNTAX, "expected expression after ':'");
            }
        }
    }
    ns_restore_state(ctx, state);
    return ns_return_ok(bool, false);
}

static ns_return_bool ns_parse_positional_field(ns_ast_ctx *ctx) {
    ns_ast_state state = ns_save_state(ctx);
    ns_return_bool ret = ns_parse_expr(ctx);
    if (ns_return_is_error(ret) || !ret.r) return ret;

    ns_ast_t n = {.type = NS_AST_FIELD_DEF, .state = state, .field_def = {.expr = ctx->current}};
    ns_ast_push(ctx, n);
    return ns_return_ok(bool, true);
}

// struct { a: 1, b: 2 } or struct { 1, 2 }; the two forms may not mix.
ns_return_bool ns_parse_designated_expr(ns_ast_ctx *ctx, i32 st) {
    ns_return_bool ret;
    ns_ast_state state = ns_save_state(ctx);

    ns_token_skip_eol(ctx);
    ns_ast_t n = {.type = NS_AST_DESIG_EXPR, .state = state, .desig_expr = {.name = ctx->nodes[st].primary_expr.token}};
    if (!ns_token_require(ctx, NS_TOKEN_OPEN_BRACE)) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }
    

    i32 next = 0;
    i32 mode = 0; // 1: named, 2: positional
    ns_token_skip_eol(ctx);
    do {
        ns_ast_state field_state = ns_save_state(ctx);
        ns_parse_next_token(ctx);
        if (ctx->token.type == NS_TOKEN_CLOSE_BRACE) {
            ns_restore_state(ctx, field_state);
            break;
        }
        ns_restore_state(ctx, field_state);

        ret = ns_parse_designated_field(ctx);
        if (ns_return_is_error(ret)) return ret;
        if (ret.r) {
            if (mode == 2) {
                return ns_return_error(bool, ns_ast_state_loc(ctx, ctx->nodes[ctx->current].state), NS_ERR_SYNTAX,
                                       "designated expr cannot mix positional and named fields.");
            }
            mode = 1;
        } else {
            ret = ns_parse_positional_field(ctx);
            if (ns_return_is_error(ret)) return ret;
            if (!ret.r) break;
            if (mode == 1) {
                return ns_return_error(bool, ns_ast_state_loc(ctx, ctx->nodes[ctx->current].state), NS_ERR_SYNTAX,
                                       "designated expr cannot mix named and positional fields.");
            }
            mode = 2;
        }

        next = next == 0 ? n.next = ctx->current : (ctx->nodes[next].next = ctx->current);
        n.desig_expr.count++;

        ns_token_skip_eol(ctx);
        ns_ast_state next_state = ns_save_state(ctx);
        ns_parse_next_token(ctx);
        if (ctx->token.type == NS_TOKEN_COMMA) {
            ns_token_skip_eol(ctx);
            continue;
        } else {
            ns_restore_state(ctx, next_state);
            break;
        }
    } while (1);

    if (!ns_token_require(ctx, NS_TOKEN_CLOSE_BRACE)) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }

    n.desig_expr.positional = mode == 2;
    ns_ast_push(ctx, n);
    return ns_return_ok(bool, true);
}

ns_return_bool ns_parse_member_expr(ns_ast_ctx *ctx, i32 operand) {
    // Build member chains left-associatively: `o.mid.a` is `(o.mid).a`, so
    // every member node's right is a plain field identifier and the type
    // checker/evaluator resolve the chain by recursing into left.
    ns_ast_state state = ns_save_state(ctx);
    ns_bool any = false;
    while (ns_token_require(ctx, NS_TOKEN_DOT)) {
        if (!ns_token_require(ctx, NS_TOKEN_IDENTIFIER)) {
            return ns_return_error(bool, ns_ast_state_loc(ctx, state), NS_ERR_SYNTAX, "expected identifier after '.'");
        }
        // Store the field node in member_expr.right (not .next): .next is
        // reused by argument-list/sibling linking and would otherwise be
        // overwritten, detaching the field.
        ns_ast_t token = {.type = NS_AST_PRIMARY_EXPR, .state = state, .primary_expr = {.token = ctx->token}};
        i32 t = ns_ast_push(ctx, token);
        ns_ast_t n = {.type = NS_AST_MEMBER_EXPR, .state = state, .member_expr = {.left = operand, .right = t}};
        operand = ns_ast_push(ctx, n);
        any = true;
        state = ns_save_state(ctx);
    }

    ns_restore_state(ctx, state);
    return ns_return_ok(bool, any);
}

/*
 * parse postfix expression
 * operand: 
 */
ns_return_bool ns_parse_postfix_expr(ns_ast_ctx *ctx, i32 operand) {
    ns_return_bool ret;
    ns_ast_state primary_state = ns_save_state(ctx);

    if (operand == 0) {
        ret = ns_parse_primary_expr(ctx);
        if (ns_return_is_error(ret)) return ret;
        if (!ret.r) {
            ns_restore_state(ctx, primary_state);
            return ns_return_ok(bool, false);
        }
        operand = ctx->current;
    }
    ns_ast_state state = ns_save_state(ctx);

    // parse postfix '(' [expr]* [,expr]* ')'
    ns_restore_state(ctx, state);
    if (ns_token_require(ctx, NS_TOKEN_OPEN_PAREN)) {
        ret = ns_parse_call_expr(ctx, operand);
        if (ns_return_is_error(ret)) return ret;
        if (ret.r) {
            return ns_return_ok(bool, true);
        } else {
            return ns_return_error(bool, ns_ast_state_loc(ctx, state), NS_ERR_SYNTAX, "expected call expression after '('");
        }
    }

    // Parse postfix { [a: expr]*, [b: expr]* }. When an expression is being
    // parsed immediately before a statement block (`if !visible { ... }`),
    // the brace belongs to that statement unless it unambiguously starts a
    // named designated expression. This check also matters when this function
    // is reached through a unary operand; otherwise the statement body is
    // consumed as `visible { ... }` and its first statement gets the misleading
    // diagnostic "unexpected expr."
    ns_restore_state(ctx, state);
    if (ctx->block_expr_depth != (i32)ns_array_length(ctx->scopes) ||
        ns_parse_named_designated_ahead(ctx)) {
        ret = ns_parse_designated_expr(ctx, operand);
        if (ns_return_is_error(ret)) return ret;
        if (ret.r) {
            return ns_return_ok(bool, true);
        }
    }

    //  parse postfix '[' expr ']'
    ns_restore_state(ctx, state);
    if (ns_token_require(ctx, NS_TOKEN_OPEN_BRACKET)) {
        ns_return_bool ret = ns_parse_expr(ctx);
        if (ns_return_is_error(ret)) return ret;

        if (ret.r && ns_token_require(ctx, NS_TOKEN_CLOSE_BRACKET)) {
            ns_ast_t n = {.type = NS_AST_INDEX_EXPR, .state = state, .index_expr = {.table = operand, .expr = ctx->current}};
            ns_ast_push(ctx, n);
            return ns_return_ok(bool, true);
        } else {
            return ns_return_error(bool, ns_ast_state_loc(ctx, state), NS_ERR_SYNTAX, "expected expression after '['");
        }
    }

    // parse postfix '.' identifier
    ns_restore_state(ctx, state);
    ret = ns_parse_member_expr(ctx, operand);
    if (ns_return_is_error(ret)) return ret;
    if (ret.r) {
        return ns_return_ok(bool, true);
    }

    ns_restore_state(ctx, state);
    return ns_return_ok(bool, false);
}

// Parse the operand of a prefix unary operator. Besides a postfix/primary
// operand, a parenthesized sub-expression `(expr)` is accepted so negating a
// compound expression - `!(a == b)`, `-(x + y)`, `ref (v)` - parses correctly.
// On success ctx->current holds the operand node.
ns_return_bool ns_parse_unary_operand(ns_ast_ctx *ctx) {
    ns_ast_state operand_state = ns_save_state(ctx);

    // nested unary operand: `!!a`, `- -a`, `~~a`. ns_parse_unary_expr restores
    // and reports false when the next token is not a unary operator, so this is
    // safe to try first; each recursion consumes one operator token.
    ns_return_bool nested = ns_parse_unary_expr(ctx);
    if (ns_return_is_error(nested)) return nested;
    if (nested.r) return ns_return_ok(bool, true);
    ns_restore_state(ctx, operand_state);

    // parenthesized operand: '(' expr ')'
    if (ns_token_require(ctx, NS_TOKEN_OPEN_PAREN)) {
        ns_return_bool ret = ns_parse_expr(ctx);
        if (ns_return_is_error(ret)) return ret;
        if (ret.r && ns_token_require(ctx, NS_TOKEN_CLOSE_PAREN)) {
            ns_ast_push_expr(ctx, operand_state, ctx->current);
            return ns_return_ok(bool, true);
        }
        ns_restore_state(ctx, operand_state);
    }

    // postfix operand (call/index/member chains on a primary). One call folds a
    // single postfix step onto its operand, so keep folding while steps remain:
    // the whole chain is the operand of the prefix operator (`!a[i].alive`).
    // The ordinary expression parser reaches the same shape by looping over its
    // operand stack instead.
    ns_return_bool ret = ns_parse_postfix_expr(ctx, 0);
    if (ns_return_is_error(ret)) return ret;
    if (ret.r) {
        do {
            ns_return_bool more = ns_parse_postfix_expr(ctx, ctx->current);
            if (ns_return_is_error(more)) return more;
            if (!more.r) break;
        } while (1);
        return ns_return_ok(bool, true);
    }

    // bare primary operand
    ns_restore_state(ctx, operand_state);
    return ns_parse_primary_expr(ctx);
}

ns_return_bool ns_parse_unary_expr(ns_ast_ctx *ctx) {
    ns_ast_state state = ns_save_state(ctx);
    ns_parse_next_token(ctx);
    ns_bool is_unary = ctx->token.type == NS_TOKEN_BIT_INVERT_OP ||
                       ctx->token.type == NS_TOKEN_CMP_OP ||
                       ctx->token.type == NS_TOKEN_REF ||
                       ctx->token.type == NS_TOKEN_AWAIT ||
                       (ctx->token.type == NS_TOKEN_ADD_OP && ns_str_equals_STR(ctx->token.val, "-"));
    if (!is_unary) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }

    ns_ast_t n = {.type = NS_AST_UNARY_EXPR, .state = state, .unary_expr = {.op = ctx->token}};
    ns_return_bool ret = ns_parse_unary_operand(ctx);
    if (ns_return_is_error(ret)) return ret;
    if (!ret.r) {
        ns_code_loc loc = ns_ast_state_loc(ctx, state);
        return ns_return_error(bool, loc, NS_ERR_SYNTAX, "expected expression after unary operator");
    }
    n.unary_expr.expr = ctx->current;
    ns_ast_push(ctx, n);
    return ns_return_ok(bool, true);
}

// { [(args) [-> ret]] in body }
ns_return_bool ns_parse_block_expr(ns_ast_ctx *ctx) {
    ns_return_bool ret;
    ns_ast_state state = ns_save_state(ctx);
    if (!ns_token_require(ctx, NS_TOKEN_OPEN_BRACE)) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }

    ns_ast_t n = {.type = NS_AST_BLOCK_EXPR, .state = state, .block_expr = {.arg_count = 0}};
    ns_token_skip_eol(ctx);
    i32 next = 0;
    do {
        ret = ns_parse_arg(ctx, false);
        if (ns_return_is_error(ret)) return ret;
        if (!ret.r) {
            // A failed argument parse rewinds the cursor. Consume the
            // delimiter here, as on the nonempty argument path below.
            ns_parse_next_token(ctx);
            break;
        }

        next = next == 0 ? n.next = ctx->current : (ctx->nodes[next].next = ctx->current);
        n.block_expr.arg_count++;
        ns_token_skip_eol(ctx);
        ns_parse_next_token(ctx);
        if (ctx->token.type == NS_TOKEN_COMMA || ctx->token.type == NS_TOKEN_EOL) {
            continue;
        } else {
            break;
        }
    } while(1);

    

    // [-> ret_type]
    if (ctx->token.type == NS_TOKEN_RETURN_TYPE) {
        ns_return_bool ret = ns_parse_type_label(ctx);
        if (ns_return_is_error(ret)) return ret;
        if (ret.r) {
            n.block_expr.ret = ctx->current;
        }
        ns_token_skip_eol(ctx);
        ns_parse_next_token(ctx);
    }
    // require in
    if (ctx->token.type != NS_TOKEN_IN) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }

    // Both paths have consumed 'in'. The next token starts the body.

    ret = ns_parse_compound_stmt(ctx, false);
    if (ns_return_is_error(ret)) return ret;
    if (!ret.r) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }

    n.block_expr.body = ctx->current;
    if (!ns_ast_return_tail(ctx, ctx->current, n.block_expr.ret))
        return ns_return_error(bool, ns_ast_state_loc(ctx, state), NS_ERR_SYNTAX, "non-void block must return a value on every path.");
    ctx->current = ns_ast_push(ctx, n);
    return ns_return_ok(bool, true);
}

ns_return_bool ns_parse_expr(ns_ast_ctx *ctx) {
    i32 stack_top = ns_array_length(ctx->stack);
    i32 op_top = ns_array_length(ctx->op_stack);
    ns_ast_expr_scope scope = (ns_ast_expr_scope){.stack_top = stack_top, .op_top = op_top, .pre = 0};
    ns_array_push(ctx->scopes, scope);

    ns_return_bool ret;
    ns_ast_state state;
    i32 source_len = ctx->source.len;
    do {
        state = ns_save_state(ctx);
        if (!ns_parse_next_token(ctx)) {
            if (ctx->token.type == NS_TOKEN_EOF || ctx->f > source_len) {
                goto rewind;
            }
            return ns_return_ok(bool, false);
        }

        switch (ctx->token.type) {
        case NS_TOKEN_MATCH:
            ns_restore_state(ctx, state);
            ret = ns_parse_match(ctx, true);
            if (ns_return_is_error(ret)) return ret;
            ns_parse_stack_push_operand(ctx, ctx->current);
            break;
        case NS_TOKEN_IDENTIFIER: {
            // An obsolete range separator must not be parsed as another operand.
            if (ns_parse_stack_leading_operand(ctx) && ns_str_equals_STR(ctx->token.val, "to"))
                return ns_return_error(bool, ns_ast_state_loc(ctx, state), NS_ERR_SYNTAX, "use '..' or '..<' for a range.");
            if (ns_str_equals_STR(ctx->token.val, "set")) {
                ns_ast_state next_state = ns_save_state(ctx);
                ns_parse_next_token(ctx);
                if (ctx->token.type == NS_TOKEN_OPEN_BRACKET) {
                    ns_restore_state(ctx, state);
                    ret = ns_parse_array_expr(ctx);
                    if (ns_return_is_error(ret)) return ret;
                    if (ret.r) {
                        ns_parse_stack_push_operand(ctx, ctx->current);
                        break;
                    }
                    return ns_return_error(bool, ns_ast_state_loc(ctx, state), NS_ERR_SYNTAX, "expected set expression");
                }
                ns_restore_state(ctx, next_state);
            }
            ns_restore_state(ctx, state);

            ret = ns_parse_primary_expr(ctx);
            if (ns_return_is_error(ret)) return ret;

            if (ret.r) {
                ns_parse_stack_push_operand(ctx, ctx->current);
            } else {
                ns_code_loc loc = ns_ast_code_loc(ctx);
                return ns_return_error(bool, loc, NS_ERR_SYNTAX, "expected primary expression");
            }
        } break;
        case NS_TOKEN_INT_LITERAL:
        case NS_TOKEN_FLT_LITERAL:
        case NS_TOKEN_STR_FORMAT:
        case NS_TOKEN_STR_LITERAL:
        case NS_TOKEN_TRUE:
        case NS_TOKEN_FALSE:
        case NS_TOKEN_NIL:
        case NS_TOKEN_TYPE:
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
        case NS_TOKEN_TYPE_ANY:
        case NS_TOKEN_TYPE_VOID: {
            ns_restore_state(ctx, state);

            ret = ns_parse_primary_expr(ctx);
            if (ns_return_is_error(ret)) return ret;

            if (ret.r) {
                ns_parse_stack_push_operand(ctx, ctx->current);
            } else {
                ns_code_loc loc = ns_ast_code_loc(ctx);
                return ns_return_error(bool, loc, NS_ERR_SYNTAX, "expected primary expression");
            }
        } break;

        case NS_TOKEN_ASSIGN:
        case NS_TOKEN_REF:
        case NS_TOKEN_ASSIGN_OP:
        case NS_TOKEN_ADD_OP:
        case NS_TOKEN_MUL_OP:
        case NS_TOKEN_BITWISE_OP:
        case NS_TOKEN_SHIFT_OP:
        case NS_TOKEN_REL_OP:
        case NS_TOKEN_EQ_OP:
        case NS_TOKEN_CMP_OP:
        case NS_TOKEN_BIT_INVERT_OP:
        case NS_TOKEN_LOGIC_OP: {
            // first token is operator
            if (ns_parse_stack_leading_operator(ctx) ||
                ns_parse_stack_empty(ctx)) {
                ns_restore_state(ctx, state);

                ns_return_bool ret = ns_parse_unary_expr(ctx);
                if (ns_return_is_error(ret)) return ret;
                if (ret.r) {
                    ns_parse_stack_push_operand(ctx, ctx->current);
                    break;
                } else {
                    ns_code_loc loc = ns_ast_state_loc(ctx, state);
                    return ns_return_error(bool, loc, NS_ERR_SYNTAX, "expected unary expression");
                }
            } else {
                ns_parse_stack_push_operator(ctx, ns_ast_push(ctx, (ns_ast_t){.type = NS_AST_BINARY_EXPR, .state = state, .binary_expr = {.op = ctx->token}}));
            }
        } break;
        case NS_TOKEN_OPEN_PAREN: {
            if (ns_parse_stack_leading_operator(ctx) ||
                ns_parse_stack_empty(ctx)) {

                ns_return_bool ret = ns_parse_expr(ctx);
                if (ns_return_is_error(ret)) return ret;
                if (ret.r &&
                    ns_token_require(ctx, NS_TOKEN_CLOSE_PAREN)) {
                    ns_parse_stack_push_operand(ctx, ns_ast_push_expr(ctx, state, ctx->current));
                    break;
                } else {
                    return ns_return_error(bool, ns_ast_state_loc(ctx, state), NS_ERR_SYNTAX, "expected valid expression after '('");
                }
            } else {
                i32 callee = ns_parse_stack_pop(ctx);
                ret = ns_parse_call_expr(ctx, callee);
                if (ns_return_is_error(ret)) return ret;
                if (!ret.r) {
                    return ns_return_error(bool, ns_ast_state_loc(ctx, state), NS_ERR_SYNTAX, "expected call expression after '('");
                }
                ns_parse_stack_push_operand(ctx, ns_ast_push_expr(ctx, state, ctx->current));
                break;
            }
        } break;

        case NS_TOKEN_AWAIT: { // prefix `await expr` suspends on a task operand
            ns_restore_state(ctx, state);
            ns_return_bool ret = ns_parse_unary_expr(ctx);
            if (ns_return_is_error(ret)) return ret;
            if (ret.r) {
                ns_parse_stack_push_operand(ctx, ctx->current);
                break;
            }
            return ns_return_error(bool, ns_ast_state_loc(ctx, state), NS_ERR_SYNTAX, "expected expression after 'await'");
        } break;

        case NS_TOKEN_AS: {
            if (ns_parse_stack_leading_operand(ctx)) {
                i32 operand = ns_parse_stack_pop(ctx);
                ns_restore_state(ctx, state);
                ns_return_bool ret = ns_parse_cast_expr(ctx, operand);
                if (ns_return_is_error(ret)) return ret;

                if (ret.r) {
                    ns_parse_stack_push_operand(ctx, ctx->current);
                    break;
                } else {
                    return ns_return_error(bool, ns_ast_state_loc(ctx, state), NS_ERR_SYNTAX, "expected type after 'as'");
                }
            }
            return ns_return_error(bool, ns_ast_state_loc(ctx, state), NS_ERR_SYNTAX, "expected operand before 'as'");
        } break;
        case NS_TOKEN_DOT:
        case NS_TOKEN_OPEN_BRACKET:
        case NS_TOKEN_OPEN_BRACE: {
            if (ns_parse_stack_leading_operand(ctx)) {
                if (ctx->token.type == NS_TOKEN_OPEN_BRACE &&
                    ctx->block_expr_depth == (i32)ns_array_length(ctx->scopes)) {
                    ns_restore_state(ctx, state);
                    if (!ns_parse_named_designated_ahead(ctx)) goto rewind;
                }
                i32 operand = ns_parse_stack_pop(ctx);
                ns_restore_state(ctx, state);
                if (operand == 0) {
                    return ns_return_error(bool, ns_ast_state_loc(ctx, state), NS_ERR_SYNTAX, "expected operand before.");
                    break;
                }

                ns_return_bool ret = ns_parse_postfix_expr(ctx, operand);
                if (ns_return_is_error(ret)) return ret;
                if (ret.r) {
                    // A designated expr lists its fields through `next`, the
                    // same link call arguments and array elements use, so it
                    // is wrapped like a call result before it can be chained.
                    i32 result = ctx->current;
                    if (ctx->nodes[result].type == NS_AST_DESIG_EXPR) result = ns_ast_push_expr(ctx, state, result);
                    ns_parse_stack_push_operand(ctx, result);
                    break;
                } else {
                    ns_parse_stack_push_operand(ctx, operand);
                    goto rewind;
                }
            } else {
                if (ctx->token.type == NS_TOKEN_OPEN_BRACKET) { // parse array define: [type](expr)
                    ns_restore_state(ctx, state);
                    ret = ns_parse_array_expr(ctx);
                    if (ns_return_is_error(ret)) return ret;
                    if (ret.r) {
                        ns_parse_stack_push_operand(ctx, ctx->current);
                        break;
                    } else {
                        return ns_return_error(bool, ns_ast_state_loc(ctx, state), NS_ERR_SYNTAX, "expected array expression");
                    }
                } else if (ctx->token.type == NS_TOKEN_OPEN_BRACE) { // parse block define: { [(args)] [-> ret] in body }
                    ns_restore_state(ctx, state);
                    ret = ns_parse_block_expr(ctx);
                if (ns_return_is_error(ret))
                    return ret;
                if (!ret.r)
                    return ns_return_error(bool, ns_ast_state_loc(ctx, state), NS_ERR_SYNTAX, "expected block expression");
                i32 expr_index = ns_ast_push_expr(ctx, state, ctx->current);
                ns_parse_stack_push_operand(ctx, expr_index);

                break;
            }
        }
    } break;

        case NS_TOKEN_EOL: {
            // A trailing binary operator continues the expression on the
            // next line (`a == 1 ||` newline `b == 2`); anywhere else the
            // newline terminates it. A dangling operator was a syntax error
            // before, so no valid program changes meaning.
            if (ns_parse_stack_leading_operator(ctx)) {
                break;
            }
            goto rewind;
        } break;

        default:
            goto rewind;
        }
    } while ((i32)ns_array_length(ctx->stack) > stack_top);

rewind:
    ns_restore_state(ctx, state);
    ns_return_bool rewind_ret = ns_parse_expr_rewind(ctx);
    if (ns_return_is_error(rewind_ret)) return rewind_ret;
    if (rewind_ret.r) {
        scope = ns_array_pop(ctx->scopes);
        ns_array_set_length(ctx->stack, scope.stack_top);
        ns_array_set_length(ctx->op_stack, scope.op_top);
        ns_array_set_length(ctx->expr_stack, 0);
        return ns_return_ok(bool, true);
    } else {
        return ns_return_error(bool, ns_ast_code_loc(ctx), NS_ERR_SYNTAX, "invalid expression before EOL");
    }
    return ns_return_ok(bool, false);
}
