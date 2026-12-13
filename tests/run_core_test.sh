#!/usr/bin/env bash
# ============================================================
# mz_http core tests — native C harness, real loopback sockets.
#
# Builds the core translation units and tests/core_test.c without any
# Mozhi runtime, starts tests/loopback_server.py on 127.0.0.1, and runs
# every assertion. This is the test leg CI runs before packaging the
# module container; the Mozhi-module test (tests/module_test.sh) covers
# the ABI binding and needs a Mozhi interpreter.
#
# Usage: bash tests/run_core_test.sh
# ============================================================
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="${BUILD_DIR:-$ROOT/build}"
CC="${CC:-cc}"
# CFLAGS/LDFLAGS let `make sanitize` build the same sources with instrumented
# code without duplicating the compile lines here.
CFLAGS="${CFLAGS:--O2}"
LDFLAGS="${LDFLAGS:-}"
PORT="${MZ_HTTP_TEST_PORT:-18097}"

mkdir -p "$BUILD"

echo "== compiling the core + harness with $CC"
"$CC" -std=c11 $CFLAGS -Wall -Wextra -Wpedantic -Werror \
    -I"$ROOT/include" -I"$ROOT/sdk/include" \
    "$ROOT/src/mz_http_util.c" \
    "$ROOT/src/mz_http_transport.c" \
    "$ROOT/src/mz_http_json.c" \
    "$ROOT/sdk/mzx_value_helpers.c" \
    "$ROOT/tests/core_test.c" \
    -ldl $LDFLAGS -o "$BUILD/core_test"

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

echo "== running assertions"
"$BUILD/core_test" "http://127.0.0.1:$PORT"

echo "== compiling the module shared library"
"$CC" -std=c11 $CFLAGS -Wall -Wextra -Wpedantic -Werror -fPIC \
    -I"$ROOT/include" -I"$ROOT/sdk/include" \
    -shared \
    -I"$ROOT/src" \
    "$ROOT/src/mz_http_module.c" \
    "$ROOT/src/mz_http_util.c" \
    "$ROOT/src/mz_http_transport.c" \
    "$ROOT/src/mz_http_json.c" \
    "$ROOT/src/mz_future.c" \
    "$ROOT/sdk/mzx_value_helpers.c" \
    -ldl -lpthread $LDFLAGS -o "$BUILD/mz-http.so"

echo "== compiling and running the ABI adapter tests"
"$CC" -std=c11 $CFLAGS -Wall -Wextra -Wpedantic -Werror \
    -I"$ROOT/include" -I"$ROOT/sdk/include" \
    "$ROOT/src/mz_http_module.c" \
    "$ROOT/src/mz_http_util.c" \
    "$ROOT/src/mz_http_transport.c" \
    "$ROOT/src/mz_http_json.c" \
    -I"$ROOT/src" \
    "$ROOT/src/mz_future.c" \
    "$ROOT/tests/module_test.c" \
    "$ROOT/sdk/mzx_value_helpers.c" \
    -ldl -lpthread $LDFLAGS -o "$BUILD/module_test"
"$BUILD/module_test" "http://127.0.0.1:$PORT"

echo "== module exports"
if command -v nm >/dev/null 2>&1; then
    for sym in mz_module_init mz_module_init2 mz_module_capabilities \
               mz_module_shutdown mz_value_free; do
        nm -D --defined-only "$BUILD/mz-http.so" | grep -Eq " T $sym\$" \
            || { echo "missing module symbol: $sym" >&2; exit 1; }
    done
fi

echo "== all core tests passed"
