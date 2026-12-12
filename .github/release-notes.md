`mz_http` is a fail-closed HTTP client for Mozhi, distributed as a prebuilt
MZX binary module. Nothing is compiled on your machine.

## Install

```sh
mz i github:mozhi-cb/mz-http@v1.1.0
```

`mz install` resolves the container for the running platform, verifies its
checksums, and installs it as a binary-only package. Source files are not
shipped.

## Assets

| Asset | Platform |
| --- | --- |
| `mz-http-linux-x86_64.mzx` | Linux, x86-64 |
| `mz-http-linux-aarch64.mzx` | Linux, ARM64 |
| `*.mzx.sha256` | SHA-256 of the container beside it |
| `release-manifest.json` | every platform, its size and digest |

Each `.mzx` is an MZXL/1 container: a 160-byte header, a JSON manifest and the
module's compiled shared object. The header records both the payload's SHA-256
and the container's own SHA-256, and the module only loads if both match.

## Contents

```mozhi
import mz_http

let resp = mz_http.get_json("https://api.example.com/v1/items")
if resp.ok == true {
    echo(resp.value)
} else {
    echo(resp.error)
}
```

Thirteen exports: `get_json`, `post_json`, `request`, `build_request`,
`merge_headers`, `json_query`, `json_stringify`, `describe_response`,
`status_ok`, `is_redirect`, `is_client_error`, `is_server_error` and `version`.
Every function returns `{ok: false, error: "<fn>: <message>"}` on invalid input
instead of aborting the interpreter.

## Verification

```sh
sha256sum -c mz-http-linux-x86_64.mzx.sha256
```

The build pipeline runs the native test suite, a sanitizer build, an export
audit against this manifest, and a container test that extracts the payload and
binds it through the Mozhi ABI before anything is published.
