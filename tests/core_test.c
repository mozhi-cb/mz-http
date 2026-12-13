/*
 * core_test.c — dependency-free test harness for the mz_http native core.
 *
 * Exercises URL/method/header validation, strict JSON parsing and
 * serialization, response description, and the real HTTP transport against
 * a loopback server spawned by tests/run_core_test.sh. No framework, no
 * network beyond 127.0.0.1.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mz_http.h"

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

static void check_url(const char *url, int want_ok, const char *what) {
    char err[MZ_HTTP_ERROR_CAP] = {0};
    int rc = mz_http_url_valid(url, err, sizeof err);
    CHECK((rc == 0) == want_ok, what);
    if (want_ok && rc != 0)
        printf("  unexpected error: %s\n", err);
    if (!want_ok && rc == 0)
        printf("  unexpectedly accepted\n");
}


/* Convenience wrapper for the transport tests: the public API takes a
 * request struct, but these tests only vary method/url/body/type/timeout. */
static int do_req(const char *method, const char *url, const char *body,
                  size_t body_len, const char *ctype, long timeout_ms,
                  mz_http_result *res) {
    mz_http_request req;
    memset(&req, 0, sizeof req);
    req.method = method;
    req.url = url;
    req.body = body;
    req.body_len = body_len;
    req.content_type = ctype;
    req.timeout_ms = timeout_ms;
    req.follow_redirects = 1;
    req.verify_tls = 1;
    return mz_http_perform(&req, res);
}

static void test_urls(void) {
    check_url("https://example.com/", 1, "url: basic https");
    check_url("http://example.com:8080/a/b?x=1&y=2#sec", 1, "url: port/query/fragment");
    check_url("https://user:pass@example.com/p", 1, "url: userinfo");
    check_url("HTTP://Example.COM/Path", 1, "url: case-insensitive scheme");
    check_url("https://[::1]:8443/x", 1, "url: bracketed IPv6");
    check_url("http://127.0.0.1:1", 1, "url: ipv4 literal");
    check_url("ftp://example.com/", 0, "url: rejects non-http scheme");
    check_url("file:///etc/passwd", 0, "url: rejects file scheme");
    check_url("notaurl", 0, "url: rejects missing scheme");
    check_url("http:///missing", 0, "url: rejects empty host");
    check_url("http://host:99999/", 0, "url: rejects port > 65535");
    check_url("http://host:abc/", 0, "url: rejects non-numeric port");
    check_url("1http://host/", 0, "url: rejects scheme not starting with a letter");
    check_url("http://ho st/", 0, "url: rejects spaces");
    check_url("http://a:b:c/", 0, "url: rejects multiple colons");
    check_url("", 0, "url: rejects empty");
    check_url(NULL, 0, "url: rejects NULL");
    {
        const char *huge = "http://example.com:0000001/";
        check_url(huge, 0, "url: rejects over-long port field");
    }
}

static void test_methods(void) {
    char out[16];
    char err[MZ_HTTP_ERROR_CAP];
    CHECK(mz_http_method_upper("get", out, sizeof out, err, sizeof err) == 0 &&
              strcmp(out, "GET") == 0,
          "method: lowercased GET is uppercased");
    CHECK(mz_http_method_upper("delete", out, sizeof out, err, sizeof err) == 0 &&
              strcmp(out, "DELETE") == 0,
          "method: delete is uppercased");
    CHECK(mz_http_method_upper("GET2", out, sizeof out, err, sizeof err) != 0,
          "method: rejects digits");
    CHECK(mz_http_method_upper("", out, sizeof out, err, sizeof err) != 0,
          "method: rejects empty");
    CHECK(mz_http_method_upper("a b", out, sizeof out, err, sizeof err) != 0,
          "method: rejects spaces");
    CHECK(mz_http_method_upper(NULL, out, sizeof out, err, sizeof err) != 0,
          "method: rejects NULL");
}

