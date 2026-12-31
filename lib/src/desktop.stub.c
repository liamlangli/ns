#include "desktop.h"
ns_bool desktop_supported(void) { return false; }
ns_bool desktop_permission(void) { return false; }
ns_bool desktop_request_permission(void) { return false; }
ns_bool desktop_accessibility(ns_bool request) { (void)request; return false; }
void desktop_refresh(void) {}
i32 desktop_status(void) { return -1; }
i32 desktop_generation(void) { return 0; }
i32 desktop_window_count(void) { return 0; }
desktop_window *desktop_window_at(i32 index) { (void)index; static desktop_window empty; return &empty; }
const char *desktop_window_title(i32 index) { (void)index; return ""; }
const char *desktop_window_key(i32 index) { (void)index; return ""; }
const char *desktop_window_path(i32 index) { (void)index; return ""; }
u64 desktop_capture_open(u64 window, i32 width, i32 fps) { (void)window; (void)width; (void)fps; return 0; }
i32 desktop_capture_status(u64 handle) { (void)handle; return -1; }
u32 desktop_capture_texture(u64 handle) { (void)handle; return 0; }
void desktop_capture_pause(u64 handle, ns_bool paused) { (void)handle; (void)paused; }
void desktop_capture_close(u64 handle) { (void)handle; }
ns_bool desktop_window_raise(u64 window, i32 pid) { (void)window; (void)pid; return false; }
ns_bool desktop_window_activate(u64 window, i32 pid) { (void)window; (void)pid; return false; }
ns_bool desktop_window_close(u64 window, i32 pid) { (void)window; (void)pid; return false; }
i32 desktop_apps_refresh(void) { return 0; }
const char *desktop_app_name(i32 index) { (void)index; return ""; }
const char *desktop_app_path(i32 index) { (void)index; return ""; }
ns_bool desktop_app_launch(const char *path) { (void)path; return false; }
u32 desktop_app_icon(const char *path, i32 size) { (void)path; (void)size; return 0; }
const char *desktop_pick_application(void) { return ""; }
ns_bool desktop_shortcuts_start(view *v) { (void)v; return false; }
void desktop_shortcuts_stop(void) {}
i32 desktop_take_action(void) { return 0; }
void desktop_overlay_visible(view *v, ns_bool visible) { (void)v; (void)visible; }
void desktop_overlay_fullscreen(view *v, ns_bool fullscreen) { view_set_fullscreen(v, fullscreen); }
void desktop_overlay_displays(view *v, ns_bool enabled) { (void)v; (void)enabled; }
i32 desktop_overlay_display_count(void) { return 0; }
u64 desktop_overlay_display_id(i32 slot) { (void)slot; return 0; }
desktop_viewport *desktop_overlay_viewport(i32 slot) { (void)slot; static desktop_viewport empty; return &empty; }
f32 desktop_overlay_canvas_scale(i32 slot) { (void)slot; return 1.0f; }
void desktop_overlay_begin_display(i32 slot) { (void)slot; }
void desktop_overlay_present_display(i32 slot) { (void)slot; }
ns_bool desktop_overlay_display_visible(view *v) { (void)v; return true; }
ns_bool desktop_overlay_set_display(view *v, u64 window, ns_bool visible) {
    (void)window;
    desktop_overlay_visible(v, visible);
    return visible;
}
void desktop_overlay_alpha(view *v, u64 window, f32 alpha) { (void)v; (void)window; (void)alpha; }
void desktop_overlay_transparent(view *v, ns_bool enabled) { (void)v; (void)enabled; }
void desktop_overlay_passthrough(view *v, ns_bool passthrough) { (void)v; (void)passthrough; }
f64 desktop_pointer_x(view *v) { return v ? v->mouse_x : 0.0; }
f64 desktop_pointer_y(view *v) { return v ? v->mouse_y : 0.0; }
void desktop_window_close_intercept(view *v, ns_bool enabled) { (void)v; (void)enabled; }
ns_bool desktop_take_close_request(void) { return false; }
void desktop_status_menu(const char *title, const char *items) { (void)title; (void)items; }
i32 desktop_take_status_menu(void) { return -1; }
ns_bool desktop_reduce_motion(void) { return false; }
const char *desktop_last_error(void) { return "Desktop capture requires macOS 13 or later"; }
