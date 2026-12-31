// GPU device management — platform fallback and the portable v2 core.
//
// A real GPU backend is selected per platform in gpu.h: Metal on Apple
// (gpu.metal.m), DirectX 12 on Windows (gpu.dx12.c), Vulkan on Linux
// (gpu.vulkan.c). On a platform without a backend this file provides no-op
// definitions for the whole gpu.h API so the statically linked standard
// library keeps resolving every gpu_* symbol registered in src/ns_vm_lib.c.
// ns programs that drive the GPU still load and run here; they simply render
// nothing.
//
// The v2 core at the bottom of this file (doc/gpu.md) is compiled on every
// platform: it owns virtual addressing, host-side shadows, the frame ring,
// and the render-state registry, and forwards to whichever backend registered
// gpu_v2_ops.
#include "gpu.h"
#include "ns_spirv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_MSC_VER)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#if !defined(NS_GPU_METAL) && !defined(NS_GPU_DX12) && !defined(NS_GPU_VULKAN)

ns_bool gpu_request_device(view *v) {
    ns_unused(v);
    // No GPU backend wired up on this platform yet.
    return false;
}

void gpu_destroy_device(void) {}

void gpu_set_viewport(int x, int y, int width, int height) { ns_unused(x); ns_unused(y); ns_unused(width); ns_unused(height); }
void gpu_set_scissor(int x, int y, int width, int height) { ns_unused(x); ns_unused(y); ns_unused(width); ns_unused(height); }
void gpu_commit(void) { gpu_v2_flush_uploads(); gpu_v2_frame_end(); }
void gpu_wait_idle(void) { gpu_commit(); }
void gpu_set_hud(ns_bool enabled) { ns_unused(enabled); }

#endif

const char *gpu_shader_target(void) {
#if defined(NS_GPU_METAL)
    return "msl";
#elif defined(NS_GPU_DX12)
    return "hlsl";
#else
    return "spirv";
#endif
}

// Pixel-format layout math, shared by the backends that copy texel data and
// by the ns side (gpu_texture_bytes). Uncompressed formats are measured in
// bytes per pixel; block-compressed ones in 4x4 blocks (PVRTC in its own
// 8x8 / 16x8 footprint), so their row pitch is a row of blocks and their row
// count the number of block rows.

// Bytes per pixel; 0 for a block-compressed format, which has no per-pixel
// size (see gpu_pixel_format_row_pitch).
int gpu_pixel_format_size(gpu_pixel_format format) {
    switch (format) {
        case PIXELFORMAT_R8:
        case PIXELFORMAT_R8SN:
        case PIXELFORMAT_R8UI:
        case PIXELFORMAT_R8SI:
            return 1;
        case PIXELFORMAT_R16:
        case PIXELFORMAT_R16SN:
        case PIXELFORMAT_R16UI:
        case PIXELFORMAT_R16SI:
        case PIXELFORMAT_R16F:
        case PIXELFORMAT_DEPTH16:
        case PIXELFORMAT_RG8:
        case PIXELFORMAT_RG8SN:
        case PIXELFORMAT_RG8UI:
        case PIXELFORMAT_RG8SI:
            return 2;
        case PIXELFORMAT_R32UI:
        case PIXELFORMAT_R32SI:
        case PIXELFORMAT_R32F:
        case PIXELFORMAT_RG16:
        case PIXELFORMAT_RG16SN:
        case PIXELFORMAT_RG16UI:
        case PIXELFORMAT_RG16SI:
        case PIXELFORMAT_RG16F:
        case PIXELFORMAT_RGBA8:
        case PIXELFORMAT_SRGB8A8:
        case PIXELFORMAT_RGBA8SN:
        case PIXELFORMAT_RGBA8UI:
        case PIXELFORMAT_RGBA8SI:
        case PIXELFORMAT_BGRA8:
        case PIXELFORMAT_RGB10A2:
        case PIXELFORMAT_RG11B10F:
        case PIXELFORMAT_RGB9E5:
        case PIXELFORMAT_DEPTH:
            return 4;
        // Metal stores it as Depth32Float_Stencil8 (8 bytes), Vulkan as
        // D24_UNORM_S8_UINT (4).
        case PIXELFORMAT_DEPTH_STENCIL:
#if defined(NS_GPU_METAL)
            return 8;
#else
            return 4;
#endif
        case PIXELFORMAT_RG32UI:
        case PIXELFORMAT_RG32SI:
        case PIXELFORMAT_RG32F:
        case PIXELFORMAT_RGBA16:
        case PIXELFORMAT_RGBA16SN:
        case PIXELFORMAT_RGBA16UI:
        case PIXELFORMAT_RGBA16SI:
        case PIXELFORMAT_RGBA16F:
            return 8;
        case PIXELFORMAT_RGBA32UI:
        case PIXELFORMAT_RGBA32SI:
        case PIXELFORMAT_RGBA32F:
            return 16;
        default:
            return 0;
    }
}

// Bytes in one 4x4 block of a block-compressed format, 0 for any other.
static int gpu_pixel_format_block_size(gpu_pixel_format format) {
    switch (format) {
        case PIXELFORMAT_BC1_RGBA:
        case PIXELFORMAT_BC4_R:
        case PIXELFORMAT_BC4_RSN:
        case PIXELFORMAT_ETC2_RGB8:
        case PIXELFORMAT_ETC2_SRGB8:
        case PIXELFORMAT_ETC2_RGB8A1:
            return 8;
        case PIXELFORMAT_BC2_RGBA:
        case PIXELFORMAT_BC3_RGBA:
        case PIXELFORMAT_BC3_SRGBA:
        case PIXELFORMAT_BC5_RG:
        case PIXELFORMAT_BC5_RGSN:
        case PIXELFORMAT_BC6H_RGBF:
        case PIXELFORMAT_BC6H_RGBUF:
        case PIXELFORMAT_BC7_RGBA:
        case PIXELFORMAT_BC7_SRGBA:
        case PIXELFORMAT_ETC2_RGBA8:
        case PIXELFORMAT_ETC2_SRGB8A8:
        case PIXELFORMAT_ETC2_RG11:
        case PIXELFORMAT_ETC2_RG11SN:
        case PIXELFORMAT_ASTC_4x4_RGBA:
        case PIXELFORMAT_ASTC_4x4_SRGBA:
        case PIXELFORMAT_ASTC_6x6_RGBA:
        case PIXELFORMAT_ASTC_6x6_SRGBA:
            return 16;
        default:
            return 0;
    }
}

static ns_bool gpu_pixel_format_pvrtc(gpu_pixel_format format) {
    return format == PIXELFORMAT_PVRTC_RGB_2BPP || format == PIXELFORMAT_PVRTC_RGB_4BPP ||
           format == PIXELFORMAT_PVRTC_RGBA_2BPP || format == PIXELFORMAT_PVRTC_RGBA_4BPP;
}

// Rows of texel data in `height` pixel rows: one per block row for a
// block-compressed format.
int gpu_pixel_format_row_count(gpu_pixel_format format, int height) {
    if (format == PIXELFORMAT_ASTC_6x6_RGBA || format == PIXELFORMAT_ASTC_6x6_SRGBA) return (height + 5) / 6;
    if (gpu_pixel_format_block_size(format) > 0) return (height + 3) / 4;
    // PVRTC's footprint is at least 8 rows; with its row pitch this gives
    // the surface size.
    if (gpu_pixel_format_pvrtc(format)) return ((height < 8 ? 8 : height) + 7) / 8 * 8;
    return height;
}

// Bytes in one row of texel data `width` pixels wide, rounded up to
// `row_alignment` bytes.
int gpu_pixel_format_row_pitch(gpu_pixel_format format, int width, int row_alignment) {
    int block = gpu_pixel_format_block_size(format);
    int pitch;
    if (block > 0) {
        int footprint = (format == PIXELFORMAT_ASTC_6x6_RGBA || format == PIXELFORMAT_ASTC_6x6_SRGBA) ? 6 : 4;
        pitch = (width + footprint - 1) / footprint * block;
        if (pitch < block) pitch = block;
    } else if (format == PIXELFORMAT_PVRTC_RGB_4BPP || format == PIXELFORMAT_PVRTC_RGBA_4BPP) {
        pitch = (width < 8 ? 8 : width) * 4 / 8;
    } else if (format == PIXELFORMAT_PVRTC_RGB_2BPP || format == PIXELFORMAT_PVRTC_RGBA_2BPP) {
        pitch = (width < 16 ? 16 : width) * 2 / 8;
    } else {
        pitch = gpu_pixel_format_size(format) * width;
    }
    if (row_alignment > 1) {
        pitch = ((pitch + row_alignment - 1) / row_alignment) * row_alignment;
    }
    return pitch;
}

