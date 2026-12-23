#include "ns_project.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#if defined(_WIN32)
#include <direct.h>
#define ns_xcode_mkdir(path) _mkdir(path)
#ifndef S_ISREG
#define S_ISREG(m) (((m) & _S_IFMT) == _S_IFREG)
#endif
#ifndef S_ISDIR
#define S_ISDIR(m) (((m) & _S_IFMT) == _S_IFDIR)
#endif
#ifndef strtok_r
#define strtok_r strtok_s
#endif
#else
#include <unistd.h>
#define ns_xcode_mkdir(path) mkdir(path, 0755)
#endif

#if defined(__APPLE__)
#include <fcntl.h>
#include <sys/wait.h>
#endif

typedef struct ns_xcode_buffer {
    char *data;
    size_t len;
    size_t cap;
} ns_xcode_buffer;

static void ns_xcode_buffer_free(ns_xcode_buffer *buffer) {
    free(buffer->data);
    buffer->data = NULL;
    buffer->len = 0;
    buffer->cap = 0;
}

static ns_bool ns_xcode_buffer_reserve(ns_xcode_buffer *buffer, size_t extra) {
    if (extra > (size_t)-1 - buffer->len - 1) return false;
    size_t required = buffer->len + extra + 1;
    if (required <= buffer->cap) return true;
    size_t cap = buffer->cap ? buffer->cap : 1024;
    while (cap < required) {
        if (cap > (size_t)-1 / 2) {
            cap = required;
            break;
        }
        cap *= 2;
    }
    char *data = (char *)realloc(buffer->data, cap);
    if (!data) return false;
    buffer->data = data;
    buffer->cap = cap;
    return true;
}

static ns_bool ns_xcode_buffer_append_len(ns_xcode_buffer *buffer, const char *text, size_t len) {
    if (!ns_xcode_buffer_reserve(buffer, len)) return false;
    if (len) memcpy(buffer->data + buffer->len, text, len);
    buffer->len += len;
    buffer->data[buffer->len] = '\0';
    return true;
}

static ns_bool ns_xcode_buffer_append(ns_xcode_buffer *buffer, const char *text) {
    return ns_xcode_buffer_append_len(buffer, text, strlen(text));
}

static ns_bool ns_xcode_buffer_appendf(ns_xcode_buffer *buffer, const char *format, ...) {
    va_list args;
    va_start(args, format);
    va_list copy;
    va_copy(copy, args);
    int count = vsnprintf(NULL, 0, format, copy);
    va_end(copy);
    if (count < 0 || !ns_xcode_buffer_reserve(buffer, (size_t)count)) {
        va_end(args);
        return false;
    }
    vsnprintf(buffer->data + buffer->len, (size_t)count + 1, format, args);
    va_end(args);
    buffer->len += (size_t)count;
    return true;
}

static char *ns_xcode_str_dup(ns_str value) {
    if (!value.data || value.len < 0) return NULL;
    char *copy = (char *)malloc((size_t)value.len + 1);
    if (!copy) return NULL;
    memcpy(copy, value.data, (size_t)value.len);
    copy[value.len] = '\0';
    return copy;
}

static char *ns_xcode_path_join(const char *left, const char *right) {
    size_t left_len = strlen(left);
    size_t right_len = strlen(right);
    ns_bool slash = left_len > 0 && left[left_len - 1] != '/';
    char *path = (char *)malloc(left_len + (size_t)slash + right_len + 1);
    if (!path) return NULL;
    memcpy(path, left, left_len);
    if (slash) path[left_len++] = '/';
    memcpy(path + left_len, right, right_len);
    path[left_len + right_len] = '\0';
    return path;
}

static ns_bool ns_xcode_file_exists(const char *path) {
    struct stat info;
    return stat(path, &info) == 0 && S_ISREG(info.st_mode);
}

// `expects_assets` is the project-attribute line the packaged paths of this
// manifest produce, so a project generated for a different set of them, or for
// none, is regenerated rather than left carrying the wrong resources.
#define NS_XCODE_GENERATOR_VERSION "24"

static ns_bool ns_xcode_generated_project_needs_upgrade(const char *path, const char *expects_assets,
                                                        ns_bool expects_app_icon, ns_bool expects_link_native,
                                                        ns_bool expects_link_emu, ns_bool expects_git) {
    FILE *file = fopen(path, "rb");
    if (!file) return false;
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return false;
    }
    long size = ftell(file);
    if (size < 0 || fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        return false;
    }
    char *text = (char *)malloc((size_t)size + 1);
    if (!text) {
        fclose(file);
        return false;
    }
    size_t read = fread(text, 1, (size_t)size, file);
    ns_bool ok = read == (size_t)size && !ferror(file);
    fclose(file);
    text[read] = '\0';
    ns_bool generated_legacy = ok && strstr(text, "4E535052") && strstr(text, "isa = PBXLegacyTarget;") &&
                               strstr(text, "name = \"NS Build\";") && strstr(text, "name = \"NS Test\";") &&
                               !strstr(text, "isa = PBXNativeTarget;");
    ns_bool generated_native_old = ok && strstr(text, "4E535052") && strstr(text, "isa = PBXNativeTarget;") &&
                                   strstr(text, ".nsproject") &&
                                   !strstr(text, "NSProjectGeneratorVersion = " NS_XCODE_GENERATOR_VERSION ";");
    // Tools that reserialize the project (CocoaPods' xcodeproj) drop the quotes
    // around a single-word value, so accept the unquoted spelling as well.
    ns_bool assets_present = !expects_assets || strstr(text, expects_assets);
    if (!assets_present) {
        char *bare = (char *)malloc(strlen(expects_assets) + 1);
        if (bare) {
            char *out = bare;
            for (const char *in = expects_assets; *in; ++in) {
                if (*in != '"') *out++ = *in;
            }
            *out = '\0';
            assets_present = strstr(text, bare) != NULL;
            free(bare);
        }
    }
    ns_bool generated_native_assets_mismatch =
        ok && strstr(text, "NSProjectGeneratorVersion = " NS_XCODE_GENERATOR_VERSION ";") && !assets_present;
    ns_bool generated_native_icon_mismatch =
        ok && strstr(text, "NSProjectGeneratorVersion = " NS_XCODE_GENERATOR_VERSION ";") &&
        ((expects_app_icon && !strstr(text, "App Icon Assets in Resources")) ||
         (!expects_app_icon && strstr(text, "App Icon Assets in Resources")));
    ns_bool generated_native_link_mismatch =
        ok && strstr(text, "NSProjectGeneratorVersion = " NS_XCODE_GENERATOR_VERSION ";") &&
        ((expects_link_native && !strstr(text, "Compile NS Program")) ||
         (!expects_link_native && strstr(text, "Compile NS Program")) ||
         (expects_link_emu && !strstr(text, "Build NS Image")) ||
         (!expects_link_emu && strstr(text, "Build NS Image")));
    ns_bool generated_git_mismatch = ok && strstr(text, "NSProjectGeneratorVersion = " NS_XCODE_GENERATOR_VERSION ";") &&
        (expects_git != (strstr(text, "Native/src/os.git.build.sh") != NULL));
    free(text);
    return generated_legacy || generated_native_old || generated_native_assets_mismatch ||
           generated_native_icon_mismatch || generated_native_link_mismatch || generated_git_mismatch;
}

// `target = "exec"` compiles the program into the portable Apple targets and
// `target = "emu"` builds its ns_cpu image, rather than interpreting
// LinkedProject.ns. Switching the mode rewrites the generated project even
// though ordinary regenerations preserve user edits.
static ns_bool ns_xcode_generated_native_project(const char *path) {
    FILE *file = fopen(path, "rb");
    if (!file) return false;
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return false;
    }
    long size = ftell(file);
    if (size < 0 || fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        return false;
    }
    char *text = (char *)malloc((size_t)size + 1);
    if (!text) {
        fclose(file);
        return false;
    }
    size_t read = fread(text, 1, (size_t)size, file);
    ns_bool ok = read == (size_t)size && !ferror(file);
    fclose(file);
    text[read] = '\0';
    ns_bool generated = ok && strstr(text, "4E535052") &&
                        strstr(text, "NSProjectGeneratorVersion = " NS_XCODE_GENERATOR_VERSION ";") &&
                        strstr(text, "isa = PBXNativeTarget;") && strstr(text, ".nsproject");
    free(text);
    return generated;
}

static ns_bool ns_xcode_dir_exists(const char *path) {
    struct stat info;
    return stat(path, &info) == 0 && S_ISDIR(info.st_mode);
}

static ns_bool ns_xcode_make_dirs(const char *path) {
    if (!path || !path[0]) return false;
    char *copy = (char *)malloc(strlen(path) + 1);
    if (!copy) return false;
    strcpy(copy, path);

    for (char *cursor = copy + 1; *cursor; ++cursor) {
        if (*cursor != '/') continue;
        *cursor = '\0';
        if (copy[0] && !ns_xcode_dir_exists(copy) && ns_xcode_mkdir(copy) != 0 && errno != EEXIST) {
            fprintf(stderr, "project: cannot create directory %s: %s\n", copy, strerror(errno));
            free(copy);
            return false;
        }
        *cursor = '/';
    }
    if (!ns_xcode_dir_exists(copy) && ns_xcode_mkdir(copy) != 0 && errno != EEXIST) {
        fprintf(stderr, "project: cannot create directory %s: %s\n", copy, strerror(errno));
        free(copy);
        return false;
    }
    free(copy);
    return true;
}

static ns_bool ns_xcode_ensure_parent(const char *path) {
    char *copy = (char *)malloc(strlen(path) + 1);
    if (!copy) return false;
    strcpy(copy, path);
    char *slash = strrchr(copy, '/');
    if (!slash) {
        free(copy);
        return true;
    }
    *slash = '\0';
    ns_bool result = ns_xcode_make_dirs(copy);
    free(copy);
    return result;
}

static i32 *ns_xcode_changed_files = NULL;

static ns_bool ns_xcode_file_matches_bytes(const char *path, const char *data, size_t len) {
    struct stat info;
    if (stat(path, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size < 0 || (size_t)info.st_size != len) {
        return false;
    }
    if (len == 0) return true;
    FILE *file = fopen(path, "rb");
    if (!file) return false;
    char chunk[16384];
    size_t offset = 0;
    ns_bool same = true;
    while (offset < len) {
        size_t want = len - offset;
        if (want > sizeof(chunk)) want = sizeof(chunk);
        if (fread(chunk, 1, want, file) != want || memcmp(chunk, data + offset, want) != 0) {
            same = false;
            break;
        }
        offset += want;
    }
    fclose(file);
    return same;
}

static ns_bool ns_xcode_files_match(const char *source, const char *destination) {
    struct stat src_info;
    struct stat dst_info;
    if (stat(source, &src_info) != 0 || !S_ISREG(src_info.st_mode)) return false;
    if (stat(destination, &dst_info) != 0 || !S_ISREG(dst_info.st_mode)) return false;
    if (src_info.st_size != dst_info.st_size) return false;
    FILE *in = fopen(source, "rb");
    if (!in) return false;
    FILE *out = fopen(destination, "rb");
    if (!out) {
        fclose(in);
        return false;
    }
    char a[16384];
    char b[16384];
    ns_bool same = true;
    while (true) {
        size_t na = fread(a, 1, sizeof(a), in);
        size_t nb = fread(b, 1, sizeof(b), out);
        if (na != nb || (na > 0 && memcmp(a, b, na) != 0)) {
            same = false;
            break;
        }
        if (na == 0) break;
    }
    if (ferror(in) || ferror(out)) same = false;
    fclose(in);
    fclose(out);
    return same;
}

static ns_bool ns_xcode_write(const char *path, const char *data, size_t len, ns_bool overwrite) {
    if (!overwrite && ns_xcode_file_exists(path)) return true;
    if (overwrite && ns_xcode_file_matches_bytes(path, data, len)) return true;
    if (!ns_xcode_ensure_parent(path)) return false;
    FILE *file = fopen(path, "wb");
    if (!file) {
        fprintf(stderr, "project: cannot write %s: %s\n", path, strerror(errno));
        return false;
    }
    ns_bool ok = len == 0 || fwrite(data, 1, len, file) == len;
    if (fclose(file) != 0) ok = false;
    if (!ok) fprintf(stderr, "project: failed writing %s\n", path);
    else if (ns_xcode_changed_files) (*ns_xcode_changed_files)++;
    return ok;
}

static ns_bool ns_xcode_copy(const char *source, const char *destination) {
    if (ns_xcode_files_match(source, destination)) return true;
    FILE *input = fopen(source, "rb");
    if (!input) {
        fprintf(stderr, "project: required runtime SDK file is missing: %s\n", source);
        return false;
    }
    if (!ns_xcode_ensure_parent(destination)) {
        fclose(input);
        return false;
    }
    FILE *output = fopen(destination, "wb");
    if (!output) {
        fprintf(stderr, "project: cannot write %s: %s\n", destination, strerror(errno));
        fclose(input);
        return false;
    }
    char chunk[16384];
    size_t count;
    ns_bool ok = true;
    while ((count = fread(chunk, 1, sizeof(chunk), input)) != 0) {
        if (fwrite(chunk, 1, count, output) != count) {
            ok = false;
            break;
        }
    }
    if (ferror(input)) ok = false;
    if (fclose(input) != 0) ok = false;
    if (fclose(output) != 0) ok = false;
    if (!ok) fprintf(stderr, "project: failed copying %s to %s\n", source, destination);
    else if (ns_xcode_changed_files) (*ns_xcode_changed_files)++;
    return ok;
}

#if defined(__APPLE__)
static ns_bool ns_xcode_resize_icon(const char *source, const char *destination, unsigned pixels, const char *format) {
    struct stat src_info;
    struct stat dst_info;
    if (stat(source, &src_info) == 0 && S_ISREG(src_info.st_mode) &&
        stat(destination, &dst_info) == 0 && S_ISREG(dst_info.st_mode) &&
        dst_info.st_size > 0 && dst_info.st_mtime >= src_info.st_mtime) {
        return true;
    }
    char size[16];
    snprintf(size, sizeof(size), "%u", pixels);
    pid_t child = fork();
    if (child < 0) {
        fprintf(stderr, "project: cannot start icon conversion: %s\n", strerror(errno));
        return false;
    }
    if (child == 0) {
        int quiet = open("/dev/null", O_WRONLY);
        if (quiet >= 0) {
            dup2(quiet, STDOUT_FILENO);
            close(quiet);
        }
        execl("/usr/bin/sips", "sips", "-s", "format", format, "-z", size, size, source, "--out", destination,
              (char *)NULL);
        _exit(127);
    }
    int status = 0;
    while (waitpid(child, &status, 0) < 0) {
        if (errno == EINTR) continue;
        fprintf(stderr, "project: failed waiting for icon conversion: %s\n", strerror(errno));
        return false;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "project: failed converting app icon %s\n", source);
        return false;
    }
    if (ns_xcode_changed_files) (*ns_xcode_changed_files)++;
    return true;
}
#endif

