/*
 * ns_krt.c - Freestanding Nanoscript linear-memory runtime for bare-metal AArch64.
 *
 * Heap region is fixed at [0x4020_0000, 0x40A0_0000) (8 MiB), keeping all
 * Nanoscript addresses as 32-bit offsets matching src/ns_native_rt.c.
 * All mutations guard against IRQ re-entrancy with hal_irq_save/restore.
 */

#include <stddef.h>
#include <stdint.h>

extern uint64_t hal_irq_save(void);
extern void hal_irq_restore(uint64_t daif);
extern void hal_mmio_write8(uint64_t addr, uint64_t val);
extern void hal_exit_status(uint64_t code);
extern void ns_krt_init_strtab(void);

#define KRT_UART0_DR       0x09000000ULL
#define KRT_HEAP_BASE      0x40200000ULL
#define KRT_HEAP_CAP       0x00800000u /* 8 MiB */
#define KRT_MAX_GLOBALS    4096u
#define KRT_MAX_STRINGS    4096u
#define KRT_MAX_SCOPES     1024u
#define KRT_MAX_OWNED      256u

typedef struct {
    uint32_t owner;
    uint32_t top;
} krt_owned_t;

static uint8_t *const krt_mem = (uint8_t *)KRT_HEAP_BASE;
static uint32_t krt_used = 16u;
static uint32_t krt_high = 16u;
static uint32_t krt_floor = 16u;
static int krt_inited = 0;

static int64_t krt_globals[KRT_MAX_GLOBALS];
static const char **krt_strtab = NULL;
static const int32_t *krt_strlens = NULL;
static int krt_nstr = 0;
static int64_t krt_strcache[KRT_MAX_STRINGS];

static uint32_t krt_scope_marks[KRT_MAX_SCOPES];
static int32_t krt_scope_depth = 0;
static int krt_scope_poisoned = 0;

static krt_owned_t krt_owned_pins[KRT_MAX_OWNED];
static int32_t krt_owned_n = 0;

/* ---- Minimal freestanding libc primitives ---- */
void *memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; i++) d[i] = s[i];
    return dst;
}

void *memmove(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (d < s) {
        for (size_t i = 0; i < n; i++) d[i] = s[i];
    } else if (d > s) {
        for (size_t i = n; i > 0; i--) d[i - 1] = s[i - 1];
    }
    return dst;
}

void *memset(void *dst, int c, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    uint8_t v = (uint8_t)c;
    for (size_t i = 0; i < n; i++) d[i] = v;
    return dst;
}

void bzero(void *dst, size_t n) {
    memset(dst, 0, n);
}

int memcmp(const void *a, const void *b, size_t n) {
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    for (size_t i = 0; i < n; i++) {
        if (pa[i] != pb[i]) return (int)pa[i] - (int)pb[i];
    }
    return 0;
}

size_t strlen(const char *s) {
    if (!s) return 0;
    size_t n = 0;
    while (s[n] != '\0') n++;
    return n;
}

/* ---- UART console helpers ---- */
static void krt_putc(char c) {
    hal_mmio_write8(KRT_UART0_DR, (uint64_t)(uint8_t)c);
}

static void krt_puts(const char *s) {
    if (!s) return;
    while (*s != '\0') krt_putc(*s++);
}

static void krt_put_u64(uint64_t v) {
    char buf[24];
    int i = 0;
    if (v == 0) {
        krt_putc('0');
        return;
    }
    while (v > 0) {
        buf[i++] = (char)('0' + (v % 10ULL));
        v /= 10ULL;
    }
    while (i > 0) krt_putc(buf[--i]);
}

static void krt_panic(const char *msg, int64_t val) {
    krt_puts("\n[krt panic] ");
    krt_puts(msg);
    krt_puts(" (");
    if (val < 0) {
        krt_putc('-');
        krt_put_u64((uint64_t)(-val));
    } else {
        krt_put_u64((uint64_t)val);
    }
    krt_puts(")\n");
    hal_exit_status(2);
}

/* ---- Heap diagnostics exported to kernel .ns ---- */
uint64_t hal_kheap_used(void) { return (uint64_t)krt_used; }
uint64_t hal_kheap_floor(void) { return (uint64_t)krt_floor; }
uint64_t hal_kheap_cap(void) { return (uint64_t)KRT_HEAP_CAP; }

/* ---- Pointer translation ---- */
static uint8_t *krt_ptr(int64_t addr) {
    if (addr >= 0 && (uint64_t)addr < (uint64_t)KRT_HEAP_CAP) {
        return krt_mem + (uint32_t)addr;
    }
    if (addr > 0x10000) {
        return (uint8_t *)(uintptr_t)addr;
    }
    krt_panic("bad address", addr);
    return krt_mem;
}

