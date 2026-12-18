#include "ns_coff.h"
#include "ns_pe.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#endif

typedef struct {
    u8 *data;
    size_t len, cap;
} buf;

static void b_grow(buf *b, size_t n) {
    if (b->len + n <= b->cap) return;
    size_t cap = b->cap ? b->cap * 2 : 256;
    while (cap < b->len + n) cap *= 2;
    b->data = realloc(b->data, cap);
    assert(b->data);
    b->cap = cap;
}
static void b_bytes(buf *b, const void *p, size_t n) {
    b_grow(b, n);
    memcpy(b->data + b->len, p, n);
    b->len += n;
}
static void b_u8(buf *b, u8 v) { b_bytes(b, &v, 1); }
static void b_u16(buf *b, u16 v) {
    u8 d[2] = {(u8)v, (u8)(v >> 8)};
    b_bytes(b, d, 2);
}
static void b_u32(buf *b, u32 v) {
    u8 d[4] = {(u8)v, (u8)(v >> 8), (u8)(v >> 16), (u8)(v >> 24)};
    b_bytes(b, d, 4);
}
static void b_be32(buf *b, u32 v) {
    u8 d[4] = {(u8)(v >> 24), (u8)(v >> 16), (u8)(v >> 8), (u8)v};
    b_bytes(b, d, 4);
}
static void b_zero(buf *b, size_t n) {
    b_grow(b, n);
    memset(b->data + b->len, 0, n);
    b->len += n;
}
static void b_patch32(buf *b, size_t off, u32 v) {
    b->data[off + 0] = (u8)v;
    b->data[off + 1] = (u8)(v >> 8);
    b->data[off + 2] = (u8)(v >> 16);
    b->data[off + 3] = (u8)(v >> 24);
}

static u16 r16(const u8 *p) { return (u16)p[0] | ((u16)p[1] << 8); }
static u32 r32(const u8 *p) { return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24); }
static u64 r64(const u8 *p) { return (u64)r32(p) | ((u64)r32(p + 4) << 32); }

static void write_file_bytes(const char *path, const buf *b) {
    FILE *f = fopen(path, "wb");
    assert(f && fwrite(b->data, 1, b->len, f) == b->len && fclose(f) == 0);
}

static void add_coff_sec(buf *b, const char *name, u32 size, u32 raw_off, u32 rel_off, u16 nrel, u32 flags) {
    size_t n = strlen(name);
    assert(n <= 8);
    b_bytes(b, name, n);
    b_zero(b, 8 - n);
    b_u32(b, 0);
    b_u32(b, 0);
    b_u32(b, size);
    b_u32(b, raw_off);
    b_u32(b, rel_off);
    b_u32(b, 0);
    b_u16(b, nrel);
    b_u16(b, 0);
    b_u32(b, flags);
}

static void add_coff_sym(buf *b, buf *strtab, const char *name, u32 val, u16 sec, u16 type, u8 storage) {
    size_t n = strlen(name);
    if (n <= 8) {
        b_bytes(b, name, n);
        b_zero(b, 8 - n);
    } else {
        if (!strtab->len) b_u32(strtab, 4);
        b_u32(b, 0);
        b_u32(b, (u32)strtab->len);
        b_bytes(strtab, name, n + 1);
    }
    b_u32(b, val);
    b_u16(b, sec);
    b_u16(b, type);
    b_u8(b, storage);
    b_u8(b, 0);
}

static void add_reloc(buf *b, u32 off, u32 sym_idx, u16 type) {
    b_u32(b, off);
    b_u32(b, sym_idx);
    b_u16(b, type);
}

static buf build_short_import(const char *sym, const char *dll) {
    buf b = {0};
    b_u16(&b, 0);
    b_u16(&b, 0xffff);
    b_u16(&b, 0);
    b_u16(&b, 0x8664);
    b_u32(&b, 0);
    b_u32(&b, (u32)(strlen(sym) + 1 + strlen(dll) + 1));
    b_u16(&b, 0);
    b_u16(&b, (1u << 2) | 0u); // IMPORT_NAME | IMPORT_CODE
    b_bytes(&b, sym, strlen(sym) + 1);
    b_bytes(&b, dll, strlen(dll) + 1);
    return b;
}

