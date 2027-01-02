#include "ns_cpu.h"
#include "ns_cpu_isa.h"
#include "ns_file.h"
#include "ns_workgroup.h"

// Errors come back to the caller without the debug build's print-and-exit
// (ns_return_error): a host that hot-loads an image has to survive rejecting
// it, and a program fault. ns_cpu reports the reason on stderr itself.
#define NS_CPU_ERROR(t, l, err, m) ((ns_return_##t){.s = (err), .e = {.msg = ns_str_cstr(m), .loc = (l)}})
#include "ns_native_rt.h"
#include "ns_profile.h"

#include <setjmp.h>
#include <stdarg.h>
#if !defined(_WIN32)
#include <pthread.h>
#endif

// NS_CPU_NO_FFI builds the call path NS_XCLIB hosts use without libffi, so
// it can be tested on a host that has libffi.
#if !defined(NS_XCLIB) && !defined(NS_CPU_NO_FFI)
#include "ns_dl.h"
#ifdef _WIN32
#include "ns_win_ffi.h"
#define NS_CPU_HAS_WIN_FFI 1
#else
#ifndef NS_DARWIN
#include <ffi.h>
#else
#include <ffi/ffi.h>
#endif
#define NS_CPU_HAS_FFI 1
#endif
#elif !defined(_WIN32)
#include "ns_dl.h"
#endif

/*
 * ns_cpu loader, verifier and interpreter (doc/cpu.md).
 *
 * A loaded function is its code (16-bit units), the size of its frame and the
 * constants the frame starts with. Calling one takes the next window of the
 * thread's register stack: the arguments land in the first registers, the
 * constants in the last ones, and the caller's return point goes on a separate
 * frame stack, so the interpreter never recurses on the C stack for a call.
 *
 * The heap is the ns_rt linear memory a native build uses, and every
 * instruction the native backends lower to an ns_rt_* call is either the same
 * call here or an inline equivalent (loads, stores and array accesses), which
 * is what keeps an image and a native executable in agreement.
 *
 * Native code sometimes calls ns code back: a task body, a view callback, a
 * dispatched closure. It does so through a code pointer it reads from a
 * function value, so FNADDR hands out a pointer to one of a fixed pool of C
 * thunks bound to the function. A thunk re-enters the interpreter on whatever
 * thread called it. The pool is compiled in, so no code is ever generated at
 * run time.
 */

/* ── operand formats ──────────────────────────────────────────────────────── */
// Private to verified, loaded code. Never accepted in an image.
#define NS_CPU_DISPATCH NS_CPU_OP_COUNT
static const char *const ns_cpu_op_names[] = {
#define NS_CPU_OP_NAME(name, fmt) #name,
    NS_CPU_OPS(NS_CPU_OP_NAME)
#undef NS_CPU_OP_NAME
    "DISPATCH",
};

static const char *const ns_cpu_op_formats[] = {
#define NS_CPU_OP_FMT(name, fmt) fmt,
    NS_CPU_OPS(NS_CPU_OP_FMT)
#undef NS_CPU_OP_FMT
    "rw",
};

/* ── module ───────────────────────────────────────────────────────────────── */
typedef struct ns_cpu_item {
    u64 key;
    u32 target;
} ns_cpu_item;

typedef struct ns_cpu_dispatch {
    enum { NS_DISPATCH_JUMP, NS_DISPATCH_RETURN, NS_DISPATCH_SPARSE, NS_DISPATCH_STRING } kind;
    u32 miss, size;
    u64 base;
    u32 *table;
    ns_cpu_item *items;
} ns_cpu_dispatch;

typedef struct ns_cpu_fn {
    u16 *code;
    u32 ncode;
    u16 nparams;
    u16 nregs;  // parameters, values and scratch
    u16 nconst; // constants, above nregs
    u32 frame;  // nregs + nconst
    u64 *consts;
    ns_str name;
    ns_cpu_module *module;
    i32 thunk; // index into the thunk pool, or -1
    i32 prof;  // profile symbol, interned on the first profiled call
    ns_bool prof_ready;
    ns_cpu_dispatch *dispatch;
    u8 *literal; // loader-only tags for string constants
} ns_cpu_fn;

typedef struct ns_cpu_rt {
    const char *name;
    void *fn;
    u8 arity;
    u8 is_void;
    enum {
        NS_CPU_NATIVE, NS_CPU_GROUP_RUN, NS_CPU_GLOBAL_ID, NS_CPU_LOCAL_ID, NS_CPU_GROUP_ID,
        NS_CPU_SHARED_READ, NS_CPU_SHARED_WRITE, NS_CPU_BARRIER
    } op;
} ns_cpu_rt;

typedef struct ns_cpu_ffi_site {
    void *fn;
    ns_cpu_native_call call; // host shim; libffi and the direct path are skipped
    ns_bool direct_unsupported; // no libffi and no shim: faults when reached
    ns_str module, name;
    u8 ret;
    u8 nparams;
    u8 *params;
    i32 prof; // profile symbol, interned on the first profiled call
    ns_bool prof_ready;
#ifdef NS_CPU_HAS_FFI
    ffi_cif cif;
    ffi_type **types;
#endif
} ns_cpu_ffi_site;

// The last function an indirect call site reached. One pointer, so a task on
// another thread reads either the old entry or the new one, never half of
// each; the call checks that the entry's thunk is the code it is calling.
typedef struct ns_cpu_cache {
    ns_cpu_fn *fn;
} ns_cpu_cache;

typedef struct ns_cpu_lib {
    ns_str module;
    void *handle;
} ns_cpu_lib;

struct ns_cpu_module {
    ns_str *strings;
    u32 nstrings;
    i64 *literals; // heap address of each string of the pool, materialized on use
    ns_cpu_fn *fns;
    u32 nfn;
    const ns_cpu_rt **rt;
    u32 nrt;
    ns_cpu_ffi_site *ffi;
    u32 nffi;
    ns_cpu_cache *cache;
    u32 ncache;
    u32 *locs; // file string, line
    u32 nlocs;
    u64 *globals;
    u32 nglobals;
    u32 *global_names;
    u32 *global_types;
    u32 main_fn, init_fn;
    ns_cpu_host host;
    ns_cpu_lib *libs;
};

/* ── runtime helpers ──────────────────────────────────────────────────────── */
#define NS_CPU_RT(name, arity, is_void) {#name, (void *)(uintptr_t)name, arity, is_void, NS_CPU_NATIVE}
static const ns_cpu_rt ns_cpu_rt_table[] = {
    NS_CPU_RT(ns_rt_alloc, 1, 0),
    NS_CPU_RT(ns_rt_alloc_persist, 1, 0),
    NS_CPU_RT(ns_rt_clone, 2, 0),
    NS_CPU_RT(ns_rt_clone_persist, 2, 0),
    NS_CPU_RT(ns_rt_scope_enter, 0, 0),
    NS_CPU_RT(ns_rt_scope_leave, 3, 0),
    NS_CPU_RT(ns_rt_promote_str, 1, 0),
    NS_CPU_RT(ns_rt_promote_str_in, 2, 0),
    NS_CPU_RT(ns_rt_promote_block, 2, 0),
    NS_CPU_RT(ns_rt_pin, 2, 1),
    NS_CPU_RT(ns_rt_pin_str, 1, 1),
    NS_CPU_RT(ns_rt_pin_array, 2, 1),
    NS_CPU_RT(ns_rt_pin_all, 0, 1),
    NS_CPU_RT(ns_rt_load, 3, 0),
    NS_CPU_RT(ns_rt_store, 4, 1),
    NS_CPU_RT(ns_rt_copy, 4, 1),
    NS_CPU_RT(ns_rt_array_new, 2, 0),
    NS_CPU_RT(ns_rt_array_new_persist, 2, 0),
    NS_CPU_RT(ns_rt_array_store, 4, 1),
    NS_CPU_RT(ns_rt_array_index, 3, 0),
    NS_CPU_RT(ns_rt_array_slot, 3, 0),
    NS_CPU_RT(ns_rt_print, 1, 0),
    NS_CPU_RT(ns_rt_strcat, 2, 0),
    NS_CPU_RT(ns_rt_strcmp, 2, 0),
    NS_CPU_RT(ns_rt_substr, 3, 0),
    NS_CPU_RT(ns_rt_unescape, 1, 0),
    NS_CPU_RT(ns_rt_utf8_len, 1, 0),
    NS_CPU_RT(ns_rt_itos, 1, 0),
    NS_CPU_RT(ns_rt_utos, 1, 0),
    NS_CPU_RT(ns_rt_btos, 1, 0),
    NS_CPU_RT(ns_rt_ftos, 1, 0),
    NS_CPU_RT(ns_rt_fmtf, 1, 0),
    NS_CPU_RT(ns_rt_stof, 1, 0),
    NS_CPU_RT(ns_rt_fmod, 2, 0),
    NS_CPU_RT(ns_rt_fmodf, 2, 0),
    NS_CPU_RT(ns_rt_sqrt, 1, 0),
    NS_CPU_RT(ns_rt_sin, 1, 0),
    NS_CPU_RT(ns_rt_cos, 1, 0),
    NS_CPU_RT(ns_rt_tan, 1, 0),
    NS_CPU_RT(ns_rt_asin, 1, 0),
    NS_CPU_RT(ns_rt_acos, 1, 0),
    NS_CPU_RT(ns_rt_atan2, 2, 0),
    NS_CPU_RT(ns_rt_math_floor, 1, 0),
    NS_CPU_RT(ns_rt_ceil, 1, 0),
    NS_CPU_RT(ns_rt_f32_bits, 1, 0),
    NS_CPU_RT(ns_rt_f32_from_bits, 1, 0),
    NS_CPU_RT(ns_rt_exp, 1, 0),
    NS_CPU_RT(ns_rt_exp2, 1, 0),
    NS_CPU_RT(ns_rt_log2, 1, 0),
    NS_CPU_RT(ns_rt_pow, 2, 0),
    NS_CPU_RT(ns_rt_map_new, 2, 0),
    NS_CPU_RT(ns_rt_map_get, 2, 0),
    NS_CPU_RT(ns_rt_map_set, 3, 1),
    NS_CPU_RT(ns_rt_map_has, 2, 0),
    NS_CPU_RT(ns_rt_map_insert, 2, 0),
    NS_CPU_RT(ns_rt_map_remove, 2, 0),
    NS_CPU_RT(ns_rt_map_slot_live, 2, 0),
    NS_CPU_RT(ns_rt_map_slot_key, 2, 0),
    NS_CPU_RT(ns_rt_open, 2, 0),
    NS_CPU_RT(ns_rt_read, 1, 0),
    NS_CPU_RT(ns_rt_write, 2, 0),
    NS_CPU_RT(ns_rt_close, 1, 1),
    NS_CPU_RT(ns_rt_union_new, 2, 0),
    NS_CPU_RT(ns_rt_union_as, 2, 0),
    NS_CPU_RT(ns_rt_to_cstr, 1, 0),
    NS_CPU_RT(ns_rt_from_cstr, 1, 0),
    NS_CPU_RT(ns_rt_native_ptr, 1, 0),
    NS_CPU_RT(ns_rt_array_ptr, 1, 0),
    NS_CPU_RT(ns_rt_ffi_array_field, 4, 0),
    NS_CPU_RT(ns_rt_callback, 1, 0),
    NS_CPU_RT(ns_rt_shader_host_bind, 4, 0),
    NS_CPU_RT(ns_rt_shader_host_buffer, 2, 0),
    NS_CPU_RT(ns_rt_shader_host_buffer_u32, 2, 0),
    NS_CPU_RT(ns_rt_shader_buffer_f16, 2, 0),
    NS_CPU_RT(ns_rt_shader_buffer_bf16, 2, 0),
    NS_CPU_RT(ns_rt_shader_buffer_fp4, 2, 0),
    NS_CPU_RT(ns_rt_shader_buffer_i32, 2, 0),
    NS_CPU_RT(ns_rt_shader_buffer_store_i32, 3, 1),
    NS_CPU_RT(ns_rt_shader_buffer_f32, 2, 0),
    NS_CPU_RT(ns_rt_shader_buffer_store_f32, 3, 1),
    NS_CPU_RT(ns_rt_shader_host_bind_secondary, 1, 0),
    NS_CPU_RT(ns_rt_shader_host_root, 1, 0),
    NS_CPU_RT(ns_rt_shader_host_invocation, 3, 1),
    NS_CPU_RT(ns_rt_shader_host_swap, 0, 1),
    NS_CPU_RT(ns_rt_shader_host_release, 0, 1),
    // These calls need the executing lane and its NSCPU continuation.
    {"ns_rt_shader_host_workgroup", NULL, 4, 0, NS_CPU_GROUP_RUN},
    {"ns_rt_shader_global_id", NULL, 1, 0, NS_CPU_GLOBAL_ID},
    {"ns_rt_shader_local_id", NULL, 1, 0, NS_CPU_LOCAL_ID},
    {"ns_rt_shader_workgroup_id", NULL, 1, 0, NS_CPU_GROUP_ID},
    {"ns_rt_shader_shared_f32", NULL, 1, 0, NS_CPU_SHARED_READ},
    {"ns_rt_shader_shared_store_f32", NULL, 2, 1, NS_CPU_SHARED_WRITE},
    {"ns_rt_shader_workgroup_barrier", NULL, 0, 1, NS_CPU_BARRIER},
    NS_CPU_RT(ns_rt_shader_root_f32, 1, 0),
    NS_CPU_RT(ns_rt_shader_read_texture, 2, 0),
    NS_CPU_RT(ns_rt_shader_read_texture_width, 0, 0),
    NS_CPU_RT(ns_rt_shader_read_texture_height, 0, 0),
    NS_CPU_RT(ns_rt_shader_buffer_atomic_add_i32, 3, 0),
    NS_CPU_RT(ns_rt_shader_write_texture, 4, 1),
    NS_CPU_RT(ns_rt_shader_source_hash, 1, 0),
    NS_CPU_RT(ns_rt_shader_unsupported, 1, 1),
    NS_CPU_RT(ns_rt_queue_main, 0, 0),
    NS_CPU_RT(ns_rt_queue_worker, 0, 0),
    NS_CPU_RT(ns_rt_queue_idle, 0, 0),
    NS_CPU_RT(ns_rt_task_spawn, 8, 0),
    NS_CPU_RT(ns_rt_task_dispatch, 2, 0),
    NS_CPU_RT(ns_rt_task_await, 1, 0),
    NS_CPU_RT(ns_rt_task_str, 1, 0),
    NS_CPU_RT(ns_rt_task_wait, 1, 1),
    NS_CPU_RT(ns_rt_task_cancel, 1, 1),
    NS_CPU_RT(ns_rt_task_done, 1, 0),
    NS_CPU_RT(ns_rt_task_cancelled, 1, 0),
    NS_CPU_RT(ns_rt_task_sleep, 1, 1),
    NS_CPU_RT(ns_rt_pin_ref, 1, 1),
    NS_CPU_RT(ns_rt_pin_in, 4, 1),
    NS_CPU_RT(ns_rt_map_new_persist, 2, 0),
    NS_CPU_RT(ns_rt_union_new_persist, 2, 0),
    NS_CPU_RT(ns_rt_from_bytes_persist, 2, 0),
    NS_CPU_RT(ns_rt_fp4_encode, 1, 0),
    NS_CPU_RT(ns_rt_fp4_decode, 1, 0),
    NS_CPU_RT(ns_rt_fp4_bits, 1, 0),
};
#undef NS_CPU_RT

