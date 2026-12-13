/*
 * mz_future.c — futures engine for the mz_http MZX module.
 *
 * See mz_future.h for the threading model and the lifetime rules. This file
 * holds three things:
 *
 *   1. the future object and its registry (handles -> object),
 *   2. the scheduler queue (PENDING -> RUNNING under a concurrency limit),
 *   3. the I/O thread that drives libcurl's multi interface.
 *
 * The engine is created on first use and never torn down until
 * mz_future_shutdown, so a request never has to race a startup.
 */
/* POSIX: clock_gettime, pthreads, nanosleep. Must precede every include. */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <stdatomic.h>
#include "mz_future.h"

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ------------------------------------------------------------------ */
/* work items                                                          */
/* ------------------------------------------------------------------ */

typedef enum {
    MZ_WORK_HTTP = 0,  /* one request                                 */
    MZ_WORK_DOWNLOAD,  /* one request whose body is written to a file */
    MZ_WORK_TIMER      /* sleeps, then fails with a timeout cause     */
} mz_work_kind;

typedef struct {
    mz_work_kind kind;
    mz_http_request req;   /* copied; strings owned by this item */
    char *owned_method;
    char *owned_url;
    char *owned_body;
    char *owned_content_type;
    char *owned_user_agent;
    char *owned_username;
    char *owned_password;
    mz_http_header *owned_headers;
    char **owned_header_keys;
    char **owned_header_values;
    char *download_path;
    long timer_ms;
    /* retry policy; max_attempts == 0 means "unset, never retry" */
    int max_attempts;          /* total tries, 1 = no retry */
    int attempt;               /* 1-based number of the current try */
    long retry_base_ms;        /* first backoff; doubles per attempt */
    /* streaming hook, see mz_future_set_chunk_cb */
    mz_future_chunk_fn chunk_fn;
    void *chunk_ctx;
    void *chunk_cell;          /* chunk_cell*, owned; freed with the work */
} mz_work;

/*
 * Whether a settled attempt is worth repeating. A transport failure is
 * transient by nature; an HTTP status is only retried when the server said
 * the request could be tried again (429) or failed on its side (5xx). A 4xx
 * is a client error: repeating it cannot help.
 */
static int retry_worthy(int had_response, long status, mz_http_kind kind) {
    if (!had_response)
        return kind != MZ_HTTP_KIND_INVALID && kind != MZ_HTTP_KIND_URL;
    return status == 429 || (status >= 500 && status <= 599);
}

/* Backoff before the next attempt: base * 2^(attempt-1), capped so a long
 * retry chain cannot sleep for minutes. */
static long retry_delay_ms(const mz_work *w) {
    long delay = (w && w->retry_base_ms > 0) ? w->retry_base_ms : 200;
    int shift = (w && w->attempt > 0) ? w->attempt - 1 : 0;
    if (shift > 5)
        shift = 5;
    delay <<= shift;
    if (delay > MZ_FUTURE_RETRY_MAX_MS)
        delay = MZ_FUTURE_RETRY_MAX_MS;
    return delay;
}

/* ------------------------------------------------------------------ */
/* the future object                                                   */
/* ------------------------------------------------------------------ */

struct mz_future {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    mz_future_state state;
    int refs;               /* caller references + one per attached job */
    unsigned long long id;  /* registry key, unique for the process     */

    /* settled outcome */
    mz_future_value value;
    int has_value;

    /* work attached to this future (exactly one) */
    mz_work *work;
    int work_started;

    /* combinators */
    mz_future **children;
    size_t child_count;
    size_t children_settled;
    int children_completed;
    int combinator_kind;
    mz_future_map_fn map_fn;
    void *map_ctx;
    mz_future *mapped;   /* future the map callback produced */

    int timed_out;
    int in_io_thread;
    int cancelled_while_queued;
    /* Set under the registry lock at the moment the last reference is
     * dropped. Once set the object is unlinked and must never be retained
     * again; without this, a concurrent retain could revive an object whose
     * destructor is already running. */
    int dying;
    /* progress reporting (see mz_future_set_progress) */
    mz_future_progress_fn progress_fn;
    void *progress_ctx;
    long long progress_total;
};

/* Combinator kinds. */
enum {
    COMB_NONE = 0,
    COMB_ALL,
    COMB_RACE,
    COMB_ANY,
    COMB_SETTLED,
    COMB_THEN,
    COMB_CATCH
};

/* ------------------------------------------------------------------ */
/* globals                                                             */
/* ------------------------------------------------------------------ */

static pthread_mutex_t g_registry_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_registry_cond = PTHREAD_COND_INITIALIZER;
static mz_future **g_live = NULL;
static size_t g_live_count = 0;
static size_t g_live_cap = 0;
static size_t g_peak_live = 0;
static unsigned long long g_next_id = 1;
static int g_initialised = 0;
static _Atomic int g_shutting_down = 0;

/* Only one future may be registered as "the" registry of handles, but the
 * ABI needs a stable handle value per future: the future's own address is
 * stable while it is alive, so the handle IS the pointer. The registry
 * exists to detect use of a released handle without dereferencing it. */

static void registry_add(mz_future *f);
static void work_free(mz_work *w);
void mz_future_child_settled(mz_future *child);
int mz_future_forward_when_ready(mz_future *dst, mz_future *src);
void mz_future_wakeup(void);
static size_t queue_length(void);
static mz_future *queue_pop_admittable(void);
static void queue_note_started(void);
static void queue_note_finished(void);
static void future_fail(mz_future *f, mz_http_kind kind, const char *fmt, ...);
static int value_copy(mz_future_value *dst, const mz_future_value *src);

/* ------------------------------------------------------------------ */
/* small helpers                                                       */
/* ------------------------------------------------------------------ */

char *mz_future_strdup(const char *s) {
    size_t n;
    char *out;
    if (!s)
        return NULL;
    n = strlen(s) + 1;
    out = (char *)malloc(n);
    if (out)
        memcpy(out, s, n);
    return out;
}

void mz_future_value_clear(mz_future_value *v) {
    if (!v)
        return;
    mz_http_result_free(&v->result);
    memset(v, 0, sizeof *v);
}