static buf build_runtime_obj(void) {
    buf b = {0}, str = {0};
    b_u32(&str, 4);
    b_u16(&b, 0x8664);
    b_u16(&b, 3); // .text, .rdata, .tls
    b_u32(&b, 0);
    size_t sym_ptr_off = b.len;
    b_u32(&b, 0);
    b_u32(&b, 5); // ns_rt_set_strtab, _tls_used, rt_ro_sym, rt_tls_sym, common_buf
    b_u16(&b, 0);
    b_u16(&b, 0); // Characteristics

    u32 raw_text = 20 + 3 * 40;
    u32 rel_text = raw_text + 16;
    u32 raw_rdata = rel_text + 4 * 10;
    u32 raw_tls = raw_rdata + 48;
    u32 sym_off = raw_tls + 8;

    add_coff_sec(&b, ".text", 16, raw_text, rel_text, 4, 0x60500020);
    add_coff_sec(&b, ".rdata", 48, raw_rdata, 0, 0, 0x40400040);
    add_coff_sec(&b, ".tls", 8, raw_tls, 0, 0, 0xc0400040);

    // .text: [0..3]=0x12345678 (reloc type 0 no-op), [4..7]=SECREL(.tls), [8..11]=SECREL(.rdata), [12..15]=REL32(common_buf)
    b_u32(&b, 0x12345678);
    b_u32(&b, 0);
    b_u32(&b, 0);
    b_u32(&b, 0);

    add_reloc(&b, 0, 3, 0);  // IMAGE_REL_AMD64_ABSOLUTE
    add_reloc(&b, 4, 3, 11); // IMAGE_REL_AMD64_SECREL -> rt_tls_sym (.tls+4)
    add_reloc(&b, 8, 2, 11); // IMAGE_REL_AMD64_SECREL -> rt_ro_sym (.rdata+40)
    add_reloc(&b, 12, 4, 4); // IMAGE_REL_AMD64_REL32 -> common_buf (COMMON size 16)

    // .rdata: 40 bytes _tls_used + 8 bytes rt_ro_sym
    b_zero(&b, 48);
    // .tls: 8 bytes
    b_zero(&b, 8);

    assert(b.len == sym_off);
    b_patch32(&b, sym_ptr_off, sym_off);
    add_coff_sym(&b, &str, "ns_rt_set_strtab", 0, 1, 32, 2);
    add_coff_sym(&b, &str, "_tls_used", 0, 2, 0, 2);
    add_coff_sym(&b, &str, "rt_ro_sym", 40, 2, 0, 2);
    add_coff_sym(&b, &str, "rt_tls_sym", 4, 3, 0, 2);
    add_coff_sym(&b, &str, "common_buf", 16, 0, 0, 2); // COMMON symbol

    b_patch32(&str, 0, (u32)str.len);
    b_bytes(&b, str.data, str.len);
    free(str.data);
    return b;
}

static buf build_simple_obj(const char *sym_name, const char *ext_name, u8 byte0) {
    buf b = {0}, str = {0};
    b_u32(&str, 4);
    u16 nsym = ext_name ? 2 : 1;
    u16 nrel = ext_name ? 1 : 0;
    b_u16(&b, 0x8664);
    b_u16(&b, 1);
    b_u32(&b, 0);
    u32 raw_text = 20 + 40;
    u32 rel_text = raw_text + 8;
    u32 sym_off = rel_text + nrel * 10;
    b_u32(&b, sym_off);
    b_u32(&b, nsym);
    b_u16(&b, 0);
    b_u16(&b, 0); // Characteristics

    add_coff_sec(&b, ".text", 8, raw_text, nrel ? rel_text : 0, nrel, 0x60500020);
    u8 code[8] = {byte0, 0xe8, 0, 0, 0, 0, 0xc3, 0x90};
    b_bytes(&b, code, sizeof(code));
    if (ext_name) add_reloc(&b, 2, 1, 4);

    assert(b.len == sym_off);
    add_coff_sym(&b, &str, sym_name, 0, 1, 32, 2);
    if (ext_name) add_coff_sym(&b, &str, ext_name, 0, 0, 0, 2);
    b_patch32(&str, 0, (u32)str.len);
    b_bytes(&b, str.data, str.len);
    free(str.data);
    return b;
}

static void append_ar_hdr(buf *ar, const char *name, size_t size) {
    char hdr[60];
    snprintf(hdr, sizeof(hdr), "%-16s0           0     0     100644  %-10zu`\n", name, size);
    b_bytes(ar, hdr, 60);
}

