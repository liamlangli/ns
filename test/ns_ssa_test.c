#include "ns_test.h"
#include "ns_os.h"
#include "ns_ssa.h"
#include "ns_wasm.h"
#include "ns_native_rt.h"

static void test_native_pins(void) {
    ns_rt_reset();
    int64_t mark = ns_rt_scope_enter();
    int64_t scratch = ns_rt_alloc(32);
    int native_handle = 0;
    ns_rt_pin_ref((int64_t)(uintptr_t)&native_handle);
    ns_rt_scope_leave(mark, 0, 0);
    ns_expect(ns_rt_alloc(32) == scratch, "a native handle does not pin script heap temporaries.");
    mark = ns_rt_scope_enter();
    int64_t kept = ns_rt_alloc(32);
    ns_rt_store(kept, 0, 42, 8);
    ns_rt_pin_ref(kept);
    ns_rt_scope_leave(mark, 0, 0);
    ns_expect(ns_rt_alloc(32) > kept && ns_rt_load(kept, 0, 8) == 42,
              "a complex script ref still pins its reachable heap.");
    int64_t text = ns_rt_itos(123456);
    ns_rt_pin_str(text);
    ns_rt_pin_str(text);
    mark = ns_rt_scope_enter();
    scratch = ns_rt_alloc(32);
    ns_rt_pin_str(text);
    ns_rt_scope_leave(mark, 0, 0);
    ns_expect(ns_rt_alloc(32) == scratch, "re-pinning a published string does not pin unrelated temporaries.");
    ns_rt_reset();
}

// A map stored through a ref can escape before a nested call fills it.
// Rewinding past the map must also preserve the later string key.
static void test_owned_after_publish(int64_t padding) {
    ns_rt_reset();
    int64_t mark = ns_rt_scope_enter();
    int64_t map = ns_rt_map_new(8, 2);
    ns_rt_pin_all();
    int64_t inner = ns_rt_scope_enter();
    if (padding) ns_rt_alloc(padding);
    int64_t key = ns_rt_from_bytes("Test", 4);
    ns_rt_map_set(map, ns_rt_promote_str_in(map, key), 42);
    ns_rt_scope_leave(inner, 0, 0);
    ns_rt_scope_leave(mark, 0, 0);
    ns_rt_from_bytes("other", 5);
    int64_t lookup = ns_rt_from_bytes("Test", 4);
    ns_expect(ns_rt_map_has(map, lookup) && ns_rt_map_get(map, lookup) == 42,
              "a key added after its map escaped survives nested rewinds.");
    ns_rt_reset();
}

// Leave 30 bytes at the end of the first 64 KiB scratch slab. The
// aligned mark has 24 bytes left, including the 16-byte allocation guard.
// The caller and callee share that mark when neither allocates before the call.
static void test_nested_slab_return(void) {
    ns_rt_reset();
    ns_rt_alloc(64 * 1024 - 30);
    int64_t outer = ns_rt_scope_enter();
    int64_t inner = ns_rt_scope_enter();
    int64_t text = ns_rt_from_bytes("f32", 3);
    text = ns_rt_scope_leave(inner, text, -1);
    text = ns_rt_scope_leave(outer, text, -1);
    ns_rt_store(ns_rt_alloc(8), 0, 1, 8);
    ns_expect(ns_rt_load(text, 4, 4) == 3 && ns_rt_strcmp(text, ns_rt_from_bytes("f32", 3)) == 0,
              "a string returned across a slab boundary survives the caller's next allocation.");

    ns_rt_reset();
    ns_rt_alloc(64 * 1024 - 30);
    outer = ns_rt_scope_enter();
    inner = ns_rt_scope_enter();
    ns_rt_alloc(32);
    int64_t block = ns_rt_alloc(8);
    ns_rt_store(block, 0, 42, 8);
    block = ns_rt_scope_leave(inner, block, 8);
    block = ns_rt_scope_leave(outer, block, 8);
    ns_rt_store(ns_rt_alloc(8), 0, 1, 8);
    ns_expect(ns_rt_load(block, 0, 8) == 42,
              "a flat value returned across a slab boundary survives the caller's next allocation.");
    ns_rt_reset();
}

