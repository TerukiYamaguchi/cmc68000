/*
 * singlestep_json.c — SingleStepTests 用の最小 JSON プルパーサ（Issue #1）
 */
#include "singlestep_json.h"

#include <stdio.h>
#include <string.h>

/* ssj_skip_value の入れ子の上限。データの深さは 4 程度なので十分大きい。 */
#define SSJ_MAX_DEPTH 32

void ssj_init(ssj_parser_t *ps, const char *text, size_t len) {
    ps->begin = text;
    ps->p = text;
    ps->end = text + len;
    ps->failed = false;
    ps->error[0] = '\0';
}

bool ssj_fail(ssj_parser_t *ps, const char *what) {
    if (!ps->failed) {
        ps->failed = true;
        snprintf(ps->error, sizeof(ps->error), "%s (offset %ld)", what,
                 (long)(ps->p - ps->begin));
    }
    return false;
}

static void skip_ws(ssj_parser_t *ps) {
    while (ps->p < ps->end &&
           (*ps->p == ' ' || *ps->p == '\t' || *ps->p == '\n' || *ps->p == '\r'))
        ps->p++;
}

bool ssj_accept(ssj_parser_t *ps, char c) {
    if (ps->failed)
        return false;
    skip_ws(ps);
    if (ps->p < ps->end && *ps->p == c) {
        ps->p++;
        return true;
    }
    return false;
}

bool ssj_expect(ssj_parser_t *ps, char c) {
    if (ps->failed)
        return false;
    if (ssj_accept(ps, c))
        return true;
    char msg[32];
    snprintf(msg, sizeof(msg), "expected '%c'", c);
    return ssj_fail(ps, msg);
}

bool ssj_string(ssj_parser_t *ps, char *buf, size_t cap) {
    if (!ssj_expect(ps, '"'))
        return false;
    size_t n = 0;
    while (ps->p < ps->end && *ps->p != '"') {
        if (*ps->p == '\\')
            return ssj_fail(ps, "escape sequence is not supported");
        if (n + 1 >= cap)
            return ssj_fail(ps, "string too long");
        buf[n++] = *ps->p++;
    }
    if (ps->p >= ps->end)
        return ssj_fail(ps, "unterminated string");
    ps->p++; /* 閉じ引用符 */
    buf[n] = '\0';
    return true;
}

bool ssj_u32(ssj_parser_t *ps, uint32_t *out) {
    if (ps->failed)
        return false;
    skip_ws(ps);
    if (ps->p >= ps->end || *ps->p < '0' || *ps->p > '9')
        return ssj_fail(ps, "expected unsigned integer");
    uint64_t v = 0;
    while (ps->p < ps->end && *ps->p >= '0' && *ps->p <= '9') {
        v = v * 10u + (uint64_t)(*ps->p - '0');
        if (v > UINT32_MAX)
            return ssj_fail(ps, "integer out of 32-bit range");
        ps->p++;
    }
    if (ps->p < ps->end && (*ps->p == '.' || *ps->p == 'e' || *ps->p == 'E'))
        return ssj_fail(ps, "non-integer number is not supported");
    *out = (uint32_t)v;
    return true;
}

bool ssj_next_element(ssj_parser_t *ps, char close, bool *first) {
    if (ps->failed)
        return false;
    if (ssj_accept(ps, close))
        return false;
    if (!*first && !ssj_expect(ps, ','))
        return false;
    *first = false;
    return true;
}

static bool skip_value_depth(ssj_parser_t *ps, int depth) {
    if (depth > SSJ_MAX_DEPTH)
        return ssj_fail(ps, "nesting too deep");
    skip_ws(ps);
    if (ps->p >= ps->end)
        return ssj_fail(ps, "unexpected end of input");
    char tmp[256];
    bool first = true;
    switch (*ps->p) {
    case '"':
        return ssj_string(ps, tmp, sizeof(tmp));
    case '[':
        ps->p++;
        while (ssj_next_element(ps, ']', &first))
            if (!skip_value_depth(ps, depth + 1))
                return false;
        return !ps->failed;
    case '{':
        ps->p++;
        while (ssj_next_element(ps, '}', &first)) {
            if (!ssj_string(ps, tmp, sizeof(tmp)) || !ssj_expect(ps, ':') ||
                !skip_value_depth(ps, depth + 1))
                return false;
        }
        return !ps->failed;
    default: {
        uint32_t v;
        return ssj_u32(ps, &v);
    }
    }
}

bool ssj_skip_value(ssj_parser_t *ps) {
    if (ps->failed)
        return false;
    return skip_value_depth(ps, 0);
}

bool ssj_finish(ssj_parser_t *ps) {
    if (ps->failed)
        return false;
    skip_ws(ps);
    if (ps->p != ps->end)
        return ssj_fail(ps, "trailing data after JSON value");
    return true;
}
