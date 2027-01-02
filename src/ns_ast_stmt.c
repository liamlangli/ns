#include "ns_ast.h"
#include "ns_token.h"

static ns_return_bool ns_parse_expr_before_block(ns_ast_ctx *ctx) {
    i32 previous = ctx->block_expr_depth;
    ctx->block_expr_depth = (i32)ns_array_length(ctx->scopes) + 1;
    ns_return_bool ret = ns_parse_expr(ctx);
    ctx->block_expr_depth = previous;
    return ret;
}

static ns_return_bool ns_parse_gen_expr_before_block(ns_ast_ctx *ctx) {
    i32 previous = ctx->block_expr_depth;
    ctx->block_expr_depth = (i32)ns_array_length(ctx->scopes) + 1;
    ns_return_bool ret = ns_parse_gen_expr(ctx);
    ctx->block_expr_depth = previous;
    return ret;
}

ns_bool ns_parse_module_stmt(ns_ast_ctx *ctx) {
    ns_ast_state state = ns_save_state(ctx);
    if (ns_token_require(ctx, NS_TOKEN_MODULE) &&
        ns_parse_identifier(ctx)) {
        ns_ast_t n = (ns_ast_t){.type = NS_AST_MODULE_STMT, .state = state, .module_stmt = { .name = ctx->token } };
        ns_ast_push(ctx, n);
        return true;
    }
    ns_restore_state(ctx, state);
    return false;
}

ns_bool ns_parse_use_stmt(ns_ast_ctx *ctx) {
    ns_ast_state state = ns_save_state(ctx);
    if (ns_token_require(ctx, NS_TOKEN_USE) && ns_parse_identifier(ctx)) {
        ns_ast_t n = (ns_ast_t){.type = NS_AST_USE_STMT, .state = state, .use_stmt = { .lib = ctx->token } };
        ns_ast_push(ctx, n);
        return true;
    }
    ns_restore_state(ctx, state);
    return false;
}

// type name = type_name
// type name = (args) to type_name
ns_return_bool ns_parse_typedef_stmt(ns_ast_ctx *ctx) {
    ns_ast_state state = ns_save_state(ctx);

    if (!ns_token_require(ctx, NS_TOKEN_TYPE)) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }
    ns_ast_t n = {.type = NS_AST_TYPE_DEF, .state = state, .type_def = {.name = ctx->token}};

    if (!ns_parse_identifier(ctx)) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }

    n.type_def.name = ctx->token;
    ns_token_skip_eol(ctx);

    if (!ns_token_require(ctx, NS_TOKEN_ASSIGN)) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }

    ns_return_bool ret = ns_parse_type_label(ctx);
    if (ns_return_is_error(ret)) return ret;
    if (ret.r) {
        n.type_def.type = ctx->current;
        n.type_def.count = 1;

        // union type: `type T = A | B | C`. Additional members are parsed as
        // type labels separated by `|` and chained through the type label's
        // `next` pointer (plain/array/named labels do not otherwise use it).
        i32 prev = n.type_def.type;
        do {
            ns_ast_state pipe_state = ns_save_state(ctx);
            ns_parse_next_token(ctx);
            ns_bool is_pipe = ctx->token.type == NS_TOKEN_BITWISE_OP &&
                              ctx->token.val.len == 1 && ctx->token.val.data[0] == '|';
            if (!is_pipe) {
                ns_restore_state(ctx, pipe_state);
                break;
            }

            ns_return_bool m = ns_parse_type_label(ctx);
            if (ns_return_is_error(m)) return m;
            if (!m.r) {
                return ns_return_error(bool, ns_ast_code_loc(ctx), NS_ERR_SYNTAX, "expected type after '|' in union type.");
            }
            ctx->nodes[prev].next = ctx->current;
            prev = ctx->current;
            n.type_def.count++;
        } while (1);

        ns_ast_push(ctx, n);
        return ns_return_ok(bool, true);
    }

    ns_restore_state(ctx, state);
    return ns_return_ok(bool, false);
}