/* Copies the outcome out of a future; caller owns the copy. */
static int value_copy(mz_future_value *dst, const mz_future_value *src) {
    memset(dst, 0, sizeof *dst);
    dst->had_response = src->had_response;
    dst->kind = src->kind;
    snprintf(dst->error, sizeof dst->error, "%s", src->error);
    dst->result.code = src->result.code;
    dst->result.kind = src->result.kind;
    dst->result.status = src->result.status;
    snprintf(dst->result.error, sizeof dst->result.error, "%s",
             src->result.error);
    dst->result.body_len = src->result.body_len;
    if (src->result.body) {
        dst->result.body = (char *)malloc(src->result.body_len + 1);
        if (!dst->result.body)
            return -1;
        memcpy(dst->result.body, src->result.body, src->result.body_len + 1);
    }
    dst->result.header_count = src->result.header_count;
    if (src->result.header_count) {
        dst->result.headers = (mz_http_header_out *)calloc(
            src->result.header_count, sizeof *dst->result.headers);
        if (!dst->result.headers) {
            mz_future_value_clear(dst);
            return -1;
        }
        for (size_t i = 0; i < src->result.header_count; i++) {
            dst->result.headers[i].key =
                mz_future_strdup(src->result.headers[i].key);
            dst->result.headers[i].value =
                mz_future_strdup(src->result.headers[i].value);
            if (!dst->result.headers[i].key || !dst->result.headers[i].value) {
                dst->result.header_count = i + 1;
                mz_future_value_clear(dst);
                return -1;
            }
        }
    }
    if (src->result.content_type) {
        dst->result.content_type = mz_future_strdup(src->result.content_type);
        if (!dst->result.content_type) {
            mz_future_value_clear(dst);
            return -1;
        }
    }
    if (src->result.final_url) {
        dst->result.final_url = mz_future_strdup(src->result.final_url);
        if (!dst->result.final_url) {
            mz_future_value_clear(dst);
            return -1;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* registry                                                            */
/* ------------------------------------------------------------------ */

static void registry_add(mz_future *f) {
    pthread_mutex_lock(&g_registry_lock);
    if (g_live_count == g_live_cap) {
        size_t want = g_live_cap ? g_live_cap * 2 : 32;
        mz_future **grown = (mz_future **)realloc(g_live, want * sizeof *grown);
        if (!grown) {
            pthread_mutex_unlock(&g_registry_lock);
            return; /* caller sees the cap and fails cleanly */
        }
        g_live = grown;
        g_live_cap = want;
    }
    g_live[g_live_count++] = f;
    if (g_live_count > g_peak_live)
        g_peak_live = g_live_count;
    pthread_mutex_unlock(&g_registry_lock);
}


size_t mz_future_live_count(void) {
    size_t n;
    pthread_mutex_lock(&g_registry_lock);
    n = g_live_count;
    pthread_mutex_unlock(&g_registry_lock);
    return n;
}

/* Debug helper for tests: prints the live registry. */
void mz_future_dump_live(void) {
    pthread_mutex_lock(&g_registry_lock);
    for (size_t i = 0; i < g_live_count; i++) {
        mz_future *f = g_live[i];
        fprintf(stderr,
                "  [live %llu] state=%d refs=%d children=%zu kind=%d work=%p\n",
                f->id, (int)f->state, f->refs, f->child_count,
                f->combinator_kind, (void *)f->work);
    }
    pthread_mutex_unlock(&g_registry_lock);
}

size_t mz_future_peak_live(void) {
    size_t n;
    pthread_mutex_lock(&g_registry_lock);
    n = g_peak_live;
    pthread_mutex_unlock(&g_registry_lock);
    return n;
}

/* ------------------------------------------------------------------ */
/* scheduling                                                          */
/* ------------------------------------------------------------------ */

/*
 * A single FIFO of futures waiting to start, plus a count of what is
 * running. The I/O thread pulls from the queue while it is under the
 * concurrency limit; cancelling a queued future removes it lazily (the
 * queue entry is skipped when its state is already terminal).
 */
typedef struct queue_node {
    mz_future *f;
    struct queue_node *next;
} queue_node;

static pthread_mutex_t g_queue_lock = PTHREAD_MUTEX_INITIALIZER;
static queue_node *g_queue_head = NULL;
static queue_node *g_queue_tail = NULL;
static size_t g_running = 0;
static size_t g_max_running = MZ_FUTURE_MAX_RUNNING;
static size_t g_queue_len = 0;

static int queue_push(mz_future *f) {
    queue_node *n = (queue_node *)calloc(1, sizeof *n);
    if (!n)
        return -1;
    n->f = f;
    /* The queue owns a reference until the entry is popped, so the I/O
     * thread can never touch a future the caller has already released. */
    mz_future_retain(f);
    pthread_mutex_lock(&g_queue_lock);
    if (g_queue_tail)
        g_queue_tail->next = n;
    else
        g_queue_head = n;
    g_queue_tail = n;
    g_queue_len++;
    pthread_mutex_unlock(&g_queue_lock);
    return 0;
}

/* Returns the next schedulable future and marks it RUNNING, or NULL. */
static mz_future *queue_pop_admittable(void) {
    mz_future *out = NULL;
    pthread_mutex_lock(&g_queue_lock);
    while (g_queue_head && g_running < g_max_running) {
        queue_node *n = g_queue_head;
        mz_future *f = n->f;
        mz_future_state st;
        int take = 0;
        pthread_mutex_lock(&f->lock);
        st = f->state;
        if (st == MZ_FUTURE_PENDING) {
            f->state = MZ_FUTURE_RUNNING;
            take = 1;
            out = f;
        }
        pthread_mutex_unlock(&f->lock);
        g_queue_head = n->next;
        if (!g_queue_head)
            g_queue_tail = NULL;
        g_queue_len--;
        free(n);
        /* The popped entry's reference moves to the job when admitted; a
         * skipped (already cancelled) entry drops it here. */
        if (!take)
            mz_future_release(f);
        else
            break;
    }
    pthread_mutex_unlock(&g_queue_lock);
    return out;
}

static void queue_note_finished(void) {
    pthread_mutex_lock(&g_queue_lock);
    if (g_running > 0)
        g_running--;
    pthread_mutex_unlock(&g_queue_lock);
}

static void queue_note_started(void) {
    pthread_mutex_lock(&g_queue_lock);
    g_running++;
    pthread_mutex_unlock(&g_queue_lock);
}

static size_t queue_length(void) {
    size_t n;
    pthread_mutex_lock(&g_queue_lock);
    n = g_queue_len;
    pthread_mutex_unlock(&g_queue_lock);
    return n;
}

/* ------------------------------------------------------------------ */
/* future creation and completion                                      */
/* ------------------------------------------------------------------ */

static mz_future *future_alloc(void) {
    mz_future *f = (mz_future *)calloc(1, sizeof *f);
    if (!f)
        return NULL;
    if (pthread_mutex_init(&f->lock, NULL) != 0) {
        free(f);
        return NULL;
    }
    if (pthread_cond_init(&f->cond, NULL) != 0) {
        pthread_mutex_destroy(&f->lock);
        free(f);
        return NULL;
    }
    f->state = MZ_FUTURE_PENDING;
    f->refs = 1; /* the caller's reference */
    pthread_mutex_lock(&g_registry_lock);
    f->id = g_next_id++;
    pthread_mutex_unlock(&g_registry_lock);
    registry_add(f);
    return f;
}

static void future_destroy(mz_future *f) {
    if (!f)
        return;
    mz_future_value_clear(&f->value);
    work_free(f->work);
    f->work = NULL;
    if (f->mapped) {
        mz_future_release(f->mapped);
        f->mapped = NULL;
    }
    for (size_t i = 0; i < f->child_count; i++) {
        if (f->children[i])
            mz_future_release(f->children[i]);
    }
    free(f->children);
    pthread_cond_destroy(&f->cond);
    pthread_mutex_destroy(&f->lock);
    free(f);
}

/* Drops one reference. The zero test, the unlink and the decision to destroy
 * all happen under the registry lock: that is what makes "retain" and "die"
 * mutually exclusive, so a retain can never resurrect an object whose
 * destructor is already running. Lock order everywhere is
 * registry -> future, never the reverse. */
static void future_unref(mz_future *f) {
    int dead = 0;
    if (!f)
        return;
    pthread_mutex_lock(&g_registry_lock);
    pthread_mutex_lock(&f->lock);
    if (--f->refs <= 0) {
        f->dying = 1;
        dead = 1;
    }
    pthread_mutex_unlock(&f->lock);
    if (dead) {
        /* Unlink while still holding the registry lock, so no snapshot and no
         * lookup can observe this object afterwards. */
        for (size_t i = 0; i < g_live_count; i++) {
            if (g_live[i] == f) {
                g_live[i] = g_live[g_live_count - 1];
                g_live_count--;
                break;
            }
        }
        pthread_cond_broadcast(&g_registry_cond);
    }
    pthread_mutex_unlock(&g_registry_lock);
    if (dead)
        future_destroy(f);
}

void mz_future_release(mz_future *f) {
    if (!f)
        return;
    future_unref(f);
}

/* Bumps the count. Caller already holds g_registry_lock. */
static void retain_locked(mz_future *f) {
    pthread_mutex_lock(&f->lock);
    f->refs++;
    pthread_mutex_unlock(&f->lock);
}

/* Public retain: takes the registry lock so a retain can never resurrect an
 * object whose destructor is already running. Callers that already hold the
 * registry lock must use retain_locked instead, since the mutex is not
 * recursive and taking it twice self-deadlocks. */
void mz_future_retain(mz_future *f) {
    if (!f)
        return;
    pthread_mutex_lock(&g_registry_lock);
    retain_locked(f);
    pthread_mutex_unlock(&g_registry_lock);
}

static void work_free(mz_work *w) {
    if (!w)
        return;
    free(w->owned_method);
    free(w->owned_url);
    free(w->owned_body);
    free(w->owned_content_type);
    free(w->owned_user_agent);
    free(w->owned_username);
    free(w->owned_password);
    for (size_t i = 0; i < w->req.header_count; i++) {
        free(w->owned_header_keys ? w->owned_header_keys[i] : NULL);
        free(w->owned_header_values ? w->owned_header_values[i] : NULL);
    }
    free(w->owned_header_keys);
    free(w->owned_header_values);
    free(w->owned_headers);
    free(w->download_path);
    free(w->chunk_cell);   /* chunk_cell, allocated in run_job */
    free(w);
}

static void future_wake_waiters(mz_future *f) {
    pthread_cond_broadcast(&f->cond);
}

/* Runs a map callback for a THEN/CATCH combinator once its input settled. */
static void run_map(mz_future *f, mz_future_value *in);

/*
 * Completes `f` with an outcome. Exactly one thread wins the state
 * transition; the loser's outcome is discarded. Takes ownership of `v`.
 */
static int future_complete(mz_future *f, mz_future_state terminal,
                           mz_future_value *v) {
    int won = 0;
    mz_future_map_fn cb = NULL;

    pthread_mutex_lock(&f->lock);
    if (f->state == MZ_FUTURE_PENDING || f->state == MZ_FUTURE_RUNNING ||
        f->state == MZ_FUTURE_CANCEL_REQUESTED) {
        /* Cancel wins over a late success: the caller asked to stop and the
         * result is no longer wanted. */
        if (terminal == MZ_FUTURE_COMPLETED &&
            f->state == MZ_FUTURE_CANCEL_REQUESTED) {
            terminal = MZ_FUTURE_CANCELLED;
        }
        f->state = terminal;
        if (v && !f->has_value) {
            f->value = *v;
            f->has_value = 1;
            memset(v, 0, sizeof *v); /* ownership moved into the future */
        }
        cb = f->map_fn;
        won = 1;
        future_wake_waiters(f);
    }
    pthread_mutex_unlock(&f->lock);

    if (won) {
        if (cb) {
            mz_future_value copy;
            if (value_copy(&copy, &f->value) == 0) {
                run_map(f, &copy);
                mz_future_value_clear(&copy);
            } else {
                run_map(f, NULL);
            }
        }
        /* Notify combinators that hold this future. Occurs after the state
         * change, so a child that completes while we are inside the parent
         * cannot observe a half-updated child. */
        mz_future_child_settled(f);
    }
    return won;
}

/* Completes a future with a plain error. */
static void future_fail(mz_future *f, mz_http_kind kind, const char *fmt, ...) {
    mz_future_value v;
    va_list ap;
    memset(&v, 0, sizeof v);
    v.kind = kind;
    v.result.code = MZ_HTTP_ERR_TRANSPORT;
    v.result.kind = kind;
    va_start(ap, fmt);
    vsnprintf(v.error, sizeof v.error, fmt, ap);
    va_end(ap);
    snprintf(v.result.error, sizeof v.result.error, "%s", v.error);
    future_complete(f, MZ_FUTURE_FAILED, &v);
}

mz_future *mz_future_new(void) {
    mz_future *f;
    if (mz_future_init() != 0)
        return NULL;
    pthread_mutex_lock(&g_registry_lock);
    /* g_shutting_down is deliberately not consulted here: it stays set between
     * shutdown and the next init, and mz_future_init() above already refuses
     * to resurrect a stopped engine. Testing it here would make a restarted
     * engine silently refuse every new future. */
    if (g_live_count >= MZ_FUTURE_MAX_LIVE) {
        pthread_mutex_unlock(&g_registry_lock);
        return NULL;
    }
    pthread_mutex_unlock(&g_registry_lock);
    f = future_alloc();
    return f;
}

/* ------------------------------------------------------------------ */
/* combinators                                                         */
/* ------------------------------------------------------------------ */

/*
 * A combinator owns one reference to each child and is notified by
 * mz_future_child_settled after a child becomes terminal. The notification
 * runs outside the child's lock, so a child can settle from any thread.
 */
static void combinator_maybe_complete(mz_future *f);

void mz_future_child_settled(mz_future *child) {
    /* Find every combinator waiting on `child`. Walking the registry keeps
     * this O(n) instead of storing back-pointers (which would need unlink
     * bookkeeping on every cancellation). n is small by construction: the
     * live-future cap bounds it. */
    mz_future *snapshot[MZ_FUTURE_MAX_LIVE];
    size_t n = 0;

    pthread_mutex_lock(&g_registry_lock);
    for (size_t i = 0; i < g_live_count && n < MZ_FUTURE_MAX_LIVE; i++) {
        mz_future *cand = g_live[i];
        pthread_mutex_lock(&cand->lock);
        if (cand->child_count > 0 && cand->state == MZ_FUTURE_PENDING) {
            int hit = 0;
            for (size_t j = 0; j < cand->child_count; j++) {
                if (cand->children[j] == child) {
                    hit = 1;
                    break;
                }
            }
            if (hit)
                snapshot[n++] = cand;
        }
        pthread_mutex_unlock(&cand->lock);
    }
    pthread_mutex_unlock(&g_registry_lock);

    /* No reference is taken for the snapshot: the combinator is either the
     * caller's live handle or already being torn down, and taking/releasing
     * around this call would race the I/O thread's own release. The registry
     * guarantees the pointer is valid while it is in the list, and
     * combinator_maybe_complete does not drop the last reference. */
    for (size_t i = 0; i < n; i++)
        combinator_maybe_complete(snapshot[i]);
}

/* Builds a combinator over `futures`, taking one reference to each. */
static mz_future *combinator_new(int kind, mz_future **futures, size_t count) {
    mz_future *f;
    if (count == 0)
        return NULL;
    f = mz_future_new();
    if (!f)
        return NULL;
    f->children = (mz_future **)calloc(count, sizeof *f->children);
    if (!f->children) {
        mz_future_release(f);
        return NULL;
    }
    f->combinator_kind = kind;
    f->child_count = count;
    for (size_t i = 0; i < count; i++) {
        f->children[i] = futures[i];
        mz_future_retain(futures[i]);
    }
    /* A child may already have settled before it was attached. */
    combinator_maybe_complete(f);
    return f;
}

/* Reads a child's settled state and outcome. */
static int child_settled(mz_future *c, mz_future_state *st) {
    mz_future_state s = mz_future_state_of(c);
    *st = s;
    return s == MZ_FUTURE_COMPLETED || s == MZ_FUTURE_FAILED ||
           s == MZ_FUTURE_CANCELLED;
}

/*
 * Re-evaluates a combinator. Called whenever a child changes state and once
 * at creation (children may already have settled before they were adopted).
 * Every branch completes the combinator at most once, because
 * future_complete only accepts the first transition.
 */
static void combinator_maybe_complete(mz_future *f) {
    mz_future **kids;
    size_t n;
    int kind;
    size_t settled = 0;
    size_t completed = 0;
    size_t failed = 0;
    int has_value_winner = 0;
    mz_future *value_winner = NULL;

    pthread_mutex_lock(&f->lock);
    if (f->state != MZ_FUTURE_PENDING || f->child_count == 0) {
        pthread_mutex_unlock(&f->lock);
        return;
    }
    kind = f->combinator_kind;
    n = f->child_count;
    kids = (mz_future **)calloc(n, sizeof *kids);
    if (!kids) {
        pthread_mutex_unlock(&f->lock);
        return;
    }
    for (size_t i = 0; i < n; i++)
        kids[i] = f->children[i];
    pthread_mutex_unlock(&f->lock);

    for (size_t i = 0; i < n; i++) {
        mz_future_state st;
        if (!child_settled(kids[i], &st))
            continue;
        settled++;
        if (st == MZ_FUTURE_COMPLETED) {
            completed++;
            if (!value_winner)
                value_winner = kids[i];
        } else if (st == MZ_FUTURE_FAILED || st == MZ_FUTURE_CANCELLED) {
            failed++;
        }
    }
    (void)has_value_winner;

    switch (kind) {
    case COMB_THEN:
    case COMB_CATCH: {
        /* A chain runs its map callback once, as soon as the input future
         * reports a terminal state. The guard keeps the chained future's own
         * completion (which reaches this function again) from re-running the
         * mapping. */
        if (settled != n || !kids[0])
            break;
        {
            int already = 0;
            pthread_mutex_lock(&f->lock);
            if (f->work_started)
                already = 1;
            else
                f->work_started = 1;
            pthread_mutex_unlock(&f->lock);
            if (already)
                break;
        }
        {
            mz_future_value in;
            int have = mz_future_get(kids[0], &in);
            run_map(f, have ? &in : NULL);
            if (have)
                mz_future_value_clear(&in);
        }
        break;
    }
    case COMB_RACE: {
        /* The first child in array order that has settled wins. Waiting for
         * array order (rather than completion order) keeps the result
         * deterministic when several finish in the same instant. */
        for (size_t i = 0; i < n; i++) {
            mz_future_state st;
            if (!child_settled(kids[i], &st))
                continue;
            if (st == MZ_FUTURE_COMPLETED) {
                mz_future_value v;
                if (mz_future_get(kids[i], &v))
                    future_complete(f, MZ_FUTURE_COMPLETED, &v);
            } else if (st == MZ_FUTURE_CANCELLED) {
                future_fail(f, MZ_HTTP_KIND_TRANSPORT, "race: cancelled");
            } else {
                /* A failed winner still passes its error through, so a race
                 * of all-failing requests reports the first real cause. */
                mz_future_value v;
                if (mz_future_get(kids[i], &v)) {
                    future_complete(f, MZ_FUTURE_FAILED, &v);
                } else {
                    future_fail(f, MZ_HTTP_KIND_TRANSPORT,
                                "race: the first request failed");
                }
            }
            break;
        }
        break;
    }
    case COMB_ANY:
        if (value_winner) {
            mz_future_value v;
            if (mz_future_get(value_winner, &v))
                future_complete(f, MZ_FUTURE_COMPLETED, &v);
            else
                future_fail(f, MZ_HTTP_KIND_MEMORY, "any: lost the outcome");
        } else if (settled == n) {
            future_fail(f, MZ_HTTP_KIND_TRANSPORT, "any: every request failed");
        }
        break;
    case COMB_ALL:
        if (settled == n) {
            if (completed == n) {
                mz_future_value v;
                memset(&v, 0, sizeof v);
                future_complete(f, MZ_FUTURE_COMPLETED, &v);
            } else {
                /* Report how many succeeded; the caller can inspect the
                 * children individually for detail. */
                mz_future_value v;
                memset(&v, 0, sizeof v);
                v.kind = failed ? MZ_HTTP_KIND_TRANSPORT : MZ_HTTP_KIND_OK;
                snprintf(v.error, sizeof v.error,
                         "all: %zu of %zu requests succeeded", completed, n);
                future_complete(f, MZ_FUTURE_FAILED, &v);
            }
        }
        break;
    case COMB_SETTLED:
        if (settled == n) {
            mz_future_value v;
            memset(&v, 0, sizeof v);
            snprintf(v.error, sizeof v.error,
                     "%zu of %zu requests succeeded", completed, n);
            future_complete(f, MZ_FUTURE_COMPLETED, &v);
        }
        break;
    default:
        break;
    }
    free(kids);
}

mz_future *mz_future_all(mz_future **futures, size_t count) {
    return combinator_new(COMB_ALL, futures, count);
}
mz_future *mz_future_race(mz_future **futures, size_t count) {
    return combinator_new(COMB_RACE, futures, count);
}
mz_future *mz_future_any(mz_future **futures, size_t count) {
    return combinator_new(COMB_ANY, futures, count);
}
mz_future *mz_future_settled(mz_future **futures, size_t count) {
    return combinator_new(COMB_SETTLED, futures, count);
}

/* THEN/CATCH: a combinator with exactly one child plus a callback. */
static mz_future *map_new(int kind, mz_future *input, mz_future_map_fn fn,
                          void *ctx) {
    mz_future *f;
    if (!input || !fn)
        return NULL;
    f = mz_future_new();
    if (!f)
        return NULL;
    f->combinator_kind = kind;
    f->map_fn = fn;
    f->map_ctx = ctx;
    f->children = (mz_future **)calloc(1, sizeof *f->children);
    if (!f->children) {
        mz_future_release(f);
        return NULL;
    }
    f->children[0] = input;
    f->child_count = 1;
    mz_future_retain(input);
    combinator_maybe_complete(f);
    return f;
}

mz_future *mz_future_then(mz_future *input, mz_future_map_fn fn, void *ctx) {
    return map_new(COMB_THEN, input, fn, ctx);
}

mz_future *mz_future_catch(mz_future *input, mz_future_map_fn fn, void *ctx) {
    return map_new(COMB_CATCH, input, fn, ctx);
}

/*
 * Runs the THEN/CATCH callback. The callback returns a future whose outcome
 * is forwarded to `f`; NULL means "pass the input outcome through".
 */
static void run_map(mz_future *f, mz_future_value *in) {
    mz_future_map_fn fn;
    void *ctx;
    int kind;
    mz_future_state in_state;

    pthread_mutex_lock(&f->lock);
    fn = f->map_fn;
    ctx = f->map_ctx;
    kind = f->combinator_kind;
    pthread_mutex_unlock(&f->lock);

    if (!fn || !in)
        return;
    in_state = MZ_FUTURE_FAILED;
    if (in->had_response && in->result.code == MZ_HTTP_OK)
        in_state = MZ_FUTURE_COMPLETED;

    /* THEN runs on success, CATCH on failure; the other passes through. */
    if ((kind == COMB_THEN && in_state == MZ_FUTURE_FAILED) ||
        (kind == COMB_CATCH && in_state == MZ_FUTURE_COMPLETED)) {
        mz_future_value copy;
        if (value_copy(&copy, in) == 0) {
            future_complete(f, in_state == MZ_FUTURE_COMPLETED
                                   ? MZ_FUTURE_COMPLETED
                                   : MZ_FUTURE_FAILED,
                            &copy);
        } else {
            future_fail(f, MZ_HTTP_KIND_MEMORY, "out of memory");
        }
        return;
    }

    {
        mz_future *mapped = fn(in, ctx);
        if (!mapped) {
            mz_future_value copy;
            if (value_copy(&copy, in) == 0) {
                future_complete(f, in_state == MZ_FUTURE_COMPLETED
                                       ? MZ_FUTURE_COMPLETED
                                       : MZ_FUTURE_FAILED,
                                &copy);
            } else {
                future_fail(f, MZ_HTTP_KIND_MEMORY, "out of memory");
            }
            return;
        }
        /* Forward the mapped future's outcome. Chains are not evaluated
         * lazily: the mapped future carries its own worker/request.
         *
         * Ownership: the callback's reference is either consumed here (when
         * the mapped future already settled) or stored in f->mapped, which
         * future_destroy releases. The forwarding job takes an additional
         * reference of its own, so it never touches a stale pointer. */
        mz_future_value out;
        if (mz_future_take(mapped, &out)) {
            mz_future_state st = mz_future_state_of(mapped);
            mz_future_release(mapped);
            future_complete(f, st == MZ_FUTURE_COMPLETED ? MZ_FUTURE_COMPLETED
                                                         : MZ_FUTURE_FAILED,
                            &out);
        } else {
            pthread_mutex_lock(&f->lock);
            f->mapped = mapped;
            pthread_mutex_unlock(&f->lock);
            if (mz_future_forward_when_ready(f, mapped) != 0)
                future_fail(f, MZ_HTTP_KIND_MEMORY, "out of memory");
        }
    }
}

/* ------------------------------------------------------------------ */
/* public state helpers                                                */
/* ------------------------------------------------------------------ */

mz_future_state mz_future_state_of(mz_future *f) {
    mz_future_state st;
    if (!f)
        return MZ_FUTURE_FAILED;
    pthread_mutex_lock(&f->lock);
    st = f->state;
    pthread_mutex_unlock(&f->lock);
    return st;
}

int mz_future_wait(mz_future *f, long timeout_ms) {
    int rc = 0;
    struct timespec deadline;

    if (!f)
        return 0;
    if (mz_future_on_io_thread()) {
        /* Waiting here would block the thread that has to settle this very
         * future: refuse instead of deadlocking. */
        return -1;
    }
    if (timeout_ms > 0) {
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec += timeout_ms / 1000;
        deadline.tv_nsec += (timeout_ms % 1000) * 1000000L;
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_sec++;
            deadline.tv_nsec -= 1000000000L;
        }
    }

    pthread_mutex_lock(&f->lock);
    while (f->state == MZ_FUTURE_PENDING || f->state == MZ_FUTURE_RUNNING ||
           f->state == MZ_FUTURE_CANCEL_REQUESTED) {
        if (timeout_ms > 0) {
            if (pthread_cond_timedwait(&f->cond, &f->lock, &deadline) ==
                ETIMEDOUT) {
                rc = 0;
                break;
            }
        } else {
            pthread_cond_wait(&f->cond, &f->lock);
        }
    }
    if (f->state == MZ_FUTURE_COMPLETED || f->state == MZ_FUTURE_FAILED ||
        f->state == MZ_FUTURE_CANCELLED)
        rc = 1;
    pthread_mutex_unlock(&f->lock);
    return rc;
}

/*
 * Copies the settled outcome without disturbing it, so a child that a
 * combinator consumed is still awaitable by its own holder. Returns 1 when
 * the future is settled and the copy succeeded.
 */
int mz_future_get(mz_future *f, mz_future_value *out) {
    int ok = 0;
    if (!f || !out)
        return 0;
    memset(out, 0, sizeof *out);
    pthread_mutex_lock(&f->lock);
    if (f->state == MZ_FUTURE_COMPLETED || f->state == MZ_FUTURE_FAILED ||
        f->state == MZ_FUTURE_CANCELLED) {
        ok = value_copy(out, &f->value) == 0;
    }
    pthread_mutex_unlock(&f->lock);
    return ok;
}

int mz_future_take(mz_future *f, mz_future_value *out) {
    int ok = 0;
    if (!f || !out)
        return 0;
    memset(out, 0, sizeof *out);
    pthread_mutex_lock(&f->lock);
    if (f->has_value) {
        *out = f->value;
        memset(&f->value, 0, sizeof f->value);
        f->has_value = 0;
        ok = 1;
    } else if (f->state == MZ_FUTURE_COMPLETED) {
        ok = 1; /* completed with no payload: nothing to copy */
    }
    pthread_mutex_unlock(&f->lock);
    return ok;
}

int mz_future_cancel(mz_future *f) {
    int immediate = 0;
    if (!f)
        return 0;
    pthread_mutex_lock(&f->lock);
    if (f->state == MZ_FUTURE_PENDING) {
        f->state = MZ_FUTURE_CANCELLED;
        immediate = 1;
        /* The job will never start, so the work reference submit() took has
         * to be dropped here; otherwise a cancelled-while-queued future is
         * never freed. */
        f->cancelled_while_queued = 1;
        future_wake_waiters(f);
    } else if (f->state == MZ_FUTURE_RUNNING) {
        f->state = MZ_FUTURE_CANCEL_REQUESTED;
        immediate = 1;
    }
    pthread_mutex_unlock(&f->lock);

    if (immediate) {
        mz_future_value v;
        int queued_cancel = 0;
        memset(&v, 0, sizeof v);
        v.kind = MZ_HTTP_KIND_TRANSPORT;
        snprintf(v.error, sizeof v.error, "request cancelled");
        snprintf(v.result.error, sizeof v.result.error, "request cancelled");
        /* A queued future already reached CANCELLED; a running one is still
         * CANCEL_REQUESTED and the I/O thread will finish the job. */
        pthread_mutex_lock(&f->lock);
        /* The work item is NOT freed here. A queued job's work is still
         * referenced by its queue entry: the I/O thread pops the entry, sees
         * a non-PENDING state, drops the entry's reference and skips the job.
         * Freeing the work here would leave that job pointing at freed memory
         * and unbalance the references, which showed up as a double destroy
         * in TSan. It is freed by run_job's existing path or by
         * future_destroy when the last reference goes. */
        if (f->state == MZ_FUTURE_CANCELLED && !f->has_value) {
            f->value = v;
            f->has_value = 1;
        }
        pthread_mutex_unlock(&f->lock);
        (void)queued_cancel;
        mz_future_child_settled(f);
        /* Wake the I/O thread so it re-evaluates the queue promptly. */
        mz_future_wakeup();
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* worker pool (blocking jobs: download file writes, map forwarding)    */
/* ------------------------------------------------------------------ */

typedef struct wjob {
    void (*fn)(void *);
    void *arg;
    struct wjob *next;
} wjob;

static pthread_mutex_t g_workers_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_workers_cond = PTHREAD_COND_INITIALIZER;
static wjob *g_workers_head = NULL;
static wjob *g_workers_tail = NULL;
static pthread_t g_workers[MZ_FUTURE_WORKERS];
static int g_workers_started = 0;

static void *worker_main(void *arg) {
    (void)arg;
    for (;;) {
        wjob *job;
        pthread_mutex_lock(&g_workers_lock);
        while (!g_workers_head && !atomic_load(&g_shutting_down))
            pthread_cond_wait(&g_workers_cond, &g_workers_lock);
        if (!g_workers_head && atomic_load(&g_shutting_down)) {
            pthread_mutex_unlock(&g_workers_lock);
            return NULL;
        }
        job = g_workers_head;
        g_workers_head = job->next;
        if (!g_workers_head)
            g_workers_tail = NULL;
        pthread_mutex_unlock(&g_workers_lock);
        job->fn(job->arg);
        free(job);
    }
}

static int workers_start(void) {
    int created = 0;
    /* Held across pthread_create so a concurrent shutdown can never observe a
     * partially created pool and then join threads that are still being
     * spawned (which would leak every thread it missed). */
    pthread_mutex_lock(&g_workers_lock);
    if (g_workers_started) {
        pthread_mutex_unlock(&g_workers_lock);
        return 0;
    }
    for (int i = 0; i < MZ_FUTURE_WORKERS; i++) {
        if (pthread_create(&g_workers[i], NULL, worker_main, NULL) != 0)
            break;
        created++;
    }
    g_workers_started = created;
    pthread_mutex_unlock(&g_workers_lock);
    return created == MZ_FUTURE_WORKERS ? 0 : -1;
}

/* Queues a job for the pool. Returns -1 when the pool is unavailable. */
static int workers_submit(void (*fn)(void *), void *arg) {
    wjob *job = (wjob *)calloc(1, sizeof *job);
    if (!job)
        return -1;
    if (workers_start() != 0) {
        free(job);
        return -1;
    }
    job->fn = fn;
    job->arg = arg;
    pthread_mutex_lock(&g_workers_lock);
    if (g_workers_tail)
        g_workers_tail->next = job;
    else
        g_workers_head = job;
    g_workers_tail = job;
    pthread_cond_signal(&g_workers_cond);
    pthread_mutex_unlock(&g_workers_lock);
    return 0;
}


/* ------------------------------------------------------------------ */
/* libcurl multi bindings                                              */
/*                                                                      */
/* Every number below was read from curl 7.88.1's own headers during    */
/* development (printf of the enum values), never guessed:              */
/*   CURLM_OK = 0, CURLMSG_DONE = 1                                     */
/*   CURLMOPT_MAXCONNECTS = 6, MAX_HOST_CONNECTIONS = 7,                */
/*   MAX_TOTAL_CONNECTIONS = 13, PIPELINING = 3, CURLPIPE_MULTIPLEX = 2 */
/* ------------------------------------------------------------------ */

typedef void CURLM_T;
typedef int CURLMcode;
typedef int CURLMoption;

#define MZ_CURLM_OK 0
#define MZ_CURLMSG_DONE 1
#define MZ_CURLMOPT_MAXCONNECTS 6
#define MZ_CURLMOPT_MAX_HOST_CONNECTIONS 7
#define MZ_CURLMOPT_MAX_TOTAL_CONNECTIONS 13
#define MZ_CURLMOPT_PIPELINING 3
#define MZ_CURLPIPE_MULTIPLEX 2

/* curl's public CURLMsg: { CURLMSG msg; CURL *easy_handle; union {...} data; } */
typedef struct {
    int msg;
    void *easy_handle;
    union {
        void *whatever;
        int result;
    } data;
} mz_curl_msg;

typedef CURLM_T *(*fn_multi_init)(void);
typedef CURLMcode (*fn_multi_cleanup)(CURLM_T *);
typedef CURLMcode (*fn_multi_add)(CURLM_T *, void *);
typedef CURLMcode (*fn_multi_remove)(CURLM_T *, void *);
typedef CURLMcode (*fn_multi_perform)(CURLM_T *, int *);
typedef CURLMcode (*fn_multi_poll)(CURLM_T *, void *, int, int, int *);
typedef CURLMcode (*fn_multi_wakeup)(CURLM_T *);
typedef CURLMcode (*fn_multi_setopt)(CURLM_T *, CURLMoption, ...);
typedef mz_curl_msg *(*fn_multi_info_read)(CURLM_T *, int *);

typedef struct {
    fn_multi_init init;
    fn_multi_cleanup cleanup;
    fn_multi_add add;
    fn_multi_remove remove;
    fn_multi_perform perform;
    fn_multi_poll poll;
    fn_multi_wakeup wakeup;
    fn_multi_setopt setopt;
    fn_multi_info_read info_read;
} mz_multi_api;

static mz_multi_api g_multi;
static int g_multi_bound = 0;

/* Runs one started job. Called with the future in RUNNING state. */
static void run_job(mz_future *f);

/* ------------------------------------------------------------------ */
/* I/O thread                                                          */
/* ------------------------------------------------------------------ */

typedef struct io_entry {
    mz_future *f;              /* owned reference while attached */
    mz_http_xfer *xfer;
    int cancelled;
    struct io_entry *next;
} io_entry;

static pthread_t g_io_thread;
static int g_io_started = 0;
static CURLM_T *g_multi_handle = NULL;
static io_entry *g_io_head = NULL;
static pthread_mutex_t g_io_lock = PTHREAD_MUTEX_INITIALIZER;
static io_entry *g_pending_attach = NULL;  /* added by submitters */
static int g_io_stop = 0;

int mz_future_set_max_running(int limit) {
    int in_force;
    if (limit < 1)
        limit = 1;
    if (limit > MZ_FUTURE_MAX_LIVE)
        limit = MZ_FUTURE_MAX_LIVE;
    pthread_mutex_lock(&g_queue_lock);
    g_max_running = (size_t)limit;
    pthread_mutex_unlock(&g_queue_lock);
    /* A raised limit should admit waiting work immediately rather than at the
     * next poll tick. */
    mz_future_wakeup();
    pthread_mutex_lock(&g_queue_lock);
    in_force = (int)g_max_running;
    pthread_mutex_unlock(&g_queue_lock);
    return in_force;
}

int mz_future_max_running(void) {
    int v;
    pthread_mutex_lock(&g_queue_lock);
    v = (int)g_max_running;
    pthread_mutex_unlock(&g_queue_lock);
    return v;
}

int mz_future_on_io_thread(void) {
    return g_io_started && pthread_equal(pthread_self(), g_io_thread);
}

/* Wakes the I/O thread out of curl_multi_poll. */
void mz_future_wakeup(void) {
    if (g_multi_handle && g_multi.wakeup)
        g_multi.wakeup(g_multi_handle);
}

/* Detaches an entry from the live list and releases it. */
static void io_entry_free(io_entry *e) {
    if (!e)
        return;
    if (e->xfer) {
        if (g_multi_handle)
            g_multi.remove(g_multi_handle, mz_http_xfer_easy(e->xfer));
        mz_http_xfer_free(e->xfer);
        e->xfer = NULL;
    }
    if (e->f) {
        mz_future_release(e->f);
        e->f = NULL;
    }
    free(e);
}

/* Adds queued entries to the multi handle. Runs on the I/O thread. */
static void drain_pending_attach(void) {
    io_entry *list;
    pthread_mutex_lock(&g_io_lock);
    list = g_pending_attach;
    g_pending_attach = NULL;
    pthread_mutex_unlock(&g_io_lock);

    while (list) {
        io_entry *e = list;
        list = e->next;
        e->next = NULL;
        if (g_multi.add(g_multi_handle, mz_http_xfer_easy(e->xfer)) != MZ_CURLM_OK) {
            future_fail(e->f, MZ_HTTP_KIND_TRANSPORT,
                        "libcurl refused to start the request");
            queue_note_finished();
            io_entry_free(e);
            continue;
        }
        e->next = g_io_head;
        g_io_head = e;
    }
}

/* Collects finished transfers and completes their futures. */
/*
 * Futures waiting out a retry backoff. They are deliberately outside the
 * scheduler queue: a sleeping retry must not occupy a concurrency slot or
 * delay a fresh request. The I/O thread moves each entry back into the queue
 * once its deadline passes, and shortens its own poll timeout to match.
 */
typedef struct retry_node {
    mz_future *f;               /* owned reference */
    unsigned long long due_ms;  /* CLOCK_MONOTONIC deadline */
    struct retry_node *next;
} retry_node;

static retry_node *g_retry_head = NULL;
static pthread_mutex_t g_retry_lock = PTHREAD_MUTEX_INITIALIZER;

static unsigned long long monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000ull +
           (unsigned long long)ts.tv_nsec / 1000000ull;
}

/* Schedules `f` for another attempt; the caller's reference is transferred. */
static int retry_schedule(mz_future *f, long delay_ms) {
    retry_node *n = (retry_node *)calloc(1, sizeof *n);
    if (!n)
        return -1;
    n->f = f;
    n->due_ms = monotonic_ms() +
                (unsigned long long)(delay_ms > 0 ? delay_ms : 0);
    pthread_mutex_lock(&g_retry_lock);
    if (!g_retry_head || g_retry_head->due_ms > n->due_ms) {
        n->next = g_retry_head;
        g_retry_head = n;
    } else {
        retry_node *cur = g_retry_head;
        while (cur->next && cur->next->due_ms <= n->due_ms)
            cur = cur->next;
        n->next = cur->next;
        cur->next = n;
    }
    pthread_mutex_unlock(&g_retry_lock);
    return 0;
}

/* Milliseconds until the earliest retry is due, or -1 when none is waiting. */
static long retry_next_delay_ms(void) {
    long delay = -1;
    pthread_mutex_lock(&g_retry_lock);
    if (g_retry_head) {
        unsigned long long now = monotonic_ms();
        delay = g_retry_head->due_ms <= now
                    ? 0L
                    : (long)(g_retry_head->due_ms - now);
    }
    pthread_mutex_unlock(&g_retry_lock);
    return delay;
}

/* Moves every due retry back into the scheduler queue. */
static void drain_due_retries(void) {
    for (;;) {
        mz_future *f = NULL;
        unsigned long long now = monotonic_ms();
        pthread_mutex_lock(&g_retry_lock);
        if (g_retry_head && g_retry_head->due_ms <= now) {
            retry_node *n = g_retry_head;
            g_retry_head = n->next;
            f = n->f;
            free(n);
        }
        pthread_mutex_unlock(&g_retry_lock);
        if (!f)
            break;
        /* Cancelled while waiting: do not resubmit, just drop the reference
         * the retry queue was holding. */
        if (mz_future_state_of(f) == MZ_FUTURE_CANCELLED) {
            mz_future_release(f);
            continue;
        }
        if (queue_push(f) != 0) {
            future_fail(f, MZ_HTTP_KIND_MEMORY, "out of memory");
            mz_future_release(f);
        }
        mz_future_wakeup();
    }
}

/* Frees every queued retry at shutdown. */
static void retry_queue_drain_all(void) {
    for (;;) {
        mz_future *f = NULL;
        pthread_mutex_lock(&g_retry_lock);
        if (g_retry_head) {
            retry_node *n = g_retry_head;
            g_retry_head = n->next;
            f = n->f;
            free(n);
        }
        pthread_mutex_unlock(&g_retry_lock);
        if (!f)
            break;
        mz_future_release(f);
    }
}

/*
 * Settles a job that just finished one attempt, retrying first when the
 * failure is transient and attempts remain.
 *
 * A retry does not settle the future at all: the same future is kept alive,
 * its attempt counter is bumped and it is parked in the retry queue, so the
 * caller sees one future and one outcome however many tries it took.
 * Returns 1 when a retry was scheduled. When it returns 0 the value has been
 * handed to future_complete (ownership moved).
 */
static int settle_or_retry(mz_future *f, int had_response, long status,
                          mz_http_kind kind, mz_future_value *v) {
    mz_work *w = f->work;
    if (w && w->max_attempts > 1 && w->attempt < w->max_attempts &&
        retry_worthy(had_response, status, kind)) {
        long delay = retry_delay_ms(w);
        int attempt = w->attempt + 1;
        int parked = 0;
        /* The run loop left the future RUNNING. Put it back to PENDING so the
         * scheduler will admit it again after the backoff; otherwise the pop
         * sees RUNNING, skips it, and the retry never happens. This is the
         * one place a settled attempt is rolled back, and it happens under the
         * lock so a concurrent cancel still wins cleanly (the pop and the
         * cancel path both check the state under the same lock). */
        pthread_mutex_lock(&f->lock);
        if (f->state == MZ_FUTURE_RUNNING) {
            f->state = MZ_FUTURE_PENDING;
            w->attempt = attempt;
            parked = 1;
        }
        pthread_mutex_unlock(&f->lock);
        if (parked && retry_schedule(f, delay) == 0) {
            mz_future_value_clear(v);
            mz_future_wakeup();
            return 1;
        }
        /* Could not park it: settle this attempt with the caller's value. */
        if (parked) {
            pthread_mutex_lock(&f->lock);
            if (f->state == MZ_FUTURE_PENDING) {
                f->state = MZ_FUTURE_RUNNING;
                w->attempt = attempt - 1;
            }
            pthread_mutex_unlock(&f->lock);
        }
    }
    if (had_response && status >= 200 && status <= 299) {
        future_complete(f, MZ_FUTURE_COMPLETED, v);
    } else {
        if (had_response)
            snprintf(v->error, sizeof v->error, "HTTP %ld", status);
        future_complete(f, MZ_FUTURE_FAILED, v);
    }
    return 0;
}

static void reap_finished(void) {
    int queued = 0;
    mz_curl_msg *msg;
    while ((msg = g_multi.info_read(g_multi_handle, &queued)) != NULL) {
        if (msg->msg != MZ_CURLMSG_DONE)
            continue;
        {
            io_entry **pp = &g_io_head;
            while (*pp) {
                io_entry *e = *pp;
                if (mz_http_xfer_easy(e->xfer) == msg->easy_handle) {
                    mz_http_result res;
                    mz_future *f = e->f;
                    int rc = msg->data.result;
                    *pp = e->next;
                    e->next = NULL;

                    g_multi.remove(g_multi_handle, msg->easy_handle);
                    /* The xfer must stay alive until its body and headers
                     * have been harvested; only then is it released. */
                    /* Cancel requested while it was in flight: the caller
                     * does not want the result, so report cancellation. */
                    pthread_mutex_lock(&f->lock);
                    e->cancelled = (f->state == MZ_FUTURE_CANCEL_REQUESTED);
                    pthread_mutex_unlock(&f->lock);

                    if (!e->cancelled) {
                        memset(&res, 0, sizeof res);
                        {
                            mz_future_value v;
                            memset(&v, 0, sizeof v);
                            if (mz_http_xfer_finish(e->xfer, rc, &res) == 0) {
                                v.had_response = 1;
                                v.result = res;
                                v.kind = MZ_HTTP_KIND_OK;
                                (void)settle_or_retry(f, 1, res.status,
                                                      MZ_HTTP_KIND_OK, &v);
                            } else {
                                v.had_response = 0;
                                v.result = res;
                                v.kind = res.kind;
                                (void)settle_or_retry(f, 0, 0, res.kind, &v);
                            }
                        }
                    } else {
                        mz_future_value v;
                        memset(&v, 0, sizeof v);
                        v.kind = MZ_HTTP_KIND_TRANSPORT;
                        snprintf(v.error, sizeof v.error, "request cancelled");
                        future_complete(f, MZ_FUTURE_CANCELLED, &v);
                    }
                    mz_http_xfer_free(e->xfer);
                    e->xfer = NULL;
                    queue_note_finished();
                    mz_future_release(f);   /* the queue/job reference */
                    mz_future_release(f);   /* this entry's reference  */
                    e->f = NULL;
                    free(e);
                    /* One transfer finished: admit the next queued job. */
                    {
                        mz_future *next = queue_pop_admittable();
                        if (next) {
                            queue_note_started();
                            run_job(next);
                        }
                    }
                    break;
                }
                pp = &(*pp)->next;
            }
        }
    }
}

static void *io_main(void *arg) {
    (void)arg;
    for (;;) {
        int running = 0;
        int stop;

        drain_pending_attach();
        if (g_multi.perform(g_multi_handle, &running) != MZ_CURLM_OK)
            running = 0;
        reap_finished();
        drain_due_retries();

        /* Pull queued jobs up to the concurrency limit. */
        for (;;) {
            mz_future *f = queue_pop_admittable();
            if (!f)
                break;
            queue_note_started();
            run_job(f);
        }

        pthread_mutex_lock(&g_io_lock);
        stop = g_io_stop;
        pthread_mutex_unlock(&g_io_lock);

        if (stop && !g_io_head && !g_pending_attach && queue_length() == 0)
            break;
        {
            /* The sleep is bounded by the next retry deadline as well as by
             * the usual poll cadence, so a backoff is never rounded up to a
             * full timeout. A deadline already in the past polls with 0,
             * which returns immediately and lets the next iteration move it
             * into the queue. */
            long wait = 50;
            long retry_in = retry_next_delay_ms();
            if (!g_io_head) {
                /* Nothing in flight: stay responsive but cheap. */
                wait = queue_length() > 0 ? 1 : 250;
            }
            if (retry_in >= 0 && retry_in < wait)
                wait = retry_in;
            g_multi.poll(g_multi_handle, NULL, 0, wait, NULL);
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* job execution                                                       */
/* ------------------------------------------------------------------ */

static mz_http_request *work_request(mz_work *w) { return &w->req; }

/* Moves the work item's strings into `w->req`. The request struct handed to
 * the transport points at memory owned by the work item. */
static void work_own(mz_work *w, const mz_http_request *src) {
    w->owned_method = mz_future_strdup(src->method);
    w->owned_url = mz_future_strdup(src->url);
    w->owned_body = src->body ? (char *)malloc(src->body_len + 1) : NULL;
    if (w->owned_body && src->body)
        memcpy(w->owned_body, src->body, src->body_len + 1);
    w->owned_content_type = mz_future_strdup(src->content_type);
    w->owned_user_agent = mz_future_strdup(src->user_agent);
    w->owned_username = mz_future_strdup(src->username);
    w->owned_password = mz_future_strdup(src->password);

    w->req = *src;
    w->req.method = w->owned_method;
    w->req.url = w->owned_url;
    w->req.body = w->owned_body;
    w->req.content_type = w->owned_content_type;
    w->req.user_agent = w->owned_user_agent;
    w->req.username = w->owned_username;
    w->req.password = w->owned_password;

    if (src->header_count && src->headers) {
        w->owned_headers = (mz_http_header *)calloc(src->header_count,
                                                    sizeof *w->owned_headers);
        w->owned_header_keys = (char **)calloc(src->header_count,
                                               sizeof *w->owned_header_keys);
        w->owned_header_values = (char **)calloc(src->header_count,
                                                 sizeof *w->owned_header_values);
        if (w->owned_headers && w->owned_header_keys &&
            w->owned_header_values) {
            for (size_t i = 0; i < src->header_count; i++) {
                w->owned_header_keys[i] = mz_future_strdup(src->headers[i].key);
                w->owned_header_values[i] =
                    mz_future_strdup(src->headers[i].value);
                w->owned_headers[i].key = w->owned_header_keys[i];
                w->owned_headers[i].value = w->owned_header_values[i];
            }
            w->req.headers = w->owned_headers;
            w->req.header_count = src->header_count;
        } else {
            /* Partial allocation: drop the headers rather than half-copy. */
            w->req.headers = NULL;
            w->req.header_count = 0;
        }
    }
}

/* Download: writes the body to disk on a worker thread, then completes. */
typedef struct {
    mz_future *f;
    char *path;
    char *body;
    size_t body_len;
    int status;
} download_job;

/* Calls the progress hook for `f`, if one is installed. Always invoked from
 * a worker thread, never from the I/O thread, so a slow callback cannot stall
 * the shared event loop. The fields are read under the future lock and used
 * after unlocking; the callback is documented as not touching the future. */
static void report_progress(mz_future *f, long long received, int done) {
    mz_future_progress_fn fn = NULL;
    void *ctx = NULL;
    long long total = 0;

    if (!f)
        return;
    pthread_mutex_lock(&f->lock);
    fn = f->progress_fn;
    ctx = f->progress_ctx;
    total = f->progress_total;
    pthread_mutex_unlock(&f->lock);
    /* `done` marks the last call so a caller can distinguish a 100% update
     * from the completion itself. */
    if (fn)
        fn(f, received, total, ctx);
    (void)done;
}

/*
 * Streaming hook plumbing.
 *
 * The transport callback takes one void* context, while the future-level hook
 * is a typed function plus the caller's own context. A small cell carries both
 * and is owned by the work item, so it lives exactly as long as the job.
 */
typedef struct {
    mz_future_chunk_fn fn;
    void *ctx;
    mz_future *future;   /* passed through so the hook can tell who it is */
} chunk_cell;

static int chunk_trampoline(void *ctx, const char *data, size_t len,
                            long long received) {
    chunk_cell *cell = (chunk_cell *)ctx;
    return cell->fn(cell->future, cell->ctx, data, len, received);
}

void mz_future_set_chunk_cb(mz_future *f, mz_future_chunk_fn fn, void *ctx) {
    if (!f || !fn)
        return;
    pthread_mutex_lock(&f->lock);
    /* Only meaningful before the transfer starts: once libcurl owns the easy
     * handle the write callback is already wired. */
    if (f->work && !f->work_started) {
        f->work->chunk_fn = fn;
        f->work->chunk_ctx = ctx;
    }
    pthread_mutex_unlock(&f->lock);
}

void mz_future_set_progress(mz_future *f, mz_future_progress_fn fn, void *ctx) {
    if (!f)
        return;
    pthread_mutex_lock(&f->lock);
    if (f->state == MZ_FUTURE_PENDING || f->state == MZ_FUTURE_RUNNING) {
        f->progress_fn = fn;
        f->progress_ctx = ctx;
    }
    pthread_mutex_unlock(&f->lock);
}

static void download_run(void *arg) {
    download_job *j = (download_job *)arg;
    FILE *fp = fopen(j->path, "wb");
    size_t written = 0;
    mz_future_value v;

    memset(&v, 0, sizeof v);
    if (!fp) {
        future_fail(j->f, MZ_HTTP_KIND_INVALID, "cannot open '%s' for writing",
                    j->path);
        free(j->body);
        free(j->path);
        mz_future_release(j->f);
        free(j);
        return;
    }
    if (j->body_len) {
        /* Report as the body lands rather than once at the end, so a caller
         * can show movement on a large download. One report per 64 KiB keeps
         * the callback rate sane. */
        size_t chunk = 64u * 1024u;
        size_t off = 0;
        pthread_mutex_lock(&j->f->lock);
        j->f->progress_total = (long long)j->body_len;
        pthread_mutex_unlock(&j->f->lock);
        while (off < j->body_len) {
            size_t n = j->body_len - off < chunk ? j->body_len - off : chunk;
            size_t put = fwrite(j->body + off, 1, n, fp);
            off += put;
            written += put;
            report_progress(j->f, (long long)off, put < n);
            if (put < n)
                break;
        }
        report_progress(j->f, (long long)written, 1);
    }
    if (fclose(fp) != 0 || written != j->body_len) {
        future_fail(j->f, MZ_HTTP_KIND_INVALID,
                    "could not write the whole download to '%s'", j->path);
    } else {
        v.had_response = 1;
        v.result.code = MZ_HTTP_OK;
        v.result.kind = MZ_HTTP_KIND_OK;
        v.result.status = j->status;
        v.result.body_len = written;
        v.result.body = (char *)malloc(1);
        if (v.result.body)
            v.result.body[0] = '\0';
        future_complete(j->f, MZ_FUTURE_COMPLETED, &v);
    }
    free(j->body);
    free(j->path);
    mz_future_release(j->f);
    free(j);
}

/* Starts one job: HTTP transfers go to the I/O thread, downloads and timers
 * run on the worker pool. */
/*
 * Starts one job. Ownership rule made explicit here:
 *   - submit() took a work reference on `f`; every path below releases it
 *     exactly once, either directly or by handing it to the I/O thread
 *     (which releases it when the transfer is reaped).
 *   - the I/O thread additionally takes its own entry reference.
 */
static void run_job(mz_future *f) {
    mz_work *w = f->work;
    char err[MZ_HTTP_ERROR_CAP];

    if (!w) {
        future_fail(f, MZ_HTTP_KIND_INVALID, "future has no work attached");
        queue_note_finished();
        mz_future_release(f);   /* the queue reference, now the job's */
        return;
    }

    if (w->kind == MZ_WORK_TIMER) {
        struct timespec ts;
        ts.tv_sec = w->timer_ms / 1000;
        ts.tv_nsec = (w->timer_ms % 1000) * 1000000L;
        nanosleep(&ts, NULL);
        future_fail(f, MZ_HTTP_KIND_TIMEOUT, "timer elapsed after %ld ms",
                    w->timer_ms);
        queue_note_finished();
        mz_future_release(f);
        {
            mz_future *next = queue_pop_admittable();
            if (next) {
                queue_note_started();
                run_job(next);
            }
        }
        return;
    }

    if (w->kind == MZ_WORK_DOWNLOAD) {
        /* The transfer runs to completion here, then a worker writes the
         * file. Downloads must not hold an I/O-thread slot for the whole
         * body, and a huge body must not stall the shared event loop. */
        mz_http_xfer *x = mz_http_xfer_new(work_request(w), err, sizeof err);
        mz_http_result out;
        if (!x) {
            future_fail(f, MZ_HTTP_KIND_INVALID, "%s", err);
            queue_note_finished();
            mz_future_release(f);
            return;
        }
        if (mz_http_xfer_perform_blocking(x, &out) != 0) {
            mz_future_value v;
            memset(&v, 0, sizeof v);
            v.result = out;
            v.kind = out.kind;
            future_complete(f, MZ_FUTURE_FAILED, &v);
        } else if (out.status < 200 || out.status > 299) {
            mz_future_value v;
            memset(&v, 0, sizeof v);
            v.had_response = 1;
            v.result = out;
            snprintf(v.error, sizeof v.error, "HTTP %ld", out.status);
            future_complete(f, MZ_FUTURE_FAILED, &v);
        } else {
            download_job *j = (download_job *)calloc(1, sizeof *j);
            int queued = 0;
            if (j) {
                j->f = f;
                mz_future_retain(f);            /* the job's reference */
                j->path = mz_future_strdup(w->download_path);
                j->body = out.body;
                j->body_len = out.body_len;
                j->status = (int)out.status;
                if (j->path) {
                    out.body = NULL;            /* ownership moved to j */
                    out.body_len = 0;
                    mz_http_result_free(&out);
                    if (workers_submit(download_run, j) == 0)
                        queued = 1;
                }
                if (!queued) {
                    mz_http_result_free(&out);
                    mz_future_release(f);       /* the job's reference */
                    free(j->path);
                    free(j);
                }
            }
            if (!queued) {
                mz_http_result_free(&out);
                future_fail(f, MZ_HTTP_KIND_MEMORY, "out of memory");
            }
        }
        mz_http_xfer_free(x);
        queue_note_finished();
        mz_future_release(f);                   /* the work reference */
        return;
    }

    /* Plain HTTP: hand the transfer to the I/O thread. */
    {
        mz_http_xfer *x = mz_http_xfer_new(work_request(w), err, sizeof err);
        io_entry *e;
        if (!x) {
            future_fail(f, MZ_HTTP_KIND_INVALID, "%s", err);
            queue_note_finished();
            mz_future_release(f);
            return;
        }
        e = (io_entry *)calloc(1, sizeof *e);
        if (!e) {
            mz_http_xfer_free(x);
            future_fail(f, MZ_HTTP_KIND_MEMORY, "out of memory");
            queue_note_finished();
            mz_future_release(f);
            return;
        }
        /* Wire streaming if the caller asked for it. The trampoline reads a
         * cell owned by the work item, so nothing can dangle. */
        if (f->work && f->work->chunk_fn) {
            chunk_cell *cell = (chunk_cell *)f->work->chunk_cell;
            if (!cell) {
                cell = (chunk_cell *)calloc(1, sizeof *cell);
                f->work->chunk_cell = cell;
            }
            if (cell) {
                /* Reused across retries rather than freed and reallocated: the
                 * same work item drives every attempt, and a freed cell would
                 * leave the transport holding a dangling context. */
                cell->fn = f->work->chunk_fn;
                cell->ctx = f->work->chunk_ctx;
                cell->future = f;
                mz_http_xfer_set_chunk_cb(x, chunk_trampoline, cell);
            }
        }
        e->f = f;
        e->xfer = x;
        /* Two references cross into the I/O thread: the queue reference
         * (now owned by the job) and the entry's own. Both are released in
         * reap_finished. */
        mz_future_retain(f);
        pthread_mutex_lock(&g_io_lock);
        e->next = g_pending_attach;
        g_pending_attach = e;
        pthread_mutex_unlock(&g_io_lock);
        mz_future_wakeup();
    }
}

/* ------------------------------------------------------------------ */
/* job constructors                                                    */
/* ------------------------------------------------------------------ */

/* Attaches a work item to a fresh future and queues it. */
static mz_future *submit(mz_work *w) {
    mz_future *f;
    if (!w)
        return NULL;
    f = mz_future_new();
    if (!f) {
        work_free(w);
        return NULL;
    }
    /* The future owns the work item now. */
    f->work = w;
    /* queue_push takes the work reference that keeps the future alive
     * until the job finishes, even if the caller drops its handle. */
    if (queue_push(f) != 0) {
        future_fail(f, MZ_HTTP_KIND_MEMORY, "out of memory");
        return NULL;
    }
    mz_future_wakeup();
    return f;
}

static mz_work *work_new(mz_work_kind kind, const mz_http_request *req) {
    mz_work *w = (mz_work *)calloc(1, sizeof *w);
    if (!w)
        return NULL;
    w->kind = kind;
    if (req)
        work_own(w, req);
    return w;
}

mz_future *mz_future_http_retry(const mz_http_request *req, int attempts,
                                long base_ms) {
    mz_work *w;
    mz_future *f;
    if (mz_future_init() != 0 || !req)
        return NULL;
    w = work_new(MZ_WORK_HTTP, req);
    if (!w)
        return NULL;
    if (attempts > 1) {
        if (attempts > 10)
            attempts = 10;      /* a documented ceiling, not a silent trim */
        w->max_attempts = attempts;
        w->attempt = 1;
        w->retry_base_ms = base_ms > 0 ? base_ms : 200;
    }
    f = submit(w);
    return f;
}

mz_future *mz_future_http(const mz_http_request *req) {
    return mz_future_http_retry(req, 1, 0);
}

mz_future *mz_future_download(const mz_http_request *req, const char *path) {
    mz_work *w;
    if (mz_future_init() != 0 || !req || !path || !path[0])
        return NULL;
    w = work_new(MZ_WORK_DOWNLOAD, req);
    if (!w)
        return NULL;
    w->download_path = mz_future_strdup(path);
    if (!w->download_path) {
        work_free(w);
        return NULL;
    }
    return submit(w);
}

mz_future *mz_future_timer(long ms) {
    mz_work *w;
    if (mz_future_init() != 0)
        return NULL;
    w = work_new(MZ_WORK_TIMER, NULL);
    if (!w)
        return NULL;
    w->timer_ms = ms > 0 ? ms : 0;
    return submit(w);
}

/* ------------------------------------------------------------------ */
/* forwarding a mapped future's outcome                                */
/* ------------------------------------------------------------------ */

typedef struct {
    mz_future *dst;   /* owns one reference */
    mz_future *src;   /* owns one reference */
} forward_job;

static void forward_run(void *arg) {
    forward_job *j = (forward_job *)arg;
    mz_future_value v;
    int ok = mz_future_wait(j->src, 0);
    mz_future_state st = mz_future_state_of(j->src);
    if (ok && mz_future_take(j->src, &v)) {
        future_complete(j->dst, st == MZ_FUTURE_COMPLETED ? MZ_FUTURE_COMPLETED
                                                         : MZ_FUTURE_FAILED,
                        &v);
    } else {
        future_fail(j->dst, MZ_HTTP_KIND_TRANSPORT, "mapped future failed");
    }
    mz_future_release(j->dst);
    mz_future_release(j->src);
    free(j);
}

int mz_future_forward_when_ready(mz_future *dst, mz_future *src) {
    forward_job *j = (forward_job *)calloc(1, sizeof *j);
    if (!j)
        return -1;
    j->dst = dst;
    j->src = src;
    mz_future_retain(dst);
    mz_future_retain(src);   /* the job's own reference */
    if (workers_submit(forward_run, j) != 0) {
        mz_future_release(dst);
        mz_future_release(src);
        free(j);
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* engine lifecycle                                                    */
/* ------------------------------------------------------------------ */

static int bind_multi(void) {
    void *handle = dlopen("libcurl.so.4", RTLD_NOW | RTLD_LOCAL);
    if (!handle)
        handle = dlopen("libcurl.so", RTLD_NOW | RTLD_LOCAL);
    if (!handle)
        return -1;
#define BIND(field, name)                                                 \
    do {                                                                  \
        *(void **)(&g_multi.field) = dlsym(handle, name);                 \
        if (!g_multi.field)                                               \
            return -1;                                                    \
    } while (0)
    BIND(init, "curl_multi_init");
    BIND(cleanup, "curl_multi_cleanup");
    BIND(add, "curl_multi_add_handle");
    BIND(remove, "curl_multi_remove_handle");
    BIND(perform, "curl_multi_perform");
    BIND(poll, "curl_multi_poll");
    BIND(wakeup, "curl_multi_wakeup");
    BIND(setopt, "curl_multi_setopt");
    BIND(info_read, "curl_multi_info_read");
#undef BIND
    g_multi_bound = 1;
    return 0;
}

static void engine_start_once(void) {
    /* A restart after shutdown must clear every stop flag, or the fresh I/O
     * thread and workers would see the previous shutdown's signal. */
    g_io_stop = 0;
    atomic_store(&g_shutting_down, 0);
    if (bind_multi() != 0)
        return;
    g_multi_handle = g_multi.init();
    if (!g_multi_handle)
        return;
    /* Bounded connection pool with multiplexing where libcurl has it: the
     * multi handle reuses sockets across sequential requests and shares one
     * connection for concurrent HTTP/2 streams. */
    g_multi.setopt(g_multi_handle, MZ_CURLMOPT_MAXCONNECTS, 32L);
    g_multi.setopt(g_multi_handle, MZ_CURLMOPT_MAX_TOTAL_CONNECTIONS, 32L);
    g_multi.setopt(g_multi_handle, MZ_CURLMOPT_MAX_HOST_CONNECTIONS, 8L);
    g_multi.setopt(g_multi_handle, MZ_CURLMOPT_PIPELINING,
                   (long)MZ_CURLPIPE_MULTIPLEX);
    g_io_started = 1;
    if (pthread_create(&g_io_thread, NULL, io_main, NULL) != 0) {
        g_io_started = 0;
        g_multi.cleanup(g_multi_handle);
        g_multi_handle = NULL;
    }
}

static pthread_mutex_t g_init_lock = PTHREAD_MUTEX_INITIALIZER;

int mz_future_init(void) {
    int rc = 0;
    pthread_mutex_lock(&g_init_lock);
    if (!g_initialised) {
        /* Not pthread_once: the engine must be startable again after a
         * shutdown, and a once-guard would leave it dead forever. */
        engine_start_once();
        if (g_io_started)
            g_initialised = 1;
    }
    rc = g_initialised ? 0 : -1;
    pthread_mutex_unlock(&g_init_lock);
    return rc;
}

void mz_future_shutdown(void) {
    pthread_mutex_lock(&g_init_lock);
    if (!g_initialised) {
        pthread_mutex_unlock(&g_init_lock);
        return;
    }
    atomic_store(&g_shutting_down, 1);
    pthread_mutex_unlock(&g_init_lock);

    /* Cancel everything still queued so the I/O thread can drain.
     *
     * The registry only lends the pointer, so a reference is taken for every
     * entry before the loop starts: without it another thread can drop the
     * last reference and destroy a future mid-cancel, which the shutdown
     * tests hit as a use-after-free under TSan. */
    mz_future *held[MZ_FUTURE_MAX_LIVE];
    size_t n_held = 0;
    {
        pthread_mutex_lock(&g_registry_lock);
        for (size_t i = 0; i < g_live_count && n_held < MZ_FUTURE_MAX_LIVE;
             i++) {
            retain_locked(g_live[i]);
            held[n_held++] = g_live[i];
        }
        pthread_mutex_unlock(&g_registry_lock);

        for (size_t i = 0; i < n_held; i++) {
            mz_future_cancel(held[i]);
        }
    }

    pthread_mutex_lock(&g_io_lock);
    g_io_stop = 1;
    pthread_mutex_unlock(&g_io_lock);
    mz_future_wakeup();
    if (g_io_started)
        pthread_join(g_io_thread, NULL);
    g_io_started = 0;

    /* Stop the workers. */
    pthread_mutex_lock(&g_workers_lock);
    pthread_cond_broadcast(&g_workers_cond);
    pthread_mutex_unlock(&g_workers_lock);
    if (g_workers_started) {
        for (int i = 0; i < g_workers_started; i++)
            pthread_join(g_workers[i], NULL);
        g_workers_started = 0;
    }

    /* Retries waiting out a backoff hold a reference each; drop them before
     * the engine state they point into goes away. */
    retry_queue_drain_all();

    /* The cancellation sweep above took a reference per live future so the
     * I/O thread could not free one mid-cancel. Those references are dropped
     * only now, with the I/O thread joined: releasing them earlier races
     * reap_finished, which drops the last reference itself, and the future is
     * then destroyed twice (TSan caught exactly that). */
    for (size_t i = 0; i < n_held; i++)
        mz_future_release(held[i]);

    if (g_multi_handle) {
        io_entry *e = g_io_head;
        while (e) {
            io_entry *next = e->next;
            io_entry_free(e);
            e = next;
        }
        g_io_head = NULL;
        g_multi.cleanup(g_multi_handle);
        g_multi_handle = NULL;
    }
    pthread_mutex_lock(&g_init_lock);
    g_initialised = 0;
    pthread_mutex_unlock(&g_init_lock);
}
