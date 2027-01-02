#include "ns_ast.h"
#include "ns_token.h"
#include "ns_type.h"
#include "ns_vm.h"
#include "ns_os.h"
#include "ns_shader.h"

ns_return_void ns_vm_parse_compound_stmt(ns_vm *vm, ns_ast_ctx *ctx, i32 i);
static ns_return_void ns_vm_parse_prefix(ns_vm *vm, ns_ast_ctx *ctx, i32 i, i32 count);
ns_return_void ns_vm_parse_jump_stmt(ns_vm *vm, ns_ast_ctx *ctx, i32 i);
ns_bool ns_vm_assign_number_compatible(ns_vm *vm, ns_type dst, ns_type src);

static const_str ns_vm_type_mismatch_msg(ns_vm *vm, const_str msg, ns_type expected, ns_type got) {
    ns_str e = ns_vm_get_type_name(vm, expected);
    ns_str g = ns_vm_get_type_name(vm, got);
    szt len = snprintf(ns_null, 0, "%s expected %.*s, got %.*s.", msg, e.len, e.data, g.len, g.data);
    i8 *data = ns_malloc(len + 1);
    snprintf(data, len + 1, "%s expected %.*s, got %.*s.", msg, e.len, e.data, g.len, g.data);
    return data;
}

static const_str ns_vm_type_mismatch_label_msg(ns_vm *vm, const_str msg, const_str expected, ns_type got) {
    ns_str g = ns_vm_get_type_name(vm, got);
    szt len = snprintf(ns_null, 0, "%s expected %s, got %.*s.", msg, expected, g.len, g.data);
    i8 *data = ns_malloc(len + 1);
    snprintf(data, len + 1, "%s expected %s, got %.*s.", msg, expected, g.len, g.data);
    return data;
}

static const_str ns_vm_type_pair_mismatch_msg(ns_vm *vm, const_str msg, const_str left_label, ns_type left, const_str right_label, ns_type right) {
    ns_str l = ns_vm_get_type_name(vm, left);
    ns_str r = ns_vm_get_type_name(vm, right);
    szt len = snprintf(ns_null, 0, "%s %s %.*s, %s %.*s.", msg, left_label, l.len, l.data, right_label, r.len, r.data);
    i8 *data = ns_malloc(len + 1);
    snprintf(data, len + 1, "%s %s %.*s, %s %.*s.", msg, left_label, l.len, l.data, right_label, r.len, r.data);
    return data;
}

ns_fn_symbol* ns_symbol_get_fn(ns_symbol *s) {
    assert(s->type == NS_SYMBOL_FN || s->type == NS_SYMBOL_BLOCK);
    if (s->type == NS_SYMBOL_FN) return &s->fn;
    if (s->type == NS_SYMBOL_BLOCK) return &s->bc.fn;
    return ns_null;
}

i32 ns_simd_vector_dim(ns_vm *vm, ns_type t) {
    if (!ns_type_is(t, NS_TYPE_STRUCT)) return 0;
    ns_symbol *s = &vm->symbols[ns_type_index(t)];
    if (s->type != NS_SYMBOL_STRUCT || !ns_str_equals(s->lib, ns_str_cstr("simd"))) return 0;
    if (ns_str_equals(s->name, ns_str_cstr("float2"))) return 2;
    if (ns_str_equals(s->name, ns_str_cstr("float3"))) return 3;
    if (ns_str_equals(s->name, ns_str_cstr("float4"))) return 4;
    return 0;
}

ns_type ns_simd_type_for_dim(ns_vm *vm, i32 dim) {
    const char *name = dim == 2 ? "float2" : dim == 3 ? "float3" : dim == 4 ? "float4" : ns_null;
    if (!name) return ns_type_unknown;
    ns_symbol *s = ns_vm_find_symbol(vm, ns_str_cstr(name), false);
    return s && s->type == NS_SYMBOL_STRUCT ? s->st.st.t : ns_type_unknown;
}

i32 ns_simd_swizzle(ns_vm *vm, ns_type src, ns_str field, i32 out_idx[4]) {
    i32 src_dim = ns_simd_vector_dim(vm, src);
    if (src_dim <= 0 || field.len < 1 || field.len > 4) return 0;
    i8 first = field.data[0];
    ns_bool rgb = first == 'r' || first == 'g' || first == 'b' || first == 'a';
    for (i32 i = 0; i < field.len; ++i) {
        i32 idx = -1;
        i8 c = field.data[i];
        if (rgb) {
            if (c == 'r') idx = 0;
            else if (c == 'g') idx = 1;
            else if (c == 'b') idx = 2;
            else if (c == 'a') idx = 3;
        } else {
            if (c == 'x') idx = 0;
            else if (c == 'y') idx = 1;
            else if (c == 'z') idx = 2;
            else if (c == 'w') idx = 3;
        }
        if (idx < 0 || idx >= src_dim) return 0;
        if (out_idx) out_idx[i] = idx;
    }
    return field.len;
}

ns_bool ns_type_match(ns_vm *vm, ns_type r, ns_type p) {
    if (ns_type_is(r, NS_TYPE_ANY)) return true; // an `any` slot accepts every provided type
    if (ns_type_equals(r, p)) return true;
    else if (ns_type_is(r, NS_TYPE_ENUM)) {
        // An enum destination is nominal: only the exact same enum is accepted
        // implicitly. Integer-to-enum conversion is handled only by `as`.
        return false;
    }
    else if (ns_type_is(p, NS_TYPE_ENUM)) {
        // Enum values flow outward through their underlying integer type.
        return ns_type_match(vm, r, ns_enum_underlying_type(vm, p));
    }
    else if (ns_type_is(r, NS_TYPE_TASK) && ns_type_is(p, NS_TYPE_TASK)) {
        // a bare `task` slot (result type any) accepts every task; task types
        // with concrete result types must match exactly (handled above)
        return ns_type_is(vm->symbols[ns_type_index(r)].ct.val, NS_TYPE_ANY);
    }
    else if (ns_type_is(r, NS_TYPE_UNION)) {
        // A value is assignable to a union when its concrete type matches the
        // union itself or any of the union's member types.
        ns_symbol *u = &vm->symbols[ns_type_index(r)];
        for (szt i = 0, l = ns_array_length(u->un.members); i < l; ++i) {
            if (ns_type_match(vm, u->un.members[i], p)) return true;
        }
        return false;
    }
    else if (ns_type_is(r, NS_TYPE_FN) && (ns_type_is(p, NS_TYPE_FN) || ns_type_is(p, NS_TYPE_BLOCK))) {
        ns_fn_symbol *fn_r = ns_symbol_get_fn(&vm->symbols[ns_type_index(r)]);
        ns_fn_symbol *fn_p = ns_symbol_get_fn(&vm->symbols[ns_type_index(p)]);

        i32 arg_required_r = fn_r->arg_required;
        i32 arg_required_p = fn_p->arg_required;

        // A value of fn type p can stand in for fn type r only when p accepts
        // every required argument of r. Comparing against the declared count
        // (not just the required count) also keeps the args[] reads below in
        // bounds for zero-arg functions, whose args pointer is NULL.
        if (arg_required_r > arg_required_p) return false;
        if (arg_required_r > (i32)ns_array_length(fn_r->args) ||
            arg_required_r > (i32)ns_array_length(fn_p->args)) return false;

        for (i32 i = 0; i < arg_required_r; ++i) {
            ns_type arg_r = fn_r->args[i].t;
            ns_type arg_p = fn_p->args[i].t;

            if (!ns_type_match(vm, arg_r, arg_p)) return false;
        }

        ns_type ret_t = fn_r->ret;
        ns_type ret_f = fn_p->ret;
        if (!ns_type_match(vm, ret_f, ret_t)) return false;
        return true;
    } else {
        return false;
    }
}

ns_type ns_enum_underlying_type(ns_vm *vm, ns_type t) {
    if (!ns_type_is(t, NS_TYPE_ENUM)) return t;
    i32 index = (i32)ns_type_index(t);
    if (index < 0 || index >= (i32)ns_array_length(vm->symbols)) return ns_type_unknown;
    ns_symbol *s = &vm->symbols[index];
    return s->type == NS_SYMBOL_ENUM ? s->en.underlying : ns_type_unknown;
}

static ns_type ns_vm_numeric_type(ns_vm *vm, ns_type t) {
    return ns_type_is(t, NS_TYPE_ENUM) ? ns_enum_underlying_type(vm, t) : t;
}

static ns_bool ns_vm_number_like(ns_vm *vm, ns_type t) {
    return ns_type_is_number(ns_vm_numeric_type(vm, t));
}

i32 ns_enum_member_index(ns_symbol *s, ns_str name) {
    if (!s || s->type != NS_SYMBOL_ENUM) return -1;
    for (i32 i = 0, l = (i32)ns_array_length(s->en.members); i < l; ++i) {
        if (ns_str_equals(s->en.members[i].name, name)) return i;
    }
    return -1;
}

ns_bool ns_vm_container_type_matches(ns_container_symbol *ct, ns_value_type kind, ns_type key, ns_type val) {
    if (!ns_type_is(ct->t, kind)) return false;
    if (!ns_type_equals(ct->key, key)) return false;
    if (kind == NS_TYPE_SET) return true;
    // A task snapshots its result using the exact storage shape. An array
    // handle and one of its scalar elements cannot share a task type.
    if (kind == NS_TYPE_TASK && (ct->val.array != val.array || ct->val.ref != val.ref)) return false;
    return ns_type_equals(ct->val, val);
}

ns_str ns_vm_container_type_name(ns_vm *vm, ns_value_type kind, ns_type key, ns_type val) {
    ns_str key_name = ns_vm_get_type_name(vm, key);
    ns_str val_name = ns_vm_get_type_name(vm, val);
    ns_str name = {.dynamic = true};
    if (kind == NS_TYPE_TASK) {
        ns_str_append(&name, ns_str_cstr("task["));
        if (ns_type_is_array(val)) ns_str_append(&name, ns_str_cstr("["));
        ns_str_append(&name, val_name);
        if (ns_type_is_array(val)) ns_str_append(&name, ns_str_cstr("]"));
        ns_str_append(&name, ns_str_cstr("]"));
        ns_array_push(name.data, '\0');
        return name;
    }
    if (kind == NS_TYPE_SET) {
        ns_str_append(&name, ns_str_cstr("set["));
        ns_str_append(&name, key_name);
        ns_str_append(&name, ns_str_cstr("]"));
    } else {
        ns_str_append(&name, ns_str_cstr("["));
        ns_str_append(&name, key_name);
        ns_str_append(&name, ns_str_cstr(": "));
        ns_str_append(&name, val_name);
        ns_str_append(&name, ns_str_cstr("]"));
    }
    ns_array_push(name.data, '\0');
    return name;
}

ns_type ns_vm_intern_container_type(ns_vm *vm, ns_value_type kind, ns_type key, ns_type val) {
    for (i32 i = 0, l = ns_array_length(vm->symbols); i < l; ++i) {
        ns_symbol *s = &vm->symbols[i];
        if (s->type == NS_SYMBOL_CONTAINER && ns_vm_container_type_matches(&s->ct, kind, key, val)) {
            return s->ct.t;
        }
    }

    i32 index = ns_array_length(vm->symbols);
    ns_symbol ct = (ns_symbol){.type = NS_SYMBOL_CONTAINER, .parsed = true, .lib = vm->lib};
    ct.ct.t = ns_type_encode(kind, index, 0, true, true);
    ct.ct.key = key;
    ct.ct.val = val;
    ct.name = ns_vm_container_type_name(vm, kind, key, val);
    ns_vm_push_symbol_global(vm, ct);
    return ct.ct.t;
}

ns_type ns_vm_number_type_upgrade(ns_type l, ns_type r) {
    ns_number_type ln = ns_vm_number_type(l);
    ns_number_type rn = ns_vm_number_type(r);
    if (ln == rn) return l;
    switch (ln | rn)
    {
    case NS_NUMBER_FLT_AND_I:
    case NS_NUMBER_FLT_AND_U:
        if (ns_min(l.type, r.type) >= NS_TYPE_I64) return ns_type_unknown;
        return ns_type_f64;
    default: break;
    }
    return ns_type_unknown;
}

i32 ns_type_size(ns_vm *vm, ns_type t) {
    if (ns_type_is_ref(t)) return ns_ptr_size;

    // An array-typed value is a single handle (heap pointer), regardless of its
    // element type. Without this, `[i32]` (element type NS_TYPE_I32 + array flag)
    // would size to 4 bytes and a stored 8-byte handle would be truncated by the
    // next stack allocation. Element sizing always clears the array flag first,
    // so this does not affect index/stride computations.
    if (ns_type_is_array(t)) return ns_ptr_size;

    switch (t.type)
    {
    case NS_TYPE_NIL: return 0;
    case NS_TYPE_I8:
    case NS_TYPE_FP4:
    case NS_TYPE_U8: return 1;
    case NS_TYPE_I16:
    case NS_TYPE_U16: return 2;
    case NS_TYPE_BOOL:
    case NS_TYPE_I32:
    case NS_TYPE_U32:
    case NS_TYPE_F32:
    case NS_TYPE_TYPE: return 4;
    case NS_TYPE_I64:
    case NS_TYPE_U64:
    case NS_TYPE_F64: return 8;
    case NS_TYPE_ANY:
    case NS_TYPE_ARRAY:
    case NS_TYPE_DICT:
    case NS_TYPE_SET:
    case NS_TYPE_TASK: // a task value is an opaque runtime handle
    case NS_TYPE_FN: return ns_ptr_size;
    // A str field is laid out as the C `ns_str` struct (data ptr + len + flag),
    // so its slot must match that ABI size for struct field offsets to line up
    // with native code. The ns value model only uses the low 8 bytes (a str_list
    // index), but the slot still reserves the full struct width.
    case NS_TYPE_STRING: return (i32)sizeof(ns_str);
    case NS_TYPE_STRUCT: {
        u64 ti = ns_type_index(t);
        ns_symbol *s = &vm->symbols[ti];
        if (ns_null == s) return -1;
        // Field layouts for forward value references can still be pending.
        if (s->st.stride > INT32_MAX) return -1;
        return (i32)s->st.stride;
    }
    case NS_TYPE_UNION: {
        // A union slot must fit its largest member.
        ns_symbol *s = &vm->symbols[ns_type_index(t)];
        i32 max = 0;
        for (szt i = 0, l = ns_array_length(s->un.members); i < l; ++i) {
            i32 ms = ns_type_size(vm, s->un.members[i]);
            if (ms < 0) return -1;
            if (ms > max) max = ms;
        }
        return max;
    }
    case NS_TYPE_ENUM:
        return ns_type_size(vm, ns_enum_underlying_type(vm, t));
    default:
        break;
    }
    return -1;
}

void ns_vm_push_symbol_global(ns_vm *vm, ns_symbol r) {
    ns_array_push(vm->symbols, r);
    vm->symbol_gen++;
}

i32 ns_vm_push_symbol_local(ns_vm *vm, ns_symbol r) {
    i32 i = ns_array_length(vm->symbol_stack);
    ns_array_push(vm->symbol_stack, r);
    return i;
}

i32 ns_vm_push_string(ns_vm *vm, ns_str s) {
    i32 i = ns_array_length(vm->str_list);
    i8 *data = (i8 *)ns_buffer_alloc(sizeof(i8), (szt)s.len + 1, ns_type_i8);
    if (data) {
        if (s.len > 0) memcpy(data, s.data, (szt)s.len);
        data[s.len] = '\0';
        ns_buffer_header(data)->len = (szt)s.len;
    }
    ns_str str = (ns_str){.data = data, .len = s.len, .dynamic = false};
    ns_array_push(vm->str_list, str);
    return i;
}

ns_str ns_ops_name(ns_token_t op) {
    switch (op.type) {
    case NS_TOKEN_ADD_OP:
        if (ns_str_equals_STR(op.val, "+"))
            return ns_str_cstr("add");
        else
            return ns_str_cstr("sub");
    case NS_TOKEN_MUL_OP:
        if (ns_str_equals_STR(op.val, "*"))
            return ns_str_cstr("mul");
        else if (ns_str_equals_STR(op.val, "/"))
            return ns_str_cstr("div");
        else
            return ns_str_cstr("mod");
    case NS_TOKEN_LOGIC_OP:
        if (ns_str_equals_STR(op.val, "&&"))
            return ns_str_cstr("and");
        else
            return ns_str_cstr("or");
    case NS_TOKEN_SHIFT_OP:
        if (ns_str_equals_STR(op.val, "<<"))
            return ns_str_cstr("shl");
        else
            return ns_str_cstr("shr");
    case NS_TOKEN_REL_OP:
        if (ns_str_equals_STR(op.val, "<"))
            return ns_str_cstr("lt");
        else if (ns_str_equals_STR(op.val, "<="))
            return ns_str_cstr("le");
        else if (ns_str_equals_STR(op.val, ">"))
            return ns_str_cstr("gt");
        else if (ns_str_equals_STR(op.val, ">="))
            return ns_str_cstr("ge");
        return ns_str_null;
    default:
        return ns_str_null;
    }
}

i32 ns_struct_field_index(ns_symbol *st, ns_str s) {
    assert(st->type == NS_SYMBOL_STRUCT);
    ns_struct_field *fields = st->st.fields;
    for (i32 i = 0, l = ns_array_length(fields); i < l; i++) {
        if (ns_str_equals(fields[i].name, s)) {
            return i;
        }
    }
    return -1;
}

ns_bool ns_compound_arithmetic(ns_token_t op, ns_token_t *out) {
    if (op.type != NS_TOKEN_ASSIGN_OP || op.val.len < 2) return false;
    switch (op.val.data[0]) {
    case '+': case '-': op.type = NS_TOKEN_ADD_OP; break;
    case '*': case '/': case '%': op.type = NS_TOKEN_MUL_OP; break;
    case '<': case '>': op.type = NS_TOKEN_SHIFT_OP; break;
    case '&': case '|': case '^': op.type = NS_TOKEN_BITWISE_OP; break;
    default: return false;
    }
    op.val = ns_str_range(op.val.data, op.val.len - 1);
    *out = op;
    return true;
}

ns_str ns_ops_override_name(ns_str l, ns_str r, ns_token_t op) {
    ns_str op_name = ns_ops_name(op);
    if (ns_str_is_empty(op_name)) return ns_str_null;

    szt len = l.len + r.len + op_name.len + 3;
    i8* data = (i8*)ns_malloc(len);
    snprintf(data, len, "%.*s_%.*s_%.*s", l.len, l.data, op_name.len, op_name.data, r.len, r.data);
    data[len - 1] = '\0';
    return (ns_str){.data = data, .len = len - 1, .dynamic = 1};
}

ns_str ns_fn_overload_name(ns_str name, ns_str type_name) {
    if (ns_str_is_empty(name) || ns_str_is_empty(type_name)) return ns_str_null;
    szt len = (szt)name.len + 1 + (szt)type_name.len + 1;
    i8 *data = (i8 *)ns_malloc(len);
    snprintf(data, len, "%.*s_%.*s", name.len, name.data, type_name.len, type_name.data);
    data[len - 1] = '\0';
    return (ns_str){.data = data, .len = (i32)len - 1, .dynamic = 1};
}

static ns_bool ns_vm_fn_overload_matches(ns_symbol *fn, i32 arg_count, ns_type first_arg, ns_bool have_first) {
    if (!fn || fn->type != NS_SYMBOL_FN) return false;
    i32 n = (i32)ns_array_length(fn->fn.args);
    if (n != arg_count) return false;
    if (arg_count == 0 || !have_first) return true;
    ns_type at = fn->fn.args[0].val.t;
    return at.type == first_arg.type && ns_type_index(at) == ns_type_index(first_arg) &&
           ns_type_is_array(at) == ns_type_is_array(first_arg) &&
           ns_type_is_ref(at) == ns_type_is_ref(first_arg);
}

ns_symbol *ns_vm_find_fn_overload(ns_vm *vm, ns_str name, i32 arg_count, ns_type first_arg, ns_bool have_first) {
    ns_symbol *fn = ns_vm_find_symbol(vm, name, false);
    if (ns_vm_fn_overload_matches(fn, arg_count, first_arg, have_first)) return fn;
    if (have_first && !ns_type_is(first_arg, NS_TYPE_UNKNOWN)) {
        ns_str type_name = ns_vm_get_type_name(vm, first_arg);
        ns_str mangled = ns_fn_overload_name(name, type_name);
        if (!ns_str_is_empty(mangled)) {
            ns_symbol *over = ns_vm_find_symbol(vm, mangled, false);
            ns_str_free(mangled);
            if (ns_vm_fn_overload_matches(over, arg_count, first_arg, have_first)) return over;
        } else {
            ns_str_free(mangled);
        }
    }
    return ns_null;
}

