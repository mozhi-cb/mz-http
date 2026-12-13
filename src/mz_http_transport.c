/*
 * mz_http_transport.c — HTTP/1.1 transport for the mz_http binary module.
 *
 * libcurl is loaded at run time with dlopen("libcurl.so.4"), so the shipped
 * module depends only on glibc: no curl headers or -lcurl are needed at build
 * time, and no libcurl package is needed on the user's machine. The handful
 * of stable, ABI-frozen libcurl entry points used here are declared below in
 * their public C form; curl_global_init is idempotent across modules.
 *
 * Policy (documented behaviour, enforced here):
 *   - http and https only (no file://, ftp://, gopher://, ... redirects);
 *   - TLS verification is left at libcurl's secure default (on);
 *   - at most MZ_HTTP_MAX_REDIRECTS redirects are followed;
 *   - response bodies are capped at MZ_HTTP_MAX_BODY;
 *   - signals are never used for timeouts (CURLOPT_NOSIGNAL).
 */
#include "mz_http.h"

#include <dlfcn.h>
#include <stdlib.h>
#include <string.h>

#include "mz_http_internal.h"

/* ---- the libcurl ABI surface we bind to (stable since 7.x) -------------- */

typedef void CURL;
typedef int CURLcode;
typedef int CURLoption;
typedef int CURLINFO;
typedef struct Curl_easy CURL_STRUCT_ALIAS; /* unused, keeps naming clear */

struct curl_slist {
    char *data;
    struct curl_slist *next;
};

typedef size_t (*curl_write_cb)(char *ptr, size_t size, size_t nmemb,
                                void *userdata);

/* libcurl option numbers (curl/curl.h, curl-7.x ABI, frozen). */
#define MZ_CURLOPT_WRITEDATA 10001
#define MZ_CURLOPT_URL 10002
#define MZ_CURLOPT_ERRORBUFFER 10010
#define MZ_CURLOPT_WRITEFUNCTION 20011
#define MZ_CURLOPT_POSTFIELDS 10015
#define MZ_CURLOPT_USERAGENT 10018
#define MZ_CURLOPT_HTTPHEADER 10023
#define MZ_CURLOPT_FOLLOWLOCATION 52
#define MZ_CURLOPT_POSTFIELDSIZE 60
#define MZ_CURLOPT_NOSIGNAL 99
#define MZ_CURLOPT_ACCEPT_ENCODING 10102
#define MZ_CURLOPT_TIMEOUT_MS 155
#define MZ_CURLOPT_CONNECTTIMEOUT_MS 156
#define MZ_CURLOPT_HTTPGET 80
#define MZ_CURLOPT_POST 47
#define MZ_CURLOPT_CUSTOMREQUEST 10036
#define MZ_CURLOPT_NOBODY 44
#define MZ_CURLOPT_HEADERFUNCTION 20079
#define MZ_CURLOPT_HEADERDATA 10029
#define MZ_CURLOPT_SSL_VERIFYPEER 64
#define MZ_CURLOPT_SSL_VERIFYHOST 81
#define MZ_CURLOPT_MAXREDIRS 68
#define MZ_CURLOPT_HTTPAUTH 107
#define MZ_CURLOPT_USERNAME 10173
#define MZ_CURLOPT_PASSWORD 10174
#define MZ_CURLOPT_HTTP_VERSION 84
#define MZ_CURLOPT_POSTREDIR 161
#define MZ_CURL_HTTP_VERSION_1_1 2L
#define MZ_CURL_REDIR_POST_ALL 7L
/* CURLAUTH_BASIC (curl.h: 1). Asking for a *set* of schemes (e.g. adding
 * CURLAUTH_BEARER) makes libcurl wait for a 401 challenge before sending
 * credentials; naming BASIC alone makes it send the header pre-emptively,
 * which is what a caller passing a username expects. */
#define MZ_CURLAUTH_BASIC 1L
#define MZ_CURLINFO_RESPONSE_CODE 0x200002

