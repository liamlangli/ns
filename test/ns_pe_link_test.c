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

static void add_coff_sym_aux_sec(buf *b, buf *strtab, const char *name, u32 val, u16 sec,
                                 u32 len, u16 nrel, u16 assoc_sec, u8 selection) {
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
    b_u16(b, 0);
    b_u8(b, 3); // IMAGE_SYM_CLASS_STATIC
    b_u8(b, 1); // 1 aux record
    // Section aux record (18 bytes)
    b_u32(b, len);
    b_u16(b, nrel);
    b_u16(b, 0); // NumberOfLinenumbers
    b_u32(b, 0); // CheckSum
    b_u16(b, assoc_sec);
    b_u8(b, selection);
    b_u8(b, 0);
    b_u16(b, 0); // HighNumber
}

static buf build_msvc_comdat_obj(u8 marker_byte) {
    buf b = {0}, str = {0};
    b_u32(&str, 4);
    // Sections: 1=.drectve (LNK_INFO), 2=.text (COMDAT ANY), 3=.pdata (COMDAT ASSOC->2), 4=.text (main/caller)
    b_u16(&b, 0x8664);
    b_u16(&b, 4);
    b_u32(&b, 0);
    u32 raw_drectve = 20 + 4 * 40;
    u32 raw_comdat = raw_drectve + 8;
    u32 raw_pdata = raw_comdat + 4;
    u32 rel_pdata = raw_pdata + 12;
    u32 raw_caller = rel_pdata + 20;
    u32 rel_caller = raw_caller + 12;
    u32 sym_off = rel_caller + 40;
    b_u32(&b, sym_off);
    // Symbols: 0=.text(comdat)+aux(1), 2=.pdata+aux(3), 4=comdat_fn, 5=main_fn, 6=WinCodeFn, 7=__imp_WinCodeFn, 8=WinDataSym
    b_u32(&b, 9);
    b_u16(&b, 0);
    b_u16(&b, 0);

    add_coff_sec(&b, ".drectve", 8, raw_drectve, 0, 0, 0x00100200); // IMAGE_SCN_LNK_INFO
    add_coff_sec(&b, ".text", 4, raw_comdat, 0, 0, 0x60501020);     // COMDAT code
    add_coff_sec(&b, ".pdata", 12, raw_pdata, rel_pdata, 2, 0x40301040); // COMDAT assoc
    add_coff_sec(&b, ".text", 12, raw_caller, rel_caller, 4, 0x60500020);

    b_bytes(&b, "/DEFAULT", 8);
    u8 ccode[4] = {marker_byte, 0x90, 0x90, 0xc3};
    b_bytes(&b, ccode, 4);
    // .pdata entry (12 bytes)
    b_u32(&b, 0);
    b_u32(&b, 4);
    b_u32(&b, 0);
    add_reloc(&b, 0, 4, 3); // ADDR32NB -> comdat_fn
    add_reloc(&b, 4, 4, 3); // ADDR32NB -> comdat_fn
    // caller: [0..3]=call comdat_fn (4), [4..5]=SECTION(comdat_fn) (10), [6..9]=REL32 WinCodeFn (4), [10..11]=call __imp_WinCodeFn
    // Actually keep simple: [0..3]=REL32(comdat_fn), [4..5]=SECTION(comdat_fn), [6..9]=REL32(WinCodeFn), [10..11] dummy + change to 14 bytes? Just overwrite 4..7 with REL32(__imp_WinCodeFn)!
    // Better: 12 bytes: [0..3]=REL32(comdat_fn), [4..5]=SECTION(comdat_fn), [6..9]=REL32(WinCodeFn) -> 10 bytes, [10..11] pad
    // Wait: let's put 4 relocs on 12 bytes: [0..3]=REL32(comdat_fn), [4..7]=REL32(WinCodeFn), [8..11]=REL32(__imp_WinCodeFn)? Need room for SECTION too -> check 4th reloc!
    // Use 4 bytes at 0..3=REL32(comdat_fn), 4..7=REL32(WinCodeFn), 8..11=REL32(__imp_WinCodeFn); wait where to test SECTION? Put it at offset 10 of a 12-byte section? Or reuse pdata offset 8!
    // Put SECTION at pdata? No, caller is 12 bytes: offset 0..3=REL32(comdat_fn), 4..7=REL32(WinCodeFn), 8..9=SECTION(comdat_fn), 10..11=pad; wait we want __imp_WinCodeFn too.
    // Just test __imp_WinCodeFn in second object below!
    u8 caller_code[12] = {0};
    b_bytes(&b, caller_code, 12);
    add_reloc(&b, 0, 4, 4);  // REL32 -> comdat_fn
    add_reloc(&b, 4, 6, 4);  // REL32 -> WinCodeFn
    add_reloc(&b, 8, 4, 10); // IMAGE_REL_AMD64_SECTION -> comdat_fn
    add_reloc(&b, 10, 0, 0); // ABSOLUTE (ignored)

    assert(b.len == sym_off);
    add_coff_sym_aux_sec(&b, &str, ".text", 0, 2, 4, 0, 0, 2);    // selection = ANY (2)
    add_coff_sym_aux_sec(&b, &str, ".pdata", 0, 3, 12, 2, 2, 5);  // selection = ASSOCIATIVE (5) -> sec 2
    add_coff_sym(&b, &str, "comdat_fn", 0, 2, 32, 2);
    add_coff_sym(&b, &str, "main", 0, 4, 32, 2);
    add_coff_sym(&b, &str, "WinCodeFn", 0, 0, 0, 2);
    add_coff_sym(&b, &str, "__imp_WinCodeFn", 0, 0, 0, 2);
    add_coff_sym(&b, &str, "WinDataSym", 0, 0, 0, 2);
    b_patch32(&str, 0, (u32)str.len);
    b_bytes(&b, str.data, str.len);
    free(str.data);
    return b;
}

