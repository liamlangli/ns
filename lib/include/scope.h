#pragma once

#include "ns_type.h"
#include "view.h"

#define SCOPE_MAX_TABS 32

enum {
    SCOPE_STATE_IDLE = 0,
    SCOPE_STATE_RUNNING = 1,
    SCOPE_STATE_EXITED = 2,
    SCOPE_STATE_FAULT = 3,
};

enum {
    SCOPE_KIND_NONE = 0,
    SCOPE_KIND_NSC = 1,
    SCOPE_KIND_SCRIPT = 2,
    SCOPE_KIND_MOD = 3,
};

void scope_host_attach(view *v, f64 top_inset);
void scope_host_set_chrome(f64 top_inset, f64 bottom_inset,
                           ns_bool guest_has_keyboard, ns_bool guest_has_pointer);
void scope_host_set_default_font(const char *nsfont_path);

ns_bool scope_is_nsc_file(const char *path);
ns_bool scope_compile_source_to_nsc(const char *source, const char *filename,
                                    const char *out_nsc_path);
const char *scope_compile_error(void);

i32 scope_tab_create(void);
void scope_tab_destroy(i32 tab_id);
u32 scope_tab_set_surface(i32 tab_id, i32 width, i32 height);
u32 scope_tab_texture(i32 tab_id);
void scope_tab_set_input(i32 tab_id, ns_bool hovered, ns_bool focused,
                         f64 mouse_x, f64 mouse_y,
                         ns_bool pressed, ns_bool down, ns_bool released,
                         ns_bool right_pressed, ns_bool right_down, ns_bool right_released,
                         f64 scroll_x, f64 scroll_y);
ns_bool scope_tab_load_nsc(i32 tab_id, const char *nsc_path, const char *work_dir, i32 entry_kind);
ns_bool scope_tab_frame(i32 tab_id, f64 now_seconds);
void scope_tab_unload(i32 tab_id);

i32 scope_tab_state(i32 tab_id);
i32 scope_tab_entry_kind(i32 tab_id);
const char *scope_tab_title(i32 tab_id);
const char *scope_tab_error(i32 tab_id);
i64 scope_tab_exit_status(i32 tab_id);
ns_bool scope_tab_close_requested(i32 tab_id);
ns_bool scope_tab_has_view(i32 tab_id);
i64 scope_tab_frame_count(i32 tab_id);
f64 scope_tab_load_ms(i32 tab_id);
f64 scope_tab_frame_ms(i32 tab_id);

const char *scope_tab_console_text(i32 tab_id);
i32 scope_tab_console_generation(i32 tab_id);
void scope_tab_console_clear(i32 tab_id);

i64 scope_tab_mem_used(i32 tab_id);
i64 scope_tab_mem_committed(i32 tab_id);
i64 scope_tab_mem_reserved(i32 tab_id);

ns_bool scope_guest_load_nsc(const char *nsc_path, const char *work_dir, i32 entry_kind);
ns_bool scope_guest_frame(f64 now_seconds);
void scope_guest_unload(void);

i32 scope_guest_state(void);
i32 scope_guest_entry_kind(void);
const char *scope_guest_title(void);
const char *scope_guest_error(void);
i64 scope_guest_exit_status(void);
ns_bool scope_guest_close_requested(void);
ns_bool scope_guest_has_view(void);
i64 scope_guest_frame_count(void);
f64 scope_guest_load_ms(void);
f64 scope_guest_frame_ms(void);

const char *scope_console_text(void);
i32 scope_console_generation(void);
void scope_console_clear(void);

// Returns HTTP status (>0) on response, or negative on network/IO failure.
i32 scope_download_file(const char *url, const char *dest_path, i32 timeout_ms);
