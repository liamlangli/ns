#include "ns_wgsl.h"
#include "ns_workgroup.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Self-contained WGSL compute shader transpiler targeting MSL 2.4,
// Vulkan GLSL 450, and HLSL (SM 5.1+ / DX12).
//
// Pipeline:
//   1. Lex WGSL source into tokens (handling // and nested /* */ comments,
//      @attributes, hex/dec/float literals, and multi-char operators).
//   2. Parse module declarations (struct, var, let, const, fn) into flat
//      ns_array AST pools (types, structs, globals, funcs, stmts, exprs).
//   3. Infer expression/local types and compute transitive global usage sets
//      for every helper function reachable from the selected @compute entry.
//   4. Emit target source with exact ns GPU backend bindings when opts.ns_abi
//      is set:
//        - MSL:  ns_root [[buffer(0)]], ns_read_texture [[texture(0)]],
//                ns_write_texture [[texture(1)]],
//                ns_secondary_write_texture [[texture(15)]],
//                ns_storage_buffer_N [[buffer(3 + N)]],
//                workgroup arrays declared inside kernel body.
//        - GLSL: #version 450, binding 0/1/15 images, binding 2 uniform block,
//                binding 8+N std430 SSBOs.
//        - HLSL: register(t0)/u1/u15 textures, cbuffer RootConstants : b2,
//                RWByteAddressBuffer ns_storage_buffer_N : u<3 + N>,
//                Interlocked* hoisting for atomics.

static char ns_wgsl_err[512];

static ns_return_str ns_wgsl_err_str(ns_code_loc loc, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vsnprintf(ns_wgsl_err, sizeof(ns_wgsl_err), fmt, args);
    va_end(args);
    return ns_return_error(str, loc, NS_ERR_EVAL, ns_wgsl_err);
}

static ns_return_void ns_wgsl_err_void(ns_code_loc loc, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vsnprintf(ns_wgsl_err, sizeof(ns_wgsl_err), fmt, args);
    va_end(args);
    return ns_return_error(void, loc, NS_ERR_EVAL, ns_wgsl_err);
}

// ---------------------------------------------------------------------------
// Small string helpers
// ---------------------------------------------------------------------------
static void wg_cstr(ns_str *dst, const char *s) {
    ns_str_append_len(dst, (const i8 *)s, (i32)strlen(s));
}
static void wg_str(ns_str *dst, ns_str s) {
    if (s.len > 0) ns_str_append_len(dst, s.data, s.len);
}
static void wg_i32(ns_str *dst, i32 n) { ns_str_append_i32(dst, n); }
static void wg_pad(ns_str *dst, i32 indent) {
    for (i32 i = 0; i < indent; ++i) wg_cstr(dst, "    ");
}
static ns_str wg_slice(ns_str src, i32 start, i32 len) {
    return (ns_str){.data = src.data + start, .len = len, .dynamic = false};
}
static ns_bool wg_eq(ns_str a, const char *b) {
    i32 bl = (i32)strlen(b);
    return a.len == bl && (bl == 0 || memcmp(a.data, b, (szt)bl) == 0);
}
static ns_bool wg_starts(ns_str a, const char *prefix) {
    i32 pl = (i32)strlen(prefix);
    return a.len >= pl && memcmp(a.data, prefix, (szt)pl) == 0;
}

static ns_bool wg_parse_u32_suffix(ns_str s, const char *prefix, i32 *out) {
    i32 pl = (i32)strlen(prefix);
    if (s.len <= pl || memcmp(s.data, prefix, (szt)pl) != 0) return false;
    u64 val = 0;
    for (i32 i = pl; i < s.len; ++i) {
        char c = (char)s.data[i];
        if (c < '0' || c > '9') return false;
        val = val * 10u + (u64)(c - '0');
        if (val > 0x7fffffffu) return false;
    }
    *out = (i32)val;
    return true;
}

// ---------------------------------------------------------------------------
// Lexer
// ---------------------------------------------------------------------------
typedef enum wg_tok_kind {
    WT_EOF = 0,
    WT_IDENT,
    WT_INT,
    WT_FLOAT,
    WT_AT,
    WT_LPAREN,
    WT_RPAREN,
    WT_LBRACE,
    WT_RBRACE,
    WT_LBRACKET,
    WT_RBRACKET,
    WT_LT,
    WT_GT,
    WT_COMMA,
    WT_COLON,
    WT_SEMI,
    WT_DOT,
    WT_ARROW,
    WT_EQ,
    WT_EQEQ,
    WT_NEQ,
    WT_LTE,
    WT_GTE,
    WT_PLUS,
    WT_MINUS,
    WT_STAR,
    WT_SLASH,
    WT_PERCENT,
    WT_AMP,
    WT_PIPE,
    WT_CARET,
    WT_TILDE,
    WT_BANG,
    WT_AND,
    WT_OR,
    WT_SHL,
    WT_SHR,
    WT_PLUSEQ,
    WT_MINUSEQ,
    WT_STAREQ,
    WT_SLASHEQ,
    WT_PERCENTEQ,
    WT_AMPEQ,
    WT_PIPEEQ,
    WT_CARETEQ,
    WT_SHLEQ,
    WT_SHREQ,
    WT_PLUSPLUS,
    WT_MINUSMINUS,
} wg_tok_kind;

typedef struct wg_tok {
    wg_tok_kind kind;
    ns_str text;
    i32 line;
    i32 col;
} wg_tok;

static ns_bool wg_is_ident_start(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}
static ns_bool wg_is_ident_cont(char c) {
    return wg_is_ident_start(c) || (c >= '0' && c <= '9');
}

static ns_return_void wg_lex(ns_str src, wg_tok **out_tokens) {
    wg_tok *toks = ns_null;
    i32 i = 0, line = 1, col = 1;
    i32 len = src.len;
    const char *p = (const char *)src.data;

    while (i < len) {
        char c = p[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v') {
            i++; col++; continue;
        }
        if (c == '\n') {
            i++; line++; col = 1; continue;
        }
        if (c == '/' && i + 1 < len && p[i + 1] == '/') {
            i += 2; col += 2;
            while (i < len && p[i] != '\n') { i++; col++; }
            continue;
        }
        if (c == '/' && i + 1 < len && p[i + 1] == '*') {
            i32 depth = 1;
            i32 sl = line, sc = col;
            i += 2; col += 2;
            while (i < len && depth > 0) {
                if (p[i] == '/' && i + 1 < len && p[i + 1] == '*') {
                    depth++; i += 2; col += 2;
                } else if (p[i] == '*' && i + 1 < len && p[i + 1] == '/') {
                    depth--; i += 2; col += 2;
                } else if (p[i] == '\n') {
                    i++; line++; col = 1;
                } else {
                    i++; col++;
                }
            }
            if (depth > 0) {
                ns_array_free(toks);
                return ns_wgsl_err_void((ns_code_loc){.l = sl, .o = sc}, "wgsl: unterminated block comment.");
            }
            continue;
        }

        i32 start = i, sl = line, sc = col;
        if (wg_is_ident_start(c)) {
            i++; col++;
            while (i < len && wg_is_ident_cont(p[i])) { i++; col++; }
            ns_array_push(toks, ((wg_tok){WT_IDENT, wg_slice(src, start, i - start), sl, sc}));
            continue;
        }
        if ((c >= '0' && c <= '9') || (c == '.' && i + 1 < len && p[i + 1] >= '0' && p[i + 1] <= '9')) {
            ns_bool is_float = false;
            if (c == '0' && i + 1 < len && (p[i + 1] == 'x' || p[i + 1] == 'X')) {
                i += 2; col += 2;
                while (i < len && isxdigit((unsigned char)p[i])) { i++; col++; }
                if (i < len && (p[i] == 'u' || p[i] == 'i')) { i++; col++; }
                ns_array_push(toks, ((wg_tok){WT_INT, wg_slice(src, start, i - start), sl, sc}));
                continue;
            }
            while (i < len && isdigit((unsigned char)p[i])) { i++; col++; }
            if (i < len && p[i] == '.') {
                is_float = true;
                i++; col++;
                while (i < len && isdigit((unsigned char)p[i])) { i++; col++; }
            }
            if (i < len && (p[i] == 'e' || p[i] == 'E')) {
                is_float = true;
                i++; col++;
                if (i < len && (p[i] == '+' || p[i] == '-')) { i++; col++; }
                while (i < len && isdigit((unsigned char)p[i])) { i++; col++; }
            }
            if (i < len) {
                char sfx = p[i];
                if (sfx == 'f' || sfx == 'h') { is_float = true; i++; col++; }
                else if (!is_float && (sfx == 'u' || sfx == 'i')) { i++; col++; }
            }
            ns_array_push(toks, ((wg_tok){is_float ? WT_FLOAT : WT_INT, wg_slice(src, start, i - start), sl, sc}));
            continue;
        }

        // 3-char operators
        if (i + 2 < len) {
            if (p[i] == '<' && p[i + 1] == '<' && p[i + 2] == '=') {
                ns_array_push(toks, ((wg_tok){WT_SHLEQ, wg_slice(src, start, 3), sl, sc})); i += 3; col += 3; continue;
            }
            if (p[i] == '>' && p[i + 1] == '>' && p[i + 2] == '=') {
                ns_array_push(toks, ((wg_tok){WT_SHREQ, wg_slice(src, start, 3), sl, sc})); i += 3; col += 3; continue;
            }
        }
        // 2-char operators
        if (i + 1 < len) {
            char c2 = p[i + 1];
            wg_tok_kind k2 = WT_EOF;
            if (c == '-' && c2 == '>') k2 = WT_ARROW;
            else if (c == '=' && c2 == '=') k2 = WT_EQEQ;
            else if (c == '!' && c2 == '=') k2 = WT_NEQ;
            else if (c == '<' && c2 == '=') k2 = WT_LTE;
            else if (c == '>' && c2 == '=') k2 = WT_GTE;
            else if (c == '&' && c2 == '&') k2 = WT_AND;
            else if (c == '|' && c2 == '|') k2 = WT_OR;
            else if (c == '<' && c2 == '<') k2 = WT_SHL;
            else if (c == '>' && c2 == '>') k2 = WT_SHR;
            else if (c == '+' && c2 == '=') k2 = WT_PLUSEQ;
            else if (c == '-' && c2 == '=') k2 = WT_MINUSEQ;
            else if (c == '*' && c2 == '=') k2 = WT_STAREQ;
            else if (c == '/' && c2 == '=') k2 = WT_SLASHEQ;
            else if (c == '%' && c2 == '=') k2 = WT_PERCENTEQ;
            else if (c == '&' && c2 == '=') k2 = WT_AMPEQ;
            else if (c == '|' && c2 == '=') k2 = WT_PIPEEQ;
            else if (c == '^' && c2 == '=') k2 = WT_CARETEQ;
            else if (c == '+' && c2 == '+') k2 = WT_PLUSPLUS;
            else if (c == '-' && c2 == '-') k2 = WT_MINUSMINUS;
            if (k2 != WT_EOF) {
                ns_array_push(toks, ((wg_tok){k2, wg_slice(src, start, 2), sl, sc}));
                i += 2; col += 2; continue;
            }
        }
        // 1-char tokens
        wg_tok_kind k1 = WT_EOF;
        switch (c) {
            case '@': k1 = WT_AT; break;
            case '(': k1 = WT_LPAREN; break;
            case ')': k1 = WT_RPAREN; break;
            case '{': k1 = WT_LBRACE; break;
            case '}': k1 = WT_RBRACE; break;
            case '[': k1 = WT_LBRACKET; break;
            case ']': k1 = WT_RBRACKET; break;
            case '<': k1 = WT_LT; break;
            case '>': k1 = WT_GT; break;
            case ',': k1 = WT_COMMA; break;
            case ':': k1 = WT_COLON; break;
            case ';': k1 = WT_SEMI; break;
            case '.': k1 = WT_DOT; break;
            case '=': k1 = WT_EQ; break;
            case '+': k1 = WT_PLUS; break;
            case '-': k1 = WT_MINUS; break;
            case '*': k1 = WT_STAR; break;
            case '/': k1 = WT_SLASH; break;
            case '%': k1 = WT_PERCENT; break;
            case '&': k1 = WT_AMP; break;
            case '|': k1 = WT_PIPE; break;
            case '^': k1 = WT_CARET; break;
            case '~': k1 = WT_TILDE; break;
            case '!': k1 = WT_BANG; break;
            default:
                ns_array_free(toks);
                return ns_wgsl_err_void((ns_code_loc){.l = sl, .o = sc}, "wgsl: unexpected character '%c'.", c);
        }
        ns_array_push(toks, ((wg_tok){k1, wg_slice(src, start, 1), sl, sc}));
        i++; col++;
    }

    ns_array_push(toks, ((wg_tok){WT_EOF, ns_str_null, line, col}));
    *out_tokens = toks;
    return ns_return_ok_void;
}

// ---------------------------------------------------------------------------
// AST Representation
// ---------------------------------------------------------------------------
typedef enum wg_type_kind {
    WTY_UNKNOWN = 0,
    WTY_VOID,
    WTY_BOOL,
    WTY_I32,
    WTY_U32,
    WTY_F32,
    WTY_F16,
    WTY_VEC,     // elem = scalar, dim = 2..4
    WTY_MAT,     // elem = scalar, cols = 2..4, rows = 2..4
    WTY_ARRAY,   // elem = type_id, count = 0 for runtime-sized
    WTY_ATOMIC,  // elem = scalar i32/u32
    WTY_TEX2D,   // elem = sampled scalar (f32/i32/u32)
    WTY_TEX_ST2D,// format = ns_str, access = WG_ACC_*
    WTY_STRUCT,  // name = struct name, struct_id = index (-1 unresolved)
} wg_type_kind;

typedef enum wg_addr_space {
    WG_AS_NONE = 0,
    WG_AS_FUNCTION,
    WG_AS_PRIVATE,
    WG_AS_WORKGROUP,
    WG_AS_UNIFORM,
    WG_AS_STORAGE,
} wg_addr_space;

typedef enum wg_access {
    WG_ACC_DEFAULT = 0,
    WG_ACC_READ,
    WG_ACC_WRITE,
    WG_ACC_READ_WRITE,
} wg_access;

typedef struct wg_type {
    wg_type_kind kind;
    i32 elem;      // type index
    i32 dim;       // vec width / mat cols
    i32 rows;      // mat rows
    i32 count;     // fixed array length (0 = unsized)
    ns_str name;   // struct name or tex format
    wg_access acc; // storage texture access
    i32 struct_id;
} wg_type;

typedef struct wg_field {
    ns_str name;
    i32 type_id;
    ns_code_loc loc;
} wg_field;

typedef struct wg_struct {
    ns_str name;
    wg_field *fields;
    ns_code_loc loc;
} wg_struct;

typedef struct wg_global {
    ns_str name;
    ns_bool is_const;
    wg_addr_space space;
    wg_access acc;
    i32 group;
    i32 binding;
    ns_bool has_group;
    ns_bool has_binding;
    i32 type_id;
    i32 init_expr; // -1 if none
    ns_code_loc loc;
} wg_global;

typedef enum wg_builtin_in {
    WBI_NONE = 0,
    WBI_GLOBAL_INVOCATION_ID,
    WBI_LOCAL_INVOCATION_ID,
    WBI_LOCAL_INVOCATION_INDEX,
    WBI_WORKGROUP_ID,
    WBI_NUM_WORKGROUPS,
} wg_builtin_in;

typedef struct wg_param {
    ns_str name;
    i32 type_id;
    wg_builtin_in builtin;
    ns_code_loc loc;
} wg_param;

typedef enum wg_expr_kind {
    WEX_INT = 0,
    WEX_FLOAT,
    WEX_BOOL,
    WEX_IDENT,
    WEX_UNARY,
    WEX_BINARY,
    WEX_CALL,      // name = callee, call_type_id >= 0 for vec/mat/array/bitcast<T>
    WEX_INDEX,
    WEX_MEMBER,
    WEX_PAREN,
} wg_expr_kind;

typedef struct wg_expr {
    wg_expr_kind kind;
    ns_code_loc loc;
    i32 type_id; // inferred (0 = unknown)
    ns_str text; // literal text, ident, member, callee name
    wg_tok_kind op;
    i32 a; // unary operand, binary lhs, index base, member base, paren inner
    i32 b; // binary rhs, index expr
    i32 *args;
    i32 call_type_id; // -1 unless type constructor / bitcast<T>
    ns_bool is_bitcast;
} wg_expr;

typedef enum wg_stmt_kind {
    WST_BLOCK = 0,
    WST_VAR,       // var/let/const
    WST_ASSIGN,    // lhs op rhs
    WST_INCDEC,    // lhs ++/--
    WST_IF,        // cond, then_stmt, else_stmt (-1 if none)
    WST_FOR,       // init_stmt (-1), cond (-1), update_stmt (-1), body
    WST_WHILE,     // cond, body
    WST_LOOP,      // body
    WST_SWITCH,    // cond, cases
    WST_BREAK,
    WST_CONTINUE,
    WST_RETURN,    // expr (-1 if void)
    WST_EXPR,
    WST_EMPTY,
} wg_stmt_kind;

typedef struct wg_switch_case {
    i32 *selectors; // empty => default
    ns_bool is_default;
    i32 body;
} wg_switch_case;

typedef struct wg_stmt {
    wg_stmt_kind kind;
    ns_code_loc loc;
    i32 *stmts;          // block children
    ns_str name;         // WST_VAR
    ns_bool is_const;    // let or const
    ns_bool is_let;
    i32 type_id;         // WST_VAR explicit/inferred type (0 = none)
    i32 expr;            // init / cond / return / expr
    i32 lhs;             // assign / incdec
    i32 rhs;             // assign
    wg_tok_kind op;      // assign / incdec
    i32 then_stmt;
    i32 else_stmt;
    i32 init_stmt;       // for
    i32 update_stmt;     // for
    wg_switch_case *cases;
} wg_stmt;

typedef struct wg_fn {
    ns_str name;
    wg_param *params;
    i32 ret_type_id; // WTY_VOID if omitted
    i32 body;
    ns_bool is_compute;
    i32 wg_x, wg_y, wg_z;
    // Transitive usage indices (into module.globals)
    i32 *used_globals;
    i32 *used_fns; // callee indices (callees-first order computed later)
    ns_bool reachable;
    ns_code_loc loc;
} wg_fn;

typedef struct wg_mod {
    wg_type *types;
    wg_struct *structs;
    wg_global *globals;
    wg_fn *fns;
    wg_expr *exprs;
    wg_stmt *stmts;
    i32 t_unknown, t_void, t_bool, t_i32, t_u32, t_f32, t_f16;
} wg_mod;