/* ---- Owned-pin tracking (mirrors ns_native_rt.c) ---- */
static void krt_raise_floor(uint32_t to) {
    if (to > krt_used) to = krt_used;
    if (to > krt_floor) krt_floor = to;
}

static void krt_owned_add(uint32_t owner, uint32_t top) {
    int32_t lo = 0;
    int32_t hi = krt_owned_n;
    while (lo < hi) {
        int32_t mid = (lo + hi) / 2;
        if (krt_owned_pins[mid].owner < owner) lo = mid + 1;
        else hi = mid;
    }
    if (lo > 0 && krt_owned_pins[lo - 1].top >= top) return;
    if (lo < krt_owned_n && krt_owned_pins[lo].owner == owner && krt_owned_pins[lo].top >= top) return;
    int32_t end = lo;
    while (end < krt_owned_n && krt_owned_pins[end].top <= top) end++;
    if (end == lo) {
        if (krt_owned_n >= (int32_t)KRT_MAX_OWNED) {
            krt_raise_floor(top);
            return;
        }
        memmove(krt_owned_pins + lo + 1, krt_owned_pins + lo,
                (size_t)(krt_owned_n - lo) * sizeof(krt_owned_t));
        krt_owned_n++;
    } else if (end > lo + 1) {
        memmove(krt_owned_pins + lo + 1, krt_owned_pins + end,
                (size_t)(krt_owned_n - end) * sizeof(krt_owned_t));
        krt_owned_n -= (end - lo - 1);
    }
    krt_owned_pins[lo].owner = owner;
    krt_owned_pins[lo].top = top;
}

static uint32_t krt_owned_target(uint32_t target) {
    for (int32_t i = 0; i < krt_owned_n && krt_owned_pins[i].owner < target; i++) {
        if (krt_owned_pins[i].top > target) target = krt_owned_pins[i].top;
    }
    return target;
}

static void krt_owned_trim(uint32_t top) {
    while (krt_owned_n > 0 && krt_owned_pins[krt_owned_n - 1].owner >= top) krt_owned_n--;
    int32_t drop = 0;
    while (drop < krt_owned_n && krt_owned_pins[drop].top <= krt_floor) drop++;
    if (drop > 0) {
        memmove(krt_owned_pins, krt_owned_pins + drop,
                (size_t)(krt_owned_n - drop) * sizeof(krt_owned_t));
        krt_owned_n -= drop;
    }
}

/* ---- Runtime initialization ---- */
void ns_rt_init(void) {
    if (krt_inited) return;
    krt_inited = 1;
    krt_used = 16u;
    krt_high = 16u;
    krt_floor = 16u;
    krt_scope_depth = 0;
    krt_scope_poisoned = 0;
    krt_owned_n = 0;
    memset(krt_globals, 0, sizeof(krt_globals));
    memset(krt_strcache, 0, sizeof(krt_strcache));
}

void krt_early_init(void) {
    ns_rt_init();
    ns_krt_init_strtab();
}

int64_t ns_rt_alloc(int64_t size) {
    if (size < 0) size = 0;
    uint64_t daif = hal_irq_save();
    if (!krt_inited) ns_rt_init();
    uint32_t addr = (krt_used + 7u) & ~7u;
    uint32_t n = (uint32_t)size;
    if ((uint64_t)addr + (uint64_t)n + 16ULL > (uint64_t)KRT_HEAP_CAP) {
        hal_irq_restore(daif);
        krt_panic("kernel heap overflow", (int64_t)n);
    }
    krt_used = addr + n;
    if (addr < krt_high) {
        uint32_t stop = krt_used < krt_high ? krt_used : krt_high;
        memset(krt_mem + addr, 0, (size_t)(stop - addr));
    }
    if (krt_used > krt_high) krt_high = krt_used;
    hal_irq_restore(daif);
    return (int64_t)addr;
}

int64_t ns_rt_load(int64_t addr, int64_t off, int64_t size) {
    uint8_t *p = krt_ptr(addr + off);
    switch (size) {
    case 1: return (int64_t)(int8_t)p[0];
    case -1: return (int64_t)p[0];
    case 2: {
        int16_t v;
        memcpy(&v, p, 2);
        return (int64_t)v;
    }
    case -2: {
        uint16_t v;
        memcpy(&v, p, 2);
        return (int64_t)v;
    }
    case -4: {
        uint32_t v;
        memcpy(&v, p, 4);
        return (int64_t)v;
    }
    case 8: {
        int64_t v;
        memcpy(&v, p, 8);
        return v;
    }
    default: {
        int32_t v;
        memcpy(&v, p, 4);
        return (int64_t)v;
    }
    }
}