static const ns_cpu_rt *ns_cpu_rt_find(ns_str name) {
    for (szt i = 0; i < sizeof(ns_cpu_rt_table) / sizeof(ns_cpu_rt_table[0]); ++i) {
        if (ns_str_equals_STR(name, ns_cpu_rt_table[i].name)) return &ns_cpu_rt_table[i];
    }
    return ns_null;
}

typedef i64 (*ns_cpu_rt0)(void);
typedef i64 (*ns_cpu_rt1)(i64);
typedef i64 (*ns_cpu_rt2)(i64, i64);
typedef i64 (*ns_cpu_rt3)(i64, i64, i64);
typedef i64 (*ns_cpu_rt4)(i64, i64, i64, i64);
typedef i64 (*ns_cpu_rt8)(i64, i64, i64, i64, i64, i64, i64, i64);
typedef void (*ns_cpu_rtv0)(void);
typedef void (*ns_cpu_rtv1)(i64);
typedef void (*ns_cpu_rtv2)(i64, i64);
typedef void (*ns_cpu_rtv3)(i64, i64, i64);
typedef void (*ns_cpu_rtv4)(i64, i64, i64, i64);

static i64 ns_cpu_rt_invoke(const ns_cpu_rt *rt, const i64 *a) {
    if (rt->is_void) {
        switch (rt->arity) {
        case 0: ((ns_cpu_rtv0)rt->fn)(); break;
        case 1: ((ns_cpu_rtv1)rt->fn)(a[0]); break;
        case 2: ((ns_cpu_rtv2)rt->fn)(a[0], a[1]); break;
        case 3: ((ns_cpu_rtv3)rt->fn)(a[0], a[1], a[2]); break;
        default: ((ns_cpu_rtv4)rt->fn)(a[0], a[1], a[2], a[3]); break;
        }
        return 0;
    }
    switch (rt->arity) {
    case 0: return ((ns_cpu_rt0)rt->fn)();
    case 1: return ((ns_cpu_rt1)rt->fn)(a[0]);
    case 2: return ((ns_cpu_rt2)rt->fn)(a[0], a[1]);
    case 3: return ((ns_cpu_rt3)rt->fn)(a[0], a[1], a[2]);
    case 4: return ((ns_cpu_rt4)rt->fn)(a[0], a[1], a[2], a[3]);
    default: return ((ns_cpu_rt8)rt->fn)(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]);
    }
}

/* ── threads ──────────────────────────────────────────────────────────────── */
typedef struct ns_cpu_frame {
    const u16 *pc;
    ns_cpu_fn *fn;
    u64 *r;
    u32 dst;
    u64 debug_activation;
} ns_cpu_frame;

#define NS_CPU_STACK_REGS (1u << 20)
#define NS_CPU_MAX_DEPTH (1 << 16)

// Suspended lanes reuse the same stack window in turn. A snapshot only
// contains the frames and registers above the workgroup's caller.
typedef struct ns_cpu_lane {
    ns_cpu_frame *frames;
    szt capacity;
    i32 count;
} ns_cpu_lane;

typedef struct ns_cpu_group {
    i32 id[3], local[3];
    u32 shared[NS_WORKGROUP_SHARED_F32_COUNT];
    i32 lane;
    ns_bool resume, waiting;
} ns_cpu_group;

typedef struct ns_cpu_thread {
    u64 *stack;
    u64 *end;
    u64 *top; // first register above the innermost running frame
    ns_cpu_frame *frames;
    ns_cpu_lane *lanes;
    ns_bool in_group;
    i32 depth;
    u64 debug_id, next_activation;
    jmp_buf *jmp; // set by the outermost API call; faults unwind to it
    ns_bool allow_callback_jmp;
    u8 *heap_mem;
    u32 heap_cap;
    char msg[512];
} ns_cpu_thread;

#if defined(_MSC_VER)
static __declspec(thread) ns_cpu_thread *ns_cpu_tls = ns_null;
static __declspec(thread) char ns_cpu_last_err[512];
#else
static __thread ns_cpu_thread *ns_cpu_tls = ns_null;
static __thread char ns_cpu_last_err[512];
#endif

static void ns_cpu_set_last_error(const char *msg) {
    if (!msg) {
        ns_cpu_last_err[0] = '\0';
        return;
    }
    snprintf(ns_cpu_last_err, sizeof(ns_cpu_last_err), "%s", msg);
}

const char *ns_cpu_last_error(void) {
    return ns_cpu_last_err;
}

static ns_cpu_thread *ns_cpu_thread_new(void) {
    ns_cpu_thread *t = calloc(1, sizeof(ns_cpu_thread));
    if (!t) abort();
    // Only the pages a program touches are ever committed.
    t->stack = malloc(sizeof(u64) * NS_CPU_STACK_REGS);
    t->frames = malloc(sizeof(ns_cpu_frame) * NS_CPU_MAX_DEPTH);
    if (!t->stack || !t->frames) abort();
    t->end = t->stack + NS_CPU_STACK_REGS;
    t->top = t->stack;
    return t;
}

static void ns_cpu_thread_free(ns_cpu_thread *t) {
    if (!t) return;
    if (t->lanes) {
        for (i32 i = 0; i < NS_WORKGROUP_LANES; ++i) free(t->lanes[i].frames);
        free(t->lanes);
    }
    free(t->stack);
    free(t->frames);
    free(t);
}

#define NS_CPU_NORETURN ns_noreturn
#define NS_CPU_UNLIKELY(x) ns_unlikely(x)

NS_CPU_NORETURN static void ns_cpu_fault(ns_cpu_fn *fn, const char *fmt, ...) {
    ns_cpu_thread *t = ns_cpu_tls;
    char buf[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    char msg[512];
    if (fn) snprintf(msg, sizeof(msg), "%s in fn %.*s", buf, fn->name.len, fn->name.data);
    else snprintf(msg, sizeof(msg), "%s", buf);
    if (t && t->jmp) {
        memcpy(t->msg, msg, sizeof(t->msg));
        longjmp(*t->jmp, 1);
    }
    // Entered from native code (a thunk) with no API call to unwind to.
    fflush(stdout);
    fprintf(stderr, "ns_cpu: %s\n", msg);
    abort();
}

/* ── memory ───────────────────────────────────────────────────────────────── */
static u8 *ns_cpu_addr_slow(ns_cpu_thread *t, ns_cpu_fn *fn, i64 addr) {
    ns_rt_current_bounds(&t->heap_mem, &t->heap_cap);
    if (addr >= 0 && (u64)addr < (u64)t->heap_cap) return t->heap_mem + addr;
    // A `ref T` from a native module is a host pointer.
    if (addr > 0x10000) return (u8 *)(uintptr_t)addr;
    ns_cpu_fault(fn, "bad address %lld", (long long)addr);
}

static inline u8 *ns_cpu_addr(ns_cpu_thread *t, ns_cpu_fn *fn, i64 addr) {
    if ((u64)addr < (u64)t->heap_cap) return t->heap_mem + addr;
    return ns_cpu_addr_slow(t, fn, addr);
}

#define NS_CPU_RD(T, p) (*(const T *)(const void *)(p))
static inline i16 ns_cpu_rd_i16(const u8 *p) { i16 v; memcpy(&v, p, 2); return v; }
static inline u16 ns_cpu_rd_u16(const u8 *p) { u16 v; memcpy(&v, p, 2); return v; }
static inline i32 ns_cpu_rd_i32(const u8 *p) { i32 v; memcpy(&v, p, 4); return v; }
static inline u32 ns_cpu_rd_u32(const u8 *p) { u32 v; memcpy(&v, p, 4); return v; }
static inline i64 ns_cpu_rd_i64(const u8 *p) { i64 v; memcpy(&v, p, 8); return v; }
static inline void ns_cpu_wr16(u8 *p, u16 v) { memcpy(p, &v, 2); }
static inline void ns_cpu_wr32(u8 *p, u32 v) { memcpy(p, &v, 4); }
static inline void ns_cpu_wr64(u8 *p, u64 v) { memcpy(p, &v, 8); }

// The address of element `idx` of the array handle `arr`, bounds checked the
// way ns_rt_array_index does.
static inline u8 *ns_cpu_elem(ns_cpu_thread *t, ns_cpu_fn *fn, i64 arr, i64 idx, i64 step) {
    u8 *h = ns_cpu_addr(t, fn, arr);
    u32 data = ns_cpu_rd_u32(h);
    i32 len = ns_cpu_rd_i32(h + 4);
    if (NS_CPU_UNLIKELY(idx < 0 || idx >= (i64)len)) {
        ns_cpu_fault(fn, "array index out of bounds %lld / %d", (long long)idx, len);
    }
    return ns_cpu_addr(t, fn, (i64)data + idx * step);
}

static inline i64 ns_cpu_elem_at(ns_cpu_thread *t, ns_cpu_fn *fn, i64 arr, i64 idx, i64 step) {
    u8 *h = ns_cpu_addr(t, fn, arr);
    u32 data = ns_cpu_rd_u32(h);
    i32 len = ns_cpu_rd_i32(h + 4);
    if (NS_CPU_UNLIKELY(idx < 0 || idx >= (i64)len)) {
        ns_cpu_fault(fn, "array index out of bounds %lld / %d", (long long)idx, len);
    }
    return (i64)data + idx * step;
}

/* ── floats kept as bit patterns ──────────────────────────────────────────── */
static inline f64 ns_cpu_f64(u64 bits) { f64 v; memcpy(&v, &bits, 8); return v; }
static inline u64 ns_cpu_b64(f64 v) { u64 bits; memcpy(&bits, &v, 8); return bits; }
static inline f32 ns_cpu_f32(u64 bits) { u32 lo = (u32)bits; f32 v; memcpy(&v, &lo, 4); return v; }
static inline u64 ns_cpu_b32(f32 v) { u32 bits; memcpy(&bits, &v, 4); return bits; }

// CVTTSD2SI: truncate toward zero; NaN and out-of-range give INT64_MIN.
static inline i64 ns_cpu_ftoi(f64 v) {
    if (v != v || v >= 9223372036854775808.0 || v < -9223372036854775808.0) return INT64_MIN;
    return (i64)v;
}

/* ── profiling ────────────────────────────────────────────────────────────── */
// With a profile running, every call, return and native call of the profiled
// thread is recorded (doc/profile.md). Profiling is decided once per entry
// into the interpreter, so a run without it pays one predictable branch per
// call and nothing per instruction. ns_profile is single-threaded: only the
// thread that draws frames is recorded - the Apple main thread, where view
// callbacks arrive, or elsewhere the thread that ran main.
#if defined(_MSC_VER)
static __declspec(thread) ns_bool ns_cpu_main_runner = false;
#else
static __thread ns_bool ns_cpu_main_runner = false;
#endif

static ns_bool ns_cpu_profiled_thread(void) {
#if defined(__APPLE__)
    return pthread_main_np() != 0;
#else
    return ns_cpu_main_runner;
#endif
}

static void ns_cpu_prof_enter(ns_cpu_fn *fn) {
    if (!fn->prof_ready) {
        fn->prof = ns_profile_symbol(fn->name, ns_str_cstr(""), NS_PROFILE_EVENT_SCOPE);
        fn->prof_ready = true;
    }
    ns_profile_enter(fn->prof, ns_profile_now_ms());
}

static i32 ns_cpu_prof_site(ns_cpu_ffi_site *site) {
    if (!site->prof_ready) {
        site->prof = ns_profile_symbol(site->name, site->module, NS_PROFILE_EVENT_FFI);
        site->prof_ready = true;
    }
    return site->prof;
}

/* ── thunks ───────────────────────────────────────────────────────────────── */
#define NS_CPU_THUNKS 256
static ns_cpu_fn *ns_cpu_thunk_fn[NS_CPU_THUNKS];

typedef struct ns_cpu_debug_snapshot {
    ns_cpu_thread *thread;
    ns_cpu_fn *fn;
    const u64 *registers;
    u32 pc;
    u64 activation;
} ns_cpu_debug_snapshot;

static void ns_cpu_debug_write(FILE *out, void *context) {
    ns_cpu_debug_snapshot *s = context;
    ns_cpu_fn *fn = s->fn;
    // ns_debug_location serializes snapshot callbacks. IDs survive neither
    // thread destruction nor a fresh activation, even when memory is reused.
    static u64 next_thread_id;
    if (!s->thread->debug_id) s->thread->debug_id = ++next_thread_id;
    fprintf(out, "#frame\ncpu:%llu:%llu:%.*s\n#registers\npc = %u (16-bit code units)\n",
            (unsigned long long)s->thread->debug_id, (unsigned long long)s->activation,
            fn->name.len, fn->name.data, s->pc);
    for (u32 i = 0; i < fn->frame; ++i)
        fprintf(out, "r%u%s = 0x%016llx (%lld)\n", i, i >= fn->nregs ? " [const]" : "",
                (unsigned long long)s->registers[i], (long long)s->registers[i]);
    fprintf(out, "#stack\n#0 %.*s +%u / %u registers\n", fn->name.len, fn->name.data, s->pc, fn->frame);
    for (i32 i = s->thread->depth - 1; i >= 0; --i) {
        ns_cpu_frame *f = &s->thread->frames[i];
        fprintf(out, "#%d %.*s return +%u / %u registers\n", s->thread->depth - i,
                f->fn->name.len, f->fn->name.data, (u32)(f->pc - f->fn->code), f->fn->frame);
        for (u32 k = 0; k < f->fn->frame; ++k)
            fprintf(out, "  r%u = 0x%016llx (%lld)\n", k, (unsigned long long)f->r[k], (long long)f->r[k]);
    }
    fputs("Active register-stack window (word offsets)\n", out);
    for (u32 i = 0; i < fn->frame; ++i)
        fprintf(out, "[%llu] 0x%016llx\n", (unsigned long long)(s->registers - s->thread->stack + i),
                (unsigned long long)s->registers[i]);
}

static u64 ns_cpu_exec(ns_cpu_thread *t, ns_cpu_fn *fn, const u64 *args, i32 nargs, ns_cpu_group *group);

static i64 ns_cpu_thunk_enter(i32 index, const i64 *args) {
    ns_cpu_fn *fn = ns_cpu_thunk_fn[index];
    if (!fn) {
        fprintf(stderr, "ns_cpu: call through a released function value\n");
        abort();
    }
    ns_cpu_thread *t = ns_cpu_tls;
    ns_bool own = t == ns_null;
    if (own) {
        // A worker thread (a task) or a native callback thread: give it a
        // register stack for as long as the call lasts.
        t = ns_cpu_thread_new();
        ns_cpu_tls = t;
    }
    jmp_buf *saved = t->jmp;
    if (!t->allow_callback_jmp) t->jmp = ns_null;
    u64 r = ns_cpu_exec(t, fn, (const u64 *)args, 8, NULL);
    t->jmp = saved;
    if (own) {
        ns_cpu_tls = ns_null;
        ns_cpu_thread_free(t);
    }
    return (i64)r;
}

// The pool is spelled out by macros: a thunk's name is a string of base-4
// digits and its index the matching constant expression.
#define NS_CPU_THUNK(n, i) \
    static i64 ns_cpu_thunk_##n(i64 a0, i64 a1, i64 a2, i64 a3, i64 a4, i64 a5, i64 a6, i64 a7) { \
        const i64 args[8] = {a0, a1, a2, a3, a4, a5, a6, a7}; \
        return ns_cpu_thunk_enter((i), args); \
    }
