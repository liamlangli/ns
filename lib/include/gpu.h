#pragma once

#include "gpu_const.h"
#include "os.h"
#include "ns_type.h"

#include "view.h"

// Platform-forced GPU backend selection.
//
// The backend is chosen at compile time from the platform define rather than an
// opt-in flag: Metal on Apple, DirectX 12 on Windows, Vulkan on Linux. Only
// amd64 and aarch64 targets are supported.
#if defined(NS_DARWIN)
// macOS desktop bridge. Pass an NSArray of paused MTKViews, or NULL.
void gpu_metal_set_mirrors(void *views);
void gpu_metal_begin_display(i32 slot);
void gpu_metal_present_mirror(i32 index);
#  define NS_GPU_METAL 1
#elif defined(NS_WIN)
#  define NS_GPU_DX12 1
#elif defined(NS_LINUX)
#  define NS_GPU_VULKAN 1
#endif

typedef struct { f32 r, g, b, a; } gpu_color;

ns_bool gpu_request_device(view *v);
ns_bool gpu_request_profiled_device(view *v);
ns_bool gpu_request_default_device(void);
void gpu_destroy_device(void);
void gpu_set_viewport(int x, int y, int width, int height);
void gpu_set_scissor(int x, int y, int width, int height);
void gpu_commit(void);
void gpu_wait_idle(void);
void gpu_set_hud(ns_bool enabled);

const char *gpu_shader_target(void);

int gpu_pixel_format_row_count(gpu_pixel_format format, int height);
int gpu_pixel_format_size(gpu_pixel_format format);
int gpu_pixel_format_surface_pitch(gpu_pixel_format format, int width, int height, int row_alignment);
int gpu_pixel_format_row_pitch(gpu_pixel_format format, int width, int row_alignment);

// ============================================================================
// Public Nanoscript API (doc/gpu.md): the GPU as a processor with memory.
//
// GPU memory is addressed with 64-bit gpu_addr values obtained from
// gpu_malloc; suballocation is plain address arithmetic. Textures and
// samplers are u32 bindless heap indices. Shader input is a single root
// pointer. There are no buffer, mesh, binding, or pipeline objects; render
// state is a small value-cached key and the backend hashes (shader, state,
// pass formats) into an internal PSO cache.
//
// ============================================================================

// 64-bit GPU address; 0 is null. On GPU_CAP_RAW_POINTERS tiers this is a real
// device address; elsewhere it is a virtual (slot << 40 | offset) encoding
// translated by the module. Either way it is opaque-but-arithmetic: adding a
// byte offset inside one allocation is always valid.
typedef u64 gpu_addr;

u32 gpu_caps(void);
// Number of zero-based shader_buffer_* slots exposed by the active backend.
// Returns 0 without a device.
u32 gpu_storage_slot_count(void);

// ---- memory ----------------------------------------------------------------
// Works with or without a device: the null tier keeps allocations host-side
// (programs run headless, nothing renders), real tiers back them with GPU
// memory. Allocation size is limited to 1 TiB by the virtual encoding.
gpu_addr gpu_malloc(u64 size, u32 flags, const char *name); // gpu_mem_flags; non-empty debug name
gpu_addr gpu_map_file(const char *path, const char *name);  // read-only file mapping; release with gpu_free
void     gpu_free(gpu_addr addr);               // addr must be an allocation base
void     gpu_write(gpu_addr dst, const void *src, u64 size);
ns_bool  gpu_read(gpu_addr src, void *dst, u64 size);
void     gpu_stage_read(gpu_addr src, u64 size); // optional hint before commit, never captures a CPU pointer
void    *gpu_addr_host(gpu_addr addr);          // NULL unless GPU_CAP_RAW_POINTERS on shared memory
gpu_addr gpu_frame_alloc(u64 size, u32 align);  // transient, recycled by gpu_commit; one of GPU_SWAP_BUFFER_COUNT ring sections

