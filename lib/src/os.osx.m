#include <TargetConditionals.h>
#if TARGET_OS_OSX

#include "os.h"

#include <Cocoa/Cocoa.h>
#include <CoreServices/CoreServices.h>
#include <stdio.h>
#include <fts.h>
#include <sys/stat.h>
#include <time.h>
#include <stdatomic.h>
#include <string.h>

static FSEventStreamRef os_watch_stream = NULL;
static dispatch_queue_t os_watch_queue = NULL;
static _Atomic i32 os_watch_changed = 0;
static char os_watch_path[4096] = {0};

static uint64_t os_watch_snapshot;
static uint64_t os_watch_next_scan;

static bool os_watch_ignored(const char *path) {
    size_t len = strlen(path);
    if (strstr(path, "/.bin/") || (len >= 5 && strcmp(path + len - 5, "/.bin") == 0)) return true;
    return strstr(path, "/.git/") || strstr(path, "/.ns/chat/") || strstr(path, "/bin/ns_lens");
}

// FSEvents can be unavailable in sandboxed processes. Combine per-entry
// hashes without depending on directory enumeration order.
static bool os_watch_scan(uint64_t *snapshot) {
    char *roots[] = {os_watch_path, NULL};
    FTS *tree = fts_open(roots, FTS_PHYSICAL | FTS_COMFOLLOW | FTS_NOCHDIR, NULL);
    if (!tree) return false;
    uint64_t result = 0;
    bool valid = false;
    FTSENT *entry;
    while ((entry = fts_read(tree))) {
        if (entry->fts_level == 0 && entry->fts_info == FTS_D) valid = true;
        if (entry->fts_info != FTS_D && entry->fts_info != FTS_F && entry->fts_info != FTS_SL) continue;
        if (os_watch_ignored(entry->fts_path) || !strcmp(entry->fts_name, ".git")) {
            if (entry->fts_info == FTS_D) fts_set(tree, entry, FTS_SKIP);
            continue;
        }
        const struct stat *st = entry->fts_statp;
        uint64_t hash = st->st_ino;
        for (const unsigned char *p = (const unsigned char *)entry->fts_path; *p; p++) {
            hash = (hash ^ *p) * 1099511628211ULL;
        }
        if (entry->fts_info != FTS_D) {
            hash = (hash ^ st->st_size) * 1099511628211ULL;
            hash = (hash ^ st->st_mtimespec.tv_sec) * 1099511628211ULL;
            hash ^= st->st_mtimespec.tv_nsec;
        }
        result += hash;
    }
    fts_close(tree);
    *snapshot = result;
    return valid;
}

static void os_watch_callback(ConstFSEventStreamRef stream, void *info, size_t count,
                              void *event_paths, const FSEventStreamEventFlags flags[],
                              const FSEventStreamEventId ids[]) {
    ns_unused(stream);
    ns_unused(info);
    ns_unused(flags);
    ns_unused(ids);
    char **paths = (char**)event_paths;
    for (size_t i = 0; i < count; i++) {
        const char *path = paths[i];
        if (!path) continue;
        if (os_watch_ignored(path)) continue;
        atomic_store(&os_watch_changed, 1);
        break;
    }
}

void os_watch_stop(void) {
    if (os_watch_stream) {
        FSEventStreamStop(os_watch_stream);
        FSEventStreamInvalidate(os_watch_stream);
        FSEventStreamRelease(os_watch_stream);
        os_watch_stream = NULL;
    }
    os_watch_path[0] = '\0';
    atomic_store(&os_watch_changed, 0);
}