int gpu_pixel_format_surface_pitch(gpu_pixel_format format, int width, int height, int row_alignment) {
    int row_pitch = gpu_pixel_format_row_pitch(format, width, row_alignment);
    return row_pitch * gpu_pixel_format_row_count(format, height);
}

// ============================================================================
// v2 portable core (doc/gpu.md)
// ============================================================================

// Virtual addresses encode (slot + 1) in the bits above the 40-bit offset, so
// one allocation spans at most 1 TiB and address arithmetic never leaves it.
enum { GPU_V2_OFFSET_BITS = 40 };
#define GPU_V2_OFFSET_MASK ((1ull << GPU_V2_OFFSET_BITS) - 1)

typedef struct gpu_v2_slot {
    u64 size;
    u32 flags;
    ns_bool used;
    ns_bool backend;  // backing lives in the backend, not in `shadow`
    ns_bool readonly; // mapped read-only (gpu_map_file); rejects gpu_write
    u64 base_va;      // nonzero when the backend exposed a real device address
    u8 *shadow;       // host backing for slots created without a backend
    ns_bool wrote_this_frame; // GPU_MEM_FRAMES: CPU wrote the current section
    u32 last_section;         // GPU_MEM_FRAMES: last section the CPU filled
} gpu_v2_slot;

typedef struct gpu_v2_upload {
    u32 src_slot;
    u32 dst_slot;
    u64 src_offset;
    u64 dst_offset;
    u64 size;
    ns_bool copied;
} gpu_v2_upload;

enum {
    GPU_V2_UPLOAD_INITIAL_CAP = 256,
    GPU_V2_STAGING_ALIGN = 16,
    GPU_V2_MAX_STAGED_UPLOAD = 16 * 1024 * 1024,
    GPU_V2_RING_GROW_CAP = 32 * 1024 * 1024,
};

typedef struct gpu_v2_core {
    const gpu_v2_ops *ops;
    u32 caps;
    u32 storage_slot_count;

    gpu_v2_slot *slots;
    u32 slot_count;

    gpu_addr ring_base;
    u64 ring_head;
    u32 ring_section;
    u32 ring_slot;
    // Telemetry for the per-frame budget: the high-water mark of one frame's
    // ring, and everything that frame allocated, reset at every frame end.
    u64 ring_peak;
    u64 ring_bytes;
    u64 ring_reports;
    // Dynamic capacity: one section's size, doubled whenever a frame outgrows
    // it. A replaced ring stays alive (its addresses are already handed out and
    // the GPU may still read them) until every in-flight frame has retired.
    u64 ring_section_size;
    struct { u32 slot; gpu_addr base; u32 ttl; } ring_retired[8];

    gpu_v2_upload *uploads;
    u32 upload_count;
    u32 upload_flushed;
    u32 upload_capacity;

    gpu_v2_state_desc states[GPU_V2_STATE_POOL_SIZE];
    u32 state_count;

    // Pipeline prewarm handle table (native backends treat valid requests as ready).
    struct {
        u64 key;
        i32 priority;
        i32 state;
    } prewarm_items[GPU_RESOURCE_POOL_SIZE];
    u32 prewarm_count;
    i32 pipeline_concurrency;
    ns_bool profile_enabled;
    char profile_report[256];
    u32 screen_redirect_color;
    u32 screen_redirect_depth;
    i32 screen_redirect_w;
    i32 screen_redirect_h;
    ns_bool screen_redirect_first_pass;
} gpu_v2_core;

static gpu_v2_core _v2 = {0};

void gpu_v2_set_backend(const gpu_v2_ops *ops, u32 caps, u32 storage_slot_count) {
    _v2.ops = ops;
    _v2.caps = ops ? caps : 0;
    _v2.storage_slot_count = ops ? storage_slot_count : 0;
    if (!ops) {
        _v2.ring_base = 0;
        _v2.ring_slot = 0;
        _v2.ring_head = 0;
        _v2.ring_section_size = 0;
        _v2.upload_count = 0;
        _v2.upload_flushed = 0;
    }
}

u32 gpu_caps(void) {
    return _v2.caps;
}

#if !defined(NS_GPU_DX12)
ns_bool gpu_request_profiled_device(view *v) { return gpu_request_device(v); }
#endif

ns_bool gpu_request_default_device(void) { return gpu_request_device(NULL); }

u32 gpu_storage_slot_count(void) {
    return _v2.storage_slot_count;
}

// Generated shaders name every storage resource ns_storage_buffer_<slot> on
// all targets. Find the highest referenced slot without imposing a compiler
// ceiling; the active backend's runtime limit is authoritative.
static u32 gpu_shader_storage_slot_count(const char *source) {
    if (!source) return 0;
    if (ns_spirv_is_encoded(source)) {
        uint32_t *words = NULL;
        size_t wc = 0;
        if (!ns_spirv_decode(source, &words, &wc)) return 0;
        ns_spirv_info info;
        u32 count = ns_spirv_reflect(words, wc, &info) ? info.storage_slot_count : 0;
        free(words);
        return count;
    }
    static const char prefix[] = "ns_storage_buffer_";
    u32 count = 0;
    if (!source) return 0;
    const char *at = source;
    while ((at = strstr(at, prefix)) != NULL) {
        at += sizeof(prefix) - 1;
        if (*at < '0' || *at > '9') continue;
        u64 index = 0;
        while (*at >= '0' && *at <= '9') {
            u64 digit = (u64)(*at - '0');
            if (index > (0xffffffffu - digit) / 10u) index = 0xffffffffu;
            else index = index * 10u + digit;
            at++;
        }
        u32 required = index >= 0xffffffffu ? 0xffffffffu : (u32)index + 1;
        if (required > count) count = required;
    }
    return count;
}

static ns_bool gpu_shader_storage_slots_valid(const char *source, const char *operation) {
    u32 required = gpu_shader_storage_slot_count(source);
    if (required <= _v2.storage_slot_count) return true;
    ns_warn("gpu", "%s: shader requires %u storage slots, but the current platform supports %u.\n",
            operation, required, _v2.storage_slot_count);
    return false;
}

static gpu_addr gpu_v2_encode(u32 slot, u64 offset) {
    gpu_v2_slot *s = &_v2.slots[slot];
    if (s->base_va) return s->base_va + offset;
    return ((u64)(slot + 1) << GPU_V2_OFFSET_BITS) | offset;
}

// Resolve an address to (slot, offset). Real device ranges are matched first;
// the virtual encoding cannot collide with them in practice because backends
// only report base_va on tiers whose allocations the core never virtualizes.
static ns_bool gpu_v2_decode(gpu_addr addr, u32 *out_slot, u64 *out_offset) {
    if (!addr) return false;
    for (u32 i = 0; i < _v2.slot_count; i++) {
        gpu_v2_slot *s = &_v2.slots[i];
        if (!s->used || !s->base_va) continue;
        if (addr >= s->base_va && addr < s->base_va + s->size) {
            *out_slot = i;
            *out_offset = addr - s->base_va;
            return true;
        }
    }
    u64 slot_bits = addr >> GPU_V2_OFFSET_BITS;
    if (slot_bits == 0 || slot_bits > _v2.slot_count) return false;
    u32 slot = (u32)(slot_bits - 1);
    gpu_v2_slot *s = &_v2.slots[slot];
    u64 offset = addr & GPU_V2_OFFSET_MASK;
    if (!s->used || s->base_va || offset >= s->size) return false;
    *out_slot = slot;
    *out_offset = offset;
    return true;
}

static ns_bool gpu_v2_framed(const gpu_v2_slot *s) {
    return s && (s->flags & GPU_MEM_FRAMES) != 0;
}

// Each in-flight copy can be bound as a storage buffer. Keep its base
// aligned without changing the logical size or padding individual records.
static u64 gpu_v2_frame_stride(u64 size) {
    return (size + GPU_V2_ALLOC_ALIGN - 1) & ~((u64)GPU_V2_ALLOC_ALIGN - 1);
}

// Map a logical offset inside one allocation onto the in-flight copy the CPU
// should touch. Writes always land in the current ring section; reads and
// binds keep using that section through the rest of the frame, then the last
// filled copy if this frame never wrote.
static u64 gpu_v2_frame_offset(gpu_v2_slot *s, u64 offset, ns_bool writing) {
    if (!gpu_v2_framed(s)) return offset;
    if (writing) {
        s->wrote_this_frame = true;
        s->last_section = _v2.ring_section;
    }
    u32 section = s->wrote_this_frame ? _v2.ring_section : s->last_section;
    return (u64)section * gpu_v2_frame_stride(s->size) + offset;
}

