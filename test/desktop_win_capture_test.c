// No desktop permission or graphics device needed. Simulate D3D11 completion
// and the renderer consuming a frame, including an unsuccessful GPU handoff.
#ifdef NS_WIN
#include "../lib/src/desktop.win.c"
#include <assert.h>

// The test never opens a real capture session.
ns_bool gpu_dx12_adapter_luid(u32 *low, i32 *high) { return false; }
gpu_dx12_capture *gpu_dx12_capture_create(void) { return NULL; }
void gpu_dx12_capture_destroy(gpu_dx12_capture *c) {}
HANDLE gpu_dx12_capture_resize(gpu_dx12_capture *c, i32 w, i32 h) { return NULL; }
ns_bool gpu_dx12_capture_idle(gpu_dx12_capture *c) { return true; }
ns_bool gpu_dx12_mirror_add(HWND hwnd) { return false; }
void gpu_dx12_begin_display(HWND hwnd) {}
void gpu_dx12_present_mirror(HWND hwnd) {}
void gpu_dx12_mirrors_clear(void) {}

static HRESULT query_result;
static D3D11_MAPPED_SUBRESOURCE pixels_view;
static int maps, unmaps;

static HRESULT STDMETHODCALLTYPE map_pixels(ID3D11DeviceContext *ctx, ID3D11Resource *resource,
        UINT subresource, D3D11_MAP mode, UINT flags, D3D11_MAPPED_SUBRESOURCE *out) {
    assert(mode == D3D11_MAP_READ && flags == D3D11_MAP_FLAG_DO_NOT_WAIT);
    if (!maps++) return DXGI_ERROR_WAS_STILL_DRAWING;
    *out = pixels_view;
    return S_OK;
}

static void STDMETHODCALLTYPE unmap_pixels(ID3D11DeviceContext *ctx, ID3D11Resource *resource, UINT subresource) {
    unmaps++;
}

static int copies, uploads, destroys;
static ns_bool copy_ok = true;

static HRESULT STDMETHODCALLTYPE query(ID3D11DeviceContext *ctx, ID3D11Asynchronous *event,
                                       void *data, UINT size, UINT flags) {
    assert(flags == D3D11_ASYNC_GETDATA_DONOTFLUSH);
    return query_result;
}

ns_bool gpu_dx12_capture_copy(gpu_dx12_capture *c, u32 texture) {
    assert(texture == 42);
    copies++;
    return copy_ok;
}

u32 gpu_texture_create(i32 w, i32 h, i32 layers, i32 format, u32 usage, i32 mips, i32 kind, const char *name) {
    assert(w == 2 && h == 2 && format == PIXELFORMAT_BGRA8);
    return 42;
}

void gpu_texture_upload(u32 tex, i32 mip, i32 layer, const void *data, u64 size) {
    assert(tex == 42 && size == 16 && ((const u32 *)data)[3] == 8);
    uploads++;
}

void gpu_texture_destroy(u32 texture) { destroys++; }

static void check_monitor_geometry(void) {
    // Portrait on the left, 420 physical pixels above a 2560x1440 primary.
    RECT bounds = {-1080, -420, 2560, 1500};
    RECT left = {-1080, -420, 0, 1500};
    RECT right = {0, 0, 2560, 1440};
    POINT point = {-1, 719};
    desktop_viewport a = desktop_pixel_rect(bounds, left, point);
    desktop_viewport b = desktop_pixel_rect(bounds, right, point);
    desktop_viewport canvas = desktop_pixel_rect(bounds, bounds, point);
    assert(a.width == 1080 && a.height == 1920 && a.x == 0 && a.y == 0);
    assert(b.width == 2560 && b.height == 1440 && b.x == a.width && b.y == 420);
    assert(canvas.width == 3640 && canvas.height == 1920);
    assert(a.mouse_x == 1079 && a.mouse_y == 1139);
    assert(b.x + b.mouse_x == canvas.mouse_x && b.y + b.mouse_y == canvas.mouse_y);
    assert(a.x + a.width == b.x && a.y + a.mouse_y == b.y + b.mouse_y);

    // An upper screen aligned to the right edge, with the pointer on its last row.
    bounds = (RECT){0, -1080, 2560, 1440};
    RECT above = {640, -1080, 2560, 0};
    point = (POINT){2559, -1};
    a = desktop_pixel_rect(bounds, above, point);
    b = desktop_pixel_rect(bounds, right, point);
    assert(a.x == 640 && a.y + a.height == b.y && a.x + a.width == b.width);
    assert(a.mouse_x == 1919 && a.mouse_y == 1079 && b.mouse_y == -1);
}

int main(void) {
    check_monitor_geometry();
    desktop_cap_lock_ensure();
    ns_win_capture *cap = &_captures[0];
    cap->used = true;
    cap->handle = 7;
    cap->pending_w = cap->pending_h = 2;
    cap->pending = true;
    ID3D11DeviceContextVtbl methods = {0};
    methods.GetData = query;
    methods.Map = map_pixels;
    methods.Unmap = unmap_pixels;
    ID3D11DeviceContext ctx = {&methods};
    _wgc.d3d_ctx = &ctx;

    query_result = S_FALSE;
    desktop_shared_poll(cap);
    assert(cap->pending && !desktop_capture_texture(7));
    query_result = S_OK;
    desktop_shared_poll(cap);
    assert(!cap->pending && cap->frame_seq != cap->uploaded_seq);
    assert(desktop_capture_texture(7) == 42 && cap->frame_seq == cap->uploaded_seq);
    assert(desktop_capture_texture(7) == 42 && copies == 1 && !uploads);

    copy_ok = false;
    desktop_publish_frame(cap, true);
    assert(desktop_capture_texture(7) == 42 && cap->cpu_only && !destroys);
    assert(cap->frame_seq == cap->uploaded_seq && copies == 2);

    // Padded row pitch and odd width, with and without downsampling.
    u32 pixels[24], full[20];
    for (u32 i = 0; i < 24; ++i) pixels[i] = i;
    D3D11_MAPPED_SUBRESOURCE src = {pixels, 6 * sizeof(u32), 0};
    desktop_copy_pixels((u8 *)full, 5, 4, &src, 5, 4);
    assert(full[4] == 4 && full[5] == 6 && full[19] == 22);
    pixels_view = src;
    cap->pending = cap->pending_cpu = true;
    cap->staging_w = 5;
    cap->staging_h = 3;
    desktop_cpu_poll(cap);
    assert(cap->pending && cap->pending_cpu && !unmaps && cap->frame_seq == cap->uploaded_seq);
    desktop_cpu_poll(cap);
    assert(!cap->pending && !cap->pending_cpu && unmaps == 1);
    assert(desktop_capture_texture(7) == 42 && uploads == 1);
    desktop_capture_close(7);
    assert(!desktop_capture_texture(7) && destroys == 1);
    puts("desktop_win_capture_test: passed");
    return 0;
}
#endif
