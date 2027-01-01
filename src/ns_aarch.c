#include "ns_aarch.h"
#include "ns_incremental.h"
#include "ns_profile.h"

#include <string.h>

/*
 * AArch64 code generator from SSA IR.
 *
 * Model mirrors the amd64 backend: every SSA value has a home slot in the stack
 * frame, and within a basic block values are cached in callee-saved registers
 * (see ns_aarch_use), so an instruction reads its operands from registers and
 * a value is stored only when a later block reads it or its register is
 * reclaimed. Phis are lowered out of SSA with copies on the incoming edges.
 *
 * Arguments x0..x7, return value x0. The cache uses x19..x28. Scratch: x9/x10
 * for the operations that load and store through fixed registers, x11 the
 * division temporary, x16 far slot addresses, x17 edge copies. Slot v lives at
 * [x29 - 8*(v+1)].
 */

#define NS_AARCH_X0  0
#define NS_AARCH_X9  9
#define NS_AARCH_X10 10
#define NS_AARCH_X11 11
#define NS_AARCH_X16 16
#define NS_AARCH_X17 17
#define NS_AARCH_FP  29
#define NS_AARCH_SP  31
#define NS_AARCH_EXTRA_MAX 64
/* Callee-saved x19..x28 cache SSA values within a block. */
#define NS_AARCH_POOL 10
#define NS_AARCH_POOL_FIRST 19
#define NS_AARCH_POOL_REG(i) (NS_AARCH_POOL_FIRST + (i))
/* One spill slot per register-passed argument, for the ffi pointer dance.
 * Stack-passed str arguments get a slot each past these (ns_aarch_ffi_scratch). */
#define NS_AARCH_FFI_SCRATCH 8

/* ── intra-function fixup ─────────────────────────────────────────────────── */
typedef struct ns_aarch_fixup {
    u32 off;           /* byte offset of the branch in text */
    i32 target_block;  /* SSA block index to branch to */
    u32 enc;           /* the branch with a zero offset: B, or B.cond/CBZ when cond */
    ns_bool cond;      /* imm19 at bit 5 rather than imm26 */
} ns_aarch_fixup;

typedef struct ns_aarch_ctx {
    ns_ssa_module *ssa;
    ns_ssa_fn *fn;
    u8 *text;
    /* block start offsets (byte index), indexed by block id */
    i32 *block_off;
    ns_aarch_fixup *fixups;
    /* inter-function call fixups */
    ns_aarch_call_fixup *call_fixups;
    i32 cur_block;     /* block currently being emitted (for edge copies) */
    /* argument passing counter (reset after each CALL) */
    i32 arg_seq;
    i32 extra_args[NS_AARCH_EXTRA_MAX];
    i32 nextra;
    /* first slot past the SSA values, used to park converted ffi pointers */
    i32 scratch_base;
    /* register cache (see ns_aarch_use) */
    i32 nvalues;
    i32 *last_use;      /* ns_ssa_last_uses */
    ns_bool *is_const;  /* a single-definition number, rebuilt where read */
    u64 *const_bits;
    i32 reg_val[NS_AARCH_POOL];
    ns_bool reg_dirty[NS_AARCH_POOL];
    u32 reg_stamp[NS_AARCH_POOL];
    u32 stamp;
    u32 pinned;         /* pool registers the current instruction reads */
    u32 used;           /* pool registers this function writes */
    u32 saved;          /* pool registers the prologue saves */
    i32 inst_idx;       /* index of the current instruction in its block */
    /* A compare whose only reader is the next BR leaves its result in the
     * flags: the value, and the condition under which it is false. */
    i32 fused;
    u32 fused_false;
} ns_aarch_ctx;

/* ── encoding helpers ─────────────────────────────────────────────────────── */
static void ns_aarch_emit_u32(ns_aarch_ctx *c, u32 inst) {
    ns_array_push(c->text, (u8)(inst & 0xFF));
    ns_array_push(c->text, (u8)((inst >> 8) & 0xFF));
    ns_array_push(c->text, (u8)((inst >> 16) & 0xFF));
    ns_array_push(c->text, (u8)((inst >> 24) & 0xFF));
}

static void ns_aarch_patch_u32(u8 *text, u32 off, u32 inst) {
    text[off + 0] = (u8)(inst & 0xFF);
    text[off + 1] = (u8)((inst >> 8) & 0xFF);
    text[off + 2] = (u8)((inst >> 16) & 0xFF);
    text[off + 3] = (u8)((inst >> 24) & 0xFF);
}

/* MOVZ Xd, #imm16, LSL #lsl_bits */
static u32 ns_aarch_movz(i32 rd, u16 imm16, i32 lsl_bits) {
    i32 hw = (lsl_bits / 16) & 0x3;
    return 0xD2800000u | ((u32)hw << 21) | ((u32)imm16 << 5) | (u32)rd;
}

/* MOVK Xd, #imm16, LSL #lsl_bits */
static u32 ns_aarch_movk(i32 rd, u16 imm16, i32 lsl_bits) {
    i32 hw = (lsl_bits / 16) & 0x3;
    return 0xF2800000u | ((u32)hw << 21) | ((u32)imm16 << 5) | (u32)rd;
}

/* ADD Xd, Xn, Xm */
static u32 ns_aarch_add_rrr(i32 rd, i32 rn, i32 rm) {
    return 0x8B000000u | ((u32)rm << 16) | ((u32)rn << 5) | (u32)rd;
}

/* SUB Xd, Xn, Xm */
static u32 ns_aarch_sub_rrr(i32 rd, i32 rn, i32 rm) {
    return 0xCB000000u | ((u32)rm << 16) | ((u32)rn << 5) | (u32)rd;
}

/* ADD/SUB SP, SP, Xm, UXTX #0 — Rd/Rn=31 is SP here, not XZR. */
static u32 ns_aarch_add_sp_ext(i32 rm) {
    return 0x8B2063FFu | ((u32)rm << 16);
}

static u32 ns_aarch_sub_sp_ext(i32 rm) {
    return 0xCB2063FFu | ((u32)rm << 16);
}

/* MUL Xd, Xn, Xm  (MADD Xd, Xn, Xm, XZR) */
static u32 ns_aarch_mul_rrr(i32 rd, i32 rn, i32 rm) {
    return 0x9B007C00u | ((u32)rm << 16) | ((u32)rn << 5) | (u32)rd;
}

/* SDIV Xd, Xn, Xm */
static u32 ns_aarch_sdiv_rrr(i32 rd, i32 rn, i32 rm) {
    return 0x9AC00C00u | ((u32)rm << 16) | ((u32)rn << 5) | (u32)rd;
}

/* UDIV Xd, Xn, Xm */
static u32 ns_aarch_udiv_rrr(i32 rd, i32 rn, i32 rm) {
    return 0x9AC00800u | ((u32)rm << 16) | ((u32)rn << 5) | (u32)rd;
}

/* MSUB Xd, Xn, Xm, Xa  (Xd = Xa - Xn*Xm, used for MOD) */
static u32 ns_aarch_msub_rrrr(i32 rd, i32 rn, i32 rm, i32 ra) {
    return 0x9B008000u | ((u32)rm << 16) | ((u32)ra << 10) | ((u32)rn << 5) | (u32)rd;
}

/* NEG Xd, Xm  (SUB Xd, XZR, Xm) */
static u32 ns_aarch_neg_rr(i32 rd, i32 rm) {
    return 0xCB0003E0u | ((u32)rm << 16) | (u32)rd;
}

/* AND Xd, Xn, Xm */
static u32 ns_aarch_and_rrr(i32 rd, i32 rn, i32 rm) {
    return 0x8A000000u | ((u32)rm << 16) | ((u32)rn << 5) | (u32)rd;
}

/* ORR Xd, Xn, Xm */
static u32 ns_aarch_orr_rrr(i32 rd, i32 rn, i32 rm) {
    return 0xAA000000u | ((u32)rm << 16) | ((u32)rn << 5) | (u32)rd;
}

/* EOR Xd, Xn, Xm */
static u32 ns_aarch_eor_rrr(i32 rd, i32 rn, i32 rm) {
    return 0xCA000000u | ((u32)rm << 16) | ((u32)rn << 5) | (u32)rd;
}

/* LSLV Xd, Xn, Xm */
static u32 ns_aarch_lslv_rrr(i32 rd, i32 rn, i32 rm) {
    return 0x9AC02000u | ((u32)rm << 16) | ((u32)rn << 5) | (u32)rd;
}

/* LSRV Xd, Xn, Xm */
static u32 ns_aarch_lsrv_rrr(i32 rd, i32 rn, i32 rm) {
    return 0x9AC02400u | ((u32)rm << 16) | ((u32)rn << 5) | (u32)rd;
}

/* ASRV Xd, Xn, Xm */
static u32 ns_aarch_asrv_rrr(i32 rd, i32 rn, i32 rm) {
    return 0x9AC02800u | ((u32)rm << 16) | ((u32)rn << 5) | (u32)rd;
}

/* CMP Xn, Xm  (SUBS XZR, Xn, Xm) */
static u32 ns_aarch_cmp_rr(i32 rn, i32 rm) {
    return 0xEB00001Fu | ((u32)rm << 16) | ((u32)rn << 5);
}

/* CSET Xd, cond  (CSINC Xd, XZR, XZR, inv_cond) */
static u32 ns_aarch_cset_r(i32 rd, u32 inv_cond) {
    return 0x9A9F07E0u | (inv_cond << 12) | (u32)rd;
}

/* RET */
static u32 ns_aarch_ret(void) { return 0xD65F03C0u; }

/* NOP */

/* BRK #0 */
static u32 ns_aarch_brk0(void) { return 0xD4200000u; }

/* CBNZ Xt, imm19  (branch if != 0) */
static u32 ns_aarch_cbnz(i32 rt, i32 imm19) {
    return 0xB5000000u | (((u32)imm19 & 0x7FFFFu) << 5) | (u32)rt;
}

/* CBZ Xt, imm19  (branch if == 0) */
static u32 ns_aarch_cbz(i32 rt, i32 imm19) {
    return 0xB4000000u | (((u32)imm19 & 0x7FFFFu) << 5) | (u32)rt;
}

/* SUB SP, SP, #imm12 (imm 0..4095, unshifted) */
static u32 ns_aarch_sub_sp_imm(i32 imm12) {
    return 0xD10003FFu | (((u32)imm12 & 0xFFFu) << 10);
}

/* MOV SP, X29  (ADD SP, X29, #0) — restore the stack pointer in the epilogue */
static u32 ns_aarch_mov_sp_fp(void) {
    return 0x910003BFu;
}

/* B imm26 */
static u32 ns_aarch_b(i32 imm26) {
    return 0x14000000u | ((u32)imm26 & 0x3FFFFFFu);
}

/* BL imm26 */
static u32 ns_aarch_bl(i32 imm26) {
    return 0x94000000u | ((u32)imm26 & 0x3FFFFFFu);
}

static void ns_aarch_emit_rt_call(ns_aarch_ctx *c, const char *name) {
    u32 bl_off = (u32)ns_array_length(c->text);
    ns_aarch_emit_u32(c, ns_aarch_bl(0));
    ns_aarch_call_fixup cf = {.off = bl_off, .callee = ns_str_cstr((i8 *)name)};
    ns_array_push(c->call_fixups, cf);
}

static ns_bool ns_aarch_is_float(ns_type t) {
    return ns_type_is(t, NS_TYPE_F32) || ns_type_is(t, NS_TYPE_F64);
}

static ns_bool ns_aarch_is_string(ns_type t) {
    return ns_type_is(t, NS_TYPE_STRING);
}

/* Native code sees a str as a char*, a ref as a host pointer, and an array as
 * the bare buffer its elements live in. Each of those is a runtime call away
 * from the ns value; every other argument type crosses the boundary as it is. */
static const char *ns_aarch_ffi_convert(ns_type t) {
    if (ns_type_is_array(t)) return "ns_rt_array_ptr";
    if (ns_aarch_is_string(t)) return "ns_rt_to_cstr";
    if (ns_type_is_ref(t)) return "ns_rt_native_ptr";
    // A struct passed by value reaches C as a pointer to it (`ui_color_rgba
    // *clear`), the ABI the interpreter, ns_cpu and wasm hosts use too.
    if (ns_type_is(t, NS_TYPE_STRUCT)) return "ns_rt_native_ptr";
    return NULL;
}

// Arrays and refs retain their element type, but cross the C ABI as pointers.
static ns_bool ns_aarch_ffi_is_float(ns_type t) {
    return !ns_aarch_ffi_convert(t) && ns_aarch_is_float(t);
}

static const char *ns_aarch_map_std(ns_str module, ns_str name) {
    if (!ns_str_equals(module, ns_str_cstr("std"))) return NULL;
    if (ns_str_equals(name, ns_str_cstr("print"))) return "ns_rt_print";
    if (ns_str_equals(name, ns_str_cstr("open"))) return "ns_rt_open";
    if (ns_str_equals(name, ns_str_cstr("read"))) return "ns_rt_read";
    if (ns_str_equals(name, ns_str_cstr("write"))) return "ns_rt_write";
    if (ns_str_equals(name, ns_str_cstr("close"))) return "ns_rt_close";
    if (ns_str_equals(name, ns_str_cstr("sqrt"))) return "ns_rt_sqrt";
    if (ns_str_equals(name, ns_str_cstr("sin"))) return "ns_rt_sin";
    if (ns_str_equals(name, ns_str_cstr("cos"))) return "ns_rt_cos";
    if (ns_str_equals(name, ns_str_cstr("tan"))) return "ns_rt_tan";
    if (ns_str_equals(name, ns_str_cstr("asin"))) return "ns_rt_asin";
    if (ns_str_equals(name, ns_str_cstr("acos"))) return "ns_rt_acos";
    if (ns_str_equals(name, ns_str_cstr("atan2"))) return "ns_rt_atan2";
    if (ns_str_equals(name, ns_str_cstr("floor"))) return "ns_rt_math_floor";
    if (ns_str_equals(name, ns_str_cstr("ceil"))) return "ns_rt_ceil";
    if (ns_str_equals_STR(name, "fp4_bits") || ns_str_equals_STR(name, "fp4_from_bits")) return "ns_rt_fp4_bits";
    if (ns_str_equals_STR(name, "f32_bits")) return "ns_rt_f32_bits";
    if (ns_str_equals_STR(name, "f32_from_bits")) return "ns_rt_f32_from_bits";
    if (ns_str_equals(name, ns_str_cstr("exp"))) return "ns_rt_exp";
    if (ns_str_equals(name, ns_str_cstr("exp2"))) return "ns_rt_exp2";
    if (ns_str_equals(name, ns_str_cstr("log2"))) return "ns_rt_log2";
    if (ns_str_equals(name, ns_str_cstr("pow"))) return "ns_rt_pow";
    if (ns_str_equals(name, ns_str_cstr("ftos"))) return "ns_rt_ftos";
    if (ns_str_equals(name, ns_str_cstr("stof"))) return "ns_rt_stof";
    if (ns_str_equals(name, ns_str_cstr("substr"))) return "ns_rt_substr";
    if (ns_str_equals(name, ns_str_cstr("unescape"))) return "ns_rt_unescape";
    if (ns_str_equals(name, ns_str_cstr("utf8_len"))) return "ns_rt_utf8_len";
    return NULL;
}

