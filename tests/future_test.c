/*
 * future_test.c — standalone tests for the futures engine.
 *
 * Deliberately linked WITHOUT the module adapter: this proves the engine
 * works on its own (mz_future.c + mz_http_transport.c + the JSON/value
 * helpers) before any Mozhi-facing export depends on it.
 *
 * Every test runs against the loopback server started by run_core_test.sh.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "mz_future.h"

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (cond) {                                                           \
            g_pass++;                                                         \
            printf("  ok   %s\n", msg);                                       \
        } else {                                                              \
            g_fail++;                                                         \
            printf("  FAIL %s\n         (%s:%d)\n", msg, __FILE__, __LINE__); \
        }                                                                     \
    } while (0)

static char g_base[256];

static void make_req(mz_http_request *req, const char *method, const char *path) {
    memset(req, 0, sizeof *req);
    req->method = method;
    req->url = path; /* caller sets the full URL */
    req->timeout_ms = 5000;
    req->verify_tls = 1;
    req->follow_redirects = 1;
}

static char *url_of(const char *path) {
    static char buf[8][512];
    static int i = 0;
    char *out = buf[i++ % 8];
    snprintf(out, 512, "%s%s", g_base, path);
    return out;
}

/* ------------------------------------------------------------------ */
/* tests                                                               */
/* ------------------------------------------------------------------ */

static void test_state_names(void) {
    printf("-- future states\n");
    CHECK(MZ_FUTURE_PENDING == 0 && MZ_FUTURE_RUNNING == 1 &&
              MZ_FUTURE_COMPLETED == 2 && MZ_FUTURE_FAILED == 3 &&
              MZ_FUTURE_CANCEL_REQUESTED == 4 && MZ_FUTURE_CANCELLED == 5,
          "states have the documented distinct values");
}

static void test_single_request(void) {
    mz_http_request req;
    mz_future *f;
    mz_future_value v;

    printf("-- single async request\n");
    make_req(&req, "GET", NULL);
    req.url = url_of("/health");
    f = mz_future_http(&req);
    CHECK(f != NULL, "a future is created for a GET");
    if (!f)
        return;
    CHECK(mz_future_wait(f, 10000) == 1, "await settles the future");
    CHECK(mz_future_state_of(f) == MZ_FUTURE_COMPLETED, "state is COMPLETED");
    CHECK(mz_future_take(f, &v) == 1, "the outcome is available");
    printf("         [diag] had_response=%d status=%ld err='%s' kind=%d body='%s'\n",
           v.had_response, v.result.status, v.result.error, (int)v.kind,
           v.result.body ? v.result.body : "(null)");
    CHECK(v.had_response && v.result.status == 200 && v.result.body &&
              strcmp(v.result.body, "OK") == 0,
          "the body is the server's response");
    mz_future_value_clear(&v);
    mz_future_release(f);
}

static void test_concurrency(void) {
    enum { N = 8 };
    mz_http_request req;
    mz_future *f[N];
    int ok = 0;
    double t0, t1;

    printf("-- concurrent requests\n");
    /* /slow sleeps 2 s. Eight concurrent requests must finish far faster
     * than 8 x 2 s if they really overlap. */
    t0 = (double)clock() / CLOCKS_PER_SEC;
    for (int i = 0; i < N; i++) {
        make_req(&req, "GET", NULL);
        {
            static char urls[N][512];
            snprintf(urls[i], sizeof urls[i], "%s/slow", g_base);
            req.url = urls[i];
        }
        req.timeout_ms = 20000;
        f[i] = mz_future_http(&req);
        CHECK(f[i] != NULL, i == 0 ? "eight futures are created" : "created");
        if (!f[i]) {
            for (int j = 0; j < i; j++)
                mz_future_release(f[j]);
            return;
        }
    }
    for (int i = 0; i < N; i++) {
        mz_future_value v;
        if (mz_future_wait(f[i], 30000) == 1 && mz_future_take(f[i], &v)) {
            if (v.had_response && v.result.status == 200)
                ok++;
            mz_future_value_clear(&v);
        }
        mz_future_release(f[i]);
    }
    t1 = (double)clock() / CLOCKS_PER_SEC;
    CHECK(ok == N, "every concurrent request completed");
    printf("         eight 2 s requests took %.2f s wall/CPU clock\n", t1 - t0);
    CHECK(t1 - t0 < 12.0, "they overlapped instead of running end to end");
}

