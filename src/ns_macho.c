#include "ns_macho.h"
#include "ns_profile.h"

#include <errno.h>

#if !NS_WIN
#include <sys/stat.h>
#endif

#define NS_MACHO_MAGIC_64 0xfeedfacfU
#define NS_MACHO_CPU_TYPE_ARM64 0x0100000cU
#define NS_MACHO_CPU_SUBTYPE_ARM64_ALL 0U
#define NS_MACHO_FILETYPE_OBJECT 0x1U
#define NS_MACHO_FILETYPE_EXECUTE 0x2U

#define NS_MACHO_LC_SYMTAB 0x2U
#define NS_MACHO_LC_DYSYMTAB 0xbU
#define NS_MACHO_LC_SEGMENT_64 0x19U
#define NS_MACHO_LC_BUILD_VERSION 0x32U
#define NS_MACHO_LC_MAIN 0x80000028U

#define NS_MACHO_VM_PROT_READ 0x1
#define NS_MACHO_VM_PROT_EXECUTE 0x4
#define NS_MACHO_VM_PROT_WRITE 0x2

#define NS_MACHO_MH_NOUNDEFS 0x1
#define NS_MACHO_MH_DYLDLINK 0x4
#define NS_MACHO_MH_TWOLEVEL 0x80
#define NS_MACHO_MH_PIE 0x200000

#define NS_MACHO_SECTION_TYPE_REGULAR 0x0
#define NS_MACHO_SECTION_ATTR_SOME_INSTRUCTIONS 0x00000400U
#define NS_MACHO_SECTION_ATTR_PURE_INSTRUCTIONS 0x80000000U

#define NS_MACHO_PLATFORM_MACOS 1U
#define NS_MACHO_PLATFORM_IOS 2U
#define NS_MACHO_PLATFORM_IOSSIMULATOR 7U
#define NS_MACHO_PLATFORM_VISIONOS 11U
#define NS_MACHO_PLATFORM_VISIONOSSIMULATOR 12U
#define NS_MACHO_N_UNDF 0x00
#define NS_MACHO_N_SECT 0x0e
#define NS_MACHO_N_EXT 0x01
#define NS_MACHO_ARM64_RELOC_UNSIGNED 0
#define NS_MACHO_ARM64_RELOC_BRANCH26 2
#define NS_MACHO_ARM64_RELOC_PAGE21 3
#define NS_MACHO_ARM64_RELOC_PAGEOFF12 4

typedef struct {
    i32 r_address;
    u32 r_info;
} ns_macho_reloc;

static u32 ns_macho_reloc_info(u32 sym, ns_bool pcrel, u32 len, ns_bool ext, u32 type) {
    return (sym & 0x00ffffffu) | ((u32)(pcrel ? 1 : 0) << 24) | ((len & 3u) << 25) |
           ((u32)(ext ? 1 : 0) << 27) | ((type & 15u) << 28);
}

typedef struct {
    u32 magic;
    u32 cputype;
    u32 cpusubtype;
    u32 filetype;
    u32 ncmds;
    u32 sizeofcmds;
    u32 flags;
    u32 reserved;
} ns_macho_header_64;

typedef struct {
    u32 cmd;
    u32 cmdsize;
    i8 segname[16];
    u64 vmaddr;
    u64 vmsize;
    u64 fileoff;
    u64 filesize;
    i32 maxprot;
    i32 initprot;
    u32 nsects;
    u32 flags;
} ns_macho_segment_command_64;

typedef struct {
    i8 sectname[16];
    i8 segname[16];
    u64 addr;
    u64 size;
    u32 offset;
    u32 align;
    u32 reloff;
    u32 nreloc;
    u32 flags;
    u32 reserved1;
    u32 reserved2;
    u32 reserved3;
} ns_macho_section_64;

typedef struct {
    u32 cmd;
    u32 cmdsize;
    u64 entryoff;
    u64 stacksize;
} ns_macho_entry_point_command;

typedef struct {
    u32 cmd;
    u32 cmdsize;
    u32 platform;
    u32 minos;
    u32 sdk;
    u32 ntools;
} ns_macho_build_version_command;

typedef struct {
    u32 cmd;
    u32 cmdsize;
    u32 symoff;
    u32 nsyms;
    u32 stroff;
    u32 strsize;
} ns_macho_symtab_command;

