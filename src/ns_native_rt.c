#include "ns_fp4.h"
#include "ns_native_rt.h"
#include "ns_file.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>
#include <time.h>
#if defined(__APPLE__) || defined(__linux__)
#include <execinfo.h>
#endif

#ifdef _WIN32
#include <windows.h>
#include <wchar.h>
#ifdef _MSC_VER
#include <intrin.h>
#define ns_rt_tls __declspec(thread)
#else
#define ns_rt_tls __thread
#endif
#else
#define ns_rt_tls __thread
#include <errno.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif
#endif

#if defined(__APPLE__)
#include <limits.h>
#include <mach-o/dyld.h>

// A double-clicked app bundle starts with no useful working directory, so every
// relative path in the program would read nothing. The build packages the
// project's declared assets into Contents/Resources under the names they have
// in the project, so entering that directory before the program runs makes the
// same relative path read the same file it does from an interpreted run.
//
// Only an executable inside a bundle moves: a plain command-line program keeps
// the directory it was started from, which is the one its arguments name.
static void ns_rt_enter_bundle_resources(void) {
    static const char macos_suffix[] = "/Contents/MacOS";
    static const char resources[] = "/Contents/Resources";
    char executable[PATH_MAX];
    uint32_t size = (uint32_t)sizeof(executable);
    if (_NSGetExecutablePath(executable, &size) != 0) return;

    char bundle[PATH_MAX];
    if (!realpath(executable, bundle)) return;
    char *name = strrchr(bundle, '/');
    if (!name) return;
    *name = '\0';

    size_t length = strlen(bundle);
    size_t suffix_length = sizeof(macos_suffix) - 1;
    if (length < suffix_length || strcmp(bundle + length - suffix_length, macos_suffix) != 0) return;
    if (length - suffix_length + sizeof(resources) > sizeof(bundle)) return;
    memcpy(bundle + length - suffix_length, resources, sizeof(resources));
    if (chdir(bundle) != 0) {
        fprintf(stderr, "ns_rt: could not enter %s\n", bundle);
    }
}
#endif

#if defined(__linux__)
// A cross-built app writes `.ns-resources` beside the executable after copying
// the project's assets there. Entering that directory makes `res/house.vox`
// resolve the same way it does from an interpreted run at the project root.
static void ns_rt_enter_packaged_directory(void) {
    char executable[4096];
    ssize_t n = readlink("/proc/self/exe", executable, sizeof(executable) - 1);
    if (n <= 0) return;
    executable[n] = '\0';
    char *slash = strrchr(executable, '/');
    if (!slash || slash == executable) return;
    *slash = '\0';
    char marker[4096];
    int wrote = snprintf(marker, sizeof(marker), "%s/.ns-resources", executable);
    if (wrote < 0 || wrote >= (int)sizeof(marker)) return;
    if (access(marker, F_OK) != 0) return;
    if (chdir(executable) != 0) {
        fprintf(stderr, "ns_rt: could not enter %s\n", executable);
    }
}
#endif

// Addresses are 32-bit offsets into a single 4 GiB reserved virtual space so
// host pointers returned by ns_rt_ptr / array slots never move. The space is
// carved into 64 KiB-aligned slabs across two tiers (zero GC, zero RC):
//   - Tier 1 (SCRATCH): per-thread lock-free bump arenas, rewound on scope exit.
//   - Tier 2 (PERSIST): a separate persistent heap for escaping values/literals.
#define NS_RT_HEAP_RESERVE ((size_t)4 * 1024 * 1024 * 1024)
#define NS_RT_GRANULE_SHIFT 16
#define NS_RT_GRANULE (1u << NS_RT_GRANULE_SHIFT)
#define NS_RT_GRANULES (1u << (32 - NS_RT_GRANULE_SHIFT))
#define NS_RT_VA_LIMIT 0xffff0000u

#define NS_RT_SLAB_PERSIST 0u
#define NS_RT_SLAB_SCRATCH 1u
#define NS_RT_SLAB_FREE 2u

#define NS_RT_SCRATCH_MIN_SLAB (64u * 1024u)
#define NS_RT_SCRATCH_MAX_SLAB (4u * 1024u * 1024u)
#define NS_RT_PERSIST_MIN_SLAB (256u * 1024u)
#define NS_RT_PERSIST_MAX_SLAB (4u * 1024u * 1024u)

#define NS_RT_HOLD_MAX 256
#define NS_RT_SCOPE_DEPTH_MAX 4096

#define NS_RT_HEAP_MIN_RESERVE ((size_t)1 * 1024 * 1024)
#define NS_RT_HEAP_MAX_RESERVE ((size_t)2 * 1024 * 1024 * 1024)
#define NS_RT_HEAP_DEFAULT_RESERVE ((size_t)256 * 1024 * 1024)

// The base and committed VA upper bound of the default heap are visible to
// compiled code and legacy callers (see ns_native_rt.h). The base never moves
// once reserved, and ns_rt_cap only grows monotonically.
uint8_t *ns_rt_mem = NULL;
uint32_t ns_rt_cap = 0;
static size_t ns_rt_page = 0;

typedef struct ns_rt_pos {
    uint32_t order;
    uint32_t offset;
} ns_rt_pos;

static inline int ns_rt_pos_lt(ns_rt_pos a, ns_rt_pos b) {
    return a.order < b.order || (a.order == b.order && a.offset < b.offset);
}

static inline int ns_rt_pos_gt(ns_rt_pos a, ns_rt_pos b) {
    return a.order > b.order || (a.order == b.order && a.offset > b.offset);
}

static inline uint64_t ns_rt_pos_pack(ns_rt_pos p) {
    return ((uint64_t)p.order << 32) | (uint64_t)p.offset;
}

static inline ns_rt_pos ns_rt_pos_unpack(uint64_t v) {
    return (ns_rt_pos){ .order = (uint32_t)(v >> 32), .offset = (uint32_t)v };
}

typedef struct ns_rt_owned {
    ns_rt_pos owner;
    ns_rt_pos top;
} ns_rt_owned;

struct ns_rt_arena;

typedef struct ns_rt_slab {
    uint32_t base;
    uint32_t cap;
    uint32_t used;
    uint32_t high;
    uint32_t floor;
    uint32_t order;
    uint8_t kind;
    struct ns_rt_arena *owner;
    struct ns_rt_slab *prev;
    struct ns_rt_slab *free_next;
    struct ns_rt_slab *all_next;
} ns_rt_slab;

typedef struct ns_rt_arena {
    struct ns_rt_heap *heap;
    uint32_t epoch;
    int32_t refs;
    ns_rt_slab *top;
    uint32_t next_order;
    uint32_t next_slab_size;
    ns_rt_pos scopes[NS_RT_SCOPE_DEPTH_MAX];
    int32_t scope_depth;
    int scope_poisoned;
    ns_rt_owned *owned_pins;
    int32_t owned_n;
    int32_t owned_cap;
    ns_rt_pos holds[NS_RT_HOLD_MAX];
    int32_t hold_n;
    _Atomic int32_t hold_count;
    _Atomic uint64_t top_hold;
} ns_rt_arena;

struct ns_rt_heap {
    uint8_t *mem;
    _Atomic uint32_t cap;
    uint32_t va_used;
    uint32_t va_limit;
    size_t reserve_bytes;
    uint32_t ngranules;
    _Atomic uint32_t epoch;
    // Granule tables indexed by `addr >> 16`. `granule_kind` is updated with
    // release semantics so ns_rt_is_persist(addr) is lock-free O(1).
    _Atomic uint8_t *granule_kind;
    ns_rt_slab **slab_map;
    ns_rt_slab *persist_slab;
    uint32_t persist_next_size;
    ns_rt_slab *free_slabs;
    ns_rt_slab *all_slabs;
    ns_rt_arena *main_arena;
    int32_t refs;
    int is_default;
};

static _Atomic uint8_t ns_rt_default_granule_kind[NS_RT_GRANULES];
static ns_rt_slab *ns_rt_default_slab_map[NS_RT_GRANULES];
static ns_rt_heap ns_rt_default_heap = {
    .mem = NULL,
    .cap = 0,
    .va_used = 0,
    .va_limit = NS_RT_VA_LIMIT,
    .reserve_bytes = NS_RT_HEAP_RESERVE,
    .ngranules = NS_RT_GRANULES,
    .epoch = 1,
    .granule_kind = ns_rt_default_granule_kind,
    .slab_map = ns_rt_default_slab_map,
    .persist_slab = NULL,
    .persist_next_size = NS_RT_PERSIST_MIN_SLAB,
    .free_slabs = NULL,
    .all_slabs = NULL,
    .main_arena = NULL,
    .refs = 1,
    .is_default = 1,
};

static ns_rt_tls ns_rt_heap *ns_rt_tls_heap = NULL;
static ns_rt_tls ns_rt_arena *ns_rt_tls_arena = NULL;

// Most programs only ever use the default heap. After the first private
// heap entry, all threads consult TLS, including nested scope callbacks.
static atomic_int ns_rt_private_heaps;

static inline ns_rt_heap *ns_rt_heap_current(void) {
    return ns_rt_tls_heap ? ns_rt_tls_heap : &ns_rt_default_heap;
}

static inline void ns_rt_heap_sync_default(ns_rt_heap *h) {
    if (h->is_default) {
        ns_rt_mem = h->mem;
        ns_rt_cap = h->cap;
    }
}

#ifdef _WIN32
static CRITICAL_SECTION ns_rt_heap_mu;
static INIT_ONCE ns_rt_heap_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK ns_rt_heap_once_init(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    InitializeCriticalSection(&ns_rt_heap_mu);
    return TRUE;
}
static void ns_rt_heap_lock(void) {
    InitOnceExecuteOnce(&ns_rt_heap_once, ns_rt_heap_once_init, NULL, NULL);
    EnterCriticalSection(&ns_rt_heap_mu);
}
static void ns_rt_heap_unlock(void) { LeaveCriticalSection(&ns_rt_heap_mu); }
#else
static pthread_mutex_t ns_rt_heap_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_key_t ns_rt_arena_key;
static int ns_rt_arena_key_ready = 0;
static void ns_rt_heap_lock(void) { pthread_mutex_lock(&ns_rt_heap_mu); }
static void ns_rt_heap_unlock(void) { pthread_mutex_unlock(&ns_rt_heap_mu); }
#endif

static void ns_rt_arena_release_thread(ns_rt_arena *a);
#ifndef _WIN32
static void ns_rt_arena_tls_dtor(void *ptr) {
    if (ptr) ns_rt_arena_release_thread((ns_rt_arena *)ptr);
}
#endif

static inline int ns_rt_is_persist_h(ns_rt_heap *h, int64_t addr) {
    if (addr <= 0 || (uint64_t)addr >= (uint64_t)h->cap) return 0;
    uint32_t g = (uint32_t)addr >> NS_RT_GRANULE_SHIFT;
    if (g >= h->ngranules) return 0;
    return atomic_load_explicit(&h->granule_kind[g], memory_order_acquire) == NS_RT_SLAB_PERSIST;
}

static inline ns_rt_slab *ns_rt_slab_of_h(ns_rt_heap *h, uint32_t addr) {
    if (addr >= h->cap) return NULL;
    uint32_t g = addr >> NS_RT_GRANULE_SHIFT;
    if (g >= h->ngranules) return NULL;
    return h->slab_map[g];
}

// Thread-local owned pins: a value stored into a container that sits in an
// outer scope of the same thread's scratch arena only has to live as long as
// that container. Ordered by owner with ascending tops.
static void ns_rt_arena_owned_add(ns_rt_arena *a, ns_rt_pos owner, ns_rt_pos top) {
    if (!ns_rt_pos_gt(top, owner)) return;
    int32_t lo = 0, hi = a->owned_n;
    while (lo < hi) {
        int32_t mid = (lo + hi) / 2;
        if (ns_rt_pos_lt(a->owned_pins[mid].owner, owner)) lo = mid + 1;
        else hi = mid;
    }
    if (lo > 0 && !ns_rt_pos_lt(a->owned_pins[lo - 1].top, top)) return;
    if (lo < a->owned_n && a->owned_pins[lo].owner.order == owner.order &&
        a->owned_pins[lo].owner.offset == owner.offset &&
        !ns_rt_pos_lt(a->owned_pins[lo].top, top)) return;
    int32_t end = lo;
    while (end < a->owned_n && !ns_rt_pos_gt(a->owned_pins[end].top, top)) end++;
    if (end == lo) {
        if (a->owned_n == a->owned_cap) {
            int32_t cap = a->owned_cap ? a->owned_cap * 2 : 64;
            ns_rt_owned *pins = (ns_rt_owned *)realloc(a->owned_pins, (size_t)cap * sizeof(*pins));
            if (!pins) abort();
            a->owned_pins = pins;
            a->owned_cap = cap;
        }
        memmove(a->owned_pins + lo + 1, a->owned_pins + lo,
                (size_t)(a->owned_n - lo) * sizeof(*a->owned_pins));
        a->owned_n++;
    } else if (end > lo + 1) {
        memmove(a->owned_pins + lo + 1, a->owned_pins + end,
                (size_t)(a->owned_n - end) * sizeof(*a->owned_pins));
        a->owned_n -= end - lo - 1;
    }
    a->owned_pins[lo].owner = owner;
    a->owned_pins[lo].top = top;
}

static ns_rt_pos ns_rt_arena_owned_target(ns_rt_arena *a, ns_rt_pos target) {
    // Both owners and tops are ordered. Inner calls usually rewind no
    // farther than the last pin. Older pins cannot raise that target.
    if (a->owned_n == 0) return target;
    const ns_rt_owned *last = &a->owned_pins[a->owned_n - 1];
    if (!ns_rt_pos_gt(last->top, target)) return target;
    if (ns_rt_pos_lt(last->owner, target)) return last->top;
    int32_t i = 0;
    while (i < a->owned_n && ns_rt_pos_lt(a->owned_pins[i].owner, target)) {
        if (ns_rt_pos_gt(a->owned_pins[i].top, target)) target = a->owned_pins[i].top;
        i++;
    }
    return target;
}

static void ns_rt_arena_owned_trim(ns_rt_arena *a, ns_rt_pos top) {
    while (a->owned_n > 0 && !ns_rt_pos_lt(a->owned_pins[a->owned_n - 1].owner, top)) {
        a->owned_n--;
    }
}

static ns_rt_pos ns_rt_arena_effective_target(ns_rt_arena *a, ns_rt_pos target, ns_rt_slab **slab) {
    if (atomic_load_explicit(&a->hold_count, memory_order_acquire) > 0) {
        ns_rt_pos h = ns_rt_pos_unpack(atomic_load_explicit(&a->top_hold, memory_order_acquire));
        if (ns_rt_pos_gt(h, target)) target = h;
    }
    // An already published container can sit above the scope mark. Its
    // later inserts must survive too, even if they are in a newer slab.
    // Include pinned floors before following the chain of owned values.
    ns_rt_slab *s = a->top;
    while (s && s->order > target.order && s->floor == s->base) s = s->prev;
    if (s && (s->order > target.order || s->floor > target.offset)) {
        target = (ns_rt_pos){ .order = s->order, .offset = s->floor };
    }
    target = ns_rt_arena_owned_target(a, target);
    if (slab) {
        if (s && s->order < target.order) {
            s = a->top;
            while (s && s->order > target.order) s = s->prev;
        }
        *slab = s;
    }
    return target;
}

// Fixed slots never move while other threads access them. Keep the
// growable tail under the heap lock.
#define NS_RT_GLOBAL_SLOTS 512
static _Atomic int64_t ns_rt_global_slots[NS_RT_GLOBAL_SLOTS];
static int64_t *ns_rt_globals = NULL;
static size_t ns_rt_global_capacity = 0;

static const char **ns_rt_strtab = NULL;
static const int32_t *ns_rt_strlens = NULL;
static int ns_rt_nstr = 0;
static int64_t *ns_rt_strcache = NULL;

#define NS_RT_CB_MAX 128
static struct {
    int64_t code;
    int64_t env;
} ns_rt_cb_slot[NS_RT_CB_MAX];

static ns_rt_print_hook_fn ns_rt_print_hook = NULL;
static void *ns_rt_print_hook_user = NULL;

void ns_rt_set_print_hook(ns_rt_print_hook_fn hook, void *user) {
    ns_rt_print_hook = hook;
    ns_rt_print_hook_user = user;
}

static size_t ns_rt_page_size(void) {
    if (ns_rt_page) return ns_rt_page;
#ifdef _WIN32
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    ns_rt_page = info.dwPageSize ? (size_t)info.dwPageSize : 4096;
#else
    long page = sysconf(_SC_PAGESIZE);
    ns_rt_page = page > 0 ? (size_t)page : 4096;
#endif
    return ns_rt_page;
}

static uint32_t ns_rt_align_page(uint32_t n) {
    size_t page = ns_rt_page_size();
    size_t aligned = ((size_t)n + page - 1) & ~(page - 1);
    if (aligned > (size_t)0xffffffffu) return 0xffffffffu;
    return (uint32_t)aligned;
}

static void ns_rt_commit_h(ns_rt_heap *h, uint32_t from, uint32_t to) {
    if (to <= from) return;
#ifdef _WIN32
    if (!VirtualAlloc(h->mem + from, (SIZE_T)(to - from), MEM_COMMIT, PAGE_READWRITE)) {
        fprintf(stderr, "ns_rt: out of memory\n");
        abort();
    }
#else
    if (mprotect(h->mem + from, (size_t)(to - from), PROT_READ | PROT_WRITE) != 0) {
        fprintf(stderr, "ns_rt: out of memory\n");
        abort();
    }
#endif
    // Only never-committed pages arrive here, and both systems hand those out
    // zero-filled on first touch. Clearing them would make the whole doubled
    // capacity resident at once, even the part the program has not reached.
}

// Heap lock held.
static void ns_rt_slab_set_granules(ns_rt_heap *h, ns_rt_slab *s, uint8_t kind) {
    uint32_t first = s->base >> NS_RT_GRANULE_SHIFT;
    uint32_t last = (s->cap - 1u) >> NS_RT_GRANULE_SHIFT;
    for (uint32_t g = first; g <= last && g < h->ngranules; ++g) {
        h->slab_map[g] = s;
        atomic_store_explicit(&h->granule_kind[g], kind, memory_order_release);
    }
}

// Heap lock held.
static void ns_rt_init_locked(ns_rt_heap *h) {
    if (!h->mem) {
#ifdef _WIN32
        h->mem = (uint8_t *)VirtualAlloc(NULL, h->reserve_bytes, MEM_RESERVE, PAGE_NOACCESS);
        if (!h->mem) {
            fprintf(stderr, "ns_rt: out of memory\n");
            abort();
        }
#else
        void *mem = mmap(NULL, h->reserve_bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mem == MAP_FAILED) {
            fprintf(stderr, "ns_rt: out of memory\n");
            abort();
        }
        h->mem = (uint8_t *)mem;
#endif
        h->cap = 0;
        ns_rt_heap_sync_default(h);
    }
#ifndef _WIN32
    if (!ns_rt_arena_key_ready) {
        pthread_key_create(&ns_rt_arena_key, ns_rt_arena_tls_dtor);
        ns_rt_arena_key_ready = 1;
    }
#endif
#if defined(__APPLE__) || defined(__linux__)
    // The allocator calls this on every miss, so the directory is resolved once.
    static int entered_bundle = 0;
    if (h->is_default && !entered_bundle) {
        entered_bundle = 1;
#if defined(__APPLE__)
        ns_rt_enter_bundle_resources();
#elif defined(__linux__)
        ns_rt_enter_packaged_directory();
#endif
    }
#endif
}

// Heap lock held. Carve a new 64 KiB-aligned slab from the monotonic VA space.
static ns_rt_slab *ns_rt_slab_carve_locked(ns_rt_heap *h, uint64_t size, uint8_t kind) {
    ns_rt_init_locked(h);
    uint32_t base = 0;
    uint32_t cap = 0;
    if (h->va_used == 0) {
        // Reserve slab 0 starting at offset 16 so 0 stays null.
        uint64_t first = size < NS_RT_GRANULE ? NS_RT_GRANULE : size;
        first = (first + (NS_RT_GRANULE - 1u)) & ~((uint64_t)NS_RT_GRANULE - 1u);
        if (first > h->va_limit) {
            fprintf(stderr, "ns_rt: heap overflow\n");
            abort();
        }
        base = 16u;
        cap = (uint32_t)first;
        h->va_used = cap;
    } else {
        uint64_t aligned = (size + (NS_RT_GRANULE - 1u)) & ~((uint64_t)NS_RT_GRANULE - 1u);
        if (aligned < NS_RT_GRANULE) aligned = NS_RT_GRANULE;
        if ((uint64_t)h->va_used + aligned > (uint64_t)h->va_limit) {
            fprintf(stderr, "ns_rt: heap overflow\n");
            abort();
        }
        base = h->va_used;
        cap = h->va_used + (uint32_t)aligned;
        h->va_used = cap;
    }
    if (cap > h->cap) {
        uint32_t commit_to = ns_rt_align_page(cap);
        if (commit_to < cap) commit_to = cap;
        if (commit_to > h->va_limit) commit_to = h->va_limit;
        ns_rt_commit_h(h, h->cap, commit_to);
        h->cap = commit_to;
        ns_rt_heap_sync_default(h);
    }
    ns_rt_slab *s = (ns_rt_slab *)calloc(1, sizeof(*s));
    if (!s) abort();
    s->base = base;
    s->cap = cap;
    s->used = base;
    s->high = base;
    s->floor = base;
    s->kind = kind;
    s->all_next = h->all_slabs;
    h->all_slabs = s;
    ns_rt_slab_set_granules(h, s, kind);
    return s;
}