#define NS_CPU_THUNK4(n, i) NS_CPU_THUNK(n##0, (i) * 4 + 0) NS_CPU_THUNK(n##1, (i) * 4 + 1) \
                            NS_CPU_THUNK(n##2, (i) * 4 + 2) NS_CPU_THUNK(n##3, (i) * 4 + 3)
#define NS_CPU_THUNK16(n, i) NS_CPU_THUNK4(n##0, (i) * 4 + 0) NS_CPU_THUNK4(n##1, (i) * 4 + 1) \
                             NS_CPU_THUNK4(n##2, (i) * 4 + 2) NS_CPU_THUNK4(n##3, (i) * 4 + 3)
#define NS_CPU_THUNK64(n, i) NS_CPU_THUNK16(n##0, (i) * 4 + 0) NS_CPU_THUNK16(n##1, (i) * 4 + 1) \
                             NS_CPU_THUNK16(n##2, (i) * 4 + 2) NS_CPU_THUNK16(n##3, (i) * 4 + 3)
NS_CPU_THUNK64(t0, 0) NS_CPU_THUNK64(t1, 1) NS_CPU_THUNK64(t2, 2) NS_CPU_THUNK64(t3, 3)

typedef i64 (*ns_cpu_thunk_ptr)(i64, i64, i64, i64, i64, i64, i64, i64);

#define NS_CPU_THUNK_REF(n) ns_cpu_thunk_##n,
#define NS_CPU_THUNK_REF4(n) NS_CPU_THUNK_REF(n##0) NS_CPU_THUNK_REF(n##1) NS_CPU_THUNK_REF(n##2) NS_CPU_THUNK_REF(n##3)
#define NS_CPU_THUNK_REF16(n) NS_CPU_THUNK_REF4(n##0) NS_CPU_THUNK_REF4(n##1) NS_CPU_THUNK_REF4(n##2) NS_CPU_THUNK_REF4(n##3)
#define NS_CPU_THUNK_REF64(n) NS_CPU_THUNK_REF16(n##0) NS_CPU_THUNK_REF16(n##1) NS_CPU_THUNK_REF16(n##2) NS_CPU_THUNK_REF16(n##3)
static const ns_cpu_thunk_ptr ns_cpu_thunks[NS_CPU_THUNKS] = {
    NS_CPU_THUNK_REF64(t0) NS_CPU_THUNK_REF64(t1) NS_CPU_THUNK_REF64(t2) NS_CPU_THUNK_REF64(t3)
};

static ns_cpu_fn *ns_cpu_thunk_lookup(u64 code) {
    for (i32 i = 0; i < NS_CPU_THUNKS; ++i) {
        if ((u64)(uintptr_t)ns_cpu_thunks[i] == code) return ns_cpu_thunk_fn[i];
    }
    return ns_null;
}

/* ── foreign calls ────────────────────────────────────────────────────────── */
#define NS_CPU_FFI_MAX_ARGS 64

static u64 ns_cpu_ffi_invoke(ns_cpu_fn *fn, ns_cpu_ffi_site *site, const u64 *r, const u16 *regs, i32 nargs) {
    if (NS_CPU_UNLIKELY(!site->fn)) {
        ns_cpu_fault(fn, "unresolved native symbol %.*s.%.*s", site->module.len, site->module.data,
                     site->name.len, site->name.data);
    }
    if (NS_CPU_UNLIKELY(site->direct_unsupported)) {
        ns_cpu_fault(fn, "native call %.*s.%.*s needs libffi or a host call shim (more than 8 integer or float "
                     "arguments)", site->module.len, site->module.data, site->name.len, site->name.data);
    }
    u64 slots[NS_CPU_FFI_MAX_ARGS];
    for (i32 i = 0; i < nargs; ++i) {
        u64 v = r[regs[i]];
        switch (site->params[i]) {
        case NS_CPU_FFI_STR: v = (u64)ns_rt_to_cstr((i64)v); break;
        case NS_CPU_FFI_REF: v = (u64)ns_rt_native_ptr((i64)v); break;
        case NS_CPU_FFI_ARRAY: v = (u64)ns_rt_array_ptr((i64)v); break;
        default: break;
        }
        slots[i] = v;
    }
    u64 ret[2] = {0, 0};
    if (site->call) {
        ret[0] = site->call(site->fn, slots);
    } else {
#ifdef NS_CPU_HAS_FFI
        void *values[NS_CPU_FFI_MAX_ARGS];
        for (i32 i = 0; i < nargs; ++i) values[i] = &slots[i];
        ffi_call(&site->cif, FFI_FN(site->fn), ret, values);
#elif defined(NS_CPU_HAS_WIN_FFI)
        u64 rax = 0, xmm0 = 0;
        if (!ns_win_ffi_call(site->fn, slots, nargs, &rax, &xmm0)) {
            ns_cpu_fault(fn, "failed to invoke Win64 native call %.*s.%.*s",
                         site->module.len, site->module.data, site->name.len, site->name.data);
        }
        ret[0] = (site->ret == NS_CPU_FFI_F32 || site->ret == NS_CPU_FFI_F64) ? xmm0 : rax;
#else
        // Without libffi the call goes through a fixed signature of eight integer
        // and eight float arguments. On AArch64 and the x86-64 System V ABI the two
        // classes are assigned registers independently, so a callee taking any
        // mix of up to eight of each reads its arguments where it expects them. An
        // f32 travels in the low half of its float register. A signature that
        // does not fit is marked when the image loads and faults above.
        typedef u64 (*ns_cpu_ffi_int)(u64, u64, u64, u64, u64, u64, u64, u64, f64, f64, f64, f64, f64, f64, f64, f64);
        typedef f64 (*ns_cpu_ffi_float)(u64, u64, u64, u64, u64, u64, u64, u64, f64, f64, f64, f64, f64, f64, f64, f64);
        u64 a[8] = {0};
        f64 d[8] = {0};
        i32 na = 0, nd = 0;
        for (i32 i = 0; i < nargs; ++i) {
            u8 kind = site->params[i];
            if (kind == NS_CPU_FFI_F32 || kind == NS_CPU_FFI_F64) {
                u64 bits = kind == NS_CPU_FFI_F32 ? (u64)(u32)slots[i] : slots[i];
                if (nd < 8) memcpy(&d[nd++], &bits, 8);
            } else if (na < 8) {
                a[na++] = slots[i];
            }
        }
        if (site->ret == NS_CPU_FFI_F32 || site->ret == NS_CPU_FFI_F64) {
            f64 out = ((ns_cpu_ffi_float)site->fn)(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7],
                                                   d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]);
            memcpy(&ret[0], &out, 8);
        } else {
            ret[0] = ((ns_cpu_ffi_int)site->fn)(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7],
                                                d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]);
        }
#endif
    }
    u64 v = ret[0];
    switch (site->ret) {
    case NS_CPU_FFI_VOID: v = 0; break;
    case NS_CPU_FFI_I8: v = (u64)(i64)(i8)v; break;
    case NS_CPU_FFI_U8: v = (u64)(u8)v; break;
    case NS_CPU_FFI_I16: v = (u64)(i64)(i16)v; break;
    case NS_CPU_FFI_U16: v = (u64)(u16)v; break;
    case NS_CPU_FFI_I32: v = (u64)(i64)(i32)v; break;
    case NS_CPU_FFI_U32: v = (u64)(u32)v; break;
    case NS_CPU_FFI_F32: v = (u64)(u32)v; break;
    case NS_CPU_FFI_STR: v = (u64)ns_rt_from_cstr((i64)v); break;
    default: break;
    }
    // The result is copied out (a returned str may be one of the arguments),
    // so the C strings handed to the callee can go.
    for (i32 i = 0; i < nargs; ++i) {
        if (site->params[i] == NS_CPU_FFI_STR) ns_rt_free_cstr((i64)slots[i]);
    }
    return v;
}

/* ── interpreter ──────────────────────────────────────────────────────────── */
#define NS_CPU_U32(p) ((u32)(p)[0] | ((u32)(p)[1] << 16))

#if defined(__GNUC__) || defined(__clang__)
#define NS_CPU_THREADED 1
#endif

static inline void ns_cpu_enter_frame(ns_cpu_fn *fn, u64 *r, const u64 *args, i32 nargs) {
    i32 n = nargs < fn->nparams ? nargs : fn->nparams;
    for (i32 i = 0; i < n; ++i) r[i] = args[i];
    for (i32 i = n; i < fn->nparams; ++i) r[i] = 0;
    if (fn->nconst) memcpy(r + fn->nregs, fn->consts, sizeof(u64) * fn->nconst);
}

static ns_noinline u32 ns_cpu_find_case(const ns_cpu_dispatch *d, u64 key) {
    if (d->kind == NS_DISPATCH_STRING) {
        u32 i = (u32)ns_rt_str_hash(key) & (d->size - 1);
        while (d->items[i].target) {
            if (ns_rt_strcmp(key, d->items[i].key) == 0) return d->items[i].target - 1;
            i = (i + 1) & (d->size - 1);
        }
    } else {
        key ^= 1ull << 63;
        u32 lo = 0, hi = d->size;
        while (lo < hi) {
            u32 i = lo + (hi - lo) / 2;
            if (key == d->items[i].key) return d->items[i].target;
            if (key < d->items[i].key) hi = i;
            else lo = i + 1;
        }
    }
    return d->miss;
}

static const i32 ns_cpu_group_size[] = {NS_WORKGROUP_X, NS_WORKGROUP_Y, NS_WORKGROUP_Z};

static void ns_cpu_suspend(ns_cpu_thread *t, ns_cpu_group *group, u64 *base, i32 depth, ns_cpu_frame current) {
    ns_cpu_lane *lane = &t->lanes[group->lane];
    lane->count = t->depth - depth + 1;
    szt frames = sizeof(ns_cpu_frame) * lane->count;
    szt regs = sizeof(u64) * (t->top - base);
    if (frames + regs > lane->capacity) {
        ns_cpu_frame *buf = realloc(lane->frames, frames + regs);
        if (!buf) ns_cpu_fault(current.fn, "cannot save shader lane");
        lane->frames = buf;
        lane->capacity = frames + regs;
    }
    memcpy(lane->frames, t->frames + depth, frames - sizeof(current));
    lane->frames[lane->count - 1] = current;
    memcpy(lane->frames + lane->count, base, regs);
    t->depth = depth;
    group->waiting = true;
}

// A helper can contain a barrier and be called at several distinct sites.
// Compare the whole return path, not just the barrier instruction.
static ns_bool ns_cpu_same_barrier(const ns_cpu_lane *a, const ns_cpu_lane *b) {
    if (a->count != b->count) return false;
    for (i32 i = 0; i < a->count; ++i) {
        if (a->frames[i].pc != b->frames[i].pc) return false;
    }
    return true;
}