static const char *ns_aarch_map_task(ns_str module, ns_str name) {
    if (!ns_str_equals(module, ns_str_cstr("task"))) return NULL;
    if (ns_str_equals(name, ns_str_cstr("dispatch"))) return "ns_rt_task_dispatch";
    if (ns_str_equals(name, ns_str_cstr("wait"))) return "ns_rt_task_wait";
    if (ns_str_equals(name, ns_str_cstr("cancel"))) return "ns_rt_task_cancel";
    if (ns_str_equals(name, ns_str_cstr("done"))) return "ns_rt_task_done";
    if (ns_str_equals(name, ns_str_cstr("cancelled"))) return "ns_rt_task_cancelled";
    if (ns_str_equals(name, ns_str_cstr("sleep"))) return "ns_rt_task_sleep";
    if (ns_str_equals(name, ns_str_cstr("queue_main"))) return "ns_rt_queue_main";
    if (ns_str_equals(name, ns_str_cstr("queue_worker"))) return "ns_rt_queue_worker";
    if (ns_str_equals(name, ns_str_cstr("queue_idle"))) return "ns_rt_queue_idle";
    return NULL;
}

/* A str crosses into C as a malloc'd copy that the call site frees once the
 * callee returns, so each one is remembered in a frame slot across the call. */
static ns_bool ns_aarch_ffi_is_cstr(ns_type t) {
    return !ns_type_is_array(t) && ns_aarch_is_string(t);
}

static ns_bool ns_aarch_is_ffi_module(ns_str module) {
    if (module.len == 0) return false;
    if (ns_str_equals(module, ns_str_cstr("std"))) return false;
    if (ns_str_equals(module, ns_str_cstr("task"))) return false;
    if (ns_str_equals(module, ns_str_cstr("simd"))) return false;
    if (ns_str_equals(module, ns_str_cstr("shader"))) return false;
    return true;
}

static ns_ssa_import *ns_aarch_find_import(ns_aarch_ctx *c, ns_str module, ns_str name) {
    if (!c->ssa) return NULL;
    for (i32 i = 0, l = (i32)ns_array_length(c->ssa->imports); i < l; ++i) {
        ns_ssa_import *im = &c->ssa->imports[i];
        if (ns_str_equals(im->module, module) && ns_str_equals(im->name, name)) return im;
    }
    return NULL;
}

static i32 ns_aarch_collect_call_args(ns_aarch_ctx *c, ns_ssa_inst *inst, i32 *args, i32 max_args) {
    ns_ssa_block *bb = &c->fn->blocks[c->cur_block];
    i32 nargs = inst->c > 0 ? inst->c : 0;
    if (nargs > max_args) nargs = max_args;
    i32 call_i = -1;
    for (i32 ii = 0, il = (i32)ns_array_length(bb->insts); ii < il; ++ii) {
        if (&c->fn->insts[bb->insts[ii]] == inst) { call_i = ii; break; }
    }
    i32 got = 0;
    for (i32 ii = call_i - 1; ii >= 0 && got < nargs; --ii) {
        ns_ssa_inst *pi = &c->fn->insts[bb->insts[ii]];
        if (pi->op != NS_SSA_OP_ARG) break;
        args[nargs - 1 - got] = pi->a;
        got++;
    }
    return got < nargs ? got : nargs;
}

static ns_type ns_aarch_value_type(ns_ssa_fn *fn, i32 value) {
    if (value < 0 || !fn) return ns_type_unknown;
    for (i32 i = (i32)ns_array_length(fn->insts) - 1; i >= 0; --i) {
        if (fn->insts[i].dst == value) return fn->insts[i].type;
    }
    return ns_type_unknown;
}

static ns_bool ns_aarch_load_u32(ns_type t) {
    return !ns_type_is_ref(t) &&
           (ns_type_is_array(t) || ns_type_is(t, NS_TYPE_STRING) ||
            ns_type_is(t, NS_TYPE_FN) || ns_type_is(t, NS_TYPE_BLOCK) ||
            ns_type_is(t, NS_TYPE_UNION) || ns_type_is(t, NS_TYPE_DICT) ||
            ns_type_is(t, NS_TYPE_SET) || ns_type_is(t, NS_TYPE_TASK) ||
            ns_type_is(t, NS_TYPE_U32) || ns_type_is(t, NS_TYPE_BOOL));
}

static i32 ns_aarch_load_size(ns_type t) {
    if (ns_type_is(t, NS_TYPE_I8)) return 1;
    if (ns_type_is(t, NS_TYPE_U8) || ns_type_is_fp4(t)) return -1;
    if (ns_type_is(t, NS_TYPE_I16)) return 2;
    if (ns_type_is(t, NS_TYPE_U16)) return -2;
    if (ns_type_is_ref(t) || ns_type_is(t, NS_TYPE_ANY) ||
        ns_type_is(t, NS_TYPE_I64) || ns_type_is(t, NS_TYPE_U64) ||
        ns_type_is(t, NS_TYPE_F64)) return 8;
    if (ns_aarch_load_u32(t)) return -4;
    if (ns_type_is(t, NS_TYPE_F32)) return 4;
    return 4;
}

/* FMOV Dd, Xn / FMOV Sd, Wn */
static u32 ns_aarch_fmov_dx(i32 rd, i32 rn, ns_bool f64) {
    return (f64 ? 0x9E670000u : 0x1E270000u) | ((u32)rn << 5) | (u32)rd;
}

/* FMOV Xd, Dn / FMOV Wd, Sn */
static u32 ns_aarch_fmov_xd(i32 rd, i32 rn, ns_bool f64) {
    return (f64 ? 0x9E660000u : 0x1E260000u) | ((u32)rn << 5) | (u32)rd;
}

static u32 ns_aarch_fadd(i32 rd, i32 rn, i32 rm, ns_bool f64) {
    return (f64 ? 0x1E602800u : 0x1E202800u) | ((u32)rm << 16) | ((u32)rn << 5) | (u32)rd;
}

static u32 ns_aarch_fsub(i32 rd, i32 rn, i32 rm, ns_bool f64) {
    return (f64 ? 0x1E603800u : 0x1E203800u) | ((u32)rm << 16) | ((u32)rn << 5) | (u32)rd;
}

static u32 ns_aarch_fmul(i32 rd, i32 rn, i32 rm, ns_bool f64) {
    return (f64 ? 0x1E600800u : 0x1E200800u) | ((u32)rm << 16) | ((u32)rn << 5) | (u32)rd;
}

static u32 ns_aarch_fdiv(i32 rd, i32 rn, i32 rm, ns_bool f64) {
    return (f64 ? 0x1E601800u : 0x1E201800u) | ((u32)rm << 16) | ((u32)rn << 5) | (u32)rd;
}

static u32 ns_aarch_fneg(i32 rd, i32 rn, ns_bool f64) {
    return (f64 ? 0x1E614000u : 0x1E214000u) | ((u32)rn << 5) | (u32)rd;
}

static u32 ns_aarch_fcmp(i32 rn, i32 rm, ns_bool f64) {
    return (f64 ? 0x1E602000u : 0x1E202000u) | ((u32)rm << 16) | ((u32)rn << 5);
}

/* ── emit a 64-bit constant into rd ──────────────────────────────────────── */
static void ns_aarch_emit_const_u64(ns_aarch_ctx *c, i32 rd, u64 val) {
    if (val == 0) {
        ns_aarch_emit_u32(c, ns_aarch_movz(rd, 0, 0));
        return;
    }
    ns_bool first = true;
    for (i32 hw = 0; hw < 4; ++hw) {
        u16 chunk = (u16)((val >> (hw * 16)) & 0xFFFF);
        if (chunk == 0) continue;
        if (first) {
            ns_aarch_emit_u32(c, ns_aarch_movz(rd, chunk, hw * 16));
            first = false;
        } else {
            ns_aarch_emit_u32(c, ns_aarch_movk(rd, chunk, hw * 16));
        }
    }
}

/* ── stack slot access ────────────────────────────────────────────────────── */
/* Slot v lives at [x29, #-8*(v+1)] so outgoing stack args can move SP. */
static void ns_aarch_addr_from_fp(ns_aarch_ctx *c, i32 bytes) {
    ns_aarch_emit_const_u64(c, NS_AARCH_X16, (u64)(u32)bytes);
    ns_aarch_emit_u32(c, ns_aarch_sub_rrr(NS_AARCH_X16, NS_AARCH_FP, NS_AARCH_X16));
}

/* LDUR/STUR reach 255 bytes below x29; SUB #imm12 then 4095 more. */
static void ns_aarch_slot_access(ns_aarch_ctx *c, u32 unscaled, u32 scaled, i32 v, i32 reg) {
    i32 off = 8 * (v + 1);
    if (off <= 255) {
        ns_aarch_emit_u32(c, unscaled | (((u32)(-off) & 0x1FFu) << 12) |
            ((u32)NS_AARCH_FP << 5) | (u32)reg);
        return;
    }
    if (off <= 4095) {
        ns_aarch_emit_u32(c, 0xD1000000u | ((u32)off << 10) |
            ((u32)NS_AARCH_FP << 5) | (u32)NS_AARCH_X16); /* SUB x16, x29, #off */
    } else {
        ns_aarch_addr_from_fp(c, off);
    }
    ns_aarch_emit_u32(c, scaled | ((u32)NS_AARCH_X16 << 5) | (u32)reg);
}

static void ns_aarch_load_slot(ns_aarch_ctx *c, i32 reg, i32 v) {
    ns_aarch_slot_access(c, 0xF8400000u, 0xF9400000u, v, reg); /* LDUR / LDR Xt */
}

static void ns_aarch_store_slot(ns_aarch_ctx *c, i32 v, i32 reg) {
    ns_aarch_slot_access(c, 0xF8000000u, 0xF9000000u, v, reg); /* STUR / STR Xt */
}

/* MOV Xd, Xm  (ORR Xd, XZR, Xm) */
static void ns_aarch_emit_mov(ns_aarch_ctx *c, i32 rd, i32 rm) {
    if (rd != rm) ns_aarch_emit_u32(c, 0xAA0003E0u | ((u32)rm << 16) | (u32)rd);
}

/* ── register cache ───────────────────────────────────────────────────────── */
/* Within a block, values stay in x19..x28. These are callee-saved, so a value
 * survives the calls between its definition and its uses. A value reaches its
 * slot only when it is still read after its register is reclaimed, or when a
 * later block or a phi reads it; a constant is never stored, but rebuilt
 * wherever it is read. Every block starts with an empty cache: whatever a
 * block reads from an earlier one is in its slot. */
static i32 ns_aarch_pool_find(ns_aarch_ctx *c, i32 v) {
    if (v < 0) return -1;
    for (i32 i = 0; i < NS_AARCH_POOL; ++i) if (c->reg_val[i] == v) return i;
    return -1;
}

/* Whether v is read at or after the instruction being emitted. */
static ns_bool ns_aarch_needed(ns_aarch_ctx *c, i32 v) {
    return v >= 0 && v < c->nvalues && c->last_use[v] >= c->inst_idx;
}

static void ns_aarch_pool_drop(ns_aarch_ctx *c, i32 i) {
    i32 v = c->reg_val[i];
    if (v >= 0 && c->reg_dirty[i] && ns_aarch_needed(c, v)) {
        ns_aarch_store_slot(c, v, NS_AARCH_POOL_REG(i));
    }
    c->reg_val[i] = -1;
    c->reg_dirty[i] = false;
}

/* A register for a new value: an empty one or one whose value is dead, the
 * lowest such so a function saves as few registers as it can; otherwise the
 * least recently used one, spilled. Registers the current instruction reads
 * are kept. */
static i32 ns_aarch_pool_alloc(ns_aarch_ctx *c) {
    i32 pick = -1;
    for (i32 i = 0; i < NS_AARCH_POOL && pick < 0; ++i) {
        if (c->pinned & (1u << i)) continue;
        i32 v = c->reg_val[i];
        if (v < 0 || !ns_aarch_needed(c, v)) pick = i;
    }
    for (i32 i = 0; i < NS_AARCH_POOL && pick < 0; ++i) {
        if (c->pinned & (1u << i)) continue;
        if (pick < 0 || c->reg_stamp[i] < c->reg_stamp[pick]) pick = i;
    }
    if (pick < 0) pick = 0; /* an instruction pins at most three */
    ns_aarch_pool_drop(c, pick);
    c->reg_stamp[pick] = ++c->stamp;
    c->used |= 1u << pick;
    return pick;
}

/* The register holding v for this instruction to read, loading v from its slot
 * or rebuilding its constant on a miss. */