gpu_addr gpu_malloc(u64 size, u32 flags, const char *name) {
    if (size == 0 || size > GPU_V2_OFFSET_MASK || !name || !name[0]) return 0;
    u64 backing = (flags & GPU_MEM_FRAMES) ? gpu_v2_frame_stride(size) * GPU_SWAP_BUFFER_COUNT : size;
    if (backing > GPU_V2_OFFSET_MASK) return 0;

    u32 slot = _v2.slot_count;
    for (u32 i = 0; i < _v2.slot_count; i++) {
        if (!_v2.slots[i].used) { slot = i; break; }
    }
    if (slot == _v2.slot_count) {
        if (((u64)_v2.slot_count + 1) << GPU_V2_OFFSET_BITS == 0) return 0;
        gpu_v2_slot *grown = (gpu_v2_slot *)realloc(_v2.slots, sizeof(gpu_v2_slot) * (_v2.slot_count + 1));
        if (!grown) return 0;
        _v2.slots = grown;
        _v2.slot_count++;
    }

    gpu_v2_slot *s = &_v2.slots[slot];
    memset(s, 0, sizeof(*s));
    s->size = size;
    s->flags = flags;

    if (_v2.ops && _v2.ops->mem_create) {
        u64 base_va = 0;
        if (!_v2.ops->mem_create(slot, backing, flags, name, &base_va)) return 0;
        s->backend = true;
        s->base_va = base_va;
    } else {
        // No backend: keep the allocation host-side so headless programs run
        // with deterministic (zeroed) memory semantics.
        s->shadow = (u8 *)calloc(1, backing);
        if (!s->shadow) return 0;
    }

    s->used = true;
    return gpu_v2_encode(slot, 0);
}

static u32 gpu_v2_alloc_slot(void) {
    u32 slot = _v2.slot_count;
    for (u32 i = 0; i < _v2.slot_count; i++) {
        if (!_v2.slots[i].used) { slot = i; break; }
    }
    if (slot == _v2.slot_count) {
        if (((u64)_v2.slot_count + 1) << GPU_V2_OFFSET_BITS == 0) return UINT32_MAX;
        gpu_v2_slot *grown = (gpu_v2_slot *)realloc(_v2.slots, sizeof(gpu_v2_slot) * (_v2.slot_count + 1));
        if (!grown) return UINT32_MAX;
        _v2.slots = grown;
        _v2.slot_count++;
    }
    memset(&_v2.slots[slot], 0, sizeof(gpu_v2_slot));
    return slot;
}

gpu_addr gpu_map_file(const char *path, const char *name) {
    if (!path || !path[0] || !name || !name[0]) return 0;

    if (_v2.ops && _v2.ops->mem_map_file) {
        u32 slot = gpu_v2_alloc_slot();
        if (slot == UINT32_MAX) return 0;
        u64 size = 0;
        u64 base_va = 0;
        if (!_v2.ops->mem_map_file(slot, path, name, &size, &base_va)) return 0;
        if (size == 0 || size > GPU_V2_OFFSET_MASK) {
            if (_v2.ops->mem_destroy) _v2.ops->mem_destroy(slot);
            return 0;
        }
        gpu_v2_slot *s = &_v2.slots[slot];
        s->size = size;
        s->flags = GPU_MEM_SHARED;
        s->backend = true;
        s->readonly = true;
        s->base_va = base_va;
        s->used = true;
        return gpu_v2_encode(slot, 0);
    }

    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return 0;
    }
    long end = ftell(f);
    if (end <= 0 || (u64)end > GPU_V2_OFFSET_MASK || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return 0;
    }
    u64 size = (u64)end;
    gpu_addr addr = gpu_malloc(size, GPU_MEM_SHARED, name);
    if (!addr) {
        fclose(f);
        return 0;
    }
    u32 slot = 0;
    u64 off = 0;
    if (!gpu_v2_decode(addr, &slot, &off)) {
        gpu_free(addr);
        fclose(f);
        return 0;
    }
    const size_t chunk_cap = 1024 * 1024;
    u8 *chunk = (u8 *)malloc(chunk_cap);
    if (!chunk) {
        gpu_free(addr);
        fclose(f);
        return 0;
    }
    u64 written = 0;
    while (written < size) {
        size_t want = (size - written) < chunk_cap ? (size_t)(size - written) : chunk_cap;
        size_t got = fread(chunk, 1, want, f);
        if (got == 0) {
            free(chunk);
            gpu_free(addr);
            fclose(f);
            return 0;
        }
        gpu_write(addr + written, chunk, (u64)got);
        written += (u64)got;
    }
    free(chunk);
    fclose(f);
    _v2.slots[slot].readonly = true;
    return addr;
}

void gpu_free(gpu_addr addr) {
    u32 slot;
    u64 offset;
    if (!gpu_v2_decode(addr, &slot, &offset)) return;
    if (offset != 0) {
        ns_warn("gpu", "gpu_free: address is not an allocation base.\n");
        return;
    }
    gpu_v2_slot *s = &_v2.slots[slot];
    if (s->backend && _v2.ops && _v2.ops->mem_destroy) _v2.ops->mem_destroy(slot);
    if (s->shadow) free(s->shadow);
    memset(s, 0, sizeof(*s));
}

static ns_bool gpu_v2_is_ring(u32 slot) {
    if (_v2.ring_base && slot == _v2.ring_slot) return true;
    for (u32 i = 0; i < 8; i++) {
        if (_v2.ring_retired[i].base && _v2.ring_retired[i].slot == slot) return true;
    }
    return false;
}

static ns_bool gpu_v2_direct_write(gpu_v2_slot *s, u32 slot, u64 offset, const void *src, u64 size) {
    if (s->backend) {
        if (_v2.ops && _v2.ops->mem_write) _v2.ops->mem_write(slot, offset, src, size);
        return true;
    }
    if (!s->shadow) return false;
    memcpy(s->shadow + offset, src, size);
    return true;
}

static ns_bool gpu_v2_direct_read(gpu_v2_slot *s, u32 slot, u64 offset, void *dst, u64 size) {
    if (s->backend) {
        if (_v2.ops && _v2.ops->mem_read) return _v2.ops->mem_read(slot, offset, dst, size);
        return false;
    }
    if (!s->shadow) return false;
    memcpy(dst, s->shadow + offset, size);
    return true;
}

static const u8 *gpu_v2_host_bytes(u32 slot, u64 offset) {
    gpu_v2_slot *s = &_v2.slots[slot];
    if (s->shadow) return s->shadow + offset;
    if (!s->backend || !_v2.ops || !_v2.ops->mem_host_ptr) return NULL;
    u8 *base = (u8 *)_v2.ops->mem_host_ptr(slot);
    return base ? base + offset : NULL;
}

static void gpu_v2_overlay_uploads(u32 slot, u64 offset, void *dst, u64 size) {
    u8 *out = (u8 *)dst;
    for (u32 i = 0; i < _v2.upload_count; i++) {
        gpu_v2_upload *u = &_v2.uploads[i];
        if (u->dst_slot != slot) continue;
        u64 a0 = offset, a1 = offset + size;
        u64 b0 = u->dst_offset, b1 = u->dst_offset + u->size;
        if (a1 <= b0 || a0 >= b1) continue;
        u64 o0 = a0 > b0 ? a0 : b0;
        u64 o1 = a1 < b1 ? a1 : b1;
        const u8 *from = gpu_v2_host_bytes(u->src_slot, u->src_offset + (o0 - b0));
        if (!from) continue;
        memcpy(out + (o0 - a0), from, (size_t)(o1 - o0));
    }
}

static ns_bool gpu_v2_copy_host(gpu_v2_upload *u) {
    const u8 *from = gpu_v2_host_bytes(u->src_slot, u->src_offset);
    if (!from) return false;
    return gpu_v2_direct_write(&_v2.slots[u->dst_slot], u->dst_slot, u->dst_offset, from, u->size);
}

void gpu_v2_flush_uploads(void) {
    if (_v2.upload_flushed >= _v2.upload_count) return;
    ns_bool used_copy = false;
    for (u32 i = _v2.upload_flushed; i < _v2.upload_count; i++) {
        gpu_v2_upload *u = &_v2.uploads[i];
        if (u->copied) continue;
        if (_v2.ops && _v2.ops->mem_copy &&
            _v2.ops->mem_copy(u->dst_slot, u->dst_offset, u->src_slot, u->src_offset, u->size)) {
            u->copied = true;
            used_copy = true;
            continue;
        }
        gpu_v2_copy_host(u);
        u->copied = true;
    }
    _v2.upload_flushed = _v2.upload_count;
    if (used_copy && _v2.ops && _v2.ops->mem_copy_end) _v2.ops->mem_copy_end();
}

static u64 gpu_v2_ring_section_size(void) {
    if (_v2.ring_section_size) return _v2.ring_section_size;
    return (GPU_V2_FRAME_RING_SIZE / GPU_SWAP_BUFFER_COUNT) & ~((u64)GPU_V2_ALLOC_ALIGN - 1);
}

