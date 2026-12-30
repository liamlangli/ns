// DirectX 12 GPU v2 backend (Windows).
//
// Implements the memory/root/state/pass seam of doc/gpu.md on D3D12:
//   - Shared root signature for graphics and compute:
//       b0: ns_uniforms (root CBV)
//       b2: ns_root / RootConstants (root CBV)
//       t0..t18: SRV table (t0 shadow/read, t1 texture_map, t2 mask_map, t3..t18 ns_texture_table[16])
//       u0..u18: UAV table (u1 write_texture, u3..u18 storage 0..15, u15 secondary_write_texture)
//       s0: comparison linear clamp (shadow)
//       s1: linear clamp
//       s2: nearest clamp
//   - Runtime HLSL compilation via D3DCompile (SM 5.1: vs_5_1 / ps_5_1 / cs_5_1).
//   - Staging and deferred GPU synchronization for GPU_MEM_SHARED/GPU_MEM_DEVICE buffers.
//   - Multi-pass offscreen rendering, layered depth/color passes, MSAA resolve,
//     compute dispatch, and indirect draw/dispatch.
#include "gpu.h"

#ifdef NS_GPU_DX12
#include "ns_sdk_shaders.generated.h"

#define COBJMACROS
#ifndef _MSC_VER
#define WIDL_C_INLINE_WRAPPERS
#endif
#include <initguid.h>
#include <windows.h>
#include <d3d12.h>
#include "gpu_dx12_capture.h"
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void *view_win_hwnd(void);
extern int view_win_width(void);
extern int view_win_height(void);
extern void view_win_set_frame_end(void (*end)(void));

#define GPU_DX12_CORE_STORAGE_BINDING_BASE 3
#define GPU_DX12_STORAGE_SLOT_COUNT 16
#define GPU_DX12_SRV_TABLE_COUNT 19
#define GPU_DX12_UAV_TABLE_COUNT 19
#define GPU_DX12_ROOT_BLOCK_SIZE 4096
#define GPU_DX12_MAX_TEXTURES 512
#define GPU_DX12_MAX_SHADERS 256
#define GPU_DX12_STATIC_DESC_COUNT (GPU_DX12_SRV_TABLE_COUNT + GPU_DX12_UAV_TABLE_COUNT)
#define GPU_DX12_SHADER_HEAP_PER_FRAME 262144
#define GPU_DX12_HEADLESS_HEAP_PER_FRAME 1024
#define GPU_DX12_SRV_CACHE_SIZE 32
#define GPU_DX12_CBV_SCRATCH_PER_FRAME (1024 * 1024)
#define GPU_DX12_RTV_HEAP_SIZE 2048
#define GPU_DX12_DSV_HEAP_SIZE 1024
#define GPU_DX12_CPU_SRV_HEAP_SIZE (GPU_DX12_MAX_TEXTURES * 3 + 64)
#define GPU_DX12_TEX_UPLOAD_PER_FRAME (32ull * 1024ull * 1024ull)
#define GPU_DX12_MAX_DEFERRED_STAGING (256ull * 1024ull * 1024ull)
#define GPU_DX12_COPY_DST_CAP 64
#define GPU_DX12_SHADER_NAME_CAPACITY 128

#define DX12_HEAP_NONE 0
#define DX12_HEAP_DEFAULT 1
#define DX12_HEAP_UPLOAD 2
#define DX12_HEAP_READBACK 3

typedef struct gpu_dx12_grave {
    IUnknown *obj;
    u64 size;
    u8 heap_kind;
} gpu_dx12_grave;

#define GPU_DX12_USE_ROOT (1u << 0)
#define GPU_DX12_USE_SCENE (1u << 1)
#define GPU_DX12_USE_SHADOW (1u << 2)
#define GPU_DX12_USE_SHADOW_ARRAY (1u << 3)
#define GPU_DX12_USE_TEXTURE_MAP (1u << 4)
#define GPU_DX12_USE_TEXTURE_MAP_ARRAY (1u << 5)
#define GPU_DX12_USE_MASK_MAP (1u << 6)
#define GPU_DX12_USE_READ_TEXTURE (1u << 7)
#define GPU_DX12_USE_WRITE_TEXTURE (1u << 8)
#define GPU_DX12_USE_SECONDARY_WRITE_TEXTURE (1u << 9)
#define GPU_DX12_USE_TEXTURE_TABLE (1u << 10)
#define GPU_DX12_USE_RO_STORAGE_0 (1u << 11)

#define GPU_DX12_EVENT_ANSI 1

typedef struct dx12_staged_read {
    ID3D12Resource *buffer;
    u64 capacity;
    u64 offset;
    u64 size;
    UINT64 fence;
} dx12_staged_read;

typedef struct gpu_dx12_memory {
    ID3D12Resource *gpu_resource;
    D3D12_RESOURCE_STATES gpu_state;
    ID3D12Resource *upload_resource;
    dx12_staged_read read;
    u8 *mapped;
    u64 size;    // allocated byte size (padded + 256-aligned)
    u64 logical; // logical size requested by caller
    u32 flags;
    u64 dirty_lo;
    u64 dirty_hi;
    f32 cached_root_words[3];
    ns_bool has_cached_root_words;
    u64 last_write_offset;
    f32 last_write_words[3];
    ns_bool has_last_write_words;
    ns_bool gpu_written;
    ns_bool used;
    char debug_name[128];
} gpu_dx12_memory;

typedef struct gpu_dx12_texture {
    ID3D12Resource *resource;
    D3D12_RESOURCE_STATES state;
    gpu_pixel_format pixel_format;
    DXGI_FORMAT resource_format;
    DXGI_FORMAT srv_format;
    DXGI_FORMAT rtv_dsv_format;
    i32 width, height, depth_or_layers;
    i32 mips, layers, kind;
    u32 usage;
    u32 sample_count;
    ns_bool is_depth;
    ns_bool has_uav;
    ns_bool has_rtv_dsv;
    ns_bool used;
    D3D12_CPU_DESCRIPTOR_HANDLE srv_cpu;
    D3D12_CPU_DESCRIPTOR_HANDLE srv_array_cpu;
    D3D12_CPU_DESCRIPTOR_HANDLE uav_cpu;
    u32 rtv_dsv_base;
    u32 rtv_dsv_cap;
    char debug_name[128];
} gpu_dx12_texture;

typedef struct gpu_dx12_pso_entry {
    gpu_v2_state_desc state;
    DXGI_FORMAT colors[4];
    u32 num_rtvs;
    DXGI_FORMAT depth;
    ns_bool has_stencil;
    u32 sample_count;
    ns_bool depth_test;
    ID3D12PipelineState *pso;
} gpu_dx12_pso_entry;

typedef struct dx12_bytecode {
    u8 *data;
    size_t size;
} dx12_bytecode;

typedef struct gpu_dx12_shader {
    dx12_bytecode vs;
    dx12_bytecode fs;
    dx12_bytecode cs;
    ID3D12PipelineState *compute_pso;
    ID3D12Resource *program;
    u64 program_bytes;
    u32 tg_x, tg_y, tg_z;
    u32 usage;
    u32 storage_count;
    u32 uav_storage_mask;
    gpu_dx12_pso_entry *pipelines;
    u32 pipeline_count;
    u32 pipeline_capacity;
    ns_bool used;
    char name[GPU_DX12_SHADER_NAME_CAPACITY];
} gpu_dx12_shader;

typedef struct dx12_srv_cache_entry {
    ns_bool valid;
    u32 srv_usage;
    u32 shadow_id;
    u32 read_id;
    u32 tex_id;
    u32 mask_id;
    u32 tex_gen;
    u32 table[GPU_TEXTURE_TABLE_SIZE];
    D3D12_GPU_DESCRIPTOR_HANDLE gpu_handle;
} dx12_srv_cache_entry;

// Two timestamps for the command list and one pair per profiled dispatch.
// Keep diagnostics bounded even when an application records many dispatches.
enum { DX12_TIMED_DISPATCHES = 16, DX12_FRAME_QUERIES = 2 + 2 * DX12_TIMED_DISPATCHES };

typedef struct gpu_dx12_frame {
    ID3D12CommandAllocator *allocator;
    UINT64 fence_value;
    gpu_dx12_grave *graveyard;
    u32 graveyard_count;
    u32 graveyard_capacity;
    u64 deferred_staging_bytes;
    u32 timed_dispatches;
    char dispatch_labels[DX12_TIMED_DISPATCHES][64];
} gpu_dx12_frame;

typedef struct dx12_screen {
    UINT width, height, index;
    ID3D12DescriptorHeap *rtv_heap, *dsv_heap;
    ID3D12Resource *targets[GPU_SWAP_BUFFER_COUNT];
    D3D12_RESOURCE_STATES states[GPU_SWAP_BUFFER_COUNT];
    ID3D12Resource *depth;
    D3D12_RESOURCE_STATES depth_state;
} dx12_screen;

typedef struct dx12_mirror {
    HWND hwnd;
    IDXGISwapChain3 *chain;
    dx12_screen screen;
    ns_bool ready;
    struct dx12_mirror *next;
} dx12_mirror;

typedef struct gpu_state_dx12 {
    ns_bool valid;
    ns_bool failed;
    ID3D12Device *device;
    ID3D12CommandQueue *queue;
    IDXGISwapChain3 *swapchain;
    dx12_mirror *mirrors;
    dx12_mirror *selected;
    dx12_screen primary;
    ns_bool native_outputs;
    UINT rtv_inc;
    UINT dsv_inc;

    ID3D12DescriptorHeap *tex_rtv_heap;
    u8 tex_rtv_used[GPU_DX12_RTV_HEAP_SIZE];
    ID3D12DescriptorHeap *tex_dsv_heap;
    u8 tex_dsv_used[GPU_DX12_DSV_HEAP_SIZE];
    ID3D12DescriptorHeap *cpu_srv_heap;
    UINT srv_inc;

    ID3D12DescriptorHeap *shader_srv_heap;
    u32 shader_heap_cursor;
    u32 shader_heap_per_frame;
    D3D12_GPU_DESCRIPTOR_HANDLE static_dummy_srv_gpu;
    D3D12_GPU_DESCRIPTOR_HANDLE static_dummy_uav_gpu;
    dx12_srv_cache_entry srv_cache[GPU_DX12_SRV_CACHE_SIZE];
    u32 srv_cache_next;
    u32 tex_generation;
    ns_bool srv_table_dirty;
    D3D12_GPU_DESCRIPTOR_HANDLE srv_cache_last_gpu;
    u32 srv_cache_last_usage;
    u32 srv_cache_last_gen;

    u32 copy_dst_slots[GPU_DX12_COPY_DST_CAP];
    u32 copy_dst_count;

    ns_bool cl_gfx_root_sig;
    ns_bool cl_cmp_root_sig;
    ID3D12PipelineState *cl_pso;
    D3D12_PRIMITIVE_TOPOLOGY cl_topology;
    ns_bool cl_stencil_valid;
    u32 cl_stencil_ref;
    D3D12_GPU_VIRTUAL_ADDRESS cl_gfx_cbv0;
    D3D12_GPU_VIRTUAL_ADDRESS cl_gfx_cbv1;
    D3D12_GPU_VIRTUAL_ADDRESS cl_gfx_srv4;
    D3D12_GPU_DESCRIPTOR_HANDLE cl_gfx_srv_table;
    D3D12_GPU_DESCRIPTOR_HANDLE cl_gfx_uav_table;

    ID3D12Resource *cbv_scratch;
    u8 *cbv_scratch_mapped;
    D3D12_GPU_VIRTUAL_ADDRESS cbv_scratch_va;
    u32 cbv_scratch_cursor;

    ID3D12Resource *tex_upload_ring;
    u8 *tex_upload_mapped;
    u64 tex_upload_cursor;

    LUID adapter_luid;
    ns_bool has_adapter_luid;
    u64 root_hash;
    ns_bool no_shader_pack;
    ns_bool vsync;
    ns_bool allow_tearing;

    ns_bool perf_enabled;
    ns_bool time_dispatches;
    FILE *perf_log;
    u64 perf_frame_index;
    u32 perf_log_frames;
    LARGE_INTEGER qpc_freq;
    ID3D12QueryHeap *ts_heap;
    ID3D12Resource *ts_readback;
    UINT64 ts_freq;
    ns_bool ts_frame_active;
    ns_bool ts_slot_valid[GPU_SWAP_BUFFER_COUNT];
    gpu_perf_stats perf_frame;
    gpu_perf_stats perf_accum;
    u64 vram_default_bytes;
    u64 vram_upload_bytes;
    u64 live_buffers;

    ID3D12RootSignature *root_sig;
    ID3D12CommandSignature *draw_indirect_sig;
    ID3D12CommandSignature *draw_indexed_indirect_sig;
    ID3D12CommandSignature *dispatch_indirect_sig;

    ID3D12GraphicsCommandList *command_list;
    ID3D12Fence *fence;
    HANDLE fence_event;
    UINT64 fence_value;

    gpu_dx12_frame frames[GPU_SWAP_BUFFER_COUNT];
    u32 frame_slot;
    ns_bool commands_open;
    ns_bool swapchain_touched;
    ns_bool separate_outputs;
    ns_bool frame_committed;

    ns_bool pass_open;
    ns_bool pass_is_screen;
    u32 screen_pass_count;
    ns_bool screen_depth_cleared;
    ns_bool pass_depth_test;
    ns_bool pass_has_stencil;
    u32 pass_num_rtvs;
    DXGI_FORMAT pass_colors[4];
    DXGI_FORMAT pass_depth;
    u32 pass_samples;
    u32 pass_color_ids[4];
    u32 pass_depth_id;
    u32 pass_msaa_color_id;
    u32 pass_msaa_resolve_id;

    u32 current_shader;
    gpu_v2_state_desc current_state;
    u32 stencil_ref;
    ns_bool root_valid;
    u32 root_slot;
    u64 root_offset;
    ns_bool storage_valid[GPU_DX12_STORAGE_SLOT_COUNT];
    u32 storage_slots[GPU_DX12_STORAGE_SLOT_COUNT];
    u64 storage_offsets[GPU_DX12_STORAGE_SLOT_COUNT];
    u32 texture_table[GPU_TEXTURE_TABLE_SIZE];
    u32 texture_table_count;

    gpu_dx12_memory *memory;
    u32 memory_capacity;
    gpu_dx12_texture textures[GPU_DX12_MAX_TEXTURES];
    gpu_dx12_shader shaders[GPU_DX12_MAX_SHADERS];

    ID3D12Resource *dummy_tex_2d;
    D3D12_CPU_DESCRIPTOR_HANDLE dummy_tex_srv;
    D3D12_CPU_DESCRIPTOR_HANDLE dummy_tex_array_srv;
    D3D12_CPU_DESCRIPTOR_HANDLE dummy_tex_uav;

    ID3D12Resource *dummy_depth_2d;
    D3D12_CPU_DESCRIPTOR_HANDLE dummy_depth_srv;
    D3D12_CPU_DESCRIPTOR_HANDLE dummy_depth_array_srv;

    ID3D12Resource *dummy_cbv;
    ID3D12Resource *dummy_uav_buf;
    D3D12_CPU_DESCRIPTOR_HANDLE dummy_buf_uav;
    D3D12_CPU_DESCRIPTOR_HANDLE dummy_srv_table_base;
    D3D12_CPU_DESCRIPTOR_HANDLE dummy_uav_table_base;
} gpu_state_dx12;

static gpu_state_dx12 _state;
static const gpu_v2_ops _dx12_v2_ops;
static void gpu_dx12_end_frame(void);
static void dx12_pass_end(void);
static u64 dx12_fnv1a_64_update(u64 h, const void *data, size_t len);
static ns_bool dx12_shader_perf_enabled(void);
static f64 dx12_now_ms(void);
static ns_bool dx12_compile_hlsl(const char *src, const char *entry, const char *profile,
                                 const char *name, dx12_bytecode *out);

// ---- logging & helpers ------------------------------------------------------

static void dx12_log(const char *msg) {
    ns_warn("gpu", "%s\n", msg);
}

static ns_bool dx12_device_error(HRESULT hr) {
    return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
           hr == DXGI_ERROR_DEVICE_HUNG || hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
}

// An optional resource can fail without losing the device. Failed submissions
// and device removal invalidate every frame slot, including pending readbacks.
static ns_bool dx12_check(HRESULT hr, const char *op, const char *name, ns_bool fatal) {
    if (SUCCEEDED(hr)) return true;
    if (_state.failed) return false;
    HRESULT reason = _state.device ? ID3D12Device_GetDeviceRemovedReason(_state.device) : S_OK;
    fatal = fatal || FAILED(reason) || dx12_device_error(hr);
    ns_warn("gpu", "DX12 %s failed%s%s (HRESULT=0x%08lx, GetDeviceRemovedReason=0x%08lx)%s\n",
            op, name ? " for " : "", name ? name : "", (unsigned long)hr, (unsigned long)reason,
            fatal ? ", stopping submission" : "");
    fflush(stdout);
    if (fatal && _state.valid) {
        _state.failed = true;
        _state.valid = false;
        _state.commands_open = false;
        _state.pass_open = false;
        // Leave destruction hooks installed, but report no available device.
        gpu_v2_set_backend(&_dx12_v2_ops, 0, 0);
    }
    return false;
}

static ns_bool dx12_trace(void) {
    static i32 enabled = -1;
    if (enabled < 0) {
        const char *v = getenv("NS_DX12_TRACE");
        enabled = (v && v[0] && v[0] != '0') ? 1 : 0;
    }
    return enabled != 0;
}

static void dx12_trace_line(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vfprintf(stderr, fmt, args);
    va_end(args);
    fflush(stderr);
}

static LARGE_INTEGER dx12_qpc_now(void) {
    LARGE_INTEGER v = {0};
    QueryPerformanceCounter(&v);
    return v;
}

static f64 dx12_qpc_ms(LARGE_INTEGER start, LARGE_INTEGER end) {
    if (_state.qpc_freq.QuadPart <= 0) return 0.0;
    return (f64)(end.QuadPart - start.QuadPart) * 1000.0 / (f64)_state.qpc_freq.QuadPart;
}

static void dx12_perf_init(ns_bool profiled) {
    QueryPerformanceFrequency(&_state.qpc_freq);
    const char *dp = getenv("NS_DX12_PERF");
    const char *up = getenv("NS_UI_PERF");
    const ns_bool dx12_perf = dp && dp[0] && dp[0] != '0';
    _state.time_dispatches = dx12_shader_perf_enabled();
    _state.perf_enabled = _state.time_dispatches || dx12_perf || (up && up[0] && up[0] != '0');
    // Timing is silent. Only write summaries to an explicitly requested file.
    if (!profiled && dx12_perf) {
        const char *log_path = getenv("NS_DX12_PERF_LOG");
        if (log_path && log_path[0]) {
            _state.perf_log = fopen(log_path, "w");
        }
    }
    const char *vs = getenv("NS_DX12_VSYNC");
    if (!vs || !vs[0]) vs = getenv("NS_GPU_VSYNC");
    _state.vsync = !(vs && vs[0] == '0');
    if (profiled) {
        _state.perf_enabled = true;
        _state.vsync = false;
    }
}

static void dx12_perf_log_frame(void) {
    if (!_state.perf_log) return;
    _state.perf_frame_index++;
    _state.perf_log_frames++;
    gpu_perf_stats *a = &_state.perf_accum;
    const gpu_perf_stats *f = &_state.perf_frame;
    a->gpu_exec_ms += f->gpu_exec_ms;
    a->fence_wait_ms += f->fence_wait_ms;
    a->graveyard_drain_ms += f->graveyard_drain_ms;
    a->submit_ms += f->submit_ms;
    a->present_ms += f->present_ms;
    a->draw_calls += f->draw_calls;
    a->vertices += f->vertices;
    a->upload_copies += f->upload_copies;
    a->upload_bytes += f->upload_bytes;
    a->buffer_creates += f->buffer_creates;
    a->buffer_destroys += f->buffer_destroys;
    a->cl_submits += f->cl_submits;
    a->pso_creates += f->pso_creates;
    a->srv_cache_hits += f->srv_cache_hits;
    a->srv_cache_misses += f->srv_cache_misses;
    memset(&_state.perf_frame, 0, sizeof(_state.perf_frame));
    if (_state.perf_log_frames >= 60) {
        f64 n = (f64)_state.perf_log_frames;
        fprintf(_state.perf_log,
                "[dx12 avg60 f=%llu] gpu=%.2fms wait=%.2fms grave=%.2fms sub=%.2fms pres=%.2fms draws=%.1f verts=%.0f up=%.1f(%.1fKB) buf+%llu/-%llu pso+%llu srv=%llu/%llu vram_def=%.1fMB vram_up=%.1fMB live=%llu\n",
                (unsigned long long)_state.perf_frame_index,
                a->gpu_exec_ms / n, a->fence_wait_ms / n, a->graveyard_drain_ms / n, a->submit_ms / n, a->present_ms / n,
                (f64)a->draw_calls / n, (f64)a->vertices / n,
                (f64)a->upload_copies / n, (f64)a->upload_bytes / (n * 1024.0),
                (unsigned long long)a->buffer_creates, (unsigned long long)a->buffer_destroys,
                (unsigned long long)a->pso_creates,
                (unsigned long long)a->srv_cache_hits, (unsigned long long)a->srv_cache_misses,
                (f64)_state.vram_default_bytes / (1024.0 * 1024.0),
                (f64)_state.vram_upload_bytes / (1024.0 * 1024.0),
                (unsigned long long)_state.live_buffers);
        fflush(_state.perf_log);
        memset(a, 0, sizeof(*a));
        _state.perf_log_frames = 0;
    }
}

static void dx12_perf_snapshot(gpu_perf_stats *out, ns_bool reset_frame) {
    if (!out) return;
    *out = _state.perf_frame;
    out->vram_default_bytes = _state.vram_default_bytes;
    out->vram_upload_bytes = _state.vram_upload_bytes;
    out->live_buffers = _state.live_buffers;
    if (reset_frame) memset(&_state.perf_frame, 0, sizeof(_state.perf_frame));
}

static void dx12_track_buffer_create(u8 heap_kind, u64 size) {
    if (heap_kind == DX12_HEAP_DEFAULT) _state.vram_default_bytes += size;
    else if (heap_kind == DX12_HEAP_UPLOAD || heap_kind == DX12_HEAP_READBACK) _state.vram_upload_bytes += size;
    else return;
    _state.live_buffers++;
    _state.perf_frame.buffer_creates++;
}

static void dx12_track_buffer_destroy(u8 heap_kind, u64 size) {
    if (heap_kind == DX12_HEAP_DEFAULT) {
        _state.vram_default_bytes = _state.vram_default_bytes >= size ? _state.vram_default_bytes - size : 0;
    } else if (heap_kind == DX12_HEAP_UPLOAD || heap_kind == DX12_HEAP_READBACK) {
        _state.vram_upload_bytes = _state.vram_upload_bytes >= size ? _state.vram_upload_bytes - size : 0;
    } else {
        return;
    }
    if (_state.live_buffers > 0) _state.live_buffers--;
    _state.perf_frame.buffer_destroys++;
}

static void dx12_create_timestamp_heap(void) {
    if (!_state.perf_enabled || !_state.device || !_state.queue) return;
    if (FAILED(ID3D12CommandQueue_GetTimestampFrequency(_state.queue, &_state.ts_freq)) || _state.ts_freq == 0) {
        return;
    }
    D3D12_QUERY_HEAP_DESC qh = {0};
    qh.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qh.Count = GPU_SWAP_BUFFER_COUNT * DX12_FRAME_QUERIES;
    if (FAILED(ID3D12Device_CreateQueryHeap(_state.device, &qh, &IID_ID3D12QueryHeap, (void **)&_state.ts_heap))) {
        _state.ts_heap = NULL;
        return;
    }
    D3D12_HEAP_PROPERTIES hp = {0};
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rd = {0};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = (UINT64)qh.Count * sizeof(UINT64);
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(ID3D12Device_CreateCommittedResource(_state.device, &hp, D3D12_HEAP_FLAG_NONE,
                                                    &rd, D3D12_RESOURCE_STATE_COPY_DEST, NULL,
                                                    &IID_ID3D12Resource, (void **)&_state.ts_readback))) {
        ID3D12QueryHeap_Release(_state.ts_heap);
        _state.ts_heap = NULL;
        _state.ts_readback = NULL;
    }
}

static void dx12_read_timestamp(u32 slot) {
    if (!_state.perf_enabled || !_state.ts_readback || !_state.ts_freq || !_state.ts_slot_valid[slot]) return;
    _state.ts_slot_valid[slot] = false;
    gpu_dx12_frame *f = &_state.frames[slot];
    UINT base = slot * DX12_FRAME_QUERIES;
    SIZE_T offset = base * sizeof(UINT64);
    D3D12_RANGE range = {offset, offset + (2 + 2 * f->timed_dispatches) * sizeof(UINT64)};
    UINT64 *mapped = NULL;
    if (SUCCEEDED(ID3D12Resource_Map(_state.ts_readback, 0, &range, (void **)&mapped))) {
        UINT64 t0 = mapped[base];
        UINT64 t1 = mapped[base + 1];
        for (u32 i = 0; i < f->timed_dispatches; ++i) {
            UINT q = base + 2 + 2 * i;
            UINT64 begin = mapped[q], end = mapped[q + 1];
            if (end >= begin) {
                f64 ms = (f64)(end - begin) * 1000.0 / (f64)_state.ts_freq;
                fprintf(stderr, "[dx12 dispatch] %s %.3fms\n", f->dispatch_labels[i], ms);
            }
        }
        D3D12_RANGE empty = {0, 0};
        ID3D12Resource_Unmap(_state.ts_readback, 0, &empty);
        if (t1 >= t0) {
            _state.perf_frame.gpu_exec_ms = (f64)(t1 - t0) * 1000.0 / (f64)_state.ts_freq;
        }
    }
}

static u64 dx12_align_up(u64 v, u64 align) {
    return (v + align - 1ull) & ~(align - 1ull);
}

static void dx12_resource_set_name(ID3D12Resource *resource, const char *name) {
    if (!resource || !name || !name[0]) return;
    int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, -1, NULL, 0);
    if (length <= 0) return;
    WCHAR *wide_name = (WCHAR *)malloc((size_t)length * sizeof(*wide_name));
    if (!wide_name) return;
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, -1, wide_name, length) > 0) {
        ID3D12Resource_SetName(resource, wide_name);
    }
    free(wide_name);
}

static D3D12_CPU_DESCRIPTOR_HANDLE dx12_cpu_handle(ID3D12DescriptorHeap *heap, UINT inc, u32 index) {
#ifdef _MSC_VER
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(heap, &h);
#else
    D3D12_CPU_DESCRIPTOR_HANDLE h = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(heap);
#endif
    h.ptr += (SIZE_T)index * (SIZE_T)inc;
    return h;
}

static D3D12_GPU_DESCRIPTOR_HANDLE dx12_gpu_handle(ID3D12DescriptorHeap *heap, UINT inc, u32 index) {
#ifdef _MSC_VER
    D3D12_GPU_DESCRIPTOR_HANDLE h;
    ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(heap, &h);
#else
    D3D12_GPU_DESCRIPTOR_HANDLE h = ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(heap);
#endif
    h.ptr += (UINT64)index * (UINT64)inc;
    return h;
}

static void dx12_reset_cl_cache(void) {
    _state.cl_gfx_root_sig = false;
    _state.cl_cmp_root_sig = false;
    _state.cl_pso = NULL;
    _state.cl_topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    _state.cl_stencil_valid = false;
    _state.cl_stencil_ref = 0;
    _state.cl_gfx_cbv0 = 0;
    _state.cl_gfx_cbv1 = 0;
    _state.cl_gfx_srv4 = 0;
    _state.cl_gfx_srv_table.ptr = 0;
    _state.cl_gfx_uav_table.ptr = 0;
}

static void dx12_defer_release_tracked(IUnknown *obj, u64 size, u8 heap_kind) {
    if (!obj) return;
    if (!_state.valid && !_state.failed) {
        obj->lpVtbl->Release(obj);
        dx12_track_buffer_destroy(heap_kind, size);
        return;
    }
    u32 slot = _state.frame_slot;
    if (!_state.commands_open && !_state.failed) {
        // An empty commit rotates the frame ring without submitting work.
        // Keep staging buffers alive through the last actual submission.
        UINT64 latest = 0;
        for (u32 i = 0; i < GPU_SWAP_BUFFER_COUNT; i++) {
            if (_state.frames[i].fence_value > latest) {
                latest = _state.frames[i].fence_value;
                slot = i;
            }
        }
        UINT64 completed = latest ? ID3D12Fence_GetCompletedValue(_state.fence) : 0;
        if (completed == UINT64_MAX) {
            dx12_check(DXGI_ERROR_DEVICE_REMOVED, "GetCompletedValue", NULL, true);
        } else if (completed >= latest) {
            obj->lpVtbl->Release(obj);
            dx12_track_buffer_destroy(heap_kind, size);
            return;
        }
    }
    gpu_dx12_frame *f = &_state.frames[slot];
    if (f->graveyard_count == f->graveyard_capacity) {
        u32 cap = f->graveyard_capacity ? f->graveyard_capacity * 2 : 64;
        gpu_dx12_grave *grown = (gpu_dx12_grave *)realloc(f->graveyard, sizeof(gpu_dx12_grave) * cap);
        if (!grown) {
            obj->lpVtbl->Release(obj);
            dx12_track_buffer_destroy(heap_kind, size);
            return;
        }
        f->graveyard = grown;
        f->graveyard_capacity = cap;
    }
    f->graveyard[f->graveyard_count++] = (gpu_dx12_grave){.obj = obj, .size = size, .heap_kind = heap_kind};
}