static i32 ns_aarch_use(ns_aarch_ctx *c, i32 v) {
    if (v < 0) return NS_AARCH_X9;
    i32 i = ns_aarch_pool_find(c, v);
    if (i < 0) {
        i = ns_aarch_pool_alloc(c);
        if (v < c->nvalues && c->is_const[v]) ns_aarch_emit_const_u64(c, NS_AARCH_POOL_REG(i), c->const_bits[v]);
        else ns_aarch_load_slot(c, NS_AARCH_POOL_REG(i), v);
        c->reg_val[i] = v;
    }
    c->reg_stamp[i] = ++c->stamp;
    c->pinned |= 1u << i;
    return NS_AARCH_POOL_REG(i);
}

/* The register an instruction writes `dst` to. An operand that dies here gives
 * its register up. Bind it with ns_aarch_def once the value is in place. */
static i32 ns_aarch_def_reg(ns_aarch_ctx *c, i32 dst) {
    for (i32 i = 0; i < NS_AARCH_POOL; ++i) {
        if (!(c->pinned & (1u << i))) continue;
        i32 v = c->reg_val[i];
        if (v >= 0 && v < c->nvalues && v != dst && c->last_use[v] == c->inst_idx) {
            c->reg_val[i] = -1;
            c->reg_dirty[i] = false;
            return NS_AARCH_POOL_REG(i);
        }
    }
    return NS_AARCH_POOL_REG(ns_aarch_pool_alloc(c));
}

static void ns_aarch_def(ns_aarch_ctx *c, i32 dst, i32 reg) {
    if (dst < 0) return;
    if (dst >= c->nvalues) { ns_aarch_store_slot(c, dst, reg); return; }
    for (i32 i = 0; i < NS_AARCH_POOL; ++i) {
        if (c->reg_val[i] == dst) { c->reg_val[i] = -1; c->reg_dirty[i] = false; }
    }
    i32 i = reg - NS_AARCH_POOL_FIRST;
    c->reg_val[i] = dst;
    c->reg_dirty[i] = true;
    c->reg_stamp[i] = ++c->stamp;
    c->pinned |= 1u << i;
}

/* Write back every dirty value a later block reads. */
static void ns_aarch_pool_flush(ns_aarch_ctx *c) {
    for (i32 i = 0; i < NS_AARCH_POOL; ++i) {
        i32 v = c->reg_val[i];
        if (v < 0 || !c->reg_dirty[i]) continue;
        if (v < c->nvalues && c->last_use[v] == NS_SSA_LIVE_OUT) {
            ns_aarch_store_slot(c, v, NS_AARCH_POOL_REG(i));
        }
        c->reg_dirty[i] = false;
    }
}

/* Copy v into a fixed register, from the cache, its constant or its slot. */
static void ns_aarch_load_value(ns_aarch_ctx *c, i32 reg, i32 v) {
    if (v < 0) return;
    i32 i = ns_aarch_pool_find(c, v);
    if (i >= 0) ns_aarch_emit_mov(c, reg, NS_AARCH_POOL_REG(i));
    else if (v < c->nvalues && c->is_const[v]) ns_aarch_emit_const_u64(c, reg, c->const_bits[v]);
    else ns_aarch_load_slot(c, reg, v);
}

/* Define v from a fixed register. Frame slots past the SSA values (the ffi
 * scratch) are stored directly. */
static void ns_aarch_store_value(ns_aarch_ctx *c, i32 v, i32 reg) {
    if (v < 0) return;
    if (v >= c->nvalues) { ns_aarch_store_slot(c, v, reg); return; }
    i32 rd = ns_aarch_def_reg(c, v);
    ns_aarch_emit_mov(c, rd, reg);
    ns_aarch_def(c, v, rd);
}

static void ns_aarch_emit_float_binop(ns_aarch_ctx *c, ns_ssa_inst *inst) {
    ns_bool f64 = ns_type_is(inst->type, NS_TYPE_F64);
    ns_aarch_load_value(c, NS_AARCH_X9, inst->a);
    ns_aarch_load_value(c, NS_AARCH_X10, inst->b);
    ns_aarch_emit_u32(c, ns_aarch_fmov_dx(0, NS_AARCH_X9, f64));
    ns_aarch_emit_u32(c, ns_aarch_fmov_dx(1, NS_AARCH_X10, f64));
    switch (inst->op) {
    case NS_SSA_OP_ADD: ns_aarch_emit_u32(c, ns_aarch_fadd(0, 0, 1, f64)); break;
    case NS_SSA_OP_SUB: ns_aarch_emit_u32(c, ns_aarch_fsub(0, 0, 1, f64)); break;
    case NS_SSA_OP_MUL: ns_aarch_emit_u32(c, ns_aarch_fmul(0, 0, 1, f64)); break;
    default:            ns_aarch_emit_u32(c, ns_aarch_fdiv(0, 0, 1, f64)); break;
    }
    ns_aarch_emit_u32(c, ns_aarch_fmov_xd(NS_AARCH_X9, 0, f64));
    ns_aarch_store_value(c, inst->dst, NS_AARCH_X9);
}

/* ── parse constant string ────────────────────────────────────────────────── */

/* Narrow a register to the width/signedness of an integer value so
 * that e.g. `300 as u8` yields 44. Wider or non-integer targets are no-ops. */
static void ns_aarch_narrow_reg(ns_aarch_ctx *c, i32 reg, ns_type t) {
    u32 rn_rd = ((u32)reg << 5) | (u32)reg;
    if (ns_type_is(t, NS_TYPE_I8))       ns_aarch_emit_u32(c, 0x93401C00u | rn_rd); /* SXTB Xd, Wn */
    else if (ns_type_is(t, NS_TYPE_U8) || ns_type_is_fp4(t))  ns_aarch_emit_u32(c, 0x12001C00u | rn_rd); /* AND Wd, Wn, #0xFF */
    else if (ns_type_is(t, NS_TYPE_I16)) ns_aarch_emit_u32(c, 0x93403C00u | rn_rd); /* SXTH Xd, Wn */
    else if (ns_type_is(t, NS_TYPE_U16)) ns_aarch_emit_u32(c, 0x12003C00u | rn_rd); /* AND Wd, Wn, #0xFFFF */
    else if (ns_type_is(t, NS_TYPE_I32)) ns_aarch_emit_u32(c, 0x93407C00u | rn_rd); /* SXTW Xd, Wn */
    else if (ns_type_is(t, NS_TYPE_U32)) ns_aarch_emit_u32(c, 0x2A0003E0u | ((u32)reg << 16) | (u32)reg); /* MOV Wd, Wn */
}

static void ns_aarch_narrow_x9(ns_aarch_ctx *c, ns_type t) {
    ns_aarch_narrow_reg(c, NS_AARCH_X9, t);
}

/* ── phi edge copies ──────────────────────────────────────────────────────── */
/* Before branching from `from` to `to`, materialize `to`'s phis by copying the
 * input that flows in along this edge into each phi's slot. Phi input a comes
 * from block target0, input b from target1 (stashed by the SSA builder). */
static ns_bool ns_aarch_edge_has_copies(ns_aarch_ctx *c, i32 from, i32 to) {
    ns_ssa_block *tb = &c->fn->blocks[to];
    for (i32 ii = 0, il = (i32)ns_array_length(tb->insts); ii < il; ++ii) {
        ns_ssa_inst *inst = &c->fn->insts[tb->insts[ii]];
        if (inst->op != NS_SSA_OP_PHI) break;
        i32 src = ns_ssa_phi_incoming(inst, from);
        if (src >= 0 && inst->dst >= 0 && src != inst->dst) return true;
    }
    return false;
}

/* The copies run after the block's flush and leave the cache as it was, since
 * the two edges of a BR start from the same cache. They are parallel: a phi
 * that another copy on this edge reads is read before it is overwritten. */
static void ns_aarch_emit_edge_copies(ns_aarch_ctx *c, i32 from, i32 to) {
    ns_ssa_block *tb = &c->fn->blocks[to];
    i32 il = (i32)ns_array_length(tb->insts);
    i32 held[7];   /* phi values parked in x9..x15 before the writes */
    i32 nheld = 0;
    for (i32 ii = 0; ii < il; ++ii) {
        ns_ssa_inst *inst = &c->fn->insts[tb->insts[ii]];
        if (inst->op != NS_SSA_OP_PHI) break; /* phis lead the block */
        i32 src = ns_ssa_phi_incoming(inst, from);
        if (src < 0 || inst->dst < 0 || src == inst->dst) continue;
        for (i32 jj = 0; jj < ii && nheld < 7; ++jj) {
            ns_ssa_inst *prev = &c->fn->insts[tb->insts[jj]];
            if (prev->dst != src) continue;
            i32 psrc = ns_ssa_phi_incoming(prev, from);
            if (psrc < 0 || psrc == prev->dst) continue;
            ns_aarch_load_value(c, NS_AARCH_X9 + nheld, src);
            held[nheld++] = src;
            break;
        }
    }
    for (i32 ii = 0; ii < il; ++ii) {
        ns_ssa_inst *inst = &c->fn->insts[tb->insts[ii]];
        if (inst->op != NS_SSA_OP_PHI) break;
        i32 src = ns_ssa_phi_incoming(inst, from);
        if (src < 0 || inst->dst < 0 || src == inst->dst) continue;
        i32 reg = -1;
        for (i32 h = 0; h < nheld; ++h) if (held[h] == src) reg = NS_AARCH_X9 + h;
        if (reg < 0) {
            i32 pi = ns_aarch_pool_find(c, src);
            if (pi >= 0) reg = NS_AARCH_POOL_REG(pi);
        }
        if (reg < 0) {
            ns_aarch_load_value(c, NS_AARCH_X17, src);
            reg = NS_AARCH_X17;
        }
        ns_aarch_store_slot(c, inst->dst, reg);
    }
}

static void ns_aarch_emit_branch(ns_aarch_ctx *c, u32 enc, ns_bool cond, i32 target) {
    u32 off = (u32)ns_array_length(c->text);
    ns_aarch_emit_u32(c, enc);
    ns_array_push(c->fixups, ((ns_aarch_fixup){.off = off, .target_block = target, .enc = enc, .cond = cond}));
}

/* Leave the block along an edge: its phi copies, then a jump unless the target
 * is the block emitted next. */
static void ns_aarch_emit_edge(ns_aarch_ctx *c, i32 to) {
    ns_aarch_emit_edge_copies(c, c->cur_block, to);
    if (to != c->cur_block + 1) ns_aarch_emit_branch(c, ns_aarch_b(0), false, to);
}

/* The bits a number constant stands for. */
static u64 ns_aarch_const_bits(ns_aarch_ctx *c, ns_ssa_inst *inst) {
    if (ns_type_is(inst->type, NS_TYPE_F64)) {
        f64 fv = ns_str_to_f64(inst->name);
        u64 bits = 0;
        memcpy(&bits, &fv, 8);
        return bits;
    }
    if (ns_type_is(inst->type, NS_TYPE_F32)) {
        f32 fv = (f32)ns_str_to_f64(inst->name);
        u32 bits = 0;
        memcpy(&bits, &fv, 4);
        return bits;
    }
    u64 val = 0;
    if (!ns_number_literal_bits(inst->name, inst->token.suffix, &val)) {
        ns_warn("aarch", "unsupported const '%.*s' in fn %.*s, using 0\n",
            inst->name.len, inst->name.data, c->fn->name.len, c->fn->name.data);
        val = 0;
    }
    return val;
}

/* A constant operand that fits an unshifted ADD/SUB/CMP immediate, else -1. */
static i32 ns_aarch_imm12(ns_aarch_ctx *c, i32 v) {
    if (v < 0 || v >= c->nvalues || !c->is_const[v] || c->const_bits[v] > 4095) return -1;
    return (i32)c->const_bits[v];
}

/* Whether a compare's only reader is the BR right after it, so the branch can
 * test the flags instead of a materialized bool. */
static ns_bool ns_aarch_fuses_branch(ns_aarch_ctx *c, ns_ssa_inst *inst) {
    ns_ssa_block *bb = &c->fn->blocks[c->cur_block];
    i32 next = c->inst_idx + 1;
    if (inst->dst < 0 || inst->dst >= c->nvalues || next >= (i32)ns_array_length(bb->insts)) return false;
    ns_ssa_inst *br = &c->fn->insts[bb->insts[next]];
    return br->op == NS_SSA_OP_BR && br->a == inst->dst && c->last_use[inst->dst] == next;
}

/* STP (enc 0xA9000000) or LDP (0xA9400000) of each saved pool pair at [sp]. */
static void ns_aarch_emit_pool_saves(ns_aarch_ctx *c, u32 enc) {
    for (i32 p = 0; p < NS_AARCH_POOL / 2; ++p) {
        if (!(c->saved & (3u << (2 * p)))) continue;
        u32 rt = (u32)NS_AARCH_POOL_REG(2 * p);
        ns_aarch_emit_u32(c, enc | ((u32)(2 * p) << 15) | ((rt + 1) << 10) |
            ((u32)NS_AARCH_SP << 5) | rt); /* Xt, Xt+1, [sp, #16*p] */
    }
}

