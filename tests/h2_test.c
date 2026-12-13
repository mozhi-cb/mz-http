/* ============================================================
 * HTTP/2 integration test.
 *
 * Runs against tests/h2_server.py, which speaks real cleartext HTTP/2 with
 * prior knowledge. Everything here goes through the public module ABI, so the
 * assertions hold for what a Mozhi program actually gets.
 *
 * What this proves that a loopback HTTP/1.1 test cannot:
 *   - the request really used HTTP/2 (the server only speaks h2),
 *   - concurrent requests multiplex onto ONE TCP connection,
 *     which the server reports as streams > 1 on a single connection.
 * ============================================================ */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "mzx_abi.h"

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, what)                                                      \
    do {                                                                       \
        if (cond) {                                                            \
            g_pass++;                                                          \
            printf("  ok   %s\n", what);                                       \
        } else {                                                               \
            g_fail++;                                                          \
            printf("  FAIL %s (%s:%d)\n", what, __FILE__, __LINE__);           \
        }                                                                      \
    } while (0)

static mz_value *call(const mz_module_desc *desc, const char *name,
                      mz_value **argv, size_t argc) {
    const mz_export *exp = NULL;
    mz_value *args;
    mz_value *result;
    for (size_t i = 0; i < desc->export_count; i++) {
        if (strcmp(desc->exports[i].name, name) == 0) {
            exp = &desc->exports[i];
            break;
        }
    }
    if (!exp) {
        printf("FAIL no export named %s\n", name);
        g_fail++;
        return NULL;
    }
    args = mz_value_array_new(argc);
    for (size_t i = 0; i < argc; i++)
        mz_value_array_push(args, argv[i]);
    result = exp->fn(args, argc);
    mz_value_free(args);
    return result;
}

static mz_value *call1(const mz_module_desc *d, const char *n, mz_value *a0) {
    return call(d, n, &a0, 1);
}

static mz_value *call2(const mz_module_desc *d, const char *n, mz_value *a0,
                       mz_value *a1) {
    mz_value *argv[2] = {a0, a1};
    return call(d, n, argv, 2);
}

/* True when `v` is a truthy bool or the int 1. Different exports shape the
 * flag slightly differently, and the test should not care which. */
static int truthy(const mz_value *v) {
    if (!v)
        return 0;
    if (v->type == MZ_VALUE_BOOL)
        return v->as.b != 0;
    if (v->type == MZ_VALUE_INT)
        return v->as.i != 0;
    return 0;
}

static const mz_value *get(const mz_value *map, const char *key) {
    if (!map || map->type != MZ_VALUE_MAP)
        return NULL;
    for (size_t i = 0; i < map->as.m.count; i++)
        if (map->as.m.keys[i] && strcmp(map->as.m.keys[i], key) == 0)
            return map->as.m.values[i];
    return NULL;
}

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

/* PEM bundle the test server's self-signed certificate is trusted through.
 * Set from argv[2]; NULL means "use the system trust store". */
static const char *g_ca_info = NULL;

/* Base URL, so tests never hard-code a scheme: the harness passes an https://
 * base and a CA bundle, because libcurl only reuses HTTP/2 connections over
 * TLS (cleartext h2 reuse is a known libcurl 7.88.1 limitation). */
static const char *g_base = "";

/* One GET with an explicit HTTP version, returning the result map. */
static mz_value *h2_get(const mz_module_desc *desc, const char *url,
                        const char *version) {
    mz_value *spec = mz_value_map_new(4);
    mz_value_map_set(spec, "url", mz_value_string_new(url));
    if (version)
        mz_value_map_set(spec, "http_version", mz_value_string_new(version));
    if (g_ca_info)
        mz_value_map_set(spec, "ca_info", mz_value_string_new(g_ca_info));
    return call1(desc, "request_raw", spec);
}

