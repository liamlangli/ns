// Minimal Windows x64 CRT for ns-linked executables.
// Targets Windows inbox UCRT (ucrtbase.dll / api-ms-win-crt-*) with zero
// MinGW, LLVM, or vcruntime140.dll dependency.
#include <stddef.h>
#include <stdint.h>

typedef void (__cdecl *ns_crt_init_fn)(void);

typedef struct ns_tls_dir64 {
    uint64_t start_address;
    uint64_t end_address;
    uint64_t index_address;
    uint64_t callbacks_address;
    uint32_t size_of_zero_fill;
    uint32_t characteristics;
} ns_tls_dir64;

#pragma section(".CRT$XCA", read)
#pragma section(".CRT$XCZ", read)
#pragma section(".tls", read, write)
#pragma section(".tls$ZZZ", read, write)
#pragma section(".rdata$T", read)

__declspec(allocate(".CRT$XCA")) const ns_crt_init_fn __xc_a = 0;
__declspec(allocate(".CRT$XCZ")) const ns_crt_init_fn __xc_z = 0;

unsigned long _tls_index = 0;
__declspec(allocate(".tls")) char _tls_start = 0;
__declspec(allocate(".tls$ZZZ")) char _tls_end = 0;
__declspec(allocate(".rdata$T")) const ns_tls_dir64 _tls_used = {
    (uint64_t)(uintptr_t)&_tls_start,
    (uint64_t)(uintptr_t)&_tls_end,
    (uint64_t)(uintptr_t)&_tls_index,
    0,
    0,
    0
};

int _fltused = 0;
int __isa_available = 0;
uintptr_t __security_cookie = 0x00002B992DDFA232ULL;

void __cdecl __security_check_cookie(uintptr_t cookie) {
    (void)cookie;
}

void __cdecl __report_rangecheckfailure(void) {
    extern void __cdecl _exit(int code);
    _exit(1);
}

void __cdecl __GSHandlerCheck(void) {
}

extern int __cdecl _configure_narrow_argv(int mode);
extern int __cdecl _initialize_narrow_environment(void);
extern int *__cdecl __p___argc(void);
extern char ***__cdecl __p___argv(void);
extern int __cdecl fflush(void *stream);
extern void __cdecl exit(int code);
extern int __cdecl _crt_atexit(void (__cdecl *fn)(void));
extern int __cdecl main(int argc, char **argv);

int __cdecl atexit(void (__cdecl *fn)(void)) {
    return _crt_atexit(fn);
}

typedef struct ns_sdk_import_entry {
    uint32_t dll_rva;
    uint32_t sym_rva;
    uint32_t slot_rva;
    uint32_t flags;
} ns_sdk_import_entry;

extern const unsigned char __ImageBase[];
extern const ns_sdk_import_entry __ns_sdk_imports_start[];
extern const ns_sdk_import_entry __ns_sdk_imports_end[];
extern const char __ns_sdk_rpath[];

__declspec(dllimport) unsigned long __stdcall GetModuleFileNameW(void *module, uint16_t *filename, unsigned long size);
__declspec(dllimport) unsigned long __stdcall GetEnvironmentVariableW(const uint16_t *name, uint16_t *buffer, unsigned long size);
__declspec(dllimport) int __stdcall MultiByteToWideChar(unsigned int codepage, unsigned long flags, const char *src, int srclen, uint16_t *dst, int dstlen);
__declspec(dllimport) unsigned long __stdcall GetFileAttributesW(const uint16_t *filename);
__declspec(dllimport) void *__stdcall LoadLibraryExW(const uint16_t *filename, void *file, unsigned long flags);
__declspec(dllimport) void *__stdcall LoadLibraryW(const uint16_t *filename);
__declspec(dllimport) void *__stdcall GetProcAddress(void *module, const char *procname);
__declspec(dllimport) void *__stdcall GetStdHandle(unsigned long stdhandle);
__declspec(dllimport) int __stdcall WriteFile(void *file, const void *buf, unsigned long nbytes, unsigned long *written, void *overlapped);
__declspec(dllimport) void __stdcall ExitProcess(unsigned int code);

#define NS_WIN_INVALID_FILE_ATTR 0xFFFFFFFFu
#define NS_WIN_LOAD_WITH_ALTERED_SEARCH_PATH 0x00000008u
#define NS_WIN_STD_ERROR_HANDLE 0xFFFFFFF4u

static uint16_t ns_win_sdk_exe_dir[4096];
static uint16_t ns_win_sdk_env_buf[4096];
static uint16_t ns_win_sdk_dll_w[260];
static uint16_t ns_win_sdk_cand[4096];

static size_t ns_win_wlen(const uint16_t *s) {
    size_t n = 0;
    while (s[n]) ++n;
    return n;
}

static size_t ns_win_slen(const char *s) {
    size_t n = 0;
    while (s[n]) ++n;
    return n;
}

