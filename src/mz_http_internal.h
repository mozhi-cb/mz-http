/*
 * mz_http_internal.h — private helpers shared by the core translation units.
 * Not installed and not part of the module ABI.
 */
#ifndef MZ_HTTP_INTERNAL_H
#define MZ_HTTP_INTERNAL_H

#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* strdup is POSIX, not C11: declare it once here instead of requiring a
 * feature-test macro in every translation unit. */
#if !defined(_POSIX_C_SOURCE) || _POSIX_C_SOURCE < 200809L
char *strdup(const char *s);
#endif

/* Formats a cause into a fixed error buffer. Never fails, never overflows:
 * a truncated message is still NUL-terminated. */
static inline void mz_http_seterr(char *err, size_t cap, const char *fmt, ...) {
    if (!err || cap == 0)
        return;
    {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(err, cap, fmt, ap);
        va_end(ap);
    }
}

/* ASCII-only lowercase: bytes >= 0x80 are left untouched so UTF-8 survives. */
static inline char mz_http_lower(char c) {
    if (c >= 'A' && c <= 'Z')
        return (char)(c - 'A' + 'a');
    return c;
}

static inline int mz_http_eq_ci(const char *a, const char *b) {
    while (*a && *b) {
        if (mz_http_lower(*a) != mz_http_lower(*b))
            return 0;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

/* Counts UTF-8 code points (invalid bytes count as one) so "chars" in
 * describe_response matches Mozhi's character-oriented string length. */
static inline size_t mz_http_utf8_chars(const char *s) {
    size_t n = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        if ((*p & 0xC0u) != 0x80u)
            n++;
        p++;
    }
    return n;
}

#endif /* MZ_HTTP_INTERNAL_H */
