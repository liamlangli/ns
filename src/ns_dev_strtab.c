// Linked only into staged Apple Silicon development apps. Keep the table
// alive for the runtime. Literal IDs live in code, bytes in a sealed resource.
#include <limits.h>
#include <mach-o/dyld.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void ns_rt_set_strtab(const char **tab, const int32_t *lens, int n);

static void __attribute__((constructor)) ns_dev_load_strings(void) {
    char path[PATH_MAX];
    uint32_t capacity = sizeof(path);
    if (_NSGetExecutablePath(path, &capacity)) goto fail;
    char *slash = strrchr(path, '/');
    const char suffix[] = "/../Resources/ns.strtab";
    if (!slash || slash - path + sizeof(suffix) > sizeof(path)) goto fail;
    memcpy(slash, suffix, sizeof(suffix));
    FILE *file = fopen(path, "rb");
    if (!file || fseek(file, 0, SEEK_END)) goto fail;
    long size = ftell(file);
    if (size < 8 || size > INT32_MAX || fseek(file, 0, SEEK_SET)) goto fail;
    int32_t *table = malloc(size);
    if (!table || fread(table, 1, size, file) != (size_t)size || fclose(file)) goto fail;
    int32_t count = table[1];
    if (memcmp(table, "NST1", 4) || count < 0 || count > (size - 8) / 5) goto fail;
    const char **strings = calloc(count ? count : 1, sizeof(*strings));
    if (!strings) goto fail;
    const int32_t *lens = table + 2;
    const char *p = (const char *)(lens + count), *end = (const char *)table + size;
    for (int i = 0; i < count; ++i) {
        if (lens[i] < 0 || lens[i] >= end - p || p[lens[i]] != 0) goto fail;
        strings[i] = p;
        p += lens[i] + 1;
    }
    if (p != end) goto fail;
    ns_rt_set_strtab(strings, lens, count);
    return;
fail:
    fputs("ns: missing or invalid development string table\n", stderr);
    exit(1);
}
