/*
 * module_test.c — exercises the MZX ABI adapter exactly as a Mozhi runtime
 * does: through mz_module_init() and the exported functions, with arguments
 * passed as an MZ_VALUE_ARRAY root and results read back from the value tree.
 *
 * The assertions mirror tests/mz_http.test.mz (the pure-Mozhi suite) so the
 * binary module is held to the same observable contract: identical result
 * shapes, identical defaults, identical failure causes.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mz_http.h"
#include "mzx_abi.h"

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, what)                                                     \
    do {                                                                      \
        if (cond) {                                                           \
            g_pass++;                                                         \
        } else {                                                              \
            g_fail++;                                                         \
            printf("FAIL: %s (%s:%d)\n", what, __FILE__, __LINE__);           \
        }                                                                     \
    } while (0)

/* ---- ABI plumbing --------------------------------------------------- */

static const mz_export *find_export(const mz_module_desc *desc, const char *name) {
    for (size_t i = 0; i < desc->export_count; i++) {
        if (strcmp(desc->exports[i].name, name) == 0)
            return &desc->exports[i];
    }
    return NULL;
}

/* Calls an export with `argc` pre-built arguments. Returns the module's
 * value; call mz_value_free on it. */
static mz_value *call(const mz_module_desc *desc, const char *name,
                      mz_value **argv, size_t argc) {
    const mz_export *exp = find_export(desc, name);
    mz_value *args;
    mz_value *result;
    if (!exp) {
        g_fail++;
        printf("FAIL: export %s is missing\n", name);
        return NULL;
    }
    args = mz_value_array_new(argc);
    for (size_t i = 0; i < argc; i++)
        mz_value_array_push(args, argv[i]);
    result = exp->fn(args, argc);
    mz_value_free(args);
    return result;
}

static mz_value *call1(const mz_module_desc *desc, const char *name,
                       mz_value *a0) {
    return call(desc, name, &a0, 1);
}

static mz_value *call2(const mz_module_desc *desc, const char *name, mz_value *a0,
                       mz_value *a1) {
    mz_value *argv[2] = {a0, a1};
    return call(desc, name, argv, 2);
}

/* ---- result readers -------------------------------------------------- */

static const mz_value *get(const mz_value *map, const char *key) {
    if (!map || map->type != MZ_VALUE_MAP)
        return NULL;
    for (size_t i = 0; i < map->as.m.count; i++) {
        if (map->as.m.keys[i] && strcmp(map->as.m.keys[i], key) == 0)
            return map->as.m.values[i];
    }
    return NULL;
}

static int is_ok(const mz_value *map) {
    const mz_value *ok = get(map, "ok");
    return ok && ok->type == MZ_VALUE_BOOL && ok->as.b;
}

static int is_failed(const mz_value *map) {
    const mz_value *ok = get(map, "ok");
    const mz_value *err = get(map, "error");
    return ok && ok->type == MZ_VALUE_BOOL && !ok->as.b && err &&
           err->type == MZ_VALUE_STRING;
}

/* Builds a map from a NULL-terminated list of (key, mz_value*) pairs. */
static mz_value *make_map(const char *k1, mz_value *v1, const char *k2,
                          mz_value *v2, const char *k3, mz_value *v3) {
    mz_value *map = mz_value_map_new(3);
    if (k1 && v1) mz_value_map_set(map, k1, v1);
    if (k2 && v2) mz_value_map_set(map, k2, v2);
    if (k3 && v3) mz_value_map_set(map, k3, v3);
    return map;
}

/* ---- descriptor ------------------------------------------------------ */

static void test_descriptor(const mz_module_desc *desc) {
    CHECK(desc != NULL, "descriptor is returned");
    if (!desc)
        return;
    CHECK(strcmp(desc->name, "mz-http") == 0,
          "identity: descriptor name matches [package] name");
    CHECK(strcmp(desc->version, "2.1.0") == 0, "identity: version is 2.1.0");
    CHECK(desc->abi == MZX_ABI_VERSION, "identity: reports ABI 1");
    CHECK(desc->export_count == 33, "exports: 33 functions (sync + futures)");
    CHECK(mz_module_init2(NULL) == desc, "init2 falls back to the v1 descriptor");
    CHECK(mz_module_capabilities() == 0, "capabilities: no callbacks claimed");

    {
        struct { const char *name; int arity; } want[] = {
            {"version", 0},        {"get_json", 1},        {"post_json", 2},
            {"request", 1},        {"status_ok", 1},      {"merge_headers", 2},
            {"build_request", 1},  {"is_redirect", 1},    {"is_client_error", 1},
            {"is_server_error", 1},{"describe_response", 1},{"json_query", 1},
            {"json_stringify", 1}, {"put_json", 2},      {"patch_json", 2},
            {"delete", 1},         {"request_raw", 1},
            /* futures: handles in, handles out */
            {"get_async", 1},      {"post_async", 1},   {"put_async", 1},
            {"patch_async", 1},    {"delete_async", 1}, {"request_async", 1},
            {"download_async", 2}, {"await", 1},        {"then", 2},
            {"catch", 2},          {"cancel", 1},       {"release", 1},
            {"all", 1},            {"race", 1},         {"any", 1},
            {"all_settled", 1},
        };
        for (size_t i = 0; i < sizeof want / sizeof want[0]; i++) {
            const mz_export *exp = find_export(desc, want[i].name);
            char label[96];
            snprintf(label, sizeof label, "exports: %s has arity %d",
                     want[i].name, want[i].arity);
            CHECK(exp && exp->arity == want[i].arity && exp->fn, label);
        }
    }
}

/* ---- version / predicates ------------------------------------------- */

static void test_version(const mz_module_desc *desc) {
    mz_value *v = call(desc, "version", NULL, 0);
    CHECK(v && v->type == MZ_VALUE_STRING &&
              strncmp(v->as.s.ptr, "mz-http 2.1.0", 13) == 0,
          "version: reports mz-http 2.1.0");
    mz_value_free(v);
}