// assert expr
ns_return_bool ns_parse_assert_stmt(ns_ast_ctx *ctx) {
    ns_ast_state state = ns_save_state(ctx);
    if (!ns_token_require(ctx, NS_TOKEN_ASSERT)) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }

    ns_ast_t n = {.type = NS_AST_ASSERT_STMT, .state = state};
    ns_return_bool ret = ns_parse_expr(ctx);
    if (ns_return_is_error(ret)) return ret;
    if (ret.r) {
        n.assert_stmt.expr = ctx->current;
        ns_ast_push(ctx, n);
        return ns_return_ok(bool, true);
    }
    ns_restore_state(ctx, state);
    return ns_return_ok(bool, false);
}

ns_return_bool ns_parse_jump_stmt(ns_ast_ctx *ctx) {
    ns_return_bool ret;
    ns_ast_state state = ns_save_state(ctx);
    // continue
    ns_ast_t n = {.type = NS_AST_JUMP_STMT, .state = state, .jump_stmt.label = ctx->token, .jump_stmt.expr = 0};
    if (ns_token_require(ctx, NS_TOKEN_CONTINUE)) {
        ns_ast_state end_state = ns_save_state(ctx);
        if (ns_token_require(ctx, NS_TOKEN_EOL)) {
            ns_ast_push(ctx, n);
            return ns_return_ok(bool, true);
        }

        // A `continue` may also end immediately before the closing brace of a
        // single-line body (`if done { continue }`). Leave the brace for the
        // enclosing compound-statement parser.
        ns_parse_next_token(ctx);
        if (ctx->token.type == NS_TOKEN_CLOSE_BRACE) {
            ns_restore_state(ctx, end_state);
            ns_ast_push(ctx, n);
            return ns_return_ok(bool, true);
        }
    }
    ns_restore_state(ctx, state);

    // break
    if (ns_token_require(ctx, NS_TOKEN_BREAK)) {
        ns_ast_push(ctx, n);
        return ns_return_ok(bool, true);
    }
    ns_restore_state(ctx, state);

    // return
    if (ns_token_require(ctx, NS_TOKEN_RETURN)) {
        ns_ast_state end_state = ns_save_state(ctx);
        if (ns_token_require(ctx, NS_TOKEN_EOL)) {
            ns_ast_push(ctx, n);
            return ns_return_ok(bool, true);
        }
        ns_restore_state(ctx, end_state);

        // A bare return may also end immediately before the closing brace of a
        // single-line body (`fn f() void { return }`). Leave the brace for the
        // enclosing compound-statement parser.
        ns_parse_next_token(ctx);
        if (ctx->token.type == NS_TOKEN_CLOSE_BRACE) {
            ns_restore_state(ctx, end_state);
            ns_ast_push(ctx, n);
            return ns_return_ok(bool, true);
        }
        ns_restore_state(ctx, end_state);

        ret = ns_parse_expr(ctx);
        if (ns_return_is_error(ret)) return ret;
        if (ret.r) {
            n.jump_stmt.expr = ctx->current;
        } else {
            return ns_return_error(bool, ns_ast_state_loc(ctx, state), NS_ERR_SYNTAX, "expected expression after 'return'");
        }
        ns_ast_push(ctx, n);
        return ns_return_ok(bool, true);
    }

    ns_restore_state(ctx, state);
    return ns_return_ok(bool, false);
}

// Lower arms to ordinary conditional blocks, shared by SSA and all shader
// targets. Each key is bound once. An expression writes its selected value
// into a result slot whose type is filled in by the semantic pass.
static i32 ns_match_local(ns_ast_ctx *ctx, ns_ast_state state, char role, i32 expr) {
    char *name = ns_malloc(48);
    i32 id = (i32)ns_array_length(ctx->nodes);
    i32 suffix = 0;
    do {
        snprintf(name, 48, "ns_match_%c%d_%d", role, id, suffix++);
    } while (ns_str_index_of(ctx->source, ns_str_cstr(name)) >= 0);
    ns_token_t tok = {.type = NS_TOKEN_IDENTIFIER, .val = ns_str_cstr(name), .line = state.l};
    return ns_ast_push(ctx, (ns_ast_t){.type = NS_AST_VAR_DEF, .state = state, .var_def = {.name = tok, .expr = expr}});
}