ns_str ns_vm_get_type_name(ns_vm *vm, ns_type t) {
    ns_bool is_ref = ns_type_is_ref(t);
    switch (t.type)
    {
    case NS_TYPE_I8: return is_ref ? ns_str_cstr("ref_i8") : ns_str_cstr("i8");
    case NS_TYPE_U8: return is_ref ? ns_str_cstr("ref_u8") : ns_str_cstr("u8");
    case NS_TYPE_I16: return is_ref ? ns_str_cstr("ref_i16") : ns_str_cstr("i16");
    case NS_TYPE_U16: return is_ref ? ns_str_cstr("ref_u16") : ns_str_cstr("u16");
    case NS_TYPE_I32: return is_ref ? ns_str_cstr("ref_i32") : ns_str_cstr("i32");
    case NS_TYPE_U32: return is_ref ? ns_str_cstr("ref_u32") : ns_str_cstr("u32");
    case NS_TYPE_I64: return is_ref ? ns_str_cstr("ref_i64") : ns_str_cstr("i64");
    case NS_TYPE_U64: return is_ref ? ns_str_cstr("ref_u64") : ns_str_cstr("u64");
    case NS_TYPE_FP4: return is_ref ? ns_str_cstr("ref_fp4") : ns_str_cstr("fp4");
    case NS_TYPE_F32: return is_ref ? ns_str_cstr("ref_f32") : ns_str_cstr("f32");
    case NS_TYPE_F64: return is_ref ? ns_str_cstr("ref_f64") : ns_str_cstr("f64");
    case NS_TYPE_BOOL: return is_ref ? ns_str_cstr("ref_bool") : ns_str_cstr("bool");
    case NS_TYPE_TYPE: return is_ref ? ns_str_cstr("ref_type") : ns_str_cstr("type");
    case NS_TYPE_STRING: return ns_str_cstr("str");
    case NS_TYPE_ANY: return ns_str_cstr("any");
    case NS_TYPE_VOID: return ns_str_cstr("void");
    case NS_TYPE_FN:
    case NS_TYPE_STRUCT:
    case NS_TYPE_UNION:
    case NS_TYPE_ENUM:
    case NS_TYPE_DICT:
    case NS_TYPE_SET:
    case NS_TYPE_TASK: {
        u64 ti = ns_type_index(t);
        if (ti >= ns_array_length(vm->symbols)) {
            return ns_str_null;
        }
        return vm->symbols[ti].name;
    } break;
    default:
        return ns_str_cstr("unknown");
        break;
    }
    return ns_str_null;
}

// reverse search call_stack get last ns_call which callee type is NS_TYPE_FN rather than NS_TYPE_BLOCK
i32 ns_vm_get_last_call(ns_vm *vm) {
    i32 l = ns_array_length(vm->call_stack);
    for (i32 i = l - 1; i >= 0; --i) {
        ns_call *call = &vm->call_stack[i];
        ns_symbol *callee = call->callee;
        if (callee == ns_null || callee->type == NS_SYMBOL_FN) return i;
    }
    return -1;
}

void ns_vm_block_capture_symbol(ns_vm *vm, ns_symbol *bc, ns_symbol *s) {
    assert(bc->type == NS_SYMBOL_BLOCK);

    szt field_count = ns_array_length(bc->bc.st.fields);
    for (szt i = 0; i < field_count; ++i) {
        ns_struct_field *f = &bc->bc.st.fields[i];
        if (ns_str_equals(f->name, s->name)) {
            if (ns_type_match(vm, f->t, s->t)) {
                return;
            } else {
                assert(false); // type mismatch
            }
        }
    }

    ns_struct_field f = {.name = s->name, .t = s->t};
    ns_array_push(bc->bc.st.fields, f);
}

static u32 ns_name_hash(ns_str name) {
    u32 hash = 2166136261u;
    for (i32 i = 0; i < name.len && name.data[i]; ++i)
        hash = (hash ^ (u8)name.data[i]) * 16777619u;
    return hash;
}

// Global declarations append during a parse. Index only the new suffix,
// keeping indices valid across reallocations. Walk newest to oldest so the
// last match reproduces the two forward scans (current module first).
typedef struct ns_parse_names {
    i32 heads[4096];
    i32 *prev;
} ns_parse_names;

static ns_symbol *ns_vm_indexed_global(ns_vm *vm, ns_str name) {
    ns_parse_names *names = vm->parse_names;
    u32 mask = sizeof(names->heads) / sizeof(names->heads[0]) - 1;
    i32 count = (i32)ns_array_length(vm->symbols);
    for (i32 i = (i32)ns_array_length(names->prev); i < count; ++i) {
        u32 bucket = ns_name_hash(vm->symbols[i].name) & mask;
        ns_array_push(names->prev, names->heads[bucket]);
        names->heads[bucket] = i + 1;
    }
    ns_symbol *local = NULL, *first = NULL;
    for (i32 k = names->heads[ns_name_hash(name) & mask]; k; k = names->prev[k - 1]) {
        ns_symbol *sym = &vm->symbols[k - 1];
        if (!ns_str_equals(sym->name, name)) continue;
        first = sym;
        if (ns_str_equals(sym->lib, vm->lib)) local = sym;
    }
    return local ? local : first;
}

ns_symbol* ns_vm_find_symbol(ns_vm *vm, ns_str s, ns_bool capture) {
    i32 l = ns_vm_get_last_call(vm);
    ns_symbol *ret = ns_null;
    if (l >= 0) {
        ns_call *call = &vm->call_stack[l];
        i32 scope_top = call->scope_top;
        i32 symbol_top = vm->scope_stack[scope_top].symbol_top;
        i32 symbol_count = ns_array_length(vm->symbol_stack);

        i32 j = symbol_count - 1;
        for (; j >= symbol_top; --j) {
            if (ns_str_equals(vm->symbol_stack[j].name, s)) {
                ret = &vm->symbol_stack[j];
                break;
            }
        }

        if (capture && ret) {
            i32 t = (i32)ns_array_length(vm->call_stack) - 1;
            ns_call *top_call = &vm->call_stack[t];
            if (t > l && top_call->callee->type == NS_SYMBOL_BLOCK && j < top_call->arg_offset) {
                ns_vm_block_capture_symbol(vm, top_call->callee, ret);
            }
        }
        
        if (ret) return ret;
    }

    if (vm->parse_names) return ns_vm_indexed_global(vm, s);
    for (i32 i = 0, l = ns_array_length(vm->symbols); i < l; i++) {
        if (ns_str_equals(vm->symbols[i].name, s) && ns_str_equals(vm->symbols[i].lib, vm->lib)) {
            return &vm->symbols[i];
        }
    }

    for (i32 i = 0, l = ns_array_length(vm->symbols); i < l; i++) {
        if (ns_str_equals(vm->symbols[i].name, s)) {
            return &vm->symbols[i];
        }
    }
    return ns_null;
}

ns_type ns_vm_parse_generic_type(ns_token_t t) {
    ns_type ret = ns_type_encode(NS_TYPE_UNKNOWN, 0, false, false, true);
    switch (t.type) {
    case NS_TOKEN_TYPE: ret.type = NS_TYPE_TYPE; break;
    case NS_TOKEN_NIL: ret.type = NS_TYPE_NIL; break;
    case NS_TOKEN_TYPE_ANY: ret.type = NS_TYPE_ANY; break;
    case NS_TOKEN_TYPE_VOID: ret.type = NS_TYPE_VOID; break;
    case NS_TOKEN_TYPE_I8: ret.type = NS_TYPE_I8; break;
    case NS_TOKEN_TYPE_U8: ret.type = NS_TYPE_U8; break;
    case NS_TOKEN_TYPE_I16: ret.type = NS_TYPE_I16; break;
    case NS_TOKEN_TYPE_U16: ret.type = NS_TYPE_U16; break;
    case NS_TOKEN_TYPE_BOOL: ret.type = NS_TYPE_BOOL; break;
    case NS_TOKEN_TYPE_I32: ret.type = NS_TYPE_I32; break;
    case NS_TOKEN_TYPE_U32: ret.type = NS_TYPE_U32; break;
    case NS_TOKEN_TYPE_I64: ret.type = NS_TYPE_I64; break;
    case NS_TOKEN_TYPE_U64: ret.type = NS_TYPE_U64; break;
    case NS_TOKEN_TYPE_FP4: ret.type = NS_TYPE_FP4; break;
    case NS_TOKEN_TYPE_F32: ret.type = NS_TYPE_F32; break;
    case NS_TOKEN_TYPE_F64: ret.type = NS_TYPE_F64; break;
    case NS_TOKEN_TYPE_STR: ret.type = NS_TYPE_STRING; break;
    default:
        break;
    }
    return ret;
}

ns_return_type ns_vm_parse_type_by_token(ns_vm *vm, ns_token_t t, ns_code_loc loc) {
    ns_type type = ns_vm_parse_generic_type(t);
    if (type.type != NS_TYPE_UNKNOWN) return ns_return_ok(type, type);

    ns_symbol *r = ns_vm_find_symbol(vm, t.val, true);
    if (!r) {
        return ns_return_error(type, loc, NS_ERR_SYNTAX, "unknown type.");
    }

    switch (r->type) {
    case NS_SYMBOL_VALUE:
        return ns_return_ok(type, r->val.t);
    case NS_SYMBOL_FN:
        return ns_return_ok(type, r->fn.fn.t);
    case NS_SYMBOL_STRUCT:
        return ns_return_ok(type, r->st.st.t);
    case NS_SYMBOL_TYPE: // type alias resolves to its underlying type
        return ns_return_ok(type, r->val.t);
    case NS_SYMBOL_UNION:
        return ns_return_ok(type, r->un.t);
    case NS_SYMBOL_ENUM:
        return ns_return_ok(type, r->en.t);
    case NS_SYMBOL_CONTAINER: // interned container types (dict/set/task) usable by name, e.g. `task`
        return ns_return_ok(type, r->ct.t);
    default: {
        return ns_return_error(type, loc, NS_ERR_SYNTAX, "unknown symbol.");
    } break;
    }
}

ns_return_type ns_vm_parse_type(ns_vm *vm, ns_ast_ctx *ctx, ns_ast_t *n) {
    ns_token_t t;
    ns_bool is_ref = false;
    if (n->type == NS_AST_PROGRAM) {
        return ns_return_ok(type, ns_type_infer);
    } else if (n->type == NS_AST_TYPE_LABEL) {
        t = n->type_label.name;
        is_ref = n->type_label.is_ref;
    } else if (n->type == NS_AST_CAST_EXPR) {
        t = n->cast_expr.type;
    } else {
        return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_SYNTAX, "unknown ast type.");
    }

    // Array-ness of a type label (e.g. `[i32]`, `[Tok]`) must be carried onto
    // the resolved type. Both the generic (primitive) and by-token (named)
    // paths below honor it; without this, array parameters lose their array
    // flag and indexing them fails to type-check.
    ns_bool is_array = (n->type == NS_AST_TYPE_LABEL) ? n->type_label.is_array : false;
    ns_bool is_dict = (n->type == NS_AST_TYPE_LABEL) ? n->type_label.is_dict : false;
    ns_bool is_set = (n->type == NS_AST_TYPE_LABEL) ? n->type_label.is_set : false;

    if (is_dict) {
        ns_return_type key_ret = ns_vm_parse_type(vm, ctx, &ctx->nodes[n->type_label.key]);
        if (ns_return_is_error(key_ret)) return key_ret;
        ns_return_type val_ret = ns_vm_parse_type(vm, ctx, &ctx->nodes[n->type_label.val]);
        if (ns_return_is_error(val_ret)) return val_ret;
        ns_type dict_t = ns_vm_intern_container_type(vm, NS_TYPE_DICT, key_ret.r, val_ret.r);
        return ns_return_ok(type, ns_type_set_ref(dict_t, is_ref));
    }

    if (is_set) {
        ns_return_type elem_ret = ns_vm_parse_type(vm, ctx, &ctx->nodes[n->type_label.elem]);
        if (ns_return_is_error(elem_ret)) return elem_ret;
        ns_type set_t = ns_vm_intern_container_type(vm, NS_TYPE_SET, elem_ret.r, ns_type_void);
        return ns_return_ok(type, ns_type_set_ref(set_t, is_ref));
    }

    if (is_array && n->type_label.elem != 0) {
        ns_return_type elem_ret = ns_vm_parse_type(vm, ctx, &ctx->nodes[n->type_label.elem]);
        if (ns_return_is_error(elem_ret)) return elem_ret;
        ns_type rt = ns_type_set_ref(elem_ret.r, is_ref || ns_type_is_ref(elem_ret.r));
        rt.array = true;
        rt.stack = true;
        return ns_return_ok(type, rt);
    }

    ns_type ret = ns_vm_parse_generic_type(t);
    if (ret.type != NS_TYPE_UNKNOWN) {
        if (is_array) { ret.array = true; ret.stack = true; }
        return ns_return_ok(type, ns_type_set_ref(ret, is_ref));
    }

    ns_return_type ret_t = ns_vm_parse_type_by_token(vm, t, ns_ast_state_loc(ctx, n->state));
    if (ns_return_is_error(ret_t)) return ns_return_change_type(type, ret_t);
    ns_type rt = ns_type_set_ref(ret_t.r, is_ref);
    if (is_array) { rt.array = true; rt.stack = true; }
    return ns_return_ok(type, rt);
}

ns_return_void ns_vm_parse_name(ns_vm *vm, ns_ast_ctx *ctx) {
    ns_bool main_mod = vm->lib.len == 0 || ns_str_equals(vm->lib, ns_str_cstr("main"));
    for (i32 i = ctx->section_begin, l = ctx->section_end; i < l; ++i) {
        i32 s = ctx->sections[i];
        ns_ast_t *n = &ctx->nodes[s];
        i32 symbol_index = ns_array_length(vm->symbols);
        switch (n->type)
        {
        case NS_AST_FN_DEF: {
            if (!main_mod && ns_str_equals_STR(n->fn_def.name.val, "main")) continue; // skip main in lib
            ns_symbol fn = (ns_symbol){.type = NS_SYMBOL_FN, .fn = {.ast = s, .body = n->fn_def.body, .ctx = ctx}, .lib =  vm->lib };
            fn.fn.fn.t = ns_type_encode(NS_TYPE_FN, symbol_index, n->fn_def.is_ref, false, true);
            fn.name = n->fn_def.name.val;
            ns_vm_push_symbol_global(vm, fn);
        } break;

        case NS_AST_OP_FN_DEF: {
            ns_symbol fn = (ns_symbol){.type = NS_SYMBOL_FN, .fn = {.ast = s, .body = n->ops_fn_def.body, .ctx = ctx}, .lib =  vm->lib};
            fn.fn.fn.t = ns_type_encode(NS_TYPE_FN, symbol_index, n->ops_fn_def.is_ref, false, true);
            ns_ast_t l = ctx->nodes[n->ops_fn_def.left];
            ns_ast_t r = ctx->nodes[n->ops_fn_def.right];

            ns_str l_type = ctx->nodes[l.arg.type].type_label.name.val;
            ns_str r_type = ctx->nodes[r.arg.type].type_label.name.val;

            fn.name = ns_ops_override_name(l_type, r_type, n->ops_fn_def.ops);
            if (ns_str_is_empty(fn.name)) {
                return ns_return_error(void, ns_ast_state_loc(ctx, n->state), NS_ERR_SYNTAX, "unknown ops override.");
            }

            ns_vm_push_symbol_global(vm, fn);
        } break;

        case NS_AST_STRUCT_DEF: {
            ns_symbol st = (ns_symbol){.type = NS_SYMBOL_STRUCT, .st = {.ast = s }, .lib = vm->lib};
            st.st.st.t = ns_type_encode(NS_TYPE_STRUCT, symbol_index, 0, false, true);
            st.name = n->struct_def.name.val;
            ns_vm_push_symbol_global(vm, st);
        } break;

        case NS_AST_ENUM_DEF: {
            ns_symbol en = (ns_symbol){.type = NS_SYMBOL_ENUM, .lib = vm->lib,
                                       .en = {.ast = s}};
            en.name = n->enum_def.name.val;
            en.en.t = ns_type_encode(NS_TYPE_ENUM, symbol_index, 0, false, true);
            ns_vm_push_symbol_global(vm, en);
        } break;

        default:
            break;
        }
    }
    return ns_return_ok_void;
}

static ns_bool ns_enum_type_signed(ns_type t) {
    return ns_type_is(t, NS_TYPE_I8) || ns_type_is(t, NS_TYPE_I16) ||
           ns_type_is(t, NS_TYPE_I32) || ns_type_is(t, NS_TYPE_I64);
}

static i32 ns_enum_type_bits(ns_type t) {
    if (ns_type_is(t, NS_TYPE_I8) || ns_type_is(t, NS_TYPE_U8)) return 8;
    if (ns_type_is(t, NS_TYPE_I16) || ns_type_is(t, NS_TYPE_U16)) return 16;
    if (ns_type_is(t, NS_TYPE_I32) || ns_type_is(t, NS_TYPE_U32)) return 32;
    if (ns_type_is(t, NS_TYPE_I64) || ns_type_is(t, NS_TYPE_U64)) return 64;
    return 0;
}

typedef struct ns_i128 {
    u64 lo;
    u64 hi;
} ns_i128;

static ns_i128 ns_i128_from_u64(u64 v) { return (ns_i128){v, 0}; }
static ns_i128 ns_i128_from_i64(i64 v) { return (ns_i128){(u64)v, v < 0 ? UINT64_MAX : 0}; }
static ns_bool ns_i128_is_zero(ns_i128 a) { return a.lo == 0 && a.hi == 0; }
static ns_bool ns_i128_is_neg(ns_i128 a) { return (a.hi >> 63) != 0; }

static ns_i128 ns_i128_not(ns_i128 a) { return (ns_i128){~a.lo, ~a.hi}; }
static ns_i128 ns_i128_and(ns_i128 a, ns_i128 b) { return (ns_i128){a.lo & b.lo, a.hi & b.hi}; }
static ns_i128 ns_i128_or(ns_i128 a, ns_i128 b) { return (ns_i128){a.lo | b.lo, a.hi | b.hi}; }
static ns_i128 ns_i128_xor(ns_i128 a, ns_i128 b) { return (ns_i128){a.lo ^ b.lo, a.hi ^ b.hi}; }

static ns_i128 ns_i128_add_raw(ns_i128 a, ns_i128 b) {
    u64 lo = a.lo + b.lo;
    u64 c = lo < a.lo ? 1 : 0;
    return (ns_i128){lo, a.hi + b.hi + c};
}

static ns_i128 ns_i128_neg(ns_i128 a) {
    return ns_i128_add_raw(ns_i128_not(a), ns_i128_from_u64(1));
}

static ns_i128 ns_i128_sub_raw(ns_i128 a, ns_i128 b) {
    return ns_i128_add_raw(a, ns_i128_neg(b));
}

static ns_bool ns_i128_add_ovf(ns_i128 a, ns_i128 b, ns_i128 *out) {
    ns_i128 r = ns_i128_add_raw(a, b);
    ns_bool sa = ns_i128_is_neg(a), sb = ns_i128_is_neg(b), sr = ns_i128_is_neg(r);
    *out = r;
    return sa == sb && sr != sa;
}

static ns_bool ns_i128_sub_ovf(ns_i128 a, ns_i128 b, ns_i128 *out) {
    ns_i128 r = ns_i128_sub_raw(a, b);
    ns_bool sa = ns_i128_is_neg(a), sb = ns_i128_is_neg(b), sr = ns_i128_is_neg(r);
    *out = r;
    return sa != sb && sr != sa;
}

static i32 ns_u128_cmp(ns_i128 a, ns_i128 b) {
    if (a.hi != b.hi) return a.hi < b.hi ? -1 : 1;
    if (a.lo != b.lo) return a.lo < b.lo ? -1 : 1;
    return 0;
}

static i32 ns_i128_cmp(ns_i128 a, ns_i128 b) {
    ns_bool na = ns_i128_is_neg(a), nb = ns_i128_is_neg(b);
    if (na != nb) return na ? -1 : 1;
    return ns_u128_cmp(a, b);
}

static ns_i128 ns_i128_shl(ns_i128 a, i32 shift) {
    if (shift <= 0) return a;
    if (shift >= 128) return (ns_i128){0, 0};
    if (shift >= 64) return (ns_i128){0, a.lo << (shift - 64)};
    return (ns_i128){a.lo << shift, (a.hi << shift) | (a.lo >> (64 - shift))};
}

static ns_i128 ns_i128_shr_arith(ns_i128 a, i32 shift) {
    if (shift <= 0) return a;
    u64 sign = ns_i128_is_neg(a) ? UINT64_MAX : 0;
    if (shift >= 128) return (ns_i128){sign, sign};
    if (shift >= 64) return (ns_i128){(u64)((i64)a.hi >> (shift - 64)), sign};
    return (ns_i128){(a.lo >> shift) | (a.hi << (64 - shift)), (u64)((i64)a.hi >> shift)};
}

static ns_bool ns_u128_mul_64(u64 a, u64 b, u64 *lo_out, u64 *hi_out) {
    u64 a0 = a & 0xffffffffULL, a1 = a >> 32;
    u64 b0 = b & 0xffffffffULL, b1 = b >> 32;
    u64 p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;
    u64 mid = (p00 >> 32) + (p01 & 0xffffffffULL) + (p10 & 0xffffffffULL);
    *lo_out = (p00 & 0xffffffffULL) | (mid << 32);
    *hi_out = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
    return true;
}

static ns_bool ns_u128_mul_ovf(ns_i128 a, ns_i128 b, ns_i128 *out) {
    u64 p00_lo = 0, p00_hi = 0, p01_lo = 0, p01_hi = 0, p10_lo = 0, p10_hi = 0;
    ns_u128_mul_64(a.lo, b.lo, &p00_lo, &p00_hi);
    ns_u128_mul_64(a.lo, b.hi, &p01_lo, &p01_hi);
    ns_u128_mul_64(a.hi, b.lo, &p10_lo, &p10_hi);
    ns_bool ovf = (a.hi != 0 && b.hi != 0) || p01_hi != 0 || p10_hi != 0;
    u64 hi = p00_hi + p01_lo;
    if (hi < p00_hi) ovf = true;
    u64 hi2 = hi + p10_lo;
    if (hi2 < hi) ovf = true;
    *out = (ns_i128){p00_lo, hi2};
    return ovf;
}

static ns_bool ns_i128_mul_ovf(ns_i128 a, ns_i128 b, ns_i128 *out) {
    ns_bool na = ns_i128_is_neg(a), nb = ns_i128_is_neg(b);
    ns_i128 ua = na ? ns_i128_neg(a) : a;
    ns_i128 ub = nb ? ns_i128_neg(b) : b;
    ns_i128 prod = {0, 0};
    ns_bool ovf = ns_u128_mul_ovf(ua, ub, &prod);
    if (na != nb) {
        ns_i128 min_mag = {0, 1ULL << 63};
        if (ns_u128_cmp(prod, min_mag) > 0) ovf = true;
        *out = ns_i128_neg(prod);
    } else {
        if (prod.hi >> 63) ovf = true;
        *out = prod;
    }
    return ovf;
}