static void test_allocation_free_scopes(void) {
    const char *source =
        "fn leaf(n: i32) i32 { return n + 1 }\n"
        "fn chain(n: i32) i32 { return leaf(n) * 2 }\n"
        "fn scratch(n: i32) i32 { let a = [i32](8)\n a[0] = n\n return a[0] }\n"
        "fn allocating(n: i32) i32 { return scratch(n) }\n"
        "fn main() i32 { return chain(1) + allocating(2) }\n";
    ns_ast_ctx ctx = {0};
    ns_return_bool parsed = ns_ast_parse(&ctx, ns_str_cstr((i8 *)source), ns_str_cstr("<scope_effect_test>"));
    ns_expect(!ns_return_is_error(parsed), "scope effect source parses.");
    ns_return_ptr built = ns_ssa_build_with_runtime_paths_options(&ctx, ns_str_null, ns_str_null, ns_str_null, false);
    ns_expect(!ns_return_is_error(built), "scope effect source lowers.");
    if (ns_return_is_error(built)) return;
    ns_ssa_module *m = built.r;
    for (i32 i = 0; i < (i32)ns_array_length(m->fns); ++i) {
        ns_ssa_fn *fn = &m->fns[i];
        ns_bool has_scope = false;
        for (i32 j = 0; j < (i32)ns_array_length(fn->insts); ++j)
            if (fn->insts[j].op == NS_SSA_OP_SCOPE_ENTER) has_scope = true;
        if (ns_str_equals_STR(fn->name, "chain")) {
            ns_expect(!has_scope, "a scalar helper chain needs no heap scope.");
        }
        if (ns_str_equals_STR(fn->name, "allocating")) {
            ns_expect(has_scope, "a caller of an allocating function keeps its heap scope.");
        }
    }
    ns_ssa_module_free(m);
}

/* A native `str` parameter receives a C copy, so building a label every frame
 * and handing it to a library must not pin it (and the frame below it). A
 * string stored into a container is still published and keeps its pin. */
static void test_native_str_args_unpinned(void) {
    const char *source =
        "use os\n"
        "fn measure(name: str) i64 { let text = \"n=\" + name\n return os_file_size(text) }\n"
        "fn keep(name: str) [str] { let a = [str](1)\n a[0] = \"x\" + name\n return a }\n"
        "fn main() i32 { let k = keep(\"a\")\n return measure(\"b\") as i32 }\n";
    ns_ast_ctx ctx = {0};
    ns_return_bool parsed = ns_ast_parse(&ctx, ns_str_cstr((i8 *)source), ns_str_cstr("<native_str_pin_test>"));
    ns_expect(!ns_return_is_error(parsed), "native str argument source parses.");
    ns_str lib = ns_str_cstr("lib");
    ns_return_ptr built = ns_ssa_build_with_runtime_paths_options(&ctx, lib, lib, ns_str_null, false);
    ns_expect(!ns_return_is_error(built), "native str argument source lowers.");
    if (ns_return_is_error(built)) return;
    ns_ssa_module *m = built.r;
    ns_bool measure_seen = false, measure_pins = false, keep_pins = false;
    for (i32 i = 0; i < (i32)ns_array_length(m->fns); ++i) {
        ns_ssa_fn *fn = &m->fns[i];
        ns_bool pins_str = false;
        for (i32 j = 0; j < (i32)ns_array_length(fn->insts); ++j) {
            ns_ssa_inst *inst = &fn->insts[j];
            if (inst->op == NS_SSA_OP_PIN && (inst->target0 == 1 || inst->target0 == 3)) pins_str = true;
        }
        if (ns_str_equals_STR(fn->name, "measure")) {
            measure_seen = true;
            measure_pins = pins_str;
        }
        if (ns_str_equals_STR(fn->name, "keep")) {
            for (i32 j = 0; j < (i32)ns_array_length(fn->insts); ++j)
                if (fn->insts[j].op == NS_SSA_OP_PIN) keep_pins = true;
        }
    }
    ns_expect(measure_seen && !measure_pins, "a str handed to a native str parameter is not pinned.");
    ns_expect(keep_pins, "a str stored into an array is still pinned.");
    ns_ssa_module_free(m);
}

