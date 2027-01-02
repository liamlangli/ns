#include "ns_test.h"
#include "ns_fmt.h"
#include "ns_vm.h"

// Evaluate a self-contained ns program whose `main` returns a bool, and report
// that boolean back to the C harness. A parse/eval error counts as a failure.
static ns_bool ns_expr_eval_bool(const char *src) {
    ns_vm vm = {0};
    ns_return_value r = ns_eval(&vm, ns_str_cstr((i8 *)src), ns_str_cstr("<ns_expr_test>"));
    if (ns_return_is_error(r)) {
        ns_warn("ns_expr_test", "eval error: %.*s\n", r.e.msg.len, r.e.msg.data);
        return false;
    }
    return ns_eval_bool(&vm, r.r);
}

static ns_bool ns_expr_error_contains(const char *src, const char *message) {
    setenv("NS_REPL_RECOVER", "1", 1);
    ns_vm vm = {0};
    ns_return_value r = ns_eval(&vm, ns_str_cstr((i8 *)src), ns_str_cstr("<ns-enum-error-test>"));
    unsetenv("NS_REPL_RECOVER");
    return ns_return_is_error(r) && ns_str_index_of(r.e.msg, ns_str_cstr((i8 *)message)) >= 0;
}

int main() {
    ns_expect(ns_expr_eval_bool(
        "struct entry { name: str, values: [i32] }\n"
        "fn main() bool {\n"
        "    let entries = [entry](2)\n"
        "    entries[0] = entry { \"first\", [i32](2) }\n"
        "    entries[0].values[1] = 42\n"
        "    if entries[0].name != \"first\" { return false }\n"
        "    entries[0].name = \"renamed\"\n"
        "    let lookup = [str: entry](8)\n"
        "    lookup[\"key\"] = entries[0]\n"
        "    return lookup[\"key\"].name == \"renamed\" && lookup[\"key\"].values[1] == 42\n"
        "}\n"), "heap struct reference fields load handles on reads and preserve lvalues on writes.");

    // Like a native view, the heap record starts with an empty callback slot.
    ns_expect(ns_expr_eval_bool(
        "type callback = (ref event) -> void\n"
        "struct event { count: i32, on_fire: callback }\n"
        "fn main() bool {\n"
        "    let events = [event](1)\n"
        "    events[0].count = 7\n"
        "    events[0].on_fire({ item in assert item.count == 7 })\n"
        "    return events[0].count == 7\n"
        "}\n"), "callback registration writes to the heap field slot without disturbing adjacent fields.");

    {
        const char *src =
            "struct resource_type { value_type: type }\n"
            "fn same_type(value: type) type { return value }\n"
            "fn main() bool {\n"
            "    let scalar: type = i8\n"
            "    let resource = resource_type { value_type: u8 }\n"
            "    lit float_type: type = f32\n"
            "    return scalar == i8 && resource.value_type == u8 &&\n"
            "           same_type(float_type) == f32 && u8 != i8\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src),
                  "builtin types are first-class type values in fields, args, returns and lit values.");
    }

    ns_expect(ns_expr_error_contains(
                  "fn main() bool { return u8 + i8 == u8 }\n",
                  "type values only support equality operators"),
              "type values keep distinct semantics despite their i32 runtime representation.");

    {
        const char *src =
            "lit global_base = 40\n"
            "lit global_answer: i64 = (global_base + 2) as i64\n"
            "fn main() bool {\n"
            "    lit local_answer = global_base + 2\n"
            "    lit message = \"constant\"\n"
            "    return local_answer == 42 && global_answer == 42l && message == \"constant\"\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src),
                  "global and local lit definitions evaluate constant expressions.");
    }

    // A lit is a compile-time binding, so a global one may read a lit declared
    // further down. Regression: definition order used to decide this, which in
    // a project made the fate of a lit depend on which source file the linker
    // happened to place first.
    {
        const char *src =
            "lit grid_count = grid_size / grid_step\n"
            "lit grid_step = 16\n"
            "lit grid_size = 1536\n"
            "fn main() bool {\n"
            "    let cells = [i32](grid_count)\n"
            "    return grid_count == 96 && cells.len == 96\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "a global lit may reference a lit defined after it.");
    }

    ns_expect(ns_expr_error_contains(
                  "lit a = b + 1\nlit b = a + 1\nfn main() bool { return a == 0 }\n",
                  "unknown type"),
              "lits that depend on each other are still rejected.");

    ns_expect(ns_expr_error_contains(
                  "fn main() bool {\n    lit answer = 42\n    answer = 0\n    return true\n}\n",
                  "can't assign to lit value"),
              "a local lit cannot be reassigned.");
    ns_expect(ns_expr_error_contains(
                  "lit answer = 42\nfn main() bool {\n    answer += 1\n    return true\n}\n",
                  "can't assign to lit value"),
              "a global lit cannot be reassigned.");
    ns_expect(ns_expr_error_contains(
                  "fn value() i32 { return 42 }\nfn main() bool {\n    lit answer = value()\n    return true\n}\n",
                  "literal constant expression"),
              "a lit initializer rejects runtime calls.");
    ns_expect(ns_expr_error_contains(
                  "fn main() bool {\n    let value = 42\n    lit answer = value\n    return true\n}\n",
                  "literal constant expression"),
              "a lit initializer rejects ordinary variable references.");
    ns_expect(ns_expr_error_contains(
                  "fn main() bool {\n    lit answer: i32\n    return true\n}\n",
                  "requires an initializer"),
              "a lit definition requires an initializer.");

    {
        ns_vm vm = {0};
        ns_vm_set_ref_path(&vm, ns_str_cstr("test/ref"));
        const char *src =
            "use std\n"
            "fn main() bool { return sqrt(9.0d) == 3.0d }\n";
        ns_return_value r = ns_eval(&vm, ns_str_cstr((i8 *)src), ns_str_cstr("<ref-path-test>"));
        ns_expect(!ns_return_is_error(r) && ns_eval_bool(&vm, r.r),
                  "VM resolves modules from a configured reference path.");
    }

    {
        // REPL submissions are evaluated directly, so their top-level
        // expressions must still be type-checked before reaching std intrinsics.
        setenv("NS_REPL_RECOVER", "1", 1);
        ns_vm vm = {.repl = true};
        const char *src =
            "use std\n"
            "use io\n"
            "print(io)\n";
        ns_return_value r = ns_eval(&vm, ns_str_cstr((i8 *)src), ns_str_cstr("<repl-type-check>"));
        ns_expect(ns_return_is_error(r) && ns_str_equals_STR(r.e.msg, "unknown type."),
                  "REPL rejects an unknown print argument instead of evaluating it as a string.");
        unsetenv("NS_REPL_RECOVER");
    }

    {
        // A nested call must retain the actionable inner diagnostic instead of
        // replacing it with the generic "call expr error" message.
        setenv("NS_REPL_RECOVER", "1", 1);
        ns_vm vm = {0};
        const char *src =
            "fn fail() i32 { let values = [1] return values[2] }\n"
            "fn wrapper() i32 { return fail() }\n"
            "fn main() i32 { return wrapper() }\n";
        ns_return_value r = ns_eval(&vm, ns_str_cstr((i8 *)src), ns_str_cstr("<nested-call-error>"));
        ns_expect(ns_return_is_error(r) && ns_str_equals_STR(r.e.msg, "array index out of bounds. index=2 length=1\n  at fail\n  at wrapper\n  at main"),
                  "nested calls preserve the concrete inner error message.");
        ns_expect(r.e.loc.l == 1,
                  "nested calls preserve the inner error source location.");
        unsetenv("NS_REPL_RECOVER");
    }

    {
        const char *src =
            "fn main() bool {\n"
            "    let arr = [1, 2, 3]\n"
            "    return arr.len == 3 && arr[0] == 1 && arr[1] == 2 && arr[2] == 3\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "array literal infers element type and supports indexing.");
    }

    {
        const char *src =
            "fn limit() i32 { return 2 }\n"
            "fn base() i32 { return 0 }\n"
            "fn main() bool {\n"
            "    let arr = [i32](2)\n"
            "    for i in 0 ..< limit() { arr[base() + i] = i + 1 }\n"
            "    return arr[0] == 1 && arr[1] == 2\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src),
                  "call-ending for ranges do not consume the compound body as a trailing block.");
    }

    {
        const char *src =
            "fn center_y(height: f64) f64 { return height-54.0 }\n"
            "fn side(width: f64, height: f64) f64 { return center_y(height) + width }\n"
            "fn menu(width: f64, height: f64) f64 { return side(width, height) }\n"
            "fn main() bool { return menu(402.0, 874.0) == 1222.0 }\n";
        ns_expect(ns_expr_eval_bool(src),
                  "subtraction without whitespace survives nested numeric calls.");
    }

    {
        const char *src =
            "fn main() bool {\n"
            "    let arr: [f32] = [0, 1, 2]\n"
            "    return arr.len == 3 && arr[0] == 0.0 && arr[1] == 1.0 && arr[2] == 2.0\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "array literal adopts declared array element type.");
    }

    {
        const char *src =
            "fn main() bool {\n"
            "    let arr = [f32](3)\n"
            "    arr = [0.0, 1.0, 2.0]\n"
            "    return arr.len == 3 && arr[0] == 0.0 && arr[1] == 1.0 && arr[2] == 2.0\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "array literal works as an assignment right-hand side.");
    }

    // Regression: a call argument that is a bare identifier must resolve to the
    // caller's binding, not to a parameter of the same name that an earlier
    // argument of the same call already bound. Before the fix, `pick(a + 100, a)`
    // bound parameter `a` to 105 while evaluating the second argument, so the
    // bare `a` read 105 instead of the caller's 5.
    {
        const char *src =
            "fn pick(a: i32, b: i32) i32 { return b }\n"
            "fn main() bool {\n"
            "    let a = 5\n"
            "    return pick(a + 100, a) == 5\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "bare-identifier arg resolves to caller binding.");
    }

    // Same defect across three colliding parameters: every argument is evaluated
    // in the caller's scope, independent of the parameter names being bound.
    {
        const char *src =
            "fn three(a: i32, b: i32, c: i32) i32 { return a * 100 + b * 10 + c }\n"
            "fn main() bool {\n"
            "    let a = 1\n"
            "    let b = 2\n"
            "    return three(a + b, a, b) == 312\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "multiple colliding args resolve to caller bindings.");
    }

    // The original nscode/render.ns symptom: a struct-literal field initializer
    // that references a parameter (`y`) after an earlier argument bound a
    // same-named parameter. `center_v(x + 86.0, x, ...)` must place y at 11, not 97.
    {
        const char *src =
            "struct rect { x: f64, y: f64 }\n"
            "fn center_v(x: f64, y: f64, h: f64, ch: f64) rect {\n"
            "    return rect { x: x, y: y + (h - ch) * 0.5 }\n"
            "}\n"
            "fn main() bool {\n"
            "    let x = 0.0\n"
            "    let box = center_v(x + 86.0, x, 38.0, 16.0)\n"
            "    return box.y == 11.0\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "struct-literal field initializer uses caller value.");
    }

    // Eval caches static execution metadata, never a dynamic result. Warm every
    // cache repeatedly while locals/globals/members and recursive/callee
    // frames all change underneath the fixed AST.
    {
        const char *src =
            "let cache_global = 0\n"
            "struct cache_record { a: i32, b: i32, c: i32, d: i32, e: i32, f: i32, g: i32, h: i32, i: i32, value: i32 }\n"
            "fn recursive_sum(n: i32) i32 {\n"
            "    if n == 0 { return 0 }\n"
            "    return n + recursive_sum(n - 1)\n"
            "}\n"
            "fn pick(index: i32, second: i32) i32 { return second }\n"
            "fn cached_literal() str { return \"cached\\nliteral\" }\n"
            "fn main() bool {\n"
            "    let record = cache_record { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 }\n"
            "    let values = [i32](1)\n"
            "    let local = 0\n"
            "    let picked = 0\n"
            "    for index in 0 ..< 100 {\n"
            "        local += 1\n"
            "        cache_global += 2\n"
            "        record.value = local + cache_global\n"
            "        values[0] = record.value\n"
            "        picked = pick(index + 100, index)\n"
            "    }\n"
            "    return local == 100 && cache_global == 200 && record.value == 300 && values[0] == 300 && picked == 99 &&\n"
            "           recursive_sum(10) == 55 &&\n"
            "           cached_literal() == \"cached\\nliteral\"\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src),
                  "warmed eval plans keep dynamic values and recursive frames live.");
    }

    // The same parsed AST can be semantically resolved and evaluated by a VM
    // whose global symbol indices differ. Semantic cache resets must prevent
    // one VM's inline cache from becoming another VM's address recipe.
    {
        const char *src =
            "enum marker { zero = 0, two = 2 }\n"
            "struct pair { left: i32, right: i32 }\n"
            "fn answer(value: pair) i32 { return value.right + 40 }\n"
            "fn main() bool {\n"
            "    let value = pair { 1, 2 }\n"
            "    return answer(value) == 42 && marker.two == (2 as marker) &&\n"
            "           \"shared AST\" == \"shared AST\"\n"
            "}\n";
        ns_ast_ctx ast = {0};
        ns_return_bool parsed = ns_ast_parse(&ast, ns_str_cstr((i8 *)src), ns_str_cstr("<eval-cache-vm-owner>"));
        ns_vm first = {0};
        ns_vm second = {0};
        ns_symbol dummy = {.type = NS_SYMBOL_VALUE, .name = ns_str_cstr("__cache_shift"),
                           .val = ns_true, .parsed = true};
        ns_vm_push_symbol_global(&second, dummy);
        ns_return_value first_ret = ns_return_ok(value, ns_nil);
        ns_return_value second_ret = ns_return_ok(value, ns_nil);
        if (!ns_return_is_error(parsed)) {
            first_ret = ns_eval_ast(&first, &ast);
            second_ret = ns_eval_ast(&second, &ast);
        }
        ns_expect(!ns_return_is_error(parsed) && !ns_return_is_error(first_ret) &&
                      !ns_return_is_error(second_ret) && ns_eval_bool(&first, first_ret.r) &&
                      ns_eval_bool(&second, second_ret.r),
                  "eval plans are re-resolved when one AST is reused by another VM.");
    }

    // Sanity: ordinary left-associative float arithmetic through call arguments
    // keeps working (`x + w - 1.0`).
    {
        const char *src =
            "fn last(x: f64, w: f64) f64 { return x + w - 1.0 }\n"
            "fn main() bool {\n"
            "    return last(40.0, 200.0) == 239.0\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "chained additive float arithmetic in args.");
    }

    // --- additive / multiplicative operators, int and float ---
    {
        const char *src =
            "fn main() bool {\n"
            "    return 2 + 3 == 5 && 2 - 3 == -1 && 2 * 3 == 6 && 7 / 2 == 3 && 7 % 2 == 1\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "integer add sub mul div mod operators.");
    }
    {
        const char *src =
            "fn takes_i32(x: i32) bool { return x == 1 }\n"
            "fn takes_f32(x: f32) bool { return x == 1.5 }\n"
            "fn main() bool {\n"
            "    let i = 1\n"
            "    let f = 1.5\n"
            "    return takes_i32(i) && takes_f32(f)\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "unsuffixed literals infer to i32 and f32 by default.");
    }
    {
        const char *src =
            "fn takes_i8(x: i8) bool { return x == 1b }\n"
            "fn takes_u8(x: u8) bool { return x == 255ub }\n"
            "fn takes_i16(x: i16) bool { return x == 123s }\n"
            "fn takes_u16(x: u16) bool { return x == 456us }\n"
            "fn takes_u32(x: u32) bool { return x == 789u }\n"
            "fn takes_i64(x: i64) bool { return x == 100000l }\n"
            "fn takes_u64(x: u64) bool { return x == 100000ul }\n"
            "fn takes_f64(x: f64) bool { return x == 1.25d }\n"
            "fn main() bool {\n"
            "    let a = 1b\n"
            "    let b = 255ub\n"
            "    let c = 123s\n"
            "    let d = 456us\n"
            "    let e = 789u\n"
            "    let f = 100000l\n"
            "    let g = 100000ul\n"
            "    let h = 1.25d\n"
            "    return takes_i8(a) && takes_u8(b) && takes_i16(c) && takes_u16(d) && takes_u32(e) && takes_i64(f) && takes_u64(g) && takes_f64(h)\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "numeric literal suffixes infer explicit widths.");
    }
    {
        const char *src =
            "fn takes_f32(x: f32) bool { return x == 1.5 }\n"
            "fn main() bool {\n"
            "    let h = 1.5h\n"
            "    let hb = 1.5hb\n"
            "    return takes_f32(h) && takes_f32(hb)\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "half and brain-float literals fall back to f32 on CPU.");
    }
    {
        const char *src =
            "fn main() bool {\n"
            "    return 2.0 + 3.0 == 5.0 && 7.0 / 2.0 == 3.5 && 7.0 % 2.0 == 1.0\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "float add div mod operators (mod via fmod).");
    }

    // --- multiplicative binds tighter than additive, parens override ---
    {
        const char *src =
            "fn main() bool {\n"
            "    return 2 + 3 * 4 == 14 && 20 - 6 / 2 == 17 && (2 + 3) * 4 == 20 && 2 * (3 + 4) == 14\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "multiplicative over additive precedence, parens override.");
    }

    // --- left associativity of - / % chains ---
    {
        const char *src =
            "fn main() bool {\n"
            "    return 10 - 3 - 2 == 5 && 100 / 5 / 2 == 10 && 7 / 2 * 2 == 6 && 2 - 3 + 4 == 3 && 20 % 7 % 4 == 2\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "left-associative subtraction, division and modulo chains.");
    }
    {
        const char *src =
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
            "fn main() bool {\n"
            "    return rev_digits(102) == 201\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "loop body locals are scoped per iteration.");
    }

    // --- integer division truncates toward zero; remainder keeps the dividend's
    // sign, so (a / b) * b + a % b == a holds for negative operands too. ---
    {
        const char *src =
            "fn main() bool {\n"
            "    return -7 / 2 == -3 && 7 / -2 == -3 && -7 % 2 == -1 && -7 / 2 * 2 + -7 % 2 == -7\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "negative integer division truncates toward zero.");
    }

    // --- unary minus as the right operand of a binary operator ---
    {
        const char *src =
            "fn main() bool {\n"
            "    return 2 * -3 == -6 && 5 - -2 == 7 && -2 - -3 == 1 && -(2 * 3) == -6\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "unary minus as a right operand and on a product.");
    }

    // --- float precedence, negative factors, fmod sign follows the dividend ---
    {
        const char *src =
            "fn main() bool {\n"
            "    return 1.0 / 4.0 + 0.25 == 0.5 && -1.5 * -2.0 == 3.0 && 2.0 * 3.0 + 1.5 == 7.5 && -7.5 % 2.0 == -1.5\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "float precedence, negative factors and fmod sign.");
    }

    // --- arithmetic over variables: (a + b) * (a - b) == a*a - b*b ---
    {
        const char *src =
            "fn main() bool {\n"
            "    let a = 6\n"
            "    let b = 4\n"
            "    return (a + b) * (a - b) == a * a - b * b\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "difference-of-squares identity over variables.");
    }

    // --- parenthesized shifts composed with arithmetic ---
    {
        const char *src =
            "fn main() bool {\n"
            "    return (1 << 4) - 1 == 15 && (255 >> 4) + 1 == 16\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "parenthesized shifts composed with arithmetic.");
    }

    // --- cast results as arithmetic operands ---
    {
        const char *src =
            "fn main() bool {\n"
            "    return (7 as f64) / 2.0 == 3.5 && (7.9 as i32) * 2 == 14\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "cast results as arithmetic operands.");
    }

    // Regression: casting a stack-backed inferred i64 local to an i32 return
    // type must produce an immediate i32 value, not an immediate value still
    // tagged as stack-backed.
    {
        const char *src =
            "fn one() i32 {\n"
            "    let x = 1\n"
            "    return x\n"
            "}\n"
            "fn inc() i32 {\n"
            "    let x = 1\n"
            "    x = x + 1\n"
            "    return x\n"
            "}\n"
            "fn main() bool {\n"
            "    return one() == 1 && inc() == 2\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "numeric return cast from inferred local.");
    }

    // --- bitwise and shift operators ---
    {
        const char *src =
            "fn main() bool {\n"
            "    return (5 & 3) == 1 && (5 | 2) == 7 && (5 ^ 1) == 4 && (1 << 3) == 8 && (8 >> 2) == 2\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "bitwise & | ^ and shift << >> operators.");
    }

    // --- relational / equality operators, numbers ---
    {
        const char *src =
            "fn main() bool {\n"
            "    return 3 < 5 && 5 <= 5 && 5 > 3 && 5 >= 5 && 5 == 5 && 5 != 3\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "numeric relational and equality operators.");
    }

    // --- bool equality/relational regression: eval's cmp-op macro had no
    // NS_TYPE_BOOL case, so every bool comparison silently returned false. ---
    {
        const char *src =
            "fn main() bool {\n"
            "    return (true == true) && (false == false) && (true == false) == false && (true != false)\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "bool equality operators (regression: always returned false).");
    }

    // --- logical operators ---
    {
        const char *src =
            "fn main() bool {\n"
            "    return (true && true) && (true && false) == false && (false || true) && (false || false) == false\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "logical && || operators.");
    }

    // --- unary minus ---
    {
        const char *src =
            "fn main() bool {\n"
            "    let n = 5\n"
            "    let f = 2.5\n"
            "    return -n == -5 && -f == -2.5\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "unary minus on int and float.");
    }

    // --- unary logical not (bool variable): reads the operand through the
    // stack, not the immediate union field. ---
    {
        const char *src =
            "fn main() bool {\n"
            "    let a = true\n"
            "    let b = false\n"
            "    return (!a == false) && !b\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "unary not on a bool variable.");
    }

    // --- unary not on a parenthesized compound expression: `!(a == b)`. ---
    {
        const char *src =
            "fn main() bool {\n"
            "    return !(1 == 2) && !(3 < 1) && (!(1 == 1) == false)\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "unary not on a parenthesized expr.");
    }

    // --- a statement block after a unary condition is not a designated
    // expression attached to the operand. ---
    {
        const char *src =
            "fn main() bool {\n"
            "    let visible = false\n"
            "    if !visible { return true }\n"
            "    return false\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "if block stays separate from a unary bool operand.");
    }

    // --- unary not on call and member operands, plus double negation. ---
    {
        const char *src =
            "struct flags { on: bool }\n"
            "fn ready() bool { return false }\n"
            "fn main() bool {\n"
            "    let f = flags { on: false }\n"
            "    return !ready() && !f.on && !!true\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "unary not on call/member operands and double negation.");
    }

    // --- unary minus on a parenthesized expression (fixed alongside not). ---
    {
        const char *src =
            "fn main() bool {\n"
            "    return -(1 + 2) == -3\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "unary minus on a parenthesized expr.");
    }

    // --- unary bitwise not `~` on integers: ~x == -x - 1, and it composes with
    // other bitwise ops, nesting, and parenthesised operands. ---
    {
        const char *src =
            "fn main() bool {\n"
            "    let a = 5\n"
            "    return ~a == -6 && ~0 == -1 && (a & ~1) == 4 && ~~a == 5 && ~(2 + 3) == -6\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "unary bitwise not on integers.");
    }


    // --- cast expr ---
    {
        const char *src =
            "fn main() bool {\n"
            "    let i = 7\n"
            "    let f = i as f64\n"
            "    let f2 = 7.9\n"
            "    let i2 = f2 as i32\n"
            "    return f == 7.0 && i2 == 7\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "cast expr between int and float.");
    }

    // --- desig (struct literal) + member expr ---
    {
        const char *src =
            "struct point { x: f64, y: f64 }\n"
            "fn main() bool {\n"
            "    let p = point { x: 1.0, y: 2.0 }\n"
            "    return p.x == 1.0 && p.y == 2.0\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "struct literal (desig expr) and member access.");
    }

    {
        const char *src =
            "struct sample { x: i32, y: i32, z: i32 }\n"
            "fn all_zero(value: sample) bool { return value.x == 0 && value.y == 0 && value.z == 0 }\n"
            "fn main() bool {\n"
            "    let value = sample { 10, 20, 30 }\n"
            "    if all_zero(sample { 0, 0, 0 }) {\n"
            "        return value.x == 10 && value.y == 20 && value.z == 30\n"
            "    }\n"
            "    return false\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src),
                  "positional struct literal fields follow declaration order, including inside conditions.");
    }

    {
        const char *src =
            "struct flag { enabled: bool }\n"
            "fn main() bool {\n"
            "    if flag { enabled: true }.enabled { return true }\n"
            "    return false\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src),
                  "named struct literals remain valid at the top level of control-flow conditions.");
    }

    ns_expect(ns_expr_error_contains(
                  "struct sample { x: i32, y: i32, z: i32 }\nfn main() sample { return sample { 0, y: 0, 0 } }\n",
                  "cannot mix positional and named fields"),
              "struct literals reject positional fields followed by named fields.");
    ns_expect(ns_expr_error_contains(
                  "struct sample { x: i32, y: i32, z: i32 }\nfn main() sample { return sample { x: 0, 0, z: 0 } }\n",
                  "cannot mix named and positional fields"),
              "struct literals reject named fields followed by positional fields.");
    ns_expect(ns_expr_error_contains(
                  "struct sample { x: i32, y: i32 }\nfn main() sample { return sample { 0, 0, 0 } }\n",
                  "too many positional fields"),
              "positional struct literals reject values beyond the declared fields.");

    // --- index expr on array, plus array .len member ---
    {
        const char *src =
            "fn main() bool {\n"
            "    let arr = [i32](3)\n"
            "    arr[0] = 10\n"
            "    arr[1] = 20\n"
            "    arr[2] = 30\n"
            "    return arr[1] == 20 && arr.len == 3\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "array index expr and .len member.");
    }

    // --- ref param mutation ---
    {
        const char *src =
            "struct point { x: f64, y: f64 }\n"
            "fn add_x(v: ref point, dx: f64) void {\n"
            "    v.x = v.x + dx\n"
            "}\n"
            "fn main() bool {\n"
            "    let p = point { x: 5.0, y: 0.0 }\n"
            "    add_x(p, 3.0)\n"
            "    return p.x == 8.0\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "ref param mutates caller's struct.");
    }

    // --- bare return from a void function ---
    {
        const char *src =
            "struct point { x: f64, y: f64 }\n"
            "fn set_once(v: ref point) void {\n"
            "    v.x = 1.0\n"
            "    return;\n"
            "    v.x = 2.0\n"
            "}\n"
            "fn noop() void { return }\n"
            "fn main() bool {\n"
            "    let p = point { x: 0.0, y: 0.0 }\n"
            "    set_once(ref p)\n"
            "    noop()\n"
            "    return p.x == 1.0\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "bare return exits void functions, including single-line bodies.");
    }

    // --- block/closure expr: no captures, stored via typed var-def, then called.
    // Regression: ns_eval_local_var_def only accepted an exact type-index match,
    // but a closure's own synthesized NS_TYPE_FN symbol never equals a declared
    // `type X = (...) -> ...` alias's index even when signatures match, so this
    // always failed with "local var def type mismatch." ---
    {
        const char *src =
            "type unary_op = (i32) -> i32\n"
            "fn main() bool {\n"
            "    let double: unary_op = { x in\n"
            "        return x * 2\n"
            "    }\n"
            "    return double(21) == 42\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "no-capture closure stored via typed var-def (regression).");
    }

    // --- block/closure expr passed directly as a call argument ---
    {
        const char *src =
            "type op_fn = (i32, i32) -> i32\n"
            "fn do_op(op: op_fn, a: i32, b: i32) i32 { return op(a, b) }\n"
            "fn main() bool {\n"
            "    return do_op({ a, b in\n"
            "        return a - b\n"
            "    }, 5, 3) == 2\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "closure passed directly as a call argument.");
    }

    // --- block/closure expr that captures an outer local, passed as a call arg.
    // Regression: ns_eval_block_expr read the capture-struct size from the wrong
    // union member (sym->st.stride instead of sym->bc.st.stride), which is never
    // populated for a block symbol, handing ns_eval_alloc a garbage size and
    // corrupting the interpreter's stack/heap. ---
    {
        const char *src =
            "type unary_op = (i32) -> i32\n"
            "fn apply(v: i32, op: unary_op) i32 { return op(v) }\n"
            "fn main() bool {\n"
            "    let bias = 100\n"
            "    let r = apply(5, { a in\n"
            "        return a + bias\n"
            "    })\n"
            "    return r == 105\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "capturing closure as call arg (regression: wrong union stride).");
    }

    // --- capturing closure stored via typed var-def (combines both fixes) ---
    {
        const char *src =
            "type unary_op = (i32) -> i32\n"
            "fn main() bool {\n"
            "    let sum = 7\n"
            "    let bias = 1\n"
            "    let capture: unary_op = { a in\n"
            "        return a + sum + bias\n"
            "    }\n"
            "    return capture(5) == 13\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "capturing closure stored via typed var-def.");
    }

    // --- string interpolation / format expr ---
    {
        const char *src =
            "fn main() bool {\n"
            "    let name = \"ns\"\n"
            "    let n = 2\n"
            "    let s = `hello {name} {n + 1}`\n"
            "    return s == \"hello ns 3\"\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "string format (interpolation) expr.");
    }

    // --- string relational ordering regression: eval treated every REL_OP
    // ('<','<=','>','>=') as a plain equality check, so "a" < "b" returned
    // false and "b" > "a" also returned false. ---
    {
        const char *src =
            "fn main() bool {\n"
            "    return (\"a\" < \"b\") && (\"b\" < \"a\") == false && (\"a\" <= \"a\") && (\"b\" > \"a\") && (\"a\" > \"b\") == false\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "string relational ordering (regression: always equality).");
    }

    // --- single-line function body containing an assignment statement
    // (regression): a body written on one line with the open brace on the same
    // line ({ v.x = 1.0 }) used to fail to parse with "expected function body",
    // because the expression-statement parser required a newline/EOF terminator
    // and rejected the closing brace. It must now parse, compile and run like its
    // multiline equivalent. ---
    {
        const char *src =
            "struct point { x: f64, y: f64 }\n"
            "fn set_x(v: ref point) void { v.x = 1.0 }\n"
            "fn main() bool {\n"
            "    let p = point { x: 0.0, y: 0.0 }\n"
            "    set_x(ref p)\n"
            "    return p.x == 1.0\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "single-line function body with an assignment statement.");
    }

    // --- prefix operator over a postfix chain (regression): the unary operand
    // parser folded a single postfix step, so `!slots[i].alive` took `slots[i]`
    // as the operand of `!` and failed with "logical not requires a bool
    // operand". Chains that start with a member (`!a.b.c`) already worked. ---
    {
        const char *src =
            "struct slot { alive: bool, size: i32 }\n"
            "fn main() bool {\n"
            "    let slots = [slot](2)\n"
            "    slots[1].alive = true\n"
            "    slots[1].size = 3\n"
            "    return !slots[0].alive && !!slots[1].alive && -slots[1].size == -3\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "a prefix operator applies to a whole index/member chain.");
    }

    // --- single-line `continue` body (regression): `if cond { continue }` used
    // to fail with "unexpected expr", because the jump-statement parser required
    // a newline right after `continue` and so rejected the closing brace of a
    // one-line body, unlike `break` and `return`. ---
    {
        const char *src =
            "fn main() bool {\n"
            "    let sum = 0\n"
            "    for i in 0 ..< 10 {\n"
            "        if (i & 1) == 0 { continue }\n"
            "        sum = sum + i\n"
            "    }\n"
            "    return sum == 25\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "single-line body with a bare continue.");
    }

    // --- utf8 source text: str is utf8-encoded by default, so multibyte
    // identifiers and string literals flow through tokenize/parse/eval
    // unchanged, including as format-string interpolation inputs. ---
    {
        const char *src =
            "fn main() bool {\n"
            "    let 答案 = 40\n"
            "    let 名字 = \"世界\"\n"
            "    let s = `你好 {名字} {答案 + 2}`\n"
            "    return 答案 + 2 == 42 && s == \"你好 世界 42\"\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "utf8 identifiers and string literals through parse and eval.");
    }

    // --- escaped quotes inside string literals (tokenizer regression: the
    // literal used to end at the first quote even when escaped, which made
    // everything after `say \` tokenize as code and fail to parse). ---
    {
        const char *src =
            "fn main() bool {\n"
            "    let s = \"say \\\"hi\\\"\"\n"
            "    let t = \"ok\"\n"
            "    return t == \"ok\"\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "escaped quote stays inside a string literal.");
    }

    // --- std.utf8_len counts codepoints while byte indexing stays byte-based ---
    {
        const char *src =
            "use std\n"
            "fn main() bool {\n"
            "    return utf8_len(\"你好ns\") == 4 && utf8_len(\"ns\") == 2\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "std.utf8_len counts utf8 codepoints.");
    }

    // --- std file handles survive storage in locals. close(fd) must read the
    // u64 handle value, not the stack slot offset of the local variable. ---
    {
        FILE *f = fopen("bin/ns_std_file_test.txt", "wb");
        ns_expect(f != NULL, "test fixture file opens for writing.");
        if (f) {
            fwrite("hello profile", 1, 13, f);
            fclose(f);
        }

        const char *src =
            "use std\n"
            "enum file_handle: u64 { invalid = 0, }\n"
            "fn main() bool {\n"
            "    let fd = open(\"bin/ns_std_file_test.txt\", \"rb\") as file_handle\n"
            "    if fd == file_handle.invalid {\n"
            "        return false\n"
            "    }\n"
            "    let data = read(fd)\n"
            "    close(fd)\n"
            "    return data == \"hello profile\"\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "enum-backed FFI handles use their u64 ABI in locals and native calls.");
    }

    // --- async fn call spawns a task; await yields its typed result ---
    {
        const char *src =
            "use task\n"
            "async fn work(n: i32) i32 {\n"
            "    return n * 2\n"
            "}\n"
            "fn main() bool {\n"
            "    let t = work(21)\n"
            "    return await t == 42\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "async fn call returns a task and await yields its result.");
    }

    // --- await composes directly over an async call expression ---
    {
        const char *src =
            "use task\n"
            "async fn add(a: i32, b: i32) i32 {\n"
            "    return a + b\n"
            "}\n"
            "fn main() bool {\n"
            "    return (await add(20, 22)) == 42\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "await applies directly to an async call.");
    }

    // --- dispatch runs a block on a worker thread; free variables are
    // captured automatically and snapshotted at dispatch time ---
    {
        const char *src =
            "use task\n"
            "fn main() bool {\n"
            "    let base = 10\n"
            "    let t = dispatch(queue_worker) { in return base + 32 }\n"
            "    base = 100\n"
            "    return await t == 42\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "dispatch captures referenced variables into the task.");
    }

    // --- task handles report completion; wait blocks without a result ---
    {
        const char *src =
            "use task\n"
            "fn main() bool {\n"
            "    let t = dispatch(queue_worker) { in return 1 }\n"
            "    wait(t)\n"
            "    return done(t) && !cancelled(t)\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "wait/done/cancelled observe task completion.");
    }

    // --- cancellation is cooperative: the task unwinds at its next
    // suspension point and reports cancelled ---
    {
        const char *src =
            "use task\n"
            "fn main() bool {\n"
            "    let t = dispatch(queue_worker) { in\n"
            "        let i = 0\n"
            "        loop i < 100000 {\n"
            "            sleep(5)\n"
            "            i = i + 1\n"
            "        }\n"
            "        return i\n"
            "    }\n"
            "    cancel(t)\n"
            "    wait(t)\n"
            "    return done(t) && cancelled(t)\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "cancel stops a running task cooperatively.");
    }

    // --- concurrent tasks make independent progress (await order does not
    // matter, results stay attached to their handles) ---
    {
        const char *src =
            "use task\n"
            "async fn id(n: i32) i32 {\n"
            "    sleep(10)\n"
            "    return n\n"
            "}\n"
            "fn main() bool {\n"
            "    let a = id(1)\n"
            "    let b = id(2)\n"
            "    let c = id(3)\n"
            "    let rc = await c\n"
            "    let ra = await a\n"
            "    let rb = await b\n"
            "    return ra == 1 && rb == 2 && rc == 3\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "concurrent tasks resolve independently of await order.");
    }

    // --- task results cross the thread boundary for reference-shaped values ---
    {
        const char *src =
            "use task\n"
            "async fn greet(name: str) str {\n"
            "    return name + \"!\"\n"
            "}\n"
            "fn main() bool {\n"
            "    return (await greet(\"ns\")) == \"ns!\"\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "task results carry strings across the boundary.");
    }

    // --- a block without a declared return type infers it from its first
    // return stmt, so dispatch types as task[i32] ---
    {
        const char *src =
            "use task\n"
            "fn main() bool {\n"
            "    let t = dispatch(queue_worker, { in return 40 + 2 })\n"
            "    return await t == 42\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "dispatched block infers its return type.");
    }

    // --- dispatching to the current logical level uses the inline coroutine
    // path; the task is complete when dispatch returns ---
    {
        const char *src =
            "use task\n"
            "fn main() bool {\n"
            "    let t = dispatch(queue_main) { in return 42 }\n"
            "    return done(t) && (await t) == 42\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "same-level dispatch completes on the inline coroutine path.");
    }

    // --- a worker dispatching more work to queue_worker stays on its worker
    // thread and composes through a completed task handle ---
    {
        const char *src =
            "use task\n"
            "fn main() bool {\n"
            "    let outer = dispatch(queue_worker) { in\n"
            "        let inner = dispatch(queue_worker) { in return 40 + 2 }\n"
            "        return done(inner) && (await inner) == 42\n"
            "    }\n"
            "    return await outer\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "nested same-level worker dispatch uses the inline coroutine path.");
    }

    // --- tasks compose: an async fn may spawn and await other tasks ---
    {
        const char *src =
            "use task\n"
            "async fn leaf(n: i32) i32 {\n"
            "    sleep(5)\n"
            "    return n\n"
            "}\n"
            "async fn branch(n: i32) i32 {\n"
            "    let a = leaf(n)\n"
            "    let b = leaf(n + 1)\n"
            "    return (await a) + (await b)\n"
            "}\n"
            "fn main() bool {\n"
            "    return (await branch(10)) == 21\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src), "a task awaits tasks it spawned itself.");
    }

    // --- nominal enums, constants, storage and integer lowering ---
    {
        const char *src =
            "enum os_platform: u8 { unknown = 0, macos, linux = macos + 4, other, }\n"
            "enum signed_code { low = -2, next, mask = (1 << 4) | 3, }\n"
            "struct host { platform: os_platform }\n"
            "fn identity(value: os_platform) os_platform { return value }\n"
            "fn main() bool {\n"
            "    let platform = identity(os_platform.macos)\n"
            "    let raw: u8 = platform\n"
            "    let restored = raw as os_platform\n"
            "    let item = host { platform: restored }\n"
            "    let values = [os_platform](2)\n"
            "    values[0] = os_platform.unknown\n"
            "    values[1] = item.platform\n"
            "    let labels = [os_platform: i32](4)\n"
            "    labels[os_platform.macos] = 7\n"
            "    return raw == 1 && restored == os_platform.macos && values[1] == platform && labels[restored] == 7 && os_platform.other == 6 && signed_code.next == -1 && signed_code.mask == 19 && (os_platform.linux | 2) == 7 && os_platform.linux > platform\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src),
                  "enums support constants, functions, structs, containers, casts and integer operations.");
    }

    {
        ns_vm vm = {0};
        const char *named =
            "enum os_platform: u8 { unknown = 0, macos, }\n"
            "fn main() os_platform { return os_platform.macos }\n";
        ns_return_value r = ns_eval(&vm, ns_str_cstr((i8 *)named), ns_str_cstr("<enum-format-named>"));
        ns_str text = ns_return_is_error(r) ? ns_str_null : ns_fmt_value(&vm, r.r);
        ns_expect(!ns_return_is_error(r) && ns_str_equals(text, ns_str_cstr("os_platform.macos")),
                  "named enum values format as Enum.member.");
        ns_str_free(text);
    }

    {
        const char *src =
            "enum e_i8: i8 { min = -128, max = 127, }\n"
            "enum e_u8: u8 { min = 0, max = 255, }\n"
            "enum e_i16: i16 { min = -32768, max = 32767, }\n"
            "enum e_u16: u16 { min = 0, max = 65535, }\n"
            "enum e_i32: i32 { min = -2147483648, max = 2147483647, }\n"
            "enum e_u32: u32 { min = 0, max = 4294967295, }\n"
            "enum e_i64: i64 { min = -9223372036854775808, max = 9223372036854775807, }\n"
            "enum e_u64: u64 { min = 0, max = 18446744073709551615, }\n"
            "fn main() bool {\n"
            "    let i8v: i8 = e_i8.min\n"
            "    let u8v: u8 = e_u8.max\n"
            "    let i16v: i16 = e_i16.min\n"
            "    let u16v: u16 = e_u16.max\n"
            "    let i32v: i32 = e_i32.min\n"
            "    let u32v: u32 = e_u32.max\n"
            "    let i64v: i64 = e_i64.min\n"
            "    let u64v: u64 = e_u64.max\n"
            "    return (i8v as e_i8) == e_i8.min && (u8v as e_u8) == e_u8.max && (i16v as e_i16) == e_i16.min && (u16v as e_u16) == e_u16.max && (i32v as e_i32) == e_i32.min && (u32v as e_u32) == e_u32.max && (i64v as e_i64) == e_i64.min && (u64v as e_u64) == e_u64.max\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src),
                  "all eight enum underlying integer types accept their boundary values.");
    }

    {
        ns_vm vm = {0};
        const char *unnamed =
            "enum os_platform: u8 { unknown = 0, macos, }\n"
            "fn main() os_platform { return 3 as os_platform }\n";
        ns_return_value r = ns_eval(&vm, ns_str_cstr((i8 *)unnamed), ns_str_cstr("<enum-format-unnamed>"));
        ns_str text = ns_return_is_error(r) ? ns_str_null : ns_fmt_value(&vm, r.r);
        ns_expect(!ns_return_is_error(r) && ns_str_equals(text, ns_str_cstr("os_platform(3)")),
                  "unnamed enum values format as Enum(value).");
        ns_str_free(text);
    }

    ns_expect(ns_expr_error_contains(
                  "enum state: u8 { off = 0, on, }\nfn main() state { return 1 }\n",
                  "expected state, got i32"),
              "integers do not implicitly convert to enums.");
    ns_expect(ns_expr_error_contains(
                  "enum first { value = 0, }\nenum second { value = 0, }\nfn main() first { return second.value }\n",
                  "expected first, got second"),
              "different enum types are not implicitly compatible.");
    ns_expect(ns_expr_error_contains("enum empty { }\n", "at least one member"),
              "enum definitions must be non-empty.");
    ns_expect(ns_expr_error_contains(
                  "enum state: u8 { off = 0, on, }\nfn main() state { return on }\n",
                  "unknown type"),
              "enum members are not injected into the global scope.");
    ns_expect(ns_expr_error_contains("enum bad: f32 { value = 0, }\n", "integer type"),
              "enum underlying types must be builtin integers.");
    ns_expect(ns_expr_error_contains("enum bad: u8 { a = 1, b = 1, }\n", "duplicate enum member value"),
              "duplicate enum values are rejected.");
    ns_expect(ns_expr_error_contains("enum bad: u8 { a = b, b = 1, }\n", "preceding members"),
              "forward enum member references are rejected.");
    ns_expect(ns_expr_error_contains("enum bad: u8 { a = 1 / 0, }\n", "division by zero"),
              "division by zero in enum constants is rejected.");
    ns_expect(ns_expr_error_contains("enum bad { a = 1 << -1, }\n", "invalid shift"),
              "invalid shifts in enum constants are rejected.");
    ns_expect(ns_expr_error_contains(
                  "enum bad { a = 170141183460469231731687303715884105727 + 1, }\n",
                  "overflow in enum constant expression"),
              "enum constant-expression overflow is rejected.");
    ns_expect(ns_expr_error_contains("enum bad: u8 { max = 255, overflow, }\n", "outside its underlying type range"),
              "automatic enum increments are range checked.");
    ns_expect(ns_expr_error_contains("enum bad: u8 { a = 1, a = 2, }\n", "duplicate enum member name"),
              "duplicate enum member names are rejected.");
    ns_expect(ns_expr_error_contains(
                  "enum state: u8 { off = 0, on, }\nfn main() state { return 1.0 as state }\n",
                  "cast expr type mismatch"),
              "floating-point values cannot be cast to enums.");
    ns_expect(ns_expr_error_contains(
                  "enum state: u8 { off = 0, on, }\nfn main() state { return 256 as state }\n",
                  "outside enum range"),
              "integer-to-enum casts enforce the underlying range.");

    {
        const char *src =
            "struct float2 { x: f32, y: f32 }\n"
            "struct float3 { x: f32, y: f32, z: f32 }\n"
            "fn length(v: float3) f32 { return v.x + v.y + v.z }\n"
            "fn length(v: float2) f32 { return v.x + v.y }\n"
            "fn main() bool {\n"
            "    return length(float2 { 1.0, 2.0 }) == 3.0 &&\n"
            "           length(float3 { 1.0, 2.0, 3.0 }) == 6.0\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src),
                  "later fn defs with the same name resolve by first-arg type.");
    }

    // A ref binding given another ref rebinds to what that ref aliases. It used
    // to copy the referent's leading bytes into the binding instead, which
    // turned an opaque handle a native module returned into the contents it
    // pointed at: reads still looked plausible and the eventual free took an
    // address that was never allocated.
    {
        const char *src =
            "struct box { value: i32, tail: i32 }\n"
            "let bound: ref box = nil\n"
            "fn stash(b: ref box) { bound = b }\n"
            "fn main() bool {\n"
            "    let target = box { 7, 11 }\n"
            "    stash(ref target)\n"
            "    bound.value = 42\n"
            "    target.tail = 13\n"
            "    return bound.value == 42 && target.value == 42 &&\n"
            "           bound.tail == 13 && target.tail == 13\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src),
                  "a ref global assigned a ref aliases its referent instead of copying it.");
    }

    // The other half of the same rule: a ref to a scalar is a box, so a plain
    // value assigned to it is written through to the referent rather than
    // rebinding the reference.
    {
        const char *src =
            "fn main() bool {\n"
            "    let a = 1\n"
            "    let b = ref a\n"
            "    let c = a\n"
            "    b = 2\n"
            "    return a == 2 && b == 2 && c == 1\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src),
                  "a plain value assigned to a scalar ref still writes through to its referent.");
    }

    // The heap-payload half of write-through: a plain struct assigned to a ref
    // still copies into the referent rather than rebinding the reference to the
    // temporary.
    {
        const char *src =
            "struct box { value: i32, tail: i32 }\n"
            "fn main() bool {\n"
            "    let target = box { 7, 11 }\n"
            "    let bound = ref target\n"
            "    bound = box { 42, 13 }\n"
            "    return bound.value == 42 && target.value == 42 &&\n"
            "           bound.tail == 13 && target.tail == 13\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src),
                  "a plain struct assigned to a ref still writes through to its referent.");
    }

    {
        ns_vm vm = {0};
        ns_return_value r = ns_eval(&vm, ns_str_cstr((i8 *)"fn main() type { return fp4 }\n"),
                                    ns_str_cstr("<fp4-type-fmt>"));
        ns_str text = ns_return_is_error(r) ? ns_str_null : ns_fmt_value(&vm, r.r);
        ns_expect(!ns_return_is_error(r) && ns_str_equals_STR(text, "fp4"),
                  "fp4 formats as its type name when returned as a type value.");
    }

    {
        const char *src =
            "use std\n"
            "type cell = fp4 | f32\n"
            "type fp4_reader = (fp4) -> f32\n"
            "let g_weight: fp4 = 1.5 as fp4\n"
            "fn main() bool {\n"
            "    let t: type = fp4\n"
            "    if t != fp4 || fp4 == f32 || fp4 == u8 { return false }\n"
            "    let a = 1.5 as fp4\n"
            "    let b = (-6.0) as fp4\n"
            "    let fmt = `{a} {b}`\n"
            "    if fmt != \"1.50 -6.00\" { return false }\n"
            "    let d = [fp4: i32](8)\n"
            "    d[a] = 11\n"
            "    d[b] = 22\n"
            "    if !has(d, 1.5 as fp4) || d[a] != 11 || d[b] != 22 { return false }\n"
            "    let s = set[fp4](8)\n"
            "    if !insert(s, a) || insert(s, 1.5 as fp4) || !has(s, a) || !remove(s, a) || has(s, a) { return false }\n"
            "    let u: cell = a\n"
            "    let f = u as f32\n"
            "    let back = (f + 0.5) as fp4\n"
            "    let reader: fp4_reader = { x in\n"
            "        return (g_weight as f32) + (back as f32) + (x as f32)\n"
            "    }\n"
            "    g_weight = 3.0 as fp4\n"
            "    return f == 1.5 && fp4_bits(u as fp4) == 3ub && reader(0.5 as fp4) == 5.5\n"
            "}\n";
        ns_expect(ns_expr_eval_bool(src),
                  "fp4 supports type values, formatting, dicts, sets, unions, closures, and globals.");
    }

    ns_expect(ns_expr_error_contains("fn main() { let x: fp4 = 1.0 }\n", "type mismatch"),
              "fp4 rejects implicit float initialization.");
    ns_expect(ns_expr_error_contains("fn main() { let x = 1.0d as fp4 }\n", "cast expr type mismatch"),
              "fp4 rejects direct cast from f64.");
    ns_expect(ns_expr_error_contains("fn main() { let x = (1.0 as fp4) as i32 }\n", "cast expr type mismatch"),
              "fp4 rejects direct cast to i32.");
    ns_expect(ns_expr_error_contains("fn main() { let x = (1.0 as fp4) + (1.0 as fp4) }\n", "fp4 operators"),
              "fp4 rejects direct binary arithmetic.");
    ns_expect(ns_expr_error_contains("fn main() { let x = -(1.0 as fp4) }\n", "unary expr type mismatch"),
              "fp4 rejects unary negation.");
    ns_expect(ns_expr_error_contains("enum bad: fp4 { a = 0, }\n", "integer type"),
              "fp4 is rejected as an enum underlying type.");

    return 0;
}