static ns_bool ns_cpu_run_lanes(ns_cpu_thread *t, ns_cpu_fn *entry, ns_cpu_group *group) {
    for (;;) {
        ns_bool barrier = false;
        for (i32 i = 0; i < NS_WORKGROUP_LANES; ++i) {
            group->lane = i;
            group->local[0] = i % NS_WORKGROUP_X;
            group->local[1] = i / NS_WORKGROUP_X % NS_WORKGROUP_Y;
            group->local[2] = i / (NS_WORKGROUP_X * NS_WORKGROUP_Y);
            group->waiting = false;
            ns_cpu_exec(t, entry, NULL, 0, group);
            if (!i) barrier = group->waiting;
            else if (barrier != group->waiting ||
                     (barrier && !ns_cpu_same_barrier(&t->lanes[0], &t->lanes[i]))) return false;
        }
        if (!barrier) return true;
        group->resume = true;
    }
}

static ns_bool ns_cpu_run_group(ns_cpu_thread *t, ns_cpu_fn *caller, const i64 *args) {
    // A callback on the same thread must not overwrite suspended lanes.
    if (t->in_group) return false;
    ns_cpu_fn *entry = ns_cpu_thunk_lookup((u64)args[0]);
    if (!entry || entry->nparams) ns_cpu_fault(caller, "shader_host_workgroup requires a compute fn");
    ns_cpu_group group = {0};
    for (i32 axis = 0; axis < 3; ++axis) {
        i32 size = ns_cpu_group_size[axis];
        if (args[axis + 1] < 0 || args[axis + 1] > (INT32_MAX - size + 1) / size)
            ns_cpu_fault(caller, "shader: workgroup ID is out of bounds");
        group.id[axis] = (i32)args[axis + 1];
    }
    if (!t->lanes) t->lanes = calloc(NS_WORKGROUP_LANES, sizeof(ns_cpu_lane));
    if (!t->lanes) return false;

    // Stack scopes from different lanes interleave at barriers. Keep all
    // lane temporaries alive until the dispatch ends, including on a fault.
    i64 mark = ns_rt_scope_enter();
    jmp_buf fault;
    jmp_buf *saved = t->jmp;
    if (saved) {
        if (setjmp(fault)) {
            t->jmp = saved;
            t->in_group = false;
            ns_rt_scope_leave(mark, 0, 0);
            longjmp(*saved, 1);
        }
        t->jmp = &fault;
    }
    t->in_group = true;
    ns_bool ok = ns_cpu_run_lanes(t, entry, &group);
    t->in_group = false;
    t->jmp = saved;
    ns_rt_scope_leave(mark, 0, 0);
    return ok;
}

static u64 ns_cpu_shader_op(ns_cpu_thread *t, ns_cpu_fn *fn, ns_cpu_group *group, const ns_cpu_rt *rt, const i64 *a) {
    if (rt->op == NS_CPU_GROUP_RUN) {
        ns_bool ok = ns_cpu_run_group(t, fn, a);
        ns_rt_current_bounds(&t->heap_mem, &t->heap_cap);
        return ok;
    }
    if (!group) {
        if (rt->op == NS_CPU_GLOBAL_ID) return (u64)ns_rt_shader_global_id(a[0]);
        ns_cpu_fault(fn, "shader: workgroup intrinsics need shader_host_workgroup on CPU");
    }
    if (rt->op == NS_CPU_SHARED_READ || rt->op == NS_CPU_SHARED_WRITE) {
        if ((u64)a[0] >= NS_WORKGROUP_SHARED_F32_COUNT) ns_cpu_fault(fn, "shader: workgroup shared index is out of bounds");
        if (rt->op == NS_CPU_SHARED_READ) return group->shared[a[0]];
        group->shared[a[0]] = (u32)a[1];
        return 0;
    }
    if ((u64)a[0] >= 3) ns_cpu_fault(fn, "shader: invalid invocation axis");
    i32 axis = (i32)a[0];
    if (rt->op == NS_CPU_LOCAL_ID) return group->local[axis];
    if (rt->op == NS_CPU_GROUP_ID) return group->id[axis];
    return group->id[axis] * ns_cpu_group_size[axis] + group->local[axis];
}

static u64 ns_cpu_exec(ns_cpu_thread *t, ns_cpu_fn *entry, const u64 *args, i32 nargs, ns_cpu_group *group) {
    ns_rt_current_bounds(&t->heap_mem, &t->heap_cap);
    u64 *saved_top = t->top;
    i32 base_depth = t->depth;
    u64 debug_activation = ++t->next_activation;
    u64 *r = t->top;
    ns_cpu_fn *fn = entry;
    const ns_bool prof = ns_profile.enabled && ns_cpu_profiled_thread();
    const u16 *pc = entry->code;
    if (group && group->resume) {
        ns_cpu_lane *lane = &t->lanes[group->lane];
        ns_cpu_frame *current = &lane->frames[lane->count - 1];
        fn = current->fn;
        r = current->r;
        pc = current->pc;
        debug_activation = current->debug_activation;
        memcpy(saved_top, lane->frames + lane->count, sizeof(u64) * (r + fn->frame - saved_top));
        memcpy(t->frames + base_depth, lane->frames, sizeof(ns_cpu_frame) * (lane->count - 1));
        t->depth += lane->count - 1;
        if (prof) for (i32 i = base_depth; i < t->depth; ++i) ns_cpu_prof_enter(t->frames[i].fn);
    } else {
        if (NS_CPU_UNLIKELY(r + entry->frame > t->end)) ns_cpu_fault(entry, "register stack overflow");
        ns_cpu_enter_frame(entry, r, args, nargs);
    }
    ns_cpu_module *m = fn->module;
    const u16 *code = fn->code;
    u64 result = 0, returning;
    if (NS_CPU_UNLIKELY(prof)) ns_cpu_prof_enter(fn);

#ifdef NS_CPU_THREADED
    static void *const labels[] = {
#define NS_CPU_OP_LABEL(name, fmt) &&ns_cpu_op_##name,
        NS_CPU_OPS(NS_CPU_OP_LABEL)
#undef NS_CPU_OP_LABEL
        &&ns_cpu_op_DISPATCH,
    };
#define NS_CPU_NEXT() goto *labels[*pc]
#define NS_CPU_CASE(name) ns_cpu_op_##name:
    NS_CPU_NEXT();
#else
#define NS_CPU_NEXT() goto dispatch
#define NS_CPU_CASE(name) case NS_CPU_##name:
dispatch:
    switch ((ns_cpu_op)*pc) {
#endif

#define D r[pc[1]]
#define A r[pc[2]]
#define B r[pc[3]]
#define NS_CPU_BIN(name, expr) NS_CPU_CASE(name) { u64 a = A, b = B; D = (expr); pc += 4; NS_CPU_NEXT(); }
#define NS_CPU_UN(name, expr) NS_CPU_CASE(name) { u64 a = A; D = (expr); pc += 3; NS_CPU_NEXT(); }
#define NS_CPU_BRANCH(name, cond) NS_CPU_CASE(name) { \
        u64 a = r[pc[1]], b = r[pc[2]]; (void)a; (void)b; \
        pc = code + ((cond) ? NS_CPU_U32(pc + 3) : NS_CPU_U32(pc + 5)); NS_CPU_NEXT(); }
#define NS_CPU_LOAD(name, expr) NS_CPU_CASE(name) { \
        const u8 *p = ns_cpu_addr(t, fn, (i64)A + (i32)NS_CPU_U32(pc + 3)); D = (u64)(expr); pc += 5; NS_CPU_NEXT(); }
#define NS_CPU_STORE(name, stmt) NS_CPU_CASE(name) { \
        u8 *p = ns_cpu_addr(t, fn, (i64)r[pc[1]] + (i32)NS_CPU_U32(pc + 2)); u64 v = r[pc[4]]; stmt; pc += 5; NS_CPU_NEXT(); }
#define NS_CPU_AIDX(name, step, expr) NS_CPU_CASE(name) { \
        const u8 *p = ns_cpu_elem(t, fn, (i64)A, (i64)B, step); D = (u64)(expr); pc += 4; NS_CPU_NEXT(); }