// ---- textures and samplers (bindless heap indices, 0 = invalid) ------------
u32  gpu_texture_create(i32 width, i32 height, i32 depth_or_layers,
                        i32 format, u32 usage, i32 mip_count, i32 kind,
                        const char *name); // non-empty debug name, like gpu_malloc
// Transient multisampled 2D render-target texture (sample_count 1 or 4
// portably; WebGPU supports 1 and 4 only). Tile GPUs keep it memoryless.
u32  gpu_texture_create_msaa(i32 width, i32 height, i32 format,
                             i32 sample_count, const char *name);
void gpu_texture_upload(u32 tex, i32 mip, i32 layer, const void *data, u64 size);
ns_bool gpu_texture_format_supported(i32 format);
ns_bool gpu_texture_generate_mipmaps(u32 tex);
ns_bool gpu_texture_copy_from_buffer(u32 tex, i32 mip, i32 layer,
                                     gpu_addr src, u32 row_pitch, u32 image_pitch);
void gpu_texture_destroy(u32 tex);
#if defined(NS_DARWIN)
// Service bridge, called on the rendering thread inside an active GPU frame.
// `pixel` is a BGRA CVPixelBufferRef. Pins it through command completion and
// replaces the existing texture slot with an IOSurface view without a copy.
ns_bool gpu_metal_import_pixel_buffer(u32 slot, void *pixel, const char *name);
// The same for one plane of a pixel buffer, or the whole of a packed one
// with plane -1. Biplanar 4:2:0 YCbCr gives R8 luma (plane 0) and RG8 chroma
// (plane 1); 32-bit and 16-bit float depth give R32F and R16F; BGRA gives
// BGRA8. Other layouts return false and leave the slot as it was.
ns_bool gpu_metal_import_pixel_plane(u32 slot, void *pixel, i32 plane, const char *name);
#endif
u32  gpu_sampler_create(i32 min_filter, i32 mag_filter, i32 mip_filter,
                        i32 wrap_u, i32 wrap_v, i32 wrap_w,
                        i32 compare_func, i32 max_anisotropy);
void gpu_sampler_destroy(u32 smp);

// MetalFX effects. Unsupported devices/backends return false/0. Spatial input
// is linear HDR. All textures are single-sample 2D; output is private READ|WRITE.
enum { GPU_FX_SPATIAL = 1, GPU_FX_TEMPORAL = 2, GPU_FX_FRAME_INTERPOLATION = 3 };
typedef struct gpu_fx_frame {
    f32 jitter_x, jitter_y;
    f32 motion_scale_x, motion_scale_y;
    f32 delta_time, near_plane, far_plane, field_of_view, aspect_ratio;
    i32 reset;
} gpu_fx_frame;
ns_bool gpu_fx_supported(i32 kind);
u32 gpu_fx_create(i32 kind, u32 color, u32 depth, u32 motion, u32 output);
// Current-to-previous motion in pixels after scaling. Reverse-Z is mandatory.
// previous is required only for frame interpolation and must be the last color.
// Encode between passes. This writes a texture; presentation stays with caller.
ns_bool gpu_fx_encode(u32 effect, u32 color, u32 depth, u32 motion,
                      u32 previous, u32 output, const gpu_fx_frame *frame);
void gpu_fx_destroy(u32 effect);

// ---- shaders and render state ----------------------------------------------
u32  gpu_shader_graphics_create(const char *vs_src, const char *fs_src,
                                const char *vs_entry, const char *fs_entry);
u32  gpu_shader_compute_create(const char *src, const char *entry);
void gpu_shader_destroy(u32 shader);

// ---- pipeline prewarming & compilation profiling ----------------------------
void gpu_pipeline_set_concurrency(i32 max_concurrent);
u32  gpu_pipeline_prewarm_compute(u32 shader, i32 priority);
u32  gpu_pipeline_prewarm_graphics(u32 shader, u32 state,
                                   i32 color0_fmt, i32 color1_fmt,
                                   i32 color2_fmt, i32 color3_fmt,
                                   i32 depth_fmt, i32 sample_count,
                                   i32 priority);
