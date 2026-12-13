#!/usr/bin/env python3
"""Tiny wire and cancellation checks for an already-running loopback W3 endpoint."""
import argparse
import http.client
import json
import time


def invoke(port, target):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
    start = time.monotonic()
    try:
        conn.request("GET", target)
        reply = conn.getresponse()
        if reply.headers.get_content_type() != "application/json":
            raise AssertionError(f"{target}: not JSON, HTTP {reply.status}")
        return reply.status, json.loads(reply.read(1024)), time.monotonic() - start
    finally:
        conn.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, required=True)
    args = parser.parse_args()
    # Allow initial client/JIT setup to miss the 80ms budget. Never hide this
    # warmup allowance in sustained results.
    for _ in range(5):
        status, body, _ = invoke(args.port, "/ok?41")
        if (status, body) == (200, {"key": 41, "values": [123, 124, 125]}):
            break
    expected = (
        ("/ok?41", 200, {"key": 41, "values": [123, 124, 125]}),
        ("/fail?41", 502, {"error": "downstream"}),
        ("/corrupt?41", 502, {"error": "downstream"}),
        ("/slow?41", 504, {"error": "deadline"}),
        ("/mixed?41", 504, {"error": "deadline"}),
        ("/ok?041", 400, {"error": "invalid"}),
    )
    for target, status, body in expected:
        observed_status, observed_body, elapsed = invoke(args.port, target)
        print(f"{target}: {observed_status}")
        if (observed_status, observed_body) != (status, body):
            raise AssertionError((target, observed_status, observed_body, status, body))
        # Diagnostic slack for shared-host scheduling; separate from the
        # application deadline and qualification's scheduled-arrival p99.
        if status == 504 and not .055 <= elapsed < .4:
            raise AssertionError(f"deadline response did not cut short the 500 ms branch: {elapsed:.3f}s")


if __name__ == "__main__":
    main()
