// Windows equivalent of nsc_launcher.sh. Forward CRT-decoded arguments
// without passing them through cmd.exe, including empty and quoted strings.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

static int launch(void) {
    static wchar_t path[32768];
    DWORD n = GetModuleFileNameW(NULL, path, _countof(path));
    if (!n || n >= _countof(path)) return -1;
    if (!SetEnvironmentVariableW(L"NS_NSC_LAUNCHER", path)) return -1;
    wchar_t *name = wcsrchr(path, L'\\');
    if (!name || wcscpy_s(name + 1, _countof(path) - (name + 1 - path), L".nsc.exe")) return -1;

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

int wmain(int argc, wchar_t **argv) {
    wchar_t key[32];
    swprintf_s(key, _countof(key), L"%d", argc - 1);
    if (!SetEnvironmentVariableW(L"NS_ARGC", key)) return 1;
    int session = 0;
    for (int i = 1; i < argc; ++i) {
        swprintf_s(key, _countof(key), L"NS_ARG%d", i - 1);
        if (!SetEnvironmentVariableW(key, argv[i])) return 1;
        if (!wcscmp(argv[1], L"build") && !wcscmp(argv[i], L"--session")) session = 1;
    }
    if (session && !SetEnvironmentVariableW(L"NS_NSC_SUPERVISED", L"1")) return 1;
    int rc;
    do {
        rc = launch();
    } while (session && rc == 75);
    if (rc == -1) {
        fprintf(stderr, "nsc: cannot launch .nsc.exe (Windows error %lu)\n", GetLastError());
        return 1;
    }
    return rc;
}
