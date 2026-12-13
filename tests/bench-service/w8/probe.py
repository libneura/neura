#!/usr/bin/env python3
"""W8 local key setup and tiny authentication/authorization conformance probe."""

import argparse
import http.client
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from auth_contract import create_keys, read_keys, sign, validate_auth  # noqa: E402
from w1 import unique_fields  # noqa: E402


def probe(port, keys):
    alpha = sign(keys, "42", "alpha")
    beta = sign(keys, "43", "beta")
    cases = (
        (42, [alpha], "allowed"),
        (43, [beta], "allowed"),
        (42, [], "unauthenticated"),
        (42, [alpha, alpha], "unauthenticated"),
        (42, [alpha[:-1] + ("a" if alpha[-1] != "a" else "b")], "unauthenticated"),
        (43, [alpha], "unauthenticated"),
        (42, [alpha.replace("alpha.", "beta.")], "unauthenticated"),
        (42, [alpha.replace("alpha.", "unknown.")], "unauthenticated"),
        (42, [sign(keys, "42", "beta")], "forbidden"),
        (43, [sign(keys, "43", "alpha")], "forbidden"),
        (42, [sign(keys, "42", "auditor")], "forbidden"),
    )
    for index, (slot, headers, decision) in enumerate(cases):
        conn = http.client.HTTPConnection("127.0.0.1", port, timeout=3)
        try:
            conn.putrequest("GET", f"/private?{slot}")
            for header in headers:
                conn.putheader("Authorization", header)
            conn.endheaders()
            response = conn.getresponse()
            result = validate_auth(slot, response.status, response.headers.get_content_type(),
                                   response.read(1025), response.headers.get("WWW-Authenticate"),
                                   decision, unique_fields)
            if result[0] != "ok":
                raise AssertionError(f"case {index + 1}: expected {decision}, got {response.status}")
        finally:
            conn.close()
    print(f"{len(cases)} W8 allow and denial checks passed")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    make = commands.add_parser("create-keys")
    make.add_argument("--output", type=Path, required=True)
    check = commands.add_parser("check")
    check.add_argument("--keys", type=Path, required=True)
    check.add_argument("--port", type=int, required=True)
    args = parser.parse_args()
    if args.command == "create-keys":
        create_keys(args.output)
    else:
        if not 1 <= args.port <= 65535:
            parser.error("invalid loopback port")
        probe(args.port, read_keys(args.keys))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
