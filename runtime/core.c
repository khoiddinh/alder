// The Alder runtime: the small C library every compiled Alder program links against.
//
// Until the standard library is written in Alder (§19), this holds the helpers generated code
// calls directly: printing scalars and string literals, and panics.
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---- printing ----

void alder_print_i64(int64_t v) { printf("%lld", (long long)v); }

void alder_print_u64(uint64_t v) { printf("%llu", (unsigned long long)v); }

void alder_print_bool(int8_t v) { fputs(v ? "true" : "false", stdout); }

void alder_print_str(const char* s, int64_t len) { fwrite(s, 1, (size_t)len, stdout); }

void alder_print_end(void) { putchar('\n'); }

/// Format a float the way Python's repr does: the shortest digits that read back as the same
/// value, written positionally when the exponent is in [-4, 16) and in scientific notation
/// otherwise; whole numbers keep a ".0".
static void format_float(double v, int single, char* out, size_t size) {
    if (isnan(v)) {
        snprintf(out, size, "nan");
        return;
    }
    if (isinf(v)) {
        snprintf(out, size, v < 0 ? "-inf" : "inf");
        return;
    }
    if (v == 0) {
        snprintf(out, size, signbit(v) ? "-0.0" : "0.0");
        return;
    }
    char buf[40];
    int maxDigits = single ? 9 : 17;
    for (int p = 1; p <= maxDigits; ++p) {
        snprintf(buf, sizeof buf, "%.*e", p - 1, v);
        double back = strtod(buf, NULL);
        if (single ? (float)back == (float)v : back == v) break;
    }
    // buf is "-d.ddde+XX": split it into sign, digits and exponent.
    const char* s = buf;
    int negative = *s == '-';
    if (negative) ++s;
    char digits[40];
    int n = 0;
    for (; *s && *s != 'e'; ++s)
        if (*s != '.') digits[n++] = *s;
    while (n > 1 && digits[n - 1] == '0') --n; // trailing zeros
    digits[n] = '\0';
    int exp = atoi(s + 1);

    char* o = out;
    char* end = out + size - 1;
#define PUT(c)                   \
    do {                         \
        if (o < end) *o++ = (c); \
    } while (0)
    if (negative) PUT('-');
    if (exp >= -4 && exp < 16) {
        if (exp >= 0) {
            for (int i = 0; i <= exp; ++i) PUT(i < n ? digits[i] : '0');
            PUT('.');
            if (n > exp + 1)
                for (int i = exp + 1; i < n; ++i) PUT(digits[i]);
            else
                PUT('0');
        } else {
            PUT('0');
            PUT('.');
            for (int i = 0; i < -exp - 1; ++i) PUT('0');
            for (int i = 0; i < n; ++i) PUT(digits[i]);
        }
    } else {
        PUT(digits[0]);
        if (n > 1) {
            PUT('.');
            for (int i = 1; i < n; ++i) PUT(digits[i]);
        }
        char e[8];
        snprintf(e, sizeof e, "e%c%02d", exp < 0 ? '-' : '+', exp < 0 ? -exp : exp);
        for (char* c = e; *c; ++c) PUT(*c);
    }
#undef PUT
    *o = '\0';
}

void alder_print_f64(double v) {
    char buf[64];
    format_float(v, 0, buf, sizeof buf);
    fputs(buf, stdout);
}

void alder_print_f32(float v) {
    char buf[64];
    format_float(v, 1, buf, sizeof buf);
    fputs(buf, stdout);
}

// ---- panics ----

/// Stop the program: a bug, not an error that can be handled. Exit code 101.
_Noreturn void alder_panic(const char* msg, int64_t len, const char* fn, const char* file, int32_t line) {
    fflush(stdout);
    fprintf(stderr, "panic: %.*s\n  at %s (%s:%d)\n", (int)len, msg, fn, file, line);
    exit(101);
}

// ---- arithmetic helpers ----

int64_t alder_pow_i64(int64_t base, int64_t exp, const char* fn, const char* file, int32_t line) {
    if (exp < 0) {
        static const char msg[] = "pow on integers needs a non-negative exponent";
        alder_panic(msg, sizeof msg - 1, fn, file, line);
    }
    uint64_t result = 1, b = (uint64_t)base; // wraps on overflow, like the other operators (§17)
    for (uint64_t e = (uint64_t)exp; e; e >>= 1) {
        if (e & 1) result *= b;
        b *= b;
    }
    return (int64_t)result;
}