static buf build_msvc_dup_comdat_obj(void) {
    buf b = {0}, str = {0};
    b_u32(&str, 4);
    // Duplicate COMDAT ANY section + associative .pdata + a normal caller referencing discarded comdat_fn and __imp_WinCodeFn
    b_u16(&b, 0x8664);
    b_u16(&b, 3);
    b_u32(&b, 0);
    u32 raw_comdat = 20 + 3 * 40;
    u32 raw_pdata = raw_comdat + 4;
    u32 rel_pdata = raw_pdata + 12;
    u32 raw_caller = rel_pdata + 10;
    u32 rel_caller = raw_caller + 8;
    u32 sym_off = rel_caller + 20;
    b_u32(&b, sym_off);
    b_u32(&b, 8);
    b_u16(&b, 0);
    b_u16(&b, 0);

    add_coff_sec(&b, ".text", 4, raw_comdat, 0, 0, 0x60501020);          // duplicate COMDAT
    add_coff_sec(&b, ".pdata", 12, raw_pdata, rel_pdata, 1, 0x40301040); // assoc -> 1 (must be discarded!)
    add_coff_sec(&b, ".text", 8, raw_caller, rel_caller, 2, 0x60500020);

    u8 dup_code[4] = {0xcc, 0xcc, 0xcc, 0xc3};
    b_bytes(&b, dup_code, 4);
    b_zero(&b, 12);
    add_reloc(&b, 0, 4, 3);
    b_zero(&b, 8);
    add_reloc(&b, 0, 4, 4); // REL32 -> discarded comdat_fn (must redirect to winner!)
    add_reloc(&b, 4, 6, 4); // REL32 -> __imp_WinCodeFn (must share IAT slot with WinCodeFn!)

    assert(b.len == sym_off);
    add_coff_sym_aux_sec(&b, &str, ".text", 0, 1, 4, 0, 0, 2);   // ANY
    add_coff_sym_aux_sec(&b, &str, ".pdata", 0, 2, 12, 1, 1, 5); // ASSOCIATIVE -> 1
    add_coff_sym(&b, &str, "comdat_fn", 0, 1, 32, 2);
    add_coff_sym(&b, &str, "dup_caller", 0, 3, 32, 2);
    add_coff_sym(&b, &str, "__imp_WinCodeFn", 0, 0, 0, 2);
    add_coff_sym(&b, &str, "abs_sym", 7, 0xFFFF, 0, 2); // IMAGE_SYM_ABSOLUTE
    b_patch32(&str, 0, (u32)str.len);
    b_bytes(&b, str.data, str.len);
    free(str.data);
    return b;
}

