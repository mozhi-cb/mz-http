/*
 * mz_http_json.c — strict JSON (RFC 8259) parser and serializer for the
 * mz_http binary module.
 *
 * The parser validates the ENTIRE document before the caller ever sees a
 * value, so `json.parse` in Mozhi can never abort on a malformed body: the
 * module reports {ok:false, error} instead. Numbers are classified here:
 * integral values in the int64 range become MZ_VALUE_INT (matching the
 * stdlib), everything else is a double.
 *
 * Limits: 200 nesting levels, no NaN/Infinity, NUL bytes rejected,
 * MZ_HTTP_MAX_BODY input cap, MZ_HTTP_MAX_REQUEST serialized cap.
 */
#include "mz_http.h"

#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "mz_http_internal.h"

#define JSON_MAX_DEPTH 200

typedef struct {
    const char *p;
    const char *end;
    const char *start;
    char *err;
    size_t errcap;
    int failed;
} parser;

/* printf-style error with a 1-based byte position; only the first failure
 * is recorded. */
static void perr(parser *ps, const char *fmt, ...) {
    char detail[192];
    va_list ap;
    if (ps->failed)
        return;
    ps->failed = 1;
    if (!ps->err || ps->errcap == 0)
        return;
    va_start(ap, fmt);
    vsnprintf(detail, sizeof detail, fmt, ap);
    va_end(ap);
    snprintf(ps->err, ps->errcap, "at byte %zu: %s",
             (size_t)(ps->p - ps->start), detail);
}

static void skip_ws(parser *ps) {
    while (ps->p < ps->end) {
        char c = *ps->p;
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
            ps->p++;
        else
            break;
    }
}