static void wg_mod_free(wg_mod *m) {
    for (i32 i = 0; i < (i32)ns_array_length(m->structs); ++i) ns_array_free(m->structs[i].fields);
    ns_array_free(m->structs);
    ns_array_free(m->globals);
    for (i32 i = 0; i < (i32)ns_array_length(m->fns); ++i) {
        ns_array_free(m->fns[i].params);
        ns_array_free(m->fns[i].used_globals);
        ns_array_free(m->fns[i].used_fns);
    }
    ns_array_free(m->fns);
    for (i32 i = 0; i < (i32)ns_array_length(m->exprs); ++i) ns_array_free(m->exprs[i].args);
    ns_array_free(m->exprs);
    for (i32 i = 0; i < (i32)ns_array_length(m->stmts); ++i) {
        ns_array_free(m->stmts[i].stmts);
        for (i32 c = 0; c < (i32)ns_array_length(m->stmts[i].cases); ++c) {
            ns_array_free(m->stmts[i].cases[c].selectors);
        }
        ns_array_free(m->stmts[i].cases);
    }
    ns_array_free(m->stmts);
    ns_array_free(m->types);
}

static i32 wg_add_type(wg_mod *m, wg_type t) {
    i32 idx = (i32)ns_array_length(m->types);
    ns_array_push(m->types, t);
    return idx;
}

static void wg_mod_init(wg_mod *m) {
    memset(m, 0, sizeof(*m));
    m->t_unknown = wg_add_type(m, (wg_type){.kind = WTY_UNKNOWN, .struct_id = -1});
    m->t_void    = wg_add_type(m, (wg_type){.kind = WTY_VOID,    .struct_id = -1});
    m->t_bool    = wg_add_type(m, (wg_type){.kind = WTY_BOOL,    .struct_id = -1});
    m->t_i32     = wg_add_type(m, (wg_type){.kind = WTY_I32,     .struct_id = -1});
    m->t_u32     = wg_add_type(m, (wg_type){.kind = WTY_U32,     .struct_id = -1});
    m->t_f32     = wg_add_type(m, (wg_type){.kind = WTY_F32,     .struct_id = -1});
    m->t_f16     = wg_add_type(m, (wg_type){.kind = WTY_F16,     .struct_id = -1});
}

static i32 wg_type_vec(wg_mod *m, i32 elem, i32 dim) {
    for (i32 i = 0; i < (i32)ns_array_length(m->types); ++i) {
        if (m->types[i].kind == WTY_VEC && m->types[i].elem == elem && m->types[i].dim == dim) return i;
    }
    return wg_add_type(m, (wg_type){.kind = WTY_VEC, .elem = elem, .dim = dim, .struct_id = -1});
}

static i32 wg_type_mat(wg_mod *m, i32 elem, i32 cols, i32 rows) {
    for (i32 i = 0; i < (i32)ns_array_length(m->types); ++i) {
        if (m->types[i].kind == WTY_MAT && m->types[i].elem == elem && m->types[i].dim == cols && m->types[i].rows == rows) return i;
    }
    return wg_add_type(m, (wg_type){.kind = WTY_MAT, .elem = elem, .dim = cols, .rows = rows, .struct_id = -1});
}

static i32 wg_type_array(wg_mod *m, i32 elem, i32 count) {
    return wg_add_type(m, (wg_type){.kind = WTY_ARRAY, .elem = elem, .count = count, .struct_id = -1});
}

static i32 wg_type_atomic(wg_mod *m, i32 elem) {
    return wg_add_type(m, (wg_type){.kind = WTY_ATOMIC, .elem = elem, .struct_id = -1});
}

static i32 wg_find_struct(wg_mod *m, ns_str name) {
    for (i32 i = 0; i < (i32)ns_array_length(m->structs); ++i) {
        if (ns_str_equals(m->structs[i].name, name)) return i;
    }
    return -1;
}

static i32 wg_find_global(wg_mod *m, ns_str name) {
    for (i32 i = 0; i < (i32)ns_array_length(m->globals); ++i) {
        if (ns_str_equals(m->globals[i].name, name)) return i;
    }
    return -1;
}

static i32 wg_find_fn(wg_mod *m, ns_str name) {
    for (i32 i = 0; i < (i32)ns_array_length(m->fns); ++i) {
        if (ns_str_equals(m->fns[i].name, name)) return i;
    }
    return -1;
}

static i32 wg_add_expr(wg_mod *m, wg_expr e) {
    i32 idx = (i32)ns_array_length(m->exprs);
    ns_array_push(m->exprs, e);
    return idx;
}

static i32 wg_add_stmt(wg_mod *m, wg_stmt s) {
    i32 idx = (i32)ns_array_length(m->stmts);
    ns_array_push(m->stmts, s);
    return idx;
}

// ---------------------------------------------------------------------------
// Parser
// ---------------------------------------------------------------------------
typedef struct wg_parser {
    wg_mod *m;
    wg_tok *toks;
    i32 pos;
    i32 gt_split; // >0 when a WT_SHR token was split into two WT_GT closes
} wg_parser;

static wg_tok *wg_peek(wg_parser *p) {
    return &p->toks[p->pos];
}
static ns_code_loc wg_loc(wg_parser *p) {
    wg_tok *t = wg_peek(p);
    return (ns_code_loc){.l = t->line, .o = t->col};
}
static wg_tok *wg_next(wg_parser *p) {
    wg_tok *t = &p->toks[p->pos];
    if (t->kind != WT_EOF) p->pos++;
    return t;
}
static ns_bool wg_check(wg_parser *p, wg_tok_kind k) {
    if (k == WT_GT && p->gt_split > 0) return true;
    return wg_peek(p)->kind == k;
}
static ns_bool wg_check_kw(wg_parser *p, const char *kw) {
    wg_tok *t = wg_peek(p);
    return t->kind == WT_IDENT && wg_eq(t->text, kw);
}
static ns_bool wg_match(wg_parser *p, wg_tok_kind k) {
    if (k == WT_GT && p->gt_split > 0) {
        p->gt_split--;
        return true;
    }
    if (k == WT_GT && wg_peek(p)->kind == WT_SHR) {
        // Split `>>` into two `>` template closings.
        p->pos++;
        p->gt_split = 1;
        return true;
    }
    if (wg_peek(p)->kind == k) {
        p->pos++;
        return true;
    }
    return false;
}
static ns_bool wg_match_kw(wg_parser *p, const char *kw) {
    if (wg_check_kw(p, kw)) { p->pos++; return true; }
    return false;
}
static ns_return_void wg_expect(wg_parser *p, wg_tok_kind k, const char *what) {
    if (wg_match(p, k)) return ns_return_ok_void;
    wg_tok *t = wg_peek(p);
    return ns_wgsl_err_void(wg_loc(p), "wgsl: expected %s, got '%.*s'.", what, t->text.len, t->text.data ? t->text.data : (const i8 *)"EOF");
}
static ns_return_void wg_expect_ident(wg_parser *p, ns_str *out, const char *what) {
    wg_tok *t = wg_peek(p);
    if (t->kind != WT_IDENT) {
        return ns_wgsl_err_void(wg_loc(p), "wgsl: expected %s, got '%.*s'.", what, t->text.len, t->text.data ? t->text.data : (const i8 *)"EOF");
    }
    *out = t->text;
    p->pos++;
    return ns_return_ok_void;
}

static ns_bool wg_is_type_name(ns_str s, i32 *out_scalar_dim) {
    // Returns 0 if not a builtin type name, or 1 for scalar/template/alias.
    ns_unused(out_scalar_dim);
    static const char *names[] = {
        "bool", "i32", "u32", "f32", "f16",
        "vec2", "vec3", "vec4",
        "vec2f", "vec3f", "vec4f",
        "vec2i", "vec3i", "vec4i",
        "vec2u", "vec3u", "vec4u",
        "vec2h", "vec3h", "vec4h",
        "mat2x2", "mat3x3", "mat4x4",
        "mat2x2f", "mat3x3f", "mat4x4f",
        "array", "atomic",
        "texture_2d", "texture_storage_2d",
    };
    for (szt i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        if (wg_eq(s, names[i])) return true;
    }
    return false;
}

static i32 wg_parse_int_lit(ns_str text) {
    if (text.len <= 0) return 0;
    char buf[64];
    i32 n = text.len < 63 ? text.len : 63;
    memcpy(buf, text.data, (szt)n);
    buf[n] = '\0';
    // strip trailing u/i
    if (n > 0 && (buf[n - 1] == 'u' || buf[n - 1] == 'i')) buf[n - 1] = '\0';
    return (i32)strtoul(buf, NULL, 0);
}

static ns_return_void wg_parse_type(wg_parser *p, i32 *out_type);
static ns_return_void wg_parse_expr(wg_parser *p, i32 *out_expr);
static ns_return_void wg_parse_stmt(wg_parser *p, i32 *out_stmt);
static ns_return_void wg_parse_block(wg_parser *p, i32 *out_stmt);

static ns_return_void wg_parse_type_alias_scalar(wg_parser *p, char suffix, i32 *out) {
    if (suffix == 'f') *out = p->m->t_f32;
    else if (suffix == 'i') *out = p->m->t_i32;
    else if (suffix == 'u') *out = p->m->t_u32;
    else if (suffix == 'h') *out = p->m->t_f16;
    else return ns_wgsl_err_void(wg_loc(p), "wgsl: unsupported vector alias suffix.");
    return ns_return_ok_void;
}

static ns_return_void wg_parse_type(wg_parser *p, i32 *out_type) {
    ns_str name = ns_str_null;
    ns_return_void r = wg_expect_ident(p, &name, "type name");
    if (ns_return_is_error(r)) return r;

    if (wg_eq(name, "bool")) { *out_type = p->m->t_bool; return ns_return_ok_void; }
    if (wg_eq(name, "i32"))  { *out_type = p->m->t_i32;  return ns_return_ok_void; }
    if (wg_eq(name, "u32"))  { *out_type = p->m->t_u32;  return ns_return_ok_void; }
    if (wg_eq(name, "f32"))  { *out_type = p->m->t_f32;  return ns_return_ok_void; }
    if (wg_eq(name, "f16"))  { *out_type = p->m->t_f16;  return ns_return_ok_void; }

    if (wg_eq(name, "vec2") || wg_eq(name, "vec3") || wg_eq(name, "vec4")) {
        i32 dim = (char)name.data[3] - '0';
        i32 elem = p->m->t_f32;
        if (wg_match(p, WT_LT)) {
            r = wg_parse_type(p, &elem);
            if (ns_return_is_error(r)) return r;
            r = wg_expect(p, WT_GT, ">");
            if (ns_return_is_error(r)) return r;
        }
        *out_type = wg_type_vec(p->m, elem, dim);
        return ns_return_ok_void;
    }
    if (name.len == 5 && memcmp(name.data, "vec", 3) == 0 &&
        name.data[3] >= '2' && name.data[3] <= '4') {
        i32 dim = (char)name.data[3] - '0';
        i32 elem = 0;
        r = wg_parse_type_alias_scalar(p, (char)name.data[4], &elem);
        if (ns_return_is_error(r)) return r;
        *out_type = wg_type_vec(p->m, elem, dim);
        return ns_return_ok_void;
    }
    if (wg_eq(name, "mat2x2") || wg_eq(name, "mat3x3") || wg_eq(name, "mat4x4")) {
        i32 dim = (char)name.data[3] - '0';
        i32 elem = p->m->t_f32;
        if (wg_match(p, WT_LT)) {
            r = wg_parse_type(p, &elem);
            if (ns_return_is_error(r)) return r;
            r = wg_expect(p, WT_GT, ">");
            if (ns_return_is_error(r)) return r;
        }
        *out_type = wg_type_mat(p->m, elem, dim, dim);
        return ns_return_ok_void;
    }
    if (wg_eq(name, "mat2x2f") || wg_eq(name, "mat3x3f") || wg_eq(name, "mat4x4f")) {
        i32 dim = (char)name.data[3] - '0';
        *out_type = wg_type_mat(p->m, p->m->t_f32, dim, dim);
        return ns_return_ok_void;
    }
    if (wg_eq(name, "array")) {
        r = wg_expect(p, WT_LT, "<");
        if (ns_return_is_error(r)) return r;
        i32 elem = 0;
        r = wg_parse_type(p, &elem);
        if (ns_return_is_error(r)) return r;
        i32 count = 0;
        if (wg_match(p, WT_COMMA)) {
            wg_tok *ct = wg_peek(p);
            if (ct->kind == WT_INT) {
                count = wg_parse_int_lit(ct->text);
                p->pos++;
            } else {
                return ns_wgsl_err_void(wg_loc(p), "wgsl: expected integer array length.");
            }
            wg_match(p, WT_COMMA);
        }
        r = wg_expect(p, WT_GT, ">");
        if (ns_return_is_error(r)) return r;
        *out_type = wg_type_array(p->m, elem, count);
        return ns_return_ok_void;
    }
    if (wg_eq(name, "atomic")) {
        r = wg_expect(p, WT_LT, "<");
        if (ns_return_is_error(r)) return r;
        i32 elem = 0;
        r = wg_parse_type(p, &elem);
        if (ns_return_is_error(r)) return r;
        r = wg_expect(p, WT_GT, ">");
        if (ns_return_is_error(r)) return r;
        *out_type = wg_type_atomic(p->m, elem);
        return ns_return_ok_void;
    }
    if (wg_eq(name, "texture_2d")) {
        r = wg_expect(p, WT_LT, "<");
        if (ns_return_is_error(r)) return r;
        i32 elem = 0;
        r = wg_parse_type(p, &elem);
        if (ns_return_is_error(r)) return r;
        r = wg_expect(p, WT_GT, ">");
        if (ns_return_is_error(r)) return r;
        *out_type = wg_add_type(p->m, (wg_type){.kind = WTY_TEX2D, .elem = elem, .struct_id = -1});
        return ns_return_ok_void;
    }
    if (wg_eq(name, "texture_storage_2d")) {
        r = wg_expect(p, WT_LT, "<");
        if (ns_return_is_error(r)) return r;
        ns_str fmt = ns_str_null, acc_s = ns_str_null;
        r = wg_expect_ident(p, &fmt, "texture format");
        if (ns_return_is_error(r)) return r;
        r = wg_expect(p, WT_COMMA, ",");
        if (ns_return_is_error(r)) return r;
        r = wg_expect_ident(p, &acc_s, "texture access");
        if (ns_return_is_error(r)) return r;
        r = wg_expect(p, WT_GT, ">");
        if (ns_return_is_error(r)) return r;
        wg_access acc = WG_ACC_READ_WRITE;
        if (wg_eq(acc_s, "read")) acc = WG_ACC_READ;
        else if (wg_eq(acc_s, "write")) acc = WG_ACC_WRITE;
        *out_type = wg_add_type(p->m, (wg_type){.kind = WTY_TEX_ST2D, .name = fmt, .acc = acc, .struct_id = -1});
        return ns_return_ok_void;
    }

    // User struct type
    *out_type = wg_add_type(p->m, (wg_type){.kind = WTY_STRUCT, .name = name, .struct_id = wg_find_struct(p->m, name)});
    return ns_return_ok_void;
}

static ns_bool wg_looks_like_template_call(wg_parser *p) {
    // At current pos, peeked token is IDENT and next is `<`.
    // Disambiguate `bitcast<T>(...)` / `vec2<f32>(...)` / `array<T, N>(...)`
    // from comparison `a < b`.
    wg_tok *t = wg_peek(p);
    if (t->kind != WT_IDENT) return false;
    if (p->pos + 1 >= (i32)ns_array_length(p->toks) || p->toks[p->pos + 1].kind != WT_LT) return false;
    return wg_eq(t->text, "bitcast") || wg_is_type_name(t->text, NULL);
}

static ns_return_void wg_parse_primary(wg_parser *p, i32 *out) {
    ns_code_loc loc = wg_loc(p);
    wg_tok *t = wg_peek(p);

    if (t->kind == WT_LPAREN) {
        p->pos++;
        i32 inner = -1;
        ns_return_void r = wg_parse_expr(p, &inner);
        if (ns_return_is_error(r)) return r;
        r = wg_expect(p, WT_RPAREN, ")");
        if (ns_return_is_error(r)) return r;
        *out = wg_add_expr(p->m, (wg_expr){.kind = WEX_PAREN, .loc = loc, .a = inner, .b = -1, .call_type_id = -1});
        return ns_return_ok_void;
    }
    if (t->kind == WT_INT) {
        p->pos++;
        *out = wg_add_expr(p->m, (wg_expr){.kind = WEX_INT, .loc = loc, .text = t->text, .a = -1, .b = -1, .call_type_id = -1});
        return ns_return_ok_void;
    }
    if (t->kind == WT_FLOAT) {
        p->pos++;
        *out = wg_add_expr(p->m, (wg_expr){.kind = WEX_FLOAT, .loc = loc, .text = t->text, .a = -1, .b = -1, .call_type_id = -1});
        return ns_return_ok_void;
    }
    if (t->kind == WT_IDENT) {
        if (wg_eq(t->text, "true") || wg_eq(t->text, "false")) {
            p->pos++;
            *out = wg_add_expr(p->m, (wg_expr){.kind = WEX_BOOL, .loc = loc, .text = t->text, .type_id = p->m->t_bool, .a = -1, .b = -1, .call_type_id = -1});
            return ns_return_ok_void;
        }
        if (wg_looks_like_template_call(p)) {
            ns_bool is_bitcast = wg_eq(t->text, "bitcast");
            i32 call_type = -1;
            ns_str cname = t->text;
            ns_return_void r;
            if (is_bitcast) {
                p->pos++;
                r = wg_expect(p, WT_LT, "<");
                if (ns_return_is_error(r)) return r;
                r = wg_parse_type(p, &call_type);
                if (ns_return_is_error(r)) return r;
                r = wg_expect(p, WT_GT, ">");
                if (ns_return_is_error(r)) return r;
            } else {
                r = wg_parse_type(p, &call_type);
                if (ns_return_is_error(r)) return r;
            }
            r = wg_expect(p, WT_LPAREN, "(");
            if (ns_return_is_error(r)) return r;
            i32 *args = ns_null;
            if (!wg_check(p, WT_RPAREN)) {
                while (true) {
                    i32 ae = -1;
                    r = wg_parse_expr(p, &ae);
                    if (ns_return_is_error(r)) { ns_array_free(args); return r; }
                    ns_array_push(args, ae);
                    if (!wg_match(p, WT_COMMA)) break;
                    if (wg_check(p, WT_RPAREN)) break;
                }
            }
            r = wg_expect(p, WT_RPAREN, ")");
            if (ns_return_is_error(r)) { ns_array_free(args); return r; }
            *out = wg_add_expr(p->m, (wg_expr){
                .kind = WEX_CALL, .loc = loc, .text = cname,
                .args = args, .call_type_id = call_type, .is_bitcast = is_bitcast,
                .a = -1, .b = -1,
            });
            return ns_return_ok_void;
        }

        ns_str name = t->text;
        p->pos++;
        if (wg_match(p, WT_LPAREN)) {
            i32 *args = ns_null;
            ns_return_void r;
            if (!wg_check(p, WT_RPAREN)) {
                while (true) {
                    i32 ae = -1;
                    r = wg_parse_expr(p, &ae);
                    if (ns_return_is_error(r)) { ns_array_free(args); return r; }
                    ns_array_push(args, ae);
                    if (!wg_match(p, WT_COMMA)) break;
                    if (wg_check(p, WT_RPAREN)) break;
                }
            }
            r = wg_expect(p, WT_RPAREN, ")");
            if (ns_return_is_error(r)) { ns_array_free(args); return r; }
            i32 call_type = -1;
            if (wg_is_type_name(name, NULL)) {
                // Handle vec2f(x), vec3f(...), etc. and bare vec2/3/4
                if (wg_eq(name, "f32")) call_type = p->m->t_f32;
                else if (wg_eq(name, "u32")) call_type = p->m->t_u32;
                else if (wg_eq(name, "i32")) call_type = p->m->t_i32;
                else if (wg_eq(name, "f16")) call_type = p->m->t_f16;
                else if (wg_eq(name, "bool")) call_type = p->m->t_bool;
                else if (name.len == 5 && memcmp(name.data, "vec", 3) == 0 && name.data[3] >= '2' && name.data[3] <= '4') {
                    i32 sc = p->m->t_f32;
                    char sfx = (char)name.data[4];
                    if (sfx == 'i') sc = p->m->t_i32;
                    else if (sfx == 'u') sc = p->m->t_u32;
                    else if (sfx == 'h') sc = p->m->t_f16;
                    call_type = wg_type_vec(p->m, sc, (char)name.data[3] - '0');
                }
            }
            *out = wg_add_expr(p->m, (wg_expr){
                .kind = WEX_CALL, .loc = loc, .text = name,
                .args = args, .call_type_id = call_type, .a = -1, .b = -1,
            });
            return ns_return_ok_void;
        }
        *out = wg_add_expr(p->m, (wg_expr){.kind = WEX_IDENT, .loc = loc, .text = name, .a = -1, .b = -1, .call_type_id = -1});
        return ns_return_ok_void;
    }

    return ns_wgsl_err_void(loc, "wgsl: expected expression, got '%.*s'.", t->text.len, t->text.data ? t->text.data : (const i8 *)"EOF");
}