static void ns_u128_divmod(ns_i128 num, ns_i128 den, ns_i128 *q_out, ns_i128 *r_out) {
    ns_i128 q = {0, 0}, r = {0, 0};
    for (i32 i = 127; i >= 0; --i) {
        r = ns_i128_shl(r, 1);
        u64 bit = i >= 64 ? ((num.hi >> (i - 64)) & 1ULL) : ((num.lo >> i) & 1ULL);
        r.lo |= bit;
        if (ns_u128_cmp(r, den) >= 0) {
            r = ns_i128_sub_raw(r, den);
            if (i >= 64) q.hi |= 1ULL << (i - 64);
            else q.lo |= 1ULL << i;
        }
    }
    if (q_out) *q_out = q;
    if (r_out) *r_out = r;
}

static void ns_i128_divmod(ns_i128 a, ns_i128 b, ns_i128 *q_out, ns_i128 *r_out) {
    ns_bool na = ns_i128_is_neg(a), nb = ns_i128_is_neg(b);
    ns_i128 ua = na ? ns_i128_neg(a) : a;
    ns_i128 ub = nb ? ns_i128_neg(b) : b;
    ns_i128 q = {0, 0}, r = {0, 0};
    ns_u128_divmod(ua, ub, &q, &r);
    if (na != nb) q = ns_i128_neg(q);
    if (na) r = ns_i128_neg(r);
    if (q_out) *q_out = q;
    if (r_out) *r_out = r;
}

static ns_i128 ns_enum_literal(ns_str s) {
    i32 i = 0;
    i32 base = 10;
    if (s.len >= 2 && s.data[0] == '0') {
        if (s.data[1] == 'x' || s.data[1] == 'X') { base = 16; i = 2; }
        else if (s.data[1] == 'b' || s.data[1] == 'B') { base = 2; i = 2; }
        else if (s.data[1] == 'o' || s.data[1] == 'O') { base = 8; i = 2; }
    }
    ns_i128 out = {0, 0};
    ns_i128 b = ns_i128_from_u64((u64)base);
    for (; i < s.len; ++i) {
        i32 d = -1;
        i8 c = s.data[i];
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        if (d < 0 || d >= base) break; // numeric suffix begins here
        ns_i128 next = {0, 0};
        ns_u128_mul_ovf(out, b, &next);
        out = ns_i128_add_raw(next, ns_i128_from_u64((u64)d));
    }
    return out;
}

static ns_i128 ns_enum_member_signed_value(ns_enum_symbol *en, u64 bits) {
    i32 width = ns_enum_type_bits(en->underlying);
    if (!ns_enum_type_signed(en->underlying) || width == 64) return ns_i128_from_i64((i64)bits);
    u64 sign = 1ULL << (width - 1);
    u64 mask = (1ULL << width) - 1;
    bits &= mask;
    return (bits & sign) ? ns_i128_from_i64((i64)(bits | ~mask)) : ns_i128_from_u64(bits);
}

static ns_bool ns_enum_const_expr(ns_ast_ctx *ctx, ns_enum_symbol *en, i32 ast,
                                  ns_i128 *out, ns_code_loc *err_loc, const_str *err_msg) {
    ns_ast_t *n = &ctx->nodes[ast];
    if (n->type == NS_AST_EXPR) return ns_enum_const_expr(ctx, en, n->expr.body, out, err_loc, err_msg);
    if (n->type == NS_AST_PRIMARY_EXPR) {
        ns_token_t token = n->primary_expr.token;
        if (token.type == NS_TOKEN_INT_LITERAL) {
            *out = ns_enum_literal(token.val);
            return true;
        }
        if (token.type == NS_TOKEN_IDENTIFIER) {
            i32 member = -1;
            for (i32 i = 0, l = (i32)ns_array_length(en->members); i < l; ++i) {
                if (ns_str_equals(en->members[i].name, token.val)) { member = i; break; }
            }
            if (member >= 0) {
                *out = ns_enum_type_signed(en->underlying)
                    ? ns_enum_member_signed_value(en, en->members[member].value)
                    : ns_i128_from_u64(en->members[member].value);
                return true;
            }
            *err_loc = ns_ast_state_loc(ctx, n->state);
            *err_msg = "enum constant expression may only reference preceding members.";
            return false;
        }
    }
    if (n->type == NS_AST_UNARY_EXPR) {
        ns_i128 v;
        if (!ns_enum_const_expr(ctx, en, n->unary_expr.expr, &v, err_loc, err_msg)) return false;
        if (ns_str_equals_STR(n->unary_expr.op.val, "-")) { *out = ns_i128_neg(v); return true; }
        if (ns_str_equals_STR(n->unary_expr.op.val, "~")) { *out = ns_i128_not(v); return true; }
    }
    if (n->type == NS_AST_BINARY_EXPR) {
        ns_i128 l, r;
        if (!ns_enum_const_expr(ctx, en, n->binary_expr.left, &l, err_loc, err_msg) ||
            !ns_enum_const_expr(ctx, en, n->binary_expr.right, &r, err_loc, err_msg)) return false;
        ns_str op = n->binary_expr.op.val;
        if (ns_str_equals_STR(op, "+")) { if (ns_i128_add_ovf(l, r, out)) goto overflow; return true; }
        if (ns_str_equals_STR(op, "-")) { if (ns_i128_sub_ovf(l, r, out)) goto overflow; return true; }
        if (ns_str_equals_STR(op, "*")) { if (ns_i128_mul_ovf(l, r, out)) goto overflow; return true; }
        if (ns_str_equals_STR(op, "/") || ns_str_equals_STR(op, "%")) {
            if (ns_i128_is_zero(r)) {
                *err_loc = ns_ast_state_loc(ctx, n->state);
                *err_msg = "division by zero in enum constant expression.";
                return false;
            }
            ns_i128 q = {0, 0}, rem = {0, 0};
            ns_i128_divmod(l, r, &q, &rem);
            *out = ns_str_equals_STR(op, "/") ? q : rem;
            return true;
        }
        if (ns_str_equals_STR(op, "<<") || ns_str_equals_STR(op, ">>")) {
            if (ns_i128_is_neg(r) || r.hi != 0 || r.lo >= 128) {
                *err_loc = ns_ast_state_loc(ctx, n->state);
                *err_msg = "invalid shift in enum constant expression.";
                return false;
            }
            *out = ns_str_equals_STR(op, "<<") ? ns_i128_shl(l, (i32)r.lo) : ns_i128_shr_arith(l, (i32)r.lo);
            return true;
        }
        if (ns_str_equals_STR(op, "&")) { *out = ns_i128_and(l, r); return true; }
        if (ns_str_equals_STR(op, "|")) { *out = ns_i128_or(l, r); return true; }
        if (ns_str_equals_STR(op, "^")) { *out = ns_i128_xor(l, r); return true; }
    }

    *err_loc = ns_ast_state_loc(ctx, n->state);
    *err_msg = "invalid enum constant expression.";
    return false;

overflow:
    *err_loc = ns_ast_state_loc(ctx, n->state);
    *err_msg = "overflow in enum constant expression.";
    return false;
}

static ns_bool ns_enum_value_fits(ns_type t, ns_i128 value) {
    i32 bits = ns_enum_type_bits(t);
    if (bits == 0) return false;
    if (ns_enum_type_signed(t)) {
        ns_i128 min = ns_i128_neg(ns_i128_shl(ns_i128_from_u64(1), bits - 1));
        ns_i128 max = ns_i128_sub_raw(ns_i128_shl(ns_i128_from_u64(1), bits - 1), ns_i128_from_u64(1));
        return ns_i128_cmp(value, min) >= 0 && ns_i128_cmp(value, max) <= 0;
    }
    ns_i128 max = bits == 64 ? ns_i128_from_u64(UINT64_MAX)
                             : ns_i128_sub_raw(ns_i128_shl(ns_i128_from_u64(1), bits), ns_i128_from_u64(1));
    return !ns_i128_is_neg(value) && ns_u128_cmp(value, max) <= 0;
}

ns_return_void ns_vm_parse_enum_def(ns_vm *vm, ns_ast_ctx *ctx) {
    for (i32 si = 0, sl = (i32)ns_array_length(vm->symbols); si < sl; ++si) {
        ns_symbol *sym = &vm->symbols[si];
        if (sym->type != NS_SYMBOL_ENUM || sym->parsed) continue;
        ns_ast_t *def = &ctx->nodes[sym->en.ast];
        ns_type underlying = ns_vm_parse_generic_type(def->enum_def.underlying);
        if (ns_enum_type_bits(underlying) == 0) {
            return ns_return_error(void, ns_ast_state_loc(ctx, def->state), NS_ERR_SYNTAX,
                                   "enum underlying type must be an integer type.");
        }
        sym->en.underlying = underlying;

        i32 member_ast = def->next;
        ns_i128 previous = ns_i128_from_i64(-1);
        for (i32 mi = 0; mi < def->enum_def.count; ++mi) {
            ns_ast_t *member = &ctx->nodes[member_ast];
            if (ns_enum_member_index(sym, member->enum_member.name.val) >= 0) {
                return ns_return_error(void, ns_ast_state_loc(ctx, member->state), NS_ERR_SYNTAX,
                                       "duplicate enum member name.");
            }

            ns_i128 value = ns_i128_add_raw(previous, ns_i128_from_u64(1));
            if (member->enum_member.expr) {
                ns_code_loc error_loc = ns_ast_state_loc(ctx, member->state);
                const_str error_msg = "invalid enum constant expression.";
                if (!ns_enum_const_expr(ctx, &sym->en, member->enum_member.expr,
                                        &value, &error_loc, &error_msg)) {
                    return ns_return_error(void, error_loc, NS_ERR_SYNTAX, error_msg);
                }
            }
            if (!ns_enum_value_fits(underlying, value)) {
                return ns_return_error(void, ns_ast_state_loc(ctx, member->state), NS_ERR_SYNTAX,
                                       "enum member value is outside its underlying type range.");
            }
            u64 bits = value.lo;
            for (i32 i = 0, l = (i32)ns_array_length(sym->en.members); i < l; ++i) {
                if (sym->en.members[i].value == bits) {
                    return ns_return_error(void, ns_ast_state_loc(ctx, member->state), NS_ERR_SYNTAX,
                                           "duplicate enum member value.");
                }
            }
            ns_array_push(sym->en.members, ((ns_enum_member){.name = member->enum_member.name.val,
                                                             .value = bits}));
            previous = value;
            member_ast = member->next;
        }
        sym->parsed = true;
    }
    return ns_return_ok_void;
}

// Slots store symbol indices plus one. Only finalized names enter the set.
static ns_bool ns_record_fn_name(ns_vm *vm, i32 *slots, szt mask, i32 index) {
    ns_str name = vm->symbols[index].name;
    szt pos = ns_name_hash(name) & mask;
    while (slots[pos]) {
        if (ns_str_equals(vm->symbols[slots[pos] - 1].name, name)) return false;
        pos = (pos + 1) & mask;
    }
    slots[pos] = index + 1;
    return true;
}

ns_return_void ns_vm_parse_fn_def_type(ns_vm *vm, ns_ast_ctx *ctx) {
    ns_bool main_mod = vm->lib.len == 0 || ns_str_equals(vm->lib, ns_str_cstr("main"));
    for (i32 i = vm->symbol_top, l = ns_array_length(vm->symbols); i < l; ++i) {
        ns_symbol *fn = &vm->symbols[i];
        if (fn->type != NS_SYMBOL_FN || fn->parsed) continue;
        ns_ast_t *n = &ctx->nodes[fn->fn.ast];
        if (!main_mod && ns_str_equals_STR(n->fn_def.name.val, "main")) continue; // skip main in lib

        fn->fn.fn.t = ns_type_encode(NS_TYPE_FN, i, 0, false, true);
        if (n->type == NS_AST_FN_DEF) {
            ns_ast_t *ret_type = &ctx->nodes[n->fn_def.ret];
            ns_return_type ret = ns_vm_parse_type(vm, ctx, ret_type);
            if (ns_return_is_error(ret)) return ns_return_change_type(void, ret);
            fn->fn.ret = ns_type_set_mut(ret.r, true);
            fn->fn.fn_type = n->fn_def.type; // async fns spawn a task per call

            fn->fn.arg_required = n->fn_def.arg_required;
            ns_array_set_length(fn->fn.args, n->fn_def.arg_count);
            ns_ast_t *arg = n;
            for (i32 i = 0, l = n->fn_def.arg_count; i < l; i++) {
                arg = &ctx->nodes[arg->next];
                ns_symbol arg_record = (ns_symbol){.type = NS_SYMBOL_VALUE};
                arg_record.name = arg->arg.name.val;

                ns_ast_t *arg_type = &ctx->nodes[arg->arg.type];
                ns_return_type ret_t = ns_vm_parse_type(vm, ctx, arg_type);
                if (ns_return_is_error(ret_t)) return ns_return_change_type(void, ret_t);

                arg_record.val.t = ret_t.r;
                fn->fn.args[i] = arg_record;
            }
        } else if (n->type == NS_AST_OP_FN_DEF) {
            ns_ast_t *l = &ctx->nodes[n->ops_fn_def.left];
            ns_ast_t *r = &ctx->nodes[n->ops_fn_def.right];
            ns_ast_t *ret_type = &ctx->nodes[n->ops_fn_def.ret];
            ns_return_type ret = ns_vm_parse_type(vm, ctx, ret_type);
            if (ns_return_is_error(ret)) return ns_return_change_type(void, ret);
            fn->fn.ret = ns_type_set_mut(ret.r, true);
            fn->fn.arg_required = n->ops_fn_def.arg_required; // TODO, for single arg ops fn, ast arg_required as 1

            ns_array_set_length(fn->fn.args, 2);
            ns_symbol l_arg = (ns_symbol){.type = NS_SYMBOL_VALUE};
            l_arg.name = l->arg.name.val;
            ns_ast_t *l_type = &ctx->nodes[l->arg.type];
            ret = ns_vm_parse_type(vm, ctx, l_type);
            if (ns_return_is_error(ret)) return ns_return_change_type(void, ret);
            l_arg.val.t = ret.r;
            fn->fn.args[0] = l_arg;

            ns_symbol r_arg = (ns_symbol){.type = NS_SYMBOL_VALUE};
            r_arg.name = r->arg.name.val;

            ns_ast_t *r_type = &ctx->nodes[r->arg.type];
            ret = ns_vm_parse_type(vm, ctx, r_type);
            if (ns_return_is_error(ret)) return ns_return_change_type(void, ret);
            r_arg.val.t = ret.r;
            fn->fn.args[1] = r_arg;
        } else {
            return ns_return_error(void, ns_ast_state_loc(ctx, n->state), NS_ERR_SYNTAX, "unknown fn def type");
        }
    }

    // A later `fn` with the same name is stored as `name_FirstArgType` so
    // `length(float2)` can coexist with `length(float3)`. The first definition
    // keeps the bare name. `ref fn` FFI symbols keep their exported name.
    i32 n_syms = (i32)ns_array_length(vm->symbols);
    if (vm->symbol_top >= n_syms) return ns_return_ok_void;
    szt capacity = 2;
    while (capacity / 2 < (szt)n_syms) capacity *= 2;
    i32 *slots = ns_malloc(capacity * sizeof(*slots));
    memset(slots, 0, capacity * sizeof(*slots));
    for (i32 i = 0; i < n_syms; ++i) {
        ns_symbol *fn = &vm->symbols[i];
        if (fn->type != NS_SYMBOL_FN) continue;
        if (ns_record_fn_name(vm, slots, capacity - 1, i) || i < vm->symbol_top) continue;
        ns_ast_t *n = &ctx->nodes[fn->fn.ast];
        if (n->type != NS_AST_FN_DEF || n->fn_def.is_ref) continue;
        if (ns_str_equals_STR(fn->name, "main")) continue;
        if ((i32)ns_array_length(fn->fn.args) < 1) continue;
        if (ns_type_is(fn->fn.args[0].val.t, NS_TYPE_UNKNOWN)) continue;
        ns_str type_name = ns_vm_get_type_name(vm, fn->fn.args[0].val.t);
        ns_str mangled = ns_fn_overload_name(fn->name, type_name);
        if (!ns_str_is_empty(mangled)) {
            fn->name = mangled;
            ns_parse_names *names = vm->parse_names;
            if (names && i < (i32)ns_array_length(names->prev)) {
                memset(names->heads, 0, sizeof(names->heads));
                ns_array_set_length(names->prev, 0);
            }
            ns_record_fn_name(vm, slots, capacity - 1, i);
        } else ns_str_free(mangled);
    }
    ns_free(slots);
    return ns_return_ok_void;
}

static ns_return_void ns_vm_parse_fn_def_body(ns_vm *vm, ns_ast_ctx *ctx, ns_body_cache *cache) {
    ns_return_void ret;
    ns_bool main_mod = vm->lib.len == 0 || ns_str_equals(vm->lib, ns_str_cstr("main"));
    for (i32 i = 0, l = ns_array_length(vm->symbols); i < l; ++i) {
        ns_symbol *fn = &vm->symbols[i];
        if (fn->type != NS_SYMBOL_FN || fn->parsed) continue;
        ns_ast_t *n = &ctx->nodes[fn->fn.ast];
        if (!main_mod && ns_str_equals_STR(n->fn_def.name.val, "main")) continue; // skip main in lib

        i32 body = n->type == NS_AST_FN_DEF ? n->fn_def.body : n->ops_fn_def.body;
        ns_bool is_ref = n->type == NS_AST_FN_DEF ? n->fn_def.is_ref : n->ops_fn_def.is_ref;
        i32 previous_symbols = (i32)ns_array_length(vm->symbols);
        if (cache && !is_ref && cache->restore(cache->user, i)) {
            fn->fn.fn = (ns_value){.t = ns_type_encode(NS_TYPE_FN, i, false, false, true)};
            fn->parsed = true;
            continue;
        }
        // Parsing the body can push new global symbols (each block/closure
        // registers one), reallocating vm->symbols. Keep the call frame's
        // callee on a stable stack copy and re-fetch the symbol afterwards so
        // neither dangles across that growth.
        ns_symbol fn_sym = *fn;
        ns_call call = (ns_call){.callee = &fn_sym, .scope_top = ns_array_length(vm->scope_stack)};

        ns_array_push(vm->call_stack, call);
        ns_scope_enter(vm);

        for (i32 j = 0, l = ns_array_length(fn_sym.fn.args); j < l; ++j) {
            ns_symbol *arg = &fn_sym.fn.args[j];
            ns_vm_push_symbol_local(vm, *arg);
        }

        ret = ns_vm_parse_compound_stmt(vm, ctx, body);
        if (ns_return_is_error(ret)) return ret;
        
        ns_scope_exit(vm);
        (void)ns_array_pop(vm->call_stack);
        fn = &vm->symbols[i];
        // return stmts refine an inferred return type on the frame's stable
        // copy; carry it back to the registered symbol
        if (ns_type_is(fn->fn.ret, NS_TYPE_INFER)) fn->fn.ret = fn_sym.fn.ret;
        fn->fn.fn = (ns_value){.t = ns_type_encode(NS_TYPE_FN, i, is_ref, false, true) };
        fn->parsed = true;
        if (cache && !is_ref) cache->checked(cache->user, i, previous_symbols);
    }
    return ns_return_ok_void;
}

ns_return_void ns_vm_parse_type_def(ns_vm *vm, ns_ast_ctx *ctx) {
    for (i32 i = ctx->section_begin, l = ctx->section_end; i < l; ++i) {
        ns_ast_t *n = &ctx->nodes[ctx->sections[i]];
        if (n->type != NS_AST_TYPE_DEF)
            continue;
        ns_ast_t *t = &ctx->nodes[n->type_def.type];
        if (n->type_def.count > 1) { // union type: `type T = A | B | C`
            ns_symbol u = (ns_symbol){.type = NS_SYMBOL_UNION, .lib = vm->lib, .parsed = true};
            u.name = n->type_def.name.val;
            i32 index = ns_array_length(vm->symbols);
            u.un.t = ns_type_encode(NS_TYPE_UNION, index, 0, false, true);

            i32 member = n->type_def.type;
            for (i32 m = 0; m < n->type_def.count; ++m) {
                ns_ast_t *member_node = &ctx->nodes[member];
                ns_return_type ret = ns_vm_parse_type(vm, ctx, member_node);
                if (ns_return_is_error(ret)) return ns_return_change_type(void, ret);
                if (ret.r.type == NS_TYPE_UNKNOWN) {
                    return ns_return_error(void, ns_ast_state_loc(ctx, n->state), NS_ERR_SYNTAX, "union type with unknown member type.");
                }
                ns_array_push(u.un.members, ret.r);
                member = member_node->next;
            }

            ns_vm_push_symbol_global(vm, u);
        } else if (t->type_label.is_fn) { // if t is fn, create a new fn type
            ns_symbol fn = (ns_symbol){.type = NS_SYMBOL_FN, .fn = {.ast = n->type_def.type, .body = 0, .ctx = ctx}, .lib = vm->lib, .parsed = true};
            fn.name = n->type_def.name.val;

            ns_ast_t *arg = &ctx->nodes[n->type_def.type];
            fn.fn.arg_required = t->type_label.arg_count;
            ns_array_set_length(fn.fn.args, t->type_label.arg_count);
            for (i32 a = 0, an = t->type_label.arg_count; a < an; ++a) {
                // type def ignore arg name
                ns_symbol arg_record = (ns_symbol){.type = NS_SYMBOL_VALUE};
                ns_ast_t *arg_type = &ctx->nodes[arg->next];
                ns_return_type ret_t = ns_vm_parse_type(vm, ctx, arg_type);
                if (ns_return_is_error(ret_t)) return ns_return_change_type(void, ret_t);
                arg_record.val.t = ret_t.r;
                fn.fn.args[a] = arg_record;
                arg = &ctx->nodes[arg->next];
            }

            ns_ast_t *ret = &ctx->nodes[t->type_label.ret];
            ns_return_type ret_t = ns_vm_parse_type(vm, ctx, ret);
            if (ns_return_is_error(ret_t)) return ns_return_change_type(void, ret_t);
            if (ret_t.r.type == NS_TYPE_UNKNOWN) {
                return ns_return_error(void, ns_ast_state_loc(ctx, n->state), NS_ERR_SYNTAX, "typedef with unknown type.");
            }
            fn.fn.ret = ret_t.r;
            i32 index = ns_array_length(vm->symbols);
            fn.fn.fn = (ns_value){.t = ns_type_encode(NS_TYPE_FN, index, 0, false, true)};

            ns_vm_push_symbol_global(vm, fn);
        } else {
            ns_symbol type_sym = (ns_symbol){.type = NS_SYMBOL_TYPE, .lib = vm->lib};
            type_sym.name = n->type_def.name.val;
            ns_ast_t *type = &ctx->nodes[n->type_def.type];
            ns_return_type ret = ns_vm_parse_type(vm, ctx, type);
            if (ns_return_is_error(ret)) return ns_return_change_type(void, ret);
            if (ret.r.type == NS_TYPE_UNKNOWN) {
                return ns_return_error(void, ns_ast_state_loc(ctx, n->state), NS_ERR_SYNTAX, "typedef with unknown type.");
            }
            type_sym.val.t = ret.r;
            ns_vm_push_symbol_global(vm, type_sym);
        }
    }
    return ns_return_ok_void;
}