/* A by-value flat struct passed to a native library function (e.g. ui_color_rgba
 * to ui_flush) is never retained past the call, so it must not be pinned. */
static void test_native_struct_value_args_unpinned(void) {
    const char *source =
        "use ui\n"
        "fn draw(r: ref ui_renderer) {\n"
        "    ui_flush(r, ui_color_rgba { r: 0.0, g: 0.0, b: 0.0, a: 1.0 })\n"
        "}\n"
        "fn main() i32 { return 0 }\n";
    ns_ast_ctx ctx = {0};
    ns_return_bool parsed = ns_ast_parse(&ctx, ns_str_cstr((i8 *)source), ns_str_cstr("<native_struct_pin_test>"));
    ns_expect(!ns_return_is_error(parsed), "native struct value argument source parses.");
    ns_str lib = ns_str_cstr("lib");
    ns_return_ptr built = ns_ssa_build_with_runtime_paths_options(&ctx, lib, lib, ns_str_null, false);
    ns_expect(!ns_return_is_error(built), "native struct value argument source lowers.");
    if (ns_return_is_error(built)) return;
    ns_ssa_module *m = built.r;
    ns_bool draw_seen = false, pinned_struct = false;
    for (i32 i = 0; i < (i32)ns_array_length(m->fns); ++i) {
        ns_ssa_fn *fn = &m->fns[i];
        if (!ns_str_equals_STR(fn->name, "draw")) continue;
        draw_seen = true;
        for (i32 j = 0; j < (i32)ns_array_length(fn->insts); ++j) {
            ns_ssa_inst *inst = &fn->insts[j];
            if (inst->op == NS_SSA_OP_PIN && (inst->target0 == 0 || inst->target0 == 3)) pinned_struct = true;
        }
    }
    ns_expect(draw_seen && !pinned_struct, "a flat by-value struct handed to a native library is not pinned.");
    ns_ssa_module_free(m);
}

