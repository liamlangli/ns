// Win32 native window backend (Windows).
//
// Mirrors the control flow of view.osx.m: view_create() opens a window, runs the
// message loop, and drives the on_launch / on_frame / on_terminate callbacks
// stored on the view. Window events are translated into the view_on_* callbacks
// declared in view.h. The DX12 backend (gpu.dx12.c) reads the surface through the
// view_win_* helpers below.
#include "view.h"

#ifdef NS_WIN
#include <windows.h>
#include <windowsx.h>
#include <xinput.h>
#include <string.h>

typedef void (*view_on_launch)(view *);
typedef void (*view_on_frame)(view *);
typedef void (*view_on_terminate)(view *);

static view _view;
static HWND _hwnd;
static HINSTANCE _hinstance;
static ns_bool _quit;
#define VIEW_FRAME_TIMER_ID 1
// Desktop browsers on Windows map one WHEEL_DELTA notch to 100 CSS pixels.
// Scale notches to logical points so native matches web.
#define VIEW_WIN_WHEEL_NOTCH_POINTS 100.0
// The GPU backend's end of frame, registered by gpu.dx12.c: gpu links against
// view on Windows, so view cannot call into gpu directly.
static void (*_view_win_frame_end)(void);

static f32 view_win_gamepad_axis(SHORT value, ns_bool invert) {
    f32 normalized = value < 0 ? (f32)value / 32768.0f : (f32)value / 32767.0f;
    return invert ? -normalized : normalized;
}

static void view_win_gamepad_button(i32 slot, i32 button, WORD buttons, WORD mask) {
    ns_bool pressed = (buttons & mask) != 0;
    view_on_gamepad_button(&_view, slot, button, pressed ? 1.0f : 0.0f, pressed);
}