static void ns_win_write_stderr(const char *msg) {
    void *h = GetStdHandle(NS_WIN_STD_ERROR_HANDLE);
    if (!h || h == (void *)(intptr_t)-1) return;
    unsigned long written = 0;
    WriteFile(h, msg, (unsigned long)ns_win_slen(msg), &written, 0);
}

static void ns_win_die_import(const char *prefix, const char *a, const char *mid, const char *b) {
    ns_win_write_stderr(prefix);
    ns_win_write_stderr(a);
    if (mid) ns_win_write_stderr(mid);
    if (b) ns_win_write_stderr(b);
    ns_win_write_stderr("\r\n");
    ExitProcess(1);
}

static void ns_win_norm_slashes(uint16_t *path) {
    for (; *path; ++path) {
        if (*path == '/') *path = '\\';
    }
}

static int ns_win_append_w(uint16_t *dst, size_t cap, size_t *pos, const uint16_t *src) {
    size_t n = ns_win_wlen(src);
    if (*pos + n + 1 > cap) return 0;
    for (size_t i = 0; i < n; ++i) dst[*pos + i] = src[i];
    *pos += n;
    dst[*pos] = 0;
    return 1;
}

static int ns_win_append_ascii_w(uint16_t *dst, size_t cap, size_t *pos, const char *src) {
    size_t n = ns_win_slen(src);
    if (*pos + n + 1 > cap) return 0;
    for (size_t i = 0; i < n; ++i) dst[*pos + i] = (uint16_t)(unsigned char)src[i];
    *pos += n;
    dst[*pos] = 0;
    return 1;
}

static void *ns_win_try_load_dir(const uint16_t *dir, const uint16_t *suffix, const uint16_t *dll_w) {
    if (!dir || !dir[0]) return 0;
    size_t pos = 0;
    ns_win_sdk_cand[0] = 0;
    if (!ns_win_append_w(ns_win_sdk_cand, 4096, &pos, dir)) return 0;
    ns_win_norm_slashes(ns_win_sdk_cand);
    while (pos > 0 && ns_win_sdk_cand[pos - 1] == '\\') {
        if (pos == 1 || (pos == 3 && ns_win_sdk_cand[1] == ':')) break;
        ns_win_sdk_cand[--pos] = 0;
    }
    if (suffix && suffix[0]) {
        if (!ns_win_append_w(ns_win_sdk_cand, 4096, &pos, suffix)) return 0;
    }
    if (pos > 0 && ns_win_sdk_cand[pos - 1] != '\\') {
        if (!ns_win_append_ascii_w(ns_win_sdk_cand, 4096, &pos, "\\")) return 0;
    }
    if (!ns_win_append_w(ns_win_sdk_cand, 4096, &pos, dll_w)) return 0;
    if (GetFileAttributesW(ns_win_sdk_cand) == NS_WIN_INVALID_FILE_ATTR) return 0;
    return LoadLibraryExW(ns_win_sdk_cand, 0, NS_WIN_LOAD_WITH_ALTERED_SEARCH_PATH);
}

static void *ns_win_try_load_env(const char *name_ascii, const char *suffix_ascii, const uint16_t *dll_w) {
    uint16_t name_w[64];
    size_t npos = 0;
    if (!ns_win_append_ascii_w(name_w, 64, &npos, name_ascii)) return 0;
    unsigned long n = GetEnvironmentVariableW(name_w, ns_win_sdk_env_buf, 4096);
    if (!n || n >= 4096) return 0;
    uint16_t suf_w[64];
    size_t spos = 0;
    suf_w[0] = 0;
    if (suffix_ascii && !ns_win_append_ascii_w(suf_w, 64, &spos, suffix_ascii)) return 0;
    return ns_win_try_load_dir(ns_win_sdk_env_buf, suf_w, dll_w);
}

static void *ns_win_load_sdk_dll(const char *dll_utf8) {
    int wn = MultiByteToWideChar(65001u, 0, dll_utf8, -1, ns_win_sdk_dll_w, 260);
    if (wn <= 0) return 0;
    void *mod = 0;
    if (ns_win_sdk_exe_dir[0]) {
        static const uint16_t rel_lib[] = {'\\', '.', '.', '\\', 'l', 'i', 'b', 0};
        static const uint16_t rel_bin[] = {'\\', '.', '.', '\\', 'b', 'i', 'n', 0};
        mod = ns_win_try_load_dir(ns_win_sdk_exe_dir, 0, ns_win_sdk_dll_w);
        if (mod) return mod;
        mod = ns_win_try_load_dir(ns_win_sdk_exe_dir, rel_lib, ns_win_sdk_dll_w);
        if (mod) return mod;
        mod = ns_win_try_load_dir(ns_win_sdk_exe_dir, rel_bin, ns_win_sdk_dll_w);
        if (mod) return mod;
    }
    mod = ns_win_try_load_env("NS_LIB_DIR", 0, ns_win_sdk_dll_w);
    if (mod) return mod;
    if (__ns_sdk_rpath[0]) {
        int rn = MultiByteToWideChar(65001u, 0, __ns_sdk_rpath, -1, ns_win_sdk_env_buf, 4096);
        if (rn > 0) {
            mod = ns_win_try_load_dir(ns_win_sdk_env_buf, 0, ns_win_sdk_dll_w);
            if (mod) return mod;
        }
    }
    mod = ns_win_try_load_env("NS_HOME", "\\.ns\\lib", ns_win_sdk_dll_w);
    if (mod) return mod;
    mod = ns_win_try_load_env("USERPROFILE", "\\.ns\\lib", ns_win_sdk_dll_w);
    if (mod) return mod;
    return LoadLibraryW(ns_win_sdk_dll_w);
}