// Heap lock held. Ensure slab 0 exists and is a persistent slab.
static void ns_rt_ensure_persist_locked(ns_rt_heap *h) {
    if (!h->persist_slab) {
        h->persist_slab = ns_rt_slab_carve_locked(h, NS_RT_GRANULE, NS_RT_SLAB_PERSIST);
    }
}

// Heap lock held. Recycle a popped scratch slab: clean slabs return to the
// heap's free pool; slabs containing a dynamic pin detach as persistent.
static void ns_rt_slab_recycle_locked(ns_rt_heap *h, ns_rt_slab *s) {
    if (!s) return;
    s->owner = NULL;
    s->prev = NULL;
    if (s->floor > s->base) {
        s->kind = NS_RT_SLAB_PERSIST;
        ns_rt_slab_set_granules(h, s, NS_RT_SLAB_PERSIST);
        return;
    }
    s->used = s->base;
    s->floor = s->base;
    s->kind = NS_RT_SLAB_FREE;
    ns_rt_slab_set_granules(h, s, NS_RT_SLAB_FREE);
    s->free_next = h->free_slabs;
    h->free_slabs = s;
}

// Heap lock held. Take a best-fit clean slab from the free pool or carve one.
static ns_rt_slab *ns_rt_slab_acquire_scratch_locked(ns_rt_heap *h, ns_rt_arena *a, uint64_t need) {
    ns_rt_ensure_persist_locked(h);
    uint64_t want = need + 32u;
    uint64_t max_accept = want > NS_RT_SCRATCH_MAX_SLAB ? want * 2u : NS_RT_SCRATCH_MAX_SLAB;
    ns_rt_slab **best_pp = NULL;
    uint64_t best_size = UINT64_MAX;
    for (ns_rt_slab **pp = &h->free_slabs; *pp; pp = &(*pp)->free_next) {
        uint64_t sz = (uint64_t)((*pp)->cap - (*pp)->base);
        if (sz >= want && sz <= max_accept && sz < best_size) {
            best_pp = pp;
            best_size = sz;
        }
    }
    ns_rt_slab *s = NULL;
    if (best_pp) {
        s = *best_pp;
        *best_pp = s->free_next;
        s->free_next = NULL;
        s->used = s->base;
        s->floor = s->base;
        s->kind = NS_RT_SLAB_SCRATCH;
        ns_rt_slab_set_granules(h, s, NS_RT_SLAB_SCRATCH);
    } else {
        uint64_t slab_size = want > a->next_slab_size ? want : a->next_slab_size;
        if (a->next_slab_size < NS_RT_SCRATCH_MAX_SLAB && want <= NS_RT_SCRATCH_MAX_SLAB) {
            uint64_t next = (uint64_t)a->next_slab_size * 4u;
            a->next_slab_size = next > NS_RT_SCRATCH_MAX_SLAB ? NS_RT_SCRATCH_MAX_SLAB : (uint32_t)next;
        }
        s = ns_rt_slab_carve_locked(h, slab_size, NS_RT_SLAB_SCRATCH);
    }
    s->owner = a;
    s->order = a->next_order++;
    s->prev = NULL;
    return s;
}

static void ns_rt_arena_destroy_locked(ns_rt_arena *a) {
    ns_rt_heap *h = a->heap;
    if (h) {
        uint32_t epoch = atomic_load_explicit(&h->epoch, memory_order_relaxed);
        if (a->epoch == epoch) {
            ns_rt_slab *s = a->top;
            while (s) {
                ns_rt_slab *prev = s->prev;
                ns_rt_slab_recycle_locked(h, s);
                s = prev;
            }
            a->top = NULL;
        }
    }
    free(a->owned_pins);
    a->owned_pins = NULL;
    free(a);
}

static void ns_rt_arena_release_thread(ns_rt_arena *a) {
    if (!a) return;
    if (ns_rt_tls_arena == a) ns_rt_tls_arena = NULL;
#ifndef _WIN32
    if (ns_rt_arena_key_ready && (!a->heap || a->heap->is_default)) {
        pthread_setspecific(ns_rt_arena_key, NULL);
    }
#endif
    ns_rt_heap_lock();
    if (--a->refs <= 0) ns_rt_arena_destroy_locked(a);
    ns_rt_heap_unlock();
}

static ns_rt_arena *ns_rt_arena_create_locked(ns_rt_heap *h) {
    ns_rt_arena *a = (ns_rt_arena *)calloc(1, sizeof(*a));
    if (!a) abort();
    a->heap = h;
    a->refs = 1;
    a->next_slab_size = NS_RT_SCRATCH_MIN_SLAB;
    a->epoch = atomic_load_explicit(&h->epoch, memory_order_relaxed);
    a->top = ns_rt_slab_acquire_scratch_locked(h, a, NS_RT_SCRATCH_MIN_SLAB - 32u);
    return a;
}

static ns_rt_arena *ns_rt_arena_init_slow(void) {
    ns_rt_heap *h = ns_rt_heap_current();
    ns_rt_heap_lock();
    ns_rt_arena *a = ns_rt_arena_create_locked(h);
#ifndef _WIN32
    if (h->is_default) pthread_setspecific(ns_rt_arena_key, a);
#endif
    ns_rt_heap_unlock();
    ns_rt_tls_arena = a;
    return a;
}

static inline ns_rt_arena *ns_rt_arena_current(void) {
    ns_rt_heap *h = ns_rt_heap_current();
    ns_rt_arena *a = ns_rt_tls_arena;
    if (a && a->heap == h &&
        a->epoch == atomic_load_explicit(&h->epoch, memory_order_acquire)) {
        return a;
    }
    return ns_rt_arena_init_slow();
}

// Heap lock held. Free a non-default heap and unmap its VA reservation.
static void ns_rt_heap_free_locked(ns_rt_heap *h) {
    if (!h || h->is_default) return;
    if (h->main_arena) {
        free(h->main_arena->owned_pins);
        h->main_arena->owned_pins = NULL;
        free(h->main_arena);
        h->main_arena = NULL;
    }
    ns_rt_slab *s = h->all_slabs;
    while (s) {
        ns_rt_slab *next = s->all_next;
        free(s);
        s = next;
    }
    h->all_slabs = NULL;
    h->free_slabs = NULL;
    h->persist_slab = NULL;
    if (h->mem) {
#ifdef _WIN32
        VirtualFree(h->mem, 0, MEM_RELEASE);
#else
        munmap(h->mem, h->reserve_bytes);
#endif
        h->mem = NULL;
    }
    free((void *)h->granule_kind);
    free(h->slab_map);
    h->granule_kind = NULL;
    h->slab_map = NULL;
    free(h);
}

ns_rt_heap *ns_rt_heap_create(size_t reserve_bytes) {
    if (reserve_bytes == 0) reserve_bytes = NS_RT_HEAP_DEFAULT_RESERVE;
    if (reserve_bytes < NS_RT_HEAP_MIN_RESERVE) reserve_bytes = NS_RT_HEAP_MIN_RESERVE;
    if (reserve_bytes > NS_RT_HEAP_MAX_RESERVE) reserve_bytes = NS_RT_HEAP_MAX_RESERVE;
    reserve_bytes = (reserve_bytes + (NS_RT_GRANULE - 1u)) & ~((size_t)NS_RT_GRANULE - 1u);
    uint32_t ngranules = (uint32_t)(reserve_bytes >> NS_RT_GRANULE_SHIFT);

    ns_rt_heap *h = (ns_rt_heap *)calloc(1, sizeof(*h));
    if (!h) return NULL;
    h->granule_kind = (_Atomic uint8_t *)calloc((size_t)ngranules, sizeof(_Atomic uint8_t));
    h->slab_map = (ns_rt_slab **)calloc((size_t)ngranules, sizeof(ns_rt_slab *));
    if (!h->granule_kind || !h->slab_map) {
        free((void *)h->granule_kind);
        free(h->slab_map);
        free(h);
        return NULL;
    }
    h->reserve_bytes = reserve_bytes;
    h->va_limit = (uint32_t)(reserve_bytes > NS_RT_VA_LIMIT ? NS_RT_VA_LIMIT : reserve_bytes);
    h->ngranules = ngranules;
    atomic_init(&h->cap, 0u);
    atomic_init(&h->epoch, 1u);
    h->persist_next_size = NS_RT_PERSIST_MIN_SLAB;
    h->refs = 1;
    h->is_default = 0;

    ns_rt_heap_lock();
#ifdef _WIN32
    h->mem = (uint8_t *)VirtualAlloc(NULL, h->reserve_bytes, MEM_RESERVE, PAGE_NOACCESS);
    if (!h->mem) {
        ns_rt_heap_unlock();
        free((void *)h->granule_kind);
        free(h->slab_map);
        free(h);
        return NULL;
    }
#else
    void *mem = mmap(NULL, h->reserve_bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) {
        ns_rt_heap_unlock();
        free((void *)h->granule_kind);
        free(h->slab_map);
        free(h);
        return NULL;
    }
    h->mem = (uint8_t *)mem;
#endif
    ns_rt_ensure_persist_locked(h);
    h->main_arena = ns_rt_arena_create_locked(h);
    ns_rt_heap_unlock();
    return h;
}

void ns_rt_heap_destroy(ns_rt_heap *h) {
    if (!h || h->is_default) return;
    ns_rt_heap_lock();
    if (--h->refs <= 0) ns_rt_heap_free_locked(h);
    ns_rt_heap_unlock();
}

ns_rt_heap_guard ns_rt_heap_enter(ns_rt_heap *h) {
    ns_rt_heap_guard g;
    g.prev_heap = ns_rt_tls_heap;
    g.prev_arena = ns_rt_tls_arena;
    if (!h) h = &ns_rt_default_heap;
    if (h != &ns_rt_default_heap) atomic_store_explicit(&ns_rt_private_heaps, 1, memory_order_relaxed);
    ns_rt_tls_heap = h;
    if (h->is_default) {
        if (g.prev_heap && !g.prev_heap->is_default) {
#ifndef _WIN32
            ns_rt_tls_arena = ns_rt_arena_key_ready ? (ns_rt_arena *)pthread_getspecific(ns_rt_arena_key) : NULL;
#else
            ns_rt_tls_arena = NULL;
#endif
        }
    } else {
        ns_rt_tls_arena = h->main_arena;
    }
    return g;
}

void ns_rt_heap_leave(ns_rt_heap_guard guard) {
    ns_rt_tls_heap = guard.prev_heap;
    ns_rt_tls_arena = (ns_rt_arena *)guard.prev_arena;
}

void ns_rt_heap_get_stats(ns_rt_heap *h, ns_rt_heap_stats *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!h) h = &ns_rt_default_heap;
    ns_rt_heap_lock();
    out->reserved_bytes = h->reserve_bytes;
    out->committed_bytes = (size_t)h->cap;
    out->va_used_bytes = (size_t)h->va_used;
    for (ns_rt_slab *s = h->all_slabs; s; s = s->all_next) {
        out->slab_count++;
        if (s->kind == NS_RT_SLAB_PERSIST || s->kind == NS_RT_SLAB_SCRATCH) {
            if (s->used > s->base) out->live_used_bytes += (size_t)(s->used - s->base);
        }
    }
    ns_rt_heap_unlock();
}

void ns_rt_current_bounds(uint8_t **mem_out, uint32_t *cap_out) {
    ns_rt_heap *h = ns_rt_heap_current();
    if (!h->mem) {
        ns_rt_heap_lock();
        ns_rt_init_locked(h);
        ns_rt_ensure_persist_locked(h);
        ns_rt_heap_unlock();
    }
    if (mem_out) *mem_out = h->mem;
    if (cap_out) *cap_out = h->cap;
}

void ns_rt_init(void) {
    ns_rt_heap *h = &ns_rt_default_heap;
    if (h->mem) return;
    ns_rt_heap_lock();
    ns_rt_init_locked(h);
    ns_rt_ensure_persist_locked(h);
    ns_rt_heap_unlock();
}

void ns_rt_reset(void) {
    ns_rt_heap *h = &ns_rt_default_heap;
    ns_rt_heap_lock();
    atomic_fetch_add_explicit(&h->epoch, 1u, memory_order_release);
    ns_rt_slab *s = h->all_slabs;
    while (s) {
        ns_rt_slab *next = s->all_next;
        if (h->mem && s->high > s->base) {
            memset(h->mem + s->base, 0, (size_t)(s->high - s->base));
        }
        uint32_t first = s->base >> NS_RT_GRANULE_SHIFT;
        uint32_t last = (s->cap - 1u) >> NS_RT_GRANULE_SHIFT;
        for (uint32_t g = first; g <= last && g < h->ngranules; ++g) {
            h->slab_map[g] = NULL;
            atomic_store_explicit(&h->granule_kind[g], NS_RT_SLAB_PERSIST, memory_order_release);
        }
        free(s);
        s = next;
    }
    h->all_slabs = NULL;
    h->free_slabs = NULL;
    h->persist_slab = NULL;
    h->persist_next_size = NS_RT_PERSIST_MIN_SLAB;
    h->va_used = 0;
    if (!ns_rt_tls_heap || ns_rt_tls_heap->is_default) ns_rt_tls_arena = NULL;
#ifndef _WIN32
    if (ns_rt_arena_key_ready) pthread_setspecific(ns_rt_arena_key, NULL);
#endif
    for (size_t i = 0; i < NS_RT_GLOBAL_SLOTS; ++i) atomic_store(&ns_rt_global_slots[i], 0);
    if (ns_rt_globals) memset(ns_rt_globals, 0, ns_rt_global_capacity * sizeof(*ns_rt_globals));
    memset(ns_rt_cb_slot, 0, sizeof(ns_rt_cb_slot));
    if (ns_rt_strcache) {
        free(ns_rt_strcache);
        ns_rt_strcache = NULL;
    }
    ns_rt_heap_unlock();
}

void ns_rt_set_strtab(const char **tab, const int32_t *lens, int n) {
    ns_rt_strtab = tab;
    ns_rt_strlens = lens;
    ns_rt_nstr = n;
    if (ns_rt_strcache) {
        free(ns_rt_strcache);
        ns_rt_strcache = NULL;
    }
    // Materialize every literal into the persistent heap.
    for (int i = 0; i < n; ++i) ns_rt_intern(i);
}

static int64_t ns_rt_alloc_slow(ns_rt_heap *h, ns_rt_arena *a, uint32_t n) {
    ns_rt_heap_lock();
    ns_rt_slab *s = ns_rt_slab_acquire_scratch_locked(h, a, n);
    s->prev = a->top;
    a->top = s;
    ns_rt_heap_unlock();
    uint32_t addr = (s->used + 7u) & ~7u;
    uint32_t next = addr + n;
    s->used = next;
    if (addr < s->high) {
        uint32_t stop = next < s->high ? next : s->high;
        memset(h->mem + addr, 0, (size_t)(stop - addr));
    }
    if (next > s->high) s->high = next;
    return (int64_t)addr;
}

int64_t ns_rt_alloc(int64_t size) {
    ns_rt_heap *h = ns_rt_heap_current();
    if (size < 0) size = 0;
    if ((uint64_t)size > (uint64_t)h->va_limit) {
        fprintf(stderr, "ns_rt: heap overflow\n");
        abort();
    }
    uint32_t n = (uint32_t)size;
    ns_rt_arena *a = ns_rt_arena_current();
    ns_rt_slab *s = a->top;
    uint32_t addr = (s->used + 7u) & ~7u;
    if ((uint64_t)addr + (uint64_t)n + 16u <= (uint64_t)s->cap) {
        uint32_t next = addr + n;
        s->used = next;
        if (addr < s->high) {
            uint32_t stop = next < s->high ? next : s->high;
            memset(h->mem + addr, 0, (size_t)(stop - addr));
        }
        if (next > s->high) s->high = next;
        return (int64_t)addr;
    }
    return ns_rt_alloc_slow(h, a, n);
}

int64_t ns_rt_alloc_persist(int64_t size) {
    ns_rt_heap *h = ns_rt_heap_current();
    if (size < 0) size = 0;
    if ((uint64_t)size > (uint64_t)h->va_limit) {
        fprintf(stderr, "ns_rt: heap overflow\n");
        abort();
    }
    uint32_t n = (uint32_t)size;
    ns_rt_heap_lock();
    ns_rt_ensure_persist_locked(h);
    ns_rt_slab *s = h->persist_slab;
    uint32_t addr = (s->used + 7u) & ~7u;
    if ((uint64_t)addr + (uint64_t)n + 16u > (uint64_t)s->cap) {
        uint64_t want = (uint64_t)n + 32u;
        uint64_t slab_size = want > h->persist_next_size ? want : h->persist_next_size;
        if (h->persist_next_size < NS_RT_PERSIST_MAX_SLAB && want <= NS_RT_PERSIST_MAX_SLAB) {
            uint64_t next = (uint64_t)h->persist_next_size * 4u;
            h->persist_next_size = next > NS_RT_PERSIST_MAX_SLAB ? NS_RT_PERSIST_MAX_SLAB : (uint32_t)next;
        }
        ns_rt_slab *ns = ns_rt_slab_carve_locked(h, slab_size, NS_RT_SLAB_PERSIST);
        addr = (ns->used + 7u) & ~7u;
        ns->used = addr + n;
        if (ns->used > ns->high) ns->high = ns->used;
        // Keep whichever slab has more room left as the active persistent slab.
        uint32_t old_rem = s->cap > s->used ? s->cap - s->used : 0u;
        uint32_t new_rem = ns->cap > ns->used ? ns->cap - ns->used : 0u;
        if (new_rem >= old_rem) h->persist_slab = ns;
        ns_rt_heap_unlock();
        return (int64_t)addr;
    }
    s->used = addr + n;
    if (s->used > s->high) s->high = s->used;
    ns_rt_heap_unlock();
    return (int64_t)addr;
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline, cold))
#endif
static uint8_t *ns_rt_ptr_slow(int64_t addr) {
    ns_rt_heap *h = ns_rt_heap_current();
    if (!h->mem) {
        ns_rt_heap_lock();
        ns_rt_init_locked(h);
        ns_rt_ensure_persist_locked(h);
        ns_rt_heap_unlock();
    }
    if (addr >= 0 && (uint64_t)addr < (uint64_t)h->cap) {
        return h->mem + (uint32_t)addr;
    }
    // Compiled `ref T` values from native modules are host pointers.
    if (addr > 0x10000) return (uint8_t *)(uintptr_t)addr;
    fprintf(stderr, "ns_rt: bad address %lld\n", (long long)addr);
    abort();
    return NULL;
}

static inline uint32_t ns_rt_default_limit(void) {
    if (atomic_load_explicit(&ns_rt_private_heaps, memory_order_relaxed)) return 0;
    return atomic_load_explicit(&ns_rt_default_heap.cap, memory_order_acquire);
}

static inline uint8_t *ns_rt_ptr(int64_t addr) {
    // A nonzero capacity publishes the stable base after reservation.
    if ((uint64_t)addr < ns_rt_default_limit()) {
        return ns_rt_default_heap.mem + (uint32_t)addr;
    }
    return ns_rt_ptr_slow(addr);
}

int64_t ns_rt_clone(int64_t src, int64_t size) {
    int64_t dst = ns_rt_alloc(size);
    if (size > 0) memcpy(ns_rt_ptr(dst), ns_rt_ptr(src), (size_t)size);
    return dst;
}


int64_t ns_rt_clone_persist(int64_t src, int64_t size) {
    int64_t dst = ns_rt_alloc_persist(size);
    if (size > 0) memcpy(ns_rt_ptr(dst), ns_rt_ptr(src), (size_t)size);
    return dst;
}

static void ns_rt_str_parts(int64_t str, uint32_t *bytes, int32_t *len);

