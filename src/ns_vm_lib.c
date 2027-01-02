#include "ns_vm.h"
#include "ns_fmt.h"
#include "ns_os.h"
#include "ns_profile.h"
#include "ns_file.h"

#ifndef NS_XCLIB
#include "ns_dl.h"
#ifdef _WIN32
    #include "ns_win_ffi.h"
#elif !defined(NS_DARWIN)
    #include <ffi.h>
#else
    #include <ffi/ffi.h>
#endif
#endif // NS_XCLIB

#ifdef NS_DEBUG
    #define NS_LIB_PATH "bin"
    #define NS_REF_PATH "lib"
#else
    #define NS_LIB_PATH "ns/lib"
    #define NS_REF_PATH "ns/ref"
#endif // NS_DEBUG

#ifndef NS_XCLIB
#define NS_MAX_FFI_ARGS 32
#define NS_MAX_FFI_STACK 256

#ifndef _WIN32
typedef struct ffi_ctx {
    ffi_type type_refs[NS_MAX_FFI_ARGS];
    ffi_type *types[NS_MAX_FFI_ARGS];
    void *value_refs[NS_MAX_FFI_ARGS];
    void *values[NS_MAX_FFI_ARGS];

    i8 stack[NS_MAX_FFI_STACK];
    u64 stack_offset;
} ffi_ctx;

// One prepared cif per ref fn symbol. The ffi_type storage is owned here and
// stays put for the life of the symbol.
typedef struct ns_ffi_signature {
    ffi_cif cif;
    ffi_type ret;
    ffi_type *arg_storage;
    ffi_type **arg_ptrs;
    i32 arg_count;
} ns_ffi_signature;

// A blocking FFI call may hand the VM lock to another task, which can enter
// FFI on a different worker thread. Keep argument staging private per thread.
static ns_thread_local ffi_ctx _ffi_ctx = {0};
#endif // !_WIN32
#endif // NS_XCLIB

