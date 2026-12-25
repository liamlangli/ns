#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "scope.h"
#include "gpu.h"
#include "ns_ast.h"
#include "ns_cpu.h"
#include "ns_dl.h"
#include "ns_native_rt.h"
#include "ns_ssa.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#if defined(_WIN32)
#include <direct.h>
#include <windows.h>
#define scope_chdir _chdir
#define scope_getcwd _getcwd
#else
#include <dlfcn.h>
#include <pthread.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define scope_chdir chdir
#define scope_getcwd getcwd
#endif

#define SCOPE_PATH_MAX 4096
#define SCOPE_CONSOLE_CAP 131072
#define SCOPE_ERR_CAP 4096
#define SCOPE_TITLE_CAP 256
#define SCOPE_TRACK_MAX 1024
#define SCOPE_LIB_CACHE_MAX 64
#define SCOPE_TAB_HEAP_BYTES ((size_t)256 * 1024 * 1024)

typedef struct ui_renderer ui_renderer;
typedef struct ui_color_rgba ui_color_rgba;
extern ui_renderer *ui_renderer_create(view *v);
extern void ui_renderer_destroy(ui_renderer *r);
extern void ui_resize(ui_renderer *r);
extern ns_bool ui_load_font(ui_renderer *r, const char *json_path, const char *image_path);
extern void ui_flush(ui_renderer *r, ui_color_rgba *clear);
extern void ui_flush_overlay(ui_renderer *r, ui_color_rgba *clear);
extern void ui_set_safe_area_enabled(ui_renderer *r, ns_bool enabled);
extern void ui_set_safe_area_insets(ui_renderer *r, f64 top, f64 right, f64 bottom, f64 left);
extern void ui_reset_safe_area_insets(ui_renderer *r);

static const char scope_module_anchor = 0;

/* ── timing ───────────────────────────────────────────────────────────────── */
static f64 scope_now_ms(void) {
#if defined(_WIN32)
    LARGE_INTEGER freq, count;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&count);
    return freq.QuadPart > 0 ? ((f64)count.QuadPart * 1000.0) / (f64)freq.QuadPart : 0.0;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (f64)ts.tv_sec * 1000.0 + (f64)ts.tv_nsec / 1000000.0;
#endif
}

/* ── locks ────────────────────────────────────────────────────────────────── */
#if defined(_WIN32)
static CRITICAL_SECTION g_compile_cs;
static INIT_ONCE g_compile_cs_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK scope_init_compile_cs(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    ns_unused(once); ns_unused(param); ns_unused(ctx);
    InitializeCriticalSection(&g_compile_cs);
    return TRUE;
}
static void scope_compile_lock(void) {
    InitOnceExecuteOnce(&g_compile_cs_once, scope_init_compile_cs, NULL, NULL);
    EnterCriticalSection(&g_compile_cs);
}
static void scope_compile_unlock(void) {
    LeaveCriticalSection(&g_compile_cs);
}
#else
static pthread_mutex_t g_compile_mutex = PTHREAD_MUTEX_INITIALIZER;
static void scope_compile_lock(void) { pthread_mutex_lock(&g_compile_mutex); }
static void scope_compile_unlock(void) { pthread_mutex_unlock(&g_compile_mutex); }
#endif

/* ── SDK path discovery ───────────────────────────────────────────────────── */
static ns_bool g_paths_ready = false;
static char g_lib_dir[SCOPE_PATH_MAX];
static char g_lib_fallback_dir[SCOPE_PATH_MAX];
static char g_ref_dir[SCOPE_PATH_MAX];

static ns_bool scope_file_exists(const char *path) {
    if (!path || !path[0]) return false;
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    fclose(f);
    return true;
}

static ns_bool scope_dir_has_file(const char *dir, const char *name) {
    if (!dir || !dir[0] || !name || !name[0]) return false;
    char buf[SCOPE_PATH_MAX];
    i32 n = snprintf(buf, sizeof(buf), "%s/%s", dir, name);
    return n > 0 && n < (i32)sizeof(buf) && scope_file_exists(buf);
}

static ns_bool scope_module_dir(char out[SCOPE_PATH_MAX]) {
#if defined(_WIN32)
    HMODULE mod = NULL;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            &scope_module_anchor, &mod)) return false;
    DWORD len = GetModuleFileNameA(mod, out, SCOPE_PATH_MAX);
    if (len == 0 || len >= SCOPE_PATH_MAX) return false;
#else
    Dl_info info = {0};
    if (dladdr(&scope_module_anchor, &info) == 0 || !info.dli_fname) return false;
    i32 len = snprintf(out, SCOPE_PATH_MAX, "%s", info.dli_fname);
    if (len <= 0 || len >= SCOPE_PATH_MAX) return false;
#endif
    char *slash = strrchr(out, '/');
#if defined(_WIN32)
    char *bs = strrchr(out, '\\');
    if (!slash || (bs && bs > slash)) slash = bs;
#endif
    if (!slash) return false;
    *slash = '\0';
    return true;
}

static void scope_init_paths(void) {
    if (g_paths_ready) return;
    g_paths_ready = true;
    g_lib_dir[0] = '\0';
    g_lib_fallback_dir[0] = '\0';
    g_ref_dir[0] = '\0';

    char mod_dir[SCOPE_PATH_MAX] = {0};
    if (scope_module_dir(mod_dir)) {
        snprintf(g_lib_dir, sizeof(g_lib_dir), "%s", mod_dir);
    }

    const char *home = getenv("HOME");
#if defined(_WIN32)
    if (!home || !home[0]) home = getenv("USERPROFILE");
#endif
    if (home && home[0]) {
        snprintf(g_lib_fallback_dir, sizeof(g_lib_fallback_dir), "%s/.ns/lib", home);
    }

    const char *env_ref = getenv("NS_REF_PATH");
    if (env_ref && scope_dir_has_file(env_ref, "std.ns")) {
        snprintf(g_ref_dir, sizeof(g_ref_dir), "%s", env_ref);
        return;
    }

    if (mod_dir[0]) {
        const char *rels[] = {".", "../lib", "../ref", "../share/ns-runtime/ref", "ref", "lib"};
        char cand[SCOPE_PATH_MAX];
        for (size_t i = 0; i < sizeof(rels) / sizeof(rels[0]); ++i) {
            i32 n = snprintf(cand, sizeof(cand), "%s/%s", mod_dir, rels[i]);
            if (n > 0 && n < (i32)sizeof(cand) && scope_dir_has_file(cand, "std.ns")) {
                snprintf(g_ref_dir, sizeof(g_ref_dir), "%s", cand);
                return;
            }
        }
    }

    if (home && home[0]) {
        char cand[SCOPE_PATH_MAX];
        i32 n = snprintf(cand, sizeof(cand), "%s/.ns/ref", home);
        if (n > 0 && n < (i32)sizeof(cand) && scope_dir_has_file(cand, "std.ns")) {
            snprintf(g_ref_dir, sizeof(g_ref_dir), "%s", cand);
            return;
        }
        n = snprintf(cand, sizeof(cand), "%s/ns/lib", home);
        if (n > 0 && n < (i32)sizeof(cand) && scope_dir_has_file(cand, "std.ns")) {
            snprintf(g_ref_dir, sizeof(g_ref_dir), "%s", cand);
            return;
        }
    }

    if (scope_dir_has_file("lib", "std.ns")) {
        snprintf(g_ref_dir, sizeof(g_ref_dir), "lib");
    }
}

/* ── console capture (per-tab) ────────────────────────────────────────────── */
typedef struct scope_tab scope_tab;
static void scope_tab_console_append(const char *data, i32 len, void *user);

/* ── in-process compiler ──────────────────────────────────────────────────── */
static char g_compile_err[SCOPE_ERR_CAP];

static void scope_error_handler(ns_return_state s, ns_return e) {
    ns_str state = ns_return_state_str(s);
    if (g_compile_err[0] != '\0') return;
    if (e.loc.f.len > 0 && e.loc.f.data) {
        snprintf(g_compile_err, sizeof(g_compile_err), "%.*s: %.*s (%.*s:%d:%d)",
                 state.len, state.data,
                 e.msg.len, e.msg.data,
                 e.loc.f.len, e.loc.f.data, e.loc.l, e.loc.o);
    } else {
        snprintf(g_compile_err, sizeof(g_compile_err), "%.*s: %.*s",
                 state.len, state.data,
                 e.msg.len, e.msg.data);
    }
}

ns_bool scope_is_nsc_file(const char *path) {
    if (!path || !path[0]) return false;
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    u8 header[16];
    size_t n = fread(header, 1, sizeof(header), f);
    fclose(f);
    return n >= 8 && ns_cpu_image_is(header, n);
}

const char *scope_compile_error(void) {
    return g_compile_err;
}