static void ns_win_bind_sdk_imports(void) {
    if (__ns_sdk_imports_start >= __ns_sdk_imports_end) return;
    unsigned long n = GetModuleFileNameW(0, ns_win_sdk_exe_dir, 4096);
    if (n > 0 && n < 4096) {
        ns_win_norm_slashes(ns_win_sdk_exe_dir);
        while (n > 0 && ns_win_sdk_exe_dir[n - 1] != '\\') --n;
        if (n > 0) ns_win_sdk_exe_dir[n - 1] = 0;
    } else {
        ns_win_sdk_exe_dir[0] = 0;
    }
    uint32_t prev_dll_rva = 0xFFFFFFFFu;
    void *cur_mod = 0;
    for (const ns_sdk_import_entry *e = __ns_sdk_imports_start; e < __ns_sdk_imports_end; ++e) {
        const char *dll = (const char *)(__ImageBase + e->dll_rva);
        const char *sym = (const char *)(__ImageBase + e->sym_rva);
        if (e->dll_rva != prev_dll_rva) {
            cur_mod = ns_win_load_sdk_dll(dll);
            if (!cur_mod) ns_win_die_import("ns: failed to load SDK library ", dll, 0, 0);
            prev_dll_rva = e->dll_rva;
        }
        void *fn = GetProcAddress(cur_mod, sym);
        if (!fn) ns_win_die_import("ns: missing symbol ", sym, " in ", dll);
        *(void **)((uintptr_t)__ImageBase + e->slot_rva) = fn;
    }
}

void __cdecl mainCRTStartup(void) {
    _configure_narrow_argv(1);
    _initialize_narrow_environment();
    ns_win_bind_sdk_imports();
    for (const ns_crt_init_fn *fn = &__xc_a; fn < &__xc_z; ++fn) {
        if (*fn) (*fn)();
    }
    int *pargc = __p___argc();
    char ***pargv = __p___argv();
    int argc = pargc ? *pargc : 0;
    char **argv = pargv ? *pargv : 0;
    int rc = main(argc, argv);
    fflush(0);
    exit(rc);
}

// Standalone memory primitives so user executables never import vcruntime140.dll.
// Compile this file with /Oi- so MSVC does not lower these loops back into calls.
#if defined(_MSC_VER)
#pragma optimize("", off)
#endif

void *__cdecl memcpy(void *dst, const void *src, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    while (n--) *d++ = *s++;
    return dst;
}

void *__cdecl memmove(void *dst, const void *src, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    if (d < s) {
        while (n--) *d++ = *s++;
    } else if (d > s) {
        d += n;
        s += n;
        while (n--) *--d = *--s;
    }
    return dst;
}

void *__cdecl memset(void *dst, int value, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    unsigned char v = (unsigned char)value;
    while (n--) *d++ = v;
    return dst;
}

int __cdecl memcmp(const void *a, const void *b, size_t n) {
    const unsigned char *pa = (const unsigned char *)a;
    const unsigned char *pb = (const unsigned char *)b;
    while (n--) {
        if (*pa != *pb) return (int)*pa - (int)*pb;
        ++pa;
        ++pb;
    }
    return 0;
}

const void *__cdecl memchr(const void *s, int c, size_t n) {
    const unsigned char *p = (const unsigned char *)s;
    unsigned char ch = (unsigned char)c;
    while (n--) {
        if (*p == ch) return p;
        ++p;
    }
    return 0;
}

const char *__cdecl strchr(const char *s, int c) {
    char ch = (char)c;
    for (;;) {
        if (*s == ch) return s;
        if (!*s) return 0;
        ++s;
    }
}

const char *__cdecl strrchr(const char *s, int c) {
    char ch = (char)c;
    const char *last = 0;
    for (;;) {
        if (*s == ch) last = s;
        if (!*s) return last;
        ++s;
    }
}

const char *__cdecl strstr(const char *haystack, const char *needle) {
    if (!*needle) return haystack;
    for (; *haystack; ++haystack) {
        const char *h = haystack;
        const char *n = needle;
        while (*h && *n && *h == *n) {
            ++h;
            ++n;
        }
        if (!*n) return haystack;
    }
    return 0;
}

#if defined(_MSC_VER)
#pragma optimize("", on)
#endif
