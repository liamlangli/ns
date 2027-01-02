#include "os.h"
#include "ns_os.h"
#include "ns_file.h"
#include "ns_sha256_core.h"

#include <locale.h>
#include <time.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#include <mach/mach.h>
#include <sys/sysctl.h>
#if TARGET_OS_OSX
#include <crt_externs.h>
#include <mach-o/dyld.h>
#endif
#endif

#ifdef NS_WIN
#include <windows.h>
#include <direct.h>
#include <io.h>
#include <psapi.h>
#include <wchar.h>
#else
#include <dirent.h>
#include <regex.h>
#include <poll.h>
#include <pthread.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#if !(defined(__APPLE__) && TARGET_OS_IPHONE)
#include <spawn.h>
extern char **environ;
#endif
#endif

#define OS_DEFAULT_ENTRIES 4096
#define OS_MAX_ENTRIES 16384
#define OS_MAX_PATH 4096
#define OS_MAX_NAME 256

typedef struct os_file_entry {
    // Offsets survive a growing path store. The basename is its suffix.
    size_t name;
    size_t path;
    i64 size;
    i32 depth;
    i32 parent;
    i32 is_dir;
} os_file_entry;

typedef struct os_scan_child {
    char name[OS_MAX_NAME];
    i64 size;
    i32 is_dir;
} os_scan_child;

static os_file_entry os_entries[OS_MAX_ENTRIES];
static i32 os_entry_count = 0;
static char *os_entry_paths;
static size_t os_entry_bytes, os_entry_capacity;
static ns_bool os_scan_failed;

// The directory table has one producer. A different thread may interrupt
// enumeration, but must still wait for the producer before starting again.
#ifdef NS_WIN
static volatile LONG os_scan_stop;
static void os_scan_set_stop(i32 value) { InterlockedExchange(&os_scan_stop, value); }
static i32 os_scan_stopped(void) { return InterlockedCompareExchange(&os_scan_stop, 0, 0); }
#else
static i32 os_scan_stop;
static void os_scan_set_stop(i32 value) { __atomic_store_n(&os_scan_stop, value, __ATOMIC_RELAXED); }
static i32 os_scan_stopped(void) { return __atomic_load_n(&os_scan_stop, __ATOMIC_RELAXED); }
#endif

void os_dir_scan_cancel(void) { os_scan_set_stop(1); }

#ifdef NS_WIN
// Nanoscript paths are UTF-8. Wide Win32 APIs keep names the process ACP
// cannot represent, such as the Chinese smoke-test directory.
static ns_bool os_win_utf8_to_wide(const char *text, wchar_t *wide, i32 cap) {
    if (!text || !wide || cap <= 0) return false;
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, wide, cap) > 0;
}

static ns_bool os_win_wide_to_utf8(const wchar_t *wide, char *text, i32 cap) {
    if (!wide || !text || cap <= 0) return false;
    return WideCharToMultiByte(CP_UTF8, 0, wide, -1, text, cap, NULL, NULL) > 0;
}

static FILE *os_fopen(const char *path, const char *mode) {
    wchar_t wide_path[OS_MAX_PATH];
    wchar_t wide_mode[8];
    if (path && mode && os_win_utf8_to_wide(path, wide_path, OS_MAX_PATH) &&
        MultiByteToWideChar(CP_UTF8, 0, mode, -1, wide_mode, 8) > 0) {
        return _wfopen(wide_path, wide_mode);
    }
    return fopen(path, mode);
}

static i32 os_win_mkdir(const char *path) {
    wchar_t wide[OS_MAX_PATH];
    if (os_win_utf8_to_wide(path, wide, OS_MAX_PATH)) return _wmkdir(wide);
    return _mkdir(path);
}

static DWORD os_win_attr(const char *path) {
    wchar_t wide[OS_MAX_PATH];
    if (os_win_utf8_to_wide(path, wide, OS_MAX_PATH)) return GetFileAttributesW(wide);
    return GetFileAttributesA(path);
}
#else
#define os_fopen fopen
#endif

i32 os_platform(void) {
#if defined(__APPLE__) && defined(TARGET_OS_VISION) && TARGET_OS_VISION
    return OS_PLATFORM_VISIONOS;
#elif defined(__APPLE__) && TARGET_OS_IOS
    return OS_PLATFORM_IOS;
#elif defined(__APPLE__) && TARGET_OS_OSX
    return OS_PLATFORM_MACOS;
#elif defined(NS_WIN) || defined(_WIN32)
    return OS_PLATFORM_WINDOWS;
#elif defined(NS_LINUX) || defined(__linux__)
    return OS_PLATFORM_LINUX;
#else
    return OS_PLATFORM_UNKNOWN;
#endif
}

i32 os_cpu_count(void) {
#ifdef NS_WIN
    DWORD count = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    return count > 0 && count <= INT_MAX ? (i32)count : 1;
#else
    long count = sysconf(_SC_NPROCESSORS_ONLN);
    return count > 0 && count <= INT_MAX ? (i32)count : 1;
#endif
}

i32 os_process_id(void) {
#ifdef NS_WIN
    return (i32)GetCurrentProcessId();
#else
    return (i32)getpid();
#endif
}

u64 os_process_memory(void) {
#if defined(__APPLE__)
    mach_task_basic_info_data_t info;
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                  (task_info_t)&info, &count) != KERN_SUCCESS) return 0;
    return (u64)info.resident_size;
#elif defined(NS_WIN)
    // Resolve from kernel32 to avoid adding a psapi link dependency.
    typedef BOOL (WINAPI *memory_info_fn)(HANDLE, PPROCESS_MEMORY_COUNTERS, DWORD);
    memory_info_fn query = (memory_info_fn)(void (*)(void))GetProcAddress(
        GetModuleHandleA("kernel32.dll"), "K32GetProcessMemoryInfo");
    PROCESS_MEMORY_COUNTERS info = {0};
    if (!query || !query(GetCurrentProcess(), &info, sizeof(info))) return 0;
    return (u64)info.WorkingSetSize;
#elif defined(__linux__)
    FILE *file = fopen("/proc/self/statm", "r");
    if (!file) return 0;
    unsigned long long pages = 0;
    int read = fscanf(file, "%*u %llu", &pages);
    fclose(file);
    long page_size = sysconf(_SC_PAGESIZE);
    return read == 1 && page_size > 0 ? (u64)pages * (u64)page_size : 0;
#else
    return 0;
#endif
}

u64 os_memory_total(void) {
#if defined(__APPLE__)
    u64 bytes = 0;
    size_t size = sizeof(bytes);
    return sysctlbyname("hw.memsize", &bytes, &size, NULL, 0) == 0 ? bytes : 0;
#elif defined(NS_WIN)
    MEMORYSTATUSEX info = {0};
    info.dwLength = sizeof(info);
    return GlobalMemoryStatusEx(&info) ? (u64)info.ullTotalPhys : 0;
#elif defined(__linux__)
    long pages = sysconf(_SC_PHYS_PAGES);
    long page_size = sysconf(_SC_PAGESIZE);
    return pages > 0 && page_size > 0 ? (u64)pages * (u64)page_size : 0;
#else
    return 0;
#endif
}

struct os_lock {
#ifdef NS_WIN
    SRWLOCK native;
#else
    pthread_mutex_t native;
#endif
};

struct os_semaphore {
#ifdef NS_WIN
    SRWLOCK lock;
    CONDITION_VARIABLE condition;
#else
    pthread_mutex_t lock;
    pthread_cond_t condition;
#endif
    i32 count;
    i32 max_count;
};

os_lock *os_lock_create(void) {
    os_lock *lock = (os_lock *)malloc(sizeof(os_lock));
    if (!lock) return NULL;
#ifdef NS_WIN
    InitializeSRWLock(&lock->native);
#else
    if (pthread_mutex_init(&lock->native, NULL) != 0) {
        free(lock);
        return NULL;
    }
#endif
    return lock;
}

i32 os_lock_acquire(os_lock *lock) {
    if (!lock) return 0;
#ifdef NS_WIN
    AcquireSRWLockExclusive(&lock->native);
    return 1;
#else
    return pthread_mutex_lock(&lock->native) == 0;
#endif
}

i32 os_lock_try_acquire(os_lock *lock) {
    if (!lock) return 0;
#ifdef NS_WIN
    return TryAcquireSRWLockExclusive(&lock->native) != 0;
#else
    return pthread_mutex_trylock(&lock->native) == 0;
#endif
}

i32 os_lock_release(os_lock *lock) {
    if (!lock) return 0;
#ifdef NS_WIN
    ReleaseSRWLockExclusive(&lock->native);
    return 1;
#else
    return pthread_mutex_unlock(&lock->native) == 0;
#endif
}

void os_lock_destroy(os_lock *lock) {
    if (!lock) return;
#ifndef NS_WIN
    pthread_mutex_destroy(&lock->native);
#endif
    free(lock);
}

os_semaphore *os_semaphore_create_bounded(i32 initial_count, i32 max_count) {
    if (initial_count < 0 || max_count <= 0 || initial_count > max_count) return NULL;
    os_semaphore *semaphore = (os_semaphore *)malloc(sizeof(os_semaphore));
    if (!semaphore) return NULL;
#ifdef NS_WIN
    InitializeSRWLock(&semaphore->lock);
    InitializeConditionVariable(&semaphore->condition);
#else
    if (pthread_mutex_init(&semaphore->lock, NULL) != 0) {
        free(semaphore);
        return NULL;
    }
    if (pthread_cond_init(&semaphore->condition, NULL) != 0) {
        pthread_mutex_destroy(&semaphore->lock);
        free(semaphore);
        return NULL;
    }
#endif
    semaphore->count = initial_count;
    semaphore->max_count = max_count;
    return semaphore;
}

os_semaphore *os_semaphore_create(i32 initial_count) {
    return os_semaphore_create_bounded(initial_count, INT_MAX);
}

i32 os_semaphore_wait(os_semaphore *semaphore) {
    if (!semaphore) return 0;
#ifdef NS_WIN
    AcquireSRWLockExclusive(&semaphore->lock);
    while (semaphore->count == 0) {
        SleepConditionVariableSRW(&semaphore->condition, &semaphore->lock, INFINITE, 0);
    }
    semaphore->count--;
    ReleaseSRWLockExclusive(&semaphore->lock);
    return 1;
#else
    if (pthread_mutex_lock(&semaphore->lock) != 0) return 0;
    while (semaphore->count == 0) {
        if (pthread_cond_wait(&semaphore->condition, &semaphore->lock) != 0) {
            pthread_mutex_unlock(&semaphore->lock);
            return 0;
        }
    }
    semaphore->count--;
    return pthread_mutex_unlock(&semaphore->lock) == 0;
#endif
}

i32 os_semaphore_try_wait(os_semaphore *semaphore) {
    if (!semaphore) return 0;
#ifdef NS_WIN
    AcquireSRWLockExclusive(&semaphore->lock);
#else
    if (pthread_mutex_lock(&semaphore->lock) != 0) return 0;
#endif
    i32 acquired = semaphore->count > 0;
    if (acquired) semaphore->count--;
#ifdef NS_WIN
    ReleaseSRWLockExclusive(&semaphore->lock);
#else
    pthread_mutex_unlock(&semaphore->lock);
#endif
    return acquired;
}

i32 os_semaphore_signal(os_semaphore *semaphore) {
    if (!semaphore) return 0;
#ifdef NS_WIN
    AcquireSRWLockExclusive(&semaphore->lock);
#else
    if (pthread_mutex_lock(&semaphore->lock) != 0) return 0;
#endif
    i32 signalled = semaphore->count < semaphore->max_count;
    if (signalled) {
        semaphore->count++;
#ifdef NS_WIN
        WakeConditionVariable(&semaphore->condition);
#else
        pthread_cond_signal(&semaphore->condition);
#endif
    }
#ifdef NS_WIN
    ReleaseSRWLockExclusive(&semaphore->lock);
#else
    pthread_mutex_unlock(&semaphore->lock);
#endif
    return signalled;
}

void os_semaphore_destroy(os_semaphore *semaphore) {
    if (!semaphore) return;
#ifndef NS_WIN
    pthread_cond_destroy(&semaphore->condition);
    pthread_mutex_destroy(&semaphore->lock);
#endif
    free(semaphore);
}

#define OS_MAX_IGNORE_RULES 256

typedef struct os_ignore_rule {
    char pattern[OS_MAX_PATH];
    i32 negated;
    i32 directory_only;
    i32 anchored;
    i32 has_slash;
} os_ignore_rule;

static os_ignore_rule os_ignore_rules[OS_MAX_IGNORE_RULES];
static i32 os_ignore_rule_count = 0;
static char os_scan_root[OS_MAX_PATH];

static u64 os_epoch_ns(void) {
#ifdef NS_WIN
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    ULARGE_INTEGER ticks;
    ticks.LowPart = ft.dwLowDateTime;
    ticks.HighPart = ft.dwHighDateTime;
    return (ticks.QuadPart - 116444736000000000ULL) * 100ULL;
#else
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) return 0;
    return (u64)ts.tv_sec * 1000000000ULL + (u64)ts.tv_nsec;
#endif
}

static void os_localtime(time_t seconds, struct tm *out) {
#ifdef NS_WIN
    localtime_s(out, &seconds);
#else
    localtime_r(&seconds, out);
#endif
}

#if !defined(__APPLE__) && !defined(__linux__)
static void os_gmtime(time_t seconds, struct tm *out) {
#ifdef NS_WIN
    gmtime_s(out, &seconds);
#else
    gmtime_r(&seconds, out);
#endif
}
#endif

static i32 os_utc_offset_minutes(time_t seconds, const struct tm *local) {
#if defined(__APPLE__) || defined(__linux__)
    ns_unused(seconds);
    return (i32)(local->tm_gmtoff / 60);
#else
    struct tm utc;
    os_gmtime(seconds, &utc);
    return (i32)difftime(mktime((struct tm *)local), mktime(&utc)) / 60;
#endif
}

static const char *os_strftime_now(const char *fmt) {
    static char buf[128];
    time_t seconds = (time_t)(os_epoch_ns() / 1000000000ULL);
    struct tm local;
    os_localtime(seconds, &local);
    setlocale(LC_TIME, "");
    size_t len = strftime(buf, sizeof(buf), fmt, &local);
    if (len == 0) buf[0] = '\0';
    return buf;
}

f64 os_time(void) {
    return (f64)os_epoch_ns() / 1000000000.0;
}

u64 os_time_ms(void) {
    return os_epoch_ns() / 1000000ULL;
}

u64 os_time_us(void) {
    return os_epoch_ns() / 1000ULL;
}

u64 os_time_ns(void) {
    return os_epoch_ns();
}

os_date *os_date_now(void) {
    u64 ns = os_epoch_ns();
    time_t seconds = (time_t)(ns / 1000000000ULL);
    i32 subsecond_ns = (i32)(ns % 1000000000ULL);
    struct tm local;
    os_localtime(seconds, &local);

    // Per-thread ring, not an allocation nobody frees; see ui_result_rect.
    static ns_thread_local os_date ring[16];
    static ns_thread_local u32 next;
    os_date *date = &ring[next++ % 16];
    date->year = local.tm_year + 1900;
    date->month = local.tm_mon + 1;
    date->day = local.tm_mday;
    date->hour = local.tm_hour;
    date->minute = local.tm_min;
    date->second = local.tm_sec;
    date->millisecond = subsecond_ns / 1000000;
    date->microsecond = (subsecond_ns / 1000) % 1000;
    date->nanosecond = subsecond_ns % 1000;
    date->utc_offset_minutes = os_utc_offset_minutes(seconds, &local);
    return date;
}

const char *os_time_string(void) {
    return os_strftime_now("%H:%M:%S");
}

const char *os_date_string(void) {
    return os_strftime_now("%Y-%m-%d");
}

const char *os_locale_date_string(void) {
    return os_strftime_now("%x");
}

const char *os_locale_date_time_string(void) {
    return os_strftime_now("%c");
}

#if !defined(__APPLE__)
void os_vibrate(f64 intensity, f64 duration) {
    ns_unused(intensity);
    ns_unused(duration);
}

void os_impact_prepare(void) {}
void os_impact(void) {}

ns_bool os_motion_start(f64 hz) {
    ns_unused(hz);
    return false;
}

void os_motion_stop(void) {}

ns_bool os_motion_attitude(f64 *values) {
    ns_unused(values);
    return false;
}
#endif

static ns_thread_local char *os_read_buffer = NULL;
#ifdef NS_WIN
static DWORD os_read_buffer_fls = FLS_OUT_OF_INDEXES;
static INIT_ONCE os_read_buffer_fls_once = INIT_ONCE_STATIC_INIT;
static void WINAPI os_read_buffer_fls_free(void *data) { free(data); }
static BOOL CALLBACK os_read_buffer_fls_init(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    ns_unused(once); ns_unused(param); ns_unused(ctx);
    os_read_buffer_fls = FlsAlloc(os_read_buffer_fls_free);
    return TRUE;
}
#else
static pthread_key_t os_read_buffer_key;
static pthread_once_t os_read_buffer_once = PTHREAD_ONCE_INIT;
static void os_read_buffer_cleanup(void *data) { free(data); }
static void os_read_buffer_key_init(void) { pthread_key_create(&os_read_buffer_key, os_read_buffer_cleanup); }
#endif

