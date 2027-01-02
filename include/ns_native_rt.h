#pragma once

#include <stdint.h>
#include <stdio.h>

// Linear-memory runtime used by AArch64/AMD64-compiled ns programs and ns_cpu.
// Addresses are 32-bit offsets into a single 4 GiB reserved virtual space so
// SSA's Wasm32 field/array layout (pointer at +0, len at +4, cap at +8) stays
// valid on 64-bit hosts without moving host pointers. The space is partitioned
// into 64 KiB granules across two tiers (zero GC, zero reference counting):
//   - Tier 1: per-thread lock-free scratch bump arenas (rewound on scope exit).
//   - Tier 2: a separate persistent heap for escaping values and literals.

void ns_rt_init(void);

// Heap base and committed VA upper bound of the default heap. The base is
// fixed once ns_rt_init has run and ns_rt_cap only grows, so an address below
// ns_rt_cap is ns_rt_mem + addr. Every other address above 0x10000 is a host
// pointer.
extern uint8_t *ns_rt_mem;
extern uint32_t ns_rt_cap;
void ns_rt_reset(void);
void ns_rt_set_strtab(const char **tab, const int32_t *lens, int n);

// Isolated linear-memory heap block (used by multi-tab hosts such as ns_scope).
// Each non-default heap reserves its own OS virtual address range, owns its own
// granule/slab metadata and arenas, and is released via munmap/VirtualFree once
// destroyed and all referencing tasks finish.
typedef struct ns_rt_heap ns_rt_heap;

typedef struct ns_rt_heap_guard {
    ns_rt_heap *prev_heap;
    void *prev_arena;
} ns_rt_heap_guard;

typedef struct ns_rt_heap_stats {
    size_t reserved_bytes;
    size_t committed_bytes;
    size_t va_used_bytes;
    size_t live_used_bytes;
    uint32_t slab_count;
} ns_rt_heap_stats;

ns_rt_heap *ns_rt_heap_create(size_t reserve_bytes);
void ns_rt_heap_destroy(ns_rt_heap *h);
ns_rt_heap_guard ns_rt_heap_enter(ns_rt_heap *h);
void ns_rt_heap_leave(ns_rt_heap_guard guard);
void ns_rt_heap_get_stats(ns_rt_heap *h, ns_rt_heap_stats *out);
void ns_rt_current_bounds(uint8_t **mem_out, uint32_t *cap_out);

int64_t ns_rt_alloc(int64_t size);
int64_t ns_rt_alloc_persist(int64_t size);
int64_t ns_rt_clone(int64_t src, int64_t size);
int64_t ns_rt_clone_persist(int64_t src, int64_t size);

// Call scope reclamation. Each thread owns a lock-free stack of scratch slabs.
// A function whose allocations may stay local records its logical arena position
// `(slab_order << 32) | offset` on entry and rewinds on return.
//
// `ns_rt_scope_leave` returns the value the function returns: a flat struct
// (`size > 0`) or string (`size < 0`) that lives in the rewound region is
// compacted down to the mark first, so the caller keeps a valid address.
int64_t ns_rt_scope_enter(void);
int64_t ns_rt_scope_leave(int64_t mark, int64_t value, int64_t size);

// Immutable value promotion into the persistent heap. Each returns the original
// address in O(1) if it is already persistent (or, for `_str_in`, if it stays
// inside the running thread's scratch scope); otherwise it copies the value to
// Tier 2 so the caller's scratch slab remains completely reclaimable.
int64_t ns_rt_promote_str(int64_t str);
int64_t ns_rt_promote_str_in(int64_t container, int64_t str);
int64_t ns_rt_promote_block(int64_t addr, int64_t size);

// Slab-local pin fallback for dynamic/opaque escapes (dicts, arrays of handles,
// unknown types, or refs). Persistent addresses are O(1) no-ops; scratch
// addresses only raise their containing slab's floor, never blocking other
// threads' scratch arenas.
void ns_rt_pin(int64_t addr, int64_t size);
void ns_rt_pin_str(int64_t str);
void ns_rt_pin_array(int64_t arr, int64_t stride);
void ns_rt_pin_all(void);
void ns_rt_pin_ref(int64_t addr);
// Pin `value` as the matching form above (`kind`: 0 block, 1 str, 2 array,
// 3 all, 4 ref) unless `container`, which it is being stored into, is a block
// the running call allocated and has not published.
void ns_rt_pin_in(int64_t container, int64_t value, int64_t kind, int64_t size);
int64_t ns_rt_load(int64_t addr, int64_t off, int64_t size);
void ns_rt_store(int64_t addr, int64_t off, int64_t val, int64_t size);
void ns_rt_copy(int64_t dst, int64_t doff, int64_t src, int64_t size);

