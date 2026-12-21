#include "ns_json.h"

static ns_json *_ns_json_stack = ns_null;
static ns_str _ns_json_str = ns_str_null;

i32 ns_json_parse_value(ns_json_ctx *ctx);

static ns_bool ns_json_is_space(i8 c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

static ns_bool ns_json_has_prefix(ns_str s, i32 i, const i8 *lit, i32 n) {
    if (i < 0 || i + n > s.len) return false;
    return strncmp(s.data + i, lit, n) == 0;
}

ns_json_ref ns_json_make(ns_json_type type) {
    if (!ns_array_length(_ns_json_stack)) ns_array_push(_ns_json_stack, (ns_json){0});
    ns_json_ref i = ns_array_length(_ns_json_stack);
    ns_array_push(_ns_json_stack, (ns_json){.type = type});
    return i;
}

ns_json* ns_json_get(ns_json_ref i) {
    return &_ns_json_stack[i];
}

ns_json_ref ns_json_make_null() {
    return ns_json_make(NS_JSON_NULL);
}

ns_json_ref ns_json_make_bool(ns_bool b) {
    return ns_json_make(b ? NS_JSON_TRUE : NS_JSON_FALSE);
}

ns_json_ref ns_json_make_number(f64 n) {
    i32 i = ns_json_make(NS_JSON_NUMBER);
    _ns_json_stack[i].n = n;
    return i;
}

ns_json_ref ns_json_make_string(ns_str s) {
    i32 i = ns_json_make(NS_JSON_STRING);
    _ns_json_stack[i].str = s;
    return i;
}

ns_json_ref ns_json_make_array() {
    return ns_json_make(NS_JSON_ARRAY);
}

ns_json_ref ns_json_make_object() {
    return ns_json_make(NS_JSON_OBJECT);
}

f64 ns_json_to_number(ns_json_ref i) {
    ns_json *j = &_ns_json_stack[i];
    if (j->type == NS_JSON_NUMBER) {
        return j->n;
    }
    return 0;
}

i32 ns_json_to_i32(ns_json_ref i) {
    return (i32)ns_json_to_number(i);
}

ns_str ns_json_to_string(ns_json_ref i) {
    ns_json *j = &_ns_json_stack[i];
    if (j->type == NS_JSON_STRING) {
        return j->str;
    }
    return ns_str_null;
}

ns_json_ref ns_json_get_prop(ns_json_ref i, ns_str key) {
    ns_json *j = &_ns_json_stack[i];
    ns_json_ref c = j->prop;
    while (c) {
        ns_json *child = ns_json_get(c);
        if (ns_str_equals(child->key, key)) {
            return c;
        }
        c = child->next;
    }
    return 0;
}

ns_json_ref ns_json_get_item(ns_json_ref i, i32 index) {
    ns_json *j = &_ns_json_stack[i];
    ns_json_ref c = j->prop;
    i32 count = 0;
    while (c) {
        if (count == index) {
            return c;
        }
        count++;
        c = ns_json_get(c)->next;
    }
    return 0;
}

ns_bool ns_json_number_is_int(f64 n) {
    return n == (i32)n;
}

i32 ns_json_skip_whitespace(ns_json_ctx *ctx) {
    ns_str s = ctx->s;
    i32 i = ctx->i;
    while (i < s.len && ns_json_is_space(s.data[i])) {
        i++;
    }
    ctx->i = i;
    return i;
}

i32 ns_json_skip_whitespace_comma(ns_json_ctx *ctx) {
    ns_str s = ctx->s;
    i32 i = ctx->i;
    while (i < s.len && (ns_json_is_space(s.data[i]) || s.data[i] == ',')) {
        i++;
    }
    ctx->i = i;
    return i;
}

// Keep the original escaped bytes for both object keys and string values.
static ns_str ns_json_scan_string(ns_json_ctx *ctx) {
    ns_str s = ctx->s;
    i32 start = ctx->i;
    if (start >= s.len || s.data[start] != '"') return ns_str_null;
    start++;
    ns_bool escaped = false;
    for (i32 i = start; i < s.len; ++i) {
        i8 c = s.data[i];
        if (c == '"' && !escaped) {
            ctx->i = i + 1;
            return ns_str_range(s.data + start, i - start);
        }
        if (c == '\n' || c == '\r') break;
        escaped = c == '\\' && !escaped;
    }
    ns_error("ns_json", "unterminated string value\n");
    return ns_str_null;
}

i32 ns_json_parse_number(ns_json_ctx *ctx) {
    ns_str s = ctx->s;
    i32 i = ctx->i;
    i32 start = i;
    if (i < s.len && s.data[i] == '-') i++;
    while (i < s.len && (s.data[i] >= '0' && s.data[i] <= '9')) i++;
    if (i < s.len && s.data[i] == '.') {
        i++;
        while (i < s.len && (s.data[i] >= '0' && s.data[i] <= '9')) i++;
    }
    if (i < s.len && (s.data[i] == 'e' || s.data[i] == 'E')) {
        i++;
        if (i < s.len && (s.data[i] == '+' || s.data[i] == '-')) i++;
        while (i < s.len && (s.data[i] >= '0' && s.data[i] <= '9')) i++;
    }
    if (i == start || (i == start + 1 && s.data[start] == '-')) {
        ns_error("ns_json", "invalid number value\n");
        return 0;
    }
    f64 n = ns_str_to_f64(ns_str_range(s.data + start, i - start));
    ctx->i = i;
    return ns_json_make_number(n);
}

void ns_json_push(ns_json_ref j, ns_json_ref c) {
    if (!c) return;
    ns_json *json = ns_json_get(j);
    if (json->tail) ns_json_get(json->tail)->next = c;
    else json->prop = c;
    json->tail = c;
}

void ns_json_set(ns_json_ref j, ns_str key, ns_json_ref c) {
    if (c) ns_json_get(c)->key = key;
    ns_json_push(j, c);
}

ns_json_ref ns_json_parse_object(ns_json_ctx *ctx) {
    ns_str s = ctx->s;
    if (ctx->i < s.len && s.data[ctx->i] == '{') {
        ctx->i++;
        ns_json_ref j = ns_json_make_object();
        while (ctx->i < s.len && s.data[ctx->i] != '}') {
            ns_json_skip_whitespace(ctx);
            ns_str key = ns_json_scan_string(ctx);
            if (key.len == 0) {
                ns_error("ns_json", "invalid object key\n");
            }
            // colon
            ns_json_skip_whitespace(ctx);
            if (ctx->i >= s.len) {
                ns_error("ns_json", "invalid object value\n");
            }
            if (s.data[ctx->i] != ':') {
                ns_error("ns_json", "expect colon\n");
            }
            ctx->i++;
            ns_json_ref v = ns_json_parse_value(ctx);
            if (v == 0) {
                ns_error("ns_json", "invalid object value\n");
            }

            ns_json_set(j, key, v);
            ns_json_skip_whitespace_comma(ctx);
        }
        ctx->i++;
        return j;
    }
    return 0;
}

ns_json_ref ns_json_parse_array(ns_json_ctx *ctx) {
    ns_str s = ctx->s;
    if (ctx->i < s.len && s.data[ctx->i] == '[') {
        ctx->i++;
        i32 j = ns_json_make_array();
        while (ctx->i < s.len && s.data[ctx->i] != ']') {
            i32 v = ns_json_parse_value(ctx);
            if (v == 0) {
                ns_error("ns_json", "invalid array value\n");
            }
            ns_json_push(j, v);
            ns_json_skip_whitespace_comma(ctx);
        }
        ctx->i++;
        return j;
    }
    return 0;
}

i32 ns_json_parse_value(ns_json_ctx *ctx) {
    // skip white space
    ns_str s = ctx->s;
    ns_json_skip_whitespace(ctx);
    if (ctx->i >= s.len) {
        ns_error("ns_json", "unexpected end of json value\n");
        return 0;
    }
    i8 c = s.data[ctx->i];
    switch (c)
    {
    case '{':
        return ns_json_parse_object(ctx);
    case '[':
        return ns_json_parse_array(ctx);
    case '"': {
        ns_str value = ns_json_scan_string(ctx);
        return value.data ? ns_json_make_string(value) : 0;
    }
    case 't':
        if (!ns_json_has_prefix(s, ctx->i, "true", 4)) return 0;
        ctx->i += 4;
        return ns_json_make_bool(true);
    case 'f':
        if (!ns_json_has_prefix(s, ctx->i, "false", 5)) return 0;
        ctx->i += 5;
        return ns_json_make_bool(false);
    case 'n':
        if (!ns_json_has_prefix(s, ctx->i, "null", 4)) return 0;
        ctx->i += 4;
        return ns_json_make_null();
    case '-':
    case '.':
    case '0': case '1': case '2': case '3': case '4':
    case '5': case '6': case '7': case '8': case '9':
        return ns_json_parse_number(ctx);
    default:
        ns_error("ns_json", "invalid json value\n");
        break;
    }
    return 0;
}

ns_json_ref ns_json_parse(ns_str s) {
    ns_array_set_length(_ns_json_stack, 0); // 0 is reserved for invalid
    ns_array_push(_ns_json_stack, (ns_json){.type = NS_JSON_INVALID});
    return ns_json_parse_value(&(ns_json_ctx){.s = s});
}

#define NS_JSON_PAD 4
#define NS_JSON_FLT_PRECISION 8
static const i8 *_ns_json_hex = "0123456789abcdef";

#define ns_str_append_char(a, c) (ns_array_push((a).data, c), (a).len++)

static void ns_json_append_escaped(ns_str s) {
    for (i32 i = 0; i < s.len; i++) {
        u8 c = (u8)s.data[i];
        switch (c) {
            case '\"': ns_str_append(&_ns_json_str, ns_str_cstr("\\\"")); break;
            case '\\': ns_str_append(&_ns_json_str, ns_str_cstr("\\\\")); break;
            case '\b': ns_str_append(&_ns_json_str, ns_str_cstr("\\b")); break;
            case '\f': ns_str_append(&_ns_json_str, ns_str_cstr("\\f")); break;
            case '\n': ns_str_append(&_ns_json_str, ns_str_cstr("\\n")); break;
            case '\r': ns_str_append(&_ns_json_str, ns_str_cstr("\\r")); break;
            case '\t': ns_str_append(&_ns_json_str, ns_str_cstr("\\t")); break;
            default:
                if (c < 0x20) {
                    ns_str_append(&_ns_json_str, ns_str_cstr("\\u00"));
                    ns_str_append_char(_ns_json_str, _ns_json_hex[(c >> 4) & 0x0f]);
                    ns_str_append_char(_ns_json_str, _ns_json_hex[c & 0x0f]);
                } else {
                    ns_str_append_char(_ns_json_str, (i8)c);
                }
                break;
        }
    }
}

ns_str ns_json_stringify_append(ns_json *json) {
    switch (json->type)
    {
    case NS_JSON_FALSE: ns_str_append(&_ns_json_str, ns_str_cstr("false")); break;
    case NS_JSON_TRUE: ns_str_append(&_ns_json_str, ns_str_cstr("true")); break;
    case NS_JSON_NULL: ns_str_append(&_ns_json_str, ns_str_cstr("null")); break;
    case NS_JSON_NUMBER: {
        if (ns_json_number_is_int(json->n)) {
            ns_str_append_i32(&_ns_json_str, (i32)json->n);
        } else {
            ns_str_append_f64(&_ns_json_str, json->n, NS_JSON_FLT_PRECISION);
        }
    } break;
    case NS_JSON_STRING: {
        ns_str_append_char(_ns_json_str, '"');
        ns_json_append_escaped(json->str);
        ns_str_append_char(_ns_json_str, '"');
    } break;
    case NS_JSON_ARRAY:
    case NS_JSON_OBJECT: {
        ns_bool object = json->type == NS_JSON_OBJECT;
        ns_str_append_char(_ns_json_str, object ? '{' : '[');
        for (i32 c = json->prop; c; c = ns_json_get(c)->next) {
            ns_json *child = ns_json_get(c);
            if (c != json->prop) ns_str_append_char(_ns_json_str, ',');
            if (object) {
                ns_str_append_char(_ns_json_str, '"');
                ns_json_append_escaped(child->key);
                ns_str_append_char(_ns_json_str, '"');
                ns_str_append_char(_ns_json_str, ':');
            }
            ns_json_stringify_append(child);
        }
        ns_str_append_char(_ns_json_str, object ? '}' : ']');
    } break;
    default:
        break;
    }
    return _ns_json_str;
}

ns_str ns_json_stringify(ns_json *json) {
    ns_array_set_length(_ns_json_str.data, 0);
    _ns_json_str.len = 0;
    return ns_json_stringify_append(json);
}