static const char *os_take_read_buffer(ns_str data) {
    free(os_read_buffer);
    os_read_buffer = NULL;
#ifdef NS_WIN
    InitOnceExecuteOnce(&os_read_buffer_fls_once, os_read_buffer_fls_init, NULL, NULL);
    if (os_read_buffer_fls != FLS_OUT_OF_INDEXES) FlsSetValue(os_read_buffer_fls, NULL);
#else
    pthread_once(&os_read_buffer_once, os_read_buffer_key_init);
    pthread_setspecific(os_read_buffer_key, NULL);
#endif
    if (data.data == ns_null) return "";
    os_read_buffer = data.data;
#ifdef NS_WIN
    if (os_read_buffer_fls != FLS_OUT_OF_INDEXES) FlsSetValue(os_read_buffer_fls, os_read_buffer);
#else
    pthread_setspecific(os_read_buffer_key, os_read_buffer);
#endif
    return os_read_buffer;
}

i64 os_file_size(const char *path) {
    if (!path) return -1;
    return ns_os_file_size(ns_str_cstr((char *)path));
}

const char *os_read_file(const char *path) {
    if (!path) return "";
    return os_take_read_buffer(ns_os_read_file(ns_str_cstr((char *)path)));
}

const char *os_read_file_part(const char *path, i64 offset, i64 size) {
    if (!path) return "";
    return os_take_read_buffer(ns_os_read_file_part(ns_str_cstr((char *)path), offset, size));
}

i32 os_write_file_atomic(const char *path, const char *text) {
    if (!path || !path[0] || !text) return 0;
    return os_write_file_bytes_atomic(path, (const u8 *)text, (i32)strlen(text));
}

i64 os_read_file_bytes(const char *path, u8 *data, i32 capacity) {
    return os_read_file_bytes_at(path, 0, data, capacity);
}

i64 os_read_file_bytes_at(const char *path, i64 offset, u8 *data, i32 capacity) {
    if (!path || !path[0] || !data || capacity < 0 || offset < 0) return -1;
    FILE *file = os_fopen(path, "rb");
    if (!file) return -1;
    if (offset) {
#ifdef NS_WIN
        int error = _fseeki64(file, offset, SEEK_SET);
#else
        int error = fseeko(file, (off_t)offset, SEEK_SET);
#endif
        if (error) {
            fclose(file);
            return -1;
        }
    }
    size_t read_size = fread(data, 1, (size_t)capacity, file);
    if (read_size < (size_t)capacity && ferror(file)) {
        fclose(file);
        return -1;
    }
    if (fclose(file) != 0) return -1;
    return (i64)read_size;
}

i32 os_file_matches(const char *path, const u8 *data, i32 size) {
    if (!path || size < 0 || (!data && size)) return 0;
    FILE *file = os_fopen(path, "rb");
    if (!file) return 0;
    u8 buf[16384];
    size_t left = (size_t)size;
    while (left) {
        size_t n = left < sizeof(buf) ? left : sizeof(buf);
        if (fread(buf, 1, n, file) != n || memcmp(buf, data, n) != 0) break;
        data += n;
        left -= n;
    }
    int equal = !left && fgetc(file) == EOF && !ferror(file);
    fclose(file);
    return equal;
}

i32 os_write_file_bytes_atomic(const char *path, const u8 *data, i32 size) {
    if (!path || !path[0] || (!data && size > 0) || size < 0) return 0;
#ifdef NS_WIN
    static volatile LONGLONG os_atomic_tmp_seq = 0;
    unsigned long long seq = (unsigned long long)InterlockedIncrement64(&os_atomic_tmp_seq);
#else
    static u64 os_atomic_tmp_seq = 0;
    unsigned long long seq = (unsigned long long)__atomic_add_fetch(&os_atomic_tmp_seq, 1, __ATOMIC_RELAXED);
#endif
    char temporary[OS_MAX_PATH];
    if (snprintf(temporary, sizeof(temporary), "%s.%llu.tmp", path, seq) >= (int)sizeof(temporary)) return 0;
    FILE *file = os_fopen(temporary, "wb");
    if (!file) return 0;
    size_t len = (size_t)size;
    ns_bool ok = fwrite(data, 1, len, file) == len;
    if (fflush(file) != 0) ok = false;
#if !defined(NS_WIN)
    if (ok && fsync(fileno(file)) != 0) ok = false;
#endif
    if (fclose(file) != 0) ok = false;
    if (!ok) {
#ifdef NS_WIN
        wchar_t wide_tmp[OS_MAX_PATH];
        if (os_win_utf8_to_wide(temporary, wide_tmp, OS_MAX_PATH)) _wremove(wide_tmp);
        else remove(temporary);
#else
        remove(temporary);
#endif
        return 0;
    }
#ifdef NS_WIN
    {
        wchar_t wide_path[OS_MAX_PATH], wide_tmp[OS_MAX_PATH];
        if (os_win_utf8_to_wide(path, wide_path, OS_MAX_PATH) &&
            os_win_utf8_to_wide(temporary, wide_tmp, OS_MAX_PATH)) {
            if (!ns_os_replace_file_win(wide_tmp, wide_path)) {
                _wremove(wide_tmp);
                return 0;
            }
            return 1;
        }
        if (!MoveFileExA(temporary, path, MOVEFILE_REPLACE_EXISTING)) {
            remove(temporary);
            return 0;
        }
        return 1;
    }
#endif
    if (rename(temporary, path) != 0) {
        remove(temporary);
        return 0;
    }
    return 1;
}

const char *os_app_data_dir(const char *app_name) {
    static char path[OS_MAX_PATH];
    const char *name = app_name && app_name[0] ? app_name : "ns";
#ifdef NS_WIN
    const char *root = getenv("LOCALAPPDATA");
    if (!root || !root[0]) root = getenv("USERPROFILE");
    snprintf(path, sizeof(path), "%s\\%s", root ? root : ".", name);
#elif defined(__APPLE__)
    const char *root = getenv("HOME");
    snprintf(path, sizeof(path), "%s/Library/Application Support/%s", root ? root : ".", name);
#else
    const char *root = getenv("XDG_DATA_HOME");
    if (root && root[0]) snprintf(path, sizeof(path), "%s/%s", root, name);
    else snprintf(path, sizeof(path), "%s/.local/share/%s", getenv("HOME") ? getenv("HOME") : ".", name);
#endif
    os_make_dirs(path);
    return path;
}

const char *os_documents_dir(const char *app_name) {
    static char path[OS_MAX_PATH];
    const char *name = app_name && app_name[0] ? app_name : "ns";
#ifdef NS_WIN
    const char *root = getenv("USERPROFILE");
    snprintf(path, sizeof(path), "%s\\Documents\\%s", root ? root : ".", name);
#elif defined(__APPLE__) && (TARGET_OS_IOS || (defined(TARGET_OS_VISION) && TARGET_OS_VISION))
    // The sandbox Documents folder is already the app's own, and is what the
    // Files app shows for it.
    ns_unused(name);
    const char *root = getenv("HOME");
    snprintf(path, sizeof(path), "%s/Documents", root ? root : ".");
#else
    const char *root = getenv("HOME");
    snprintf(path, sizeof(path), "%s/Documents/%s", root ? root : ".", name);
#endif
    os_make_dirs(path);
    return path;
}

i32 os_stdin_byte(void) {
    fflush(stdout);
    unsigned char c;
    int n;
    do {
#ifdef NS_WIN
        n = _read(_fileno(stdin), &c, 1);
#else
        n = (int)read(STDIN_FILENO, &c, 1);
#endif
    } while (n < 0 && errno == EINTR);
    return n == 1 ? c : -1;
}

const char *os_cwd(void) {
    static char path[OS_MAX_PATH];
#ifdef NS_WIN
    wchar_t wide[OS_MAX_PATH];
    DWORD n = GetCurrentDirectoryW(OS_MAX_PATH, wide);
    if (!n || n >= OS_MAX_PATH || !os_win_wide_to_utf8(wide, path, (i32)sizeof(path))) {
        if (!_getcwd(path, sizeof(path))) path[0] = '\0';
    }
#else
    if (!getcwd(path, sizeof(path))) path[0] = '\0';
#endif
    return path;
}

const char *os_env(const char *name) {
    if (!name || !name[0]) return "";
#ifdef NS_WIN
    // Read the environment from Win32 before the ANSI CRT can lose
    // characters in NS_ARGn or the installed compiler's own path.
    wchar_t key[OS_MAX_PATH], value[32768];
    static ns_thread_local char utf8[3 * 32768];
    if (!os_win_utf8_to_wide(name, key, OS_MAX_PATH)) return "";
    DWORD n = GetEnvironmentVariableW(key, value, 32768);
    if (!n || n >= 32768 || !os_win_wide_to_utf8(value, utf8, (i32)sizeof(utf8))) return "";
    return utf8;
#else
    const char *value = getenv(name);
    return value ? value : "";
#endif
}

i32 os_setenv(const char *name, const char *value) {
    if (!name || !*name || strchr(name, '=') || !value) return 0;
#ifdef NS_WIN
    wchar_t key[OS_MAX_PATH], text[32768];
    return os_win_utf8_to_wide(name, key, OS_MAX_PATH) &&
           os_win_utf8_to_wide(value, text, 32768) && _wputenv_s(key, text) == 0;
#else
    return setenv(name, value, 1) == 0;
#endif
}

const char *os_executable_path(void) {
    static ns_thread_local char path[OS_MAX_PATH];
#ifdef NS_WIN
    wchar_t wide[OS_MAX_PATH];
    DWORD n = GetModuleFileNameW(NULL, wide, OS_MAX_PATH);
    if (!n || n >= OS_MAX_PATH || !os_win_wide_to_utf8(wide, path, sizeof(path))) return "";
#elif defined(__APPLE__) && TARGET_OS_OSX
    char link[OS_MAX_PATH];
    uint32_t size = sizeof(link);
    if (_NSGetExecutablePath(link, &size) != 0 || !realpath(link, path)) return "";
#elif defined(__linux__)
    ssize_t n = readlink("/proc/self/exe", path, sizeof(path) - 1);
    if (n <= 0 || n == sizeof(path) - 1) return "";
    path[n] = 0;
#else
    return "";
#endif
    return path;
}

i32 os_executable(const char *path) {
    if (!path || !*path) return 0;
#ifdef NS_WIN
    return os_path_kind(path) == 1;
#else
    return access(path, X_OK) == 0;
#endif
}

static int os_publish_arg(int index, const char *value) {
    char key[32];
    snprintf(key, sizeof(key), "NS_ARG%d", index);
    return os_setenv(key, value);
}

i32 os_native_args(void) {
    int count = 0;
#if defined(__APPLE__) && TARGET_OS_OSX
    char **args = *_NSGetArgv();
    for (int i = 1; i < *_NSGetArgc(); ++i)
        if (!os_publish_arg(count++, args[i])) return -1;
#elif defined(__linux__)
    FILE *file = fopen("/proc/self/cmdline", "rb");
    if (!file) return -1;
    char *arg = NULL;
    size_t cap = 0;
    int ok = getdelim(&arg, &cap, 0, file) >= 0;
    while (ok && getdelim(&arg, &cap, 0, file) >= 0)
        ok = os_publish_arg(count++, arg);
    free(arg);
    ok = ok && feof(file);
    fclose(file);
    if (!ok) return -1;
#elif defined(NS_WIN)
    HMODULE shell = LoadLibraryW(L"shell32.dll");
    if (!shell) return -1;
    typedef LPWSTR *(WINAPI *split_fn)(LPCWSTR, int *);
    split_fn split = (split_fn)(void *)GetProcAddress(shell, "CommandLineToArgvW");
    int n = 0;
    LPWSTR *args = split ? split(GetCommandLineW(), &n) : NULL;
    int ok = args != NULL;
    for (int i = 1; ok && i < n; ++i) {
        char value[3 * 32768];
        ok = os_win_wide_to_utf8(args[i], value, sizeof(value)) && os_publish_arg(count++, value);
    }
    if (args) LocalFree(args);
    FreeLibrary(shell);
    if (!ok) return -1;
#else
    (void)os_publish_arg;
    return -1;
#endif
    char number[32];
    snprintf(number, sizeof(number), "%d", count);
    return os_setenv("NS_ARGC", number) ? count : -1;
}

i32 os_stdout_tty(void) {
#ifdef NS_WIN
    DWORD mode;
    return GetConsoleMode(GetStdHandle(STD_OUTPUT_HANDLE), &mode) != 0;
#else
    return isatty(STDOUT_FILENO);
#endif
}

i32 os_make_dirs(const char *path) {
    if (!path || !path[0]) return 0;
    char buf[OS_MAX_PATH];
    snprintf(buf, sizeof(buf), "%s", path);
    size_t n = strlen(buf);
    while (n > 1 && (buf[n - 1] == '/' || buf[n - 1] == '\\')) buf[--n] = '\0';
    for (char *p = buf + 1; *p; p++) {
        if (*p != '/' && *p != '\\') continue;
        char saved = *p;
        *p = '\0';
#ifdef NS_WIN
        if (!(strlen(buf) == 2 && buf[1] == ':')) os_win_mkdir(buf);
#else
        mkdir(buf, 0755);
#endif
        *p = saved;
    }
#ifdef NS_WIN
    if (os_win_mkdir(buf) == 0 || errno == EEXIST) return 1;
#else
    if (mkdir(buf, 0755) == 0 || errno == EEXIST) return 1;
#endif
    return 0;
}

// Rename a file or directory, refusing to replace an existing target.
i32 os_rename_path(const char *from_path, const char *to_path) {
    if (!from_path || !from_path[0] || !to_path || !to_path[0]) return 0;
#ifdef NS_WIN
    {
        wchar_t from_wide[OS_MAX_PATH], to_wide[OS_MAX_PATH];
        if (os_win_utf8_to_wide(from_path, from_wide, OS_MAX_PATH) &&
            os_win_utf8_to_wide(to_path, to_wide, OS_MAX_PATH)) {
            return MoveFileExW(from_wide, to_wide, MOVEFILE_WRITE_THROUGH) ? 1 : 0;
        }
        return MoveFileExA(from_path, to_path, MOVEFILE_WRITE_THROUGH) ? 1 : 0;
    }
#else
    return rename(from_path, to_path) == 0 ? 1 : 0;
#endif
}

i32 os_path_kind(const char *path) {
    if (!path || !path[0]) return 0;
#ifdef NS_WIN
    DWORD attr = os_win_attr(path);
    if (attr == INVALID_FILE_ATTRIBUTES) return 0;
    if (attr & FILE_ATTRIBUTE_REPARSE_POINT) return 3;
    if (attr & FILE_ATTRIBUTE_DIRECTORY) return 2;
    return 1;
#else
    struct stat info;
    if (lstat(path, &info) != 0) return 0;
    if (S_ISLNK(info.st_mode)) return 3;
    if (S_ISDIR(info.st_mode)) return 2;
    if (S_ISREG(info.st_mode)) return 1;
    return 4;
#endif
}