ns_bool scope_compile_source_to_nsc(const char *source, const char *filename,
                                    const char *out_nsc_path) {
    if (!source || !filename) {
        snprintf(g_compile_err, sizeof(g_compile_err), "empty source or filename");
        return false;
    }
    scope_compile_lock();
    scope_init_paths();
    g_compile_err[0] = '\0';

    ns_return_set_recover(true);
    ns_return_set_error_handler(scope_error_handler);

    ns_ast_ctx *ctx = calloc(1, sizeof(ns_ast_ctx));
    if (!ctx) {
        snprintf(g_compile_err, sizeof(g_compile_err), "out of memory allocating AST context");
        ns_return_set_error_handler(ns_null);
        ns_return_set_recover(false);
        scope_compile_unlock();
        return false;
    }

    ns_str src = ns_str_cstr((char *)source);
    ns_str file = ns_str_cstr((char *)filename);
    ns_str ref_path = g_ref_dir[0] ? ns_str_cstr(g_ref_dir) : ns_str_null;
    ns_str lib_path = g_lib_dir[0] ? ns_str_cstr(g_lib_dir) : ns_str_null;
    ns_str fb_path = g_lib_fallback_dir[0] ? ns_str_cstr(g_lib_fallback_dir) : ns_str_null;

    ns_bool ok = false;
    ns_ssa_module *ssa = ns_null;
    u8 *image = ns_null;

    ns_return_bool parsed = ns_ast_parse(ctx, src, file);
    if (ns_return_is_error(parsed)) {
        if (!g_compile_err[0]) {
            scope_error_handler(parsed.s, parsed.e);
        }
        goto done;
    }

    ns_return_ptr built = ns_ssa_build_with_runtime_paths_options(ctx, ref_path, lib_path, fb_path, false);
    if (ns_return_is_error(built)) {
        if (!g_compile_err[0]) {
            scope_error_handler(built.s, built.e);
        }
        goto done;
    }
    ssa = built.r;

    ns_return_ptr img_ret = ns_cpu_image_from_ssa(ssa);
    if (ns_return_is_error(img_ret)) {
        if (!g_compile_err[0]) {
            snprintf(g_compile_err, sizeof(g_compile_err), "failed to lower SSA to ns_cpu bytecode");
        }
        goto done;
    }
    image = img_ret.r;

    if (out_nsc_path && out_nsc_path[0]) {
        char tmp_path[SCOPE_PATH_MAX];
        i32 tn = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", out_nsc_path);
        if (tn <= 0 || tn >= (i32)sizeof(tmp_path)) {
            snprintf(g_compile_err, sizeof(g_compile_err), "output path too long");
            goto done;
        }
        ns_return_bool wrote = ns_cpu_image_write(ns_str_cstr(tmp_path), image, ns_array_length(image));
        if (ns_return_is_error(wrote)) {
            snprintf(g_compile_err, sizeof(g_compile_err), "failed to write %s", out_nsc_path);
            goto done;
        }
        if (rename(tmp_path, out_nsc_path) != 0) {
            remove(tmp_path);
            snprintf(g_compile_err, sizeof(g_compile_err), "failed to finalize %s", out_nsc_path);
            goto done;
        }
    }

    ok = true;

done:
    if (image) ns_array_free(image);
    if (ssa) ns_ssa_module_free(ssa);
    free(ctx);
    ns_return_set_error_handler(ns_null);
    ns_return_set_recover(false);
    scope_compile_unlock();
    return ok;
}

/* ── per-tab guest runtime & virtualization state ─────────────────────────── */
struct scope_tab {
    i32 id;
    ns_bool in_use;
    ns_rt_heap *heap;
    ns_cpu_module *mod;
    view guest_view;
    ns_bool has_view;
    ns_bool view_running;
    ns_bool close_requested;
    ns_bool set_fps;
    ns_bool has_frame_fn;
    i32 frame_nparams;
    ns_bool force_redraw;
    ns_bool drew_screen;
    i32 state;
    i32 entry_kind;
    i64 exit_status;
    i64 frame_count;
    f64 load_ms;
    f64 frame_ms;
    f64 start_seconds;
    char title[SCOPE_TITLE_CAP];
    char err[SCOPE_ERR_CAP];
    char work_dir[SCOPE_PATH_MAX];
    char *console_buf;
    i32 console_len;
    i32 console_gen;
    ui_renderer *track_ui[SCOPE_TRACK_MAX];
    i32 track_ui_n;
    u32 track_shaders[SCOPE_TRACK_MAX];
    i32 track_shaders_n;
    u32 track_textures[SCOPE_TRACK_MAX];
    i32 track_textures_n;
    u32 track_samplers[SCOPE_TRACK_MAX];
    i32 track_samplers_n;
    u32 track_fx[SCOPE_TRACK_MAX];
    i32 track_fx_n;
    gpu_addr track_mem[SCOPE_TRACK_MAX];
    i32 track_mem_n;
    u32 surface_color;
    u32 surface_depth;
    i32 surface_w;
    i32 surface_h;
    ns_bool has_custom_input;
    ns_bool custom_hovered;
    ns_bool custom_focused;
    f64 custom_mouse_x;
    f64 custom_mouse_y;
    f64 custom_scroll_x;
    f64 custom_scroll_y;
    ns_bool custom_pressed;
    ns_bool custom_down;
    ns_bool custom_released;
    ns_bool custom_right_pressed;
    ns_bool custom_right_down;
    ns_bool custom_right_released;
};

static view *g_host_view = NULL;
static f64 g_top_inset = 60.0;
static f64 g_bottom_inset = 0.0;
static ns_bool g_guest_has_keyboard = true;
static ns_bool g_guest_has_pointer = true;
static ns_bool g_in_guest_frame = false;
static i32 g_last_fb_w = 0;
static i32 g_last_fb_h = 0;

static char g_orig_cwd[SCOPE_PATH_MAX];
static ns_bool g_cwd_saved = false;

static scope_tab g_tabs[SCOPE_MAX_TABS];
static scope_tab *g_exec_tab = NULL;
static i32 g_legacy_tab_id = -1;

/* Dynamic library cache for guest FFI resolution */
typedef struct scope_lib_entry {
    char name[128];
    void *handle;
} scope_lib_entry;
static scope_lib_entry g_lib_cache[SCOPE_LIB_CACHE_MAX];
static i32 g_lib_cache_count = 0;

static scope_tab *scope_tab_get(i32 tab_id) {
    if (tab_id < 0 || tab_id >= SCOPE_MAX_TABS) return NULL;
    if (!g_tabs[tab_id].in_use) return NULL;
    return &g_tabs[tab_id];
}

static i32 scope_legacy_tab(void) {
    if (g_legacy_tab_id < 0 || !scope_tab_get(g_legacy_tab_id)) {
        g_legacy_tab_id = scope_tab_create();
    }
    return g_legacy_tab_id;
}

static void scope_tab_console_append(const char *data, i32 len, void *user) {
    scope_tab *tab = (scope_tab *)user;
    if (!tab || !tab->console_buf || !data || len <= 0) return;
    if (len >= SCOPE_CONSOLE_CAP) {
        memcpy(tab->console_buf, data + (len - SCOPE_CONSOLE_CAP), SCOPE_CONSOLE_CAP);
        tab->console_len = SCOPE_CONSOLE_CAP;
        tab->console_buf[tab->console_len] = '\0';
        tab->console_gen++;
        return;
    }
    if (tab->console_len + len > SCOPE_CONSOLE_CAP) {
        i32 drop = tab->console_len + len - SCOPE_CONSOLE_CAP;
        memmove(tab->console_buf, tab->console_buf + drop, (size_t)(tab->console_len - drop));
        tab->console_len -= drop;
    }
    memcpy(tab->console_buf + tab->console_len, data, (size_t)len);
    tab->console_len += len;
    tab->console_buf[tab->console_len] = '\0';
    tab->console_gen++;
}

static void scope_track_u32_add(u32 *arr, i32 *n, u32 id) {
    if (id == 0 || *n >= SCOPE_TRACK_MAX) return;
    arr[(*n)++] = id;
}

static void scope_track_u32_remove(u32 *arr, i32 *n, u32 id) {
    if (id == 0) return;
    for (i32 i = *n - 1; i >= 0; --i) {
        if (arr[i] == id) {
            arr[i] = arr[--(*n)];
            return;
        }
    }
}

static void scope_track_addr_add(scope_tab *tab, gpu_addr a) {
    if (!tab || a == 0 || tab->track_mem_n >= SCOPE_TRACK_MAX) return;
    tab->track_mem[tab->track_mem_n++] = a;
}

static void scope_track_addr_remove(scope_tab *tab, gpu_addr a) {
    if (!tab || a == 0) return;
    for (i32 i = tab->track_mem_n - 1; i >= 0; --i) {
        if (tab->track_mem[i] == a) {
            tab->track_mem[i] = tab->track_mem[--tab->track_mem_n];
            return;
        }
    }
}

static void scope_track_ui_add(scope_tab *tab, ui_renderer *r) {
    if (!tab || !r || tab->track_ui_n >= SCOPE_TRACK_MAX) return;
    tab->track_ui[tab->track_ui_n++] = r;
}

static void scope_track_ui_remove(scope_tab *tab, ui_renderer *r) {
    if (!tab || !r) return;
    for (i32 i = tab->track_ui_n - 1; i >= 0; --i) {
        if (tab->track_ui[i] == r) {
            tab->track_ui[i] = tab->track_ui[--tab->track_ui_n];
            return;
        }
    }
}

static ns_bool scope_any_other_fps_tab(i32 exclude_id) {
    for (i32 i = 0; i < SCOPE_MAX_TABS; ++i) {
        if (i != exclude_id && g_tabs[i].in_use && g_tabs[i].state == SCOPE_STATE_RUNNING && g_tabs[i].set_fps) {
            return true;
        }
    }
    return false;
}

static void scope_release_tab_resources(scope_tab *tab) {
    if (!tab) return;
    if (tab->guest_view.on_launch) {
        ns_rt_callback_release((int64_t)(uintptr_t)tab->guest_view.on_launch);
        tab->guest_view.on_launch = NULL;
    }
    if (tab->guest_view.on_frame) {
        ns_rt_callback_release((int64_t)(uintptr_t)tab->guest_view.on_frame);
        tab->guest_view.on_frame = NULL;
    }
    if (tab->guest_view.on_terminate) {
        ns_rt_callback_release((int64_t)(uintptr_t)tab->guest_view.on_terminate);
        tab->guest_view.on_terminate = NULL;
    }
    while (tab->track_ui_n > 0) {
        ui_renderer *r = tab->track_ui[--tab->track_ui_n];
        if (r) ui_renderer_destroy(r);
    }
    while (tab->track_fx_n > 0) {
        gpu_fx_destroy(tab->track_fx[--tab->track_fx_n]);
    }
    while (tab->track_shaders_n > 0) {
        gpu_shader_destroy(tab->track_shaders[--tab->track_shaders_n]);
    }
    while (tab->track_textures_n > 0) {
        gpu_texture_destroy(tab->track_textures[--tab->track_textures_n]);
    }
    while (tab->track_samplers_n > 0) {
        gpu_sampler_destroy(tab->track_samplers[--tab->track_samplers_n]);
    }
    while (tab->track_mem_n > 0) {
        gpu_free(tab->track_mem[--tab->track_mem_n]);
    }
}

