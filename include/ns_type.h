#pragma once

#if defined(_MSC_VER) && !defined(_CRT_SECURE_NO_WARNINGS)
    #define _CRT_SECURE_NO_WARNINGS
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <inttypes.h>
#include <assert.h>
#include <math.h>

#if NS_DARWIN
    #define ns_lib_ext ns_str_cstr(".dylib")
    #define ns_export __attribute__((visibility("default")))
#elif NS_WIN
    #define ns_lib_ext ns_str_cstr(".dll")
    #define ns_export __declspec(dllexport)
#else
    #define ns_lib_ext ns_str_cstr(".so")
    #define ns_export __attribute__((visibility("default")))
#endif

#if defined(_MSC_VER)
    #define ns_thread_local __declspec(thread)
    #define ns_noinline __declspec(noinline)
    #define ns_noreturn __declspec(noreturn)
    #define ns_unlikely(x) (x)
#elif defined(__GNUC__) || defined(__clang__)
    #define ns_thread_local _Thread_local
    #define ns_noinline __attribute__((noinline))
    #define ns_noreturn __attribute__((noreturn))
    #define ns_unlikely(x) __builtin_expect(!!(x), 0)
#else
    #define ns_thread_local _Thread_local
    #define ns_noinline
    #define ns_noreturn
    #define ns_unlikely(x) (x)
#endif

// ns_def
#ifndef ns_bool
    typedef int ns_bool;
    #define true 1
    #define false 0
#endif

#if !defined(__OBJC__) && !defined(nil)
    #define nil ns_null
#endif

#ifdef NS_XCLIB
// XCFramework build: no terminal colors
#define ns_color_bld ""
#define ns_color_err ""
#define ns_color_log ""
#define ns_color_wrn ""
#define ns_color_cmt ""
#define ns_color_ign ""
#define ns_color_nil ""
#else
#define ns_color_bld "\x1b[1m"
#define ns_color_err "\x1b[1;31m"
#define ns_color_log "\x1b[1;32m"
#define ns_color_wrn "\x1b[1;33m"
#define ns_color_cmt "\x1b[1;37m"
#define ns_color_ign "\x1b[0;90m"
#define ns_color_nil "\x1b[0m"
#endif // NS_XCLIB

#define ns_ptr_size sizeof(void *)

#define ns_assert_or_recover() ((void)((getenv("NS_REPL_RECOVER") == NULL) ? (assert(false), 0) : 0))

#ifdef NS_DEBUG
    #define ns_error(t, m, ...)     (fprintf(stderr, ns_color_bld "[%s:%d] " ns_color_err "%s: " ns_color_nil m, __FILE__, __LINE__, t, ##__VA_ARGS__), ns_assert_or_recover())
    #define ns_warn_to(stream, t, m, ...) fprintf(stream, ns_color_bld "[%s:%d] " ns_color_wrn "%s: " ns_color_nil m, __FILE__, __LINE__, t, ##__VA_ARGS__)
    #define ns_info(t, m, ...)      fprintf(stdout, ns_color_bld "[%s:%d] " ns_color_log "%s: " ns_color_nil m, __FILE__, __LINE__, t, ##__VA_ARGS__)
    #define ns_exit(c, t, m, ...)   fprintf(stderr, ns_color_bld "[%s:%d] " ns_color_err "%s: " ns_color_nil m, __FILE__, __LINE__, t, ##__VA_ARGS__), exit(c)
    #define ns_exit_safe(t, m, ...) fprintf(stdout, ns_color_bld "[%s:%d] " ns_color_log "%s: " ns_color_nil m, __FILE__, __LINE__, t, ##__VA_ARGS__), exit(0)
#else
    #define ns_error(t, m, ...)     (fprintf(stderr, ns_color_err "%s: " ns_color_nil m, t, ##__VA_ARGS__), ns_assert_or_recover())
    #define ns_warn_to(stream, t, m, ...) fprintf(stream, ns_color_wrn "%s: " ns_color_nil m, t, ##__VA_ARGS__)
    #define ns_info(t, m, ...)      fprintf(stdout, ns_color_log "%s: " ns_color_nil m, t, ##__VA_ARGS__)
    #define ns_exit(c, t, m, ...)   fprintf(stderr, ns_color_err "%s: " ns_color_nil m, t, ##__VA_ARGS__), exit(c)
    #define ns_exit_safe(t, m, ...) fprintf(stdout, ns_color_log "%s: " ns_color_nil m, t, ##__VA_ARGS__), exit(0)