#ifdef NS_WIN
static ns_bool os_win_file_info(const char *path, BY_HANDLE_FILE_INFORMATION *info) {
    wchar_t wide[OS_MAX_PATH];
    if (!os_win_utf8_to_wide(path, wide, OS_MAX_PATH)) return false;
    HANDLE file = CreateFileW(wide, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (file == INVALID_HANDLE_VALUE) return false;
    BOOL ok = GetFileInformationByHandle(file, info);
    CloseHandle(file);
    return ok != 0;
}
#endif

i32 os_same_file(const char *a, const char *b) {
    if (!a || !*a || !b || !*b) return 0;
#ifdef NS_WIN
    BY_HANDLE_FILE_INFORMATION left, right;
    return os_win_file_info(a, &left) && os_win_file_info(b, &right) &&
           left.dwVolumeSerialNumber == right.dwVolumeSerialNumber &&
           left.nFileIndexHigh == right.nFileIndexHigh && left.nFileIndexLow == right.nFileIndexLow;
#else
    struct stat left, right;
    return stat(a, &left) == 0 && stat(b, &right) == 0 &&
           left.st_dev == right.st_dev && left.st_ino == right.st_ino;
#endif
}

i32 os_copy_file(const char *from_path, const char *to_path) {
    if (!from_path || !from_path[0] || !to_path || !to_path[0]) return 0;
#ifdef NS_WIN
    {
        wchar_t from_wide[OS_MAX_PATH], to_wide[OS_MAX_PATH];
        if (os_win_utf8_to_wide(from_path, from_wide, OS_MAX_PATH) &&
            os_win_utf8_to_wide(to_path, to_wide, OS_MAX_PATH)) {
            return CopyFileW(from_wide, to_wide, FALSE) ? 1 : 0;
        }
        return CopyFileA(from_path, to_path, FALSE) ? 1 : 0;
    }
#else
    FILE *in = fopen(from_path, "rb");
    if (!in) return 0;
    FILE *out = fopen(to_path, "wb");
    if (!out) {
        fclose(in);
        return 0;
    }
    char buffer[65536];
    ns_bool ok = true;
    for (;;) {
        size_t n = fread(buffer, 1, sizeof(buffer), in);
        if (n && fwrite(buffer, 1, n, out) != n) {
            ok = false;
            break;
        }
        if (n < sizeof(buffer)) {
            if (ferror(in)) ok = false;
            break;
        }
    }
    if (fclose(in) != 0) ok = false;
    if (fclose(out) != 0) ok = false;
    if (!ok) remove(to_path);
    return ok ? 1 : 0;
#endif
}

i32 os_remove_path(const char *path) {
    if (!path || !path[0]) return 0;
#ifdef NS_WIN
    {
        wchar_t wide[OS_MAX_PATH];
        DWORD attr = os_win_attr(path);
        if (attr == INVALID_FILE_ATTRIBUTES) return 0;
        if (os_win_utf8_to_wide(path, wide, OS_MAX_PATH)) {
            if (attr & FILE_ATTRIBUTE_DIRECTORY) return RemoveDirectoryW(wide) ? 1 : 0;
            return DeleteFileW(wide) ? 1 : 0;
        }
        if (attr & FILE_ATTRIBUTE_DIRECTORY) return RemoveDirectoryA(path) ? 1 : 0;
        return DeleteFileA(path) ? 1 : 0;
    }
#else
    struct stat info;
    if (lstat(path, &info) != 0) return 0;
    if (S_ISDIR(info.st_mode)) return rmdir(path) == 0 ? 1 : 0;
    return unlink(path) == 0 ? 1 : 0;
#endif
}

i32 os_remove_tree(const char *path) {
    if (!path || !path[0]) return 0;
    i32 kind = os_path_kind(path);
    if (kind == 0) return 1;
    if (kind != 2) return os_remove_path(path);
#ifdef NS_WIN
    char pattern[OS_MAX_PATH];
    wchar_t wide_pattern[OS_MAX_PATH], wide_path[OS_MAX_PATH];
    if (snprintf(pattern, sizeof(pattern), "%s\\*", path) >= (int)sizeof(pattern)) return 0;
    if (os_win_utf8_to_wide(pattern, wide_pattern, OS_MAX_PATH) &&
        os_win_utf8_to_wide(path, wide_path, OS_MAX_PATH)) {
        WIN32_FIND_DATAW found;
        HANDLE search = FindFirstFileW(wide_pattern, &found);
        if (search != INVALID_HANDLE_VALUE) {
            do {
                char name[OS_MAX_PATH];
                char child[OS_MAX_PATH];
                if (wcscmp(found.cFileName, L".") == 0 || wcscmp(found.cFileName, L"..") == 0) continue;
                if (!os_win_wide_to_utf8(found.cFileName, name, (i32)sizeof(name))) {
                    FindClose(search);
                    return 0;
                }
                if (snprintf(child, sizeof(child), "%s\\%s", path, name) >= (int)sizeof(child)) {
                    FindClose(search);
                    return 0;
                }
                if (!os_remove_tree(child)) {
                    FindClose(search);
                    return 0;
                }
            } while (FindNextFileW(search, &found));
            FindClose(search);
        }
        return RemoveDirectoryW(wide_path) ? 1 : 0;
    }
    {
        WIN32_FIND_DATAA found;
        HANDLE search = FindFirstFileA(pattern, &found);
        if (search != INVALID_HANDLE_VALUE) {
            do {
                if (strcmp(found.cFileName, ".") == 0 || strcmp(found.cFileName, "..") == 0) continue;
                char child[OS_MAX_PATH];
                if (snprintf(child, sizeof(child), "%s\\%s", path, found.cFileName) >= (int)sizeof(child)) {
                    FindClose(search);
                    return 0;
                }
                if (!os_remove_tree(child)) {
                    FindClose(search);
                    return 0;
                }
            } while (FindNextFileA(search, &found));
            FindClose(search);
        }
        return RemoveDirectoryA(path) ? 1 : 0;
    }
#else
    DIR *dir = opendir(path);
    if (!dir) return 0;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        char child[OS_MAX_PATH];
        if (snprintf(child, sizeof(child), "%s/%s", path, entry->d_name) >= (int)sizeof(child)) {
            closedir(dir);
            return 0;
        }
        if (!os_remove_tree(child)) {
            closedir(dir);
            return 0;
        }
    }
    closedir(dir);
    return rmdir(path) == 0 ? 1 : 0;
#endif
}

i32 os_symlink(const char *target, const char *path) {
    if (!target || !target[0] || !path || !path[0]) return 0;
#ifdef NS_WIN
    {
        DWORD flags = 0;
        DWORD attr = os_win_attr(target);
        wchar_t wide_path[OS_MAX_PATH], wide_target[OS_MAX_PATH];
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY))
            flags = SYMBOLIC_LINK_FLAG_DIRECTORY;
        if (os_win_utf8_to_wide(path, wide_path, OS_MAX_PATH) &&
            os_win_utf8_to_wide(target, wide_target, OS_MAX_PATH)) {
            return CreateSymbolicLinkW(wide_path, wide_target, flags) ? 1 : 0;
        }
        return CreateSymbolicLinkA(path, target, flags) ? 1 : 0;
    }
#else
    return symlink(target, path) == 0 ? 1 : 0;
#endif
}

const char *os_readlink(const char *path) {
    static ns_thread_local char target[OS_MAX_PATH];
    target[0] = '\0';
    if (!path || !path[0]) return target;
#ifdef NS_WIN
    ns_unused(path);
    return target;
#else
    ssize_t n = readlink(path, target, sizeof(target) - 1);
    if (n < 0) {
        target[0] = '\0';
        return target;
    }
    target[n] = '\0';
    return target;
#endif
}

i32 os_chmod(const char *path, i32 mode) {
    if (!path || !path[0] || mode < 0) return 0;
#ifdef NS_WIN
    {
        wchar_t wide[OS_MAX_PATH];
        int flags = (mode & 0200) ? _S_IREAD | _S_IWRITE : _S_IREAD;
        if (os_win_utf8_to_wide(path, wide, OS_MAX_PATH)) return _wchmod(wide, flags) == 0 ? 1 : 0;
        return _chmod(path, flags) == 0 ? 1 : 0;
    }
#else
    return chmod(path, (mode_t)mode) == 0 ? 1 : 0;
#endif
}

i32 os_chdir(const char *path) {
    if (!path || !path[0]) return 0;
#ifdef NS_WIN
    {
        wchar_t wide[OS_MAX_PATH];
        if (os_win_utf8_to_wide(path, wide, OS_MAX_PATH)) return _wchdir(wide) == 0 ? 1 : 0;
        return _chdir(path) == 0 ? 1 : 0;
    }
#else
    return chdir(path) == 0 ? 1 : 0;
#endif
}

#define OS_RUN_OUTPUT_CAP (1024 * 1024)
static ns_thread_local char os_run_buffer[OS_RUN_OUTPUT_CAP];
static ns_thread_local i32 os_run_length = 0;

static void os_run_reset(void) {
    os_run_length = 0;
    os_run_buffer[0] = '\0';
}

static void os_run_append(const char *data, i32 size) {
    if (!data || size <= 0) return;
    if (size >= OS_RUN_OUTPUT_CAP) {
        data += size - (OS_RUN_OUTPUT_CAP - 1);
        size = OS_RUN_OUTPUT_CAP - 1;
        os_run_length = 0;
    } else if (os_run_length + size >= OS_RUN_OUTPUT_CAP) {
        i32 drop = os_run_length + size - (OS_RUN_OUTPUT_CAP - 1);
        memmove(os_run_buffer, os_run_buffer + drop, (size_t)(os_run_length - drop));
        os_run_length -= drop;
    }
    memcpy(os_run_buffer + os_run_length, data, (size_t)size);
    os_run_length += size;
    os_run_buffer[os_run_length] = '\0';
}

const char *os_run_output(void) {
    return os_run_buffer;
}

static i32 os_run_split(const char *argv, char *storage, i32 storage_cap, char **args, i32 arg_cap) {
    if (!argv || !argv[0] || !storage || !args || arg_cap < 2) return 0;
    i32 count = 0;
    i32 used = 0;
    const char *cursor = argv;
    while (*cursor) {
        const char *end = strchr(cursor, '\n');
        i32 len = end ? (i32)(end - cursor) : (i32)strlen(cursor);
        if (len > 0) {
            if (count >= arg_cap - 1 || used + len + 1 > storage_cap) return 0;
            memcpy(storage + used, cursor, (size_t)len);
            storage[used + len] = '\0';
            args[count++] = storage + used;
            used += len + 1;
        }
        if (!end) break;
        cursor = end + 1;
    }
    args[count] = NULL;
    return count;
}

#ifdef NS_WIN
static wchar_t *os_win_build_cmdline(char *const argv[]);

// A background grandchild may inherit the writer. Read only the bytes
// already queued, including after the immediate process has exited.
static void os_run_drain_pipe(HANDLE pipe) {
    DWORD pending = 0;
    if (!PeekNamedPipe(pipe, NULL, 0, NULL, &pending, NULL)) return;
    while (pending) {
        char chunk[4096];
        DWORD got = 0;
        DWORD size = pending < sizeof(chunk) ? pending : (DWORD)sizeof(chunk);
        if (!ReadFile(pipe, chunk, size, &got, NULL) || !got) return;
        os_run_append(chunk, (i32)got);
        pending -= got;
    }
}
#endif

