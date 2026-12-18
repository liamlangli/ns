#include "ns_coff.h"
#include <stdio.h>
#include <string.h>

enum { TEXT, RDATA, DATA, BSS, PDATA, XDATA, INIT, NSEC };
enum { ADDR64 = 1, ADDR32NB = 3, REL32 = 4 };

typedef struct {
    ns_str bytes, relocs;
} section;

typedef struct {
    section sec[NSEC];
    ns_str symbols, names;
    ns_str *lookup;
} object;

static void put(ns_str *b, u32 v, int size) {
    u8 bytes[4] = {v, v >> 8, v >> 16, v >> 24};
    ns_str_append_len(b, (const char *)bytes, size);
}

static u32 symbol(object *o, ns_str name, int sec, u32 value, int storage) {
    ns_str *s = &o->symbols;
    u32 index = s->len / 18;
    if (name.len <= 8) {
        ns_str_append(s, name);
        ns_str_append_len(s, "\0\0\0\0\0\0\0", 8 - name.len);
    } else {
        put(s, 0, 4);
        put(s, o->names.len, 4);
        ns_str_append(&o->names, name);
        put(&o->names, 0, 1);
    }
    put(s, value, 4);
    put(s, sec + 1, 2);
    put(s, sec == TEXT ? 32 : 0, 2);
    put(s, storage, 2); // storage class and zero auxiliary symbols
    ns_array_push(o->lookup, name);
    return index;
}

static int find_symbol(object *o, ns_str name) {
    for (int i = NSEC; i < (int)ns_array_length(o->lookup); ++i)
        if (ns_str_equals(name, o->lookup[i]))
            return i;
    return -1;
}

static void reloc(section *s, u32 at, u32 target, int type) {
    put(&s->relocs, at, 4);
    put(&s->relocs, target, 4);
    put(&s->relocs, type, 2);
}

static void field(section *s, u32 target, int type, u32 addend) {
    reloc(s, s->bytes.len, target, type);
    put(&s->bytes, addend, 4);
    if (type == ADDR64)
        put(&s->bytes, 0, 4);
}

static void strings(object *o, ns_amd64_module_bin *m) {
    section *s = o->sec;
    for (int i = 0; i < m->nstr; ++i)
        put(&s[RDATA].bytes, m->strlens[i], 4);
    if (!m->nstr)
        put(&s[RDATA].bytes, 0, 4);
    for (int i = 0; i < m->nstr || !i; ++i) {
        field(&s[DATA], RDATA, ADDR64, s[RDATA].bytes.len);
        if (m->nstr)
            ns_str_append_len(&s[RDATA].bytes, m->strtab[i], m->strlens[i]);
        put(&s[RDATA].bytes, 0, 1);
    }
    // CRT initializer, a leaf tail call to ns_rt_set_strtab(tab, lens, n).
    field(&s[INIT], TEXT, ADDR64, s[TEXT].bytes.len);
    ns_str_append_len(&s[TEXT].bytes, "\x48\x8d\x0d", 3);
    field(&s[TEXT], DATA, REL32, 0);
    ns_str_append_len(&s[TEXT].bytes, "\x48\x8d\x15", 3);
    field(&s[TEXT], RDATA, REL32, 0);
    ns_str_append_len(&s[TEXT].bytes, "\x41\xb8", 2);
    put(&s[TEXT].bytes, m->nstr, 4);
    put(&s[TEXT].bytes, 0xe9, 1);
    int rt_sym = find_symbol(o, ns_str_cstr("ns_rt_set_strtab"));
    if (rt_sym < 0)
        rt_sym = symbol(o, ns_str_cstr("ns_rt_set_strtab"), -1, 0, 2);
    field(&s[TEXT], rt_sym, REL32, 0);
}