// Resolve all field types before computing offsets. A by-value child can
// follow its parent in the linked source. Arrays and references always
// occupy a handle, even if the referenced record is still pending.
ns_return_void ns_vm_parse_struct_def(ns_vm *vm, ns_ast_ctx *ctx) {
    i32 end = (i32)ns_array_length(vm->symbols);
    i32 pending = 0;
    for (i32 sid = 0; sid < end; ++sid) {
        ns_symbol *st = &vm->symbols[sid];
        if (st->type != NS_SYMBOL_STRUCT || st->parsed) continue;
        ns_ast_t *n = &ctx->nodes[st->st.ast];
        ns_array_set_length(st->st.fields, n->struct_def.count);
        st->st.stride = UINT64_MAX;
        ++pending;
        ns_ast_t *field = n;
        for (i32 i = 0; i < n->struct_def.count; ++i) {
            field = &ctx->nodes[field->next];
            ns_ast_t *type = &ctx->nodes[field->arg.type];
            ns_return_type ret = ns_vm_parse_type(vm, ctx, type);
            if (ns_return_is_error(ret)) return ns_return_change_type(void, ret);
            ns_type t = ret.r;
            if (type->type_label.is_array) {
                t.array = true;
                t.stack = true;
            }
            // Interning a field type can grow and relocate vm->symbols.
            st = &vm->symbols[sid];
            st->st.fields[i] = (ns_struct_field){.name = field->arg.name.val, .t = t};
        }
    }

    // Source-ordered definitions finish on the first pass. A zero-sized
    // record is complete, so only the sentinel denotes missing layout.
    while (pending > 0) {
        i32 before = pending;
        ns_ast_t *blocked = ns_null;
        for (i32 sid = 0; sid < end; ++sid) {
            ns_symbol *st = &vm->symbols[sid];
            if (st->type != NS_SYMBOL_STRUCT || st->st.stride != UINT64_MAX) continue;
            ns_ast_t *n = &ctx->nodes[st->st.ast];
            u64 offset = 0;
            i32 i = 0;
            for (; i < n->struct_def.count; ++i) {
                ns_struct_field *f = &st->st.fields[i];
                i32 size = ns_type_size(vm, f->t);
                if (size < 0) {
                    if (!ns_type_is(f->t, NS_TYPE_STRUCT) && !ns_type_is(f->t, NS_TYPE_UNION)) {
                        return ns_return_error(void, ns_ast_state_loc(ctx, n->state), NS_ERR_SYNTAX, "unknown field type.");
                    }
                    blocked = n;
                    break;
                }
                offset = ns_align(offset, (u64)size);
                if (offset + (u64)size > INT32_MAX) {
                    return ns_return_error(void, ns_ast_state_loc(ctx, n->state), NS_ERR_SYNTAX, "struct size exceeds the runtime limit.");
                }
                f->o = offset;
                f->s = (u64)size;
                offset += f->s;
            }
            if (i != n->struct_def.count) continue;
            st->st.stride = offset;
            --pending;
        }
        if (pending == before) {
            return ns_return_error(void, ns_ast_state_loc(ctx, blocked->state), NS_ERR_SYNTAX, "recursive struct value layout.");
        }
    }
    return ns_return_ok_void;
}

ns_return_void ns_vm_parse_struct_def_ref(ns_vm *vm, ns_ast_ctx *ctx) {
    for (i32 i = vm->symbol_top, l = ns_array_length(vm->symbols); i < l; ++i) {
        ns_symbol *st = &vm->symbols[i];
        if (st->type != NS_SYMBOL_STRUCT || st->parsed)
            continue;
        for (i32 j = 0, l = ns_array_length(st->st.fields); j < l; ++j) {
            ns_struct_field *f = &st->st.fields[j];
            if (!ns_type_is_ref(f->t) || ns_type_is_array(f->t) || !ns_type_is(f->t, NS_TYPE_STRUCT))
                continue;
            ns_str n = ns_vm_get_type_name(vm, f->t);
            ns_symbol *t = ns_vm_find_symbol(vm, n, false);
            if (!t || t->type == NS_SYMBOL_INVALID) {
                ns_ast_t *field = &ctx->nodes[st->st.ast];
                return ns_return_error(void, ns_ast_state_loc(ctx, field->state), NS_ERR_SYNTAX, "unknown ref type");
            }
        }
        st->parsed = true;
    }
    return ns_return_ok_void;
}

// `lit` is a compile-time binding, so its initializer must be closed over
// other compile-time values. Keeping this check syntactic makes the contract
// independent of the interpreter and safe for every code-generation backend.
static ns_bool ns_vm_lit_expr(ns_vm *vm, ns_ast_ctx *ctx, i32 i) {
    if (i <= 0) return false;
    ns_ast_t *n = &ctx->nodes[i];
    switch (n->type) {
    case NS_AST_EXPR:
        return ns_vm_lit_expr(vm, ctx, n->expr.body);
    case NS_AST_PRIMARY_EXPR: {
        ns_token_type t = n->primary_expr.token.type;
        if (t == NS_TOKEN_INT_LITERAL || t == NS_TOKEN_FLT_LITERAL ||
            t == NS_TOKEN_STR_LITERAL || t == NS_TOKEN_TRUE || t == NS_TOKEN_FALSE)
            return true;
        if (t == NS_TOKEN_TYPE || t == NS_TOKEN_TYPE_FP4 ||
            (t >= NS_TOKEN_TYPE_I8 && t <= NS_TOKEN_TYPE_VOID))
            return true;
        if (t == NS_TOKEN_IDENTIFIER) {
            ns_symbol *s = ns_vm_find_symbol(vm, n->primary_expr.token.val, false);
            return s && s->type == NS_SYMBOL_VALUE && s->is_lit;
        }
        return false;
    }
    case NS_AST_UNARY_EXPR:
        return ns_vm_lit_expr(vm, ctx, n->unary_expr.expr);
    case NS_AST_BINARY_EXPR:
        if (n->binary_expr.op.type == NS_TOKEN_ASSIGN || n->binary_expr.op.type == NS_TOKEN_ASSIGN_OP)
            return false;
        return ns_vm_lit_expr(vm, ctx, n->binary_expr.left) &&
               ns_vm_lit_expr(vm, ctx, n->binary_expr.right);
    case NS_AST_CAST_EXPR:
        return ns_vm_lit_expr(vm, ctx, n->cast_expr.expr);
    case NS_AST_MEMBER_EXPR: {
        // A qualified enum member is a literal value. Struct fields and
        // container metadata remain runtime expressions.
        ns_ast_t *left = &ctx->nodes[n->member_expr.left];
        while (left->type == NS_AST_EXPR) left = &ctx->nodes[left->expr.body];
        if (left->type != NS_AST_PRIMARY_EXPR || left->primary_expr.token.type != NS_TOKEN_IDENTIFIER)
            return false;
        ns_symbol *s = ns_vm_find_symbol(vm, left->primary_expr.token.val, false);
        return s && s->type == NS_SYMBOL_ENUM;
    }
    default:
        return false;
    }
}

static ns_bool ns_vm_lit_type(ns_type t) {
    return ns_type_is_fp4(t) || ns_type_is_number(t) || ns_type_is(t, NS_TYPE_STRING) ||
           ns_type_is(t, NS_TYPE_ENUM) || ns_type_is(t, NS_TYPE_TYPE);
}

// Return the root identifier of an assignable expression (`x`, `x.field`,
// `x[index]`). This lets the semantic pass reject both rebinding a lit and
// mutating data reached through one.
static ns_token_t *ns_vm_assign_root(ns_ast_ctx *ctx, i32 i) {
    if (i <= 0) return ns_null;
    ns_ast_t *n = &ctx->nodes[i];
    if (n->type == NS_AST_EXPR) return ns_vm_assign_root(ctx, n->expr.body);
    if (n->type == NS_AST_PRIMARY_EXPR && n->primary_expr.token.type == NS_TOKEN_IDENTIFIER)
        return &n->primary_expr.token;
    if (n->type == NS_AST_MEMBER_EXPR) return ns_vm_assign_root(ctx, n->member_expr.left);
    if (n->type == NS_AST_INDEX_EXPR) return ns_vm_assign_root(ctx, n->index_expr.table);
    return ns_null;
}

ns_return_void ns_vm_parse_var_def(ns_vm *vm, ns_ast_ctx *ctx) {
    for (i32 i = ctx->section_begin, l = ctx->section_end; i < l; ++i) {
        ns_ast_t *n = &ctx->nodes[ctx->sections[i]];
        if (n->type != NS_AST_VAR_DEF)
            continue;
        ns_symbol r = (ns_symbol){.type = NS_SYMBOL_VALUE, .parsed = true, .is_lit = n->var_def.is_lit, .lib = vm->lib};
        r.name = n->var_def.name.val;

        ns_bool type_required = n->var_def.type != 0;
        ns_ast_t *type = &ctx->nodes[n->var_def.type];
        ns_return_type ret = ns_vm_parse_type(vm, ctx, type);
        if (ns_return_is_error(ret)) return ns_return_change_type(void, ret);
        if (type_required && ret.r.type == NS_TYPE_UNKNOWN) {
            return ns_return_error(void, ns_ast_state_loc(ctx, n->state), NS_ERR_SYNTAX, "var def with unknown type.");
        }

        if (ret.r.type == NS_TYPE_INFER) {
            if (n->var_def.expr == 0) {
                return ns_return_error(void, ns_ast_state_loc(ctx, n->state), NS_ERR_SYNTAX, "implicit var def.");
            }
            ns_return_type ret_expr = ns_vm_parse_expr(vm, ctx, n->var_def.expr, ret.r);
            if (ns_return_is_error(ret_expr)) return ns_return_change_type(void, ret_expr);
            r.val.t = ret_expr.r;
            n->var_def.type_size = ns_type_size(vm, r.val.t);
        } else {
            r.val.t = ret.r;
            n->var_def.type_size = ns_type_size(vm, r.val.t);
        }

        if (type_required && !r.is_lit && n->var_def.has_match) {
            ns_return_type init = ns_vm_parse_expr(vm, ctx, n->var_def.expr, r.val.t);
            if (ns_return_is_error(init)) return ns_return_change_type(void, init);
            if (!ns_type_equals(r.val.t, init.r) && !ns_vm_assign_number_compatible(vm, r.val.t, init.r) &&
                !ns_type_match(vm, r.val.t, init.r))
                return ns_return_error(void, ns_ast_state_loc(ctx, n->state), NS_ERR_SYNTAX,
                                       ns_vm_type_mismatch_msg(vm, "variable type mismatch.", r.val.t, init.r));
        }
        if (n->var_def.is_lit) {
            ns_return_type expr_t = ns_vm_parse_expr(vm, ctx, n->var_def.expr, r.val.t);
            if (ns_return_is_error(expr_t)) return ns_return_change_type(void, expr_t);
            if (!ns_vm_lit_expr(vm, ctx, n->var_def.expr)) {
                return ns_return_error(void, ns_ast_state_loc(ctx, n->state), NS_ERR_SYNTAX,
                                       "lit initializer must be a literal constant expression.");
            }
            if (!ns_vm_lit_type(r.val.t)) {
                return ns_return_error(void, ns_ast_state_loc(ctx, n->state), NS_ERR_SYNTAX,
                                       "lit supports only number, bool, string, and enum values.");
            }
            if (!ns_type_equals(r.val.t, expr_t.r) && !ns_vm_assign_number_compatible(vm, r.val.t, expr_t.r) &&
                !ns_type_match(vm, r.val.t, expr_t.r)) {
                return ns_return_error(void, ns_ast_state_loc(ctx, n->state), NS_ERR_SYNTAX,
                                       ns_vm_type_mismatch_msg(vm, "lit definition type mismatch.", r.val.t, expr_t.r));
            }
        }

        if (n->var_def.type_size == -1) {
            return ns_return_error(void, ns_ast_state_loc(ctx, n->state), NS_ERR_SYNTAX, "var def with invalid type.");
        }

        n->var_def.rt = r.val.t;
        ns_vm_push_symbol_global(vm, r);
        if (ctx->match_count && r.is_lit) {
            ns_return_value v = ns_eval_var_def(vm, ctx, ctx->sections[i]);
            if (ns_return_is_error(v)) return ns_return_change_type(void, v);
        }
    }
    return ns_return_ok_void;
}

ns_return_type ns_vm_parse_str_fmt(ns_vm *vm, ns_ast_ctx *ctx, i32 i) {
    ns_return_type ret;
    ns_ast_t *n = &ctx->nodes[i];
    i32 next = n->str_fmt.expr;
    for (i32 j = 0, l = n->str_fmt.expr_count; j < l && next != 0; ++j) {
        n = &ctx->nodes[next];
        ret = ns_vm_parse_expr(vm, ctx, next, ns_type_infer);
        n->expr.type = ret.r;
        if (ns_return_is_error(ret)) return ret;
        next = n->next;
    }
    return ns_return_ok(type, ns_type_str);
}

ns_return_type ns_vm_parse_block_expr(ns_vm *vm, ns_ast_ctx *ctx, i32 i, ns_type t) {
    ns_ast_t *n = &ctx->nodes[i];

    // Assign the source-based name after checking the block body.
    ns_fn_symbol sym_fn = {.ast = 0, .body = n->block_expr.body, .arg_required = n->block_expr.arg_count, .ret = ns_type_infer, .ctx = ctx};
    ns_symbol sym = (ns_symbol){.type = NS_SYMBOL_BLOCK, .parsed = true, .bc.fn = sym_fn, .lib = vm->lib};

    ns_symbol *fn_t = nil;
    if (t.type == NS_TYPE_FN) {
        // The expected type is a fn type whose symbol carries the resolved arg
        // list and required count. Read those from the symbol rather than the
        // backing AST node: for a `type X = (...) -> ...` alias the node is a
        // type_label, not a fn_def, so fn_def.arg_count would alias garbage.
        fn_t = &vm->symbols[ns_type_index(t)];
        i32 fn_arg_count = (i32)ns_array_length(fn_t->fn.args);
        if (n->block_expr.arg_count < fn_t->fn.arg_required || n->block_expr.arg_count > fn_arg_count) {
            return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_SYNTAX, "block expr arg count mismatch.");
        }
    }

    ns_array_set_length(sym.bc.fn.args, n->block_expr.arg_count);
    ns_call call = (ns_call){.callee = &sym, .scope_top = ns_array_length(vm->scope_stack), .arg_offset = ns_array_length(vm->symbol_stack), .arg_count = n->block_expr.arg_count};
    ns_array_push(vm->call_stack, call);
    ns_scope_enter(vm);

    ns_ast_t *arg = &ctx->nodes[n->next];
    for (i32 i = 0, l = n->block_expr.arg_count; i < l; ++i) {
        ns_symbol arg_sym = (ns_symbol){.type = NS_SYMBOL_VALUE, .parsed = true};
        arg_sym.name = arg->arg.name.val;

        if (fn_t == nil) { // if fn_t is nil, it means the block expr must define all types
            if (arg->arg.type == 0) {
                return ns_return_error(type, ns_ast_state_loc(ctx, arg->state), NS_ERR_SYNTAX, "block expr arg type mismatch.");
            } else {
                ns_ast_t *arg_type = &ctx->nodes[arg->arg.type];
                ns_return_type ret_t = ns_vm_parse_type(vm, ctx, arg_type);
                if (ns_return_is_error(ret_t)) return ns_return_change_type(type, ret_t);
                arg_sym.val.t = ret_t.r;
            }
        } else { // if fn_t is not nil, it means the block expr must use the fn_t type or match the fn_t type
            ns_type arg_t = fn_t->fn.args[i].val.t;
            if (arg->arg.type == 0) {
                ns_ast_t *arg_type = &ctx->nodes[arg->arg.type];
                ns_return_type ret_t = ns_vm_parse_type(vm, ctx, arg_type);
                if (ns_return_is_error(ret_t)) return ns_return_change_type(type, ret_t);
                if (!ns_type_is(ret_t.r, NS_TYPE_INFER) && !ns_type_equals(ret_t.r, arg_t)) {
                    return ns_return_error(type, ns_ast_state_loc(ctx, arg->state), NS_ERR_SYNTAX, ns_vm_type_mismatch_msg(vm, "block expr arg type mismatch.", arg_t, ret_t.r));
                }
                arg_sym.val.t = arg_t;
            } else {
                arg_sym.val.t = arg_t;
            }
        }

        sym.bc.fn.args[i] = arg_sym;
        ns_vm_push_symbol_local(vm, arg_sym);
        arg = &ctx->nodes[arg->next];
    }

    // parse block ret type
    if (fn_t == nil) {
        ns_return_type ret_t = ns_vm_parse_type(vm, ctx, &ctx->nodes[n->block_expr.ret]);
        if (ns_return_is_error(ret_t)) return ns_return_change_type(type, ret_t);
        sym.bc.fn.ret = ret_t.r;
    } else {
        ns_ast_t *ret_type = &ctx->nodes[n->block_expr.ret];
        ns_return_type ret_t = ns_vm_parse_type(vm, ctx, ret_type);
        if (ns_return_is_error(ret_t)) return ns_return_change_type(type, ret_t);
        if (!ns_type_is(ret_t.r, NS_TYPE_INFER) && !ns_type_equals(ret_t.r, fn_t->fn.ret)) {
            return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_SYNTAX, ns_vm_type_mismatch_msg(vm, "block expr ret type mismatch.", fn_t->fn.ret, ret_t.r));
        }
        sym.bc.fn.ret = fn_t->fn.ret;
    }

    if (!n->block_expr.ret && !ns_type_is(sym.bc.fn.ret, NS_TYPE_VOID) &&
        !ns_type_is(sym.bc.fn.ret, NS_TYPE_INFER) && !ns_ast_bind_tail(ctx, n->block_expr.body))
        return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_SYNTAX, "non-void block must return a value on every path.");
    ns_return_void stmt_ret = ns_vm_parse_compound_stmt(vm, ctx, n->block_expr.body);
    if (ns_return_is_error(stmt_ret)) return ns_return_change_type(type, stmt_ret);
    ns_scope_exit(vm);
    (void)ns_array_pop(vm->call_stack);

    szt s = snprintf(NULL, 0, "%.*s:%d:%d", ctx->filename.len, ctx->filename.data, n->state.l, n->state.o);
    i8 *block_buff = (i8*)ns_malloc(s + 1);
    snprintf(block_buff, s + 1, "%.*s:%d:%d", ctx->filename.len, ctx->filename.data, n->state.l, n->state.o);
    sym.name = (ns_str){.data = block_buff, .len = s, .dynamic = 1};

    i32 index = ns_array_length(vm->symbols);
    n->block_expr.rt.index = index;
    szt field_count = ns_array_length(sym.bc.st.fields);

    // if no arg captured by block, set the block type to fn type
    if (field_count == 0) {
        ns_type fn_t = ns_type_encode(NS_TYPE_FN, index, 0, true, true);
        sym.bc.fn.fn = (ns_value){.t = fn_t};
        ns_symbol bc_fn = (ns_symbol){.name = sym.name, .type = NS_SYMBOL_FN, .fn = sym.bc.fn, .lib = vm->lib, .parsed = true};
        ns_vm_push_symbol_global(vm, bc_fn);
        return ns_return_ok(type, fn_t);
    } else {
        ns_array_set_length(sym.bc.st.fields, field_count);
        u64 offset = 0;
        for (szt i = 0; i < field_count; ++i) {
            ns_struct_field *f = &sym.bc.st.fields[i];
            f->s = ns_type_size(vm, f->t);
            offset = ns_align(offset, f->s);
            f->o = offset;
            offset += f->s;
        }
        sym.bc.st.stride = offset;
        ns_type block_t = ns_type_encode(NS_TYPE_BLOCK, index, 0, true, true);
        sym.bc.val.t = block_t;
        ns_vm_push_symbol_global(vm, sym);
        return ns_return_ok(type, block_t);
    }
}