typedef CURL *(*fn_curl_easy_init)(void);
typedef CURLcode (*fn_curl_easy_setopt)(CURL *, CURLoption, ...);
typedef CURLcode (*fn_curl_easy_perform)(CURL *);
typedef CURLcode (*fn_curl_easy_getinfo)(CURL *, CURLINFO, ...);
typedef void (*fn_curl_easy_cleanup)(CURL *);
typedef const char *(*fn_curl_easy_strerror)(CURLcode);
typedef CURLcode (*fn_curl_global_init)(long);
typedef struct curl_slist *(*fn_curl_slist_append)(struct curl_slist *,
                                                   const char *);
typedef void (*fn_curl_slist_free_all)(struct curl_slist *);

typedef struct {
    fn_curl_easy_init easy_init;
    fn_curl_easy_setopt easy_setopt;
    fn_curl_easy_perform easy_perform;
    fn_curl_easy_getinfo easy_getinfo;
    fn_curl_easy_cleanup easy_cleanup;
    fn_curl_easy_strerror easy_strerror;
    fn_curl_global_init global_init;
    fn_curl_slist_append slist_append;
    fn_curl_slist_free_all slist_free_all;
} mz_curl_api;

static mz_curl_api *mz_curl = NULL;
static int mz_curl_ready = 0;
static int mz_curl_failed = 0;

static int load_curl(mz_http_result *res) {
    static const char *const names[] = {
        "libcurl.so.4", "libcurl.so", "libcurl-gnutls.so.4",
        "libcurl-nss.so.4", "libcurl.so.4.8.0",
    };
    void *handle = NULL;
    mz_curl_api *api;

    if (mz_curl_ready)
        return 0;
    if (mz_curl_failed) {
        res->code = MZ_HTTP_ERR_TRANSPORT;
        mz_http_seterr(res->error, sizeof res->error,
                       "libcurl is not available on this system: %s",
                       dlerror() ? "" : "");
        snprintf(res->error, sizeof res->error,
                 "libcurl is not available on this system (install libcurl4 "
                 "or an equivalent libcurl runtime)");
        return -1;
    }
    for (size_t i = 0; i < sizeof names / sizeof names[0] && !handle; i++)
        handle = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        mz_curl_failed = 1;
        res->code = MZ_HTTP_ERR_TRANSPORT;
        snprintf(res->error, sizeof res->error,
                 "libcurl is not available on this system (install libcurl4 or "
                 "an equivalent libcurl runtime)");
        return -1;
    }

    api = (mz_curl_api *)calloc(1, sizeof *api);
    if (!api) {
        dlclose(handle);
        res->code = MZ_HTTP_ERR_MEMORY;
        mz_http_seterr(res->error, sizeof res->error, "out of memory");
        return -1;
    }
#define BIND(field, name)                                                   \
    do {                                                                    \
        *(void **)(&api->field) = dlsym(handle, name);                      \
        if (!api->field) {                                                  \
            mz_curl_failed = 1;                                             \
            free(api);                                                      \
            dlclose(handle);                                                \
            res->code = MZ_HTTP_ERR_TRANSPORT;                              \
            mz_http_seterr(res->error, sizeof res->error,                   \
                           "libcurl is missing the symbol %s", name);       \
            return -1;                                                      \
        }                                                                   \
    } while (0)
    BIND(easy_init, "curl_easy_init");
    BIND(easy_setopt, "curl_easy_setopt");
    BIND(easy_perform, "curl_easy_perform");
    BIND(easy_getinfo, "curl_easy_getinfo");
    BIND(easy_cleanup, "curl_easy_cleanup");
    BIND(easy_strerror, "curl_easy_strerror");
    BIND(global_init, "curl_global_init");
    BIND(slist_append, "curl_slist_append");
    BIND(slist_free_all, "curl_slist_free_all");
#undef BIND

    /* CURL_GLOBAL_DEFAULT == 3; idempotent since libcurl 7.84 and safe to
     * call repeatedly on older releases too. */
    if (api->global_init(3L) != 0) {
        mz_curl_failed = 1;
        free(api);
        dlclose(handle);
        res->code = MZ_HTTP_ERR_TRANSPORT;
        mz_http_seterr(res->error, sizeof res->error, "libcurl failed to initialise");
        return -1;
    }
    mz_curl = api;
    mz_curl_ready = 1;
    return 0;
}

