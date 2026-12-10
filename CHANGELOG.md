# Changelog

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
