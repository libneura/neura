#!/usr/bin/env python3
"""Local three-server, bounded test fixture; not a production load generator."""

from concurrent.futures import ThreadPoolExecutor
from http.server import BaseHTTPRequestHandler, HTTPServer
import json
import re
import signal
import threading
import time

KEY = re.compile(r"0|[1-9][0-9]{0,5}")


class Server(HTTPServer):
    request_queue_size = 32

    def __init__(self, branch):
        super().__init__(("127.0.0.1", 0), Handler)
        self.branch = branch
        self.active = threading.BoundedSemaphore(32)
        self.threads = ThreadPoolExecutor(max_workers=16)

    def process_request(self, sock, address):
        if not self.active.acquire(blocking=False):
            # Shed sockets without blocking the accept loop.
            self.shutdown_request(sock)
            return
        self.threads.submit(self.serve, sock, address)

    def serve(self, sock, address):
        try:
            sock.settimeout(1)
            self.finish_request(sock, address)
        except OSError:
            pass
        finally:
            self.shutdown_request(sock)
            self.active.release()


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def do_GET(self):
        mode, _, raw = self.path.partition("?")
        branch = self.server.branch
        if mode not in ("/ok", "/fail", "/slow", "/mixed", "/corrupt") or not KEY.fullmatch(raw):
            status, body = 400, b"invalid"
        elif (mode == "/slow" or mode == "/mixed") and branch == 2:
            time.sleep(.5)
            status, body = 200, str(int(raw) * 3 + branch).encode()
        elif (mode == "/fail" or mode == "/mixed") and branch == 1:
            status, body = 503, b"unavailable"
        elif mode == "/corrupt" and branch == 0:
            status, body = 200, b"incorrect"
        else:
            time.sleep((branch + 1) * .002)
            status, body = 200, str(int(raw) * 3 + branch).encode()
        self.close_connection = True
        self.send_response(status)
        self.send_header("Content-Type", "text/plain")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):
        pass


def main():
    servers = [Server(branch) for branch in range(3)]
    try:
        for server in servers:
            threading.Thread(target=server.serve_forever, daemon=True).start()
        print(json.dumps([server.server_port for server in servers]), flush=True)
        signal.pause()
    finally:
        for server in servers:
            server.shutdown()
            server.threads.shutdown()
            server.server_close()


if __name__ == "__main__":
    main()
