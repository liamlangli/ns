// Host-only tool. Reuse the backend's exact binding and workgroup rules
// before FXC strips reflection from the packaged shaders.
#include "gpu.dx12.c"

int main(int argc, char **argv) {
    for (int i = 1; i < argc; ++i) {
        FILE *f = fopen(argv[i], "rb");
        if (!f || fseek(f, 0, SEEK_END)) return 1;
        long size = ftell(f);
        if (size <= 0 || fseek(f, 0, SEEK_SET)) return 1;
        char *source = malloc((size_t)size + 1);
        if (!source || fread(source, 1, size, f) != (size_t)size) return 1;
        fclose(f);
        source[size] = 0;
        u32 mask, x, y, z;
        u32 count = dx12_source_storage_slots(source, &mask);
        if (count > GPU_DX12_STORAGE_SLOT_COUNT) return 1;
        dx12_parse_numthreads(source, &x, &y, &z);
        printf("%u,%u,%u,%u,%u,%u\n", dx12_source_usage(source), count, mask, x, y, z);
        free(source);
    }
    return 0;
}