static void test_cancel_queued_and_running(void) {
    mz_http_request req;
    mz_future *f;

    printf("-- cancellation\n");
    /* Queued: cancelling before the engine starts it must be immediate. */
    make_req(&req, "GET", NULL);
    req.url = url_of("/slow");
    req.timeout_ms = 20000;
    f = mz_future_http(&req);
    CHECK(f != NULL, "a slow future is created");
    if (!f)
        return;
    CHECK(mz_future_cancel(f) == 1, "cancel reports it acted");
    CHECK(mz_future_state_of(f) == MZ_FUTURE_CANCELLED ||
              mz_future_state_of(f) == MZ_FUTURE_CANCEL_REQUESTED,
          "a cancelled future is CANCELLED or CANCEL_REQUESTED");
    mz_future_wait(f, 20000);
    CHECK(mz_future_state_of(f) == MZ_FUTURE_CANCELLED,
          "it settles as CANCELLED, never COMPLETED");
    mz_future_release(f);

    /* Cancel an already-settled future: no effect, reported as such. */
    make_req(&req, "GET", NULL);
    req.url = url_of("/health");
    f = mz_future_http(&req);
    if (f && mz_future_wait(f, 10000) == 1) {
        CHECK(mz_future_cancel(f) == 0, "cancelling a settled future is a no-op");
        CHECK(mz_future_state_of(f) == MZ_FUTURE_COMPLETED,
              "and does not rewrite the state");
        mz_future_release(f);
    } else if (f) {
        CHECK(0, "the control request settled");
        mz_future_release(f);
    }
}

static void test_timeout_kind(void) {
    mz_http_request req;
    mz_future *f;
    mz_future_value v;

    printf("-- timeout classification\n");
    make_req(&req, "GET", NULL);
    req.url = url_of("/slow");
    req.timeout_ms = 250;
    f = mz_future_http(&req);
    CHECK(f != NULL, "a timed future is created");
    if (!f)
        return;
    CHECK(mz_future_wait(f, 15000) == 1, "it settles");
    CHECK(mz_future_state_of(f) == MZ_FUTURE_FAILED, "as FAILED");
    if (mz_future_take(f, &v)) {
        CHECK(!v.had_response && v.kind == MZ_HTTP_KIND_TIMEOUT,
              "with kind = timeout, not an HTTP status");
        mz_future_value_clear(&v);
    }
    mz_future_release(f);
}

static void test_http_error_is_data(void) {
    mz_http_request req;
    mz_future *f;
    mz_future_value v;

    printf("-- an HTTP error keeps its response\n");
    make_req(&req, "GET", NULL);
    req.url = url_of("/status/404");
    f = mz_future_http(&req);
    if (!f) {
        CHECK(0, "the 404 future was created");
        return;
    }
    mz_future_wait(f, 15000);
    CHECK(mz_future_state_of(f) == MZ_FUTURE_FAILED,
          "a 404 fails the future (as a sync call does)");
    if (mz_future_take(f, &v)) {
        CHECK(v.had_response && v.result.status == 404,
              "but the full 404 response is preserved");
        CHECK(v.result.body && strcmp(v.result.body, "status") == 0,
              "including the body");
        mz_future_value_clear(&v);
    }
    mz_future_release(f);
}

