# mz_http

Fail-closed HTTP client helpers for Mozhi, built on top of the native `http`
module with URL validation delegated to `mz_url`. It builds fully validated
request maps, performs JSON GET/POST requests (always running
`json.validate` before `json.parse` so malformed bodies never abort),
merges header maps case-insensitively and classifies HTTP status codes.

Every function validates its arguments first and returns
`{ok: false, error: "<fn>: <message>"}` on invalid input instead of ever
triggering a native abort. The status predicates return plain booleans.

## Install

```
mz i github:mozhi-cb/mz-http@v1.0.0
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

## Testing

```
mz test
```

Tests never touch the network: they exercise request building and validation,
header merging, status classification and the description of canned response
maps, plus the pre-network validation failures of `get_json`/`post_json`.

## License

MIT - see [LICENSE](LICENSE).
