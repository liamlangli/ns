# Memory Model

Nanoscript uses a **two-tier linear memory architecture** with **zero garbage
collection (GC)** and **zero reference counting (RC)**. Lifetime management is
driven by compile-time escape analysis (`src/ns_ssa.c`) paired with per-thread
scratch bump arenas and a separate persistent heap (`src/ns_native_rt.c`).

## Design Goals

- **No GC or RC overhead.** No tracing pauses, no write/read barriers, no root
  maps, no atomic refcount traffic, and no object headers on plain structs or
  flat arrays.
- **Zero-copy FFI and GPU addressing.** `ns_rt_mem` reserves a single 4 GiB
  virtual address space once; `ns_rt_cap` grows monotonically and the base
  never moves. All handles remain 32-bit offsets inside `ns_rt_mem`, matching
  the Wasm32 layout across 64-bit hosts (`ns_rt_ptr` and `ns_cpu_addr` keep the
  single bounds check `(uint64_t)addr < (uint64_t)ns_rt_cap`).
- **No cross-object pinning leaks.** In the earlier single-bump heap, escaping
  one short string into a global raised a single global floor and permanently
  locked every scratch temporary underneath it—and concurrent worker tasks
  blocked main-thread scope reclamation. Splitting scratch and persistence into
  two separate tiers removes both failure modes.

## Virtual Address Space & Granule Map

The 4 GiB reservation `[0, 0xffff0000)` is carved monotonically into
64 KiB-aligned slabs (`NS_RT_GRANULE = 65536`, `NS_RT_GRANULES = 65536`):

- Offset `0` is reserved as null; slab `0` starts at offset `16` and belongs
  to the persistent tier.
- Two BSS tables classify any address `addr` in O(1) via `addr >> 16`:
  - `ns_rt_granule_kind[65536]` (`_Atomic uint8_t`): `NS_RT_SLAB_PERSIST (0)`,
    `NS_RT_SLAB_SCRATCH (1)`, or `NS_RT_SLAB_FREE (2)`. Gives lock-free
    `ns_rt_is_persist(addr)`.
  - `ns_rt_slab_map[65536]` (`ns_rt_slab *`): maps any address to its slab
    descriptor and owning `ns_rt_arena`.
- Slab descriptors (`ns_rt_slab`) live in host C memory, outside `ns_rt_mem`.
- `ns_rt_reset()` zeroes only each slab's `[base, high)` range, never
  touching uncommitted or unused virtual pages.

## Tier 1: Per-Thread Scratch Bump Arenas

Each thread lazily creates a thread-local `ns_rt_arena`:

- **Lock-free fast path.** `ns_rt_alloc(size)` aligns `top->used` to 8 bytes,
  checks room in `top`, lazy-zeroes `[addr, min(next, top->high))`, and bumps
  `top->used`.
- **Logical ordering across recycled slabs.** Each scratch slab attached to an
  arena receives a monotonically increasing `uint32_t order`. Because recycled
  slabs from the global free pool may have lower numeric VA addresses than
  earlier slabs, all arena comparisons use `(order, offset)`.
- **Growing and recycling slabs.** When a slab fills, `ns_rt_alloc_slow` takes
  a best-fit clean slab from `ns_rt_free_slabs` or carves a new slab (64 KiB →
  256 KiB → 1 MiB → 4 MiB cap, or a dedicated oversized slab).
- **Scoped reclamation.**
  - `ns_rt_scope_enter()` is lock-free and returns
    `(slab_order << 32) | mark_offset`.
  - `ns_rt_scope_leave(mark, value, size)` clamps the rewind target upward by
    any active child task holds on the same arena (`top_hold`), thread-local
    `owned_pins`, and any slab `floor`.
  - A returned flat struct (`size > 0`) or string (`size < 0`) residing in
    the rewound region is compacted down to the target position (including
    across slab boundaries when it fits in the target slab).
  - Popped clean slabs (`floor == base`) return to `ns_rt_free_slabs`. Any
    slab that received a dynamic pin (`floor > base`) detaches as
    `NS_RT_SLAB_PERSIST` so the remaining scratch stays reclaimable.
- **Thread-local owned pins.** Storing a scratch value into a container that
  lives in an outer scope of the *same* thread records a thread-local
  `(owner_pos, top_pos)` entry in `arena->owned_pins` instead of promoting or
  raising a global floor.

## Tier 2: Persistent Heap & Compile-Time Escape Analysis

Tier 2 (`NS_RT_SLAB_PERSIST`) holds values that outlive their allocating scope:
string literals (`ns_rt_intern`, `ns_cpu_literal`), unconditionally escaping
mutable containers, and promoted immutable values. It bump-allocates from
`ns_rt_persist_slab` under `ns_rt_heap_mu` with no GC and no RC.

