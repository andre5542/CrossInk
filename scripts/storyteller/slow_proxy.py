"""HTTP proxy to :8001 that slows responses down, to watch background work.

usage: slow_proxy.py PORT [DELAY] [--rate KBPS] [--drop-at FRACTION]

DELAY      seconds to wait before each response (default 0.4).
--rate     send response bodies at about this many KB/s, like a reader's Wi-Fi.
--drop-at  cut the connection once, part way through the first large (over 4 MB) book download
           (/files), after this fraction of it (for example 0.6), as when Wi-Fi drops.
"""
import argparse, http.client, http.server, socketserver, threading, time

ap = argparse.ArgumentParser()
ap.add_argument("port", type=int)
ap.add_argument("delay", type=float, nargs="?", default=0.4)
ap.add_argument("--rate", type=float, default=0)
ap.add_argument("--drop-at", type=float, default=0)
ARGS = ap.parse_args()
UPSTREAM = ("127.0.0.1", 8001)
DROP_LOCK = threading.Lock()

class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    def log_message(self, *a): pass
    def relay(self):
        body = self.rfile.read(int(self.headers.get("Content-Length", 0) or 0))
        conn = http.client.HTTPConnection(*UPSTREAM, timeout=300)
        headers = {k: v for k, v in self.headers.items() if k.lower() not in ("host", "connection")}
        conn.request(self.command, self.path, body or None, headers)
        r = conn.getresponse(); data = r.read()
        time.sleep(ARGS.delay)
        self.send_response(r.status)
        for k, v in r.getheaders():
            if k.lower() not in ("transfer-encoding", "connection", "content-length"): self.send_header(k, v)
        self.send_header("Content-Length", str(len(data))); self.end_headers()
        drop = 0
        if ARGS.drop_at and "/files" in self.path and len(data) > 4 * 1024 * 1024:
            with DROP_LOCK:
                if ARGS.drop_at:
                    drop = int(len(data) * ARGS.drop_at); ARGS.drop_at = 0
        chunk = 16384
        for start in range(0, len(data), chunk):
            if drop and start >= drop:
                print(f"[slow-proxy] dropped {self.path} at {start} of {len(data)} bytes", flush=True)
                self.close_connection = True
                return
            self.wfile.write(data[start:start + chunk])
            if ARGS.rate: time.sleep(chunk / (ARGS.rate * 1024))
    do_GET = do_POST = do_PUT = relay

class Server(socketserver.ThreadingMixIn, http.server.HTTPServer):
    daemon_threads = True

Server(("127.0.0.1", ARGS.port), Handler).serve_forever()