int64_t ns_rt_scope_enter(void) {
    ns_rt_arena *a = ns_rt_arena_current();
    ns_rt_slab *s = a->top;
    uint32_t mark_off = (s->used + 7u) & ~7u;
    if (mark_off > s->cap) mark_off = s->cap;
    ns_rt_pos mark = { .order = s->order, .offset = mark_off };
    if (a->scope_depth < NS_RT_SCOPE_DEPTH_MAX) a->scopes[a->scope_depth] = mark;
    a->scope_depth++;
    return (int64_t)ns_rt_pos_pack(mark);
}

// Raise a scratch slab's floor to keep [addr, addr + size) alive when it is
// rewound. O(1) lock-free no-op for persistent addresses.
static void ns_rt_pin_slab_range(ns_rt_heap *h, uint32_t addr, uint64_t size) {
    if (addr == 0 || ns_rt_is_persist_h(h, (int64_t)addr)) return;
    ns_rt_heap_lock();
    ns_rt_slab *s = ns_rt_slab_of_h(h, addr);
    if (s && s->kind == NS_RT_SLAB_SCRATCH) {
        uint64_t end = (uint64_t)addr + size;
        if (end > s->used) end = s->used;
        if ((uint32_t)end > s->floor) s->floor = (uint32_t)end;
    }
    ns_rt_heap_unlock();
}

// A self-contained block: a flat struct, whose bytes hold no further address.
void ns_rt_pin(int64_t addr, int64_t size) {
    ns_rt_heap *h = ns_rt_heap_current();
    if (addr <= 0 || size < 0 || (uint64_t)addr >= (uint64_t)h->cap) return;
    ns_rt_pin_slab_range(h, (uint32_t)addr, (uint64_t)size);
}

// A string keeps its bytes in a second block, which a substring may share with
// the string it was cut from, so both extents are pinned.
void ns_rt_pin_str(int64_t str) {
    ns_rt_heap *h = ns_rt_heap_current();
    if (str <= 0 || (uint64_t)str >= (uint64_t)h->cap) return;
    if (ns_rt_is_persist_h(h, str)) return;
    uint32_t bytes = 0;
    int32_t len = 0;
    ns_rt_str_parts(str, &bytes, &len);
    ns_rt_pin_slab_range(h, (uint32_t)str, 8u);
    if (bytes > 0 && len > 0) ns_rt_pin_slab_range(h, bytes, (uint64_t)(uint32_t)len);
}

// An array of values: its header plus the payload the header points at.
void ns_rt_pin_array(int64_t arr, int64_t stride) {
    ns_rt_heap *h = ns_rt_heap_current();
    if (arr <= 0 || (uint64_t)arr >= (uint64_t)h->cap) return;
    if (ns_rt_is_persist_h(h, arr)) return;
    uint32_t data = (uint32_t)ns_rt_load(arr, 0, -4);
    int32_t count = (int32_t)ns_rt_load(arr, 4, 4);
    if (stride < 0) stride = 0;
    ns_rt_pin_slab_range(h, (uint32_t)arr, 16u);
    if (data > 0 && count > 0 && stride > 0) {
        ns_rt_pin_slab_range(h, data, (uint64_t)(uint32_t)count * (uint64_t)stride);
    }
}

// A value whose reachable set the compiler cannot describe - a dictionary, a
// closure, an array of handles, a struct with a string in it. Pin only the
// running thread's active scratch slabs, never other threads' arenas.
void ns_rt_pin_all(void) {
    ns_rt_heap *h = ns_rt_heap_current();
    ns_rt_arena *a = ns_rt_tls_arena;
    if (!a || a->heap != h || a->epoch != atomic_load_explicit(&h->epoch, memory_order_acquire)) return;
    ns_rt_heap_lock();
    for (ns_rt_slab *s = a->top; s; s = s->prev) {
        if (s->used > s->floor) s->floor = s->used;
    }
    ns_rt_heap_unlock();
}

// A complex ns ref can reach arbitrary heap objects (including a persistent
// shallow clone whose inner handle fields still reside in scratch), so pin the
// running thread's active scratch slabs for any ns heap address. Opaque native
// pointers (ui_renderer, os_lock, etc.) lie outside h->cap and are skipped.
void ns_rt_pin_ref(int64_t addr) {
    ns_rt_heap *h = ns_rt_heap_current();
    if (addr > 0 && (uint64_t)addr < (uint64_t)h->cap) {
        ns_rt_pin_all();
    }
}

static void ns_rt_pin_kind(int64_t value, int64_t kind, int64_t size) {
    switch (kind) {
    case 0: ns_rt_pin(value, size); break;
    case 1: ns_rt_pin_str(value); break;
    case 2: ns_rt_pin_array(value, size); break;
    case 4: ns_rt_pin_ref(value); break;
    default: ns_rt_pin_all(); break;
    }
}

// Position of the end of `value` inside `a`'s scratch slabs, or {0,0} if
// nothing in `value` lies in `a` (persistent or another thread's arena).
static int ns_rt_arena_pin_top(ns_rt_heap *h, ns_rt_arena *a, int64_t value, int64_t kind, int64_t size, ns_rt_pos *out) {
    if (kind == 3) {
        if (!a->top) return 0;
        *out = (ns_rt_pos){ .order = a->top->order, .offset = a->top->used };
        return 1;
    }
    if (value <= 0 || (uint64_t)value >= (uint64_t)h->cap) return 0;
    if (ns_rt_is_persist_h(h, value)) return 0;
    ns_rt_slab *vs = ns_rt_slab_of_h(h, (uint32_t)value);
    if (!vs || vs->kind != NS_RT_SLAB_SCRATCH || vs->owner != a) return 0;
    uint32_t addr = (uint32_t)value;
    uint64_t top = addr;
    ns_rt_pos best = { .order = vs->order, .offset = addr };
    switch (kind) {
    case 0:
        top = (uint64_t)addr + (uint64_t)(size > 0 ? size : 0);
        if (top > vs->used) top = vs->used;
        best.offset = (uint32_t)top;
        break;
    case 1: {
        uint32_t bytes = 0;
        int32_t len = 0;
        ns_rt_str_parts(value, &bytes, &len);
        top = (uint64_t)addr + 8u;
        if (top > vs->used) top = vs->used;
        best.offset = (uint32_t)top;
        if (bytes > 0 && len > 0 && !ns_rt_is_persist_h(h, (int64_t)bytes)) {
            ns_rt_slab *bs = ns_rt_slab_of_h(h, bytes);
            if (bs && bs->kind == NS_RT_SLAB_SCRATCH && bs->owner == a) {
                uint64_t bend = (uint64_t)bytes + (uint64_t)(uint32_t)len;
                if (bend > bs->used) bend = bs->used;
                ns_rt_pos bpos = { .order = bs->order, .offset = (uint32_t)bend };
                if (ns_rt_pos_gt(bpos, best)) best = bpos;
            }
        }
    } break;
    case 2: {
        uint32_t data = (uint32_t)ns_rt_load(value, 0, -4);
        int32_t count = (int32_t)ns_rt_load(value, 4, 4);
        top = (uint64_t)addr + 16u;
        if (top > vs->used) top = vs->used;
        best.offset = (uint32_t)top;
        if (data > 0 && count > 0 && size > 0 && !ns_rt_is_persist_h(h, (int64_t)data)) {
            ns_rt_slab *ds = ns_rt_slab_of_h(h, data);
            if (ds && ds->kind == NS_RT_SLAB_SCRATCH && ds->owner == a) {
                uint64_t dend = (uint64_t)data + (uint64_t)(uint32_t)count * (uint64_t)size;
                if (dend > ds->used) dend = ds->used;
                ns_rt_pos dpos = { .order = ds->order, .offset = (uint32_t)dend };
                if (ns_rt_pos_gt(dpos, best)) best = dpos;
            }
        }
    } break;
    default:
        if (!a->top) return 0;
        best = (ns_rt_pos){ .order = a->top->order, .offset = a->top->used };
        break;
    }
    *out = best;
    return 1;
}

// Promote an immutable string to the persistent heap if it lives in scratch.
int64_t ns_rt_promote_str(int64_t str) {
    ns_rt_heap *h = ns_rt_heap_current();
    if (str <= 0 || (uint64_t)str >= (uint64_t)h->cap) return str;
    if (ns_rt_is_persist_h(h, str)) return str;
    uint32_t bytes = 0;
    int32_t len = 0;
    ns_rt_str_parts(str, &bytes, &len);
    const char *src = len > 0 ? (const char *)ns_rt_ptr((int64_t)bytes) : "";
    return ns_rt_from_bytes_persist(src, len);
}

// Promote a flat block to the persistent heap if it lives in scratch.
int64_t ns_rt_promote_block(int64_t addr, int64_t size) {
    ns_rt_heap *h = ns_rt_heap_current();
    if (addr <= 0 || size <= 0 || (uint64_t)addr >= (uint64_t)h->cap) return addr;
    if (ns_rt_is_persist_h(h, addr)) return addr;
    int64_t dst = ns_rt_alloc_persist(size);
    memcpy(ns_rt_ptr(dst), ns_rt_ptr(addr), (size_t)size);
    return dst;
}

// Promote `str` being stored into `container`:
//   - Already persistent: O(1) no-op.
//   - `container` in current thread's innermost scratch scope: O(1) no-op.
//   - `container` in outer scratch scope of same thread: thread-local owned pin.
//   - `container` persistent or owned by another thread: copy `str` to Tier 2.
int64_t ns_rt_promote_str_in(int64_t container, int64_t str) {
    ns_rt_heap *h = ns_rt_heap_current();
    if (str <= 0 || (uint64_t)str >= (uint64_t)h->cap) return str;
    if (ns_rt_is_persist_h(h, str)) return str;
    if (container > 0 && (uint64_t)container < (uint64_t)h->cap && !ns_rt_is_persist_h(h, container)) {
        ns_rt_arena *a = ns_rt_tls_arena;
        ns_rt_slab *cs = ns_rt_slab_of_h(h, (uint32_t)container);
        if (a && a->heap == h &&
            a->epoch == atomic_load_explicit(&h->epoch, memory_order_acquire) &&
            cs && cs->kind == NS_RT_SLAB_SCRATCH && cs->owner == a) {
            ns_rt_pos cpos = { .order = cs->order, .offset = (uint32_t)container };
            if (!a->scope_poisoned && a->scope_depth > 0 && a->scope_depth <= NS_RT_SCOPE_DEPTH_MAX) {
                ns_rt_pos mark = a->scopes[a->scope_depth - 1];
                ns_rt_pos eff = ns_rt_arena_effective_target(a, mark, NULL);
                if (!ns_rt_pos_lt(cpos, mark) && !ns_rt_pos_lt(cpos, eff)) return str;
            }
            ns_rt_pos top = {0, 0};
            if (ns_rt_arena_pin_top(h, a, str, 1, 0, &top)) {
                ns_rt_arena_owned_add(a, cpos, top);
            }
            return str;
        }
    }
    return ns_rt_promote_str(str);
}

// Pin `value`, which is being stored into `container`, for as long as the
// container lives. Skips completely if the container belongs to the running
// thread's innermost scope; uses thread-local owned pins for outer scopes of
// the same thread; otherwise falls back to slab-local pinning.
void ns_rt_pin_in(int64_t container, int64_t value, int64_t kind, int64_t size) {
    ns_rt_heap *h = ns_rt_heap_current();
    if (kind != 3 && (value <= 0 || (uint64_t)value >= (uint64_t)h->cap || ns_rt_is_persist_h(h, value))) {
        return;
    }
    if (container <= 0 || (uint64_t)container >= (uint64_t)h->cap || ns_rt_is_persist_h(h, container)) {
        ns_rt_pin_kind(value, kind, size);
        return;
    }
    ns_rt_arena *a = ns_rt_tls_arena;
    ns_rt_slab *cs = ns_rt_slab_of_h(h, (uint32_t)container);
    if (a && a->heap == h &&
        a->epoch == atomic_load_explicit(&h->epoch, memory_order_acquire) &&
        cs && cs->kind == NS_RT_SLAB_SCRATCH && cs->owner == a) {
        ns_rt_pos owner = { .order = cs->order, .offset = (uint32_t)container };
        if (!a->scope_poisoned && a->scope_depth > 0 && a->scope_depth <= NS_RT_SCOPE_DEPTH_MAX) {
            ns_rt_pos mark = a->scopes[a->scope_depth - 1];
            ns_rt_pos eff = ns_rt_arena_effective_target(a, mark, NULL);
            if (!ns_rt_pos_lt(owner, mark) && !ns_rt_pos_lt(owner, eff)) return;
        }
        ns_rt_pos top = {0, 0};
        if (ns_rt_arena_pin_top(h, a, value, kind, size, &top)) {
            ns_rt_arena_owned_add(a, owner, top);
        }
        return;
    }
    ns_rt_pin_kind(value, kind, size);
}

// Recycle all slabs strictly above `keep_slab` in `a`.
static void ns_rt_arena_rewind_slabs(ns_rt_heap *h, ns_rt_arena *a, ns_rt_slab *keep_slab) {
    if (a->top == keep_slab) return;
    ns_rt_heap_lock();
    while (a->top && a->top != keep_slab) {
        ns_rt_slab *drop = a->top;
        a->top = drop->prev;
        ns_rt_slab_recycle_locked(h, drop);
    }
    ns_rt_heap_unlock();
}

int64_t ns_rt_scope_leave(int64_t mark, int64_t value, int64_t size) {
    ns_rt_heap *h = ns_rt_heap_current();
    ns_rt_arena *a = ns_rt_tls_arena;
    if (!a || a->heap != h || a->epoch != atomic_load_explicit(&h->epoch, memory_order_acquire)) return value;
    ns_rt_pos m = ns_rt_pos_unpack((uint64_t)mark);
    if (a->scope_depth > 0) {
        a->scope_depth--;
        if (a->scope_depth < NS_RT_SCOPE_DEPTH_MAX &&
            (a->scopes[a->scope_depth].order != m.order || a->scopes[a->scope_depth].offset != m.offset)) {
            a->scope_poisoned = 1;
        }
    } else {
        a->scope_poisoned = 1;
    }
    if (m.offset == 0 && m.order == 0) return value;
    ns_rt_slab *target_slab = NULL;
    ns_rt_pos target = ns_rt_arena_effective_target(a, m, &target_slab);
    if (!target_slab) return value;
    if (target.offset < target_slab->base) target.offset = target_slab->base;
    if (target.offset > target_slab->used) target.offset = target_slab->used;

    // Check whether `value` lies in the rewound region of `a`.
    int in_rewound = 0;
    ns_rt_slab *vs = NULL;
    if (value > 0 && (uint64_t)value < (uint64_t)h->cap && !ns_rt_is_persist_h(h, value)) {
        vs = ns_rt_slab_of_h(h, (uint32_t)value);
        if (vs && vs->kind == NS_RT_SLAB_SCRATCH && vs->owner == a) {
            ns_rt_pos vpos = { .order = vs->order, .offset = (uint32_t)value };
            if (!ns_rt_pos_lt(vpos, target)) in_rewound = 1;
        }
    }

    if (!in_rewound) {
        target_slab->used = target.offset;
        ns_rt_arena_rewind_slabs(h, a, target_slab);
        ns_rt_arena_owned_trim(a, target);
        return value;
    }

    // A new slab can leave the old slab's used offset below its aligned
    // scope mark. Keep moved results aligned like ns_rt_alloc. Otherwise
    // an enclosing scope with the same mark may reclaim part of the result.
    target.offset = (target.offset + 7u) & ~7u;

    if (size > 0 && (uint64_t)(uint32_t)value + (uint64_t)size <= (uint64_t)vs->used) {
        if ((uint64_t)target.offset + (uint64_t)size + 16u <= (uint64_t)target_slab->cap) {
            memmove(h->mem + target.offset, h->mem + (uint32_t)value, (size_t)size);
            uint32_t next = target.offset + (uint32_t)size;
            target_slab->used = next;
            if (next > target_slab->high) target_slab->high = next;
            ns_rt_arena_rewind_slabs(h, a, target_slab);
            ns_rt_arena_owned_trim(a, target);
            return (int64_t)target.offset;
        }
        return value;
    }

    if (size < 0 && (uint64_t)(uint32_t)value + 8u <= (uint64_t)vs->used) {
        uint32_t bytes = 0;
        int32_t len = 0;
        ns_rt_str_parts(value, &bytes, &len);
        if (len < 0) len = 0;
        ns_rt_slab *bs = NULL;
        int bytes_rewound = 0;
        int bytes_straddle = 0;
        if (len > 0 && bytes > 0 && (uint64_t)bytes < (uint64_t)h->cap && !ns_rt_is_persist_h(h, (int64_t)bytes)) {
            bs = ns_rt_slab_of_h(h, bytes);
            if (bs && bs->kind == NS_RT_SLAB_SCRATCH && bs->owner == a) {
                ns_rt_pos bpos = { .order = bs->order, .offset = bytes };
                if (!ns_rt_pos_lt(bpos, target)) {
                    bytes_rewound = 1;
                } else if (bs == target_slab && (uint64_t)bytes + (uint64_t)(uint32_t)len > (uint64_t)target.offset) {
                    bytes_straddle = 1;
                }
            }
        }
        if (bytes_straddle) return value;
        uint64_t need = 8u + (bytes_rewound ? (uint64_t)(uint32_t)len : 0u);
        if ((uint64_t)target.offset + need + 16u <= (uint64_t)target_slab->cap) {
            uint32_t top = target.offset + 8u;
            if (bytes_rewound) {
                memmove(h->mem + top, h->mem + bytes, (size_t)len);
                bytes = top;
                top += (uint32_t)len;
            }
            ns_rt_store(target.offset, 0, (int64_t)bytes, 4);
            ns_rt_store(target.offset, 4, len, 4);
            target_slab->used = top;
            if (top > target_slab->high) target_slab->high = top;
            ns_rt_arena_rewind_slabs(h, a, target_slab);
            ns_rt_arena_owned_trim(a, target);
            return (int64_t)target.offset;
        }
        return value;
    }

    // Any other heap result is one the scope cannot move: keep slabs live.
    return value;
}