/* ── instruction emission ─────────────────────────────────────────────────── */
static void ns_aarch_emit_inst(ns_aarch_ctx *c, ns_ssa_inst *inst) {
    switch (inst->op) {
    case NS_SSA_OP_PHI:
        /* Handled by edge copies in predecessors; nothing to emit here. */
        break;
    case NS_SSA_OP_UNDEF: {
        if (inst->dst < 0) break;
        i32 rd = ns_aarch_def_reg(c, inst->dst);
        ns_aarch_emit_u32(c, ns_aarch_movz(rd, 0, 0));
        ns_aarch_def(c, inst->dst, rd);
    } break;
    case NS_SSA_OP_PARAM: {
        if (inst->dst < 0 || inst->c < 0) break;
        if (inst->c < 8) {
            ns_aarch_store_value(c, inst->dst, inst->c);
            break;
        }
        i32 imm12 = 2 + (inst->c - 8); /* [x29, #16 + 8*(c-8)] */
        i32 rd = ns_aarch_def_reg(c, inst->dst);
        ns_aarch_emit_u32(c, 0xF9400000u | (((u32)imm12 & 0xFFFu) << 10) |
            ((u32)NS_AARCH_FP << 5) | (u32)rd);
        ns_aarch_def(c, inst->dst, rd);
    } break;
    case NS_SSA_OP_CONST: {
        if (inst->dst < 0) break;
        if (ns_type_is(inst->type, NS_TYPE_STRING)) {
            ns_aarch_emit_const_u64(c, NS_AARCH_X0, (u64)(u32)inst->c);
            ns_aarch_emit_rt_call(c, "ns_rt_intern");
            ns_aarch_store_value(c, inst->dst, NS_AARCH_X0);
            break;
        }
        /* Rebuilt where it is read (ns_aarch_use); a constant defined twice
         * keeps a slot like any other value. */
        if (inst->dst < c->nvalues && c->is_const[inst->dst]) break;
        i32 rd = ns_aarch_def_reg(c, inst->dst);
        ns_aarch_emit_const_u64(c, rd, ns_aarch_const_bits(c, inst));
        ns_aarch_def(c, inst->dst, rd);
    } break;
    case NS_SSA_OP_COPY: {
        if (inst->dst < 0 || inst->a < 0) break;
        i32 ra = ns_aarch_use(c, inst->a);
        i32 rd = ns_aarch_def_reg(c, inst->dst);
        ns_aarch_emit_mov(c, rd, ra);
        ns_aarch_def(c, inst->dst, rd);
    } break;
    case NS_SSA_OP_CAST: {
        if (inst->dst < 0 || inst->a < 0) break;
        ns_aarch_load_value(c, NS_AARCH_X9, inst->a);
        ns_type src_t = ns_aarch_value_type(c->fn, inst->a);
        ns_bool src_f = ns_aarch_is_float(src_t);
        ns_bool dst_f = ns_aarch_is_float(inst->type);
        if (dst_f && src_f) {
            ns_bool src64 = ns_type_is(src_t, NS_TYPE_F64);
            ns_bool dst64 = ns_type_is(inst->type, NS_TYPE_F64);
            if (src64 != dst64) {
                ns_aarch_emit_u32(c, ns_aarch_fmov_dx(0, NS_AARCH_X9, src64));
                ns_aarch_emit_u32(c, src64 ? 0x1E624000u : 0x1E22C000u); /* FCVT S0,D0 / D0,S0 */
                ns_aarch_emit_u32(c, ns_aarch_fmov_xd(NS_AARCH_X9, 0, dst64));
            }
        } else if (dst_f && !src_f) {
            ns_bool dst64 = ns_type_is(inst->type, NS_TYPE_F64);
            ns_bool uns = ns_type_unsigned(src_t);
            u32 scvtf = dst64 ? (uns ? 0x9E630000u : 0x9E620000u)
                              : (uns ? 0x9E230000u : 0x9E220000u);
            ns_aarch_emit_u32(c, scvtf | ((u32)NS_AARCH_X9 << 5)); /* [SU]CVTF D0/S0, X9 */
            ns_aarch_emit_u32(c, ns_aarch_fmov_xd(NS_AARCH_X9, 0, dst64));
        } else if (!dst_f && src_f) {
            ns_bool src64 = ns_type_is(src_t, NS_TYPE_F64);
            ns_bool uns = ns_type_unsigned(inst->type);
            ns_aarch_emit_u32(c, ns_aarch_fmov_dx(0, NS_AARCH_X9, src64));
            u32 fcvtz = src64 ? (uns ? 0x9E790000u : 0x9E780000u)
                              : (uns ? 0x9E390000u : 0x9E380000u);
            ns_aarch_emit_u32(c, fcvtz); /* FCVTZ[SU] X0, D0/S0 */
            ns_aarch_emit_u32(c, 0xAA0003E9u); /* MOV X9, X0 */
            ns_aarch_narrow_x9(c, inst->type);
        } else {
            ns_aarch_narrow_x9(c, inst->type);
        }
        ns_aarch_store_value(c, inst->dst, NS_AARCH_X9);
    } break;
    case NS_SSA_OP_ADD:
    case NS_SSA_OP_SUB:
    case NS_SSA_OP_MUL:
    case NS_SSA_OP_BAND: case NS_SSA_OP_AND:
    case NS_SSA_OP_BOR:  case NS_SSA_OP_OR:
    case NS_SSA_OP_BXOR:
    case NS_SSA_OP_SHL:  case NS_SSA_OP_SHR: {
        if (inst->dst < 0) break;
        ns_type at = ns_aarch_value_type(c->fn, inst->a);
        if (inst->op == NS_SSA_OP_ADD &&
            (ns_aarch_is_string(inst->type) || ns_aarch_is_string(at))) {
            ns_aarch_load_value(c, NS_AARCH_X0, inst->a);
            ns_aarch_load_value(c, 1, inst->b);
            ns_aarch_emit_rt_call(c, "ns_rt_strcat");
            ns_aarch_store_value(c, inst->dst, NS_AARCH_X0);
            break;
        }
        if ((inst->op == NS_SSA_OP_ADD || inst->op == NS_SSA_OP_SUB || inst->op == NS_SSA_OP_MUL) &&
            ns_aarch_is_float(inst->type)) {
            ns_aarch_emit_float_binop(c, inst);
            break;
        }
        i32 ra = ns_aarch_use(c, inst->a);
        i32 imm = (inst->op == NS_SSA_OP_ADD || inst->op == NS_SSA_OP_SUB) ? ns_aarch_imm12(c, inst->b) : -1;
        i32 rb = imm >= 0 ? -1 : ns_aarch_use(c, inst->b);
        i32 rd = ns_aarch_def_reg(c, inst->dst);
        if (imm >= 0) {
            /* ADD/SUB Xd, Xn, #imm12 */
            u32 enc = inst->op == NS_SSA_OP_ADD ? 0x91000000u : 0xD1000000u;
            ns_aarch_emit_u32(c, enc | ((u32)imm << 10) | ((u32)ra << 5) | (u32)rd);
        } else switch (inst->op) {
        case NS_SSA_OP_ADD:  ns_aarch_emit_u32(c, ns_aarch_add_rrr(rd, ra, rb)); break;
        case NS_SSA_OP_SUB:  ns_aarch_emit_u32(c, ns_aarch_sub_rrr(rd, ra, rb)); break;
        case NS_SSA_OP_MUL:  ns_aarch_emit_u32(c, ns_aarch_mul_rrr(rd, ra, rb)); break;
        case NS_SSA_OP_BAND: case NS_SSA_OP_AND: ns_aarch_emit_u32(c, ns_aarch_and_rrr(rd, ra, rb)); break;
        case NS_SSA_OP_BOR:  case NS_SSA_OP_OR:  ns_aarch_emit_u32(c, ns_aarch_orr_rrr(rd, ra, rb)); break;
        case NS_SSA_OP_BXOR: ns_aarch_emit_u32(c, ns_aarch_eor_rrr(rd, ra, rb)); break;
        case NS_SSA_OP_SHL:  ns_aarch_emit_u32(c, ns_aarch_lslv_rrr(rd, ra, rb)); break;
        default:
            if (ns_type_unsigned(at)) {
                ns_aarch_emit_u32(c, ns_aarch_lsrv_rrr(rd, ra, rb));
            } else {
                ns_aarch_emit_u32(c, ns_aarch_asrv_rrr(rd, ra, rb));
            }
            break;
        }
        /* Integer arithmetic runs on 64-bit registers; a result of a narrower
         * type wraps to that width, as `ns run` computes it. */
        if (inst->op == NS_SSA_OP_ADD || inst->op == NS_SSA_OP_SUB ||
            inst->op == NS_SSA_OP_MUL || inst->op == NS_SSA_OP_SHL) {
            ns_aarch_narrow_reg(c, rd, inst->type);
        }
        ns_aarch_def(c, inst->dst, rd);
    } break;
    case NS_SSA_OP_DIV: {
        if (inst->dst < 0) break;
        if (ns_aarch_is_float(inst->type)) {
            ns_aarch_emit_float_binop(c, inst);
            break;
        }
        ns_type at = ns_aarch_value_type(c->fn, inst->a);
        i32 ra = ns_aarch_use(c, inst->a);
        i32 rb = ns_aarch_use(c, inst->b);
        i32 rd = ns_aarch_def_reg(c, inst->dst);
        if (ns_type_unsigned(at)) {
            ns_aarch_emit_u32(c, ns_aarch_udiv_rrr(rd, ra, rb));
        } else {
            ns_aarch_emit_u32(c, ns_aarch_sdiv_rrr(rd, ra, rb));
        }
        ns_aarch_narrow_reg(c, rd, inst->type);
        ns_aarch_def(c, inst->dst, rd);
    } break;
    case NS_SSA_OP_MOD: {
        if (inst->dst < 0) break;
        if (ns_aarch_is_float(inst->type)) {
            ns_aarch_load_value(c, NS_AARCH_X0, inst->a);
            ns_aarch_load_value(c, 1, inst->b);
            ns_aarch_emit_rt_call(c, ns_type_is(inst->type, NS_TYPE_F32) ? "ns_rt_fmodf" : "ns_rt_fmod");
            ns_aarch_store_value(c, inst->dst, NS_AARCH_X0);
            break;
        }
        /* Xd = Xn - (Xn / Xm) * Xm  (SDIV or UDIV, then MSUB) */
        ns_type mt = ns_aarch_value_type(c->fn, inst->a);
        i32 ra = ns_aarch_use(c, inst->a);
        i32 rb = ns_aarch_use(c, inst->b);
        i32 rd = ns_aarch_def_reg(c, inst->dst);
        if (ns_type_unsigned(mt)) ns_aarch_emit_u32(c, ns_aarch_udiv_rrr(NS_AARCH_X11, ra, rb));
        else ns_aarch_emit_u32(c, ns_aarch_sdiv_rrr(NS_AARCH_X11, ra, rb));
        ns_aarch_emit_u32(c, ns_aarch_msub_rrrr(rd, NS_AARCH_X11, rb, ra));
        ns_aarch_def(c, inst->dst, rd);
    } break;
    case NS_SSA_OP_NEG: {
        if (inst->dst < 0) break;
        ns_aarch_load_value(c, NS_AARCH_X9, inst->a);
        ns_type nt = ns_aarch_is_float(inst->type) ? inst->type : ns_aarch_value_type(c->fn, inst->a);
        if (ns_aarch_is_float(nt)) {
            ns_bool f64 = ns_type_is(nt, NS_TYPE_F64);
            ns_aarch_emit_u32(c, ns_aarch_fmov_dx(0, NS_AARCH_X9, f64));
            ns_aarch_emit_u32(c, ns_aarch_fneg(0, 0, f64));
            ns_aarch_emit_u32(c, ns_aarch_fmov_xd(NS_AARCH_X9, 0, f64));
        } else {
            ns_aarch_emit_u32(c, ns_aarch_neg_rr(NS_AARCH_X9, NS_AARCH_X9));
            ns_aarch_narrow_x9(c, nt);
        }
        ns_aarch_store_value(c, inst->dst, NS_AARCH_X9);
    } break;
    case NS_SSA_OP_NOT: {
        if (inst->dst < 0) break;
        i32 ra = ns_aarch_use(c, inst->a);
        ns_aarch_emit_u32(c, 0xF100001Fu | ((u32)ra << 5));  /* CMP Xa, #0 */
        i32 rd = ns_aarch_def_reg(c, inst->dst);
        ns_aarch_emit_u32(c, ns_aarch_cset_r(rd, 1u));       /* CSET Xd, EQ */
        ns_aarch_def(c, inst->dst, rd);
    } break;
    case NS_SSA_OP_EQ: case NS_SSA_OP_NE:
    case NS_SSA_OP_LT: case NS_SSA_OP_LE:
    case NS_SSA_OP_GT: case NS_SSA_OP_GE: {
        if (inst->dst < 0) break;
        ns_type at = ns_aarch_value_type(c->fn, inst->a);
        ns_type bt = ns_aarch_value_type(c->fn, inst->b);
        if (ns_aarch_is_string(at) || ns_aarch_is_string(bt)) {
            ns_aarch_load_value(c, NS_AARCH_X0, inst->a);
            ns_aarch_load_value(c, 1, inst->b);
            ns_aarch_emit_rt_call(c, "ns_rt_strcmp");
            ns_aarch_emit_u32(c, ns_aarch_movz(NS_AARCH_X10, 0, 0));
            ns_aarch_emit_u32(c, ns_aarch_cmp_rr(NS_AARCH_X0, NS_AARCH_X10));
        } else {
            ns_bool use_fcmp = ns_aarch_is_float(at) || ns_aarch_is_float(bt);
            i32 ra = ns_aarch_use(c, inst->a);
            i32 imm = use_fcmp ? -1 : ns_aarch_imm12(c, inst->b);
            i32 rb = imm >= 0 ? -1 : ns_aarch_use(c, inst->b);
            if (imm >= 0) {
                ns_aarch_emit_u32(c, 0xF100001Fu | ((u32)imm << 10) | ((u32)ra << 5)); /* CMP Xn, #imm12 */
            } else if (use_fcmp) {
                ns_bool f64 = ns_type_is(at, NS_TYPE_F64) || ns_type_is(bt, NS_TYPE_F64);
                ns_aarch_emit_u32(c, ns_aarch_fmov_dx(0, ra, f64));
                ns_aarch_emit_u32(c, ns_aarch_fmov_dx(1, rb, f64));
                ns_aarch_emit_u32(c, ns_aarch_fcmp(0, 1, f64));
            } else {
                ns_aarch_emit_u32(c, ns_aarch_cmp_rr(ra, rb));
            }
        }
        ns_bool uns = ns_type_unsigned(at) && !ns_aarch_is_float(at) && !ns_aarch_is_string(at);
        u32 inv_cond;
        switch (inst->op) {
        case NS_SSA_OP_EQ: inv_cond = 1u;  break; /* NE */
        case NS_SSA_OP_NE: inv_cond = 0u;  break; /* EQ */
        case NS_SSA_OP_LT: inv_cond = uns ? 2u : 10u; break; /* HS / GE */
        case NS_SSA_OP_LE: inv_cond = uns ? 8u : 12u; break; /* HI / GT */
        case NS_SSA_OP_GT: inv_cond = uns ? 9u : 13u; break; /* LS / LE */
        default:           inv_cond = uns ? 3u : 11u; break; /* LO / LT (for GE) */
        }
        if (ns_aarch_fuses_branch(c, inst)) {
            c->fused = inst->dst;
            c->fused_false = inv_cond;
            break;
        }
        i32 rd = ns_aarch_def_reg(c, inst->dst);
        ns_aarch_emit_u32(c, ns_aarch_cset_r(rd, inv_cond));
        ns_aarch_def(c, inst->dst, rd);
    } break;
    case NS_SSA_OP_ARG: {
        if (c->arg_seq < 8) {
            ns_aarch_load_value(c, c->arg_seq++, inst->a);
            break;
        }
        if (c->nextra < NS_AARCH_EXTRA_MAX) c->extra_args[c->nextra++] = inst->a;
        c->arg_seq++;
    } break;
    case NS_SSA_OP_CALL: {
        ns_str peek_name = inst->name;
        ns_bool peek_ffi = ns_aarch_is_ffi_module(inst->module);
        ns_bool indirect = peek_name.len == 0 && inst->a >= 0 &&
                           ns_aarch_map_std(inst->module, inst->name) == NULL &&
                           ns_aarch_map_task(inst->module, inst->name) == NULL;
        i32 nextra = c->nextra;
        i32 space = 0;
        if (nextra > 0 && !indirect && !peek_ffi) {
            space = (nextra * 8 + 15) & ~15;
            if (space <= 4095) ns_aarch_emit_u32(c, ns_aarch_sub_sp_imm(space));
            else {
                ns_aarch_emit_const_u64(c, NS_AARCH_X9, (u64)(u32)space);
                ns_aarch_emit_u32(c, ns_aarch_sub_sp_ext(NS_AARCH_X9));
            }
            for (i32 ei = 0; ei < nextra; ++ei) {
                ns_aarch_load_value(c, NS_AARCH_X9, c->extra_args[ei]);
                ns_aarch_emit_u32(c, 0xF9000000u | (((u32)ei & 0xFFFu) << 10) |
                    ((u32)NS_AARCH_SP << 5) | (u32)NS_AARCH_X9); /* STR X9, [sp, #8*ei] */
            }
        }
        c->arg_seq = 0;
        c->nextra = 0;
        ns_str callee_name = inst->name;
        const char *std_rt = ns_aarch_map_std(inst->module, callee_name);
        if (std_rt) callee_name = ns_str_cstr((i8 *)std_rt);
        const char *task_rt = ns_aarch_map_task(inst->module, callee_name);
        if (task_rt) callee_name = ns_str_cstr((i8 *)task_rt);
        ns_bool ffi = ns_aarch_is_ffi_module(inst->module) && callee_name.len > 0;
        if (ffi) {
            ns_ssa_import *im = ns_aarch_find_import(c, inst->module, inst->name);
            i32 args[NS_AARCH_EXTRA_MAX + 8];
            i32 nargs = ns_aarch_collect_call_args(c, inst, args, NS_AARCH_EXTRA_MAX + 8);
            i32 dest_reg[NS_AARCH_EXTRA_MAX + 8];
            i32 stack_n = 0;
            i32 stack_args[NS_AARCH_EXTRA_MAX];
            i32 stack_types[NS_AARCH_EXTRA_MAX];
            // Every C string the call is handed, in the frame slot that keeps it
            // for the free once the callee has returned.
            i32 cstr_slot[NS_AARCH_EXTRA_MAX + 8];
            i32 ncstr = 0;
            i32 igpr = 0;
            i32 fpr = 0;
            for (i32 ai = 0; ai < nargs; ++ai) dest_reg[ai] = -1;
            for (i32 ai = 0; ai < nargs; ++ai) {
                ns_type at = ns_type_unknown;
                if (im && ai < (i32)ns_array_length(im->params)) at = im->params[ai];
                else at = ns_aarch_value_type(c->fn, args[ai]);
                if (ns_aarch_ffi_is_float(at)) {
                    if (fpr < 8) dest_reg[ai] = 8 + fpr++;
                    else { stack_types[stack_n] = ai; stack_args[stack_n++] = args[ai]; }
                    continue;
                }
                if (igpr < 8) dest_reg[ai] = igpr++;
                else { stack_types[stack_n] = ai; stack_args[stack_n++] = args[ai]; }
            }
            if (stack_n > 0) {
                space = (stack_n * 8 + 15) & ~15;
                if (space <= 4095) ns_aarch_emit_u32(c, ns_aarch_sub_sp_imm(space));
                else {
                    ns_aarch_emit_const_u64(c, NS_AARCH_X9, (u64)(u32)space);
                    ns_aarch_emit_u32(c, ns_aarch_sub_sp_ext(NS_AARCH_X9));
                }
                for (i32 ei = 0; ei < stack_n; ++ei) {
                    i32 ai = stack_types[ei];
                    ns_type st = im && ai < (i32)ns_array_length(im->params)
                        ? im->params[ai] : ns_aarch_value_type(c->fn, stack_args[ei]);
                    const char *conv = ns_aarch_ffi_convert(st);
                    if (conv) {
                        ns_aarch_load_value(c, NS_AARCH_X0, stack_args[ei]);
                        ns_aarch_emit_rt_call(c, conv);
                        // The callee owns its stack arguments and may reuse
                        // them, so the copy to free is kept in the frame.
                        if (ns_aarch_ffi_is_cstr(st)) {
                            cstr_slot[ncstr] = c->scratch_base + NS_AARCH_FFI_SCRATCH + ncstr;
                            ns_aarch_store_value(c, cstr_slot[ncstr++], NS_AARCH_X0);
                        }
                        ns_aarch_emit_u32(c, 0xAA0003E9u); /* MOV X9, X0 */
                    } else {
                        ns_aarch_load_value(c, NS_AARCH_X9, stack_args[ei]);
                    }
                    ns_aarch_emit_u32(c, 0xF9000000u | (((u32)ei & 0xFFFu) << 10) |
                        ((u32)NS_AARCH_SP << 5) | (u32)NS_AARCH_X9);
                }
            }
            // The conversion helpers return in x0, and reaching one costs a call
            // that clobbers x0-x7. A pointer left in an argument register would
            // not survive the conversion of the next argument, so every
            // conversion parks its result in a scratch slot and the registers
            // are filled once the last call has been made.
            i32 spill_slot[NS_AARCH_EXTRA_MAX + 8];
            for (i32 ai = 0; ai < nargs; ++ai) spill_slot[ai] = -1;
            i32 nspill = 0;
            for (i32 ai = 0; ai < nargs; ++ai) {
                ns_type at = ns_type_unknown;
                if (im && ai < (i32)ns_array_length(im->params)) at = im->params[ai];
                else at = ns_aarch_value_type(c->fn, args[ai]);
                const char *conv = ns_aarch_ffi_convert(at);
                if (!conv) continue;
                i32 dest = dest_reg[ai];
                if (dest < 0 || dest >= 8) continue;
                ns_aarch_load_value(c, NS_AARCH_X0, args[ai]);
                ns_aarch_emit_rt_call(c, conv);
                spill_slot[ai] = c->scratch_base + nspill++;
                ns_aarch_store_value(c, spill_slot[ai], NS_AARCH_X0);
                if (ns_aarch_ffi_is_cstr(at)) cstr_slot[ncstr++] = spill_slot[ai];
            }
            for (i32 ai = 0; ai < nargs; ++ai) {
                if (spill_slot[ai] < 0) continue;
                ns_aarch_load_value(c, dest_reg[ai], spill_slot[ai]);
            }
            for (i32 ai = 0; ai < nargs; ++ai) {
                ns_type at = ns_type_unknown;
                if (im && ai < (i32)ns_array_length(im->params)) at = im->params[ai];
                else at = ns_aarch_value_type(c->fn, args[ai]);
                if (ns_aarch_ffi_convert(at)) continue;
                i32 dest = dest_reg[ai];
                if (dest >= 8) {
                    ns_aarch_load_value(c, NS_AARCH_X9, args[ai]);
                    ns_aarch_emit_u32(c, ns_aarch_fmov_dx(dest - 8, NS_AARCH_X9,
                                                          ns_type_is(at, NS_TYPE_F64)));
                } else if (dest >= 0) {
                    ns_aarch_load_value(c, dest, args[ai]);
                }
            }
            u32 bl_off = (u32)ns_array_length(c->text);
            ns_aarch_emit_u32(c, ns_aarch_bl(0));
            ns_aarch_call_fixup cf = {.off = bl_off, .callee = callee_name, .kind = 0};
            ns_array_push(c->call_fixups, cf);
            ns_type ret = im ? im->ret : inst->type;
            if (ns_aarch_ffi_is_float(ret)) {
                ns_aarch_emit_u32(c, ns_aarch_fmov_xd(0, 0, ns_type_is(ret, NS_TYPE_F64)));
            } else if (ns_aarch_is_string(ret) && !ns_type_is_array(ret)) {
                ns_aarch_emit_rt_call(c, "ns_rt_from_cstr");
            } else {
                // C callees may leave the upper half of x0 unspecified for a
                // result narrower than 64 bits. Normalize it before Nano
                // Script performs signed comparisons or stores the value.
                ns_aarch_narrow_reg(c, NS_AARCH_X0, ret);
            }
            if (inst->dst >= 0) ns_aarch_store_value(c, inst->dst, 0);
            // The result is stored (a returned str already copied out), so the
            // C strings handed to the callee can go.
            for (i32 si = 0; si < ncstr; ++si) {
                ns_aarch_load_value(c, NS_AARCH_X0, cstr_slot[si]);
                ns_aarch_emit_rt_call(c, "ns_rt_free_cstr");
            }
            if (space > 0) {
                if (space <= 4095) {
                    ns_aarch_emit_u32(c, 0x910003FFu | (((u32)space & 0xFFFu) << 10));
                } else {
                    ns_aarch_emit_const_u64(c, NS_AARCH_X9, (u64)(u32)space);
                    ns_aarch_emit_u32(c, ns_aarch_add_sp_ext(NS_AARCH_X9));
                }
            }
            break;
        }
        if (callee_name.len == 0 && inst->a >= 0) {
            ns_aarch_load_value(c, NS_AARCH_X0, inst->a);
            ns_aarch_emit_const_u64(c, 1, 0);
            ns_aarch_emit_const_u64(c, 2, 8);
            ns_aarch_emit_rt_call(c, "ns_rt_load");
            ns_aarch_emit_u32(c, 0xAA0003F1u); /* MOV X17, X0 — keep code off X16 */
            ns_ssa_block *bb = &c->fn->blocks[c->cur_block];
            i32 args[NS_AARCH_EXTRA_MAX + 8];
            i32 nargs = inst->c > 0 ? inst->c : 0;
            if (nargs > NS_AARCH_EXTRA_MAX + 8) nargs = NS_AARCH_EXTRA_MAX + 8;
            i32 call_i = -1;
            for (i32 ii = 0, il = (i32)ns_array_length(bb->insts); ii < il; ++ii) {
                if (&c->fn->insts[bb->insts[ii]] == inst) { call_i = ii; break; }
            }
            i32 got = 0;
            for (i32 ii = call_i - 1; ii >= 0 && got < nargs; --ii) {
                ns_ssa_inst *pi = &c->fn->insts[bb->insts[ii]];
                if (pi->op != NS_SSA_OP_ARG) break;
                args[nargs - 1 - got] = pi->a;
                got++;
            }
            if (got < nargs) nargs = got;
            i32 nextra_i = 0;
            if (nargs > 8) {
                nextra_i = nargs - 8;
                i32 extra_space = (nextra_i * 8 + 15) & ~15;
                if (extra_space <= 4095) ns_aarch_emit_u32(c, ns_aarch_sub_sp_imm(extra_space));
                else {
                    ns_aarch_emit_const_u64(c, NS_AARCH_X9, (u64)(u32)extra_space);
                    ns_aarch_emit_u32(c, ns_aarch_sub_sp_ext(NS_AARCH_X9));
                }
                space = extra_space;
                for (i32 ei = 0; ei < nextra_i; ++ei) {
                    ns_aarch_load_value(c, NS_AARCH_X9, args[8 + ei]);
                    ns_aarch_emit_u32(c, 0xF9000000u | (((u32)ei & 0xFFFu) << 10) |
                        ((u32)NS_AARCH_SP << 5) | (u32)NS_AARCH_X9);
                }
            }
            i32 nreg = nargs < 8 ? nargs : 8;
            for (i32 ri = 0; ri < nreg; ++ri) ns_aarch_load_value(c, ri, args[ri]);
            ns_aarch_emit_u32(c, 0xD63F0220u); /* BLR X17 */
        } else {
            u32 bl_off = (u32)ns_array_length(c->text);
            ns_aarch_emit_u32(c, ns_aarch_bl(0));
            if (callee_name.len > 0) {
                ns_aarch_call_fixup cf = {.off = bl_off, .callee = callee_name, .kind = 0};
                ns_array_push(c->call_fixups, cf);
            }
        }
        if (inst->dst >= 0) ns_aarch_store_value(c, inst->dst, 0);
        if (space > 0) {
            if (space <= 4095) {
                ns_aarch_emit_u32(c, 0x910003FFu | (((u32)space & 0xFFFu) << 10)); /* ADD SP, SP, #space */
            } else {
                ns_aarch_emit_const_u64(c, NS_AARCH_X9, (u64)(u32)space);
                ns_aarch_emit_u32(c, ns_aarch_add_sp_ext(NS_AARCH_X9));
            }
        }
    } break;
    case NS_SSA_OP_BR: {
        /* The branch to the false edge: B.cond on the flags of a fused compare,
         * else CBZ on the value. Stores don't touch the flags, so the flush
         * may sit between the compare and its branch. */
        u32 if_false;
        if (c->fused >= 0 && c->fused == inst->a) {
            if_false = 0x54000000u | c->fused_false;              /* B.cond */
        } else {
            if_false = ns_aarch_cbz(ns_aarch_use(c, inst->a), 0);
        }
        c->fused = -1;
        ns_aarch_pool_flush(c);
        if (!ns_aarch_edge_has_copies(c, c->cur_block, inst->target1)) {
            ns_aarch_emit_branch(c, if_false, true, inst->target1);
            ns_aarch_emit_edge(c, inst->target0);
            break;
        }
        if (!ns_aarch_edge_has_copies(c, c->cur_block, inst->target0)) {
            /* B.cond inverts in its low bit, CBZ becomes CBNZ in bit 24. */
            u32 if_true = (if_false >> 24) == 0x54u ? if_false ^ 1u : if_false ^ (1u << 24);
            ns_aarch_emit_branch(c, if_true, true, inst->target0);
            ns_aarch_emit_edge(c, inst->target1);
            break;
        }
        u32 skip = (u32)ns_array_length(c->text);
        ns_aarch_emit_u32(c, if_false);
        ns_aarch_emit_edge_copies(c, c->cur_block, inst->target0);
        ns_aarch_emit_branch(c, ns_aarch_b(0), false, inst->target0);
        u32 imm = (u32)(((i32)ns_array_length(c->text) - (i32)skip) / 4);
        ns_aarch_patch_u32(c->text, skip, if_false | ((imm & 0x7FFFFu) << 5));
        ns_aarch_emit_edge(c, inst->target1);
    } break;
    case NS_SSA_OP_JMP: {
        ns_aarch_pool_flush(c);
        ns_aarch_emit_edge(c, inst->target0);
    } break;
    case NS_SSA_OP_RET: {
        if (inst->a >= 0) ns_aarch_load_value(c, 0, inst->a);
        else ns_aarch_emit_u32(c, ns_aarch_movz(0, 0, 0));
        ns_aarch_emit_pool_saves(c, 0xA9400000u);   /* LDP the saved pool pairs */
        ns_aarch_emit_u32(c, ns_aarch_mov_sp_fp());   /* MOV sp, x29 */
        ns_aarch_emit_u32(c, 0xA8C17BFDu);            /* LDP x29, x30, [sp], #16 */
        ns_aarch_emit_u32(c, ns_aarch_ret());
    } break;
    case NS_SSA_OP_ASSERT: {
        if (inst->a < 0) break;
        i32 ra = ns_aarch_use(c, inst->a);
        u32 cbnz_off = (u32)ns_array_length(c->text);
        ns_aarch_emit_u32(c, ns_aarch_cbnz(ra, 0)); /* skip the report when true */
        ns_aarch_emit_const_u64(c, NS_AARCH_X0, (u64)(i64)inst->c);
        ns_aarch_emit_rt_call(c, "ns_rt_assert_fail");
        ns_aarch_emit_u32(c, ns_aarch_brk0());
        i32 cbnz_imm = ((i32)ns_array_length(c->text) - (i32)cbnz_off) / 4;
        ns_aarch_patch_u32(c->text, cbnz_off, ns_aarch_cbnz(ra, cbnz_imm));
    } break;
    case NS_SSA_OP_TRAP: {
        ns_aarch_emit_u32(c, ns_aarch_brk0());
    } break;
    case NS_SSA_OP_GLOBAL_GET: {
        if (inst->dst < 0) break;
        ns_aarch_emit_const_u64(c, NS_AARCH_X0, (u64)(u32)inst->c);
        ns_aarch_emit_rt_call(c, "ns_rt_gget");
        ns_aarch_store_value(c, inst->dst, NS_AARCH_X0);
    } break;
    case NS_SSA_OP_GLOBAL_SET: {
        ns_aarch_emit_const_u64(c, NS_AARCH_X0, (u64)(u32)inst->c);
        ns_aarch_load_value(c, 1, inst->a);
        ns_aarch_emit_rt_call(c, "ns_rt_gset");
    } break;
    case NS_SSA_OP_ALLOC: {
        if (inst->dst < 0) break;
        ns_aarch_emit_const_u64(c, NS_AARCH_X0, (u64)(u32)(inst->c > 0 ? inst->c : 0));
        ns_aarch_emit_rt_call(c, inst->target1 == 1 ? "ns_rt_alloc_persist" : "ns_rt_alloc");
        ns_aarch_store_value(c, inst->dst, NS_AARCH_X0);
    } break;
    case NS_SSA_OP_CLONE: {
        if (inst->dst < 0) break;
        ns_aarch_load_value(c, NS_AARCH_X0, inst->a);
        ns_aarch_emit_const_u64(c, 1, (u64)(u32)(inst->c > 0 ? inst->c : 0));
        ns_aarch_emit_rt_call(c, inst->target1 == 1 ? "ns_rt_clone_persist" : "ns_rt_clone");
        ns_aarch_store_value(c, inst->dst, NS_AARCH_X0);
    } break;
    case NS_SSA_OP_SCOPE_ENTER: {
        if (inst->dst < 0) break;
        ns_aarch_emit_rt_call(c, "ns_rt_scope_enter");
        ns_aarch_store_value(c, inst->dst, 0);
    } break;
    case NS_SSA_OP_SCOPE_LEAVE: {
        ns_aarch_load_value(c, NS_AARCH_X0, inst->a);
        if (inst->b >= 0) ns_aarch_load_value(c, 1, inst->b);
        else ns_aarch_emit_u32(c, ns_aarch_movz(1, 0, 0));
        ns_aarch_emit_const_u64(c, 2, (u64)(i64)inst->c);
        ns_aarch_emit_rt_call(c, "ns_rt_scope_leave");
        if (inst->dst >= 0) ns_aarch_store_value(c, inst->dst, 0);
    } break;
    case NS_SSA_OP_PIN: {
        /* Value-returning promotion for immutable escaping values (str / flat
         * block) copies scratch values into Tier 2 and returns the address. */
        if (inst->dst >= 0) {
            if (inst->b >= 0 && inst->target0 == 1) {
                ns_aarch_load_value(c, NS_AARCH_X0, inst->b);
                ns_aarch_load_value(c, 1, inst->a);
                ns_aarch_emit_rt_call(c, "ns_rt_promote_str_in");
            } else if (inst->target0 == 1) {
                ns_aarch_load_value(c, NS_AARCH_X0, inst->a);
                ns_aarch_emit_rt_call(c, "ns_rt_promote_str");
            } else {
                ns_aarch_load_value(c, NS_AARCH_X0, inst->a);
                ns_aarch_emit_const_u64(c, 1, (u64)(u32)(inst->c > 0 ? inst->c : 0));
                ns_aarch_emit_rt_call(c, "ns_rt_promote_block");
            }
            ns_aarch_store_value(c, inst->dst, NS_AARCH_X0);
            break;
        }
        /* target0 selects how much of the value the runtime has to keep: a flat
         * block of inst->c bytes, a string and its bytes, an array and its
         * payload of inst->c-byte elements, or everything allocated so far.
         * A store into a container (inst->b) lets the runtime skip the pin
         * when that container is still the running call's own. */
        if (inst->b >= 0) {
            ns_aarch_load_value(c, NS_AARCH_X0, inst->b);
            if (inst->a >= 0) ns_aarch_load_value(c, 1, inst->a);
            else ns_aarch_emit_u32(c, ns_aarch_movz(1, 0, 0));
            ns_aarch_emit_const_u64(c, 2, (u64)(u32)(inst->a >= 0 ? inst->target0 : 3));
            ns_aarch_emit_const_u64(c, 3, (u64)(u32)(inst->c > 0 ? inst->c : 0));
            ns_aarch_emit_rt_call(c, "ns_rt_pin_in");
            break;
        }
        if (inst->target0 == 3 || inst->a < 0) {
            ns_aarch_emit_rt_call(c, "ns_rt_pin_all");
            break;
        }
        ns_aarch_load_value(c, NS_AARCH_X0, inst->a);
        if (inst->target0 == 4) {
            ns_aarch_emit_rt_call(c, "ns_rt_pin_ref");
            break;
        }
        if (inst->target0 == 1) {
            ns_aarch_emit_rt_call(c, "ns_rt_pin_str");
            break;
        }
        ns_aarch_emit_const_u64(c, 1, (u64)(u32)(inst->c > 0 ? inst->c : 0));
        ns_aarch_emit_rt_call(c, inst->target0 == 2 ? "ns_rt_pin_array" : "ns_rt_pin");
    } break;
    case NS_SSA_OP_LOAD: {
        if (inst->dst < 0) break;
        /* A struct field is addressed, not loaded. An array of structs is not
         * an inline struct but a handle, so reading such a field goes through
         * the runtime like any other scalar. */
        if (ns_type_is(inst->type, NS_TYPE_STRUCT) && !ns_type_is_array(inst->type) &&
            !ns_type_is_ref(inst->type)) {
            ns_aarch_load_value(c, NS_AARCH_X9, inst->a);
            ns_aarch_emit_const_u64(c, NS_AARCH_X10, (u64)(u32)inst->c);
            ns_aarch_emit_u32(c, ns_aarch_add_rrr(NS_AARCH_X9, NS_AARCH_X9, NS_AARCH_X10));
            ns_aarch_store_value(c, inst->dst, NS_AARCH_X9);
            break;
        }
        ns_aarch_load_value(c, NS_AARCH_X0, inst->a);
        ns_aarch_emit_const_u64(c, 1, (u64)(u32)inst->c);
        {
            i32 size = inst->target0 > 0 ? inst->target0 : ns_aarch_load_size(inst->type);
            if (size == 1 && (ns_type_is(inst->type, NS_TYPE_U8) || ns_type_is_fp4(inst->type))) size = -1;
            else if (size == 2 && ns_type_is(inst->type, NS_TYPE_U16)) size = -2;
            else if ((size == 4 || size > 8) && ns_aarch_load_u32(inst->type)) size = -4;
            ns_aarch_emit_const_u64(c, 2, (u64)(i64)size);
        }
        ns_aarch_emit_rt_call(c, "ns_rt_load");
        ns_aarch_store_value(c, inst->dst, NS_AARCH_X0);
    } break;
    case NS_SSA_OP_STORE: {
        i32 size = inst->target0 > 0 ? inst->target0 : ns_aarch_load_size(inst->type);
        /* Struct bytes are copied; an array field holds a handle and is stored
         * like any other scalar. */
        if (ns_type_is(inst->type, NS_TYPE_STRUCT) && !ns_type_is_array(inst->type) &&
            !ns_type_is_ref(inst->type) && size > 0) {
            ns_aarch_load_value(c, NS_AARCH_X0, inst->a);
            ns_aarch_emit_const_u64(c, 1, (u64)(u32)inst->c);
            ns_aarch_load_value(c, 2, inst->b);
            ns_aarch_emit_const_u64(c, 3, (u64)(u32)size);
            ns_aarch_emit_rt_call(c, "ns_rt_copy");
            break;
        }
        ns_aarch_load_value(c, NS_AARCH_X0, inst->a);
        ns_aarch_emit_const_u64(c, 1, (u64)(u32)inst->c);
        ns_aarch_load_value(c, 2, inst->b);
        ns_aarch_emit_const_u64(c, 3, (u64)(u32)size);
        ns_aarch_emit_rt_call(c, "ns_rt_store");
    } break;
    case NS_SSA_OP_ARRAY_NEW: {
        if (inst->dst < 0) break;
        ns_aarch_load_value(c, NS_AARCH_X0, inst->a);
        ns_aarch_emit_const_u64(c, 1, (u64)(u32)(inst->c > 0 ? inst->c : 1));
        ns_aarch_emit_rt_call(c, inst->target1 == 1 ? "ns_rt_array_new_persist" : "ns_rt_array_new");
        ns_aarch_store_value(c, inst->dst, NS_AARCH_X0);
    } break;
    case NS_SSA_OP_ARRAY_STORE: {
        i32 stride = inst->c > 0 ? inst->c : 4;
        if (ns_type_is(inst->type, NS_TYPE_STRUCT) && !ns_type_is_array(inst->type) &&
            !ns_type_is_ref(inst->type)) {
            ns_aarch_load_value(c, NS_AARCH_X0, inst->a);
            ns_aarch_load_value(c, 1, inst->target0);
            ns_aarch_emit_const_u64(c, 2, (u64)(u32)stride);
            ns_aarch_emit_rt_call(c, "ns_rt_array_slot");
            ns_aarch_emit_const_u64(c, 1, 0);
            ns_aarch_load_value(c, 2, inst->b);
            ns_aarch_emit_const_u64(c, 3, (u64)(u32)stride);
            ns_aarch_emit_rt_call(c, "ns_rt_copy");
            break;
        }
        ns_aarch_load_value(c, NS_AARCH_X0, inst->a);
        ns_aarch_load_value(c, 1, inst->target0);
        ns_aarch_load_value(c, 2, inst->b);
        ns_aarch_emit_const_u64(c, 3, (u64)(u32)stride);
        ns_aarch_emit_rt_call(c, "ns_rt_array_store");
    } break;
    case NS_SSA_OP_INDEX: {
        if (inst->dst < 0) break;
        i64 stride = inst->c > 0 ? inst->c : 1;
        if (ns_type_is(inst->type, NS_TYPE_STRUCT) && !ns_type_is_array(inst->type)) {
            ns_aarch_load_value(c, NS_AARCH_X0, inst->a);
            ns_aarch_load_value(c, 1, inst->b);
            ns_aarch_emit_const_u64(c, 2, (u64)stride);
            ns_aarch_emit_rt_call(c, "ns_rt_array_slot");
            ns_aarch_store_value(c, inst->dst, NS_AARCH_X0);
            break;
        }
        /* String byte index is emitted as i32 with stride 1; load it unsigned. */
        if (stride == 1 && ns_type_is(inst->type, NS_TYPE_I32)) stride = -1;
        else if (ns_type_is(inst->type, NS_TYPE_U8) || ns_type_is_fp4(inst->type)) stride = -1;
        else if (ns_type_is(inst->type, NS_TYPE_U16)) stride = -2;
        else if (stride == 4 && ns_aarch_load_u32(inst->type)) stride = -4;
        ns_aarch_load_value(c, NS_AARCH_X0, inst->a);
        ns_aarch_load_value(c, 1, inst->b);
        ns_aarch_emit_const_u64(c, 2, (u64)stride);
        ns_aarch_emit_rt_call(c, "ns_rt_array_index");
        if (ns_type_is(inst->type, NS_TYPE_U32)) ns_aarch_narrow_reg(c, NS_AARCH_X0, inst->type);
        ns_aarch_store_value(c, inst->dst, NS_AARCH_X0);
    } break;
    case NS_SSA_OP_FNADDR: {
        if (inst->dst < 0) break;
        i32 rd = NS_AARCH_X9;
        /* ADRP Xd, #0 ; ADD Xd, Xd, #0 — linker/test fills PAGE21 + PAGEOFF12. */
        u32 adrp_off = (u32)ns_array_length(c->text);
        ns_aarch_emit_u32(c, 0x90000000u | (u32)rd);
        ns_aarch_emit_u32(c, 0x91000000u | ((u32)rd << 5) | (u32)rd);
        if (inst->name.len > 0) {
            ns_aarch_call_fixup cf = {.off = adrp_off, .callee = inst->name, .kind = 1};
            ns_array_push(c->call_fixups, cf);
        }
        ns_aarch_store_value(c, inst->dst, rd);
    } break;
    case NS_SSA_OP_MEMBER: {
        if (inst->dst < 0) break;
        ns_aarch_load_value(c, NS_AARCH_X0, inst->a);
        ns_aarch_load_value(c, 1, inst->b);
        ns_aarch_emit_const_u64(c, 2, 8);
        ns_aarch_emit_rt_call(c, "ns_rt_load");
        ns_aarch_store_value(c, inst->dst, NS_AARCH_X0);
    } break;
    default:
        // A nop in place of an unknown op would build a program that silently
        // computes the wrong thing; fail the build the way the wasm emitter does.
        ns_exit(1, "aarch", "unsupported ssa op %d in fn %.*s.\n",
            inst->op, c->fn->name.len, c->fn->name.data);
        break;
    }
}

