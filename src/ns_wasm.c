#include "ns_fp4.h"
// ns_wasm.c — WebAssembly binary emitter for Nanoscript
//
// Translates SSA IR into a .wasm binary (MVP / WebAssembly 1.0).
//
// Straight-line functions emit directly. General CFGs use a pc dispatcher
// with edge copies for PHIs. Local operands stay symbolic until we can see
// the entire function's access order, including compiler-generated uses.

#include "ns_wasm.h"
#include "ns_os.h"
#include <errno.h>
#include <math.h>

// ──────────────────────────────────────────────────────────────────────────
// WASM binary constants
// ──────────────────────────────────────────────────────────────────────────

static const u8 ns_wasm_magic[4]   = {0x00, 0x61, 0x73, 0x6D};
static const u8 ns_wasm_version[4] = {0x01, 0x00, 0x00, 0x00};

// Section ids
#define NS_WASM_SECT_TYPE      1
#define NS_WASM_SECT_IMPORT    2
#define NS_WASM_SECT_FUNCTION  3
#define NS_WASM_SECT_MEMORY    5
#define NS_WASM_SECT_GLOBAL    6
#define NS_WASM_SECT_EXPORT    7
#define NS_WASM_SECT_ELEMENT   9
#define NS_WASM_SECT_CODE     10
#define NS_WASM_SECT_DATA     11

// Value types
#define NS_WASM_I32   0x7F
#define NS_WASM_I64   0x7E
#define NS_WASM_F32   0x7D
#define NS_WASM_F64   0x7C
#define NS_WASM_BTVOID 0x40   // blocktype: no result

// Opcodes
#define NS_WASM_UNREACHABLE  0x00
#define NS_WASM_NOP          0x01
#define NS_WASM_BLOCK        0x02
#define NS_WASM_LOOP         0x03
#define NS_WASM_IF           0x04
#define NS_WASM_ELSE         0x05
#define NS_WASM_END          0x0B
#define NS_WASM_BR           0x0C
#define NS_WASM_BR_IF        0x0D
#define NS_WASM_RETURN       0x0F
#define NS_WASM_CALL         0x10
#define NS_WASM_DROP         0x1A
#define NS_WASM_SELECT       0x1B
#define NS_WASM_LOCAL_GET    0x20
#define NS_WASM_LOCAL_SET    0x21
#define NS_WASM_LOCAL_TEE    0x22
#define NS_WASM_GLOBAL_GET   0x23
#define NS_WASM_GLOBAL_SET   0x24
#define NS_WASM_MEMORY_SIZE  0x3F
#define NS_WASM_MEMORY_GROW  0x40
#define NS_WASM_MISC_PREFIX  0xFC
#define NS_WASM_MEMORY_COPY  0x0A
#define NS_WASM_MEMORY_FILL  0x0B

#define NS_WASM_I32_LOAD     0x28
#define NS_WASM_I64_LOAD     0x29
#define NS_WASM_F32_LOAD     0x2A
#define NS_WASM_F64_LOAD     0x2B
#define NS_WASM_I32_LOAD8_S  0x2C
#define NS_WASM_I32_LOAD8_U  0x2D
#define NS_WASM_I32_LOAD16_S 0x2E
#define NS_WASM_I32_LOAD16_U 0x2F
#define NS_WASM_I32_STORE    0x36
#define NS_WASM_I64_STORE    0x37
#define NS_WASM_F32_STORE    0x38
#define NS_WASM_F64_STORE    0x39
#define NS_WASM_I32_STORE8   0x3A
#define NS_WASM_I32_STORE16  0x3B

#define NS_WASM_I32_CONST    0x41
#define NS_WASM_I64_CONST    0x42
#define NS_WASM_F32_CONST    0x43
#define NS_WASM_F64_CONST    0x44

// i32 comparisons
#define NS_WASM_I32_EQZ      0x45
#define NS_WASM_I32_EQ       0x46
#define NS_WASM_I32_NE       0x47
#define NS_WASM_I32_LT_S     0x48
#define NS_WASM_I32_LT_U     0x49
#define NS_WASM_I32_GT_S     0x4A
#define NS_WASM_I32_GT_U     0x4B
#define NS_WASM_I32_LE_S     0x4C
#define NS_WASM_I32_LE_U     0x4D
#define NS_WASM_I32_GE_S     0x4E
#define NS_WASM_I32_GE_U     0x4F

// i64 comparisons
#define NS_WASM_I64_EQ       0x51
#define NS_WASM_I64_NE       0x52
#define NS_WASM_I64_LT_S     0x53
#define NS_WASM_I64_LT_U     0x54
#define NS_WASM_I64_GT_S     0x55
#define NS_WASM_I64_GT_U     0x56
#define NS_WASM_I64_LE_S     0x57
#define NS_WASM_I64_LE_U     0x58
#define NS_WASM_I64_GE_S     0x59
#define NS_WASM_I64_GE_U     0x5A

// f32 comparisons
#define NS_WASM_F32_EQ       0x5B
#define NS_WASM_F32_NE       0x5C
#define NS_WASM_F32_LT       0x5D
#define NS_WASM_F32_GT       0x5E
#define NS_WASM_F32_LE       0x5F
#define NS_WASM_F32_GE       0x60

// f64 comparisons
#define NS_WASM_F64_EQ       0x61
#define NS_WASM_F64_NE       0x62
#define NS_WASM_F64_LT       0x63
#define NS_WASM_F64_GT       0x64
#define NS_WASM_F64_LE       0x65
#define NS_WASM_F64_GE       0x66

// i32 arithmetic
#define NS_WASM_I32_ADD      0x6A
#define NS_WASM_I32_SUB      0x6B
#define NS_WASM_I32_MUL      0x6C
#define NS_WASM_I32_DIV_S    0x6D
#define NS_WASM_I32_DIV_U    0x6E
#define NS_WASM_I32_REM_S    0x6F
#define NS_WASM_I32_REM_U    0x70
#define NS_WASM_I32_AND      0x71
#define NS_WASM_I32_OR       0x72
#define NS_WASM_I32_XOR      0x73
#define NS_WASM_I32_SHL      0x74
#define NS_WASM_I32_SHR_S    0x75
#define NS_WASM_I32_SHR_U    0x76

// i64 arithmetic
#define NS_WASM_I64_ADD      0x7C
#define NS_WASM_I64_SUB      0x7D
#define NS_WASM_I64_MUL      0x7E
#define NS_WASM_I64_DIV_S    0x7F
#define NS_WASM_I64_DIV_U    0x80
#define NS_WASM_I64_REM_S    0x81
#define NS_WASM_I64_REM_U    0x82
#define NS_WASM_I64_AND      0x83
#define NS_WASM_I64_OR       0x84
#define NS_WASM_I64_XOR      0x85
#define NS_WASM_I64_SHL      0x86
#define NS_WASM_I64_SHR_S    0x87
#define NS_WASM_I64_SHR_U    0x88

// f32 arithmetic
#define NS_WASM_F32_NEG      0x8C
#define NS_WASM_F32_ADD      0x92
#define NS_WASM_F32_SUB      0x93
#define NS_WASM_F32_MUL      0x94
#define NS_WASM_F32_DIV      0x95

// f64 arithmetic
#define NS_WASM_F64_ABS      0x99
#define NS_WASM_F64_NEG      0x9A
#define NS_WASM_F64_CEIL     0x9B
#define NS_WASM_F64_FLOOR    0x9C
#define NS_WASM_F64_SQRT     0x9F
#define NS_WASM_F64_ADD      0xA0
#define NS_WASM_F64_SUB      0xA1
#define NS_WASM_F64_MUL      0xA2
#define NS_WASM_F64_DIV      0xA3

// Conversions
#define NS_WASM_I32_WRAP_I64       0xA7
#define NS_WASM_I64_EXTEND_I32_S   0xAC
#define NS_WASM_I64_EXTEND_I32_U   0xAD
#define NS_WASM_F32_CONVERT_I32_S  0xB2
#define NS_WASM_F32_CONVERT_I32_U  0xB3
#define NS_WASM_F32_CONVERT_I64_S  0xB4
#define NS_WASM_F32_CONVERT_I64_U  0xB5
#define NS_WASM_F32_DEMOTE_F64     0xB6
#define NS_WASM_F64_CONVERT_I32_S  0xB7
#define NS_WASM_F64_CONVERT_I32_U  0xB8
#define NS_WASM_F64_CONVERT_I64_S  0xB9
#define NS_WASM_F64_CONVERT_I64_U  0xBA
#define NS_WASM_F64_PROMOTE_F32    0xBB
#define NS_WASM_I32_REINTERPRET_F32 0xBC
#define NS_WASM_F32_REINTERPRET_I32 0xBE
#define NS_WASM_I32_TRUNC_F32_S    0xA8
#define NS_WASM_I32_TRUNC_F32_U    0xA9
#define NS_WASM_I32_TRUNC_F64_S    0xAA
#define NS_WASM_I32_TRUNC_F64_U    0xAB
#define NS_WASM_I64_TRUNC_F32_S    0xAE
#define NS_WASM_I64_TRUNC_F32_U    0xAF
#define NS_WASM_I64_TRUNC_F64_S    0xB0
#define NS_WASM_I64_TRUNC_F64_U    0xB1

// ──────────────────────────────────────────────────────────────────────────
// LEB128 / byte helpers
// ──────────────────────────────────────────────────────────────────────────

static void ns_wasm_u8(u8 **out, u8 v) {
    ns_array_push(*out, v);
}

static void ns_wasm_u32leb(u8 **out, u32 v) {
    do {
        u8 b = (u8)(v & 0x7F);
        v >>= 7;
        if (v) b |= 0x80;
        ns_array_push(*out, b);
    } while (v);
}

static u32 ns_wasm_u32leb_size(u32 v) {
    u32 size = 1;
    while (v >= 0x80) {
        v >>= 7;
        size++;
    }
    return size;
}

static void ns_wasm_i64leb(u8 **out, i64 v) {
    for (;;) {
        u8 b = (u8)(v & 0x7F);
        v >>= 7;
        ns_bool done = ((v == 0) && !(b & 0x40)) || ((v == -1) && (b & 0x40));
        if (!done) b |= 0x80;
        ns_array_push(*out, b);
        if (done) break;
    }
}

// SSA integer constants can contain the full u64 range. Parse through u64 so
// values above INT64_MAX keep their exact bit pattern when encoded as i64.
static i64 ns_wasm_integer_bits(ns_str s) {
    i32 i = 0;
    ns_bool negative = false;
    if (i < s.len && (s.data[i] == '-' || s.data[i] == '+')) {
        negative = s.data[i] == '-';
        i++;
    }
    u32 base = 10;
    if (i + 1 < s.len && s.data[i] == '0' && (s.data[i + 1] == 'x' || s.data[i + 1] == 'X')) {
        base = 16;
        i += 2;
    }
    u64 value = 0;
    for (; i < s.len; i++) {
        i8 c = s.data[i];
        u32 digit;
        if (c >= '0' && c <= '9') digit = (u32)(c - '0');
        else if (c >= 'a' && c <= 'f') digit = (u32)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') digit = (u32)(c - 'A' + 10);
        else break;
        if (digit >= base) break;
        value = value * base + digit;
    }
    if (negative) value = 0u - value;
    return (i64)value;
}

static void ns_wasm_f32bytes(u8 **out, f32 v) {
    u32 bits; memcpy(&bits, &v, 4);
    ns_array_push(*out, (u8)(bits));
    ns_array_push(*out, (u8)(bits >> 8));
    ns_array_push(*out, (u8)(bits >> 16));
    ns_array_push(*out, (u8)(bits >> 24));
}

static void ns_wasm_f64bytes(u8 **out, f64 v) {
    u64 bits; memcpy(&bits, &v, 8);
    for (i32 i = 0; i < 8; i++) ns_array_push(*out, (u8)(bits >> (i * 8)));
}

static void ns_wasm_u32bytes(u8 **out, u32 v) {
    for (i32 i = 0; i < 4; ++i) ns_array_push(*out, (u8)(v >> (i * 8)));
}

// Emit a section: id byte, u32leb size, then the content bytes
static void ns_wasm_section(u8 **out, u8 id, u8 *content) {
    ns_wasm_u8(out, id);
    u32 sz = (u32)ns_array_length(content);
    ns_wasm_u32leb(out, sz);
    for (u32 i = 0; i < sz; i++) ns_array_push(*out, content[i]);
}

// ──────────────────────────────────────────────────────────────────────────
// NS type → WASM valtype
// ──────────────────────────────────────────────────────────────────────────

static u8 ns_wasm_valtype(ns_value_type t) {
    switch (t) {
    case NS_TYPE_I8:  case NS_TYPE_U8: case NS_TYPE_FP4:
    case NS_TYPE_I16: case NS_TYPE_U16:
    case NS_TYPE_I32: case NS_TYPE_U32:
    case NS_TYPE_BOOL: case NS_TYPE_TYPE:
        return NS_WASM_I32;
    case NS_TYPE_I64: case NS_TYPE_U64:
        return NS_WASM_I64;
    case NS_TYPE_F32:
        return NS_WASM_F32;
    case NS_TYPE_F64:
        return NS_WASM_F64;
    default:
        return NS_WASM_I32; // conservative default
    }
}

static u8 ns_wasm_type_valtype(ns_type t) {
    if (ns_type_is_array(t) || ns_type_is(t, NS_TYPE_STRUCT) || ns_type_is(t, NS_TYPE_STRING) ||
        ns_type_is(t, NS_TYPE_ANY) || ns_type_is_ref(t)) return NS_WASM_I32;
    return ns_wasm_valtype(t.type);
}

// ──────────────────────────────────────────────────────────────────────────
// Function context
// ──────────────────────────────────────────────────────────────────────────

typedef struct {
    u32 offset;
    i32 value;
} ns_wasm_local_access;

typedef struct ns_wasm_local {
    i32 block;
    i32 last; // One-based index in accesses, zero if unseen.
    i32 slot;
    ns_bool reusable;
    struct ns_wasm_local *next_free;
} ns_wasm_local;

typedef struct {
    u32 offset;
    i32 ast;
} ns_wasm_source_mapping;

// Per-function code-generation context
typedef struct {
    ns_ssa_fn     *fn;
    u8            *code;        // instruction bytes being built
    i32            n_params;    // number of function parameters
    i32            n_values;    // total SSA value slots (params + locals)
    i32            block;
    ns_wasm_local *locals;
    ns_wasm_local_access *accesses;
    i32            pc_local;    // dispatcher local used for structured CFG lowering
    u8            *vtypes;      // WASM valtype for each SSA value index
    u8            *unsigneds;   // integer signedness for each SSA value index
    ns_ssa_fn     *all_fns;     // all functions in the module (for CALL lookup)
    i32            n_fns;
    ns_ssa_import *imports;
    i32            n_imports;
    ns_ssa_global *globals;     // module globals, for the declared type of an access
    i32            n_globals;
    ns_wasm_source_mapping *mappings; // offsets relative to this function's instruction stream
} ns_wasm_fn_ctx;

// ──────────────────────────────────────────────────────────────────────────
// Type inference
// ──────────────────────────────────────────────────────────────────────────

// Infer whether a constant literal is float
static ns_bool ns_wasm_is_float_lit(ns_str s) {
    for (i32 i = 0; i < s.len; i++) {
        if (s.data[i] == '.' || s.data[i] == 'e' || s.data[i] == 'E') return true;
    }
    return false;
}

// Build vtypes array: one WASM type per SSA value index.
// Returns n_values (= max value index + 1).
static ns_bool ns_wasm_type_unsigned(ns_type t) {
    if (ns_type_is_array(t) || ns_type_is_ref(t)) return false;
    return ns_type_is(t, NS_TYPE_U8) || ns_type_is(t, NS_TYPE_U16) ||
           ns_type_is(t, NS_TYPE_U32) || ns_type_is(t, NS_TYPE_U64) ||
           ns_type_is_fp4(t);
}

static u8 ns_wasm_global_valtype(ns_ssa_global *globals, i32 n_globals, i32 index) {
    return index >= 0 && index < n_globals ? ns_wasm_type_valtype(globals[index].type) : NS_WASM_I32;
}

static i32 ns_wasm_infer_types(ns_ssa_fn *fn, ns_ssa_global *globals, i32 n_globals,
                               u8 **vtypes_out, u8 **unsigneds_out) {
    // First pass: find max value index
    i32 max_val = 0;
    for (i32 bi = 0, bl = (i32)ns_array_length(fn->blocks); bi < bl; bi++) {
        ns_ssa_block *bb = &fn->blocks[bi];
        for (i32 ii = 0, il = (i32)ns_array_length(bb->insts); ii < il; ii++) {
            ns_ssa_inst *inst = &fn->insts[bb->insts[ii]];
            if (inst->dst > max_val) max_val = inst->dst;
            if (inst->a   > max_val) max_val = inst->a;
            if (inst->b   > max_val) max_val = inst->b;
            if (inst->op == NS_SSA_OP_ARRAY_STORE && inst->target0 > max_val)
                max_val = inst->target0;
            if (inst->op == NS_SSA_OP_PHI) {
                for (szt e = 0; e < ns_array_length(inst->phi_edges); ++e) {
                    i32 incoming = inst->phi_edges[e].value;
                    if (incoming > max_val) max_val = incoming;
                }
            }
        }
    }
    i32 n = max_val + 1;

    u8 *vt = ns_null;
    ns_array_set_length(vt, n);
    memset(vt, NS_WASM_I32, (szt)n); // default: i32
    u8 *us = ns_null;
    ns_array_set_length(us, n);
    memset(us, 0, (szt)n);

    // First pass: set known types
    for (i32 bi = 0, bl = (i32)ns_array_length(fn->blocks); bi < bl; bi++) {
        ns_ssa_block *bb = &fn->blocks[bi];
        for (i32 ii = 0, il = (i32)ns_array_length(bb->insts); ii < il; ii++) {
            ns_ssa_inst *inst = &fn->insts[bb->insts[ii]];
            if (inst->dst < 0 || inst->dst >= n) continue;

            switch (inst->op) {
            case NS_SSA_OP_PARAM:
                if (inst->type.type != NS_TYPE_UNKNOWN)
                    vt[inst->dst] = ns_wasm_type_valtype(inst->type);
                us[inst->dst] = ns_wasm_type_unsigned(inst->type);
                break;
            case NS_SSA_OP_CONST:
                if (inst->type.type != NS_TYPE_UNKNOWN) {
                    vt[inst->dst] = ns_wasm_type_valtype(inst->type);
                    us[inst->dst] = ns_wasm_type_unsigned(inst->type);
                } else if (inst->token.type == NS_TOKEN_FLT_LITERAL) {
                    vt[inst->dst] = inst->token.suffix == NS_NUM_SUFFIX_F64 ? NS_WASM_F64 : NS_WASM_F32;
                } else if (inst->token.type == NS_TOKEN_INT_LITERAL &&
                           (inst->token.suffix == NS_NUM_SUFFIX_I64 || inst->token.suffix == NS_NUM_SUFFIX_U64)) {
                    vt[inst->dst] = NS_WASM_I64;
                } else if (ns_wasm_is_float_lit(inst->name)) {
                    vt[inst->dst] = NS_WASM_F32;
                }
                // else keep i32
                break;
            case NS_SSA_OP_CAST:
            case NS_SSA_OP_CALL:
                if (inst->type.type != NS_TYPE_UNKNOWN)
                    vt[inst->dst] = ns_wasm_type_valtype(inst->type);
                us[inst->dst] = ns_wasm_type_unsigned(inst->type);
                break;
            case NS_SSA_OP_GLOBAL_GET:
                // A global read has the global's declared type, whatever the
                // literal its initializer happened to be written as.
                if (inst->c >= 0 && inst->c < n_globals) {
                    vt[inst->dst] = ns_wasm_type_valtype(globals[inst->c].type);
                    us[inst->dst] = ns_wasm_type_unsigned(globals[inst->c].type);
                }
                break;
            default:
                break;
            }
        }
    }

    // Second pass: propagate types through operations
    for (i32 pass = 0; pass < 3; pass++) {
        for (i32 bi = 0, bl = (i32)ns_array_length(fn->blocks); bi < bl; bi++) {
            ns_ssa_block *bb = &fn->blocks[bi];
            for (i32 ii = 0, il = (i32)ns_array_length(bb->insts); ii < il; ii++) {
                ns_ssa_inst *inst = &fn->insts[bb->insts[ii]];
                if (inst->dst < 0 || inst->dst >= n) continue;
                if (inst->op == NS_SSA_OP_PARAM || inst->op == NS_SSA_OP_CONST ||
                    inst->op == NS_SSA_OP_GLOBAL_GET) continue;

                if (inst->type.type != NS_TYPE_UNKNOWN) {
                    vt[inst->dst] = ns_wasm_type_valtype(inst->type);
                    us[inst->dst] = ns_wasm_type_unsigned(inst->type);
                    continue;
                }

                // Comparison results are always i32 (bool)
                switch (inst->op) {
                case NS_SSA_OP_EQ: case NS_SSA_OP_NE:
                case NS_SSA_OP_LT: case NS_SSA_OP_LE:
                case NS_SSA_OP_GT: case NS_SSA_OP_GE:
                case NS_SSA_OP_AND: case NS_SSA_OP_OR:
                case NS_SSA_OP_NOT:
                    vt[inst->dst] = NS_WASM_I32;
                    continue;
                default:
                    break;
                }

                // Propagate from first operand
                if (inst->a >= 0 && inst->a < n) {
                    vt[inst->dst] = vt[inst->a];
                    us[inst->dst] = us[inst->a];
                }
            }
        }
    }

    *vtypes_out = vt;
    *unsigneds_out = us;
    return n;
}

// Recover the Nanoscript type of an SSA value when the WebAssembly valtype
// alone is ambiguous (strings, arrays, structs, and i32 all lower to i32).
// COPY/PHI nodes commonly omit an explicit type, so follow their first input.
static ns_type ns_wasm_value_ns_type(ns_ssa_fn *fn, i32 value) {
    for (i32 depth = 0; value >= 0 && depth < 32; ++depth) {
        ns_ssa_inst *found = ns_null;
        for (i32 i = (i32)ns_array_length(fn->insts) - 1; i >= 0; --i) {
            if (fn->insts[i].dst == value) {
                found = &fn->insts[i];
                break;
            }
        }
        if (!found) return ns_type_unknown;
        if (!ns_type_is(found->type, NS_TYPE_UNKNOWN)) return found->type;
        if (found->op == NS_SSA_OP_COPY || found->op == NS_SSA_OP_PHI) {
            value = found->a;
            continue;
        }
        return ns_type_unknown;
    }
    return ns_type_unknown;
}

// ──────────────────────────────────────────────────────────────────────────
// Emit helpers
// ──────────────────────────────────────────────────────────────────────────

// Record a one-byte placeholder, never scan raw Wasm for opcodes: an
// immediate, a constant or a branch depth can contain the very same byte.
static void ns_wasm_access(ns_wasm_fn_ctx *ctx, i32 idx, u8 op) {
    ns_wasm_local *local = &ctx->locals[idx];
    if (!local->last) {
        local->block = ctx->block;
        local->reusable = idx >= ctx->n_params && idx != ctx->pc_local &&
                          op == NS_WASM_LOCAL_SET && ctx->block >= 0;
    } else if (local->block != ctx->block || op == NS_WASM_LOCAL_SET) {
        local->reusable = false;
    }
    ns_array_push(ctx->accesses, ((ns_wasm_local_access){
        .offset = (u32)ns_array_length(ctx->code), .value = idx,
    }));
    local->last = (i32)ns_array_length(ctx->accesses);
    ns_wasm_u8(&ctx->code, op);
}