static int predicate(const mz_module_desc *desc, const char *name, mz_value *arg) {
    mz_value *v = call1(desc, name, arg);
    int out = v && v->type == MZ_VALUE_BOOL ? v->as.b : -1;
    mz_value_free(v);
    return out;
}

static void test_predicates(const mz_module_desc *desc) {
    CHECK(predicate(desc, "status_ok", mz_value_int_new(200)) == 1, "status_ok: 200");
    CHECK(predicate(desc, "status_ok", mz_value_int_new(299)) == 1, "status_ok: 299");
    CHECK(predicate(desc, "status_ok", mz_value_int_new(199)) == 0, "status_ok: 199");
    CHECK(predicate(desc, "status_ok", mz_value_int_new(300)) == 0, "status_ok: 300");
    CHECK(predicate(desc, "status_ok", mz_value_string_new("200")) == 0,
          "status_ok: non-int is false, not an error");

    CHECK(predicate(desc, "is_redirect", mz_value_int_new(301)) == 1, "is_redirect: 301");
    CHECK(predicate(desc, "is_redirect", mz_value_int_new(307)) == 1, "is_redirect: 307");
    CHECK(predicate(desc, "is_redirect", mz_value_int_new(200)) == 0, "is_redirect: 200");

    CHECK(predicate(desc, "is_client_error", mz_value_int_new(404)) == 1,
          "is_client_error: 404");
    CHECK(predicate(desc, "is_client_error", mz_value_int_new(499)) == 1,
          "is_client_error: 499");
    CHECK(predicate(desc, "is_client_error", mz_value_int_new(399)) == 0,
          "is_client_error: 399");
    CHECK(predicate(desc, "is_client_error", mz_value_int_new(500)) == 0,
          "is_client_error: 500");

    CHECK(predicate(desc, "is_server_error", mz_value_int_new(500)) == 1,
          "is_server_error: 500");
    CHECK(predicate(desc, "is_server_error", mz_value_int_new(503)) == 1,
          "is_server_error: 503");
    CHECK(predicate(desc, "is_server_error", mz_value_int_new(499)) == 0,
          "is_server_error: 499");
    CHECK(predicate(desc, "is_server_error", mz_value_string_new("x")) == 0,
          "is_server_error: non-int is false");
}

/* ---- build_request --------------------------------------------------- */

static void test_build_request(const mz_module_desc *desc) {
    mz_value *spec = make_map("url", mz_value_string_new("https://api.example.com/v1"),
                              NULL, NULL, NULL, NULL);
    mz_value *r = call1(desc, "build_request", spec);

    CHECK(is_ok(r), "build_request: accepts a minimal spec");
    {
        const mz_value *m = get(r, "method");
        const mz_value *b = get(r, "body");
        const mz_value *h = get(r, "headers");
        CHECK(m && m->type == MZ_VALUE_STRING && !strcmp(m->as.s.ptr, "GET"),
              "build_request: defaults the method to GET");
        CHECK(b && b->type == MZ_VALUE_STRING && b->as.s.len == 0,
              "build_request: defaults the body to an empty string");
        CHECK(h && h->type == MZ_VALUE_MAP && h->as.m.count == 0,
              "build_request: defaults headers to an empty map");
    }
    mz_value_free(r);

    spec = make_map("url", mz_value_string_new("http://h:8080/p"),
                    "method", mz_value_string_new("post"),
                    "headers", make_map("X-Token", mz_value_string_new("abc"),
                                        NULL, NULL, NULL, NULL));
    mz_value_map_set(spec, "body", mz_value_string_new("hi"));
    r = call1(desc, "build_request", spec);
    CHECK(is_ok(r), "build_request: accepts a full spec");
    {
        const mz_value *m = get(r, "method");
        const mz_value *h = get(r, "headers");
        CHECK(m && !strcmp(m->as.s.ptr, "POST"),
              "build_request: uppercases the method");
        CHECK(h && h->type == MZ_VALUE_MAP && h->as.m.count == 1 &&
                  h->as.m.keys[0] && !strcmp(h->as.m.keys[0], "x-token") &&
                  !strcmp(h->as.m.values[0]->as.s.ptr, "abc"),
              "build_request: lowercases header keys");
    }
    mz_value_free(r);

    spec = make_map("url", mz_value_string_new("https://h/"),
                    "timeout", mz_value_int_new(250), NULL, NULL);
    r = call1(desc, "build_request", spec);
    {
        const mz_value *t = get(r, "timeout");
        CHECK(is_ok(r) && t && t->type == MZ_VALUE_INT && t->as.i == 250,
              "build_request: keeps a positive timeout");
    }
    mz_value_free(r);

    /* failure paths — same causes as the Mozhi suite */
    r = call1(desc, "build_request", make_map(NULL, NULL, NULL, NULL, NULL, NULL));
    CHECK(is_failed(r), "build_request: rejects a missing url");
    mz_value_free(r);

    r = call1(desc, "build_request",
              make_map("url", mz_value_int_new(5), NULL, NULL, NULL, NULL));
    CHECK(is_failed(r), "build_request: rejects a non-string url");
    mz_value_free(r);

    r = call1(desc, "build_request",
              make_map("url", mz_value_string_new("not a url"), NULL, NULL, NULL,
                       NULL));
    {
        const mz_value *e = get(r, "error");
        CHECK(is_failed(r) &&
                  strncmp(e->as.s.ptr, "build_request: invalid url: ", 27) == 0,
              "build_request: rejects an invalid url with a named cause");
    }
    mz_value_free(r);

    r = call1(desc, "build_request",
              make_map("url", mz_value_string_new("http://h/"), "method",
                       mz_value_string_new("GET2"), NULL, NULL));
    CHECK(is_failed(r), "build_request: rejects a non-letter method");
    mz_value_free(r);

    r = call1(desc, "build_request",
              make_map("url", mz_value_string_new("http://h/"), "method",
                       mz_value_int_new(7), NULL, NULL));
    CHECK(is_failed(r), "build_request: rejects a non-string method");
    mz_value_free(r);

    r = call1(desc, "build_request",
              make_map("url", mz_value_string_new("http://h/"), "headers",
                       mz_value_string_new("x"), NULL, NULL));
    CHECK(is_failed(r), "build_request: rejects non-map headers");
    mz_value_free(r);

    r = call1(desc, "build_request",
              make_map("url", mz_value_string_new("http://h/"), "headers",
                       make_map("A", mz_value_int_new(5), NULL, NULL, NULL, NULL),
                       NULL, NULL));
    CHECK(is_failed(r), "build_request: rejects non-string header values");
    mz_value_free(r);

    r = call1(desc, "build_request",
              make_map("url", mz_value_string_new("http://h/"), "body",
                       make_map("a", mz_value_int_new(1), NULL, NULL, NULL, NULL),
                       NULL, NULL));
    CHECK(is_failed(r), "build_request: rejects a non-string body");
    mz_value_free(r);

    r = call1(desc, "build_request",
              make_map("url", mz_value_string_new("http://h/"), "timeout",
                       mz_value_int_new(0), NULL, NULL));
    CHECK(is_failed(r), "build_request: rejects a non-positive timeout");
    mz_value_free(r);
}

