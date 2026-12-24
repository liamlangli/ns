// Automated performance & invariant regression suite for UI retained batch
// rendering using a D3D12-faithful mock GPU backend.
//
// Validates:
//   - Zero CPU reads from upload buffers during ui_flush (no WC-to-WC memcpy).
//   - Zero mem_copy calls while a render pass is open.
//   - Zero buffer creates/destroys/re-uploads during steady-state panning.
//   - Exact slab accounting invariants (used + free + retired == capacity).
//   - Safe deferred span lifetimes across edits, resizes, and LRU eviction.
//   - Sub-4ms P99 ui_flush CPU latency across small/medium/large/soak scenarios.
#include "../lib/src/ui.c"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MOCK_SLOTS 512

typedef struct mock_slot {
    u8 *data;
    u64 size;
    u32 flags;
    ns_bool used;
} mock_slot;

typedef struct mock_state {
    mock_slot slots[MOCK_SLOTS];
    ns_bool pass_open;
    ns_bool in_flush;
    u64 creates;
    u64 destroys;
    u64 writes;
    u64 write_bytes;
    u64 copies;
    u64 copy_bytes;
    u64 copy_ends;
    u64 host_ptr_calls;
    u64 host_ptr_in_flush;
    u64 draws;
    u64 draw_verts;
    u64 storage_binds;
    u64 device_bytes;
    u64 shared_bytes;
    u64 peak_device_bytes;
    u64 peak_shared_bytes;
    u64 live_buffers;
    u64 frame_creates;
    u64 frame_destroys;
    u64 frame_copies;
    u64 frame_copy_bytes;
    u64 frame_draws;
    u64 frame_verts;
    u64 frame_storage_binds;
} mock_state;

static mock_state g_mock;

static void mock_reset_frame(void) {
    g_mock.frame_creates = 0;
    g_mock.frame_destroys = 0;
    g_mock.frame_copies = 0;
    g_mock.frame_copy_bytes = 0;
    g_mock.frame_draws = 0;
    g_mock.frame_verts = 0;
    g_mock.frame_storage_binds = 0;
}

static void mock_frame_begin(void) {}

static ns_bool mock_mem_create(u32 slot, u64 size, u32 flags, const char *name, u64 *base_va) {
    ns_unused(name);
    if (slot >= MOCK_SLOTS || size == 0) return false;
    u8 *buf = (u8 *)calloc(1, (size_t)size);
    if (!buf) return false;
    g_mock.slots[slot] = (mock_slot){.data = buf, .size = size, .flags = flags, .used = true};
    g_mock.creates++;
    g_mock.frame_creates++;
    g_mock.live_buffers++;
    if (flags & GPU_MEM_SHARED) {
        g_mock.shared_bytes += size;
        if (g_mock.shared_bytes > g_mock.peak_shared_bytes) g_mock.peak_shared_bytes = g_mock.shared_bytes;
    } else {
        g_mock.device_bytes += size;
        if (g_mock.device_bytes > g_mock.peak_device_bytes) g_mock.peak_device_bytes = g_mock.device_bytes;
    }
    if (base_va) *base_va = 0;
    return true;
}

static void mock_mem_destroy(u32 slot) {
    if (slot >= MOCK_SLOTS || !g_mock.slots[slot].used) return;
    mock_slot *s = &g_mock.slots[slot];
    if (s->flags & GPU_MEM_SHARED) g_mock.shared_bytes -= s->size;
    else g_mock.device_bytes -= s->size;
    g_mock.live_buffers--;
    g_mock.destroys++;
    g_mock.frame_destroys++;
    free(s->data);
    memset(s, 0, sizeof(*s));
}

static void mock_mem_write(u32 slot, u64 offset, const void *src, u64 size) {
    assert(slot < MOCK_SLOTS && g_mock.slots[slot].used);
    assert(offset <= g_mock.slots[slot].size && size <= g_mock.slots[slot].size - offset);
    memcpy(g_mock.slots[slot].data + offset, src, (size_t)size);
    g_mock.writes++;
    g_mock.write_bytes += size;
}