u32  gpu_pipeline_prewarm_pass(u32 shader, u32 state,
                               u32 color0, u32 color1, u32 color2, u32 color3,
                               u32 depth, i32 priority);
u32  gpu_pipeline_prewarm_screen(u32 shader, u32 state, ns_bool depth_test, i32 priority);
i32  gpu_pipeline_status(u32 handle);
ns_bool gpu_pipeline_is_ready(u32 handle);
ns_bool gpu_pipeline_ready(i32 min_priority);
i32  gpu_pipeline_total(void);
i32  gpu_pipeline_completed(void);
i32  gpu_pipeline_pending(void);
i32  gpu_pipeline_failed(void);
f64  gpu_pipeline_progress(void);
const char *gpu_pipeline_error(u32 handle);

void gpu_pipeline_profile_enable(ns_bool enabled);
void gpu_pipeline_profile_reset(void);
i32  gpu_pipeline_profile_count(void);
const char *gpu_pipeline_profile_name(i32 index);
f64  gpu_pipeline_profile_compile_ms(i32 index);
f64  gpu_pipeline_profile_wait_ms(i32 index);
f64  gpu_pipeline_profile_metric(i32 metric);
const char *gpu_pipeline_profile_report(void);

// Immutable, value-deduplicated state key; equal arguments return the same id.
u32 gpu_state_create(i32 primitive_type, i32 cull_mode, i32 face_winding,
                     i32 depth_compare, ns_bool depth_write,
                     i32 blend_preset, u32 color_mask);
// The same state with a stencil test: a fragment passes where
// `reference compare stored` holds (gpu_compare_func; reference from
// gpu_set_stencil_ref) and then applies pass_op (gpu_stencil_op) to the stored
// value; a failing fragment keeps it. COMPARE_ALWAYS with STENCIL_OP_KEEP is
// the stencil-off state every gpu_state_create returns. Only the screen pass
// carries a stencil buffer, cleared to 0 by the frame's first screen pass; in
// any other pass, and on a backend without one, the test is skipped.
// The screen stencil and depth buffers are one depth-stencil target.
u32 gpu_state_stencil(u32 state, i32 compare, i32 pass_op);

// ---- passes ------------------------------------------------------------------
// Attachments are texture indices, 0 = unused; load_flags packs a
// gpu_load_action per attachment (GPU_PASS_*_SHIFT).
//
// label states what the pass does ("shadow depth", "bloom downsample"). It
// names the command encoder, so a Metal or RenderDoc frame capture lists the
// render graph by purpose instead of by anonymous pass index. A required,
// concrete name; an empty one degrades to a generic placeholder.
void gpu_pass_begin(const char *label,
                    u32 color0, u32 color1, u32 color2, u32 color3,
                    u32 depth, u32 load_flags,
                    f64 r, f64 g, f64 b, f64 a, f64 depth_clear);
void gpu_pass_begin_layer(const char *label,
                          u32 color0, u32 color1, u32 color2, u32 color3,
                          u32 depth, i32 layer, u32 load_flags,
                          f64 r, f64 g, f64 b, f64 a, f64 depth_clear);
// Multisampled pass that hardware-resolves in-tile into single-sample
// `color_resolve` and discards multisampled attachments at pass end.
void gpu_pass_begin_msaa(const char *label,
                         u32 color_msaa, u32 color_resolve, u32 depth_msaa,
                         u32 load_flags,
                         f64 r, f64 g, f64 b, f64 a, f64 depth_clear);
void gpu_screen_pass_begin(const char *label, f64 r, f64 g, f64 b, f64 a);
// The screen pass with the screen depth buffer under test: states' depth
// compare and depth write apply. The frame's first depth screen pass clears
// that buffer to depth_clear and later ones keep it, so a 3D layer drawn in
// one pass occludes what a later pass draws behind it. gpu_screen_pass_begin
// leaves depth untested and unwritten.
void gpu_screen_pass_begin_depth(const char *label, f64 r, f64 g, f64 b, f64 a, f64 depth_clear);
void gpu_pass_end(void);