static inline int64_t ns_rt_read_value(const uint8_t *p, int64_t size) {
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

#if defined(__GNUC__) || defined(__clang__)
#define NS_RT_SLOW __attribute__((noinline, cold))
#else
#define NS_RT_SLOW
#endif

static NS_RT_SLOW int64_t ns_rt_load_slow(int64_t at, int64_t size) {
    return ns_rt_read_value(ns_rt_ptr_slow(at), size);
}

int64_t ns_rt_load(int64_t addr, int64_t off, int64_t size) {
    int64_t at = addr + off;
    if ((uint64_t)at >= ns_rt_default_limit()) return ns_rt_load_slow(at, size);
    if (size == 4) return ns_rt_read_value(ns_rt_default_heap.mem + at, 4);
    return ns_rt_read_value(ns_rt_default_heap.mem + at, size);
}

static inline void ns_rt_write_value(uint8_t *p, int64_t val, int64_t size) {
    switch (size) {
    case 1:
    case -1:
        p[0] = (uint8_t)val;
        break;
    case 2:
    case -2: {
        uint16_t v = (uint16_t)val;
        memcpy(p, &v, 2);
    } break;
    case 8:
        memcpy(p, &val, 8);
        break;
    default: {
        int32_t v = (int32_t)val;
        memcpy(p, &v, 4);
    } break;
    }
}

static NS_RT_SLOW void ns_rt_store_slow(int64_t at, int64_t val, int64_t size) {
    ns_rt_write_value(ns_rt_ptr_slow(at), val, size);
}

void ns_rt_store(int64_t addr, int64_t off, int64_t val, int64_t size) {
    int64_t at = addr + off;
    if ((uint64_t)at >= ns_rt_default_limit()) {
        ns_rt_store_slow(at, val, size);
        return;
    }
    ns_rt_write_value(ns_rt_default_heap.mem + at, val, size);
}

void ns_rt_copy(int64_t dst, int64_t doff, int64_t src, int64_t size) {
    if (size <= 0) return;
    memcpy(ns_rt_ptr(dst + doff), ns_rt_ptr(src), (size_t)size);
}

static int64_t ns_rt_from_bytes_impl(const char *s, int32_t len, int persist) {
    if (!s) {
        s = "";
        len = 0;
    }
    if (len < 0) len = (int32_t)strlen(s);
    int64_t desc = persist ? ns_rt_alloc_persist(8 + (int64_t)len) : ns_rt_alloc(8 + (int64_t)len);
    uint32_t bytes = (uint32_t)(desc + 8);
    ns_rt_store(desc, 0, (int64_t)bytes, 4);
    ns_rt_store(desc, 4, len, 4);
    if (len > 0) memcpy(ns_rt_ptr((int64_t)bytes), s, (size_t)len);
    return desc;
}

int64_t ns_rt_from_bytes(const char *s, int32_t len) {
    return ns_rt_from_bytes_impl(s, len, 0);
}

int64_t ns_rt_from_bytes_persist(const char *s, int32_t len) {
    return ns_rt_from_bytes_impl(s, len, 1);
}

static void ns_rt_str_parts(int64_t str, uint32_t *bytes, int32_t *len) {
    if (str <= 0) {
        *bytes = 0;
        *len = 0;
        return;
    }
    *bytes = (uint32_t)ns_rt_load(str, 0, -4);
    *len = (int32_t)ns_rt_load(str, 4, 4);
}

static char *ns_rt_cstr(int64_t str) {
    uint32_t bytes = 0;
    int32_t len = 0;
    ns_rt_str_parts(str, &bytes, &len);
    char *out = (char *)malloc((size_t)len + 1);
    if (!out) abort();
    if (len > 0) memcpy(out, ns_rt_ptr((int64_t)bytes), (size_t)len);
    out[len] = 0;
    return out;
}

static int64_t ns_rt_array_new_impl(int64_t count, int64_t stride, int persist) {
    if (count < 0) count = 0;
    if (stride < 0) stride = 0;
    int64_t payload = count * stride;
    int64_t arr = persist ? ns_rt_alloc_persist(16 + payload) : ns_rt_alloc(16 + payload);
    uint32_t data = (uint32_t)(arr + 16);
    ns_rt_store(arr, 0, (int64_t)data, 4);
    ns_rt_store(arr, 4, count, 4);
    ns_rt_store(arr, 8, count, 4);
    return arr;
}

int64_t ns_rt_array_new(int64_t count, int64_t stride) {
    return ns_rt_array_new_impl(count, stride, 0);
}

int64_t ns_rt_array_new_persist(int64_t count, int64_t stride) {
    return ns_rt_array_new_impl(count, stride, 1);
}

// Strings and arrays have the same first two descriptor words. Resolve
// the descriptor once, retaining signed bounds checks before each access.
static inline uint32_t ns_rt_checked_data(int64_t arr, int64_t idx, const char *op) {
    const uint8_t *desc = ns_rt_ptr(arr);
    int32_t len;
    memcpy(&len, desc + 4, sizeof(len));
    if (idx < 0 || idx >= (int64_t)len) {
        fprintf(stderr, "ns_rt: array %s oob %lld / %d\n", op, (long long)idx, len);
        abort();
    }
    uint32_t data;
    memcpy(&data, desc, sizeof(data));
    return data;
}

static NS_RT_SLOW void ns_rt_array_store_slow(int64_t arr, int64_t idx, int64_t val, int64_t stride) {
    uint32_t data = ns_rt_checked_data(arr, idx, "store");
    if (stride <= 8) {
        ns_rt_write_value(ns_rt_ptr((int64_t)data + idx * stride), val, stride);
    } else {
        int64_t dst = (int64_t)data + idx * stride;
        memcpy(ns_rt_ptr(dst), ns_rt_ptr(val), (size_t)stride);
    }
}

int64_t ns_rt_array_slot(int64_t arr, int64_t idx, int64_t stride) {
    uint32_t data = ns_rt_checked_data(arr, idx, "slot");
    if (stride < 0) stride = -stride;
    if (stride <= 0) stride = 1;
    return (int64_t)data + idx * stride;
}

// Decode a default-heap descriptor and its scalar slot under the same
// published capacity. Fall back for host pointers, private heaps, bounds
// errors and concurrent growth. Keeping the slow calls in tail position
// avoids a stack frame in the byte/word indexing loop.
static inline uint8_t *ns_rt_scalar_slot(int64_t arr, int64_t idx, int64_t step) {
    uint32_t cap = ns_rt_default_limit();
    if ((uint64_t)arr >= cap) return NULL;
    const uint8_t *desc = ns_rt_default_heap.mem + arr;
    int32_t len;
    uint32_t data;
    memcpy(&len, desc + 4, sizeof(len));
    if (idx < 0 || idx >= len) return NULL;
    memcpy(&data, desc, sizeof(data));
    int64_t at = data + idx * step;
    if ((uint64_t)at >= cap) return NULL;
    return ns_rt_default_heap.mem + at;
}

void ns_rt_array_store(int64_t arr, int64_t idx, int64_t val, int64_t stride) {
    if (stride > 0 && stride <= 8) {
        uint8_t *p = ns_rt_scalar_slot(arr, idx, stride);
        if (p) {
            ns_rt_write_value(p, val, stride);
            return;
        }
    }
    ns_rt_array_store_slow(arr, idx, val, stride);
}

static NS_RT_SLOW int64_t ns_rt_array_index_slow(int64_t arr, int64_t idx, int64_t step, int64_t size) {
    uint32_t data = ns_rt_checked_data(arr, idx, "index");
    int64_t at = (int64_t)data + idx * step;
    if (step > 8) return at;
    return ns_rt_read_value(ns_rt_ptr(at), size);
}

int64_t ns_rt_array_index(int64_t arr, int64_t idx, int64_t stride) {
    if (stride == -1) {
        const uint8_t *p = ns_rt_scalar_slot(arr, idx, 1);
        if (p) return *p;
        return ns_rt_array_index_slow(arr, idx, 1, -1);
    }
    if (stride == 4) {
        const uint8_t *p = ns_rt_scalar_slot(arr, idx, 4);
        if (p) return ns_rt_read_value(p, 4);
        return ns_rt_array_index_slow(arr, idx, 4, 4);
    }
    int64_t step = stride;
    if (stride == -2 || stride == -4) step = -stride;
    else if (stride <= 0) step = stride = 1;
    if (step <= 8) {
        const uint8_t *p = ns_rt_scalar_slot(arr, idx, step);
        if (p) return ns_rt_read_value(p, stride);
    }
    return ns_rt_array_index_slow(arr, idx, step, stride);
}

int64_t ns_rt_gget(int64_t idx) {
    if (idx < 0) return 0;
    if (idx < NS_RT_GLOBAL_SLOTS) return atomic_load(&ns_rt_global_slots[idx]);
    idx -= NS_RT_GLOBAL_SLOTS;
    ns_rt_heap_lock();
    int64_t value = (uint64_t)idx < ns_rt_global_capacity ? ns_rt_globals[idx] : 0;
    ns_rt_heap_unlock();
    return value;
}

void ns_rt_gset(int64_t idx, int64_t val) {
    if (idx < 0) return;
    if (idx < NS_RT_GLOBAL_SLOTS) {
        atomic_store(&ns_rt_global_slots[idx], val);
        return;
    }
    idx -= NS_RT_GLOBAL_SLOTS;
    ns_rt_heap_lock();
    if ((uint64_t)idx >= ns_rt_global_capacity) {
        if ((uint64_t)idx >= SIZE_MAX / sizeof(*ns_rt_globals)) abort();
        size_t needed = (size_t)idx + 1;
        size_t capacity = ns_rt_global_capacity ? ns_rt_global_capacity : 1024;
        while (capacity < needed) {
            if (capacity > SIZE_MAX / sizeof(*ns_rt_globals) / 2) {
                capacity = needed;
                break;
            }
            capacity *= 2;
        }
        int64_t *globals = realloc(ns_rt_globals, capacity * sizeof(*globals));
        if (!globals) abort();
        memset(globals + ns_rt_global_capacity, 0,
               (capacity - ns_rt_global_capacity) * sizeof(*globals));
        ns_rt_globals = globals;
        ns_rt_global_capacity = capacity;
    }
    ns_rt_globals[idx] = val;
    ns_rt_heap_unlock();
}

int64_t ns_rt_intern(int64_t id) {
    if (id < 0 || id >= ns_rt_nstr || !ns_rt_strtab) return 0;
    if (!ns_rt_strcache) {
        ns_rt_strcache = (int64_t *)calloc((size_t)ns_rt_nstr, sizeof(int64_t));
        if (!ns_rt_strcache) abort();
    }
    if (ns_rt_strcache[id] != 0) return ns_rt_strcache[id];
    int32_t len = ns_rt_strlens ? ns_rt_strlens[id] : (int32_t)strlen(ns_rt_strtab[id] ? ns_rt_strtab[id] : "");
    const char *s = ns_rt_strtab[id] ? ns_rt_strtab[id] : "";
    int64_t desc = ns_rt_from_bytes_persist(s, len);
    ns_rt_strcache[id] = desc;
    return desc;
}

int64_t ns_rt_print(int64_t str) {
    if (str <= 0) {
        if (ns_rt_print_hook) ns_rt_print_hook("\n", 1, ns_rt_print_hook_user);
        fputc('\n', stdout);
        return 0;
    }
    uint32_t bytes = 0;
    int32_t len = 0;
    ns_rt_str_parts(str, &bytes, &len);
    if (len > 0) {
        const char *p = (const char *)ns_rt_ptr((int64_t)bytes);
        if (ns_rt_print_hook) ns_rt_print_hook(p, len, ns_rt_print_hook_user);
        fwrite(p, 1, (size_t)len, stdout);
    }
    return 0;
}

void ns_rt_assert_fail(int64_t loc) {
    fflush(stdout);
    if (loc >= 0 && loc < ns_rt_nstr && ns_rt_strtab && ns_rt_strtab[loc]) {
        fprintf(stderr, "assertion failed at %s\n", ns_rt_strtab[loc]);
    } else {
        fprintf(stderr, "assertion failed\n");
    }
    fflush(stderr);
    abort();
}

int64_t ns_rt_strcat(int64_t a, int64_t b) {
    uint32_t ab = 0, bb = 0;
    int32_t al = 0, bl = 0;
    ns_rt_str_parts(a, &ab, &al);
    ns_rt_str_parts(b, &bb, &bl);
    int64_t desc = ns_rt_alloc(8 + (int64_t)al + (int64_t)bl);
    uint32_t bytes = (uint32_t)(desc + 8);
    ns_rt_store(desc, 0, (int64_t)bytes, 4);
    ns_rt_store(desc, 4, (int64_t)al + (int64_t)bl, 4);
    if (al > 0) memcpy(ns_rt_ptr((int64_t)bytes), ns_rt_ptr((int64_t)ab), (size_t)al);
    if (bl > 0) memcpy(ns_rt_ptr((int64_t)bytes + (int64_t)al), ns_rt_ptr((int64_t)bb), (size_t)bl);
    return desc;
}

int64_t ns_rt_strcmp(int64_t a, int64_t b) {
    uint32_t ab = 0, bb = 0;
    int32_t al = 0, bl = 0;
    ns_rt_str_parts(a, &ab, &al);
    ns_rt_str_parts(b, &bb, &bl);
    int32_t n = al < bl ? al : bl;
    int c = 0;
    if (n > 0) c = memcmp(ns_rt_ptr((int64_t)ab), ns_rt_ptr((int64_t)bb), (size_t)n);
    if (c == 0) c = al - bl;
    if (c < 0) return -1;
    if (c > 0) return 1;
    return 0;
}

int64_t ns_rt_substr(int64_t str, int64_t start, int64_t len) {
    uint32_t bytes = 0;
    int32_t slen = 0;
    ns_rt_str_parts(str, &bytes, &slen);
    if (start < 0) start = 0;
    if (start > slen) start = slen;
    if (len < 0) len = 0;
    if (start + len > slen) len = slen - start;
    if (len == 0) return ns_rt_from_bytes("", 0);
    return ns_rt_from_bytes((const char *)ns_rt_ptr((int64_t)bytes + start), (int32_t)len);
}

int64_t ns_rt_unescape(int64_t str) {
    uint32_t bytes = 0;
    int32_t len = 0;
    ns_rt_str_parts(str, &bytes, &len);
    const uint8_t *s = len > 0 ? ns_rt_ptr((int64_t)bytes) : (const uint8_t *)"";
    uint8_t *tmp = (uint8_t *)malloc((size_t)len * 4 + 1);
    if (!tmp) abort();
    int32_t o = 0;
    for (int32_t i = 0; i < len; ++i) {
        if (s[i] != '\\' || i + 1 >= len) {
            tmp[o++] = s[i];
            continue;
        }
        ++i;
        switch (s[i]) {
        case 'n': tmp[o++] = '\n'; break;
        case 't': tmp[o++] = '\t'; break;
        case 'r': tmp[o++] = '\r'; break;
        case '0': tmp[o++] = '\0'; break;
        case '\\': tmp[o++] = '\\'; break;
        case '"': tmp[o++] = '"'; break;
        case '{': tmp[o++] = '{'; break;
        case 'u':
            if (i + 1 < len && s[i + 1] == '{') {
                i += 2;
                uint32_t cp = 0;
                while (i < len && s[i] != '}') {
                    unsigned char ch = s[i++];
                    cp <<= 4;
                    if (ch >= '0' && ch <= '9') cp |= (uint32_t)(ch - '0');
                    else if (ch >= 'a' && ch <= 'f') cp |= (uint32_t)(ch - 'a' + 10);
                    else if (ch >= 'A' && ch <= 'F') cp |= (uint32_t)(ch - 'A' + 10);
                }
                if (cp < 0x80u) {
                    tmp[o++] = (uint8_t)cp;
                } else if (cp < 0x800u) {
                    tmp[o++] = (uint8_t)(0xC0u | (cp >> 6));
                    tmp[o++] = (uint8_t)(0x80u | (cp & 0x3Fu));
                } else if (cp < 0x10000u) {
                    tmp[o++] = (uint8_t)(0xE0u | (cp >> 12));
                    tmp[o++] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
                    tmp[o++] = (uint8_t)(0x80u | (cp & 0x3Fu));
                } else {
                    tmp[o++] = (uint8_t)(0xF0u | (cp >> 18));
                    tmp[o++] = (uint8_t)(0x80u | ((cp >> 12) & 0x3Fu));
                    tmp[o++] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
                    tmp[o++] = (uint8_t)(0x80u | (cp & 0x3Fu));
                }
            } else {
                tmp[o++] = 'u';
            }
            break;
        default:
            tmp[o++] = s[i];
            break;
        }
    }
    int64_t out = ns_rt_from_bytes((const char *)tmp, o);
    free(tmp);
    return out;
}

int64_t ns_rt_utf8_len(int64_t str) {
    uint32_t bytes = 0;
    int32_t len = 0;
    ns_rt_str_parts(str, &bytes, &len);
    const uint8_t *s = len > 0 ? ns_rt_ptr((int64_t)bytes) : (const uint8_t *)"";
    int64_t n = 0;
    for (int32_t i = 0; i < len; ) {
        uint8_t c = s[i];
        if ((c & 0x80u) == 0) i += 1;
        else if ((c & 0xE0u) == 0xC0u) i += 2;
        else if ((c & 0xF0u) == 0xE0u) i += 3;
        else i += 4;
        if (i > len) break;
        n++;
    }
    return n;
}

int64_t ns_rt_itos(int64_t v) {
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%lld", (long long)v);
    return ns_rt_from_bytes(buf, n);
}

int64_t ns_rt_utos(int64_t v) {
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%llu", (unsigned long long)(uint64_t)v);
    return ns_rt_from_bytes(buf, n);
}

int64_t ns_rt_btos(int64_t v) {
    return v ? ns_rt_from_bytes("true", 4) : ns_rt_from_bytes("false", 5);
}

int64_t ns_rt_ftos(int64_t bits) {
    double x;
    memcpy(&x, &bits, 8);
    char buf[64];
    int n = snprintf(buf, sizeof(buf), "%.9g", x);
    return ns_rt_from_bytes(buf, n);
}

// A float inside a format string, as the interpreter prints it (ns_fmt.c):
// two decimals. `ftos` keeps its own round-trip precision.
int64_t ns_rt_fmtf(int64_t bits) {
    double x;
    memcpy(&x, &bits, 8);
    char buf[512];
    int n = snprintf(buf, sizeof(buf), "%.2f", x);
    if (n < 0) n = 0;
    if (n >= (int)sizeof(buf)) n = (int)sizeof(buf) - 1;
    return ns_rt_from_bytes(buf, n);
}

int64_t ns_rt_stof(int64_t str) {
    char *s = ns_rt_cstr(str);
    double x = strtod(s, NULL);
    free(s);
    int64_t bits = 0;
    memcpy(&bits, &x, 8);
    return bits;
}

static int64_t ns_rt_f64_unop(int64_t bits, double (*fn)(double)) {
    double x;
    memcpy(&x, &bits, 8);
    double y = fn(x);
    int64_t out = 0;
    memcpy(&out, &y, 8);
    return out;
}

int64_t ns_rt_fmod(int64_t a_bits, int64_t b_bits) {
    double a, b;
    memcpy(&a, &a_bits, 8);
    memcpy(&b, &b_bits, 8);
    double r = fmod(a, b);
    int64_t out = 0;
    memcpy(&out, &r, 8);
    return out;
}

int64_t ns_rt_fmodf(int64_t a_bits, int64_t b_bits) {
    float a, b;
    memcpy(&a, &a_bits, 4);
    memcpy(&b, &b_bits, 4);
    float r = fmodf(a, b);
    int64_t out = 0;
    memcpy(&out, &r, 4);
    return out;
}

int64_t ns_rt_sqrt(int64_t bits) { return ns_rt_f64_unop(bits, sqrt); }
int64_t ns_rt_sin(int64_t bits) { return ns_rt_f64_unop(bits, sin); }
int64_t ns_rt_cos(int64_t bits) { return ns_rt_f64_unop(bits, cos); }
int64_t ns_rt_tan(int64_t bits) { return ns_rt_f64_unop(bits, tan); }
int64_t ns_rt_asin(int64_t bits) { return ns_rt_f64_unop(bits, asin); }
int64_t ns_rt_acos(int64_t bits) { return ns_rt_f64_unop(bits, acos); }
int64_t ns_rt_math_floor(int64_t bits) { return ns_rt_f64_unop(bits, floor); }
int64_t ns_rt_ceil(int64_t bits) { return ns_rt_f64_unop(bits, ceil); }
// Native ns registers carry f32 as a zero-extended 32-bit word.
int64_t ns_rt_fp4_encode(int64_t word) { return ns_fp4_encode((uint32_t)word); }
int64_t ns_rt_fp4_decode(int64_t word) { return ns_fp4_decode((uint8_t)word); }
int64_t ns_rt_fp4_bits(int64_t word) { return word & 15; }
int64_t ns_rt_f32_bits(int64_t word) { return (uint32_t)word; }
int64_t ns_rt_f32_from_bits(int64_t word) { return (uint32_t)word; }
int64_t ns_rt_exp(int64_t bits) { return ns_rt_f64_unop(bits, exp); }
int64_t ns_rt_exp2(int64_t bits) { return ns_rt_f64_unop(bits, exp2); }
int64_t ns_rt_log2(int64_t bits) { return ns_rt_f64_unop(bits, log2); }

int64_t ns_rt_atan2(int64_t y_bits, int64_t x_bits) {
    double y, x;
    memcpy(&y, &y_bits, 8);
    memcpy(&x, &x_bits, 8);
    double r = atan2(y, x);
    int64_t out = 0;
    memcpy(&out, &r, 8);
    return out;
}

int64_t ns_rt_pow(int64_t x_bits, int64_t y_bits) {
    double x, y;
    memcpy(&x, &x_bits, 8);
    memcpy(&y, &y_bits, 8);
    double r = pow(x, y);
    int64_t out = 0;
    memcpy(&out, &r, 8);
    return out;
}

#define NS_RT_MAP_SET 1
#define NS_RT_MAP_STRKEY 2
#define NS_RT_MAP_SLOT 24

static uint64_t ns_rt_hash_bytes(const uint8_t *data, int32_t len) {
    uint64_t h = 1469598103934665603ULL;
    for (int32_t i = 0; i < len; ++i) {
        h ^= data[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static uint64_t ns_rt_hash_int(uint64_t n) {
    n ^= n >> 33;
    n *= 0xff51afd7ed558ccdULL;
    n ^= n >> 33;
    n *= 0xc4ceb9fe1a85ec53ULL;
    n ^= n >> 33;
    return n;
}

static uint64_t ns_rt_map_hash(int64_t map, int64_t key) {
    int32_t flags = (int32_t)ns_rt_load(map, 12, 4);
    if (flags & NS_RT_MAP_STRKEY) {
        uint32_t bytes = 0;
        int32_t len = 0;
        ns_rt_str_parts(key, &bytes, &len);
        return ns_rt_hash_bytes(len > 0 ? ns_rt_ptr((int64_t)bytes) : (const uint8_t *)"", len);
    }
    return ns_rt_hash_int((uint64_t)key);
}

static int ns_rt_map_keyeq(int64_t map, int64_t a, int64_t b) {
    int32_t flags = (int32_t)ns_rt_load(map, 12, 4);
    if (!(flags & NS_RT_MAP_STRKEY)) return a == b;
    uint32_t ab = 0, bb = 0;
    int32_t al = 0, bl = 0;
    ns_rt_str_parts(a, &ab, &al);
    ns_rt_str_parts(b, &bb, &bl);
    if (al != bl) return 0;
    if (al <= 0) return 1;
    return memcmp(ns_rt_ptr((int64_t)ab), ns_rt_ptr((int64_t)bb), (size_t)al) == 0;
}

static int64_t ns_rt_map_slot(int64_t map, int64_t idx) {
    return map + 16 + idx * NS_RT_MAP_SLOT;
}

static int64_t ns_rt_map_new_impl(int64_t cap, int64_t flags, int persist) {
    if (cap < 1) cap = 1;
    int64_t map = persist ? ns_rt_alloc_persist(16 + cap * NS_RT_MAP_SLOT)
                          : ns_rt_alloc(16 + cap * NS_RT_MAP_SLOT);
    ns_rt_store(map, 0, 0, 4);
    ns_rt_store(map, 4, 0, 4);
    ns_rt_store(map, 8, cap, 4);
    ns_rt_store(map, 12, flags, 4);
    return map;
}

int64_t ns_rt_map_new(int64_t cap, int64_t flags) {
    return ns_rt_map_new_impl(cap, flags, 0);
}

int64_t ns_rt_map_new_persist(int64_t cap, int64_t flags) {
    return ns_rt_map_new_impl(cap, flags, 1);
}

static int64_t ns_rt_map_probe(int64_t map, int64_t key, int64_t *insert_slot) {
    if (insert_slot) *insert_slot = 0;
    int32_t cap = (int32_t)ns_rt_load(map, 8, 4);
    if (cap <= 0) return 0;
    uint64_t h = ns_rt_map_hash(map, key);
    int32_t start = (int32_t)(h % (uint64_t)cap);
    int64_t reuse = 0;
    for (int32_t step = 0; step < cap; ++step) {
        int32_t index = (start + step) % cap;
        int64_t slot = ns_rt_map_slot(map, index);
        int32_t state = (int32_t)(uint8_t)ns_rt_load(slot, 0, -1);
        if (state == 0) {
            if (!reuse) reuse = slot;
            break;
        }
        if (state == 2) {
            if (!reuse) reuse = slot;
            continue;
        }
        int64_t sk = ns_rt_load(slot, 8, 8);
        if (ns_rt_map_keyeq(map, sk, key)) return slot;
    }
    if (insert_slot) *insert_slot = reuse;
    return 0;
}

int64_t ns_rt_map_get(int64_t map, int64_t key) {
    int64_t slot = ns_rt_map_probe(map, key, NULL);
    if (!slot) {
        fprintf(stderr, "ns_rt: dict key not found\n");
        abort();
    }
    return ns_rt_load(slot, 16, 8);
}

void ns_rt_map_set(int64_t map, int64_t key, int64_t val) {
    int64_t insert = 0;
    int64_t slot = ns_rt_map_probe(map, key, &insert);
    if (slot) {
        ns_rt_store(slot, 16, val, 8);
        return;
    }
    int32_t live = (int32_t)ns_rt_load(map, 4, 4);
    int32_t cap = (int32_t)ns_rt_load(map, 8, 4);
    if (!insert || live >= cap) {
        fprintf(stderr, "ns_rt: dict capacity exceeded\n");
        abort();
    }
    ns_rt_store(insert, 0, 1, 1);
    ns_rt_store(insert, 8, key, 8);
    ns_rt_store(insert, 16, val, 8);
    ns_rt_store(map, 4, live + 1, 4);
}

int64_t ns_rt_map_has(int64_t map, int64_t key) {
    return ns_rt_map_probe(map, key, NULL) != 0;
}

int64_t ns_rt_map_insert(int64_t map, int64_t key) {
    int64_t insert = 0;
    int64_t slot = ns_rt_map_probe(map, key, &insert);
    if (slot) return 0;
    int32_t live = (int32_t)ns_rt_load(map, 4, 4);
    int32_t cap = (int32_t)ns_rt_load(map, 8, 4);
    if (!insert || live >= cap) {
        fprintf(stderr, "ns_rt: set capacity exceeded\n");
        abort();
    }
    ns_rt_store(insert, 0, 1, 1);
    ns_rt_store(insert, 8, key, 8);
    ns_rt_store(map, 4, live + 1, 4);
    return 1;
}

int64_t ns_rt_map_remove(int64_t map, int64_t key) {
    int64_t slot = ns_rt_map_probe(map, key, NULL);
    if (!slot) return 0;
    ns_rt_store(slot, 0, 2, 1);
    int32_t live = (int32_t)ns_rt_load(map, 4, 4);
    if (live > 0) ns_rt_store(map, 4, live - 1, 4);
    return 1;
}

int64_t ns_rt_map_slot_live(int64_t map, int64_t idx) {
    int32_t cap = (int32_t)ns_rt_load(map, 8, 4);
    if (idx < 0 || idx >= cap) return 0;
    int64_t slot = ns_rt_map_slot(map, idx);
    return (int32_t)(uint8_t)ns_rt_load(slot, 0, -1) == 1;
}

int64_t ns_rt_map_slot_key(int64_t map, int64_t idx) {
    int64_t slot = ns_rt_map_slot(map, idx);
    return ns_rt_load(slot, 8, 8);
}

int64_t ns_rt_open(int64_t path, int64_t mode) {
    char *p = ns_rt_cstr(path);
    char *m = ns_rt_cstr(mode);
    FILE *f = ns_os_fopen(p, m);
    free(p);
    free(m);
    return (int64_t)(uintptr_t)f;
}

int64_t ns_rt_read(int64_t fd) {
    FILE *f = (FILE *)(uintptr_t)fd;
    if (!f) return ns_rt_from_bytes("", 0);
    long pos = ftell(f);
    int32_t requested = -1;
    if (pos >= 0 && fseek(f, 0, SEEK_END) == 0) {
        long end = ftell(f);
        if (end >= pos && fseek(f, pos, SEEK_SET) == 0) requested = (int32_t)(end - pos);
    } else if (pos >= 0) {
        fseek(f, pos, SEEK_SET);
    }
    if (requested >= 0) {
        char *buf = (char *)malloc((size_t)requested);
        if (!buf) abort();
        size_t n = requested > 0 ? fread(buf, 1, (size_t)requested, f) : 0;
        int64_t out = ns_rt_from_bytes(buf, (int32_t)n);
        free(buf);
        return out;
    }
    char chunk[4096];
    char *acc = NULL;
    size_t total = 0;
    for (;;) {
        size_t n = fread(chunk, 1, sizeof(chunk), f);
        if (n == 0) break;
        char *next = (char *)realloc(acc, total + n);
        if (!next) {
            free(acc);
            abort();
        }
        acc = next;
        memcpy(acc + total, chunk, n);
        total += n;
    }
    int64_t out = ns_rt_from_bytes(acc ? acc : "", (int32_t)total);
    free(acc);
    return out;
}

int64_t ns_rt_write(int64_t fd, int64_t buf) {
    FILE *f = (FILE *)(uintptr_t)fd;
    uint32_t bytes = 0;
    int32_t len = 0;
    ns_rt_str_parts(buf, &bytes, &len);
    if (!f || len <= 0) return 0;
    size_t n = fwrite(ns_rt_ptr((int64_t)bytes), (size_t)len, 1, f);
    return (int64_t)n;
}

void ns_rt_close(int64_t fd) {
    FILE *f = (FILE *)(uintptr_t)fd;
    if (f) fclose(f);
}

/* Type tags match include/ns_type.h ns_value_type for primitive members. */
#define NS_RT_T_I8 5
#define NS_RT_T_U8 6
#define NS_RT_T_I16 7
#define NS_RT_T_U16 8
#define NS_RT_T_I32 9
#define NS_RT_T_U32 10
#define NS_RT_T_I64 11
#define NS_RT_T_U64 12
#define NS_RT_T_F32 13
#define NS_RT_T_F64 14
#define NS_RT_T_BOOL 15
#define NS_RT_T_FP4 28

int64_t ns_rt_union_new(int64_t tag, int64_t payload) {
    int64_t u = ns_rt_alloc(16);
    ns_rt_store(u, 0, tag, 4);
    ns_rt_store(u, 8, payload, 8);
    return u;
}

int64_t ns_rt_union_new_persist(int64_t tag, int64_t payload) {
    int64_t u = ns_rt_alloc_persist(16);
    ns_rt_store(u, 0, tag, 4);
    ns_rt_store(u, 8, payload, 8);
    return u;
}

static int ns_rt_is_int_tag(int32_t tag) {
    return tag >= NS_RT_T_I8 && tag <= NS_RT_T_U64;
}

static int ns_rt_is_float_tag(int32_t tag) {
    return tag == NS_RT_T_F32 || tag == NS_RT_T_F64;
}

static double ns_rt_payload_as_double(int32_t tag, int64_t payload) {
    if (tag == NS_RT_T_F64) {
        double d;
        memcpy(&d, &payload, 8);
        return d;
    }
    if (tag == NS_RT_T_F32) {
        uint32_t bits = (uint32_t)payload;
        float f;
        memcpy(&f, &bits, 4);
        return (double)f;
    }
    if (tag == NS_RT_T_BOOL) return payload ? 1.0 : 0.0;
    if (tag == NS_RT_T_U8 || tag == NS_RT_T_U16 || tag == NS_RT_T_U32) {
        return (double)(uint32_t)payload;
    }
    if (tag == NS_RT_T_U64) return (double)(uint64_t)payload;
    return (double)payload;
}

int64_t ns_rt_union_as(int64_t u, int64_t want_tag) {
    int32_t tag = (int32_t)ns_rt_load(u, 0, 4);
    int64_t payload = ns_rt_load(u, 8, 8);
    int32_t want = (int32_t)want_tag;
    if (tag == want) return payload;
    if (tag == NS_RT_T_FP4 && want == NS_RT_T_F32) return ns_fp4_decode((uint8_t)payload);
    if (tag == NS_RT_T_F32 && want == NS_RT_T_FP4) return ns_fp4_encode((uint32_t)payload);
    if ((ns_rt_is_int_tag(tag) || ns_rt_is_float_tag(tag) || tag == NS_RT_T_BOOL) &&
        (ns_rt_is_int_tag(want) || ns_rt_is_float_tag(want) || want == NS_RT_T_BOOL)) {
        double d = ns_rt_payload_as_double(tag, payload);
        if (want == NS_RT_T_F64) {
            int64_t bits;
            memcpy(&bits, &d, 8);
            return bits;
        }
        if (want == NS_RT_T_F32) {
            float f = (float)d;
            uint32_t bits = 0;
            memcpy(&bits, &f, 4);
            return (int64_t)bits;
        }
        if (want == NS_RT_T_BOOL) return d != 0.0 ? 1 : 0;
        if (want == NS_RT_T_U64) return (int64_t)(uint64_t)d;
        return (int64_t)d;
    }
    return payload;
}

/* ── shader host execution ─────────────────────────────────────────────────
 * A compute fn a program calls directly runs one invocation at a time on the
 * CPU, reading the image, root words and invocation coordinate bound here,
 * exactly as the interpreter's shader_host_* intrinsics do (ns_shader.c).
 * Textures are f32 arrays of four components per texel. */
#define NS_RT_SHADER_ROOT_WORDS 1024

static struct {
    float *read, *write, *write_secondary;
    float *buffers[32];
    uint32_t *packed[32];
    int64_t buffer_lengths[32];
    int32_t width, height;
    float root[NS_RT_SHADER_ROOT_WORDS];
    int32_t global_id[3];
    int bound;
} ns_rt_shader;

static float *ns_rt_f32_array(int64_t arr, int64_t *length) {
    *length = 0;
    if (arr <= 0) return NULL;
    *length = ns_rt_load(arr, 4, 4);
    int64_t data = ns_rt_load(arr, 0, -4);
    return data > 0 ? (float *)(void *)ns_rt_ptr(data) : NULL;
}

int64_t ns_rt_shader_host_buffer(int64_t slot, int64_t array) {
    int64_t length = 0;
    float *values = ns_rt_f32_array(array, &length);
    if (slot < 0 || slot >= 32 || !values) return 0;
    ns_rt_shader.buffers[slot] = values;
    ns_rt_shader.packed[slot] = NULL;
    ns_rt_shader.buffer_lengths[slot] = length;
    return 1;
}

uint32_t ns_rt_widen_storage16(uint16_t bits, int bfloat) {
    uint32_t word;
    if (bfloat) {
        word = (uint32_t)bits << 16;
    } else {
        uint32_t sign = ((uint32_t)bits & 0x8000u) << 16;
        uint32_t exponent = (bits >> 10) & 31u;
        uint32_t fraction = bits & 1023u;
        if (exponent == 0 && fraction) {
            exponent = 113;
            while (fraction < 1024u) {
                fraction <<= 1;
                exponent--;
            }
        } else if (exponent == 31) {
            exponent = 255;
        } else if (exponent > 0) {
            exponent += 112;
        }
        word = sign | (exponent << 23) | ((fraction & 1023u) << 13);
    }
    return (word & 0x7fffffffu) > 0x7f800000u ? 0x7fc00000u : word;
}

int64_t ns_rt_shader_host_buffer_u32(int64_t slot, int64_t array) {
    if (slot < 0 || slot >= 32 || array <= 0) return 0;
    int64_t data = ns_rt_load(array, 0, -4);
    if (data <= 0) return 0;
    ns_rt_shader.buffers[slot] = NULL;
    ns_rt_shader.packed[slot] = (uint32_t *)(void *)ns_rt_ptr(data);
    ns_rt_shader.buffer_lengths[slot] = ns_rt_load(array, 4, 4);
    return 1;
}

static int64_t ns_rt_shader_buffer_16(int64_t slot, int64_t index, int bfloat) {
    if (slot < 0 || slot >= 32 || index < 0 || !ns_rt_shader.packed[slot] ||
        index / 2 >= ns_rt_shader.buffer_lengths[slot]) return 0;
    uint32_t word = ns_rt_shader.packed[slot][index / 2];
    return ns_rt_widen_storage16((uint16_t)(word >> ((index & 1) * 16)), bfloat);
}

int64_t ns_rt_shader_buffer_f16(int64_t slot, int64_t index) {
    return ns_rt_shader_buffer_16(slot, index, 0);
}

int64_t ns_rt_shader_buffer_bf16(int64_t slot, int64_t index) {
    return ns_rt_shader_buffer_16(slot, index, 1);
}

int64_t ns_rt_shader_buffer_fp4(int64_t slot, int64_t index) {
    if (slot < 0 || slot >= 32 || index < 0 || !ns_rt_shader.packed[slot] ||
        index / 8 >= ns_rt_shader.buffer_lengths[slot]) return 0;
    uint32_t word = ns_rt_shader.packed[slot][index / 8];
    return ns_fp4_decode((uint8_t)((word >> ((index & 7) * 4)) & 15u));
}

int64_t ns_rt_shader_buffer_i32(int64_t slot, int64_t index) {
    return (int32_t)ns_rt_shader_buffer_f32(slot, index);
}

void ns_rt_shader_buffer_store_i32(int64_t slot, int64_t index, int64_t value) {
    ns_rt_shader_buffer_store_f32(slot, index, value);
}

int64_t ns_rt_shader_buffer_f32(int64_t slot, int64_t index) {
    if (slot < 0 || slot >= 32 || index < 0 || index >= ns_rt_shader.buffer_lengths[slot]) return 0;
    if (ns_rt_shader.packed[slot]) return ns_rt_shader.packed[slot][index];
    uint32_t bits = 0;
    if (ns_rt_shader.buffers[slot]) memcpy(&bits, &ns_rt_shader.buffers[slot][index], sizeof(bits));
    return bits;
}

void ns_rt_shader_buffer_store_f32(int64_t slot, int64_t index, int64_t bits) {
    if (slot < 0 || slot >= 32 || index < 0 || index >= ns_rt_shader.buffer_lengths[slot]) return;
    uint32_t word = (uint32_t)bits;
    if (ns_rt_shader.packed[slot]) ns_rt_shader.packed[slot][index] = word;
    else if (ns_rt_shader.buffers[slot]) memcpy(&ns_rt_shader.buffers[slot][index], &word, sizeof(word));
}

int64_t ns_rt_shader_host_bind(int64_t read, int64_t write, int64_t width, int64_t height) {
    int64_t read_len = 0, write_len = 0;
    float *r = ns_rt_f32_array(read, &read_len);
    float *w = ns_rt_f32_array(write, &write_len);
    int64_t texels = (width > 0 ? width : 0) * (height > 0 ? height : 0);
    int ok = r && w && width > 0 && height > 0 && read_len >= texels * 4 && write_len >= texels * 4;
    if (ok) {
        ns_rt_shader.read = r;
        ns_rt_shader.write = w;
        ns_rt_shader.write_secondary = NULL;
        ns_rt_shader.width = (int32_t)width;
        ns_rt_shader.height = (int32_t)height;
        ns_rt_shader.bound = 1;
    }
    return ok;
}

int64_t ns_rt_shader_host_bind_secondary(int64_t write) {
    int64_t len = 0;
    float *w = ns_rt_f32_array(write, &len);
    int64_t texels = (int64_t)ns_rt_shader.width * ns_rt_shader.height;
    int ok = ns_rt_shader.bound && w && len >= texels * 4;
    if (ok) ns_rt_shader.write_secondary = w;
    return ok;
}

int64_t ns_rt_shader_host_root(int64_t words) {
    int64_t len = 0;
    float *w = ns_rt_f32_array(words, &len);
    if (!w || len <= 0) return 0;
    int64_t taken = len < NS_RT_SHADER_ROOT_WORDS ? len : NS_RT_SHADER_ROOT_WORDS;
    memset(ns_rt_shader.root, 0, sizeof(ns_rt_shader.root));
    memcpy(ns_rt_shader.root, w, (size_t)taken * sizeof(float));
    return 1;
}

void ns_rt_shader_host_invocation(int64_t x, int64_t y, int64_t z) {
    ns_rt_shader.global_id[0] = (int32_t)x;
    ns_rt_shader.global_id[1] = (int32_t)y;
    ns_rt_shader.global_id[2] = (int32_t)z;
}

void ns_rt_shader_host_swap(void) {
    float *read = ns_rt_shader.read;
    ns_rt_shader.read = ns_rt_shader.write;
    ns_rt_shader.write = read;
}

void ns_rt_shader_host_release(void) {
    memset(&ns_rt_shader, 0, sizeof(ns_rt_shader));
}

int64_t ns_rt_shader_global_id(int64_t axis) {
    return axis >= 0 && axis < 3 ? ns_rt_shader.global_id[axis] : 0;
}

int64_t ns_rt_shader_root_f32(int64_t index) {
    float word = index >= 0 && index < NS_RT_SHADER_ROOT_WORDS ? ns_rt_shader.root[index] : 0.0f;
    uint32_t bits;
    memcpy(&bits, &word, 4);
    return (int64_t)bits;
}

static int32_t ns_rt_shader_texel(int64_t x, int64_t y) {
    if (!ns_rt_shader.bound) {
        fprintf(stderr, "shader: texture intrinsics need shader_host_bind outside a transpiled shader.\n");
        abort();
    }
    if (x < 0 || y < 0 || x >= ns_rt_shader.width || y >= ns_rt_shader.height) return -1;
    return (int32_t)((y * ns_rt_shader.width + x) * 4);
}

// A float4 is four f32 fields in declaration order.
int64_t ns_rt_shader_read_texture(int64_t x, int64_t y) {
    int32_t texel = ns_rt_shader_texel(x, y);
    int64_t out = ns_rt_alloc(16);
    float *dst = (float *)(void *)ns_rt_ptr(out);
    for (int i = 0; i < 4; ++i) dst[i] = texel >= 0 ? ns_rt_shader.read[texel + i] : 0.0f;
    return out;
}

int64_t ns_rt_shader_read_texture_width(void) {
    return ns_rt_shader.bound ? ns_rt_shader.width : 0;
}

int64_t ns_rt_shader_read_texture_height(void) {
    return ns_rt_shader.bound ? ns_rt_shader.height : 0;
}

int64_t ns_rt_shader_buffer_atomic_add_i32(int64_t slot, int64_t index, int64_t value) {
    if (slot < 0 || slot >= 32 || index < 0) return 0;
    if (!ns_rt_shader.packed[slot] || index >= ns_rt_shader.buffer_lengths[slot]) return 0;
    int32_t *cell = (int32_t *)(void *)&ns_rt_shader.packed[slot][index];
    int32_t old = *cell;
    *cell = old + (int32_t)value;
    return old;
}

void ns_rt_shader_write_texture(int64_t x, int64_t y, int64_t color, int64_t secondary) {
    int32_t texel = ns_rt_shader_texel(x, y);
    float *destination = secondary ? ns_rt_shader.write_secondary : ns_rt_shader.write;
    if (!destination) {
        fprintf(stderr, "shader: secondary write texture is not bound.\n");
        abort();
    }
    if (texel < 0) return;
    const float *src = (const float *)(const void *)ns_rt_ptr(color);
    for (int i = 0; i < 4; ++i) destination[texel + i] = src[i];
}

// FNV-1a 64 over the string's bytes, as ns_shader_source_hash.
int64_t ns_rt_shader_source_hash(int64_t str) {
    return ns_rt_str_hash(str);
}

int64_t ns_rt_str_hash(int64_t str) {
    uint32_t bytes = 0;
    int32_t len = 0;
    ns_rt_str_parts(str, &bytes, &len);
    uint64_t hash = 14695981039346656037ull;
    const uint8_t *p = len > 0 ? ns_rt_ptr((int64_t)bytes) : NULL;
    for (int32_t i = 0; i < len; ++i) {
        hash ^= (uint64_t)p[i];
        hash *= 1099511628211ull;
    }
    return (int64_t)hash;
}

void ns_rt_shader_unsupported(int64_t name) {
    char *text = ns_rt_cstr(name);
    fprintf(stderr, "shader: %s has no CPU implementation; it only runs inside a transpiled shader.\n", text);
    free(text);
    abort();
}

/* A str crosses into native code as a malloc'd, NUL-terminated copy. The call
 * site releases it with ns_rt_free_cstr once the callee returns, so a library
 * that keeps the text past the call copies it. */
int64_t ns_rt_to_cstr(int64_t str) {
    return (int64_t)(uintptr_t)ns_rt_cstr(str);
}

void ns_rt_free_cstr(int64_t ptr) {
    free((void *)(uintptr_t)ptr);
}

int64_t ns_rt_from_cstr(int64_t ptr) {
    const char *s = (const char *)(uintptr_t)ptr;
    return ns_rt_from_bytes(s, s ? (int32_t)strlen(s) : 0);
}

int64_t ns_rt_native_ptr(int64_t addr) {
    if (addr <= 0) return 0;
    return (int64_t)(uintptr_t)ns_rt_ptr(addr);
}

/* Native code reads an ns array as a bare buffer, so an array argument crosses
 * the ffi boundary as the address of its payload, not of its header. */
int64_t ns_rt_array_ptr(int64_t arr) {
    if (arr <= 0) return 0;
    int64_t data = ns_rt_load(arr, 0, -4);
    if (data <= 0) return 0;
    return (int64_t)(uintptr_t)ns_rt_ptr(data);
}

// An SDK record has native field offsets. A script-created record holds
// array handles there, while a native ref already contains C pointers.
// Copy only when a conversion is needed, sharing one box across fields.
int64_t ns_rt_ffi_array_field(int64_t src, int64_t box, int64_t size, int64_t offset) {
    ns_rt_heap *h = ns_rt_heap_current();
    if (src <= 0 || (uint64_t)src >= h->cap || size < 8 || offset < 0 || offset > size - 8) return box;
    int64_t array = ns_rt_load(src, offset, 8);
    if (array <= 0 || (uint64_t)array >= h->cap) return box;
    if (box == src) box = ns_rt_clone(src, size);
    ns_rt_store(box, offset, ns_rt_array_ptr(array), 8);
    return box;
}

#define NS_RT_CB_FN(i) \
static void ns_rt_cb_fn##i(void *arg) { \
    int64_t (*fn)(int64_t, int64_t) = (int64_t (*)(int64_t, int64_t))(uintptr_t)ns_rt_cb_slot[i].code; \
    if (fn) fn(ns_rt_cb_slot[i].env, (int64_t)(uintptr_t)arg); \
}
NS_RT_CB_FN(0)  NS_RT_CB_FN(1)  NS_RT_CB_FN(2)  NS_RT_CB_FN(3)
NS_RT_CB_FN(4)  NS_RT_CB_FN(5)  NS_RT_CB_FN(6)  NS_RT_CB_FN(7)
NS_RT_CB_FN(8)  NS_RT_CB_FN(9)  NS_RT_CB_FN(10) NS_RT_CB_FN(11)
NS_RT_CB_FN(12) NS_RT_CB_FN(13) NS_RT_CB_FN(14) NS_RT_CB_FN(15)
NS_RT_CB_FN(16) NS_RT_CB_FN(17) NS_RT_CB_FN(18) NS_RT_CB_FN(19)
NS_RT_CB_FN(20) NS_RT_CB_FN(21) NS_RT_CB_FN(22) NS_RT_CB_FN(23)
NS_RT_CB_FN(24) NS_RT_CB_FN(25) NS_RT_CB_FN(26) NS_RT_CB_FN(27)
NS_RT_CB_FN(28) NS_RT_CB_FN(29) NS_RT_CB_FN(30) NS_RT_CB_FN(31)
NS_RT_CB_FN(32) NS_RT_CB_FN(33) NS_RT_CB_FN(34) NS_RT_CB_FN(35)
NS_RT_CB_FN(36) NS_RT_CB_FN(37) NS_RT_CB_FN(38) NS_RT_CB_FN(39)
NS_RT_CB_FN(40) NS_RT_CB_FN(41) NS_RT_CB_FN(42) NS_RT_CB_FN(43)
NS_RT_CB_FN(44) NS_RT_CB_FN(45) NS_RT_CB_FN(46) NS_RT_CB_FN(47)
NS_RT_CB_FN(48) NS_RT_CB_FN(49) NS_RT_CB_FN(50) NS_RT_CB_FN(51)
NS_RT_CB_FN(52) NS_RT_CB_FN(53) NS_RT_CB_FN(54) NS_RT_CB_FN(55)
NS_RT_CB_FN(56) NS_RT_CB_FN(57) NS_RT_CB_FN(58) NS_RT_CB_FN(59)
NS_RT_CB_FN(60) NS_RT_CB_FN(61) NS_RT_CB_FN(62) NS_RT_CB_FN(63)
NS_RT_CB_FN(64) NS_RT_CB_FN(65) NS_RT_CB_FN(66) NS_RT_CB_FN(67)
NS_RT_CB_FN(68) NS_RT_CB_FN(69) NS_RT_CB_FN(70) NS_RT_CB_FN(71)
NS_RT_CB_FN(72) NS_RT_CB_FN(73) NS_RT_CB_FN(74) NS_RT_CB_FN(75)
NS_RT_CB_FN(76) NS_RT_CB_FN(77) NS_RT_CB_FN(78) NS_RT_CB_FN(79)
NS_RT_CB_FN(80) NS_RT_CB_FN(81) NS_RT_CB_FN(82) NS_RT_CB_FN(83)
NS_RT_CB_FN(84) NS_RT_CB_FN(85) NS_RT_CB_FN(86) NS_RT_CB_FN(87)
NS_RT_CB_FN(88) NS_RT_CB_FN(89) NS_RT_CB_FN(90) NS_RT_CB_FN(91)
NS_RT_CB_FN(92) NS_RT_CB_FN(93) NS_RT_CB_FN(94) NS_RT_CB_FN(95)
NS_RT_CB_FN(96) NS_RT_CB_FN(97) NS_RT_CB_FN(98) NS_RT_CB_FN(99)
NS_RT_CB_FN(100) NS_RT_CB_FN(101) NS_RT_CB_FN(102) NS_RT_CB_FN(103)
NS_RT_CB_FN(104) NS_RT_CB_FN(105) NS_RT_CB_FN(106) NS_RT_CB_FN(107)
NS_RT_CB_FN(108) NS_RT_CB_FN(109) NS_RT_CB_FN(110) NS_RT_CB_FN(111)
NS_RT_CB_FN(112) NS_RT_CB_FN(113) NS_RT_CB_FN(114) NS_RT_CB_FN(115)
NS_RT_CB_FN(116) NS_RT_CB_FN(117) NS_RT_CB_FN(118) NS_RT_CB_FN(119)
NS_RT_CB_FN(120) NS_RT_CB_FN(121) NS_RT_CB_FN(122) NS_RT_CB_FN(123)
NS_RT_CB_FN(124) NS_RT_CB_FN(125) NS_RT_CB_FN(126) NS_RT_CB_FN(127)
#undef NS_RT_CB_FN

static void (*const ns_rt_cb_fns[NS_RT_CB_MAX])(void *) = {
    ns_rt_cb_fn0,  ns_rt_cb_fn1,  ns_rt_cb_fn2,  ns_rt_cb_fn3,
    ns_rt_cb_fn4,  ns_rt_cb_fn5,  ns_rt_cb_fn6,  ns_rt_cb_fn7,
    ns_rt_cb_fn8,  ns_rt_cb_fn9,  ns_rt_cb_fn10, ns_rt_cb_fn11,
    ns_rt_cb_fn12, ns_rt_cb_fn13, ns_rt_cb_fn14, ns_rt_cb_fn15,
    ns_rt_cb_fn16, ns_rt_cb_fn17, ns_rt_cb_fn18, ns_rt_cb_fn19,
    ns_rt_cb_fn20, ns_rt_cb_fn21, ns_rt_cb_fn22, ns_rt_cb_fn23,
    ns_rt_cb_fn24, ns_rt_cb_fn25, ns_rt_cb_fn26, ns_rt_cb_fn27,
    ns_rt_cb_fn28, ns_rt_cb_fn29, ns_rt_cb_fn30, ns_rt_cb_fn31,
    ns_rt_cb_fn32, ns_rt_cb_fn33, ns_rt_cb_fn34, ns_rt_cb_fn35,
    ns_rt_cb_fn36, ns_rt_cb_fn37, ns_rt_cb_fn38, ns_rt_cb_fn39,
    ns_rt_cb_fn40, ns_rt_cb_fn41, ns_rt_cb_fn42, ns_rt_cb_fn43,
    ns_rt_cb_fn44, ns_rt_cb_fn45, ns_rt_cb_fn46, ns_rt_cb_fn47,
    ns_rt_cb_fn48, ns_rt_cb_fn49, ns_rt_cb_fn50, ns_rt_cb_fn51,
    ns_rt_cb_fn52, ns_rt_cb_fn53, ns_rt_cb_fn54, ns_rt_cb_fn55,
    ns_rt_cb_fn56, ns_rt_cb_fn57, ns_rt_cb_fn58, ns_rt_cb_fn59,
    ns_rt_cb_fn60, ns_rt_cb_fn61, ns_rt_cb_fn62, ns_rt_cb_fn63,
    ns_rt_cb_fn64, ns_rt_cb_fn65, ns_rt_cb_fn66, ns_rt_cb_fn67,
    ns_rt_cb_fn68, ns_rt_cb_fn69, ns_rt_cb_fn70, ns_rt_cb_fn71,
    ns_rt_cb_fn72, ns_rt_cb_fn73, ns_rt_cb_fn74, ns_rt_cb_fn75,
    ns_rt_cb_fn76, ns_rt_cb_fn77, ns_rt_cb_fn78, ns_rt_cb_fn79,
    ns_rt_cb_fn80, ns_rt_cb_fn81, ns_rt_cb_fn82, ns_rt_cb_fn83,
    ns_rt_cb_fn84, ns_rt_cb_fn85, ns_rt_cb_fn86, ns_rt_cb_fn87,
    ns_rt_cb_fn88, ns_rt_cb_fn89, ns_rt_cb_fn90, ns_rt_cb_fn91,
    ns_rt_cb_fn92, ns_rt_cb_fn93, ns_rt_cb_fn94, ns_rt_cb_fn95,
    ns_rt_cb_fn96, ns_rt_cb_fn97, ns_rt_cb_fn98, ns_rt_cb_fn99,
    ns_rt_cb_fn100, ns_rt_cb_fn101, ns_rt_cb_fn102, ns_rt_cb_fn103,
    ns_rt_cb_fn104, ns_rt_cb_fn105, ns_rt_cb_fn106, ns_rt_cb_fn107,
    ns_rt_cb_fn108, ns_rt_cb_fn109, ns_rt_cb_fn110, ns_rt_cb_fn111,
    ns_rt_cb_fn112, ns_rt_cb_fn113, ns_rt_cb_fn114, ns_rt_cb_fn115,
    ns_rt_cb_fn116, ns_rt_cb_fn117, ns_rt_cb_fn118, ns_rt_cb_fn119,
    ns_rt_cb_fn120, ns_rt_cb_fn121, ns_rt_cb_fn122, ns_rt_cb_fn123,
    ns_rt_cb_fn124, ns_rt_cb_fn125, ns_rt_cb_fn126, ns_rt_cb_fn127,
};

int64_t ns_rt_callback(int64_t fnval) {
    if (fnval <= 0) return 0;
    for (int i = 0; i < NS_RT_CB_MAX; ++i) {
        if (ns_rt_cb_slot[i].code == 0) {
            ns_rt_cb_slot[i].code = ns_rt_load(fnval, 0, 8);
            ns_rt_cb_slot[i].env = fnval;
            return (int64_t)(uintptr_t)ns_rt_cb_fns[i];
        }
    }
    fprintf(stderr, "ns_rt: too many native callbacks\n");
    abort();
}

void ns_rt_callback_release(int64_t trampoline) {
    if (trampoline == 0) return;
    void (*target)(void *) = (void (*)(void *))(uintptr_t)trampoline;
    for (int i = 0; i < NS_RT_CB_MAX; ++i) {
        if (ns_rt_cb_fns[i] == target) {
            ns_rt_cb_slot[i].code = 0;
            ns_rt_cb_slot[i].env = 0;
            return;
        }
    }
}

int64_t ns_rt_queue_main(void) { return 0; }
int64_t ns_rt_queue_worker(void) { return 1; }
int64_t ns_rt_queue_idle(void) { return 2; }

typedef int64_t (*ns_rt_fn0)(void);
typedef int64_t (*ns_rt_fn1)(int64_t);
typedef int64_t (*ns_rt_fn2)(int64_t, int64_t);
typedef int64_t (*ns_rt_fn3)(int64_t, int64_t, int64_t);
typedef int64_t (*ns_rt_fn4)(int64_t, int64_t, int64_t, int64_t);
typedef int64_t (*ns_rt_fn5)(int64_t, int64_t, int64_t, int64_t, int64_t);

typedef struct ns_rt_task {
    void *fn;
    int64_t env;
    int64_t args[4];
    int32_t nargs;
    int32_t queue;
    int32_t returns;
    ns_rt_heap *heap;
    ns_rt_arena *hold_arena;
    ns_rt_pos hold_pos;
    int has_hold;
    _Atomic int32_t state;
    _Atomic int32_t cancel;
    int64_t result;
#ifdef _WIN32
    CRITICAL_SECTION mu;
    CONDITION_VARIABLE cv;
#else
    pthread_mutex_t mu;
    pthread_cond_t cv;
#endif
    int32_t slot;
    struct ns_rt_task *pool_next;
} ns_rt_task;

#ifdef _WIN32
#define ns_rt_task_lock(t) EnterCriticalSection(&(t)->mu)
#define ns_rt_task_unlock(t) LeaveCriticalSection(&(t)->mu)
#define ns_rt_task_wait_cv(t) SleepConditionVariableCS(&(t)->cv, &(t)->mu, INFINITE)
#define ns_rt_task_signal(t) WakeAllConditionVariable(&(t)->cv)
#else
#define ns_rt_task_lock(t) pthread_mutex_lock(&(t)->mu)
#define ns_rt_task_unlock(t) pthread_mutex_unlock(&(t)->mu)
#define ns_rt_task_wait_cv(t) pthread_cond_wait(&(t)->cv, &(t)->mu)
#define ns_rt_task_signal(t) pthread_cond_broadcast(&(t)->cv)
#endif

static ns_rt_tls ns_rt_task *ns_rt_task_self = NULL;
static void ns_rt_task_put(ns_rt_task *t);

static int64_t ns_rt_task_invoke(ns_rt_task *t) {
    if (t->cancel) return 0;
    int64_t r = 0;
    if (t->env) {
        switch (t->nargs) {
        case 0: r = ((ns_rt_fn1)t->fn)(t->env); break;
        case 1: r = ((ns_rt_fn2)t->fn)(t->env, t->args[0]); break;
        case 2: r = ((ns_rt_fn3)t->fn)(t->env, t->args[0], t->args[1]); break;
        case 3: r = ((ns_rt_fn4)t->fn)(t->env, t->args[0], t->args[1], t->args[2]); break;
        default: r = ((ns_rt_fn5)t->fn)(t->env, t->args[0], t->args[1], t->args[2], t->args[3]); break;
        }
    } else {
        switch (t->nargs) {
        case 0: r = ((ns_rt_fn0)t->fn)(); break;
        case 1: r = ((ns_rt_fn1)t->fn)(t->args[0]); break;
        case 2: r = ((ns_rt_fn2)t->fn)(t->args[0], t->args[1]); break;
        case 3: r = ((ns_rt_fn3)t->fn)(t->args[0], t->args[1], t->args[2]); break;
        default: r = ((ns_rt_fn4)t->fn)(t->args[0], t->args[1], t->args[2], t->args[3]); break;
        }
    }
    return r;
}

// Heap lock held for both.
static void ns_rt_arena_hold_update_locked(ns_rt_arena *a) {
    ns_rt_pos max = {0, 0};
    for (int32_t i = 0; i < a->hold_n; ++i) {
        if (ns_rt_pos_gt(a->holds[i], max)) max = a->holds[i];
    }
    atomic_store_explicit(&a->top_hold, ns_rt_pos_pack(max), memory_order_release);
    atomic_store_explicit(&a->hold_count, a->hold_n, memory_order_release);
}

static void ns_rt_hold_add(ns_rt_task *t, ns_rt_arena *parent) {
    t->hold_arena = NULL;
    t->has_hold = 0;
    if (!parent || !parent->top) return;
    if (parent->hold_n >= NS_RT_HOLD_MAX) {
        // Too many tasks at once to track: pin the parent's current slabs.
        for (ns_rt_slab *s = parent->top; s; s = s->prev) {
            if (s->used > s->floor) s->floor = s->used;
        }
        return;
    }
    ns_rt_pos pos = { .order = parent->top->order, .offset = parent->top->used };
    parent->holds[parent->hold_n++] = pos;
    parent->refs++;
    t->hold_arena = parent;
    t->hold_pos = pos;
    t->has_hold = 1;
    ns_rt_arena_hold_update_locked(parent);
}

// Heap lock held.
static void ns_rt_hold_remove_locked(ns_rt_task *t) {
    if (!t->has_hold || !t->hold_arena) return;
    ns_rt_arena *p = t->hold_arena;
    ns_rt_heap *h = p->heap ? p->heap : &ns_rt_default_heap;
    uint32_t epoch = atomic_load_explicit(&h->epoch, memory_order_relaxed);
    if (p->epoch == epoch) {
        for (int32_t i = 0; i < p->hold_n; ++i) {
            if (p->holds[i].order == t->hold_pos.order && p->holds[i].offset == t->hold_pos.offset) {
                p->holds[i] = p->holds[--p->hold_n];
                break;
            }
        }
        ns_rt_arena_hold_update_locked(p);
    }
    t->hold_arena = NULL;
    t->has_hold = 0;
    if (--p->refs <= 0) ns_rt_arena_destroy_locked(p);
}

// A thread task has run to its end. If it returns a value that lives inside
// its own scratch arena, detach those slabs as persistent so the awaiting
// thread can read it safely; otherwise recycle all clean worker slabs.
static void ns_rt_task_release(ns_rt_task *t, int64_t result) {
    ns_rt_heap *h = t->heap ? t->heap : &ns_rt_default_heap;
    ns_rt_arena *worker = ns_rt_tls_arena;
    ns_rt_tls_arena = NULL;
#ifndef _WIN32
    if (ns_rt_arena_key_ready && h->is_default) pthread_setspecific(ns_rt_arena_key, NULL);
#endif
    ns_rt_heap_lock();
    uint32_t epoch = atomic_load_explicit(&h->epoch, memory_order_relaxed);
    if (worker && worker->heap == h && worker->epoch == epoch) {
        if (t->returns && result > 0 && (uint64_t)result < (uint64_t)h->cap && !ns_rt_is_persist_h(h, result)) {
            ns_rt_slab *rs = ns_rt_slab_of_h(h, (uint32_t)result);
            if (rs && rs->kind == NS_RT_SLAB_SCRATCH && rs->owner == worker) {
                for (ns_rt_slab *s = worker->top; s; s = s->prev) {
                    if (s->used > s->floor) s->floor = s->used;
                }
            }
        }
    }
    ns_rt_hold_remove_locked(t);
    if (worker && --worker->refs <= 0) ns_rt_arena_destroy_locked(worker);
    if (!h->is_default) {
        t->heap = NULL;
        if (--h->refs <= 0) ns_rt_heap_free_locked(h);
    }
    ns_rt_heap_unlock();
}

static void ns_rt_task_finish(ns_rt_task *t, int64_t result, int cancelled) {
    ns_rt_task_lock(t);
    t->result = cancelled ? 0 : result;
    t->state = cancelled || t->cancel ? 3 : 2;
    ns_rt_task_signal(t);
    ns_rt_task_unlock(t);
}

static void ns_rt_task_run_one(ns_rt_task *t) {
    ns_rt_heap *prev_heap = ns_rt_tls_heap;
    ns_rt_arena *prev_arena = ns_rt_tls_arena;
    ns_rt_tls_heap = t->heap;
    ns_rt_tls_arena = NULL;
    ns_rt_task_self = t;
    t->state = 1;
    int64_t r = ns_rt_task_invoke(t);
    ns_rt_task_release(t, r);
    ns_rt_tls_heap = prev_heap;
    ns_rt_tls_arena = prev_arena;
    ns_rt_task_finish(t, r, t->cancel);
    ns_rt_task_self = NULL;
    ns_rt_task_put(t);
}

// Deadlock-free elastic worker pool: whenever pending tasks exceed idle
// workers an extra thread is spawned, so nested dispatch/await or blocking I/O
// can never starve. Excess threads exit after idling for 5 seconds.
#define NS_RT_POOL_IDLE_MS 5000

typedef struct ns_rt_pool {
    ns_rt_task *head;
    ns_rt_task *tail;
    int32_t pending;
    int32_t workers;
    int32_t idle;
    int32_t keep_idle;
#ifdef _WIN32
    CRITICAL_SECTION mu;
    CONDITION_VARIABLE cv;
    INIT_ONCE once;
#else
    pthread_mutex_t mu;
    pthread_cond_t cv;
    pthread_once_t once;
#endif
} ns_rt_pool;

static ns_rt_pool ns_rt_pool_state = {
#ifdef _WIN32
    .once = INIT_ONCE_STATIC_INIT,
#else
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .cv = PTHREAD_COND_INITIALIZER,
    .once = PTHREAD_ONCE_INIT,
#endif
};

static int32_t ns_rt_pool_default_keep_idle(void) {
    int32_t count = 1;
#ifdef _WIN32
    DWORD n = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    if (n > 0 && n <= 0x7fffffffu) count = (int32_t)n;
#else
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n > 0 && n <= 0x7fffffffL) count = (int32_t)n;
#endif
    if (count < 4) count = 4;
    if (count > 32) count = 32;
    return count;
}

#ifdef _WIN32
static BOOL CALLBACK ns_rt_pool_once_init(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    InitializeCriticalSection(&ns_rt_pool_state.mu);
    InitializeConditionVariable(&ns_rt_pool_state.cv);
    ns_rt_pool_state.keep_idle = ns_rt_pool_default_keep_idle();
    return TRUE;
}

static void ns_rt_pool_lock(void) {
    InitOnceExecuteOnce(&ns_rt_pool_state.once, ns_rt_pool_once_init, NULL, NULL);
    EnterCriticalSection(&ns_rt_pool_state.mu);
}

static void ns_rt_pool_unlock(void) {
    LeaveCriticalSection(&ns_rt_pool_state.mu);
}

static DWORD WINAPI ns_rt_pool_thread(LPVOID arg) {
    (void)arg;
    for (;;) {
        ns_rt_pool_lock();
        while (!ns_rt_pool_state.head) {
            ns_rt_pool_state.idle++;
            int timed_out = 0;
            if (ns_rt_pool_state.workers > ns_rt_pool_state.keep_idle) {
                if (!SleepConditionVariableCS(&ns_rt_pool_state.cv, &ns_rt_pool_state.mu, NS_RT_POOL_IDLE_MS)) {
                    if (GetLastError() == ERROR_TIMEOUT) timed_out = 1;
                }
            } else {
                SleepConditionVariableCS(&ns_rt_pool_state.cv, &ns_rt_pool_state.mu, INFINITE);
            }
            ns_rt_pool_state.idle--;
            if (timed_out && !ns_rt_pool_state.head && ns_rt_pool_state.workers > ns_rt_pool_state.keep_idle) {
                ns_rt_pool_state.workers--;
                ns_rt_pool_unlock();
                return 0;
            }
        }
        ns_rt_task *t = ns_rt_pool_state.head;
        ns_rt_pool_state.head = t->pool_next;
        if (!ns_rt_pool_state.head) ns_rt_pool_state.tail = NULL;
        t->pool_next = NULL;
        ns_rt_pool_state.pending--;
        ns_rt_pool_unlock();
        ns_rt_task_run_one(t);
    }
}
#else
static void ns_rt_pool_once_init(void) {
    ns_rt_pool_state.keep_idle = ns_rt_pool_default_keep_idle();
}

static void ns_rt_pool_lock(void) {
    pthread_once(&ns_rt_pool_state.once, ns_rt_pool_once_init);
    pthread_mutex_lock(&ns_rt_pool_state.mu);
}

static void ns_rt_pool_unlock(void) {
    pthread_mutex_unlock(&ns_rt_pool_state.mu);
}

static void *ns_rt_pool_thread(void *arg) {
    (void)arg;
    for (;;) {
        ns_rt_pool_lock();
        while (!ns_rt_pool_state.head) {
            ns_rt_pool_state.idle++;
            int timed_out = 0;
            if (ns_rt_pool_state.workers > ns_rt_pool_state.keep_idle) {
                struct timespec ts;
                clock_gettime(CLOCK_REALTIME, &ts);
                ts.tv_sec += NS_RT_POOL_IDLE_MS / 1000;
                ts.tv_nsec += (long)(NS_RT_POOL_IDLE_MS % 1000) * 1000000L;
                if (ts.tv_nsec >= 1000000000L) {
                    ts.tv_sec++;
                    ts.tv_nsec -= 1000000000L;
                }
                if (pthread_cond_timedwait(&ns_rt_pool_state.cv, &ns_rt_pool_state.mu, &ts) == ETIMEDOUT) {
                    timed_out = 1;
                }
            } else {
                pthread_cond_wait(&ns_rt_pool_state.cv, &ns_rt_pool_state.mu);
            }
            ns_rt_pool_state.idle--;
            if (timed_out && !ns_rt_pool_state.head && ns_rt_pool_state.workers > ns_rt_pool_state.keep_idle) {
                ns_rt_pool_state.workers--;
                ns_rt_pool_unlock();
                return NULL;
            }
        }
        ns_rt_task *t = ns_rt_pool_state.head;
        ns_rt_pool_state.head = t->pool_next;
        if (!ns_rt_pool_state.head) ns_rt_pool_state.tail = NULL;
        t->pool_next = NULL;
        ns_rt_pool_state.pending--;
        ns_rt_pool_unlock();
        ns_rt_task_run_one(t);
    }
}
#endif

static int ns_rt_pool_submit(ns_rt_task *t) {
    t->pool_next = NULL;
    ns_rt_pool_lock();
    if (ns_rt_pool_state.tail) ns_rt_pool_state.tail->pool_next = t;
    else ns_rt_pool_state.head = t;
    ns_rt_pool_state.tail = t;
    ns_rt_pool_state.pending++;
    int need_thread = ns_rt_pool_state.pending > ns_rt_pool_state.idle;
    if (!need_thread) {
#ifdef _WIN32
        WakeConditionVariable(&ns_rt_pool_state.cv);
#else
        pthread_cond_signal(&ns_rt_pool_state.cv);
#endif
        ns_rt_pool_unlock();
        return 1;
    }
    ns_rt_pool_state.workers++;
    ns_rt_pool_unlock();

    int spawned = 0;
#ifdef _WIN32
    HANDLE th = CreateThread(NULL, 0, ns_rt_pool_thread, NULL, 0, NULL);
    if (th) {
        CloseHandle(th);
        spawned = 1;
    }
#else
    pthread_t th;
    if (pthread_create(&th, NULL, ns_rt_pool_thread, NULL) == 0) {
        pthread_detach(th);
        spawned = 1;
    }
#endif
    if (spawned) return 1;

    ns_rt_pool_lock();
    ns_rt_pool_state.workers--;
    int removed = 0;
    ns_rt_task *prev = NULL;
    for (ns_rt_task *cur = ns_rt_pool_state.head; cur; prev = cur, cur = cur->pool_next) {
        if (cur == t) {
            if (prev) prev->pool_next = cur->pool_next;
            else ns_rt_pool_state.head = cur->pool_next;
            if (ns_rt_pool_state.tail == cur) ns_rt_pool_state.tail = prev;
            cur->pool_next = NULL;
            ns_rt_pool_state.pending--;
            removed = 1;
            break;
        }
    }
    ns_rt_pool_unlock();
    return removed ? 0 : 1;
}

// A handle names an entry in this table. The running thread holds a reference
// to the task record, and so does every call working on the handle for its
// duration; when the last one lets go, the record (its lock, condition
// variable and arguments) is freed and only the final state and result stay
// in the entry, so await, done and cancelled still answer exactly at any
// later time. Before, every task leaked its whole record.
typedef struct {
    ns_rt_task *task;
    int64_t result;
    int32_t refs;
    int32_t state;
} ns_rt_task_entry;
static ns_rt_task_entry *ns_rt_task_table = NULL;
static int32_t ns_rt_task_table_n = 0;
static int32_t ns_rt_task_table_cap = 0;
#ifdef _WIN32
static CRITICAL_SECTION ns_rt_task_table_mu;
static INIT_ONCE ns_rt_task_table_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK ns_rt_task_table_once_init(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once;
    (void)param;
    (void)ctx;
    InitializeCriticalSection(&ns_rt_task_table_mu);
    return TRUE;
}
static void ns_rt_task_table_lock(void) {
    InitOnceExecuteOnce(&ns_rt_task_table_once, ns_rt_task_table_once_init, NULL, NULL);
    EnterCriticalSection(&ns_rt_task_table_mu);
}
static void ns_rt_task_table_unlock(void) { LeaveCriticalSection(&ns_rt_task_table_mu); }
#else
static pthread_mutex_t ns_rt_task_table_mu = PTHREAD_MUTEX_INITIALIZER;
static void ns_rt_task_table_lock(void) { pthread_mutex_lock(&ns_rt_task_table_mu); }
static void ns_rt_task_table_unlock(void) { pthread_mutex_unlock(&ns_rt_task_table_mu); }
#endif

// Records `t`, referenced by the code about to run it; returns its handle value.
static int64_t ns_rt_task_register(ns_rt_task *t) {
    ns_rt_task_table_lock();
    if (ns_rt_task_table_n == ns_rt_task_table_cap) {
        int32_t cap = ns_rt_task_table_cap ? ns_rt_task_table_cap * 2 : 64;
        ns_rt_task_entry *table = (ns_rt_task_entry *)realloc(ns_rt_task_table, (size_t)cap * sizeof(*table));
        if (!table) abort();
        ns_rt_task_table = table;
        ns_rt_task_table_cap = cap;
    }
    int32_t slot = ns_rt_task_table_n++;
    ns_rt_task_table[slot] = (ns_rt_task_entry){.task = t, .refs = 1};
    t->slot = slot;
    ns_rt_task_table_unlock();
    return (int64_t)slot + 1;
}

static void ns_rt_task_destroy(ns_rt_task *t) {
#ifdef _WIN32
    DeleteCriticalSection(&t->mu);
#else
    pthread_mutex_destroy(&t->mu);
    pthread_cond_destroy(&t->cv);
#endif
    free(t);
}

// Drops one reference; the last one keeps the outcome and frees the record.
static void ns_rt_task_put(ns_rt_task *t) {
    if (!t) return;
    ns_rt_task *dead = NULL;
    ns_rt_task_table_lock();
    ns_rt_task_entry *e = &ns_rt_task_table[t->slot];
    if (--e->refs <= 0) {
        dead = e->task;
        e->state = dead->state;
        e->result = dead->result;
        e->task = NULL;
    }
    ns_rt_task_table_unlock();
    if (dead) ns_rt_task_destroy(dead);
}

// Another reference to a task the caller already holds one on.
static void ns_rt_task_ref(ns_rt_task *t) {
    ns_rt_task_table_lock();
    ns_rt_task_table[t->slot].refs++;
    ns_rt_task_table_unlock();
}

// The task a handle names, with a reference the caller puts back, or NULL
// once its record is gone; then *state and *result hold how it ended.
static ns_rt_task *ns_rt_task_get(int64_t handle, int32_t *state, int64_t *result) {
    *state = -1;
    *result = 0;
    if (handle <= 0) return NULL;
    int64_t value = 0;
    memcpy(&value, ns_rt_ptr(handle), sizeof(value));
    ns_rt_task *t = NULL;
    ns_rt_task_table_lock();
    if (value >= 1 && value <= ns_rt_task_table_n) {
        ns_rt_task_entry *e = &ns_rt_task_table[value - 1];
        if (e->task) {
            t = e->task;
            e->refs++;
        } else {
            *state = e->state;
            *result = e->result;
        }
    }
    ns_rt_task_table_unlock();
    return t;
}

static int64_t ns_rt_task_box(int64_t value) {
    int64_t box = ns_rt_alloc(8);
    memcpy(ns_rt_ptr(box), &value, sizeof(value));
    return box;
}

static int64_t ns_rt_task_start(int64_t fn, int64_t env, int64_t nargs,
                                int64_t a0, int64_t a1, int64_t a2, int64_t a3,
                                int64_t queue, int32_t returns) {
    ns_rt_task *t = (ns_rt_task *)calloc(1, sizeof(ns_rt_task));
    if (!t) abort();
    t->fn = (void *)(uintptr_t)fn;
    t->env = env;
    t->args[0] = a0;
    t->args[1] = a1;
    t->args[2] = a2;
    t->args[3] = a3;
    t->nargs = nargs < 0 ? 0 : (nargs > 4 ? 4 : (int32_t)nargs);
    t->queue = (int32_t)queue;
    t->returns = returns;
    t->state = 0;
#ifdef _WIN32
    InitializeCriticalSection(&t->mu);
    InitializeConditionVariable(&t->cv);
#else
    pthread_mutex_init(&t->mu, NULL);
    pthread_cond_init(&t->cv, NULL);
#endif
    int64_t handle = ns_rt_task_box(ns_rt_task_register(t));
    if (queue == 0) {
        ns_rt_task *prev = ns_rt_task_self;
        ns_rt_task_self = t;
        t->state = 1;
        int64_t r = ns_rt_task_invoke(t);
        ns_rt_task_finish(t, r, t->cancel);
        ns_rt_task_self = prev;
        ns_rt_task_put(t);
        return handle;
    }
    // The compiler does not pin what a task is handed (ns_ssa.c): a hold on
    // the parent's scratch arena keeps captures alive while the task runs,
    // without blocking any other thread or allocations above the hold.
    ns_rt_heap *h = ns_rt_heap_current();
    ns_rt_arena *parent = ns_rt_arena_current();
    ns_rt_heap_lock();
    if (!h->is_default) {
        h->refs++;
        t->heap = h;
    }
    ns_rt_hold_add(t, parent);
    ns_rt_heap_unlock();
    // The registered reference is the worker's, and a quick task drops it
    // before submit even returns. Starting holds one of its own, so the
    // record it still writes and reads here is never freed.
    ns_rt_task_ref(t);
    if (!ns_rt_pool_submit(t)) {
        ns_rt_heap_lock();
        ns_rt_hold_remove_locked(t);
        if (t->heap && !t->heap->is_default) {
            ns_rt_heap *th = t->heap;
            t->heap = NULL;
            if (--th->refs <= 0) ns_rt_heap_free_locked(th);
        }
        ns_rt_heap_unlock();
        ns_rt_task_finish(t, 0, 1);
        ns_rt_task_put(t);
    }
    ns_rt_task_put(t);
    return handle;
}

int64_t ns_rt_task_spawn(int64_t fn, int64_t env, int64_t nargs,
                         int64_t a0, int64_t a1, int64_t a2, int64_t a3,
                         int64_t queue) {
    return ns_rt_task_start(fn, env, nargs, a0, a1, a2, a3, queue, 1);
}

// A dispatched block returns nothing the caller can read.
int64_t ns_rt_task_dispatch(int64_t queue, int64_t fnval) {
    int64_t code = fnval > 0 ? ns_rt_load(fnval, 0, 8) : 0;
    return ns_rt_task_start(code, fnval, 0, 0, 0, 0, 0, queue, 0);
}

static void ns_rt_task_join_state(ns_rt_task *t) {
    if (!t) return;
    ns_rt_task_lock(t);
    while (t->state < 2) ns_rt_task_wait_cv(t);
    ns_rt_task_unlock(t);
}

int64_t ns_rt_task_await(int64_t handle) {
    int32_t state;
    int64_t result;
    ns_rt_task *t = ns_rt_task_get(handle, &state, &result);
    if (!t) return state == 2 ? result : 0;
    ns_rt_task_join_state(t);
    result = t->state == 3 ? 0 : t->result;
    ns_rt_task_put(t);
    return result;
}

int64_t ns_rt_task_str(int64_t handle) {
    int32_t state;
    int64_t result;
    ns_rt_task *t = ns_rt_task_get(handle, &state, &result);
    if (t) {
        state = t->state;
        ns_rt_task_put(t);
    }
    static const char *const names[] = {"pending", "running", "done", "cancelled"};
    const char *name = state >= 0 && state < 4 ? names[state] : "nil";
    int64_t id = handle > 0 ? ns_rt_load(handle, 0, 8) : 0;
    char buf[48];
    int n = snprintf(buf, sizeof(buf), "task#%lld[%s]", (long long)id, name);
    return ns_rt_from_bytes(buf, n);
}

void ns_rt_task_wait(int64_t handle) {
    int32_t state;
    int64_t result;
    ns_rt_task *t = ns_rt_task_get(handle, &state, &result);
    ns_rt_task_join_state(t);
    ns_rt_task_put(t);
}

void ns_rt_task_cancel(int64_t handle) {
    int32_t state;
    int64_t result;
    ns_rt_task *t = ns_rt_task_get(handle, &state, &result);
    if (!t) return;
    t->cancel = 1;
    ns_rt_task_put(t);
}

int64_t ns_rt_task_done(int64_t handle) {
    int32_t state;
    int64_t result;
    ns_rt_task *t = ns_rt_task_get(handle, &state, &result);
    if (!t) return state >= 2 ? 1 : 0;
    int64_t done = t->state >= 2 ? 1 : 0;
    ns_rt_task_put(t);
    return done;
}

int64_t ns_rt_task_cancelled(int64_t handle) {
    int32_t state;
    int64_t result;
    ns_rt_task *t = ns_rt_task_get(handle, &state, &result);
    if (!t) return state == 3 ? 1 : 0;
    int64_t cancelled = t->state == 3 ? 1 : 0;
    ns_rt_task_put(t);
    return cancelled;
}

void ns_rt_task_sleep(int64_t ms) {
    if (ms <= 0) return;
#ifdef _WIN32
    int64_t remain = ms;
    while (remain > 0) {
        if (ns_rt_task_self && ns_rt_task_self->cancel) return;
        DWORD chunk = remain > 10 ? 10 : (DWORD)remain;
        Sleep(chunk);
        remain -= chunk;
    }
#else
    int64_t remain = ms;
    while (remain > 0) {
        if (ns_rt_task_self && ns_rt_task_self->cancel) return;
        int64_t chunk = remain < 10 ? remain : 10;
        struct timespec ts = { .tv_sec = (time_t)(chunk / 1000),
                               .tv_nsec = (long)(chunk % 1000) * 1000000L };
        nanosleep(&ts, NULL);
        remain -= chunk;
    }
#endif
}

// Feature dylibs (io/ui/os/view) are built against the interpreter and import
// these debug allocators plus the compiler's file helpers. A native `ns build`
// executable has to export the same symbols or the first call jumps to NULL.
// Omitted when this file is compiled into bin/ns (NS_HOST_TOOL), which already
// defines _ns_malloc in ns_type.c and links src/ns_os.c, and when compiled into
// a generated Apple app (NS_XCLIB), which links Runtime/src/ns_os.c. The
// separate bin/ns_native_rt.o keeps these fallbacks for `ns build` artifacts.
#if !defined(NS_HOST_TOOL) && !defined(NS_XCLIB)
void *_ns_malloc(size_t size, const char *file, int line) {
    (void)file;
    (void)line;
    return malloc(size);
}

void *_ns_realloc(void *ptr, size_t size, const char *file, int line) {
    (void)file;
    (void)line;
    return realloc(ptr, size);
}

void _ns_free(void *ptr, const char *file, int line) {
    (void)file;
    (void)line;
    free(ptr);
}

typedef struct ns_rt_host_str {
    char *data;
    int32_t len;
    int32_t dynamic;
} ns_rt_host_str;

static ns_rt_host_str ns_rt_host_str_null(void) {
    ns_rt_host_str s;
    s.data = NULL;
    s.len = 0;
    s.dynamic = 0;
    return s;
}

#ifdef _WIN32
static int ns_rt_os_fseek(FILE *file, int64_t offset, int origin) {
    return _fseeki64(file, offset, origin) == 0;
}

static int64_t ns_rt_os_ftell(FILE *file) {
    return (int64_t)_ftelli64(file);
}
#else

static int ns_rt_os_fseek(FILE *file, int64_t offset, int origin) {
    return fseeko(file, (off_t)offset, origin) == 0;
}

static int64_t ns_rt_os_ftell(FILE *file) {
    return (int64_t)ftello(file);
}
#endif

int64_t ns_os_file_size(ns_rt_host_str path) {
    if (!path.data || path.len <= 0) return -1;
#ifdef _WIN32
    WIN32_FILE_ATTRIBUTE_DATA info;
    wchar_t wide_path[4096];
    BOOL ok = FALSE;
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.data, -1, wide_path, 4096) > 0) {
        ok = GetFileAttributesExW(wide_path, GetFileExInfoStandard, &info);
    } else {
        ok = GetFileAttributesExA(path.data, GetFileExInfoStandard, &info);
    }
    if (!ok) return -1;
    if (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return 0;
    if (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
        FILE *file = ns_os_fopen(path.data, "rb");
        if (!file) return -1;
        if (!ns_rt_os_fseek(file, 0, SEEK_END)) {
            fclose(file);
            return -1;
        }
        int64_t size = ns_rt_os_ftell(file);
        fclose(file);
        return size;
    }
    ULARGE_INTEGER size;
    size.LowPart = info.nFileSizeLow;
    size.HighPart = info.nFileSizeHigh;
    if (size.QuadPart > (ULONGLONG)INT64_MAX) return -1;
    return (int64_t)size.QuadPart;
#else
    struct stat st;
    if (stat(path.data, &st) != 0) return -1;
    return (int64_t)st.st_size;
#endif
}

ns_rt_host_str ns_os_read_file_part(ns_rt_host_str path, int64_t offset, int64_t size) {
    if (!path.data || offset < 0 || size < 0 || size > 0x7fffffff) return ns_rt_host_str_null();
    FILE *file = ns_os_fopen(path.data, "rb");
    if (!file) return ns_rt_host_str_null();
    if (!ns_rt_os_fseek(file, 0, SEEK_END)) {
        fclose(file);
        return ns_rt_host_str_null();
    }
    int64_t file_size = ns_rt_os_ftell(file);
    if (file_size < 0 || offset > file_size) {
        fclose(file);
        return ns_rt_host_str_null();
    }
    if (size > file_size - offset) size = file_size - offset;
    if (!ns_rt_os_fseek(file, offset, SEEK_SET)) {
        fclose(file);
        return ns_rt_host_str_null();
    }
    char *buffer = (char *)malloc((size_t)size + 1);
    if (!buffer) {
        fclose(file);
        return ns_rt_host_str_null();
    }
    size_t n = fread(buffer, 1, (size_t)size, file);
    if (n < (size_t)size && ferror(file)) {
        free(buffer);
        fclose(file);
        return ns_rt_host_str_null();
    }
    fclose(file);
    buffer[n] = '\0';
    ns_rt_host_str data;
    data.data = buffer;
    data.len = (int32_t)n;
    data.dynamic = 1;
    return data;
}

ns_rt_host_str ns_os_read_file(ns_rt_host_str path) {
    int64_t size = ns_os_file_size(path);
    if (size < 0) return ns_rt_host_str_null();
    return ns_os_read_file_part(path, 0, size);
}
#endif


// File protocol: each session owns a private directory. The UI atomically
// replaces command / breakpoints; the runtime atomically publishes stopped
// snapshots. No socket or feature-module dependency enters the interpreter.
static atomic_flag ns_debug_lock = ATOMIC_FLAG_INIT;
static unsigned long ns_debug_command;
static unsigned long ns_debug_event;
static int ns_debug_step = 1;
static char ns_debug_previous[8192];

static void ns_debug_sleep(void) {
#ifdef _WIN32
    Sleep(10);
#else
    struct timespec delay = {0, 10000000};
    nanosleep(&delay, NULL);
#endif
}

static int ns_debug_read(const char *dir, const char *name, char *out, size_t cap) {
    char path[8192];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
#ifdef _WIN32
    // Lens replaces the heartbeat and command while the child reads them.
    // A transient sharing violation must not look like the owner exited.
    wchar_t wide[4096];
    out[0] = 0;
    if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, 4096)) return 0;
    HANDLE file;
    for (int attempt = 0; ; ++attempt) {
        file = CreateFileW(wide, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (file != INVALID_HANDLE_VALUE) break;
        if (attempt >= 4 || GetLastError() != ERROR_SHARING_VIOLATION) return 0;
        Sleep(1);
    }
    DWORD n = 0;
    BOOL ok = ReadFile(file, out, (DWORD)(cap - 1), &n, NULL);
    CloseHandle(file);
    out[n] = 0;
    return ok;
#else
    FILE *f = fopen(path, "rb");
    if (!f) { out[0] = 0; return 0; }
    size_t n = fread(out, 1, cap - 1, f);
    out[n] = 0;
    fclose(f);
    return 1;
#endif
}