static ns_bool ns_xcode_write_app_icon(const ns_project_spec *spec, const char *managed_root) {
    if (!spec->icon.data || spec->icon.len <= 0) return true;

#if !defined(__APPLE__)
    ns_unused(managed_root);
    fprintf(stderr, "project: Xcode app icon generation requires macOS\n");
    return false;
#else
    char *source = ns_xcode_str_dup(spec->icon);
    char *resources = ns_xcode_path_join(managed_root, "Resources");
    char *catalog = resources ? ns_xcode_path_join(resources, "Assets.xcassets") : NULL;
    char *appicon = catalog ? ns_xcode_path_join(catalog, "AppIcon.appiconset") : NULL;
    char *vision = catalog ? ns_xcode_path_join(catalog, "AppIcon.solidimagestack") : NULL;
    char *front = vision ? ns_xcode_path_join(vision, "Front.solidimagestacklayer") : NULL;
    char *middle = vision ? ns_xcode_path_join(vision, "Middle.solidimagestacklayer") : NULL;
    char *back = vision ? ns_xcode_path_join(vision, "Back.solidimagestacklayer") : NULL;
    char *front_content = front ? ns_xcode_path_join(front, "Content.imageset") : NULL;
    char *middle_content = middle ? ns_xcode_path_join(middle, "Content.imageset") : NULL;
    char *back_content = back ? ns_xcode_path_join(back, "Content.imageset") : NULL;
    ns_bool ok = source && resources && catalog && appicon && vision && front && middle && back && front_content &&
                 middle_content && back_content;
    if (!ok || !ns_xcode_file_exists(source)) {
        fprintf(stderr, "project: icon file not found: %s\n", source ? source : "(null)");
        ok = false;
        goto cleanup;
    }

    static const char catalog_contents[] =
        "{\n"
        "  \"info\" : {\n"
        "    \"author\" : \"ns\",\n"
        "    \"version\" : 1\n"
        "  }\n"
        "}\n";
    static const char appicon_contents[] =
        "{\n"
        "  \"images\" : [\n"
        "    { \"filename\" : \"AppIcon-mac-16.png\", \"idiom\" : \"mac\", \"scale\" : \"1x\", \"size\" : \"16x16\" },\n"
        "    { \"filename\" : \"AppIcon-mac-16@2x.png\", \"idiom\" : \"mac\", \"scale\" : \"2x\", \"size\" : \"16x16\" },\n"
        "    { \"filename\" : \"AppIcon-mac-32.png\", \"idiom\" : \"mac\", \"scale\" : \"1x\", \"size\" : \"32x32\" },\n"
        "    { \"filename\" : \"AppIcon-mac-32@2x.png\", \"idiom\" : \"mac\", \"scale\" : \"2x\", \"size\" : \"32x32\" },\n"
        "    { \"filename\" : \"AppIcon-mac-128.png\", \"idiom\" : \"mac\", \"scale\" : \"1x\", \"size\" : \"128x128\" },\n"
        "    { \"filename\" : \"AppIcon-mac-128@2x.png\", \"idiom\" : \"mac\", \"scale\" : \"2x\", \"size\" : \"128x128\" },\n"
        "    { \"filename\" : \"AppIcon-mac-256.png\", \"idiom\" : \"mac\", \"scale\" : \"1x\", \"size\" : \"256x256\" },\n"
        "    { \"filename\" : \"AppIcon-mac-256@2x.png\", \"idiom\" : \"mac\", \"scale\" : \"2x\", \"size\" : \"256x256\" },\n"
        "    { \"filename\" : \"AppIcon-mac-512.png\", \"idiom\" : \"mac\", \"scale\" : \"1x\", \"size\" : \"512x512\" },\n"
        "    { \"filename\" : \"AppIcon-mac-512@2x.png\", \"idiom\" : \"mac\", \"scale\" : \"2x\", \"size\" : \"512x512\" },\n"
        "    { \"filename\" : \"AppIcon-ios-1024.png\", \"idiom\" : \"universal\", \"platform\" : \"ios\", \"size\" : \"1024x1024\" }\n"
        "  ],\n"
        "  \"info\" : { \"author\" : \"ns\", \"version\" : 1 }\n"
        "}\n";
    static const char vision_contents[] =
        "{\n"
        "  \"info\" : { \"author\" : \"ns\", \"version\" : 1 },\n"
        "  \"layers\" : [\n"
        "    { \"filename\" : \"Front.solidimagestacklayer\" },\n"
        "    { \"filename\" : \"Middle.solidimagestacklayer\" },\n"
        "    { \"filename\" : \"Back.solidimagestacklayer\" }\n"
        "  ]\n"
        "}\n";
    static const char layer_contents[] =
        "{ \"info\" : { \"author\" : \"ns\", \"version\" : 1 } }\n";
    static const char empty_vision_image[] =
        "{\n"
        "  \"images\" : [ { \"idiom\" : \"vision\", \"scale\" : \"2x\" } ],\n"
        "  \"info\" : { \"author\" : \"ns\", \"version\" : 1 }\n"
        "}\n";
    static const char vision_image[] =
        "{\n"
        "  \"images\" : [ { \"filename\" : \"AppIcon-vision-1024.jpg\", \"idiom\" : \"vision\", \"scale\" : \"2x\" } ],\n"
        "  \"info\" : { \"author\" : \"ns\", \"version\" : 1 }\n"
        "}\n";

#define NS_XCODE_WRITE_JSON(root, name, contents) do { \
        char *json_path = ns_xcode_path_join((root), (name)); \
        if (!json_path || !ns_xcode_write(json_path, (contents), sizeof(contents) - 1, true)) ok = false; \
        free(json_path); \
        if (!ok) goto cleanup; \
    } while (0)

    NS_XCODE_WRITE_JSON(catalog, "Contents.json", catalog_contents);
    NS_XCODE_WRITE_JSON(appicon, "Contents.json", appicon_contents);
    NS_XCODE_WRITE_JSON(vision, "Contents.json", vision_contents);
    NS_XCODE_WRITE_JSON(front, "Contents.json", layer_contents);
    NS_XCODE_WRITE_JSON(middle, "Contents.json", layer_contents);
    NS_XCODE_WRITE_JSON(back, "Contents.json", layer_contents);
    NS_XCODE_WRITE_JSON(front_content, "Contents.json", empty_vision_image);
    NS_XCODE_WRITE_JSON(middle_content, "Contents.json", vision_image);
    NS_XCODE_WRITE_JSON(back_content, "Contents.json", vision_image);
#undef NS_XCODE_WRITE_JSON

    static const char *const mac_names[] = {
        "AppIcon-mac-16.png", "AppIcon-mac-16@2x.png", "AppIcon-mac-32.png", "AppIcon-mac-32@2x.png",
        "AppIcon-mac-128.png", "AppIcon-mac-128@2x.png", "AppIcon-mac-256.png", "AppIcon-mac-256@2x.png",
        "AppIcon-mac-512.png", "AppIcon-mac-512@2x.png",
    };
    static const unsigned mac_pixels[] = {16, 32, 32, 64, 128, 256, 256, 512, 512, 1024};
    for (size_t i = 0; i < sizeof(mac_pixels) / sizeof(mac_pixels[0]); ++i) {
        char *destination = ns_xcode_path_join(appicon, mac_names[i]);
        ok = destination && ns_xcode_resize_icon(source, destination, mac_pixels[i], "png");
        free(destination);
        if (!ok) goto cleanup;
    }
    char *ios_icon = ns_xcode_path_join(appicon, "AppIcon-ios-1024.png");
    char *vision_middle_icon = ns_xcode_path_join(middle_content, "AppIcon-vision-1024.jpg");
    char *vision_back_icon = ns_xcode_path_join(back_content, "AppIcon-vision-1024.jpg");
    ok = ios_icon && vision_middle_icon && vision_back_icon && ns_xcode_resize_icon(source, ios_icon, 1024, "png") &&
         ns_xcode_resize_icon(source, vision_middle_icon, 1024, "jpeg") &&
         ns_xcode_resize_icon(source, vision_back_icon, 1024, "jpeg");
    free(ios_icon);
    free(vision_middle_icon);
    free(vision_back_icon);

cleanup:
    free(source);
    free(resources);
    free(catalog);
    free(appicon);
    free(vision);
    free(front);
    free(middle);
    free(back);
    free(front_content);
    free(middle_content);
    free(back_content);
    return ok;
#endif
}

static char *ns_xcode_escape(const char *text) {
    ns_xcode_buffer escaped = {0};
    for (const unsigned char *p = (const unsigned char *)text; *p; ++p) {
        switch (*p) {
        case '\\':
            if (!ns_xcode_buffer_append(&escaped, "\\\\")) goto fail;
            break;
        case '"':
            if (!ns_xcode_buffer_append(&escaped, "\\\"")) goto fail;
            break;
        case '\n':
            if (!ns_xcode_buffer_append(&escaped, "\\n")) goto fail;
            break;
        case '\r':
            if (!ns_xcode_buffer_append(&escaped, "\\r")) goto fail;
            break;
        case '\t':
            if (!ns_xcode_buffer_append(&escaped, "\\t")) goto fail;
            break;
        default:
            if (!ns_xcode_buffer_append_len(&escaped, (const char *)p, 1)) goto fail;
            break;
        }
    }
    if (!escaped.data) {
        escaped.data = (char *)calloc(1, 1);
        if (!escaped.data) return NULL;
    }
    return escaped.data;
fail:
    ns_xcode_buffer_free(&escaped);
    return NULL;
}

static char *ns_xcode_xcconfig_quote(const char *text) {
    ns_xcode_buffer quoted = {0};
    for (const char *p = text; *p; ++p) {
        if (*p == '\\' || *p == '"' || *p == ' ' || *p == '\t' || *p == '#') {
            if (!ns_xcode_buffer_append(&quoted, "\\")) goto fail;
        }
        if (*p == '$' && !ns_xcode_buffer_append(&quoted, "$")) goto fail;
        if (!ns_xcode_buffer_append_len(&quoted, p, 1)) goto fail;
    }
    if (!quoted.data) {
        quoted.data = (char *)calloc(1, 1);
        if (!quoted.data) return NULL;
    }
    return quoted.data;
fail:
    ns_xcode_buffer_free(&quoted);
    return NULL;
}

static char *ns_xcode_xml_escape(const char *text) {
    ns_xcode_buffer escaped = {0};
    for (const char *p = text; *p; ++p) {
        const char *replacement = NULL;
        switch (*p) {
        case '&': replacement = "&amp;"; break;
        case '<': replacement = "&lt;"; break;
        case '>': replacement = "&gt;"; break;
        case '"': replacement = "&quot;"; break;
        case '\'': replacement = "&apos;"; break;
        default: break;
        }
        if (replacement) {
            if (!ns_xcode_buffer_append(&escaped, replacement)) goto fail;
        } else if (!ns_xcode_buffer_append_len(&escaped, p, 1)) {
            goto fail;
        }
    }
    if (!escaped.data) {
        escaped.data = (char *)calloc(1, 1);
        if (!escaped.data) return NULL;
    }
    return escaped.data;
fail:
    ns_xcode_buffer_free(&escaped);
    return NULL;
}

static void ns_xcode_id(char out[25], unsigned group, unsigned index) {
    snprintf(out, 25, "%08X%08X%08X", 0x4E535052u, group, index);
}

typedef struct ns_xcode_signing_teams {
    char *values[3][2];
} ns_xcode_signing_teams;

static char *ns_xcode_read_development_team(const char *path, unsigned target, unsigned variant) {
    FILE *file = fopen(path, "rb");
    if (!file) return NULL;
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return NULL;
    }
    long size = ftell(file);
    if (size < 0 || fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        return NULL;
    }
    char *text = (char *)malloc((size_t)size + 1);
    if (!text) {
        fclose(file);
        return NULL;
    }
    size_t read = fread(text, 1, (size_t)size, file);
    ns_bool ok = read == (size_t)size && !ferror(file);
    fclose(file);
    text[read] = '\0';
    if (!ok) {
        free(text);
        return NULL;
    }

    char id[25];
    char marker[64];
    ns_xcode_id(id, 72, target * 10 + variant);
    snprintf(marker, sizeof(marker), "%s /* %s */ = {", id, variant == 1 ? "Debug" : "Release");
    char *configuration = strstr(text, marker);
    char *configuration_end = configuration ? strstr(configuration, "\n\t\t};") : NULL;
    static const char setting[] = "DEVELOPMENT_TEAM = ";
    char *value = configuration ? strstr(configuration, setting) : NULL;
    if (!value || !configuration_end || value >= configuration_end) {
        free(text);
        return NULL;
    }
    value += sizeof(setting) - 1;
    ns_bool quoted = *value == '"';
    if (quoted) ++value;
    char *end = quoted ? strchr(value, '"') : strchr(value, ';');
    if (!end || end > configuration_end) {
        free(text);
        return NULL;
    }
    while (end > value && isspace((unsigned char)end[-1])) --end;
    if (end == value) {
        free(text);
        return NULL;
    }
    for (char *p = value; p < end; ++p) {
        if (!isalnum((unsigned char)*p) && *p != '-' && *p != '_' && *p != '.') {
            free(text);
            return NULL;
        }
    }
    size_t len = (size_t)(end - value);
    char *team = (char *)malloc(len + 1);
    if (team) {
        memcpy(team, value, len);
        team[len] = '\0';
    }
    free(text);
    return team;
}

static void ns_xcode_read_signing_teams(const char *path, ns_xcode_signing_teams *teams) {
    for (unsigned target = 1; target <= 3; ++target) {
        for (unsigned variant = 1; variant <= 2; ++variant) {
            teams->values[target - 1][variant - 1] = ns_xcode_read_development_team(path, target, variant);
        }
    }
}

static void ns_xcode_signing_teams_free(ns_xcode_signing_teams *teams) {
    for (unsigned target = 0; target < 3; ++target) {
        for (unsigned variant = 0; variant < 2; ++variant) free(teams->values[target][variant]);
    }
}

static const char *const ns_xcode_runtime_sources[] = {
    "ns_fmt.c",
    "ns_type.c",
    "ns_profile.c",
    "ns_profile_live.c",
    "ns_os.c",
    "ns_token.c",
    "ns_ast.c",
    "ns_ast_stmt.c",
    "ns_ast_expr.c",
    "ns_ast_print.c",
    "ns_vm_parse.c",
    "ns_vm_eval.c",
    "ns_task.c",
    "ns_vm_lib.c",
    "ns_embedded_ffi.c",
    "ns_vm_print.c",
    "ns_shader.c",
    "ns_wgsl.c",
    "ns_native_rt.c",
    "ns_cpu.c",
    "ns_patch.c",
};

static const char *const ns_xcode_feature_sources[] = {
    "io.c",
    "io.image.apple.c",
    "net.c",
    "secure.c",
    "os.c",
    "os.git.c",
    "os.ssh.c",
    "os.osx.m",
    "os.ios.m",
    "os.haptic.apple.m",
    "os.motion.apple.m",
    "view.c",
    "view.osx.m",
    "view.ios.m",
    "view.gamepad.apple.m",
    "view.hands.vision.swift",
    "gpu.c",
    "gpu.metal.m",
    "ui.c",
    "storage.db.c",
    "storage.cache.c",
    "storage.apple.m",
    "compress.c",
    "audio.apple.m",
    "camera.apple.m",
    "sono.c",
};

static const char *const ns_xcode_feature_headers[] = {
    "io.internal.h",
    "net.h",
    "secure.h",
    "os.h",
    "view.h",
    "gpu.h",
    "gpu_const.h",
    "storage.h",
    "storage.internal.h",
    "compress.h",
    "audio.h",
    "camera.h",
    "sono.h",
};

static const char *const ns_xcode_resource_modules[] = {
    "std.ns", "shader.ns", "simd.ns", "task.ns", "view.ns", "ui.ns", "os.ns", "gpu.ns", "io.ns", "net.ns",
    "secure.ns", "storage.ns", "compress.ns", "audio.ns", "camera.ns",
    "sono.ns", "nn.ns", "trace.ns", "nsfont.ns",
    "safetensors.ns", "whisper_ops.ns", "whisper_encoder.ns", "whisper_decoder.ns",
    "whisper_tokenizer.ns", "whisper.ns",
};

static const char *const ns_xcode_ui_assets[] = {
    "latin_mono.nsfont",
    "pingfang_sc.nsfont",
};

static const char *const ns_xcode_runtime_headers[] = {
    "ns_type.h",
    "ns_fmt.h",
    "ns_token.h",
    "ns_ast.h",
    "ns_vm.h",
    "ns_shader.h",
    "ns_wgsl.h",
    "ns_workgroup.h",
    "ns_profile.h",
    "ns_profile_live.h",
    "ns_native_rt.h",
    "ns_fp4.h",
    "ns_cpu.h",
    "ns_cpu_isa.h",
    "os/ns_os.h",
    "ns_dl.h",
    "ns_patch.h",
    "ns_sha256_core.h",
};

static const size_t ns_xcode_runtime_source_count = sizeof(ns_xcode_runtime_sources) / sizeof(ns_xcode_runtime_sources[0]);
static const size_t ns_xcode_runtime_header_count = sizeof(ns_xcode_runtime_headers) / sizeof(ns_xcode_runtime_headers[0]);
static const size_t ns_xcode_feature_source_count = sizeof(ns_xcode_feature_sources) / sizeof(ns_xcode_feature_sources[0]);
static const size_t ns_xcode_feature_header_count = sizeof(ns_xcode_feature_headers) / sizeof(ns_xcode_feature_headers[0]);
static const size_t ns_xcode_resource_module_count = sizeof(ns_xcode_resource_modules) / sizeof(ns_xcode_resource_modules[0]);
static const size_t ns_xcode_ui_asset_count = sizeof(ns_xcode_ui_assets) / sizeof(ns_xcode_ui_assets[0]);

// File ids. Each group of files starts at its own base so a list growing
// never runs into the next one; a build file id is `target * 1000 + file`,
// so every file id stays below 1000.
#define NS_XCODE_RUNTIME_SOURCE_BASE 10u
#define NS_XCODE_FEATURE_SOURCE_BASE 100u
#define NS_XCODE_RESOURCE_FILE_BASE 300u
#define NS_XCODE_UI_ASSET_FILE_BASE 400u
#define NS_XCODE_PROJECT_SOURCE_FILE_ID 500u
#define NS_XCODE_APP_ICON_FILE_ID 502u
#define NS_XCODE_PROJECT_ASSET_FILE_BASE 600u
#define NS_XCODE_PROJECT_ASSET_MAX 64u
#define NS_XCODE_BUILD_FILE_STRIDE 1000u

_Static_assert(sizeof(ns_xcode_runtime_sources) / sizeof(ns_xcode_runtime_sources[0]) <=
                   NS_XCODE_FEATURE_SOURCE_BASE - NS_XCODE_RUNTIME_SOURCE_BASE,
               "runtime source ids overlap the feature sources");
_Static_assert(sizeof(ns_xcode_feature_sources) / sizeof(ns_xcode_feature_sources[0]) <=
                   NS_XCODE_RESOURCE_FILE_BASE - NS_XCODE_FEATURE_SOURCE_BASE,
               "feature source ids overlap the resource modules");
_Static_assert(sizeof(ns_xcode_resource_modules) / sizeof(ns_xcode_resource_modules[0]) <=
                   NS_XCODE_UI_ASSET_FILE_BASE - NS_XCODE_RESOURCE_FILE_BASE + 3,
               "resource module ids overlap the UI assets");
_Static_assert(sizeof(ns_xcode_ui_assets) / sizeof(ns_xcode_ui_assets[0]) <=
                   NS_XCODE_PROJECT_SOURCE_FILE_ID - NS_XCODE_UI_ASSET_FILE_BASE,
               "UI asset ids overlap the project source folder");
_Static_assert(NS_XCODE_PROJECT_ASSET_FILE_BASE + NS_XCODE_PROJECT_ASSET_MAX <= NS_XCODE_BUILD_FILE_STRIDE,
               "file ids must stay below the build file stride");

static unsigned ns_xcode_project_asset_file_id(unsigned index) {
    return NS_XCODE_PROJECT_ASSET_FILE_BASE + index;
}

