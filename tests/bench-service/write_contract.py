"""W7 request/result contract, independent of PostgreSQL clients."""

import json


def receipt_units(key):
    return 1 + key % 997


def write_request(slot):
    if not 0 <= slot <= 99_999_999:
        raise ValueError("W7 key out of bounds")
    return f"/write?{slot}"


def validate_write(slot, status, media_type, body, object_pairs_hook):
    if status in (429, 503):
        return "rejected", None
    if status != 201:
        return "http_error", None
    if media_type != "application/json" or len(body) > 1024:
        return "incorrect", None
    try:
        data = json.loads(body.decode("utf-8"), object_pairs_hook=object_pairs_hook)
    except (ValueError, RecursionError):
        return "incorrect", None
    if (not isinstance(data, dict) or type(data.get("id")) is not int or type(data.get("units")) is not int
            or data.get("committed") is not True or data != dict(id=slot, units=receipt_units(slot), committed=True)):
        return "incorrect", None
    return "ok", f"w7-slot-{slot}"