ns_return_bool ns_vm_call_std(ns_vm *vm) {
    ns_call *call = &vm->call_stack[ns_array_length(vm->call_stack) - 1];
    if (ns_str_equals_STR(call->callee->name, "print")) {
        ns_value arg = vm->symbol_stack[call->arg_offset].val;
        // Resolve through ns_eval_str so both immediate (str_list index in .o)
        // and stack-resident strings (index stored in a stack slot, e.g. the
        // result of string concatenation) are handled correctly. The value is
        // already a runtime string: interpolating its braces again would
        // evaluate data (for example printed JSON) as source.
        ns_str s = ns_eval_str(vm, arg);
        if (s.len > 0 && s.data != ns_null) ns_str_printf(s);
        fflush(stdout);
        call->ret = ns_nil;
    } else if (ns_str_equals_STR(call->callee->name, "open")) {
        ns_str path = ns_eval_str(vm, vm->symbol_stack[call->arg_offset].val);
        ns_str mode = ns_eval_str(vm, vm->symbol_stack[call->arg_offset + 1].val);
        u64 fd = (u64)ns_os_fopen(path.data, mode.data);
        call->ret = (ns_value){.t = ns_type_u64, .u64 = fd};
    } else if (ns_str_equals_STR(call->callee->name, "write")) {
        // String values carry decoded escape bytes already (literals decode
        // at materialization); write them out verbatim.
        ns_value fd = vm->symbol_stack[call->arg_offset].val;
        ns_value data = vm->symbol_stack[call->arg_offset + 1].val;
        ns_str s = ns_eval_str(vm, data);
        FILE *f = (FILE*)ns_eval_number_u64(vm, fd);
        i32 len = f && s.len > 0 ? (i32)fwrite(s.data, (szt)s.len, 1, f) : 0;
        call->ret = (ns_value){.t = ns_type_u64, .u64 = (u64)len};
    } else if (ns_str_equals_STR(call->callee->name, "read")) {
        ns_value fd = vm->symbol_stack[call->arg_offset].val;
        FILE *f = (FILE*)ns_eval_number_u64(vm, fd);
        ns_str ret = {.data = ns_null, .len = 0, .dynamic = true};
        i32 requested = -1;
        if (f) {
            long pos = ftell(f);
            if (pos >= 0 && fseek(f, 0, SEEK_END) == 0) {
                long end = ftell(f);
                if (end >= pos && fseek(f, pos, SEEK_SET) == 0) requested = (i32)(end - pos);
            } else if (pos >= 0) {
                fseek(f, pos, SEEK_SET);
            }
        }
        if (requested >= 0) {
            ns_array_set_length(ret.data, requested);
            szt n = f && requested > 0 ? fread(ret.data, 1, (szt)requested, f) : 0;
            ns_array_set_length(ret.data, n);
        } else {
            char chunk[4096];
            while (f) {
                szt n = fread(chunk, 1, sizeof(chunk), f);
                if (n == 0) break;
                for (szt j = 0; j < n; ++j) ns_array_push(ret.data, chunk[j]);
            }
        }
        ret.len = (i32)ns_array_length(ret.data);
        call->ret = (ns_value){.t = ns_type_str, .o = ns_vm_push_string(vm, ret)};
        ns_array_free(ret.data);
    } else if (ns_str_equals_STR(call->callee->name, "close")) {
        ns_value fd = vm->symbol_stack[call->arg_offset].val;
        FILE *f = (FILE*)ns_eval_number_u64(vm, fd);
        if (f) fclose(f);
        call->ret = ns_nil;
    } else if (ns_str_equals_STR(call->callee->name, "sqrt")) {
        call->ret = (ns_value){.t = ns_type_f64, .f64 = sqrt(ns_eval_number_f64(vm, vm->symbol_stack[call->arg_offset].val))};
    } else if (ns_str_equals_STR(call->callee->name, "sin")) {
        call->ret = (ns_value){.t = ns_type_f64, .f64 = sin(ns_eval_number_f64(vm, vm->symbol_stack[call->arg_offset].val))};
    } else if (ns_str_equals_STR(call->callee->name, "cos")) {
        call->ret = (ns_value){.t = ns_type_f64, .f64 = cos(ns_eval_number_f64(vm, vm->symbol_stack[call->arg_offset].val))};
    } else if (ns_str_equals_STR(call->callee->name, "tan")) {
        call->ret = (ns_value){.t = ns_type_f64, .f64 = tan(ns_eval_number_f64(vm, vm->symbol_stack[call->arg_offset].val))};
    } else if (ns_str_equals_STR(call->callee->name, "asin")) {
        call->ret = (ns_value){.t = ns_type_f64, .f64 = asin(ns_eval_number_f64(vm, vm->symbol_stack[call->arg_offset].val))};
    } else if (ns_str_equals_STR(call->callee->name, "acos")) {
        call->ret = (ns_value){.t = ns_type_f64, .f64 = acos(ns_eval_number_f64(vm, vm->symbol_stack[call->arg_offset].val))};
    } else if (ns_str_equals_STR(call->callee->name, "atan2")) {
        f64 y = ns_eval_number_f64(vm, vm->symbol_stack[call->arg_offset].val);
        f64 x = ns_eval_number_f64(vm, vm->symbol_stack[call->arg_offset + 1].val);
        call->ret = (ns_value){.t = ns_type_f64, .f64 = atan2(y, x)};
    } else if (ns_str_equals_STR(call->callee->name, "floor")) {
        call->ret = (ns_value){.t = ns_type_f64, .f64 = floor(ns_eval_number_f64(vm, vm->symbol_stack[call->arg_offset].val))};
    } else if (ns_str_equals_STR(call->callee->name, "ceil")) {
        call->ret = (ns_value){.t = ns_type_f64, .f64 = ceil(ns_eval_number_f64(vm, vm->symbol_stack[call->arg_offset].val))};
    } else if (ns_str_equals_STR(call->callee->name, "fp4_bits") ||
               ns_str_equals_STR(call->callee->name, "fp4_from_bits")) {
        u8 bits = ns_eval_number_u8(vm, vm->symbol_stack[call->arg_offset].val);
        ns_type type = ns_str_equals_STR(call->callee->name, "fp4_bits") ? ns_type_u8 : ns_type_fp4;
        call->ret = (ns_value){.t = type, .u8 = bits & 15};
    } else if (ns_str_equals_STR(call->callee->name, "f32_bits")) {
        f32 value = ns_eval_number_f32(vm, vm->symbol_stack[call->arg_offset].val);
        u32 bits;
        memcpy(&bits, &value, sizeof(bits));
        call->ret = (ns_value){.t = ns_type_u32, .u32 = bits};
    } else if (ns_str_equals_STR(call->callee->name, "f32_from_bits")) {
        u32 bits = ns_eval_number_u32(vm, vm->symbol_stack[call->arg_offset].val);
        f32 value;
        memcpy(&value, &bits, sizeof(value));
        call->ret = (ns_value){.t = ns_type_f32, .f32 = value};
    } else if (ns_str_equals_STR(call->callee->name, "exp")) {
        call->ret = (ns_value){.t = ns_type_f64, .f64 = exp(ns_eval_number_f64(vm, vm->symbol_stack[call->arg_offset].val))};
    } else if (ns_str_equals_STR(call->callee->name, "exp2")) {
        call->ret = (ns_value){.t = ns_type_f64, .f64 = exp2(ns_eval_number_f64(vm, vm->symbol_stack[call->arg_offset].val))};
    } else if (ns_str_equals_STR(call->callee->name, "log2")) {
        call->ret = (ns_value){.t = ns_type_f64, .f64 = log2(ns_eval_number_f64(vm, vm->symbol_stack[call->arg_offset].val))};
    } else if (ns_str_equals_STR(call->callee->name, "pow")) {
        f64 x = ns_eval_number_f64(vm, vm->symbol_stack[call->arg_offset].val);
        f64 y = ns_eval_number_f64(vm, vm->symbol_stack[call->arg_offset + 1].val);
        call->ret = (ns_value){.t = ns_type_f64, .f64 = pow(x, y)};
    } else if (ns_str_equals_STR(call->callee->name, "ftos")) {
        static char number[64];
        f64 x = ns_eval_number_f64(vm, vm->symbol_stack[call->arg_offset].val);
        snprintf(number, sizeof(number), "%.9g", x);
        call->ret = (ns_value){.t = ns_type_str, .o = ns_vm_push_string(vm, ns_str_cstr(number))};
    } else if (ns_str_equals_STR(call->callee->name, "stof")) {
        ns_str s = ns_eval_str(vm, vm->symbol_stack[call->arg_offset].val);
        call->ret = (ns_value){.t = ns_type_f64, .f64 = strtod(s.data, ns_null)};
    } else if (ns_str_equals_STR(call->callee->name, "substr")) {
        // substr(s, start, len) -> str : a copy of the [start, start+len) slice,
        // clamped to the bounds of s. Lets ns code turn a source span into text.
        ns_str s = ns_eval_str(vm, vm->symbol_stack[call->arg_offset].val);
        i32 start = ns_eval_number_i32(vm, vm->symbol_stack[call->arg_offset + 1].val);
        i32 len = ns_eval_number_i32(vm, vm->symbol_stack[call->arg_offset + 2].val);
        if (start < 0) start = 0;
        if (start > s.len) start = s.len;
        if (len < 0) len = 0;
        if (start + len > s.len) len = s.len - start;
        ns_str sub = ns_str_range(s.data + start, len);
        call->ret = (ns_value){.t = ns_type_str, .o = ns_vm_push_string(vm, sub)};
    } else if (ns_str_equals_STR(call->callee->name, "unescape")) {
        // unescape(s) -> str : resolve backslash escapes (\n, \t, ...) into the
        // bytes they denote. String literals keep their raw spelling until this
        // is applied, so this lets ns code build strings with real control chars.
        ns_str s = ns_eval_str(vm, vm->symbol_stack[call->arg_offset].val);
        ns_str u = ns_str_unescape(s);
        call->ret = (ns_value){.t = ns_type_str, .o = ns_vm_push_string(vm, u)};
        ns_str_free(u);
    } else if (ns_str_equals_STR(call->callee->name, "utf8_len")) {
        // utf8_len(s) -> i32 : number of utf8 codepoints in s. str data is
        // utf8-encoded by default, so this is the user-visible character
        // count, while the byte count stays the storage-level length.
        ns_str s = ns_eval_str(vm, vm->symbol_stack[call->arg_offset].val);
        call->ret = (ns_value){.t = ns_type_i32, .i32 = ns_str_utf8_len(s)};
    } else {
        return ns_return_error(bool, ns_code_loc_nil, NS_ERR_EVAL, "unknown std fn.");
    }
    return ns_return_ok(bool, true);
}