static void test_merge(void) {
    mz_http_header base[2] = {{"Accept", "text/plain"}, {"X-A", "1"}};
    mz_http_header extra[2] = {{"x-a", "2"}, {"X-B", "three"}};
    mz_http_header_out *out = NULL;
    size_t count = 0;
    char err[MZ_HTTP_ERROR_CAP];
    CHECK(mz_http_merge_headers(base, 2, extra, 2, &out, &count, err,
                                sizeof err) == 0,
          "merge: merges two lists");
    CHECK(count == 3, "merge: counts unique keys");
    CHECK(out && strcmp(out[0].key, "accept") == 0, "merge: lowercases keys");
    CHECK(out && strcmp(out[1].key, "x-a") == 0 && strcmp(out[1].value, "2") == 0,
          "merge: extra wins on collisions");
    CHECK(out && strcmp(out[2].key, "x-b") == 0, "merge: appends new keys");
    mz_http_headers_free(out, count);

    {
        mz_http_header bad[1] = {{"X-A", "a\r\nInjected: 1"}};
        CHECK(mz_http_merge_headers(NULL, 0, bad, 1, &out, &count, err,
                                    sizeof err) != 0,
              "merge: rejects CRLF injection");
    }
    {
        mz_http_header bad[1] = {{"", "v"}};
        CHECK(mz_http_merge_headers(NULL, 0, bad, 1, &out, &count, err,
                                    sizeof err) != 0,
              "merge: rejects empty header names");
    }
    {
        mz_http_header bad[1] = {{"X:Y", "v"}};
        CHECK(mz_http_merge_headers(NULL, 0, bad, 1, &out, &count, err,
                                    sizeof err) != 0,
              "merge: rejects ':' in header names");
    }
}

static mz_value *parse_ok(const char *text, const char *what) {
    mz_value *doc = NULL;
    char err[MZ_HTTP_ERROR_CAP];
    if (mz_http_json_parse(text, strlen(text), &doc, err, sizeof err) != 0) {
        g_fail++;
        printf("FAIL: %s — parse error: %s\n", what, err);
        return NULL;
    }
    g_pass++;
    return doc;
}

static void expect_parse_error(const char *text, const char *what) {
    mz_value *doc = NULL;
    char err[MZ_HTTP_ERROR_CAP] = {0};
    int rc = mz_http_json_parse(text, strlen(text), &doc, err, sizeof err);
    CHECK(rc != 0 && doc == NULL, what);
    if (rc == 0) {
        mz_value_free(doc);
        printf("  unexpectedly accepted\n");
    } else if (!err[0]) {
        g_fail++;
        printf("FAIL: JSON error carried no message (%s)\n", what);
    }
}