static ns_bool mock_mem_read(u32 slot, u64 offset, void *dst, u64 size) {
    if (slot >= MOCK_SLOTS || !g_mock.slots[slot].used) return false;
    if (offset > g_mock.slots[slot].size || size > g_mock.slots[slot].size - offset) return false;
    memcpy(dst, g_mock.slots[slot].data + offset, (size_t)size);
    return true;
}

static void *mock_mem_host_ptr(u32 slot) {
    g_mock.host_ptr_calls++;
    if (g_mock.in_flush) g_mock.host_ptr_in_flush++;
    if (slot >= MOCK_SLOTS || !g_mock.slots[slot].used) return NULL;
    return (g_mock.slots[slot].flags & GPU_MEM_SHARED) ? g_mock.slots[slot].data : NULL;
}

static ns_bool mock_mem_copy(u32 dst_slot, u64 dst_offset, u32 src_slot, u64 src_offset, u64 size) {
    assert(!g_mock.pass_open && "mem_copy must never run inside an open render pass");
    assert(dst_slot < MOCK_SLOTS && src_slot < MOCK_SLOTS);
    mock_slot *dst = &g_mock.slots[dst_slot];
    mock_slot *src = &g_mock.slots[src_slot];
    assert(dst->used && src->used);
    assert(dst_offset <= dst->size && size <= dst->size - dst_offset);
    assert(src_offset <= src->size && size <= src->size - src_offset);
    memcpy(dst->data + dst_offset, src->data + src_offset, (size_t)size);
    g_mock.copies++;
    g_mock.copy_bytes += size;
    g_mock.frame_copies++;
    g_mock.frame_copy_bytes += size;
    return true;
}

static void mock_mem_copy_end(void) {
    g_mock.copy_ends++;
}

static void mock_screen_pass_begin(const char *label, gpu_color clear, ns_bool depth, f32 depth_clear) {
    ns_unused(label); ns_unused(clear); ns_unused(depth); ns_unused(depth_clear);
    g_mock.pass_open = true;
}

static void mock_pass_end(void) {
    g_mock.pass_open = false;
}

static void mock_set_storage(u32 binding, u32 slot, u64 offset, gpu_addr addr) {
    ns_unused(binding); ns_unused(slot); ns_unused(offset); ns_unused(addr);
    g_mock.storage_binds++;
    g_mock.frame_storage_binds++;
}

static void mock_draw(i32 vertex_base, i32 vertex_count, i32 instance_count) {
    ns_unused(vertex_base);
    g_mock.draws++;
    g_mock.draw_verts += (u64)vertex_count * (u64)instance_count;
    g_mock.frame_draws++;
    g_mock.frame_verts += (u64)vertex_count * (u64)instance_count;
}

static u32 mock_texture_create(i32 w, i32 h, i32 d, i32 fmt, u32 usage, i32 mips, i32 kind, const char *name) {
    ns_unused(w); ns_unused(h); ns_unused(d); ns_unused(fmt); ns_unused(usage);
    ns_unused(mips); ns_unused(kind); ns_unused(name);
    return 1;
}

static void mock_perf_snapshot(gpu_perf_stats *out, ns_bool reset_frame) {
    out->draw_calls = g_mock.frame_draws;
    out->vertices = g_mock.frame_verts;
    out->upload_copies = g_mock.frame_copies;
    out->upload_bytes = g_mock.frame_copy_bytes;
    out->buffer_creates = g_mock.frame_creates;
    out->buffer_destroys = g_mock.frame_destroys;
    out->vram_default_bytes = g_mock.device_bytes;
    out->vram_upload_bytes = g_mock.shared_bytes;
    out->live_buffers = g_mock.live_buffers;
    if (reset_frame) mock_reset_frame();
}

static const gpu_v2_ops g_mock_ops = {
    .frame_begin = mock_frame_begin,
    .mem_create = mock_mem_create,
    .mem_destroy = mock_mem_destroy,
    .mem_write = mock_mem_write,
    .mem_read = mock_mem_read,
    .mem_host_ptr = mock_mem_host_ptr,
    .mem_copy = mock_mem_copy,
    .mem_copy_end = mock_mem_copy_end,
    .texture_create = mock_texture_create,
    .screen_pass_begin = mock_screen_pass_begin,
    .pass_end = mock_pass_end,
    .set_storage = mock_set_storage,
    .draw = mock_draw,
    .perf_snapshot = mock_perf_snapshot,
};