/* ---- merge_headers --------------------------------------------------- */

static void test_merge_headers(const mz_module_desc *desc) {
    mz_value *base = make_map("A", mz_value_string_new("1"), "b",
                              mz_value_string_new("2"), NULL, NULL);
    mz_value *extra = make_map("B", mz_value_string_new("3"), "c",
                               mz_value_string_new("4"), NULL, NULL);
    mz_value *r = call2(desc, "merge_headers", base, extra);
    const mz_value *h;

    CHECK(is_ok(r), "merge_headers: merges two maps");
    h = get(r, "headers");
    CHECK(h && h->type == MZ_VALUE_MAP && h->as.m.count == 3,
          "merge_headers: counts merged headers");
    {
        const mz_value *a = get(h, "a");
        const mz_value *b = get(h, "b");
        const mz_value *c = get(h, "c");
        CHECK(a && !strcmp(a->as.s.ptr, "1"), "merge_headers: lowercases base keys");
        CHECK(b && !strcmp(b->as.s.ptr, "3"), "merge_headers: extra overrides base");
        CHECK(c && !strcmp(c->as.s.ptr, "4"), "merge_headers: keeps extra-only keys");
    }
    mz_value_free(r);

    r = call2(desc, "merge_headers", mz_value_string_new("x"),
              make_map(NULL, NULL, NULL, NULL, NULL, NULL));
    CHECK(is_failed(r), "merge_headers: rejects a non-map base");
    mz_value_free(r);

    r = call2(desc, "merge_headers", make_map(NULL, NULL, NULL, NULL, NULL, NULL),
              mz_value_int_new(5));
    CHECK(is_failed(r), "merge_headers: rejects a non-map extra");
    mz_value_free(r);

    r = call2(desc, "merge_headers", make_map(NULL, NULL, NULL, NULL, NULL, NULL),
              make_map("bad", mz_value_int_new(5), NULL, NULL, NULL, NULL));
    CHECK(is_failed(r), "merge_headers: rejects non-string values");
    mz_value_free(r);
}

/* ---- describe_response ----------------------------------------------- */

static void describe_is(const mz_module_desc *desc, mz_value *resp,
                        const char *want, const char *what) {
    mz_value *r = call1(desc, "describe_response", resp);
    CHECK(r && r->type == MZ_VALUE_STRING && !strcmp(r->as.s.ptr, want), what);
    if (r && r->type == MZ_VALUE_STRING && strcmp(r->as.s.ptr, want) != 0)
        printf("  got: %s\n", r->as.s.ptr);
    mz_value_free(r);
}

static void test_describe_response(const mz_module_desc *desc) {
    mz_value *resp;

    resp = mz_value_map_new(4);
    mz_value_map_set(resp, "ok", mz_value_bool_new(1));
    mz_value_map_set(resp, "status", mz_value_int_new(200));
    mz_value_map_set(resp, "headers",
                     make_map("content-type", mz_value_string_new("application/json"),
                              NULL, NULL, NULL, NULL));
    mz_value_map_set(resp, "body", mz_value_string_new("{\"a\":1}"));
    describe_is(desc, resp, "HTTP 200 success; headers: 1; body: 7 chars",
                "describe_response: renders a 2xx response");

    resp = mz_value_map_new(4);
    mz_value_map_set(resp, "ok", mz_value_bool_new(1));
    mz_value_map_set(resp, "status", mz_value_int_new(302));
    mz_value_map_set(resp, "headers", mz_value_map_new(0));
    mz_value_map_set(resp, "body", mz_value_string_new(""));
    describe_is(desc, resp, "HTTP 302 redirect; headers: 0; body: 0 chars",
                "describe_response: renders a redirect");

    resp = mz_value_map_new(4);
    mz_value_map_set(resp, "ok", mz_value_bool_new(1));
    mz_value_map_set(resp, "status", mz_value_int_new(503));
    mz_value_map_set(resp, "headers",
                     make_map("retry-after", mz_value_string_new("30"), NULL, NULL,
                              NULL, NULL));
    mz_value_map_set(resp, "body", mz_value_string_new("nope"));
    describe_is(desc, resp, "HTTP 503 server error; headers: 1; body: 4 chars",
                "describe_response: renders a server error");

    resp = mz_value_map_new(2);
    mz_value_map_set(resp, "ok", mz_value_bool_new(0));
    mz_value_map_set(resp, "error", mz_value_string_new("connection refused"));
    describe_is(desc, resp, "Request failed: connection refused",
                "describe_response: renders a failed response");

    resp = mz_value_map_new(1);
    describe_is(desc, resp, "Request failed: unknown error",
                "describe_response: handles a map without ok");

    {
        mz_value *r = call1(desc, "describe_response", mz_value_string_new("x"));
        CHECK(is_failed(r), "describe_response: rejects a non-map");
        mz_value_free(r);
    }
    {
        mz_value *bad = mz_value_map_new(2);
        mz_value_map_set(bad, "ok", mz_value_bool_new(1));
        mz_value_map_set(bad, "status", mz_value_string_new("no"));
        mz_value_free(bad);
        bad = mz_value_map_new(2);
        mz_value_map_set(bad, "ok", mz_value_bool_new(1));
        mz_value_map_set(bad, "status", mz_value_string_new("no"));
        {
            mz_value *r = call1(desc, "describe_response", bad);
            CHECK(is_failed(r), "describe_response: rejects a non-int status");
            mz_value_free(r);
        }
    }
    {
        mz_value *bad = mz_value_map_new(2);
        mz_value_map_set(bad, "ok", mz_value_bool_new(1));
        mz_value_map_set(bad, "status", mz_value_int_new(700));
        {
            mz_value *r = call1(desc, "describe_response", bad);
            CHECK(is_failed(r), "describe_response: rejects an out-of-range status");
            mz_value_free(r);
        }
    }
}

