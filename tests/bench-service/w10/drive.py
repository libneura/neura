#!/usr/bin/env python3
"""Single-owner W10 scheduler. Only the frozen owned loopback profile is writable."""

import argparse
import asyncio
import hashlib
import json
import os
from pathlib import Path
import queue
import secrets
import shutil
import signal
import socket
import sys
import threading
import time

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from auth_contract import read_keys  # noqa: E402
from matrix import digest, read, write  # noqa: E402
from mixed_contract import HOUR_SLOTS, RATE, STREAM_BLOCKS, case, check_json, request_for  # noqa: E402
from soak import (CONTROL_KEYS, MAX_DISK, MAX_ROW_BYTES, MAX_SOCKET_COUNT, MAX_WIRE_READ, MAX_WIRE_SENT,
                  PROFILE, capture_soak_resources)  # noqa: E402
from stream_contract import BLOCK_BYTES, require_block  # noqa: E402

NS = 1_000_000_000
MAX_DURATION = 86_400
MAX_PENDING = 128
SPOOL_CAPACITY = 128
MAX_HEADER = 16_384
MAX_WIRE_PER_SOCKET = 160 * 1024
MAX_REQUEST = 8192
SMOKE_SLOTS = 22


class ProtocolError(ValueError):
    pass


class RunLimit(ValueError):
    pass


class Traffic:
    def __init__(self):
        self.sent = 0
        self.received = 0
        self.reserved_read = 0
        self.active = 0
        self.max_active = 0

    def receive(self, count):
        self.received += count
        if self.received > MAX_WIRE_READ:
            raise RunLimit("total inbound wire byte cap exceeded")

    def send(self, count):
        if count > MAX_WIRE_SENT - self.sent:
            raise RunLimit("total outbound wire byte cap exceeded")
        self.sent += count


class Wire:
    """One nonblocking socket, with no asynchronous receive-ahead."""

    def __init__(self, sock, traffic):
        self.sock = sock
        self.traffic = traffic
        self.buffer = bytearray()
        self.read = 0
        self.first_body_ns = None

    async def receive(self, cap):
        if self.traffic.received >= MAX_WIRE_READ:
            raise RunLimit("total inbound wire byte cap exceeded")
        if self.read >= MAX_WIRE_PER_SOCKET:
            raise ProtocolError("per-response byte cap exceeded")
        # A reservation held across await avoids simultaneous readers
        # slipping past a global byte ceiling.
        available = MAX_WIRE_READ - self.traffic.received - self.traffic.reserved_read
        take = min(cap, available, MAX_WIRE_PER_SOCKET - self.read)
        if take <= 0:
            raise RunLimit("total inbound wire reservation exhausted")
        self.traffic.reserved_read += take
        try:
            data = await asyncio.get_running_loop().sock_recv(self.sock, take)
        finally:
            self.traffic.reserved_read -= take
        self.traffic.receive(len(data))
        self.read += len(data)
        if self.read > MAX_WIRE_PER_SOCKET:
            raise ProtocolError("per-response byte cap exceeded")
        if not data:
            raise EOFError("peer closed")
        return data

    async def exact(self, count):
        out = bytearray()
        if self.buffer:
            take = min(count, len(self.buffer))
            out.extend(self.buffer[:take])
            del self.buffer[:take]
        while len(out) < count:
            out.extend(await self.receive(count - len(out)))
        return out

    async def until(self, marker, cap):
        while True:
            found = self.buffer.find(marker)
            if found >= 0:
                end = found + len(marker)
                if end > cap:
                    raise ProtocolError("HTTP delimiter past limit")
                result = bytes(self.buffer[:found])
                del self.buffer[:end]
                return result
            left = cap - len(self.buffer)
            if left <= 0:
                raise ProtocolError("HTTP delimiter not found within limit")
            self.buffer.extend(await self.receive(min(left, BLOCK_BYTES)))

    async def head(self):
        raw = await self.until(b"\r\n\r\n", MAX_HEADER)
        status, *headers = raw.split(b"\r\n")
        parts = status.split(b" ", 2)
        if len(parts) < 2 or parts[0] != b"HTTP/1.1" or len(parts[1]) != 3 or not parts[1].isdigit():
            raise ProtocolError("unsupported HTTP status line")
        fields = {}
        for line in headers:
            name, separator, value = line.partition(b":")
            if not separator or not name:
                raise ProtocolError("bad HTTP header")
            key = name.lower()
            if key in fields and key in (b"content-length", b"transfer-encoding", b"content-type", b"www-authenticate"):
                raise ProtocolError("ambiguous HTTP response framing")
            fields[key] = value.strip()
        return int(parts[1]), fields

    async def body(self, fields, maximum, sink):
        content_length = fields.get(b"content-length")
        transfer = fields.get(b"transfer-encoding")
        total = 0

        async def consume(count):
            nonlocal total
            if count > maximum - total:
                raise ProtocolError("decoded payload exceeds bound")
            if count and self.first_body_ns is None:
                first = await self.exact(1)
                self.first_body_ns = time.monotonic_ns()
                await sink(first)
                total += 1
                count -= 1
            while count:
                # This call never reads beyond the next application block.
                # Header/size-line reads have at most one block of carry.
                take = min(count, BLOCK_BYTES - total % BLOCK_BYTES)
                data = await self.exact(take)
                total += len(data)
                count -= len(data)
                await sink(data)

        if transfer is not None:
            if transfer.lower() != b"chunked" or content_length is not None:
                raise ProtocolError("unsupported or ambiguous transfer encoding")
            while True:
                text = await self.until(b"\r\n", 32)
                if not text or len(text) > 8 or any(b not in b"0123456789abcdefABCDEF" for b in text):
                    raise ProtocolError("invalid HTTP chunk length")
                chunk = int(text, 16)
                if chunk == 0:
                    if await self.until(b"\r\n", 512):
                        raise ProtocolError("trailers outside W10 contract")
                    break
                await consume(chunk)
                if await self.exact(2) != b"\r\n":
                    raise ProtocolError("invalid chunk delimiter")
        elif content_length is not None and 0 < len(content_length) <= 9 and content_length.isdigit():
            await consume(int(content_length))
        else:
            raise ProtocolError("missing bounded body framing")
        return total