#define NS_CPU_ASTORE(name, step, stmt) NS_CPU_CASE(name) { \
        u8 *p = ns_cpu_elem(t, fn, (i64)r[pc[1]], (i64)r[pc[2]], step); u64 v = r[pc[3]]; stmt; pc += 4; NS_CPU_NEXT(); }

    NS_CPU_CASE(DEBUG) {
        const u32 *loc = &m->locs[NS_CPU_U32(pc + 1) * 2];
        ns_str file = m->strings[loc[0]];
        const u16 *next = pc + 3;
        char listing[4096] = "";
        size_t used = 0;
        for (int row = 0; row < 8 && next < code + fn->ncode && used < 3000; ++row) {
            const char *fmt = ns_cpu_op_formats[*next];
            const u16 *operand = next + 1;
            used += (size_t)snprintf(listing + used, sizeof(listing) - used, "%.*s +%u  %s",
                                    (fn->name.len < 160 ? fn->name.len : 160), fn->name.data, (u32)(next - code), ns_cpu_op_names[*next]);
            for (; *fmt; ++fmt) {
                u16 v = *operand;
                switch (*fmt) {
                case 'n':
                    used += (size_t)snprintf(listing + used, sizeof(listing) - used, " (");
                    for (u32 i = 0; i < v && used < 3500; ++i)
                        used += (size_t)snprintf(listing + used, sizeof(listing) - used, i ? ",r%u" : "r%u", operand[i + 1]);
                    used += (size_t)snprintf(listing + used, sizeof(listing) - used, ")");
                    operand += 1 + v;
                    break;
                case 't': case 'w': case 'l':
                    used += (size_t)snprintf(listing + used, sizeof(listing) - used, " #%u", NS_CPU_U32(operand));
                    operand += 2;
                    break;
                case 'x':
                    used += (size_t)snprintf(listing + used, sizeof(listing) - used, " %s", m->rt[v]->name);
                    operand++;
                    break;
                case 'y':
                    used += (size_t)snprintf(listing + used, sizeof(listing) - used, " %.*s.%.*s",
                                            (m->ffi[v].module.len < 160 ? m->ffi[v].module.len : 160), m->ffi[v].module.data, (m->ffi[v].name.len < 160 ? m->ffi[v].name.len : 160), m->ffi[v].name.data);
                    operand++;
                    break;
                case 'f':
                    used += (size_t)snprintf(listing + used, sizeof(listing) - used, " %.*s", (m->fns[v].name.len < 160 ? m->fns[v].name.len : 160), m->fns[v].name.data);
                    operand++;
                    break;
                default:
                    used += (size_t)snprintf(listing + used, sizeof(listing) - used,
                                            (*fmt == 'r' || *fmt == 'd') ? " r%u" : " #%u", v);
                    operand++;
                    break;
                }
                if (used > 3500) break;
            }
            used += (size_t)snprintf(listing + used, sizeof(listing) - used, "\n");
            if (used > 3500 || *next == NS_CPU_RET || *next == NS_CPU_TRAP) break;
            next = operand;
            // DEBUG records source metadata, not a program operation.
            while (next < code + fn->ncode && *next == NS_CPU_DEBUG) next += 3;
        }
        ns_cpu_debug_snapshot snapshot = {t, fn, r, (u32)(pc + 3 - code), debug_activation};
        ns_debug_location(file.data, file.len, (int)loc[1], "emu (ns_cpu)", listing, ns_cpu_debug_write, &snapshot);
        pc += 3;
        NS_CPU_NEXT();
    }
    NS_CPU_CASE(NOP) { pc += 1; NS_CPU_NEXT(); }
    NS_CPU_CASE(MOV) { D = A; pc += 3; NS_CPU_NEXT(); }
    NS_CPU_CASE(ZERO) { D = 0; pc += 2; NS_CPU_NEXT(); }

    NS_CPU_BIN(ADD, a + b)
    NS_CPU_BIN(SUB, a - b)
    NS_CPU_BIN(MUL, a * b)
    NS_CPU_CASE(DIVS) {
        i64 a = (i64)A, b = (i64)B;
        if (NS_CPU_UNLIKELY(b == 0)) ns_cpu_fault(fn, "division by zero");
        D = (u64)(b == -1 ? (i64)(0 - (u64)a) : a / b);
        pc += 4;
        NS_CPU_NEXT();
    }
    NS_CPU_CASE(DIVU) {
        u64 a = A, b = B;
        if (NS_CPU_UNLIKELY(b == 0)) ns_cpu_fault(fn, "division by zero");
        D = a / b;
        pc += 4;
        NS_CPU_NEXT();
    }
    NS_CPU_CASE(MODS) {
        i64 a = (i64)A, b = (i64)B;
        if (NS_CPU_UNLIKELY(b == 0)) ns_cpu_fault(fn, "division by zero");
        D = (u64)(b == -1 ? 0 : a % b);
        pc += 4;
        NS_CPU_NEXT();
    }
    NS_CPU_CASE(MODU) {
        u64 a = A, b = B;
        if (NS_CPU_UNLIKELY(b == 0)) ns_cpu_fault(fn, "division by zero");
        D = a % b;
        pc += 4;
        NS_CPU_NEXT();
    }
    NS_CPU_BIN(AND, a & b)
    NS_CPU_BIN(OR, a | b)
    NS_CPU_BIN(XOR, a ^ b)
    // x86 shifts use the low six bits of the count.
    NS_CPU_BIN(SHL, a << (b & 63))
    NS_CPU_BIN(SHRS, (u64)((i64)a >> (b & 63)))
    NS_CPU_BIN(SHRU, a >> (b & 63))
    NS_CPU_UN(NEG, 0 - a)
    // i32 arithmetic: the 64-bit result wrapped to 32 bits and sign-extended.
    NS_CPU_BIN(ADDW, (u64)(i64)(i32)(u32)(a + b))
    NS_CPU_BIN(SUBW, (u64)(i64)(i32)(u32)(a - b))
    NS_CPU_BIN(MULW, (u64)(i64)(i32)(u32)(a * b))
    NS_CPU_BIN(SHLW, (u64)(i64)(i32)(u32)(a << (b & 63)))
    NS_CPU_UN(NEGW, (u64)(i64)(i32)(u32)(0 - a))
    NS_CPU_UN(NOT, (u64)(a == 0))
    NS_CPU_CASE(ADDI) { D = A + (u64)(i64)(i32)NS_CPU_U32(pc + 3); pc += 5; NS_CPU_NEXT(); }

    NS_CPU_BIN(FADD64, ns_cpu_b64(ns_cpu_f64(a) + ns_cpu_f64(b)))
    NS_CPU_BIN(FSUB64, ns_cpu_b64(ns_cpu_f64(a) - ns_cpu_f64(b)))
    NS_CPU_BIN(FMUL64, ns_cpu_b64(ns_cpu_f64(a) * ns_cpu_f64(b)))
    NS_CPU_BIN(FDIV64, ns_cpu_b64(ns_cpu_f64(a) / ns_cpu_f64(b)))
    NS_CPU_BIN(FADD32, ns_cpu_b32(ns_cpu_f32(a) + ns_cpu_f32(b)))
    NS_CPU_BIN(FSUB32, ns_cpu_b32(ns_cpu_f32(a) - ns_cpu_f32(b)))
    NS_CPU_BIN(FMUL32, ns_cpu_b32(ns_cpu_f32(a) * ns_cpu_f32(b)))
    NS_CPU_BIN(FDIV32, ns_cpu_b32(ns_cpu_f32(a) / ns_cpu_f32(b)))
    NS_CPU_UN(FNEG64, a ^ 0x8000000000000000ull)
    NS_CPU_UN(FNEG32, a ^ 0x80000000ull)

    NS_CPU_BIN(EQ, (u64)(a == b))
    NS_CPU_BIN(NE, (u64)(a != b))
    NS_CPU_BIN(LTS, (u64)((i64)a < (i64)b))
    NS_CPU_BIN(LES, (u64)((i64)a <= (i64)b))
    NS_CPU_BIN(LTU, (u64)(a < b))
    NS_CPU_BIN(LEU, (u64)(a <= b))
    NS_CPU_BIN(FEQ64, (u64)(ns_cpu_f64(a) == ns_cpu_f64(b)))
    NS_CPU_BIN(FNE64, (u64)(ns_cpu_f64(a) != ns_cpu_f64(b)))
    NS_CPU_BIN(FLT64, (u64)(ns_cpu_f64(a) < ns_cpu_f64(b)))
    NS_CPU_BIN(FLE64, (u64)(ns_cpu_f64(a) <= ns_cpu_f64(b)))
    NS_CPU_BIN(FEQ32, (u64)(ns_cpu_f32(a) == ns_cpu_f32(b)))
    NS_CPU_BIN(FNE32, (u64)(ns_cpu_f32(a) != ns_cpu_f32(b)))
    NS_CPU_BIN(FLT32, (u64)(ns_cpu_f32(a) < ns_cpu_f32(b)))
    NS_CPU_BIN(FLE32, (u64)(ns_cpu_f32(a) <= ns_cpu_f32(b)))

    NS_CPU_CASE(JMP) { pc = code + NS_CPU_U32(pc + 1); NS_CPU_NEXT(); }
    NS_CPU_CASE(BNZ) { pc = code + (r[pc[1]] ? NS_CPU_U32(pc + 2) : NS_CPU_U32(pc + 4)); NS_CPU_NEXT(); }
    NS_CPU_BRANCH(BEQ, a == b)
    NS_CPU_BRANCH(BNE, a != b)
    NS_CPU_BRANCH(BLTS, (i64)a < (i64)b)
    NS_CPU_BRANCH(BLES, (i64)a <= (i64)b)
    NS_CPU_BRANCH(BLTU, a < b)
    NS_CPU_BRANCH(BLEU, a <= b)
    NS_CPU_BRANCH(BFEQ64, ns_cpu_f64(a) == ns_cpu_f64(b))
    NS_CPU_BRANCH(BFNE64, ns_cpu_f64(a) != ns_cpu_f64(b))
    NS_CPU_BRANCH(BFLT64, ns_cpu_f64(a) < ns_cpu_f64(b))
    NS_CPU_BRANCH(BFLE64, ns_cpu_f64(a) <= ns_cpu_f64(b))
    NS_CPU_BRANCH(BFEQ32, ns_cpu_f32(a) == ns_cpu_f32(b))
    NS_CPU_BRANCH(BFNE32, ns_cpu_f32(a) != ns_cpu_f32(b))
    NS_CPU_BRANCH(BFLT32, ns_cpu_f32(a) < ns_cpu_f32(b))
    NS_CPU_BRANCH(BFLE32, ns_cpu_f32(a) <= ns_cpu_f32(b))

    NS_CPU_UN(SEXT8, (u64)(i64)(i8)a)
    NS_CPU_UN(ZEXT8, (u64)(u8)a)
    NS_CPU_UN(SEXT16, (u64)(i64)(i16)a)
    NS_CPU_UN(ZEXT16, (u64)(u16)a)
    NS_CPU_UN(SEXT32, (u64)(i64)(i32)a)
    NS_CPU_UN(ZEXT32, (u64)(u32)a)
    NS_CPU_UN(I2F64, ns_cpu_b64((f64)(i64)a))
    NS_CPU_UN(I2F32, ns_cpu_b32((f32)(i64)a))
    NS_CPU_UN(F64TOI, (u64)ns_cpu_ftoi(ns_cpu_f64(a)))
    NS_CPU_UN(F32TOI, (u64)ns_cpu_ftoi((f64)ns_cpu_f32(a)))
    NS_CPU_UN(F32TO64, ns_cpu_b64((f64)ns_cpu_f32(a)))
    NS_CPU_UN(F64TO32, ns_cpu_b32((f32)ns_cpu_f64(a)))

    NS_CPU_LOAD(LD8S, (i64)(i8)p[0])
    NS_CPU_LOAD(LD8U, p[0])
    NS_CPU_LOAD(LD16S, (i64)ns_cpu_rd_i16(p))
    NS_CPU_LOAD(LD16U, ns_cpu_rd_u16(p))
    NS_CPU_LOAD(LD32, (i64)ns_cpu_rd_i32(p))
    NS_CPU_LOAD(LD32U, (u64)ns_cpu_rd_u32(p))
    NS_CPU_LOAD(LD64, ns_cpu_rd_i64(p))
    NS_CPU_CASE(LDX64) { D = (u64)ns_cpu_rd_i64(ns_cpu_addr(t, fn, (i64)(A + B))); pc += 4; NS_CPU_NEXT(); }
    NS_CPU_STORE(ST8, p[0] = (u8)v)
    NS_CPU_STORE(ST16, ns_cpu_wr16(p, (u16)v))
    NS_CPU_STORE(ST32, ns_cpu_wr32(p, (u32)v))
    NS_CPU_STORE(ST64, ns_cpu_wr64(p, v))
    NS_CPU_CASE(STCOPY) {
        u32 size = NS_CPU_U32(pc + 5);
        if (size > 0) {
            u8 *dst = ns_cpu_addr(t, fn, (i64)r[pc[1]] + (i32)NS_CPU_U32(pc + 2));
            const u8 *src = ns_cpu_addr(t, fn, (i64)r[pc[4]]);
            memcpy(dst, src, size);
        }
        pc += 7;
        NS_CPU_NEXT();
    }
    NS_CPU_AIDX(AIDX8S, 1, (i64)(i8)p[0])
    NS_CPU_AIDX(AIDX8U, 1, p[0])
    NS_CPU_AIDX(AIDX16S, 2, (i64)ns_cpu_rd_i16(p))
    NS_CPU_AIDX(AIDX16U, 2, ns_cpu_rd_u16(p))
    NS_CPU_AIDX(AIDX32, 4, (i64)ns_cpu_rd_i32(p))
    NS_CPU_AIDX(AIDX32U, 4, (u64)ns_cpu_rd_u32(p))
    NS_CPU_AIDX(AIDX64, 8, ns_cpu_rd_i64(p))
    NS_CPU_CASE(ASLOT) {
        D = (u64)ns_cpu_elem_at(t, fn, (i64)A, (i64)B, (i64)NS_CPU_U32(pc + 4));
        pc += 6;
        NS_CPU_NEXT();
    }
    NS_CPU_ASTORE(AST8, 1, p[0] = (u8)v)
    NS_CPU_ASTORE(AST16, 2, ns_cpu_wr16(p, (u16)v))
    NS_CPU_ASTORE(AST32, 4, ns_cpu_wr32(p, (u32)v))
    NS_CPU_ASTORE(AST64, 8, ns_cpu_wr64(p, v))
    NS_CPU_CASE(ASTCOPY) {
        u32 stride = NS_CPU_U32(pc + 4);
        u8 *dst = ns_cpu_elem(t, fn, (i64)r[pc[1]], (i64)r[pc[2]], (i64)stride);
        memcpy(dst, ns_cpu_addr(t, fn, (i64)r[pc[3]]), stride);
        pc += 6;
        NS_CPU_NEXT();
    }

    NS_CPU_CASE(GGET) { D = m->globals[pc[2]]; pc += 3; NS_CPU_NEXT(); }
    NS_CPU_CASE(GSET) { m->globals[pc[1]] = r[pc[2]]; pc += 3; NS_CPU_NEXT(); }

    NS_CPU_CASE(CALL) {
        ns_cpu_fn *callee = &m->fns[pc[2]];
        u32 n = pc[3];
        u64 *nr = r + fn->frame;
        if (NS_CPU_UNLIKELY(nr + callee->frame > t->end)) ns_cpu_fault(callee, "register stack overflow");
        if (NS_CPU_UNLIKELY(t->depth >= NS_CPU_MAX_DEPTH)) ns_cpu_fault(callee, "call stack overflow");
        u32 np = callee->nparams;
        u32 k = n < np ? n : np;
        for (u32 i = 0; i < k; ++i) nr[i] = r[pc[4 + i]];
        for (u32 i = k; i < np; ++i) nr[i] = 0;
        if (callee->nconst) memcpy(nr + callee->nregs, callee->consts, sizeof(u64) * callee->nconst);
        ns_cpu_frame *f = &t->frames[t->depth++];
        f->pc = pc + 4 + n;
        f->fn = fn;
        f->r = r;
        f->dst = pc[1];
        f->debug_activation = debug_activation;
        debug_activation = ++t->next_activation;
        r = nr;
        fn = callee;
        code = pc = fn->code;
        if (NS_CPU_UNLIKELY(prof)) ns_cpu_prof_enter(fn);
        NS_CPU_NEXT();
    }
    NS_CPU_CASE(CALLI) {
        u32 n = pc[4];
        i64 fnval = (i64)A;
        u64 target = fnval > 0 ? (u64)ns_cpu_rd_i64(ns_cpu_addr(t, fn, fnval)) : 0;
        ns_cpu_cache *cache = &m->cache[pc[3]];
        ns_cpu_fn *callee = cache->fn;
        if (!callee || (u64)(uintptr_t)ns_cpu_thunks[callee->thunk] != target) {
            callee = target ? ns_cpu_thunk_lookup(target) : ns_null;
            if (callee) cache->fn = callee;
        }
        if (!callee) {
            // Not an ns function: a code pointer native code handed over.
            if (!target) ns_cpu_fault(fn, "call through a nil function value");
            i64 a[8] = {0};
            for (u32 i = 0; i < n && i < 8; ++i) a[i] = (i64)r[pc[5 + i]];
            t->top = r + fn->frame;
            D = (u64)((ns_cpu_thunk_ptr)(uintptr_t)target)(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]);
            ns_rt_current_bounds(&t->heap_mem, &t->heap_cap);
            pc += 5 + n;
            NS_CPU_NEXT();
        }
        u64 *nr = r + fn->frame;
        if (NS_CPU_UNLIKELY(nr + callee->frame > t->end)) ns_cpu_fault(callee, "register stack overflow");
        if (NS_CPU_UNLIKELY(t->depth >= NS_CPU_MAX_DEPTH)) ns_cpu_fault(callee, "call stack overflow");
        u32 np = callee->nparams;
        u32 k = n < np ? n : np;
        for (u32 i = 0; i < k; ++i) nr[i] = r[pc[5 + i]];
        for (u32 i = k; i < np; ++i) nr[i] = 0;
        if (callee->nconst) memcpy(nr + callee->nregs, callee->consts, sizeof(u64) * callee->nconst);
        ns_cpu_frame *f = &t->frames[t->depth++];
        f->pc = pc + 5 + n;
        f->fn = fn;
        f->r = r;
        f->dst = pc[1];
        f->debug_activation = debug_activation;
        debug_activation = ++t->next_activation;
        r = nr;
        fn = callee;
        m = fn->module;
        code = pc = fn->code;
        if (NS_CPU_UNLIKELY(prof)) ns_cpu_prof_enter(fn);
        NS_CPU_NEXT();
    }
    NS_CPU_CASE(RT) {
        const ns_cpu_rt *rt = m->rt[pc[2]];
        u32 n = pc[3];
        i64 a[8] = {0};
        for (u32 i = 0; i < n && i < 8; ++i) a[i] = (i64)r[pc[4 + i]];
        t->top = r + fn->frame;
        if (NS_CPU_UNLIKELY(rt->op != NS_CPU_NATIVE)) {
            if (group && rt->op == NS_CPU_BARRIER) {
                if (prof) for (i32 i = base_depth; i <= t->depth; ++i) ns_profile_leave(ns_profile_now_ms());
                D = 0;
                ns_cpu_suspend(t, group, saved_top, base_depth, (ns_cpu_frame){pc + 4 + n, fn, r, 0, debug_activation});
                goto done;
            }
            D = ns_cpu_shader_op(t, fn, group, rt, a);
        } else if (group && rt->fn == (void *)(uintptr_t)ns_rt_scope_enter) {
            D = 0;
        } else if (group && rt->fn == (void *)(uintptr_t)ns_rt_scope_leave) {
            D = (u64)a[1];
        } else {
            D = (u64)ns_cpu_rt_invoke(rt, a);
        }
        pc += 4 + n;
        NS_CPU_NEXT();
    }
    NS_CPU_CASE(FFI) {
        u32 n = pc[3];
        t->top = r + fn->frame;
        ns_cpu_ffi_site *site = &m->ffi[pc[2]];
        if (NS_CPU_UNLIKELY(prof)) {
            f64 start = ns_profile_now_ms();
            D = ns_cpu_ffi_invoke(fn, site, r, pc + 4, (i32)n);
            ns_profile_record_ffi_id(ns_cpu_prof_site(site), start, ns_profile_now_ms() - start);
        } else {
            D = ns_cpu_ffi_invoke(fn, site, r, pc + 4, (i32)n);
        }
        ns_rt_current_bounds(&t->heap_mem, &t->heap_cap);
        pc += 4 + n;
        NS_CPU_NEXT();
    }
    NS_CPU_CASE(FNADDR) {
        ns_cpu_fn *target = &m->fns[pc[2]];
        D = (u64)(uintptr_t)ns_cpu_thunks[target->thunk];
        pc += 3;
        NS_CPU_NEXT();
    }
    NS_CPU_CASE(DISPATCH) {
        const ns_cpu_dispatch *d = fn->dispatch + NS_CPU_U32(pc + 2);
        u64 key = r[pc[1]];
        u32 target = d->miss;
        if (d->table) {
            u64 index = (key ^ (1ull << 63)) - d->base;
            if (index < d->size) {
                target = d->table[index];
                if (d->kind == NS_DISPATCH_RETURN) {
                    returning = r[target];
                    goto return_value;
                }
            }
        } else target = ns_cpu_find_case(d, key);
        pc = code + target;
        NS_CPU_NEXT();
    }
    NS_CPU_CASE(RET) {
        returning = r[pc[1]];
return_value:
        if (NS_CPU_UNLIKELY(prof)) ns_profile_leave(ns_profile_now_ms());
        if (t->depth == base_depth) {
            result = returning;
            goto done;
        }
        ns_cpu_frame *f = &t->frames[--t->depth];
        debug_activation = f->debug_activation;
        r = f->r;
        fn = f->fn;
        m = fn->module;
        code = fn->code;
        pc = f->pc;
        r[f->dst] = returning;
        NS_CPU_NEXT();
    }
    NS_CPU_CASE(ASSERT) {
        if (NS_CPU_UNLIKELY(!r[pc[1]])) {
            const u32 *loc = &m->locs[NS_CPU_U32(pc + 2) * 2];
            ns_str file = m->strings[loc[0]];
            ns_cpu_fault(fn, "assertion failed at %.*s:%u", file.len, file.data, loc[1]);
        }
        pc += 4;
        NS_CPU_NEXT();
    }
    NS_CPU_CASE(TRAP) {
        const u32 *loc = &m->locs[NS_CPU_U32(pc + 1) * 2];
        ns_str file = m->strings[loc[0]];
        ns_cpu_fault(fn, "trap at %.*s:%u", file.len, file.data, loc[1]);
    }

