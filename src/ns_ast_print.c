#include "ns_ast.h"

#define ns_tab_width 4

ns_str ns_ast_type_to_string(ns_ast_type type) {
    switch (type) {
        ns_str_case(NS_AST_UNKNOWN)
        ns_str_case(NS_AST_PROGRAM)
        ns_str_case(NS_AST_TYPE_LABEL)
        ns_str_case(NS_AST_STR_FMT_EXPR)
        ns_str_case(NS_AST_ARG_DEF)
        ns_str_case(NS_AST_FN_DEF)
        ns_str_case(NS_AST_VAR_DEF)
        ns_str_case(NS_AST_STRUCT_DEF)
        ns_str_case(NS_AST_OP_FN_DEF)
        ns_str_case(NS_AST_TYPE_DEF)
        ns_str_case(NS_AST_ENUM_DEF)
        ns_str_case(NS_AST_ENUM_MEMBER)
        ns_str_case(NS_AST_EXPR)
        ns_str_case(NS_AST_BINARY_EXPR)
        ns_str_case(NS_AST_UNARY_EXPR)
        ns_str_case(NS_AST_PRIMARY_EXPR)
        ns_str_case(NS_AST_CALL_EXPR)
        ns_str_case(NS_AST_INDEX_EXPR)
        ns_str_case(NS_AST_DESIG_EXPR)
        ns_str_case(NS_AST_ARRAY_EXPR)
        ns_str_case(NS_AST_FIELD_DEF)
        ns_str_case(NS_AST_MEMBER_EXPR)
        ns_str_case(NS_AST_GEN_EXPR)
        ns_str_case(NS_AST_BLOCK_EXPR)
        ns_str_case(NS_AST_MATCH_EXPR)
        ns_str_case(NS_AST_IF_STMT)
        ns_str_case(NS_AST_FOR_STMT)
        ns_str_case(NS_AST_LOOP_STMT)
        ns_str_case(NS_AST_JUMP_STMT)
        ns_str_case(NS_AST_COMPOUND_STMT)
        ns_str_case(NS_AST_USE_STMT)
        ns_str_case(NS_AST_MODULE_STMT)
        ns_str_case(NS_AST_CAST_EXPR)
        ns_str_case(NS_AST_ASSERT_STMT)
    default:
        ns_error("ast", "unknown ast type %d\n", type);
        return ns_str_cstr("NS_AST_UNKNOWN");
    }
}

ns_str ns_ast_fn_type_to_string(ns_fn_type type) {
    switch (type) {
        case NS_FN_GENERIC: return ns_str_cstr("");
        case NS_FN_ASYNC: return ns_str_cstr("async");
    }
    ns_error("ast", "unknown function type %d\n", type);
    return ns_str_cstr("NS_FN_UNKNOWN");
}

void ns_ast_print_type_label(ns_ast_ctx *ctx, i32 i, ns_bool colon) {
    if (i == 0) return;
    if (colon) printf(": ");

    ns_ast_t *n = &ctx->nodes[i];
    printf(ns_color_log);
    if (n->type_label.is_ref) {
        printf("ref ");
    }
    printf(ns_color_nil);

    if (n->type_label.is_dict) {
        printf("[");
        ns_ast_print_type_label(ctx, n->type_label.key, false);
        printf(ns_color_log ": " ns_color_nil);
        ns_ast_print_type_label(ctx, n->type_label.val, false);
        printf("]");
    } else if (n->type_label.is_set) {
        printf(ns_color_log "set" ns_color_nil "[");
        ns_ast_print_type_label(ctx, n->type_label.elem, false);
        printf("]");
    } else if (n->type_label.is_array) {
        printf("[");
        if (n->type_label.elem != 0) {
            ns_ast_print_type_label(ctx, n->type_label.elem, false);
        } else {
            ns_str_printf(n->type_label.name.val);
        }
        printf("]");
    } else if (n->type_label.is_fn) {
        printf("(");
        ns_ast_t *type = n;
        for (i32 i = 0; i < n->type_label.arg_count; i++) {
            ns_ast_print_type_label(ctx, type->next, false);
            if (i != n->type_label.arg_count - 1) {
                printf(", ");
            }
            type = &ctx->nodes[type->next];
        }
        printf(")");
        printf(ns_color_log " -> " ns_color_nil);
        ns_ast_print_type_label(ctx, n->type_label.ret, false);
    } else {
        printf(ns_color_log);
        ns_str_printf(n->type_label.name.val);
    }

    printf(ns_color_nil);
}

