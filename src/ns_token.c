#include "ns_token.h"
#include "ns_type.h"

ns_str ns_token_type_to_string(ns_token_type t) {
    switch (t) {
        ns_str_case(NS_TOKEN_AS);
        ns_str_case(NS_TOKEN_ASYNC);
        ns_str_case(NS_TOKEN_ASSERT);
        ns_str_case(NS_TOKEN_AWAIT);
        ns_str_case(NS_TOKEN_INT_LITERAL);
        ns_str_case(NS_TOKEN_FLT_LITERAL);
        ns_str_case(NS_TOKEN_STR_LITERAL);
        ns_str_case(NS_TOKEN_STR_FORMAT);
        ns_str_case(NS_TOKEN_COMMENT);
        ns_str_case(NS_TOKEN_LET);
        ns_str_case(NS_TOKEN_LIT);
        ns_str_case(NS_TOKEN_MATCH);
        ns_str_case(NS_TOKEN_MODULE);
        ns_str_case(NS_TOKEN_FN);
        ns_str_case(NS_TOKEN_IN);
        ns_str_case(NS_TOKEN_SPACE);
        ns_str_case(NS_TOKEN_STRUCT);
        ns_str_case(NS_TOKEN_TYPE);
        ns_str_case(NS_TOKEN_IDENTIFIER);
        ns_str_case(NS_TOKEN_TYPE_ANY);
        ns_str_case(NS_TOKEN_TYPE_VOID);
        ns_str_case(NS_TOKEN_TYPE_I8);
        ns_str_case(NS_TOKEN_TYPE_I16);
        ns_str_case(NS_TOKEN_TYPE_I32);
        ns_str_case(NS_TOKEN_TYPE_I64);
        ns_str_case(NS_TOKEN_TYPE_U8);
        ns_str_case(NS_TOKEN_TYPE_U16);
        ns_str_case(NS_TOKEN_TYPE_U32);
        ns_str_case(NS_TOKEN_TYPE_U64);
        ns_str_case(NS_TOKEN_TYPE_FP4);
        ns_str_case(NS_TOKEN_TYPE_F32);
        ns_str_case(NS_TOKEN_TYPE_F64);
        ns_str_case(NS_TOKEN_TYPE_BOOL);
        ns_str_case(NS_TOKEN_TYPE_STR);
        ns_str_case(NS_TOKEN_ASSIGN);
        ns_str_case(NS_TOKEN_COLON);
        ns_str_case(NS_TOKEN_ASSIGN_OP);
        ns_str_case(NS_TOKEN_ADD_OP);
        ns_str_case(NS_TOKEN_BITWISE_OP);
        ns_str_case(NS_TOKEN_CMP_OP);
        ns_str_case(NS_TOKEN_OPEN_BRACE);
        ns_str_case(NS_TOKEN_CLOSE_BRACE);
        ns_str_case(NS_TOKEN_OPEN_PAREN);
        ns_str_case(NS_TOKEN_CLOSE_PAREN);
        ns_str_case(NS_TOKEN_OPEN_BRACKET);
        ns_str_case(NS_TOKEN_CLOSE_BRACKET);
        ns_str_case(NS_TOKEN_EOL);
        ns_str_case(NS_TOKEN_EOF);
        ns_str_case(NS_TOKEN_RETURN);
        ns_str_case(NS_TOKEN_IF);
        ns_str_case(NS_TOKEN_ELSE);
        ns_str_case(NS_TOKEN_EQ_OP);
        ns_str_case(NS_TOKEN_COMMA);
        ns_str_case(NS_TOKEN_FOR);
        ns_str_case(NS_TOKEN_TO);
        ns_str_case(NS_TOKEN_OPS);
        ns_str_case(NS_TOKEN_USE);
        ns_str_case(NS_TOKEN_DOT);
        ns_str_case(NS_TOKEN_MUL_OP);
        ns_str_case(NS_TOKEN_REL_OP);
        ns_str_case(NS_TOKEN_SHIFT_OP);
        ns_str_case(NS_TOKEN_LOGIC_OP);
        ns_str_case(NS_TOKEN_RETURN_TYPE);
        ns_str_case(NS_TOKEN_MATCH_ARROW);
        ns_str_case(NS_TOKEN_ENUM);
        ns_str_case(NS_TOKEN_ANY);
        ns_str_case(NS_TOKEN_BREAK);
        ns_str_case(NS_TOKEN_CONTINUE);
        ns_str_case(NS_TOKEN_DO);
        ns_str_case(NS_TOKEN_LOOP);
        ns_str_case(NS_TOKEN_FALSE);
        ns_str_case(NS_TOKEN_NIL);
        ns_str_case(NS_TOKEN_REF);
        ns_str_case(NS_TOKEN_TRUE);
        ns_str_case(NS_TOKEN_QUESTION_MARK);
        ns_str_case(NS_TOKEN_BIT_INVERT_OP);
        ns_str_case(NS_TOKEN_UNKNOWN);
        ns_str_case(NS_TOKEN_INVALID);
    default:
        ns_error("token", "unknown token %d\n", t);
    }
    return ns_str_nil;
}