typedef struct {
    u32 cmd;
    u32 cmdsize;
    u32 ilocalsym;
    u32 nlocalsym;
    u32 iextdefsym;
    u32 nextdefsym;
    u32 iundefsym;
    u32 nundefsym;
    u32 tocoff;
    u32 ntoc;
    u32 modtaboff;
    u32 nmodtab;
    u32 extrefsymoff;
    u32 nextrefsyms;
    u32 indirectsymoff;
    u32 nindirectsyms;
    u32 extreloff;
    u32 nextrel;
    u32 locreloff;
    u32 nlocrel;
} ns_macho_dysymtab_command;

typedef struct {
    u32 n_strx;
    u8 n_type;
    u8 n_sect;
    u16 n_desc;
    u64 n_value;
} ns_macho_nlist_64;

static u64 ns_macho_align_up(u64 n, u64 align) {
    if (align == 0) return n;
    u64 mask = align - 1;
    return (n + mask) & ~mask;
}

static ns_return_bool ns_macho_write_file(ns_str path, u8 *buf) {
    FILE *f = fopen(path.data, "wb");
    if (!f) {
        return ns_return_error(bool, ns_code_loc_nil, NS_ERR_RUNTIME, "failed to create mach-o output");
    }

    szt len = ns_array_length(buf);
    szt written = fwrite(buf, 1, len, f);
    fclose(f);
    if (written != len) {
        return ns_return_error(bool, ns_code_loc_nil, NS_ERR_RUNTIME, "failed to write full mach-o output");
    }

#if !NS_WIN
    chmod(path.data, 0755);
#endif
    return ns_return_ok(bool, true);
}

static ns_str ns_macho_symbol_name(ns_str fn_name, ns_bool embed_main) {
    if (embed_main && ns_str_equals_STR(fn_name, "main")) return ns_str_cstr("_ns_program_main");
    return ns_str_concat(ns_str_cstr("_"), fn_name);
}

static ns_bool ns_macho_parse_platform(ns_str name, u32 *platform, u32 *minos) {
    if (name.len <= 0 || !name.data) return false;
    if (ns_str_equals_STR(name, "macosx") || ns_str_equals_STR(name, "macos")) {
        *platform = NS_MACHO_PLATFORM_MACOS;
        *minos = 12u << 16;
        return true;
    }
    if (ns_str_equals_STR(name, "iphoneos") || ns_str_equals_STR(name, "ios")) {
        *platform = NS_MACHO_PLATFORM_IOS;
        *minos = 16u << 16;
        return true;
    }
    if (ns_str_equals_STR(name, "iphonesimulator")) {
        *platform = NS_MACHO_PLATFORM_IOSSIMULATOR;
        *minos = 16u << 16;
        return true;
    }
    if (ns_str_equals_STR(name, "xros")) {
        *platform = NS_MACHO_PLATFORM_VISIONOS;
        *minos = 1u << 16;
        return true;
    }
    if (ns_str_equals_STR(name, "xrsimulator")) {
        *platform = NS_MACHO_PLATFORM_VISIONOSSIMULATOR;
        *minos = 1u << 16;
        return true;
    }
    return false;
}

static u32 ns_macho_symbol_bucket(ns_str name, u32 count) {
    u32 h = 2166136261u;
    for (i32 i = 0; i < name.len; ++i) h = (h ^ (u8)name.data[i]) * 16777619u;
    return h % count;
}

ns_return_bool ns_macho_emit_object(ns_ssa_module *ssa, ns_str output_path) {
    return ns_macho_emit_object_ex(ssa, output_path, false, (ns_str){0});
}

ns_return_bool ns_macho_emit_object_ex(ns_ssa_module *ssa, ns_str output_path, ns_bool embed_main, ns_str platform) {
    return ns_macho_emit_object_with_strtab(ssa, output_path, embed_main, platform, ns_str_null);
}

ns_return_bool ns_macho_emit_object_with_strtab(ns_ssa_module *ssa, ns_str output_path, ns_bool embed_main, ns_str platform, ns_str strtab_path) {
    return ns_macho_emit_object_with_table(ssa, output_path, embed_main, platform, strtab_path, false);
}