#endif // NS_DEBUG

#define ns_warn(t, m, ...) ns_warn_to(stdout, t, m, ##__VA_ARGS__)

#define ns_max(a, b) ((a) > (b) ? (a) : (b))
#define ns_min(a, b) ((a) < (b) ? (a) : (b))
#define ns_clamp(x, b, t) (ns_max((b), ns_min((t), (x))))
#define ns_unused(x) (void)(x)

#define ns_str_case(type) case type: return ns_str_cstr(#type);

// ns_type
typedef char i8;
typedef short i16;
typedef int i32;
typedef int64_t i64;
typedef size_t szt;

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef uint64_t u64;

typedef float f32;
typedef double f64;

typedef const char * const_str;

u64 ns_align(u64 offset, u64 stride);

// memory
#ifdef NS_DEBUG
    void *_ns_malloc(szt size, const_str file, i32 line);
    void *_ns_realloc(void *ptr, szt size, const_str file, i32 line);
    void _ns_free(void *ptr, const_str file, i32 line);
    void ns_mem_status(void);

    #define ns_malloc(size) _ns_malloc(size, __FILE__, __LINE__)
    #define ns_realloc(ptr, size) _ns_realloc(ptr, size, __FILE__, __LINE__)
    #define ns_free(ptr) _ns_free(ptr, __FILE__, __LINE__)    
#else
    #define ns_malloc(size) malloc(size)
    #define ns_realloc(ptr, size) realloc(ptr, size)
    #define ns_free(ptr) free(ptr)
    #define ns_mem_status() (void)0
#endif

// ns_str
typedef struct ns_str {
    i8 *data;
    i32 len;
    ns_bool dynamic;
} ns_str;

#define ns_str_null ((ns_str){0, 0, 0})
#define ns_str_range(s, n) ((ns_str){(s), (n), 1})
#define ns_str_cstr(s) ((ns_str){(i8*)(s), strlen(s), 0})
#define ns_str_free(s) if ((s).dynamic) ns_free((void *)(s).data)

#define ns_str_equals(a, b) ((a).len == (b).len && strncmp((a).data, (b).data, (a).len) == 0)
#define ns_str_equals_STR(s, S) ((s).data && (s).len == (i32)strlen(S) && strncmp((s).data, (S), (s).len) == 0)
#define ns_str_starts_with(a, b) ((a).len >= (b).len && strncmp((a).data, (b).data, (b).len) == 0)
#define ns_str_printf(s) (printf("%.*s", (s).len, (s).data))
#define ns_str_append(a, b) (ns_str_append_len((a), (b).data, (b).len))

#define ns_str_true ns_str_cstr("true")
#define ns_str_false ns_str_cstr("false")
#define ns_str_nil ns_str_cstr("nil")
#define ns_str_is_empty(s) ((s).len == 0)
#define ns_str_clear(s) ((s) ? ((s)->len = 0, ns_array_set_length((s)->data, 0)) : (void)0)

ns_str ns_str_slice(ns_str s, i32 start, i32 end);
ns_str ns_str_concat(ns_str a, ns_str b);

// utf8: ns_str is a byte string whose default and global text encoding is
// utf8. data/len always count bytes; these helpers work in codepoints.
i32 ns_utf8_seq_len(i8 lead);                 // bytes announced by a lead byte (1..4), 0 for a continuation/invalid lead
i32 ns_utf8_decode(ns_str s, i32 i, u32 *cp); // decode the codepoint at byte i, return bytes consumed, 0 on invalid utf8
i32 ns_utf8_encode(u32 cp, i8 *buf);          // encode cp into buf (>= 4 bytes), return bytes written, 0 on invalid cp
i32 ns_str_utf8_len(ns_str s);                // codepoint count (each invalid byte counts as one)
ns_bool ns_str_utf8_valid(ns_str s);          // true when every byte belongs to a well-formed utf8 sequence

i64 ns_str_to_i64(ns_str s);
f64 ns_str_to_f64(ns_str s);
ns_str ns_str_from_i32(i32 i);
ns_str ns_str_unescape(ns_str s);
i32 ns_str_append_len(ns_str *a, const i8 *data, i32 len);
i32 ns_str_append_i32(ns_str *a, i32 i);
void ns_str_append_json_string(ns_str *out, ns_str value);
i32 ns_str_append_f64(ns_str *s, f64 n, i32 precision);
i32 ns_str_index_of(ns_str s, ns_str sub);
ns_str ns_str_sub_expr(ns_str s); // get inplace sub expr from first space to end of line

