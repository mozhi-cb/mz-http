/*
 * mz_http_util.c — argument validation, header merging and response
 * description for the mz_http binary module. No network I/O happens here.
 */
#include "mz_http.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mz_http_internal.h"

/* ------------------------------------------------------------------ */
/* URL validation                                                      */
/* ------------------------------------------------------------------ */

/* Copies a malloc'd lowercase copy of [s, s+n). Returns NULL on OOM. */
static char *lower_copy(const char *s, size_t n) {
    char *out = (char *)malloc(n + 1);
    if (!out)
        return NULL;
    for (size_t i = 0; i < n; i++)
        out[i] = mz_http_lower(s[i]);
    out[n] = '\0';
    return out;
}

/* Validates a ":port" tail (after the colon). Returns 0 when valid. */
static int check_port(const char *p, size_t n, char *err, size_t errcap) {
    unsigned long v = 0;
    if (n == 0) {
        mz_http_seterr(err, errcap, "URL port is empty");
        return -1;
    }
    if (n > 5) {
        mz_http_seterr(err, errcap, "URL port number is too large (max 65535)");
        return -1;
    }
    for (size_t i = 0; i < n; i++) {
        if (p[i] < '0' || p[i] > '9') {
            mz_http_seterr(err, errcap, "URL port must contain only digits");
            return -1;
        }
        v = v * 10u + (unsigned long)(p[i] - '0');
    }
    if (v < 1 || v > 65535) {
        mz_http_seterr(err, errcap, "URL port must be between 1 and 65535");
        return -1;
    }
    return 0;
}

static int host_char_ok(unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
           (c >= 'A' && c <= 'Z') || c == '-' || c == '.' || c == '_' ||
           c == '%';
}