static void ns_wasm_local_get(ns_wasm_fn_ctx *ctx, i32 idx) {
    ns_wasm_access(ctx, idx, NS_WASM_LOCAL_GET);
}

static void ns_wasm_local_set(ns_wasm_fn_ctx *ctx, i32 idx) {
    ns_wasm_access(ctx, idx, NS_WASM_LOCAL_SET);
}

// ──────────────────────────────────────────────────────────────────────────
// Single-instruction emission
// ──────────────────────────────────────────────────────────────────────────

// Map (SSA op, wasm type) → WASM arithmetic/comparison opcode
static u8 ns_wasm_arith_op(ns_ssa_op op, u8 wtype, ns_bool is_unsigned) {
    switch (op) {
    case NS_SSA_OP_ADD:
        return wtype == NS_WASM_I64 ? NS_WASM_I64_ADD :
               wtype == NS_WASM_F32 ? NS_WASM_F32_ADD :
               wtype == NS_WASM_F64 ? NS_WASM_F64_ADD : NS_WASM_I32_ADD;
    case NS_SSA_OP_SUB:
        return wtype == NS_WASM_I64 ? NS_WASM_I64_SUB :
               wtype == NS_WASM_F32 ? NS_WASM_F32_SUB :
               wtype == NS_WASM_F64 ? NS_WASM_F64_SUB : NS_WASM_I32_SUB;
    case NS_SSA_OP_MUL:
        return wtype == NS_WASM_I64 ? NS_WASM_I64_MUL :
               wtype == NS_WASM_F32 ? NS_WASM_F32_MUL :
               wtype == NS_WASM_F64 ? NS_WASM_F64_MUL : NS_WASM_I32_MUL;
    case NS_SSA_OP_DIV:
        return wtype == NS_WASM_I64 ? (is_unsigned ? NS_WASM_I64_DIV_U : NS_WASM_I64_DIV_S) :
               wtype == NS_WASM_F32 ? NS_WASM_F32_DIV :
               wtype == NS_WASM_F64 ? NS_WASM_F64_DIV : (is_unsigned ? NS_WASM_I32_DIV_U : NS_WASM_I32_DIV_S);
    case NS_SSA_OP_MOD:
        return wtype == NS_WASM_I64 ? (is_unsigned ? NS_WASM_I64_REM_U : NS_WASM_I64_REM_S) :
               (is_unsigned ? NS_WASM_I32_REM_U : NS_WASM_I32_REM_S);
    case NS_SSA_OP_SHL:
        return wtype == NS_WASM_I64 ? NS_WASM_I64_SHL : NS_WASM_I32_SHL;
    case NS_SSA_OP_SHR:
        return wtype == NS_WASM_I64 ? (is_unsigned ? NS_WASM_I64_SHR_U : NS_WASM_I64_SHR_S) :
               (is_unsigned ? NS_WASM_I32_SHR_U : NS_WASM_I32_SHR_S);
    case NS_SSA_OP_BAND:
        return wtype == NS_WASM_I64 ? NS_WASM_I64_AND : NS_WASM_I32_AND;
    case NS_SSA_OP_BOR:
        return wtype == NS_WASM_I64 ? NS_WASM_I64_OR : NS_WASM_I32_OR;
    case NS_SSA_OP_BXOR:
        return wtype == NS_WASM_I64 ? NS_WASM_I64_XOR : NS_WASM_I32_XOR;
    // Logical AND/OR treated as integer AND/OR (booleans are i32)
    case NS_SSA_OP_AND: return NS_WASM_I32_AND;
    case NS_SSA_OP_OR:  return NS_WASM_I32_OR;
    // Comparisons (operand type drives the opcode; result is always i32)
    case NS_SSA_OP_EQ:
        return wtype == NS_WASM_I64 ? NS_WASM_I64_EQ :
               wtype == NS_WASM_F32 ? NS_WASM_F32_EQ :
               wtype == NS_WASM_F64 ? NS_WASM_F64_EQ : NS_WASM_I32_EQ;
    case NS_SSA_OP_NE:
        return wtype == NS_WASM_I64 ? NS_WASM_I64_NE :
               wtype == NS_WASM_F32 ? NS_WASM_F32_NE :
               wtype == NS_WASM_F64 ? NS_WASM_F64_NE : NS_WASM_I32_NE;
    case NS_SSA_OP_LT:
        return wtype == NS_WASM_I64 ? (is_unsigned ? NS_WASM_I64_LT_U : NS_WASM_I64_LT_S) :
               wtype == NS_WASM_F32 ? NS_WASM_F32_LT :
               wtype == NS_WASM_F64 ? NS_WASM_F64_LT : (is_unsigned ? NS_WASM_I32_LT_U : NS_WASM_I32_LT_S);
    case NS_SSA_OP_LE:
        return wtype == NS_WASM_I64 ? (is_unsigned ? NS_WASM_I64_LE_U : NS_WASM_I64_LE_S) :
               wtype == NS_WASM_F32 ? NS_WASM_F32_LE :
               wtype == NS_WASM_F64 ? NS_WASM_F64_LE : (is_unsigned ? NS_WASM_I32_LE_U : NS_WASM_I32_LE_S);
    case NS_SSA_OP_GT:
        return wtype == NS_WASM_I64 ? (is_unsigned ? NS_WASM_I64_GT_U : NS_WASM_I64_GT_S) :
               wtype == NS_WASM_F32 ? NS_WASM_F32_GT :
               wtype == NS_WASM_F64 ? NS_WASM_F64_GT : (is_unsigned ? NS_WASM_I32_GT_U : NS_WASM_I32_GT_S);
    case NS_SSA_OP_GE:
        return wtype == NS_WASM_I64 ? (is_unsigned ? NS_WASM_I64_GE_U : NS_WASM_I64_GE_S) :
               wtype == NS_WASM_F32 ? NS_WASM_F32_GE :
               wtype == NS_WASM_F64 ? NS_WASM_F64_GE : (is_unsigned ? NS_WASM_I32_GE_U : NS_WASM_I32_GE_S);
    default:
        return NS_WASM_NOP;
    }
}

// Find the function index for a given name
static i32 ns_wasm_fn_index(ns_wasm_fn_ctx *ctx, ns_str name) {
    for (i32 i = 0; i < ctx->n_fns; i++) {
        if (ns_str_equals(ctx->all_fns[i].name, name)) return ctx->n_imports + i;
    }
    return -1;
}

static i32 ns_wasm_import_index(ns_wasm_fn_ctx *ctx, ns_str module, ns_str name) {
    for (i32 i = 0; i < ctx->n_imports; ++i) {
        if (ns_str_equals(ctx->imports[i].module, module) &&
            ns_str_equals(ctx->imports[i].name, name)) return i;
    }
    return -1;
}

static ns_type ns_wasm_call_result_type(ns_wasm_fn_ctx *ctx, ns_str module, ns_str name,
                                        ns_type fallback) {
    if (!ns_type_is(fallback, NS_TYPE_UNKNOWN) && !ns_type_is(fallback, NS_TYPE_INFER)) {
        return fallback;
    }
    if (!ns_str_is_empty(module)) {
        for (i32 i = 0; i < ctx->n_imports; ++i) {
            if (ns_str_equals(ctx->imports[i].module, module) &&
                ns_str_equals(ctx->imports[i].name, name)) return ctx->imports[i].ret;
        }
    } else {
        for (i32 i = 0; i < ctx->n_fns; ++i) {
            if (ns_str_equals(ctx->all_fns[i].name, name)) return ctx->all_fns[i].ret;
        }
    }
    return fallback;
}

// Find the PARAM instruction that defines SSA value `val` in function `fn`
static ns_ssa_inst *ns_wasm_find_param_def(ns_ssa_fn *fn, i32 val) {
    for (i32 bi = 0, bl = (i32)ns_array_length(fn->blocks); bi < bl; bi++) {
        ns_ssa_block *bb = &fn->blocks[bi];
        for (i32 ii = 0, il = (i32)ns_array_length(bb->insts); ii < il; ii++) {
            ns_ssa_inst *inst = &fn->insts[bb->insts[ii]];
            if (inst->dst == val && inst->op == NS_SSA_OP_PARAM) return inst;
        }
    }
    return ns_null;
}

static void ns_wasm_memarg(ns_wasm_fn_ctx *ctx, u32 offset) {
    ns_wasm_u32leb(&ctx->code, 0); // conservative byte alignment is always valid
    ns_wasm_u32leb(&ctx->code, offset);
}

static u8 ns_wasm_load_op(ns_type type) {
    if (ns_type_is_array(type) || ns_type_is_ref(type)) return NS_WASM_I32_LOAD;
    if (ns_type_is(type, NS_TYPE_I8)) return NS_WASM_I32_LOAD8_S;
    if (ns_type_is(type, NS_TYPE_U8) || ns_type_is_fp4(type)) return NS_WASM_I32_LOAD8_U;
    if (ns_type_is(type, NS_TYPE_I16)) return NS_WASM_I32_LOAD16_S;
    if (ns_type_is(type, NS_TYPE_U16)) return NS_WASM_I32_LOAD16_U;
    u8 valtype = ns_wasm_type_valtype(type);
    return valtype == NS_WASM_I64 ? NS_WASM_I64_LOAD :
           valtype == NS_WASM_F32 ? NS_WASM_F32_LOAD :
           valtype == NS_WASM_F64 ? NS_WASM_F64_LOAD : NS_WASM_I32_LOAD;
}

static u8 ns_wasm_store_op(ns_type type) {
    if (ns_type_is_array(type) || ns_type_is_ref(type)) return NS_WASM_I32_STORE;
    if (ns_type_is(type, NS_TYPE_I8) || ns_type_is(type, NS_TYPE_U8) ||
        ns_type_is_fp4(type)) return NS_WASM_I32_STORE8;
    if (ns_type_is(type, NS_TYPE_I16) || ns_type_is(type, NS_TYPE_U16)) return NS_WASM_I32_STORE16;
    u8 valtype = ns_wasm_type_valtype(type);
    return valtype == NS_WASM_I64 ? NS_WASM_I64_STORE :
           valtype == NS_WASM_F32 ? NS_WASM_F32_STORE :
           valtype == NS_WASM_F64 ? NS_WASM_F64_STORE : NS_WASM_I32_STORE;
}

static void ns_wasm_bounds_check(ns_wasm_fn_ctx *ctx, i32 descriptor, i32 index) {
    ns_wasm_local_get(ctx, index);
    ns_wasm_u8(&ctx->code, NS_WASM_I32_CONST); ns_wasm_i64leb(&ctx->code, 0);
    ns_wasm_u8(&ctx->code, NS_WASM_I32_LT_S);
    ns_wasm_u8(&ctx->code, NS_WASM_IF); ns_wasm_u8(&ctx->code, NS_WASM_BTVOID);
    ns_wasm_u8(&ctx->code, NS_WASM_UNREACHABLE);
    ns_wasm_u8(&ctx->code, NS_WASM_END);
    ns_wasm_local_get(ctx, index);
    ns_wasm_local_get(ctx, descriptor);
    ns_wasm_u8(&ctx->code, NS_WASM_I32_LOAD); ns_wasm_memarg(ctx, 4);
    ns_wasm_u8(&ctx->code, NS_WASM_I32_GE_U);
    ns_wasm_u8(&ctx->code, NS_WASM_IF); ns_wasm_u8(&ctx->code, NS_WASM_BTVOID);
    ns_wasm_u8(&ctx->code, NS_WASM_UNREACHABLE);
    ns_wasm_u8(&ctx->code, NS_WASM_END);
}

// Convert the value on top of the stack between WebAssembly numeric types. An
// explicit `as` cast and an implicit widening -- an f32 literal stored into an
// f64 global, say -- both go through this.
static void ns_wasm_convert(ns_wasm_fn_ctx *ctx, u8 src_vt, u8 dst_vt,
                            ns_bool src_unsigned, ns_bool dst_unsigned) {
    if (src_vt == dst_vt) {
        // No conversion needed
    } else if (src_vt == NS_WASM_I32 && dst_vt == NS_WASM_I64) {
        ns_wasm_u8(&ctx->code, src_unsigned ? NS_WASM_I64_EXTEND_I32_U : NS_WASM_I64_EXTEND_I32_S);
    } else if (src_vt == NS_WASM_I64 && dst_vt == NS_WASM_I32) {
        ns_wasm_u8(&ctx->code, NS_WASM_I32_WRAP_I64);
    } else if (src_vt == NS_WASM_I32 && dst_vt == NS_WASM_F32) {
        ns_wasm_u8(&ctx->code, src_unsigned ? NS_WASM_F32_CONVERT_I32_U : NS_WASM_F32_CONVERT_I32_S);
    } else if (src_vt == NS_WASM_I32 && dst_vt == NS_WASM_F64) {
        ns_wasm_u8(&ctx->code, src_unsigned ? NS_WASM_F64_CONVERT_I32_U : NS_WASM_F64_CONVERT_I32_S);
    } else if (src_vt == NS_WASM_I64 && dst_vt == NS_WASM_F32) {
        ns_wasm_u8(&ctx->code, src_unsigned ? NS_WASM_F32_CONVERT_I64_U : NS_WASM_F32_CONVERT_I64_S);
    } else if (src_vt == NS_WASM_I64 && dst_vt == NS_WASM_F64) {
        ns_wasm_u8(&ctx->code, src_unsigned ? NS_WASM_F64_CONVERT_I64_U : NS_WASM_F64_CONVERT_I64_S);
    } else if (src_vt == NS_WASM_F32 && dst_vt == NS_WASM_F64) {
        ns_wasm_u8(&ctx->code, NS_WASM_F64_PROMOTE_F32);
    } else if (src_vt == NS_WASM_F64 && dst_vt == NS_WASM_F32) {
        ns_wasm_u8(&ctx->code, NS_WASM_F32_DEMOTE_F64);
    } else if (src_vt == NS_WASM_F32 && dst_vt == NS_WASM_I32) {
        ns_wasm_u8(&ctx->code, dst_unsigned ? NS_WASM_I32_TRUNC_F32_U : NS_WASM_I32_TRUNC_F32_S);
    } else if (src_vt == NS_WASM_F64 && dst_vt == NS_WASM_I32) {
        ns_wasm_u8(&ctx->code, dst_unsigned ? NS_WASM_I32_TRUNC_F64_U : NS_WASM_I32_TRUNC_F64_S);
    } else if (src_vt == NS_WASM_F32 && dst_vt == NS_WASM_I64) {
        ns_wasm_u8(&ctx->code, dst_unsigned ? NS_WASM_I64_TRUNC_F32_U : NS_WASM_I64_TRUNC_F32_S);
    } else if (src_vt == NS_WASM_F64 && dst_vt == NS_WASM_I64) {
        ns_wasm_u8(&ctx->code, dst_unsigned ? NS_WASM_I64_TRUNC_F64_U : NS_WASM_I64_TRUNC_F64_S);
    }
    // else: an unsupported pair, left as it is
}

// Emit one non-terminator instruction
static void ns_wasm_i32_const(ns_wasm_fn_ctx *ctx, i32 value) {
    ns_wasm_u8(&ctx->code, NS_WASM_I32_CONST);
    ns_wasm_i64leb(&ctx->code, value);
}

static void ns_wasm_fp4_encode(ns_wasm_fn_ctx *ctx, i32 source, i32 magnitude) {
    ns_wasm_local_get(ctx, source);
    ns_wasm_u8(&ctx->code, NS_WASM_I32_REINTERPRET_F32);
    ns_wasm_i32_const(ctx, NS_FP4_F32_ABS_MASK);
    ns_wasm_u8(&ctx->code, NS_WASM_I32_AND);
    ns_wasm_local_set(ctx, magnitude);

    // Select positive MAXNORM for NaN. Otherwise start with the sign nibble
    // and count the midpoints the magnitude has crossed.
    ns_wasm_i32_const(ctx, 7);
    ns_wasm_local_get(ctx, source);
    ns_wasm_u8(&ctx->code, NS_WASM_I32_REINTERPRET_F32);
    ns_wasm_i32_const(ctx, 28);
    ns_wasm_u8(&ctx->code, NS_WASM_I32_SHR_U);
    ns_wasm_i32_const(ctx, 8);
    ns_wasm_u8(&ctx->code, NS_WASM_I32_AND);
    for (u32 i = 0; i < NS_FP4_MIDPOINT_COUNT; ++i) {
        ns_wasm_local_get(ctx, magnitude);
        ns_wasm_i32_const(ctx, (i32)ns_fp4_midpoint(i));
        ns_wasm_u8(&ctx->code, (i & 1) ? NS_WASM_I32_GE_U : NS_WASM_I32_GT_U);
        ns_wasm_u8(&ctx->code, NS_WASM_I32_ADD);
    }
    ns_wasm_local_get(ctx, magnitude);
    ns_wasm_i32_const(ctx, NS_FP4_F32_INFINITY);
    ns_wasm_u8(&ctx->code, NS_WASM_I32_GT_U);
    ns_wasm_u8(&ctx->code, NS_WASM_SELECT);
}

static void ns_wasm_fp4_decode(ns_wasm_fn_ctx *ctx, i32 source) {
    ns_wasm_i32_const(ctx, (i32)NS_FP4_HALF_UNITS);
    ns_wasm_local_get(ctx, source);
    ns_wasm_i32_const(ctx, 7);
    ns_wasm_u8(&ctx->code, NS_WASM_I32_AND);
    ns_wasm_i32_const(ctx, 2);
    ns_wasm_u8(&ctx->code, NS_WASM_I32_SHL);
    ns_wasm_u8(&ctx->code, NS_WASM_I32_SHR_U);
    ns_wasm_i32_const(ctx, 15);
    ns_wasm_u8(&ctx->code, NS_WASM_I32_AND);
    ns_wasm_u8(&ctx->code, NS_WASM_F32_CONVERT_I32_U);
    ns_wasm_u8(&ctx->code, NS_WASM_F32_CONST);
    ns_wasm_f32bytes(&ctx->code, 0.5f);
    ns_wasm_u8(&ctx->code, NS_WASM_F32_MUL);
    ns_wasm_u8(&ctx->code, NS_WASM_I32_REINTERPRET_F32);
    ns_wasm_local_get(ctx, source);
    ns_wasm_i32_const(ctx, 8);
    ns_wasm_u8(&ctx->code, NS_WASM_I32_AND);
    ns_wasm_i32_const(ctx, 28);
    ns_wasm_u8(&ctx->code, NS_WASM_I32_SHL);
    ns_wasm_u8(&ctx->code, NS_WASM_I32_OR);
    ns_wasm_u8(&ctx->code, NS_WASM_F32_REINTERPRET_I32);
}

