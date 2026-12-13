# mz_http

Fail-closed HTTP client helpers for Mozhi, delivered as a prebuilt **MZX binary
module**. The network transport is libcurl; URLs are validated with `mz_url`
before any request is attempted. It builds fully validated request maps,
performs JSON GET/POST requests (always running `json.validate` before
`json.parse` so malformed bodies never abort), merges header maps
case-insensitively and classifies HTTP status codes.

Requests can be issued synchronously, or started as **futures** and awaited
later. The asynchronous engine is libcurl's multi interface: one I/O thread
multiplexes every in-flight transfer, so concurrency does not cost a thread per
request and unrelated requests are never blocked by a slow one.

Every function validates its arguments first and returns
`{ok: false, error: "<fn>: <message>"}` on invalid input instead of ever
triggering a native abort. The status predicates return plain booleans.

## Install

```
mz i github:mozhi-cb/mz-http@v2.1.0
```

This is a **binary-only** package: `mz` downloads the `.mzx` container that
matches the running platform, verifies its checksums and installs it. No C
compiler, no Go toolchain and no source checkout is involved, and no code is
compiled on your machine.

Supported platforms are declared in `mozhi.toml` (`[release.platforms]`):

| Platform | Asset |
| --- | --- |
| `linux-x86_64` | `mz-http-linux-x86_64.mzx` |
| `linux-aarch64` | `mz-http-linux-aarch64.mzx` |

Each release also publishes a `.sha256` sidecar next to every container and a
merged `release-manifest.json` listing every platform with its artifact hash.

### What is in the container

A `.mzx` file is an MZXL/1 container: a fixed 160-byte little-endian header, the
module's JSON manifest, then the compiled shared object with no padding. The
header records the container size, the manifest and payload offsets and lengths,
and two SHA-256 digests — one for the payload, one for the container itself.
Both are checked before the module is loaded, so a truncated or edited
container is rejected rather than executed.

## Building from source

Day-to-day development is unchanged and still works with a C toolchain only:

```
make            # build/mz-http.so
make test       # native test suite (core + ABI adapter), no Mozhi runtime needed
make sanitize   # the same suite under ASan/UBSan
make package    # wrap the library into build/mz-http-<triple>.mzx
make verify     # verify + inspect the container without executing it
```

`make package` uses `tools/mzxpkg`, a small Go program (standard library only)
that writes and verifies MZXL/1 containers, so packaging needs Go 1.21+. Tests
never require Go and never touch the network. CI runs the suite, packages a
container and binds its payload through the Mozhi ABI on every push; tagging
`vX.Y.Z` publishes the release.

### Format reference

`tools/mzxpkg` is the authoritative writer for this repository. Its layout is
pinned by `TestReferenceContainerLayout`, which rebuilds a container published
by the Mozhi toolchain from its payload and manifest and requires the result to
be byte-identical:

```sh
MZX_REFERENCE_CONTAINER=/path/to/published.mzx \
  (cd tools/mzxpkg && go test -run TestReferenceContainerLayout -v .)
```

## Quick start

```mozhi
import mz_http

let req = mz_http.build_request({
    url: "https://api.example.com/v1/items",
    method: "get",
    headers: { "X-Token": "secret", "Accept": "application/json" }
})
echo(req.ok)        # true
echo(req.method)    # GET
echo(req.headers["x-token"])    # secret

let resp = mz_http.get_json("https://api.example.com/v1/items")
if resp.ok == true {
    echo(resp.status)   # 200
    echo(resp.value)    # parsed JSON value
} else {
    echo(resp.error)
}
```

## API

### get_json(url) -> result

GETs `url` and parses the response body as JSON. On success returns
`{ok: true, value, status}` where `value` is the parsed JSON. The body is
checked with `json.validate` BEFORE `json.parse`, so invalid JSON is reported
as `{ok: false, error}` (with `status` attached) instead of aborting. Non-2xx
responses, empty bodies, transport failures and invalid URLs also return
`{ok: false, error}`.

```mozhi
let r = mz_http.get_json("https://api.example.com/v1/items")   # r.value is the parsed body
```

### status_ok(status) -> boolean

`true` for 2xx (200-299) status codes; `false` otherwise (including non-int
input).

```mozhi
mz_http.status_ok(204)    # true
```

### post_json(url, data_map) -> result