int mz_http_url_valid(const char *url, char *err, size_t errcap) {
    const char *sep;
    size_t n;
    size_t authority_len;
    size_t host_end;
    char *scheme;

    if (!url) {
        mz_http_seterr(err, errcap, "URL is missing");
        return -1;
    }
    n = strlen(url);
    if (n == 0) {
        mz_http_seterr(err, errcap, "URL is empty");
        return -1;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)url[i];
        if (c < 33 || c > 126) {
            mz_http_seterr(err, errcap,
                           "URL contains a space, control or non-ASCII byte "
                           "at index %zu",
                           i);
            return -1;
        }
    }

    /* The query and fragment may contain anything printable; only the
     * scheme://authority part is structurally validated here. */
    sep = strstr(url, "://");
    if (!sep) {
        mz_http_seterr(err, errcap,
                       "URL must start with a scheme followed by '://' "
                       "(e.g. https://example.com)");
        return -1;
    }
    if (sep == url) {
        mz_http_seterr(err, errcap, "URL scheme is empty");
        return -1;
    }
    {
        size_t slen = (size_t)(sep - url);
        if (!((url[0] >= 'A' && url[0] <= 'Z') || (url[0] >= 'a' && url[0] <= 'z'))) {
            mz_http_seterr(err, errcap, "URL scheme must start with a letter");
            return -1;
        }
        for (size_t i = 1; i < slen; i++) {
            unsigned char c = (unsigned char)url[i];
            if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                  (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.')) {
                mz_http_seterr(err, errcap,
                               "URL scheme may only contain letters, digits, "
                               "'+', '-' and '.'");
                return -1;
            }
        }
        scheme = lower_copy(url, slen);
        if (!scheme) {
            mz_http_seterr(err, errcap, "out of memory");
            return -1;
        }
        if (!mz_http_eq_ci(scheme, "http") && !mz_http_eq_ci(scheme, "https")) {
            mz_http_seterr(err, errcap,
                           "URL scheme must be http or https, got '%s'", scheme);
            free(scheme);
            return -1;
        }
        free(scheme);
    }

    /* Authority runs to the first '/', '?' or '#'. */
    {
        const char *auth = sep + 3;
        authority_len = strcspn(auth, "/?#");
        if (authority_len == 0) {
            mz_http_seterr(err, errcap, "URL host is empty");
            return -1;
        }
        /* userinfo is everything before the LAST '@' */
        {
            size_t at = (size_t)-1;
            for (size_t i = 0; i < authority_len; i++) {
                if (auth[i] == '@')
                    at = i;
            }
            if (at != (size_t)-1) {
                auth += at + 1;
                authority_len -= at + 1;
                if (authority_len == 0) {
                    mz_http_seterr(err, errcap, "URL host is empty");
                    return -1;
                }
            }
        }

        if (auth[0] == '[') {
            /* bracketed IPv6 literal */
            const char *close = memchr(auth, ']', authority_len);
            size_t inner;
            if (!close) {
                mz_http_seterr(err, errcap,
                               "bracketed IPv6 host is missing its closing ']'");
                return -1;
            }
            inner = (size_t)(close - auth) - 1;
            if (inner == 0) {
                mz_http_seterr(err, errcap, "bracketed IPv6 host is empty");
                return -1;
            }
            for (size_t i = 1; i <= inner; i++) {
                unsigned char c = (unsigned char)auth[i];
                if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') ||
                      (c >= 'a' && c <= 'f') || c == ':' || c == '.' ||
                      c == '%' || c == '-')) {
                    mz_http_seterr(err, errcap,
                                   "IPv6 host contains invalid characters");
                    return -1;
                }
            }
            host_end = (size_t)(close - auth) + 1;
            if (host_end < authority_len) {
                if (auth[host_end] != ':') {
                    mz_http_seterr(err, errcap,
                                   "only ':port' may follow a bracketed IPv6 "
                                   "host");
                    return -1;
                }
                if (check_port(auth + host_end + 1, authority_len - host_end - 1,
                               err, errcap) != 0)
                    return -1;
            }
            return 0;
        }

        /* host[:port] */
        host_end = 0;
        while (host_end < authority_len && auth[host_end] != ':')
            host_end++;
        if (host_end == 0) {
            mz_http_seterr(err, errcap, "URL host is empty");
            return -1;
        }
        if (host_end < authority_len) {
            size_t plen = authority_len - host_end - 1;
            for (size_t i = host_end + 1; i < authority_len; i++) {
                if (auth[i] == ':') {
                    mz_http_seterr(err, errcap,
                                   "URL host contains multiple ':' (use "
                                   "[brackets] for IPv6)");
                    return -1;
                }
            }
            if (check_port(auth + host_end + 1, plen, err, errcap) != 0)
                return -1;
        }
        for (size_t i = 0; i < host_end; i++) {
            if (!host_char_ok((unsigned char)auth[i])) {
                mz_http_seterr(err, errcap, "URL host contains invalid characters");
                return -1;
            }
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Method validation                                                   */
/* ------------------------------------------------------------------ */

int mz_http_method_upper(const char *method, char *out, size_t cap, char *err,
                         size_t errcap) {
    size_t n;
    if (!method) {
        mz_http_seterr(err, errcap, "'method' is missing");
        return -1;
    }
    n = strlen(method);
    if (n == 0) {
        mz_http_seterr(err, errcap, "'method' must not be empty");
        return -1;
    }
    if (n >= cap) {
        mz_http_seterr(err, errcap, "'method' is too long (max %d characters)",
                       MZ_HTTP_MAX_METHOD);
        return -1;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)method[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))) {
            mz_http_seterr(err, errcap,
                           "'method' must contain only ASCII letters "
                           "(e.g. GET, POST, DELETE)");
            return -1;
        }
        out[i] = (char)((c >= 'a' && c <= 'z') ? (c - 'a' + 'A') : c);
    }
    out[n] = '\0';
    return 0;
}

/* ------------------------------------------------------------------ */
/* Header merging                                                      */
/* ------------------------------------------------------------------ */

void mz_http_headers_free(mz_http_header_out *headers, size_t count) {
    if (!headers)
        return;
    for (size_t i = 0; i < count; i++) {
        free(headers[i].key);
        free(headers[i].value);
    }
    free(headers);
}

static int header_name_ok(const char *key) {
    if (!key[0])
        return 0;
    for (const unsigned char *p = (const unsigned char *)key; *p; p++) {
        if (*p < 33 || *p > 126 || *p == ':')
            return 0;
    }
    return 1;
}

static int header_value_ok(const char *value) {
    for (const unsigned char *p = (const unsigned char *)value; *p; p++) {
        if (*p == '\r' || *p == '\n' || *p == '\0' || *p < 32)
            return 0;
    }
    return 1;
}

static int grow_headers(mz_http_header_out **arr, size_t *cap, size_t need,
                        char *err, size_t errcap) {
    mz_http_header_out *grown;
    size_t want = *cap ? *cap * 2 : 8;
    if (need <= *cap)
        return 0;
    while (want < need)
        want *= 2;
    if (want > MZ_HTTP_MAX_HEADERS)
        want = MZ_HTTP_MAX_HEADERS;
    grown = (mz_http_header_out *)realloc(*arr, want * sizeof(*grown));
    if (!grown) {
        mz_http_seterr(err, errcap, "out of memory");
        return -1;
    }
    *arr = grown;
    *cap = want;
    return 0;
}

