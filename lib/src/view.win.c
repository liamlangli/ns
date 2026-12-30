// Win32 native window backend (Windows).
//
// Mirrors the control flow of view.osx.m: view_create() opens a window, runs the
// message loop, and drives the on_launch / on_frame / on_terminate callbacks
// stored on the view. Window events are translated into the view_on_* callbacks
// declared in view.h. The DX12 backend (gpu.dx12.c) reads the surface through the
// view_win_* helpers below.
#include "view.h"

#ifdef NS_WIN
#ifndef COBJMACROS
#define COBJMACROS
#endif
#include <windows.h>
#include <windowsx.h>
#include <objbase.h>
#include <wincodec.h>
#include <xinput.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef void (*view_on_launch)(view *);
typedef void (*view_on_frame)(view *);
typedef void (*view_on_terminate)(view *);

static view _view;
static HWND _hwnd;
static HINSTANCE _hinstance;
static ns_bool _quit;
#define VIEW_FRAME_TIMER_ID 1
#ifndef CREATE_WAITABLE_TIMER_MANUAL_RESET
#define CREATE_WAITABLE_TIMER_MANUAL_RESET 0x00000001
#endif
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
// Desktop browsers on Windows map one WHEEL_DELTA notch to 100 CSS pixels.
// Scale notches to logical points so native matches web.
#define VIEW_WIN_WHEEL_NOTCH_POINTS 100.0
// The GPU backend's end of frame, registered by gpu.dx12.c: gpu links against
// view on Windows, so view cannot call into gpu directly.
static void (*_view_win_frame_end)(void);
static ns_bool (*_view_win_close_interceptor)(void);
static void (*_view_win_display_change)(void);
static ns_bool _in_run_loop;
static ns_bool _in_sizemove;
static ns_bool _fullscreen;
static i32 _caption_hover;
static i32 _caption_pressed;
static f64 _last_titlebar_h = 32.0;
#define VIEW_WIN_CAPTION_BTN_W 46.0
#define VIEW_WIN_CAPTION_RIGHT_INSET (VIEW_WIN_CAPTION_BTN_W * 3.0)
#ifndef SM_CXPADDEDBORDER
#define SM_CXPADDEDBORDER 92
#endif
#ifndef TME_NONCLIENT
#define TME_NONCLIENT 0x00000010
#endif
#ifndef WM_NCMOUSELEAVE
#define WM_NCMOUSELEAVE 0x02A2
#endif

typedef struct view_win_margins {
    int cxLeftWidth;
    int cxRightWidth;
    int cyTopHeight;
    int cyBottomHeight;
} view_win_margins;

typedef HRESULT (WINAPI *pfn_DwmExtendFrameIntoClientArea)(HWND hwnd, const view_win_margins *margins);
typedef HRESULT (WINAPI *pfn_DwmSetWindowAttribute)(HWND hwnd, DWORD attr, LPCVOID value, DWORD size);
static pfn_DwmExtendFrameIntoClientArea _pDwmExtendFrameIntoClientArea;
static pfn_DwmSetWindowAttribute _pDwmSetWindowAttribute;
static HANDLE _frame_timer;
static ns_bool _frame_timer_armed;
static ULONGLONG _frame_timer_deadline_qpc;
static LARGE_INTEGER _qpc_freq;
static ns_bool _pad_connected[VIEW_GAMEPAD_CAPACITY];
static ULONGLONG _pad_next_probe_ms[VIEW_GAMEPAD_CAPACITY];
static wchar_t _pending_high_surrogate;
static HICON _icon_big;
static HICON _icon_small;
static ns_bool _icon_big_owned;
static ns_bool _icon_small_owned;

static const GUID view_win_clsid_wic_factory = {
    0xcacaf262, 0x9370, 0x4615, {0xa1, 0x3b, 0x9f, 0x55, 0x39, 0xda, 0x4c, 0x0a}
};
static const GUID view_win_iid_wic_factory = {
    0xec5ec8a9, 0xc395, 0x4314, {0x9c, 0x77, 0x54, 0xd7, 0xa9, 0x35, 0xff, 0x70}
};
static const GUID view_win_wic_fmt_32bpp_bgra = {
    0x6fddc324, 0x4e03, 0x4bfe, {0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, 0x0f}
};

static void view_win_timer_init(void) {
    if (_frame_timer) return;
    QueryPerformanceFrequency(&_qpc_freq);
    _frame_timer = CreateWaitableTimerExW(NULL, NULL,
                                          CREATE_WAITABLE_TIMER_MANUAL_RESET |
                                          CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                          TIMER_ALL_ACCESS);
    if (!_frame_timer) {
        _frame_timer = CreateWaitableTimerW(NULL, TRUE, NULL);
    }
}

static void view_win_timer_cancel(void) {
    _frame_timer_armed = false;
    _frame_timer_deadline_qpc = 0;
    if (_frame_timer) CancelWaitableTimer(_frame_timer);
}

typedef BOOL (WINAPI *pfn_SetProcessDpiAwarenessContext)(HANDLE value);
typedef UINT (WINAPI *pfn_GetDpiForWindow)(HWND hwnd);
typedef int (WINAPI *pfn_GetSystemMetricsForDpi)(int index, UINT dpi);
static pfn_GetDpiForWindow _pGetDpiForWindow;
static pfn_GetSystemMetricsForDpi _pGetSystemMetricsForDpi;

static void view_win_dpi_init(void) {
    static ns_bool initialized;
    if (initialized) return;
    initialized = true;
    HMODULE user32 = GetModuleHandleA("user32.dll");
    if (!user32) return;
    pfn_SetProcessDpiAwarenessContext set_ctx =
        (pfn_SetProcessDpiAwarenessContext)(void *)GetProcAddress(user32, "SetProcessDpiAwarenessContext");
    if (set_ctx) {
        // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 == (HANDLE)-4
        set_ctx((HANDLE)(intptr_t)-4);
    }
    _pGetDpiForWindow = (pfn_GetDpiForWindow)(void *)GetProcAddress(user32, "GetDpiForWindow");
    _pGetSystemMetricsForDpi = (pfn_GetSystemMetricsForDpi)(void *)GetProcAddress(user32, "GetSystemMetricsForDpi");
}

static void view_win_dwm_init(void) {
    static ns_bool initialized;
    if (initialized) return;
    initialized = true;
    HMODULE dwmapi = LoadLibraryW(L"dwmapi.dll");
    if (!dwmapi) return;
    _pDwmExtendFrameIntoClientArea =
        (pfn_DwmExtendFrameIntoClientArea)(void *)GetProcAddress(dwmapi, "DwmExtendFrameIntoClientArea");
    _pDwmSetWindowAttribute =
        (pfn_DwmSetWindowAttribute)(void *)GetProcAddress(dwmapi, "DwmSetWindowAttribute");
}

static int view_win_metric(int index, UINT dpi) {
    if (_pGetSystemMetricsForDpi && dpi > 0) {
        return _pGetSystemMetricsForDpi(index, dpi);
    }
    return GetSystemMetrics(index);
}

static UINT view_win_hwnd_dpi(HWND hwnd) {
    if (_pGetDpiForWindow && hwnd) {
        UINT dpi = _pGetDpiForWindow(hwnd);
        if (dpi > 0) return dpi;
    }
    return 96;
}

