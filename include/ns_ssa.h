#pragma once

#include "ns_ast.h"
#include "ns_type.h"

typedef enum {
    NS_SSA_OP_UNKNOWN = 0,
    NS_SSA_OP_UNDEF,
    NS_SSA_OP_CONST,
    NS_SSA_OP_PARAM,
    NS_SSA_OP_COPY,
    NS_SSA_OP_PHI,
    NS_SSA_OP_CAST,
    NS_SSA_OP_CALL,
    NS_SSA_OP_ARG,
    NS_SSA_OP_GLOBAL_GET,
    NS_SSA_OP_GLOBAL_SET,
    NS_SSA_OP_ALLOC,
    NS_SSA_OP_CLONE,
    // Heap top on entry, and the release of everything above it on return.
    // Emitted only for functions proved to keep none of what they allocate.
    NS_SSA_OP_SCOPE_ENTER,
    NS_SSA_OP_SCOPE_LEAVE,
    // Keep a value the instruction after it publishes, so no later release can
    // recycle the memory it occupies.
    NS_SSA_OP_PIN,
    NS_SSA_OP_LOAD,
    NS_SSA_OP_STORE,
    NS_SSA_OP_ARRAY_NEW,
    NS_SSA_OP_ARRAY_STORE,
    NS_SSA_OP_MEMBER,
    NS_SSA_OP_INDEX,
    NS_SSA_OP_NEG,
    NS_SSA_OP_NOT,
    NS_SSA_OP_ADD,
    NS_SSA_OP_SUB,
    NS_SSA_OP_MUL,
    NS_SSA_OP_DIV,
    NS_SSA_OP_MOD,
    NS_SSA_OP_SHL,
    NS_SSA_OP_SHR,
    NS_SSA_OP_BAND,
    NS_SSA_OP_BOR,
    NS_SSA_OP_BXOR,
    NS_SSA_OP_AND,
    NS_SSA_OP_OR,
    NS_SSA_OP_EQ,
    NS_SSA_OP_NE,
    NS_SSA_OP_LT,
    NS_SSA_OP_LE,
    NS_SSA_OP_GT,
    NS_SSA_OP_GE,
    NS_SSA_OP_ASSERT,
    NS_SSA_OP_BR,
    NS_SSA_OP_JMP,
    NS_SSA_OP_RET,
    NS_SSA_OP_TRAP,
    NS_SSA_OP_FNADDR,
} ns_ssa_op;

typedef struct ns_ssa_phi_edge {
    i32 pred;
    i32 value;
} ns_ssa_phi_edge;

typedef struct ns_ssa_inst {
    ns_ssa_op op;
    i32 dst;
    i32 a;
    i32 b;
    i32 c;
    i32 target0;
    i32 target1;
    i32 ast;
    i32 debug_location; // backend string-table id, only for a debug build
    ns_type type;
    ns_str name;
    // Source namespace for a resolved direct call (for example "std" or
    // "gpu"). Empty for project-local functions.
    ns_str module;
    ns_token_t token;
    /* Extra phi predecessors beyond a/target0 and b/target1. */
    ns_ssa_phi_edge *phi_edges;
} ns_ssa_inst;

typedef struct ns_ssa_block {
    i32 id;
    i32 ast;
    i32 *insts;
    i32 *preds;
    i32 *succs;
    ns_bool terminated;
    ns_bool detached_order;
} ns_ssa_block;

typedef struct ns_ssa_fn {
    ns_str name;
    i32 ast;
    i32 entry;
    ns_type *params;
    ns_type ret;
    ns_ssa_block *blocks;
    ns_ssa_inst *insts;
    // Native cache storage lives with the module. Scope rewriting can
    // replace just the instruction array or the block execution orders.
    ns_bool cached_ir, detached_insts;
} ns_ssa_fn;

typedef struct ns_ssa_import {
    ns_str module;
    ns_str name;
    ns_type *params;
    ns_type ret;
} ns_ssa_import;

typedef struct ns_ssa_global {
    ns_str name;
    ns_type type;
} ns_ssa_global;

typedef struct ns_ssa_shader {
    u32 id;
    i32 stage;
    ns_str name;
    ns_str wgsl;
    i32 vertex_stride;
    i32 *vertex_offsets;
    i32 *vertex_sizes;
} ns_ssa_shader;

typedef struct ns_ssa_module {
    ns_ast_ctx *ctx;
    ns_ssa_fn *fns;
    ns_ssa_import *imports;
    ns_ssa_global *globals;
    ns_ssa_shader *shaders;
    // Generated constants (for example auto-valued enum members) must remain
    // alive until all machine-code/WebAssembly emitters have consumed the SSA.
    ns_str *owned_strings;
    struct ns_front_cache *front; // owns restored SSA arrays and strings
} ns_ssa_module;

ns_str ns_ssa_op_to_string(ns_ssa_op op);
i32 ns_ssa_phi_incoming(ns_ssa_inst *phi, i32 pred);
void ns_ssa_phi_set_incoming(ns_ssa_inst *phi, i32 pred, i32 value);
// For each of the first `nvalues` values of `fn`, the index in its defining
// block of the last instruction that reads it, for a backend that keeps values
// in registers within a block: -1 when nothing reads it, NS_SSA_LIVE_OUT when
// it is read by another block, or is defined more than once. An ARG counts as
// read by the CALL it feeds, and a phi input on the edge leaving its own block
// as read one past that block's last instruction, by the edge copies. The
// caller frees the ns_array.
#define NS_SSA_LIVE_OUT 0x7FFFFFFF
i32 *ns_ssa_last_uses(ns_ssa_fn *fn, i32 nvalues);
ns_return_ptr ns_ssa_build(ns_ast_ctx *ctx);
ns_return_ptr ns_ssa_build_with_runtime_paths(ns_ast_ctx *ctx, ns_str ref_path,
                                              ns_str lib_path, ns_str lib_fallback_path);
// `wasm_target` selects the browser lowering: every shader is also transpiled
// to WGSL and attached as Wasm metadata, and structs a lib module declares are
// laid out the same compact wasm32 way project structs are, rather than in the
// C layout of the host that runs the compiler. No native library is loaded in
// the browser, so nothing there allocates a struct in a C layout, and the
// browser middleware reads the fields at the wasm32 offsets.
ns_return_ptr ns_ssa_build_with_runtime_paths_options(ns_ast_ctx *ctx, ns_str ref_path,
                                                      ns_str lib_path, ns_str lib_fallback_path,
                                                      ns_bool wasm_target);
// Source location of an instruction: its AST node when it has one, otherwise
// the token line it was lowered from. `.f` is empty and `.l` 0 when neither is
// known. Backends use it to name the file:line a failing assert or trap hit.
ns_code_loc ns_ssa_inst_loc(ns_ssa_module *m, ns_ssa_inst *inst);
// "file:line" of an assert instruction, the string-table entry a native build
// reports when it fails; ns_str_null when the location is unknown. The caller
// frees the result with ns_str_free.
ns_str ns_ssa_assert_loc(ns_ssa_module *m, ns_ssa_inst *inst);
// Assign native string IDs and return their bytes and lengths in ID order.
// The caller frees each string with ns_free and each array with ns_array_free.
void ns_ssa_native_strtab(ns_ssa_module *m, char ***strings, i32 **lengths, i32 *count);
ns_return_bool ns_ssa_write_native_strtab(ns_str path, char **strings, const i32 *lens, i32 n);
void ns_ssa_print(ns_ssa_module *m);
void ns_ssa_module_free(ns_ssa_module *m);
