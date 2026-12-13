/*
 * mz_http.h — native HTTP client core for the mz_http MZX binary module.
 *
 * The core is deliberately framework-free: a C11 HTTP/1.1 client on top of
 * libcurl (the same TLS/HTTP transport family Mozhi's built-in http module
 * uses) plus the validation, header-merging, JSON and description helpers
 * that the Mozhi-facing module exports.
 *
 * Failure convention (mirrors the pure-Mozhi package this module replaces):
 * every fallible function reports a cause through `err` and returns non-zero,
 * or fills a mz_http_result with code != MZ_HTTP_OK. Nothing aborts, nothing
 * exits, and no partial state is returned to the caller.
 */
#ifndef MZ_HTTP_H
#define MZ_HTTP_H

#include <stddef.h>

#include "mzx_abi.h"

/* Size of every fixed error buffer in this API, including the trailing NUL.
 * The Mozhi adapter prefixes causes with "<export>: " before handing them
 * to the caller, so the caller-visible message cap is 287 bytes. */
#define MZ_HTTP_ERROR_CAP 256

/* Hard cap on a response body (64 MiB). A larger body aborts the transfer
 * with a transport error instead of growing without bound. */
#define MZ_HTTP_MAX_BODY (64u * 1024u * 1024u)

/* Hard cap on a serialized request body (8 MiB). */
#define MZ_HTTP_MAX_REQUEST (8u * 1024u * 1024u)

/* Hard cap on request header count (64) and on one header's size (16 KiB),
 * matching the stdlib `http` module's request shape limits. */
#define MZ_HTTP_MAX_HEADERS 64
#define MZ_HTTP_MAX_HEADER_LEN (16u * 1024u)

/* Maximum accepted HTTP method length. */
#define MZ_HTTP_MAX_METHOD 32

/* Redirects followed per request. */
#define MZ_HTTP_MAX_REDIRECTS 10

/* One caller-owned header pair (keys and values are NUL-terminated). */
typedef struct {
    const char *key;
    const char *value;
} mz_http_header;

/* One merged header pair allocated by mz_http_merge_headers. */
typedef struct {
    char *key;
    char *value;
} mz_http_header_out;

/* Result classes for one request. */
typedef enum {
    MZ_HTTP_OK = 0,          /* transport succeeded and a status was read */
    MZ_HTTP_ERR_INVALID,     /* invalid argument */
    MZ_HTTP_ERR_URL,         /* URL rejected before any network I/O */
    MZ_HTTP_ERR_TRANSPORT,   /* DNS/TCP/TLS/timeout/aborted transfer */
    MZ_HTTP_ERR_MEMORY       /* allocation failure */
} mz_http_code;

/* Failure classes finer than mz_http_code, for callers that must tell a
 * transport failure apart from a parse failure. MZ_HTTP_KIND_OK is the only
 * value stored when a response arrived and was read successfully. */
typedef enum {
    MZ_HTTP_KIND_OK = 0,
    MZ_HTTP_KIND_INVALID,     /* bad argument: never left the process */
    MZ_HTTP_KIND_URL,         /* URL rejected before any network I/O */
    MZ_HTTP_KIND_DNS,         /* name resolution failed */
    MZ_HTTP_KIND_CONNECT,     /* TCP connect failed or timed out */
    MZ_HTTP_KIND_TLS,         /* handshake or certificate verification */
    MZ_HTTP_KIND_TIMEOUT,     /* transfer exceeded the caller's timeout */
    MZ_HTTP_KIND_TRANSPORT,   /* other network failure / aborted transfer */
    MZ_HTTP_KIND_LIMIT,       /* body exceeded a documented cap */
    MZ_HTTP_KIND_MEMORY       /* allocation failure */
} mz_http_kind;

typedef struct {
    mz_http_code code;                /* result class                     */
    mz_http_kind kind;                /* failure class detail             */
    long status;                      /* HTTP status, 0 when none arrived */
    char error[MZ_HTTP_ERROR_CAP];    /* cause when code != MZ_HTTP_OK    */
    char *body;                       /* NUL-terminated response body     */
    size_t body_len;                  /* body length in bytes             */
    mz_http_header_out *headers;      /* response headers, lowercased     */
    size_t header_count;
    char *content_type;               /* Content-Type, or NULL            */
    char *final_url;                  /* URL after redirects, or NULL     */
} mz_http_result;