Serializes `data_map` with `json.stringify` and POSTs it with a
`Content-Type: application/json` header. On a 2xx response returns
`{ok: true, status, value}` (`value` is `null` for an empty response body).
Invalid URL, non-map data, non-2xx status or a non-JSON body return
`{ok: false, error}`.

```mozhi
mz_http.post_json("https://api.example.com/v1/items", { name: "bolt" })
```

### is_redirect(status) -> boolean

`true` for 3xx (300-399) redirect status codes.

```mozhi
mz_http.is_redirect(302)    # true
```

### merge_headers(base, extra) -> result

Copies `base` and overrides with `extra`, lowercasing every key and requiring
every value to be a string (extra wins on key collisions). Returns
`{ok: true, headers: <map>}` or `{ok: false, error}` for non-map arguments,
empty keys or non-string values.

```mozhi
mz_http.merge_headers({ "A": "1" }, { "a": "2" }).headers["a"]    # "2"
```

### build_request(spec_map) -> validated request map

Validates a request spec `{url, method?, headers?, body?, timeout?}` and
returns the flat request map `{ok: true, url, method, headers, body[,
timeout]}`. Defaults: `method` `"GET"`, `body` `""`, headers `{}`. Header keys
are lowercased and must map to string values; the URL is re-validated with
`mz_url.parse`; the method must contain only ASCII letters (it is uppercased);
the body must be a string or null; `timeout`, when present, must be a positive
int (milliseconds). Returns `{ok: false, error}` on any invalid input. No
network is touched.

```mozhi
mz_http.build_request({ url: "https://api.example.com/v1" }).method    # "GET"
```

### request(spec_map) -> result

The general form of `get_json`/`post_json`: builds the request with
`build_request`, sends it, and returns `{ok: true, status, value}` when the
body parses as JSON, `{ok: true, status, value: null}` for an empty 2xx body,
and `{ok: false, error}` otherwise. `spec.body`, when present, is sent with
`Content-Type: application/json`.

```mozhi
mz_http.request({ url: "https://api.example.com/v1/items", method: "get" })
```

### json_query(text) -> result

Parses a JSON string with the module's own strict parser and returns
`{ok: true, value}`. Non-string input, trailing garbage and over-deep documents
(>200 levels) return `{ok: false, error}` instead of aborting.

```mozhi
mz_http.json_query("[1, 2, 3]").value    # [1, 2, 3]
```

### json_stringify(value) -> string | result

Serializes any Mozhi value to compact JSON. Returns the string directly, or
`{ok: false, error}` when the value cannot be represented: an unsupported type,
a NaN or infinite float, or nesting deeper than 200 levels.

```mozhi
mz_http.json_stringify({ name: "bolt" })    # {"name":"bolt"}
```

### version() -> string

Returns the module's identity, version and ABI:

```mozhi
mz_http.version()    # "mz-http 2.1.0 (MZX binary module, ABI 1; libcurl transport)"
```

### is_client_error(status) -> boolean

`true` for 4xx (400-499) client-error status codes.

```mozhi
mz_http.is_client_error(404)    # true
```

### is_server_error(status) -> boolean

`true` for 5xx (500-599) server-error status codes.

```mozhi
mz_http.is_server_error(503)    # true
```

### describe_response(resp_map) -> human string

Renders an `http`-shaped response map (`{ok, status?, error?, headers?,
body?}`) as a one-line description:

- `ok: true` with a valid status (100-599):
  `"HTTP <status> <label>; headers: <n|none>; body: <n> chars|none"` where the
  label is `success`, `redirect`, `client error`, `server error` or
  `informational`.
- `ok` not `true`: `"Request failed: <error|unknown error>"`.

Returns `{ok: false, error}` for a non-map argument or a success map with an
invalid status.

```mozhi
mz_http.describe_response({ ok: true, status: 200, headers: {}, body: "{}" })
# "HTTP 200 success; headers: 0; body: 2 chars"
```

## Futures

An asynchronous request returns a **handle** immediately. The handle is an
integer; keep it, because it is how the request is collected.

```
spec = {"url": "https://example.test/items"}
r = mz_http.get_async(spec)      # -> {ok: true, handle: 12345, state: "pending"}
h = r.handle                     # the handle identifies this request

req = mz_http.await(h)           # blocks until it settles
if req.ok:
    print(req.body)
mz_http.release(h)               # frees the handle
```

The exports are `get_async`, `post_async`, `put_async`, `patch_async`,
`delete_async`, `request_async` (verb taken from the spec) and
`download_async`, which takes the spec and a destination path:

```
r = mz_http.download_async({"url": url}, "/tmp/body.bin")
mz_http.await(r.handle)
mz_http.release(r.handle)
```

`await(handle[, timeout_ms])` returns the same shape the synchronous exports
return: `{ok: true, status, headers, body, content_type, final_url}` on success,
and on failure `{ok: false, error, kind}` — with `status` and the body kept when
the server answered but the status was not a 2xx. A timeout while waiting
returns `{ok: false, kind: "timeout"}` and leaves the request running.

The spec is the same request map the synchronous exports take, so timeouts,
redirects, TLS options, auth and headers work identically.

### Composing futures

`all`, `race`, `any` and `all_settled` take an array of handles and return a
handle for the combined result:

```
a = mz_http.get_async({"url": u1}).handle
b = mz_http.get_async({"url": u2}).handle
both = mz_http.all([a, b])       # -> {ok: true, handle: ...}
res = mz_http.await(both.handle)
```

`all` completes when every input succeeds, `race` settles with the first input
to settle, `any` completes with the first input that succeeded, and
`all_settled` completes once all inputs have finished regardless of outcome.

### Retrying

A spec may ask for automatic retries:

```
r = mz_http.get_async({"url": url, "retries": 3, "retry_delay_ms": 200})
```

`retries` counts *extra* attempts (so 3 means up to 4 tries) and
`retry_delay_ms` is the first backoff, doubling each time and capped at 5 s.
Only failures another attempt could fix are repeated: transport errors (never
a DNS failure or a malformed URL, which do not change on a second try) and
HTTP 429 or 5xx. A 404 is returned immediately.

A retry keeps the same handle, so the caller sees one future and one outcome
however many tries it took. Waiting between attempts does not occupy a
concurrency slot, and cancelling during a backoff settles the future as
cancelled and stops the chain.

### Concurrency and backpressure

At most 32 jobs run at once by default; anything else waits in the queue rather
than being dropped or run unbounded. `mz_future_set_max_running(n)` changes
that at runtime (clamped to 1..256) and admits waiting work immediately when
raised. A C caller can lower it to keep a burst of requests from saturating a
server.

### Streaming

By default a response body is delivered only once the request settles. A C
caller that wants the bytes as they arrive can install a chunk callback with
`mz_future_set_chunk_cb(f, fn, ctx)` before the request starts; it runs on the
event-loop thread, so it must be quick, and returning 0 aborts the transfer.
The body is still buffered, so the settled value carries it as usual.

### Download progress

`download_async` writes the body to disk on a worker thread. A C caller can
watch it with `mz_future_set_progress(f, callback, ctx)`; the callback runs on
a worker (never on the event-loop thread, so it cannot stall other transfers)
and is called once per 64 KiB and once more with the final size.

### Cancelling and releasing

`cancel(handle)` asks a request to stop and returns
`{ok: true, cancelled, state}`; `cancelled` is false when the request had
already finished. `release(handle)` frees the handle and its resources. A
released handle is dead: using it again returns an error rather than reading
freed memory. Handles are a fixed pool of 64, so release the ones you are done
with — `get_async` reports a clear error rather than silently dropping work
when the pool is exhausted.

`then(handle, spec)` and `catch(handle, spec)` are declared but **not
implemented**: they return an error saying so. Chaining a follow-up request
from a worker thread would call back into the Mozhi runtime while the caller is
blocked in `await`, which the ABI serialises, so the callback form is a
deadlock rather than a feature. `await` is the supported way to sequence
requests for now.

## Testing

```
make test
```

`make test` runs three suites against a real loopback HTTP server that the
harness starts itself — nothing reaches the public network:

| Suite | Covers |
| --- | --- |
| `core_test` | request building, validation, header merging, status classification, transport |
| `module_test` | the same through the ABI, plus every async export end to end |
| `future_test` | the engine directly: concurrency, cancellation, timeouts, combinators, shutdown |

```
make sanitize         # core + module + futures under ASan and UBSan
make sanitize-thread  # the futures engine (and module path) under TSan
```

Data races are invisible to ASan, so the threaded code is checked with TSan as
well; both sanitizer targets are run in CI.

The packaged container is covered separately by
`bash tests/package_test.sh build/mz-http-<triple>.mzx`, which verifies the
container, checks its identity and exports against `mozhi.toml`, extracts the
payload and binds it through `mz_module_init`/`mz_value_free`, and proves a
binary-only install contains no source files.

## License

MIT - see [LICENSE](LICENSE).