static void ns_wasm_emit_inst(ns_wasm_fn_ctx *ctx, ns_ssa_inst *inst, ns_bool lhs_on_stack) {
    u32 instruction_offset = (u32)ns_array_length(ctx->code);
    switch (inst->op) {

    case NS_SSA_OP_PARAM:
        // Parameters map directly to WASM locals 0..n_params-1.
        // SSA allocates them as values 0, 1, ... so local[dst] == param slot.
        // No instruction needed; WASM already has them.
        break;

    case NS_SSA_OP_UNDEF:
        if (inst->dst >= 0) {
            // Emit a zero constant of the right type
            u8 vt = (inst->dst < ctx->n_values) ? ctx->vtypes[inst->dst] : NS_WASM_I32;
            switch (vt) {
            case NS_WASM_I64:
                ns_wasm_u8(&ctx->code, NS_WASM_I64_CONST);
                ns_wasm_i64leb(&ctx->code, 0); break;
            case NS_WASM_F32:
                ns_wasm_u8(&ctx->code, NS_WASM_F32_CONST);
                ns_wasm_f32bytes(&ctx->code, 0.0f); break;
            case NS_WASM_F64:
                ns_wasm_u8(&ctx->code, NS_WASM_F64_CONST);
                ns_wasm_f64bytes(&ctx->code, 0.0); break;
            default:
                ns_wasm_u8(&ctx->code, NS_WASM_I32_CONST);
                ns_wasm_i64leb(&ctx->code, 0); break;
            }
            ns_wasm_local_set(ctx, inst->dst);
        }
        break;

    case NS_SSA_OP_CONST: {
        if (inst->dst < 0) break;
        u8 vt = (inst->dst < ctx->n_values) ? ctx->vtypes[inst->dst] : NS_WASM_I32;
        if (ns_type_is(inst->type, NS_TYPE_STRING)) {
            ns_wasm_u8(&ctx->code, NS_WASM_I32_CONST);
            ns_wasm_i64leb(&ctx->code, inst->c);
        } else switch (vt) {
        case NS_WASM_I64:
            ns_wasm_u8(&ctx->code, NS_WASM_I64_CONST);
            ns_wasm_i64leb(&ctx->code, ns_wasm_integer_bits(inst->name));
            break;
        case NS_WASM_F32: {
            f32 fv = (f32)ns_str_to_f64(inst->name);
            ns_wasm_u8(&ctx->code, NS_WASM_F32_CONST);
            ns_wasm_f32bytes(&ctx->code, fv);
        } break;
        case NS_WASM_F64: {
            f64 dv = ns_str_to_f64(inst->name);
            ns_wasm_u8(&ctx->code, NS_WASM_F64_CONST);
            ns_wasm_f64bytes(&ctx->code, dv);
        } break;
        default:
            ns_wasm_u8(&ctx->code, NS_WASM_I32_CONST);
            if (inst->token.type == NS_TOKEN_TRUE) ns_wasm_i64leb(&ctx->code, 1);
            else if (inst->token.type == NS_TOKEN_FALSE || inst->token.type == NS_TOKEN_NIL) ns_wasm_i64leb(&ctx->code, 0);
            else {
                u64 bits = 0;
                if (!ns_number_literal_bits(inst->name, inst->token.suffix, &bits)) bits = (u64)ns_str_to_i64(inst->name);
                ns_wasm_i64leb(&ctx->code, (i64)(i32)bits);
            }
            break;
        }
        ns_wasm_local_set(ctx, inst->dst);
    } break;

    case NS_SSA_OP_COPY:
        if (inst->dst >= 0 && inst->a >= 0 && inst->dst != inst->a) {
            ns_wasm_local_get(ctx, inst->a);
            ns_wasm_local_set(ctx, inst->dst);
        }
        break;

    case NS_SSA_OP_PHI:
        // Materialized on predecessor edges by ns_wasm_emit_phi_moves.
        break;

    case NS_SSA_OP_ARG:
        // Push argument value onto stack for an upcoming CALL
        if (inst->a >= 0) ns_wasm_local_get(ctx, inst->a);
        break;

    case NS_SSA_OP_GLOBAL_GET:
        if (inst->dst >= 0 && inst->c >= 0) {
            ns_wasm_u8(&ctx->code, NS_WASM_GLOBAL_GET);
            ns_wasm_u32leb(&ctx->code, (u32)inst->c + 1u);
            ns_wasm_local_set(ctx, inst->dst);
        }
        break;

    case NS_SSA_OP_GLOBAL_SET:
        if (inst->a >= 0 && inst->c >= 0) {
            ns_wasm_local_get(ctx, inst->a);
            // The value can be narrower than the global it lands in: an
            // unsuffixed float literal is f32 while the global its
            // initializer declares is f64.
            ns_type global_type = inst->c < ctx->n_globals ? ctx->globals[inst->c].type : ns_type_unknown;
            u8 value_vt = inst->a < ctx->n_values ? ctx->vtypes[inst->a] : NS_WASM_I32;
            ns_wasm_convert(ctx, value_vt, ns_wasm_global_valtype(ctx->globals, ctx->n_globals, inst->c),
                            inst->a < ctx->n_values && ctx->unsigneds[inst->a],
                            ns_wasm_type_unsigned(global_type));
            ns_wasm_u8(&ctx->code, NS_WASM_GLOBAL_SET);
            ns_wasm_u32leb(&ctx->code, (u32)inst->c + 1u);
        }
        break;

    case NS_SSA_OP_ALLOC:
        if (inst->dst >= 0 && inst->c >= 0) {
            ns_wasm_u8(&ctx->code, NS_WASM_I32_CONST);
            ns_wasm_i64leb(&ctx->code, inst->c);
            ns_wasm_u8(&ctx->code, NS_WASM_CALL);
            ns_wasm_u32leb(&ctx->code, (u32)(ctx->n_imports + ctx->n_fns));
            ns_wasm_local_set(ctx, inst->dst);
        }
        break;

    case NS_SSA_OP_CLONE:
        if (inst->dst >= 0 && inst->a >= 0 && inst->c > 0) {
            ns_wasm_u8(&ctx->code, NS_WASM_I32_CONST);
            ns_wasm_i64leb(&ctx->code, inst->c);
            ns_wasm_u8(&ctx->code, NS_WASM_CALL);
            ns_wasm_u32leb(&ctx->code, (u32)(ctx->n_imports + ctx->n_fns));
            ns_wasm_local_set(ctx, inst->dst);
            ns_wasm_local_get(ctx, inst->dst);
            ns_wasm_local_get(ctx, inst->a);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_CONST);
            ns_wasm_i64leb(&ctx->code, inst->c);
            ns_wasm_u8(&ctx->code, NS_WASM_MISC_PREFIX);
            ns_wasm_u32leb(&ctx->code, NS_WASM_MEMORY_COPY);
            ns_wasm_u32leb(&ctx->code, 0);
            ns_wasm_u32leb(&ctx->code, 0);
        }
        break;

    case NS_SSA_OP_SCOPE_ENTER:
        if (inst->dst >= 0) {
            ns_wasm_u8(&ctx->code, NS_WASM_GLOBAL_GET);
            ns_wasm_u32leb(&ctx->code, (u32)ctx->n_globals + 3u);
            ns_wasm_u8(&ctx->code, NS_WASM_I64_EXTEND_I32_U);
            ns_wasm_u8(&ctx->code, NS_WASM_I64_CONST); ns_wasm_i64leb(&ctx->code, 32);
            ns_wasm_u8(&ctx->code, NS_WASM_I64_SHL);
            ns_wasm_u8(&ctx->code, NS_WASM_GLOBAL_GET);
            ns_wasm_u32leb(&ctx->code, 0u);
            ns_wasm_u8(&ctx->code, NS_WASM_I64_EXTEND_I32_U);
            ns_wasm_u8(&ctx->code, NS_WASM_I64_OR);
            ns_wasm_local_set(ctx, inst->dst);
            ns_wasm_u8(&ctx->code, NS_WASM_GLOBAL_GET);
            ns_wasm_u32leb(&ctx->code, 0u);
            ns_wasm_u8(&ctx->code, NS_WASM_GLOBAL_SET);
            ns_wasm_u32leb(&ctx->code, (u32)ctx->n_globals + 3u);
        }
        break;

    case NS_SSA_OP_SCOPE_LEAVE:
        if (inst->a >= 0) {
            ns_wasm_local_get(ctx, inst->a);
            if (inst->b >= 0) {
                u8 vt = inst->b < ctx->n_values ? ctx->vtypes[inst->b] : NS_WASM_I32;
                if (vt == NS_WASM_I32) {
                    ns_wasm_local_get(ctx, inst->b);
                } else if (vt == NS_WASM_I64) {
                    ns_wasm_local_get(ctx, inst->b);
                    ns_wasm_u8(&ctx->code, NS_WASM_I32_WRAP_I64);
                } else {
                    ns_wasm_u8(&ctx->code, NS_WASM_I32_CONST); ns_wasm_i64leb(&ctx->code, 0);
                }
            } else {
                ns_wasm_u8(&ctx->code, NS_WASM_I32_CONST); ns_wasm_i64leb(&ctx->code, 0);
            }
            ns_wasm_u8(&ctx->code, NS_WASM_I32_CONST); ns_wasm_i64leb(&ctx->code, inst->c);
            ns_wasm_u8(&ctx->code, NS_WASM_CALL);
            ns_wasm_u32leb(&ctx->code, (u32)(ctx->n_imports + ctx->n_fns + 5));
            if (inst->dst >= 0) ns_wasm_local_set(ctx, inst->dst);
            else ns_wasm_u8(&ctx->code, NS_WASM_DROP);
        }
        break;

    case NS_SSA_OP_PIN: {
        if (inst->b >= 0) {
            u8 cvt = inst->b < ctx->n_values ? ctx->vtypes[inst->b] : NS_WASM_I32;
            if (cvt == NS_WASM_I32) {
                ns_wasm_local_get(ctx, inst->b);
            } else if (cvt == NS_WASM_I64) {
                ns_wasm_local_get(ctx, inst->b);
                ns_wasm_u8(&ctx->code, NS_WASM_I32_WRAP_I64);
            } else {
                ns_wasm_u8(&ctx->code, NS_WASM_I32_CONST); ns_wasm_i64leb(&ctx->code, 0);
            }
        } else {
            ns_wasm_u8(&ctx->code, NS_WASM_I32_CONST); ns_wasm_i64leb(&ctx->code, 0);
        }
        if (inst->a >= 0) {
            u8 vvt = inst->a < ctx->n_values ? ctx->vtypes[inst->a] : NS_WASM_I32;
            if (vvt == NS_WASM_I32) {
                ns_wasm_local_get(ctx, inst->a);
            } else if (vvt == NS_WASM_I64) {
                ns_wasm_local_get(ctx, inst->a);
                ns_wasm_u8(&ctx->code, NS_WASM_I32_WRAP_I64);
            } else {
                ns_wasm_u8(&ctx->code, NS_WASM_I32_CONST); ns_wasm_i64leb(&ctx->code, 0);
            }
        } else {
            ns_wasm_u8(&ctx->code, NS_WASM_I32_CONST); ns_wasm_i64leb(&ctx->code, 0);
        }
        ns_wasm_u8(&ctx->code, NS_WASM_I32_CONST); ns_wasm_i64leb(&ctx->code, inst->target0);
        ns_wasm_u8(&ctx->code, NS_WASM_I32_CONST); ns_wasm_i64leb(&ctx->code, inst->c);
        ns_wasm_u8(&ctx->code, NS_WASM_CALL);
        ns_wasm_u32leb(&ctx->code, (u32)(ctx->n_imports + ctx->n_fns + 4));
    } break;

    case NS_SSA_OP_LOAD:
        if (inst->dst >= 0 && inst->a >= 0 && inst->c >= 0) {
            ns_wasm_local_get(ctx, inst->a);
            if (ns_type_is(inst->type, NS_TYPE_STRUCT) &&
                !ns_type_is_ref(inst->type) && !ns_type_is_array(inst->type)) {
                ns_wasm_u8(&ctx->code, NS_WASM_I32_CONST);
                ns_wasm_i64leb(&ctx->code, inst->c);
                ns_wasm_u8(&ctx->code, NS_WASM_I32_ADD);
            } else {
                ns_wasm_u8(&ctx->code, ns_wasm_load_op(inst->type));
                ns_wasm_memarg(ctx, (u32)inst->c);
            }
            ns_wasm_local_set(ctx, inst->dst);
        }
        break;

    case NS_SSA_OP_STORE:
        if (inst->a >= 0 && inst->b >= 0 && inst->c >= 0) {
            ns_wasm_local_get(ctx, inst->a);
            if (ns_type_is(inst->type, NS_TYPE_STRUCT) &&
                !ns_type_is_ref(inst->type) && !ns_type_is_array(inst->type)) {
                ns_wasm_u8(&ctx->code, NS_WASM_I32_CONST);
                ns_wasm_i64leb(&ctx->code, inst->c);
                ns_wasm_u8(&ctx->code, NS_WASM_I32_ADD);
                ns_wasm_local_get(ctx, inst->b);
                ns_wasm_u8(&ctx->code, NS_WASM_I32_CONST);
                ns_wasm_i64leb(&ctx->code, inst->target0);
                ns_wasm_u8(&ctx->code, NS_WASM_MISC_PREFIX);
                ns_wasm_u32leb(&ctx->code, NS_WASM_MEMORY_COPY);
                ns_wasm_u32leb(&ctx->code, 0);
                ns_wasm_u32leb(&ctx->code, 0);
            } else {
                ns_wasm_local_get(ctx, inst->b);
                u8 value_vt = inst->b < ctx->n_values ? ctx->vtypes[inst->b] : NS_WASM_I32;
                ns_wasm_convert(ctx, value_vt, ns_wasm_type_valtype(inst->type),
                                inst->b < ctx->n_values && ctx->unsigneds[inst->b],
                                ns_wasm_type_unsigned(inst->type));
                ns_wasm_u8(&ctx->code, ns_wasm_store_op(inst->type));
                ns_wasm_memarg(ctx, (u32)inst->c);
            }
        }
        break;

    case NS_SSA_OP_ARRAY_NEW:
        if (inst->dst >= 0 && inst->a >= 0 && inst->c > 0) {
            ns_wasm_local_get(ctx, inst->a);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_CONST); ns_wasm_i64leb(&ctx->code, 0);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_LT_S);
            ns_wasm_u8(&ctx->code, NS_WASM_IF); ns_wasm_u8(&ctx->code, NS_WASM_BTVOID);
            ns_wasm_u8(&ctx->code, NS_WASM_UNREACHABLE);
            ns_wasm_u8(&ctx->code, NS_WASM_END);
            ns_wasm_local_get(ctx, inst->a);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_CONST); ns_wasm_i64leb(&ctx->code, inst->c);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_MUL);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_CONST); ns_wasm_i64leb(&ctx->code, 16);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_ADD);
            ns_wasm_u8(&ctx->code, NS_WASM_CALL);
            ns_wasm_u32leb(&ctx->code, (u32)(ctx->n_imports + ctx->n_fns));
            ns_wasm_local_set(ctx, inst->dst);
            ns_wasm_local_get(ctx, inst->dst);
            ns_wasm_local_get(ctx, inst->dst);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_CONST); ns_wasm_i64leb(&ctx->code, 16);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_ADD);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_STORE); ns_wasm_memarg(ctx, 0);
            for (u32 offset = 4; offset <= 8; offset += 4) {
                ns_wasm_local_get(ctx, inst->dst);
                ns_wasm_local_get(ctx, inst->a);
                ns_wasm_u8(&ctx->code, NS_WASM_I32_STORE); ns_wasm_memarg(ctx, offset);
            }
        }
        break;

    case NS_SSA_OP_ARRAY_STORE:
        if (inst->a >= 0 && inst->b >= 0 && inst->target0 >= 0 && inst->c > 0) {
            ns_wasm_bounds_check(ctx, inst->a, inst->target0);
            ns_wasm_local_get(ctx, inst->a);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_LOAD); ns_wasm_memarg(ctx, 0);
            ns_wasm_local_get(ctx, inst->target0);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_CONST); ns_wasm_i64leb(&ctx->code, inst->c);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_MUL);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_ADD);
            ns_wasm_local_get(ctx, inst->b);
            if (ns_type_is(inst->type, NS_TYPE_STRUCT) &&
                !ns_type_is_ref(inst->type) && !ns_type_is_array(inst->type)) {
                ns_wasm_u8(&ctx->code, NS_WASM_I32_CONST); ns_wasm_i64leb(&ctx->code, inst->c);
                ns_wasm_u8(&ctx->code, NS_WASM_MISC_PREFIX); ns_wasm_u32leb(&ctx->code, NS_WASM_MEMORY_COPY);
                ns_wasm_u32leb(&ctx->code, 0); ns_wasm_u32leb(&ctx->code, 0);
            } else {
                ns_wasm_u8(&ctx->code, ns_wasm_store_op(inst->type)); ns_wasm_memarg(ctx, 0);
            }
        }
        break;

    case NS_SSA_OP_FNADDR:
        ns_wasm_u8(&ctx->code, NS_WASM_UNREACHABLE);
        break;

    case NS_SSA_OP_CALL: {
        ns_str callee_name = inst->name;
        if (ns_str_is_empty(callee_name) && inst->a >= 0) {
            ns_ssa_inst *def = ns_wasm_find_param_def(ctx->fn, inst->a);
            if (def) callee_name = def->name;
        }
        if (ns_str_equals(inst->module, ns_str_cstr("std"))) {
            if (ns_str_equals_STR(callee_name, "fp4_bits") ||
                ns_str_equals_STR(callee_name, "fp4_from_bits")) {
                ns_wasm_i32_const(ctx, 15);
                ns_wasm_u8(&ctx->code, NS_WASM_I32_AND);
                if (inst->dst >= 0) ns_wasm_local_set(ctx, inst->dst);
                else ns_wasm_u8(&ctx->code, NS_WASM_DROP);
                break;
            }
            u8 math_op = 0;
            if (ns_str_equals(callee_name, ns_str_cstr("floor"))) math_op = NS_WASM_F64_FLOOR;
            else if (ns_str_equals(callee_name, ns_str_cstr("ceil"))) math_op = NS_WASM_F64_CEIL;
            else if (ns_str_equals(callee_name, ns_str_cstr("sqrt"))) math_op = NS_WASM_F64_SQRT;
            else if (ns_str_equals_STR(callee_name, "f32_bits")) math_op = NS_WASM_I32_REINTERPRET_F32;
            else if (ns_str_equals_STR(callee_name, "f32_from_bits")) math_op = NS_WASM_F32_REINTERPRET_I32;
            if (math_op != 0) {
                ns_wasm_u8(&ctx->code, math_op);
                if (inst->dst >= 0) ns_wasm_local_set(ctx, inst->dst);
                else ns_wasm_u8(&ctx->code, NS_WASM_DROP);
                break;
            }
        }
        i32 fi = ns_str_is_empty(inst->module)
            ? ns_wasm_fn_index(ctx, callee_name)
            : ns_wasm_import_index(ctx, inst->module, callee_name);
        if (fi < 0) {
            break;
        }
        ns_wasm_u8(&ctx->code, NS_WASM_CALL);
        ns_wasm_u32leb(&ctx->code, (u32)fi);
        ns_type result = ns_wasm_call_result_type(ctx, inst->module, callee_name, inst->type);
        if (inst->dst >= 0 && !ns_type_is(result, NS_TYPE_VOID)) {
            ns_wasm_local_set(ctx, inst->dst);
        }
        // If dst < 0 and callee returns non-void, caller must drop the result.
        // We assume: dst < 0 ⇒ callee is void (conservative; may need DROP).
    } break;

    case NS_SSA_OP_INDEX:
        if (inst->dst >= 0 && inst->a >= 0 && inst->b >= 0 && inst->c > 0) {
            ns_wasm_bounds_check(ctx, inst->a, inst->b);
            ns_wasm_local_get(ctx, inst->a);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_LOAD); ns_wasm_memarg(ctx, 0);
            ns_wasm_local_get(ctx, inst->b);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_CONST); ns_wasm_i64leb(&ctx->code, inst->c);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_MUL);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_ADD);
            if (!(ns_type_is(inst->type, NS_TYPE_STRUCT) &&
                  !ns_type_is_ref(inst->type) && !ns_type_is_array(inst->type))) {
                ns_type load_type = inst->type;
                if (inst->c == 1 && ns_type_is(inst->type, NS_TYPE_I32)) load_type = ns_type_u8;
                ns_wasm_u8(&ctx->code, ns_wasm_load_op(load_type)); ns_wasm_memarg(ctx, 0);
            }
            ns_wasm_local_set(ctx, inst->dst);
        }
        break;

    case NS_SSA_OP_NEG: {
        if (inst->a < 0 || inst->dst < 0) break;
        u8 vt = (inst->a < ctx->n_values) ? ctx->vtypes[inst->a] : NS_WASM_I32;
        if (vt == NS_WASM_F32) {
            ns_wasm_local_get(ctx, inst->a);
            ns_wasm_u8(&ctx->code, NS_WASM_F32_NEG);
        } else if (vt == NS_WASM_F64) {
            ns_wasm_local_get(ctx, inst->a);
            ns_wasm_u8(&ctx->code, NS_WASM_F64_NEG);
        } else if (vt == NS_WASM_I64) {
            ns_wasm_u8(&ctx->code, NS_WASM_I64_CONST);
            ns_wasm_i64leb(&ctx->code, 0);
            ns_wasm_local_get(ctx, inst->a);
            ns_wasm_u8(&ctx->code, NS_WASM_I64_SUB);
        } else {
            ns_wasm_u8(&ctx->code, NS_WASM_I32_CONST);
            ns_wasm_i64leb(&ctx->code, 0);
            ns_wasm_local_get(ctx, inst->a);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_SUB);
        }
        ns_wasm_local_set(ctx, inst->dst);
    } break;

    case NS_SSA_OP_NOT:
        if (inst->a >= 0 && inst->dst >= 0) {
            ns_wasm_local_get(ctx, inst->a);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_EQZ);
            ns_wasm_local_set(ctx, inst->dst);
        }
        break;

    case NS_SSA_OP_CAST: {
        if (inst->a < 0 || inst->dst < 0) break;
        u8 src_vt = (inst->a < ctx->n_values) ? ctx->vtypes[inst->a] : NS_WASM_I32;
        u8 dst_vt = (inst->dst < ctx->n_values) ? ctx->vtypes[inst->dst] : NS_WASM_I32;
        ns_bool src_unsigned = inst->a < ctx->n_values && ctx->unsigneds[inst->a];
        ns_bool dst_unsigned = inst->dst < ctx->n_values && ctx->unsigneds[inst->dst];
        ns_type source_type = ns_wasm_value_ns_type(ctx->fn, inst->a);
        if (ns_type_is_fp4(inst->type) && src_vt == NS_WASM_F32) {
            ns_wasm_fp4_encode(ctx, inst->a, inst->dst);
        } else if (ns_type_is_fp4(source_type) && dst_vt == NS_WASM_F32) {
            ns_wasm_fp4_decode(ctx, inst->a);
        } else {
            ns_wasm_local_get(ctx, inst->a);
            ns_wasm_convert(ctx, src_vt, dst_vt, src_unsigned, dst_unsigned);
        }
        ns_wasm_local_set(ctx, inst->dst);
    } break;

    case NS_SSA_OP_ADD: case NS_SSA_OP_SUB: case NS_SSA_OP_MUL:
    case NS_SSA_OP_DIV: case NS_SSA_OP_MOD:
    case NS_SSA_OP_SHL: case NS_SSA_OP_SHR:
    case NS_SSA_OP_BAND: case NS_SSA_OP_BOR: case NS_SSA_OP_BXOR:
    case NS_SSA_OP_AND: case NS_SSA_OP_OR:
    case NS_SSA_OP_EQ: case NS_SSA_OP_NE:
    case NS_SSA_OP_LT: case NS_SSA_OP_LE:
    case NS_SSA_OP_GT: case NS_SSA_OP_GE: {
        if (inst->a < 0 || inst->b < 0 || inst->dst < 0) break;
        ns_type operand_type = ns_wasm_value_ns_type(ctx->fn, inst->a);
        ns_bool string_add = inst->op == NS_SSA_OP_ADD &&
                             (ns_type_is(inst->type, NS_TYPE_STRING) || ns_type_is(operand_type, NS_TYPE_STRING));
        ns_bool string_compare = (inst->op == NS_SSA_OP_EQ || inst->op == NS_SSA_OP_NE ||
                                  inst->op == NS_SSA_OP_LT || inst->op == NS_SSA_OP_LE ||
                                  inst->op == NS_SSA_OP_GT || inst->op == NS_SSA_OP_GE) &&
                                 ns_type_is(operand_type, NS_TYPE_STRING);
        if (!lhs_on_stack) ns_wasm_local_get(ctx, inst->a);
        if (string_add) {
            // A string is { data:u32, length:u32 }. Allocate a fresh descriptor
            // and payload, then copy both UTF-8 byte ranges into it.
            ns_wasm_u8(&ctx->code, NS_WASM_I32_LOAD); ns_wasm_memarg(ctx, 4);
            ns_wasm_local_get(ctx, inst->b);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_LOAD); ns_wasm_memarg(ctx, 4);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_ADD);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_CONST); ns_wasm_i64leb(&ctx->code, 8);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_ADD);
            ns_wasm_u8(&ctx->code, NS_WASM_CALL);
            ns_wasm_u32leb(&ctx->code, (u32)(ctx->n_imports + ctx->n_fns));
            ns_wasm_local_set(ctx, inst->dst);

            ns_wasm_local_get(ctx, inst->dst);
            ns_wasm_local_get(ctx, inst->dst);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_CONST); ns_wasm_i64leb(&ctx->code, 8);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_ADD);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_STORE); ns_wasm_memarg(ctx, 0);

            ns_wasm_local_get(ctx, inst->dst);
            ns_wasm_local_get(ctx, inst->a);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_LOAD); ns_wasm_memarg(ctx, 4);
            ns_wasm_local_get(ctx, inst->b);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_LOAD); ns_wasm_memarg(ctx, 4);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_ADD);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_STORE); ns_wasm_memarg(ctx, 4);

            ns_wasm_local_get(ctx, inst->dst);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_LOAD); ns_wasm_memarg(ctx, 0);
            ns_wasm_local_get(ctx, inst->a);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_LOAD); ns_wasm_memarg(ctx, 0);
            ns_wasm_local_get(ctx, inst->a);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_LOAD); ns_wasm_memarg(ctx, 4);
            ns_wasm_u8(&ctx->code, NS_WASM_MISC_PREFIX);
            ns_wasm_u32leb(&ctx->code, NS_WASM_MEMORY_COPY);
            ns_wasm_u32leb(&ctx->code, 0); ns_wasm_u32leb(&ctx->code, 0);

            ns_wasm_local_get(ctx, inst->dst);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_LOAD); ns_wasm_memarg(ctx, 0);
            ns_wasm_local_get(ctx, inst->a);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_LOAD); ns_wasm_memarg(ctx, 4);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_ADD);
            ns_wasm_local_get(ctx, inst->b);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_LOAD); ns_wasm_memarg(ctx, 0);
            ns_wasm_local_get(ctx, inst->b);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_LOAD); ns_wasm_memarg(ctx, 4);
            ns_wasm_u8(&ctx->code, NS_WASM_MISC_PREFIX);
            ns_wasm_u32leb(&ctx->code, NS_WASM_MEMORY_COPY);
            ns_wasm_u32leb(&ctx->code, 0); ns_wasm_u32leb(&ctx->code, 0);
            break;
        }
        if (string_compare) {
            ns_wasm_local_get(ctx, inst->b);
            ns_wasm_u8(&ctx->code, NS_WASM_CALL);
            ns_wasm_u32leb(&ctx->code, (u32)(ctx->n_imports + ctx->n_fns + 2));
            ns_wasm_u8(&ctx->code, NS_WASM_I32_CONST); ns_wasm_i64leb(&ctx->code, 0);
            ns_wasm_u8(&ctx->code, ns_wasm_arith_op(inst->op, NS_WASM_I32, false));
            ns_wasm_local_set(ctx, inst->dst);
            break;
        }
        u8 op_vt = (inst->a < ctx->n_values) ? ctx->vtypes[inst->a] : NS_WASM_I32;
        ns_bool is_unsigned = inst->a < ctx->n_values && ctx->unsigneds[inst->a];
        ns_wasm_local_get(ctx, inst->b);
        u8 rhs_vt = inst->b < ctx->n_values ? ctx->vtypes[inst->b] : NS_WASM_I32;
        ns_wasm_convert(ctx, rhs_vt, op_vt,
                        inst->b < ctx->n_values && ctx->unsigneds[inst->b], is_unsigned);
        u8 opcode = ns_wasm_arith_op(inst->op, op_vt, is_unsigned);
        ns_wasm_u8(&ctx->code, opcode);
        ns_wasm_local_set(ctx, inst->dst);
    } break;

    case NS_SSA_OP_ASSERT:
        // assert: if value is zero, trap
        if (inst->a >= 0) {
            ns_wasm_local_get(ctx, inst->a);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_EQZ);
            ns_wasm_u8(&ctx->code, NS_WASM_IF);
            ns_wasm_u8(&ctx->code, NS_WASM_BTVOID);
            ns_wasm_u8(&ctx->code, NS_WASM_UNREACHABLE);
            ns_wasm_u8(&ctx->code, NS_WASM_END);
        }
        break;

    case NS_SSA_OP_TRAP:
        ns_wasm_u8(&ctx->code, NS_WASM_UNREACHABLE);
        break;

    default:
        break;
    }

    if (inst->ast > 0 && (u32)ns_array_length(ctx->code) > instruction_offset) {
        ns_array_push(ctx->mappings, ((ns_wasm_source_mapping){
            .offset = instruction_offset,
            .ast = inst->ast,
        }));
    }
}