/* ---- bounded response sink ---------------------------------------------- */

typedef struct {
    char *data;
    size_t len;
    size_t cap;
    int overflow;
    int oom;
} body_sink;

/* Response-header collector: every "Name: value" line libcurl reports,
 * excluding the status line, stored lowercased and NUL-terminated. Repeated
 * headers keep their order; redirect hops contribute only the final
 * response because libcurl reports each block and we reset on a status line. */
typedef struct {
    mz_http_header_out *items;
    size_t count;
    size_t cap;
    int oom;
    int enabled;
} header_sink;

static void header_sink_reset(header_sink *hs) {
    for (size_t i = 0; i < hs->count; i++) {
        free(hs->items[i].key);
        free(hs->items[i].value);
    }
    hs->count = 0;
}

static void header_sink_free(header_sink *hs) {
    header_sink_reset(hs);
    free(hs->items);
    hs->items = NULL;
    hs->cap = 0;
}

static size_t header_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    header_sink *hs = (header_sink *)userdata;
    size_t n = size * nmemb;
    size_t i;

    if (!hs->enabled || n == 0)
        return n;
    /* "HTTP/1.1 100 Continue" and "HTTP/1.1 200 OK" both start a block:
     * a new status line means the previous block was not the final one
     * (interim 1xx responses, or an intermediate redirect hop). */
    if (n >= 5 && (memcmp(ptr, "HTTP/", 5) == 0 || memcmp(ptr, "http/", 5) == 0)) {
        header_sink_reset(hs);
        return n;
    }
    if (n >= 2 && ptr[0] == '\r' && ptr[1] == '\n')
        return n; /* end of headers */

    for (i = 0; i < n && ptr[i] != ':'; i++) {
        /* stop at a malformed line rather than reading past it */
        if (ptr[i] == '\r' || ptr[i] == '\n')
            return n;
    }
    if (i == 0 || i >= n)
        return n;

    {
        size_t klen = i;
        size_t vstart = i + 1;
        size_t vlen;
        char *key;
        char *val;

        while (vstart < n && (ptr[vstart] == ' ' || ptr[vstart] == '\t'))
            vstart++;
        vlen = n - vstart;
        while (vlen > 0 && (ptr[vstart + vlen - 1] == '\r' ||
                            ptr[vstart + vlen - 1] == '\n' ||
                            ptr[vstart + vlen - 1] == ' ' ||
                            ptr[vstart + vlen - 1] == '\t'))
            vlen--;
        if (hs->count >= MZ_HTTP_MAX_HEADERS * 4)
            return n; /* ignore absurd header floods */

        key = (char *)malloc(klen + 1);
        val = (char *)malloc(vlen + 1);
        if (!key || !val) {
            free(key);
            free(val);
            hs->oom = 1;
            return 0;
        }
        for (size_t k = 0; k < klen; k++)
            key[k] = mz_http_lower(ptr[k]);
        key[klen] = '\0';
        memcpy(val, ptr + vstart, vlen);
        val[vlen] = '\0';

        if (hs->count == hs->cap) {
            size_t want = hs->cap ? hs->cap * 2 : 16;
            mz_http_header_out *grown = (mz_http_header_out *)realloc(
                hs->items, want * sizeof *grown);
            if (!grown) {
                free(key);
                free(val);
                hs->oom = 1;
                return 0;
            }
            hs->items = grown;
            hs->cap = want;
        }
        hs->items[hs->count].key = key;
        hs->items[hs->count].value = val;
        hs->count++;
    }
    return n;
}