/* Frame slots reserved past the SSA values for ffi calls: the register spills,
 * then one per argument a call passes on the stack, which may be a str. */
static i32 ns_aarch_ffi_scratch(ns_ssa_fn *fn) {
    i32 n = NS_AARCH_FFI_SCRATCH;
    for (i32 i = 0, l = (i32)ns_array_length(fn->insts); i < l; ++i) {
        ns_ssa_inst *inst = &fn->insts[i];
        if (inst->op != NS_SSA_OP_CALL || inst->c <= 8) continue;
        i32 extra = inst->c - 8 < NS_AARCH_EXTRA_MAX ? inst->c - 8 : NS_AARCH_EXTRA_MAX;
        if (NS_AARCH_FFI_SCRATCH + extra > n) n = NS_AARCH_FFI_SCRATCH + extra;
    }
    return n;
}

/* Number of stack slots a function needs: one per distinct SSA value. */
static i32 ns_aarch_slot_count(ns_ssa_fn *fn) {
    i32 max_dst = -1;
    for (i32 i = 0, l = (i32)ns_array_length(fn->insts); i < l; ++i) {
        if (fn->insts[i].dst > max_dst) max_dst = fn->insts[i].dst;
    }
    return max_dst + 1;
}

/* ── lower a single SSA function to machine code ─────────────────────────── */
/* What the register cache knows of a function before it is emitted. */
typedef struct ns_aarch_fn_info {
    i32 nvalues;
    i32 *last_use;
    ns_bool *is_const;
    u64 *const_bits;
} ns_aarch_fn_info;