i32 ns_identifier_follow(char c) {
    // source text is utf8 by default: any non-ascii byte belongs to a
    // multibyte codepoint, which identifiers may contain
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$' || (c >= '0' && c <= '9') || (u8)c >= 0x80;
}

// Scan an optional numeric literal suffix. Unsuffixed int/float literals
// default to i32/f32; suffixes select the non-default widths.
i32 ns_token_number_suffix(ns_token_t *t, char *s, i32 i) {
    switch (s[i]) {
    case 's':
        if (!ns_identifier_follow(s[i + 1])) {
            t->suffix = NS_NUM_SUFFIX_I16;
            t->type = NS_TOKEN_INT_LITERAL;
            return i + 1;
        }
        break;
    case 'b':
        if (!ns_identifier_follow(s[i + 1])) {
            t->suffix = NS_NUM_SUFFIX_I8;
            t->type = NS_TOKEN_INT_LITERAL;
            return i + 1;
        }
        break;
    case 'h':
        if (s[i + 1] == 'b' && !ns_identifier_follow(s[i + 2])) {
            t->suffix = NS_NUM_SUFFIX_BF16;
            t->type = NS_TOKEN_FLT_LITERAL;
            return i + 2;
        }
        if (!ns_identifier_follow(s[i + 1])) {
            t->suffix = NS_NUM_SUFFIX_F16;
            t->type = NS_TOKEN_FLT_LITERAL;
            return i + 1;
        }
        break;
    case 'l':
        if (!ns_identifier_follow(s[i + 1])) {
            t->suffix = NS_NUM_SUFFIX_I64;
            t->type = NS_TOKEN_INT_LITERAL;
            return i + 1;
        }
        break;
    case 'd':
        if (!ns_identifier_follow(s[i + 1])) {
            t->suffix = NS_NUM_SUFFIX_F64;
            t->type = NS_TOKEN_FLT_LITERAL;
            return i + 1;
        }
        break;
    case 'u':
        switch (s[i + 1]) {
        case 's':
            if (!ns_identifier_follow(s[i + 2])) {
                t->suffix = NS_NUM_SUFFIX_U16;
                t->type = NS_TOKEN_INT_LITERAL;
                return i + 2;
            }
            break;
        case 'b':
            if (!ns_identifier_follow(s[i + 2])) {
                t->suffix = NS_NUM_SUFFIX_U8;
                t->type = NS_TOKEN_INT_LITERAL;
                return i + 2;
            }
            break;
        case 'l':
            if (!ns_identifier_follow(s[i + 2])) {
                t->suffix = NS_NUM_SUFFIX_U64;
                t->type = NS_TOKEN_INT_LITERAL;
                return i + 2;
            }
            break;
        default:
            if (!ns_identifier_follow(s[i + 1])) {
                t->suffix = NS_NUM_SUFFIX_U32;
                t->type = NS_TOKEN_INT_LITERAL;
                return i + 1;
            }
            break;
        }
        break;
    default:
        break;
    }
    t->type = NS_TOKEN_INT_LITERAL;
    return i;
}