void ns_rt_store(int64_t addr, int64_t off, int64_t val, int64_t size) {
    uint8_t *p = krt_ptr(addr + off);
    switch (size) {
    case 1:
    case -1:
        p[0] = (uint8_t)val;
        break;
    case 2:
    case -2: {
        uint16_t v = (uint16_t)val;
        memcpy(p, &v, 2);
        break;
    }
    case 8:
        memcpy(p, &val, 8);
        break;
    default: {
        int32_t v = (int32_t)val;
        memcpy(p, &v, 4);
        break;
    }
    }
}

void ns_rt_copy(int64_t dst, int64_t doff, int64_t src, int64_t size) {
    if (size <= 0) return;
    memcpy(krt_ptr(dst + doff), krt_ptr(src), (size_t)size);
}

int64_t ns_rt_clone(int64_t src, int64_t size) {
    int64_t dst = ns_rt_alloc(size);
    if (size > 0) memcpy(krt_ptr(dst), krt_ptr(src), (size_t)size);
    return dst;
}

static void krt_str_parts(int64_t str, uint32_t *bytes, int32_t *len) {
    if (str <= 0) {
        *bytes = 0;
        *len = 0;
        return;
    }
    *bytes = (uint32_t)ns_rt_load(str, 0, -4);
    *len = (int32_t)ns_rt_load(str, 4, 4);
}

/* ---- Scope reclamation ---- */
int64_t ns_rt_scope_enter(void) {
    uint64_t daif = hal_irq_save();
    uint32_t mark = (krt_used + 7u) & ~7u;
    if (krt_scope_depth < (int32_t)KRT_MAX_SCOPES) {
        krt_scope_marks[krt_scope_depth] = mark;
    }
    krt_scope_depth++;
    hal_irq_restore(daif);
    return (int64_t)mark;
}

void ns_rt_pin(int64_t addr, int64_t size) {
    if (addr <= 0 || size < 0 || (uint64_t)addr >= KRT_HEAP_CAP) return;
    uint64_t daif = hal_irq_save();
    if ((uint64_t)addr < krt_used) {
        uint64_t end = (uint64_t)addr + (uint64_t)size;
        krt_raise_floor(end > krt_used ? krt_used : (uint32_t)end);
    }
    hal_irq_restore(daif);
}

void ns_rt_pin_str(int64_t str) {
    if (str <= 0 || (uint64_t)str >= KRT_HEAP_CAP) return;
    uint64_t daif = hal_irq_save();
    if ((uint64_t)str < krt_used) {
        uint32_t bytes = 0;
        int32_t len = 0;
        krt_str_parts(str, &bytes, &len);
        uint64_t str_end = (uint64_t)str + 8u;
        krt_raise_floor(str_end > krt_used ? krt_used : (uint32_t)str_end);
        if (bytes > 0 && len > 0) {
            uint64_t end = (uint64_t)bytes + (uint64_t)(uint32_t)len;
            krt_raise_floor(end > krt_used ? krt_used : (uint32_t)end);
        }
    }
    hal_irq_restore(daif);
}

void ns_rt_pin_array(int64_t arr, int64_t stride) {
    if (arr <= 0 || (uint64_t)arr >= KRT_HEAP_CAP) return;
    uint64_t daif = hal_irq_save();
    if ((uint64_t)arr < krt_used) {
        uint32_t data = (uint32_t)ns_rt_load(arr, 0, -4);
        int32_t count = (int32_t)ns_rt_load(arr, 4, 4);
        if (stride < 0) stride = 0;
        uint64_t arr_end = (uint64_t)arr + 16u;
        krt_raise_floor(arr_end > krt_used ? krt_used : (uint32_t)arr_end);
        if (data > 0 && count > 0 && stride > 0) {
            uint64_t end = (uint64_t)data + (uint64_t)(uint32_t)count * (uint64_t)stride;
            krt_raise_floor(end > krt_used ? krt_used : (uint32_t)end);
        }
    }
    hal_irq_restore(daif);
}

void ns_rt_pin_all(void) {
    uint64_t daif = hal_irq_save();
    krt_raise_floor(krt_used);
    hal_irq_restore(daif);
}

void ns_rt_pin_ref(int64_t addr) {
    if (addr > 0 && (uint64_t)addr < KRT_HEAP_CAP) ns_rt_pin_all();
}

static void krt_pin_kind(int64_t value, int64_t kind, int64_t size) {
    switch (kind) {
    case 0: ns_rt_pin(value, size); break;
    case 1: ns_rt_pin_str(value); break;
    case 2: ns_rt_pin_array(value, size); break;
    case 4: ns_rt_pin_ref(value); break;
    default: ns_rt_pin_all(); break;
    }
}

