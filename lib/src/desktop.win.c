// Windows native desktop backend using Windows Graphics Capture (WGC).
//
// Pure C (/TC /std:c11), zero C++/WinRT runtime dependency. Dynamically loads
// combase.dll, d3d11.dll, and dwmapi.dll so the module degrades cleanly
// (desktop_supported() == false) on older Windows or headless Wine.
//
// All WinRT/COM IIDs and vtable layouts verified against Windows SDK 10.0.26100.0:
//   - windows.graphics.capture.h / .idl
//   - windows.graphics.capture.interop.h
//   - windows.graphics.directx.direct3d11.interop.h
//   - windows.foundation.idl
#include "desktop.h"
#include "desktop_displays.h"
#include "gpu.h"

#ifdef NS_WIN

#define COBJMACROS
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <commdlg.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include "gpu_dx12_capture.h"
#include "ns_sdk_shaders.generated.h"
#include <dxgi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void *view_win_hwnd(void);
extern void view_win_set_close_interceptor(ns_bool (*fn)(void));
extern void view_win_set_display_change(void (*fn)(void));

// ---- Verified COM / WinRT GUIDs --------------------------------------------

static const GUID kIID_IGraphicsCaptureItemInterop =
    {0x3628e81b, 0x3cac, 0x4c60, {0xb7, 0xf4, 0x23, 0xce, 0x0e, 0x0c, 0x33, 0x56}};
static const GUID kIID_IDirect3DDxgiInterfaceAccess =
    {0xa9b3d012, 0x3df2, 0x4ee3, {0xb8, 0xd1, 0x86, 0x95, 0xf4, 0x57, 0xd3, 0xc1}};
static const GUID kIID_IClosable =
    {0x30d5a829, 0x7fa4, 0x4026, {0x83, 0xbb, 0xd7, 0x5b, 0xae, 0x4e, 0xa9, 0x9e}};
static const GUID kIID_IGraphicsCaptureItem =
    {0x79c3f95b, 0x31f7, 0x4ec2, {0xa4, 0x64, 0x63, 0x2e, 0xf5, 0xd3, 0x07, 0x60}};
static const GUID kIID_IDirect3D11CaptureFramePoolStatics2 =
    {0x589b103f, 0x6bbc, 0x5df5, {0xa9, 0x91, 0x02, 0xe2, 0x8b, 0x3b, 0x66, 0xd5}};
static const GUID kIID_IGraphicsCaptureSession2 =
    {0x2c39ae40, 0x7d2e, 0x5044, {0x80, 0x4e, 0x8b, 0x67, 0x99, 0xd4, 0xcf, 0x9e}};
static const GUID kIID_IGraphicsCaptureSession3 =
    {0xf2cdd966, 0x22ae, 0x5ea1, {0x95, 0x96, 0x3a, 0x28, 0x93, 0x44, 0xc3, 0xbe}};
static const GUID kIID_IGraphicsCaptureSessionStatics =
    {0x2224a540, 0x5974, 0x49aa, {0xb2, 0x32, 0x08, 0x82, 0x53, 0x6f, 0x4c, 0xb5}};
static const GUID kIID_IDirect3DDevice =
    {0xa37624ab, 0x8d5f, 0x4650, {0x9d, 0x3e, 0x9e, 0xae, 0x3d, 0x9b, 0xc6, 0x70}};
static const GUID kIID_IDXGIDevice =
    {0x54ec77fa, 0x1377, 0x44e6, {0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c}};
static const GUID kIID_ID3D11Device1 =
    {0xa04bfb29, 0x08ef, 0x43d6, {0xa4, 0x9c, 0xa9, 0xbd, 0xbd, 0xcb, 0xe6, 0x86}};
static const GUID kIID_ID3D11Texture2D =
    {0x6f15aaf2, 0xd208, 0x4e89, {0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c}};

// ---- Minimal WinRT / WGC C vtable definitions ------------------------------

typedef struct ns_hstring__ { int unused; } *ns_hstring;
typedef struct ns_hstring_header {
    union {
        PVOID reserved1;
        char reserved2[24];
    } reserved;
} ns_hstring_header;

typedef struct ns_size_int32 {
    int32_t width;
    int32_t height;
} ns_size_int32;

typedef struct ns_event_token {
    int64_t value;
} ns_event_token;

typedef struct ns_margins {
    int cxLeftWidth;
    int cxRightWidth;
    int cyTopHeight;
    int cyBottomHeight;
} ns_margins;

#define NS_DXGI_FORMAT_B8G8R8A8_UNORM 87
#define NS_DWMWA_EXTENDED_FRAME_BOUNDS 9
#define NS_DWMWA_CLOAKED 14
#define NS_RO_INIT_MULTITHREADED 1
#define DESKTOP_ACTION_TOGGLE 1

// IGraphicsCaptureItemInterop (inherits IUnknown)
typedef struct ns_capture_item_interop ns_capture_item_interop;
typedef struct ns_capture_item_interop_vtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(ns_capture_item_interop *, REFIID, void **);
    ULONG (STDMETHODCALLTYPE *AddRef)(ns_capture_item_interop *);
    ULONG (STDMETHODCALLTYPE *Release)(ns_capture_item_interop *);
    HRESULT (STDMETHODCALLTYPE *CreateForWindow)(ns_capture_item_interop *, HWND, REFIID, void **);
    HRESULT (STDMETHODCALLTYPE *CreateForMonitor)(ns_capture_item_interop *, HMONITOR, REFIID, void **);
} ns_capture_item_interop_vtbl;
struct ns_capture_item_interop { const ns_capture_item_interop_vtbl *lpVtbl; };

// IDirect3DDxgiInterfaceAccess (inherits IUnknown)
typedef struct ns_dxgi_access ns_dxgi_access;
typedef struct ns_dxgi_access_vtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(ns_dxgi_access *, REFIID, void **);
    ULONG (STDMETHODCALLTYPE *AddRef)(ns_dxgi_access *);
    ULONG (STDMETHODCALLTYPE *Release)(ns_dxgi_access *);
    HRESULT (STDMETHODCALLTYPE *GetInterface)(ns_dxgi_access *, REFIID, void **);
} ns_dxgi_access_vtbl;
struct ns_dxgi_access { const ns_dxgi_access_vtbl *lpVtbl; };

// IClosable (inherits IInspectable)
typedef struct ns_closable ns_closable;
typedef struct ns_closable_vtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(ns_closable *, REFIID, void **);
    ULONG (STDMETHODCALLTYPE *AddRef)(ns_closable *);
    ULONG (STDMETHODCALLTYPE *Release)(ns_closable *);
    HRESULT (STDMETHODCALLTYPE *GetIids)(ns_closable *, ULONG *, IID **);
    HRESULT (STDMETHODCALLTYPE *GetRuntimeClassName)(ns_closable *, ns_hstring *);
    HRESULT (STDMETHODCALLTYPE *GetTrustLevel)(ns_closable *, int *);
    HRESULT (STDMETHODCALLTYPE *Close)(ns_closable *);
} ns_closable_vtbl;
struct ns_closable { const ns_closable_vtbl *lpVtbl; };

// IGraphicsCaptureItem (inherits IInspectable)
typedef struct ns_capture_item ns_capture_item;
typedef struct ns_capture_item_vtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(ns_capture_item *, REFIID, void **);
    ULONG (STDMETHODCALLTYPE *AddRef)(ns_capture_item *);
    ULONG (STDMETHODCALLTYPE *Release)(ns_capture_item *);
    HRESULT (STDMETHODCALLTYPE *GetIids)(ns_capture_item *, ULONG *, IID **);
    HRESULT (STDMETHODCALLTYPE *GetRuntimeClassName)(ns_capture_item *, ns_hstring *);
    HRESULT (STDMETHODCALLTYPE *GetTrustLevel)(ns_capture_item *, int *);
    HRESULT (STDMETHODCALLTYPE *get_DisplayName)(ns_capture_item *, ns_hstring *);
    HRESULT (STDMETHODCALLTYPE *get_Size)(ns_capture_item *, ns_size_int32 *);
    HRESULT (STDMETHODCALLTYPE *add_Closed)(ns_capture_item *, void *, ns_event_token *);
    HRESULT (STDMETHODCALLTYPE *remove_Closed)(ns_capture_item *, ns_event_token);
} ns_capture_item_vtbl;
struct ns_capture_item { const ns_capture_item_vtbl *lpVtbl; };

// IDirect3D11CaptureFrame (inherits IInspectable)
typedef struct ns_capture_frame ns_capture_frame;
typedef struct ns_capture_frame_vtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(ns_capture_frame *, REFIID, void **);
    ULONG (STDMETHODCALLTYPE *AddRef)(ns_capture_frame *);
    ULONG (STDMETHODCALLTYPE *Release)(ns_capture_frame *);
    HRESULT (STDMETHODCALLTYPE *GetIids)(ns_capture_frame *, ULONG *, IID **);
    HRESULT (STDMETHODCALLTYPE *GetRuntimeClassName)(ns_capture_frame *, ns_hstring *);
    HRESULT (STDMETHODCALLTYPE *GetTrustLevel)(ns_capture_frame *, int *);
    HRESULT (STDMETHODCALLTYPE *get_Surface)(ns_capture_frame *, void **);
    HRESULT (STDMETHODCALLTYPE *get_SystemRelativeTime)(ns_capture_frame *, int64_t *);
    HRESULT (STDMETHODCALLTYPE *get_ContentSize)(ns_capture_frame *, ns_size_int32 *);
} ns_capture_frame_vtbl;
struct ns_capture_frame { const ns_capture_frame_vtbl *lpVtbl; };

// IGraphicsCaptureSession (inherits IInspectable)
typedef struct ns_capture_session ns_capture_session;
typedef struct ns_capture_session_vtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(ns_capture_session *, REFIID, void **);
    ULONG (STDMETHODCALLTYPE *AddRef)(ns_capture_session *);
    ULONG (STDMETHODCALLTYPE *Release)(ns_capture_session *);
    HRESULT (STDMETHODCALLTYPE *GetIids)(ns_capture_session *, ULONG *, IID **);
    HRESULT (STDMETHODCALLTYPE *GetRuntimeClassName)(ns_capture_session *, ns_hstring *);
    HRESULT (STDMETHODCALLTYPE *GetTrustLevel)(ns_capture_session *, int *);
    HRESULT (STDMETHODCALLTYPE *StartCapture)(ns_capture_session *);
} ns_capture_session_vtbl;
struct ns_capture_session { const ns_capture_session_vtbl *lpVtbl; };

// IGraphicsCaptureSession2 (inherits IInspectable)
typedef struct ns_capture_session2 ns_capture_session2;
typedef struct ns_capture_session2_vtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(ns_capture_session2 *, REFIID, void **);
    ULONG (STDMETHODCALLTYPE *AddRef)(ns_capture_session2 *);
    ULONG (STDMETHODCALLTYPE *Release)(ns_capture_session2 *);
    HRESULT (STDMETHODCALLTYPE *GetIids)(ns_capture_session2 *, ULONG *, IID **);
    HRESULT (STDMETHODCALLTYPE *GetRuntimeClassName)(ns_capture_session2 *, ns_hstring *);
    HRESULT (STDMETHODCALLTYPE *GetTrustLevel)(ns_capture_session2 *, int *);
    HRESULT (STDMETHODCALLTYPE *get_IsCursorCaptureEnabled)(ns_capture_session2 *, unsigned char *);
    HRESULT (STDMETHODCALLTYPE *put_IsCursorCaptureEnabled)(ns_capture_session2 *, unsigned char);
} ns_capture_session2_vtbl;
struct ns_capture_session2 { const ns_capture_session2_vtbl *lpVtbl; };

