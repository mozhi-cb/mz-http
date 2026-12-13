/*
 * mz_future.h — module-level futures for the mz_http MZX binary module.
 *
 * A future is a handle to a value that will exist later. Handles are the
 * only thing crossing the ABI (an MZX export cannot return a pointer that
 * outlives the call), so every future operation looks the handle up in a
 * registry. The registry keeps one reference per live handle, and each
 * in-flight request keeps another, so a future is destroyed exactly once —
 * when the caller releases it and the work that feeds it has finished.
 *
 * Threading model (deliberately small):
 *   - One I/O thread per module drives a libcurl multi handle. Every
 *     asynchronous HTTP request is an easy handle added to that multi;
 *     curl_multi_poll waits for sockets, so the thread sleeps when there is
 *     no work instead of spinning.
 *   - A fixed worker pool (MZ_FUTURE_WORKERS threads) runs blocking jobs
 *     that do not fit the multi model (currently: file I/O for downloads).
 *   - Futures are protected by one mutex per future plus one registry
 *     mutex. The I/O thread never holds a future lock across a libcurl
 *     call, and callbacks run after the lock is dropped, so no callback can
 *     deadlock the engine by re-entering it.
 *
 * Cancellation: a queued request is removed before it starts. A running
 * request is cancelled by flagging the future; the I/O thread notices,
 * removes the easy handle from the multi, and completes the future as
 * cancelled. Cancelling an already-completed future is a no-op that
 * reports success (there is nothing to stop).
 *
 * Every future completes exactly once: the state machine only moves
 * PENDING/RUNNING -> terminal, and the completion path swaps the state under
 * the future's lock, so a cancel racing a completion cannot double-complete.
 */
#ifndef MZ_FUTURE_H
#define MZ_FUTURE_H

#include <stddef.h>

#include "mz_http.h"

/* Worker threads for blocking jobs. Four is enough to keep file writes off
 * the I/O thread without oversubscribing a phone-class CPU. */
#define MZ_FUTURE_WORKERS 4

/* Hard cap on simultaneously live futures and on how many may run at once.
 * The second is the scheduler's concurrency limit: further requests queue. */
#define MZ_FUTURE_MAX_LIVE 256
/* Default cap on simultaneously running jobs. A caller can lower or raise it
 * at runtime with mz_future_set_max_running (never above MZ_FUTURE_MAX_LIVE). */
#define MZ_FUTURE_MAX_RUNNING 32

/* A future's observable state. The names match the documented API and the
 * strings returned by mz_future_state_name. */
typedef enum {
    MZ_FUTURE_PENDING = 0,        /* queued, not started                  */
    MZ_FUTURE_RUNNING,            /* request in flight                    */
    MZ_FUTURE_COMPLETED,          /* a value is available                 */
    MZ_FUTURE_FAILED,             /* an error is available                */
    MZ_FUTURE_CANCEL_REQUESTED,   /* cancel() arrived, not yet acted on   */
    MZ_FUTURE_CANCELLED          /* stopped by the caller                */
} mz_future_state;

/* The settled outcome of a request: either the full response or a cause.
 * A failed future still carries status/kind when the failure came from a
 * response (HTTP 404) rather than from the transport. */
typedef struct {
    int had_response;
    mz_http_result result;     /* owns bodies/headers; free with the value */
    char error[MZ_HTTP_ERROR_CAP];
    mz_http_kind kind;
} mz_future_value;

/* Opaque to callers; defined in mz_future.c. */
typedef struct mz_future mz_future;

/* Changes the concurrency limit: how many jobs may run at once. Queued work
 * beyond the limit waits, which is the backpressure mechanism. Returns the
 * value actually in force (clamped to 1..MZ_FUTURE_MAX_LIVE). Safe to call
 * while work is in flight; a raised limit admits waiting jobs promptly. */
int mz_future_set_max_running(int limit);
int mz_future_max_running(void);

/* Engine lifecycle. mz_future_init is idempotent and thread-safe; the module
 * calls it on first use. mz_future_shutdown cancels everything outstanding,
 * joins the threads and releases the registry. */
int mz_future_init(void);
void mz_future_shutdown(void);

/* Creates a future in PENDING with no work attached; used by tests and by
 * combinators. Returns NULL when the live-future cap is reached. */
mz_future *mz_future_new(void);

/* Registers an HTTP job: the future becomes RUNNING once the scheduler
 * admits it. The request struct is copied, including header key/value
 * strings, so the caller may release its own copies immediately. */
mz_future *mz_future_http(const mz_http_request *req);

/* As mz_future_http, but a failed attempt is repeated up to `attempts` times
 * in total (1 = no retry) with exponential backoff starting at `base_ms`.
 *
 * Only failures that can plausibly succeed on a second try are repeated:
 * transport errors (with DNS and an invalid URL excepted) and the statuses
 * 429 and 5xx. A 4xx is returned to the caller as-is. The retry waits on the
 * I/O thread's timer, not on a worker, and cancellation during a backoff
 * settles the future as cancelled. */