static ui_renderer *mock_renderer_create(u64 budget_bytes) {
    ui_renderer *r = (ui_renderer *)calloc(1, sizeof(*r));
    assert(r);
    r->rect = r->safe_rect = (ui_rect){0.0, 0.0, 1280.0, 800.0};
    r->content_scale = 1.0;
    r->gpu_ready = true;
    r->render_state = 1;
    r->render_state_hud = 1;
    r->render_state_world = 1;
    r->shader = 1;
    r->batch_pool_budget_bytes = budget_bytes;
    return r;
}

static void check_slab_invariants(const ui_renderer *r) {
    u64 alloc_sum = 0;
    u64 used_sum = 0;
    for (i32 i = 0; i < UI_BATCH_SLAB_MAX; i++) {
        const ui_batch_slab *s = &r->batch_slabs[i];
        if (!s->used) continue;
        alloc_sum += s->capacity_bytes;
        used_sum += (u64)s->used_verts * UI_VERTEX_STRIDE;
        u32 free_sum = 0;
        for (i32 f = 0; f < s->free_count; f++) {
            assert(s->free_spans[f].count > 0);
            if (f > 0) {
                assert(s->free_spans[f - 1].offset + s->free_spans[f - 1].count < s->free_spans[f].offset);
            }
            free_sum += s->free_spans[f].count;
        }
        u32 retired_sum = 0;
        for (i32 j = 0; j < r->retired_span_count; j++) {
            if (r->retired_spans[j].slab_id == i + 1) retired_sum += r->retired_spans[j].count;
        }
        assert(s->used_verts + free_sum + retired_sum == s->capacity_verts);
    }
    assert(alloc_sum == r->batch_pool_allocated_bytes);
    assert(used_sum == r->batch_pool_used_bytes);
}

static i32 build_minimap_batch(ui_renderer *r, i32 rects, u32 color) {
    i32 id = ui_rect_batch_create(r);
    assert(id > 0);
    ui_rect_batch_begin(r, id);
    for (i32 i = 0; i < rects; i++) {
        f64 x = (f64)((i * 7) % 120);
        f64 y = (f64)(i * 2);
        ui_rect_batch_add_smooth(r, id, x, y, 12.0, 1.5, color);
    }
    assert(ui_rect_batch_end(r, id));
    return id;
}

typedef struct scenario_result {
    f64 p50, p95, p99, max;
    u64 copies, copy_bytes, creates, destroys, draws, storage_binds;
    u64 host_ptr_in_flush;
    u64 peak_device_bytes, peak_shared_bytes;
} scenario_result;

static int cmp_f64(const void *a, const void *b) {
    f64 x = *(const f64 *)a, y = *(const f64 *)b;
    return (x > y) - (x < y);
}

static f64 pct(f64 *sorted, int n, f64 p) {
    if (n <= 0) return 0.0;
    int idx = (int)(p * (f64)(n - 1) + 0.5);
    if (idx < 0) idx = 0;
    if (idx >= n) idx = n - 1;
    return sorted[idx];
}

static void print_result(const char *name, const scenario_result *res) {
    printf("%-30s | p50=%5.2f p95=%5.2f p99=%5.2f max=%5.2f ms | up=%5llu(%7.1fKB) buf+%llu/-%llu | dc=%6llu sbind=%5llu | dev=%.1fMB sh=%.1fMB\n",
           name, res->p50, res->p95, res->p99, res->max,
           (unsigned long long)res->copies, (f64)res->copy_bytes / 1024.0,
           (unsigned long long)res->creates, (unsigned long long)res->destroys,
           (unsigned long long)res->draws, (unsigned long long)res->storage_binds,
           (f64)res->peak_device_bytes / (1024.0 * 1024.0),
           (f64)res->peak_shared_bytes / (1024.0 * 1024.0));
}