// Align the buffer offset, then return a section-relative head. A section
// can start halfway through a 512-byte DX12 texture-copy alignment.
static u64 gpu_v2_ring_aligned_head(u64 section_size, u32 align) {
    u64 start = (u64)_v2.ring_section * section_size;
    u64 mask = (u64)align - 1;
    return ((start + _v2.ring_head + mask) & ~mask) - start;
}

static ns_bool gpu_v2_upload_reserve(u32 needed) {
    if (needed <= _v2.upload_capacity) return true;
    u32 cap = _v2.upload_capacity ? _v2.upload_capacity : GPU_V2_UPLOAD_INITIAL_CAP;
    while (cap < needed) {
        if (cap > (1u << 20)) return false;
        cap *= 2u;
    }
    gpu_v2_upload *grown = (gpu_v2_upload *)realloc(_v2.uploads, sizeof(gpu_v2_upload) * (size_t)cap);
    if (!grown) return false;
    _v2.uploads = grown;
    _v2.upload_capacity = cap;
    return true;
}

static void gpu_v2_queue_upload(u32 dst_slot, u64 dst_offset, const void *src, u64 size) {
    u64 section = gpu_v2_ring_section_size();
    u64 head = gpu_v2_ring_aligned_head(section, GPU_V2_STAGING_ALIGN);
    // Very large volumes stay direct writes. Otherwise stage through the
    // frame ring, allowing ring growth up to GPU_V2_RING_GROW_CAP.
    if (size > GPU_V2_MAX_STAGED_UPLOAD ||
        (head + size > section && (head + size > GPU_V2_RING_GROW_CAP || size > GPU_V2_RING_GROW_CAP))) {
        gpu_v2_direct_write(&_v2.slots[dst_slot], dst_slot, dst_offset, src, size);
        return;
    }
    if (!gpu_v2_upload_reserve(_v2.upload_count + 1u)) {
        gpu_v2_direct_write(&_v2.slots[dst_slot], dst_slot, dst_offset, src, size);
        return;
    }
    gpu_addr staging = gpu_frame_alloc(size, GPU_V2_STAGING_ALIGN);
    u32 src_slot;
    u64 src_offset;
    if (!staging || !gpu_v2_decode(staging, &src_slot, &src_offset)) {
        gpu_v2_direct_write(&_v2.slots[dst_slot], dst_slot, dst_offset, src, size);
        return;
    }
    gpu_v2_direct_write(&_v2.slots[src_slot], src_slot, src_offset, src, size);
    gpu_v2_upload *u = &_v2.uploads[_v2.upload_count++];
    u->src_slot = src_slot;
    u->dst_slot = dst_slot;
    u->src_offset = src_offset;
    u->dst_offset = dst_offset;
    u->size = size;
    u->copied = false;
}

void gpu_write(gpu_addr dst, const void *src, u64 size) {
    if (!src || size == 0) return;
    u32 slot;
    u64 offset;
    if (!gpu_v2_decode(dst, &slot, &offset)) return;
    gpu_v2_slot *s = &_v2.slots[slot];
    if (s->readonly) {
        ns_warn("gpu", "gpu_write: target allocation is read-only.\n");
        return;
    }
    if (size > s->size - offset) {
        ns_warn("gpu", "gpu_write: range exceeds allocation.\n");
        return;
    }
    if (_v2.ops && _v2.ops->frame_begin) _v2.ops->frame_begin();
    // Temporary ring and GPU_MEM_FRAMES copies are private to this in-flight
    // frame: one CPU memcpy, no GPU blit.
    if (gpu_v2_framed(s) || gpu_v2_is_ring(slot) || !s->backend) {
        offset = gpu_v2_frame_offset(s, offset, true);
        gpu_v2_direct_write(s, slot, offset, src, size);
        return;
    }
    // Persistent single-copy: stage in the ring and GPU-copy so in-flight
    // readers keep the previous contents. Only the dirty bytes move.
    gpu_v2_queue_upload(slot, offset, src, size);
}

ns_bool gpu_read(gpu_addr src, void *dst, u64 size) {
    if (!dst || size == 0) return false;
    u32 slot;
    u64 offset;
    if (!gpu_v2_decode(src, &slot, &offset)) return false;
    gpu_v2_slot *s = &_v2.slots[slot];
    if (size > s->size - offset) return false;
    u64 host_offset = gpu_v2_frame_offset(s, offset, false);
    if (!gpu_v2_direct_read(s, slot, host_offset, dst, size)) {
        memset(dst, 0, (size_t)size);
        if (_v2.upload_count == 0) return false;
    }
    gpu_v2_overlay_uploads(slot, offset, dst, size);
    return true;
}

void gpu_stage_read(gpu_addr src, u64 size) {
    if (!size || !_v2.ops || !_v2.ops->mem_stage_read) return;
    u32 slot;
    u64 offset;
    if (!gpu_v2_decode(src, &slot, &offset)) return;
    gpu_v2_slot *s = &_v2.slots[slot];
    if (!s->backend || size > s->size - offset) return;
    gpu_v2_flush_uploads();
    _v2.ops->mem_stage_read(slot, gpu_v2_frame_offset(s, offset, false), size);
}

void *gpu_addr_host(gpu_addr addr) {
    if (!(_v2.caps & GPU_CAP_RAW_POINTERS)) return NULL;
    u32 slot;
    u64 offset;
    if (!gpu_v2_decode(addr, &slot, &offset)) return NULL;
    gpu_v2_slot *s = &_v2.slots[slot];
    if (!s->backend || !_v2.ops || !_v2.ops->mem_host_ptr) return NULL;
    // A host pointer into a framed allocation is the current frame's copy.
    offset = gpu_v2_frame_offset(s, offset, true);
    u8 *base = (u8 *)_v2.ops->mem_host_ptr(slot);
    return base ? base + offset : NULL;
}

static ns_bool gpu_v2_ring_create(u64 section_size) {
    u64 total = section_size * (u64)GPU_SWAP_BUFFER_COUNT;
    if (total > GPU_V2_OFFSET_MASK) return false;
    gpu_addr base = gpu_malloc(total, GPU_MEM_SHARED | GPU_MEM_INTERNAL_RING, "ns frame ring");
    if (!base) return false;
    u32 slot = 0;
    u64 off = 0;
    if (!gpu_v2_decode(base, &slot, &off)) {
        gpu_free(base);
        return false;
    }
    _v2.ring_base = base;
    _v2.ring_slot = slot;
    _v2.ring_section_size = section_size;
    _v2.ring_head = 0;
    return true;
}

gpu_addr gpu_frame_alloc(u64 size, u32 align) {
    if (size == 0) return 0;
    if (_v2.ops && _v2.ops->frame_begin) _v2.ops->frame_begin();
    if (align == 0 || (align & (align - 1)) != 0) align = GPU_V2_ALLOC_ALIGN;

    if (!_v2.ring_base && !gpu_v2_ring_create(gpu_v2_ring_section_size())) return 0;

    u64 section_size = gpu_v2_ring_section_size();
    u64 head = gpu_v2_ring_aligned_head(section_size, align);
    if (head + size > section_size) {
        // Grow instead of failing: a new, larger ring serves the rest of this
        // frame while the old one keeps the addresses already handed out.
        u64 want = section_size * 2;
        while (want < size + align) want *= 2;
        want &= ~((u64)GPU_V2_ALLOC_ALIGN - 1);
        gpu_addr old_base = _v2.ring_base;
        u32 old_slot = _v2.ring_slot;
        u32 free_i = 8;
        for (u32 i = 0; i < 8; i++) if (!_v2.ring_retired[i].base) { free_i = i; break; }
        if (free_i == 8 || !gpu_v2_ring_create(want)) {
            ns_warn("gpu", "gpu_frame_alloc: frame ring exhausted (%llu of %llu bytes used, %llu requested).\n",
                    (unsigned long long)_v2.ring_head, (unsigned long long)section_size,
                    (unsigned long long)size);
            return 0;
        }
        _v2.ring_retired[free_i].slot = old_slot;
        _v2.ring_retired[free_i].base = old_base;
        _v2.ring_retired[free_i].ttl = GPU_SWAP_BUFFER_COUNT + 1;
        section_size = gpu_v2_ring_section_size();
        head = gpu_v2_ring_aligned_head(section_size, align);
    }
    _v2.ring_head = head + size;
    if (_v2.ring_head > _v2.ring_peak) _v2.ring_peak = _v2.ring_head;
    _v2.ring_bytes = _v2.ring_bytes + size;
    return _v2.ring_base + (u64)_v2.ring_section * section_size + head;
}

