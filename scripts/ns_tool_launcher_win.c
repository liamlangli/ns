// nsc.exe and ns_cook.exe launch their respective native programs. Forward
// CRT-decoded arguments through NS_ARGn without a round trip through cmd.exe.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

// Console handles support VT only after it has been enabled. A pipe or
// file should receive plain build metrics unless colour is forced.
static const wchar_t *console_style(HANDLE out, DWORD *restore) {
    DWORD mode = 0;
    int terminal = GetConsoleMode(out, &mode);
    const wchar_t *color = _wgetenv(L"NS_COLOR");
    int force = color && !wcscmp(color, L"1");
    if (!terminal && !force) return L"log";
    const wchar_t *off = _wgetenv(L"NO_COLOR");
    if ((off && *off) || (color && !wcscmp(color, L"0"))) return L"plain";
    if (terminal) {
        DWORD vt = mode | ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING;
        if (vt != mode) {
            if (!SetConsoleMode(out, vt)) return L"plain";
            *restore = mode;
        }
    }
    return L"color";
}

static int launch(const wchar_t *path) {
    STARTUPINFOW startup = {sizeof(startup)};
    PROCESS_INFORMATION process;
    if (!CreateProcessW(path, NULL, NULL, NULL, TRUE, 0, NULL, NULL, &startup, &process)) return -1;
    CloseHandle(process.hThread);
    DWORD status = 1;
    if (WaitForSingleObject(process.hProcess, INFINITE) == WAIT_OBJECT_0)
        GetExitCodeProcess(process.hProcess, &status);
    CloseHandle(process.hProcess);
    return (int)status;
}

static int configure_cook(wchar_t *path, wchar_t *name, size_t capacity) {
    if (wcscpy_s(name, capacity, L"..\\nscode\\ns_cook")) return 0;
    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES &&
        wcscpy_s(name, capacity, L"..\\share\\nscode\\ns_cook")) return 0;
    if (!SetEnvironmentVariableW(L"NS_COOK_ROOT", path)) return 0;
    if (!GetEnvironmentVariableW(L"NS_ASTCENC", NULL, 0) &&
        !GetEnvironmentVariableW(L"NS_COOK_ASTCENC", NULL, 0)) {
        if (wcscpy_s(name, capacity, L"astcenc.exe")) return 0;
        if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES) {
            if (!SetEnvironmentVariableW(L"NS_ASTCENC", path)) return 0;
        } else {
            wchar_t paths[32768], encoder[32768];
            DWORD n = GetEnvironmentVariableW(L"PATH", paths, _countof(paths));
            if (n && n < _countof(paths)) {
                n = SearchPathW(paths, L"astcenc.exe", NULL, _countof(encoder), encoder, NULL);
                if (n && n < _countof(encoder) && !SetEnvironmentVariableW(L"NS_ASTCENC", encoder)) return 0;
            }
        }
    }
    return 1;
}

int wmain(int argc, wchar_t **argv) {
    static wchar_t path[32768];
    DWORD n = GetModuleFileNameW(NULL, path, _countof(path));
    if (!n || n >= _countof(path)) return 1;
    wchar_t *name = wcsrchr(path, L'\\');
    if (!name) return 1;
    ++name;
    size_t capacity = _countof(path) - (name - path);
#ifdef NS_PORTABLE_APP
#define NS_APP_NAME_(word) L##word
#define NS_APP_NAME_STR(word) NS_APP_NAME_(#word)
#define NS_APP_NAME(word) NS_APP_NAME_STR(word)
#define NS_APP_WORD NS_APP_NAME(NS_PORTABLE_APP)
    // A binary-only distribution can ship one app without the compiler SDK.
    // Match the installed ns <app> argument convention, including Unicode.
    if (argc < 2 || wcscmp(argv[1], NS_APP_WORD)) {
        fwprintf(stderr, L"Usage: ns %ls [arguments]\n", NS_APP_WORD);
        return 2;
    }
    if (wcscpy_s(name, capacity, L"assets") || !SetEnvironmentVariableW(L"NS_UI_ASSET_ROOT", path)) return 1;
    if (wcscpy_s(name, capacity, L"ns_" NS_APP_WORD L".exe")) return 1;
    --argc;
    ++argv;
    const int cook = 0;
    const int compiler = 0;
#else
    int cook = !_wcsicmp(name, L"ns_cook.exe");
    const int compiler = !cook;
    if (cook) {
        int help = argc == 2 && (!wcscmp(argv[1], L"--help") || !wcscmp(argv[1], L"-h"));
        if (argc != 4) {
            fprintf(help ? stdout : stderr, "Usage: ns_cook PROJECT_ROOT PLATFORM OUTPUT\n");
            return help ? 0 : 2;
        }
        if (!configure_cook(path, name, capacity)) return 1;
    } else if (!SetEnvironmentVariableW(L"NS_NSC_LAUNCHER", path)) return 1;
    if (wcscpy_s(name, capacity, cook ? L".ns_cook.exe" : L".nsc.exe")) return 1;

#endif
    wchar_t key[32];
    swprintf_s(key, _countof(key), L"%d", argc - 1);
    if (!SetEnvironmentVariableW(L"NS_ARGC", key)) return 1;
    int session = 0;
    for (int i = 1; i < argc; ++i) {
        swprintf_s(key, _countof(key), L"NS_ARG%d", i - 1);
        const wchar_t *arg = argv[i];
        wchar_t absolute[32768];
        // Like the POSIX launcher, accept a relative project or output. Leave
        // drive-relative paths and parent components for ns_cook to reject.
        if (cook && i != 2 && arg[0] && arg[0] != L'/' && arg[0] != L'\\' && arg[1] != L':') {
            n = GetCurrentDirectoryW(_countof(absolute), absolute);
            if (!n || n >= _countof(absolute)) return 1;
            if (absolute[n - 1] != L'\\' && wcscat_s(absolute, _countof(absolute), L"\\")) return 1;
            if (wcscat_s(absolute, _countof(absolute), arg)) return 1;
            arg = absolute;
        }
        if (!SetEnvironmentVariableW(key, arg)) return 1;
        if (compiler && !wcscmp(argv[1], L"build") && !wcscmp(argv[i], L"--session")) session = 1;
    }
    if (session && !SetEnvironmentVariableW(L"NS_NSC_SUPERVISED", L"1")) return 1;
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD restore = MAXDWORD;
    if (compiler && argc > 1 && (!wcscmp(argv[1], L"build") || !wcscmp(argv[1], L"run") ||
                              !wcscmp(argv[1], L"--cpu"))) {
        SetEnvironmentVariableW(L"NS_NSC_CONSOLE", console_style(out, &restore));
    }
    int rc;
    do {
        rc = launch(path);
    } while (session && rc == 75);
    DWORD error = GetLastError();
    if (restore != MAXDWORD) SetConsoleMode(out, restore);
    if (rc == -1) {
        fprintf(stderr, "cannot launch %ls (Windows error %lu)\n", name, error);
        return 1;
    }
    return rc;
}