static f64 flush_one_frame(ui_renderer *r) {
    ui_color_rgba clear = {0.071, 0.071, 0.071, 1.0};
    f64 t0 = ui_perf_now_ms();
    g_mock.in_flush = true;
    ui_flush(r, &clear);
    g_mock.in_flush = false;
    gpu_commit();
    f64 dt = ui_perf_now_ms() - t0;
    check_slab_invariants(r);
    return dt;
}

static void mock_reset_backend(void) {
    // Keep the persistent frame ring slot alive across scenarios (gpu.c owns
    // _v2.ring_base); assert no previous renderer leaked any other buffer.
    u64 keep_live = g_mock.live_buffers;
    u64 keep_shared = g_mock.shared_bytes;
    u64 keep_device = g_mock.device_bytes;
    assert(keep_device == 0 && "previous scenario leaked a device buffer");
    g_mock.creates = 0;
    g_mock.destroys = 0;
    g_mock.writes = 0;
    g_mock.write_bytes = 0;
    g_mock.copies = 0;
    g_mock.copy_bytes = 0;
    g_mock.copy_ends = 0;
    g_mock.host_ptr_calls = 0;
    g_mock.host_ptr_in_flush = 0;
    g_mock.draws = 0;
    g_mock.draw_verts = 0;
    g_mock.storage_binds = 0;
    g_mock.peak_device_bytes = keep_device;
    g_mock.peak_shared_bytes = keep_shared;
    g_mock.live_buffers = keep_live;
    mock_reset_frame();
}

static scenario_result run_pan_scenario(const char *name, i32 total_files, i32 rects_per_file,
                                        i32 warmup_frames, i32 measure_frames,
                                        f64 zoom_amp, ns_bool cold_start,
                                        ns_bool check_steady_zero, u64 budget_bytes) {
    mock_reset_backend();
    ui_renderer *r = mock_renderer_create(budget_bytes);
    i32 *ids = (i32 *)malloc((size_t)total_files * sizeof(i32));
    assert(ids);
    for (i32 i = 0; i < total_files; i++) {
        ids[i] = build_minimap_batch(r, rects_per_file, 0xffaabbccu);
    }

    // Warmup frames (visit every file unless cold_start).
    if (!cold_start) {
        for (i32 w = 0; w < 2; w++) {
            ui_begin_frame(r);
            for (i32 i = 0; i < total_files; i++) {
                ui_rect_batch_draw_range(r, ids[i], 0, ui_rect_batch_vertex_count(r, ids[i]),
                                         (f64)(i % 32) * 40.0, (f64)(i / 32) * 40.0, 0.5, 0.5);
            }
            flush_one_frame(r);
        }
    }
    for (i32 f = 0; f < warmup_frames; f++) {
        ui_begin_frame(r);
        i32 start = (f * 3) % total_files;
        i32 vis = total_files < 60 ? total_files : 60;
        for (i32 k = 0; k < vis; k++) {
            i32 idx = (start + k) % total_files;
            f64 scale = 0.4 + zoom_amp * (0.5 + 0.5 * sin((f64)f * 0.25));
            ui_rect_batch_draw_range(r, ids[idx], 0, ui_rect_batch_vertex_count(r, ids[idx]),
                                     (f64)k * 20.0 - (f64)(f % 20), (f64)(k % 8) * 80.0, scale, scale);
        }
        flush_one_frame(r);
    }

    // Snapshot counters before measured window.
    u64 c0 = g_mock.copies, cb0 = g_mock.copy_bytes;
    u64 cr0 = g_mock.creates, de0 = g_mock.destroys;
    u64 dr0 = g_mock.draws, sb0 = g_mock.storage_binds;
    u64 hp0 = g_mock.host_ptr_in_flush;
    f64 *times = (f64 *)calloc((size_t)measure_frames, sizeof(f64));
    assert(times);

    for (i32 f = 0; f < measure_frames; f++) {
        ui_begin_frame(r);
        i32 pan = cold_start ? (f * 8) : (f * 4);
        i32 vis = total_files < 80 ? total_files : 80;
        for (i32 k = 0; k < vis; k++) {
            i32 idx = (pan + k) % total_files;
            f64 scale = 0.4 + zoom_amp * (0.5 + 0.5 * sin((f64)f * 0.3));
            ui_rect_batch_draw_range(r, ids[idx], 0, ui_rect_batch_vertex_count(r, ids[idx]),
                                     (f64)k * 16.0 - (f64)(f % 16), (f64)(k % 8) * 90.0, scale, scale);
        }
        times[f] = flush_one_frame(r);
    }

    qsort(times, (size_t)measure_frames, sizeof(f64), cmp_f64);
    scenario_result res = {
        .p50 = pct(times, measure_frames, 0.50),
        .p95 = pct(times, measure_frames, 0.95),
        .p99 = pct(times, measure_frames, 0.99),
        .max = times[measure_frames - 1],
        .copies = g_mock.copies - c0,
        .copy_bytes = g_mock.copy_bytes - cb0,
        .creates = g_mock.creates - cr0,
        .destroys = g_mock.destroys - de0,
        .draws = g_mock.draws - dr0,
        .storage_binds = g_mock.storage_binds - sb0,
        .host_ptr_in_flush = g_mock.host_ptr_in_flush - hp0,
        .peak_device_bytes = g_mock.peak_device_bytes,
        .peak_shared_bytes = g_mock.peak_shared_bytes,
    };
    assert(res.host_ptr_in_flush == 0 && "ui_flush must not call mem_host_ptr");
    if (check_steady_zero) {
        assert(res.creates == 0 && "steady-state pan must not create GPU buffers");
        assert(res.destroys == 0 && "steady-state pan must not destroy GPU buffers");
        assert(res.copy_bytes == 0 && "steady-state pan must not re-upload static minimap batches");
    }
    assert(res.p99 < 4.0 && "ui_flush P99 must stay below 4.0 ms");

    for (i32 i = 0; i < total_files; i++) ui_rect_batch_destroy(r, ids[i]);
    free(ids);
    free(times);
    ui_renderer_destroy(r);
    gpu_commit();
    assert(g_mock.live_buffers == 0 || g_mock.live_buffers == 1); // frame ring stays allocated until shutdown
    print_result(name, &res);
    return res;
}