def missing(slot, due, reason):
    return dict(slot=slot, case=case(slot).kind, due_ns=due, dispatch_ns=None,
                terminal_ns=max(time.monotonic_ns(), due), outcome="incomplete", reason=reason,
                status=None, oracle_passed=False, verified_payload_bytes=0, wire_read_bytes=0)


async def exchange(port, keys, traffic, slot, due, deadline_ms, *, workload_slot=None):
    request_slot = slot if workload_slot is None else workload_slot
    item = case(request_slot)
    method, path, body, headers = request_for(item, keys)
    body = body or b""
    if method == "POST":
        headers["Content-Length"] = str(len(body))
    raw = (f"{method} {path} HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\n"
           + "".join(f"{name}: {value}\r\n" for name, value in headers.items()) + "\r\n").encode("ascii") + body
    if len(raw) > MAX_REQUEST:
        raise RunLimit("request byte cap exceeded")
    dispatch = time.monotonic_ns()
    remaining = (due + deadline_ms * 1_000_000 - dispatch) / NS
    if remaining <= 0:
        job = missing(slot, due, "scheduled_deadline_before_dispatch")
        job["case"] = item.kind
        return job
    conn = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    conn.setblocking(False)
    status = identity = None
    verified = 0
    outcome, reason = "failed", None
    wire = Wire(conn, traffic)
    traffic.active += 1
    traffic.max_active = max(traffic.active, traffic.max_active)
    try:
        async with asyncio.timeout(remaining):
            if item.kind == "stream_slow":
                conn.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 16384)
            loop = asyncio.get_running_loop()
            traffic.send(len(raw))
            await loop.sock_connect(conn, ("127.0.0.1", port))
            await loop.sock_sendall(conn, raw)
            status, response = await wire.head()
            media = response.get(b"content-type", b"").split(b";", 1)[0].decode("ascii").lower()
            challenge = response.get(b"www-authenticate", b"").decode("ascii")
            if item.kind.startswith("stream") and status == 200:
                if media != "application/octet-stream" or response.get(b"transfer-encoding", b"").lower() != b"chunked":
                    raise ProtocolError("expected a chunked binary stream")
                block = bytearray()
                index = 0

                async def stream_sink(data):
                    nonlocal index
                    block.extend(data)
                    if len(block) == BLOCK_BYTES:
                        require_block(index, block)
                        index += 1
                        block.clear()
                        if item.kind == "stream_slow" and index % 8 == 0 and index < STREAM_BLOCKS:
                            await asyncio.sleep(.015)
                await wire.body(response, STREAM_BLOCKS * BLOCK_BYTES, stream_sink)
                if block or index != STREAM_BLOCKS:
                    raise ProtocolError("short stream")
                verified = index * BLOCK_BYTES
                outcome = "correct"
            else:
                payload = bytearray()

                async def collect(data):
                    payload.extend(data)
                await wire.body(response, 1024, collect)
                if status in (429, 503):
                    outcome = "rejected"
                elif check_json(item, status, media, bytes(payload), challenge):
                    outcome = "correct"
                    if item.kind == "info":
                        identity = json.loads(payload)["id"]
                else:
                    outcome = "incorrect"
    except TimeoutError:
        outcome, reason = "timeout", "absolute_arrival_deadline"
    except (ProtocolError, UnicodeError, ValueError) as error:
        if isinstance(error, RunLimit):
            raise
        outcome, reason = "incorrect", type(error).__name__
    except (EOFError, OSError) as error:
        outcome, reason = "failed", type(error).__name__
    finally:
        conn.close()
        traffic.active -= 1
    terminal = time.monotonic_ns()
    if outcome == "correct" and terminal >= due + deadline_ms * 1_000_000:
        outcome, reason = "late", "absolute_arrival_deadline"
    return dict(slot=slot, case=item.kind, due_ns=due, dispatch_ns=dispatch, terminal_ns=terminal,
                first_payload_ns=wire.first_body_ns, outcome=outcome, reason=reason, status=status,
                oracle_passed=outcome in ("correct", "late"), verified_payload_bytes=verified,
                response_id=identity, wire_read_bytes=wire.read)