i32 os_watch_start(const char *path) {
    if (!path || !path[0]) {
        os_watch_stop();
        return 0;
    }
    if (strcmp(os_watch_path, path) == 0) {
        return 1;
    }
    os_watch_stop();
    if (strlen(path) >= sizeof(os_watch_path)) return 0;
    CFStringRef root = CFStringCreateWithCString(kCFAllocatorDefault, path, kCFStringEncodingUTF8);
    if (!root) return 0;
    const void *values[] = {root};
    CFArrayRef paths = CFArrayCreate(kCFAllocatorDefault, values, 1, &kCFTypeArrayCallBacks);
    FSEventStreamContext context = {0, NULL, NULL, NULL, NULL};
    os_watch_stream = FSEventStreamCreate(kCFAllocatorDefault, os_watch_callback, &context, paths,
        kFSEventStreamEventIdSinceNow, 0.05,
        kFSEventStreamCreateFlagFileEvents | kFSEventStreamCreateFlagNoDefer | kFSEventStreamCreateFlagWatchRoot);
    CFRelease(paths);
    CFRelease(root);
    if (os_watch_stream) {
        if (!os_watch_queue) os_watch_queue = dispatch_queue_create("ns.workspace.watch", DISPATCH_QUEUE_SERIAL);
        FSEventStreamSetDispatchQueue(os_watch_stream, os_watch_queue);
        if (!FSEventStreamStart(os_watch_stream)) {
            FSEventStreamInvalidate(os_watch_stream);
            FSEventStreamRelease(os_watch_stream);
            os_watch_stream = NULL;
        }
    }
    snprintf(os_watch_path, sizeof(os_watch_path), "%s", path);
    os_watch_next_scan = 0;
    if (!os_watch_stream && !os_watch_scan(&os_watch_snapshot)) {
        os_watch_stop();
        return 0;
    }
    return 1;
}

i32 os_watch_poll(void) {
    if (!os_watch_stream && os_watch_path[0]) {
        uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC);
        if (now < os_watch_next_scan) return 0;
        os_watch_next_scan = now + 250000000ULL;
        uint64_t snapshot;
        os_watch_scan(&snapshot);
        bool changed = snapshot != os_watch_snapshot;
        os_watch_snapshot = snapshot;
        return changed;
    }
    return atomic_exchange(&os_watch_changed, 0);
}

#ifdef NS_MACOS
// macOS-specific OS functions
// File system, process management, etc.

#endif // NS_MACOS

const char *os_open_file_dialog(const char *title) {
    static char path[4096];
    path[0] = '\0';

    @autoreleasepool {
        __block NSString *selected = NULL;
        void (^show_panel)(void) = ^{
            NSOpenPanel *panel = [NSOpenPanel openPanel];
            panel.canChooseFiles = YES;
            panel.canChooseDirectories = NO;
            panel.allowsMultipleSelection = NO;
            if (title && title[0] != '\0') {
                panel.message = [NSString stringWithUTF8String:title];
            }

            if ([panel runModal] == NSModalResponseOK) {
                selected = [[panel URL] path];
                [selected retain];
            }
        };

        if ([NSThread isMainThread]) {
            show_panel();
        } else {
            dispatch_sync(dispatch_get_main_queue(), show_panel);
        }

        if (selected) {
            const char *fs_path = [selected fileSystemRepresentation];
            if (fs_path) {
                strncpy(path, fs_path, sizeof(path) - 1);
                path[sizeof(path) - 1] = '\0';
            }
            [selected release];
        }
    }

    return path;
}

const char *os_save_file_dialog(const char *title, const char *suggested_name) {
    static char path[4096];
    path[0] = '\0';
    @autoreleasepool {
        __block NSString *selected = NULL;
        void (^show_panel)(void) = ^{
            NSSavePanel *panel = [NSSavePanel savePanel];
            panel.canCreateDirectories = YES;
            if (title && title[0]) panel.message = [NSString stringWithUTF8String:title];
            if (suggested_name && suggested_name[0]) panel.nameFieldStringValue = [NSString stringWithUTF8String:suggested_name];
            if ([panel runModal] == NSModalResponseOK) selected = [[[panel URL] path] retain];
        };
        if ([NSThread isMainThread]) show_panel();
        else dispatch_sync(dispatch_get_main_queue(), show_panel);
        if (selected) {
            snprintf(path, sizeof(path), "%s", [selected fileSystemRepresentation]);
            [selected release];
        }
    }
    return path;
}