static void ns_wasm_mark_source(ns_wasm_fn_ctx *ctx, i32 ast) {
    if (ast <= 0) return;
    ns_array_push(ctx->mappings, ((ns_wasm_source_mapping){
        .offset = (u32)ns_array_length(ctx->code),
        .ast = ast,
    }));
}

static void ns_wasm_emit_phi_moves(ns_wasm_fn_ctx *ctx, i32 predecessor, i32 target) {
    if (target < 0 || target >= (i32)ns_array_length(ctx->fn->blocks)) return;
    ns_ssa_block *bb = &ctx->fn->blocks[target];
    for (i32 ii = 0, il = (i32)ns_array_length(bb->insts); ii < il; ++ii) {
        ns_ssa_inst *phi = &ctx->fn->insts[bb->insts[ii]];
        if (phi->op != NS_SSA_OP_PHI) continue;
        i32 source = ns_ssa_phi_incoming(phi, predecessor);
        if (source >= 0 && source != phi->dst) {
            ns_wasm_local_get(ctx, source);
            ns_wasm_local_set(ctx, phi->dst);
            // A back edge may preserve this value without an explicit copy.
            ctx->locals[phi->dst].reusable = false;
        }
    }
}

static void ns_wasm_emit_exit(ns_wasm_fn_ctx *ctx, ns_ssa_inst *term) {
    // A typed function may have an unreachable implicit void return.
    if (term->op == NS_SSA_OP_TRAP ||
        (term->a < 0 && !ns_type_is(ctx->fn->ret, NS_TYPE_VOID))) {
        ns_wasm_u8(&ctx->code, NS_WASM_UNREACHABLE);
        return;
    }
    if (term->a >= 0) ns_wasm_local_get(ctx, term->a);
    ns_wasm_u8(&ctx->code, NS_WASM_RETURN);
}

// In a + b * c, push a before computing the product so that both
// operands are already in stack order. Only move a local.get across one
// self-contained producer. Calls consume previously pushed arguments.
static void ns_wasm_emit_insts(ns_wasm_fn_ctx *ctx, ns_ssa_block *bb, i32 count) {
    for (i32 ii = 0; ii < count; ++ii) {
        ns_ssa_inst *inst = &ctx->fn->insts[bb->insts[ii]];
        ns_ssa_inst *next = ii + 1 < count ? &ctx->fn->insts[bb->insts[ii + 1]] : ns_null;
        ns_bool producer = inst->op == NS_SSA_OP_CONST || inst->op == NS_SSA_OP_COPY ||
                           inst->op == NS_SSA_OP_CAST || inst->op == NS_SSA_OP_LOAD ||
                           (inst->op >= NS_SSA_OP_NEG && inst->op <= NS_SSA_OP_GE);
        if (producer && next && next->op >= NS_SSA_OP_ADD && next->op <= NS_SSA_OP_GE &&
            next->dst >= 0 && next->a >= 0 && next->a != inst->dst &&
            inst->dst >= 0 && next->b == inst->dst) {
            ns_wasm_mark_source(ctx, next->ast);
            ns_wasm_local_get(ctx, next->a);
            ns_wasm_emit_inst(ctx, inst, false);
            ns_wasm_emit_inst(ctx, next, true);
            ++ii;
        } else {
            ns_wasm_emit_inst(ctx, inst, false);
        }
    }
}

static ns_bool ns_wasm_needs_dispatch(ns_ssa_fn *fn) {
    if (ns_array_length(fn->blocks) != 1) return true;
    ns_ssa_block *bb = &fn->blocks[0];
    if (!ns_array_length(bb->insts)) return true;
    // Even a single block can have a self edge.
    ns_ssa_op op = fn->insts[*ns_array_last(bb->insts)].op;
    return op != NS_SSA_OP_RET && op != NS_SSA_OP_TRAP;
}

// Use a pc dispatcher only for general CFGs with branches and PHI edges.
static void ns_wasm_emit_body(ns_wasm_fn_ctx *ctx) {
    ns_bool dispatch = ns_wasm_needs_dispatch(ctx->fn);
    if (dispatch) {
        ctx->block = -1;
        ns_wasm_i32_const(ctx, ctx->fn->entry);
        ns_wasm_local_set(ctx, ctx->pc_local);
        ns_wasm_u8(&ctx->code, NS_WASM_LOOP);
        ns_wasm_u8(&ctx->code, NS_WASM_BTVOID);
    }

    for (i32 bi = 0, bl = (i32)ns_array_length(ctx->fn->blocks); bi < bl; ++bi) {
        ctx->block = bi;
        ns_ssa_block *bb = &ctx->fn->blocks[bi];
        if (dispatch) {
            ns_wasm_local_get(ctx, ctx->pc_local);
            ns_wasm_i32_const(ctx, bi);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_EQ);
            ns_wasm_u8(&ctx->code, NS_WASM_IF);
            ns_wasm_u8(&ctx->code, NS_WASM_BTVOID);
        }

        i32 count = (i32)ns_array_length(bb->insts);
        ns_ssa_inst *term = count > 0 ? &ctx->fn->insts[bb->insts[count - 1]] : ns_null;
        i32 body_count = term && (term->op == NS_SSA_OP_RET || term->op == NS_SSA_OP_JMP ||
                                  term->op == NS_SSA_OP_BR || term->op == NS_SSA_OP_TRAP)
            ? count - 1 : count;
        ns_wasm_emit_insts(ctx, bb, body_count);

        if (term && body_count < count) ns_wasm_mark_source(ctx, term->ast);

        if (!term || body_count == count) {
            ns_wasm_u8(&ctx->code, NS_WASM_UNREACHABLE);
        } else if (term->op == NS_SSA_OP_RET || term->op == NS_SSA_OP_TRAP) {
            ns_wasm_emit_exit(ctx, term);
            if (!dispatch) return;
        } else if (term->op == NS_SSA_OP_JMP) {
            ns_wasm_emit_phi_moves(ctx, bi, term->target0);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_CONST);
            ns_wasm_i64leb(&ctx->code, term->target0);
            ns_wasm_local_set(ctx, ctx->pc_local);
        } else {
            ns_wasm_local_get(ctx, term->a);
            ns_wasm_u8(&ctx->code, NS_WASM_IF);
            ns_wasm_u8(&ctx->code, NS_WASM_BTVOID);
            ns_wasm_emit_phi_moves(ctx, bi, term->target0);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_CONST);
            ns_wasm_i64leb(&ctx->code, term->target0);
            ns_wasm_local_set(ctx, ctx->pc_local);
            ns_wasm_u8(&ctx->code, NS_WASM_ELSE);
            ns_wasm_emit_phi_moves(ctx, bi, term->target1);
            ns_wasm_u8(&ctx->code, NS_WASM_I32_CONST);
            ns_wasm_i64leb(&ctx->code, term->target1);
            ns_wasm_local_set(ctx, ctx->pc_local);
            ns_wasm_u8(&ctx->code, NS_WASM_END);
        }

        if (term && (term->op == NS_SSA_OP_BR || term->op == NS_SSA_OP_JMP)) {
            ns_wasm_u8(&ctx->code, NS_WASM_BR);
            ns_wasm_u32leb(&ctx->code, 1); // continue the dispatcher loop
        }
        ns_wasm_u8(&ctx->code, NS_WASM_END);
    }

    ns_wasm_u8(&ctx->code, NS_WASM_UNREACHABLE);
    ns_wasm_u8(&ctx->code, NS_WASM_END);
    // A loop with a void block type does not itself prove a function result;
    // make the impossible fallthrough explicit for non-void functions.
    ns_wasm_u8(&ctx->code, NS_WASM_UNREACHABLE);
}

// ──────────────────────────────────────────────────────────────────────────
// Function signature collection
// ──────────────────────────────────────────────────────────────────────────

// Infer the return type of a function by examining its RET instructions.
static u8 ns_wasm_fn_ret_type(ns_ssa_fn *fn, u8 *vtypes, i32 n_values) {
    if (!ns_type_is(fn->ret, NS_TYPE_UNKNOWN) && !ns_type_is(fn->ret, NS_TYPE_VOID)) {
        return ns_wasm_type_valtype(fn->ret);
    }
    if (ns_type_is(fn->ret, NS_TYPE_VOID)) return 0;
    for (i32 bi = 0, bl = (i32)ns_array_length(fn->blocks); bi < bl; bi++) {
        ns_ssa_block *bb = &fn->blocks[bi];
        for (i32 ii = 0, il = (i32)ns_array_length(bb->insts); ii < il; ii++) {
            ns_ssa_inst *inst = &fn->insts[bb->insts[ii]];
            if (inst->op == NS_SSA_OP_RET && inst->a >= 0 && inst->a < n_values) {
                return vtypes[inst->a];
            }
        }
    }
    return 0; // void
}

// Count parameters (PARAM instructions with c >= 0 in the entry block)
static i32 ns_wasm_fn_param_count(ns_ssa_fn *fn) {
    i32 n = 0;
    if (ns_array_length(fn->blocks) == 0) return 0;
    ns_ssa_block *entry = &fn->blocks[fn->entry];
    for (i32 ii = 0, il = (i32)ns_array_length(entry->insts); ii < il; ii++) {
        ns_ssa_inst *inst = &fn->insts[entry->insts[ii]];
        if (inst->op == NS_SSA_OP_PARAM && inst->c >= 0) n++;
    }
    return n;
}

// ──────────────────────────────────────────────────────────────────────────
// Build WASM sections
// ──────────────────────────────────────────────────────────────────────────

// Each function gets its own type entry (deduplicated later if desired; here
// we keep it simple and emit one type per function).

// Emit the type section: one functype per function.
static void ns_wasm_build_type_section(u8 **out, ns_ssa_module *ssa,
                                       u8 **all_vtypes, u8 **all_unsigneds, i32 *all_nvals) {
    u8 *sec = ns_null;
    i32 n_fns = (i32)ns_array_length(ssa->fns);
    i32 n_imports = (i32)ns_array_length(ssa->imports);
    ns_wasm_u32leb(&sec, (u32)(n_imports + n_fns + 6));

    for (i32 ii = 0; ii < n_imports; ++ii) {
        ns_ssa_import *import = &ssa->imports[ii];
        ns_wasm_u8(&sec, 0x60);
        ns_wasm_u32leb(&sec, (u32)ns_array_length(import->params));
        for (i32 pi = 0, pl = (i32)ns_array_length(import->params); pi < pl; ++pi) {
            ns_wasm_u8(&sec, ns_wasm_type_valtype(import->params[pi]));
        }
        if (!ns_type_is(import->ret, NS_TYPE_VOID)) {
            ns_wasm_u32leb(&sec, 1);
            ns_wasm_u8(&sec, ns_wasm_type_valtype(import->ret));
        } else {
            ns_wasm_u32leb(&sec, 0);
        }
    }

    for (i32 fi = 0; fi < n_fns; fi++) {
        ns_ssa_fn *fn = &ssa->fns[fi];

        u8 *vt = ns_null;
        u8 *us = ns_null;
        i32 nv = ns_wasm_infer_types(fn, ssa->globals, (i32)ns_array_length(ssa->globals), &vt, &us);
        all_vtypes[fi] = vt;
        all_unsigneds[fi] = us;
        all_nvals[fi] = nv;

        i32 np = ns_wasm_fn_param_count(fn);
        u8 ret_vt = ns_wasm_fn_ret_type(fn, vt, nv);

        ns_wasm_u8(&sec, 0x60); // functype marker
        ns_wasm_u32leb(&sec, (u32)np);
        // Param types: values 0..np-1 in vtypes
        // But we need to get them from the PARAM instructions in order
        ns_ssa_block *entry = &fn->blocks[fn->entry];
        i32 param_written = 0;
        for (i32 ii = 0, il = (i32)ns_array_length(entry->insts); ii < il && param_written < np; ii++) {
            ns_ssa_inst *inst = &fn->insts[entry->insts[ii]];
            if (inst->op == NS_SSA_OP_PARAM && inst->c >= 0) {
                u8 pvt = (inst->dst >= 0 && inst->dst < nv) ? vt[inst->dst] : NS_WASM_I32;
                ns_wasm_u8(&sec, pvt);
                param_written++;
            }
        }

        if (ret_vt != 0) {
            ns_wasm_u32leb(&sec, 1);
            ns_wasm_u8(&sec, ret_vt);
        } else {
            ns_wasm_u32leb(&sec, 0);
        }
    }

    // __ns_alloc(i32) -> i32
    ns_wasm_u8(&sec, 0x60);
    ns_wasm_u32leb(&sec, 1);
    ns_wasm_u8(&sec, NS_WASM_I32);
    ns_wasm_u32leb(&sec, 1);
    ns_wasm_u8(&sec, NS_WASM_I32);
    // __ns_init() -> void
    ns_wasm_u8(&sec, 0x60);
    ns_wasm_u32leb(&sec, 0);
    ns_wasm_u32leb(&sec, 0);
    // __ns_str_compare(i32, i32) -> i32
    ns_wasm_u8(&sec, 0x60);
    ns_wasm_u32leb(&sec, 2);
    ns_wasm_u8(&sec, NS_WASM_I32);
    ns_wasm_u8(&sec, NS_WASM_I32);
    ns_wasm_u32leb(&sec, 1);
    ns_wasm_u8(&sec, NS_WASM_I32);
    // __ns_alloc_pinned(i32) -> i32
    ns_wasm_u8(&sec, 0x60);
    ns_wasm_u32leb(&sec, 1);
    ns_wasm_u8(&sec, NS_WASM_I32);
    ns_wasm_u32leb(&sec, 1);
    ns_wasm_u8(&sec, NS_WASM_I32);
    // __ns_pin(i32, i32, i32, i32) -> void
    ns_wasm_u8(&sec, 0x60);
    ns_wasm_u32leb(&sec, 4);
    ns_wasm_u8(&sec, NS_WASM_I32);
    ns_wasm_u8(&sec, NS_WASM_I32);
    ns_wasm_u8(&sec, NS_WASM_I32);
    ns_wasm_u8(&sec, NS_WASM_I32);
    ns_wasm_u32leb(&sec, 0);
    // __ns_scope_leave(i64, i32, i32) -> i32
    ns_wasm_u8(&sec, 0x60);
    ns_wasm_u32leb(&sec, 3);
    ns_wasm_u8(&sec, NS_WASM_I64);
    ns_wasm_u8(&sec, NS_WASM_I32);
    ns_wasm_u8(&sec, NS_WASM_I32);
    ns_wasm_u32leb(&sec, 1);
    ns_wasm_u8(&sec, NS_WASM_I32);

    ns_wasm_section(out, NS_WASM_SECT_TYPE, sec);
    ns_array_free(sec);
}

// Emit the function section: type indices (one per function, all 0..n-1 in order)
static void ns_wasm_build_import_section(u8 **out, ns_ssa_module *ssa) {
    i32 n_imports = (i32)ns_array_length(ssa->imports);
    if (n_imports == 0) return;
    u8 *sec = ns_null;
    ns_wasm_u32leb(&sec, (u32)n_imports);
    for (i32 i = 0; i < n_imports; ++i) {
        ns_ssa_import *import = &ssa->imports[i];
        ns_wasm_u32leb(&sec, (u32)import->module.len);
        for (i32 c = 0; c < import->module.len; ++c) ns_wasm_u8(&sec, (u8)import->module.data[c]);
        ns_wasm_u32leb(&sec, (u32)import->name.len);
        for (i32 c = 0; c < import->name.len; ++c) ns_wasm_u8(&sec, (u8)import->name.data[c]);
        ns_wasm_u8(&sec, 0x00);
        ns_wasm_u32leb(&sec, (u32)i);
    }
    ns_wasm_section(out, NS_WASM_SECT_IMPORT, sec);
    ns_array_free(sec);
}

static void ns_wasm_build_function_section(u8 **out, i32 n_imports, i32 n_fns) {
    u8 *sec = ns_null;
    ns_wasm_u32leb(&sec, (u32)(n_fns + 6));
    for (i32 i = 0; i < n_fns; i++) {
        ns_wasm_u32leb(&sec, (u32)(n_imports + i));
    }
    ns_wasm_u32leb(&sec, (u32)(n_imports + n_fns));
    ns_wasm_u32leb(&sec, (u32)(n_imports + n_fns + 1));
    ns_wasm_u32leb(&sec, (u32)(n_imports + n_fns + 2));
    ns_wasm_u32leb(&sec, (u32)(n_imports + n_fns + 3));
    ns_wasm_u32leb(&sec, (u32)(n_imports + n_fns + 4));
    ns_wasm_u32leb(&sec, (u32)(n_imports + n_fns + 5));
    ns_wasm_section(out, NS_WASM_SECT_FUNCTION, sec);
    ns_array_free(sec);
}

// Emit the export section: export all functions by name
static void ns_wasm_build_memory_section(u8 **out, u32 heap_start) {
    u8 *sec = ns_null;
    u32 pages = (heap_start + 65535u) / 65536u;
    if (pages == 0) pages = 1;
    ns_wasm_u32leb(&sec, 1);
    ns_wasm_u8(&sec, 0x00);
    ns_wasm_u32leb(&sec, pages);
    ns_wasm_section(out, NS_WASM_SECT_MEMORY, sec);
    ns_array_free(sec);
}

static void ns_wasm_build_global_section(u8 **out, ns_ssa_module *ssa, u32 heap_start) {
    u8 *sec = ns_null;
    ns_wasm_u32leb(&sec, (u32)ns_array_length(ssa->globals) + 5u);
    ns_wasm_u8(&sec, NS_WASM_I32);
    ns_wasm_u8(&sec, 0x01);
    ns_wasm_u8(&sec, NS_WASM_I32_CONST);
    ns_wasm_i64leb(&sec, heap_start);
    ns_wasm_u8(&sec, NS_WASM_END);
    for (i32 i = 0, l = (i32)ns_array_length(ssa->globals); i < l; ++i) {
        u8 type = ns_wasm_type_valtype(ssa->globals[i].type);
        ns_wasm_u8(&sec, type);
        ns_wasm_u8(&sec, 0x01);
        if (type == NS_WASM_I64) {
            ns_wasm_u8(&sec, NS_WASM_I64_CONST); ns_wasm_i64leb(&sec, 0);
        } else if (type == NS_WASM_F32) {
            ns_wasm_u8(&sec, NS_WASM_F32_CONST); ns_wasm_f32bytes(&sec, 0);
        } else if (type == NS_WASM_F64) {
            ns_wasm_u8(&sec, NS_WASM_F64_CONST); ns_wasm_f64bytes(&sec, 0);
        } else {
            ns_wasm_u8(&sec, NS_WASM_I32_CONST); ns_wasm_i64leb(&sec, 0);
        }
        ns_wasm_u8(&sec, NS_WASM_END);
    }
    // Private idempotence flag for __ns_init.
    ns_wasm_u8(&sec, NS_WASM_I32);
    ns_wasm_u8(&sec, 0x01);
    ns_wasm_u8(&sec, NS_WASM_I32_CONST); ns_wasm_i64leb(&sec, 0);
    ns_wasm_u8(&sec, NS_WASM_END);
    // Scope reclamation globals: floor_global, scope_mark_global, high_global.
    for (i32 gi = 0; gi < 3; ++gi) {
        ns_wasm_u8(&sec, NS_WASM_I32);
        ns_wasm_u8(&sec, 0x01);
        ns_wasm_u8(&sec, NS_WASM_I32_CONST); ns_wasm_i64leb(&sec, heap_start);
        ns_wasm_u8(&sec, NS_WASM_END);
    }
    ns_wasm_section(out, NS_WASM_SECT_GLOBAL, sec);
    ns_array_free(sec);
}

static void ns_wasm_name(u8 **out, const char *name) {
    u32 len = (u32)strlen(name);
    ns_wasm_u32leb(out, len);
    for (u32 i = 0; i < len; ++i) ns_wasm_u8(out, (u8)name[i]);
}

static void ns_wasm_build_export_section(u8 **out, ns_ssa_module *ssa) {
    u8 *sec = ns_null;
    i32 n_fns = (i32)ns_array_length(ssa->fns);
    i32 n_imports = (i32)ns_array_length(ssa->imports);
    ns_wasm_u32leb(&sec, (u32)(n_fns + 5));
    for (i32 fi = 0; fi < n_fns; fi++) {
        ns_ssa_fn *fn = &ssa->fns[fi];
        ns_wasm_u32leb(&sec, (u32)fn->name.len);
        for (i32 c = 0; c < fn->name.len; c++) ns_wasm_u8(&sec, (u8)fn->name.data[c]);
        ns_wasm_u8(&sec, 0x00); // kind: function
        ns_wasm_u32leb(&sec, (u32)(n_imports + fi));
    }
    ns_wasm_name(&sec, "memory");
    ns_wasm_u8(&sec, 0x02);
    ns_wasm_u32leb(&sec, 0);
    ns_wasm_name(&sec, "__ns_alloc");
    ns_wasm_u8(&sec, 0x00);
    ns_wasm_u32leb(&sec, (u32)(n_imports + n_fns));
    ns_wasm_name(&sec, "__ns_init");
    ns_wasm_u8(&sec, 0x00);
    ns_wasm_u32leb(&sec, (u32)(n_imports + n_fns + 1));
    ns_wasm_name(&sec, "__ns_str_compare");
    ns_wasm_u8(&sec, 0x00);
    ns_wasm_u32leb(&sec, (u32)(n_imports + n_fns + 2));
    ns_wasm_name(&sec, "__ns_alloc_pinned");
    ns_wasm_u8(&sec, 0x00);
    ns_wasm_u32leb(&sec, (u32)(n_imports + n_fns + 3));
    ns_wasm_section(out, NS_WASM_SECT_EXPORT, sec);
    ns_array_free(sec);
}

static void ns_wasm_build_element_section(u8 **out) {
    u8 *sec = ns_null;
    ns_wasm_u32leb(&sec, 0); // indirect calls/closures are intentionally absent in browser v1
    ns_wasm_section(out, NS_WASM_SECT_ELEMENT, sec);
    ns_array_free(sec);
}

