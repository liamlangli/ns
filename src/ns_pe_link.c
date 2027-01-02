// AMD64 COFF linker for NS SDK inputs. Archive lookup uses the first
// (big endian) ar linker member. Only referenced members enter the image.
#include "asm/ns_pe.h"
#include "ns_pe.h"
#include "ns_file.h"
#include <stdlib.h>
#include <string.h>

#define fail(...)                                                                                                              \
    do {                                                                                                                       \
        ns_exit(1, "PE link", __VA_ARGS__);                                                                                    \
    } while (0)
#define check(x)                                                                                                               \
    do {                                                                                                                       \
        if (!(x))                                                                                                              \
            fail("invalid COFF input (%s)\n", #x);                                                                             \
    } while (0)
#define BASE 0x140000000ULL
enum { CODE, RO, RW, ZERO, PD, XD, TLS, CRT, ID, RELOC, RSRC, COUNT };
typedef struct piece piece;
typedef struct sym sym;
typedef struct import_spec import_spec;
typedef struct {
    const u8 *p;
    size_t n;
} span;
typedef struct {
    piece *part;
    u32 value;
    sym *external;
} reference;
struct piece {
    const char *name;
    int group;
    u32 align, size, rva, order;
    const u8 *data, *rel;
    u32 nrel, nrefs;
    reference *refs;
};
struct import_spec {
    const char *dll, *name;
    sym *slot, *code;
    int is_data, is_sdk, added;
};
struct sym {
    const char *name;
    sym *next, *alias;
    span member;
    import_spec *imp;
    reference def;
    u32 common;
    int needed, defined;
};
typedef struct {
    const char *dll, *name;
    sym *slot, *stub;
} import;
typedef struct {
    void **owned;
    sym *hash[16384], **queue;
    const u8 **loaded_members;
    piece **parts;
    import *imports;
    import *sdk_imports;
    piece *sdk_tab_piece;
    u32 *bases;
    ns_pe_section_header sh[COUNT];
    ns_pe_optional_header opt;
    u8 *image;
    const u8 *ico_data;
    size_t ico_size;
    u8 *rsrc_buf;
    u32 rsrc_size;
} link_state;

static void *alloc_mem(link_state *l, size_t n) {
    void *p = calloc(1, n ? n : 1);
    check(p);
    ns_array_push(l->owned, p);
    return p;
}
static char *dup_str(link_state *l, const char *s, size_t len) {
    char *copy = alloc_mem(l, len + 1);
    if (len) memcpy(copy, s, len);
    copy[len] = '\0';
    return copy;
}
static u16 rd16(const u8 *p) {
    u16 v;
    memcpy(&v, p, 2);
    return v;
}
static u32 rd(const u8 *p) {
    u32 v;
    memcpy(&v, p, 4);
    return v;
}
static u32 rd_be32(const u8 *p) {
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | (u32)p[3];
}
static void wr16(u8 *p, u16 v) { memcpy(p, &v, 2); }
static void wr(u8 *p, u32 v) { memcpy(p, &v, 4); }
static void wr64(u8 *p, u64 v) { memcpy(p, &v, 8); }
static const u8 *at(span b, size_t off, size_t n) {
    check(off <= b.n && n <= b.n - off);
    return b.p + off;
}
static const char *str_at(span b, size_t off) {
    const u8 *p = at(b, off, 1);
    check(memchr(p, 0, b.n - off));
    return (const char *)p;
}
static const char *short_name(link_state *l, const u8 *p) {
    char *s = alloc_mem(l, 9);
    memcpy(s, p, 8);
    return s;
}
static sym *lookup(link_state *l, const char *name) {
    unsigned h = 0;
    for (const char *p = name; *p; p++)
        h = h * 31 + (u8)*p;
    sym **head = &l->hash[h % 16384];
    for (sym *s = *head; s; s = s->next)
        if (!strcmp(name, s->name))
            return s;
    sym *s = alloc_mem(l, sizeof(*s));
    s->name = name;
    s->next = *head;
    *head = s;
    return s;
}
static void require_symbol(link_state *l, sym *s) {
    if (!s->needed) {
        s->needed = 1;
        ns_array_push(l->queue, s);
    }
}
static void define(sym *s, piece *p, u32 value) {
    if (s->defined)
        fail("duplicate symbol %s\n", s->name);
    s->defined = 1;
    s->def = (reference){p, value, NULL};
}
static piece *add(link_state *l, const char *name, int group, u32 align, u32 size, const u8 *data) {
    piece *p = alloc_mem(l, sizeof(*p));
    *p = (piece){.name = name, .group = group, .align = align, .size = size, .data = data, .order = ns_array_length(l->parts)};
    ns_array_push(l->parts, p);
    return p;
}
static void materialize_import(link_state *l, import_spec *spec) {
    if (!spec || spec->added) return;
    spec->added = 1;
    import imp = {spec->dll, spec->name, spec->slot, NULL};
    if (spec->is_sdk) {
        if (!spec->slot->defined) {
            piece *slot_p = add(l, ".data", RW, 8, 8, NULL);
            define(spec->slot, slot_p, 0);
        }
        if (!spec->is_data && spec->code) {
            if (!spec->code->defined) {
                piece *p = add(l, ".text", CODE, 2, 6, (const u8 *)"\xff\x25\0\0\0\0");
                define(spec->code, p, 0);
            }
            imp.stub = spec->code;
        }
        ns_array_push(l->sdk_imports, imp);
        return;
    }
    if (!spec->slot->defined) define(spec->slot, NULL, 0);
    if (!spec->is_data && spec->code) {
        if (!spec->code->defined) {
            piece *p = add(l, ".text", CODE, 2, 6, (const u8 *)"\xff\x25\0\0\0\0");
            define(spec->code, p, 0);
        }
        imp.stub = spec->code;
    }
    ns_array_push(l->imports, imp);
}
static void register_import(link_state *l, const char *dll, const char *name, int is_data, int is_sdk) {
    char *ptr = alloc_mem(l, strlen(name) + 7);
    sprintf(ptr, "__imp_%s", name);
    sym *slot = lookup(l, ptr);
    sym *code = is_data ? NULL : lookup(l, name);
    if (slot->imp) return;
    import_spec *spec = alloc_mem(l, sizeof(*spec));
    *spec = (import_spec){.dll = dll, .name = name, .slot = slot, .code = code, .is_data = is_data, .is_sdk = is_sdk, .added = 0};
    slot->imp = spec;
    if (code && !code->imp) code->imp = spec;
}
static void load_import(link_state *l, span b) {
    const char *name = str_at(b, 20), *dll = str_at(b, 21 + strlen(name));
    unsigned kind = rd16(b.p + 18);
    if ((kind >> 2) != 1)
        fail("unsupported import type %u for %s\n", kind, name);
    int is_data = (kind & 3) != 0;
    char *ptr = alloc_mem(l, strlen(name) + 7);
    sprintf(ptr, "__imp_%s", name);
    import_spec *spec = alloc_mem(l, sizeof(*spec));
    *spec = (import_spec){
        .dll = dll,
        .name = name,
        .slot = lookup(l, ptr),
        .code = is_data ? NULL : lookup(l, name),
        .is_data = is_data,
        .added = 0,
    };
    materialize_import(l, spec);
}
static void load_manifest(link_state *l, span b) {
    const char *p = (const char *)b.p;
    const char *end = p + b.n;
    const char *dll = NULL;
    int is_sdk = 0;
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        const char *line_end = nl ? nl : end;
        while (p < line_end && (*p == ' ' || *p == '\t' || *p == '\r')) p++;
        const char *trim_end = line_end;
        while (trim_end > p && (trim_end[-1] == ' ' || trim_end[-1] == '\t' || trim_end[-1] == '\r')) trim_end--;
        if (p < trim_end && *p != '#') {
            if ((size_t)(trim_end - p) > 4 && !memcmp(p, "dll ", 4)) {
                const char *val = p + 4;
                while (val < trim_end && (*val == ' ' || *val == '\t')) val++;
                dll = dup_str(l, val, (size_t)(trim_end - val));
                is_sdk = 0;
            } else if ((size_t)(trim_end - p) > 8 && !memcmp(p, "sdk_dll ", 8)) {
                const char *val = p + 8;
                while (val < trim_end && (*val == ' ' || *val == '\t')) val++;
                dll = dup_str(l, val, (size_t)(trim_end - val));
                is_sdk = 1;
            } else if ((size_t)(trim_end - p) > 5 && !memcmp(p, "code ", 5)) {
                check(dll != NULL);
                const char *val = p + 5;
                while (val < trim_end && (*val == ' ' || *val == '\t')) val++;
                register_import(l, dll, dup_str(l, val, (size_t)(trim_end - val)), 0, is_sdk);
            } else if ((size_t)(trim_end - p) > 5 && !memcmp(p, "data ", 5)) {
                check(dll != NULL);
                const char *val = p + 5;
                while (val < trim_end && (*val == ' ' || *val == '\t')) val++;
                register_import(l, dll, dup_str(l, val, (size_t)(trim_end - val)), 1, is_sdk);
            } else {
                fail("invalid import manifest line\n");
            }
        }
        p = nl ? nl + 1 : end;
    }
}
static int member_already_loaded(link_state *l, const u8 *p) {
    for (size_t i = 0; i < ns_array_length(l->loaded_members); i++)
        if (l->loaded_members[i] == p)
            return 1;
    return 0;
}
static void load_obj(link_state *l, span b) {
    const u8 *h = at(b, 0, 20);
    if (rd(h) == 0xffff0000) {
        load_import(l, b);
        return;
    }
    check(rd16(h) == 0x8664 && !rd16(h + 16));
    u32 count = rd16(h + 2), n = rd(h + 12);
    const u8 *table = n ? at(b, rd(h + 8), 18ULL * n) : NULL;
    span strings = {NULL, 0};
    if (n) {
        size_t start = rd(h + 8) + 18ULL * n;
        const u8 *pool = at(b, start, 4);
        strings = (span){pool, rd(pool)};
        at(b, start, strings.n);
    }
    u8 *skipped = alloc_mem(l, count + 1);
    u8 *discarded = alloc_mem(l, count + 1);
    u8 *comdat_sel = alloc_mem(l, count + 1);
    u32 *comdat_assoc = alloc_mem(l, sizeof(u32) * (count + 1));
    const char **comdat_leader = alloc_mem(l, sizeof(const char *) * (count + 1));

    for (u32 i = 1; i <= count; i++) {
        const u8 *a = at(b, 20 + 40 * (i - 1), 40);
        u32 flags = rd(a + 36);
        // Skip IMAGE_SCN_LNK_INFO (0x200, .drectve), IMAGE_SCN_LNK_REMOVE (0x800),
        // IMAGE_SCN_MEM_DISCARDABLE (0x02000000), and non-allocatable sections.
        if ((flags & 0x02000a00) || !(flags & 0xe0000000))
            skipped[i] = 1;
    }
    // Pass 1: inspect COMDAT auxiliary records and leader symbols.
    for (u32 i = 0; i < n;) {
        const u8 *a = table + 18 * i;
        u32 sec = rd16(a + 12), cls = a[16];
        u8 naux = a[17];
        check(i + naux < n);
        if (sec >= 1 && sec <= count && !skipped[sec]) {
            u32 flags = rd(h + 20 + 40 * (sec - 1) + 36);
            if (flags & 0x1000) {
                if (cls == 3 && naux >= 1 && !comdat_sel[sec]) {
                    const u8 *aux = a + 18;
                    comdat_sel[sec] = aux[14];
                    comdat_assoc[sec] = (u32)rd16(aux + 12) | ((u32)rd16(aux + 16) << 16);
                } else if (cls == 2 && !comdat_leader[sec]) {
                    comdat_leader[sec] = rd(a) ? short_name(l, a) : str_at(strings, rd(a + 4));
                }
            }
        }
        i += 1 + naux;
    }
    // Discard duplicate non-associative COMDAT sections.
    for (u32 i = 1; i <= count; i++) {
        if (skipped[i]) continue;
        u32 flags = rd(h + 20 + 40 * (i - 1) + 36);
        if (!(flags & 0x1000) || comdat_sel[i] == 5) continue;
        if (comdat_leader[i]) {
            sym *s = lookup(l, comdat_leader[i]);
            if (s->defined) {
                if (comdat_sel[i] == 1)
                    fail("duplicate symbol %s\n", s->name);
                discarded[i] = 1;
            }
        }
    }
    // Pass 2: discard associative COMDAT sections whose target section was discarded or skipped.
    int changed = 1;
    while (changed) {
        changed = 0;
        for (u32 i = 1; i <= count; i++) {
            if (skipped[i] || discarded[i]) continue;
            if (comdat_sel[i] == 5) {
                u32 target = comdat_assoc[i];
                if (!target || target > count || skipped[target] || discarded[target]) {
                    discarded[i] = 1;
                    changed = 1;
                }
            }
        }
    }

    reference *refs = alloc_mem(l, sizeof(*refs) * n);
    piece **parts = alloc_mem(l, sizeof(*parts) * (count + 1));
    // Pass 3: add surviving sections as pieces.
    for (u32 i = 1; i <= count; i++) {
        if (skipped[i] || discarded[i])
            continue;
        const u8 *a = at(b, 20 + 40 * (i - 1), 40);
        u32 flags = rd(a + 36), size = rd(a + 16);
        const char *name = short_name(l, a);
        if (*name == '/')
            name = str_at(strings, strtoul(name + 1, NULL, 10));
        int g = flags & 0x20 ? CODE : flags & 0x80 ? ZERO : flags & 0x80000000 ? RW : RO;
        if (!strncmp(name, ".pdata", 6))
            g = PD;
        if (!strncmp(name, ".xdata", 6))
            g = XD;
        if (!strncmp(name, ".tls", 4))
            g = TLS;
        if (!strncmp(name, ".CRT", 4))
            g = CRT;
        u32 al = (flags >> 20) & 15;
        piece *p = parts[i] = add(l, name, g, al ? 1u << (al - 1) : 1, size, rd(a + 20) ? at(b, rd(a + 20), size) : NULL);
        p->refs = refs;
        p->nrefs = n;
        u32 off = rd(a + 24);
        p->nrel = rd16(a + 32);
        if (flags & 0x01000000) {
            p->nrel = rd(at(b, off, 10)) - 1;
            off += 10;
        }
        p->rel = at(b, off, 10ULL * p->nrel);
    }
    // Pass 4: register symbol references and definitions.
    for (u32 i = 0; i < n;) {
        const u8 *a = table + 18 * i;
        u32 sec = rd16(a + 12), val = rd(a + 8), cls = a[16];
        check(i + a[17] < n);
        int is_special = (sec == 0xFFFF || sec == 0xFFFE);
        if (!is_special && sec >= 1 && sec <= count && parts[sec])
            refs[i] = (reference){parts[sec], val, NULL};
        if (cls == 2 || cls == 105) {
            const char *name = rd(a) ? short_name(l, a) : str_at(strings, rd(a + 4));
            sym *s = lookup(l, name);
            if (!sec) {
                refs[i].external = s;
                if (cls == 2 && val > s->common)
                    s->common = val;
                if (cls == 105) {
                    check(a[17] && rd(a + 18) < n);
                    const u8 *fallback = table + 18 * rd(a + 18);
                    s->alias = lookup(l, rd(fallback) ? short_name(l, fallback) : str_at(strings, rd(fallback + 4)));
                }
            } else if (!is_special && sec <= count && discarded[sec]) {
                // Redirect references to discarded COMDAT definitions to the winning symbol.
                refs[i].external = s;
            } else if (!is_special && sec <= count && parts[sec]) {
                if (!s->defined || !(rd(h + 20 + 40 * (sec - 1) + 36) & 0x1000))
                    define(s, parts[sec], val);
            }
        }
        i += 1 + a[17];
    }
    for (u32 i = 1; i <= count; i++) {
        piece *p = parts[i];
        if (!p)
            continue;
        for (u32 j = 0; j < p->nrel; j++) {
            u32 k = rd(p->rel + j * 10 + 4);
            check(k < n);
            if (refs[k].external)
                require_symbol(l, refs[k].external);
        }
    }
}
static void input(link_state *l, const char *path) {
    FILE *f = ns_os_fopen(path, "rb");
    if (!f)
        fail("cannot read %s\n", path);
    check(!fseek(f, 0, SEEK_END));
    long len = ftell(f);
    check(len > 0 && len < 0x40000000);
    rewind(f);
    u8 *buf = alloc_mem(l, len);
    check(fread(buf, 1, len, f) == (size_t)len);
    fclose(f);
    span b = {buf, (size_t)len};
    if (b.n >= 19 && !memcmp(b.p, "#ns-win-imports-v1\n", 19)) {
        load_manifest(l, (span){b.p + 19, b.n - 19});
        return;
    }
    if (b.n >= 20 && !memcmp(b.p, "#ns-win-imports-v1\r\n", 20)) {
        load_manifest(l, (span){b.p + 20, b.n - 20});
        return;
    }
    if (b.n < 8 || memcmp(b.p, "!<arch>\n", 8)) {
        load_obj(l, b);
        return;
    }
    check(b.n >= 68);
    if (memcmp(at(b, 8, 2), "/ ", 2))
        return;
    u32 n = rd_be32(at(b, 68, 4));
    size_t pos = 72 + 4ULL * n;
    at(b, pos, 0);
    for (u32 i = 0; i < n; i++) {
        const char *name = str_at(b, pos);
        pos += strlen(name) + 1;
        sym *s = lookup(l, name);
        if (s->member.p)
            continue;
        size_t off = rd_be32(buf + 72 + i * 4);
        const u8 *a = at(b, off, 60);
        char size[11] = {0};
        memcpy(size, a + 48, 10);
        size_t bytes = strtoul(size, NULL, 10);
        s->member = (span){at(b, off + 60, bytes), bytes};
    }
}
static reference resolve_ref(reference r) {
    sym *s = r.external;
    if (s) {
        for (int i = 0; i < 16 && !s->defined && s->alias; i++)
            s = s->alias;
        if (!s->defined)
            fail("unresolved symbol %s\n", s->name);
        r = s->def;
    } else
        check(r.part);
    return r;
}
static u32 address(reference r) {
    r = resolve_ref(r);
    return (r.part ? r.part->rva : 0) + r.value;
}
static u32 resolved(link_state *l, const char *name) { return address((reference){.external = lookup(l, name)}); }
static int ascii_casecmp(const char *a, const char *b) {
    for (;;) {
        unsigned char ca = (unsigned char)*a++, cb = (unsigned char)*b++;
        if (ca >= 'A' && ca <= 'Z')
            ca += 'a' - 'A';
        if (cb >= 'A' && cb <= 'Z')
            cb += 'a' - 'A';
        if (ca != cb)
            return (int)ca - (int)cb;
        if (!ca)
            return 0;
    }
}
static int compare_part(const void *a, const void *b) {
    piece *p = *(piece **)a, *q = *(piece **)b;
    int d = p->group - q->group;
    if (d)
        return d;
    d = strcmp(p->name, q->name);
    return d ? d : (int)p->order - (int)q->order;
}
static int compare_import(const void *a, const void *b) {
    int d = ascii_casecmp(((const import *)a)->dll, ((const import *)b)->dll);
    return d ? d : strcmp(((const import *)a)->name, ((const import *)b)->name);
}
static int compare_rva(const void *a, const void *b) { return (rd(a) > rd(b)) - (rd(a) < rd(b)); }
static u32 align_to(u32 n, u32 a) { return (n + a - 1) & ~(a - 1); }
// Two passes over sorted imports. Each DLL gets two terminated arrays,
// the immutable lookup table and the loader's writable address table.
static u32 import_table(link_state *l, u32 base) {
    u32 n = ns_array_length(l->imports), groups = 0;
    if (!n) {
        l->opt.data_dir[1] = (ns_pe_data_directory){0, 0};
        l->opt.data_dir[12] = (ns_pe_data_directory){0, 0};
        return 0;
    }
    for (u32 i = 0; i < n; i++)
        if (!i || ascii_casecmp(l->imports[i - 1].dll, l->imports[i].dll))
            groups++;
    u32 desc = base, ilt = align_to(base + 20 * (groups + 1), 8), iat = ilt + 8 * (n + groups), pos = iat + 8 * (n + groups);
    u8 *m = l->image;
    l->opt.data_dir[1] = (ns_pe_data_directory){base, 20 * (groups + 1)};
    l->opt.data_dir[12] = (ns_pe_data_directory){iat, 8 * (n + groups)};
    for (u32 i = 0; i < n; i++) {
        import imp = l->imports[i];
        if (!i || ascii_casecmp(imp.dll, l->imports[i - 1].dll)) {
            if (i) {
                ilt += 8;
                iat += 8;
            }
            if (m) {
                wr(m + desc, ilt);
                wr(m + desc + 12, pos);
                wr(m + desc + 16, iat);
                strcpy((char *)m + pos, imp.dll);
            }
            desc += 20;
            pos += strlen(imp.dll) + 1;
        }
        pos = align_to(pos, 2);
        if (m) {
            strcpy((char *)m + pos + 2, imp.name);
            wr(m + ilt, pos);
            wr(m + iat, pos);
            imp.slot->def.value = iat;
            if (imp.stub) {
                u32 r = imp.stub->def.part->rva;
                wr(m + r + 2, iat - r - 6);
            }
        }
        pos += strlen(imp.name) + 3;
        ilt += 8;
        iat += 8;
    }
    return pos - base;
}
static void emit_sdk_imports(link_state *l) {
    u32 nsdk = ns_array_length(l->sdk_imports);
    if (!nsdk) return;
    u32 base = l->sdk_tab_piece->rva;
    u32 ent = base;
    u32 str_pos = base + nsdk * 16u;
    u32 cur_dll_rva = 0;
    for (u32 i = 0; i < nsdk; i++) {
        import imp = l->sdk_imports[i];
        if (i == 0 || ascii_casecmp(imp.dll, l->sdk_imports[i - 1].dll) != 0) {
            cur_dll_rva = str_pos;
            strcpy((char *)l->image + str_pos, imp.dll);
            str_pos += (u32)strlen(imp.dll) + 1u;
        }
        u32 sym_rva = str_pos;
        strcpy((char *)l->image + str_pos, imp.name);
        str_pos += (u32)strlen(imp.name) + 1u;
        u32 slot_rva = imp.slot->def.part->rva + imp.slot->def.value;
        wr(l->image + ent + 0, cur_dll_rva);
        wr(l->image + ent + 4, sym_rva);
        wr(l->image + ent + 8, slot_rva);
        wr(l->image + ent + 12, 0);
        ent += 16u;
        if (imp.stub) {
            u32 r = imp.stub->def.part->rva;
            wr(l->image + r + 2, slot_rva - r - 6u);
        }
    }
}
static void apply(link_state *l, piece *p) {
    for (u32 i = 0; i < p->nrel; i++) {
        const u8 *r = p->rel + i * 10;
        u32 off = rd(r), type = rd16(r + 8);
        if (type == 0)
            continue;
        size_t need = type == 1 ? 8 : type == 10 ? 2 : 4;
        check(off <= p->size && p->size - off >= need);
        reference resolved_target = resolve_ref(p->refs[rd(r + 4)]);
        u32 site = p->rva + off, target = (resolved_target.part ? resolved_target.part->rva : 0) + resolved_target.value;
        u8 *dst = l->image + site;
        if (type == 1) {
            u64 addend;
            memcpy(&addend, dst, 8);
            wr64(dst, BASE + target + addend);
            ns_array_push(l->bases, site);
        } else if (type == 3)
            wr(dst, rd(dst) + target);
        else if (type >= 4 && type <= 9)
            wr(dst, rd(dst) + target - site - type);
        else if (type == 10) {
            u16 sec_index = resolved_target.part ? (u16)(resolved_target.part->group + 1) : 0;
            wr16(dst, (u16)(rd16(dst) + sec_index));
        } else if (type == 11) {
            u32 sec_base = resolved_target.part ? l->sh[resolved_target.part->group].virtual_address : 0;
            wr(dst, rd(dst) + target - sec_base);
        } else
            fail("unsupported AMD64 relocation %u in %s\n", type, p->name);
    }
}
static void base_relocs(link_state *l) {
    u32 n = ns_array_length(l->bases), pos = l->sh[RELOC].virtual_address;
    if (n > 1)
        qsort(l->bases, n, 4, compare_rva);
    for (u32 i = 0; i < n;) {
        u32 page = l->bases[i] & ~4095u, start = pos;
        wr(l->image + pos, page);
        pos += 8;
        while (i < n && l->bases[i] - page < 4096) {
            u16 item = 0xa000 | (l->bases[i++] - page);
            memcpy(l->image + pos, &item, 2);
            pos += 2;
        }
        pos = align_to(pos, 4);
        wr(l->image + start + 4, pos - start);
    }
    ns_pe_section_header *s = &l->sh[RELOC];
    s->virtual_size = pos - s->virtual_address;
    l->opt.data_dir[5] = (ns_pe_data_directory){s->virtual_size ? s->virtual_address : 0, s->virtual_size};
    l->opt.size_of_image = align_to(pos, 4096);
}
static void build_icon_rsrc(link_state *l, u32 rsrc_rva) {
    const u8 *ico = l->ico_data;
    size_t n = l->ico_size;
    if (!ico || n == 0) return;
    check(n >= 6);
    u16 reserved = rd16(ico + 0);
    u16 type = rd16(ico + 2);
    u16 count = rd16(ico + 4);
    check(reserved == 0 && type == 1 && count >= 1 && count <= 64);
    check(6 + (size_t)count * 16 <= n);

    for (u16 i = 0; i < count; i++) {
        const u8 *e = ico + 6 + (size_t)i * 16;
        u32 bytes = rd(e + 8);
        u32 off = rd(e + 12);
        check(bytes > 0 && off <= n && bytes <= n - off);
    }

    // Resource directory layout:
    //   Root dir: 16 + 2*8 = 32 bytes (type 3 RT_ICON, type 14 RT_GROUP_ICON)
    //   RT_ICON id dir: 16 + count*8
    //   RT_GROUP_ICON id dir: 16 + 8 = 24
    //   (count + 1) lang dirs: 24 each (lang 0x0409)
    //   (count + 1) data entries: 16 each
    //   Payloads (4-byte aligned): count icon blobs + GRPICONDIR (6 + count*14)
    u32 root_off = 0;
    u32 icon_id_off = 32;
    u32 group_id_off = icon_id_off + 16u + (u32)count * 8u;
    u32 lang_off = group_id_off + 24u;
    u32 data_entry_off = lang_off + ((u32)count + 1u) * 24u;
    u32 payload_off = data_entry_off + ((u32)count + 1u) * 16u;

    u32 icon_payload_off[64];
    u32 icon_payload_sz[64];
    u32 cur = payload_off;
    for (u16 i = 0; i < count; i++) {
        const u8 *e = ico + 6 + (size_t)i * 16;
        u32 bytes = rd(e + 8);
        icon_payload_off[i] = cur;
        icon_payload_sz[i] = bytes;
        cur = align_to(cur + bytes, 4);
    }
    u32 group_payload_off = cur;
    u32 group_payload_sz = 6u + (u32)count * 14u;
    cur = align_to(cur + group_payload_sz, 4);

    u8 *buf = alloc_mem(l, cur);
    l->rsrc_buf = buf;
    l->rsrc_size = cur;

    // Root directory (2 ID entries: 3 = RT_ICON, 14 = RT_GROUP_ICON)
    wr16(buf + root_off + 14, 2);
    wr(buf + root_off + 16, 3);
    wr(buf + root_off + 20, 0x80000000u | icon_id_off);
    wr(buf + root_off + 24, 14);
    wr(buf + root_off + 28, 0x80000000u | group_id_off);

    // RT_ICON ID directory (IDs 1..count)
    wr16(buf + icon_id_off + 14, count);
    for (u16 i = 0; i < count; i++) {
        u32 ent = icon_id_off + 16u + (u32)i * 8u;
        u32 loff = lang_off + (u32)i * 24u;
        wr(buf + ent, (u32)i + 1u);
        wr(buf + ent + 4, 0x80000000u | loff);
    }

    // RT_GROUP_ICON ID directory (ID 1)
    u32 group_lang_off = lang_off + (u32)count * 24u;
    wr16(buf + group_id_off + 14, 1);
    wr(buf + group_id_off + 16, 1);
    wr(buf + group_id_off + 20, 0x80000000u | group_lang_off);

    // Language directories + IMAGE_RESOURCE_DATA_ENTRY records
    for (u16 i = 0; i < count; i++) {
        u32 loff = lang_off + (u32)i * 24u;
        u32 deoff = data_entry_off + (u32)i * 16u;
        wr16(buf + loff + 14, 1);
        wr(buf + loff + 16, 0x0409u);
        wr(buf + loff + 20, deoff);
        wr(buf + deoff, rsrc_rva + icon_payload_off[i]);
        wr(buf + deoff + 4, icon_payload_sz[i]);
        const u8 *e = ico + 6 + (size_t)i * 16;
        u32 off = rd(e + 12);
        memcpy(buf + icon_payload_off[i], ico + off, icon_payload_sz[i]);
    }

    u32 gdeoff = data_entry_off + (u32)count * 16u;
    wr16(buf + group_lang_off + 14, 1);
    wr(buf + group_lang_off + 16, 0x0409u);
    wr(buf + group_lang_off + 20, gdeoff);
    wr(buf + gdeoff, rsrc_rva + group_payload_off);
    wr(buf + gdeoff + 4, group_payload_sz);

    // GRPICONDIR payload
    u8 *gp = buf + group_payload_off;
    wr16(gp + 0, 0);
    wr16(gp + 2, 1);
    wr16(gp + 4, count);
    for (u16 i = 0; i < count; i++) {
        const u8 *e = ico + 6 + (size_t)i * 16;
        u8 *ge = gp + 6 + (size_t)i * 14;
        memcpy(ge, e, 12);
        wr16(ge + 12, (u16)(i + 1));
    }
}
static void layout(link_state *l) {
    static const char *names[] = {".text", ".rdata", ".data", ".bss", ".pdata", ".xdata", ".tls", ".CRT", ".idata", ".reloc"};
    u32 n = ns_array_length(l->parts), pos = 4096, index = 0;
    if (n > 1)
        qsort(l->parts, n, sizeof(piece *), compare_part);
    if (ns_array_length(l->imports) > 1)
        qsort(l->imports, ns_array_length(l->imports), sizeof(import), compare_import);
    size_t capacity = 0;
    for (int g = 0; g <= RELOC; g++) {
        ns_pe_section_header *s = &l->sh[g];
        strcpy(s->name, names[g]);
        s->virtual_address = pos;
        s->characteristics = g == CODE                                    ? 0x60000020
                             : g == ZERO                                  ? 0xc0000080
                             : g == RW || g == TLS || g == CRT || g == ID ? 0xc0000040
                                                                          : 0x40000040;
        while (index < n && l->parts[index]->group == g) {
            piece *p = l->parts[index++];
            pos = align_to(pos, p->align);
            p->rva = pos;
            check(pos < 0x40000000 && p->size < 0x40000000 - pos);
            pos += p->size;
            capacity += 12ULL * p->nrel;
        }
        if (g == ID)
            pos += import_table(l, pos);
        s->virtual_size = pos - s->virtual_address;
        pos = align_to(pos + (!s->virtual_size), 4096);
    }
    l->image = alloc_mem(l, pos + capacity);
    for (u32 i = 0; i < n; i++) {
        piece *p = l->parts[i];
        if (p->data)
            memcpy(l->image + p->rva, p->data, p->size);
    }
    import_table(l, l->sh[ID].virtual_address);
    emit_sdk_imports(l);
    for (u32 i = 0; i < n; i++)
        apply(l, l->parts[i]);
    ns_pe_section_header pd = l->sh[PD];
    check(!(pd.virtual_size % 12));
    if (pd.virtual_size > 12)
        qsort(l->image + pd.virtual_address, pd.virtual_size / 12, 12, compare_rva);
    l->opt.data_dir[3] = (ns_pe_data_directory){pd.virtual_size ? pd.virtual_address : 0, pd.virtual_size};
    l->opt.data_dir[9] = lookup(l, "_tls_used")->defined ? (ns_pe_data_directory){resolved(l, "_tls_used"), 40} : (ns_pe_data_directory){0, 0};
    base_relocs(l);
    if (l->ico_data && l->ico_size) {
        u32 rsrc_rva = l->opt.size_of_image;
        build_icon_rsrc(l, rsrc_rva);
        ns_pe_section_header *s = &l->sh[RSRC];
        strcpy(s->name, ".rsrc");
        s->virtual_address = rsrc_rva;
        s->virtual_size = l->rsrc_size;
        s->characteristics = 0x40000040u;
        l->opt.data_dir[2] = (ns_pe_data_directory){rsrc_rva, l->rsrc_size};
        l->opt.size_of_image = align_to(rsrc_rva + l->rsrc_size, 4096);
    } else {
        l->opt.data_dir[2] = (ns_pe_data_directory){0, 0};
    }
}
static void emit_image(link_state *l, const char *path, ns_bool windowed) {
    int nsec = l->rsrc_size ? COUNT : COUNT - 1;
    ns_pe_dos_header dos = {.e_magic = 0x5a4d, .e_lfanew = 64};
    ns_pe_file_header file = {.machine = NS_PE_MACHINE_AMD64,
                              .number_of_sections = (u16)nsec,
                              .size_of_optional_header = sizeof(l->opt),
                              .characteristics = 0x22};
    ns_pe_optional_header *o = &l->opt;
    o->magic = NS_PE_OPT_MAGIC_PE32PLUS;
    o->image_base = BASE;
    o->file_alignment = 512;
    o->section_alignment = 4096;
    o->major_os_version = o->major_subsystem_version = 6;
    o->size_of_headers = 1024;
    o->subsystem = windowed ? NS_PE_SUBSYSTEM_GUI : NS_PE_SUBSYSTEM_CUI;
    o->dll_characteristics = 0x8160;
    o->size_of_stack_reserve = 67108864;
    o->size_of_stack_commit = o->size_of_heap_commit = 4096;
    o->size_of_heap_reserve = 1048576;
    o->number_of_rva_and_sizes = 16;
    o->base_of_code = 4096;
    o->address_of_entry_point = lookup(l, "mainCRTStartup")->defined ? resolved(l, "mainCRTStartup") : resolved(l, "main");
    u32 raw = o->size_of_headers;
    for (int i = 0; i < nsec; i++) {
        ns_pe_section_header *s = &l->sh[i];
        if (i == ZERO) {
            o->size_of_uninitialized_data = s->virtual_size;
            continue;
        }
        s->pointer_to_raw_data = raw;
        s->size_of_raw_data = align_to(s->virtual_size, 512);
        raw += s->size_of_raw_data;
        if (i == CODE)
            o->size_of_code = s->size_of_raw_data;
        else
            o->size_of_initialized_data += s->size_of_raw_data;
    }
    u8 *m = l->image;
    memcpy(m, &dos, sizeof(dos));
    wr(m + 64, NS_PE_SIGNATURE);
    memcpy(m + 68, &file, sizeof(file));
    memcpy(m + 88, o, sizeof(*o));
    memcpy(m + 328, l->sh, (size_t)nsec * sizeof(ns_pe_section_header));
    FILE *f = ns_os_fopen(path, "wb");
    if (!f)
        fail("cannot create %s\n", path);
    check(fwrite(m, 1, 1024, f) == 1024);
    for (int i = 0; i < nsec; i++) {
        ns_pe_section_header s = l->sh[i];
        if (!s.size_of_raw_data) continue;
        if (i == RSRC) {
            check(fwrite(l->rsrc_buf, 1, l->rsrc_size, f) == l->rsrc_size);
            u32 pad = s.size_of_raw_data - l->rsrc_size;
            if (pad) {
                static const u8 zeros[512] = {0};
                check(fwrite(zeros, 1, pad, f) == pad);
            }
        } else {
            check(fwrite(m + s.virtual_address, 1, s.size_of_raw_data, f) == s.size_of_raw_data);
        }
    }
    check(!fclose(f));
}
void ns_pe_link_ex_rpath(const char **inputs, const char *path, const u8 *ico_data, size_t ico_size,
                         ns_bool windowed, const char *sdk_rpath) {
    link_state *l = calloc(1, sizeof(*l));
    check(l);
    l->ico_data = ico_data;
    l->ico_size = ico_size;
    define(lookup(l, "__ImageBase"), NULL, 0);
    static const u64 empty[] = {~0ULL, 0};
    piece *list = add(l, ".rdata", RO, 8, 16, (const u8 *)empty);
    define(lookup(l, "__CTOR_LIST__"), list, 0);
    define(lookup(l, "__DTOR_LIST__"), list, 0);
    define(lookup(l, "__RUNTIME_PSEUDO_RELOC_LIST__"), list, 8);
    define(lookup(l, "__RUNTIME_PSEUDO_RELOC_LIST_END__"), list, 8);
    l->sdk_tab_piece = add(l, ".rdata", RO, 4, 0, NULL);
    define(lookup(l, "__ns_sdk_imports_start"), l->sdk_tab_piece, 0);
    define(lookup(l, "__ns_sdk_imports_end"), l->sdk_tab_piece, 0);
    piece *rpath_piece = add(l, ".rdata", RO, 1, 1, (const u8 *)"");
    define(lookup(l, "__ns_sdk_rpath"), rpath_piece, 0);
    for (int i = 0; inputs[i]; i++) {
        int duplicate = 0;
        for (int j = 0; j < i; j++)
            if (!strcmp(inputs[i], inputs[j]))
                duplicate = 1;
        if (!duplicate)
            input(l, inputs[i]);
    }
    sym *entry = lookup(l, "mainCRTStartup");
    if (!entry->member.p && !entry->defined)
        entry = lookup(l, "main");
    require_symbol(l, entry);
    sym *tls = lookup(l, "_tls_used");
    if (tls->member.p || tls->defined)
        require_symbol(l, tls);
    for (size_t i = 0; i < ns_array_length(l->queue); i++) {
        sym *s = l->queue[i];
        if (s->defined)
            continue;
        if (s->member.p && !member_already_loaded(l, s->member.p)) {
            ns_array_push(l->loaded_members, s->member.p);
            load_obj(l, s->member);
        }
        if (!s->defined && s->imp)
            materialize_import(l, s->imp);
        if (!s->defined && s->alias)
            require_symbol(l, s->alias);
        else if (!s->defined && s->common) {
            u32 align = s->common >= 16 ? 16 : s->common >= 8 ? 8 : s->common >= 4 ? 4 : 1;
            define(s, add(l, ".bss", ZERO, align, s->common, NULL), 0);
        } else if (!s->defined)
            fail("unresolved symbol %s\n", s->name);
    }
    u32 nsdk = ns_array_length(l->sdk_imports);
    // A fully linked program has no SDK DLLs to locate. Keep the empty
    // CRT string and omit the builder's absolute SDK path from the image.
    if (nsdk && sdk_rpath) {
        size_t len = strlen(sdk_rpath);
        rpath_piece->data = (const u8 *)dup_str(l, sdk_rpath, len);
        rpath_piece->size = (u32)len + 1;
    }
    if (nsdk > 1)
        qsort(l->sdk_imports, nsdk, sizeof(import), compare_import);
    u32 table_bytes = nsdk * 16u;
    u32 sdk_size = table_bytes;
    for (u32 i = 0; i < nsdk; i++) {
        if (i == 0 || ascii_casecmp(l->sdk_imports[i].dll, l->sdk_imports[i - 1].dll) != 0)
            sdk_size += (u32)strlen(l->sdk_imports[i].dll) + 1u;
        sdk_size += (u32)strlen(l->sdk_imports[i].name) + 1u;
    }
    l->sdk_tab_piece->size = sdk_size;
    lookup(l, "__ns_sdk_imports_end")->def.value = table_bytes;
    layout(l);
    emit_image(l, path, windowed);
    for (size_t i = 0; i < ns_array_length(l->owned); i++)
        free(l->owned[i]);
    ns_array_free(l->owned);
    ns_array_free(l->queue);
    ns_array_free(l->loaded_members);
    ns_array_free(l->parts);
    ns_array_free(l->imports);
    ns_array_free(l->sdk_imports);
    ns_array_free(l->bases);
    free(l);
}
void ns_pe_link_ex(const char **inputs, const char *path, const u8 *ico_data, size_t ico_size, ns_bool windowed) {
    ns_pe_link_ex_rpath(inputs, path, ico_data, ico_size, windowed, NULL);
}
void ns_pe_link(const char **inputs, const char *path) {
    ns_pe_link_ex_rpath(inputs, path, NULL, 0, false, NULL);
}
