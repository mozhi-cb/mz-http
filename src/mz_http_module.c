#define _POSIX_C_SOURCE 200809L
/*
 * mz_http_module.c — MZX ABI v1 adapter for the mz_http binary module.
 *
 * The module keeps the pure-Mozhi package's API and result shapes exactly:
 *
 *   import mz_http
 *
 *   let req = mz_http.build_request({url: "https://api.example.com/v1"})
 *   let resp = mz_http.get_json("https://api.example.com/v1")
 *   echo(resp.ok, resp.status, resp.value, resp.error)
 *
 * Every fallible export returns the same maps the source package returned:
 * {ok:true, ...} on success and {ok:false, error:"<fn>: <message>"} on any
 * failure, plus `status` when a response carried one. Nothing aborts and
 * nothing throws: an invalid argument, an invalid URL, a transport failure,
 * a non-2xx status or a malformed JSON body all become result maps.
 *
 * Two additions over the source package, both additive:
 *   - request(spec[, headers]) executes a build_request() map (custom
 *     methods, bodies, headers and timeouts; the built-in http module only
 *     offers get/post).
 *   - json_query(text) and json_stringify(value) expose the same strict,
 *     validate-before-parse JSON engine the helpers use.
 *
 * Failures inside argument handling return an MZ_VALUE_ERROR only for an
 * out-of-memory condition; everything a caller can fix is a result map.
 * The module prints nothing, keeps no state between calls, and never
 * retains argument pointers after an export returns (MZX ABI v1 ownership).
 *
 * Abi: MZX_ABI_VERSION (1). The transport is dlopen'd libcurl; no ABI v2
 * host callbacks are involved, so a v2 runtime binds it through the v1
 * fallback exactly as documented.
 */
#include "mz_http.h"
#include "mzx_abi.h"

#include "mz_http_internal.h"
#include "mz_future.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MZM_VERSION "2.1.0"
#define MZM_ERROR_CAP 512

/* ------------------------------------------------------------------ */
/* value-tree helpers                                                  */
/* ------------------------------------------------------------------ */

/* Fetches argument i, or NULL when absent. */
static const mz_value *arg_at(const mz_value *args, size_t i) {
    if (!args || args->type != MZ_VALUE_ARRAY || i >= args->as.a.count)
        return NULL;
    return args->as.a.items[i];
}

/* Map lookup by key; missing keys and non-maps yield NULL. */
static const mz_value *map_get(const mz_value *map, const char *key) {
    if (!map || map->type != MZ_VALUE_MAP)
        return NULL;
    for (size_t i = 0; i < map->as.m.count; i++) {
        if (map->as.m.keys[i] && strcmp(map->as.m.keys[i], key) == 0)
            return map->as.m.values[i];
    }
    return NULL;
}

/* Inserts into a result map; OOM degrades to an MZ_VALUE_ERROR return. */
#define PUT(map, key, value)                                                  \
    do {                                                                      \
        mz_value *_v = (value);                                               \
        if (!_v || !mz_value_map_set((map), (key), _v)) {                     \
            mz_value_free(_v);                                                \
            mz_value_free(result);                                            \
            return mz_value_error_new("mz_http: out of memory");              \
        }                                                                     \
    } while (0)

static mz_value *ok_map(size_t reserved) {
    mz_value *result = mz_value_map_new(reserved ? reserved : 4);
    if (!result)
        return mz_value_error_new("mz_http: out of memory");
    mz_value *flag = mz_value_bool_new(1);
    if (!flag || !mz_value_map_set(result, "ok", flag)) {
        mz_value_free(flag);
        mz_value_free(result);
        return mz_value_error_new("mz_http: out of memory");
    }
    return result;
}

/* {ok:false, error:"<who>: <cause>"}[, status] — the source package's shape.
 * A cause that already names the export is not double-prefixed. */
static mz_value *fail_map_kind(const char *who, const char *cause, const char *kind) {
    char msg[MZM_ERROR_CAP];
    const char *text = cause ? cause : "unexpected failure";
    size_t n = strlen(who);
    mz_value *result;

    if (strncmp(text, who, n) == 0 && text[n] == ':')
        snprintf(msg, sizeof msg, "%s", text);
    else
        snprintf(msg, sizeof msg, "%s: %s", who, text);

    result = mz_value_map_new(kind ? 4 : 3);
    if (!result)
        return mz_value_error_new("mz_http: out of memory");
    PUT(result, "ok", mz_value_bool_new(0));
    PUT(result, "error", mz_value_string_new(msg));
    if (kind)
        PUT(result, "kind", mz_value_string_new(kind));
    return result;
}

/* Failure with an HTTP status attached (the response arrived, but it was not
 * what the caller asked for). Keeping the status is what lets a caller tell
 * an HTTP 404 apart from a DNS failure. */
static mz_value *fail_map(const char *who, const char *cause, int has_status,
                          long status) {
    mz_value *result = fail_map_kind(who, cause, NULL);
    if (!result || result->type == MZ_VALUE_ERROR)
        return result;
    if (has_status) {
        PUT(result, "status", mz_value_int_new((long long)status));
        PUT(result, "kind", mz_value_string_new("http"));
    }
    return result;
}

/* ------------------------------------------------------------------ */
/* request spec                                                        */
/* ------------------------------------------------------------------ */

/* A validated request, fully owned by the module (argument strings are
 * copied, never referenced after this function returns). */
typedef struct {
    char *url;                              /* malloc'd */
    char method[MZ_HTTP_MAX_METHOD + 1];
    const char *keys[MZ_HTTP_MAX_HEADERS];  /* lowercased keys  */
    const char *values[MZ_HTTP_MAX_HEADERS];
    size_t header_count;
    char *body;                             /* malloc'd, may be NULL */
    size_t body_len;
    long timeout_ms;
    int has_timeout;
    /* v2 options */
    char *user_agent;                       /* malloc'd, may be NULL */
    char *username;                         /* malloc'd, may be NULL */
    char *password;                         /* malloc'd, may be NULL */
    char *ca_info;                          /* malloc'd, may be NULL */
    long connect_timeout_ms;
    long max_redirects;
    int has_connect_timeout;
    int has_max_redirects;
    int follow_redirects;                   /* 1 unless follow_redirects=false */
    int verify_tls;                         /* 1 unless verify_tls=false      */
    int want_headers;
    int raw;                                /* return {body, headers, ...}    */
    char *download_path;                    /* *_async download destination   */
    mz_http_version http_version;           /* from "http_version"            */
    long retries;                           /* extra attempts; 0 = none       */
    long retry_delay_ms;                    /* base backoff; 0 = engine default */
    int has_retries, has_retry_delay;
} request_spec;

static void spec_free(request_spec *spec) {
    for (size_t i = 0; i < spec->header_count; i++) {
        free((void *)spec->keys[i]);
        free((void *)spec->values[i]);
    }
    free(spec->url);
    free(spec->body);
    free(spec->user_agent);
    free(spec->username);
    free(spec->password);
    free(spec->ca_info);
    free(spec->download_path);
    memset(spec, 0, sizeof *spec);
}

typedef struct {
    const char *who;   /* export name used in causes */
    char *err;         /* caller-provided cause buffer */
    size_t errcap;
} spec_ctx;

static int spec_fail(spec_ctx *ctx, const char *fmt, ...) {
    va_list ap;
    if (!ctx->err || ctx->errcap == 0)
        return -1;
    va_start(ap, fmt);
    vsnprintf(ctx->err, ctx->errcap, fmt, ap);
    va_end(ap);
    return -1;
}

/* Replaces the spec's header list with a lowercased copy of `extra` merged
 * over the current list. Keys are new strdup copies; values are new
 * strdup copies. */
static int spec_merge_headers(request_spec *spec, const mz_value *extra,
                              spec_ctx *ctx) {
    mz_http_header_out *merged = NULL;
    size_t merged_count = 0;
    mz_http_header pairs[MZ_HTTP_MAX_HEADERS] = {{0}};
    char *pair_keys[MZ_HTTP_MAX_HEADERS] = {0};
    char *pair_values[MZ_HTTP_MAX_HEADERS] = {0};
    size_t pair_count = 0;
    int rc = -1;

    if (!extra || extra->type == MZ_VALUE_NULL)
        return 0;
    if (extra->type != MZ_VALUE_MAP)
        return spec_fail(ctx, "'headers' must be a map");
    if (extra->as.m.count > MZ_HTTP_MAX_HEADERS)
        return spec_fail(ctx, "too many headers (max %d)", MZ_HTTP_MAX_HEADERS);

    for (size_t i = 0; i < extra->as.m.count; i++) {
        const char *key = extra->as.m.keys[i];
        const mz_value *value = extra->as.m.values[i];
        if (!key || !key[0]) {
            spec_fail(ctx, "header names must not be empty");
            goto out;
        }
        if (!value || value->type != MZ_VALUE_STRING) {
            spec_fail(ctx, "header '%s' must have a string value, got %s", key,
                      value ? "a non-string" : "nothing");
            goto out;
        }
        pair_keys[pair_count] = strdup(key);
        pair_values[pair_count] = strdup(value->as.s.ptr);
        if (!pair_keys[pair_count] || !pair_values[pair_count]) {
            free(pair_keys[pair_count]);
            free(pair_values[pair_count]);
            spec_fail(ctx, "out of memory");
            goto out;
        }
        pairs[pair_count].key = pair_keys[pair_count];
        pairs[pair_count].value = pair_values[pair_count];
        pair_count++;
    }
    if (mz_http_merge_headers(NULL, 0, pairs, pair_count, &merged, &merged_count,
                              ctx->err, ctx->errcap) != 0)
        goto out;

    for (size_t i = 0; i < spec->header_count; i++) {
        free((void *)spec->keys[i]);
        free((void *)spec->values[i]);
    }
    spec->header_count = 0;
    /* The merged entries are adopted wholesale, not one-by-one: a key that
     * collides with an earlier one keeps the earlier merged position, so
     * merged_count can be smaller than pair_count and a positional copy
     * would both miss entries and double free. The pair copies are released
     * below; the merged copies (already lowercased) become the spec's. */
    for (size_t i = 0; i < merged_count; i++) {
        spec->keys[i] = merged[i].key;
        spec->values[i] = merged[i].value;
    }
    spec->header_count = merged_count;
    rc = 0;
out:
    for (size_t i = 0; i < pair_count; i++) {
        free(pair_keys[i]);
        free(pair_values[i]);
    }
    /* merged entries not adopted must be released */
    if (rc != 0 && merged)
        mz_http_headers_free(merged, merged_count);
    else if (merged)
        free(merged);
    return rc;
}

