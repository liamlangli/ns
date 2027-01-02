#pragma once

#include "ns_type.h"

typedef enum os_platform_kind {
    OS_PLATFORM_UNKNOWN = 0,
    OS_PLATFORM_MACOS = 1,
    OS_PLATFORM_IOS = 2,
    OS_PLATFORM_VISIONOS = 3,
    OS_PLATFORM_WINDOWS = 4,
    OS_PLATFORM_LINUX = 5,
} os_platform_kind;

typedef struct os_date {
    i32 year;
    i32 month;
    i32 day;
    i32 hour;
    i32 minute;
    i32 second;
    i32 millisecond;
    i32 microsecond;
    i32 nanosecond;
    i32 utc_offset_minutes;
} os_date;

typedef struct os_lock os_lock;
typedef struct os_semaphore os_semaphore;

i32 os_platform(void);
i32 os_cpu_count(void);
i32 os_process_id(void);
u64 os_process_memory(void);
u64 os_memory_total(void);
os_lock *os_lock_create(void);
i32 os_lock_acquire(os_lock *lock);
i32 os_lock_try_acquire(os_lock *lock);
i32 os_lock_release(os_lock *lock);
void os_lock_destroy(os_lock *lock);
os_semaphore *os_semaphore_create(i32 initial_count);
os_semaphore *os_semaphore_create_bounded(i32 initial_count, i32 max_count);
i32 os_semaphore_wait(os_semaphore *semaphore);
i32 os_semaphore_try_wait(os_semaphore *semaphore);
i32 os_semaphore_signal(os_semaphore *semaphore);
void os_semaphore_destroy(os_semaphore *semaphore);

f64 os_time(void);
u64 os_time_ms(void);
u64 os_time_us(void);
u64 os_time_ns(void);
os_date *os_date_now(void);
const char *os_time_string(void);
const char *os_date_string(void);
const char *os_locale_date_string(void);
const char *os_locale_date_time_string(void);
void os_vibrate(f64 intensity, f64 duration);
void os_impact_prepare(void);
void os_impact(void);
ns_bool os_motion_start(f64 hz);
void os_motion_stop(void);
ns_bool os_motion_attitude(f64 *values);
ns_bool os_file_text_metrics(const char *path, i64 *values);
const char *os_file_text_snapshot(const char *path, i64 *values);
i64 os_file_size(const char *path);
const char *os_file_hash(const char *path);
const char *os_text_hash(const char *text);
i32 os_git_status(void);
const char *os_git_revision(const char *path);
const char *os_git_base(const char *path, i32 max_bytes);
const char *os_git_diff_text(const char *before, const char *after, i32 max_bytes);
// Newline-separated paths relative to `path`. Empty with status 0 is clean.
const char *os_git_changes(const char *path);
// The same listing with each line led by "M ", "A " or "D ".
const char *os_git_change_kinds(const char *path);
const char *os_git_run(const char *folder, const char *args);
i32 os_git_progress(void);
const char *os_read_file(const char *path);
const char *os_read_file_part(const char *path, i64 offset, i64 size);
i32 os_write_file_atomic(const char *path, const char *text);
i64 os_read_file_bytes(const char *path, u8 *data, i32 capacity);
i64 os_read_file_bytes_at(const char *path, i64 offset, u8 *data, i32 capacity);
i32 os_file_matches(const char *path, const u8 *data, i32 size);
i32 os_write_file_bytes_atomic(const char *path, const u8 *data, i32 size);
const char *os_app_data_dir(const char *app_name);
const char *os_documents_dir(const char *app_name);
const char *os_dir_list(const char *path);
i32 os_dir_scan(const char *path);
i32 os_dir_scan_limit(const char *path, i32 limit);
void os_dir_scan_cancel(void);
i64 os_entry_size(i32 index);
const char *os_entry_name(i32 index);
const char *os_entry_path(i32 index);
i32 os_entry_depth(i32 index);
i32 os_entry_parent(i32 index);
i32 os_entry_is_dir(i32 index);
i32 os_watch_start(const char *path);
i32 os_watch_poll(void);
void os_watch_stop(void);
const char *os_open_file_dialog(const char *title);
const char *os_save_file_dialog(const char *title, const char *suggested_name);
const char *os_open_folder_dialog(const char *title);
i32 os_stdin_byte(void);
const char *os_cwd(void);
const char *os_env(const char *name);
i32 os_setenv(const char *name, const char *value);
const char *os_executable_path(void);
i32 os_native_args(void);
i32 os_executable(const char *path);
i32 os_stdout_tty(void);
i32 os_make_dirs(const char *path);
// Rename or move a file or directory without replacing an existing target.
// Returns 1 on success, 0 on failure.
i32 os_rename_path(const char *from_path, const char *to_path);
i32 os_path_kind(const char *path);
i32 os_same_file(const char *a, const char *b);
i32 os_copy_file(const char *from_path, const char *to_path);
i32 os_remove_path(const char *path);
i32 os_remove_tree(const char *path);
i32 os_symlink(const char *target, const char *path);
const char *os_readlink(const char *path);
i32 os_chmod(const char *path, i32 mode);
i32 os_chdir(const char *path);
i32 os_run(const char *argv, const char *cwd, i32 timeout_ms);
i32 os_run_redirect(const char *argv, const char *cwd, const char *input, const char *output, const char *error, i32 timeout_ms);
const char *os_run_output(void);
i32 os_run_foreground(const char *exe, const u8 *args, i32 size);
i32 os_exec_foreground(const char *exe, const u8 *args, i32 size);
i32 os_launch_ns_project(const char *folder, const char *entry);