void gpu_v2_frame_end(void) {
    _v2.upload_count = 0;
    _v2.upload_flushed = 0;
    for (u32 i = 0; i < _v2.slot_count; i++) {
        if (_v2.slots[i].used) _v2.slots[i].wrote_this_frame = false;
    }
    _v2.ring_section = (_v2.ring_section + 1) % GPU_SWAP_BUFFER_COUNT;
    _v2.ring_head = 0;
    for (u32 i = 0; i < 8; i++) {
        if (_v2.ring_retired[i].base && --_v2.ring_retired[i].ttl == 0) {
            gpu_free(_v2.ring_retired[i].base);
            _v2.ring_retired[i].base = 0;
        }
    }
    _v2.ring_peak = 0;
    _v2.ring_bytes = 0;
}

u32 gpu_texture_create(i32 width, i32 height, i32 depth_or_layers,
                       i32 format, u32 usage, i32 mip_count, i32 kind, const char *name) {
    if (width <= 0 || height <= 0 || !name || !name[0]) return 0;
    if (!_v2.ops || !_v2.ops->texture_create) return 0;
    return _v2.ops->texture_create(width, height, depth_or_layers < 1 ? 1 : depth_or_layers,
                                   format, usage, mip_count < 1 ? 1 : mip_count, kind, name);
}

u32 gpu_texture_create_msaa(i32 width, i32 height, i32 format,
                            i32 sample_count, const char *name) {
    if (width <= 0 || height <= 0 || !name || !name[0]) return 0;
    if (sample_count != 1 && sample_count != 2 && sample_count != 4) return 0;
    if (!_v2.ops || !_v2.ops->texture_create_msaa) return 0;
    return _v2.ops->texture_create_msaa(width, height, format, sample_count, name);
}

void gpu_texture_upload(u32 tex, i32 mip, i32 layer, const void *data, u64 size) {
    if (!tex || !data || size == 0) return;
    if (_v2.ops && _v2.ops->texture_upload) {
        _v2.ops->texture_upload(tex, mip, layer, data, size);
        return;
    }
}

ns_bool gpu_texture_format_supported(i32 format) {
    if (!_v2.ops || !_v2.ops->texture_format_supported) return false;
    return _v2.ops->texture_format_supported(format);
}

ns_bool gpu_texture_generate_mipmaps(u32 tex) {
    if (!tex) return false;
    gpu_v2_flush_uploads();
    if (!_v2.ops || !_v2.ops->texture_generate_mipmaps) return false;
    return _v2.ops->texture_generate_mipmaps(tex);
}

ns_bool gpu_texture_copy_from_buffer(u32 tex, i32 mip, i32 layer,
                                     gpu_addr src, u32 row_pitch, u32 image_pitch) {
    if (!tex || !src || mip < 0 || layer < 0) return false;
    u32 slot = 0;
    u64 offset = 0;
    if (!gpu_v2_decode(src, &slot, &offset)) return false;
    offset = gpu_v2_frame_offset(&_v2.slots[slot], offset, false);
    gpu_v2_flush_uploads();
    if (!_v2.ops || !_v2.ops->texture_copy_from_buffer) return false;
    return _v2.ops->texture_copy_from_buffer(tex, mip, layer, slot, offset, row_pitch, image_pitch);
}

void gpu_texture_destroy(u32 tex) {
    if (tex && _v2.ops && _v2.ops->texture_destroy) _v2.ops->texture_destroy(tex);
}

u32 gpu_sampler_create(i32 min_filter, i32 mag_filter, i32 mip_filter,
                       i32 wrap_u, i32 wrap_v, i32 wrap_w,
                       i32 compare_func, i32 max_anisotropy) {
    if (!_v2.ops || !_v2.ops->sampler_create) return 0;
    return _v2.ops->sampler_create(min_filter, mag_filter, mip_filter,
                                   wrap_u, wrap_v, wrap_w, compare_func, max_anisotropy);
}

void gpu_sampler_destroy(u32 smp) {
    if (smp && _v2.ops && _v2.ops->sampler_destroy) _v2.ops->sampler_destroy(smp);
}

// A backend that caches compiled shaders keys them on the entry points plus a
// content hash of the source text. Both are derived here rather than asked of
// the caller: every gpu_shader_*_create call already carries everything the key
// needs, and deriving it in one place keeps the two identical for a given
// shader across launches.
static u64 gpu_shader_hash(u64 hash, const char *text) {
    // FNV-1a 64, the hash `ns build` and the storage blob cache both use.
    if (!text) return hash;
    for (const unsigned char *c = (const unsigned char *)text; *c; ++c) {
        hash ^= (u64)*c;
        hash *= 1099511628211ull;
    }
    return hash;
}

#define GPU_SHADER_NAME_CAPACITY 128

static void gpu_shader_name(char *out, const char *first, const char *second) {
    if (second) snprintf(out, GPU_SHADER_NAME_CAPACITY, "%s-%s", first, second);
    else snprintf(out, GPU_SHADER_NAME_CAPACITY, "%s", first);
}

u32 gpu_shader_graphics_create(const char *vs_src, const char *fs_src,
                               const char *vs_entry, const char *fs_entry) {
    if (!vs_src || !fs_src || !vs_entry || !fs_entry) return 0;
    if (!_v2.ops || !_v2.ops->shader_graphics_create) return 0;
    if (!gpu_shader_storage_slots_valid(vs_src, "gpu_shader_graphics_create") ||
        !gpu_shader_storage_slots_valid(fs_src, "gpu_shader_graphics_create")) return 0;
    char name[GPU_SHADER_NAME_CAPACITY];
    gpu_shader_name(name, vs_entry, fs_entry);
    // The entry names join the hash because GLSL calls every entry "main": two
    // programs would otherwise differ only by source, and the name is what
    // makes a cache entry recognizable.
    u64 hash = gpu_shader_hash(gpu_shader_hash(gpu_shader_hash(14695981039346656037ull, vs_src), fs_src), name);
    return _v2.ops->shader_graphics_create(vs_src, fs_src, vs_entry, fs_entry, name, hash);
}

u32 gpu_shader_compute_create(const char *src, const char *entry) {
    if (!src || !entry) return 0;
    if (!_v2.ops || !_v2.ops->shader_compute_create) return 0;
    if (!gpu_shader_storage_slots_valid(src, "gpu_shader_compute_create")) return 0;
    char name[GPU_SHADER_NAME_CAPACITY];
    gpu_shader_name(name, entry, NULL);
    u64 hash = gpu_shader_hash(gpu_shader_hash(14695981039346656037ull, src), name);
    return _v2.ops->shader_compute_create(src, entry, name, hash);
}

void gpu_shader_destroy(u32 shader) {
    if (shader && _v2.ops && _v2.ops->shader_destroy) _v2.ops->shader_destroy(shader);
}

static inline i32 gpu_v2_state_load(const i32 *p) {
#if defined(_MSC_VER)
    return *(const volatile i32 *)p;
#else
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
#endif
}

static inline void gpu_v2_state_store(i32 *p, i32 v) {
#if defined(_MSC_VER)
    InterlockedExchange((volatile LONG *)p, (LONG)v);
#else
    __atomic_store_n(p, v, __ATOMIC_RELEASE);
#endif
}

void gpu_v2_prewarm_complete(u32 handle, ns_bool ok) {
    if (handle == 0 || handle > _v2.prewarm_count) return;
    gpu_v2_state_store(&_v2.prewarm_items[handle - 1].state,
                       ok ? GPU_PIPELINE_STATE_READY : GPU_PIPELINE_STATE_ERROR);
}

static u32 gpu_v2_prewarm_intern(u64 key, i32 priority, ns_bool valid,
                                 ns_bool async_capable, ns_bool *out_created) {
    if (out_created) *out_created = false;
    if (priority < GPU_PIPELINE_PRIORITY_HIGH) priority = GPU_PIPELINE_PRIORITY_HIGH;
    if (priority > GPU_PIPELINE_PRIORITY_LOW) priority = GPU_PIPELINE_PRIORITY_LOW;
    for (u32 i = 0; i < _v2.prewarm_count; ++i) {
        if (_v2.prewarm_items[i].key == key) {
            if (priority < _v2.prewarm_items[i].priority) _v2.prewarm_items[i].priority = priority;
            return i + 1;
        }
    }
    if (_v2.prewarm_count >= GPU_RESOURCE_POOL_SIZE) return 0;
    u32 idx = _v2.prewarm_count++;
    _v2.prewarm_items[idx].key = key;
    _v2.prewarm_items[idx].priority = priority;
    i32 initial = !valid ? GPU_PIPELINE_STATE_ERROR
                         : (async_capable ? GPU_PIPELINE_STATE_COMPILING : GPU_PIPELINE_STATE_READY);
    gpu_v2_state_store(&_v2.prewarm_items[idx].state, initial);
    if (out_created) *out_created = valid;
    return idx + 1;
}