ns_lib* ns_lib_find(ns_vm *vm, ns_str lib) {
    for (i32 i = 0, l = ns_array_length(vm->libs); i < l; i++) {
        if (ns_str_equals(vm->libs[i].name, lib)) return &vm->libs[i];
    }
    return ns_null;
}

void ns_vm_set_ref_path(ns_vm *vm, ns_str ref_path) {
    vm->ref_path = ref_path;
}

void ns_vm_set_lib_path(ns_vm *vm, ns_str lib_path) {
    vm->lib_path = lib_path;
}

void ns_vm_set_lib_fallback_path(ns_vm *vm, ns_str lib_path) {
    vm->lib_fallback_path = lib_path;
}

ns_lib* ns_lib_import(ns_vm *vm, ns_str lib_name) {
    // The module's AST outlives this call: fn symbols keep node indices plus
    // a pointer to this context (ns_fn_symbol.ctx), so it must stay alive for
    // the VM's lifetime.
    ns_ast_ctx *ctx = (ns_ast_ctx *)ns_malloc(sizeof(ns_ast_ctx));
    memset(ctx, 0, sizeof(ns_ast_ctx));
#ifdef NS_DEBUG
    ns_str ref_path = vm->ref_path.data ? vm->ref_path : ns_str_cstr(NS_REF_PATH);
#else
    ns_str home = ns_path_home();
    ns_str ref_path = vm->ref_path.data
        ? vm->ref_path
        : ns_path_join(home, ns_str_cstr(NS_REF_PATH));
#endif

    ns_lib *lib = ns_lib_find(vm, lib_name);
    if (lib) return lib;

    ns_lib pending = { .name = lib_name, .path = ns_str_null, .lib = ns_null, .ctx = ctx };
    ns_array_push(vm->libs, pending);
    i32 lib_index = (i32)ns_array_length(vm->libs) - 1;

    ns_str path = ns_path_join(ref_path, ns_str_concat(lib_name, ns_str_cstr(".ns")));
    ns_str source = ns_os_read_file(path);
    if (source.data == ns_null || source.len == 0) {
        ns_exit(1, "ns", "cannot read module `%.*s` (%.*s).\n",
                lib_name.len, lib_name.data, path.len, path.data);
    }
    ns_return_bool parsed = ns_ast_parse(ctx, source, path);
    if (ns_return_is_error(parsed)) ns_return_assert(parsed);

    // the task module's declarations reference the `task` type; register it
    // before parsing the module source
    if (ns_str_equals(lib_name, ns_str_cstr("task"))) ns_task_register_module(vm);

    ns_str prev = vm->lib;
    vm->lib = lib_name;
    vm->symbol_gen++; // lib-preferred lookup order changed; drop cached resolutions

    ns_return_bool ret = ns_vm_parse(vm, ctx);
    ns_return_assert(ret);
    ns_return_value init_ret = ns_eval_module_globals(vm, ctx);
    ns_return_assert(init_ret);
    vm->lib = prev;
    vm->symbol_gen++;

    // These modules are VM-internal (interpreted ns, no dylib).
    if (ns_str_equals(lib_name, ns_str_cstr("std")) || ns_str_equals(lib_name, ns_str_cstr("simd")) ||
        ns_str_equals(lib_name, ns_str_cstr("shader")) || ns_str_equals(lib_name, ns_str_cstr("task"))) {
        vm->libs[lib_index].path = ns_str_null;
        vm->libs[lib_index].lib = ns_null;
        return &vm->libs[lib_index];
    } else {
#ifndef NS_XCLIB
#ifdef NS_DEBUG
        ns_str lib_path = vm->lib_path.data ? vm->lib_path : ns_str_cstr(NS_LIB_PATH);
#else
        ns_str lib_path = vm->lib_path.data
            ? vm->lib_path
            : ns_path_join(home, ns_str_cstr(NS_LIB_PATH));
#endif // NS_DEBUG
        ns_str lib_link_path = ns_path_join(lib_path, ns_str_concat(lib_name, ns_lib_ext));
        ns_dl_clear_error();
        void* lib_ptr = ns_dl_open(lib_link_path.data);
        if (lib_ptr == ns_null && vm->lib_fallback_path.data) {
            lib_link_path = ns_path_join(vm->lib_fallback_path,
                                         ns_str_concat(lib_name, ns_lib_ext));
            ns_dl_clear_error();
            lib_ptr = ns_dl_open(lib_link_path.data);
        }
        vm->libs[lib_index].path = lib_link_path;
        vm->libs[lib_index].lib = lib_ptr;
        return &vm->libs[lib_index];
#else
        // XCFramework build: no dynamic library loading
        vm->libs[lib_index].path = ns_str_null;
        vm->libs[lib_index].lib = ns_null;
        return &vm->libs[lib_index];
#endif // NS_XCLIB
    }
}

