#!/usr/bin/env python3
"""Low-rate W4 edge-case wire checks against a numeric loopback port."""
import argparse
import http.client
import json


def call(port, method, path, data):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
    try:
        conn.request(method, path, body=data, headers={"Content-Type": "text/plain"})
        response = conn.getresponse()
        if response.headers.get_content_type() != "application/json":
            raise AssertionError(f"expected JSON, received HTTP {response.status}")
        return response.status, json.loads(response.read(1024))
    finally:
        conn.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, required=True)
    args = parser.parse_args()
    sample = b"0\n1\n255\n256\n999999999\n"
    status, body = call(args.port, "POST", "/digest", sample)
    if (status, body) != (200, {
            "count": 5,
            "sha256": "a40205131f3442853c3e8938281258a820b1da3bf3e83b573a69feb161fc9445"}):
        raise AssertionError((status, body))
    status, body = call(args.port, "POST", "/digest", sample.replace(b"255", b"257"))
    if status != 200 or body["count"] != 5 or body["sha256"] == (
            "a40205131f3442853c3e8938281258a820b1da3bf3e83b573a69feb161fc9445"):
        raise AssertionError("changed input must change the hash")
    status, body = call(args.port, "POST", "/digest", b"1\n" * 128)
    if status != 200 or body["count"] != 128:
        raise AssertionError((status, body))
    bad = (
        ("GET", "/digest", None),
        ("POST", "/digest?ignored", b"1\n"),
        ("POST", "/digest", b""),
        ("POST", "/digest", b"1"),
        ("POST", "/digest", b"01\n"),
        ("POST", "/digest", b"1\r\n"),
        ("POST", "/digest", b"-1\n"),
        ("POST", "/digest", b"1000000000\n"),
        ("POST", "/digest", b"\xff\n"),
        ("POST", "/digest", b"1\n\n"),
        ("POST", "/digest", b"1\n" * 129),
        ("POST", "/digest", b"0" * 4097),
    )
    for method, path, data in bad:
        result = call(args.port, method, path, data)
        if result != (400, {"error": "invalid"}):
            raise AssertionError((method, path, len(data or b""), result))
    print(f"3 valid, {len(bad)} malformed W4 cases")


if __name__ == "__main__":
    main()