void ns_ast_print(ns_ast_ctx *ctx, i32 i) {
    ns_ast_t *n = &ctx->nodes[i];
    ns_str type = ns_ast_type_to_string(n->type);
    printf("%4d [type: %-20.*s n:%4d l:%3d] ", i, type.len, type.data, n->next, n->state.l);
    switch (n->type) {
    case NS_AST_ASSERT_STMT: {
        printf(ns_color_log "assert " ns_color_nil);
        printf("[%d]", n->assert_stmt.expr);
    } break;
    case NS_AST_USE_STMT: {
        printf(ns_color_log "use " ns_color_nil);
        ns_str_printf(n->use_stmt.lib.val);
    } break;
    case NS_AST_MODULE_STMT: {
        printf(ns_color_log "mod " ns_color_nil);
        ns_str_printf(n->module_stmt.name.val);
    } break;
    case NS_AST_TYPE_LABEL: {
        ns_ast_print_type_label(ctx, i, false);
    } break;
    case NS_AST_FN_DEF: {
        if (n->fn_def.is_ref) printf(ns_color_log "ref ");
        ns_str_printf(ns_ast_fn_type_to_string(n->fn_def.type));

        printf(ns_color_log "fn " ns_color_nil);
        ns_str_printf(n->fn_def.name.val);
        printf(" (");
        ns_ast_t *arg = n;
        for (i32 i = 0; i < n->fn_def.arg_count; i++) {
            arg = &ctx->nodes[arg->next];
            ns_str_printf(arg->arg.name.val);
            ns_ast_print_type_label(ctx, arg->arg.type, true);
            if (i != n->fn_def.arg_count - 1) {
                printf(", ");
            }
        }
        printf(") ");
        ns_ast_print_type_label(ctx, n->fn_def.ret, false);

        if (!n->fn_def.is_ref) {
            if (n->fn_def.body)
                printf(" { [%d] }", n->fn_def.body);
            else {
                printf(";");
            }
        }
    } break;
    case NS_AST_OP_FN_DEF: {
        if (n->fn_def.is_ref) printf("ref ");
        ns_str_printf(ns_ast_fn_type_to_string(n->ops_fn_def.type));

        printf(ns_color_log "fn" ns_color_nil " ops(" ns_color_wrn);
        ns_str_printf(n->ops_fn_def.ops.val);
        printf(ns_color_nil ")(");
        ns_ast_t *left = &ctx->nodes[n->ops_fn_def.left];
        ns_str_printf(left->arg.name.val);
        ns_ast_print_type_label(ctx, left->arg.type, true);
        printf(", ");

        ns_ast_t *right = &ctx->nodes[n->ops_fn_def.right];
        ns_str_printf(right->arg.name.val);
        ns_ast_print_type_label(ctx, right->arg.type, true);

        printf(") ");
        ns_ast_print_type_label(ctx, n->ops_fn_def.ret, false);
        if (n->ops_fn_def.body) {
            printf(" { [%d] }", n->ops_fn_def.body);
        }
    } break;
    case NS_AST_STRUCT_DEF: {
        printf(ns_color_log "struct " ns_color_nil);
        ns_str_printf(n->struct_def.name.val);
        printf(" { ");
        i32 count = n->struct_def.count;
        ns_ast_t *field = n;
        for (i32 i = 0; i < count; i++) {
            field = &ctx->nodes[field->next];
            ns_str_printf(field->arg.name.val);
            ns_ast_print_type_label(ctx, field->arg.type, true);
            if (i != count - 1) {
                printf(", ");
            }
        }
        printf(" }");
    } break;
    case NS_AST_TYPE_DEF: {
        printf(ns_color_log "type " ns_color_nil);
        ns_str_printf(n->type_def.name.val);
        printf(" = [%d]", n->type_def.type);
        if (n->type_def.count > 1) {
            i32 m = ctx->nodes[n->type_def.type].next;
            for (i32 k = 1; k < n->type_def.count; k++) {
                printf(" | [%d]", m);
                m = ctx->nodes[m].next;
            }
        }
    } break;
    case NS_AST_ENUM_DEF: {
        printf(ns_color_log "enum " ns_color_nil);
        ns_str_printf(n->enum_def.name.val);
        printf(ns_color_log ": " ns_color_nil);
        ns_str_printf(n->enum_def.underlying.val);
        printf(" { ");
        i32 member = n->next;
        for (i32 k = 0; k < n->enum_def.count; ++k) {
            ns_ast_t *m = &ctx->nodes[member];
            ns_str_printf(m->enum_member.name.val);
            if (m->enum_member.expr) printf(" = [%d]", m->enum_member.expr);
            if (k + 1 < n->enum_def.count) printf(", ");
            member = m->next;
        }
        printf(" }");
    } break;
    case NS_AST_ENUM_MEMBER:
        ns_str_printf(n->enum_member.name.val);
        if (n->enum_member.expr) printf(" = [%d]", n->enum_member.expr);
        break;
    case NS_AST_BLOCK_EXPR: {
        printf("{");
        ns_ast_t *arg = n;
        for (i32 a = 0; a < n->block_expr.arg_count; a++) {
            arg = &ctx->nodes[arg->next];
            printf(ns_color_log);
            ns_str_printf(arg->arg.name.val);
            ns_ast_print_type_label(ctx, arg->arg.type, true);
            printf(ns_color_nil);
            if (a != n->block_expr.arg_count - 1) {
                printf(", ");
            }
        }
        ns_ast_print_type_label(ctx, n->block_expr.ret, true);
        printf(ns_color_log " in" ns_color_nil " [%d] }", n->block_expr.body);
    } break;
    case NS_AST_ARG_DEF:
        ns_str_printf(n->arg.name.val);
        ns_ast_print_type_label(ctx, n->arg.type, true);
        break;
    case NS_AST_VAR_DEF:
        printf(ns_color_log "%s " ns_color_nil, n->var_def.is_lit ? "lit" : (n->var_def.is_ref ? "ref" : "let"));
        ns_str_printf(n->var_def.name.val);
        ns_ast_print_type_label(ctx, n->var_def.type, true);
        if (n->var_def.expr) {
            printf(" = [%d]", n->var_def.expr);
        }
        break;
    case NS_AST_EXPR:
        printf("[%d]", n->expr.body);
        break;
    case NS_AST_CAST_EXPR:
        printf("[%d] as ", n->cast_expr.expr);
        ns_str_printf(n->cast_expr.type.val);
        break;
    case NS_AST_STR_FMT_EXPR: {
        printf("\"");
        ns_str_printf(n->str_fmt.fmt);
        printf("\"");
        i32 count = n->str_fmt.expr_count;
        i32 next = n->str_fmt.expr;
        for (i32 a_i = 0; a_i < count; ++a_i) {
            printf(", [%d]", next);
            next = ctx->nodes[next].next;
        }
    } break;
    case NS_AST_PRIMARY_EXPR: ns_str_printf(n->primary_expr.token.val); break;
    case NS_AST_BINARY_EXPR:
        printf("[%d] ", n->binary_expr.left);
        ns_str_printf(n->binary_expr.op.val);
        printf(" [%d]", n->binary_expr.right);
        break;
    case NS_AST_UNARY_EXPR:
        if (n->unary_expr.op.type == NS_TOKEN_REF)
            printf(ns_color_log "%.*s" ns_color_nil, n->unary_expr.op.val.len, n->unary_expr.op.val.data);
        else
            ns_str_printf(n->unary_expr.op.val);
            
        printf(" [%d]", n->unary_expr.expr);
        break;
    case NS_AST_FIELD_DEF: {
        ns_str_printf(n->field_def.name.val);
        printf(" = [%d]", n->field_def.expr);
    } break;
    case NS_AST_MEMBER_EXPR: {
        printf("[%d].[%d]", n->member_expr.left, n->member_expr.right);
    } break;
    case NS_AST_CALL_EXPR: {
        printf("[%d]", n->call_expr.callee);
        printf("(");
        i32 next = n->next;
        for (i32 a_i = 0; a_i < n->call_expr.arg_count; a_i++) {
            printf("[%d]", next);
            next = ctx->nodes[next].next;
            if (a_i != n->call_expr.arg_count - 1) {
                printf(", ");
            }
        }
        printf(")");
    } break;
    case NS_AST_JUMP_STMT:
        ns_str_printf(n->jump_stmt.label.val);
        if (n->jump_stmt.expr) {
            printf(" [%d]", n->jump_stmt.expr);
        }
        break;
    case NS_AST_COMPOUND_STMT: {
        printf("{ ");
        if (n->compound_stmt.count == 0) {
            printf("}");
            break;
        }
        ns_ast_t *stmt = n;
        for (i32 s_i = 0; s_i < n->compound_stmt.count; s_i++) {
            printf("[%d]", stmt->next);
            stmt = &ctx->nodes[stmt->next];
            if (s_i != n->compound_stmt.count - 1) {
                printf(", ");
            }
        }
        printf(" }");
    } break;
    case NS_AST_MATCH_EXPR:
        printf("match [%d] branches [%d]", n->match_expr.key, n->match_expr.first);
        break;
    case NS_AST_IF_STMT: {
        printf(ns_color_log "if" ns_color_nil " ([%d]) [%d]", n->if_stmt.condition, n->if_stmt.body);
        if (n->if_stmt.else_body) {
            printf(" " ns_color_log "else" ns_color_nil " [%d]", n->if_stmt.else_body);
        }
    } break;
    case NS_AST_INDEX_EXPR: {
        printf("[%d][%d]", n->index_expr.table, n->index_expr.expr);
    } break;
    case NS_AST_DESIG_EXPR: {
        ns_str_printf(n->desig_expr.name.val);
        printf(" { ");
        i32 count = n->desig_expr.count;
        ns_ast_t *field = n;
        for (i32 f_i = 0; f_i < count; f_i++) {
            field = &ctx->nodes[field->next];
            if (!n->desig_expr.positional) {
                ns_str_printf(field->field_def.name.val);
                printf(": ");
            }
            printf("[%d]", field->field_def.expr);
            if (f_i != count - 1) {
                printf(", ");
            }
        }
        printf(" }");
    } break;
    case NS_AST_ARRAY_EXPR: {
        if (n->array_expr.literal) {
            printf(ns_color_log "[" ns_color_nil);
            i32 next = n->next;
            for (i32 e_i = 0; e_i < n->array_expr.elem_count; ++e_i) {
                printf("[%d]", next);
                next = ctx->nodes[next].next;
                if (e_i != n->array_expr.elem_count - 1) printf(", ");
            }
            printf(ns_color_log "]" ns_color_nil);
        } else {
            printf(ns_color_log "[" ns_color_nil);
            printf("[%d]", n->array_expr.type);
            printf(ns_color_log "]" ns_color_nil "([%d])", n->array_expr.count_expr);
        }
    } break;
    case NS_AST_GEN_EXPR: {
        ns_str_printf(n->gen_expr.name.val);
        if (n->gen_expr.range) {
            printf(" " ns_color_log "in" ns_color_nil " [%d] "ns_color_log "%s" ns_color_nil " [%d]", n->gen_expr.from, n->gen_expr.inclusive ? ".." : "..<", n->gen_expr.to);
        } else {
            printf(" " ns_color_log "in" ns_color_nil " [%d]", n->gen_expr.from);
        }
    } break;
    case NS_AST_FOR_STMT: {
        printf(ns_color_log "for " ns_color_nil);
        ns_ast_t *gen = &ctx->nodes[n->for_stmt.generator];
        ns_str_printf(gen->gen_expr.name.val);
        if (gen->gen_expr.range) {
            printf(" " ns_color_log "in" ns_color_nil " [%d] " ns_color_log "%s" ns_color_nil " [%d]", gen->gen_expr.from, gen->gen_expr.inclusive ? ".." : "..<", gen->gen_expr.to);
        } else {
            printf(" " ns_color_log "in" ns_color_nil " [%d]", gen->gen_expr.from);
        }
        printf(" { [%d] }", n->for_stmt.body);
    } break;
    case NS_AST_LOOP_STMT: {
        if (n->loop_stmt.do_first) {
            printf(ns_color_log "do" ns_color_nil " { [%d] } loop [%d]", n->loop_stmt.body, n->loop_stmt.condition);
        } else {
            printf(ns_color_log "loop" ns_color_nil " [%d] { [%d] }", n->loop_stmt.condition, n->loop_stmt.body);
        }
    } break;
    default:
        break;
    }
    printf("\n");
}