static ns_bool build(object *o, ns_amd64_module_bin *m) {
    section *s = o->sec;
    int count = (int)ns_array_length(m->fns);
    for (int i = 0; i < count; ++i) {
        ns_amd64_fn_bin *fn = &m->fns[i];
        if (!fn->name.len || find_symbol(o, fn->name) >= 0)
            return false;
        symbol(o, fn->name, TEXT, s[TEXT].bytes.len, ns_str_equals_STR(fn->name, "main") ? 2 : 3);
        field(&s[PDATA], TEXT, ADDR32NB, s[TEXT].bytes.len);
        ns_str_append_len(&s[TEXT].bytes, (const char *)fn->text, ns_array_length(fn->text));
        field(&s[PDATA], TEXT, ADDR32NB, s[TEXT].bytes.len);
        field(&s[PDATA], XDATA, ADDR32NB, s[XDATA].bytes.len);
        int size = (4 + 2 * fn->unwind[2] + 3) & ~3;
        if (fn->unwind[0] != 1 || size > (int)sizeof(fn->unwind))
            return false;
        ns_str_append_len(&s[XDATA].bytes, (const char *)fn->unwind, size);
    }
    u32 base = 0;
    for (int i = 0; i < count; ++i) {
        ns_amd64_fn_bin *fn = &m->fns[i];
        u32 end = 0;
        for (int j = 0; j < (int)ns_array_length(fn->call_fixups); ++j) {
            ns_amd64_call_fixup fix = fn->call_fixups[j];
            if (fix.off < end || (u64)fix.off + 4 > ns_array_length(fn->text) || fix.kind > 1)
                return false;
            end = fix.off + 4;
            int id = find_symbol(o, fix.callee);
            if (id < 0)
                id = symbol(o, fix.callee, -1, 0, 2);
            memset(s[TEXT].bytes.data + base + fix.off, 0, 4);
            reloc(&s[TEXT], base + fix.off, id, REL32);
        }
        base += ns_array_length(fn->text);
    }
    strings(o, m);
    return true;
}

static ns_bool write_block(FILE *f, ns_str b) { return !b.len || fwrite(b.data, 1, b.len, f) == (size_t)b.len; }

ns_bool ns_coff_write(ns_amd64_module_bin *m, ns_str path) {
    static const char names[NSEC][9] = {".text", ".rdata", ".data", ".bss", ".pdata", ".xdata", ".CRT$XCU"};
    static const u32 flags[NSEC] = {0x60500020, 0x40400040, 0xc0400040, 0xc0400080, 0x40300040, 0x40300040, 0x40400040};
    object o = {0};
    ns_str h = ns_str_null;
    ns_bool ok = false;
    put(&o.names, 0, 4);
    for (int i = 0; i < NSEC; ++i)
        symbol(&o, ns_str_cstr((char *)names[i]), i, 0, 3);
    if (!build(&o, m))
        goto done;
    u32 offset = 20 + 40 * NSEC;
    put(&h, 0x8664, 2);
    put(&h, NSEC, 2);
    put(&h, 0, 4);
    put(&h, 0, 4);
    put(&h, o.symbols.len / 18, 4);
    put(&h, 0, 4);
    for (int i = 0; i < NSEC; ++i) {
        section s = o.sec[i];
        u32 n = s.relocs.len / 10;
        ns_str_append_len(&h, names[i], 8);
        put(&h, 0, 4);
        put(&h, 0, 4);
        put(&h, s.bytes.len, 4);
        put(&h, s.bytes.len ? offset : 0, 4);
        offset += s.bytes.len;
        put(&h, n ? offset : 0, 4);
        offset += s.relocs.len + (n >= 65535 ? 10 : 0);
        put(&h, 0, 4);
        put(&h, n >= 65535 ? 65535 : n, 2);
        put(&h, 0, 2);
        put(&h, flags[i] | (n >= 65535 ? 0x01000000 : 0), 4);
    }
    for (int i = 0; i < 4; ++i) {
        h.data[8 + i] = offset >> (8 * i);
        o.names.data[i] = (u32)o.names.len >> (8 * i);
    }
    FILE *f = fopen(path.data, "wb");
    if (!f)
        goto done;
    ok = write_block(f, h);
    for (int i = 0; ok && i < NSEC; ++i) {
        section s = o.sec[i];
        ok = write_block(f, s.bytes);
        u32 n = s.relocs.len / 10;
        if (n >= 65535) {
            section marker = {0};
            reloc(&marker, n + 1, 0, 0);
            ok = ok && write_block(f, marker.relocs);
            ns_array_free(marker.relocs.data);
        }
        ok = ok && write_block(f, s.relocs);
    }
    ok = ok && write_block(f, o.symbols) && write_block(f, o.names);
    if (fclose(f))
        ok = false;
done:
    for (int i = 0; i < NSEC; ++i) {
        ns_array_free(o.sec[i].bytes.data);
        ns_array_free(o.sec[i].relocs.data);
    }
    ns_array_free(o.lookup);
    ns_array_free(o.symbols.data);
    ns_array_free(o.names.data);
    ns_array_free(h.data);
    return ok;
}