static void test_scratch_persist_promotion(void) {
    ns_rt_reset();
    int64_t mark = ns_rt_scope_enter();
    int64_t scratch = ns_rt_alloc(32);
    int64_t local = ns_rt_from_bytes("hello-persist", 13);
    int64_t promoted = ns_rt_promote_str(local);
    ns_expect(promoted != local, "promoting a scratch string copies it into Tier 2.");
    ns_expect(ns_rt_promote_str(promoted) == promoted, "re-promoting a persistent string is an O(1) no-op.");
    ns_rt_scope_leave(mark, 0, 0);
    ns_expect(ns_rt_alloc(32) == scratch, "promoting a string leaves the caller's scratch slab fully reclaimable.");
    int64_t expected = ns_rt_from_bytes("hello-persist", 13);
    ns_expect(ns_rt_strcmp(promoted, expected) == 0, "promoted string remains intact after scratch rewind.");
    ns_rt_reset();

    const char *source =
        "let g_arr = [i32](0)\n"
        "let g_dict = [str: i32](8)\n"
        "let g_str = \"\"\n"
        "fn setup(n: i32) {\n"
        "    let a = [i32](4)\n"
        "    a[0] = n\n"
        "    g_arr = a\n"
        "    let d = [str: i32](8)\n"
        "    let tmp_set = set[str](8)\n"
        "    insert(tmp_set, \"local\")\n"
        "    d[\"k\"] = tmp_set.len\n"
        "    g_dict = d\n"
        "    g_str = \"hi\" + \"!\"\n"
        "}\n"
        "fn main() i32 { setup(1)\n return g_arr[0] }\n";
    ns_ast_ctx ctx = {0};
    ns_return_bool parsed = ns_ast_parse(&ctx, ns_str_cstr((i8 *)source), ns_str_cstr("<two_tier_ssa_test>"));
    ns_expect(!ns_return_is_error(parsed), "two-tier escape test source parses.");
    ns_return_ptr built = ns_ssa_build_with_runtime_paths_options(&ctx, ns_str_null, ns_str_null, ns_str_null, false);
    ns_expect(!ns_return_is_error(built), "two-tier escape test source lowers.");
    if (!ns_return_is_error(built)) {
        ns_ssa_module *m = built.r;
        ns_bool setup_seen = false, arr_persist = false, dict_persist = false, local_set_scratch = false;
        ns_bool str_promoted = false, any_pin_all = false;
        for (i32 i = 0; i < (i32)ns_array_length(m->fns); ++i) {
            ns_ssa_fn *fn = &m->fns[i];
            if (!ns_str_equals_STR(fn->name, "setup")) continue;
            setup_seen = true;
            for (i32 j = 0; j < (i32)ns_array_length(fn->insts); ++j) {
                ns_ssa_inst *inst = &fn->insts[j];
                if (inst->op == NS_SSA_OP_ARRAY_NEW && inst->target1 == 1) arr_persist = true;
                if (inst->op == NS_SSA_OP_CALL && ns_str_equals_STR(inst->name, "ns_rt_map_new_persist")) dict_persist = true;
                if (inst->op == NS_SSA_OP_CALL && ns_str_equals_STR(inst->name, "ns_rt_map_new")) local_set_scratch = true;
                if (inst->op == NS_SSA_OP_PIN && inst->dst >= 0 && inst->target0 == 1) str_promoted = true;
                if (inst->op == NS_SSA_OP_PIN && inst->dst < 0 && inst->target0 == 3) any_pin_all = true;
            }
        }
        ns_expect(setup_seen && arr_persist, "unconditionally escaping array is allocated directly in Tier 2.");
        ns_expect(dict_persist && local_set_scratch, "escaping dict uses ns_rt_map_new_persist while local set stays scratch.");
        ns_expect(str_promoted && !any_pin_all, "escaping str uses value-returning promotion with no pin_all.");
        ns_ssa_module_free(m);
    }
}