// Forward the value on top of the stack. Only the single-definition,
// single-use case can lose the store as well. Preserve all other stores
// with local.tee, including when the value is live on a later CFG edge.
static void ns_wasm_stackify(ns_wasm_fn_ctx *ctx) {
    for (i32 i = 0, n = (i32)ns_array_length(ctx->accesses); i < n; ++i) {
        ns_wasm_local_access set = ctx->accesses[i];
        if (ctx->code[set.offset] != NS_WASM_LOCAL_SET) continue;
        ns_wasm_local *local = &ctx->locals[set.value];
        if (local->reusable && local->last == i + 1) {
            ctx->code[set.offset] = NS_WASM_DROP;
            continue;
        }
        if (i + 1 == n) break;
        ns_wasm_local_access get = ctx->accesses[i + 1];
        if (get.value != set.value || get.offset != set.offset + 1 ||
            ctx->code[get.offset] != NS_WASM_LOCAL_GET) continue;
        ctx->code[set.offset] = local->reusable && local->last == i + 2 ? 0 : NS_WASM_LOCAL_TEE;
        ctx->code[get.offset] = 0;
    }
}

// Slots become available immediately after their last read. A local with
// multiple writes, a read before its definition, or a cross-block lifetime
// keeps a private slot. Parameters retain their ABI indices.
static u8 *ns_wasm_assign_slots(ns_wasm_fn_ctx *ctx) {
    ns_wasm_local *free_slots[NS_WASM_I32 - NS_WASM_F64 + 1] = {0};
    u8 *types = ns_null;
    for (i32 i = 0; i < ctx->n_params; ++i) ctx->locals[i].slot = i;
    for (i32 i = ctx->n_params; i <= ctx->n_values; ++i) ctx->locals[i].slot = -1;
    for (i32 i = 0, n = (i32)ns_array_length(ctx->accesses); i < n; ++i) {
        ns_wasm_local_access access = ctx->accesses[i];
        u8 op = ctx->code[access.offset];
        if (!op || op == NS_WASM_DROP || access.value < ctx->n_params) continue;
        ns_wasm_local *local = &ctx->locals[access.value];
        u8 type = access.value == ctx->pc_local ? NS_WASM_I32 : ctx->vtypes[access.value];
        ns_wasm_local **head = &free_slots[NS_WASM_I32 - type];
        if (local->slot < 0) {
            if (local->reusable && *head) {
                local->slot = (*head)->slot;
                *head = (*head)->next_free;
            } else {
                local->slot = ctx->n_params + (i32)ns_array_length(types);
                ns_array_push(types, type);
            }
        }
        if (local->reusable && local->last == i + 1) {
            local->next_free = *head;
            *head = local;
        }
    }
    return types;
}

static u8 *ns_wasm_local_declarations(u8 *types) {
    u8 *decls = ns_null;
    u32 groups = 0, n = (u32)ns_array_length(types);
    for (u32 i = 0; i < n; ++i)
        if (!i || types[i] != types[i - 1]) ++groups;
    ns_wasm_u32leb(&decls, groups);
    for (u32 i = 0, end; i < n; i = end) {
        end = i + 1;
        while (end < n && types[end] == types[i]) ++end;
        ns_wasm_u32leb(&decls, end - i);
        ns_wasm_u8(&decls, types[i]);
    }
    return decls;
}

// Substitute final LEB indices and relocate debug positions in the same
// pass, before the function and section sizes are computed.
static u8 *ns_wasm_encode_locals(ns_wasm_fn_ctx *ctx) {
    ns_wasm_stackify(ctx);
    u8 *types = ns_wasm_assign_slots(ctx);
    u8 *decls = ns_wasm_local_declarations(types);
    ns_array_free(types);

    u8 *out = ns_null;
    szt ai = 0, mi = 0, kept = 0;
    for (u32 pos = 0; pos < ns_array_length(ctx->code); ++pos) {
        while (mi < ns_array_length(ctx->mappings) && ctx->mappings[mi].offset == pos) {
            // A removed copy can share its final offset with the following
            // instruction. Keep the location of the instruction that runs.
            if (kept && ctx->mappings[kept - 1].offset == ns_array_length(out)) --kept;
            ctx->mappings[kept] = ctx->mappings[mi++];
            ctx->mappings[kept++].offset = (u32)ns_array_length(out);
        }
        u8 op = ctx->code[pos];
        if (ai == ns_array_length(ctx->accesses) || ctx->accesses[ai].offset != pos) {
            ns_wasm_u8(&out, op);
            continue;
        }
        i32 value = ctx->accesses[ai++].value;
        if (!op) continue;
        ns_wasm_u8(&out, op);
        if (op != NS_WASM_DROP) ns_wasm_u32leb(&out, (u32)ctx->locals[value].slot);
    }
    if (kept < ns_array_length(ctx->mappings)) ns_array_set_length(ctx->mappings, kept);
    ns_array_free(ctx->code);
    ctx->code = out;
    return decls;
}

