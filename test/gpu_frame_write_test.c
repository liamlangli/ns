#include "gpu.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

static unsigned char *memory[GPU_RESOURCE_POOL_SIZE];
static ns_bool acquired;
static int acquisitions;
static void begin(void) { acquired = true; acquisitions++; }
static ns_bool create(u32 slot, u64 size, u32 flags, const char *name, u64 *base) {
    (void)name;
    if (flags & GPU_MEM_FRAMES) assert(size == GPU_V2_ALLOC_ALIGN * GPU_SWAP_BUFFER_COUNT);
    memory[slot] = calloc(1, (size_t)size);
    *base = 0;
    return memory[slot] != NULL;
}
static void destroy(u32 slot) { free(memory[slot]); memory[slot] = NULL; }
static void write_bytes(u32 slot, u64 offset, const void *src, u64 size) {
    assert(acquired && "CPU writes must acquire the frame before touching shared memory");
    memcpy(memory[slot] + offset, src, (size_t)size);
}
static ns_bool read_bytes(u32 slot, u64 offset, void *dst, u64 size) {
    memcpy(dst, memory[slot] + offset, (size_t)size);
    return true;
}
static void *host_ptr(u32 slot) { return memory[slot]; }
static int hints;
static void prepare_read(u32 slot, u64 offset, u64 size) {
    assert(memory[slot] && offset % GPU_V2_ALLOC_ALIGN == 4 && size == 12);
    hints++;
}
static int draws;
static void draw_indexed_indirect(u32 indices, u64 start, i32 type, u32 args, u64 offset,
                                  i32 count, i32 stride) {
    assert(type == INDEX_UINT32 && start % GPU_V2_ALLOC_ALIGN == 4);
    assert(start == offset);
    assert(*(u32 *)(memory[indices] + start) == *(u32 *)(memory[args] + offset));
    assert((count == 1 && stride == 20) || (count == 2 && stride == 24));
    draws++;
}
int main(void) {
    const gpu_v2_ops ops = {.frame_begin = begin, .mem_create = create, .mem_destroy = destroy,
        .mem_write = write_bytes, .mem_read = read_bytes, .mem_stage_read = prepare_read, .mem_host_ptr = host_ptr,
        .draw_indexed_indirect = draw_indexed_indirect};
    gpu_v2_set_backend(&ops, 0, 8);
    gpu_addr persistent = gpu_malloc(16, GPU_MEM_DEVICE, "frame acquisition test parameters");
    gpu_addr framed = gpu_malloc(16, GPU_MEM_SHARED | GPU_MEM_FRAMES, "frame acquisition test uniform");
    gpu_addr commands = gpu_malloc(48, GPU_MEM_SHARED | GPU_MEM_FRAMES, "framed indexed commands");
    assert(persistent && framed && commands);
    for (int frame = 0; frame < 6; frame++) {
        acquired = false;
        int before = acquisitions;
        gpu_addr ring = gpu_frame_alloc(16, 0);
        assert(ring && acquired && acquisitions > before);
        float values[4] = {(float)frame, -2.5f - (float)frame, 1.25f, 100.0f};
        gpu_write(ring, values, sizeof(values));
        acquired = false;
        gpu_write(framed, values, sizeof(values));
        assert(acquired);
        acquired = false;
        gpu_write(persistent, values, sizeof(values));
        assert(acquired);
        gpu_stage_read(0, 12);
        gpu_stage_read(persistent, 0);
        gpu_stage_read(persistent + 4, 13);
        gpu_stage_read(persistent + 4, 12);
        gpu_stage_read(framed + 4, 12);
        assert(hints == (frame + 1) * 2);
        float got[4];
        assert(gpu_read(persistent, got, sizeof(got)) && memcmp(values, got, sizeof(got)) == 0);
        gpu_write(commands, values, sizeof(values));
        gpu_draw_indexed_indirect(framed + 4, INDEX_UINT32, commands + 4, 1, 0);
        gpu_draw_indexed_indirect(framed + 4, INDEX_UINT32, commands + 4, 2, 24);
        gpu_draw_indexed_indirect(framed + 4, INDEX_UINT32, commands + 8, 2, 24);
        gpu_draw_indexed_indirect(framed + 4, INDEX_UINT32, commands + 4, 2, 16);
        gpu_draw_indexed_indirect(framed + 1, INDEX_UINT32, commands + 4, 1, 0);
        gpu_draw_indexed_indirect(framed + 4, INDEX_NONE, commands + 4, 1, 0);
        assert(draws == (frame + 1) * 2);
        gpu_v2_frame_end();
    }
    gpu_free(persistent);
    gpu_free(framed);
    gpu_free(commands);
    gpu_v2_set_backend(NULL, 0, 0);
    puts("PASS: acquire frame before ring, framed uniform and staged parameter writes.");
    return 0;
}
