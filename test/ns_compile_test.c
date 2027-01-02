#include "ns_test.h"
#include "ns_ssa.h"

// Compile-mode tests. Where the interpreter tests (ns_expr_test.c) exercise the
// tree-walking evaluator, these drive the other half of the toolchain: the
// SSA → native code path. Each program is lowered to SSA, translated to host
// machine code, linked in memory, and executed, and its `main` return value is
// checked. AArch64 also covers strings, globals, arrays, structs, floats and
// the std helpers that the native runtime implements. Language `ref`, union
// types, async/task, and `ref fn` FFI lower onto the same native runtime.

#if defined(__x86_64__) || defined(__aarch64__)
#define NS_COMPILE_TEST_NATIVE 1
#endif

#ifdef NS_COMPILE_TEST_NATIVE
#include <dlfcn.h>
#include <sys/mman.h>
#include "ns_native_rt.h"
#include "ns_aarch.h"

#if defined(__x86_64__)
#include "ns_amd64.h"
typedef ns_amd64_module_bin ns_native_module;
typedef ns_amd64_fn_bin ns_native_fn;
static ns_return_ptr ns_native_from_ssa(ns_ssa_module *m) { return ns_amd64_from_ssa(m); }
static void ns_native_free(ns_native_module *m) { ns_amd64_free(m); }
#else
#include "ns_aarch.h"
typedef ns_aarch_module_bin ns_native_module;
typedef ns_aarch_fn_bin ns_native_fn;
static ns_return_ptr ns_native_from_ssa(ns_ssa_module *m) { return ns_aarch_from_ssa(m); }
static void ns_native_free(ns_native_module *m) { ns_aarch_free(m); }
#endif

typedef i64 (*ns_compiled_main)(void);

#if defined(__aarch64__)
// Same C signature as ui_set_panel: two pointers and eleven doubles. A real
// UI renderer is unnecessary; write back through the matrix after checking
// both the register arguments and the floating arguments spilled to the stack.
static void ns_compile_test_set_panel(void *renderer, f32 *matrix,
                                     f64 cx, f64 cy, f64 cz,
                                     f64 rx, f64 ry, f64 rz,
                                     f64 ux, f64 uy, f64 uz,
                                     f64 hw, f64 hh) {
    if (!renderer || *(u64 *)renderer != 123 || !matrix) return;
    if (matrix[0] == 1.0f && matrix[15] == 16.0f &&
        cx == 1.0 && cy == 2.0 && cz == 3.0 &&
        rx == 4.0 && ry == 5.0 && rz == 6.0 &&
        ux == 7.0 && uy == 8.0 && uz == 9.0 && hw == 10.0 && hh == 11.0)
        matrix[0] = 42.0f;
}

static i32 ns_compile_test_negative_i32(const char *unused) {
    (void)unused;
    return -1;
}
#endif

// Patch a same-module relative call at `site` (byte offset of the call/branch)
// so it targets the function at byte offset `target`.
#if defined(__aarch64__)
static void ns_compile_patch_adrp_add(u8 *buf, u64 site, u64 target) {
    u64 pc = (u64)(uintptr_t)(buf + site);
    i64 page = (i64)((target & ~0xfffull) - (pc & ~0xfffull));
    u32 rd = (u32)(buf[site] & 0x1f);
    u32 immlo = (u32)((page >> 12) & 3);
    u32 immhi = (u32)((page >> 14) & 0x1fffff);
    u32 adrp = 0x90000000u | (immlo << 29) | (immhi << 5) | rd;
    buf[site + 0] = (u8)(adrp);
    buf[site + 1] = (u8)(adrp >> 8);
    buf[site + 2] = (u8)(adrp >> 16);
    buf[site + 3] = (u8)(adrp >> 24);
    u32 add = 0x91000000u | (((u32)(target & 0xfffu)) << 10) | (rd << 5) | rd;
    buf[site + 4] = (u8)(add);
    buf[site + 5] = (u8)(add >> 8);
    buf[site + 6] = (u8)(add >> 16);
    buf[site + 7] = (u8)(add >> 24);
}
#endif

static void ns_compile_patch_call(u8 *buf, u64 site, u64 target) {
#if defined(__x86_64__)
    // CALL rel32: rel = target - (site + 4), the field sits right after 0xE8.
    i32 rel = (i32)((i64)target - (i64)(site + 4));
    buf[site + 0] = (u8)(rel & 0xFF);
    buf[site + 1] = (u8)((rel >> 8) & 0xFF);
    buf[site + 2] = (u8)((rel >> 16) & 0xFF);
    buf[site + 3] = (u8)((rel >> 24) & 0xFF);
#else
    // BL imm26: imm = (target - site) / 4.
    i32 imm26 = (i32)(((i64)target - (i64)site) / 4);
    u32 bl = 0x94000000u | ((u32)imm26 & 0x3FFFFFFu);
    buf[site + 0] = (u8)(bl & 0xFF);
    buf[site + 1] = (u8)((bl >> 8) & 0xFF);
    buf[site + 2] = (u8)((bl >> 16) & 0xFF);
    buf[site + 3] = (u8)((bl >> 24) & 0xFF);
#endif
}