int main(void) {
    test_native_pins();
    test_nested_slab_return();
    test_owned_after_publish(0);
    test_owned_after_publish(2 * 1024 * 1024);
    test_scratch_persist_promotion();
    test_allocation_free_scopes();
    test_native_str_args_unpinned();
    test_native_struct_value_args_unpinned();
    const char *source =
        "use std\n"
        "lit folded = 6 * 7\n"
        "lit unused = 99\n"
        "enum byte_code: u8 { zero = 0, one, }\n"
        "enum wide_mask: u64 { none = 0, all = 18446744073709551615, }\n"
        "fn byte_value() u8 { return byte_code.one }\n"
        "fn wide_value() u64 { return wide_mask.all }\n"
        "fn widths() i32 {\n"
        "    if 1b == 1b && 255ub == 255ub && 123s == 123s && 456us == 456us && 789u == 789u { return 1 }\n"
        "    return 0\n"
        "}\n"
        "fn signed_math() i64 { return (-100000l) / 3l }\n"
        "fn half(x: f64) f64 { return x / 2.0d }\n"
        "fn float_value() f64 { return half(5.0d) + 0.25d }\n"
        "fn portable_sin() f64 { return sin(0.0d) }\n"
        "fn folded_value() i32 { return folded }\n"
        "fn main() i32 {\n"
        "    let byte_restored = byte_value() as byte_code\n"
        "    let wide_restored = wide_value() as wide_mask\n"
        "    if byte_restored == byte_code.one && wide_restored == wide_mask.all { return 0 }\n"
        "    return 1\n"
        "}\n";

    ns_ast_ctx ctx = {0};
    ns_return_bool parsed = ns_ast_parse(&ctx, ns_str_cstr((i8 *)source), ns_str_cstr("<ns_ssa_enum_test>"));
    ns_expect(!ns_return_is_error(parsed) && parsed.r, "enum backend source parses.");

    ns_return_ptr built = ns_ssa_build(&ctx);
    ns_expect(!ns_return_is_error(built), "enum backend source lowers to SSA.");
    if (ns_return_is_error(built)) return 1;

    ns_ssa_module *module = built.r;
    ns_bool byte_constant = false;
    ns_bool wide_constant = false;
    ns_bool byte_cast = false;
    ns_bool wide_cast = false;
    ns_bool folded_lit = false;
    ns_bool unused_lit = false;
    for (i32 fi = 0, fl = (i32)ns_array_length(module->fns); fi < fl; ++fi) {
        ns_ssa_fn *fn = &module->fns[fi];
        for (i32 ii = 0, il = (i32)ns_array_length(fn->insts); ii < il; ++ii) {
            ns_ssa_inst *inst = &fn->insts[ii];
            if (inst->op == NS_SSA_OP_CONST && ns_type_is(inst->type, NS_TYPE_U8) &&
                ns_str_equals(inst->name, ns_str_cstr("1"))) byte_constant = true;
            if (inst->op == NS_SSA_OP_CONST && ns_type_is(inst->type, NS_TYPE_U64) &&
                ns_str_equals(inst->name, ns_str_cstr("18446744073709551615"))) wide_constant = true;
            if (inst->op == NS_SSA_OP_CAST && ns_type_is(inst->type, NS_TYPE_U8)) byte_cast = true;
            if (inst->op == NS_SSA_OP_CAST && ns_type_is(inst->type, NS_TYPE_U64)) wide_cast = true;
            if (inst->op == NS_SSA_OP_CONST && ns_type_is(inst->type, NS_TYPE_I32) &&
                ns_str_equals(inst->name, ns_str_cstr("42"))) folded_lit = true;
            if (inst->op == NS_SSA_OP_CONST && ns_type_is(inst->type, NS_TYPE_I32) &&
                ns_str_equals(inst->name, ns_str_cstr("99"))) unused_lit = true;
        }
    }
    ns_expect(byte_constant && wide_constant, "enum members lower to exact u8 and u64 SSA constants.");
    ns_expect(byte_cast && wide_cast, "integer-to-enum casts lower to their underlying SSA types.");
    ns_expect(folded_lit, "a global lit constant expression is folded into an SSA constant.");
    ns_expect(!unused_lit, "an unused global lit does not add an SSA constant to every function.");

    ns_str output = ns_str_cstr("/tmp/ns_ssa_enum_test.wasm");
    ns_return_bool emitted = ns_wasm_emit(module, output);
    ns_expect(!ns_return_is_error(emitted) && emitted.r, "enum SSA emits a WebAssembly module.");
    ns_str wasm = ns_os_read_file(output);
    ns_expect(wasm.len >= 8 && wasm.data[0] == 0 && wasm.data[1] == 'a' && wasm.data[2] == 's' && wasm.data[3] == 'm',
              "emitted enum WebAssembly has the expected module header.");
    int node_status = system("node -e \"const fs=require('fs');const b=fs.readFileSync('/tmp/ns_ssa_enum_test.wasm');"
                             "if(!WebAssembly.validate(b))process.exit(1);const m=new WebAssembly.Module(b);"
                             "const i=new WebAssembly.Instance(m,{std:{sin:Math.sin}});i.exports.__ns_init();"
                             "if(i.exports.main()!==0)process.exit(2);const before=i.exports.memory.buffer.byteLength;"
                             "if(i.exports.widths()!==1||i.exports.signed_math()!==-33333n||i.exports.float_value()!==2.75||i.exports.portable_sin()!==0)process.exit(3);"
                             "i.exports.__ns_alloc(before+64);if(i.exports.memory.buffer.byteLength<=before)process.exit(4);\"");
    ns_expect(node_status == 0, "emitted WebAssembly validates, instantiates, executes, and grows memory in Node.");
    ns_str_free(wasm);
    remove(output.data);
    ns_ssa_module_free(module);

    const char *shader_source =
        "use shader\n"
        "fn cs_fill() void { let x = shader_global_id_x() }\n"
        "fn main() {}\n";
    ns_ast_ctx shader_ctx = {0};
    parsed = ns_ast_parse(&shader_ctx, ns_str_cstr((i8 *)shader_source), ns_str_cstr("<ns_ssa_shader_test>"));
    ns_expect(!ns_return_is_error(parsed) && parsed.r, "shader metadata source parses.");
    built = ns_ssa_build(&shader_ctx);
    ns_expect(!ns_return_is_error(built), "default SSA lowering embeds Wasm shader metadata.");
    if (!ns_return_is_error(built)) {
        module = built.r;
        ns_expect(ns_array_length(module->shaders) == 1, "default SSA contains the compute shader WGSL.");
        ns_ssa_module_free(module);
    }

    ns_ast_ctx native_ctx = {0};
    parsed = ns_ast_parse(&native_ctx, ns_str_cstr((i8 *)shader_source), ns_str_cstr("<ns_ssa_native_shader_test>"));
    built = ns_ssa_build_with_runtime_paths_options(&native_ctx, ns_str_null, ns_str_null, ns_str_null, false);
    ns_expect(!ns_return_is_error(built), "native SSA lowering skips Wasm shader metadata.");
    if (!ns_return_is_error(built)) {
        module = built.r;
        ns_expect(ns_array_length(module->shaders) == 0, "native SSA contains no unused WGSL shader payload.");
        ns_ssa_module_free(module);
    }

    const char *shadow_source =
        "fn shadow_check(limit: i32, skip: i32, outer: i32) i32 {\n"
        "    let total = 0\n"
        "    for r in 0 to limit { total += r }\n"
        "    let x = outer\n"
        "    for id in 0 to limit {\n"
        "        if id == skip { continue }\n"
        "        let r = 0.5\n"
        "        let x = 1.5\n"
        "        if r > 0.0 && x > 1.0 { total += id }\n"
        "    }\n"
        "    return total + x\n"
        "}\n"
        "fn main() i32 { return shadow_check(4, 1, 10) }\n";
    ns_ast_ctx shadow_ctx = {0};
    parsed = ns_ast_parse(&shadow_ctx, ns_str_cstr((i8 *)shadow_source), ns_str_cstr("<ns_ssa_shadow_test>"));
    ns_expect(!ns_return_is_error(parsed) && parsed.r, "lexical shadow source parses.");
    built = ns_ssa_build(&shadow_ctx);
    ns_expect(!ns_return_is_error(built), "lexical shadow source lowers to SSA.");
    if (!ns_return_is_error(built)) {
        module = built.r;
        ns_str shadow_out = ns_str_cstr("/tmp/ns_ssa_shadow_test.wasm");
        ns_return_bool shadow_emitted = ns_wasm_emit(module, shadow_out);
        ns_expect(!ns_return_is_error(shadow_emitted) && shadow_emitted.r, "lexical shadow SSA emits Wasm.");
        int shadow_status = system(
            "node -e \"const fs=require('fs');const b=fs.readFileSync('/tmp/ns_ssa_shadow_test.wasm');"
            "if(!WebAssembly.validate(b))process.exit(1);const m=new WebAssembly.Module(b);"
            "const i=new WebAssembly.Instance(m,{});i.exports.__ns_init();"
            "if(i.exports.main()!==21)process.exit(2);"
            "for(let n=0;n<=8;n++)for(let skip=-1;skip<=n;skip++)for(const outer of [-10,0,10]){"
            "const expected=outer+n*(n-1)-(skip>=0&&skip<n?skip:0);"
            "const actual=i.exports.shadow_check(n,skip,outer);"
            "if(actual!==expected){console.error({n,skip,outer,expected,actual});process.exit(3);}}\"");
        ns_expect(shadow_status == 0, "lexical shadow Wasm validates and executes with outer bindings preserved.");
        remove(shadow_out.data);
        ns_ssa_module_free(module);
    }

    const char *fp4_source =
        "use std\n"
        "use shader\n"
        "type cell = fp4 | f32\n"
        "fn encode_decode(x: f32) f32 {\n"
        "    let w = x as fp4\n"
        "    return w as f32\n"
        "}\n"
        "fn fmt_fp4(w: fp4) str {\n"
        "    return `{w}`\n"
        "}\n"
        "fn read_buf() f32 {\n"
        "    return shader_buffer_fp4(0, 0)\n"
        "}\n"
        "fn wrap_fp4(w: fp4) cell {\n"
        "    return w\n"
        "}\n"
        "fn main() i32 { return 0 }\n";
    ns_ast_ctx fp4_ctx = {0};
    parsed = ns_ast_parse(&fp4_ctx, ns_str_cstr((i8 *)fp4_source), ns_str_cstr("<ns_ssa_fp4_test>"));
    ns_expect(!ns_return_is_error(parsed) && parsed.r, "fp4 SSA test source parses.");
    built = ns_ssa_build_with_runtime_paths_options(&fp4_ctx, ns_str_cstr("lib"), ns_str_cstr("lib"), ns_str_null, false);
    ns_expect(!ns_return_is_error(built), "fp4 SSA test source lowers natively.");
    if (!ns_return_is_error(built)) {
        module = built.r;
        ns_bool saw_encode = false, saw_decode = false, saw_fmt_decode = false, saw_fmtf = false;
        ns_bool saw_buf_fp4 = false, saw_union_tag = false;
        for (i32 i = 0; i < (i32)ns_array_length(module->fns); ++i) {
            ns_ssa_fn *fn = &module->fns[i];
            if (ns_str_equals_STR(fn->name, "encode_decode")) {
                for (i32 j = 0; j < (i32)ns_array_length(fn->insts); ++j) {
                    ns_ssa_inst *inst = &fn->insts[j];
                    if (inst->op == NS_SSA_OP_CALL && ns_str_equals_STR(inst->name, "ns_rt_fp4_encode")) saw_encode = true;
                    if (inst->op == NS_SSA_OP_CALL && ns_str_equals_STR(inst->name, "ns_rt_fp4_decode")) saw_decode = true;
                }
            } else if (ns_str_equals_STR(fn->name, "fmt_fp4")) {
                for (i32 j = 0; j < (i32)ns_array_length(fn->insts); ++j) {
                    ns_ssa_inst *inst = &fn->insts[j];
                    if (inst->op == NS_SSA_OP_CALL && ns_str_equals_STR(inst->name, "ns_rt_fp4_decode")) saw_fmt_decode = true;
                    if (inst->op == NS_SSA_OP_CALL && ns_str_equals_STR(inst->name, "ns_rt_fmtf")) saw_fmtf = true;
                }
            } else if (ns_str_equals_STR(fn->name, "read_buf")) {
                for (i32 j = 0; j < (i32)ns_array_length(fn->insts); ++j) {
                    ns_ssa_inst *inst = &fn->insts[j];
                    if (inst->op == NS_SSA_OP_CALL && ns_str_equals_STR(inst->name, "ns_rt_shader_buffer_fp4")) saw_buf_fp4 = true;
                }
            } else if (ns_str_equals_STR(fn->name, "wrap_fp4")) {
                for (i32 j = 0; j < (i32)ns_array_length(fn->insts); ++j) {
                    ns_ssa_inst *inst = &fn->insts[j];
                    if (inst->op == NS_SSA_OP_CONST && ns_str_equals_STR(inst->name, "28")) {
                        saw_union_tag = true;
                    }
                }
            }
        }
        ns_expect(saw_encode && saw_decode, "fp4 casts lower to ns_rt_fp4_encode and ns_rt_fp4_decode.");
        ns_expect(saw_fmt_decode && saw_fmtf, "fp4 format strings widen via ns_rt_fp4_decode before ns_rt_fmtf.");
        ns_expect(saw_buf_fp4, "shader_buffer_fp4 lowers to ns_rt_shader_buffer_fp4.");
        ns_expect(saw_union_tag, "fp4 union wrapping emits type tag 28.");
        ns_ssa_module_free(module);
    }
    return 0;
}