// Emit the code section
static void ns_wasm_build_code_section(u8 **out, ns_ssa_module *ssa,
                                       u8 **all_vtypes, u8 **all_unsigneds, i32 *all_nvals,
                                       ns_wasm_source_mapping **source_mappings) {
    u8 *sec = ns_null;
    i32 first_mapping = (i32)ns_array_length(*source_mappings);
    i32 n_fns = (i32)ns_array_length(ssa->fns);
    ns_wasm_u32leb(&sec, (u32)(n_fns + 6));

    for (i32 fi = 0; fi < n_fns; fi++) {
        ns_ssa_fn *fn = &ssa->fns[fi];
        u8  *vt = all_vtypes[fi];
        i32  nv = all_nvals[fi];
        i32  np = ns_wasm_fn_param_count(fn);

        // Build function body
        ns_wasm_fn_ctx ctx = {0};
        ctx.fn       = fn;
        ctx.n_params = np;
        ctx.n_values = nv;
        ctx.pc_local = nv;
        ctx.vtypes   = vt;
        ctx.unsigneds = all_unsigneds[fi];
        ctx.all_fns  = ssa->fns;
        ctx.n_fns    = n_fns;
        ctx.imports  = ssa->imports;
        ctx.n_imports = (i32)ns_array_length(ssa->imports);
        ctx.globals  = ssa->globals;
        ctx.n_globals = (i32)ns_array_length(ssa->globals);

        ctx.locals = ns_malloc(((szt)nv + 1) * sizeof(*ctx.locals));
        memset(ctx.locals, 0, ((szt)nv + 1) * sizeof(*ctx.locals));
        if (ns_array_length(fn->blocks)) ns_wasm_emit_body(&ctx);
        ns_wasm_u8(&ctx.code, NS_WASM_END);
        u8 *locals_sec = ns_wasm_encode_locals(&ctx);
        ns_free(ctx.locals);
        ns_array_free(ctx.accesses);

        // Assemble function body: locals_sec + ctx.code, prefixed by body size
        u32 body_size = (u32)(ns_array_length(locals_sec) + ns_array_length(ctx.code));
        u32 code_offset = (u32)ns_array_length(sec) + ns_wasm_u32leb_size(body_size) +
                          (u32)ns_array_length(locals_sec);
        for (i32 mi = 0, ml = (i32)ns_array_length(ctx.mappings); mi < ml; ++mi) {
            ns_wasm_source_mapping mapping = ctx.mappings[mi];
            mapping.offset += code_offset;
            ns_array_push(*source_mappings, mapping);
        }
        ns_wasm_u32leb(&sec, body_size);
        for (u32 i = 0; i < (u32)ns_array_length(locals_sec); i++) ns_array_push(sec, locals_sec[i]);
        for (u32 i = 0; i < (u32)ns_array_length(ctx.code);    i++) ns_array_push(sec, ctx.code[i]);

        // Cleanup
        ns_array_free(ctx.code);
        ns_array_free(ctx.mappings);
        ns_array_free(locals_sec);
    }

    // __ns_alloc: aligned bump allocation with checked memory growth and high-water zeroing.
    u32 n_user_globals = (u32)ns_array_length(ssa->globals);
    u32 init_global = n_user_globals + 1u;
    u32 floor_global = n_user_globals + 2u;
    u32 scope_mark_global = n_user_globals + 3u;
    u32 high_global = n_user_globals + 4u;
    u32 builtin_base = (u32)(ns_array_length(ssa->imports) + (szt)n_fns);

    u8 *alloc = ns_null;
    ns_wasm_u32leb(&alloc, 1);
    ns_wasm_u32leb(&alloc, 3);
    ns_wasm_u8(&alloc, NS_WASM_I32);
    ns_wasm_u8(&alloc, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&alloc, 0);
    ns_wasm_u8(&alloc, NS_WASM_I32_CONST); ns_wasm_i64leb(&alloc, 0);
    ns_wasm_u8(&alloc, NS_WASM_I32_LT_S);
    ns_wasm_u8(&alloc, NS_WASM_IF); ns_wasm_u8(&alloc, NS_WASM_BTVOID);
    ns_wasm_u8(&alloc, NS_WASM_I32_CONST); ns_wasm_i64leb(&alloc, 0);
    ns_wasm_u8(&alloc, NS_WASM_LOCAL_SET); ns_wasm_u32leb(&alloc, 0);
    ns_wasm_u8(&alloc, NS_WASM_END);
    ns_wasm_u8(&alloc, NS_WASM_GLOBAL_GET); ns_wasm_u32leb(&alloc, 0);
    ns_wasm_u8(&alloc, NS_WASM_LOCAL_TEE); ns_wasm_u32leb(&alloc, 1);
    ns_wasm_u8(&alloc, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&alloc, 0);
    ns_wasm_u8(&alloc, NS_WASM_I32_ADD);
    ns_wasm_u8(&alloc, NS_WASM_I32_CONST); ns_wasm_i64leb(&alloc, 7);
    ns_wasm_u8(&alloc, NS_WASM_I32_ADD);
    ns_wasm_u8(&alloc, NS_WASM_I32_CONST); ns_wasm_i64leb(&alloc, -8);
    ns_wasm_u8(&alloc, NS_WASM_I32_AND);
    ns_wasm_u8(&alloc, NS_WASM_LOCAL_TEE); ns_wasm_u32leb(&alloc, 2);
    ns_wasm_u8(&alloc, NS_WASM_GLOBAL_SET); ns_wasm_u32leb(&alloc, 0);
    ns_wasm_u8(&alloc, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&alloc, 2);
    ns_wasm_u8(&alloc, NS_WASM_MEMORY_SIZE); ns_wasm_u8(&alloc, 0);
    ns_wasm_u8(&alloc, NS_WASM_I32_CONST); ns_wasm_i64leb(&alloc, 16);
    ns_wasm_u8(&alloc, NS_WASM_I32_SHL);
    ns_wasm_u8(&alloc, NS_WASM_I32_GT_U);
    ns_wasm_u8(&alloc, NS_WASM_IF); ns_wasm_u8(&alloc, NS_WASM_BTVOID);
    ns_wasm_u8(&alloc, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&alloc, 2);
    ns_wasm_u8(&alloc, NS_WASM_MEMORY_SIZE); ns_wasm_u8(&alloc, 0);
    ns_wasm_u8(&alloc, NS_WASM_I32_CONST); ns_wasm_i64leb(&alloc, 16);
    ns_wasm_u8(&alloc, NS_WASM_I32_SHL);
    ns_wasm_u8(&alloc, NS_WASM_I32_SUB);
    ns_wasm_u8(&alloc, NS_WASM_I32_CONST); ns_wasm_i64leb(&alloc, 65535);
    ns_wasm_u8(&alloc, NS_WASM_I32_ADD);
    ns_wasm_u8(&alloc, NS_WASM_I32_CONST); ns_wasm_i64leb(&alloc, 16);
    ns_wasm_u8(&alloc, NS_WASM_I32_SHR_U);
    ns_wasm_u8(&alloc, NS_WASM_MEMORY_GROW); ns_wasm_u8(&alloc, 0);
    ns_wasm_u8(&alloc, NS_WASM_I32_CONST); ns_wasm_i64leb(&alloc, -1);
    ns_wasm_u8(&alloc, NS_WASM_I32_EQ);
    ns_wasm_u8(&alloc, NS_WASM_IF); ns_wasm_u8(&alloc, NS_WASM_BTVOID);
    ns_wasm_u8(&alloc, NS_WASM_UNREACHABLE);
    ns_wasm_u8(&alloc, NS_WASM_END);
    ns_wasm_u8(&alloc, NS_WASM_END);
    ns_wasm_u8(&alloc, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&alloc, 1);
    ns_wasm_u8(&alloc, NS_WASM_GLOBAL_GET); ns_wasm_u32leb(&alloc, high_global);
    ns_wasm_u8(&alloc, NS_WASM_I32_LT_U);
    ns_wasm_u8(&alloc, NS_WASM_IF); ns_wasm_u8(&alloc, NS_WASM_BTVOID);
    ns_wasm_u8(&alloc, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&alloc, 2);
    ns_wasm_u8(&alloc, NS_WASM_GLOBAL_GET); ns_wasm_u32leb(&alloc, high_global);
    ns_wasm_u8(&alloc, NS_WASM_I32_LT_U);
    ns_wasm_u8(&alloc, NS_WASM_IF); ns_wasm_u8(&alloc, NS_WASM_BTVOID);
    ns_wasm_u8(&alloc, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&alloc, 2);
    ns_wasm_u8(&alloc, NS_WASM_LOCAL_SET); ns_wasm_u32leb(&alloc, 3);
    ns_wasm_u8(&alloc, NS_WASM_ELSE);
    ns_wasm_u8(&alloc, NS_WASM_GLOBAL_GET); ns_wasm_u32leb(&alloc, high_global);
    ns_wasm_u8(&alloc, NS_WASM_LOCAL_SET); ns_wasm_u32leb(&alloc, 3);
    ns_wasm_u8(&alloc, NS_WASM_END);
    ns_wasm_u8(&alloc, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&alloc, 3);
    ns_wasm_u8(&alloc, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&alloc, 1);
    ns_wasm_u8(&alloc, NS_WASM_I32_GT_U);
    ns_wasm_u8(&alloc, NS_WASM_IF); ns_wasm_u8(&alloc, NS_WASM_BTVOID);
    ns_wasm_u8(&alloc, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&alloc, 1);
    ns_wasm_u8(&alloc, NS_WASM_I32_CONST); ns_wasm_i64leb(&alloc, 0);
    ns_wasm_u8(&alloc, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&alloc, 3);
    ns_wasm_u8(&alloc, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&alloc, 1);
    ns_wasm_u8(&alloc, NS_WASM_I32_SUB);
    ns_wasm_u8(&alloc, NS_WASM_MISC_PREFIX); ns_wasm_u32leb(&alloc, NS_WASM_MEMORY_FILL); ns_wasm_u32leb(&alloc, 0);
    ns_wasm_u8(&alloc, NS_WASM_END);
    ns_wasm_u8(&alloc, NS_WASM_END);
    ns_wasm_u8(&alloc, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&alloc, 2);
    ns_wasm_u8(&alloc, NS_WASM_GLOBAL_GET); ns_wasm_u32leb(&alloc, high_global);
    ns_wasm_u8(&alloc, NS_WASM_I32_GT_U);
    ns_wasm_u8(&alloc, NS_WASM_IF); ns_wasm_u8(&alloc, NS_WASM_BTVOID);
    ns_wasm_u8(&alloc, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&alloc, 2);
    ns_wasm_u8(&alloc, NS_WASM_GLOBAL_SET); ns_wasm_u32leb(&alloc, high_global);
    ns_wasm_u8(&alloc, NS_WASM_END);
    ns_wasm_u8(&alloc, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&alloc, 1);
    ns_wasm_u8(&alloc, NS_WASM_END);
    ns_wasm_u32leb(&sec, (u32)ns_array_length(alloc));
    for (u32 i = 0; i < (u32)ns_array_length(alloc); ++i) ns_array_push(sec, alloc[i]);
    ns_array_free(alloc);

    // __ns_init calls top-level module initialization exactly once per instance.
    u8 *init = ns_null;
    ns_wasm_u32leb(&init, 0);
    ns_wasm_u8(&init, NS_WASM_GLOBAL_GET); ns_wasm_u32leb(&init, init_global);
    ns_wasm_u8(&init, NS_WASM_I32_EQZ);
    ns_wasm_u8(&init, NS_WASM_IF); ns_wasm_u8(&init, NS_WASM_BTVOID);
    for (i32 fi = 0; fi < n_fns; ++fi) {
        if (ns_str_equals(ssa->fns[fi].name, ns_str_cstr("__module_init"))) {
            ns_wasm_u8(&init, NS_WASM_CALL);
            ns_wasm_u32leb(&init, (u32)(ns_array_length(ssa->imports) + fi));
            break;
        }
    }
    ns_wasm_u8(&init, NS_WASM_I32_CONST); ns_wasm_i64leb(&init, 1);
    ns_wasm_u8(&init, NS_WASM_GLOBAL_SET); ns_wasm_u32leb(&init, init_global);
    ns_wasm_u8(&init, NS_WASM_END);
    ns_wasm_u8(&init, NS_WASM_END);
    ns_wasm_u32leb(&sec, (u32)ns_array_length(init));
    for (u32 i = 0; i < (u32)ns_array_length(init); ++i) ns_array_push(sec, init[i]);
    ns_array_free(init);

    // __ns_str_compare(a, b): lexicographic comparison of UTF-8 byte strings.
    // Parameters are descriptor pointers. Locals 2..5 are index, lengths, and
    // the current byte difference.
    u8 *compare = ns_null;
    ns_wasm_u32leb(&compare, 1);
    ns_wasm_u32leb(&compare, 4);
    ns_wasm_u8(&compare, NS_WASM_I32);
    ns_wasm_u8(&compare, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&compare, 0);
    ns_wasm_u8(&compare, NS_WASM_I32_LOAD); ns_wasm_u32leb(&compare, 0); ns_wasm_u32leb(&compare, 4);
    ns_wasm_u8(&compare, NS_WASM_LOCAL_SET); ns_wasm_u32leb(&compare, 3);
    ns_wasm_u8(&compare, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&compare, 1);
    ns_wasm_u8(&compare, NS_WASM_I32_LOAD); ns_wasm_u32leb(&compare, 0); ns_wasm_u32leb(&compare, 4);
    ns_wasm_u8(&compare, NS_WASM_LOCAL_SET); ns_wasm_u32leb(&compare, 4);
    ns_wasm_u8(&compare, NS_WASM_I32_CONST); ns_wasm_i64leb(&compare, 0);
    ns_wasm_u8(&compare, NS_WASM_LOCAL_SET); ns_wasm_u32leb(&compare, 2);
    ns_wasm_u8(&compare, NS_WASM_BLOCK); ns_wasm_u8(&compare, NS_WASM_BTVOID);
    ns_wasm_u8(&compare, NS_WASM_LOOP); ns_wasm_u8(&compare, NS_WASM_BTVOID);
    ns_wasm_u8(&compare, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&compare, 2);
    ns_wasm_u8(&compare, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&compare, 3);
    ns_wasm_u8(&compare, NS_WASM_I32_GE_U);
    ns_wasm_u8(&compare, NS_WASM_BR_IF); ns_wasm_u32leb(&compare, 1);
    ns_wasm_u8(&compare, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&compare, 2);
    ns_wasm_u8(&compare, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&compare, 4);
    ns_wasm_u8(&compare, NS_WASM_I32_GE_U);
    ns_wasm_u8(&compare, NS_WASM_BR_IF); ns_wasm_u32leb(&compare, 1);
    ns_wasm_u8(&compare, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&compare, 0);
    ns_wasm_u8(&compare, NS_WASM_I32_LOAD); ns_wasm_u32leb(&compare, 0); ns_wasm_u32leb(&compare, 0);
    ns_wasm_u8(&compare, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&compare, 2);
    ns_wasm_u8(&compare, NS_WASM_I32_ADD);
    ns_wasm_u8(&compare, NS_WASM_I32_LOAD8_U); ns_wasm_u32leb(&compare, 0); ns_wasm_u32leb(&compare, 0);
    ns_wasm_u8(&compare, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&compare, 1);
    ns_wasm_u8(&compare, NS_WASM_I32_LOAD); ns_wasm_u32leb(&compare, 0); ns_wasm_u32leb(&compare, 0);
    ns_wasm_u8(&compare, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&compare, 2);
    ns_wasm_u8(&compare, NS_WASM_I32_ADD);
    ns_wasm_u8(&compare, NS_WASM_I32_LOAD8_U); ns_wasm_u32leb(&compare, 0); ns_wasm_u32leb(&compare, 0);
    ns_wasm_u8(&compare, NS_WASM_I32_SUB);
    ns_wasm_u8(&compare, NS_WASM_LOCAL_TEE); ns_wasm_u32leb(&compare, 5);
    ns_wasm_u8(&compare, NS_WASM_I32_EQZ);
    ns_wasm_u8(&compare, NS_WASM_IF); ns_wasm_u8(&compare, NS_WASM_BTVOID);
    ns_wasm_u8(&compare, NS_WASM_ELSE);
    ns_wasm_u8(&compare, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&compare, 5);
    ns_wasm_u8(&compare, NS_WASM_RETURN);
    ns_wasm_u8(&compare, NS_WASM_END);
    ns_wasm_u8(&compare, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&compare, 2);
    ns_wasm_u8(&compare, NS_WASM_I32_CONST); ns_wasm_i64leb(&compare, 1);
    ns_wasm_u8(&compare, NS_WASM_I32_ADD);
    ns_wasm_u8(&compare, NS_WASM_LOCAL_SET); ns_wasm_u32leb(&compare, 2);
    ns_wasm_u8(&compare, NS_WASM_BR); ns_wasm_u32leb(&compare, 0);
    ns_wasm_u8(&compare, NS_WASM_END);
    ns_wasm_u8(&compare, NS_WASM_END);
    ns_wasm_u8(&compare, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&compare, 3);
    ns_wasm_u8(&compare, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&compare, 4);
    ns_wasm_u8(&compare, NS_WASM_I32_SUB);
    ns_wasm_u8(&compare, NS_WASM_END);
    ns_wasm_u32leb(&sec, (u32)ns_array_length(compare));
    for (u32 i = 0; i < (u32)ns_array_length(compare); ++i) ns_array_push(sec, compare[i]);
    ns_array_free(compare);

    // __ns_alloc_pinned(size): bump allocate and raise floor_global so host structs survive scopes.
    u8 *alloc_pinned = ns_null;
    ns_wasm_u32leb(&alloc_pinned, 1);
    ns_wasm_u32leb(&alloc_pinned, 1);
    ns_wasm_u8(&alloc_pinned, NS_WASM_I32);
    ns_wasm_u8(&alloc_pinned, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&alloc_pinned, 0);
    ns_wasm_u8(&alloc_pinned, NS_WASM_CALL); ns_wasm_u32leb(&alloc_pinned, builtin_base);
    ns_wasm_u8(&alloc_pinned, NS_WASM_LOCAL_SET); ns_wasm_u32leb(&alloc_pinned, 1);
    ns_wasm_u8(&alloc_pinned, NS_WASM_GLOBAL_GET); ns_wasm_u32leb(&alloc_pinned, 0);
    ns_wasm_u8(&alloc_pinned, NS_WASM_GLOBAL_GET); ns_wasm_u32leb(&alloc_pinned, floor_global);
    ns_wasm_u8(&alloc_pinned, NS_WASM_I32_GT_U);
    ns_wasm_u8(&alloc_pinned, NS_WASM_IF); ns_wasm_u8(&alloc_pinned, NS_WASM_BTVOID);
    ns_wasm_u8(&alloc_pinned, NS_WASM_GLOBAL_GET); ns_wasm_u32leb(&alloc_pinned, 0);
    ns_wasm_u8(&alloc_pinned, NS_WASM_GLOBAL_SET); ns_wasm_u32leb(&alloc_pinned, floor_global);
    ns_wasm_u8(&alloc_pinned, NS_WASM_END);
    ns_wasm_u8(&alloc_pinned, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&alloc_pinned, 1);
    ns_wasm_u8(&alloc_pinned, NS_WASM_END);
    ns_wasm_u32leb(&sec, (u32)ns_array_length(alloc_pinned));
    for (u32 i = 0; i < (u32)ns_array_length(alloc_pinned); ++i) ns_array_push(sec, alloc_pinned[i]);
    ns_array_free(alloc_pinned);

    // __ns_pin(container, value, kind, size): raise floor_global to retain escaped values.
    u8 *pin = ns_null;
    ns_wasm_u32leb(&pin, 1);
    ns_wasm_u32leb(&pin, 3);
    ns_wasm_u8(&pin, NS_WASM_I32);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 0);
    ns_wasm_u8(&pin, NS_WASM_IF); ns_wasm_u8(&pin, NS_WASM_BTVOID);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 0);
    ns_wasm_u8(&pin, NS_WASM_GLOBAL_GET); ns_wasm_u32leb(&pin, scope_mark_global);
    ns_wasm_u8(&pin, NS_WASM_I32_GE_U);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 0);
    ns_wasm_u8(&pin, NS_WASM_GLOBAL_GET); ns_wasm_u32leb(&pin, floor_global);
    ns_wasm_u8(&pin, NS_WASM_I32_GE_U);
    ns_wasm_u8(&pin, NS_WASM_I32_AND);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 0);
    ns_wasm_u8(&pin, NS_WASM_GLOBAL_GET); ns_wasm_u32leb(&pin, 0);
    ns_wasm_u8(&pin, NS_WASM_I32_LT_U);
    ns_wasm_u8(&pin, NS_WASM_I32_AND);
    ns_wasm_u8(&pin, NS_WASM_IF); ns_wasm_u8(&pin, NS_WASM_BTVOID);
    ns_wasm_u8(&pin, NS_WASM_RETURN);
    ns_wasm_u8(&pin, NS_WASM_END);
    ns_wasm_u8(&pin, NS_WASM_END);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 2);
    ns_wasm_u8(&pin, NS_WASM_I32_CONST); ns_wasm_i64leb(&pin, 3);
    ns_wasm_u8(&pin, NS_WASM_I32_EQ);
    ns_wasm_u8(&pin, NS_WASM_IF); ns_wasm_u8(&pin, NS_WASM_BTVOID);
    ns_wasm_u8(&pin, NS_WASM_GLOBAL_GET); ns_wasm_u32leb(&pin, 0);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_SET); ns_wasm_u32leb(&pin, 4);
    ns_wasm_u8(&pin, NS_WASM_ELSE);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 2);
    ns_wasm_u8(&pin, NS_WASM_I32_CONST); ns_wasm_i64leb(&pin, 4);
    ns_wasm_u8(&pin, NS_WASM_I32_EQ);
    ns_wasm_u8(&pin, NS_WASM_IF); ns_wasm_u8(&pin, NS_WASM_BTVOID);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 1);
    ns_wasm_u8(&pin, NS_WASM_I32_EQZ);
    ns_wasm_u8(&pin, NS_WASM_IF); ns_wasm_u8(&pin, NS_WASM_BTVOID);
    ns_wasm_u8(&pin, NS_WASM_RETURN);
    ns_wasm_u8(&pin, NS_WASM_END);
    ns_wasm_u8(&pin, NS_WASM_GLOBAL_GET); ns_wasm_u32leb(&pin, 0);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_SET); ns_wasm_u32leb(&pin, 4);
    ns_wasm_u8(&pin, NS_WASM_ELSE);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 1);
    ns_wasm_u8(&pin, NS_WASM_I32_EQZ);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 1);
    ns_wasm_u8(&pin, NS_WASM_GLOBAL_GET); ns_wasm_u32leb(&pin, 0);
    ns_wasm_u8(&pin, NS_WASM_I32_GE_U);
    ns_wasm_u8(&pin, NS_WASM_I32_OR);
    ns_wasm_u8(&pin, NS_WASM_IF); ns_wasm_u8(&pin, NS_WASM_BTVOID);
    ns_wasm_u8(&pin, NS_WASM_RETURN);
    ns_wasm_u8(&pin, NS_WASM_END);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 2);
    ns_wasm_u8(&pin, NS_WASM_I32_EQZ);
    ns_wasm_u8(&pin, NS_WASM_IF); ns_wasm_u8(&pin, NS_WASM_BTVOID);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 1);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_SET); ns_wasm_u32leb(&pin, 4);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 3);
    ns_wasm_u8(&pin, NS_WASM_I32_CONST); ns_wasm_i64leb(&pin, 0);
    ns_wasm_u8(&pin, NS_WASM_I32_GT_S);
    ns_wasm_u8(&pin, NS_WASM_IF); ns_wasm_u8(&pin, NS_WASM_BTVOID);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 1);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 3);
    ns_wasm_u8(&pin, NS_WASM_I32_ADD);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_SET); ns_wasm_u32leb(&pin, 4);
    ns_wasm_u8(&pin, NS_WASM_END);
    ns_wasm_u8(&pin, NS_WASM_ELSE);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 2);
    ns_wasm_u8(&pin, NS_WASM_I32_CONST); ns_wasm_i64leb(&pin, 1);
    ns_wasm_u8(&pin, NS_WASM_I32_EQ);
    ns_wasm_u8(&pin, NS_WASM_IF); ns_wasm_u8(&pin, NS_WASM_BTVOID);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 1);
    ns_wasm_u8(&pin, NS_WASM_I32_CONST); ns_wasm_i64leb(&pin, 8);
    ns_wasm_u8(&pin, NS_WASM_I32_ADD);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_SET); ns_wasm_u32leb(&pin, 4);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 1);
    ns_wasm_u8(&pin, NS_WASM_I32_LOAD); ns_wasm_u32leb(&pin, 0); ns_wasm_u32leb(&pin, 0);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_SET); ns_wasm_u32leb(&pin, 5);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 1);
    ns_wasm_u8(&pin, NS_WASM_I32_LOAD); ns_wasm_u32leb(&pin, 0); ns_wasm_u32leb(&pin, 4);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_SET); ns_wasm_u32leb(&pin, 6);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 5);
    ns_wasm_u8(&pin, NS_WASM_I32_CONST); ns_wasm_i64leb(&pin, 0);
    ns_wasm_u8(&pin, NS_WASM_I32_NE);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 6);
    ns_wasm_u8(&pin, NS_WASM_I32_CONST); ns_wasm_i64leb(&pin, 0);
    ns_wasm_u8(&pin, NS_WASM_I32_GT_S);
    ns_wasm_u8(&pin, NS_WASM_I32_AND);
    ns_wasm_u8(&pin, NS_WASM_IF); ns_wasm_u8(&pin, NS_WASM_BTVOID);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 5);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 6);
    ns_wasm_u8(&pin, NS_WASM_I32_ADD);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_TEE); ns_wasm_u32leb(&pin, 6);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 4);
    ns_wasm_u8(&pin, NS_WASM_I32_GT_U);
    ns_wasm_u8(&pin, NS_WASM_IF); ns_wasm_u8(&pin, NS_WASM_BTVOID);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 6);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_SET); ns_wasm_u32leb(&pin, 4);
    ns_wasm_u8(&pin, NS_WASM_END);
    ns_wasm_u8(&pin, NS_WASM_END);
    ns_wasm_u8(&pin, NS_WASM_ELSE);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 2);
    ns_wasm_u8(&pin, NS_WASM_I32_CONST); ns_wasm_i64leb(&pin, 2);
    ns_wasm_u8(&pin, NS_WASM_I32_EQ);
    ns_wasm_u8(&pin, NS_WASM_IF); ns_wasm_u8(&pin, NS_WASM_BTVOID);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 1);
    ns_wasm_u8(&pin, NS_WASM_I32_CONST); ns_wasm_i64leb(&pin, 16);
    ns_wasm_u8(&pin, NS_WASM_I32_ADD);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_SET); ns_wasm_u32leb(&pin, 4);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 1);
    ns_wasm_u8(&pin, NS_WASM_I32_LOAD); ns_wasm_u32leb(&pin, 0); ns_wasm_u32leb(&pin, 0);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_SET); ns_wasm_u32leb(&pin, 5);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 1);
    ns_wasm_u8(&pin, NS_WASM_I32_LOAD); ns_wasm_u32leb(&pin, 0); ns_wasm_u32leb(&pin, 4);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_SET); ns_wasm_u32leb(&pin, 6);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 5);
    ns_wasm_u8(&pin, NS_WASM_I32_CONST); ns_wasm_i64leb(&pin, 0);
    ns_wasm_u8(&pin, NS_WASM_I32_NE);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 6);
    ns_wasm_u8(&pin, NS_WASM_I32_CONST); ns_wasm_i64leb(&pin, 0);
    ns_wasm_u8(&pin, NS_WASM_I32_GT_S);
    ns_wasm_u8(&pin, NS_WASM_I32_AND);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 3);
    ns_wasm_u8(&pin, NS_WASM_I32_CONST); ns_wasm_i64leb(&pin, 0);
    ns_wasm_u8(&pin, NS_WASM_I32_GT_S);
    ns_wasm_u8(&pin, NS_WASM_I32_AND);
    ns_wasm_u8(&pin, NS_WASM_IF); ns_wasm_u8(&pin, NS_WASM_BTVOID);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 5);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 6);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 3);
    ns_wasm_u8(&pin, NS_WASM_I32_MUL);
    ns_wasm_u8(&pin, NS_WASM_I32_ADD);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_TEE); ns_wasm_u32leb(&pin, 6);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 4);
    ns_wasm_u8(&pin, NS_WASM_I32_GT_U);
    ns_wasm_u8(&pin, NS_WASM_IF); ns_wasm_u8(&pin, NS_WASM_BTVOID);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 6);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_SET); ns_wasm_u32leb(&pin, 4);
    ns_wasm_u8(&pin, NS_WASM_END);
    ns_wasm_u8(&pin, NS_WASM_END);
    ns_wasm_u8(&pin, NS_WASM_ELSE);
    ns_wasm_u8(&pin, NS_WASM_GLOBAL_GET); ns_wasm_u32leb(&pin, 0);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_SET); ns_wasm_u32leb(&pin, 4);
    ns_wasm_u8(&pin, NS_WASM_END);
    ns_wasm_u8(&pin, NS_WASM_END);
    ns_wasm_u8(&pin, NS_WASM_END);
    ns_wasm_u8(&pin, NS_WASM_END);
    ns_wasm_u8(&pin, NS_WASM_END);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 4);
    ns_wasm_u8(&pin, NS_WASM_I32_CONST); ns_wasm_i64leb(&pin, 7);
    ns_wasm_u8(&pin, NS_WASM_I32_ADD);
    ns_wasm_u8(&pin, NS_WASM_I32_CONST); ns_wasm_i64leb(&pin, -8);
    ns_wasm_u8(&pin, NS_WASM_I32_AND);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_TEE); ns_wasm_u32leb(&pin, 4);
    ns_wasm_u8(&pin, NS_WASM_GLOBAL_GET); ns_wasm_u32leb(&pin, 0);
    ns_wasm_u8(&pin, NS_WASM_I32_GT_U);
    ns_wasm_u8(&pin, NS_WASM_IF); ns_wasm_u8(&pin, NS_WASM_BTVOID);
    ns_wasm_u8(&pin, NS_WASM_GLOBAL_GET); ns_wasm_u32leb(&pin, 0);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_SET); ns_wasm_u32leb(&pin, 4);
    ns_wasm_u8(&pin, NS_WASM_END);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 4);
    ns_wasm_u8(&pin, NS_WASM_GLOBAL_GET); ns_wasm_u32leb(&pin, floor_global);
    ns_wasm_u8(&pin, NS_WASM_I32_GT_U);
    ns_wasm_u8(&pin, NS_WASM_IF); ns_wasm_u8(&pin, NS_WASM_BTVOID);
    ns_wasm_u8(&pin, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&pin, 4);
    ns_wasm_u8(&pin, NS_WASM_GLOBAL_SET); ns_wasm_u32leb(&pin, floor_global);
    ns_wasm_u8(&pin, NS_WASM_END);
    ns_wasm_u8(&pin, NS_WASM_END);
    ns_wasm_u32leb(&sec, (u32)ns_array_length(pin));
    for (u32 i = 0; i < (u32)ns_array_length(pin); ++i) ns_array_push(sec, pin[i]);
    ns_array_free(pin);

    // __ns_scope_leave(packed_mark, value, size): reclaim unpinned scope temporaries.
    u8 *leave = ns_null;
    ns_wasm_u32leb(&leave, 1);
    ns_wasm_u32leb(&leave, 5);
    ns_wasm_u8(&leave, NS_WASM_I32);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 0);
    ns_wasm_u8(&leave, NS_WASM_I64_CONST); ns_wasm_i64leb(&leave, 32);
    ns_wasm_u8(&leave, NS_WASM_I64_SHR_U);
    ns_wasm_u8(&leave, NS_WASM_I32_WRAP_I64);
    ns_wasm_u8(&leave, NS_WASM_GLOBAL_SET); ns_wasm_u32leb(&leave, scope_mark_global);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 0);
    ns_wasm_u8(&leave, NS_WASM_I32_WRAP_I64);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_TEE); ns_wasm_u32leb(&leave, 3);
    ns_wasm_u8(&leave, NS_WASM_GLOBAL_GET); ns_wasm_u32leb(&leave, floor_global);
    ns_wasm_u8(&leave, NS_WASM_I32_GE_U);
    ns_wasm_u8(&leave, NS_WASM_IF); ns_wasm_u8(&leave, NS_WASM_BTVOID);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 3);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_SET); ns_wasm_u32leb(&leave, 4);
    ns_wasm_u8(&leave, NS_WASM_ELSE);
    ns_wasm_u8(&leave, NS_WASM_GLOBAL_GET); ns_wasm_u32leb(&leave, floor_global);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_SET); ns_wasm_u32leb(&leave, 4);
    ns_wasm_u8(&leave, NS_WASM_END);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 4);
    ns_wasm_u8(&leave, NS_WASM_GLOBAL_GET); ns_wasm_u32leb(&leave, 0);
    ns_wasm_u8(&leave, NS_WASM_I32_GE_U);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 4);
    ns_wasm_u8(&leave, NS_WASM_I32_EQZ);
    ns_wasm_u8(&leave, NS_WASM_I32_OR);
    ns_wasm_u8(&leave, NS_WASM_IF); ns_wasm_u8(&leave, NS_WASM_BTVOID);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 1);
    ns_wasm_u8(&leave, NS_WASM_RETURN);
    ns_wasm_u8(&leave, NS_WASM_END);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 2);
    ns_wasm_u8(&leave, NS_WASM_I32_EQZ);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 1);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 4);
    ns_wasm_u8(&leave, NS_WASM_I32_LT_U);
    ns_wasm_u8(&leave, NS_WASM_I32_OR);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 1);
    ns_wasm_u8(&leave, NS_WASM_GLOBAL_GET); ns_wasm_u32leb(&leave, 0);
    ns_wasm_u8(&leave, NS_WASM_I32_GE_U);
    ns_wasm_u8(&leave, NS_WASM_I32_OR);
    ns_wasm_u8(&leave, NS_WASM_IF); ns_wasm_u8(&leave, NS_WASM_BTVOID);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 4);
    ns_wasm_u8(&leave, NS_WASM_GLOBAL_SET); ns_wasm_u32leb(&leave, 0);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 1);
    ns_wasm_u8(&leave, NS_WASM_RETURN);
    ns_wasm_u8(&leave, NS_WASM_END);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 2);
    ns_wasm_u8(&leave, NS_WASM_I32_CONST); ns_wasm_i64leb(&leave, 0);
    ns_wasm_u8(&leave, NS_WASM_I32_GT_S);
    ns_wasm_u8(&leave, NS_WASM_IF); ns_wasm_u8(&leave, NS_WASM_BTVOID);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 1);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 2);
    ns_wasm_u8(&leave, NS_WASM_I32_ADD);
    ns_wasm_u8(&leave, NS_WASM_GLOBAL_GET); ns_wasm_u32leb(&leave, 0);
    ns_wasm_u8(&leave, NS_WASM_I32_LE_U);
    ns_wasm_u8(&leave, NS_WASM_IF); ns_wasm_u8(&leave, NS_WASM_BTVOID);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 4);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 1);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 2);
    ns_wasm_u8(&leave, NS_WASM_MISC_PREFIX); ns_wasm_u32leb(&leave, NS_WASM_MEMORY_COPY); ns_wasm_u32leb(&leave, 0); ns_wasm_u32leb(&leave, 0);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 4);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 2);
    ns_wasm_u8(&leave, NS_WASM_I32_ADD);
    ns_wasm_u8(&leave, NS_WASM_I32_CONST); ns_wasm_i64leb(&leave, 7);
    ns_wasm_u8(&leave, NS_WASM_I32_ADD);
    ns_wasm_u8(&leave, NS_WASM_I32_CONST); ns_wasm_i64leb(&leave, -8);
    ns_wasm_u8(&leave, NS_WASM_I32_AND);
    ns_wasm_u8(&leave, NS_WASM_GLOBAL_SET); ns_wasm_u32leb(&leave, 0);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 4);
    ns_wasm_u8(&leave, NS_WASM_RETURN);
    ns_wasm_u8(&leave, NS_WASM_END);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 1);
    ns_wasm_u8(&leave, NS_WASM_RETURN);
    ns_wasm_u8(&leave, NS_WASM_END);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 1);
    ns_wasm_u8(&leave, NS_WASM_I32_CONST); ns_wasm_i64leb(&leave, 8);
    ns_wasm_u8(&leave, NS_WASM_I32_ADD);
    ns_wasm_u8(&leave, NS_WASM_GLOBAL_GET); ns_wasm_u32leb(&leave, 0);
    ns_wasm_u8(&leave, NS_WASM_I32_LE_U);
    ns_wasm_u8(&leave, NS_WASM_IF); ns_wasm_u8(&leave, NS_WASM_BTVOID);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 1);
    ns_wasm_u8(&leave, NS_WASM_I32_LOAD); ns_wasm_u32leb(&leave, 0); ns_wasm_u32leb(&leave, 0);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_SET); ns_wasm_u32leb(&leave, 5);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 1);
    ns_wasm_u8(&leave, NS_WASM_I32_LOAD); ns_wasm_u32leb(&leave, 0); ns_wasm_u32leb(&leave, 4);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_TEE); ns_wasm_u32leb(&leave, 6);
    ns_wasm_u8(&leave, NS_WASM_I32_CONST); ns_wasm_i64leb(&leave, 0);
    ns_wasm_u8(&leave, NS_WASM_I32_LT_S);
    ns_wasm_u8(&leave, NS_WASM_IF); ns_wasm_u8(&leave, NS_WASM_BTVOID);
    ns_wasm_u8(&leave, NS_WASM_I32_CONST); ns_wasm_i64leb(&leave, 0);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_SET); ns_wasm_u32leb(&leave, 6);
    ns_wasm_u8(&leave, NS_WASM_END);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 4);
    ns_wasm_u8(&leave, NS_WASM_I32_CONST); ns_wasm_i64leb(&leave, 8);
    ns_wasm_u8(&leave, NS_WASM_I32_ADD);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_SET); ns_wasm_u32leb(&leave, 7);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 6);
    ns_wasm_u8(&leave, NS_WASM_I32_CONST); ns_wasm_i64leb(&leave, 0);
    ns_wasm_u8(&leave, NS_WASM_I32_GT_S);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 5);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 4);
    ns_wasm_u8(&leave, NS_WASM_I32_GE_U);
    ns_wasm_u8(&leave, NS_WASM_I32_AND);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 5);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 6);
    ns_wasm_u8(&leave, NS_WASM_I32_ADD);
    ns_wasm_u8(&leave, NS_WASM_GLOBAL_GET); ns_wasm_u32leb(&leave, 0);
    ns_wasm_u8(&leave, NS_WASM_I32_LE_U);
    ns_wasm_u8(&leave, NS_WASM_I32_AND);
    ns_wasm_u8(&leave, NS_WASM_IF); ns_wasm_u8(&leave, NS_WASM_BTVOID);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 7);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 5);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 6);
    ns_wasm_u8(&leave, NS_WASM_MISC_PREFIX); ns_wasm_u32leb(&leave, NS_WASM_MEMORY_COPY); ns_wasm_u32leb(&leave, 0); ns_wasm_u32leb(&leave, 0);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 7);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_SET); ns_wasm_u32leb(&leave, 5);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 7);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 6);
    ns_wasm_u8(&leave, NS_WASM_I32_ADD);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_SET); ns_wasm_u32leb(&leave, 7);
    ns_wasm_u8(&leave, NS_WASM_ELSE);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 6);
    ns_wasm_u8(&leave, NS_WASM_I32_CONST); ns_wasm_i64leb(&leave, 0);
    ns_wasm_u8(&leave, NS_WASM_I32_GT_S);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 5);
    ns_wasm_u8(&leave, NS_WASM_I32_CONST); ns_wasm_i64leb(&leave, 0);
    ns_wasm_u8(&leave, NS_WASM_I32_NE);
    ns_wasm_u8(&leave, NS_WASM_I32_AND);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 5);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 6);
    ns_wasm_u8(&leave, NS_WASM_I32_ADD);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 4);
    ns_wasm_u8(&leave, NS_WASM_I32_GT_U);
    ns_wasm_u8(&leave, NS_WASM_I32_AND);
    ns_wasm_u8(&leave, NS_WASM_IF); ns_wasm_u8(&leave, NS_WASM_BTVOID);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 1);
    ns_wasm_u8(&leave, NS_WASM_RETURN);
    ns_wasm_u8(&leave, NS_WASM_END);
    ns_wasm_u8(&leave, NS_WASM_END);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 4);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 5);
    ns_wasm_u8(&leave, NS_WASM_I32_STORE); ns_wasm_u32leb(&leave, 0); ns_wasm_u32leb(&leave, 0);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 4);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 6);
    ns_wasm_u8(&leave, NS_WASM_I32_STORE); ns_wasm_u32leb(&leave, 0); ns_wasm_u32leb(&leave, 4);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 7);
    ns_wasm_u8(&leave, NS_WASM_I32_CONST); ns_wasm_i64leb(&leave, 7);
    ns_wasm_u8(&leave, NS_WASM_I32_ADD);
    ns_wasm_u8(&leave, NS_WASM_I32_CONST); ns_wasm_i64leb(&leave, -8);
    ns_wasm_u8(&leave, NS_WASM_I32_AND);
    ns_wasm_u8(&leave, NS_WASM_GLOBAL_SET); ns_wasm_u32leb(&leave, 0);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 4);
    ns_wasm_u8(&leave, NS_WASM_RETURN);
    ns_wasm_u8(&leave, NS_WASM_END);
    ns_wasm_u8(&leave, NS_WASM_LOCAL_GET); ns_wasm_u32leb(&leave, 1);
    ns_wasm_u8(&leave, NS_WASM_END);
    ns_wasm_u32leb(&sec, (u32)ns_array_length(leave));
    for (u32 i = 0; i < (u32)ns_array_length(leave); ++i) ns_array_push(sec, leave[i]);
    ns_array_free(leave);

    u32 section_content_offset = (u32)ns_array_length(*out) + 1u +
                                 ns_wasm_u32leb_size((u32)ns_array_length(sec));
    for (i32 mi = first_mapping, ml = (i32)ns_array_length(*source_mappings); mi < ml; ++mi) {
        (*source_mappings)[mi].offset += section_content_offset;
    }
    ns_wasm_section(out, NS_WASM_SECT_CODE, sec);
    ns_array_free(sec);
}

