#!/usr/bin/env bash
# ============================================================
# mz_http HTTP/2 integration test — real HTTP/2 server, real sockets.
#
# Builds the module without any Mozhi runtime, starts tests/h2_server.py over
# TLS, and runs the HTTP/2 assertions through the public ABI.
#
# Why TLS: libcurl 7.88.1 reuses HTTP/2 connections over TLS (ALPN) but not
# over cleartext prior-knowledge. A production h2c server shows the same
# second-request "framing layer" failure, so this is a library limitation and
# not something the module can work around. Cleartext prior-knowledge is still
# exercised to prove the option is plumbed through, but everything that needs
# connection reuse or multiplexing runs over TLS.
#
# The certificate is self-signed for 127.0.0.1 and lives in tests/tls/. It is
# a throwaway test identity with no value outside this directory; the test
# trusts it explicitly through the module's ca_info option, which is also what
# proves that option works.
#
# Skips (exit 0 with a notice) when the `h2` Python package is missing, so a
# plain checkout without pip does not fail the whole suite.
#
# Usage:
#   bash tests/run_h2_test.sh
#   SANITIZE=address,undefined bash tests/run_h2_test.sh
# ============================================================
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
CC="${CC:-cc}"
SANITIZE="${SANITIZE:-}"
BUILD="${BUILD_DIR:-$ROOT/build/h2}"
# Pick a free port rather than a fixed one: a leftover server from an earlier
# run would otherwise answer the requests and report its own counters, which
# is exactly the confusing failure this avoids.
PORT="${MZ_HTTP_H2_PORT:-$(python3 - <<'PYPORT'
import socket
s = socket.socket()
s.bind(("127.0.0.1", 0))
print(s.getsockname()[1])
s.close()
PYPORT
)}"
CFLAGS="${CFLAGS:--O2} -std=c11 -Wall -Wextra -Wpedantic -Werror"
LDFLAGS="${LDFLAGS:-}"

if ! python3 -c 'import h2' >/dev/null 2>&1; then
    echo "== skipping HTTP/2 test: python package 'h2' is not installed"
    echo "   install it with: pip install h2"
    exit 0
fi

if [ -n "$SANITIZE" ]; then
    CFLAGS="$CFLAGS -g -O1 -fsanitize=$SANITIZE -fno-omit-frame-pointer"
    LDFLAGS="$LDFLAGS -fsanitize=$SANITIZE"
    BUILD="$BUILD/$SANITIZE"
fi

mkdir -p "$BUILD"

echo "== compiling the HTTP/2 harness with $CC ${SANITIZE:+(sanitizer: $SANITIZE)}"
# shellcheck disable=SC2086
"$CC" $CFLAGS \
    -I"$ROOT/include" -I"$ROOT/sdk/include" -I"$ROOT/src" \
    "$ROOT/tests/h2_test.c" \
    "$ROOT/src/mz_http_module.c" \
    "$ROOT/src/mz_http_util.c" \
    "$ROOT/src/mz_http_transport.c" \
    "$ROOT/src/mz_http_json.c" \
    "$ROOT/src/mz_future.c" \
    "$ROOT/sdk/mzx_value_helpers.c" \
    -ldl -lpthread $LDFLAGS -o "$BUILD/h2_test"

echo "== starting HTTP/2 TLS server on 127.0.0.1:$PORT"
python3 "$ROOT/tests/h2_server.py" "$PORT" \
    "$ROOT/tests/tls/cert.pem" "$ROOT/tests/tls/key.pem" &
SERVER_PID=$!
trap 'kill "$SERVER_PID" 2>/dev/null || true; wait "$SERVER_PID" 2>/dev/null || true' EXIT

READY=0
for _ in $(seq 1 50); do
    if python3 - "$PORT" <<'PY' 2>/dev/null
import socket, socket as s, sys
c = socket.create_connection(("127.0.0.1", int(sys.argv[1])), timeout=1)
c.close()
PY
    then
        READY=1
        break
    fi
    sleep 0.1
done
if [ "$READY" != "1" ]; then
    echo "HTTP/2 server did not start" >&2
    exit 1
fi

echo "== running HTTP/2 assertions"
ASAN_OPTIONS="${ASAN_OPTIONS:-verify_asan_link_order=0:detect_leaks=1}" \
TSAN_OPTIONS="${TSAN_OPTIONS:-halt_on_error=0:second_deadlock_stack=1}" \
    "$BUILD/h2_test" "https://127.0.0.1:$PORT" "$ROOT/tests/tls/cert.pem"