static ns_return_void wg_parse_postfix(wg_parser *p, i32 *out) {
    ns_return_void r = wg_parse_primary(p, out);
    if (ns_return_is_error(r)) return r;
    while (true) {
        ns_code_loc loc = wg_loc(p);
        if (wg_match(p, WT_LBRACKET)) {
            i32 idx = -1;
            r = wg_parse_expr(p, &idx);
            if (ns_return_is_error(r)) return r;
            r = wg_expect(p, WT_RBRACKET, "]");
            if (ns_return_is_error(r)) return r;
            *out = wg_add_expr(p->m, (wg_expr){.kind = WEX_INDEX, .loc = loc, .a = *out, .b = idx, .call_type_id = -1});
        } else if (wg_match(p, WT_DOT)) {
            ns_str field = ns_str_null;
            r = wg_expect_ident(p, &field, "member name");
            if (ns_return_is_error(r)) return r;
            *out = wg_add_expr(p->m, (wg_expr){.kind = WEX_MEMBER, .loc = loc, .text = field, .a = *out, .b = -1, .call_type_id = -1});
        } else {
            break;
        }
    }
    return ns_return_ok_void;
}

static ns_return_void wg_parse_unary(wg_parser *p, i32 *out) {
    wg_tok *t = wg_peek(p);
    if (t->kind == WT_MINUS || t->kind == WT_BANG || t->kind == WT_TILDE || t->kind == WT_AMP || t->kind == WT_STAR) {
        ns_code_loc loc = wg_loc(p);
        wg_tok_kind op = t->kind;
        p->pos++;
        i32 sub = -1;
        ns_return_void r = wg_parse_unary(p, &sub);
        if (ns_return_is_error(r)) return r;
        *out = wg_add_expr(p->m, (wg_expr){.kind = WEX_UNARY, .loc = loc, .op = op, .a = sub, .b = -1, .call_type_id = -1});
        return ns_return_ok_void;
    }
    return wg_parse_postfix(p, out);
}

static i32 wg_bin_prec(wg_tok_kind k) {
    switch (k) {
        case WT_STAR: case WT_SLASH: case WT_PERCENT: return 10;
        case WT_PLUS: case WT_MINUS: return 9;
        case WT_SHL: case WT_SHR: return 8;
        case WT_LT: case WT_GT: case WT_LTE: case WT_GTE: return 7;
        case WT_EQEQ: case WT_NEQ: return 6;
        case WT_AMP: return 5;
        case WT_CARET: return 4;
        case WT_PIPE: return 3;
        case WT_AND: return 2;
        case WT_OR: return 1;
        default: return 0;
    }
}

static ns_return_void wg_parse_binary(wg_parser *p, i32 min_prec, i32 *out) {
    ns_return_void r = wg_parse_unary(p, out);
    if (ns_return_is_error(r)) return r;
    while (true) {
        wg_tok_kind op = wg_peek(p)->kind;
        i32 prec = wg_bin_prec(op);
        if (prec == 0 || prec < min_prec) break;
        ns_code_loc loc = wg_loc(p);
        p->pos++;
        i32 rhs = -1;
        r = wg_parse_binary(p, prec + 1, &rhs);
        if (ns_return_is_error(r)) return r;
        *out = wg_add_expr(p->m, (wg_expr){.kind = WEX_BINARY, .loc = loc, .op = op, .a = *out, .b = rhs, .call_type_id = -1});
    }
    return ns_return_ok_void;
}

static ns_return_void wg_parse_expr(wg_parser *p, i32 *out) {
    return wg_parse_binary(p, 1, out);
}

static ns_bool wg_is_assign_op(wg_tok_kind k) {
    switch (k) {
        case WT_EQ: case WT_PLUSEQ: case WT_MINUSEQ: case WT_STAREQ:
        case WT_SLASHEQ: case WT_PERCENTEQ: case WT_AMPEQ: case WT_PIPEEQ:
        case WT_CARETEQ: case WT_SHLEQ: case WT_SHREQ:
            return true;
        default: return false;
    }
}

static ns_return_void wg_parse_simple_stmt(wg_parser *p, i32 *out) {
    ns_code_loc loc = wg_loc(p);
    if (wg_check_kw(p, "let") || wg_check_kw(p, "var") || wg_check_kw(p, "const")) {
        ns_bool is_let = wg_check_kw(p, "let");
        ns_bool is_const = is_let || wg_check_kw(p, "const");
        p->pos++;
        // Optional <function> on var
        if (!is_const && wg_match(p, WT_LT)) {
            while (!wg_check(p, WT_GT) && !wg_check(p, WT_EOF)) p->pos++;
            ns_return_void r = wg_expect(p, WT_GT, ">");
            if (ns_return_is_error(r)) return r;
        }
        ns_str name = ns_str_null;
        ns_return_void r = wg_expect_ident(p, &name, "variable name");
        if (ns_return_is_error(r)) return r;
        i32 tid = 0;
        if (wg_match(p, WT_COLON)) {
            r = wg_parse_type(p, &tid);
            if (ns_return_is_error(r)) return r;
        }
        i32 init = -1;
        if (wg_match(p, WT_EQ)) {
            r = wg_parse_expr(p, &init);
            if (ns_return_is_error(r)) return r;
        }
        *out = wg_add_stmt(p->m, (wg_stmt){
            .kind = WST_VAR, .loc = loc, .name = name,
            .is_const = is_const, .is_let = is_let, .type_id = tid, .expr = init,
            .lhs = -1, .rhs = -1, .then_stmt = -1, .else_stmt = -1, .init_stmt = -1, .update_stmt = -1,
        });
        return ns_return_ok_void;
    }

    i32 lhs = -1;
    ns_return_void r = wg_parse_expr(p, &lhs);
    if (ns_return_is_error(r)) return r;
    if (wg_is_assign_op(wg_peek(p)->kind)) {
        wg_tok_kind op = wg_next(p)->kind;
        i32 rhs = -1;
        r = wg_parse_expr(p, &rhs);
        if (ns_return_is_error(r)) return r;
        *out = wg_add_stmt(p->m, (wg_stmt){
            .kind = WST_ASSIGN, .loc = loc, .op = op, .lhs = lhs, .rhs = rhs,
            .expr = -1, .then_stmt = -1, .else_stmt = -1, .init_stmt = -1, .update_stmt = -1,
        });
        return ns_return_ok_void;
    }
    if (wg_peek(p)->kind == WT_PLUSPLUS || wg_peek(p)->kind == WT_MINUSMINUS) {
        wg_tok_kind op = wg_next(p)->kind;
        *out = wg_add_stmt(p->m, (wg_stmt){
            .kind = WST_INCDEC, .loc = loc, .op = op, .lhs = lhs,
            .rhs = -1, .expr = -1, .then_stmt = -1, .else_stmt = -1, .init_stmt = -1, .update_stmt = -1,
        });
        return ns_return_ok_void;
    }
    *out = wg_add_stmt(p->m, (wg_stmt){
        .kind = WST_EXPR, .loc = loc, .expr = lhs,
        .lhs = -1, .rhs = -1, .then_stmt = -1, .else_stmt = -1, .init_stmt = -1, .update_stmt = -1,
    });
    return ns_return_ok_void;
}

static ns_return_void wg_parse_block(wg_parser *p, i32 *out) {
    ns_code_loc loc = wg_loc(p);
    ns_return_void r = wg_expect(p, WT_LBRACE, "{");
    if (ns_return_is_error(r)) return r;
    i32 *stmts = ns_null;
    while (!wg_check(p, WT_RBRACE) && !wg_check(p, WT_EOF)) {
        i32 s = -1;
        r = wg_parse_stmt(p, &s);
        if (ns_return_is_error(r)) { ns_array_free(stmts); return r; }
        ns_array_push(stmts, s);
    }
    r = wg_expect(p, WT_RBRACE, "}");
    if (ns_return_is_error(r)) { ns_array_free(stmts); return r; }
    *out = wg_add_stmt(p->m, (wg_stmt){
        .kind = WST_BLOCK, .loc = loc, .stmts = stmts,
        .expr = -1, .lhs = -1, .rhs = -1, .then_stmt = -1, .else_stmt = -1, .init_stmt = -1, .update_stmt = -1,
    });
    return ns_return_ok_void;
}

static ns_return_void wg_parse_stmt(wg_parser *p, i32 *out) {
    ns_code_loc loc = wg_loc(p);
    if (wg_match(p, WT_SEMI)) {
        *out = wg_add_stmt(p->m, (wg_stmt){.kind = WST_EMPTY, .loc = loc, .expr = -1, .lhs = -1, .rhs = -1, .then_stmt = -1, .else_stmt = -1, .init_stmt = -1, .update_stmt = -1});
        return ns_return_ok_void;
    }
    if (wg_check(p, WT_LBRACE)) return wg_parse_block(p, out);
    if (wg_match_kw(p, "if")) {
        i32 cond = -1, th = -1, el = -1;
        ns_return_void r = wg_parse_expr(p, &cond);
        if (ns_return_is_error(r)) return r;
        r = wg_parse_block(p, &th);
        if (ns_return_is_error(r)) return r;
        if (wg_match_kw(p, "else")) {
            if (wg_check_kw(p, "if")) r = wg_parse_stmt(p, &el);
            else r = wg_parse_block(p, &el);
            if (ns_return_is_error(r)) return r;
        }
        *out = wg_add_stmt(p->m, (wg_stmt){
            .kind = WST_IF, .loc = loc, .expr = cond, .then_stmt = th, .else_stmt = el,
            .lhs = -1, .rhs = -1, .init_stmt = -1, .update_stmt = -1,
        });
        return ns_return_ok_void;
    }
    if (wg_match_kw(p, "for")) {
        ns_return_void r = wg_expect(p, WT_LPAREN, "(");
        if (ns_return_is_error(r)) return r;
        i32 init = -1, cond = -1, upd = -1, body = -1;
        if (!wg_check(p, WT_SEMI)) {
            r = wg_parse_simple_stmt(p, &init);
            if (ns_return_is_error(r)) return r;
        }
        r = wg_expect(p, WT_SEMI, ";");
        if (ns_return_is_error(r)) return r;
        if (!wg_check(p, WT_SEMI)) {
            r = wg_parse_expr(p, &cond);
            if (ns_return_is_error(r)) return r;
        }
        r = wg_expect(p, WT_SEMI, ";");
        if (ns_return_is_error(r)) return r;
        if (!wg_check(p, WT_RPAREN)) {
            r = wg_parse_simple_stmt(p, &upd);
            if (ns_return_is_error(r)) return r;
        }
        r = wg_expect(p, WT_RPAREN, ")");
        if (ns_return_is_error(r)) return r;
        r = wg_parse_block(p, &body);
        if (ns_return_is_error(r)) return r;
        *out = wg_add_stmt(p->m, (wg_stmt){
            .kind = WST_FOR, .loc = loc, .init_stmt = init, .expr = cond, .update_stmt = upd, .then_stmt = body,
            .else_stmt = -1, .lhs = -1, .rhs = -1,
        });
        return ns_return_ok_void;
    }
    if (wg_match_kw(p, "while")) {
        i32 cond = -1, body = -1;
        ns_return_void r = wg_parse_expr(p, &cond);
        if (ns_return_is_error(r)) return r;
        r = wg_parse_block(p, &body);
        if (ns_return_is_error(r)) return r;
        *out = wg_add_stmt(p->m, (wg_stmt){
            .kind = WST_WHILE, .loc = loc, .expr = cond, .then_stmt = body,
            .else_stmt = -1, .lhs = -1, .rhs = -1, .init_stmt = -1, .update_stmt = -1,
        });
        return ns_return_ok_void;
    }
    if (wg_match_kw(p, "loop")) {
        i32 body = -1;
        ns_return_void r = wg_parse_block(p, &body);
        if (ns_return_is_error(r)) return r;
        *out = wg_add_stmt(p->m, (wg_stmt){
            .kind = WST_LOOP, .loc = loc, .then_stmt = body,
            .expr = -1, .else_stmt = -1, .lhs = -1, .rhs = -1, .init_stmt = -1, .update_stmt = -1,
        });
        return ns_return_ok_void;
    }
    if (wg_match_kw(p, "switch")) {
        i32 cond = -1;
        ns_return_void r = wg_parse_expr(p, &cond);
        if (ns_return_is_error(r)) return r;
        r = wg_expect(p, WT_LBRACE, "{");
        if (ns_return_is_error(r)) return r;
        wg_switch_case *cases = ns_null;
        while (!wg_check(p, WT_RBRACE) && !wg_check(p, WT_EOF)) {
            wg_switch_case sc = {0};
            if (wg_match_kw(p, "case")) {
                while (true) {
                    if (wg_match_kw(p, "default")) {
                        sc.is_default = true;
                    } else {
                        i32 sel = -1;
                        r = wg_parse_expr(p, &sel);
                        if (ns_return_is_error(r)) goto switch_fail;
                        ns_array_push(sc.selectors, sel);
                    }
                    if (!wg_match(p, WT_COMMA)) break;
                    if (wg_check(p, WT_COLON) || wg_check(p, WT_LBRACE)) break;
                }
                wg_match(p, WT_COLON);
            } else if (wg_match_kw(p, "default")) {
                sc.is_default = true;
                wg_match(p, WT_COLON);
            } else {
                r = ns_wgsl_err_void(wg_loc(p), "wgsl: expected 'case' or 'default' in switch.");
                goto switch_fail;
            }
            r = wg_parse_block(p, &sc.body);
            if (ns_return_is_error(r)) goto switch_fail;
            ns_array_push(cases, sc);
            continue;
        switch_fail:
            ns_array_free(sc.selectors);
            for (i32 ci = 0; ci < (i32)ns_array_length(cases); ++ci) ns_array_free(cases[ci].selectors);
            ns_array_free(cases);
            return r;
        }
        r = wg_expect(p, WT_RBRACE, "}");
        if (ns_return_is_error(r)) {
            for (i32 ci = 0; ci < (i32)ns_array_length(cases); ++ci) ns_array_free(cases[ci].selectors);
            ns_array_free(cases);
            return r;
        }
        *out = wg_add_stmt(p->m, (wg_stmt){
            .kind = WST_SWITCH, .loc = loc, .expr = cond, .cases = cases,
            .then_stmt = -1, .else_stmt = -1, .lhs = -1, .rhs = -1, .init_stmt = -1, .update_stmt = -1,
        });
        return ns_return_ok_void;
    }
    if (wg_match_kw(p, "break")) {
        ns_return_void r = wg_expect(p, WT_SEMI, ";");
        if (ns_return_is_error(r)) return r;
        *out = wg_add_stmt(p->m, (wg_stmt){.kind = WST_BREAK, .loc = loc, .expr = -1, .lhs = -1, .rhs = -1, .then_stmt = -1, .else_stmt = -1, .init_stmt = -1, .update_stmt = -1});
        return ns_return_ok_void;
    }
    if (wg_match_kw(p, "continue")) {
        ns_return_void r = wg_expect(p, WT_SEMI, ";");
        if (ns_return_is_error(r)) return r;
        *out = wg_add_stmt(p->m, (wg_stmt){.kind = WST_CONTINUE, .loc = loc, .expr = -1, .lhs = -1, .rhs = -1, .then_stmt = -1, .else_stmt = -1, .init_stmt = -1, .update_stmt = -1});
        return ns_return_ok_void;
    }
    if (wg_match_kw(p, "return")) {
        i32 e = -1;
        if (!wg_check(p, WT_SEMI)) {
            ns_return_void r = wg_parse_expr(p, &e);
            if (ns_return_is_error(r)) return r;
        }
        ns_return_void r = wg_expect(p, WT_SEMI, ";");
        if (ns_return_is_error(r)) return r;
        *out = wg_add_stmt(p->m, (wg_stmt){.kind = WST_RETURN, .loc = loc, .expr = e, .lhs = -1, .rhs = -1, .then_stmt = -1, .else_stmt = -1, .init_stmt = -1, .update_stmt = -1});
        return ns_return_ok_void;
    }
    ns_return_void r = wg_parse_simple_stmt(p, out);
    if (ns_return_is_error(r)) return r;
    return wg_expect(p, WT_SEMI, ";");
}

typedef struct wg_attr {
    ns_str name;
    i32 args[3];
    i32 arg_count;
    ns_str arg_ident;
} wg_attr;