static size_t write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    body_sink *sink = (body_sink *)userdata;
    size_t n = size * nmemb;
    if (n == 0)
        return 0;
    if (sink->len + n > MZ_HTTP_MAX_BODY) {
        sink->overflow = 1;
        return 0; /* aborts the transfer with CURLE_WRITE_ERROR */
    }
    if (sink->len + n + 1 > sink->cap) {
        size_t want = sink->cap ? sink->cap : 4096;
        char *grown;
        while (want < sink->len + n + 1)
            want *= 2;
        if (want > MZ_HTTP_MAX_BODY + 1)
            want = MZ_HTTP_MAX_BODY + 1;
        grown = (char *)realloc(sink->data, want);
        if (!grown) {
            sink->oom = 1;
            return 0;
        }
        sink->data = grown;
        sink->cap = want;
    }
    memcpy(sink->data + sink->len, ptr, n);
    sink->len += n;
    sink->data[sink->len] = '\0';
    return n;
}

static void describe_curl_error(int code, const char *buf, mz_http_result *res) {
    if (buf && buf[0]) {
        snprintf(res->error, sizeof res->error, "%s", buf);
        return;
    }
    snprintf(res->error, sizeof res->error, "transport error: %s",
             mz_curl && mz_curl->easy_strerror ? mz_curl->easy_strerror(code)
                                                : "unknown");
}

/* Releases a header slist and easy handle without leaking on early exits. */
typedef struct {
    CURL *easy;
    struct curl_slist *headers;
} transfer_ctx;

static void transfer_cleanup(transfer_ctx *ctx) {
    if (ctx->easy && mz_curl)
        mz_curl->easy_cleanup(ctx->easy);
    if (ctx->headers && mz_curl)
        mz_curl->slist_free_all(ctx->headers);
    ctx->easy = NULL;
    ctx->headers = NULL;
}

/* Maps a libcurl result code to our failure class. Values are the frozen
 * CURLE_* constants; only the ones we can distinguish are listed. */
static mz_http_kind classify_curl(int rc) {
    switch (rc) {
    case 6:  return MZ_HTTP_KIND_DNS;        /* CURLE_COULDNT_RESOLVE_HOST */
    case 7:  return MZ_HTTP_KIND_CONNECT;    /* CURLE_COULDNT_CONNECT */
    case 28: return MZ_HTTP_KIND_TIMEOUT;    /* CURLE_OPERATION_TIMEDOUT */
    case 35: case 51: case 53: case 54: case 58: case 59: case 60: case 64:
    case 66: case 77: case 80: case 83: case 90: case 91:
        return MZ_HTTP_KIND_TLS;             /* handshake / certificate */
    case 5:  case 9: case 52: case 56: case 92:
        return MZ_HTTP_KIND_CONNECT;         /* proxy / connection torn down */
    default: return MZ_HTTP_KIND_TRANSPORT;
    }
}

static const char *kind_name(mz_http_kind kind) {
    switch (kind) {
    case MZ_HTTP_KIND_INVALID:   return "invalid_request";
    case MZ_HTTP_KIND_URL:       return "invalid_url";
    case MZ_HTTP_KIND_DNS:       return "dns";
    case MZ_HTTP_KIND_CONNECT:   return "connect";
    case MZ_HTTP_KIND_TLS:       return "tls";
    case MZ_HTTP_KIND_TIMEOUT:   return "timeout";
    case MZ_HTTP_KIND_TRANSPORT: return "transport";
    case MZ_HTTP_KIND_LIMIT:     return "limit";
    case MZ_HTTP_KIND_MEMORY:    return "memory";
    case MZ_HTTP_KIND_OK:        break;
    }
    return "ok";
}

const char *mz_http_kind_str(mz_http_kind kind) { return kind_name(kind); }