// IGraphicsCaptureSession3 (inherits IInspectable)
typedef struct ns_capture_session3 ns_capture_session3;
typedef struct ns_capture_session3_vtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(ns_capture_session3 *, REFIID, void **);
    ULONG (STDMETHODCALLTYPE *AddRef)(ns_capture_session3 *);
    ULONG (STDMETHODCALLTYPE *Release)(ns_capture_session3 *);
    HRESULT (STDMETHODCALLTYPE *GetIids)(ns_capture_session3 *, ULONG *, IID **);
    HRESULT (STDMETHODCALLTYPE *GetRuntimeClassName)(ns_capture_session3 *, ns_hstring *);
    HRESULT (STDMETHODCALLTYPE *GetTrustLevel)(ns_capture_session3 *, int *);
    HRESULT (STDMETHODCALLTYPE *get_IsBorderRequired)(ns_capture_session3 *, unsigned char *);
    HRESULT (STDMETHODCALLTYPE *put_IsBorderRequired)(ns_capture_session3 *, unsigned char);
} ns_capture_session3_vtbl;
struct ns_capture_session3 { const ns_capture_session3_vtbl *lpVtbl; };

// IGraphicsCaptureSessionStatics (inherits IInspectable)
typedef struct ns_capture_session_statics ns_capture_session_statics;
typedef struct ns_capture_session_statics_vtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(ns_capture_session_statics *, REFIID, void **);
    ULONG (STDMETHODCALLTYPE *AddRef)(ns_capture_session_statics *);
    ULONG (STDMETHODCALLTYPE *Release)(ns_capture_session_statics *);
    HRESULT (STDMETHODCALLTYPE *GetIids)(ns_capture_session_statics *, ULONG *, IID **);
    HRESULT (STDMETHODCALLTYPE *GetRuntimeClassName)(ns_capture_session_statics *, ns_hstring *);
    HRESULT (STDMETHODCALLTYPE *GetTrustLevel)(ns_capture_session_statics *, int *);
    HRESULT (STDMETHODCALLTYPE *IsSupported)(ns_capture_session_statics *, unsigned char *);
} ns_capture_session_statics_vtbl;
struct ns_capture_session_statics { const ns_capture_session_statics_vtbl *lpVtbl; };

// IDirect3D11CaptureFramePool (inherits IInspectable)
typedef struct ns_frame_pool ns_frame_pool;
typedef struct ns_frame_pool_vtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(ns_frame_pool *, REFIID, void **);
    ULONG (STDMETHODCALLTYPE *AddRef)(ns_frame_pool *);
    ULONG (STDMETHODCALLTYPE *Release)(ns_frame_pool *);
    HRESULT (STDMETHODCALLTYPE *GetIids)(ns_frame_pool *, ULONG *, IID **);
    HRESULT (STDMETHODCALLTYPE *GetRuntimeClassName)(ns_frame_pool *, ns_hstring *);
    HRESULT (STDMETHODCALLTYPE *GetTrustLevel)(ns_frame_pool *, int *);
    HRESULT (STDMETHODCALLTYPE *Recreate)(ns_frame_pool *, void *, int32_t, int32_t, ns_size_int32);
    HRESULT (STDMETHODCALLTYPE *TryGetNextFrame)(ns_frame_pool *, ns_capture_frame **);
    HRESULT (STDMETHODCALLTYPE *add_FrameArrived)(ns_frame_pool *, void *, ns_event_token *);
    HRESULT (STDMETHODCALLTYPE *remove_FrameArrived)(ns_frame_pool *, ns_event_token);
    HRESULT (STDMETHODCALLTYPE *CreateCaptureSession)(ns_frame_pool *, ns_capture_item *, ns_capture_session **);
    HRESULT (STDMETHODCALLTYPE *get_DispatcherQueue)(ns_frame_pool *, void **);
} ns_frame_pool_vtbl;
struct ns_frame_pool { const ns_frame_pool_vtbl *lpVtbl; };

// IDirect3D11CaptureFramePoolStatics2 (inherits IInspectable)
typedef struct ns_frame_pool_statics2 ns_frame_pool_statics2;
typedef struct ns_frame_pool_statics2_vtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(ns_frame_pool_statics2 *, REFIID, void **);
    ULONG (STDMETHODCALLTYPE *AddRef)(ns_frame_pool_statics2 *);
    ULONG (STDMETHODCALLTYPE *Release)(ns_frame_pool_statics2 *);
    HRESULT (STDMETHODCALLTYPE *GetIids)(ns_frame_pool_statics2 *, ULONG *, IID **);
    HRESULT (STDMETHODCALLTYPE *GetRuntimeClassName)(ns_frame_pool_statics2 *, ns_hstring *);
    HRESULT (STDMETHODCALLTYPE *GetTrustLevel)(ns_frame_pool_statics2 *, int *);
    HRESULT (STDMETHODCALLTYPE *CreateFreeThreaded)(ns_frame_pool_statics2 *, void *, int32_t, int32_t,
                                                    ns_size_int32, ns_frame_pool **);
} ns_frame_pool_statics2_vtbl;
struct ns_frame_pool_statics2 { const ns_frame_pool_statics2_vtbl *lpVtbl; };

// ---- Dynamic library function pointers -------------------------------------

typedef HRESULT (WINAPI *pfn_RoInitialize)(int initType);
typedef HRESULT (WINAPI *pfn_RoGetActivationFactory)(ns_hstring activatableClassId, REFIID iid, void **factory);
typedef HRESULT (WINAPI *pfn_WindowsCreateStringReference)(PCWSTR sourceString, UINT32 length,
                                                           ns_hstring_header *hstringHeader, ns_hstring *string);
typedef HRESULT (WINAPI *pfn_D3D11CreateDevice)(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT,
                                                const D3D_FEATURE_LEVEL *, UINT, UINT,
                                                ID3D11Device **, D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);
typedef HRESULT (WINAPI *pfn_CreateDirect3D11DeviceFromDXGIDevice)(IDXGIDevice *, IUnknown **);
typedef HRESULT (WINAPI *pfn_DwmGetWindowAttribute)(HWND, DWORD, PVOID, DWORD);
typedef HRESULT (WINAPI *pfn_DwmExtendFrameIntoClientArea)(HWND, const ns_margins *);
typedef HRESULT (WINAPI *pfn_CreateDXGIFactory1)(REFIID riid, void **ppFactory);

// ---- Module state ----------------------------------------------------------

#define DESKTOP_MAX_CAPTURES 64

typedef struct ns_win_window_entry {
    desktop_window info;
    char *title;
    char *path;
    char *key;
} ns_win_window_entry;

typedef struct ns_win_app_entry {
    char *name;
    char *path;
} ns_win_app_entry;

typedef struct ns_win_capture {
    u64 handle;
    HWND hwnd;
    // Worker-owned WGC / D3D11 resources:
    ns_capture_item *item;
    ns_frame_pool *pool;
    ns_capture_session *session;
    gpu_dx12_capture *bridge;
    ID3D11Texture2D *shared;
    ID3D11RenderTargetView *target;
    ID3D11Query *done;
    i32 shared_w, shared_h;
    ID3D11Texture2D *scale_src;
    ID3D11ShaderResourceView *scale_srv;
    UINT scale_w, scale_h;
    ns_bool pending, pending_cpu;
    i32 pending_w, pending_h;
    ID3D11Texture2D *staging;
    i32 staging_w;
    i32 staging_h;
    ns_size_int32 pool_size;
    i32 max_width;
    u64 min_interval_ms;
    u64 last_capture_ms;
    u8 *work_buf;
    size_t work_cap;
    // Lock-protected handoff. While frame_seq != uploaded_seq the
    // worker must not reuse the shared image or the ready CPU buffer.
    ns_bool shared_ready;
    ns_bool cpu_only;
    u8 *ready_buf;
    size_t ready_cap;
    i32 ready_w;
    i32 ready_h;
    u64 frame_seq;
    u64 uploaded_seq;
    // Main-thread-owned DX12 upload state:
    i32 logged_path;
    u8 *upload_buf;
    size_t upload_cap;
    u32 texture;
    i32 tex_w;
    i32 tex_h;
    // Shared status flags (protected by _cap_lock):
    i32 state;
    ns_bool paused;
    ns_bool closing;
    ns_bool used;
} ns_win_capture;

static struct {
    ns_bool init_tried;
    ns_bool wgc_ready;
    HMODULE combase;
    HMODULE d3d11_mod;
    HMODULE dxgi_mod;
    HMODULE dwmapi;
    pfn_RoInitialize RoInitialize;
    pfn_RoGetActivationFactory RoGetActivationFactory;
    pfn_WindowsCreateStringReference WindowsCreateStringReference;
    pfn_D3D11CreateDevice D3D11CreateDevice;
    pfn_CreateDirect3D11DeviceFromDXGIDevice CreateDirect3D11DeviceFromDXGIDevice;
    pfn_CreateDXGIFactory1 CreateDXGIFactory1;
    pfn_DwmGetWindowAttribute DwmGetWindowAttribute;
    pfn_DwmExtendFrameIntoClientArea DwmExtendFrameIntoClientArea;
    ID3D11Device *d3d_device;
    ID3D11DeviceContext *d3d_ctx;
    ID3D11Device1 *device1;
    ID3D11VertexShader *vs;
    ID3D11PixelShader *ps;
    ID3D11SamplerState *sampler;
    void *winrt_device;
    ns_capture_item_interop *item_interop;
    ns_frame_pool_statics2 *pool_statics;
} _wgc;

static ns_win_capture _captures[DESKTOP_MAX_CAPTURES];
static u64 _next_handle = 1;
static INIT_ONCE _cap_lock_once = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION _cap_lock;
static HANDLE _cap_thread;
static volatile LONG _cap_stop;

static ns_win_window_entry *_windows;
static i32 _window_count;
static i32 _refresh_state = 1;
static i32 _generation;

static ns_win_app_entry *_apps;
static i32 _app_count;

static char _last_error[512];
static char _picked_path[4096];

static view *_shortcut_view;
static HWND _shortcut_hwnd;
static i32 _pending_action;
static ns_bool _close_intercept;
static ns_bool _close_requested;

static ns_bool _overlay_saved;
static LONG_PTR _saved_style;
static LONG_PTR _saved_exstyle;
static RECT _saved_rect;
static ns_bool _overlay_transparent;
static ns_bool _overlay_passthrough;
static desktop_display *_displays;
static HWND *_mirrors;
static i32 _display_count;

// ---- Helpers ---------------------------------------------------------------

static void desktop_set_error(const char *msg) {
    if (!msg) msg = "";
    snprintf(_last_error, sizeof(_last_error), "%s", msg);
}

static char *desktop_wide_to_utf8(const wchar_t *wide) {
    if (!wide) {
        char *empty = (char *)malloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }
    int len = WideCharToMultiByte(CP_UTF8, 0, wide, -1, NULL, 0, NULL, NULL);
    if (len <= 0) return NULL;
    char *out = (char *)malloc((size_t)len);
    if (!out) return NULL;
    WideCharToMultiByte(CP_UTF8, 0, wide, -1, out, len, NULL, NULL);
    return out;
}

static wchar_t *desktop_utf8_to_wide(const char *utf8) {
    if (!utf8) utf8 = "";
    int len = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, NULL, 0);
    if (len <= 0) return NULL;
    wchar_t *out = (wchar_t *)malloc((size_t)len * sizeof(wchar_t));
    if (!out) return NULL;
    MultiByteToWideChar(CP_UTF8, 0, utf8, -1, out, len);
    return out;
}