static i32 ns_match_binary(ns_ast_ctx *ctx, ns_ast_state state, i32 left, ns_token_type op, char *text, i32 right, ns_binary_cache_kind cache) {
    if (ctx->nodes[left].type == NS_AST_VAR_DEF) {
        ns_token_t name = ctx->nodes[left].var_def.name;
        left = ns_ast_push(ctx, (ns_ast_t){.type = NS_AST_PRIMARY_EXPR, .state = state, .primary_expr.token = name});
    }
    ns_token_t token = {.type = op, .val = ns_str_cstr(text), .line = state.l};
    return ns_ast_push(ctx, (ns_ast_t){.type = NS_AST_BINARY_EXPR, .state = state,
        .binary_expr = {.left = left, .right = right, .op = token, .rt = cache}});
}

// A block only yields its tail in a value context. Keep the prefix as
// ordinary statements so local bindings and early returns stay in scope.
static i32 ns_tail_link(ns_ast_ctx *ctx, i32 body) {
    i32 link = body;
    for (i32 j = 1; j < ctx->nodes[body].compound_stmt.count; j++)
        link = ctx->nodes[link].next;
    return link;
}

static ns_bool ns_value_tail(ns_ast_ctx *ctx, i32 body, i32 slot) {
    i32 link = ns_tail_link(ctx, body);
    i32 tail = ctx->nodes[link].next;
    if (!tail) return false;
    ns_ast_t t = ctx->nodes[tail];
    if (t.type == NS_AST_JUMP_STMT) return t.jump_stmt.label.type == NS_TOKEN_RETURN;
    if (t.type != NS_AST_BINARY_EXPR && !ns_parse_is_operand(t))
        return !slot && (t.type == NS_AST_IF_STMT || t.type == NS_AST_LOOP_STMT);
    i32 inner = t.type == NS_AST_EXPR ? t.expr.body : tail;
    ns_ast_t m = ctx->nodes[inner];
    if (m.type == NS_AST_MATCH_EXPR && !m.match_expr.result) {
        // A leading match was parsed as a statement. Its enclosing block
        // determines whether its own arms must now produce a value.
        i32 result = slot ? ns_match_local(ctx, m.state, 'v', 0) : 0;
        ctx->nodes[inner].match_expr.result = result;
        // A return context is bound after the function type is known.
        for (i32 arm = m.match_expr.first; arm; ) {
            ns_ast_t a = ctx->nodes[arm];
            i32 block = a.type == NS_AST_IF_STMT ? a.if_stmt.body : arm;
            if (!ns_value_tail(ctx, block, result)) return false;
            arm = a.type == NS_AST_IF_STMT ? a.if_stmt.else_body : 0;
        }
        if (!slot) return true;
    }
    i32 value;
    if (slot) {
        value = ns_match_binary(ctx, t.state, slot, NS_TOKEN_ASSIGN, "=", tail, NS_BINARY_CACHE_NONE);
    } else {
        ns_token_t label = {.type = NS_TOKEN_RETURN, .val = ns_str_cstr("return"), .line = t.state.l};
        value = ns_ast_push(ctx, (ns_ast_t){.type = NS_AST_JUMP_STMT, .state = t.state,
                                           .jump_stmt = {.label = label, .expr = tail}});
    }
    if (slot) ctx->nodes[link].next = value;
    else ctx->nodes[body].compound_stmt.tail_return = value;
    return true;
}

// All nodes are allocated while parsing. A closure may only learn its
// signature during type checking, when growing the AST would invalidate pointers.
ns_bool ns_ast_bind_tail(ns_ast_ctx *ctx, i32 body) {
    i32 link = ns_tail_link(ctx, body);
    i32 jump = ctx->nodes[body].compound_stmt.tail_return;
    if (jump) {
        ctx->nodes[link].next = jump;
        return true;
    }
    ns_ast_t *tail = &ctx->nodes[ctx->nodes[link].next];
    if (tail->type == NS_AST_JUMP_STMT) return tail->jump_stmt.label.type == NS_TOKEN_RETURN;
    if (tail->type == NS_AST_IF_STMT) {
        while (tail->type == NS_AST_IF_STMT) {
            if (!ns_ast_bind_tail(ctx, tail->if_stmt.body)) return false;
            tail = &ctx->nodes[tail->if_stmt.else_body];
        }
        return tail->type == NS_AST_COMPOUND_STMT && ns_ast_bind_tail(ctx, (i32)(tail - ctx->nodes));
    }
    if (tail->type == NS_AST_LOOP_STMT) {
        ns_ast_t *cond = &ctx->nodes[tail->loop_stmt.condition];
        return cond->type == NS_AST_PRIMARY_EXPR && ns_str_equals_STR(cond->primary_expr.token.val, "true");
    }
    if (tail->type != NS_AST_EXPR) return false;
    ns_ast_t *m = &ctx->nodes[tail->expr.body];
    if (m->type != NS_AST_MATCH_EXPR) return false;
    m->match_expr.returns = true;
    for (i32 arm = m->match_expr.first; arm; ) {
        ns_ast_t *a = &ctx->nodes[arm];
        i32 block = a->type == NS_AST_IF_STMT ? a->if_stmt.body : arm;
        if (!ns_ast_bind_tail(ctx, block)) return false;
        arm = a->type == NS_AST_IF_STMT ? a->if_stmt.else_body : 0;
    }
    return true;
}