#ifndef NS_CPU_THREADED
    default: ns_cpu_fault(fn, "bad opcode %u", (unsigned)*pc);
    }
#endif

#undef D
#undef A
#undef B
#undef NS_CPU_BIN
#undef NS_CPU_UN
#undef NS_CPU_BRANCH
#undef NS_CPU_LOAD
#undef NS_CPU_STORE
#undef NS_CPU_AIDX
#undef NS_CPU_ASTORE
#undef NS_CPU_NEXT
#undef NS_CPU_CASE

done:
    t->top = saved_top;
    return result;
}

/* ── image reader ─────────────────────────────────────────────────────────── */
typedef struct ns_cpu_reader {
    const u8 *p, *end;
    ns_bool bad;
} ns_cpu_reader;

static ns_bool ns_cpu_need(ns_cpu_reader *rd, szt n) {
    if (rd->bad || (szt)(rd->end - rd->p) < n) {
        rd->bad = true;
        return false;
    }
    return true;
}

static u8 ns_cpu_r8(ns_cpu_reader *rd) {
    if (!ns_cpu_need(rd, 1)) return 0;
    return *rd->p++;
}

static u16 ns_cpu_r16(ns_cpu_reader *rd) {
    if (!ns_cpu_need(rd, 2)) return 0;
    u16 v = (u16)(rd->p[0] | (rd->p[1] << 8));
    rd->p += 2;
    return v;
}

static u32 ns_cpu_r32(ns_cpu_reader *rd) {
    u32 lo = ns_cpu_r16(rd);
    u32 hi = ns_cpu_r16(rd);
    return lo | (hi << 16);
}

static u64 ns_cpu_r64(ns_cpu_reader *rd) {
    u64 lo = ns_cpu_r32(rd);
    u64 hi = ns_cpu_r32(rd);
    return lo | (hi << 32);
}

ns_bool ns_cpu_image_is(const u8 *data, szt size) {
    return data && size >= 8 && memcmp(data, NS_CPU_IMAGE_MAGIC, 5) == 0 && data[5] == 0;
}

/* ── verifier ─────────────────────────────────────────────────────────────── */
static ns_bool ns_cpu_is_terminator(u16 op) {
    return op == NS_CPU_JMP || op == NS_CPU_RET || op == NS_CPU_TRAP ||
           (op >= NS_CPU_BNZ && op <= NS_CPU_BFLE32);
}

// Fuse only after verification. Keep every original block address, including
// interior branch targets. The on-disk ISA and the two emitters stay compatible.
typedef struct ns_cpu_test {
    u64 key;
    u32 hit, miss;
    u16 subject, temp;
    ns_bool string;
} ns_cpu_test;

static ns_bool ns_cpu_read_test(ns_cpu_fn *fn, u32 pc, const u8 *starts, const u32 *reads, ns_cpu_test *t) {
    const u16 *p = fn->code + pc;
    ns_bool negative = *p == NS_CPU_NEG || *p == NS_CPU_NEGW;
    if (negative) {
        if (p[2] < fn->nregs || reads[p[1]] != 1 || starts[pc + 3] != 1) return false;
        p += 3;
    }
    t->string = !negative && *p == NS_CPU_RT;
    if (t->string) {
        if (fn->module->rt[p[2]]->fn != (void *)(uintptr_t)ns_rt_strcmp || p[3] != 2 ||
            p[5] < fn->nregs || !fn->literal || !fn->literal[p[5] - fn->nregs] ||
            p[1] == p[4] || starts[pc + 6] != 1) return false;
        t->subject = p[4];
        t->key = fn->consts[p[5] - fn->nregs];
        t->temp = p[1];
        p += 6;
    }
    if (*p != NS_CPU_BEQ) return false;
    u16 left = p[1], right = p[2];
    p += 3;
    if (negative) {
        const u16 *neg = fn->code + pc;
        if (right != neg[1]) return false;
        u64 bits = 0 - fn->consts[neg[2] - fn->nregs];
        t->key = *neg == NS_CPU_NEGW ? (u64)(i64)(i32)(u32)bits : bits;
        t->subject = left;
    } else if (right < fn->nregs) return false;
    u64 value = negative ? t->key : fn->consts[right - fn->nregs];
    if (t->string) {
        if (left != t->temp || value != 0) return false;
    } else {
        t->subject = left;
        t->key = value;
    }
    t->hit = NS_CPU_U32(p);
    t->miss = NS_CPU_U32(p + 2);
    return t->miss > pc;
}

static int ns_cpu_compare_case(const void *a, const void *b) {
    u64 x = ((const ns_cpu_test *)a)->key, y = ((const ns_cpu_test *)b)->key;
    return (x > y) - (x < y);
}

static void ns_cpu_make_dispatch(ns_cpu_fn *fn, u32 pc, ns_cpu_test *tests, u32 count) {
    ns_cpu_dispatch d = {.miss = tests[count - 1].miss};
    if (tests->string) {
        d.size = 16;
        while (d.size < count * 2) d.size *= 2;
        d.kind = NS_DISPATCH_STRING;
        d.items = calloc(d.size, sizeof(*d.items));
        if (!d.items) return;
        for (u32 i = 0; i < count; ++i) {
            u32 slot = (u32)ns_rt_str_hash(tests[i].key) & (d.size - 1);
            while (d.items[slot].target) slot = (slot + 1) & (d.size - 1);
            d.items[slot] = (ns_cpu_item){tests[i].key, tests[i].hit + 1};
        }
    } else {
        // Bias signed values so a cluster spanning zero still fits a table.
        for (u32 i = 0; i < count; ++i) tests[i].key ^= (1ull << 63);
        qsort(tests, count, sizeof(*tests), ns_cpu_compare_case);
        for (u32 i = 1; i < count; ++i) if (tests[i].key == tests[i - 1].key) return;
        d.base = tests[0].key;
        u64 span = tests[count - 1].key - d.base;
        if (span < 2ull * count && span < 4096) {
            d.size = (u32)span + 1;
            d.table = malloc(d.size * sizeof(*d.table));
            if (!d.table) return;
            d.kind = NS_DISPATCH_JUMP;
            for (u32 i = 0; i < d.size; ++i) d.table[i] = d.miss;
            for (u32 i = 0; i < count; ++i) d.table[tests[i].key - d.base] = tests[i].hit;
            // A table of return operands bypasses the extra RET dispatch.
            u32 i = 0;
            while (i < d.size && fn->code[d.table[i]] == NS_CPU_RET) ++i;
            if (i == d.size) {
                d.kind = NS_DISPATCH_RETURN;
                for (i = 0; i < d.size; ++i) d.table[i] = fn->code[d.table[i] + 1];
            }
        } else {
            d.size = count;
            d.kind = NS_DISPATCH_SPARSE;
            d.items = malloc(count * sizeof(*d.items));
            if (!d.items) return;
            for (u32 i = 0; i < count; ++i) d.items[i] = (ns_cpu_item){tests[i].key, tests[i].hit};
        }
    }
    u32 index = (u32)ns_array_length(fn->dispatch);
    ns_array_push(fn->dispatch, d);
    u16 *p = fn->code + pc;
    u32 prefix = (*p == NS_CPU_NEG || *p == NS_CPU_NEGW) ? 3 : 0;
    u32 width = prefix + (p[prefix] == NS_CPU_BEQ ? 7 : 6);
    p[0] = NS_CPU_DISPATCH;
    p[1] = tests->subject;
    p[2] = (u16)index;
    p[3] = (u16)(index >> 16);
    for (u32 i = 4; i < width; ++i) p[i] = NS_CPU_NOP;
}

static void ns_cpu_plan_dispatch(ns_cpu_fn *fn, u8 *starts) {
    // Skipped comparisons must write only dead temporaries. Count every
    // source operand, including variadic arguments and uses in other blocks.
    u32 *reads = calloc(fn->frame, sizeof(*reads));
    if (!reads) return;
    for (u32 pc = 0; pc < fn->ncode;) {
        const char *fmt = ns_cpu_op_formats[fn->code[pc++]];
        for (; *fmt; ++fmt, ++pc) {
            if (*fmt == 'r') ++reads[fn->code[pc]];
            if (*fmt == 'n') {
                u32 n = fn->code[pc];
                while (n--) ++reads[fn->code[++pc]];
            }
            if (*fmt == 'w' || *fmt == 'l' || *fmt == 't') ++pc;
        }
    }
    // nsc emits compare + BNZ. Fuse the pair even for short chains and
    // tree pivots. A branch entering the BNZ or a live comparison result
    // would make that rewrite invalid. Keep the original offsets intact.
    for (u32 pc = 0; pc < fn->ncode; ++pc) {
        u16 *p = fn->code + pc;
        if (!starts[pc] || *p < NS_CPU_EQ || *p > NS_CPU_LEU || p[4] != NS_CPU_BNZ ||
            starts[pc + 4] != 1 || p[5] != p[1] || reads[p[1]] != 1) continue;
        p[0] = NS_CPU_BEQ + (p[0] - NS_CPU_EQ);
        p[1] = p[2];
        p[2] = p[3];
        memmove(p + 3, p + 6, 4 * sizeof(*p));
        p[7] = p[8] = p[9] = NS_CPU_NOP;
        starts[pc + 4] = 0;
    }
    ns_cpu_test *tests = NULL;
    for (u32 pc = 0; pc < fn->ncode; ++pc) {
        if (!starts[pc] || starts[pc] == 3) continue;
        ns_cpu_test t = {0};
        if (!ns_cpu_read_test(fn, pc, starts, reads, &t)) continue;
        u32 at = pc;
        do {
            if (tests && ns_array_length(tests) && (t.subject != tests->subject || t.string != tests->string ||
                (t.string && t.temp != tests->temp))) break;
            starts[at] = 3;
            ns_array_push(tests, t);
            at = t.miss;
        } while (starts[at] != 3 && ns_cpu_read_test(fn, at, starts, reads, &t));
        u32 n = (u32)ns_array_length(tests);
        if (n >= 8 && (!tests->string || reads[tests->temp] == n))
            ns_cpu_make_dispatch(fn, pc, tests, n);
        ns_array_set_length(tests, 0);
    }
    ns_array_free(tests);
    free(reads);
}