/* ---- JSON helpers ---------------------------------------------------- */

static void test_json(const mz_module_desc *desc) {
    mz_value *r = call1(desc, "json_query",
                        mz_value_string_new("{\"a\":[1,2,3],\"b\":\"x\"}"));
    const mz_value *value = get(r, "value");
    CHECK(is_ok(r) && value && value->type == MZ_VALUE_MAP,
          "json_query: parses a document");
    if (value) {
        const mz_value *a = get(value, "a");
        CHECK(a && a->type == MZ_VALUE_ARRAY && a->as.a.count == 3,
              "json_query: keeps array shape");
    }
    mz_value_free(r);

    r = call1(desc, "json_query", mz_value_string_new("{bad"));
    {
        const mz_value *e = get(r, "error");
        CHECK(is_failed(r) && e && strstr(e->as.s.ptr, "json_query: at byte") != NULL,
              "json_query: reports malformed JSON with a byte offset");
    }
    mz_value_free(r);

    r = call1(desc, "json_query", mz_value_int_new(5));
    CHECK(is_failed(r), "json_query: rejects a non-string");
    mz_value_free(r);

    {
        mz_value *doc = make_map("name", mz_value_string_new("bolt"), "count",
                                 mz_value_int_new(2), "tags",
                                 mz_value_array_new(0));
        mz_value *out = call1(desc, "json_stringify", doc);
        CHECK(out && out->type == MZ_VALUE_STRING &&
                  !strcmp(out->as.s.ptr,
                          "{\"name\":\"bolt\",\"count\":2,\"tags\":[]}"),
              "json_stringify: serializes compact JSON in insertion order");
        mz_value_free(out);
    }

    {
        mz_value *bad = mz_value_map_new(1);
        mz_value_map_set(bad, "ch", mz_value_error_new("boom"));
        {
            mz_value *out = call1(desc, "json_stringify", bad);
            CHECK(is_failed(out), "json_stringify: rejects unserializable values");
            mz_value_free(out);
        }
    }
}

/* ---- get_json / post_json entry validation (no network) -------------- */

static void test_entry_validation(const mz_module_desc *desc) {
    mz_value *r;

    r = call1(desc, "get_json", mz_value_int_new(123));
    CHECK(is_failed(r), "get_json: rejects a non-string url");
    mz_value_free(r);

    r = call1(desc, "get_json", mz_value_string_new("not a url"));
    {
        const mz_value *e = get(r, "error");
        CHECK(is_failed(r) &&
                  strncmp(e->as.s.ptr, "get_json: invalid url: ", 23) == 0,
              "get_json: rejects an invalid url before any request");
    }
    mz_value_free(r);

    r = call2(desc, "post_json", mz_value_string_new("https://example.com/api"),
              mz_value_string_new("notamap"));
    CHECK(is_failed(r), "post_json: rejects non-map data before any request");
    mz_value_free(r);

    r = call2(desc, "post_json", mz_value_string_new("bad url"),
              make_map(NULL, NULL, NULL, NULL, NULL, NULL));
    CHECK(is_failed(r), "post_json: rejects an invalid url before any request");
    mz_value_free(r);
}

/* ---- transport through the exports (loopback server) ----------------- */