ns_bool ns_ast_return_tail(ns_ast_ctx *ctx, i32 body, i32 ret) {
    if (ret && ctx->nodes[ret].type_label.name.type == NS_TOKEN_TYPE_VOID) return true;
    ns_bool valid = ns_value_tail(ctx, body, 0);
    ctx->current = body;
    return !ret || (valid && ns_ast_bind_tail(ctx, body));
}

ns_return_bool ns_parse_match(ns_ast_ctx *ctx, ns_bool expression) {
    ns_ast_state state = ns_save_state(ctx);
    if (!ns_token_require(ctx, NS_TOKEN_MATCH)) return ns_return_ok(bool, false);
    ctx->match_count++;
    ns_return_bool ret = ns_parse_expr_before_block(ctx);
    if (ns_return_is_error(ret)) return ret;
    ns_token_skip_eol(ctx);
    if (!ret.r || !ns_token_require(ctx, NS_TOKEN_OPEN_BRACE))
        return ns_return_error(bool, ns_ast_code_loc(ctx), NS_ERR_SYNTAX, "expected match subject and '{'.");
    ns_ast_t n = {.type = NS_AST_MATCH_EXPR, .state = state};
    n.match_expr.key = ns_match_local(ctx, state, 'k', ctx->current);
    if (expression) n.match_expr.result = ns_match_local(ctx, state, 'v', 0);
    i32 prev = 0, arms = 0;
    for (;;) {
        ns_token_skip_eol(ctx);
        if (ns_token_require(ctx, NS_TOKEN_CLOSE_BRACE)) break;
        ns_ast_state arm = ns_save_state(ctx);
        if (n.match_expr.fallback)
            return ns_return_error(bool, ns_ast_code_loc(ctx), NS_ERR_SYNTAX, "match else must be last.");
        i32 cond = 0;
        if (!ns_token_require(ctx, NS_TOKEN_ELSE)) {
            do {
                ns_token_skip_eol(ctx);
                ret = ns_parse_expr_before_block(ctx);
                if (ns_return_is_error(ret)) return ret;
                if (!ret.r) return ns_return_error(bool, ns_ast_code_loc(ctx), NS_ERR_SYNTAX, "expected match pattern.");
                i32 key = n.match_expr.key, lo = ctx->current, test;
                if (ns_token_require(ctx, NS_TOKEN_RANGE)) {
                    ns_bool inclusive = ctx->token.val.len == 2;
                    ns_token_skip_eol(ctx);
                    ret = ns_parse_expr_before_block(ctx);
                    if (ns_return_is_error(ret)) return ret;
                    if (!ret.r) return ns_return_error(bool, ns_ast_code_loc(ctx), NS_ERR_SYNTAX, "expected match range end.");
                    i32 hi = ctx->current;
                    i32 ge = ns_match_binary(ctx, arm, key, NS_TOKEN_REL_OP, ">=", lo, NS_BINARY_CACHE_GE);
                    i32 upper = ns_match_binary(ctx, arm, key, NS_TOKEN_REL_OP, inclusive ? "<=" : "<", hi,
                                                inclusive ? NS_BINARY_CACHE_LE : NS_BINARY_CACHE_LT);
                    test = ns_match_binary(ctx, arm, ge, NS_TOKEN_LOGIC_OP, "&&", upper, NS_BINARY_CACHE_AND);
                } else {
                    test = ns_match_binary(ctx, arm, key, NS_TOKEN_EQ_OP, "==", lo, NS_BINARY_CACHE_EQ);
                }
                cond = cond ? ns_match_binary(ctx, arm, cond, NS_TOKEN_LOGIC_OP, "||", test, NS_BINARY_CACHE_OR) : test;
            } while (ns_token_require(ctx, NS_TOKEN_COMMA));
        }
        ret = ns_parse_compound_stmt(ctx, true);
        if (ns_return_is_error(ret)) return ret;
        if (!ret.r) return ns_return_error(bool, ns_ast_code_loc(ctx), NS_ERR_SYNTAX, "expected match arm block.");
        i32 body = ctx->current;
        if (expression && !ns_value_tail(ctx, body, n.match_expr.result))
            return ns_return_error(bool, ns_ast_state_loc(ctx, arm), NS_ERR_SYNTAX, "expected match arm value.");
        if (cond) {
            i32 branch = ns_ast_push(ctx, (ns_ast_t){.type = NS_AST_IF_STMT, .state = arm,
                .if_stmt = {.condition = cond, .body = body}});
            if (prev) ctx->nodes[prev].next = ctx->nodes[prev].if_stmt.else_body = branch;
            else n.match_expr.first = branch;
            prev = branch;
            arms++;
        } else {
            n.match_expr.fallback = body;
            if (prev) ctx->nodes[prev].if_stmt.else_body = body;
        }
        ns_token_require(ctx, NS_TOKEN_COMMA);
    }
    if (!prev) return ns_return_error(bool, ns_ast_state_loc(ctx, state), NS_ERR_SYNTAX, "match requires a pattern.");
    // The checker holds pointers into the node arena while it folds labels.
    // Reserve one leaf per arm and two nodes per split before that pass.
    if (arms >= 8) {
        n.match_expr.scratch = (i32)ns_array_length(ctx->nodes);
        for (i32 j = 0; j < 2 * arms; ++j) ns_ast_push(ctx, ns_ast_nil);
    }
    n.match_expr.branch = n.match_expr.first;
    i32 id = ns_ast_push(ctx, n);
    if (!expression) ns_ast_push(ctx, (ns_ast_t){.type = NS_AST_EXPR, .state = state, .expr.body = id});
    return ns_return_ok(bool, true);
}

