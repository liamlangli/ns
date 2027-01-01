#pragma once

// Optional local, disposable compiler records. The build driver scopes the
// directory to the compiler/SDK. Shaders use one file per entry and ARM64
// groups functions by name. Stale, truncated or damaged files are misses.
#if defined(__APPLE__) && defined(__aarch64__)
#include <TargetConditionals.h>
#if TARGET_OS_OSX
#define NS_INCREMENTAL_DARWIN 1
#include <CommonCrypto/CommonDigest.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <limits.h>

typedef CC_SHA256_CTX ns_inc_hash;
typedef struct { u8 bytes[CC_SHA256_DIGEST_LENGTH]; } ns_inc_digest;
static inline ns_inc_hash ns_inc_begin(void) {
    ns_inc_hash h;
    CC_SHA256_Init(&h);
    return h;
}
static inline void ns_inc_bytes(ns_inc_hash *h, const void *p, u32 n) {
    CC_SHA256_Update(h, &n, sizeof(n));
    if (n) CC_SHA256_Update(h, p, n);
}
static inline void ns_inc_string(ns_inc_hash *h, ns_str s) {
    ns_inc_bytes(h, s.data, (u32)s.len);
}
static inline ns_inc_digest ns_inc_end(ns_inc_hash h) {
    ns_inc_digest d;
    CC_SHA256_Final(d.bytes, &h);
    return d;
}
static inline const char *ns_inc_dir(void) {
    const char *dir = getenv("NS_INCREMENTAL_DIR");
    if (!dir || dir[0] != '/' || getenv("NS_NCPU_SKIP") || getenv("NS_DEBUG_SESSION")) return NULL;
    return dir;
}
static inline int ns_inc_path(char *path, const char *dir, const char *kind, ns_str name, i32 variant) {
    ns_inc_hash h = ns_inc_begin();
    ns_inc_string(&h, name);
    ns_inc_bytes(&h, &variant, sizeof(variant));
    ns_inc_digest d = ns_inc_end(h);
    char hex[65];
    static const char digits[] = "0123456789abcdef";
    for (int i = 0; i < 32; ++i) {
        hex[i * 2] = digits[d.bytes[i] >> 4];
        hex[i * 2 + 1] = digits[d.bytes[i] & 15];
    }
    hex[64] = 0;
    int n = snprintf(path, PATH_MAX, "%s/%s-%s", dir, kind, hex);
    return n > 0 && n < PATH_MAX - 12;
}
// Keep the group stable when a body changes or a declaration moves. This
// hash only routes records; full SHA-256 keys decide every cache hit.
#define NS_INC_ARM64_GROUPS 32
#define NS_FRONT_GROUPS 16
static inline u32 ns_inc_arm64_group(ns_str name) {
    u32 hash = 2166136261u;
    for (i32 i = 0; i < name.len; ++i) hash = (hash ^ (u8)name.data[i]) * 16777619u;
    return hash % NS_INC_ARM64_GROUPS;
}
static inline int ns_inc_arm64_path(char *path, const char *dir, u32 group) {
    int n = snprintf(path, PATH_MAX, "%s/arm64-v2-%02u", dir, group);
    return n > 0 && n < PATH_MAX - 12;
}
static inline u8 *ns_inc_load(const char *path, int *length) {
    *length = 0;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return NULL;
    struct stat info;
    u8 *data = NULL;
    if (!fstat(fd, &info) && S_ISREG(info.st_mode) &&
        info.st_size > 32 && info.st_size <= 64 * 1024 * 1024) {
        int size = (int)info.st_size;
        data = malloc(size);
        u8 digest[32];
        if (data && read(fd, data, size) == size &&
            !memcmp(CC_SHA256(data, size - 32, digest), data + size - 32, 32)) {
            *length = size - 32;
        } else {
            free(data);
            data = NULL;
        }
    }
    close(fd);
    return data;
}
static inline void ns_inc_store(const char *path, const void *bytes, int length) {
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s.XXXXXX", path);
    int fd = mkstemp(tmp);
    if (fd < 0) return;
    FILE *f = fdopen(fd, "wb");
    if (!f) { close(fd); unlink(tmp); return; }
    u8 digest[32];
    CC_SHA256(bytes, (CC_LONG)length, digest);
    int ok = fwrite(bytes, 1, length, f) == (size_t)length && fwrite(digest, 1, 32, f) == 32;
    if (fclose(f) || !ok || rename(tmp, path)) unlink(tmp);
}
#endif
#endif
