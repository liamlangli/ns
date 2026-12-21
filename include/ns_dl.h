#pragma once

#include "ns_type.h"

#ifdef _WIN32
#include <windows.h>

static ns_thread_local char ns_dl_err_buf[512];

static inline void ns_dl_set_error(DWORD err) {
    if (!err) {
        ns_dl_err_buf[0] = '\0';
        return;
    }
    DWORD n = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                             NULL, err, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
                             ns_dl_err_buf, (DWORD)sizeof(ns_dl_err_buf) - 1, NULL);
    while (n > 0 && (ns_dl_err_buf[n - 1] == '\r' || ns_dl_err_buf[n - 1] == '\n' || ns_dl_err_buf[n - 1] == ' ')) {
        --n;
    }
    ns_dl_err_buf[n] = '\0';
}

static inline void *ns_dl_open(const char *path) {
    if (!path || !path[0]) {
        ns_dl_err_buf[0] = '\0';
        return (void *)GetModuleHandleW(NULL);
    }
    wchar_t wide[4096];
    int n = MultiByteToWideChar(CP_UTF8, 0, path, -1, wide, 4096);
    if (n <= 0) {
        ns_dl_set_error(GetLastError());
        return NULL;
    }
    wchar_t full[4096];
    const wchar_t *load_path = wide;
    DWORD fn = GetFullPathNameW(wide, 4096, full, NULL);
    if (fn > 0 && fn < 4096) load_path = full;
    HMODULE mod = LoadLibraryExW(load_path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!mod) mod = LoadLibraryW(load_path);
    if (!mod) ns_dl_set_error(GetLastError());
    else ns_dl_err_buf[0] = '\0';
    return (void *)mod;
}

static inline void *ns_dl_sym(void *handle, const char *name) {
    if (!name || !name[0]) return NULL;
    HMODULE mod = handle ? (HMODULE)handle : GetModuleHandleW(NULL);
    void *sym = (void *)GetProcAddress(mod, name);
    if (!sym) ns_dl_set_error(GetLastError());
    else ns_dl_err_buf[0] = '\0';
    return sym;
}

static inline int ns_dl_close(void *handle) {
    if (!handle) return 0;
    return FreeLibrary((HMODULE)handle) ? 0 : -1;
}

static inline const char *ns_dl_error(void) {
    return ns_dl_err_buf[0] ? ns_dl_err_buf : NULL;
}

static inline void ns_dl_clear_error(void) {
    ns_dl_err_buf[0] = '\0';
}

#define NS_DL_DEFAULT NULL

#else
#include <dlfcn.h>

static inline void *ns_dl_open(const char *path) {
    return dlopen(path, RTLD_LAZY | RTLD_GLOBAL);
}

static inline void *ns_dl_sym(void *handle, const char *name) {
    return dlsym(handle, name);
}

static inline int ns_dl_close(void *handle) {
    return handle ? dlclose(handle) : 0;
}

static inline const char *ns_dl_error(void) {
    return dlerror();
}

static inline void ns_dl_clear_error(void) {
    (void)dlerror();
}

#define NS_DL_DEFAULT RTLD_DEFAULT

#endif