int mz_http_merge_headers(const mz_http_header *base, size_t base_count,
                          const mz_http_header *extra, size_t extra_count,
                          mz_http_header_out **out, size_t *out_count, char *err,
                          size_t errcap) {
    mz_http_header_out *merged = NULL;
    size_t count = 0;
    size_t cap = 0;
    size_t total = base_count + extra_count;

    if (out)
        *out = NULL;
    if (out_count)
        *out_count = 0;
    if (total > MZ_HTTP_MAX_HEADERS) {
        mz_http_seterr(err, errcap, "too many headers (max %d)",
                       MZ_HTTP_MAX_HEADERS);
        return -1;
    }

    for (size_t pass = 0; pass < 2; pass++) {
        const mz_http_header *src = pass == 0 ? base : extra;
        size_t src_count = pass == 0 ? base_count : extra_count;
        const char *where = pass == 0 ? "base" : "extra";
        for (size_t i = 0; i < src_count; i++) {
            const char *key = src[i].key;
            const char *value = src[i].value;
            size_t found = (size_t)-1;
            if (!key) {
                mz_http_seterr(err, errcap, "header names must not be NULL");
                goto fail;
            }
            if (!header_name_ok(key)) {
                mz_http_seterr(err, errcap,
                               "header name '%s' in %s must be printable "
                               "ASCII without ':' or control characters",
                               key, where);
                goto fail;
            }
            if (!value) {
                mz_http_seterr(err, errcap,
                               "header '%s' in %s must have a string value",
                               key, where);
                goto fail;
            }
            if (!header_value_ok(value)) {
                mz_http_seterr(err, errcap,
                               "header '%s' in %s contains a control "
                               "character (CR/LF injection is rejected)",
                               key, where);
                goto fail;
            }
            for (size_t j = 0; j < count; j++) {
                if (mz_http_eq_ci(merged[j].key, key)) {
                    found = j;
                    break;
                }
            }
            if (found != (size_t)-1) {
                char *copy = strdup(value);
                if (!copy) {
                    mz_http_seterr(err, errcap, "out of memory");
                    goto fail;
                }
                free(merged[found].value);
                merged[found].value = copy;
                continue;
            }
            if (grow_headers(&merged, &cap, count + 1, err, errcap) != 0)
                goto fail;
            merged[count].key = lower_copy(key, strlen(key));
            merged[count].value = strdup(value);
            if (!merged[count].key || !merged[count].value) {
                free(merged[count].key);
                free(merged[count].value);
                mz_http_seterr(err, errcap, "out of memory");
                goto fail;
            }
            count++;
        }
    }

    if (out)
        *out = merged;
    if (out_count)
        *out_count = count;
    return 0;

fail:
    mz_http_headers_free(merged, count);
    return -1;
}

/* ------------------------------------------------------------------ */
/* Response description                                                */
/* ------------------------------------------------------------------ */

int mz_http_describe(int has_status, long status, int has_headers,
                     size_t headers, int has_body, size_t body_len, char *out,
                     size_t cap, char *err, size_t errcap) {
    const char *label;
    char hdesc[32];
    char bdesc[64];

    if (!has_status) {
        mz_http_seterr(err, errcap, "response 'status' is missing");
        return -1;
    }
    if (status < 100 || status > 599) {
        mz_http_seterr(err, errcap, "status %ld is not a valid HTTP status code (100-599)",
                       status);
        return -1;
    }
    if (status < 200)
        label = "informational";
    else if (status < 300)
        label = "success";
    else if (status < 400)
        label = "redirect";
    else if (status < 500)
        label = "client error";
    else
        label = "server error";

    if (has_headers)
        snprintf(hdesc, sizeof hdesc, "%zu", headers);
    else
        snprintf(hdesc, sizeof hdesc, "none");
    if (has_body)
        snprintf(bdesc, sizeof bdesc, "%zu chars", body_len);
    else
        snprintf(bdesc, sizeof bdesc, "none");

    if (!out || cap == 0) {
        mz_http_seterr(err, errcap, "no output buffer");
        return -1;
    }
    snprintf(out, cap, "HTTP %d %s; headers: %s; body: %s", (int)status, label,
             hdesc, bdesc);
    return 0;
}