static void test_json(void) {
    mz_value *doc;

    doc = parse_ok("{\"name\":\"bolt\",\"count\":3,\"price\":1.5,\"ok\":true,"
                   "\"tags\":[\"a\",\"b\"],\"none\":null}",
                   "json: object with every type");
    if (doc) {
        const mz_value *name = NULL, *count = NULL, *price = NULL, *ok = NULL,
                       *tags = NULL, *none = NULL;
        for (size_t i = 0; i < doc->as.m.count; i++) {
            if (!strcmp(doc->as.m.keys[i], "name")) name = doc->as.m.values[i];
            if (!strcmp(doc->as.m.keys[i], "count")) count = doc->as.m.values[i];
            if (!strcmp(doc->as.m.keys[i], "price")) price = doc->as.m.values[i];
            if (!strcmp(doc->as.m.keys[i], "ok")) ok = doc->as.m.values[i];
            if (!strcmp(doc->as.m.keys[i], "tags")) tags = doc->as.m.values[i];
            if (!strcmp(doc->as.m.keys[i], "none")) none = doc->as.m.values[i];
        }
        CHECK(name && name->type == MZ_VALUE_STRING &&
                  !strcmp(name->as.s.ptr, "bolt"),
              "json: string value");
        CHECK(count && count->type == MZ_VALUE_INT && count->as.i == 3,
              "json: integral literal is int");
        CHECK(price && price->type == MZ_VALUE_FLOAT && price->as.f == 1.5,
              "json: fractional literal is float");
        CHECK(ok && ok->type == MZ_VALUE_BOOL && ok->as.b == 1,
              "json: true is bool");
        CHECK(tags && tags->type == MZ_VALUE_ARRAY && tags->as.a.count == 2,
              "json: array shape");
        CHECK(none && none->type == MZ_VALUE_NULL, "json: null");
        {
            char *text = NULL;
            size_t len = 0;
            char err[MZ_HTTP_ERROR_CAP];
            CHECK(mz_http_json_serialize(doc, &text, &len, err, sizeof err) == 0,
                  "json: serializes the parsed document");
            if (text) {
                CHECK(strstr(text, "\"name\":\"bolt\"") != NULL,
                      "json: keeps object keys and values");
                CHECK(strstr(text, "\"count\":3") != NULL, "json: int round-trip");
                free(text);
            }
        }
        mz_value_free(doc);
    }

    doc = parse_ok("[-1, 0, 9223372036854775807, -9223372036854775808]",
                   "json: int64 boundaries");
    if (doc) {
        CHECK(doc->as.a.items[0]->as.i == -1, "json: negative int");
        CHECK(doc->as.a.items[2]->as.i == 9223372036854775807LL,
              "json: INT64_MAX stays exact");
        CHECK(doc->as.a.items[3]->as.i == (-9223372036854775807LL - 1),
              "json: INT64_MIN stays exact");
        mz_value_free(doc);
    }

    doc = parse_ok("\"h\\u00e9llo \\ud83d\\ude00\"", "json: unicode escapes");
    if (doc) {
        CHECK(!strcmp(doc->as.s.ptr, "h\xc3\xa9llo \xf0\x9f\x98\x80"),
              "json: \\u escapes decode to UTF-8 (incl. surrogate pair)");
        mz_value_free(doc);
    }

    doc = parse_ok("  {\"a\": 1}  \n", "json: surrounding whitespace");
    if (doc)
        mz_value_free(doc);

    doc = parse_ok("{}", "json: empty object");
    if (doc) {
        CHECK(doc->type == MZ_VALUE_MAP && doc->as.m.count == 0,
              "json: empty object is an empty map");
        mz_value_free(doc);
    }

    expect_parse_error("", "json: rejects empty input");
    expect_parse_error("{", "json: rejects unterminated object");
    expect_parse_error("[1,]", "json: rejects trailing comma in array");
    expect_parse_error("{\"a\":1,}", "json: rejects trailing comma in object");
    expect_parse_error("{\"a\" 1}", "json: rejects missing colon");
    expect_parse_error("{a:1}", "json: rejects bare keys");
    expect_parse_error("01", "json: rejects leading zeros");
    expect_parse_error("1.", "json: rejects trailing decimal point");
    expect_parse_error("1e", "json: rejects empty exponent");
    expect_parse_error("+1", "json: rejects leading plus");
    expect_parse_error("NaN", "json: rejects NaN");
    expect_parse_error("Infinity", "json: rejects Infinity");
    expect_parse_error("1e999", "json: rejects overflow to infinity");
    expect_parse_error("\"bad \\q\"", "json: rejects invalid escapes");
    expect_parse_error("\"\\u12\"", "json: rejects truncated unicode escape");
    expect_parse_error("\"\\ud800\"", "json: rejects lone high surrogate");
    expect_parse_error("\"\\udc00x\"", "json: rejects lone low surrogate");
    expect_parse_error("\"raw\nnewline\"", "json: rejects raw newline in string");
    expect_parse_error("truex", "json: rejects trailing tokens");
    expect_parse_error("{} {}", "json: rejects two documents");
    {
        /* depth limit: 200 ok, 201 rejected */
        char deep[2048];
        size_t n = 0;
        for (int i = 0; i < 200; i++)
            deep[n++] = '[';
        for (int i = 0; i < 200; i++)
            deep[n++] = ']';
        deep[n] = '\0';
        doc = parse_ok(deep, "json: accepts 200 levels of nesting");
        if (doc)
            mz_value_free(doc);
        n = 0;
        for (int i = 0; i < 201; i++)
            deep[n++] = '[';
        for (int i = 0; i < 201; i++)
            deep[n++] = ']';
        deep[n] = '\0';
        expect_parse_error(deep, "json: rejects 201 levels of nesting");
    }
}

