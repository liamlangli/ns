#include "ns_ast.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#define setenv(key, value, overwrite) _putenv_s(key, value)
#endif
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "ns_ast_cache_test:%d: %s\n", __LINE__, #x); exit(1); } } while (0)

static void release(ns_ast_ctx *ctx) {
    ns_array_free(ctx->nodes); ns_array_free(ctx->sections); ns_array_free(ctx->stack);
    ns_array_free(ctx->op_stack); ns_array_free(ctx->expr_stack); ns_array_free(ctx->scopes);
}

// Compare parser output only. Padding and inactive union bytes are unspecified.
static void compare_node(const ns_ast_t *a, const ns_ast_t *b) {
#define SAME(field) CHECK(a->field == b->field)
#define TOKEN(t) do { SAME(t.type); SAME(t.val.data); SAME(t.val.len); SAME(t.val.dynamic); SAME(t.line); SAME(t.line_start); SAME(t.suffix); } while (0)
    SAME(type);
    SAME(next);
    SAME(state.f);
    SAME(state.l);
    SAME(state.o);
    switch (a->type) {
    case NS_AST_PROGRAM:
        break;
    case NS_AST_TYPE_LABEL:
        TOKEN(type_label.name);
        SAME(type_label.arg_count);
        SAME(type_label.ret);
        SAME(type_label.elem);
        SAME(type_label.key);
        SAME(type_label.val);
        SAME(type_label.is_array);
        SAME(type_label.is_dict);
        SAME(type_label.is_set);
        SAME(type_label.is_ref);
        SAME(type_label.is_mut);
        SAME(type_label.is_fn);
        break;
    case NS_AST_ARG_DEF:
        TOKEN(arg.name);
        SAME(arg.type);
        SAME(arg.val);
        break;
    case NS_AST_FN_DEF:
        TOKEN(fn_def.name);
        SAME(fn_def.ret);
        SAME(fn_def.body);
        SAME(fn_def.is_ref);
        SAME(fn_def.type);
        SAME(fn_def.arg_count);
        SAME(fn_def.arg_required);
        break;
    case NS_AST_VAR_DEF:
        TOKEN(var_def.name);
        SAME(var_def.expr);
        SAME(var_def.type);
        SAME(var_def.type_size);
        SAME(var_def.is_ref);
        SAME(var_def.is_lit);
        break;
    case NS_AST_STRUCT_DEF:
        TOKEN(struct_def.name);
        SAME(struct_def.count);
        break;
    case NS_AST_FIELD_DEF:
        TOKEN(field_def.name);
        SAME(field_def.expr);
        break;
    case NS_AST_TYPE_DEF:
        TOKEN(type_def.name);
        SAME(type_def.type);
        SAME(type_def.count);
        break;
    case NS_AST_EXPR:
        SAME(expr.body);
        SAME(expr.atomic);
        break;
    case NS_AST_PRIMARY_EXPR:
        TOKEN(primary_expr.token);
        break;
    case NS_AST_BINARY_EXPR:
        TOKEN(binary_expr.op);
        SAME(binary_expr.left);
        SAME(binary_expr.right);
        break;
    case NS_AST_UNARY_EXPR:
        TOKEN(unary_expr.op);
        SAME(unary_expr.expr);
        break;
    case NS_AST_CALL_EXPR:
        SAME(call_expr.callee);
        SAME(call_expr.arg_count);
        break;
    case NS_AST_INDEX_EXPR:
        SAME(index_expr.table);
        SAME(index_expr.expr);
        break;
    case NS_AST_GEN_EXPR:
        TOKEN(gen_expr.name);
        SAME(gen_expr.from);
        SAME(gen_expr.to);
        SAME(gen_expr.range);
        break;
    case NS_AST_DESIG_EXPR:
        TOKEN(desig_expr.name);
        SAME(desig_expr.count);
        SAME(desig_expr.positional);
        break;
    case NS_AST_ARRAY_EXPR:
        SAME(array_expr.type);
        SAME(array_expr.count_expr);
        SAME(array_expr.elem_count);
        SAME(array_expr.literal);
        break;
    case NS_AST_BLOCK_EXPR:
        SAME(block_expr.ret);
        SAME(block_expr.body);
        SAME(block_expr.arg_count);
        break;
    case NS_AST_ASSERT_STMT:
        SAME(assert_stmt.expr);
        break;
    case NS_AST_IF_STMT:
        SAME(if_stmt.condition);
        SAME(if_stmt.body);
        SAME(if_stmt.else_body);
        break;
    case NS_AST_FOR_STMT:
        SAME(for_stmt.generator);
        SAME(for_stmt.body);
        break;
    case NS_AST_JUMP_STMT:
        TOKEN(jump_stmt.label);
        SAME(jump_stmt.expr);
        break;
    case NS_AST_COMPOUND_STMT:
        SAME(compound_stmt.count);
        break;
    default:
        fprintf(stderr, "Unhandled AST node %d\n", a->type);
        exit(1);
    }
#undef TOKEN
#undef SAME
}