void ns_debug_location(const char *file, int len, int line, const char *mode, const char *instructions,
                       ns_debug_snapshot_fn snapshot, void *context) {
#ifdef _WIN32
    const wchar_t *session = _wgetenv(L"NS_DEBUG_SESSION");
    char dir[4096];
    if (!session || !session[0] || !WideCharToMultiByte(CP_UTF8, 0, session, -1, dir, sizeof(dir), NULL, NULL)) return;
#else
    const char *dir = getenv("NS_DEBUG_SESSION");
    if (!dir || !dir[0]) return;
#endif
    if (!file || line <= 0 || len <= 0) return;
    while (atomic_flag_test_and_set(&ns_debug_lock)) ns_debug_sleep();
    // Preserve the workspace spelling of symlinked roots (/tmp vs
    // /private/tmp on macOS), so a source breakpoint uses the same identity
    // before and after the compiler resolves the project working directory.
    char root[4096], cwd[4096], mapped[8192];
#ifdef _WIN32
    wchar_t wide_cwd[4096];
    DWORD count = GetCurrentDirectoryW(4096, wide_cwd);
    int have_cwd = count && count < 4096 &&
        WideCharToMultiByte(CP_UTF8, 0, wide_cwd, -1, cwd, sizeof(cwd), NULL, NULL);
    // The compiler uses native separators. Lens accepts either spelling
    // and records breakpoints using the separator chosen by os_dir_scan.
    char normalized[8192];
    if (have_cwd && len < (int)sizeof(normalized)) {
        for (char *p = cwd; *p; ++p) if (*p == '\\') *p = '/';
        for (int i = 0; i < len; ++i) normalized[i] = file[i] == '\\' ? '/' : file[i];
        file = normalized;
    }
#else
    int have_cwd = getcwd(cwd, sizeof(cwd)) != NULL;
#endif
    if (have_cwd && ns_debug_read(dir, "root", root, sizeof(root)) && root[0]) {
        size_t prefix = strlen(cwd);
        if (prefix && cwd[prefix - 1] == '/') --prefix;
        if ((size_t)len > prefix && !memcmp(file, cwd, prefix) && file[prefix] == '/') {
            snprintf(mapped, sizeof(mapped), "%s%.*s", root, len - (int)prefix, file + prefix);
#ifdef _WIN32
            if (!strchr(root, '/')) {
                for (char *p = mapped; *p; ++p) if (*p == '/') *p = '\\';
            }
#endif
            file = mapped;
            len = (int)strlen(mapped);
        }
    }
    char location[8192], command[128], action[32] = "", breaks[65536];
    snprintf(location, sizeof(location), "%.*s:%d", len, file, line);
    int changed = strcmp(location, ns_debug_previous) != 0;
    unsigned long seq = 0;
    ns_debug_read(dir, "command", command, sizeof(command));
    if (sscanf(command, "%lu %31s", &seq, action) == 2 && seq != ns_debug_command) {
        ns_debug_command = seq;
        if (!strcmp(action, "stop")) exit(0);
        if (!strcmp(action, "pause")) ns_debug_step = 2;
    }
    int breakpoint = 0;
    if (changed && ns_debug_read(dir, "breakpoints", breaks, sizeof(breaks))) {
        for (char *at = breaks; *at;) {
            char *end = strchr(at, '\n');
            size_t n = end ? (size_t)(end - at) : strlen(at);
            if (strlen(location) == n && !memcmp(at, location, n)) { breakpoint = 1; break; }
            if (!end) break;
            at = end + 1;
        }
    }
    if ((ns_debug_step == 1 && changed) || ns_debug_step == 2 || breakpoint) {
        fflush(NULL);
        char path[8192], temp[8192];
        snprintf(path, sizeof(path), "%s/state", dir);
        snprintf(temp, sizeof(temp), "%s/state.tmp", dir);
        FILE *f = ns_os_fopen(temp, "wb");
        if (!f) { atomic_flag_clear(&ns_debug_lock); return; }
        fprintf(f, "%s\n%.*s\n%d\n%s\n", mode, len, file, line, instructions ? instructions : "");
        if (snapshot) snapshot(f, context);
        fprintf(f, "#stop %lu\n", ++ns_debug_event);
        fclose(f);
#ifdef _WIN32
        wchar_t from[4096], to[4096];
        if (!MultiByteToWideChar(CP_UTF8, 0, temp, -1, from, 4096) ||
            !MultiByteToWideChar(CP_UTF8, 0, path, -1, to, 4096) ||
            !ns_os_replace_file_win(from, to)) {
            atomic_flag_clear(&ns_debug_lock);
            return;
        }
#else
        rename(temp, path);
#endif
        for (;;) {
            // Closing Lens removes its heartbeat; a stopped child must not be
            // left waiting forever after its owning UI has gone away.
            char alive[64];
            if (!ns_debug_read(dir, "alive", alive, sizeof(alive)) || atol(alive) <= 0 || time(NULL) - atol(alive) > 10) exit(0);
            ns_debug_read(dir, "command", command, sizeof(command));
            if (sscanf(command, "%lu %31s", &seq, action) == 2 && seq != ns_debug_command) {
                ns_debug_command = seq;
                if (!strcmp(action, "stop")) exit(0);
                if (!strcmp(action, "continue") || !strcmp(action, "step")) {
                    ns_debug_step = !strcmp(action, "step");
                    break;
                }
            }
            ns_debug_sleep();
        }
    }
    snprintf(ns_debug_previous, sizeof(ns_debug_previous), "%s", location);
    atomic_flag_clear(&ns_debug_lock);
}