static ns_aarch_fn_info ns_aarch_fn_info_build(ns_ssa_module *ssa, ns_ssa_fn *fn) {
    ns_aarch_fn_info info = {0};
    info.nvalues = ns_aarch_slot_count(fn);
    info.last_use = ns_ssa_last_uses(fn, info.nvalues);
    ns_array_set_length(info.is_const, info.nvalues);
    ns_array_set_length(info.const_bits, info.nvalues);
    i32 *defs = NULL;
    ns_array_set_length(defs, info.nvalues);
    for (i32 v = 0; v < info.nvalues; ++v) { info.is_const[v] = false; info.const_bits[v] = 0; defs[v] = 0; }
    for (i32 i = 0, l = (i32)ns_array_length(fn->insts); i < l; ++i) {
        if (fn->insts[i].dst >= 0) defs[fn->insts[i].dst]++;
    }
    ns_aarch_ctx c = {.ssa = ssa, .fn = fn};
    for (i32 i = 0, l = (i32)ns_array_length(fn->insts); i < l; ++i) {
        ns_ssa_inst *inst = &fn->insts[i];
        if (inst->op != NS_SSA_OP_CONST || inst->dst < 0 || defs[inst->dst] != 1) continue;
        if (ns_type_is(inst->type, NS_TYPE_STRING)) continue;
        info.is_const[inst->dst] = true;
        info.const_bits[inst->dst] = ns_aarch_const_bits(&c, inst);
    }
    ns_array_free(defs);
    return info;
}

