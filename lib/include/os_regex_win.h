// Capture-free extended regular expressions for Lens paths on Windows.
// Compile to a bounded Thompson NFA. Match all possible starts in a single
// pass, without recursive backtracking or a dependency on another DLL.
#pragma once

#include <stdlib.h>
#include <string.h>

enum {
    RX_NEXT = -1, RX_SPLIT = -2, RX_BOL = -3, RX_EOL = -4,
    RX_ANY = -5, RX_SET = -6, RX_ACCEPT = -7,
    RX_MAX_STATES = 8192, RX_MAX_DEPTH = 64
};

typedef struct os_rx_state {
    int op, next, arg;
} os_rx_state;

typedef struct os_rx {
    char *pattern;
    os_rx_state *states;
    int *work;
    int start, count, capacity;
} os_rx;

typedef struct os_rx_parser {
    os_rx *rx;
    const char *p;
    int depth;
    const char *error;
} os_rx_parser;

typedef struct os_rx_part {
    int head, tail;
} os_rx_part;

static void os_rx_free(os_rx *rx) {
    free(rx->pattern);
    free(rx->states);
    free(rx->work);
    memset(rx, 0, sizeof(*rx));
}

// Compare complete code points even when . or a class spans a UTF-8 name.
static int os_rx_char(const char **p) {
    unsigned char c = (unsigned char)**p;
    if (!c) return 0;
    ++*p;
    if (c < 0xc2 || c > 0xf4) return c;
    int n = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
    int value = c & (0x3f >> n);
    for (int i = 0; i < n; i++) {
        if (((unsigned char)(*p)[i] & 0xc0) != 0x80) return c;
        value = (value << 6) | ((*p)[i] & 63);
    }
    *p += n;
    return value;
}

static int os_rx_named(const char *s, size_t n, int ch) {
    int digit = ch >= '0' && ch <= '9', lower = ch >= 'a' && ch <= 'z';
    int upper = ch >= 'A' && ch <= 'Z', alpha = lower || upper;
    int graph = ch > 32 && ch < 127;
#define OS_RX_NAME(x) (n == sizeof(x) - 1 && !memcmp(s, x, n))
    if (OS_RX_NAME("alpha")) return alpha;
    if (OS_RX_NAME("alnum")) return alpha || digit;
    if (OS_RX_NAME("digit")) return digit;
    if (OS_RX_NAME("lower")) return lower;
    if (OS_RX_NAME("upper")) return upper;
    if (OS_RX_NAME("space")) return ch == ' ' || (ch >= 9 && ch <= 13);
    if (OS_RX_NAME("blank")) return ch == ' ' || ch == '\t';
    if (OS_RX_NAME("cntrl")) return ch < 32 || ch == 127;
    if (OS_RX_NAME("graph")) return graph;
    if (OS_RX_NAME("print")) return graph || ch == ' ';
    if (OS_RX_NAME("punct")) return graph && !alpha && !digit;
    if (OS_RX_NAME("xdigit")) return digit || (lower && ch <= 'f') || (upper && ch <= 'F');
#undef OS_RX_NAME
    return -1;
}

// Validate a bracket expression at compile time and use the same parser
// to test membership. A leading ] or trailing - is literal.
static int os_rx_set(const char **pos, int ch) {
    const char *p = *pos;
    int invert = *p == '^', matched = 0;
    p += invert;
    do {
        if (!*p) return -1;
        if (p[0] == '[' && p[1] == ':') {
            const char *end = strstr(p + 2, ":]");
            if (!end) return -1;
            int ok = os_rx_named(p + 2, (size_t)(end - p - 2), ch);
            if (ok < 0) return -1;
            matched |= ok;
            p = end + 2;
        } else {
            int lo = os_rx_char(&p), hi = lo;
            if (*p == '-' && p[1] && p[1] != ']') {
                p++;
                hi = os_rx_char(&p);
                if (hi < lo) return -1;
            }
            matched |= ch >= lo && ch <= hi;
        }
    } while (*p != ']');
    *pos = p + 1;
    return matched != invert;
}