// Same ordered IDs and trailing NULs as ns_ssa_write_native_strtab, including
// literals with embedded NULs. Private macOS arm64 format, native int32 lengths.
static ns_return_bool ns_macho_write_table(ns_str path, ns_aarch_module_bin *aarch) {
    FILE *file = fopen(path.data, "wb");
    if (!file) return ns_return_error(bool, ns_code_loc_nil, NS_ERR_RUNTIME, "cannot open development string table");
    i32 n = aarch->nstr;
    fwrite("NST1", 1, 4, file);
    fwrite(&n, sizeof(i32), 1, file);
    if (n) fwrite(aarch->strlens, sizeof(i32), n, file);
    for (i32 i = 0; i < n; ++i) {
        fwrite(aarch->strtab[i], 1, aarch->strlens[i], file);
        fputc(0, file);
    }
    int failed = ferror(file);
    if (fclose(file) || failed)
        return ns_return_error(bool, ns_code_loc_nil, NS_ERR_RUNTIME, "cannot write development string table");
    return ns_return_ok(bool, true);
}

ns_return_bool ns_macho_emit_object_with_table(ns_ssa_module *ssa, ns_str output_path, ns_bool embed_main, ns_str platform, ns_str strtab_path, ns_bool binary) {
    if (!ssa) {
        return ns_return_error(bool, ns_code_loc_nil, NS_ERR_SYNTAX, "null ssa module");
    }
    if (ns_str_is_empty(output_path)) {
        return ns_return_error(bool, ns_code_loc_nil, NS_ERR_SYNTAX, "empty output path");
    }

    ns_return_ptr aarch_ret = ns_aarch_from_ssa(ssa);
    if (ns_return_is_error(aarch_ret)) {
        return ns_return_change_type(bool, aarch_ret);
    }

    ns_aarch_module_bin *aarch = aarch_ret.r;
    if (!ns_str_is_empty(strtab_path)) {
        ns_return_bool written = binary ? ns_macho_write_table(strtab_path, aarch) :
            ns_ssa_write_native_strtab(strtab_path, aarch->strtab, aarch->strlens, aarch->nstr);
        if (ns_return_is_error(written)) {
            ns_aarch_free(aarch);
            return written;
        }
    }
    i32 nfns = (i32)ns_array_length(aarch->fns);
    if (nfns == 0) {
        ns_aarch_free(aarch);
        return ns_return_error(bool, ns_code_loc_nil, NS_ERR_RUNTIME, "no functions for mach-o object emit");
    }

    /* ── layout: one __text section containing all functions ─────────────── */
    u32 plat = NS_MACHO_PLATFORM_MACOS;
    u32 minos = 16u << 16;
    ns_bool emit_platform = true;
    if (embed_main) {
        emit_platform = ns_macho_parse_platform(platform, &plat, &minos);
    }
    u64 seg_cmd_size      = sizeof(ns_macho_segment_command_64) + sizeof(ns_macho_section_64);
    u64 build_cmd_size    = emit_platform ? sizeof(ns_macho_build_version_command) : 0;
    u64 symtab_cmd_size   = sizeof(ns_macho_symtab_command);
    u64 dysymtab_cmd_size = sizeof(ns_macho_dysymtab_command);
    u64 sizeofcmds = seg_cmd_size + build_cmd_size + symtab_cmd_size + dysymtab_cmd_size;
    u64 header_and_cmds = sizeof(ns_macho_header_64) + sizeofcmds;
    u64 text_offset = ns_macho_align_up(header_and_cmds, 16);

    u64 *fn_off = ns_null;
    ns_array_set_length(fn_off, nfns);
    u64 code_cursor = text_offset;
    for (i32 i = 0; i < nfns; ++i) {
        code_cursor = ns_macho_align_up(code_cursor, 4);
        fn_off[i] = code_cursor;
        code_cursor += ns_array_length(aarch->fns[i].text);
    }
    u64 code_size = code_cursor - text_offset;

    /* Collect undefined names and every relocation (external BL + all ABS64). */
    f64 resolve_start = ns_profile.enabled ? ns_profile_now_ms() : 0;
    ns_str *undef_names = ns_null;
    typedef struct { i32 fi; i32 ci; i32 sym; u8 kind; ns_bool ext; } ns_macho_ext_call;
    ns_macho_ext_call *ext_calls = ns_null;
    // Index the current layout once, including symbols used by cached code.
    // Reverse insertion preserves the first definition on duplicate names.
    u32 bucket_count = 2u * (u32)nfns + 256;
    i32 *heads = ns_malloc(bucket_count * sizeof(i32));
    i32 *next = ns_null;
    ns_array_set_length(next, nfns);
    for (u32 i = 0; i < bucket_count; ++i) heads[i] = -1;
    for (i32 i = nfns - 1; i >= 0; --i) {
        u32 bucket = ns_macho_symbol_bucket(aarch->fns[i].name, bucket_count);
        next[i] = heads[bucket];
        heads[bucket] = i;
    }
    for (i32 fi = 0; fi < nfns; ++fi) {
        ns_aarch_fn_bin *fn = &aarch->fns[fi];
        for (i32 ci = 0, ncf = (i32)ns_array_length(fn->call_fixups); ci < ncf; ++ci) {
            ns_aarch_call_fixup *cf = &fn->call_fixups[ci];
            ns_str callee = cf->callee;
            u32 bucket = ns_macho_symbol_bucket(callee, bucket_count);
            i32 idx = heads[bucket];
            for (; idx >= 0; idx = next[idx]) {
                ns_str name = idx < nfns ? aarch->fns[idx].name : undef_names[idx - nfns];
                if (ns_str_equals(name, callee)) break;
            }
            if (idx < 0) {
                idx = nfns + (i32)ns_array_length(undef_names);
                ns_array_push(undef_names, callee);
                ns_array_push(next, heads[bucket]);
                heads[bucket] = idx;
            }
            if (idx < nfns && cf->kind == 0) {
                // Patch the private text copy, never the relocatable cache.
                i64 delta = (i64)fn_off[idx] - (i64)(fn_off[fi] + cf->off);
                u32 bl = 0x94000000u | ((u32)(delta / 4) & 0x3FFFFFFu);
                for (i32 j = 0; j < 4; ++j) fn->text[cf->off + j] = (u8)(bl >> (8 * j));
                continue;
            }
            ns_macho_ext_call ec = {.fi = fi, .ci = ci, .sym = idx < nfns ? idx : idx - nfns,
                                    .kind = cf->kind, .ext = idx >= nfns};
            ns_array_push(ext_calls, ec);
        }
    }
    ns_array_free(next);
    ns_free(heads);
    if (ns_profile.enabled) printf("arm64 resolve ms %.3f\n", ns_profile_now_ms() - resolve_start);
    i32 nundef = (i32)ns_array_length(undef_names);
    i32 nreloc = 0;
    for (i32 i = 0, l = (i32)ns_array_length(ext_calls); i < l; ++i) {
        nreloc += ext_calls[i].kind == 1 ? 2 : 1;
    }

    /* ── symbol table: 1 local (ltmp0) + nfns globals + nundef ───────────── */
    u32 total_syms = 1 + (u32)nfns + (u32)nundef;
    u64 reloc_off = ns_macho_align_up(text_offset + code_size, 8);
    u64 reloc_bytes = (u64)nreloc * sizeof(ns_macho_reloc);
    u64 symoff   = ns_macho_align_up(reloc_off + reloc_bytes, 8);
    u64 sym_bytes = (u64)total_syms * sizeof(ns_macho_nlist_64);
    u64 stroff   = symoff + sym_bytes;

    /* build symbol name strings and compute strsize */
    ns_str local_sym = ns_str_cstr("ltmp0");
    ns_str *global_syms = ns_null;
    ns_array_set_length(global_syms, nfns);
    u64 strsize = 1 + (u64)local_sym.len + 1;
    for (i32 i = 0; i < nfns; ++i) {
        global_syms[i] = ns_macho_symbol_name(aarch->fns[i].name, embed_main);
        strsize += (u64)global_syms[i].len + 1;
    }
    ns_str *undef_syms = ns_null;
    ns_array_set_length(undef_syms, nundef);
    for (i32 i = 0; i < nundef; ++i) {
        undef_syms[i] = ns_macho_symbol_name(undef_names[i], false);
        strsize += (u64)undef_syms[i].len + 1;
    }
    u64 file_size = stroff + strsize;

    /* ── Mach-O header ─────────────────────────────────────────────────────── */
    ns_macho_header_64 header = {0};
    header.magic      = NS_MACHO_MAGIC_64;
    header.cputype    = NS_MACHO_CPU_TYPE_ARM64;
    header.cpusubtype = NS_MACHO_CPU_SUBTYPE_ARM64_ALL;
    header.filetype   = NS_MACHO_FILETYPE_OBJECT;
    header.ncmds      = emit_platform ? 4 : 3;
    header.sizeofcmds = (u32)sizeofcmds;
    header.flags      = 0;

    ns_macho_segment_command_64 seg = {0};
    seg.cmd      = NS_MACHO_LC_SEGMENT_64;
    seg.cmdsize  = (u32)seg_cmd_size;
    seg.vmaddr   = 0;
    seg.vmsize   = code_size;
    seg.fileoff  = text_offset;
    seg.filesize = code_size;
    seg.maxprot  = NS_MACHO_VM_PROT_READ | NS_MACHO_VM_PROT_WRITE | NS_MACHO_VM_PROT_EXECUTE;
    seg.initprot = seg.maxprot;
    seg.nsects   = 1;

    ns_macho_section_64 sec = {0};
    memcpy(sec.sectname, "__text", 6);
    memcpy(sec.segname,  "__TEXT", 6);
    sec.addr   = 0;
    sec.size   = code_size;
    sec.offset = (u32)text_offset;
    sec.align  = 2;
    sec.reloff = nreloc > 0 ? (u32)reloc_off : 0;
    sec.nreloc = (u32)nreloc;
    sec.flags  = NS_MACHO_SECTION_TYPE_REGULAR | NS_MACHO_SECTION_ATTR_SOME_INSTRUCTIONS | NS_MACHO_SECTION_ATTR_PURE_INSTRUCTIONS;

    ns_macho_build_version_command build = {0};
    build.cmd      = NS_MACHO_LC_BUILD_VERSION;
    build.cmdsize  = (u32)sizeof(ns_macho_build_version_command);
    build.platform = plat;
    build.minos    = minos;
    build.sdk      = 0;
    build.ntools   = 0;

    ns_macho_symtab_command symtab = {0};
    symtab.cmd     = NS_MACHO_LC_SYMTAB;
    symtab.cmdsize = (u32)symtab_cmd_size;
    symtab.symoff  = (u32)symoff;
    symtab.nsyms   = total_syms;
    symtab.stroff  = (u32)stroff;
    symtab.strsize = (u32)strsize;

    ns_macho_dysymtab_command dysym = {0};
    dysym.cmd        = NS_MACHO_LC_DYSYMTAB;
    dysym.cmdsize    = (u32)dysymtab_cmd_size;
    dysym.ilocalsym  = 0;
    dysym.nlocalsym  = 1;
    dysym.iextdefsym = 1;
    dysym.nextdefsym = (u32)nfns;
    dysym.iundefsym  = 1 + (u32)nfns;
    dysym.nundefsym  = (u32)nundef;

    /* ── assemble output ───────────────────────────────────────────────────── */
    u8 *out = ns_null;
    ns_array_set_length(out, file_size);
    memset(out, 0, file_size);

    u64 off = 0;
    memcpy(&out[off], &header,  sizeof(header));  off += sizeof(header);
    memcpy(&out[off], &seg,     sizeof(seg));     off += sizeof(seg);
    memcpy(&out[off], &sec,     sizeof(sec));     off += sizeof(sec);
    if (emit_platform) {
        memcpy(&out[off], &build, sizeof(build));
        off += sizeof(build);
    }
    memcpy(&out[off], &symtab,  sizeof(symtab));  off += sizeof(symtab);
    memcpy(&out[off], &dysym,   sizeof(dysym));

    for (i32 i = 0; i < nfns; ++i) {
        u64 sz = ns_array_length(aarch->fns[i].text);
        if (sz > 0) memcpy(&out[fn_off[i]], aarch->fns[i].text, sz);
    }

    /* ── external BL and ADRP/ADD relocations ─────────────────────────────── */
    i32 rslot = 0;
    for (i32 i = 0, l = (i32)ns_array_length(ext_calls); i < l; ++i) {
        ns_macho_ext_call *ec = &ext_calls[i];
        ns_aarch_call_fixup *cf = &aarch->fns[ec->fi].call_fixups[ec->ci];
        u32 addr = (u32)((fn_off[ec->fi] + cf->off) - text_offset);
        u32 sym = ec->ext ? (1 + (u32)nfns + (u32)ec->sym) : (1 + (u32)ec->sym);
        if (ec->kind == 1) {
            ns_macho_reloc rel0 = {0};
            rel0.r_address = (i32)addr;
            rel0.r_info = ns_macho_reloc_info(sym, true, 2, true, NS_MACHO_ARM64_RELOC_PAGE21);
            memcpy(&out[reloc_off + (u64)rslot++ * sizeof(rel0)], &rel0, sizeof(rel0));
            ns_macho_reloc rel1 = {0};
            rel1.r_address = (i32)(addr + 4);
            rel1.r_info = ns_macho_reloc_info(sym, false, 2, true, NS_MACHO_ARM64_RELOC_PAGEOFF12);
            memcpy(&out[reloc_off + (u64)rslot++ * sizeof(rel1)], &rel1, sizeof(rel1));
        } else {
            ns_macho_reloc rel;
            rel.r_address = (i32)addr;
            rel.r_info = ns_macho_reloc_info(sym, true, 2, true, NS_MACHO_ARM64_RELOC_BRANCH26);
            memcpy(&out[reloc_off + (u64)rslot++ * sizeof(rel)], &rel, sizeof(rel));
        }
    }

    /* ── symbol table ─────────────────────────────────────────────────────── */
    /* sym[0]: local ltmp0 */
    ns_macho_nlist_64 sym0 = {0};
    sym0.n_strx  = 1;
    sym0.n_type  = NS_MACHO_N_SECT;
    sym0.n_sect  = 1;
    sym0.n_value = 0;
    memcpy(&out[symoff], &sym0, sizeof(sym0));

    /* sym[1..nfns]: one global per function */
    u32 str_cursor = 1 + (u32)local_sym.len + 1;
    for (i32 i = 0; i < nfns; ++i) {
        ns_macho_nlist_64 sym = {0};
        sym.n_strx  = str_cursor;
        sym.n_type  = NS_MACHO_N_SECT | NS_MACHO_N_EXT;
        sym.n_sect  = 1;
        sym.n_value = fn_off[i] - text_offset; /* section-relative offset */
        memcpy(&out[symoff + (1 + (u32)i) * sizeof(ns_macho_nlist_64)], &sym, sizeof(sym));
        str_cursor += (u32)global_syms[i].len + 1;
    }
    for (i32 i = 0; i < nundef; ++i) {
        ns_macho_nlist_64 sym = {0};
        sym.n_strx  = str_cursor;
        sym.n_type  = NS_MACHO_N_UNDF | NS_MACHO_N_EXT;
        sym.n_sect  = 0;
        sym.n_value = 0;
        memcpy(&out[symoff + (1 + (u32)nfns + (u32)i) * sizeof(ns_macho_nlist_64)], &sym, sizeof(sym));
        str_cursor += (u32)undef_syms[i].len + 1;
    }

    /* string table */
    u64 st = stroff;
    out[st++] = '\0';
    memcpy(&out[st], local_sym.data, local_sym.len); st += local_sym.len; out[st++] = '\0';
    for (i32 i = 0; i < nfns; ++i) {
        memcpy(&out[st], global_syms[i].data, global_syms[i].len);
        st += global_syms[i].len;
        out[st++] = '\0';
    }
    for (i32 i = 0; i < nundef; ++i) {
        memcpy(&out[st], undef_syms[i].data, undef_syms[i].len);
        st += undef_syms[i].len;
        out[st++] = '\0';
    }

    ns_return_bool wr = ns_macho_write_file(output_path, out);
    ns_array_free(out);
    ns_array_free(fn_off);
    ns_array_free(undef_names);
    ns_array_free(ext_calls);
    for (i32 i = 0; i < nfns; ++i) ns_str_free(global_syms[i]);
    ns_array_free(global_syms);
    for (i32 i = 0; i < nundef; ++i) ns_str_free(undef_syms[i]);
    ns_array_free(undef_syms);
    ns_aarch_free(aarch);
    return wr;
}