static ns_return_void wg_parse_attrs(wg_parser *p, wg_attr **out_attrs) {
    wg_attr *attrs = ns_null;
    while (wg_match(p, WT_AT)) {
        wg_attr a = {0};
        ns_return_void r = wg_expect_ident(p, &a.name, "attribute name");
        if (ns_return_is_error(r)) { ns_array_free(attrs); return r; }
        if (wg_match(p, WT_LPAREN)) {
            while (!wg_check(p, WT_RPAREN) && !wg_check(p, WT_EOF)) {
                wg_tok *t = wg_peek(p);
                if (t->kind == WT_INT && a.arg_count < 3) {
                    a.args[a.arg_count++] = wg_parse_int_lit(t->text);
                    p->pos++;
                } else if (t->kind == WT_IDENT) {
                    a.arg_ident = t->text;
                    p->pos++;
                } else {
                    ns_array_free(attrs);
                    return ns_wgsl_err_void(wg_loc(p), "wgsl: unexpected attribute argument '%.*s'.", t->text.len, t->text.data);
                }
                if (!wg_match(p, WT_COMMA)) break;
            }
            r = wg_expect(p, WT_RPAREN, ")");
            if (ns_return_is_error(r)) { ns_array_free(attrs); return r; }
        }
        ns_array_push(attrs, a);
    }
    *out_attrs = attrs;
    return ns_return_ok_void;
}

static ns_return_void wg_parse_module(wg_parser *p) {
    while (!wg_check(p, WT_EOF)) {
        if (wg_match(p, WT_SEMI)) continue;
        wg_attr *attrs = ns_null;
        ns_return_void r = wg_parse_attrs(p, &attrs);
        if (ns_return_is_error(r)) return r;

        ns_code_loc loc = wg_loc(p);
        if (wg_match_kw(p, "struct")) {
            ns_array_free(attrs);
            wg_struct st = {.loc = loc};
            r = wg_expect_ident(p, &st.name, "struct name");
            if (ns_return_is_error(r)) return r;
            r = wg_expect(p, WT_LBRACE, "{");
            if (ns_return_is_error(r)) return r;
            while (!wg_check(p, WT_RBRACE) && !wg_check(p, WT_EOF)) {
                wg_attr *fattrs = ns_null;
                r = wg_parse_attrs(p, &fattrs);
                ns_array_free(fattrs);
                if (ns_return_is_error(r)) { ns_array_free(st.fields); return r; }
                wg_field f = {.loc = wg_loc(p)};
                r = wg_expect_ident(p, &f.name, "field name");
                if (ns_return_is_error(r)) { ns_array_free(st.fields); return r; }
                r = wg_expect(p, WT_COLON, ":");
                if (ns_return_is_error(r)) { ns_array_free(st.fields); return r; }
                r = wg_parse_type(p, &f.type_id);
                if (ns_return_is_error(r)) { ns_array_free(st.fields); return r; }
                ns_array_push(st.fields, f);
                if (!wg_match(p, WT_COMMA)) break;
            }
            r = wg_expect(p, WT_RBRACE, "}");
            if (ns_return_is_error(r)) { ns_array_free(st.fields); return r; }
            wg_match(p, WT_SEMI);
            ns_array_push(p->m->structs, st);
            continue;
        }

        if (wg_check_kw(p, "var") || wg_check_kw(p, "const")) {
            ns_bool is_const = wg_check_kw(p, "const");
            p->pos++;
            wg_global g = {
                .is_const = is_const, .space = WG_AS_NONE, .acc = WG_ACC_DEFAULT,
                .init_expr = -1, .loc = loc,
            };
            for (i32 i = 0; i < (i32)ns_array_length(attrs); ++i) {
                if (wg_eq(attrs[i].name, "group") && attrs[i].arg_count >= 1) {
                    g.has_group = true; g.group = attrs[i].args[0];
                } else if (wg_eq(attrs[i].name, "binding") && attrs[i].arg_count >= 1) {
                    g.has_binding = true; g.binding = attrs[i].args[0];
                }
            }
            ns_array_free(attrs);
            if (!is_const && wg_match(p, WT_LT)) {
                ns_str sp = ns_str_null;
                r = wg_expect_ident(p, &sp, "address space");
                if (ns_return_is_error(r)) return r;
                if (wg_eq(sp, "uniform")) g.space = WG_AS_UNIFORM;
                else if (wg_eq(sp, "storage")) g.space = WG_AS_STORAGE;
                else if (wg_eq(sp, "workgroup")) g.space = WG_AS_WORKGROUP;
                else if (wg_eq(sp, "private")) g.space = WG_AS_PRIVATE;
                else if (wg_eq(sp, "function")) g.space = WG_AS_FUNCTION;
                else return ns_wgsl_err_void(wg_loc(p), "wgsl: unsupported address space '%.*s'.", sp.len, sp.data);
                if (wg_match(p, WT_COMMA)) {
                    ns_str ac = ns_str_null;
                    r = wg_expect_ident(p, &ac, "access mode");
                    if (ns_return_is_error(r)) return r;
                    if (wg_eq(ac, "read")) g.acc = WG_ACC_READ;
                    else if (wg_eq(ac, "write")) g.acc = WG_ACC_WRITE;
                    else if (wg_eq(ac, "read_write")) g.acc = WG_ACC_READ_WRITE;
                }
                r = wg_expect(p, WT_GT, ">");
                if (ns_return_is_error(r)) return r;
            }
            r = wg_expect_ident(p, &g.name, "global name");
            if (ns_return_is_error(r)) return r;
            if (wg_match(p, WT_COLON)) {
                r = wg_parse_type(p, &g.type_id);
                if (ns_return_is_error(r)) return r;
            }
            if (wg_match(p, WT_EQ)) {
                r = wg_parse_expr(p, &g.init_expr);
                if (ns_return_is_error(r)) return r;
            }
            r = wg_expect(p, WT_SEMI, ";");
            if (ns_return_is_error(r)) return r;
            ns_array_push(p->m->globals, g);
            continue;
        }

        if (wg_match_kw(p, "fn")) {
            wg_fn fn = {.ret_type_id = p->m->t_void, .body = -1, .wg_x = 1, .wg_y = 1, .wg_z = 1, .loc = loc};
            for (i32 i = 0; i < (i32)ns_array_length(attrs); ++i) {
                if (wg_eq(attrs[i].name, "compute")) {
                    fn.is_compute = true;
                } else if (wg_eq(attrs[i].name, "workgroup_size")) {
                    if (attrs[i].arg_count >= 1) fn.wg_x = attrs[i].args[0];
                    if (attrs[i].arg_count >= 2) fn.wg_y = attrs[i].args[1];
                    if (attrs[i].arg_count >= 3) fn.wg_z = attrs[i].args[2];
                }
            }
            ns_array_free(attrs);
            r = wg_expect_ident(p, &fn.name, "function name");
            if (ns_return_is_error(r)) return r;
            r = wg_expect(p, WT_LPAREN, "(");
            if (ns_return_is_error(r)) return r;
            while (!wg_check(p, WT_RPAREN) && !wg_check(p, WT_EOF)) {
                wg_attr *pattrs = ns_null;
                r = wg_parse_attrs(p, &pattrs);
                if (ns_return_is_error(r)) { ns_array_free(fn.params); return r; }
                wg_param pm = {.loc = wg_loc(p)};
                for (i32 i = 0; i < (i32)ns_array_length(pattrs); ++i) {
                    if (wg_eq(pattrs[i].name, "builtin")) {
                        if (wg_eq(pattrs[i].arg_ident, "global_invocation_id")) pm.builtin = WBI_GLOBAL_INVOCATION_ID;
                        else if (wg_eq(pattrs[i].arg_ident, "local_invocation_id")) pm.builtin = WBI_LOCAL_INVOCATION_ID;
                        else if (wg_eq(pattrs[i].arg_ident, "local_invocation_index")) pm.builtin = WBI_LOCAL_INVOCATION_INDEX;
                        else if (wg_eq(pattrs[i].arg_ident, "workgroup_id")) pm.builtin = WBI_WORKGROUP_ID;
                        else if (wg_eq(pattrs[i].arg_ident, "num_workgroups")) pm.builtin = WBI_NUM_WORKGROUPS;
                        else {
                            ns_str bn = pattrs[i].arg_ident;
                            ns_array_free(pattrs);
                            ns_array_free(fn.params);
                            return ns_wgsl_err_void(pm.loc, "wgsl: unsupported @builtin(%.*s).", bn.len, bn.data);
                        }
                    }
                }
                ns_array_free(pattrs);
                r = wg_expect_ident(p, &pm.name, "parameter name");
                if (ns_return_is_error(r)) { ns_array_free(fn.params); return r; }
                r = wg_expect(p, WT_COLON, ":");
                if (ns_return_is_error(r)) { ns_array_free(fn.params); return r; }
                r = wg_parse_type(p, &pm.type_id);
                if (ns_return_is_error(r)) { ns_array_free(fn.params); return r; }
                ns_array_push(fn.params, pm);
                if (!wg_match(p, WT_COMMA)) break;
            }
            r = wg_expect(p, WT_RPAREN, ")");
            if (ns_return_is_error(r)) { ns_array_free(fn.params); return r; }
            if (wg_match(p, WT_ARROW)) {
                r = wg_parse_type(p, &fn.ret_type_id);
                if (ns_return_is_error(r)) { ns_array_free(fn.params); return r; }
            }
            r = wg_parse_block(p, &fn.body);
            if (ns_return_is_error(r)) { ns_array_free(fn.params); return r; }
            ns_array_push(p->m->fns, fn);
            continue;
        }

        ns_array_free(attrs);
        wg_tok *t = wg_peek(p);
        return ns_wgsl_err_void(loc, "wgsl: unexpected top-level token '%.*s'.", t->text.len, t->text.data ? t->text.data : (const i8 *)"EOF");
    }
    return ns_return_ok_void;
}

// ---------------------------------------------------------------------------
// Type inference & transitive global/fn usage analysis
// ---------------------------------------------------------------------------
typedef struct wg_local {
    ns_str name;
    i32 type_id;
} wg_local;

typedef struct wg_sema {
    wg_mod *m;
    wg_fn *fn;
    wg_local *locals;
} wg_sema;

static ns_bool wg_int_in(i32 *arr, i32 v) {
    for (i32 i = 0; i < (i32)ns_array_length(arr); ++i) {
        if (arr[i] == v) return true;
    }
    return false;
}
static void wg_add_unique(i32 **arr, i32 v) {
    if (!wg_int_in(*arr, v)) ns_array_push(*arr, v);
}

static i32 wg_lookup_local(wg_sema *s, ns_str name) {
    for (i32 i = (i32)ns_array_length(s->locals) - 1; i >= 0; --i) {
        if (ns_str_equals(s->locals[i].name, name)) return s->locals[i].type_id;
    }
    return -1;
}

static i32 wg_scalar_of(wg_mod *m, i32 tid) {
    if (tid <= 0 || tid >= (i32)ns_array_length(m->types)) return m->t_unknown;
    wg_type *t = &m->types[tid];
    if (t->kind == WTY_VEC || t->kind == WTY_MAT || t->kind == WTY_ATOMIC) return t->elem;
    return tid;
}

static ns_bool wg_is_float_scalar(wg_mod *m, i32 tid) {
    return tid == m->t_f32 || tid == m->t_f16;
}

static i32 wg_infer_expr(wg_sema *s, i32 eid) {
    if (eid < 0) return s->m->t_unknown;
    wg_expr *e = &s->m->exprs[eid];
    wg_mod *m = s->m;

    switch (e->kind) {
        case WEX_INT: {
            if (e->text.len > 0 && e->text.data[e->text.len - 1] == 'u') e->type_id = m->t_u32;
            else e->type_id = m->t_i32;
            return e->type_id;
        }
        case WEX_FLOAT:
            if (e->text.len > 0 && e->text.data[e->text.len - 1] == 'h') e->type_id = m->t_f16;
            else e->type_id = m->t_f32;
            return e->type_id;
        case WEX_BOOL:
            e->type_id = m->t_bool;
            return e->type_id;
        case WEX_PAREN:
            e->type_id = wg_infer_expr(s, e->a);
            return e->type_id;
        case WEX_IDENT: {
            i32 lt = wg_lookup_local(s, e->text);
            if (lt >= 0) { e->type_id = lt; return lt; }
            i32 gi = wg_find_global(m, e->text);
            if (gi >= 0) {
                if (s->fn) wg_add_unique(&s->fn->used_globals, gi);
                e->type_id = m->globals[gi].type_id;
                return e->type_id;
            }
            e->type_id = m->t_unknown;
            return e->type_id;
        }
        case WEX_UNARY: {
            i32 sub = wg_infer_expr(s, e->a);
            if (e->op == WT_BANG) e->type_id = m->t_bool;
            else e->type_id = sub;
            return e->type_id;
        }
        case WEX_BINARY: {
            i32 lt = wg_infer_expr(s, e->a);
            i32 rt = wg_infer_expr(s, e->b);
            if (e->op == WT_AND || e->op == WT_OR) { e->type_id = m->t_bool; return e->type_id; }
            if (e->op == WT_EQEQ || e->op == WT_NEQ || e->op == WT_LT || e->op == WT_GT || e->op == WT_LTE || e->op == WT_GTE) {
                if (lt > 0 && m->types[lt].kind == WTY_VEC) e->type_id = wg_type_vec(m, m->t_bool, m->types[lt].dim);
                else if (rt > 0 && m->types[rt].kind == WTY_VEC) e->type_id = wg_type_vec(m, m->t_bool, m->types[rt].dim);
                else e->type_id = m->t_bool;
                return e->type_id;
            }
            if (lt > 0 && m->types[lt].kind == WTY_VEC) e->type_id = lt;
            else if (rt > 0 && m->types[rt].kind == WTY_VEC) e->type_id = rt;
            else if (wg_is_float_scalar(m, lt) || wg_is_float_scalar(m, rt)) e->type_id = m->t_f32;
            else if (lt == m->t_u32 || rt == m->t_u32) e->type_id = m->t_u32;
            else if (lt == m->t_i32 || rt == m->t_i32) e->type_id = m->t_i32;
            else e->type_id = lt;
            return e->type_id;
        }
        case WEX_INDEX: {
            i32 bt = wg_infer_expr(s, e->a);
            wg_infer_expr(s, e->b);
            if (bt > 0 && bt < (i32)ns_array_length(m->types)) {
                wg_type *t = &m->types[bt];
                if (t->kind == WTY_ARRAY) { e->type_id = t->elem; return e->type_id; }
                if (t->kind == WTY_VEC)   { e->type_id = t->elem; return e->type_id; }
                if (t->kind == WTY_MAT)   { e->type_id = wg_type_vec(m, t->elem, t->rows); return e->type_id; }
            }
            e->type_id = m->t_unknown;
            return e->type_id;
        }
        case WEX_MEMBER: {
            i32 bt = wg_infer_expr(s, e->a);
            if (bt > 0 && bt < (i32)ns_array_length(m->types)) {
                wg_type *t = &m->types[bt];
                if (t->kind == WTY_VEC) {
                    if (e->text.len == 1) e->type_id = t->elem;
                    else if (e->text.len >= 2 && e->text.len <= 4) e->type_id = wg_type_vec(m, t->elem, e->text.len);
                    return e->type_id;
                }
                if (t->kind == WTY_STRUCT) {
                    i32 si = t->struct_id >= 0 ? t->struct_id : wg_find_struct(m, t->name);
                    if (si >= 0) {
                        wg_struct *st = &m->structs[si];
                        for (i32 fi = 0; fi < (i32)ns_array_length(st->fields); ++fi) {
                            if (ns_str_equals(st->fields[fi].name, e->text)) {
                                e->type_id = st->fields[fi].type_id;
                                return e->type_id;
                            }
                        }
                    }
                }
            }
            e->type_id = m->t_unknown;
            return e->type_id;
        }
        case WEX_CALL: {
            i32 argc = (i32)ns_array_length(e->args);
            for (i32 i = 0; i < argc; ++i) wg_infer_expr(s, e->args[i]);
            if (e->call_type_id >= 0) {
                e->type_id = e->call_type_id;
                return e->type_id;
            }
            i32 fi = wg_find_fn(m, e->text);
            if (fi >= 0) {
                if (s->fn) wg_add_unique(&s->fn->used_fns, fi);
                e->type_id = m->fns[fi].ret_type_id;
                return e->type_id;
            }
            if (wg_eq(e->text, "textureDimensions")) { e->type_id = wg_type_vec(m, m->t_u32, 2); return e->type_id; }
            if (wg_eq(e->text, "textureLoad"))       { e->type_id = wg_type_vec(m, m->t_f32, 4); return e->type_id; }
            if (wg_eq(e->text, "select") && argc >= 2) {
                e->type_id = m->exprs[e->args[1]].type_id;
                return e->type_id;
            }
            if (wg_eq(e->text, "dot") || wg_eq(e->text, "length") || wg_eq(e->text, "distance")) {
                e->type_id = m->t_f32; return e->type_id;
            }
            if (wg_starts(e->text, "atomic") && argc >= 1) {
                i32 ptr_t = m->exprs[e->args[0]].type_id;
                if (ptr_t > 0 && m->types[ptr_t].kind == WTY_ATOMIC) e->type_id = m->types[ptr_t].elem;
                else e->type_id = m->t_u32;
                return e->type_id;
            }
            if (wg_eq(e->text, "workgroupBarrier") || wg_eq(e->text, "storageBarrier")) {
                e->type_id = m->t_void; return e->type_id;
            }
            if (argc >= 1) {
                e->type_id = m->exprs[e->args[0]].type_id;
                return e->type_id;
            }
            e->type_id = m->t_unknown;
            return e->type_id;
        }
    }
    return m->t_unknown;
}