static int hex_digit(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

/* Parses 4 hex digits at ps->p (which must point at the first digit). */
static int parse_u4(parser *ps, unsigned *out) {
    unsigned v = 0;
    if (ps->end - ps->p < 4) {
        perr(ps, "truncated \\u escape (4 hex digits required)");
        return -1;
    }
    for (int i = 0; i < 4; i++) {
        int d = hex_digit(ps->p[i]);
        if (d < 0) {
            perr(ps, "invalid hex digit in \\u escape");
            return -1;
        }
        v = (v << 4) | (unsigned)d;
    }
    ps->p += 4;
    *out = v;
    return 0;
}

static int append_utf8(char *buf, size_t *len, uint32_t cp) {
    if (cp <= 0x7F) {
        buf[(*len)++] = (char)cp;
    } else if (cp <= 0x7FF) {
        buf[(*len)++] = (char)(0xC0 | (cp >> 6));
        buf[(*len)++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp <= 0xFFFF) {
        buf[(*len)++] = (char)(0xE0 | (cp >> 12));
        buf[(*len)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        buf[(*len)++] = (char)(0x80 | (cp & 0x3F));
    } else {
        buf[(*len)++] = (char)(0xF0 | (cp >> 18));
        buf[(*len)++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        buf[(*len)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        buf[(*len)++] = (char)(0x80 | (cp & 0x3F));
    }
    return 0;
}

/* Scans one string token starting at the opening quote, decoding escapes
 * into buf (which must hold at least the raw token length bytes; escape
 * expansion never exceeds raw length). Returns the decoded length, or -1.
 * buf may be NULL for the validation-only first pass. */
static long scan_string(parser *ps, char *buf) {
    size_t len = 0;
    ps->p++; /* opening quote */
    while (ps->p < ps->end) {
        unsigned char c = (unsigned char)*ps->p;
        if (c == '"') {
            ps->p++;
            if (buf)
                buf[len] = '\0';
            return (long)len;
        }
        if (c == '\\') {
            ps->p++;
            if (ps->p >= ps->end) {
                perr(ps, "unterminated escape sequence");
                return -1;
            }
            switch (*ps->p) {
                case '"': case '\\': case '/':
                    if (buf) buf[len] = *ps->p;
                    len++;
                    ps->p++;
                    break;
                case 'b':
                    if (buf) buf[len] = '\b';
                    len++;
                    ps->p++;
                    break;
                case 'f':
                    if (buf) buf[len] = '\f';
                    len++;
                    ps->p++;
                    break;
                case 'n':
                    if (buf) buf[len] = '\n';
                    len++;
                    ps->p++;
                    break;
                case 'r':
                    if (buf) buf[len] = '\r';
                    len++;
                    ps->p++;
                    break;
                case 't':
                    if (buf) buf[len] = '\t';
                    len++;
                    ps->p++;
                    break;
                case 'u': {
                    unsigned hi, lo;
                    uint32_t cp;
                    char enc[4];
                    size_t enc_len = 0;
                    ps->p++;
                    if (parse_u4(ps, &hi) != 0)
                        return -1;
                    if (hi >= 0xD800 && hi <= 0xDBFF) {
                        if (ps->end - ps->p < 2 || ps->p[0] != '\\' || ps->p[1] != 'u') {
                            perr(ps, "high surrogate \\u%04X is not followed by a "
                                     "low surrogate", hi);
                            return -1;
                        }
                        ps->p += 2;
                        if (parse_u4(ps, &lo) != 0)
                            return -1;
                        if (lo < 0xDC00 || lo > 0xDFFF) {
                            perr(ps, "invalid low surrogate \\u%04X", lo);
                            return -1;
                        }
                        cp = 0x10000u + ((hi - 0xD800u) << 10) + (lo - 0xDC00u);
                    } else if (hi >= 0xDC00 && hi <= 0xDFFF) {
                        perr(ps, "unexpected low surrogate \\u%04X", hi);
                        return -1;
                    } else {
                        cp = hi;
                    }
                    append_utf8(enc, &enc_len, cp);
                    if (buf) {
                        memcpy(buf + len, enc, enc_len);
                        len += enc_len;
                    } else {
                        len += enc_len;
                    }
                    break;
                }
                default:
                    perr(ps, "invalid escape '\\%c'", *ps->p);
                    return -1;
            }
            continue;
        }
        if (c < 0x20) {
            perr(ps, "unescaped control character U+%04X in string", c);
            return -1;
        }
        if (buf)
            buf[len] = (char)c;
        len++;
        ps->p++;
    }
    perr(ps, "unterminated string");
    return -1;
}

static mz_value *parse_value(parser *ps, int depth);
static mz_value *p_literal(parser *ps, const char *word, size_t len, int kind);

static mz_value *parse_string_value(parser *ps) {
    const char *save = ps->p;
    long len = scan_string(ps, NULL);
    char *buf;
    mz_value *out;
    if (len < 0)
        return NULL;
    buf = (char *)malloc((size_t)len + 1);
    if (!buf) {
        perr(ps, "out of memory");
        return NULL;
    }
    ps->p = save;
    if (scan_string(ps, buf) < 0) {
        free(buf);
        return NULL;
    }
    out = mz_value_string_len_new(buf, (size_t)len);
    free(buf);
    if (!out)
        perr(ps, "out of memory");
    return out;
}

static mz_value *parse_number(parser *ps) {
    const char *start = ps->p;
    int is_float = 0;
    mz_value *out;

    if (ps->p < ps->end && *ps->p == '-')
        ps->p++;
    if (ps->p >= ps->end) {
        perr(ps, "invalid number: missing digits");
        return NULL;
    }
    if (*ps->p == '0') {
        ps->p++;
        if (ps->p < ps->end && *ps->p >= '0' && *ps->p <= '9') {
            perr(ps, "invalid number: leading zeros are not allowed");
            return NULL;
        }
    } else if (*ps->p >= '1' && *ps->p <= '9') {
        while (ps->p < ps->end && *ps->p >= '0' && *ps->p <= '9')
            ps->p++;
    } else {
        perr(ps, "invalid number: expected a digit");
        return NULL;
    }
    if (ps->p < ps->end && *ps->p == '.') {
        is_float = 1;
        ps->p++;
        if (ps->p >= ps->end || *ps->p < '0' || *ps->p > '9') {
            perr(ps, "invalid number: expected a digit after '.'");
            return NULL;
        }
        while (ps->p < ps->end && *ps->p >= '0' && *ps->p <= '9')
            ps->p++;
    }
    if (ps->p < ps->end && (*ps->p == 'e' || *ps->p == 'E')) {
        is_float = 1;
        ps->p++;
        if (ps->p < ps->end && (*ps->p == '+' || *ps->p == '-'))
            ps->p++;
        if (ps->p >= ps->end || *ps->p < '0' || *ps->p > '9') {
            perr(ps, "invalid number: expected an exponent digit");
            return NULL;
        }
        while (ps->p < ps->end && *ps->p >= '0' && *ps->p <= '9')
            ps->p++;
    }

    if (!is_float) {
        /* integral literal: exact int64 path, else fall through to double */
        const char *q = start;
        unsigned long long acc = 0;
        int overflow = 0;
        int neg = 0;
        if (*q == '-') {
            neg = 1;
            q++;
        }
        while (q < ps->p) {
            unsigned d = (unsigned)(*q - '0');
            if (acc > (~0ULL - d) / 10ULL) {
                overflow = 1;
                break;
            }
            acc = acc * 10ULL + d;
            q++;
        }
        if (!overflow) {
            if (!neg && acc <= (unsigned long long)INT64_MAX) {
                out = mz_value_int_new((long long)acc);
                if (!out)
                    perr(ps, "out of memory");
                return out;
            }
            if (neg && acc <= (unsigned long long)INT64_MAX + 1ULL) {
                out = (acc == (unsigned long long)INT64_MAX + 1ULL)
                          ? mz_value_int_new(INT64_MIN)
                          : mz_value_int_new(-(long long)acc);
                if (!out)
                    perr(ps, "out of memory");
                return out;
            }
            /* int64 overflow: fall through, the double path rejects inf */
        }
    }
    {
        char tmp[64];
        size_t n = (size_t)(ps->p - start);
        char *heap = NULL;
        char *text = tmp;
        double d;
        if (n >= sizeof tmp) {
            heap = (char *)malloc(n + 1);
            if (!heap) {
                perr(ps, "out of memory");
                return NULL;
            }
            text = heap;
        }
        memcpy(text, start, n);
        text[n] = '\0';
        errno = 0;
        d = strtod(text, NULL);
        free(heap);
        if (!isfinite(d)) {
            perr(ps, "number is out of the representable range");
            return NULL;
        }
        out = mz_value_float_new(d);
        if (!out)
            perr(ps, "out of memory");
        return out;
    }
}

static mz_value *parse_array(parser *ps, int depth) {
    mz_value *arr;
    ps->p++; /* '[' */
    arr = mz_value_array_new(0);
    if (!arr) {
        perr(ps, "out of memory");
        return NULL;
    }
    skip_ws(ps);
    if (ps->p < ps->end && *ps->p == ']') {
        ps->p++;
        return arr;
    }
    for (;;) {
        mz_value *item;
        skip_ws(ps);
        item = parse_value(ps, depth + 1);
        if (!item) {
            mz_value_free(arr);
            return NULL;
        }
        if (!mz_value_array_push(arr, item)) {
            perr(ps, "out of memory");
            mz_value_free(arr);
            return NULL;
        }
        skip_ws(ps);
        if (ps->p >= ps->end) {
            perr(ps, "unterminated array (expected ',' or ']')");
            mz_value_free(arr);
            return NULL;
        }
        if (*ps->p == ',') {
            ps->p++;
            continue;
        }
        if (*ps->p == ']') {
            ps->p++;
            return arr;
        }
        perr(ps, "unexpected character '%c' in array (expected ',' or ']')",
             *ps->p);
        mz_value_free(arr);
        return NULL;
    }
}

static mz_value *parse_object(parser *ps, int depth) {
    mz_value *obj;
    ps->p++; /* '{' */
    obj = mz_value_map_new(0);
    if (!obj) {
        perr(ps, "out of memory");
        return NULL;
    }
    skip_ws(ps);
    if (ps->p < ps->end && *ps->p == '}') {
        ps->p++;
        return obj;
    }
    for (;;) {
        mz_value *key;
        mz_value *value;
        char *key_text;
        skip_ws(ps);
        if (ps->p >= ps->end || *ps->p != '"') {
            perr(ps, "expected a string key in object");
            mz_value_free(obj);
            return NULL;
        }
        key = parse_string_value(ps);
        if (!key) {
            mz_value_free(obj);
            return NULL;
        }
        key_text = strdup(key->as.s.ptr ? key->as.s.ptr : "");
        mz_value_free(key);
        if (!key_text) {
            perr(ps, "out of memory");
            mz_value_free(obj);
            return NULL;
        }
        skip_ws(ps);
        if (ps->p >= ps->end || *ps->p != ':') {
            perr(ps, "expected ':' after object key");
            free(key_text);
            mz_value_free(obj);
            return NULL;
        }
        ps->p++;
        skip_ws(ps);
        value = parse_value(ps, depth + 1);
        if (!value) {
            free(key_text);
            mz_value_free(obj);
            return NULL;
        }
        if (!mz_value_map_set(obj, key_text, value)) {
            perr(ps, "out of memory");
            free(key_text);
            mz_value_free(value);
            mz_value_free(obj);
            return NULL;
        }
        free(key_text);
        skip_ws(ps);
        if (ps->p >= ps->end) {
            perr(ps, "unterminated object (expected ',' or '}')");
            mz_value_free(obj);
            return NULL;
        }
        if (*ps->p == ',') {
            ps->p++;
            continue;
        }
        if (*ps->p == '}') {
            ps->p++;
            return obj;
        }
        perr(ps, "unexpected character '%c' in object (expected ',' or '}')",
             *ps->p);
        mz_value_free(obj);
        return NULL;
    }
}

static mz_value *p_literal(parser *ps, const char *word, size_t len,
                           int kind) {
    if ((size_t)(ps->end - ps->p) < len || memcmp(ps->p, word, len) != 0) {
        perr(ps, "invalid literal");
        return NULL;
    }
    ps->p += len;
    if (kind < 0)
        return mz_value_null_new();
    return mz_value_bool_new(kind == 1);
}

static mz_value *parse_value(parser *ps, int depth) {
    if (depth >= JSON_MAX_DEPTH) {
        perr(ps, "nesting is too deep (max %d levels)", JSON_MAX_DEPTH);
        return NULL;
    }
    skip_ws(ps);
    if (ps->p >= ps->end) {
        perr(ps, "unexpected end of input, expected a JSON value");
        return NULL;
    }
    switch (*ps->p) {
        case '{':
            return parse_object(ps, depth);
        case '[':
            return parse_array(ps, depth);
        case '"':
            return parse_string_value(ps);
        case 't':
            return p_literal(ps, "true", 4, 1);
        case 'f':
            return p_literal(ps, "false", 5, 0);
        case 'n':
            return p_literal(ps, "null", 4, -1);
        default:
            if (*ps->p == '-' || (*ps->p >= '0' && *ps->p <= '9'))
                return parse_number(ps);
            perr(ps, "unexpected character '%c'", *ps->p);
            return NULL;
    }
}

int mz_http_json_parse(const char *text, size_t len, mz_value **out, char *err,
                       size_t errcap) {
    parser ps;
    mz_value *value;

    if (out)
        *out = NULL;
    if (!text) {
        mz_http_seterr(err, errcap, "empty response body");
        return -1;
    }
    if (len == 0) {
        mz_http_seterr(err, errcap, "empty response body");
        return -1;
    }
    if (len > MZ_HTTP_MAX_BODY) {
        mz_http_seterr(err, errcap, "response body exceeds the %u MiB limit",
                       (unsigned)(MZ_HTTP_MAX_BODY / (1024u * 1024u)));
        return -1;
    }
    if (memchr(text, '\0', len)) {
        mz_http_seterr(err, errcap, "JSON body contains a NUL byte");
        return -1;
    }

    ps.p = text;
    ps.end = text + len;
    ps.start = text;
    ps.err = err;
    ps.errcap = errcap;
    ps.failed = 0;

    value = parse_value(&ps, 0);
    if (!value) {
        if (!ps.failed)
            mz_http_seterr(err, errcap, "invalid JSON");
        return -1;
    }
    skip_ws(&ps);
    if (ps.p != ps.end) {
        perr(&ps, "trailing characters after the JSON document");
        mz_value_free(value);
        return -1;
    }
    if (out)
        *out = value;
    else
        mz_value_free(value);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Serializer                                                          */
/* ------------------------------------------------------------------ */

typedef struct {
    char *data;
    size_t len;
    size_t cap;
    int failed;
} sbuf;

static int sb_reserve(sbuf *b, size_t extra) {
    if (b->failed)
        return -1;
    if (b->len + extra + 1 > b->cap) {
        size_t want = b->cap ? b->cap : 256;
        char *grown;
        while (want < b->len + extra + 1)
            want *= 2;
        if (want > MZ_HTTP_MAX_REQUEST + 64u * 1024u)
            want = b->len + extra + 1;
        grown = (char *)realloc(b->data, want);
        if (!grown) {
            b->failed = 1;
            return -1;
        }
        b->data = grown;
        b->cap = want;
    }
    return 0;
}

static int sb_put(sbuf *b, const char *s, size_t n) {
    if (sb_reserve(b, n) != 0)
        return -1;
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
    return 0;
}

static int sb_puts(sbuf *b, const char *s) { return sb_put(b, s, strlen(s)); }

static int sb_putc(sbuf *b, char c) { return sb_put(b, &c, 1); }

static int serialize_value(sbuf *b, const mz_value *v, int depth) {
    if (depth >= JSON_MAX_DEPTH) {
        b->failed = 1;
        return -1;
    }
    if (!v) {
        b->failed = 1;
        return -1;
    }
    switch (v->type) {
        case MZ_VALUE_NULL:
            return sb_puts(b, "null");
        case MZ_VALUE_BOOL:
            return sb_puts(b, v->as.b ? "true" : "false");
        case MZ_VALUE_INT: {
            char tmp[32];
            snprintf(tmp, sizeof tmp, "%lld", v->as.i);
            return sb_puts(b, tmp);
        }
        case MZ_VALUE_FLOAT: {
            char tmp[40];
            double d = v->as.f;
            if (!isfinite(d)) {
                b->failed = 1;
                return -1;
            }
            if (d == 0.0)
                return sb_puts(b, "0");
            snprintf(tmp, sizeof tmp, "%.17g", d);
            /* make sure the value round-trips as a float literal */
            if (!strchr(tmp, '.') && !strchr(tmp, 'e') && !strchr(tmp, 'E'))
                strncat(tmp, ".0", sizeof tmp - strlen(tmp) - 1);
            return sb_puts(b, tmp);
        }
        case MZ_VALUE_STRING: {
            const unsigned char *p = (const unsigned char *)v->as.s.ptr;
            if (sb_putc(b, '"') != 0)
                return -1;
            while (p && *p) {
                unsigned char c = *p++;
                switch (c) {
                    case '"':
                        if (sb_puts(b, "\\\"") != 0) return -1;
                        break;
                    case '\\':
                        if (sb_puts(b, "\\\\") != 0) return -1;
                        break;
                    case '\b':
                        if (sb_puts(b, "\\b") != 0) return -1;
                        break;
                    case '\f':
                        if (sb_puts(b, "\\f") != 0) return -1;
                        break;
                    case '\n':
                        if (sb_puts(b, "\\n") != 0) return -1;
                        break;
                    case '\r':
                        if (sb_puts(b, "\\r") != 0) return -1;
                        break;
                    case '\t':
                        if (sb_puts(b, "\\t") != 0) return -1;
                        break;
                    default:
                        if (c < 0x20) {
                            char esc[7];
                            snprintf(esc, sizeof esc, "\\u%04X", c);
                            if (sb_puts(b, esc) != 0) return -1;
                        } else if (sb_putc(b, (char)c) != 0) {
                            return -1;
                        }
                }
            }
            return sb_putc(b, '"');
        }
        case MZ_VALUE_ARRAY:
            if (sb_putc(b, '[') != 0)
                return -1;
            for (size_t i = 0; i < v->as.a.count; i++) {
                if (i && sb_putc(b, ',') != 0)
                    return -1;
                if (serialize_value(b, v->as.a.items[i], depth + 1) != 0)
                    return -1;
            }
            return sb_putc(b, ']');
        case MZ_VALUE_MAP:
            if (sb_putc(b, '{') != 0)
                return -1;
            for (size_t i = 0; i < v->as.m.count; i++) {
                mz_value key;
                memset(&key, 0, sizeof key);
                key.type = MZ_VALUE_STRING;
                key.as.s.ptr = v->as.m.keys[i];
                key.as.s.len = v->as.m.keys[i] ? strlen(v->as.m.keys[i]) : 0;
                if (i && sb_putc(b, ',') != 0)
                    return -1;
                if (serialize_value(b, &key, depth + 1) != 0)
                    return -1;
                if (sb_putc(b, ':') != 0)
                    return -1;
                if (serialize_value(b, v->as.m.values[i], depth + 1) != 0)
                    return -1;
            }
            return sb_putc(b, '}');
        default:
            b->failed = 1;
            return -1;
    }
}

int mz_http_json_serialize(const mz_value *value, char **out, size_t *len,
                           char *err, size_t errcap) {
    sbuf b;
    memset(&b, 0, sizeof b);
    if (out)
        *out = NULL;
    if (len)
        *len = 0;
    if (!value) {
        mz_http_seterr(err, errcap, "value is missing");
        return -1;
    }
    if (serialize_value(&b, value, 0) != 0) {
        free(b.data);
        mz_http_seterr(err, errcap,
                       "value cannot be serialized as JSON (unsupported type, "
                       "a NaN/Infinity number or nesting deeper than %d levels)",
                       JSON_MAX_DEPTH);
        return -1;
    }
    if (b.len > MZ_HTTP_MAX_REQUEST) {
        free(b.data);
        mz_http_seterr(err, errcap, "request body exceeds the %u MiB limit",
                       (unsigned)(MZ_HTTP_MAX_REQUEST / (1024u * 1024u)));
        return -1;
    }
    if (out)
        *out = b.data;
    else
        free(b.data);
    if (len)
        *len = b.len;
    return 0;
}