static void test_transport(const mz_module_desc *desc, const char *base) {
    char url[512];
    mz_value *r;

    snprintf(url, sizeof url, "%s/health", base);
    r = call1(desc, "get_json", mz_value_string_new(url));
    /* /health answers "OK", which is not JSON: exercise both paths */
    CHECK(is_failed(r), "get_json: non-JSON 2xx body is a result, not a crash");
    {
        const mz_value *status = get(r, "status");
        CHECK(status && status->type == MZ_VALUE_INT && status->as.i == 200,
              "get_json: failure carries the HTTP status");
    }
    mz_value_free(r);

    snprintf(url, sizeof url, "%s/json", base);
    r = call1(desc, "get_json", mz_value_string_new(url));
    {
        const mz_value *value = get(r, "value");
        const mz_value *items = value ? get(value, "items") : NULL;
        CHECK(is_ok(r) && value && value->type == MZ_VALUE_MAP,
              "get_json: parses a JSON response");
        CHECK(items && items->type == MZ_VALUE_ARRAY && items->as.a.count == 3,
              "get_json: nested arrays survive");
    }
    mz_value_free(r);

    snprintf(url, sizeof url, "%s/status/404", base);
    r = call1(desc, "get_json", mz_value_string_new(url));
    {
        const mz_value *e = get(r, "error");
        CHECK(is_failed(r) && e &&
                  strstr(e->as.s.ptr, "HTTP 404: request did not return a 2xx status"),
              "get_json: non-2xx reports the source package's message");
        if (e)
            printf("  error was: %s\n", e->as.s.ptr);
    }
    mz_value_free(r);

    snprintf(url, sizeof url, "%s/reflect", base);
    {
        mz_value *data = make_map("name", mz_value_string_new("bolt"), "n",
                                  mz_value_int_new(3), NULL, NULL);
        r = call2(desc, "post_json", mz_value_string_new(url), data);
        {
            const mz_value *value = get(r, "value");
            const mz_value *name = value ? get(value, "name") : NULL;
            const mz_value *n = value ? get(value, "n") : NULL;
            CHECK(is_ok(r) && value && value->type == MZ_VALUE_MAP,
                  "post_json: round-trips a JSON body");
            CHECK(name && !strcmp(name->as.s.ptr, "bolt") && n &&
                      n->type == MZ_VALUE_INT && n->as.i == 3,
                  "post_json: reflected values match what was sent");
        }
    }
    mz_value_free(r);

    snprintf(url, sizeof url, "%s/echo", base);
    {
        mz_value *spec = mz_value_map_new(4);
        mz_value_map_set(spec, "url", mz_value_string_new(url));
        mz_value_map_set(spec, "method", mz_value_string_new("post"));
        mz_value_map_set(spec, "body", mz_value_string_new("12345"));
        mz_value_map_set(spec, "timeout", mz_value_int_new(5000));
        r = call1(desc, "request", spec);
        {
            const mz_value *body = get(r, "body");
            const mz_value *status = get(r, "status");
            CHECK(is_ok(r) && status && status->as.i == 200 && body &&
                      !strcmp(body->as.s.ptr, "echo:5"),
                  "request: executes a built spec with the exact body");
        }
    }
    mz_value_free(r);

    /* transport failure shape */
    r = call1(desc, "get_json", mz_value_string_new("http://127.0.0.1:1/x"));
    {
        const mz_value *e = get(r, "error");
        CHECK(is_failed(r) && e && strstr(e->as.s.ptr, "request failed:") != NULL,
              "get_json: transport failures carry a named cause");
    }
    mz_value_free(r);
}


/* ---- v2 exports against the loopback server -------------------------- */

/* Builds {"url": url, key?: value, ...} with up to 3 extra pairs. */
static mz_value *spec_map(const char *url, const char *k1, mz_value *v1,
                          const char *k2, mz_value *v2) {
    mz_value *map = mz_value_map_new(3);
    mz_value_map_set(map, "url", mz_value_string_new(url));
    if (k1 && v1) mz_value_map_set(map, k1, v1);
    if (k2 && v2) mz_value_map_set(map, k2, v2);
    return map;
}