static buf build_archive(void) {
    buf ext_obj = build_simple_obj("ext_helper", "GetLastError", 0x90);
    buf unused_obj = build_simple_obj("unused_fn", "must_not_be_pulled", 0xcc);
    buf imp1 = build_short_import("ExitProcess", "KERNEL32.dll");
    buf imp2 = build_short_import("GetLastError", "kernel32.dll");

    const char *syms[5] = {"ext_helper", "unused_fn", "__imp_ExitProcess", "ExitProcess", "GetLastError"};
    // Map each symbol to member index 0..3.
    int map[5] = {0, 1, 2, 2, 3};

    buf symtab = {0};
    b_be32(&symtab, 5);
    size_t offs_pos = symtab.len;
    b_zero(&symtab, 5 * 4);
    for (int i = 0; i < 5; ++i) b_bytes(&symtab, syms[i], strlen(syms[i]) + 1);

    buf ar = {0};
    b_bytes(&ar, "!<arch>\n", 8);
    append_ar_hdr(&ar, "/", symtab.len);
    size_t symtab_off = ar.len;
    b_bytes(&ar, symtab.data, symtab.len);
    if (ar.len & 1) b_u8(&ar, '\n');

    buf members[4] = {ext_obj, unused_obj, imp1, imp2};
    u32 member_offs[4];
    for (int i = 0; i < 4; ++i) {
        member_offs[i] = (u32)ar.len;
        char mname[16];
        snprintf(mname, sizeof(mname), "m%d.o/", i);
        append_ar_hdr(&ar, mname, members[i].len);
        b_bytes(&ar, members[i].data, members[i].len);
        if (ar.len & 1) b_u8(&ar, '\n');
        free(members[i].data);
    }

    for (int i = 0; i < 5; ++i) {
        u32 off = member_offs[map[i]];
        ar.data[symtab_off + offs_pos + i * 4 + 0] = (u8)(off >> 24);
        ar.data[symtab_off + offs_pos + i * 4 + 1] = (u8)(off >> 16);
        ar.data[symtab_off + offs_pos + i * 4 + 2] = (u8)(off >> 8);
        ar.data[symtab_off + offs_pos + i * 4 + 3] = (u8)off;
    }
    free(symtab.data);
    return ar;
}

static u32 find_sec_raw(const u8 *pe, u32 opt_off, u16 nsec, u32 rva, u32 *out_rva) {
    const u8 *sh = pe + opt_off + 240;
    for (u16 i = 0; i < nsec; ++i) {
        u32 vsz = r32(sh + i * 40 + 8);
        u32 va = r32(sh + i * 40 + 12);
        u32 raw = r32(sh + i * 40 + 20);
        if (rva >= va && rva < va + vsz) {
            if (out_rva) *out_rva = va;
            return raw + (rva - va);
        }
    }
    assert(0 && "unmapped RVA");
    return 0;
}