i32 ns_token_float_suffix(ns_token_t *t, char *s, i32 i) {
    if (s[i] == 'h' && s[i + 1] == 'b' && !ns_identifier_follow(s[i + 2])) {
        t->suffix = NS_NUM_SUFFIX_BF16;
        t->type = NS_TOKEN_FLT_LITERAL;
        return i + 2;
    }
    if (s[i] == 'h' && !ns_identifier_follow(s[i + 1])) {
        t->suffix = NS_NUM_SUFFIX_F16;
        t->type = NS_TOKEN_FLT_LITERAL;
        return i + 1;
    }
    if (s[i] == 'd' && !ns_identifier_follow(s[i + 1])) {
        t->suffix = NS_NUM_SUFFIX_F64;
        t->type = NS_TOKEN_FLT_LITERAL;
        return i + 1;
    }
    t->type = NS_TOKEN_FLT_LITERAL;
    return i;
}

i32 ns_token_float_literal(ns_token_t *t, char *s, i32 i) {
    i32 j = i;
    while (s[j] >= '0' && s[j] <= '9') {
        j++;
    }
    if (s[j] == '.') {
        j++;
        while (s[j] >= '0' && s[j] <= '9') {
            j++;
        }
    }
    if (s[j] == 'e' || s[j] == 'E') {
        i32 k = j + 1;
        if (s[k] == '+' || s[k] == '-') k++;
        if (s[k] >= '0' && s[k] <= '9') {
            j = k + 1;
            while (s[j] >= '0' && s[j] <= '9') j++;
        }
    }
    j = ns_token_float_suffix(t, s, j);
    i32 len = j - i;
    t->val = ns_str_range(s + i, len);
    return j;
}

// > 0 mean there is a {separator}+
// = 0 mean there is no {separator}
i32 ns_token_separator(char *s, i32 i) {
    // Count consecutive separators starting at i. Stops at the first
    // non-separator (the null terminator qualifies), so it never reads past
    // the end of the (null-terminated) source buffer.
    i32 to = i;
    while (s[to] == ' ' || s[to] == '\t' || s[to] == '\v' || s[to] == ';') to++;
    return to - i;
}

#define ns_range_token(token, length) \
    sep = ns_token_separator(s, i + length);                 \
    if (sep == 0 && ns_identifier_follow(s[i + length]))   \
        goto identifier;                                \
    t->type = token;                                  \
    t->val = ns_str_range(s + f, length);                    \
    to = i + length + sep;