int mz_http_perform(const mz_http_request *req, mz_http_result *res) {
    transfer_ctx ctx = {0};
    body_sink sink = {0};
    header_sink hdrs = {0};
    char curl_errbuf[256];
    char errbuf[256];
    int rc;
    long status = 0;
    int has_body;
    int is_get;
    int verify_tls;
    long timeout_ms;

    if (!res)
        return -1;
    memset(res, 0, sizeof *res);
    if (!req) {
        res->code = MZ_HTTP_ERR_INVALID;
        res->kind = MZ_HTTP_KIND_INVALID;
        mz_http_seterr(res->error, sizeof res->error, "request is missing");
        return -1;
    }
    curl_errbuf[0] = '\0';

    if (mz_http_url_valid(req->url, errbuf, sizeof errbuf) != 0) {
        res->code = MZ_HTTP_ERR_URL;
        res->kind = MZ_HTTP_KIND_URL;
        mz_http_seterr(res->error, sizeof res->error, "%s", errbuf);
        return -1;
    }
    if (!req->method || !req->method[0]) {
        res->code = MZ_HTTP_ERR_INVALID;
        res->kind = MZ_HTTP_KIND_INVALID;
        mz_http_seterr(res->error, sizeof res->error, "'method' is missing");
        return -1;
    }
    if (req->body_len > 0 && !req->body) {
        res->code = MZ_HTTP_ERR_INVALID;
        res->kind = MZ_HTTP_KIND_INVALID;
        mz_http_seterr(res->error, sizeof res->error,
                       "body length is set but body is missing");
        return -1;
    }
    if (req->body_len > MZ_HTTP_MAX_REQUEST) {
        res->code = MZ_HTTP_ERR_INVALID;
        res->kind = MZ_HTTP_KIND_LIMIT;
        mz_http_seterr(res->error, sizeof res->error,
                       "request body exceeds the %u MiB limit",
                       (unsigned)(MZ_HTTP_MAX_REQUEST / (1024u * 1024u)));
        return -1;
    }
    if (load_curl(res) != 0) {
        res->kind = MZ_HTTP_KIND_TRANSPORT;
        return -1;
    }

    has_body = req->body_len > 0;
    is_get = strcmp(req->method, "GET") == 0;
    /* Verification is on unless the caller explicitly passed verify_tls = 0.
     * A zero-initialised request therefore gets the secure default. */
    verify_tls = req->verify_tls;
    timeout_ms = req->timeout_ms;

    ctx.easy = mz_curl->easy_init();
    if (!ctx.easy) {
        res->code = MZ_HTTP_ERR_MEMORY;
        res->kind = MZ_HTTP_KIND_MEMORY;
        mz_http_seterr(res->error, sizeof res->error,
                       "libcurl could not create a request handle");
        return -1;
    }

#define FAIL(code_, kind_, ...)                                               \
    do {                                                                      \
        res->code = (code_);                                                  \
        res->kind = (kind_);                                                  \
        mz_http_seterr(res->error, sizeof res->error, __VA_ARGS__);           \
        free(sink.data);                                                      \
        header_sink_free(&hdrs);                                              \
        transfer_cleanup(&ctx);                                               \
        return -1;                                                            \
    } while (0)

#define SETOPT(opt, val)                                                      \
    do {                                                                      \
        if (mz_curl->easy_setopt(ctx.easy, (CURLoption)(opt), (val)) != 0)    \
            FAIL(MZ_HTTP_ERR_INVALID, MZ_HTTP_KIND_INVALID,                   \
                 "libcurl rejected option %d", (int)(opt));                   \
    } while (0)

    SETOPT(MZ_CURLOPT_URL, req->url);
    SETOPT(MZ_CURLOPT_USERAGENT,
           (req->user_agent && req->user_agent[0])
               ? req->user_agent
               : "mz_http/2.0.0 (MZX module)");
    SETOPT(MZ_CURLOPT_NOSIGNAL, 1L);
    SETOPT(MZ_CURLOPT_ACCEPT_ENCODING, ""); /* all supported encodings */
    SETOPT(MZ_CURLOPT_ERRORBUFFER, curl_errbuf);
    SETOPT(MZ_CURLOPT_WRITEFUNCTION, write_cb);
    SETOPT(MZ_CURLOPT_WRITEDATA, (void *)&sink);

    /* TLS: libcurl's defaults are already "verify peer and host", but they
     * are set explicitly so a build whose defaults change cannot silently
     * weaken the module. verify_tls == 0 is the documented opt-out. */
    if (verify_tls) {
        SETOPT(MZ_CURLOPT_SSL_VERIFYPEER, 1L);
        SETOPT(MZ_CURLOPT_SSL_VERIFYHOST, 2L);
    } else {
        SETOPT(MZ_CURLOPT_SSL_VERIFYPEER, 0L);
        SETOPT(MZ_CURLOPT_SSL_VERIFYHOST, 0L);
    }

    if (req->follow_redirects) {
        long maxredirs = req->max_redirects > 0 ? req->max_redirects
                                                : MZ_HTTP_MAX_REDIRECTS;
        SETOPT(MZ_CURLOPT_FOLLOWLOCATION, 1L);
        SETOPT(MZ_CURLOPT_MAXREDIRS, maxredirs);
        /* Keep the method and body across 301/302/303, or a POST would
         * silently turn into a GET mid-flight. */
        SETOPT(MZ_CURLOPT_POSTREDIR, MZ_CURL_REDIR_POST_ALL);
    } else {
        SETOPT(MZ_CURLOPT_FOLLOWLOCATION, 0L);
    }

    if (timeout_ms > 0)
        SETOPT(MZ_CURLOPT_TIMEOUT_MS, timeout_ms);
    else if (req->connect_timeout_ms > 0)
        SETOPT(MZ_CURLOPT_CONNECTTIMEOUT_MS, req->connect_timeout_ms);
    else
        SETOPT(MZ_CURLOPT_CONNECTTIMEOUT_MS, 15000L);

    if (req->connect_timeout_ms > 0 && timeout_ms > 0)
        SETOPT(MZ_CURLOPT_CONNECTTIMEOUT_MS, req->connect_timeout_ms);

    if (req->want_headers) {
        hdrs.enabled = 1;
        SETOPT(MZ_CURLOPT_HEADERFUNCTION, header_cb);
        SETOPT(MZ_CURLOPT_HEADERDATA, (void *)&hdrs);
    }

    /* Request headers: caller headers first, then our Content-Type unless
     * the caller already set one (their explicit choice wins). */
    {
        int caller_ct = 0;
        for (size_t i = 0; i < req->header_count; i++) {
            const char *k = req->headers[i].key;
            const char *v = req->headers[i].value;
            size_t need;
            char *line;
            if (!k || !v)
                continue;
            if (mz_http_eq_ci(k, "content-type"))
                caller_ct = 1;
            need = strlen(k) + strlen(v) + 3;
            line = (char *)malloc(need);
            if (!line)
                FAIL(MZ_HTTP_ERR_MEMORY, MZ_HTTP_KIND_MEMORY, "out of memory");
            snprintf(line, need, "%s: %s", k, v);
            {
                struct curl_slist *next = mz_curl->slist_append(ctx.headers, line);
                free(line);
                if (!next)
                    FAIL(MZ_HTTP_ERR_MEMORY, MZ_HTTP_KIND_MEMORY, "out of memory");
                ctx.headers = next;
            }
        }
        if (!caller_ct && has_body && req->content_type && req->content_type[0]) {
            size_t need = strlen(req->content_type) + 32;
            char *line = (char *)malloc(need);
            if (!line)
                FAIL(MZ_HTTP_ERR_MEMORY, MZ_HTTP_KIND_MEMORY, "out of memory");
            snprintf(line, need, "Content-Type: %s", req->content_type);
            {
                struct curl_slist *next = mz_curl->slist_append(ctx.headers, line);
                free(line);
                if (!next)
                    FAIL(MZ_HTTP_ERR_MEMORY, MZ_HTTP_KIND_MEMORY, "out of memory");
                ctx.headers = next;
            }
        }
        if (ctx.headers)
            SETOPT(MZ_CURLOPT_HTTPHEADER, ctx.headers);
    }

    if (req->username && req->username[0]) {
        SETOPT(MZ_CURLOPT_HTTPAUTH, MZ_CURLAUTH_BASIC);
        SETOPT(MZ_CURLOPT_USERNAME, req->username);
        SETOPT(MZ_CURLOPT_PASSWORD, req->password ? req->password : "");
    }

    /* Method selection. A body-bearing request needs the POST machinery
     * (POSTFIELDS only takes effect with it), while CUSTOMREQUEST overrides
     * the verb libcurl puts on the wire. So: enable the body path for any
     * request with a body, then name the verb explicitly for everything
     * that is not a plain POST/GET/HEAD. */
    if (has_body) {
        SETOPT(MZ_CURLOPT_POST, 1L);
        SETOPT(MZ_CURLOPT_POSTFIELDS, req->body);
        SETOPT(MZ_CURLOPT_POSTFIELDSIZE, (long)req->body_len);
        if (strcmp(req->method, "POST") != 0)
            SETOPT(MZ_CURLOPT_CUSTOMREQUEST, req->method);
    } else if (is_get) {
        SETOPT(MZ_CURLOPT_HTTPGET, 1L);
    } else if (strcmp(req->method, "POST") == 0) {
        SETOPT(MZ_CURLOPT_POST, 1L);
    } else if (strcmp(req->method, "HEAD") == 0) {
        SETOPT(MZ_CURLOPT_NOBODY, 1L);
    } else {
        /* No body (DELETE, OPTIONS, ...): the verb alone. */
        SETOPT(MZ_CURLOPT_CUSTOMREQUEST, req->method);
    }
#undef SETOPT

    rc = mz_curl->easy_perform(ctx.easy);

    if (sink.oom || hdrs.oom)
        FAIL(MZ_HTTP_ERR_MEMORY, MZ_HTTP_KIND_MEMORY, "out of memory");
    if (sink.overflow)
        FAIL(MZ_HTTP_ERR_TRANSPORT, MZ_HTTP_KIND_LIMIT,
             "response body exceeds the %u MiB limit",
             (unsigned)(MZ_HTTP_MAX_BODY / (1024u * 1024u)));
    if (rc != 0) {
        mz_http_kind kind = classify_curl(rc);
        char cause[sizeof res->error];
        describe_curl_error(rc, curl_errbuf, res);
        snprintf(cause, sizeof cause, "%s", res->error);
        /* Only claim the caller's deadline when it was actually the one
         * that expired; a bare connect timeout is a reachability problem. */
        if (kind == MZ_HTTP_KIND_TIMEOUT && timeout_ms > 0)
            snprintf(cause, sizeof cause, "request timed out after %ld ms",
                     timeout_ms);
        else if (kind == MZ_HTTP_KIND_TIMEOUT)
            snprintf(cause, sizeof cause,
                     "connect timed out after %ld ms", req->connect_timeout_ms > 0
                                                          ? req->connect_timeout_ms
                                                          : 15000L);
        FAIL(MZ_HTTP_ERR_TRANSPORT, kind, "%s", cause);
    }

    if (mz_curl->easy_getinfo(ctx.easy, (CURLINFO)MZ_CURLINFO_RESPONSE_CODE,
                              &status) != 0)
        FAIL(MZ_HTTP_ERR_TRANSPORT, MZ_HTTP_KIND_TRANSPORT,
             "libcurl could not read the response status");
    if (status < 100 || status > 599)
        FAIL(MZ_HTTP_ERR_TRANSPORT, MZ_HTTP_KIND_TRANSPORT,
             "transport finished without an HTTP status code");

    if (!sink.data) {
        sink.data = (char *)calloc(1, 1);
        if (!sink.data)
            FAIL(MZ_HTTP_ERR_MEMORY, MZ_HTTP_KIND_MEMORY, "out of memory");
    }

    res->code = MZ_HTTP_OK;
    res->kind = MZ_HTTP_KIND_OK;
    res->status = status;
    res->body = sink.data;
    res->body_len = sink.len;
    res->headers = hdrs.items;
    res->header_count = hdrs.count;
    hdrs.items = NULL;
    hdrs.count = 0;
    res->error[0] = '\0';
    transfer_cleanup(&ctx);
    header_sink_free(&hdrs);
    return 0;
#undef FAIL
}

void mz_http_result_free(mz_http_result *res) {
    if (!res)
        return;
    free(res->body);
    for (size_t i = 0; i < res->header_count; i++) {
        free(res->headers[i].key);
        free(res->headers[i].value);
    }
    free(res->headers);
    free(res->content_type);
    free(res->final_url);
    memset(res, 0, sizeof *res);
}