static void test_v2_exports(const mz_module_desc *desc, const char *base) {
    char url[256];
    int base_len = snprintf(url, sizeof url, "%s", base);
    (void)base_len;

    /* put_json sends a JSON body and returns the parsed echo */
    snprintf(url, sizeof url, "%s/reflect", base);
    {
        mz_value *data = make_map("a", mz_value_int_new(1), NULL, NULL, NULL, NULL);
        mz_value *r = call2(desc, "put_json", mz_value_string_new(url), data);
        const mz_value *ok = get(r, "ok");
        const mz_value *status = get(r, "status");
        CHECK(ok && ok->type == MZ_VALUE_BOOL && ok->as.b == 1 && status &&
                  status->as.i == 200,
              "put_json: PUT /reflect returns ok with status 200");
        if (r && r->type == MZ_VALUE_MAP)
            mz_value_free(r);
    }

    /* patch_json */
    {
        mz_value *data = make_map("b", mz_value_int_new(2), NULL, NULL, NULL, NULL);
        mz_value *r = call2(desc, "patch_json", mz_value_string_new(url), data);
        const mz_value *ok = get(r, "ok");
        CHECK(ok && ok->type == MZ_VALUE_BOOL && ok->as.b == 1,
              "patch_json: PATCH /reflect returns ok");
        if (r && r->type == MZ_VALUE_MAP)
            mz_value_free(r);
    }

    /* delete against a 200 endpoint */
    snprintf(url, sizeof url, "%s/method", base);
    {
        mz_value *r = call1(desc, "delete", mz_value_string_new(url));
        const mz_value *ok = get(r, "ok");
        CHECK(ok && ok->type == MZ_VALUE_BOOL && ok->as.b == 1,
              "delete: DELETE /method returns ok");
        if (r && r->type == MZ_VALUE_MAP)
            mz_value_free(r);
    }

    /* a 404 keeps its status and is classified as http, not transport */
    snprintf(url, sizeof url, "%s/status/404", base);
    {
        mz_value *r = call1(desc, "get_json", mz_value_string_new(url));
        const mz_value *ok = get(r, "ok");
        const mz_value *status = get(r, "status");
        const mz_value *kind = get(r, "kind");
        CHECK(ok && ok->as.b == 0 && status && status->as.i == 404,
              "errors: a 404 keeps its status");
        CHECK(kind && kind->type == MZ_VALUE_STRING &&
                  strcmp(kind->as.s.ptr, "http") == 0,
              "errors: a 404 is classified as http");
        if (r && r->type == MZ_VALUE_MAP)
            mz_value_free(r);
    }

    /* invalid JSON keeps the status and does not masquerade as a network error */
    snprintf(url, sizeof url, "%s/health", base);
    {
        mz_value *r = call1(desc, "get_json", mz_value_string_new(url));
        const mz_value *ok = get(r, "ok");
        const mz_value *status = get(r, "status");
        const mz_value *err = get(r, "error");
        CHECK(ok && ok->as.b == 0 && status && status->as.i == 200,
              "errors: invalid JSON keeps the HTTP status");
        CHECK(err && err->type == MZ_VALUE_STRING &&
                  strstr(err->as.s.ptr, "not valid JSON") != NULL,
              "errors: invalid JSON says so");
        if (r && r->type == MZ_VALUE_MAP)
            mz_value_free(r);
    }

    /* transport failure: kind=dns/connect, and no bogus status */
    {
        mz_value *r = call1(desc, "get_json",
                            mz_value_string_new("http://127.0.0.1:1/"));
        const mz_value *ok = get(r, "ok");
        const mz_value *status = get(r, "status");
        const mz_value *kind = get(r, "kind");
        CHECK(ok && ok->as.b == 0, "errors: refused connection fails");
        CHECK(!status, "errors: a transport failure reports no HTTP status");
        CHECK(kind && kind->type == MZ_VALUE_STRING &&
                  (strcmp(kind->as.s.ptr, "connect") == 0 ||
                   strcmp(kind->as.s.ptr, "transport") == 0),
              "errors: refused connection is classified as connect");
        if (r && r->type == MZ_VALUE_MAP)
            mz_value_free(r);
    }

    /* request_raw exposes headers, content_type and the body verbatim */
    snprintf(url, sizeof url, "%s/headers", base);
    {
        mz_value *spec = spec_map(url, NULL, NULL, NULL, NULL);
        mz_value *r = call1(desc, "request_raw", spec);
        const mz_value *ok = get(r, "ok");
        const mz_value *status = get(r, "status");
        const mz_value *hdrs = get(r, "headers");
        const mz_value *ctype = get(r, "content_type");
        const mz_value *body = get(r, "body");
        CHECK(ok && ok->as.b == 1 && status && status->as.i == 200,
              "request_raw: ok with the real status");
        CHECK(hdrs && hdrs->type == MZ_VALUE_MAP &&
                  get(hdrs, "x-custom-header") != NULL,
              "request_raw: response headers are exposed");
        CHECK(ctype && ctype->type == MZ_VALUE_STRING &&
                  strstr(ctype->as.s.ptr, "text/plain") != NULL,
              "request_raw: content_type is exposed");
        CHECK(body && body->type == MZ_VALUE_STRING &&
                  strcmp(body->as.s.ptr, "set") == 0,
              "request_raw: raw body is returned");
        if (r && r->type == MZ_VALUE_MAP)
            mz_value_free(r);
    }

    /* request_raw reports a 404 as data, not as a failure */
    snprintf(url, sizeof url, "%s/status/404", base);
    {
        mz_value *r = call1(desc, "request_raw", spec_map(url, NULL, NULL, NULL, NULL));
        const mz_value *ok = get(r, "ok");
        const mz_value *status = get(r, "status");
        const mz_value *body = get(r, "body");
        CHECK(ok && ok->as.b == 1 && status && status->as.i == 404,
              "request_raw: a 404 is a successful read of an error response");
        CHECK(body && body->type == MZ_VALUE_STRING &&
                  strcmp(body->as.s.ptr, "status") == 0,
              "request_raw: the 404 body is available");
        if (r && r->type == MZ_VALUE_MAP)
            mz_value_free(r);
    }

    /* spec options: header, timeout and methods reach the wire */
    snprintf(url, sizeof url, "%s/method", base);
    {
        mz_value *hdrs = mz_value_map_new(1);
        mz_value *spec;
        mz_value *r;
        const mz_value *ok;
        mz_value_map_set(hdrs, "X-Test", mz_value_string_new("hdr"));
        spec = mz_value_map_new(4);
        mz_value_map_set(spec, "url", mz_value_string_new(url));
        mz_value_map_set(spec, "method", mz_value_string_new("put"));
        mz_value_map_set(spec, "headers", hdrs);
        mz_value_map_set(spec, "body", mz_value_string_new("hi"));
        r = call1(desc, "request_raw", spec);
        ok = get(r, "ok");
        CHECK(ok && ok->as.b == 1, "request_raw: spec with method/headers/body works");
        {
            const mz_value *body = get(r, "body");
            CHECK(body && body->type == MZ_VALUE_STRING &&
                      strstr(body->as.s.ptr, "\"method\": \"PUT\"") &&
                      strstr(body->as.s.ptr, "\"x-test\": \"hdr\""),
                  "request_raw: the spec's method and header reached the server");
        }
        if (r && r->type == MZ_VALUE_MAP)
            mz_value_free(r);
    }

    /* verify_tls must be a boolean when present */
    snprintf(url, sizeof url, "%s/health", base);
    {
        mz_value *spec = spec_map(url, "verify_tls", mz_value_int_new(0), NULL, NULL);
        mz_value *r = call1(desc, "request_raw", spec);
        const mz_value *ok = get(r, "ok");
        CHECK(ok && ok->as.b == 0, "options: verify_tls must be a bool");
        if (r && r->type == MZ_VALUE_MAP)
            mz_value_free(r);
    }

    /* auth map must have a username */
    snprintf(url, sizeof url, "%s/method", base);
    {
        mz_value *auth = mz_value_map_new(1);
        mz_value *spec = mz_value_map_new(2);
        mz_value_map_set(auth, "password", mz_value_string_new("p"));
        mz_value_map_set(spec, "url", mz_value_string_new(url));
        mz_value_map_set(spec, "auth", auth);
        {
            mz_value *r = call1(desc, "request_raw", spec);
            const mz_value *ok = get(r, "ok");
            CHECK(ok && ok->as.b == 0, "options: auth requires a username");
            if (r && r->type == MZ_VALUE_MAP)
                mz_value_free(r);
        }
    }
}

/* ---- futures over the module boundary -------------------------------- */

/* Reads the integer handle out of an *_async result map. Returns 0 on any
 * shape error, after recording the failure. */
static long long async_handle(const char *who, const mz_value *r) {
    const mz_value *ok = get(r, "ok");
    const mz_value *h = get(r, "handle");
    char label[128];
    snprintf(label, sizeof label, "%s: returns a handle", who);
    if (!ok || ok->type != MZ_VALUE_BOOL || ok->as.b != 1 || !h ||
        h->type != MZ_VALUE_INT) {
        const mz_value *err = get(r, "error");
        g_fail++;
        printf("  FAIL %s\n", label);
        printf("         (%s:%d) error=%s\n", __FILE__, __LINE__,
               err && err->type == MZ_VALUE_STRING ? err->as.s.ptr : "(none)");
        return 0;
    }
    g_pass++;
    printf("  ok   %s\n", label);
    return (long long)h->as.i;
}

