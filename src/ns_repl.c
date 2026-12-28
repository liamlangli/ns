#include "ns_ast.h"
#include "ns_type.h"
#include "ns_vm.h"
#include "ns_fmt.h"
#include "ns_os.h"

#include <stdlib.h>
#ifndef _WIN32
#include <readline/readline.h>
#include <readline/history.h>
#endif

typedef void(*ns_repl_cmd_fn)(ns_vm *vm, ns_str arg);
typedef struct ns_repl_cmd {
    ns_str cmd;
    ns_str s;
    ns_str desc;
    ns_repl_cmd_fn fn;
} ns_repl_cmd;

typedef struct ns_repl_ctx {
    ns_repl_cmd *cmds;
} ns_repl_ctx;

static ns_repl_ctx _ctx = {0};
static ns_ast_ctx _ast = {0};

ns_str ns_repl_read_line(i8 *prompt) {
#ifdef _WIN32
    if (prompt) {
        fputs(prompt, stdout);
        fflush(stdout);
    }
    size_t cap = 256, len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) return ns_str_null;
    for (;;) {
        if (len + 1 >= cap) {
            size_t next = cap * 2;
            char *grown = (char *)realloc(buf, next);
            if (!grown) {
                free(buf);
                return ns_str_null;
            }
            buf = grown;
            cap = next;
        }
        if (!fgets(buf + len, (int)(cap - len), stdin)) {
            if (len == 0) {
                free(buf);
                return ns_str_null;
            }
            break;
        }
        len += strlen(buf + len);
        if (len > 0 && buf[len - 1] == '\n') break;
    }
    while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r')) {
        buf[--len] = '\0';
    }
    return (ns_str){.data = buf, .len = (i32)len};
#else
    i8 *line = readline(prompt);
    if (!line) return ns_str_null;
    add_history(line);
    return ns_str_cstr(line);
#endif
}

void ns_repl_mem(ns_vm *vm, ns_str arg) {
    ns_unused(vm); ns_unused(arg);
    ns_mem_status();
}

void ns_repl_load(ns_vm *vm, ns_str arg) {
    ns_unused(vm); ns_unused(arg);
    ns_info("ns_repl", "load file: %.*s\n", arg.len, arg.data);
    ns_str filename = ns_str_slice(arg, 0, arg.len);

    if (filename.len == 0) ns_error("ns", "no input file.\n");
    ns_str source = ns_os_read_file(filename);
    if (source.len == 0) { 
        ns_warn("ns", "empty file %.*s.\n", filename.len, filename.data);
        return;
    }
    ns_ast_parse(&_ast, source, filename);
    ns_vm_parse(vm, &_ast);
}

void ns_repl_symbols(ns_vm *vm, ns_str arg) {
    ns_unused(vm); ns_unused(arg);
    ns_vm_symbol_print(vm);
}

void ns_repl_add_cmd(ns_str cmd, ns_str shortcut, ns_repl_cmd_fn fn, ns_str desc) {
    ns_repl_cmd c = (ns_repl_cmd){.cmd = cmd, .fn = fn, .desc = desc, .s = shortcut};
    ns_array_push(_ctx.cmds, c);
}

void ns_repl_exit(ns_vm *vm, ns_str arg) {
    ns_unused(vm); ns_unused(arg);
    ns_array_free(_ctx.cmds);
    _ctx.cmds = NULL;
    ns_exit_safe("ns", "exit repl\n");
}

void ns_repl_help(ns_vm *vm, ns_str arg) {
    ns_unused(vm); ns_unused(arg);
    ns_info("ns_repl", "available commands:\n");
    for (szt i = 0; i < ns_array_length(_ctx.cmds); ++i) {
        ns_repl_cmd *c = &_ctx.cmds[i];
        printf("  [%.*s]%8.*s:"ns_color_cmt" %.*s\n" ns_color_nil, c->s.len, c->s.data, c->cmd.len, c->cmd.data, c->desc.len, c->desc.data);
    }
}

void ns_repl_init(void) {
    ns_repl_add_cmd(ns_str_cstr("help"), ns_str_cstr("h"), ns_repl_help, ns_str_cstr("show help"));;
    ns_repl_add_cmd(ns_str_cstr("mem"), ns_str_cstr("m"), ns_repl_mem, ns_str_cstr("show memory status"));
    ns_repl_add_cmd(ns_str_cstr("exit"), ns_str_cstr("q"), ns_repl_exit, ns_str_cstr("exit repl"));
    ns_repl_add_cmd(ns_str_cstr("symbols"), ns_str_cstr("s"), ns_repl_symbols, ns_str_cstr("show symbols"));
    ns_repl_add_cmd(ns_str_cstr("load"), ns_str_cstr("l"), ns_repl_load, ns_str_cstr("load file"));
}

