"""Stable W4 request corpus generator and independent response oracle."""

import hashlib
import json
import struct


def digest_case(slot):
    # Fixed integer-only state transition; independent of Python PRNG release.
    # Vary both length and decimal widths; include two boundary values.
    state = (slot ^ 0x6FB51A19) & 0xFFFFFFFF
    values = [0, 999999999]
    for index in range(62 + slot % 64):
        state = (1664525 * state + 1013904223) & 0xFFFFFFFF
        values.append(state % (10 ** (1 + index % 9)))
    body = "".join(f"{value}\n" for value in values).encode("ascii")
    return body, expected_digest(values)


def expected_digest(values):
    # Oracle takes the numbers before formatting, not parsed output. Both
    # endpoints receive only the text and must reconstruct these bytes.
    packed = struct.pack(f">{len(values)}I", *values)
    return dict(count=len(values), sha256=hashlib.sha256(packed).hexdigest())


def validate_digest(slot, status, media_type, body, object_pairs_hook, expected):
    if status in (429, 503):
        return "rejected", None
    if status != 200:
        return "http_error", None
    if media_type != "application/json" or len(body) > 1024:
        return "incorrect", None
    try:
        data = json.loads(body.decode("utf-8"), object_pairs_hook=object_pairs_hook)
    except (ValueError, RecursionError):
        return "incorrect", None
    if not isinstance(data, dict) or type(data.get("count")) is not int or data != expected:
        return "incorrect", None
    return "ok", f"w4-slot-{slot}"