// This is a bounded length/class decoder for the native emitter's subset,
// not a disassembler. Keep unsupported bytes on an explicitly unknown row:
// an arbitrary eight-byte chunk must never get one instruction's cycle cost.
int ns_debug_x86_instruction(const uint8_t *code, int count, const char **kind) {
    if (!kind) return 0;
    *kind = "unknown";
    if (!code || count <= 0) return 0;
    int at = 0, wide = 0, short_operand = 0;
    while (at < count && at < 15) {
        unsigned byte = code[at];
        if (byte >= 0x40 && byte <= 0x4f) { wide = !!(byte & 8); at++; }
        else if (byte == 0x66) { short_operand = 1; at++; }
        else if (byte == 0xf2 || byte == 0xf3) at++;
        else break;
    }
    if (at >= count || at >= 15) return 0;
    unsigned op = code[at++];
    const char *category = "alu";
    int immediate = 0, modrm = 0;
    if (op == 0x90 || op == 0x9c || op == 0x9d || op == 0xc9 || (op >= 0x50 && op <= 0x5f)) {
        if (op != 0x90) category = "memory";
    } else if (op == 0xc3) category = "branch";
    else if (op >= 0xb8 && op <= 0xbf) immediate = wide ? 8 : (short_operand ? 2 : 4);
    else if (op >= 0xb0 && op <= 0xb7) immediate = 1;
    else if (op == 0xe8 || op == 0xe9) { immediate = 4; category = op == 0xe8 ? "call" : "branch"; }
    else if (op == 0xeb || (op >= 0x70 && op <= 0x7f)) { immediate = 1; category = "branch"; }
    else if (op == 0x0f) {
        if (at >= count) return 0;
        unsigned second = code[at++];
        if (second >= 0x80 && second <= 0x8f) { immediate = 4; category = "branch"; }
        else if (second == 0xaf) { modrm = 1; category = "multiply"; }
        else if ((second >= 0x90 && second <= 0x9f) || second == 0xb6 || second == 0xb7 || second == 0xbe || second == 0xbf) modrm = 1;
        else if (second == 0x10 || second == 0x11 || second == 0x28 || second == 0x29 || second == 0x6e || second == 0x7e || second == 0x6f || second == 0x7f || second == 0x57 || second == 0xef) modrm = 1;
        else if (second == 0x2a || second == 0x2c || second == 0x2d || second == 0x2e || second == 0x5a || second == 0x58 || second == 0x59 || second == 0x5c || second == 0x5e) {
            modrm = 1; category = second == 0x5e ? "fp_divide" : "fp";
        } else return 0;
    } else {
        switch (op) {
        case 0x01: case 0x03: case 0x09: case 0x0b: case 0x21: case 0x23:
        case 0x29: case 0x2b: case 0x31: case 0x33: case 0x39: case 0x3b:
        case 0x63: case 0x84: case 0x85: case 0x88: case 0x89: case 0x8a:
        case 0x8b: case 0x8d: case 0xd1: case 0xd3: case 0xf6: case 0xf7: case 0xff:
            modrm = 1; break;
        case 0x80: case 0x83: case 0xc1: case 0xc6: modrm = 1; immediate = 1; break;
        case 0x81: case 0xc7: modrm = 1; immediate = short_operand ? 2 : 4; break;
        case 0x69: modrm = 1; immediate = short_operand ? 2 : 4; category = "multiply"; break;
        case 0x6b: modrm = 1; immediate = 1; category = "multiply"; break;
        default: return 0;
        }
    }
    if (modrm) {
        if (at >= count) return 0;
        unsigned byte = code[at++], mod = byte >> 6, reg = (byte >> 3) & 7, rm = byte & 7;
        if ((op == 0xf6 || op == 0xf7) && reg == 1) return 0;
        if (op == 0xff && (reg == 3 || reg == 5 || reg == 7)) return 0;
        if ((op == 0xf6 || op == 0xf7) && reg == 0) immediate = op == 0xf6 ? 1 : (short_operand ? 2 : 4);
        if ((op == 0xf6 || op == 0xf7) && reg >= 4) category = reg >= 6 ? "divide" : "multiply";
        if (op == 0xff && (reg == 2 || reg == 4)) category = reg == 2 ? "call" : "branch";
        if (mod != 3) {
            // Include the possible cache miss even for arithmetic operands.
            // LEA only computes an address and never reads the pointed data.
            if (op != 0x8d) {
                if (!strcmp(category, "call")) category = "call_memory";
                else if (!strcmp(category, "branch")) category = "branch_memory";
                else category = "memory";
            }
            if (rm == 4) {
                if (at >= count) return 0;
                unsigned sib = code[at++];
                if (mod == 0 && (sib & 7) == 5) at += 4;
            } else if (mod == 0 && rm == 5) at += 4;
            if (mod == 1) at++;
            if (mod == 2) at += 4;
        }
    }
    at += immediate;
    if (at > count || at > 15) return 0;
    *kind = category;
    return at;
}

