#!/usr/bin/env python3
"""Compare strict W1 wire behavior and prepared W3 startup compatibility."""

import argparse
import hashlib
import http.client
import json
import os
from pathlib import Path
import re
import selectors
import signal
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from w1 import validate  # noqa: E402

BIND = re.compile(r"^neura-server-host: listening on http://127\.0\.0\.1:([0-9]{1,5})$")
READY = {"v1": "neura-server-host: ready", "prepared": "neura-server-host: experimental prepared App ready"}


def sha(file):
    with file.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def flags(mode, binary, image):
    if mode == "v1":
        return [str(binary), "--listen", "127.0.0.1:0", "--request-timeout", "2", str(image)]
    return [str(binary), "--experimental-prepared-app", sha(image), "--listen", "127.0.0.1:0",
            "--max-in-flight", "1", "--max-connections", "32", "--request-timeout", "2",
            "--drain-timeout", "1", str(image)]


def ready(process, mode, origin):
    output = b""
    port = None
    lines = []
    end = origin + 5_000_000_000
    with selectors.DefaultSelector() as events:
        events.register(process.stdout, selectors.EVENT_READ)
        while time.monotonic_ns() < end:
            if not events.select(max(0, (end - time.monotonic_ns()) / 1e9)):
                break
            data = os.read(process.stdout.fileno(), 1024)
            if not data:
                return dict(state="refused_before_bind" if port is None else "failed_after_bind",
                            port=port, startup_output=lines)
            output += data
            if len(output) > 8192 or len(lines) > 64:
                return dict(state="startup_output_bound_exceeded", port=port, startup_output=lines)
            while b"\n" in output:
                raw, output = output.split(b"\n", 1)
                line = raw.decode("utf-8", errors="replace").strip()
                lines.append(line)
                match = BIND.fullmatch(line)
                if match:
                    if port is not None:
                        return dict(state="unexpected_second_listener", port=port, startup_output=lines)
                    port = int(match.group(1))
                if line == READY[mode] and port:
                    return dict(state="ready", port=port, ready_ns=time.monotonic_ns() - origin,
                                startup_output=lines)
    return dict(state="startup_timeout", port=port, startup_output=lines)


def w1_probe(port):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
    observations, ids = [], set()
    try:
        for slot in range(3):
            query = f"n={slot}"
            start = time.monotonic_ns()
            conn.request("GET", "/info?" + query, headers={"Accept": "application/json", "Connection": "close"})
            response = conn.getresponse()
            body = response.read(513)
            media = response.headers.get_content_type()
            result, identity = validate(response.status, media, body, query)
            if identity is not None and identity in ids:
                result = "duplicate_request_id"
            if identity is not None:
                ids.add(identity)
            shape = None
            try:
                fields = json.loads(body)
                supplied = fields.get("id") if isinstance(fields, dict) else None
                if isinstance(supplied, str):
                    shape = ("decimal" if re.fullmatch("[0-9]+", supplied) else
                             "w1-hex" if re.fullmatch("[0-9a-f]{16}-[0-9a-f]{8}", supplied) else "other")
            except ValueError:
                pass
            observations.append(dict(slot=slot, status=response.status, contract=result, request_id_shape=shape,
                                     diagnostic_elapsed_ns=time.monotonic_ns() - start))
    except (OSError, http.client.HTTPException) as error:
        observations.append(dict(contract="transport_error", error=type(error).__name__))
    finally:
        conn.close()
    return observations


def run(mode, binary, image, *, probe):
    with tempfile.TemporaryFile() as diagnostic:
        binary_hash, image_hash = sha(binary), sha(image)
        command = flags(mode, binary, image)
        started = time.monotonic_ns()
        process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=diagnostic, start_new_session=True)
        try:
            report = ready(process, mode, started)
            if report["state"] == "ready" and probe:
                report["observations"] = w1_probe(report["port"])
            if report["state"] == "refused_before_bind":
                try:
                    status = process.wait(timeout=1)
                except subprocess.TimeoutExpired:
                    status = None
                if not status:
                    report["state"] = "unverified_startup_failure"
                report["refusal_exit_status"] = status
        finally:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    os.killpg(process.pid, signal.SIGKILL)
                    process.wait(timeout=2)
            process.stdout.close()
        diagnostic.seek(0)
        immutable = binary_hash == sha(binary) and image_hash == sha(image)
        report.update(binary_sha256=binary_hash, image_sha256=image_hash, files_unchanged=immutable,
                      reported_diagnostic=diagnostic.read(1024).decode(errors="replace"))
        return report


def verdict(v1, prepared, prepared_w3):
    strict = (v1.get("image_sha256") == prepared.get("image_sha256") and all(
        row["state"] == "ready" and row.get("files_unchanged") is True and len(row.get("observations", [])) == 3
        and all(probe["contract"] == "ok" for probe in row["observations"]) for row in (v1, prepared)))
    w3_status = "unverified"
    if prepared_w3 is not None and prepared_w3["state"] == "refused_before_bind":
        w3_status = "startup_refused; result path not exercised"
    elif prepared_w3 is not None and prepared_w3["state"] == "ready":
        w3_status = "startup only; outbound/scoped work and response unverified"
    return dict(strict_w1_match=strict, w3_support=w3_status, competitive_eligible=False,
                comparisons=dict(w1="bounded bodyless HTTP/1.1 GET /info, exact JSON/ID wire contract",
                                 w3="separately needs configured outbound HTTP and concurrent scoped work"),
                prepared_limits=dict(request_bodies=False, response_bytes=512, outbound_http=False,
                                     tls=False, plain_loopback=True),
                reason=("W1 wire check only, no resource/performance qualification" if strict else
                        "paired W1 startup or wire contract incompatible; no score"))


def main():
    p = argparse.ArgumentParser(description=__doc__)
    for field in ("v1-host", "prepared-host", "w1-image", "output"):
        p.add_argument("--" + field, type=Path, required=True)
    p.add_argument("--w3-image", type=Path)
    p.add_argument("--fixture-kind", choices=("w1-reference", "w1-minimal-route"), required=True)
    p.add_argument("--confirm-owned-loopback", action="store_true", required=True)
    args = p.parse_args()
    if args.output.exists():
        p.error("need a fresh report path")
    v1 = run("v1", args.v1_host.resolve(), args.w1_image.resolve(), probe=True)
    prepared = run("prepared", args.prepared_host.resolve(), args.w1_image.resolve(), probe=True)
    w3 = (run("prepared", args.prepared_host.resolve(), args.w3_image.resolve(), probe=False)
          if args.w3_image else None)
    result = verdict(v1, prepared, w3)
    with args.output.open("x", encoding="utf-8") as handle:
        json.dump(dict(fixture_kind=args.fixture_kind, v1=v1, prepared=prepared, prepared_w3=w3,
                       result=result), handle, indent=2)
        handle.write("\n")
    print(json.dumps(result))
    return 0 if result["strict_w1_match"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