// Compile `src`, execute its `main`, and report the returned value. On any
// parse/lower/link failure *ok is left false.
static i64 ns_compile_run(const char *src, ns_bool *ok) {
    *ok = false;
    ns_ast_ctx ctx = {0};
    ns_return_bool parsed = ns_ast_parse(&ctx, ns_str_cstr((i8 *)src), ns_str_cstr("<ns_compile_test>"));
    if (ns_return_is_error(parsed) || !parsed.r) {
        ns_warn("ns_compile_test", "parse failed\n");
        return 0;
    }
    ns_return_ptr built = ns_ssa_build(&ctx);
    if (ns_return_is_error(built)) {
        ns_warn("ns_compile_test", "ssa build failed: %.*s\n", built.e.msg.len, built.e.msg.data);
        return 0;
    }
    ns_ssa_module *ssa = built.r;
    ns_return_ptr native = ns_native_from_ssa(ssa);
    if (ns_return_is_error(native)) {
        ns_ssa_module_free(ssa);
        ns_warn("ns_compile_test", "native lowering failed\n");
        return 0;
    }
    ns_native_module *m = native.r;

    i32 nfns = (i32)ns_array_length(m->fns);
    u64 *off = ns_malloc(sizeof(u64) * (nfns > 0 ? nfns : 1));
    u64 total = 0;
    for (i32 i = 0; i < nfns; ++i) {
        off[i] = total;
        total += ns_array_length(m->fns[i].text);
        total = (total + 15) & ~15ull; // keep each function 16-byte aligned
    }
#if defined(__aarch64__)
    i32 nextern = 0;
    for (i32 fi = 0; fi < nfns; ++fi) {
        for (i32 ci = 0, cl = (i32)ns_array_length(m->fns[fi].call_fixups); ci < cl; ++ci) {
            ns_bool local = false;
            for (i32 k = 0; k < nfns; ++k) {
                if (ns_str_equals(m->fns[k].name, m->fns[fi].call_fixups[ci].callee)) { local = true; break; }
            }
            if (!local) nextern++;
        }
    }
    u64 veneer_off = total;
    total += (u64)nextern * 16ull;
#endif
    if (total == 0) total = 16;

    // Map writable first, fill and patch, then flip to read+execute so the test
    // works on hosts that forbid simultaneously writable+executable pages.
    u8 *buf = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (buf == MAP_FAILED) {
        ns_free(off);
        ns_native_free(m);
        ns_ssa_module_free(ssa);
        ns_warn("ns_compile_test", "mmap failed\n");
        return 0;
    }
    for (i32 i = 0; i < nfns; ++i) {
        memcpy(buf + off[i], m->fns[i].text, ns_array_length(m->fns[i].text));
    }
    for (i32 fi = 0; fi < nfns; ++fi) {
        ns_native_fn *fn = &m->fns[fi];
        for (i32 ci = 0, cl = (i32)ns_array_length(fn->call_fixups); ci < cl; ++ci) {
            ns_str callee = fn->call_fixups[ci].callee;
            i32 cidx = -1;
            for (i32 k = 0; k < nfns; ++k) {
                if (ns_str_equals(m->fns[k].name, callee)) { cidx = k; break; }
            }
            if (cidx < 0) {
#if defined(__aarch64__)
                char name[256];
                i32 nlen = callee.len < 250 ? callee.len : 250;
                memcpy(name, callee.data, (szt)nlen);
                name[nlen] = 0;
                void *sym = ns_str_equals(callee, ns_str_cstr("os_dir_scan"))
                                ? (void *)(uintptr_t)ns_compile_test_negative_i32
                                : ns_str_equals(callee, ns_str_cstr("ui_set_panel"))
                                    ? (void *)(uintptr_t)ns_compile_test_set_panel
                                    : dlsym(RTLD_DEFAULT, name);
                if (sym) {
                    if (fn->call_fixups[ci].kind == 1) {
                        ns_compile_patch_adrp_add(buf, off[fi] + fn->call_fixups[ci].off,
                                                  (u64)(uintptr_t)sym);
                    } else {
                        u64 stub = veneer_off;
                        veneer_off += 16;
                        u32 ldr = 0x58000050u; /* LDR X16, #8 */
                        u32 brx = 0xD61F0200u; /* BR X16 */
                        buf[stub + 0] = (u8)(ldr); buf[stub + 1] = (u8)(ldr >> 8);
                        buf[stub + 2] = (u8)(ldr >> 16); buf[stub + 3] = (u8)(ldr >> 24);
                        buf[stub + 4] = (u8)(brx); buf[stub + 5] = (u8)(brx >> 8);
                        buf[stub + 6] = (u8)(brx >> 16); buf[stub + 7] = (u8)(brx >> 24);
                        u64 abs = (u64)(uintptr_t)sym;
                        memcpy(buf + stub + 8, &abs, 8);
                        ns_compile_patch_call(buf, off[fi] + fn->call_fixups[ci].off, stub);
                    }
                }
#endif
                continue;
            }
#if defined(__aarch64__)
            if (fn->call_fixups[ci].kind == 1) {
                ns_compile_patch_adrp_add(buf, off[fi] + fn->call_fixups[ci].off,
                                          (u64)(uintptr_t)(buf + off[cidx]));
            } else {
                ns_compile_patch_call(buf, off[fi] + fn->call_fixups[ci].off, off[cidx]);
            }
#else
            ns_compile_patch_call(buf, off[fi] + fn->call_fixups[ci].off, off[cidx]);
#endif
        }
    }

    i64 main_off = -1;
    for (i32 i = 0; i < nfns; ++i) {
        if (ns_str_equals(m->fns[i].name, ns_str_cstr("main"))) { main_off = (i64)off[i]; break; }
    }

#if defined(__aarch64__)
    ns_rt_reset();
    ns_rt_set_strtab((const char **)m->strtab, m->strlens, m->nstr);
#endif

    i64 result = 0;
    if (main_off >= 0 && mprotect(buf, total, PROT_READ | PROT_EXEC) == 0) {
        __builtin___clear_cache((char *)buf, (char *)buf + total);
        ns_compiled_main fp = (ns_compiled_main)(buf + main_off);
        result = fp();
        *ok = true;
    } else {
        ns_warn("ns_compile_test", "no main / mprotect failed\n");
    }

    munmap(buf, total);
    ns_free(off);
    ns_native_free(m);
    ns_ssa_module_free(ssa);
    return result;
}

// Convenience for programs written as `fn main() bool`: the backend returns the
// boolean as 0/1 in the native return register.
static ns_bool ns_compile_true(const char *src) {
    ns_bool ok = false;
    i64 r = ns_compile_run(src, &ok);
    if (!ok || r != 1) {
        fprintf(stderr, "compile_true: ok=%d r=%lld\n", (int)ok, (long long)r);
        return false;
    }
    return true;
}