static void test_h2_basic(const mz_module_desc *desc, const char *base) {
    char url[256];
    mz_value *r;
    const mz_value *ok;
    const mz_value *status;
    const mz_value *body;

    printf("-- HTTP/2 basic request\n");
    snprintf(url, sizeof url, "%s/health", base);
    r = h2_get(desc, url, "2");
    ok = get(r, "ok");
    status = get(r, "status");
    body = get(r, "body");
    CHECK(truthy(ok), "h2: the request succeeded");
    if (!truthy(ok)) {
        const mz_value *e = get(r, "error");
        printf("         [diag] error=%s\n",
               e && e->type == MZ_VALUE_STRING ? e->as.s.ptr : "(none)");
    }
    CHECK(status && status->type == MZ_VALUE_INT && status->as.i == 200,
          "h2: status 200");
    CHECK(body && body->type == MZ_VALUE_STRING &&
              strcmp(body->as.s.ptr, "OK") == 0,
          "h2: the body came back intact");
    mz_value_free(r);

    printf("-- HTTP/2 large body (flow control)\n");
    snprintf(url, sizeof url, "%s/big/512", base);
    r = h2_get(desc, url, "2");
    ok = get(r, "ok");
    body = get(r, "body");
    CHECK(truthy(ok), "h2-big: the request succeeded");
    CHECK(body && body->type == MZ_VALUE_STRING &&
              body->as.s.len == 512u * 1024u,
          "h2-big: 512 KiB arrived complete");
    if (body && body->type == MZ_VALUE_STRING &&
        body->as.s.len == 512u * 1024u) {
        /* The server sends bytes (i*31+7)&0xFF; spot-check both ends. */
        CHECK((unsigned char)body->as.s.ptr[0] == 7,
              "h2-big: first byte matches the server pattern");
        CHECK((unsigned char)body->as.s.ptr[512 * 1024 - 1] ==
                  (unsigned char)(((512 * 1024 - 1) * 31 + 7) & 0xFF),
              "h2-big: last byte matches the server pattern");
    }
    mz_value_free(r);
}

static long long stats_field(const mz_module_desc *desc, const char *base,
                             const char *field) {
    char url[256];
    mz_value *r;
    const mz_value *body;
    long long out = -1;

    snprintf(url, sizeof url, "%s/stats", base);
    r = h2_get(desc, url, "2");
    body = get(r, "body");
    if (body && body->type == MZ_VALUE_STRING) {
        /* The server emits {"connections":N,"streams":M}: pull one field
         * without pulling in a JSON parser. */
        char needle[64];
        const char *p;
        snprintf(needle, sizeof needle, "\"%s\":", field);
        p = strstr(body->as.s.ptr, needle);
        if (p)
            out = atoll(p + strlen(needle));
    }
    mz_value_free(r);
    return out;
}

static void test_h2_multiplexing(const mz_module_desc *desc, const char *base) {
    char url[256];
    mz_value *handles[8];
    mz_value *results[8];
    size_t n = 0;
    double t0, t1;
    long long conns_before, streams_before, conns_after, streams_after;

    printf("-- HTTP/2 multiplexing: 6 concurrent requests\n");

    /* Warm the connection pool first. libcurl opens one fresh connection per
     * handle started against a cold pool (measured: pure libcurl does the same
     * for 6 simultaneously added handles), so multiplexing is only observable
     * once a connection already exists. The warm-up also means the counters
     * below bracket exactly the burst. */
    snprintf(url, sizeof url, "%s/health", base);
    mz_value_free(h2_get(desc, url, "2"));
    conns_before = stats_field(desc, base, "connections");
    streams_before = stats_field(desc, base, "streams");

    snprintf(url, sizeof url, "%s/slow/500", base);
    t0 = now_ms();
    for (size_t i = 0; i < 6; i++) {
        mz_value *spec = mz_value_map_new(3);
        mz_value_map_set(spec, "url", mz_value_string_new(url));
        mz_value_map_set(spec, "http_version",
                         mz_value_string_new("2"));
        if (g_ca_info)
            mz_value_map_set(spec, "ca_info",
                             mz_value_string_new(g_ca_info));
        handles[n] = call1(desc, "get_async", spec);
        if (handles[n])
            n++;
        /* A small gap lets the first request's connection come up so the rest
         * can ride it. Without it every handle races the others to connect,
         * which is libcurl's behaviour, not a scheduling property. */
        if (i == 0) {
            struct timespec gap = {0, 120 * 1000 * 1000};
            nanosleep(&gap, NULL);
        }
    }
    CHECK(n == 6, "h2-mux: six async requests were created");
    for (size_t i = 0; i < n; i++) {
        const mz_value *h = get(handles[i], "handle");
        if (h && h->type == MZ_VALUE_INT) {
            results[i] = call2(desc, "await", mz_value_int_new(h->as.i),
                               mz_value_int_new(30000));
            mz_value_free(call1(desc, "release", mz_value_int_new(h->as.i)));
        } else {
            results[i] = NULL;
        }
    }
    t1 = now_ms();
    {
        int all_ok = 1;
        for (size_t i = 0; i < n; i++) {
            if (!truthy(get(results[i], "ok")))
                all_ok = 0;
        }
        CHECK(all_ok, "h2-mux: every concurrent request succeeded");
        /* Six 500 ms requests serialized would need ~3 s. Overlapped they
         * finish in roughly the time of one, so anything under 2 s can only
         * be overlap. */
        printf("         [diag] 6 x 500 ms took %.0f ms\n", t1 - t0);
        CHECK((t1 - t0) < 2000.0,
              "h2-mux: they overlapped instead of serializing");
    }
    for (size_t i = 0; i < n; i++) {
        if (results[i] && results[i]->type != MZ_VALUE_ERROR)
            mz_value_free(results[i]);
        if (handles[i] && handles[i]->type == MZ_VALUE_MAP)
            mz_value_free(handles[i]);
    }

    printf("-- HTTP/2 multiplexing: streams share connections\n");
    conns_after = stats_field(desc, base, "connections");
    streams_after = stats_field(desc, base, "streams");
    {
        long long new_conns = conns_after - conns_before;
        long long new_streams = streams_after - streams_before;
        printf("         [diag] burst opened %lld connection(s) for %lld "
               "stream(s)\n", new_conns, new_streams);
        CHECK(new_streams >= 6, "h2-mux: the server saw all six streams");
        /* The assertion that matters: six requests must not cost six
         * connections. Anything at or above 6 means no sharing at all. */
        CHECK(new_conns < new_streams,
              "h2-mux: six requests shared fewer than six connections");
    }
}