static u64 gpu_v2_mix_u64(u64 h, u64 v) {
    h ^= v;
    h *= 1099511628211ull;
    return h;
}

void gpu_pipeline_set_concurrency(i32 max_concurrent) {
    if (max_concurrent < 1) max_concurrent = 1;
    if (max_concurrent > 32) max_concurrent = 32;
    _v2.pipeline_concurrency = max_concurrent;
}

u32 gpu_pipeline_prewarm_compute(u32 shader, i32 priority) {
    u64 key = gpu_v2_mix_u64(gpu_v2_mix_u64(14695981039346656037ull, 1u), shader);
    ns_bool async_op = _v2.ops && _v2.ops->pipeline_prewarm_compute != NULL;
    ns_bool created = false;
    u32 handle = gpu_v2_prewarm_intern(key, priority, shader != 0, async_op, &created);
    if (created && async_op) {
        if (!_v2.ops->pipeline_prewarm_compute(shader, priority, handle)) {
            gpu_v2_prewarm_complete(handle, true);
        }
    }
    return handle;
}

u32 gpu_pipeline_prewarm_graphics(u32 shader, u32 state,
                                  i32 color0_fmt, i32 color1_fmt,
                                  i32 color2_fmt, i32 color3_fmt,
                                  i32 depth_fmt, i32 sample_count,
                                  i32 priority) {
    u64 key = 14695981039346656037ull;
    key = gpu_v2_mix_u64(key, 2u);
    key = gpu_v2_mix_u64(key, shader);
    key = gpu_v2_mix_u64(key, state);
    key = gpu_v2_mix_u64(key, (u64)(u32)color0_fmt);
    key = gpu_v2_mix_u64(key, (u64)(u32)color1_fmt);
    key = gpu_v2_mix_u64(key, (u64)(u32)color2_fmt);
    key = gpu_v2_mix_u64(key, (u64)(u32)color3_fmt);
    key = gpu_v2_mix_u64(key, (u64)(u32)depth_fmt);
    key = gpu_v2_mix_u64(key, (u64)(u32)(sample_count > 1 ? sample_count : 1));
    ns_bool valid = shader != 0 && state > 0 && state <= _v2.state_count;
    ns_bool async_op = _v2.ops && _v2.ops->pipeline_prewarm_graphics != NULL;
    ns_bool created = false;
    u32 handle = gpu_v2_prewarm_intern(key, priority, valid, async_op, &created);
    if (created && async_op) {
        if (!_v2.ops->pipeline_prewarm_graphics(shader, &_v2.states[state - 1],
                                                color0_fmt, color1_fmt, color2_fmt, color3_fmt,
                                                depth_fmt, sample_count, priority, handle)) {
            gpu_v2_prewarm_complete(handle, true);
        }
    }
    return handle;
}

u32 gpu_pipeline_prewarm_pass(u32 shader, u32 state,
                              u32 color0, u32 color1, u32 color2, u32 color3,
                              u32 depth, i32 priority) {
    u64 key = 14695981039346656037ull;
    key = gpu_v2_mix_u64(key, 3u);
    key = gpu_v2_mix_u64(key, shader);
    key = gpu_v2_mix_u64(key, state);
    key = gpu_v2_mix_u64(key, color0);
    key = gpu_v2_mix_u64(key, color1);
    key = gpu_v2_mix_u64(key, color2);
    key = gpu_v2_mix_u64(key, color3);
    key = gpu_v2_mix_u64(key, depth);
    ns_bool valid = shader != 0 && state > 0 && state <= _v2.state_count;
    ns_bool async_op = _v2.ops && _v2.ops->pipeline_prewarm_pass != NULL;
    ns_bool created = false;
    u32 handle = gpu_v2_prewarm_intern(key, priority, valid, async_op, &created);
    if (created && async_op) {
        if (!_v2.ops->pipeline_prewarm_pass(shader, &_v2.states[state - 1],
                                            color0, color1, color2, color3, depth,
                                            priority, handle)) {
            gpu_v2_prewarm_complete(handle, true);
        }
    }
    return handle;
}

u32 gpu_pipeline_prewarm_screen(u32 shader, u32 state, ns_bool depth_test, i32 priority) {
    u64 key = 14695981039346656037ull;
    key = gpu_v2_mix_u64(key, 4u);
    key = gpu_v2_mix_u64(key, shader);
    key = gpu_v2_mix_u64(key, state);
    key = gpu_v2_mix_u64(key, depth_test ? 1u : 0u);
    ns_bool valid = shader != 0 && state > 0 && state <= _v2.state_count;
    ns_bool async_op = _v2.ops && _v2.ops->pipeline_prewarm_screen != NULL;
    ns_bool created = false;
    u32 handle = gpu_v2_prewarm_intern(key, priority, valid, async_op, &created);
    if (created && async_op) {
        if (!_v2.ops->pipeline_prewarm_screen(shader, &_v2.states[state - 1],
                                              depth_test, priority, handle)) {
            gpu_v2_prewarm_complete(handle, true);
        }
    }
    return handle;
}

i32 gpu_pipeline_status(u32 handle) {
    if (handle == 0 || handle > _v2.prewarm_count) return GPU_PIPELINE_STATE_INVALID;
    return gpu_v2_state_load(&_v2.prewarm_items[handle - 1].state);
}

ns_bool gpu_pipeline_is_ready(u32 handle) {
    return gpu_pipeline_status(handle) == GPU_PIPELINE_STATE_READY;
}

ns_bool gpu_pipeline_ready(i32 min_priority) {
    for (u32 i = 0; i < _v2.prewarm_count; ++i) {
        if (_v2.prewarm_items[i].priority <= min_priority) {
            i32 st = gpu_v2_state_load(&_v2.prewarm_items[i].state);
            if (st == GPU_PIPELINE_STATE_PENDING || st == GPU_PIPELINE_STATE_COMPILING) return false;
        }
    }
    return true;
}

i32 gpu_pipeline_total(void) { return (i32)_v2.prewarm_count; }

i32 gpu_pipeline_completed(void) {
    i32 n = 0;
    for (u32 i = 0; i < _v2.prewarm_count; ++i) {
        i32 st = gpu_v2_state_load(&_v2.prewarm_items[i].state);
        if (st == GPU_PIPELINE_STATE_READY || st == GPU_PIPELINE_STATE_ERROR) n++;
    }
    return n;
}

i32 gpu_pipeline_pending(void) {
    i32 n = 0;
    for (u32 i = 0; i < _v2.prewarm_count; ++i) {
        i32 st = gpu_v2_state_load(&_v2.prewarm_items[i].state);
        if (st == GPU_PIPELINE_STATE_PENDING || st == GPU_PIPELINE_STATE_COMPILING) n++;
    }
    return n;
}

i32 gpu_pipeline_failed(void) {
    i32 n = 0;
    for (u32 i = 0; i < _v2.prewarm_count; ++i) {
        if (gpu_v2_state_load(&_v2.prewarm_items[i].state) == GPU_PIPELINE_STATE_ERROR) n++;
    }
    return n;
}

f64 gpu_pipeline_progress(void) {
    if (_v2.prewarm_count == 0) return 1.0;
    return (f64)gpu_pipeline_completed() / (f64)_v2.prewarm_count;
}

const char *gpu_pipeline_error(u32 handle) {
    if (handle == 0 || handle > _v2.prewarm_count) return "invalid pipeline handle";
    if (gpu_v2_state_load(&_v2.prewarm_items[handle - 1].state) == GPU_PIPELINE_STATE_ERROR) return "invalid shader or state";
    return "";
}

void gpu_pipeline_profile_enable(ns_bool enabled) {
    _v2.profile_enabled = enabled;
}

void gpu_pipeline_profile_reset(void) {
    _v2.prewarm_count = 0;
}

i32 gpu_pipeline_profile_count(void) { return 0; }
const char *gpu_pipeline_profile_name(i32 index) { ns_unused(index); return ""; }
f64 gpu_pipeline_profile_compile_ms(i32 index) { ns_unused(index); return 0.0; }
f64 gpu_pipeline_profile_wait_ms(i32 index) { ns_unused(index); return 0.0; }

f64 gpu_pipeline_profile_metric(i32 metric) {
    if (metric == GPU_PROFILE_CACHE_HIT_RATE) return 1.0;
    return 0.0;
}

const char *gpu_pipeline_profile_report(void) {
    snprintf(_v2.profile_report, sizeof(_v2.profile_report),
             "{\"backend\":\"native\",\"total\":%u,\"completed\":%d,\"pending\":%d,\"failed\":%d,\"concurrency\":%d,\"entries\":[]}",
             _v2.prewarm_count, gpu_pipeline_completed(), gpu_pipeline_pending(), gpu_pipeline_failed(),
             _v2.pipeline_concurrency > 0 ? _v2.pipeline_concurrency : 1);
    return _v2.profile_report;
}