static u8 *ns_wasm_prepare_data(ns_ssa_module *ssa, u32 *heap_start) {
    u8 *data = ns_null;
    ns_array_set_length(data, 1024);
    memset(data, 0, 1024);
    for (i32 fi = 0, fl = (i32)ns_array_length(ssa->fns); fi < fl; ++fi) {
        ns_ssa_fn *fn = &ssa->fns[fi];
        for (i32 ii = 0, il = (i32)ns_array_length(fn->insts); ii < il; ++ii) {
            ns_ssa_inst *inst = &fn->insts[ii];
            if (inst->op != NS_SSA_OP_CONST || !ns_type_is(inst->type, NS_TYPE_STRING)) continue;
            ns_str value = ns_str_unescape(inst->name);
            // Alignment bytes are part of the shipped module, too.
            while (ns_array_length(data) & 7u) ns_wasm_u8(&data, 0);
            u32 descriptor = (u32)ns_array_length(data);
            u32 bytes = descriptor + 8;
            ns_wasm_u32bytes(&data, bytes);
            ns_wasm_u32bytes(&data, (u32)value.len);
            for (i32 i = 0; i < value.len; ++i) ns_wasm_u8(&data, (u8)value.data[i]);
            inst->c = (i32)descriptor;
            ns_str_free(value);
        }
    }
    *heap_start = (u32)((ns_array_length(data) + 15u) & ~15u);
    return data;
}

static void ns_wasm_build_data_section(u8 **out, u8 *data) {
    if (ns_array_length(data) == 0) return;
    u8 *sec = ns_null;
    ns_wasm_u32leb(&sec, 1);
    ns_wasm_u32leb(&sec, 0);
    ns_wasm_u8(&sec, NS_WASM_I32_CONST);
    ns_wasm_i64leb(&sec, 0);
    ns_wasm_u8(&sec, NS_WASM_END);
    ns_wasm_u32leb(&sec, (u32)ns_array_length(data));
    for (u32 i = 0; i < (u32)ns_array_length(data); ++i) ns_array_push(sec, data[i]);
    ns_wasm_section(out, NS_WASM_SECT_DATA, sec);
    ns_array_free(sec);
}

static void ns_wasm_build_shader_custom_section(u8 **out, ns_ssa_module *ssa) {
    u8 *sec = ns_null;
    ns_wasm_name(&sec, "ns.shaders");
    ns_wasm_u32leb(&sec, 1);
    ns_wasm_u32leb(&sec, (u32)ns_array_length(ssa->shaders));
    for (i32 i = 0, l = (i32)ns_array_length(ssa->shaders); i < l; ++i) {
        ns_ssa_shader *shader = &ssa->shaders[i];
        ns_wasm_u32leb(&sec, shader->id);
        ns_wasm_u8(&sec, (u8)shader->stage);
        ns_wasm_u32leb(&sec, (u32)shader->name.len);
        for (i32 c = 0; c < shader->name.len; ++c) ns_wasm_u8(&sec, (u8)shader->name.data[c]);
        ns_wasm_u32leb(&sec, (u32)shader->wgsl.len);
        for (i32 c = 0; c < shader->wgsl.len; ++c) ns_wasm_u8(&sec, (u8)shader->wgsl.data[c]);
        ns_wasm_u32leb(&sec, (u32)shader->vertex_stride);
        ns_wasm_u32leb(&sec, (u32)ns_array_length(shader->vertex_offsets));
        for (i32 a = 0, al = (i32)ns_array_length(shader->vertex_offsets); a < al; ++a) {
            ns_wasm_u32leb(&sec, (u32)shader->vertex_offsets[a]);
            ns_wasm_u32leb(&sec, (u32)shader->vertex_sizes[a]);
        }
    }
    ns_wasm_section(out, 0, sec);
    ns_array_free(sec);
}

static void ns_wasm_build_source_mapping_url_section(u8 **out, ns_str map_url) {
    if (map_url.data == ns_null || map_url.len == 0) return;
    u8 *sec = ns_null;
    ns_wasm_name(&sec, "sourceMappingURL");
    ns_wasm_u32leb(&sec, (u32)map_url.len);
    for (i32 i = 0; i < map_url.len; ++i) ns_wasm_u8(&sec, (u8)map_url.data[i]);
    ns_wasm_section(out, 0, sec);
    ns_array_free(sec);
}

typedef struct {
    ns_str path;
    ns_str name;
    ns_str content;
} ns_wasm_source_file;

static void ns_wasm_str_append_cstr(ns_str *out, const char *text) {
    ns_str_append_len(out, text, (i32)strlen(text));
}

static void ns_wasm_base64_vlq(ns_str *out, i64 signed_value) {
    static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    u64 value = signed_value < 0 ? (((u64)(-signed_value) << 1u) | 1u)
                                 : ((u64)signed_value << 1u);
    do {
        u8 digit = (u8)(value & 31u);
        value >>= 5u;
        if (value != 0) digit |= 32u;
        ns_str_append_len(out, digits + digit, 1);
    } while (value != 0);
}

static ns_str ns_wasm_source_name(ns_str source_root, ns_str path) {
    i32 start = 0;
    if (source_root.data != ns_null && source_root.len > 0 && path.len > source_root.len &&
        ns_str_starts_with(path, source_root) &&
        (path.data[source_root.len] == '/' || path.data[source_root.len] == '\\')) {
        start = source_root.len + 1;
    }
    ns_str name = ns_str_null;
    for (i32 i = start; i < path.len; ++i) {
        i8 c = path.data[i] == '\\' ? '/' : path.data[i];
        ns_str_append_len(&name, &c, 1);
    }
    return name;
}

static i32 ns_wasm_source_index(ns_wasm_source_file **sources, ns_str source_root, ns_str path) {
    for (i32 i = 0, l = (i32)ns_array_length(*sources); i < l; ++i) {
        if (ns_str_equals((*sources)[i].path, path)) return i;
    }
    ns_wasm_source_file source = {
        .path = ns_str_concat(path, ns_str_cstr("")),
        .name = ns_wasm_source_name(source_root, path),
        .content = ns_os_read_file(path),
    };
    ns_array_push(*sources, source);
    return (i32)ns_array_length(*sources) - 1;
}

static ns_return_bool ns_wasm_write_source_map(ns_ssa_module *ssa, ns_str map_path,
                                                ns_str map_url, ns_str source_root,
                                                ns_wasm_source_mapping *mappings) {
    ns_wasm_source_file *sources = ns_null;
    for (i32 i = 0, l = (i32)ns_array_length(mappings); i < l; ++i) {
        i32 ast = mappings[i].ast;
        if (!ssa->ctx || ast <= 0 || ast >= (i32)ns_array_length(ssa->ctx->nodes)) continue;
        ns_code_loc loc = ns_ast_state_loc(ssa->ctx, ssa->ctx->nodes[ast].state);
        if (loc.f.data != ns_null && loc.f.len > 0) ns_wasm_source_index(&sources, source_root, loc.f);
    }

    ns_str json = ns_str_null;
    ns_wasm_str_append_cstr(&json, "{\"version\":3,\"file\":");
    ns_str generated_name = map_url;
    if (map_url.len > 4 && strncmp(map_url.data + map_url.len - 4, ".map", 4) == 0) {
        generated_name = ns_str_slice(map_url, 0, map_url.len - 4);
    }
    ns_str_append_json_string(&json, generated_name);
    ns_wasm_str_append_cstr(&json, ",\"sources\":[");
    for (i32 i = 0, l = (i32)ns_array_length(sources); i < l; ++i) {
        if (i > 0) ns_str_append_len(&json, ",", 1);
        ns_str_append_json_string(&json, sources[i].name);
    }
    ns_wasm_str_append_cstr(&json, "],\"sourcesContent\":[");
    for (i32 i = 0, l = (i32)ns_array_length(sources); i < l; ++i) {
        if (i > 0) ns_str_append_len(&json, ",", 1);
        if (sources[i].content.data == ns_null) ns_wasm_str_append_cstr(&json, "null");
        else ns_str_append_json_string(&json, sources[i].content);
    }
    ns_wasm_str_append_cstr(&json, "],\"names\":[],\"mappings\":\"");

    i64 previous_generated = 0;
    i64 previous_source = 0;
    i64 previous_line = 0;
    i64 previous_column = 0;
    i32 last_source = -1, last_line = -1, last_column = -1;
    u32 last_offset = 0;
    ns_bool wrote_segment = false;
    for (i32 i = 0, l = (i32)ns_array_length(mappings); i < l; ++i) {
        i32 ast = mappings[i].ast;
        if (!ssa->ctx || ast <= 0 || ast >= (i32)ns_array_length(ssa->ctx->nodes)) continue;
        ns_code_loc loc = ns_ast_state_loc(ssa->ctx, ssa->ctx->nodes[ast].state);
        if (loc.f.data == ns_null || loc.f.len == 0 || loc.l <= 0) continue;
        i32 source = ns_wasm_source_index(&sources, source_root, loc.f);
        i32 line = loc.l - 1;
        i32 column = loc.o < 0 ? 0 : loc.o;
        if (wrote_segment && source == last_source && line == last_line && column == last_column) continue;
        if (wrote_segment && mappings[i].offset <= last_offset) continue;
        if (wrote_segment) ns_str_append_len(&json, ",", 1);
        ns_wasm_base64_vlq(&json, (i64)mappings[i].offset - previous_generated);
        ns_wasm_base64_vlq(&json, (i64)source - previous_source);
        ns_wasm_base64_vlq(&json, (i64)line - previous_line);
        ns_wasm_base64_vlq(&json, (i64)column - previous_column);
        previous_generated = mappings[i].offset;
        previous_source = source;
        previous_line = line;
        previous_column = column;
        last_source = source;
        last_line = line;
        last_column = column;
        last_offset = mappings[i].offset;
        wrote_segment = true;
    }
    ns_wasm_str_append_cstr(&json, "\"}\n");

    ns_str temporary = ns_str_concat(map_path, ns_str_cstr(".tmp"));
    FILE *file = fopen(temporary.data, "wb");
    ns_return_bool result;
    if (!file) {
        result = ns_return_error(bool, ns_code_loc_nil, NS_ERR_RUNTIME, "failed to open wasm source map output file");
    } else {
        szt written = fwrite(json.data, 1, (szt)json.len, file);
        fclose(file);
        if (written != (szt)json.len || rename(temporary.data, map_path.data) != 0) {
            result = ns_return_error(bool, ns_code_loc_nil, NS_ERR_RUNTIME, "failed to write wasm source map");
        } else {
            result = ns_return_ok(bool, true);
        }
    }
    if (ns_return_is_error(result)) remove(temporary.data);

    if (generated_name.data != map_url.data) ns_str_free(generated_name);
    for (i32 i = 0, l = (i32)ns_array_length(sources); i < l; ++i) {
        ns_str_free(sources[i].path);
        ns_str_free(sources[i].name);
        ns_str_free(sources[i].content);
    }
    ns_array_free(sources);
    ns_array_free(json.data);
    ns_str_free(temporary);
    return result;
}

// ──────────────────────────────────────────────────────────────────────────
// Public API
// ──────────────────────────────────────────────────────────────────────────

static ns_bool ns_wasm_supported_module(ns_str module) {
    return ns_str_equals(module, ns_str_cstr("std")) ||
           ns_str_equals(module, ns_str_cstr("http")) ||
           ns_str_equals(module, ns_str_cstr("web")) ||
           ns_str_equals(module, ns_str_cstr("audio")) ||
           ns_str_equals(module, ns_str_cstr("compress")) ||
           ns_str_equals(module, ns_str_cstr("gpu")) ||
           ns_str_equals(module, ns_str_cstr("io")) ||
           ns_str_equals(module, ns_str_cstr("net")) ||
           ns_str_equals(module, ns_str_cstr("os")) ||
           ns_str_equals(module, ns_str_cstr("shader")) ||
           ns_str_equals(module, ns_str_cstr("ui")) ||
           ns_str_equals(module, ns_str_cstr("wasm")) ||
           ns_str_equals(module, ns_str_cstr("view"));
}

static ns_bool ns_wasm_name_in(ns_str name, const char *names) {
    const char *begin = names;
    while (*begin) {
        const char *end = strchr(begin, '|');
        if (!end) end = begin + strlen(begin);
        if (name.len == end - begin && strncmp(name.data, begin, (szt)name.len) == 0) return true;
        begin = *end ? end + 1 : end;
    }
    return false;
}

static ns_bool ns_wasm_supported_import(ns_str module, ns_str name) {
    if (ns_str_equals(module, ns_str_cstr("http"))) {
        return ns_wasm_name_in(name, "http_fetch_start|http_fetch_status|http_fetch_body|http_fetch_release");
    }
    if (ns_str_equals(module, ns_str_cstr("web"))) {
        return ns_wasm_name_in(name, "web_download_text|web_page_visible");
    }
    if (ns_str_equals(module, ns_str_cstr("std"))) {
        return ns_wasm_name_in(name,
            "print|sqrt|sin|cos|tan|asin|acos|atan2|floor|ceil|exp|exp2|log2|pow|f32_bits|f32_from_bits|fp4_bits|fp4_from_bits|ftos|stof|itos|stoi|substr|unescape|utf8_len|"
            "open|close|read|write");
    }
    if (ns_str_equals(module, ns_str_cstr("audio"))) {
        return ns_wasm_name_in(name,
            "audio_init|audio_shutdown|audio_load|audio_load_music|audio_load_sfx|audio_unload|"
            "audio_play|audio_pause|audio_resume|audio_stop|audio_stop_all|"
            "audio_set_volume|audio_set_master_volume|audio_is_playing|"
            "audio_duration|audio_position|audio_seek|audio_last_error");
    }
    if (ns_str_equals(module, ns_str_cstr("wasm"))) {
        return ns_wasm_name_in(name, "strcat|ftos|itos|utos|btos");
    }
    if (ns_str_equals(module, ns_str_cstr("os"))) {
        return ns_wasm_name_in(name,
            "os_platform|os_time|os_time_ms|os_date_now|os_path_kind|os_file_size|os_read_file|os_read_file_bytes|"
            "os_write_file_atomic|os_write_file_bytes_atomic|os_dir_scan|os_dir_scan_limit|"
            "os_dir_scan_cancel|os_entry_size|os_entry_name|os_entry_path|os_entry_depth|os_entry_parent|os_entry_is_dir|"
            "os_watch_start|os_watch_poll|os_watch_stop|os_open_folder_dialog|os_cwd|"
            "os_env|os_make_dirs|os_launch_ns_project");
    }
    if (ns_str_equals(module, ns_str_cstr("net"))) {
        return ns_wasm_name_in(name,
            "net_tcp_listen_local|net_tcp_accept|net_set_nonblocking|net_udp_bind|net_udp_bind_reuse|"
            "net_udp_socket|net_udp_set_broadcast|net_recv_try|net_udp_recv|net_buf_read|"
            "net_udp_sender_address_byte|net_udp_sender_port|net_send_str|net_udp_reply_bytes|"
            "net_udp_send_bytes|net_close|net_datagram_open|net_datagram_port|net_datagram_send|"
            "net_datagram_recv|net_endpoint|net_wait_read|net_clock_ms|net_random_bytes|net_move|net_equal|"
            "net_digest|net_aes_ctr|net_browser|net_rtc_open|net_rtc_ready|net_rtc_peer|"
            "net_rtc_send|net_rtc_recv|net_rtc_close");
    }
    if (ns_str_equals(module, ns_str_cstr("compress"))) {
        return ns_wasm_name_in(name,
            "compress_gzip_bound|compress_gzip_decoded_size|compress_gzip_deflate|compress_gzip_inflate|"
            "compress_zlib_bound|compress_zlib_deflate|compress_zlib_inflate|"
            "compress_msdf_bound|compress_msdf_encode|compress_msdf_decode");
    }
    if (ns_str_equals(module, ns_str_cstr("io"))) {
        return ns_wasm_name_in(name,
            "io_load_image|io_load_image_bytes|io_image_destroy|io_image_copy_data|io_save_image|io_glb_read|io_glb_valid|io_glb_json_size|io_glb_data_size|"
            "io_glb_copy_json|io_glb_copy_data|io_glb_image_count|io_glb_image_width|io_glb_image_height|io_glb_copy_image|"
            "io_glb_destroy|io_glb_mesh_read|io_glb_mesh_valid|"
            "io_glb_mesh_vertex_count|io_glb_mesh_index_count|io_glb_mesh_image_width|"
            "io_glb_mesh_image_height|io_glb_mesh_copy_positions|io_glb_mesh_copy_normals|"
            "io_glb_mesh_copy_texcoords|io_glb_mesh_copy_joints|io_glb_mesh_copy_weights|"
            "io_glb_mesh_copy_indices|io_glb_mesh_copy_image|io_glb_mesh_destroy");
    }
    if (ns_str_equals(module, ns_str_cstr("shader"))) {
        return ns_wasm_name_in(name,
            "shader_transpile|shader_transpile_stage|shader_entry|shader_vertex_stride|"
            "shader_vertex_attr_count|shader_vertex_attr_offset|shader_vertex_attr_size|"
            "shader_host_bind|shader_host_root|shader_host_invocation|shader_host_swap|shader_host_release");
    }
    if (ns_str_equals(module, ns_str_cstr("view"))) {
        return ns_wasm_name_in(name,
            "view_create|view_create_no_title|view_run|view_close|view_capture_require|view_on_scroll|"
            "view_on_resize|view_on_mouse_move|view_on_mouse_btn|view_on_key_action|view_is_key_pressed|"
            "view_take_key_press|view_clear_key_presses|view_gamepad_count|view_gamepad_connected|"
            "view_gamepad_axis|view_gamepad_button|view_gamepad_button_pressed|"
            "view_take_gamepad_button_press|view_on_pointer_event|view_on_tool_action|"
            "view_on_gesture|view_input_count|view_input_at|view_gesture|view_is_active|view_input_pending|"
            "view_input_reset|view_get_clipboard|view_set_clipboard|view_request_frame|"
            "view_request_frame_after|view_set_frame_per_second|view_set_safe_area|"
            "view_set_title|view_set_app_name|view_set_cursor|view_set_fullscreen|"
            "view_titlebar_height|view_titlebar_inset_left|view_titlebar_inset_right|"
            "view_set_titlebar_height|view_titlebar_clear_rects|view_titlebar_add_no_drag|"
            "view_titlebar_hovered_button|view_titlebar_pressed_button|"
            "view_window_minimize|view_window_toggle_maximize|view_window_is_maximized|view_window_is_fullscreen|"
            "view_immersive_supported|view_immersive_request|view_immersive_status|view_immersive_eye|view_immersive_value|"
            "view_hands_start|view_hands_stop|view_hands_snapshot|view_hand_tracked|view_hand_joint_tracked|view_hand_joint_position");
    }
    if (ns_str_equals(module, ns_str_cstr("gpu"))) {
        return ns_wasm_name_in(name,
            "gpu_texture_new|gpu_texture_new_2d|"
            "gpu_texture_none|gpu_texture_valid|gpu_texture_bytes|gpu_texture_update|gpu_texture_update_all|"
            "gpu_texture_release|gpu_sampler_new|gpu_sampler_valid|gpu_sampler_release|gpu_render_state_new|"
            "gpu_render_state_bind|gpu_memory_alloc|gpu_memory_valid|gpu_memory_at|gpu_memory_write|gpu_frame_write|"
            "gpu_memory_read|gpu_memory_free|gpu_shader_graphics|gpu_shader_compute|gpu_shader_valid|"
            "gpu_shader_bind|gpu_shader_release|gpu_pass_begin_target|gpu_request_device|gpu_request_default_device|gpu_destroy_device|"
            "gpu_shader_target|gpu_set_viewport|gpu_set_scissor|gpu_commit|gpu_wait_idle|gpu_set_hud|"
            "gpu_fx_supported|gpu_fx_create|gpu_fx_encode|gpu_fx_destroy|gpu_caps|gpu_storage_slot_count|gpu_malloc|gpu_free|gpu_write|gpu_stage_read|gpu_read|gpu_frame_alloc|gpu_texture_create|gpu_texture_create_msaa|"
            "gpu_texture_upload|gpu_texture_format_supported|gpu_texture_generate_mipmaps|gpu_texture_copy_from_buffer|gpu_texture_destroy|gpu_sampler_create|gpu_sampler_destroy|"
            "gpu_shader_graphics_create|gpu_shader_compute_create|gpu_shader_destroy|gpu_state_create|gpu_state_stencil|"
            "gpu_pipeline_set_concurrency|gpu_pipeline_prewarm_compute|gpu_pipeline_prewarm_graphics|"
            "gpu_pipeline_prewarm_pass|gpu_pipeline_prewarm_screen|gpu_pipeline_status|gpu_pipeline_is_ready|"
            "gpu_pipeline_ready|gpu_pipeline_total|gpu_pipeline_completed|gpu_pipeline_pending|"
            "gpu_pipeline_failed|gpu_pipeline_progress|gpu_pipeline_error|"
            "gpu_pipeline_profile_enable|gpu_pipeline_profile_reset|gpu_pipeline_profile_count|"
            "gpu_pipeline_profile_name|gpu_pipeline_profile_compile_ms|gpu_pipeline_profile_wait_ms|"
            "gpu_pipeline_profile_metric|gpu_pipeline_profile_report|"
            "gpu_pass_begin|gpu_pass_begin_layer|gpu_pass_begin_msaa|gpu_screen_pass_begin|gpu_screen_pass_begin_depth|gpu_pass_end|gpu_set_shader|gpu_set_state|gpu_set_stencil_ref|gpu_set_root|"
            "gpu_set_root_data|gpu_set_storage|gpu_set_storage_at|gpu_set_texture_table|gpu_draw_vertices|gpu_draw_indexed|gpu_draw_indirect|gpu_draw_indexed_indirect|gpu_dispatch|"
            "gpu_dispatch_indirect|gpu_signal_after|gpu_wait_before|gpu_pixel_format_size|"
            "gpu_pixel_format_row_pitch|gpu_pixel_format_surface_pitch");
    }
    if (ns_str_equals(module, ns_str_cstr("ui"))) {
        // Every ui entry point lib/src/ui.c and lib/wasm/ implement.
        return ns_wasm_name_in(name,
            // renderer lifecycle and frames
            "ui_renderer_create|ui_renderer_destroy|ui_resize|ui_resize_to|"
            "ui_request_render|ui_request_render_after|ui_begin_frame|ui_flush|ui_flush_overlay|"
            // font faces
            "ui_load_font|ui_load_font_file|ui_set_font_path|ui_load_builtin_font|"
            "ui_load_chinese_font|ui_load_builtin_chinese_font|"
            // canvas, safe area and layout
            "ui_canvas_width|ui_canvas_height|ui_surface_width|ui_surface_height|"
            "ui_safe_rect|ui_surface_rect|ui_safe_area|ui_safe_area_enabled|"
            "ui_set_safe_area_enabled|ui_set_safe_area_insets|ui_reset_safe_area_insets|"
            "ui_content_x|ui_content_y|ui_surface_x|ui_surface_y|ui_layout|"
            // immersive gaze; a canvas has no head pose, so it reports inactive
            "ui_hud_gaze_active|ui_hud_gaze_x|ui_hud_gaze_y|"
            // 3D panel: a canvas has no perspective, so it maps affinely
            "ui_set_panel|ui_clear_panel|ui_panel_touch_update|"
            // image atlases
            "ui_atlas_load|ui_atlas_mask|ui_atlas_mask_raw|ui_atlas_adopt|ui_atlas_destroy|ui_atlas_width|ui_atlas_height|"
            "ui_atlas_draw|ui_atlas_draw_region|"
            "ui_preview_load|ui_preview_release|ui_preview_width|ui_preview_height|ui_preview_draw|"
            // shapes
            "ui_fill_rect|ui_fill_gradient_rect|ui_fill_round_rect|ui_fill_round_rect_per_corner|ui_fill_surface|"
            "ui_fill_triangle|ui_fill_triangle_colors|ui_fill_arc|ui_fill_ring_sector|ui_fill_circle|"
            "ui_stroke_rect|ui_stroke_round_rect|ui_stroke_round_rect_per_corner|"
            "ui_stroke_circle|ui_stroke_line|ui_stroke_polyline|"
            // clipping and retained rectangle batches
            "ui_push_clip|ui_push_clip_round|ui_pop_clip|ui_rect_clipped|ui_pixel_scale|ui_set_pixel_snap|ui_pixel_snap|ui_set_pixel_scale|"
            "ui_rect_batch_create|ui_rect_batch_destroy|ui_rect_batch_begin|"
            "ui_rect_batch_add|ui_rect_batch_add_smooth|ui_rect_batch_add_text|ui_rect_batch_end|ui_rect_batch_draw|"
            "ui_rect_batch_draw_at|ui_rect_batch_draw_scaled|ui_rect_batch_vertex_count|"
            "ui_rect_batch_draw_range|ui_begin_plane|ui_end_plane|ui_set_plane_focus|"
            "ui_begin_overlay|ui_end_overlay|ui_begin_world|ui_end_world|"
            // text
            "ui_draw_text|ui_draw_text_scaled|ui_draw_text_arc|ui_draw_text_wrapped|ui_draw_text_vertical|"
            "ui_text_line_height|ui_text_v_center_y|ui_text_width|ui_text_index_at_x|"
            "ui_text_prefix_width|ui_measure_text|ui_mono_char_width|"
            "ui_text_vertical_column_count|ui_text_vertical_max_run|"
            "ui_text_vertical_column_width|ui_text_vertical_size|"
            // colours
            "ui_pack_color|ui_pack_rgba_floats|"
            // immediate-mode widgets
            "ui_input_empty|ui_theme_empty|ui_widgets_create|ui_widgets_destroy|"
            "ui_widgets_set_light|ui_widgets_begin_frame|ui_widgets_begin_view|"
            "ui_widgets_end_frame|ui_widgets_mouse_x|ui_widgets_mouse_y|"
            "ui_button|ui_slider|ui_slider_rect|ui_slider_id|"
            "ui_color_picker|ui_color_picker_rect|ui_color_picker_id|ui_hit_region|"
            "ui_is_mouse_down|ui_is_mouse_pressed|ui_is_escape_pressed|"
            "ui_is_enter_pressed|ui_has_keyboard_focus|"
            // selectable read-only labels
            "ui_text_sel_create|ui_text_sel_clear|ui_text_sel_has|ui_text_sel_lo|"
            "ui_text_sel_hi|ui_text_sel_slice|ui_text_sel_interact|ui_draw_text_sel|"
            "ui_text_sel_copy");
    }
    return false;
}

