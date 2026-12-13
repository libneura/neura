"""W8 synthetic credentials and independent decision oracle for loopback only."""

import hashlib
import hmac
import json
import os
from pathlib import Path
import re
import secrets

PRINCIPALS = ("alpha", "beta", "auditor")
CHALLENGE = 'W8 realm="synthetic"'
MIX = ("unauthenticated", "forbidden", *["allowed"] * 8)


def create_keys(path):
    # Private, ephemeral fixture file; never write secrets into an artifact.
    fd = os.open(Path(path), os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(fd, "w", encoding="ascii") as file:
        for principal in PRINCIPALS:
            file.write(f"w8.{principal}={secrets.token_hex(32)}\n")


def read_keys(path):
    result = {}
    for line in Path(path).read_text(encoding="ascii").splitlines():
        name, key = line.split("=", 1)
        if not name.startswith("w8.") or name[3:] not in PRINCIPALS or name[3:] in result:
            raise ValueError("invalid synthetic key file")
        if not re.fullmatch("[0-9a-f]{64}", key):
            raise ValueError("invalid synthetic key encoding")
        result[name[3:]] = bytes.fromhex(key)
    if set(result) != set(PRINCIPALS) or len(set(result.values())) != len(PRINCIPALS):
        raise ValueError("three distinct synthetic keys required")
    return result


def sign(keys, query, principal):
    message = f"w8-v1\nGET\n/private\n{query}\n{principal}".encode("ascii")
    return f"W8 {principal}." + hmac.new(keys[principal], message, hashlib.sha256).hexdigest()


def auth_case(keys, slot):
    tenant = "alpha" if slot % 2 == 0 else "beta"
    decision = MIX[slot % len(MIX)]
    principal = tenant
    if decision == "forbidden":
        # Test a wrong tenant and a role with no tenant grants.
        principal = ("beta" if tenant == "alpha" else "alpha") if slot % 20 == 1 else "auditor"
    header = sign(keys, str(slot), principal)
    if decision == "unauthenticated":
        header = header[:-1] + ("a" if header[-1] != "a" else "b")
    return f"/private?{slot}", header, decision


def validate_auth(slot, status, media, body, challenge, decision, object_pairs_hook):
    if status in (429, 503):
        return "rejected", None
    if media != "application/json" or len(body) > 1024:
        return "incorrect", None
    try:
        data = json.loads(body.decode("utf-8"), object_pairs_hook=object_pairs_hook)
    except (ValueError, RecursionError):
        return "incorrect", None
    if decision == "allowed":
        appropriate = (status == 200 and isinstance(data, dict) and type(data.get("id")) is int
                       and type(data.get("restricted")) is int and data == dict(
                           id=slot, tenant="alpha" if slot % 2 == 0 else "beta", restricted=1 + slot % 997))
    elif decision == "unauthenticated":
        appropriate = status == 401 and data == {"error": "unauthenticated"} and challenge == CHALLENGE
    elif decision == "forbidden":
        appropriate = status == 403 and data == {"error": "forbidden"}
    else:
        raise ValueError("unknown expected auth decision")
    return ("ok", f"w8-slot-{slot}") if appropriate else ("incorrect", None)