static int os_rx_emit(os_rx_parser *s, int op, int next, int arg) {
    if (s->error) return 0;
    os_rx *rx = s->rx;
    if (rx->count >= rx->capacity) {
        if (rx->count >= RX_MAX_STATES) { s->error = "expression too large"; return 0; }
        int capacity = rx->capacity ? rx->capacity * 2 : 16;
        os_rx_state *states = realloc(rx->states, (size_t)capacity * sizeof(*states));
        if (!states) { s->error = "out of memory"; return 0; }
        rx->states = states;
        rx->capacity = capacity;
    }
    int id = rx->count++;
    rx->states[id] = (os_rx_state){op, next, arg};
    return id;
}

static os_rx_part os_rx_one(os_rx_parser *s, int op, int arg) {
    int id = os_rx_emit(s, op, 0, arg);
    return (os_rx_part){id, id};
}

static os_rx_part os_rx_expression(os_rx_parser *s);

static os_rx_part os_rx_atom(os_rx_parser *s) {
    int ch = os_rx_char(&s->p);
    if (ch == '(') {
        if (++s->depth > RX_MAX_DEPTH) {
            s->error = "expression nested too deeply";
            return (os_rx_part){0, 0};
        }
        os_rx_part part = os_rx_expression(s);
        s->depth--;
        if (!s->error && *s->p++ != ')') s->error = "unclosed group";
        return part;
    }
    if (ch == '[') {
        int off = (int)(s->p - s->rx->pattern);
        if (os_rx_set(&s->p, 0) < 0) s->error = "invalid bracket expression";
        return os_rx_one(s, RX_SET, off);
    }
    if (ch == '^') ch = RX_BOL;
    else if (ch == '$') ch = RX_EOL;
    else if (ch == '.') ch = RX_ANY;
    else if (ch == '\\') {
        ch = os_rx_char(&s->p);
        if (!ch) s->error = "trailing escape";
    } else if (ch == '*' || ch == '+' || ch == '?') s->error = "unexpected repetition";
    return os_rx_one(s, ch, 0);
}

static int os_rx_decimal(os_rx_parser *s) {
    int n = 0;
    while (*s->p >= '0' && *s->p <= '9') {
        n = n * 10 + (*s->p++ - '0');
        if (n > 255) { s->error = "repetition exceeds 255"; return 0; }
    }
    return n;
}

// Each fragment has one unpatched outgoing edge. Counted repetitions
// recompile only the atom being repeated, within the same state budget.
static os_rx_part os_rx_piece(os_rx_parser *s) {
    const char *atom = s->p;
    os_rx_part unit = os_rx_atom(s);
    if (s->error) return unit;
    int lo = 1, hi = 1;
    if (*s->p == '*') { lo = 0; hi = -1; s->p++; }
    else if (*s->p == '?') { lo = 0; s->p++; }
    else if (*s->p == '+') { hi = -1; s->p++; }
    else if (*s->p == '{' && s->p[1] >= '0' && s->p[1] <= '9') {
        s->p++;
        lo = hi = os_rx_decimal(s);
        if (*s->p == ',') {
            s->p++;
            hi = *s->p == '}' ? -1 : os_rx_decimal(s);
        }
        if (s->error || *s->p != '}' || (hi >= 0 && hi < lo)) {
            s->error = "invalid repetition";
            return unit;
        }
        s->p++;
    } else return unit;
    const char *end = s->p;
    int n = hi < 0 ? (lo ? lo : 1) : hi;
    if (!n) return os_rx_one(s, RX_NEXT, 0);
    os_rx_part result = unit;
    for (int i = 0; i < n && !s->error; i++) {
        if (i) {
            s->p = atom;
            unit = os_rx_atom(s);
            if (s->error) break;
        }
        int head = unit.head;
        if (hi < 0 && i + 1 == n) {
            int repeat = os_rx_emit(s, RX_SPLIT, 0, head);
            s->rx->states[unit.tail].next = repeat;
            unit.tail = repeat;
            if (!lo) head = repeat;
        } else if (i >= lo) {
            int join = os_rx_emit(s, RX_NEXT, 0, 0);
            head = os_rx_emit(s, RX_SPLIT, join, head);
            s->rx->states[unit.tail].next = join;
            unit.tail = join;
        }
        if (i) s->rx->states[result.tail].next = head;
        else result.head = head;
        result.tail = unit.tail;
    }
    s->p = end;
    return result;
}