static HRESULT desktop_get_factory(PCWSTR class_name, REFIID iid, void **out) {
    ns_hstring_header hdr;
    ns_hstring hstr = NULL;
    HRESULT hr = _wgc.WindowsCreateStringReference(class_name, (UINT32)wcslen(class_name), &hdr, &hstr);
    if (FAILED(hr)) return hr;
    return _wgc.RoGetActivationFactory(hstr, iid, out);
}

static void desktop_load_dwm(void) {
    if (_wgc.dwmapi) return;
    _wgc.dwmapi = LoadLibraryW(L"dwmapi.dll");
    if (!_wgc.dwmapi) return;
    _wgc.DwmGetWindowAttribute = (pfn_DwmGetWindowAttribute)(void *)
        GetProcAddress(_wgc.dwmapi, "DwmGetWindowAttribute");
    _wgc.DwmExtendFrameIntoClientArea = (pfn_DwmExtendFrameIntoClientArea)(void *)
        GetProcAddress(_wgc.dwmapi, "DwmExtendFrameIntoClientArea");
}

static ns_bool desktop_wgc_init(void) {
    if (_wgc.init_tried) return _wgc.wgc_ready;
    _wgc.init_tried = true;
    desktop_load_dwm();

    _wgc.combase = LoadLibraryW(L"combase.dll");
    _wgc.d3d11_mod = LoadLibraryW(L"d3d11.dll");
    if (!_wgc.combase || !_wgc.d3d11_mod) {
        desktop_set_error("Windows Graphics Capture runtime libraries not available");
        return false;
    }
    _wgc.RoInitialize = (pfn_RoInitialize)(void *)GetProcAddress(_wgc.combase, "RoInitialize");
    _wgc.RoGetActivationFactory = (pfn_RoGetActivationFactory)(void *)
        GetProcAddress(_wgc.combase, "RoGetActivationFactory");
    _wgc.WindowsCreateStringReference = (pfn_WindowsCreateStringReference)(void *)
        GetProcAddress(_wgc.combase, "WindowsCreateStringReference");
    _wgc.D3D11CreateDevice = (pfn_D3D11CreateDevice)(void *)
        GetProcAddress(_wgc.d3d11_mod, "D3D11CreateDevice");
    _wgc.CreateDirect3D11DeviceFromDXGIDevice = (pfn_CreateDirect3D11DeviceFromDXGIDevice)(void *)
        GetProcAddress(_wgc.d3d11_mod, "CreateDirect3D11DeviceFromDXGIDevice");
    if (!_wgc.RoInitialize || !_wgc.RoGetActivationFactory || !_wgc.WindowsCreateStringReference ||
        !_wgc.D3D11CreateDevice || !_wgc.CreateDirect3D11DeviceFromDXGIDevice) {
        desktop_set_error("Windows Graphics Capture requires Windows 10 1903 or later");
        return false;
    }

    HRESULT hr = _wgc.RoInitialize(NS_RO_INIT_MULTITHREADED);
    if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) {
        desktop_set_error("Failed to initialize Windows Runtime");
        return false;
    }

    ns_capture_session_statics *statics = NULL;
    hr = desktop_get_factory(L"Windows.Graphics.Capture.GraphicsCaptureSession",
                             &kIID_IGraphicsCaptureSessionStatics, (void **)&statics);
    if (FAILED(hr) || !statics) {
        desktop_set_error("Windows Graphics Capture is not supported on this host");
        return false;
    }
    unsigned char supported = 0;
    hr = statics->lpVtbl->IsSupported(statics, &supported);
    statics->lpVtbl->Release(statics);
    if (FAILED(hr) || !supported) {
        desktop_set_error("Windows Graphics Capture is not supported on this host");
        return false;
    }

    hr = desktop_get_factory(L"Windows.Graphics.Capture.GraphicsCaptureItem",
                             &kIID_IGraphicsCaptureItemInterop, (void **)&_wgc.item_interop);
    if (FAILED(hr) || !_wgc.item_interop) {
        desktop_set_error("Failed to acquire IGraphicsCaptureItemInterop");
        return false;
    }

    hr = desktop_get_factory(L"Windows.Graphics.Capture.Direct3D11CaptureFramePool",
                             &kIID_IDirect3D11CaptureFramePoolStatics2, (void **)&_wgc.pool_statics);
    if (FAILED(hr) || !_wgc.pool_statics) {
        desktop_set_error("Failed to acquire IDirect3D11CaptureFramePoolStatics2");
        return false;
    }

    // Prefer the exact hardware adapter chosen by gpu.dx12.c (or largest VRAM)
    // so dual-GPU AMD X3D + discrete RTX systems never capture on the iGPU.
    IDXGIAdapter1 *chosen_adapter = NULL;
    _wgc.dxgi_mod = LoadLibraryW(L"dxgi.dll");
    if (_wgc.dxgi_mod) {
        _wgc.CreateDXGIFactory1 = (pfn_CreateDXGIFactory1)(void *)
            GetProcAddress(_wgc.dxgi_mod, "CreateDXGIFactory1");
        if (_wgc.CreateDXGIFactory1) {
            static const GUID kIID_IDXGIFactory1 =
                {0x770aae78, 0xf26f, 0x4dba, {0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87}};
            IDXGIFactory1 *factory = NULL;
            if (SUCCEEDED(_wgc.CreateDXGIFactory1(&kIID_IDXGIFactory1, (void **)&factory)) && factory) {
                u32 want_lo = 0;
                i32 want_hi = 0;
                ns_bool match_luid = gpu_dx12_adapter_luid(&want_lo, &want_hi);
                SIZE_T best_vram = 0;
                for (UINT i = 0; ; i++) {
                    IDXGIAdapter1 *cand = NULL;
                    if (FAILED(factory->lpVtbl->EnumAdapters1(factory, i, &cand)) || !cand) break;
                    DXGI_ADAPTER_DESC1 desc = {0};
                    if (SUCCEEDED(cand->lpVtbl->GetDesc1(cand, &desc)) &&
                        !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
                        if (match_luid &&
                            (u32)desc.AdapterLuid.LowPart == want_lo &&
                            (i32)desc.AdapterLuid.HighPart == want_hi) {
                            if (chosen_adapter) chosen_adapter->lpVtbl->Release(chosen_adapter);
                            chosen_adapter = cand;
                            cand = NULL;
                            break;
                        }
                        if (!chosen_adapter || desc.DedicatedVideoMemory > best_vram) {
                            if (chosen_adapter) chosen_adapter->lpVtbl->Release(chosen_adapter);
                            chosen_adapter = cand;
                            best_vram = desc.DedicatedVideoMemory;
                            cand = NULL;
                        }
                    }
                    if (cand) cand->lpVtbl->Release(cand);
                }
                factory->lpVtbl->Release(factory);
            }
        }
    }

    D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    D3D_FEATURE_LEVEL chosen = D3D_FEATURE_LEVEL_11_0;
    if (chosen_adapter) {
        hr = _wgc.D3D11CreateDevice((IDXGIAdapter *)chosen_adapter, D3D_DRIVER_TYPE_UNKNOWN, NULL,
                                    D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                    levels, 2, D3D11_SDK_VERSION,
                                    &_wgc.d3d_device, &chosen, &_wgc.d3d_ctx);
        chosen_adapter->lpVtbl->Release(chosen_adapter);
        chosen_adapter = NULL;
    } else {
        hr = E_FAIL;
    }
    if (FAILED(hr)) {
        hr = _wgc.D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL,
                                    D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                    levels, 2, D3D11_SDK_VERSION,
                                    &_wgc.d3d_device, &chosen, &_wgc.d3d_ctx);
    }
    if (FAILED(hr)) {
        hr = _wgc.D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL,
                                    D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                    levels, 2, D3D11_SDK_VERSION,
                                    &_wgc.d3d_device, &chosen, &_wgc.d3d_ctx);
    }
    if (FAILED(hr) || !_wgc.d3d_device || !_wgc.d3d_ctx) {
        desktop_set_error("Failed to create D3D11 device for capture");
        return false;
    }

    const char *force_cpu = getenv("NS_WGC_CPU");
    if (!force_cpu || force_cpu[0] != '1') {
        ID3D11Device_QueryInterface(_wgc.d3d_device, &kIID_ID3D11Device1, (void **)&_wgc.device1);
    }
    IDXGIDevice *dxgi = NULL;
    hr = _wgc.d3d_device->lpVtbl->QueryInterface(_wgc.d3d_device, &kIID_IDXGIDevice, (void **)&dxgi);
    if (FAILED(hr) || !dxgi) {
        desktop_set_error("Failed to query IDXGIDevice");
        return false;
    }
    IUnknown *inspectable = NULL;
    hr = _wgc.CreateDirect3D11DeviceFromDXGIDevice(dxgi, &inspectable);
    dxgi->lpVtbl->Release(dxgi);
    if (FAILED(hr) || !inspectable) {
        desktop_set_error("Failed to wrap D3D11 device for WinRT");
        return false;
    }
    hr = inspectable->lpVtbl->QueryInterface(inspectable, &kIID_IDirect3DDevice, &_wgc.winrt_device);
    inspectable->lpVtbl->Release(inspectable);
    if (FAILED(hr) || !_wgc.winrt_device) {
        desktop_set_error("Failed to acquire IDirect3DDevice");
        return false;
    }

    _wgc.wgc_ready = true;
    return true;
}

static void desktop_close_winrt(IUnknown *obj) {
    if (!obj) return;
    ns_closable *closable = NULL;
    if (SUCCEEDED(obj->lpVtbl->QueryInterface(obj, &kIID_IClosable, (void **)&closable)) && closable) {
        closable->lpVtbl->Close(closable);
        closable->lpVtbl->Release(closable);
    }
}

// ---- Capabilities / Permissions --------------------------------------------

ns_bool desktop_supported(void) {
    return desktop_wgc_init();
}

ns_bool desktop_permission(void) {
    return desktop_wgc_init();
}

ns_bool desktop_request_permission(void) {
    return desktop_wgc_init();
}

ns_bool desktop_accessibility(ns_bool request) {
    ns_unused(request);
    return true;
}

// ---- Window Enumeration ----------------------------------------------------

static void desktop_free_windows(void) {
    for (i32 i = 0; i < _window_count; i++) {
        free(_windows[i].title);
        free(_windows[i].path);
        free(_windows[i].key);
    }
    free(_windows);
    _windows = NULL;
    _window_count = 0;
}

static ns_bool desktop_is_shell_class(const wchar_t *cls) {
    static const wchar_t *const skip[] = {
        L"Shell_TrayWnd",
        L"Shell_SecondaryTrayWnd",
        L"Progman",
        L"WorkerW",
        L"Windows.UI.Core.CoreWindow",
        L"DummyDWMListenerWindow",
        L"EdgeUiInputTopWndClass",
        L"ApplicationManager_DesktopShellWindow",
    };
    for (size_t i = 0; i < sizeof(skip) / sizeof(skip[0]); i++) {
        if (wcscmp(cls, skip[i]) == 0) return true;
    }
    return false;
}

typedef struct enum_ctx {
    ns_win_window_entry *list;
    i32 count;
    i32 cap;
    DWORD self_pid;
    HWND self_hwnd;
} enum_ctx;