static void dx12_defer_release(IUnknown *obj) {
    dx12_defer_release_tracked(obj, 0, DX12_HEAP_NONE);
}

static void dx12_drain_graveyard(u32 slot) {
    gpu_dx12_frame *f = &_state.frames[slot];
    if (f->graveyard_count == 0) {
        f->deferred_staging_bytes = 0;
        return;
    }
    LARGE_INTEGER t0 = _state.perf_enabled ? dx12_qpc_now() : (LARGE_INTEGER){0};
    for (u32 i = 0; i < f->graveyard_count; i++) {
        gpu_dx12_grave g = f->graveyard[i];
        if (g.obj) g.obj->lpVtbl->Release(g.obj);
        if (g.heap_kind != DX12_HEAP_NONE) dx12_track_buffer_destroy(g.heap_kind, g.size);
    }
    f->graveyard_count = 0;
    f->deferred_staging_bytes = 0;
    if (_state.perf_enabled) {
        _state.perf_frame.graveyard_drain_ms += dx12_qpc_ms(t0, dx12_qpc_now());
    }
}

static ns_bool dx12_wait_for_fence(UINT64 target) {
    if (!target) return true;
    UINT64 completed = ID3D12Fence_GetCompletedValue(_state.fence);
    // GetCompletedValue returns UINT64_MAX on device removal, even when the
    // requested work never completed. Never recycle a slot on that sentinel.
    if (completed == UINT64_MAX) return dx12_check(DXGI_ERROR_DEVICE_REMOVED, "GetCompletedValue", NULL, true);
    if (completed >= target) return true;
    LARGE_INTEGER t0 = _state.perf_enabled ? dx12_qpc_now() : (LARGE_INTEGER){0};
    HRESULT hr = ID3D12Fence_SetEventOnCompletion(_state.fence, target, _state.fence_event);
    if (!dx12_check(hr, "SetEventOnCompletion", NULL, true)) return false;
    while (completed < target) {
        DWORD wait = WaitForSingleObject(_state.fence_event, 1000);
        if (wait == WAIT_FAILED) return dx12_check(HRESULT_FROM_WIN32(GetLastError()), "WaitForSingleObject", NULL, true);
        if (wait == WAIT_TIMEOUT && !dx12_check(ID3D12Device_GetDeviceRemovedReason(_state.device),
                                                "fence wait", NULL, true)) return false;
        completed = ID3D12Fence_GetCompletedValue(_state.fence);
        if (completed == UINT64_MAX) return dx12_check(DXGI_ERROR_DEVICE_REMOVED, "GetCompletedValue", NULL, true);
    }
    if (_state.perf_enabled) {
        _state.perf_frame.fence_wait_ms += dx12_qpc_ms(t0, dx12_qpc_now());
    }
    return true;
}

static ns_bool dx12_wait_for_frame(u32 slot) {
    if (!dx12_wait_for_fence(_state.frames[slot].fence_value)) return false;
    _state.frames[slot].fence_value = 0;
    dx12_read_timestamp(slot);
    dx12_drain_graveyard(slot);
    return true;
}

static ns_bool dx12_wait_for_submitted(void) {
    if (!dx12_wait_for_fence(_state.fence_value)) return false;
    for (u32 i = 0; i < GPU_SWAP_BUFFER_COUNT; i++) {
        _state.frames[i].fence_value = 0;
        dx12_read_timestamp(i);
        dx12_drain_graveyard(i);
    }
    return true;
}

static ns_bool dx12_signal(void) {
    const UINT64 target = _state.fence_value + 1;
    HRESULT hr = ID3D12CommandQueue_Signal(_state.queue, _state.fence, target);
    if (!dx12_check(hr, "Signal", NULL, true)) return false;
    _state.fence_value = target;
    return true;
}

static ns_bool dx12_wait_for_gpu(void) {
    if (!_state.queue || !_state.fence || !_state.fence_event) return false;
    return dx12_signal() && dx12_wait_for_submitted();
}

static void dx12_bind_shader_heap(void) {
    ID3D12DescriptorHeap *heaps[] = {_state.shader_srv_heap};
    ID3D12GraphicsCommandList_SetDescriptorHeaps(_state.command_list, 1, heaps);
    _state.shader_heap_cursor = 0;
    memset(_state.srv_cache, 0, sizeof(_state.srv_cache));
    _state.srv_cache_next = 0;
    _state.srv_table_dirty = true;
    _state.srv_cache_last_gpu.ptr = 0;
    _state.srv_cache_last_usage = 0;
    _state.cl_gfx_srv_table.ptr = 0;
    _state.cl_gfx_uav_table.ptr = 0;
}

static ns_bool dx12_ensure_frame(void) {
    if (!_state.valid) return false;
    if (_state.commands_open) return true;
    gpu_dx12_frame *f = &_state.frames[_state.frame_slot];
    if (!dx12_wait_for_frame(_state.frame_slot)) return false;
    ID3D12CommandAllocator *alloc = f->allocator;
    if (!dx12_check(ID3D12CommandAllocator_Reset(alloc), "allocator Reset", NULL, true)) return false;
    if (!dx12_check(ID3D12GraphicsCommandList_Reset(_state.command_list, alloc, NULL),
                    "command list Reset", NULL, true)) return false;
    dx12_bind_shader_heap();
    _state.copy_dst_count = 0;
    dx12_reset_cl_cache();
    _state.cbv_scratch_cursor = 0;
    _state.tex_upload_cursor = 0;
    _state.screen_pass_count = 0;
    _state.screen_depth_cleared = false;
    _state.swapchain_touched = false;
    _state.ts_frame_active = false;
    if (_state.perf_enabled && _state.ts_heap && _state.ts_readback) {
        f->timed_dispatches = 0;
        ID3D12GraphicsCommandList_EndQuery(_state.command_list, _state.ts_heap,
                                           D3D12_QUERY_TYPE_TIMESTAMP, _state.frame_slot * DX12_FRAME_QUERIES);
        _state.ts_frame_active = true;
    }
    _state.commands_open = true;
    return true;
}

static void dx12_frame_begin(void) {
    dx12_ensure_frame();
}

static void dx12_resolve_timestamps(void) {
    if (!_state.ts_frame_active) return;
    UINT base = _state.frame_slot * DX12_FRAME_QUERIES;
    UINT count = 2 + 2 * _state.frames[_state.frame_slot].timed_dispatches;
    ID3D12GraphicsCommandList_EndQuery(_state.command_list, _state.ts_heap,
                                       D3D12_QUERY_TYPE_TIMESTAMP, base + 1);
    ID3D12GraphicsCommandList_ResolveQueryData(_state.command_list, _state.ts_heap,
                                               D3D12_QUERY_TYPE_TIMESTAMP, base, count,
                                               _state.ts_readback, (UINT64)base * sizeof(UINT64));
    _state.ts_slot_valid[_state.frame_slot] = true;
    _state.ts_frame_active = false;
}

static ns_bool dx12_submit(void) {
    dx12_resolve_timestamps();
    if (!dx12_check(ID3D12GraphicsCommandList_Close(_state.command_list), "command list Close", NULL, true)) return false;
    ID3D12CommandList *lists[] = {(ID3D12CommandList *)_state.command_list};
    ID3D12CommandQueue_ExecuteCommandLists(_state.queue, 1, lists);
    _state.perf_frame.cl_submits++;
    _state.commands_open = false;
    if (!dx12_signal()) return false;
    _state.frames[_state.frame_slot].fence_value = _state.fence_value;
    return true;
}

static ns_bool dx12_flush_and_wait(void) {
    if (!_state.valid) return false;
    if (_state.pass_open) dx12_pass_end();
    ns_bool signaled = _state.commands_open ? dx12_submit() : dx12_signal();
    if (!signaled) return false;
    _state.copy_dst_count = 0;
    _state.srv_table_dirty = true;
    _state.srv_cache_last_gpu.ptr = 0;
    dx12_reset_cl_cache();
    return dx12_wait_for_submitted();
}

static void dx12_transition(ID3D12Resource *res, D3D12_RESOURCE_STATES *cur, D3D12_RESOURCE_STATES next) {
    if (!res || !cur || *cur == next) return;
    D3D12_RESOURCE_BARRIER b = {0};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = res;
    b.Transition.StateBefore = *cur;
    b.Transition.StateAfter = next;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    ID3D12GraphicsCommandList_ResourceBarrier(_state.command_list, 1, &b);
    *cur = next;
}

static void dx12_uav_barrier(ID3D12Resource *res) {
    D3D12_RESOURCE_BARRIER b = {0};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = res;
    ID3D12GraphicsCommandList_ResourceBarrier(_state.command_list, 1, &b);
}

// ---- format & state mapping -------------------------------------------------

typedef struct gpu_dx12_fmt {
    DXGI_FORMAT resource;
    DXGI_FORMAT srv;
    DXGI_FORMAT rtv_dsv;
    ns_bool is_depth;
    ns_bool is_srgb;
    ns_bool is_compressed;
} gpu_dx12_fmt;

static gpu_dx12_fmt dx12_format_info(gpu_pixel_format fmt) {
    switch (fmt) {
        case PIXELFORMAT_R8: return (gpu_dx12_fmt){DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8_UNORM, false, false, false};
        case PIXELFORMAT_R8SN: return (gpu_dx12_fmt){DXGI_FORMAT_R8_SNORM, DXGI_FORMAT_R8_SNORM, DXGI_FORMAT_R8_SNORM, false, false, false};
        case PIXELFORMAT_R8UI: return (gpu_dx12_fmt){DXGI_FORMAT_R8_UINT, DXGI_FORMAT_R8_UINT, DXGI_FORMAT_R8_UINT, false, false, false};
        case PIXELFORMAT_R8SI: return (gpu_dx12_fmt){DXGI_FORMAT_R8_SINT, DXGI_FORMAT_R8_SINT, DXGI_FORMAT_R8_SINT, false, false, false};
        case PIXELFORMAT_R16: return (gpu_dx12_fmt){DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_R16_UNORM, false, false, false};
        case PIXELFORMAT_R16SN: return (gpu_dx12_fmt){DXGI_FORMAT_R16_SNORM, DXGI_FORMAT_R16_SNORM, DXGI_FORMAT_R16_SNORM, false, false, false};
        case PIXELFORMAT_R16UI: return (gpu_dx12_fmt){DXGI_FORMAT_R16_UINT, DXGI_FORMAT_R16_UINT, DXGI_FORMAT_R16_UINT, false, false, false};
        case PIXELFORMAT_R16SI: return (gpu_dx12_fmt){DXGI_FORMAT_R16_SINT, DXGI_FORMAT_R16_SINT, DXGI_FORMAT_R16_SINT, false, false, false};
        case PIXELFORMAT_R16F: return (gpu_dx12_fmt){DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R16_FLOAT, false, false, false};
        case PIXELFORMAT_RG8: return (gpu_dx12_fmt){DXGI_FORMAT_R8G8_UNORM, DXGI_FORMAT_R8G8_UNORM, DXGI_FORMAT_R8G8_UNORM, false, false, false};
        case PIXELFORMAT_RG8SN: return (gpu_dx12_fmt){DXGI_FORMAT_R8G8_SNORM, DXGI_FORMAT_R8G8_SNORM, DXGI_FORMAT_R8G8_SNORM, false, false, false};
        case PIXELFORMAT_RG8UI: return (gpu_dx12_fmt){DXGI_FORMAT_R8G8_UINT, DXGI_FORMAT_R8G8_UINT, DXGI_FORMAT_R8G8_UINT, false, false, false};
        case PIXELFORMAT_RG8SI: return (gpu_dx12_fmt){DXGI_FORMAT_R8G8_SINT, DXGI_FORMAT_R8G8_SINT, DXGI_FORMAT_R8G8_SINT, false, false, false};
        case PIXELFORMAT_R32UI: return (gpu_dx12_fmt){DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_UINT, false, false, false};
        case PIXELFORMAT_R32SI: return (gpu_dx12_fmt){DXGI_FORMAT_R32_SINT, DXGI_FORMAT_R32_SINT, DXGI_FORMAT_R32_SINT, false, false, false};
        case PIXELFORMAT_R32F: return (gpu_dx12_fmt){DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32_FLOAT, false, false, false};
        case PIXELFORMAT_RG16: return (gpu_dx12_fmt){DXGI_FORMAT_R16G16_UNORM, DXGI_FORMAT_R16G16_UNORM, DXGI_FORMAT_R16G16_UNORM, false, false, false};
        case PIXELFORMAT_RG16SN: return (gpu_dx12_fmt){DXGI_FORMAT_R16G16_SNORM, DXGI_FORMAT_R16G16_SNORM, DXGI_FORMAT_R16G16_SNORM, false, false, false};
        case PIXELFORMAT_RG16UI: return (gpu_dx12_fmt){DXGI_FORMAT_R16G16_UINT, DXGI_FORMAT_R16G16_UINT, DXGI_FORMAT_R16G16_UINT, false, false, false};
        case PIXELFORMAT_RG16SI: return (gpu_dx12_fmt){DXGI_FORMAT_R16G16_SINT, DXGI_FORMAT_R16G16_SINT, DXGI_FORMAT_R16G16_SINT, false, false, false};
        case PIXELFORMAT_RG16F: return (gpu_dx12_fmt){DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R16G16_FLOAT, false, false, false};
        case PIXELFORMAT_RGBA8: return (gpu_dx12_fmt){DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, false, false, false};
        case PIXELFORMAT_SRGB8A8: return (gpu_dx12_fmt){DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, false, true, false};
        case PIXELFORMAT_RGBA8SN: return (gpu_dx12_fmt){DXGI_FORMAT_R8G8B8A8_SNORM, DXGI_FORMAT_R8G8B8A8_SNORM, DXGI_FORMAT_R8G8B8A8_SNORM, false, false, false};
        case PIXELFORMAT_RGBA8UI: return (gpu_dx12_fmt){DXGI_FORMAT_R8G8B8A8_UINT, DXGI_FORMAT_R8G8B8A8_UINT, DXGI_FORMAT_R8G8B8A8_UINT, false, false, false};
        case PIXELFORMAT_RGBA8SI: return (gpu_dx12_fmt){DXGI_FORMAT_R8G8B8A8_SINT, DXGI_FORMAT_R8G8B8A8_SINT, DXGI_FORMAT_R8G8B8A8_SINT, false, false, false};
        case PIXELFORMAT_BGRA8: return (gpu_dx12_fmt){DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM, false, false, false};
        case PIXELFORMAT_RGB10A2: return (gpu_dx12_fmt){DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R10G10B10A2_UNORM, false, false, false};
        case PIXELFORMAT_RG11B10F: return (gpu_dx12_fmt){DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R11G11B10_FLOAT, false, false, false};
        case PIXELFORMAT_RGB9E5: return (gpu_dx12_fmt){DXGI_FORMAT_R9G9B9E5_SHAREDEXP, DXGI_FORMAT_R9G9B9E5_SHAREDEXP, DXGI_FORMAT_UNKNOWN, false, false, false};
        case PIXELFORMAT_RG32UI: return (gpu_dx12_fmt){DXGI_FORMAT_R32G32_UINT, DXGI_FORMAT_R32G32_UINT, DXGI_FORMAT_R32G32_UINT, false, false, false};
        case PIXELFORMAT_RG32SI: return (gpu_dx12_fmt){DXGI_FORMAT_R32G32_SINT, DXGI_FORMAT_R32G32_SINT, DXGI_FORMAT_R32G32_SINT, false, false, false};
        case PIXELFORMAT_RG32F: return (gpu_dx12_fmt){DXGI_FORMAT_R32G32_FLOAT, DXGI_FORMAT_R32G32_FLOAT, DXGI_FORMAT_R32G32_FLOAT, false, false, false};
        case PIXELFORMAT_RGBA16: return (gpu_dx12_fmt){DXGI_FORMAT_R16G16B16A16_UNORM, DXGI_FORMAT_R16G16B16A16_UNORM, DXGI_FORMAT_R16G16B16A16_UNORM, false, false, false};
        case PIXELFORMAT_RGBA16SN: return (gpu_dx12_fmt){DXGI_FORMAT_R16G16B16A16_SNORM, DXGI_FORMAT_R16G16B16A16_SNORM, DXGI_FORMAT_R16G16B16A16_SNORM, false, false, false};
        case PIXELFORMAT_RGBA16UI: return (gpu_dx12_fmt){DXGI_FORMAT_R16G16B16A16_UINT, DXGI_FORMAT_R16G16B16A16_UINT, DXGI_FORMAT_R16G16B16A16_UINT, false, false, false};
        case PIXELFORMAT_RGBA16SI: return (gpu_dx12_fmt){DXGI_FORMAT_R16G16B16A16_SINT, DXGI_FORMAT_R16G16B16A16_SINT, DXGI_FORMAT_R16G16B16A16_SINT, false, false, false};
        case PIXELFORMAT_RGBA16F: return (gpu_dx12_fmt){DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, false, false, false};
        case PIXELFORMAT_RGBA32UI: return (gpu_dx12_fmt){DXGI_FORMAT_R32G32B32A32_UINT, DXGI_FORMAT_R32G32B32A32_UINT, DXGI_FORMAT_R32G32B32A32_UINT, false, false, false};
        case PIXELFORMAT_RGBA32SI: return (gpu_dx12_fmt){DXGI_FORMAT_R32G32B32A32_SINT, DXGI_FORMAT_R32G32B32A32_SINT, DXGI_FORMAT_R32G32B32A32_SINT, false, false, false};
        case PIXELFORMAT_RGBA32F: return (gpu_dx12_fmt){DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT, false, false, false};
        case PIXELFORMAT_DEPTH: return (gpu_dx12_fmt){DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_D32_FLOAT, true, false, false};
        case PIXELFORMAT_DEPTH16: return (gpu_dx12_fmt){DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_D16_UNORM, true, false, false};
        case PIXELFORMAT_DEPTH_STENCIL: return (gpu_dx12_fmt){DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_R24_UNORM_X8_TYPELESS, DXGI_FORMAT_D24_UNORM_S8_UINT, true, false, false};
        case PIXELFORMAT_BC1_RGBA: return (gpu_dx12_fmt){DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_UNKNOWN, false, false, true};
        case PIXELFORMAT_BC2_RGBA: return (gpu_dx12_fmt){DXGI_FORMAT_BC2_UNORM, DXGI_FORMAT_BC2_UNORM, DXGI_FORMAT_UNKNOWN, false, false, true};
        case PIXELFORMAT_BC3_RGBA: return (gpu_dx12_fmt){DXGI_FORMAT_BC3_UNORM, DXGI_FORMAT_BC3_UNORM, DXGI_FORMAT_UNKNOWN, false, false, true};
        case PIXELFORMAT_BC3_SRGBA: return (gpu_dx12_fmt){DXGI_FORMAT_BC3_UNORM_SRGB, DXGI_FORMAT_BC3_UNORM_SRGB, DXGI_FORMAT_UNKNOWN, false, true, true};
        case PIXELFORMAT_BC4_R: return (gpu_dx12_fmt){DXGI_FORMAT_BC4_UNORM, DXGI_FORMAT_BC4_UNORM, DXGI_FORMAT_UNKNOWN, false, false, true};
        case PIXELFORMAT_BC4_RSN: return (gpu_dx12_fmt){DXGI_FORMAT_BC4_SNORM, DXGI_FORMAT_BC4_SNORM, DXGI_FORMAT_UNKNOWN, false, false, true};
        case PIXELFORMAT_BC5_RG: return (gpu_dx12_fmt){DXGI_FORMAT_BC5_UNORM, DXGI_FORMAT_BC5_UNORM, DXGI_FORMAT_UNKNOWN, false, false, true};
        case PIXELFORMAT_BC5_RGSN: return (gpu_dx12_fmt){DXGI_FORMAT_BC5_SNORM, DXGI_FORMAT_BC5_SNORM, DXGI_FORMAT_UNKNOWN, false, false, true};
        case PIXELFORMAT_BC6H_RGBF: return (gpu_dx12_fmt){DXGI_FORMAT_BC6H_SF16, DXGI_FORMAT_BC6H_SF16, DXGI_FORMAT_UNKNOWN, false, false, true};
        case PIXELFORMAT_BC6H_RGBUF: return (gpu_dx12_fmt){DXGI_FORMAT_BC6H_UF16, DXGI_FORMAT_BC6H_UF16, DXGI_FORMAT_UNKNOWN, false, false, true};
        case PIXELFORMAT_BC7_RGBA: return (gpu_dx12_fmt){DXGI_FORMAT_BC7_UNORM, DXGI_FORMAT_BC7_UNORM, DXGI_FORMAT_UNKNOWN, false, false, true};
        case PIXELFORMAT_BC7_SRGBA: return (gpu_dx12_fmt){DXGI_FORMAT_BC7_UNORM_SRGB, DXGI_FORMAT_BC7_UNORM_SRGB, DXGI_FORMAT_UNKNOWN, false, true, true};
        default: return (gpu_dx12_fmt){DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, false, false, false};
    }
}

static D3D12_PRIMITIVE_TOPOLOGY dx12_topology(gpu_primitive_type t) {
    switch (t) {
        case PRIMITIVE_POINTS: return D3D_PRIMITIVE_TOPOLOGY_POINTLIST;
        case PRIMITIVE_LINES: return D3D_PRIMITIVE_TOPOLOGY_LINELIST;
        case PRIMITIVE_LINE_STRIP:
        case PRIMITIVE_LINE_LOOP: return D3D_PRIMITIVE_TOPOLOGY_LINESTRIP;
        case PRIMITIVE_TRIANGLES: return D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        case PRIMITIVE_TRIANGLE_STRIP:
        case PRIMITIVE_TRIANGLE_FAN: return D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
    }
    return D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
}

static D3D12_PRIMITIVE_TOPOLOGY_TYPE dx12_topology_type(gpu_primitive_type t) {
    switch (t) {
        case PRIMITIVE_POINTS: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
        case PRIMITIVE_LINES:
        case PRIMITIVE_LINE_STRIP:
        case PRIMITIVE_LINE_LOOP: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
        default: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    }
}

static D3D12_CULL_MODE dx12_cull(gpu_cull_mode mode) {
    switch (mode) {
        case CULL_FRONT: return D3D12_CULL_MODE_FRONT;
        case CULL_BACK: return D3D12_CULL_MODE_BACK;
        default: return D3D12_CULL_MODE_NONE;
    }
}

static D3D12_COMPARISON_FUNC dx12_compare(gpu_compare_func fn) {
    switch (fn) {
        case COMPARE_NEVER: return D3D12_COMPARISON_FUNC_NEVER;
        case COMPARE_LESS: return D3D12_COMPARISON_FUNC_LESS;
        case COMPARE_EQUAL: return D3D12_COMPARISON_FUNC_EQUAL;
        case COMPARE_LESS_EQUAL: return D3D12_COMPARISON_FUNC_LESS_EQUAL;
        case COMPARE_GREATER: return D3D12_COMPARISON_FUNC_GREATER;
        case COMPARE_NOT_EQUAL: return D3D12_COMPARISON_FUNC_NOT_EQUAL;
        case COMPARE_GREATER_EQUAL: return D3D12_COMPARISON_FUNC_GREATER_EQUAL;
        default: return D3D12_COMPARISON_FUNC_ALWAYS;
    }
}

static D3D12_STENCIL_OP dx12_stencil_op(gpu_stencil_op op) {
    switch (op) {
        case STENCIL_OP_ZERO: return D3D12_STENCIL_OP_ZERO;
        case STENCIL_OP_REPLACE: return D3D12_STENCIL_OP_REPLACE;
        case STENCIL_OP_INCR_CLAMP: return D3D12_STENCIL_OP_INCR_SAT;
        case STENCIL_OP_DECR_CLAMP: return D3D12_STENCIL_OP_DECR_SAT;
        case STENCIL_OP_INVERT: return D3D12_STENCIL_OP_INVERT;
        case STENCIL_OP_INCR_WRAP: return D3D12_STENCIL_OP_INCR;
        case STENCIL_OP_DECR_WRAP: return D3D12_STENCIL_OP_DECR;
        default: return D3D12_STENCIL_OP_KEEP;
    }
}

// ---- device & swapchain setup -----------------------------------------------