// ns_data
typedef struct ns_data {
    void *data;
    size_t len;
} ns_data;

#define ns_data_null ((ns_data){.data = NULL, .len = 0})

// ns_token
typedef enum {
    NS_TOKEN_UNKNOWN = -1,
    NS_TOKEN_INVALID = 0,
    NS_TOKEN_AS = 1,        // as: keyword for type casting
    NS_TOKEN_ANY,
    NS_TOKEN_ASYNC,
    NS_TOKEN_ASSERT,
    NS_TOKEN_AWAIT,
    NS_TOKEN_BREAK,

    NS_TOKEN_CONTINUE,
    NS_TOKEN_COMMENT,
    NS_TOKEN_DO,
    NS_TOKEN_LOOP,
    NS_TOKEN_ELSE,
    NS_TOKEN_FALSE,
    NS_TOKEN_FOR,
    NS_TOKEN_RANGE,
    NS_TOKEN_IF,
    NS_TOKEN_USE,
    NS_TOKEN_IN,
    NS_TOKEN_LET,
    NS_TOKEN_LIT,
    NS_TOKEN_NIL,
    NS_TOKEN_MATCH,
    NS_TOKEN_MODULE,
    NS_TOKEN_RETURN,
    NS_TOKEN_REF,
    NS_TOKEN_STRUCT,
    NS_TOKEN_TRUE,
    NS_TOKEN_TYPE,
    NS_TOKEN_OPS,           // ops: keyword for operator overloading

    NS_TOKEN_TYPE_I8,
    NS_TOKEN_TYPE_I16,
    NS_TOKEN_TYPE_I32,
    NS_TOKEN_TYPE_I64,
    NS_TOKEN_TYPE_U8,
    NS_TOKEN_TYPE_U16,
    NS_TOKEN_TYPE_U32,
    NS_TOKEN_TYPE_U64,
    NS_TOKEN_TYPE_F32,
    NS_TOKEN_TYPE_F64,
    NS_TOKEN_TYPE_BOOL,
    NS_TOKEN_TYPE_STR,     // str: keyword for string
    NS_TOKEN_TYPE_ANY,
    NS_TOKEN_TYPE_VOID,

    NS_TOKEN_INT_LITERAL,
    NS_TOKEN_FLT_LITERAL,
    NS_TOKEN_STR_LITERAL,
    NS_TOKEN_STR_FORMAT,
    NS_TOKEN_FN,
    NS_TOKEN_SPACE,
    NS_TOKEN_IDENTIFIER,

    NS_TOKEN_COMMA,         // ,
    NS_TOKEN_DOT,           // .
    NS_TOKEN_ASSIGN,        // =
    NS_TOKEN_COLON,         // :
    NS_TOKEN_QUESTION_MARK, // ?

    NS_TOKEN_LOGIC_OP,      // &&, ||
    NS_TOKEN_EQ_OP,         // ==, !=, ===, !==
    NS_TOKEN_REL_OP,        // >, <, >=, <=

    NS_TOKEN_SHIFT_OP,      // <<, >>
    NS_TOKEN_ADD_OP,        // +, -
    NS_TOKEN_MUL_OP,        // *, /, %

    NS_TOKEN_CMP_OP,        // !
    NS_TOKEN_BIT_INVERT_OP, // ~

    NS_TOKEN_BITWISE_OP,    // &, |, ^
    NS_TOKEN_ASSIGN_OP,     // +=, -=, *=, /=, %=, &=, |=, ^=

    NS_TOKEN_OPEN_BRACE,    // {
    NS_TOKEN_CLOSE_BRACE,   // }
    NS_TOKEN_OPEN_PAREN,    // (
    NS_TOKEN_CLOSE_PAREN,   // )
    NS_TOKEN_OPEN_BRACKET,  // [
    NS_TOKEN_CLOSE_BRACKET, // ]

    NS_TOKEN_RETURN_TYPE,   // ->

    NS_TOKEN_EOL,
    NS_TOKEN_EOF,

    // Keep new language tokens after EOF so the existing numeric token ABI
    // used by NSCode's WebAssembly tokenizer remains stable.
    NS_TOKEN_ENUM,
    NS_TOKEN_TYPE_FP4,
} ns_token_type;