static os_rx_part os_rx_sequence(os_rx_parser *s) {
    os_rx_part seq = os_rx_one(s, RX_NEXT, 0);
    while (!s->error && *s->p && *s->p != ')' && *s->p != '|') {
        os_rx_part piece = os_rx_piece(s);
        if (s->error) break;
        s->rx->states[seq.tail].next = piece.head;
        seq.tail = piece.tail;
    }
    return seq;
}

static os_rx_part os_rx_expression(os_rx_parser *s) {
    os_rx_part a = os_rx_sequence(s);
    while (!s->error && *s->p == '|') {
        s->p++;
        os_rx_part b = os_rx_sequence(s);
        int join = os_rx_emit(s, RX_NEXT, 0, 0);
        int branch = os_rx_emit(s, RX_SPLIT, a.head, b.head);
        if (s->error) break;
        s->rx->states[a.tail].next = s->rx->states[b.tail].next = join;
        a = (os_rx_part){branch, join};
    }
    return a;
}

static const char *os_rx_compile(os_rx *rx, const char *pattern) {
    size_t len = strlen(pattern) + 1;
    rx->pattern = malloc(len);
    if (!rx->pattern) return "out of memory";
    memcpy(rx->pattern, pattern, len);
    os_rx_parser parser = {rx, rx->pattern, 0, NULL};
    os_rx_part part = os_rx_expression(&parser);
    if (!parser.error && *parser.p) parser.error = "unexpected closing parenthesis";
    int accept = os_rx_emit(&parser, RX_ACCEPT, 0, 0);
    if (!parser.error) {
        rx->start = part.head;
        rx->states[part.tail].next = accept;
        rx->work = malloc(3 * (size_t)rx->count * sizeof(int));
        if (!rx->work) parser.error = "out of memory";
    }
    if (parser.error) os_rx_free(rx);
    return parser.error;
}

static void os_rx_add(int *list, int *count, int *seen, int pos, int id) {
    if (seen[id] == pos) return;
    seen[id] = pos;
    list[(*count)++] = id;
}

static int os_rx_match(const os_rx *rx, const char *path) {
    int *list = rx->work, *next = list + rx->count, *seen = next + rx->count;
    memset(seen, 0, (size_t)rx->count * sizeof(int));
    int count = 0;
    for (int pos = 1;; pos++) {
        int ch = os_rx_char(&path), n = 0;
        // Close over epsilon edges once per state, even in nullable cycles.
        os_rx_add(list, &count, seen, pos, rx->start);
        for (int i = 0; i < count; i++) {
            os_rx_state state = rx->states[list[i]];
            if (state.op == RX_ACCEPT) return 1;
            if (state.op == RX_SPLIT) os_rx_add(list, &count, seen, pos, state.arg);
            if (state.op == RX_NEXT || state.op == RX_SPLIT ||
                (state.op == RX_BOL && pos == 1) || (state.op == RX_EOL && !ch)) {
                os_rx_add(list, &count, seen, pos, state.next);
            } else if (ch) {
                int match = state.op == RX_ANY || state.op == ch;
                if (state.op == RX_SET) {
                    const char *p = rx->pattern + state.arg;
                    match = os_rx_set(&p, ch);
                }
                if (match) next[n++] = state.next;
            }
        }
        if (!ch) return 0;
        int *tmp = list;
        list = next;
        next = tmp;
        count = 0;
        for (int i = 0; i < n; i++) os_rx_add(list, &count, seen, pos + 1, list[i]);
    }
}