static void run_edit_lifecycle_scenario(void) {
    mock_reset_backend();
    ui_renderer *r = mock_renderer_create(64ull * 1024ull * 1024ull);
    i32 ids[32];
    for (i32 i = 0; i < 32; i++) ids[i] = build_minimap_batch(r, 80, 0xff112233u);

    f64 times[120];
    for (i32 f = 0; f < 120; f++) {
        ui_begin_frame(r);
        i32 target = f % 32;
        if (f > 5) {
            // Alternate same-size, grow, and shrink updates on live files.
            i32 new_rects = (f % 3 == 0) ? 80 : ((f % 3 == 1) ? 240 : 40);
            ui_rect_batch_begin(r, ids[target]);
            for (i32 k = 0; k < new_rects; k++) {
                ui_rect_batch_add_smooth(r, ids[target], (f64)(k % 40), (f64)k, 10.0, 1.0, 0xff445566u);
            }
            ui_rect_batch_end(r, ids[target]);
        }
        for (i32 i = 0; i < 32; i++) {
            ui_rect_batch_draw_range(r, ids[i], 0, ui_rect_batch_vertex_count(r, ids[i]),
                                     (f64)i * 12.0, 0.0, 1.0, 1.0);
        }
        times[f] = flush_one_frame(r);
    }
    qsort(times, 120, sizeof(f64), cmp_f64);
    scenario_result res = {
        .p50 = pct(times, 120, 0.50),
        .p95 = pct(times, 120, 0.95),
        .p99 = pct(times, 120, 0.99),
        .max = times[119],
        .copies = g_mock.copies,
        .copy_bytes = g_mock.copy_bytes,
        .creates = g_mock.creates,
        .destroys = g_mock.destroys,
        .draws = g_mock.draws,
        .storage_binds = g_mock.storage_binds,
        .host_ptr_in_flush = g_mock.host_ptr_in_flush,
        .peak_device_bytes = g_mock.peak_device_bytes,
        .peak_shared_bytes = g_mock.peak_shared_bytes,
    };
    assert(res.host_ptr_in_flush == 0);
    assert(res.p99 < 4.0);
    for (i32 i = 0; i < 32; i++) ui_rect_batch_destroy(r, ids[i]);
    ui_renderer_destroy(r);
    gpu_commit();
    print_result("8. file edit lifecycle", &res);
}