#ifdef NS_WIN
static HANDLE os_redirect_file(const char *path, int reading, SECURITY_ATTRIBUTES *sa) {
    wchar_t wide[OS_MAX_PATH];
    if (!os_win_utf8_to_wide(path, wide, OS_MAX_PATH)) return INVALID_HANDLE_VALUE;
    return CreateFileW(wide, reading ? GENERIC_READ : GENERIC_WRITE,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, sa,
                       reading ? OPEN_EXISTING : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
}
#else
static void os_redirect_file(const char *path, int stream) {
    if (!path || !*path) return;
    int fd = open(path, stream == STDIN_FILENO ? O_RDONLY : O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || dup2(fd, stream) < 0) _exit(126);
    if (fd != stream) close(fd);
}
#endif

i32 os_run(const char *argv, const char *cwd, i32 timeout_ms) {
    return os_run_redirect(argv, cwd, "", "", "", timeout_ms);
}

i32 os_run_redirect(const char *argv, const char *cwd, const char *input, const char *out,
                    const char *err, i32 timeout_ms) {
    os_run_reset();
    char storage[32768];
    char *args[257];
    i32 count = os_run_split(argv, storage, (i32)sizeof(storage), args, 257);
    if (count < 1) return -1;
    const char *dir = (cwd && cwd[0]) ? cwd : NULL;
#ifdef NS_WIN
    wchar_t executable[OS_MAX_PATH], folder[OS_MAX_PATH];
    if (!os_win_utf8_to_wide(args[0], executable, OS_MAX_PATH) ||
        (dir && !os_win_utf8_to_wide(dir, folder, OS_MAX_PATH))) return -1;
    SECURITY_ATTRIBUTES inherit;
    ZeroMemory(&inherit, sizeof(inherit));
    inherit.nLength = sizeof(inherit);
    inherit.bInheritHandle = TRUE;
    HANDLE read_pipe = NULL, write_pipe = NULL;
    if (!CreatePipe(&read_pipe, &write_pipe, &inherit, 0)) return -1;
    SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW startup;
    PROCESS_INFORMATION process;
    ZeroMemory(&startup, sizeof(startup));
    ZeroMemory(&process, sizeof(process));
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    int merge = out && *out && err && strcmp(out, err) == 0;
    startup.hStdInput = input && *input ? os_redirect_file(input, 1, &inherit) : GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = out && *out ? os_redirect_file(out, 0, &inherit) : write_pipe;
    startup.hStdError = merge ? startup.hStdOutput : err && *err ? os_redirect_file(err, 0, &inherit) : write_pipe;
    wchar_t *command = os_win_build_cmdline(args);
    BOOL ok = command && (!input || !*input || startup.hStdInput != INVALID_HANDLE_VALUE) &&
              startup.hStdOutput != INVALID_HANDLE_VALUE && startup.hStdError != INVALID_HANDLE_VALUE &&
              CreateProcessW(NULL, command, NULL, NULL, TRUE, 0, NULL, dir ? folder : NULL, &startup, &process);
    if (input && *input && startup.hStdInput != INVALID_HANDLE_VALUE) CloseHandle(startup.hStdInput);
    if (out && *out && startup.hStdOutput != INVALID_HANDLE_VALUE) CloseHandle(startup.hStdOutput);
    if (!merge && err && *err && startup.hStdError != INVALID_HANDLE_VALUE) CloseHandle(startup.hStdError);
    free(command);
    if (!ok) {
        CloseHandle(read_pipe);
        CloseHandle(write_pipe);
        return -1;
    }
    CloseHandle(write_pipe);
    DWORD wait_ms = timeout_ms > 0 ? (DWORD)timeout_ms : INFINITE;
    DWORD started = GetTickCount();
    for (;;) {
        os_run_drain_pipe(read_pipe);
        DWORD slice = 20;
        if (timeout_ms > 0) {
            DWORD elapsed = GetTickCount() - started;
            if (elapsed >= wait_ms) {
                TerminateProcess(process.hProcess, 1);
                break;
            }
            if (wait_ms - elapsed < slice) slice = wait_ms - elapsed;
        }
        if (WaitForSingleObject(process.hProcess, slice) == WAIT_OBJECT_0) {
            os_run_drain_pipe(read_pipe);
            break;
        }
    }
    DWORD code = 1;
    GetExitCodeProcess(process.hProcess, &code);
    if (timeout_ms > 0 && GetTickCount() - started >= (DWORD)timeout_ms && code == STILL_ACTIVE)
        code = (DWORD)-1;
    CloseHandle(read_pipe);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return code == STILL_ACTIVE ? -1 : (i32)code;
#else
    int pipes[2];
    if (pipe(pipes) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) {
        close(pipes[0]);
        close(pipes[1]);
        return -1;
    }
    if (pid == 0) {
        close(pipes[0]);
        dup2(pipes[1], STDOUT_FILENO);
        dup2(pipes[1], STDERR_FILENO);
        if (pipes[1] != STDOUT_FILENO && pipes[1] != STDERR_FILENO) close(pipes[1]);
        os_redirect_file(input, STDIN_FILENO);
        os_redirect_file(out, STDOUT_FILENO);
        if (out && *out && err && strcmp(out, err) == 0) {
            if (dup2(STDOUT_FILENO, STDERR_FILENO) < 0) _exit(126);
        } else os_redirect_file(err, STDERR_FILENO);
        if (dir && chdir(dir) != 0) _exit(127);
        execvp(args[0], args);
        _exit(127);
    }
    close(pipes[1]);
    fcntl(pipes[0], F_SETFL, O_NONBLOCK);
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    i64 deadline = (i64)ts.tv_sec * 1000 + ts.tv_nsec / 1000000 + timeout_ms;
    struct pollfd reader = { pipes[0], POLLIN, 0 };
    int status = 0;
    for (;;) {
        char chunk[16384];
        ssize_t got = read(pipes[0], chunk, sizeof(chunk));
        if (got > 0) os_run_append(chunk, (i32)got);
        pid_t done = waitpid(pid, &status, WNOHANG);
        if (done == pid) {
            while ((got = read(pipes[0], chunk, sizeof(chunk))) > 0)
                os_run_append(chunk, (i32)got);
            break;
        }
        if (done < 0 && errno != EINTR) { close(pipes[0]); return -1; }
        int slice = 20;
        if (timeout_ms > 0) {
            clock_gettime(CLOCK_MONOTONIC, &ts);
            i64 left = deadline - ((i64)ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
            if (left <= 0) {
                kill(pid, SIGKILL);
                while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
                close(pipes[0]);
                return -1;
            }
            if (left < slice) slice = (int)left;
        }
        // Drain large compiler reports without sleeping between chunks.
        if (got < 0) poll(&reader, 1, slice);
        if (got == 0) poll(NULL, 0, 1);
    }
    close(pipes[0]);
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return -1;
#endif
}

// Unlike os_run, interactive children keep the terminal, have no timeout
// or capture limit, and accept arbitrary arguments (including newlines).
static i32 os_foreground(const char *exe, const u8 *args, i32 size, ns_bool replace) {
#if defined(__APPLE__) && TARGET_OS_IPHONE
    return -1;
#else
    if (!exe || !*exe || size < 0 || (size && (!args || args[size - 1]))) return -1;
    size_t count = 1;
    for (i32 i = 0; i < size; ++i) if (!args[i]) ++count;
    char **argv = calloc(count + 1, sizeof(*argv));
    if (!argv) return -1;
    argv[0] = (char *)exe;
    size_t next = 1;
    for (i32 i = 0; i < size; ++i) {
        if (!i || !args[i - 1]) argv[next++] = (char *)args + i;
    }
    fflush(NULL);
#ifdef NS_WIN
    wchar_t *cmdline = os_win_build_cmdline(argv);
    free(argv);
    if (!cmdline) return -1;
    STARTUPINFOW si = {0};
    PROCESS_INFORMATION pi;
    si.cb = sizeof(si);
    BOOL ok = CreateProcessW(NULL, cmdline, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi);
    free(cmdline);
    if (!ok) return -1;
    DWORD code = (DWORD)-1;
    if (WaitForSingleObject(pi.hProcess, INFINITE) == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return (i32)code;
#else
    if (replace) {
        execvp(exe, argv);
        free(argv);
        return -1;
    }
    pid_t pid;
    int error = posix_spawnp(&pid, exe, NULL, NULL, argv, environ);
    free(argv);
    if (error) return -1;
    int status;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
#endif
}

i32 os_run_foreground(const char *exe, const u8 *args, i32 size) {
    return os_foreground(exe, args, size, false);
}

i32 os_exec_foreground(const char *exe, const u8 *args, i32 size) {
    return os_foreground(exe, args, size, true);
}

static i32 os_glob_match(const char *pattern, const char *text) {
    while (*pattern) {
        if (*pattern == '*') {
            i32 recursive = pattern[1] == '*';
            pattern++;
            if (recursive) {
                while (*pattern == '*') pattern++;
            }
            if (!*pattern) return recursive || strchr(text, '/') == NULL;
            while (*text && (recursive || *text != '/')) {
                if (os_glob_match(pattern, text)) return 1;
                text++;
            }
            return os_glob_match(pattern, text);
        }
        if (*pattern == '?') {
            if (!*text) return 0;
            pattern++;
            text++;
            continue;
        }
        if (*pattern != *text) return 0;
        pattern++;
        text++;
    }
    return *text == '\0';
}

static i32 os_pattern_matches_component(const char *pattern, const char *path) {
    const char *part = path;
    for (;;) {
        const char *slash = strchr(part, '/');
        size_t len = slash ? (size_t)(slash - part) : strlen(part);
        char component[OS_MAX_PATH];
        if (len >= sizeof(component)) len = sizeof(component) - 1;
        memcpy(component, part, len);
        component[len] = '\0';
        if (os_glob_match(pattern, component)) return 1;
        if (!slash) break;
        part = slash + 1;
    }
    return 0;
}

static void os_load_gitignore(const char *root) {
    os_ignore_rule_count = 0;
    snprintf(os_scan_root, sizeof(os_scan_root), "%s", root);
    char path[OS_MAX_PATH];
#ifdef NS_WIN
    snprintf(path, sizeof(path), "%s\\.gitignore", root);
#else
    snprintf(path, sizeof(path), "%s/.gitignore", root);
#endif
    FILE *file = os_fopen(path, "rb");
    if (!file) return;
    char line[OS_MAX_PATH];
    while (os_ignore_rule_count < OS_MAX_IGNORE_RULES && fgets(line, sizeof(line), file)) {
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r' || line[n - 1] == ' ' || line[n - 1] == '\t')) line[--n] = '\0';
        char *start = line;
        while (*start == ' ' || *start == '\t') start++;
        if (!*start || *start == '#') continue;
        os_ignore_rule *rule = &os_ignore_rules[os_ignore_rule_count];
        memset(rule, 0, sizeof(*rule));
        if (*start == '!') {
            rule->negated = 1;
            start++;
        }
        if (*start == '/') {
            rule->anchored = 1;
            start++;
        }
        n = strlen(start);
        if (n && start[n - 1] == '/') {
            rule->directory_only = 1;
            start[--n] = '\0';
        }
        if (!*start) continue;
        snprintf(rule->pattern, sizeof(rule->pattern), "%s", start);
        rule->has_slash = strchr(start, '/') != NULL || strchr(start, '\\') != NULL;
        for (char *p = rule->pattern; *p; p++) if (*p == '\\') *p = '/';
        os_ignore_rule_count++;
    }
    fclose(file);
}

// Lens rules are extended regular expressions over root-relative paths.
#ifdef NS_WIN
#include "os_regex_win.h"
#else
typedef regex_t os_rx;
static void os_rx_free(os_rx *rx) { regfree(rx); }
static const char *os_rx_compile(os_rx *rx, const char *pattern) {
    int status = regcomp(rx, pattern, REG_EXTENDED | REG_NOSUB);
    if (!status) return NULL;
    static char error[256];
    regerror(status, rx, error, sizeof(error));
    return error;
}
static int os_rx_match(const os_rx *rx, const char *path) {
    return regexec(rx, path, 0, NULL, 0) == 0;
}
#endif

static os_rx os_lens_ignore_rules[OS_MAX_IGNORE_RULES];
static i32 os_lens_ignore_count;

static void os_load_lens_ignore(const char *root) {
    for (i32 i = 0; i < os_lens_ignore_count; i++) os_rx_free(&os_lens_ignore_rules[i]);
    os_lens_ignore_count = 0;
    char path[OS_MAX_PATH];
    snprintf(path, sizeof(path), "%s/.bin/ns_lens/ignore", root);
    ns_str rules = ns_os_read_file(ns_str_cstr(path));
    i32 number = 0;
    for (i32 off = 0; off < rules.len;) {
        number++;
        char *line = rules.data + off;
        i32 start = off;
        while (off < rules.len && rules.data[off] != '\n') off++;
        i32 length = off - start;
        if (off < rules.len) off++;
        while (length && line[length - 1] == '\r') length--;
        if (!length || line[0] == '#') continue;
        if (os_lens_ignore_count >= OS_MAX_IGNORE_RULES) {
            fprintf(stderr, "%s:%d: too many ignore rules\n", path, number);
            break;
        }
        line[length] = 0;
        const char *error = os_rx_compile(&os_lens_ignore_rules[os_lens_ignore_count], line);
        if (error) fprintf(stderr, "%s:%d: %s\n", path, number, error);
        else os_lens_ignore_count++;
    }
    ns_str_free(rules);
}

static i32 os_path_ignored(const char *relative, i32 is_dir) {
    if (strcmp(relative, ".git") == 0 || strncmp(relative, ".git/", 5) == 0) return 1;
    for (i32 i = 0; i < os_lens_ignore_count; i++) {
        if (os_rx_match(&os_lens_ignore_rules[i], relative)) return 1;
    }
    i32 ignored = 0;
    for (i32 i = 0; i < os_ignore_rule_count; i++) {
        os_ignore_rule *rule = &os_ignore_rules[i];
        if (rule->directory_only && !is_dir) continue;
        i32 matched;
        if (rule->has_slash || rule->anchored) matched = os_glob_match(rule->pattern, relative);
        else matched = os_pattern_matches_component(rule->pattern, relative);
        if (matched) ignored = !rule->negated;
    }
    return ignored;
}

static void os_relative_path(const char *path, char *out, size_t out_size) {
    size_t root_len = strlen(os_scan_root);
    const char *relative = path;
    if (strncmp(path, os_scan_root, root_len) == 0) {
        relative = path + root_len;
        while (*relative == '/' || *relative == '\\') relative++;
    }
    snprintf(out, out_size, "%s", relative);
    for (char *p = out; *p; p++) if (*p == '\\') *p = '/';
}

static i32 os_scan_child_compare(const void *lhs, const void *rhs) {
    const os_scan_child *a = lhs;
    const os_scan_child *b = rhs;
    if (a->is_dir != b->is_dir) return b->is_dir - a->is_dir;
    return strcmp(a->name, b->name);
}

static i32 os_entry_push(const os_scan_child *child, const char *path, i32 depth, i32 parent) {
    if (os_entry_count >= OS_MAX_ENTRIES) return -1;
    size_t bytes = strlen(path) + 1;
    size_t need = os_entry_bytes + bytes;
    if (need > os_entry_capacity) {
        size_t cap = os_entry_capacity ? os_entry_capacity * 2 : 16384;
        if (cap < need) cap = need;
        char *grown = realloc(os_entry_paths, cap);
        if (!grown) {
            os_scan_failed = true;
            return -1;
        }
        os_entry_paths = grown;
        os_entry_capacity = cap;
    }
    i32 index = os_entry_count++;
    os_file_entry *entry = &os_entries[index];
    memcpy(os_entry_paths + os_entry_bytes, path, bytes);
    entry->path = os_entry_bytes;
    entry->name = need - 1 - strlen(child->name);
    entry->size = child->size;
    os_entry_bytes = need;
    entry->depth = depth;
    entry->parent = parent;
    entry->is_dir = child->is_dir;
    return index;
}

// Large flat folders must not reallocate and copy the list for every file.
static ns_bool os_scan_reserve(os_scan_child **children, i32 count, i32 *capacity) {
    if (count < *capacity) return true;
    size_t cap = count ? (size_t)count * 2 : 64;
    os_scan_child *grown = cap <= INT_MAX && cap <= SIZE_MAX / sizeof(os_scan_child)
        ? realloc(*children, cap * sizeof(os_scan_child)) : NULL;
    if (!grown) {
        os_scan_failed = true;
        return false;
    }
    *children = grown;
    *capacity = (i32)cap;
    return true;
}

static void os_dir_scan_recursive(const char *root, i32 depth, i32 parent, i32 limit) {
    if (os_scan_stopped()) return;
    i32 capacity = 0;
#ifdef NS_WIN
    // Keep paths comparable to caller-built children (e.g. root + "/src").
    const char separator = strchr(root, '/') ? '/' : '\\';
    char pattern[OS_MAX_PATH];
    wchar_t wide_pattern[OS_MAX_PATH];
    snprintf(pattern, sizeof(pattern), "%s\\*", root);
    os_scan_child *children = NULL;
    i32 count = 0;
    if (os_win_utf8_to_wide(pattern, wide_pattern, OS_MAX_PATH)) {
        WIN32_FIND_DATAW found;
        HANDLE handle = FindFirstFileW(wide_pattern, &found);
        if (handle == INVALID_HANDLE_VALUE) return;
        do {
            char name[OS_MAX_NAME];
            if (wcscmp(found.cFileName, L".") == 0 || wcscmp(found.cFileName, L"..") == 0 ||
                wcscmp(found.cFileName, L".DS_Store") == 0) continue;
            if (!os_win_wide_to_utf8(found.cFileName, name, (i32)sizeof(name))) continue;
            if (!os_scan_reserve(&children, count, &capacity)) break;
            snprintf(children[count].name, sizeof(children[count].name), "%s", name);
            children[count].size = found.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)
                ? -1 : (i64)(((u64)found.nFileSizeHigh << 32) | found.nFileSizeLow);
            children[count].is_dir = (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
                                     (found.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
            count++;
        } while (!os_scan_stopped() && FindNextFileW(handle, &found));
        FindClose(handle);
    } else {
        WIN32_FIND_DATAA found;
        HANDLE handle = FindFirstFileA(pattern, &found);
        if (handle == INVALID_HANDLE_VALUE) return;
        do {
            if (strcmp(found.cFileName, ".") == 0 || strcmp(found.cFileName, "..") == 0 || strcmp(found.cFileName, ".DS_Store") == 0) continue;
            if (!os_scan_reserve(&children, count, &capacity)) break;
            snprintf(children[count].name, sizeof(children[count].name), "%s", found.cFileName);
            children[count].size = found.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)
                ? -1 : (i64)(((u64)found.nFileSizeHigh << 32) | found.nFileSizeLow);
            children[count].is_dir = (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
                                     (found.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
            count++;
        } while (!os_scan_stopped() && FindNextFileA(handle, &found));
        FindClose(handle);
    }
#else
    const char separator = '/';
    DIR *dir = opendir(root);
    if (!dir) return;

    os_scan_child *children = NULL;
    i32 count = 0;
    struct dirent *item;
    while (!os_scan_stopped() && (item = readdir(dir)) != NULL) {
        if (strcmp(item->d_name, ".") == 0 || strcmp(item->d_name, "..") == 0 || strcmp(item->d_name, ".DS_Store") == 0) continue;
        char path[OS_MAX_PATH];
        snprintf(path, sizeof(path), "%s/%s", root, item->d_name);
        struct stat info;
        if (lstat(path, &info) != 0) continue;
        if (!os_scan_reserve(&children, count, &capacity)) break;
        snprintf(children[count].name, sizeof(children[count].name), "%s", item->d_name);
        children[count].size = S_ISREG(info.st_mode) ? (i64)info.st_size : -1;
        children[count].is_dir = S_ISDIR(info.st_mode);
        count++;
    }
    closedir(dir);
#endif
    if (count > 1 && !os_scan_stopped()) qsort(children, (size_t)count, sizeof(os_scan_child), os_scan_child_compare);

    // Reserve visible siblings before descending, keeping the tree in preorder.
    // A large first subtree must not crowd root files out of the snapshot.
    i32 kept = 0;
    char path[OS_MAX_PATH];
    for (i32 i = 0; i < count && kept < limit - os_entry_count && !os_scan_stopped(); i++) {
        int length = snprintf(path, sizeof(path), "%s%c%s", root, separator, children[i].name);
        if (length < 0 || (size_t)length >= sizeof(path)) continue;
        char relative[OS_MAX_PATH];
        os_relative_path(path, relative, sizeof(relative));
        if (children[i].is_dir && strcmp(children[i].name, ".bin") == 0) continue;
        if (strcmp(relative, "bin/ns_lens") == 0) continue;
        if (os_path_ignored(relative, children[i].is_dir)) continue;
        if (kept != i) children[kept] = children[i];
        kept++;
    }
    for (i32 i = 0; i < kept && !os_scan_failed && !os_scan_stopped(); i++) {
        snprintf(path, sizeof(path), "%s%c%s", root, separator, children[i].name);
        i32 index = os_entry_push(&children[i], path, depth, parent);
        i32 child_limit = limit - (kept - i - 1);
        if (index >= 0 && children[i].is_dir && os_entry_count < child_limit) {
            os_dir_scan_recursive(path, depth + 1, index, child_limit);
        }
    }
    free(children);
}

i32 os_dir_scan_limit(const char *path, i32 limit) {
    os_scan_set_stop(0);
    os_entry_count = 0;
    os_entry_bytes = 0;
    os_scan_failed = false;
    if (!path || !path[0] || limit < 1 || limit > OS_MAX_ENTRIES) return -1;
#ifdef NS_WIN
    DWORD attrs = os_win_attr(path);
    if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY)) return -1;
#else
    struct stat info;
    if (stat(path, &info) != 0 || !S_ISDIR(info.st_mode)) return -1;
#endif
    os_load_gitignore(path);
    os_load_lens_ignore(path);
    // A native caller may pass an entry path from the preceding snapshot.
    char root[OS_MAX_PATH];
    if (strlen(path) >= sizeof(root)) return -1;
    memcpy(root, path, strlen(path) + 1);
    os_dir_scan_recursive(root, 0, -1, limit);
    if (os_scan_failed || os_scan_stopped()) {
        os_entry_count = 0;
        return -1;
    }
    return os_entry_count;
}

i32 os_dir_scan(const char *path) {
    return os_dir_scan_limit(path, OS_DEFAULT_ENTRIES);
}

// Child names of one directory, one per line, in no particular order; "" for
// an empty, missing or unreadable directory. Valid until the next call.
const char *os_dir_list(const char *path) {
    static char *text = NULL;
    size_t used = 0, cap = 0;
    free(text);
    text = NULL;
    if (!path || !path[0]) return "";
#ifdef NS_WIN
    char pattern[OS_MAX_PATH];
    char utf8_name[OS_MAX_PATH];
    wchar_t wide_pattern[OS_MAX_PATH];
    snprintf(pattern, sizeof(pattern), "%s\\*", path);
    WIN32_FIND_DATAW found_w;
    WIN32_FIND_DATAA found_a;
    HANDLE handle = INVALID_HANDLE_VALUE;
    ns_bool wide_list = os_win_utf8_to_wide(pattern, wide_pattern, OS_MAX_PATH);
    if (wide_list) handle = FindFirstFileW(wide_pattern, &found_w);
    else handle = FindFirstFileA(pattern, &found_a);
    if (handle == INVALID_HANDLE_VALUE) return "";
    do {
        const char *name;
        if (wide_list) {
            if (!os_win_wide_to_utf8(found_w.cFileName, utf8_name, (i32)sizeof(utf8_name))) continue;
            name = utf8_name;
        } else {
            name = found_a.cFileName;
        }
#else
    DIR *dir = opendir(path);
    if (!dir) return "";
    struct dirent *item;
    while ((item = readdir(dir)) != NULL) {
        const char *name = item->d_name;
#endif
        if (!strcmp(name, ".") || !strcmp(name, "..") || strchr(name, '\n')) continue;
        size_t n = strlen(name);
        if (used + n + 2 > cap) {
            size_t grown_cap = cap ? cap * 2 : 1024;
            while (grown_cap < used + n + 2) grown_cap *= 2;
            char *grown = realloc(text, grown_cap);
            if (!grown) break;
            text = grown;
            cap = grown_cap;
        }
        memcpy(text + used, name, n);
        used += n;
        text[used++] = '\n';
        text[used] = 0;
#ifdef NS_WIN
    } while (wide_list ? FindNextFileW(handle, &found_w) : FindNextFileA(handle, &found_a));
    FindClose(handle);
#else
    }
    closedir(dir);
#endif
    return text ? text : "";
}

static os_file_entry *os_entry_at(i32 index) {
    if (index < 0 || index >= os_entry_count) return NULL;
    return &os_entries[index];
}

const char *os_entry_name(i32 index) {
    os_file_entry *entry = os_entry_at(index);
    return entry ? os_entry_paths + entry->name : "";
}

const char *os_entry_path(i32 index) {
    os_file_entry *entry = os_entry_at(index);
    return entry ? os_entry_paths + entry->path : "";
}

i32 os_entry_depth(i32 index) {
    os_file_entry *entry = os_entry_at(index);
    return entry ? entry->depth : -1;
}

i32 os_entry_parent(i32 index) {
    os_file_entry *entry = os_entry_at(index);
    return entry ? entry->parent : -1;
}

i32 os_entry_is_dir(i32 index) {
    os_file_entry *entry = os_entry_at(index);
    return entry ? entry->is_dir : 0;
}

i64 os_entry_size(i32 index) {
    os_file_entry *entry = os_entry_at(index);
    return entry ? entry->size : -1;
}

// ---------------------------------------------------------------------------
// Child processes launched by Lens.

#ifdef NS_WIN
#define OS_CHILD_CAP 8
typedef struct os_child {
    i32 pid;
    HANDLE handle;
} os_child;
static os_child os_children[OS_CHILD_CAP];

static void os_child_release(os_child *child) {
    CloseHandle(child->handle);
    child->pid = 0;
    child->handle = NULL;
}

static os_child *os_child_slot(void) {
    for (i32 i = 0; i < OS_CHILD_CAP; i++) {
        os_child *child = &os_children[i];
        if (!child->pid) return child;
        if (WaitForSingleObject(child->handle, 0) == WAIT_OBJECT_0) {
            os_child_release(child);
            return child;
        }
    }
    return NULL;
}

// Only the session log and NUL may be inherited. In particular a debug
// child must not keep a terminal pipe open after Lens closes its panel.
static BOOL os_debug_create(wchar_t *command, const wchar_t *cwd, HANDLE input,
                            HANDLE output, PROCESS_INFORMATION *process) {
    HANDLE handles[] = { input, output };
    STARTUPINFOEXW si = {0};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = input;
    si.StartupInfo.hStdOutput = si.StartupInfo.hStdError = output;
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &size);
    si.lpAttributeList = malloc(size);
    if (!si.lpAttributeList) return FALSE;
    BOOL ok = InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &size);
    if (ok) {
        ok = UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                       handles, sizeof(handles), NULL, NULL) &&
             CreateProcessW(NULL, command, NULL, NULL, TRUE,
                            CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
                            NULL, cwd, &si.StartupInfo, process);
        DeleteProcThreadAttributeList(si.lpAttributeList);
    }
    free(si.lpAttributeList);
    return ok;
}