// Convenience for programs written as `fn main() i32`.
static ns_bool ns_compile_returns(const char *src, i64 expected) {
    ns_bool ok = false;
    i64 r = ns_compile_run(src, &ok);
    if (!ok || r != expected) {
        fprintf(stderr, "compile_returns: ok=%d r=%lld expected=%lld\n",
            (int)ok, (long long)r, (long long)expected);
        return false;
    }
    return true;
}

#if defined(__aarch64__)
static void ns_test_native_heap_switch(void) {
    ns_rt_reset();
    int64_t bytes = ns_rt_array_new_persist(2, 1);
    ns_rt_array_store(bytes, 1, 255, 1);
    ns_expect(ns_rt_array_index(bytes, 1, 1) == -1 && ns_rt_array_index(bytes, 1, -1) == 255,
              "native byte loads preserve signed and unsigned values.");
    int64_t shorts = ns_rt_array_new_persist(2, 2);
    int64_t words = ns_rt_array_new_persist(3, 4);
    int64_t wide = ns_rt_array_new_persist(2, 8);
    ns_rt_array_store(shorts, 1, -2, 2);
    ns_rt_array_store(words, 2, -3, 4);
    ns_rt_array_store(wide, 1, 0x123456789abcdefLL, 8);
    ns_expect(ns_rt_array_index(shorts, 1, 2) == -2 && ns_rt_array_index(shorts, 1, -2) == 65534,
              "native halfword indices preserve signedness.");
    ns_expect(ns_rt_array_index(words, 2, 4) == -3 && ns_rt_array_index(words, 2, -4) == 4294967293LL,
              "native word indices preserve signedness.");
    ns_expect(ns_rt_array_index(wide, 1, 8) == 0x123456789abcdefLL, "native doubleword index.");
    int64_t slot = ns_rt_array_slot(words, 1, 4);
    ns_rt_store(slot, 0, 37, 4);
    ns_expect(ns_rt_load(slot, 0, 4) == 37 && ns_rt_array_index(words, 1, 4) == 37,
              "slot stores alias the indexed value.");
    int32_t host[2] = { 11, 0 };
    ns_rt_store((int64_t)(uintptr_t)host, 4, 29, 4);
    ns_expect(host[1] == 29 && ns_rt_load((int64_t)(uintptr_t)host, 0, 4) == 11,
              "loads and stores accept native addresses outside the default heap.");
    ns_rt_heap *heap = ns_rt_heap_create(32u * 1024 * 1024);
    ns_expect(heap != NULL, "native private heap for nested access.");
    if (!heap) return;
    ns_rt_heap_guard outer = ns_rt_heap_enter(heap);
    int64_t local = ns_rt_array_new_persist(2, 1);
    ns_rt_array_store(local, 1, 42, 1);
    ns_rt_heap_guard inner = ns_rt_heap_enter(NULL);
    ns_expect(ns_rt_array_index(bytes, 1, -1) == 255, "nested default heap access.");
    ns_rt_heap_leave(inner);
    ns_expect(ns_rt_array_index(local, 1, -1) == 42, "leaving restores the private heap.");
    ns_rt_heap_leave(outer);
    ns_rt_heap_destroy(heap);
    ns_expect(ns_rt_array_index(bytes, 1, -1) == 255, "leaving restores the default heap.");
}
#endif

