#pragma once

// Internal Windows desktop bridge. The main thread creates a mailbox and
// consumes finished frames. Only the capture worker resizes or destroys it.
typedef struct gpu_dx12_capture gpu_dx12_capture;
ns_bool gpu_dx12_adapter_luid(u32 *low, i32 *high);
gpu_dx12_capture *gpu_dx12_capture_create(void);
void gpu_dx12_capture_destroy(gpu_dx12_capture *capture);
HANDLE gpu_dx12_capture_resize(gpu_dx12_capture *capture, i32 width, i32 height);
ns_bool gpu_dx12_capture_idle(gpu_dx12_capture *capture);
ns_bool gpu_dx12_capture_copy(gpu_dx12_capture *capture, u32 texture);

// Presentation outputs owned by the desktop overlay on the main thread.
ns_bool gpu_dx12_mirror_add(HWND hwnd);
void gpu_dx12_begin_display(HWND hwnd);
void gpu_dx12_present_mirror(HWND hwnd);
void gpu_dx12_mirrors_clear(void);
