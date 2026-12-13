#!/usr/bin/env python3
"""Explicitly authorized W7 check against a fresh local disposable database."""

import argparse
import http.client
import json


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--port", required=True, type=int)
    p.add_argument("--confirm-fresh-disposable-w7", action="store_true", required=True)
    args = p.parse_args()
    if not 1 <= args.port <= 65535:
        p.error("invalid loopback port")
    tests = (
        ("/write?010", 400, {"error": "invalid"}),
        ("/rollback?11", 409, {"error": "rollback"}),
        ("/fault?12", 409, {"error": "rollback"}),
        ("/write?10", 201, {"id": 10, "units": 11, "committed": True}),
        ("/write?10", 409, {"error": "conflict"}),
    )
    for path, status, result in tests:
        conn = http.client.HTTPConnection("127.0.0.1", args.port, timeout=3)
        try:
            conn.request("POST", path, body=b"")
            resp = conn.getresponse()
            if resp.headers.get_content_type() != "application/json" or (
                    resp.status, json.loads(resp.read(1024))) != (status, result):
                raise AssertionError(path)
        finally:
            conn.close()
    print("five HTTP checks passed; reconcile with observe.sql before declaring success")


if __name__ == "__main__":
    main()