static BOOL CALLBACK desktop_enum_proc(HWND hwnd, LPARAM lparam) {
    enum_ctx *ctx = (enum_ctx *)lparam;
    if (hwnd == ctx->self_hwnd || !IsWindowVisible(hwnd)) return TRUE;
    if (!IsWindowEnabled(hwnd)) return TRUE;

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || pid == ctx->self_pid) return TRUE;

    LONG_PTR exstyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((exstyle & WS_EX_TOOLWINDOW) && !(exstyle & WS_EX_APPWINDOW)) return TRUE;

    if (_wgc.DwmGetWindowAttribute) {
        DWORD cloaked = 0;
        if (SUCCEEDED(_wgc.DwmGetWindowAttribute(hwnd, NS_DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) {
            return TRUE;
        }
    }

    wchar_t cls[256] = {0};
    GetClassNameW(hwnd, cls, 256);
    if (desktop_is_shell_class(cls)) return TRUE;

    ns_bool iconic = IsIconic(hwnd) != 0;
    RECT rc = {0};
    if (!iconic) {
        if (!(_wgc.DwmGetWindowAttribute &&
              SUCCEEDED(_wgc.DwmGetWindowAttribute(hwnd, NS_DWMWA_EXTENDED_FRAME_BOUNDS, &rc, sizeof(rc))))) {
            if (!GetWindowRect(hwnd, &rc)) return TRUE;
        }
    }
    i32 width = iconic ? 0 : (i32)(rc.right - rc.left);
    i32 height = iconic ? 0 : (i32)(rc.bottom - rc.top);
    if (!iconic && (width < 160 || height < 44)) return TRUE;

    wchar_t wtitle[512] = {0};
    GetWindowTextW(hwnd, wtitle, 512);
    wchar_t wpath[MAX_PATH * 2] = {0};
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (proc) {
        DWORD plen = (DWORD)(sizeof(wpath) / sizeof(wpath[0]));
        QueryFullProcessImageNameW(proc, 0, wpath, &plen);
        CloseHandle(proc);
    }
    if (!wtitle[0] && !wpath[0]) return TRUE;

    if (ctx->count >= ctx->cap) {
        i32 ncap = ctx->cap ? ctx->cap * 2 : 32;
        ns_win_window_entry *grown = (ns_win_window_entry *)realloc(ctx->list, (size_t)ncap * sizeof(*grown));
        if (!grown) return FALSE;
        ctx->list = grown;
        ctx->cap = ncap;
    }

    char *title = desktop_wide_to_utf8(wtitle[0] ? wtitle : L"Window");
    char *path = desktop_wide_to_utf8(wpath);
    size_t klen = strlen(path ? path : "") + 1 + strlen(title ? title : "") + 1;
    char *key = (char *)malloc(klen);
    if (key) snprintf(key, klen, "%s\t%s", path ? path : "", title ? title : "");

    ns_win_window_entry *e = &ctx->list[ctx->count++];
    e->info.id = (u64)(uintptr_t)hwnd;
    e->info.pid = (i32)pid;
    e->info.width = width;
    e->info.height = height;
    e->info.flags = iconic ? 2 : 1;
    e->title = title;
    e->path = path;
    e->key = key;
    return TRUE;
}

void desktop_refresh(void) {
    desktop_load_dwm();
    if (!desktop_wgc_init()) {
        _refresh_state = -1;
        return;
    }
    enum_ctx ctx = {0};
    ctx.self_pid = GetCurrentProcessId();
    ctx.self_hwnd = (HWND)view_win_hwnd();
    EnumWindows(desktop_enum_proc, (LPARAM)&ctx);
    desktop_free_windows();
    _windows = ctx.list;
    _window_count = ctx.count;
    _generation++;
    _refresh_state = 1;
    desktop_set_error("");
}

i32 desktop_status(void) { return _refresh_state; }
i32 desktop_generation(void) { return _generation; }
i32 desktop_window_count(void) { return _window_count; }

desktop_window *desktop_window_at(i32 index) {
    static desktop_window empty;
    if (index < 0 || index >= _window_count) {
        memset(&empty, 0, sizeof(empty));
        return &empty;
    }
    return &_windows[index].info;
}

const char *desktop_window_title(i32 index) {
    return (index >= 0 && index < _window_count && _windows[index].title) ? _windows[index].title : "";
}

const char *desktop_window_key(i32 index) {
    return (index >= 0 && index < _window_count && _windows[index].key) ? _windows[index].key : "";
}

const char *desktop_window_path(i32 index) {
    return (index >= 0 && index < _window_count && _windows[index].path) ? _windows[index].path : "";
}

// ---- WGC Capture (async worker thread) -------------------------------------

static BOOL CALLBACK desktop_cap_lock_init(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    ns_unused(once); ns_unused(param); ns_unused(ctx);
    InitializeCriticalSection(&_cap_lock);
    return TRUE;
}

static void desktop_cap_lock_ensure(void) {
    InitOnceExecuteOnce(&_cap_lock_once, desktop_cap_lock_init, NULL, NULL);
}

static ns_win_capture *desktop_find_capture(u64 handle) {
    if (handle == 0) return NULL;
    desktop_cap_lock_ensure();
    ns_win_capture *cap = NULL;
    EnterCriticalSection(&_cap_lock);
    for (i32 i = 0; i < DESKTOP_MAX_CAPTURES; i++) {
        if (_captures[i].used && !_captures[i].closing && _captures[i].handle == handle) {
            cap = &_captures[i];
            break;
        }
    }
    LeaveCriticalSection(&_cap_lock);
    return cap;
}

// The capture context belongs to this one worker. Reuse the SDK blit shader
// and pipeline across windows, including high-DPI windows wider than the cap.
static ns_bool desktop_scale_init(void) {
    static ns_bool tried;
    if (tried) return _wgc.sampler != NULL;
    tried = true;
    // Already imported by the DX12 backend.
    HMODULE compiler = GetModuleHandleW(L"d3dcompiler_47.dll");
    if (!compiler) return false;
    pD3DCompile compile = (pD3DCompile)(void *)GetProcAddress(compiler, "D3DCompile");
    ID3DBlob *vs = NULL, *ps = NULL;
    ID3D11Device *dev = _wgc.d3d_device;
    D3D11_SAMPLER_DESC sampler = {0};
    sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sampler.MaxAnisotropy = 1;
    if (compile &&
        SUCCEEDED(compile(sdk_blit_hlsl_vs, strlen(sdk_blit_hlsl_vs), NULL, NULL, NULL,
                          "vs_blit", "vs_5_0", 0, 0, &vs, NULL)) &&
        SUCCEEDED(compile(sdk_blit_hlsl_fs, strlen(sdk_blit_hlsl_fs), NULL, NULL, NULL,
                          "fs_blit", "ps_5_0", 0, 0, &ps, NULL)) &&
        SUCCEEDED(ID3D11Device_CreateVertexShader(dev, vs->lpVtbl->GetBufferPointer(vs),
                  vs->lpVtbl->GetBufferSize(vs), NULL, &_wgc.vs)) &&
        SUCCEEDED(ID3D11Device_CreatePixelShader(dev, ps->lpVtbl->GetBufferPointer(ps),
                  ps->lpVtbl->GetBufferSize(ps), NULL, &_wgc.ps))) {
        ID3D11Device_CreateSamplerState(dev, &sampler, &_wgc.sampler);
    }
    if (vs) vs->lpVtbl->Release(vs);
    if (ps) ps->lpVtbl->Release(ps);
    return _wgc.sampler != NULL;
}

static void desktop_scale_release(ns_win_capture *cap) {
    if (cap->scale_srv) ID3D11ShaderResourceView_Release(cap->scale_srv);
    if (cap->scale_src) ID3D11Texture2D_Release(cap->scale_src);
    cap->scale_srv = NULL;
    cap->scale_src = NULL;
}

static void desktop_shared_release(ns_win_capture *cap) {
    desktop_scale_release(cap);
    if (cap->target) ID3D11RenderTargetView_Release(cap->target);
    if (cap->shared) ID3D11Texture2D_Release(cap->shared);
    if (cap->done) ID3D11Query_Release(cap->done);
    cap->target = NULL;
    cap->shared = NULL;
    cap->done = NULL;
    cap->pending = false;
}

static ns_bool desktop_shared_prepare(ns_win_capture *cap, i32 w, i32 h) {
    if (cap->shared && cap->shared_w == w && cap->shared_h == h) return true;
    desktop_shared_release(cap);
    HANDLE handle = gpu_dx12_capture_resize(cap->bridge, w, h);
    if (!handle) return false;
    HRESULT hr = ID3D11Device1_OpenSharedResource1(_wgc.device1, handle, &kIID_ID3D11Texture2D,
                                                   (void **)&cap->shared);
    CloseHandle(handle);
    if (FAILED(hr)) return false;
    D3D11_QUERY_DESC query = {D3D11_QUERY_EVENT, 0};
    if (FAILED(ID3D11Device_CreateQuery(_wgc.d3d_device, &query, &cap->done))) return false;
    cap->shared_w = w;
    cap->shared_h = h;
    return true;
}

// Cache a shader-readable copy per window only for copy-only WGC surfaces.
static ID3D11ShaderResourceView *desktop_scale_source(ns_win_capture *cap, ID3D11Texture2D *src,
                                                     D3D11_TEXTURE2D_DESC desc) {
    ID3D11ShaderResourceView *srv = NULL;
    if ((desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) &&
        SUCCEEDED(ID3D11Device_CreateShaderResourceView(_wgc.d3d_device,
                  (ID3D11Resource *)src, NULL, &srv))) return srv;
    if (!cap->scale_srv || cap->scale_w != desc.Width || cap->scale_h != desc.Height) {
        desktop_scale_release(cap);
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        desc.CPUAccessFlags = 0;
        desc.MiscFlags = 0;
        if (FAILED(ID3D11Device_CreateTexture2D(_wgc.d3d_device, &desc, NULL, &cap->scale_src)) ||
            FAILED(ID3D11Device_CreateShaderResourceView(_wgc.d3d_device,
                   (ID3D11Resource *)cap->scale_src, NULL, &cap->scale_srv))) return NULL;
        cap->scale_w = desc.Width;
        cap->scale_h = desc.Height;
    }
    ID3D11DeviceContext_CopyResource(_wgc.d3d_ctx, (ID3D11Resource *)cap->scale_src, (ID3D11Resource *)src);
    ID3D11ShaderResourceView_AddRef(cap->scale_srv);
    return cap->scale_srv;
}

static ns_bool desktop_shared_submit(ns_win_capture *cap, ID3D11Texture2D *src,
                                     D3D11_TEXTURE2D_DESC desc, i32 out_w, i32 out_h) {
    if (!desktop_shared_prepare(cap, out_w, out_h)) return false;
    ID3D11DeviceContext *ctx = _wgc.d3d_ctx;
    if (desc.Width == (UINT)out_w && desc.Height == (UINT)out_h) {
        ID3D11DeviceContext_CopyResource(ctx, (ID3D11Resource *)cap->shared, (ID3D11Resource *)src);
    } else {
        if (!desktop_scale_init()) return false;
        if (!cap->target && FAILED(ID3D11Device_CreateRenderTargetView(_wgc.d3d_device,
                (ID3D11Resource *)cap->shared, NULL, &cap->target))) return false;
        ID3D11ShaderResourceView *srv = desktop_scale_source(cap, src, desc);
        if (!srv) return false;
        D3D11_VIEWPORT vp = {0, 0, (FLOAT)out_w, (FLOAT)out_h, 0, 1};
        ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
        ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &cap->target, NULL);
        ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ID3D11DeviceContext_VSSetShader(ctx, _wgc.vs, NULL, 0);
        ID3D11DeviceContext_PSSetShader(ctx, _wgc.ps, NULL, 0);
        ID3D11DeviceContext_PSSetSamplers(ctx, 1, 1, &_wgc.sampler);
        ID3D11DeviceContext_PSSetShaderResources(ctx, 1, 1, &srv);
        ID3D11DeviceContext_Draw(ctx, 3, 0);
        ID3D11ShaderResourceView *empty = NULL;
        ID3D11DeviceContext_PSSetShaderResources(ctx, 1, 1, &empty);
        ID3D11DeviceContext_OMSetRenderTargets(ctx, 0, NULL, NULL);
        ID3D11ShaderResourceView_Release(srv);
    }
    ID3D11DeviceContext_End(ctx, (ID3D11Asynchronous *)cap->done);
    cap->pending = true;
    return true;
}