static void wg_infer_stmt(wg_sema *s, i32 sid) {
    if (sid < 0) return;
    wg_stmt *st = &s->m->stmts[sid];
    switch (st->kind) {
        case WST_BLOCK: {
            i32 mark = (i32)ns_array_length(s->locals);
            for (i32 i = 0; i < (i32)ns_array_length(st->stmts); ++i) wg_infer_stmt(s, st->stmts[i]);
            if (s->locals) ns_array_header(s->locals)->len = (szt)mark;
            break;
        }
        case WST_VAR: {
            i32 it = st->expr >= 0 ? wg_infer_expr(s, st->expr) : s->m->t_unknown;
            if (st->type_id <= 0) st->type_id = it;
            ns_array_push(s->locals, ((wg_local){st->name, st->type_id}));
            break;
        }
        case WST_ASSIGN:
            wg_infer_expr(s, st->lhs);
            wg_infer_expr(s, st->rhs);
            break;
        case WST_INCDEC:
            wg_infer_expr(s, st->lhs);
            break;
        case WST_IF:
            wg_infer_expr(s, st->expr);
            wg_infer_stmt(s, st->then_stmt);
            wg_infer_stmt(s, st->else_stmt);
            break;
        case WST_FOR: {
            i32 mark = (i32)ns_array_length(s->locals);
            wg_infer_stmt(s, st->init_stmt);
            wg_infer_expr(s, st->expr);
            wg_infer_stmt(s, st->update_stmt);
            wg_infer_stmt(s, st->then_stmt);
            if (s->locals) ns_array_header(s->locals)->len = (szt)mark;
            break;
        }
        case WST_WHILE:
            wg_infer_expr(s, st->expr);
            wg_infer_stmt(s, st->then_stmt);
            break;
        case WST_LOOP:
            wg_infer_stmt(s, st->then_stmt);
            break;
        case WST_SWITCH:
            wg_infer_expr(s, st->expr);
            for (i32 ci = 0; ci < (i32)ns_array_length(st->cases); ++ci) {
                for (i32 si = 0; si < (i32)ns_array_length(st->cases[ci].selectors); ++si) {
                    wg_infer_expr(s, st->cases[ci].selectors[si]);
                }
                wg_infer_stmt(s, st->cases[ci].body);
            }
            break;
        case WST_RETURN:
            wg_infer_expr(s, st->expr);
            break;
        case WST_EXPR:
            wg_infer_expr(s, st->expr);
            break;
        case WST_BREAK:
        case WST_CONTINUE:
        case WST_EMPTY:
            break;
    }
}

static void wg_analyze_fn_reach(wg_mod *m, i32 fi, i32 *order_out, i32 *order_len) {
    wg_fn *fn = &m->fns[fi];
    if (fn->reachable) return;
    fn->reachable = true;
    for (i32 i = 0; i < (i32)ns_array_length(fn->used_fns); ++i) {
        i32 ci = fn->used_fns[i];
        wg_analyze_fn_reach(m, ci, order_out, order_len);
    }
    order_out[(*order_len)++] = fi;
}

static void wg_propagate_globals(wg_mod *m, i32 *order, i32 order_len) {
    // order is callees-first, so one pass propagates all transitive globals.
    for (i32 oi = 0; oi < order_len; ++oi) {
        wg_fn *fn = &m->fns[order[oi]];
        for (i32 i = 0; i < (i32)ns_array_length(fn->used_fns); ++i) {
            wg_fn *callee = &m->fns[fn->used_fns[i]];
            for (i32 gi = 0; gi < (i32)ns_array_length(callee->used_globals); ++gi) {
                wg_add_unique(&fn->used_globals, callee->used_globals[gi]);
            }
        }
        // Sort used_globals by ascending WGSL declaration index for deterministic output.
        i32 n = (i32)ns_array_length(fn->used_globals);
        for (i32 i = 1; i < n; ++i) {
            i32 key = fn->used_globals[i];
            i32 j = i - 1;
            while (j >= 0 && fn->used_globals[j] > key) {
                fn->used_globals[j + 1] = fn->used_globals[j];
                j--;
            }
            fn->used_globals[j + 1] = key;
        }
    }
}

// ---------------------------------------------------------------------------
// Identifier escaping
// ---------------------------------------------------------------------------
static ns_bool wg_is_reserved_target(ns_str s, ns_shader_target t) {
    // Keep ABI identifiers untouched.
    if (wg_starts(s, "ns_")) return false;
    static const char *common[] = {
        "sample", "point", "line", "linear", "half", "in", "out", "input", "output",
        "shared", "groupshared", "matrix", "vector", "texture", "sampler", "buffer",
        "cbuffer", "row_major", "column_major", "filter", "patch", "precise", "static",
        "register", "packoffset", "namespace", "using", "typedef", "union", "enum",
        "class", "struct", "template", "operator", "this", "new", "delete", "signed",
        "unsigned", "long", "short", "double", "auto", "volatile", "extern", "inline",
        "export", "import", "fixed", "device", "constant", "thread", "threadgroup",
        "kernel", "vertex", "fragment", "pixel", "metal", "main", "char", "byte",
        "dword", "string", "centroid", "flat", "smooth", "noperspective", "invariant",
        "readonly", "writeonly", "coherent", "restrict", "layout", "precision",
    };
    ns_unused(t);
    for (szt i = 0; i < sizeof(common) / sizeof(common[0]); ++i) {
        if (wg_eq(s, common[i])) return true;
    }
    return false;
}

typedef struct wg_emit {
    wg_mod *m;
    ns_shader_target target;
    ns_wgsl_options opts;
    wg_fn *entry;
    wg_fn *cur_fn;
    ns_str out;
    ns_str pre;
    i32 indent;
    i32 tmp_id;
    ns_bool uses_tex_dims;
    ns_bool uses_local_work;
    wg_local *locals;
} wg_emit;

static void wg_emit_ident(wg_emit *e, ns_str *dst, ns_str name, ns_bool is_entry_or_abi) {
    if (!is_entry_or_abi && wg_is_reserved_target(name, e->target)) {
        wg_cstr(dst, "ns_u_");
    }
    wg_str(dst, name);
}

// ---------------------------------------------------------------------------
// Type emission
// ---------------------------------------------------------------------------
static void wg_emit_scalar(wg_emit *e, ns_str *dst, i32 tid) {
    wg_mod *m = e->m;
    if (tid == m->t_void) { wg_cstr(dst, "void"); return; }
    if (tid == m->t_bool) { wg_cstr(dst, "bool"); return; }
    if (tid == m->t_f16)  { wg_cstr(dst, "half"); return; }
    if (tid == m->t_f32)  { wg_cstr(dst, "float"); return; }
    if (tid == m->t_i32)  { wg_cstr(dst, "int"); return; }
    if (tid == m->t_u32)  { wg_cstr(dst, (e->target == NS_SHADER_MSL || e->target == NS_SHADER_HLSL) ? "uint" : "uint"); return; }
    wg_cstr(dst, "float");
}

static void wg_emit_type_base(wg_emit *e, ns_str *dst, i32 tid) {
    wg_mod *m = e->m;
    if (tid <= 0 || tid >= (i32)ns_array_length(m->types)) { wg_cstr(dst, "float"); return; }
    wg_type *t = &m->types[tid];
    switch (t->kind) {
        case WTY_VOID: case WTY_BOOL: case WTY_I32: case WTY_U32: case WTY_F32: case WTY_F16:
            wg_emit_scalar(e, dst, tid);
            return;
        case WTY_ATOMIC:
            if (e->target == NS_SHADER_MSL) {
                wg_cstr(dst, t->elem == m->t_i32 ? "atomic_int" : "atomic_uint");
            } else {
                wg_emit_scalar(e, dst, t->elem);
            }
            return;
        case WTY_VEC: {
            if (e->target == NS_SHADER_GLSL_VULKAN) {
                if (t->elem == m->t_bool) wg_cstr(dst, "bvec");
                else if (t->elem == m->t_i32) wg_cstr(dst, "ivec");
                else if (t->elem == m->t_u32) wg_cstr(dst, "uvec");
                else wg_cstr(dst, "vec");
                wg_i32(dst, t->dim);
            } else {
                wg_emit_scalar(e, dst, t->elem);
                wg_i32(dst, t->dim);
            }
            return;
        }
        case WTY_MAT: {
            if (e->target == NS_SHADER_GLSL_VULKAN) {
                wg_cstr(dst, "mat");
                wg_i32(dst, t->dim);
            } else {
                wg_cstr(dst, "float");
                wg_i32(dst, t->dim);
                wg_cstr(dst, "x");
                wg_i32(dst, t->rows);
            }
            return;
        }
        case WTY_STRUCT:
            wg_emit_ident(e, dst, t->name, wg_starts(t->name, "ns_"));
            return;
        case WTY_ARRAY:
            wg_emit_type_base(e, dst, t->elem);
            return;
        default:
            wg_cstr(dst, "float");
            return;
    }
}

static void wg_emit_var_decl(wg_emit *e, ns_str *dst, i32 tid, ns_str name, ns_bool is_abi) {
    wg_type *t = (tid > 0 && tid < (i32)ns_array_length(e->m->types)) ? &e->m->types[tid] : NULL;
    if (t && t->kind == WTY_ARRAY) {
        wg_emit_type_base(e, dst, t->elem);
        wg_cstr(dst, " ");
        wg_emit_ident(e, dst, name, is_abi);
        wg_cstr(dst, "[");
        if (t->count > 0) wg_i32(dst, t->count);
        wg_cstr(dst, "]");
    } else {
        wg_emit_type_base(e, dst, tid);
        wg_cstr(dst, " ");
        wg_emit_ident(e, dst, name, is_abi);
    }
}

// ---------------------------------------------------------------------------
// Global / resource classification helpers
// ---------------------------------------------------------------------------
static ns_bool wg_is_storage_global(wg_global *g) {
    return g->space == WG_AS_STORAGE;
}
static ns_bool wg_is_uniform_global(wg_global *g) {
    return g->space == WG_AS_UNIFORM;
}
static ns_bool wg_is_workgroup_global(wg_global *g) {
    return g->space == WG_AS_WORKGROUP;
}
static ns_bool wg_is_texture_global(wg_mod *m, wg_global *g) {
    if (g->type_id <= 0) return false;
    wg_type_kind k = m->types[g->type_id].kind;
    return k == WTY_TEX2D || k == WTY_TEX_ST2D;
}

static i32 wg_storage_slot_for(wg_global *g) {
    i32 idx = -1;
    if (wg_parse_u32_suffix(g->name, "ns_storage_buffer_", &idx)) return idx;
    if (g->has_binding && g->binding >= 7) return g->binding - 7;
    return g->has_binding ? g->binding : 0;
}

static wg_global *wg_expr_storage_global(wg_emit *e, i32 eid, i32 *out_idx_expr) {
    if (eid < 0) return NULL;
    wg_expr *ex = &e->m->exprs[eid];
    if (ex->kind == WEX_PAREN) return wg_expr_storage_global(e, ex->a, out_idx_expr);
    if (ex->kind != WEX_INDEX) return NULL;
    wg_expr *base = &e->m->exprs[ex->a];
    if (base->kind == WEX_IDENT) {
        i32 gi = wg_find_global(e->m, base->text);
        if (gi >= 0 && wg_is_storage_global(&e->m->globals[gi])) {
            if (out_idx_expr) *out_idx_expr = ex->b;
            return &e->m->globals[gi];
        }
    }
    return NULL;
}

static ns_bool wg_stmt_always_exits(wg_mod *m, i32 sid) {
    if (sid < 0) return false;
    wg_stmt *s = &m->stmts[sid];
    if (s->kind == WST_RETURN || s->kind == WST_BREAK || s->kind == WST_CONTINUE) return true;
    if (s->kind == WST_BLOCK) {
        i32 n = (i32)ns_array_length(s->stmts);
        if (n == 0) return false;
        return wg_stmt_always_exits(m, s->stmts[n - 1]);
    }
    return false;
}

static void wg_emit_global_param(wg_emit *e, ns_str *dst, wg_global *g, ns_bool with_attr) {
    wg_mod *m = e->m;
    wg_type *t = &m->types[g->type_id];
    if (e->target == NS_SHADER_MSL) {
        if (wg_is_uniform_global(g)) {
            wg_cstr(dst, "constant ");
            wg_emit_type_base(e, dst, g->type_id);
            wg_cstr(dst, "& ");
            wg_emit_ident(e, dst, g->name, wg_starts(g->name, "ns_"));
            if (with_attr) {
                i32 slot = (e->opts.ns_abi && wg_eq(g->name, "ns_root")) ? 0 : g->binding;
                wg_cstr(dst, " [[buffer("); wg_i32(dst, slot); wg_cstr(dst, ")]]");
            }
        } else if (wg_is_storage_global(g)) {
            i32 elem = (t->kind == WTY_ARRAY) ? t->elem : g->type_id;
            wg_cstr(dst, "device ");
            if (g->acc == WG_ACC_READ) wg_cstr(dst, "const ");
            wg_emit_type_base(e, dst, elem);
            wg_cstr(dst, "* ");
            wg_emit_ident(e, dst, g->name, wg_starts(g->name, "ns_"));
            if (with_attr) {
                i32 slot = e->opts.ns_abi ? (3 + wg_storage_slot_for(g)) : g->binding;
                wg_cstr(dst, " [[buffer("); wg_i32(dst, slot); wg_cstr(dst, ")]]");
            }
        } else if (wg_is_texture_global(m, g)) {
            ns_bool is_write = wg_eq(g->name, "ns_write_texture") || wg_eq(g->name, "ns_secondary_write_texture") ||
                               (t->kind == WTY_TEX_ST2D && t->acc == WG_ACC_WRITE);
            wg_cstr(dst, is_write ? "texture2d<float, access::write> " : "texture2d<float, access::read> ");
            wg_emit_ident(e, dst, g->name, wg_starts(g->name, "ns_"));
            if (with_attr) {
                i32 slot = g->binding;
                if (e->opts.ns_abi) {
                    if (wg_eq(g->name, "ns_read_texture")) slot = 0;
                    else if (wg_eq(g->name, "ns_write_texture")) slot = 1;
                    else if (wg_eq(g->name, "ns_secondary_write_texture")) slot = 15;
                }
                wg_cstr(dst, " [[texture("); wg_i32(dst, slot); wg_cstr(dst, ")]]");
            }
        } else if (wg_is_workgroup_global(g)) {
            i32 elem = (t->kind == WTY_ARRAY) ? t->elem : g->type_id;
            wg_cstr(dst, "threadgroup ");
            wg_emit_type_base(e, dst, elem);
            wg_cstr(dst, "* ");
            wg_emit_ident(e, dst, g->name, false);
        }
    }
}

// ---------------------------------------------------------------------------
// Expression emission
// ---------------------------------------------------------------------------
static ns_return_void wg_emit_expr(wg_emit *e, i32 eid, ns_str *dst);

static void wg_emit_hlsl_zero_init(wg_emit *e, ns_str *dst, i32 tid) {
    wg_type *t = &e->m->types[tid];
    if (t->kind == WTY_ARRAY && t->count > 0) {
        wg_cstr(dst, "{ ");
        for (i32 k = 0; k < t->count; ++k) {
            if (k > 0) wg_cstr(dst, ", ");
            wg_cstr(dst, "(");
            wg_emit_type_base(e, dst, t->elem);
            wg_cstr(dst, ")0");
        }
        wg_cstr(dst, " }");
    } else {
        wg_cstr(dst, "(");
        wg_emit_type_base(e, dst, tid);
        wg_cstr(dst, ")0");
    }
}

static ns_return_void wg_emit_hlsl_store(wg_emit *e, wg_global *g, i32 idx_expr, const ns_str *val_str) {
    wg_mod *m = e->m;
    wg_type *gt = &m->types[g->type_id];
    i32 elem = (gt->kind == WTY_ARRAY) ? gt->elem : g->type_id;
    ns_bool is_u32 = (elem == m->t_u32 || (m->types[elem].kind == WTY_ATOMIC && m->types[elem].elem == m->t_u32));
    wg_emit_ident(e, &e->out, g->name, wg_starts(g->name, "ns_"));
    wg_cstr(&e->out, ".Store((uint(");
    ns_return_void r = wg_emit_expr(e, idx_expr, &e->out);
    if (ns_return_is_error(r)) return r;
    wg_cstr(&e->out, ") * 4u), ");
    if (is_u32) {
        wg_cstr(&e->out, "uint(");
        wg_str(&e->out, *val_str);
        wg_cstr(&e->out, ")");
    } else {
        wg_cstr(&e->out, "asuint(");
        wg_str(&e->out, *val_str);
        wg_cstr(&e->out, ")");
    }
    wg_cstr(&e->out, ")");
    return ns_return_ok_void;
}

static ns_return_void wg_emit_bitcast(wg_emit *e, wg_expr *ex, ns_str *dst) {
    wg_mod *m = e->m;
    if (ns_array_length(ex->args) != 1) {
        return ns_wgsl_err_void(ex->loc, "wgsl: bitcast expects 1 argument.");
    }
    i32 dst_t = ex->call_type_id;
    i32 src_t = m->exprs[ex->args[0]].type_id;
    if (e->target == NS_SHADER_MSL) {
        wg_cstr(dst, "as_type<");
        wg_emit_type_base(e, dst, dst_t);
        wg_cstr(dst, ">(");
        ns_return_void r = wg_emit_expr(e, ex->args[0], dst);
        if (ns_return_is_error(r)) return r;
        wg_cstr(dst, ")");
        return ns_return_ok_void;
    }
    i32 ds = wg_scalar_of(m, dst_t);
    i32 ss = wg_scalar_of(m, src_t);
    if (e->target == NS_SHADER_GLSL_VULKAN) {
        const char *fn = NULL;
        if (ds == m->t_f32 && ss == m->t_u32) fn = "uintBitsToFloat";
        else if (ds == m->t_f32 && ss == m->t_i32) fn = "intBitsToFloat";
        else if (ds == m->t_u32 && ss == m->t_f32) fn = "floatBitsToUint";
        else if (ds == m->t_i32 && ss == m->t_f32) fn = "floatBitsToInt";
        else if (ds == m->t_f32 && ss != m->t_f32) fn = "uintBitsToFloat";
        if (fn) {
            wg_cstr(dst, fn);
            wg_cstr(dst, "(");
        } else {
            wg_emit_type_base(e, dst, dst_t);
            wg_cstr(dst, "(");
        }
        ns_return_void r = wg_emit_expr(e, ex->args[0], dst);
        if (ns_return_is_error(r)) return r;
        wg_cstr(dst, ")");
        return ns_return_ok_void;
    }
    // HLSL
    const char *fn = (ds == m->t_f32) ? "asfloat" : (ds == m->t_u32) ? "asuint" : "asint";
    wg_cstr(dst, fn);
    wg_cstr(dst, "(");
    ns_return_void r = wg_emit_expr(e, ex->args[0], dst);
    if (ns_return_is_error(r)) return r;
    wg_cstr(dst, ")");
    return ns_return_ok_void;
}