static ns_bool ns_wasm_portable_use(ns_str module) {
    // simd and nn are pure Nanoscript and carry no native imports of their own;
    // browser-safe services are implemented by the generated JavaScript
    // middleware.
    return ns_wasm_supported_module(module) || ns_str_equals(module, ns_str_cstr("simd")) ||
           ns_str_equals(module, ns_str_cstr("json")) ||
           ns_str_equals(module, ns_str_cstr("ui_icons")) ||
           ns_str_equals(module, ns_str_cstr("net_wire")) ||
           ns_str_equals(module, ns_str_cstr("net_rudp")) ||
           ns_str_equals(module, ns_str_cstr("net_mesh")) ||
           ns_str_equals(module, ns_str_cstr("nn")) ||
           ns_str_equals(module, ns_str_cstr("font")) ||
           ns_str_equals(module, ns_str_cstr("nsfont"));
}

static ns_bool ns_wasm_unsupported_type(ns_type type) {
    return ns_type_is(type, NS_TYPE_ANY) || ns_type_is(type, NS_TYPE_DICT) ||
           ns_type_is(type, NS_TYPE_SET) || ns_type_is(type, NS_TYPE_TASK) ||
           ns_type_is(type, NS_TYPE_BLOCK) || ns_type_is(type, NS_TYPE_FN) ||
           ns_type_is(type, NS_TYPE_UNION);
}

static ns_bool ns_wasm_emittable_op(ns_ssa_op op) {
    switch (op) {
    case NS_SSA_OP_UNDEF: case NS_SSA_OP_CONST: case NS_SSA_OP_PARAM:
    case NS_SSA_OP_COPY: case NS_SSA_OP_PHI: case NS_SSA_OP_CAST:
    case NS_SSA_OP_CALL: case NS_SSA_OP_ARG: case NS_SSA_OP_GLOBAL_GET:
    case NS_SSA_OP_GLOBAL_SET: case NS_SSA_OP_ALLOC: case NS_SSA_OP_CLONE: case NS_SSA_OP_LOAD:
    case NS_SSA_OP_STORE: case NS_SSA_OP_ARRAY_NEW: case NS_SSA_OP_ARRAY_STORE:
    case NS_SSA_OP_SCOPE_ENTER: case NS_SSA_OP_SCOPE_LEAVE: case NS_SSA_OP_PIN:
    case NS_SSA_OP_INDEX: case NS_SSA_OP_NEG: case NS_SSA_OP_NOT:
    case NS_SSA_OP_ADD: case NS_SSA_OP_SUB: case NS_SSA_OP_MUL:
    case NS_SSA_OP_DIV: case NS_SSA_OP_MOD: case NS_SSA_OP_SHL:
    case NS_SSA_OP_SHR: case NS_SSA_OP_BAND: case NS_SSA_OP_BOR:
    case NS_SSA_OP_BXOR: case NS_SSA_OP_AND: case NS_SSA_OP_OR:
    case NS_SSA_OP_EQ: case NS_SSA_OP_NE: case NS_SSA_OP_LT:
    case NS_SSA_OP_LE: case NS_SSA_OP_GT: case NS_SSA_OP_GE:
    case NS_SSA_OP_ASSERT: case NS_SSA_OP_BR: case NS_SSA_OP_JMP:
    case NS_SSA_OP_RET:
        return true;
    default:
        return false;
    }
}

static ns_bool ns_wasm_is_shader_fn(ns_ssa_module *ssa, ns_str name) {
    for (i32 i = 0, l = (i32)ns_array_length(ssa->shaders); i < l; ++i) {
        if (ns_str_equals(ssa->shaders[i].name, name)) return true;
    }
    return false;
}

static ns_bool ns_wasm_has_target(ns_ssa_module *ssa, ns_ssa_inst *call) {
    if (!ns_str_is_empty(call->module)) {
        for (i32 i = 0, l = (i32)ns_array_length(ssa->imports); i < l; ++i) {
            if (ns_str_equals(ssa->imports[i].module, call->module) && ns_str_equals(ssa->imports[i].name, call->name)) return true;
        }
        return false;
    }
    for (i32 i = 0, l = (i32)ns_array_length(ssa->fns); i < l; ++i) {
        if (ns_str_equals(ssa->fns[i].name, call->name)) return true;
    }
    return false;
}

static ns_return_bool ns_wasm_validate(ns_ssa_module *ssa) {
    static char message[512];
    if (ssa->ctx) {
        // Only the sections of this translation unit, the way the rest of the
        // compiler walks an AST context. One process compiles several manifest
        // targets into the same context, so scanning every node would reject a
        // browser target for a `use` that belongs to a native sibling.
        for (i32 i = ssa->ctx->section_begin; i < ssa->ctx->section_end; ++i) {
            ns_ast_t *node = &ssa->ctx->nodes[ssa->ctx->sections[i]];
            if (node->type != NS_AST_USE_STMT || ns_wasm_portable_use(node->use_stmt.lib.val)) continue;
            snprintf(message, sizeof(message), "wasm target does not support module `%.*s`.",
                     node->use_stmt.lib.val.len, node->use_stmt.lib.val.data);
            return ns_return_error(bool, ns_ast_state_loc(ssa->ctx, node->state), NS_ERR_EVAL, message);
        }
    }
    for (i32 i = 0, l = (i32)ns_array_length(ssa->imports); i < l; ++i) {
        if (!ns_wasm_supported_module(ssa->imports[i].module)) {
            snprintf(message, sizeof(message), "wasm target does not support module `%.*s`.",
                     ssa->imports[i].module.len, ssa->imports[i].module.data);
            return ns_return_error(bool, ns_code_loc_nil, NS_ERR_EVAL, message);
        }
    }
    for (i32 i = 0, l = (i32)ns_array_length(ssa->globals); i < l; ++i) {
        if (!ns_wasm_unsupported_type(ssa->globals[i].type)) continue;
        snprintf(message, sizeof(message), "wasm target does not support global `%.*s` with this type.",
                 ssa->globals[i].name.len, ssa->globals[i].name.data);
        return ns_return_error(bool, ns_code_loc_nil, NS_ERR_EVAL, message);
    }
    for (i32 fi = 0, fl = (i32)ns_array_length(ssa->fns); fi < fl; ++fi) {
        ns_ssa_fn *fn = &ssa->fns[fi];
        if (ns_wasm_unsupported_type(fn->ret)) {
            snprintf(message, sizeof(message), "wasm target does not support the result type of fn `%.*s`.",
                     fn->name.len, fn->name.data);
            return ns_return_error(bool, ns_code_loc_nil, NS_ERR_EVAL, message);
        }
        for (i32 pi = 0, pl = (i32)ns_array_length(fn->params); pi < pl; ++pi) {
            if (!ns_wasm_unsupported_type(fn->params[pi])) continue;
            snprintf(message, sizeof(message), "wasm target does not support parameter %d of fn `%.*s`.",
                     pi + 1, fn->name.len, fn->name.data);
            return ns_return_error(bool, ns_code_loc_nil, NS_ERR_EVAL, message);
        }
        u8 *types = ns_null, *unsigneds = ns_null;
        i32 value_count = ns_wasm_infer_types(fn, ssa->globals, (i32)ns_array_length(ssa->globals),
                                              &types, &unsigneds);
        for (i32 ii = 0, il = (i32)ns_array_length(fn->insts); ii < il; ++ii) {
            ns_ssa_inst *inst = &fn->insts[ii];
            ns_code_loc loc = inst->ast > 0 && ssa->ctx && inst->ast < (i32)ns_array_length(ssa->ctx->nodes)
                ? ns_ast_state_loc(ssa->ctx, ssa->ctx->nodes[inst->ast].state) : ns_code_loc_nil;
            if (ns_wasm_unsupported_type(inst->type)) {
                snprintf(message, sizeof(message), "wasm target does not support this value type in fn `%.*s`.",
                         fn->name.len, fn->name.data);
                ns_array_free(types); ns_array_free(unsigneds);
                return ns_return_error(bool, loc, NS_ERR_EVAL, message);
            }
            if (!ns_wasm_emittable_op(inst->op)) {
                snprintf(message, sizeof(message), "wasm target does not support `%.*s` in fn `%.*s`.",
                         ns_ssa_op_to_string(inst->op).len, ns_ssa_op_to_string(inst->op).data,
                         fn->name.len, fn->name.data);
                ns_array_free(types); ns_array_free(unsigneds);
                return ns_return_error(bool, loc, NS_ERR_EVAL, message);
            }
            if (inst->op == NS_SSA_OP_CALL && !ns_str_is_empty(inst->module) &&
                !ns_wasm_supported_import(inst->module, inst->name)) {
                snprintf(message, sizeof(message), "wasm target does not support import `%.*s.%.*s`.",
                         inst->module.len, inst->module.data, inst->name.len, inst->name.data);
                ns_array_free(types); ns_array_free(unsigneds);
                return ns_return_error(bool, loc, NS_ERR_EVAL, message);
            }
            if (inst->op == NS_SSA_OP_CALL && (!ns_wasm_has_target(ssa, inst) || ns_str_is_empty(inst->name))) {
                snprintf(message, sizeof(message), "wasm target cannot resolve direct call `%.*s` in fn `%.*s`.",
                         inst->name.len, inst->name.data, fn->name.len, fn->name.data);
                ns_array_free(types); ns_array_free(unsigneds);
                return ns_return_error(bool, loc, NS_ERR_EVAL, message);
            }
            if (inst->op == NS_SSA_OP_PARAM && inst->c < 0) {
                ns_bool direct_callee = false;
                for (i32 ci = 0; ci < il; ++ci) {
                    if (fn->insts[ci].op == NS_SSA_OP_CALL && fn->insts[ci].a == inst->dst) { direct_callee = true; break; }
                }
                if (!direct_callee) {
                    snprintf(message, sizeof(message), "wasm target cannot lower unresolved global or function value `%.*s`.",
                             inst->name.len, inst->name.data);
                    ns_array_free(types); ns_array_free(unsigneds);
                    return ns_return_error(bool, loc, NS_ERR_EVAL, message);
                }
            }
            if (inst->op == NS_SSA_OP_CONST && ns_type_is(inst->type, NS_TYPE_STRING) && inst->token.type != NS_TOKEN_STR_LITERAL) {
                ns_array_free(types); ns_array_free(unsigneds);
                return ns_return_error(bool, loc, NS_ERR_EVAL,
                                       "wasm target does not yet support interpolated strings; build the string from portable std operations.");
            }
            if (inst->op == NS_SSA_OP_MOD && inst->a >= 0 && inst->a < value_count &&
                (types[inst->a] == NS_WASM_F32 || types[inst->a] == NS_WASM_F64)) {
                ns_array_free(types); ns_array_free(unsigneds);
                return ns_return_error(bool, loc, NS_ERR_EVAL, "wasm target does not support floating-point remainder.");
            }
        }
        ns_array_free(types); ns_array_free(unsigneds);
    }
    return ns_return_ok(bool, true);
}

static ns_return_bool ns_wasm_emit_internal(ns_ssa_module *ssa, ns_str output_path,
                                            ns_str map_path, ns_str map_url,
                                            ns_str source_root, ns_bool check_only) {
    if (!ssa) {
        return ns_return_error(bool, ns_code_loc_nil, NS_ERR_SYNTAX, "null ssa module");
    }
    if (!check_only && ns_str_is_empty(output_path)) {
        return ns_return_error(bool, ns_code_loc_nil, NS_ERR_SYNTAX, "empty output path");
    }
    // Shader entry functions and shader-only helper functions (those that
    // directly or transitively call GPU-only `shader.*` device intrinsics) are
    // compiled ahead of time into the ns.shaders custom section. Excluding
    // their CPU SSA bodies and device-only shader imports keeps stage I/O and
    // device intrinsics out of the wasm32 host ABI without weakening
    // diagnostics if an entry point like `main` or `frame` ever calls one.
    ns_ssa_module host = *ssa;
    host.fns = ns_null;
    host.imports = ns_null;
    i32 total_fns = (i32)ns_array_length(ssa->fns);
    ns_bool *is_shader_only = total_fns > 0 ? (ns_bool *)ns_malloc((szt)total_fns * sizeof(ns_bool)) : ns_null;
    for (i32 i = 0; i < total_fns; ++i) {
        ns_ssa_fn *fn = &ssa->fns[i];
        ns_bool entry_root = ns_str_equals(fn->name, ns_str_cstr("main")) ||
                             ns_str_equals(fn->name, ns_str_cstr("frame")) ||
                             ns_str_equals(fn->name, ns_str_cstr("__ns_init"));
        is_shader_only[i] = ns_wasm_is_shader_fn(ssa, fn->name);
        if (!is_shader_only[i] && !entry_root && ns_array_length(ssa->shaders) > 0) {
            for (i32 ii = 0, il = (i32)ns_array_length(fn->insts); ii < il; ++ii) {
                ns_ssa_inst *inst = &fn->insts[ii];
                if (inst->op == NS_SSA_OP_CALL &&
                    ns_str_equals(inst->module, ns_str_cstr("shader")) &&
                    !ns_wasm_supported_import(inst->module, inst->name)) {
                    is_shader_only[i] = true;
                    break;
                }
            }
        }
    }
    ns_bool changed = true;
    while (changed && ns_array_length(ssa->shaders) > 0) {
        changed = false;
        for (i32 i = 0; i < total_fns; ++i) {
            if (is_shader_only[i]) continue;
            ns_ssa_fn *fn = &ssa->fns[i];
            if (ns_str_equals(fn->name, ns_str_cstr("main")) ||
                ns_str_equals(fn->name, ns_str_cstr("frame")) ||
                ns_str_equals(fn->name, ns_str_cstr("__ns_init"))) continue;
            for (i32 ii = 0, il = (i32)ns_array_length(fn->insts); ii < il; ++ii) {
                ns_ssa_inst *inst = &fn->insts[ii];
                if (inst->op != NS_SSA_OP_CALL || !ns_str_is_empty(inst->module)) continue;
                for (i32 j = 0; j < total_fns; ++j) {
                    if (is_shader_only[j] && ns_str_equals(ssa->fns[j].name, inst->name)) {
                        is_shader_only[i] = true;
                        changed = true;
                        break;
                    }
                }
                if (is_shader_only[i]) break;
            }
        }
    }
    for (i32 i = 0; i < total_fns; ++i) {
        if (!is_shader_only[i]) ns_array_push(host.fns, ssa->fns[i]);
    }
    if (is_shader_only) ns_free(is_shader_only);

    for (i32 i = 0, l = (i32)ns_array_length(ssa->imports); i < l; ++i) {
        ns_ssa_import imp = ssa->imports[i];
        if (ns_str_equals(imp.module, ns_str_cstr("shader")) &&
            !ns_wasm_supported_import(imp.module, imp.name) &&
            ns_array_length(ssa->shaders) > 0) {
            ns_bool used_by_host = false;
            for (i32 fi = 0, fl = (i32)ns_array_length(host.fns); fi < fl && !used_by_host; ++fi) {
                ns_ssa_fn *fn = &host.fns[fi];
                for (i32 ii = 0, il = (i32)ns_array_length(fn->insts); ii < il; ++ii) {
                    ns_ssa_inst *inst = &fn->insts[ii];
                    if (inst->op == NS_SSA_OP_CALL &&
                        ns_str_equals(inst->module, imp.module) &&
                        ns_str_equals(inst->name, imp.name)) {
                        used_by_host = true;
                        break;
                    }
                }
            }
            if (!used_by_host) continue;
        }
        ns_array_push(host.imports, imp);
    }

    ns_return_bool validation = ns_wasm_validate(&host);
    if (check_only || ns_return_is_error(validation)) {
        ns_array_free(host.fns);
        ns_array_free(host.imports);
        return validation;
    }

    i32 n_fns = (i32)ns_array_length(host.fns);
    i32 n_imports = (i32)ns_array_length(host.imports);
    u32 heap_start = 0;
    u8 *data = ns_wasm_prepare_data(&host, &heap_start);

    // Per-function type info (allocated in type section pass, freed at end)
    u8 **all_vtypes = (u8 **)ns_malloc((szt)n_fns * sizeof(u8 *));
    u8 **all_unsigneds = (u8 **)ns_malloc((szt)n_fns * sizeof(u8 *));
    i32  *all_nvals = (i32  *)ns_malloc((szt)n_fns * sizeof(i32));
    memset(all_vtypes, 0, (szt)n_fns * sizeof(u8 *));
    memset(all_unsigneds, 0, (szt)n_fns * sizeof(u8 *));
    memset(all_nvals,  0, (szt)n_fns * sizeof(i32));

    u8 *buf = ns_null;
    ns_wasm_source_mapping *source_mappings = ns_null;

    // Magic + version
    for (i32 i = 0; i < 4; i++) ns_array_push(buf, ns_wasm_magic[i]);
    for (i32 i = 0; i < 4; i++) ns_array_push(buf, ns_wasm_version[i]);

    // Type section (also populates all_vtypes / all_nvals)
    ns_wasm_build_type_section(&buf, &host, all_vtypes, all_unsigneds, all_nvals);

    ns_wasm_build_import_section(&buf, &host);

    // Function section
    ns_wasm_build_function_section(&buf, n_imports, n_fns);

    ns_wasm_build_memory_section(&buf, heap_start);
    ns_wasm_build_global_section(&buf, &host, heap_start);

    // Export section
    ns_wasm_build_export_section(&buf, &host);
    ns_wasm_build_element_section(&buf);

    // Code section
    ns_wasm_build_code_section(&buf, &host, all_vtypes, all_unsigneds, all_nvals,
                               &source_mappings);

    ns_wasm_build_data_section(&buf, data);
    ns_wasm_build_shader_custom_section(&buf, ssa);
    ns_wasm_build_source_mapping_url_section(&buf, map_url);

    // Write output file
    ns_str temporary = ns_str_concat(output_path, ns_str_cstr(".tmp"));
    FILE *f = fopen(temporary.data, "wb");
    ns_return_bool ret;
    if (!f) {
        ret = ns_return_error(bool, ns_code_loc_nil, NS_ERR_RUNTIME, "failed to open wasm output file");
    } else {
        szt written = fwrite(buf, 1, ns_array_length(buf), f);
        fclose(f);
        if (written != ns_array_length(buf)) {
            ret = ns_return_error(bool, ns_code_loc_nil, NS_ERR_RUNTIME, "failed to write wasm output");
        } else {
#if defined(_WIN32)
            remove(output_path.data);
#endif
            if (rename(temporary.data, output_path.data) != 0) {
                ret = ns_return_error(bool, ns_code_loc_nil, NS_ERR_RUNTIME, "failed to replace wasm output");
            } else {
                ret = ns_return_ok(bool, true);
            }
        }
    }
    if (ns_return_is_error(ret)) remove(temporary.data);
    if (!ns_return_is_error(ret) && map_path.data != ns_null && map_path.len > 0) {
        ns_return_bool mapped = ns_wasm_write_source_map(ssa, map_path, map_url,
                                                         source_root, source_mappings);
        if (ns_return_is_error(mapped)) ret = mapped;
    }

    // Free per-function vtypes
    for (i32 i = 0; i < n_fns; i++) {
        if (all_vtypes[i]) ns_array_free(all_vtypes[i]);
        if (all_unsigneds[i]) ns_array_free(all_unsigneds[i]);
    }
    ns_free(all_vtypes);
    ns_free(all_unsigneds);
    ns_free(all_nvals);
    ns_array_free(buf);
    ns_array_free(data);
    ns_array_free(source_mappings);
    ns_array_free(host.fns);
    ns_array_free(host.imports);
    ns_str_free(temporary);

    return ret;
}

ns_return_bool ns_wasm_check(ns_ssa_module *ssa) {
    return ns_wasm_emit_internal(ssa, ns_str_null, ns_str_null, ns_str_null, ns_str_null, true);
}

ns_return_bool ns_wasm_emit(ns_ssa_module *ssa, ns_str output_path) {
    return ns_wasm_emit_internal(ssa, output_path, ns_str_null, ns_str_null, ns_str_null, false);
}

ns_return_bool ns_wasm_emit_source_mapped(ns_ssa_module *ssa, ns_str output_path,
                                          ns_str map_path, ns_str map_url,
                                          ns_str source_root) {
    return ns_wasm_emit_internal(ssa, output_path, map_path, map_url, source_root, false);
}