#ifndef NS_XCLIB
#ifdef _WIN32
ns_return_bool ns_vm_call_ffi(ns_vm *vm) {
    ns_call *call = ns_array_last(vm->call_stack);
    ns_symbol *fn = call->callee;
    if (call->arg_count > NS_MAX_FFI_ARGS) {
        return ns_return_error(bool, ns_code_loc_nil, NS_ERR_EVAL, "too many args.");
    }

    u64 arg_slots[NS_MAX_FFI_ARGS];
    memset(arg_slots, 0, sizeof(arg_slots));
    i8 struct_stack[NS_MAX_FFI_STACK];
    u64 stack_offset = 0;

    ns_scope_enter(vm);
    for (i32 i = 0; i < call->arg_count; i++) {
        ns_value v = vm->symbol_stack[call->arg_offset + i].val;
        if (ns_type_is_ref(v.t)) {
            void *p = ns_type_in_stack(v.t) ? (void *)((i8 *)vm->stack + v.o) : (void *)v.o;
            arg_slots[i] = (u64)(uintptr_t)p;
            continue;
        }
        if (ns_type_is_const(v.t)) {
            i32 size = ns_type_size(vm, v.t);
            u64 offset = ns_eval_alloc(vm, size);
            ns_value dst = (ns_value){.t = ns_type_set_stack(v.t, true), .o = offset};
            ns_return_value ret_v = ns_eval_copy(vm, dst, v, size);
            if (ns_return_is_error(ret_v)) return ns_return_error(bool, ns_code_loc_nil, NS_ERR_EVAL, "failed to copy arg.");
            v = ret_v.r;
        }
        if (ns_type_is_array(v.t) || v.t.type == NS_TYPE_ARRAY) {
            arg_slots[i] = (u64)(uintptr_t)ns_eval_array_raw(vm, v);
            continue;
        }
        if (v.t.type == NS_TYPE_STRING) {
            ns_str s = ns_eval_str(vm, v);
            arg_slots[i] = (u64)(uintptr_t)s.data;
            continue;
        }
        if (v.t.type == NS_TYPE_STRUCT) {
            u64 size = (u64)ns_type_size(vm, v.t);
            u64 start = (stack_offset + 7) & ~7;
            u64 end = start + size;
            if (end > NS_MAX_FFI_STACK) {
                return ns_return_error(bool, ns_code_loc_nil, NS_ERR_EVAL, "ffi stack overflow.");
            }
            i8 *dst = struct_stack + start;
            const void *src = ns_type_in_stack(v.t) ? (const void *)((i8 *)vm->stack + v.o) : (const void *)v.o;
            memcpy(dst, src, size);
            stack_offset = end;
            arg_slots[i] = (u64)(uintptr_t)dst;
            continue;
        }
        u64 size = (u64)ns_type_size(vm, v.t);
        if (size > 8) size = 8;
        const void *src = ns_type_in_stack(v.t) ? (const void *)((i8 *)vm->stack + v.o) : (const void *)v.o;
        memcpy(&arg_slots[i], src, size);
    }
    ns_scope_exit(vm);

    ns_type t = fn->fn.ret;
    i32 size = ns_type_size(vm, t);
    i32 alloc_size = size < (i32)sizeof(u64) ? (i32)sizeof(u64) : size;
    ns_value v = {.t = ns_type_set_stack(t, true), .o = ns_eval_alloc(vm, alloc_size)};
    f64 ffi_start_ms = ns_profile.enabled ? ns_profile_now_ms() : 0.0;
    void *fn_ptr = fn->fn.fn_ptr;
    ns_str fn_name = fn->name;
    ns_str fn_lib = fn->lib;
    ns_bool blocking_os_sync = ns_str_equals_STR(fn->lib, "os") &&
        (ns_str_equals_STR(fn->name, "os_lock_acquire") ||
         ns_str_equals_STR(fn->name, "os_semaphore_wait"));
    ns_bool blocking_net = ns_str_equals_STR(fn->lib, "net") &&
        (ns_str_equals_STR(fn->name, "net_tcp_accept") ||
         ns_str_equals_STR(fn->name, "net_tcp_connect") ||
         ns_str_equals_STR(fn->name, "net_recv") ||
         ns_str_equals_STR(fn->name, "net_udp_recv") ||
         ns_str_equals_STR(fn->name, "net_send") ||
         ns_str_equals_STR(fn->name, "net_send_str") ||
         ns_str_equals_STR(fn->name, "net_send_buf") ||
         ns_str_equals_STR(fn->name, "net_udp_reply") ||
         ns_str_equals_STR(fn->name, "net_udp_reply_bytes") ||
         ns_str_equals_STR(fn->name, "net_udp_send") ||
         ns_str_equals_STR(fn->name, "net_udp_send_bytes") ||
         ns_str_equals_STR(fn->name, "net_send_file"));
    void *ffi_owner = (blocking_os_sync || blocking_net) ? ns_task_ffi_leave(vm) : ns_null;
    u64 rax = 0, xmm0 = 0;
    ns_bool ok = ns_win_ffi_call(fn_ptr, arg_slots, call->arg_count, &rax, &xmm0);
    ns_task_ffi_reenter(vm, ffi_owner);
    if (!ok) return ns_return_error(bool, ns_code_loc_nil, NS_ERR_EVAL, "failed to invoke Win64 ffi call.");
    call = ns_array_last(vm->call_stack);
    if (ns_profile.enabled) ns_profile_record_ffi(fn_name, fn_lib, ffi_start_ms, ns_profile_now_ms() - ffi_start_ms);

    ns_type ret_u = ns_enum_underlying_type(vm, t);
    u64 ret_bits = (ret_u.type == NS_TYPE_F32 || ret_u.type == NS_TYPE_F64) && !ns_type_is_ref(t) && !ns_type_is_array(t)
        ? xmm0 : rax;
    memcpy(&vm->stack[v.o], &ret_bits, sizeof(u64));

    if (ns_type_is_ref(t)) {
        call->ret.t = ns_type_set_stack(t, false);
        call->ret.o = ret_bits;
    } else if (ns_type_is(t, NS_TYPE_STRING)) {
        const char *s = (const char *)(uintptr_t)ret_bits;
        call->ret.t = ns_type_str;
        call->ret.o = ns_vm_push_string(vm, s ? ns_str_cstr((char *)s) : ns_str_null);
    } else if (ns_type_is(t, NS_TYPE_STRUCT) && !ns_type_is_array(t)) {
        const void *src = (const void *)(uintptr_t)ret_bits;
        if (src && size > 0) memcpy(&vm->stack[v.o], src, (szt)size);
        if (size > 0) ns_eval_copy(vm, call->ret, v, size);
    } else {
        if (size > 0) ns_eval_copy(vm, call->ret, v, size);
    }
    return ns_return_ok(bool, true);
}

typedef struct ns_callback_bridge {
    ns_vm *vm;
    ns_ast_ctx *ctx;
    ns_value closure;
    void *cap_base;
} ns_callback_bridge;