static void view_win_apply_dwm_frame(HWND hwnd, ns_bool fullscreen) {
    if (!hwnd) return;
    view_win_dwm_init();
    if (_pDwmSetWindowAttribute) {
        BOOL dark = TRUE;
        if (FAILED(_pDwmSetWindowAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark)))) {
            _pDwmSetWindowAttribute(hwnd, 19, &dark, sizeof(dark));
        }
    }
    if (_pDwmExtendFrameIntoClientArea) {
        view_win_margins margins = { 0, 0, fullscreen ? 0 : 1, 0 };
        _pDwmExtendFrameIntoClientArea(hwnd, &margins);
    }
}

static f64 view_win_caption_height(void) {
    f64 h = view_titlebar_requested_height();
    if (h < 24.0) h = 24.0;
    if (h > 48.0) h = 48.0;
    return h;
}

static i32 view_win_caption_btn_from_hit(WPARAM hit) {
    if (hit == HTMINBUTTON) return 1;
    if (hit == HTMAXBUTTON) return 2;
    if (hit == HTCLOSE) return 3;
    return 0;
}

static f64 view_win_dpi_ratio(HWND hwnd) {
    if (_pGetDpiForWindow && hwnd) {
        UINT dpi = _pGetDpiForWindow(hwnd);
        if (dpi > 0) return (f64)dpi / 96.0;
    }
    return 1.0;
}

static void view_win_apply_size(i32 phys_w, i32 phys_h) {
    f64 ratio = _view.display_ratio > 0.0 ? _view.display_ratio : 1.0;
    _view.framebuffer_width = phys_w;
    _view.framebuffer_height = phys_h;
    i32 logical_w = (i32)((f64)phys_w / ratio + 0.5);
    i32 logical_h = (i32)((f64)phys_h / ratio + 0.5);
    if (phys_w > 0 && logical_w < 1) logical_w = 1;
    if (phys_h > 0 && logical_h < 1) logical_h = 1;
    view_on_resize(&_view, logical_w, logical_h);
}