static uint32_t krt_pin_top(int64_t value, int64_t kind, int64_t size) {
    if (kind == 3) return krt_used;
    if (value <= 0 || (uint64_t)value >= krt_used) return 0;
    uint32_t addr = (uint32_t)value;
    uint64_t top = addr;
    switch (kind) {
    case 0:
        top = (uint64_t)addr + (uint64_t)(size > 0 ? size : 0);
        break;
    case 1: {
        uint32_t bytes = 0;
        int32_t len = 0;
        krt_str_parts(value, &bytes, &len);
        top = (uint64_t)addr + 8u;
        if (bytes > 0 && len > 0 && (uint64_t)bytes + (uint64_t)(uint32_t)len > top) {
            top = (uint64_t)bytes + (uint64_t)(uint32_t)len;
        }
        break;
    }
    case 2: {
        uint32_t data = (uint32_t)ns_rt_load(value, 0, -4);
        int32_t count = (int32_t)ns_rt_load(value, 4, 4);
        top = (uint64_t)addr + 16u;
        if (data > 0 && count > 0 && size > 0) {
            uint64_t end = (uint64_t)data + (uint64_t)(uint32_t)count * (uint64_t)size;
            if (end > top) top = end;
        }
        break;
    }
    default:
        top = krt_used;
        break;
    }
    return top > krt_used ? krt_used : (uint32_t)top;
}

void ns_rt_pin_in(int64_t container, int64_t value, int64_t kind, int64_t size) {
    if (container <= 0 || (uint64_t)container >= KRT_HEAP_CAP) {
        krt_pin_kind(value, kind, size);
        return;
    }
    uint64_t daif = hal_irq_save();
    if ((uint64_t)container >= krt_used) {
        hal_irq_restore(daif);
        krt_pin_kind(value, kind, size);
        return;
    }
    uint32_t owner = (uint32_t)container;
    if (!krt_scope_poisoned && krt_scope_depth > 0 && krt_scope_depth <= (int32_t)KRT_MAX_SCOPES) {
        uint32_t mark = krt_scope_marks[krt_scope_depth - 1];
        uint32_t release = krt_owned_target(mark > krt_floor ? mark : krt_floor);
        if (owner >= mark && owner >= release) {
            hal_irq_restore(daif);
            return;
        }
    }
    uint32_t top = krt_pin_top(value, kind, size);
    if (owner < krt_floor) {
        krt_raise_floor(top);
    } else if (top > krt_floor) {
        krt_owned_add(owner, top);
    }
    hal_irq_restore(daif);
}

int64_t ns_rt_scope_leave(int64_t mark, int64_t value, int64_t size) {
    uint64_t daif = hal_irq_save();
    if (krt_scope_depth > 0) {
        krt_scope_depth--;
        if (krt_scope_depth < (int32_t)KRT_MAX_SCOPES &&
            (int64_t)krt_scope_marks[krt_scope_depth] != mark) {
            krt_scope_poisoned = 1;
        }
    } else {
        krt_scope_poisoned = 1;
    }
    int64_t result = value;
    if (mark <= 0 || (uint64_t)mark >= KRT_HEAP_CAP) {
        hal_irq_restore(daif);
        return result;
    }
    uint32_t target = (uint32_t)mark;
    if (target < krt_floor) target = krt_floor;
    target = krt_owned_target(target);
    if (target <= krt_used) {
        if (value < (int64_t)target || value >= (int64_t)krt_used) {
            krt_used = target;
            krt_owned_trim(target);
        } else if (size > 0 && value + size <= (int64_t)krt_used) {
            memmove(krt_mem + target, krt_mem + (uint32_t)value, (size_t)size);
            krt_used = target + (uint32_t)size;
            result = (int64_t)target;
            krt_owned_trim(target);
        } else if (size < 0 && value + 8 <= (int64_t)krt_used) {
            uint32_t bytes = 0;
            int32_t len = 0;
            krt_str_parts(value, &bytes, &len);
            if (len < 0) len = 0;
            uint32_t top = target + 8u;
            if (len > 0 && bytes >= target && (uint64_t)bytes + (uint64_t)(uint32_t)len <= (uint64_t)krt_used) {
                memmove(krt_mem + top, krt_mem + bytes, (size_t)len);
                bytes = top;
                top += (uint32_t)len;
            } else if (len > 0 && (uint64_t)bytes + (uint64_t)(uint32_t)len > (uint64_t)target) {
                hal_irq_restore(daif);
                return result;
            }
            ns_rt_store(target, 0, (int64_t)bytes, 4);
            ns_rt_store(target, 4, len, 4);
            krt_used = top;
            result = (int64_t)target;
            krt_owned_trim(target);
        }
    }
    hal_irq_restore(daif);
    return result;
}

/* ---- Arrays ---- */
int64_t ns_rt_array_new(int64_t count, int64_t stride) {
    if (count < 0) count = 0;
    if (stride < 0) stride = 0;
    int64_t payload = count * stride;
    int64_t arr = ns_rt_alloc(16 + payload);
    uint32_t data = (uint32_t)(arr + 16);
    ns_rt_store(arr, 0, (int64_t)data, 4);
    ns_rt_store(arr, 4, count, 4);
    ns_rt_store(arr, 8, count, 4);
    return arr;
}