// The packaged paths of one project, resolved to what exists on disk.
typedef struct ns_xcode_assets {
    char *path[NS_XCODE_PROJECT_ASSET_MAX];  // absolute
    const char *name[NS_XCODE_PROJECT_ASSET_MAX];  // the last component of path
    ns_bool is_dir[NS_XCODE_PROJECT_ASSET_MAX];
    unsigned count;
} ns_xcode_assets;

// std.ns, shader.ns and simd.ns keep the fixed ids 5-7 of the managed group.
static unsigned ns_xcode_resource_file_id(size_t index) {
    return index < 3 ? 5u + (unsigned)index : NS_XCODE_RESOURCE_FILE_BASE + (unsigned)index - 3u;
}

static unsigned ns_xcode_asset_file_id(size_t index) {
    return NS_XCODE_UI_ASSET_FILE_BASE + (unsigned)index;
}

static ns_bool ns_xcode_copy_relative(const char *runtime_root, const char *managed_root, const char *from_dir,
                                      const char *to_dir, const char *relative) {
    char *from_root = ns_xcode_path_join(runtime_root, from_dir);
    char *to_root = ns_xcode_path_join(managed_root, to_dir);
    char *source = from_root ? ns_xcode_path_join(from_root, relative) : NULL;
    char *destination = to_root ? ns_xcode_path_join(to_root, relative) : NULL;
    ns_bool ok = source && destination && ns_xcode_copy(source, destination);
    free(from_root);
    free(to_root);
    free(source);
    free(destination);
    return ok;
}

static ns_bool ns_xcode_copy_ref(const char *runtime_root, const char *managed_root, const char *name) {
    char *ref_root = ns_xcode_path_join(runtime_root, "ref");
    char *source = ref_root ? ns_xcode_path_join(ref_root, name) : NULL;
    if (!source || !ns_xcode_file_exists(source)) {
        free(ref_root);
        free(source);
        ref_root = ns_xcode_path_join(runtime_root, "lib");
        source = ref_root ? ns_xcode_path_join(ref_root, name) : NULL;
    }
    char *resources = ns_xcode_path_join(managed_root, "Resources");
    char *destination = resources ? ns_xcode_path_join(resources, name) : NULL;
    ns_bool ok = source && destination && ns_xcode_copy(source, destination);
    free(ref_root);
    free(source);
    free(resources);
    free(destination);
    return ok;
}

static ns_bool ns_xcode_copy_feature(const char *runtime_root, const char *managed_root, const char *from_dir,
                                     const char *to_dir, const char *name) {
    char *feature_root = ns_xcode_path_join(runtime_root, "feature");
    char *source_root = feature_root ? ns_xcode_path_join(feature_root, from_dir) : NULL;
    char *source = source_root ? ns_xcode_path_join(source_root, name) : NULL;
    if (!source || !ns_xcode_file_exists(source)) {
        free(source_root);
        free(source);
        source_root = ns_xcode_path_join(runtime_root, "lib");
        char *nested = source_root ? ns_xcode_path_join(source_root, from_dir) : NULL;
        free(source_root);
        source_root = nested;
        source = source_root ? ns_xcode_path_join(source_root, name) : NULL;
    }
    char *destination_root = ns_xcode_path_join(managed_root, to_dir);
    char *destination = destination_root ? ns_xcode_path_join(destination_root, name) : NULL;
    ns_bool ok = source && destination && ns_xcode_copy(source, destination);
    free(feature_root);
    free(source_root);
    free(source);
    free(destination_root);
    free(destination);
    return ok;
}

static ns_bool ns_xcode_copy_ui_asset(const char *runtime_root, const char *managed_root, const char *name) {
    char *ref = ns_xcode_path_join(runtime_root, "feature/assets");
    char *source = ref ? ns_xcode_path_join(ref, name) : NULL;
    if (!source || !ns_xcode_file_exists(source)) {
        free(ref);
        free(source);
        ref = ns_xcode_path_join(runtime_root, "ref/assets");
        source = ref ? ns_xcode_path_join(ref, name) : NULL;
    }
    if (!source || !ns_xcode_file_exists(source)) {
        free(ref);
        free(source);
        ref = ns_xcode_path_join(runtime_root, "lib/assets");
        source = ref ? ns_xcode_path_join(ref, name) : NULL;
    }
    char *resources = ns_xcode_path_join(managed_root, "Resources");
    char *destination = resources ? ns_xcode_path_join(resources, name) : NULL;
    ns_bool ok = source && destination && ns_xcode_copy(source, destination);
    free(ref);
    free(source);
    free(resources);
    free(destination);
    return ok;
}

static ns_bool ns_xcode_validate_modules(const char *linked_source) {
    const char *line = linked_source;
    while (*line) {
        const char *end = strchr(line, '\n');
        if (!end) end = line + strlen(line);
        const char *p = line;
        while (*p == ' ' || *p == '\t') ++p;
        if ((size_t)(end - p) < 4 || strncmp(p, "use", 3) != 0 || (p[3] != ' ' && p[3] != '\t')) {
            line = *end ? end + 1 : end;
            continue;
        }
        p += 3;
        while (p < end && (*p == ' ' || *p == '\t')) ++p;
        const char *start = p;
        while (p < end && ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_')) ++p;
        size_t len = (size_t)(p - start);
        if ((len == 3 && strncmp(start, "std", len) == 0) || (len == 4 && strncmp(start, "task", len) == 0) ||
            (len == 6 && strncmp(start, "shader", len) == 0) || (len == 5 && strncmp(start, "trace", len) == 0) ||
            (len == 4 && strncmp(start, "simd", len) == 0) || (len == 4 && strncmp(start, "view", len) == 0) ||
            (len == 2 && strncmp(start, "nn", len) == 0) || (len == 2 && strncmp(start, "ui", len) == 0) || (len == 2 && strncmp(start, "os", len) == 0) ||
            (len == 3 && strncmp(start, "gpu", len) == 0) || (len == 2 && strncmp(start, "io", len) == 0) ||
            (len == 6 && strncmp(start, "secure", len) == 0) || (len == 3 && strncmp(start, "net", len) == 0) || (len == 7 && strncmp(start, "storage", len) == 0) ||
            (len == 8 && strncmp(start, "compress", len) == 0) || (len == 5 && strncmp(start, "audio", len) == 0) || (len == 6 && strncmp(start, "camera", len) == 0) ||
            (len == 4 && strncmp(start, "sono", len) == 0) ||
            (len == 6 && strncmp(start, "nsfont", len) == 0) ||
            (len == 11 && strncmp(start, "safetensors", len) == 0) ||
            (len == 11 && strncmp(start, "whisper_ops", len) == 0) ||
            (len == 15 && strncmp(start, "whisper_encoder", len) == 0) ||
            (len == 15 && strncmp(start, "whisper_decoder", len) == 0) ||
            (len == 17 && strncmp(start, "whisper_tokenizer", len) == 0) ||
            (len == 7 && strncmp(start, "whisper", len) == 0)) {
            line = *end ? end + 1 : end;
            continue;
        }
        fprintf(stderr,
                "project: module '%.*s' requires external FFI, which generated Apple apps do not support; "
                "use only embedded Apple modules std, nn, task, shader, simd, trace, view, ui, os, gpu, io, net, secure, storage, compress, audio, camera, and sono\n",
                (int)len, start);
        return false;
    }
    return true;
}

// `s` as the body of a C string literal.
static ns_bool ns_xcode_append_c_string(ns_xcode_buffer *buffer, ns_str s) {
    for (i32 i = 0; i < s.len; i++) {
        unsigned char c = (unsigned char)s.data[i];
        ns_bool ok = c == '"' || c == '\\' ? ns_xcode_buffer_appendf(buffer, "\\%c", c)
                     : c < 0x20 || c >= 0x7f ? ns_xcode_buffer_appendf(buffer, "\\%03o", c)
                                             : ns_xcode_buffer_appendf(buffer, "%c", c);
        if (!ok) return false;
    }
    return true;
}

// How an interpreted app enters its resource directory and finds the program
// file. With a manifest `patch` URL it first brings itself up to the newest
// published patch (doc/patch.md) and runs from that snapshot; NS_PATCH_URL in
// the environment overrides the URL for testing. `ns_app_fallback` sends a
// patched app back to the files it shipped with when the patch cannot load.
static ns_bool ns_xcode_append_app_enter(ns_xcode_buffer *out, const ns_project_spec *spec) {
    if (spec->patch_url.len == 0) {
        return ns_xcode_buffer_appendf(out,
            "static char ns_app_status[1024];\n"
            "\n"
            "static int ns_app_enter(const char *resource_root, const char *code, char *program, size_t size) {\n"
            "    if (chdir(resource_root) != 0) {\n"
            "        snprintf(ns_app_status, sizeof(ns_app_status), \"Could not enter resource directory: %%s\", resource_root);\n"
            "        fprintf(stderr, \"ns: %%s\\n\", ns_app_status);\n"
            "        return 0;\n"
            "    }\n"
            "    snprintf(program, size, \"%%s/%%s\", resource_root, code);\n"
            "    return 1;\n"
            "}\n"
            "\n"
            "__attribute__((unused)) static int ns_app_fallback(const char *resource_root, const char *code, char *program, size_t size) {\n"
            "    (void)resource_root; (void)code; (void)program; (void)size;\n"
            "    return 0;\n"
            "}\n"
            "\n");
    }
    ns_bool ok = ns_xcode_buffer_appendf(out, "#include \"ns_patch.h\"\n\nstatic const char ns_app_patch_url[] = \"") &&
                 ns_xcode_append_c_string(out, spec->patch_url) &&
                 ns_xcode_buffer_appendf(out, "\";\nstatic const char ns_app_patch_name[] = \"") &&
                 ns_xcode_append_c_string(out, spec->patch_name) &&
                 ns_xcode_buffer_appendf(out, "\";\nstatic const char ns_app_patch_base_label[] = \"") &&
                 ns_xcode_append_c_string(out, spec->patch_base_label) &&
                 ns_xcode_buffer_appendf(out, "\";\nstatic const unsigned ns_app_patch_base = %uu;\n", spec->patch_base_version);
    return ok && ns_xcode_buffer_appendf(out,
        "static const int ns_app_patch_mode = %s;\n"
        "static unsigned ns_app_patch_version;\n"
        "static char ns_app_status[1024];\n"
        "\n"
        "static int ns_app_enter(const char *resource_root, const char *code, char *program, size_t size) {\n"
        "    const char *url = getenv(\"NS_PATCH_URL\");\n"
        "    ns_patch_config config = {0};\n"
        "    config.url = url && url[0] ? url : ns_app_patch_url;\n"
        "    config.name = ns_app_patch_name;\n"
        "    config.mode = (ns_patch_mode)ns_app_patch_mode;\n"
        "    config.base_dir = resource_root;\n"
        "    config.base_version = ns_app_patch_base;\n"
        "    config.base_label = ns_app_patch_base_label;\n"
        "    ns_patch_state state;\n"
        "    ns_patch_update(&config, &state);\n"
        "    fprintf(stdout, \"ns: %%s\\n\", state.message);\n"
        "    ns_app_patch_version = state.patched ? state.version : 0;\n"
        "    ns_patch_publish_version(state.version);\n"
        "    ns_patch_publish_label(state.label);\n"
        "    const char *root = state.patched ? state.root : resource_root;\n"
        "    if (chdir(root) != 0) {\n"
        "        snprintf(ns_app_status, sizeof(ns_app_status), \"Could not enter resource directory: %%s\", root);\n"
        "        fprintf(stderr, \"ns: %%s\\n\", ns_app_status);\n"
        "        return 0;\n"
        "    }\n"
        "    if (state.patched) snprintf(program, size, \"%%s\", state.code);\n"
        "    else snprintf(program, size, \"%%s/%%s\", resource_root, code);\n"
        "    return 1;\n"
        "}\n"
        "\n"
        "// The installed patch does not load: forget it and run the shipped files.\n"
        "__attribute__((unused)) static int ns_app_fallback(const char *resource_root, const char *code, char *program, size_t size) {\n"
        "    if (ns_app_patch_version == 0) return 0;\n"
        "    fprintf(stderr, \"ns: patch %%u does not load; running the shipped program\\n\", ns_app_patch_version);\n"
        "    ns_patch_discard(NULL, ns_app_patch_name, ns_app_patch_version);\n"
        "    ns_app_patch_version = 0;\n"
        "    ns_patch_publish_version(ns_app_patch_base);\n"
        "    ns_patch_publish_label(ns_app_patch_base_label);\n"
        "    if (chdir(resource_root) != 0) return 0;\n"
        "    snprintf(program, size, \"%%s/%%s\", resource_root, code);\n"
        "    return 1;\n"
        "}\n"
        "\n", spec->link_emu ? "NS_PATCH_MODE_EMU" : "NS_PATCH_MODE_EVAL");
}

static ns_bool ns_xcode_append_file(ns_xcode_buffer *out, const char *path) {
    FILE *input = fopen(path, "rb");
    if (!input) return false;
    char chunk[4096];
    size_t count;
    ns_bool ok = true;
    while ((count = fread(chunk, 1, sizeof(chunk), input)) != 0) {
        if (!ns_xcode_buffer_append_len(out, chunk, count)) {
            ok = false;
            break;
        }
    }
    if (ferror(input)) ok = false;
    if (fclose(input) != 0) ok = false;
    return ok;
}

// An optional project view shares the existing Swift source build entry so
// adding or removing the overlay does not replace the user's Xcode project.
static ns_bool ns_xcode_add_ios_overlay(const ns_project_spec *spec, const char *swift) {
    char *root = ns_xcode_str_dup(spec->root);
    char *overlay = root ? ns_xcode_path_join(root, "apple/NSAppOverlay.swift") : NULL;
    free(root);
    if (!overlay) return false;
    if (!ns_xcode_file_exists(overlay)) {
        free(overlay);
        return true;
    }

    ns_xcode_buffer base = {0};
    ns_xcode_buffer result = {0};
    const char marker[] = "                // NS_PROJECT_IOS_OVERLAY";
    ns_bool ok = ns_xcode_append_file(&base, swift) && base.data;
    const char *slot = ok ? strstr(base.data, marker) : NULL;
    ok = slot && ns_xcode_buffer_append_len(&result, base.data, (size_t)(slot - base.data)) &&
         ns_xcode_buffer_append(&result, "                #if os(iOS)\n                .overlay { NSAppOverlay() }\n                #endif") &&
         ns_xcode_buffer_append(&result, slot + sizeof(marker) - 1) &&
         ns_xcode_buffer_append(&result, "\n#if os(iOS)\n") &&
         ns_xcode_append_file(&result, overlay) &&
         ns_xcode_buffer_append(&result, "\n#endif\n") &&
         ns_xcode_write(swift, result.data, result.len, true);
    if (!ok) fprintf(stderr, "project: could not add SwiftUI overlay %s\n", overlay);
    ns_xcode_buffer_free(&base);
    ns_xcode_buffer_free(&result);
    free(overlay);
    return ok;
}

static ns_bool ns_xcode_write_app_sources(const ns_project_spec *spec, const char *managed_root, const char *runtime_root) {
    ns_bool link_native = spec->link_native;
    ns_bool link_emu = spec->link_emu;
    static const char bridge_header[] =
        "#ifndef NS_BRIDGE_H\n"
        "#define NS_BRIDGE_H\n"
        "\n"
        "#include <stdbool.h>\n"
        "#if defined(__APPLE__)\n"
        "#include <TargetConditionals.h>\n"
        "#if TARGET_OS_IOS || TARGET_OS_TV || (defined(TARGET_OS_VISION) && TARGET_OS_VISION)\n"
        "void view_ios_set_host_view(void * _Nonnull view);\n"
        "#if TARGET_OS_IOS\n"
        "void view_overlay_register(void (* _Nullable sink)(int, const char * _Nonnull, const char * _Nonnull, double));\n"
        "void view_overlay_send_action(int action);\n"
        "void view_overlay_send_value(int action, const char * _Nonnull value);\n"
        "int camera_tracking_room_views(void);\n"
        "int camera_tracking_room_view(void);\n"
        "#endif\n"
        "int gpu_metal_import_pixel_plane(unsigned int slot, void * _Nonnull pixel, int plane, const char * _Nullable name);\n"
        "#endif\n"
        "#if TARGET_OS_VISION\n"
        "int view_immersive_host_requested(void);\n"
        "void view_immersive_host_support(int supported);\n"
        "int view_immersive_status(void);\n"
        "int view_immersive_request(int enabled);\n"
        "void ns_immersive_state(int status);\n"
        "void ns_immersive_render_eye(void * _Nonnull buffer, void * _Nonnull color, void * _Nonnull depth, int eye, const float * _Nonnull pose, int slice);\n"
        "void ns_immersive_complete(void);\n"
        "void ns_immersive_pointer(double x, double y, int phase);\n"
        "#endif\n"
        "#endif\n"
        "#ifdef __cplusplus\n"
        "extern \"C\" {\n"
        "#endif\n"
        "const char * _Nonnull ns_run_linked_project(const char * _Nonnull resource_root);\n"
        "#ifdef __cplusplus\n"
        "}\n"
        "#endif\n"
        "\n"
        "#endif\n";
    // The eval and emu bridges start with the includes below, then the
    // ns_app_enter / ns_app_fallback pair ns_xcode_append_app_enter writes.
    static const char bridge_prelude[] =
        "#include \"NSBridge.h\"\n"
        "#include \"ns_vm.h\"\n"
        "#include \"ns_os.h\"\n"
        "#include \"ns_cpu.h\"\n"
        "#include \"ns_profile_live.h\"\n"
        "\n"
        "#include <stdio.h>\n"
        "#include <stdlib.h>\n"
        "#include <unistd.h>\n"
        "\n";
    // Debug builds wait for `ns profiler --device` (NS_PROFILE_LIVE_SERVER is
    // set for the Debug configuration in NS.Generated.xcconfig). Until a viewer
    // connects the program runs unprofiled.
    static const char bridge_profile_serve[] =
        "static void ns_app_profile_serve(void) {\n"
        "#if defined(NS_PROFILE_LIVE_SERVER)\n"
        "    ns_profile_live_serve(NS_PROFILE_LIVE_DEVICE_PORT, getprogname());\n"
        "#endif\n"
        "}\n"
        "\n";
    static const char bridge_source_eval[] =
        "const char *ns_run_linked_project(const char *resource_root) {\n"
        "    ns_app_profile_serve();\n"
        "    char program[1024];\n"
        "    if (!ns_app_enter(resource_root, \"LinkedProject.ns\", program, sizeof(program))) return ns_app_status;\n"
        "    ns_vm vm = {0};\n"
        "    ns_vm_set_ref_path(&vm, ns_str_cstr((char *)resource_root));\n"
        "    ns_str filename = ns_str_cstr(program);\n"
        "    ns_str source = ns_os_read_file(filename);\n"
        "    if (!source.data && ns_app_fallback(resource_root, \"LinkedProject.ns\", program, sizeof(program))) {\n"
        "        filename = ns_str_cstr(program);\n"
        "        source = ns_os_read_file(filename);\n"
        "    }\n"
        "    if (!source.data) {\n"
        "        snprintf(ns_app_status, sizeof(ns_app_status), \"Could not read %s\", filename.data);\n"
        "        fprintf(stderr, \"ns: %s\\n\", ns_app_status);\n"
        "        ns_str_free(filename);\n"
        "        return ns_app_status;\n"
        "    }\n"
        "    ns_return_value result = ns_eval(&vm, source, filename);\n"
        "    if (ns_return_is_error(result)) {\n"
        "        ns_str state = ns_return_state_str(result.s);\n"
        "        snprintf(ns_app_status, sizeof(ns_app_status), \"%.*s: %.*s\", state.len, state.data, result.e.msg.len, result.e.msg.data);\n"
        "        ns_return_print_error(result.s, result.e);\n"
        "    } else {\n"
        "        snprintf(ns_app_status, sizeof(ns_app_status), \"Finished\");\n"
        "        fprintf(stdout, \"ns: finished\\n\");\n"
        "    }\n"
        "    ns_str_free(source);\n"
        "    ns_str_free(filename);\n"
        "    return ns_app_status;\n"
        "}\n";
    static const char bridge_source_native[] =
        "#include \"NSBridge.h\"\n"
        "\n"
        "#include <stdio.h>\n"
        "#include <unistd.h>\n"
        "\n"
        "extern void ns_program_main(void);\n"
        "\n"
        "static char ns_app_status[1024];\n"
        "\n"
        "const char *ns_run_linked_project(const char *resource_root) {\n"
        "    if (chdir(resource_root) != 0) {\n"
        "        snprintf(ns_app_status, sizeof(ns_app_status), \"Could not enter resource directory: %s\", resource_root);\n"
        "        fprintf(stderr, \"ns: %s\\n\", ns_app_status);\n"
        "        return ns_app_status;\n"
        "    }\n"
        "    ns_program_main();\n"
        "    snprintf(ns_app_status, sizeof(ns_app_status), \"Finished\");\n"
        "    fprintf(stdout, \"ns: finished\\n\");\n"
        "    return ns_app_status;\n"
        "}\n";
    // `target = "emu"`: the build phase wrote the program's ns_cpu image into
    // the bundle. Native modules are called through the shims generated into
    // ns_embedded_ffi.c, so no libffi and no generated code are needed.
    static const char bridge_source_emu[] =
        "extern ns_cpu_native_call ns_embedded_cpu_resolve(void *user, const char *module, const char *name, void **target);\n"
        "\n"
        "// Kept loaded after main returns: native callbacks may still call into it.\n"
        "static ns_cpu_module *ns_app_module;\n"
        "\n"
        "static const char *ns_app_error(ns_return_state s, ns_return e) {\n"
        "    ns_str state = ns_return_state_str(s);\n"
        "    snprintf(ns_app_status, sizeof(ns_app_status), \"%.*s: %.*s\", state.len, state.data, e.msg.len, e.msg.data);\n"
        "    ns_return_print_error(s, e);\n"
        "    return ns_app_status;\n"
        "}\n"
        "\n"
        "static ns_return_ptr ns_app_load(const char *resource_root, const char *program) {\n"
        "    ns_str image = ns_os_read_file(ns_str_cstr((char *)program));\n"
        "    if (!image.data) return ns_return_error(ptr, ns_code_loc_nil, NS_ERR_RUNTIME, \"could not read the ns_cpu image\");\n"
        "    ns_cpu_host host = {0};\n"
        "    host.resolve_call = ns_embedded_cpu_resolve;\n"
        "    host.lib_path = ns_str_cstr((char *)resource_root);\n"
        "    ns_return_ptr loaded = ns_cpu_load((const u8 *)image.data, (szt)image.len, &host, ns_null);\n"
        "    ns_str_free(image);\n"
        "    return loaded;\n"
        "}\n"
        "\n"
        "const char *ns_run_linked_project(const char *resource_root) {\n"
        "    ns_app_profile_serve();\n"
        "    char program[1024];\n"
        "    if (!ns_app_enter(resource_root, \"LinkedProject.nsc\", program, sizeof(program))) return ns_app_status;\n"
        "    ns_return_ptr loaded = ns_app_load(resource_root, program);\n"
        "    if (ns_return_is_error(loaded) && ns_app_fallback(resource_root, \"LinkedProject.nsc\", program, sizeof(program))) {\n"
        "        loaded = ns_app_load(resource_root, program);\n"
        "    }\n"
        "    if (ns_return_is_error(loaded)) return ns_app_error(loaded.s, loaded.e);\n"
        "    ns_app_module = loaded.r;\n"
        "    i64 status = 0;\n"
        "    ns_return_bool ran = ns_cpu_run_main(ns_app_module, &status);\n"
        "    if (ns_return_is_error(ran)) return ns_app_error(ran.s, ran.e);\n"
        "    snprintf(ns_app_status, sizeof(ns_app_status), \"Finished\");\n"
        "    fprintf(stdout, \"ns: finished\\n\");\n"
        "    return ns_app_status;\n"
        "}\n";
    ns_xcode_buffer bridge_text = {0};
    if (link_native) {
        if (!ns_xcode_buffer_appendf(&bridge_text, "%s", bridge_source_native)) return false;
    } else if (!ns_xcode_buffer_appendf(&bridge_text, "%s%s", bridge_prelude, bridge_profile_serve) ||
               !ns_xcode_append_app_enter(&bridge_text, spec) ||
               !ns_xcode_buffer_appendf(&bridge_text, "%s", link_emu ? bridge_source_emu : bridge_source_eval)) {
        free(bridge_text.data);
        return false;
    }

    char *sources = ns_xcode_path_join(managed_root, "Sources");
    char *swift = sources ? ns_xcode_path_join(sources, "NSApp.swift") : NULL;
    char *header = sources ? ns_xcode_path_join(sources, "NSBridge.h") : NULL;
    char *bridge = sources ? ns_xcode_path_join(sources, "NSBridge.c") : NULL;
    ns_bool ok = swift && header && bridge && ns_xcode_copy_feature(runtime_root, managed_root, "src", "Sources", "NSApp.swift") &&
                 ns_xcode_add_ios_overlay(spec, swift) &&
                 ns_xcode_write(header, bridge_header, sizeof(bridge_header) - 1, true) &&
                 ns_xcode_write(bridge, bridge_text.data, bridge_text.len, true);
    free(bridge_text.data);
    free(sources);
    free(swift);
    free(header);
    free(bridge);
    return ok;
}

// The `UISupportedInterfaceOrientations` array for one iOS idiom. Only the
// orientations the manifest declares are listed, so an undeclared one is
// disabled in the generated application; a project that declares none keeps
// every orientation.
static ns_bool ns_xcode_append_orientations(ns_xcode_buffer *plist, const char *key, u32 orientations) {
    static const struct {
        u32 flag;
        const char *value;
    } names[] = {
        {NS_PROJECT_ORIENTATION_PORTRAIT, "UIInterfaceOrientationPortrait"},
        {NS_PROJECT_ORIENTATION_PORTRAIT_UPSIDE_DOWN, "UIInterfaceOrientationPortraitUpsideDown"},
        {NS_PROJECT_ORIENTATION_LANDSCAPE_LEFT, "UIInterfaceOrientationLandscapeLeft"},
        {NS_PROJECT_ORIENTATION_LANDSCAPE_RIGHT, "UIInterfaceOrientationLandscapeRight"},
    };
    if (orientations == NS_PROJECT_ORIENTATION_NONE) orientations = NS_PROJECT_ORIENTATION_ALL;
    if (!ns_xcode_buffer_appendf(plist, "  <key>%s</key>\n  <array>\n", key)) return false;
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        if (!(orientations & names[i].flag)) continue;
        if (!ns_xcode_buffer_appendf(plist, "    <string>%s</string>\n", names[i].value)) return false;
    }
    return ns_xcode_buffer_append(plist, "  </array>\n");
}