ns_return_bool ns_parse_if_stmt(ns_ast_ctx *ctx) {
    ns_return_bool ret;
    ns_ast_state state = ns_save_state(ctx);

    if (!ns_token_require(ctx, NS_TOKEN_IF)) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }

    // if expression statement [else statement]
    ret = ns_parse_expr_before_block(ctx);
    if (ns_return_is_error(ret)) return ret;
    if (!ret.r) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }

    ns_ast_t n = {.type = NS_AST_IF_STMT, .state = state, .if_stmt.condition = ctx->current};
    ret = ns_parse_compound_stmt(ctx, true);
    if (ns_return_is_error(ret)) return ret;
    if (!ret.r) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }

    n.if_stmt.body = ctx->current;
    n.if_stmt.else_body = 0;

    ns_ast_state else_state = ns_save_state(ctx);
    // try parse else statement
    if (ns_token_require(ctx, NS_TOKEN_ELSE)) {
        ns_ast_state recursive_state = ns_save_state(ctx);

        ret = ns_parse_if_stmt(ctx);
        if (ns_return_is_error(ret)) return ret;
        if (ret.r) {
            n.if_stmt.else_body = ctx->current;
            ns_ast_push(ctx, n);
            return ns_return_ok(bool, true);
        }
        ns_restore_state(ctx, recursive_state);

        ret = ns_parse_compound_stmt(ctx, true);
        if (ns_return_is_error(ret)) return ret;
        if (ret.r) {
            n.if_stmt.else_body = ctx->current;
        }
        ns_ast_push(ctx, n);
        return ns_return_ok(bool, true);
    }

    ns_restore_state(ctx, else_state);
    ns_ast_push(ctx, n);
    return ns_return_ok(bool, true);
}

