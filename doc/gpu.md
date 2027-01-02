# GPU Module

> Reference: Sebastian Aaltonen, ["No Graphics API"](https://www.sebastianaaltonen.com/blog/no-graphics-api)
> (Dec 2025). Related reading: the
> [Hacker News discussion](https://news.ycombinator.com/item?id=46293062),
> ["Thoughts on No Graphics API"](https://www.corsix.org/content/thoughts-on-no-graphics-api),
> and ["Writing a bindless GPU abstraction layer"](https://www.kevin-gibson.com/blog/writing-a-bindless-gpu-abstraction-layer/).

## Public API

The `gpu` built-in module is designed around the ideas in "No Graphics API":
treat the GPU as a processor with memory rather than a state machine with
bound objects. This memory-addressed API is the only Nanoscript GPU surface,
including the native UI renderer and platform backends.

## The article's argument, in short

Modern GPU hardware has converged: unified cache hierarchies, scalar ISAs,
64-bit pointers usable directly in shaders, and bindless descriptor heaps.
Graphics APIs still expose abstractions designed for 2015 hardware:

- **Buffers as objects.** A buffer is really just memory. CUDA-style
  `gpuMalloc` returning a 64-bit device address replaces buffer objects,
  buffer views, and every buffer descriptor. Suballocation is pointer
  arithmetic. With UMA or PCIe ReBAR the CPU writes GPU memory directly.
- **Descriptor sets / bind groups.** With bindless heaps a shader can reach
  any texture by a `u32` heap index, and any memory by pointer. Shader input
  collapses to a **single root pointer** to a user-defined struct which may
  contain nested pointers, texture indices, and constants. `draw()` and
  `dispatch()` just take that pointer.
- **Textures stay opaque.** Layouts and compression (DCC etc.) are
  proprietary, so texture *storage* keeps an object; texture *access* is a
  heap index, not a binding.
- **Monolithic PSOs.** Full pipeline state at compile time causes permutation
  explosion and load stutter; most "state" is really a shader-compile detail
  the driver caches anyway.
- **Fine-grained barriers.** Drivers largely discard per-resource dependency
  lists; what the hardware needs is execution ordering plus cache flushes.
  A simple global barrier between passes covers most rendering. For overlap
  (async compute) the article proposes futex-like **split barriers**:
  `gpuSignalAfter(addr, value)` / `gpuWaitBefore(addr, value)` on a memory
  location.

## What we adopt, and what we deliberately do not

Adopted:

- GPU memory as first-class: `gpu_malloc` → 64-bit address (`gpu_addr`),
  pointer arithmetic in ns, persistent CPU access on shared memory.
- Single root pointer as the only shader input mechanism. No binding
  objects, no name lookup, no per-pipeline descriptor layouts.
- Bindless textures and samplers as `u32` heap indices stored in ordinary
  data (including inside GPU memory).
- No vertex layouts and no mesh objects: vertex fetch is shader code reading
  from a pointer. Only the index stream stays fixed-function, passed as an
  address at draw time.
- Draws and dispatches as plain calls taking counts and addresses, including
  indirect variants reading arguments from GPU memory.
- Passes ordered by simple global barriers by default; split-barrier
  signal/wait for overlap, gated behind a capability bit.

Not adopted (and why):

- **Removing render passes.** Tile-based GPUs (all Apple targets) and WebGPU
  require pass boundaries with load/store actions. We keep `begin_pass` /
  `end_pass`, but passes are plain calls with attachment arguments and no
  public pass object.
- **Removing pipeline state entirely.** Metal, DX12, and WebGPU all compile
  monolithic pipelines under the hood. Instead of exposing that, the backend
  keeps an internal PSO cache keyed by (shader, render state, attachment
  formats). The *API* stops forcing users to enumerate permutations; the
  cache pays the cost once per new combination.
- **User-visible texture layout transitions.** Backends keep handling
  layout/decompression internally.
- **Raw 256-bit descriptors in user memory.** Portability tiering (below)
  needs the module to own descriptor storage.

## Why ns can go further than the article

The article targets C++ users writing HLSL/MSL by hand, so HLSL's lack of
raw pointers is a real obstacle. ns is better positioned: the `shader`
module transpiles ns functions into MSL/HLSL/GLSL/WGSL, so **`gpu_addr` and
`gpu_texture` are language-level types whose lowering is per-backend**:

| Concept | Metal | DX12 (SM 5.1) | Vulkan (Linux) | WebGPU |
| --- | --- | --- | --- | --- |
| `gpu_addr` deref | device pointer (`gpuAddress`, argument buffer) | fixed-root `RWByteAddressBuffer` (`u3..u18`) + offset | `VK_KHR_buffer_device_address` / storage buffer + offset | pooled storage buffer in a bind group + offset |
| `gpu_texture` index | texture in argument-buffer heap | fixed table `t0..t18`, `u1`, `u15` | descriptor-indexed heap | per-draw bind group patched from indices the root struct actually uses |
| root pointer | `setVertexBytes`/argument buffer address | root CBV (`b0`/`b2`) | push constants carrying address | small uniform buffer |

On backends without hardware pointers, `gpu_malloc` allocates from large
pooled buffers and returns a *virtual* address: `pool_index << 40 | offset`.
Address arithmetic still works because suballocation never crosses a pool.
The transpiler compiles a deref into a pool-indexed load. The public API is
identical on every tier; only performance differs.

Capability bits let advanced callers detect the tier:

```c
enum gpu_caps_flags {
    GPU_CAP_RAW_POINTERS      = 1 << 0, // real VAs, gpu_addr_host() works
    GPU_CAP_BINDLESS_TEXTURES = 1 << 1, // texture indices readable from GPU memory
    GPU_CAP_INDIRECT_DRAW     = 1 << 2,
    GPU_CAP_ASYNC_COMPUTE     = 1 << 3, // split barriers are real
    GPU_CAP_READBACK          = 1 << 4,
    GPU_CAP_NATIVE_F16        = 1 << 5,
};
u32 gpu_caps(void);
```

## Core API (C, `lib/include/gpu.h`)

Everything below is FFI-safe: scalars, `u64` addresses, `u32` indices,
pointers+lengths. No descriptor structs cross the boundary; no arrays are
fixed at 8.

### Device and frame

```c
ns_bool gpu_request_device(view *v);
ns_bool gpu_request_default_device(void);
void    gpu_destroy_device(void);
void    gpu_wait_idle(void);
u32     gpu_caps(void);
u32     gpu_storage_slot_count(void); // 0 without a device
void    gpu_set_hud(ns_bool enabled);
const char *gpu_shader_target(void); // "msl" | "hlsl" | "glsl" | "wgsl"

void gpu_commit(void);        // submit + present, recycles the frame ring
```

**One command buffer per frame.** On the native backends every pass and
dispatch a frame callback encodes lands in one command buffer, which the host
opens before `on_frame` and submits and presents after it returns
(`gpu_mtl_end_frame`, `gpu_vk_end_frame`, and the DX12 end-of-frame hook
`view.win.c` calls). That submit also advances the frame ring, once per frame.
A native program driven by the view's frame callback does not need
`gpu_commit`; one at the very end of the frame is harmless, and the browser
runtime requires it, because its `requestAnimationFrame` loop submits nothing
on its own.

Library code never commits on the program's behalf. `ui_flush` encodes its
screen pass and returns, so a frame that renders its scene and then flushes
its ui is still one command buffer. Each extra `gpu_commit` inside a frame closes the buffer
and opens a new one, advances the frame ring a section early, and on Metal
takes another of the three in-flight slots: N commits per frame leave about
3 / N frames of CPU/GPU overlap. Commit mid-frame only to submit work that has
to finish separately, such as an offscreen bake before its scratch targets are
released, and outside a frame callback (headless tests).

### Memory

```c
typedef u64 gpu_addr;                    // 0 = null

enum gpu_mem_flags {
    GPU_MEM_DEVICE = 0,                  // GPU-only (render targets aside, the default)
    GPU_MEM_SHARED = 1,                  // CPU-visible, persistently mapped
    GPU_MEM_FRAMES = 2,                  // triple-buffered CPU writes; combine with SHARED
};

gpu_addr gpu_malloc(u64 size, u32 flags, const char *name);
void     gpu_free(gpu_addr addr);

// Write/read. gpu_write picks the cheap path from the destination:
// the frame ring and GPU_MEM_FRAMES memcpy the current in-flight copy;
// a persistent single-copy buffer stages the dirty range in the ring and
// GPU-copies it, so in-flight readers keep the previous contents.
// gpu_read needs GPU_CAP_READBACK. Synchronize GPU writes before reading.
void     gpu_write(gpu_addr dst, const void *src, u64 size);
void     gpu_stage_read(gpu_addr src, u64 size);
ns_bool  gpu_read(gpu_addr src, void *dst, u64 size);
```

Windowed backends keep **three frames in flight**: three swap drawables, three
command buffers, and a three-section frame ring. CPU encoding of frame N+2
overlaps GPU execution of frame N. A single persistently mapped buffer that
the CPU `gpu_write`s every frame races with those in-flight reads — and on
some backends that race becomes a CPU stall. Per-frame data therefore has to
land in a copy the GPU is not still using:

- **Small uniforms / root structs:** `gpu_set_root_data`. It copies into the
  current ring section and binds that address.
- **Variable-size transients (one frame only):** `gpu_frame_alloc` /
  `gpu_frame_write`. The address dies when the frame is submitted.
- **Fixed-size CPU buffers rewritten while frames are in flight** (UI
  vertices, actor joints, anything `gpu_write`n from the CPU and read by the
  GPU): `gpu_malloc(..., GPU_MEM_SHARED | GPU_MEM_FRAMES, ...)`. Backing is
  `align_up(size, 256) * 3`. This aligns each section for storage bindings
  while preserving the requested size and record layout. Writes and binds
  use the current section. A frame that does not write keeps binding the
  last filled copy. The UI renderer uses this flag.
- **Static or GPU-owned data** (voxel volumes, baked shadows): one
  `gpu_malloc`. `gpu_write` of a patch stages those bytes in the ring and
  GPU-copies them — no 3× allocation. Do **not** set `GPU_MEM_FRAMES` on a
  buffer a compute shader writes and the CPU reads back; those copies are
  independent and the CPU would read the wrong one.

`gpu_read` costs what the backend's allocations cost. Where `gpu_malloc` hands
back host-visible memory - Metal, whose allocations are persistently mapped
whichever flag they were made with - it is a plain memcpy out of the same bytes
the shaders read, not a pipeline drain, so reading a handful of words back to
patch them is cheap enough to do while a frame is being built.

Synchronize GPU writes before reading them. For compute results, call
`gpu_wait_idle()` or read after the producing frame has completed.
`gpu_stage_read(src, size)` is an optional hint after the last dispatch
and before submission. DirectX 12 records the copy into a reusable readback
buffer in the same command list. A later `gpu_read` can consume any subrange.
Another write invalidates the hint. Other backends can ignore it. The hint
retains no host pointer and leaves synchronization to the caller.

```c
// Host pointer of a SHARED allocation. NULL unless GPU_CAP_RAW_POINTERS.
// GPU_MEM_FRAMES returns the current frame's copy and marks it written.
void    *gpu_addr_host(gpu_addr addr);

// Per-frame transient allocation from an internal triple-buffered ring;
// recycled when the frame's GPU work completes. Do not keep the address
// past the frame submit. gpu_set_root_data is the usual caller; ui.c uses
// GPU_MEM_FRAMES for its growing vertex store instead, because a busy HUD
// can exceed one ring section.
gpu_addr gpu_frame_alloc(u64 size, u32 align);
```

Suballocation is user-side address arithmetic; `gpu_addr + offset` is
always valid within one allocation. Every allocation requires a non-empty,
specific debug `name`; the backend exposes it to GPU capture and debugging
tools (for example, as an `MTLBuffer` label or a DirectX 12 object name).

### Textures and samplers

```c
// Returns a bindless heap index (plain u32); 0 is invalid. The index is
// plain data: store it in structs, arrays, or GPU memory. name is required
// and labels the texture in frame captures, like the gpu_malloc name.
u32  gpu_texture_create(i32 width, i32 height, i32 depth_or_layers,
                        i32 format, u32 usage, i32 mip_count, i32 kind,
                        const char *name);
u32  gpu_texture_create_msaa(i32 width, i32 height, i32 format,
                             i32 sample_count, const char *name);
void gpu_texture_upload(u32 tex, i32 mip, i32 layer,
                        const void *data, u64 size);
void gpu_texture_destroy(u32 tex);

u32  gpu_sampler_create(i32 min_filter, i32 mag_filter, i32 mip_filter,
                        i32 wrap_u, i32 wrap_v, i32 wrap_w,
                        i32 compare_func, i32 max_anisotropy);
void gpu_sampler_destroy(u32 smp);
```

`usage` uses read/write/render-target bits; storage (UAV) access uses
the same index. A texture declared with only the render-target bit is transient:
its contents cannot be loaded or read after the pass, and the backend defaults
its store action to `dontcare`. Tile-based backends use memoryless storage for
such attachments when the device supports it. Add the read or write bit when
the rendered contents must survive the pass. Samplers come from a small global
heap — the article's observation that real programs need a handful.

### Shaders and render state

Shader creation is the most expensive thing a launch does, so it is cached at
two levels. Within a run, identical source compiles once: the transpiler emits
one self-contained source per entry, so passes sharing a stage fn (four bloom
passes over one vertex fn) hand the backend the same text repeatedly. Across
runs, the Metal backend keeps a per-shader `MTLBinaryArchive` of the pipeline
states the shader has been drawn with, stored through `storage`'s blob cache
under the entry-point names and a content hash of the source.

Both keys are derived inside `gpu_shader_*_create` rather than asked of the
caller, so every call site is cached without changing. The name comes from the
entry points and the hash from the source text, which means an edited shader fn
misses and recompiles instead of loading a stale binary.

Caching the archive rather than a compiled library is forced by the platform:
Metal cannot serialize a library it compiled from source, and the offline metal
compiler does not exist on iOS or visionOS. So the source is still compiled
every launch and what a warm launch skips is turning those functions into
pipeline states. The archive is consulted only the first time a shader meets a
given render state - Metal serves later repeats from its own in-process cache
faster than an archive lookup does, and a shader whose state changes between
draws asks thousands of times per second.

A cache miss is never an error. Storage that is unavailable, an archive written
by a different OS or GPU, and a device that cannot serialize archives all fall
back to compiling, which is what the program did before any of this existed.

```c
// shader = compiled program (vertex+fragment, or compute); state = immutable
// render-state key (NOT a PSO). Both plain u32 ids, 0 invalid.
u32  gpu_shader_graphics_create(const char *vs_src, const char *fs_src,
                                const char *vs_entry, const char *fs_entry);
u32  gpu_shader_compute_create(const char *src, const char *entry);
void gpu_shader_destroy(u32 shader);

// Cheap, value-cached: equal arguments return the same id. No shader, no
// vertex layout, no attachment formats — those come from the bound shader
// and the active pass. The backend hashes (shader, state, pass formats)
// into its internal PSO cache on first use.
u32 gpu_state_create(i32 primitive_type, i32 cull_mode, i32 face_winding,
                     i32 depth_compare, ns_bool depth_write,
                     i32 blend_preset,   // off / alpha / premultiplied / additive
                     u32 color_mask);
```

No `gpu_pipeline`, no `gpu_binding`, no `gpu_mesh`, no vertex layout tables.

### Stencil

```c
// The same state with a stencil test: a fragment passes where
// `reference compare stored` holds and then applies pass_op to the stored
// value; a failing fragment keeps it. Value-cached like gpu_state_create.
u32  gpu_state_stencil(u32 state, i32 compare, i32 pass_op); // gpu_compare_func, gpu_stencil_op
void gpu_set_stencil_ref(u32 ref);                           // 8-bit reference
```

Every state `gpu_state_create` returns has the stencil off; it is the same
state as `gpu_state_stencil(state, COMPARE_ALWAYS, STENCIL_OP_KEEP)`. Masks
are full (`0xff`) for reading and writing, and front and back faces share
one test.

The stencil buffer belongs to the screen pass. Metal, Vulkan, DX12
(`DXGI_FORMAT_D24_UNORM_S8_UINT`), and WebGPU each keep a depth-stencil target
the size of the drawable (8-bit stencil), whose stencil is cleared to 0 by the
frame's first screen pass and loaded by every later screen pass of the frame.
`gpu_pass_begin` targets and visionOS immersive eye targets do not have a
stencil plane yet. On Metal the test lives in the depth-stencil state rather
than the pipeline, so switching between stencil variants of one state never
compiles a pipeline.

### Screen depth

```c
void gpu_screen_pass_begin_depth(const char *label, f64 r, f64 g, f64 b, f64 a, f64 depth_clear);
```

A plain `gpu_screen_pass_begin` never tests or writes depth, whatever the
state asks for. `gpu_screen_pass_begin_depth` is the same screen pass with
the screen depth buffer under test: each state's depth compare and depth
write apply. The frame's first depth screen pass clears that depth to
`depth_clear`; later screen passes keep it. That is how 3D layers in
separate passes occlude one another: a hand drawn with a depth-writing state
in one depth screen pass hides the part of a `ui` panel (`ui_set_panel`)
behind it in the next. In a visionOS immersive frame both entry points
attach the compositor's eye depth, as before.

### Passes

```c
// Attachments are texture indices; 0 = unused. No pass objects. load_flags
// packs a gpu_load_action (clear/load/dontcare) per attachment
// (GPU_PASS_COLOR0_SHIFT .. GPU_PASS_DEPTH_SHIFT).
//
// label states what the pass does and is required, like the gpu_malloc name.
void gpu_pass_begin(const char *label,
                    u32 color0, u32 color1, u32 color2, u32 color3,
                    u32 depth, u32 load_flags,
                    f64 r, f64 g, f64 b, f64 a, f64 depth_clear);
void gpu_pass_begin_msaa(const char *label,
                         u32 color_msaa, u32 color_resolve, u32 depth_msaa,
                         u32 load_flags,
                         f64 r, f64 g, f64 b, f64 a, f64 depth_clear);
void gpu_screen_pass_begin(const char *label, f64 r, f64 g, f64 b, f64 a);
void gpu_pass_end(void);

void gpu_set_viewport(i32 x, i32 y, i32 w, i32 h);
void gpu_set_scissor(i32 x, i32 y, i32 w, i32 h);
```

### Multisample anti-aliasing (MSAA) on tile GPUs

```c
u32  gpu_texture_create_msaa(i32 width, i32 height, i32 format,
                             i32 sample_count, const char *name);
void gpu_pass_begin_msaa(const char *label,
                         u32 color_msaa, u32 color_resolve, u32 depth_msaa,
                         u32 load_flags,
                         f64 r, f64 g, f64 b, f64 a, f64 depth_clear);
```

On mobile and Apple Silicon tile-based GPUs (TBDR) as well as WebGPU, MSAA is
nearly free in memory bandwidth only when configured properly:

1. **Transient/memoryless attachments with in-tile resolve.**
   `gpu_texture_create_msaa` creates a render-target-only multisampled attachment
   (`RENDER_ATTACHMENT` only in WebGPU, `MTLStorageModeMemoryless` on Apple tile
   GPUs, `VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT` + lazily allocated memory in
   Vulkan). `gpu_pass_begin_msaa` binds the multisampled color (and optional
   multisampled depth) attachment, resolves in-tile into single-sample
   `color_resolve` (`resolveTarget` / `MTLStoreActionMultisampleResolve` /
   `VK_RESOLVE_MODE_AVERAGE_BIT`), and sets store action to discard/don't-care on
   all multisampled attachments so 4× sample buffers never leave on-chip tile
   memory or consume DRAM bandwidth.
2. **4× MSAA as the portable count.** WebGPU supports only `sample_count` 1 and
   4, so portable code should request 4× MSAA and fall back cleanly if creation
   returns `0`.
3. **Half-resolution + 4× MSAA on mobile.** For dense sub-pixel geometry (such
   as grass blades), running an offscreen pass at half resolution with 4× MSAA
   yields full-resolution edge coverage samples (`(w/2) × (h/2) × 4 = w × h`) at
   one quarter of the fragment-shader invocations and zero extra DRAM writeback —
   avoiding the heavy tile-split and fillrate cost of 4× MSAA on a full-res
   target.
4. **Pixel-rate shading, no `discard`, and clamped varyings.** Keep fragment
   shaders evaluating at pixel rate (not per-sample) and keep steady-state opaque
   geometry free of `discard` so TBDR Early-Z and Hidden Surface Removal stay
   active. When MSAA evaluates a fragment shader at the pixel center of a pixel
   whose triangle only covers off-center subsamples, interpolated attributes can
   extrapolate outside vertex bounds; clamp interpolated varyings (UVs, edge
   coordinates, weights, roughness) before shading.

### Immersive frames

On visionOS, while `view_immersive_eye() >= 0`, `gpu_screen_pass_begin`
targets the current eye of the Compositor Services drawable. It has a color
texture and a depth texture, and the first screen pass of each eye clears the
depth to `0.0`. The compositor uses reverse Z (1 is near, 0 is infinitely
far), and it reads that depth as well as the color. **Any pixel whose depth
is still 0 when the frame is submitted counts as empty: the compositor drops
it and the player sees black, whatever color was written there.** Depth also
drives reprojection when the head moves, so it should be the real depth of
the surface wherever the application knows it.

Geometry drawn with a depth-writing state already does this. The trap is a
full-screen triangle that computes color in the fragment shader (raymarched
scenes, tonemap or composite passes, skies, backgrounds). Without depth
output its whole area stays at 0 and only the overlay remains visible. For
those passes:

- Return a struct with a trailing `depth: f32` field from the fragment
  (`struct out { color0: float4, depth: f32 }`). The transpiler lowers it
  to the hardware fragment depth.
- Draw with a state that writes depth, for example
  `gpu_state_create(..., GPU_COMPARE_ALWAYS, true, ...)`. The window screen
  pass has no depth attachment, where depth write is ignored, but keep a
  float4-only fragment for the window pass rather than writing depth into
  a pass without a depth target.
- Derive depth from the eye projection `view_immersive_value(16 .. 31)`
  (column-major): for a surface at view-space distance `z` along the eye's
  forward axis, `depth = P[3][2] / z - P[2][2]`, that is
  `view_immersive_value(30) / z - view_immersive_value(26)`. Clamp it to
  `(0, 1]`.
- Give sky, space and any pixel with no surface a small positive far depth
  (for example `0.000001`, or the depth of the far fog distance). Never
  leave them at 0.
- A pass that only clears and draws nothing also leaves depth at 0, so it
  shows black in immersion.

The `ui` overlay already writes depth for what it draws. Transparent overlay
regions write nothing and show the scene behind them.

### Binding and drawing

```c
void gpu_set_shader(u32 shader);
void gpu_set_state(u32 state);

// The single root argument. Either point at GPU memory you manage...
void gpu_set_root(gpu_addr args);
// ...or copy a small struct into the frame ring and point at that.
void gpu_set_root_data(const void *data, u64 size);

// Portable storage slots used by the current shader subset. The active
// platform's zero-based slot count is reported by gpu_storage_slot_count();
// shader creation fails when source refers to a slot outside that range.
void gpu_set_storage(gpu_addr addr);
void gpu_set_storage_at(i32 index, gpu_addr addr);

// Low-level ABI for ns_texture_table, up to GPU_TEXTURE_TABLE_SIZE (16)
// entries. Bind the declared count. An empty entry uses the first valid
// texture. The SDK UI binds its atlas and images via the ns_shader root
// texture slots instead.
void gpu_set_texture_table(const u32 *textures, u32 count);

void gpu_draw_vertices(i32 vertex_base, i32 vertex_count, i32 instance_count);
void gpu_draw_indexed(gpu_addr indices, i32 index_type,
                      i32 index_count, i32 instance_count, i32 base_vertex);

// GPU-driven: argument structs read from GPU memory (GPU_CAP_INDIRECT_DRAW).
void gpu_draw_indirect(gpu_addr args, i32 draw_count, i32 stride);
void gpu_draw_indexed_indirect(gpu_addr indices, i32 index_type, gpu_addr args,
                               i32 draw_count, i32 stride);
void gpu_dispatch(const char *label, i32 x, i32 y, i32 z);
void gpu_dispatch_indirect(const char *label, gpu_addr args);
```

`gpu_draw_indexed_indirect` binds a `GPU_INDEX_UINT16` or `GPU_INDEX_UINT32`
index buffer and reads five 32-bit words per command from `args`. The words
are the index count, instance count, first index, signed base vertex and
first instance. Use zero for the first instance for portable WebGPU draws.
A stride of zero selects 20 bytes. An explicit stride must be a multiple of
four and at least 20 bytes. Both addresses may include byte offsets and use
the current frame's storage. The vertex shader receives the indexed vertex
through `shader_vertex_id()`.

Compute uses `gpu_set_shader(compute)`, `gpu_set_root*` or storage bindings,
and a labeled `gpu_dispatch`. The three arguments are logical invocation
extents, for example `gpu_dispatch("filter image", width, height, 1)`. Any
nonpositive dimension skips the dispatch. Backends may pad to full workgroups,
so the kernel must reject out-of-range invocation IDs before accessing its
resources. Generated WGSL uses `8 × 8 × 1` groups.
Browser code that used to divide the extent into workgroups before calling
`gpu_dispatch` now passes the extent directly. Indirect dispatch arguments
still contain workgroup counts.

**Workgroup storage and synchronization.** A Nanoscript compute entry can
read its lane coordinates with `shader_local_id_x/y/z()` and its group
coordinates with `shader_workgroup_id_x/y/z()`. A compute entry using these
intrinsics, shared memory, or a barrier uses full `8 × 8 × 1` groups on Metal
and WebGPU, including edge groups. Its global ID is the workgroup ID times the
group size plus the local ID.

Each group owns a 256-element `f32` scratch array accessed with
`shader_shared_f32(index)` and `shader_shared_store_f32(index, value)`. Indices
must stay in bounds and reads require a preceding write by the same lane or
by a lane synchronized through `shader_workgroup_barrier()`. The barrier
waits for every lane in the group and makes prior shared writes visible
within that group.

Every lane must reach the same barrier calls in the same order. For partial
groups, conditionally load input or use the reduction identity for padded
lanes, then let all lanes reach the barrier. A guard that returns some lanes
before a barrier is invalid. `ns check` reports nonuniform barrier sites and
calls to helpers that contain barriers. The check proves uniformity for
literals, workgroup IDs, uniform root reads, immutable local expressions, and
range loops with uniform bounds. It conservatively treats mutable local values
and arbitrary helper results as unknown. The shader compiler applies the same
rule when emitting source.

Use `shader_host_workgroup(fn, group_x, group_y, group_z)` to execute an entire
group with host buffers already bound. Pass a named, zero-argument compute
function returning `void`. Both the AST interpreter and the NSCPU runtime
support this API. NSCPU runs each lane up to the next barrier and saves its
registers and call stack. It resumes the lanes when all 64 reach the same
barrier. The call returns `false` if lanes disagree or a lane exits early
while others wait. Each group gets a fresh shared array.
The `test/compute_parity` fixture compares CPU, Metal, and WebGPU against
independent scalar references. Its row-wise `f32` softmax reuses the workgroup
reduction for the row maximum and the sum of shifted exponentials. One group
handles each row and its lanes stride over columns. The tiled `f32` matrix
multiply stages two `8 × 8` input tiles in shared memory and zero-fills elements
past the logical shape. Both kernels accept row strides in elements and keep
output padding intact. The tests compare results with a serial `f64` reference
using an absolute tolerance of `2e-6` plus `2e-5 × abs(expected)`.

**Packed `f16`, `bf16`, and `fp4` inputs.** Import `std` and call
`f32_to_f16_bits` or `f32_to_bf16_bits` to round an `f32` to the low 16 bits
of a `u32`, or cast `value as fp4` and call `fp4_pack_u32` to pack 8 E2M1
values per `u32` word.
Narrowing `f16`/`bf16` rounds to nearest, ties to even. It preserves the signs of zero and
infinity, allows subnormals, and rounds overflow to signed infinity. NaNs
encode as the quiet NaN `0x7e00` (binary16) or `0x7fc0` (bfloat16).
`f16_bits_to_f32` and `bf16_bits_to_f32` widen the low 16 bits exactly for
non-NaNs and return the canonical quiet `f32` NaN for NaN codes.
`fp4` uses E2M1 (nearest, ties to even, preserving signed zero, saturating
overflow and infinities to ±6, and mapping NaN to +6); `fp4_unpack_u32`
restores packed words on the host.

For `f16`/`bf16`, upload a `[u32]` with two elements per 32-bit word: the even element goes in
bits 0–15 and the odd element in bits 16–31. For `fp4`, upload a `[u32]` with eight elements per
32-bit word in little-endian nibble order (`index & 7` at bits `4 * (index & 7)..+3`). Round a
partial trailing word up to a full `u32` and zero unused high bits. Row strides and the index
passed to `shader_buffer_f16`, `shader_buffer_bf16`, or `shader_buffer_fp4` count logical
elements, so an odd or unaligned stride works directly. The shader loads widen to `f32`,
including binary16 subnormals and signed zero. NaN payloads in raw `f16`/`bf16` GPU inputs are
implementation-dependent. Shader functions also support `fp4` values, `as fp4`/`as f32` casts,
`fp4_bits`, and `fp4_from_bits` directly. Bind the same packed words on the CPU with
`shader_host_buffer_u32`.

Metal uses native half decoding. WebGPU enables the native decoder when the
adapter advertises `shader-f16`, and otherwise uses core WGSL's
`unpack2x16float`. `GPU_CAP_NATIVE_F16` reports native decoding capability.
Bfloat16 and E2M1 `fp4` widen by bit operations. These choices leave the buffer layout and
the caller's input format intact. The tiled matmul uses `f32` shared tiles,
multiplication, accumulation, and output across the variants.

Run the measured comparison with
`nsc run bench/ml/run.ns --chrome <Chrome-executable>`. It collects medians
after three warmup rounds, rotates variant order, and records raw samples
under `bin/matmul-bench/results.json`. Metal uses GPU command-buffer timestamps
for a compute-only submission. WebGPU uses compute-pass timestamp queries
when the adapter supports them. End-to-end wall time starts from prepacked
host inputs and includes upload, dispatch, and a full output copy back to the
host. Input generation, packing, buffer allocation, and pipeline compilation
happen before timing.

**Sampled textures.** The first two root words in the SDK UI select the
font atlas and the RGBA image. `lib/shaders/src/ui_draw.ns` samples them
through `shader_sample_texture_grad` and `shader_sample_mask_grad`. Take
fragment derivatives before branching on a per-primitive value. The four
fragments of a 2×2 quad can belong to different primitives.

The low-level `gpu_set_texture_table` ABI reserves 16 entries at fragment
texture slots 3–18 on Metal, descriptor binding 5 on Vulkan and SRVs 3–18 on
DX12. WebGPU ignores this binding. Use the shared texture and mask intrinsics
for portable project shaders.

**Compute shaders on DX12.** Call `gpu_request_default_device()` to run
compute passes without a window. A later `gpu_request_device(v)` attaches
the window to the same device and preserves buffers and pipelines.
Screen passes require an attached window.
Pass a typed entry to `gpu_shader_compute`.
`ns_shader` emits HLSL for DX12 and the corresponding language on the other
backends. The example below scales a 2D array of floats. Set root words
0–2 to width, height and scale as `f32`, bind input and output to storage
slots 0 and 1 and dispatch the width and height with depth 1.

```ns
use shader

fn cs_scale() void {
    let x = shader_global_id_x()
    let y = shader_global_id_y()
    let width = shader_root_f32(0) as i32
    let height = shader_root_f32(1) as i32
    if x >= width || y >= height { return }
    let i = y * width + x
    kernel_buffer_store_f32(1, i, shader_buffer_f32(0, i) * shader_root_f32(2))
}
```

For storage buffers, read with `shader_buffer_f32` or `shader_buffer_i32`
and write with `kernel_buffer_store_f32` or `kernel_buffer_store_i32`.
The earlier `shader_buffer_store_*` spellings remain compatible. The GPU API
specifies the stage explicitly, so the function passed to `gpu_shader_compute`
can have any valid name.

The DX12 backend compiles generated compute stages with `D3DCompile` and
the `cs_5_1` profile. The following bindings are useful when inspecting a
capture.

- `b2` carries the root block. For compute texture operations, words 0–2
  select the read, write and secondary write textures respectively.
- `t0` selects the read texture or shadow map. `t1` and `t2` select the
  sampled texture and mask. `u1` and `u15` hold the two writable textures.
- `gpu_set_storage_at(slot, ...)` binds byte-addressed storage at `u3`
  through `u18`. Read-only slot 0 can use the root SRV at `t19`.
- `s0`, `s1` and `s2` are comparison, linear and nearest clamp samplers.
- `gpu_dispatch` rounds each grid dimension up to the workgroup size
  declared by the generated entry. DX12 uses one row for kernels that
  read only the global X coordinate, so one-dimensional atomics run once
  per index. Multidimensional kernels and kernels that use workgroup
  intrinsics retain the standard `8 × 8 × 1` group.

**Depth state and Metal PSOs.** Metal keeps depth compare and depth write in
the depth-stencil state, so render states that differ only there share one
pipeline. Changing between them between draws does not rebuild the PSO.

### Pass labels

The default depth convention is reverse-Z: near 1, far and clear 0. `gpu`
names it: pass `GPU_DEPTH_CLEAR` as a pass's `depth_clear`, and give a
depth-tested state `GPU_COMPARE_NEARER` (`GPU_COMPARE_GREATER`) or, where a
draw may land on an already-written depth such as a background at the far
plane, `GPU_COMPARE_NEARER_EQUAL`. Pass clear values and state comparisons
are explicit; the backend does not invert them.

`simd` carries the projection side, in plain ns that shader fns may call:

```ns
// NDC (x, y) `distance` in front of the eye; the far plane at infinity
let clip = reverse_z_clip(x, y, distance, near)
// the same with a far plane, and the clip z alone
let finite = reverse_z_clip_finite(x, y, distance, near, far)
let z = reverse_z_clip_depth_finite(distance, near, far)
// depth after the divide: 1 at near, toward 0 far away
let depth = reverse_z_depth(distance, near)
// right-handed matrices (the eye looks down -z), column-major
let proj = mat4_perspective_reverse_z(tan_half_fov_y, aspect, near, far)
let sky = mat4_perspective_reverse_z_infinite(tan_half_fov_y, aspect, near)
mat4_write(words, 0, proj) // 16 floats for a root block or ui_set_panel
```

UI panel matrices and `shader_sample_shadow` use the same convention; shadow receiver
bias is positive and PCSS blockers have larger depths than their receivers.
Existing forward-Z callers must update their projection and bias when using
these default UI/shadow helpers.

`GPU_PIXELFORMAT_R16F` is a single-channel half-float colour target, suitable
for raw shadow blocker depth. `GPU_PIXELFORMAT_DEPTH16` is single-channel
16-bit normalized depth (Metal Depth16Unorm, Vulkan D16_UNORM), suitable for
orthographic comparison maps; it is not a half-float depth format. Keep
`GPU_PIXELFORMAT_DEPTH` (32-bit float) for perspective reverse-Z depth.
MTKView does not allocate a depth attachment: explicit GPU screen passes own
their depth/stencil target.

Every pass names what it does: `"shadow depth"`, `"bloom downsample"`,
`"terrain raycast"`. The label becomes the command encoder name, so a Metal or
RenderDoc frame capture lists the frame as the render graph the program
actually submits instead of a column of anonymous passes. Name the work, not
the API call (`"g-buffer"`, not `"pass 3"`), and keep the name stable across
frames so captures stay comparable. An empty label degrades to a generic
placeholder rather than dropping the pass.

Compute texture intrinsics bind the read texture from root word 0, the primary
writable texture from word 1, and the optional RGBA8 secondary writable texture
from word 2. `shader_write_texture_secondary` lets one invocation emit an
auxiliary target without a second dispatch.

### Synchronization

```c
// Implicit default: passes and dispatches execute in submission order with a
// full barrier between passes. Correct everywhere, optimal almost everywhere.

// Split barriers for overlap, after the article's futex design: a signal
// writes `value` to a GPU address when preceding work completes; a wait
// blocks subsequent work until the address holds `value`. On tiers without
// GPU_CAP_ASYNC_COMPUTE these degrade to the implicit global barrier.
void gpu_signal_after(gpu_addr addr, u64 value);
void gpu_wait_before(gpu_addr addr, u64 value);
```

## Shader ABI

Write all project and SDK shaders as typed Nanoscript functions. Use `ns_shader`
through `lib/shader.ns` and `lib/gpu.ns` to generate complete backend modules
at build time or at runtime. Keep project code free of handwritten backend
source and string concatenation. Entry points follow stage naming (`vs_*`,
`fs_*`, `ps_*`, `cs_*`) or explicit stage selection through
`shader_transpile_stage(f, target, stage)`.

The SDK builds its native UI, focus blur, browser UI, mipmap and WebXR
stages from `lib/shaders/src/*.ns`. Run `make sdk-shaders` to regenerate
`lib/include/ns_sdk_shaders.generated.h` and the three
`lib/wasm/*_shaders.generated.js` modules. The normal SDK build does this
automatically using the host `ns` interpreter. Edit the typed sources and
keep generated files out of version control. Run
`bin/nsc run --cpu test/project_shaders_test.ns` to check for embedded backend code.

`pack_f16x2(value: float2)` packs two binary16 values into a `u32` with
`x` in the low half. `unpack_f16x2(word: u32)` returns a `float2`. Both
functions live in `lib/simd.ns` and have CPU and shader implementations.

For WebGPU multisampling, prefix the shared vertex output and fragment input
struct name with `centroid_` to interpolate floating-point fields inside
covered samples. Integer fields retain flat interpolation and `position`
keeps its built-in meaning.

- **Targets:** `"msl"` (Metal), `"glsl"` (Vulkan GLSL 450), `"hlsl"` (DirectX 12
  SM 5.1), and `"wgsl"` (WebGPU). The explicit `"gles"` profile emits GLSL ES
  3.00 for WebGL2 graphics with a sampled 2D texture. The WebXR fallback
  and GPU mipmap passes share the same `vs_blit` and `fs_blit` functions.
- **Builtins & resources:** shaders access stage inputs and bound resources
  through `lib/shader.ns` intrinsics — `shader_vertex_id()`,
  `shader_instance_id()`, `shader_root_f32()` (and typed root readers),
  `shader_buffer_*` for storage buffers, and `shader_sample_texture*` for
  sampled textures. `shader_texture_size()` returns the base width and height
  as a `float2`. `shader_sample_texture_grad(uv, dx, dy)` and
  `shader_sample_mask_grad(uv, dx, dy)` take explicit UV derivatives so a
  fragment can compute them before entering a non-uniform branch.
- **Root data:** pass CPU-packed bytes to the active draw/dispatch with
  `gpu_set_root_data(data: [any], size: u64)` or bind a GPU buffer directly with
  `gpu_set_root(addr)`.
- **Additional helpers:** `gpu_pass_begin_layer` targets a specific slice/layer
  of an array/cube texture, `gpu_texture_load_cooked` uploads cooked `.nstex`
  compressed textures directly, and `gpu_pixel_format_*` computes layout sizes.

## ns surface (`lib/gpu.ns`)

The declarations in `lib/gpu.ns` mirror the C
surface one-to-one with FFI-safe scalars: addresses are `u64`, texture /
sampler / shader / state ids are `u32`, and bulk data crosses the boundary
as `[any]` plus a byte size. `gpu_addr_host` stays C-only — a raw host
pointer has no useful ns representation. Constants for capability bits,
memory flags, blend presets, load actions, and texture kinds sit alongside.

### Rich resource handles

On top of the raw ids, `lib/gpu.ns` defines CPU-side handle structs that
keep the id (`resource_id`, 0 = invalid) together with the description the
resource was created from. The structs never cross the FFI — only ids and
addresses do — so the metadata is free, exact, and available headless:

```ns
struct gpu_texture      { resource_id, width, height, depth_or_layers, format, usage, mip_count, kind }
struct gpu_sampler      { resource_id, min/mag/mip filters, wraps, compare_func, max_anisotropy }
struct gpu_shader       { resource_id, compute, target, vertex_entry, fragment_entry }
struct gpu_render_state { resource_id, primitive, cull, winding, depth, blend, mask }
struct gpu_memory       { addr, size, flags }
```

What the metadata buys on the CPU side:

- `gpu_texture_bytes(tex)` sizes uploads from format and extent
  (`gpu_pixel_format_*` layout math is declared to ns for this), and
  `gpu_texture_update_all(tex, data)` uploads a full mip-0 slice with no
  caller-side size bookkeeping.
- `gpu_memory_write/read/at` bounds-check offsets against the allocation's
  extent before an address ever reaches the backend.
- `gpu_pass_begin_target(label, color, depth, ...)` targets rich handles and sets
  the viewport from the color attachment's size.
- `gpu_render_state_new` round-trips the same value-cached id as the raw
  call while keeping every field readable.

Constructors are `gpu_texture_new(..., name)`/`gpu_texture_new_2d(..., name)`/`gpu_texture_none`,
`gpu_sampler_new`, `gpu_render_state_new`, `gpu_memory_alloc(size, flags, name)`; teardown is
`gpu_*_release`/`gpu_memory_free`; binding is `gpu_shader_bind` /
`gpu_render_state_bind`.

Two sugar fns wrap the `shader` transpiler and create persistent shader values:

```ns
// Transpile ns fns for the active backend. The result
// carries no vertex layout or attachment formats and can be drawn with any
// state in any pass; the compute variant returns a persistent shader for
// gpu_dispatch. The returned gpu_shader records target and entry names.
fn gpu_shader_graphics(vs: any, fs: any) gpu_shader
fn gpu_shader_compute(f: any) gpu_shader
```

Example frame:

```ns
// Per-frame uniforms go through the ring; CPU-written vertex data is framed.
let vertices = gpu_frame_write(sprite_bytes, sprite_bytes.len as u64)
// Pack root_bytes ([u8]) with vertices, view_size, g_atlas, g_linear.
gpu_screen_pass_begin("sprites", 0.1, 0.1, 0.1, 1.0)
gpu_set_shader(g_shader)
gpu_set_state(g_alpha_blend)
gpu_set_root_data(root_bytes, root_bytes.len as u64)
gpu_draw_indexed(g_indices, GPU_INDEX_UINT32, index_count, 1, 0)
gpu_pass_end()
gpu_commit()
```

And a compute-fed indirect draw:

```ns
gpu_set_shader(g_cull_compute)
gpu_set_root_data(cull_args_bytes, cull_args_bytes.len as u64)
gpu_dispatch("instance cull", instance_count, 1, 1)  // writes draw args + count

gpu_screen_pass_begin("scene", 0.0, 0.0, 0.0, 1.0)
gpu_set_shader(g_scene_shader)
gpu_set_state(g_opaque)
gpu_set_root(g_scene_args)                       // resides in GPU memory
gpu_draw_indirect(g_indirect_args, max_draws, 16)
gpu_pass_end()
```

## Backend notes

- **Metal (first target).** `gpu_malloc` uses persistently mapped shared
  `MTLBuffer` allocations behind portable virtual addresses. Root and storage
  addresses bind the corresponding buffer plus offset; texture ids in the root
  select resources for the current shader. Render pipelines are compiled from
  (shader, state, pass formats), and Metal's tracked resources provide the
  default ordering model. Windowed devices present with display sync and three
  swap drawables by default, with up to three command buffers in flight.
- **DX12 (`lib/src/gpu.dx12.c`).** Compiles HLSL shaders with `D3DCompile`
  using optimization level 3 and Shader Model 5.1 profiles (`vs_5_1`, `ps_5_1`, `cs_5_1`) against a
  fixed root signature (`b0`/`b2` root CBVs, `t0..t18` textures, `u1`/`u15`
  storage textures, `t19` for read-only storage slot 0, `u3..u18` for raw writable storage slots, and
  `s0..s2` static samplers). Supports graphics, compute, indirect
  draw/dispatch, and a `DXGI_FORMAT_D24_UNORM_S8_UINT` screen depth-stencil
  target. The flip-discard swap chain presents at the display interval with
  three back buffers; per-buffer fences only stall when the CPU catches the
  buffer still owned by the GPU.
- **Vulkan (Linux, `lib/src/gpu.vulkan.c`).** Uses Wayland via `view` and
  Vulkan for rendering and compute, loading SPIR-V 1.5 emitted directly by
  `ns_shader` and `nsc` with no `shaderc` dependency.
- **WebGPU (`target = "wasm"`).** Portable browser tier: pooled buffers in
  bind group 0, root struct in a uniform slot, textures patched into bind group
  1 per draw using the transpiler's root reflection. Supports compute storage
  textures and requests the optional `texture-formats-tier1` feature for
  `R11G11B10F`, falling back internally to `RGBA16F` when unavailable. No
  indirect-count draws; `gpu_draw_indirect` loops on the CPU or degrades to
  `draw_count` fixed submissions. Caps report no raw pointers and no async
  compute. The generated `ns-wasm.js` middleware requests the adapter/device,
  configures the full-page canvas, and maps GPU imports to WebGPU resources and
  command passes. Build-time WGSL and vertex reflection come from the Wasm
  `ns.shaders` custom section, so the browser never compiles Nanoscript source.
  `view_create` returns the canvas-backed `ref view` passed to the unchanged
  typed `gpu_request_device(v: ref view)` API.

## MetalFX upscaling and frame interpolation

The Metal backend exposes three optional effects through the same scalar-ID API:

| Kind | Purpose | Minimum Apple OS |
| --- | --- | --- |
| `GPU_FX_SPATIAL` | Upscale linear HDR color without history | macOS 13 / iOS 16 |
| `GPU_FX_TEMPORAL` | Temporal antialiasing and upscaling | macOS 13 / iOS 16 |
| `GPU_FX_FRAME_INTERPOLATION` | Generate a midpoint between consecutive real frames | macOS 26 / iOS 26 |

Always query `gpu_fx_supported(kind)` on the active device. OS version alone
is insufficient. Vulkan, DX12, the browser, visionOS, an old Apple SDK, and
headless execution without a device return false; create returns 0 and encode
returns false. MetalFX is dynamically loaded by the GPU feature library, so
it adds no mandatory framework dependency to `bin/ns` or generated projects.

`gpu_fx_create(kind, color, depth, motion, output)` uses texture dimensions and
formats as its immutable configuration. Spatial scaling ignores depth and
motion (pass 0). Inputs need `GPU_TEXTURE_USAGE_READ`; rendered inputs also need
`GPU_TEXTURE_USAGE_RENDER_TARGET`. Outputs should use `READ | WRITE |
RENDER_TARGET`: Metal allocates shader-writable textures in private storage,
which MetalFX requires for outputs. Resource creation checks the actual texture
usage requested by each effect. Single-sample 2D textures only. RGBA16F is a
portable HDR choice; spatial scaling also accepts the scene's RG11B10F input
when supported by the device. Motion is RG16F or RG32F. Depth is floating-point
reverse-Z (Depth32F or R32F); transient or memoryless depth is unsuitable.

For temporal scaling, color, motion and depth have the same dimensions. Output
is at least as large as input. For frame interpolation, both color frames are
at output resolution, and depth/motion can have lower matching dimensions.
Each successful creation owns persistent MetalFX state; reuse it across frames
and destroy it with `gpu_fx_destroy(effect)` on a resize or shutdown. A destroyed
handle never becomes valid when another effect is allocated.

```ns
let effect = gpu_fx_create(GPU_FX_SPATIAL, scene, 0u, 0u, full_resolution)
let frame = gpu_fx_frame_default()
// End the scene render pass first. MetalFX records into the frame's existing
// command buffer, before the pass that samples its output.
if effect != 0u && gpu_fx_encode(effect, scene, 0u, 0u, 0u, full_resolution, ref frame) {
    // Composite full_resolution, then render UI at display resolution.
}
```

`gpu_fx_frame` is a concrete 40-byte FFI record. `jitter_x/y` are subpixel
projection jitter in input pixel units. Motion vectors point from the current
pixel to its previous location, with the origin at the top left: an object
moving 10 pixels right/down needs (-10,-10). `motion_scale_x/y` converts stored
vectors to pixel units; use input width/height for normalized UV displacement.
Motion must describe camera motion and animated objects, exclude projection
jitter, and correspond to the depth buffer. Zero motion is correct only for
stationary pixels. Both temporal effects use reverse-Z. Set `reset = 1` on cuts,
teleports and history discontinuities; a new effect resets its first encode
automatically. Temporal scaling uses automatic exposure and preExposure 1.

For interpolation, also supply positive `delta_time` in seconds, positive camera
`near_plane`, finite `far_plane > near_plane`, vertical `field_of_view` in degrees,
and `aspect_ratio`. `previous` must be a distinct texture containing the color
from the previous successful interpolation call; current/previous color may
alternate between ping-pong textures. Inputs and outputs must not alias.

Encoding interpolation **does not present an additional frame**. It writes the
midpoint texture. The application must pace and present that midpoint followed
by the current real frame at separate display refreshes. Keep simulation/input
updates tied to real elapsed time and composite UI separately at display rate.
This requires frame buffering and introduces latency. Do not count generated
frames as simulation frames or enable interpolation by passing dummy motion.
An upscaler alone also does not recover detail that was never sampled; temporal
AA needs jittered rendering and correct motion to improve fine edge stability.

`test/gpu_fx_test.ns` checks all supported effects on a real GPU, samples their
output back into host memory, exercises history reset and stale handles, and
runs interpreted or as a native executable. Unsupported backends skip cleanly.
`test/gpu_fx_test.c` covers dispatch, FFI layout and unsupported backend fallback.

## Runtime Mipmaps and GPU Texture Compression

Procedural textures (PCG) can be rendered to an uncompressed mipmapped target,
downsampled on the GPU, and compressed directly into a device-native block format
without leaving the GPU:

```ns
let mips = gpu_texture_mip_count(size, size)
let scratch = gpu_texture_create(size, size, 1, GPU_PIXELFORMAT_RGBA8,
    GPU_TEXTURE_USAGE_READ | GPU_TEXTURE_USAGE_RENDER_TARGET, mips, GPU_TEXTURE_2D, "pcg scratch")
// render mip 0 into scratch ...
let compressed = gpu_texture_finalize_pcg(scratch, size, size, mips, 0, "pcg material")
```

Primitives (`lib/include/gpu.h`, `lib/gpu.ns`):

- `gpu_texture_format_supported(format)` queries whether the active device can sample `format` (including `GPU_PIXELFORMAT_BC1/BC3/BC4/BC5/BC7/ASTC_4X4`).
- `gpu_texture_generate_mipmaps(tex)` generates levels `1..mip_count-1` from level `0` using the backend's native mipmap path (`generateMipmapsForTexture:` on Metal, `vkCmdBlitImage` on Vulkan, linear fullscreen blit on DX12 and WebGPU).
- `gpu_texture_copy_from_buffer(tex, mip, layer, src, row_pitch, image_pitch)` copies pitch-aligned data from GPU memory straight into `(mip, layer)`.
- `gpu_texture_mip_count(width, height)` returns the full mip chain length (`>= 1`).
- `gpu_texture_best_compressed_format()` picks `BC7`, then `ASTC_4X4`, then `BC3`, or `GPU_PIXELFORMAT_NONE`.
- `gpu_texture_compress(src, width, height, mip_count, format, name)` compresses every mip level of `src` using Nano Script compute shaders (BC1, BC3, BC4, BC5, BC7 Mode 6 + Mode 5 with 4 rotations, and ASTC 4x4) into a 256-byte row-aligned, 512-byte mip-aligned GPU scratch buffer and blits it into a private compressed texture. Call `gpu_texture_compress_release_scratch()` once encoding is done to free the shared scratch buffer.
- `gpu_texture_compress_auto(...)` and `gpu_texture_finalize_pcg(...)` wrap format selection, mipmap generation, and compression into a single call.

Shaders sample explicit hardware mip levels with `shader_sample_texture_lod(uv, lod)` and `shader_sample_mask_lod(uv, lod)` (linear + mip filtering across MSL, GLSL, HLSL, and WGSL); compute shaders fetch exact mip texels with `shader_fetch_texture_mip(x, y, mip)`. `shader_sample_mask(uv)` keeps its nearest-filtered behaviour for existing G-buffer callers.

## Pipeline prewarming, caching, and profiling

Large 3D scenes can prewarm graphics and compute pipelines asynchronously
during initialization so WebGPU compiles pipelines in parallel with asset
loading and scene setup instead of blocking the first frame.

### Constants (`lib/gpu.ns`, `lib/include/gpu_const.h`)

- **Priority:** `GPU_PIPELINE_PRIORITY_HIGH` (`0`),
  `GPU_PIPELINE_PRIORITY_NORMAL` (`1`), `GPU_PIPELINE_PRIORITY_LOW` (`2`).
- **Task state:** `GPU_PIPELINE_STATE_INVALID` (`0`),
  `GPU_PIPELINE_STATE_PENDING` (`1`), `GPU_PIPELINE_STATE_COMPILING` (`2`),
  `GPU_PIPELINE_STATE_READY` (`3`), `GPU_PIPELINE_STATE_ERROR` (`4`).
- **Profile metrics:** `GPU_PROFILE_SHADER_MODULE_HITS` (`0`),
  `GPU_PROFILE_SHADER_MODULE_MISSES` (`1`), `GPU_PROFILE_PIPELINE_HITS` (`2`),
  `GPU_PROFILE_PIPELINE_MISSES` (`3`), `GPU_PROFILE_PROMISE_REUSES` (`4`),
  `GPU_PROFILE_SYNC_FALLBACKS` (`5`), `GPU_PROFILE_TOTAL_COMPILE_MS` (`6`),
  `GPU_PROFILE_WALL_COMPILE_MS` (`7`), `GPU_PROFILE_FIRST_USE_WAIT_MS` (`8`),
  `GPU_PROFILE_FIRST_FRAME_READY_MS` (`9`),
  `GPU_PROFILE_FIRST_FRAME_QUEUE_MS` (`10`),
  `GPU_PROFILE_CACHE_HIT_RATE` (`11`).

### API (`lib/gpu.ns`, `lib/include/gpu.h`)

```ns
fn gpu_pipeline_set_concurrency(max_concurrent: i32)
fn gpu_pipeline_prewarm_compute(shader: u32, priority: i32) u32
fn gpu_pipeline_prewarm_graphics(shader: u32, state: u32,
                                 color0_fmt: i32, color1_fmt: i32,
                                 color2_fmt: i32, color3_fmt: i32,
                                 depth_fmt: i32, sample_count: i32,
                                 priority: i32) u32
fn gpu_pipeline_prewarm_pass(shader: u32, state: u32,
                             color0: u32, color1: u32,
                             color2: u32, color3: u32,
                             depth: u32, priority: i32) u32
fn gpu_pipeline_prewarm_screen(shader: u32, state: u32,
                               depth_test: bool, priority: i32) u32

fn gpu_pipeline_status(handle: u32) i32
fn gpu_pipeline_is_ready(handle: u32) bool
fn gpu_pipeline_ready(min_priority: i32) bool
fn gpu_pipeline_total() i32
fn gpu_pipeline_completed() i32
fn gpu_pipeline_pending() i32
fn gpu_pipeline_failed() i32
fn gpu_pipeline_progress() f64
fn gpu_pipeline_error(handle: u32) str

fn gpu_pipeline_profile_enable(enabled: bool)
fn gpu_pipeline_profile_reset()
fn gpu_pipeline_profile_count() i32
fn gpu_pipeline_profile_name(index: i32) str
fn gpu_pipeline_profile_compile_ms(index: i32) f64
fn gpu_pipeline_profile_wait_ms(index: i32) f64
fn gpu_pipeline_profile_metric(metric: i32) f64
fn gpu_pipeline_profile_report() str
```

### Backend behavior

- **WebGPU (`target = "wasm"`):** Schedules `createRenderPipelineAsync` /
  `createComputePipelineAsync` on a priority queue bounded by
  `gpu_pipeline_set_concurrency` (default `clamp(floor(hardwareConcurrency * 0.75), 2, 8)`).
  Duplicate canonical pipeline descriptors reuse the cached pipeline or the
  in-flight `Promise` (`GPU_PROFILE_PROMISE_REUSES`), and deterministic labels
  enable browser-native shader caching across sessions. Failed tasks transition
  to `GPU_PIPELINE_STATE_ERROR` with diagnostics in `gpu_pipeline_error` so
  `gpu_pipeline_ready` never deadlocks. If a draw or dispatch runs before its
  async task finishes, the runtime falls back to synchronous creation, records
  `GPU_PROFILE_SYNC_FALLBACKS` and `GPU_PROFILE_FIRST_USE_WAIT_MS`, and marks
  the pending task ready.
- **Native backends (C `lib/src/gpu.c`):** Preserves API parity by recording
  prewarm handles as immediately `GPU_PIPELINE_STATE_READY`, reporting
  `gpu_pipeline_progress() == 1.0`, and returning a JSON stub from
  `gpu_pipeline_profile_report()`.

### WGSL derivative uniformity check

WebGPU/WGSL requires fragment derivatives (`ddx`/`ddy`, lowered to
`dpdx`/`dpdy`) to execute only in uniform control flow inside a fragment stage.
When targeting WGSL, `ns_shader` rejects `ddx`/`ddy` in vertex or compute
entries (`"shader: ddx/ddy derivatives are only valid in fragment shaders."`)
and rejects calls inside divergent branches, after divergent early returns,
inside non-uniform loops or loops with divergent `break`, or on short-circuit
RHS expressions after a non-uniform LHS (`"shader: WGSL ddx/ddy must be called in uniform control flow."`).
Hoist `ddx`/`ddy` computations above any non-uniform branch or early return and
pass the computed gradient/LOD into helper functions. Calls after
`shader_discard()` remain allowed, matching the WGSL specification.

### Example (`.ns`)

```ns
fn init_pipelines() {
    gpu_pipeline_profile_enable(true)
    gpu_pipeline_prewarm_compute(sh_cull, GPU_PIPELINE_PRIORITY_HIGH)
    gpu_pipeline_prewarm_graphics(
        sh_scene, st_fwd_opaque,
        GPU_PIXELFORMAT_RG11B10F, GPU_PIXELFORMAT_RGBA8, 0, 0,
        GPU_PIXELFORMAT_DEPTH, 1, GPU_PIPELINE_PRIORITY_HIGH)
    gpu_pipeline_prewarm_screen(sh_tonemap, st_fs_replace, false,
                                GPU_PIPELINE_PRIORITY_HIGH)
    gpu_pipeline_prewarm_graphics(
        sh_orbit, st_fwd_opaque,
        GPU_PIXELFORMAT_RG11B10F, GPU_PIXELFORMAT_RGBA8, 0, 0,
        GPU_PIXELFORMAT_DEPTH, 1, GPU_PIPELINE_PRIORITY_LOW)
}

fn frame(time_ms: f64, width: i32, height: i32) {
    if waiting_for_start && !gpu_pipeline_ready(GPU_PIPELINE_PRIORITY_HIGH) {
        return
    }
    waiting_for_start = false
    // Draw normally; first-frame pipelines are already compiled.
}
```
