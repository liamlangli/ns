#include "ns_test.h"
#include "ns_os.h"
#include "../lib/include/os_regex_win.h"
#ifndef NS_WIN
#include <regex.h>
#endif

// Exercise the Windows matcher on the other hosts too. The ASCII cases
// use the system POSIX ERE implementation as an independent oracle.
static void test_ignore_patterns(void) {
    const char *patterns[] = {
        "(^|/)vendor(/|$)", "^src/keep[.]ns$", "_test[.]ns$", "[^a-z]+\\.",
        "a(b|c)*d?", "(ab){2,3}", "^[[:digit:]]{2,}$", "[^/]+/file[0-9]+",
        "^x{0,2}y$", "^a(b?)*$", "[]-]", "[[]", "(x|x?)*z", "x{0}z"
    };
    const char *paths[] = {
        "", "vendor", "vendor2", "a/vendor/test", "dir/vendor", "src/keep.ns",
        "abc_test.ns", "_2.ns", "abcd", "abab", "ababab", "2", "42", "345",
        "src/file8", "y", "xxy", "xxxy", "abbb", "[", "]", "-", "xxxz", "z"
    };
    os_rx rx = {0};
    for (size_t i = 0; i < sizeof(patterns) / sizeof(patterns[0]); i++) {
        if (os_rx_compile(&rx, patterns[i])) ns_error("test", "invalid pattern %s\n", patterns[i]);
        ns_expect(rx.work != NULL, "Windows Lens pattern compiles.");
#ifndef NS_WIN
        regex_t ref;
        ns_expect(regcomp(&ref, patterns[i], REG_EXTENDED | REG_NOSUB) == 0, "ERE oracle compiles.");
        for (size_t j = 0; j < sizeof(paths) / sizeof(paths[0]); j++) {
            if (os_rx_match(&rx, paths[j]) != (regexec(&ref, paths[j], 0, NULL, 0) == 0)) {
                ns_error("test", "Lens regex mismatch for %s on %s\n", patterns[i], paths[j]);
                exit(EXIT_FAILURE);
            }
        }
        regfree(&ref);
#else
        (void)paths;
#endif
        os_rx_free(&rx);
    }
    ns_expect(!os_rx_compile(&rx, "^文件/.[.]ns$") &&
              os_rx_match(&rx, "文件/甲.ns") && !os_rx_match(&rx, "文件/甲乙.ns"),
              "A dot consumes one UTF-8 character.");
    os_rx_free(&rx);
    ns_expect(os_rx_compile(&rx, "[z-a]") && os_rx_compile(&rx, "(") &&
              os_rx_compile(&rx, "ab{2,1}") && os_rx_compile(&rx, "(a{255}){255}"),
              "Invalid and oversized ignore rules fail cleanly.");
}

int main(void) {
    test_ignore_patterns();
    ns_str path = ns_str_cstr("test/ns_os_test.c");
    i64 size = ns_os_file_size(path);
    ns_expect(size > 8, "ns_os_file_size returns the file size.");

    ns_str prefix = ns_os_read_file_part(path, 0, 8);
    ns_expect(prefix.data != ns_null && ns_str_equals(prefix, ns_str_cstr("#include")),
              "ns_os_read_file_part reads the requested range.");

    ns_str tail = ns_os_read_file_part(path, size - 4, 100);
    ns_expect(tail.data != ns_null && tail.len == 4,
              "ns_os_read_file_part truncates a range at EOF.");

    ns_str invalid = ns_os_read_file_part(path, size + 1, 1);
    ns_expect(invalid.data == ns_null, "ns_os_read_file_part rejects offsets beyond EOF.");

    ns_str missing = ns_str_cstr("test/does-not-exist");
    ns_expect(ns_os_file_size(missing) == -1, "ns_os_file_size reports a missing file.");
    ns_expect(ns_os_read_file(missing).data == ns_null, "ns_os_read_file reports a missing file.");

    ns_str_free(prefix);
    ns_str_free(tail);
    return 0;
}