static void ns_aarch_fn_info_free(ns_aarch_fn_info *info) {
    ns_array_free(info->last_use);
    ns_array_free(info->is_const);
    ns_array_free(info->const_bits);
}

/* `saved` names the pool registers the prologue saves; *used gets the ones the
 * body writes, which the caller passes back as `saved` to emit it again. */
static ns_aarch_fn_bin ns_aarch_lower_fn(ns_ssa_module *ssa, ns_ssa_fn *fn, ns_bool call_rt_init, ns_bool call_mod_init,
                                         ns_aarch_fn_info *info, u32 saved, u32 *used) {
    ns_aarch_ctx c = {0};
    c.ssa = ssa;
    c.fn = fn;
    c.nvalues = info->nvalues;
    c.last_use = info->last_use;
    c.is_const = info->is_const;
    c.const_bits = info->const_bits;
    c.saved = saved;
    c.fused = -1;

    i32 nslots = c.nvalues;
    c.scratch_base = nslots;
    nslots += ns_aarch_ffi_scratch(fn);
    /* Reserve one 8-byte slot per value, rounded up so SP stays 16-aligned,
     * and below them a 16-byte pair for each saved pool pair up to the last. */
    i32 save_area = 0;
    for (i32 p = 0; p < NS_AARCH_POOL / 2; ++p) {
        if (saved & (3u << (2 * p))) save_area = 16 * (p + 1);
    }
    i32 frame = (((nslots * 8) + 15) & ~15) + save_area;

    /* emit function prologue */
    ns_aarch_emit_u32(&c, 0xA9BF7BFDu); /* STP x29, x30, [sp, #-16]! */
    ns_aarch_emit_u32(&c, 0x910003FDu); /* MOV x29, sp */
    if (frame > 0) {
        if (frame <= 4095) {
            ns_aarch_emit_u32(&c, ns_aarch_sub_sp_imm(frame));
        } else {
            ns_aarch_emit_const_u64(&c, NS_AARCH_X9, (u64)(u32)frame);
            ns_aarch_emit_u32(&c, ns_aarch_sub_sp_ext(NS_AARCH_X9));
        }
    }
    ns_aarch_emit_pool_saves(&c, 0xA9000000u);
    if (call_rt_init) ns_aarch_emit_rt_call(&c, "ns_rt_init");
    if (call_mod_init) ns_aarch_emit_rt_call(&c, "__module_init");

    i32 num_blocks = (i32)ns_array_length(fn->blocks);
    ns_array_set_length(c.block_off, num_blocks);
    for (i32 i = 0; i < num_blocks; ++i) c.block_off[i] = -1;

    for (i32 bi = 0; bi < num_blocks; ++bi) {
        c.block_off[bi] = (i32)ns_array_length(c.text);
        c.cur_block = bi;
        for (i32 i = 0; i < NS_AARCH_POOL; ++i) { c.reg_val[i] = -1; c.reg_dirty[i] = false; }
        c.fused = -1;
        ns_ssa_block *bb = &fn->blocks[bi];
        i32 il = (i32)ns_array_length(bb->insts);
        ns_bool ends = false;
        for (i32 ii = 0; ii < il; ++ii) {
            ns_ssa_inst *inst = &fn->insts[bb->insts[ii]];
            c.inst_idx = ii;
            c.pinned = 0;
            if (getenv("NS_DEBUG_SESSION") && !(inst->op == NS_SSA_OP_BR && c.fused >= 0 && c.fused == inst->a) &&
                inst->op != NS_SSA_OP_PARAM &&
                (inst->op != NS_SSA_OP_ARG || c.arg_seq == 0) &&
                (inst->op != NS_SSA_OP_CALL || c.arg_seq == 0) &&
                inst->op != NS_SSA_OP_CONST && inst->op != NS_SSA_OP_PHI &&
                inst->op != NS_SSA_OP_UNDEF &&
                !(ns_str_equals_STR(fn->name, "__module_init") && inst->op == NS_SSA_OP_RET)) {
                if (inst->debug_location >= 0) {
                    i32 id = inst->debug_location;
                    ns_aarch_emit_u32(&c, ns_aarch_sub_sp_imm(800));
                    for (u32 reg = 0; reg < 30; reg += 2)
                        ns_aarch_emit_u32(&c, 0xA9000000u | (reg << 15) | ((reg + 1) << 10) | (31u << 5) | reg);
                    ns_aarch_emit_u32(&c, 0xF9000000u | (30u << 10) | (31u << 5) | 30u);
                    ns_aarch_emit_u32(&c, 0x910003E9u | (800u << 10)); // x9 = original sp
                    ns_aarch_emit_u32(&c, 0xF9000000u | (31u << 10) | (31u << 5) | 9u);
                    for (u32 reg = 0; reg < 32; reg += 2)
                        ns_aarch_emit_u32(&c, 0xAD000000u | ((16u + reg) << 15) | ((reg + 1) << 10) | (31u << 5) | reg);
                    ns_aarch_emit_u32(&c, 0xD53B4209u); // mrs x9, nzcv
                    ns_aarch_emit_u32(&c, 0xF9000000u | (96u << 10) | (31u << 5) | 9u);
                    u32 resume_fix = (u32)ns_array_length(c.text);
                    ns_aarch_emit_u32(&c, ns_aarch_movz(9, 0, 0));
                    ns_aarch_emit_u32(&c, 0xF9000000u | (97u << 10) | (31u << 5) | 9u);
                    ns_aarch_emit_const_u64(&c, NS_AARCH_X0, (u64)id);
                    ns_aarch_emit_u32(&c, 0x910003E1u); // x1 = snapshot sp
                    ns_aarch_emit_u32(&c, 0x910003E2u | (800u << 10)); // x2 = program sp
                    ns_aarch_emit_const_u64(&c, 3, (u64)frame + 16);
                    ns_aarch_emit_rt_call(&c, "ns_rt_debug_location");
                    u32 restore = (u32)ns_array_length(c.text);
                    ns_aarch_emit_u32(&c, 0xF9400000u | (96u << 10) | (31u << 5) | 9u);
                    ns_aarch_emit_u32(&c, 0xD51B4209u); // msr nzcv, x9
                    for (u32 reg = 0; reg < 32; reg += 2)
                        ns_aarch_emit_u32(&c, 0xAD400000u | ((16u + reg) << 15) | ((reg + 1) << 10) | (31u << 5) | reg);
                    for (u32 reg = 0; reg < 30; reg += 2)
                        ns_aarch_emit_u32(&c, 0xA9400000u | (reg << 15) | ((reg + 1) << 10) | (31u << 5) | reg);
                    ns_aarch_emit_u32(&c, 0xF9400000u | (30u << 10) | (31u << 5) | 30u);
                    ns_aarch_emit_u32(&c, 0x910003FFu | (800u << 10));
                    ns_aarch_patch_u32(c.text, resume_fix, ns_aarch_movz(9, (u32)ns_array_length(c.text) - restore, 0));
                }
            }
            ns_aarch_emit_inst(&c, inst);
            ends = inst->op == NS_SSA_OP_BR || inst->op == NS_SSA_OP_JMP ||
                   inst->op == NS_SSA_OP_RET || inst->op == NS_SSA_OP_TRAP;
        }
        /* A block that falls into the next one leaves its values in slots too. */
        if (!ends) {
            c.inst_idx = il;
            ns_aarch_pool_flush(&c);
        }
    }

    /* apply intra-function branch fixups */
    for (i32 i = 0, l = (i32)ns_array_length(c.fixups); i < l; ++i) {
        ns_aarch_fixup *fix = &c.fixups[i];
        i32 target_block = fix->target_block;
        if (target_block < 0 || target_block >= num_blocks) continue;
        i32 target_off = c.block_off[target_block];
        if (target_off < 0) continue;
        i32 imm = (target_off - (i32)fix->off) / 4;
        u32 enc = fix->cond ? fix->enc | (((u32)imm & 0x7FFFFu) << 5)
                            : fix->enc | ((u32)imm & 0x3FFFFFFu);
        ns_aarch_patch_u32(c.text, fix->off, enc);
    }

    ns_array_free(c.block_off);
    ns_array_free(c.fixups);
    *used = c.used;

    return (ns_aarch_fn_bin){.name = fn->name, .text = c.text, .call_fixups = c.call_fixups};
}

#ifdef NS_INCREMENTAL_DARWIN
static u32 ns_aarch_type_flags(ns_type t) {
    return (u32)t.type | ((u32)t.mut << 8) | ((u32)t.stack << 10) |
           ((u32)t.ref << 12) | ((u32)t.array << 14);
}

static void ns_aarch_hash_signature(ns_inc_hash *h, ns_str name, ns_type ret, ns_type *params) {
    ns_inc_string(h, name);
    i32 count = (i32)ns_array_length(params);
    ns_inc_bytes(h, &count, sizeof(count));
    for (i32 i = -1; i < count; ++i) {
        ns_type t = i < 0 ? ret : params[i];
        u32 fields[] = {ns_aarch_type_flags(t), t.index};
        ns_inc_bytes(h, fields, sizeof(fields));
    }
}