static void ns_callback_bridge_win_handler(void *user, void *arg) {
    ns_callback_bridge *b = (ns_callback_bridge *)user;
    ns_eval_invoke_callback(b->vm, b->ctx, b->closure, b->cap_base, arg);
}

void *ns_callback_bridge_create(ns_vm *vm, ns_ast_ctx *ctx, ns_value closure) {
    ns_callback_bridge *b = (ns_callback_bridge *)ns_malloc(sizeof(ns_callback_bridge));
    b->vm = vm;
    b->ctx = ctx;
    b->closure = closure;
    b->cap_base = ns_null;
    ns_symbol *sym = &vm->symbols[ns_type_index(closure.t)];
    if (sym->type == NS_SYMBOL_BLOCK) {
        u64 stride = sym->bc.st.stride;
        if (stride > 0) {
            b->cap_base = ns_malloc(stride);
            memcpy(b->cap_base, &vm->stack[closure.o], stride);
        }
    }
    return ns_win_ffi_callback_alloc(ns_callback_bridge_win_handler, b);
}
#else
ffi_type ns_ffi_map_type(ns_vm *vm, ns_type t) {
    t = ns_enum_underlying_type(vm, t);
    if (ns_type_is_array(t)) return ffi_type_pointer;
    if (t.ref) return ffi_type_pointer;
    switch (t.type)
    {
        case NS_TYPE_I8: return ffi_type_sint8;
        case NS_TYPE_I16: return ffi_type_sint16; break;
        case NS_TYPE_BOOL:
        case NS_TYPE_I32:
        case NS_TYPE_TYPE: return ffi_type_sint32; break;
        case NS_TYPE_I64: return ffi_type_sint64; break;
        case NS_TYPE_FP4:
        case NS_TYPE_U8: return ffi_type_uint8; break;
        case NS_TYPE_U16: return ffi_type_uint16;
        case NS_TYPE_U32: return ffi_type_uint32;
        case NS_TYPE_U64: return ffi_type_uint64;
        case NS_TYPE_F32: return ffi_type_float;
        case NS_TYPE_F64: return ffi_type_double;
        case NS_TYPE_STRING: return ffi_type_pointer;
        case NS_TYPE_STRUCT: return ffi_type_pointer;
        case NS_TYPE_INFER:
        case NS_TYPE_VOID: return ffi_type_void;
        default:
            ns_error("ffi error", "unknown type %s\n", ns_fmt_type_str(t).data);
        break;
    }
    return ffi_type_void;
}