static void run_soak_scenario(void) {
    mock_reset_backend();
    // Constrained 8 MiB VRAM pool to exercise LRU eviction, coalescing, and slab safety.
    ui_renderer *r = mock_renderer_create(8ull * 1024ull * 1024ull);
    enum { files = 400, frames = 1500 };
    i32 ids[files];
    for (i32 i = 0; i < files; i++) {
        ids[i] = build_minimap_batch(r, 120 + (i % 60), 0xff88aaccu);
    }
    f64 *times = (f64 *)calloc(frames, sizeof(f64));
    assert(times);
    for (i32 f = 0; f < frames; f++) {
        ui_begin_frame(r);
        i32 start = (f * 5) % files;
        for (i32 k = 0; k < 48; k++) {
            i32 idx = (start + k) % files;
            ui_rect_batch_draw_range(r, ids[idx], 0, ui_rect_batch_vertex_count(r, ids[idx]),
                                     (f64)k * 20.0, (f64)(k % 6) * 80.0, 0.5, 0.5);
        }
        times[f] = flush_one_frame(r);
    }
    assert(r->batch_pool_allocated_bytes <= 8ull * 1024ull * 1024ull);
    qsort(times, frames, sizeof(f64), cmp_f64);
    scenario_result res = {
        .p50 = pct(times, frames, 0.50),
        .p95 = pct(times, frames, 0.95),
        .p99 = pct(times, frames, 0.99),
        .max = times[frames - 1],
        .copies = g_mock.copies,
        .copy_bytes = g_mock.copy_bytes,
        .creates = g_mock.creates,
        .destroys = g_mock.destroys,
        .draws = g_mock.draws,
        .storage_binds = g_mock.storage_binds,
        .host_ptr_in_flush = g_mock.host_ptr_in_flush,
        .peak_device_bytes = g_mock.peak_device_bytes,
        .peak_shared_bytes = g_mock.peak_shared_bytes,
    };
    assert(res.host_ptr_in_flush == 0);
    assert(res.p99 < 4.0);
    for (i32 i = 0; i < files; i++) ui_rect_batch_destroy(r, ids[i]);
    free(times);
    ui_renderer_destroy(r);
    gpu_commit();
    print_result("9. soak 1500f (8MB cap LRU)", &res);
}

int main(void) {
    gpu_v2_set_backend(&g_mock_ops, GPU_CAP_READBACK, 16);
    puts("=== ui_batch_perf_test (D3D12-faithful mock backend) ===");
    run_pan_scenario("1. small (11 files, drag)",     11,   60, 60, 60, 0.0, false, true,  UI_BATCH_POOL_DEFAULT_BUDGET_BYTES);
    run_pan_scenario("2. medium (575 files, pan)",    575,  80, 60, 60, 0.0, false, true,  UI_BATCH_POOL_DEFAULT_BUDGET_BYTES);
    run_pan_scenario("3. large (2500 files, pan)",    2500, 60, 60, 60, 0.0, false, true,  UI_BATCH_POOL_DEFAULT_BUDGET_BYTES);
    run_pan_scenario("4. ultra-long (200k verts)",    8,    33334, 2, 60, 0.0, false, true, UI_BATCH_POOL_DEFAULT_BUDGET_BYTES);
    run_pan_scenario("5. cold start + drag (575)",    575,  80, 0,  60, 0.0, true,  false, UI_BATCH_POOL_DEFAULT_BUDGET_BYTES);
    run_pan_scenario("6. warm steady pan (575)",      575,  80, 60, 120, 0.0, false, true, UI_BATCH_POOL_DEFAULT_BUDGET_BYTES);
    run_pan_scenario("7. rapid zoom+pan (575)",       575,  80, 60, 60, 0.8, false, true,  UI_BATCH_POOL_DEFAULT_BUDGET_BYTES);
    run_edit_lifecycle_scenario();
    run_soak_scenario();
    gpu_v2_set_backend(NULL, 0, 0);
    puts("PASS: all 9 UI batch performance & invariant scenarios passed.");
    return 0;
}