int64_t ns_rt_array_new(int64_t count, int64_t stride);
int64_t ns_rt_array_new_persist(int64_t count, int64_t stride);
void ns_rt_array_store(int64_t arr, int64_t idx, int64_t val, int64_t stride);
int64_t ns_rt_array_index(int64_t arr, int64_t idx, int64_t stride);
int64_t ns_rt_array_slot(int64_t arr, int64_t idx, int64_t stride);

int64_t ns_rt_gget(int64_t idx);
void ns_rt_gset(int64_t idx, int64_t val);

int64_t ns_rt_intern(int64_t id);
int64_t ns_rt_from_bytes(const char *s, int32_t len);
int64_t ns_rt_from_bytes_persist(const char *s, int32_t len);
typedef void (*ns_rt_print_hook_fn)(const char *data, int32_t len, void *user);
void ns_rt_set_print_hook(ns_rt_print_hook_fn hook, void *user);
int64_t ns_rt_print(int64_t str);
// A failed `assert`: flush what the program printed, report the string-table
// entry `loc` ("file:line", or -1 when unknown) on stderr, then abort.
void ns_rt_assert_fail(int64_t loc);

int64_t ns_rt_strcat(int64_t a, int64_t b);
int64_t ns_rt_str_hash(int64_t str);
int64_t ns_rt_strcmp(int64_t a, int64_t b);
int64_t ns_rt_substr(int64_t str, int64_t start, int64_t len);
int64_t ns_rt_unescape(int64_t str);
int64_t ns_rt_utf8_len(int64_t str);
int64_t ns_rt_itos(int64_t v);
int64_t ns_rt_utos(int64_t v);
int64_t ns_rt_btos(int64_t v);
int64_t ns_rt_ftos(int64_t bits);
int64_t ns_rt_fmtf(int64_t bits);
int64_t ns_rt_stof(int64_t str);

int64_t ns_rt_fmod(int64_t a_bits, int64_t b_bits);
int64_t ns_rt_fmodf(int64_t a_bits, int64_t b_bits);
int64_t ns_rt_sqrt(int64_t bits);
int64_t ns_rt_sin(int64_t bits);
int64_t ns_rt_cos(int64_t bits);
int64_t ns_rt_tan(int64_t bits);
int64_t ns_rt_asin(int64_t bits);
int64_t ns_rt_acos(int64_t bits);
int64_t ns_rt_atan2(int64_t y_bits, int64_t x_bits);
int64_t ns_rt_math_floor(int64_t bits);
int64_t ns_rt_ceil(int64_t bits);
int64_t ns_rt_fp4_encode(int64_t word);
int64_t ns_rt_fp4_decode(int64_t word);
int64_t ns_rt_fp4_bits(int64_t word);
int64_t ns_rt_f32_bits(int64_t word);
int64_t ns_rt_f32_from_bits(int64_t word);
int64_t ns_rt_exp(int64_t bits);
int64_t ns_rt_exp2(int64_t bits);
int64_t ns_rt_log2(int64_t bits);
int64_t ns_rt_pow(int64_t x_bits, int64_t y_bits);

int64_t ns_rt_map_new(int64_t cap, int64_t flags);
int64_t ns_rt_map_new_persist(int64_t cap, int64_t flags);
int64_t ns_rt_map_get(int64_t map, int64_t key);
void ns_rt_map_set(int64_t map, int64_t key, int64_t val);
int64_t ns_rt_map_has(int64_t map, int64_t key);
int64_t ns_rt_map_insert(int64_t map, int64_t key);
int64_t ns_rt_map_remove(int64_t map, int64_t key);
int64_t ns_rt_map_slot_live(int64_t map, int64_t idx);
int64_t ns_rt_map_slot_key(int64_t map, int64_t idx);

int64_t ns_rt_open(int64_t path, int64_t mode);
int64_t ns_rt_read(int64_t fd);
int64_t ns_rt_write(int64_t fd, int64_t buf);
void ns_rt_close(int64_t fd);

