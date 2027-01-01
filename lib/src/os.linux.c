#include "os.h"

#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

static int os_watch_fd = -1;
static char os_watch_path[4096] = {0};

void os_watch_stop(void) {
    if (os_watch_fd >= 0) close(os_watch_fd);
    os_watch_fd = -1;
    os_watch_path[0] = '\0';
}

static void os_watch_add_tree(const char *path) {
    if (!path || os_watch_fd < 0) return;
    inotify_add_watch(os_watch_fd, path, IN_CREATE | IN_DELETE | IN_MODIFY | IN_MOVED_FROM | IN_MOVED_TO | IN_ATTRIB | IN_CLOSE_WRITE);
    DIR *dir = opendir(path);
    if (!dir) return;
    struct dirent *item;
    while ((item = readdir(dir)) != NULL) {
        if (strcmp(item->d_name, ".") == 0 || strcmp(item->d_name, "..") == 0 ||
            strcmp(item->d_name, ".git") == 0 || strcmp(item->d_name, ".bin") == 0) continue;
        char child[4096];
        snprintf(child, sizeof(child), "%s/%s", path, item->d_name);
        if (strstr(child, "/bin/ns_lens")) continue;
        struct stat info;
        if (lstat(child, &info) == 0 && S_ISDIR(info.st_mode) && !S_ISLNK(info.st_mode)) os_watch_add_tree(child);
    }
    closedir(dir);
}

i32 os_watch_start(const char *path) {
    if (!path || !path[0]) {
        os_watch_stop();
        return 0;
    }
    if (os_watch_fd >= 0 && strcmp(os_watch_path, path) == 0) {
        os_watch_add_tree(path);
        return 1;
    }
    os_watch_stop();
    os_watch_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (os_watch_fd < 0) return 0;
    os_watch_add_tree(path);
    snprintf(os_watch_path, sizeof(os_watch_path), "%s", path);
    return 1;
}

i32 os_watch_poll(void) {
    if (os_watch_fd < 0) return 0;
    _Alignas(struct inotify_event) char events[16384];
    ssize_t count = read(os_watch_fd, events, sizeof(events));
    for (ssize_t i = 0; i < count;) {
        const struct inotify_event *event = (const struct inotify_event *)(events + i);
        if (!(event->mask & IN_ISDIR) || !event->len || strcmp(event->name, ".bin") != 0) return 1;
        i += sizeof(*event) + event->len;
    }
    return 0;
}

#ifdef NS_LINUX
// Linux-specific OS functions
// File system, process management, etc.

#endif // NS_LINUX

const char *os_open_file_dialog(const char *title) {
    ns_unused(title);
    return "";
}

const char *os_save_file_dialog(const char *title, const char *suggested_name) {
    ns_unused(title);
    ns_unused(suggested_name);
    return "";
}

const char *os_open_folder_dialog(const char *title) {
    ns_unused(title);
    return "";
}

i32 os_launch_ns_project(const char *folder, const char *entry) {
    ns_unused(folder);
    ns_unused(entry);
    return 0;
}

ns_bool os_is_dark_mode(void) {
    return true;
}

const char *os_device_name(void) {
    static char name[256];
    if (gethostname(name, sizeof(name) - 1) != 0 || !name[0]) {
        snprintf(name, sizeof(name), "Linux");
    }
    name[sizeof(name) - 1] = '\0';
    return name;
}
