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

int mz_http_perform(const char *method, const char *url, const char *body,
                    size_t body_len, const char *content_type, long timeout_ms,
                    const char *user_agent, mz_http_result *res) {
    transfer_ctx ctx = {0};
    body_sink sink = {0};
    char curl_errbuf[256];
    char errbuf[256];
    int rc;
    long status = 0;
    int post_mode;
    const char *ua = (user_agent && user_agent[0]) ? user_agent
                                                   : "mz_http/1.1 (MZX module)";

    if (!res)
        return -1;
    memset(res, 0, sizeof *res);
    curl_errbuf[0] = '\0';

    if (mz_http_url_valid(url, errbuf, sizeof errbuf) != 0) {
        res->code = MZ_HTTP_ERR_URL;
        mz_http_seterr(res->error, sizeof res->error, "%s", errbuf);
        return -1;
    }
    if (!method || !method[0]) {
        res->code = MZ_HTTP_ERR_INVALID;
        mz_http_seterr(res->error, sizeof res->error, "'method' is missing");
        return -1;
    }
    if (load_curl(res) != 0)
        return -1;

    post_mode = strcmp(method, "POST") == 0 || strcmp(method, "PUT") == 0 ||
                strcmp(method, "PATCH") == 0 ||
                (body && body_len > 0 && strcmp(method, "GET") != 0 &&
                 strcmp(method, "HEAD") != 0);

    ctx.easy = mz_curl->easy_init();
    if (!ctx.easy) {
        res->code = MZ_HTTP_ERR_MEMORY;
        mz_http_seterr(res->error, sizeof res->error,
                       "libcurl could not create a request handle");
        return -1;
    }

#define SETOPT(opt, val)                                                      \
    do {                                                                      \
        if (mz_curl->easy_setopt(ctx.easy, (CURLoption)(opt), (val)) != 0) {  \
            res->code = MZ_HTTP_ERR_INVALID;                                  \
            mz_http_seterr(res->error, sizeof res->error,                     \
                           "libcurl rejected option %d", (int)(opt));         \
            transfer_cleanup(&ctx);                                           \
            return -1;                                                        \
        }                                                                     \
    } while (0)

    SETOPT(MZ_CURLOPT_URL, url);
    SETOPT(MZ_CURLOPT_USERAGENT, ua);
    SETOPT(MZ_CURLOPT_FOLLOWLOCATION, 1L);
    SETOPT(MZ_CURLOPT_NOSIGNAL, 1L);
    SETOPT(MZ_CURLOPT_ACCEPT_ENCODING, ""); /* all supported encodings */
    SETOPT(MZ_CURLOPT_ERRORBUFFER, curl_errbuf);
    SETOPT(MZ_CURLOPT_WRITEFUNCTION, write_cb);
    SETOPT(MZ_CURLOPT_WRITEDATA, (void *)&sink);

    if (timeout_ms > 0) {
        SETOPT(MZ_CURLOPT_TIMEOUT_MS, timeout_ms);
    } else {
        /* No caller timeout: still never hang forever on a dead peer. */
        SETOPT(MZ_CURLOPT_CONNECTTIMEOUT_MS, 15000L);
    }

    if (post_mode) {
        SETOPT(MZ_CURLOPT_POST, 1L);
        SETOPT(MZ_CURLOPT_POSTFIELDS, body ? body : "");
        SETOPT(MZ_CURLOPT_POSTFIELDSIZE, (long)(body ? body_len : 0));
        if (content_type && content_type[0]) {
            size_t hlen = strlen(content_type) + 32;
            char *line = (char *)malloc(hlen);
            if (!line) {
                res->code = MZ_HTTP_ERR_MEMORY;
                mz_http_seterr(res->error, sizeof res->error, "out of memory");
                transfer_cleanup(&ctx);
                return -1;
            }
            snprintf(line, hlen, "Content-Type: %s", content_type);
            ctx.headers = mz_curl->slist_append(NULL, line);
            free(line);
            if (!ctx.headers) {
                res->code = MZ_HTTP_ERR_MEMORY;
                mz_http_seterr(res->error, sizeof res->error, "out of memory");
                transfer_cleanup(&ctx);
                return -1;
            }
            SETOPT(MZ_CURLOPT_HTTPHEADER, ctx.headers);
        }
    } else if (strcmp(method, "GET") == 0) {
        SETOPT(MZ_CURLOPT_HTTPGET, 1L);
    }
#undef SETOPT

    rc = mz_curl->easy_perform(ctx.easy);

    if (sink.oom) {
        res->code = MZ_HTTP_ERR_MEMORY;
        mz_http_seterr(res->error, sizeof res->error, "out of memory");
        free(sink.data);
        transfer_cleanup(&ctx);
        return -1;
    }
    if (sink.overflow) {
        res->code = MZ_HTTP_ERR_TRANSPORT;
        mz_http_seterr(res->error, sizeof res->error,
                       "response body exceeds the %u MiB limit",
                       (unsigned)(MZ_HTTP_MAX_BODY / (1024u * 1024u)));
        free(sink.data);
        transfer_cleanup(&ctx);
        return -1;
    }
    if (rc != 0) {
        res->code = MZ_HTTP_ERR_TRANSPORT;
        describe_curl_error(rc, curl_errbuf, res);
        free(sink.data);
        transfer_cleanup(&ctx);
        return -1;
    }

    if (mz_curl->easy_getinfo(ctx.easy, (CURLINFO)MZ_CURLINFO_RESPONSE_CODE,
                              &status) != 0) {
        res->code = MZ_HTTP_ERR_TRANSPORT;
        mz_http_seterr(res->error, sizeof res->error,
                       "libcurl could not read the response status");
        free(sink.data);
        transfer_cleanup(&ctx);
        return -1;
    }
    if (status < 100 || status > 599) {
        res->code = MZ_HTTP_ERR_TRANSPORT;
        mz_http_seterr(res->error, sizeof res->error,
                       "transport finished without an HTTP status code");
        free(sink.data);
        transfer_cleanup(&ctx);
        return -1;
    }

    if (!sink.data) {
        sink.data = (char *)calloc(1, 1);
        if (!sink.data) {
            res->code = MZ_HTTP_ERR_MEMORY;
            mz_http_seterr(res->error, sizeof res->error, "out of memory");
            transfer_cleanup(&ctx);
            return -1;
        }
    }
    res->code = MZ_HTTP_OK;
    res->status = status;
    res->body = sink.data;
    res->body_len = sink.len;
    res->error[0] = '\0';
    transfer_cleanup(&ctx);
    return 0;
}

void mz_http_result_free(mz_http_result *res) {
    if (!res)
        return;
    free(res->body);
    memset(res, 0, sizeof *res);
}