// Interactive shell over a pseudo-terminal, rooted at `folder`.
// os_pty_open starts the user's $SHELL as a login shell and returns a handle
// above zero, or 0 when no terminal can be created on this platform.
// os_pty_read returns up to `capacity` bytes of output as a string (empty when
// none arrived), and os_pty_write sends input. Both are non-blocking.
// os_pty_running reports 1 while the shell runs and 0 after it exits.
// os_pty_resize changes the reported rows/columns; os_pty_close ends the shell.
i32 os_pty_open(const char *folder, i32 cols, i32 rows);
const char *os_pty_read(i32 handle, i32 capacity);
i32 os_pty_write(i32 handle, const char *data);
i32 os_pty_resize(i32 handle, i32 cols, i32 rows);
i32 os_pty_running(i32 handle);
void os_pty_close(i32 handle);

// Start a debug child, logging stdout/stderr to <session>/output.log.
// Returns a pid, or 0 on failure/unsupported hosts (Windows/iOS).
i32 os_launch_ns_debug(const char *exe, const char *folder, const char *entry, const char *session);
// Background child with os_run argument syntax and a combined output log.
i32 os_spawn(const char *argv, const char *folder, const char *output);
i32 os_spawn_input(const char *argv, const char *folder, const char *input, const char *output);
// Reap a child if finished. -1 running, -2 unknown, otherwise exit status.
i32 os_process_exit(i32 pid);
// Poll without retaining the exit status.
i32 os_process_alive(i32 pid);
// Ask that child to terminate. Returns 1 when the request was delivered.
i32 os_process_stop(i32 pid);
// Start another instance of this program with `arg` as its NS_ARG0.
// Returns 1 when it was started, 0 when this platform cannot.
i32 os_launch_self(const char *arg);

i32 os_open_path(const char *path);
i32 os_copy_file_url(const char *path);
i32 os_trash_path(const char *path);

i32 os_share_file(const char *path);
// Schedule a copy of a local image into the iOS photo library. Returns 1 when
// queued, 0 when the path is invalid or the host has no Photos write API.
i32 os_save_to_photos(const char *path);

ns_bool os_git_embedded(void);
ns_bool os_git_identity_import(const char *key, const char *passphrase);
ns_bool os_git_identity_delete(void);
ns_bool os_git_identity_exists(void);
ns_bool os_git_identity_generate(const char *comment);
const char *os_git_identity_public(void);
i32 os_dialog_file_begin(const char *title, i32 kind);
i32 os_dialog_prompt_begin(const char *title, const char *fields, i32 secret_mask);
i32 os_dialog_poll(void);
const char *os_dialog_value(i32 index);

void os_dialog_clear(void);
void os_keep_awake(ns_bool enabled);
ns_bool os_is_dark_mode(void);
const char *os_device_name(void);

i32 os_ssh_open(const char *host, i32 port, const char *user, const char *folder, i32 cols, i32 rows);
i32 os_ssh_state(i32 handle);
const char *os_ssh_error(i32 handle);
const char *os_ssh_read(i32 handle, i32 capacity);
i32 os_ssh_write(i32 handle, const char *data);
i32 os_ssh_resize(i32 handle, i32 cols, i32 rows);
void os_ssh_close(i32 handle);