class Spool:
    """One bounded raw-record writer. It cannot retain the full run in RAM."""

    def __init__(self, path, limit=MAX_DISK):
        self.path = path
        self.limit = limit
        self.items = queue.Queue(SPOOL_CAPACITY)
        self.opened = threading.Event()
        self.finished = threading.Event()
        self.abort = threading.Event()
        self.rows = 0
        self.durable_rows = 0
        self.size = 0
        self.sha256 = None
        self.error = None
        self.thread = threading.Thread(target=self.work, name="w10-evidence", daemon=True)

    def work(self):
        checksum = hashlib.sha256()
        try:
            fd = os.open(self.path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
            with os.fdopen(fd, "wb", buffering=64 * 1024) as output:
                self.opened.set()
                while not self.abort.is_set():
                    try:
                        raw = self.items.get(timeout=.1)
                    except queue.Empty:
                        continue
                    if raw is None:
                        output.flush()
                        os.fsync(output.fileno())
                        self.durable_rows = self.rows
                        self.sha256 = checksum.hexdigest()
                        return
                    if self.size + len(raw) > self.limit:
                        raise RunLimit("raw journal disk budget exhausted")
                    output.write(raw)
                    checksum.update(raw)
                    self.rows += 1
                    self.size += len(raw)
                    if self.rows % 256 == 0:
                        output.flush()
                        os.fsync(output.fileno())
                        self.durable_rows = self.rows
                output.flush()
        except (OSError, RunLimit) as error:
            self.error = error
        finally:
            self.opened.set()
            self.finished.set()

    def check(self):
        if self.error:
            raise self.error

    async def begin(self):
        self.thread.start()
        async with asyncio.timeout(5):
            while not self.opened.is_set():
                await asyncio.sleep(.01)
        self.check()

    async def enqueue(self, raw):
        async with asyncio.timeout(5):
            while True:
                self.check()
                if self.finished.is_set():
                    raise RunLimit("raw journal stopped before completion")
                try:
                    self.items.put_nowait(raw)
                    return
                except queue.Full:
                    await asyncio.sleep(.01)

    async def append(self, row):
        raw = (json.dumps(row, separators=(",", ":"), allow_nan=False) + "\n").encode()
        if len(raw) > MAX_ROW_BYTES:
            raise RunLimit("raw journal row exceeds its bound")
        await self.enqueue(raw)

    async def finish(self):
        await self.enqueue(None)
        async with asyncio.timeout(5):
            while not self.finished.is_set():
                await asyncio.sleep(.01)
        self.check()
        if not self.sha256:
            raise RunLimit("raw journal was not finalized")


async def send_epoch(port, keys, spool, origin, slots, rate, deadline_ms, max_sockets, smoke_cases=None):
    pending = []
    active = set()
    traffic = Traffic()
    counts = {}
    terminal_end = origin

    async def flush_one(wait):
        nonlocal terminal_end
        head = pending[0]
        if isinstance(head, asyncio.Task):
            if not wait and not head.done():
                return False
            row = await head
        else:
            row = head
        pending.pop(0)
        terminal_end = max(terminal_end, row["terminal_ns"])
        counts[row["outcome"]] = counts.get(row["outcome"], 0) + 1
        await spool.append(row)
        return True

    try:
        for slot in range(slots):
            while pending and await flush_one(False):
                pass
            if len(pending) >= MAX_PENDING:
                await flush_one(True)
            due = origin + slot * NS // rate
            left = due - time.monotonic_ns()
            if left > 0:
                await asyncio.sleep(left / NS)
            now = time.monotonic_ns()
            synthetic_slot = smoke_cases[slot] if smoke_cases else slot
            if now >= due + deadline_ms * 1_000_000 or len(active) >= max_sockets:
                why = "scheduler_overdue" if now >= due + deadline_ms * 1_000_000 else "socket_limit_at_offer"
                row = missing(slot, due, why)
                row["case"] = case(synthetic_slot).kind
                pending.append(row)
            else:
                task = asyncio.create_task(exchange(port, keys, traffic, slot, due, deadline_ms,
                                                    workload_slot=synthetic_slot))
                active.add(task)
                task.add_done_callback(active.discard)
                pending.append(task)
        while pending:
            await flush_one(True)
        measurement_end = origin + slots * NS // rate
        left = measurement_end - time.monotonic_ns()
        if left > 0:
            await asyncio.sleep(left / NS)
        return dict(outcomes=counts, max_live_sockets=traffic.max_active, wire_read_bytes=traffic.received,
                    max_wire_write_bytes_reserved=traffic.sent, measurement_start_ns=origin,
                    measurement_end_ns=measurement_end, drain_end_ns=max(measurement_end, terminal_end))
    finally:
        incomplete = [e for e in pending if isinstance(e, asyncio.Task)]
        for task in incomplete:
            if not task.done():
                task.cancel()
        if incomplete:
            await asyncio.gather(*incomplete, return_exceptions=True)


def small_json(path):
    with Path(path).open("rb") as stream:
        payload = stream.read(65537)
    if len(payload) > 65536:
        raise RunLimit("control record too large")
    return json.loads(payload)


async def wait_for_json(path, seconds):
    async with asyncio.timeout(seconds):
        while not Path(path).is_file():
            await asyncio.sleep(.05)
    return small_json(path)


def require_loopback_listener(pid, port):
    # This is only for a managed Linux service already named in the plan.
    process = Path(f"/proc/{pid}")
    address = f"0100007F:{port:04X}"
    listeners = []
    with (process / "net" / "tcp").open() as table:
        next(table)
        for row in table:
            fields = row.split()
            if fields[1] == address and fields[3] == "0A":
                listeners.append(fields[9])
    if len(listeners) != 1:
        raise ValueError("expected exactly one explicit 127.0.0.1 listener on the planned port")
    wanted = f"socket:[{listeners[0]}]"
    for entry in (process / "fd").iterdir():
        try:
            if os.readlink(entry) == wanted:
                return
        except FileNotFoundError:
            # Per-request workers can close FDs while the host is sampled.
            continue
    raise ValueError("the loopback listener is not owned by the planned service PID")


def qualify(plan_file, plan, port):
    frozen = read(PROFILE)
    if plan.get("profile") != frozen or plan.get("profile_sha256") != digest(PROFILE):
        raise ValueError("expected the exact frozen W10 24-hour plan")
    if (plan["profile"]["duration_seconds"] != MAX_DURATION or plan["profile"]["rate_per_second"] != RATE
            or plan["profile"]["request_deadline_ms"] != 1000):
        raise ValueError("rate, duration or deadline outside the frozen profile")
    if plan["artifacts"]["generator"] != digest(Path(__file__)):
        raise ValueError("plan does not pin this generator")
    if plan["domains"]["generator"]["pid"] != os.getpid():
        raise ValueError("the plan does not account for this generator PID")
    live = capture_soak_resources(plan["domains"])
    baseline = plan["baseline"]
    for key in ("roots", "topology", "boot_id", "inodes"):
        if live[key] != baseline[key]:
            raise ValueError(f"controlled resource evidence changed: {key}")
    for name in ("service", "generator", "downstream"):
        if any(live[name][k] != baseline[name][k] for k in CONTROL_KEYS):
            raise ValueError(f"controlled {name} budget changed")
        if live[name]["pids_events_max"] != baseline[name]["pids_events_max"]:
            raise ValueError(f"controlled {name} hit a PID limit or reset its counter before start")
    require_loopback_listener(plan["domains"]["service"]["pid"], port)
    return digest(plan_file)


async def driver(args):
    directory = args.output_dir
    directory.mkdir(mode=0o700)
    if args.keys.stat().st_size > 512:
        raise RunLimit("synthetic key file is too large")
    keys = read_keys(args.keys)
    if not args.confirm_owned_loopback:
        raise ValueError("explicit owned loopback destination confirmation required")
    cap = (64 * 1024) if args.command == "smoke" else MAX_DISK
    if shutil.disk_usage(directory).free < cap + 1024 * 1024:
        raise RunLimit("insufficient free space for the predeclared journal budget")
    mode = "smoke" if args.command == "smoke" else "sustained"
    nonce = secrets.token_hex(16)
    spool = Spool(directory / "arrivals.ndjson", cap)
    result = None
    plan_digest = None
    loop = asyncio.get_running_loop()
    owner = asyncio.current_task()
    for sig in (signal.SIGINT, signal.SIGTERM):
        loop.add_signal_handler(sig, owner.cancel)
    try:
        if mode == "sustained":
            if not args.authorize_controlled_24h or not args.plan or not args.start_file:
                raise ValueError("controlled 24-hour authorization, PID plan and explicit start file required")
            if args.start_file.exists():
                raise ValueError("start file must not predate this generator preparation")
            write(directory / "prepared.json", dict(pid=os.getpid(), monotonic_ns=time.monotonic_ns(),
                                                   nonce=nonce, mode=mode))
            plan = await wait_for_json(args.plan, 600)
            plan_digest = qualify(args.plan, plan, args.port)
            write(directory / "armed.json", dict(pid=os.getpid(), nonce=nonce, plan_sha256=plan_digest, port=args.port))
            signal_record = await wait_for_json(args.start_file, 600)
            if (signal_record.get("nonce") != nonce or signal_record.get("plan_sha256") != plan_digest
                    or signal_record.get("port") != args.port):
                raise ValueError("start authorization does not match this live generator")
            origin = signal_record["measurement_start_ns"]
            left = origin - time.monotonic_ns()
            if not NS // 4 <= left <= 30 * NS:
                raise ValueError("must arm a fresh start time 0.25 to 30 seconds ahead")
            full = plan["profile"]
            slots = full["duration_seconds"] * full["rate_per_second"]
            deadline_ms = full["request_deadline_ms"]
            if qualify(args.plan, plan, args.port) != plan_digest:
                raise ValueError("plan changed after arming")
            smoke_cases = None
        else:
            slots = SMOKE_SLOTS
            origin = time.monotonic_ns() + 100_000_000
            deadline_ms = 1000
            smoke_cases = [*range(20), 39, HOUR_SLOTS + 16]
        await spool.begin()
        if mode == "sustained" and time.monotonic_ns() >= origin:
            raise ValueError("start window went stale during preflight")
        write(directory / "started.json", dict(mode=mode, epoch=nonce, plan_sha256=plan_digest, port=args.port,
                                               measurement_start_ns=origin, scheduled=slots, rate=RATE))
        # Freeze the wall-clock boundary too. Large generator stalls produce
        # an explicitly incomplete journal instead of a prolonged replay.
        hard_end = origin + slots * NS // RATE + 2 * NS
        async with asyncio.timeout(max(0, hard_end - time.monotonic_ns()) / NS):
            result = await send_epoch(args.port, keys, spool, origin, slots, RATE, deadline_ms,
                                      4 if mode == "smoke" else MAX_SOCKET_COUNT, smoke_cases)
            await spool.finish()
        if spool.rows != slots:
            raise ValueError("not every scheduled arrival is present in the finalized raw journal")
        write(directory / "completed.json", result | dict(mode=mode, epoch=nonce, rows=spool.rows, raw_sha256=spool.sha256,
                                                           raw_bytes=spool.size, plan_sha256=plan_digest))
        return int(mode == "smoke" and result["outcomes"].get("correct") != slots)
    except asyncio.CancelledError:
        spool.abort.set()
        write(directory / "interrupted.json", dict(mode=mode, durable_rows=spool.durable_rows,
                                                   reason="explicit cancellation; partial journal only"))
        return 130
    except (ValueError, OSError, TimeoutError, KeyError, TypeError) as error:
        spool.abort.set()
        write(directory / "failed.json", dict(mode=mode, durable_rows=spool.durable_rows,
                                              reason=type(error).__name__, partial=True))
        raise
    finally:
        spool.abort.set()
        for sig in (signal.SIGINT, signal.SIGTERM):
            loop.remove_signal_handler(sig)


def inspect(directory, limit=MAX_DISK):
    started = small_json(directory / "started.json")
    artifact = directory / "arrivals.ndjson"
    if artifact.stat().st_size > limit:
        raise RunLimit("raw journal exceeds the file cap")
    outcome = {}
    checksum = hashlib.sha256()
    seen, truncated = 0, False
    with artifact.open("rb") as stream:
        while line := stream.readline(MAX_ROW_BYTES + 1):
            if len(line) > MAX_ROW_BYTES:
                raise RunLimit("raw journal row exceeds cap")
            if not line.endswith(b"\n"):
                truncated = True
                break
            row = json.loads(line)
            if row["slot"] != seen or seen >= started["scheduled"]:
                raise ValueError("unexpected raw arrival order")
            name = row["outcome"]
            outcome[name] = outcome.get(name, 0) + 1
            checksum.update(line)
            seen += 1
    final = directory / "completed.json"
    complete = False
    if final.is_file():
        completed = small_json(final)
        complete = (not truncated and seen == started["scheduled"] == completed["rows"]
                    and checksum.hexdigest() == completed["raw_sha256"])
        if not complete:
            raise ValueError("complete marker does not match raw arrival data")
    return dict(mode=started["mode"], journal_complete=complete, observed_prefix=seen,
                scheduled=started["scheduled"], outcomes=outcome, truncated_tail=truncated,
                missing_suffix=started["scheduled"] - seen, notice="Read-only inspection; no traffic resumed.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    for mode in ("smoke", "run"):
        p = commands.add_parser(mode)
        p.add_argument("--port", required=True, type=int)
        p.add_argument("--keys", required=True, type=Path)
        p.add_argument("--output-dir", required=True, type=Path)
        p.add_argument("--confirm-owned-loopback", action="store_true", required=True)
        if mode == "run":
            p.add_argument("--authorize-controlled-24h", action="store_true", required=True)
            p.add_argument("--plan", required=True, type=Path)
            p.add_argument("--start-file", required=True, type=Path)
    p = commands.add_parser("inspect")
    p.add_argument("--directory", required=True, type=Path)
    args = parser.parse_args()
    try:
        if args.command == "inspect":
            print(json.dumps(inspect(args.directory)))
            return 0
        if not 1 <= args.port <= 65535:
            parser.error("port outside 1–65535")
        result = asyncio.run(driver(args))
        if result != 130:
            print(json.dumps(inspect(args.output_dir)))
        return result
    except (OSError, ValueError, TimeoutError, KeyError, TypeError) as error:
        print(f"W10 driver unavailable: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