mz_future *mz_future_http_retry(const mz_http_request *req, int attempts,
                                long base_ms);

/* Upper bound on one backoff delay, so a long retry chain stays bounded. */
#define MZ_FUTURE_RETRY_MAX_MS 5000L

/*
 * Progress reporting for a download.
 *
 * The callback runs on a worker thread, never on the I/O thread: a slow
 * callback must not be able to stall every other transfer sharing the event
 * loop. Calls for one future are serialized, so the callback needs no locking
 * for its own state, but it must not block for long and must not call back
 * into the future that invoked it. `done` is 1 on the final call.
 */
typedef void (*mz_future_progress_fn)(mz_future *f, long long received,
                                      long long total, void *ctx);

/* Requests that `fn` be called as the download body is written. Must be
 * called before the future settles; a NULL fn turns reporting off. */
void mz_future_set_progress(mz_future *f, mz_future_progress_fn fn, void *ctx);

/*
 * Streaming: delivers the response body in chunks as they arrive off the
 * socket, instead of only at completion.
 *
 * The callback runs on the I/O thread, so it must return quickly and must not
 * call any other mz_future function. Returning 0 aborts the transfer, which
 * then settles as a transport failure. The body is still buffered, so the
 * settled value carries it as usual. Must be set before the job starts;
 * setting it later has no effect on that attempt.
 */
typedef int (*mz_future_chunk_fn)(mz_future *f, void *ctx, const char *data,
                                  size_t len, long long received);
void mz_future_set_chunk_cb(mz_future *f, mz_future_chunk_fn fn, void *ctx);

/* Registers a job that writes a response body to a file once the request
 * completes (the blocking file write runs on the worker pool). */
mz_future *mz_future_download(const mz_http_request *req, const char *path);

/* Registers a job that fails after `ms`, for timeout tests and combinators. */
mz_future *mz_future_timer(long ms);

/* Cancels: queued futures are completed as CANCEL_REQUESTED/CANCELLED
 * immediately; running ones are flagged for the I/O thread. Returns 1 when
 * the future ended up cancelled, 0 when it had already settled. */
int mz_future_cancel(mz_future *f);

/* State snapshot. Safe from any thread. */
mz_future_state mz_future_state_of(mz_future *f);

/* Blocks until the future settles or `timeout_ms` elapses (0 = forever).
 * Returns 1 when settled, 0 on timeout. Blocking inside the I/O thread is
 * refused with -1 to make a deadlock impossible. */
int mz_future_wait(mz_future *f, long timeout_ms);

/* Copies the settled outcome into `out` and returns 1, or returns 0 when the
 * future is not settled. The caller owns out->result and must release it
 * with mz_future_value_clear. */
int mz_future_take(mz_future *f, mz_future_value *out);

/* Copies the settled outcome without consuming it, so futures used as
 * combinator inputs remain awaitable. Returns 1 on success. */
int mz_future_get(mz_future *f, mz_future_value *out);
void mz_future_value_clear(mz_future_value *v);

/* Releases one caller reference; the object dies when the last reference
 * (caller or in-flight work) goes away. */
void mz_future_release(mz_future *f);

/* Retains an extra caller reference (used by combinators holding children). */
void mz_future_retain(mz_future *f);

/* Combinators. Each returns a new future:
 *   mz_future_all     completes when every input settles; fails if any did.
 *   mz_future_race    settles with the first input to settle.
 *   mz_future_any     completes with the first input that COMPLETED; fails
 *                     only if every input failed.
 *   mz_future_settled completes when every input settles, never fails;
 *                     the value lists each outcome.
 * `futures` is an array of `count` retained-by-the-caller pointers; the
 * combinator takes its own references, so the caller still releases its
 * handles.
 */
mz_future *mz_future_all(mz_future **futures, size_t count);
mz_future *mz_future_race(mz_future **futures, size_t count);
mz_future *mz_future_any(mz_future **futures, size_t count);
mz_future *mz_future_settled(mz_future **futures, size_t count);

/* Applies `fn` to one input's outcome and returns a future for the result.
 * `on_error` runs when the input failed. Both callbacks receive the outcome
 * and return a newly allocated future the combinator adopts (or NULL to
 * pass the outcome through unchanged). Run on whichever thread settles the
 * input, after the input's own state is final. */
typedef mz_future *(*mz_future_map_fn)(const mz_future_value *in, void *ctx);
mz_future *mz_future_then(mz_future *input, mz_future_map_fn fn, void *ctx);
mz_future *mz_future_catch(mz_future *input, mz_future_map_fn fn, void *ctx);

/* True when the calling thread is the engine's I/O thread. */
int mz_future_on_io_thread(void);

/* Diagnostics for tests and shutdown: live futures and the highest number
 * that have ever been live at once. */
size_t mz_future_live_count(void);
size_t mz_future_peak_live(void);
void mz_future_dump_live(void);   /* test diagnostic */

#endif /* MZ_FUTURE_H */
