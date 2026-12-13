"""W3 nominal workload request and independent full-response oracle."""

import json


def fanout_request(slot):
    return f"/ok?{slot % 1_000_000}"


def validate_fanout(slot, status, media_type, body, object_pairs_hook):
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
    key = slot % 1_000_000
    if (not isinstance(data, dict) or type(data.get("key")) is not int
            or not isinstance(data.get("values"), list)
            or any(type(value) is not int for value in data["values"])
            or data != dict(key=key, values=[key * 3 + branch for branch in range(3)])):
        return "incorrect", None
    return "ok", f"w3-slot-{slot}"