static void test_futures(const mz_module_desc *desc, const char *base) {
    char url[256];

    printf("-- futures: get_async + await\n");
    snprintf(url, sizeof url, "%s/health", base);
    {
        mz_value *r = call1(desc, "get_async", mz_value_string_new(url));
        long long h = async_handle("get_async", r);
        if (h) {
            mz_value *a = call2(desc, "await", mz_value_int_new(h),
                                mz_value_int_new(15000));
            const mz_value *ok = get(a, "ok");
            const mz_value *status = get(a, "status");
            const mz_value *body = get(a, "body");
            CHECK(ok && ok->type == MZ_VALUE_BOOL && ok->as.b == 1,
                  "await: the request completed");
            CHECK(status && status->type == MZ_VALUE_INT &&
                      status->as.i == 200,
                  "await: status 200");
            CHECK(body && body->type == MZ_VALUE_STRING &&
                      strcmp(body->as.s.ptr, "OK") == 0,
                  "await: body is the response body");
            if (a && a->type == MZ_VALUE_MAP)
                mz_value_free(a);
            {
                mz_value *rel = call1(desc, "release", mz_value_int_new(h));
                const mz_value *rok = get(rel, "ok");
                CHECK(rok && rok->as.b == 1, "release: frees the future");
                if (rel && rel->type == MZ_VALUE_MAP)
                    mz_value_free(rel);
            }
            /* The handle must not be usable after release. */
            {
                mz_value *again = call1(desc, "await", mz_value_int_new(h));
                CHECK(again && again->type == MZ_VALUE_ERROR,
                      "await: rejects a released handle");
                mz_value_free(again);
            }
        }
        if (r && r->type == MZ_VALUE_MAP)
            mz_value_free(r);
    }

    printf("-- futures: HTTP errors keep their response\n");
    snprintf(url, sizeof url, "%s/missing", base);
    {
        mz_value *r = call1(desc, "get_async", mz_value_string_new(url));
        long long h = async_handle("get_async (404)", r);
        if (h) {
            mz_value *a = call2(desc, "await", mz_value_int_new(h),
                                mz_value_int_new(15000));
            const mz_value *ok = get(a, "ok");
            const mz_value *status = get(a, "status");
            const mz_value *kind = get(a, "kind");
            CHECK(ok && ok->as.b == 0, "await 404: reports failure");
            CHECK(status && status->type == MZ_VALUE_INT &&
                      status->as.i == 404,
                  "await 404: keeps the status");
            CHECK(kind && kind->type == MZ_VALUE_STRING &&
                      strcmp(kind->as.s.ptr, "http") == 0,
                  "await 404: classifies it as http, not a transport error");
            if (a && a->type == MZ_VALUE_MAP)
                mz_value_free(a);
            mz_value_free(call1(desc, "release", mz_value_int_new(h)));
        }
        if (r && r->type == MZ_VALUE_MAP)
            mz_value_free(r);
    }

    printf("-- futures: cancel\n");
    snprintf(url, sizeof url, "%s/slow?ms=3000", base);
    {
        mz_value *r = call1(desc, "get_async", mz_value_string_new(url));
        long long h = async_handle("get_async (slow)", r);
        if (h) {
            mz_value *c = call1(desc, "cancel", mz_value_int_new(h));
            const mz_value *ok = get(c, "ok");
            CHECK(ok && ok->as.b == 1, "cancel: accepted");
            if (c && c->type == MZ_VALUE_MAP)
                mz_value_free(c);
            {
                mz_value *a = call2(desc, "await", mz_value_int_new(h),
                                    mz_value_int_new(20000));
                const mz_value *aok = get(a, "ok");
                CHECK(aok && aok->as.b == 0, "cancel: the await reports failure");
                if (a && a->type == MZ_VALUE_MAP)
                    mz_value_free(a);
            }
            mz_value_free(call1(desc, "release", mz_value_int_new(h)));
        }
        if (r && r->type == MZ_VALUE_MAP)
            mz_value_free(r);
    }

    printf("-- futures: all\n");
    {
        char u1[256], u2[256], u3[256];
        mz_value *handles;
        mz_value *r1, *r2, *r3;
        mz_value *list;
        snprintf(u1, sizeof u1, "%s/health", base);
        snprintf(u2, sizeof u2, "%s/json", base);
        snprintf(u3, sizeof u3, "%s/empty", base);  /* GET-friendly */
        r1 = call1(desc, "get_async", mz_value_string_new(u1));
        r2 = call1(desc, "get_async", mz_value_string_new(u2));
        r3 = call1(desc, "get_async", mz_value_string_new(u3));
        handles = mz_value_array_new(3);
        mz_value_array_push(handles, mz_value_int_new((long long)get(r1, "handle")->as.i));
        mz_value_array_push(handles, mz_value_int_new((long long)get(r2, "handle")->as.i));
        mz_value_array_push(handles, mz_value_int_new((long long)get(r3, "handle")->as.i));
        list = call1(desc, "all", handles);
        {
            const mz_value *ok = get(list, "ok");
            const mz_value *h = get(list, "handle");
            CHECK(ok && ok->as.b == 1 && h && h->type == MZ_VALUE_INT,
                  "all: creates a combinator handle");
            if (h && h->type == MZ_VALUE_INT) {
                mz_value *a = call2(desc, "await",
                                    mz_value_int_new(h->as.i),
                                    mz_value_int_new(20000));
                const mz_value *aok = get(a, "ok");
                CHECK(aok && aok->as.b == 1, "all: completes when all succeed");
                if (!aok || aok->as.b != 1) {
                    const mz_value *e = get(a, "error");
                    printf("         [diag] all error=%s\n",
                           e && e->type == MZ_VALUE_STRING ? e->as.s.ptr
                                                           : "(none)");
                }
                if (a && a->type == MZ_VALUE_MAP)
                    mz_value_free(a);
                mz_value_free(call1(desc, "release",
                                    mz_value_int_new(h->as.i)));
            }
        }
        if (list && list->type == MZ_VALUE_MAP)
            mz_value_free(list);
        mz_value_free(r1);
        mz_value_free(r2);
        mz_value_free(r3);
    }

    printf("-- futures: slot exhaustion is reported, not crashed\n");
    {
        mz_value *held[80];
        size_t held_n = 0;
        int saw_error = 0;
        snprintf(url, sizeof url, "%s/slow?ms=1200", base);
        for (size_t i = 0; i < 80; i++) {
            mz_value *r = call1(desc, "get_async", mz_value_string_new(url));
            if (r && r->type == MZ_VALUE_ERROR) {
                saw_error = 1;
                mz_value_free(r);
                break;
            }
            held[held_n++] = r;
        }
        CHECK(saw_error, "get_async: reports an error past the slot limit");
        for (size_t i = 0; i < held_n; i++) {
            const mz_value *h = get(held[i], "handle");
            if (h && h->type == MZ_VALUE_INT) {
                mz_value *a = call2(desc, "await",
                                    mz_value_int_new(h->as.i),
                                    mz_value_int_new(20000));
                if (a && a->type == MZ_VALUE_MAP)
                    mz_value_free(a);
                mz_value_free(call1(desc, "release",
                                    mz_value_int_new(h->as.i)));
            }
            if (held[i] && held[i]->type == MZ_VALUE_MAP)
                mz_value_free(held[i]);
        }
    }


    printf("-- futures: retry policy from the spec\n");
    {
        mz_value *spec;
        mz_value *r;
        const mz_value *h;
        snprintf(url, sizeof url, "%s/flaky/1/2", base);
        spec = mz_value_map_new(4);
        mz_value_map_set(spec, "url", mz_value_string_new(url));
        mz_value_map_set(spec, "retries", mz_value_int_new(2));
        mz_value_map_set(spec, "retry_delay_ms", mz_value_int_new(25));
        r = call1(desc, "get_async", spec);
        h = get(r, "handle");
        CHECK(h && h->type == MZ_VALUE_INT,
              "retries: the spec's retry policy is accepted");
        if (h && h->type == MZ_VALUE_INT) {
            mz_value *a = call2(desc, "await", mz_value_int_new(h->as.i),
                                mz_value_int_new(20000));
            const mz_value *ok = get(a, "ok");
            const mz_value *status = get(a, "status");
            CHECK(ok && ok->as.b == 1,
                  "retries: a retry that succeeds completes the future");
            CHECK(status && status->as.i == 200, "retries: status 200");
            if (a && a->type == MZ_VALUE_MAP)
                mz_value_free(a);
            mz_value_free(call1(desc, "release", mz_value_int_new(h->as.i)));
        }
        if (r && r->type == MZ_VALUE_MAP)
            mz_value_free(r);
    }


    printf("-- futures: handles in the high slot indices round-trip\n");
    {
        /* Slot index lands in the high 32 bits of the handle, so a handle is
         * a large integer. Hold enough futures to push the index up, then
         * await and release one of the later ones: this catches any truncation
         * to a plain int on the way through the value system. */
        mz_value *held[16];
        size_t n = 0;
        int ok = 1;
        for (size_t i = 0; i < 16; i++) {
            mz_value *r;
            const mz_value *h;
            snprintf(url, sizeof url, "%s/health", base);
            r = call1(desc, "get_async", mz_value_string_new(url));
            h = get(r, "handle");
            if (!h || h->type != MZ_VALUE_INT)
                ok = 0;
            held[n++] = r;
        }
        CHECK(ok, "high-slots: every request produced an integer handle");
        if (n == 16) {
            const mz_value *h = get(held[15], "handle");
            long long raw = h ? h->as.i : 0;
            CHECK(raw > 0xFFFFFFFFLL,
                  "high-slots: later slots pack a large handle value");
            if (raw > 0) {
                mz_value *a = call2(desc, "await", mz_value_int_new(raw),
                                    mz_value_int_new(15000));
                const mz_value *aok = get(a, "ok");
                CHECK(aok && aok->as.b == 1,
                      "high-slots: the large handle still resolves");
                if (a && a->type == MZ_VALUE_MAP)
                    mz_value_free(a);
            }
        }
        for (size_t i = 0; i < n; i++) {
            const mz_value *h = get(held[i], "handle");
            if (h && h->type == MZ_VALUE_INT) {
                mz_value *a = call2(desc, "await", mz_value_int_new(h->as.i),
                                    mz_value_int_new(15000));
                if (a && a->type == MZ_VALUE_MAP)
                    mz_value_free(a);
                mz_value_free(call1(desc, "release",
                                    mz_value_int_new(h->as.i)));
            }
            if (held[i] && held[i]->type == MZ_VALUE_MAP)
                mz_value_free(held[i]);
        }
    }

    printf("-- futures: then/catch are explicit about being unavailable\n");
    {
        mz_value *r = call2(desc, "then", mz_value_int_new(0),
                            mz_value_map_new(1));
        CHECK(r && r->type == MZ_VALUE_ERROR,
              "then: reports not-implemented rather than pretending");
        mz_value_free(r);
    }
}

int main(int argc, char **argv) {
    const mz_module_desc *desc = mz_module_init();

    test_descriptor(desc);
    test_version(desc);
    test_predicates(desc);
    test_build_request(desc);
    test_merge_headers(desc);
    test_describe_response(desc);
    test_json(desc);
    test_entry_validation(desc);
    if (argc > 1) {
        test_transport(desc, argv[1]);
        test_v2_exports(desc, argv[1]);
        test_futures(desc, argv[1]);
    }
    else {
        g_fail++;
        printf("FAIL: base URL argument is required for transport tests\n");
    }
    mz_module_shutdown();
    printf("module_test: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