// States are deduplicated by value; every desc is zeroed first so padding
// never splits two equal states.
static u32 gpu_v2_state_intern(const gpu_v2_state_desc *desc) {
    for (u32 i = 0; i < _v2.state_count; i++) {
        if (memcmp(&_v2.states[i], desc, sizeof(*desc)) == 0) return i + 1;
    }
    if (_v2.state_count >= GPU_V2_STATE_POOL_SIZE) {
        ns_warn("gpu", "gpu_state_create: state pool exhausted.\n");
        return 0;
    }
    _v2.states[_v2.state_count] = *desc;
    return ++_v2.state_count;
}

u32 gpu_state_create(i32 primitive_type, i32 cull_mode, i32 face_winding,
                     i32 depth_compare, ns_bool depth_write,
                     i32 blend_preset, u32 color_mask) {
    gpu_v2_state_desc desc;
    memset(&desc, 0, sizeof(desc));
    desc.primitive_type = primitive_type;
    desc.cull_mode = cull_mode;
    desc.face_winding = face_winding;
    desc.depth_compare = depth_compare;
    desc.depth_write = depth_write;
    desc.blend_preset = blend_preset;
    desc.color_mask = color_mask;
    return gpu_v2_state_intern(&desc);
}

u32 gpu_state_stencil(u32 state, i32 compare, i32 pass_op) {
    if (!state || state > _v2.state_count) return 0;
    gpu_v2_state_desc desc = _v2.states[state - 1];
    desc.stencil_compare = compare;
    desc.stencil_pass_op = pass_op;
    return gpu_v2_state_intern(&desc);
}

// Pass labels reach a frame capture verbatim; a missing one would leave an
// anonymous encoder there, so substitute a placeholder rather than drop it.
static const char *gpu_v2_label(const char *label, const char *fallback) {
    return label && label[0] ? label : fallback;
}

void gpu_pass_begin(const char *label,
                    u32 color0, u32 color1, u32 color2, u32 color3,
                    u32 depth, u32 load_flags,
                    f64 r, f64 g, f64 b, f64 a, f64 depth_clear) {
    gpu_v2_flush_uploads();
    if (!_v2.ops || !_v2.ops->pass_begin) return;
    gpu_color clear = {(f32)r, (f32)g, (f32)b, (f32)a};
    _v2.ops->pass_begin(gpu_v2_label(label, "unnamed pass"),
                        color0, color1, color2, color3, depth, 0, load_flags, clear, (f32)depth_clear);
}

void gpu_pass_begin_layer(const char *label,
                          u32 color0, u32 color1, u32 color2, u32 color3,
                          u32 depth, i32 layer, u32 load_flags,
                          f64 r, f64 g, f64 b, f64 a, f64 depth_clear) {
    gpu_v2_flush_uploads();
    if (!_v2.ops || !_v2.ops->pass_begin) return;
    gpu_color clear = {(f32)r, (f32)g, (f32)b, (f32)a};
    _v2.ops->pass_begin(gpu_v2_label(label, "unnamed pass"),
                        color0, color1, color2, color3, depth, layer < 0 ? 0 : layer, load_flags, clear, (f32)depth_clear);
}

void gpu_pass_begin_msaa(const char *label,
                         u32 color_msaa, u32 color_resolve, u32 depth_msaa,
                         u32 load_flags,
                         f64 r, f64 g, f64 b, f64 a, f64 depth_clear) {
    gpu_v2_flush_uploads();
    if (!_v2.ops || !_v2.ops->pass_begin_msaa) return;
    gpu_color clear = {(f32)r, (f32)g, (f32)b, (f32)a};
    _v2.ops->pass_begin_msaa(gpu_v2_label(label, "unnamed msaa pass"),
                             color_msaa, color_resolve, depth_msaa, load_flags, clear, (f32)depth_clear);
}

void gpu_v2_set_screen_redirect(u32 color_tex, u32 depth_tex, i32 width, i32 height) {
    _v2.screen_redirect_color = color_tex;
    _v2.screen_redirect_depth = depth_tex;
    _v2.screen_redirect_w = width;
    _v2.screen_redirect_h = height;
    _v2.screen_redirect_first_pass = (color_tex != 0);
}

static void gpu_v2_screen_pass_dispatch(const char *label, gpu_color clear, ns_bool use_depth, f32 depth_clear) {
    const char *lbl = gpu_v2_label(label, "unnamed screen pass");
    if (_v2.screen_redirect_color != 0 && _v2.ops && _v2.ops->pass_begin) {
        u32 color_load = _v2.screen_redirect_first_pass ? LOAD_ACTION_CLEAR : LOAD_ACTION_LOAD;
        u32 depth_load = _v2.screen_redirect_first_pass ? LOAD_ACTION_CLEAR : LOAD_ACTION_LOAD;
        u32 load_flags = (color_load << GPU_PASS_COLOR0_SHIFT) | (depth_load << GPU_PASS_DEPTH_SHIFT);
        _v2.screen_redirect_first_pass = false;
        u32 depth_tex = use_depth ? _v2.screen_redirect_depth : 0;
        _v2.ops->pass_begin(lbl, _v2.screen_redirect_color, 0, 0, 0, depth_tex, 0, load_flags, clear, depth_clear);
        return;
    }
    if (!_v2.ops || !_v2.ops->screen_pass_begin) return;
    _v2.ops->screen_pass_begin(lbl, clear, use_depth, depth_clear);
}

void gpu_screen_pass_begin(const char *label, f64 r, f64 g, f64 b, f64 a) {
    gpu_v2_flush_uploads();
    gpu_color clear = {(f32)r, (f32)g, (f32)b, (f32)a};
    gpu_v2_screen_pass_dispatch(label, clear, false, 0.0f);
}

void gpu_screen_pass_begin_depth(const char *label, f64 r, f64 g, f64 b, f64 a, f64 depth_clear) {
    gpu_v2_flush_uploads();
    gpu_color clear = {(f32)r, (f32)g, (f32)b, (f32)a};
    gpu_v2_screen_pass_dispatch(label, clear, true, (f32)depth_clear);
}

void gpu_pass_end(void) {
    if (_v2.ops && _v2.ops->pass_end) _v2.ops->pass_end();
}

void gpu_set_shader(u32 shader) {
    if (shader && _v2.ops && _v2.ops->set_shader) _v2.ops->set_shader(shader);
}

void gpu_set_state(u32 state) {
    if (!state || state > _v2.state_count) return;
    if (_v2.ops && _v2.ops->set_state) _v2.ops->set_state(&_v2.states[state - 1]);
}

void gpu_set_stencil_ref(u32 ref) {
    if (_v2.ops && _v2.ops->set_stencil_ref) _v2.ops->set_stencil_ref(ref & 0xffu);
}

void gpu_set_root(gpu_addr args) {
    u32 slot;
    u64 offset;
    if (!gpu_v2_decode(args, &slot, &offset)) return;
    offset = gpu_v2_frame_offset(&_v2.slots[slot], offset, false);
    if (_v2.ops && _v2.ops->set_root) _v2.ops->set_root(slot, offset, args);
}

void gpu_set_storage(gpu_addr addr) {
    gpu_set_storage_at(0, addr);
}

void gpu_set_storage_at(i32 index, gpu_addr addr) {
    if (index < 0 || (u32)index >= _v2.storage_slot_count) return;
    u32 slot;
    u64 offset;
    if (!gpu_v2_decode(addr, &slot, &offset)) return;
    offset = gpu_v2_frame_offset(&_v2.slots[slot], offset, false);
    if (_v2.ops && _v2.ops->set_storage) _v2.ops->set_storage((u32)(3 + index), slot, offset, addr);
}

void gpu_set_texture_table(const u32 *textures, u32 count) {
    u32 table[GPU_TEXTURE_TABLE_SIZE] = {0};
    if (textures) {
        if (count > GPU_TEXTURE_TABLE_SIZE) count = GPU_TEXTURE_TABLE_SIZE;
        memcpy(table, textures, count * sizeof(u32));
    }
    if (_v2.ops && _v2.ops->set_texture_table) _v2.ops->set_texture_table(table, textures ? count : 0);
}

void gpu_set_root_data(const void *data, u64 size) {
    if (!data || size == 0) return;
    gpu_addr addr = gpu_frame_alloc(size, GPU_V2_ALLOC_ALIGN);
    if (!addr) return;
    gpu_write(addr, data, size);
    gpu_set_root(addr);
}