static os_child *os_child_find(i32 pid) {
    for (i32 i = 0; i < OS_CHILD_CAP; i++) {
        if (os_children[i].pid == pid) return &os_children[i];
    }
    return NULL;
}
#else
#include <signal.h>
#include <sys/wait.h>
#endif

static i32 os_start_child(char **args, const char *folder, const char *source, const char *output) {
#if defined(__APPLE__) && !TARGET_OS_OSX
    ns_unused(args); ns_unused(folder); ns_unused(source); ns_unused(output);
    return 0;
#else
#ifdef NS_WIN
    os_child *slot = os_child_slot();
    wchar_t cwd[OS_MAX_PATH], path[OS_MAX_PATH];
    if (!slot || !os_win_utf8_to_wide(folder, cwd, OS_MAX_PATH) ||
        !os_win_utf8_to_wide(output, path, OS_MAX_PATH)) return 0;
    SECURITY_ATTRIBUTES inherit = { sizeof(inherit), NULL, TRUE };
    HANDLE log = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             &inherit, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (log == INVALID_HANDLE_VALUE) return 0;
    HANDLE input = os_redirect_file(source && *source ? source : "NUL", 1, &inherit);
    wchar_t *command = os_win_build_cmdline(args);
    PROCESS_INFORMATION process = {0};
    BOOL ok = input != INVALID_HANDLE_VALUE && command &&
              os_debug_create(command, cwd, input, log, &process);
    free(command);
    if (input != INVALID_HANDLE_VALUE) CloseHandle(input);
    CloseHandle(log);
    if (!ok) return 0;
    CloseHandle(process.hThread);
    slot->pid = (i32)process.dwProcessId;
    slot->handle = process.hProcess;
    return slot->pid;
#else
    int fd = open(output, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return 0;
    pid_t pid = fork();
    if (pid < 0) { close(fd); return 0; }
    if (pid == 0) {
        setsid();
        if (chdir(folder) != 0) _exit(127);
        int input = open(source && *source ? source : "/dev/null", O_RDONLY);
        if (input < 0 || dup2(input, STDIN_FILENO) < 0) _exit(127);
        dup2(fd, STDOUT_FILENO);
        dup2(fd, STDERR_FILENO);
        for (int handle = 3; handle < 4096; ++handle) close(handle);
        execvp(args[0], args);
        _exit(127);
    }
    close(fd);
    return (i32)pid;
#endif
#endif
}

i32 os_spawn(const char *argv, const char *folder, const char *output) {
    return os_spawn_input(argv, folder, "", output);
}

i32 os_spawn_input(const char *argv, const char *folder, const char *input, const char *output) {
    char storage[32768];
    char *args[257];
    if (!folder || !folder[0] || !output || !output[0] ||
        !os_run_split(argv, storage, sizeof(storage), args, 257)) return 0;
    return os_start_child(args, folder, input, output);
}

// Launch before any debugger protocol is active in the child. Unlike a PTY
// login shell this cannot flush a queued command during terminal startup.
i32 os_launch_ns_debug(const char *exe, const char *folder, const char *entry, const char *session) {
    if (!exe || !exe[0] || !folder || !folder[0] || !session || !session[0]) return 0;
    char output[8192];
    if (snprintf(output, sizeof(output), "%s/output.log", session) >= (int)sizeof(output)) return 0;
    char *args[] = { (char *)exe, "run", "--debug-session", (char *)session,
                     entry && entry[0] ? (char *)entry : NULL, NULL };
    return os_start_child(args, folder, "", output);
}

i32 os_process_exit(i32 pid) {
    if (pid <= 0) return -2;
#ifdef NS_WIN
    os_child *child = os_child_find(pid);
    if (!child) return -2;
    if (WaitForSingleObject(child->handle, 0) == WAIT_TIMEOUT) return -1;
    DWORD code = 0;
    BOOL ok = GetExitCodeProcess(child->handle, &code);
    os_child_release(child);
    return ok ? (i32)code : -2;
#else
    int status;
    pid_t done;
    do { done = waitpid((pid_t)pid, &status, WNOHANG); } while (done < 0 && errno == EINTR);
    if (done < 0) return -2;
    if (!done) return -1;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return WIFSIGNALED(status) ? 128 + WTERMSIG(status) : -2;
#endif
}

i32 os_process_alive(i32 pid) {
    if (pid <= 0) return 0;
#ifdef NS_WIN
    os_child *child = os_child_find(pid);
    if (!child) return 0;
    if (WaitForSingleObject(child->handle, 0) == WAIT_TIMEOUT) return 1;
    os_child_release(child);
    return 0;
#else
    // Reap here as well: a child that exited stays a zombie until it is waited
    // for, and a zombie still answers kill(pid, 0).
    int status = 0;
    pid_t done = waitpid((pid_t)pid, &status, WNOHANG);
    if (done == (pid_t)pid) return 0;
    if (done < 0) return kill((pid_t)pid, 0) == 0 ? 1 : 0;
    return 1;
#endif
}

i32 os_process_stop(i32 pid) {
    if (pid <= 0) return 0;
#ifdef NS_WIN
    os_child *child = os_child_find(pid);
    if (!child) return 0;
    if (!TerminateProcess(child->handle, 0)) return 0;
    os_child_release(child);
    return 1;
#else
    if (kill((pid_t)pid, SIGTERM) != 0) return 0;
    return 1;
#endif
}

#if !defined(__APPLE__)
i32 os_open_path(const char *path) { ns_unused(path); return 0; }
i32 os_copy_file_url(const char *path) { ns_unused(path); return 0; }
i32 os_trash_path(const char *path) { ns_unused(path); return 0; }

i32 os_share_file(const char *path) { ns_unused(path); return 0; }
i32 os_save_to_photos(const char *path) { ns_unused(path); return 0; }
#endif

// Start another instance of this program, detached, the same way it was
// started: the executable with the original arguments, so an interpreted
// program reruns `ns run <entry>` and a native build relaunches itself. The
// new instance reads `arg` as its first program argument (NS_ARGC = 1,
// NS_ARG0 = arg) and starts in the shell's directory ($PWD) when one is known.
#if defined(__APPLE__) && !TARGET_OS_OSX
i32 os_launch_self(const char *arg) {
    ns_unused(arg);
    return 0;
}
#elif defined(NS_WIN)
i32 os_launch_self(const char *arg) {
    char exe[MAX_PATH];
    if (!GetModuleFileNameA(NULL, exe, sizeof(exe))) return 0;
    char command[8192];
    snprintf(command, sizeof(command), "%s", GetCommandLineA());
    char old_argc[64];
    char old_arg[OS_MAX_PATH];
    DWORD argc_len = GetEnvironmentVariableA("NS_ARGC", old_argc, sizeof(old_argc));
    DWORD arg_len = GetEnvironmentVariableA("NS_ARG0", old_arg, sizeof(old_arg));
    SetEnvironmentVariableA("NS_ARGC", "1");
    SetEnvironmentVariableA("NS_ARG0", arg ? arg : "");
    STARTUPINFOA startup;
    PROCESS_INFORMATION process;
    ZeroMemory(&startup, sizeof(startup));
    ZeroMemory(&process, sizeof(process));
    startup.cb = sizeof(startup);
    BOOL launched = CreateProcessA(exe, command, NULL, NULL, FALSE, DETACHED_PROCESS, NULL, NULL, &startup, &process);
    SetEnvironmentVariableA("NS_ARGC", argc_len > 0 && argc_len < (DWORD)sizeof(old_argc) ? old_argc : NULL);
    SetEnvironmentVariableA("NS_ARG0", arg_len > 0 && arg_len < (DWORD)sizeof(old_arg) ? old_arg : NULL);
    if (!launched) return 0;
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return 1;
}
#else
i32 os_launch_self(const char *arg) {
    static char exe[OS_MAX_PATH];
#if defined(__APPLE__)
    uint32_t exe_size = sizeof(exe);
    if (_NSGetExecutablePath(exe, &exe_size) != 0) return 0;
    i32 argc = *_NSGetArgc();
    char **source = *_NSGetArgv();
#else
    ssize_t exe_len = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (exe_len <= 0) return 0;
    exe[exe_len] = '\0';
    static char cmdline[65536];
    i32 cmd_len = 0;
    i32 fd = open("/proc/self/cmdline", O_RDONLY);
    if (fd >= 0) {
        ssize_t got = read(fd, cmdline, sizeof(cmdline) - 1);
        if (got > 0) cmd_len = (i32)got;
        close(fd);
    }
    cmdline[cmd_len] = '\0';
    char *split[256];
    i32 argc = 0;
    for (i32 at = 0; at < cmd_len && argc < 255; at += (i32)strlen(cmdline + at) + 1) {
        split[argc++] = cmdline + at;
    }
    char **source = split;
#endif
    if (argc > 255) argc = 255;
    // Everything the child needs is built before fork(): after it only
    // async-signal-safe calls run, since the parent has other threads.
    char *child_argv[256];
    child_argv[0] = exe;
    for (i32 i = 1; i < argc; i++) child_argv[i] = source[i];
    child_argv[argc < 1 ? 1 : argc] = NULL;

    i32 env_count = 0;
    while (environ && environ[env_count]) env_count++;
    char **child_env = (char **)malloc(sizeof(char *) * (size_t)(env_count + 3));
    if (!child_env) return 0;
    static char argc_entry[] = "NS_ARGC=1";
    char *arg_entry = (char *)malloc(strlen(arg ? arg : "") + 9);
    if (!arg_entry) {
        free(child_env);
        return 0;
    }
    sprintf(arg_entry, "NS_ARG0=%s", arg ? arg : "");
    i32 n = 0;
    child_env[n++] = argc_entry;
    child_env[n++] = arg_entry;
    for (i32 i = 0; i < env_count; i++) {
        if (strncmp(environ[i], "NS_ARGC=", 8) == 0 || strncmp(environ[i], "NS_ARG0=", 8) == 0) continue;
        child_env[n++] = environ[i];
    }
    child_env[n] = NULL;

    const char *dir = getenv("PWD");
    struct stat dir_stat;
    if (!dir || stat(dir, &dir_stat) != 0 || !S_ISDIR(dir_stat.st_mode)) dir = NULL;

    pid_t pid = fork();
    if (pid == 0) {
        // Detach twice so the new instance outlives this one and is never
        // left as this process's zombie.
        setsid();
        if (fork() != 0) _exit(0);
        for (int fd = 3; fd < 256; fd++) close(fd);
        if (dir && chdir(dir) != 0) {
            // Keep the inherited working directory when PWD cannot be entered.
        }
        execve(exe, child_argv, child_env);
        _exit(127);
    }
    free(arg_entry);
    free(child_env);
    if (pid < 0) return 0;
    int status = 0;
    waitpid(pid, &status, 0);
    return 1;
}
#endif

// ---------------------------------------------------------------------------
// Interactive shell over a pseudo-terminal.
//
// The window backends only carry keyboard input; a real shell needs a tty for
// its line editor, job control and full-screen programs. Each slot owns a pty
// master plus the shell it started, so a viewer can read output and write key
// bytes without blocking a frame. Only desktop POSIX hosts offer this; other
// targets return a zero handle so callers can hide the feature.

#define OS_PTY_SLOTS 4
#define OS_PTY_READ_MAX 65536

#if defined(NS_WIN)

typedef void *ns_hpcon_t;
typedef HRESULT (WINAPI *pfn_CreatePseudoConsole)(COORD size, HANDLE hInput, HANDLE hOutput, DWORD dwFlags, ns_hpcon_t *phPC);
typedef HRESULT (WINAPI *pfn_ResizePseudoConsole)(ns_hpcon_t hPC, COORD size);
typedef void (WINAPI *pfn_ClosePseudoConsole)(ns_hpcon_t hPC);

#ifndef PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE
#define PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE 0x00020016
#endif

typedef struct os_win_pty_slot {
    ns_hpcon_t hpc;
    HANDLE h_in_write;
    HANDLE h_out_read;
    HANDLE h_process;
    HANDLE h_thread;
    i32 alive;
} os_win_pty_slot;

static os_win_pty_slot os_win_ptys[OS_PTY_SLOTS];
static ns_thread_local char os_pty_text[OS_PTY_READ_MAX + 1];
static pfn_CreatePseudoConsole p_CreatePseudoConsole;
static pfn_ResizePseudoConsole p_ResizePseudoConsole;
static pfn_ClosePseudoConsole p_ClosePseudoConsole;
static ns_bool os_win_conpty_loaded = false;

static ns_bool os_win_load_conpty(void) {
    if (!os_win_conpty_loaded) {
        os_win_conpty_loaded = true;
        HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
        if (k32) {
            p_CreatePseudoConsole = (pfn_CreatePseudoConsole)(void *)GetProcAddress(k32, "CreatePseudoConsole");
            p_ResizePseudoConsole = (pfn_ResizePseudoConsole)(void *)GetProcAddress(k32, "ResizePseudoConsole");
            p_ClosePseudoConsole = (pfn_ClosePseudoConsole)(void *)GetProcAddress(k32, "ClosePseudoConsole");
        }
    }
    return p_CreatePseudoConsole && p_ResizePseudoConsole && p_ClosePseudoConsole;
}

static os_win_pty_slot *os_win_pty_at(i32 handle) {
    if (handle <= 0 || handle > OS_PTY_SLOTS) return NULL;
    os_win_pty_slot *slot = &os_win_ptys[handle - 1];
    return slot->hpc ? slot : NULL;
}

static void os_win_pty_check(os_win_pty_slot *slot) {
    if (!slot || !slot->alive || !slot->h_process) return;
    if (WaitForSingleObject(slot->h_process, 0) != WAIT_TIMEOUT) {
        slot->alive = 0;
    }
}

i32 os_pty_open(const char *folder, i32 cols, i32 rows) {
    if (!os_win_load_conpty()) return 0;
    if (cols < 2) cols = 2;
    if (rows < 2) rows = 2;
    if (cols > 1000) cols = 1000;
    if (rows > 1000) rows = 1000;

    i32 index = -1;
    for (i32 i = 0; i < OS_PTY_SLOTS; i++) {
        if (!os_win_ptys[i].hpc) { index = i; break; }
    }
    if (index < 0) return 0;

    HANDLE in_read = NULL, in_write = NULL;
    HANDLE out_read = NULL, out_write = NULL;
    if (!CreatePipe(&in_read, &in_write, NULL, 0)) return 0;
    if (!CreatePipe(&out_read, &out_write, NULL, 0)) {
        CloseHandle(in_read);
        CloseHandle(in_write);
        return 0;
    }

    COORD size = { (SHORT)cols, (SHORT)rows };
    ns_hpcon_t hpc = NULL;
    HRESULT hr = p_CreatePseudoConsole(size, in_read, out_write, 0, &hpc);
    CloseHandle(in_read);
    CloseHandle(out_write);
    if (FAILED(hr) || !hpc) {
        CloseHandle(in_write);
        CloseHandle(out_read);
        return 0;
    }

    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &attr_size);
    LPPROC_THREAD_ATTRIBUTE_LIST attr_list = (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(attr_size);
    if (!attr_list || !InitializeProcThreadAttributeList(attr_list, 1, 0, &attr_size)) {
        free(attr_list);
        p_ClosePseudoConsole(hpc);
        CloseHandle(in_write);
        CloseHandle(out_read);
        return 0;
    }
    if (!UpdateProcThreadAttribute(attr_list, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE,
                                   hpc, sizeof(hpc), NULL, NULL)) {
        DeleteProcThreadAttributeList(attr_list);
        free(attr_list);
        p_ClosePseudoConsole(hpc);
        CloseHandle(in_write);
        CloseHandle(out_read);
        return 0;
    }

    wchar_t wcwd[OS_MAX_PATH];
    LPCWSTR cwd_ptr = NULL;
    if (folder && folder[0] && os_win_utf8_to_wide(folder, wcwd, OS_MAX_PATH)) {
        cwd_ptr = wcwd;
    }

    wchar_t cmd[MAX_PATH];
    wchar_t comspec[MAX_PATH];
    DWORD clen = GetEnvironmentVariableW(L"COMSPEC", comspec, MAX_PATH);
    if (clen > 0 && clen < MAX_PATH) {
        wcsncpy(cmd, comspec, MAX_PATH - 1);
        cmd[MAX_PATH - 1] = L'\0';
    } else {
        wcscpy(cmd, L"powershell.exe");
    }

    STARTUPINFOEXW si;
    ZeroMemory(&si, sizeof(si));
    si.StartupInfo.cb = sizeof(si);
    si.lpAttributeList = attr_list;
    PROCESS_INFORMATION pi;
    ZeroMemory(&pi, sizeof(pi));

    // Wine can pass the parent's redirected stdio to the shell even when it
    // is attached to ConPTY. Reopen the console devices from inside that
    // console. Native Windows supplies the correct handles on its own.
    const wchar_t *shell = NULL;
    if (clen >= 8 && clen < MAX_PATH && !lstrcmpiW(cmd + clen - 8, L"\\cmd.exe") &&
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version")) {
        shell = comspec;
        si.StartupInfo.dwFlags |= STARTF_USESTDHANDLES;
        wcscpy(cmd, L"cmd.exe /d /c \"%ComSpec%\" <CONIN$ >CONOUT$ 2>&1");
    }
    BOOL ok = CreateProcessW(shell, cmd, NULL, NULL, FALSE,
                             EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT,
                             NULL, cwd_ptr, &si.StartupInfo, &pi);
    if (!ok) {
        wcscpy(cmd, L"cmd.exe");
        ok = CreateProcessW(NULL, cmd, NULL, NULL, FALSE,
                            EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT,
                            NULL, cwd_ptr, &si.StartupInfo, &pi);
    }
    DeleteProcThreadAttributeList(attr_list);
    free(attr_list);
    if (!ok) {
        p_ClosePseudoConsole(hpc);
        CloseHandle(in_write);
        CloseHandle(out_read);
        return 0;
    }

    os_win_pty_slot *slot = &os_win_ptys[index];
    slot->hpc = hpc;
    slot->h_in_write = in_write;
    slot->h_out_read = out_read;
    slot->h_process = pi.hProcess;
    slot->h_thread = pi.hThread;
    slot->alive = 1;
    return index + 1;
}

const char *os_pty_read(i32 handle, i32 capacity) {
    os_win_pty_slot *slot = os_win_pty_at(handle);
    if (!slot || capacity <= 0) return "";
    if (capacity > OS_PTY_READ_MAX) capacity = OS_PTY_READ_MAX;
    DWORD avail = 0;
    if (!PeekNamedPipe(slot->h_out_read, NULL, 0, NULL, &avail, NULL)) {
        slot->alive = 0;
        return "";
    }
    if (avail == 0) {
        os_win_pty_check(slot);
        return "";
    }
    DWORD want = (DWORD)capacity;
    if (avail < want) want = avail;
    DWORD got = 0;
    if (!ReadFile(slot->h_out_read, os_pty_text, want, &got, NULL) || got == 0) {
        os_win_pty_check(slot);
        return "";
    }
    os_pty_text[got] = '\0';
    return os_pty_text;
}

i32 os_pty_write(i32 handle, const char *data) {
    os_win_pty_slot *slot = os_win_pty_at(handle);
    if (!slot || !data) return -1;
    size_t len = strlen(data);
    size_t total = 0;
    while (total < len) {
        DWORD chunk = (len - total > 65536) ? 65536 : (DWORD)(len - total);
        DWORD written = 0;
        if (!WriteFile(slot->h_in_write, data + total, chunk, &written, NULL) || written == 0) {
            return total > 0 ? (i32)total : -1;
        }
        total += (size_t)written;
    }
    return (i32)total;
}

i32 os_pty_resize(i32 handle, i32 cols, i32 rows) {
    os_win_pty_slot *slot = os_win_pty_at(handle);
    if (!slot || !os_win_load_conpty()) return 0;
    if (cols < 2) cols = 2;
    if (rows < 2) rows = 2;
    if (cols > 1000) cols = 1000;
    if (rows > 1000) rows = 1000;
    COORD size = { (SHORT)cols, (SHORT)rows };
    return SUCCEEDED(p_ResizePseudoConsole(slot->hpc, size)) ? 1 : 0;
}

i32 os_pty_running(i32 handle) {
    os_win_pty_slot *slot = os_win_pty_at(handle);
    if (!slot) return 0;
    os_win_pty_check(slot);
    return slot->alive;
}

void os_pty_close(i32 handle) {
    os_win_pty_slot *slot = os_win_pty_at(handle);
    if (!slot) return;
    if (slot->hpc && p_ClosePseudoConsole) {
        p_ClosePseudoConsole(slot->hpc);
        slot->hpc = NULL;
    }
    if (slot->h_in_write) { CloseHandle(slot->h_in_write); slot->h_in_write = NULL; }
    if (slot->h_out_read) { CloseHandle(slot->h_out_read); slot->h_out_read = NULL; }
    if (slot->h_process) {
        if (slot->alive) {
            TerminateProcess(slot->h_process, 1);
            WaitForSingleObject(slot->h_process, 500);
        }
        CloseHandle(slot->h_process);
        slot->h_process = NULL;
    }
    if (slot->h_thread) { CloseHandle(slot->h_thread); slot->h_thread = NULL; }
    slot->alive = 0;
}

#elif defined(__APPLE__) && (TARGET_OS_IOS || (defined(TARGET_OS_VISION) && TARGET_OS_VISION))

i32 os_pty_open(const char *folder, i32 cols, i32 rows) {
    ns_unused(folder);
    ns_unused(cols);
    ns_unused(rows);
    return 0;
}

const char *os_pty_read(i32 handle, i32 capacity) {
    ns_unused(handle);
    ns_unused(capacity);
    return "";
}

i32 os_pty_write(i32 handle, const char *data) {
    ns_unused(handle);
    ns_unused(data);
    return -1;
}

i32 os_pty_resize(i32 handle, i32 cols, i32 rows) {
    ns_unused(handle);
    ns_unused(cols);
    ns_unused(rows);
    return 0;
}

i32 os_pty_running(i32 handle) {
    ns_unused(handle);
    return 0;
}

void os_pty_close(i32 handle) { ns_unused(handle); }

#else

#if defined(__linux__)
// glibc hides the XSI pty helpers behind feature macros the project does not
// set, so declare the libc symbols this implementation uses explicitly.
extern int posix_openpt(int oflag);
extern int grantpt(int fd);
extern int unlockpt(int fd);
extern char *ptsname(int fd);
#endif

typedef struct os_pty_slot {
    int fd;
    pid_t pid;
    i32 alive;
} os_pty_slot;

static os_pty_slot os_ptys[OS_PTY_SLOTS] = {
    { -1, 0, 0 }, { -1, 0, 0 }, { -1, 0, 0 }, { -1, 0, 0 }
};
static ns_thread_local char os_pty_text[OS_PTY_READ_MAX + 1];

static os_pty_slot *os_pty_at(i32 handle) {
    if (handle <= 0 || handle > OS_PTY_SLOTS) return NULL;
    os_pty_slot *slot = &os_ptys[handle - 1];
    return slot->fd >= 0 ? slot : NULL;
}

// Reap the shell the moment it exits. The master can still hold its final
// output; the reader drains that before it closes the handle.
static void os_pty_check(os_pty_slot *slot) {
    if (!slot || !slot->alive || slot->pid <= 0) return;
    int status = 0;
    pid_t done = waitpid(slot->pid, &status, WNOHANG);
    if (done == slot->pid || (done < 0 && errno == ECHILD)) slot->alive = 0;
}

i32 os_pty_open(const char *folder, i32 cols, i32 rows) {
    if (cols < 2) cols = 2;
    if (rows < 2) rows = 2;
    if (cols > 1000) cols = 1000;
    if (rows > 1000) rows = 1000;

    int master = posix_openpt(O_RDWR | O_NOCTTY);
    if (master < 0) return 0;
    if (grantpt(master) != 0 || unlockpt(master) != 0) {
        close(master);
        return 0;
    }
    // ptsname returns a static buffer; it is read before fork and only the UI
    // thread ever opens a terminal.
    const char *slave_name = ptsname(master);
    if (!slave_name) {
        close(master);
        return 0;
    }

    struct winsize size;
    memset(&size, 0, sizeof(size));
    size.ws_col = (unsigned short)cols;
    size.ws_row = (unsigned short)rows;
    ioctl(master, TIOCSWINSZ, &size);

    const char *shell = getenv("SHELL");
    if (!shell || !shell[0]) {
#if defined(__APPLE__)
        shell = "/bin/zsh";
#else
        shell = "/bin/sh";
#endif
    }
    const char *dir = (folder && folder[0]) ? folder : ".";
    long open_max = sysconf(_SC_OPEN_MAX);
    int close_limit = open_max > 3 && open_max < 4096 ? (int)open_max : 4096;

    // Build the child's environment before forking: setenv is not safe between
    // fork and exec in a host that runs search and Git workers.
    char *child_env[1024];
    int child_env_count = 0;
    for (char **entry = environ; entry && *entry && child_env_count < 1020; entry++) {
        if (strncmp(*entry, "TERM=", 5) == 0) continue;
        if (strncmp(*entry, "COLORTERM=", 10) == 0) continue;
        child_env[child_env_count++] = *entry;
    }
    static char term_env[] = "TERM=xterm-256color";
    static char color_env[] = "COLORTERM=truecolor";
    child_env[child_env_count++] = term_env;
    child_env[child_env_count++] = color_env;
    child_env[child_env_count] = NULL;
    char *child_argv[3];
    child_argv[0] = (char *)shell;
    child_argv[1] = (char *)"-l";
    child_argv[2] = NULL;
    char *fallback_argv[3];
    fallback_argv[0] = (char *)"/bin/sh";
    fallback_argv[1] = (char *)"-l";
    fallback_argv[2] = NULL;

    pid_t pid = fork();
    if (pid < 0) {
        close(master);
        return 0;
    }
    if (pid == 0) {
        // The child is a session leader with the pty as its controlling
        // terminal, so job control and SIGWINCH work normally.
        setsid();
        int slave = open(slave_name, O_RDWR);
        if (slave < 0) _exit(127);
        ioctl(slave, TIOCSCTTY, 0);
        dup2(slave, STDIN_FILENO);
        dup2(slave, STDOUT_FILENO);
        dup2(slave, STDERR_FILENO);
        if (slave > STDERR_FILENO) close(slave);
        close(master);
        // GUI hosts keep many descriptors open; none belong to the shell.
        for (int fd = 3; fd < close_limit; fd++) close(fd);
        if (chdir(dir) != 0) _exit(127);
        execve(shell, child_argv, child_env);
        execve("/bin/sh", fallback_argv, child_env);
        _exit(127);
    }

    int flags = fcntl(master, F_GETFL, 0);
    if (flags >= 0) fcntl(master, F_SETFL, flags | O_NONBLOCK);
    for (i32 i = 0; i < OS_PTY_SLOTS; i++) {
        if (os_ptys[i].fd >= 0) continue;
        os_ptys[i].fd = master;
        os_ptys[i].pid = pid;
        os_ptys[i].alive = 1;
        return i + 1;
    }
    close(master);
    kill(-pid, SIGKILL);
    int status = 0;
    waitpid(pid, &status, 0);
    return 0;
}

const char *os_pty_read(i32 handle, i32 capacity) {
    os_pty_slot *slot = os_pty_at(handle);
    if (!slot) return "";
    if (capacity < 1) capacity = 1;
    if (capacity > OS_PTY_READ_MAX) capacity = OS_PTY_READ_MAX;
    ssize_t got = read(slot->fd, os_pty_text, (size_t)capacity);
    if (got > 0) {
        os_pty_text[got] = '\0';
        return os_pty_text;
    }
    os_pty_text[0] = '\0';
    if (got == 0) {
        slot->alive = 0;
        return "";
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
        os_pty_check(slot);
        return "";
    }
    // EIO on macOS and EOF on Linux both mean the slave side is gone.
    slot->alive = 0;
    return "";
}

i32 os_pty_write(i32 handle, const char *data) {
    os_pty_slot *slot = os_pty_at(handle);
    if (!slot || !data) return -1;
    size_t length = strlen(data);
    if (length == 0) return 0;
    size_t written = 0;
    for (int attempt = 0; attempt < 64 && written < length; attempt++) {
        ssize_t got = write(slot->fd, data + written, length - written);
        if (got > 0) {
            written += (size_t)got;
            continue;
        }
        if (got < 0 && (errno == EINTR)) continue;
        if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        break;
    }
    return (i32)written;
}

i32 os_pty_resize(i32 handle, i32 cols, i32 rows) {
    os_pty_slot *slot = os_pty_at(handle);
    if (!slot) return 0;
    if (cols < 2) cols = 2;
    if (rows < 2) rows = 2;
    if (cols > 1000) cols = 1000;
    if (rows > 1000) rows = 1000;
    struct winsize size;
    memset(&size, 0, sizeof(size));
    size.ws_col = (unsigned short)cols;
    size.ws_row = (unsigned short)rows;
    return ioctl(slot->fd, TIOCSWINSZ, &size) == 0 ? 1 : 0;
}

i32 os_pty_running(i32 handle) {
    os_pty_slot *slot = os_pty_at(handle);
    if (!slot) return 0;
    os_pty_check(slot);
    return slot->alive ? 1 : 0;
}

void os_pty_close(i32 handle) {
    os_pty_slot *slot = os_pty_at(handle);
    if (!slot) return;
    pid_t pid = slot->pid;
    close(slot->fd);
    slot->fd = -1;
    slot->pid = 0;
    slot->alive = 0;
    if (pid <= 0) return;
    // Reap first: after a child is gone its pid may belong to another process
    // group, so a signal must not be sent in its name.
    int status = 0;
    if (waitpid(pid, &status, WNOHANG) != 0) return;
    // Hang up the whole session, then make sure it is reaped: a zombie shell
    // outlives the window otherwise.
    kill(-pid, SIGHUP);
    if (waitpid(pid, &status, WNOHANG) == 0) {
        kill(-pid, SIGKILL);
        waitpid(pid, &status, 0);
    }
}

#endif

// Bounded native services used by code atlases and other local tools.
static ns_thread_local char os_hash_hex[65];
const char *os_text_hash(const char *text) {
    if (!text) return "";
    u8 digest[32];
    ns_sha256_core_hash(text, strlen(text), digest);
    ns_sha256_core_hex(digest, os_hash_hex);
    return os_hash_hex;
}

// Line widths past the histogram share its last bucket; a percentile landing
// there reports the longest line instead.
#define OS_TEXT_WIDTH_BUCKETS 1024

static void os_text_width_count(u32 *widths, i64 columns, i64 *filled) {
    if (columns <= 0) return;
    widths[columns < OS_TEXT_WIDTH_BUCKETS ? columns : OS_TEXT_WIDTH_BUCKETS]++;
    (*filled)++;
}

// Extra rows of every line at least OS_TEXT_WIDTH_BUCKETS wide when lines
// wrap at `wrap` columns. Those widths are not in the histogram, so reread.
static int os_text_long_rows(FILE *file, i64 wrap, i64 *rows, const ns_sha256_core_ctx *source) {
    if (fseek(file, 0, SEEK_SET) != 0) return 0;
    ns_sha256_core_ctx check;
    if (source) ns_sha256_core_init(&check);
    i64 columns = 0;
    u8 data[65536];
    size_t count;
    while ((count = fread(data, 1, sizeof(data), file)) > 0) {
        if (source) ns_sha256_core_update(&check, data, count);
        for (size_t i = 0; i < count; i++) {
            if (data[i] == '\n') {
                if (columns >= OS_TEXT_WIDTH_BUCKETS) *rows += (columns - 1) / wrap;
                columns = 0;
            } else if (data[i] != '\r') columns++;
        }
    }
    if (columns >= OS_TEXT_WIDTH_BUCKETS) *rows += (columns - 1) / wrap;
    if (ferror(file)) return 0;
    if (!source) return 1;
    // A concurrent write must not mix the layout of one file revision
    // with the hash of another, even when size and mtime are unchanged.
    ns_sha256_core_ctx first = *source;
    u8 a[32], b[32];
    ns_sha256_core_final(&first, a);
    ns_sha256_core_final(&check, b);
    return memcmp(a, b, sizeof(a)) == 0;
}

static ns_bool os_read_text_metrics(FILE *file, i64 *values, ns_sha256_core_ctx *hash) {
    i64 lines = 1, columns = 0, longest = 0, filled = 0;
    u32 widths[OS_TEXT_WIDTH_BUCKETS + 1] = {0};
    u8 data[65536];
    size_t count;
    while ((count = fread(data, 1, sizeof(data), file)) > 0) {
        if (hash) ns_sha256_core_update(hash, data, count);
        for (size_t i = 0; i < count; i++) {
            if (data[i] == '\n') {
                if (columns > longest) longest = columns;
                os_text_width_count(widths, columns, &filled);
                columns = 0;
                lines++;
            } else if (data[i] != '\r') columns++;
        }
    }
    if (ferror(file)) return 0;
    if (columns > longest) longest = columns;
    os_text_width_count(widths, columns, &filled);
    i64 typical = 0, need = (filled * 9 + 9) / 10, seen = 0;
    for (i64 w = 1; w <= OS_TEXT_WIDTH_BUCKETS && filled > 0; w++) {
        seen += widths[w];
        if (seen >= need) {
            typical = w < OS_TEXT_WIDTH_BUCKETS ? w : longest;
            break;
        }
    }
    // A line of w columns wrapped at `typical` takes ceil(w / typical) rows.
    i64 rows = lines;
    if (typical > 0) {
        for (i64 w = typical + 1; w < OS_TEXT_WIDTH_BUCKETS; w++) rows += (i64)widths[w] * ((w - 1) / typical);
        if (longest > typical && widths[OS_TEXT_WIDTH_BUCKETS] > 0 &&
            !os_text_long_rows(file, typical, &rows, hash)) return 0;
    }
    values[0] = lines;
    values[1] = longest;
    values[2] = typical;
    values[3] = rows;
    return 1;
}

static void os_reset_text_metrics(i64 *values) {
    values[0] = -1;
    values[1] = values[2] = values[3] = 0;
}

ns_bool os_file_text_metrics(const char *path, i64 *values) {
    if (!values) return 0;
    os_reset_text_metrics(values);
    FILE *file = path ? os_fopen(path, "rb") : NULL;
    if (!file) return 0;
    ns_bool ok = os_read_text_metrics(file, values, NULL);
    fclose(file);
    return ok;
}

static ns_bool os_read_file_hash(FILE *file, ns_sha256_core_ctx *hash) {
    u8 data[65536];
    size_t size;
    while ((size = fread(data, 1, sizeof(data), file)) > 0) ns_sha256_core_update(hash, data, size);
    return !ferror(file);
}

// Hash and optionally measure the very same bytes through one file handle.
static const char *os_file_snapshot(const char *path, i64 *values) {
    if (!path) return "";
    FILE *file = os_fopen(path, "rb");
    if (!file) return "";
#ifdef NS_WIN
    struct _stat64 before = {0}, after = {0};
    if (_fstat64(_fileno(file), &before) != 0) { fclose(file); return ""; }
#else
    struct stat before = {0}, after = {0};
    if (fstat(fileno(file), &before) != 0) { fclose(file); return ""; }
#endif
    ns_sha256_core_ctx ctx;
    ns_sha256_core_init(&ctx);
    u8 digest[32];
    int failed = values ? !os_read_text_metrics(file, values, &ctx) : !os_read_file_hash(file, &ctx);
    fclose(file);
#ifdef NS_WIN
    wchar_t wide[OS_MAX_PATH];
    int st_rc = os_win_utf8_to_wide(path, wide, OS_MAX_PATH) ? _wstat64(wide, &after) : _stat64(path, &after);
    if (failed || st_rc != 0 || before.st_size != after.st_size ||
        before.st_mtime != after.st_mtime || before.st_ctime != after.st_ctime) return "";
#else
    if (failed || stat(path, &after) != 0 || before.st_size != after.st_size ||
        before.st_ino != after.st_ino || before.st_dev != after.st_dev ||
        before.st_mtime != after.st_mtime || before.st_ctime != after.st_ctime) return "";
#endif
#if defined(__APPLE__)
    if (before.st_mtimespec.tv_nsec != after.st_mtimespec.tv_nsec || before.st_ctimespec.tv_nsec != after.st_ctimespec.tv_nsec) return "";
#elif !defined(NS_WIN)
    if (before.st_mtim.tv_nsec != after.st_mtim.tv_nsec || before.st_ctim.tv_nsec != after.st_ctim.tv_nsec) return "";
#endif
    ns_sha256_core_final(&ctx, digest);
    ns_sha256_core_hex(digest, os_hash_hex);
    return os_hash_hex;
}

const char *os_file_hash(const char *path) {
    return os_file_snapshot(path, NULL);
}

const char *os_file_text_snapshot(const char *path, i64 *values) {
    if (!values) return "";
    const char *hash = os_file_snapshot(path, values);
    if (!hash[0]) os_reset_text_metrics(values);
    return hash;
}

#if !(defined(__APPLE__) && TARGET_OS_IPHONE)
static ns_thread_local char *os_git_output;
static ns_thread_local size_t os_git_output_len;
static ns_thread_local i32 os_git_last_status = -1;
i32 os_git_status(void) { return os_git_last_status; }
// A thread's last Git result lives until its next call. Lens calls Git from
// worker tasks, each on a thread of its own, so a result left in thread-local
// storage leaked when the thread ended; these keys free it at thread exit.
#ifdef NS_WIN
static DWORD os_git_fls_index = FLS_OUT_OF_INDEXES;
static INIT_ONCE os_git_fls_once = INIT_ONCE_STATIC_INIT;
static void WINAPI os_git_fls_free(void *ptr) {
    if (!ptr) return;
    char **slots = (char **)ptr;
    for (int i = 0; i < 3; ++i) free(slots[i]);
    free(slots);
}
static BOOL CALLBACK os_git_fls_init(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    ns_unused(once); ns_unused(param); ns_unused(ctx);
    os_git_fls_index = FlsAlloc(os_git_fls_free);
    return TRUE;
}
static char *os_git_keep(int which, char *text) {
    InitOnceExecuteOnce(&os_git_fls_once, os_git_fls_init, NULL, NULL);
    if (os_git_fls_index != FLS_OUT_OF_INDEXES && which >= 0 && which < 3) {
        char **slots = (char **)FlsGetValue(os_git_fls_index);
        if (!slots) {
            slots = (char **)calloc(3, sizeof(char *));
            if (slots) FlsSetValue(os_git_fls_index, slots);
        }
        if (slots) slots[which] = text;
    }
    return text;
}

static ns_bool os_win_append(wchar_t **buf, size_t *len, size_t *cap, const wchar_t *s, size_t n) {
    if (*len + n + 1 > *cap) {
        size_t ncap = (*cap ? *cap : 256);
        while (ncap < *len + n + 1) ncap *= 2;
        wchar_t *grown = (wchar_t *)realloc(*buf, ncap * sizeof(wchar_t));
        if (!grown) return false;
        *buf = grown;
        *cap = ncap;
    }
    if (n > 0) memcpy(*buf + *len, s, n * sizeof(wchar_t));
    *len += n;
    (*buf)[*len] = L'\0';
    return true;
}

static ns_bool os_win_quote_arg(wchar_t **buf, size_t *len, size_t *cap, const char *utf8) {
    int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, NULL, 0);
    if (wlen <= 0) return false;
    wchar_t *arg = (wchar_t *)malloc((size_t)wlen * sizeof(wchar_t));
    if (!arg) return false;
    MultiByteToWideChar(CP_UTF8, 0, utf8, -1, arg, wlen);
    size_t alen = (size_t)(wlen - 1);
    ns_bool need_quote = (alen == 0);
    for (size_t i = 0; i < alen; i++) {
        if (arg[i] == L' ' || arg[i] == L'\t' || arg[i] == L'"') { need_quote = true; break; }
    }
    ns_bool ok = true;
    if (!need_quote) {
        ok = os_win_append(buf, len, cap, arg, alen);
    } else {
        ok = os_win_append(buf, len, cap, L"\"", 1);
        for (size_t i = 0; ok && i < alen; i++) {
            size_t bs = 0;
            while (i < alen && arg[i] == L'\\') { bs++; i++; }
            if (i == alen) {
                for (size_t k = 0; ok && k < bs * 2; k++) ok = os_win_append(buf, len, cap, L"\\", 1);
                break;
            } else if (arg[i] == L'"') {
                for (size_t k = 0; ok && k < bs * 2 + 1; k++) ok = os_win_append(buf, len, cap, L"\\", 1);
                ok = ok && os_win_append(buf, len, cap, L"\"", 1);
            } else {
                for (size_t k = 0; ok && k < bs; k++) ok = os_win_append(buf, len, cap, L"\\", 1);
                ok = ok && os_win_append(buf, len, cap, &arg[i], 1);
            }
        }
        ok = ok && os_win_append(buf, len, cap, L"\"", 1);
    }
    free(arg);
    return ok;
}

