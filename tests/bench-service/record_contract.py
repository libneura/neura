"""W2 key distribution and response oracle for loaders; not used by servers."""

import json


def record_key(slot):
    # Permute the 16-bit keyspace, change phase per cycle afterwards.
    return (40503 * slot + 17 * (slot // 65536) + 7919) % 65536


def record_request(slot):
    return f"/record?{record_key(slot)}"


def validate_record(slot, status, media_type, body, object_pairs_hook):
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
    k = record_key(slot)
    if (not isinstance(data, dict) or any(type(value) is not int for value in data.values())
            or data != dict(id=k, points=(k * 17 + 3) % 100003, balance=k * 29 - 500000)):
        return "incorrect", None
    # W2 offers a data oracle, not an application-generated unique ID. The
    # slot marker keeps the loader's terminal-accounting invariant uniform.
    return "ok", f"w2-slot-{slot}"