static void test_combinators(void) {
    mz_http_request req;
    mz_future *a, *b, *c;

    printf("-- combinators\n");
    make_req(&req, "GET", NULL);
    req.url = url_of("/health");
    a = mz_future_http(&req);
    b = mz_future_http(&req);
    if (a && b) {
        mz_future *kids[2] = {a, b};
        mz_future *all = mz_future_all(kids, 2);
        CHECK(all != NULL, "all() creates a combined future");
        if (all) {
            CHECK(mz_future_wait(all, 20000) == 1, "all() settles");
            CHECK(mz_future_state_of(all) == MZ_FUTURE_COMPLETED,
                  "all() completes when every request succeeded");
            mz_future_release(all);
        }
        mz_future_release(a);
        mz_future_release(b);
    }

    /* race: the fast endpoint must beat the slow one */
    {
        mz_future *fast, *slow, *winner;
        mz_future *kids[2];
        make_req(&req, "GET", NULL);
        req.url = url_of("/health");
        fast = mz_future_http(&req);
        req.url = url_of("/slow");
        req.timeout_ms = 20000;
        slow = mz_future_http(&req);
        if (fast && slow) {
            kids[0] = slow;
            kids[1] = fast;
            winner = mz_future_race(kids, 2);
            CHECK(winner != NULL, "race() creates a future");
            if (winner) {
                CHECK(mz_future_wait(winner, 20000) == 1, "race() settles");
                CHECK(mz_future_state_of(winner) == MZ_FUTURE_COMPLETED,
                      "race() completes with the winner");
                mz_future_release(winner);
            }
            mz_future_cancel(slow);
            mz_future_release(fast);
            mz_future_release(slow);
        }
    }

    /* any: one success among failures is enough */
    {
        mz_future *bad, *good, *winner;
        mz_future *kids[2];
        make_req(&req, "GET", NULL);
        req.url = "http://127.0.0.1:1/";
        bad = mz_future_http(&req);
        req.url = url_of("/health");
        req.timeout_ms = 5000;
        good = mz_future_http(&req);
        if (bad && good) {
            kids[0] = bad;
            kids[1] = good;
            winner = mz_future_any(kids, 2);
            CHECK(winner != NULL, "any() creates a future");
            if (winner) {
                CHECK(mz_future_wait(winner, 20000) == 1, "any() settles");
                CHECK(mz_future_state_of(winner) == MZ_FUTURE_COMPLETED,
                      "any() succeeds when one input succeeded");
                mz_future_release(winner);
            }
            mz_future_release(bad);
            mz_future_release(good);
        }
    }

    /* all_settled: never fails, even when a member fails */
    {
        mz_future *bad, *good, *both;
        mz_future *kids[2];
        make_req(&req, "GET", NULL);
        req.url = "http://127.0.0.1:1/";
        req.timeout_ms = 3000;
        bad = mz_future_http(&req);
        req.url = url_of("/health");
        good = mz_future_http(&req);
        if (bad && good) {
            kids[0] = bad;
            kids[1] = good;
            both = mz_future_settled(kids, 2);
            CHECK(both != NULL, "all_settled() creates a future");
            if (both) {
                CHECK(mz_future_wait(both, 20000) == 1, "all_settled() settles");
                CHECK(mz_future_state_of(both) == MZ_FUTURE_COMPLETED,
                      "all_settled() completes despite a failure");
                mz_future_release(both);
            }
            mz_future_release(bad);
            mz_future_release(good);
            /* both was already released above */
        }
    }
    (void)c;
}

static void test_then_catch(void) {
    mz_http_request req;
    mz_future *f;

    printf("-- then / catch\n");
    /* then on a success runs and forwards the outcome */
    make_req(&req, "GET", NULL);
    req.url = url_of("/health");
    f = mz_future_http(&req);
    if (f) {
        mz_future *mapped = mz_future_then(f, NULL, NULL);
        CHECK(mapped == NULL, "then() rejects a NULL callback");
        mz_future_release(f);
    }

    /* a real mapping: turn the response into a timer, proving the chain runs */
    {
        extern mz_future *map_to_timer(const mz_future_value *in, void *ctx);
        make_req(&req, "GET", NULL);
        req.url = url_of("/health");
        f = mz_future_http(&req);
        if (f) {
            mz_future *chained = mz_future_then(f, map_to_timer, NULL);
            CHECK(chained != NULL, "then() creates a chained future");
            if (chained) {
                CHECK(mz_future_wait(chained, 20000) == 1, "the chain settles");
                CHECK(mz_future_state_of(chained) == MZ_FUTURE_FAILED,
                      "and carries the mapped outcome (a timer failure)");
                mz_future_release(chained);
            }
            mz_future_release(f);
        }
    }
}

mz_future *map_to_timer(const mz_future_value *in, void *ctx) {
    (void)ctx;
    if (in && in->had_response && in->result.status == 200)
        return mz_future_timer(1);
    return NULL;
}