static void test_msvc_comdat_and_manifest(void) {
    buf o1 = build_msvc_comdat_obj(0x42);
    buf o2 = build_msvc_dup_comdat_obj();
    write_file_bytes("bin/ns_pe_link_comdat1.obj", &o1);
    write_file_bytes("bin/ns_pe_link_comdat2.obj", &o2);
    free(o1.data);
    free(o2.data);

    const char *manifest =
        "#ns-win-imports-v1\n"
        "# comment line\n"
        "dll KERNEL32.dll\n"
        "code WinCodeFn\n"
        "code UnusedWinFn\n"
        "data WinDataSym\n";
    FILE *mf = fopen("bin/ns_pe_link_imports.txt", "wb");
    assert(mf && fwrite(manifest, 1, strlen(manifest), mf) == strlen(manifest) && fclose(mf) == 0);

    const char *inputs[] = {"bin/ns_pe_link_comdat1.obj", "bin/ns_pe_link_comdat2.obj",
                            "bin/ns_pe_link_imports.txt", NULL};
    ns_pe_link(inputs, "bin/ns_pe_link_comdat.exe");

    FILE *f = fopen("bin/ns_pe_link_comdat.exe", "rb");
    assert(f && fseek(f, 0, SEEK_END) == 0);
    long sz = ftell(f);
    assert(sz > 1024);
    rewind(f);
    u8 *pe = malloc((size_t)sz);
    assert(pe && fread(pe, 1, (size_t)sz, f) == (size_t)sz);
    fclose(f);

    u32 pe_off = r32(pe + 60);
    u16 nsec = r16(pe + pe_off + 6);
    u32 opt_off = pe_off + 24;

    // Associative .pdata for discarded duplicate COMDAT must NOT be emitted: exactly 1 entry (12 bytes).
    u32 pd_sz = r32(pe + opt_off + 112 + 3 * 8 + 4);
    assert(pd_sz == 12);

    // Import table: exactly 1 DLL descriptor + 1 null terminator = 40 bytes,
    // and IAT has exactly 1 entry (WinCodeFn shared with __imp_WinCodeFn) + 1 null = 16 bytes.
    // UnusedWinFn and WinDataSym must NOT appear.
    u32 imp_rva = r32(pe + opt_off + 112 + 1 * 8);
    u32 imp_sz = r32(pe + opt_off + 112 + 1 * 8 + 4);
    u32 iat_sz = r32(pe + opt_off + 112 + 12 * 8 + 4);
    assert(imp_rva && imp_sz == 40);
    assert(iat_sz == 16);

    // Verify IMAGE_REL_AMD64_SECTION resolved to section 1 (.text), and comdat_fn winner (0x42) survived.
    const u8 *sh = pe + opt_off + 240;
    u32 text_raw = r32(sh + 0 * 40 + 20);
    // Piece order in .text (alphabetical, then input order; flags 0x60500020 = 16-byte align):
    // comdat1 sec2 (.text, 4 bytes: 0x42 90 90 c3) -> offset 0
    // comdat1 sec4 (.text, 12 bytes) -> offset 16 (reloc at +8 is SECTION)
    // comdat2 sec3 (.text, 8 bytes) -> offset 32 (reloc at +0 is REL32 -> winner comdat_fn at 0)
    assert(pe[text_raw] == 0x42);
    assert(r16(pe + text_raw + 16 + 8) == 1);
    assert(r32(pe + text_raw + 32 + 0) == (u32)(-(i32)(32 + 4)));

    // Ensure duplicate COMDAT byte 0xcc was discarded (check entire .text isn't containing 4-byte 0xcccccccc).
    assert(nsec == 10);
    u32 text_vsz = r32(sh + 0 * 40 + 8);
    for (u32 i = 0; i + 3 < text_vsz; ++i) {
        assert(!(pe[text_raw + i] == 0xcc && pe[text_raw + i + 1] == 0xcc && pe[text_raw + i + 2] == 0xcc));
    }

    free(pe);
}

