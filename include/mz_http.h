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

/* Result classes for one request. */
typedef enum {
    MZ_HTTP_OK = 0,          /* transport succeeded and a status was read */
    MZ_HTTP_ERR_INVALID,     /* invalid argument */
    MZ_HTTP_ERR_URL,         /* URL rejected before any network I/O */
    MZ_HTTP_ERR_TRANSPORT,   /* DNS/TCP/TLS/timeout/aborted transfer */
    MZ_HTTP_ERR_MEMORY       /* allocation failure */
} mz_http_code;

typedef struct {
    mz_http_code code;                /* result class                     */
    long status;                      /* HTTP status, 0 when none arrived */
    char error[MZ_HTTP_ERROR_CAP];    /* cause when code != MZ_HTTP_OK    */
    char *body;                       /* NUL-terminated response body     */
    size_t body_len;                  /* body length in bytes             */
} mz_http_result;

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

/* Performs one HTTP request with redirects (max 10), TLS verification on,
 * HTTP/HTTPS only, and `body` sent for POST (body_len may be 0). A positive
 * timeout_ms bounds the whole transfer; otherwise only the connect phase is
 * bounded (15 s). `content_type` may be NULL. `user_agent` may be NULL.
 * Returns 0 when a response arrived and fills res (call
 * mz_http_result_free); -1 on a rejected URL or transport/allocation
 * failure, also described in res. */
int mz_http_perform(const char *method, const char *url,
                    const char *body, size_t body_len,
                    const char *content_type, long timeout_ms,
                    const char *user_agent, mz_http_result *res);

/* Releases the body of a result and zeroes it. */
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