// resolve the number type an unsuffixed literal adopts from the expected type
// `t`: a number type is adopted as-is (bool is number-like for casts but never
// a literal type), a union adopts its first member the literal class fits.
static ns_type ns_vm_literal_expect(ns_vm *vm, ns_type t, ns_bool flt) {
    if (ns_type_is(t, NS_TYPE_UNION)) {
        ns_symbol *u = &vm->symbols[ns_type_index(t)];
        ns_type fallback = ns_type_unknown;
        for (szt i = 0, l = ns_array_length(u->un.members); i < l; ++i) {
            ns_type m = u->un.members[i];
            if (!ns_type_is_number(m) || ns_type_is(m, NS_TYPE_BOOL)) continue;
            if (ns_type_is_float(m) == flt) return (ns_type){.type = m.type};
            // an int literal can widen into a float member if no int member exists
            if (!flt && ns_type_is_float(m) && ns_type_is_unknown(fallback)) fallback = (ns_type){.type = m.type};
        }
        return fallback;
    }
    if (!ns_type_is_number(t) || ns_type_is(t, NS_TYPE_BOOL)) return ns_type_unknown;
    if (flt && !ns_type_is_float(t)) return ns_type_unknown;
    return (ns_type){.type = t.type};
}

ns_return_type ns_vm_parse_primary_expr(ns_vm *vm, ns_ast_ctx *ctx, i32 i, ns_type t) {
    ns_ast_t *n = &ctx->nodes[i];
    switch (n->primary_expr.token.type) {
    case NS_TOKEN_INT_LITERAL: {
        ns_type lt;
        switch (n->primary_expr.token.suffix) {
        case NS_NUM_SUFFIX_I8: lt = ns_type_i8; break;
        case NS_NUM_SUFFIX_U8: lt = ns_type_u8; break;
        case NS_NUM_SUFFIX_I16: lt = ns_type_i16; break;
        case NS_NUM_SUFFIX_U16: lt = ns_type_u16; break;
        case NS_NUM_SUFFIX_U32: lt = ns_type_u32; break;
        case NS_NUM_SUFFIX_I64: lt = ns_type_i64; break;
        case NS_NUM_SUFFIX_U64: lt = ns_type_u64; break;
        default: { // unsuffixed: adopt the expected number type, i32 otherwise
            lt = ns_vm_literal_expect(vm, t, false);
            if (ns_type_is_unknown(lt)) lt = ns_type_i32;
        } break;
        }
        n->primary_expr.t = lt;
        return ns_return_ok(type, lt);
    }
    case NS_TOKEN_FLT_LITERAL: {
        // unsuffixed: adopt the expected float type, f32 otherwise
        ns_type lt;
        if (n->primary_expr.token.suffix == NS_NUM_SUFFIX_F16) {
            ns_warn_to(stderr, "numeric", "half-float literal fallback to f32 on CPU.\n");
            lt = ns_type_f32;
        } else if (n->primary_expr.token.suffix == NS_NUM_SUFFIX_BF16) {
            ns_warn_to(stderr, "numeric", "brain-float literal fallback to f32 on CPU.\n");
            lt = ns_type_f32;
        } else if (n->primary_expr.token.suffix == NS_NUM_SUFFIX_F64) {
            lt = ns_type_f64;
        } else {
            lt = ns_vm_literal_expect(vm, t, true);
        }
        if (ns_type_is_unknown(lt)) lt = ns_type_f32;
        n->primary_expr.t = lt;
        return ns_return_ok(type, lt);
    }
    case NS_TOKEN_STR_LITERAL:
    case NS_TOKEN_STR_FORMAT:
        // String handles belong to a VM's string table. A repeated semantic
        // pass may evaluate this AST with another VM, so its lazy eval cache
        // starts empty for this pass.
        n->primary_expr.rt.literal_valid = false;
        return ns_return_ok(type, ns_type_str);
    case NS_TOKEN_TRUE:
    case NS_TOKEN_FALSE:
        return ns_return_ok(type, ns_type_bool);
    case NS_TOKEN_NIL:
        return ns_return_ok(type, ns_type_nil);
    case NS_TOKEN_TYPE:
    case NS_TOKEN_TYPE_I8:
    case NS_TOKEN_TYPE_I16:
    case NS_TOKEN_TYPE_I32:
    case NS_TOKEN_TYPE_I64:
    case NS_TOKEN_TYPE_U8:
    case NS_TOKEN_TYPE_U16:
    case NS_TOKEN_TYPE_U32:
    case NS_TOKEN_TYPE_U64:
    case NS_TOKEN_TYPE_FP4:
    case NS_TOKEN_TYPE_F32:
    case NS_TOKEN_TYPE_F64:
    case NS_TOKEN_TYPE_BOOL:
    case NS_TOKEN_TYPE_STR:
    case NS_TOKEN_TYPE_ANY:
    case NS_TOKEN_TYPE_VOID:
        n->primary_expr.t = ns_type_type;
        return ns_return_ok(type, ns_type_type);
    case NS_TOKEN_IDENTIFIER:
        n->primary_expr.rt.cache = (ns_sym_cache){0};
        return ns_vm_parse_type_by_token(vm, n->primary_expr.token, ns_ast_state_loc(ctx, n->state));
    default:
        break;
    }
    ns_ast_state s = ctx->nodes[i].state;
    return ns_return_error(type, ns_ast_state_loc(ctx, s), NS_ERR_SYNTAX, "invalid primary expr.");
}

ns_return_type ns_vm_parse_call_expr(ns_vm *vm, ns_ast_ctx *ctx, i32 i) {
    ns_ast_t *n = &ctx->nodes[i];
    n->call_expr.rt = -1;
    ns_ast_t *callee_n = &ctx->nodes[n->call_expr.callee];

    // Container membership builtins: has(c, k) / insert(s, v) / remove(c, k)
    // over the shared dict/set hash table, typed here because generic
    // container parameters cannot be declared as ref fns. A user fn with the
    // same name shadows the builtin.
    if (callee_n->type == NS_AST_PRIMARY_EXPR && callee_n->primary_expr.token.type == NS_TOKEN_IDENTIFIER &&
        n->call_expr.arg_count == 2) {
        ns_str bname = callee_n->primary_expr.token.val;
        ns_bool is_insert = ns_str_equals_STR(bname, "insert");
        if (is_insert || ns_str_equals_STR(bname, "has") || ns_str_equals_STR(bname, "remove")) {
            ns_symbol *user = ns_vm_find_symbol(vm, bname, true);
            if (!user || user->type != NS_SYMBOL_FN) {
                i32 a0 = n->next;
                ns_ast_t arg0 = ctx->nodes[a0];
                ns_return_type ret_c = ns_vm_parse_expr(vm, ctx, a0, ns_type_infer);
                if (ns_return_is_error(ret_c)) return ret_c;
                ns_type ct = ret_c.r;
                ns_bool container_ok = is_insert ? ns_type_is(ct, NS_TYPE_SET)
                                                 : (ns_type_is(ct, NS_TYPE_DICT) || ns_type_is(ct, NS_TYPE_SET));
                if (!container_ok) {
                    return ns_return_error(type, ns_ast_state_loc(ctx, arg0.state), NS_ERR_EVAL,
                                           is_insert ? "insert expects a set." : "has/remove expect a dict or set.");
                }
                ns_type key_t = vm->symbols[ns_type_index(ct)].ct.key;
                i32 a1 = arg0.next;
                ns_ast_t arg1 = ctx->nodes[a1];
                ns_return_type ret_k = ns_vm_parse_expr(vm, ctx, a1, key_t);
                if (ns_return_is_error(ret_k)) return ret_k;
                if (!ns_type_match(vm, key_t, ret_k.r)) {
                    return ns_return_error(type, ns_ast_state_loc(ctx, arg1.state), NS_ERR_EVAL,
                                           ns_vm_type_mismatch_msg(vm, "container key type mismatch.", key_t, ret_k.r));
                }
                // Record the resolution so evaluation does not repeat the
                // shadowing lookup on every call.
                i32 kind = ns_str_equals_STR(bname, "has") ? 0 : is_insert ? 1 : 2;
                n = &ctx->nodes[i];
                n->call_expr.rt = NS_CALL_RT_CONTAINER - kind;
                return ns_return_ok(type, ns_type_bool);
            }
        }
    }

    ns_return_type ret_callee = ns_vm_parse_expr(vm, ctx, n->call_expr.callee, ns_type_nil);
    if (ns_return_is_error(ret_callee)) return ret_callee;

    ns_type fn = ret_callee.r;
    if (ns_type_is(fn, NS_TYPE_UNKNOWN)) {
        return ns_return_error(type, ns_ast_state_loc(ctx, callee_n->state), NS_ERR_EVAL, "invalid callee.");
    }

    ns_symbol *fn_record = &vm->symbols[ns_type_index(fn)];
    ns_bool first_arg_parsed = false;
    ns_type first_arg_t = ns_type_unknown;
    if (callee_n->type == NS_AST_PRIMARY_EXPR &&
        callee_n->primary_expr.token.type == NS_TOKEN_IDENTIFIER) {
        ns_str cname = callee_n->primary_expr.token.val;
        ns_symbol *direct = ns_vm_find_symbol(vm, cname, false);
        if (direct && direct->type == NS_SYMBOL_STRUCT) {
            n->call_expr.rt = (i32)(direct - vm->symbols);
        } else if (direct && direct->type == NS_SYMBOL_FN) {
            i32 chosen_i = (i32)(direct - vm->symbols);
            if (n->call_expr.arg_count > 0 && n->next > 0) {
                ns_ast_t *first_n = &ctx->nodes[n->next];
                i32 first_body = first_n->type == NS_AST_EXPR ? first_n->expr.body : n->next;
                ns_bool first_is_block = ctx->nodes[first_body].type == NS_AST_BLOCK_EXPR;
                ns_type hint = ns_type_infer;
                if (first_is_block && (i32)ns_array_length(direct->fn.args) > 0) {
                    hint = direct->fn.args[0].val.t;
                }
                ns_return_type ret_first = ns_vm_parse_expr(vm, ctx, n->next, hint);
                if (ns_return_is_error(ret_first)) return ret_first;
                first_arg_t = ret_first.r;
                ns_symbol *over = ns_vm_find_fn_overload(vm, cname, n->call_expr.arg_count, first_arg_t, true);
                if (over && over->type == NS_SYMBOL_FN) chosen_i = (i32)(over - vm->symbols);
                // Re-parse against the chosen parameter so literals adopt it
                // (`sqrt(9.0)` is f64) and stack-resident values keep their
                // expected type. The infer pass above is only for selection.
                ns_type chosen_arg = ns_type_infer;
                if ((i32)ns_array_length(vm->symbols[chosen_i].fn.args) > 0) {
                    chosen_arg = vm->symbols[chosen_i].fn.args[0].val.t;
                }
                // The infer pass already produced exactly the parameter type in
                // the common case; parsing again there only doubled the work at
                // every level of a nested call (2^depth for f(g(h(x)))).
                ns_bool same = first_arg_t.type == chosen_arg.type && first_arg_t.index == chosen_arg.index &&
                               first_arg_t.array == chosen_arg.array && first_arg_t.ref == chosen_arg.ref &&
                               first_arg_t.stack == chosen_arg.stack && first_arg_t.mut == chosen_arg.mut;
                if (!same) {
                    ret_first = ns_vm_parse_expr(vm, ctx, n->next, chosen_arg);
                    if (ns_return_is_error(ret_first)) return ret_first;
                    first_arg_t = ret_first.r;
                }
                first_arg_parsed = true;
            }
            n->call_expr.rt = chosen_i;
            fn_record = &vm->symbols[chosen_i];
            fn = fn_record->fn.fn.t;
        }
    }
    if (!fn_record || fn_record->type != NS_SYMBOL_FN) {
        // Positional struct construction: `point(0, 0)` fills the fields in
        // declaration order, one argument per field.
        if (fn_record && fn_record->type == NS_SYMBOL_STRUCT) {
            i32 st_index = (i32)ns_type_index(fn);
            i32 field_count = (i32)ns_array_length(fn_record->st.fields);
            if (n->call_expr.arg_count != field_count) {
                return ns_return_error(type, ns_ast_state_loc(ctx, callee_n->state), NS_ERR_EVAL, "struct constructor argument count mismatch.");
            }
            i32 ctor_next = n->next;
            for (i32 a_i = 0; a_i < field_count; ++a_i) {
                ns_ast_t arg = ctx->nodes[ctor_next];
                // re-fetch each iteration: parsing an argument may grow
                // vm->symbols and move the struct record
                ns_type f_t = vm->symbols[st_index].st.fields[a_i].t;
                ns_return_type ret_t = ns_vm_parse_expr(vm, ctx, ctor_next, f_t);
                if (ns_return_is_error(ret_t)) return ret_t;
                ns_type t = ret_t.r;
                ctor_next = arg.next;
                // a numeric field accepts any numeric arg, matching
                // designated-expr fields
                ns_bool number_ok = !ns_type_is(f_t, NS_TYPE_ENUM) &&
                                    ns_vm_number_like(vm, f_t) && ns_vm_number_like(vm, t);
                if (!number_ok && !ns_type_equals(t, f_t) && !ns_type_match(vm, f_t, t)) {
                    return ns_return_error(type, ns_ast_state_loc(ctx, arg.state), NS_ERR_EVAL, ns_vm_type_mismatch_msg(vm, "struct constructor type mismatch.", f_t, t));
                }
            }
            return ns_return_ok(type, vm->symbols[st_index].st.st.t);
        }
        return ns_return_error(type, ns_ast_state_loc(ctx, callee_n->state), NS_ERR_EVAL, "unknown callee.");
    }

    // Registering a closure into a fn-typed struct field, e.g. `v.on_frame({ ... })`.
    // The callee is a member access whose field type is itself a function type and
    // the sole argument is a closure. The closure must match the field's fn type,
    // so check it against `fn` directly rather than against the field-fn's first
    // parameter; the call evaluates to void (it stores the callback, not invokes it).
    if (callee_n->type == NS_AST_MEMBER_EXPR && n->call_expr.arg_count == 1) {
        ns_ast_t *arg0 = &ctx->nodes[n->next];
        i32 arg0_body = arg0->type == NS_AST_EXPR ? arg0->expr.body : n->next;
        if (ctx->nodes[arg0_body].type == NS_AST_BLOCK_EXPR) {
            ns_return_type ret_t = ns_vm_parse_expr(vm, ctx, n->next, fn);
            if (ns_return_is_error(ret_t)) return ret_t;
            if (!ns_type_match(vm, fn, ret_t.r)) {
                return ns_return_error(type, ns_ast_state_loc(ctx, arg0->state), NS_ERR_EVAL, ns_vm_type_mismatch_msg(vm, "callback type mismatch.", fn, ret_t.r));
            }
            return ns_return_ok(type, ns_type_void);
        }
    }

    if (n->call_expr.arg_count > (i32)ns_array_length(fn_record->fn.args)) {
        return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_EVAL, "call expr argument count mismatch.");
    }
    if (n->call_expr.arg_count < fn_record->fn.arg_required) {
        return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_EVAL,
                               "call expr is missing a required argument.");
    }

    i32 next = n->next;
    ns_type arg1_t = ns_type_unknown;
    for (i32 a_i = 0, l = n->call_expr.arg_count; a_i < l; ++a_i) {
        ns_ast_t arg = ctx->nodes[next];
        // re-fetch each iteration: parsing a block arg pushes a global symbol,
        // which may realloc vm->symbols and move the fn record
        fn_record = &vm->symbols[ns_type_index(fn)];
        ns_type arg_t = fn_record->fn.args[a_i].val.t;

        ns_type t;
        if (a_i == 0 && first_arg_parsed) {
            t = first_arg_t;
        } else {
            ns_return_type ret_t = ns_vm_parse_expr(vm, ctx, next, arg_t);
            if (ns_return_is_error(ret_t)) return ret_t;
            t = ret_t.r;
        }
        if (a_i == 1) arg1_t = t;
        next = arg.next;
        // a numeric param accepts any numeric arg (converted when the call
        // pushes args in ns_eval_call_expr), matching designated-expr fields
        ns_bool number_ok = !ns_type_is_ref(arg_t) && !ns_type_is(arg_t, NS_TYPE_ENUM) &&
                            ns_vm_number_like(vm, arg_t) && ns_vm_number_like(vm, t);
        if (!number_ok && !ns_type_match(vm, arg_t, t)) {
            return ns_return_error(type, ns_ast_state_loc(ctx, arg.state), NS_ERR_EVAL, ns_vm_type_mismatch_msg(vm, "call expr type mismatch.", arg_t, t));
        }
    }
    fn_record = &vm->symbols[ns_type_index(fn)];

    // `dispatch(queue, f)` runs a zero-arg closure on a queue level; the call's
    // static type carries the closure's result type: task[R].
    if (fn_record->fn.fn.t.ref && ns_str_equals_STR(fn_record->lib, "task") && ns_str_equals_STR(fn_record->name, "dispatch")) {
        if (n->call_expr.arg_count != 2 || !(ns_type_is(arg1_t, NS_TYPE_FN) || ns_type_is(arg1_t, NS_TYPE_BLOCK))) {
            return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_SYNTAX, "dispatch expects a queue tag followed by a block or fn argument.");
        }
        ns_fn_symbol *cfn = ns_symbol_get_fn(&vm->symbols[ns_type_index(arg1_t)]);
        if (ns_array_length(cfn->args) > 0) {
            return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_SYNTAX, "dispatch closure must take no arguments.");
        }
        if (cfn->fn_type == NS_FN_ASYNC) {
            return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_SYNTAX, "dispatch target must not be async; call it directly instead.");
        }
        ns_type task_t = ns_task_type(vm, cfn->ret);
        return ns_return_ok(type, task_t);
    }

    // calling an async fn spawns a task; the call's value is the task handle
    if (fn_record->type == NS_SYMBOL_FN && fn_record->fn.fn_type == NS_FN_ASYNC) {
        ns_type task_t = ns_task_type(vm, fn_record->fn.ret);
        return ns_return_ok(type, task_t);
    }
    return ns_return_ok(type, fn_record->fn.ret);
}

ns_return_type ns_vm_parse_member_expr(ns_vm *vm, ns_ast_ctx *ctx, i32 i) {
    ns_ast_t *n = &ctx->nodes[i];
    n->member_expr.rt.kind = NS_MEMBER_CACHE_NONE;
    n->member_expr.rt.owner = 0;
    n->member_expr.rt.index = -1;
    ns_return_type ret_t = ns_vm_parse_expr(vm, ctx, n->member_expr.left, ns_type_infer);
    if (ns_return_is_error(ret_t)) return ret_t;

    ns_type t = ret_t.r;

    if (ns_type_is(t, NS_TYPE_ENUM)) {
        ns_ast_t *member = &ctx->nodes[n->member_expr.right];
        if (member->type != NS_AST_PRIMARY_EXPR) {
            return ns_return_error(type, ns_ast_state_loc(ctx, member->state), NS_ERR_EVAL,
                                   "invalid enum member expression.");
        }
        ns_symbol *en = &vm->symbols[ns_type_index(t)];
        i32 member_i = ns_enum_member_index(en, member->primary_expr.token.val);
        if (member_i < 0) {
            return ns_return_error(type, ns_ast_state_loc(ctx, member->state), NS_ERR_EVAL,
                                   "unknown enum member.");
        }
        n->member_expr.rt.kind = NS_MEMBER_CACHE_ENUM;
        n->member_expr.rt.owner = (i32)ns_type_index(t);
        n->member_expr.rt.index = member_i;
        return ns_return_ok(type, t);
    }

    ns_ast_t lf = ctx->nodes[n->member_expr.right];
    if (lf.type == NS_AST_PRIMARY_EXPR &&
        (ns_str_equals_STR(lf.primary_expr.token.val, "len") ||
         ns_str_equals_STR(lf.primary_expr.token.val, "size") ||
         ns_str_equals_STR(lf.primary_expr.token.val, "cap"))) {
        if (ns_type_is_array(t) || (ns_type_is(t, NS_TYPE_STRING) && !ns_type_is_array(t)) ||
            ns_type_is(t, NS_TYPE_DICT) || ns_type_is(t, NS_TYPE_SET)) {
            n->member_expr.rt.kind = ns_str_equals_STR(lf.primary_expr.token.val, "cap")
                                       ? NS_MEMBER_CACHE_CAP
                                       : NS_MEMBER_CACHE_LEN;
            return ns_return_ok(type, ns_type_i32);
        }
    }

    // string .len/.size/.cap yield i32 metadata.
    if (ns_type_is(t, NS_TYPE_STRING) && !ns_type_is_array(t)) {
        ns_ast_t lf = ctx->nodes[n->member_expr.right];
        if (lf.type == NS_AST_PRIMARY_EXPR &&
            (ns_str_equals_STR(lf.primary_expr.token.val, "len") ||
             ns_str_equals_STR(lf.primary_expr.token.val, "size") ||
             ns_str_equals_STR(lf.primary_expr.token.val, "cap"))) {
            return ns_return_ok(type, ns_type_i32);
        }
        return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_EVAL, "unknown string member.");
    }

    if (ns_type_is_array(t) || ns_type_is(t, NS_TYPE_DICT) || ns_type_is(t, NS_TYPE_SET)) {
        return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_EVAL, "unknown container member.");
    }

    if (!ns_type_is(t, NS_TYPE_STRUCT)) {
        return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_EVAL, ns_vm_type_mismatch_label_msg(vm, "member expr type mismatch.", "struct", t));
    }

    ns_ast_t field = ctx->nodes[n->member_expr.right];
    if (field.type == NS_AST_PRIMARY_EXPR) {
        ns_str name = field.primary_expr.token.val;
        ns_struct_symbol *st = &vm->symbols[ns_type_index(t)].st;
        for (i32 f_i = 0, l = ns_array_length(st->fields); f_i < l; ++f_i) {
            ns_struct_field *f = &st->fields[f_i];
            if (ns_str_equals(f->name, name)) {
                n->member_expr.rt.kind = NS_MEMBER_CACHE_STRUCT;
                n->member_expr.rt.index = f_i;
                return ns_return_ok(type, f->t);
            }
        }
        i32 swizzle = ns_simd_swizzle(vm, t, name, ns_null);
        if (swizzle == 1) {
            n->member_expr.rt.kind = NS_MEMBER_CACHE_SWIZZLE;
            n->member_expr.rt.index = 1;
            return ns_return_ok(type, ns_type_f32);
        }
        if (swizzle >= 2) {
            ns_type st = ns_simd_type_for_dim(vm, swizzle);
            if (!ns_type_is_unknown(st)) {
                n->member_expr.rt.kind = NS_MEMBER_CACHE_SWIZZLE;
                n->member_expr.rt.index = swizzle;
                return ns_return_ok(type, st);
            }
        }
        return ns_return_error(type, ns_ast_state_loc(ctx, field.state), NS_ERR_EVAL, "unknown member.");
    }
    return ns_vm_parse_expr(vm, ctx, n->member_expr.right, ns_type_infer);
}