static void desktop_publish_frame(ns_win_capture *cap, ns_bool shared) {
    EnterCriticalSection(&_cap_lock);
    if (!shared) {
        u8 *tmp_buf = cap->ready_buf;
        size_t tmp_cap = cap->ready_cap;
        cap->ready_buf = cap->work_buf;
        cap->ready_cap = cap->work_cap;
        cap->work_buf = tmp_buf;
        cap->work_cap = tmp_cap;
    }
    cap->ready_w = cap->pending_w;
    cap->ready_h = cap->pending_h;
    cap->shared_ready = shared;
    cap->state = 1;
    cap->frame_seq++;
    LeaveCriticalSection(&_cap_lock);
}

// Poll without flushing or blocking. Publish only after the D3D11 copy
// completes, then leave the image alone until DX12 has consumed it.
static void desktop_shared_poll(ns_win_capture *cap) {
    HRESULT hr = ID3D11DeviceContext_GetData(_wgc.d3d_ctx, (ID3D11Asynchronous *)cap->done,
                                              NULL, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH);
    if (hr == S_FALSE) return;
    cap->pending = false;
    if (FAILED(hr)) {
        cap->cpu_only = true;
        return;
    }
    desktop_publish_frame(cap, true);
}

static void desktop_capture_release_worker_resources(ns_win_capture *cap) {
    if (cap->session) {
        desktop_close_winrt((IUnknown *)cap->session);
        cap->session->lpVtbl->Release(cap->session);
        cap->session = NULL;
    }
    if (cap->pool) {
        desktop_close_winrt((IUnknown *)cap->pool);
        cap->pool->lpVtbl->Release(cap->pool);
        cap->pool = NULL;
    }
    if (cap->item) {
        cap->item->lpVtbl->Release(cap->item);
        cap->item = NULL;
    }
    if (cap->staging) {
        cap->staging->lpVtbl->Release(cap->staging);
        cap->staging = NULL;
    }
    desktop_shared_release(cap);
    gpu_dx12_capture_destroy(cap->bridge);
    free(cap->work_buf);
    cap->work_buf = NULL;
    cap->work_cap = 0;
    EnterCriticalSection(&_cap_lock);
    free(cap->ready_buf);
    cap->ready_buf = NULL;
    cap->ready_cap = 0;
    cap->ready_w = 0;
    cap->ready_h = 0;
    cap->closing = false;
    cap->used = false;
    LeaveCriticalSection(&_cap_lock);
}

// Compatibility path. Queue just one copy per window and try mapping it
// on later worker sweeps. A busy window must not block all the others.
static void desktop_cpu_submit(ns_win_capture *cap, ID3D11Texture2D *src,
                               D3D11_TEXTURE2D_DESC desc, i32 use_w, i32 use_h) {
    if (!cap->staging || cap->staging_w != use_w || cap->staging_h != use_h) {
        if (cap->staging) ID3D11Texture2D_Release(cap->staging);
        cap->staging = NULL;
        desc.Width = (UINT)use_w;
        desc.Height = (UINT)use_h;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.BindFlags = 0;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        desc.MiscFlags = 0;
        if (FAILED(ID3D11Device_CreateTexture2D(_wgc.d3d_device, &desc, NULL, &cap->staging))) return;
        cap->staging_w = use_w;
        cap->staging_h = use_h;
    }
    D3D11_BOX box = {0, 0, 0, (UINT)use_w, (UINT)use_h, 1};
    ID3D11DeviceContext_CopySubresourceRegion(_wgc.d3d_ctx, (ID3D11Resource *)cap->staging, 0, 0, 0, 0,
                                              (ID3D11Resource *)src, 0, &box);
    cap->pending = true;
    cap->pending_cpu = true;
}

static void desktop_copy_pixels(u8 *dst, i32 w, i32 h, const D3D11_MAPPED_SUBRESOURCE *src,
                                i32 src_w, i32 src_h) {
    const u8 *base = src->pData;
    if (w == src_w && h == src_h) {
        size_t row_bytes = (size_t)w * 4;
        for (i32 y = 0; y < h; y++) {
            memcpy(dst + (size_t)y * row_bytes, base + (size_t)y * src->RowPitch, row_bytes);
        }
        return;
    }
    // max_width is capped at 4096. Reuse the same nearest source
    // columns instead of doing an integer division for every pixel.
    u32 columns[4096];
    for (i32 x = 0; x < w; x++) columns[x] = (u32)((int64_t)x * src_w / w);
    for (i32 y = 0; y < h; y++) {
        i32 sy = (i32)((int64_t)y * src_h / h);
        const u32 *srow = (const u32 *)(base + (size_t)sy * src->RowPitch);
        u32 *drow = (u32 *)(dst + (size_t)y * w * 4);
        for (i32 x = 0; x < w; x++) drow[x] = srow[columns[x]];
    }
}

