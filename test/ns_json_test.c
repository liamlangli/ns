#include "ns_test.h"

// Exhaust all ASCII values for the serializer escaping fix (c55a485).
static ns_bool escape_property(void) {
    for (int i = 0; i < 128; ++i) {
        i8 byte = (i8)i;
        ns_json_ref value = ns_json_make_string(ns_str_range(&byte, 1));
        if (!value) return false;
        ns_str out = ns_json_stringify(ns_json_get(value));
        if (out.data[0] != '"' || out.data[out.len - 1] != '"') return false;
        const char *special = "\b\f\n\r\t\"\\";
        const char *match = i ? strchr(special, i) : NULL;
        if (match) {
            if (out.len != 4 || out.data[1] != '\\' ||
                out.data[2] != "bfnrt\"\\"[match - special]) return false;
        } else if (i < 32) {
            char expected[9];
            snprintf(expected, sizeof expected, "\"\\u%04x\"", i);
            if (out.len != 8 || memcmp(out.data, expected, 8)) return false;
        } else if (out.len != 3 || out.data[1] != byte) return false;
    }
    return true;
}

// A quote closes a token only after an even run of backslashes.
static ns_bool quote_property(void) {
    for (int n = 0; n < 128; ++n) {
        char token[132], source[280];
        memset(token, '\\', n);
        strcpy(token + n, n % 2 ? "\"x" : "");
        snprintf(source, sizeof source, "{\"k%s\":\"%s\"}", token, token);
        ns_json_ref root = ns_json_parse(ns_str_cstr(source));
        ns_json_ref first = ns_json_get(root)->prop;
        if (!first || ns_json_get(first)->next) return false;
        ns_str key = ns_json_get(first)->key;
        if (key.len != (i32)strlen(token) + 1 || memcmp(key.data + 1, token, key.len - 1)) return false;
        if (!ns_str_equals(ns_json_to_string(first), ns_str_cstr(token))) return false;
    }
    return true;
}

static ns_bool append_property(void) {
    for (int size = 0; size <= 1024; size = 2 * size + 1) {
        ns_json_ref a = ns_json_parse(ns_str_cstr("[]"));
        ns_json_ref b = ns_json_make_object();
        for (int i = 0; i < size; ++i) {
            ns_json_push(a, ns_json_make_number(i));
            ns_json_set(b, ns_str_cstr("k"), ns_json_make_number(-i));
        }
        for (int j = 0; j < 2; ++j) {
            ns_json *parent = ns_json_get(j ? b : a);
            ns_json_ref child = parent->prop, last = 0;
            for (int i = 0; i < size; ++i) {
                if (!child || ns_json_to_number(child) != (j ? -i : i)) return false;
                last = child;
                child = ns_json_get(child)->next;
            }
            if (child || parent->tail != last) return false;
        }
    }
    return true;
}

int main() {
    ns_expect(escape_property(), "fresh references and ASCII escaping.");
    ns_expect(quote_property(), "escaped quotes in keys and values.");
    ns_expect(append_property(), "interleaved containers preserve order and tail.");
    ns_str s = ns_str_cstr("{\"a\":1,\"b\":true,\"c\":{\"d\":null,\"e\":4},\"f\":[5,6,7],\"g\":\"h\"}");
    {
        i32 j = ns_json_parse(s);
        ns_str r = ns_json_stringify(ns_json_get(j));
        ns_expect(ns_str_equals(s, r), "ns_json_parse & ns_json_to_string.");
    }

    {
        i32 o = ns_json_make_object();
        ns_json_set(o, ns_str_cstr("a"), ns_json_make_number(1));
        ns_json_set(o, ns_str_cstr("b"), ns_json_make_bool(true));
        i32 c = ns_json_make_object();
        ns_json_set(c, ns_str_cstr("d"), ns_json_make_null());
        ns_json_set(c, ns_str_cstr("e"), ns_json_make_number(4));
        ns_json_set(o, ns_str_cstr("c"), c);
        i32 a = ns_json_make_array();
        ns_json_push(a, ns_json_make_number(5));
        ns_json_push(a, ns_json_make_number(6));
        ns_json_push(a, ns_json_make_number(7));
        ns_json_set(o, ns_str_cstr("f"), a);
        ns_json_set(o, ns_str_cstr("g"), ns_json_make_string(ns_str_cstr("h")));
        ns_str r = ns_json_stringify(ns_json_get(o));
        ns_expect(ns_str_equals(s, r), "ns_json_make.");
    }

    return 0;
}