// Iterator protocol: a struct subject of `for v in subject` advances by a
// script fn `next` whose single parameter is the subject's struct type and
// whose result is bool. Later `next` defs are stored as `next_Type`.
i32 ns_vm_find_gen_next_fn(ns_vm *vm, ns_type t) {
    ns_symbol *s = ns_vm_find_fn_overload(vm, ns_str_cstr("next"), 1, t, true);
    if (!s || s->type != NS_SYMBOL_FN) return -1;
    if ((i32)ns_array_length(s->fn.args) != 1) return -1;
    ns_type at = s->fn.args[0].val.t;
    if (!ns_type_is(at, NS_TYPE_STRUCT) || ns_type_index(at) != ns_type_index(t)) return -1;
    if (!ns_type_is(s->fn.ret, NS_TYPE_BOOL)) return -1;
    if (s->fn.fn.t.ref || s->fn.fn_type == NS_FN_ASYNC) return -1;
    return (i32)(s - vm->symbols);
}

ns_return_type ns_vm_parse_gen_expr(ns_vm *vm, ns_ast_ctx *ctx, i32 i) {
    ns_ast_t *n = &ctx->nodes[i];
    if (n->gen_expr.range) {
        // range bounds are i32; unsuffixed literals adopt it
        ns_return_type from_ret = ns_vm_parse_expr(vm, ctx, n->gen_expr.from, ns_type_i32);
        if (ns_return_is_error(from_ret)) return from_ret;
        ns_return_type to_ret = ns_vm_parse_expr(vm, ctx, n->gen_expr.to, ns_type_i32);
        if (ns_return_is_error(to_ret)) return to_ret;

        ns_type from_t = from_ret.r;
        ns_type to_t = to_ret.r;
        if (!ns_type_is(from_t, NS_TYPE_I32) || !ns_type_is(to_t, NS_TYPE_I32)) {
            return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_EVAL, ns_vm_type_pair_mismatch_msg(vm, "gen expr type mismatch.", "from", from_t, "to", to_t));
        }
        return ns_return_ok(type, ns_type_i32);
    } else {
        ns_return_type from_ret = ns_vm_parse_expr(vm, ctx, n->gen_expr.from, ns_type_infer);
        if (ns_return_is_error(from_ret)) return from_ret;
        ns_type from_t = from_ret.r;

        // array subject: the loop var is the element type
        if (ns_type_is_array(from_t)) {
            ns_type elem_t = from_t;
            elem_t.array = false;
            elem_t.stack = false;
            return ns_return_ok(type, elem_t);
        }
        // string subject: the loop var reads each byte as an i32 code, like s[i]
        if (ns_type_is(from_t, NS_TYPE_STRING)) {
            return ns_return_ok(type, ns_type_i32);
        }
        // dict/set subject: the loop var binds each key (set element); a dict
        // body reads the value through d[k]
        if (ns_type_is(from_t, NS_TYPE_DICT) || ns_type_is(from_t, NS_TYPE_SET)) {
            return ns_return_ok(type, vm->symbols[ns_type_index(from_t)].ct.key);
        }
        // struct subject: `next(it): bool` advances the iterator and the
        // subject's `value` field carries the element the loop var binds to
        if (ns_type_is(from_t, NS_TYPE_STRUCT)) {
            i32 fn_i = ns_vm_find_gen_next_fn(vm, from_t);
            if (fn_i == -1) {
                return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_EVAL, "gen expr subject requires a fn next(it): bool for its type.");
            }
            ns_symbol *st = &vm->symbols[ns_type_index(from_t)];
            i32 f_i = ns_struct_field_index(st, ns_str_cstr("value"));
            if (f_i == -1) {
                return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_EVAL, "gen expr subject requires a `value` field carrying the current element.");
            }
            // re-take the node: parsing the subject may not grow ctx->nodes
            // today, but symbol interning during it can move vm->symbols, so
            // keep only indices across the calls above
            n = &ctx->nodes[i];
            n->gen_expr.rt.next_fn = fn_i;
            n->gen_expr.rt.value_field = f_i;
            return ns_return_ok(type, st->st.fields[f_i].t);
        }
        return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_EVAL, ns_vm_type_mismatch_label_msg(vm, "gen expr type mismatch.", "string, array, dict, set, or struct with fn next", from_t));
    }
}

ns_return_type ns_vm_parse_desig_expr(ns_vm *vm, ns_ast_ctx *ctx, i32 i) {
    ns_ast_t *n = &ctx->nodes[i];
    n->desig_expr.rt.cache = (ns_sym_cache){0};
    ns_symbol *st = ns_vm_find_symbol(vm, n->desig_expr.name.val, true);
    if (!st || st->type != NS_SYMBOL_STRUCT) {
        return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_EVAL, "unknown struct.");
    }
    i32 field_count = (i32)ns_array_length(st->st.fields);
    if (n->desig_expr.positional && n->desig_expr.count > field_count) {
        return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_EVAL, "too many positional fields in designated expr.");
    }

    ns_ast_t *field = n;
    for (i32 f_i = 0, l = n->desig_expr.count; f_i < l; ++f_i) {
        i32 next = field->next;
        field = &ctx->nodes[next];
        i32 field_i = n->desig_expr.positional ? f_i : ns_struct_field_index(st, field->field_def.name.val);
        if (field_i == -1) {
            return ns_return_error(type, ns_ast_state_loc(ctx, field->state), NS_ERR_EVAL, "unknown field.");
        }

        ns_struct_field *f = &st->st.fields[field_i];
        // the field expr adopts the field type so number literals unify
        ns_return_type ret_t = ns_vm_parse_expr(vm, ctx, field->field_def.expr, f->t);
        if (ns_return_is_error(ret_t)) return ret_t;

        ns_type t = ret_t.r;
        // A numeric field accepts any numeric expr (converted at store time by
        // ns_eval_desig_expr), so float literals (f64) initialize f32 fields.
        ns_bool number_ok = !ns_type_is(f->t, NS_TYPE_ENUM) &&
                            ns_vm_number_like(vm, f->t) && ns_vm_number_like(vm, t);
        if (!number_ok && !ns_type_equals(t, f->t) && !ns_type_match(vm, f->t, t)) return ns_return_error(type, ns_ast_state_loc(ctx, field->state), NS_ERR_EVAL, ns_vm_type_mismatch_msg(vm, "designated expr type mismatch.", f->t, t));

        field->field_def.rt.index = field_i;
    }

    return ns_return_ok(type, st->st.st.t);
}

ns_return_type ns_vm_parse_unary_expr(ns_vm *vm, ns_ast_ctx *ctx, i32 i, ns_type expect) {
    ns_ast_t *n = &ctx->nodes[i];
    // `-` and `~` keep their operand's type, so an unsuffixed literal operand
    // adopts the expected type: `-800.0` for an f64 field is an f64 literal.
    ns_token_type op_type = n->unary_expr.op.type;
    ns_type operand_expect = op_type == NS_TOKEN_ADD_OP || op_type == NS_TOKEN_BIT_INVERT_OP ? expect : ns_type_infer;
    ns_return_type ret_t = ns_vm_parse_expr(vm, ctx, n->unary_expr.expr, operand_expect);
    if (ns_return_is_error(ret_t)) return ret_t;

    ns_type t = ret_t.r;
    ns_type numeric = ns_vm_numeric_type(vm, t);
    ns_token_t op = n->unary_expr.op;
    switch (op.type) {
    case NS_TOKEN_ADD_OP:
        if (ns_type_is_number(numeric)) return ns_return_ok(type, numeric);
        if (ns_str_equals_STR(op.val, "-") && ns_simd_vector_dim(vm, t) > 0) return ns_return_ok(type, t);
        return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_EVAL, ns_vm_type_mismatch_label_msg(vm, "unary expr type mismatch.", "number", t));
    case NS_TOKEN_CMP_OP:       // logical not: !bool -> bool
        if (!ns_type_is(t, NS_TYPE_BOOL)) {
            return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_EVAL, "logical not requires a bool operand.");
        }
        return ns_return_ok(type, ns_type_bool);
    case NS_TOKEN_BIT_INVERT_OP: // bitwise not: ~int -> int (same type)
        if (!ns_type_is_number(numeric) || ns_type_is_float(numeric) || ns_type_is(numeric, NS_TYPE_BOOL)) {
            return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_EVAL, "bitwise not requires an integer operand.");
        }
        return ns_return_ok(type, numeric);
    case NS_TOKEN_REF:
        return ns_return_ok(type, ns_type_set_ref(t, true));
    case NS_TOKEN_AWAIT: { // await task[R] -> R
        if (!ns_type_is(t, NS_TYPE_TASK)) {
            return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_EVAL, ns_vm_type_mismatch_label_msg(vm, "await expr type mismatch.", "task", t));
        }
        return ns_return_ok(type, vm->symbols[ns_type_index(t)].ct.val);
    }
    default:
        return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_EVAL, "unknown unary ops.");
    }
    return ns_return_ok(type, ns_type_unknown);
}

ns_return_type ns_vm_parse_array_expr(ns_vm *vm, ns_ast_ctx *ctx, i32 i, ns_type t) {
    ns_ast_t *n = &ctx->nodes[i];
    if (n->array_expr.literal) {
        ns_type elem_t = ns_type_unknown;
        if (ns_type_is_array(t)) {
            elem_t = t;
            elem_t.array = false;
        }

        if (n->array_expr.elem_count == 0) {
            if (ns_type_is_unknown(elem_t)) {
                return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_EVAL, "empty array literal needs an array target type.");
            }
            n->array_expr.rt = (ns_type){.type = elem_t.type, .ref = elem_t.ref, .array = true, .mut = true, .stack = true, .index = elem_t.index};
            return ns_return_ok(type, n->array_expr.rt);
        }

        i32 next = n->next;
        for (i32 e_i = 0; e_i < n->array_expr.elem_count; ++e_i) {
            ns_ast_t elem = ctx->nodes[next];
            ns_return_type ret_e = ns_vm_parse_expr(vm, ctx, next, ns_type_is_unknown(elem_t) ? ns_type_infer : elem_t);
            if (ns_return_is_error(ret_e)) return ret_e;
            ns_type et = ret_e.r;
            if (ns_type_is_unknown(elem_t)) {
                elem_t = et;
            } else if (!ns_type_equals(elem_t, et)) {
                if (!ns_vm_assign_number_compatible(vm, elem_t, et) && !ns_type_match(vm, elem_t, et)) {
                    return ns_return_error(type, ns_ast_state_loc(ctx, elem.state), NS_ERR_EVAL, ns_vm_type_mismatch_msg(vm, "array literal element type mismatch.", elem_t, et));
                }
            }
            next = elem.next;
        }

        n->array_expr.rt = (ns_type){.type = elem_t.type, .ref = elem_t.ref, .array = true, .mut = true, .stack = true, .index = elem_t.index};
        return ns_return_ok(type, n->array_expr.rt);
    }

    ns_ast_t *type = &ctx->nodes[n->array_expr.type];
    ns_return_type ret_t = ns_vm_parse_type(vm, ctx, type);
    if (ns_return_is_error(ret_t)) return ret_t;
    ns_type ctor_t = ret_t.r;
    if (type->type_label.is_dict || type->type_label.is_set) {
        n->array_expr.rt = ctor_t;
        return ns_return_ok(type, ctor_t);
    }
    // Preserve the element type's index (e.g. the struct symbol) so that
    // element access like arr[i].field can resolve the element's type.
    ns_type arr_t = (ns_type){.type = ctor_t.type, .ref = ctor_t.ref, .array = true, .mut = ctor_t.mut, .stack = true, .index = ctor_t.index};
    n->array_expr.rt = arr_t;
    return ns_return_ok(type, arr_t);
}

ns_return_type ns_vm_parse_index_expr(ns_vm *vm, ns_ast_ctx *ctx, i32 i) {
    ns_ast_t *n = &ctx->nodes[i];
    ns_return_type ret_l = ns_vm_parse_expr(vm, ctx, n->index_expr.table, ns_type_infer);
    if (ns_return_is_error(ret_l)) return ret_l;
    // array/string indexes are i32 and dict keys use the dict key type, so
    // unsuffixed number literals adopt the right width
    ns_type idx_t = ns_type_is(ret_l.r, NS_TYPE_DICT) ? vm->symbols[ns_type_index(ret_l.r)].ct.key : ns_type_i32;
    ns_return_type ret_r = ns_vm_parse_expr(vm, ctx, n->index_expr.expr, idx_t);
    if (ns_return_is_error(ret_r)) return ret_r;

    ns_type l = ret_l.r;
    ns_type r = ret_r.r;
    // string indexing yields an i32 char code.
    if (ns_type_is(l, NS_TYPE_STRING) && !ns_type_is_array(l)) {
        if (!ns_type_is(r, NS_TYPE_I32)) {
            return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_EVAL, ns_vm_type_mismatch_msg(vm, "index expr type mismatch.", ns_type_i32, r));
        }
        return ns_return_ok(type, ns_type_i32);
    }
    if (ns_type_is(l, NS_TYPE_DICT)) {
        ns_symbol *dict = &vm->symbols[ns_type_index(l)];
        if (!ns_type_match(vm, dict->ct.key, r)) {
            return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_EVAL, ns_vm_type_mismatch_msg(vm, "dict key type mismatch.", dict->ct.key, r));
        }
        return ns_return_ok(type, dict->ct.val);
    }
    if (!ns_type_is_array(l)) {
        return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_EVAL, ns_vm_type_mismatch_label_msg(vm, "index expr type mismatch.", "array, dict, or string", l));
    }
    if (!ns_type_is(r, NS_TYPE_I32)) {
        return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_EVAL, ns_vm_type_mismatch_msg(vm, "index expr type mismatch.", ns_type_i32, r));
    }
    ns_type t = (ns_type){.type = l.type, .ref = l.ref, .array = false, .mut = l.mut, .stack = true, .index = l.index };
    return ns_return_ok(type, t);
}

ns_return_type ns_vm_parse_cast_expr(ns_vm *vm, ns_ast_ctx *ctx, i32 i) {
    ns_ast_t *n = &ctx->nodes[i];
    ns_return_type ret_t = ns_vm_parse_expr(vm, ctx, n->cast_expr.expr, ns_type_infer);
    if (ns_return_is_error(ret_t)) return ret_t;
    ns_type t = ret_t.r;

    ns_return_type ret_cast = ns_vm_parse_type(vm, ctx, n);
    if (ns_return_is_error(ret_cast)) return ret_cast;

    ns_type cast = ret_cast.r;
    n->cast_expr.rt = cast;
    if (ns_type_equals(t, cast)) {
        return ns_return_ok(type, t);
    }

    if (!ns_type_is_array(t) && !ns_type_is_array(cast) && !ns_type_is_ref(cast) &&
        ((ns_type_is(t, NS_TYPE_FP4) && ns_type_is(cast, NS_TYPE_F32)) ||
         (ns_type_is(t, NS_TYPE_F32) && ns_type_is_fp4(cast)))) {
        return ns_return_ok(type, cast);
    }

    ns_type source_number = ns_vm_numeric_type(vm, t);
    ns_type cast_number = ns_vm_numeric_type(vm, cast);
    if (ns_type_is(cast, NS_TYPE_ENUM)) {
        if (ns_type_is_number(source_number) && !ns_type_is_float(source_number) &&
            !ns_type_is(source_number, NS_TYPE_BOOL)) return ns_return_ok(type, cast);
    } else if (ns_type_is_number(source_number) && ns_type_is_number(cast_number)) {
        return ns_return_ok(type, cast);
    }
    // Narrow a union to one of its member types (`u as T`). The interpreter
    // tracks the concrete member tag at runtime, so the value round-trips.
    if (ns_type_is(t, NS_TYPE_UNION) && ns_type_match(vm, t, cast)) {
        return ns_return_ok(type, cast);
    }
    // Widen a member value into a union it belongs to (`v as U`).
    if (ns_type_is(cast, NS_TYPE_UNION) && ns_type_match(vm, cast, t)) {
        return ns_return_ok(type, cast);
    }
    // ns_str t_name = ns_vm_get_type_name(vm, t);
    // ns_str cast_name = ns_vm_get_type_name(vm, cast);
    return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_EVAL, ns_vm_type_mismatch_msg(vm, "cast expr type mismatch.", cast, t));
}

void ns_vm_parse_use_stmt(ns_vm *vm, ns_ast_ctx *ctx) {
    for (i32 i = ctx->section_begin, l = ctx->section_end; i < l; ++i) {
        ns_ast_t n = ctx->nodes[ctx->sections[i]];
        if (n.type != NS_AST_USE_STMT)
            continue;
        ns_str lib = n.use_stmt.lib.val;
        ns_lib_import(vm, lib);
    }
}

ns_type ns_vm_parse_binary_override(ns_vm *vm, ns_type l, ns_type r, ns_token_t op) {
    ns_str l_name = ns_vm_get_type_name(vm, l);
    ns_str r_name = ns_vm_get_type_name(vm, r);
    ns_str fn_name = ns_ops_override_name(l_name, r_name, op);
    ns_symbol *fn = ns_vm_find_symbol(vm, fn_name, true);
    ns_str_free(fn_name);
    return fn ? fn->fn.ret : ns_type_unknown;
}

ns_bool ns_vm_assign_number_compatible(ns_vm *vm, ns_type dst, ns_type src) {
    if (ns_type_is(dst, NS_TYPE_ENUM)) return false;
    dst = ns_vm_numeric_type(vm, dst);
    src = ns_vm_numeric_type(vm, src);
    if (!ns_type_is_number(dst) || !ns_type_is_number(src)) return false;
    if (ns_type_is_float(src) && !ns_type_is_float(dst)) return false;

    i32 dst_size = ns_type_size(vm, dst);
    i32 src_size = ns_type_size(vm, src);
    if (dst_size < src_size) return false;
    return true;
}

ns_return_type ns_vm_parse_binary_ops_number(ns_ast_ctx *ctx, ns_type t, i32 i) {
    ns_ast_t *n = &ctx->nodes[i];
    ns_token_t op = n->binary_expr.op;
    if (n->binary_expr.rt == NS_BINARY_CACHE_NONE) {
        switch (op.type) {
        case NS_TOKEN_ADD_OP: n->binary_expr.rt = op.val.data[0] == '+' ? NS_BINARY_CACHE_ADD : NS_BINARY_CACHE_SUB; break;
        case NS_TOKEN_MUL_OP:
            n->binary_expr.rt = op.val.data[0] == '*' ? NS_BINARY_CACHE_MUL
                              : op.val.data[0] == '/' ? NS_BINARY_CACHE_DIV
                                                     : NS_BINARY_CACHE_MOD;
            break;
        case NS_TOKEN_SHIFT_OP: n->binary_expr.rt = op.val.data[0] == '<' ? NS_BINARY_CACHE_SHL : NS_BINARY_CACHE_SHR; break;
        case NS_TOKEN_LOGIC_OP: n->binary_expr.rt = op.val.data[0] == '&' ? NS_BINARY_CACHE_AND : NS_BINARY_CACHE_OR; break;
        case NS_TOKEN_BITWISE_OP:
            n->binary_expr.rt = op.val.data[0] == '&' ? NS_BINARY_CACHE_BAND
                              : op.val.data[0] == '|' ? NS_BINARY_CACHE_BOR
                                                    : NS_BINARY_CACHE_BXOR;
            break;
        case NS_TOKEN_REL_OP:
            if (op.val.data[0] == '<') n->binary_expr.rt = op.val.len == 1 ? NS_BINARY_CACHE_LT : NS_BINARY_CACHE_LE;
            else n->binary_expr.rt = op.val.len == 1 ? NS_BINARY_CACHE_GT : NS_BINARY_CACHE_GE;
            break;
        case NS_TOKEN_EQ_OP: n->binary_expr.rt = op.val.data[0] == '=' ? NS_BINARY_CACHE_EQ : NS_BINARY_CACHE_NE; break;
        default: break;
        }
    }
    switch (op.type) {
    case NS_TOKEN_ADD_OP:
    case NS_TOKEN_MUL_OP:
    case NS_TOKEN_SHIFT_OP:
    case NS_TOKEN_BITWISE_OP:
        return ns_return_ok(type, t);
    case NS_TOKEN_LOGIC_OP:
    case NS_TOKEN_REL_OP:
    case NS_TOKEN_EQ_OP:
        return ns_return_ok(type, ns_type_bool);
    default:
        return ns_return_error(type, ns_ast_state_loc(ctx, n->state) , NS_ERR_EVAL, "unknown binary ops");
        break;
    }
    return ns_return_ok(type, ns_type_unknown);
}