static void test_serialize(void) {
    mz_value *map = mz_value_map_new(4);
    char *text = NULL;
    size_t len = 0;
    char err[MZ_HTTP_ERROR_CAP];

    mz_value_map_set(map, "text", mz_value_string_new("line\n\"quoted\"\t"));
    mz_value_map_set(map, "neg", mz_value_int_new(-7));
    mz_value_map_set(map, "flag", mz_value_bool_new(1));
    mz_value_map_set(map, "nil", mz_value_null_new());
    CHECK(mz_http_json_serialize(map, &text, &len, err, sizeof err) == 0,
          "serialize: writes a map");
    if (text) {
        CHECK(!strcmp(text,
                      "{\"text\":\"line\\n\\\"quoted\\\"\\t\",\"neg\":-7,"
                      "\"flag\":true,\"nil\":null}"),
              "serialize: compact, escaped, insertion ordered");
        free(text);
    }
    mz_value_free(map);

    {
        mz_value *bad = mz_value_float_new(0.0 / 0.0);
        CHECK(mz_http_json_serialize(bad, &text, &len, err, sizeof err) != 0,
              "serialize: rejects NaN floats");
        mz_value_free(bad);
    }
    {
        mz_value *errv = mz_value_error_new("boom");
        CHECK(mz_http_json_serialize(errv, &text, &len, err, sizeof err) != 0,
              "serialize: rejects error values");
        mz_value_free(errv);
    }
}

static void test_describe(void) {
    char out[256];
    char err[MZ_HTTP_ERROR_CAP];
    CHECK(mz_http_describe(1, 200, 1, 1, 1, 7, out, sizeof out, err,
                           sizeof err) == 0 &&
              !strcmp(out, "HTTP 200 success; headers: 1; body: 7 chars"),
          "describe: 2xx line");
    CHECK(mz_http_describe(1, 302, 1, 0, 1, 0, out, sizeof out, err,
                           sizeof err) == 0 &&
              !strcmp(out, "HTTP 302 redirect; headers: 0; body: 0 chars"),
          "describe: redirect line");
    CHECK(mz_http_describe(1, 503, 0, 0, 0, 0, out, sizeof out, err,
                           sizeof err) == 0 &&
              !strcmp(out, "HTTP 503 server error; headers: none; body: none"),
          "describe: absent headers/body read 'none'");
    CHECK(mz_http_describe(0, 0, 0, 0, 0, 0, out, sizeof out, err,
                           sizeof err) != 0,
          "describe: rejects a missing status");
    CHECK(mz_http_describe(1, 700, 0, 0, 0, 0, out, sizeof out, err,
                           sizeof err) != 0,
          "describe: rejects out-of-range status");
}

/* ---- transport against the loopback server ------------------------- */

