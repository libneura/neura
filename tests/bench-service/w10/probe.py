#!/usr/bin/env python3
"""Small W10 wire smoke using only the explicit numeric loopback target."""

import argparse
import http.client
from pathlib import Path
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from auth_contract import read_keys  # noqa: E402
from mixed_contract import HOUR_SLOTS, case, check_json, check_stream, request_for  # noqa: E402


def call(port, keys, slot):
    item = case(slot)
    method, path, body, headers = request_for(item, keys)
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=3)
    try:
        connection.request(method, path, body=body, headers=headers)
        reply = connection.getresponse()
        if item.kind.startswith("stream"):
            check_stream(reply, (lambda: time.sleep(.015)) if item.kind == "stream_slow" else None)
        elif not check_json(item, reply.status, reply.headers.get_content_type(), reply.read(1025),
                            reply.headers.get("WWW-Authenticate")):
            raise ValueError(f"slot {slot}, {item.kind}: unexpected HTTP {reply.status}")
    finally:
        connection.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, required=True)
    parser.add_argument("--keys", type=Path, required=True)
    args = parser.parse_args()
    if not 1 <= args.port <= 65535:
        parser.error("invalid loopback port")
    keys = read_keys(args.keys)
    # No measurements here. Initialize the clients/JIT before comparing the
    # 80ms W3 fan-out semantics in the actual smoke cases.
    for trial in range(3):
        try:
            call(args.port, keys, 17)
            break
        except ValueError:
            if trial == 2:
                raise
    slots = [*range(20), 39, HOUR_SLOTS + 16]
    for slot in slots:
        call(args.port, keys, slot)
    print(f"{len(slots)} W10 mixed loopback outcomes passed, including both fault and reader modes")


if __name__ == "__main__":
    main()