static void compare(const char *source) {
    ns_ast_ctx a = {0}, b = {0};
    ns_str text = ns_str_cstr((char *)source), file = ns_str_cstr("<token cache>");
    setenv("NS_PARSE_TOKEN_CACHE", "0", 1);
    ns_return_bool x = ns_ast_parse(&a, text, file);
    setenv("NS_PARSE_TOKEN_CACHE", "1", 1);
    ns_return_bool y = ns_ast_parse(&b, text, file);
    CHECK(ns_return_is_error(x) == ns_return_is_error(y));
    CHECK(a.token_cache == NULL && b.token_cache == NULL);
    CHECK(a.f == b.f);
    CHECK(a.token.line == b.token.line && a.token.line_start == b.token.line_start);
    CHECK(ns_array_length(a.nodes) == ns_array_length(b.nodes));
    CHECK(ns_array_length(a.sections) == ns_array_length(b.sections));
    // Both parses share the source buffer, so token slices should match exactly.
    for (size_t i = 0; i < ns_array_length(a.nodes); ++i)
        compare_node(&a.nodes[i], &b.nodes[i]);
    if (ns_array_length(a.sections))
        CHECK(memcmp(a.sections, b.sections, ns_array_length(a.sections) * sizeof(i32)) == 0);
    release(&a); release(&b);
}

int main(void) {
    compare("lit later = base + 2\n lit base = 40\n fn main() { assert later == 42 }\n");
    compare("// UTF-8\r\nstruct point { x: f32, y: f32 }\r\n"
            "fn main() { let 点 = point { x: 1.25, y: -2.0 }\r\n"
            "let a = [i32](4)\r\nfor i in 0 ..< 4 { a[i] = (i + 3) * 7 }\r\n}\r\n");
    compare("type op = (i32, i32) -> i32\n"
            "fn main() { let f: op = { a, b in return a + b }\n"
            "let text = \"fn { } // \\\" ;\"\n let n = 0x1f + 0b101 + 0o12\n"
            "if true { let x = f(n, 2) } else { let y = 0 } }\n");
    // Reusing one context after success/error must never retain stack cache.
    ns_ast_ctx ctx = {0};
    CHECK(!ns_return_is_error(ns_ast_parse(&ctx, ns_str_cstr("fn a() {}"), ns_str_cstr("a.ns"))));
    CHECK(ctx.token_cache == NULL);
    CHECK(!ns_return_is_error(ns_ast_parse(&ctx, ns_str_cstr("fn b() {}"), ns_str_cstr("b.ns"))));
    CHECK(ctx.token_cache == NULL && ctx.section_end == 2);
    release(&ctx);
    puts("ns_ast_cache_test: passed (AST/location parity and context reuse)");
    return 0;
}