/* Case-insensitive lookup of one header in the spec. */
static const char *spec_header(const request_spec *spec, const char *name) {
    size_t n = strlen(name);
    for (size_t i = 0; i < spec->header_count; i++) {
        const char *a = spec->keys[i];
        const char *b = name;
        size_t j = 0;
        while (j < n && a[j] && ((a[j] | 0x20) == (b[j] | 0x20)))
            j++;
        if (j == n && a[j] == '\0')
            return spec->values[i];
    }
    return NULL;
}

/* Validates one spec map into `spec`; the caller frees it with spec_free.
 * `simple_url` allows the flat-string form used by get_json/post_json
 * ({"url": "..."}) to be passed as a bare string. */
static int spec_from_args(const mz_value *args, spec_ctx *ctx, request_spec *spec,
                          int extra_headers_arg) {
    const mz_value *spec_map = arg_at(args, 0);
    const mz_value *value;

    memset(spec, 0, sizeof *spec);
    /* Documented defaults: redirects followed, TLS verified. A spec may opt
     * out explicitly, but never by omission. */
    spec->follow_redirects = 1;
    spec->verify_tls = 1;
    if (!spec_map) {
        spec_fail(ctx, "expected a request spec map");
        return -1;
    }
    if (spec_map->type == MZ_VALUE_STRING) {
        /* shorthand: get_json(url) / post_json(url, data) style string */
        spec->url = strdup(spec_map->as.s.ptr);
        if (!spec->url) {
            spec_fail(ctx, "out of memory");
            return -1;
        }
        if (mz_http_url_valid(spec->url, ctx->err, ctx->errcap) != 0) {
            char cause[MZM_ERROR_CAP];
            snprintf(cause, sizeof cause, "%s", ctx->err);
            spec_fail(ctx, "invalid url: %s", cause);
            return -1;
        }
        snprintf(spec->method, sizeof spec->method, "GET");
        return 0;
    }
    if (spec_map->type != MZ_VALUE_MAP) {
        spec_fail(ctx, "expected a request spec map, got a %s",
                  spec_map->type == MZ_VALUE_ARRAY ? "array" : "value");
        return -1;
    }

    value = map_get(spec_map, "url");
    if (!value || value->type != MZ_VALUE_STRING) {
        spec_fail(ctx, "'url' must be a string");
        return -1;
    }
    spec->url = strdup(value->as.s.ptr);
    if (!spec->url) {
        spec_fail(ctx, "out of memory");
        return -1;
    }
    if (mz_http_url_valid(spec->url, ctx->err, ctx->errcap) != 0) {
        char cause[MZM_ERROR_CAP];
        snprintf(cause, sizeof cause, "%s", ctx->err);
        spec_fail(ctx, "invalid url: %s", cause);
        return -1;
    }

    value = map_get(spec_map, "method");
    if (!value || value->type == MZ_VALUE_NULL) {
        snprintf(spec->method, sizeof spec->method, "GET");
    } else if (value->type != MZ_VALUE_STRING) {
        spec_fail(ctx, "'method' must be a string");
        return -1;
    } else if (mz_http_method_upper(value->as.s.ptr, spec->method,
                                    sizeof spec->method, ctx->err,
                                    ctx->errcap) != 0) {
        return -1;
    }

    value = map_get(spec_map, "headers");
    if (value && spec_merge_headers(spec, value, ctx) != 0)
        return -1;

    value = map_get(spec_map, "body");
    if (value && value->type != MZ_VALUE_NULL) {
        if (value->type != MZ_VALUE_STRING) {
            spec_fail(ctx, "'body' must be a string or null");
            return -1;
        }
        spec->body = (char *)malloc(value->as.s.len + 1);
        if (!spec->body) {
            spec_fail(ctx, "out of memory");
            return -1;
        }
        memcpy(spec->body, value->as.s.ptr, value->as.s.len + 1);
        spec->body_len = value->as.s.len;
    }

    value = map_get(spec_map, "timeout");
    if (value && value->type != MZ_VALUE_NULL) {
        if (value->type != MZ_VALUE_INT || value->as.i < 1) {
            spec_fail(ctx, "'timeout' must be a positive int (milliseconds)");
            return -1;
        }
        spec->timeout_ms = value->as.i > 2147483647LL ? 2147483647L
                                                      : (long)value->as.i;
        spec->has_timeout = 1;
    }

    /* ---- string options copied into the spec ---- */
    {
        static const struct {
            const char *key;
            size_t off;
        } string_opts[] = {
            {"user_agent", offsetof(request_spec, user_agent)},
            {"username", offsetof(request_spec, username)},
            {"password", offsetof(request_spec, password)},
            {"ca_info", offsetof(request_spec, ca_info)},
        };
        for (size_t i = 0; i < sizeof string_opts / sizeof string_opts[0]; i++) {
            char **slot = (char **)((char *)spec + string_opts[i].off);
            value = map_get(spec_map, string_opts[i].key);
            if (!value || value->type == MZ_VALUE_NULL)
                continue;
            if (value->type != MZ_VALUE_STRING) {
                spec_fail(ctx, "'%s' must be a string", string_opts[i].key);
                return -1;
            }
            free(*slot);
            *slot = strdup(value->as.s.ptr);
            if (!*slot) {
                spec_fail(ctx, "out of memory");
                return -1;
            }
        }
    }

    /* ---- boolean options: absent keeps the default ---- */
    {
        static const struct {
            const char *key;
            size_t off;
        } bool_opts[] = {
            {"follow_redirects", offsetof(request_spec, follow_redirects)},
            {"verify_tls", offsetof(request_spec, verify_tls)},
            {"raw", offsetof(request_spec, raw)},
        };
        for (size_t i = 0; i < sizeof bool_opts / sizeof bool_opts[0]; i++) {
            int *slot = (int *)((char *)spec + bool_opts[i].off);
            value = map_get(spec_map, bool_opts[i].key);
            if (!value || value->type == MZ_VALUE_NULL)
                continue;
            if (value->type != MZ_VALUE_BOOL) {
                spec_fail(ctx, "'%s' must be true or false", bool_opts[i].key);
                return -1;
            }
            *slot = value->as.b ? 1 : 0;
        }
    }

    /* ---- positive-int options ---- */
    {
        static const struct {
            const char *key;
            size_t off;
            size_t has_off;
        } int_opts[] = {
            {"connect_timeout", offsetof(request_spec, connect_timeout_ms),
             offsetof(request_spec, has_connect_timeout)},
            {"max_redirects", offsetof(request_spec, max_redirects),
             offsetof(request_spec, has_max_redirects)},
            {"retries", offsetof(request_spec, retries),
             offsetof(request_spec, has_retries)},
            {"retry_delay_ms", offsetof(request_spec, retry_delay_ms),
             offsetof(request_spec, has_retry_delay)},
        };
        for (size_t i = 0; i < sizeof int_opts / sizeof int_opts[0]; i++) {
            long *slot = (long *)((char *)spec + int_opts[i].off);
            int *has = (int *)((char *)spec + int_opts[i].has_off);
            value = map_get(spec_map, int_opts[i].key);
            if (!value || value->type == MZ_VALUE_NULL)
                continue;
            if (value->type != MZ_VALUE_INT || value->as.i < 1) {
                spec_fail(ctx, "'%s' must be a positive int", int_opts[i].key);
                return -1;
            }
            *slot = value->as.i > 2147483647LL ? 2147483647L : (long)value->as.i;
            *has = 1;
        }
    }

    /* ---- HTTP version preference ---- */
    value = map_get(spec_map, "http_version");
    if (value && value->type != MZ_VALUE_NULL) {
        const char *v;
        if (value->type != MZ_VALUE_STRING) {
            spec_fail(ctx, "'http_version' must be a string");
            return -1;
        }
        v = value->as.s.ptr;
        if (strcmp(v, "auto") == 0)
            spec->http_version = MZ_HTTP_VERSION_AUTO;
        else if (strcmp(v, "1.1") == 0 || strcmp(v, "http1.1") == 0)
            spec->http_version = MZ_HTTP_VERSION_1_1;
        else if (strcmp(v, "2") == 0 || strcmp(v, "h2") == 0)
            spec->http_version = MZ_HTTP_VERSION_2_TLS;
        else if (strcmp(v, "2-prior-knowledge") == 0 || strcmp(v, "h2c") == 0)
            spec->http_version = MZ_HTTP_VERSION_2_PRIOR_KNOWLEDGE;
        else {
            spec_fail(ctx, "'http_version' must be one of auto, 1.1, 2, "
                           "2-prior-knowledge");
            return -1;
        }
    }

    /* ---- auth may also arrive as a {"username","password"} map ---- */
    value = map_get(spec_map, "auth");
    if (value && value->type != MZ_VALUE_NULL) {
        const mz_value *u;
        const mz_value *pw = NULL;
        if (value->type != MZ_VALUE_MAP) {
            spec_fail(ctx, "'auth' must be a map with username and password");
            return -1;
        }
        u = map_get(value, "username");
        pw = map_get(value, "password");
        if (!u || u->type != MZ_VALUE_STRING) {
            spec_fail(ctx, "'auth.username' must be a string");
            return -1;
        }
        if (pw && pw->type != MZ_VALUE_NULL && pw->type != MZ_VALUE_STRING) {
            spec_fail(ctx, "'auth.password' must be a string");
            return -1;
        }
        free(spec->username);
        free(spec->password);
        spec->username = strdup(u->as.s.ptr);
        spec->password = (pw && pw->type == MZ_VALUE_STRING)
                             ? strdup(pw->as.s.ptr)
                             : strdup("");
        if (!spec->username || !spec->password) {
            spec_fail(ctx, "out of memory");
            return -1;
        }
    }

    if (extra_headers_arg) {
        const mz_value *extra = arg_at(args, 1);
        if (spec_merge_headers(spec, extra, ctx) != 0)
            return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* transfer + JSON result shaping                                      */
/* ------------------------------------------------------------------ */

/* Sends the spec (adding the Content-Type header for a body request unless
 * the caller supplied one) and reports transport failures. A Content-Type
 * value of NULL uses "application/json" when a body is present. */
static mz_value *send_request(request_spec *spec, const char *who,
                              const char *default_content_type,
                              mz_http_result *res) {
    const char *ctype = spec_header(spec, "content-type");
    const char *ua = spec->user_agent ? spec->user_agent
                                      : spec_header(spec, "user-agent");
    mz_http_request req;
    mz_http_header hdrs[MZ_HTTP_MAX_HEADERS];
    size_t hcount = 0;

    if (!ctype)
        ctype = default_content_type;

    for (size_t i = 0; i < spec->header_count; i++) {
        hdrs[hcount].key = spec->keys[i];
        hdrs[hcount].value = spec->values[i];
        hcount++;
    }

    memset(&req, 0, sizeof req);
    req.method = spec->method;
    req.url = spec->url;
    req.body = spec->body;
    req.body_len = spec->body_len;
    req.content_type = ctype;
    req.headers = hcount ? hdrs : NULL;
    req.header_count = hcount;
    req.timeout_ms = spec->has_timeout ? spec->timeout_ms : 0;
    req.connect_timeout_ms = spec->has_connect_timeout ? spec->connect_timeout_ms : 0;
    req.user_agent = ua;
    req.ca_info = spec->ca_info;
    req.username = spec->username;
    req.password = spec->password;
    req.follow_redirects = spec->follow_redirects;
    req.max_redirects = spec->has_max_redirects ? spec->max_redirects : 0;
    req.verify_tls = spec->verify_tls;
    req.want_headers = 1;
    req.http_version = spec->http_version;

    if (mz_http_perform(&req, res) != 0) {
        char cause[MZM_ERROR_CAP];
        /* A transport failure is never reported as an HTTP status: the
         * kind says what actually failed (dns, connect, tls, timeout). */
        snprintf(cause, sizeof cause, "request failed: %s",
                 res->error[0] ? res->error : "unknown transport error");
        return fail_map_kind(who, cause, mz_http_kind_str(res->kind));
    }
    return NULL;
}

/* True when `map` already holds `key`. */
static int map_key_present(const mz_value *map, const char *key) {
    if (!map || map->type != MZ_VALUE_MAP)
        return 0;
    for (size_t i = 0; i < map->as.m.count; i++) {
        if (map->as.m.keys[i] && strcmp(map->as.m.keys[i], key) == 0)
            return 1;
    }
    return 0;
}

/* Copies one response header value by (lowercased) name; NULL when absent. */
static char *result_header(const mz_http_result *res, const char *name) {
    for (size_t i = 0; i < res->header_count; i++) {
        if (strcmp(res->headers[i].key, name) == 0)
            return res->headers[i].value;
    }
    return NULL;
}

/* {ok, status, headers, body, content_type, final_url}: the full response,
 * with the body as a string so binary-safe callers get the bytes verbatim. */
static mz_value *raw_result(const char *who, const mz_http_result *res) {
    mz_value *result = mz_value_map_new(6);
    mz_value *hdrs;
    char *ctype;

    if (!result)
        return mz_value_error_new("mz_http: out of memory");
    PUT(result, "ok", mz_value_bool_new(1));
    PUT(result, "status", mz_value_int_new(res->status));

    hdrs = mz_value_map_new(res->header_count);
    if (hdrs) {
        for (size_t i = 0; i < res->header_count; i++) {
            mz_value *v;
            /* A repeated header name (Set-Cookie) keeps its first value:
             * mz_value_map_set takes ownership of `v` whether it stores it
             * or rejects a duplicate, so a rejected value must NOT be
             * retried or freed again. */
            if (map_key_present(hdrs, res->headers[i].key))
                continue;
            v = mz_value_string_new(res->headers[i].value);
            if (v && mz_value_map_set(hdrs, res->headers[i].key, v) != 0)
                continue;
        }
        PUT(result, "headers", hdrs);
    }
    PUT(result, "body", mz_value_string_len_new(
                             res->body ? res->body : "", res->body_len));

    ctype = result_header(res, "content-type");
    PUT(result, "content_type",
        ctype ? mz_value_string_new(ctype) : mz_value_null_new());

    PUT(result, "final_url", mz_value_string_new(res->final_url ? res->final_url
                                                                : ""));
    (void)who;
    return result;
}

/* {ok:true, status, value}: parses a 2xx JSON body. An empty body yields
 * value null when `empty_is_null` (post_json), else an error (get_json). */
static mz_value *json_result(const char *who, const mz_http_result *res,
                             int empty_is_null) {
    mz_value *doc = NULL;
    mz_value *result;
    char err[MZ_HTTP_ERROR_CAP];

    if (res->body_len == 0 || !res->body) {
        if (!empty_is_null)
            return fail_map(who, "response body is empty", 1, res->status);
        result = ok_map(3);
        if (result->type == MZ_VALUE_ERROR)
            return result;
        PUT(result, "status", mz_value_int_new(res->status));
        PUT(result, "value", mz_value_null_new());
        return result;
    }
    if (mz_http_json_parse(res->body, res->body_len, &doc, err, sizeof err) !=
        0) {
        char cause[MZM_ERROR_CAP];
        snprintf(cause, sizeof cause, "response body is not valid JSON: %s",
                 err);
        return fail_map(who, cause, 1, res->status);
    }
    result = ok_map(3);
    if (result->type == MZ_VALUE_ERROR) {
        mz_value_free(doc);
        return result;
    }
    PUT(result, "status", mz_value_int_new(res->status));
    PUT(result, "value", doc);
    return result;
}

static mz_value *status_failure(const char *who, long status) {
    char cause[MZM_ERROR_CAP];
    snprintf(cause, sizeof cause,
             "HTTP %ld: request did not return a 2xx status", status);
    return fail_map(who, cause, 1, status);
}

static int status_is_2xx(long status) { return status >= 200 && status <= 299; }

/* ------------------------------------------------------------------ */
/* exports                                                             */
/* ------------------------------------------------------------------ */

static mz_value *ex_version(const mz_value *args, size_t argc) {
    (void)args;
    (void)argc;
    return mz_value_string_new("mz-http " MZM_VERSION
                               " (MZX binary module, ABI 1; libcurl transport)");
}

/* get_json(url) -> {ok:true, status, value} | {ok:false, error[, status]} */
static mz_value *ex_get_json(const mz_value *args, size_t argc) {
    request_spec spec;
    mz_http_result res;
    spec_ctx ctx = { "get_json", NULL, 0 };
    mz_value *failure;
    mz_value *result;
    char err[MZ_HTTP_ERROR_CAP];

    ctx.err = err;
    ctx.errcap = sizeof err;
    if (argc < 1)
        return fail_map("get_json", "url must be a string", 0, 0);
    memset(&res, 0, sizeof res);
    if (spec_from_args(args, &ctx, &spec, 0) != 0) {
        result = fail_map("get_json", ctx.err, 0, 0);
        spec_free(&spec);
        return result;
    }
    failure = send_request(&spec, "get_json", NULL, &res);
    spec_free(&spec);
    if (failure)
        return failure;
    if (!status_is_2xx(res.status)) {
        long status = res.status;
        mz_http_result_free(&res);
        return status_failure("get_json", status);
    }
    result = json_result("get_json", &res, 0);
    mz_http_result_free(&res);
    return result;
}

/* post_json(url_or_spec, data_map) -> {ok:true, status, value} | failure.
 * The data map is serialized with the module's strict JSON writer and sent
 * with Content-Type: application/json (an explicit header wins). */
static mz_value *ex_post_json(const mz_value *args, size_t argc) {
    request_spec spec;
    mz_http_result res;
    spec_ctx ctx = { "post_json", NULL, 0 };
    const mz_value *data = arg_at(args, 1);
    char *json = NULL;
    size_t json_len = 0;
    char err[MZ_HTTP_ERROR_CAP];
    mz_value *failure;
    mz_value *result;

    ctx.err = err;
    ctx.errcap = sizeof err;
    if (argc < 1)
        return fail_map("post_json", "url must be a string", 0, 0);
    if (argc < 2 || !data || data->type != MZ_VALUE_MAP)
        return fail_map("post_json", "data must be a map", 0, 0);
    memset(&res, 0, sizeof res);
    if (spec_from_args(args, &ctx, &spec, 0) != 0) {
        result = fail_map("post_json", ctx.err, 0, 0);
        spec_free(&spec);
        return result;
    }
    if (mz_http_json_serialize(data, &json, &json_len, err, sizeof err) != 0) {
        char cause[MZM_ERROR_CAP];
        snprintf(cause, sizeof cause, "data cannot be serialized: %s", err);
        result = fail_map("post_json", cause, 0, 0);
        spec_free(&spec);
        return result;
    }
    free(spec.body);
    spec.body = json;
    spec.body_len = json_len;
    if (!spec.method[0] || strcmp(spec.method, "GET") == 0)
        snprintf(spec.method, sizeof spec.method, "POST");

    failure = send_request(&spec, "post_json", "application/json", &res);
    spec_free(&spec);
    if (failure)
        return failure;
    if (!status_is_2xx(res.status)) {
        long status = res.status;
        mz_http_result_free(&res);
        return status_failure("post_json", status);
    }
    result = json_result("post_json", &res, 1);
    mz_http_result_free(&res);
    return result;
}

/* request(spec[, headers]) -> {ok:true, status, body, content_type} | failure.
 * Executes any validated request spec; the response body is returned as text
 * (JSON bodies are not parsed here). */
static mz_value *ex_request(const mz_value *args, size_t argc) {
    request_spec spec;
    mz_http_result res;
    spec_ctx ctx = { "request", NULL, 0 };
    char err[MZ_HTTP_ERROR_CAP];
    char *body;
    mz_value *failure;
    mz_value *result;

    ctx.err = err;
    ctx.errcap = sizeof err;
    if (argc < 1)
        return fail_map("request", "expected a request spec map", 0, 0);
    memset(&res, 0, sizeof res);
    if (spec_from_args(args, &ctx, &spec, 1) != 0) {
        result = fail_map("request", ctx.err, 0, 0);
        spec_free(&spec);
        return result;
    }
    failure = send_request(&spec, "request", spec.body ? "application/json" : NULL,
                           &res);
    spec_free(&spec);
    if (failure)
        return failure;
    body = res.body ? res.body : (char *)"";
    result = ok_map(4);
    if (result->type == MZ_VALUE_ERROR) {
        mz_http_result_free(&res);
        return result;
    }
    PUT(result, "status", mz_value_int_new(res.status));
    PUT(result, "body", mz_value_string_len_new(body, res.body_len));
    PUT(result, "content_type", mz_value_null_new());
    mz_http_result_free(&res);
    return result;
}

/* status_ok(status) -> boolean */
static mz_value *ex_status_ok(const mz_value *args, size_t argc) {
    const mz_value *v = arg_at(args, 0);
    (void)argc;
    return mz_value_bool_new(v && v->type == MZ_VALUE_INT && status_is_2xx((long)v->as.i));
}

/* is_redirect(status) -> boolean */
static mz_value *ex_is_redirect(const mz_value *args, size_t argc) {
    const mz_value *v = arg_at(args, 0);
    (void)argc;
    return mz_value_bool_new(v && v->type == MZ_VALUE_INT && v->as.i >= 300 &&
                             v->as.i <= 399);
}

/* is_client_error(status) -> boolean */
static mz_value *ex_is_client_error(const mz_value *args, size_t argc) {
    const mz_value *v = arg_at(args, 0);
    (void)argc;
    return mz_value_bool_new(v && v->type == MZ_VALUE_INT && v->as.i >= 400 &&
                             v->as.i <= 499);
}

/* is_server_error(status) -> boolean */
static mz_value *ex_is_server_error(const mz_value *args, size_t argc) {
    const mz_value *v = arg_at(args, 0);
    (void)argc;
    return mz_value_bool_new(v && v->type == MZ_VALUE_INT && v->as.i >= 500 &&
                             v->as.i <= 599);
}

/* merge_headers(base, extra) -> {ok:true, headers} | {ok:false, error} */
static mz_value *ex_merge_headers(const mz_value *args, size_t argc) {
    const mz_value *base = arg_at(args, 0);
    const mz_value *extra = arg_at(args, 1);
    mz_http_header_out *merged = NULL;
    size_t merged_count = 0;
    mz_http_header pairs[MZ_HTTP_MAX_HEADERS] = {{0}};
    char *keys[MZ_HTTP_MAX_HEADERS] = {0};
    char *values[MZ_HTTP_MAX_HEADERS] = {0};
    size_t count = 0;
    char err[MZ_HTTP_ERROR_CAP];
    mz_value *result;
    mz_value *headers;

    if (argc < 2)
        return fail_map("merge_headers", "expected (base, extra) maps", 0, 0);
    if (!base || base->type != MZ_VALUE_MAP)
        return fail_map("merge_headers", "base must be a map", 0, 0);
    if (!extra || extra->type != MZ_VALUE_MAP)
        return fail_map("merge_headers", "extra must be a map", 0, 0);
    if (base->as.m.count + extra->as.m.count > MZ_HTTP_MAX_HEADERS) {
        mz_http_seterr(err, sizeof err, "too many headers (max %d)",
                       MZ_HTTP_MAX_HEADERS);
        return fail_map("merge_headers", err, 0, 0);
    }
    for (size_t pass = 0; pass < 2; pass++) {
        const mz_value *src = pass == 0 ? base : extra;
        const char *where = pass == 0 ? "base" : "extra";
        for (size_t i = 0; i < src->as.m.count; i++) {
            const char *key = src->as.m.keys[i];
            const mz_value *value = src->as.m.values[i];
            if (!key || !key[0]) {
                mz_http_seterr(err, sizeof err, "header names must not be empty");
                goto fail;
            }
            if (!value || value->type != MZ_VALUE_STRING) {
                mz_http_seterr(err, sizeof err,
                               "header '%s' in %s must have a string value, "
                               "got %s",
                               key, where, value ? "a non-string" : "nothing");
                goto fail;
            }
            keys[count] = strdup(key);
            values[count] = strdup(value->as.s.ptr);
            if (!keys[count] || !values[count]) {
                free(keys[count]);
                free(values[count]);
                mz_http_seterr(err, sizeof err, "out of memory");
                goto fail;
            }
            pairs[count].key = keys[count];
            pairs[count].value = values[count];
            count++;
        }
    }
    if (mz_http_merge_headers(NULL, 0, pairs, count, &merged, &merged_count,
                              err, sizeof err) != 0)
        goto fail;

    result = ok_map(3);
    if (result->type == MZ_VALUE_ERROR)
        goto fail;
    headers = mz_value_map_new(merged_count);
    if (!headers) {
        mz_value_free(result);
        mz_http_seterr(err, sizeof err, "out of memory");
        goto fail;
    }
    if (!mz_value_map_set(result, "headers", headers)) {
        mz_value_free(headers);
        mz_value_free(result);
        mz_http_seterr(err, sizeof err, "out of memory");
        goto fail;
    }
    for (size_t i = 0; i < merged_count; i++) {
        if (!mz_value_map_set(headers, merged[i].key,
                              mz_value_string_new(merged[i].value))) {
            mz_value_free(result);
            mz_http_seterr(err, sizeof err, "out of memory");
            goto fail;
        }
    }
    mz_http_headers_free(merged, merged_count);
    for (size_t i = 0; i < count; i++) {
        free(keys[i]);
        free(values[i]);
    }
    return result;

fail:
    mz_http_headers_free(merged, merged_count);
    for (size_t i = 0; i < count; i++) {
        free(keys[i]);
        free(values[i]);
    }
    return fail_map("merge_headers", err, 0, 0);
}

/* build_request(spec) -> {ok:true, url, method, headers, body[, timeout]}
 * | {ok:false, error}. No network is touched; the URL and every field are
 * validated and header keys are lowercased exactly like the source package. */
static mz_value *ex_build_request(const mz_value *args, size_t argc) {
    request_spec spec;
    spec_ctx ctx = { "build_request", NULL, 0 };
    char err[MZ_HTTP_ERROR_CAP];
    mz_value *result;
    mz_value *headers;

    ctx.err = err;
    ctx.errcap = sizeof err;
    if (argc < 1)
        return fail_map("build_request", "expected a request spec map", 0, 0);
    if (spec_from_args(args, &ctx, &spec, 0) != 0) {
        result = fail_map("build_request", ctx.err, 0, 0);
        spec_free(&spec);
        return result;
    }
    if (!spec.method[0])
        snprintf(spec.method, sizeof spec.method, "GET");
    result = ok_map(6);
    if (result->type == MZ_VALUE_ERROR) {
        spec_free(&spec);
        return result;
    }
    PUT(result, "url", mz_value_string_new(spec.url));
    PUT(result, "method", mz_value_string_new(spec.method));
    headers = mz_value_map_new(spec.header_count);
    if (!headers) {
        mz_value_free(result);
        spec_free(&spec);
        return mz_value_error_new("mz_http: out of memory");
    }
    if (!mz_value_map_set(result, "headers", headers)) {
        mz_value_free(headers);
        mz_value_free(result);
        spec_free(&spec);
        return mz_value_error_new("mz_http: out of memory");
    }
    for (size_t i = 0; i < spec.header_count; i++) {
        if (!mz_value_map_set(headers, spec.keys[i],
                              mz_value_string_new(spec.values[i]))) {
            mz_value_free(result);
            spec_free(&spec);
            return mz_value_error_new("mz_http: out of memory");
        }
    }
    PUT(result, "body", mz_value_string_len_new(spec.body ? spec.body : "",
                                                spec.body_len));
    if (spec.has_timeout)
        PUT(result, "timeout", mz_value_int_new(spec.timeout_ms));
    spec_free(&spec);
    return result;
}

/* json_query(text) -> {ok:true, value} | {ok:false, error} */
static mz_value *ex_json_query(const mz_value *args, size_t argc) {
    const mz_value *text = arg_at(args, 0);
    mz_value *doc = NULL;
    mz_value *result;
    char err[MZ_HTTP_ERROR_CAP];

    (void)argc;
    if (!text || text->type != MZ_VALUE_STRING)
        return fail_map("json_query", "expected a JSON string", 0, 0);
    if (mz_http_json_parse(text->as.s.ptr, text->as.s.len, &doc, err,
                           sizeof err) != 0) {
        char cause[MZM_ERROR_CAP];
        snprintf(cause, sizeof cause, "%s", err);
        return fail_map("json_query", cause, 0, 0);
    }
    result = ok_map(2);
    if (result->type == MZ_VALUE_ERROR) {
        mz_value_free(doc);
        return result;
    }
    PUT(result, "value", doc);
    return result;
}

/* json_stringify(value) -> JSON string | {ok:false, error} */
static mz_value *ex_json_stringify(const mz_value *args, size_t argc) {
    const mz_value *value = arg_at(args, 0);
    char *json = NULL;
    size_t json_len = 0;
    char err[MZ_HTTP_ERROR_CAP];
    mz_value *out;

    (void)argc;
    if (!value)
        return fail_map("json_stringify", "value is missing", 0, 0);
    if (mz_http_json_serialize(value, &json, &json_len, err, sizeof err) != 0) {
        char cause[MZM_ERROR_CAP];
        snprintf(cause, sizeof cause, "%s", err);
        return fail_map("json_stringify", cause, 0, 0);
    }
    out = mz_value_string_len_new(json, json_len);
    free(json);
    if (!out)
        return mz_value_error_new("mz_http: out of memory");
    return out;
}

/* describe_response(resp_map) -> string | {ok:false, error} */
static mz_value *ex_describe_response(const mz_value *args, size_t argc) {
    const mz_value *resp = arg_at(args, 0);
    const mz_value *status;
    const mz_value *headers;
    const mz_value *body;
    char out[256];
    char err[MZ_HTTP_ERROR_CAP];
    mz_value *result;

    (void)argc;
    if (!resp || resp->type != MZ_VALUE_MAP)
        return fail_map("describe_response", "expected a response map", 0, 0);

    {
        const mz_value *ok = map_get(resp, "ok");
        if (!ok || ok->type != MZ_VALUE_BOOL || !ok->as.b) {
            const mz_value *why = map_get(resp, "error");
            char msg[512];
            if (why && why->type == MZ_VALUE_STRING)
                snprintf(msg, sizeof msg, "Request failed: %s", why->as.s.ptr);
            else
                snprintf(msg, sizeof msg, "Request failed: unknown error");
            result = mz_value_string_new(msg);
            return result ? result : mz_value_error_new("mz_http: out of memory");
        }
    }

    status = map_get(resp, "status");
    if (!status || status->type != MZ_VALUE_INT) {
        const char *got = !status ? "nothing" : "a non-int";
        char cause[MZM_ERROR_CAP];
        snprintf(cause, sizeof cause,
                 "response 'status' must be an int, got %s", got);
        return fail_map("describe_response", cause, 0, 0);
    }
    headers = map_get(resp, "headers");
    body = map_get(resp, "body");
    {
        int has_headers = headers && headers->type == MZ_VALUE_MAP;
        int has_body = body && body->type == MZ_VALUE_STRING;
        size_t header_count = has_headers ? headers->as.m.count : 0;
        size_t char_count = 0;
        if (has_body) {
            /* match Mozhi's character count for UTF-8 text */
            const unsigned char *p = (const unsigned char *)body->as.s.ptr;
            while (*p) {
                if ((*p & 0xC0u) != 0x80u)
                    char_count++;
                p++;
            }
        }
        if (mz_http_describe(1, (long)status->as.i, has_headers, header_count,
                             has_body, char_count, out, sizeof out, err,
                             sizeof err) != 0)
            return fail_map("describe_response", err, 0, 0);
    }
    result = mz_value_string_new(out);
    return result ? result : mz_value_error_new("mz_http: out of memory");
}


/* ------------------------------------------------------------------ */
/* v2 client exports: put_json, patch_json, delete, request_raw        */
/* ------------------------------------------------------------------ */

/* Shared implementation of post_json/put_json/patch_json:
 *   NAME(url_or_spec, data_map) -> {ok, status, value} | failure
 * The data map is serialized with the strict writer and sent as JSON. */
static mz_value *body_method(const char *who, const char *verb,
                             const mz_value *args, size_t argc,
                             int empty_is_null) {
    request_spec spec;
    mz_http_result res;
    spec_ctx ctx = {who, NULL, 0};
    const mz_value *data = arg_at(args, 1);
    char *json = NULL;
    size_t json_len = 0;
    char err[MZ_HTTP_ERROR_CAP];
    mz_value *failure;
    mz_value *result;

    ctx.err = err;
    ctx.errcap = sizeof err;
    if (argc < 1)
        return fail_map(who, "url must be a string", 0, 0);
    /* The second argument is the JSON body: a map, or null for no body. */
    if (data && data->type != MZ_VALUE_MAP && data->type != MZ_VALUE_NULL)
        return fail_map(who, "data must be a map", 0, 0);

    memset(&res, 0, sizeof res);
    if (spec_from_args(args, &ctx, &spec, 0) != 0) {
        result = fail_map(who, ctx.err, 0, 0);
        spec_free(&spec);
        return result;
    }
    /* An explicit method in the spec wins; otherwise use the verb. */
    if (spec.method[0] == '\0' || strcmp(spec.method, "GET") == 0)
        snprintf(spec.method, sizeof spec.method, "%s", verb);

    if (data && data->type == MZ_VALUE_MAP) {
        if (mz_http_json_serialize(data, &json, &json_len, err, sizeof err) != 0) {
            char cause[MZM_ERROR_CAP];
            snprintf(cause, sizeof cause, "data cannot be serialized: %s", err);
            result = fail_map(who, cause, 0, 0);
            spec_free(&spec);
            return result;
        }
        free(spec.body);
        spec.body = json;
        spec.body_len = json_len;
    }

    failure = send_request(&spec, who, "application/json", &res);
    spec_free(&spec);
    if (failure) {
        mz_http_result_free(&res);
        return failure;
    }
    if (!status_is_2xx(res.status)) {
        long status = res.status;
        mz_http_result_free(&res);
        return status_failure(who, status);
    }
    result = json_result(who, &res, empty_is_null);
    mz_http_result_free(&res);
    return result;
}

static mz_value *ex_put_json(const mz_value *args, size_t argc) {
    return body_method("put_json", "PUT", args, argc, 1);
}

static mz_value *ex_patch_json(const mz_value *args, size_t argc) {
    return body_method("patch_json", "PATCH", args, argc, 1);
}

/* delete(url_or_spec) -> {ok, status, value} | failure */
static mz_value *ex_delete(const mz_value *args, size_t argc) {
    request_spec spec;
    mz_http_result res;
    spec_ctx ctx = {"delete", NULL, 0};
    char err[MZ_HTTP_ERROR_CAP];
    mz_value *failure;
    mz_value *result;

    ctx.err = err;
    ctx.errcap = sizeof err;
    if (argc < 1)
        return fail_map("delete", "url must be a string", 0, 0);
    memset(&res, 0, sizeof res);
    if (spec_from_args(args, &ctx, &spec, 0) != 0) {
        result = fail_map("delete", ctx.err, 0, 0);
        spec_free(&spec);
        return result;
    }
    if (spec.method[0] == '\0' || strcmp(spec.method, "GET") == 0)
        snprintf(spec.method, sizeof spec.method, "DELETE");

    failure = send_request(&spec, "delete", NULL, &res);
    spec_free(&spec);
    if (failure) {
        mz_http_result_free(&res);
        return failure;
    }
    if (!status_is_2xx(res.status)) {
        long status = res.status;
        mz_http_result_free(&res);
        return status_failure("delete", status);
    }
    result = json_result("delete", &res, 1);
    mz_http_result_free(&res);
    return result;
}

/* request_raw(spec) -> full response regardless of status:
 *   {ok, status, headers, body, content_type, final_url}
 * A transport failure still returns {ok:false, error, kind}; an HTTP error
 * status is NOT a failure here, which is what makes 404/500 inspectable. */
static mz_value *ex_request_raw(const mz_value *args, size_t argc) {
    request_spec spec;
    mz_http_result res;
    spec_ctx ctx = {"request_raw", NULL, 0};
    char err[MZ_HTTP_ERROR_CAP];
    mz_value *failure;
    mz_value *result;

    ctx.err = err;
    ctx.errcap = sizeof err;
    if (argc < 1)
        return fail_map("request_raw", "expected a request spec map", 0, 0);
    memset(&res, 0, sizeof res);
    if (spec_from_args(args, &ctx, &spec, 0) != 0) {
        result = fail_map("request_raw", ctx.err, 0, 0);
        spec_free(&spec);
        return result;
    }
    failure = send_request(&spec, "request_raw", NULL, &res);
    spec_free(&spec);
    if (failure) {
        mz_http_result_free(&res);
        return failure;
    }
    result = raw_result("request_raw", &res);
    mz_http_result_free(&res);
    return result;
}

/* ------------------------------------------------------------------ */
/* module descriptor                                                   */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* asynchronous requests (futures)                                     */
/* ------------------------------------------------------------------ */
/*
 * Mozhi values cannot carry a pointer, so a future crosses the module
 * boundary as an integer handle: low 32 bits are a generation counter and
 * the high bits index a fixed slot table. The generation makes a stale
 * handle fail cleanly after its slot was reused, instead of aliasing a
 * different request.
 *
 * The request spec points into the argument tree, which the host frees as
 * soon as the export returns, so every job gets a deep copy before it is
 * submitted. The copy lives until the handle is released, which is what
 * keeps the worker's mz_http_request pointers valid.
 *
 * then()/catch() take a request spec rather than a Mozhi callback. ABI v2
 * callbacks are documented as serialized against all other Mozhi
 * evaluation, so calling one from a worker thread while the caller is
 * blocked in await() would deadlock against the caller's own runtime
 * lock. Request chaining keeps the whole path inside C.
 */

#define MZ_FUT_SLOTS 64

typedef struct {
    int in_use;
    unsigned long long serial;
    mz_future *f;              /* owned reference (NULL for combinator slots) */
    mz_http_request *req;      /* owned deep copy; freed on release */
    char *method, *url, *body, *content_type, *user_agent;
    char *username, *password, *download_path, *ca_info;
    mz_http_header *headers;
    size_t header_count;
    int is_download;
} fut_slot;

static fut_slot g_slots[MZ_FUT_SLOTS];
static pthread_mutex_t g_slots_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned long long g_slot_serial = 0;

static const char *state_name(mz_future_state st) {
    switch (st) {
    case MZ_FUTURE_PENDING:          return "pending";
    case MZ_FUTURE_RUNNING:          return "running";
    case MZ_FUTURE_COMPLETED:        return "completed";
    case MZ_FUTURE_FAILED:           return "failed";
    case MZ_FUTURE_CANCELLED:        return "cancelled";
    case MZ_FUTURE_CANCEL_REQUESTED: return "cancelling";
    }
    return "unknown";
}

/* Frees the deep copy a slot owns. Safe on a partially built slot. */
static void fut_slot_clear_request(fut_slot *s) {
    free(s->req);
    s->req = NULL;
    free(s->method); s->method = NULL;
    free(s->url); s->url = NULL;
    free(s->body); s->body = NULL;
    free(s->content_type); s->content_type = NULL;
    free(s->user_agent); s->user_agent = NULL;
    free(s->username); s->username = NULL;
    free(s->password);
    s->password = NULL;
    free(s->ca_info);
    s->ca_info = NULL;
    free(s->download_path); s->download_path = NULL;
    for (size_t i = 0; i < s->header_count; i++) {
        free((void *)s->headers[i].key);
        free((void *)s->headers[i].value);
    }
    free(s->headers);
    s->headers = NULL;
    s->header_count = 0;
}

/* Drops every resource of a slot. Caller holds g_slots_lock. */
static void fut_slot_release_locked(fut_slot *s) {
    if (s->f) {
        mz_future_release(s->f);
        s->f = NULL;
    }
    fut_slot_clear_request(s);
    s->in_use = 0;
    s->is_download = 0;
}

static unsigned long long fut_handle_of(const fut_slot *s) {
    return (s->serial & 0xFFFFFFFFull) |
           ((unsigned long long)(s - g_slots) << 32);
}

/* Resolves a handle to its slot, or NULL with errbuf set. Caller unlocks. */
static fut_slot *fut_slot_get(unsigned long long handle, const char *who,
                              char *errbuf, size_t errlen) {
    unsigned long long serial = handle & 0xFFFFFFFFull;
    size_t index = (size_t)(handle >> 32);
    fut_slot *s;
    pthread_mutex_lock(&g_slots_lock);
    if (index >= MZ_FUT_SLOTS) {
        pthread_mutex_unlock(&g_slots_lock);
        snprintf(errbuf, errlen, "%s: no such future (bad handle)", who);
        return NULL;
    }
    s = &g_slots[index];
    if (!s->in_use || s->serial != serial) {
        pthread_mutex_unlock(&g_slots_lock);
        snprintf(errbuf, errlen,
                 "%s: no such future (released or stale handle)", who);
        return NULL;
    }
    return s;
}

/* Claims a free slot under the lock, or NULL when all are busy. */
static fut_slot *fut_slot_claim(void) {
    fut_slot *s = NULL;
    pthread_mutex_lock(&g_slots_lock);
    for (size_t i = 0; i < MZ_FUT_SLOTS; i++) {
        if (!g_slots[i].in_use) {
            s = &g_slots[i];
            memset(s, 0, sizeof *s);
            break;
        }
    }
    pthread_mutex_unlock(&g_slots_lock);
    return s;
}

static void fut_slot_publish(fut_slot *s, mz_future *f, int is_download) {
    pthread_mutex_lock(&g_slots_lock);
    s->serial = ++g_slot_serial;
    s->f = f;
    s->is_download = is_download;
    s->in_use = 1;
    pthread_mutex_unlock(&g_slots_lock);
}

static void fut_slot_abandon(fut_slot *s) {
    pthread_mutex_lock(&g_slots_lock);
    fut_slot_clear_request(s);
    s->in_use = 0;
    pthread_mutex_unlock(&g_slots_lock);
}

/* Deep-copies a validated spec into the slot's owned request. */
static int fut_slot_fill(fut_slot *s, const request_spec *spec,
                         const char *default_content_type, spec_ctx *ctx) {
    mz_http_request *req = (mz_http_request *)calloc(1, sizeof *req);
    const char *ctype;
    if (!req) {
        spec_fail(ctx, "out of memory");
        return -1;
    }
    /* The Content-Type header wins over the export's default, exactly as the
     * synchronous send path decides it. */
    ctype = spec_header(spec, "content-type");
    if (!ctype)
        ctype = default_content_type;
    s->method = strdup(spec->method);
    s->url = spec->url ? strdup(spec->url) : NULL;
    s->body = spec->body ? (char *)malloc(spec->body_len + 1) : NULL;
    if (s->body)
        memcpy(s->body, spec->body, spec->body_len + 1);
    if (spec->download_path) {
        s->download_path = strdup(spec->download_path);
        if (!s->download_path) {
            free(req);
            spec_fail(ctx, "out of memory");
            return -1;
        }
    }
    s->content_type = ctype ? strdup(ctype) : NULL;
    s->user_agent = spec->user_agent ? strdup(spec->user_agent) : NULL;
    s->ca_info = spec->ca_info ? strdup(spec->ca_info) : NULL;
    s->username = spec->username ? strdup(spec->username) : NULL;
    s->password = spec->password ? strdup(spec->password) : NULL;
    if (spec->header_count) {
        s->headers = (mz_http_header *)calloc(spec->header_count,
                                              sizeof *s->headers);
        if (s->headers) {
            for (size_t i = 0; i < spec->header_count; i++) {
                s->headers[i].key = strdup(spec->keys[i]);
                s->headers[i].value = strdup(spec->values[i]);
                s->header_count = i + 1;
                if (!s->headers[i].key || !s->headers[i].value)
                    break;
            }
        }
    }
    if (!s->url || !s->method || (spec->body && !s->body) ||
        (ctype && !s->content_type) ||
        (spec->user_agent && !s->user_agent) ||
        (spec->username && !s->username) ||
        (spec->password && !s->password) ||
        (spec->header_count && s->header_count != spec->header_count)) {
        free(req);
        spec_fail(ctx, "out of memory");
        return -1;
    }
    req->method = s->method;
    req->url = s->url;
    req->body = s->body;
    req->body_len = spec->body ? spec->body_len : 0;
    req->content_type = s->content_type;
    req->headers = s->header_count ? s->headers : NULL;
    req->header_count = s->header_count;
    req->timeout_ms = spec->has_timeout ? spec->timeout_ms : 0;
    req->connect_timeout_ms =
        spec->has_connect_timeout ? spec->connect_timeout_ms : 0;
    req->user_agent = s->user_agent;
    req->username = s->username;
    req->password = s->password;
    req->ca_info = s->ca_info;
    req->follow_redirects = spec->follow_redirects;
    req->max_redirects = spec->has_max_redirects ? spec->max_redirects : 0;
    req->verify_tls = spec->verify_tls;
    req->want_headers = 1;
    req->http_version = spec->http_version;
    s->req = req;
    return 0;
}

/* Shared body of every *_async export. `default_method` is the verb implied
 * by the export name; `is_download` selects the download job. */
static mz_value *fut_start(const mz_value *args, const char *who,
                           const char *default_method,
                           const char *default_content_type,
                           const char *download_path) {
    spec_ctx ctx;
    request_spec spec;
    fut_slot *s;
    mz_future *f;
    unsigned long long handle;
    const char *ctype;
    const char *ua;

    /* Per-call: a shared buffer would be a data race between two exports,
     * and the runtime may evaluate them from different threads. */
    char errbuf[MZM_ERROR_CAP];
    int retry_attempts = 1;
    long retry_base_ms = 0;

    memset(&ctx, 0, sizeof ctx);
    ctx.who = who;
    ctx.err = errbuf;
    ctx.errcap = sizeof errbuf;
    errbuf[0] = '\0';

    if (spec_from_args(args, &ctx, &spec, 1) != 0)
        return mz_value_error_new(errbuf[0] ? errbuf : "invalid spec");
    if (!spec.url) {
        spec_free(&spec);
        return mz_value_error_new("mz_http: a request spec needs a url");
    }
    if (!spec.method[0] && default_method) {
        snprintf(spec.method, sizeof spec.method, "%s", default_method);
    }
    /* A default Content-Type is a courtesy for body requests only; an
     * explicit header always wins. */
    ctype = spec_header(&spec, "content-type");
    if (ctype || !spec.body)
        default_content_type = NULL;
    if (download_path) {
        spec.download_path = strdup(download_path);
        if (!spec.download_path) {
            spec_free(&spec);
            return mz_value_error_new("mz_http: out of memory");
        }
    }
    ua = spec.user_agent ? spec.user_agent : spec_header(&spec, "user-agent");
    if (ua && !spec.user_agent) {
        spec.user_agent = strdup(ua);
        if (!spec.user_agent) {
            spec_free(&spec);
            return mz_value_error_new("mz_http: out of memory");
        }
    }

    s = fut_slot_claim();
    if (!s) {
        spec_free(&spec);
        return mz_value_error_new(
            "mz_http: too many live futures; release finished ones");
    }
    /* retries counts EXTRA attempts, which is how callers think about it;
     * the engine wants a total, hence +1. */
    if (spec.has_retries && spec.retries > 0) {
        retry_attempts = (int)(spec.retries + 1);
        retry_base_ms = spec.has_retry_delay ? spec.retry_delay_ms : 0;
    }
    if (fut_slot_fill(s, &spec, default_content_type, &ctx) != 0) {
        spec_free(&spec);
        fut_slot_abandon(s);
        return mz_value_error_new(errbuf[0] ? errbuf : "out of memory");
    }
    spec_free(&spec);

    f = download_path ? mz_future_download(s->req, s->download_path)
                      : mz_future_http_retry(s->req, retry_attempts,
                                             retry_base_ms);
    if (!f) {
        fut_slot_abandon(s);
        return mz_value_error_new("mz_http: could not start the request");
    }
    fut_slot_publish(s, f, download_path != NULL);
    handle = fut_handle_of(s);

    {
        mz_value *result = ok_map(4);
        if (!result || result->type == MZ_VALUE_ERROR) {
            mz_value_free(result);
            return mz_value_error_new("mz_http: out of memory");
        }
        PUT(result, "handle", mz_value_int_new((long long)handle));
        PUT(result, "state", mz_value_string_new(state_name(
                                 mz_future_state_of(f))));
        return result;
    }
}

/* ---- result shaping for settled futures ---- */

/* Builds the {ok, ...} map for a settled future, using the same shapes the
 * synchronous exports return so callers do not learn two result formats. */
static mz_value *fut_result_value(const char *who, fut_slot *s) {
    mz_future_value v;
    mz_future_state st;

    if (!s->f)
        return mz_value_error_new("mz_http: future has no engine object");
    st = mz_future_state_of(s->f);
    if (st == MZ_FUTURE_PENDING || st == MZ_FUTURE_RUNNING ||
        st == MZ_FUTURE_CANCEL_REQUESTED)
        return NULL; /* not settled yet */

    memset(&v, 0, sizeof v);
    if (st == MZ_FUTURE_CANCELLED) {
        mz_value *out = fail_map_kind(who, "request was cancelled",
                                      "cancelled");
        return out;
    }
    if (!mz_future_get(s->f, &v))
        return mz_value_error_new("mz_http: future has no recorded outcome");

    {
        int ok = (st == MZ_FUTURE_COMPLETED);
        mz_value *out;
        mz_http_result *res = &v.result;
        if (ok) {
            out = raw_result(who, res);
        } else if (v.had_response) {
            /* The response arrived but was not a success: keep the status and
             * the body, exactly as request_raw does. */
            out = raw_result(who, res);
            if (out && out->type == MZ_VALUE_MAP) {
                mz_value_map_set(out, "ok", mz_value_bool_new(0));
                mz_value_map_set(out, "error",
                                 mz_value_string_new(v.error[0] ? v.error
                                                                : "request failed"));
                if (!map_key_present(out, "kind"))
                    mz_value_map_set(out, "kind",
                                     mz_value_string_new("http"));
            }
        } else {
            out = fail_map_kind(who, res->error[0] ? res->error
                                                   : "request failed",
                                mz_http_kind_str(res->kind));
        }
        mz_future_value_clear(&v);
        return out;
    }
}

/* Reads a future handle from args[0]; returns the slot or NULL. */
static fut_slot *fut_arg_slot(const mz_value *args, const char *who,
                              char *errbuf, size_t errlen) {
    const mz_value *h = arg_at(args, 0);
    if (!h || h->type != MZ_VALUE_INT) {
        snprintf(errbuf, errlen, "%s: expected a future handle", who);
        return NULL;
    }
    return fut_slot_get((unsigned long long)h->as.i, who, errbuf, errlen);
}

/* ---- exports ---- */

static mz_value *ex_get_async(const mz_value *args, size_t argc) {
    (void)argc;
    return fut_start(args, "get_async", "GET", NULL, NULL);
}

static mz_value *ex_post_async(const mz_value *args, size_t argc) {
    (void)argc;
    return fut_start(args, "post_async", "POST", "application/json", NULL);
}

static mz_value *ex_put_async(const mz_value *args, size_t argc) {
    (void)argc;
    return fut_start(args, "put_async", "PUT", "application/json", NULL);
}

static mz_value *ex_patch_async(const mz_value *args, size_t argc) {
    (void)argc;
    return fut_start(args, "patch_async", "PATCH", "application/json", NULL);
}

static mz_value *ex_delete_async(const mz_value *args, size_t argc) {
    (void)argc;
    return fut_start(args, "delete_async", "DELETE", NULL, NULL);
}

/* request_async honours the spec's own "method" (spec_from_args already
 * defaults it to GET); passing a default here would overwrite it. */
static mz_value *ex_request_async(const mz_value *args, size_t argc) {
    (void)argc;
    return fut_start(args, "request_async", NULL, NULL, NULL);
}

/* download_async(spec, path): the path is required and must not be empty. */
static mz_value *ex_download_async(const mz_value *args, size_t argc) {
    const mz_value *path = arg_at(args, 1);
    (void)argc;
    if (!path || path->type != MZ_VALUE_STRING || path->as.s.len == 0)
        return mz_value_error_new(
            "download_async: expected a destination path");
    return fut_start(args, "download_async", "GET", NULL, path->as.s.ptr);
}

static mz_value *ex_await(const mz_value *args, size_t argc) {
    char errbuf[MZM_ERROR_CAP];
    fut_slot *s;
    const mz_value *tmo;
    long timeout_ms = 0;
    mz_value *out;
    mz_future_state st;

    (void)argc;
    errbuf[0] = '\0';
    tmo = arg_at(args, 1);
    if (tmo && tmo->type == MZ_VALUE_INT && tmo->as.i > 0)
        timeout_ms = (long)tmo->as.i;

    s = fut_arg_slot(args, "await", errbuf, sizeof errbuf);
    if (!s)
        return mz_value_error_new(errbuf);
    {
        mz_future *f = s->f;
        pthread_mutex_unlock(&g_slots_lock);
        if (!f)
            return mz_value_error_new("await: future has no engine object");
        if (timeout_ms > 0 && mz_future_wait(f, timeout_ms) != 1) {
            st = mz_future_state_of(f);
            if (st == MZ_FUTURE_PENDING || st == MZ_FUTURE_RUNNING ||
                st == MZ_FUTURE_CANCEL_REQUESTED) {
                return fail_map_kind("await", "the wait timed out", "timeout");
            }
        }
        out = fut_result_value("await", s);
        if (!out)
            out = fail_map_kind("await", "the future did not settle", "timeout");
        return out;
    }
}

static mz_value *ex_cancel(const mz_value *args, size_t argc) {
    char errbuf[MZM_ERROR_CAP];
    fut_slot *s;
    int changed;

    (void)argc;
    errbuf[0] = '\0';
    s = fut_arg_slot(args, "cancel", errbuf, sizeof errbuf);
    if (!s)
        return mz_value_error_new(errbuf);
    {
        mz_future *f = s->f;
        pthread_mutex_unlock(&g_slots_lock);
        if (!f)
            return mz_value_error_new("cancel: future has no engine object");
        changed = mz_future_cancel(f);
        {
            mz_value *result = ok_map(3);
            if (!result || result->type == MZ_VALUE_ERROR) {
                mz_value_free(result);
                return mz_value_error_new("mz_http: out of memory");
            }
            PUT(result, "cancelled", mz_value_bool_new(changed ? 1 : 0));
            PUT(result, "state", mz_value_string_new(state_name(
                                     mz_future_state_of(f))));
            return result;
        }
    }
}

static mz_value *ex_then(const mz_value *args, size_t argc) {
    (void)args;
    (void)argc;
    return mz_value_error_new(
        "then: not implemented yet (use await)");
}

static mz_value *ex_catch(const mz_value *args, size_t argc) {
    (void)args;
    (void)argc;
    return mz_value_error_new(
        "catch: not implemented yet (use await)");
}

/* release(handle) -> {ok:true}. Frees the slot (and its request copy) so the
 * handle becomes stale; a second release reports an error rather than
 * touching freed memory thanks to the generation counter. */
static mz_value *ex_release(const mz_value *args, size_t argc) {
    char errbuf[MZM_ERROR_CAP];
    fut_slot *s;
    mz_value *result;

    (void)argc;
    errbuf[0] = '\0';
    s = fut_arg_slot(args, "release", errbuf, sizeof errbuf);
    if (!s)
        return mz_value_error_new(errbuf);
    fut_slot_release_locked(s);
    pthread_mutex_unlock(&g_slots_lock);

    result = ok_map(2);
    return result;
}

/* Combines futures: all/race/any/all_settled share this body. */
static mz_value *fut_combine(const mz_value *args, int mode) {
    const mz_value *list = arg_at(args, 0);
    mz_future *kids[MZ_FUT_SLOTS];
    size_t n = 0;
    mz_future *combined;
    fut_slot *slot;

    if (!list || list->type != MZ_VALUE_ARRAY || list->as.a.count == 0)
        return mz_value_error_new("expected a non-empty array of handles");
    if (list->as.a.count > MZ_FUT_SLOTS)
        return mz_value_error_new("too many futures in one combinator");

    pthread_mutex_lock(&g_slots_lock);
    for (size_t i = 0; i < list->as.a.count; i++) {
        const mz_value *h = list->as.a.items[i];
        unsigned long long handle;
        size_t index;
        fut_slot *s;
        if (!h || h->type != MZ_VALUE_INT) {
            pthread_mutex_unlock(&g_slots_lock);
            return mz_value_error_new("the array must hold future handles");
        }
        handle = (unsigned long long)h->as.i;
        index = (size_t)(handle >> 32);
        if (index >= MZ_FUT_SLOTS || !g_slots[index].in_use ||
            g_slots[index].serial != (handle & 0xFFFFFFFFull)) {
            pthread_mutex_unlock(&g_slots_lock);
            return mz_value_error_new("one of the handles is released or stale");
        }
        s = &g_slots[index];
        if (!s->f) {
            pthread_mutex_unlock(&g_slots_lock);
            return mz_value_error_new("one of the futures has no engine object");
        }
        kids[n++] = s->f;
    }
    /* Take a reference per child so a concurrent release cannot free one
     * mid-combine; the combinator itself does the same internally. */
    for (size_t i = 0; i < n; i++)
        mz_future_retain(kids[i]);
    pthread_mutex_unlock(&g_slots_lock);

    switch (mode) {
    case 0: combined = mz_future_all(kids, n); break;
    case 1: combined = mz_future_race(kids, n); break;
    case 2: combined = mz_future_any(kids, n); break;
    default: combined = mz_future_settled(kids, n); break;
    }
    for (size_t i = 0; i < n; i++)
        mz_future_release(kids[i]);
    if (!combined)
        return mz_value_error_new("could not create the combinator future");

    slot = fut_slot_claim();
    if (!slot) {
        mz_future_release(combined);
        return mz_value_error_new(
            "too many live futures; release finished ones");
    }
    fut_slot_publish(slot, combined, 0);
    {
        mz_value *result = ok_map(4);
        if (!result || result->type == MZ_VALUE_ERROR) {
            mz_value_free(result);
            return mz_value_error_new("mz_http: out of memory");
        }
        PUT(result, "handle",
            mz_value_int_new((long long)fut_handle_of(slot)));
        PUT(result, "state", mz_value_string_new(state_name(
                                 mz_future_state_of(combined))));
        return result;
    }
}

static mz_value *ex_all(const mz_value *args, size_t argc) {
    (void)argc;
    return fut_combine(args, 0);
}

static mz_value *ex_race(const mz_value *args, size_t argc) {
    (void)argc;
    return fut_combine(args, 1);
}

static mz_value *ex_any(const mz_value *args, size_t argc) {
    (void)argc;
    return fut_combine(args, 2);
}

static mz_value *ex_all_settled(const mz_value *args, size_t argc) {
    (void)argc;
    return fut_combine(args, 3);
}

static const mz_export k_exports[] = {
    { "version", 0, ex_version },
    { "get_json", 1, ex_get_json },
    { "post_json", 2, ex_post_json },
    { "request", 1, ex_request },
    { "status_ok", 1, ex_status_ok },
    { "merge_headers", 2, ex_merge_headers },
    { "build_request", 1, ex_build_request },
    { "is_redirect", 1, ex_is_redirect },
    { "is_client_error", 1, ex_is_client_error },
    { "is_server_error", 1, ex_is_server_error },
    { "describe_response", 1, ex_describe_response },
    { "json_query", 1, ex_json_query },
    { "json_stringify", 1, ex_json_stringify },
    { "put_json", 2, ex_put_json },
    { "patch_json", 2, ex_patch_json },
    { "delete", 1, ex_delete },
    { "request_raw", 1, ex_request_raw },
    /* futures: every call returns a handle; await/release free it */
    { "get_async", 1, ex_get_async },
    { "post_async", 1, ex_post_async },
    { "put_async", 1, ex_put_async },
    { "patch_async", 1, ex_patch_async },
    { "delete_async", 1, ex_delete_async },
    { "request_async", 1, ex_request_async },
    { "download_async", 2, ex_download_async },
    { "await", 1, ex_await },
    { "then", 2, ex_then },
    { "catch", 2, ex_catch },
    { "cancel", 1, ex_cancel },
    { "release", 1, ex_release },
    { "all", 1, ex_all },
    { "race", 1, ex_race },
    { "any", 1, ex_any },
    { "all_settled", 1, ex_all_settled },
};

const mz_module_desc *mz_module_init(void) {
    static const mz_module_desc desc = {
        "mz-http", MZM_VERSION, MZX_ABI_VERSION,
        sizeof k_exports / sizeof k_exports[0], k_exports,
    };
    return &desc;
}

/* A v2 runtime prefers this entry; mz_http has no callbacks to register, so
 * it reports the same ABI-1 descriptor and binds through the documented v1
 * fallback. */
const mz_module_desc *mz_module_init2(const mz_host_api *host) {
    (void)host;
    return mz_module_init();
}

unsigned mz_module_capabilities(void) { return 0; }

/* Frees every live slot, then stops the engine. Without this, a module that
 * is unloaded with outstanding futures would leave their slots allocated and
 * the engine threads running in a library about to be unmapped. */
void mz_module_shutdown(void) {
    pthread_mutex_lock(&g_slots_lock);
    for (size_t i = 0; i < MZ_FUT_SLOTS; i++) {
        if (g_slots[i].in_use)
            fut_slot_release_locked(&g_slots[i]);
    }
    pthread_mutex_unlock(&g_slots_lock);
    mz_future_shutdown();
}