// Walk every instruction of `fn`: the opcode must exist, its operands must fit
// in the code, every register must lie in the frame (destinations below the
// constants), every table index must exist, every branch must land on an
// instruction, and the last one must not fall off the end of the code.
static ns_bool ns_cpu_verify_fn(ns_cpu_module *m, ns_cpu_fn *fn, char *err, szt errlen) {
    u32 n = fn->ncode;
    const u16 *c = fn->code;
    u8 *starts = calloc(n + 1, 1);
    u32 *targets = ns_null;
    u32 pc = 0;
    u16 last = NS_CPU_NOP;
    u32 tests = 0;
    ns_bool debug = false;
    ns_bool ok = true;
#define NS_CPU_BAD(...) do { snprintf(err, errlen, __VA_ARGS__); ok = false; goto out; } while (0)
    if (n == 0) NS_CPU_BAD("empty code");
    while (pc < n) {
        starts[pc] = 1;
        u16 op = c[pc];
        if (op >= NS_CPU_OP_COUNT) NS_CPU_BAD("bad opcode %u at %u", (unsigned)op, pc);
        last = op;
        if (op == NS_CPU_DEBUG) debug = true;
        if (op == NS_CPU_BEQ || op == NS_CPU_EQ) ++tests;
        u32 at = pc + 1;
        for (const char *f = ns_cpu_op_formats[op]; *f; ++f) {
            u32 width = (*f == 't' || *f == 'w' || *f == 'l') ? 2 : 1;
            if (at + width > n) NS_CPU_BAD("truncated %s at %u", ns_cpu_op_names[op], pc);
            u32 v = c[at];
            switch (*f) {
            case 'd': if (v >= fn->nregs) NS_CPU_BAD("destination r%u out of frame at %u", v, pc); break;
            case 'r': if (v >= fn->frame) NS_CPU_BAD("register r%u out of frame at %u", v, pc); break;
            case 't': ns_array_push(targets, NS_CPU_U32(c + at)); break;
            case 'w': break;
            case 'f':
                if (v >= m->nfn) NS_CPU_BAD("function %u out of range at %u", v, pc);
                if (op == NS_CPU_FNADDR && m->fns[v].thunk < 0) {
                    // Reserve a thunk now so FNADDR never has to.
                    for (i32 i = 0; i < NS_CPU_THUNKS; ++i) {
                        if (!ns_cpu_thunk_fn[i]) {
                            ns_cpu_thunk_fn[i] = &m->fns[v];
                            m->fns[v].thunk = i;
                            break;
                        }
                    }
                    if (m->fns[v].thunk < 0) NS_CPU_BAD("more than %d function values", NS_CPU_THUNKS);
                }
                break;
            case 'g': if (v >= m->nglobals) NS_CPU_BAD("global %u out of range at %u", v, pc); break;
            case 'x': if (v >= m->nrt) NS_CPU_BAD("helper %u out of range at %u", v, pc); break;
            case 'y': if (v >= m->nffi) NS_CPU_BAD("foreign call %u out of range at %u", v, pc); break;
            case 'k': if (v >= m->ncache) NS_CPU_BAD("call cache %u out of range at %u", v, pc); break;
            case 'l': if (NS_CPU_U32(c + at) >= m->nlocs) NS_CPU_BAD("location out of range at %u", pc); break;
            case 'n': {
                if (at + 1 + v > n) NS_CPU_BAD("truncated argument list at %u", pc);
                if (op == NS_CPU_RT && v > 8) NS_CPU_BAD("helper call with %u arguments at %u", v, pc);
                if (op == NS_CPU_FFI && v != m->ffi[c[at - 1]].nparams) {
                    NS_CPU_BAD("foreign call arity mismatch at %u", pc);
                }
                for (u32 i = 0; i < v; ++i) {
                    if (c[at + 1 + i] >= fn->frame) NS_CPU_BAD("argument register out of frame at %u", pc);
                }
                width = 1 + v;
            } break;
            default: NS_CPU_BAD("bad operand format");
            }
            at += width;
        }
        pc = at;
    }
    if (!ns_cpu_is_terminator(last)) NS_CPU_BAD("code falls off the end");
    for (i32 i = 0, l = (i32)ns_array_length(targets); i < l; ++i) {
        if (targets[i] >= n || !starts[targets[i]]) NS_CPU_BAD("branch into the middle of an instruction");
        starts[targets[i]] = 2;
    }
    if (tests >= 2 && !debug) ns_cpu_plan_dispatch(fn, starts);
out:
#undef NS_CPU_BAD
    free(starts);
    ns_array_free(targets);
    return ok;
}

/* ── linking ──────────────────────────────────────────────────────────────── */
static void *ns_cpu_default_resolve(ns_cpu_module *m, ns_str module, ns_str name) {
    char sym[256];
    snprintf(sym, sizeof(sym), "%.*s", name.len, name.data);
#if defined(NS_CPU_HAS_FFI) || defined(NS_CPU_HAS_WIN_FFI) || !defined(_WIN32)
    if (module.len == 0) return ns_dl_sym(NS_DL_DEFAULT, sym);
    void *handle = ns_null;
    ns_bool found = false;
    for (i32 i = 0, l = (i32)ns_array_length(m->libs); i < l; ++i) {
        if (ns_str_equals(m->libs[i].module, module)) {
            handle = m->libs[i].handle;
            found = true;
            break;
        }
    }
#ifndef NS_XCLIB
    if (!found) {
        ns_str dirs[2] = {m->host.lib_path, m->host.lib_fallback_path};
        for (i32 d = 0; d < 2 && !handle; ++d) {
            if (!dirs[d].data || dirs[d].len == 0) continue;
            char path[1024];
            snprintf(path, sizeof(path), "%.*s/%.*s%.*s", dirs[d].len, dirs[d].data, module.len, module.data,
                     ns_lib_ext.len, ns_lib_ext.data);
            handle = ns_dl_open(path);
        }
        ns_cpu_lib lib = {.module = module, .handle = handle};
        ns_array_push(m->libs, lib);
    }
#else
    ns_unused(found);
#endif
    void *fn = handle ? ns_dl_sym(handle, sym) : ns_null;
    if (!fn) fn = ns_dl_sym(NS_DL_DEFAULT, sym);
    return fn;
#else
    ns_unused(m);
    ns_unused(module);
    return ns_null;
#endif
}

#ifdef NS_CPU_HAS_FFI
static ffi_type *ns_cpu_ffi_type(u8 kind) {
    switch (kind) {
    case NS_CPU_FFI_VOID: return &ffi_type_void;
    case NS_CPU_FFI_I8: return &ffi_type_sint8;
    case NS_CPU_FFI_U8: return &ffi_type_uint8;
    case NS_CPU_FFI_I16: return &ffi_type_sint16;
    case NS_CPU_FFI_U16: return &ffi_type_uint16;
    case NS_CPU_FFI_I32: return &ffi_type_sint32;
    case NS_CPU_FFI_U32: return &ffi_type_uint32;
    case NS_CPU_FFI_F32: return &ffi_type_float;
    case NS_CPU_FFI_F64: return &ffi_type_double;
    case NS_CPU_FFI_STR:
    case NS_CPU_FFI_REF:
    case NS_CPU_FFI_ARRAY: return &ffi_type_pointer;
    default: return &ffi_type_sint64;
    }
}
#endif

static void *ns_cpu_resolve_site(ns_cpu_module *m, ns_cpu_ffi_site *site) {
    char mod[128], sym[256];
    snprintf(mod, sizeof(mod), "%.*s", site->module.len, site->module.data);
    snprintf(sym, sizeof(sym), "%.*s", site->name.len, site->name.data);
    return m->host.resolve ? m->host.resolve(m->host.user, mod, sym)
                           : ns_cpu_default_resolve(m, site->module, site->name);
}

// Symbols are looked up when the image loads, but one that is missing only
// faults when a call reaches it: an image keeps loading on a host that lacks a
// module it does not use there. Nothing is resolved later, so running code
// never touches the loader's tables from several threads.
static ns_bool ns_cpu_link_ffi(ns_cpu_module *m, ns_cpu_ffi_site *site, char *err, szt errlen) {
    char mod[128], sym[256];
    snprintf(mod, sizeof(mod), "%.*s", site->module.len, site->module.data);
    snprintf(sym, sizeof(sym), "%.*s", site->name.len, site->name.data);
    if (m->host.resolve_call) {
        void *target = ns_null;
        ns_cpu_native_call call = m->host.resolve_call(m->host.user, mod, sym, &target);
        if (call && target) {
            site->call = call;
            site->fn = target;
            return true;
        }
    }
    site->fn = ns_cpu_resolve_site(m, site);
#ifdef NS_CPU_HAS_FFI
    site->types = malloc(sizeof(ffi_type *) * (site->nparams + 1));
    for (i32 i = 0; i < site->nparams; ++i) site->types[i] = ns_cpu_ffi_type(site->params[i]);
    if (ffi_prep_cif(&site->cif, FFI_DEFAULT_ABI, site->nparams, ns_cpu_ffi_type(site->ret), site->types) != FFI_OK) {
        snprintf(err, errlen, "cannot prepare the native call %.100s.%.100s", mod, sym);
        return false;
    }
#elif defined(NS_CPU_HAS_WIN_FFI)
    site->direct_unsupported = site->nparams > NS_WIN_FFI_MAX_ARGS;
    ns_unused(err);
    ns_unused(errlen);
#else
    i32 ints = 0, floats = 0;
    for (i32 i = 0; i < site->nparams; ++i) {
        if (site->params[i] == NS_CPU_FFI_F32 || site->params[i] == NS_CPU_FFI_F64) floats++;
        else ints++;
    }
#if defined(_WIN32) || !(defined(__aarch64__) || defined(__x86_64__))
    // The Windows x64 ABI assigns registers by position, so only an all
    // integer signature is safe there.
    if (floats > 0 || site->ret == NS_CPU_FFI_F32 || site->ret == NS_CPU_FFI_F64) ints = 9;
#endif
    // Like a missing symbol, a signature this path cannot call only faults
    // when a call reaches it.
    site->direct_unsupported = ints > 8 || floats > 8;
    ns_unused(err);
    ns_unused(errlen);
#endif
    return true;
}

// String literals are materialized once, when the image loads, and pinned, so
// no call scope ever releases one.
static i64 ns_cpu_literal(ns_cpu_module *m, u32 index) {
    if (m->literals[index]) return m->literals[index];
    ns_str s = m->strings[index];
    i64 addr = ns_rt_from_bytes_persist(s.data, s.len);
    m->literals[index] = addr;
    return addr;
}

void ns_cpu_unload(ns_cpu_module *m) {
    if (!m) return;
    // A module that failed to load may stop anywhere: every table is either
    // absent or allocated for its full count, and zeroed.
    for (u32 i = 0; m->fns && i < m->nfn; ++i) {
        ns_cpu_fn *fn = &m->fns[i];
        if (fn->thunk >= 0 && ns_cpu_thunk_fn[fn->thunk] == fn) ns_cpu_thunk_fn[fn->thunk] = ns_null;
        for (u32 j = 0; j < ns_array_length(fn->dispatch); ++j) {
            free(fn->dispatch[j].table);
            free(fn->dispatch[j].items);
        }
        ns_array_free(fn->dispatch);
        free(fn->literal);
        free(fn->code);
        free(fn->consts);
    }
    for (u32 i = 0; m->ffi && i < m->nffi; ++i) {
        free(m->ffi[i].params);
#ifdef NS_CPU_HAS_FFI
        free(m->ffi[i].types);
#endif
    }
    for (u32 i = 0; m->strings && i < m->nstrings; ++i) free(m->strings[i].data);
    ns_array_free(m->libs);
    free(m->strings);
    free(m->literals);
    free(m->fns);
    free(m->rt);
    free(m->ffi);
    free(m->cache);
    free(m->locs);
    free(m->globals);
    free(m->global_names);
    free(m->global_types);
    free(m);
}

static ns_str ns_cpu_string_at(ns_cpu_module *m, u32 index) {
    return index < m->nstrings ? m->strings[index] : ns_str_null;
}