static ns_bool scope_tab_allow_keyboard(void) {
    if (g_exec_tab && g_exec_tab->has_custom_input) return g_exec_tab->custom_focused;
    return g_guest_has_keyboard;
}

static ns_bool scope_tab_allow_pointer(void) {
    if (g_exec_tab && g_exec_tab->has_custom_input) {
        return g_exec_tab->custom_hovered || g_exec_tab->custom_down || g_exec_tab->custom_right_down;
    }
    return g_guest_has_pointer;
}

static ns_bool scope_tab_has_surface(const scope_tab *tab) {
    return tab && tab->surface_color != 0 && tab->surface_w > 0 && tab->surface_h > 0;
}

static void scope_sync_guest_view(scope_tab *tab, ns_bool mask_input) {
    if (!tab) return;
    if (g_host_view) {
        void *saved_launch = tab->guest_view.on_launch;
        void *saved_frame = tab->guest_view.on_frame;
        void *saved_term = tab->guest_view.on_terminate;
        ns_str saved_title = tab->guest_view.title;

        if (scope_tab_has_surface(tab)) {
            tab->guest_view.width = tab->surface_w;
            tab->guest_view.height = tab->surface_h;
            tab->guest_view.framebuffer_width = tab->surface_w;
            tab->guest_view.framebuffer_height = tab->surface_h;
            tab->guest_view.display_ratio = 1.0;
            tab->guest_view.ui_scale = 1.0;
            tab->guest_view.safe_area_top = 0.0;
            tab->guest_view.safe_area_bottom = 0.0;
            tab->guest_view.safe_area_left = 0.0;
            tab->guest_view.safe_area_right = 0.0;
        } else {
            tab->guest_view.width = g_host_view->width;
            tab->guest_view.height = g_host_view->height;
            tab->guest_view.framebuffer_width = g_host_view->framebuffer_width;
            tab->guest_view.framebuffer_height = g_host_view->framebuffer_height;
            tab->guest_view.display_ratio = g_host_view->display_ratio > 0.0 ? g_host_view->display_ratio : 1.0;
            tab->guest_view.ui_scale = g_host_view->ui_scale > 0.0 ? g_host_view->ui_scale : tab->guest_view.display_ratio;
            tab->guest_view.safe_area_top = g_host_view->safe_area_top + g_top_inset;
            tab->guest_view.safe_area_bottom = g_host_view->safe_area_bottom + g_bottom_inset;
            tab->guest_view.safe_area_left = g_host_view->safe_area_left;
            tab->guest_view.safe_area_right = g_host_view->safe_area_right;
        }
        tab->guest_view.native_window = g_host_view->native_window;
        tab->guest_view.gpu_device = g_host_view->gpu_device;

        if (tab->has_custom_input) {
            if (tab->custom_hovered || tab->custom_down || tab->custom_right_down) {
                tab->guest_view.mouse_x = tab->custom_mouse_x;
                tab->guest_view.mouse_y = tab->custom_mouse_y;
                tab->guest_view.scroll_x = tab->custom_scroll_x;
                tab->guest_view.scroll_y = tab->custom_scroll_y;
                tab->guest_view.mouse_down = tab->custom_down;
                tab->guest_view.mouse_pressed = tab->custom_pressed;
                tab->guest_view.mouse_released = tab->custom_released;
                tab->guest_view.mouse_right_down = tab->custom_right_down;
                tab->guest_view.mouse_right_pressed = tab->custom_right_pressed;
                tab->guest_view.mouse_right_released = tab->custom_right_released;
                tab->guest_view.mouse_middle_down = false;
                tab->guest_view.mouse_middle_pressed = false;
                tab->guest_view.mouse_middle_released = false;
            } else {
                tab->guest_view.mouse_x = -1.0;
                tab->guest_view.mouse_y = -1.0;
                tab->guest_view.scroll_x = 0.0;
                tab->guest_view.scroll_y = 0.0;
                tab->guest_view.mouse_down = false;
                tab->guest_view.mouse_pressed = false;
                tab->guest_view.mouse_released = false;
                tab->guest_view.mouse_right_down = false;
                tab->guest_view.mouse_right_pressed = false;
                tab->guest_view.mouse_right_released = false;
                tab->guest_view.mouse_middle_down = false;
                tab->guest_view.mouse_middle_pressed = false;
                tab->guest_view.mouse_middle_released = false;
            }
        } else if (!mask_input || g_guest_has_pointer) {
            tab->guest_view.mouse_x = g_host_view->mouse_x;
            tab->guest_view.mouse_y = g_host_view->mouse_y;
            tab->guest_view.scroll_x = g_host_view->scroll_x;
            tab->guest_view.scroll_y = g_host_view->scroll_y;
            tab->guest_view.mouse_down = g_host_view->mouse_down;
            tab->guest_view.mouse_pressed = g_host_view->mouse_pressed;
            tab->guest_view.mouse_released = g_host_view->mouse_released;
            tab->guest_view.mouse_right_down = g_host_view->mouse_right_down;
            tab->guest_view.mouse_right_pressed = g_host_view->mouse_right_pressed;
            tab->guest_view.mouse_right_released = g_host_view->mouse_right_released;
            tab->guest_view.mouse_middle_down = g_host_view->mouse_middle_down;
            tab->guest_view.mouse_middle_pressed = g_host_view->mouse_middle_pressed;
            tab->guest_view.mouse_middle_released = g_host_view->mouse_middle_released;
        } else {
            tab->guest_view.mouse_x = -1.0;
            tab->guest_view.mouse_y = -1.0;
            tab->guest_view.scroll_x = 0.0;
            tab->guest_view.scroll_y = 0.0;
            tab->guest_view.mouse_down = false;
            tab->guest_view.mouse_pressed = false;
            tab->guest_view.mouse_released = false;
            tab->guest_view.mouse_right_down = false;
            tab->guest_view.mouse_right_pressed = false;
            tab->guest_view.mouse_right_released = false;
            tab->guest_view.mouse_middle_down = false;
            tab->guest_view.mouse_middle_pressed = false;
            tab->guest_view.mouse_middle_released = false;
        }

        tab->guest_view.on_launch = saved_launch;
        tab->guest_view.on_frame = saved_frame;
        tab->guest_view.on_terminate = saved_term;
        tab->guest_view.title = saved_title;
    } else if (!tab->has_view) {
        memset(&tab->guest_view, 0, sizeof(tab->guest_view));
        tab->guest_view.width = scope_tab_has_surface(tab) ? tab->surface_w : 1280;
        tab->guest_view.height = scope_tab_has_surface(tab) ? tab->surface_h : 800;
        tab->guest_view.framebuffer_width = tab->guest_view.width;
        tab->guest_view.framebuffer_height = tab->guest_view.height;
        tab->guest_view.display_ratio = 1.0;
        tab->guest_view.ui_scale = 1.0;
        tab->guest_view.safe_area_top = scope_tab_has_surface(tab) ? 0.0 : g_top_inset;
        tab->guest_view.safe_area_bottom = scope_tab_has_surface(tab) ? 0.0 : g_bottom_inset;
    }
}

static void scope_content_fb_rect(i32 *out_top, i32 *out_w, i32 *out_h) {
    if (scope_tab_has_surface(g_exec_tab)) {
        if (out_top) *out_top = 0;
        if (out_w) *out_w = g_exec_tab->surface_w;
        if (out_h) *out_h = g_exec_tab->surface_h;
        return;
    }
    i32 fb_w = g_host_view && g_host_view->framebuffer_width > 0 ? g_host_view->framebuffer_width : 1280;
    i32 fb_h = g_host_view && g_host_view->framebuffer_height > 0 ? g_host_view->framebuffer_height : 800;
    f64 ratio = g_host_view && g_host_view->display_ratio > 0.0 ? g_host_view->display_ratio : 1.0;
    f64 safe_top = g_exec_tab ? g_exec_tab->guest_view.safe_area_top : g_top_inset;
    f64 safe_bot = g_exec_tab ? g_exec_tab->guest_view.safe_area_bottom : g_bottom_inset;
    i32 top_fb = (i32)floor(safe_top * ratio + 0.5);
    i32 bot_fb = (i32)floor(safe_bot * ratio + 0.5);
    if (top_fb < 0) top_fb = 0;
    if (bot_fb < 0) bot_fb = 0;
    if (top_fb > fb_h) top_fb = fb_h;
    i32 ch = fb_h - top_fb - bot_fb;
    if (ch < 1) ch = 1;
    if (out_top) *out_top = top_fb;
    if (out_w) *out_w = fb_w;
    if (out_h) *out_h = ch;
}

static void scope_set_title_copy(scope_tab *tab, const char *title) {
    if (!tab) return;
    if (!title) {
        tab->title[0] = '\0';
    } else {
        snprintf(tab->title, sizeof(tab->title), "%s", title);
    }
    tab->guest_view.title = ns_str_cstr(tab->title);
}

/* ── virtualized view wrappers ────────────────────────────────────────────── */
static view *scope_v_view_create(const char *title, i32 width, i32 height) {
    scope_tab *tab = g_exec_tab;
    if (!tab) return NULL;
    if (g_host_view) {
        scope_sync_guest_view(tab, true);
    } else {
        memset(&tab->guest_view, 0, sizeof(tab->guest_view));
        tab->guest_view.width = width > 0 ? width : 800;
        tab->guest_view.height = height > 0 ? height : 600;
        tab->guest_view.framebuffer_width = tab->guest_view.width;
        tab->guest_view.framebuffer_height = tab->guest_view.height;
        tab->guest_view.display_ratio = 1.0;
        tab->guest_view.ui_scale = 1.0;
        tab->guest_view.safe_area_top = g_top_inset;
        tab->guest_view.safe_area_bottom = g_bottom_inset;
    }
    scope_set_title_copy(tab, title ? title : "ns_scope app");
    tab->has_view = true;
    tab->force_redraw = true;
    return &tab->guest_view;
}