ns_return_type ns_vm_parse_binary_ops(ns_vm *vm, ns_ast_ctx *ctx, ns_type t, i32 i) {
    ns_ast_t *n = &ctx->nodes[i];
    if (ns_type_is_number(t)) {
        return ns_vm_parse_binary_ops_number(ctx, t, i);
    } else if (ns_type_is(t, NS_TYPE_STRING)) {
        ns_token_t op = n->binary_expr.op;
        if (op.type == NS_TOKEN_ADD_OP && ns_str_equals(op.val, ns_str_cstr("+")))
            return ns_return_ok(type, ns_type_str);
        if (op.type == NS_TOKEN_EQ_OP || op.type == NS_TOKEN_REL_OP)
            return ns_return_ok(type, ns_type_bool);
        ns_type ret = ns_vm_parse_binary_override(vm, t, t, op);
        if (!ns_type_is_unknown(ret)) return ns_return_ok(type, ret);
        return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_EVAL, "unknown string binary ops");
    } else if (ns_type_is(t, NS_TYPE_TYPE)) {
        if (n->binary_expr.op.type == NS_TOKEN_EQ_OP) {
            return ns_return_ok(type, ns_type_bool);
        }
        return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_EVAL,
                               "type values only support equality operators");
    } else {
        ns_token_t op = n->binary_expr.op;
        ns_type ret = ns_vm_parse_binary_override(vm, t, t, op);
        if (!ns_type_is_unknown(ret)) {
            return ns_return_ok(type, ret);
        }
        return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_EVAL, "unknown binary ops");
    }
    return ns_return_ok(type, ns_type_unknown);
}

ns_return_type ns_vm_parse_assign_expr(ns_vm *vm, ns_ast_ctx *ctx, i32 i) {
    ns_ast_t *n = &ctx->nodes[i];
    ns_return_type ret_l = ns_vm_parse_expr(vm, ctx, n->binary_expr.left, ns_type_infer);
    if (ns_return_is_error(ret_l)) return ret_l;
    {
        i32 left = n->binary_expr.left;
        while (ctx->nodes[left].type == NS_AST_EXPR) left = ctx->nodes[left].expr.body;
        if (ctx->nodes[left].type == NS_AST_MEMBER_EXPR && ctx->nodes[left].member_expr.rt.kind == NS_MEMBER_CACHE_SWIZZLE) {
            return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_EVAL,
                                   "cannot assign to a simd swizzle.");
        }
    }
    ns_token_t *root = ns_vm_assign_root(ctx, n->binary_expr.left);
    if (root) {
        ns_symbol *s = ns_vm_find_symbol(vm, root->val, false);
        if (s && s->type == NS_SYMBOL_VALUE && s->is_lit) {
            return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_SYNTAX,
                                   "can't assign to lit value.");
        }
    }
    // the right side adopts the assign target type so number literals unify
    ns_return_type ret_r = ns_vm_parse_expr(vm, ctx, n->binary_expr.right, ret_l.r);
    if (ns_return_is_error(ret_r)) return ret_r;
    ns_type l = ret_l.r;
    ns_type r = ret_r.r;
    if (ns_type_is_fp4(ns_type_set_ref(l, false)) && n->binary_expr.op.type == NS_TOKEN_ASSIGN_OP) {
        return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_EVAL,
                               "fp4 arithmetic requires an explicit conversion to f32.");
    }
    if (!ns_type_equals(l, r)) {
        if (ns_vm_assign_number_compatible(vm, l, r)) {
            return ns_return_ok(type, l);
        }
        return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_EVAL, ns_vm_type_mismatch_msg(vm, "assign expr type mismatch.", l, r));
    }
    return ns_return_ok(type, l);
}

ns_return_type ns_vm_parse_binary_expr(ns_vm *vm, ns_ast_ctx *ctx, i32 i, ns_type t) {
    ns_ast_t *n = &ctx->nodes[i];
    if (n->binary_expr.op.type == NS_TOKEN_ASSIGN_OP || n->binary_expr.op.type == NS_TOKEN_ASSIGN) {
        return ns_vm_parse_assign_expr(vm, ctx, i);
    }

    ns_return_type ret_l = ns_vm_parse_expr(vm, ctx, n->binary_expr.left, t);
    if (ns_return_is_error(ret_l)) return ret_l;
    ns_type l = ns_vm_numeric_type(vm, ret_l.r);
    // the right side adopts the left number type so unsuffixed literals unify
    ns_return_type ret_r = ns_vm_parse_expr(vm, ctx, n->binary_expr.right, ns_type_is_number(l) ? l : t);
    if (ns_return_is_error(ret_r)) return ret_r;

    ns_type r = ns_vm_numeric_type(vm, ret_r.r);

    if (ns_type_is_fp4(ns_type_set_ref(l, false)) || ns_type_is_fp4(ns_type_set_ref(r, false))) {
        return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_EVAL,
                               "fp4 operators require an explicit conversion to f32.");
    }
    if (ns_type_equals(l, r)) {
        return ns_vm_parse_binary_ops(vm, ctx, l, i);
    }

    // try to find override fn
    ns_type ret = ns_vm_parse_binary_override(vm, l, r, n->binary_expr.op);
    if (!ns_type_is_unknown(ret)) {
        return ns_return_ok(type, ret);
    }

    // try upgrade type
    if (ns_type_is_number(l) && ns_type_is_number(r)) {
        ns_type t = ns_vm_number_type_upgrade(l, r);
        if (!ns_type_is_unknown(t))
            return ns_vm_parse_binary_ops(vm, ctx, t, i);
    }

    return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_SYNTAX, ns_vm_type_pair_mismatch_msg(vm, "binary expr type mismatch.", "left", l, "right", r));
}

typedef struct ns_match_label {
    ns_value lo, hi;
    ns_bool range, inclusive;
    i32 arm;
} ns_match_label;

static ns_return_value ns_match_constant(ns_vm *vm, ns_ast_ctx *ctx, i32 label, ns_type key) {
    ns_code_loc loc = ns_ast_state_loc(ctx, ctx->nodes[label].state);
    ns_return_type t = ns_vm_parse_expr(vm, ctx, label, key);
    if (ns_return_is_error(t)) return ns_return_change_type(value, t);
    if (!ns_type_equals(t.r, key) || ns_type_is_array(t.r))
        return ns_return_error(value, loc, NS_ERR_SYNTAX, "match pattern type differs from subject.");
    if (!ns_vm_lit_expr(vm, ctx, label))
        return ns_return_error(value, loc, NS_ERR_SYNTAX, "match pattern must be a compile-time constant.");
    return ns_eval_expr(vm, ctx, label);
}

static ns_bool ns_match_contains(ns_vm *vm, ns_match_label label, ns_value v) {
    if (!label.range) return ns_eval_value_equals(vm, label.lo, v);
    return !ns_eval_integer_less(vm, v, label.lo) &&
           (label.inclusive ? !ns_eval_integer_less(vm, label.hi, v) : ns_eval_integer_less(vm, v, label.hi));
}

static ns_return_void ns_match_patterns(ns_vm *vm, ns_ast_ctx *ctx, i32 arm, ns_type key, ns_match_label **seen) {
    i32 cond = ctx->nodes[arm].if_stmt.condition;
    while (cond) {
        ns_match_pattern p = ns_ast_match_pattern(ctx, cond);
        ns_code_loc loc = ns_ast_state_loc(ctx, ctx->nodes[p.lo].state);
        if (p.hi && !(ns_type_signed(key) || ns_type_unsigned(key)))
            return ns_return_error(void, loc, NS_ERR_SYNTAX, "match range requires an integer subject.");
        ns_return_value lo = ns_match_constant(vm, ctx, p.lo, key);
        if (ns_return_is_error(lo)) return ns_return_change_type(void, lo);
        ns_match_label label = {.arm = arm, .lo = lo.r, .range = p.hi != 0, .inclusive = p.inclusive};
        if (p.hi) {
            ns_return_value hi = ns_match_constant(vm, ctx, p.hi, key);
            if (ns_return_is_error(hi)) return ns_return_change_type(void, hi);
            label.hi = hi.r;
            if (p.inclusive ? ns_eval_integer_less(vm, label.hi, label.lo) : !ns_eval_integer_less(vm, label.lo, label.hi))
                return ns_return_error(void, loc, NS_ERR_SYNTAX, "empty match range.");
        }
        // Intersections include at least one lower bound. Avoid adding one
        // to singletons, which may already be the largest integer.
        for (i32 j = 0; j < (i32)ns_array_length(*seen); j++) {
            ns_match_label prev = (*seen)[j];
            if (ns_match_contains(vm, prev, label.lo) || (label.range && ns_match_contains(vm, label, prev.lo))) {
                if (!prev.range && !label.range)
                    return ns_return_error(void, loc, NS_ERR_SYNTAX, "duplicate match pattern.");
                return ns_return_error(void, loc, NS_ERR_SYNTAX, "overlapping match patterns.");
            }
        }
        ns_array_push(*seen, label);
        cond = p.next;
    }
    return ns_return_ok_void;
}

static int ns_match_order(const void *a, const void *b) {
    u64 x = ((const ns_match_case *)a)->lo, y = ((const ns_match_case *)b)->lo;
    return (x > y) - (x < y);
}

static int ns_match_text_order(const void *a, const void *b) {
    ns_str x = ((const ns_match_case *)a)->text, y = ((const ns_match_case *)b)->text;
    i32 n = x.len < y.len ? x.len : y.len;
    int cmp = n ? memcmp(x.data, y.data, (szt)n) : 0;
    return cmp ? cmp : x.len - y.len;
}

// Split on an existing lower bound, never on hi+1. Each leaf still checks
// membership so holes and half-open endpoints reach the original default.
static i32 ns_match_tree(ns_ast_ctx *ctx, ns_match_case *items, i32 count, i32 fallback, i32 *next) {
    if (count <= 3) {
        i32 branch = fallback;
        while (count) {
            ns_ast_t leaf = ctx->nodes[items[--count].arm];
            leaf.if_stmt.else_body = branch;
            leaf.next = 0;
            branch = (*next)++;
            ctx->nodes[branch] = leaf;
        }
        return branch;
    }
    i32 mid = count / 2;
    ns_match_case pivot = items[mid];
    ns_ast_t arm = ctx->nodes[pivot.arm];
    ns_ast_binary_expr op = ctx->nodes[arm.if_stmt.condition].binary_expr;
    if (op.rt == NS_BINARY_CACHE_AND) op = ctx->nodes[op.left].binary_expr;
    op.op.type = NS_TOKEN_REL_OP;
    op.op.val = ns_str_cstr("<");
    op.rt = NS_BINARY_CACHE_LT;
    i32 test = (*next)++;
    ctx->nodes[test] = (ns_ast_t){.type = NS_AST_BINARY_EXPR, .state = arm.state, .binary_expr = op};
    arm.if_stmt.condition = test;
    arm.if_stmt.body = ns_match_tree(ctx, items, mid, fallback, next);
    arm.if_stmt.else_body = ns_match_tree(ctx, items + mid, count - mid, fallback, next);
    arm.next = 0;
    i32 branch = (*next)++;
    ctx->nodes[branch] = arm;
    return branch;
}

static void ns_match_prepare(ns_vm *vm, ns_ast_ctx *ctx, ns_ast_t *n, ns_match_label *labels, i32 fallback) {
    i32 count = (i32)ns_array_length(labels);
    if (count < 8) return;
    // Retain folded keys, not VM stack addresses. A string hash hit is
    // checked against its original literal before selecting the arm.
    ns_match_plan *p = n->match_expr.plan;
    if (!p) {
        p = ns_malloc(sizeof(*p) + count * (sizeof(ns_match_case) + 2 * sizeof(i32)));
        n->match_expr.plan = p;
    }
    *p = (ns_match_plan){.count = count, .fallback = fallback, .cases = (ns_match_case *)(p + 1),
                         .strings = ns_type_is(labels[0].lo.t, NS_TYPE_STRING)};
    p->slots = (i32 *)(p->cases + count);
    ns_bool single = true;
    for (i32 i = 0; i < count; ++i) {
        ns_match_label l = labels[i];
        if (i && l.arm == labels[i - 1].arm) single = false;
        u64 lo = ns_match_key(vm, l.lo);
        u64 hi = l.range ? ns_match_key(vm, l.hi) - !l.inclusive : lo;
        p->cases[i] = (ns_match_case){.lo = lo, .hi = hi, .arm = l.arm};
        if (p->strings) p->cases[i].text = ns_eval_str(vm, l.lo);
        if (l.range) p->ranges = true;
    }
    qsort(p->cases, count, sizeof(*p->cases), p->strings ? ns_match_text_order : ns_match_order);
    u64 span = p->strings ? 0 : p->cases[count - 1].hi - p->cases[0].lo;
    if (p->strings) p->width = 2 * count;
    else if (span < 2ull * count && span < 4096) p->width = (i32)span + 1;
    memset(p->slots, 0, p->width * sizeof(i32));
    // Each split has at least two leaves per side. Keep large default
    // blocks and grouped labels single-copy, and enum comparisons nominal.
    if (single && !ns_type_is(labels[0].lo.t, NS_TYPE_ENUM) &&
        (!fallback || (ctx->nodes[fallback].compound_stmt.count <= 1 &&
                       fallback - labels[count - 1].arm <= 10))) {
        i32 next = n->match_expr.scratch;
        n->match_expr.tree = ns_match_tree(ctx, p->cases, count, fallback, &next);
    }
    for (i32 i = 0; i < count; ++i) {
        ns_match_case *item = &p->cases[i];
        item->arm = ctx->nodes[item->arm].if_stmt.body;
        if (p->strings) {
            i32 pos = (i32)(item->lo % p->width);
            while (p->slots[pos]) pos = (pos + 1) % p->width;
            p->slots[pos] = i + 1;
        } else if (p->width) {
            for (u64 j = item->lo - p->cases[0].lo; j <= item->hi - p->cases[0].lo; ++j)
                p->slots[j] = item->arm;
        }
    }
}

static ns_return_type ns_vm_parse_match(ns_vm *vm, ns_ast_ctx *ctx, ns_ast_t *n, ns_type expected) {
    ns_ast_t *key = &ctx->nodes[n->match_expr.key];
    ns_return_type t = ns_vm_parse_expr(vm, ctx, key->var_def.expr, ns_type_infer);
    if (ns_return_is_error(t)) return t;
    ns_code_loc loc = ns_ast_state_loc(ctx, n->state);
    ns_bool en = ns_type_is(t.r, NS_TYPE_ENUM);
    if (ns_type_is_array(t.r) || !(en || ns_type_signed(t.r) || ns_type_unsigned(t.r) || ns_type_is(t.r, NS_TYPE_STRING)))
        return ns_return_error(type, loc, NS_ERR_SYNTAX, "match subject must be an integer, enum or string.");
    key->var_def.rt = t.r;
    key->var_def.type_size = ns_type_size(vm, t.r);
    ns_match_label *seen = NULL;
    i32 last = 0, prev = 0;
    for (i32 arm = n->match_expr.first; arm; arm = ctx->nodes[arm].next) {
        ns_return_void check = ns_match_patterns(vm, ctx, arm, t.r, &seen);
        if (ns_return_is_error(check)) {
            ns_array_free(seen);
            return ns_return_change_type(type, check);
        }
        prev = last;
        last = arm;
    }
    if (en && !n->match_expr.fallback) {
        ns_enum_member *members = vm->symbols[t.r.index].en.members;
        for (i32 i = 0; i < (i32)ns_array_length(members); i++) {
            ns_value member = {.t = t.r, .u64 = members[i].value};
            ns_bool covered = false;
            for (i32 j = 0; j < (i32)ns_array_length(seen); j++) {
                if (ns_eval_value_equals(vm, member, seen[j].lo)) { covered = true; break; }
            }
            if (!covered) {
                ns_array_free(seen);
                return ns_return_error(type, loc, NS_ERR_SYNTAX, "non-exhaustive enum match.");
            }
        }
    }
    i32 fallback = n->match_expr.fallback;
    if (en && !fallback) fallback = ctx->nodes[last].if_stmt.body;
    ns_match_prepare(vm, ctx, n, seen, fallback);
    ns_array_free(seen);
    if (!n->match_expr.fallback) {
        if (!en && (n->match_expr.result || n->match_expr.returns))
            return ns_return_error(type, loc, NS_ERR_SYNTAX, "match expression requires else.");
        // All enum values are covered. Make the final arm unconditional
        // so every backend sees a definite result on every path.
        if (en) {
            i32 body = ctx->nodes[last].if_stmt.body;
            if (prev) ctx->nodes[prev].if_stmt.else_body = body;
            else n->match_expr.branch = body;
        }
    }
    ns_type result = ns_type_void;
    for (i32 arm = n->match_expr.first; arm; ) {
        ns_ast_t *a = &ctx->nodes[arm];
        i32 body = a->type == NS_AST_IF_STMT ? a->if_stmt.body : arm;
        if (n->match_expr.result) {
            i32 count = ctx->nodes[body].compound_stmt.count;
            i32 tail = ctx->nodes[body].next;
            for (i32 j = 1; j < count; j++) tail = ctx->nodes[tail].next;
            ns_scope_enter(vm);
            ns_return_void prefix = ns_vm_parse_prefix(vm, ctx, body, count - 1);
            if (ns_return_is_error(prefix)) {
                ns_scope_exit(vm);
                return ns_return_change_type(type, prefix);
            }
            if (ctx->nodes[tail].type == NS_AST_JUMP_STMT) {
                ns_return_void jump = ns_vm_parse_jump_stmt(vm, ctx, tail);
                ns_scope_exit(vm);
                if (ns_return_is_error(jump)) return ns_return_change_type(type, jump);
                if (a->type != NS_AST_IF_STMT) break;
                arm = a->next ? a->next : n->match_expr.fallback;
                continue;
            }
            i32 rhs = ctx->nodes[tail].binary_expr.right;
            ns_return_type val = ns_vm_parse_expr(vm, ctx, rhs, ns_type_is(result, NS_TYPE_VOID) ? expected : result);
            ns_scope_exit(vm);
            if (ns_return_is_error(val)) return val;
            if (ns_type_is(result, NS_TYPE_VOID)) result = val.r;
            if (ns_type_is(result, NS_TYPE_VOID) || !ns_type_equals(result, val.r) ||
                result.array != val.r.array || result.ref != val.r.ref)
                return ns_return_error(type, ns_ast_state_loc(ctx, a->state), NS_ERR_SYNTAX, "match arms must return the same value type.");
        } else {
            ns_scope_enter(vm);
            ns_return_void block = ns_vm_parse_compound_stmt(vm, ctx, body);
            ns_scope_exit(vm);
            if (ns_return_is_error(block)) return ns_return_change_type(type, block);
        }
        if (a->type != NS_AST_IF_STMT) break;
        arm = a->next ? a->next : n->match_expr.fallback;
    }
    if (n->match_expr.result) {
        if (ns_type_is(result, NS_TYPE_VOID))
            return ns_return_error(type, loc, NS_ERR_SYNTAX, "expected match arm value.");
        ns_ast_t *slot = &ctx->nodes[n->match_expr.result];
        slot->var_def.rt = result;
        slot->var_def.type_size = ns_type_size(vm, result);
    }
    return ns_return_ok(type, result);
}

#define ns_vm_parse_case_expr(t, fn) case t: return fn(vm, ctx, i);
ns_return_type ns_vm_parse_expr(ns_vm *vm, ns_ast_ctx *ctx, i32 i, ns_type t) {
    ns_ast_t *n = &ctx->nodes[i];
    switch (n->type) {
    case NS_AST_EXPR: return ns_vm_parse_expr(vm, ctx, n->expr.body, t);
    case NS_AST_MATCH_EXPR: return ns_vm_parse_match(vm, ctx, n, t);
    case NS_AST_BINARY_EXPR: return ns_vm_parse_binary_expr(vm, ctx, i, t);
    case NS_AST_PRIMARY_EXPR: return ns_vm_parse_primary_expr(vm, ctx, i, t);
    case NS_AST_CALL_EXPR: return ns_vm_parse_call_expr(vm, ctx, i);
    case NS_AST_MEMBER_EXPR: return ns_vm_parse_member_expr(vm, ctx, i);
    case NS_AST_GEN_EXPR: return ns_vm_parse_gen_expr(vm, ctx, i);
    case NS_AST_DESIG_EXPR: return ns_vm_parse_desig_expr(vm, ctx, i);
    case NS_AST_UNARY_EXPR: return ns_vm_parse_unary_expr(vm, ctx, i, t);
    case NS_AST_CAST_EXPR: return ns_vm_parse_cast_expr(vm, ctx, i);
    case NS_AST_ARRAY_EXPR: return ns_vm_parse_array_expr(vm, ctx, i, t);
    case NS_AST_INDEX_EXPR: return ns_vm_parse_index_expr(vm, ctx, i);
    case NS_AST_STR_FMT_EXPR: return ns_vm_parse_str_fmt(vm, ctx, i);
    case NS_AST_BLOCK_EXPR: return ns_vm_parse_block_expr(vm, ctx, i, t);
    default: {
        static char msg[96];
        snprintf(msg, sizeof(msg), "unimplemented expr type: %d.", n->type);
        return ns_return_error(type, ns_ast_state_loc(ctx, n->state), NS_ERR_SYNTAX, msg);
    } break;
    }
    return ns_return_ok(type, ns_type_unknown);
}