ns_return_bool ns_parse_for_stmt(ns_ast_ctx *ctx) {
    ns_return_bool ret;
    ns_ast_state state = ns_save_state(ctx);
    if (!ns_token_require(ctx, NS_TOKEN_FOR)) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }
    
    ret = ns_parse_gen_expr_before_block(ctx);
    if (ns_return_is_error(ret)) return ret;
    if (ret.r) {
        ns_ast_t n = {.type = NS_AST_FOR_STMT, .state = state, .for_stmt.generator = ctx->current};

        ret = ns_parse_compound_stmt(ctx, true);
        if (ns_return_is_error(ret)) return ret;
        if (ret.r) {
            n.for_stmt.body = ctx->current;
            ns_ast_push(ctx, n);
            return ns_return_ok(bool, true);
        }
    }
    ns_restore_state(ctx, state);
    return ns_return_ok(bool, false);
}

// [loop(cond) {}]  [do {body} loop(cond)]
ns_return_bool ns_parse_loop_stmt(ns_ast_ctx *ctx) {
    ns_return_bool ret;
    ns_ast_state state = ns_save_state(ctx);
    ns_ast_t n = {.type = NS_AST_LOOP_STMT, .loop_stmt.condition = 0, .loop_stmt.body = 0, .loop_stmt.do_first = false};

    // do first
    if (ns_token_require(ctx, NS_TOKEN_DO)) {
        n.loop_stmt.do_first = true;
    } else {
        ns_restore_state(ctx, state);
    }

    if (!n.loop_stmt.do_first && ns_token_require(ctx, NS_TOKEN_LOOP)) {
        n.loop_stmt.do_first = false;
        ret = ns_parse_expr_before_block(ctx);
        if (ns_return_is_error(ret)) return ret;
        if (!ret.r) {
            return ns_return_error(bool, ns_ast_state_loc(ctx, state), NS_ERR_SYNTAX, "expected expression after 'loop' statement");
        }
        n.loop_stmt.condition = ctx->current;
    }

    // loop body
    ret = ns_parse_compound_stmt(ctx, true);
    if (ns_return_is_error(ret)) return ret;
    if (!ret.r) {
        ns_restore_state(ctx, state);
        return ns_return_ok(bool, false);
    }

    n.loop_stmt.body = ctx->current;
    if (n.loop_stmt.do_first) {
        if (ns_token_require(ctx, NS_TOKEN_LOOP)) {
            ret = ns_parse_expr(ctx);
            if (ns_return_is_error(ret)) return ret;
            if (ret.r) {
                n.loop_stmt.condition = ctx->current;
                ns_ast_push(ctx, n);
                return ns_return_ok(bool, true);
            } else {
                return ns_return_error(bool, ns_ast_state_loc(ctx, state), NS_ERR_SYNTAX, "expected expression after 'loop' statement");
            }
        } else {
            return ns_return_error(bool, ns_ast_state_loc(ctx, state), NS_ERR_SYNTAX, "expected 'loop' after 'do' statement");
        }
    } else {
        ns_ast_push(ctx, n);
        return ns_return_ok(bool, true);
    }
}

ns_return_bool ns_parse_iteration_stmt(ns_ast_ctx *ctx) {
    ns_return_bool ret;
    ns_ast_state state = ns_save_state(ctx);

    // for expression statement
    ret = ns_parse_for_stmt(ctx);
    if (ns_return_is_error(ret)) return ret;
    if (ret.r) {
        return ns_return_ok(bool, true);
    }
    ns_restore_state(ctx, state);

    // loop expression statement
    ret = ns_parse_loop_stmt(ctx);
    if (ns_return_is_error(ret)) return ret;
    if (ret.r) {
        return ns_return_ok(bool, true);
    }

    ns_restore_state(ctx, state);
    return ns_return_ok(bool, false);
}

