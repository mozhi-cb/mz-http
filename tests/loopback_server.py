#!/usr/bin/env python3
"""Tiny loopback HTTP server for the mz_http transport tests.

Not part of the package; used by tests/run_core_test.sh so the harness can
exercise real sockets, redirects and bodies without touching the network.
"""
import json
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


class Handler(BaseHTTPRequestHandler):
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

    def do_GET(self):
        if self.path == "/health":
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
        elif self.path == "/empty":
            self._send(200, b"")
        else:
            self._send(404, b"not found")

    def do_POST(self):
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
    server.serve_forever()


if __name__ == "__main__":
    main()
