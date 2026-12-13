#!/usr/bin/env python3
"""Minimal HTTP/2 (h2c, prior-knowledge) server for the transport tests.

Why this exists: the loopback server is HTTP/1.1 only, so nothing in the suite
ever exercised multiplexing. This speaks real HTTP/2 over cleartext with prior
knowledge (no upgrade dance), which is what CURL_HTTP_VERSION_2_PRIOR_KNOWLEDGE
asks libcurl for.

It is deliberately small: a fixed set of routes, no TLS, no flow-control
window tuning beyond the library defaults. It records per-stream request counts
so a test can prove that concurrent requests actually shared one connection
(by observing that only ONE socket was accepted while N streams completed).

Not part of the package; run by tests/run_h2_test.sh.
"""
import sys
import threading
import time

import h2.config
import h2.connection
import h2.events
import socket


class H2Server:
    def __init__(self, port, certfile=None, keyfile=None):
        self.port = port
        self.certfile = certfile
        self.keyfile = keyfile
        self.ssl_ctx = None
        if certfile:
            import ssl as _ssl
            self.ssl_ctx = _ssl.SSLContext(_ssl.PROTOCOL_TLS_SERVER)
            self.ssl_ctx.load_cert_chain(certfile, keyfile or certfile)
            # ALPN lets libcurl negotiate h2 the way it does in production.
            self.ssl_ctx.set_alpn_protocols(["h2", "http/1.1"])
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("127.0.0.1", port))
        self.sock.listen(16)
        self.lock = threading.Lock()
        self.connections = 0          # accepted TCP connections
        self.streams = 0              # completed request streams
        self.requests = {}            # path -> count
        self.stop_flag = False

    # ---- routing -----------------------------------------------------
    @staticmethod
    def route(path):
        """Returns (status, body, content_type, delay_seconds)."""
        if path == "/health":
            return 200, b"OK", "text/plain", 0.0
        if path == "/stats":
            return 200, b"{}", "application/json", 0.0   # filled in by caller
        if path == "/json":
            return 200, b'{"items":[1,2,3],"ok":true}', "application/json", 0.0
        if path.startswith("/slow/"):
            try:
                ms = int(path.rsplit("/", 1)[1])
            except ValueError:
                ms = 100
            return 200, b"late", "text/plain", ms / 1000.0
        if path.startswith("/big/"):
            try:
                kib = int(path.rsplit("/", 1)[1])
            except ValueError:
                kib = 64
            # Deterministic bytes so a test can verify the body end to end.
            return (200, bytes((i * 31 + 7) & 0xFF for i in range(kib * 1024)),
                    "application/octet-stream", 0.0)
        if path.startswith("/status/"):
            try:
                code = int(path.rsplit("/", 1)[1])
            except ValueError:
                code = 400
            return code, b"status", "text/plain", 0.0
        return 404, b"not found", "text/plain", 0.0

    def respond(self, h2conn, conn, sid, status, body, ctype):
        h2conn.send_headers(sid, [
            (":status", str(status)),
            ("content-type", ctype),
            ("content-length", str(len(body))),
        ])
        off = 0
        step = 16384
        while off < len(body):
            chunk = body[off:off + step]
            last = off + step >= len(body)
            h2conn.send_data(sid, chunk, end_stream=last)
            off += step
            conn.sendall(h2conn.data_to_send())
        if not body:
            h2conn.send_data(sid, b"", end_stream=True)
        conn.sendall(h2conn.data_to_send())
        with self.lock:
            self.streams += 1

    # ---- one connection ---------------------------------------------
    def serve_conn(self, conn):
        conn.settimeout(30)
        cfg = h2.config.H2Configuration(client_side=False,
                                        header_encoding="utf-8")
        h2conn = h2.connection.H2Connection(config=cfg)
        h2conn.local_settings.max_concurrent_streams = 64
        h2conn.initiate_connection()
        conn.sendall(h2conn.data_to_send())
        pending = []          # (stream_id, deliver_at, status, body, ctype)
        try:
            while not self.stop_flag:
                # Deliver any responses whose delay has elapsed.
                now = time.monotonic()
                ready = [p for p in pending if p[1] <= now]
                pending = [p for p in pending if p[1] > now]
                for sid, _at, status, body, ctype in ready:
                    self.respond(h2conn, conn, sid, status, body, ctype)

                wait = 0.1
                if pending:
                    wait = max(0.005, min(wait, min(p[1] for p in pending) - now))
                conn.settimeout(wait)
                try:
                    data = conn.recv(65535)
                except socket.timeout:
                    continue
                except OSError:
                    break
                if not data:
                    break
                for event in h2conn.receive_data(data):
                    if isinstance(event, h2.events.ConnectionTerminated):
                        return
                    if isinstance(event, h2.events.StreamReset):
                        pending = [p for p in pending
                                   if p[0] != event.stream_id]
                        continue
                    if isinstance(event, h2.events.DataReceived):
                        # Acknowledge as data arrives, or the peer's
                        # flow-control window never reopens and it will not
                        # reuse this connection for another request.
                        h2conn.acknowledge_received_data(
                            event.flow_controlled_length, event.stream_id)
                        continue
                    if isinstance(event, h2.events.RequestReceived):
                        hdrs = dict(event.headers)
                        path = hdrs.get(":path", "/")
                        with self.lock:
                            self.requests[path] = self.requests.get(path, 0) + 1
                        status, body, ctype, delay = self.route(path)
                        if path == "/stats":
                            import json as _json
                            with self.lock:
                                body = _json.dumps(
                                    {"connections": self.connections,
                                     "streams": self.streams}).encode()
                        if delay:
                            pending.append((event.stream_id,
                                            time.monotonic() + delay,
                                            status, body, ctype))
                        else:
                            self.respond(h2conn, conn, event.stream_id, status,
                                         body, ctype)
                # Flush whatever h2 queued (SETTINGS ack, WINDOW_UPDATE,
                # PING response) before going back to recv. libcurl closes a
                # connection whose SETTINGS are never acknowledged and reports
                # it as a framing error on the next request.
                conn.sendall(h2conn.data_to_send())
        except (ConnectionResetError, BrokenPipeError, OSError):
            pass
        finally:
            try:
                conn.close()
            except OSError:
                pass

    def accept_loop(self):
        self.sock.settimeout(1.0)
        while not self.stop_flag:
            try:
                conn, _addr = self.sock.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            if self.ssl_ctx is not None:
                try:
                    conn = self.ssl_ctx.wrap_socket(conn, server_side=True)
                except (OSError, ValueError):
                    continue
                if conn.selected_alpn_protocol() == "http/1.1":
                    # Only h2 is implemented here; make a 1.1 client fail
                    # loudly instead of feeding it HTTP/2 frames.
                    conn.close()
                    continue
            with self.lock:
                self.connections += 1
            threading.Thread(target=self.serve_conn, args=(conn,),
                             daemon=True).start()

    def start(self):
        t = threading.Thread(target=self.accept_loop, daemon=True)
        t.start()
        return self


def main():
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 18100
    server = H2Server(port, certfile=sys.argv[2] if len(sys.argv) > 2 else None,
                      keyfile=sys.argv[3] if len(sys.argv) > 3 else None).start()
    try:
        while True:
            time.sleep(0.5)
    except KeyboardInterrupt:
        server.stop_flag = True


if __name__ == "__main__":
    main()
