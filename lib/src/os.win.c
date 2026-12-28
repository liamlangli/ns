#include "os.h"

#ifdef NS_WIN
#include <windows.h>
#include <commdlg.h>
#include <shlobj.h>
#include <stddef.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

// Windows-specific OS functions
// File system, process management, etc.

#endif // NS_WIN

#define OS_WATCH_BUF_SIZE 65536
#define OS_WATCH_NOTIFY_FILTER \
    (FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | \
     FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE | \
     FILE_NOTIFY_CHANGE_ATTRIBUTES)

static HANDLE os_watch_dir = INVALID_HANDLE_VALUE;
static HANDLE os_watch_event = NULL;
static OVERLAPPED os_watch_ov;
static ns_bool os_watch_pending = false;
static char os_watch_path[4096] = {0};
// DWORD-aligned storage for FILE_NOTIFY_INFORMATION records.
static DWORD os_watch_buf[OS_WATCH_BUF_SIZE / sizeof(DWORD)];

static ns_bool os_watch_utf8_to_wide(const char *text, wchar_t *wide, i32 cap) {
    if (!text || !wide || cap <= 0) return false;
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, wide, cap) > 0) return true;
    return MultiByteToWideChar(CP_ACP, 0, text, -1, wide, cap) > 0;
}

static wchar_t os_watch_ascii_lower(wchar_t ch) {
    if (ch >= L'A' && ch <= L'Z') return (wchar_t)(ch + (L'a' - L'A'));
    if (ch == L'\\') return L'/';
    return ch;
}

static ns_bool os_watch_has_segment(const wchar_t *path, size_t len, const char *pattern) {
    size_t plen = strlen(pattern);
    if (plen == 0 || len < plen) return false;
    for (size_t i = 0; i + plen <= len; i++) {
        if (i > 0) {
            wchar_t prev = path[i - 1];
            if (prev != L'\\' && prev != L'/') continue;
        }
        size_t j = 0;
        for (; j < plen; j++) {
            wchar_t pc = os_watch_ascii_lower(path[i + j]);
            wchar_t qc = (wchar_t)(unsigned char)pattern[j];
            if (qc >= L'A' && qc <= L'Z') qc = (wchar_t)(qc + (L'a' - L'A'));
            if (pc != qc) break;
        }
        if (j == plen) {
            if (i + plen == len) return true;
            wchar_t next = path[i + plen];
            if (next == L'\\' || next == L'/') return true;
        }
    }
    return false;
}

static ns_bool os_watch_ignored(const wchar_t *rel, size_t len) {
    return os_watch_has_segment(rel, len, ".git") ||
           os_watch_has_segment(rel, len, ".ns/chat") ||
           os_watch_has_segment(rel, len, "bin/ns_lens");
}

// Wine maps a recursive notification to inotify watches on directories
// already registered with its server. Subscribe to every existing directory
// so the root also receives writes below it. Only a directory change needs
// a new walk. The normal Windows path uses one recursive request.
typedef struct os_watch_tree {
    HANDLE *dirs;
    size_t count;
    size_t capacity;
} os_watch_tree;

static os_watch_tree os_watch_nested;

static void os_watch_tree_close(os_watch_tree tree) {
    for (size_t i = 0; i < tree.count; i++) FindCloseChangeNotification(tree.dirs[i]);
    free(tree.dirs);
}

