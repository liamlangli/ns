// Register a C function, call it from Nanoscript, then read the result in C.
#include "ns_def.h"
#include <stdio.h>

static i32 add(i32 a, i32 b) {
    return a + b;
}

int main(void) {
    ns_vm vm = {0};
    ns_arg_def args[] = {
        {.name = ns_str_cstr("a"), .type = ns_type_i32},
        {.name = ns_str_cstr("b"), .type = ns_type_i32},
    };
    ns_fn_def fn = {
        .name = ns_str_cstr("add"),
        .lib = ns_str_cstr(""),
        .args = args,
        .arg_count = 2,
        .ret = ns_type_i32,
        .fn = add,
    };
    ns_vm_def_fn(&vm, &fn);

    ns_str script = ns_str_cstr("fn main() i32 { return add(1, 2) }\n");
    ns_return_value result = ns_eval(&vm, script, ns_str_cstr("<eval>"));
    ns_return_assert(result);
    if (ns_return_is_error(result)) return 1;

    i32 sum = ns_eval_number_i32(&vm, result.r);
    printf("add(1, 2) = %d\n", sum);
    return sum == 3 ? 0 : 1;
}