typedef enum {
    NS_NUM_SUFFIX_NONE = 0,
    NS_NUM_SUFFIX_I8,
    NS_NUM_SUFFIX_U8,
    NS_NUM_SUFFIX_I16,
    NS_NUM_SUFFIX_U16,
    NS_NUM_SUFFIX_U32,
    NS_NUM_SUFFIX_I64,
    NS_NUM_SUFFIX_U64,
    NS_NUM_SUFFIX_F64,
    NS_NUM_SUFFIX_F16,
    NS_NUM_SUFFIX_BF16,
} ns_num_suffix;

// The 64-bit value of a number literal as the compiled backends store it:
// true/false/nil, signed decimal, 0x hex and 0b binary integers with any
// suffix the lexer accepts (`suffix` names the one it recognized), and float
// spellings that hold an exact integer. False when the text is none of these.
ns_bool ns_number_literal_bits(ns_str s, ns_num_suffix suffix, u64 *out);

typedef struct ns_token_t {
    ns_token_type type;
    ns_str val;
    int line, line_start;
    ns_num_suffix suffix;
} ns_token_t;

// ns_value
typedef enum {
    NS_TYPE_UNKNOWN = 0,
    NS_TYPE_NIL,
    NS_TYPE_ANY,
    NS_TYPE_VOID,
    NS_TYPE_INFER,
    NS_TYPE_I8,
    NS_TYPE_U8,
    NS_TYPE_I16,
    NS_TYPE_U16,
    NS_TYPE_I32,
    NS_TYPE_U32,
    NS_TYPE_I64,
    NS_TYPE_U64,
    NS_TYPE_F32,
    NS_TYPE_F64,
    NS_TYPE_BOOL,
    NS_TYPE_STRING,
    NS_TYPE_FN,
    NS_TYPE_BLOCK,
    NS_TYPE_STRUCT,
    NS_TYPE_ARRAY,
    NS_TYPE_ALIAS,
    NS_TYPE_UNION,
    NS_TYPE_DICT,
    NS_TYPE_SET,
    NS_TYPE_TASK,
    NS_TYPE_ENUM,
    // First-class type descriptor. Runtime payload is an ns_value_type i32.
    NS_TYPE_TYPE,
    NS_TYPE_FP4,
} ns_value_type;

typedef enum {
    NS_FN_GENERIC = 0,
    NS_FN_ASYNC,
} ns_fn_type;

// f and i, f and u, i and u
typedef enum {
    NS_NUMBER_FLT = 1,
    NS_NUMBER_I = 2,
    NS_NUMBER_U = 4,
    NS_NUMBER_FLT_AND_I = 3,
    NS_NUMBER_FLT_AND_U = 5,
    NS_NUMBER_I_AND_U = 6,
} ns_number_type;

typedef struct ns_type {
    ns_value_type type: 8;
    ns_bool mut: 2; // is mut is 0, it is const or immediate
    ns_bool stack: 2;
    ns_bool ref: 2;
    ns_bool array: 2;
    u32 index;
} ns_type;

#define ns_type_is_ref(t) (t.ref != 0)
#define ns_type_is_array(t) (t.array != 0)
#define ns_type_is_const(t) (t.mut == 0)
#define ns_type_in_stack(t) (t.stack != 0)
#define ns_type_index(t) (t.index)
#define ns_type_set_mut(t, c) ((ns_type){.ref = t.ref, .stack = c && t.stack, .mut = c, .type = t.type, .array = t.array, .index = t.index})
#define ns_type_set_stack(t, s) ((ns_type){.ref = t.ref, .stack = s, .mut = s || t.mut, .type = t.type, .array = t.array, .index = t.index})
#define ns_type_set_ref(t, r) ((ns_type){.ref = r, .stack = t.stack, .mut = t.mut, .type = t.type, .array = t.array, .index = t.index})
#define ns_type_unknown (ns_type){.type = NS_TYPE_UNKNOWN}

#define ns_type_equals(a, b) (a.type == b.type && a.index == b.index && \
                              (a.type != NS_TYPE_FP4 || a.array == b.array))
#define ns_type_encode(t, i, r, m, s) ((ns_type){.type = t, .index = i, .ref = r, .mut = m, .stack = s})

#define ns_type_infer   (ns_type){.type = NS_TYPE_INFER}
#define ns_type_void    (ns_type){.type = NS_TYPE_VOID, .mut = 0}
#define ns_type_nil     (ns_type){.type = NS_TYPE_NIL, .mut = 0}
#define ns_type_bool    (ns_type){.type = NS_TYPE_BOOL, .mut = 0}
#define ns_type_type    (ns_type){.type = NS_TYPE_TYPE, .mut = 0}
#define ns_type_str     (ns_type){.type = NS_TYPE_STRING, .mut = 1}
#define ns_type_array   (ns_type){.type = NS_TYPE_ARRAY, .mut = 1}

