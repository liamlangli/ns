#include "os.h"

#ifdef NS_WIN
#include <windows.h>
#include <commdlg.h>
#include <shlobj.h>
#include <stdio.h>
#include <string.h>

// Windows-specific OS functions
// File system, process management, etc.

#endif // NS_WIN

static HANDLE os_watch_handle = INVALID_HANDLE_VALUE;
static char os_watch_path[4096] = {0};

void os_watch_stop(void) {
    if (os_watch_handle != INVALID_HANDLE_VALUE) FindCloseChangeNotification(os_watch_handle);
    os_watch_handle = INVALID_HANDLE_VALUE;
    os_watch_path[0] = '\0';
}

i32 os_watch_start(const char *path) {
    if (!path || !path[0]) {
        os_watch_stop();
        return 0;
    }
    if (os_watch_handle != INVALID_HANDLE_VALUE && strcmp(os_watch_path, path) == 0) {
        return 1;
    }
    os_watch_stop();
    os_watch_handle = FindFirstChangeNotificationA(path, TRUE,
        FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
        FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_ATTRIBUTES);
    if (os_watch_handle == INVALID_HANDLE_VALUE) return 0;
    snprintf(os_watch_path, sizeof(os_watch_path), "%s", path);
    return 1;
}

i32 os_watch_poll(void) {
    if (os_watch_handle == INVALID_HANDLE_VALUE) return 0;
    if (WaitForSingleObject(os_watch_handle, 0) != WAIT_OBJECT_0) return 0;
    FindNextChangeNotification(os_watch_handle);
    return 1;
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