static void desktop_cpu_poll(ns_win_capture *cap) {
    D3D11_MAPPED_SUBRESOURCE mapped = {0};
    HRESULT hr = ID3D11DeviceContext_Map(_wgc.d3d_ctx, (ID3D11Resource *)cap->staging, 0,
                                         D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return;
    cap->pending = false;
    cap->pending_cpu = false;
    if (FAILED(hr)) return;
    size_t need = (size_t)cap->pending_w * cap->pending_h * 4;
    if (need > cap->work_cap) {
        u8 *grown = realloc(cap->work_buf, need);
        if (grown) { cap->work_buf = grown; cap->work_cap = need; }
    }
    if (cap->work_cap >= need) {
        desktop_copy_pixels(cap->work_buf, cap->pending_w, cap->pending_h, &mapped,
                            cap->staging_w, cap->staging_h);
    }
    ID3D11DeviceContext_Unmap(_wgc.d3d_ctx, (ID3D11Resource *)cap->staging, 0);
    if (cap->work_cap >= need) desktop_publish_frame(cap, false);
}

static void desktop_capture_submit(ns_win_capture *cap, ID3D11Texture2D *src_tex,
                                   D3D11_TEXTURE2D_DESC desc, ns_size_int32 csize, u64 now) {
    i32 src_w = (i32)desc.Width;
    i32 src_h = (i32)desc.Height;
    i32 use_w = (csize.width > 0 && csize.width < src_w) ? csize.width : src_w;
    i32 use_h = (csize.height > 0 && csize.height < src_h) ? csize.height : src_h;
    i32 out_w = use_w;
    i32 out_h = use_h;
    if (out_w > cap->max_width) {
        out_h = (i32)((int64_t)use_h * cap->max_width / use_w);
        if (out_h < 1) out_h = 1;
        out_w = cap->max_width;
    }
    cap->pending_w = out_w;
    cap->pending_h = out_h;
    // A resize can leave a cropped last frame in the old pool. Never
    // stretch its uninitialized border or disable sharing for the new size.
    if (!cap->cpu_only && use_w == src_w && use_h == src_h) {
        if (desktop_shared_submit(cap, src_tex, desc, out_w, out_h)) {
            cap->last_capture_ms = now;
            return;
        }
        cap->cpu_only = true;
        desktop_shared_release(cap);
    }
    desktop_cpu_submit(cap, src_tex, desc, use_w, use_h);
    if (cap->pending) cap->last_capture_ms = now;
}

static void desktop_capture_poll_slot(ns_win_capture *cap, u64 now) {
    if (!cap->pool || !IsWindow(cap->hwnd)) {
        EnterCriticalSection(&_cap_lock);
        cap->state = -2;
        LeaveCriticalSection(&_cap_lock);
        return;
    }
    if (cap->pending) {
        if (cap->pending_cpu) desktop_cpu_poll(cap);
        else desktop_shared_poll(cap);
        return;
    }
    if (now - cap->last_capture_ms < cap->min_interval_ms) return;
    if (cap->cpu_only && cap->bridge) {
        desktop_shared_release(cap);
        gpu_dx12_capture_destroy(cap->bridge);
        cap->bridge = NULL;
    }
    if (cap->bridge && !gpu_dx12_capture_idle(cap->bridge)) return;

    // Drain the free-threaded pool so we only process the newest frame.
    ns_capture_frame *latest = NULL;
    for (i32 tries = 0; tries < 8; tries++) {
        ns_capture_frame *next = NULL;
        HRESULT hr = cap->pool->lpVtbl->TryGetNextFrame(cap->pool, &next);
        if (FAILED(hr) || !next) break;
        if (latest) latest->lpVtbl->Release(latest);
        latest = next;
    }
    if (!latest) return;

    ns_size_int32 csize = {0, 0};
    if (SUCCEEDED(latest->lpVtbl->get_ContentSize(latest, &csize)) &&
        csize.width > 0 && csize.height > 0 &&
        (csize.width != cap->pool_size.width || csize.height != cap->pool_size.height)) {
        if (SUCCEEDED(cap->pool->lpVtbl->Recreate(cap->pool, _wgc.winrt_device,
                                                  NS_DXGI_FORMAT_B8G8R8A8_UNORM, 2, csize))) {
            cap->pool_size = csize;
        }
    }

    void *surf_raw = NULL;
    if (SUCCEEDED(latest->lpVtbl->get_Surface(latest, &surf_raw)) && surf_raw) {
        IUnknown *surf = (IUnknown *)surf_raw;
        ns_dxgi_access *access = NULL;
        if (SUCCEEDED(surf->lpVtbl->QueryInterface(surf, &kIID_IDirect3DDxgiInterfaceAccess, (void **)&access)) && access) {
            ID3D11Texture2D *src_tex = NULL;
            if (SUCCEEDED(access->lpVtbl->GetInterface(access, &kIID_ID3D11Texture2D, (void **)&src_tex)) && src_tex) {
                D3D11_TEXTURE2D_DESC desc;
                src_tex->lpVtbl->GetDesc(src_tex, &desc);
                i32 src_w = (i32)desc.Width;
                i32 src_h = (i32)desc.Height;
                if (src_w > 0 && src_h > 0) {
                    desktop_capture_submit(cap, src_tex, desc, csize, now);
                }
                src_tex->lpVtbl->Release(src_tex);
            }
            access->lpVtbl->Release(access);
        }
        surf->lpVtbl->Release(surf);
    }
    latest->lpVtbl->Release(latest);
}

static DWORD WINAPI desktop_capture_worker(LPVOID param) {
    ns_unused(param);
    if (_wgc.RoInitialize) _wgc.RoInitialize(NS_RO_INIT_MULTITHREADED);
    while (!InterlockedCompareExchange(&_cap_stop, 0, 0)) {
        ns_bool any_active = false;
        ns_bool submitted = false;
        u64 now = (u64)GetTickCount64();
        for (i32 i = 0; i < DESKTOP_MAX_CAPTURES; i++) {
            ns_win_capture *cap = &_captures[i];
            EnterCriticalSection(&_cap_lock);
            ns_bool used = cap->used;
            ns_bool closing = cap->closing;
            ns_bool paused = cap->paused;
            ns_bool queued = cap->frame_seq != cap->uploaded_seq;
            LeaveCriticalSection(&_cap_lock);
            if (!used) continue;
            if (closing) {
                desktop_capture_release_worker_resources(cap);
                continue;
            }
            if (paused) continue;
            any_active = true;
            if (queued) continue;
            ns_bool pending = cap->pending;
            desktop_capture_poll_slot(cap, now);
            if (!pending && cap->pending) submitted = true;
        }
        if (submitted) ID3D11DeviceContext_Flush(_wgc.d3d_ctx);
        Sleep(any_active ? 4 : 30);
    }
    return 0;
}

static void desktop_capture_worker_ensure(void) {
    if (_cap_thread) return;
    InterlockedExchange(&_cap_stop, 0);
    _cap_thread = CreateThread(NULL, 0, desktop_capture_worker, NULL, 0, NULL);
}

u64 desktop_capture_open(u64 window, i32 max_width, i32 fps) {
    if (!desktop_wgc_init()) return 0;
    desktop_cap_lock_ensure();
    HWND hwnd = (HWND)(uintptr_t)window;
    if (!hwnd || !IsWindow(hwnd)) {
        desktop_set_error("Invalid window handle");
        return 0;
    }

    EnterCriticalSection(&_cap_lock);
    i32 slot = -1;
    for (i32 i = 0; i < DESKTOP_MAX_CAPTURES; i++) {
        if (!_captures[i].used) { slot = i; break; }
    }
    LeaveCriticalSection(&_cap_lock);
    if (slot < 0) {
        desktop_set_error("Maximum simultaneous window captures reached");
        return 0;
    }

    ns_capture_item *item = NULL;
    HRESULT hr = _wgc.item_interop->lpVtbl->CreateForWindow(
        _wgc.item_interop, hwnd, &kIID_IGraphicsCaptureItem, (void **)&item);
    if (FAILED(hr) || !item) {
        desktop_set_error("CreateForWindow failed for target window");
        return 0;
    }

    ns_size_int32 size = {0, 0};
    hr = item->lpVtbl->get_Size(item, &size);
    if (FAILED(hr) || size.width <= 0 || size.height <= 0) {
        item->lpVtbl->Release(item);
        desktop_set_error("Target window has empty capture dimensions");
        return 0;
    }

    ns_frame_pool *pool = NULL;
    hr = _wgc.pool_statics->lpVtbl->CreateFreeThreaded(
        _wgc.pool_statics, _wgc.winrt_device, NS_DXGI_FORMAT_B8G8R8A8_UNORM, 2, size, &pool);
    if (FAILED(hr) || !pool) {
        item->lpVtbl->Release(item);
        desktop_set_error("CreateFreeThreaded frame pool failed");
        return 0;
    }

    ns_capture_session *session = NULL;
    hr = pool->lpVtbl->CreateCaptureSession(pool, item, &session);
    if (FAILED(hr) || !session) {
        desktop_close_winrt((IUnknown *)pool);
        pool->lpVtbl->Release(pool);
        item->lpVtbl->Release(item);
        desktop_set_error("CreateCaptureSession failed");
        return 0;
    }

    // Best-effort: hide cursor and Windows 11 yellow capture border.
    ns_capture_session2 *s2 = NULL;
    if (SUCCEEDED(session->lpVtbl->QueryInterface(session, &kIID_IGraphicsCaptureSession2, (void **)&s2)) && s2) {
        s2->lpVtbl->put_IsCursorCaptureEnabled(s2, 0);
        s2->lpVtbl->Release(s2);
    }
    ns_capture_session3 *s3 = NULL;
    if (SUCCEEDED(session->lpVtbl->QueryInterface(session, &kIID_IGraphicsCaptureSession3, (void **)&s3)) && s3) {
        s3->lpVtbl->put_IsBorderRequired(s3, 0);
        s3->lpVtbl->Release(s3);
    }

    hr = session->lpVtbl->StartCapture(session);
    if (FAILED(hr)) {
        desktop_close_winrt((IUnknown *)session);
        session->lpVtbl->Release(session);
        desktop_close_winrt((IUnknown *)pool);
        pool->lpVtbl->Release(pool);
        item->lpVtbl->Release(item);
        desktop_set_error("StartCapture failed");
        return 0;
    }

    if (max_width < 320) max_width = 320;
    if (max_width > 4096) max_width = 4096;

    EnterCriticalSection(&_cap_lock);
    ns_win_capture *cap = &_captures[slot];
    memset(cap, 0, sizeof(*cap));
    cap->bridge = _wgc.device1 ? gpu_dx12_capture_create() : NULL;
    cap->cpu_only = cap->bridge == NULL;
    cap->handle = _next_handle++;
    cap->hwnd = hwnd;
    cap->item = item;
    cap->pool = pool;
    cap->session = session;
    cap->pool_size = size;
    cap->max_width = max_width;
    cap->min_interval_ms = (fps == 15) ? 66u : 33u;
    cap->state = 0; // DESKTOP_PENDING
    cap->used = true;
    u64 handle = cap->handle;
    LeaveCriticalSection(&_cap_lock);

    desktop_capture_worker_ensure();
    return handle;
}

i32 desktop_capture_status(u64 handle) {
    ns_win_capture *cap = desktop_find_capture(handle);
    if (!cap) return -1;
    EnterCriticalSection(&_cap_lock);
    i32 st = cap->state;
    LeaveCriticalSection(&_cap_lock);
    return st;
}

u32 desktop_capture_texture(u64 handle) {
    ns_win_capture *cap = desktop_find_capture(handle);
    if (!cap) return 0;

    i32 out_w = 0, out_h = 0;
    EnterCriticalSection(&_cap_lock);
    if (cap->frame_seq == cap->uploaded_seq) {
        LeaveCriticalSection(&_cap_lock);
        return cap->texture;
    }
    ns_bool shared = cap->shared_ready;
    out_w = cap->ready_w;
    out_h = cap->ready_h;
    if (!shared) {
        u8 *tmp_buf = cap->upload_buf;
        size_t tmp_cap = cap->upload_cap;
        cap->upload_buf = cap->ready_buf;
        cap->upload_cap = cap->ready_cap;
        cap->ready_buf = tmp_buf;
        cap->ready_cap = tmp_cap;
        cap->uploaded_seq = cap->frame_seq;
    }
    LeaveCriticalSection(&_cap_lock);

    u32 texture = cap->texture;
    if (!texture || cap->tex_w != out_w || cap->tex_h != out_h) {
        texture = gpu_texture_create(out_w, out_h, 1, PIXELFORMAT_BGRA8,
                                     TEXTURE_USAGE_READ, 1, TEXTURE_2D, "desktop captured window");
    }
    if (shared) {
        ns_bool copied = texture && gpu_dx12_capture_copy(cap->bridge, texture);
        EnterCriticalSection(&_cap_lock);
        if (!copied) cap->cpu_only = true;
        cap->shared_ready = false;
        cap->uploaded_seq = cap->frame_seq;
        LeaveCriticalSection(&_cap_lock);
        if (!copied) {
            if (texture && texture != cap->texture) gpu_texture_destroy(texture);
            return cap->texture;
        }
    } else if (texture) {
        gpu_texture_upload(texture, 0, 0, cap->upload_buf, (u64)out_w * out_h * 4);
    }
    if (texture && cap->logged_path != (shared ? 1 : 2)) {
        cap->logged_path = shared ? 1 : 2;
        const char *perf = getenv("NS_VISION_PERF");
        if (perf && perf[0] == '1') {
            fprintf(stderr, "[vision capture] %s %dx%d\n", shared ? "shared GPU" : "CPU upload", out_w, out_h);
        }
    }
    if (texture && texture != cap->texture) {
        if (cap->texture) gpu_texture_destroy(cap->texture);
        cap->texture = texture;
        cap->tex_w = out_w;
        cap->tex_h = out_h;
    }
    return cap->texture;
}

void desktop_capture_pause(u64 handle, ns_bool paused) {
    ns_win_capture *cap = desktop_find_capture(handle);
    if (!cap) return;
    EnterCriticalSection(&_cap_lock);
    cap->paused = paused ? true : false;
    LeaveCriticalSection(&_cap_lock);
}

void desktop_capture_close(u64 handle) {
    ns_win_capture *cap = desktop_find_capture(handle);
    if (!cap) return;
    if (cap->texture) {
        gpu_texture_destroy(cap->texture);
        cap->texture = 0;
    }
    free(cap->upload_buf);
    cap->upload_buf = NULL;
    cap->upload_cap = 0;
    EnterCriticalSection(&_cap_lock);
    cap->handle = 0;
    cap->closing = true;
    LeaveCriticalSection(&_cap_lock);
}

// ---- Window Control --------------------------------------------------------

ns_bool desktop_window_raise(u64 window, i32 pid) {
    ns_unused(pid);
    HWND hwnd = (HWND)(uintptr_t)window;
    if (!hwnd || !IsWindow(hwnd)) return false;
    if (IsIconic(hwnd)) ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    SetWindowPos(hwnd, HWND_TOP, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    return true;
}

ns_bool desktop_window_activate(u64 window, i32 pid) {
    ns_unused(pid);
    HWND hwnd = (HWND)(uintptr_t)window;
    if (!hwnd || !IsWindow(hwnd)) return false;
    if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
    if (SetForegroundWindow(hwnd)) return true;
    // Fallback when foreground lock rejects direct activation.
    HWND fg = GetForegroundWindow();
    DWORD fg_tid = fg ? GetWindowThreadProcessId(fg, NULL) : 0;
    DWORD cur_tid = GetCurrentThreadId();
    if (fg_tid && fg_tid != cur_tid) {
        AttachThreadInput(cur_tid, fg_tid, TRUE);
        BringWindowToTop(hwnd);
        BOOL ok = SetForegroundWindow(hwnd);
        AttachThreadInput(cur_tid, fg_tid, FALSE);
        return ok != 0;
    }
    return false;
}

ns_bool desktop_window_close(u64 window, i32 pid) {
    ns_unused(pid);
    HWND hwnd = (HWND)(uintptr_t)window;
    if (!hwnd || !IsWindow(hwnd)) return false;
    return PostMessageW(hwnd, WM_CLOSE, 0, 0) != 0;
}

// ---- Installed Applications & Icons ----------------------------------------

static void desktop_free_apps(void) {
    for (i32 i = 0; i < _app_count; i++) {
        free(_apps[i].name);
        free(_apps[i].path);
    }
    free(_apps);
    _apps = NULL;
    _app_count = 0;
}

static void desktop_scan_apps_dir(const wchar_t *dir, ns_win_app_entry **list, i32 *count, i32 *cap) {
    wchar_t pattern[MAX_PATH * 2];
    if (swprintf(pattern, sizeof(pattern) / sizeof(pattern[0]), L"%s\\*", dir) <= 0) return;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        wchar_t full[MAX_PATH * 2];
        if (swprintf(full, sizeof(full) / sizeof(full[0]), L"%s\\%s", dir, fd.cFileName) <= 0) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            desktop_scan_apps_dir(full, list, count, cap);
            continue;
        }
        size_t nlen = wcslen(fd.cFileName);
        if (nlen <= 4 || _wcsicmp(fd.cFileName + nlen - 4, L".lnk") != 0) continue;
        wchar_t wname[MAX_PATH];
        wcsncpy(wname, fd.cFileName, nlen - 4);
        wname[nlen - 4] = L'\0';
        char *name = desktop_wide_to_utf8(wname);
        char *path = desktop_wide_to_utf8(full);
        if (!name || !path) { free(name); free(path); continue; }
        ns_bool dup = false;
        for (i32 i = 0; i < *count; i++) {
            if (_stricmp((*list)[i].name, name) == 0) { dup = true; break; }
        }
        if (dup) { free(name); free(path); continue; }
        if (*count >= *cap) {
            i32 ncap = *cap ? *cap * 2 : 64;
            ns_win_app_entry *grown = (ns_win_app_entry *)realloc(*list, (size_t)ncap * sizeof(*grown));
            if (!grown) { free(name); free(path); break; }
            *list = grown;
            *cap = ncap;
        }
        (*list)[*count].name = name;
        (*list)[*count].path = path;
        (*count)++;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

static int desktop_app_cmp(const void *a, const void *b) {
    const ns_win_app_entry *ea = (const ns_win_app_entry *)a;
    const ns_win_app_entry *eb = (const ns_win_app_entry *)b;
    return _stricmp(ea->name ? ea->name : "", eb->name ? eb->name : "");
}

i32 desktop_apps_refresh(void) {
    ns_win_app_entry *list = NULL;
    i32 count = 0, cap = 0;
    wchar_t dir[MAX_PATH];
    if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_COMMON_PROGRAMS, NULL, 0, dir))) {
        desktop_scan_apps_dir(dir, &list, &count, &cap);
    }
    if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_PROGRAMS, NULL, 0, dir))) {
        desktop_scan_apps_dir(dir, &list, &count, &cap);
    }
    if (count > 1) qsort(list, (size_t)count, sizeof(*list), desktop_app_cmp);
    desktop_free_apps();
    _apps = list;
    _app_count = count;
    return _app_count;
}