ns_bool ns_repl_invoke_cmd(ns_vm *vm, ns_str line) {
    if (ns_str_is_empty(line)) return false;

    szt len = ns_array_length(_ctx.cmds);
    if (len == 0) return false;

    // find first space to split cmd
    i32 space = ns_str_index_of(line, ns_str_cstr(" "));

    ns_str cmd;
    ns_str arg;
    if (space == -1) {
        cmd = line;
        space = cmd.len;
        arg = ns_str_nil;
    } else {
        cmd = ns_str_range(line.data, space);
        arg = ns_str_sub_expr(ns_str_range(line.data + space, line.len - space));
    }
    if (ns_str_is_empty(arg)) {
        arg = ns_str_cstr("");
    }

    for (szt i = 0; i < len; ++i) {
        ns_repl_cmd *c = &_ctx.cmds[i];
        if (ns_str_equals(c->s, cmd) || ns_str_equals(c->cmd, cmd)) {
            c->fn(vm, arg);
            return true;
        }
    }
    return false;
}

void ns_repl(ns_vm* vm) {
    vm->repl = true;
#if defined(_WIN32)
    _putenv_s("NS_REPL_RECOVER", "1");
#else
    setenv("NS_REPL_RECOVER", "1", 1);
#endif
    ns_repl_init();

    ns_lib_import(vm, ns_str_cstr("std"));
    // The AST and VM retain slices of previous input (names, literal text
    // and function bodies). Both fgets and readline buffers belong to the
    // session, even if parsing a later section on the line failed.
    char **sources = NULL;
    ns_str filename = ns_str_cstr("<repl>");
    while(1) {
        ns_str line = ns_repl_read_line(ns_color_log "ns" ns_color_nil "> ");
        if (!line.data) {
            printf("\n");
            break;
        }
        if (line.len == 0) {
            free(line.data);
            continue;
        }

        if (ns_repl_invoke_cmd(vm, line)) {
            free(line.data);
            continue;
        }

        ns_array_push(sources, line.data);
        ns_return_bool ret_p = ns_ast_parse(&_ast, line, filename);
        if (ns_return_is_error(ret_p)) {
            ns_warn("ast", "parse error: %.*s\n", ret_p.e.msg.len, ret_p.e.msg.data);
            _ast.section_begin = _ast.section_end;
            continue;
        }

        ret_p = ns_vm_parse(vm, &_ast);
        if (ns_return_is_error(ret_p)) {
            ns_warn("parse", "vm parse error: %.*s\n", ret_p.e.msg.len, ret_p.e.msg.data);
            _ast.section_begin = _ast.section_end;
            continue;
        }

        for (i32 i = _ast.section_begin, l = _ast.section_end; i < l; ++i) {
            i32 s_i = _ast.sections[i];
            ns_ast_t *n = &_ast.nodes[s_i];
            ns_return_value ret = ns_return_ok(value, ns_nil);
            if (n->type >= NS_AST_EXPR && n->type <= NS_AST_ARRAY_EXPR) {
                ret = ns_eval_expr(vm, &_ast, s_i);
            } else {
                switch (n->type)
                {
                case NS_AST_VAR_DEF: ret = ns_eval_var_def(vm, &_ast, s_i); break;
                case NS_AST_USE_STMT: { 
                    ret = ns_return_ok(value, ns_nil);
                    ns_lib_import(vm, n->use_stmt.lib.val);
                } break;
                default: ns_warn("eval", "invalid expr type: %d\n", n->type); break;
                }
            }
            if (ns_return_is_error(ret)) {
                ns_warn("eval", "eval error: %.*s\n", ret.e.msg.len, ret.e.msg.data);
                continue;
            }
            ns_str s = ns_fmt_value(vm, ret.r);
            printf("%.*s\n", s.len, s.data);
        }
        _ast.section_begin = _ast.section_end;
    }
    for (szt i = 0; i < ns_array_length(sources); i++) free(sources[i]);
    ns_array_free(sources);
#if defined(_WIN32)
    _putenv_s("NS_REPL_RECOVER", "");
#else
    unsetenv("NS_REPL_RECOVER");
#endif
}