ns_return_void ns_vm_parse_jump_stmt(ns_vm *vm, ns_ast_ctx *ctx, i32 i) {
    ns_ast_t *n = &ctx->nodes[i];
    switch (n->jump_stmt.label.type) {
    case NS_TOKEN_RETURN: {
        szt l = ns_array_length(vm->call_stack);
        if (l == 0 || vm->call_stack[l - 1].callee == ns_null) {
            return ns_return_error(void, ns_ast_state_loc(ctx, n->state), NS_ERR_SYNTAX, "return stmt not in fn.");
        }
        ns_symbol *callee = vm->call_stack[l - 1].callee;
        ns_fn_symbol *fn = ns_symbol_get_fn(callee);
        if (n->jump_stmt.expr <= 0) {
            // a bare return in a fn/block without a declared return type fixes it to void
            if (ns_type_is(fn->ret, NS_TYPE_INFER)) {
                fn->ret = ns_type_void;
                break;
            }
            if (!ns_type_is(fn->ret, NS_TYPE_VOID)) {
                return ns_return_error(void, ns_ast_state_loc(ctx, n->state), NS_ERR_SYNTAX, "return stmt requires a value in a non-void fn.");
            }
            break;
        }
        // the return expr adopts the fn return type so number literals unify
        ns_return_type ret_t = ns_vm_parse_expr(vm, ctx, n->jump_stmt.expr, fn->ret);
        if (ns_return_is_error(ret_t)) return (ns_return_void){.s = ret_t.s, .e = ret_t.e};
        ns_type t = ret_t.r;

        // a fn/block without a declared return type infers it from its first
        // return stmt (`{ in return 42 }` types as () -> i32)
        if (ns_type_is(fn->ret, NS_TYPE_INFER)) {
            fn->ret = ns_type_set_mut(t, true);
            break;
        }

        // a numeric return slot accepts any numeric expr (converted in
        // ns_eval_return_stmt), matching call args and designated-expr fields
        ns_bool number_ok = !ns_type_is_ref(fn->ret) && !ns_type_is(fn->ret, NS_TYPE_ENUM) &&
                            ns_vm_number_like(vm, fn->ret) && ns_vm_number_like(vm, t);
        if (!number_ok && !ns_type_equals(fn->ret, t) && !ns_type_match(vm, fn->ret, t)) {
            return ns_return_error(void, ns_ast_state_loc(ctx, n->state), NS_ERR_SYNTAX, ns_vm_type_mismatch_msg(vm, "return stmt type mismatch.", fn->ret, t));
        }
    } break;
    case NS_TOKEN_BREAK:
    case NS_TOKEN_CONTINUE:
        break; // loop control: no type checking required
    default:
        return ns_return_error(void, ns_ast_state_loc(ctx, n->state), NS_ERR_SYNTAX, "unknown jump stmt type.");
    }
    return ns_return_ok_void;
}

ns_return_void ns_vm_parse_assert_stmt(ns_vm *vm, ns_ast_ctx *ctx, i32 i) {
    ns_ast_t *n = &ctx->nodes[i];
    ns_return_type ret_t = ns_vm_parse_expr(vm, ctx, n->assert_stmt.expr, ns_type_infer);
    if (ns_return_is_error(ret_t)) return (ns_return_void){.s = ret_t.s, .e = ret_t.e};

    ns_type t = ret_t.r;
    if (!ns_type_is(t, NS_TYPE_BOOL)) {
        return ns_return_error(void, ns_ast_state_loc(ctx, n->state), NS_ERR_SYNTAX, ns_vm_type_mismatch_msg(vm, "assert stmt expr type mismatch.", ns_type_bool, t));
    }

    return ns_return_ok_void;
}

ns_return_void ns_vm_parse_if_stmt(ns_vm *vm, ns_ast_ctx *ctx, i32 i) {
    ns_ast_t *n = &ctx->nodes[i];
    ns_return_type ret_t = ns_vm_parse_expr(vm, ctx, n->if_stmt.condition, ns_type_infer);
    if (ns_return_is_error(ret_t)) return (ns_return_void){.s = ret_t.s, .e = ret_t.e};

    ns_type t = ret_t.r;
    if (!ns_type_is(t, NS_TYPE_BOOL)) {
        ns_ast_t *cond = &ctx->nodes[n->if_stmt.condition];
        return ns_return_error(void, ns_ast_state_loc(ctx, cond->state), NS_ERR_SYNTAX, ns_vm_type_mismatch_msg(vm, "if stmt expr type mismatch.", ns_type_bool, t));
    }

    ns_return_void ret = ns_vm_parse_compound_stmt(vm, ctx, n->if_stmt.body);
    if (ns_return_is_error(ret)) return ret;

    if (n->if_stmt.else_body) {
        // `else if` chains store a nested if-stmt as the else body rather than a
        // compound block; dispatch on the actual node type.
        ns_ast_t *e = &ctx->nodes[n->if_stmt.else_body];
        if (e->type == NS_AST_IF_STMT)
            ret = ns_vm_parse_if_stmt(vm, ctx, n->if_stmt.else_body);
        else
            ret = ns_vm_parse_compound_stmt(vm, ctx, n->if_stmt.else_body);
        if (ns_return_is_error(ret)) return ret;
    }

    return ns_return_ok_void;
}

ns_return_void ns_vm_parse_loop_stmt(ns_vm *vm, ns_ast_ctx *ctx, i32 i) {
    ns_return_void ret;
    ns_ast_t *n = &ctx->nodes[i];
    i32 cond = n->loop_stmt.condition;
    i32 body = n->loop_stmt.body;
    if (n->loop_stmt.do_first) {
        ret = ns_vm_parse_compound_stmt(vm, ctx, body);
        if (ns_return_is_error(ret)) return ret;

        ns_return_type ret_t = ns_vm_parse_expr(vm, ctx, cond, ns_type_infer);
        if (ns_return_is_error(ret_t)) return (ns_return_void){.s = ret_t.s, .e = ret_t.e};

        ns_type t = ret_t.r;
        if (!ns_type_is(t, NS_TYPE_BOOL)) {
            return ns_return_error(void, ns_ast_state_loc(ctx, n->state), NS_ERR_SYNTAX, ns_vm_type_mismatch_msg(vm, "loop stmt expr type mismatch.", ns_type_bool, t));
        }
    } else {
        ns_return_type ret_t = ns_vm_parse_expr(vm, ctx, cond, ns_type_infer);
        if (ns_return_is_error(ret_t)) return (ns_return_void){.s = ret_t.s, .e = ret_t.e};

        ns_type t = ret_t.r;
        if (!ns_type_is(t, NS_TYPE_BOOL)) {
            return ns_return_error(void, ns_ast_state_loc(ctx, n->state), NS_ERR_SYNTAX, ns_vm_type_mismatch_msg(vm, "loop stmt expr type mismatch.", ns_type_bool, t));
        }
        ret = ns_vm_parse_compound_stmt(vm, ctx, body);
        if (ns_return_is_error(ret)) return ret;
    }

    return ns_return_ok_void;
}

ns_return_void ns_vm_parse_for_stmt(ns_vm *vm, ns_ast_ctx *ctx, i32 i) {
    ns_ast_t *n = &ctx->nodes[i];

    ns_ast_t *gen = &ctx->nodes[n->for_stmt.generator];
    ns_return_type ret_t = ns_vm_parse_gen_expr(vm, ctx, n->for_stmt.generator);
    if (ns_return_is_error(ret_t)) return (ns_return_void){.s = ret_t.s, .e = ret_t.e};

    ns_type t = ret_t.r;
    ns_symbol var = (ns_symbol){.type = NS_SYMBOL_VALUE, .val = { .t = t }, .parsed = true};
    var.name = gen->gen_expr.name.val;
    ns_vm_push_symbol_local(vm, var);

    ns_scope_enter(vm);
    ns_return_void ret = ns_vm_parse_compound_stmt(vm, ctx, n->for_stmt.body);
    if (ns_return_is_error(ret)) return ret;
    ns_scope_exit(vm);

    return ns_return_ok_void;
}

ns_return_void ns_vm_parse_local_var_def(ns_vm *vm, ns_ast_ctx *ctx, i32 i) {
    ns_ast_t *n = &ctx->nodes[i];
    ns_symbol s = (ns_symbol){.type = NS_SYMBOL_VALUE, .parsed = true, .is_lit = n->var_def.is_lit};
    s.name = n->var_def.name.val;

    ns_ast_t *type = &ctx->nodes[n->var_def.type];
    ns_return_type ret_l = ns_vm_parse_type(vm, ctx, type);
    if (ns_return_is_error(ret_l)) return ns_return_change_type(void, ret_l);

    ns_type l = ret_l.r;
    if (n->var_def.expr != 0) {
        ns_return_type ret_t = ns_vm_parse_expr(vm, ctx, n->var_def.expr, l);
        if (ns_return_is_error(ret_t)) return (ns_return_void){.s = ret_t.s, .e = ret_t.e};

        ns_type t = ret_t.r;
        if (!ns_type_is(l, NS_TYPE_INFER) && !ns_type_is(t, NS_TYPE_FN) && !ns_type_equals(l, t) && !ns_vm_assign_number_compatible(vm, l, t) && !ns_type_match(vm, l, t)) {
            return ns_return_error(void, ns_ast_state_loc(ctx, n->state), NS_ERR_SYNTAX, ns_vm_type_mismatch_msg(vm, "local var def type mismatch.", l, t));
        }
        s.val.t = ns_type_is(l, NS_TYPE_INFER) ? t : l;
        n->var_def.type_size = ns_type_size(vm, s.val.t);
    }
    if (n->var_def.is_lit) {
        if (!ns_vm_lit_expr(vm, ctx, n->var_def.expr)) {
            return ns_return_error(void, ns_ast_state_loc(ctx, n->state), NS_ERR_SYNTAX,
                                   "lit initializer must be a literal constant expression.");
        }
        if (!ns_vm_lit_type(s.val.t)) {
            return ns_return_error(void, ns_ast_state_loc(ctx, n->state), NS_ERR_SYNTAX,
                                   "lit supports only number, bool, string, and enum values.");
        }
    }
    n->var_def.rt = s.val.t;
    if (ctx->match_count && s.is_lit) {
        ns_return_value v = ns_eval_local_var_def(vm, ctx, i);
        if (ns_return_is_error(v)) return ns_return_change_type(void, v);
        return ns_return_ok_void;
    }
    ns_array_push(vm->symbol_stack, s);
    return ns_return_ok_void;
}

ns_return_void ns_vm_parse_compound_stmt(ns_vm *vm, ns_ast_ctx *ctx, i32 i) {
    return ns_vm_parse_prefix(vm, ctx, i, ctx->nodes[i].compound_stmt.count);
}

static ns_return_void ns_vm_parse_prefix(ns_vm *vm, ns_ast_ctx *ctx, i32 i, i32 count) {
    ns_return_void ret;
    ns_ast_t *expr = &ctx->nodes[i];
    for (i32 e_i = 0; e_i < count; e_i++) {
        i32 expr_i = expr->next;
        expr = &ctx->nodes[expr_i];
        switch (expr->type) {
        case NS_AST_EXPR: {
            ns_return_type type_ret = ns_vm_parse_expr(vm, ctx, expr_i, ns_type_infer);
            if (ns_return_is_error(type_ret)) return ns_return_change_type(void, type_ret);
        } break;
        case NS_AST_JUMP_STMT:
            ret = ns_vm_parse_jump_stmt(vm, ctx, expr_i);
            if (ns_return_is_error(ret)) return ret;
            break;
        case NS_AST_VAR_DEF:
            ret = ns_vm_parse_local_var_def(vm, ctx, expr_i);
            if (ns_return_is_error(ret)) return ret;
            break;
        case NS_AST_ASSERT_STMT:
            ret = ns_vm_parse_assert_stmt(vm, ctx, expr_i);
            if (ns_return_is_error(ret)) return ret;
            break;
        case NS_AST_IF_STMT:
            ret = ns_vm_parse_if_stmt(vm, ctx, expr_i);
            if (ns_return_is_error(ret)) return ret;
            break;
        case NS_AST_FOR_STMT:
            ret = ns_vm_parse_for_stmt(vm, ctx, expr_i);
            if (ns_return_is_error(ret)) return ret;
            break;
        case NS_AST_LOOP_STMT:
            ret = ns_vm_parse_loop_stmt(vm, ctx, expr_i);
            if (ns_return_is_error(ret)) return ret;
            break;
        case NS_AST_CALL_EXPR:
        case NS_AST_BINARY_EXPR:
        case NS_AST_PRIMARY_EXPR:
        case NS_AST_MEMBER_EXPR:
        case NS_AST_GEN_EXPR:
        case NS_AST_DESIG_EXPR:
        case NS_AST_ARRAY_EXPR:
        case NS_AST_INDEX_EXPR:
        case NS_AST_CAST_EXPR:
        case NS_AST_STR_FMT_EXPR:
        case NS_AST_BLOCK_EXPR:
        case NS_AST_UNARY_EXPR: {
            ns_return_type ret_t = ns_vm_parse_expr(vm, ctx, expr_i, ns_type_infer);
            if (ns_return_is_error(ret_t)) return (ns_return_void){.s = ret_t.s, .e = ret_t.e};
        } break;
        default: {
            return ns_return_error(void, ns_ast_state_loc(ctx, expr->state), NS_ERR_SYNTAX, "unimplemented stmt type.");
        } break;
        }
    }
    return ns_return_ok_void;
}

ns_return_void ns_vm_parse_global_expr(ns_vm *vm, ns_ast_ctx *ctx) {
    for (i32 i = ctx->section_begin, l = ctx->section_end; i < l; ++i) {
        i32 s_i = ctx->sections[i];
        ns_ast_t *n = &ctx->nodes[s_i];
        switch (n->type) {
            case NS_AST_EXPR:
            case NS_AST_CALL_EXPR:
            case NS_AST_BINARY_EXPR: { // top-level assignment statements
                ns_return_type ret_t = ns_vm_parse_expr(vm, ctx, s_i, ns_type_infer);
                if (ns_return_is_error(ret_t)) return ns_return_change_type(void, ret_t);
            } break;
            case NS_AST_ASSERT_STMT: {
                ns_return_void ret = ns_vm_parse_assert_stmt(vm, ctx, s_i);
                if (ns_return_is_error(ret)) return ret;
            } break;
            case NS_AST_IF_STMT: {
                ns_return_void ret = ns_vm_parse_if_stmt(vm, ctx, s_i);
                if (ns_return_is_error(ret)) return ret;
            } break;
            case NS_AST_FOR_STMT: {
                ns_return_void ret = ns_vm_parse_for_stmt(vm, ctx, s_i);
                if (ns_return_is_error(ret)) return ret;
            } break;
            case NS_AST_LOOP_STMT: {
                ns_return_void ret = ns_vm_parse_loop_stmt(vm, ctx, s_i);
                if (ns_return_is_error(ret)) return ret;
            } break;
            case NS_AST_JUMP_STMT: {
                ns_return_void ret = ns_vm_parse_jump_stmt(vm, ctx, s_i);
                if (ns_return_is_error(ret)) return ret;
            } break;
            case NS_AST_TYPE_DEF:
            case NS_AST_ENUM_DEF:
            case NS_AST_VAR_DEF:
            case NS_AST_USE_STMT:
            case NS_AST_MODULE_STMT:
            case NS_AST_FN_DEF:
            case NS_AST_OP_FN_DEF:
            case NS_AST_STRUCT_DEF:
            case NS_AST_PROGRAM:
                break; // already parsed
            default: {
                ns_str type = ns_ast_type_to_string(n->type);
                // stmt or expr can not be defined in global level
                if (!vm->repl) ns_warn_to(stderr, "vm parse", "invalid global ast %.*s\n", type.len, type.data);
            } break;
        }
    }
    return ns_return_ok_void;
}

ns_return_void ns_vm_parse_global_as_main(ns_vm *vm, ns_ast_ctx *ctx) {
    ns_call call = (ns_call){.callee = NULL, .scope_top = ns_array_length(vm->scope_stack), .ret = ns_nil, .ret_set = false, .arg_offset = ns_array_length(vm->symbol_stack), .arg_count = 0};
    ns_array_push(vm->call_stack, call);
    ns_scope_enter(vm);
    for (i32 i = ctx->section_begin, l = ctx->section_end; i < l; ++i) {
        i32 s_i = ctx->sections[i];
        ns_ast_t *n = &ctx->nodes[s_i];
        switch (n->type) {
            case NS_AST_EXPR:
            case NS_AST_CALL_EXPR:
            case NS_AST_BINARY_EXPR: { // top-level assignment statements
                ns_return_type ret_t = ns_vm_parse_expr(vm, ctx, s_i, ns_type_infer);
                if (ns_return_is_error(ret_t)) return ns_return_change_type(void, ret_t);
            } break;
            case NS_AST_VAR_DEF: {
                ns_return_void ret = ns_vm_parse_local_var_def(vm, ctx, s_i);
                if (ns_return_is_error(ret)) return ret;
            } break;
            case NS_AST_ASSERT_STMT: {
                ns_return_void ret = ns_vm_parse_assert_stmt(vm, ctx, s_i);
                if (ns_return_is_error(ret)) return ret;
            } break;
            case NS_AST_IF_STMT: {
                ns_return_void ret = ns_vm_parse_if_stmt(vm, ctx, s_i);
                if (ns_return_is_error(ret)) return ret;
            } break;
            case NS_AST_FOR_STMT: {
                ns_return_void ret = ns_vm_parse_for_stmt(vm, ctx, s_i);
                if (ns_return_is_error(ret)) return ret;
            } break;
            case NS_AST_LOOP_STMT: {
                ns_return_void ret = ns_vm_parse_loop_stmt(vm, ctx, s_i);
                if (ns_return_is_error(ret)) return ret;
            } break;
            case NS_AST_JUMP_STMT: {
                ns_return_void ret = ns_vm_parse_jump_stmt(vm, ctx, s_i);
                if (ns_return_is_error(ret)) return ret;
            } break;
            case NS_AST_USE_STMT:
            case NS_AST_MODULE_STMT:
            case NS_AST_FN_DEF:
            case NS_AST_OP_FN_DEF:
            case NS_AST_STRUCT_DEF:
            case NS_AST_TYPE_DEF:
            case NS_AST_ENUM_DEF:
            case NS_AST_PROGRAM:
                break; // already parsed
            default: {
                ns_str type = ns_ast_type_to_string(n->type);
                if (!vm->repl) ns_warn_to(stderr, "vm parse", "invalid global ast %.*s\n", type.len, type.data);
            } break;
        }
    }
    ns_scope_exit(vm);
    (void)ns_array_pop(vm->call_stack);
    return ns_return_ok_void;
}

#define ns_vm_parse_global(fn) \
    ret = fn(vm, ctx); \
    if (ns_return_is_error(ret)) return ns_return_change_type(bool, ret);

static ns_return_bool ns_vm_parse_unit(ns_vm *vm, ns_ast_ctx *ctx, ns_body_cache *cache);

ns_return_bool ns_vm_parse(ns_vm *vm, ns_ast_ctx *ctx) {
    return ns_vm_parse_unit(vm, ctx, NULL);
}

ns_return_bool ns_vm_parse_cached(ns_vm *vm, ns_ast_ctx *ctx, ns_body_cache *cache) {
    if (!cache || vm->parse_names) return ns_vm_parse_unit(vm, ctx, cache);
    ns_parse_names *names = calloc(1, sizeof(*names));
    vm->parse_names = names;
    ns_return_bool result = ns_vm_parse_unit(vm, ctx, cache);
    vm->parse_names = NULL;
    if (names) ns_array_free(names->prev);
    free(names);
    return result;
}

static ns_return_bool ns_vm_parse_unit(ns_vm *vm, ns_ast_ctx *ctx, ns_body_cache *cache) {
    // Zero-initialized string slots must refer to the empty string,
    // regardless of the first literal in the program.
    if (ns_array_length(vm->str_list) == 0) ns_vm_push_string(vm, ns_str_cstr(""));
    ns_vm_parse_use_stmt(vm, ctx);
    
    ns_return_void ret;
    ns_vm_parse_global(ns_vm_parse_name);
    ns_vm_parse_global(ns_vm_parse_enum_def);
    // Resolve type aliases/unions before fn signatures so they can be used as
    // parameter and return types. Member/struct names are already registered by
    // ns_vm_parse_name, so only their type encoding (not layout) is needed here.
    ns_vm_parse_global(ns_vm_parse_type_def);
    ns_vm_parse_global(ns_vm_parse_fn_def_type);
    // Struct layouts must be complete before global var defs: a top-level
    // `let` may initialize with a struct literal or positional constructor,
    // whose field checks need the resolved fields.
    ns_vm_parse_global(ns_vm_parse_struct_def);
    ns_vm_parse_global(ns_vm_parse_struct_def_ref);
    ns_vm_parse_global(ns_vm_parse_var_def);
    if (cache) cache->prepare(cache->user);
    ret = ns_vm_parse_fn_def_body(vm, ctx, cache);
    if (ns_return_is_error(ret)) return ns_return_change_type(bool, ret);

    ns_bool main_fn = ns_vm_find_symbol(vm, ns_str_cstr("main"), false) != ns_null;
    ns_bool main_mod = vm->lib.len == 0 || ns_str_equals(vm->lib, ns_str_cstr("main"));

    // if is not main module, skip top level expr, parse top level var def as global var def
    // if is main module and main fn exists, parse top level expr as global expr, top level var def as global var def
    // if is main module and main fn not exists, create main fn and parse top level expr as main fn body, top level var def as local var def
    if (!main_mod) {
        // Module globals were registered by the common parse pass above; non-main
        // modules intentionally skip executable top-level expressions here.
    } else {
        // REPL expressions are evaluated directly instead of through a
        // synthesized main function, but they still need the same semantic
        // validation as top-level expressions in a module with main.
        if (main_fn || vm->repl) {
            ret = ns_vm_parse_global_expr(vm, ctx);
            if (ns_return_is_error(ret)) return ns_return_change_type(bool, ret);
        } else {
            ret = ns_vm_parse_global_as_main(vm, ctx);
            if (ns_return_is_error(ret)) return ns_return_change_type(bool, ret);
        }
    }

    vm->symbol_top = ns_array_length(vm->symbols);
    if (ctx->check_workgroups) return ns_shader_check_workgroups(vm, ctx);
    return ns_return_ok(bool, true);
}