static wchar_t *os_win_build_cmdline(char *const argv[]) {
    wchar_t *buf = NULL;
    size_t len = 0, cap = 0;
    for (int i = 0; argv[i]; i++) {
        if (i > 0 && !os_win_append(&buf, &len, &cap, L" ", 1)) { free(buf); return NULL; }
        const char *a = (i == 0 && strcmp(argv[i], "git") == 0) ? "git.exe" : argv[i];
        if (!os_win_quote_arg(&buf, &len, &cap, a)) { free(buf); return NULL; }
    }
    return buf;
}

static wchar_t *os_git_win_build_env(void) {
    LPWCH base = GetEnvironmentStringsW();
    if (!base) return NULL;
    size_t total = 0;
    for (const wchar_t *p = base; *p; ) {
        size_t elen = wcslen(p);
        if (_wcsnicmp(p, L"GIT_TERMINAL_PROMPT=", 20) != 0) total += elen + 1;
        p += elen + 1;
    }
    static const wchar_t prompt_off[] = L"GIT_TERMINAL_PROMPT=0";
    total += (sizeof(prompt_off) / sizeof(wchar_t)) + 1;
    wchar_t *out = (wchar_t *)malloc(total * sizeof(wchar_t));
    if (!out) { FreeEnvironmentStringsW(base); return NULL; }
    size_t pos = 0;
    for (const wchar_t *p = base; *p; ) {
        size_t elen = wcslen(p);
        if (_wcsnicmp(p, L"GIT_TERMINAL_PROMPT=", 20) != 0) {
            memcpy(out + pos, p, (elen + 1) * sizeof(wchar_t));
            pos += elen + 1;
        }
        p += elen + 1;
    }
    FreeEnvironmentStringsW(base);
    memcpy(out + pos, prompt_off, sizeof(prompt_off));
    pos += sizeof(prompt_off) / sizeof(wchar_t);
    out[pos] = L'\0';
    return out;
}