#define ns_type_i8  (ns_type){.type = NS_TYPE_I8, .mut = 0}
#define ns_type_i16 (ns_type){.type = NS_TYPE_I16, .mut = 0}
#define ns_type_i32 (ns_type){.type = NS_TYPE_I32, .mut = 0}
#define ns_type_i64 (ns_type){.type = NS_TYPE_I64, .mut = 0}
#define ns_type_u8  (ns_type){.type = NS_TYPE_U8, .mut = 0}
#define ns_type_u16 (ns_type){.type = NS_TYPE_U16, .mut = 0}
#define ns_type_u32 (ns_type){.type = NS_TYPE_U32, .mut = 0}
#define ns_type_u64 (ns_type){.type = NS_TYPE_U64, .mut = 0}
#define ns_type_fp4 (ns_type){.type = NS_TYPE_FP4, .mut = 0}
#define ns_type_f32 (ns_type){.type = NS_TYPE_F32, .mut = 0}
#define ns_type_f64 (ns_type){.type = NS_TYPE_F64, .mut = 0}

#define ns_type_is(t, tt) (t.type == tt)
#define ns_type_is_fp4(t) (ns_type_is(t, NS_TYPE_FP4) && !ns_type_is_array(t) && !ns_type_is_ref(t))
#define ns_type_is_float(t) (ns_type_is(t, NS_TYPE_F32) || ns_type_is(t, NS_TYPE_F64))
#define ns_type_signed(t) (ns_type_is(t, NS_TYPE_I8) || ns_type_is(t, NS_TYPE_I16) || ns_type_is(t, NS_TYPE_I32) || ns_type_is(t, NS_TYPE_I64))
#define ns_type_unsigned(t) (ns_type_is(t, NS_TYPE_U8) || ns_type_is(t, NS_TYPE_U16) || ns_type_is(t, NS_TYPE_U32) || ns_type_is(t, NS_TYPE_U64))
#define ns_type_is_unknown(t) (ns_type_is(t, NS_TYPE_UNKNOWN))

ns_bool ns_type_is_number(ns_type t);
ns_str ns_type_name(ns_type t);

typedef struct ns_value {
    ns_type t;  // type
    union {
        u64 o;
        f64 f64;
        u64 u64;
        i64 i64;
        ns_bool b;
        i8 i8;
        u8 u8;
        i16 i16;
        u16 u16;
        i32 i32;
        u32 u32;
        f32 f32;
    };
} ns_value;

#define ns_null NULL
#define ns_nil          ((ns_value){.t = ns_type_nil, .o = 0})
#define ns_is_nil(v)    ns_type_is(v.t, NS_TYPE_NIL)
#define ns_true         ((ns_value){.t = ns_type_bool, .b = true})
#define ns_false        ((ns_value){.t = ns_type_bool, .b = false})

// ns_array
typedef struct ns_array_header_t {
    size_t len;
    size_t cap;
    size_t elem_size;
    ns_type type;
} ns_array_header_t;

#ifdef NS_DEBUG
void *_ns_array_grow(void *a, szt elem_size, szt add_count, szt min_cap, const_str file, i32 line);
void *_ns_array_set_length(void *a, szt elem_size, szt new_len, const_str file, i32 line);
#define ns_array_grow(a, n, m) ((a) = _ns_array_grow((a), sizeof *(a), (n), (m), __FILE__, __LINE__))
#define ns_array_set_length(a, n) ((void)((a) = _ns_array_set_length((a), sizeof *(a), (szt)(n), __FILE__, __LINE__)))
#else
void *_ns_array_grow(void *a, szt elem_size, szt add_count, szt min_cap);
void *_ns_array_set_length(void *a, szt elem_size, szt new_len);
#define ns_array_grow(a, n, m) ((a) = _ns_array_grow((a), sizeof *(a), (n), (m)))
#define ns_array_set_length(a, n) ((void)((a) = _ns_array_set_length((a), sizeof *(a), (szt)(n))))
#endif

void *ns_buffer_alloc(szt elem_size, szt len, ns_type elem_type);

