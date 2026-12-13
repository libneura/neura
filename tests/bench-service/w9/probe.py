#!/usr/bin/env python3
"""Bounded W9 correctness probes against a single owned loopback endpoint."""

import argparse
from contextlib import contextmanager
import http.client
import json
from pathlib import Path
import socket
import sys
import threading
import time

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from stream_contract import BLOCK_BYTES, require_block  # noqa: E402

PROBE_SECONDS = 5
RECEIVE_BUFFER = 16384


@contextmanager
def call(port, path, *, narrow=False):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=PROBE_SECONDS)
    watchdog = None
    response = None
    try:
        if narrow:
            conn.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            conn.sock.settimeout(PROBE_SECONDS)
            conn.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, RECEIVE_BUFFER)
            conn.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            conn.sock.connect(("127.0.0.1", port))
        else:
            conn.connect()
        raw = conn.sock
        def stop():
            try:
                raw.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
        watchdog = threading.Timer(PROBE_SECONDS, stop)
        watchdog.start()
        conn.auto_open = 0
        conn.request("GET", path, headers={"Connection": "close"})
        response = conn.getresponse()
        yield response
    finally:
        if watchdog is not None:
            watchdog.cancel()
            watchdog.join()
        if response is not None:
            response.close()
        conn.close()


def stream_head(response):
    if (response.status != 200 or response.headers.get_content_type() != "application/octet-stream"
            or not response.chunked or response.headers.get("Content-Length") is not None):
        raise ValueError("expected an HTTP/1.1 chunked binary stream")


def ping(port):
    with call(port, "/ping") as response:
        if response.status != 200 or json.loads(response.read(64)) != {"ok": True}:
            raise ValueError("independent ping failed")


def check(port):
    # First chunk must arrive before the producer's deliberate pause ends.
    with call(port, "/early?3") as response:
        stream_head(response)
        require_block(0, response.read(BLOCK_BYTES))
        first = time.monotonic()
        for index in (1, 2):
            require_block(index, response.read(BLOCK_BYTES))
        if response.read(1) or time.monotonic() - first < .10:
            raise ValueError("no visible separation after the first streamed block")
    with call(port, "/stream?128", narrow=True) as response:
        stream_head(response)
        for index in range(128):
            require_block(index, response.read(BLOCK_BYTES))
            if index == 0:
                # Hold one live stream while a second request still completes.
                ping(port)
            if index % 8 == 0:
                time.sleep(.015)
        if response.read(1):
            raise ValueError("trailing bytes after the slow stream")
    # Bound advertised bytes to 4 MiB; consume one block and close the peer,
    # with no waits for a server-side cancellation assertion we cannot see.
    with call(port, "/stream?1024", narrow=True) as response:
        stream_head(response)
        require_block(0, response.read(BLOCK_BYTES))
        time.sleep(.05)
    ping(port)
    with call(port, "/stream?2049") as response:
        if response.status != 400 or json.loads(response.read(64)) != {"error": "invalid"}:
            raise ValueError("out-of-range stream size was not rejected")
    print("W9 early bytes, 128 paced blocks, isolated ping, disconnect follow-up and size cap passed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", required=True, type=int)
    args = parser.parse_args()
    if not 1 <= args.port <= 65535:
        parser.error("invalid loopback port")
    check(args.port)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
