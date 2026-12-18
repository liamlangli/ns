#include "ns_coff.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    ns_amd64_module_bin m = {0};
    ns_amd64_fn_bin fn = {.name = ns_str_cstr("main"), .unwind = {1, 4, 2, 5, 4, 3, 1, 0x50}};
    u8 code[] = {0x55, 0x48, 0x8b, 0xec, 0x48, 0x8d, 0x65, 0x00, 0x5d, 0xc3};
    for (size_t i = 0; i < sizeof(code); ++i) ns_array_push(fn.text, code[i]);
    ns_array_push(m.fns, fn);
    ns_str path = ns_str_cstr("bin/ns_coff_test.obj");
    assert(ns_coff_write(&m, path));
    FILE *f = fopen(path.data, "rb");
    u8 header[300];
    assert(f && fread(header, 1, sizeof(header), f) == sizeof(header));
    fclose(f);
    assert(header[0] == 0x64 && header[1] == 0x86 && header[2] == 7);
    assert(!memcmp(header+60, ".rdata", 6));
    assert(!memcmp(header+180, ".pdata", 6) && header[212] == 3);
    assert(!memcmp(header+260, ".CRT$XCU", 8) && header[292] == 1);
    ns_amd64_call_fixup bad = {.off = sizeof(code), .callee = fn.name};
    ns_array_push(m.fns[0].call_fixups, bad);
    assert(!ns_coff_write(&m, path));
    ns_array_free(m.fns[0].call_fixups);
    ns_array_free(fn.text);
    ns_array_free(m.fns);
    return 0;
}