const char *desktop_app_name(i32 index) {
    return (index >= 0 && index < _app_count && _apps[index].name) ? _apps[index].name : "";
}

const char *desktop_app_path(i32 index) {
    return (index >= 0 && index < _app_count && _apps[index].path) ? _apps[index].path : "";
}

ns_bool desktop_app_launch(const char *path) {
    if (!path || !path[0]) return false;
    wchar_t *wpath = desktop_utf8_to_wide(path);
    if (!wpath) return false;
    HINSTANCE res = ShellExecuteW(NULL, L"open", wpath, NULL, NULL, SW_SHOWNORMAL);
    free(wpath);
    return (intptr_t)res > 32;
}

u32 desktop_app_icon(const char *path, i32 size) {
    if (!path || !path[0] || size < 16 || size > 512) return 0;
    wchar_t *wpath = desktop_utf8_to_wide(path);
    if (!wpath) return 0;
    SHFILEINFOW sfi = {0};
    DWORD_PTR ok = SHGetFileInfoW(wpath, 0, &sfi, sizeof(sfi), SHGFI_ICON | SHGFI_LARGEICON);
    free(wpath);
    if (!ok || !sfi.hIcon) return 0;

    BITMAPINFO bi = {0};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = size;
    bi.bmiHeader.biHeight = -size; // top-down DIB
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    void *bits = NULL;
    HDC hdc = CreateCompatibleDC(NULL);
    HBITMAP dib = hdc ? CreateDIBSection(hdc, &bi, DIB_RGB_COLORS, &bits, NULL, 0) : NULL;
    u32 texture = 0;
    if (hdc && dib && bits) {
        size_t total = (size_t)size * (size_t)size * 4;
        memset(bits, 0, total);
        HGDIOBJ old = SelectObject(hdc, dib);
        DrawIconEx(hdc, 0, 0, sfi.hIcon, size, size, 0, NULL, DI_NORMAL);
        SelectObject(hdc, old);

        u8 *px = (u8 *)bits;
        ns_bool any_alpha = false;
        for (size_t i = 0; i < total; i += 4) {
            if (px[i + 3] != 0) { any_alpha = true; break; }
        }
        // Swizzle BGRA -> RGBA and ensure opaque alpha if GDI left it zero.
        for (size_t i = 0; i < total; i += 4) {
            u8 b = px[i];
            u8 r = px[i + 2];
            px[i] = r;
            px[i + 2] = b;
            if (!any_alpha && (px[i] || px[i + 1] || px[i + 2])) px[i + 3] = 255;
        }
        texture = gpu_texture_create(size, size, 1, PIXELFORMAT_RGBA8,
                                     TEXTURE_USAGE_READ, 1, TEXTURE_2D,
                                     "desktop application icon");
        if (texture) gpu_texture_upload(texture, 0, 0, px, (u64)total);
    }
    if (dib) DeleteObject(dib);
    if (hdc) DeleteDC(hdc);
    DestroyIcon(sfi.hIcon);
    return texture;
}

const char *desktop_pick_application(void) {
    wchar_t file[MAX_PATH * 2] = {0};
    OPENFILENAMEW ofn = {0};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = (HWND)view_win_hwnd();
    ofn.lpstrFilter = L"Applications (*.exe;*.lnk)\0*.exe;*.lnk\0All Files (*.*)\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = (DWORD)(sizeof(file) / sizeof(file[0]));
    ofn.lpstrTitle = L"Add an application";
    ofn.Flags = OFN_PATHMUSTEXIST | OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return "";
    WideCharToMultiByte(CP_UTF8, 0, file, -1, _picked_path, sizeof(_picked_path), NULL, NULL);
    return _picked_path;
}

// ---- Global Shortcuts ------------------------------------------------------

static LRESULT CALLBACK desktop_hotkey_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (msg == WM_HOTKEY) {
        i32 action = (i32)wparam;
        if (action == 5) action = DESKTOP_ACTION_TOGGLE;
        _pending_action = action;
        if (_shortcut_view) {
            ns_bool hidden = _display_count ? !_displays[0].visible
                : !(_shortcut_view->native_window && IsWindowVisible((HWND)_shortcut_view->native_window));
            if (hidden) {
                desktop_overlay_alpha(_shortcut_view, 0, 0.004f);
                desktop_overlay_set_display(_shortcut_view, 0, true);
            }
            view_request_frame(_shortcut_view, 1);
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

ns_bool desktop_shortcuts_start(view *v) {
    desktop_shortcuts_stop();
    _shortcut_view = v;

    WNDCLASSEXW wc = {0};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = desktop_hotkey_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"ns_desktop_hotkey";
    RegisterClassExW(&wc);
    _shortcut_hwnd = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0,
                                     HWND_MESSAGE, NULL, wc.hInstance, NULL);
    if (!_shortcut_hwnd) return false;

    ns_bool ok = true;
    if (!RegisterHotKey(_shortcut_hwnd, 1, MOD_ALT | MOD_NOREPEAT, 'W')) ok = false;
    if (!RegisterHotKey(_shortcut_hwnd, 2, MOD_ALT | MOD_NOREPEAT, 'E')) ok = false;
    if (!RegisterHotKey(_shortcut_hwnd, 3, MOD_ALT | MOD_NOREPEAT, 'B')) ok = false;
    if (!RegisterHotKey(_shortcut_hwnd, 4, MOD_ALT | MOD_NOREPEAT, 'Q')) ok = false;
    if (!RegisterHotKey(_shortcut_hwnd, 5, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, VK_F1)) ok = false;
    return ok;
}

void desktop_shortcuts_stop(void) {
    if (_shortcut_hwnd) {
        for (int i = 1; i <= 5; i++) UnregisterHotKey(_shortcut_hwnd, i);
        DestroyWindow(_shortcut_hwnd);
        _shortcut_hwnd = NULL;
    }
    _shortcut_view = NULL;
    _pending_action = 0;
}

i32 desktop_take_action(void) {
    i32 a = _pending_action;
    _pending_action = 0;
    return a;
}

// ---- Overlay / Pointer / Close Intercept -----------------------------------

static ns_bool _overlay_pending_activate = false;
static f32 _driver_alpha = 1.0f;

static void desktop_win_set_hwnd_alpha(HWND hwnd, f32 alpha) {
    if (!hwnd) return;
    f32 a = alpha < 0.0f ? 0.0f : (alpha > 1.0f ? 1.0f : alpha);
    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (a >= 0.999f) {
        if (ex & WS_EX_LAYERED) {
            SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
            if (!_overlay_transparent && !_overlay_passthrough) {
                SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex & ~WS_EX_LAYERED);
            }
        }
        return;
    }
    if (!(ex & WS_EX_LAYERED)) {
        SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex | WS_EX_LAYERED);
    }
    BYTE byte_alpha = (BYTE)(a * 255.0f + 0.5f);
    SetLayeredWindowAttributes(hwnd, 0, byte_alpha, LWA_ALPHA);
}

void desktop_overlay_visible(view *v, ns_bool visible) {
    HWND hwnd = (v && v->native_window) ? (HWND)v->native_window : (HWND)view_win_hwnd();
    if (!hwnd) return;
    if (visible) {
        if (_driver_alpha < 0.999f) {
            _overlay_pending_activate = true;
            if (!IsWindowVisible(hwnd)) ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        } else {
            _overlay_pending_activate = false;
            ShowWindow(hwnd, SW_SHOW);
            SetForegroundWindow(hwnd);
        }
    } else {
        _overlay_pending_activate = false;
        ShowWindow(hwnd, SW_HIDE);
        desktop_win_set_hwnd_alpha(hwnd, 1.0f);
        _driver_alpha = 1.0f;
    }
}