// ---- binding and drawing -----------------------------------------------------
void gpu_set_shader(u32 shader);
void gpu_set_state(u32 state);
void gpu_set_stencil_ref(u32 ref); // 8-bit reference for gpu_state_stencil tests
void gpu_set_root(gpu_addr args);
void gpu_set_storage(gpu_addr addr);
void gpu_set_storage_at(i32 index, gpu_addr addr);
// Bind up to GPU_TEXTURE_TABLE_SIZE textures, by index, for draws whose
// shader declares ns_texture_table: one draw can then sample a different
// texture per primitive. Pass as many entries as the shader declares: Metal
// binds exactly `count` of them, Vulkan fills the rest of its table. An entry
// naming no texture binds the first valid one. It stays bound until the next
// call.
void gpu_set_texture_table(const u32 *textures, u32 count);
void gpu_set_root_data(const void *data, u64 size); // frame-ring copy + set_root
void gpu_draw_vertices(i32 vertex_base, i32 vertex_count, i32 instance_count);
void gpu_draw_indexed(gpu_addr indices, i32 index_type,
                      i32 index_count, i32 instance_count, i32 base_vertex);
void gpu_draw_indirect(gpu_addr args, i32 draw_count, i32 stride);
void gpu_draw_indexed_indirect(gpu_addr indices, i32 index_type, gpu_addr args,
                               i32 draw_count, i32 stride);
// A dispatch is its own compute pass; label names it in a frame capture the
// same way a render pass label does.
void gpu_dispatch(const char *label, i32 x, i32 y, i32 z);
void gpu_dispatch_indirect(const char *label, gpu_addr args);

// ---- synchronization ---------------------------------------------------------
// Implicit default: submission order with a full barrier between passes.
// Split barriers (futex-like: wait until *addr == value) allow overlap on
// GPU_CAP_ASYNC_COMPUTE tiers and degrade to the implicit barrier elsewhere.
void gpu_signal_after(gpu_addr addr, u64 value);
void gpu_wait_before(gpu_addr addr, u64 value);

// ---- runtime perf statistics (optional; enabled via NS_DX12_PERF/NS_UI_PERF) -
#define GPU_MEM_INTERNAL_RING (1u << 16)

typedef struct gpu_perf_stats {
    f64 gpu_exec_ms;
    f64 fence_wait_ms;
    f64 graveyard_drain_ms;
    f64 submit_ms;
    f64 present_ms;
    u64 draw_calls;
    u64 vertices;
    u64 upload_copies;
    u64 upload_bytes;
    u64 buffer_creates;
    u64 buffer_destroys;
    u64 cl_submits;
    u64 pso_creates;
    u64 srv_cache_hits;
    u64 srv_cache_misses;
    u64 vram_default_bytes;
    u64 vram_upload_bytes;
    u64 live_buffers;
} gpu_perf_stats;

ns_bool gpu_perf_get_stats(gpu_perf_stats *out, ns_bool reset_frame);

// ---- internal backend seam (not part of the ns surface) ----------------------
// The portable core in gpu.c owns virtual addressing, the frame ring, and the
// state registry; a platform backend registers gpu_v2_ops from
// gpu_request_device to supply real GPU objects and submission. Every op may
// be NULL; the core then no-ops (resource creation returns 0). Address
// arguments arrive pre-translated as (slot, offset); ops that also receive
// the raw gpu_addr can use it on raw-pointer tiers.

typedef struct gpu_v2_state_desc {
    i32 primitive_type;
    i32 cull_mode;
    i32 face_winding;
    i32 depth_compare;
    ns_bool depth_write;
    i32 blend_preset;
    u32 color_mask;
    // Zero (COMPARE_AUTO, STENCIL_OP_KEEP) is stencil off, like COMPARE_ALWAYS
    // with STENCIL_OP_KEEP; see gpu_v2_stencil_enabled.
    i32 stencil_compare;
    i32 stencil_pass_op;
} gpu_v2_state_desc;