/*
 * Which HTTP version a request prefers.
 *
 * AUTO is the default and is what almost every caller wants: libcurl
 * negotiates HTTP/2 via ALPN on TLS and stays on HTTP/1.1 for cleartext
 * origins, which is the only safe choice there (h2c needs an upgrade dance or
 * out-of-band knowledge).
 *
 * H2_PRIOR_KNOWLEDGE forces cleartext HTTP/2. Only set it for a server that
 * speaks h2c directly: against an HTTP/1.1 server the request fails, because
 * there is no downgrade once the connection preface is sent.
 */
typedef enum {
    MZ_HTTP_VERSION_AUTO = 0,        /* negotiate: h2 over TLS, 1.1 cleartext */
    MZ_HTTP_VERSION_1_1,             /* force HTTP/1.1                        */
    MZ_HTTP_VERSION_2_TLS,           /* HTTP/2 over TLS, 1.1 over cleartext   */
    MZ_HTTP_VERSION_2_PRIOR_KNOWLEDGE /* cleartext HTTP/2, no negotiation      */
} mz_http_version;

/* One request. Zero-initialise it and fill what differs from the defaults;
 * mz_http_perform follows this struct so adding a field never breaks the
 * transport signature. */
typedef struct {
    const char *method;               /* "GET", "POST", ... or a custom token */
    const char *url;
    const char *body;                 /* may be NULL                      */
    size_t body_len;
    const char *content_type;         /* may be NULL                      */
    const mz_http_header *headers;    /* extra request headers, may be NULL */
    size_t header_count;
    long timeout_ms;                  /* 0 = no overall timeout (connect-only) */
    long connect_timeout_ms;          /* 0 = 15 s default                 */
    const char *user_agent;           /* may be NULL                      */
    const char *username;             /* may be NULL                      */
    const char *password;             /* may be NULL                      */
    int follow_redirects;             /* 1 = follow (default when zero-init?) */
    long max_redirects;               /* 0 = MZ_HTTP_MAX_REDIRECTS        */
    int verify_tls;                   /* 0 = skip verification (opt-in, insecure) */
    /* Path to a PEM CA bundle (may be NULL). Lets callers trust a private CA
     * (local TLS test servers, internal services) without touching the
     * system trust store; meaningful only while verify_tls is on. */
    const char *ca_info;
    int want_headers;                 /* 1 = collect response headers     */
    /* HTTP version preference, from mz_http_version. MZ_HTTP_VERSION_AUTO (the
     * zero value) negotiates: HTTP/2 over TLS, HTTP/1.1 over cleartext. */
    mz_http_version http_version;
} mz_http_request;

/* ------------------------------------------------------------------ */
/* Validation helpers (no network, no allocation on the failure path)  */
/* ------------------------------------------------------------------ */

/* Validates an absolute http:// or https:// URL: printable-ASCII only,
 * non-empty authority, valid host/port syntax, no spaces or controls.
 * Returns 0 when valid; otherwise -1 with a cause in err. */
int mz_http_url_valid(const char *url, char *err, size_t errcap);

/* Validates a method: non-empty, ASCII letters only, at most
 * MZ_HTTP_MAX_METHOD characters. Uppercases it into out (capacity cap).
 * Returns 0 on success; otherwise -1 with a cause in err. */
int mz_http_method_upper(const char *method, char *out, size_t cap,
                         char *err, size_t errcap);

/* Lowercases header keys (ASCII), rejects empty keys, and lets `extra`
 * override `base` while keeping the first position of a duplicated key.
 * On success stores a malloc'd array (release with mz_http_headers_free)
 * and returns 0; otherwise -1 with a cause in err. */
int mz_http_merge_headers(const mz_http_header *base, size_t base_count,
                          const mz_http_header *extra, size_t extra_count,
                          mz_http_header_out **out, size_t *out_count,
                          char *err, size_t errcap);

/* Releases an array returned by mz_http_merge_headers. */
void mz_http_headers_free(mz_http_header_out *headers, size_t count);

/* ------------------------------------------------------------------ */
/* Transport                                                           */
/* ------------------------------------------------------------------ */

/* Performs one request described by `req`. Policy: http/https only, TLS
 * verification on unless req->verify_tls is explicitly 0, redirects followed
 * only when req->follow_redirects is non-zero (capped by req->max_redirects).
 * Returns 0 when a response arrived and fills res (call
 * mz_http_result_free); -1 on a rejected URL or transport/allocation failure,
 * also described in res, with res->kind saying which class failed. */