ns_return_bool ns_vm_call_ffi(ns_vm *vm) {
    ns_call *call = ns_array_last(vm->call_stack);
    ns_symbol *fn = call->callee;

    if (call->arg_count > NS_MAX_FFI_ARGS) {
        return ns_return_error(bool, ns_code_loc_nil, NS_ERR_EVAL, "too many args.");
    }

    // Reset the scratch stack used to stage by-value scalar args. It is a
    // persistent static, so without this every call would leak its arg bytes and
    // eventually trip the "ffi stack overflow" guard below (fatal once a program
    // makes enough native calls, e.g. an interactive loop).
    _ffi_ctx.stack_offset = 0;

    // copy args to ffi values
    ns_scope_enter(vm);
    for (i32 i = 0; i < call->arg_count; i++) {
        ns_value v = vm->symbol_stack[call->arg_offset + i].val;

        // A `ref` is the native pointer itself. Materializing a const struct
        // first would treat .o as a stack offset and memcpy from a wild
        // address — the usual case for a view/ui handle handed in from a
        // native callback (stack=0, mut=0, .o = heap pointer).
        if (ns_type_is_ref(v.t)) {
            // ffi expects values[i] to point at the pointer being passed. The
            // referent address is either stack-relative (vm->stack + offset) or
            // an absolute address (e.g. a heap pointer returned by a previous
            // native call); stash it so values[i] points at a live pointer.
            _ffi_ctx.value_refs[i] = ns_type_in_stack(v.t) ? (void*)((i8*)vm->stack + v.o) : (void*)v.o;
            _ffi_ctx.values[i] = &_ffi_ctx.value_refs[i];
            _ffi_ctx.type_refs[i] = ns_ffi_map_type(vm, v.t);
            _ffi_ctx.types[i] = &_ffi_ctx.type_refs[i];
            continue;
        }

        if (ns_type_is_const(v.t)) {
            i32 size = ns_type_size(vm, v.t);
            u64 offset = ns_eval_alloc(vm, size);
            ns_value dst = (ns_value){.t = ns_type_set_stack(v.t, true), .o = offset};
            ns_return_value ret_v = ns_eval_copy(vm, dst, v, size);
            if (ns_return_is_error(ret_v)) return ns_return_error(bool, ns_code_loc_nil, NS_ERR_EVAL, "failed to copy arg.");
            v = ret_v.r;
        }

        if (ns_type_is_array(v.t)) {
            void *data = ns_eval_array_raw(vm, v);
            _ffi_ctx.value_refs[i] = data;
            _ffi_ctx.values[i] = &_ffi_ctx.value_refs[i];
            _ffi_ctx.type_refs[i] = ns_ffi_map_type(vm, v.t);
            _ffi_ctx.types[i] = &_ffi_ctx.type_refs[i];
            continue;
        }

        switch (v.t.type)
        {
            case NS_TYPE_STRING: {
                // A `str` argument is passed to native code as a char*. ffi needs
                // values[i] to point at the pointer value, so the char* must live
                // until ffi_call. Stash it in the static ffi context rather than a
                // loop-local (whose address would dangle by call time).
                ns_str s = ns_eval_str(vm, v);
                _ffi_ctx.value_refs[i] = (void*)s.data;
                _ffi_ctx.values[i] = &_ffi_ctx.value_refs[i];
            } break;
            case NS_TYPE_ARRAY: {
                void *data = ns_eval_array_raw(vm, v);
                _ffi_ctx.value_refs[i] = data;
                _ffi_ctx.values[i] = &_ffi_ctx.value_refs[i];
            } break;
            case NS_TYPE_STRUCT: {
                // A struct passed by value reaches C as a pointer to a copy -
                // the same ABI the embedded table, ns_cpu and wasm hosts use
                // (`ui_color_rgba *clear`). Passing the copy's first 8 bytes as
                // that pointer made every such callee read a wild address.
                u64 offset = (u64)ns_type_size(vm, v.t);
                u64 start = (_ffi_ctx.stack_offset + 7) & ~7;
                u64 end = start + offset;
                if (end > NS_MAX_FFI_STACK) {
                    return ns_return_error(bool, ns_code_loc_nil, NS_ERR_EVAL, "ffi stack overflow.");
                }
                i8 *dst = (i8 *)_ffi_ctx.stack + start;
                const void *src = ns_type_in_stack(v.t) ? (const void *)((i8 *)vm->stack + v.o) : (const void *)v.o;
                memcpy(dst, src, offset);
                _ffi_ctx.stack_offset = end;
                _ffi_ctx.value_refs[i] = dst;
                _ffi_ctx.values[i] = &_ffi_ctx.value_refs[i];
            } break;
            default: {
                u64 offset = (u64)ns_type_size(vm, v.t);
                u64 start = (_ffi_ctx.stack_offset + 7) & ~7; // Align to 8 bytes
                u64 end = start + offset; 
                if (end > NS_MAX_FFI_STACK) {
                    return ns_return_error(bool, ns_code_loc_nil, NS_ERR_EVAL, "ffi stack overflow.");
                }
                i8* dst = (i8*)_ffi_ctx.stack + start;
                const void *src = ns_type_in_stack(v.t) ? (const void*)((i8*)vm->stack + v.o) : (const void*)v.o;
                memcpy(dst, src, offset);
                _ffi_ctx.stack_offset = end;
                _ffi_ctx.values[i] = dst;
            }break;
        }
        _ffi_ctx.type_refs[i] = ns_ffi_map_type(vm, v.t);
        _ffi_ctx.types[i] = &_ffi_ctx.type_refs[i];
    }
    ns_scope_exit(vm);

    ffi_type ret_type = ns_ffi_map_type(vm, fn->fn.ret);
    ns_ffi_signature *sig = (ns_ffi_signature *)fn->fn.ffi_cache;
    ns_bool sig_ok = sig != ns_null && sig->arg_count == call->arg_count && sig->ret.type == ret_type.type;
    // The staged types follow each call's values; reuse the cif only while
    // they match what it was prepared with.
    for (i32 a = 0; sig_ok && a < call->arg_count; ++a) {
        if (sig->arg_storage[a].type != _ffi_ctx.type_refs[a].type ||
            sig->arg_storage[a].size != _ffi_ctx.type_refs[a].size) sig_ok = false;
    }
    if (!sig_ok) {
        if (sig != ns_null) {
            free(sig->arg_storage);
            free(sig->arg_ptrs);
            free(sig);
        }
        sig = (ns_ffi_signature *)calloc(1, sizeof(ns_ffi_signature));
        if (sig == ns_null) return ns_return_error(bool, ns_code_loc_nil, NS_ERR_EVAL, "out of memory preparing ffi call.");
        sig->arg_count = call->arg_count;
        sig->ret = ret_type;
        i32 slots = call->arg_count > 0 ? call->arg_count : 1;
        sig->arg_storage = (ffi_type *)calloc((size_t)slots, sizeof(ffi_type));
        sig->arg_ptrs = (ffi_type **)calloc((size_t)slots, sizeof(ffi_type *));
        if (sig->arg_storage == ns_null || sig->arg_ptrs == ns_null) {
            free(sig->arg_storage);
            free(sig->arg_ptrs);
            free(sig);
            return ns_return_error(bool, ns_code_loc_nil, NS_ERR_EVAL, "out of memory preparing ffi call.");
        }
        for (i32 i = 0; i < call->arg_count; ++i) {
            sig->arg_storage[i] = _ffi_ctx.type_refs[i];
            sig->arg_ptrs[i] = &sig->arg_storage[i];
        }
        if (ffi_prep_cif(&sig->cif, FFI_DEFAULT_ABI, call->arg_count, &sig->ret, sig->arg_ptrs) != FFI_OK) {
            free(sig->arg_storage);
            free(sig->arg_ptrs);
            free(sig);
            return ns_return_error(bool, ns_code_loc_nil, NS_ERR_EVAL, "failed to prep ffi call.");
        }
        fn->fn.ffi_cache = sig;
    }

    ns_type t = fn->fn.ret;
    i32 size = ns_type_size(vm, t);
    // libffi widens any integer return to at least sizeof(ffi_arg) and writes
    // that many bytes through the result pointer, so the destination slot must be
    // >= sizeof(ffi_arg) even for a narrower type (e.g. i32). Reserving only
    // ns_type_size() would let the call scribble past the slot and corrupt the
    // vm stack's heap block -- fatal after a few native calls. Over-reserve here;
    // only `size` bytes are read back below.
    i32 alloc_size = size < (i32)sizeof(ffi_arg) ? (i32)sizeof(ffi_arg) : size;
    ns_value v = {.t = ns_type_set_stack(fn->fn.ret, true), .o = ns_eval_alloc(vm, alloc_size)};
    // Time the native call so `--profile` can attribute wall-clock cost per
    // foreign symbol. The clock read is skipped entirely when profiling is off.
    f64 ffi_start_ms = ns_profile.enabled ? ns_profile_now_ms() : 0.0;
    void *result = &vm->stack[v.o];
    void *fn_ptr = fn->fn.fn_ptr;
    ns_str fn_name = fn->name;
    ns_str fn_lib = fn->lib;
    ns_bool blocking_os_sync = ns_str_equals_STR(fn->lib, "os") &&
        (ns_str_equals_STR(fn->name, "os_lock_acquire") ||
         ns_str_equals_STR(fn->name, "os_semaphore_wait"));
    // Socket calls may block on DNS, connect, accept, receive, or backpressure.
    // Let another task interpret while the kernel owns this task's thread.
    // The FFI argument/result slots remain in the parked task's private stack
    // and are reinstalled before the result is copied back below.
    ns_bool blocking_net = ns_str_equals_STR(fn->lib, "net") &&
        (ns_str_equals_STR(fn->name, "net_tcp_accept") ||
         ns_str_equals_STR(fn->name, "net_tcp_connect") ||
         ns_str_equals_STR(fn->name, "net_recv") ||
         ns_str_equals_STR(fn->name, "net_udp_recv") ||
         ns_str_equals_STR(fn->name, "net_send") ||
         ns_str_equals_STR(fn->name, "net_send_str") ||
         ns_str_equals_STR(fn->name, "net_send_buf") ||
         ns_str_equals_STR(fn->name, "net_udp_reply") ||
         ns_str_equals_STR(fn->name, "net_udp_reply_bytes") ||
         ns_str_equals_STR(fn->name, "net_udp_send") ||
         ns_str_equals_STR(fn->name, "net_udp_send_bytes") ||
         ns_str_equals_STR(fn->name, "net_send_file"));
    void *ffi_owner = (blocking_os_sync || blocking_net) ? ns_task_ffi_leave(vm) : ns_null;
    ffi_call(&sig->cif, FFI_FN(fn_ptr), result, _ffi_ctx.values);
    ns_task_ffi_reenter(vm, ffi_owner);
    // Another task may have grown the call stack while the lock was handed
    // off, so refresh this pointer before storing the result.
    call = ns_array_last(vm->call_stack);
    if (ns_profile.enabled) ns_profile_record_ffi(fn_name, fn_lib, ffi_start_ms, ns_profile_now_ms() - ffi_start_ms);
    if (ns_type_is_ref(t)) {
        // Native code returns an absolute pointer to the result. Represent it as
        // an absolute-address ref value (stack=false, .o = the pointer) so that
        // member access dereferences the heap struct directly.
        call->ret.t = ns_type_set_stack(t, false);
        call->ret.o = *(u64*)&vm->stack[v.o];
    } else if (ns_type_is(t, NS_TYPE_STRING)) {
        // Native `str` returns use a C string pointer. Copy it into the VM's
        // string table so ns code receives the usual str_list-backed handle.
        const char *s = *(const char **)&vm->stack[v.o];
        call->ret.t = ns_type_str;
        call->ret.o = ns_vm_push_string(vm, s ? ns_str_cstr((char *)s) : ns_str_null);
    } else if (ns_type_is(t, NS_TYPE_STRUCT) && !ns_type_is_array(t)) {
        // A by-value struct return comes back as a pointer to the struct, as
        // in the embedded table; copy the pointee rather than the pointer bits.
        const void *src = *(const void **)&vm->stack[v.o];
        if (src && size > 0) memcpy(&vm->stack[v.o], src, (szt)size);
        if (size > 0) ns_eval_copy(vm, call->ret, v, size);
    } else {
        if (size > 0) ns_eval_copy(vm, call->ret, v, size);
    }
    return ns_return_ok(bool, true);
}