static ns_bool os_git_win_spawn(char *const argv[], ns_bool merge_stderr, ns_bool no_prompt_env,
                                HANDLE *out_read, PROCESS_INFORMATION *out_pi) {
    *out_read = NULL;
    ZeroMemory(out_pi, sizeof(*out_pi));
    wchar_t *cmdline = os_win_build_cmdline(argv);
    if (!cmdline) return false;
    wchar_t *env = no_prompt_env ? os_git_win_build_env() : NULL;
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    HANDLE pipe_r = NULL, pipe_w = NULL;
    if (!CreatePipe(&pipe_r, &pipe_w, &sa, 0)) {
        free(env); free(cmdline); return false;
    }
    SetHandleInformation(pipe_r, HANDLE_FLAG_INHERIT, 0);
    HANDLE h_nul_in = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    HANDLE h_nul_err = merge_stderr ? pipe_w :
                       CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    STARTUPINFOW si;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = (h_nul_in != INVALID_HANDLE_VALUE) ? h_nul_in : NULL;
    si.hStdOutput = pipe_w;
    si.hStdError = (h_nul_err != INVALID_HANDLE_VALUE) ? h_nul_err : NULL;
    BOOL ok = CreateProcessW(NULL, cmdline, NULL, NULL, TRUE,
                             CREATE_NO_WINDOW | (env ? CREATE_UNICODE_ENVIRONMENT : 0),
                             env, NULL, &si, out_pi);
    CloseHandle(pipe_w);
    if (h_nul_in != INVALID_HANDLE_VALUE) CloseHandle(h_nul_in);
    if (!merge_stderr && h_nul_err != INVALID_HANDLE_VALUE) CloseHandle(h_nul_err);
    free(env);
    free(cmdline);
    if (!ok) {
        CloseHandle(pipe_r);
        return false;
    }
    *out_read = pipe_r;
    return true;
}

static const char *os_git_capture(char *const argv[], i32 limit, int *exit_status) {
    free(os_git_output);
    os_git_output = os_git_keep(0, NULL);
    os_git_output_len = 0;
    *exit_status = -1;
    os_git_last_status = -1;
    if (limit < 1 || limit > 1048576) return "";
    HANDLE pipe_r = NULL;
    PROCESS_INFORMATION pi;
    if (!os_git_win_spawn(argv, false, false, &pipe_r, &pi)) return "";
    os_git_output = os_git_keep(0, (char *)malloc((size_t)limit + 1));
    size_t used = 0;
    ns_bool failed = os_git_output == NULL;
    char chunk[8192];
    while (!failed) {
        DWORD n = 0;
        if (!ReadFile(pipe_r, chunk, sizeof(chunk), &n, NULL)) {
            if (GetLastError() == ERROR_BROKEN_PIPE) break;
            failed = true;
            break;
        }
        if (n == 0) break;
        if (used + (size_t)n > (size_t)limit) { failed = true; break; }
        memcpy(os_git_output + used, chunk, (size_t)n);
        used += (size_t)n;
    }
    if (failed) TerminateProcess(pi.hProcess, 1);
    CloseHandle(pipe_r);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = (DWORD)-1;
    if (GetExitCodeProcess(pi.hProcess, &code)) *exit_status = (int)code;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (failed) { free(os_git_output); os_git_output = os_git_keep(0, NULL); return ""; }
    os_git_output[used] = 0;
    os_git_output_len = used;
    os_git_last_status = *exit_status;
    return os_git_output;
}
#else
static pthread_key_t os_git_keys[3];
static pthread_once_t os_git_keys_once = PTHREAD_ONCE_INIT;
static void os_git_keys_init(void) { for (int i = 0; i < 3; ++i) pthread_key_create(&os_git_keys[i], free); }
static char *os_git_keep(int which, char *text) {
    pthread_once(&os_git_keys_once, os_git_keys_init);
    pthread_setspecific(os_git_keys[which], text);
    return text;
}

// Git is launched with an argv vector, never through a shell. Reject truncated
// output instead of letting an incomplete patch masquerade as the entire diff.
static const char *os_git_capture(char *const argv[], i32 limit, int *exit_status) {
    free(os_git_output);
    os_git_output = os_git_keep(0, NULL);
    os_git_output_len = 0;
    *exit_status = -1;
    os_git_last_status = -1;
    if (limit < 1 || limit > 1048576) return "";
    int pipes[2];
    if (pipe(pipes) != 0) return "";
    fcntl(pipes[0], F_SETFD, FD_CLOEXEC);
    fcntl(pipes[1], F_SETFD, FD_CLOEXEC);
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, pipes[1], STDOUT_FILENO);
    posix_spawn_file_actions_addclose(&actions, pipes[0]);
    posix_spawn_file_actions_addclose(&actions, pipes[1]);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    pid_t pid;
    int error = posix_spawnp(&pid, "git", &actions, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&actions);
    close(pipes[1]);
    if (error) { close(pipes[0]); return ""; }
    os_git_output = os_git_keep(0, malloc((size_t)limit + 1));
    size_t used = 0;
    ns_bool failed = os_git_output == NULL;
    char chunk[8192];
    while (!failed) {
        ssize_t n = read(pipes[0], chunk, sizeof(chunk));
        if (n == 0) break;
        if (n < 0) { if (errno == EINTR) continue; failed = true; break; }
        if (used + (size_t)n > (size_t)limit) { failed = true; break; }
        memcpy(os_git_output + used, chunk, (size_t)n);
        used += (size_t)n;
    }
    if (failed) kill(pid, SIGTERM);
    close(pipes[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) { if (errno != EINTR) { failed = true; break; } }
    if (failed) { free(os_git_output); os_git_output = os_git_keep(0, NULL); return ""; }
    os_git_output[used] = 0;
    os_git_output_len = used;
    if (WIFEXITED(status)) *exit_status = WEXITSTATUS(status);
    os_git_last_status = *exit_status;
    return os_git_output;
}
#endif

// Porcelain v1 -z: "XY PATH\0", or "XY TO\0FROM\0" when either status is R/C.
// NUL separators cannot cross the FFI string boundary, so the result is one
// path per line, relative to `path`. A rename or copy contributes its new path;
// with `kinds`, each line starts with "M ", "A " or "D ", and a rename also
// lists its old path as deleted.
static ns_thread_local char *os_git_changes_text;

// Append raw[start, end) minus the workspace prefix as one line, preceded by
// "K " when `kind` is set. Paths outside the prefix or holding a line break
// are skipped; false means the buffer is full.
static ns_bool os_git_changes_line(char *out, size_t *used, size_t cap, const char *raw, size_t start, size_t end,
                                   const char *prefix, size_t prefix_len, char kind) {
    if (end <= start) return true;
    if (prefix_len) {
        if (end - start < prefix_len || memcmp(raw + start, prefix, prefix_len) != 0) return true;
        start += prefix_len;
    }
    if (end <= start) return true;
    for (size_t k = start; k < end; k++) if (raw[k] == '\n' || raw[k] == '\r') return true;
    size_t n = end - start;
    size_t head = kind ? 2 : 0;
    if (*used + head + n + 1 > cap) return false;
    if (kind) {
        out[(*used)++] = kind;
        out[(*used)++] = ' ';
    }
    memcpy(out + *used, raw + start, n);
    for (size_t k = *used; k < *used + n; k++) if (out[k] == '\\') out[k] = '/';
    *used += n;
    out[(*used)++] = '\n';
    return true;
}