void gpu_draw_vertices(i32 vertex_base, i32 vertex_count, i32 instance_count) {
    if (vertex_count <= 0 || instance_count <= 0) return;
    gpu_v2_flush_uploads();
    if (_v2.ops && _v2.ops->draw) _v2.ops->draw(vertex_base, vertex_count, instance_count);
}

void gpu_draw_indexed(gpu_addr indices, i32 index_type,
                      i32 index_count, i32 instance_count, i32 base_vertex) {
    if (index_count <= 0 || instance_count <= 0 || index_type == INDEX_NONE) return;
    u32 slot;
    u64 offset;
    if (!gpu_v2_decode(indices, &slot, &offset)) return;
    offset = gpu_v2_frame_offset(&_v2.slots[slot], offset, false);
    gpu_v2_flush_uploads();
    if (_v2.ops && _v2.ops->draw_indexed) {
        _v2.ops->draw_indexed(slot, offset, index_type, index_count, instance_count, base_vertex);
    }
}

void gpu_draw_indirect(gpu_addr args, i32 draw_count, i32 stride) {
    if (draw_count <= 0) return;
    u32 slot;
    u64 offset;
    if (!gpu_v2_decode(args, &slot, &offset)) return;
    offset = gpu_v2_frame_offset(&_v2.slots[slot], offset, false);
    gpu_v2_flush_uploads();
    if (_v2.ops && _v2.ops->draw_indirect) _v2.ops->draw_indirect(slot, offset, draw_count, stride);
}

void gpu_draw_indexed_indirect(gpu_addr indices, i32 index_type, gpu_addr args,
                               i32 draw_count, i32 stride) {
    const u64 record_size = 5 * sizeof(u32);
    if (draw_count <= 0 || !_v2.ops || !_v2.ops->draw_indexed_indirect) return;
    if (index_type != INDEX_UINT16 && index_type != INDEX_UINT32) return;
    if (stride == 0) stride = (i32)record_size;
    if (stride < (i32)record_size || stride % 4) return;
    u32 index_slot, args_slot;
    u64 index_offset, args_offset;
    if (!gpu_v2_decode(indices, &index_slot, &index_offset) ||
        !gpu_v2_decode(args, &args_slot, &args_offset)) return;
    if (index_offset % (index_type == INDEX_UINT32 ? 4 : 2) || args_offset % 4) return;
    u64 bytes = (u64)(draw_count - 1) * (u64)stride + record_size;
    if (bytes > _v2.slots[args_slot].size - args_offset) return;
    index_offset = gpu_v2_frame_offset(&_v2.slots[index_slot], index_offset, false);
    args_offset = gpu_v2_frame_offset(&_v2.slots[args_slot], args_offset, false);
    gpu_v2_flush_uploads();
    _v2.ops->draw_indexed_indirect(index_slot, index_offset, index_type,
                                  args_slot, args_offset, draw_count, stride);
}

void gpu_dispatch(const char *label, i32 x, i32 y, i32 z) {
    if (x <= 0 || y <= 0 || z <= 0) return;
    gpu_v2_flush_uploads();
    if (_v2.ops && _v2.ops->dispatch) _v2.ops->dispatch(gpu_v2_label(label, "unnamed dispatch"), x, y, z);
}

void gpu_dispatch_indirect(const char *label, gpu_addr args) {
    u32 slot;
    u64 offset;
    if (!gpu_v2_decode(args, &slot, &offset)) return;
    offset = gpu_v2_frame_offset(&_v2.slots[slot], offset, false);
    gpu_v2_flush_uploads();
    if (_v2.ops && _v2.ops->dispatch_indirect) {
        _v2.ops->dispatch_indirect(gpu_v2_label(label, "unnamed dispatch"), slot, offset);
    }
}

void gpu_signal_after(gpu_addr addr, u64 value) {
    u32 slot;
    u64 offset;
    if (!gpu_v2_decode(addr, &slot, &offset)) return;
    if (_v2.ops && _v2.ops->signal_after) _v2.ops->signal_after(slot, offset, value);
}

void gpu_wait_before(gpu_addr addr, u64 value) {
    u32 slot;
    u64 offset;
    if (!gpu_v2_decode(addr, &slot, &offset)) return;
    if (_v2.ops && _v2.ops->wait_before) _v2.ops->wait_before(slot, offset, value);
}

// NSTX v1: eight little-endian words, followed by one tightly packed mip.
// Source paths stay stable: "res/cloud.png" resolves "res/cloud.png.nstex".
static u32 gpu_cooked_u32(const u8 *p) {
    return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24;
}

const char *gpu_texture_file_name(const char *path) {
    if (!path) return path;
    const char *name = path;
    for (const char *p = path; *p; p++) {
        if (*p == '/' || *p == '\\') name = p + 1;
    }
    return name[0] ? name : path;
}

u32 gpu_texture_load_cooked_info(const char *path, i32 *source_width, i32 *source_height) {
    if (!path || strlen(path) > 4096) return 0;
    char filename[4112];
    snprintf(filename, sizeof(filename), "%s.nstex", path);
    FILE *file = fopen(filename, "rb");
    if (!file) return 0;
    u8 header[32];
    u32 texture = 0;
    u8 *data = NULL;
    if (fread(header, 1, sizeof(header), file) != sizeof(header) ||
        memcmp(header, "NSTX", 4) || gpu_cooked_u32(header + 4) != 1) goto done;
    u32 format = gpu_cooked_u32(header + 8);
    u32 width = gpu_cooked_u32(header + 12), height = gpu_cooked_u32(header + 16);
    u32 original_width = gpu_cooked_u32(header + 20), original_height = gpu_cooked_u32(header + 24);
    u32 size = gpu_cooked_u32(header + 28);
    u32 footprint = 4, bytes = 16;
    switch (format) {
        case PIXELFORMAT_BC1_RGBA: bytes = 8; break;
        case PIXELFORMAT_BC3_RGBA: case PIXELFORMAT_BC3_SRGBA: break;
        case PIXELFORMAT_ASTC_4x4_RGBA: case PIXELFORMAT_ASTC_4x4_SRGBA: break;
        case PIXELFORMAT_ASTC_6x6_RGBA: case PIXELFORMAT_ASTC_6x6_SRGBA: footprint = 6; break;
        default: goto done;
    }
    if (!width || !height || width > 16384 || height > 16384 || original_width < width || original_height < height ||
        original_width > 1048576 || original_height > 1048576 ||
        size != ((width + footprint - 1) / footprint) * ((height + footprint - 1) / footprint) * bytes) goto done;
    data = malloc(size);
    if (!data || fread(data, 1, size, file) != size || fgetc(file) != EOF) goto done;
    // The source file name labels the texture, so a frame capture shows which
    // picture each cooked texture holds.
    texture = gpu_texture_create((i32)width, (i32)height, 1, (i32)format, TEXTURE_USAGE_READ, 1, TEXTURE_2D,
                                 gpu_texture_file_name(path));
    if (texture) {
        gpu_texture_upload(texture, 0, 0, data, size);
        if (source_width) *source_width = (i32)original_width;
        if (source_height) *source_height = (i32)original_height;
    }
done:
    free(data);
    fclose(file);
    return texture;
}

u32 gpu_texture_load_cooked(const char *path) {
    return gpu_texture_load_cooked_info(path, NULL, NULL);
}

ns_bool gpu_fx_supported(i32 kind) {
    return kind >= GPU_FX_SPATIAL && kind <= GPU_FX_FRAME_INTERPOLATION &&
           _v2.ops && _v2.ops->fx_supported && _v2.ops->fx_supported(kind);
}

u32 gpu_fx_create(i32 kind, u32 color, u32 depth, u32 motion, u32 output) {
    if (!color || !output || color == output || !gpu_fx_supported(kind) || !_v2.ops->fx_create) return 0;
    if (kind != GPU_FX_SPATIAL && (!depth || !motion)) return 0;
    return _v2.ops->fx_create(kind, color, depth, motion, output);
}

ns_bool gpu_fx_encode(u32 effect, u32 color, u32 depth, u32 motion,
                      u32 previous, u32 output, const gpu_fx_frame *frame) {
    if (!effect || !color || !output || color == output || previous == output || !frame ||
        !_v2.ops || !_v2.ops->fx_encode) return false;
    gpu_v2_flush_uploads();
    return _v2.ops->fx_encode(effect, color, depth, motion, previous, output, frame);
}

void gpu_fx_destroy(u32 effect) {
    if (effect && _v2.ops && _v2.ops->fx_destroy) _v2.ops->fx_destroy(effect);
}

ns_bool gpu_perf_get_stats(gpu_perf_stats *out, ns_bool reset_frame) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    if (!_v2.ops || !_v2.ops->perf_snapshot) return false;
    _v2.ops->perf_snapshot(out, reset_frame);
    return true;
}