static void view_win_gamepad_poll(void) {
    for (i32 slot = 0; slot < VIEW_GAMEPAD_CAPACITY; slot++) {
        XINPUT_STATE state = {0};
        if (XInputGetState((DWORD)slot, &state) != ERROR_SUCCESS) {
            view_on_gamepad_connected(&_view, slot, false);
            continue;
        }
        XINPUT_GAMEPAD *pad = &state.Gamepad;
        view_on_gamepad_connected(&_view, slot, true);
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

ns_bool view_is_active(view *v) {
    return v && _hwnd && GetForegroundWindow() == _hwnd &&
           IsWindowVisible(_hwnd) && !IsIconic(_hwnd);
}

void view_platform_request_frame(view *v) {
    ns_unused(v);
    if (_hwnd) InvalidateRect(_hwnd, NULL, FALSE);
}

void view_platform_request_frame_after(view *v, i32 milliseconds) {
    ns_unused(v);
    if (_hwnd) SetTimer(_hwnd, VIEW_FRAME_TIMER_ID, (UINT)milliseconds, NULL);
}

void view_platform_set_frame_per_second(view *v, i32 frames) {
    ns_unused(v);
    ns_unused(frames);
}

// Win32 virtual-key -> VIEW_KEY_* mapping (parallels view_osx_key_map).
static i32 view_win_key_map(i32 vk) {
    if (vk >= 'A' && vk <= 'Z') return VIEW_KEY_A + (vk - 'A');
    if (vk >= '0' && vk <= '9') return VIEW_KEY_0 + (vk - '0');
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
        case VK_LSHIFT: case VK_SHIFT: return VIEW_KEY_LEFT_SHIFT;
        case VK_LCONTROL: case VK_CONTROL: return VIEW_KEY_LEFT_CONTROL;
        case VK_LMENU: case VK_MENU: return VIEW_KEY_LEFT_ALT;
        case VK_LWIN: return VIEW_KEY_LEFT_SUPER;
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
static LPCSTR _cursor_id = IDC_ARROW;

static LPCSTR view_win_cursor_id(i32 cursor) {
    switch (cursor) {
        case VIEW_CURSOR_TEXT: return IDC_IBEAM;
        case VIEW_CURSOR_POINTER: return IDC_HAND;
        case VIEW_CURSOR_RESIZE_EW: return IDC_SIZEWE;
        case VIEW_CURSOR_RESIZE_NS: return IDC_SIZENS;
        case VIEW_CURSOR_RESIZE_NWSE: return IDC_SIZENWSE;
        case VIEW_CURSOR_RESIZE_NESW: return IDC_SIZENESW;
        case VIEW_CURSOR_MOVE: return IDC_SIZEALL;
        default: return IDC_ARROW;
    }
}

static LRESULT CALLBACK view_win_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_SETFOCUS:
            view_request_frame(&_view, 1);
            return 0;
        case WM_SETCURSOR:
            if (LOWORD(lparam) == HTCLIENT) {
                SetCursor(LoadCursor(NULL, _cursor_id));
                return TRUE;
            }
            return DefWindowProc(hwnd, msg, wparam, lparam);
        case WM_MOUSEMOVE: {
            const i32 x = (i32)GET_X_LPARAM(lparam);
            const i32 y = (i32)GET_Y_LPARAM(lparam);
            view_on_mouse_move(&_view, (f64)x, (f64)y);
            return 0;
        }
        case WM_LBUTTONDOWN:
            view_on_mouse_move(&_view, (f64)GET_X_LPARAM(lparam), (f64)GET_Y_LPARAM(lparam));
            view_on_mouse_btn(&_view, VIEW_MOUSE_BUTTON_LEFT, VIEW_BUTTON_ACTION_PRESS);
            return 0;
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
        case WM_KEYDOWN: {
            // Bit 30 marks an OS repeat. view_take_key_repeat owns the cadence.
            if (lparam & (1L << 30)) return 0;
            i32 key = view_win_key_map((i32)wparam);
            if (key >= 0) view_on_key_action(&_view, key, VIEW_BUTTON_ACTION_PRESS);
            return 0;
        }
        case WM_KEYUP: {
            i32 key = view_win_key_map((i32)wparam);
            if (key >= 0) view_on_key_action(&_view, key, VIEW_BUTTON_ACTION_RELEASE);
            return 0;
        }
        case WM_SIZE: {
            const i32 w = (i32)LOWORD(lparam);
            const i32 h = (i32)HIWORD(lparam);
            view_on_resize(&_view, w, h);
            return 0;
        }
        case WM_PAINT: {
            PAINTSTRUCT paint;
            BeginPaint(hwnd, &paint);
            if (view_take_frame_request(&_view)) {
                view_win_gamepad_poll();
                view_on_frame frame = (view_on_frame)_view.on_frame;
                if (frame) {
                    frame(&_view);
                    // Submit and present whatever the frame encoded, once.
                    if (_view_win_frame_end) _view_win_frame_end();
                }
            }
            EndPaint(hwnd, &paint);
            view_complete_frame(&_view);
            return 0;
        }
        case WM_TIMER:
            if (wparam == VIEW_FRAME_TIMER_ID) {
                KillTimer(hwnd, VIEW_FRAME_TIMER_ID);
                view_request_frame(&_view, 1);
                return 0;
            }
            return DefWindowProc(hwnd, msg, wparam, lparam);
        case WM_DESTROY: {
            view_on_terminate terminate = (view_on_terminate)_view.on_terminate;
            if (terminate) terminate(&_view);
            _quit = true;
            PostQuitMessage(0);
            return 0;
        }
        default:
            return DefWindowProc(hwnd, msg, wparam, lparam);
    }
}

static view *view_win_create(const char *title, i32 width, i32 height) {
    _hinstance = GetModuleHandle(NULL);

    WNDCLASSEX wc = {0};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = view_win_proc;
    wc.hInstance = _hinstance;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.lpszClassName = "ns_view_window";
    RegisterClassEx(&wc);

    RECT rect = {0, 0, width, height};
    const DWORD style = WS_OVERLAPPEDWINDOW;
    AdjustWindowRect(&rect, style, FALSE);
    _hwnd = CreateWindowEx(0, wc.lpszClassName, title, style,
                           CW_USEDEFAULT, CW_USEDEFAULT,
                           rect.right - rect.left, rect.bottom - rect.top,
                           NULL, NULL, _hinstance, NULL);
    if (!_hwnd) return ns_null;

    _view.width = width;
    _view.height = height;
    _view.ui_scale = 1.0;
    _view.display_ratio = 1.0;
    _view.framebuffer_width = width;
    _view.framebuffer_height = height;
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

    // The message loop sleeps until input, resize, or animation work requests
    // another frame. WM_PAINT retains the previous swap-chain image otherwise.
    MSG message;
    _quit = false;
    while (!_quit && GetMessage(&message, NULL, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessage(&message);
    }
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
        SetCursor(LoadCursor(NULL, _cursor_id));
    }
}

void view_platform_set_title(view *v, const char *title) {
    ns_unused(v);
    if (_hwnd) SetWindowTextA(_hwnd, title ? title : "");
}

// Borderless monitor coverage, the Windows form of fullscreen. The previous
// style and placement are restored on the way out so the window returns to the
// size and position the title bar had.
static ns_bool _fullscreen;
static LONG_PTR _fullscreen_style;
static WINDOWPLACEMENT _fullscreen_placement;

void view_platform_set_fullscreen(view *v, ns_bool fullscreen) {
    ns_unused(v);
    if (!_hwnd) return;
    ns_bool want = fullscreen ? true : false;
    if (want == _fullscreen) return;
    if (want) {
        _fullscreen_style = GetWindowLongPtr(_hwnd, GWL_STYLE);
        _fullscreen_placement.length = sizeof(_fullscreen_placement);
        if (!GetWindowPlacement(_hwnd, &_fullscreen_placement)) return;
        MONITORINFO monitor = {.cbSize = sizeof(monitor)};
        if (!GetMonitorInfo(MonitorFromWindow(_hwnd, MONITOR_DEFAULTTONEAREST), &monitor)) return;
        SetWindowLongPtr(_hwnd, GWL_STYLE, _fullscreen_style & ~(WS_CAPTION | WS_THICKFRAME));
        SetWindowPos(_hwnd, HWND_TOP, monitor.rcMonitor.left, monitor.rcMonitor.top,
                     monitor.rcMonitor.right - monitor.rcMonitor.left,
                     monitor.rcMonitor.bottom - monitor.rcMonitor.top,
                     SWP_NOZORDER | SWP_FRAMECHANGED);
        _fullscreen = true;
    } else {
        SetWindowLongPtr(_hwnd, GWL_STYLE, _fullscreen_style);
        SetWindowPlacement(_hwnd, &_fullscreen_placement);
        SetWindowPos(_hwnd, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
        _fullscreen = false;
    }
}

// view_capture_require is provided generically by view.c.

// ---- surface accessors for the DX12 backend --------------------------------

void *view_win_hwnd(void) { return (void *)_hwnd; }

void view_win_set_frame_end(void (*end)(void)) { _view_win_frame_end = end; }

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