void ns_rt_array_store(int64_t arr, int64_t idx, int64_t val, int64_t stride) {
    int32_t len = (int32_t)ns_rt_load(arr, 4, 4);
    if (idx < 0 || idx >= (int64_t)len) krt_panic("array store oob", idx);
    uint32_t data = (uint32_t)ns_rt_load(arr, 0, -4);
    if (stride <= 8) {
        ns_rt_store((int64_t)data, idx * stride, val, stride);
    } else {
        memcpy(krt_ptr((int64_t)data + idx * stride), krt_ptr(val), (size_t)stride);
    }
}

int64_t ns_rt_array_slot(int64_t arr, int64_t idx, int64_t stride) {
    int32_t len = (int32_t)ns_rt_load(arr, 4, 4);
    if (idx < 0 || idx >= (int64_t)len) krt_panic("array slot oob", idx);
    if (stride < 0) stride = -stride;
    if (stride <= 0) stride = 1;
    uint32_t data = (uint32_t)ns_rt_load(arr, 0, -4);
    return (int64_t)data + idx * stride;
}

int64_t ns_rt_array_index(int64_t arr, int64_t idx, int64_t stride) {
    int32_t len = (int32_t)ns_rt_load(arr, 4, 4);
    if (idx < 0 || idx >= (int64_t)len) krt_panic("array index oob", idx);
    uint32_t data = (uint32_t)ns_rt_load(arr, 0, -4);
    int64_t step = stride;
    int64_t load_size = stride;
    if (stride == -1) {
        step = 1;
        load_size = -1;
    } else if (stride == -2) {
        step = 2;
        load_size = -2;
    } else if (stride == -4) {
        step = 4;
        load_size = -4;
    } else if (stride <= 0) {
        step = 1;
        load_size = 1;
    }
    int64_t at = (int64_t)data + idx * step;
    if (step > 8) return at;
    return ns_rt_load(at, 0, load_size);
}

int64_t ns_rt_array_ptr(int64_t arr) {
    if (arr <= 0) return 0;
    uint32_t data = (uint32_t)ns_rt_load(arr, 0, -4);
    return (int64_t)(uintptr_t)krt_ptr((int64_t)data);
}

int64_t ns_rt_native_ptr(int64_t addr) {
    if (addr == 0) return 0;
    return (int64_t)(uintptr_t)krt_ptr(addr);
}

/* ---- Globals ---- */
int64_t ns_rt_gget(int64_t idx) {
    if (idx < 0 || (uint64_t)idx >= KRT_MAX_GLOBALS) return 0;
    uint64_t daif = hal_irq_save();
    int64_t v = krt_globals[idx];
    hal_irq_restore(daif);
    return v;
}

void ns_rt_gset(int64_t idx, int64_t val) {
    if (idx < 0 || (uint64_t)idx >= KRT_MAX_GLOBALS) krt_panic("global oob", idx);
    uint64_t daif = hal_irq_save();
    krt_globals[idx] = val;
    hal_irq_restore(daif);
}

/* ---- Strings ---- */
int64_t ns_rt_from_bytes(const char *s, int32_t len) {
    if (!s) { s = ""; len = 0; }
    if (len < 0) len = (int32_t)strlen(s);
    int64_t desc = ns_rt_alloc(8 + (int64_t)len);
    uint32_t bytes = (uint32_t)(desc + 8);
    ns_rt_store(desc, 0, (int64_t)bytes, 4);
    ns_rt_store(desc, 4, len, 4);
    if (len > 0) memcpy(krt_ptr((int64_t)bytes), s, (size_t)len);
    return desc;
}

int64_t ns_rt_intern(int64_t id) {
    if (id < 0 || id >= krt_nstr || !krt_strtab || id >= (int64_t)KRT_MAX_STRINGS) return 0;
    if (krt_strcache[id] != 0) return krt_strcache[id];
    const char *s = krt_strtab[id] ? krt_strtab[id] : "";
    int32_t len = krt_strlens ? krt_strlens[id] : (int32_t)strlen(s);
    int64_t desc = ns_rt_from_bytes(s, len);
    krt_strcache[id] = desc;
    uint64_t daif = hal_irq_save();
    if (krt_used > krt_floor) krt_floor = krt_used;
    hal_irq_restore(daif);
    return desc;
}

void ns_rt_set_strtab(const char **tab, const int32_t *lens, int n) {
    krt_strtab = tab;
    krt_strlens = lens;
    krt_nstr = n;
    for (int i = 0; i < n && i < (int)KRT_MAX_STRINGS; i++) {
        ns_rt_intern(i);
    }
}