static void scope_v_view_run(view *v) {
    ns_unused(v);
    scope_tab *tab = g_exec_tab;
    if (!tab) return;
    tab->view_running = true;
    if (tab->guest_view.on_launch) {
        ns_return_bool r = ns_cpu_invoke_callback((void (*)(void *))tab->guest_view.on_launch, &tab->guest_view);
        if (ns_return_is_error(r)) {
            snprintf(tab->err, sizeof(tab->err), "%s", ns_cpu_last_error());
            tab->state = SCOPE_STATE_FAULT;
        }
    }
}

static void scope_v_view_close(view *v) {
    ns_unused(v);
    if (g_exec_tab) g_exec_tab->close_requested = true;
}

static void scope_v_view_set_title(view *v, const char *title) {
    ns_unused(v);
    scope_set_title_copy(g_exec_tab, title);
}

static void scope_v_view_set_app_name(view *v, const char *name) {
    ns_unused(v); ns_unused(name);
}

static void scope_v_view_set_fullscreen(view *v, ns_bool fullscreen) {
    ns_unused(v); ns_unused(fullscreen);
}

static f64 scope_v_view_titlebar_zero_f64(view *v) {
    ns_unused(v);
    return 0.0;
}

static void scope_v_view_set_titlebar_height(view *v, f64 height) {
    ns_unused(v); ns_unused(height);
}

static void scope_v_view_titlebar_clear_rects(view *v) {
    ns_unused(v);
}

static void scope_v_view_titlebar_add_no_drag(view *v, f64 x, f64 y, f64 w, f64 h) {
    ns_unused(v); ns_unused(x); ns_unused(y); ns_unused(w); ns_unused(h);
}

static i32 scope_v_view_titlebar_zero_i32(view *v) {
    ns_unused(v);
    return 0;
}

static void scope_v_view_window_noop(view *v) {
    ns_unused(v);
}

static ns_bool scope_v_view_window_false(view *v) {
    ns_unused(v);
    return false;
}

static void scope_v_view_set_dock_menu(view *v, const char *items) {
    ns_unused(v); ns_unused(items);
}

static i32 scope_v_view_take_dock_menu(view *v) {
    ns_unused(v);
    return -1;
}

static void scope_v_view_set_safe_area(view *v, f64 top, f64 right, f64 bottom, f64 left) {
    ns_unused(v);
    scope_tab *tab = g_exec_tab;
    if (!tab) return;
    f64 min_top = scope_tab_has_surface(tab) ? 0.0 : ((g_host_view ? g_host_view->safe_area_top : 0.0) + g_top_inset);
    f64 min_bot = scope_tab_has_surface(tab) ? 0.0 : ((g_host_view ? g_host_view->safe_area_bottom : 0.0) + g_bottom_inset);
    tab->guest_view.safe_area_top = top > min_top ? top : min_top;
    tab->guest_view.safe_area_bottom = bottom > min_bot ? bottom : min_bot;
    tab->guest_view.safe_area_right = right > 0.0 ? right : 0.0;
    tab->guest_view.safe_area_left = left > 0.0 ? left : 0.0;
}

static void scope_v_view_input_reset(view *v) {
    ns_unused(v);
}

static ns_bool scope_v_view_is_key_pressed(view *v, view_keycode key) {
    ns_unused(v);
    if (!scope_tab_allow_keyboard() || !g_host_view) return false;
    return view_is_key_pressed(g_host_view, key);
}

static i32 scope_v_view_take_key_press(view *v, view_keycode key) {
    ns_unused(v);
    if (!scope_tab_allow_keyboard() || !g_host_view) return -1;
    return view_take_key_press(g_host_view, key);
}

static void scope_v_view_clear_key_presses(view *v) {
    ns_unused(v);
    if (!scope_tab_allow_keyboard() || !g_host_view) return;
    view_clear_key_presses(g_host_view);
}

static const char *scope_v_view_take_text(view *v) {
    ns_unused(v);
    if (!scope_tab_allow_keyboard() || !g_host_view) return "";
    return view_take_text(g_host_view);
}

static void scope_v_view_set_text_input(view *v, ns_bool enabled) {
    ns_unused(v);
    if (!scope_tab_allow_keyboard() || !g_host_view) return;
    view_set_text_input(g_host_view, enabled);
}

static i32 scope_v_view_input_count(view *v) {
    ns_unused(v);
    if (!scope_tab_allow_pointer() || !g_host_view) return 0;
    return view_input_count(g_host_view);
}

static view_input_event *scope_v_view_input_at(view *v, i32 index) {
    ns_unused(v);
    static view_input_event empty_ev;
    if (!scope_tab_allow_pointer() || !g_host_view) return &empty_ev;
    return view_input_at(g_host_view, index);
}

static view_gesture_state *scope_v_view_gesture(view *v) {
    ns_unused(v);
    static view_gesture_state neutral = {.zoom_factor = 1.0};
    if (!scope_tab_allow_pointer() || !g_host_view) return &neutral;
    return view_gesture(g_host_view);
}

static void scope_v_view_set_cursor(view *v, i32 cursor) {
    ns_unused(v);
    if (!scope_tab_allow_pointer() || !g_host_view) return;
    view_set_cursor(g_host_view, cursor);
}

static ns_bool scope_v_view_input_pending(view *v) {
    ns_unused(v);
    if (g_exec_tab && g_exec_tab->force_redraw) return true;
    if (!g_host_view) return false;
    if (!scope_tab_allow_pointer() && !scope_tab_allow_keyboard()) return false;
    return view_input_pending(g_host_view);
}

static void scope_v_view_request_frame(view *v, i32 frames) {
    ns_unused(v);
    if (g_host_view) view_request_frame(g_host_view, frames);
}

static void scope_v_view_request_frame_after(view *v, i32 ms) {
    ns_unused(v);
    if (g_host_view) view_request_frame_after(g_host_view, ms);
}

static void scope_v_view_set_fps(view *v, i32 frames) {
    ns_unused(v);
    if (g_exec_tab) g_exec_tab->set_fps = true;
    if (g_host_view) view_set_frame_per_second(g_host_view, frames);
}

static ns_bool scope_v_view_is_active(view *v) {
    ns_unused(v);
    return g_host_view ? view_is_active(g_host_view) : true;
}

static const char *scope_v_view_get_clipboard(view *v) {
    ns_unused(v);
    return g_host_view ? view_get_clipboard(g_host_view) : "";
}

static void scope_v_view_set_clipboard(view *v, const char *text) {
    ns_unused(v);
    if (g_host_view) view_set_clipboard(g_host_view, text);
}

/* ── virtualized gpu wrappers ─────────────────────────────────────────────── */
static ns_bool scope_v_gpu_request_device(view *v) {
    ns_unused(v);
    return g_host_view != NULL;
}

static void scope_v_gpu_destroy_device(void) {
    /* Host owns the GPU device. */
}

static void scope_v_gpu_commit(void) {
    if (g_in_guest_frame) {
        /* Host presents once per frame after browser chrome composites. */
        return;
    }
    gpu_commit();
}

static void scope_apply_content_viewport_scissor(void) {
    i32 top_fb = 0, cw = 1, ch = 1;
    scope_content_fb_rect(&top_fb, &cw, &ch);
    gpu_set_viewport(0, top_fb, cw, ch);
    gpu_set_scissor(0, top_fb, cw, ch);
}

static void scope_v_gpu_screen_pass_begin(const char *label, f64 r, f64 g, f64 b, f64 a) {
    if (g_exec_tab) g_exec_tab->drew_screen = true;
    gpu_screen_pass_begin(label, r, g, b, a);
    scope_apply_content_viewport_scissor();
}

static void scope_v_gpu_screen_pass_begin_depth(const char *label, f64 r, f64 g, f64 b, f64 a, f64 depth_clear) {
    if (g_exec_tab) g_exec_tab->drew_screen = true;
    gpu_screen_pass_begin_depth(label, r, g, b, a, depth_clear);
    scope_apply_content_viewport_scissor();
}

static void scope_clamp_rect(i32 x, i32 y, i32 w, i32 h, i32 *ox, i32 *oy, i32 *ow, i32 *oh) {
    i32 top_fb = 0, cw = 1, ch = 1;
    scope_content_fb_rect(&top_fb, &cw, &ch);
    i32 fb_h = g_host_view && g_host_view->framebuffer_height > 0 ? g_host_view->framebuffer_height : (top_fb + ch);
    if (y == 0 && h >= fb_h - 2) {
        y = top_fb;
        h = ch;
    } else if (y < top_fb) {
        y += top_fb;
    }
    if (x < 0) { w += x; x = 0; }
    if (y < top_fb) { h -= (top_fb - y); y = top_fb; }
    if (x + w > cw) w = cw - x;
    if (y + h > top_fb + ch) h = (top_fb + ch) - y;
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    *ox = x; *oy = y; *ow = w; *oh = h;
}

static void scope_v_gpu_set_viewport(int x, int y, int width, int height) {
    if (g_in_guest_frame) {
        i32 ox, oy, ow, oh;
        scope_clamp_rect(x, y, width, height, &ox, &oy, &ow, &oh);
        gpu_set_viewport(ox, oy, ow, oh);
        return;
    }
    gpu_set_viewport(x, y, width, height);
}

static void scope_v_gpu_set_scissor(int x, int y, int width, int height) {
    if (g_in_guest_frame) {
        i32 ox, oy, ow, oh;
        scope_clamp_rect(x, y, width, height, &ox, &oy, &ow, &oh);
        gpu_set_scissor(ox, oy, ow, oh);
        return;
    }
    gpu_set_scissor(x, y, width, height);
}