void desktop_overlay_fullscreen(view *v, ns_bool fullscreen) {
    view_set_fullscreen(v, fullscreen);
    if (fullscreen && v && v->native_window) {
        HWND hwnd = (HWND)v->native_window;
        SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    } else if (!fullscreen && v && v->native_window) {
        HWND hwnd = (HWND)v->native_window;
        SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
}

static i32 desktop_pointer_display(void) {
    POINT point;
    if (!GetCursorPos(&point)) return 0;
    HMONITOR monitor = MonitorFromPoint(point, MONITOR_DEFAULTTONEAREST);
    i32 index = desktop_display_index(_displays, _display_count, (uintptr_t)monitor);
    return index >= 0 ? index : 0;
}

// Keep the driver's input queue, but preserve desktop distances across seams.
static LRESULT CALLBACK desktop_mirror_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    HWND driver = (HWND)view_win_hwnd();
    switch (msg) {
        case WM_NCHITTEST:
            return HTCLIENT;
        case WM_MOUSEACTIVATE:
            SetForegroundWindow(driver);
            return MA_NOACTIVATE;
        case WM_MOUSEMOVE:
        case WM_LBUTTONDOWN: case WM_LBUTTONUP:
        case WM_RBUTTONDOWN: case WM_RBUTTONUP:
        case WM_MBUTTONDOWN: case WM_MBUTTONUP: {
            POINT p = { (short)LOWORD(lp), (short)HIWORD(lp) };
            MapWindowPoints(hwnd, driver, &p, 1);
            lp = MAKELPARAM(p.x, p.y);
            return SendMessageW(driver, msg, wp, lp);
        }
        case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL: case WM_SETCURSOR:
            return SendMessageW(driver, msg, wp, lp);
        case WM_CLOSE:
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static HWND desktop_make_mirror(void) {
    WNDCLASSW wc = {0};
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpfnWndProc = desktop_mirror_proc;
    wc.lpszClassName = L"NSDesktopMirror";
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    RegisterClassW(&wc);
    HWND window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, wc.lpszClassName, L"",
        WS_POPUP, 0, 0, 1, 1, NULL, NULL, wc.hInstance, NULL);
    if (!window) return NULL;
    if (!gpu_dx12_mirror_add(window)) {
        DestroyWindow(window);
        return NULL;
    }
    return window;
}

static void desktop_place_displays(void) {
    for (i32 i = 0; i < _display_count; ++i) {
        HWND hwnd = i ? _mirrors[i] : (HWND)view_win_hwnd();
        if (!_displays[i].visible) {
            if (i) {
                ShowWindow(hwnd, SW_HIDE);
                desktop_win_set_hwnd_alpha(hwnd, 1.0f);
            }
            continue;
        }
        MONITORINFO info = { sizeof(info) };
        if (!GetMonitorInfoW((HMONITOR)_displays[i].id, &info)) continue;
        RECT r = info.rcMonitor;
        int w = r.right - r.left, h = r.bottom - r.top;
        SetWindowPos(hwnd, HWND_TOPMOST, r.left, r.top, w, h, SWP_NOACTIVATE);
        if (i) ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    }
}

static void desktop_release_displays(void) {
    gpu_dx12_mirrors_clear();
    for (i32 i = 1; i < _display_count; ++i) DestroyWindow(_mirrors[i]);
    free(_mirrors);
    free(_displays);
    _mirrors = NULL;
    _displays = NULL;
    _display_count = 0;
}

typedef struct desktop_monitor_list {
    desktop_display *items;
    i32 count, capacity;
} desktop_monitor_list;

static BOOL CALLBACK desktop_add_monitor(HMONITOR monitor, HDC dc, LPRECT rect, LPARAM context) {
    (void)dc; (void)rect;
    desktop_monitor_list *list = (desktop_monitor_list *)context;
    if (list->count < list->capacity) list->items[list->count++].id = (uintptr_t)monitor;
    return TRUE;
}

static void desktop_rebuild_displays(void) {
    desktop_monitor_list list = {0};
    list.capacity = GetSystemMetrics(SM_CMONITORS);
    if (list.capacity < 1) return;
    list.items = calloc(list.capacity, sizeof(*list.items));
    HWND *windows = calloc(list.capacity, sizeof(*windows));
    if (!windows || !list.items || !EnumDisplayMonitors(NULL, NULL, desktop_add_monitor, (LPARAM)&list) || !list.count) {
        free(list.items);
        free(windows);
        return;
    }
    HMONITOR primary = MonitorFromWindow((HWND)view_win_hwnd(), MONITOR_DEFAULTTONEAREST);
    desktop_display_restore(list.items, list.count, (uintptr_t)primary, _displays, _display_count);
    desktop_release_displays();
    _mirrors = windows;
    _displays = list.items;
    _display_count = 1;
    for (i32 i = 1; i < list.count; ++i) {
        HWND mirror = desktop_make_mirror();
        if (!mirror) { desktop_set_error("Cannot create an additional display swap chain"); continue; }
        _mirrors[_display_count] = mirror;
        _displays[_display_count++] = list.items[i];
    }
    desktop_place_displays();
}

void desktop_overlay_displays(view *v, ns_bool enabled) {
    if (!v || !v->native_window) return;
    view_win_set_display_change(enabled ? desktop_rebuild_displays : NULL);
    if (enabled) desktop_rebuild_displays();
    else desktop_release_displays();
}

i32 desktop_overlay_display_count(void) { return _display_count; }
u64 desktop_overlay_display_id(i32 slot) {
    if (slot == -1) slot = desktop_pointer_display();
    return desktop_display_id(_displays, _display_count, slot);
}
static desktop_viewport desktop_pixel_rect(RECT bounds, RECT screen, POINT pointer) {
    return (desktop_viewport){
        screen.left - bounds.left, screen.top - bounds.top,
        screen.right - screen.left, screen.bottom - screen.top,
        pointer.x - screen.left, pointer.y - screen.top
    };
}

desktop_viewport *desktop_overlay_viewport(i32 slot) {
    static desktop_viewport result;
    result = (desktop_viewport){0};
    if (!_display_count) return &result;
    // Include hidden screens so hiding the driver never recentres the camera.
    RECT bounds = {GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN)};
    bounds.right = bounds.left + GetSystemMetrics(SM_CXVIRTUALSCREEN);
    bounds.bottom = bounds.top + GetSystemMetrics(SM_CYVIRTUALSCREEN);
    RECT screen = bounds;
    POINT pointer = {0};
    GetCursorPos(&pointer);
    if (slot != -2) {
        HMONITOR monitor = slot == -1 ? MonitorFromPoint(pointer, MONITOR_DEFAULTTONEAREST) :
            (slot >= 0 && slot < _display_count ? (HMONITOR)_displays[slot].id : NULL);
        MONITORINFO info = {sizeof(info)};
        if (!monitor || !GetMonitorInfoW(monitor, &info)) return &result;
        screen = info.rcMonitor;
    }
    result = desktop_pixel_rect(bounds, screen, pointer);
    return &result;
}

// Windows already reports the virtual desktop in physical pixels.
f32 desktop_overlay_canvas_scale(i32 slot) { (void)slot; return 1.0f; }

void desktop_overlay_begin_display(i32 slot) {
    if (slot >= 0 && desktop_overlay_display_id(slot)) gpu_dx12_begin_display(slot ? _mirrors[slot] : NULL);
}

void desktop_overlay_present_display(i32 slot) {
    if (slot > 0 && desktop_overlay_display_id(slot))
        gpu_dx12_present_mirror(_mirrors[slot]);
}

ns_bool desktop_overlay_display_visible(view *v) {
    if (_display_count) return _displays[desktop_pointer_display()].visible;
    return v && v->native_window && IsWindowVisible((HWND)v->native_window);
}

void desktop_overlay_alpha(view *v, u64 window, f32 alpha) {
    HWND driver = (v && v->native_window) ? (HWND)v->native_window : (HWND)view_win_hwnd();
    if (!driver) return;
    f32 a = alpha < 0.0f ? 0.0f : (alpha > 1.0f ? 1.0f : alpha);
    if (a >= 0.999f || !_display_count) {
        _driver_alpha = a >= 0.999f ? 1.0f : a;
        desktop_win_set_hwnd_alpha(driver, _driver_alpha);
        if (a >= 0.999f) {
            for (i32 i = 1; i < _display_count; ++i) {
                desktop_win_set_hwnd_alpha(_mirrors[i], 1.0f);
            }
            if (_overlay_pending_activate) {
                _overlay_pending_activate = false;
                if (IsWindowVisible(driver)) SetForegroundWindow(driver);
            }
        }
        return;
    }
    if (!window) {
        _driver_alpha = a;
        desktop_win_set_hwnd_alpha(driver, a);
        for (i32 i = 1; i < _display_count; ++i) {
            if (_displays[i].visible) desktop_win_set_hwnd_alpha(_mirrors[i], a);
        }
        return;
    }
    HMONITOR monitor = MonitorFromWindow((HWND)(uintptr_t)window, MONITOR_DEFAULTTONULL);
    i32 target = desktop_display_index(_displays, _display_count, (uintptr_t)monitor);
    if (target < 0) target = desktop_pointer_display();
    if (target == 0) {
        _driver_alpha = a;
        desktop_win_set_hwnd_alpha(driver, a);
    } else if (target > 0 && target < _display_count) {
        desktop_win_set_hwnd_alpha(_mirrors[target], a);
    }
}

ns_bool desktop_overlay_set_display(view *v, u64 window, ns_bool visible) {
    if (!_display_count) {
        desktop_overlay_visible(v, visible);
        return visible;
    }
    HMONITOR monitor = window ? MonitorFromWindow((HWND)(uintptr_t)window, MONITOR_DEFAULTTONULL) : NULL;
    i32 target = desktop_display_index(_displays, _display_count, (uintptr_t)monitor);
    desktop_display_set(_displays, _display_count, target < 0 ? desktop_pointer_display() : target, visible);
    desktop_place_displays();
    if (visible || !_displays[0].visible) desktop_overlay_visible(v, visible);
    if (!visible && _displays[0].visible) {
        desktop_win_set_hwnd_alpha((v && v->native_window) ? (HWND)v->native_window : (HWND)view_win_hwnd(), 1.0f);
    }
    return _displays[0].visible;
}

void desktop_overlay_transparent(view *v, ns_bool enabled) {
    HWND hwnd = (v && v->native_window) ? (HWND)v->native_window : (HWND)view_win_hwnd();
    if (!hwnd) return;
    desktop_load_dwm();
    if (!_overlay_saved) {
        _saved_style = GetWindowLongPtrW(hwnd, GWL_STYLE);
        _saved_exstyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        GetWindowRect(hwnd, &_saved_rect);
        _overlay_saved = true;
    }
    _overlay_transparent = enabled ? true : false;
    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (enabled) {
        SetWindowLongPtrW(hwnd, GWL_STYLE, _saved_style & ~(WS_CAPTION | WS_THICKFRAME));
        SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex | WS_EX_LAYERED | WS_EX_TOPMOST);
        if (_wgc.DwmExtendFrameIntoClientArea) {
            ns_margins m = { -1, -1, -1, -1 };
            _wgc.DwmExtendFrameIntoClientArea(hwnd, &m);
        }
        SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED);
    } else {
        if (!_overlay_passthrough) ex &= ~WS_EX_TRANSPARENT;
        SetWindowLongPtrW(hwnd, GWL_STYLE, _saved_style);
        SetWindowLongPtrW(hwnd, GWL_EXSTYLE, _saved_exstyle | (_overlay_passthrough ? WS_EX_TRANSPARENT : 0));
        if (_wgc.DwmExtendFrameIntoClientArea) {
            ns_margins m = { 0, 0, 1, 0 };
            _wgc.DwmExtendFrameIntoClientArea(hwnd, &m);
        }
        SetWindowPos(hwnd, HWND_NOTOPMOST, _saved_rect.left, _saved_rect.top,
                     _saved_rect.right - _saved_rect.left,
                     _saved_rect.bottom - _saved_rect.top,
                     SWP_FRAMECHANGED);
    }
}

void desktop_overlay_passthrough(view *v, ns_bool passthrough) {
    HWND hwnd = (v && v->native_window) ? (HWND)v->native_window : (HWND)view_win_hwnd();
    if (!hwnd) return;
    _overlay_passthrough = passthrough ? true : false;
    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (passthrough) ex |= WS_EX_LAYERED | WS_EX_TRANSPARENT;
    else if (!_overlay_transparent) ex &= ~WS_EX_TRANSPARENT;
    SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex);
}

f64 desktop_pointer_x(view *v) {
    HWND hwnd = (v && v->native_window) ? (HWND)v->native_window : (HWND)view_win_hwnd();
    POINT pt;
    if (hwnd && GetCursorPos(&pt) && ScreenToClient(hwnd, &pt)) {
        f64 ratio = (v && v->display_ratio > 0.0) ? v->display_ratio : 1.0;
        return (f64)pt.x / ratio;
    }
    return v ? v->mouse_x : 0.0;
}

f64 desktop_pointer_y(view *v) {
    HWND hwnd = (v && v->native_window) ? (HWND)v->native_window : (HWND)view_win_hwnd();
    POINT pt;
    if (hwnd && GetCursorPos(&pt) && ScreenToClient(hwnd, &pt)) {
        f64 ratio = (v && v->display_ratio > 0.0) ? v->display_ratio : 1.0;
        return (f64)pt.y / ratio;
    }
    return v ? v->mouse_y : 0.0;
}

static ns_bool desktop_on_close_intercept(void) {
    if (_close_intercept) {
        _close_requested = true;
        return true;
    }
    return false;
}

void desktop_window_close_intercept(view *v, ns_bool enabled) {
    ns_unused(v);
    _close_intercept = enabled ? true : false;
    view_win_set_close_interceptor(_close_intercept ? desktop_on_close_intercept : NULL);
}

ns_bool desktop_take_close_request(void) {
    ns_bool r = _close_requested;
    _close_requested = false;
    return r;
}

void desktop_status_menu(const char *title, const char *items) {
    ns_unused(title);
    ns_unused(items);
}

i32 desktop_take_status_menu(void) {
    return -1;
}

ns_bool desktop_reduce_motion(void) {
    BOOL enabled = TRUE;
    if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &enabled, 0)) {
        return enabled ? false : true;
    }
    return false;
}

const char *desktop_last_error(void) {
    return _last_error;
}

#endif // NS_WIN