static ns_return_void wg_emit_atomic(wg_emit *e, wg_expr *ex, ns_str *dst) {
    // Expects atomicOp(&buf[idx], val)
    i32 argc = (i32)ns_array_length(ex->args);
    if (argc < 1) return ns_wgsl_err_void(ex->loc, "wgsl: atomic op missing pointer argument.");
    i32 ptr_eid = ex->args[0];
    wg_expr *ptr = &e->m->exprs[ptr_eid];
    i32 target_eid = (ptr->kind == WEX_UNARY && ptr->op == WT_AMP) ? ptr->a : ptr_eid;

    const char *msl_fn = "atomic_fetch_add_explicit";
    const char *glsl_fn = "atomicAdd";
    const char *hlsl_fn = "InterlockedAdd";
    if (wg_eq(ex->text, "atomicSub"))      { msl_fn = "atomic_fetch_sub_explicit"; glsl_fn = "atomicAdd"; hlsl_fn = "InterlockedAdd"; }
    else if (wg_eq(ex->text, "atomicMin")) { msl_fn = "atomic_fetch_min_explicit"; glsl_fn = "atomicMin"; hlsl_fn = "InterlockedMin"; }
    else if (wg_eq(ex->text, "atomicMax")) { msl_fn = "atomic_fetch_max_explicit"; glsl_fn = "atomicMax"; hlsl_fn = "InterlockedMax"; }
    else if (wg_eq(ex->text, "atomicAnd")) { msl_fn = "atomic_fetch_and_explicit"; glsl_fn = "atomicAnd"; hlsl_fn = "InterlockedAnd"; }
    else if (wg_eq(ex->text, "atomicOr"))  { msl_fn = "atomic_fetch_or_explicit";  glsl_fn = "atomicOr";  hlsl_fn = "InterlockedOr"; }
    else if (wg_eq(ex->text, "atomicXor")) { msl_fn = "atomic_fetch_xor_explicit"; glsl_fn = "atomicXor"; hlsl_fn = "InterlockedXor"; }
    else if (wg_eq(ex->text, "atomicExchange")) { msl_fn = "atomic_exchange_explicit"; glsl_fn = "atomicExchange"; hlsl_fn = "InterlockedExchange"; }
    else if (!wg_eq(ex->text, "atomicAdd")) {
        return ns_wgsl_err_void(ex->loc, "wgsl: unsupported atomic op '%.*s'.", ex->text.len, ex->text.data);
    }

    if (e->target == NS_SHADER_MSL) {
        wg_cstr(dst, msl_fn);
        wg_cstr(dst, "(&(");
        ns_return_void r = wg_emit_expr(e, target_eid, dst);
        if (ns_return_is_error(r)) return r;
        wg_cstr(dst, "), ");
        if (argc >= 2) {
            r = wg_emit_expr(e, ex->args[1], dst);
            if (ns_return_is_error(r)) return r;
        } else {
            wg_cstr(dst, "0u");
        }
        wg_cstr(dst, ", memory_order_relaxed)");
        return ns_return_ok_void;
    }
    if (e->target == NS_SHADER_GLSL_VULKAN) {
        wg_cstr(dst, glsl_fn);
        wg_cstr(dst, "(");
        ns_return_void r = wg_emit_expr(e, target_eid, dst);
        if (ns_return_is_error(r)) return r;
        wg_cstr(dst, ", ");
        if (wg_eq(ex->text, "atomicSub")) wg_cstr(dst, "-(");
        if (argc >= 2) {
            r = wg_emit_expr(e, ex->args[1], dst);
            if (ns_return_is_error(r)) return r;
        } else {
            wg_cstr(dst, "0u");
        }
        if (wg_eq(ex->text, "atomicSub")) wg_cstr(dst, ")");
        wg_cstr(dst, ")");
        return ns_return_ok_void;
    }
    // HLSL: hoist Interlocked* into e->pre
    i32 idx_expr = -1;
    wg_global *g = wg_expr_storage_global(e, target_eid, &idx_expr);
    if (!g) return ns_wgsl_err_void(ex->loc, "wgsl: HLSL atomic target must be a storage buffer element.");
    i32 tid = e->tmp_id++;
    wg_pad(&e->pre, e->indent);
    wg_cstr(&e->pre, "uint _ns_a");
    wg_i32(&e->pre, tid);
    wg_cstr(&e->pre, ";\n");
    wg_pad(&e->pre, e->indent);
    wg_emit_ident(e, &e->pre, g->name, wg_starts(g->name, "ns_"));
    wg_cstr(&e->pre, ".");
    wg_cstr(&e->pre, hlsl_fn);
    wg_cstr(&e->pre, "((uint(");
    ns_return_void r = wg_emit_expr(e, idx_expr, &e->pre);
    if (ns_return_is_error(r)) return r;
    wg_cstr(&e->pre, ") * 4u), ");
    if (wg_eq(ex->text, "atomicSub")) wg_cstr(&e->pre, "uint(-int(");
    else wg_cstr(&e->pre, "uint(");
    if (argc >= 2) {
        r = wg_emit_expr(e, ex->args[1], &e->pre);
        if (ns_return_is_error(r)) return r;
    } else {
        wg_cstr(&e->pre, "0u");
    }
    wg_cstr(&e->pre, wg_eq(ex->text, "atomicSub") ? "))" : ")");
    wg_cstr(&e->pre, ", _ns_a");
    wg_i32(&e->pre, tid);
    wg_cstr(&e->pre, ");\n");

    wg_cstr(dst, "_ns_a");
    wg_i32(dst, tid);
    return ns_return_ok_void;
}

static ns_return_void wg_emit_expr(wg_emit *e, i32 eid, ns_str *dst) {
    wg_mod *m = e->m;
    wg_expr *ex = &m->exprs[eid];

    switch (ex->kind) {
        case WEX_INT:
        case WEX_FLOAT:
        case WEX_BOOL:
            wg_str(dst, ex->text);
            return ns_return_ok_void;

        case WEX_IDENT:
            wg_emit_ident(e, dst, ex->text, wg_starts(ex->text, "ns_"));
            return ns_return_ok_void;

        case WEX_PAREN: {
            wg_cstr(dst, "(");
            ns_return_void r = wg_emit_expr(e, ex->a, dst);
            if (ns_return_is_error(r)) return r;
            wg_cstr(dst, ")");
            return ns_return_ok_void;
        }

        case WEX_UNARY: {
            const char *op = "-";
            if (ex->op == WT_BANG) op = "!";
            else if (ex->op == WT_TILDE) op = "~";
            else if (ex->op == WT_AMP) op = "&";
            else if (ex->op == WT_STAR) op = "*";
            wg_cstr(dst, op);
            return wg_emit_expr(e, ex->a, dst);
        }

        case WEX_BINARY: {
            const char *op = "+";
            switch (ex->op) {
                case WT_PLUS: op = " + "; break;
                case WT_MINUS: op = " - "; break;
                case WT_STAR: op = " * "; break;
                case WT_SLASH: op = " / "; break;
                case WT_PERCENT: op = " % "; break;
                case WT_AMP: op = " & "; break;
                case WT_PIPE: op = " | "; break;
                case WT_CARET: op = " ^ "; break;
                case WT_SHL: op = " << "; break;
                case WT_SHR: op = " >> "; break;
                case WT_LT: op = " < "; break;
                case WT_GT: op = " > "; break;
                case WT_LTE: op = " <= "; break;
                case WT_GTE: op = " >= "; break;
                case WT_EQEQ: op = " == "; break;
                case WT_NEQ: op = " != "; break;
                case WT_AND: op = " && "; break;
                case WT_OR: op = " || "; break;
                default: break;
            }
            wg_cstr(dst, "(");
            ns_return_void r = wg_emit_expr(e, ex->a, dst);
            if (ns_return_is_error(r)) return r;
            wg_cstr(dst, op);
            r = wg_emit_expr(e, ex->b, dst);
            if (ns_return_is_error(r)) return r;
            wg_cstr(dst, ")");
            return ns_return_ok_void;
        }

        case WEX_INDEX: {
            if (e->target == NS_SHADER_HLSL) {
                i32 idx_e = -1;
                wg_global *g = wg_expr_storage_global(e, eid, &idx_e);
                if (g) {
                    wg_type *gt = &m->types[g->type_id];
                    i32 elem = (gt->kind == WTY_ARRAY) ? gt->elem : g->type_id;
                    ns_bool is_f32 = (elem == m->t_f32);
                    ns_bool is_i32 = (elem == m->t_i32 || (m->types[elem].kind == WTY_ATOMIC && m->types[elem].elem == m->t_i32));
                    if (is_f32) wg_cstr(dst, "asfloat(");
                    else if (is_i32) wg_cstr(dst, "asint(");
                    wg_emit_ident(e, dst, g->name, wg_starts(g->name, "ns_"));
                    wg_cstr(dst, ".Load((uint(");
                    ns_return_void r = wg_emit_expr(e, idx_e, dst);
                    if (ns_return_is_error(r)) return r;
                    wg_cstr(dst, ") * 4u))");
                    if (is_f32 || is_i32) wg_cstr(dst, ")");
                    return ns_return_ok_void;
                }
            }
            ns_return_void r = wg_emit_expr(e, ex->a, dst);
            if (ns_return_is_error(r)) return r;
            wg_cstr(dst, "[");
            r = wg_emit_expr(e, ex->b, dst);
            if (ns_return_is_error(r)) return r;
            wg_cstr(dst, "]");
            return ns_return_ok_void;
        }

        case WEX_MEMBER: {
            ns_return_void r = wg_emit_expr(e, ex->a, dst);
            if (ns_return_is_error(r)) return r;
            wg_cstr(dst, ".");
            wg_type *bt = &m->types[m->exprs[ex->a].type_id];
            wg_emit_ident(e, dst, ex->text, bt->kind == WTY_VEC);
            return ns_return_ok_void;
        }

        case WEX_CALL: {
            i32 argc = (i32)ns_array_length(ex->args);
            if (ex->is_bitcast) return wg_emit_bitcast(e, ex, dst);
            if (ex->call_type_id >= 0) {
                wg_type *ct = &m->types[ex->call_type_id];
                // HLSL single-scalar vector splat: ((float2)(x))
                if (e->target == NS_SHADER_HLSL && ct->kind == WTY_VEC && argc == 1) {
                    i32 at = m->exprs[ex->args[0]].type_id;
                    if (at > 0 && m->types[at].kind != WTY_VEC) {
                        wg_cstr(dst, "((");
                        wg_emit_type_base(e, dst, ex->call_type_id);
                        wg_cstr(dst, ")(");
                        ns_return_void r = wg_emit_expr(e, ex->args[0], dst);
                        if (ns_return_is_error(r)) return r;
                        wg_cstr(dst, "))");
                        return ns_return_ok_void;
                    }
                }
                wg_emit_type_base(e, dst, ex->call_type_id);
                wg_cstr(dst, "(");
                for (i32 i = 0; i < argc; ++i) {
                    if (i > 0) wg_cstr(dst, ", ");
                    ns_return_void r = wg_emit_expr(e, ex->args[i], dst);
                    if (ns_return_is_error(r)) return r;
                }
                wg_cstr(dst, ")");
                return ns_return_ok_void;
            }

            // Builtins
            if (wg_eq(ex->text, "select") && argc == 3) {
                i32 ct = m->exprs[ex->args[2]].type_id;
                ns_bool is_vec_cond = (ct > 0 && m->types[ct].kind == WTY_VEC);
                if (e->target == NS_SHADER_MSL && is_vec_cond) {
                    wg_cstr(dst, "select(");
                    ns_return_void r = wg_emit_expr(e, ex->args[0], dst);
                    if (ns_return_is_error(r)) return r;
                    wg_cstr(dst, ", ");
                    r = wg_emit_expr(e, ex->args[1], dst);
                    if (ns_return_is_error(r)) return r;
                    wg_cstr(dst, ", ");
                    r = wg_emit_expr(e, ex->args[2], dst);
                    if (ns_return_is_error(r)) return r;
                    wg_cstr(dst, ")");
                    return ns_return_ok_void;
                }
                if (e->target == NS_SHADER_GLSL_VULKAN && is_vec_cond) {
                    wg_cstr(dst, "mix(");
                    ns_return_void r = wg_emit_expr(e, ex->args[0], dst);
                    if (ns_return_is_error(r)) return r;
                    wg_cstr(dst, ", ");
                    r = wg_emit_expr(e, ex->args[1], dst);
                    if (ns_return_is_error(r)) return r;
                    wg_cstr(dst, ", ");
                    r = wg_emit_expr(e, ex->args[2], dst);
                    if (ns_return_is_error(r)) return r;
                    wg_cstr(dst, ")");
                    return ns_return_ok_void;
                }
                // WGSL select(false_val, true_val, cond) -> cond ? true_val : false_val
                wg_cstr(dst, "((");
                ns_return_void r = wg_emit_expr(e, ex->args[2], dst);
                if (ns_return_is_error(r)) return r;
                wg_cstr(dst, ") ? (");
                r = wg_emit_expr(e, ex->args[1], dst);
                if (ns_return_is_error(r)) return r;
                wg_cstr(dst, ") : (");
                r = wg_emit_expr(e, ex->args[0], dst);
                if (ns_return_is_error(r)) return r;
                wg_cstr(dst, "))");
                return ns_return_ok_void;
            }
            if (wg_eq(ex->text, "textureDimensions") && argc >= 1) {
                if (e->target == NS_SHADER_MSL) {
                    wg_cstr(dst, "uint2(");
                    ns_return_void r = wg_emit_expr(e, ex->args[0], dst);
                    if (ns_return_is_error(r)) return r;
                    wg_cstr(dst, ".get_width(), ");
                    r = wg_emit_expr(e, ex->args[0], dst);
                    if (ns_return_is_error(r)) return r;
                    wg_cstr(dst, ".get_height())");
                    return ns_return_ok_void;
                }
                if (e->target == NS_SHADER_GLSL_VULKAN) {
                    wg_cstr(dst, "uvec2(imageSize(");
                    ns_return_void r = wg_emit_expr(e, ex->args[0], dst);
                    if (ns_return_is_error(r)) return r;
                    wg_cstr(dst, "))");
                    return ns_return_ok_void;
                }
                e->uses_tex_dims = true;
                wg_cstr(dst, "ns_wgsl_tex_dims_2d(");
                ns_return_void r = wg_emit_expr(e, ex->args[0], dst);
                if (ns_return_is_error(r)) return r;
                wg_cstr(dst, ")");
                return ns_return_ok_void;
            }
            if (wg_eq(ex->text, "textureLoad") && argc >= 2) {
                if (e->target == NS_SHADER_MSL) {
                    ns_return_void r = wg_emit_expr(e, ex->args[0], dst);
                    if (ns_return_is_error(r)) return r;
                    wg_cstr(dst, ".read(uint2(");
                    r = wg_emit_expr(e, ex->args[1], dst);
                    if (ns_return_is_error(r)) return r;
                    wg_cstr(dst, "), uint(");
                    if (argc >= 3) r = wg_emit_expr(e, ex->args[2], dst);
                    else wg_cstr(dst, "0");
                    if (ns_return_is_error(r)) return r;
                    wg_cstr(dst, "))");
                    return ns_return_ok_void;
                }
                if (e->target == NS_SHADER_GLSL_VULKAN) {
                    wg_cstr(dst, "imageLoad(");
                    ns_return_void r = wg_emit_expr(e, ex->args[0], dst);
                    if (ns_return_is_error(r)) return r;
                    wg_cstr(dst, ", ivec2(");
                    r = wg_emit_expr(e, ex->args[1], dst);
                    if (ns_return_is_error(r)) return r;
                    wg_cstr(dst, "))");
                    return ns_return_ok_void;
                }
                ns_return_void r = wg_emit_expr(e, ex->args[0], dst);
                if (ns_return_is_error(r)) return r;
                wg_cstr(dst, ".Load(int3(int2(");
                r = wg_emit_expr(e, ex->args[1], dst);
                if (ns_return_is_error(r)) return r;
                wg_cstr(dst, "), int(");
                if (argc >= 3) r = wg_emit_expr(e, ex->args[2], dst);
                else wg_cstr(dst, "0");
                if (ns_return_is_error(r)) return r;
                wg_cstr(dst, ")))");
                return ns_return_ok_void;
            }
            if (wg_eq(ex->text, "workgroupBarrier")) {
                if (e->target == NS_SHADER_MSL) wg_cstr(dst, "threadgroup_barrier(mem_flags::mem_threadgroup)");
                else if (e->target == NS_SHADER_GLSL_VULKAN) wg_cstr(dst, "memoryBarrierShared(); barrier()");
                else wg_cstr(dst, "GroupMemoryBarrierWithGroupSync()");
                return ns_return_ok_void;
            }
            if (wg_eq(ex->text, "storageBarrier")) {
                if (e->target == NS_SHADER_MSL) wg_cstr(dst, "threadgroup_barrier(mem_flags::mem_device)");
                else if (e->target == NS_SHADER_GLSL_VULKAN) wg_cstr(dst, "memoryBarrierBuffer(); barrier()");
                else wg_cstr(dst, "DeviceMemoryBarrierWithGroupSync()");
                return ns_return_ok_void;
            }
            if (wg_starts(ex->text, "atomic")) return wg_emit_atomic(e, ex, dst);
            if (wg_eq(ex->text, "saturate") && argc == 1 && e->target == NS_SHADER_GLSL_VULKAN) {
                wg_cstr(dst, "clamp(");
                ns_return_void r = wg_emit_expr(e, ex->args[0], dst);
                if (ns_return_is_error(r)) return r;
                wg_cstr(dst, ", 0.0, 1.0)");
                return ns_return_ok_void;
            }

            // Function name mapping for math builtins
            i32 fi = wg_find_fn(m, ex->text);
            if (fi < 0) {
                const char *mapped = NULL;
                if (e->target == NS_SHADER_HLSL) {
                    if (wg_eq(ex->text, "mix")) mapped = "lerp";
                    else if (wg_eq(ex->text, "fract")) mapped = "frac";
                    else if (wg_eq(ex->text, "inverseSqrt")) mapped = "rsqrt";
                } else if (e->target == NS_SHADER_MSL) {
                    if (wg_eq(ex->text, "inverseSqrt")) mapped = "rsqrt";
                } else if (e->target == NS_SHADER_GLSL_VULKAN) {
                    if (wg_eq(ex->text, "inverseSqrt")) mapped = "inversesqrt";
                }
                if (mapped) wg_cstr(dst, mapped);
                else wg_str(dst, ex->text);
            } else {
                wg_emit_ident(e, dst, ex->text, false);
            }
            wg_cstr(dst, "(");
            for (i32 i = 0; i < argc; ++i) {
                if (i > 0) wg_cstr(dst, ", ");
                ns_return_void r = wg_emit_expr(e, ex->args[i], dst);
                if (ns_return_is_error(r)) return r;
            }
            if (fi >= 0 && e->target == NS_SHADER_MSL) {
                wg_fn *callee = &m->fns[fi];
                for (i32 gi = 0; gi < (i32)ns_array_length(callee->used_globals); ++gi) {
                    if (argc > 0 || gi > 0) wg_cstr(dst, ", ");
                    wg_global *g = &m->globals[callee->used_globals[gi]];
                    wg_emit_ident(e, dst, g->name, wg_starts(g->name, "ns_"));
                }
            }
            wg_cstr(dst, ")");
            return ns_return_ok_void;
        }
    }
    return ns_return_ok_void;
}

