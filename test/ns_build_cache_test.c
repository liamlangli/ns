#include "ns_build_cache.h"
#include "ns_incremental.h"
#include "ns_test.h"

#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static void path(char *out, const char *root, const char *relative) {
    snprintf(out, PATH_MAX, "%s/%s", root, relative);
}

static ns_bool write_text(const char *file, const char *text) {
    FILE *f = fopen(file, "wb");
    if (!f) return false;
    ns_bool ok = fwrite(text, 1, strlen(text), f) == strlen(text);
    return fclose(f) == 0 && ok;
}

// A build that records `inputs` for `artifact` under `config`, as `ns build`
// does once an artifact has been emitted.
static void record(const char *artifact, const char *config, const char **inputs, i32 count) {
    ns_build_cache cache;
    ns_build_cache_open(&cache, ns_str_cstr((char *)artifact), ns_str_cstr((char *)config));
    for (i32 i = 0; i < count; i++) ns_build_cache_add(&cache, ns_str_cstr((char *)inputs[i]));
    ns_expect(ns_build_cache_write(&cache), "a build writes its input stamps.");
    ns_build_cache_free(&cache);
}

// Freshness of a build that collects `inputs` for `artifact` under `config`.
static ns_bool fresh(const char *artifact, const char *config, const char **inputs, i32 count) {
    ns_build_cache cache;
    ns_build_cache_open(&cache, ns_str_cstr((char *)artifact), ns_str_cstr((char *)config));
    for (i32 i = 0; i < count; i++) ns_build_cache_add(&cache, ns_str_cstr((char *)inputs[i]));
    ns_bool result = ns_build_cache_fresh(&cache);
    ns_build_cache_free(&cache);
    return result;
}

// A bundle build records the files it compiles and the files it copies beside
// the artifact in separate groups.
static void record_bundle(const char *artifact, const char *config, const char **compiled,
                          i32 compiled_count, const char **packaged, i32 packaged_count) {
    ns_build_cache cache;
    ns_build_cache_open(&cache, ns_str_cstr((char *)artifact), ns_str_cstr((char *)config));
    for (i32 i = 0; i < compiled_count; i++) ns_build_cache_add(&cache, ns_str_cstr((char *)compiled[i]));
    for (i32 i = 0; i < packaged_count; i++) ns_build_cache_add_package(&cache, ns_str_cstr((char *)packaged[i]));
    ns_expect(ns_build_cache_write(&cache), "a bundle build writes its input stamps.");
    ns_build_cache_free(&cache);
}

// What the two groups of a build that collects `compiled` and `packaged` make
// of the recorded artifact.
static ns_build_cache_state state(const char *artifact, const char *config, const char **compiled,
                                  i32 compiled_count, const char **packaged, i32 packaged_count) {
    ns_build_cache cache;
    ns_build_cache_open(&cache, ns_str_cstr((char *)artifact), ns_str_cstr((char *)config));
    for (i32 i = 0; i < compiled_count; i++) ns_build_cache_add(&cache, ns_str_cstr((char *)compiled[i]));
    for (i32 i = 0; i < packaged_count; i++) ns_build_cache_add_package(&cache, ns_str_cstr((char *)packaged[i]));
    ns_build_cache_state result = ns_build_cache_state_of(&cache);
    ns_build_cache_free(&cache);
    return result;
}

#ifdef NS_INCREMENTAL_DARWIN
static void check_input_digests(char *root, char *source, char *assets, char *asset) {
    char *trees[] = {source, assets};
    char first[129], next[129], full[129], extra[PATH_MAX], index[PATH_MAX];
    int hits, hashed;
    ns_expect(ns_build_input_digests(root, trees, 2, first, &hits, &hashed) && !hits && hashed == 2,
              "new input index reads each file once.");
    ns_expect(ns_build_input_digests(root, trees, 2, next, &hits, &hashed) &&
              hits == 2 && !hashed && !strcmp(first, next), "warm index reads only metadata.");
    struct stat st;
    ns_expect(!stat(asset, &st), "record the original modification time.");
    struct timespec times[] = {st.st_atimespec, st.st_mtimespec};
    usleep(2000);
    ns_expect(write_text(asset, "two\n") && !utimensat(AT_FDCWD, asset, times, 0),
              "edit same-size contents and restore the modification time.");
    ns_expect(ns_build_input_digests(root, trees, 2, next, &hits, &hashed) && hits == 1 && hashed == 1 &&
              !memcmp(first, next, 64) && strcmp(first + 64, next + 64), "ctime invalidates only the edited asset.");
    ns_expect(ns_build_input_digests("-", trees, 2, full, &hits, &hashed) && hashed == 2 && !strcmp(full, next),
              "uncached and incremental input keys agree.");
    path(extra, assets, "extra");
    ns_expect(write_text(extra, "more") && ns_build_input_digests(root, trees, 2, next, &hits, &hashed) &&
              hits == 2 && hashed == 1 && strcmp(next, full), "new directory entry updates the key.");
    ns_expect(!remove(extra) && ns_build_input_digests(root, trees, 2, next, &hits, &hashed) &&
              hits == 2 && !hashed && !strcmp(next, full), "deletion restores the previous content key.");
    path(index, root, "input-digests-v1");
    ns_expect(write_text(index, "truncated") && ns_build_input_digests(root, trees, 2, next, &hits, &hashed) &&
              hashed == 2 && !strcmp(next, full), "damaged input index is rebuilt.");
    ns_expect(write_text(asset, "one\n") && ns_build_input_digests(root, trees, 2, next, &hits, &hashed) &&
              !strcmp(first, next), "restoring original bytes restores the key.");
}
#endif