// ---------------------------------------------------------------------------
// Closure -> C function-pointer bridge.
//
// Native APIs (e.g. view.on_frame) store a `void(*)(view*)` and invoke it from
// their event loop. ns closures are interpreted, so we hand the native side a
// libffi closure: a real, callable address whose invocation re-enters the
// interpreter to evaluate the ns closure body. The bridge is allocated for the
// process lifetime (callbacks may fire for as long as the window is open).
typedef struct ns_callback_bridge {
    ns_vm *vm;
    ns_ast_ctx *ctx;
    ns_value closure;
    void *cap_base; // heap snapshot of captured fields (ns_null if non-capturing)
    ffi_cif cif;
    ffi_type *arg_types[1];
    ffi_closure *closure_obj;
} ns_callback_bridge;

static void ns_callback_bridge_handler(ffi_cif *cif, void *ret, void **args, void *user) {
    (void)cif;
    (void)ret;
    ns_callback_bridge *b = (ns_callback_bridge *)user;
    void *arg_ptr = *(void **)args[0];
    ns_eval_invoke_callback(b->vm, b->ctx, b->closure, b->cap_base, arg_ptr);
}

void *ns_callback_bridge_create(ns_vm *vm, ns_ast_ctx *ctx, ns_value closure) {
    ns_callback_bridge *b = (ns_callback_bridge *)ns_malloc(sizeof(ns_callback_bridge));
    b->vm = vm;
    b->ctx = ctx;
    b->closure = closure;
    b->cap_base = ns_null;

    // A capturing closure (NS_TYPE_BLOCK) holds its captures on the eval stack,
    // which is reclaimed when the defining scope exits. The callback may fire
    // much later, so snapshot the capture struct onto the heap for its lifetime.
    ns_symbol *sym = &vm->symbols[ns_type_index(closure.t)];
    if (sym->type == NS_SYMBOL_BLOCK) {
        u64 stride = sym->bc.st.stride;
        if (stride > 0) {
            b->cap_base = ns_malloc(stride);
            memcpy(b->cap_base, &vm->stack[closure.o], stride);
        }
    }

    void *code = ns_null;
    b->closure_obj = ffi_closure_alloc(sizeof(ffi_closure), &code);
    if (!b->closure_obj) return ns_null;

    b->arg_types[0] = &ffi_type_pointer;
    if (ffi_prep_cif(&b->cif, FFI_DEFAULT_ABI, 1, &ffi_type_void, b->arg_types) != FFI_OK) return ns_null;
    if (ffi_prep_closure_loc(b->closure_obj, &b->cif, ns_callback_bridge_handler, b, code) != FFI_OK) return ns_null;
    return code;
}
#endif // _WIN32
#else
// Embedded Apple apps cannot use libffi closures or load dylibs at runtime.
// Native modules are linked into the app and called by a generated typed
// dispatcher; callbacks use a fixed set of executable C trampolines.
ns_return_bool ns_vm_call_embedded(ns_vm *vm);

ns_return_bool ns_vm_call_ffi(ns_vm *vm) {
    return ns_vm_call_embedded(vm);
}

typedef struct ns_callback_bridge {
    ns_vm *vm;
    ns_ast_ctx *ctx;
    ns_value closure;
    void *cap_base;
} ns_callback_bridge;

#define NS_EMBEDDED_CALLBACK_CAPACITY 16
static ns_callback_bridge ns_embedded_callbacks[NS_EMBEDDED_CALLBACK_CAPACITY];
static i32 ns_embedded_callback_count;