int64_t ns_rt_print(int64_t str) {
    if (str <= 0) {
        krt_putc('\n');
        return 0;
    }
    uint32_t bytes = 0;
    int32_t len = 0;
    krt_str_parts(str, &bytes, &len);
    if (len > 0) {
        const uint8_t *p = krt_ptr((int64_t)bytes);
        for (int32_t i = 0; i < len; i++) krt_putc((char)p[i]);
    }
    return 0;
}

void ns_rt_assert_fail(int64_t loc) {
    krt_puts("\nassertion failed");
    if (loc >= 0 && loc < krt_nstr && krt_strtab && krt_strtab[loc]) {
        krt_puts(" at ");
        krt_puts(krt_strtab[loc]);
    }
    krt_putc('\n');
    hal_exit_status(1);
}

int64_t ns_rt_strcat(int64_t a, int64_t b) {
    uint32_t ab = 0, bb = 0;
    int32_t al = 0, bl = 0;
    krt_str_parts(a, &ab, &al);
    krt_str_parts(b, &bb, &bl);
    int64_t desc = ns_rt_alloc(8 + (int64_t)al + (int64_t)bl);
    uint32_t bytes = (uint32_t)(desc + 8);
    ns_rt_store(desc, 0, (int64_t)bytes, 4);
    ns_rt_store(desc, 4, (int64_t)al + (int64_t)bl, 4);
    if (al > 0) memcpy(krt_ptr((int64_t)bytes), krt_ptr((int64_t)ab), (size_t)al);
    if (bl > 0) memcpy(krt_ptr((int64_t)bytes + (int64_t)al), krt_ptr((int64_t)bb), (size_t)bl);
    return desc;
}

int64_t ns_rt_strcmp(int64_t a, int64_t b) {
    uint32_t ab = 0, bb = 0;
    int32_t al = 0, bl = 0;
    krt_str_parts(a, &ab, &al);
    krt_str_parts(b, &bb, &bl);
    int32_t n = al < bl ? al : bl;
    int c = 0;
    if (n > 0) c = memcmp(krt_ptr((int64_t)ab), krt_ptr((int64_t)bb), (size_t)n);
    if (c == 0) c = al - bl;
    if (c < 0) return -1;
    if (c > 0) return 1;
    return 0;
}

int64_t ns_rt_substr(int64_t str, int64_t start, int64_t len) {
    uint32_t bytes = 0;
    int32_t slen = 0;
    krt_str_parts(str, &bytes, &slen);
    if (start < 0) start = 0;
    if (start > slen) start = slen;
    if (len < 0) len = 0;
    if (start + len > slen) len = slen - start;
    if (len == 0) return ns_rt_from_bytes("", 0);
    return ns_rt_from_bytes((const char *)krt_ptr((int64_t)bytes + start), (int32_t)len);
}

int64_t ns_rt_unescape(int64_t str) {
    return str;
}

int64_t ns_rt_utf8_len(int64_t str) {
    uint32_t bytes = 0;
    int32_t len = 0;
    krt_str_parts(str, &bytes, &len);
    const uint8_t *s = len > 0 ? krt_ptr((int64_t)bytes) : (const uint8_t *)"";
    int32_t count = 0;
    for (int32_t i = 0; i < len; i++) {
        if ((s[i] & 0xC0u) != 0x80u) count++;
    }
    return count;
}

int64_t ns_rt_itos(int64_t v) {
    char buf[24];
    int neg = 0;
    uint64_t u;
    if (v < 0) {
        neg = 1;
        u = (uint64_t)(-(v + 1)) + 1ULL;
    } else {
        u = (uint64_t)v;
    }
    int pos = 23;
    buf[pos] = '\0';
    if (u == 0) {
        buf[--pos] = '0';
    } else {
        while (u > 0) {
            buf[--pos] = (char)('0' + (u % 10ULL));
            u /= 10ULL;
        }
    }
    if (neg) buf[--pos] = '-';
    return ns_rt_from_bytes(buf + pos, 23 - pos);
}

int64_t ns_rt_utos(int64_t v) {
    char buf[24];
    uint64_t u = (uint64_t)v;
    int pos = 23;
    buf[pos] = '\0';
    if (u == 0) {
        buf[--pos] = '0';
    } else {
        while (u > 0) {
            buf[--pos] = (char)('0' + (u % 10ULL));
            u /= 10ULL;
        }
    }
    return ns_rt_from_bytes(buf + pos, 23 - pos);
}

int64_t ns_rt_btos(int64_t v) {
    return v ? ns_rt_from_bytes("true", 4) : ns_rt_from_bytes("false", 5);
}

int64_t ns_rt_ftos(int64_t bits) {
    (void)bits;
    return ns_rt_from_bytes("0.0", 3);
}