ns_return_ptr ns_cpu_load(const u8 *data, szt size, const ns_cpu_host *host, ns_cpu_module *prev) {
    if (!ns_cpu_image_is(data, size)) {
        return NS_CPU_ERROR(ptr, ns_code_loc_nil, NS_ERR_BITCODE, "not an ns_cpu image");
    }
    ns_cpu_reader rd = {.p = data + 6, .end = data + size};
    if (ns_cpu_r16(&rd) != NS_CPU_IMAGE_VERSION) {
        return NS_CPU_ERROR(ptr, ns_code_loc_nil, NS_ERR_BITCODE, "unsupported ns_cpu image version");
    }
    ns_rt_init();

    ns_cpu_module *m = calloc(1, sizeof(ns_cpu_module));
    if (host) m->host = *host;
    char err[256] = {0};
#define NS_CPU_LOAD_FAIL(...) do { snprintf(err, sizeof(err), __VA_ARGS__); goto fail; } while (0)
#define NS_CPU_COUNT(v, limit) do { \
        u32 count_ = ns_cpu_r32(&rd); \
        if (rd.bad || count_ > (limit)) NS_CPU_LOAD_FAIL("corrupt image"); \
        v = count_; \
    } while (0)

    NS_CPU_COUNT(m->nstrings, size);
    m->strings = calloc(m->nstrings + 1, sizeof(ns_str));
    m->literals = calloc(m->nstrings + 1, sizeof(i64));
    for (u32 i = 0; i < m->nstrings; ++i) {
        u32 len = ns_cpu_r32(&rd);
        if (!ns_cpu_need(&rd, len)) NS_CPU_LOAD_FAIL("corrupt string pool");
        i8 *s = malloc(len + 1);
        memcpy(s, rd.p, len);
        s[len] = 0;
        rd.p += len;
        m->strings[i] = (ns_str){.data = s, .len = (i32)len, .dynamic = 1};
    }

    NS_CPU_COUNT(m->nglobals, 0xffff);
    m->globals = calloc(m->nglobals + 1, sizeof(u64));
    m->global_names = calloc(m->nglobals + 1, sizeof(u32));
    m->global_types = calloc(m->nglobals + 1, sizeof(u32));
    for (u32 i = 0; i < m->nglobals; ++i) {
        m->global_names[i] = ns_cpu_r32(&rd);
        m->global_types[i] = ns_cpu_r32(&rd);
        if (rd.bad || m->global_names[i] >= m->nstrings || m->global_types[i] >= m->nstrings) {
            NS_CPU_LOAD_FAIL("corrupt globals");
        }
    }

    NS_CPU_COUNT(m->nrt, 0xffff);
    m->rt = calloc(m->nrt + 1, sizeof(ns_cpu_rt *));
    for (u32 i = 0; i < m->nrt; ++i) {
        ns_str name = ns_cpu_string_at(m, ns_cpu_r32(&rd));
        m->rt[i] = ns_cpu_rt_find(name);
        if (!m->rt[i]) NS_CPU_LOAD_FAIL("unknown runtime helper %.*s", name.len, name.data);
    }

    NS_CPU_COUNT(m->nffi, 0xffff);
    m->ffi = calloc(m->nffi + 1, sizeof(ns_cpu_ffi_site));
    for (u32 i = 0; i < m->nffi; ++i) {
        ns_cpu_ffi_site *site = &m->ffi[i];
        site->module = ns_cpu_string_at(m, ns_cpu_r32(&rd));
        site->name = ns_cpu_string_at(m, ns_cpu_r32(&rd));
        site->ret = ns_cpu_r8(&rd);
        site->nparams = ns_cpu_r8(&rd);
        site->params = calloc(site->nparams + 1, 1);
        for (u32 j = 0; j < site->nparams; ++j) site->params[j] = ns_cpu_r8(&rd);
        if (rd.bad || site->name.len == 0 || site->ret >= NS_CPU_FFI_KIND_COUNT ||
            site->nparams > NS_CPU_FFI_MAX_ARGS) {
            NS_CPU_LOAD_FAIL("corrupt foreign call table");
        }
        for (u32 j = 0; j < site->nparams; ++j) {
            if (site->params[j] == NS_CPU_FFI_VOID || site->params[j] >= NS_CPU_FFI_KIND_COUNT) NS_CPU_LOAD_FAIL("corrupt foreign call table");
        }
    }

    NS_CPU_COUNT(m->ncache, 0x10000);
    m->cache = calloc(m->ncache + 1, sizeof(ns_cpu_cache));

    NS_CPU_COUNT(m->nlocs, size / 8);
    m->locs = calloc((szt)m->nlocs * 2 + 2, sizeof(u32));
    for (u32 i = 0; i < m->nlocs; ++i) {
        m->locs[(szt)i * 2] = ns_cpu_r32(&rd);
        m->locs[(szt)i * 2 + 1] = ns_cpu_r32(&rd);
        if (rd.bad || m->locs[(szt)i * 2] >= m->nstrings) NS_CPU_LOAD_FAIL("corrupt location table");
    }

    NS_CPU_COUNT(m->nfn, 0xffff);
    m->fns = calloc(m->nfn + 1, sizeof(ns_cpu_fn));
    for (u32 i = 0; i < m->nfn; ++i) m->fns[i].thunk = -1;
    for (u32 i = 0; i < m->nfn; ++i) {
        ns_cpu_fn *fn = &m->fns[i];
        fn->module = m;
        fn->name = ns_cpu_string_at(m, ns_cpu_r32(&rd));
        fn->nparams = ns_cpu_r16(&rd);
        fn->nregs = ns_cpu_r16(&rd);
        fn->nconst = ns_cpu_r16(&rd);
        fn->ncode = ns_cpu_r32(&rd);
        fn->frame = (u32)fn->nregs + fn->nconst;
        if (rd.bad || fn->nparams > fn->nregs || fn->frame > NS_CPU_MAX_REGS || fn->ncode > size) {
            NS_CPU_LOAD_FAIL("corrupt function header");
        }
        fn->consts = calloc(fn->nconst + 1, sizeof(u64));
        for (u32 k = 0; k < fn->nconst; ++k) {
            u8 kind = ns_cpu_r8(&rd);
            u64 value = ns_cpu_r64(&rd);
            if (kind == NS_CPU_CONST_STRING) {
                if (value >= m->nstrings) NS_CPU_LOAD_FAIL("corrupt string constant");
                if (!fn->literal) fn->literal = calloc(fn->nconst, 1);
                if (fn->literal) fn->literal[k] = 1;
                value = (u64)ns_cpu_literal(m, (u32)value);
            } else if (kind != NS_CPU_CONST_BITS) {
                NS_CPU_LOAD_FAIL("corrupt constant");
            }
            fn->consts[k] = value;
        }
        if (!ns_cpu_need(&rd, (szt)fn->ncode * 2)) NS_CPU_LOAD_FAIL("truncated code");
        fn->code = malloc(sizeof(u16) * (fn->ncode + 1));
        for (u32 k = 0; k < fn->ncode; ++k) fn->code[k] = ns_cpu_r16(&rd);
    }
    m->main_fn = ns_cpu_r32(&rd);
    m->init_fn = ns_cpu_r32(&rd);
    if (rd.bad) NS_CPU_LOAD_FAIL("truncated image");
    if (m->main_fn != NS_CPU_NO_FN && m->main_fn >= m->nfn) NS_CPU_LOAD_FAIL("corrupt entry");
    if (m->init_fn != NS_CPU_NO_FN && m->init_fn >= m->nfn) NS_CPU_LOAD_FAIL("corrupt entry");

    for (u32 i = 0; i < m->nfn; ++i) {
        char why[200];
        if (!ns_cpu_verify_fn(m, &m->fns[i], why, sizeof(why))) {
            NS_CPU_LOAD_FAIL("fn %.*s: %.150s", m->fns[i].name.len > 80 ? 80 : m->fns[i].name.len, m->fns[i].name.data, why);
        }
        free(m->fns[i].literal);
        m->fns[i].literal = NULL;
    }
    for (u32 i = 0; i < m->nffi; ++i) {
        if (!ns_cpu_link_ffi(m, &m->ffi[i], err, sizeof(err))) goto fail;
    }

    // Hot update: keep the value of every global the new image still declares
    // with the same type.
    if (prev) {
        for (u32 i = 0; i < m->nglobals; ++i) {
            ns_str name = m->strings[m->global_names[i]];
            ns_str type = m->strings[m->global_types[i]];
            for (u32 j = 0; j < prev->nglobals; ++j) {
                if (ns_str_equals(name, prev->strings[prev->global_names[j]]) &&
                    ns_str_equals(type, prev->strings[prev->global_types[j]])) {
                    m->globals[i] = prev->globals[j];
                    break;
                }
            }
        }
    }
    return ns_return_ok(ptr, m);

fail:
#undef NS_CPU_LOAD_FAIL
#undef NS_CPU_COUNT
    ns_cpu_set_last_error(err);
    fprintf(stderr, "ns_cpu: %s\n", err);
    ns_cpu_unload(m);
    return NS_CPU_ERROR(ptr, ns_code_loc_nil, NS_ERR_BITCODE, "invalid ns_cpu image");
}

/* ── running ──────────────────────────────────────────────────────────────── */
static ns_return_bool ns_cpu_invoke(ns_cpu_fn *fn, const i64 *args, i32 nargs, i64 *result) {
    ns_cpu_thread *volatile t = ns_cpu_tls;
    if (!t) {
        // The calling thread keeps its register stack for later calls.
        t = ns_cpu_thread_new();
        ns_cpu_tls = t;
    }
    jmp_buf buf;
    jmp_buf *saved_jmp = t->jmp;
    u64 *saved_top = t->top;
    i32 saved_depth = t->depth;
    t->jmp = &buf;
    if (setjmp(buf) != 0) {
        t->jmp = saved_jmp;
        t->top = saved_top;
        t->depth = saved_depth;
        ns_cpu_set_last_error(t->msg);
        fflush(stdout);
        fprintf(stderr, "ns_cpu: %s\n", t->msg);
        return NS_CPU_ERROR(bool, ns_code_loc_nil, NS_ERR_RUNTIME, "ns_cpu fault");
    }
    u64 r = ns_cpu_exec(t, fn, (const u64 *)args, nargs, NULL);
    t->jmp = saved_jmp;
    if (result) *result = (i64)r;
    return ns_return_ok(bool, true);
}

ns_return_bool ns_cpu_invoke_callback(void (*cb)(void *), void *arg) {
    if (!cb) return ns_return_ok(bool, true);
    ns_cpu_thread *volatile t = ns_cpu_tls;
    if (!t) {
        t = ns_cpu_thread_new();
        ns_cpu_tls = t;
    }
    jmp_buf buf;
    jmp_buf *saved_jmp = t->jmp;
    ns_bool saved_allow = t->allow_callback_jmp;
    u64 *saved_top = t->top;
    i32 saved_depth = t->depth;
    t->jmp = &buf;
    t->allow_callback_jmp = true;
    if (setjmp(buf) != 0) {
        t->jmp = saved_jmp;
        t->allow_callback_jmp = saved_allow;
        t->top = saved_top;
        t->depth = saved_depth;
        ns_cpu_set_last_error(t->msg);
        fflush(stdout);
        fprintf(stderr, "ns_cpu: %s\n", t->msg);
        return NS_CPU_ERROR(bool, ns_code_loc_nil, NS_ERR_RUNTIME, "ns_cpu fault");
    }
    cb(arg);
    t->jmp = saved_jmp;
    t->allow_callback_jmp = saved_allow;
    return ns_return_ok(bool, true);
}

ns_bool ns_cpu_has_fn(ns_cpu_module *m, const char *name, i32 *out_nparams) {
    if (!m || !name) return false;
    for (u32 i = 0; i < m->nfn; ++i) {
        if (ns_str_equals_STR(m->fns[i].name, name)) {
            if (out_nparams) *out_nparams = (i32)m->fns[i].nparams;
            return true;
        }
    }
    return false;
}

ns_return_bool ns_cpu_run_init(ns_cpu_module *m) {
    if (!m || m->init_fn == NS_CPU_NO_FN) return ns_return_ok(bool, true);
    return ns_cpu_invoke(&m->fns[m->init_fn], ns_null, 0, ns_null);
}

ns_return_bool ns_cpu_run_main(ns_cpu_module *m, i64 *status) {
    if (status) *status = 0;
    ns_cpu_main_runner = true;
    ns_return_bool ret = ns_cpu_run_init(m);
    if (ns_return_is_error(ret)) return ret;
    if (m->main_fn == NS_CPU_NO_FN) return ns_return_ok(bool, true);
    ret = ns_cpu_invoke(&m->fns[m->main_fn], ns_null, 0, status);
    fflush(stdout);
    return ret;
}

ns_return_bool ns_cpu_call(ns_cpu_module *m, const char *name, const i64 *args, i32 nargs, i64 *result) {
    if (!m) return NS_CPU_ERROR(bool, ns_code_loc_nil, NS_ERR_RUNTIME, "no ns_cpu module");
    for (u32 i = 0; i < m->nfn; ++i) {
        if (ns_str_equals_STR(m->fns[i].name, name)) return ns_cpu_invoke(&m->fns[i], args, nargs, result);
    }
    return NS_CPU_ERROR(bool, ns_code_loc_nil, NS_ERR_RUNTIME, "no such ns_cpu function");
}

/* ── files and listing ────────────────────────────────────────────────────── */
ns_return_bool ns_cpu_image_write(ns_str path, const u8 *data, szt size) {
    FILE *f = ns_os_fopen(path.data, "wb");
    if (!f) return NS_CPU_ERROR(bool, ns_code_loc_nil, NS_ERR, "cannot open image for writing");
    szt wrote = fwrite(data, 1, size, f);
    ns_bool ok = fclose(f) == 0 && wrote == size;
    if (!ok) return NS_CPU_ERROR(bool, ns_code_loc_nil, NS_ERR, "cannot write image");
    return ns_return_ok(bool, true);
}

void ns_cpu_disasm(ns_cpu_module *m) {
    if (!m) return;
    for (u32 fi = 0; fi < m->nfn; ++fi) {
        ns_cpu_fn *fn = &m->fns[fi];
        printf("fn %.*s  params %u  regs %u  consts %u  code %u\n", fn->name.len, fn->name.data,
               fn->nparams, fn->nregs, fn->nconst, fn->ncode);
        for (u32 k = 0; k < fn->nconst; ++k) {
            printf("    r%-5u = 0x%llx\n", fn->nregs + k, (unsigned long long)fn->consts[k]);
        }
        u32 pc = 0;
        while (pc < fn->ncode) {
            u16 op = fn->code[pc];
            const char *name = ns_cpu_op_names[op];
            if (op == NS_CPU_DISPATCH) {
                static const char *const names[] = {"JTABLE", "RETLUT", "BSEARCH", "STRHASH"};
                name = names[fn->dispatch[NS_CPU_U32(fn->code + pc + 2)].kind];
            }
            printf("  %5u  %-8s", pc, name);
            u32 at = pc + 1;
            for (const char *f = ns_cpu_op_formats[op]; *f; ++f) {
                u16 v = fn->code[at];
                switch (*f) {
                case 'd': case 'r': printf(" r%u", v); at++; break;
                case 't': printf(" @%u", NS_CPU_U32(fn->code + at)); at += 2; break;
                case 'w': printf(" #%d", (i32)NS_CPU_U32(fn->code + at)); at += 2; break;
                case 'l': {
                    u32 li = NS_CPU_U32(fn->code + at);
                    ns_str file = m->strings[m->locs[li * 2]];
                    printf(" %.*s:%u", file.len, file.data, m->locs[li * 2 + 1]);
                    at += 2;
                } break;
                case 'f': printf(" %.*s", m->fns[v].name.len, m->fns[v].name.data); at++; break;
                case 'g': printf(" g%u", v); at++; break;
                case 'x': printf(" %s", m->rt[v]->name); at++; break;
                case 'y': printf(" %.*s.%.*s", m->ffi[v].module.len, m->ffi[v].module.data,
                                 m->ffi[v].name.len, m->ffi[v].name.data); at++; break;
                case 'k': printf(" k%u", v); at++; break;
                case 'n':
                    printf(" (");
                    for (u32 i = 0; i < v; ++i) printf(i ? ", r%u" : "r%u", fn->code[at + 1 + i]);
                    printf(")");
                    at += 1 + v;
                    break;
                default: break;
                }
            }
            printf("\n");
            pc = at;
        }
    }
}