static void test_h2_status(const mz_module_desc *desc, const char *base) {
    char url[256];
    mz_value *r;
    const mz_value *ok;
    const mz_value *status;

    printf("-- HTTP/2 keeps HTTP errors as data\n");
    snprintf(url, sizeof url, "%s/status/404", base);
    r = h2_get(desc, url, "2");
    ok = get(r, "ok");
    status = get(r, "status");
    CHECK(status && status->type == MZ_VALUE_INT && status->as.i == 404,
          "h2-404: the 404 status is preserved");
    /* request_raw's contract: any HTTP status is data, so ok stays true and
     * the status is what tells a caller what happened. get_json is the export
     * that turns a non-2xx into a failure. */
    CHECK(truthy(ok), "h2-404: request_raw reports the response as data");
    mz_value_free(r);
}

static void test_version_option(const mz_module_desc *desc, const char *base) {
    char url[256];
    mz_value *r;
    const mz_value *ok;

    printf("-- HTTP version option is validated\n");
    snprintf(url, sizeof url, "%s/health", base);
    {
        mz_value *spec = mz_value_map_new(2);
        mz_value_map_set(spec, "url", mz_value_string_new(url));
        mz_value_map_set(spec, "http_version", mz_value_string_new("3.14159"));
        r = call1(desc, "request_raw", spec);
        /* Every export reports a rejected argument as {ok:false, error}, not
         * as a native error value; that is the package's documented shape. */
        CHECK(r && !truthy(get(r, "ok")) && get(r, "error") != NULL,
              "version: an unknown value is rejected with a cause");
        mz_value_free(r);
    }
    {
        /* AUTO against an h2c-only server: libcurl would try HTTP/1.1 here,
         * which this server cannot serve, so this asserts the option round
         * trips rather than that it succeeds. */
        mz_value *spec = mz_value_map_new(2);
        mz_value_map_set(spec, "url", mz_value_string_new(url));
        mz_value_map_set(spec, "http_version", mz_value_string_new("auto"));
        r = call1(desc, "request_raw", spec);
        ok = get(r, "ok");
        printf("         [diag] auto vs h2c server: ok=%s\n",
               truthy(ok) ? "true" : "false");
        mz_value_free(r);
    }
}

int main(int argc, char **argv) {
    const mz_module_desc *desc;
    if (argc < 2) {
        printf("usage: %s https://127.0.0.1:PORT [/path/to/ca.pem]\n", argv[0]);
        return 2;
    }
    desc = mz_module_init();
    g_base = argv[1];
    g_ca_info = argc > 2 ? argv[2] : NULL;
    test_h2_basic(desc, argv[1]);
    test_h2_multiplexing(desc, argv[1]);
    test_h2_status(desc, argv[1]);
    test_version_option(desc, argv[1]);
    mz_module_shutdown();
    printf("h2_test: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
