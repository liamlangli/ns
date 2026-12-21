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

void __cdecl mainCRTStartup(void) {
    _configure_narrow_argv(1);
    _initialize_narrow_environment();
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