static void os_watch_tree_add(os_watch_tree *tree, wchar_t *path, size_t len, size_t root) {
    if (len + 3 >= 4096) return;
    if (tree->count == tree->capacity) {
        size_t capacity = tree->capacity ? tree->capacity * 2 : 32;
        HANDLE *dirs = realloc(tree->dirs, capacity * sizeof(*dirs));
        if (!dirs) return;
        tree->dirs = dirs;
        tree->capacity = capacity;
    }
    HANDLE dir = FindFirstChangeNotificationW(path, len == root, FILE_NOTIFY_CHANGE_DIR_NAME);
    if (dir == INVALID_HANDLE_VALUE) return;
    tree->dirs[tree->count++] = dir;
    wcscpy(path + len, L"\\*");
    WIN32_FIND_DATAW entry;
    HANDLE search = FindFirstFileW(path, &entry);
    if (search == INVALID_HANDLE_VALUE) return;
    do {
        if (!(entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
            (entry.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
            !wcscmp(entry.cFileName, L".") || !wcscmp(entry.cFileName, L"..")) continue;
        size_t end = len + 1 + wcslen(entry.cFileName);
        if (end >= 4096) continue;
        wcscpy(path + len + 1, entry.cFileName);
        if (!os_watch_ignored(path + root + 1, end - root - 1))
            os_watch_tree_add(tree, path, end, root);
    } while (FindNextFileW(search, &entry));
    FindClose(search);
}

static void os_watch_tree_refresh(void) {
    wchar_t path[4096];
    if (!os_watch_utf8_to_wide(os_watch_path, path, 4096)) return;
    os_watch_tree next = {0};
    size_t len = wcslen(path);
    os_watch_tree_add(&next, path, len, len);
    os_watch_tree_close(os_watch_nested);
    os_watch_nested = next;
}

static ns_bool os_watch_arm(void) {
    if (os_watch_dir == INVALID_HANDLE_VALUE || !os_watch_event) return false;
    ResetEvent(os_watch_event);
    ZeroMemory(&os_watch_ov, sizeof(os_watch_ov));
    os_watch_ov.hEvent = os_watch_event;
    DWORD bytes = 0;
    BOOL ok = ReadDirectoryChangesW(os_watch_dir, os_watch_buf, OS_WATCH_BUF_SIZE, TRUE,
                                    OS_WATCH_NOTIFY_FILTER, &bytes, &os_watch_ov, NULL);
    if (ok || GetLastError() == ERROR_IO_PENDING) {
        os_watch_pending = true;
        return true;
    }
    os_watch_pending = false;
    return false;
}

void os_watch_stop(void) {
    os_watch_tree_close(os_watch_nested);
    memset(&os_watch_nested, 0, sizeof(os_watch_nested));
    if (os_watch_dir != INVALID_HANDLE_VALUE) {
        if (os_watch_pending) {
            CancelIoEx(os_watch_dir, &os_watch_ov);
            DWORD bytes = 0;
            GetOverlappedResult(os_watch_dir, &os_watch_ov, &bytes, TRUE);
            os_watch_pending = false;
        }
        CloseHandle(os_watch_dir);
        os_watch_dir = INVALID_HANDLE_VALUE;
    }
    if (os_watch_event) {
        CloseHandle(os_watch_event);
        os_watch_event = NULL;
    }
    os_watch_path[0] = '\0';
}

i32 os_watch_start(const char *path) {
    if (!path || !path[0]) {
        os_watch_stop();
        return 0;
    }
    if (os_watch_dir != INVALID_HANDLE_VALUE && strcmp(os_watch_path, path) == 0) {
        if (!os_watch_pending) os_watch_arm();
        return 1;
    }
    os_watch_stop();
    wchar_t wide[4096];
    if (os_watch_utf8_to_wide(path, wide, 4096)) {
        os_watch_dir = CreateFileW(wide, FILE_LIST_DIRECTORY,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   NULL, OPEN_EXISTING,
                                   FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, NULL);
    } else {
        os_watch_dir = CreateFileA(path, FILE_LIST_DIRECTORY,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   NULL, OPEN_EXISTING,
                                   FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, NULL);
    }
    if (os_watch_dir == INVALID_HANDLE_VALUE) return 0;
    os_watch_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!os_watch_event || !os_watch_arm()) {
        os_watch_stop();
        return 0;
    }
    snprintf(os_watch_path, sizeof(os_watch_path), "%s", path);
    if (GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version")) os_watch_tree_refresh();
    return 1;
}

i32 os_watch_poll(void) {
    if (os_watch_dir == INVALID_HANDLE_VALUE || !os_watch_event) return 0;
    if (!os_watch_pending && !os_watch_arm()) return 0;
    i32 changed = 0;
    for (i32 pass = 0; pass < 16 && os_watch_pending; pass++) {
        if (WaitForSingleObject(os_watch_event, 0) != WAIT_OBJECT_0) break;
        DWORD bytes = 0;
        BOOL ok = GetOverlappedResult(os_watch_dir, &os_watch_ov, &bytes, FALSE);
        if (!ok) {
            DWORD err = GetLastError();
            if (err == ERROR_IO_INCOMPLETE) break;
            os_watch_pending = false;
            if (err == ERROR_NOTIFY_ENUM_DIR) {
                changed = 1;
                os_watch_arm();
            }
            break;
        }
        os_watch_pending = false;
        if (bytes == 0) {
            changed = 1;
        } else {
            const u8 *base = (const u8 *)os_watch_buf;
            size_t offset = 0;
            const size_t name_hdr = offsetof(FILE_NOTIFY_INFORMATION, FileName);
            while (offset + name_hdr <= (size_t)bytes) {
                const FILE_NOTIFY_INFORMATION *info = (const FILE_NOTIFY_INFORMATION *)(base + offset);
                size_t name_bytes = (size_t)info->FileNameLength;
                if (name_bytes <= (size_t)bytes - (offset + name_hdr)) {
                    size_t wlen = name_bytes / sizeof(wchar_t);
                    if (!os_watch_ignored(info->FileName, wlen)) {
                        changed = 1;
                    }
                }
                if (info->NextEntryOffset == 0) break;
                size_t step = (size_t)info->NextEntryOffset;
                if (step > (size_t)bytes - offset) break;
                offset += step;
            }
        }
        os_watch_arm();
    }
    if (os_watch_nested.count && WaitForSingleObject(os_watch_nested.dirs[0], 0) == WAIT_OBJECT_0)
        os_watch_tree_refresh();
    return changed;
}

const char *os_open_file_dialog(const char *title) {
    static char path[MAX_PATH];
    path[0] = '\0';

    OPENFILENAMEA ofn;
    ZeroMemory(&ofn, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.lpstrFile = path;
    ofn.nMaxFile = sizeof(path);
    ofn.lpstrTitle = title && title[0] ? title : "Open Profile";
    ofn.lpstrFilter = "Profile Files\0*.profile;*.txt;*.*\0All Files\0*.*\0";
    ofn.nFilterIndex = 1;
    ofn.Flags = OFN_PATHMUSTEXIST | OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;

    if (!GetOpenFileNameA(&ofn)) {
        path[0] = '\0';
    }

    return path;
}

const char *os_save_file_dialog(const char *title, const char *suggested_name) {
    static char path[MAX_PATH];
    path[0] = '\0';
    if (suggested_name && suggested_name[0]) snprintf(path, sizeof(path), "%s", suggested_name);
    OPENFILENAMEA dialog = {0};
    dialog.lStructSize = sizeof(dialog);
    dialog.lpstrFile = path;
    dialog.nMaxFile = sizeof(path);
    dialog.lpstrTitle = title && title[0] ? title : "Save File";
    dialog.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;
    if (!GetSaveFileNameA(&dialog)) path[0] = '\0';
    return path;
}

const char *os_open_folder_dialog(const char *title) {
    static char path[MAX_PATH];
    path[0] = '\0';
    HRESULT ole = OleInitialize(NULL);
    BROWSEINFOA info;
    ZeroMemory(&info, sizeof(info));
    info.lpszTitle = title && title[0] ? title : "Open Folder";
    info.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    LPITEMIDLIST item = SHBrowseForFolderA(&info);
    if (item) {
        SHGetPathFromIDListA(item, path);
        CoTaskMemFree(item);
    }
    if (ole == S_OK || ole == S_FALSE) OleUninitialize();
    return path;
}

i32 os_launch_ns_project(const char *folder, const char *entry) {
    if (!folder || !folder[0] || !entry || !entry[0]) return 0;
    char exe[MAX_PATH];
    if (!GetModuleFileNameA(NULL, exe, sizeof(exe))) return 0;
    char command[8192];
    snprintf(command, sizeof(command), "\"%s\" run \"%s\"", exe, entry);
    STARTUPINFOA startup;
    PROCESS_INFORMATION process;
    ZeroMemory(&startup, sizeof(startup));
    ZeroMemory(&process, sizeof(process));
    startup.cb = sizeof(startup);
    char old_entry[4096];
    DWORD old_len = GetEnvironmentVariableA("NSCODE_NATIVE_ENTRY", old_entry, sizeof(old_entry));
    SetEnvironmentVariableA("NSCODE_NATIVE_ENTRY", entry);
    BOOL launched = CreateProcessA(exe, command, NULL, NULL, FALSE, 0, NULL, folder, &startup, &process);
    if (old_len > 0 && old_len < (DWORD)sizeof(old_entry)) SetEnvironmentVariableA("NSCODE_NATIVE_ENTRY", old_entry);
    else SetEnvironmentVariableA("NSCODE_NATIVE_ENTRY", NULL);
    if (!launched) return 0;
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return 1;
}
