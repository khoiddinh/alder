// Errors (§12): parsing numbers from strings, and reporting an error that escapes `main`.
// Raising and catching are generated code: a raising function returns its error object
// alongside its value (see IRGenErrors.cpp).
#include "alder_rt.h"
#include "internal.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/// The message for a string that isn't a number, as Python words it.
static AlderString* invalid(const char* what, const AlderString* s) {
    AlderBuf buf;
    alder_buf_init(&buf);
    alder_buf_lit(&buf, "invalid literal for ", (int64_t)strlen("invalid literal for "));
    alder_buf_lit(&buf, what, (int64_t)strlen(what));
    alder_buf_lit(&buf, ": ", 2);
    alder_buf_str_repr(&buf, s);
    return alder_buf_to_string(&buf);
}

static int is_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; }

/// Python's int(s) for base 10: surrounding whitespace, a sign, digits, single underscores
/// between digits. The value must fit the target type (`bits`, signed or not).
AlderString* alder_parse_int(const AlderString* s, int32_t bits, int32_t is_signed, int64_t* out) {
    const char* p = s->data;
    const char* end = s->data + s->len;
    while (p < end && is_space(*p)) ++p;
    while (end > p && is_space(end[-1])) --end;
    int negative = 0;
    if (p < end && (*p == '+' || *p == '-')) negative = *p++ == '-';
    if (p == end || *p < '0' || *p > '9') return invalid(is_signed ? "int()" : "uint()", s);
    uint64_t magnitude = 0;
    int overflow = 0;
    for (; p < end; ++p) {
        if (*p == '_' && p + 1 < end && p[1] >= '0' && p[1] <= '9' && p[-1] != '_') continue;
        if (*p < '0' || *p > '9') return invalid(is_signed ? "int()" : "uint()", s);
        uint64_t digit = (uint64_t)(*p - '0');
        if (magnitude > (UINT64_MAX - digit) / 10) overflow = 1;
        magnitude = magnitude * 10 + digit;
    }
    // The range of the target type.
    uint64_t max_positive = is_signed ? (bits == 64 ? (uint64_t)INT64_MAX : ((uint64_t)1 << (bits - 1)) - 1)
                                      : (bits == 64 ? UINT64_MAX : ((uint64_t)1 << bits) - 1);
    uint64_t max_negative = is_signed ? max_positive + 1 : 0;
    if (overflow || (!negative && magnitude > max_positive) || (negative && magnitude > max_negative && magnitude)) {
        AlderBuf buf;
        alder_buf_init(&buf);
        const char* msg = "value out of range for ";
        alder_buf_lit(&buf, msg, (int64_t)strlen(msg));
        char type[16];
        int n = bits == 64 ? snprintf(type, sizeof type, "%s", is_signed ? "int" : "uint")
                           : snprintf(type, sizeof type, "%s{%d}", is_signed ? "int" : "uint", (int)bits);
        alder_buf_lit(&buf, type, n);
        alder_buf_lit(&buf, ": ", 2);
        alder_buf_str_repr(&buf, s);
        return alder_buf_to_string(&buf);
    }
    *out = negative ? (int64_t)(0 - magnitude) : (int64_t)magnitude;
    return NULL;
}

/// Python's float(s): surrounding whitespace, decimal or exponent notation, `inf` and `nan`.
AlderString* alder_parse_float(const AlderString* s, double* out) {
    const char* p = s->data;
    const char* end = s->data + s->len;
    while (p < end && is_space(*p)) ++p;
    while (end > p && is_space(end[-1])) --end;
    size_t len = (size_t)(end - p);
    char small[64];
    char* text = len < sizeof small ? small : rt_malloc(len + 1);
    // Underscores between digits are allowed, as in Python; strtod doesn't take them.
    size_t n = 0;
    for (size_t i = 0; i < len; ++i) {
        if (p[i] == '_' && i > 0 && i + 1 < len && p[i - 1] >= '0' && p[i - 1] <= '9' && p[i + 1] >= '0' &&
            p[i + 1] <= '9')
            continue;
        text[n++] = p[i];
    }
    text[n] = '\0';
    char* stop = NULL;
    // Hexadecimal floats ("0x1p3") aren't Python syntax for float(); strtod would take them.
    int hex = n > 1 && (strchr(text, 'x') || strchr(text, 'X'));
    errno = 0;
    double value = n && !hex ? strtod(text, &stop) : 0;
    int ok = n && !hex && stop == text + n;
    if (text != small) free(text);
    if (!ok) return invalid("float()", s);
    *out = value; // overflow gives ±inf, as in Python
    return NULL;
}

void alder_report_error(AlderObject* err) {
    if (!err) return;
    fflush(stdout);
    AlderBuf buf;
    alder_buf_init(&buf);
    alder_buf_object(&buf, err); // the error's `__str__`: its message, unless overridden
    AlderString* text = alder_buf_to_string(&buf);
    if (text->len)
        fprintf(stderr, "error: %s: %.*s\n", err->type->name, (int)text->len, text->data);
    else
        fprintf(stderr, "error: %s\n", err->type->name);
    rt_release(&text->header);
    rt_release(err);
}
