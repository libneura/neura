"""Deterministic W10 workload and independent local validation oracles."""

from dataclasses import dataclass
import json

from auth_contract import MIX, auth_case, validate_auth
from digest_contract import digest_case, validate_digest
from fanout_contract import validate_fanout
from stream_contract import BLOCK_BYTES, require_block

CYCLE = 20
STREAM_BLOCKS = 32
RATE = 10
HOUR_SLOTS = RATE * 3600


@dataclass(frozen=True)
class Case:
    kind: str
    ordinal: int
    status: int
    decision: str | None = None


def case(slot):
    if slot < 0:
        raise ValueError("negative W10 arrival slot")
    cycle, within = divmod(slot, CYCLE)
    if within < 7:
        return Case("info", slot, 200)
    if within < 12:
        ordinal = cycle * 5 + within - 7
        decision = MIX[ordinal % len(MIX)]
        return Case(f"auth_{decision}", ordinal, {"allowed": 200, "unauthenticated": 401,
                                                 "forbidden": 403}[decision], decision)
    if within < 16:
        return Case("digest", slot, 200)
    if within < 19:
        if slot % HOUR_SLOTS == 16:
            return Case("fanout_fault", slot % 1_000_000, 502 if slot // HOUR_SLOTS % 2 == 0 else 504)
        return Case("fanout", slot % 1_000_000, 200)
    return Case("stream_slow" if cycle % 2 == 0 else "stream_fast", slot, 200)


def request_for(item, keys):
    heads = {"Accept": "application/json", "Connection": "close"}
    if item.kind == "info":
        return "GET", f"/info?n={item.ordinal}", None, heads
    if item.kind.startswith("auth_"):
        target, heads["Authorization"], _ = auth_case(keys, item.ordinal)
        return "GET", target, None, heads
    if item.kind == "digest":
        body, _ = digest_case(item.ordinal)
        heads["Content-Type"] = "text/plain"
        return "POST", "/digest", body, heads
    if item.kind.startswith("fanout"):
        path = {200: "ok", 502: "fail", 504: "slow"}[item.status]
        return "GET", f"/{path}?{item.ordinal}", None, heads
    heads["Accept"] = "application/octet-stream"
    return "GET", f"/stream?{STREAM_BLOCKS}", None, heads


def check_json(item, status, media, body, challenge):
    # Lazy import avoids adding workload dependencies to the W1 parser.
    from w1 import unique_fields, validate
    if item.kind == "info":
        return validate(status, media, body, f"n={item.ordinal}")[0] == "ok"
    if item.kind.startswith("auth_"):
        return validate_auth(item.ordinal, status, media, body, challenge, item.decision, unique_fields)[0] == "ok"
    if item.kind == "digest":
        _, expected = digest_case(item.ordinal)
        return validate_digest(item.ordinal, status, media, body, unique_fields, expected)[0] == "ok"
    if item.kind == "fanout":
        return validate_fanout(item.ordinal, status, media, body, unique_fields)[0] == "ok"
    if item.kind == "fanout_fault" and status == item.status and media == "application/json" and len(body) <= 1024:
        try:
            value = json.loads(body.decode("utf-8"), object_pairs_hook=unique_fields)
        except (ValueError, RecursionError):
            return False
        return value == {"error": "deadline" if status == 504 else "downstream"}
    return False


def check_stream(response, pause=None):
    if (response.status != 200 or response.headers.get_content_type() != "application/octet-stream"
            or not response.chunked or response.headers.get("Content-Length") is not None):
        raise ValueError("expected HTTP/1.1 chunked binary stream")
    for index in range(STREAM_BLOCKS):
        require_block(index, response.read(BLOCK_BYTES))
        if pause and (index + 1) % 8 == 0 and index + 1 != STREAM_BLOCKS:
            pause()
    if response.read(1):
        raise ValueError("overlong stream")
    return STREAM_BLOCKS * BLOCK_BYTES