// Native snapshots come from the compiler's safepoint spill, before the
// debugger's own C code or argument setup can change target registers.
typedef struct ns_debug_native_snapshot {
    const uint64_t *registers, *stack;
    int64_t bytes;
    const unsigned char *pc;
} ns_debug_native_snapshot;

static void ns_debug_native_write(FILE *out, void *context) {
    ns_debug_native_snapshot *s = context;
    const uint64_t *r = s->registers;
    // Snapshot callbacks hold ns_debug_lock, so this counter is serialized.
    // A TLS lifetime ID avoids matching a later thread that reuses an OS id.
    static uint64_t next_thread_id;
#if defined(_MSC_VER)
    static __declspec(thread) uint64_t thread_id;
#else
    static __thread uint64_t thread_id;
#endif
    if (!thread_id) thread_id = ++next_thread_id;
    fprintf(out, "#frame\nnative-thread:%llu\n#registers\n", (unsigned long long)thread_id);
#if defined(__aarch64__)
    for (int i = 0; i < 31; ++i) fprintf(out, "x%-2d = 0x%016llx\n", i, (unsigned long long)r[i]);
    fprintf(out, "sp  = 0x%016llx\n", (unsigned long long)r[31]);
    fprintf(out, "nzcv = 0x%016llx\n", (unsigned long long)r[96]);
    for (int i = 0; i < 32; ++i) fprintf(out, "q%-2d = %016llx %016llx\n", i,
        (unsigned long long)r[32 + i * 2 + 1], (unsigned long long)r[32 + i * 2]);
#elif defined(__x86_64__) || defined(_M_X64)
    static const char *const names[] = {"rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
                                        "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"};
    for (int i = 0; i < 16; ++i) fprintf(out, "%s = 0x%016llx\n", names[i], (unsigned long long)r[i]);
    fprintf(out, "rflags = 0x%016llx\n", (unsigned long long)r[48]);
    for (int i = 0; i < 16; ++i) fprintf(out, "xmm%-2d = %016llx %016llx\n", i,
        (unsigned long long)r[16 + i * 2 + 1], (unsigned long long)r[16 + i * 2]);
#endif
    fprintf(out, "pc = %p\n#stack\nCurrent native frame (%lld bytes, raw words)\n", (const void *)s->pc, (long long)s->bytes);
    int64_t count = s->bytes / 8;
    if (count > 4096) count = 4096;
    for (int64_t i = 0; i < count; ++i)
        fprintf(out, "%p  0x%016llx\n", (const void *)(s->stack + i), (unsigned long long)s->stack[i]);
    if (s->bytes / 8 > count) fputs("[frame truncated after 4096 words]\n", out);
#if defined(__APPLE__) || defined(__linux__)
    void *frames[64];
    int n = backtrace(frames, 64);
    char **symbols = backtrace_symbols(frames, n);
    fputs("Native call stack (includes debugger helper frames)\n", out);
    for (int i = 0; i < n; ++i) fprintf(out, "#%d %s\n", i, symbols ? symbols[i] : "[symbol unavailable]");
    free(symbols);
#endif
}