int64_t ns_rt_union_new(int64_t tag, int64_t payload);
int64_t ns_rt_union_new_persist(int64_t tag, int64_t payload);
int64_t ns_rt_union_as(int64_t u, int64_t want_tag);

int64_t ns_rt_to_cstr(int64_t str);
void ns_rt_free_cstr(int64_t ptr);
int64_t ns_rt_from_cstr(int64_t ptr);
int64_t ns_rt_native_ptr(int64_t addr);
int64_t ns_rt_array_ptr(int64_t arr);
int64_t ns_rt_ffi_array_field(int64_t src, int64_t box, int64_t size, int64_t offset);
int64_t ns_rt_callback(int64_t fnval);
void ns_rt_callback_release(int64_t trampoline);

// Shader stage intrinsics for a shader fn a program calls on the CPU.
int64_t ns_rt_shader_host_buffer(int64_t slot, int64_t array);
uint32_t ns_rt_widen_storage16(uint16_t bits, int bfloat);
int64_t ns_rt_shader_host_buffer_u32(int64_t slot, int64_t array);
int64_t ns_rt_shader_buffer_f16(int64_t slot, int64_t index);
int64_t ns_rt_shader_buffer_bf16(int64_t slot, int64_t index);
int64_t ns_rt_shader_buffer_fp4(int64_t slot, int64_t index);
int64_t ns_rt_shader_buffer_i32(int64_t slot, int64_t index);
void ns_rt_shader_buffer_store_i32(int64_t slot, int64_t index, int64_t value);
int64_t ns_rt_shader_buffer_f32(int64_t slot, int64_t index);
void ns_rt_shader_buffer_store_f32(int64_t slot, int64_t index, int64_t bits);
int64_t ns_rt_shader_host_bind(int64_t read, int64_t write, int64_t width, int64_t height);
int64_t ns_rt_shader_host_bind_secondary(int64_t write);
int64_t ns_rt_shader_host_root(int64_t words);
void ns_rt_shader_host_invocation(int64_t x, int64_t y, int64_t z);
void ns_rt_shader_host_swap(void);
void ns_rt_shader_host_release(void);
int64_t ns_rt_shader_global_id(int64_t axis);
int64_t ns_rt_shader_root_f32(int64_t index);
int64_t ns_rt_shader_read_texture(int64_t x, int64_t y);
int64_t ns_rt_shader_read_texture_width(void);
int64_t ns_rt_shader_read_texture_height(void);
int64_t ns_rt_shader_buffer_atomic_add_i32(int64_t slot, int64_t index, int64_t value);
void ns_rt_shader_write_texture(int64_t x, int64_t y, int64_t color, int64_t secondary);
int64_t ns_rt_shader_source_hash(int64_t str);
void ns_rt_shader_unsupported(int64_t name);

int64_t ns_rt_queue_main(void);
int64_t ns_rt_queue_worker(void);
int64_t ns_rt_queue_idle(void);
int64_t ns_rt_task_spawn(int64_t fn, int64_t env, int64_t nargs,
                         int64_t a0, int64_t a1, int64_t a2, int64_t a3,
                         int64_t queue);
int64_t ns_rt_task_dispatch(int64_t queue, int64_t fnval);
int64_t ns_rt_task_await(int64_t t);
int64_t ns_rt_task_str(int64_t t);
void ns_rt_task_wait(int64_t t);
void ns_rt_task_cancel(int64_t t);
int64_t ns_rt_task_done(int64_t t);
int64_t ns_rt_task_cancelled(int64_t t);
void ns_rt_task_sleep(int64_t ms);

// Cooperative debugger used only by explicitly instrumented debug runs.
// Source paths are byte strings (not necessarily NUL terminated).
typedef void (*ns_debug_snapshot_fn)(FILE *out, void *context);
void ns_debug_location(const char *file, int len, int line, const char *mode, const char *instructions,
                       ns_debug_snapshot_fn snapshot, void *context);
void ns_rt_debug_location(int64_t location, const uint64_t *registers, const uint64_t *stack, int64_t stack_bytes);

// Decode instruction boundaries/classes for the emitted x86-64 subset. Returns
// 0 on an unsupported/truncated encoding; never guesses a boundary for AVX.
int ns_debug_x86_instruction(const uint8_t *code, int count, const char **kind);