i32 ns_next_token(ns_token_t *t, ns_str src, ns_str filename, i32 f) {
    ns_unused(filename);
    i32 i = f;
    i32 to = f + 1;
    i32 l, sep;
    char *s = src.data;
    char lead = s[i]; // non-ascii utf8 lead bytes fall through to the identifier path
    t->suffix = NS_NUM_SUFFIX_NONE;
    switch (lead) {

    case '0': case '1': case '2': case '3': case '4':
    case '5': case '6': case '7': case '8': case '9': {
        if (s[i + 1] == 'x' || s[i + 1] == 'X') {
            // parse hex literal
            i += 2;
            while ((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f') || (s[i] >= 'A' && s[i] <= 'F')) {
                i++;
            }
            i = ns_token_number_suffix(t, s, i);
            t->val = ns_str_range(s + f, i - f);
            to = i;
        } else if (s[i + 1] == 'b' && (s[i + 2] == '0' || s[i + 2] == '1')) {
            // parse binary literal (a bare `0b` falls through to the decimal
            // path below, where the 'b' tail makes it an i8 literal)
            i += 2;
            while (s[i] == '0' || s[i] == '1') {
                i++;
            }
            i = ns_token_number_suffix(t, s, i);
            t->val = ns_str_range(s + f, i - f);
            to = i;
        } else if (s[i + 1] == 'o') {
            // parse octal literal
            i += 2;
            while (s[i] >= '0' && s[i] <= '7') {
                i++;
            }
            i = ns_token_number_suffix(t, s, i);
            t->val = ns_str_range(s + f, i - f);
            to = i;
        } else if (s[i + 1] == '.') {
            // parse float literal
            i = ns_token_float_literal(t, s, i);
            to = i;
        } else {
            while (s[i] >= '0' && s[i] <= '9') {
                i++;
            }
            if (s[i] == '.' || ((s[i] == 'e' || s[i] == 'E') &&
                ((s[i + 1] >= '0' && s[i + 1] <= '9') ||
                 ((s[i + 1] == '+' || s[i + 1] == '-') && s[i + 2] >= '0' && s[i + 2] <= '9')))) {
                // parse float literal
                i = ns_token_float_literal(t, s, f);
                to = i;
            } else {
                i = ns_token_number_suffix(t, s, i);
                t->val = ns_str_range(s + f, i - f);
                to = i;
            }
        }
    } break;

    case '.': {
        if (s[i + 1] >= '0' && s[i + 1] <= '9') {
            // parse float literal
            i = ns_token_float_literal(t, s, i);
            to = i;
        } else {
            t->type = NS_TOKEN_DOT;
            t->val = ns_str_range(s + f, 1);
            to = i + 1;
        }
    } break;

    case 'a': // as async await
    {
        if (strncmp(s + f, "assert", 6) == 0) {
            ns_range_token(NS_TOKEN_ASSERT, 6)
        } else if (strncmp(s + f, "async", 5) == 0) {
            ns_range_token(NS_TOKEN_ASYNC, 5)
        } else if (strncmp(s + f, "await", 5) == 0) {
            ns_range_token(NS_TOKEN_AWAIT, 5)
        } else if (strncmp(s + f, "any", 3) == 0) {
            ns_range_token(NS_TOKEN_TYPE_ANY, 3)
        } else if (strncmp(s + f, "as", 2) == 0) {
            ns_range_token(NS_TOKEN_AS, 2)
        } else {
            goto identifier;
        }
    } break;

    case 'b': // break
    {
        if (strncmp(s + f, "break", 5) == 0) {
            ns_range_token(NS_TOKEN_BREAK, 5)
        } else if (strncmp(s + f, "bool", 4) == 0) {
            ns_range_token(NS_TOKEN_TYPE_BOOL, 4)
        } else {
            goto identifier;
        }
    } break;

    case 'c': // continue
    {
        if (strncmp(s + f, "continue", 8) == 0) {
            ns_range_token(NS_TOKEN_CONTINUE, 8)
        } else {
            goto identifier;
        }
    } break;

    case 'd': // do
    {
        if (strncmp(s + f, "do", 2) == 0) {
            ns_range_token(NS_TOKEN_DO, 2)
        } else {
            goto identifier;
        }
    } break;

    case 'e': // else, enum
    {
        if (strncmp(s + f, "else", 4) == 0) {
            ns_range_token(NS_TOKEN_ELSE, 4)
        } else if (strncmp(s + f, "enum", 4) == 0) {
            ns_range_token(NS_TOKEN_ENUM, 4)
        } else {
            goto identifier;
        }
    } break;

    case 'f': // fn, for, f32, f64, false
    {
        if (strncmp(s + f, "fn", 2) == 0) {
            ns_range_token(NS_TOKEN_FN, 2)
        } else if (strncmp(s + f, "for", 3) == 0) {
            ns_range_token(NS_TOKEN_FOR, 3)
        } else if (strncmp(s + f, "fp4", 3) == 0) {
            ns_range_token(NS_TOKEN_TYPE_FP4, 3)
        } else if (strncmp(s + f, "f32", 3) == 0 || strncmp(s + f, "f64", 3) == 0) {
            sep = ns_token_separator(s, i + 3);
            if (sep == 0 && ns_identifier_follow(s[i + 3]))
                goto identifier;
            t->type = strncmp(s + f, "f32", 3) == 0 ? NS_TOKEN_TYPE_F32 : NS_TOKEN_TYPE_F64;
            t->val = ns_str_range(s + f, 3);
            to = i + 3 + sep;
        } else if (strncmp(s + f, "false", 5) == 0) {
            ns_range_token(NS_TOKEN_FALSE, 5)
        } else {
            goto identifier;
        }
    } break;

    case 'i': // if, in, i32, i64, i8, i16
    {
        if (strncmp(s + f, "if", 2) == 0) {
            ns_range_token(NS_TOKEN_IF, 2)
        } else if (strncmp(s + f, "in", 2) == 0) {
            ns_range_token(NS_TOKEN_IN, 2)
        } else if (strncmp(s + f, "i32", 3) == 0 || strncmp(s + f, "i16", 3) == 0 || strncmp(s + f, "i64", 3) == 0) {
            sep = ns_token_separator(s, i + 3);
            if (sep == 0 && ns_identifier_follow(s[i + 3]))
                goto identifier;
            t->type = strncmp(s + f, "i32", 3) == 0   ? NS_TOKEN_TYPE_I32
                      : strncmp(s + f, "i64", 3) == 0 ? NS_TOKEN_TYPE_I64
                                                      : NS_TOKEN_TYPE_I16;
            t->val = ns_str_range(s + f, 3);
            to = i + 3 + sep;
        } else if (strncmp(s + f, "i8", 2) == 0) {
            ns_range_token(NS_TOKEN_TYPE_I8, 2)
        } else {
            goto identifier;
        }
    } break;

case 'l': {
        if (strncmp(s + f, "let", 3) == 0) {
            ns_range_token(NS_TOKEN_LET, 3)
        } else if (strncmp(s + f, "lit", 3) == 0) {
            ns_range_token(NS_TOKEN_LIT, 3)
        } else if (strncmp(s + f, "loop", 4) == 0) {
            ns_range_token(NS_TOKEN_LOOP, 4)
        } else {
            goto identifier;
        }
    } break;

    case 'm': // match, mod
    {
        if (strncmp(s + f, "match", 5) == 0) {
            ns_range_token(NS_TOKEN_MATCH, 5)
        } else if (strncmp(s + f, "mod", 3) == 0) {
            ns_range_token(NS_TOKEN_MODULE, 3)
        } else {
            goto identifier;
        }
    } break;

    case 'n': // nil
    {
        if (strncmp(s + f, "nil", 3) == 0) {
            ns_range_token(NS_TOKEN_NIL, 3)
        } else {
            goto identifier;
        }
    } break;

    case 'o': // ops
    {
        if (strncmp(s + f, "ops", 3) == 0) {
            ns_range_token(NS_TOKEN_OPS, 3)
        } else {
            goto identifier;
        }
    } break;

    case 'r': // return, ref
    {
        if (strncmp(s + f, "return", 6) == 0) {
            ns_range_token(NS_TOKEN_RETURN, 6)
        } else if (strncmp(s + f, "ref", 3) == 0) {
            ns_range_token(NS_TOKEN_REF, 3)
        } else {
            goto identifier;
        }
    } break;

    case 's': // struct, str
    {
        if (strncmp(s + f, "struct", 6) == 0) {
            ns_range_token(NS_TOKEN_STRUCT, 6)
        } else if (strncmp(s + f, "str", 3) == 0) {
            ns_range_token(NS_TOKEN_TYPE_STR, 3)
        } else {
            goto identifier;
        }
    } break;

    case 't': // type true to
    {
        if (strncmp(s + f, "type", 4) == 0) {
            ns_range_token(NS_TOKEN_TYPE, 4)
        } else if (strncmp(s + f, "true", 4) == 0) {
            ns_range_token(NS_TOKEN_TRUE, 4)
        } else if (strncmp(s + f, "to", 2) == 0) {
            ns_range_token(NS_TOKEN_TO, 2)
        } else {
            goto identifier;
        }
    } break;

    case 'u': // u32, u64, u8, u16
    {
        if (strncmp(s + f, "u32", 3) == 0 || strncmp(s + f, "u64", 3) == 0 || strncmp(s + f, "u16", 3) == 0) {
            sep = ns_token_separator(s, i + 3);
            if (sep == 0 && ns_identifier_follow(s[i + 3]))
                goto identifier;
            t->type = strncmp(s + f, "u32", 3) == 0   ? NS_TOKEN_TYPE_U32
                      : strncmp(s + f, "u64", 3) == 0 ? NS_TOKEN_TYPE_U64
                                                      : NS_TOKEN_TYPE_U16;
            t->val = ns_str_range(s + f, 3);
            to = i + 3 + sep;
        } else if (strncmp(s + f, "use", 3) == 0) {
            ns_range_token(NS_TOKEN_USE, 3)
        } else if (strncmp(s + f, "u8", 2) == 0) {
            ns_range_token(NS_TOKEN_TYPE_U8, 2)
        } else {
            goto identifier;
        }
    } break;

    case 'v':
    {
        if (strncmp(s + f, "void", 4) == 0) {
            ns_range_token(NS_TOKEN_TYPE_VOID, 4);
        } else {
            goto identifier;
        }
    } break;

    case '(': {
        t->type = NS_TOKEN_OPEN_PAREN;
        t->val = ns_str_range(s + f, 1);
        to = i + 1;
    } break;
    case ')': {
        t->type = NS_TOKEN_CLOSE_PAREN;
        t->val = ns_str_range(s + f, 1);
        to = i + 1;
    } break;
    case '{': {
        t->type = NS_TOKEN_OPEN_BRACE;
        t->val = ns_str_range(s + f, 1);
        to = i + 1;
    } break;
    case '}': {
        t->type = NS_TOKEN_CLOSE_BRACE;
        t->val = ns_str_range(s + f, 1);
        to = i + 1;
    } break;
    case '[': {
        t->type = NS_TOKEN_OPEN_BRACKET;
        t->val = ns_str_range(s + f, 1);
        to = i + 1;
    } break;
    case ']': {
        t->type = NS_TOKEN_CLOSE_BRACKET;
        t->val = ns_str_range(s + f, 1);
        to = i + 1;
    } break;
    case 39: // '
    case 34: // "
    case 96: // `
    {
        // parse string LITERAL: utf8 payload passes through byte-wise (no
        // byte of a multibyte sequence can collide with an ascii quote), and
        // a backslash escapes the next byte so \" \' \` and \\ stay inside
        // the literal (they are resolved later by ns_str_unescape)
        char quote = lead;
        i++;
        while (s[i] != quote && s[i] != '\0') {
            if (s[i] == '\\' && s[i + 1] != '\0') i++;
            i++;
        }
        t->type = lead == 96 ? NS_TOKEN_STR_FORMAT : NS_TOKEN_STR_LITERAL;
        t->val = ns_str_range(s + f + 1, i - f - 1);
        to = s[i] == quote ? i + 1 : i;
    } break;
    case '!': {
        if (s[i + 1] == '=') {
            if (s[i + 2] == '=') {
                t->type = NS_TOKEN_EQ_OP;
                t->val = ns_str_range(s + f, 3);
                to = i + 3;
            } else {
                t->type = NS_TOKEN_EQ_OP;
                t->val = ns_str_range(s + f, 2);
                to = i + 2;
            }
        } else {
            t->type = NS_TOKEN_CMP_OP;
            t->val = ns_str_range(s + f, 1);
            to = i + 1;
        }
    } break;
    case '&':
    case '|': {
        if (s[i + 1] == '=') {
            // compound assignment, same as ^= / += / <<=
            t->type = NS_TOKEN_ASSIGN_OP;
            t->val = ns_str_range(s + f, 2);
            to = i + 2;
        } else if (s[i + 1] == lead) {
            t->type = NS_TOKEN_LOGIC_OP;
            t->val = ns_str_range(s + f, 2);
            to = i + 2;
        } else {
            t->type = NS_TOKEN_BITWISE_OP;
            t->val = ns_str_range(s + f, 1);
            to = i + 1;
        }
    } break;
    case '^': {
        if (s[i + 1] == '=') {
            t->type = NS_TOKEN_ASSIGN_OP;
            t->val = ns_str_range(s + f, 2);
            to = i + 2;
        } else {
            t->type = NS_TOKEN_BITWISE_OP;
            t->val = ns_str_range(s + f, 1);
            to = i + 1;
        }
    } break;
    case '=': {
        if (s[i + 1] == '>') {
            t->type = NS_TOKEN_MATCH_ARROW;
            t->val = ns_str_range(s + f, 2);
            to = i + 2;
        } else if (s[i + 1] == '=') {
            if (s[i + 2] == '=') {
                t->type = NS_TOKEN_EQ_OP;
                t->val = ns_str_range(s + f, 3);
                to = i + 3;
            } else {
                t->type = NS_TOKEN_EQ_OP;
                t->val = ns_str_range(s + f, 2);
                to = i + 2;
            }
        } else {
            t->type = NS_TOKEN_ASSIGN;
            t->val = ns_str_range(s + f, 1);
            to = i + 1;
        }
    } break;
    case '+': {
        if (s[i + 1] == '=') {
            t->type = NS_TOKEN_ASSIGN_OP;
            t->val = ns_str_range(s + f, 2);
            to = i + 2;
        } else {
            t->type = NS_TOKEN_ADD_OP;
            t->val = ns_str_range(s + f, 1);
            to = i + 1;
        }
    } break;
    case '-': {
        if (s[i + 1] == '=') {
            t->type = NS_TOKEN_ASSIGN_OP;
            t->val = ns_str_range(s + f, 2);
            to = i + 2;
        } else if (s[i + 1] == '>') {
            t->type = NS_TOKEN_RETURN_TYPE;
            t->val = ns_str_range(s + f, 2);
            to = i + 2;
        } else {
            // Keep '-' as an operator even when it directly precedes a number.
            // The parser handles negative values as unary expressions. Treating
            // the sign as part of the literal makes `width-54.0` tokenize as two
            // operands and silently drops the subtraction.
            t->type = NS_TOKEN_ADD_OP;
            t->val = ns_str_range(s + f, 1);
            to = i + 1;
        }
        break;
    }
    case '*': {
        if (s[i + 1] == '=') {
            t->type = NS_TOKEN_ASSIGN_OP;
            t->val = ns_str_range(s + f, 2);
            to = i + 2;
        } else {
            t->type = NS_TOKEN_MUL_OP;
            t->val = ns_str_range(s + f, 1);
            to = i + 1;
        }
    } break;
    case '/': {
        if (s[i + 1] == '=') {
            t->type = NS_TOKEN_ASSIGN_OP;
            t->val = ns_str_range(s + f, 2);
            to = i + 2;
        } else if (s[i + 1] == '/') {
            i += 2;
            while (s[i] != '\n' && strncmp(s + i, "\r\n", 2) != 0 && i < src.len) {
                i++;
            }
            t->type = NS_TOKEN_COMMENT;
            t->val = ns_str_range(s + f, i - f);
            to = i;
        } else {
            t->type = NS_TOKEN_MUL_OP;
            t->val = ns_str_range(s + f, 1);
            to = i + 1;
        }
    } break;
    case '%': {
        if (s[i + 1] == '=') {
            t->type = NS_TOKEN_ASSIGN_OP;
            t->val = ns_str_range(s + f, 2);
            to = i + 2;
        } else {
            t->type = NS_TOKEN_MUL_OP;
            t->val = ns_str_range(s + f, 1);
            to = i + 1;
        }
    } break;
    case '>': {
        if (s[i + 1] == '=') {
            t->type = NS_TOKEN_REL_OP;
            t->val = ns_str_range(s + f, 2);
            to = i + 2;
        } else if (s[i + 1] == '>') {
            if (s[i + 2] == '=') {
                t->type = NS_TOKEN_ASSIGN_OP;
                t->val = ns_str_range(s + f, 3);
                to = i + 3;
            } else {
                t->type = NS_TOKEN_SHIFT_OP;
                t->val = ns_str_range(s + f, 2);
                to = i + 2;
            }
        } else {
            t->type = NS_TOKEN_REL_OP;
            t->val = ns_str_range(s + f, 1);
            to = i + 1;
        }
    } break;
    case '<': {
        if (s[i + 1] == '=') {
            t->type = NS_TOKEN_REL_OP;
            t->val = ns_str_range(s + f, 2);
            to = i + 2;
        } else if (s[i + 1] == '<') {
            if (s[i + 2] == '=') {
                t->type = NS_TOKEN_ASSIGN_OP;
                t->val = ns_str_range(s + f, 3);
                to = i + 3;
            } else {
                t->type = NS_TOKEN_SHIFT_OP;
                t->val = ns_str_range(s + f, 2);
                to = i + 2;
            }
        } else {
            t->type = NS_TOKEN_REL_OP;
            t->val = ns_str_range(s + f, 1);
            to = i + 1;
        }
    } break;
    case '~': {
        t->type = NS_TOKEN_BIT_INVERT_OP;
        t->val = ns_str_range(s + f, 1);
        to = i + 1;
    } break;
    case '?': {
        t->type = NS_TOKEN_QUESTION_MARK;
        t->val = ns_str_range(s + f, 1);
        to = i + 1;
    } break;
    case ':': {
        t->type = NS_TOKEN_COLON;
        t->val = ns_str_range(s + f, 1);
        to = i + 1;
    } break;
    case ',': {
        t->type = NS_TOKEN_COMMA;
        t->val = ns_str_range(s + f, 1);
        to = i + 1;
    } break;
    case ' ':
    case '\t':
    case '\v': {
        l = i;
        sep = ns_token_separator(s, i);
        if (sep == 0) {
            goto identifier;
        }
        t->type = NS_TOKEN_SPACE;
        t->val = ns_str_range(s + l, sep);
        to = i + sep;
    } break;
    case ';':
    case '\r':
    case '\n': {
        if (s[i] == '\r' && s[i + 1] == '\n') {
            i++;
        }
        t->type = NS_TOKEN_EOL;
        t->val = ns_str_range(s + f, 1);
        to = i + 1;
        // `;` ends a statement like a newline but stays on its source line.
        if (s[i] != ';') {
            t->line++;
            t->line_start = i;
        }
    } break;

    case '\0': {
        t->type = NS_TOKEN_EOF;
    } break;
    identifier:
    default: {
        // identifiers are utf8 by default: an ascii letter/underscore or any
        // valid non-ascii codepoint starts one, and both may follow. Invalid
        // utf8 (bad lead, truncated or malformed sequence) yields a one-byte
        // NS_TOKEN_INVALID instead of being silently absorbed.
        u8 c = (u8)s[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_') {
            i++;
        } else if (c >= 0x80) {
            u32 cp = 0;
            i32 n = ns_utf8_decode(src, i, &cp);
            if (n == 0) {
                t->type = NS_TOKEN_INVALID;
                t->val = ns_str_range(s + i, 1);
                to = i + 1;
                break;
            }
            if (cp == 0xfeff) { // utf8 BOM: treat as whitespace
                t->type = NS_TOKEN_SPACE;
                t->val = ns_str_range(s + i, n);
                to = i + n;
                break;
            }
            i += n;
        } else {
            t->type = NS_TOKEN_INVALID;
            t->val = ns_str_range(s + i, 1);
            to = i + 1;
            break;
        }

        for (;;) {
            c = (u8)s[i];
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_') {
                i++;
                continue;
            }
            if (c >= 0x80) {
                i32 n = ns_utf8_decode(src, i, ns_null);
                if (n == 0) break; // stop before invalid utf8, next call reports it
                i += n;
                continue;
            }
            break;
        }

        t->type = NS_TOKEN_IDENTIFIER;
        t->val = ns_str_range(s + f, i - f);
        to = i;
    } break;
    }
    return to;
}

void ns_token(ns_str source, ns_str filename) {
    ns_info("ns", "tokenizing %.*s\n", ns_max(0, filename.len), filename.data);
    i32 len = strlen(source.data);
    i32 i = 0;
    ns_token_t t = {0};
    t.line = 1;
    do {
        i = ns_next_token(&t, source, filename, i);
        ns_str type = ns_token_type_to_string(t.type);
        if (t.type == NS_TOKEN_SPACE) {
            continue;
        } else if (t.type == NS_TOKEN_EOF) {
            break;
        } else if (t.type == NS_TOKEN_EOL) {
            printf("[%s:%d:%-4d] %-20.*s\n", filename.data, t.line, i - t.line_start, type.len, type.data);
        } else {
            printf("[%s:%d:%-4d] %-20.*s %.*s\n", filename.data, t.line, i - t.line_start, type.len, type.data, ns_max(0, t.val.len), t.val.data);
        }
        t.type = NS_TOKEN_UNKNOWN;
    } while (i < len);
}