### Compile-Time Unconditional Escape Analysis (`src/ns_ssa.c`)

For native and `ns_cpu` targets (`!b->wasm_target`), `ns_ssa_scope_rewrite`
runs a per-function post-dominator escape analysis:

1. Computes block post-dominators (`pdom`) over the function CFG.
2. Finds escape sites: `GLOBAL_SET`, or `STORE` / `ARRAY_STORE` /
   `ns_rt_map_set` / `ns_rt_map_insert` into a `GLOBAL_GET` or already
   persistent container.
3. Marks a mutable allocation (`NS_SSA_OP_ALLOC`, `NS_SSA_OP_CLONE`,
   `NS_SSA_OP_ARRAY_NEW`, `ns_rt_map_new`, `ns_rt_union_new`) as born directly
   in Tier 2 when the escape block **post-dominates** its defining block (so
   allocations inside untaken conditional branches stay in scratch):
   - Sets `inst->target1 = 1` → `ns_rt_alloc_persist`, `ns_rt_clone_persist`,
     `ns_rt_array_new_persist`.
   - Rewrites `ns_rt_map_new` → `ns_rt_map_new_persist` and
     `ns_rt_union_new` → `ns_rt_union_new_persist`.
4. Skips redundant `NS_SSA_OP_PIN` instructions for values born persistent
   (except non-flat `NS_SSA_OP_CLONE`, whose inner handle fields were copied
   verbatim).

### Runtime Value Promotion

For immutable escaping values (`str` and flat `struct`), the compiler emits a
value-returning `NS_SSA_OP_PIN` (`dst >= 0`) *before* the store and rewrites
the stored operand to `pin.dst`:

| Helper | Behavior |
|---|---|
| `ns_rt_promote_str(str)` | O(1) no-op if already persistent; otherwise copies descriptor + bytes into Tier 2. |
| `ns_rt_promote_str_in(container, str)` | O(1) no-op if `str` is persistent or `container` is in the caller's innermost scope; records a thread-local owned pin if `container` is in an outer scope of the same thread; otherwise copies `str` to Tier 2. |
| `ns_rt_promote_block(addr, size)` | O(1) no-op if already persistent; otherwise copies `size` bytes into Tier 2. |

Because the value is copied into Tier 2, the originating scratch slab remains
completely unpinned and is reclaimed as soon as its scope returns.

### Slab-Local Pin Fallback

For dynamic or opaque escapes (`dict`, `set`, arrays of handles, closures,
complex `ref` values, or `NS_TYPE_UNKNOWN`), `ns_rt_pin`, `ns_rt_pin_str`,
`ns_rt_pin_array`, `ns_rt_pin_all`, `ns_rt_pin_ref`, and `ns_rt_pin_in` serve
as fallbacks:

- Already-persistent addresses are O(1) lock-free no-ops.
- Scratch addresses raise only the containing slab's `floor` (or, for
  `ns_rt_pin_all`, the calling thread's active scratch slabs), never blocking
  other threads' scratch arenas.

## Multi-Threading & Tasks

- `ns_rt_task_start` adds a hold `(order, used)` only to the **parent**
  thread's `ns_rt_arena` and increments `parent->refs`. The parent keeps
  reclaiming its own frame scratch above the hold while workers run.
- Each worker runs with its own independent lock-free scratch arena.
- On exit (`ns_rt_task_release(t, result)`):
  - If the task returns a value (`t->returns`) residing inside the worker's
    scratch arena, those slabs have their `floor` raised to `used` so they
    detach as persistent.
  - Otherwise all clean worker slabs return immediately to `ns_rt_free_slabs`.
  - The hold on `hold_arena` is removed and its refcount is decremented
    (recycling its slabs if its owning thread already exited).
- On POSIX, a `pthread_key_t` destructor recycles scratch slabs when any
  non-task thread exits.

## Target Support & Escape Hatch

| Target | Implementation |
|---|---|
| Native AOT (AArch64 / AMD64) | Two-tier runtime in [ns_native_rt.c](../src/ns_native_rt.c), lowering in [ns_aarch.c](../src/ns_aarch.c) / [ns_amd64.c](../src/ns_amd64.c) |
| `ns_cpu` interpreter | Shares [ns_native_rt.c](../src/ns_native_rt.c); lowering in [ns_cpu_gen.c](../src/ns_cpu_gen.c) and [ns_cpu.c](../src/ns_cpu.c) |
| WebAssembly | Keeps existing single-bump scope/pin lowering in [ns_wasm.c](../src/ns_wasm.c) |
| Bare-metal `ns_os` kernel | Compatibility wrappers in [ns_krt.c](../nscode/ns_os/kernel/rt/ns_krt.c) |

Set `NS_NO_SCOPE=1` when compiling to disable `ns_ssa_scope_pass` for
diagnostics (reverting to bump-only allocation with no scope rewinds).