int main() {
#if defined(__aarch64__)
    ns_test_native_heap_switch();
    ns_rt_reset();
    ns_rt_gset(0, 17);
    ns_rt_gset(511, 11);
    ns_rt_gset(512, 12);
    ns_rt_gset(1023, 23);
    ns_rt_gset(1024, 42);
    ns_rt_gset(8192, 91);
    ns_expect(ns_rt_gget(511) == 11 && ns_rt_gget(512) == 12,
              "fixed and growable native globals remain distinct.");
    ns_expect(ns_rt_gget(0) == 17 && ns_rt_gget(1023) == 23 &&
              ns_rt_gget(1024) == 42 && ns_rt_gget(8192) == 91,
              "native globals grow beyond 1024 without losing earlier slots.");
    ns_expect(ns_rt_gget(4096) == 0 && ns_rt_gget(16384) == 0,
              "unwritten native globals read as zero across growth.");
    ns_rt_reset();
    ns_expect(ns_rt_gget(0) == 0 && ns_rt_gget(511) == 0 &&
              ns_rt_gget(512) == 0 && ns_rt_gget(8192) == 0,
              "reset clears every allocated native global slot.");
    char globals_source[65536];
    size_t globals_length = 0;
    for (int i = 0; i < 1100; ++i) {
        globals_length += (size_t)snprintf(globals_source + globals_length,
            sizeof(globals_source) - globals_length, "let global_%d = %d\n", i, i);
    }
    snprintf(globals_source + globals_length, sizeof(globals_source) - globals_length,
        "let values = [i32](4)\n"
        "fn main() bool {\n"
        "    values[3] = global_1099\n"
        "    global_1024 = global_1024 + 1\n"
        "    return values.len == 4 && values[3] == 1099 && global_1024 == 1025 && global_1 == 1\n"
        "}\n");
    ns_expect(ns_compile_true(globals_source),
              "compiled scalar and array globals survive more than 1024 declarations.");
#endif
    ns_expect(ns_compile_true(
        "fn same_type(value: type) type { return value }\n"
        "fn main() bool {\n"
        "    let scalar: type = u8\n"
        "    return scalar == u8 && same_type(i8) == i8 && u8 != i8\n"
        "}\n"), "first-class type values compile to their i32 runtime ids.");

    // ── additive / multiplicative operators, int ──────────────────────────
    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    return 2 + 3 == 5 && 2 - 3 == -1 && 2 * 3 == 6 && 7 / 2 == 3 && 7 % 2 == 1\n"
        "}\n"), "integer add sub mul div mod operators compile and run.");

    // ── precedence and parenthesisation ───────────────────────────────────
    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    return 2 + 3 * 4 == 14 && 20 - 6 / 2 == 17 && (2 + 3) * 4 == 20 && 2 * (3 + 4) == 14\n"
        "}\n"), "multiplicative over additive precedence, parens override.");

    // ── left associativity of - / % chains ────────────────────────────────
    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    return 10 - 3 - 2 == 5 && 100 / 5 / 2 == 10 && 7 / 2 * 2 == 6 && 2 - 3 + 4 == 3 && 20 % 7 % 4 == 2\n"
        "}\n"), "left-associative subtraction, division and modulo chains.");

    // ── integer division truncates toward zero; remainder keeps sign ──────
    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    return -7 / 2 == -3 && 7 / -2 == -3 && -7 % 2 == -1 && -7 / 2 * 2 + -7 % 2 == -7\n"
        "}\n"), "negative integer division truncates toward zero.");

    // ── unary minus, including as a right operand and on a product ─────────
    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    return 2 * -3 == -6 && 5 - -2 == 7 && -2 - -3 == 1 && -(2 * 3) == -6\n"
        "}\n"), "unary minus as a right operand and on a product.");

    // ── arithmetic over variables: (a+b)*(a-b) == a*a - b*b ───────────────
    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    let a = 6\n"
        "    let b = 4\n"
        "    return (a + b) * (a - b) == a * a - b * b\n"
        "}\n"), "difference-of-squares identity over variables.");

    // ── bitwise and shift operators ───────────────────────────────────────
    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    return (5 & 3) == 1 && (5 | 2) == 7 && (5 ^ 1) == 4 && (1 << 3) == 8 && (8 >> 2) == 2\n"
        "}\n"), "bitwise & | ^ and shift << >> operators.");

    // ── parenthesized shifts composed with arithmetic ─────────────────────
    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    return (1 << 4) - 1 == 15 && (255 >> 4) + 1 == 16\n"
        "}\n"), "parenthesized shifts composed with arithmetic.");

    // ── relational / equality operators, numbers ──────────────────────────
    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    return 3 < 5 && 5 <= 5 && 5 > 3 && 5 >= 5 && 5 == 5 && 5 != 3\n"
        "}\n"), "numeric relational and equality operators.");

    // ── bool equality operators ───────────────────────────────────────────
    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    return (true == true) && (false == false) && (true == false) == false && (true != false)\n"
        "}\n"), "bool equality operators.");

    // ── logical operators (both operands are pure, so no short-circuit) ────
    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    return (true && true) && (true && false) == false && (false || true) && (false || false) == false\n"
        "}\n"), "logical && || operators.");

    // ── unary logical not on a bool variable and a parenthesized expr ─────
    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    let a = true\n"
        "    let b = false\n"
        "    return (!a == false) && !b && !(1 == 2) && (!(1 == 1) == false)\n"
        "}\n"), "unary not on bool variables and parenthesized expressions.");

    // ── a statement block after a unary condition is not parsed as a
    // designated expression attached to the operand ────────────────────────
    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    let visible = false\n"
        "    if !visible { return true }\n"
        "    return false\n"
        "}\n"), "if block stays separate from a unary bool operand.");

    // ── cast results as arithmetic operands (integer casts) ───────────────
    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    let i = 7\n"
        "    let w = i as i64\n"
        "    return (w as i32) == 7 && (300 as u8 as i32) == 44\n"
        "}\n"), "integer casts flow through arithmetic.");

    // ── function calls, including nested numeric calls ────────────────────
    ns_expect(ns_compile_true(
        "fn center_y(height: i32) i32 { return height - 54 }\n"
        "fn side(width: i32, height: i32) i32 { return center_y(height) + width }\n"
        "fn menu(width: i32, height: i32) i32 { return side(width, height) }\n"
        "fn main() bool { return menu(402, 874) == 1222 }\n"),
        "nested numeric function calls compile and run.");

    // ── argument evaluation resolves to caller bindings, not just-bound
    // parameters of the same name (the render.ns regression, integer form). ──
    ns_expect(ns_compile_true(
        "fn pick(a: i32, b: i32) i32 { return b }\n"
        "fn main() bool {\n"
        "    let a = 5\n"
        "    return pick(a + 100, a) == 5\n"
        "}\n"), "bare-identifier arg resolves to the caller binding.");

    ns_expect(ns_compile_true(
        "fn three(a: i32, b: i32, c: i32) i32 { return a * 100 + b * 10 + c }\n"
        "fn main() bool {\n"
        "    let a = 1\n"
        "    let b = 2\n"
        "    return three(a + b, a, b) == 312\n"
        "}\n"), "multiple colliding args resolve to caller bindings.");

    // ── recursion ─────────────────────────────────────────────────────────
    ns_expect(ns_compile_true(
        "fn fib(n: i32) i32 {\n"
        "    if n < 2 { return n }\n"
        "    return fib(n - 1) + fib(n - 2)\n"
        "}\n"
        "fn main() bool { return fib(10) == 55 }\n"),
        "recursive functions compile and run.");

    ns_expect(ns_compile_true(
        "fn fac(n: i32) i32 {\n"
        "    if n < 2 { return 1 }\n"
        "    return n * fac(n - 1)\n"
        "}\n"
        "fn main() bool { return fac(6) == 720 }\n"),
        "recursion with many live temporaries compiles and runs.");

    // ── if / else, including a value that differs per branch (phi) ─────────
    ns_expect(ns_compile_true(
        "fn classify(n: i32) i32 {\n"
        "    let r = 0\n"
        "    if n < 0 { r = -1 } else { if n > 0 { r = 1 } else { r = 0 } }\n"
        "    return r\n"
        "}\n"
        "fn main() bool { return classify(-8) == -1 && classify(0) == 0 && classify(8) == 1 }\n"),
        "if/else branches merge divergent values through phis.");

    // ── pre-test loop, with per-iteration locals and back-edge updates ────
    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    let x = 0\n"
        "    let i = 0\n"
        "    loop i < 10 {\n"
        "        x = x + i\n"
        "        i = i + 1\n"
        "    }\n"
        "    return x == 45\n"
        "}\n"), "pre-test loop accumulates across iterations.");

    ns_expect(ns_compile_true(
        "fn rev_digits(n: i32) i32 {\n"
        "    let out = 0\n"
        "    let v = n\n"
        "    loop v > 0 {\n"
        "        let d = v % 10\n"
        "        out = out * 10 + d\n"
        "        v = v / 10\n"
        "    }\n"
        "    return out\n"
        "}\n"
        "fn main() bool { return rev_digits(102) == 201 }\n"),
        "loop body locals and reductions compile and run.");

    // ── for range loop, with an accumulator carried by a header phi ───────
    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    let x = 0\n"
        "    for i in 0 ..< 10 { x = x + i }\n"
        "    return x == 45\n"
        "}\n"), "for-range loop accumulates through a header phi.");

    ns_expect(ns_compile_true(
        "fn base() i32 { return 0 }\n"
        "fn limit() i32 { return 2 }\n"
        "fn main() bool {\n"
        "    let sum = 0\n"
        "    for i in base() ..< limit() { sum = sum + i + 1 }\n"
        "    return sum == 3\n"
        "}\n"), "for-range bounds may themselves be calls.");

    // ── nested loops ──────────────────────────────────────────────────────
    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    let total = 0\n"
        "    for i in 0 ..< 3 {\n"
        "        for j in 0 ..< 3 { total = total + i * j }\n"
        "    }\n"
        "    return total == 9\n"
        "}\n"), "nested for-range loops compile and run.");

    // ── enums: members, integer lowering, casts, constant folding ─────────
    ns_expect(ns_compile_true(
        "enum os_platform: u8 { unknown = 0, macos, linux = macos + 4, other, }\n"
        "enum signed_code { low = -2, next, mask = (1 << 4) | 3, }\n"
        "fn identity(value: os_platform) os_platform { return value }\n"
        "fn main() bool {\n"
        "    let platform = identity(os_platform.macos)\n"
        "    let raw: u8 = platform\n"
        "    let restored = raw as os_platform\n"
        "    return raw == 1 && restored == os_platform.macos && os_platform.other == 6 &&\n"
        "           signed_code.next == -1 && signed_code.mask == 19 &&\n"
        "           (os_platform.linux | 2) == 7 && os_platform.linux > platform\n"
        "}\n"), "enum members lower to integers, cast, fold and compare.");

    // ── wide (u64) enum constant crosses the imm64 path ───────────────────
    ns_expect(ns_compile_true(
        "enum wide_mask: u64 { none = 0, all = 18446744073709551615, }\n"
        "fn value() u64 { return wide_mask.all }\n"
        "fn main() bool {\n"
        "    let restored = value() as wide_mask\n"
        "    return restored == wide_mask.all && wide_mask.none == 0\n"
        "}\n"), "64-bit enum constants survive the wide-immediate path.");

    ns_expect(ns_compile_true(
        "use os\n"
        "lit base = 6 * 7\n"
        "fn main() bool {\n"
        "    lit answer = base\n"
        "    return answer == 42 && OS_PLATFORM_MACOS == 1\n"
        "}\n"), "global, local, and imported lit constants compile and run.");

