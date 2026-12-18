#include "ns_coff.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static u16 r16(const u8 *p) { return (u16)p[0] | ((u16)p[1] << 8); }
static u32 r32(const u8 *p) { return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24); }

static const char *coff_sym_name(const u8 *sym, const u8 *strtab, u32 strsize) {
    if (r32(sym) != 0) {
        static char short_buf[9];
        memcpy(short_buf, sym, 8);
        short_buf[8] = '\0';
        return short_buf;
    }
    u32 off = r32(sym + 4);
    assert(off < strsize);
    return (const char *)(strtab + off);
}

int main(void) {
    ns_amd64_module_bin m = {0};

    ns_amd64_fn_bin helper = {.name = ns_str_cstr("helper_long_name"), .unwind = {1, 4, 2, 5, 4, 3, 1, 0x50}};
    u8 helper_code[] = {0x55, 0x48, 0x8b, 0xec, 0xe8, 0xaa, 0xbb, 0xcc, 0xdd, 0x48, 0x8d, 0x05, 1, 2, 3, 4, 0x5d, 0xc3};
    for (size_t i = 0; i < sizeof(helper_code); ++i) ns_array_push(helper.text, helper_code[i]);
    ns_array_push(helper.call_fixups, ((ns_amd64_call_fixup){.off = 5, .callee = ns_str_cstr("ext_fn"), .kind = 0}));
    ns_array_push(helper.call_fixups, ((ns_amd64_call_fixup){.off = 12, .callee = ns_str_cstr("helper_long_name"), .kind = 1}));

    ns_amd64_fn_bin fn = {.name = ns_str_cstr("main"), .unwind = {1, 4, 2, 5, 4, 3, 1, 0x50}};
    u8 main_code[] = {0x55, 0x48, 0x8b, 0xec, 0xe8, 0, 0, 0, 0, 0xe8, 0, 0, 0, 0, 0x5d, 0xc3};
    for (size_t i = 0; i < sizeof(main_code); ++i) ns_array_push(fn.text, main_code[i]);
    ns_array_push(fn.call_fixups, ((ns_amd64_call_fixup){.off = 5, .callee = ns_str_cstr("helper_long_name"), .kind = 0}));
    ns_array_push(fn.call_fixups, ((ns_amd64_call_fixup){.off = 10, .callee = ns_str_cstr("ns_rt_set_strtab"), .kind = 0}));

    ns_array_push(m.fns, helper);
    ns_array_push(m.fns, fn);

    char *strs[] = {"", "hello"};
    i32 lens[] = {0, 5};
    m.strtab = strs;
    m.strlens = lens;
    m.nstr = 2;

    ns_str path = ns_str_cstr("bin/ns_coff_test.obj");
    assert(ns_coff_write(&m, path));

    FILE *f = fopen(path.data, "rb");
    assert(f && fseek(f, 0, SEEK_END) == 0);
    long fsize = ftell(f);
    assert(fsize > 300);
    rewind(f);
    u8 *buf = malloc((size_t)fsize);
    assert(buf && fread(buf, 1, (size_t)fsize, f) == (size_t)fsize);
    fclose(f);

    assert(r16(buf) == 0x8664 && r16(buf + 2) == 7);
    u32 sym_off = r32(buf + 8);
    u32 nsyms = r32(buf + 12);
    assert(r16(buf + 16) == 0);
    assert(sym_off + 18ULL * nsyms + 4 <= (u64)fsize);

    const u8 *strtab = buf + sym_off + 18ULL * nsyms;
    u32 strsize = r32(strtab);
    assert(sym_off + 18ULL * nsyms + strsize == (u64)fsize);

    const char *expected_sec[7] = {".text", ".rdata", ".data", ".bss", ".pdata", ".xdata", ".CRT$XCU"};
    for (int i = 0; i < 7; ++i) {
        const u8 *sh = buf + 20 + 40 * i;
        assert(memcmp(sh, expected_sec[i], strlen(expected_sec[i])) == 0);
    }

    const u8 *text_sh = buf + 20 + 40 * 0;
    const u8 *rdata_sh = buf + 20 + 40 * 1;
    const u8 *data_sh = buf + 20 + 40 * 2;
    const u8 *pdata_sh = buf + 20 + 40 * 4;
    const u8 *xdata_sh = buf + 20 + 40 * 5;
    const u8 *init_sh = buf + 20 + 40 * 6;

    // .rdata holds two u32 lengths (0, 5) followed by "\0hello\0".
    assert(r32(rdata_sh + 16) == 15);
    const u8 *rdata = buf + r32(rdata_sh + 20);
    assert(r32(rdata) == 0 && r32(rdata + 4) == 5);
    assert(memcmp(rdata + 8, "\0hello\0", 7) == 0);

    // .data holds two 64-bit string pointers with ADDR64 relocations.
    assert(r32(data_sh + 16) == 16 && r16(data_sh + 32) == 2);
    const u8 *data_rel = buf + r32(data_sh + 24);
    assert(r16(data_rel + 8) == 1 && r16(data_rel + 18) == 1);

    // .pdata / .xdata cover both functions (3 ADDR32NB relocs per function).
    assert(r32(pdata_sh + 16) == 24 && r16(pdata_sh + 32) == 6);
    assert(r32(xdata_sh + 16) == 16);

    // .CRT$XCU holds one 64-bit initializer pointer.
    assert(r32(init_sh + 16) == 8 && r16(init_sh + 32) == 1);

    // .text fixups were zeroed and have REL32 relocations (4 in fns + 3 in strtab init).
    const u8 *text = buf + r32(text_sh + 20);
    assert(r32(text + 5) == 0 && r32(text + 12) == 0);
    assert(r16(text_sh + 32) == 7);

    // Verify symbol table entries, long name via string table, and deduplicated ns_rt_set_strtab.
    int rt_count = 0, helper_found = 0, main_found = 0, ext_found = 0;
    for (u32 i = 0; i < nsyms; ++i) {
        const u8 *sym = buf + sym_off + 18 * i;
        const char *name = coff_sym_name(sym, strtab, strsize);
        u16 sec = r16(sym + 12);
        u8 storage = sym[16];
        if (strcmp(name, "ns_rt_set_strtab") == 0) {
            assert(sec == 0 && storage == 2);
            rt_count++;
        } else if (strcmp(name, "helper_long_name") == 0) {
            assert(r32(sym) == 0 && sec == 1 && storage == 3);
            helper_found = 1;
        } else if (strcmp(name, "main") == 0) {
            assert(sec == 1 && storage == 2);
            main_found = 1;
        } else if (strcmp(name, "ext_fn") == 0) {
            assert(sec == 0 && storage == 2);
            ext_found = 1;
        }
    }
    assert(rt_count == 1 && helper_found && main_found && ext_found);

    // Rejection cases: out-of-bounds fixup, duplicate function name, invalid unwind version.
    ns_array_push(m.fns[0].call_fixups, ((ns_amd64_call_fixup){.off = sizeof(helper_code), .callee = helper.name}));
    assert(!ns_coff_write(&m, path));
    ns_array_pop(m.fns[0].call_fixups);

    m.fns[1].name = helper.name;
    assert(!ns_coff_write(&m, path));
    m.fns[1].name = ns_str_cstr("main");

    m.fns[0].unwind[0] = 2;
    assert(!ns_coff_write(&m, path));

    free(buf);
    ns_array_free(m.fns[0].call_fixups);
    ns_array_free(m.fns[1].call_fixups);
    ns_array_free(m.fns[0].text);
    ns_array_free(m.fns[1].text);
    ns_array_free(m.fns);
    printf("PASS: ns_coff_test\n");
    return 0;
}