static const char *os_git_changes_list(const char *path, ns_bool kinds) {
    free(os_git_changes_text);
    os_git_changes_text = os_git_keep(1, NULL);
    if (!path || !path[0]) { os_git_last_status = -1; return ""; }
    int status = 0;
    char *repo[] = {"git", "-C", (char *)path, "rev-parse", "--is-inside-work-tree", NULL};
    os_git_capture(repo, 64, &status);
    if (status != 0) return "";
    // Porcelain paths are relative to the repository root, not to `path`.
    char *prefix_args[] = {"git", "-C", (char *)path, "rev-parse", "--show-prefix", NULL};
    const char *prefix_raw = os_git_capture(prefix_args, OS_MAX_PATH - 1, &status);
    if (status != 0 || !prefix_raw) return "";
    char prefix[OS_MAX_PATH];
    size_t prefix_len = os_git_output_len;
    if (prefix_len >= sizeof(prefix)) { os_git_last_status = -1; return ""; }
    memcpy(prefix, prefix_raw, prefix_len);
    prefix[prefix_len] = 0;
    while (prefix_len && (prefix[prefix_len - 1] == '\n' || prefix[prefix_len - 1] == '\r')) prefix[--prefix_len] = 0;
    char *args[] = {"git", "-C", (char *)path, "--no-pager", "status", "--porcelain=v1", "-z",
                    "--untracked-files=all", NULL};
    const char *raw = os_git_capture(args, 1048576, &status);
    if (status != 0 || !raw) return "";
    size_t len = os_git_output_len;
    // A rename listed with kinds takes one byte more than its raw record.
    size_t cap = len * 2 + 1;
    char *out = (char *)malloc(cap);
    if (!out) { os_git_last_status = -1; return ""; }
    size_t used = 0;
    size_t i = 0;
    ns_bool room = true;
    while (room && i + 3 <= len) {
        char x = raw[i];
        char y = raw[i + 1];
        if (raw[i + 2] != ' ') break;
        i += 3;
        // -z renames are "to\\0from\\0": the first name is the current path.
        size_t start = i;
        while (i < len && raw[i] != '\0') i++;
        size_t end = i;
        if (i < len) i++;
        size_t from_start = i;
        size_t from_end = i;
        ns_bool moved = x == 'R' || x == 'C' || y == 'R' || y == 'C';
        if (moved) {
            while (i < len && raw[i] != '\0') i++;
            from_end = i;
            if (i < len) i++;
        }
        char kind = 0;
        if (kinds) {
            if (x == '?' || moved || (x == 'A' && y != 'D')) kind = 'A';
            else if (x == 'D' || y == 'D') kind = 'D';
            else kind = 'M';
        }
        room = os_git_changes_line(out, &used, cap - 1, raw, start, end, prefix, prefix_len, kind);
        // A copy keeps its source; a rename removes it.
        if (room && kinds && (x == 'R' || y == 'R'))
            room = os_git_changes_line(out, &used, cap - 1, raw, from_start, from_end, prefix, prefix_len, 'D');
    }
    out[used] = 0;
    os_git_changes_text = os_git_keep(1, out);
    os_git_last_status = 0;
    return out;
}

const char *os_git_changes(const char *path) { return os_git_changes_list(path, false); }

const char *os_git_change_kinds(const char *path) { return os_git_changes_list(path, true); }

static ns_bool os_git_path(const char *path, char parent[OS_MAX_PATH], const char **name) {
    if (!path || !path[0] || strlen(path) >= OS_MAX_PATH) return false;
    const char *slash = strrchr(path, '/');
#ifdef NS_WIN
    const char *backslash = strrchr(path, '\\');
    if (backslash && (!slash || backslash > slash)) slash = backslash;
#endif
    if (!slash) { strcpy(parent, "."); *name = path; return true; }
    size_t n = (size_t)(slash - path);
    if (n == 0) n = 1;
#ifdef NS_WIN
    else if (n == 2 && slash[-1] == ':') n = 3;
#endif
    memcpy(parent, path, n); parent[n] = 0;
    *name = slash + 1;
    return (*name)[0] != 0;
}

const char *os_git_revision(const char *path) {
    char parent[OS_MAX_PATH]; const char *name; int status;
    if (!os_git_path(path, parent, &name)) return "";
    char *repo[] = {"git", "-C", parent, "rev-parse", "--is-inside-work-tree", NULL};
    os_git_capture(repo, 128, &status);
    if (status != 0) return "";
    char *head[] = {"git", "-C", parent, "rev-parse", "--verify", "HEAD", NULL};
    const char *result = os_git_capture(head, 128, &status);
    if (status != 0) return "unborn";
    size_t len = strlen(result);
    while (len && (os_git_output[len - 1] == '\n' || os_git_output[len - 1] == '\r')) os_git_output[--len] = 0;
    return os_git_output;
}

const char *os_git_base(const char *path, i32 max_bytes) {
    char parent[OS_MAX_PATH], object[OS_MAX_PATH]; const char *name; int status;
    if (!os_git_path(path, parent, &name)) return "";
    char *prefix[] = {"git", "-C", parent, "rev-parse", "--show-prefix", NULL};
    const char *result = os_git_capture(prefix, OS_MAX_PATH - 1, &status);
    if (status != 0) return "";
    size_t len = strcspn(result, "\r\n");
    if (len + strlen(name) + 6 >= sizeof(object)) return "";
    memcpy(object, "HEAD:", 5); memcpy(object + 5, result, len);
    strcpy(object + 5 + len, name);
    char *show[] = {"git", "-C", parent, "--no-pager", "show", object, NULL};
    result = os_git_capture(show, max_bytes, &status);
    return status == 0 ? result : "";
}

static ns_bool os_git_temp(char path[OS_MAX_PATH], const char *text) {
#ifdef NS_WIN
    wchar_t dir[MAX_PATH];
    wchar_t wfile[MAX_PATH];
    DWORD dlen = GetTempPathW(MAX_PATH, dir);
    if (dlen == 0 || dlen >= MAX_PATH) return false;
    if (GetTempFileNameW(dir, L"nsd", 0, wfile) == 0) return false;
    if (!os_win_wide_to_utf8(wfile, path, OS_MAX_PATH)) {
        DeleteFileW(wfile);
        return false;
    }
    FILE *fp = _wfopen(wfile, L"wb");
    if (!fp) { DeleteFileW(wfile); return false; }
    size_t len = strlen(text);
    ns_bool ok = (len == 0) || (fwrite(text, 1, len, fp) == len);
    if (fclose(fp) != 0) ok = false;
    if (!ok) { DeleteFileW(wfile); return false; }
    return true;
#else
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !tmp[0]) tmp = "/tmp";
    if (snprintf(path, OS_MAX_PATH, "%s/ns-lens-diff-XXXXXX", tmp) >= OS_MAX_PATH) return false;
    int fd = mkstemp(path);
    if (fd < 0) return false;
    size_t len = strlen(text), used = 0;
    while (used < len) {
        ssize_t n = write(fd, text + used, len - used);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { close(fd); unlink(path); return false; }
        used += (size_t)n;
    }
    if (close(fd) != 0) { unlink(path); return false; }
    return true;
#endif
}

static void os_git_unlink(const char *path) {
#ifdef NS_WIN
    wchar_t wpath[OS_MAX_PATH];
    if (os_win_utf8_to_wide(path, wpath, OS_MAX_PATH)) DeleteFileW(wpath);
    else _unlink(path);
#else
    unlink(path);
#endif
}

const char *os_git_diff_text(const char *before, const char *after, i32 max_bytes) {
    if (!before || !after) return "";
    if (strcmp(before, after) == 0) { os_git_last_status = 0; return ""; }
    char a[OS_MAX_PATH], b[OS_MAX_PATH]; int status;
    if (!os_git_temp(a, before)) return "";
    if (!os_git_temp(b, after)) { os_git_unlink(a); return ""; }
    char *args[] = {"git", "--no-pager", "diff", "--no-index", "--no-ext-diff", "--no-textconv",
                    "--no-color", "--unified=0", "--", a, b, NULL};
    const char *result = os_git_capture(args, max_bytes, &status);
    os_git_unlink(a); os_git_unlink(b);
    return status == 0 || status == 1 ? result : "";
}

// Progress is process-wide so the thread that draws can read it while a
// worker thread waits on Git.
#ifdef NS_WIN
static volatile LONG os_git_progress_value = -1;
i32 os_git_progress(void) { return (i32)InterlockedCompareExchange(&os_git_progress_value, 0, 0); }
static void os_git_progress_set(i32 v) { InterlockedExchange(&os_git_progress_value, (LONG)v); }
#else
static i32 os_git_progress_value = -1;
i32 os_git_progress(void) { return __atomic_load_n(&os_git_progress_value, __ATOMIC_RELAXED); }
static void os_git_progress_set(i32 v) { __atomic_store_n(&os_git_progress_value, v, __ATOMIC_RELAXED); }
#endif

#define OS_GIT_RUN_KEEP 65536
// Enough for a commit that names each of its paths.
#define OS_GIT_RUN_ARGS 8192
static ns_thread_local char *os_git_run_text;

#ifndef NS_WIN
// The environment plus GIT_TERMINAL_PROMPT=0, so a missing credential fails
// instead of waiting on a prompt nobody can see.
static char **os_git_run_env(void) {
    size_t count = 0;
    while (environ[count]) count++;
    char **env = malloc((count + 2) * sizeof(char *));
    if (!env) return NULL;
    size_t used = 0;
    for (size_t i = 0; i < count; i++) {
        if (strncmp(environ[i], "GIT_TERMINAL_PROMPT=", 20) != 0) env[used++] = environ[i];
    }
    env[used++] = "GIT_TERMINAL_PROMPT=0";
    env[used] = NULL;
    return env;
}
#endif

// Track the last "NN%" in Git's progress output across read boundaries.
static void os_git_run_scan(const char *data, size_t n, i32 *number, i32 *digits) {
    for (size_t i = 0; i < n; i++) {
        char c = data[i];
        if (c >= '0' && c <= '9') {
            if (*digits < 3) *number = *number * 10 + (c - '0');
            (*digits)++;
        } else {
            if (c == '%' && *digits >= 1 && *digits <= 3 && *number <= 100)
                os_git_progress_set(*number);
            *number = 0;
            *digits = 0;
        }
    }
}

const char *os_git_run(const char *folder, const char *args) {
    free(os_git_run_text);
    os_git_run_text = os_git_keep(2, NULL);
    os_git_last_status = -1;
    os_git_progress_set(-1);
    if (!folder || !folder[0] || !args) return "";
#ifdef NS_WIN
    char *list = _strdup(args);
#else
    char *list = strdup(args);
#endif
    if (!list) return "";
    char **argv = (char **)malloc((OS_GIT_RUN_ARGS + 4) * sizeof(char *));
    if (!argv) { free(list); return ""; }
    int argc = 0;
    argv[argc++] = "git";
    argv[argc++] = "-C";
    argv[argc++] = (char *)folder;
    for (char *p = list; *p;) {
        char *end = strchr(p, '\n');
        if (end) *end = 0;
        if (*p) {
            if (argc >= OS_GIT_RUN_ARGS + 3) { free(argv); free(list); return ""; }
            argv[argc++] = p;
        }
        if (!end) break;
        p = end + 1;
    }
    argv[argc] = NULL;
#ifdef NS_WIN
    HANDLE pipe_r = NULL;
    PROCESS_INFORMATION pi;
    ns_bool ok = os_git_win_spawn(argv, true, true, &pipe_r, &pi);
    free(argv);
    free(list);
    if (!ok) return "";
    // Keep only the tail: the last lines carry Git's result or error.
    char *text = (char *)malloc(OS_GIT_RUN_KEEP * 2 + 1);
    size_t used = 0;
    i32 number = 0, digits = 0;
    char chunk[8192];
    for (;;) {
        DWORD n = 0;
        if (!ReadFile(pipe_r, chunk, sizeof(chunk), &n, NULL) || n == 0) break;
        os_git_run_scan(chunk, (size_t)n, &number, &digits);
        if (!text) continue;
        if (used + (size_t)n > OS_GIT_RUN_KEEP * 2) {
            memmove(text, text + used - OS_GIT_RUN_KEEP, OS_GIT_RUN_KEEP);
            used = OS_GIT_RUN_KEEP;
        }
        memcpy(text + used, chunk, (size_t)n);
        used += (size_t)n;
    }
    CloseHandle(pipe_r);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = (DWORD)-1;
    int status = GetExitCodeProcess(pi.hProcess, &code) ? (int)code : -1;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (!text) return "";
    text[used] = 0;
    os_git_run_text = os_git_keep(2, text);
    os_git_last_status = status;
    return os_git_run_text;
#else
    char **env = os_git_run_env();
    int pipes[2];
    if (!env || pipe(pipes) != 0) { free(env); free(argv); free(list); return ""; }
    fcntl(pipes[0], F_SETFD, FD_CLOEXEC);
    fcntl(pipes[1], F_SETFD, FD_CLOEXEC);
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, pipes[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, pipes[1], STDERR_FILENO);
    posix_spawn_file_actions_addclose(&actions, pipes[0]);
    posix_spawn_file_actions_addclose(&actions, pipes[1]);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
#ifdef POSIX_SPAWN_SETSID
    // A new session has no controlling terminal, so ssh cannot prompt on the
    // terminal that launched this app and stall the job.
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID);
#endif
    pid_t pid;
    int error = posix_spawnp(&pid, "git", &actions, &attr, argv, env);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    close(pipes[1]);
    free(env);
    free(argv);
    free(list);
    if (error) { close(pipes[0]); return ""; }
    // Keep only the tail: the last lines carry Git's result or error.
    char *text = malloc(OS_GIT_RUN_KEEP * 2 + 1);
    size_t used = 0;
    i32 number = 0, digits = 0;
    char chunk[8192];
    for (;;) {
        ssize_t n = read(pipes[0], chunk, sizeof(chunk));
        if (n == 0) break;
        if (n < 0) { if (errno == EINTR) continue; break; }
        os_git_run_scan(chunk, (size_t)n, &number, &digits);
        if (!text) continue;
        if (used + (size_t)n > OS_GIT_RUN_KEEP * 2) {
            memmove(text, text + used - OS_GIT_RUN_KEEP, OS_GIT_RUN_KEEP);
            used = OS_GIT_RUN_KEEP;
        }
        memcpy(text + used, chunk, (size_t)n);
        used += (size_t)n;
    }
    close(pipes[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) { if (errno != EINTR) { status = -1; break; } }
    if (!text) return "";
    text[used] = 0;
    os_git_run_text = os_git_keep(2, text);
    os_git_last_status = status >= 0 && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return os_git_run_text;
#endif
}
#elif !defined(NS_GIT_EMBEDDED)
i32 os_git_status(void) { return -1; }
i32 os_git_progress(void) { return -1; }
const char *os_git_run(const char *folder, const char *args) { ns_unused(folder); ns_unused(args); return ""; }
const char *os_git_revision(const char *path) { ns_unused(path); return ""; }
const char *os_git_base(const char *path, i32 max_bytes) { ns_unused(path); ns_unused(max_bytes); return ""; }
const char *os_git_diff_text(const char *before, const char *after, i32 max_bytes) {
    ns_unused(before); ns_unused(after); ns_unused(max_bytes); return "";
}
const char *os_git_changes(const char *path) { ns_unused(path); return ""; }
const char *os_git_change_kinds(const char *path) { ns_unused(path); return ""; }
#endif

#ifndef NS_GIT_EMBEDDED
ns_bool os_git_embedded(void) { return false; }
ns_bool os_git_identity_import(const char *key, const char *passphrase) { ns_unused(key); ns_unused(passphrase); return false; }
ns_bool os_git_identity_delete(void) { return false; }
ns_bool os_git_identity_exists(void) { return false; }
ns_bool os_git_identity_generate(const char *comment) { ns_unused(comment); return false; }
const char *os_git_identity_public(void) { return ""; }
i32 os_ssh_open(const char *host, i32 port, const char *user, const char *folder, i32 cols, i32 rows) {
    ns_unused(host); ns_unused(port); ns_unused(user); ns_unused(folder); ns_unused(cols); ns_unused(rows); return 0;
}
i32 os_ssh_state(i32 handle) { ns_unused(handle); return -1; }
const char *os_ssh_error(i32 handle) { ns_unused(handle); return "SSH terminals are not available in this build"; }
const char *os_ssh_read(i32 handle, i32 capacity) { ns_unused(handle); ns_unused(capacity); return ""; }
i32 os_ssh_write(i32 handle, const char *data) { ns_unused(handle); ns_unused(data); return -1; }
i32 os_ssh_resize(i32 handle, i32 cols, i32 rows) { ns_unused(handle); ns_unused(cols); ns_unused(rows); return 0; }
void os_ssh_close(i32 handle) { ns_unused(handle); }
#endif
#if !(defined(__APPLE__) && TARGET_OS_IOS)
i32 os_dialog_file_begin(const char *title, i32 kind) { ns_unused(title); ns_unused(kind); return 0; }
i32 os_dialog_prompt_begin(const char *title, const char *fields, i32 secret_mask) { ns_unused(title); ns_unused(fields); ns_unused(secret_mask); return 0; }
void os_dialog_clear(void) {}
void os_keep_awake(ns_bool enabled) { ns_unused(enabled); }
i32 os_dialog_poll(void) { return -1; }
const char *os_dialog_value(i32 index) { ns_unused(index); return ""; }
#endif