static u32 scope_v_gpu_shader_graphics_create(const char *vs, const char *fs, const char *ve, const char *fe) {
    u32 id = gpu_shader_graphics_create(vs, fs, ve, fe);
    if (g_exec_tab) scope_track_u32_add(g_exec_tab->track_shaders, &g_exec_tab->track_shaders_n, id);
    return id;
}

static u32 scope_v_gpu_shader_compute_create(const char *src, const char *entry) {
    u32 id = gpu_shader_compute_create(src, entry);
    if (g_exec_tab) scope_track_u32_add(g_exec_tab->track_shaders, &g_exec_tab->track_shaders_n, id);
    return id;
}

static void scope_v_gpu_shader_destroy(u32 shader) {
    if (g_exec_tab) scope_track_u32_remove(g_exec_tab->track_shaders, &g_exec_tab->track_shaders_n, shader);
    gpu_shader_destroy(shader);
}

static u32 scope_v_gpu_texture_create(i32 w, i32 h, i32 d, i32 fmt, u32 usage, i32 mips, i32 kind, const char *name) {
    u32 id = gpu_texture_create(w, h, d, fmt, usage, mips, kind, name);
    if (g_exec_tab) scope_track_u32_add(g_exec_tab->track_textures, &g_exec_tab->track_textures_n, id);
    return id;
}

static u32 scope_v_gpu_texture_create_msaa(i32 w, i32 h, i32 fmt, i32 samples, const char *name) {
    u32 id = gpu_texture_create_msaa(w, h, fmt, samples, name);
    if (g_exec_tab) scope_track_u32_add(g_exec_tab->track_textures, &g_exec_tab->track_textures_n, id);
    return id;
}

static void scope_v_gpu_texture_destroy(u32 tex) {
    if (g_exec_tab) scope_track_u32_remove(g_exec_tab->track_textures, &g_exec_tab->track_textures_n, tex);
    gpu_texture_destroy(tex);
}

static u32 scope_v_gpu_sampler_create(i32 minf, i32 magf, i32 mipf, i32 wu, i32 wv, i32 ww, i32 cmp, i32 aniso) {
    u32 id = gpu_sampler_create(minf, magf, mipf, wu, wv, ww, cmp, aniso);
    if (g_exec_tab) scope_track_u32_add(g_exec_tab->track_samplers, &g_exec_tab->track_samplers_n, id);
    return id;
}

static void scope_v_gpu_sampler_destroy(u32 smp) {
    if (g_exec_tab) scope_track_u32_remove(g_exec_tab->track_samplers, &g_exec_tab->track_samplers_n, smp);
    gpu_sampler_destroy(smp);
}

static gpu_addr scope_v_gpu_malloc(u64 size, u32 flags, const char *name) {
    gpu_addr a = gpu_malloc(size, flags, name);
    scope_track_addr_add(g_exec_tab, a);
    return a;
}

static gpu_addr scope_v_gpu_map_file(const char *path, const char *name) {
    gpu_addr a = gpu_map_file(path, name);
    scope_track_addr_add(g_exec_tab, a);
    return a;
}

static void scope_v_gpu_free(gpu_addr addr) {
    scope_track_addr_remove(g_exec_tab, addr);
    gpu_free(addr);
}

static u32 scope_v_gpu_fx_create(i32 kind, u32 color, u32 depth, u32 motion, u32 output) {
    u32 id = gpu_fx_create(kind, color, depth, motion, output);
    if (g_exec_tab) scope_track_u32_add(g_exec_tab->track_fx, &g_exec_tab->track_fx_n, id);
    return id;
}

static void scope_v_gpu_fx_destroy(u32 fx) {
    if (g_exec_tab) scope_track_u32_remove(g_exec_tab->track_fx, &g_exec_tab->track_fx_n, fx);
    gpu_fx_destroy(fx);
}

/* ── virtualized ui wrappers ──────────────────────────────────────────────── */
static char g_default_font_path[SCOPE_PATH_MAX];

static ui_renderer *scope_v_ui_renderer_create(view *v) {
    ns_unused(v);
    scope_tab *tab = g_exec_tab;
    if (!g_host_view || !tab) return NULL;
    ui_renderer *r = ui_renderer_create(&tab->guest_view);
    if (r && g_default_font_path[0]) {
        ui_load_font(r, g_default_font_path, g_default_font_path);
    }
    scope_track_ui_add(tab, r);
    return r;
}

static void scope_v_ui_renderer_destroy(ui_renderer *r) {
    scope_track_ui_remove(g_exec_tab, r);
    ui_renderer_destroy(r);
}

static void scope_v_ui_flush(ui_renderer *r, ui_color_rgba *clear) {
    if (g_exec_tab) g_exec_tab->drew_screen = true;
    ui_flush(r, clear);
}

static void scope_v_ui_flush_overlay(ui_renderer *r, ui_color_rgba *clear) {
    if (g_exec_tab) g_exec_tab->drew_screen = true;
    ui_flush_overlay(r, clear);
}

static void scope_v_ui_set_safe_area_enabled(ui_renderer *r, ns_bool enabled) {
    if (scope_tab_has_surface(g_exec_tab)) {
        ui_set_safe_area_enabled(r, enabled);
        ui_set_safe_area_insets(r, 0.0, 0.0, 0.0, 0.0);
        return;
    }
    ns_unused(enabled);
    f64 min_top = (g_host_view ? g_host_view->safe_area_top : 0.0) + g_top_inset;
    f64 min_bot = (g_host_view ? g_host_view->safe_area_bottom : 0.0) + g_bottom_inset;
    ui_set_safe_area_enabled(r, true);
    ui_set_safe_area_insets(r, min_top, 0.0, min_bot, 0.0);
}

static void scope_v_ui_set_safe_area_insets(ui_renderer *r, f64 top, f64 right, f64 bottom, f64 left) {
    if (scope_tab_has_surface(g_exec_tab)) {
        ui_set_safe_area_insets(r, top, right, bottom, left);
        return;
    }
    f64 min_top = (g_host_view ? g_host_view->safe_area_top : 0.0) + g_top_inset;
    f64 min_bot = (g_host_view ? g_host_view->safe_area_bottom : 0.0) + g_bottom_inset;
    ui_set_safe_area_insets(r, top > min_top ? top : min_top, right, bottom > min_bot ? bottom : min_bot, left);
}

static void scope_v_ui_reset_safe_area_insets(ui_renderer *r) {
    ui_reset_safe_area_insets(r);
}

/* ── FFI resolver ─────────────────────────────────────────────────────────── */
static void *scope_dl_open_module(const char *module) {
    if (!module || !module[0]) return NULL;
    for (i32 i = 0; i < g_lib_cache_count; ++i) {
        if (strcmp(g_lib_cache[i].name, module) == 0) return g_lib_cache[i].handle;
    }
    scope_init_paths();
    const char *dirs[2] = {g_lib_dir, g_lib_fallback_dir};
    void *handle = NULL;
    for (i32 i = 0; i < 2 && !handle; ++i) {
        if (!dirs[i][0]) continue;
        char path[SCOPE_PATH_MAX];
        i32 n = snprintf(path, sizeof(path), "%s/%s%.*s", dirs[i], module, ns_lib_ext.len, ns_lib_ext.data);
        if (n > 0 && n < (i32)sizeof(path)) {
            handle = ns_dl_open(path);
        }
    }
    if (g_lib_cache_count < SCOPE_LIB_CACHE_MAX) {
        snprintf(g_lib_cache[g_lib_cache_count].name, sizeof(g_lib_cache[0].name), "%s", module);
        g_lib_cache[g_lib_cache_count].handle = handle;
        g_lib_cache_count++;
    }
    return handle;
}