void ns_ast_print_node(ns_ast_ctx *ctx, i32 i, i32 depth) {
    ns_ast_t *n = &ctx->nodes[i];
    switch (n->type)
    {
        case NS_AST_USE_STMT:
            printf(ns_color_log "use " ns_color_nil);
            ns_str_printf(n->use_stmt.lib.val);
            printf("\n");
            break;

        case NS_AST_OP_FN_DEF:
            printf(ns_color_log "fn" ns_color_cmt " ops" ns_color_nil "(" ns_color_wrn);
            ns_str_printf(n->ops_fn_def.ops.val);
            printf(ns_color_nil ")(");
            ns_ast_t *left = &ctx->nodes[n->ops_fn_def.left];
            ns_str_printf(left->arg.name.val);
            ns_ast_print_type_label(ctx, left->arg.type, true);
            printf(", ");
            ns_ast_t *right = &ctx->nodes[n->ops_fn_def.right];
            ns_str_printf(right->arg.name.val);
            ns_ast_print_type_label(ctx, right->arg.type, true);
            printf(") ");
            ns_ast_print_type_label(ctx, n->ops_fn_def.ret, false);

            if (n->ops_fn_def.body) {
                printf(" {\n");
                ns_ast_print_node(ctx, n->ops_fn_def.body, depth + ns_tab_width);
                printf("\n}\n");
            } else {
                printf(";\n");
            }
            break;

        case NS_AST_FN_DEF:
            printf(ns_color_log "fn " ns_color_nil);
            printf(ns_color_cmt);
            ns_str_printf(n->fn_def.name.val);
            printf(ns_color_nil "(");

            ns_ast_t *arg = &ctx->nodes[n->next];
            for (i32 i = 0; i < n->fn_def.arg_count; i++) {
                ns_str_printf(arg->arg.name.val);
                ns_ast_print_type_label(ctx, arg->arg.type, true);
                if (i != n->fn_def.arg_count - 1) {
                    printf(", ");
                }
                arg = &ctx->nodes[arg->next];
            }
            printf(") ");
            ns_ast_print_type_label(ctx, n->fn_def.ret, false);
            printf(" {\n");
            if (n->fn_def.body) {
                ns_ast_print_node(ctx, n->fn_def.body, depth + ns_tab_width);
                printf("\n}\n");
            } else {
                printf(";\n");
            }
            break;


        case NS_AST_STRUCT_DEF: {
            printf(ns_color_log "struct " ns_color_nil);
            ns_str_printf(n->struct_def.name.val);
            printf(" {\n");
            i32 count = n->struct_def.count;
            ns_ast_t *field = n;
            for (i32 i = 0; i < count; i++) {
                printf("%*s", depth + ns_tab_width, "");
                field = &ctx->nodes[field->next];
                ns_str_printf(field->arg.name.val);
                ns_ast_print_type_label(ctx, field->arg.type, true);
                if (i != count - 1) {
                    printf(",\n");
                }
            }
            printf("\n%*s}\n", depth, " ");
        } break;

        case NS_AST_TYPE_DEF:
            printf(ns_color_log "type " ns_color_nil);
            ns_str_printf(n->type_def.name.val);
            printf(" = ");
            ns_ast_print_type_label(ctx, n->type_def.type, false);
            if (n->type_def.count > 1) {
                i32 m = ctx->nodes[n->type_def.type].next;
                for (i32 k = 1; k < n->type_def.count; k++) {
                    printf(" | ");
                    ns_ast_print_type_label(ctx, m, false);
                    m = ctx->nodes[m].next;
                }
            }
            printf("\n");
            break;

        case NS_AST_COMPOUND_STMT: {
            ns_ast_t *stmt = n;
            for (i32 s_i = 0; s_i < n->compound_stmt.count; s_i++) {
                printf("%*s", depth, "");
                ns_ast_print_node(ctx, stmt->next, depth);
                stmt = &ctx->nodes[stmt->next];
                if (s_i != n->compound_stmt.count - 1) {
                    printf("\n");
                }
            }
        } break;

        case NS_AST_JUMP_STMT:
            printf(ns_color_log);
            ns_str_printf(n->jump_stmt.label.val);
            printf(ns_color_nil);
            if (n->jump_stmt.expr) {
                printf(" ");
                ns_ast_print_node(ctx, n->jump_stmt.expr, depth);
            }
            break;

        case NS_AST_BINARY_EXPR:
            ns_ast_print_node(ctx, n->binary_expr.left, depth);
            printf(" ");
            ns_str_printf(n->binary_expr.op.val);
            printf(" ");
            ns_ast_print_node(ctx, n->binary_expr.right, depth);
            break;

        case NS_AST_VAR_DEF:
            if (n->var_def.is_ref) {
                printf(ns_color_log "ref " ns_color_nil);
            } else if (n->var_def.is_lit) {
                printf(ns_color_log "lit " ns_color_nil);
            } else {
                printf(ns_color_log "let " ns_color_nil);
            }
            ns_str_printf(n->var_def.name.val);
            ns_ast_print_type_label(ctx, n->var_def.type, true);
            if (n->var_def.expr) {
                printf(" = ");
                ns_ast_print_node(ctx, n->var_def.expr, depth);
            }
            if (depth == 0) {
                printf("\n");
            }
            break;

        case NS_AST_MEMBER_EXPR:
            ns_ast_print_node(ctx, n->member_expr.left, depth);
            printf(".");
            ns_ast_print_node(ctx, n->member_expr.right, depth);
            break;

        case NS_AST_PRIMARY_EXPR:
            ns_str_printf(n->primary_expr.token.val);
            break;

        case NS_AST_DESIG_EXPR: {
            printf(ns_color_cmt);
            ns_str_printf(n->desig_expr.name.val);
            printf(ns_color_nil " { ");
            i32 count = n->desig_expr.count;
            ns_ast_t *field = &ctx->nodes[n->next];
            for (i32 f_i = 0; f_i < count; f_i++) {
                if (!n->desig_expr.positional) {
                    printf(ns_color_ign);
                    ns_str_printf(field->field_def.name.val);
                    printf(": " ns_color_nil);
                }
                ns_ast_print_node(ctx, field->field_def.expr, depth);
                if (f_i != count - 1) {
                    printf(", ");
                }
                field = &ctx->nodes[field->next];
            }
            printf(" }");
        } break;

        case NS_AST_CALL_EXPR:
            printf(ns_color_cmt);
            ns_ast_print_node(ctx, n->call_expr.callee, depth);
            printf(ns_color_nil "(");
            i32 next = n->next;
            for (i32 a_i = 0; a_i < n->call_expr.arg_count; a_i++) {
                ns_ast_print_node(ctx, next, depth);
                next = ctx->nodes[next].next;
                if (a_i != n->call_expr.arg_count - 1) {
                    printf(", ");
                }
            }
            printf(")");
            break;

        case NS_AST_MATCH_EXPR:
            printf("match ");
            ns_ast_print_node(ctx, ctx->nodes[n->match_expr.key].var_def.expr, depth);
            printf(" ");
            ns_ast_print_node(ctx, n->match_expr.first, depth);
            break;
        case NS_AST_BLOCK_EXPR: {
            printf("{ ");
            ns_ast_t *arg = n;
            for (i32 a = 0; a < n->block_expr.arg_count; a++) {
                arg = &ctx->nodes[arg->next];
                printf(ns_color_log);
                ns_str_printf(arg->arg.name.val);
                ns_ast_print_type_label(ctx, arg->arg.type, true);
                printf(ns_color_nil);
                if (a != n->block_expr.arg_count - 1) {
                    printf(", ");
                }
            }
            ns_ast_print_type_label(ctx, n->block_expr.ret, true);
            printf(ns_color_log " in\n" ns_color_nil);
            ns_ast_print_node(ctx, n->block_expr.body, depth + ns_tab_width);
            printf("\n%*s}", depth, " ");
        } break;

        case NS_AST_EXPR:
            if (n->expr.atomic) {
                ns_ast_print_node(ctx, n->expr.body, depth);
            } else {
                printf("(");
                ns_ast_print_node(ctx, n->expr.body, depth);
                printf(")");
            }
            break;

        case NS_AST_UNARY_EXPR:
            ns_str_printf(n->unary_expr.op.val);
            ns_ast_print_node(ctx, n->unary_expr.expr, depth);
            break;

        case NS_AST_IF_STMT:
            printf(ns_color_log "if " ns_color_nil);
            ns_ast_print_node(ctx, n->if_stmt.condition, depth);
            printf(" {\n");
            ns_ast_print_node(ctx, n->if_stmt.body, depth + ns_tab_width);
            printf("\n%*s}", depth, " ");
            if (n->if_stmt.else_body) {
                printf(ns_color_log " else " ns_color_nil "{\n");
                ns_ast_print_node(ctx, n->if_stmt.else_body, depth + ns_tab_width);
                printf("\n%*s}\n", depth, " ");
            }
            break;

        case NS_AST_ARRAY_EXPR:
            if (n->array_expr.literal) {
                printf(ns_color_log "[" ns_color_nil);
                i32 next = n->next;
                for (i32 e_i = 0; e_i < n->array_expr.elem_count; ++e_i) {
                    ns_ast_print_node(ctx, next, depth);
                    next = ctx->nodes[next].next;
                    if (e_i != n->array_expr.elem_count - 1) printf(", ");
                }
                printf(ns_color_log "]" ns_color_nil);
            } else {
                ns_ast_print_type_label(ctx, n->array_expr.type, false);
                printf(ns_color_nil "(");
                ns_ast_print_node(ctx, n->array_expr.count_expr, depth);
                printf(")");
            }
            break;

        case NS_AST_FOR_STMT:
            printf(ns_color_log "for " ns_color_nil);
            ns_ast_t *gen = &ctx->nodes[n->for_stmt.generator];
            ns_str_printf(gen->gen_expr.name.val);
            if (gen->gen_expr.range) {
                printf(" " ns_color_log "in" ns_color_nil " ");
                ns_ast_print_node(ctx, gen->gen_expr.from, depth);
                printf(" " ns_color_log "%s" ns_color_nil " ", gen->gen_expr.inclusive ? ".." : "..<");
                ns_ast_print_node(ctx, gen->gen_expr.to, depth);
            } else {
                printf(" " ns_color_log "in" ns_color_nil " ");
                ns_ast_print_node(ctx, gen->gen_expr.from, depth);
            }
            printf(" {\n");
            ns_ast_print_node(ctx, n->for_stmt.body, depth + ns_tab_width);
            printf("\n%*s}", depth, " ");
            break;

        case NS_AST_INDEX_EXPR:
            ns_ast_print_node(ctx, n->index_expr.table, depth);
            printf("[");
            ns_ast_print_node(ctx, n->index_expr.expr, depth);
            printf("]");
            break;

        case NS_AST_CAST_EXPR:
            ns_ast_print_node(ctx, n->cast_expr.expr, depth);
            printf(ns_color_log " as " ns_color_nil);
            ns_str_printf(n->cast_expr.type.val);
            break;

        case NS_AST_STR_FMT_EXPR: {
            printf("\"");
            ns_str_printf(n->str_fmt.fmt);
            printf("\"");
            i32 count = n->str_fmt.expr_count;
            i32 next = n->str_fmt.expr;
            for (i32 a_i = 0; a_i < count && next != 0; ++a_i) {
                printf(", ");
                ns_ast_print_node(ctx, next, depth);
                next = ctx->nodes[next].next;
            }
        } break;

        default:
            break;
    }
}

void ns_ast_ctx_print(ns_ast_ctx *ctx, ns_bool verbose) {
    if (verbose) {
        ns_info("ast", "print ast for [%.*s] node count %zu\n", ctx->filename.len, ctx->filename.data, ns_array_length(ctx->nodes));
        for (i32 i = 0, l = ns_array_length(ctx->nodes); i < l; i++) {
            ns_ast_print(ctx, i);
        }

        ns_info("ast", "section count %d\n", ctx->section_end - ctx->section_begin);
        for (i32 i = ctx->section_begin; i < ctx->section_end; i++) {
            ns_ast_print(ctx, ctx->sections[i]);
        }
    }
    ns_info("ast", "ast code:\n");
    for (i32 i = ctx->section_begin; i < ctx->section_end; i++) {
        ns_ast_print_node(ctx, ctx->sections[i], 0);
    }
}