int main(void) {
    char root[] = "/tmp/ns-build-cache-XXXXXX";
    ns_expect(mkdtemp(root) != ns_null, "build cache test creates a fixture directory.");

    char main_ns[PATH_MAX], other_ns[PATH_MAX], artifact[PATH_MAX], cache_file[PATH_MAX];
    char assets[PATH_MAX], asset_file[PATH_MAX];
    path(main_ns, root, "main.ns");
    path(other_ns, root, "other.ns");
    path(artifact, root, "demo");
    path(cache_file, root, ".ns-build/demo.cache");
    path(assets, root, "assets");
    path(asset_file, root, "assets/data.txt");
    ns_expect(write_text(main_ns, "fn main() {}\n") && write_text(other_ns, "fn other() {}\n"),
              "build cache test creates source fixtures.");

    ns_str expected_cache = ns_build_cache_path(ns_str_cstr(artifact));
    ns_expect(ns_str_equals(expected_cache, ns_str_cstr(cache_file)),
              "the cache of an artifact lives in .ns-build beside it.");
    ns_str_free(expected_cache);

    const char *inputs[] = {main_ns, other_ns};
    const char *config = "kind 1 output demo";
    ns_expect(!fresh(artifact, config, inputs, 2),
              "a build with no recorded inputs is never fresh.");

    ns_expect(write_text(artifact, "emitted\n"), "build cache test emits an artifact fixture.");
    record(artifact, config, inputs, 2);
    ns_expect(access(cache_file, R_OK) == 0, "the cache file is written beside the artifact.");
    ns_expect(fresh(artifact, config, inputs, 2),
              "unchanged inputs keep a recorded artifact up to date.");

    struct timespec touched[2] = {{time(ns_null) + 5, 0}, {time(ns_null) + 5, 0}};
    ns_expect(utimensat(AT_FDCWD, main_ns, touched, 0) == 0, "build cache test touches a source.");
    ns_expect(fresh(artifact, config, inputs, 2),
              "a touched source with unchanged contents does not force a rebuild.");

    ns_expect(write_text(main_ns, "fn main() { }\n"), "build cache test edits a source.");
    ns_expect(!fresh(artifact, config, inputs, 2), "an edited source forces a rebuild.");
    record(artifact, config, inputs, 2);
    ns_expect(fresh(artifact, config, inputs, 2), "the rebuild records the edited source.");

    char added_ns[PATH_MAX];
    path(added_ns, root, "added.ns");
    ns_expect(write_text(added_ns, "fn added() {}\n"), "build cache test adds a source.");
    const char *grown[] = {main_ns, other_ns, added_ns};
    ns_expect(!fresh(artifact, config, grown, 3), "a source added to the build forces a rebuild.");
    record(artifact, config, grown, 3);
    ns_expect(fresh(artifact, config, grown, 3), "the rebuild records the added source.");

    ns_expect(remove(added_ns) == 0, "build cache test removes a source.");
    ns_expect(!fresh(artifact, config, inputs, 2), "a deleted input forces a rebuild.");
    record(artifact, config, inputs, 2);

    // Inputs the linker discovers are recorded without being collected again,
    // so they are checked against the files on disk instead.
    ns_expect(fresh(artifact, config, inputs, 1),
              "an unchanged input that is not collected again keeps the artifact up to date.");
    ns_expect(write_text(other_ns, "fn other() { }\n"), "build cache test edits a discovered input.");
    ns_expect(!fresh(artifact, config, inputs, 1), "an edited discovered input forces a rebuild.");
    record(artifact, config, inputs, 2);

    ns_expect(!fresh(artifact, "kind 2 output demo", inputs, 2),
              "a different build configuration forces a rebuild.");
    ns_expect(fresh(artifact, config, inputs, 2),
              "the recorded configuration keeps matching builds up to date.");

    ns_expect(remove(artifact) == 0, "build cache test removes the artifact.");
    ns_expect(!fresh(artifact, config, inputs, 2), "a missing artifact forces a rebuild.");
    ns_expect(write_text(artifact, "emitted\n"), "build cache test re-emits the artifact.");

    ns_expect(mkdir(assets, 0755) == 0 && write_text(asset_file, "one\n"),
              "build cache test creates a packaged asset.");
#ifdef NS_INCREMENTAL_DARWIN
    check_input_digests(root, main_ns, assets, asset_file);
#endif
    ns_build_cache cache;
    ns_build_cache_open(&cache, ns_str_cstr(artifact), ns_str_cstr((char *)config));
    ns_build_cache_add(&cache, ns_str_cstr(main_ns));
    ns_build_cache_add(&cache, ns_str_cstr(other_ns));
    ns_build_cache_add_tree(&cache, ns_str_cstr(assets));
    ns_expect(!ns_build_cache_fresh(&cache), "an asset added to a bundle forces a rebuild.");
    ns_expect(ns_build_cache_write(&cache), "the rebuild records the packaged asset.");
    ns_build_cache_free(&cache);

    ns_build_cache_open(&cache, ns_str_cstr(artifact), ns_str_cstr((char *)config));
    ns_build_cache_add(&cache, ns_str_cstr(main_ns));
    ns_build_cache_add(&cache, ns_str_cstr(other_ns));
    ns_build_cache_add_tree(&cache, ns_str_cstr(assets));
    ns_expect(ns_build_cache_fresh(&cache), "unchanged assets keep a bundle up to date.");
    ns_build_cache_free(&cache);

    ns_expect(write_text(asset_file, "two\n"), "build cache test edits a packaged asset.");
    ns_build_cache_open(&cache, ns_str_cstr(artifact), ns_str_cstr((char *)config));
    ns_build_cache_add(&cache, ns_str_cstr(main_ns));
    ns_build_cache_add(&cache, ns_str_cstr(other_ns));
    ns_build_cache_add_tree(&cache, ns_str_cstr(assets));
    ns_expect(!ns_build_cache_fresh(&cache), "an edited asset forces a rebuild.");
    ns_build_cache_free(&cache);

    ns_expect(write_text(cache_file, "ns-build-cache/v0\nstamp bogus\n"),
              "build cache test corrupts the cache file.");
    ns_expect(!fresh(artifact, config, inputs, 2),
              "a cache file from another version is ignored instead of trusted.");

    // A packaged input - a script, a model, an image - is recorded apart from
    // the compiled ones, so editing one re-packages a bundle without
    // recompiling a module that did not change.
    const char *packaged[] = {asset_file};
    record_bundle(artifact, config, inputs, 2, packaged, 1);
    ns_build_cache_state settled = state(artifact, config, inputs, 2, packaged, 1);
    ns_expect(!settled.compile && !settled.package, "an unchanged bundle stays up to date.");

    ns_expect(write_text(asset_file, "three\n"), "build cache test edits a packaged file.");
    ns_build_cache_state edited = state(artifact, config, inputs, 2, packaged, 1);
    ns_expect(!edited.compile && edited.package,
              "an edited packaged file re-packages the bundle without recompiling it.");

    // A build that only re-packages writes the cache without compiling, so it
    // keeps the stamp of an input the linker discovered but did not collect.
    ns_build_cache_open(&cache, ns_str_cstr(artifact), ns_str_cstr((char *)config));
    ns_build_cache_add(&cache, ns_str_cstr(main_ns));
    ns_build_cache_add_package(&cache, ns_str_cstr(asset_file));
    ns_build_cache_state carried = ns_build_cache_state_of(&cache);
    ns_expect(!carried.compile && carried.package, "a re-package leaves the compiled module alone.");
    ns_expect(ns_build_cache_write(&cache), "the re-package records the carried input.");
    ns_build_cache_free(&cache);
    ns_expect(fresh(artifact, config, inputs, 2),
              "a re-package keeps the discovered input guarding the artifact.");

    ns_expect(write_text(other_ns, "fn other() {  }\n"), "build cache test edits the discovered input.");
    ns_expect(state(artifact, config, inputs, 1, packaged, 1).compile,
              "the discovered input still forces a recompile after a re-package.");

    return 0;
}