static void *scope_resolve_ffi(void *user, const char *module, const char *name) {
    ns_unused(user);
    if (!name) return NULL;

    /* view virtualization */
    if (strcmp(name, "view_create") == 0) return (void *)scope_v_view_create;
    if (strcmp(name, "view_create_no_title") == 0) return (void *)scope_v_view_create;
    if (strcmp(name, "view_run") == 0) return (void *)scope_v_view_run;
    if (strcmp(name, "view_close") == 0) return (void *)scope_v_view_close;
    if (strcmp(name, "view_set_title") == 0) return (void *)scope_v_view_set_title;
    if (strcmp(name, "view_set_app_name") == 0) return (void *)scope_v_view_set_app_name;
    if (strcmp(name, "view_set_fullscreen") == 0) return (void *)scope_v_view_set_fullscreen;
    if (strcmp(name, "view_titlebar_height") == 0) return (void *)scope_v_view_titlebar_zero_f64;
    if (strcmp(name, "view_titlebar_inset_left") == 0) return (void *)scope_v_view_titlebar_zero_f64;
    if (strcmp(name, "view_titlebar_inset_right") == 0) return (void *)scope_v_view_titlebar_zero_f64;
    if (strcmp(name, "view_set_titlebar_height") == 0) return (void *)scope_v_view_set_titlebar_height;
    if (strcmp(name, "view_titlebar_clear_rects") == 0) return (void *)scope_v_view_titlebar_clear_rects;
    if (strcmp(name, "view_titlebar_add_no_drag") == 0) return (void *)scope_v_view_titlebar_add_no_drag;
    if (strcmp(name, "view_titlebar_hovered_button") == 0) return (void *)scope_v_view_titlebar_zero_i32;
    if (strcmp(name, "view_titlebar_pressed_button") == 0) return (void *)scope_v_view_titlebar_zero_i32;
    if (strcmp(name, "view_window_minimize") == 0) return (void *)scope_v_view_window_noop;
    if (strcmp(name, "view_window_toggle_maximize") == 0) return (void *)scope_v_view_window_noop;
    if (strcmp(name, "view_window_is_maximized") == 0) return (void *)scope_v_view_window_false;
    if (strcmp(name, "view_window_is_fullscreen") == 0) return (void *)scope_v_view_window_false;
    if (strcmp(name, "view_set_dock_menu") == 0) return (void *)scope_v_view_set_dock_menu;
    if (strcmp(name, "view_take_dock_menu") == 0) return (void *)scope_v_view_take_dock_menu;
    if (strcmp(name, "view_set_safe_area") == 0) return (void *)scope_v_view_set_safe_area;
    if (strcmp(name, "view_input_reset") == 0) return (void *)scope_v_view_input_reset;
    if (strcmp(name, "view_is_key_pressed") == 0) return (void *)scope_v_view_is_key_pressed;
    if (strcmp(name, "view_take_key_press") == 0) return (void *)scope_v_view_take_key_press;
    if (strcmp(name, "view_clear_key_presses") == 0) return (void *)scope_v_view_clear_key_presses;
    if (strcmp(name, "view_take_text") == 0) return (void *)scope_v_view_take_text;
    if (strcmp(name, "view_set_text_input") == 0) return (void *)scope_v_view_set_text_input;
    if (strcmp(name, "view_input_count") == 0) return (void *)scope_v_view_input_count;
    if (strcmp(name, "view_input_at") == 0) return (void *)scope_v_view_input_at;
    if (strcmp(name, "view_gesture") == 0) return (void *)scope_v_view_gesture;
    if (strcmp(name, "view_set_cursor") == 0) return (void *)scope_v_view_set_cursor;
    if (strcmp(name, "view_input_pending") == 0) return (void *)scope_v_view_input_pending;
    if (strcmp(name, "view_request_frame") == 0) return (void *)scope_v_view_request_frame;
    if (strcmp(name, "view_request_frame_after") == 0) return (void *)scope_v_view_request_frame_after;
    if (strcmp(name, "view_set_frame_per_second") == 0) return (void *)scope_v_view_set_fps;
    if (strcmp(name, "view_is_active") == 0) return (void *)scope_v_view_is_active;
    if (strcmp(name, "view_get_clipboard") == 0) return (void *)scope_v_view_get_clipboard;
    if (strcmp(name, "view_set_clipboard") == 0) return (void *)scope_v_view_set_clipboard;

    /* gpu virtualization & resource tracking */
    if (strcmp(name, "gpu_request_device") == 0) return (void *)scope_v_gpu_request_device;
    if (strcmp(name, "gpu_request_default_device") == 0) return (void *)scope_v_gpu_request_device;
    if (strcmp(name, "gpu_destroy_device") == 0) return (void *)scope_v_gpu_destroy_device;
    if (strcmp(name, "gpu_commit") == 0) return (void *)scope_v_gpu_commit;
    if (strcmp(name, "gpu_screen_pass_begin") == 0) return (void *)scope_v_gpu_screen_pass_begin;
    if (strcmp(name, "gpu_screen_pass_begin_depth") == 0) return (void *)scope_v_gpu_screen_pass_begin_depth;
    if (strcmp(name, "gpu_set_viewport") == 0) return (void *)scope_v_gpu_set_viewport;
    if (strcmp(name, "gpu_set_scissor") == 0) return (void *)scope_v_gpu_set_scissor;
    if (strcmp(name, "gpu_shader_graphics_create") == 0) return (void *)scope_v_gpu_shader_graphics_create;
    if (strcmp(name, "gpu_shader_compute_create") == 0) return (void *)scope_v_gpu_shader_compute_create;
    if (strcmp(name, "gpu_shader_destroy") == 0) return (void *)scope_v_gpu_shader_destroy;
    if (strcmp(name, "gpu_texture_create") == 0) return (void *)scope_v_gpu_texture_create;
    if (strcmp(name, "gpu_texture_create_msaa") == 0) return (void *)scope_v_gpu_texture_create_msaa;
    if (strcmp(name, "gpu_texture_destroy") == 0) return (void *)scope_v_gpu_texture_destroy;
    if (strcmp(name, "gpu_sampler_create") == 0) return (void *)scope_v_gpu_sampler_create;
    if (strcmp(name, "gpu_sampler_destroy") == 0) return (void *)scope_v_gpu_sampler_destroy;
    if (strcmp(name, "gpu_malloc") == 0) return (void *)scope_v_gpu_malloc;
    if (strcmp(name, "gpu_map_file") == 0) return (void *)scope_v_gpu_map_file;
    if (strcmp(name, "gpu_free") == 0) return (void *)scope_v_gpu_free;
    if (strcmp(name, "gpu_fx_create") == 0) return (void *)scope_v_gpu_fx_create;
    if (strcmp(name, "gpu_fx_destroy") == 0) return (void *)scope_v_gpu_fx_destroy;

    /* ui virtualization & resource tracking */
    if (strcmp(name, "ui_renderer_create") == 0) return (void *)scope_v_ui_renderer_create;
    if (strcmp(name, "ui_renderer_destroy") == 0) return (void *)scope_v_ui_renderer_destroy;
    if (strcmp(name, "ui_flush") == 0) return (void *)scope_v_ui_flush;
    if (strcmp(name, "ui_flush_overlay") == 0) return (void *)scope_v_ui_flush_overlay;
    if (strcmp(name, "ui_set_safe_area_enabled") == 0) return (void *)scope_v_ui_set_safe_area_enabled;
    if (strcmp(name, "ui_set_safe_area_insets") == 0) return (void *)scope_v_ui_set_safe_area_insets;
    if (strcmp(name, "ui_reset_safe_area_insets") == 0) return (void *)scope_v_ui_reset_safe_area_insets;

    void *handle = scope_dl_open_module(module);
    void *fn = handle ? ns_dl_sym(handle, name) : NULL;
    if (!fn) fn = ns_dl_sym(NS_DL_DEFAULT, name);
    return fn;
}

/* ── public host & guest API ──────────────────────────────────────────────── */
void scope_host_attach(view *v, f64 top_inset) {
    scope_init_paths();
    g_host_view = v;
    g_top_inset = top_inset >= 0.0 ? top_inset : 0.0;
    if (!g_cwd_saved && scope_getcwd(g_orig_cwd, sizeof(g_orig_cwd))) {
        g_cwd_saved = true;
    }
    if (v) {
        g_last_fb_w = v->framebuffer_width;
        g_last_fb_h = v->framebuffer_height;
    }
}

void scope_host_set_default_font(const char *nsfont_path) {
    if (!nsfont_path || !nsfont_path[0]) {
        g_default_font_path[0] = '\0';
        return;
    }
    snprintf(g_default_font_path, sizeof(g_default_font_path), "%s", nsfont_path);
}

void scope_host_set_chrome(f64 top_inset, f64 bottom_inset,
                           ns_bool guest_has_keyboard, ns_bool guest_has_pointer) {
    f64 next_top = top_inset >= 0.0 ? top_inset : 0.0;
    f64 next_bot = bottom_inset >= 0.0 ? bottom_inset : 0.0;
    ns_bool insets_changed = (next_top != g_top_inset || next_bot != g_bottom_inset);
    g_top_inset = next_top;
    g_bottom_inset = next_bot;
    g_guest_has_keyboard = guest_has_keyboard;
    g_guest_has_pointer = guest_has_pointer;
    ns_bool fb_changed = false;
    if (g_host_view && (g_host_view->framebuffer_width != g_last_fb_w ||
                        g_host_view->framebuffer_height != g_last_fb_h)) {
        g_last_fb_w = g_host_view->framebuffer_width;
        g_last_fb_h = g_host_view->framebuffer_height;
        fb_changed = true;
    }
    if (insets_changed || fb_changed) {
        for (i32 i = 0; i < SCOPE_MAX_TABS; ++i) {
            if (g_tabs[i].in_use) g_tabs[i].force_redraw = true;
        }
    }
}