#if defined(_MSC_VER)
__declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
void ns_rt_debug_location(int64_t location, const uint64_t *registers, const uint64_t *stack, int64_t stack_bytes) {
    if (!getenv("NS_DEBUG_SESSION")) return;
    if (location < 0 || location >= ns_rt_nstr || !ns_rt_strtab || !registers) return;
    const char *loc = ns_rt_strtab[location];
    const char *colon = strrchr(loc, ':');
    if (!colon) return;
    char listing[2048] = "";
    ns_debug_native_snapshot snapshot = {registers, stack, stack_bytes, NULL};
#if defined(__GNUC__) || defined(__clang__) || defined(_MSC_VER)
#if defined(_MSC_VER)
    const unsigned char *pc = (const unsigned char *)_ReturnAddress();
#else
    const unsigned char *pc = __builtin_extract_return_addr(__builtin_return_address(0));
#endif
    // Skip the register-restore sequence, so PC denotes the program operation
    // following the safepoint, not the debugger instrumentation itself.
#if defined(__aarch64__)
    pc += registers[97];
#else
    pc += registers[49];
#endif
    snapshot.pc = pc;
    size_t count = 4096 - ((uintptr_t)pc & 4095);
    if (count > 32) count = 32;
    size_t used = 0;
#if defined(__aarch64__)
    for (size_t i = 0; i + 4 <= count; i += 4) {
        uint32_t word; memcpy(&word, pc + i, 4);
        used += (size_t)snprintf(listing + used, sizeof(listing) - used,
                                "%p  %08x\n", (const void *)(pc + i), word);
    }
#else
    for (size_t i = 0, row = 0; i < count && row < 8; ++row) {
        const char *kind = "unknown";
        int length = ns_debug_x86_instruction(pc + i, (int)(count - i), &kind);
        // The final row can contain unsupported bytes, explicitly without a
        // cycle estimate. Stop here rather than inventing a following boundary.
        size_t size = length > 0 ? (size_t)length : count - i;
        used += (size_t)snprintf(listing + used, sizeof(listing) - used, "%p ", (const void *)(pc + i));
        for (size_t j = 0; j < size; ++j)
            used += (size_t)snprintf(listing + used, sizeof(listing) - used, " %02x", pc[i + j]);
        used += (size_t)snprintf(listing + used, sizeof(listing) - used, "\t%s\n", kind);
        if (length <= 0) break;
        i += size;
    }
#endif
#endif
    ns_debug_location(loc, (int)(colon - loc), atoi(colon + 1), "exec (hardware encodings)", listing,
                      ns_debug_native_write, &snapshot);
}