int64_t ns_rt_fmtf(int64_t bits) {
    return ns_rt_ftos(bits);
}

int64_t ns_rt_stof(int64_t str) {
    (void)str;
    return 0;
}

int64_t ns_rt_to_cstr(int64_t str) {
    uint32_t bytes = 0;
    int32_t len = 0;
    krt_str_parts(str, &bytes, &len);
    int64_t buf = ns_rt_alloc((int64_t)len + 1);
    uint8_t *p = krt_ptr(buf);
    if (len > 0) memcpy(p, krt_ptr((int64_t)bytes), (size_t)len);
    p[len] = 0;
    return (int64_t)(uintptr_t)p;
}

void ns_rt_free_cstr(int64_t ptr) {
    (void)ptr;
}

int64_t ns_rt_from_cstr(int64_t ptr) {
    if (ptr == 0) return ns_rt_from_bytes("", 0);
    const char *s = (const char *)(uintptr_t)ptr;
    return ns_rt_from_bytes(s, (int32_t)strlen(s));
}

/* ---- Hash maps / sets (open-addressed, mirrors ns_native_rt.c layout) ---- */
static uint64_t krt_hash_key(int64_t key, int32_t flags) {
    uint64_t h = 14695981039346656037ULL;
    if (flags & 2) {
        uint32_t bytes = 0;
        int32_t len = 0;
        krt_str_parts(key, &bytes, &len);
        const uint8_t *p = len > 0 ? krt_ptr((int64_t)bytes) : (const uint8_t *)"";
        for (int32_t i = 0; i < len; i++) {
            h ^= p[i];
            h *= 1099511628211ULL;
        }
        return h;
    }
    uint64_t x = (uint64_t)key;
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    return x;
}

static int krt_key_eq(int64_t a, int64_t b, int32_t flags) {
    if (flags & 2) return ns_rt_strcmp(a, b) == 0;
    return a == b;
}

int64_t ns_rt_map_new(int64_t cap, int64_t flags) {
    if (cap < 8) cap = 8;
    int64_t map = ns_rt_alloc(20);
    int64_t slots = ns_rt_alloc(cap * 24);
    ns_rt_store(map, 0, slots, 4);
    ns_rt_store(map, 4, 0, 4);
    ns_rt_store(map, 8, cap, 4);
    ns_rt_store(map, 12, flags, 4);
    ns_rt_store(map, 16, 0, 4);
    return map;
}

static int64_t krt_map_find(int64_t map, int64_t key, int32_t *out_cap, int64_t *out_slots, int32_t *out_flags) {
    uint32_t slots = (uint32_t)ns_rt_load(map, 0, -4);
    int32_t cap = (int32_t)ns_rt_load(map, 8, 4);
    int32_t flags = (int32_t)ns_rt_load(map, 12, 4);
    *out_cap = cap;
    *out_slots = (int64_t)slots;
    *out_flags = flags;
    if (cap <= 0) return -1;
    uint64_t start = krt_hash_key(key, flags) % (uint64_t)cap;
    for (int32_t i = 0; i < cap; i++) {
        int32_t idx = (int32_t)((start + (uint64_t)i) % (uint64_t)cap);
        int64_t off = (int64_t)slots + (int64_t)idx * 24;
        int32_t state = (int32_t)ns_rt_load(off, 0, 4);
        if (state == 0) return -1;
        if (state == 1 && krt_key_eq(ns_rt_load(off, 8, 8), key, flags)) return idx;
    }
    return -1;
}

int64_t ns_rt_map_get(int64_t map, int64_t key) {
    int32_t cap = 0, flags = 0;
    int64_t slots = 0;
    int64_t idx = krt_map_find(map, key, &cap, &slots, &flags);
    if (idx < 0) krt_panic("map key missing", key);
    return ns_rt_load(slots + idx * 24, 16, 8);
}

void ns_rt_map_set(int64_t map, int64_t key, int64_t val) {
    int32_t cap = (int32_t)ns_rt_load(map, 8, 4);
    uint32_t slots = (uint32_t)ns_rt_load(map, 0, -4);
    int32_t flags = (int32_t)ns_rt_load(map, 12, 4);
    if (cap <= 0) krt_panic("map uninitialized", 0);
    uint64_t start = krt_hash_key(key, flags) % (uint64_t)cap;
    int32_t first_tomb = -1;
    for (int32_t i = 0; i < cap; i++) {
        int32_t idx = (int32_t)((start + (uint64_t)i) % (uint64_t)cap);
        int64_t off = (int64_t)slots + (int64_t)idx * 24;
        int32_t state = (int32_t)ns_rt_load(off, 0, 4);
        if (state == 1 && krt_key_eq(ns_rt_load(off, 8, 8), key, flags)) {
            ns_rt_store(off, 16, val, 8);
            return;
        }
        if (state == 2 && first_tomb < 0) first_tomb = idx;
        if (state == 0) {
            int32_t dst = first_tomb >= 0 ? first_tomb : idx;
            int64_t doff = (int64_t)slots + (int64_t)dst * 24;
            ns_rt_store(doff, 0, 1, 4);
            ns_rt_store(doff, 8, key, 8);
            ns_rt_store(doff, 16, val, 8);
            int32_t len = (int32_t)ns_rt_load(map, 4, 4);
            ns_rt_store(map, 4, len + 1, 4);
            return;
        }
    }
    if (first_tomb >= 0) {
        int64_t doff = (int64_t)slots + (int64_t)first_tomb * 24;
        ns_rt_store(doff, 0, 1, 4);
        ns_rt_store(doff, 8, key, 8);
        ns_rt_store(doff, 16, val, 8);
        int32_t len = (int32_t)ns_rt_load(map, 4, 4);
        ns_rt_store(map, 4, len + 1, 4);
        return;
    }
    krt_panic("map full", cap);
}