static inline ns_bool gpu_v2_stencil_enabled(const gpu_v2_state_desc *desc) {
    return desc && ((desc->stencil_compare != COMPARE_AUTO && desc->stencil_compare != COMPARE_ALWAYS) ||
                    desc->stencil_pass_op != STENCIL_OP_KEEP);
}

typedef struct gpu_v2_ops {
    // Acquire the current in-flight frame before the CPU writes ring/shared
    // data. Optional for backends whose host begins the frame before callbacks.
    void (*frame_begin)(void);
    // memory: create backing for slot; may return a real device base address
    // through base_va (0 keeps the slot on virtual addressing).
    ns_bool (*mem_create)(u32 slot, u64 size, u32 flags, const char *name, u64 *base_va);
    ns_bool (*mem_map_file)(u32 slot, const char *path, const char *name, u64 *out_size, u64 *base_va);
    void    (*mem_destroy)(u32 slot);
    void    (*mem_write)(u32 slot, u64 offset, const void *src, u64 size);
    void    (*mem_stage_read)(u32 slot, u64 offset, u64 size);
    ns_bool (*mem_read)(u32 slot, u64 offset, void *dst, u64 size);
    void   *(*mem_host_ptr)(u32 slot);
    // GPU copy used by persistent gpu_write. Returns false when a render
    // encoder is open and the copy cannot be encoded. mem_copy_end closes a
    // batched blit encoder; both may be NULL.
    ns_bool (*mem_copy)(u32 dst_slot, u64 dst_offset, u32 src_slot, u64 src_offset, u64 size);
    void    (*mem_copy_end)(void);

    u32  (*texture_create)(i32 width, i32 height, i32 depth_or_layers,
                           i32 format, u32 usage, i32 mip_count, i32 kind,
                           const char *name);
    u32  (*texture_create_msaa)(i32 width, i32 height, i32 format,
                                i32 sample_count, const char *name);
    void (*texture_upload)(u32 tex, i32 mip, i32 layer, const void *data, u64 size);
    ns_bool (*texture_format_supported)(i32 format);
    ns_bool (*texture_generate_mipmaps)(u32 tex);
    ns_bool (*texture_copy_from_buffer)(u32 tex, i32 mip, i32 layer,
                                        u32 src_slot, u64 src_offset,
                                        u32 row_pitch, u32 image_pitch);
    void (*texture_destroy)(u32 tex);
    u32  (*sampler_create)(i32 min_filter, i32 mag_filter, i32 mip_filter,
                           i32 wrap_u, i32 wrap_v, i32 wrap_w,
                           i32 compare_func, i32 max_anisotropy);
    void (*sampler_destroy)(u32 smp);
    // `name` and `hash` key a backend compiled-shader cache: `name` is derived
    // from the entry points and `hash` from the source text, so the same
    // shader keeps its cache entry across launches and an edited one misses.
    u32  (*shader_graphics_create)(const char *vs_src, const char *fs_src,
                                   const char *vs_entry, const char *fs_entry,
                                   const char *name, u64 hash);
    u32  (*shader_compute_create)(const char *src, const char *entry,
                                  const char *name, u64 hash);
    void (*shader_destroy)(u32 shader);

    // label is never NULL and never empty; the core substitutes a placeholder.
    void (*pass_begin)(const char *label,
                       u32 color0, u32 color1, u32 color2, u32 color3,
                       u32 depth, i32 layer, u32 load_flags, gpu_color clear, f32 depth_clear);
    void (*pass_begin_msaa)(const char *label,
                            u32 color_msaa, u32 color_resolve, u32 depth_msaa,
                            u32 load_flags, gpu_color clear, f32 depth_clear);
    // depth: test and write the screen depth buffer (gpu_screen_pass_begin_depth).
    void (*screen_pass_begin)(const char *label, gpu_color clear, ns_bool depth, f32 depth_clear);
    void (*pass_end)(void);
    void (*set_shader)(u32 shader);
    void (*set_state)(const gpu_v2_state_desc *desc);
    void (*set_stencil_ref)(u32 ref);
    void (*set_root)(u32 slot, u64 offset, gpu_addr addr);
    void (*set_storage)(u32 binding, u32 slot, u64 offset, gpu_addr addr);
    // Always GPU_TEXTURE_TABLE_SIZE entries, unused ones 0.
    void (*set_texture_table)(const u32 *textures, u32 count);
    void (*draw)(i32 vertex_base, i32 vertex_count, i32 instance_count);
    void (*draw_indexed)(u32 index_slot, u64 index_offset, i32 index_type,
                         i32 index_count, i32 instance_count, i32 base_vertex);
    void (*draw_indirect)(u32 args_slot, u64 args_offset, i32 draw_count, i32 stride);
    void (*draw_indexed_indirect)(u32 index_slot, u64 index_offset, i32 index_type,
                                  u32 args_slot, u64 args_offset, i32 draw_count, i32 stride);
    void (*dispatch)(const char *label, i32 x, i32 y, i32 z);
    void (*dispatch_indirect)(const char *label, u32 args_slot, u64 args_offset);
    void (*signal_after)(u32 slot, u64 offset, u64 value);
    void (*wait_before)(u32 slot, u64 offset, u64 value);
    ns_bool (*fx_supported)(i32 kind);
    u32 (*fx_create)(i32 kind, u32 color, u32 depth, u32 motion, u32 output);
    ns_bool (*fx_encode)(u32 effect, u32 color, u32 depth, u32 motion,
                         u32 previous, u32 output, const gpu_fx_frame *frame);
    void (*fx_destroy)(u32 effect);
    void (*perf_snapshot)(gpu_perf_stats *out, ns_bool reset_frame);
    // Optional async pipeline prewarming (NULL on backends without async PSOs).
    ns_bool (*pipeline_prewarm_compute)(u32 shader, i32 priority, u32 handle);
    ns_bool (*pipeline_prewarm_graphics)(u32 shader, const gpu_v2_state_desc *state,
                                         i32 color0_fmt, i32 color1_fmt,
                                         i32 color2_fmt, i32 color3_fmt,
                                         i32 depth_fmt, i32 sample_count,
                                         i32 priority, u32 handle);
    ns_bool (*pipeline_prewarm_pass)(u32 shader, const gpu_v2_state_desc *state,
                                     u32 color0, u32 color1, u32 color2, u32 color3,
                                     u32 depth, i32 priority, u32 handle);
    ns_bool (*pipeline_prewarm_screen)(u32 shader, const gpu_v2_state_desc *state,
                                       ns_bool depth_test, i32 priority, u32 handle);
} gpu_v2_ops;

void gpu_v2_set_backend(const gpu_v2_ops *ops, u32 caps, u32 storage_slot_count);
void gpu_v2_prewarm_complete(u32 handle, ns_bool ok);
void gpu_v2_flush_uploads(void); // encode pending persistent gpu_write copies
void gpu_v2_frame_end(void); // backends call this from gpu_commit to recycle the ring
void gpu_v2_set_screen_redirect(u32 color_tex, u32 depth_tex, i32 width, i32 height);

// ---- Vulkan/Wayland frame seam (Linux) --------------------------------------
// view.linux.c resolves these with dlsym around each application frame: the
// swapchain image is acquired before the callback and presented after it. A
// program without a view never calls them.
void gpu_vk_begin_frame(view *v);
void gpu_vk_end_frame(view *v);

// Load a cooked NSTX sidecar directly into GPU storage; 0 on failure.
u32 gpu_texture_load_cooked(const char *path);
// The file name at the end of `path`, the part a texture named after the
// picture it holds is labelled with.
const char *gpu_texture_file_name(const char *path);
// C-only metadata helper: original atlas dimensions preserve pixel-coordinate UVs.
u32 gpu_texture_load_cooked_info(const char *path, i32 *source_width, i32 *source_height);