// { statement* }
ns_return_bool ns_parse_compound_stmt(ns_ast_ctx *ctx, ns_bool brace_required) {
    ns_return_bool ret;
    ns_ast_state state = ns_save_state(ctx);

    ns_token_skip_eol(ctx);
    if (!ns_token_require(ctx, NS_TOKEN_OPEN_BRACE)) {
        if (brace_required) {
            ns_restore_state(ctx, state);
            return ns_return_ok(bool, false);
        }
    }

    // direct close test
    ns_ast_state close_state = ns_save_state(ctx);
    ns_token_skip_eol(ctx);
    ns_parse_next_token(ctx);
    if (ctx->token.type == NS_TOKEN_CLOSE_BRACE) {
        ns_ast_t n = {.type = NS_AST_COMPOUND_STMT, .state = state};
        ns_ast_push(ctx, n);
        return ns_return_ok(bool, true);
    }
    ns_restore_state(ctx, close_state);

    ns_token_skip_eol(ctx);
    ns_ast_t n = {.type = NS_AST_COMPOUND_STMT, .state = state};
    i32 next = 0;
    do {
        ret = ns_parse_stmt(ctx);
        if (ns_return_is_error(ret)) return ret;
        if (!ret.r) break;

        next = next == 0 ? n.next = ctx->current : (ctx->nodes[next].next = ctx->current);
        n.compound_stmt.count++;
        ns_token_skip_eol(ctx);
        if (ns_token_require(ctx, NS_TOKEN_CLOSE_BRACE)) {
            ns_ast_push(ctx, n);
            return ns_return_ok(bool, true);
        }
    } while (1);

    ns_restore_state(ctx, state);
    return ns_return_ok(bool, false);
}

ns_return_bool ns_parse_expr_stmt(ns_ast_ctx *ctx) {
    ns_return_bool ret;
    ns_ast_state state = ns_save_state(ctx);

    ret = ns_parse_expr(ctx);
    if (ns_return_is_error(ret)) return ret;
    if (ret.r) {
        // An expression statement is terminated by a newline, end of file, or the
        // closing brace of a single-line compound body ({ stmt }). Peek the next
        // token: for '}' leave it in place so the enclosing compound statement can
        // match it, matching how var/return statements defer the terminator.
        ns_ast_state end_state = ns_save_state(ctx);
        ns_parse_next_token(ctx);
        if (ctx->token.type == NS_TOKEN_EOL || ctx->token.type == NS_TOKEN_EOF) {
            return ns_return_ok(bool, true);
        }
        if (ctx->token.type == NS_TOKEN_CLOSE_BRACE) {
            ns_restore_state(ctx, end_state);
            return ns_return_ok(bool, true);
        }
    }
    ns_restore_state(ctx, state);
    return ns_return_ok(bool, false);;
}

#define ns_parse_check_fn(f) ret = f(ctx); if (ns_return_is_error(ret)) return ret; if (ret.r) return ns_return_ok(bool, true); ns_restore_state(ctx, state);

ns_return_bool ns_parse_stmt(ns_ast_ctx *ctx) {
    ns_return_bool ret;
    ns_ast_state state = ns_save_state(ctx);

    // compound statement
    ret = ns_parse_compound_stmt(ctx, true); if (ns_return_is_error(ret)) return ret; if (ret.r) return ns_return_ok(bool, true); ns_restore_state(ctx, state);
    ns_parse_check_fn(ns_parse_var_define);
    ns_parse_check_fn(ns_parse_assert_stmt);
    ns_parse_check_fn(ns_parse_jump_stmt);
    ret = ns_parse_match(ctx, false);
    if (ns_return_is_error(ret) || ret.r) return ret;
    ns_parse_check_fn(ns_parse_if_stmt);
    ns_parse_check_fn(ns_parse_iteration_stmt);
    ns_parse_check_fn(ns_parse_expr_stmt);

    return ns_return_ok(bool, false);
}

ns_return_bool ns_parse_global_define(ns_ast_ctx *ctx) {
    ns_return_bool ret;
    ns_ast_state state = ns_save_state(ctx);
    if (ns_parse_use_stmt(ctx)) return ns_return_ok(bool, true);
    ns_restore_state(ctx, state);

    if (ns_parse_module_stmt(ctx)) return ns_return_ok(bool, true);
    ns_restore_state(ctx, state);

    ns_parse_check_fn(ns_parse_var_define);
    ns_parse_check_fn(ns_parse_fn_define);
    ns_parse_check_fn(ns_parse_op_fn_define);
    ns_parse_check_fn(ns_parse_typedef_stmt);
    ns_parse_check_fn(ns_parse_enum_def);
    ns_parse_check_fn(ns_parse_struct_def);
    ns_parse_check_fn(ns_parse_stmt);
    ns_parse_check_fn(ns_parse_expr_stmt);

    return ns_return_error(bool, ns_ast_state_loc(ctx, state), NS_ERR_SYNTAX, "invalid syntax.");
}
