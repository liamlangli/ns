// Run from the repository root after make bin/ns_json_test.
// clang -O3 -Iinclude -Iinclude/os -Iinclude/asm bench/json.c src/ns_json.c -Lbin -lns -o bin/json_bench
#include "ns_json.h"
#include <time.h>

int main(void) {
    const int count = 32768;
    for (int trial = 0; trial < 6; trial++) {
        ns_json_ref root = ns_json_parse(ns_str_cstr("[]"));
        clock_t start = clock();
        for (int i = 0; i < count; i++)
            ns_json_push(root, ns_json_make_number(i));
        double ms = 1000.0 * (clock() - start) / CLOCKS_PER_SEC;
        ns_json_ref child = ns_json_get(root)->prop;
        for (int i = 0; i < count; i++) {
            if (!child || ns_json_to_number(child) != i) return 1;
            child = ns_json_get(child)->next;
        }
        if (child) return 1;
        if (trial) printf("%.3f ms\n", ms);
    }
}