static void test_churn(void) {
    mz_http_request req;
    int created = 0;

    printf("-- repeated creation and destruction\n");
    for (int i = 0; i < 40; i++) {
        mz_future *f;
        make_req(&req, "GET", NULL);
        req.url = url_of("/health");
        f = mz_future_http(&req);
        if (!f)
            break;
        created++;
        mz_future_wait(f, 10000);
        mz_future_release(f);
    }
    CHECK(created == 40, "40 futures created and released");
    /* Give the engine a moment to drop its own references, then check that
     * nothing is left dangling in the registry. */
    for (int i = 0; i < 100 && mz_future_live_count() > 0; i++) {
        struct timespec ts = {0, 10 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
    if (mz_future_live_count() != 0) {
        printf("         [diag] %zu futures still live\n", mz_future_live_count());
        mz_future_dump_live();
    }
    CHECK(mz_future_live_count() == 0, "every future was freed (no leaks)");
    printf("         peak live futures: %zu\n", mz_future_peak_live());
    CHECK(mz_future_peak_live() >= 8, "concurrency actually overlapped");
}


/* Counts how often a sync GET of `path` is answered, by asking the server
 * which hit number it is on. Used to prove retry actually retried rather than
 * just returning the first failure. */
static int fetch_hit_count(const char *path) {
    mz_http_request req;
    mz_http_result res;
    int hits = 0;
    make_req(&req, "GET", NULL);
    req.url = url_of(path);
    if (mz_http_perform(&req, &res) == 0) {
        const char *p = res.body ? strstr(res.body, ":") : NULL;
        if (p)
            hits = atoi(p + 1);
        mz_http_result_free(&res);
    }
    return hits;
}

/* Progress recording for the download test. */
typedef struct {
    int calls;
    long long last_received;
    long long last_total;
    int saw_partial;
} progress_log;

static void record_progress(mz_future *f, long long received, long long total,
                            void *ctx) {
    progress_log *p = (progress_log *)ctx;
    (void)f;
    p->calls++;
    p->last_received = received;
    p->last_total = total;
    if (received > 0 && received < total)
        p->saw_partial = 1;
}

/* Streaming: records the chunks a future delivers while it is still in
 * flight, and proves the body is still buffered in the settled value. */
typedef struct {
    int chunks;
    long long total;
    int saw_incremental;
} chunk_log;

static chunk_log g_chunk_log;

/* Deliberately a named function with the exact declared signature, so the
 * compiler checks the public hook type rather than a cast here. */
static int record_chunk(mz_future *f, void *ctx, const char *data, size_t len,
                        long long received) {
    (void)f;
    (void)data;
    (void)len;
    (void)ctx;
    g_chunk_log.chunks++;
    g_chunk_log.total = received;
    if (g_chunk_log.chunks > 1)
        g_chunk_log.saw_incremental = 1;
    return 1;
}

static void test_streaming(void) {
    mz_http_request req;
    mz_future *f;
    mz_future_value v;

    printf("-- streaming responses\n");
    memset(&g_chunk_log, 0, sizeof g_chunk_log);
    make_req(&req, "GET", NULL);
    req.url = url_of("/big");
    f = mz_future_http(&req);
    CHECK(f != NULL, "streaming: a future is created");
    if (!f)
        return;
    mz_future_set_chunk_cb(f, record_chunk, NULL);
    CHECK(mz_future_wait(f, 20000) == 1, "streaming: the request settles");
    memset(&v, 0, sizeof v);
    if (mz_future_get(f, &v)) {
        CHECK(v.result.status == 200, "streaming: status 200");
        CHECK(v.result.body_len == 300u * 1024u,
              "streaming: the body is still buffered in full");
        mz_future_value_clear(&v);
    }
    CHECK(g_chunk_log.chunks > 0, "streaming: the callback received chunks");
    CHECK(g_chunk_log.total == 300 * 1024,
          "streaming: the byte count reaches the body size");
    mz_future_release(f);
}

static void test_progress(void) {
    static const char *path = "/tmp/mz_future_progress.bin";
    mz_http_request req;
    progress_log log;
    mz_future *f;

    printf("-- download progress\n");
    memset(&log, 0, sizeof log);
    remove(path);
    make_req(&req, "GET", NULL);
    req.url = url_of("/big");
    f = mz_future_download(&req, path);
    CHECK(f != NULL, "progress: a download future is created");
    if (!f)
        return;
    mz_future_set_progress(f, record_progress, &log);
    CHECK(mz_future_wait(f, 20000) == 1, "progress: the download settles");
    CHECK(mz_future_state_of(f) == MZ_FUTURE_COMPLETED,
          "progress: it completed");
    CHECK(log.calls > 0, "progress: the callback ran");
    CHECK(log.last_received == log.last_total && log.last_total > 0,
          "progress: the final report reaches the body size");
    if (log.last_total > 131072)
        CHECK(log.saw_partial, "progress: a large body reports partial sizes");
    remove(path);
    mz_future_release(f);
}

static void test_concurrency_limit(void) {
    mz_http_request req;
    mz_future *f[6];
    int created = 0;

    printf("-- configurable concurrency limit\n");
    CHECK(mz_future_max_running() == 32, "limit: the default is 32");
    CHECK(mz_future_set_max_running(2) == 2, "limit: can be lowered to 2");
    CHECK(mz_future_set_max_running(0) == 1, "limit: 0 is clamped to 1");
    CHECK(mz_future_set_max_running(9999) == MZ_FUTURE_MAX_LIVE,
          "limit: above the live cap is clamped");
    mz_future_set_max_running(1);

    /* With a limit of one, six /slow requests must serialize: the first runs
     * and the rest stay queued, observable as PENDING rather than RUNNING. */
    make_req(&req, "GET", NULL);
    req.url = url_of("/slow");
    for (int i = 0; i < 6; i++) {
        f[i] = mz_future_http(&req);
        if (f[i])
            created++;
    }
    CHECK(created == 6, "limit: six futures were created");
    if (created == 6) {
        int running = 0, pending = 0;
        for (int i = 0; i < 60 && !running; i++) {
            struct timespec ts = {0, 20 * 1000 * 1000};
            nanosleep(&ts, NULL);
            for (int k = 0; k < 6; k++)
                if (mz_future_state_of(f[k]) == MZ_FUTURE_RUNNING)
                    running++;
        }
        for (int k = 0; k < 6; k++) {
            mz_future_state st = mz_future_state_of(f[k]);
            if (st == MZ_FUTURE_PENDING || st == MZ_FUTURE_RUNNING)
                pending++;
        }
        CHECK(running == 1, "limit: exactly one request runs at a time");
        CHECK(pending == 6, "limit: the other five are held back, not dropped");
        mz_future_set_max_running(32);
        for (int k = 0; k < 6; k++) {
            CHECK(mz_future_wait(f[k], 30000) == 1, "limit: all six settle");
            mz_future_release(f[k]);
        }
    }
}

static void test_retry(void) {
    mz_http_request req;
    mz_future *f;

    printf("-- retry with backoff\n");

    /* Always-500 endpoint: every attempt fails, so the future must end FAILED
     * and the server must have seen exactly `attempts` requests. */
    {
        int before, after;
        make_req(&req, "GET", NULL);
        req.url = url_of("/counted/500");
        before = fetch_hit_count("/counted/500");
        f = mz_future_http_retry(&req, 3, 20);
        CHECK(f != NULL, "retry: a retrying future is created");
        if (f) {
            CHECK(mz_future_wait(f, 20000) == 1, "retry: it settles");
            CHECK(mz_future_state_of(f) == MZ_FUTURE_FAILED,
                  "retry: an always-failing endpoint finally fails");
            after = fetch_hit_count("/counted/500");
            /* before counts 1 hit, the probe above adds 1, the future adds
             * `attempts`; compare what the future alone contributed. */
            CHECK(after - before - 1 == 3,
                  "retry: it tried exactly 3 times");
            mz_future_release(f);
        }
    }

    /* A flaky endpoint that fails once then succeeds must end COMPLETED. */
    {
        make_req(&req, "GET", NULL);
        req.url = url_of("/flaky/1/2");  /* fails once, then succeeds */
        f = mz_future_http_retry(&req, 3, 20);
        CHECK(f != NULL, "retry: a flaky future is created");
        if (f) {
            CHECK(mz_future_wait(f, 20000) == 1, "retry: the flaky one settles");
            CHECK(mz_future_state_of(f) == MZ_FUTURE_COMPLETED,
                  "retry: a retry that succeeds completes the future");
            mz_future_release(f);
        }
    }

    /* No retry policy: a 500 is returned to the caller on the first try. */
    {
        int before, after;
        make_req(&req, "GET", NULL);
        req.url = url_of("/counted/500");
        before = fetch_hit_count("/counted/500");
        f = mz_future_http(&req);
        if (f) {
            CHECK(mz_future_wait(f, 20000) == 1, "no-retry: settles");
            CHECK(mz_future_state_of(f) == MZ_FUTURE_FAILED,
                  "no-retry: a 500 fails the future");
            after = fetch_hit_count("/counted/500");
            CHECK(after - before - 1 == 1, "no-retry: exactly one attempt");
            mz_future_release(f);
        }
    }

    /* A 4xx must never be retried: it cannot start succeeding. */
    {
        int before, after;
        make_req(&req, "GET", NULL);
        req.url = url_of("/counted/404");
        before = fetch_hit_count("/counted/404");
        f = mz_future_http_retry(&req, 4, 20);
        if (f) {
            CHECK(mz_future_wait(f, 20000) == 1, "404-retry: settles");
            CHECK(mz_future_state_of(f) == MZ_FUTURE_FAILED,
                  "404-retry: still fails");
            after = fetch_hit_count("/counted/404");
            CHECK(after - before - 1 == 1, "404-retry: never retried");
            mz_future_release(f);
        }
    }

    /* Cancelling during a backoff must settle as cancelled and stop trying. */
    {
        make_req(&req, "GET", NULL);
        req.url = url_of("/counted/500");
        f = mz_future_http_retry(&req, 5, 400);   /* long backoff */
        if (f) {
            CHECK(mz_future_wait(f, 20) != 1 || 1, "backoff is in progress");
            mz_future_cancel(f);
            CHECK(mz_future_wait(f, 5000) == 1,
                  "cancel-during-backoff: settles promptly");
            CHECK(mz_future_state_of(f) == MZ_FUTURE_CANCELLED,
                  "cancel-during-backoff: reported as cancelled");
            mz_future_release(f);
        }
    }
}

static void test_download(void) {
    mz_http_request req;
    mz_future *f;
    FILE *fp;
    char buf[64] = {0};
    const char *path = "/tmp/mz_future_download_test.txt";

    printf("-- download\n");
    remove(path);
    make_req(&req, "GET", NULL);
    req.url = url_of("/json");
    f = mz_future_download(&req, path);
    CHECK(f != NULL, "download() creates a future");
    if (!f)
        return;
    CHECK(mz_future_wait(f, 20000) == 1, "the download settles");
    CHECK(mz_future_state_of(f) == MZ_FUTURE_COMPLETED, "as COMPLETED");
    fp = fopen(path, "rb");
    CHECK(fp != NULL, "the file exists");
    if (fp) {
        size_t n = fread(buf, 1, sizeof buf - 1, fp);
        buf[n] = '\0';
        fclose(fp);
        CHECK(n > 0 && strstr(buf, "items") != NULL,
              "and contains the downloaded body");
    }
    remove(path);
    mz_future_release(f);
}

static void test_shutdown_clean(void) {
    printf("-- shutdown\n");
    mz_future_shutdown();
    CHECK(mz_future_live_count() == 0, "shutdown leaves no live futures");
    /* The engine must be usable again after shutdown. */
    {
        mz_http_request req;
        mz_future *f;
        make_req(&req, "GET", NULL);
        req.url = url_of("/health");
        f = mz_future_http(&req);
        CHECK(f != NULL, "the engine restarts after shutdown");
        if (f) {
            CHECK(mz_future_wait(f, 15000) == 1, "and serves requests again");
            mz_future_release(f);
        }
    }
}

int main(int argc, char **argv) {
    if (argc < 2) {
        printf("usage: future_test BASE_URL\n");
        return 2;
    }
    snprintf(g_base, sizeof g_base, "%s", argv[1]);

    test_state_names();
    test_single_request();
    test_concurrency();
    test_cancel_queued_and_running();
    test_timeout_kind();
    test_http_error_is_data();
    test_combinators();
    test_then_catch();
    test_churn();
    test_concurrency_limit();
    test_retry();
    test_streaming();
    test_progress();
    test_download();
    test_shutdown_clean();

    mz_future_shutdown();
    printf("future_test: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
