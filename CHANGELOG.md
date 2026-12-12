# Changelog

## 1.1.0 - 2026-12-12

### Changed
- **Binary release.** `mz-http` is now distributed as a prebuilt MZX module.
  `mz i github:mozhi-cb/mz-http` downloads and verifies a `.mzx` container for
  the running platform; it no longer resolves or compiles source, and the
  package installs without a C compiler, Go toolchain or source checkout.
- The transport moved from the native `http` module to libcurl, so the module
  no longer depends on any other Mozhi package at runtime.
- `get_json` and `post_json` accept either a URL string or a full request spec
  map as their first argument (`{url, method?, headers?, body?, timeout?}`), so
  the same helpers cover custom methods, headers and timeouts.

### Added
- `request(spec_map)`: the general request form behind `get_json`/`post_json`.
- `json_query(text)`: strict JSON parsing with byte-offset error reporting.
- `json_stringify(value)`: compact JSON serialization of any Mozhi value.
- `version()`: `"mz-http 1.1.0 (MZX binary module, ABI 1; libcurl transport)"`.
- `tools/mzxpkg`: an MZXL/1 container writer/verifier (`build`, `verify`,
  `inspect`, `abi`) using only the Go standard library. `make package` wraps
  the compiled library with it, and `make verify` re-checks the result without
  executing it.
- `.github/workflows/release.yml`: builds one container per platform on
  `ubuntu-latest` and `ubuntu-24.04-arm`, runs the native suite, cross-checks
  the compiled exports against `mozhi.toml`, tests the packaged container by
  binding its payload through the Mozhi ABI, and publishes the release with
  `.sha256` sidecars and a per-platform `release-manifest.json`.
- `tests/package_test.sh`: proves a container is a faithful binary-only package
  — integrity, identity and export agreement, payload extraction and `dlopen`,
  and that a simulated install ships no source files.

### Fixed
- Request bodies larger than 8 MiB, response bodies larger than 64 MiB and
  header sets beyond 64 entries are rejected with `{ok: false, error}` rather
  than truncated.

## 1.0.0 - 2026-12-10

### Added
- `build_request`: validated request maps with mz_url-backed URL validation,
  default method/body/headers, lowercased header keys and optional timeout.
- `get_json` / `post_json`: JSON HTTP helpers that always run `json.validate`
  before `json.parse` and report failures as `{ok: false, error}` results.
- `merge_headers`: case-insensitive header merging with strict string values.
- `status_ok`, `is_redirect`, `is_client_error`, `is_server_error`: status
  classification predicates.
- `describe_response`: one-line human rendering of response maps.
- Fail-closed convention throughout: invalid input never reaches the native
  `http` module and never aborts.
