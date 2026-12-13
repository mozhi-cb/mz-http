#!/usr/bin/env bash
# ============================================================
# mz_http futures tests — native C harness, real loopback sockets.
#
# Builds mz_future.c with its transport dependencies but without any Mozhi
# runtime, starts tests/loopback_server.py on 127.0.0.1, and runs every
# assertion. The futures engine dlopen()s libcurl, so the binary links
# libpthread and libdl only.
#
# The same script backs `make test` and `make sanitize`; SANITIZE=thread
# switches the instrumentation to TSan, which is what validates the
# thread-safety claims in mz_future.c (ASan cannot see races).
#
# Usage:
#   bash tests/run_future_test.sh              # plain build
#   SANITIZE=address,undefined bash tests/...  # ASan + UBSan
#   SANITIZE=thread bash tests/run_future_test.sh
# ============================================================
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
CC="${CC:-cc}"
SANITIZE="${SANITIZE:-}"
BUILD="${BUILD_DIR:-$ROOT/build/future}"
PORT="${MZ_HTTP_TEST_PORT:-18098}"
# mz_future.h lives in src/, not include/: it is the internal engine header,
# not part of the public module ABI.
CFLAGS="${CFLAGS:--O2} -std=c11 -Wall -Wextra -Wpedantic -Werror"
LDFLAGS="${LDFLAGS:-}"

if [ -n "$SANITIZE" ]; then
    CFLAGS="$CFLAGS -g -O1 -fsanitize=$SANITIZE -fno-omit-frame-pointer"
    LDFLAGS="$LDFLAGS -fsanitize=$SANITIZE"
    BUILD="$BUILD/$SANITIZE"
fi

mkdir -p "$BUILD"

echo "== compiling the futures harness with $CC ${SANITIZE:+(sanitizer: $SANITIZE)}"
# shellcheck disable=SC2086
"$CC" $CFLAGS \
    -I"$ROOT/include" -I"$ROOT/sdk/include" -I"$ROOT/src" \
    "$ROOT/src/mz_future.c" \
    "$ROOT/src/mz_http_util.c" \
    "$ROOT/src/mz_http_transport.c" \
    "$ROOT/src/mz_http_json.c" \
    "$ROOT/sdk/mzx_value_helpers.c" \
    "$ROOT/tests/future_test.c" \
    -ldl -lpthread $LDFLAGS -o "$BUILD/future_test"

echo "== starting loopback server on 127.0.0.1:$PORT"
python3 "$ROOT/tests/loopback_server.py" "$PORT" &
SERVER_PID=$!
trap 'kill "$SERVER_PID" 2>/dev/null || true; wait "$SERVER_PID" 2>/dev/null || true' EXIT

READY=0
for _ in $(seq 1 50); do
    if python3 - "$PORT" <<'PY' 2>/dev/null
import socket, sys
s = socket.create_connection(("127.0.0.1", int(sys.argv[1])), timeout=1)
s.close()
PY
    then
        READY=1
        break
    fi
    sleep 0.1
done
if [ "$READY" != "1" ]; then
    echo "loopback server did not start" >&2
    exit 1
fi

echo "== running futures assertions"
# The engine dlopen()s libcurl, which happens before ASan's runtime
# initialises its interceptors; verify_asan_link_order would otherwise abort
# a perfectly sound binary.
ASAN_OPTIONS="${ASAN_OPTIONS:-verify_asan_link_order=0:detect_leaks=1}" \
TSAN_OPTIONS="${TSAN_OPTIONS:-halt_on_error=0:second_deadlock_stack=1}" \
    "$BUILD/future_test" "http://127.0.0.1:$PORT"