int64_t ns_rt_map_has(int64_t map, int64_t key) {
    int32_t cap = 0, flags = 0;
    int64_t slots = 0;
    return krt_map_find(map, key, &cap, &slots, &flags) >= 0 ? 1 : 0;
}

int64_t ns_rt_map_insert(int64_t map, int64_t key) {
    if (ns_rt_map_has(map, key)) return 0;
    ns_rt_map_set(map, key, 1);
    return 1;
}

int64_t ns_rt_map_remove(int64_t map, int64_t key) {
    int32_t cap = 0, flags = 0;
    int64_t slots = 0;
    int64_t idx = krt_map_find(map, key, &cap, &slots, &flags);
    if (idx < 0) return 0;
    ns_rt_store(slots + idx * 24, 0, 2, 4);
    int32_t len = (int32_t)ns_rt_load(map, 4, 4);
    ns_rt_store(map, 4, len - 1, 4);
    return 1;
}

int64_t ns_rt_map_slot_live(int64_t map, int64_t idx) {
    int32_t cap = (int32_t)ns_rt_load(map, 8, 4);
    uint32_t slots = (uint32_t)ns_rt_load(map, 0, -4);
    if (idx < 0 || idx >= cap) return 0;
    return ns_rt_load((int64_t)slots + idx * 24, 0, 4) == 1 ? 1 : 0;
}

int64_t ns_rt_map_slot_key(int64_t map, int64_t idx) {
    uint32_t slots = (uint32_t)ns_rt_load(map, 0, -4);
    return ns_rt_load((int64_t)slots + idx * 24, 8, 8);
}

/* ---- Unions ---- */
int64_t ns_rt_union_new(int64_t tag, int64_t payload) {
    int64_t u = ns_rt_alloc(16);
    ns_rt_store(u, 0, tag, 4);
    ns_rt_store(u, 8, payload, 8);
    return u;
}

int64_t ns_rt_union_as(int64_t u, int64_t want_tag) {
    int32_t tag = (int32_t)ns_rt_load(u, 0, 4);
    if (tag != (int32_t)want_tag) krt_panic("union tag mismatch", tag);
    return ns_rt_load(u, 8, 8);
}

/* ---- Two-tier runtime compatibility wrappers ---- */
int64_t ns_rt_alloc_persist(int64_t size) {
    int64_t addr = ns_rt_alloc(size);
    ns_rt_pin(addr, size);
    return addr;
}

int64_t ns_rt_clone_persist(int64_t src, int64_t size) {
    int64_t dst = ns_rt_clone(src, size);
    ns_rt_pin(dst, size);
    return dst;
}

int64_t ns_rt_array_new_persist(int64_t count, int64_t stride) {
    int64_t arr = ns_rt_array_new(count, stride);
    ns_rt_pin_array(arr, stride);
    return arr;
}

int64_t ns_rt_map_new_persist(int64_t cap, int64_t flags) {
    int64_t map = ns_rt_map_new(cap, flags);
    ns_rt_pin_all();
    return map;
}

int64_t ns_rt_union_new_persist(int64_t tag, int64_t payload) {
    int64_t u = ns_rt_union_new(tag, payload);
    ns_rt_pin_all();
    return u;
}

int64_t ns_rt_from_bytes_persist(const char *s, int32_t len) {
    int64_t str = ns_rt_from_bytes(s, len);
    ns_rt_pin_str(str);
    return str;
}

int64_t ns_rt_promote_str(int64_t str) {
    ns_rt_pin_str(str);
    return str;
}

int64_t ns_rt_promote_str_in(int64_t container, int64_t str) {
    ns_rt_pin_in(container, str, 1, 0);
    return str;
}

int64_t ns_rt_promote_block(int64_t addr, int64_t size) {
    ns_rt_pin(addr, size);
    return addr;
}
