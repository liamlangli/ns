#pragma once

#include <stdio.h>
#ifdef _WIN32
#include <windows.h>

// A reader may have the old snapshot open without FILE_SHARE_DELETE.
// Allow a short overlap without deleting the last complete snapshot.
static inline BOOL ns_os_replace_file_win(const wchar_t *from, const wchar_t *to) {
    for (int attempt = 0; ; ++attempt) {
        if (MoveFileExW(from, to, MOVEFILE_REPLACE_EXISTING)) return TRUE;
        DWORD error = GetLastError();
        if (attempt >= 4 || (error != ERROR_SHARING_VIOLATION && error != ERROR_ACCESS_DENIED)) return FALSE;
        Sleep(1);
    }
}
#endif

// Paths passed to std.open, the compiler and the standalone runtime use
// UTF-8. Keep the CRT fallback for legacy paths in the local code page.
static inline FILE *ns_os_fopen(const char *path, const char *mode) {
    if (!path || !*path || !mode || !*mode) return NULL;
#ifdef _WIN32
    wchar_t wide_path[4096], wide_mode[32];
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide_path, 4096) > 0 &&
        MultiByteToWideChar(CP_UTF8, 0, mode, -1, wide_mode, 32) > 0)
        return _wfopen(wide_path, wide_mode);
#endif
    return fopen(path, mode);
}