static ns_bool dx12_create_root_signature(void) {
    D3D12_DESCRIPTOR_RANGE ranges[2];
    memset(ranges, 0, sizeof(ranges));
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = GPU_DX12_SRV_TABLE_COUNT;
    ranges[0].BaseShaderRegister = 0;
    ranges[0].RegisterSpace = 0;
    ranges[0].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = GPU_DX12_UAV_TABLE_COUNT;
    ranges[1].BaseShaderRegister = 0;
    ranges[1].RegisterSpace = 0;
    ranges[1].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

    D3D12_ROOT_PARAMETER params[5];
    memset(params, 0, sizeof(params));
    // 0: b0 (ns_uniforms)
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[0].Descriptor.ShaderRegister = 0;
    params[0].Descriptor.RegisterSpace = 0;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    // 1: b2 (ns_root / RootConstants)
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[1].Descriptor.ShaderRegister = 2;
    params[1].Descriptor.RegisterSpace = 0;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    // 2: t0..t18
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[2].DescriptorTable.NumDescriptorRanges = 1;
    params[2].DescriptorTable.pDescriptorRanges = &ranges[0];
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    // 3: u0..u18
    params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[3].DescriptorTable.NumDescriptorRanges = 1;
    params[3].DescriptorTable.pDescriptorRanges = &ranges[1];
    params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    // 4: t19 (read-only storage buffer 0 as directly addressable Root SRV)
    params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[4].Descriptor.ShaderRegister = 19;
    params[4].Descriptor.RegisterSpace = 0;
    params[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_STATIC_SAMPLER_DESC samplers[3];
    memset(samplers, 0, sizeof(samplers));
    // s0: comparison sampler for shadow maps
    samplers[0].Filter = D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
    samplers[0].AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samplers[0].AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samplers[0].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samplers[0].ComparisonFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
    samplers[0].MaxAnisotropy = 1;
    samplers[0].MinLOD = 0.0f;
    samplers[0].MaxLOD = D3D12_FLOAT32_MAX;
    samplers[0].ShaderRegister = 0;
    samplers[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    // s1: linear clamp
    samplers[1] = samplers[0];
    samplers[1].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    samplers[1].ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    samplers[1].ShaderRegister = 1;
    // s2: nearest clamp
    samplers[2] = samplers[1];
    samplers[2].Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    samplers[2].ShaderRegister = 2;

    D3D12_ROOT_SIGNATURE_DESC desc = {0};
    desc.NumParameters = 5;
    desc.pParameters = params;
    desc.NumStaticSamplers = 3;
    desc.pStaticSamplers = samplers;
    desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    ID3DBlob *sig = NULL;
    ID3DBlob *err = NULL;
    HRESULT hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1_0, &sig, &err);
    if (FAILED(hr)) {
        dx12_log(err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "failed to serialize root signature");
        if (sig) ID3D10Blob_Release(sig);
        if (err) ID3D10Blob_Release(err);
        return false;
    }
    _state.root_hash = dx12_fnv1a_64_update(14695981039346656037ull, ID3D10Blob_GetBufferPointer(sig),
                                            ID3D10Blob_GetBufferSize(sig));
    hr = ID3D12Device_CreateRootSignature(_state.device, 0,
                                          ID3D10Blob_GetBufferPointer(sig),
                                          ID3D10Blob_GetBufferSize(sig),
                                          &IID_ID3D12RootSignature,
                                          (void **)&_state.root_sig);
    ID3D10Blob_Release(sig);
    if (err) ID3D10Blob_Release(err);
    if (FAILED(hr)) return false;

    D3D12_INDIRECT_ARGUMENT_DESC draw_arg = {0};
    draw_arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
    D3D12_COMMAND_SIGNATURE_DESC draw_sig_desc = {0};
    draw_sig_desc.ByteStride = sizeof(D3D12_DRAW_ARGUMENTS);
    draw_sig_desc.NumArgumentDescs = 1;
    draw_sig_desc.pArgumentDescs = &draw_arg;
    if (FAILED(ID3D12Device_CreateCommandSignature(_state.device, &draw_sig_desc, NULL,
                                                   &IID_ID3D12CommandSignature,
                                                   (void **)&_state.draw_indirect_sig))) {
        return false;
    }

    draw_arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
    draw_sig_desc.ByteStride = sizeof(D3D12_DRAW_INDEXED_ARGUMENTS);
    if (FAILED(ID3D12Device_CreateCommandSignature(_state.device, &draw_sig_desc, NULL,
                                                   &IID_ID3D12CommandSignature,
                                                   (void **)&_state.draw_indexed_indirect_sig))) {
        return false;
    }

    D3D12_INDIRECT_ARGUMENT_DESC disp_arg = {0};
    disp_arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
    D3D12_COMMAND_SIGNATURE_DESC disp_sig_desc = {0};
    disp_sig_desc.ByteStride = sizeof(D3D12_DISPATCH_ARGUMENTS);
    disp_sig_desc.NumArgumentDescs = 1;
    disp_sig_desc.pArgumentDescs = &disp_arg;
    if (FAILED(ID3D12Device_CreateCommandSignature(_state.device, &disp_sig_desc, NULL,
                                                   &IID_ID3D12CommandSignature,
                                                   (void **)&_state.dispatch_indirect_sig))) {
        return false;
    }
    return true;
}

static ns_bool dx12_create_heaps(void) {
    D3D12_DESCRIPTOR_HEAP_DESC hd = {0};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    _state.rtv_inc = ID3D12Device_GetDescriptorHandleIncrementSize(_state.device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    hd.NumDescriptors = GPU_DX12_RTV_HEAP_SIZE + 1; // One CPU-only scratch view for mip generation.
    if (FAILED(ID3D12Device_CreateDescriptorHeap(_state.device, &hd, &IID_ID3D12DescriptorHeap, (void **)&_state.tex_rtv_heap))) return false;

    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    _state.dsv_inc = ID3D12Device_GetDescriptorHandleIncrementSize(_state.device, D3D12_DESCRIPTOR_HEAP_TYPE_DSV);

    hd.NumDescriptors = GPU_DX12_DSV_HEAP_SIZE;
    if (FAILED(ID3D12Device_CreateDescriptorHeap(_state.device, &hd, &IID_ID3D12DescriptorHeap, (void **)&_state.tex_dsv_heap))) return false;

    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = GPU_DX12_CPU_SRV_HEAP_SIZE;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    if (FAILED(ID3D12Device_CreateDescriptorHeap(_state.device, &hd, &IID_ID3D12DescriptorHeap, (void **)&_state.cpu_srv_heap))) return false;
    _state.srv_inc = ID3D12Device_GetDescriptorHandleIncrementSize(_state.device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    return true;
}

static ns_bool dx12_create_committed_buffer(D3D12_HEAP_TYPE heap_type, u64 size,
                                           D3D12_RESOURCE_FLAGS flags,
                                           D3D12_RESOURCE_STATES initial_state,
                                           const char *name, ID3D12Resource **out) {
    if (_state.failed) return false;
    D3D12_HEAP_PROPERTIES heap = {0};
    heap.Type = heap_type;
    D3D12_RESOURCE_DESC desc = {0};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = size;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = flags;
    HRESULT hr = ID3D12Device_CreateCommittedResource(_state.device, &heap, D3D12_HEAP_FLAG_NONE,
                                                      &desc, initial_state, NULL,
                                                      &IID_ID3D12Resource, (void **)out);
    if (!dx12_check(hr, "CreateCommittedResource (buffer)", name, false)) return false;
    dx12_resource_set_name(*out, name);
    return true;
}

static void dx12_release_swapchain_targets(dx12_screen *screen) {
    if (screen->rtv_heap) ID3D12DescriptorHeap_Release(screen->rtv_heap);
    if (screen->dsv_heap) ID3D12DescriptorHeap_Release(screen->dsv_heap);
    screen->rtv_heap = screen->dsv_heap = NULL;
    for (UINT i = 0; i < GPU_SWAP_BUFFER_COUNT; i++) {
        if (screen->targets[i]) {
            ID3D12Resource_Release(screen->targets[i]);
            screen->targets[i] = NULL;
        }
        screen->states[i] = D3D12_RESOURCE_STATE_PRESENT;
    }
    if (screen->depth) {
        ID3D12Resource_Release(screen->depth);
        screen->depth = NULL;
    }
}

static ns_bool dx12_create_swapchain_targets(dx12_screen *screen, IDXGISwapChain3 *chain, UINT w, UINT h) {
    D3D12_DESCRIPTOR_HEAP_DESC hd = {0};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = GPU_SWAP_BUFFER_COUNT;
    if (FAILED(ID3D12Device_CreateDescriptorHeap(_state.device, &hd, &IID_ID3D12DescriptorHeap, (void **)&screen->rtv_heap))) return false;
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    hd.NumDescriptors = 1;
    if (FAILED(ID3D12Device_CreateDescriptorHeap(_state.device, &hd, &IID_ID3D12DescriptorHeap, (void **)&screen->dsv_heap))) return false;
    for (UINT i = 0; i < GPU_SWAP_BUFFER_COUNT; i++) {
        HRESULT hr = IDXGISwapChain3_GetBuffer(chain, i, &IID_ID3D12Resource,
                                               (void **)&screen->targets[i]);
        if (!dx12_check(hr, "GetBuffer", "swap chain", true)) return false;
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = dx12_cpu_handle(screen->rtv_heap, _state.rtv_inc, i);
        ID3D12Device_CreateRenderTargetView(_state.device, screen->targets[i], NULL, rtv);
        screen->states[i] = D3D12_RESOURCE_STATE_PRESENT;
    }

    D3D12_HEAP_PROPERTIES heap = {0};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC ddesc = {0};
    ddesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    ddesc.Width = w > 0 ? w : 1;
    ddesc.Height = h > 0 ? h : 1;
    ddesc.DepthOrArraySize = 1;
    ddesc.MipLevels = 1;
    ddesc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    ddesc.SampleDesc.Count = 1;
    ddesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    D3D12_CLEAR_VALUE clear = {0};
    clear.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    clear.DepthStencil.Depth = 0.0f;
    clear.DepthStencil.Stencil = 0;
    HRESULT hr = ID3D12Device_CreateCommittedResource(_state.device, &heap, D3D12_HEAP_FLAG_NONE,
                                                      &ddesc, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                                                      &clear, &IID_ID3D12Resource, (void **)&screen->depth);
    if (!dx12_check(hr, "CreateCommittedResource", "screen depth", true)) return false;
    dx12_resource_set_name(screen->depth, "ns screen depth stencil");
    D3D12_DEPTH_STENCIL_VIEW_DESC dsv = {0};
    dsv.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    ID3D12Device_CreateDepthStencilView(_state.device, screen->depth, &dsv,
                                        dx12_cpu_handle(screen->dsv_heap, _state.dsv_inc, 0));
    screen->depth_state = D3D12_RESOURCE_STATE_DEPTH_WRITE;
    screen->width = w;
    screen->height = h;
    return true;
}

ns_bool gpu_dx12_mirror_add(HWND hwnd) {
    if (!_state.swapchain || !hwnd) return false;
    DXGI_SWAP_CHAIN_DESC1 desc;
    if (FAILED(IDXGISwapChain3_GetDesc1(_state.swapchain, &desc))) return false;
    IDXGIFactory4 *factory = NULL;
    if (FAILED(IDXGISwapChain3_GetParent(_state.swapchain, &IID_IDXGIFactory4, (void **)&factory))) return false;
    desc.Flags = 0;
    IDXGISwapChain1 *chain = NULL;
    HRESULT hr = IDXGIFactory4_CreateSwapChainForHwnd(factory, (IUnknown *)_state.queue, hwnd,
                                                       &desc, NULL, NULL, &chain);
    IDXGIFactory4_Release(factory);
    if (FAILED(hr)) return false;
    dx12_mirror *output = calloc(1, sizeof(*output));
    if (output) IDXGISwapChain1_QueryInterface(chain, &IID_IDXGISwapChain3, (void **)&output->chain);
    IDXGISwapChain1_Release(chain);
    if (!output || !output->chain) { free(output); return false; }
    output->hwnd = hwnd;
    output->next = _state.mirrors;
    _state.mirrors = output;
    return true;
}

void gpu_dx12_mirrors_clear(void) {
    if (_state.mirrors && _state.valid) dx12_wait_for_gpu();
    _state.selected = NULL;
    _state.native_outputs = false;
    while (_state.mirrors) {
        dx12_mirror *output = _state.mirrors;
        _state.mirrors = output->next;
        dx12_release_swapchain_targets(&output->screen);
        IDXGISwapChain3_Release(output->chain);
        free(output);
    }
}

static void dx12_screen_transition(dx12_screen *screen, D3D12_RESOURCE_STATES state) {
    dx12_transition(screen->targets[screen->index], &screen->states[screen->index], state);
}

// Keep the original copy path for clients that never select a native output.
static void dx12_copy_mirrors(HWND target) {
    dx12_screen *src = &_state.primary;
    for (dx12_mirror *out = _state.mirrors; out; out = out->next) {
        if (target && out->hwnd != target) continue;
        dx12_screen *dst = &out->screen;
        if (!IsWindowVisible(out->hwnd) || !dst->depth || dst->width != src->width || dst->height != src->height) continue;
        dst->index = IDXGISwapChain3_GetCurrentBackBufferIndex(out->chain);
        dx12_screen_transition(src, D3D12_RESOURCE_STATE_COPY_SOURCE);
        dx12_screen_transition(dst, D3D12_RESOURCE_STATE_COPY_DEST);
        ID3D12GraphicsCommandList_CopyResource(_state.command_list, dst->targets[dst->index], src->targets[src->index]);
        out->ready = true;
    }
}

void gpu_dx12_begin_display(HWND hwnd) {
    if (_state.pass_open) return;
    _state.native_outputs = true;
    _state.selected = NULL;
    for (dx12_mirror *out = _state.mirrors; out; out = out->next) {
        if (out->hwnd == hwnd) { _state.selected = out; break; }
    }
    _state.screen_pass_count = 0;
    _state.screen_depth_cleared = false;
}

void gpu_dx12_present_mirror(HWND hwnd) {
    if (_state.native_outputs || !hwnd || !_state.swapchain_touched || !_state.commands_open || _state.pass_open) return;
    _state.separate_outputs = true;
    dx12_copy_mirrors(hwnd);
    _state.screen_pass_count = 0;
    _state.screen_depth_cleared = false;
}

static ns_bool dx12_resize_screen(dx12_screen *screen, IDXGISwapChain3 *chain, UINT w, UINT h, UINT flags) {
    if (screen->width == w && screen->height == h && screen->depth) return true;
    if (!dx12_flush_and_wait()) return false;
    dx12_release_swapchain_targets(screen);
    HRESULT hr = IDXGISwapChain3_ResizeBuffers(chain, GPU_SWAP_BUFFER_COUNT, w, h, DXGI_FORMAT_B8G8R8A8_UNORM, flags);
    if (!dx12_check(hr, "ResizeBuffers", NULL, true)) return false;
    return dx12_create_swapchain_targets(screen, chain, w, h);
}

// Resize all surfaces before the first screen pass, never between outputs
// that are part of the same command list. A promoted driver can change size
// independently of the other displays.
static ns_bool dx12_ensure_swapchain_size(void) {
    int w = view_win_width();
    int h = view_win_height();
    if (w <= 0 || h <= 0) return false;
    UINT flags = _state.allow_tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u;
    if (!dx12_resize_screen(&_state.primary, _state.swapchain, (UINT)w, (UINT)h, flags)) return false;
    for (dx12_mirror *out = _state.mirrors; out; out = out->next) {
        if (!IsWindowVisible(out->hwnd)) continue;
        RECT client = {0, 0, w, h};
        if (_state.native_outputs && !GetClientRect(out->hwnd, &client)) return false;
        if (client.right <= 0 || client.bottom <= 0) return false;
        if (!dx12_resize_screen(&out->screen, out->chain, (UINT)client.right, (UINT)client.bottom, 0)) return false;
    }
    return true;
}

// A compiler typically needs just a few UAV tables. Keep the original
// graphics capacity for views and promote long headless batches on demand.
static ns_bool dx12_create_shader_heap(u32 per_frame) {
    D3D12_DESCRIPTOR_HEAP_DESC hd = {0};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = GPU_DX12_STATIC_DESC_COUNT + GPU_SWAP_BUFFER_COUNT * per_frame;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ID3D12DescriptorHeap *heap = NULL;
    if (FAILED(ID3D12Device_CreateDescriptorHeap(_state.device, &hd,
                                                  &IID_ID3D12DescriptorHeap, (void **)&heap))) return false;
    dx12_defer_release((IUnknown *)_state.shader_srv_heap);
    _state.shader_srv_heap = heap;
    _state.shader_heap_per_frame = per_frame;
    // Populate the static dummy SRV/UAV prefix in the shader-visible heap so
    // draws without SRV or UAV bindings consume zero dynamic descriptors.
    ID3D12Device_CopyDescriptorsSimple(_state.device, GPU_DX12_SRV_TABLE_COUNT,
                                       dx12_cpu_handle(_state.shader_srv_heap, _state.srv_inc, 0),
                                       _state.dummy_srv_table_base, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    ID3D12Device_CopyDescriptorsSimple(_state.device, GPU_DX12_UAV_TABLE_COUNT,
                                       dx12_cpu_handle(_state.shader_srv_heap, _state.srv_inc, GPU_DX12_SRV_TABLE_COUNT),
                                       _state.dummy_uav_table_base, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    _state.static_dummy_srv_gpu = dx12_gpu_handle(_state.shader_srv_heap, _state.srv_inc, 0);
    _state.static_dummy_uav_gpu = dx12_gpu_handle(_state.shader_srv_heap, _state.srv_inc, GPU_DX12_SRV_TABLE_COUNT);

    if (_state.commands_open) dx12_bind_shader_heap();
    return true;
}

static ns_bool dx12_reserve_descriptors(u32 count) {
    if (_state.shader_heap_per_frame == GPU_DX12_SHADER_HEAP_PER_FRAME ||
        _state.shader_heap_cursor + count <= _state.shader_heap_per_frame) return true;
    return dx12_create_shader_heap(GPU_DX12_SHADER_HEAP_PER_FRAME);
}

static ns_bool dx12_create_dummies(void) {
    u32 slot = GPU_DX12_MAX_TEXTURES * 3;
    D3D12_HEAP_PROPERTIES heap = {0};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;

    // 1x1 color fallback (supports SRV and UAV)
    D3D12_RESOURCE_DESC cdesc = {0};
    cdesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    cdesc.Width = 1;
    cdesc.Height = 1;
    cdesc.DepthOrArraySize = 1;
    cdesc.MipLevels = 1;
    cdesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    cdesc.SampleDesc.Count = 1;
    cdesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(ID3D12Device_CreateCommittedResource(_state.device, &heap, D3D12_HEAP_FLAG_NONE,
                                                    &cdesc, D3D12_RESOURCE_STATE_COMMON,
                                                    NULL, &IID_ID3D12Resource,
                                                    (void **)&_state.dummy_tex_2d))) return false;
    dx12_resource_set_name(_state.dummy_tex_2d, "ns dummy texture");

    _state.dummy_tex_srv = dx12_cpu_handle(_state.cpu_srv_heap, _state.srv_inc, slot++);
    D3D12_SHADER_RESOURCE_VIEW_DESC srv = {0};
    srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    ID3D12Device_CreateShaderResourceView(_state.device, _state.dummy_tex_2d, &srv, _state.dummy_tex_srv);

    _state.dummy_tex_array_srv = dx12_cpu_handle(_state.cpu_srv_heap, _state.srv_inc, slot++);
    D3D12_SHADER_RESOURCE_VIEW_DESC srv_arr = {0};
    srv_arr.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srv_arr.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    srv_arr.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv_arr.Texture2DArray.MipLevels = 1;
    srv_arr.Texture2DArray.ArraySize = 1;
    ID3D12Device_CreateShaderResourceView(_state.device, _state.dummy_tex_2d, &srv_arr, _state.dummy_tex_array_srv);

    _state.dummy_tex_uav = dx12_cpu_handle(_state.cpu_srv_heap, _state.srv_inc, slot++);
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {0};
    uav.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    ID3D12Device_CreateUnorderedAccessView(_state.device, _state.dummy_tex_2d, NULL, &uav, _state.dummy_tex_uav);

    // 1x1 depth fallback
    D3D12_RESOURCE_DESC ddesc = cdesc;
    ddesc.Format = DXGI_FORMAT_R32_TYPELESS;
    ddesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    D3D12_CLEAR_VALUE dclear = {0};
    dclear.Format = DXGI_FORMAT_D32_FLOAT;
    if (FAILED(ID3D12Device_CreateCommittedResource(_state.device, &heap, D3D12_HEAP_FLAG_NONE,
                                                    &ddesc, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                                    &dclear, &IID_ID3D12Resource,
                                                    (void **)&_state.dummy_depth_2d))) return false;
    dx12_resource_set_name(_state.dummy_depth_2d, "ns dummy depth");

    _state.dummy_depth_srv = dx12_cpu_handle(_state.cpu_srv_heap, _state.srv_inc, slot++);
    srv.Format = DXGI_FORMAT_R32_FLOAT;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    ID3D12Device_CreateShaderResourceView(_state.device, _state.dummy_depth_2d, &srv, _state.dummy_depth_srv);

    _state.dummy_depth_array_srv = dx12_cpu_handle(_state.cpu_srv_heap, _state.srv_inc, slot++);
    srv_arr.Format = DXGI_FORMAT_R32_FLOAT;
    srv_arr.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    ID3D12Device_CreateShaderResourceView(_state.device, _state.dummy_depth_2d, &srv_arr, _state.dummy_depth_array_srv);

    // Dummy CBV & raw UAV buffer
    if (!dx12_create_committed_buffer(D3D12_HEAP_TYPE_UPLOAD, GPU_DX12_ROOT_BLOCK_SIZE,
                                      D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ,
                                      "ns dummy cbv", &_state.dummy_cbv)) return false;
    void *p = NULL;
    if (SUCCEEDED(ID3D12Resource_Map(_state.dummy_cbv, 0, NULL, &p))) {
        memset(p, 0, GPU_DX12_ROOT_BLOCK_SIZE);
        ID3D12Resource_Unmap(_state.dummy_cbv, 0, NULL);
    }

    if (!dx12_create_committed_buffer(D3D12_HEAP_TYPE_DEFAULT, GPU_DX12_ROOT_BLOCK_SIZE,
                                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                      "ns dummy uav", &_state.dummy_uav_buf)) return false;
    _state.dummy_buf_uav = dx12_cpu_handle(_state.cpu_srv_heap, _state.srv_inc, slot++);
    D3D12_UNORDERED_ACCESS_VIEW_DESC buav = {0};
    buav.Format = DXGI_FORMAT_R32_TYPELESS;
    buav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    buav.Buffer.NumElements = GPU_DX12_ROOT_BLOCK_SIZE / 4;
    buav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    ID3D12Device_CreateUnorderedAccessView(_state.device, _state.dummy_uav_buf, NULL, &buav, _state.dummy_buf_uav);

    // Pre-filled contiguous dummy SRV/UAV tables so dx12_bind_resources copies
    // all 19 slots in one CopyDescriptorsSimple call instead of 38 calls.
    _state.dummy_srv_table_base = dx12_cpu_handle(_state.cpu_srv_heap, _state.srv_inc, slot);
    for (u32 i = 0; i < GPU_DX12_SRV_TABLE_COUNT; i++) {
        ID3D12Device_CopyDescriptorsSimple(_state.device, 1,
                                           dx12_cpu_handle(_state.cpu_srv_heap, _state.srv_inc, slot + i),
                                           _state.dummy_tex_srv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }
    slot += GPU_DX12_SRV_TABLE_COUNT;
    _state.dummy_uav_table_base = dx12_cpu_handle(_state.cpu_srv_heap, _state.srv_inc, slot);
    for (u32 i = 0; i < GPU_DX12_UAV_TABLE_COUNT; i++) {
        ID3D12Device_CopyDescriptorsSimple(_state.device, 1,
                                           dx12_cpu_handle(_state.cpu_srv_heap, _state.srv_inc, slot + i),
                                           _state.dummy_buf_uav, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }
    slot += GPU_DX12_UAV_TABLE_COUNT;

    // Per-frame CBV scratch upload ring for unaligned root offsets
    if (!dx12_create_committed_buffer(D3D12_HEAP_TYPE_UPLOAD,
                                      (u64)GPU_SWAP_BUFFER_COUNT * GPU_DX12_CBV_SCRATCH_PER_FRAME,
                                      D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ,
                                      "ns cbv scratch", &_state.cbv_scratch)) return false;
    if (FAILED(ID3D12Resource_Map(_state.cbv_scratch, 0, NULL, (void **)&_state.cbv_scratch_mapped))) return false;
    _state.cbv_scratch_va = ID3D12Resource_GetGPUVirtualAddress(_state.cbv_scratch);
    return true;
}

static IDXGIAdapter1 *dx12_pick_adapter(IDXGIFactory4 *factory, ns_bool probe) {
    IDXGIAdapter1 *best = NULL;
    SIZE_T best_vram = 0;
    DXGI_ADAPTER_DESC1 best_desc = {0};
    for (UINT i = 0; ; i++) {
        IDXGIAdapter1 *cand = NULL;
        if (FAILED(IDXGIFactory4_EnumAdapters1(factory, i, &cand))) break;
        DXGI_ADAPTER_DESC1 desc = {0};
        if (SUCCEEDED(IDXGIAdapter1_GetDesc1(cand, &desc)) && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
            (!best || desc.DedicatedVideoMemory > best_vram) &&
            (!probe || SUCCEEDED(D3D12CreateDevice((IUnknown *)cand, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, NULL)))) {
            if (best) IDXGIAdapter1_Release(best);
            best = cand;
            best_vram = desc.DedicatedVideoMemory;
            best_desc = desc;
            cand = NULL;
        }
        if (cand) IDXGIAdapter1_Release(cand);
    }
    _state.has_adapter_luid = best != NULL;
    if (best) {
        _state.adapter_luid = best_desc.AdapterLuid;
        if (dx12_trace()) {
            char name[256] = {0};
            WideCharToMultiByte(CP_UTF8, 0, best_desc.Description, -1, name, sizeof(name), NULL, NULL);
            dx12_trace_line("nsdx12 adapter: %s (%llu MiB VRAM)\n",
                            name, (unsigned long long)(best_vram / (1024ull * 1024ull)));
        }
    }
    return best;
}

ns_bool gpu_dx12_adapter_luid(u32 *low, i32 *high) {
    if (!_state.has_adapter_luid) return false;
    if (low) *low = (u32)_state.adapter_luid.LowPart;
    if (high) *high = (i32)_state.adapter_luid.HighPart;
    return true;
}

// Presentation is optional. A program may acquire the compute device first
// and attach a view later without invalidating buffers or pipelines.
static ns_bool dx12_attach_window(IDXGIFactory4 *factory, HWND hwnd) {
    IDXGIFactory5 *factory5 = NULL;
    if (SUCCEEDED(IDXGIFactory4_QueryInterface(factory, &IID_IDXGIFactory5, (void **)&factory5))) {
        BOOL tearing = FALSE;
        if (SUCCEEDED(IDXGIFactory5_CheckFeatureSupport(factory5, DXGI_FEATURE_PRESENT_ALLOW_TEARING,
                                                        &tearing, sizeof(tearing))) && tearing) {
            _state.allow_tearing = true;
        }
        IDXGIFactory5_Release(factory5);
    }

    int w = view_win_width();
    int h = view_win_height();
    if (w <= 0) w = 1280;
    if (h <= 0) h = 800;

    DXGI_SWAP_CHAIN_DESC1 swap_desc = {0};
    swap_desc.BufferCount = GPU_SWAP_BUFFER_COUNT;
    swap_desc.Width = (UINT)w;
    swap_desc.Height = (UINT)h;
    swap_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    swap_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    swap_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    swap_desc.SampleDesc.Count = 1;
    swap_desc.Flags = _state.allow_tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u;
    IDXGISwapChain1 *swapchain = NULL;
    if (FAILED(IDXGIFactory4_CreateSwapChainForHwnd(factory, (IUnknown *)_state.queue, hwnd,
                                                    &swap_desc, NULL, NULL, &swapchain))) return false;
    HRESULT hr = IDXGISwapChain1_QueryInterface(swapchain, &IID_IDXGISwapChain3, (void **)&_state.swapchain);
    IDXGISwapChain1_Release(swapchain);
    if (FAILED(hr)) return false;
    if (!dx12_create_swapchain_targets(&_state.primary, _state.swapchain, (UINT)w, (UINT)h)) {
        dx12_release_swapchain_targets(&_state.primary);
        IDXGISwapChain3_Release(_state.swapchain);
        _state.swapchain = NULL;
        return false;
    }
    view_win_set_frame_end(gpu_dx12_end_frame);
    return true;
}

static ns_bool dx12_create_device(IDXGIFactory4 *factory, ns_bool headless) {
    // Avoid initializing a driver just to probe it, then creating the same
    // device again. Retain the capability scan if the preferred GPU fails.
    for (int attempt = 0; ; ++attempt) {
        IDXGIAdapter1 *adapter = dx12_pick_adapter(factory, attempt != 0);
        ns_bool retry = adapter && attempt == 0;
        HRESULT hr = D3D12CreateDevice((IUnknown *)adapter, D3D_FEATURE_LEVEL_11_0,
                                       &IID_ID3D12Device, (void **)&_state.device);
        if (adapter) IDXGIAdapter1_Release(adapter);
        if (SUCCEEDED(hr)) break;
        if (!retry) return false;
    }

    D3D12_COMMAND_QUEUE_DESC queue_desc = {0};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(ID3D12Device_CreateCommandQueue(_state.device, &queue_desc,
                                               &IID_ID3D12CommandQueue, (void **)&_state.queue))) return false;
    if (!dx12_create_heaps() || !dx12_create_root_signature() || !dx12_create_dummies()) return false;
    if (!dx12_create_shader_heap(headless ? GPU_DX12_HEADLESS_HEAP_PER_FRAME : GPU_DX12_SHADER_HEAP_PER_FRAME)) return false;
    dx12_create_timestamp_heap();

    for (UINT i = 0; i < GPU_SWAP_BUFFER_COUNT; i++) {
        if (FAILED(ID3D12Device_CreateCommandAllocator(_state.device, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                       &IID_ID3D12CommandAllocator,
                                                       (void **)&_state.frames[i].allocator))) return false;
    }
    if (FAILED(ID3D12Device_CreateCommandList(_state.device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                              _state.frames[0].allocator, NULL,
                                              &IID_ID3D12GraphicsCommandList,
                                              (void **)&_state.command_list))) {
        return false;
    }
    if (!dx12_check(ID3D12GraphicsCommandList_Close(_state.command_list), "initial Close", NULL, true)) return false;

    if (FAILED(ID3D12Device_CreateFence(_state.device, 0, D3D12_FENCE_FLAG_NONE,
                                        &IID_ID3D12Fence, (void **)&_state.fence))) {
        return false;
    }
    _state.fence_event = CreateEvent(NULL, FALSE, FALSE, NULL);
    if (!_state.fence_event) return false;

    _state.memory_capacity = GPU_RESOURCE_POOL_SIZE;
    _state.memory = (gpu_dx12_memory *)calloc(_state.memory_capacity, sizeof(gpu_dx12_memory));
    if (!_state.memory) return false;

    _state.current_state = (gpu_v2_state_desc){
        .primitive_type = PRIMITIVE_TRIANGLES,
        .cull_mode = CULL_NONE,
        .face_winding = FACE_WINDING_CCW,
        .depth_compare = COMPARE_ALWAYS,
        .depth_write = false,
        .blend_preset = GPU_BLEND_OFF,
        .color_mask = COLOR_MASK_ALL,
    };
    _state.valid = true;
    gpu_v2_set_backend(&_dx12_v2_ops,
                       GPU_CAP_INDIRECT_DRAW | GPU_CAP_READBACK,
                       GPU_DX12_STORAGE_SLOT_COUNT);
    return true;
}

static ns_bool dx12_request_device(view *v, ns_bool profiled) {
    if (_state.failed) return false;
    HWND hwnd = v ? (HWND)view_win_hwnd() : NULL;
    if (v && !hwnd) return false;
    if (_state.valid && (!hwnd || _state.swapchain)) return true;

    ns_bool create = !_state.valid;
    if (create) {
        dx12_perf_init(profiled);
        const char *dbg = getenv("NS_DX12_DEBUG");
        if (dbg && dbg[0] && dbg[0] != '0') {
            ID3D12Debug *debug = NULL;
            if (SUCCEEDED(D3D12GetDebugInterface(&IID_ID3D12Debug, (void **)&debug))) {
                ID3D12Debug_EnableDebugLayer(debug);
                ID3D12Debug_Release(debug);
            }
        }
    }
    ns_bool perf = create && dx12_shader_perf_enabled();
    f64 t0 = perf ? dx12_now_ms() : 0.0;
    IDXGIFactory4 *factory = NULL;
    ns_bool ok = SUCCEEDED(CreateDXGIFactory2(0, &IID_IDXGIFactory4, (void **)&factory));
    f64 t1 = perf ? dx12_now_ms() : 0.0;
    if (ok && create) ok = dx12_create_device(factory, !hwnd);
    if (perf) fprintf(stderr, "[dx12 device] factory %.2fms device %.2fms\n", t1 - t0, dx12_now_ms() - t1);
    if (ok && hwnd) ok = dx12_attach_window(factory, hwnd);
    if (factory) IDXGIFactory4_Release(factory);
    if (!ok && create) gpu_destroy_device();
    return ok;
}

ns_bool gpu_request_device(view *v) { return dx12_request_device(v, false); }
ns_bool gpu_request_profiled_device(view *v) { return dx12_request_device(v, true); }

void gpu_destroy_device(void) {
    if (_state.swapchain) view_win_set_frame_end(NULL);
    gpu_v2_set_backend(NULL, 0, 0);
    _state.valid = false;
    if (!_state.failed || SUCCEEDED(ID3D12Device_GetDeviceRemovedReason(_state.device))) dx12_wait_for_gpu();
    gpu_dx12_mirrors_clear();

    if (_state.memory) {
        for (u32 i = 0; i < _state.memory_capacity; i++) {
            gpu_dx12_memory *m = &_state.memory[i];
            if (m->upload_resource) {
                if (m->mapped) ID3D12Resource_Unmap(m->upload_resource, 0, NULL);
                ID3D12Resource_Release(m->upload_resource);
            }
            if (m->gpu_resource) ID3D12Resource_Release(m->gpu_resource);
            if (m->read.buffer) ID3D12Resource_Release(m->read.buffer);
        }
        free(_state.memory);
    }
    for (u32 i = 0; i < GPU_DX12_MAX_TEXTURES; i++) {
        if (_state.textures[i].resource) ID3D12Resource_Release(_state.textures[i].resource);
    }
    for (u32 i = 0; i < GPU_DX12_MAX_SHADERS; i++) {
        gpu_dx12_shader *s = &_state.shaders[i];
        free(s->vs.data);
        free(s->fs.data);
        free(s->cs.data);
        if (s->compute_pso) ID3D12PipelineState_Release(s->compute_pso);
        if (s->program) ID3D12Resource_Release(s->program);
        for (u32 p = 0; p < s->pipeline_count; p++) {
            if (s->pipelines[p].pso) ID3D12PipelineState_Release(s->pipelines[p].pso);
        }
        free(s->pipelines);
    }

    if (_state.tex_upload_ring) {
        if (_state.tex_upload_mapped) ID3D12Resource_Unmap(_state.tex_upload_ring, 0, NULL);
        ID3D12Resource_Release(_state.tex_upload_ring);
    }
    if (_state.cbv_scratch) {
        if (_state.cbv_scratch_mapped) ID3D12Resource_Unmap(_state.cbv_scratch, 0, NULL);
        ID3D12Resource_Release(_state.cbv_scratch);
    }
    if (_state.dummy_uav_buf) ID3D12Resource_Release(_state.dummy_uav_buf);
    if (_state.dummy_cbv) ID3D12Resource_Release(_state.dummy_cbv);
    if (_state.dummy_depth_2d) ID3D12Resource_Release(_state.dummy_depth_2d);
    if (_state.dummy_tex_2d) ID3D12Resource_Release(_state.dummy_tex_2d);

    dx12_release_swapchain_targets(&_state.primary);
    for (UINT i = 0; i < GPU_SWAP_BUFFER_COUNT; i++) {
        dx12_drain_graveyard(i);
        free(_state.frames[i].graveyard);
        if (_state.frames[i].allocator) ID3D12CommandAllocator_Release(_state.frames[i].allocator);
    }
    if (_state.ts_readback) ID3D12Resource_Release(_state.ts_readback);
    if (_state.ts_heap) ID3D12QueryHeap_Release(_state.ts_heap);
    if (_state.perf_log) fclose(_state.perf_log);
    if (_state.fence_event) CloseHandle(_state.fence_event);
    if (_state.command_list) ID3D12GraphicsCommandList_Release(_state.command_list);
    if (_state.fence) ID3D12Fence_Release(_state.fence);
    if (_state.dispatch_indirect_sig) ID3D12CommandSignature_Release(_state.dispatch_indirect_sig);
    if (_state.draw_indirect_sig) ID3D12CommandSignature_Release(_state.draw_indirect_sig);
    if (_state.draw_indexed_indirect_sig) ID3D12CommandSignature_Release(_state.draw_indexed_indirect_sig);
    if (_state.root_sig) ID3D12RootSignature_Release(_state.root_sig);
    if (_state.shader_srv_heap) ID3D12DescriptorHeap_Release(_state.shader_srv_heap);
    if (_state.cpu_srv_heap) ID3D12DescriptorHeap_Release(_state.cpu_srv_heap);
    if (_state.tex_dsv_heap) ID3D12DescriptorHeap_Release(_state.tex_dsv_heap);
    if (_state.tex_rtv_heap) ID3D12DescriptorHeap_Release(_state.tex_rtv_heap);
    if (_state.swapchain) IDXGISwapChain3_Release(_state.swapchain);
    if (_state.queue) ID3D12CommandQueue_Release(_state.queue);
    if (_state.device) ID3D12Device_Release(_state.device);
    memset(&_state, 0, sizeof(_state));
}

// ---- memory -----------------------------------------------------------------

static ns_bool dx12_mem_ensure_capacity(u32 slot) {
    if (slot < _state.memory_capacity) return true;
    u32 new_cap = _state.memory_capacity ? _state.memory_capacity : GPU_RESOURCE_POOL_SIZE;
    while (new_cap <= slot) new_cap *= 2;
    gpu_dx12_memory *grown = (gpu_dx12_memory *)realloc(_state.memory, sizeof(gpu_dx12_memory) * new_cap);
    if (!grown) return false;
    memset(grown + _state.memory_capacity, 0, sizeof(gpu_dx12_memory) * (new_cap - _state.memory_capacity));
    _state.memory = grown;
    _state.memory_capacity = new_cap;
    return true;
}

static gpu_dx12_memory *dx12_mem_get(u32 slot) {
    if (slot >= _state.memory_capacity) return NULL;
    gpu_dx12_memory *m = &_state.memory[slot];
    return m->used ? m : NULL;
}

static ns_bool dx12_upload_ring_alloc(u64 size, u64 align,
                                     ID3D12Resource **out_res, u64 *out_off, u8 **out_mapped) {
    if (size == 0 || size > GPU_DX12_TEX_UPLOAD_PER_FRAME) return false;
    if (!_state.tex_upload_ring) {
        ID3D12Resource *ring = NULL;
        if (!dx12_create_committed_buffer(D3D12_HEAP_TYPE_UPLOAD,
                                          (u64)GPU_SWAP_BUFFER_COUNT * GPU_DX12_TEX_UPLOAD_PER_FRAME,
                                          D3D12_RESOURCE_FLAG_NONE,
                                          D3D12_RESOURCE_STATE_GENERIC_READ,
                                          "ns upload ring", &ring)) {
            return false;
        }
        if (FAILED(ID3D12Resource_Map(ring, 0, NULL, (void **)&_state.tex_upload_mapped))) {
            ID3D12Resource_Release(ring);
            return false;
        }
        _state.tex_upload_ring = ring;
        dx12_track_buffer_create(DX12_HEAP_UPLOAD, (u64)GPU_SWAP_BUFFER_COUNT * GPU_DX12_TEX_UPLOAD_PER_FRAME);
    }
    if (!_state.tex_upload_ring || !_state.tex_upload_mapped) return false;
    u64 aligned = dx12_align_up(_state.tex_upload_cursor, align > 0 ? align : 16ull);
    if (aligned + size > GPU_DX12_TEX_UPLOAD_PER_FRAME) return false;
    u64 ring_off = (u64)_state.frame_slot * GPU_DX12_TEX_UPLOAD_PER_FRAME + aligned;
    _state.tex_upload_cursor = aligned + size;
    *out_res = _state.tex_upload_ring;
    *out_off = ring_off;
    *out_mapped = _state.tex_upload_mapped + ring_off;
    return true;
}

static void dx12_record_copy_dst(u32 slot);
static void dx12_mem_copy_end(void);

static ns_bool dx12_mem_ensure_gpu_resource(gpu_dx12_memory *m) {
    if (!m || !m->used) return false;
    if (m->gpu_resource) return true;
    if (!dx12_create_committed_buffer(D3D12_HEAP_TYPE_DEFAULT, m->size,
                                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                      D3D12_RESOURCE_STATE_COMMON,
                                      m->debug_name, &m->gpu_resource)) {
        return false;
    }
    dx12_track_buffer_create(DX12_HEAP_DEFAULT, m->size);
    m->gpu_state = D3D12_RESOURCE_STATE_COMMON;
    return true;
}

static void dx12_mem_sync_to_gpu(gpu_dx12_memory *m) {
    if (!m || !m->upload_resource || !m->gpu_resource || m->dirty_hi <= m->dirty_lo) return;
    if (!dx12_ensure_frame()) return;
    u64 size = m->dirty_hi - m->dirty_lo;
    dx12_transition(m->gpu_resource, &m->gpu_state, D3D12_RESOURCE_STATE_COPY_DEST);
    ID3D12GraphicsCommandList_CopyBufferRegion(_state.command_list, m->gpu_resource, m->dirty_lo,
                                               m->upload_resource, m->dirty_lo, size);
    _state.perf_frame.upload_copies++;
    _state.perf_frame.upload_bytes += size;
    m->dirty_lo = 0;
    m->dirty_hi = 0;
}

static ns_bool dx12_mem_create(u32 slot, u64 size, u32 flags, const char *name, u64 *base_va) {
    if (!_state.valid || size == 0 || !name || !name[0]) return false;
    if (!dx12_mem_ensure_capacity(slot)) return false;
    gpu_dx12_memory *m = &_state.memory[slot];
    memset(m, 0, sizeof(*m));
    u64 alloc_size = dx12_align_up(size + GPU_DX12_ROOT_BLOCK_SIZE, 256);
    snprintf(m->debug_name, sizeof(m->debug_name), "%s", name);
    m->size = alloc_size;
    m->logical = size;
    m->flags = flags;
    m->has_cached_root_words = true;

    if (flags & GPU_MEM_SHARED) {
        if (!dx12_create_committed_buffer(D3D12_HEAP_TYPE_UPLOAD, alloc_size,
                                          D3D12_RESOURCE_FLAG_NONE,
                                          D3D12_RESOURCE_STATE_GENERIC_READ,
                                          name, &m->upload_resource)) {
            memset(m, 0, sizeof(*m));
            return false;
        }
        if (FAILED(ID3D12Resource_Map(m->upload_resource, 0, NULL, (void **)&m->mapped))) {
            ID3D12Resource_Release(m->upload_resource);
            memset(m, 0, sizeof(*m));
            return false;
        }
        dx12_track_buffer_create(DX12_HEAP_UPLOAD, alloc_size);
        // Ring slices are transient and filled by their producer before
        // use. Avoid touching all three sections on the first upload.
        if (!(flags & GPU_MEM_INTERNAL_RING)) memset(m->mapped, 0, (size_t)alloc_size);
    } else {
        if (!dx12_create_committed_buffer(D3D12_HEAP_TYPE_DEFAULT, alloc_size,
                                          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                          D3D12_RESOURCE_STATE_COMMON,
                                          name, &m->gpu_resource)) {
            memset(m, 0, sizeof(*m));
            return false;
        }
        dx12_track_buffer_create(DX12_HEAP_DEFAULT, alloc_size);
        m->gpu_state = D3D12_RESOURCE_STATE_COMMON;
    }

    m->used = true;
    if (base_va) *base_va = 0;
    return true;
}

static void dx12_mem_destroy(u32 slot) {
    gpu_dx12_memory *m = dx12_mem_get(slot);
    if (!m) return;
    if (_state.root_valid && _state.root_slot == slot) _state.root_valid = false;
    for (u32 i = 0; i < GPU_DX12_STORAGE_SLOT_COUNT; i++) {
        if (_state.storage_valid[i] && _state.storage_slots[i] == slot) _state.storage_valid[i] = false;
    }
    for (u32 i = 0; i < _state.copy_dst_count; ) {
        if (_state.copy_dst_slots[i] == slot) {
            _state.copy_dst_slots[i] = _state.copy_dst_slots[--_state.copy_dst_count];
        } else {
            i++;
        }
    }
    _state.cl_gfx_cbv0 = 0;
    _state.cl_gfx_cbv1 = 0;
    _state.cl_gfx_srv4 = 0;
    if (m->upload_resource) {
        if (m->mapped) ID3D12Resource_Unmap(m->upload_resource, 0, NULL);
        dx12_defer_release_tracked((IUnknown *)m->upload_resource, m->size, DX12_HEAP_UPLOAD);
    }
    if (m->gpu_resource) dx12_defer_release_tracked((IUnknown *)m->gpu_resource, m->size, DX12_HEAP_DEFAULT);
    dx12_defer_release_tracked((IUnknown *)m->read.buffer, m->read.capacity, DX12_HEAP_READBACK);
    memset(m, 0, sizeof(*m));
}

static void dx12_mem_mark_dirty(gpu_dx12_memory *m, u64 offset, u64 size) {
    u64 end = offset + size;
    if (m->dirty_hi <= m->dirty_lo) {
        m->dirty_lo = offset;
        m->dirty_hi = end;
    } else {
        if (offset < m->dirty_lo) m->dirty_lo = offset;
        if (end > m->dirty_hi) m->dirty_hi = end;
    }
}

static void dx12_mem_write(u32 slot, u64 offset, const void *src, u64 size) {
    if (!_state.valid) return;
    gpu_dx12_memory *m = dx12_mem_get(slot);
    if (!m || !src || size == 0 || offset > m->size || size > m->size - offset) return;
    m->read.size = 0;
    if (offset < sizeof(m->cached_root_words)) {
        u64 n = sizeof(m->cached_root_words) - offset;
        if (size < n) n = size;
        memcpy((u8 *)m->cached_root_words + offset, src, (size_t)n);
    }
    if (size >= sizeof(m->last_write_words)) {
        m->last_write_offset = offset;
        memcpy(m->last_write_words, src, sizeof(m->last_write_words));
        m->has_last_write_words = true;
    } else if (m->has_last_write_words &&
               offset < m->last_write_offset + sizeof(m->last_write_words) &&
               offset + size > m->last_write_offset) {
        m->has_last_write_words = false;
    }
    if (m->mapped) {
        memcpy(m->mapped + offset, src, (size_t)size);
        dx12_mem_mark_dirty(m, offset, size);
        return;
    }
    if (!m->gpu_resource) return;
    if (!dx12_ensure_frame()) return;
    ID3D12Resource *staging = NULL;
    u64 staging_off = 0;
    u8 *dst = NULL;
    ns_bool use_ring = dx12_upload_ring_alloc(size, 16ull, &staging, &staging_off, &dst);
    if (!use_ring) {
        if (!dx12_create_committed_buffer(D3D12_HEAP_TYPE_UPLOAD, size,
                                          D3D12_RESOURCE_FLAG_NONE,
                                          D3D12_RESOURCE_STATE_GENERIC_READ,
                                          "ns mem write staging", &staging)) return;
        dx12_track_buffer_create(DX12_HEAP_UPLOAD, size);
        void *mapped = NULL;
        if (FAILED(ID3D12Resource_Map(staging, 0, NULL, &mapped))) {
            ID3D12Resource_Release(staging);
            dx12_track_buffer_destroy(DX12_HEAP_UPLOAD, size);
            return;
        }
        dst = (u8 *)mapped;
    }
    memcpy(dst, src, (size_t)size);
    if (!use_ring) ID3D12Resource_Unmap(staging, 0, NULL);
    dx12_transition(m->gpu_resource, &m->gpu_state, D3D12_RESOURCE_STATE_COPY_DEST);
    ID3D12GraphicsCommandList_CopyBufferRegion(_state.command_list, m->gpu_resource, offset, staging, staging_off, size);
    _state.perf_frame.upload_copies++;
    _state.perf_frame.upload_bytes += size;
    if (!_state.pass_open) dx12_record_copy_dst(slot);
    if (!use_ring) {
        dx12_defer_release_tracked((IUnknown *)staging, size, DX12_HEAP_UPLOAD);
        _state.frames[_state.frame_slot].deferred_staging_bytes += size;
        if (!_state.pass_open &&
            _state.frames[_state.frame_slot].deferred_staging_bytes > GPU_DX12_MAX_DEFERRED_STAGING) {
            dx12_flush_and_wait();
        }
    }
}

static void dx12_record_copy_dst(u32 slot) {
    for (u32 i = 0; i < _state.copy_dst_count; i++) {
        if (_state.copy_dst_slots[i] == slot) return;
    }
    if (_state.copy_dst_count >= GPU_DX12_COPY_DST_CAP) {
        dx12_mem_copy_end();
    }
    _state.copy_dst_slots[_state.copy_dst_count++] = slot;
}

static void dx12_mem_copy_end(void) {
    if (!_state.valid || !_state.commands_open || _state.copy_dst_count == 0) {
        _state.copy_dst_count = 0;
        return;
    }
    D3D12_RESOURCE_BARRIER barriers[GPU_DX12_COPY_DST_CAP];
    u32 count = 0;
    for (u32 i = 0; i < _state.copy_dst_count; i++) {
        gpu_dx12_memory *m = dx12_mem_get(_state.copy_dst_slots[i]);
        if (!m || !m->gpu_resource || m->gpu_state != D3D12_RESOURCE_STATE_COPY_DEST) continue;
        D3D12_RESOURCE_BARRIER *b = &barriers[count++];
        memset(b, 0, sizeof(*b));
        b->Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b->Transition.pResource = m->gpu_resource;
        b->Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        b->Transition.StateAfter = D3D12_RESOURCE_STATE_GENERIC_READ;
        b->Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        m->gpu_state = D3D12_RESOURCE_STATE_GENERIC_READ;
    }
    if (count > 0) {
        ID3D12GraphicsCommandList_ResourceBarrier(_state.command_list, count, barriers);
    }
    _state.copy_dst_count = 0;
}

static ns_bool dx12_mem_copy(u32 dst_slot, u64 dst_offset, u32 src_slot, u64 src_offset, u64 size) {
    if (_state.pass_open) return false;
    gpu_dx12_memory *dst = dx12_mem_get(dst_slot);
    gpu_dx12_memory *src = dx12_mem_get(src_slot);
    if (!dst || !src || size == 0) return false;
    if (dst_offset > dst->size || size > dst->size - dst_offset) return false;
    if (src_offset > src->size || size > src->size - src_offset) return false;

    // Never CPU-memcpy between Write-Combined upload heaps: copy on the GPU
    // timeline into the destination's DEFAULT-heap resource instead.
    if (!dx12_ensure_frame() || !dx12_mem_ensure_gpu_resource(dst)) return false;
    dx12_mem_sync_to_gpu(dst);
    ID3D12Resource *src_res = NULL;
    if (src->upload_resource && !src->gpu_written) {
        src_res = src->upload_resource;
    } else {
        if (!dx12_mem_ensure_gpu_resource(src)) return false;
        dx12_mem_sync_to_gpu(src);
        dx12_transition(src->gpu_resource, &src->gpu_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        src_res = src->gpu_resource;
    }
    dx12_transition(dst->gpu_resource, &dst->gpu_state, D3D12_RESOURCE_STATE_COPY_DEST);
    ID3D12GraphicsCommandList_CopyBufferRegion(_state.command_list, dst->gpu_resource, dst_offset,
                                               src_res, src_offset, size);
    dst->gpu_written = true;
    dst->read.size = 0;
    if (dst_offset < sizeof(dst->cached_root_words)) {
        if (src->has_cached_root_words && src_offset == 0 && dst_offset == 0 && size >= sizeof(dst->cached_root_words)) {
            memcpy(dst->cached_root_words, src->cached_root_words, sizeof(dst->cached_root_words));
            dst->has_cached_root_words = true;
        } else {
            dst->has_cached_root_words = false;
        }
    }
    if (dst->has_last_write_words &&
        dst_offset < dst->last_write_offset + sizeof(dst->last_write_words) &&
        dst_offset + size > dst->last_write_offset) {
        dst->has_last_write_words = false;
    }
    dx12_record_copy_dst(dst_slot);
    _state.perf_frame.upload_copies++;
    _state.perf_frame.upload_bytes += size;
    return true;
}

static ns_bool dx12_copy_to_readback(gpu_dx12_memory *m, ID3D12Resource *buffer, u64 offset, u64 size) {
    if (!dx12_ensure_frame()) return false;
    dx12_mem_sync_to_gpu(m);
    dx12_transition(m->gpu_resource, &m->gpu_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    ID3D12GraphicsCommandList_CopyBufferRegion(_state.command_list, buffer, 0, m->gpu_resource, offset, size);
    return true;
}

static void dx12_mem_stage_read(u32 slot, u64 offset, u64 size) {
    gpu_dx12_memory *m = dx12_mem_get(slot);
    if (!m || !m->gpu_resource || (m->mapped && !m->gpu_written) || _state.pass_open) return;
    if (!size || offset > m->size || size > m->size - offset) return;
    dx12_staged_read *r = &m->read;
    if (r->capacity < size) {
        ID3D12Resource *buffer = NULL;
        if (!dx12_create_committed_buffer(D3D12_HEAP_TYPE_READBACK, size, D3D12_RESOURCE_FLAG_NONE,
                                          D3D12_RESOURCE_STATE_COPY_DEST, "ns staged read", &buffer)) return;
        dx12_track_buffer_create(DX12_HEAP_READBACK, size);
        dx12_defer_release_tracked((IUnknown *)r->buffer, r->capacity, DX12_HEAP_READBACK);
        r->buffer = buffer;
        r->capacity = size;
    }
    if (!dx12_copy_to_readback(m, r->buffer, offset, size)) return;
    r->offset = offset;
    r->size = size;
    // Both commit and a synchronous flush signal the next queue fence.
    r->fence = _state.fence_value + 1;
}

static ns_bool dx12_readback_bytes(ID3D12Resource *buffer, u64 offset, void *dst, u64 size) {
    void *p = NULL;
    D3D12_RANGE range = {(SIZE_T)offset, (SIZE_T)(offset + size)};
    if (FAILED(ID3D12Resource_Map(buffer, 0, &range, &p))) return false;
    memcpy(dst, (u8 *)p + offset, (size_t)size);
    D3D12_RANGE empty = {0, 0};
    ID3D12Resource_Unmap(buffer, 0, &empty);
    return true;
}

static ns_bool dx12_mem_read(u32 slot, u64 offset, void *dst, u64 size) {
    if (!_state.valid) return false;
    gpu_dx12_memory *m = dx12_mem_get(slot);
    if (!m || !dst || size == 0 || offset > m->size || size > m->size - offset) return false;
    if (m->mapped && !m->gpu_written) {
        memcpy(dst, m->mapped + offset, (size_t)size);
        return true;
    }
    if (!m->gpu_resource) return false;
    if (_state.pass_open) return false;
    dx12_staged_read *r = &m->read;
    if (size <= r->size && offset >= r->offset && offset - r->offset <= r->size - size) {
        ns_bool ready = r->fence > _state.fence_value ? dx12_flush_and_wait() : dx12_wait_for_fence(r->fence);
        return ready && dx12_readback_bytes(r->buffer, offset - r->offset, dst, size);
    }
    // Preserve the one-shot allocation policy for callers without a hint.
    ID3D12Resource *readback = NULL;
    if (!dx12_create_committed_buffer(D3D12_HEAP_TYPE_READBACK, size,
                                      D3D12_RESOURCE_FLAG_NONE,
                                      D3D12_RESOURCE_STATE_COPY_DEST,
                                      "ns mem readback", &readback)) return false;
    if (!dx12_copy_to_readback(m, readback, offset, size) || !dx12_flush_and_wait()) {
        dx12_defer_release((IUnknown *)readback);
        return false;
    }
    ns_bool ok = dx12_readback_bytes(readback, 0, dst, size);
    ID3D12Resource_Release(readback);
    return ok;
}

static void *dx12_mem_host_ptr(u32 slot) {
    gpu_dx12_memory *m = dx12_mem_get(slot);
    return m ? m->mapped : NULL;
}

// ---- textures ---------------------------------------------------------------

static gpu_dx12_texture *dx12_tex_get(u32 id) {
    if (id == 0 || id >= GPU_DX12_MAX_TEXTURES) return NULL;
    gpu_dx12_texture *t = &_state.textures[id];
    return t->used && t->resource ? t : NULL;
}

// WGC writes one shared image per window. Copy into a private texture so
// later draws can keep sampling it while D3D11 prepares the next frame.
// The worker holds its own COM references and never touches the frame ring.
struct gpu_dx12_capture {
    ID3D12Device *device;
    ID3D12Fence *fence;
    ID3D12Resource *image;
    UINT64 last_read;
    i32 width, height;
};

gpu_dx12_capture *gpu_dx12_capture_create(void) {
    if (!_state.valid || !_state.device || !_state.fence) return NULL;
    gpu_dx12_capture *c = calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->device = _state.device;
    c->fence = _state.fence;
    ID3D12Device_AddRef(c->device);
    ID3D12Fence_AddRef(c->fence);
    return c;
}

void gpu_dx12_capture_destroy(gpu_dx12_capture *c) {
    if (!c) return;
    if (c->image) ID3D12Resource_Release(c->image);
    ID3D12Fence_Release(c->fence);
    ID3D12Device_Release(c->device);
    free(c);
}

ns_bool gpu_dx12_capture_idle(gpu_dx12_capture *c) {
    if (!c->last_read) return true;
    UINT64 completed = ID3D12Fence_GetCompletedValue(c->fence);
    return completed != UINT64_MAX && completed >= c->last_read;
}

HANDLE gpu_dx12_capture_resize(gpu_dx12_capture *c, i32 width, i32 height) {
    D3D12_HEAP_PROPERTIES heap = {0};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc = {0};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = (UINT64)width;
    desc.Height = (UINT)height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    ID3D12Resource *image = NULL;
    if (FAILED(ID3D12Device_CreateCommittedResource(c->device, &heap, D3D12_HEAP_FLAG_SHARED, &desc,
                D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource, (void **)&image))) return NULL;
    HANDLE handle = NULL;
    if (FAILED(ID3D12Device_CreateSharedHandle(c->device, (ID3D12DeviceChild *)image, NULL,
                                               GENERIC_ALL, NULL, &handle))) {
        ID3D12Resource_Release(image);
        return NULL;
    }
    if (c->image) ID3D12Resource_Release(c->image);
    c->image = image;
    c->width = width;
    c->height = height;
    return handle;
}

ns_bool gpu_dx12_capture_copy(gpu_dx12_capture *c, u32 texture) {
    gpu_dx12_texture *dst = dx12_tex_get(texture);
    if (!dst || !c->image || c->device != _state.device || dst->pixel_format != PIXELFORMAT_BGRA8 ||
        dst->width != c->width || dst->height != c->height) return false;
    if (!dx12_ensure_frame()) return false;
    // Simultaneous-access textures promote from COMMON for the copy and
    // decay back at ExecuteCommandLists. Both commit and flush signal +1.
    dx12_transition(dst->resource, &dst->state, D3D12_RESOURCE_STATE_COPY_DEST);
    ID3D12GraphicsCommandList_CopyResource(_state.command_list, dst->resource, c->image);
    dx12_transition(dst->resource, &dst->state,
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    c->last_read = _state.fence_value + 1;
    // Closing the window can release the worker's reference before submit.
    ID3D12Resource_AddRef(c->image);
    dx12_defer_release((IUnknown *)c->image);
    return true;
}

// RTV/DSV handles are consumed on the CPU. Reuse their slots when a target
// is destroyed, including after resizes and partially failed allocations.
static ns_bool dx12_allocate_texture_views(gpu_dx12_texture *t, u32 count) {
    u8 *used = t->is_depth ? _state.tex_dsv_used : _state.tex_rtv_used;
    u32 capacity = t->is_depth ? GPU_DX12_DSV_HEAP_SIZE : GPU_DX12_RTV_HEAP_SIZE;
    u32 run = 0;
    for (u32 i = 0; i < capacity; i++) {
        run = used[i] ? 0 : run + 1;
        if (run != count) continue;
        t->rtv_dsv_base = i + 1 - count;
        t->rtv_dsv_cap = count;
        memset(used + t->rtv_dsv_base, 1, count);
        return true;
    }
    return false;
}

static u32 dx12_texture_create_internal(i32 width, i32 height, i32 depth_or_layers,
                                        i32 format, u32 usage, i32 mip_count, i32 kind,
                                        i32 sample_count, const char *name) {
    if (!_state.valid || width <= 0 || height <= 0 || !name || !name[0]) return 0;
    gpu_dx12_fmt fmt = dx12_format_info((gpu_pixel_format)format);
    if (fmt.resource == DXGI_FORMAT_UNKNOWN) return 0;

    u32 id = 0;
    for (u32 i = 1; i < GPU_DX12_MAX_TEXTURES; i++) {
        if (!_state.textures[i].used) { id = i; break; }
    }
    if (id == 0) return 0;

    i32 layers = kind == TEXTURE_CUBE ? 6 : (kind == TEXTURE_ARRAY ? (depth_or_layers < 1 ? 1 : depth_or_layers) : 1);
    i32 depth = kind == TEXTURE_3D ? (depth_or_layers < 1 ? 1 : depth_or_layers) : 1;
    i32 mips = mip_count < 1 ? 1 : mip_count;

    D3D12_RESOURCE_DESC desc = {0};
    desc.Dimension = kind == TEXTURE_3D ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = (UINT64)width;
    desc.Height = (UINT)height;
    desc.DepthOrArraySize = (UINT16)(kind == TEXTURE_3D ? depth : layers);
    desc.MipLevels = (UINT16)mips;
    desc.Format = fmt.resource;
    desc.SampleDesc.Count = (UINT)(sample_count > 1 ? sample_count : 1);
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

    ns_bool is_rt = (usage & TEXTURE_USAGE_RENDER_TARGET) != 0;
    if (fmt.is_depth) {
        if (is_rt && fmt.rtv_dsv != DXGI_FORMAT_UNKNOWN) desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    } else {
        if (is_rt && fmt.rtv_dsv != DXGI_FORMAT_UNKNOWN) desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        if ((usage & TEXTURE_USAGE_WRITE) && sample_count <= 1 && !fmt.is_srgb && !fmt.is_compressed &&
            kind != TEXTURE_CUBE) {
            desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        }
    }

    D3D12_CLEAR_VALUE clear = {0};
    D3D12_CLEAR_VALUE *p_clear = NULL;
    if (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) {
        clear.Format = fmt.rtv_dsv;
        clear.DepthStencil.Depth = 0.0f;
        p_clear = &clear;
    } else if (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) {
        clear.Format = fmt.rtv_dsv;
        p_clear = &clear;
    }

    D3D12_HEAP_PROPERTIES heap = {0};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    ID3D12Resource *res = NULL;
    HRESULT hr = ID3D12Device_CreateCommittedResource(_state.device, &heap, D3D12_HEAP_FLAG_NONE,
                                                      &desc, D3D12_RESOURCE_STATE_COMMON,
                                                      p_clear, &IID_ID3D12Resource, (void **)&res);
    if (FAILED(hr)) {
        char detail[256];
        snprintf(detail, sizeof(detail), "texture %s (%dx%d, DXGI format %u, %d mips)", name, width, height,
                 (unsigned)desc.Format, mips);
        dx12_check(hr, "CreateCommittedResource", detail, false);
        return 0;
    }
    dx12_resource_set_name(res, name);

    gpu_dx12_texture *t = &_state.textures[id];
    memset(t, 0, sizeof(*t));
    t->resource = res;
    t->state = D3D12_RESOURCE_STATE_COMMON;
    t->pixel_format = (gpu_pixel_format)format;
    t->resource_format = fmt.resource;
    t->srv_format = fmt.srv;
    t->rtv_dsv_format = fmt.rtv_dsv;
    t->width = width;
    t->height = height;
    t->depth_or_layers = depth_or_layers;
    t->mips = mips;
    t->layers = layers;
    t->kind = kind;
    t->usage = usage;
    t->sample_count = (u32)(sample_count > 1 ? sample_count : 1);
    t->is_depth = fmt.is_depth;
    t->has_uav = (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
    t->has_rtv_dsv = (desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) != 0;
    snprintf(t->debug_name, sizeof(t->debug_name), "%s", name);

    u32 srv_base = id * 3;
    if (t->sample_count == 1) {
        t->srv_cpu = dx12_cpu_handle(_state.cpu_srv_heap, _state.srv_inc, srv_base);
        D3D12_SHADER_RESOURCE_VIEW_DESC srv = {0};
        srv.Format = fmt.srv;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        if (kind == TEXTURE_3D) {
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
            srv.Texture3D.MipLevels = (UINT)mips;
        } else if (kind == TEXTURE_CUBE) {
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
            srv.TextureCube.MipLevels = (UINT)mips;
        } else if (kind == TEXTURE_ARRAY) {
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            srv.Texture2DArray.MipLevels = (UINT)mips;
            srv.Texture2DArray.ArraySize = (UINT)layers;
        } else {
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            srv.Texture2D.MipLevels = (UINT)mips;
        }
        ID3D12Device_CreateShaderResourceView(_state.device, res, &srv, t->srv_cpu);

        // Also provide a 1-slice Texture2DArray SRV view for TEXTURE_2D so shaders
        // declaring Texture2DArray never see a view-dimension mismatch.
        t->srv_array_cpu = dx12_cpu_handle(_state.cpu_srv_heap, _state.srv_inc, srv_base + 1);
        if (kind == TEXTURE_ARRAY) {
            t->srv_array_cpu = t->srv_cpu;
        } else if (kind == TEXTURE_2D) {
            D3D12_SHADER_RESOURCE_VIEW_DESC arr = {0};
            arr.Format = fmt.srv;
            arr.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            arr.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            arr.Texture2DArray.MipLevels = (UINT)mips;
            arr.Texture2DArray.ArraySize = 1;
            ID3D12Device_CreateShaderResourceView(_state.device, res, &arr, t->srv_array_cpu);
        } else {
            t->srv_array_cpu = fmt.is_depth ? _state.dummy_depth_array_srv : _state.dummy_tex_array_srv;
        }
    }

    if (t->has_uav) {
        t->uav_cpu = dx12_cpu_handle(_state.cpu_srv_heap, _state.srv_inc, srv_base + 2);
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {0};
        uav.Format = fmt.srv;
        if (kind == TEXTURE_3D) {
            uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
            uav.Texture3D.WSize = (UINT)depth;
        } else if (kind == TEXTURE_ARRAY) {
            uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
            uav.Texture2DArray.ArraySize = (UINT)layers;
        } else {
            uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        }
        ID3D12Device_CreateUnorderedAccessView(_state.device, res, NULL, &uav, t->uav_cpu);
    }

    if (t->has_rtv_dsv) {
        u32 needed = (u32)(kind == TEXTURE_3D ? 1 : layers);
        if (!dx12_allocate_texture_views(t, needed)) {
            ns_warn("gpu", "DX12 %s heap exhausted for %s (%u views)\n", fmt.is_depth ? "DSV" : "RTV", name, needed);
            ID3D12Resource_Release(res);
            memset(t, 0, sizeof(*t));
            return 0;
        }
        for (u32 l = 0; l < needed; l++) {
            if (fmt.is_depth) {
                D3D12_DEPTH_STENCIL_VIEW_DESC dsv = {0};
                dsv.Format = fmt.rtv_dsv;
                if (t->sample_count > 1) {
                    dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS;
                } else if (kind == TEXTURE_ARRAY || kind == TEXTURE_CUBE) {
                    dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
                    dsv.Texture2DArray.FirstArraySlice = l;
                    dsv.Texture2DArray.ArraySize = 1;
                } else {
                    dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
                }
                ID3D12Device_CreateDepthStencilView(_state.device, res, &dsv,
                                                    dx12_cpu_handle(_state.tex_dsv_heap, _state.dsv_inc, t->rtv_dsv_base + l));
            } else {
                D3D12_RENDER_TARGET_VIEW_DESC rtv = {0};
                rtv.Format = fmt.rtv_dsv;
                if (t->sample_count > 1) {
                    rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
                } else if (kind == TEXTURE_ARRAY || kind == TEXTURE_CUBE) {
                    rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
                    rtv.Texture2DArray.FirstArraySlice = l;
                    rtv.Texture2DArray.ArraySize = 1;
                } else if (kind == TEXTURE_3D) {
                    rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE3D;
                    rtv.Texture3D.WSize = (UINT)depth;
                } else {
                    rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
                }
                ID3D12Device_CreateRenderTargetView(_state.device, res, &rtv,
                                                    dx12_cpu_handle(_state.tex_rtv_heap, _state.rtv_inc, t->rtv_dsv_base + l));
            }
        }
    }

    t->used = true;
    _state.tex_generation++;
    _state.srv_table_dirty = true;
    return id;
}

static u32 dx12_texture_create(i32 width, i32 height, i32 depth_or_layers,
                               i32 format, u32 usage, i32 mip_count, i32 kind, const char *name) {
    return dx12_texture_create_internal(width, height, depth_or_layers, format, usage, mip_count, kind, 1, name);
}

static u32 dx12_texture_create_msaa(i32 width, i32 height, i32 format, i32 sample_count, const char *name) {
    return dx12_texture_create_internal(width, height, 1, format, TEXTURE_USAGE_RENDER_TARGET, 1, TEXTURE_2D,
                                        sample_count, name);
}

// BC mip tails still occupy whole blocks. Use the device's physical footprint
// for both CPU uploads and GPU-produced data, including the 2x2 and 1x1 mips.
static UINT64 dx12_texture_footprint(gpu_dx12_texture *t, UINT subresource,
                                     D3D12_PLACED_SUBRESOURCE_FOOTPRINT *footprint,
                                     UINT *rows, UINT64 *row_bytes) {
    if (!_state.valid || t->sample_count != 1) return 0;
#ifdef _MSC_VER
    D3D12_RESOURCE_DESC desc;
    ID3D12Resource_GetDesc(t->resource, &desc);
#else
    D3D12_RESOURCE_DESC desc = ID3D12Resource_GetDesc(t->resource);
#endif
    UINT64 total = 0;
    ID3D12Device_GetCopyableFootprints(_state.device, &desc, subresource, 1, 0,
                                       footprint, rows, row_bytes, &total);
    if (total == UINT64_MAX || !*rows || !*row_bytes || !footprint->Footprint.Depth) return 0;
    return total;
}

static void dx12_texture_upload(u32 tex, i32 mip, i32 layer, const void *data, u64 size) {
    gpu_dx12_texture *t = dx12_tex_get(tex);
    if (!t || !data || size == 0 || mip < 0 || mip >= t->mips || layer < 0 || layer >= t->layers) return;

    UINT subresource = (UINT)mip + (UINT)layer * (UINT)t->mips;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = {0};
    UINT num_rows = 0;
    UINT64 row_size_bytes = 0;
    UINT64 total_bytes = dx12_texture_footprint(t, subresource, &footprint, &num_rows, &row_size_bytes);
    if (!total_bytes || !dx12_ensure_frame()) return;

    // Slice from the persistent per-frame mapped upload ring when possible to
    // avoid CreateCommittedResource/Map/Unmap stalls on every texture upload.
    ID3D12Resource *staging = NULL;
    u8 *mapped = NULL;
    u64 ring_off = 0;
    ns_bool use_ring = dx12_upload_ring_alloc(total_bytes, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT,
                                              &staging, &ring_off, &mapped);
    if (!use_ring) {
        if (!dx12_create_committed_buffer(D3D12_HEAP_TYPE_UPLOAD, total_bytes,
                                          D3D12_RESOURCE_FLAG_NONE,
                                          D3D12_RESOURCE_STATE_GENERIC_READ,
                                          "ns tex upload staging", &staging)) return;
        dx12_track_buffer_create(DX12_HEAP_UPLOAD, total_bytes);
        if (FAILED(ID3D12Resource_Map(staging, 0, NULL, (void **)&mapped))) {
            ID3D12Resource_Release(staging);
            dx12_track_buffer_destroy(DX12_HEAP_UPLOAD, total_bytes);
            return;
        }
    }

    i32 mip_w = t->width >> mip; if (mip_w < 1) mip_w = 1;
    u64 src_row_pitch = (u64)gpu_pixel_format_row_pitch(t->pixel_format, mip_w, 1);
    u64 copy_bytes = src_row_pitch < (u64)footprint.Footprint.RowPitch ? src_row_pitch : (u64)footprint.Footprint.RowPitch;
    if (copy_bytes > (u64)row_size_bytes && row_size_bytes > 0) copy_bytes = (u64)row_size_bytes;
    const u8 *src = (const u8 *)data;
    for (UINT z = 0; z < footprint.Footprint.Depth; z++) {
        for (UINT y = 0; y < num_rows; y++) {
            u64 src_off = ((u64)z * (u64)num_rows + (u64)y) * src_row_pitch;
            if (src_off + copy_bytes > size) break;
            u64 dst_off = footprint.Offset + ((u64)z * (u64)num_rows + (u64)y) * (u64)footprint.Footprint.RowPitch;
            memcpy(mapped + dst_off, src + src_off, (size_t)copy_bytes);
        }
    }
    if (!use_ring) ID3D12Resource_Unmap(staging, 0, NULL);

    dx12_transition(t->resource, &t->state, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION dst_loc = {0};
    dst_loc.pResource = t->resource;
    dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst_loc.SubresourceIndex = subresource;
    D3D12_TEXTURE_COPY_LOCATION src_loc = {0};
    src_loc.pResource = staging;
    src_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src_loc.PlacedFootprint = footprint;
    src_loc.PlacedFootprint.Offset += ring_off;
    ID3D12GraphicsCommandList_CopyTextureRegion(_state.command_list, &dst_loc, 0, 0, 0, &src_loc, NULL);
    _state.perf_frame.upload_copies++;
    _state.perf_frame.upload_bytes += total_bytes;
    dx12_transition(t->resource, &t->state,
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (!use_ring) {
        dx12_defer_release_tracked((IUnknown *)staging, total_bytes, DX12_HEAP_UPLOAD);
        _state.frames[_state.frame_slot].deferred_staging_bytes += total_bytes;
        if (!_state.pass_open &&
            _state.frames[_state.frame_slot].deferred_staging_bytes > GPU_DX12_MAX_DEFERRED_STAGING) {
            dx12_flush_and_wait();
        }
    }
}

static ns_bool dx12_texture_format_supported(i32 format) {
    if (!_state.valid || !_state.device) return false;
    gpu_dx12_fmt fmt = dx12_format_info((gpu_pixel_format)format);
    if (fmt.resource == DXGI_FORMAT_UNKNOWN) return false;
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support = {0};
    support.Format = fmt.resource;
    if (FAILED(ID3D12Device_CheckFeatureSupport(_state.device, D3D12_FEATURE_FORMAT_SUPPORT,
                                                &support, sizeof(support)))) return false;
    return (support.Support1 & D3D12_FORMAT_SUPPORT1_TEXTURE2D) != 0 &&
           (support.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE) != 0;
}

static ns_bool dx12_texture_generate_mipmaps(u32 tex) {
    gpu_dx12_texture *t = dx12_tex_get(tex);
    if (!_state.valid || !t || _state.pass_open || t->mips <= 1 || t->is_depth || t->sample_count != 1 ||
        t->kind != TEXTURE_2D || !t->has_rtv_dsv) return false;
    u32 descriptors = (u32)(t->mips - 1) * GPU_DX12_SRV_TABLE_COUNT;
    if (!dx12_ensure_frame() || !dx12_reserve_descriptors(descriptors) ||
        _state.shader_heap_cursor + descriptors > _state.shader_heap_per_frame) return false;
    static dx12_bytecode s_vs = {0};
    static dx12_bytecode s_ps = {0};
    if (!s_vs.data) dx12_compile_hlsl(sdk_blit_hlsl_vs, "vs_blit", "vs_5_1", "ns_mip_vs", &s_vs);
    if (!s_ps.data) dx12_compile_hlsl(sdk_blit_hlsl_fs, "fs_blit", "ps_5_1", "ns_mip_ps", &s_ps);
    if (!s_vs.data || !s_ps.data) return false;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pdesc = {0};
    pdesc.pRootSignature = _state.root_sig;
    pdesc.VS.pShaderBytecode = s_vs.data;
    pdesc.VS.BytecodeLength = s_vs.size;
    pdesc.PS.pShaderBytecode = s_ps.data;
    pdesc.PS.BytecodeLength = s_ps.size;
    pdesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pdesc.SampleMask = UINT_MAX;
    pdesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pdesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pdesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pdesc.NumRenderTargets = 1;
    pdesc.RTVFormats[0] = t->rtv_dsv_format;
    pdesc.SampleDesc.Count = 1;
    ID3D12PipelineState *pso = NULL;
    HRESULT hr = ID3D12Device_CreateGraphicsPipelineState(_state.device, &pdesc,
                                                          &IID_ID3D12PipelineState, (void **)&pso);
    if (!dx12_check(hr, "CreateGraphicsPipelineState (mipmaps)", t->debug_name, false)) return false;
    ID3D12GraphicsCommandList_SetGraphicsRootSignature(_state.command_list, _state.root_sig);
    ID3D12GraphicsCommandList_SetPipelineState(_state.command_list, pso);
    ID3D12GraphicsCommandList_IASetPrimitiveTopology(_state.command_list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    D3D12_GPU_VIRTUAL_ADDRESS dummy_cbv_va = ID3D12Resource_GetGPUVirtualAddress(_state.dummy_cbv);
    ID3D12GraphicsCommandList_SetGraphicsRootConstantBufferView(_state.command_list, 0, dummy_cbv_va);
    ID3D12GraphicsCommandList_SetGraphicsRootConstantBufferView(_state.command_list, 1, dummy_cbv_va);
    ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(_state.command_list, 3, _state.static_dummy_uav_gpu);
    ID3D12GraphicsCommandList_SetGraphicsRootShaderResourceView(_state.command_list, 4, dummy_cbv_va);
    // OMSetRenderTargets consumes the CPU descriptor immediately.
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = dx12_cpu_handle(_state.tex_rtv_heap, _state.rtv_inc, GPU_DX12_RTV_HEAP_SIZE);
    dx12_transition(t->resource, &t->state,
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    for (i32 mip = 1; mip < t->mips; mip++) {
        i32 mw = t->width >> mip; if (mw < 1) mw = 1;
        i32 mh = t->height >> mip; if (mh < 1) mh = 1;
        D3D12_RESOURCE_BARRIER b0 = {0};
        b0.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b0.Transition.pResource = t->resource;
        b0.Transition.Subresource = (UINT)mip;
        b0.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        b0.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        ID3D12GraphicsCommandList_ResourceBarrier(_state.command_list, 1, &b0);
        u32 base = GPU_DX12_STATIC_DESC_COUNT + _state.frame_slot * _state.shader_heap_per_frame + _state.shader_heap_cursor;
        _state.shader_heap_cursor += GPU_DX12_SRV_TABLE_COUNT;
        // Tier 1 requires the whole bound table to contain valid descriptors.
        ID3D12Device_CopyDescriptorsSimple(_state.device, GPU_DX12_SRV_TABLE_COUNT,
                                           dx12_cpu_handle(_state.shader_srv_heap, _state.srv_inc, base),
                                           _state.dummy_srv_table_base, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_SHADER_RESOURCE_VIEW_DESC srv = {0};
        srv.Format = t->srv_format;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D.MostDetailedMip = (UINT)(mip - 1);
        srv.Texture2D.MipLevels = 1;
        ID3D12Device_CreateShaderResourceView(_state.device, t->resource, &srv,
                                              dx12_cpu_handle(_state.shader_srv_heap, _state.srv_inc, base + 1));
        D3D12_RENDER_TARGET_VIEW_DESC rdesc = {0};
        rdesc.Format = t->rtv_dsv_format;
        rdesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        rdesc.Texture2D.MipSlice = (UINT)mip;
        ID3D12Device_CreateRenderTargetView(_state.device, t->resource, &rdesc, rtv);
        ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(_state.command_list, 2,
                                                                 dx12_gpu_handle(_state.shader_srv_heap, _state.srv_inc, base));
        ID3D12GraphicsCommandList_OMSetRenderTargets(_state.command_list, 1, &rtv, FALSE, NULL);
        D3D12_VIEWPORT vp = {0.0f, 0.0f, (FLOAT)mw, (FLOAT)mh, 0.0f, 1.0f};
        D3D12_RECT sc = {0, 0, (LONG)mw, (LONG)mh};
        ID3D12GraphicsCommandList_RSSetViewports(_state.command_list, 1, &vp);
        ID3D12GraphicsCommandList_RSSetScissorRects(_state.command_list, 1, &sc);
        ID3D12GraphicsCommandList_DrawInstanced(_state.command_list, 3, 1, 0, 0);
        D3D12_RESOURCE_BARRIER b1 = b0;
        b1.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        b1.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        ID3D12GraphicsCommandList_ResourceBarrier(_state.command_list, 1, &b1);
    }
    dx12_defer_release((IUnknown *)pso);
    dx12_reset_cl_cache();
    return true;
}

static ns_bool dx12_texture_copy_from_buffer(u32 tex, i32 mip, i32 layer,
                                             u32 src_slot, u64 src_offset,
                                             u32 row_pitch, u32 image_pitch) {
    gpu_dx12_texture *t = dx12_tex_get(tex);
    gpu_dx12_memory *m = dx12_mem_get(src_slot);
    if (!t || !m || _state.pass_open || mip < 0 || mip >= t->mips || layer < 0 || layer >= t->layers) return false;
    UINT subresource = (UINT)mip + (UINT)layer * (UINT)t->mips;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = {0};
    UINT rows = 0;
    UINT64 row_bytes = 0;
    if (!dx12_texture_footprint(t, subresource, &footprint, &rows, &row_bytes)) return false;
    if (row_pitch) footprint.Footprint.RowPitch = row_pitch;
    UINT64 pitch = footprint.Footprint.RowPitch;
    UINT64 depth = footprint.Footprint.Depth;
    if (src_offset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT ||
        pitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT || pitch < row_bytes ||
        (depth > 1 && image_pitch && image_pitch != pitch * rows)) return false;
    UINT64 required = (rows * depth - 1) * pitch + row_bytes;
    if (src_offset > m->logical || required > m->logical - src_offset) return false;
    footprint.Offset = src_offset;
    if (!dx12_ensure_frame()) return false;
    ID3D12Resource *src_res = NULL;
    if (m->gpu_resource) {
        dx12_mem_sync_to_gpu(m);
        dx12_transition(m->gpu_resource, &m->gpu_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        src_res = m->gpu_resource;
    } else if (m->upload_resource) {
        src_res = m->upload_resource;
    } else {
        return false;
    }
    dx12_transition(t->resource, &t->state, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION dst_loc = {0};
    dst_loc.pResource = t->resource;
    dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst_loc.SubresourceIndex = subresource;
    D3D12_TEXTURE_COPY_LOCATION src_loc = {0};
    src_loc.pResource = src_res;
    src_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src_loc.PlacedFootprint = footprint;
    ID3D12GraphicsCommandList_CopyTextureRegion(_state.command_list, &dst_loc, 0, 0, 0, &src_loc, NULL);
    dx12_transition(t->resource, &t->state,
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    return true;
}

static void dx12_texture_destroy(u32 tex) {
    gpu_dx12_texture *t = dx12_tex_get(tex);
    if (!t) return;
    if (t->rtv_dsv_cap) {
        u8 *used = t->is_depth ? _state.tex_dsv_used : _state.tex_rtv_used;
        memset(used + t->rtv_dsv_base, 0, t->rtv_dsv_cap);
    }
    dx12_defer_release((IUnknown *)t->resource);
    memset(t, 0, sizeof(*t));
    _state.tex_generation++;
    _state.srv_table_dirty = true;
}

static u32 dx12_sampler_create(i32 min_filter, i32 mag_filter, i32 mip_filter,
                               i32 wrap_u, i32 wrap_v, i32 wrap_w,
                               i32 compare_func, i32 max_anisotropy) {
    ns_unused(min_filter); ns_unused(mag_filter); ns_unused(mip_filter);
    ns_unused(wrap_u); ns_unused(wrap_v); ns_unused(wrap_w);
    ns_unused(compare_func); ns_unused(max_anisotropy);
    return 1;
}

static void dx12_sampler_destroy(u32 smp) { ns_unused(smp); }

// ---- shaders & pipelines ----------------------------------------------------

#ifdef NS_DX12_BAKED
// Offline builds replace shader strings with keys in the compiler bundle.
// Use the same resource masks and thread dimensions as runtime compilation.
typedef struct dx12_baked_shader {
    const char *key, *entry, *profile;
    const u8 *code;
    size_t size;
    u32 usage, storage, mask, x, y, z;
} dx12_baked_shader;
#include "dx12_baked.generated.h"

static const dx12_baked_shader *dx12_baked_lookup(const char *key) {
    for (size_t i = 0; i < sizeof(dx12_baked) / sizeof(dx12_baked[0]); ++i) {
        if (!strcmp(key, dx12_baked[i].key)) return &dx12_baked[i];
    }
    return NULL;
}

static u32 dx12_source_storage_slots(const char *src, u32 *out_mask) {
    const dx12_baked_shader *s = dx12_baked_lookup(src);
    if (out_mask) *out_mask = s ? s->mask : 0;
    return s ? s->storage : 0;
}

static u32 dx12_source_usage(const char *src) {
    const dx12_baked_shader *s = dx12_baked_lookup(src);
    return s ? s->usage : 0;
}

static void dx12_parse_numthreads(const char *src, u32 *tx, u32 *ty, u32 *tz) {
    const dx12_baked_shader *s = dx12_baked_lookup(src);
    *tx = s ? s->x : 1;
    *ty = s ? s->y : 1;
    *tz = s ? s->z : 1;
}
#else
static ns_bool dx12_source_uses(const char *src, const char *sym) {
    return src && strstr(src, sym) != NULL;
}

static u32 dx12_source_storage_slots(const char *src, u32 *out_mask) {
    static const char prefix[] = "ns_storage_buffer_";
    u32 count = 0;
    u32 mask = 0;
    if (out_mask) *out_mask = 0;
    if (!src) return 0;
    ns_bool has_ro_storage_0 = dx12_source_uses(src, "register(t19)") &&
                               !dx12_source_uses(src, "RWByteAddressBuffer ns_storage_buffer_0");
    const char *at = src;
    while ((at = strstr(at, prefix)) != NULL) {
        at += sizeof(prefix) - 1;
        if (*at < '0' || *at > '9') continue;
        u64 index = 0;
        while (*at >= '0' && *at <= '9') {
            index = index * 10u + (u64)(*at - '0');
            at++;
        }
        if (index == 0 && has_ro_storage_0) continue;
        if (index < GPU_DX12_STORAGE_SLOT_COUNT) mask |= (1u << (u32)index);
        u32 req = index >= 0xffffffffu ? 0xffffffffu : (u32)index + 1;
        if (req > count) count = req;
    }
    ns_bool has_secondary_tex = dx12_source_uses(src, "ns_secondary_write_texture");
    at = src;
    while ((at = strstr(at, "register")) != NULL) {
        at += 8;
        if (*at && (((unsigned char)*at >= 'a' && (unsigned char)*at <= 'z') ||
                    ((unsigned char)*at >= 'A' && (unsigned char)*at <= 'Z') ||
                    ((unsigned char)*at >= '0' && (unsigned char)*at <= '9') || *at == '_')) {
            continue;
        }
        while (*at == ' ' || *at == '\t' || *at == '\r' || *at == '\n') at++;
        if (*at != '(') continue;
        at++;
        while (*at == ' ' || *at == '\t' || *at == '\r' || *at == '\n') at++;
        if (*at != 'u' && *at != 'U') continue;
        at++;
        if (*at < '0' || *at > '9') continue;
        u64 reg = 0;
        while (*at >= '0' && *at <= '9') {
            reg = reg * 10u + (u64)(*at - '0');
            at++;
        }
        while (*at == ' ' || *at == '\t' || *at == '\r' || *at == '\n') at++;
        if (*at != ')') continue;
        if (reg >= GPU_DX12_CORE_STORAGE_BINDING_BASE &&
            reg < GPU_DX12_CORE_STORAGE_BINDING_BASE + GPU_DX12_STORAGE_SLOT_COUNT) {
            if (reg == 15u && has_secondary_tex) continue;
            u32 slot_idx = (u32)(reg - GPU_DX12_CORE_STORAGE_BINDING_BASE);
            mask |= (1u << slot_idx);
            u32 req = slot_idx + 1u;
            if (req > count) count = req;
        }
    }
    if (out_mask) *out_mask = mask;
    return count;
}

static u32 dx12_source_usage(const char *src) {
    u32 u = 0;
    if (dx12_source_uses(src, "ns_root") || dx12_source_uses(src, "RootConstants")) u |= GPU_DX12_USE_ROOT;
    if (dx12_source_uses(src, "ns_uniforms")) u |= GPU_DX12_USE_SCENE;
    if (dx12_source_uses(src, "ns_shadow_map")) u |= GPU_DX12_USE_SHADOW;
    if (dx12_source_uses(src, "Texture2DArray<float> ns_shadow_map")) u |= GPU_DX12_USE_SHADOW_ARRAY;
    if (dx12_source_uses(src, "ns_texture_map")) u |= GPU_DX12_USE_TEXTURE_MAP;
    if (dx12_source_uses(src, "Texture2DArray<float4> ns_texture_map")) u |= GPU_DX12_USE_TEXTURE_MAP_ARRAY;
    if (dx12_source_uses(src, "ns_mask_map")) u |= GPU_DX12_USE_MASK_MAP;
    if (dx12_source_uses(src, "ns_read_texture")) u |= GPU_DX12_USE_READ_TEXTURE;
    if (dx12_source_uses(src, "ns_write_texture")) u |= GPU_DX12_USE_WRITE_TEXTURE;
    if (dx12_source_uses(src, "ns_secondary_write_texture")) u |= GPU_DX12_USE_SECONDARY_WRITE_TEXTURE;
    if (dx12_source_uses(src, "ns_texture_table")) u |= GPU_DX12_USE_TEXTURE_TABLE;
    if (dx12_source_uses(src, "register(t19)")) u |= GPU_DX12_USE_RO_STORAGE_0;
    return u;
}

static void dx12_parse_numthreads(const char *src, u32 *tx, u32 *ty, u32 *tz) {
    *tx = 8; *ty = 8; *tz = 1;
    if (!src) return;
    const char *at = src;
    while ((at = strchr(at, '[')) != NULL) {
        at++;
        while (*at == ' ' || *at == '\t' || *at == '\r' || *at == '\n') at++;
        if (strncmp(at, "numthreads", 10) != 0) continue;
        at += 10;
        while (*at == ' ' || *at == '\t' || *at == '\r' || *at == '\n') at++;
        if (*at != '(') continue;
        unsigned a = 0, b = 0, c = 0;
        if (sscanf(at + 1, " %u , %u , %u", &a, &b, &c) == 3 && a > 0 && b > 0 && c > 0) {
            *tx = a; *ty = b; *tz = c;
            return;
        }
    }
}

#endif

static const char *dx12_detect_foreign_shader_lang(const char *src) {
    if (!src) return NULL;
    if (strstr(src, "@compute") || strstr(src, "@vertex") || strstr(src, "@fragment") ||
        strstr(src, "@group(") || strstr(src, "@binding(") || strstr(src, "@workgroup_size") ||
        strstr(src, "var<storage") || strstr(src, "var<uniform")) {
        return "WGSL";
    }
    if (strstr(src, "#include <metal_stdlib>") || strstr(src, "using namespace metal") ||
        strstr(src, "[[buffer(") || strstr(src, "[[thread_position_in_grid]]")) {
        return "MSL";
    }
    if (strstr(src, "#version ") || strstr(src, "layout(") || strstr(src, "gl_GlobalInvocationID")) {
        return "GLSL";
    }
    return NULL;
}

#define DX12_SHADER_CACHE_MAGIC 0x4E534458u
#define DX12_SHADER_CACHE_VERSION 1u
#define DX12_SHADER_COMPILE_FLAGS D3DCOMPILE_OPTIMIZATION_LEVEL3

typedef struct dx12_shader_cache_header {
    u32 magic;
    u32 version;
    u32 size;
    u32 checksum;
} dx12_shader_cache_header;

static ns_bool dx12_shader_perf_enabled(void) {
    static i32 enabled = -1;
    if (enabled < 0) {
        const char *v = getenv("NS_GPU_SHADER_PERF");
        enabled = (v && v[0] && v[0] != '0') ? 1 : 0;
    }
    return enabled == 1;
}

static f64 dx12_now_ms(void) {
    LARGE_INTEGER freq = _state.qpc_freq;
    if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER now = {0};
    QueryPerformanceCounter(&now);
    return freq.QuadPart > 0 ? (f64)now.QuadPart * 1000.0 / (f64)freq.QuadPart : 0.0;
}

static u64 dx12_fnv1a_64_update(u64 h, const void *data, size_t len) {
    const u8 *p = (const u8 *)data;
    for (size_t i = 0; i < len; i++) {
        h ^= (u64)p[i];
        h *= 1099511628211ull;
    }
    return h;
}

static u32 dx12_fnv1a_32(const void *data, size_t len) {
    u32 h = 2166136261u;
    const u8 *p = (const u8 *)data;
    for (size_t i = 0; i < len; i++) {
        h ^= (u32)p[i];
        h *= 16777619u;
    }
    return h;
}

static void dx12_mkdirs(const char *path) {
    if (!path || !path[0]) return;
    char buf[MAX_PATH];
    size_t n = strlen(path);
    if (n >= sizeof(buf)) return;
    memcpy(buf, path, n + 1);
    for (size_t i = 0; i < n; i++) {
        if (buf[i] == '\\' || buf[i] == '/') {
            if (i == 2 && buf[1] == ':') continue;
            if (i == 0) continue;
            char saved = buf[i];
            buf[i] = '\0';
            CreateDirectoryA(buf, NULL);
            buf[i] = saved;
        }
    }
    CreateDirectoryA(buf, NULL);
}

static ns_bool dx12_shader_cache_dir(char *out, size_t cap) {
    static i32 state = 0;
    static char cached_dir[MAX_PATH];
    if (state == 0) {
        char disabled[16];
        DWORD dn = GetEnvironmentVariableA("NS_SHADER_CACHE", disabled, (DWORD)sizeof(disabled));
        if (dn > 0 && disabled[0] == '0' && disabled[1] == '\0') {
            state = -1;
        } else {
            char env[MAX_PATH];
            DWORD n = GetEnvironmentVariableA("NS_SHADER_CACHE_DIR", env, (DWORD)sizeof(env));
            if (n > 0 && n < sizeof(cached_dir)) {
                snprintf(cached_dir, sizeof(cached_dir), "%s", env);
                state = 1;
            } else {
                n = GetEnvironmentVariableA("LOCALAPPDATA", env, (DWORD)sizeof(env));
                if (n > 0 && n + 16 < sizeof(cached_dir)) {
                    snprintf(cached_dir, sizeof(cached_dir), "%s\\ns\\cache\\dx12", env);
                    state = 1;
                } else {
                    n = GetEnvironmentVariableA("TEMP", env, (DWORD)sizeof(env));
                    if (n > 0 && n + 20 < sizeof(cached_dir)) {
                        snprintf(cached_dir, sizeof(cached_dir), "%s\\ns-shader-cache\\dx12", env);
                        state = 1;
                    } else {
                        state = -1;
                    }
                }
            }
            if (state == 1) dx12_mkdirs(cached_dir);
        }
    }
    if (state != 1) return false;
    size_t len = strlen(cached_dir);
    if (len == 0 || len >= cap) return false;
    memcpy(out, cached_dir, len + 1);
    return true;
}

static ns_bool dx12_shader_cache_path(const char *src, const char *entry, const char *profile,
                                      char *out, size_t cap) {
#ifdef NS_DX12_BAKED
    return false;
#endif
    char dir[MAX_PATH];
    if (!dx12_shader_cache_dir(dir, sizeof(dir))) return false;
    u32 ver = DX12_SHADER_CACHE_VERSION;
    u32 flags = DX12_SHADER_COMPILE_FLAGS;
    u64 src_len = (u64)strlen(src);
    size_t entry_len = strlen(entry);
    size_t profile_len = strlen(profile);

    u64 h0 = 14695981039346656037ull;
    h0 = dx12_fnv1a_64_update(h0, &ver, sizeof(ver));
    h0 = dx12_fnv1a_64_update(h0, profile, profile_len + 1);
    h0 = dx12_fnv1a_64_update(h0, entry, entry_len + 1);
    h0 = dx12_fnv1a_64_update(h0, &flags, sizeof(flags));
    h0 = dx12_fnv1a_64_update(h0, &src_len, sizeof(src_len));
    h0 = dx12_fnv1a_64_update(h0, src, (size_t)src_len);

    u64 h1 = 0x9E3779B97F4A7C15ull ^ 14695981039346656037ull;
    h1 = dx12_fnv1a_64_update(h1, src, (size_t)src_len);
    h1 = dx12_fnv1a_64_update(h1, &src_len, sizeof(src_len));
    h1 = dx12_fnv1a_64_update(h1, &flags, sizeof(flags));
    h1 = dx12_fnv1a_64_update(h1, entry, entry_len + 1);
    h1 = dx12_fnv1a_64_update(h1, profile, profile_len + 1);
    h1 = dx12_fnv1a_64_update(h1, &ver, sizeof(ver));

    int written = snprintf(out, cap, "%s\\%016llx_%016llx.dxbc", dir,
                           (unsigned long long)h0, (unsigned long long)h1);
    return written > 0 && (size_t)written < cap;
}

static ns_bool dx12_read_all(HANDLE fh, void *buf, DWORD bytes) {
    u8 *p = (u8 *)buf;
    DWORD done = 0;
    while (done < bytes) {
        DWORD got = 0;
        if (!ReadFile(fh, p + done, bytes - done, &got, NULL) || got == 0) return false;
        done += got;
    }
    return true;
}

static ns_bool dx12_write_all(HANDLE fh, const void *buf, DWORD bytes) {
    const u8 *p = (const u8 *)buf;
    DWORD done = 0;
    while (done < bytes) {
        DWORD put = 0;
        if (!WriteFile(fh, p + done, bytes - done, &put, NULL) || put == 0) return false;
        done += put;
    }
    return true;
}

static ns_bool dx12_shader_cache_load(const char *path, dx12_bytecode *out) {
    out->data = NULL;
    out->size = 0;
    if (!path || !path[0]) return false;
    HANDLE fh = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (fh == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER fsz = {0};
    dx12_shader_cache_header hdr = {0};
    ns_bool ok = false;
    u8 *data = NULL;
    if (GetFileSizeEx(fh, &fsz) && fsz.QuadPart > (LONGLONG)sizeof(hdr) &&
        fsz.QuadPart < (64ll * 1024ll * 1024ll) &&
        dx12_read_all(fh, &hdr, (DWORD)sizeof(hdr)) &&
        hdr.magic == DX12_SHADER_CACHE_MAGIC &&
        hdr.version == DX12_SHADER_CACHE_VERSION &&
        hdr.size > 0 &&
        (LONGLONG)sizeof(hdr) + (LONGLONG)hdr.size == fsz.QuadPart) {
        data = (u8 *)malloc((size_t)hdr.size);
        if (data && dx12_read_all(fh, data, (DWORD)hdr.size) &&
            dx12_fnv1a_32(data, (size_t)hdr.size) == hdr.checksum) {
            out->data = data;
            out->size = (size_t)hdr.size;
            data = NULL;
            ok = true;
        }
    }
    free(data);
    CloseHandle(fh);
    return ok;
}

static void dx12_shader_cache_save(const char *path, const dx12_bytecode *bc) {
    if (!path || !path[0] || !bc || !bc->data || bc->size == 0 || bc->size > 0x7FFFFFFFu) return;
    char tmp[MAX_PATH + 64];
    int n = snprintf(tmp, sizeof(tmp), "%s.%lu.%lu.tmp", path,
                     (unsigned long)GetCurrentProcessId(), (unsigned long)GetCurrentThreadId());
    if (n <= 0 || (size_t)n >= sizeof(tmp)) return;
    HANDLE fh = CreateFileA(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (fh == INVALID_HANDLE_VALUE) return;
    dx12_shader_cache_header hdr = {
        .magic = DX12_SHADER_CACHE_MAGIC,
        .version = DX12_SHADER_CACHE_VERSION,
        .size = (u32)bc->size,
        .checksum = dx12_fnv1a_32(bc->data, bc->size),
    };
    ns_bool ok = dx12_write_all(fh, &hdr, (DWORD)sizeof(hdr)) &&
                 dx12_write_all(fh, bc->data, (DWORD)bc->size);
    CloseHandle(fh);
    if (!ok || !MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileA(tmp);
    }
}

typedef struct dx12_compile_task {
    const char *src;
    const char *entry;
    const char *profile;
    const char *name;
    dx12_bytecode out;
    ns_bool ok;
    char error[1024];
} dx12_compile_task;

static ns_bool dx12_compile_hlsl_raw(const char *src, const char *entry, const char *profile,
                                     const char *name, dx12_bytecode *out, char *err_buf, size_t err_cap) {
    out->data = NULL;
    out->size = 0;
    if (err_buf && err_cap > 0) err_buf[0] = '\0';
    if (!src || !src[0] || !entry || !entry[0]) return false;
#ifdef NS_DX12_BAKED
    const dx12_baked_shader *s = dx12_baked_lookup(src);
    if (!s || strcmp(s->entry, entry) || strcmp(s->profile, profile)) return false;
    out->data = (u8 *)malloc(s->size);
    if (!out->data) return false;
    memcpy(out->data, s->code, s->size);
    out->size = s->size;
    return true;
#else
    ID3DBlob *code = NULL;
    ID3DBlob *err = NULL;
    HRESULT hr = D3DCompile(src, strlen(src), name ? name : entry, NULL, NULL,
                            entry, profile, DX12_SHADER_COMPILE_FLAGS, 0, &code, &err);
    if (FAILED(hr)) {
        const char *msg = err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "(no error message)";
        if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "%s", msg);
        if (code) ID3D10Blob_Release(code);
        if (err) ID3D10Blob_Release(err);
        return false;
    }
    if (err) ID3D10Blob_Release(err);
    size_t sz = (size_t)ID3D10Blob_GetBufferSize(code);
    u8 *copy = sz > 0 ? (u8 *)malloc(sz) : NULL;
    if (!copy) {
        ID3D10Blob_Release(code);
        if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "out of memory copying DXBC");
        return false;
    }
    memcpy(copy, ID3D10Blob_GetBufferPointer(code), sz);
    ID3D10Blob_Release(code);
    out->data = copy;
    out->size = sz;
    return true;
#endif
}

static void dx12_report_compile_error(const char *src, const char *entry, const char *profile,
                                      const char *name, const char *msg) {
    const char *foreign = dx12_detect_foreign_shader_lang(src);
    if (foreign) {
        ns_warn("gpu", "DX12 requires HLSL source (gpu_shader_target() == \"hlsl\") for %s, but %s appears to be %s\n",
                profile, name ? name : entry, foreign);
    }
    ns_warn("gpu", "DX12 HLSL compile failed (%s %s): %s\n",
            name ? name : entry, profile, (msg && msg[0]) ? msg : "(no error message)");
}

static DWORD WINAPI dx12_compile_thread(LPVOID param) {
    dx12_compile_task *task = (dx12_compile_task *)param;
    task->ok = dx12_compile_hlsl_raw(task->src, task->entry, task->profile, task->name,
                                     &task->out, task->error, sizeof(task->error));
    return 0;
}

static ns_bool dx12_compile_hlsl(const char *src, const char *entry, const char *profile,
                                 const char *name, dx12_bytecode *out) {
    out->data = NULL;
    out->size = 0;
    if (!src || !src[0] || !entry || !entry[0]) return false;
    ns_bool perf = dx12_shader_perf_enabled();
    f64 t0 = perf ? dx12_now_ms() : 0.0;
    char cache_path[MAX_PATH];
    ns_bool have_path = dx12_shader_cache_path(src, entry, profile, cache_path, sizeof(cache_path));
    if (have_path && dx12_shader_cache_load(cache_path, out)) {
        if (perf) fprintf(stderr, "[dx12 shader] %s %s hit %.2fms\n", name ? name : entry, profile, dx12_now_ms() - t0);
        return true;
    }
    char err_buf[1024];
    if (!dx12_compile_hlsl_raw(src, entry, profile, name, out, err_buf, sizeof(err_buf))) {
        dx12_report_compile_error(src, entry, profile, name, err_buf);
        return false;
    }
    if (have_path) dx12_shader_cache_save(cache_path, out);
    if (perf) fprintf(stderr, "[dx12 shader] %s %s miss %.2fms\n", name ? name : entry, profile, dx12_now_ms() - t0);
    return true;
}

static u32 dx12_shader_graphics_create(const char *vs_src, const char *fs_src,
                                       const char *vs_entry, const char *fs_entry,
                                       const char *name, u64 hash) {
    ns_unused(hash);
    if (!_state.valid || !vs_src || !fs_src || !vs_entry || !fs_entry) return 0;
    u32 id = 0;
    for (u32 i = 1; i < GPU_DX12_MAX_SHADERS; i++) {
        if (!_state.shaders[i].used) { id = i; break; }
    }
    if (id == 0) return 0;

    ns_bool perf = dx12_shader_perf_enabled();
    f64 t0 = perf ? dx12_now_ms() : 0.0;
    char vs_path[MAX_PATH] = {0};
    char fs_path[MAX_PATH] = {0};
    ns_bool have_vs_path = dx12_shader_cache_path(vs_src, vs_entry, "vs_5_1", vs_path, sizeof(vs_path));
    ns_bool have_fs_path = dx12_shader_cache_path(fs_src, fs_entry, "ps_5_1", fs_path, sizeof(fs_path));

    dx12_bytecode vs = {0};
    dx12_bytecode fs = {0};
    ns_bool vs_ok = have_vs_path && dx12_shader_cache_load(vs_path, &vs);
    ns_bool fs_ok = have_fs_path && dx12_shader_cache_load(fs_path, &fs);
    ns_bool vs_hit = vs_ok;
    ns_bool fs_hit = fs_ok;

    if (!vs_ok && !fs_ok) {
        dx12_compile_task vs_task = {
            .src = vs_src,
            .entry = vs_entry,
            .profile = "vs_5_1",
            .name = name,
        };
        char fs_err[1024];
        HANDLE thread = CreateThread(NULL, 0, dx12_compile_thread, &vs_task, 0, NULL);
        if (thread) {
            fs_ok = dx12_compile_hlsl_raw(fs_src, fs_entry, "ps_5_1", name, &fs, fs_err, sizeof(fs_err));
            WaitForSingleObject(thread, INFINITE);
            CloseHandle(thread);
            vs_ok = vs_task.ok;
            vs = vs_task.out;
            if (!vs_ok) dx12_report_compile_error(vs_src, vs_entry, "vs_5_1", name, vs_task.error);
            if (!fs_ok) dx12_report_compile_error(fs_src, fs_entry, "ps_5_1", name, fs_err);
        } else {
            vs_ok = dx12_compile_hlsl_raw(vs_src, vs_entry, "vs_5_1", name, &vs, vs_task.error, sizeof(vs_task.error));
            if (!vs_ok) dx12_report_compile_error(vs_src, vs_entry, "vs_5_1", name, vs_task.error);
            fs_ok = dx12_compile_hlsl_raw(fs_src, fs_entry, "ps_5_1", name, &fs, fs_err, sizeof(fs_err));
            if (!fs_ok) dx12_report_compile_error(fs_src, fs_entry, "ps_5_1", name, fs_err);
        }
    } else {
        if (!vs_ok) {
            char vs_err[1024];
            vs_ok = dx12_compile_hlsl_raw(vs_src, vs_entry, "vs_5_1", name, &vs, vs_err, sizeof(vs_err));
            if (!vs_ok) dx12_report_compile_error(vs_src, vs_entry, "vs_5_1", name, vs_err);
        }
        if (!fs_ok) {
            char fs_err[1024];
            fs_ok = dx12_compile_hlsl_raw(fs_src, fs_entry, "ps_5_1", name, &fs, fs_err, sizeof(fs_err));
            if (!fs_ok) dx12_report_compile_error(fs_src, fs_entry, "ps_5_1", name, fs_err);
        }
    }

    if (vs_ok && !vs_hit && have_vs_path) dx12_shader_cache_save(vs_path, &vs);
    if (fs_ok && !fs_hit && have_fs_path) dx12_shader_cache_save(fs_path, &fs);
    if (perf) {
        fprintf(stderr, "[dx12 shader] %s vs=%s ps=%s %.2fms\n",
                name ? name : "shader", vs_hit ? "hit" : "miss", fs_hit ? "hit" : "miss",
                dx12_now_ms() - t0);
    }

    if (!vs_ok || !fs_ok) {
        free(vs.data);
        free(fs.data);
        return 0;
    }
    u32 vs_mask = 0;
    u32 fs_mask = 0;
    u32 storage = dx12_source_storage_slots(vs_src, &vs_mask);
    u32 fs_storage = dx12_source_storage_slots(fs_src, &fs_mask);
    if (fs_storage > storage) storage = fs_storage;
    if (storage > GPU_DX12_STORAGE_SLOT_COUNT) storage = GPU_DX12_STORAGE_SLOT_COUNT;

    gpu_dx12_shader *s = &_state.shaders[id];
    memset(s, 0, sizeof(*s));
    s->vs = vs;
    s->fs = fs;
    s->usage = dx12_source_usage(vs_src) | dx12_source_usage(fs_src);
    s->storage_count = storage;
    s->uav_storage_mask = vs_mask | fs_mask;
    s->used = true;
    snprintf(s->name, sizeof(s->name), "%s", name ? name : "shader");
    return id;
}

// Optional executable companion produced from the same typed shaders as the
// AOT constants. A missing, stale or damaged record takes the normal FXC path.
typedef struct dx12_packed_header {
    u64 key;
    u32 code_bytes;
    u32 program_bytes;
    u32 checksum;
    u32 magic;
} dx12_packed_header;

static ns_bool dx12_packed_shader(const char *src, const char *entry, dx12_bytecode *cs, u32 *program_bytes) {
    if (_state.no_shader_pack) return false;
    WCHAR path[MAX_PATH + 6];
    DWORD len = GetModuleFileNameW(NULL, path, MAX_PATH);
    if (!len || len >= MAX_PATH) return false;
    memcpy(path + len, L".dx12", sizeof(L".dx12"));
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) {
        _state.no_shader_pack = true;
        return false;
    }
    u64 key = dx12_fnv1a_64_update(14695981039346656037ull, entry, strlen(entry) + 1);
    key = dx12_fnv1a_64_update(key, src, strlen(src));
    dx12_packed_header hdr;
    ns_bool ok = false;
    while (dx12_read_all(file, &hdr, sizeof(hdr))) {
        if (hdr.magic != 0x3150534Eu || hdr.code_bytes < 32 || hdr.code_bytes > 64u * 1024u * 1024u ||
            hdr.program_bytes > 65536u || (hdr.program_bytes & 15u)) break;
        DWORD bytes = hdr.code_bytes + hdr.program_bytes;
        if (hdr.key != key) {
            if (SetFilePointer(file, (LONG)bytes, NULL, FILE_CURRENT) == INVALID_SET_FILE_POINTER) break;
            continue;
        }
        u8 *data = (u8 *)malloc(bytes);
        if (!data) break;
        if (dx12_read_all(file, data, bytes) && !memcmp(data, "DXBC", 4) &&
            dx12_fnv1a_32(data, bytes) == hdr.checksum) {
            *cs = (dx12_bytecode){data, hdr.code_bytes};
            *program_bytes = hdr.program_bytes;
            ok = true;
        } else {
            free(data);
        }
        break;
    }
    CloseHandle(file);
    return ok;
}

// Compact programs have no uniforms. Upload their immutable instruction
// table once and keep it in device memory for all subsequent dispatches.
static ID3D12Resource *dx12_upload_program(const u8 *data, u64 bytes) {
    if (!dx12_ensure_frame()) return NULL;
    u64 size = dx12_align_up(bytes, 256);
    ID3D12Resource *upload = NULL, *buffer = NULL;
    if (!dx12_create_committed_buffer(D3D12_HEAP_TYPE_UPLOAD, size, D3D12_RESOURCE_FLAG_NONE,
                                      D3D12_RESOURCE_STATE_GENERIC_READ, "ns program upload", &upload)) return NULL;
    void *p = NULL;
    if (FAILED(ID3D12Resource_Map(upload, 0, NULL, &p))) {
        ID3D12Resource_Release(upload);
        return NULL;
    }
    memcpy(p, data, (size_t)bytes);
    ID3D12Resource_Unmap(upload, 0, NULL);
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COPY_DEST;
    if (!dx12_create_committed_buffer(D3D12_HEAP_TYPE_DEFAULT, size, D3D12_RESOURCE_FLAG_NONE, state,
                                      "ns compute program", &buffer)) {
        ID3D12Resource_Release(upload);
        return NULL;
    }
    dx12_track_buffer_create(DX12_HEAP_UPLOAD, size);
    dx12_track_buffer_create(DX12_HEAP_DEFAULT, size);
    ID3D12GraphicsCommandList_CopyBufferRegion(_state.command_list, buffer, 0, upload, 0, bytes);
    dx12_transition(buffer, &state, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
    dx12_defer_release_tracked((IUnknown *)upload, size, DX12_HEAP_UPLOAD);
    return buffer;
}

// Driver pipeline binaries are local to an adapter. Key them on the exact
// bytecode and serialized root signature, independently of the FXC cache.
static ns_bool dx12_pipeline_path(dx12_bytecode cs, char *out, size_t cap) {
    char dir[MAX_PATH];
    if (!_state.has_adapter_luid || !dx12_shader_cache_dir(dir, sizeof(dir))) return false;
    u64 key = dx12_fnv1a_64_update(_state.root_hash, cs.data, cs.size);
    int n = snprintf(out, cap, "%s\\%08x%08x_%016llx.pso", dir, (unsigned)_state.adapter_luid.HighPart,
                     (unsigned)_state.adapter_luid.LowPart, (unsigned long long)key);
    return n > 0 && (size_t)n < cap;
}

static ID3D12PipelineState *dx12_compute_pipeline(dx12_bytecode cs, const char *entry, ns_bool packed) {
    ns_bool perf = dx12_shader_perf_enabled();
    f64 start = perf ? dx12_now_ms() : 0.0;
    char path[MAX_PATH];
    ns_bool cache = dx12_pipeline_path(cs, path, sizeof(path));
    dx12_bytecode blob = {0};
    ns_bool hit = cache && dx12_shader_cache_load(path, &blob);
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {0};
    desc.pRootSignature = _state.root_sig;
    desc.CS.pShaderBytecode = cs.data;
    desc.CS.BytecodeLength = cs.size;
    desc.CachedPSO.pCachedBlob = blob.data;
    desc.CachedPSO.CachedBlobSizeInBytes = blob.size;
    ID3D12PipelineState *pso = NULL;
    HRESULT hr = ID3D12Device_CreateComputePipelineState(_state.device, &desc, &IID_ID3D12PipelineState, (void **)&pso);
    free(blob.data);
    if (FAILED(hr) && hit && !dx12_device_error(hr) && SUCCEEDED(ID3D12Device_GetDeviceRemovedReason(_state.device))) {
        // A driver update can invalidate an otherwise intact binary.
        hit = false;
        desc.CachedPSO = (D3D12_CACHED_PIPELINE_STATE){0};
        hr = ID3D12Device_CreateComputePipelineState(_state.device, &desc, &IID_ID3D12PipelineState, (void **)&pso);
    }
    if (FAILED(hr)) {
        // Packed programs may fall back to source on a working device.
        if (!packed || dx12_device_error(hr) || FAILED(ID3D12Device_GetDeviceRemovedReason(_state.device))) {
            dx12_check(hr, "CreateComputePipelineState", entry, false);
        }
        return NULL;
    }
    if (cache && !hit) {
        ID3DBlob *saved = NULL;
        if (SUCCEEDED(ID3D12PipelineState_GetCachedBlob(pso, &saved)) && saved) {
            dx12_bytecode data = {ID3D10Blob_GetBufferPointer(saved), ID3D10Blob_GetBufferSize(saved)};
            dx12_shader_cache_save(path, &data);
            ID3D10Blob_Release(saved);
        }
    }
    if (perf) fprintf(stderr, "[dx12 pipeline] %s %s %.2fms\n", entry, hit ? "hit" : "create", dx12_now_ms() - start);
    return pso;
}

static u32 dx12_shader_compute_create(const char *src, const char *entry, const char *name, u64 hash) {
    ns_unused(hash);
    if (!_state.valid || !src || !entry) return 0;
    u32 id = 0;
    for (u32 i = 1; i < GPU_DX12_MAX_SHADERS; i++) {
        if (!_state.shaders[i].used) { id = i; break; }
    }
    if (id == 0) return 0;

    dx12_bytecode cs = {0};
    ID3D12PipelineState *pso = NULL;
    ID3D12Resource *program = NULL;
    u32 program_bytes = 0;
    if (dx12_packed_shader(src, entry, &cs, &program_bytes)) {
        pso = dx12_compute_pipeline(cs, entry, true);
        if (pso && program_bytes) {
            program = dx12_upload_program(cs.data + cs.size, program_bytes);
            if (!program) {
                ID3D12PipelineState_Release(pso);
                pso = NULL;
            }
        }
        if (!pso) {
            free(cs.data);
            cs = (dx12_bytecode){0};
            program_bytes = 0;
        } else if (dx12_shader_perf_enabled()) {
            fprintf(stderr, "[dx12 shader] %s cs_5_1 packed program=%u\n", entry, program_bytes);
        }
    }
    if (!pso && _state.valid) {
        if (!dx12_compile_hlsl(src, entry, "cs_5_1", name, &cs)) return 0;
        pso = dx12_compute_pipeline(cs, entry, false);
    }
    if (!pso) {
        free(cs.data);
        return 0;
    }

    u32 cs_mask = 0;
    u32 storage = dx12_source_storage_slots(src, &cs_mask);
    if (storage > GPU_DX12_STORAGE_SLOT_COUNT) storage = GPU_DX12_STORAGE_SLOT_COUNT;

    gpu_dx12_shader *s = &_state.shaders[id];
    memset(s, 0, sizeof(*s));
    s->cs = cs;
    s->compute_pso = pso;
    s->program = program;
    s->program_bytes = dx12_align_up(program_bytes, 256);
    dx12_parse_numthreads(src, &s->tg_x, &s->tg_y, &s->tg_z);
    s->usage = dx12_source_usage(src);
    s->storage_count = storage;
    s->uav_storage_mask = cs_mask;
    s->used = true;
    snprintf(s->name, sizeof(s->name), "%s", name ? name : "compute");
    return id;
}

static void dx12_shader_destroy(u32 shader_id) {
    if (shader_id == 0 || shader_id >= GPU_DX12_MAX_SHADERS) return;
    gpu_dx12_shader *s = &_state.shaders[shader_id];
    if (!s->used) return;
    free(s->vs.data);
    free(s->fs.data);
    free(s->cs.data);
    if (s->compute_pso) dx12_defer_release((IUnknown *)s->compute_pso);
    dx12_defer_release_tracked((IUnknown *)s->program, s->program_bytes, DX12_HEAP_DEFAULT);
    for (u32 i = 0; i < s->pipeline_count; i++) {
        if (s->pipelines[i].pso) dx12_defer_release((IUnknown *)s->pipelines[i].pso);
    }
    free(s->pipelines);
    memset(s, 0, sizeof(*s));
}

static ID3D12PipelineState *dx12_graphics_pso(gpu_dx12_shader *s, const gpu_dx12_pso_entry *key) {
    if (!_state.valid || !s || !s->vs.data || !s->fs.data) return NULL;
    for (u32 i = 0; i < s->pipeline_count; i++) {
        gpu_dx12_pso_entry *e = &s->pipelines[i];
        if (memcmp(&e->state, &key->state, sizeof(gpu_v2_state_desc)) == 0 &&
            memcmp(e->colors, key->colors, sizeof(e->colors)) == 0 &&
            e->num_rtvs == key->num_rtvs &&
            e->depth == key->depth &&
            e->has_stencil == key->has_stencil &&
            e->sample_count == key->sample_count &&
            e->depth_test == key->depth_test) {
            return e->pso;
        }
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {0};
    desc.pRootSignature = _state.root_sig;
    desc.VS.pShaderBytecode = s->vs.data;
    desc.VS.BytecodeLength = s->vs.size;
    desc.PS.pShaderBytecode = s->fs.data;
    desc.PS.BytecodeLength = s->fs.size;
    desc.SampleMask = UINT_MAX;

    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = dx12_cull((gpu_cull_mode)key->state.cull_mode);
    desc.RasterizerState.FrontCounterClockwise = key->state.face_winding == FACE_WINDING_CCW ? TRUE : FALSE;
    desc.RasterizerState.DepthClipEnable = TRUE;

    desc.BlendState.IndependentBlendEnable = FALSE;
    for (u32 i = 0; i < 4; i++) {
        D3D12_RENDER_TARGET_BLEND_DESC *rt = &desc.BlendState.RenderTarget[i];
        rt->RenderTargetWriteMask = (UINT8)(key->state.color_mask & 0xfu);
        if (key->state.blend_preset != GPU_BLEND_OFF) {
            rt->BlendEnable = TRUE;
            rt->BlendOp = D3D12_BLEND_OP_ADD;
            rt->BlendOpAlpha = D3D12_BLEND_OP_ADD;
            if (key->state.blend_preset == GPU_BLEND_ADDITIVE) {
                rt->SrcBlend = D3D12_BLEND_SRC_ALPHA;
                rt->DestBlend = D3D12_BLEND_ONE;
            } else if (key->state.blend_preset == GPU_BLEND_PREMULTIPLIED) {
                rt->SrcBlend = D3D12_BLEND_ONE;
                rt->DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
            } else {
                rt->SrcBlend = D3D12_BLEND_SRC_ALPHA;
                rt->DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
            }
            rt->SrcBlendAlpha = D3D12_BLEND_ONE;
            rt->DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
        }
    }

    ns_bool depth_enabled = key->depth != DXGI_FORMAT_UNKNOWN && key->depth_test;
    ns_bool stencil_enabled = key->has_stencil && gpu_v2_stencil_enabled(&key->state);
    desc.DepthStencilState.DepthEnable = depth_enabled ? TRUE : FALSE;
    desc.DepthStencilState.DepthWriteMask =
        (depth_enabled && key->state.depth_write) ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    desc.DepthStencilState.DepthFunc = dx12_compare((gpu_compare_func)key->state.depth_compare);
    desc.DepthStencilState.StencilEnable = stencil_enabled ? TRUE : FALSE;
    desc.DepthStencilState.StencilReadMask = 0xff;
    desc.DepthStencilState.StencilWriteMask = 0xff;
    D3D12_DEPTH_STENCILOP_DESC st_op = {
        .StencilFailOp = D3D12_STENCIL_OP_KEEP,
        .StencilDepthFailOp = D3D12_STENCIL_OP_KEEP,
        .StencilPassOp = dx12_stencil_op((gpu_stencil_op)key->state.stencil_pass_op),
        .StencilFunc = dx12_compare((gpu_compare_func)key->state.stencil_compare),
    };
    desc.DepthStencilState.FrontFace = st_op;
    desc.DepthStencilState.BackFace = st_op;

    desc.PrimitiveTopologyType = dx12_topology_type((gpu_primitive_type)key->state.primitive_type);
    desc.NumRenderTargets = key->num_rtvs;
    for (u32 i = 0; i < key->num_rtvs && i < 4; i++) desc.RTVFormats[i] = key->colors[i];
    desc.DSVFormat = key->depth;
    desc.SampleDesc.Count = key->sample_count;

    ID3D12PipelineState *pso = NULL;
    HRESULT hr = ID3D12Device_CreateGraphicsPipelineState(_state.device, &desc,
                                                          &IID_ID3D12PipelineState, (void **)&pso);
    if (!dx12_check(hr, "CreateGraphicsPipelineState", s->name, false)) return NULL;
    _state.perf_frame.pso_creates++;

    if (s->pipeline_count == s->pipeline_capacity) {
        u32 cap = s->pipeline_capacity ? s->pipeline_capacity * 2 : 8;
        gpu_dx12_pso_entry *grown = (gpu_dx12_pso_entry *)realloc(s->pipelines, sizeof(gpu_dx12_pso_entry) * cap);
        if (!grown) {
            ID3D12PipelineState_Release(pso);
            return NULL;
        }
        s->pipelines = grown;
        s->pipeline_capacity = cap;
    }
    gpu_dx12_pso_entry *entry = &s->pipelines[s->pipeline_count++];
    *entry = *key;
    entry->pso = pso;
    return pso;
}

// Validate the same PSO that draw will use without touching the current pass.
// This lets a caller fall back when a shader compiled but the driver rejects it.
static ns_bool dx12_prewarm_pass(u32 shader, const gpu_v2_state_desc *state,
                                  u32 color0, u32 color1, u32 color2, u32 color3,
                                  u32 depth, i32 priority, u32 handle) {
    ns_unused(priority);
    u32 colors[4] = {color0, color1, color2, color3};
    gpu_dx12_pso_entry key = {.state = *state, .sample_count = 1, .depth_test = true};
    ns_bool valid = _state.valid && shader > 0 && shader < GPU_DX12_MAX_SHADERS;
    for (u32 i = 0; i < 4 && valid; i++) {
        if (!colors[i]) continue;
        gpu_dx12_texture *t = dx12_tex_get(colors[i]);
        valid = t && t->has_rtv_dsv && !t->is_depth;
        if (valid) {
            key.colors[i] = t->rtv_dsv_format;
            key.num_rtvs = i + 1;
            key.sample_count = t->sample_count;
        }
    }
    if (valid && depth) {
        gpu_dx12_texture *t = dx12_tex_get(depth);
        valid = t && t->has_rtv_dsv && t->is_depth;
        if (valid) {
            key.depth = t->rtv_dsv_format;
            key.sample_count = t->sample_count;
        }
    }
    gpu_v2_prewarm_complete(handle, valid && dx12_graphics_pso(&_state.shaders[shader], &key) != NULL);
    return true;
}

// ---- passes -----------------------------------------------------------------

static void dx12_begin_event(const char *label) {
    const char *name = label && label[0] ? label : "pass";
    ID3D12GraphicsCommandList_BeginEvent(_state.command_list, GPU_DX12_EVENT_ANSI,
                                         name, (UINT)(strlen(name) + 1));
}

static void dx12_pass_begin(const char *label,
                            u32 color0, u32 color1, u32 color2, u32 color3,
                            u32 depth, i32 layer, u32 load_flags, gpu_color clear, f32 depth_clear) {
    if (!_state.valid || _state.pass_open) return;
    if (!dx12_ensure_frame()) return;
    if (dx12_trace()) dx12_trace_line("nsdx12 pass %s colors %u %u %u %u depth %u layer %d\n", label, color0, color1, color2, color3, depth, layer);

    u32 colors[4] = {color0, color1, color2, color3};
    D3D12_CPU_DESCRIPTOR_HANDLE rtvs[4];
    u32 num_rtvs = 0;
    UINT w = 0, h = 0;
    for (u32 i = 0; i < 4; i++) {
        _state.pass_colors[i] = DXGI_FORMAT_UNKNOWN;
        _state.pass_color_ids[i] = 0;
        gpu_dx12_texture *t = dx12_tex_get(colors[i]);
        if (!t || !t->has_rtv_dsv || t->is_depth) continue;
        dx12_transition(t->resource, &t->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        u32 slice = layer < 0 ? 0 : ((u32)layer >= t->rtv_dsv_cap ? t->rtv_dsv_cap - 1 : (u32)layer);
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = dx12_cpu_handle(_state.tex_rtv_heap, _state.rtv_inc, t->rtv_dsv_base + slice);
        if (((load_flags >> (i * 2)) & GPU_PASS_LOAD_MASK) == LOAD_ACTION_CLEAR) {
            const float c[4] = {clear.r, clear.g, clear.b, clear.a};
            ID3D12GraphicsCommandList_ClearRenderTargetView(_state.command_list, rtv, c, 0, NULL);
        }
        rtvs[i] = rtv;
        _state.pass_colors[i] = t->rtv_dsv_format;
        _state.pass_color_ids[i] = colors[i];
        num_rtvs = i + 1;
        if (w == 0) { w = (UINT)t->width; h = (UINT)t->height; }
    }
    for (u32 i = 0; i < num_rtvs; i++) {
        if (_state.pass_colors[i] == DXGI_FORMAT_UNKNOWN) {
            // DX12 requires contiguous RTVs when holes exist; fill with first valid or skip
            rtvs[i] = rtvs[0];
        }
    }

    D3D12_CPU_DESCRIPTOR_HANDLE dsv = {0};
    ns_bool has_depth = false;
    _state.pass_depth = DXGI_FORMAT_UNKNOWN;
    _state.pass_depth_id = 0;
    gpu_dx12_texture *dt = dx12_tex_get(depth);
    if (dt && dt->has_rtv_dsv && dt->is_depth) {
        dx12_transition(dt->resource, &dt->state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        u32 slice = layer < 0 ? 0 : ((u32)layer >= dt->rtv_dsv_cap ? dt->rtv_dsv_cap - 1 : (u32)layer);
        dsv = dx12_cpu_handle(_state.tex_dsv_heap, _state.dsv_inc, dt->rtv_dsv_base + slice);
        if (((load_flags >> GPU_PASS_DEPTH_SHIFT) & GPU_PASS_LOAD_MASK) == LOAD_ACTION_CLEAR) {
            ID3D12GraphicsCommandList_ClearDepthStencilView(_state.command_list, dsv, D3D12_CLEAR_FLAG_DEPTH,
                                                           depth_clear, 0, 0, NULL);
        }
        _state.pass_depth = dt->rtv_dsv_format;
        _state.pass_depth_id = depth;
        has_depth = true;
        if (w == 0) { w = (UINT)dt->width; h = (UINT)dt->height; }
    }
    if (w == 0 || h == 0) return;

    dx12_begin_event(label);
    _state.srv_table_dirty = true;
    _state.pass_open = true;
    _state.pass_is_screen = false;
    _state.pass_num_rtvs = num_rtvs;
    _state.pass_has_stencil = false;
    _state.pass_depth_test = true;
    _state.pass_samples = 1;
    _state.pass_msaa_color_id = 0;
    _state.pass_msaa_resolve_id = 0;

    ID3D12GraphicsCommandList_OMSetRenderTargets(_state.command_list, num_rtvs, num_rtvs ? rtvs : NULL,
                                                 FALSE, has_depth ? &dsv : NULL);
    D3D12_VIEWPORT vp = {0.0f, 0.0f, (FLOAT)w, (FLOAT)h, 0.0f, 1.0f};
    D3D12_RECT sc = {0, 0, (LONG)w, (LONG)h};
    ID3D12GraphicsCommandList_RSSetViewports(_state.command_list, 1, &vp);
    ID3D12GraphicsCommandList_RSSetScissorRects(_state.command_list, 1, &sc);
}

static void dx12_pass_begin_msaa(const char *label,
                                 u32 color_msaa, u32 color_resolve, u32 depth_msaa,
                                 u32 load_flags, gpu_color clear, f32 depth_clear) {
    if (!_state.valid || _state.pass_open) return;
    gpu_dx12_texture *msaa = dx12_tex_get(color_msaa);
    gpu_dx12_texture *resolve = dx12_tex_get(color_resolve);
    if (!msaa || !resolve || !msaa->has_rtv_dsv || msaa->sample_count <= 1 || resolve->sample_count != 1) return;
    if (msaa->width != resolve->width || msaa->height != resolve->height ||
        msaa->rtv_dsv_format != resolve->rtv_dsv_format) return;
    gpu_dx12_texture *depth = depth_msaa ? dx12_tex_get(depth_msaa) : NULL;
    if (depth_msaa && (!depth || !depth->is_depth || depth->sample_count != msaa->sample_count)) return;

    if (!dx12_ensure_frame()) return;
    if (dx12_trace()) dx12_trace_line("nsdx12 msaa pass %s\n", label);

    dx12_transition(msaa->resource, &msaa->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = dx12_cpu_handle(_state.tex_rtv_heap, _state.rtv_inc, msaa->rtv_dsv_base);
    if (((load_flags >> GPU_PASS_COLOR0_SHIFT) & GPU_PASS_LOAD_MASK) != LOAD_ACTION_DONTCARE) {
        const float c[4] = {clear.r, clear.g, clear.b, clear.a};
        ID3D12GraphicsCommandList_ClearRenderTargetView(_state.command_list, rtv, c, 0, NULL);
    }

    D3D12_CPU_DESCRIPTOR_HANDLE dsv = {0};
    ns_bool has_depth = false;
    _state.pass_depth = DXGI_FORMAT_UNKNOWN;
    _state.pass_depth_id = 0;
    if (depth) {
        dx12_transition(depth->resource, &depth->state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        dsv = dx12_cpu_handle(_state.tex_dsv_heap, _state.dsv_inc, depth->rtv_dsv_base);
        if (((load_flags >> GPU_PASS_DEPTH_SHIFT) & GPU_PASS_LOAD_MASK) != LOAD_ACTION_DONTCARE) {
            ID3D12GraphicsCommandList_ClearDepthStencilView(_state.command_list, dsv, D3D12_CLEAR_FLAG_DEPTH,
                                                           depth_clear, 0, 0, NULL);
        }
        _state.pass_depth = depth->rtv_dsv_format;
        _state.pass_depth_id = depth_msaa;
        has_depth = true;
    }

    dx12_begin_event(label);
    _state.srv_table_dirty = true;
    _state.pass_open = true;
    _state.pass_is_screen = false;
    _state.pass_num_rtvs = 1;
    _state.pass_colors[0] = msaa->rtv_dsv_format;
    _state.pass_colors[1] = _state.pass_colors[2] = _state.pass_colors[3] = DXGI_FORMAT_UNKNOWN;
    _state.pass_color_ids[0] = color_msaa;
    _state.pass_color_ids[1] = _state.pass_color_ids[2] = _state.pass_color_ids[3] = 0;
    _state.pass_has_stencil = false;
    _state.pass_depth_test = true;
    _state.pass_samples = msaa->sample_count;
    _state.pass_msaa_color_id = color_msaa;
    _state.pass_msaa_resolve_id = color_resolve;

    ID3D12GraphicsCommandList_OMSetRenderTargets(_state.command_list, 1, &rtv, FALSE, has_depth ? &dsv : NULL);
    D3D12_VIEWPORT vp = {0.0f, 0.0f, (FLOAT)msaa->width, (FLOAT)msaa->height, 0.0f, 1.0f};
    D3D12_RECT sc = {0, 0, msaa->width, msaa->height};
    ID3D12GraphicsCommandList_RSSetViewports(_state.command_list, 1, &vp);
    ID3D12GraphicsCommandList_RSSetScissorRects(_state.command_list, 1, &sc);
}

static void dx12_screen_pass_begin(const char *label, gpu_color clear, ns_bool depth, f32 depth_clear) {
    if (!_state.valid || !_state.swapchain || _state.pass_open) return;
    if (!_state.swapchain_touched) {
        if (!dx12_ensure_swapchain_size()) return;
    }
    if (!dx12_ensure_frame()) return;
    if (!_state.swapchain_touched) {
        _state.primary.index = IDXGISwapChain3_GetCurrentBackBufferIndex(_state.swapchain);
        _state.swapchain_touched = true;
    }
    if (dx12_trace()) dx12_trace_line("nsdx12 screen pass %s\n", label);

    dx12_screen *screen = &_state.primary;
    if (_state.selected) {
        screen = &_state.selected->screen;
        if (!screen->depth) return;
        screen->index = IDXGISwapChain3_GetCurrentBackBufferIndex(_state.selected->chain);
        _state.selected->ready = true;
    }
    dx12_screen_transition(screen, D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = dx12_cpu_handle(screen->rtv_heap, _state.rtv_inc, screen->index);
    if (_state.screen_pass_count == 0) {
        const float color[4] = {clear.r, clear.g, clear.b, clear.a};
        ID3D12GraphicsCommandList_ClearRenderTargetView(_state.command_list, rtv, color, 0, NULL);
        _state.screen_depth_cleared = false;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE dsv = {0};
    ns_bool has_dsv = screen->depth != NULL;
    if (has_dsv) {
        dx12_transition(screen->depth, &screen->depth_state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        dsv = dx12_cpu_handle(screen->dsv_heap, _state.dsv_inc, 0);
        D3D12_CLEAR_FLAGS flags = 0;
        if (_state.screen_pass_count == 0) flags |= D3D12_CLEAR_FLAG_STENCIL;
        if (depth && !_state.screen_depth_cleared) {
            flags |= D3D12_CLEAR_FLAG_DEPTH;
            _state.screen_depth_cleared = true;
        }
        if (flags) {
            ID3D12GraphicsCommandList_ClearDepthStencilView(_state.command_list, dsv, flags, depth_clear, 0, 0, NULL);
        }
    }

    dx12_begin_event(label);
    _state.srv_table_dirty = true;
    _state.pass_open = true;
    _state.pass_is_screen = true;
    _state.screen_pass_count++;
    _state.pass_num_rtvs = 1;
    _state.pass_colors[0] = DXGI_FORMAT_B8G8R8A8_UNORM;
    _state.pass_colors[1] = _state.pass_colors[2] = _state.pass_colors[3] = DXGI_FORMAT_UNKNOWN;
    memset(_state.pass_color_ids, 0, sizeof(_state.pass_color_ids));
    _state.pass_depth = has_dsv ? DXGI_FORMAT_D24_UNORM_S8_UINT : DXGI_FORMAT_UNKNOWN;
    _state.pass_depth_id = 0;
    _state.pass_has_stencil = has_dsv;
    _state.pass_depth_test = depth;
    _state.pass_samples = 1;
    _state.pass_msaa_color_id = 0;
    _state.pass_msaa_resolve_id = 0;

    ID3D12GraphicsCommandList_OMSetRenderTargets(_state.command_list, 1, &rtv, FALSE, has_dsv ? &dsv : NULL);
    D3D12_VIEWPORT vp = {0.0f, 0.0f, (FLOAT)screen->width, (FLOAT)screen->height, 0.0f, 1.0f};
    D3D12_RECT sc = {0, 0, (LONG)screen->width, (LONG)screen->height};
    ID3D12GraphicsCommandList_RSSetViewports(_state.command_list, 1, &vp);
    ID3D12GraphicsCommandList_RSSetScissorRects(_state.command_list, 1, &sc);
}

static void dx12_pass_end(void) {
    if (!_state.pass_open) return;
    if (_state.pass_msaa_color_id && _state.pass_msaa_resolve_id) {
        gpu_dx12_texture *msaa = dx12_tex_get(_state.pass_msaa_color_id);
        gpu_dx12_texture *resolve = dx12_tex_get(_state.pass_msaa_resolve_id);
        if (msaa && resolve) {
            dx12_transition(msaa->resource, &msaa->state, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
            dx12_transition(resolve->resource, &resolve->state, D3D12_RESOURCE_STATE_RESOLVE_DEST);
            ID3D12GraphicsCommandList_ResolveSubresource(_state.command_list, resolve->resource, 0,
                                                         msaa->resource, 0, msaa->rtv_dsv_format);
        }
    }
    ID3D12GraphicsCommandList_EndEvent(_state.command_list);
    _state.srv_table_dirty = true;
    _state.pass_open = false;
    _state.pass_is_screen = false;
    _state.pass_msaa_color_id = 0;
    _state.pass_msaa_resolve_id = 0;
    memset(_state.pass_color_ids, 0, sizeof(_state.pass_color_ids));
    _state.pass_depth_id = 0;
}

void gpu_set_viewport(int x, int y, int width, int height) {
    if (!_state.valid || !_state.pass_open) return;
    D3D12_VIEWPORT viewport = {(FLOAT)x, (FLOAT)y, (FLOAT)width, (FLOAT)height, 0.0f, 1.0f};
    ID3D12GraphicsCommandList_RSSetViewports(_state.command_list, 1, &viewport);
}

void gpu_set_scissor(int x, int y, int width, int height) {
    if (!_state.valid || !_state.pass_open) return;
    D3D12_RECT rect = {x, y, x + width, y + height};
    ID3D12GraphicsCommandList_RSSetScissorRects(_state.command_list, 1, &rect);
}

// ---- binding, drawing, dispatch ---------------------------------------------

static void dx12_set_shader(u32 shader) { _state.current_shader = shader; }

static void dx12_set_state(const gpu_v2_state_desc *desc) {
    if (desc) _state.current_state = *desc;
}

static void dx12_set_stencil_ref(u32 ref) { _state.stencil_ref = ref; }

static void dx12_set_root(u32 slot, u64 offset, gpu_addr addr) {
    ns_unused(addr);
    gpu_dx12_memory *m = dx12_mem_get(slot);
    if (!m || (!m->upload_resource && !m->gpu_resource)) return;
    _state.root_slot = slot;
    _state.root_offset = offset;
    _state.root_valid = true;
}

static void dx12_set_storage(u32 binding, u32 slot, u64 offset, gpu_addr addr) {
    ns_unused(addr);
    if (binding < GPU_DX12_CORE_STORAGE_BINDING_BASE) return;
    u32 idx = binding - GPU_DX12_CORE_STORAGE_BINDING_BASE;
    if (idx >= GPU_DX12_STORAGE_SLOT_COUNT) return;
    if (!dx12_mem_get(slot)) return;
    _state.storage_slots[idx] = slot;
    _state.storage_offsets[idx] = offset;
    _state.storage_valid[idx] = true;
}

static void dx12_set_texture_table(const u32 *textures, u32 count) {
    u32 clamped = count < GPU_TEXTURE_TABLE_SIZE ? count : GPU_TEXTURE_TABLE_SIZE;
    if (_state.texture_table_count == clamped &&
        memcmp(_state.texture_table, textures, sizeof(_state.texture_table)) == 0) {
        return;
    }
    memcpy(_state.texture_table, textures, sizeof(_state.texture_table));
    _state.texture_table_count = clamped;
    _state.srv_table_dirty = true;
}

static gpu_dx12_shader *dx12_current_shader(void) {
    if (_state.current_shader == 0 || _state.current_shader >= GPU_DX12_MAX_SHADERS) return NULL;
    gpu_dx12_shader *s = &_state.shaders[_state.current_shader];
    return s->used ? s : NULL;
}

static void dx12_root_words(u32 *t0, u32 *t1, u32 *t2) {
    *t0 = *t1 = *t2 = 0;
    if (!_state.root_valid) return;
    gpu_dx12_memory *m = dx12_mem_get(_state.root_slot);
    if (!m || _state.root_offset + 12 > m->logical) return;
    f32 words[3];
    if (_state.root_offset == 0 && m->has_cached_root_words) {
        words[0] = m->cached_root_words[0];
        words[1] = m->cached_root_words[1];
        words[2] = m->cached_root_words[2];
    } else if (m->has_last_write_words && _state.root_offset == m->last_write_offset) {
        words[0] = m->last_write_words[0];
        words[1] = m->last_write_words[1];
        words[2] = m->last_write_words[2];
    } else if (m->mapped) {
        memcpy(words, m->mapped + _state.root_offset, sizeof(words));
    } else {
        return;
    }
    if (words[0] > 0.0f) *t0 = (u32)(words[0] + 0.5f);
    if (words[1] > 0.0f) *t1 = (u32)(words[1] + 0.5f);
    if (words[2] > 0.0f) *t2 = (u32)(words[2] + 0.5f);
}

static ns_bool dx12_tex_is_pass_attachment(u32 tex_id) {
    if (!tex_id || !_state.pass_open) return false;
    for (u32 i = 0; i < 4; i++) {
        if (_state.pass_color_ids[i] == tex_id) return true;
    }
    return _state.pass_depth_id == tex_id;
}

static D3D12_GPU_VIRTUAL_ADDRESS dx12_root_cbv_address(void) {
    if (!_state.root_valid) return ID3D12Resource_GetGPUVirtualAddress(_state.dummy_cbv);
    gpu_dx12_memory *m = dx12_mem_get(_state.root_slot);
    if (!m) return ID3D12Resource_GetGPUVirtualAddress(_state.dummy_cbv);
    if (m->gpu_resource && (m->gpu_written || !m->upload_resource)) {
        dx12_mem_sync_to_gpu(m);
        if ((_state.root_offset & 255ull) == 0) {
            dx12_transition(m->gpu_resource, &m->gpu_state, D3D12_RESOURCE_STATE_GENERIC_READ);
            return ID3D12Resource_GetGPUVirtualAddress(m->gpu_resource) + _state.root_offset;
        }
    }
    if (!m->upload_resource) return ID3D12Resource_GetGPUVirtualAddress(_state.dummy_cbv);
    if ((_state.root_offset & 255ull) == 0) {
        return ID3D12Resource_GetGPUVirtualAddress(m->upload_resource) + _state.root_offset;
    }
    // Fall back to a 256-aligned per-frame scratch slice if an offset is unaligned.
    u32 copy_bytes = GPU_DX12_ROOT_BLOCK_SIZE;
    if (_state.root_offset + copy_bytes > m->size) {
        copy_bytes = _state.root_offset < m->size ? (u32)(m->size - _state.root_offset) : 0;
    }
    if (copy_bytes == 0 || !m->mapped) return ID3D12Resource_GetGPUVirtualAddress(_state.dummy_cbv);
    if (_state.cbv_scratch_cursor + GPU_DX12_ROOT_BLOCK_SIZE > GPU_DX12_CBV_SCRATCH_PER_FRAME) {
        if (_state.pass_open) return ID3D12Resource_GetGPUVirtualAddress(_state.dummy_cbv);
        if (!dx12_flush_and_wait() || !dx12_ensure_frame()) return 0;
    }
    u64 slot_off = (u64)_state.frame_slot * GPU_DX12_CBV_SCRATCH_PER_FRAME + (u64)_state.cbv_scratch_cursor;
    _state.cbv_scratch_cursor += GPU_DX12_ROOT_BLOCK_SIZE;
    memset(_state.cbv_scratch_mapped + slot_off, 0, GPU_DX12_ROOT_BLOCK_SIZE);
    memcpy(_state.cbv_scratch_mapped + slot_off, m->mapped + _state.root_offset, copy_bytes);
    return _state.cbv_scratch_va + slot_off;
}

static D3D12_GPU_VIRTUAL_ADDRESS dx12_ro_storage0_address(ns_bool compute) {
    ns_unused(compute);
    if (!_state.storage_valid[0]) return ID3D12Resource_GetGPUVirtualAddress(_state.dummy_cbv);
    gpu_dx12_memory *m = dx12_mem_get(_state.storage_slots[0]);
    u64 off = _state.storage_offsets[0];
    if (!m || off >= m->size) return ID3D12Resource_GetGPUVirtualAddress(_state.dummy_cbv);
    if (m->upload_resource && !m->gpu_written && (m->flags & (GPU_MEM_FRAMES | GPU_MEM_INTERNAL_RING))) {
        return ID3D12Resource_GetGPUVirtualAddress(m->upload_resource) + off;
    }
    if (!dx12_mem_ensure_gpu_resource(m)) return ID3D12Resource_GetGPUVirtualAddress(_state.dummy_cbv);
    dx12_mem_sync_to_gpu(m);
    dx12_transition(m->gpu_resource, &m->gpu_state, D3D12_RESOURCE_STATE_GENERIC_READ);
    return ID3D12Resource_GetGPUVirtualAddress(m->gpu_resource) + off;
}

static ns_bool dx12_bind_resources(gpu_dx12_shader *shader, ns_bool compute) {
    // A heap change invalidates all cached GPU handles, including the dummies.
    if (!dx12_reserve_descriptors(GPU_DX12_SRV_TABLE_COUNT + GPU_DX12_UAV_TABLE_COUNT)) return false;
    const u32 root_tex_usage = GPU_DX12_USE_SHADOW | GPU_DX12_USE_READ_TEXTURE |
                               GPU_DX12_USE_TEXTURE_MAP | GPU_DX12_USE_MASK_MAP |
                               GPU_DX12_USE_WRITE_TEXTURE | GPU_DX12_USE_SECONDARY_WRITE_TEXTURE;
    u32 t0_id = 0, t1_id = 0, t2_id = 0;
    if (shader->usage & root_tex_usage) {
        dx12_root_words(&t0_id, &t1_id, &t2_id);
    }
    u32 shadow_id = ((shader->usage & GPU_DX12_USE_TEXTURE_MAP) || t2_id > 0) ? t2_id : t0_id;

    // Transition textures & sync storage buffers before writing descriptors.
    D3D12_RESOURCE_STATES srv_state =
        compute ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
                : (D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    const u32 srv_usage = shader->usage & (GPU_DX12_USE_SHADOW | GPU_DX12_USE_SHADOW_ARRAY |
                                           GPU_DX12_USE_TEXTURE_MAP | GPU_DX12_USE_TEXTURE_MAP_ARRAY |
                                           GPU_DX12_USE_MASK_MAP | GPU_DX12_USE_READ_TEXTURE |
                                           GPU_DX12_USE_TEXTURE_TABLE);
    const ns_bool srv_fast_hit = !compute &&
                                 srv_usage == GPU_DX12_USE_TEXTURE_TABLE &&
                                 !_state.srv_table_dirty &&
                                 _state.srv_cache_last_usage == srv_usage &&
                                 _state.srv_cache_last_gen == _state.tex_generation &&
                                 _state.srv_cache_last_gpu.ptr != 0;

    if (!srv_fast_hit) {
        if (shader->usage & GPU_DX12_USE_SHADOW) {
            gpu_dx12_texture *t = dx12_tex_get(shadow_id);
            if (t && !dx12_tex_is_pass_attachment(shadow_id)) dx12_transition(t->resource, &t->state, srv_state);
        } else if (shader->usage & GPU_DX12_USE_READ_TEXTURE) {
            gpu_dx12_texture *t = dx12_tex_get(t0_id);
            if (t && !dx12_tex_is_pass_attachment(t0_id)) dx12_transition(t->resource, &t->state, srv_state);
        }
        if (shader->usage & GPU_DX12_USE_TEXTURE_MAP) {
            gpu_dx12_texture *t = dx12_tex_get(t0_id);
            if (t && !dx12_tex_is_pass_attachment(t0_id)) dx12_transition(t->resource, &t->state, srv_state);
        }
        if (shader->usage & GPU_DX12_USE_MASK_MAP) {
            gpu_dx12_texture *t = dx12_tex_get(t1_id);
            if (t && !dx12_tex_is_pass_attachment(t1_id)) dx12_transition(t->resource, &t->state, srv_state);
        }
        if (shader->usage & GPU_DX12_USE_TEXTURE_TABLE) {
            for (u32 i = 0; i < GPU_TEXTURE_TABLE_SIZE; i++) {
                u32 tid = _state.texture_table[i];
                gpu_dx12_texture *t = dx12_tex_get(tid);
                if (t && !dx12_tex_is_pass_attachment(tid)) dx12_transition(t->resource, &t->state, srv_state);
            }
        }
    }
    if (shader->usage & GPU_DX12_USE_WRITE_TEXTURE) {
        gpu_dx12_texture *t = dx12_tex_get(t1_id);
        if (t && t->has_uav) dx12_transition(t->resource, &t->state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    if (shader->usage & GPU_DX12_USE_SECONDARY_WRITE_TEXTURE) {
        gpu_dx12_texture *t = dx12_tex_get(t2_id);
        if (t && t->has_uav) dx12_transition(t->resource, &t->state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    for (u32 i = 0; i < shader->storage_count && i < GPU_DX12_STORAGE_SLOT_COUNT; i++) {
        if (!(shader->uav_storage_mask & (1u << i))) continue;
        if (!_state.storage_valid[i]) continue;
        gpu_dx12_memory *m = dx12_mem_get(_state.storage_slots[i]);
        if (!m) continue;
        if (!dx12_mem_ensure_gpu_resource(m)) return false;
        dx12_mem_sync_to_gpu(m);
        dx12_transition(m->gpu_resource, &m->gpu_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        m->read.size = 0;
        if (compute) m->gpu_written = true;
    }

    D3D12_GPU_VIRTUAL_ADDRESS dummy_cbv_va = ID3D12Resource_GetGPUVirtualAddress(_state.dummy_cbv);
    D3D12_GPU_VIRTUAL_ADDRESS ro_va = (shader->usage & GPU_DX12_USE_RO_STORAGE_0)
        ? dx12_ro_storage0_address(compute)
        : dummy_cbv_va;
    if (!_state.valid) return false;

    const ns_bool uses_uav = shader->uav_storage_mask != 0 ||
                             (shader->usage & (GPU_DX12_USE_WRITE_TEXTURE | GPU_DX12_USE_SECONDARY_WRITE_TEXTURE)) != 0;

    u32 eff_shadow = (srv_usage & GPU_DX12_USE_SHADOW) ? shadow_id : 0;
    u32 eff_read = (!(srv_usage & GPU_DX12_USE_SHADOW) && (srv_usage & GPU_DX12_USE_READ_TEXTURE)) ? t0_id : 0;
    u32 eff_tex = (srv_usage & GPU_DX12_USE_TEXTURE_MAP) ? t0_id : 0;
    u32 eff_mask = (srv_usage & GPU_DX12_USE_MASK_MAP) ? t1_id : 0;

    ns_bool srv_hit = false;
    D3D12_GPU_DESCRIPTOR_HANDLE gpu_srv = _state.static_dummy_srv_gpu;
    D3D12_GPU_DESCRIPTOR_HANDLE gpu_uav = _state.static_dummy_uav_gpu;
    if (srv_fast_hit) {
        gpu_srv = _state.srv_cache_last_gpu;
        srv_hit = true;
        _state.perf_frame.srv_cache_hits++;
    } else if (srv_usage != 0) {
        for (u32 i = 0; i < GPU_DX12_SRV_CACHE_SIZE; i++) {
            dx12_srv_cache_entry *e = &_state.srv_cache[i];
            if (!e->valid || e->tex_gen != _state.tex_generation || e->srv_usage != srv_usage ||
                e->shadow_id != eff_shadow || e->read_id != eff_read ||
                e->tex_id != eff_tex || e->mask_id != eff_mask) {
                continue;
            }
            if ((srv_usage & GPU_DX12_USE_TEXTURE_TABLE) &&
                memcmp(e->table, _state.texture_table, sizeof(e->table)) != 0) {
                continue;
            }
            gpu_srv = e->gpu_handle;
            srv_hit = true;
            _state.perf_frame.srv_cache_hits++;
            break;
        }
        if (!srv_hit) _state.perf_frame.srv_cache_misses++;
    } else {
        srv_hit = true;
    }

    u32 need_srv = srv_hit ? 0u : GPU_DX12_SRV_TABLE_COUNT;
    u32 need_uav = uses_uav ? GPU_DX12_UAV_TABLE_COUNT : 0u;
    u32 descriptors_needed = need_srv + need_uav;
    if (descriptors_needed > 0 &&
        _state.shader_heap_cursor + descriptors_needed > _state.shader_heap_per_frame) {
        if (_state.pass_open) return false;
        if (!dx12_flush_and_wait() || !dx12_ensure_frame()) return false;
        if (srv_usage != 0) {
            srv_hit = false;
            need_srv = GPU_DX12_SRV_TABLE_COUNT;
            descriptors_needed = need_srv + need_uav;
        }
    }

    u32 base = GPU_DX12_STATIC_DESC_COUNT + _state.frame_slot * _state.shader_heap_per_frame + _state.shader_heap_cursor;
    _state.shader_heap_cursor += descriptors_needed;

    if (!srv_hit) {
        u32 srv_base = base;
        base += GPU_DX12_SRV_TABLE_COUNT;
        // Populate SRVs t0..t18 with a single batch dummy copy, then patch active slots.
        ID3D12Device_CopyDescriptorsSimple(_state.device, GPU_DX12_SRV_TABLE_COUNT,
                                           dx12_cpu_handle(_state.shader_srv_heap, _state.srv_inc, srv_base),
                                           _state.dummy_srv_table_base, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        if (srv_usage & GPU_DX12_USE_SHADOW) {
            gpu_dx12_texture *t = dx12_tex_get(shadow_id);
            D3D12_CPU_DESCRIPTOR_HANDLE src = (srv_usage & GPU_DX12_USE_SHADOW_ARRAY)
                ? ((t && t->sample_count == 1) ? t->srv_array_cpu : _state.dummy_depth_array_srv)
                : ((t && t->sample_count == 1 && t->kind != TEXTURE_ARRAY) ? t->srv_cpu : _state.dummy_depth_srv);
            ID3D12Device_CopyDescriptorsSimple(_state.device, 1,
                                               dx12_cpu_handle(_state.shader_srv_heap, _state.srv_inc, srv_base + 0),
                                               src, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        } else if (srv_usage & GPU_DX12_USE_READ_TEXTURE) {
            gpu_dx12_texture *t = dx12_tex_get(t0_id);
            if (t && t->sample_count == 1) {
                ID3D12Device_CopyDescriptorsSimple(_state.device, 1,
                                                   dx12_cpu_handle(_state.shader_srv_heap, _state.srv_inc, srv_base + 0),
                                                   t->srv_cpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            }
        }
        if (srv_usage & GPU_DX12_USE_TEXTURE_MAP) {
            gpu_dx12_texture *t = dx12_tex_get(t0_id);
            D3D12_CPU_DESCRIPTOR_HANDLE src = (srv_usage & GPU_DX12_USE_TEXTURE_MAP_ARRAY)
                ? ((t && t->sample_count == 1) ? t->srv_array_cpu : _state.dummy_tex_array_srv)
                : ((t && t->sample_count == 1 && t->kind != TEXTURE_ARRAY) ? t->srv_cpu : _state.dummy_tex_srv);
            ID3D12Device_CopyDescriptorsSimple(_state.device, 1,
                                               dx12_cpu_handle(_state.shader_srv_heap, _state.srv_inc, srv_base + 1),
                                               src, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
        if (srv_usage & GPU_DX12_USE_MASK_MAP) {
            gpu_dx12_texture *t = dx12_tex_get(t1_id);
            if (t && t->sample_count == 1) {
                ID3D12Device_CopyDescriptorsSimple(_state.device, 1,
                                                   dx12_cpu_handle(_state.shader_srv_heap, _state.srv_inc, srv_base + 2),
                                                   t->srv_cpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            }
        }
        if (srv_usage & GPU_DX12_USE_TEXTURE_TABLE) {
            D3D12_CPU_DESCRIPTOR_HANDLE fallback = _state.dummy_tex_srv;
            for (u32 i = 0; i < GPU_TEXTURE_TABLE_SIZE; i++) {
                gpu_dx12_texture *t = dx12_tex_get(_state.texture_table[i]);
                if (t && t->sample_count == 1) { fallback = t->srv_cpu; break; }
            }
            for (u32 i = 0; i < GPU_TEXTURE_TABLE_SIZE; i++) {
                gpu_dx12_texture *t = dx12_tex_get(_state.texture_table[i]);
                D3D12_CPU_DESCRIPTOR_HANDLE src = (t && t->sample_count == 1) ? t->srv_cpu : fallback;
                ID3D12Device_CopyDescriptorsSimple(_state.device, 1,
                                                   dx12_cpu_handle(_state.shader_srv_heap, _state.srv_inc, srv_base + 3 + i),
                                                   src, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            }
        }

        gpu_srv = dx12_gpu_handle(_state.shader_srv_heap, _state.srv_inc, srv_base);
        dx12_srv_cache_entry *e = &_state.srv_cache[_state.srv_cache_next];
        _state.srv_cache_next = (_state.srv_cache_next + 1u) % GPU_DX12_SRV_CACHE_SIZE;
        e->valid = true;
        e->srv_usage = srv_usage;
        e->shadow_id = eff_shadow;
        e->read_id = eff_read;
        e->tex_id = eff_tex;
        e->mask_id = eff_mask;
        e->tex_gen = _state.tex_generation;
        if (srv_usage & GPU_DX12_USE_TEXTURE_TABLE) {
            memcpy(e->table, _state.texture_table, sizeof(e->table));
        } else {
            memset(e->table, 0, sizeof(e->table));
        }
        e->gpu_handle = gpu_srv;
    }
    if (!compute && srv_usage == GPU_DX12_USE_TEXTURE_TABLE) {
        _state.srv_cache_last_gpu = gpu_srv;
        _state.srv_cache_last_usage = srv_usage;
        _state.srv_cache_last_gen = _state.tex_generation;
        _state.srv_table_dirty = false;
    }

    if (uses_uav) {
        u32 uav_base = base;
        // Populate UAVs u0..u18 with a single batch dummy copy, then patch active slots.
        ID3D12Device_CopyDescriptorsSimple(_state.device, GPU_DX12_UAV_TABLE_COUNT,
                                           dx12_cpu_handle(_state.shader_srv_heap, _state.srv_inc, uav_base),
                                           _state.dummy_uav_table_base, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        if (shader->usage & GPU_DX12_USE_WRITE_TEXTURE) {
            gpu_dx12_texture *t = dx12_tex_get(t1_id);
            D3D12_CPU_DESCRIPTOR_HANDLE src = (t && t->has_uav) ? t->uav_cpu : _state.dummy_tex_uav;
            ID3D12Device_CopyDescriptorsSimple(_state.device, 1,
                                               dx12_cpu_handle(_state.shader_srv_heap, _state.srv_inc, uav_base + 1),
                                               src, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
        if (shader->usage & GPU_DX12_USE_SECONDARY_WRITE_TEXTURE) {
            gpu_dx12_texture *t = dx12_tex_get(t2_id);
            D3D12_CPU_DESCRIPTOR_HANDLE src = (t && t->has_uav) ? t->uav_cpu : _state.dummy_tex_uav;
            ID3D12Device_CopyDescriptorsSimple(_state.device, 1,
                                               dx12_cpu_handle(_state.shader_srv_heap, _state.srv_inc, uav_base + 15),
                                               src, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
        for (u32 slot_idx = 0; slot_idx < shader->storage_count && slot_idx < GPU_DX12_STORAGE_SLOT_COUNT; slot_idx++) {
            if (!(shader->uav_storage_mask & (1u << slot_idx))) continue;
            if (!_state.storage_valid[slot_idx]) continue;
            gpu_dx12_memory *m = dx12_mem_get(_state.storage_slots[slot_idx]);
            u64 off = _state.storage_offsets[slot_idx];
            if (m && m->gpu_resource && off < m->size) {
                u64 rem = m->size - off;
                D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {0};
                uav.Format = DXGI_FORMAT_R32_TYPELESS;
                uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                uav.Buffer.FirstElement = off / 4ull;
                uav.Buffer.NumElements = (UINT)(rem / 4ull);
                uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                D3D12_CPU_DESCRIPTOR_HANDLE dst = dx12_cpu_handle(_state.shader_srv_heap, _state.srv_inc,
                                                                  uav_base + GPU_DX12_CORE_STORAGE_BINDING_BASE + slot_idx);
                ID3D12Device_CreateUnorderedAccessView(_state.device, m->gpu_resource, NULL, &uav, dst);
            }
        }
        gpu_uav = dx12_gpu_handle(_state.shader_srv_heap, _state.srv_inc, uav_base);
    }

    D3D12_GPU_VIRTUAL_ADDRESS root_va = dx12_root_cbv_address();
    if (!_state.valid) return false;

    if (compute) {
        if (!_state.cl_cmp_root_sig) {
            ID3D12GraphicsCommandList_SetComputeRootSignature(_state.command_list, _state.root_sig);
            _state.cl_cmp_root_sig = true;
        }
        D3D12_GPU_VIRTUAL_ADDRESS cbv0 = shader->program ? ID3D12Resource_GetGPUVirtualAddress(shader->program) : root_va;
        ID3D12GraphicsCommandList_SetComputeRootConstantBufferView(_state.command_list, 0, cbv0);
        ID3D12GraphicsCommandList_SetComputeRootConstantBufferView(_state.command_list, 1, root_va);
        ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(_state.command_list, 2, gpu_srv);
        ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(_state.command_list, 3, gpu_uav);
        ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(_state.command_list, 4, ro_va);
    } else {
        if (!_state.cl_gfx_root_sig) {
            ID3D12GraphicsCommandList_SetGraphicsRootSignature(_state.command_list, _state.root_sig);
            _state.cl_gfx_root_sig = true;
            _state.cl_gfx_cbv0 = 0;
            _state.cl_gfx_cbv1 = 0;
            _state.cl_gfx_srv4 = 0;
            _state.cl_gfx_srv_table.ptr = 0;
            _state.cl_gfx_uav_table.ptr = 0;
        }
        D3D12_GPU_VIRTUAL_ADDRESS cbv0_va = (shader->usage & GPU_DX12_USE_SCENE) ? root_va : dummy_cbv_va;
        if (cbv0_va != _state.cl_gfx_cbv0) {
            ID3D12GraphicsCommandList_SetGraphicsRootConstantBufferView(_state.command_list, 0, cbv0_va);
            _state.cl_gfx_cbv0 = cbv0_va;
        }
        if (root_va != _state.cl_gfx_cbv1) {
            ID3D12GraphicsCommandList_SetGraphicsRootConstantBufferView(_state.command_list, 1, root_va);
            _state.cl_gfx_cbv1 = root_va;
        }
        if (gpu_srv.ptr != _state.cl_gfx_srv_table.ptr) {
            ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(_state.command_list, 2, gpu_srv);
            _state.cl_gfx_srv_table = gpu_srv;
        }
        if (gpu_uav.ptr != _state.cl_gfx_uav_table.ptr) {
            ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(_state.command_list, 3, gpu_uav);
            _state.cl_gfx_uav_table = gpu_uav;
        }
        if (ro_va != _state.cl_gfx_srv4) {
            ID3D12GraphicsCommandList_SetGraphicsRootShaderResourceView(_state.command_list, 4, ro_va);
            _state.cl_gfx_srv4 = ro_va;
        }
    }
    return true;
}

static ns_bool dx12_prepare_draw(void) {
    if (!_state.valid || !_state.pass_open) return false;
    gpu_dx12_shader *s = dx12_current_shader();
    if (!s || !s->vs.data || !s->fs.data) return false;
    gpu_dx12_pso_entry key = {
        .state = _state.current_state,
        .num_rtvs = _state.pass_num_rtvs,
        .depth = _state.pass_depth,
        .has_stencil = _state.pass_has_stencil,
        .sample_count = _state.pass_samples > 1 ? _state.pass_samples : 1,
        .depth_test = _state.pass_depth_test,
    };
    memcpy(key.colors, _state.pass_colors, sizeof(key.colors));
    ID3D12PipelineState *pso = dx12_graphics_pso(s, &key);
    if (!pso) return false;
    if (!dx12_bind_resources(s, false)) return false;
    if (pso != _state.cl_pso) {
        ID3D12GraphicsCommandList_SetPipelineState(_state.command_list, pso);
        _state.cl_pso = pso;
    }
    D3D12_PRIMITIVE_TOPOLOGY topo = dx12_topology((gpu_primitive_type)_state.current_state.primitive_type);
    if (topo != _state.cl_topology) {
        ID3D12GraphicsCommandList_IASetPrimitiveTopology(_state.command_list, topo);
        _state.cl_topology = topo;
    }
    if (!_state.cl_stencil_valid || _state.stencil_ref != _state.cl_stencil_ref) {
        ID3D12GraphicsCommandList_OMSetStencilRef(_state.command_list, _state.stencil_ref);
        _state.cl_stencil_ref = _state.stencil_ref;
        _state.cl_stencil_valid = true;
    }
    return true;
}

static void dx12_draw(i32 vertex_base, i32 vertex_count, i32 instance_count) {
    if (!dx12_prepare_draw()) return;
    ID3D12GraphicsCommandList_DrawInstanced(_state.command_list, (UINT)vertex_count, (UINT)instance_count,
                                            (UINT)vertex_base, 0);
    _state.perf_frame.draw_calls++;
    _state.perf_frame.vertices += (u64)vertex_count * (u64)instance_count;
}

static ns_bool dx12_bind_index_buffer(u32 index_slot, u64 index_offset, i32 index_type) {
    gpu_dx12_memory *m = dx12_mem_get(index_slot);
    if (!m) return false;
    ID3D12Resource *ib = NULL;
    if (m->upload_resource && !m->gpu_written) {
        ib = m->upload_resource;
    } else {
        if (!dx12_mem_ensure_gpu_resource(m)) return false;
        dx12_mem_sync_to_gpu(m);
        dx12_transition(m->gpu_resource, &m->gpu_state, D3D12_RESOURCE_STATE_INDEX_BUFFER);
        ib = m->gpu_resource;
    }
    D3D12_INDEX_BUFFER_VIEW view = {0};
    view.BufferLocation = ID3D12Resource_GetGPUVirtualAddress(ib) + index_offset;
    view.SizeInBytes = (UINT)(m->size - index_offset);
    view.Format = index_type == INDEX_UINT32 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT;
    ID3D12GraphicsCommandList_IASetIndexBuffer(_state.command_list, &view);
    return true;
}

static void dx12_draw_indexed(u32 index_slot, u64 index_offset, i32 index_type,
                              i32 index_count, i32 instance_count, i32 base_vertex) {
    if (!dx12_prepare_draw() || !dx12_bind_index_buffer(index_slot, index_offset, index_type)) return;
    ID3D12GraphicsCommandList_DrawIndexedInstanced(_state.command_list, (UINT)index_count, (UINT)instance_count,
                                                   0, base_vertex, 0);
    _state.perf_frame.draw_calls++;
    _state.perf_frame.vertices += (u64)index_count * (u64)instance_count;
}

static void dx12_execute_indirect(u32 args_slot, u64 args_offset, i32 draw_count, i32 stride,
                                  ID3D12CommandSignature *signature, u64 record_size) {
    gpu_dx12_memory *m = dx12_mem_get(args_slot);
    if (!m || draw_count <= 0) return;
    if (!dx12_mem_ensure_gpu_resource(m)) return;
    dx12_mem_sync_to_gpu(m);
    dx12_transition(m->gpu_resource, &m->gpu_state, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    u64 step = stride > 0 ? (u64)stride : record_size;
    if (step == record_size) {
        ID3D12GraphicsCommandList_ExecuteIndirect(_state.command_list, signature,
                                                  (UINT)draw_count, m->gpu_resource, args_offset, NULL, 0);
    } else {
        for (i32 i = 0; i < draw_count; i++) {
            ID3D12GraphicsCommandList_ExecuteIndirect(_state.command_list, signature,
                                                      1, m->gpu_resource, args_offset + (u64)i * step, NULL, 0);
        }
    }
    _state.perf_frame.draw_calls += (u64)draw_count;
}

static void dx12_draw_indirect(u32 args_slot, u64 args_offset, i32 draw_count, i32 stride) {
    if (!dx12_prepare_draw()) return;
    dx12_execute_indirect(args_slot, args_offset, draw_count, stride,
                          _state.draw_indirect_sig, sizeof(D3D12_DRAW_ARGUMENTS));
}

static void dx12_draw_indexed_indirect(u32 index_slot, u64 index_offset, i32 index_type,
                                       u32 args_slot, u64 args_offset, i32 draw_count, i32 stride) {
    if (!dx12_prepare_draw() || !dx12_bind_index_buffer(index_slot, index_offset, index_type)) return;
    dx12_execute_indirect(args_slot, args_offset, draw_count, stride,
                          _state.draw_indexed_indirect_sig, sizeof(D3D12_DRAW_INDEXED_ARGUMENTS));
}

// Read back these queries at the existing frame fence. The label is only
// valid during dispatch, so retain a bounded copy until that fence signals.
static UINT dx12_begin_dispatch_time(const char *label) {
    if (!_state.time_dispatches || !_state.ts_frame_active) return 0;
    gpu_dx12_frame *f = &_state.frames[_state.frame_slot];
    if (f->timed_dispatches >= DX12_TIMED_DISPATCHES) return 0;
    u32 i = f->timed_dispatches++;
    snprintf(f->dispatch_labels[i], sizeof(f->dispatch_labels[i]), "%s", label);
    UINT q = _state.frame_slot * DX12_FRAME_QUERIES + 2 + 2 * i;
    ID3D12GraphicsCommandList_EndQuery(_state.command_list, _state.ts_heap, D3D12_QUERY_TYPE_TIMESTAMP, q);
    return q + 1;
}

static void dx12_end_dispatch_time(UINT q) {
    if (q) ID3D12GraphicsCommandList_EndQuery(_state.command_list, _state.ts_heap, D3D12_QUERY_TYPE_TIMESTAMP, q);
}

static void dx12_dispatch(const char *label, i32 x, i32 y, i32 z) {
    if (!_state.valid || x <= 0 || y <= 0 || z <= 0) return;
    gpu_dx12_shader *s = dx12_current_shader();
    if (!s || !s->compute_pso) return;
    if (_state.pass_open) dx12_pass_end();
    if (!dx12_ensure_frame()) return;
    if (dx12_trace()) dx12_trace_line("nsdx12 dispatch %s %dx%dx%d shader %u\n", label, x, y, z, _state.current_shader);
    if (!dx12_bind_resources(s, true)) return;
    dx12_begin_event(label);
    ID3D12GraphicsCommandList_SetPipelineState(_state.command_list, s->compute_pso);
    _state.cl_pso = NULL;
    UINT gx = ((UINT)x + s->tg_x - 1u) / s->tg_x;
    UINT gy = ((UINT)y + s->tg_y - 1u) / s->tg_y;
    UINT gz = ((UINT)z + s->tg_z - 1u) / s->tg_z;
    UINT end_query = dx12_begin_dispatch_time(label);
    ID3D12GraphicsCommandList_Dispatch(_state.command_list, gx, gy, gz);
    dx12_end_dispatch_time(end_query);
    dx12_uav_barrier(NULL);
    ID3D12GraphicsCommandList_EndEvent(_state.command_list);
}

static void dx12_dispatch_indirect(const char *label, u32 args_slot, u64 args_offset) {
    gpu_dx12_memory *m = dx12_mem_get(args_slot);
    gpu_dx12_shader *s = dx12_current_shader();
    if (!_state.valid || !m || !s || !s->compute_pso) return;
    if (_state.pass_open) dx12_pass_end();
    if (!dx12_ensure_frame()) return;
    if (!dx12_mem_ensure_gpu_resource(m)) return;
    dx12_mem_sync_to_gpu(m);
    dx12_transition(m->gpu_resource, &m->gpu_state, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
    if (!dx12_bind_resources(s, true)) return;
    dx12_begin_event(label);
    ID3D12GraphicsCommandList_SetPipelineState(_state.command_list, s->compute_pso);
    _state.cl_pso = NULL;
    UINT end_query = dx12_begin_dispatch_time(label);
    ID3D12GraphicsCommandList_ExecuteIndirect(_state.command_list, _state.dispatch_indirect_sig,
                                              1, m->gpu_resource, args_offset, NULL, 0);
    dx12_end_dispatch_time(end_query);
    dx12_uav_barrier(NULL);
    ID3D12GraphicsCommandList_EndEvent(_state.command_list);
}

void gpu_commit(void) {
    gpu_v2_flush_uploads();
    if (!_state.valid) goto end_frame;
    if (_state.pass_open) dx12_pass_end();
    if (_state.commands_open) {
        if (_state.swapchain_touched) {
            if (!_state.native_outputs && !_state.separate_outputs) dx12_copy_mirrors(NULL);
            for (dx12_mirror *out = _state.mirrors; out; out = out->next) {
                if (out->ready) dx12_screen_transition(&out->screen, D3D12_RESOURCE_STATE_PRESENT);
            }
            dx12_screen_transition(&_state.primary, D3D12_RESOURCE_STATE_PRESENT);
        }
        LARGE_INTEGER s0 = _state.perf_enabled ? dx12_qpc_now() : (LARGE_INTEGER){0};
        if (!dx12_submit()) goto end_frame;
        if (_state.perf_enabled) {
            _state.perf_frame.submit_ms += dx12_qpc_ms(s0, dx12_qpc_now());
        }
        // Signal before Present so frame fences track GPU execution, not VSync wait.
        if (_state.swapchain_touched) {
            LARGE_INTEGER p0 = _state.perf_enabled ? dx12_qpc_now() : (LARGE_INTEGER){0};
            UINT sync = _state.vsync ? (UINT)GPU_PRESENT_SYNC_INTERVAL : 0u;
            UINT flags = (sync == 0u && _state.allow_tearing) ? DXGI_PRESENT_ALLOW_TEARING : 0u;
            // Only the driver waits for VSync. A slower mirror can skip a frame.
            for (dx12_mirror *out = _state.mirrors; out; out = out->next) {
                if (out->ready) IDXGISwapChain3_Present(out->chain, 0, DXGI_PRESENT_DO_NOT_WAIT);
                out->ready = false;
            }
            HRESULT hr = IDXGISwapChain3_Present(_state.swapchain, sync, flags);
            if (!dx12_check(hr, "Present", NULL, true)) goto end_frame;
            if (_state.perf_enabled) {
                _state.perf_frame.present_ms += dx12_qpc_ms(p0, dx12_qpc_now());
            }
        }
        _state.swapchain_touched = false;
        _state.separate_outputs = false;
        _state.screen_pass_count = 0;
        _state.copy_dst_count = 0;
        _state.srv_table_dirty = true;
        _state.srv_cache_last_gpu.ptr = 0;
        dx12_reset_cl_cache();
        dx12_perf_log_frame();
    }
    // Keep _state.frame_slot and _v2.ring_section strictly in lockstep.
    _state.frame_slot = (_state.frame_slot + 1) % GPU_SWAP_BUFFER_COUNT;
end_frame:
    _state.frame_committed = true;
    gpu_v2_frame_end();
}

void gpu_wait_idle(void) {
    gpu_commit();
    if (!_state.valid) return;
    // Headless work ends at the fence signalled by commit. A swap chain
    // can enqueue a Present after that fence and needs another signal.
    if (_state.swapchain) dx12_wait_for_gpu();
    else dx12_wait_for_submitted();
}

void gpu_set_hud(ns_bool enabled) { ns_unused(enabled); }

// The host's end of a frame (view.win.c, after on_frame), matching
// gpu_mtl_end_frame and gpu_vk_end_frame: work the frame encoded without a
// gpu_commit of its own - ui_flush does not commit - is submitted and
// presented here, once, and the frame ring advances once either way.
static void gpu_dx12_end_frame(void) {
    if (!_state.valid) {
        if (!_state.frame_committed) {
            gpu_v2_flush_uploads();
            gpu_v2_frame_end();
        }
        _state.frame_committed = false;
        return;
    }
    if (_state.pass_open || _state.commands_open) {
        gpu_commit();
    } else if (!_state.frame_committed) {
        gpu_v2_flush_uploads();
        if (_state.pass_open || _state.commands_open) {
            gpu_commit();
        }
        // Idle frame: nothing touched the frame ring or framed buffers, so do
        // not advance _v2.ring_section out of phase with _state.frame_slot.
    }
    _state.frame_committed = false;
}

static const gpu_v2_ops _dx12_v2_ops = {
    .frame_begin = dx12_frame_begin,
    .mem_create = dx12_mem_create,
    .mem_destroy = dx12_mem_destroy,
    .mem_write = dx12_mem_write,
    .mem_read = dx12_mem_read,
    .mem_stage_read = dx12_mem_stage_read,
    .mem_host_ptr = dx12_mem_host_ptr,
    .mem_copy = dx12_mem_copy,
    .mem_copy_end = dx12_mem_copy_end,
    .texture_create = dx12_texture_create,
    .texture_create_msaa = dx12_texture_create_msaa,
    .texture_upload = dx12_texture_upload,
    .texture_format_supported = dx12_texture_format_supported,
    .texture_generate_mipmaps = dx12_texture_generate_mipmaps,
    .texture_copy_from_buffer = dx12_texture_copy_from_buffer,
    .texture_destroy = dx12_texture_destroy,
    .sampler_create = dx12_sampler_create,
    .sampler_destroy = dx12_sampler_destroy,
    .shader_graphics_create = dx12_shader_graphics_create,
    .shader_compute_create = dx12_shader_compute_create,
    .shader_destroy = dx12_shader_destroy,
    .pass_begin = dx12_pass_begin,
    .pass_begin_msaa = dx12_pass_begin_msaa,
    .screen_pass_begin = dx12_screen_pass_begin,
    .pass_end = dx12_pass_end,
    .set_shader = dx12_set_shader,
    .set_state = dx12_set_state,
    .set_stencil_ref = dx12_set_stencil_ref,
    .set_root = dx12_set_root,
    .set_storage = dx12_set_storage,
    .set_texture_table = dx12_set_texture_table,
    .draw = dx12_draw,
    .draw_indexed = dx12_draw_indexed,
    .draw_indirect = dx12_draw_indirect,
    .draw_indexed_indirect = dx12_draw_indexed_indirect,
    .dispatch = dx12_dispatch,
    .dispatch_indirect = dx12_dispatch_indirect,
    .perf_snapshot = dx12_perf_snapshot,
    .pipeline_prewarm_pass = dx12_prewarm_pass,
};

#endif // NS_GPU_DX12