#if defined(__aarch64__)
    ns_expect(ns_compile_true(
        "lit message = \"folder\\\\\\\\name\\\\n\"\n"
        "lit alias = message\n"
        "fn main() bool {\n"
        "    return message == \"folder\\\\\\\\name\\\\n\" && alias == message\n"
        "}\n"), "global string lit constants compile with their decoded bytes intact.");

    ns_expect(ns_compile_true(
        "fn accepts_f64(value: f64) bool { return value == 20.0 as f64 }\n"
        "fn returns_f64() f64 { return 20.0 }\n"
        "fn main() bool {\n"
        "    let inferred_f32 = 20.0\n"
        "    return accepts_f64(inferred_f32) && returns_f64() == 20.0 as f64\n"
        "}\n"), "numeric arguments and returns convert to their declared types in compiled code.");

    ns_expect(ns_compile_true(
        "use os\n"
        "fn main() bool { return os_dir_scan(\"\") < 0 }\n"),
        "signed i32 FFI results are sign-extended before compiled comparisons.");

    ns_expect(ns_compile_true(
        "use ui\n"
        "fn main() bool {\n"
        "    let matrix = [f32](16)\n"
        "    matrix[0] = 1.0\n"
        "    matrix[15] = 16.0\n"
        "    let renderer = ui_renderer { 123 }\n"
        "    ui_set_panel(ref renderer, matrix, 1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0, 10.0, 11.0)\n"
        "    return matrix[0] == 42.0\n"
        "}\n"), "ui_set_panel passes a float array pointer and spills doubles after d7.");

    ns_expect(ns_compile_true(
        "use simd\n"
        "fn main() bool {\n"
        "    let a = float3 { 0.0, 3.0, 4.0 }\n"
        "    let n = normalize(a)\n"
        "    let d = dot(n, n)\n"
        "    return d > 0.99 && d < 1.01 && n.y > 0.5\n"
        "}\n"), "imported simd helpers compile into the native object.");
#endif

    // ── a small end-to-end program returning a non-boolean status ─────────
    ns_expect(ns_compile_returns(
        "fn gcd(a: i32, b: i32) i32 {\n"
        "    let x = a\n"
        "    let y = b\n"
        "    loop y != 0 {\n"
        "        let t = x % y\n"
        "        x = y\n"
        "        y = t\n"
        "    }\n"
        "    return x\n"
        "}\n"
        "fn main() i32 { return gcd(48, 36) }\n", 12),
        "iterative gcd compiles and returns its integer result.");