const char *os_open_folder_dialog(const char *title) {
    static char path[4096];
    path[0] = '\0';
    @autoreleasepool {
        __block NSString *selected = NULL;
        void (^show_panel)(void) = ^{
            NSOpenPanel *panel = [NSOpenPanel openPanel];
            panel.canChooseFiles = NO;
            panel.canChooseDirectories = YES;
            panel.canCreateDirectories = YES;
            panel.allowsMultipleSelection = NO;
            if (title && title[0]) panel.message = [NSString stringWithUTF8String:title];
            if ([panel runModal] == NSModalResponseOK) {
                selected = [[[panel URL] path] retain];
            }
        };
        if ([NSThread isMainThread]) show_panel();
        else dispatch_sync(dispatch_get_main_queue(), show_panel);
        if (selected) {
            snprintf(path, sizeof(path), "%s", [selected fileSystemRepresentation]);
            [selected release];
        }
    }
    return path;
}

i32 os_launch_ns_project(const char *folder, const char *entry) {
    if (!folder || !folder[0] || !entry || !entry[0]) return 0;
    @autoreleasepool {
        NSString *executable = [[[NSProcessInfo processInfo] arguments] firstObject];
        if (![executable isAbsolutePath]) {
            executable = [[[NSFileManager defaultManager] currentDirectoryPath] stringByAppendingPathComponent:executable];
        }
        NSTask *task = [[NSTask alloc] init];
        task.launchPath = executable;
        task.arguments = @[@"run", [NSString stringWithUTF8String:entry]];
        task.currentDirectoryPath = [NSString stringWithUTF8String:folder];
        NSMutableDictionary *environment = [[[NSProcessInfo processInfo] environment] mutableCopy];
        environment[@"NSCODE_NATIVE_ENTRY"] = [NSString stringWithUTF8String:entry];
        task.environment = environment;
        [environment release];
        @try {
            [task launch];
        } @catch (NSException *exception) {
            ns_unused(exception);
            [task release];
            return 0;
        }
        [task release];
    }
    return 1;
}

static NSURL *os_local_url(const char *path) {
    NSString *name = path ? [NSString stringWithUTF8String:path] : nil;
    return name.length ? [NSURL fileURLWithPath:name] : nil;
}

i32 os_open_path(const char *path) {
    NSURL *url = os_local_url(path);
    return url && [[NSWorkspace sharedWorkspace] openURL:url];
}

i32 os_copy_file_url(const char *path) {
    NSURL *url = os_local_url(path);
    if (!url || ![url checkResourceIsReachableAndReturnError:NULL]) return 0;
    NSPasteboard *board = [NSPasteboard generalPasteboard];
    [board clearContents];
    return [board writeObjects:@[url]];
}

i32 os_trash_path(const char *path) {
    NSURL *url = os_local_url(path);
    return url && [[NSFileManager defaultManager] trashItemAtURL:url resultingItemURL:NULL error:NULL];
}

i32 os_share_file(const char *path) {
    if (!path || !path[0]) return 0;
    NSString *name = [NSString stringWithUTF8String:path];
    if (!name || ![[NSFileManager defaultManager] fileExistsAtPath:name]) return 0;
    NSURL *url = [NSURL fileURLWithPath:name];
    dispatch_async(dispatch_get_main_queue(), ^{
        [[NSWorkspace sharedWorkspace] activateFileViewerSelectingURLs:@[url]];
    });
    return 1;
}

i32 os_save_to_photos(const char *path) {
    ns_unused(path);
    return 0;
}

ns_bool os_is_dark_mode(void) {
    @autoreleasepool {
        if (NSApp && [NSApp respondsToSelector:@selector(effectiveAppearance)]) {
            NSAppearance *eff = [NSApp effectiveAppearance];
            if (eff) {
                NSAppearanceName best = [eff bestMatchFromAppearancesWithNames:@[NSAppearanceNameDarkAqua, NSAppearanceNameAqua]];
                if (best) return [best isEqualToString:NSAppearanceNameDarkAqua];
            }
        }
        NSString *style = [[NSUserDefaults standardUserDefaults] stringForKey:@"AppleInterfaceStyle"];
        return style && [style isEqualToString:@"Dark"];
    }
}

const char *os_device_name(void) {
    static char name[256];
    name[0] = '\0';
    @autoreleasepool {
        NSString *host = [[NSHost currentHost] localizedName];
        if (!host || host.length == 0) host = [[NSProcessInfo processInfo] hostName];
        if (host && host.length > 0) {
            snprintf(name, sizeof(name), "%s", [host UTF8String] ?: "Mac");
        } else {
            snprintf(name, sizeof(name), "Mac");
        }
    }
    return name;
}

#endif