static void view_win_emit_codepoint(u32 cp) {
    if (cp < 0x20 || cp == 0x7F) return;
    char utf8[5];
    i32 len = 0;
    if (cp <= 0x7F) {
        utf8[len++] = (char)cp;
    } else if (cp <= 0x7FF) {
        utf8[len++] = (char)(0xC0 | (cp >> 6));
        utf8[len++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp <= 0xFFFF) {
        utf8[len++] = (char)(0xE0 | (cp >> 12));
        utf8[len++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        utf8[len++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp <= 0x10FFFF) {
        utf8[len++] = (char)(0xF0 | (cp >> 18));
        utf8[len++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        utf8[len++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        utf8[len++] = (char)(0x80 | (cp & 0x3F));
    } else {
        return;
    }
    utf8[len] = '\0';
    view_on_text_input(&_view, utf8);
}

static f32 view_win_gamepad_axis(SHORT value, ns_bool invert) {
    f32 normalized = value < 0 ? (f32)value / 32768.0f : (f32)value / 32767.0f;
    return invert ? -normalized : normalized;
}

static void view_win_gamepad_button(i32 slot, i32 button, WORD buttons, WORD mask) {
    ns_bool pressed = (buttons & mask) != 0;
    view_on_gamepad_button(&_view, slot, button, pressed ? 1.0f : 0.0f, pressed);
}

static void view_win_gamepad_poll(void) {
    ULONGLONG now = GetTickCount64();
    ns_bool probed_disconnected = false;
    for (i32 slot = 0; slot < VIEW_GAMEPAD_CAPACITY; slot++) {
        if (!_pad_connected[slot] && (probed_disconnected || now < _pad_next_probe_ms[slot])) {
            continue;
        }
        XINPUT_STATE state = {0};
        if (XInputGetState((DWORD)slot, &state) != ERROR_SUCCESS) {
            if (_pad_connected[slot]) {
                _pad_connected[slot] = false;
                view_on_gamepad_connected(&_view, slot, false);
            }
            // Calling XInputGetState on disconnected slots can stall ~15-40 ms on Windows.
            // Probe at most one disconnected slot per frame on a staggered schedule.
            probed_disconnected = true;
            _pad_next_probe_ms[slot] = now + 2000ull + (ULONGLONG)slot * 500ull;
            continue;
        }
        if (!_pad_connected[slot]) {
            _pad_connected[slot] = true;
            view_on_gamepad_connected(&_view, slot, true);
        }
        XINPUT_GAMEPAD *pad = &state.Gamepad;
        view_on_gamepad_axis(&_view, slot, VIEW_GAMEPAD_AXIS_LEFT_X, view_win_gamepad_axis(pad->sThumbLX, false));
        view_on_gamepad_axis(&_view, slot, VIEW_GAMEPAD_AXIS_LEFT_Y, view_win_gamepad_axis(pad->sThumbLY, true));
        view_on_gamepad_axis(&_view, slot, VIEW_GAMEPAD_AXIS_RIGHT_X, view_win_gamepad_axis(pad->sThumbRX, false));
        view_on_gamepad_axis(&_view, slot, VIEW_GAMEPAD_AXIS_RIGHT_Y, view_win_gamepad_axis(pad->sThumbRY, true));
        view_win_gamepad_button(slot, VIEW_GAMEPAD_BUTTON_SOUTH, pad->wButtons, XINPUT_GAMEPAD_A);
        view_win_gamepad_button(slot, VIEW_GAMEPAD_BUTTON_EAST, pad->wButtons, XINPUT_GAMEPAD_B);
        view_win_gamepad_button(slot, VIEW_GAMEPAD_BUTTON_WEST, pad->wButtons, XINPUT_GAMEPAD_X);
        view_win_gamepad_button(slot, VIEW_GAMEPAD_BUTTON_NORTH, pad->wButtons, XINPUT_GAMEPAD_Y);
        view_win_gamepad_button(slot, VIEW_GAMEPAD_BUTTON_LEFT_SHOULDER, pad->wButtons, XINPUT_GAMEPAD_LEFT_SHOULDER);
        view_win_gamepad_button(slot, VIEW_GAMEPAD_BUTTON_RIGHT_SHOULDER, pad->wButtons, XINPUT_GAMEPAD_RIGHT_SHOULDER);
        view_on_gamepad_button(&_view, slot, VIEW_GAMEPAD_BUTTON_LEFT_TRIGGER,
                               (f32)pad->bLeftTrigger / 255.0f,
                               pad->bLeftTrigger > XINPUT_GAMEPAD_TRIGGER_THRESHOLD);
        view_on_gamepad_button(&_view, slot, VIEW_GAMEPAD_BUTTON_RIGHT_TRIGGER,
                               (f32)pad->bRightTrigger / 255.0f,
                               pad->bRightTrigger > XINPUT_GAMEPAD_TRIGGER_THRESHOLD);
        view_win_gamepad_button(slot, VIEW_GAMEPAD_BUTTON_SELECT, pad->wButtons, XINPUT_GAMEPAD_BACK);
        view_win_gamepad_button(slot, VIEW_GAMEPAD_BUTTON_START, pad->wButtons, XINPUT_GAMEPAD_START);
        view_win_gamepad_button(slot, VIEW_GAMEPAD_BUTTON_LEFT_STICK, pad->wButtons, XINPUT_GAMEPAD_LEFT_THUMB);
        view_win_gamepad_button(slot, VIEW_GAMEPAD_BUTTON_RIGHT_STICK, pad->wButtons, XINPUT_GAMEPAD_RIGHT_THUMB);
        view_win_gamepad_button(slot, VIEW_GAMEPAD_BUTTON_DPAD_UP, pad->wButtons, XINPUT_GAMEPAD_DPAD_UP);
        view_win_gamepad_button(slot, VIEW_GAMEPAD_BUTTON_DPAD_DOWN, pad->wButtons, XINPUT_GAMEPAD_DPAD_DOWN);
        view_win_gamepad_button(slot, VIEW_GAMEPAD_BUTTON_DPAD_LEFT, pad->wButtons, XINPUT_GAMEPAD_DPAD_LEFT);
        view_win_gamepad_button(slot, VIEW_GAMEPAD_BUTTON_DPAD_RIGHT, pad->wButtons, XINPUT_GAMEPAD_DPAD_RIGHT);
        view_on_gamepad_button(&_view, slot, VIEW_GAMEPAD_BUTTON_HOME, 0.0f, false);
    }
}

static ns_bool view_win_render_frame(void) {
    if (!view_take_frame_request(&_view)) return false;
    view_win_timer_cancel();
    view_win_gamepad_poll();
    view_on_frame frame = (view_on_frame)_view.on_frame;
    if (frame) {
        frame(&_view);
        // Submit and present whatever the frame encoded, once.
        if (_view_win_frame_end) _view_win_frame_end();
    }
    view_complete_frame(&_view);
    return true;
}

ns_bool view_is_active(view *v) {
    return v && _hwnd && GetForegroundWindow() == _hwnd &&
           IsWindowVisible(_hwnd) && !IsIconic(_hwnd);
}

void view_platform_request_frame(view *v) {
    ns_unused(v);
    if (!_hwnd) return;
    if (_in_run_loop) PostMessageW(_hwnd, WM_NULL, 0, 0);
    else InvalidateRect(_hwnd, NULL, FALSE);
}

void view_platform_request_frame_after(view *v, i32 milliseconds) {
    if (!_hwnd) return;
    if (milliseconds <= 0) {
        view_request_frame(v, 1);
        return;
    }
    if (!_in_run_loop || _in_sizemove || !_frame_timer) {
        SetTimer(_hwnd, VIEW_FRAME_TIMER_ID, (UINT)milliseconds, NULL);
        return;
    }
    LARGE_INTEGER now_li = {0};
    QueryPerformanceCounter(&now_li);
    ULONGLONG now_qpc = (ULONGLONG)now_li.QuadPart;
    ULONGLONG delta = _qpc_freq.QuadPart > 0
        ? ((ULONGLONG)milliseconds * (ULONGLONG)_qpc_freq.QuadPart + 999ull) / 1000ull
        : (ULONGLONG)milliseconds;
    ULONGLONG deadline = now_qpc + delta;
    if (_frame_timer_armed && _frame_timer_deadline_qpc <= deadline) return;
    LARGE_INTEGER due;
    due.QuadPart = -(LONGLONG)milliseconds * 10000LL;
    if (SetWaitableTimer(_frame_timer, &due, 0, NULL, NULL, FALSE)) {
        _frame_timer_armed = true;
        _frame_timer_deadline_qpc = deadline;
    } else {
        SetTimer(_hwnd, VIEW_FRAME_TIMER_ID, (UINT)milliseconds, NULL);
    }
}

void view_platform_set_frame_per_second(view *v, i32 frames) {
    ns_unused(v);
    ns_unused(frames);
    if (_hwnd && _in_run_loop) PostMessageW(_hwnd, WM_NULL, 0, 0);
}

// Win32 virtual-key -> VIEW_KEY_* mapping (parallels view_osx_key_map).
static i32 view_win_key_map(WPARAM wparam, LPARAM lparam) {
    i32 vk = (i32)wparam;
    if (vk >= 'A' && vk <= 'Z') return VIEW_KEY_A + (vk - 'A');
    if (vk >= '0' && vk <= '9') return VIEW_KEY_0 + (vk - '0');
    if (vk >= VK_F1 && vk <= VK_F24) return VIEW_KEY_F1 + (vk - VK_F1);
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return VIEW_KEY_KP_0 + (vk - VK_NUMPAD0);
    ns_bool extended = (lparam & (1L << 24)) != 0;
    switch (vk) {
        case VK_SPACE: return VIEW_KEY_SPACE;
        case VK_RETURN: return VIEW_KEY_ENTER;
        case VK_TAB: return VIEW_KEY_TAB;
        case VK_BACK: return VIEW_KEY_BACKSPACE;
        case VK_ESCAPE: return VIEW_KEY_ESCAPE;
        case VK_DELETE: return VIEW_KEY_DELETE;
        case VK_INSERT: return VIEW_KEY_INSERT;
        case VK_LEFT: return VIEW_KEY_LEFT;
        case VK_RIGHT: return VIEW_KEY_RIGHT;
        case VK_UP: return VIEW_KEY_UP;
        case VK_DOWN: return VIEW_KEY_DOWN;
        case VK_HOME: return VIEW_KEY_HOME;
        case VK_END: return VIEW_KEY_END;
        case VK_PRIOR: return VIEW_KEY_PAGE_UP;
        case VK_NEXT: return VIEW_KEY_PAGE_DOWN;
        case VK_CAPITAL: return VIEW_KEY_CAPS_LOCK;
        case VK_SHIFT: {
            UINT sc = (UINT)((lparam >> 16) & 0xFF);
            UINT ex = MapVirtualKeyW(sc, MAPVK_VSC_TO_VK_EX);
            return ex == VK_RSHIFT ? VIEW_KEY_RIGHT_SHIFT : VIEW_KEY_LEFT_SHIFT;
        }
        case VK_LSHIFT: return VIEW_KEY_LEFT_SHIFT;
        case VK_RSHIFT: return VIEW_KEY_RIGHT_SHIFT;
        case VK_CONTROL: return extended ? VIEW_KEY_RIGHT_CONTROL : VIEW_KEY_LEFT_CONTROL;
        case VK_LCONTROL: return VIEW_KEY_LEFT_CONTROL;
        case VK_RCONTROL: return VIEW_KEY_RIGHT_CONTROL;
        case VK_MENU: return extended ? VIEW_KEY_RIGHT_ALT : VIEW_KEY_LEFT_ALT;
        case VK_LMENU: return VIEW_KEY_LEFT_ALT;
        case VK_RMENU: return VIEW_KEY_RIGHT_ALT;
        case VK_LWIN: return VIEW_KEY_LEFT_SUPER;
        case VK_RWIN: return VIEW_KEY_RIGHT_SUPER;
        case VK_MULTIPLY: return VIEW_KEY_KP_MULTIPLY;
        case VK_ADD: return VIEW_KEY_KP_ADD;
        case VK_SUBTRACT: return VIEW_KEY_KP_SUBTRACT;
        case VK_DECIMAL: return VIEW_KEY_KP_DECIMAL;
        case VK_DIVIDE: return VIEW_KEY_KP_DIVIDE;
        case VK_OEM_1: return VIEW_KEY_SEMICOLON;
        case VK_OEM_PLUS: return VIEW_KEY_EQUAL;
        case VK_OEM_COMMA: return VIEW_KEY_COMMA;
        case VK_OEM_MINUS: return VIEW_KEY_MINUS;
        case VK_OEM_PERIOD: return VIEW_KEY_PERIOD;
        case VK_OEM_2: return VIEW_KEY_SLASH;
        case VK_OEM_3: return VIEW_KEY_GRAVE_ACCENT;
        case VK_OEM_4: return VIEW_KEY_LEFT_BRACKET;
        case VK_OEM_5: return VIEW_KEY_BACKSLASH;
        case VK_OEM_6: return VIEW_KEY_RIGHT_BRACKET;
        case VK_OEM_7: return VIEW_KEY_APOSTROPHE;
        default: return -1;
    }
}

// The system cursor view_set_cursor asked for; WM_SETCURSOR shows it over the
// client area and leaves the frame's own resize cursors alone.
static LPCWSTR _cursor_id = (LPCWSTR)(uintptr_t)IDC_ARROW;

static LPCWSTR view_win_cursor_id(i32 cursor) {
    switch (cursor) {
        case VIEW_CURSOR_TEXT: return (LPCWSTR)(uintptr_t)IDC_IBEAM;
        case VIEW_CURSOR_POINTER: return (LPCWSTR)(uintptr_t)IDC_HAND;
        case VIEW_CURSOR_RESIZE_EW: return (LPCWSTR)(uintptr_t)IDC_SIZEWE;
        case VIEW_CURSOR_RESIZE_NS: return (LPCWSTR)(uintptr_t)IDC_SIZENS;
        case VIEW_CURSOR_RESIZE_NWSE: return (LPCWSTR)(uintptr_t)IDC_SIZENWSE;
        case VIEW_CURSOR_RESIZE_NESW: return (LPCWSTR)(uintptr_t)IDC_SIZENESW;
        case VIEW_CURSOR_MOVE: return (LPCWSTR)(uintptr_t)IDC_SIZEALL;
        default: return (LPCWSTR)(uintptr_t)IDC_ARROW;
    }
}

static LRESULT CALLBACK view_win_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    switch (msg) {
        case WM_NCCALCSIZE: {
            if (wparam == TRUE) {
                if (_fullscreen) return 0;
                NCCALCSIZE_PARAMS *params = (NCCALCSIZE_PARAMS *)lparam;
                UINT dpi = view_win_hwnd_dpi(hwnd);
                int pad = view_win_metric(SM_CXPADDEDBORDER, dpi);
                int frame_x = view_win_metric(SM_CXSIZEFRAME, dpi) + pad;
                int frame_y = view_win_metric(SM_CYSIZEFRAME, dpi) + pad;
                if (IsZoomed(hwnd)) {
                    params->rgrc[0].left += frame_x;
                    params->rgrc[0].right -= frame_x;
                    params->rgrc[0].top += frame_y;
                    params->rgrc[0].bottom -= frame_y;
                } else {
                    params->rgrc[0].left += frame_x;
                    params->rgrc[0].right -= frame_x;
                    params->rgrc[0].bottom -= frame_y;
                }
                return 0;
            }
            return DefWindowProcW(hwnd, msg, wparam, lparam);
        }
        case WM_NCHITTEST: {
            if (_fullscreen) return HTCLIENT;
            POINT spt = { GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam) };
            POINT cpt = spt;
            ScreenToClient(hwnd, &cpt);
            f64 ratio = _view.display_ratio > 0.0 ? _view.display_ratio : 1.0;
            if (!IsZoomed(hwnd)) {
                LRESULT def_hit = DefWindowProcW(hwnd, msg, wparam, lparam);
                if (def_hit == HTLEFT || def_hit == HTRIGHT || def_hit == HTBOTTOM ||
                    def_hit == HTBOTTOMLEFT || def_hit == HTBOTTOMRIGHT ||
                    def_hit == HTTOPLEFT || def_hit == HTTOPRIGHT) {
                    return def_hit;
                }
                RECT client;
                if (GetClientRect(hwnd, &client)) {
                    UINT dpi = view_win_hwnd_dpi(hwnd);
                    int pad = view_win_metric(SM_CXPADDEDBORDER, dpi);
                    int frame_x = view_win_metric(SM_CXSIZEFRAME, dpi) + pad;
                    int top_band = (int)(5.0 * ratio + 0.5);
                    if (top_band < 4) top_band = 4;
                    if (cpt.y >= 0 && cpt.y < top_band) {
                        if (cpt.x < frame_x) return HTTOPLEFT;
                        if (cpt.x >= client.right - frame_x) return HTTOPRIGHT;
                        return HTTOP;
                    }
                }
            }
            RECT client;
            if (!GetClientRect(hwnd, &client)) return HTCLIENT;
            f64 lw = (f64)(client.right - client.left) / ratio;
            f64 lx = (f64)cpt.x / ratio;
            f64 ly = (f64)cpt.y / ratio;
            f64 cap_h = view_win_caption_height();
            if (ly >= 0.0 && ly < cap_h && lx >= lw - VIEW_WIN_CAPTION_RIGHT_INSET && lx <= lw) {
                if (lx >= lw - VIEW_WIN_CAPTION_BTN_W) return HTCLOSE;
                if (lx >= lw - VIEW_WIN_CAPTION_BTN_W * 2.0) return HTMAXBUTTON;
                return HTMINBUTTON;
            }
            f64 tb_h = view_platform_titlebar_height(&_view);
            if (tb_h > 0.0 && ly >= 0.0 && ly < tb_h && lx >= 0.0 && lx < lw - VIEW_WIN_CAPTION_RIGHT_INSET) {
                if (!view_titlebar_is_no_drag(&_view, lx, ly)) return HTCAPTION;
            }
            return HTCLIENT;
        }
        case WM_NCMOUSEMOVE: {
            i32 btn = view_win_caption_btn_from_hit(wparam);
            if (btn != _caption_hover) {
                _caption_hover = btn;
                view_request_frame(&_view, 1);
            }
            if (btn != 0) {
                TRACKMOUSEEVENT tme = {0};
                tme.cbSize = sizeof(tme);
                tme.dwFlags = TME_NONCLIENT | TME_LEAVE;
                tme.hwndTrack = hwnd;
                TrackMouseEvent(&tme);
            }
            return DefWindowProcW(hwnd, msg, wparam, lparam);
        }
        case WM_NCMOUSELEAVE: {
            ns_bool changed = (_caption_hover != 0);
            _caption_hover = 0;
            if (!(GetKeyState(VK_LBUTTON) & 0x8000) && _caption_pressed != 0) {
                _caption_pressed = 0;
                changed = true;
            }
            if (changed) view_request_frame(&_view, 1);
            return 0;
        }
        case WM_NCLBUTTONDOWN: {
            i32 btn = view_win_caption_btn_from_hit(wparam);
            if (btn != 0) {
                _caption_pressed = btn;
                _caption_hover = btn;
                view_request_frame(&_view, 1);
                return 0;
            }
            return DefWindowProcW(hwnd, msg, wparam, lparam);
        }
        case WM_NCLBUTTONUP: {
            i32 btn = view_win_caption_btn_from_hit(wparam);
            if (btn != 0) {
                i32 was = _caption_pressed;
                _caption_pressed = 0;
                view_request_frame(&_view, 1);
                if (was == btn) {
                    if (btn == 1) PostMessageW(hwnd, WM_SYSCOMMAND, SC_MINIMIZE, 0);
                    else if (btn == 2) PostMessageW(hwnd, WM_SYSCOMMAND, IsZoomed(hwnd) ? SC_RESTORE : SC_MAXIMIZE, 0);
                    else if (btn == 3) PostMessageW(hwnd, WM_CLOSE, 0, 0);
                }
                return 0;
            }
            if (_caption_pressed != 0) {
                _caption_pressed = 0;
                view_request_frame(&_view, 1);
            }
            return DefWindowProcW(hwnd, msg, wparam, lparam);
        }
        case WM_NCRBUTTONUP: {
            if (wparam == HTCAPTION) {
                HMENU sys_menu = GetSystemMenu(hwnd, FALSE);
                if (sys_menu) {
                    BOOL zoomed = IsZoomed(hwnd);
                    EnableMenuItem(sys_menu, SC_RESTORE, MF_BYCOMMAND | (zoomed ? MF_ENABLED : MF_GRAYED));
                    EnableMenuItem(sys_menu, SC_MOVE, MF_BYCOMMAND | (zoomed ? MF_GRAYED : MF_ENABLED));
                    EnableMenuItem(sys_menu, SC_SIZE, MF_BYCOMMAND | (zoomed ? MF_GRAYED : MF_ENABLED));
                    EnableMenuItem(sys_menu, SC_MINIMIZE, MF_BYCOMMAND | MF_ENABLED);
                    EnableMenuItem(sys_menu, SC_MAXIMIZE, MF_BYCOMMAND | (zoomed ? MF_GRAYED : MF_ENABLED));
                    EnableMenuItem(sys_menu, SC_CLOSE, MF_BYCOMMAND | MF_ENABLED);
                    int cmd = TrackPopupMenu(sys_menu, TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RIGHTBUTTON | TPM_RETURNCMD,
                                             GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam), 0, hwnd, NULL);
                    if (cmd) PostMessageW(hwnd, WM_SYSCOMMAND, (WPARAM)cmd, 0);
                }
                return 0;
            }
            return DefWindowProcW(hwnd, msg, wparam, lparam);
        }
        case WM_NCACTIVATE:
            view_request_frame(&_view, 1);
            return DefWindowProcW(hwnd, msg, wparam, lparam);
        case WM_KILLFOCUS:
            if (_caption_hover != 0 || _caption_pressed != 0) {
                _caption_hover = 0;
                _caption_pressed = 0;
                view_request_frame(&_view, 1);
            }
            return 0;
        case WM_CAPTURECHANGED:
            if (_caption_pressed != 0) {
                _caption_pressed = 0;
                view_request_frame(&_view, 1);
            }
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_SETFOCUS:
            view_request_frame(&_view, 1);
            return 0;
        case WM_SETCURSOR:
            if (LOWORD(lparam) == HTCLIENT) {
                SetCursor(LoadCursorW(NULL, _cursor_id));
                return TRUE;
            }
            return DefWindowProcW(hwnd, msg, wparam, lparam);
        case WM_MOUSEMOVE: {
            if (_caption_hover != 0) {
                _caption_hover = 0;
                view_request_frame(&_view, 1);
            }
            f64 ratio = _view.display_ratio > 0.0 ? _view.display_ratio : 1.0;
            view_on_mouse_move(&_view, (f64)GET_X_LPARAM(lparam) / ratio, (f64)GET_Y_LPARAM(lparam) / ratio);
            return 0;
        }
        case WM_LBUTTONDOWN: {
            f64 ratio = _view.display_ratio > 0.0 ? _view.display_ratio : 1.0;
            view_on_mouse_move(&_view, (f64)GET_X_LPARAM(lparam) / ratio, (f64)GET_Y_LPARAM(lparam) / ratio);
            view_on_mouse_btn(&_view, VIEW_MOUSE_BUTTON_LEFT, VIEW_BUTTON_ACTION_PRESS);
            return 0;
        }
        case WM_LBUTTONUP:
            view_on_mouse_btn(&_view, VIEW_MOUSE_BUTTON_LEFT, VIEW_BUTTON_ACTION_RELEASE);
            return 0;
        case WM_RBUTTONDOWN:
            view_on_mouse_btn(&_view, VIEW_MOUSE_BUTTON_RIGHT, VIEW_BUTTON_ACTION_PRESS);
            return 0;
        case WM_RBUTTONUP:
            view_on_mouse_btn(&_view, VIEW_MOUSE_BUTTON_RIGHT, VIEW_BUTTON_ACTION_RELEASE);
            return 0;
        case WM_MBUTTONDOWN:
            view_on_mouse_btn(&_view, VIEW_MOUSE_BUTTON_MIDDLE, VIEW_BUTTON_ACTION_PRESS);
            return 0;
        case WM_MBUTTONUP:
            view_on_mouse_btn(&_view, VIEW_MOUSE_BUTTON_MIDDLE, VIEW_BUTTON_ACTION_RELEASE);
            return 0;
        case WM_MOUSEWHEEL:
            view_on_scroll(&_view, 0.0, ((f64)(i32)(i16)HIWORD(wparam) / (f64)WHEEL_DELTA) * VIEW_WIN_WHEEL_NOTCH_POINTS);
            return 0;
        case WM_MOUSEHWHEEL:
            view_on_scroll(&_view, ((f64)(i32)(i16)HIWORD(wparam) / (f64)WHEEL_DELTA) * VIEW_WIN_WHEEL_NOTCH_POINTS, 0.0);
            return 0;
        case WM_CHAR: {
            wchar_t ch = (wchar_t)wparam;
            if (ch >= 0xD800 && ch <= 0xDBFF) {
                _pending_high_surrogate = ch;
            } else if (ch >= 0xDC00 && ch <= 0xDFFF) {
                if (_pending_high_surrogate) {
                    u32 cp = 0x10000u + (((u32)(_pending_high_surrogate - 0xD800u)) << 10) + (u32)(ch - 0xDC00u);
                    _pending_high_surrogate = 0;
                    view_win_emit_codepoint(cp);
                }
            } else {
                _pending_high_surrogate = 0;
                view_win_emit_codepoint((u32)ch);
            }
            return 0;
        }
        case WM_UNICHAR:
            if (wparam == UNICODE_NOCHAR) return TRUE;
            view_win_emit_codepoint((u32)wparam);
            return FALSE;
        case WM_SYSKEYDOWN:
            if (wparam == VK_F4 && (lparam & (1L << 29))) {
                return DefWindowProcW(hwnd, msg, wparam, lparam);
            }
            // Fall through to deliver Alt shortcuts (Alt+W/E/B/Q, etc.).
        case WM_KEYDOWN: {
            // Bit 30 marks an OS repeat. view_take_key_repeat owns the cadence.
            if (lparam & (1L << 30)) return 0;
            i32 key = view_win_key_map(wparam, lparam);
            if (key >= 0) view_on_key_action(&_view, key, VIEW_BUTTON_ACTION_PRESS);
            return 0;
        }
        case WM_SYSKEYUP:
        case WM_KEYUP: {
            i32 key = view_win_key_map(wparam, lparam);
            if (key >= 0) view_on_key_action(&_view, key, VIEW_BUTTON_ACTION_RELEASE);
            return 0;
        }
        case WM_DPICHANGED: {
            UINT new_dpi = HIWORD(wparam);
            if (new_dpi > 0) _view.display_ratio = (f64)new_dpi / 96.0;
            RECT *suggested = (RECT *)lparam;
            // Fullscreen overlays are placed by monitor pixel bounds. Applying
            // the suggested logical window size can extend across monitors.
            if (suggested && !_fullscreen) {
                SetWindowPos(hwnd, NULL, suggested->left, suggested->top,
                             suggested->right - suggested->left,
                             suggested->bottom - suggested->top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
            }
            RECT client;
            if (GetClientRect(hwnd, &client)) {
                view_win_apply_size((i32)(client.right - client.left), (i32)(client.bottom - client.top));
            }
            return 0;
        }
        case WM_SIZE: {
            const i32 w = (i32)LOWORD(lparam);
            const i32 h = (i32)HIWORD(lparam);
            view_win_apply_size(w, h);
            return 0;
        }
        case WM_DISPLAYCHANGE:
            if (_view_win_display_change) _view_win_display_change();
            return DefWindowProcW(hwnd, msg, wparam, lparam);
        case WM_DEVICECHANGE:
            for (i32 slot = 0; slot < VIEW_GAMEPAD_CAPACITY; slot++) _pad_next_probe_ms[slot] = 0;
            return DefWindowProcW(hwnd, msg, wparam, lparam);
        case WM_ENTERSIZEMOVE:
            _in_sizemove = true;
            return 0;
        case WM_EXITSIZEMOVE:
            _in_sizemove = false;
            return 0;
        case WM_PAINT: {
            PAINTSTRUCT paint;
            BeginPaint(hwnd, &paint);
            if (!_in_run_loop || _in_sizemove) {
                view_win_render_frame();
            }
            EndPaint(hwnd, &paint);
            return 0;
        }
        case WM_TIMER:
            if (wparam == VIEW_FRAME_TIMER_ID) {
                KillTimer(hwnd, VIEW_FRAME_TIMER_ID);
                view_request_frame(&_view, 1);
                return 0;
            }
            return DefWindowProcW(hwnd, msg, wparam, lparam);
        case WM_CLOSE:
            if (_view_win_close_interceptor && _view_win_close_interceptor()) {
                return 0;
            }
            return DefWindowProcW(hwnd, msg, wparam, lparam);
        case WM_DESTROY: {
            view_win_timer_cancel();
            if (_frame_timer) {
                CloseHandle(_frame_timer);
                _frame_timer = NULL;
            }
            view_on_terminate terminate = (view_on_terminate)_view.on_terminate;
            if (terminate) terminate(&_view);
            _quit = true;
            PostQuitMessage(0);
            return 0;
        }
        default:
            return DefWindowProcW(hwnd, msg, wparam, lparam);
    }
}

static wchar_t *view_win_utf8_to_wide(const char *text) {
    if (!text) text = "";
    int len = MultiByteToWideChar(CP_UTF8, 0, text, -1, NULL, 0);
    if (len <= 0) return NULL;
    wchar_t *out = (wchar_t *)malloc((size_t)len * sizeof(wchar_t));
    if (!out) return NULL;
    MultiByteToWideChar(CP_UTF8, 0, text, -1, out, len);
    return out;
}

static ns_bool view_win_path_is_ico(const char *path) {
    if (!path) return false;
    size_t len = strlen(path);
    if (len < 4) return false;
    const char *ext = path + len - 4;
    return ext[0] == '.' &&
           (ext[1] == 'i' || ext[1] == 'I') &&
           (ext[2] == 'c' || ext[2] == 'C') &&
           (ext[3] == 'o' || ext[3] == 'O');
}

static HICON view_win_hicon_from_image_file(const char *path, int w, int h) {
    if (!path || !path[0] || w <= 0 || h <= 0) return NULL;
    wchar_t *wpath = view_win_utf8_to_wide(path);
    if (!wpath) return NULL;
    if (view_win_path_is_ico(path)) {
        HICON icon = (HICON)LoadImageW(NULL, wpath, IMAGE_ICON, w, h, LR_LOADFROMFILE | LR_DEFAULTCOLOR);
        free(wpath);
        return icon;
    }

    HRESULT co_hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    ns_bool need_uninit = (co_hr == S_OK || co_hr == S_FALSE);
    if (FAILED(co_hr) && co_hr != RPC_E_CHANGED_MODE) {
        free(wpath);
        return NULL;
    }

    HICON icon = NULL;
    IWICImagingFactory *factory = NULL;
    IWICBitmapDecoder *decoder = NULL;
    IWICBitmapFrameDecode *frame = NULL;
    IWICBitmapScaler *scaler = NULL;
    IWICFormatConverter *conv = NULL;

    if (SUCCEEDED(CoCreateInstance(&view_win_clsid_wic_factory, NULL, CLSCTX_INPROC_SERVER,
                                   &view_win_iid_wic_factory, (void **)&factory)) &&
        SUCCEEDED(IWICImagingFactory_CreateDecoderFromFilename(factory, wpath, NULL, GENERIC_READ,
                                                               WICDecodeMetadataCacheOnDemand, &decoder)) &&
        SUCCEEDED(IWICBitmapDecoder_GetFrame(decoder, 0, &frame)) &&
        SUCCEEDED(IWICImagingFactory_CreateBitmapScaler(factory, &scaler))) {
        HRESULT shr = IWICBitmapScaler_Initialize(scaler, (IWICBitmapSource *)frame, (UINT)w, (UINT)h,
                                                  WICBitmapInterpolationModeFant);
        if (FAILED(shr)) {
            shr = IWICBitmapScaler_Initialize(scaler, (IWICBitmapSource *)frame, (UINT)w, (UINT)h,
                                              WICBitmapInterpolationModeLinear);
        }
        if (SUCCEEDED(shr) &&
            SUCCEEDED(IWICImagingFactory_CreateFormatConverter(factory, &conv)) &&
            SUCCEEDED(IWICFormatConverter_Initialize(conv, (IWICBitmapSource *)scaler,
                                                     &view_win_wic_fmt_32bpp_bgra,
                                                     WICBitmapDitherTypeNone, NULL, 0.0,
                                                     WICBitmapPaletteTypeCustom))) {
            BITMAPINFO bi;
            memset(&bi, 0, sizeof(bi));
            bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bi.bmiHeader.biWidth = w;
            bi.bmiHeader.biHeight = -h;
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            bi.bmiHeader.biCompression = BI_RGB;
            void *bits = NULL;
            HDC hdc = GetDC(NULL);
            HBITMAP color_bmp = CreateDIBSection(hdc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
            if (hdc) ReleaseDC(NULL, hdc);
            if (color_bmp && bits) {
                if (SUCCEEDED(IWICFormatConverter_CopyPixels(conv, NULL, (UINT)w * 4u,
                                                             (UINT)w * (UINT)h * 4u, (BYTE *)bits))) {
                    size_t mask_bytes = (size_t)(((w + 15) / 16) * 2) * (size_t)h;
                    void *mask_bits = calloc(1, mask_bytes);
                    HBITMAP mask_bmp = mask_bits ? CreateBitmap(w, h, 1, 1, mask_bits) : NULL;
                    free(mask_bits);
                    if (mask_bmp) {
                        ICONINFO ii;
                        memset(&ii, 0, sizeof(ii));
                        ii.fIcon = TRUE;
                        ii.hbmMask = mask_bmp;
                        ii.hbmColor = color_bmp;
                        icon = CreateIconIndirect(&ii);
                        DeleteObject(mask_bmp);
                    }
                }
            }
            if (color_bmp) DeleteObject(color_bmp);
        }
    }

    if (conv) IWICFormatConverter_Release(conv);
    if (scaler) IWICBitmapScaler_Release(scaler);
    if (frame) IWICBitmapFrameDecode_Release(frame);
    if (decoder) IWICBitmapDecoder_Release(decoder);
    if (factory) IWICImagingFactory_Release(factory);
    if (need_uninit) CoUninitialize();
    free(wpath);
    return icon;
}

static void view_win_load_icons(void) {
    if (_icon_big || _icon_small) return;
    int big_w = GetSystemMetrics(SM_CXICON);
    int big_h = GetSystemMetrics(SM_CYICON);
    int sm_w = GetSystemMetrics(SM_CXSMICON);
    int sm_h = GetSystemMetrics(SM_CYSMICON);
    if (big_w <= 0) big_w = 32;
    if (big_h <= 0) big_h = 32;
    if (sm_w <= 0) sm_w = 16;
    if (sm_h <= 0) sm_h = 16;

    _icon_big = (HICON)LoadImageW(_hinstance, MAKEINTRESOURCEW(1), IMAGE_ICON, big_w, big_h, LR_DEFAULTCOLOR);
    _icon_small = (HICON)LoadImageW(_hinstance, MAKEINTRESOURCEW(1), IMAGE_ICON, sm_w, sm_h, LR_DEFAULTCOLOR);
    if (!_icon_big && !_icon_small) {
        const char *icon_path = getenv("NS_APP_ICON");
        if (icon_path && icon_path[0] != '\0') {
            _icon_big = view_win_hicon_from_image_file(icon_path, big_w, big_h);
            _icon_small = view_win_hicon_from_image_file(icon_path, sm_w, sm_h);
            _icon_big_owned = (_icon_big != NULL);
            _icon_small_owned = (_icon_small != NULL);
        }
    }
}

static view *view_win_create(const char *title, i32 width, i32 height) {
    view_win_dpi_init();
    view_win_timer_init();
    _hinstance = GetModuleHandleW(NULL);
    view_win_load_icons();

    WNDCLASSEXW wc = {0};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc = view_win_proc;
    wc.hInstance = _hinstance;
    wc.hIcon = _icon_big;
    wc.hIconSm = _icon_small;
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)(uintptr_t)IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(RGB(18, 18, 18));
    wc.lpszClassName = L"ns_view_window";
    RegisterClassExW(&wc);

    RECT rect = {0, 0, width, height};
    const DWORD style = WS_OVERLAPPEDWINDOW;
    AdjustWindowRect(&rect, style, FALSE);
    rect.top = 0;
    wchar_t *wtitle = view_win_utf8_to_wide(title);
    _hwnd = CreateWindowExW(0, wc.lpszClassName, wtitle ? wtitle : L"", style,
                            CW_USEDEFAULT, CW_USEDEFAULT,
                            rect.right - rect.left, rect.bottom - rect.top,
                            NULL, NULL, _hinstance, NULL);
    free(wtitle);
    if (!_hwnd) return ns_null;
    view_win_dwm_init();
    view_win_apply_dwm_frame(_hwnd, false);
    SetWindowPos(_hwnd, NULL, 0, 0, 0, 0,
                 SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    if (_icon_big) SendMessageW(_hwnd, WM_SETICON, ICON_BIG, (LPARAM)_icon_big);
    if (_icon_small) SendMessageW(_hwnd, WM_SETICON, ICON_SMALL, (LPARAM)_icon_small);

    f64 ratio = view_win_dpi_ratio(_hwnd);
    RECT client = {0, 0, width, height};
    GetClientRect(_hwnd, &client);
    i32 phys_w = (i32)(client.right - client.left);
    i32 phys_h = (i32)(client.bottom - client.top);
    if (phys_w <= 0) phys_w = width;
    if (phys_h <= 0) phys_h = height;

    _view.display_ratio = ratio;
    _view.ui_scale = 1.0;
    _view.framebuffer_width = phys_w;
    _view.framebuffer_height = phys_h;
    _view.width = (i32)((f64)phys_w / ratio + 0.5);
    _view.height = (i32)((f64)phys_h / ratio + 0.5);
    if (_view.width < 1) _view.width = 1;
    if (_view.height < 1) _view.height = 1;
    _view.title = view_keep_title(title);
    _view.native_window = (void *)_hwnd;

    ShowWindow(_hwnd, SW_SHOW);
    UpdateWindow(_hwnd);

    // Note: the event loop runs in view_run(), so the caller can attach
    // on_launch / on_frame / on_terminate callbacks first.
    return &_view;
}

view *view_create(const char *title, i32 width, i32 height) {
    return view_win_create(title, width, height);
}

view *view_create_no_title(const char *title, i32 width, i32 height) {
    return view_create(title, width, height);
}

void view_run(view *v) {
    if (!v || !_hwnd) return;

    view_on_launch launch = (view_on_launch)_view.on_launch;
    if (launch) launch(&_view);
    view_request_frame(&_view, 1);

    // Drain input before each render so high-polling-rate mice never starve
    // frames behind WM_PAINT. Idle on-demand apps sleep in WaitMessage().
    MSG message;
    _quit = false;
    _in_run_loop = true;
    while (!_quit) {
        while (PeekMessageW(&message, NULL, 0, 0, PM_REMOVE)) {
            if (message.message == WM_QUIT) {
                _quit = true;
                break;
            }
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        if (_quit) break;
        if (!view_win_render_frame() && !_quit) {
            if (_frame_timer && _frame_timer_armed) {
                DWORD wait = MsgWaitForMultipleObjects(1, &_frame_timer, FALSE, INFINITE, QS_ALLINPUT);
                if (wait == WAIT_OBJECT_0) {
                    view_win_timer_cancel();
                    view_request_frame(&_view, 1);
                }
            } else {
                WaitMessage();
            }
        }
    }
    _in_run_loop = false;
}

// Post the close the title bar's button posts, so the window delegate path and
// this one leave the message loop through the same code.
void view_platform_close(view *v) {
    ns_unused(v);
    if (_hwnd) PostMessage(_hwnd, WM_CLOSE, 0, 0);
    else _quit = true;
}

// The taskbar already shows the window title.
void view_platform_set_app_name(view *v, const char *name) {
    ns_unused(v);
    ns_unused(name);
}

void view_platform_set_cursor(view *v, i32 cursor) {
    ns_unused(v);
    _cursor_id = view_win_cursor_id(cursor);
    POINT at;
    RECT client;
    if (_hwnd && GetCursorPos(&at) && ScreenToClient(_hwnd, &at) && GetClientRect(_hwnd, &client) && PtInRect(&client, at)) {
        SetCursor(LoadCursorW(NULL, _cursor_id));
    }
}

void view_platform_set_title(view *v, const char *title) {
    ns_unused(v);
    if (_hwnd) {
        wchar_t *wtitle = view_win_utf8_to_wide(title);
        SetWindowTextW(_hwnd, wtitle ? wtitle : L"");
        free(wtitle);
    }
}

// Borderless monitor coverage, the Windows form of fullscreen. The previous
// style and placement are restored on the way out so the window returns to the
// size and position the title bar had.
static LONG_PTR _fullscreen_style;
static WINDOWPLACEMENT _fullscreen_placement;

void view_platform_set_fullscreen(view *v, ns_bool fullscreen) {
    ns_unused(v);
    if (!_hwnd) return;
    ns_bool want = fullscreen ? true : false;
    if (want == _fullscreen) return;
    _caption_hover = 0;
    _caption_pressed = 0;
    if (want) {
        _fullscreen_style = GetWindowLongPtr(_hwnd, GWL_STYLE);
        _fullscreen_placement.length = sizeof(_fullscreen_placement);
        if (!GetWindowPlacement(_hwnd, &_fullscreen_placement)) return;
        MONITORINFO monitor = {.cbSize = sizeof(monitor)};
        if (!GetMonitorInfo(MonitorFromWindow(_hwnd, MONITOR_DEFAULTTONEAREST), &monitor)) return;
        _fullscreen = true;
        view_win_apply_dwm_frame(_hwnd, true);
        SetWindowLongPtr(_hwnd, GWL_STYLE, _fullscreen_style & ~(WS_CAPTION | WS_THICKFRAME));
        SetWindowPos(_hwnd, HWND_TOP, monitor.rcMonitor.left, monitor.rcMonitor.top,
                     monitor.rcMonitor.right - monitor.rcMonitor.left,
                     monitor.rcMonitor.bottom - monitor.rcMonitor.top,
                     SWP_NOZORDER | SWP_FRAMECHANGED);
    } else {
        _fullscreen = false;
        SetWindowLongPtr(_hwnd, GWL_STYLE, _fullscreen_style);
        SetWindowPlacement(_hwnd, &_fullscreen_placement);
        view_win_apply_dwm_frame(_hwnd, false);
        SetWindowPos(_hwnd, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
    }
}

f64 view_platform_titlebar_height(view *v) {
    if (!v || v != &_view || !_hwnd || _fullscreen) return 0.0;
    return view_titlebar_requested_height();
}

f64 view_platform_titlebar_inset_left(view *v) {
    ns_unused(v);
    return 0.0;
}

f64 view_platform_titlebar_inset_right(view *v) {
    if (!v || v != &_view || !_hwnd || _fullscreen) return 0.0;
    return VIEW_WIN_CAPTION_RIGHT_INSET;
}

void view_platform_set_titlebar_height(view *v, f64 height) {
    if (!v || v != &_view || !_hwnd) return;
    if (height != _last_titlebar_h) {
        _last_titlebar_h = height;
        view_request_frame(&_view, 1);
    }
}

i32 view_platform_titlebar_hovered_button(view *v) {
    if (!v || v != &_view || !_hwnd || _fullscreen) return 0;
    return _caption_hover;
}

i32 view_platform_titlebar_pressed_button(view *v) {
    if (!v || v != &_view || !_hwnd || _fullscreen) return 0;
    return _caption_pressed;
}

void view_platform_window_minimize(view *v) {
    if (!v || v != &_view || !_hwnd) return;
    ShowWindow(_hwnd, SW_MINIMIZE);
}

void view_platform_window_toggle_maximize(view *v) {
    if (!v || v != &_view || !_hwnd) return;
    ShowWindow(_hwnd, IsZoomed(_hwnd) ? SW_RESTORE : SW_MAXIMIZE);
}

ns_bool view_platform_window_is_maximized(view *v) {
    if (!v || v != &_view || !_hwnd) return false;
    return IsZoomed(_hwnd) != 0;
}

ns_bool view_platform_window_is_fullscreen(view *v) {
    if (!v || v != &_view || !_hwnd) return false;
    return _fullscreen;
}

// view_capture_require is provided generically by view.c.

// ---- surface accessors for the DX12 backend --------------------------------

void *view_win_hwnd(void) { return (void *)_hwnd; }

void view_win_set_frame_end(void (*end)(void)) { _view_win_frame_end = end; }

void view_win_set_close_interceptor(ns_bool (*fn)(void)) { _view_win_close_interceptor = fn; }
void view_win_set_display_change(void (*fn)(void)) { _view_win_display_change = fn; }

int view_win_width(void) {
    RECT rect;
    if (_hwnd && GetClientRect(_hwnd, &rect)) return (int)(rect.right - rect.left);
    return _view.framebuffer_width;
}

int view_win_height(void) {
    RECT rect;
    if (_hwnd && GetClientRect(_hwnd, &rect)) return (int)(rect.bottom - rect.top);
    return _view.framebuffer_height;
}

// ---- clipboard -------------------------------------------------------------

static char *view_clipboard_result;

const char *view_get_clipboard(view *v) {
    ns_unused(v);
    if (!OpenClipboard(NULL)) return NULL;
    const char *result = NULL;
    HANDLE handle = GetClipboardData(CF_UNICODETEXT);
    if (handle) {
        const wchar_t *text = (const wchar_t *)GlobalLock(handle);
        if (text) {
            int len = WideCharToMultiByte(CP_UTF8, 0, text, -1, NULL, 0, NULL, NULL);
            if (len > 0) {
                view_clipboard_result = ns_realloc(view_clipboard_result, (size_t)len);
                if (view_clipboard_result) {
                    WideCharToMultiByte(CP_UTF8, 0, text, -1, view_clipboard_result, len, NULL, NULL);
                    result = view_clipboard_result;
                }
            }
            GlobalUnlock(handle);
        }
    }
    CloseClipboard();
    return result;
}

void view_set_clipboard(view *v, const char *text) {
    ns_unused(v);
    if (!text) text = "";
    int len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, NULL, 0);
    if (len <= 0) return;
    if (!OpenClipboard(NULL)) return;
    EmptyClipboard();
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, (SIZE_T)len * sizeof(wchar_t));
    if (mem) {
        wchar_t *dst = (wchar_t *)GlobalLock(mem);
        if (dst) {
            MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text, -1, dst, len);
            GlobalUnlock(mem);
            if (!SetClipboardData(CF_UNICODETEXT, mem)) GlobalFree(mem);
        } else {
            GlobalFree(mem);
        }
    }
    CloseClipboard();
}

#endif // NS_WIN