#if defined(__aarch64__)
    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    let s = \"hi\"\n"
        "    return s.len == 2\n"
        "}\n"), "string constants intern and expose .len.");

    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    let s = \"ab\" + \"cd\"\n"
        "    return s.len == 4 && s[0] == 97 && s[3] == 100 && s == \"abcd\"\n"
        "}\n"), "string concat, byte index and equality.");

    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    return \"aa\" < \"ab\" && \"ab\" == \"ab\" && \"b\" > \"a\" && \"a\" != \"b\"\n"
        "}\n"), "string relational comparisons.");

    ns_expect(ns_compile_true(
        "use std\n"
        "fn main() bool {\n"
        "    return substr(\"hello\", 1, 3) == \"ell\" && utf8_len(\"hi\") == 2 &&\n"
        "           unescape(\"\\\\n\").len == 1\n"
        "}\n"), "std substr, utf8_len and unescape compile.");

    ns_expect(ns_compile_true(
        "use std\n"
        "fn main() bool {\n"
        "    let x: f64 = 9.0\n"
        "    return sqrt(x) == 3.0 && stof(ftos(2.5)) == 2.5\n"
        "}\n"), "std math and ftos/stof compile.");

    ns_expect(ns_compile_true(
        "let acc = 1\n"
        "fn bump() {\n"
        "    acc = acc + 10\n"
        "}\n"
        "fn main() bool {\n"
        "    bump()\n"
        "    return acc == 11\n"
        "}\n"), "module globals lower through get/set.");

    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    let a = [i32](3)\n"
        "    a[0] = 10\n"
        "    a[1] = 20\n"
        "    return a.len == 3 && a[0] + a[1] == 30\n"
        "}\n"), "arrays allocate, store, index and report len.");

    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    let a = [i32](4)\n"
        "    a[0] = 1\n"
        "    a[1] = 2\n"
        "    a[2] = 3\n"
        "    a[3] = 4\n"
        "    let sum = 0\n"
        "    for i in 0 ..< a.len { sum = sum + a[i] }\n"
        "    return sum == 10\n"
        "}\n"), "for-range over array length indexes elements.");

    ns_expect(ns_compile_true(
        "struct point { x: i32, y: i32 }\n"
        "fn main() bool {\n"
        "    let p = point { 3, 4 }\n"
        "    return p.x + p.y == 7\n"
        "}\n"), "struct literals allocate and field loads work.");

    ns_expect(ns_compile_true(
        "struct inner { a: i32 }\n"
        "struct outer { i: inner, b: i32 }\n"
        "fn main() bool {\n"
        "    let o = outer { inner { 3 }, 4 }\n"
        "    return o.i.a + o.b == 7\n"
        "}\n"), "nested struct field loads compile.");

    ns_expect(ns_compile_true(
        "struct point { x: i32, y: i32 }\n"
        "fn main() bool {\n"
        "    let a = [point](2)\n"
        "    a[0] = point { 1, 2 }\n"
        "    a[1] = point { 3, 4 }\n"
        "    return a[0].x + a[1].y == 5\n"
        "}\n"), "arrays of structs store and index by value.");

    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    let x: f64 = 1.5\n"
        "    let y: f64 = 2.5\n"
        "    return x + y == 4.0 && y - x == 1.0 && x * y == y * x && (y / x) * x == y\n"
        "}\n"), "f64 add/sub/mul/div compile.");

    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    let a: f64 = 1.1\n"
        "    let b: f64 = 2.2\n"
        "    return a < b && a != b && !(a == b) && (a + a) == b\n"
        "}\n"), "f64 compares use the operand width, not bool.");

    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    let x: f32 = 1.5\n"
        "    let y: f32 = 2.25\n"
        "    let two: f32 = 2.0\n"
        "    return x + y == 3.75 && x * two == 3.0 && -x == -1.5\n"
        "}\n"), "f32 arithmetic, compare and negation.");

    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    let n = 3\n"
        "    let x: f64 = 3.9\n"
        "    let s: f32 = 1.5\n"
        "    let want: f64 = 1.5\n"
        "    return (n as f64) * 2.0 == 6.0 && (x as i32) == 3 && (s as f64) == want\n"
        "}\n"), "int/float and f32/f64 casts compile.");

    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    return (-8 >> 1) == -4 && (~0) == -1 && (~1) == -2\n"
        "}\n"), "signed right shift and bitwise not.");

    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    let a: u64 = 18446744073709551615\n"
        "    let b: u64 = 1\n"
        "    let two: u64 = 2\n"
        "    return a > b && (a / two) == 9223372036854775807\n"
        "}\n"), "unsigned compare and division stay unsigned.");

    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    let x = 0\n"
        "    let i = 0\n"
        "    do {\n"
        "        x = x + i\n"
        "        i = i + 1\n"
        "    } loop i < 5\n"
        "    return x == 10\n"
        "}\n"), "post-test do/loop compiles.");

    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    let x = 0\n"
        "    loop true {\n"
        "        if x == 3 { break }\n"
        "        x = x + 1\n"
        "    }\n"
        "    return x == 3\n"
        "}\n"), "break leaves a loop.");

    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    let x = 0\n"
        "    for i in 0 ..< 5 {\n"
        "        if i == 2 {\n"
        "            continue\n"
        "        }\n"
        "        x = x + i\n"
        "    }\n"
        "    return x == 8\n"
        "}\n"), "continue skips an iteration.");

    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    assert 1 == 1\n"
        "    return true\n"
        "}\n"), "assert of a true condition does not trap.");

    ns_expect(ns_compile_true(
        "fn bump(hits: i32) i32 { return hits + 1 }\n"
        "fn main() bool {\n"
        "    let hits = 0\n"
        "    let a = [10, 20, 30]\n"
        "    let i = 5\n"
        "    let skipped = i < 3 && a[i] == 10\n"
        "    let took = false || true\n"
        "    return !skipped && took\n"
        "}\n"), "bool && and || short-circuit and skip the unused side.");

    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    let x = 0\n"
        "    do {\n"
        "        x = 1\n"
        "    } loop false\n"
        "    return x == 1\n"
        "}\n"), "do/loop runs the body before testing the condition.");

    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    let x: f64 = 7.5\n"
        "    let y: f64 = 2.0\n"
        "    return (x % y) == 1.5\n"
        "}\n"), "f64 modulo uses fmod.");

    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    let ages = [str: i32](8)\n"
        "    ages[\"amy\"] = 32\n"
        "    ages[\"bob\"] = 41\n"
        "    return has(ages, \"amy\") && !has(ages, \"carol\") && ages.len == 2 &&\n"
        "           remove(ages, \"amy\") && ages.len == 1 && ages[\"bob\"] == 41\n"
        "}\n"), "dicts insert, has, remove, len and index.");

    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    let tags = set[str](4)\n"
        "    return insert(tags, \"red\") && insert(tags, \"green\") && !insert(tags, \"red\") &&\n"
        "           tags.len == 2 && has(tags, \"red\") && remove(tags, \"red\") && tags.len == 1\n"
        "}\n"), "sets insert, has, remove and tombstone reuse.");

    ns_expect(ns_compile_true(
        "fn nine(a: i32, b: i32, c: i32, d: i32, e: i32, f: i32, g: i32, h: i32, i: i32) i32 {\n"
        "    return a + b + c + d + e + f + g + h + i\n"
        "}\n"
        "fn main() bool { return nine(1, 2, 3, 4, 5, 6, 7, 8, 9) == 45 }\n"),
        "nine integer arguments pass through registers and the stack.");

    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    let ids = set[i32](4)\n"
        "    insert(ids, 1)\n"
        "    insert(ids, 2)\n"
        "    insert(ids, 3)\n"
        "    insert(ids, 4)\n"
        "    remove(ids, 2)\n"
        "    remove(ids, 4)\n"
        "    insert(ids, 20)\n"
        "    insert(ids, 40)\n"
        "    let hits = 0\n"
        "    for i in 0 ..< 50 {\n"
        "        if has(ids, i) { hits += 1 }\n"
        "    }\n"
        "    return hits == 4 && has(ids, 20) && !has(ids, 2)\n"
        "}\n"), "set tombstones reuse slots and += updates a local.");

    ns_expect(ns_compile_true(
        "struct point { x: i32, y: i32 }\n"
        "fn ops(+)(a: point, b: point): point {\n"
        "    return point(a.x + b.x, a.y + b.y)\n"
        "}\n"
        "fn origin(): point { return point(0, 0) }\n"
        "fn main() bool {\n"
        "    let o = origin()\n"
        "    let s = point(1, 2) + point(3, 4)\n"
        "    return o.x == 0 && o.y == 0 && s.x == 4 && s.y == 6\n"
        "}\n"), "positional struct constructors and ops(+) compile.");

    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    let arr = [10, 20, 30]\n"
        "    let sum = 0\n"
        "    for v in arr {\n"
        "        if v == 20 {\n"
        "            continue\n"
        "        }\n"
        "        sum = sum + v\n"
        "    }\n"
        "    let mut_arr = [1, 2, 3]\n"
        "    for v in mut_arr {\n"
        "        v = v * 2\n"
        "    }\n"
        "    return sum == 40 && mut_arr[0] == 2 && mut_arr[1] == 4 && mut_arr[2] == 6\n"
        "}\n"), "for-in over an array writes back and honors continue.");

    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    let text = \"abc\"\n"
        "    let byte_sum = 0\n"
        "    for c in text {\n"
        "        byte_sum = byte_sum + c\n"
        "    }\n"
        "    let ids = set[i32](8)\n"
        "    insert(ids, 3)\n"
        "    insert(ids, 7)\n"
        "    insert(ids, 11)\n"
        "    remove(ids, 7)\n"
        "    let id_sum = 0\n"
        "    let id_count = 0\n"
        "    for id in ids {\n"
        "        id_sum = id_sum + id\n"
        "        id_count = id_count + 1\n"
        "    }\n"
        "    return byte_sum == 294 && id_sum == 14 && id_count == 2\n"
        "}\n"), "for-in over a string and a set skips tombstones.");

    ns_expect(ns_compile_true(
        "struct counter { i: i32, end: i32, value: i32 }\n"
        "fn next(it: counter) bool {\n"
        "    if it.i >= it.end { return false }\n"
        "    it.value = it.i\n"
        "    it.i = it.i + 1\n"
        "    return true\n"
        "}\n"
        "fn main() bool {\n"
        "    let c = counter(2, 6, 0)\n"
        "    let sum = 0\n"
        "    let rounds = 0\n"
        "    for v in c {\n"
        "        sum = sum + v\n"
        "        rounds = rounds + 1\n"
        "    }\n"
        "    return sum == 14 && rounds == 4 && c.i == 6\n"
        "}\n"), "for-in drives fn next(it) and advances the subject in place.");

    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    let words = [\"a\", \"bc\", \"def\"]\n"
        "    let n = 0\n"
        "    for w in words {\n"
        "        n = n + w.len\n"
        "    }\n"
        "    return n == 6\n"
        "}\n"), "for-in over [str] indexes handles, not bytes.");

    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    let x = 0\n"
        "    for i in 0 ..< 10 {\n"
        "        x = x + 1\n"
        "        if i == 3 {\n"
        "            break\n"
        "        }\n"
        "    }\n"
        "    return x == 4\n"
        "}\n"), "break flushes loop-carried locals so they are visible after the loop.");

    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    let s = 0.0\n"
        "    let x: f64 = 4.0\n"
        "    s = s + x\n"
        "    return s == 4.0\n"
        "}\n"), "f32 + f64 upgrades to f64 like the interpreter.");

    ns_expect(ns_compile_true(
        "type unary_op = (i32) -> i32\n"
        "fn main() bool {\n"
        "    let double: unary_op = { x in\n"
        "        return x * 2\n"
        "    }\n"
        "    return double(21) == 42\n"
        "}\n"), "no-capture closure stored and called.");

    ns_expect(ns_compile_true(
        "type op_fn = (i32, i32) -> i32\n"
        "fn do_op(op: op_fn, a: i32, b: i32) i32 { return op(a, b) }\n"
        "fn main() bool {\n"
        "    return do_op({ a, b in\n"
        "        return a - b\n"
        "    }, 5, 3) == 2\n"
        "}\n"), "no-capture closure passed as a call argument.");

    ns_expect(ns_compile_true(
        "type unary_op = (i32) -> i32\n"
        "fn apply(v: i32, op: unary_op) i32 { return op(v) }\n"
        "fn main() bool {\n"
        "    let bias = 100\n"
        "    return apply(5, { a in\n"
        "        return a + bias\n"
        "    }) == 105\n"
        "}\n"), "capturing closure as a call argument.");

    ns_expect(ns_compile_true(
        "type unary_op = (i32) -> i32\n"
        "fn main() bool {\n"
        "    let sum = 7\n"
        "    let bias = 1\n"
        "    let capture: unary_op = { a in\n"
        "        return a + sum + bias\n"
        "    }\n"
        "    return capture(5) == 13\n"
        "}\n"), "capturing closure stored via a typed var.");

    ns_expect(ns_compile_true(
        "type num = i32 | f64\n"
        "fn main() bool {\n"
        "    let a: num = 7\n"
        "    let b: num = 3.5\n"
        "    return (a as i32) == 7 && (b as f64) == 3.5 && (a as f64) == 7.0\n"
        "}\n"), "union wrap, narrow, and numeric member conversion.");

    ns_expect(ns_compile_true(
        "fn main() bool {\n"
        "    let a = 1\n"
        "    let b = ref a\n"
        "    let c = a\n"
        "    b = 2\n"
        "    return a == 2 && b == 2 && c == 1\n"
        "}\n"), "ref aliases a local and assignment writes through.");

    ns_expect(ns_compile_true(
        "let cursor: ref i32 = nil\n"
        "fn point_at(value: ref i32) { cursor = value }\n"
        "fn main() bool {\n"
        "    let value = 41\n"
        "    point_at(ref value)\n"
        "    cursor = cursor + 1\n"
        "    return cursor == 42 && value == 42\n"
        "}\n"), "nil constants initialize compiled ref globals as empty references.");

    ns_expect(ns_compile_true(
        "use task\n"
        "async fn work(n: i32) i32 { return n * 2 }\n"
        "fn main() bool {\n"
        "    let t = work(21)\n"
        "    return (await t) == 42\n"
        "}\n"), "async fn call returns a task and await yields its result.");

    ns_expect(ns_compile_true(
        "struct float2 { x: f32, y: f32 }\n"
        "struct float3 { x: f32, y: f32, z: f32 }\n"
        "fn length(v: float3) f32 { return v.x + v.y + v.z }\n"
        "fn length(v: float2) f32 { return v.x + v.y }\n"
        "fn main() bool {\n"
        "    return length(float2 { 1.0, 2.0 }) == 3.0 &&\n"
        "           length(float3 { 1.0, 2.0, 3.0 }) == 6.0\n"
        "}\n"), "later fn defs with the same name compile as name_FirstArgType.");