#define ns_array_header(a) ((ns_array_header_t *)(a) - 1)
#define ns_array_length(a) ((a) ? (ns_array_header(a))->len : 0)
#define ns_array_capacity(a) ((a) ? ns_array_header(a)->cap : 0)
#define ns_array_elem_size(a) ((a) ? ns_array_header(a)->elem_size : 0)
#define ns_array_type(a) ((a) ? ns_array_header(a)->type : ns_type_unknown)
#define ns_array_free(a) ((a) ? ns_free(ns_array_header(a)), (a) = 0 : 0)
#define ns_array_ensure(a, n) ((!(a) || ns_array_header(a)->len + (n) > ns_array_header(a)->cap) ? (ns_array_grow(a, n, 0), 0) : 0)

#define ns_buffer_header(a) ns_array_header(a)
#define ns_buffer_len(a) ns_array_length(a)
#define ns_buffer_size(a) ns_array_length(a)
#define ns_buffer_cap(a) ns_array_capacity(a)
#define ns_buffer_elem_size(a) ns_array_elem_size(a)
#define ns_buffer_type(a) ns_array_type(a)

#define ns_array_set_capacity(a, n) (ns_array_grow(a, 0, n))
#define ns_array_set_type(a, t) ((a) ? ns_array_header(a)->type = (t) : 0)

#define ns_array_push(a, v) (ns_array_ensure(a, 1), (a)[ns_array_header(a)->len++] = (v))
#define ns_array_pop(a) ((a)[--ns_array_header(a)->len])

#define ns_array_last(a) (&(a)[ns_array_length(a) - 1])
#define ns_array_last_safe(a) ((a) ? ns_array_last(a) : 0)

#define ns_array_insert(a, i, v) (ns_array_ensure(a, 1), memmove(&(a)[(i) + 1], &(a)[i], (ns_array_length(a) - (i)) * sizeof *(a)), (a)[i] = (v), ns_array_header(a)->len++)
#define ns_array_splice(a, i) (memmove(&(a)[i], &(a)[(i) + 1], (ns_array_length(a) - (i) - 1) * sizeof *(a)), ns_array_header(a)->len--)
#define ns_array_append(a, b) (ns_array_ensure(a, ns_array_length(b)), memcpy(&(a)[ns_array_length(a)], (b), ns_array_length(b) * sizeof *(b)), ns_array_header(a)->len += ns_array_length(b))

// ns return
typedef enum {
    NS_OK = 0,
    NS_ERR,
    NS_ERR_SYNTAX,
    NS_ERR_EVAL,
    NS_ERR_RUNTIME,
    NS_ERR_BITCODE,
    NS_ERR_ASSERTION,
    NS_ERR_UNKNOWN,
    NS_FLOW_JUMP, // unwind an expression to the enclosing statement
} ns_return_state;

typedef struct ns_code_loc {
    ns_str f;
    i32 l, o;
} ns_code_loc;
#define ns_code_loc_nil ((ns_code_loc){ns_str_cstr(""), 0, 0})

typedef struct ns_return {
    ns_str msg;
    ns_code_loc loc;
} ns_return;

#define ns_return_define(t, v) typedef struct ns_return_##t { ns_return_state s; union { v r; ns_return e; }; } ns_return_##t
ns_return_define(type, ns_type);
ns_return_define(value, ns_value);
ns_return_define(bool, ns_bool);
ns_return_define(u64, u64);
ns_return_define(ptr, void *);

#define ns_return_ok(t, v) ((ns_return_##t){.r = (v)})

void ns_return_print_error(ns_return_state s, ns_return e);
void ns_return_set_error_handler(void (*handler)(ns_return_state, ns_return));
void ns_return_set_recover(ns_bool enabled);

#ifdef NS_DEBUG
    #define ns_return_error(t, l, err, m) (ns_return_print_error(err, (ns_return){.msg = ns_str_cstr(m), .loc = l}), (ns_return_##t){.s = err, .e = {.msg = ns_str_cstr(m), .loc = l}})
#else
    #define ns_return_error(t, l, err, m) ((ns_return_##t){.s = err, .e = {.msg = ns_str_cstr(m), .loc = l}})
#endif
#define ns_return_is_error(r) ((r).s != NS_OK)
#define ns_return_change_type(t, err) ((ns_return_##t){.s = err.s, .e = err.e})

ns_str ns_return_state_str(ns_return_state s);
#define ns_return_assert(r) if (ns_return_is_error(r)) ns_return_print_error((r).s, (r).e)

typedef struct ns_return_void { ns_return_state s; ns_return e; } ns_return_void;
#define ns_return_ok_void ((ns_return_void){.s = NS_OK})