static u8 *scope_read_bytes(const char *path, size_t *out_size) {
    if (out_size) *out_size = 0;
    if (!path || !path[0]) return NULL;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long len = ftell(f);
    if (len < 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    u8 *buf = malloc((size_t)len + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t got = fread(buf, 1, (size_t)len, f);
    fclose(f);
    if (got != (size_t)len) {
        free(buf);
        return NULL;
    }
    buf[len] = 0;
    if (out_size) *out_size = (size_t)len;
    return buf;
}

static void scope_restore_cwd(void) {
    if (g_cwd_saved && g_orig_cwd[0]) {
        if (scope_chdir(g_orig_cwd) != 0) {
            /* Best-effort restore. */
        }
    }
}

static void scope_tab_release_runtime(scope_tab *tab) {
    if (!tab) return;
    scope_release_tab_resources(tab);
    if (tab->mod) {
        ns_cpu_unload(tab->mod);
        tab->mod = NULL;
    }
    if (tab->heap) {
        ns_rt_heap_destroy(tab->heap);
        tab->heap = NULL;
    }
    if (tab->set_fps) {
        tab->set_fps = false;
        if (g_host_view && !scope_any_other_fps_tab(tab->id)) {
            view_set_frame_per_second(g_host_view, 0);
        }
    }
    memset(&tab->guest_view, 0, sizeof(tab->guest_view));
    tab->has_view = false;
    tab->view_running = false;
    tab->has_frame_fn = false;
    tab->frame_nparams = 0;
    tab->drew_screen = false;
}

i32 scope_tab_create(void) {
    scope_init_paths();
    for (i32 i = 0; i < SCOPE_MAX_TABS; ++i) {
        if (!g_tabs[i].in_use) {
            char *buf = (char *)malloc(SCOPE_CONSOLE_CAP + 1);
            if (!buf) return -1;
            buf[0] = '\0';
            memset(&g_tabs[i], 0, sizeof(g_tabs[i]));
            g_tabs[i].id = i;
            g_tabs[i].in_use = true;
            g_tabs[i].state = SCOPE_STATE_IDLE;
            g_tabs[i].entry_kind = SCOPE_KIND_NONE;
            g_tabs[i].console_buf = buf;
            return i;
        }
    }
    return -1;
}

void scope_tab_unload(i32 tab_id) {
    scope_tab *tab = scope_tab_get(tab_id);
    if (!tab) return;
    if (tab->mod && tab->state == SCOPE_STATE_RUNNING && tab->guest_view.on_terminate && tab->heap) {
        scope_tab *prev_exec = g_exec_tab;
        ns_rt_heap_guard hg = ns_rt_heap_enter(tab->heap);
        g_exec_tab = tab;
        if (tab->work_dir[0]) {
            if (scope_chdir(tab->work_dir) != 0) {
                /* Best effort. */
            }
        }
        ns_rt_set_print_hook(scope_tab_console_append, tab);
        ns_return_bool r = ns_cpu_invoke_callback((void (*)(void *))tab->guest_view.on_terminate, &tab->guest_view);
        ns_rt_set_print_hook(NULL, NULL);
        g_exec_tab = prev_exec;
        ns_rt_heap_leave(hg);
        if (ns_return_is_error(r)) {
            snprintf(tab->err, sizeof(tab->err), "%s", ns_cpu_last_error());
        }
        scope_restore_cwd();
    }
    scope_tab_release_runtime(tab);
    tab->close_requested = false;
    tab->state = SCOPE_STATE_IDLE;
    tab->entry_kind = SCOPE_KIND_NONE;
    tab->exit_status = 0;
    tab->frame_count = 0;
    tab->frame_ms = 0.0;
    tab->force_redraw = false;
    tab->title[0] = '\0';
    tab->work_dir[0] = '\0';
}

u32 scope_tab_set_surface(i32 tab_id, i32 width, i32 height) {
    scope_tab *tab = scope_tab_get(tab_id);
    if (!tab) return 0;
    if (width <= 0 || height <= 0) {
        if (tab->surface_color != 0) {
            gpu_texture_destroy(tab->surface_color);
            tab->surface_color = 0;
        }
        if (tab->surface_depth != 0) {
            gpu_texture_destroy(tab->surface_depth);
            tab->surface_depth = 0;
        }
        tab->surface_w = 0;
        tab->surface_h = 0;
        return 0;
    }
    if (tab->surface_color != 0 && tab->surface_w == width && tab->surface_h == height) {
        return tab->surface_color;
    }
    if (tab->surface_color != 0) {
        gpu_texture_destroy(tab->surface_color);
        tab->surface_color = 0;
    }
    if (tab->surface_depth != 0) {
        gpu_texture_destroy(tab->surface_depth);
        tab->surface_depth = 0;
    }
    u32 color = gpu_texture_create(width, height, 1, PIXELFORMAT_RGBA8,
                                   TEXTURE_USAGE_READ | TEXTURE_USAGE_RENDER_TARGET,
                                   1, TEXTURE_2D, "scope tab color");
    if (color == 0) {
        tab->surface_w = 0;
        tab->surface_h = 0;
        return 0;
    }
    u32 depth = gpu_texture_create(width, height, 1, PIXELFORMAT_DEPTH,
                                   TEXTURE_USAGE_RENDER_TARGET,
                                   1, TEXTURE_2D, "scope tab depth");
    tab->surface_color = color;
    tab->surface_depth = depth;
    tab->surface_w = width;
    tab->surface_h = height;
    tab->force_redraw = true;
    return color;
}

u32 scope_tab_texture(i32 tab_id) {
    scope_tab *tab = scope_tab_get(tab_id);
    return tab ? tab->surface_color : 0;
}

void scope_tab_set_input(i32 tab_id, ns_bool hovered, ns_bool focused,
                         f64 mouse_x, f64 mouse_y,
                         ns_bool pressed, ns_bool down, ns_bool released,
                         ns_bool right_pressed, ns_bool right_down, ns_bool right_released,
                         f64 scroll_x, f64 scroll_y) {
    scope_tab *tab = scope_tab_get(tab_id);
    if (!tab) return;
    tab->has_custom_input = true;
    tab->custom_hovered = hovered;
    tab->custom_focused = focused;
    tab->custom_mouse_x = mouse_x;
    tab->custom_mouse_y = mouse_y;
    tab->custom_pressed = pressed;
    tab->custom_down = down;
    tab->custom_released = released;
    tab->custom_right_pressed = right_pressed;
    tab->custom_right_down = right_down;
    tab->custom_right_released = right_released;
    tab->custom_scroll_x = scroll_x;
    tab->custom_scroll_y = scroll_y;
}

void scope_tab_destroy(i32 tab_id) {
    scope_tab *tab = scope_tab_get(tab_id);
    if (!tab) return;
    scope_tab_unload(tab_id);
    if (tab->surface_color != 0) {
        gpu_texture_destroy(tab->surface_color);
        tab->surface_color = 0;
    }
    if (tab->surface_depth != 0) {
        gpu_texture_destroy(tab->surface_depth);
        tab->surface_depth = 0;
    }
    tab->surface_w = 0;
    tab->surface_h = 0;
    free(tab->console_buf);
    tab->console_buf = NULL;
    tab->console_len = 0;
    tab->console_gen = 0;
    tab->err[0] = '\0';
    tab->in_use = false;
    if (tab_id == g_legacy_tab_id) g_legacy_tab_id = -1;
}

void scope_tab_console_clear(i32 tab_id) {
    scope_tab *tab = scope_tab_get(tab_id);
    if (!tab || !tab->console_buf) return;
    tab->console_len = 0;
    tab->console_buf[0] = '\0';
    tab->console_gen++;
}

const char *scope_tab_console_text(i32 tab_id) {
    scope_tab *tab = scope_tab_get(tab_id);
    return (tab && tab->console_buf) ? tab->console_buf : "";
}

i32 scope_tab_console_generation(i32 tab_id) {
    scope_tab *tab = scope_tab_get(tab_id);
    return tab ? tab->console_gen : 0;
}

ns_bool scope_tab_load_nsc(i32 tab_id, const char *nsc_path, const char *work_dir, i32 entry_kind) {
    scope_tab *tab = scope_tab_get(tab_id);
    if (!tab) return false;
    scope_init_paths();
    scope_tab_unload(tab_id);
    tab->err[0] = '\0';
    scope_tab_console_clear(tab_id);

    if (!g_cwd_saved && scope_getcwd(g_orig_cwd, sizeof(g_orig_cwd))) {
        g_cwd_saved = true;
    }

    size_t size = 0;
    u8 *data = scope_read_bytes(nsc_path, &size);
    if (!data || !ns_cpu_image_is(data, size)) {
        free(data);
        snprintf(tab->err, sizeof(tab->err), "invalid or unreadable ns_cpu image: %s", nsc_path ? nsc_path : "");
        tab->state = SCOPE_STATE_FAULT;
        tab->entry_kind = entry_kind;
        return false;
    }

    tab->heap = ns_rt_heap_create(SCOPE_TAB_HEAP_BYTES);
    if (!tab->heap) {
        free(data);
        snprintf(tab->err, sizeof(tab->err), "out of memory allocating isolated tab heap");
        tab->state = SCOPE_STATE_FAULT;
        tab->entry_kind = entry_kind;
        return false;
    }

    f64 t0 = scope_now_ms();
    ns_cpu_host host = {0};
    host.resolve = scope_resolve_ffi;
    host.lib_path = g_lib_dir[0] ? ns_str_cstr(g_lib_dir) : ns_str_null;
    host.lib_fallback_path = g_lib_fallback_dir[0] ? ns_str_cstr(g_lib_fallback_dir) : ns_str_null;

    scope_tab *prev_exec = g_exec_tab;
    ns_rt_heap_guard hg = ns_rt_heap_enter(tab->heap);
    g_exec_tab = tab;

    ns_return_ptr loaded = ns_cpu_load(data, size, &host, NULL);
    free(data);
    if (ns_return_is_error(loaded)) {
        snprintf(tab->err, sizeof(tab->err), "%s", ns_cpu_last_error());
        if (!tab->err[0]) snprintf(tab->err, sizeof(tab->err), "failed to load ns_cpu image");
        g_exec_tab = prev_exec;
        ns_rt_heap_leave(hg);
        scope_tab_release_runtime(tab);
        tab->state = SCOPE_STATE_FAULT;
        tab->entry_kind = entry_kind;
        return false;
    }

    tab->mod = loaded.r;
    tab->entry_kind = entry_kind;
    tab->state = SCOPE_STATE_RUNNING;
    tab->close_requested = false;
    tab->exit_status = 0;
    tab->frame_count = 0;
    tab->frame_ms = 0.0;
    tab->force_redraw = true;
    tab->start_seconds = 0.0;

    if (work_dir && work_dir[0]) {
        snprintf(tab->work_dir, sizeof(tab->work_dir), "%s", work_dir);
        if (scope_chdir(work_dir) != 0) {
            /* Keep current directory when work_dir is not enterable. */
        }
    } else {
        tab->work_dir[0] = '\0';
    }

    i64 status = 0;
    ns_rt_set_print_hook(scope_tab_console_append, tab);
    ns_return_bool ran = ns_cpu_run_main(tab->mod, &status);
    ns_rt_set_print_hook(NULL, NULL);
    tab->load_ms = scope_now_ms() - t0;

    if (ns_return_is_error(ran) || tab->state == SCOPE_STATE_FAULT) {
        if (!tab->err[0]) snprintf(tab->err, sizeof(tab->err), "%s", ns_cpu_last_error());
        if (!tab->err[0]) snprintf(tab->err, sizeof(tab->err), "guest runtime fault");
        g_exec_tab = prev_exec;
        ns_rt_heap_leave(hg);
        scope_tab_release_runtime(tab);
        tab->state = SCOPE_STATE_FAULT;
        scope_restore_cwd();
        return false;
    }

    tab->exit_status = status;
    if (tab->guest_view.on_frame != NULL) {
        tab->state = SCOPE_STATE_RUNNING;
        g_exec_tab = prev_exec;
        ns_rt_heap_leave(hg);
        scope_restore_cwd();
        if (g_host_view) view_request_frame(g_host_view, 2);
        return true;
    }

    i32 frame_nparams = 0;
    if (ns_cpu_has_fn(tab->mod, "frame", &frame_nparams)) {
        tab->has_frame_fn = true;
        tab->frame_nparams = frame_nparams;
        tab->state = SCOPE_STATE_RUNNING;
        g_exec_tab = prev_exec;
        ns_rt_heap_leave(hg);
        scope_restore_cwd();
        if (g_host_view) view_request_frame(g_host_view, 2);
        return true;
    }

    /* Console / headless script completed main(). Reclaim heap, keep console & metrics. */
    g_exec_tab = prev_exec;
    ns_rt_heap_leave(hg);
    scope_tab_release_runtime(tab);
    tab->state = SCOPE_STATE_EXITED;
    scope_restore_cwd();
    return true;
}

ns_bool scope_tab_frame(i32 tab_id, f64 now_seconds) {
    scope_tab *tab = scope_tab_get(tab_id);
    if (!tab || !tab->mod || !tab->heap || tab->state != SCOPE_STATE_RUNNING) return false;
    if (tab->start_seconds <= 0.0) tab->start_seconds = now_seconds;

    scope_tab *prev_exec = g_exec_tab;
    ns_rt_heap_guard hg = ns_rt_heap_enter(tab->heap);
    g_exec_tab = tab;

    if (tab->work_dir[0]) {
        if (scope_chdir(tab->work_dir) != 0) {
            /* Best effort. */
        }
    }

    scope_sync_guest_view(tab, true);
    for (i32 i = 0; i < tab->track_ui_n; ++i) {
        if (tab->track_ui[i]) ui_resize(tab->track_ui[i]);
    }
    g_in_guest_frame = true;
    tab->drew_screen = false;
    ns_bool redirected = scope_tab_has_surface(tab);
    if (redirected) {
        gpu_v2_set_screen_redirect(tab->surface_color, tab->surface_depth, tab->surface_w, tab->surface_h);
    }

    f64 t0 = scope_now_ms();
    ns_rt_set_print_hook(scope_tab_console_append, tab);
    ns_return_bool r = ns_return_ok(bool, true);

    if (tab->guest_view.on_frame) {
        r = ns_cpu_invoke_callback((void (*)(void *))tab->guest_view.on_frame, &tab->guest_view);
    } else if (tab->has_frame_fn) {
        i32 top_fb = 0, cw = 1, ch = 1;
        scope_content_fb_rect(&top_fb, &cw, &ch);
        if (!redirected) {
            tab->guest_view.mouse_y = tab->guest_view.mouse_y - g_top_inset;
        }
        f64 elapsed_ms = (now_seconds - tab->start_seconds) * 1000.0;
        u64 tbits = 0;
        memcpy(&tbits, &elapsed_ms, sizeof(tbits));
        i64 args[3] = {(i64)tbits, (i64)cw, (i64)ch};
        i32 n = tab->frame_nparams;
        if (n < 0) n = 0;
        if (n > 3) n = 3;
        r = ns_cpu_call(tab->mod, "frame", args, n, NULL);
        if (g_host_view && !tab->close_requested) {
            view_request_frame(g_host_view, 1);
        }
    }

    if (redirected) {
        gpu_v2_set_screen_redirect(0, 0, 0, 0);
    }
    ns_rt_set_print_hook(NULL, NULL);
    g_in_guest_frame = false;
    tab->force_redraw = false;
    tab->frame_ms = scope_now_ms() - t0;
    ns_bool drew = tab->drew_screen;

    g_exec_tab = prev_exec;
    ns_rt_heap_leave(hg);
    scope_restore_cwd();

    if (ns_return_is_error(r)) {
        snprintf(tab->err, sizeof(tab->err), "%s", ns_cpu_last_error());
        if (!tab->err[0]) snprintf(tab->err, sizeof(tab->err), "guest frame fault");
        scope_tab_release_runtime(tab);
        tab->state = SCOPE_STATE_FAULT;
        return false;
    }

    tab->frame_count++;
    return drew;
}

i32 scope_tab_state(i32 tab_id) {
    scope_tab *tab = scope_tab_get(tab_id);
    return tab ? tab->state : SCOPE_STATE_IDLE;
}

i32 scope_tab_entry_kind(i32 tab_id) {
    scope_tab *tab = scope_tab_get(tab_id);
    return tab ? tab->entry_kind : SCOPE_KIND_NONE;
}

const char *scope_tab_title(i32 tab_id) {
    scope_tab *tab = scope_tab_get(tab_id);
    return tab ? tab->title : "";
}

const char *scope_tab_error(i32 tab_id) {
    scope_tab *tab = scope_tab_get(tab_id);
    return tab ? tab->err : "";
}

i64 scope_tab_exit_status(i32 tab_id) {
    scope_tab *tab = scope_tab_get(tab_id);
    return tab ? tab->exit_status : 0;
}

ns_bool scope_tab_close_requested(i32 tab_id) {
    scope_tab *tab = scope_tab_get(tab_id);
    return tab ? tab->close_requested : false;
}

ns_bool scope_tab_has_view(i32 tab_id) {
    scope_tab *tab = scope_tab_get(tab_id);
    return tab ? tab->has_view : false;
}

i64 scope_tab_frame_count(i32 tab_id) {
    scope_tab *tab = scope_tab_get(tab_id);
    return tab ? tab->frame_count : 0;
}

f64 scope_tab_load_ms(i32 tab_id) {
    scope_tab *tab = scope_tab_get(tab_id);
    return tab ? tab->load_ms : 0.0;
}

f64 scope_tab_frame_ms(i32 tab_id) {
    scope_tab *tab = scope_tab_get(tab_id);
    return tab ? tab->frame_ms : 0.0;
}

i64 scope_tab_mem_used(i32 tab_id) {
    scope_tab *tab = scope_tab_get(tab_id);
    if (!tab || !tab->heap) return 0;
    ns_rt_heap_stats st;
    ns_rt_heap_get_stats(tab->heap, &st);
    return (i64)st.live_used_bytes;
}

i64 scope_tab_mem_committed(i32 tab_id) {
    scope_tab *tab = scope_tab_get(tab_id);
    if (!tab || !tab->heap) return 0;
    ns_rt_heap_stats st;
    ns_rt_heap_get_stats(tab->heap, &st);
    return (i64)st.committed_bytes;
}

i64 scope_tab_mem_reserved(i32 tab_id) {
    scope_tab *tab = scope_tab_get(tab_id);
    if (!tab || !tab->heap) return 0;
    ns_rt_heap_stats st;
    ns_rt_heap_get_stats(tab->heap, &st);
    return (i64)st.reserved_bytes;
}

/* ── legacy single-tab wrappers (compat) ──────────────────────────────────── */
void scope_guest_unload(void) { scope_tab_unload(scope_legacy_tab()); }
ns_bool scope_guest_load_nsc(const char *nsc_path, const char *work_dir, i32 entry_kind) {
    return scope_tab_load_nsc(scope_legacy_tab(), nsc_path, work_dir, entry_kind);
}
ns_bool scope_guest_frame(f64 now_seconds) { return scope_tab_frame(scope_legacy_tab(), now_seconds); }
i32 scope_guest_state(void) { return scope_tab_state(scope_legacy_tab()); }
i32 scope_guest_entry_kind(void) { return scope_tab_entry_kind(scope_legacy_tab()); }
const char *scope_guest_title(void) { return scope_tab_title(scope_legacy_tab()); }
const char *scope_guest_error(void) { return scope_tab_error(scope_legacy_tab()); }
i64 scope_guest_exit_status(void) { return scope_tab_exit_status(scope_legacy_tab()); }
ns_bool scope_guest_close_requested(void) { return scope_tab_close_requested(scope_legacy_tab()); }
ns_bool scope_guest_has_view(void) { return scope_tab_has_view(scope_legacy_tab()); }
i64 scope_guest_frame_count(void) { return scope_tab_frame_count(scope_legacy_tab()); }
f64 scope_guest_load_ms(void) { return scope_tab_load_ms(scope_legacy_tab()); }
f64 scope_guest_frame_ms(void) { return scope_tab_frame_ms(scope_legacy_tab()); }
const char *scope_console_text(void) { return scope_tab_console_text(scope_legacy_tab()); }
i32 scope_console_generation(void) { return scope_tab_console_generation(scope_legacy_tab()); }
void scope_console_clear(void) { scope_tab_console_clear(scope_legacy_tab()); }

/* ── non-Apple binary HTTP(S) download via curl argv (no shell) ───────────── */
#if !defined(__APPLE__)
i32 scope_download_file(const char *url, const char *dest_path, i32 timeout_ms) {
    if (!url || !url[0] || !dest_path || !dest_path[0]) return -1;
    if (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0) return -1;
    i32 timeout_s = timeout_ms > 0 ? (timeout_ms + 999) / 1000 : 20;
    char max_time[32];
    snprintf(max_time, sizeof(max_time), "%d", timeout_s);

#if defined(_WIN32)
    char cmd[4096];
    snprintf(cmd, sizeof(cmd),
             "curl.exe -fsSL --max-time %s -o \"%s\" -w \"%%{http_code}\" \"%s\"",
             max_time, dest_path, url);
    STARTUPINFOA si = {0};
    PROCESS_INFORMATION pi = {0};
    si.cb = sizeof(si);
    if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        return -1;
    }
    WaitForSingleObject(pi.hProcess, (DWORD)(timeout_s * 1200 + 2000));
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code == 0 ? 200 : -1;
#else
    int pfd[2];
    if (pipe(pfd) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        close(pfd[0]);
        dup2(pfd[1], STDOUT_FILENO);
        close(pfd[1]);
        char *argv[] = {"curl", "-sSL", "--max-time", max_time,
                        "-o", (char *)dest_path, "-w", "%{http_code}",
                        (char *)url, NULL};
        execvp("curl", argv);
        _exit(127);
    }
    close(pfd[1]);
    char code_buf[64] = {0};
    ssize_t n = read(pfd[0], code_buf, sizeof(code_buf) - 1);
    close(pfd[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    if (!WIFEXITED(status) || n <= 0) return -1;
    i32 http = (i32)atoi(code_buf);
    return http > 0 ? http : -1;
#endif
}
#endif