#endif

    // The register cache: two loop values swapped through phis, more live
    // values than cached registers, more than eight arguments, compares fused
    // into their branch, and constants rebuilt where they are read.
    ns_expect(ns_compile_returns(
        "fn many(a: i32, b: i32, c: i32, d: i32, e: i32, f: i32, g: i32, h: i32, i: i32, j: i32) i32 {\n"
        "    return a + b * 2 + c * 3 + d * 4 + e * 5 + f * 6 + g * 7 + h * 8 + i * 9 + j * 10\n"
        "}\n"
        "fn main() i32 {\n"
        "    let a = 1\n"
        "    let b = 2\n"
        "    let i = 0\n"
        "    loop i < 7 {\n"
        "        let t = a\n"
        "        a = b\n"
        "        b = t + i\n"
        "        i += 1\n"
        "    }\n"
        "    let v0 = a\n"
        "    let v1 = v0 + b\n"
        "    let v2 = v1 * 3\n"
        "    let v3 = v2 - v0\n"
        "    let v4 = v3 * v1\n"
        "    let v5 = v4 + v2\n"
        "    let v6 = v5 % 97\n"
        "    let v7 = v6 - v3\n"
        "    let v8 = v7 + v4\n"
        "    let v9 = v8 / v1\n"
        "    let v10 = v9 - v5\n"
        "    let v11 = v10 + v6\n"
        "    let total = v0 + v1 + v2 + v3 + v4 + v5 + v6 + v7 + v8 + v9 + v10 + v11\n"
        "    let m = many(v0, v1, v2, v3, v4, v5, v6, v7, v8, v9)\n"
        "    let acc = 0\n"
        "    let j = 0\n"
        "    loop j < 100 {\n"
        "        if j % 3 == 0 && j != 12 {\n"
        "            acc += j\n"
        "        } else if !(j > 50) {\n"
        "            acc -= 1\n"
        "        }\n"
        "        j += 1\n"
        "    }\n"
        "    return a * 1000000 + b * 10000 + (total % 100) * 100 + (m + acc) % 100\n"
        "}\n",
        11134584), "values cached in registers keep parallel phis, spills, and fused branches.");

    return 0;
}

#else // !NS_COMPILE_TEST_NATIVE

int main() {
    ns_info("SKIP", "compile-mode execution tests require an x86-64 or aarch64 host\n");
    return 0;
}

#endif
