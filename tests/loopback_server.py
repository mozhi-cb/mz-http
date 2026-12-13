#!/usr/bin/env python3
"""Tiny loopback HTTP server for the mz_http transport tests.

Not part of the package; used by tests/run_core_test.sh so the harness can
exercise real sockets, redirects and bodies without touching the network.
"""
import json
import threading
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


class Handler(BaseHTTPRequestHandler):
    # A cancelled request closes the socket while the server is still writing.
    # That is exactly what the cancellation tests provoke, so it must not
    # dump a traceback that looks like a failure during a green run.
    def handle_one_request(self):
        try:
            BaseHTTPRequestHandler.handle_one_request(self)
        except (BrokenPipeError, ConnectionResetError):
            self.close_connection = True

    protocol_version = "HTTP/1.1"

    def log_message(self, *args):  # keep test output clean
        pass

    def _send(self, status, body=b"", content_type="text/plain"):
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if body:
            self.wfile.write(body)

    def _body(self):
        length = int(self.headers.get("Content-Length", "0"))
        return self.rfile.read(length) if length else b""

    def _echo_method(self, body=None):
        """Reports method + headers + body so tests can assert all three.

        The caller may pass a body it already read: reading the socket twice
        would block forever on a drained request.  """
        if body is None:
            body = self._body()
        doc = {
            "method": self.command,
            "path": self.path,
            "body_len": len(body),
            "body": body.decode("utf-8", "replace"),
            "x-test": self.headers.get("X-Test"),
            "content_type": self.headers.get("Content-Type"),
            "user_agent": self.headers.get("User-Agent"),
            "authorization": "yes" if self.headers.get("Authorization") else None,
        }
        self._send(200, json.dumps(doc).encode(), "application/json")

    def do_PUT(self):
        self._echo_method()

    def do_PATCH(self):
        self._echo_method()

    def do_DELETE(self):
        self._echo_method()

    def do_OPTIONS(self):
        self._echo_method()

    def do_GET(self):
        if self.path == "/headers":
            body = b"set"
            self.send_response(200)
            self.send_header("Content-Type", "text/plain; charset=utf-8")
            self.send_header("X-Custom-Header", "custom-value")
            self.send_header("X-Second", "two")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        elif self.path == "/slow":
            import time
            time.sleep(2)
            self._send(200, b"late")
        elif self.path == "/health":
            self._send(200, b"OK")
        elif self.path == "/json":
            self._send(200, json.dumps({"items": [1, 2, 3], "ok": True}).encode(),
                       "application/json")
        elif self.path == "/redirect":
            self.send_response(302)
            self.send_header("Location", "/health")
            self.send_header("Content-Length", "0")
            self.end_headers()
        elif self.path.startswith("/status/"):
            try:
                code = int(self.path.rsplit("/", 1)[1])
            except ValueError:
                code = 400
            self._send(code, b"status")
        elif self.path.startswith("/flaky/"):
            # /flaky/<fails>/<window>: respond 503 for `fails` of every
            # `window` requests, so a retry policy can be observed converging.
            try:
                fails, window = (int(x) for x in
                                 self.path.rsplit("/", 2)[1:])
            except ValueError:
                fails, window = 1, 2
            if window < 1:
                window = 1
            with self.server.counter_lock:
                n = self.server.request_counts.get(self.path, 0) + 1
                self.server.request_counts[self.path] = n
            if (n - 1) % window < fails:
                self._send(503, b"try again")
            else:
                self._send(200, b"recovered")
        elif self.path.startswith("/counted/"):
            # /counted/<status>: always answers <status> and counts hits.
            try:
                code = int(self.path.rsplit("/", 1)[1])
            except ValueError:
                code = 500
            with self.server.counter_lock:
                key = self.path
                n = self.server.request_counts.get(key, 0) + 1
                self.server.request_counts[key] = n
            self._send(code, b"counted:%d" % n)
        elif self.path == "/big":
            # 300 KiB of deterministic bytes, for download/progress tests.
            self._send(200, bytes((i * 7 + 3) & 0xFF for i in range(300 * 1024)),
                       "application/octet-stream")
        elif self.path == "/empty":
            self._send(200, b"")
        else:
            self._send(404, b"not found")

    def do_POST(self):
        if self.path in ("/method", "/reflect"):
            length = int(self.headers.get("Content-Length", "0"))
            body = self.rfile.read(length) if length else b""
            if self.path == "/reflect":
                self._send(200, body, "application/json")
                return
            self._echo_method(body)
            return
        length = int(self.headers.get("Content-Length", "0"))
        body = self.rfile.read(length) if length else b""
        if self.path == "/echo":
            self._send(200, b"echo:%d" % len(body))
        elif self.path == "/reflect":
            self._send(200, body, "application/json")
        else:
            self._send(404, b"not found")


def main():
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 18080
    server = ThreadingHTTPServer(("127.0.0.1", port), Handler)
    # Per-path hit counters for the retry tests.
    server.request_counts = {}
    server.counter_lock = threading.Lock()
    server.serve_forever()


if __name__ == "__main__":
    main()