static void test_sdk_dll_imports(void) {
    buf b = {0}, str = {0};
    b_u32(&str, 4);
    b_u16(&b, 0x8664);
    b_u16(&b, 1);
    b_u32(&b, 0);
    u32 raw_text = 20 + 40;
    u32 code_len = 24;
    u32 rel_off = raw_text + code_len;
    u32 sym_off = rel_off + 40;
    b_u32(&b, sym_off);
    b_u32(&b, 5);
    b_u16(&b, 0);
    b_u16(&b, 0);

    add_coff_sec(&b, ".text", code_len, raw_text, rel_off, 4, 0x60500020);
    // 4 x 4-byte RVA slots + 8 bytes padding
    b_zero(&b, code_len);
    add_reloc(&b, 0, 1, 3);  // ADDR32NB -> foo_fn (reloc type 3)
    add_reloc(&b, 4, 2, 3);  // ADDR32NB -> __ns_sdk_imports_start
    add_reloc(&b, 8, 3, 3);  // ADDR32NB -> __ns_sdk_imports_end
    add_reloc(&b, 12, 4, 3); // ADDR32NB -> __ns_sdk_rpath

    assert(b.len == sym_off);
    add_coff_sym(&b, &str, "main", 0, 1, 32, 2);
    add_coff_sym(&b, &str, "foo_fn", 0, 0, 0, 2);
    add_coff_sym(&b, &str, "__ns_sdk_imports_start", 0, 0, 0, 2);
    add_coff_sym(&b, &str, "__ns_sdk_imports_end", 0, 0, 0, 2);
    add_coff_sym(&b, &str, "__ns_sdk_rpath", 0, 0, 0, 2);
    b_patch32(&str, 0, (u32)str.len);
    b_bytes(&b, str.data, str.len);
    free(str.data);

    write_file_bytes("bin/ns_pe_link_sdk.obj", &b);
    free(b.data);

    const char *manifest =
        "#ns-win-imports-v1\n"
        "sdk_dll foo.dll\n"
        "code foo_fn\n"
        "code unused_foo_fn\n";
    FILE *mf = fopen("bin/ns_pe_link_sdk_imports.txt", "wb");
    assert(mf && fwrite(manifest, 1, strlen(manifest), mf) == strlen(manifest) && fclose(mf) == 0);

    const char *inputs[] = {"bin/ns_pe_link_sdk.obj", "bin/ns_pe_link_sdk_imports.txt", NULL};
    ns_pe_link_ex_rpath(inputs, "bin/ns_pe_link_sdk.exe", NULL, 0, false, "C:\\sdk\\lib");

    FILE *f = fopen("bin/ns_pe_link_sdk.exe", "rb");
    assert(f && fseek(f, 0, SEEK_END) == 0);
    long sz = ftell(f);
    assert(sz > 1024);
    rewind(f);
    u8 *pe = malloc((size_t)sz);
    assert(pe && fread(pe, 1, (size_t)sz, f) == (size_t)sz);
    fclose(f);

    u32 pe_off = r32(pe + 60);
    u16 nsec = r16(pe + pe_off + 6);
    u32 opt_off = pe_off + 24;
    // foo.dll must NOT be in the PE Import Table
    assert(r32(pe + opt_off + 112 + 1 * 8) == 0);
    assert(r32(pe + opt_off + 112 + 1 * 8 + 4) == 0);

    const u8 *sh = pe + opt_off + 240;
    u32 text_raw = r32(sh + 0 * 40 + 20);
    u32 text_va = r32(sh + 0 * 40 + 12);
    u32 data_va = r32(sh + 2 * 40 + 12);
    u32 data_vsz = r32(sh + 2 * 40 + 8);

    u32 stub_rva = r32(pe + text_raw + 0);
    u32 start_rva = r32(pe + text_raw + 4);
    u32 end_rva = r32(pe + text_raw + 8);
    u32 rpath_rva = r32(pe + text_raw + 12);

    assert(end_rva - start_rva == 16);
    u32 ent_off = find_sec_raw(pe, opt_off, nsec, start_rva, NULL);
    u32 dll_rva = r32(pe + ent_off + 0);
    u32 sym_rva = r32(pe + ent_off + 4);
    u32 slot_rva = r32(pe + ent_off + 8);
    assert(r32(pe + ent_off + 12) == 0);

    u32 dll_off = find_sec_raw(pe, opt_off, nsec, dll_rva, NULL);
    u32 sym_off_file = find_sec_raw(pe, opt_off, nsec, sym_rva, NULL);
    u32 rpath_off = find_sec_raw(pe, opt_off, nsec, rpath_rva, NULL);
    assert(strcmp((const char *)(pe + dll_off), "foo.dll") == 0);
    assert(strcmp((const char *)(pe + sym_off_file), "foo_fn") == 0);
    assert(strcmp((const char *)(pe + rpath_off), "C:\\sdk\\lib") == 0);
    assert(slot_rva >= data_va && slot_rva + 8 <= data_va + data_vsz);

    u32 stub_off = text_raw + (stub_rva - text_va);
    assert(pe[stub_off + 0] == 0xff && pe[stub_off + 1] == 0x25);
    assert(r32(pe + stub_off + 2) == slot_rva - stub_rva - 6u);
    free(pe);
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
    // No SDK imports. A supplied build path must not change .rdata layout.
    ns_pe_link_ex_rpath(inputs, "bin/ns_pe_link_test.exe", NULL, 0, false, "C:\\private\\sdk\\lib");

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
    assert(r16(pe + opt_off + 68) == 3); // Windows console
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
    // empty_list (16) + sdk_tab (0) + rpath (1) -> prog.rdata at 24 (15 bytes -> 39) -> rt.rdata at 40; rt_ro_sym is at +40.
    assert(r32(pe + rt_text_off + 8) == 40 + 40);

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

    test_msvc_comdat_and_manifest();
    test_sdk_dll_imports();

    // Verify .rsrc icon embedding with a minimal 2-entry .ico (16x16 DIB + 256x256 PNG stub).
    {
        static const u8 blob0[8] = {0x28, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00};
        static const u8 blob1[12] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n', 1, 2, 3, 4};
        buf ico = {0};
        b_u16(&ico, 0);
        b_u16(&ico, 1);
        b_u16(&ico, 2);
        // Entry 0: 16x16, 32bpp
        b_u8(&ico, 16); b_u8(&ico, 16); b_u8(&ico, 0); b_u8(&ico, 0);
        b_u16(&ico, 1); b_u16(&ico, 32);
        b_u32(&ico, (u32)sizeof(blob0));
        b_u32(&ico, 6 + 32);
        // Entry 1: 256x256 (encoded as 0x0), 32bpp
        b_u8(&ico, 0); b_u8(&ico, 0); b_u8(&ico, 0); b_u8(&ico, 0);
        b_u16(&ico, 1); b_u16(&ico, 32);
        b_u32(&ico, (u32)sizeof(blob1));
        b_u32(&ico, 6 + 32 + (u32)sizeof(blob0));
        b_bytes(&ico, blob0, sizeof(blob0));
        b_bytes(&ico, blob1, sizeof(blob1));

        buf ico_obj = build_simple_obj("main", NULL, 0xc3);
        write_file_bytes("bin/ns_pe_link_ico.obj", &ico_obj);
        free(ico_obj.data);
        const char *ico_in[] = {"bin/ns_pe_link_ico.obj", NULL};
        ns_pe_link_ex(ico_in, "bin/ns_pe_link_ico.exe", ico.data, ico.len, true);

        FILE *fi = fopen("bin/ns_pe_link_ico.exe", "rb");
        assert(fi && fseek(fi, 0, SEEK_END) == 0);
        long isz = ftell(fi);
        rewind(fi);
        u8 *ipe = malloc((size_t)isz);
        assert(ipe && fread(ipe, 1, (size_t)isz, fi) == (size_t)isz);
        fclose(fi);

        u32 ipe_off = r32(ipe + 60);
        u16 insec = r16(ipe + ipe_off + 6);
        u32 iopt = ipe_off + 24;
        assert(r16(ipe + iopt + 68) == 2); // Windows GUI
        assert(insec == 11);
        const u8 *rsrc_sh = ipe + iopt + 240 + 10 * 40;
        assert(memcmp(rsrc_sh, ".rsrc\0\0\0", 8) == 0);
        assert(r32(rsrc_sh + 36) == 0x40000040);
        u32 rsrc_vsz = r32(rsrc_sh + 8);
        u32 rsrc_rva = r32(rsrc_sh + 12);
        u32 rsrc_raw = r32(rsrc_sh + 20);
        assert(r32(ipe + iopt + 112 + 2 * 8) == rsrc_rva);
        assert(r32(ipe + iopt + 112 + 2 * 8 + 4) == rsrc_vsz);
        assert(rsrc_vsz > 0 && rsrc_raw + rsrc_vsz <= (u32)isz);

        const u8 *r = ipe + rsrc_raw;
        assert(r16(r + 14) == 2);
        assert(r32(r + 16) == 3 && (r32(r + 20) & 0x80000000u));
        assert(r32(r + 24) == 14 && (r32(r + 28) & 0x80000000u));

        const u8 *icon_dir = r + (r32(r + 20) & 0x7fffffffu);
        assert(r16(icon_dir + 14) == 2);
        for (u32 i = 0; i < 2; i++) {
            assert(r32(icon_dir + 16 + i * 8) == i + 1);
            const u8 *lang = r + (r32(icon_dir + 20 + i * 8) & 0x7fffffffu);
            assert(r16(lang + 14) == 1 && r32(lang + 16) == 0x0409u);
            const u8 *de = r + r32(lang + 20);
            u32 data_rva = r32(de);
            u32 data_sz = r32(de + 4);
            assert(data_rva >= rsrc_rva && data_rva + data_sz <= rsrc_rva + rsrc_vsz);
            const u8 *pay = r + (data_rva - rsrc_rva);
            if (i == 0) {
                assert(data_sz == sizeof(blob0) && memcmp(pay, blob0, sizeof(blob0)) == 0);
            } else {
                assert(data_sz == sizeof(blob1) && memcmp(pay, blob1, sizeof(blob1)) == 0);
            }
        }

        const u8 *grp_dir = r + (r32(r + 28) & 0x7fffffffu);
        assert(r16(grp_dir + 14) == 1 && r32(grp_dir + 16) == 1);
        const u8 *glang = r + (r32(grp_dir + 20) & 0x7fffffffu);
        assert(r16(glang + 14) == 1 && r32(glang + 16) == 0x0409u);
        const u8 *gde = r + r32(glang + 20);
        u32 grva = r32(gde);
        u32 gsz = r32(gde + 4);
        assert(grva >= rsrc_rva && grva + gsz <= rsrc_rva + rsrc_vsz && gsz == 6 + 2 * 14);
        const u8 *gp = r + (grva - rsrc_rva);
        assert(r16(gp) == 0 && r16(gp + 2) == 1 && r16(gp + 4) == 2);
        assert(gp[6] == 16 && gp[7] == 16 && r16(gp + 6 + 12) == 1);
        assert(gp[20] == 0 && gp[21] == 0 && r16(gp + 20 + 12) == 2);

        free(ipe);
        free(ico.data);
    }

    printf("PASS: ns_pe_link_test\n");
    return 0;
}