static void test_transport(const char *base) {
    mz_http_result res;
    char url[512];
    char err[MZ_HTTP_ERROR_CAP];

    snprintf(url, sizeof url, "%s/health", base);
    CHECK(do_req("GET", url, NULL, 0, NULL, 5000, &res) == 0 &&
              res.status == 200 && res.body &&
              !strcmp(res.body, "OK"),
          "transport: GET /health returns 200 OK");
    mz_http_result_free(&res);

    snprintf(url, sizeof url, "%s/echo", base);
    CHECK(do_req("POST", url, "{\"a\":1}", 7, "application/json", 5000, &res) == 0 &&
              res.status == 200 && res.body && !strcmp(res.body, "echo:7"),
          "transport: POST sends the exact body");
    mz_http_result_free(&res);

    snprintf(url, sizeof url, "%s/status/404", base);
    CHECK(do_req("GET", url, NULL, 0, NULL, 5000, &res) == 0 &&
              res.status == 404,
          "transport: non-2xx statuses are returned, not errors");
    mz_http_result_free(&res);

    snprintf(url, sizeof url, "%s/redirect", base);
    CHECK(do_req("GET", url, NULL, 0, NULL, 5000, &res) == 0 &&
              res.status == 200 && res.body && !strcmp(res.body, "OK"),
          "transport: follows redirects");
    mz_http_result_free(&res);

    snprintf(url, sizeof url, "%s/json", base);
    CHECK(do_req("GET", url, NULL, 0, NULL, 5000, &res) == 0 &&
              res.status == 200 && res.body,
          "transport: GET /json returns a body");
    if (res.body) {
        mz_value *doc = NULL;
        char jerr[MZ_HTTP_ERROR_CAP];
        CHECK(mz_http_json_parse(res.body, res.body_len, &doc, jerr,
                                 sizeof jerr) == 0 &&
                  doc && doc->type == MZ_VALUE_MAP,
              "transport: /json body parses");
        if (doc)
            mz_value_free(doc);
    }
    mz_http_result_free(&res);

    /* invalid URL: rejected before any I/O */
    CHECK(do_req("GET", "file:///etc/passwd", NULL, 0, NULL, 5000,
                          &res) != 0 &&
              res.code == MZ_HTTP_ERR_URL,
          "transport: refuses non-http URLs before connecting");

    /* unreachable peer: a transport error, not a crash */
    CHECK(do_req("GET", "http://127.0.0.1:1/", NULL, 0, NULL, 1500, &res) != 0 &&
              res.code == MZ_HTTP_ERR_TRANSPORT && res.error[0],
          "transport: connection failures are reported");
    (void)err;
}