// ---------------------------------------------------------------------------
// Statement emission
// ---------------------------------------------------------------------------
static void wg_flush_pre(wg_emit *e) {
    if (e->pre.len > 0) {
        wg_str(&e->out, e->pre);
        if (e->pre.data) ns_array_header(e->pre.data)->len = 0;
        e->pre.len = 0;
    }
}

static const char *wg_bin_op_str(wg_tok_kind op) {
    switch (op) {
        case WT_PLUS: return " + ";
        case WT_MINUS: return " - ";
        case WT_STAR: return " * ";
        case WT_SLASH: return " / ";
        case WT_PERCENT: return " % ";
        case WT_AMP: return " & ";
        case WT_PIPE: return " | ";
        case WT_CARET: return " ^ ";
        case WT_SHL: return " << ";
        case WT_SHR: return " >> ";
        case WT_LT: return " < ";
        case WT_GT: return " > ";
        case WT_LTE: return " <= ";
        case WT_GTE: return " >= ";
        case WT_EQEQ: return " == ";
        case WT_NEQ: return " != ";
        case WT_AND: return " && ";
        case WT_OR: return " || ";
        default: return " + ";
    }
}

static ns_return_void wg_emit_cond_expr(wg_emit *e, i32 eid, ns_str *dst) {
    while (eid >= 0 && e->m->exprs[eid].kind == WEX_PAREN) {
        eid = e->m->exprs[eid].a;
    }
    if (eid >= 0 && e->m->exprs[eid].kind == WEX_BINARY) {
        wg_expr *ex = &e->m->exprs[eid];
        ns_return_void r = wg_emit_expr(e, ex->a, dst);
        if (ns_return_is_error(r)) return r;
        wg_cstr(dst, wg_bin_op_str(ex->op));
        return wg_emit_expr(e, ex->b, dst);
    }
    return wg_emit_expr(e, eid, dst);
}

static ns_return_void wg_emit_simple_stmt_inline(wg_emit *e, i32 sid, ns_str *dst) {
    if (sid < 0) return ns_return_ok_void;
    wg_stmt *s = &e->m->stmts[sid];
    if (s->kind == WST_VAR) {
        wg_emit_var_decl(e, dst, s->type_id, s->name, false);
        if (s->expr >= 0) {
            wg_cstr(dst, " = ");
            return wg_emit_expr(e, s->expr, dst);
        }
        return ns_return_ok_void;
    }
    if (s->kind == WST_ASSIGN) {
        const char *op = " = ";
        switch (s->op) {
            case WT_PLUSEQ: op = " += "; break;
            case WT_MINUSEQ: op = " -= "; break;
            case WT_STAREQ: op = " *= "; break;
            case WT_SLASHEQ: op = " /= "; break;
            case WT_PERCENTEQ: op = " %= "; break;
            case WT_AMPEQ: op = " &= "; break;
            case WT_PIPEEQ: op = " |= "; break;
            case WT_CARETEQ: op = " ^= "; break;
            case WT_SHLEQ: op = " <<= "; break;
            case WT_SHREQ: op = " >>= "; break;
            default: break;
        }
        ns_return_void r = wg_emit_expr(e, s->lhs, dst);
        if (ns_return_is_error(r)) return r;
        wg_cstr(dst, op);
        return wg_emit_expr(e, s->rhs, dst);
    }
    if (s->kind == WST_INCDEC) {
        ns_return_void r = wg_emit_expr(e, s->lhs, dst);
        if (ns_return_is_error(r)) return r;
        wg_cstr(dst, s->op == WT_PLUSPLUS ? "++" : "--");
        return ns_return_ok_void;
    }
    if (s->kind == WST_EXPR) return wg_emit_expr(e, s->expr, dst);
    return ns_return_ok_void;
}

static ns_return_void wg_emit_stmt(wg_emit *e, i32 sid) {
    if (sid < 0) return ns_return_ok_void;
    wg_mod *m = e->m;
    wg_stmt *s = &m->stmts[sid];

    switch (s->kind) {
        case WST_EMPTY: return ns_return_ok_void;

        case WST_BLOCK: {
            wg_pad(&e->out, e->indent);
            wg_cstr(&e->out, "{\n");
            e->indent++;
            for (i32 i = 0; i < (i32)ns_array_length(s->stmts); ++i) {
                ns_return_void r = wg_emit_stmt(e, s->stmts[i]);
                if (ns_return_is_error(r)) return r;
            }
            e->indent--;
            wg_pad(&e->out, e->indent);
            wg_cstr(&e->out, "}\n");
            return ns_return_ok_void;
        }

        case WST_VAR: {
            ns_str line = {.dynamic = true};
            wg_emit_var_decl(e, &line, s->type_id, s->name, false);
            if (s->expr >= 0) {
                wg_cstr(&line, " = ");
                ns_return_void r = wg_emit_expr(e, s->expr, &line);
                if (ns_return_is_error(r)) { ns_array_free(line.data); return r; }
            } else {
                wg_type *vt = (s->type_id > 0) ? &m->types[s->type_id] : NULL;
                if (e->target == NS_SHADER_MSL && vt && vt->kind == WTY_ARRAY) {
                    wg_cstr(&line, " = {}");
                } else if (e->target == NS_SHADER_HLSL && s->type_id > 0) {
                    wg_cstr(&line, " = ");
                    wg_emit_hlsl_zero_init(e, &line, s->type_id);
                }
            }
            wg_flush_pre(e);
            wg_pad(&e->out, e->indent);
            wg_str(&e->out, line);
            wg_cstr(&e->out, ";\n");
            ns_array_free(line.data);
            return ns_return_ok_void;
        }

        case WST_ASSIGN: {
            if (e->target == NS_SHADER_HLSL) {
                i32 idx_e = -1;
                wg_global *g = wg_expr_storage_global(e, s->lhs, &idx_e);
                if (g) {
                    ns_str rhs = {.dynamic = true};
                    if (s->op == WT_EQ) {
                        ns_return_void r = wg_emit_expr(e, s->rhs, &rhs);
                        if (ns_return_is_error(r)) { ns_array_free(rhs.data); return r; }
                    } else {
                        ns_return_void r = wg_emit_expr(e, s->lhs, &rhs);
                        if (ns_return_is_error(r)) { ns_array_free(rhs.data); return r; }
                        const char *bop = " + ";
                        switch (s->op) {
                            case WT_MINUSEQ: bop = " - "; break;
                            case WT_STAREQ: bop = " * "; break;
                            case WT_SLASHEQ: bop = " / "; break;
                            case WT_PERCENTEQ: bop = " % "; break;
                            case WT_AMPEQ: bop = " & "; break;
                            case WT_PIPEEQ: bop = " | "; break;
                            case WT_CARETEQ: bop = " ^ "; break;
                            case WT_SHLEQ: bop = " << "; break;
                            case WT_SHREQ: bop = " >> "; break;
                            default: break;
                        }
                        wg_cstr(&rhs, bop);
                        wg_cstr(&rhs, "(");
                        r = wg_emit_expr(e, s->rhs, &rhs);
                        if (ns_return_is_error(r)) { ns_array_free(rhs.data); return r; }
                        wg_cstr(&rhs, ")");
                    }
                    wg_flush_pre(e);
                    wg_pad(&e->out, e->indent);
                    ns_return_void r = wg_emit_hlsl_store(e, g, idx_e, &rhs);
                    ns_array_free(rhs.data);
                    if (ns_return_is_error(r)) return r;
                    wg_cstr(&e->out, ";\n");
                    return ns_return_ok_void;
                }
            }
            ns_str line = {.dynamic = true};
            ns_return_void r = wg_emit_simple_stmt_inline(e, sid, &line);
            if (ns_return_is_error(r)) { ns_array_free(line.data); return r; }
            wg_flush_pre(e);
            wg_pad(&e->out, e->indent);
            wg_str(&e->out, line);
            wg_cstr(&e->out, ";\n");
            ns_array_free(line.data);
            return ns_return_ok_void;
        }

        case WST_INCDEC:
        case WST_EXPR: {
            ns_str line = {.dynamic = true};
            ns_return_void r = wg_emit_simple_stmt_inline(e, sid, &line);
            if (ns_return_is_error(r)) { ns_array_free(line.data); return r; }
            wg_flush_pre(e);
            wg_pad(&e->out, e->indent);
            wg_str(&e->out, line);
            wg_cstr(&e->out, ";\n");
            ns_array_free(line.data);
            return ns_return_ok_void;
        }

        case WST_IF: {
            ns_str cond = {.dynamic = true};
            ns_return_void r = wg_emit_cond_expr(e, s->expr, &cond);
            if (ns_return_is_error(r)) { ns_array_free(cond.data); return r; }
            wg_flush_pre(e);
            wg_pad(&e->out, e->indent);
            wg_cstr(&e->out, "if (");
            wg_str(&e->out, cond);
            wg_cstr(&e->out, ") {\n");
            ns_array_free(cond.data);
            e->indent++;
            wg_stmt *th = &m->stmts[s->then_stmt];
            for (i32 i = 0; i < (i32)ns_array_length(th->stmts); ++i) {
                r = wg_emit_stmt(e, th->stmts[i]);
                if (ns_return_is_error(r)) return r;
            }
            e->indent--;
            wg_pad(&e->out, e->indent);
            wg_cstr(&e->out, "}");
            if (s->else_stmt >= 0) {
                wg_cstr(&e->out, " else ");
                wg_stmt *el = &m->stmts[s->else_stmt];
                if (el->kind == WST_IF) {
                    wg_cstr(&e->out, "{\n");
                    e->indent++;
                    r = wg_emit_stmt(e, s->else_stmt);
                    if (ns_return_is_error(r)) return r;
                    e->indent--;
                    wg_pad(&e->out, e->indent);
                    wg_cstr(&e->out, "}\n");
                } else {
                    wg_cstr(&e->out, "{\n");
                    e->indent++;
                    for (i32 i = 0; i < (i32)ns_array_length(el->stmts); ++i) {
                        r = wg_emit_stmt(e, el->stmts[i]);
                        if (ns_return_is_error(r)) return r;
                    }
                    e->indent--;
                    wg_pad(&e->out, e->indent);
                    wg_cstr(&e->out, "}\n");
                }
            } else {
                wg_cstr(&e->out, "\n");
            }
            return ns_return_ok_void;
        }

        case WST_FOR: {
            ns_str head = {.dynamic = true};
            wg_cstr(&head, "for (");
            if (s->init_stmt >= 0) {
                ns_return_void r = wg_emit_simple_stmt_inline(e, s->init_stmt, &head);
                if (ns_return_is_error(r)) { ns_array_free(head.data); return r; }
            }
            wg_cstr(&head, "; ");
            if (s->expr >= 0) {
                ns_return_void r = wg_emit_expr(e, s->expr, &head);
                if (ns_return_is_error(r)) { ns_array_free(head.data); return r; }
            }
            wg_cstr(&head, "; ");
            if (s->update_stmt >= 0) {
                ns_return_void r = wg_emit_simple_stmt_inline(e, s->update_stmt, &head);
                if (ns_return_is_error(r)) { ns_array_free(head.data); return r; }
            }
            wg_cstr(&head, ") {\n");
            wg_flush_pre(e);
            wg_pad(&e->out, e->indent);
            wg_str(&e->out, head);
            ns_array_free(head.data);
            e->indent++;
            wg_stmt *body = &m->stmts[s->then_stmt];
            for (i32 i = 0; i < (i32)ns_array_length(body->stmts); ++i) {
                ns_return_void r = wg_emit_stmt(e, body->stmts[i]);
                if (ns_return_is_error(r)) return r;
            }
            e->indent--;
            wg_pad(&e->out, e->indent);
            wg_cstr(&e->out, "}\n");
            return ns_return_ok_void;
        }

        case WST_WHILE: {
            ns_str cond = {.dynamic = true};
            ns_return_void r = wg_emit_cond_expr(e, s->expr, &cond);
            if (ns_return_is_error(r)) { ns_array_free(cond.data); return r; }
            wg_flush_pre(e);
            wg_pad(&e->out, e->indent);
            wg_cstr(&e->out, "while (");
            wg_str(&e->out, cond);
            wg_cstr(&e->out, ") {\n");
            ns_array_free(cond.data);
            e->indent++;
            wg_stmt *body = &m->stmts[s->then_stmt];
            for (i32 i = 0; i < (i32)ns_array_length(body->stmts); ++i) {
                r = wg_emit_stmt(e, body->stmts[i]);
                if (ns_return_is_error(r)) return r;
            }
            e->indent--;
            wg_pad(&e->out, e->indent);
            wg_cstr(&e->out, "}\n");
            return ns_return_ok_void;
        }

        case WST_LOOP: {
            wg_pad(&e->out, e->indent);
            wg_cstr(&e->out, "while (true) {\n");
            e->indent++;
            wg_stmt *body = &m->stmts[s->then_stmt];
            for (i32 i = 0; i < (i32)ns_array_length(body->stmts); ++i) {
                ns_return_void r = wg_emit_stmt(e, body->stmts[i]);
                if (ns_return_is_error(r)) return r;
            }
            e->indent--;
            wg_pad(&e->out, e->indent);
            wg_cstr(&e->out, "}\n");
            return ns_return_ok_void;
        }

        case WST_SWITCH: {
            ns_str cond = {.dynamic = true};
            ns_return_void r = wg_emit_cond_expr(e, s->expr, &cond);
            if (ns_return_is_error(r)) { ns_array_free(cond.data); return r; }
            wg_flush_pre(e);
            wg_pad(&e->out, e->indent);
            wg_cstr(&e->out, "switch (");
            wg_str(&e->out, cond);
            wg_cstr(&e->out, ") {\n");
            ns_array_free(cond.data);
            e->indent++;
            for (i32 ci = 0; ci < (i32)ns_array_length(s->cases); ++ci) {
                wg_switch_case *sc = &s->cases[ci];
                for (i32 si = 0; si < (i32)ns_array_length(sc->selectors); ++si) {
                    wg_pad(&e->out, e->indent);
                    wg_cstr(&e->out, "case ");
                    r = wg_emit_expr(e, sc->selectors[si], &e->out);
                    if (ns_return_is_error(r)) return r;
                    wg_cstr(&e->out, ":\n");
                }
                if (sc->is_default) {
                    wg_pad(&e->out, e->indent);
                    wg_cstr(&e->out, "default:\n");
                }
                wg_pad(&e->out, e->indent);
                wg_cstr(&e->out, "{\n");
                e->indent++;
                wg_stmt *cb = &m->stmts[sc->body];
                for (i32 bi = 0; bi < (i32)ns_array_length(cb->stmts); ++bi) {
                    r = wg_emit_stmt(e, cb->stmts[bi]);
                    if (ns_return_is_error(r)) return r;
                }
                if (!wg_stmt_always_exits(m, sc->body)) {
                    wg_pad(&e->out, e->indent);
                    wg_cstr(&e->out, "break;\n");
                }
                e->indent--;
                wg_pad(&e->out, e->indent);
                wg_cstr(&e->out, "}\n");
            }
            e->indent--;
            wg_pad(&e->out, e->indent);
            wg_cstr(&e->out, "}\n");
            return ns_return_ok_void;
        }

        case WST_BREAK:
            wg_pad(&e->out, e->indent); wg_cstr(&e->out, "break;\n"); return ns_return_ok_void;
        case WST_CONTINUE:
            wg_pad(&e->out, e->indent); wg_cstr(&e->out, "continue;\n"); return ns_return_ok_void;
        case WST_RETURN: {
            if (s->expr < 0) {
                wg_pad(&e->out, e->indent); wg_cstr(&e->out, "return;\n"); return ns_return_ok_void;
            }
            ns_str val = {.dynamic = true};
            ns_return_void r = wg_emit_expr(e, s->expr, &val);
            if (ns_return_is_error(r)) { ns_array_free(val.data); return r; }
            wg_flush_pre(e);
            wg_pad(&e->out, e->indent);
            wg_cstr(&e->out, "return ");
            wg_str(&e->out, val);
            wg_cstr(&e->out, ";\n");
            ns_array_free(val.data);
            return ns_return_ok_void;
        }
    }
    return ns_return_ok_void;
}

// ---------------------------------------------------------------------------
// Module emission
// ---------------------------------------------------------------------------
static ns_bool wg_entry_uses_local_work(wg_mod *m, wg_fn *entry) {
    for (i32 i = 0; i < (i32)ns_array_length(entry->params); ++i) {
        if (entry->params[i].builtin == WBI_LOCAL_INVOCATION_ID ||
            entry->params[i].builtin == WBI_LOCAL_INVOCATION_INDEX) {
            return true;
        }
    }
    for (i32 i = 0; i < (i32)ns_array_length(entry->used_globals); ++i) {
        if (wg_is_workgroup_global(&m->globals[entry->used_globals[i]])) return true;
    }
    return false;
}