// An app overlay may browse additional Bonjour services, one type per line.
static ns_bool ns_xcode_bonjour_services(const ns_project_spec *spec, ns_xcode_buffer *plist) {
    char *root = ns_xcode_str_dup(spec->root);
    char *path = root ? ns_xcode_path_join(root, "apple/BonjourServices.txt") : NULL;
    free(root);
    if (!path) return false;
    ns_xcode_buffer types = {0};
    ns_bool ok = !ns_xcode_file_exists(path) || ns_xcode_append_file(&types, path);
    char *save = NULL;
    for (char *type = types.data ? strtok_r(types.data, " \r\n\t", &save) : NULL;
         ok && type; type = strtok_r(NULL, " \r\n\t", &save)) {
        const char *suffix = strchr(type, '.');
        if (type[0] != '_' || !suffix || suffix <= type + 1 || suffix - type > 16 ||
            (strcmp(suffix, "._tcp") && strcmp(suffix, "._udp")) ||
            strspn(type + 1, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") != (size_t)(suffix - type - 1)) {
            fprintf(stderr, "project: invalid Bonjour service in %s: %s\n", path, type);
            ok = false;
        } else {
            ok = ns_xcode_buffer_appendf(plist, "<string>%s</string>", type);
        }
    }
    ns_xcode_buffer_free(&types);
    free(path);
    return ok;
}

static ns_bool ns_xcode_write_plist(const ns_project_spec *spec, const char *managed_root, const char *platform, const char *display_name, const char *version,
                                    u32 orientations, ns_bool share_files) {
    ns_xcode_buffer plist = {0};
    ns_bool mobile = strcmp(platform, "macOS") != 0;
    char *escaped_name = ns_xcode_xml_escape(display_name);
    char *escaped_version = ns_xcode_xml_escape(version && version[0] ? version : "1.0");
    if (!escaped_name || !escaped_version || !ns_xcode_buffer_appendf(
            &plist,
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
            "<plist version=\"1.0\">\n"
            "<dict>\n"
            "  <key>CFBundleDevelopmentRegion</key><string>$(DEVELOPMENT_LANGUAGE)</string>\n"
            "  <key>CFBundleDisplayName</key><string>%s</string>\n"
            "  <key>CFBundleExecutable</key><string>$(EXECUTABLE_NAME)</string>\n"
            "  <key>CFBundleIdentifier</key><string>$(PRODUCT_BUNDLE_IDENTIFIER)</string>\n"
            "  <key>CFBundleInfoDictionaryVersion</key><string>6.0</string>\n"
            "  <key>CFBundleName</key><string>$(PRODUCT_NAME)</string>\n"
            "  <key>CFBundlePackageType</key><string>APPL</string>\n"
            "  <key>CFBundleShortVersionString</key><string>%s</string>\n"
            "  <key>CFBundleVersion</key><string>1</string>\n"
            "  <key>NSHumanReadableCopyright</key><string></string>\n"
            // Programmatic MTLCaptureManager captures are refused unless the
            // bundle opts in, and a build installed on a device is not launched
            // by the Xcode debugger that would otherwise grant it. Generated
            // projects are development projects; strip this before shipping.
            "  <key>MetalCaptureEnabled</key><true/>\n",
            escaped_name, escaped_version)) {
        free(escaped_name);
        free(escaped_version);
        ns_xcode_buffer_free(&plist);
        return false;
    }
    // Camera and network access are requested by default: the prompt only
    // appears when the program opens the camera or a LAN socket, and a missing
    // usage string would terminate the app at that call instead.
    if (!ns_xcode_buffer_append(&plist,
            "  <key>NSCameraUsageDescription</key><string>Capture video for on-device processing.</string>\n"
            "  <key>NSMicrophoneUsageDescription</key><string>Record voice messages for on-device speech recognition.</string>\n"
            "  <key>NSPhotoLibraryAddUsageDescription</key><string>Save exported room photos to your library.</string>\n"
            "  <key>NSLocalNetworkUsageDescription</key><string>Connect to devices and services on the local network.</string>\n"
            // The service a Debug build advertises for `ns profiler --device`.
            "  <key>NSBonjourServices</key><array><string>_nsprofile._tcp</string>") ||
        (strcmp(platform, "iOS") == 0 && !ns_xcode_bonjour_services(spec, &plist)) ||
        !ns_xcode_buffer_append(&plist, "</array>\n")) {
        free(escaped_name); free(escaped_version); ns_xcode_buffer_free(&plist); return false;
    }
    // A program that keeps its documents in os_documents_dir() publishes that
    // folder to the Files app (On My iPhone > the app), editable in place.
    if (mobile && share_files &&
        !ns_xcode_buffer_append(&plist,
                                "  <key>UIFileSharingEnabled</key><true/>\n"
                                "  <key>LSSupportsOpeningDocumentsInPlace</key><true/>\n")) {
        free(escaped_name); free(escaped_version); ns_xcode_buffer_free(&plist); return false;
    }
    if (mobile && !ns_xcode_buffer_append(&plist, "  <key>UILaunchScreen</key><dict/>\n")) {
        free(escaped_name);
        free(escaped_version);
        ns_xcode_buffer_free(&plist);
        return false;
    }
    if (strcmp(platform, "visionOS") == 0 &&
        !ns_xcode_buffer_append(&plist,
                                "  <key>UIApplicationSceneManifest</key>\n"
                                "  <dict>\n"
                                "    <key>UIApplicationSupportsMultipleScenes</key><true/>\n"
                                "    <key>UIApplicationPreferredDefaultSceneSessionRole</key>\n"
                                "    <string>UIWindowSceneSessionRoleApplication</string>\n"
                                "    <key>UISceneConfigurations</key>\n"
                                "    <dict>\n"
                                "      <key>UISceneSessionRoleImmersiveSpaceApplication</key>\n"
                                "      <array>\n"
                                "        <dict>\n"
                                "          <key>UISceneInitialImmersionStyle</key>\n"
                                "          <string>UIImmersionStyleFull</string>\n"
                                "        </dict>\n"
                                "      </array>\n"
                                "    </dict>\n"
                                "  </dict>\n"
                                "  <key>NSHandsTrackingUsageDescription</key>\n"
                                "  <string>Hand joint positions are used for hand interactions in the virtual environment.</string>\n"
                                "  <key>NSWorldSensingUsageDescription</key>\n"
                                "  <string>为了让人物融入虚拟环境。</string>\n")) {
        free(escaped_name);
        free(escaped_version);
        ns_xcode_buffer_free(&plist);
        return false;
    }
    if (strcmp(platform, "iOS") == 0 &&
        !(ns_xcode_append_orientations(&plist, "UISupportedInterfaceOrientations", orientations) &&
          ns_xcode_append_orientations(&plist, "UISupportedInterfaceOrientations~ipad", orientations))) {
        free(escaped_name);
        free(escaped_version);
        ns_xcode_buffer_free(&plist);
        return false;
    }
    if (!ns_xcode_buffer_append(&plist, "</dict>\n</plist>\n")) {
        free(escaped_name);
        free(escaped_version);
        ns_xcode_buffer_free(&plist);
        return false;
    }
    char filename[64];
    snprintf(filename, sizeof(filename), "%s-Info.plist", platform);
    char *info = ns_xcode_path_join(managed_root, "Info");
    char *path = info ? ns_xcode_path_join(info, filename) : NULL;
    ns_bool ok = path && ns_xcode_write(path, plist.data, plist.len, true);
    free(info);
    free(path);
    free(escaped_name);
    free(escaped_version);
    ns_xcode_buffer_free(&plist);
    return ok;
}

static ns_bool ns_xcode_write_config(const ns_project_spec *spec, const char *managed_root, const char *safe_name,
                                     const char *root, const char *executable) {
    char *config = ns_xcode_path_join(managed_root, "Config");
    char *generated = config ? ns_xcode_path_join(config, "NS.Generated.xcconfig") : NULL;
    char *local = config ? ns_xcode_path_join(config, "NS.Local.xcconfig") : NULL;
    char *quoted_root = ns_xcode_xcconfig_quote(root);
    char *quoted_executable = ns_xcode_xcconfig_quote(executable);
    ns_xcode_buffer contents = {0};
    ns_bool ok = config && generated && local && quoted_root && quoted_executable &&
                 ns_xcode_buffer_appendf(&contents,
                                         "// Generated by ns project. Changes to this file are overwritten.\n"
                                         "NS_PROJECT_ROOT = %s\n"
                                         "NS_EXECUTABLE = %s\n"
                                         "NS_BUNDLE_IDENTIFIER = ns.%s\n"
                                         "SWIFT_VERSION = 5.0\n"
                                         "CLANG_C_LANGUAGE_STANDARD = gnu17\n"
                                         "WARNING_CFLAGS = $(inherited) -Wno-shorten-64-to-32\n"
                                         // Debug builds wait for `ns profiler --device`.
                                         "NS_PROFILE_DEFINES[config=Debug] = NS_PROFILE_LIVE_SERVER=1\n"
                                         "GCC_PREPROCESSOR_DEFINITIONS = $(inherited) NS_XCLIB=1 NS_DARWIN=1 $(NS_PROFILE_DEFINES)\n"
                                         "HEADER_SEARCH_PATHS = $(inherited) \"$(SRCROOT)/%s.nsproject/Runtime/include\" "
                                         "\"$(SRCROOT)/%s.nsproject/Runtime/include/os\" "
                                         "\"$(SRCROOT)/%s.nsproject/Native/include\"\n"
                                         "#include? \"NS.Local.xcconfig\"\n",
                                         quoted_root, quoted_executable, safe_name, safe_name, safe_name, safe_name) &&
                 ns_xcode_write(generated, contents.data, contents.len, true);
    if (ok && spec->linked_source.data && strstr((const char *)spec->linked_source.data, "os_git_embedded(")) {
        ns_xcode_buffer git_config = {0};
        ok = ns_xcode_buffer_appendf(&git_config,
            "\n// In-process Git on iOS; dependencies are built before Compile Sources.\n"
            "NS_GIT_ROOT = $(SRCROOT)/%s.nsproject/Dependencies/Git/$(PLATFORM_NAME)-arm64\n"
            "GCC_PREPROCESSOR_DEFINITIONS[sdk=iphone*] = $(inherited) NS_XCLIB=1 NS_DARWIN=1 $(NS_PROFILE_DEFINES) NS_GIT_EMBEDDED=1\n"
            "HEADER_SEARCH_PATHS[sdk=iphone*] = $(inherited) \"$(NS_GIT_ROOT)/include\"\n"
            "OTHER_LDFLAGS[sdk=iphone*] = $(inherited) \"$(NS_GIT_ROOT)/libns_git.a\" -framework CoreFoundation\n"
            "ARCHS[sdk=iphone*] = arm64\n"
            "#include? \"NS.Local.xcconfig\"\n", safe_name);
        if (ok) {
            // Remove the earlier include; user settings must have final say.
            char *include = strstr(contents.data, "#include? \"NS.Local.xcconfig\"");
            if (include) { contents.len = (size_t)(include - contents.data); contents.data[contents.len] = 0; }
            ok = ns_xcode_buffer_append(&contents, git_config.data) && ns_xcode_write(generated, contents.data, contents.len, true);
        }
        ns_xcode_buffer_free(&git_config);
    }
    static const char local_contents[] =
        "// User overrides for the generated NS Xcode project.\n"
        "// This file is created once and is never overwritten by `ns project`.\n";
    if (ok) ok = ns_xcode_write(local, local_contents, sizeof(local_contents) - 1, false);
    ns_unused(spec);
    free(config);
    free(generated);
    free(local);
    free(quoted_root);
    free(quoted_executable);
    ns_xcode_buffer_free(&contents);
    return ok;
}

static ns_bool ns_xcode_refresh_app(const ns_project_spec *spec, const char *managed_root, const char *runtime_root,
                                    const char *linked_source, const char *safe_name, const char *version) {
    if (!ns_xcode_validate_modules(linked_source)) return false;
    if (!ns_xcode_write_app_sources(spec, managed_root, runtime_root)) return false;
    if (!ns_xcode_copy_feature(runtime_root, managed_root, "src", "Native/src", "os.git.build.sh")) return false;
    if (!ns_xcode_write_app_icon(spec, managed_root)) return false;
    for (size_t i = 0; i < ns_xcode_runtime_source_count; ++i) {
        if (!ns_xcode_copy_relative(runtime_root, managed_root, "src", "Runtime/src", ns_xcode_runtime_sources[i])) return false;
    }
    for (size_t i = 0; i < ns_xcode_runtime_header_count; ++i) {
        if (!ns_xcode_copy_relative(runtime_root, managed_root, "include", "Runtime/include", ns_xcode_runtime_headers[i])) return false;
    }
    for (size_t i = 0; i < ns_xcode_feature_source_count; ++i) {
        if (!ns_xcode_copy_feature(runtime_root, managed_root, "src", "Native/src", ns_xcode_feature_sources[i])) return false;
    }
    for (size_t i = 0; i < ns_xcode_feature_header_count; ++i) {
        if (!ns_xcode_copy_feature(runtime_root, managed_root, "include", "Native/include", ns_xcode_feature_headers[i])) return false;
    }
    for (size_t i = 0; i < ns_xcode_resource_module_count; ++i) {
        if (!ns_xcode_copy_ref(runtime_root, managed_root, ns_xcode_resource_modules[i])) return false;
    }
    for (size_t i = 0; i < ns_xcode_ui_asset_count; ++i) {
        if (!ns_xcode_copy_ui_asset(runtime_root, managed_root, ns_xcode_ui_assets[i])) return false;
    }
    char *generated = ns_xcode_path_join(managed_root, "Generated");
    char *linked = generated ? ns_xcode_path_join(generated, "LinkedProject.ns") : NULL;
    ns_bool share_files = strstr(linked_source, "os_documents_dir(") != NULL;
    char *display_name = spec->display_name.data && spec->display_name.len > 0 ? ns_xcode_str_dup(spec->display_name) : NULL;
    const char *shown = display_name ? display_name : safe_name;
    ns_bool ok = linked && ns_xcode_write(linked, linked_source, strlen(linked_source), true) &&
                 ns_xcode_write_plist(spec, managed_root, "macOS", shown, version, spec->orientations, share_files) &&
                 ns_xcode_write_plist(spec, managed_root, "iOS", shown, version, spec->orientations, share_files) &&
                 ns_xcode_write_plist(spec, managed_root, "visionOS", shown, version, spec->orientations, share_files);
    free(display_name);
    // An eval app with a shipped patch runs those bytes. The file is absent
    // when no patch was written, and generation still succeeds.
    if (ok && !spec->link_native && !spec->link_emu && spec->patch_base_version > 0 && generated) {
        char *shipped = ns_xcode_path_join(generated, "ShippedPatch.ns");
        if (shipped && ns_xcode_file_exists(shipped)) ok = ns_xcode_copy(shipped, linked);
        free(shipped);
    }
    free(generated);
    free(linked);
    ns_unused(spec);
    return ok;
}

static ns_bool ns_xcode_append_file_reference(ns_xcode_buffer *pbx, unsigned index, const char *file_type, const char *name,
                                               const char *path) {
    char id[25];
    ns_xcode_id(id, 40, index);
    char *escaped_name = ns_xcode_escape(name);
    char *escaped_path = ns_xcode_escape(path);
    ns_bool ok = escaped_name && escaped_path &&
                 ns_xcode_buffer_appendf(pbx, "\t\t%s /* %s */ = {isa = PBXFileReference; lastKnownFileType = %s; name = \"%s\"; "
                                              "path = \"%s\"; sourceTree = \"<group>\"; };\n",
                                         id, escaped_name, file_type, escaped_name, escaped_path);
    free(escaped_name);
    free(escaped_path);
    return ok;
}

static ns_bool ns_xcode_append_source_folder_reference(ns_xcode_buffer *pbx, const char *path) {
    char id[25];
    ns_xcode_id(id, 40, NS_XCODE_PROJECT_SOURCE_FILE_ID);
    char *escaped_path = ns_xcode_escape(path);
    ns_bool ok = escaped_path &&
                 ns_xcode_buffer_appendf(pbx,
                                         "\t\t%s /* Project Sources */ = {isa = PBXFileReference; "
                                         "lastKnownFileType = folder; name = \"Project Sources\"; path = \"%s\"; "
                                         "sourceTree = \"<absolute>\"; };\n",
                                         id, escaped_path);
    free(escaped_path);
    return ok;
}

// One packaged path of the project. Xcode copies a folder reference into the
// app's resource directory whole, keeping the name, which is what makes the
// program's own relative paths read the same files there as in the project.
static ns_bool ns_xcode_append_asset_folder_reference(ns_xcode_buffer *pbx, unsigned index,
                                                     const char *name, const char *path,
                                                     ns_bool is_dir) {
    char id[25];
    ns_xcode_id(id, 40, ns_xcode_project_asset_file_id(index));
    char *escaped_path = ns_xcode_escape(path);
    char *escaped_name = ns_xcode_escape(name);
    ns_bool ok = escaped_path && escaped_name &&
                 ns_xcode_buffer_appendf(pbx,
                                         "\t\t%s /* Project Assets: %s */ = {isa = PBXFileReference; "
                                         "lastKnownFileType = %s; name = \"%s\"; path = \"%s\"; "
                                         "sourceTree = \"<absolute>\"; };\n",
                                         id, escaped_name, is_dir ? "folder" : "file", escaped_name, escaped_path);
    free(escaped_path);
    free(escaped_name);
    return ok;
}

static ns_bool ns_xcode_append_build_file(ns_xcode_buffer *pbx, unsigned target, unsigned file, const char *name,
                                          const char *phase) {
    char build_id[25];
    char file_id[25];
    ns_xcode_id(build_id, 50, target * NS_XCODE_BUILD_FILE_STRIDE + file);
    ns_xcode_id(file_id, 40, file);
    return ns_xcode_buffer_appendf(pbx,
                                   "\t\t%s /* %s in %s */ = {isa = PBXBuildFile; fileRef = %s /* %s */; };\n",
                                   build_id, name, phase, file_id, name);
}

static ns_bool ns_xcode_append_app_target_config(ns_xcode_buffer *pbx, unsigned target, unsigned variant, const char *target_name,
                                                 const char *safe_name, const char *platform, const char *sdk,
                                                 const char *supported, const char *deployment_key, const char *deployment_value,
                                                 const char *device_family, ns_bool has_app_icon, ns_bool link_native,
                                                 const char *development_team) {
    char config_id[25];
    char generated_id[25];
    ns_xcode_id(config_id, 72, target * 10 + variant);
    ns_xcode_id(generated_id, 40, 8);
    char *escaped_target = ns_xcode_escape(target_name);
    char *escaped_safe = ns_xcode_escape(safe_name);
    char *escaped_team = ns_xcode_escape(development_team ? development_team : "");
    ns_xcode_buffer ldflags = {0};
    ns_bool macos = strcmp(platform, "macOS") == 0;
    ns_bool ok_ld = ns_xcode_buffer_append(&ldflags, "(\"$(inherited)\"");
    if (ok_ld && link_native) {
        ok_ld = ns_xcode_buffer_append(&ldflags,
                                       ", \"$(DERIVED_FILE_DIR)/ns_program.o\", \"$(DERIVED_FILE_DIR)/ns_strtab.o\"");
    }
    if (ok_ld && strcmp(platform, "iOS") == 0)
        ok_ld = ns_xcode_buffer_append(&ldflags, ", \"-framework\", ARKit");
    if (ok_ld) {
        ok_ld = macos ? ns_xcode_buffer_append(&ldflags,
                                               ", \"-framework\", AVFAudio, \"-framework\", Security, \"-framework\", AVFoundation, \"-framework\", CoreMedia, \"-framework\", CoreVideo, \"-framework\", AppKit, \"-framework\", CoreGraphics, \"-framework\", CoreHaptics, "
                                               "\"-framework\", CoreServices, \"-framework\", Foundation, \"-framework\", GameController, \"-framework\", ImageIO, \"-framework\", Metal, "
                                               "\"-framework\", MetalKit, \"-framework\", QuartzCore, \"-lsqlite3\", \"-lz\")")
                      : ns_xcode_buffer_append(&ldflags,
                                               ", \"-framework\", AVFAudio, \"-framework\", Security, \"-framework\", AVFoundation, \"-framework\", CoreMedia, \"-framework\", CoreVideo, \"-framework\", CoreGraphics, \"-framework\", CoreHaptics, \"-framework\", CoreMotion, \"-framework\", Foundation, \"-framework\", GameController, "
                                               "\"-framework\", ImageIO, \"-framework\", Metal, \"-framework\", MetalKit, \"-framework\", QuartzCore, "
                                               "\"-framework\", UIKit, \"-framework\", UniformTypeIdentifiers, \"-lsqlite3\", \"-lz\")");
    }
    ns_xcode_buffer plist_path = {0};
    ns_xcode_buffer bridge_path = {0};
    ns_bool ok = ok_ld && escaped_target && escaped_safe && escaped_team &&
                 ns_xcode_buffer_appendf(&plist_path, "%s.nsproject/Info/%s-Info.plist", safe_name, platform) &&
                 ns_xcode_buffer_appendf(&bridge_path, "%s.nsproject/Sources/NSBridge.h", safe_name) &&
                 ns_xcode_buffer_appendf(
                     pbx,
                     "\t\t%s /* %s */ = {\n"
                     "\t\t\tisa = XCBuildConfiguration;\n"
                     "\t\t\tbaseConfigurationReference = %s /* NS.Generated.xcconfig */;\n"
                     "\t\t\tbuildSettings = {\n"
                     "%s"
                     "\t\t\t\tCODE_SIGN_STYLE = Automatic;\n"
                     "\t\t\t\tDEVELOPMENT_TEAM = \"%s\";\n"
                     "\t\t\t\tENABLE_USER_SCRIPT_SANDBOXING = NO;\n"
                     "\t\t\t\tGENERATE_INFOPLIST_FILE = NO;\n"
                     "\t\t\t\tINFOPLIST_FILE = \"%s\";\n"
                     "\t\t\t\tOTHER_LDFLAGS = %s;\n"
                     "\t\t\t\tPRODUCT_BUNDLE_IDENTIFIER = \"$(NS_BUNDLE_IDENTIFIER)\";\n"
                     "\t\t\t\tPRODUCT_NAME = \"%s\";\n"
                     "\t\t\t\tSDKROOT = %s;\n"
                     "\t\t\t\tSUPPORTED_PLATFORMS = \"%s\";\n"
                     "\t\t\t\tSWIFT_OBJC_BRIDGING_HEADER = \"%s\";\n"
                     "\t\t\t\tTARGETED_DEVICE_FAMILY = \"%s\";\n"
                     "\t\t\t\t%s = %s;\n"
                     "\t\t\t};\n"
                     "\t\t\tname = %s;\n"
                     "\t\t};\n",
                     config_id, variant == 1 ? "Debug" : "Release", generated_id,
                     has_app_icon ? "\t\t\t\tASSETCATALOG_COMPILER_APPICON_NAME = AppIcon;\n" : "", escaped_team, plist_path.data,
                     ldflags.data, escaped_safe, sdk, supported, bridge_path.data, device_family, deployment_key, deployment_value,
                     variant == 1 ? "Debug" : "Release");
    free(escaped_target);
    free(escaped_safe);
    free(escaped_team);
    ns_xcode_buffer_free(&plist_path);
    ns_xcode_buffer_free(&bridge_path);
    ns_xcode_buffer_free(&ldflags);
    return ok;
}

static ns_bool ns_xcode_append_project_config(ns_xcode_buffer *pbx, unsigned variant) {
    char config_id[25];
    char generated_id[25];
    ns_xcode_id(config_id, 70, variant);
    ns_xcode_id(generated_id, 40, 8);
    return ns_xcode_buffer_appendf(
        pbx,
        "\t\t%s /* %s */ = {\n"
        "\t\t\tisa = XCBuildConfiguration;\n"
        "\t\t\tbaseConfigurationReference = %s /* NS.Generated.xcconfig */;\n"
        "\t\t\tbuildSettings = {\n"
        "\t\t\t\tALWAYS_SEARCH_USER_PATHS = NO;\n"
        "\t\t\t\tCLANG_ENABLE_MODULES = YES;\n"
        "\t\t\t\tCLANG_ENABLE_OBJC_ARC = NO;\n"
        "\t\t\t\tCLANG_WARN_BOOL_CONVERSION = YES;\n"
        "\t\t\t\tCLANG_WARN_CONSTANT_CONVERSION = YES;\n"
        "\t\t\t\tCLANG_WARN_UNREACHABLE_CODE = YES;\n"
        "\t\t\t\tCOPY_PHASE_STRIP = NO;\n"
        "\t\t\t\tDEBUG_INFORMATION_FORMAT = dwarf;\n"
        "\t\t\t\tGCC_NO_COMMON_BLOCKS = YES;\n"
        "\t\t\t\tGCC_OPTIMIZATION_LEVEL = %s;\n"
        "\t\t\t\tONLY_ACTIVE_ARCH = %s;\n"
        "\t\t\t};\n"
        "\t\t\tname = %s;\n"
        "\t\t};\n",
        config_id, variant == 1 ? "Debug" : "Release", generated_id, variant == 1 ? "0" : "s",
        variant == 1 ? "YES" : "NO", variant == 1 ? "Debug" : "Release");
}

static ns_bool ns_xcode_append_sources_phase(ns_xcode_buffer *pbx, unsigned target) {
    char phase_id[25];
    ns_xcode_id(phase_id, 11, target);
    if (!ns_xcode_buffer_appendf(pbx,
                                 "\t\t%s /* Sources */ = {\n"
                                 "\t\t\tisa = PBXSourcesBuildPhase;\n"
                                 "\t\t\tbuildActionMask = 2147483647;\n"
                                 "\t\t\tfiles = (\n",
                                 phase_id)) {
        return false;
    }
    const unsigned fixed_sources[] = {1, 2};
    const char *const fixed_names[] = {"NSApp.swift", "NSBridge.c"};
    for (size_t i = 0; i < sizeof(fixed_sources) / sizeof(fixed_sources[0]); ++i) {
        char id[25];
        ns_xcode_id(id, 50, target * NS_XCODE_BUILD_FILE_STRIDE + fixed_sources[i]);
        if (!ns_xcode_buffer_appendf(pbx, "\t\t\t\t%s /* %s in Sources */,\n", id, fixed_names[i])) return false;
    }
    for (size_t i = 0; i < ns_xcode_runtime_source_count; ++i) {
        unsigned file = NS_XCODE_RUNTIME_SOURCE_BASE + (unsigned)i;
        char id[25];
        ns_xcode_id(id, 50, target * NS_XCODE_BUILD_FILE_STRIDE + file);
        if (!ns_xcode_buffer_appendf(pbx, "\t\t\t\t%s /* %s in Sources */,\n", id, ns_xcode_runtime_sources[i])) return false;
    }
    for (size_t i = 0; i < ns_xcode_feature_source_count; ++i) {
        unsigned file = NS_XCODE_FEATURE_SOURCE_BASE + (unsigned)i;
        char id[25];
        ns_xcode_id(id, 50, target * NS_XCODE_BUILD_FILE_STRIDE + file);
        if (!ns_xcode_buffer_appendf(pbx, "\t\t\t\t%s /* %s in Sources */,\n", id, ns_xcode_feature_sources[i])) return false;
    }
    return ns_xcode_buffer_append(pbx,
                                  "\t\t\t);\n"
                                  "\t\t\trunOnlyForDeploymentPostprocessing = 0;\n"
                                  "\t\t};\n");
}

static ns_bool ns_xcode_append_resources_phase(ns_xcode_buffer *pbx, unsigned target, const ns_xcode_assets *assets,
                                               ns_bool has_app_icon) {
    char phase_id[25];
    ns_xcode_id(phase_id, 12, target);
    if (!ns_xcode_buffer_appendf(pbx,
                                 "\t\t%s /* Resources */ = {\n"
                                 "\t\t\tisa = PBXResourcesBuildPhase;\n"
                                 "\t\t\tbuildActionMask = 2147483647;\n"
                                 "\t\t\tfiles = (\n",
                                 phase_id)) {
        return false;
    }
    char linked_id[25];
    ns_xcode_id(linked_id, 50, target * NS_XCODE_BUILD_FILE_STRIDE + 4u);
    if (!ns_xcode_buffer_appendf(pbx, "\t\t\t\t%s /* LinkedProject.ns in Resources */,\n", linked_id)) return false;
    for (size_t i = 0; i < ns_xcode_resource_module_count; ++i) {
        char id[25];
        ns_xcode_id(id, 50, target * NS_XCODE_BUILD_FILE_STRIDE + ns_xcode_resource_file_id(i));
        if (!ns_xcode_buffer_appendf(pbx, "\t\t\t\t%s /* %s in Resources */,\n", id, ns_xcode_resource_modules[i])) return false;
    }
    for (size_t i = 0; i < ns_xcode_ui_asset_count; ++i) {
        char id[25];
        ns_xcode_id(id, 50, target * NS_XCODE_BUILD_FILE_STRIDE + ns_xcode_asset_file_id(i));
        if (!ns_xcode_buffer_appendf(pbx, "\t\t\t\t%s /* %s in Resources */,\n", id, ns_xcode_ui_assets[i])) return false;
    }
    if (has_app_icon) {
        char app_icon_id[25];
        ns_xcode_id(app_icon_id, 50, target * NS_XCODE_BUILD_FILE_STRIDE + NS_XCODE_APP_ICON_FILE_ID);
        if (!ns_xcode_buffer_appendf(pbx, "\t\t\t\t%s /* App Icon Assets in Resources */,\n", app_icon_id)) return false;
    }
    for (unsigned i = 0; i < assets->count; ++i) {
        char project_asset_id[25];
        ns_xcode_id(project_asset_id, 50, target * NS_XCODE_BUILD_FILE_STRIDE + ns_xcode_project_asset_file_id(i));
        if (!ns_xcode_buffer_appendf(pbx, "\t\t\t\t%s /* %s in Resources */,\n", project_asset_id, assets->name[i])) return false;
    }
    return ns_xcode_buffer_append(pbx,
                                  "\t\t\t);\n"
                                  "\t\t\trunOnlyForDeploymentPostprocessing = 0;\n"
                                  "\t\t};\n");
}

static ns_bool ns_xcode_append_shell_phase(ns_xcode_buffer *pbx, unsigned kind, unsigned target, const char *name,
                                          const char *escaped_script) {
    char phase_id[25];
    ns_xcode_id(phase_id, kind, target);
    char *escaped_name = ns_xcode_escape(name);
    ns_bool ok = escaped_name &&
                 ns_xcode_buffer_appendf(
                     pbx,
                     "\t\t%s /* %s */ = {\n"
                     "\t\t\tisa = PBXShellScriptBuildPhase;\n"
                     "\t\t\talwaysOutOfDate = 1;\n"
                     "\t\t\tbuildActionMask = 2147483647;\n"
                     "\t\t\tfiles = ();\n"
                     "\t\t\tinputFileListPaths = ();\n"
                     "\t\t\tinputPaths = ();\n"
                     "\t\t\tname = \"%s\";\n"
                     "\t\t\toutputFileListPaths = ();\n"
                     "\t\t\toutputPaths = ();\n"
                     "\t\t\trunOnlyForDeploymentPostprocessing = 0;\n"
                     "\t\t\tshellPath = /bin/sh;\n"
                     "\t\t\tshellScript = \"%s\";\n"
                     "\t\t};\n",
                     phase_id, escaped_name, escaped_name, escaped_script);
    free(escaped_name);
    return ok;
}

static ns_bool ns_xcode_append_native_target(ns_xcode_buffer *pbx, unsigned target, const char *target_name,
                                             const char *safe_name, ns_bool link_native, ns_bool link_emu) {
    char target_id[25];
    char config_list_id[25];
    char shell_id[25];
    char compile_id[25];
    char sources_id[25];
    char resources_id[25];
    char cook_id[25];
    char product_id[25];
    ns_xcode_id(target_id, 20, target);
    ns_xcode_id(config_list_id, 73, target);
    ns_xcode_id(shell_id, 10, target);
    ns_xcode_id(compile_id, 14, target);
    ns_xcode_id(sources_id, 11, target);
    ns_xcode_id(resources_id, 12, target);
    ns_xcode_id(cook_id, 15, target);
    ns_xcode_id(product_id, 60, target);
    char *escaped_target = ns_xcode_escape(target_name);
    char *escaped_safe = ns_xcode_escape(safe_name);
    char compile_line[96];
    compile_line[0] = '\0';
    if (link_native || link_emu) {
        snprintf(compile_line, sizeof(compile_line), "\t\t\t\t%s /* %s */,\n", compile_id,
                 link_native ? "Compile NS Program" : "Build NS Image");
    }
    ns_bool ok = escaped_target && escaped_safe &&
                 ns_xcode_buffer_appendf(
                     pbx,
                     "\t\t%s /* %s */ = {\n"
                     "\t\t\tisa = PBXNativeTarget;\n"
                     "\t\t\tbuildConfigurationList = %s /* Build configuration list for PBXNativeTarget \"%s\" */;\n"
                     "\t\t\tbuildPhases = (\n"
                     "\t\t\t\t%s /* Refresh NS Project */,\n"
                     "%s"
                     "\t\t\t\t%s /* Sources */,\n"
                     "\t\t\t\t%s /* Resources */,\n"
                     "\t\t\t\t%s /* Cook Textures */,\n"
                     "\t\t\t);\n"
                     "\t\t\tbuildRules = ();\n"
                     "\t\t\tdependencies = ();\n"
                     "\t\t\tname = \"%s\";\n"
                     "\t\t\tproductName = \"%s\";\n"
                     "\t\t\tproductReference = %s /* %s.app */;\n"
                     "\t\t\tproductType = \"com.apple.product-type.application\";\n"
                     "\t\t};\n",
                     target_id, escaped_target, config_list_id, escaped_target, shell_id, compile_line, sources_id,
                     resources_id, cook_id, escaped_target, escaped_safe, product_id, escaped_safe);
    free(escaped_target);
    free(escaped_safe);
    return ok;
}

static ns_bool ns_xcode_append_target_config_list(ns_xcode_buffer *pbx, unsigned target, const char *target_name) {
    char list_id[25];
    char debug_id[25];
    char release_id[25];
    ns_xcode_id(list_id, 73, target);
    ns_xcode_id(debug_id, 72, target * 10 + 1);
    ns_xcode_id(release_id, 72, target * 10 + 2);
    char *escaped_target = ns_xcode_escape(target_name);
    ns_bool ok = escaped_target &&
                 ns_xcode_buffer_appendf(
                     pbx,
                     "\t\t%s /* Build configuration list for PBXNativeTarget \"%s\" */ = {\n"
                     "\t\t\tisa = XCConfigurationList;\n"
                     "\t\t\tbuildConfigurations = (\n"
                     "\t\t\t\t%s /* Debug */,\n"
                     "\t\t\t\t%s /* Release */,\n"
                     "\t\t\t);\n"
                     "\t\t\tdefaultConfigurationIsVisible = 0;\n"
                     "\t\t\tdefaultConfigurationName = Release;\n"
                     "\t\t};\n",
                     list_id, escaped_target, debug_id, release_id);
    free(escaped_target);
    return ok;
}

// Resolve the manifest's packaged paths against the project root, keeping the
// ones that exist. Each keeps its own name, which is the name it will have in
// the app's resource directory.
static void ns_xcode_collect_assets(const ns_project_spec *spec, const char *root, ns_xcode_assets *out) {
    if (!root) return;
    for (i32 i = 0, count = (i32)ns_array_length(spec->assets); i < count; ++i) {
        if (out->count >= NS_XCODE_PROJECT_ASSET_MAX) break;
        char *relative = ns_xcode_str_dup(spec->assets[i]);
        if (!relative) continue;
        char *path = ns_xcode_path_join(root, relative);
        free(relative);
        if (!path) continue;
        ns_bool is_dir = ns_xcode_dir_exists(path);
        if (!is_dir && !ns_xcode_file_exists(path)) {
            free(path);
            continue;
        }
        const char *name = strrchr(path, '/');
        name = name ? name + 1 : path;
        if (name[0] == '\0') {
            free(path);
            continue;
        }
        out->path[out->count] = path;
        out->name[out->count] = name;
        out->is_dir[out->count] = is_dir;
        out->count++;
    }
}

static void ns_xcode_assets_free(ns_xcode_assets *assets) {
    for (unsigned i = 0; i < assets->count; ++i) free(assets->path[i]);
    assets->count = 0;
}

// The project attribute that records which paths this project was generated
// for, so a manifest that packages different ones regenerates it.
static ns_bool ns_xcode_assets_marker(const ns_xcode_assets *assets, ns_xcode_buffer *out) {
    if (!ns_xcode_buffer_append(out, "NSProjectAssets = \"")) return false;
    for (unsigned i = 0; i < assets->count; ++i) {
        if (!ns_xcode_buffer_appendf(out, "%s%s", i == 0 ? "" : " ", assets->name[i])) return false;
    }
    return ns_xcode_buffer_append(out, "\";");
}

static ns_bool ns_xcode_generate_app_pbx(const ns_project_spec *spec, const char *project_file, const char *safe_name) {
    char *source_root = ns_xcode_str_dup(spec->root);
    ns_xcode_assets assets = {0};
    ns_xcode_collect_assets(spec, source_root, &assets);
    ns_xcode_buffer assets_marker = {0};
    if (!ns_xcode_assets_marker(&assets, &assets_marker)) {
        ns_xcode_buffer_free(&assets_marker);
        ns_xcode_assets_free(&assets);
        free(source_root);
        return false;
    }
    ns_bool has_app_icon = spec->icon.data && spec->icon.len > 0;
    ns_bool overwrite_project = ns_xcode_generated_project_needs_upgrade(project_file, assets_marker.data, has_app_icon,
                                                                         spec->link_native, spec->link_emu,
                                                                         spec->linked_source.data && strstr((const char *)spec->linked_source.data, "os_git_embedded("));
    if (ns_xcode_file_exists(project_file) && !overwrite_project) {
        ns_xcode_buffer_free(&assets_marker);
        ns_xcode_assets_free(&assets);
        free(source_root);
        return true;
    }
    ns_xcode_signing_teams signing_teams = {0};
    if (overwrite_project) ns_xcode_read_signing_teams(project_file, &signing_teams);

    ns_xcode_buffer script = {0};
    ns_xcode_buffer compile_script = {0};
    ns_xcode_buffer pbx = {0};
    char *escaped_script = NULL;
    char *escaped_compile = NULL;
    char *escaped_safe = ns_xcode_escape(safe_name);
    if (!escaped_safe ||
        !source_root ||
        !ns_xcode_buffer_append(&script, "set -e\n\"$NS_EXECUTABLE\" project \"$NS_PROJECT_ROOT\"\n")) {
        goto fail;
    }
    if (spec->linked_source.data && strstr((const char *)spec->linked_source.data, "os_git_embedded(")) {
        if (!ns_xcode_buffer_appendf(&script,
            "case \"$PLATFORM_NAME\" in iphoneos|iphonesimulator)\n"
            "  sh \"$SRCROOT/%s.nsproject/Native/src/os.git.build.sh\" \"$PLATFORM_NAME\" \"$SRCROOT/%s.nsproject/Dependencies/Git\" arm64\n"
            "  mkdir -p \"$TARGET_BUILD_DIR/$UNLOCALIZED_RESOURCES_FOLDER_PATH/Git-Licenses\"\n"
            "  cp \"$SRCROOT/%s.nsproject/Dependencies/Git/$PLATFORM_NAME-arm64/licenses/\"* \"$TARGET_BUILD_DIR/$UNLOCALIZED_RESOURCES_FOLDER_PATH/Git-Licenses/\"\n"
            ";; esac\n", safe_name, safe_name, safe_name)) goto fail;
    }
    escaped_script = ns_xcode_escape(script.data);
    if (!escaped_script) goto fail;
    if (spec->link_native) {
        if (!ns_xcode_buffer_appendf(
                &compile_script,
                "set -e\n"
                "LINKED=\"$SRCROOT/%s.nsproject/Generated/LinkedProject.ns\"\n"
                "OUT=\"$DERIVED_FILE_DIR/ns_program.o\"\n"
                "STRTAB=\"$DERIVED_FILE_DIR/ns_strtab.c\"\n"
                "STRTAB_O=\"$DERIVED_FILE_DIR/ns_strtab.o\"\n"
                "mkdir -p \"$DERIVED_FILE_DIR\"\n"
                "\"$NS_EXECUTABLE\" --macho-o --embed-main --macho-platform \"$PLATFORM_NAME\" --strtab \"$STRTAB\" -o \"$OUT\" \"$LINKED\"\n"
                "ARCH_FLAGS=\"\"\n"
                "for arch in $ARCHS; do ARCH_FLAGS=\"$ARCH_FLAGS -arch $arch\"; done\n"
                "xcrun clang -c -isysroot \"$SDKROOT\" $ARCH_FLAGS "
                "-I\"$SRCROOT/%s.nsproject/Runtime/include\" -o \"$STRTAB_O\" \"$STRTAB\"\n",
                safe_name, safe_name)) {
            goto fail;
        }
        escaped_compile = ns_xcode_escape(compile_script.data);
        if (!escaped_compile) goto fail;
    } else if (spec->link_emu) {
        // The image goes straight into the bundle's resources; NSBridge.c
        // loads it from there. A patch already written is that image; otherwise
        // the phase compiles the linked source.
        if (!ns_xcode_buffer_appendf(
                &compile_script,
                "set -e\n"
                "LINKED=\"$SRCROOT/%s.nsproject/Generated/LinkedProject.ns\"\n"
                "SHIPPED=\"$SRCROOT/%s.nsproject/Generated/ShippedPatch.nsc\"\n"
                "OUT_DIR=\"$TARGET_BUILD_DIR/$UNLOCALIZED_RESOURCES_FOLDER_PATH\"\n"
                "mkdir -p \"$OUT_DIR\"\n"
                "if [ -f \"$SHIPPED\" ]; then cp \"$SHIPPED\" \"$OUT_DIR/LinkedProject.nsc\"; "
                "else \"$NS_EXECUTABLE\" --cpu -o \"$OUT_DIR/LinkedProject.nsc\" \"$LINKED\"; fi\n",
                safe_name, safe_name)) {
            goto fail;
        }
        escaped_compile = ns_xcode_escape(compile_script.data);
        if (!escaped_compile) goto fail;
    }

    if (!ns_xcode_buffer_append(&pbx,
                                "// !$*UTF8*$!\n"
                                "{\n"
                                "\tarchiveVersion = 1;\n"
                                "\tclasses = {};\n"
                                "\tobjectVersion = 56;\n"
                                "\tobjects = {\n\n"
                                "/* Begin PBXBuildFile section */\n")) {
        goto fail;
    }
    for (unsigned target = 1; target <= 3; ++target) {
        if (!ns_xcode_append_build_file(&pbx, target, 1, "NSApp.swift", "Sources") ||
            !ns_xcode_append_build_file(&pbx, target, 2, "NSBridge.c", "Sources") ||
            !ns_xcode_append_build_file(&pbx, target, 4, "LinkedProject.ns", "Resources")) {
            goto fail;
        }
        for (size_t i = 0; i < ns_xcode_resource_module_count; ++i) {
            if (!ns_xcode_append_build_file(&pbx, target, ns_xcode_resource_file_id(i), ns_xcode_resource_modules[i], "Resources")) goto fail;
        }
        for (size_t i = 0; i < ns_xcode_ui_asset_count; ++i) {
            if (!ns_xcode_append_build_file(&pbx, target, ns_xcode_asset_file_id(i), ns_xcode_ui_assets[i], "Resources")) goto fail;
        }
        if (has_app_icon &&
            !ns_xcode_append_build_file(&pbx, target, NS_XCODE_APP_ICON_FILE_ID, "App Icon Assets", "Resources")) goto fail;
        for (unsigned i = 0; i < assets.count; ++i) {
            if (!ns_xcode_append_build_file(&pbx, target, ns_xcode_project_asset_file_id(i), assets.name[i], "Resources")) goto fail;
        }
        for (size_t i = 0; i < ns_xcode_runtime_source_count; ++i) {
            if (!ns_xcode_append_build_file(&pbx, target, NS_XCODE_RUNTIME_SOURCE_BASE + (unsigned)i, ns_xcode_runtime_sources[i], "Sources")) goto fail;
        }
        for (size_t i = 0; i < ns_xcode_feature_source_count; ++i) {
            if (!ns_xcode_append_build_file(&pbx, target, NS_XCODE_FEATURE_SOURCE_BASE + (unsigned)i, ns_xcode_feature_sources[i], "Sources")) goto fail;
        }
    }
    if (!ns_xcode_buffer_append(&pbx, "/* End PBXBuildFile section */\n\n/* Begin PBXFileReference section */\n") ||
        !ns_xcode_append_file_reference(&pbx, 1, "sourcecode.swift", "NSApp.swift", "Sources/NSApp.swift") ||
        !ns_xcode_append_file_reference(&pbx, 2, "sourcecode.c.c", "NSBridge.c", "Sources/NSBridge.c") ||
        !ns_xcode_append_file_reference(&pbx, 3, "sourcecode.c.h", "NSBridge.h", "Sources/NSBridge.h") ||
        !ns_xcode_append_file_reference(&pbx, 4, "text", "LinkedProject.ns", "Generated/LinkedProject.ns") ||
        !ns_xcode_append_file_reference(&pbx, 5, "text", "std.ns", "Resources/std.ns") ||
        !ns_xcode_append_file_reference(&pbx, 6, "text", "shader.ns", "Resources/shader.ns") ||
        !ns_xcode_append_file_reference(&pbx, 7, "text", "simd.ns", "Resources/simd.ns") ||
        !ns_xcode_append_file_reference(&pbx, 8, "text.xcconfig", "NS.Generated.xcconfig", "Config/NS.Generated.xcconfig") ||
        !ns_xcode_append_file_reference(&pbx, 9, "text.xcconfig", "NS.Local.xcconfig", "Config/NS.Local.xcconfig") ||
        (has_app_icon && !ns_xcode_append_file_reference(&pbx, NS_XCODE_APP_ICON_FILE_ID, "folder.assetcatalog",
                                                         "Assets.xcassets", "Resources/Assets.xcassets")) ||
        !ns_xcode_append_source_folder_reference(&pbx, source_root)) {
        goto fail;
    }
    for (unsigned i = 0; i < assets.count; ++i) {
        if (!ns_xcode_append_asset_folder_reference(&pbx, i, assets.name[i], assets.path[i], assets.is_dir[i])) goto fail;
    }
    for (size_t i = 3; i < ns_xcode_resource_module_count; ++i) {
        ns_xcode_buffer path = {0};
        if (!ns_xcode_buffer_appendf(&path, "Resources/%s", ns_xcode_resource_modules[i]) ||
            !ns_xcode_append_file_reference(&pbx, ns_xcode_resource_file_id(i), "text", ns_xcode_resource_modules[i], path.data)) {
            ns_xcode_buffer_free(&path);
            goto fail;
        }
        ns_xcode_buffer_free(&path);
    }
    for (size_t i = 0; i < ns_xcode_ui_asset_count; ++i) {
        ns_xcode_buffer path = {0};
        const char *type = strstr(ns_xcode_ui_assets[i], ".json") ? "text.json" : "file";
        if (!ns_xcode_buffer_appendf(&path, "Resources/%s", ns_xcode_ui_assets[i]) ||
            !ns_xcode_append_file_reference(&pbx, ns_xcode_asset_file_id(i), type, ns_xcode_ui_assets[i], path.data)) {
            ns_xcode_buffer_free(&path);
            goto fail;
        }
        ns_xcode_buffer_free(&path);
    }
    for (size_t i = 0; i < ns_xcode_runtime_source_count; ++i) {
        ns_xcode_buffer path = {0};
        if (!ns_xcode_buffer_appendf(&path, "Runtime/src/%s", ns_xcode_runtime_sources[i]) ||
            !ns_xcode_append_file_reference(&pbx, NS_XCODE_RUNTIME_SOURCE_BASE + (unsigned)i, "sourcecode.c.c", ns_xcode_runtime_sources[i], path.data)) {
            ns_xcode_buffer_free(&path);
            goto fail;
        }
        ns_xcode_buffer_free(&path);
    }
    for (size_t i = 0; i < ns_xcode_feature_source_count; ++i) {
        ns_xcode_buffer path = {0};
        const char *type = strstr(ns_xcode_feature_sources[i], ".swift") ? "sourcecode.swift" :
                           strstr(ns_xcode_feature_sources[i], ".m") ? "sourcecode.c.objc" : "sourcecode.c.c";
        if (!ns_xcode_buffer_appendf(&path, "Native/src/%s", ns_xcode_feature_sources[i]) ||
            !ns_xcode_append_file_reference(&pbx, NS_XCODE_FEATURE_SOURCE_BASE + (unsigned)i, type, ns_xcode_feature_sources[i], path.data)) {
            ns_xcode_buffer_free(&path);
            goto fail;
        }
        ns_xcode_buffer_free(&path);
    }
    for (unsigned target = 1; target <= 3; ++target) {
        char product_id[25];
        ns_xcode_id(product_id, 60, target);
        if (!ns_xcode_buffer_appendf(&pbx,
                                     "\t\t%s /* %s.app */ = {isa = PBXFileReference; explicitFileType = wrapper.application; "
                                     "includeInIndex = 0; path = \"%s.app\"; sourceTree = BUILT_PRODUCTS_DIR; };\n",
                                     product_id, escaped_safe, escaped_safe)) {
            goto fail;
        }
    }
    if (!ns_xcode_buffer_append(&pbx, "/* End PBXFileReference section */\n\n/* Begin PBXGroup section */\n")) goto fail;
    char main_group[25], products_group[25], managed_group[25], source_folder[25];
    ns_xcode_id(main_group, 2, 1);
    ns_xcode_id(products_group, 2, 2);
    ns_xcode_id(managed_group, 2, 3);
    ns_xcode_id(source_folder, 40, NS_XCODE_PROJECT_SOURCE_FILE_ID);
    // The main group lists the project's sources, then one entry per packaged
    // path, then the managed project and its products.
    if (!ns_xcode_buffer_appendf(&pbx, "\t\t%s = {isa = PBXGroup; children = (%s /* Project Sources */", main_group, source_folder)) {
        goto fail;
    }
    for (unsigned i = 0; i < assets.count; ++i) {
        char asset_folder[25];
        ns_xcode_id(asset_folder, 40, ns_xcode_project_asset_file_id(i));
        if (!ns_xcode_buffer_appendf(&pbx, ", %s /* Project Assets: %s */", asset_folder, assets.name[i])) goto fail;
    }
    if (!ns_xcode_buffer_appendf(&pbx,
                                 ", %s /* %s.nsproject */, %s /* Products */); "
                                 "sourceTree = \"<group>\"; };\n"
                                 "\t\t%s /* Products */ = {isa = PBXGroup; children = (",
                                 managed_group, escaped_safe, products_group, products_group)) {
        goto fail;
    }
    for (unsigned target = 1; target <= 3; ++target) {
        char product_id[25];
        ns_xcode_id(product_id, 60, target);
        if (!ns_xcode_buffer_appendf(&pbx, "%s%s /* %s.app */", target == 1 ? "" : ", ", product_id, escaped_safe)) goto fail;
    }
    if (!ns_xcode_buffer_appendf(&pbx,
                                 "); name = Products; sourceTree = \"<group>\"; };\n"
                                 "\t\t%s /* %s.nsproject */ = {\n"
                                 "\t\t\tisa = PBXGroup;\n"
                                 "\t\t\tchildren = (\n",
                                 managed_group, escaped_safe)) {
        goto fail;
    }
    const unsigned managed_fixed[] = {1, 2, 3, 4, 5, 6, 7, 8, 9};
    const char *const managed_names[] = {"NSApp.swift", "NSBridge.c", "NSBridge.h", "LinkedProject.ns", "std.ns",
                                         "shader.ns", "simd.ns", "NS.Generated.xcconfig", "NS.Local.xcconfig"};
    for (size_t i = 0; i < sizeof(managed_fixed) / sizeof(managed_fixed[0]); ++i) {
        char id[25];
        ns_xcode_id(id, 40, managed_fixed[i]);
        if (!ns_xcode_buffer_appendf(&pbx, "\t\t\t\t%s /* %s */,\n", id, managed_names[i])) goto fail;
    }
    if (has_app_icon) {
        char id[25];
        ns_xcode_id(id, 40, NS_XCODE_APP_ICON_FILE_ID);
        if (!ns_xcode_buffer_appendf(&pbx, "\t\t\t\t%s /* Assets.xcassets */,\n", id)) goto fail;
    }
    for (size_t i = 3; i < ns_xcode_resource_module_count; ++i) {
        char id[25];
        ns_xcode_id(id, 40, ns_xcode_resource_file_id(i));
        if (!ns_xcode_buffer_appendf(&pbx, "\t\t\t\t%s /* %s */,\n", id, ns_xcode_resource_modules[i])) goto fail;
    }
    for (size_t i = 0; i < ns_xcode_ui_asset_count; ++i) {
        char id[25];
        ns_xcode_id(id, 40, ns_xcode_asset_file_id(i));
        if (!ns_xcode_buffer_appendf(&pbx, "\t\t\t\t%s /* %s */,\n", id, ns_xcode_ui_assets[i])) goto fail;
    }
    for (size_t i = 0; i < ns_xcode_runtime_source_count; ++i) {
        char id[25];
        ns_xcode_id(id, 40, NS_XCODE_RUNTIME_SOURCE_BASE + (unsigned)i);
        if (!ns_xcode_buffer_appendf(&pbx, "\t\t\t\t%s /* %s */,\n", id, ns_xcode_runtime_sources[i])) goto fail;
    }
    for (size_t i = 0; i < ns_xcode_feature_source_count; ++i) {
        char id[25];
        ns_xcode_id(id, 40, NS_XCODE_FEATURE_SOURCE_BASE + (unsigned)i);
        if (!ns_xcode_buffer_appendf(&pbx, "\t\t\t\t%s /* %s */,\n", id, ns_xcode_feature_sources[i])) goto fail;
    }
    if (!ns_xcode_buffer_appendf(&pbx,
                                 "\t\t\t);\n"
                                 "\t\t\tname = \"%s.nsproject\";\n"
                                 "\t\t\tpath = \"%s.nsproject\";\n"
                                 "\t\t\tsourceTree = \"<group>\";\n"
                                 "\t\t};\n"
                                 "/* End PBXGroup section */\n\n"
                                 "/* Begin PBXNativeTarget section */\n",
                                 escaped_safe, escaped_safe)) {
        goto fail;
    }
    ns_xcode_buffer target_names[3] = {{0}, {0}, {0}};
    if (!ns_xcode_buffer_appendf(&target_names[0], "%s macOS", safe_name) ||
        !ns_xcode_buffer_appendf(&target_names[1], "%s iOS", safe_name) ||
        !ns_xcode_buffer_appendf(&target_names[2], "%s visionOS", safe_name)) {
        for (unsigned i = 0; i < 3; ++i) ns_xcode_buffer_free(&target_names[i]);
        goto fail;
    }
    for (unsigned target = 1; target <= 3; ++target) {
        if (!ns_xcode_append_native_target(&pbx, target, target_names[target - 1].data, safe_name, spec->link_native,
                                           spec->link_emu)) {
            for (unsigned i = 0; i < 3; ++i) ns_xcode_buffer_free(&target_names[i]);
            goto fail;
        }
    }
    if (!ns_xcode_buffer_append(&pbx, "/* End PBXNativeTarget section */\n\n/* Begin PBXProject section */\n")) {
        for (unsigned i = 0; i < 3; ++i) ns_xcode_buffer_free(&target_names[i]);
        goto fail;
    }
    char project_id[25], project_config_list[25];
    ns_xcode_id(project_id, 1, 1);
    ns_xcode_id(project_config_list, 71, 1);
    char target_ids[3][25];
    for (unsigned i = 0; i < 3; ++i) ns_xcode_id(target_ids[i], 20, i + 1);
    if (!ns_xcode_buffer_appendf(
            &pbx,
            "\t\t%s /* Project object */ = {\n"
            "\t\t\tisa = PBXProject;\n"
            "\t\t\tattributes = {\n"
            "\t\t\t\tBuildIndependentTargetsInParallel = YES;\n"
            "\t\t\t\tLastSwiftUpdateCheck = 1600;\n"
            "\t\t\t\tLastUpgradeCheck = 1600;\n"
            "\t\t\t\tNSProjectGeneratorVersion = " NS_XCODE_GENERATOR_VERSION ";\n"
            "\t\t\t\t%s\n"
            "\t\t\t\tTargetAttributes = {\n"
            "\t\t\t\t\t%s = {CreatedOnToolsVersion = 16.0; ProvisioningStyle = Automatic;};\n"
            "\t\t\t\t\t%s = {CreatedOnToolsVersion = 16.0; ProvisioningStyle = Automatic;};\n"
            "\t\t\t\t\t%s = {CreatedOnToolsVersion = 16.0; ProvisioningStyle = Automatic;};\n"
            "\t\t\t\t};\n"
            "\t\t\t};\n"
            "\t\t\tbuildConfigurationList = %s /* Build configuration list for PBXProject */;\n"
            "\t\t\tcompatibilityVersion = \"Xcode 14.0\";\n"
            "\t\t\tdevelopmentRegion = en;\n"
            "\t\t\thasScannedForEncodings = 0;\n"
            "\t\t\tknownRegions = (en, Base);\n"
            "\t\t\tmainGroup = %s;\n"
            "\t\t\tproductRefGroup = %s /* Products */;\n"
            "\t\t\tprojectDirPath = \"\";\n"
            "\t\t\tprojectRoot = \"\";\n"
            "\t\t\ttargets = (%s /* %s */, %s /* %s */, %s /* %s */);\n"
            "\t\t};\n"
            "/* End PBXProject section */\n\n"
            "/* Begin PBXResourcesBuildPhase section */\n",
            project_id, assets_marker.data, target_ids[0], target_ids[1], target_ids[2], project_config_list, main_group, products_group, target_ids[0],
            target_names[0].data, target_ids[1], target_names[1].data, target_ids[2], target_names[2].data)) {
        for (unsigned i = 0; i < 3; ++i) ns_xcode_buffer_free(&target_names[i]);
        goto fail;
    }
    for (unsigned target = 1; target <= 3; ++target) {
        if (!ns_xcode_append_resources_phase(&pbx, target, &assets, has_app_icon)) {
            for (unsigned i = 0; i < 3; ++i) ns_xcode_buffer_free(&target_names[i]);
            goto fail;
        }
    }
    if (!ns_xcode_buffer_append(&pbx,
                                "/* End PBXResourcesBuildPhase section */\n\n"
                                "/* Begin PBXShellScriptBuildPhase section */\n")) {
        for (unsigned i = 0; i < 3; ++i) ns_xcode_buffer_free(&target_names[i]);
        goto fail;
    }
    for (unsigned target = 1; target <= 3; ++target) {
        if (!ns_xcode_append_shell_phase(&pbx, 10, target, "Refresh NS Project", escaped_script)) {
            for (unsigned i = 0; i < 3; ++i) ns_xcode_buffer_free(&target_names[i]);
            goto fail;
        }
        const char *cook_script = "set -e\n\"$NS_EXECUTABLE\" cook \"$NS_PROJECT_ROOT\" --platform \"$PLATFORM_NAME\" --output \"$TARGET_BUILD_DIR/$UNLOCALIZED_RESOURCES_FOLDER_PATH\"\n";
        char *escaped_cook = ns_xcode_escape(cook_script);
        ns_bool cooked = escaped_cook && ns_xcode_append_shell_phase(&pbx, 15, target, "Cook Textures", escaped_cook);
        free(escaped_cook);
        if (!cooked) {
            for (unsigned i = 0; i < 3; ++i) ns_xcode_buffer_free(&target_names[i]);
            goto fail;
        }
        if ((spec->link_native || spec->link_emu) &&
            !ns_xcode_append_shell_phase(&pbx, 14, target, spec->link_native ? "Compile NS Program" : "Build NS Image",
                                         escaped_compile)) {
            for (unsigned i = 0; i < 3; ++i) ns_xcode_buffer_free(&target_names[i]);
            goto fail;
        }
    }
    if (!ns_xcode_buffer_append(&pbx,
                                "/* End PBXShellScriptBuildPhase section */\n\n"
                                "/* Begin PBXSourcesBuildPhase section */\n")) {
        for (unsigned i = 0; i < 3; ++i) ns_xcode_buffer_free(&target_names[i]);
        goto fail;
    }
    for (unsigned target = 1; target <= 3; ++target) {
        if (!ns_xcode_append_sources_phase(&pbx, target)) {
            for (unsigned i = 0; i < 3; ++i) ns_xcode_buffer_free(&target_names[i]);
            goto fail;
        }
    }
    if (!ns_xcode_buffer_append(&pbx,
                                "/* End PBXSourcesBuildPhase section */\n\n"
                                "/* Begin XCBuildConfiguration section */\n") ||
        !ns_xcode_append_project_config(&pbx, 1) || !ns_xcode_append_project_config(&pbx, 2) ||
        !ns_xcode_append_app_target_config(&pbx, 1, 1, target_names[0].data, safe_name, "macOS", "macosx", "macosx",
                                           "MACOSX_DEPLOYMENT_TARGET", "12.0", "6", has_app_icon, spec->link_native,
                                           signing_teams.values[0][0]) ||
        !ns_xcode_append_app_target_config(&pbx, 1, 2, target_names[0].data, safe_name, "macOS", "macosx", "macosx",
                                           "MACOSX_DEPLOYMENT_TARGET", "12.0", "6", has_app_icon, spec->link_native,
                                           signing_teams.values[0][1]) ||
        !ns_xcode_append_app_target_config(&pbx, 2, 1, target_names[1].data, safe_name, "iOS", "iphoneos",
                                           "iphoneos iphonesimulator", "IPHONEOS_DEPLOYMENT_TARGET", "16.0", "1,2", has_app_icon,
                                           spec->link_native, signing_teams.values[1][0]) ||
        !ns_xcode_append_app_target_config(&pbx, 2, 2, target_names[1].data, safe_name, "iOS", "iphoneos",
                                           "iphoneos iphonesimulator", "IPHONEOS_DEPLOYMENT_TARGET", "16.0", "1,2", has_app_icon,
                                           spec->link_native, signing_teams.values[1][1]) ||
        !ns_xcode_append_app_target_config(&pbx, 3, 1, target_names[2].data, safe_name, "visionOS", "xros", "xros xrsimulator",
                                           "XROS_DEPLOYMENT_TARGET", "26.0", "7", has_app_icon, spec->link_native,
                                           signing_teams.values[2][0]) ||
        !ns_xcode_append_app_target_config(&pbx, 3, 2, target_names[2].data, safe_name, "visionOS", "xros", "xros xrsimulator",
                                           "XROS_DEPLOYMENT_TARGET", "26.0", "7", has_app_icon, spec->link_native,
                                           signing_teams.values[2][1])) {
        for (unsigned i = 0; i < 3; ++i) ns_xcode_buffer_free(&target_names[i]);
        goto fail;
    }
    if (!ns_xcode_buffer_append(&pbx,
                                "/* End XCBuildConfiguration section */\n\n"
                                "/* Begin XCConfigurationList section */\n")) {
        for (unsigned i = 0; i < 3; ++i) ns_xcode_buffer_free(&target_names[i]);
        goto fail;
    }
    char project_debug[25], project_release[25];
    ns_xcode_id(project_debug, 70, 1);
    ns_xcode_id(project_release, 70, 2);
    if (!ns_xcode_buffer_appendf(&pbx,
                                 "\t\t%s /* Build configuration list for PBXProject */ = {\n"
                                 "\t\t\tisa = XCConfigurationList;\n"
                                 "\t\t\tbuildConfigurations = (%s /* Debug */, %s /* Release */);\n"
                                 "\t\t\tdefaultConfigurationIsVisible = 0;\n"
                                 "\t\t\tdefaultConfigurationName = Release;\n"
                                 "\t\t};\n",
                                 project_config_list, project_debug, project_release)) {
        for (unsigned i = 0; i < 3; ++i) ns_xcode_buffer_free(&target_names[i]);
        goto fail;
    }
    for (unsigned target = 1; target <= 3; ++target) {
        if (!ns_xcode_append_target_config_list(&pbx, target, target_names[target - 1].data)) {
            for (unsigned i = 0; i < 3; ++i) ns_xcode_buffer_free(&target_names[i]);
            goto fail;
        }
    }
    for (unsigned i = 0; i < 3; ++i) ns_xcode_buffer_free(&target_names[i]);
    if (!ns_xcode_buffer_appendf(&pbx,
                                 "/* End XCConfigurationList section */\n"
                                 "\t};\n"
                                 "\trootObject = %s /* Project object */;\n"
                                 "}\n",
                                 project_id) ||
        !ns_xcode_write(project_file, pbx.data, pbx.len, overwrite_project)) {
        goto fail;
    }
    free(source_root);
    ns_xcode_assets_free(&assets);
    ns_xcode_buffer_free(&assets_marker);
    free(escaped_script);
    free(escaped_compile);
    free(escaped_safe);
    ns_xcode_signing_teams_free(&signing_teams);
    ns_xcode_buffer_free(&script);
    ns_xcode_buffer_free(&compile_script);
    ns_xcode_buffer_free(&pbx);
    return true;

fail:
    fprintf(stderr, "project: failed to generate Xcode app project\n");
    free(source_root);
    ns_xcode_assets_free(&assets);
    ns_xcode_buffer_free(&assets_marker);
    free(escaped_script);
    free(escaped_compile);
    free(escaped_safe);
    ns_xcode_signing_teams_free(&signing_teams);
    ns_xcode_buffer_free(&script);
    ns_xcode_buffer_free(&compile_script);
    ns_xcode_buffer_free(&pbx);
    return false;
}

static ns_bool ns_xcode_append_legacy_config(ns_xcode_buffer *pbx, unsigned target, unsigned variant) {
    char config_id[25];
    char generated_id[25];
    ns_xcode_id(config_id, 74, target * 10 + variant);
    ns_xcode_id(generated_id, 40, 8);
    return ns_xcode_buffer_appendf(
        pbx,
        "\t\t%s /* %s */ = {\n"
        "\t\t\tisa = XCBuildConfiguration;\n"
        "\t\t\tbaseConfigurationReference = %s /* NS.Generated.xcconfig */;\n"
        "\t\t\tbuildSettings = {};\n"
        "\t\t\tname = %s;\n"
        "\t\t};\n",
        config_id, variant == 1 ? "Debug" : "Release", generated_id, variant == 1 ? "Debug" : "Release");
}

static ns_bool ns_xcode_append_legacy_config_list(ns_xcode_buffer *pbx, unsigned target, const char *target_name) {
    char list_id[25], debug_id[25], release_id[25];
    ns_xcode_id(list_id, 75, target);
    ns_xcode_id(debug_id, 74, target * 10 + 1);
    ns_xcode_id(release_id, 74, target * 10 + 2);
    char *escaped_target = ns_xcode_escape(target_name);
    ns_bool ok = escaped_target &&
                 ns_xcode_buffer_appendf(
                     pbx,
                     "\t\t%s /* Build configuration list for PBXLegacyTarget \"%s\" */ = {\n"
                     "\t\t\tisa = XCConfigurationList;\n"
                     "\t\t\tbuildConfigurations = (%s /* Debug */, %s /* Release */);\n"
                     "\t\t\tdefaultConfigurationIsVisible = 0;\n"
                     "\t\t\tdefaultConfigurationName = Release;\n"
                     "\t\t};\n",
                     list_id, escaped_target, debug_id, release_id);
    free(escaped_target);
    return ok;
}

static ns_bool ns_xcode_append_legacy_target(ns_xcode_buffer *pbx, unsigned target, const char *target_name,
                                             const char *command) {
    char target_id[25], config_list_id[25];
    ns_xcode_id(target_id, 21, target);
    ns_xcode_id(config_list_id, 75, target);
    char *escaped_target = ns_xcode_escape(target_name);
    ns_bool ok = escaped_target &&
                 ns_xcode_buffer_appendf(
                     pbx,
                     "\t\t%s /* %s */ = {\n"
                     "\t\t\tisa = PBXLegacyTarget;\n"
                     "\t\t\tbuildArgumentsString = \"%s\";\n"
                     "\t\t\tbuildConfigurationList = %s /* Build configuration list for PBXLegacyTarget \"%s\" */;\n"
                     "\t\t\tbuildPhases = ();\n"
                     "\t\t\tbuildToolPath = \"%s\";\n"
                     "\t\t\tbuildWorkingDirectory = \"%s\";\n"
                     "\t\t\tdependencies = ();\n"
                     "\t\t\tname = \"%s\";\n"
                     "\t\t\tpassBuildSettingsInEnvironment = 1;\n"
                     "\t\t\tproductName = \"%s\";\n"
                     "\t\t};\n",
                     target_id, escaped_target, command, config_list_id, escaped_target, "$(NS_EXECUTABLE)", "$(NS_PROJECT_ROOT)",
                     escaped_target, escaped_target);
    free(escaped_target);
    return ok;
}

static ns_bool ns_xcode_generate_library_pbx(const char *project_file, const char *safe_name) {
    ns_bool overwrite_project = ns_xcode_generated_native_project(project_file);
    if (ns_xcode_file_exists(project_file) && !overwrite_project) return true;
    ns_xcode_buffer pbx = {0};
    char *escaped_safe = ns_xcode_escape(safe_name);
    if (!escaped_safe ||
        !ns_xcode_buffer_append(&pbx,
                                "// !$*UTF8*$!\n"
                                "{\n"
                                "\tarchiveVersion = 1;\n"
                                "\tclasses = {};\n"
                                "\tobjectVersion = 56;\n"
                                "\tobjects = {\n\n"
                                "/* Begin PBXFileReference section */\n") ||
        !ns_xcode_append_file_reference(&pbx, 8, "text.xcconfig", "NS.Generated.xcconfig", "Config/NS.Generated.xcconfig") ||
        !ns_xcode_append_file_reference(&pbx, 9, "text.xcconfig", "NS.Local.xcconfig", "Config/NS.Local.xcconfig")) {
        goto fail;
    }
    char main_group[25], managed_group[25], generated_ref[25], local_ref[25];
    ns_xcode_id(main_group, 2, 1);
    ns_xcode_id(managed_group, 2, 3);
    ns_xcode_id(generated_ref, 40, 8);
    ns_xcode_id(local_ref, 40, 9);
    if (!ns_xcode_buffer_appendf(
            &pbx,
            "/* End PBXFileReference section */\n\n"
            "/* Begin PBXGroup section */\n"
            "\t\t%s = {isa = PBXGroup; children = (%s /* %s.nsproject */); sourceTree = \"<group>\";};\n"
            "\t\t%s /* %s.nsproject */ = {isa = PBXGroup; children = (%s /* NS.Generated.xcconfig */, "
            "%s /* NS.Local.xcconfig */); name = \"%s.nsproject\"; path = \"%s.nsproject\"; sourceTree = \"<group>\";};\n"
            "/* End PBXGroup section */\n\n"
            "/* Begin PBXLegacyTarget section */\n",
            main_group, managed_group, escaped_safe, managed_group, escaped_safe, generated_ref, local_ref, escaped_safe,
            escaped_safe) ||
        !ns_xcode_append_legacy_target(&pbx, 1, "NS Build", "build \\\"$(NS_PROJECT_ROOT)\\\"") ||
        !ns_xcode_append_legacy_target(&pbx, 2, "NS Test", "test \\\"$(NS_PROJECT_ROOT)\\\"") ||
        !ns_xcode_buffer_append(&pbx,
                                "/* End PBXLegacyTarget section */\n\n"
                                "/* Begin PBXProject section */\n")) {
        goto fail;
    }
    char project_id[25], project_list[25], build_target[25], test_target[25];
    ns_xcode_id(project_id, 1, 1);
    ns_xcode_id(project_list, 71, 1);
    ns_xcode_id(build_target, 21, 1);
    ns_xcode_id(test_target, 21, 2);
    if (!ns_xcode_buffer_appendf(
            &pbx,
            "\t\t%s /* Project object */ = {\n"
            "\t\t\tisa = PBXProject;\n"
            "\t\t\tattributes = {BuildIndependentTargetsInParallel = YES; LastUpgradeCheck = 1600;};\n"
            "\t\t\tbuildConfigurationList = %s /* Build configuration list for PBXProject */;\n"
            "\t\t\tcompatibilityVersion = \"Xcode 14.0\";\n"
            "\t\t\tdevelopmentRegion = en;\n"
            "\t\t\thasScannedForEncodings = 0;\n"
            "\t\t\tknownRegions = (en, Base);\n"
            "\t\t\tmainGroup = %s;\n"
            "\t\t\tprojectDirPath = \"\";\n"
            "\t\t\tprojectRoot = \"\";\n"
            "\t\t\ttargets = (%s /* NS Build */, %s /* NS Test */);\n"
            "\t\t};\n"
            "/* End PBXProject section */\n\n"
            "/* Begin XCBuildConfiguration section */\n",
            project_id, project_list, main_group, build_target, test_target) ||
        !ns_xcode_append_project_config(&pbx, 1) || !ns_xcode_append_project_config(&pbx, 2) ||
        !ns_xcode_append_legacy_config(&pbx, 1, 1) || !ns_xcode_append_legacy_config(&pbx, 1, 2) ||
        !ns_xcode_append_legacy_config(&pbx, 2, 1) || !ns_xcode_append_legacy_config(&pbx, 2, 2) ||
        !ns_xcode_buffer_append(&pbx,
                                "/* End XCBuildConfiguration section */\n\n"
                                "/* Begin XCConfigurationList section */\n")) {
        goto fail;
    }
    char debug_id[25], release_id[25];
    ns_xcode_id(debug_id, 70, 1);
    ns_xcode_id(release_id, 70, 2);
    if (!ns_xcode_buffer_appendf(
            &pbx,
            "\t\t%s /* Build configuration list for PBXProject */ = {isa = XCConfigurationList; "
            "buildConfigurations = (%s /* Debug */, %s /* Release */); defaultConfigurationIsVisible = 0; "
            "defaultConfigurationName = Release;};\n",
            project_list, debug_id, release_id) ||
        !ns_xcode_append_legacy_config_list(&pbx, 1, "NS Build") ||
        !ns_xcode_append_legacy_config_list(&pbx, 2, "NS Test") ||
        !ns_xcode_buffer_appendf(&pbx,
                                 "/* End XCConfigurationList section */\n"
                                 "\t};\n"
                                 "\trootObject = %s /* Project object */;\n"
                                 "}\n",
                                 project_id) ||
        !ns_xcode_write(project_file, pbx.data, pbx.len, overwrite_project)) {
        goto fail;
    }
    free(escaped_safe);
    ns_xcode_buffer_free(&pbx);
    return true;

fail:
    fprintf(stderr, "project: failed to generate Xcode library project\n");
    free(escaped_safe);
    ns_xcode_buffer_free(&pbx);
    return false;
}

ns_bool ns_project_generate_xcode(const ns_project_spec *spec) {
    if (!spec || !spec->root.data || !spec->safe_name.data || !spec->ns_executable.data) {
        fprintf(stderr, "project: incomplete Xcode project specification\n");
        return false;
    }

    ns_xcode_changed_files = spec->changed_files;
    if (ns_xcode_changed_files) *ns_xcode_changed_files = 0;

    char *root = ns_xcode_str_dup(spec->root);
    char *safe_name = ns_xcode_str_dup(spec->safe_name);
    char *version = ns_xcode_str_dup(spec->version);
    char *executable = ns_xcode_str_dup(spec->ns_executable);
    char *runtime_root = ns_xcode_str_dup(spec->runtime_root);
    char *linked_source = ns_xcode_str_dup(spec->linked_source);
    char *bin = root ? ns_xcode_path_join(root, "bin") : NULL;
    ns_xcode_buffer project_basename = {0};
    ns_xcode_buffer managed_basename = {0};
    char *project_dir = NULL;
    char *project_file = NULL;
    char *managed_root = NULL;
    ns_bool ok = root && safe_name && version && executable && bin && safe_name[0] && strchr(safe_name, '/') == NULL &&
                 strchr(safe_name, '\\') == NULL && strcmp(safe_name, ".") != 0 && strcmp(safe_name, "..") != 0 &&
                 ns_xcode_buffer_appendf(&project_basename, "%s.xcodeproj", safe_name) &&
                 ns_xcode_buffer_appendf(&managed_basename, "%s.nsproject", safe_name);
    if (!ok) {
        fprintf(stderr, "project: invalid or out-of-memory Xcode project specification\n");
        goto cleanup;
    }
    project_dir = ns_xcode_path_join(bin, project_basename.data);
    project_file = project_dir ? ns_xcode_path_join(project_dir, "project.pbxproj") : NULL;
    managed_root = ns_xcode_path_join(bin, managed_basename.data);
    if (!project_dir || !project_file || !managed_root || !ns_xcode_make_dirs(project_dir) || !ns_xcode_make_dirs(managed_root) ||
        !ns_xcode_write_config(spec, managed_root, safe_name, root, executable)) {
        ok = false;
        goto cleanup;
    }

    if (spec->kind == NS_PROJECT_APP && !spec->host_build) {
        if (!runtime_root || !runtime_root[0] || !linked_source) {
            fprintf(stderr, "project: app generation requires the embedded runtime SDK and linked NS source\n");
            ok = false;
            goto cleanup;
        }
        ok = ns_xcode_refresh_app(spec, managed_root, runtime_root, linked_source, safe_name, version) &&
             ns_xcode_generate_app_pbx(spec, project_file, safe_name);
    } else if (spec->kind == NS_PROJECT_LIBRARY || (spec->kind == NS_PROJECT_APP && spec->host_build)) {
        ok = ns_xcode_generate_library_pbx(project_file, safe_name);
    } else {
        fprintf(stderr, "project: unknown project kind for Xcode generation\n");
        ok = false;
    }

cleanup:
    ns_xcode_changed_files = NULL;
    free(root);
    free(safe_name);
    free(version);
    free(executable);
    free(runtime_root);
    free(linked_source);
    free(bin);
    free(project_dir);
    free(project_file);
    free(managed_root);
    ns_xcode_buffer_free(&project_basename);
    ns_xcode_buffer_free(&managed_basename);
    return ok;
}