/* Every new transport capability, against the loopback server. */
static void test_transport_v2(const char *base) {
    char url[256];
    mz_http_result res;
    mz_http_request req;

    /* response headers are collected and lowercased */
    snprintf(url, sizeof url, "%s/headers", base);
    memset(&req, 0, sizeof req);
    req.method = "GET";
    req.url = url;
    req.timeout_ms = 5000;
    req.verify_tls = 1;
    req.want_headers = 1;
    CHECK(mz_http_perform(&req, &res) == 0 && res.status == 200 &&
              res.header_count >= 3,
          "v2: response headers are collected");
    {
        int found_custom = 0, found_ct = 0;
        for (size_t i = 0; i < res.header_count; i++) {
            if (!strcmp(res.headers[i].key, "x-custom-header") &&
                !strcmp(res.headers[i].value, "custom-value"))
                found_custom = 1;
            if (!strcmp(res.headers[i].key, "content-type"))
                found_ct = 1;
        }
        CHECK(found_custom, "v2: header names are lowercased, values exact");
        CHECK(found_ct, "v2: content-type header is present");
    }
    mz_http_result_free(&res);

    /* request headers reach the server */
    snprintf(url, sizeof url, "%s/method", base);
    {
        mz_http_header hdrs[2] = {{"X-Test", "abc"},
                                  {"Content-Type", "text/plain"}};
        memset(&req, 0, sizeof req);
        req.method = "PUT";
        req.url = url;
        req.body = "hello";
        req.body_len = 5;
        req.headers = hdrs;
        req.header_count = 2;
        req.timeout_ms = 5000;
        CHECK(mz_http_perform(&req, &res) == 0 && res.status == 200 &&
                  res.body && strstr(res.body, "\"method\": \"PUT\"") &&
                  strstr(res.body, "\"x-test\": \"abc\"") &&
                  strstr(res.body, "\"body\": \"hello\"") &&
                  strstr(res.body, "\"content_type\": \"text/plain\""),
              "v2: custom method, headers and body reach the server");
        mz_http_result_free(&res);
    }

    /* custom verb via CUSTOMREQUEST */
    memset(&req, 0, sizeof req);
    req.method = "OPTIONS";
    req.url = url;
    req.timeout_ms = 5000;
    CHECK(mz_http_perform(&req, &res) == 0 && res.status == 200 &&
              res.body && strstr(res.body, "\"method\": \"OPTIONS\""),
          "v2: an arbitrary method token is sent verbatim");
    mz_http_result_free(&res);

    /* user agent */
    memset(&req, 0, sizeof req);
    req.method = "GET";
    req.url = url;
    req.user_agent = "mz-test-agent/9";
    req.timeout_ms = 5000;
    /* GET /method is a 404 by design; the body still tells us nothing, so
     * use POST which the server echoes. */
    req.method = "POST";
    req.body = "x";
    req.body_len = 1;
    CHECK(mz_http_perform(&req, &res) == 0 && res.status == 200 &&
              res.body && strstr(res.body, "mz-test-agent/9"),
          "v2: custom user agent is sent");
    mz_http_result_free(&res);

    /* basic auth */
    memset(&req, 0, sizeof req);
    req.method = "POST";
    req.url = url;
    req.username = "user";
    req.password = "pass";
    req.body = "x";
    req.body_len = 1;
    req.timeout_ms = 5000;
    CHECK(mz_http_perform(&req, &res) == 0 && res.status == 200 &&
              res.body && strstr(res.body, "\"authorization\": \"yes\""),
          "v2: basic auth produces an Authorization header");
    mz_http_result_free(&res);

    /* redirect control: off means the 302 is visible */
    snprintf(url, sizeof url, "%s/redirect", base);
    memset(&req, 0, sizeof req);
    req.method = "GET";
    req.url = url;
    req.timeout_ms = 5000;
    req.follow_redirects = 0;
    CHECK(mz_http_perform(&req, &res) == 0 && res.status == 302,
          "v2: follow_redirects=false exposes the redirect itself");
    mz_http_result_free(&res);

    /* redirect control: on follows it */
    req.follow_redirects = 1;
    CHECK(mz_http_perform(&req, &res) == 0 && res.status == 200,
          "v2: follow_redirects=true follows the redirect");
    mz_http_result_free(&res);

    /* timeout is classified, not just reported as a generic error */
    snprintf(url, sizeof url, "%s/slow", base);
    memset(&req, 0, sizeof req);
    req.method = "GET";
    req.url = url;
    req.timeout_ms = 300;
    CHECK(mz_http_perform(&req, &res) != 0 &&
              res.kind == MZ_HTTP_KIND_TIMEOUT,
          "v2: a slow server is reported as a timeout");
    mz_http_result_free(&res);

    /* connection failure is classified as connect, never as an HTTP status */
    memset(&req, 0, sizeof req);
    req.method = "GET";
    req.url = "http://127.0.0.1:1/";
    req.timeout_ms = 1500;
    CHECK(mz_http_perform(&req, &res) != 0 &&
              res.kind == MZ_HTTP_KIND_CONNECT && res.status == 0,
          "v2: refused connection is a connect failure, not an HTTP status");
    mz_http_result_free(&res);

    /* DNS failure has its own class */
    memset(&req, 0, sizeof req);
    req.method = "GET";
    req.url = "http://nonexistent.invalid.example/";
    req.timeout_ms = 5000;
    CHECK(mz_http_perform(&req, &res) != 0 &&
              (res.kind == MZ_HTTP_KIND_DNS || res.kind == MZ_HTTP_KIND_CONNECT),
          "v2: unresolvable host is a dns/connect failure");
    mz_http_result_free(&res);

    /* a non-http scheme is rejected before any I/O */
    memset(&req, 0, sizeof req);
    req.method = "GET";
    req.url = "file:///etc/passwd";
    CHECK(mz_http_perform(&req, &res) != 0 && res.kind == MZ_HTTP_KIND_URL,
          "v2: non-http schemes are rejected pre-flight");
    mz_http_result_free(&res);
}

int main(int argc, char **argv) {
    test_urls();
    test_methods();
    test_merge();
    test_json();
    test_serialize();
    test_describe();
    if (argc > 1) {
        test_transport(argv[1]);
        test_transport_v2(argv[1]);
    } else {
        g_fail++;
        printf("FAIL: base URL argument is required for transport tests\n");
    }
    printf("core_test: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