static ns_return_void wg_emit_module(wg_emit *e, i32 *order, i32 order_len) {
    wg_mod *m = e->m;
    wg_fn *entry = e->entry;

    i32 wg_x = e->opts.workgroup_x > 0 ? e->opts.workgroup_x : entry->wg_x;
    i32 wg_y = e->opts.workgroup_y > 0 ? e->opts.workgroup_y : entry->wg_y;
    i32 wg_z = e->opts.workgroup_z > 0 ? e->opts.workgroup_z : entry->wg_z;
    e->uses_local_work = wg_entry_uses_local_work(m, entry);

    if (e->target == NS_SHADER_GLSL_VULKAN && e->opts.ns_abi &&
        e->opts.workgroup_x == 0 && !e->uses_local_work) {
        if (wg_z > 1) { wg_x = 8; wg_y = 8; wg_z = 1; }
        else if (wg_x > 8 && wg_y == 1) { wg_x = 8; }
    }

    wg_cstr(&e->out, "// generated by ns_wgsl (");
    wg_str(&e->out, ns_shader_target_name(e->target));
    wg_cstr(&e->out, ")\n");

    if (e->target == NS_SHADER_MSL) {
        wg_cstr(&e->out, "#include <metal_stdlib>\nusing namespace metal;\n");
        if (wg_x == NS_WORKGROUP_X && wg_y == NS_WORKGROUP_Y && wg_z == NS_WORKGROUP_Z && e->uses_local_work) {
            wg_cstr(&e->out, NS_WORKGROUP_METAL_MARKER "\n");
        }
        wg_cstr(&e->out, "\n");
    } else if (e->target == NS_SHADER_GLSL_VULKAN) {
        wg_cstr(&e->out, "#version 450\nlayout(local_size_x = ");
        wg_i32(&e->out, wg_x);
        wg_cstr(&e->out, ", local_size_y = ");
        wg_i32(&e->out, wg_y);
        wg_cstr(&e->out, ", local_size_z = ");
        wg_i32(&e->out, wg_z);
        wg_cstr(&e->out, ") in;\n\n");
    }

    // Struct definitions
    for (i32 si = 0; si < (i32)ns_array_length(m->structs); ++si) {
        wg_struct *st = &m->structs[si];
        wg_cstr(&e->out, "struct ");
        wg_emit_ident(e, &e->out, st->name, wg_starts(st->name, "ns_"));
        wg_cstr(&e->out, " {\n");
        for (i32 fi = 0; fi < (i32)ns_array_length(st->fields); ++fi) {
            wg_cstr(&e->out, "    ");
            wg_emit_var_decl(e, &e->out, st->fields[fi].type_id, st->fields[fi].name, wg_starts(st->name, "ns_"));
            wg_cstr(&e->out, ";\n");
        }
        wg_cstr(&e->out, "};\n\n");
    }

    // Module-scope resource declarations (GLSL & HLSL)
    if (e->target == NS_SHADER_GLSL_VULKAN) {
        for (i32 gi = 0; gi < (i32)ns_array_length(entry->used_globals); ++gi) {
            wg_global *g = &m->globals[entry->used_globals[gi]];
            wg_type *gt = &m->types[g->type_id];
            if (wg_is_texture_global(m, g)) {
                ns_bool is_write = wg_eq(g->name, "ns_write_texture") || wg_eq(g->name, "ns_secondary_write_texture") ||
                                   (gt->kind == WTY_TEX_ST2D && gt->acc == WG_ACC_WRITE);
                i32 bind = g->binding;
                const char *fmt = "rgba16f";
                if (e->opts.ns_abi) {
                    if (wg_eq(g->name, "ns_read_texture")) { bind = 0; fmt = "rgba16f"; }
                    else if (wg_eq(g->name, "ns_write_texture")) { bind = 1; fmt = "r11f_g11f_b10f"; }
                    else if (wg_eq(g->name, "ns_secondary_write_texture")) { bind = 15; fmt = "rgba8"; }
                }
                wg_cstr(&e->out, "layout(set = 0, binding = ");
                wg_i32(&e->out, bind);
                wg_cstr(&e->out, ", ");
                wg_cstr(&e->out, fmt);
                wg_cstr(&e->out, is_write ? ") writeonly uniform image2D " : ") readonly uniform image2D ");
                wg_emit_ident(e, &e->out, g->name, wg_starts(g->name, "ns_"));
                wg_cstr(&e->out, ";\n");
            } else if (wg_is_uniform_global(g)) {
                i32 bind = (e->opts.ns_abi && wg_eq(g->name, "ns_root")) ? 2 : g->binding;
                wg_cstr(&e->out, "layout(set = 0, binding = ");
                wg_i32(&e->out, bind);
                wg_cstr(&e->out, ", std140) uniform ");
                wg_emit_ident(e, &e->out, g->name, wg_starts(g->name, "ns_"));
                wg_cstr(&e->out, "_ubo { ");
                wg_emit_type_base(e, &e->out, g->type_id);
                wg_cstr(&e->out, " ");
                wg_emit_ident(e, &e->out, g->name, wg_starts(g->name, "ns_"));
                wg_cstr(&e->out, "; };\n");
            } else if (wg_is_storage_global(g)) {
                i32 slot = wg_storage_slot_for(g);
                i32 bind = e->opts.ns_abi ? (8 + slot) : g->binding;
                i32 elem = (gt->kind == WTY_ARRAY) ? gt->elem : g->type_id;
                wg_cstr(&e->out, "layout(set = 0, binding = ");
                wg_i32(&e->out, bind);
                wg_cstr(&e->out, ", std430) ");
                if (g->acc == WG_ACC_READ) wg_cstr(&e->out, "readonly ");
                wg_cstr(&e->out, "buffer ns_storage_block_");
                wg_i32(&e->out, slot);
                wg_cstr(&e->out, " { ");
                wg_emit_type_base(e, &e->out, elem);
                wg_cstr(&e->out, " ");
                wg_emit_ident(e, &e->out, g->name, wg_starts(g->name, "ns_"));
                wg_cstr(&e->out, "[]; };\n");
            } else if (wg_is_workgroup_global(g)) {
                wg_cstr(&e->out, "shared ");
                wg_emit_var_decl(e, &e->out, g->type_id, g->name, false);
                wg_cstr(&e->out, ";\n");
            }
        }
        wg_cstr(&e->out, "\n");
    } else if (e->target == NS_SHADER_HLSL) {
        for (i32 gi = 0; gi < (i32)ns_array_length(entry->used_globals); ++gi) {
            wg_global *g = &m->globals[entry->used_globals[gi]];
            wg_type *gt = &m->types[g->type_id];
            if (wg_is_texture_global(m, g)) {
                ns_bool is_write = wg_eq(g->name, "ns_write_texture") || wg_eq(g->name, "ns_secondary_write_texture") ||
                                   (gt->kind == WTY_TEX_ST2D && gt->acc == WG_ACC_WRITE);
                if (is_write) {
                    i32 reg = e->opts.ns_abi ? (wg_eq(g->name, "ns_secondary_write_texture") ? 15 : 1) : g->binding;
                    wg_cstr(&e->out, "RWTexture2D<float4> ");
                    wg_emit_ident(e, &e->out, g->name, wg_starts(g->name, "ns_"));
                    wg_cstr(&e->out, " : register(u"); wg_i32(&e->out, reg); wg_cstr(&e->out, ");\n");
                } else {
                    i32 reg = (e->opts.ns_abi && wg_eq(g->name, "ns_read_texture")) ? 0 : g->binding;
                    wg_cstr(&e->out, "Texture2D<float4> ");
                    wg_emit_ident(e, &e->out, g->name, wg_starts(g->name, "ns_"));
                    wg_cstr(&e->out, " : register(t"); wg_i32(&e->out, reg); wg_cstr(&e->out, ");\n");
                }
            } else if (wg_is_uniform_global(g)) {
                i32 reg = (e->opts.ns_abi && wg_eq(g->name, "ns_root")) ? 2 : g->binding;
                wg_cstr(&e->out, "cbuffer ");
                wg_cstr(&e->out, (e->opts.ns_abi && wg_eq(g->name, "ns_root")) ? "RootConstants" : "UniformBlock");
                wg_cstr(&e->out, " : register(b"); wg_i32(&e->out, reg); wg_cstr(&e->out, ") { ");
                wg_emit_type_base(e, &e->out, g->type_id);
                wg_cstr(&e->out, " ");
                wg_emit_ident(e, &e->out, g->name, wg_starts(g->name, "ns_"));
                wg_cstr(&e->out, "; };\n");
            } else if (wg_is_storage_global(g)) {
                i32 slot = wg_storage_slot_for(g);
                i32 reg = e->opts.ns_abi ? (3 + slot) : g->binding;
                wg_cstr(&e->out, "RWByteAddressBuffer ");
                wg_emit_ident(e, &e->out, g->name, wg_starts(g->name, "ns_"));
                wg_cstr(&e->out, " : register(u"); wg_i32(&e->out, reg); wg_cstr(&e->out, ");\n");
            } else if (wg_is_workgroup_global(g)) {
                wg_cstr(&e->out, "groupshared ");
                wg_emit_var_decl(e, &e->out, g->type_id, g->name, false);
                wg_cstr(&e->out, ";\n");
            }
        }
        wg_cstr(&e->out, "\n");
    }

    // Reserve spot for HLSL tex_dims helper if needed (emit functions into body buffer).
    ns_str body_buf = {.dynamic = true};
    ns_str saved_out = e->out;
    e->out = body_buf;

    // Emit reachable helpers (callees first) and entry
    for (i32 oi = 0; oi < order_len; ++oi) {
        wg_fn *fn = &m->fns[order[oi]];
        e->cur_fn = fn;
        ns_bool is_entry = (fn == entry);

        if (is_entry) {
            if (e->target == NS_SHADER_MSL) {
                wg_cstr(&e->out, "kernel void ");
                wg_str(&e->out, fn->name);
                wg_cstr(&e->out, "(");
                ns_bool first = true;
                for (i32 pi = 0; pi < (i32)ns_array_length(fn->params); ++pi) {
                    wg_param *pm = &fn->params[pi];
                    if (!first) wg_cstr(&e->out, ", ");
                    first = false;
                    wg_emit_type_base(e, &e->out, pm->type_id);
                    wg_cstr(&e->out, " ");
                    wg_emit_ident(e, &e->out, pm->name, false);
                    switch (pm->builtin) {
                        case WBI_GLOBAL_INVOCATION_ID: wg_cstr(&e->out, " [[thread_position_in_grid]]"); break;
                        case WBI_LOCAL_INVOCATION_ID:  wg_cstr(&e->out, " [[thread_position_in_threadgroup]]"); break;
                        case WBI_LOCAL_INVOCATION_INDEX: wg_cstr(&e->out, " [[thread_index_in_threadgroup]]"); break;
                        case WBI_WORKGROUP_ID:         wg_cstr(&e->out, " [[threadgroup_position_in_grid]]"); break;
                        case WBI_NUM_WORKGROUPS:       wg_cstr(&e->out, " [[threadgroups_per_grid]]"); break;
                        default: break;
                    }
                }
                for (i32 gi = 0; gi < (i32)ns_array_length(fn->used_globals); ++gi) {
                    wg_global *g = &m->globals[fn->used_globals[gi]];
                    if (wg_is_workgroup_global(g)) continue; // declared inside body
                    if (!first) wg_cstr(&e->out, ", ");
                    first = false;
                    wg_emit_global_param(e, &e->out, g, true);
                }
                wg_cstr(&e->out, ") {\n");
                e->indent = 1;
                for (i32 gi = 0; gi < (i32)ns_array_length(fn->used_globals); ++gi) {
                    wg_global *g = &m->globals[fn->used_globals[gi]];
                    if (!wg_is_workgroup_global(g)) continue;
                    wg_pad(&e->out, e->indent);
                    wg_cstr(&e->out, "threadgroup ");
                    wg_emit_var_decl(e, &e->out, g->type_id, g->name, false);
                    wg_cstr(&e->out, ";\n");
                }
            } else if (e->target == NS_SHADER_GLSL_VULKAN) {
                wg_cstr(&e->out, "void main() {\n");
                e->indent = 1;
                for (i32 pi = 0; pi < (i32)ns_array_length(fn->params); ++pi) {
                    wg_param *pm = &fn->params[pi];
                    wg_pad(&e->out, e->indent);
                    wg_emit_type_base(e, &e->out, pm->type_id);
                    wg_cstr(&e->out, " ");
                    wg_emit_ident(e, &e->out, pm->name, false);
                    wg_cstr(&e->out, " = ");
                    switch (pm->builtin) {
                        case WBI_GLOBAL_INVOCATION_ID:   wg_cstr(&e->out, "gl_GlobalInvocationID"); break;
                        case WBI_LOCAL_INVOCATION_ID:    wg_cstr(&e->out, "gl_LocalInvocationID"); break;
                        case WBI_LOCAL_INVOCATION_INDEX: wg_cstr(&e->out, "gl_LocalInvocationIndex"); break;
                        case WBI_WORKGROUP_ID:           wg_cstr(&e->out, "gl_WorkGroupID"); break;
                        case WBI_NUM_WORKGROUPS:         wg_cstr(&e->out, "gl_NumWorkGroups"); break;
                        default:                         wg_cstr(&e->out, "0u"); break;
                    }
                    wg_cstr(&e->out, ";\n");
                }
            } else {
                // HLSL
                wg_cstr(&e->out, "[numthreads(");
                wg_i32(&e->out, wg_x); wg_cstr(&e->out, ", ");
                wg_i32(&e->out, wg_y); wg_cstr(&e->out, ", ");
                wg_i32(&e->out, wg_z); wg_cstr(&e->out, ")]\nvoid ");
                wg_str(&e->out, fn->name);
                wg_cstr(&e->out, "(");
                for (i32 pi = 0; pi < (i32)ns_array_length(fn->params); ++pi) {
                    wg_param *pm = &fn->params[pi];
                    if (pi > 0) wg_cstr(&e->out, ", ");
                    wg_emit_type_base(e, &e->out, pm->type_id);
                    wg_cstr(&e->out, " ");
                    wg_emit_ident(e, &e->out, pm->name, false);
                    switch (pm->builtin) {
                        case WBI_GLOBAL_INVOCATION_ID:   wg_cstr(&e->out, " : SV_DispatchThreadID"); break;
                        case WBI_LOCAL_INVOCATION_ID:    wg_cstr(&e->out, " : SV_GroupThreadID"); break;
                        case WBI_LOCAL_INVOCATION_INDEX: wg_cstr(&e->out, " : SV_GroupIndex"); break;
                        case WBI_WORKGROUP_ID:           wg_cstr(&e->out, " : SV_GroupID"); break;
                        default: break;
                    }
                }
                wg_cstr(&e->out, ") {\n");
                e->indent = 1;
            }
        } else {
            // Helper function
            wg_emit_type_base(e, &e->out, fn->ret_type_id);
            wg_cstr(&e->out, " ");
            wg_emit_ident(e, &e->out, fn->name, false);
            wg_cstr(&e->out, "(");
            ns_bool first = true;
            for (i32 pi = 0; pi < (i32)ns_array_length(fn->params); ++pi) {
                if (!first) wg_cstr(&e->out, ", ");
                first = false;
                wg_emit_var_decl(e, &e->out, fn->params[pi].type_id, fn->params[pi].name, false);
            }
            if (e->target == NS_SHADER_MSL) {
                for (i32 gi = 0; gi < (i32)ns_array_length(fn->used_globals); ++gi) {
                    if (!first) wg_cstr(&e->out, ", ");
                    first = false;
                    wg_global *g = &m->globals[fn->used_globals[gi]];
                    wg_emit_global_param(e, &e->out, g, false);
                }
            }
            wg_cstr(&e->out, ") {\n");
            e->indent = 1;
        }

        wg_stmt *body = &m->stmts[fn->body];
        for (i32 si = 0; si < (i32)ns_array_length(body->stmts); ++si) {
            ns_return_void r = wg_emit_stmt(e, body->stmts[si]);
            if (ns_return_is_error(r)) {
                ns_array_free(e->out.data);
                e->out = saved_out;
                return r;
            }
        }
        e->indent = 0;
        wg_cstr(&e->out, "}\n\n");
    }

    body_buf = e->out;
    e->out = saved_out;
    if (e->target == NS_SHADER_HLSL && e->uses_tex_dims) {
        wg_cstr(&e->out,
            "uint2 ns_wgsl_tex_dims_2d(Texture2D<float4> tex) {\n"
            "    uint w = 0u, h = 0u, levels = 0u;\n"
            "    tex.GetDimensions(0u, w, h, levels);\n"
            "    return uint2(w, h);\n"
            "}\n\n");
    }
    wg_str(&e->out, body_buf);
    ns_array_free(body_buf.data);
    return ns_return_ok_void;
}

// ---------------------------------------------------------------------------
// Public entry point
// ---------------------------------------------------------------------------
ns_return_str ns_wgsl_transpile(ns_str wgsl_source, ns_shader_target target, ns_wgsl_options opts) {
    if (target == NS_SHADER_TARGET_UNKNOWN) {
        return ns_wgsl_err_str(ns_code_loc_nil, "wgsl: unknown shader target.");
    }
    if (target == NS_SHADER_GLSL_ES) {
        return ns_wgsl_err_str(ns_code_loc_nil, "wgsl: gles requires a Nanoscript graphics entry.");
    }
    wg_tok *toks = ns_null;
    ns_return_void r = wg_lex(wgsl_source, &toks);
    if (ns_return_is_error(r)) {
        return ns_return_change_type(str, r);
    }

    wg_mod m;
    wg_mod_init(&m);
    wg_parser p = {.m = &m, .toks = toks, .pos = 0};
    r = wg_parse_module(&p);
    ns_array_free(toks);
    if (ns_return_is_error(r)) {
        wg_mod_free(&m);
        return ns_return_change_type(str, r);
    }

    // Resolve struct IDs inside types
    for (i32 i = 0; i < (i32)ns_array_length(m.types); ++i) {
        if (m.types[i].kind == WTY_STRUCT && m.types[i].struct_id < 0) {
            m.types[i].struct_id = wg_find_struct(&m, m.types[i].name);
        }
    }

    // Find entry point
    i32 entry_idx = -1;
    i32 compute_count = 0;
    for (i32 i = 0; i < (i32)ns_array_length(m.fns); ++i) {
        if (!m.fns[i].is_compute) continue;
        compute_count++;
        if (opts.entry_point.len > 0) {
            if (ns_str_equals(m.fns[i].name, opts.entry_point)) entry_idx = i;
        } else {
            entry_idx = i;
        }
    }
    if (opts.entry_point.len == 0 && compute_count != 1) {
        wg_mod_free(&m);
        return ns_wgsl_err_str(ns_code_loc_nil, "wgsl: expected 1 @compute entry point, found %d.", compute_count);
    }
    if (entry_idx < 0) {
        wg_mod_free(&m);
        return ns_wgsl_err_str(ns_code_loc_nil, "wgsl: @compute entry point '%.*s' not found.",
                               opts.entry_point.len, opts.entry_point.data ? opts.entry_point.data : (const i8 *)"");
    }

    if (target == NS_SHADER_WGSL) {
        wg_mod_free(&m);
        ns_str copy = {.dynamic = true};
        wg_str(&copy, wgsl_source);
        return ns_return_ok(str, copy);
    }

    // Type-infer and collect direct global/callee usage for every function
    for (i32 fi = 0; fi < (i32)ns_array_length(m.fns); ++fi) {
        wg_sema s = {.m = &m, .fn = &m.fns[fi]};
        for (i32 pi = 0; pi < (i32)ns_array_length(m.fns[fi].params); ++pi) {
            ns_array_push(s.locals, ((wg_local){m.fns[fi].params[pi].name, m.fns[fi].params[pi].type_id}));
        }
        wg_infer_stmt(&s, m.fns[fi].body);
        ns_array_free(s.locals);
    }

    i32 fn_count = (i32)ns_array_length(m.fns);
    i32 *order = (i32 *)calloc((szt)(fn_count > 0 ? fn_count : 1), sizeof(i32));
    i32 order_len = 0;
    wg_analyze_fn_reach(&m, entry_idx, order, &order_len);
    wg_propagate_globals(&m, order, order_len);

    wg_emit e = {
        .m = &m,
        .target = target,
        .opts = opts,
        .entry = &m.fns[entry_idx],
        .out = {.dynamic = true},
        .pre = {.dynamic = true},
    };
    r = wg_emit_module(&e, order, order_len);
    free(order);
    ns_array_free(e.pre.data);
    ns_array_free(e.locals);
    if (ns_return_is_error(r)) {
        ns_array_free(e.out.data);
        wg_mod_free(&m);
        return ns_return_change_type(str, r);
    }

    wg_mod_free(&m);
    return ns_return_ok(str, e.out);
}