static void ns_embedded_callback_invoke(i32 index, void *arg) {
    if (index < 0 || index >= ns_embedded_callback_count) return;
    ns_callback_bridge *bridge = &ns_embedded_callbacks[index];
    ns_return_value result = ns_eval_invoke_callback(bridge->vm, bridge->ctx, bridge->closure, bridge->cap_base, arg);
    if (ns_return_is_error(result)) ns_return_assert(result);
}

#define NS_EMBEDDED_TRAMPOLINE(index) \
    static void ns_embedded_trampoline_##index(void *arg) { ns_embedded_callback_invoke(index, arg); }
NS_EMBEDDED_TRAMPOLINE(0)
NS_EMBEDDED_TRAMPOLINE(1)
NS_EMBEDDED_TRAMPOLINE(2)
NS_EMBEDDED_TRAMPOLINE(3)
NS_EMBEDDED_TRAMPOLINE(4)
NS_EMBEDDED_TRAMPOLINE(5)
NS_EMBEDDED_TRAMPOLINE(6)
NS_EMBEDDED_TRAMPOLINE(7)
NS_EMBEDDED_TRAMPOLINE(8)
NS_EMBEDDED_TRAMPOLINE(9)
NS_EMBEDDED_TRAMPOLINE(10)
NS_EMBEDDED_TRAMPOLINE(11)
NS_EMBEDDED_TRAMPOLINE(12)
NS_EMBEDDED_TRAMPOLINE(13)
NS_EMBEDDED_TRAMPOLINE(14)
NS_EMBEDDED_TRAMPOLINE(15)
#undef NS_EMBEDDED_TRAMPOLINE

static void *const ns_embedded_trampolines[NS_EMBEDDED_CALLBACK_CAPACITY] = {
    ns_embedded_trampoline_0, ns_embedded_trampoline_1, ns_embedded_trampoline_2, ns_embedded_trampoline_3,
    ns_embedded_trampoline_4, ns_embedded_trampoline_5, ns_embedded_trampoline_6, ns_embedded_trampoline_7,
    ns_embedded_trampoline_8, ns_embedded_trampoline_9, ns_embedded_trampoline_10, ns_embedded_trampoline_11,
    ns_embedded_trampoline_12, ns_embedded_trampoline_13, ns_embedded_trampoline_14, ns_embedded_trampoline_15,
};

void *ns_callback_bridge_create(ns_vm *vm, ns_ast_ctx *ctx, ns_value closure) {
    if (ns_embedded_callback_count >= NS_EMBEDDED_CALLBACK_CAPACITY) return ns_null;
    i32 index = ns_embedded_callback_count++;
    ns_callback_bridge *bridge = &ns_embedded_callbacks[index];
    bridge->vm = vm;
    bridge->ctx = ctx;
    bridge->closure = closure;
    bridge->cap_base = ns_null;

    ns_symbol *symbol = &vm->symbols[ns_type_index(closure.t)];
    if (symbol->type == NS_SYMBOL_BLOCK && symbol->bc.st.stride > 0) {
        bridge->cap_base = ns_malloc(symbol->bc.st.stride);
        memcpy(bridge->cap_base, &vm->stack[closure.o], symbol->bc.st.stride);
    }
    return ns_embedded_trampolines[index];
}
#endif // NS_XCLIB

ns_return_bool ns_vm_call_ref(ns_vm *vm) {
    ns_call *call = ns_array_last(vm->call_stack);
    ns_symbol *fn = call->callee;

    if (ns_str_equals(fn->lib, ns_str_cstr("std"))) return ns_vm_call_std(vm);
    // task fns need the ast ctx; ns_eval_call_expr routes them to ns_task_vm_call
    if (ns_str_equals(fn->lib, ns_str_cstr("task"))) return ns_return_error(bool, ns_code_loc_nil, NS_ERR_EVAL, "task fn called without ast context.");
#ifndef NS_XCLIB
    if (fn->fn.fn_ptr)  return ns_vm_call_ffi(vm);

    ns_bool process = fn->lib.len == 0;
    ns_lib *lib = process ? ns_null : ns_lib_find(vm, fn->lib);
    if (!process && !lib) lib = ns_lib_import(vm, fn->lib);
    if (!process && !lib) {
        static char msg[512];
        snprintf(msg, sizeof(msg), "ref lib not found: %.*s", fn->lib.len, fn->lib.data);
        return ns_return_error(bool, ns_code_loc_nil, NS_ERR_EVAL, msg);
    }

    ns_str fn_name = ns_str_slice(fn->name, 0, fn->name.len);
    const char *load_err = process || lib->lib ? ns_null : ns_dl_error();
    ns_dl_clear_error();
    void *fn_ptr = process ? ns_dl_sym(NS_DL_DEFAULT, fn_name.data) :
                   lib->lib ? ns_dl_sym(lib->lib, fn_name.data) : ns_null;
    if (!fn_ptr) {
        static char msg[1024];
        const char *err = ns_dl_error();
        if (process) {
            snprintf(msg, sizeof(msg), "ref fn not found: %.*s%s%s", fn_name.len, fn_name.data,
                     err ? ": " : "", err ? err : "");
        } else if (lib->lib) {
            snprintf(msg, sizeof(msg), "ref fn not found: %.*s.%.*s%s%s",
                     fn->lib.len, fn->lib.data,
                     fn_name.len, fn_name.data,
                     err ? ": " : "", err ? err : "");
        } else {
            snprintf(msg, sizeof(msg), "ref lib not loaded: %.*s (%.*s)%s%s; ref fn not found: %.*s.%.*s%s%s",
                     fn->lib.len, fn->lib.data,
                     lib->path.len, lib->path.data,
                     load_err ? ": " : "", load_err ? load_err : "",
                     fn->lib.len, fn->lib.data,
                     fn_name.len, fn_name.data,
                     err ? ": " : "", err ? err : "");
        }
        ns_free(fn_name.data);
        return ns_return_error(bool, ns_code_loc_nil, NS_ERR_EVAL, msg);
    }

    ns_free(fn_name.data);
    fn->fn.fn_ptr = fn_ptr;
    return ns_vm_call_ffi(vm);
#else
    return ns_vm_call_embedded(vm);
#endif // NS_XCLIB
}