int main(void) {
    // 1. Program object via ns_coff_write().
    ns_amd64_module_bin m = {0};
    ns_amd64_fn_bin helper = {.name = ns_str_cstr("fn_long_helper"), .unwind = {1, 4, 2, 5, 4, 3, 1, 0x50}};
    u8 hcode[] = {0x55, 0x48, 0x8b, 0xec, 0xe8, 0, 0, 0, 0, 0x5d, 0xc3};
    for (size_t i = 0; i < sizeof(hcode); ++i) ns_array_push(helper.text, hcode[i]);
    ns_array_push(helper.call_fixups, ((ns_amd64_call_fixup){.off = 5, .callee = ns_str_cstr("ext_helper"), .kind = 0}));

    ns_amd64_fn_bin main_fn = {.name = ns_str_cstr("main"), .unwind = {1, 4, 2, 5, 4, 3, 1, 0x50}};
    u8 mcode[] = {0x55, 0x48, 0x8b, 0xec, 0xe8, 0, 0, 0, 0, 0x48, 0x8d, 0x05, 0, 0, 0, 0, 0xe8, 0, 0, 0, 0, 0x5d, 0xc3};
    for (size_t i = 0; i < sizeof(mcode); ++i) ns_array_push(main_fn.text, mcode[i]);
    ns_array_push(main_fn.call_fixups, ((ns_amd64_call_fixup){.off = 5, .callee = ns_str_cstr("fn_long_helper"), .kind = 0}));
    ns_array_push(main_fn.call_fixups, ((ns_amd64_call_fixup){.off = 12, .callee = ns_str_cstr("fn_long_helper"), .kind = 1}));
    ns_array_push(main_fn.call_fixups, ((ns_amd64_call_fixup){.off = 17, .callee = ns_str_cstr("ExitProcess"), .kind = 0}));

    ns_array_push(m.fns, helper);
    ns_array_push(m.fns, main_fn);
    char *strs[] = {"", "hello"};
    i32 lens[] = {0, 5};
    m.strtab = strs;
    m.strlens = lens;
    m.nstr = 2;
    assert(ns_coff_write(&m, ns_str_cstr("bin/ns_pe_link_prog.obj")));
    ns_array_free(m.fns[0].call_fixups);
    ns_array_free(m.fns[1].call_fixups);
    ns_array_free(m.fns[0].text);
    ns_array_free(m.fns[1].text);
    ns_array_free(m.fns);

    buf rt = build_runtime_obj();
    write_file_bytes("bin/ns_pe_link_rt.obj", &rt);
    free(rt.data);

    buf ar = build_archive();
    write_file_bytes("bin/ns_pe_link_lib.a", &ar);
    free(ar.data);

    buf empty_ar = {0};
    b_bytes(&empty_ar, "!<arch>\n", 8);
    append_ar_hdr(&empty_ar, "readme.txt/", 4);
    b_bytes(&empty_ar, "test", 4);
    write_file_bytes("bin/ns_pe_link_empty.a", &empty_ar);
    free(empty_ar.data);

    buf nosym_obj = {0};
    b_u16(&nosym_obj, 0x8664);
    b_u16(&nosym_obj, 1);
    b_u32(&nosym_obj, 0);
    b_u32(&nosym_obj, 0);
    b_u32(&nosym_obj, 0);
    b_u16(&nosym_obj, 0);
    b_u16(&nosym_obj, 0);
    add_coff_sec(&nosym_obj, ".rdata", 4, 20 + 40, 0, 0, 0x40400040);
    b_u32(&nosym_obj, 0xdeadbeef);
    write_file_bytes("bin/ns_pe_link_nosym.obj", &nosym_obj);
    free(nosym_obj.data);

    const char *inputs[] = {"bin/ns_pe_link_prog.obj", "bin/ns_pe_link_rt.obj", "bin/ns_pe_link_lib.a",
                            "bin/ns_pe_link_empty.a", "bin/ns_pe_link_nosym.obj", NULL};
    ns_pe_link(inputs, "bin/ns_pe_link_test.exe");

    FILE *f = fopen("bin/ns_pe_link_test.exe", "rb");
    assert(f && fseek(f, 0, SEEK_END) == 0);
    long sz = ftell(f);
    assert(sz > 1024);
    rewind(f);
    u8 *pe = malloc((size_t)sz);
    assert(pe && fread(pe, 1, (size_t)sz, f) == (size_t)sz);
    fclose(f);

    u32 pe_off = r32(pe + 60);
    assert(pe[0] == 'M' && pe[1] == 'Z');
    assert(memcmp(pe + pe_off, "PE\0\0", 4) == 0);
    u16 machine = r16(pe + pe_off + 4);
    u16 nsec = r16(pe + pe_off + 6);
    u16 opt_sz = r16(pe + pe_off + 20);
    assert(machine == 0x8664 && nsec == 10 && opt_sz == 240);

    u32 opt_off = pe_off + 24;
    assert(r16(pe + opt_off) == 0x020b);
    assert((r16(pe + opt_off + 70) & 0x140) == 0x140); // ASLR + NX
    assert(r64(pe + opt_off + 72) == 67108864ULL);    // 64 MiB stack reserve
    assert(r32(pe + opt_off + 16) >= 4096);             // entry point (main)

    // .pdata sorted runtime functions (data_dir[3])
    u32 pd_rva = r32(pe + opt_off + 112 + 3 * 8);
    u32 pd_sz = r32(pe + opt_off + 112 + 3 * 8 + 4);
    assert(pd_rva && pd_sz == 24);
    u32 pd_raw = find_sec_raw(pe, opt_off, nsec, pd_rva, NULL);
    u32 pd0 = r32(pe + pd_raw), pd1 = r32(pe + pd_raw + 12);
    assert(pd0 < pd1 && r32(pe + pd_raw + 4) > pd0 && r32(pe + pd_raw + 16) > pd1);

    // .reloc base relocations (data_dir[5])
    u32 rel_rva = r32(pe + opt_off + 112 + 5 * 8);
    u32 rel_sz = r32(pe + opt_off + 112 + 5 * 8 + 4);
    assert(rel_rva && rel_sz > 0);

    // .tls directory (data_dir[9])
    u32 tls_rva = r32(pe + opt_off + 112 + 9 * 8);
    u32 tls_sz = r32(pe + opt_off + 112 + 9 * 8 + 4);
    assert(tls_rva && tls_sz == 40);

    // Merged case-insensitive import table (data_dir[1] == 2 * 20 bytes: 1 DLL + 1 terminator)
    u32 imp_rva = r32(pe + opt_off + 112 + 1 * 8);
    u32 imp_sz = r32(pe + opt_off + 112 + 1 * 8 + 4);
    assert(imp_rva && imp_sz == 40);
    u32 imp_raw = find_sec_raw(pe, opt_off, nsec, imp_rva, NULL);
    assert(r32(pe + imp_raw) != 0 && r32(pe + imp_raw + 20) == 0); // single descriptor!
    u32 iat_rva = r32(pe + opt_off + 112 + 12 * 8);
    u32 iat_sz = r32(pe + opt_off + 112 + 12 * 8 + 4);
    assert(iat_rva == r32(pe + imp_raw + 16) && iat_sz == 24); // 2 entries + null

    // Verify rt .text relocations: type 0 preserved 0x12345678, SECREL(.tls)=4, SECREL(.rdata), COMMON resolved.
    // Find rt .text by reading the target of the final jmp ns_rt_set_strtab in prog .text.
    const u8 *sh = pe + opt_off + 240;
    u32 text_raw = r32(sh + 0 * 40 + 20);
    u32 text_va = r32(sh + 0 * 40 + 12);
    u32 bss_vsz = r32(sh + 3 * 40 + 8);
    assert(bss_vsz >= 16);
    // In prog.obj: helper(11) + main(23) + strtab_init(25) = 59 bytes; jmp rel32 disp is at offset 55..58.
    u32 jmp_disp = r32(pe + text_raw + 55);
    u32 rt_text_rva = text_va + 59 + jmp_disp;
    u32 rt_text_off = text_raw + (rt_text_rva - text_va);
    assert(r32(pe + rt_text_off + 0) == 0x12345678);
    assert(r32(pe + rt_text_off + 4) == 4);
    // empty_list (16 bytes) + prog.rdata (15 bytes, aligned to 8 -> 16 bytes) = 32; rt_ro_sym is at +40.
    assert(r32(pe + rt_text_off + 8) == 32 + 40);

    free(pe);

#ifndef _WIN32
    // Verify unresolved symbol and duplicate symbol diagnostics exit non-zero.
    buf bad_undef = build_simple_obj("main", "missing_external_sym", 0xc3);
    write_file_bytes("bin/ns_pe_link_bad_undef.obj", &bad_undef);
    free(bad_undef.data);
    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        FILE *dn = freopen("/dev/null", "w", stderr);
        (void)dn;
        const char *in[] = {"bin/ns_pe_link_bad_undef.obj", NULL};
        ns_pe_link(in, "bin/ns_pe_link_bad.exe");
        _exit(0);
    }
    int st = 0;
    assert(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) != 0);

    buf dup1 = build_simple_obj("main", NULL, 0xc3);
    buf dup2 = build_simple_obj("main", NULL, 0x90);
    write_file_bytes("bin/ns_pe_link_dup1.obj", &dup1);
    write_file_bytes("bin/ns_pe_link_dup2.obj", &dup2);
    free(dup1.data);
    free(dup2.data);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        FILE *dn = freopen("/dev/null", "w", stderr);
        (void)dn;
        const char *in[] = {"bin/ns_pe_link_dup1.obj", "bin/ns_pe_link_dup2.obj", NULL};
        ns_pe_link(in, "bin/ns_pe_link_bad.exe");
        _exit(0);
    }
    assert(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) != 0);
#endif

    printf("PASS: ns_pe_link_test\n");
    return 0;
}