// Hash the backend inputs after string ids and lifetimes have been assigned.
// No source offsets, process pointers or uninitialized struct padding.
static ns_inc_digest ns_aarch_fn_key(ns_inc_hash h, ns_ssa_fn *fn) {
    ns_aarch_hash_signature(&h, fn->name, fn->ret, fn->params);
    i32 counts[] = {fn->entry, (i32)ns_array_length(fn->blocks), (i32)ns_array_length(fn->insts)};
    ns_inc_bytes(&h, counts, sizeof(counts));
    for (i32 i = 0; i < counts[1]; ++i) {
        ns_ssa_block *b = &fn->blocks[i];
        ns_inc_bytes(&h, &b->id, sizeof(b->id));
        ns_inc_bytes(&h, b->insts, ns_array_length(b->insts) * sizeof(i32));
        ns_inc_bytes(&h, b->preds, ns_array_length(b->preds) * sizeof(i32));
        ns_inc_bytes(&h, b->succs, ns_array_length(b->succs) * sizeof(i32));
    }
    for (i32 i = 0; i < counts[2]; ++i) {
        ns_ssa_inst *v = &fn->insts[i];
        u32 fields[] = {v->op, v->dst, v->a, v->b, v->c, v->target0, v->target1,
                        v->debug_location, ns_aarch_type_flags(v->type), v->type.index,
                        v->token.suffix, v->name.len, v->module.len, (u32)ns_array_length(v->phi_edges)};
        ns_inc_bytes(&h, fields, sizeof(fields));
        if (v->name.len) ns_inc_string(&h, v->name);
        if (v->module.len) ns_inc_string(&h, v->module);
        if (v->phi_edges) ns_inc_bytes(&h, v->phi_edges, ns_array_length(v->phi_edges) * sizeof(ns_ssa_phi_edge));
    }
    return ns_inc_end(h);
}

// Machine bytes are still relocatable. Resolve every call against the current
// module when writing Mach-O, including callers of a changed function.
static int ns_aarch_decode(u8 *data, i32 n, ns_aarch_fn_bin *fn) {
    i32 size;
    if (n < 40) return 0;
    memcpy(&size, data + 32, 4);
    if (size < 4 || size % 4 || size > n - 36) goto miss;
    for (i32 pos = 36 + size; pos < n;) {
        ns_aarch_call_fixup fix = {0};
        if (n - pos < 10) goto miss;
        memcpy(&fix.off, data + pos, 4);
        fix.kind = data[pos + 4];
        i32 len;
        memcpy(&len, data + pos + 5, 4);
        pos += 9;
        if (fix.kind > 1 || fix.off % 4 || fix.off > (u32)size || size - fix.off < (fix.kind ? 8u : 4u) ||
            len <= 0 || len >= n - pos || data[pos + len]) goto miss;
        fix.callee = ns_str_range((i8 *)data + pos, len);
        ns_array_push(fn->call_fixups, fix);
        pos += len + 1;
    }
    fn->cached_record = data;
    ns_array_set_length(fn->text, size);
    memcpy(fn->text, data + 36, size);
    return 1;
miss:
    ns_array_free(fn->call_fixups);
    return 0;
}

typedef struct {
    ns_inc_digest key;
    i32 index;
    i32 length;
} ns_aarch_cache_item;

typedef struct {
    ns_aarch_cache_item *items;
    u8 *data;
    int length;
    ns_bool dirty;
} ns_aarch_cache_group;

// Each checked group contains length-prefixed [key, text size, text, fixups]
// records. A small linear search within one group avoids a disk index.
static int ns_aarch_restore(ns_aarch_cache_group *group, ns_aarch_cache_item *item, ns_aarch_fn_bin *fn) {
    for (i32 pos = 0; pos <= group->length - 4;) {
        i32 len;
        memcpy(&len, group->data + pos, 4);
        pos += 4;
        if (len < 40 || len > group->length - pos) return 0;
        if (!memcmp(group->data + pos, &item->key, 32)) {
            item->length = len;
            return ns_aarch_decode(group->data + pos, len, fn);
        }
        pos += len;
    }
    return 0;
}

static void ns_aarch_encode(u8 *data, ns_inc_digest key, ns_aarch_fn_bin *fn) {
    memcpy(data, &key, 32);
    i32 len = (i32)ns_array_length(fn->text);
    memcpy(data + 32, &len, 4);
    memcpy(data + 36, fn->text, len);
    i32 pos = 36 + len;
    for (i32 i = 0; i < (i32)ns_array_length(fn->call_fixups); ++i) {
        ns_aarch_call_fixup *fix = &fn->call_fixups[i];
        memcpy(data + pos, &fix->off, 4);
        data[pos + 4] = fix->kind;
        len = fix->callee.len;
        memcpy(data + pos + 5, &len, 4);
        memcpy(data + pos + 9, fix->callee.data, len);
        pos += 10 + len;
        data[pos - 1] = 0;
    }
}

// Rebuild only dirty groups, dropping obsolete entries. Reuse the verified
// serialized bytes of unchanged members, then publish with one atomic rename.
static void ns_aarch_flush(const char *path, ns_aarch_cache_group *group, ns_aarch_fn_bin *fns) {
    size_t total = 0;
    for (i32 i = 0; i < (i32)ns_array_length(group->items); ++i) {
        ns_aarch_cache_item *item = &group->items[i];
        ns_aarch_fn_bin *fn = &fns[item->index];
        if (!fn->cached_record) {
            size_t len = 36 + ns_array_length(fn->text);
            for (i32 j = 0; j < (i32)ns_array_length(fn->call_fixups); ++j)
                len += 10 + fn->call_fixups[j].callee.len;
            if (len > 64 * 1024 * 1024) return;
            item->length = (i32)len;
        }
        total += 4 + item->length;
        if (total > 64 * 1024 * 1024 - 32) return;
    }
    u8 *data = malloc(total);
    if (!data) return;
    i32 pos = 0;
    for (i32 i = 0; i < (i32)ns_array_length(group->items); ++i) {
        ns_aarch_cache_item *item = &group->items[i];
        ns_aarch_fn_bin *fn = &fns[item->index];
        memcpy(data + pos, &item->length, 4);
        pos += 4;
        if (fn->cached_record) memcpy(data + pos, fn->cached_record, item->length);
        else ns_aarch_encode(data + pos, item->key, fn);
        pos += item->length;
    }
    ns_inc_store(path, data, pos);
    free(data);
}
#endif

/* ── public API ───────────────────────────────────────────────────────────── */
ns_return_ptr ns_aarch_from_ssa(ns_ssa_module *ssa) {
    if (!ssa) {
        return ns_return_error(ptr, ns_code_loc_nil, NS_ERR_SYNTAX, "ssa module is null");
    }

    ns_aarch_module_bin *m = ns_malloc(sizeof(ns_aarch_module_bin));
    memset(m, 0, sizeof(*m));

    ns_asm_target target = {0};
    ns_asm_get_current_target(&target);
    if (target.arch != NS_ARCH_AARCH64) {
        ns_warn("aarch", "current host arch is %.*s; still emitting aarch64 bytes\n",
            ns_arch_str(target.arch).len, ns_arch_str(target.arch).data);
    }

    ns_bool has_init = false;
    ns_bool has_main = false;
    for (i32 i = 0, l = (i32)ns_array_length(ssa->fns); i < l; ++i) {
        if (ns_str_equals_STR(ssa->fns[i].name, "__module_init")) has_init = true;
        if (ns_str_equals_STR(ssa->fns[i].name, "main")) has_main = true;
    }
    ns_ssa_native_strtab(ssa, &m->strtab, &m->strlens, &m->nstr);
#ifdef NS_INCREMENTAL_DARWIN
    const char *dir = ns_inc_dir();
    ns_inc_hash abi = ns_inc_begin();
    ns_aarch_cache_group groups[NS_INC_ARM64_GROUPS] = {0};
    i32 hits = 0, loaded = 0, dirty = 0;
    ns_bool timed = dir && ns_profile.enabled;
    f64 keys_ms = 0, read_ms = 0, write_ms = 0;
    if (dir) {
        ns_inc_bytes(&abi, &has_init, sizeof(has_init));
        i32 count = (i32)ns_array_length(ssa->imports);
        ns_inc_bytes(&abi, &count, sizeof(count));
        for (i32 i = 0; i < count; ++i) {
            ns_ssa_import *im = &ssa->imports[i];
            ns_inc_string(&abi, im->module);
            ns_aarch_hash_signature(&abi, im->name, im->ret, im->params);
        }
    }
#endif

    for (i32 i = 0, l = (i32)ns_array_length(ssa->fns); i < l; ++i) {
        ns_bool is_main = ns_str_equals_STR(ssa->fns[i].name, "main");
#ifdef NS_INCREMENTAL_DARWIN
        if (dir) {
            f64 start = timed ? ns_profile_now_ms() : 0;
            u32 slot = ns_inc_arm64_group(ssa->fns[i].name);
            ns_aarch_cache_group *group = &groups[slot];
            ns_aarch_cache_item item = {.key = ns_aarch_fn_key(abi, &ssa->fns[i]), .index = i};
            ns_aarch_fn_bin cached = {.name = ssa->fns[i].name};
            f64 lookup = timed ? ns_profile_now_ms() : 0;
            keys_ms += lookup - start;
            if (!group->items) {
                char path[PATH_MAX];
                if (ns_inc_arm64_path(path, dir, slot)) {
                    group->data = ns_inc_load(path, &group->length);
                    if (group->data) {
                        ns_array_push(m->cache_buffers, group->data);
                        ++loaded;
                    }
                }
            }
            int hit = ns_aarch_restore(group, &item, &cached);
            ns_array_push(group->items, item);
            if (!hit) group->dirty = true;
            if (timed) read_ms += ns_profile_now_ms() - lookup;
            if (hit) {
                ns_array_push(m->fns, cached);
                ++hits;
                continue;
            }
        }
#endif
        ns_aarch_fn_info info = ns_aarch_fn_info_build(ssa, &ssa->fns[i]);
        /* The prologue saves the pool registers the body writes, known once
         * it has been emitted: emit it again when that differs from the
         * guess that every one is saved. */
        u32 all = (1u << NS_AARCH_POOL) - 1u;
        u32 used = 0;
        ns_aarch_fn_bin fn = ns_aarch_lower_fn(ssa, &ssa->fns[i], is_main, is_main && has_init, &info, all, &used);
        if (used != all) {
            ns_array_free(fn.text);
            ns_array_free(fn.call_fixups);
            fn = ns_aarch_lower_fn(ssa, &ssa->fns[i], is_main, is_main && has_init, &info, used, &used);
        }
        ns_aarch_fn_info_free(&info);
        ns_array_push(m->fns, fn);
    }
#ifdef NS_INCREMENTAL_DARWIN
    if (dir) {
        f64 start = timed ? ns_profile_now_ms() : 0;
        for (u32 slot = 0; slot < NS_INC_ARM64_GROUPS; ++slot) {
            char path[PATH_MAX];
            if (groups[slot].dirty && ns_inc_arm64_path(path, dir, slot)) {
                ns_aarch_flush(path, &groups[slot], m->fns);
                ++dirty;
            }
            ns_array_free(groups[slot].items);
        }
        if (timed) write_ms = ns_profile_now_ms() - start;
    }
    if (timed) printf("arm64 cache ms key=%.3f read_verify=%.3f write=%.3f groups_loaded=%d dirty_groups=%d\n",
                      keys_ms, read_ms, write_ms, loaded, dirty);
    if (dir && ns_profile.enabled) printf("incremental arm64 hits=%d compiled=%d\n", hits, (i32)ns_array_length(ssa->fns) - hits);
#endif
    if (!has_main && has_init) {
        ns_aarch_ctx c = {0};
        ns_aarch_emit_u32(&c, 0xA9BF7BFDu); /* STP x29, x30, [sp, #-16]! */
        ns_aarch_emit_u32(&c, 0x910003FDu); /* MOV x29, sp */
        ns_aarch_emit_rt_call(&c, "ns_rt_init");
        ns_aarch_emit_rt_call(&c, "__module_init");
        ns_aarch_emit_u32(&c, ns_aarch_movz(0, 0, 0));
        ns_aarch_emit_u32(&c, 0xA8C17BFDu); /* LDP x29, x30, [sp], #16 */
        ns_aarch_emit_u32(&c, ns_aarch_ret());
        ns_aarch_fn_bin main_fn = {.name = ns_str_cstr("main"), .text = c.text, .call_fixups = c.call_fixups};
        ns_array_push(m->fns, main_fn);
    }

    return ns_return_ok(ptr, m);
}

void ns_aarch_print(ns_aarch_module_bin *m) {
    if (!m) return;
    for (i32 fi = 0, fl = (i32)ns_array_length(m->fns); fi < fl; ++fi) {
        ns_aarch_fn_bin *fn = &m->fns[fi];
        printf("aarch64 fn %.*s text[%zu bytes]\n", fn->name.len, fn->name.data, ns_array_length(fn->text));
        for (i32 i = 0, l = (i32)ns_array_length(fn->text); i < l; i += 4) {
            if (i % 16 == 0) printf("  %04x: ", i);
            if (i + 3 < l) {
                u32 inst = (u32)fn->text[i] | ((u32)fn->text[i + 1] << 8)
                         | ((u32)fn->text[i + 2] << 16) | ((u32)fn->text[i + 3] << 24);
                printf("%08x ", inst);
            } else {
                for (i32 j = i; j < l; ++j) printf("%02x", fn->text[j]);
                printf(" ");
            }
            if ((i % 16) == 12 || i + 4 >= l) printf("\n");
        }
    }
}

void ns_aarch_free(ns_aarch_module_bin *m) {
    if (!m) return;
    for (i32 i = 0, l = (i32)ns_array_length(m->fns); i < l; ++i) {
        ns_array_free(m->fns[i].text);
        ns_array_free(m->fns[i].call_fixups);
    }
    for (i32 i = 0; i < (i32)ns_array_length(m->cache_buffers); ++i) free(m->cache_buffers[i]);
    ns_array_free(m->cache_buffers);
    ns_array_free(m->fns);
    for (i32 i = 0; i < m->nstr; ++i) ns_free(m->strtab[i]);
    ns_array_free(m->strtab);
    ns_array_free(m->strlens);
    ns_free(m);
}