int mz_http_perform(const mz_http_request *req, mz_http_result *res);

/* ------------------------------------------------------------------ */
/* Asynchronous transfers (driven by the futures engine)                */
/* ------------------------------------------------------------------ */

/* Opaque async transfer: one request queued on a libcurl multi handle.
 * Ownership is explicit: mz_http_xfer_new builds it, the engine adds it to
 * a multi handle, and mz_http_xfer_free releases it once libcurl has
 * reported the transfer done. */
typedef struct mz_http_xfer mz_http_xfer;

/*
 * Streaming: called with each body chunk as it arrives from the socket,
 * before the chunk is appended to the buffered body.
 *
 * The callback runs on whichever thread drives the transfer, so it must be
 * quick and must not block. Returning 0 aborts the transfer; `received` is the
 * cumulative byte count and `len` is this chunk. It must not free or touch the
 * transfer it belongs to.
 */
typedef int (*mz_http_chunk_fn)(void *ctx, const char *data, size_t len,
                                long long received);

/* Builds a transfer for `req`. The request struct must stay valid for the
 * lifetime of the transfer (the engine copies it). Returns NULL on a
 * rejected URL, an unsupported option or allocation failure with a cause in
 * `err`. */
mz_http_xfer *mz_http_xfer_new(const mz_http_request *req, char *err,
                               size_t errcap);

/* The libcurl easy handle to add to a multi handle. */
void *mz_http_xfer_easy(mz_http_xfer *x);

/* Turns a finished transfer into a result. curl_rc is the CURLcode libcurl
 * reported for it. Returns 0 and fills `out` (release with
 * mz_http_result_free), or -1 on a transport failure also described in
 * `out`. `x` is not freed here. */
int mz_http_xfer_finish(mz_http_xfer *x, int curl_rc, mz_http_result *out);

/* Installs a streaming callback that sees body bytes as they arrive. With no
 * callback the body is only buffered, as before. The body is still buffered
 * when a callback is set (so a caller can stream and keep the result); use a
 * callback that returns 0 to stop early. Call before submitting the transfer,
 * and keep `ctx` alive until the transfer is released. */
void mz_http_xfer_set_chunk_cb(mz_http_xfer *x, mz_http_chunk_fn fn,
                               void *ctx);

/* Releases a transfer. Removing the easy handle from its multi handle is
 * the caller's job (libcurl requires it before cleanup). */
void mz_http_xfer_free(mz_http_xfer *x);

/* Runs a transfer to completion on a private multi handle (blocking; used by
 * the download path so a large body cannot stall the shared event loop). */
int mz_http_xfer_perform_blocking(mz_http_xfer *x, mz_http_result *out);

/* Stable machine-readable name for a failure class ("dns", "timeout", ...). */
const char *mz_http_kind_str(mz_http_kind kind);

/* Releases the body, headers and derived strings of a result and zeroes it. */
void mz_http_result_free(mz_http_result *res);

/* ------------------------------------------------------------------ */
/* JSON                                                                */
/* ------------------------------------------------------------------ */

/* Parses a complete JSON document into a module-owned value tree (free it
 * with mz_value_free). Strict RFC 8259 grammar; a 200-level nesting cap;
 * duplicate object keys keep the first position and the last value.
 * Non-finite numbers are rejected. Returns 0 on success; otherwise -1 with
 * "at byte N: <cause>" in err. */
int mz_http_json_parse(const char *text, size_t len, mz_value **out,
                       char *err, size_t errcap);

/* Serializes a value tree as compact JSON (insertion-ordered object keys)
 * into a malloc'd NUL-terminated buffer. Returns 0 on success; otherwise -1
 * with a cause in err (unsupported value type, non-finite float, or a body
 * above MZ_HTTP_MAX_REQUEST). */
int mz_http_json_serialize(const mz_value *value, char **out, size_t *len,
                           char *err, size_t errcap);

/* ------------------------------------------------------------------ */
/* Response description                                                */
/* ------------------------------------------------------------------ */

/* Renders "HTTP <status> <label>; headers: <n|none>; body: <n> chars|none".
 * status must be 100..599. has_headers/has_body select "none" for absent
 * maps/strings. Returns 0 on success; otherwise -1 with a cause in err. */
int mz_http_describe(int has_status, long status,
                     int has_headers, size_t headers,
                     int has_body, size_t body_len,
                     char *out, size_t cap, char *err, size_t errcap);

#endif /* MZ_HTTP_H */
