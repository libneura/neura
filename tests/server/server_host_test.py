#!/usr/bin/env python3
"""End-to-end tests of neura-server-host with a Neura server image.

Builds tests/server/fixtures/test-server.nra, runs the host on loopback with
ephemeral ports, and checks requests over plain HTTP and HTTPS, malformed and
oversized input, limits, traps, configuration, record and replay, a
concurrent load of 1,000 requests, and the drain (docs/design/Backend030.md).
"""

import argparse
from concurrent.futures import ThreadPoolExecutor
import http.client
import http.server
import json
import os
import re
import shutil
import signal
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

import curl_request

FAILURES = []
LINUX = sys.platform.startswith("linux")
TASK_CHILDREN = LINUX and Path(f"/proc/self/task/{os.getpid()}/children").exists()
# Windows (docs/design/Windows030.md, W10 and W34): the host runs in a
# process group of its own, Ctrl+Break stands for SIGTERM, `neura-server-host
# --reload <pid>` for SIGHUP, os.kill ends a process with TerminateProcess,
# and the workers are found in a process snapshot instead of /proc.
WINDOWS = os.name == "nt"
NEW_GROUP = {"creationflags": subprocess.CREATE_NEW_PROCESS_GROUP} if WINDOWS else {}
TERMINATE = signal.CTRL_BREAK_EVENT if WINDOWS else signal.SIGTERM
KILL = getattr(signal, "SIGKILL", 9)
# "h2c" runs the suite with every host started with --h2c and request()
# speaking HTTP/2 with prior knowledge through the test client
# (tests/server/http2_test_client.cpp); raw sockets and http.client stay
# HTTP/1.1 on the same listeners, and the admin listener is always HTTP/1.1.
PROTOCOL = "http/1.1"
HTTP2_CLIENT = None
# --host-options: options every host is started with, before a test's own.
HOST_OPTIONS = []
ADMIN_PORTS = set()


def check(condition, message):
    if not condition:
        FAILURES.append(message)
        print("FAIL:", message, flush=True)


class Host:
    def __init__(self, args, image, *options, expect_ready=True, env=None, preexec=None):
        self.err_path = Path(tempfile.mkstemp(prefix="host-", suffix=".err", dir=args.work)[1])
        self.err = open(self.err_path, "w")
        h2c = ["--h2c"] if PROTOCOL == "h2c" else []
        command = [args.host, "--listen", "127.0.0.1:0", *h2c, *HOST_OPTIONS, *options, str(image)]
        self.process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=self.err, text=True,
                                        env=env, preexec_fn=preexec, **NEW_GROUP)
        self.executable = Path(args.host).name
        self.ports = {}
        self.ready = False
        if expect_ready is None:
            return  # The caller waits with a limit; reading a hanging host's output has none.
        deadline = time.time() + 30
        while time.time() < deadline:
            line = self.process.stdout.readline()
            if not line:
                break
            if "listening on" in line:
                url = line.strip().split("listening on ")[1]
                scheme, rest = url.split("://")
                self.ports.setdefault(scheme, int(rest.rsplit(":", 1)[1]))
            if "admin on" in line:
                self.ports["admin"] = int(line.strip().rsplit(":", 1)[1])
                ADMIN_PORTS.add(self.ports["admin"])
            if line.strip().endswith("ready"):
                self.ready = True
                break
        if expect_ready and not self.ready:
            self.stop()
            raise RuntimeError("the host did not become ready:\n" + self.stderr())

    @property
    def port(self):
        return self.ports["http"]

    def stderr(self):
        if not self.err.closed:
            self.err.flush()
        return self.err_path.read_text()

    def children(self, zygote=False, running=False):
        """`running` leaves out a worker that has exited (a zombie on Linux,
        a process the host still holds a handle to on Windows)."""
        if WINDOWS:
            # Every worker runs the host's executable; Windows has no zygote.
            return [] if zygote else windows_children(self.process.pid, self.executable, running)
        # Workers are children of whichever host thread spawned them; a
        # worker forked by the zygote is a child of the host too. The zygote
        # is left out unless asked for.
        pids = []
        if LINUX and not TASK_CHILDREN:
            # Without CONFIG_PROC_CHILDREN take a single PID snapshot first.
            # Each child still present when we read stat existed at the end
            # of listdir. Look at higher PIDs first to catch brief workers.
            for pid in reversed(os.listdir("/proc")):
                if not pid.isdecimal():
                    continue
                try:
                    name, rest = Path(f"/proc/{pid}/stat").read_bytes().rsplit(b")", 1)
                except OSError:
                    continue  # Exited while taking the snapshot.
                fields = rest.split()
                if int(fields[1]) != self.process.pid or (running and fields[0] == b"Z"):
                    continue
                if (name.split(b"(", 1)[1] == b"neura-zygote") == zygote:
                    pids.append(int(pid))
            return sorted(pids)
        for task in Path(f"/proc/{self.process.pid}/task").glob("*"):
            try:
                pids += [int(pid) for pid in (task / "children").read_text().split()]
            except OSError:
                pass
        # Each thread's list is read at a different moment, so a worker
        # reaped after one list was read can appear next to its replacement
        # from a later one. Only the processes that still exist after every
        # list has been read (zombies included) are counted: all of them
        # existed at one moment, the end of the reading.
        return sorted(pid for pid in set(pids) if exists(pid) and (comm(pid) == "neura-zygote") == zygote
                      and not (running and zombie(pid)))

    def stop(self, sig=TERMINATE, timeout=15):
        if self.process.poll() is None:
            self.process.send_signal(sig)
            try:
                self.process.wait(timeout)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait()
        self.err.close()
        return self.process.returncode


def exists(pid):
    return Path(f"/proc/{pid}").exists()


def zombie(pid):
    """Whether a Linux process has exited and awaits its parent's wait; a
    process that is gone counts as one."""
    try:
        return Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()[0] == "Z"
    except (OSError, IndexError):
        return True


def windows_children(parent, executable, running=False):
    """The processes running `executable` that `parent` started, from a
    snapshot. A process that has exited stays in the snapshot while a handle
    to it is open, as the host keeps the startup check's worker's; with
    `running` it is left out."""
    import ctypes
    from ctypes import wintypes

    class Entry(ctypes.Structure):
        _fields_ = [("dwSize", wintypes.DWORD), ("cntUsage", wintypes.DWORD), ("th32ProcessID", wintypes.DWORD),
                    ("th32DefaultHeapID", ctypes.c_size_t), ("th32ModuleID", wintypes.DWORD),
                    ("cntThreads", wintypes.DWORD), ("th32ParentProcessID", wintypes.DWORD),
                    ("pcPriClassBase", ctypes.c_long), ("dwFlags", wintypes.DWORD),
                    ("szExeFile", ctypes.c_wchar * 260)]

    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel32.CreateToolhelp32Snapshot.restype = wintypes.HANDLE
    kernel32.CreateToolhelp32Snapshot.argtypes = [wintypes.DWORD, wintypes.DWORD]
    kernel32.Process32FirstW.argtypes = [wintypes.HANDLE, ctypes.POINTER(Entry)]
    kernel32.Process32NextW.argtypes = [wintypes.HANDLE, ctypes.POINTER(Entry)]
    kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
    snapshot_processes = 0x2
    snapshot = kernel32.CreateToolhelp32Snapshot(snapshot_processes, 0)
    if snapshot is None or snapshot == wintypes.HANDLE(-1).value:
        raise OSError(ctypes.get_last_error(), "CreateToolhelp32Snapshot failed")
    pids = []
    try:
        entry = Entry()
        entry.dwSize = ctypes.sizeof(Entry)
        found = kernel32.Process32FirstW(snapshot, ctypes.byref(entry))
        while found:
            if entry.th32ParentProcessID == parent and entry.szExeFile.lower() == executable.lower():
                pids.append(entry.th32ProcessID)
            found = kernel32.Process32NextW(snapshot, ctypes.byref(entry))
    finally:
        kernel32.CloseHandle(snapshot)
    if not running:
        return sorted(pids)
    kernel32.OpenProcess.restype = wintypes.HANDLE
    kernel32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
    kernel32.GetExitCodeProcess.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]
    query_limited_information, still_active = 0x1000, 259
    running = []
    for pid in pids:
        process = kernel32.OpenProcess(query_limited_information, False, pid)
        if not process:
            continue
        try:
            code = wintypes.DWORD()
            if kernel32.GetExitCodeProcess(process, ctypes.byref(code)) and code.value == still_active:
                running.append(pid)
        finally:
            kernel32.CloseHandle(process)
    return sorted(running)


def reload(args, host):
    """Makes the host reread its TLS files: SIGHUP, or --reload on Windows."""
    if WINDOWS:
        subprocess.run([args.host, "--reload", str(host.process.pid)], check=True, capture_output=True, timeout=30)
    else:
        host.process.send_signal(signal.SIGHUP)


def comm(pid):
    try:
        return Path(f"/proc/{pid}/comm").read_text().strip()
    except OSError:
        return ""


def metric(port, name):
    status, _, body = request(port, "GET", "/metrics")
    for line in body.decode().splitlines():
        if line.startswith(name + " "):
            return int(line.split()[1])
    return None


def h2(port, scenario, *options, body=None, timeout=60):
    """Runs the HTTP/2 test client; its JSON result."""
    command = [HTTP2_CLIENT, "--port", str(port), "--scenario", scenario, *[str(option) for option in options]]
    if body is not None:
        command += ["--body-stdin", "1"]
    result = subprocess.run(command, input=body, capture_output=True, timeout=timeout)
    if result.returncode != 0:
        raise RuntimeError(f"http2 client: {result.returncode} {result.stderr.decode(errors='replace')}")
    return json.loads(result.stdout)


def request(port, method, path, body=None, headers=None, timeout=30):
    if PROTOCOL == "h2c" and port not in ADMIN_PORTS:
        options = ["--method", method, "--path", path, "--timeout-ms", int(timeout * 1000)]
        for name, value in (headers or {}).items():
            options += ["--header", f"{name.lower()}:{value}"]
        if isinstance(body, str):
            body = body.encode()
        result = h2(port, "fetch", *options, body=body, timeout=timeout + 10)
        stream = result["streams"][0]
        if not stream["closed"] or (stream["status"] == 0):
            raise ConnectionError(f"HTTP/2 stream ended without a response: {result}")
        return stream["status"], stream["headers"], stream["body"].encode("latin-1")
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=timeout)
    connection.request(method, path, body=body, headers=headers or {})
    response = connection.getresponse()
    data = response.read()
    connection.close()
    return response.status, dict((k.lower(), v) for k, v in response.getheaders()), data


def wait_until_at_rest(pid, seconds=10):
    """Linux: waits until no thread of the process runs: every one sleeps, at five looks in a row.

    What a server still does behind an answer, such as taking down the request and its connection, is work that
    does not wait for anything. On a loaded machine a thread that waits for a processor counts as running (R), so
    this returns late there and not early. A thread in an uninterruptible wait (D) or a stopped one is not at rest
    either. A process that does not come to rest in time is a failure, and the test goes on: check() records and
    does not raise, so a loop must end by itself."""
    deadline = time.monotonic() + seconds
    looks = 0
    while looks < 5:
        if time.monotonic() > deadline:
            check(False, f"process {pid} still runs after {seconds} s")
            return
        time.sleep(0.02)
        looks += 1
        for task in Path(f"/proc/{pid}/task").glob("*/stat"):
            try:
                state = task.read_text().rsplit(")", 1)[1].split()[0]
            except OSError:
                continue  # The thread has ended.
            if state != "S":
                looks = 0


def raw(port, data, timeout=10):
    """Sends bytes and reads until the peer closes or the timeout.

    The bytes go out from a second thread while this one reads, as an HTTP client does: a server that answers
    before the request ends (413 for a body over S-6) and closes after its bounded lingering close would otherwise
    reset a connection whose client is still sending, and the send fails (EPIPE or ECONNRESET) before the answer
    is read, sooner on a slower host."""
    with socket.create_connection(("127.0.0.1", port), timeout=timeout) as sock:
        def send():
            try:
                sock.sendall(data)
            except OSError:
                pass  # The server stopped reading; its answer is read below.
        sender = threading.Thread(target=send, daemon=True)
        sender.start()
        chunks = []
        try:
            while True:
                chunk = sock.recv(65536)
                if not chunk:
                    break
                chunks.append(chunk)
        except (socket.timeout, ConnectionResetError):
            pass
        sender.join(timeout)
    return b"".join(chunks)


def status_of(reply):
    try:
        return int(reply.split(b" ", 2)[1])
    except (IndexError, ValueError):
        return 0


def test_basic(args, image):
    host = Host(args, image, "--config", "greeting=hi", "--config-env-prefix", "NEURA_TEST_",
                env={**os.environ, "NEURA_TEST_from_env": "env-value"})
    try:
        port = host.port
        status, headers, body = request(port, "GET", "/hello")
        check(status == 200 and body == b"hello from http\n", f"GET /hello: {status} {body!r}")
        check(headers.get("content-type") == "text/plain; charset=utf-8", f"content type: {headers}")

        status, headers, body = request(port, "HEAD", "/hello")
        check(status == 200 and body == b"" and headers.get("content-length") == "16", f"HEAD: {status} {headers}")

        payload = bytes(range(256)) * 40
        status, headers, body = request(port, "POST", "/echo", body=payload,
                                        headers={"Content-Type": "application/x-test"})
        check(status == 201 and body == payload, f"POST /echo: {status} {len(body)}")
        check(headers.get("content-type") == "application/x-test", f"echo content type: {headers}")
        check(headers.get("x-body-length") == str(len(payload)), f"echo length: {headers}")

        chunked = (b"POST /echo HTTP/1.1\r\nHost: t\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
                   b"5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n")
        reply = raw(port, chunked)
        check(status_of(reply) == 201 and reply.endswith(b"hello world"), f"chunked POST: {reply[:200]!r}")

        two = (b"GET /info?a=1 HTTP/1.1\r\nHost: t\r\n\r\n"
               b"GET /info?b=2 HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n")
        reply = raw(port, two)
        first = reply.find(b'"query":"a=1"')
        second = reply.find(b'"query":"b=2"')
        check(reply.count(b"HTTP/1.1 200") == 2 and 0 <= first < second, f"pipelined: {reply!r}")

        expect = (b"POST /echo HTTP/1.1\r\nHost: t\r\nContent-Length: 3\r\nExpect: 100-continue\r\n"
                  b"Connection: close\r\n\r\n")
        with socket.create_connection(("127.0.0.1", port), timeout=10) as sock:
            sock.sendall(expect)
            interim = sock.recv(4096)
            check(interim.startswith(b"HTTP/1.1 100 Continue"), f"100-continue: {interim!r}")
            sock.sendall(b"abc")
            rest = b""
            while True:
                chunk = sock.recv(4096)
                if not chunk:
                    break
                rest += chunk
            check(status_of(rest) == 201 and rest.endswith(b"abc"), f"after 100: {rest!r}")

        status, _, body = request(port, "GET", "/config?greeting")
        check(status == 200 and body == b"hi", f"config: {status} {body!r}")
        status, _, body = request(port, "GET", "/config?from_env")
        check(status == 200 and body == b"env-value", f"config from env: {status} {body!r}")
        status, _, body = request(port, "GET", "/config?missing")
        check(status == 404, f"config missing: {status}")

        status, headers, _ = request(port, "GET", "/status")
        check(status == 204 and headers.get("x-test") == "yes", f"204: {status} {headers}")
        status, _, _ = request(port, "GET", "/nothing")
        check(status == 404, f"404: {status}")

        status, headers, body = request(port, "GET", "/fail")
        check(status == 500 and body == b'{"error":"internal"}', f"handler Err: {status} {body!r}")

        status, _, body = request(port, "GET", "/trap")
        check(status == 500 and body == b'{"error":"internal"}', f"trap: {status} {body!r}")
        status, _, _ = request(port, "GET", "/hello")
        check(status == 200, f"after a trap: {status}")
        time.sleep(1.0)
        check(len(host.children()) <= 3, f"worker processes after the trap: {host.children()}")

        # Malformed and rejected input, before any worker.
        cases = [
            (b"GARBAGE\r\n\r\n", 400, "bad request line"),
            (b"GET / HTTP/1.1\r\n\r\n", 400, "missing Host"),
            (b"GET / HTTP/1.1\r\nHost: a\r\nHost: b\r\n\r\n", 400, "repeated Host"),
            (b"POST /echo HTTP/1.1\r\nHost: t\r\nContent-Length: 3\r\nTransfer-Encoding: chunked\r\n\r\n", 400,
             "Content-Length and Transfer-Encoding"),
            (b"POST /echo HTTP/1.1\r\nHost: t\r\nTransfer-Encoding: gzip\r\n\r\n", 501, "unknown coding"),
            (b"BREW /pot HTTP/1.1\r\nHost: t\r\n\r\n", 501, "unknown method"),
            (b"GET /chat HTTP/1.1\r\nHost: t\r\nConnection: Upgrade\r\nUpgrade: websocket\r\n\r\n", 501,
             "WebSocket upgrade"),
            (b"GET / HTTP/1.1\r\nHost: t\r\nX-Folded: a\r\n b\r\n\r\n", 400, "folded header"),
            (b"GET / HTTP/1.1\r\nHost: t\r\n" + b"X-Big: " + b"a" * 20000 + b"\r\n\r\n", 431, "head over S-5"),
            (b"POST /echo HTTP/1.1\r\nHost: t\r\nContent-Length: 2000000\r\n\r\n", 413, "body over S-6"),
        ]
        for data, expected, name in cases:
            reply = raw(port, data)
            check(status_of(reply) == expected, f"{name}: expected {expected}, got {reply[:120]!r}")
        reply = raw(port, b"\x16\x03\x01\x02\x00\x01\x00\x01\xfc\x03\x03" + os.urandom(64))
        check(status_of(reply) in (0, 400), f"binary garbage: {reply[:80]!r}")
        status, _, _ = request(port, "GET", "/hello")
        check(status == 200, f"after malformed input: {status}")

        # Load: 1,000 requests over 8 keep-alive connections.
        counts = {"ok": 0, "bad": []}
        lock = threading.Lock()

        def client(index):
            connection = http.client.HTTPConnection("127.0.0.1", port, timeout=60)
            for n in range(125):
                try:
                    connection.request("GET", f"/info?c={index}&n={n}")
                    response = connection.getresponse()
                    data = response.read()
                    good = response.status == 200 and f"c={index}&n={n}".encode() in data
                except Exception as error:  # noqa: BLE001 - recorded as a failure
                    good = False
                    data = repr(error).encode()
                    connection.close()
                    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=60)
                with lock:
                    if good:
                        counts["ok"] += 1
                    elif len(counts["bad"]) < 5:
                        counts["bad"].append(data[:200])
            connection.close()

        started = time.time()
        threads = [threading.Thread(target=client, args=(i,)) for i in range(8)]
        for thread in threads:
            thread.start()
        for thread in threads:
            thread.join()
        elapsed = time.time() - started
        print(f"load: {counts['ok']}/1000 in {elapsed:.1f} s", flush=True)
        check(counts["ok"] == 1000, f"load: {counts['ok']} of 1000 succeeded: {counts['bad']}")
        time.sleep(1.0)
        check(len(host.children()) <= 3, f"worker processes after the load: {host.children()}")

        started = time.time()
        code = host.stop()
        check(code == 0 and time.time() - started < 5, f"drain: status {code} after {time.time() - started:.1f} s")
        check('"message":"stopped"' in host.stderr(), "drain log")
        check("the handler trapped on purpose" in host.stderr(), "trap message in the log")
    finally:
        host.stop()


def process_page(pid, address, size):
    with open(f"/proc/{pid}/mem", "rb") as memory:
        memory.seek(address)
        return memory.read(size)


def copied_heap_pages(zygote, worker, read=process_page):
    """How many pages of the zygote's malloc heap a worker has its own copy of: the present pages of that range
    that no other process maps (bit 56 of the page map). Two numbers: every such page, and the same with a pair
    counted once.

    A block of memory whose size word is the last word of a page lies on the next one, so a write to that block
    alone copies both. Whether a block falls so is chance: the length of a path moves it. A pair is a page in which
    only the last word was written, and the next page, if that was copied too. That the two belong to one block is
    not checked, so the caller must not accept a pair everywhere. Where the system does not let the test read the
    processes' memory, no pair is known and both numbers are the first."""
    def heap(pid):
        for line in Path(f"/proc/{pid}/maps").read_text().splitlines():
            if line.endswith("[heap]"):
                return [int(end, 16) for end in line.split()[0].split("-")]
        return [0, 0]
    page = os.sysconf("SC_PAGE_SIZE")
    begin, end = heap(zygote)
    with open(f"/proc/{worker}/pagemap", "rb") as pages:
        pages.seek(begin // page * 8)
        entries = pages.read((end - begin) // page * 8)
    copied = [index for index, (entry,) in enumerate(struct.iter_unpack("=Q", entries))
              if entry >> 63 & 1 and entry >> 56 & 1]

    def only_last_word(index):
        before, after = (read(pid, begin + index * page, page) for pid in (zygote, worker))
        return before[:-8] == after[:-8] and before[-8:] != after[-8:]
    try:
        pairs = sum(1 for index in copied if index + 1 in copied and only_last_word(index))
    except PermissionError:  # For example under kernel.yama.ptrace_scope 2 or 3.
        pairs = 0
    return len(copied), len(copied) - pairs


def test_worker_arena(args, image):
    # A zygote's one-shot worker allocates from its own region and falls back
    # to glibc past it: a region far smaller than the request still serves it.
    payload = bytes(range(256)) * 1200
    for capacity, ready in ((None, "0"), ("65536", "1")):
        env = {**os.environ, "NEURA_WORKER_ARENA": "report"}
        if capacity:
            env["NEURA_WORKER_ARENA_BYTES"] = capacity
        host = Host(args, image, "--ready-workers", ready, env=env)
        try:
            for _ in range(3):
                status, _, body = request(host.port, "POST", "/echo", body=payload)
                check(status == 201 and body == payload, f"echo with region {capacity}: {status} {len(body)}")
        finally:
            host.stop()
        used = [int(line.split()[-2]) for line in host.stderr().splitlines() if "worker arena:" in line]
        if not args.fault_preload:
            continue  # A sanitizer build, which has no region (and no preload).
        check(len(used) >= 3 and all(0 < size <= int(capacity or 4 << 20) for size in used),
              f"region {capacity}: {used}")
    # A worker leaves the zygote's heap as it was, but for a few pages: what
    # it writes there it must first copy. It takes its region before its first
    # allocation, and the zygote has sorted its free chunks (worker_zygote.cpp).
    # A program that counts in more than 1,536 blocks copies one page more, the
    # fourth of a table of counters (CountPage in tier1.hpp).
    # Where the chunks lie in their pages depends on the length of the image's
    # path, in steps of malloc's 16 bytes, and at some lengths unsorted chunks
    # or one more write stay within the limit. So the limit holds at each of
    # five lengths, one step apart. One pair of pages counts once, at one of
    # them only: one that is there by chance is gone a step further.
    if args.fault_preload:
        def refused(*_):
            raise PermissionError
        above = 0
        for step in range(5):
            moved = Path(args.work) / ("arena-image-" + "x" * (16 * step))
            moved.unlink(missing_ok=True)
            moved.symlink_to(Path(image).resolve())
            host = Host(args, moved, "--ready-workers", "0", "--request-timeout", "30")
            try:
                def sleeping(port=host.port):
                    try:
                        request(port, "GET", "/sleep")
                    except (OSError, http.client.HTTPException):
                        pass  # Its worker is stopped below.
                thread = threading.Thread(target=sleeping, daemon=True)
                thread.start()
                # The handler sleeps far longer than the worker takes to reach it.
                time.sleep(1.0)
                workers, zygotes = host.children(running=True), host.children(zygote=True)
                check(len(workers) == 1 and len(zygotes) == 1, f"a sleeping worker and its zygote: {workers} {zygotes}")
                every, copied = copied_heap_pages(zygotes[0], workers[0])
                print(f"heap pages a worker copied: {every}, a pair counted once {copied}", flush=True)
                check(0 < copied <= 6, f"pages of the zygote's heap a worker copied, layout {step}: {copied}")
                check(every <= 7, f"pages of the zygote's heap a worker copied, layout {step}: {every} with every pair")
                above += every > 6
                without = copied_heap_pages(zygotes[0], workers[0], refused)
                check(without == (every, every), f"without the processes' memory every page counts: {without} {every}")
                os.kill(workers[0], signal.SIGKILL)
                thread.join(10)
            finally:
                host.stop()
                moved.unlink()
        check(above <= 1, f"more than 6 copied pages at {above} of 5 layouts, which is not chance")
    # Under a data or address-space limit the region, which counts against
    # it in full, would leave a request less than it has without: none then.
    if args.fault_preload:  # A sanitizer build cannot run under such limits.
        import resource  # Linux only, as this test is.
        for name, bytes_ in (("RLIMIT_DATA", 256 << 20), ("RLIMIT_AS", 8 << 30)):
            which = getattr(resource, name)
            host = Host(args, image, "--ready-workers", "1", env={**os.environ, "NEURA_WORKER_ARENA": "report"},
                        preexec=lambda: resource.setrlimit(which, (bytes_, resource.getrlimit(which)[1])))
            try:
                for _ in range(3):
                    status, _, body = request(host.port, "POST", "/echo", body=payload)
                    check(status == 201 and body == payload, f"echo under {name}: {status} {len(body)}")
            finally:
                host.stop()
            check("worker arena:" not in host.stderr(), f"no region under {name}")
    host = Host(args, image, "--ready-workers", "1", "--worker-requests", "4",
                env={**os.environ, "NEURA_WORKER_ARENA": "report"})
    try:
        for _ in range(3):
            status, _, _ = request(host.port, "GET", "/hello")
            check(status == 200, f"reusable worker: {status}")
    finally:
        host.stop()
    check("worker arena:" not in host.stderr(), "a reusable worker keeps glibc's allocator")


def test_limits(args, image):
    # One slot and one place in the queue: a worker holds its slot until it
    # has been reaped, so a request that follows a response at once waits
    # for it instead of being refused.
    host = Host(args, image, "--max-workers", "1", "--max-queue", "1", "--ready-workers", "0",
                "--request-timeout", "4", "--max-response-bytes", "2000", "--max-body-bytes", "1024")
    try:
        port = host.port
        status, _, body = request(port, "GET", "/big?2000")
        check(status == 200 and body == b"x" * 2000, f"response within S-7: {status} {len(body)}")
        status, _, _ = request(port, "GET", "/big?2001")
        check(status == 500, f"response over S-7: {status}")
        status, _, body = request(port, "POST", "/echo", body=b"y" * 1024)
        check(status == 201 and len(body) == 1024, f"body at S-6: {status}")
        status, _, _ = request(port, "POST", "/echo", body=b"y" * 1025)
        check(status == 413, f"body over S-6: {status}")

        results = {}

        def slow():
            results["slow"] = request(port, "GET", "/sleep")[0]

        def queued():
            results["queued"] = request(port, "GET", "/hello")[0]

        # S-8 runs from the end of a request's head, queueing included: the
        # queued request is sent 2 s before the slow one's deadline frees the
        # slot, so 2 s of its own remain to start a worker (with no ready
        # worker) and answer; a Windows exec worker did not fit in 0.5 s.
        started = time.time()
        thread = threading.Thread(target=slow)
        thread.start()
        time.sleep(2.0)
        waiting = threading.Thread(target=queued)
        waiting.start()
        time.sleep(0.3)
        status, headers, _ = request(port, "GET", "/hello")
        check(status == 503 and headers.get("retry-after") == "1", f"saturated: {status} {headers}")
        thread.join()
        waiting.join()
        check(results.get("queued") in (200, 503), f"queued behind the slow request: {results}")
        elapsed = time.time() - started
        check(results.get("slow") == 504 and elapsed < 8, f"deadline: {results} after {elapsed:.1f} s")
        time.sleep(0.5)
        status, _, _ = request(port, "GET", "/hello")
        check(status == 200, f"after the deadline: {status}")
    finally:
        host.stop()


def test_worker_environment(args, image):
    # With --allow-env a worker sees the host's variables; without it, only
    # the runtime's, so nothing else is there to read. (The variables of
    # pool passwords are left out in both cases: server-sql-postgres.)
    env = dict(os.environ, AUDIT_SECRET_PASSWORD="hunter2", AUDIT_PLAIN="plain")
    host = Host(args, image, "--allow-env", env=env)
    try:
        status, _, body = request(host.port, "GET", "/env?AUDIT_PLAIN")
        check(status == 200 and body == b"found plain", f"an allowed variable: {status} {body!r}")
    finally:
        host.stop()
    if LINUX:
        # Without --allow-env no program can read the environment, and only
        # the runtime's variables are in the worker's /proc/self/environ.
        host = Host(args, image, "--ready-workers", "1", env=env)
        try:
            check(request(host.port, "GET", "/hello")[0] == 200, "host without --allow-env")
            # The worker that answered is leaving and the next ready one is
            # being started, so one look may find only a process that exits
            # before it is read: look again until one is read.
            deadline = time.time() + 10
            workers = []
            read = 0
            while time.time() < deadline and read == 0:
                workers = host.children(running=True)
                for pid in workers:
                    try:
                        text = Path(f"/proc/{pid}/environ").read_bytes()
                    except (FileNotFoundError, ProcessLookupError, PermissionError):
                        continue  # Exited meanwhile, or leaving and no longer readable.
                    read += 1
                    check(b"hunter2" not in text and b"AUDIT_PLAIN" not in text,
                          f"a worker's environment: {text[:200]!r}")
                if read == 0:
                    time.sleep(0.1)
            check(workers, "no ready worker to inspect")
            check(read > 0, "no worker's environment was read")
        finally:
            host.stop()


def slow_body(port, size, pause, pieces):
    """Sends a POST head and then a piece of its body every `pause`
    seconds; returns the status the host answers, or None."""
    sock = socket.create_connection(("127.0.0.1", port), timeout=60)
    try:
        sock.sendall(f"POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: {size}\r\n\r\n".encode())
        for _ in range(pieces):
            time.sleep(pause)
            try:
                sock.sendall(b"y")
            except OSError:
                break
        reply = read_until_close(sock)
        return int(reply.split(b" ", 2)[1]) if reply.startswith(b"HTTP/1.1 ") else None
    finally:
        sock.close()


def test_stopped_worker(args, image):
    # A worker that does not exit after its answer is killed when its grace
    # period (5 s) ends, and only then is its slot free again: the one slot
    # here, which the next request waits for. The preload stops the first
    # worker to get to its exit.
    if not args.fault_preload:
        print("--", "test_stopped_worker skipped: needs --fault-preload", flush=True)
        return
    marker = Path(args.work).resolve() / "stopped-worker"
    marker.unlink(missing_ok=True)
    env = dict(os.environ, LD_PRELOAD=args.fault_preload, NEURA_HOST_STOP_AT_EXIT=str(marker))
    host = Host(args, image, "--max-workers", "1", "--max-client-workers", "1", "--ready-workers", "0",
                "--no-startup-check", "--allow-env", env=env)

    def state(pid):
        try:
            return Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()[0]
        except (OSError, IndexError):
            return None

    stopped = []
    try:
        status, _, _ = request(host.port, "GET", "/hello")
        check(status == 200, f"the request of the worker to be stopped: {status}")
        deadline = time.time() + 2
        while not stopped and time.time() < deadline:
            stopped = [pid for pid in host.children() if state(pid) == "T"]
            time.sleep(0.01)
        check(len(stopped) == 1, f"one worker stopped at its exit: {stopped}")
        started = time.time()
        status, _, _ = request(host.port, "GET", "/hello")
        waited = time.time() - started
        # It waited for the slot, so the grace period, and not much longer.
        check(status == 200 and 1 < waited < 15, f"the request after a stopped worker: {status} after {waited:.1f} s")
        deadline = time.time() + 5  # The second request's worker is reaped too.
        while host.children() and time.time() < deadline:
            time.sleep(0.05)
        check(not host.children(), f"children left: {host.children()}")
    except Exception as error:  # noqa: BLE001 - reported as a failure
        check(False, f"a worker stopped at its exit: {error!r}")
    finally:
        for pid in stopped:
            if pid in host.children():
                os.kill(pid, signal.SIGKILL)
        host.stop()


def test_slow_bodies(args, image):
    if PROTOCOL == "h2c":
        return  # The HTTP/2 body pace has its own tests (server-http-connection).
    # S-15: a body that stops is answered 408 at the idle timeout, and one
    # that trickles below the minimum rate at the time its bytes earn.
    host = Host(args, image, "--body-idle-timeout", "1", "--min-body-rate", "100", "--request-timeout", "30")
    try:
        status = slow_body(host.port, 10, 0, 1)
        check(status == 408, f"an idle body: {status}")
        status = slow_body(host.port, 1000, 0.5, 20)
        check(status == 408, f"a body below the minimum rate: {status}")
        status, _, _ = request(host.port, "POST", "/echo", body=b"y" * 100000)
        check(status == 201, f"an ordinary body: {status}")
    finally:
        host.stop()
    # Heads whose bodies never start take no worker: with 8 of them (S-1)
    # and with 72 (S-1 plus S-3), a request from the same address is
    # answered while every one of them is still waiting for its body.
    host = Host(args, image, "--request-timeout", "30")
    try:
        for count in (8, 72):
            held = []
            for _ in range(count):
                sock = socket.create_connection(("127.0.0.1", host.port), timeout=30)
                sock.sendall(b"POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 1000\r\n\r\n")
                held.append(sock)
            time.sleep(0.5)
            status, _, _ = request(host.port, "GET", "/hello")
            check(status == 200, f"behind {count} heads without bodies: {status}")
            for sock in held:
                sock.setblocking(False)
                try:
                    early = sock.recv(64)
                except BlockingIOError:
                    early = None
                check(early is None, f"a held head was answered before the victim was: {early!r}")
                sock.close()
    finally:
        host.stop()
    # S-16: slow clients from one address hold at most half of S-1, so a
    # client from another address is still served at once. (The defaults:
    # S-15 would end each slow body anyway; here they send just fast enough.)
    host = Host(args, image, "--max-workers", "4", "--ready-workers", "0", "--max-queue", "64",
                "--body-idle-timeout", "5", "--min-body-rate", "0")
    try:
        holders = [threading.Thread(target=slow_body, args=(host.port, 30, 0.2, 30)) for _ in range(8)]
        for thread in holders:
            thread.start()
        time.sleep(1.0)
        sock = socket.create_connection(("127.0.0.1", host.port), timeout=10, source_address=("127.0.0.2", 0))
        try:
            sock.sendall(b"GET /hello HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
            reply = read_until_close(sock)
        finally:
            sock.close()
        check(reply.startswith(b"HTTP/1.1 200"), f"another client behind slow bodies: {reply[:40]!r}")
        for thread in holders:
            thread.join()
    finally:
        host.stop()


def test_out_of_descriptors(args, image):
    # A host out of descriptors closes new connections, logs that once a
    # period instead of once an accept, and serves again when they free.
    import resource  # noqa: PLC0415 - POSIX only

    def limit():
        resource.setrlimit(resource.RLIMIT_NOFILE, (64, 64))

    h2c = ["--h2c"] if PROTOCOL == "h2c" else []
    command = [args.host, "--listen", "127.0.0.1:0", *h2c, *HOST_OPTIONS, "--no-startup-check", "--max-connections", "1000", str(image)]
    err = Path(tempfile.mkstemp(prefix="host-", suffix=".err", dir=args.work)[1])
    with open(err, "w") as stderr:
        process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=stderr, text=True, preexec_fn=limit)
    try:
        port = None
        while port is None:
            line = process.stdout.readline()
            check(line, "the host did not start")
            if "listening on" in line:
                port = int(line.strip().rsplit(":", 1)[1])
        while not process.stdout.readline().strip().endswith("ready"):
            pass

        # Serve one request and wait until the host is at rest, so that serving
        # and closing a connection have run once, to their end, while
        # descriptors are free: the answer goes out before the run that made it
        # is taken down, and the socket closes before its connection object
        # does. A host built with UndefinedBehaviorSanitizer checks an object's
        # dynamic type the first time it meets the type, and the check opens a
        # pipe: out of descriptors, the pipe fails and the sanitizer reports a
        # valid object as an error and stops the host. Only Linux has a
        # sanitizer build of the host.
        status, _, _ = request(port, "GET", "/hello")
        check(status == 200, f"before the descriptors ran out: {status}")
        if LINUX:
            wait_until_at_rest(process.pid)
        held = []
        for _ in range(120):
            try:
                held.append(socket.create_connection(("127.0.0.1", port), timeout=2))
            except OSError:
                break
        time.sleep(3)
        text = err.read_text()
        check("RLIMIT_NOFILE" in text, f"no descriptor-limit warning: {text[:400]}")
        accept_lines = text.count("accept failed")
        check(1 <= accept_lines <= 3, f"accept failures logged {accept_lines} times in 3 s")
        for sock in held:
            sock.close()
        time.sleep(1)
        status, _, _ = request(port, "GET", "/hello")
        check(status == 200, f"after descriptors were freed: {status}")
    finally:
        process.terminate()
        process.wait(timeout=30)


def test_hostile_worker(args, image):
    if PROTOCOL == "h2c":
        return  # The same host code; the HTTP/1.1 bytes show smuggling plainly.
    # A worker that breaks the protocol (the test hook answers /hostile?mode
    # with bad frames): the client gets 500 or 504 or a closed connection,
    # never bytes of the worker's choosing as a response, and the host keeps
    # serving.
    env = dict(os.environ, NEURA_SERVER_TEST_HOSTILE_WORKER="1")
    host = Host(args, image, "--request-timeout", "3", "--max-workers", "2", env=env)
    try:
        modes = ["oversize", "bad-length", "unknown-kind", "wrong-direction", "head-garbage", "two-heads",
                 "chunk-first", "done-first", "over-length", "short", "split-header", "framing-header", "die",
                 "silent", "calls"]
        for mode in modes:
            sock = socket.create_connection(("127.0.0.1", host.port), timeout=15)
            try:
                sock.sendall(f"GET /hostile?{mode} HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n".encode())
                reply = read_until_close(sock)
            finally:
                sock.close()
            check(reply.count(b"HTTP/1.1 ") <= 1, f"{mode}: a second response in the reply: {reply[:200]!r}")
            check(b"set-cookie" not in reply.lower(), f"{mode}: a header split in the reply: {reply[:200]!r}")
            if reply:
                status = int(reply.split(b" ", 2)[1])
                head, _, body = reply.partition(b"\r\n\r\n")
                if status == 200:
                    # Only a head whose framing the host wrote, and a body
                    # that matches it or is cut short by the close.
                    length = [line for line in head.split(b"\r\n") if line.lower().startswith(b"content-length:")]
                    check(len(length) == 1 and b"transfer-encoding" not in head.lower(),
                          f"{mode}: response framing {head!r}")
                    check(len(body) <= int(length[0].split(b":")[1]), f"{mode}: more body than declared: {reply!r}")
                else:
                    check(status in (500, 504), f"{mode}: status {status}")
            status, _, _ = request(host.port, "GET", "/hello")
            check(status == 200, f"after {mode}: {status}")
    finally:
        host.stop()


def read_response(sock):
    """One HTTP/1.1 response with a Content-Length: (status, body)."""
    data = b""
    while b"\r\n\r\n" not in data:
        chunk = sock.recv(65536)
        if not chunk:
            return 0, data
        data += chunk
    head, _, start = data.partition(b"\r\n\r\n")
    length = [int(line.split(b":")[1]) for line in head.split(b"\r\n") if line.lower().startswith(b"content-length:")]
    body = bytearray(start)  # Grows in place: a test's deadline must not wait for copies of a large body.
    while length and len(body) < length[0]:
        chunk = sock.recv(65536)
        if not chunk:
            break
        body += chunk
    return status_of(head), bytes(body)


def test_worker_answers(args, image):
    if PROTOCOL == "h2c":
        return  # The same host code; one HTTP/1.1 connection shows the order plainly.
    # A worker's response frames carry no request identifier: a worker
    # channel serves one request, and it is closed when that request ends.
    # A worker that sends a whole response and then another: the client gets
    # the first, and the next request on the same connection gets its own
    # answer from a new worker, never the second.
    env = dict(os.environ, NEURA_SERVER_TEST_HOSTILE_WORKER="1")
    host = Host(args, image, "--request-timeout", "3", "--max-workers", "2", env=env)
    try:
        for _ in range(5):
            with socket.create_connection(("127.0.0.1", host.port), timeout=15) as sock:
                sock.sendall(b"GET /hostile?two-responses HTTP/1.1\r\nHost: x\r\n\r\n")
                status, body = read_response(sock)
                check((status, body) == (200, b"first"), f"two responses: the first answer was {status} {body!r}")
                sock.sendall(b"GET /hello HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n")
                status, body = read_response(sock)
                check(status == 200 and b"second" not in body, f"two responses: the next answer was {status} {body!r}")
                check(read_until_close(sock) == b"", "two responses: more bytes after the next answer")
    finally:
        host.stop()
    # Workers that send a whole response while idle, before any Assign: a
    # ready worker found readable is discarded; one the host started for the
    # request answers that request only. Each answer names its worker, and no
    # two requests get one worker's answer.
    env = dict(os.environ, NEURA_SERVER_TEST_HOSTILE_WORKER="idle")
    host = Host(args, image, "--ready-workers", "2", "--max-workers", "4", env=env)
    try:
        answers = []
        for _ in range(8):
            status, _, body = request(host.port, "GET", "/hello")
            check(status in (200, 500), f"idle answers: status {status}")
            if status == 200:
                check(body.startswith(b"idle "), f"idle answers: {body!r}")
                answers.append(body)
        check(answers, "idle answers: no request got a worker's early answer")
        check(len(answers) == len(set(answers)), f"idle answers: one worker answered twice: {answers}")
    finally:
        host.stop()


def test_confinement(args, image):
    # The host is not dumpable: its user's other processes cannot read its
    # memory or environment. Workers and the zygote have no_new_privs; with
    # an SQL pool, a credential, a session setting (or a TLS key) loaded they
    # are not dumpable either.
    def no_new_privs(pid):
        for line in Path(f"/proc/{pid}/status").read_text().splitlines():
            if line.startswith("NoNewPrivs:"):
                return line.split()[1] == "1"
        return False

    def readable(path):
        try:
            Path(path).read_bytes()
            return True
        except PermissionError:
            return False

    for secrets in ([], ["--config", "sql.main.url=sqlite::memory:"], ["--config", "auth.staff.token=sixteen-bytes-or-more"],
                    ["--config", "sessions.origin=http://127.0.0.1"]):
        host = Host(args, image, "--ready-workers", "1", *secrets, expect_ready=not secrets)
        if not host.ready:  # A build without SQL.
            host.stop()
            continue
        try:
            check(not readable(f"/proc/{host.process.pid}/environ"), "the host's environment is readable")
            processes = []
            deadline = time.time() + 10
            while time.time() < deadline and len(processes) < 2:
                processes = host.children(running=True) + host.children(zygote=True, running=True)
                time.sleep(0.1)
            check(processes, "no worker or zygote to inspect")
            inspected = 0
            for pid in processes:
                try:
                    privileges = no_new_privs(pid)
                    worker_environment = readable(f"/proc/{pid}/environ")
                except FileNotFoundError:
                    continue  # Exited meanwhile.
                inspected += 1
                check(privileges, f"process {pid} lacks no_new_privs")
                check(worker_environment != bool(secrets), f"process {pid}: dumpable {worker_environment} with {secrets}")
            check(inspected > 0, "every process exited before it was inspected")
        finally:
            host.stop()


def read_until_close(sock):
    chunks = []
    try:
        while True:
            chunk = sock.recv(65536)
            if not chunk:
                break
            chunks.append(chunk)
    except (socket.timeout, ConnectionResetError):
        pass
    return b"".join(chunks)


def test_streaming(args, image):
    host = Host(args, image)
    try:
        port = host.port
        # A streamed response arrives as it is written: the first chunk well
        # before the producer's 300 ms pause ends.
        connection = http.client.HTTPConnection("127.0.0.1", port, timeout=30)
        started = time.time()
        connection.request("GET", "/stream?50")
        response = connection.getresponse()
        first = response.read(1000)
        first_at = time.time() - started
        rest = response.read()
        total_at = time.time() - started
        check(response.status == 200 and response.getheader("transfer-encoding") == "chunked"
              and response.getheader("content-length") is None and response.getheader("x-streamed") == "yes",
              f"streamed head: {response.status} {response.getheaders()}")
        check(first == b"a" * 1000 and len(rest) == 49000, f"streamed body: {len(first)} + {len(rest)}")
        check(total_at - first_at > 0.25, f"the first chunk came before the pause: {first_at:.3f} of {total_at:.3f} s")
        # Keep-alive continues after a streamed response.
        connection.request("GET", "/hello")
        response = connection.getresponse()
        check(response.status == 200 and response.read() == b"hello from http\n", "keep-alive after a stream")
        connection.close()

        # A streamed download past S-7 (8 MiB): not buffered, so not limited.
        status, headers, body = request(port, "GET", "/stream?12000", timeout=120)
        check(status == 200 and len(body) == 12_000_000 and body.count(b"a") == 12_000_000,
              f"12 MB streamed download: {status} {len(body)}")

        status, headers, body = request(port, "HEAD", "/stream?3")
        # HTTP/2 has no transfer codings (RFC 9113, 8.2.2).
        framing = "chunked" if PROTOCOL == "http/1.1" else None
        check(status == 200 and body == b"" and headers.get("transfer-encoding") == framing,
              f"HEAD of a stream: {status} {headers}")

        # A producer that fails after sending bytes: the body ends without its last chunk.
        with socket.create_connection(("127.0.0.1", port), timeout=10) as sock:
            sock.sendall(b"GET /stream-fail HTTP/1.1\r\nHost: t\r\n\r\n")
            reply = read_until_close(sock)
        check(status_of(reply) == 200 and b"7\r\npartial\r\n" in reply and not reply.endswith(b"0\r\n\r\n"),
              f"truncated stream: {reply[-80:]!r}")

        # S-6 is checked as a chunked body arrives, after the worker started.
        big = b"%x\r\n%s\r\n" % (600_000, b"z" * 600_000)
        reply = raw(port, b"POST /echo HTTP/1.1\r\nHost: t\r\nTransfer-Encoding: chunked\r\n\r\n" + big + big
                    + b"0\r\n\r\n")
        check(status_of(reply) == 413, f"chunked body over S-6: {reply[:80]!r}")
        status, _, body = request(port, "POST", "/echo", body=b"q" * 1_000_000)
        check(status == 201 and len(body) == 1_000_000, f"1 MB echo: {status} {len(body)}")
    finally:
        host.stop()
    check("the producer failed on purpose" in host.stderr(), "the failed producer is logged")


def test_streamed_request_body(args, image):
    host = Host(args, image, "--config", "streamed_body=yes", "--max-body-bytes", "64000000")
    try:
        port = host.port

        def pieces():
            for _ in range(200):
                yield b"u" * 100_000

        connection = http.client.HTTPConnection("127.0.0.1", port, timeout=60)
        connection.request("POST", "/upload", body=pieces(), encode_chunked=True)
        response = connection.getresponse()
        body = response.read()
        check(response.status == 200 and body.startswith(b"received 20000000 in "),
              f"20 MB streamed upload: {response.status} {body!r}")
        # The handler answers before reading; the rest of the body is
        # discarded and the connection stays usable.
        connection.request("POST", "/early", body=b"v" * 3_000_000)
        response = connection.getresponse()
        check(response.status == 200 and response.read() == b"early\n", "an answer before the body")
        connection.request("POST", "/upload", body=b"w" * 10)
        response = connection.getresponse()
        check(response.status == 200 and response.read() == b"received 10 in 1 reads\n", "after the early answer")
        connection.close()
        # A slow client: the handler reads the body as it comes.
        with socket.create_connection(("127.0.0.1", port), timeout=10) as sock:
            sock.sendall(b"POST /upload HTTP/1.1\r\nHost: t\r\nContent-Length: 6\r\nConnection: close\r\n\r\nabc")
            time.sleep(0.5)
            sock.sendall(b"def")
            reply = read_until_close(sock)
        check(status_of(reply) == 200 and reply.endswith(b"received 6 in 2 reads\n"), f"slow body: {reply!r}")
    finally:
        host.stop()


def test_stream_before_body(args, image):
    """The worker streams 8 MB back before it reads a 4 MB body: neither side may block the other.

    Not for --isolation=in-process: a handler writes to its client itself there, so this one and a
    client that sends its whole body first wait for each other until S-8.
    """
    host = Host(args, image, "--config", "streamed_body=yes", "--max-body-bytes", "64000000")
    try:
        connection = http.client.HTTPConnection("127.0.0.1", host.port, timeout=60)
        connection.request("POST", "/stream-first", body=b"x" * 4_000_000)
        response = connection.getresponse()
        data = response.read()
        check(response.status == 200 and len(data) == 8_000_000 + len(b"read 4000000")
              and data.endswith(b"read 4000000"), f"stream before the body: {response.status} {len(data)} {data[-20:]!r}")
        connection.close()
    finally:
        host.stop()


def test_http_body_adapters(args, image):
    host = Host(args, image, "--config", "http_body_adapters=yes")
    try:
        content = b"host body read, write, and close"
        with socket.create_connection(("127.0.0.1", host.port), timeout=5) as sock:
            sock.sendall(b"POST /echo HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\nContent-Length: "
                         + str(len(content)).encode("ascii") + b"\r\n\r\n" + content)
            response = http.client.HTTPResponse(sock)
            response.begin()
            check(response.status == 200 and response.chunked and response.read() == content,
                  "HostBody and HostSink streamed the complete request")
    finally:
        host.stop()


def test_deadline_from_head(args, image):
    # S-8 counts from the end of the head: a slow body plus the handler's
    # one-second nap pass a two-second deadline.
    host = Host(args, image, "--request-timeout", "2")
    try:
        started = time.time()
        with socket.create_connection(("127.0.0.1", host.port), timeout=10) as sock:
            sock.sendall(b"POST /nap HTTP/1.1\r\nHost: t\r\nContent-Length: 2\r\nConnection: close\r\n\r\na")
            time.sleep(1.5)
            sock.sendall(b"b")
            reply = read_until_close(sock)
        check(status_of(reply) == 504 and time.time() - started < 4, f"deadline from the head: {reply[:60]!r}")
    finally:
        host.stop()


def test_keep_alive_latency(args, image):
    # A response leaves without waiting for the client's delayed
    # acknowledgement (TCP_NODELAY, and the head sent with a small body):
    # with Nagle's algorithm each keep-alive response took about 40 ms.
    # A sanitized build (Tier 2 sets NEURA_TEST_SANITIZERS=1) handles each
    # request too slowly for the limit to tell that stall apart.
    if os.environ.get("NEURA_TEST_SANITIZERS") == "1":
        print("skipped: the latency limit does not hold in a sanitized build", flush=True)
        return
    # That stall is in every response of a connection, so in every round; a
    # busy runner slows one round and not the next, so the best of three
    # rounds on one connection counts. Every round is printed, pass or fail:
    # values in a narrow band near 40 ms are the stall, scattered ones are not.
    host = Host(args, image)
    try:
        connection = http.client.HTTPConnection("127.0.0.1", host.port, timeout=30)
        medians = []
        for attempt in range(3):
            times = []
            for n in range(40):
                started = time.perf_counter()
                connection.request("GET", f"/info?n={attempt * 40 + n}")
                response = connection.getresponse()
                response.read()
                times.append(time.perf_counter() - started)
                time.sleep(0.01)
            times.sort()
            medians.append(times[len(times) // 2])
            print(f"keep-alive latency: least {times[0] * 1000:.1f} ms, median {medians[-1] * 1000:.1f} ms, "
                  f"most {times[-1] * 1000:.1f} ms", flush=True)
            if medians[-1] < 0.03:
                break
        connection.close()
        check(min(medians) < 0.03,
              "keep-alive median latency " + ", ".join(f"{median * 1000:.1f}" for median in medians) + " ms")
    finally:
        host.stop()


def test_worker_reset(args, image):
    # The same global mutation, traps and body transfers both ways. Responses
    # depend only on the current assignment, even on a reused worker.
    def exercise(limit):
        host = Host(args, image, "--admin-listen", "127.0.0.1:0", "--worker-requests", str(limit),
                    "--ready-workers", "2", "--max-workers", "2", "--max-client-workers", "2")
        try:
            def query(index):
                if index % 17 == 6:
                    status, _, body = request(host.port, "GET", "/trap")
                    assert status == 500 and body == b'{"error":"internal"}'
                elif index % 9 == 7:
                    payload = bytes([index]) * 8193
                    status, _, body = request(host.port, "POST", "/echo", body=payload)
                    assert status == 201 and body == payload
                else:
                    status, _, body = request(host.port, "GET", f"/isolation?request-{index}")
                    assert status == 200 and body == f"/request-{index}".encode(), (index, status, body)
                return status, body

            answers = [query(0), query(1), query(2)]
            with ThreadPoolExecutor(max_workers=4) as pool:
                answers.extend(pool.map(query, range(3, 48)))
            admin = host.ports["admin"]
            starts = metric(admin, "neura_worker_starts_total")
            resets = metric(admin, "neura_worker_resets_total")
            if limit == 1:
                check(starts >= len(answers) and resets == 0, f"one process per request: {starts}, {resets}")
            else:
                check(starts < len(answers) and resets > 0, f"the worker was reused: {starts}, {resets}")
            return answers
        finally:
            host.stop()

    check(exercise(1) == exercise(7), "fresh and reusable workers answered identically")


def test_admin(args, image):
    check_admin(args, image)
    if LINUX:
        check_admin(args, image, "--isolation=in-process")


def check_admin(args, image, *options):
    host = Host(args, image, "--admin-listen", "127.0.0.1:0", *options)
    try:
        admin = host.ports.get("admin")
        check(admin is not None, f"admin listener: {host.ports}")
        if admin is None:
            return
        status, _, body = request(admin, "GET", "/livez")
        check(status == 200 and body == b"ok\n", f"/livez: {status} {body!r}")
        status, _, body = request(admin, "GET", "/readyz")
        check(status == 200 and body == b"ready\n", f"/readyz: {status} {body!r}")
        status, _, _ = request(admin, "POST", "/livez", body=b"")
        check(status == 405, f"POST /livez: {status}")
        status, _, _ = request(admin, "GET", "/nothing")
        check(status == 404, f"admin 404: {status}")
        # A connection from a loopback peer is answered only for a loopback
        # Host with an admin port: a page on another name that resolves here
        # (DNS rebinding) reads nothing. (A malformed Host is 400.)
        for name in (f"evil.example:{admin}", "localhost", f"127.0.0.1:{admin + 1}", f"localhost:{admin}.evil"):
            status, _, body = request(admin, "GET", "/metrics", headers={"Host": name})
            check(status in (400, 421) and b"test_" not in body, f"admin Host {name}: {status}")
        for name in (f"localhost:{admin}", f"LOCALHOST:{admin}", f"[::1]:{admin}"):
            status, _, _ = request(admin, "GET", "/livez", headers={"Host": name})
            check(status == 200, f"admin Host {name}: {status}")
        for _ in range(2):
            status, _, _ = request(host.port, "GET", "/metric")
            check(status == 200, f"/metric: {status}")
        status, headers, body = request(admin, "GET", "/metrics")
        text = body.decode()
        check(status == 200 and headers.get("content-type", "").startswith("text/plain; version=0.0.4"),
              f"/metrics: {status} {headers}")
        check("test_requests_total 4" in text and "test_depth -5" in text, f"application metrics: {text[-300:]}")
        check('neura_http_responses_total{class="2xx"}' in text and "neura_ready 1" in text, f"host metrics: {text[:400]}")
        check("# TYPE test_requests_total counter" in text and "# TYPE test_depth gauge" in text, "metric types")
        # A counter saturates at the largest int64 instead of wrapping.
        for _ in range(3):
            status, _, _ = request(host.port, "GET", "/metric-max")
            check(status == 200, f"/metric-max: {status}")
        check(metric(admin, "test_big_total") == 9223372036854775807, f"saturated counter: {metric(admin, 'test_big_total')}")
    finally:
        host.stop()


def test_dead_ready_worker(args, image):
    # A ready worker that has ended is never given a request: the host
    # discards it and the request runs once, in another worker.
    host = Host(args, image, "--ready-workers", "2")
    try:
        deadline = time.time() + 10
        # Running workers only: the startup check's worker can still be in
        # the list once it has exited, and killing it is refused on Windows.
        while len(host.children(running=True)) != 2 and time.time() < deadline:
            time.sleep(0.05)
        ready = host.children(running=True)
        check(len(ready) == 2, f"two ready workers: {ready}")
        for pid in ready:
            os.kill(pid, KILL)
        time.sleep(0.2)
        status, _, body = request(host.port, "GET", "/hello")
        check(status == 200 and body == b"hello from http\n", f"after the ready workers died: {status} {body!r}")
    finally:
        host.stop()
    check("a ready worker had ended" in host.stderr(), "the discarded worker is logged")


APPEND_SERVER = """
import Std.App as app;
import Std.Program as program;
import Std.Core.Result as results;
import Std.Fs.Fs as fs;
import Std.Fs.Path as fspath;
import * from Std.Core.Result;
import * from Std.Core.Unit;

let Append = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode => app.run(serve);

    let serve = func(context: app.Context) -> Result<Unit> =>
        context.serve_streamed(app.streaming_handler_of(
            new func(request: app.Request, body: app.BodyReader) -> Result<app.Response> => append(request)));

    let append = func(request: app.Request) -> Result<app.Response> {
        if (request.path == "/append") {
            match (fs.append_text(fspath.of(request.query), "ran\\n")) {
                Result.Err(problem) => {
                    return Result<app.Response>.Err(problem);
                },
                Result.Ok(_) => {},
            }
        }
        return Result<app.Response>.Ok(app.text(200, "appended\\n"));
    };
);
"""


def test_cut_assignment(args, image):
    # A bodyless request's Assign and BodyEnd are one write. Cut before the
    # whole Assign frame, the worker has run nothing and another one answers;
    # cut after it, the worker may have run the request: it is never run
    # again, and the client gets an error.
    if not args.fault_preload:
        print("--", "test_cut_assignment skipped: needs --fault-preload", flush=True)
        return
    directory = Path(args.work).resolve() / "cut"
    directory.mkdir(exist_ok=True)
    source = directory / "append-server.nra"
    source.write_text(APPEND_SERVER)
    built = directory / "append-server.nvr"
    build = subprocess.run([args.neura, "build", str(source), "-o", str(built)], capture_output=True, text=True)
    if build.returncode != 0:
        check(False, "the append server does not build: " + build.stdout + build.stderr)
        return
    for cut in ("before", "after"):
        record = directory / cut
        record.write_text("")
        env = dict(os.environ, LD_PRELOAD=args.fault_preload, NEURA_HOST_CUT_ASSIGN=cut)
        if cut == "after":  # The worker runs the request before the write fails.
            env["NEURA_HOST_CUT_WAIT"] = str(record)
        host = Host(args, built, f"--allow-fs={directory}", "--no-startup-check", "--ready-workers", "0",
                    "--admin-listen", "127.0.0.1:0", env=env)
        try:
            status, _, _ = request(host.port, "GET", "/append?" + str(record))
            retries = metric(host.ports["admin"], "neura_worker_retries_total")
        finally:
            host.stop()
        ran = len(record.read_text().splitlines())
        expected = (200, 1, 1) if cut == "before" else (500, 0, 1)
        check((status, retries, ran) == expected,
              f"write cut {cut} the end of the Assign: status, retries, runs {(status, retries, ran)}, not {expected}")


def test_refused_assignment(args, image):
    # A worker whose channel refuses the Assign has run nothing: the request
    # goes to a new worker, once, and runs exactly once. The test hook
    # NEURA_SERVER_TEST_REFUSE_ASSIGN=N makes the first N workers refuse.
    # The zygote exists on Linux only.
    for start in ("zygote", "exec") if LINUX else ("exec",):
        for ready in ("0", "1"):
            env = dict(os.environ, NEURA_SERVER_TEST_REFUSE_ASSIGN="1")
            host = Host(args, image, "--worker-start", start, "--ready-workers", ready, "--no-startup-check",
                        "--admin-listen", "127.0.0.1:0", env=env)
            label = f"{start}, {ready} ready"
            try:
                if ready == "1":
                    # The ready worker took the refusal; it must be in the
                    # pool before the request, or the request starts its own.
                    deadline = time.time() + 10
                    while metric(host.ports["admin"], "neura_workers_ready") != 1 and time.time() < deadline:
                        time.sleep(0.01)
                status, _, _ = request(host.port, "GET", "/metric")
                check(status == 200, f"refused assignment ({label}): {status}")
                admin = host.ports["admin"]
                check(metric(admin, "test_requests_total") == 2, f"the request ran once ({label})")
                check(metric(admin, "neura_worker_retries_total") == 1, f"one retry ({label})")
                # A worker that took its Assign is never replaced.
                status, _, _ = request(host.port, "GET", "/trap")
                check(status == 500, f"trap after a retry ({label}): {status}")
                check(metric(admin, "neura_worker_retries_total") == 1, f"a trap is not retried ({label})")
            finally:
                host.stop()
            check("a worker refused its assignment; using a new one" in host.stderr(), f"retry logged ({label})")
    # The new worker refuses too: no third worker, the client gets 500.
    env = dict(os.environ, NEURA_SERVER_TEST_REFUSE_ASSIGN="2")
    host = Host(args, image, "--ready-workers", "0", "--no-startup-check", "--admin-listen", "127.0.0.1:0", env=env)
    try:
        status, _, body = request(host.port, "GET", "/metric")
        check(status == 500 and body == b'{"error":"internal"}', f"two refusals: {status} {body!r}")
        check(metric(host.ports["admin"], "test_requests_total") is None, "nothing ran after two refusals")
        check(metric(host.ports["admin"], "neura_worker_retries_total") == 1, "two refusals are one retry")
        status, _, _ = request(host.port, "GET", "/hello")
        check(status == 200, f"after two refusals: {status}")
    finally:
        host.stop()
    check("the new worker refused its assignment too" in host.stderr(), "second refusal logged")


def test_zygote_restart(args, image):
    # A zygote that ends is replaced; requests are still served.
    host = Host(args, image, "--ready-workers", "0")
    try:
        zygotes = host.children(zygote=True)
        check(len(zygotes) == 1, f"one zygote: {zygotes}")
        # The zygote forks with one thread: no lock or thread state of the
        # image load can reach a worker.
        for pid in zygotes:
            threads = len(list(Path(f"/proc/{pid}/task").glob("*")))
            check(threads == 1, f"the zygote has one thread: {threads}")
        for pid in zygotes:
            os.kill(pid, KILL)
        time.sleep(0.2)
        status, _, body = request(host.port, "GET", "/hello")
        check(status == 200 and body == b"hello from http\n", f"after the zygote died: {status} {body!r}")
        # The new zygote is a child of the connection thread that started
        # it. When that thread ends, the zygote moves to another host
        # thread, and a reading of the thread lists that straddles the move
        # sees it in neither, so the reading is repeated for a while.
        deadline = time.monotonic() + 5
        while True:
            replaced = host.children(zygote=True)
            if (len(replaced) == 1 and replaced != zygotes) or time.monotonic() >= deadline:
                break
            time.sleep(0.05)
        check(len(replaced) == 1 and replaced != zygotes,
              f"a new zygote: {zygotes} then {replaced}; host log:\n{host.stderr()}")
    finally:
        host.stop()
    check("the worker zygote ended; starting a new one" in host.stderr(), "the zygote restart is logged")


def test_process_bound(args, image):
    # A worker holds its S-1 slot until it has been reaped, so the workers,
    # exited or not, never outnumber S-1 plus S-2 (B-S4). The zygote is
    # Linux's.
    for start in ("zygote", "exec") if LINUX else ("exec",):
        # Twelve clients from one address: both slots are open to that address,
        # and a request may wait for its slot longer than a loaded machine
        # needs to serve the eleven before it, so that every request is served.
        host = Host(args, image, "--worker-start", start, "--max-workers", "2", "--ready-workers", "1",
                    "--max-queue", "256", "--max-client-workers", "2", "--request-timeout", "300")
        peak = [0]
        stop = threading.Event()

        def sample():
            while not stop.is_set():
                peak[0] = max(peak[0], len(host.children()))
                time.sleep(0.002)

        def load(statuses):
            connection = http.client.HTTPConnection("127.0.0.1", host.port, timeout=330)
            for _ in range(25):
                connection.request("GET", "/info")
                response = connection.getresponse()
                response.read()
                statuses.append(response.status)
            connection.close()

        try:
            sampler = threading.Thread(target=sample)
            sampler.start()
            statuses = []
            threads = [threading.Thread(target=load, args=(statuses,)) for _ in range(12)]
            for thread in threads:
                thread.start()
            for thread in threads:
                thread.join()
            stop.set()
            sampler.join()
            check(statuses.count(200) == 300, f"bounded load ({start}): {sorted(set(statuses))} {len(statuses)}")
            # S-1 + S-2 = 3; on Windows S-1 + S-2 + 1 (docs/runtime/ServerHost.md).
            bound = 4 if WINDOWS else 3
            check(0 < peak[0] <= bound, f"workers at the peak ({start}): {peak[0]}, the bound is {bound}")
            # A worker the zygote has just cloned keeps the name neura-zygote
            # until it renames itself, and a zygote whose host thread ended
            # moves to another thread between two readings (as in
            # test_zygote_restart), so one reading can count two zygotes or
            # none. The reading is repeated for a while; the count must still
            # settle at exactly one.
            expected = 1 if start == "zygote" else 0
            deadline = time.monotonic() + 5
            while True:
                zygotes = host.children(zygote=True)
                if len(zygotes) == expected or time.monotonic() >= deadline:
                    break
                time.sleep(0.05)
            check(len(zygotes) == expected, f"zygote count ({start}): {zygotes}")
        finally:
            stop.set()
            host.stop()


def test_step_limit(args, image):
    # --max-steps bounds each request's execution; past it the execution
    # traps, the client gets 500, and the next request runs in a new worker.
    host = Host(args, image, "--max-steps", "2000000")
    try:
        status, _, body = request(host.port, "GET", "/spin?1000")
        check(status == 200 and body.startswith(b"spun "), f"within the step limit: {status} {body!r}")
        status, _, body = request(host.port, "GET", "/spin?5000000")
        check(status == 500 and body == b'{"error":"internal"}', f"past the step limit: {status} {body!r}")
        status, _, _ = request(host.port, "GET", "/hello")
        check(status == 200, f"after the step limit: {status}")
    finally:
        host.stop()
    check("2000000 steps" in host.stderr(), "the step-limit trap is logged")


def test_drain_waiting(args, image):
    # Hold the only S-1 slot with a partially sent body. The queued
    # request must get its 503 before the admitted request releases S-1.
    host = Host(args, image, "--max-workers", "1", "--ready-workers", "1", "--max-queue", "1",
                "--admin-listen", "127.0.0.1:0", "--no-startup-check", "--drain-timeout", "15",
                "--body-idle-timeout", "30", "--min-body-rate", "0")
    active = http.client.HTTPConnection("127.0.0.1", host.port, timeout=15)
    try:
        def wait_for(name):
            deadline = time.monotonic() + 10
            while metric(host.ports["admin"], name) != 1:
                if time.monotonic() >= deadline:
                    raise AssertionError(f"{name} never reached 1")
                time.sleep(0.01)

        active.request("POST", "/echo", body=b"a", headers={"Content-Length": "2"})
        wait_for("neura_workers_running")
        with ThreadPoolExecutor(max_workers=1) as pool:
            queued = pool.submit(request, host.port, "GET", "/hello")
            wait_for("neura_requests_waiting")
            host.process.send_signal(TERMINATE)
            try:
                status, headers, _ = queued.result(timeout=5)
                check(status == 503 and headers.get("retry-after") == "1", f"queued at drain: {status} {headers}")
            finally:
                active.send(b"b")
            response = active.getresponse()
            check(response.status == 201 and response.read() == b"ab", "admitted request completed during drain")
        check(host.process.wait(15) == 0, "drain with queued request exited cleanly")
    finally:
        active.close()
        host.stop()


def test_drain_completes_responses(args, image):
    host = Host(args, image, "--drain-timeout", "10", "--admin-listen", "127.0.0.1:0")
    try:
        results = {}

        def nap():
            results["nap"] = request(host.port, "GET", "/nap")

        # The drain is asked for once a worker has the request: before that
        # the request is not in flight, and a loaded machine can take longer
        # to start the client than any fixed wait. The startup check's worker
        # holds its slot until it is reaped, so the count is zero first.
        admin = host.ports["admin"]

        def running(wanted, alive=lambda: True):
            deadline = time.time() + 30
            while time.time() < deadline and alive():
                if wanted(metric(admin, "neura_workers_running")):
                    return True
                time.sleep(0.02)
            return False

        check(running(lambda count: count == 0), "no worker holds a slot before the request")
        thread = threading.Thread(target=nap)
        thread.start()
        check(running(lambda count: (count or 0) >= 1, thread.is_alive), "a worker has the request when the drain starts")
        host.process.send_signal(TERMINATE)
        thread.join()
        code = host.process.wait(15)
        status, _, body = results.get("nap", (0, {}, b""))
        check(status == 200 and body == b"rested\n", f"a request in flight during the drain: {status} {body!r}")
        check(code == 0, f"drain status: {code}")
    finally:
        host.stop()


def silent_origin():
    """A listener that accepts, reads and never answers; `closed` is set when a peer ends its connection."""
    listener = socket.create_server(("127.0.0.1", 0))
    accepted, closed = threading.Event(), threading.Event()

    def serve():
        try:
            peer, _ = listener.accept()
        except OSError:
            return
        with peer:
            peer.settimeout(30)
            try:
                while peer.recv(65536):
                    accepted.set()
            except ConnectionError:
                pass
            except OSError:
                return
            closed.set()

    threading.Thread(target=serve, daemon=True).start()
    return listener, accepted, closed


def test_services(args, _image):
    # The zygote makes the services of its one-shot workers before it forks
    # them, and other workers make their own: programs see no difference, and
    # each of two workers has services that work and share nothing.
    image = Path(args.work) / "services-server.nvr"
    subprocess.run([args.neura, "build", Path(args.source) / "tests/server/fixtures/services-server.nra", "-o", image],
                   check=True, timeout=60)
    directory = Path(args.work).resolve() / "services"
    directory.mkdir(exist_ok=True)
    (directory / "file").write_text("from the file")

    class Origin(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            self.send_response(200)
            self.send_header("Content-Length", "11")
            self.end_headers()
            self.wfile.write(b"from origin")

        def log_message(self, *_):
            pass

    origin = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Origin)
    threading.Thread(target=origin.serve_forever, daemon=True).start()
    secure = None
    if args.tls:
        certificate, key = directory / "cert.pem", directory / "key.pem"
        subprocess.run([args.openssl, "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", str(key), "-out",
                        str(certificate), "-days", "2", "-subj", "/CN=localhost", "-addext",
                        "subjectAltName=DNS:localhost"], check=True, capture_output=True)
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(certificate, key)
        secure = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Origin)
        secure.socket = context.wrap_socket(secure.socket, server_side=True)
        threading.Thread(target=secure.serve_forever, daemon=True).start()
    try:
        for start in ("zygote", "exec") if LINUX else ("exec",):
            host = Host(args, image, "--worker-start", start, "--allow-fs", "--allow-net", "--allow-http-client")
            try:
                expected = {"/listen": b"listened", f"/file?{directory / 'file'}": b"from the file",
                            f"/fetch?http://127.0.0.1:{origin.server_port}/": b"from origin"}
                for path, want in expected.items():
                    for _ in range(2):
                        status, _, body = request(host.port, "GET", path)
                        check((status, body) == (200, want), f"{start} {path}: {status} {body!r}")
                if secure:
                    for _ in range(2):
                        status, _, body = request(host.port, "GET", f"/tls?127.0.0.1:{secure.server_port}",
                                                  headers={"X-Ca": str(certificate)})
                        check((status, body) == (200, b"shook hands"), f"{start} TLS connect: {status} {body!r}")
                drawn = [request(host.port, "GET", "/entropy") for _ in range(3)]
                check(all(status == 200 for status, _, _ in drawn) and len({body for _, _, body in drawn}) == 3,
                      f"{start} entropy of three workers: {drawn}")
                listener, accepted, closed = silent_origin()
                with listener:
                    status, _, _ = request(host.port, "GET",
                                           f"/abandon?http://127.0.0.1:{listener.getsockname()[1]}/")
                    check(status == 500 and accepted.is_set() and closed.wait(10),
                          f"{start} a fetch at a worker's end: {status}, {accepted.is_set()}, {closed.is_set()}")
                status, _, body = request(host.port, "GET", "/listen")
                check((status, body) == (200, b"listened"), f"{start} after an abandoned fetch: {status} {body!r}")
            finally:
                host.stop()
    finally:
        origin.shutdown()
        if secure:
            secure.shutdown()


def test_changed_prefix(args, _image):
    # A file system prefix is resolved when a worker starts: a link that
    # changes while the host runs grants its new target to later workers.
    image = Path(args.work) / "changed-prefix.nvr"
    subprocess.run([args.neura, "build", Path(args.source) / "tests/server/fixtures/services-server.nra", "-o", image],
                   check=True, timeout=60)
    directory = Path(args.work).resolve() / "prefix"
    shutil.rmtree(directory, ignore_errors=True)
    for name in ("first", "second"):
        (directory / name).mkdir(parents=True)
        (directory / name / "file").write_text(name)
    link = directory / "link"
    link.symlink_to("first")
    host = Host(args, image, f"--allow-fs={link}", "--ready-workers", "0")
    try:
        for name, other in (("first", "second"), ("second", "first")):
            if name == "second":
                link.unlink()
                link.symlink_to("second")
            status, _, body = request(host.port, "GET", f"/file?{link / 'file'}")
            check((status, body) == (200, name.encode()), f"prefix to {name}: {status} {body!r}")
            status, _, body = request(host.port, "GET", f"/file?{directory / other / 'file'}")
            check(status == 500, f"{other} while the prefix leads to {name}: {status} {body!r}")
    finally:
        host.stop()


def test_unknown_service(args, image):
    # A worker reports an import it cannot bind, whoever would have made its
    # services: the same status and message at the startup check with each
    # start, and an error for a request. (The host may end that request's
    # worker before it has written its message, so only the check is asked.)
    listing = subprocess.run([args.neura, "disassemble", str(image)], capture_output=True, text=True, check=True).stdout
    check(listing.count('"neura.env.get"') == 1, "the image imports neura.env.get")
    source = Path(args.work) / "unknown-service.nvra"
    source.write_text(listing.replace('"neura.env.get"', '"neura.env.gex"'))
    changed = Path(args.work) / "unknown-service.nvr"
    subprocess.run([args.neura, "assemble", str(source), "-o", str(changed)], check=True, capture_output=True)
    for start in ("zygote", "exec") if LINUX else ("exec",):
        host = Host(args, changed, "--worker-start", start, "--no-startup-check", "--ready-workers", "0")
        try:
            status = request(host.port, "GET", "/hello")[0]
            check(status == 500, f"{start}, a request with an unknown service: {status}")
        finally:
            host.stop()
        host = Host(args, changed, "--worker-start", start, expect_ready=False)
        code = host.process.wait(30)
        host.stop()
        check(code == 1 and re.search(r"import \d+ \(neura\.env\.gex version 1\) is not available", host.stderr()),
              f"{start}, the startup check with an unknown service: {code}, {host.stderr()[-400:]!r}")


def test_startup_check(args, image):
    host = Host(args, image, "--config", "refuse_startup=yes", expect_ready=False)
    code = host.process.wait(30)
    check(code == 1 and not host.ports, f"refused startup: status {code}, ports {host.ports}")
    check("startup check failed" in host.stderr(), "startup failure is reported")
    host.stop()


def test_stopped_startup_worker(args, image):
    # The startup check's worker answers and then does not exit: the preload
    # stops it there. It is killed when its grace period (5 s) ends, and the
    # start has failed. A client that began a /readyz request meanwhile and
    # ends it once the host's parts are gone is still answered; the preload
    # keeps the process for that long. The host sleeps through the grace period:
    # a wait that spins would use about as much processor time as it is long.
    if not args.fault_preload:
        print("--", "test_stopped_startup_worker skipped: needs --fault-preload", flush=True)
        return
    import resource

    def processor_time():
        used = resource.getrusage(resource.RUSAGE_CHILDREN)
        return used.ru_utime + used.ru_stime

    marker = Path(args.work).resolve() / "stopped-startup-worker"
    marker.unlink(missing_ok=True)
    env = dict(os.environ, LD_PRELOAD=args.fault_preload, NEURA_HOST_STOP_AT_EXIT=str(marker),
               NEURA_HOST_SLOW_EXIT="3000")
    started = time.time()
    used = processor_time()
    host = Host(args, image, "--admin-listen", "127.0.0.1:0", "--allow-env", env=env, expect_ready=None)
    try:
        port = int(host.process.stdout.readline().strip().rsplit(":", 1)[1])  # "admin on", printed before the check.
        while not marker.exists() and time.time() - started < 10:
            time.sleep(0.02)
        time.sleep(3)  # A request's head has 5 s, as the worker: begin it late enough to outlast the worker.
        with socket.create_connection(("127.0.0.1", port), timeout=15) as probe:
            probe.sendall(f"GET /readyz HTTP/1.1\r\nHost: localhost:{port}\r\n".encode())
            while time.time() - started < 20 and ("not listening" not in host.stderr() or host.children(zygote=True)):
                time.sleep(0.02)  # The host ends its zygote last.
            probe.sendall(b"Connection: close\r\n\r\n")
            answer = b"".join(iter(lambda: probe.recv(4096), b""))
        check(status_of(answer) == 503 and answer.endswith(b"stopping\n"), f"/readyz of a host that is gone: {answer!r}")
        try:
            code = host.process.wait(20)
        except subprocess.TimeoutExpired:
            code = None
        waited = time.time() - started
        check(code == 1 and 4 < waited < 15, f"a start whose worker stays: status {code} after {waited:.1f} s")
        used = processor_time() - used
        check(used < 1, f"the host slept until then: {used:.2f} s of processor time")
        check('"worker_exit":"signal 9"' in host.stderr(), f"the worker was killed: {host.stderr()[-400:]!r}")
    finally:
        for pid in host.children():
            os.kill(pid, signal.SIGKILL)
        host.stop(KILL)


def test_host_memory_failure(args, image):
    # A host-memory failure in the host's own main thread ends the process with
    # the documented status and one line, not a crash or an uncaught exception
    # (docs/runtime/NVM.md, "Host memory"): 71 for a failed allocation, 70 for
    # a size refusal. The preload fails the main thread's allocation of the
    # --config value below, which read_options copies inside main's try block.
    if not args.fault_preload:
        print("--", "test_host_memory_failure skipped: needs --fault-preload (a sanitizer build or not Linux has none)", flush=True)
        return
    for fault, status, line in (
            ("bad_alloc", 71, "neura: fatal: out of host memory"),
            ("length_error", 70, "neura: fatal: internal error: host_fault_preload"),
            ("bad_array_new_length", 70, "neura: fatal: internal error: std::bad_array_new_length")):
        env = dict(os.environ, LD_PRELOAD=args.fault_preload, NEURA_HOST_FAULT=fault, NEURA_HOST_FAULT_SIZE="5001")
        host = Host(args, image, "--config", "k=" + "a" * 4998, env=env, expect_ready=False)
        try:
            try:
                code = host.process.wait(15)
            except subprocess.TimeoutExpired:
                code = None
            lines = host.stderr().splitlines()
            check(code == status, f"{fault}: status {code}, want {status}; stderr {lines[-3:]}")
            check(bool(lines) and lines[-1] == line, f"{fault}: last stderr line {lines[-1:]}, want {line!r}")
        finally:
            host.stop()


def test_failed_start_while_spawner_goes_to_sleep(args, image):
    # The thread that keeps the ready workers sleeps once it has them all. A
    # start that fails between that thread's look at its condition and its
    # sleep must still wake it, or the host waits for that thread for ever
    # instead of ending with status 1. The preload makes the gap two seconds
    # long, and has the host wait half a second for the check's worker, so
    # that the start fails within the gap.
    if not args.fault_preload:
        print("--", "test_failed_start_while_spawner_goes_to_sleep skipped: needs --fault-preload", flush=True)
        return
    env = dict(os.environ, LD_PRELOAD=args.fault_preload, NEURA_HOST_SLOW_WAIT="2000")
    host = Host(args, image, "--config", "refuse_startup=yes", "--ready-workers", "1", "--worker-start", "exec",
                env=env, expect_ready=None)
    try:
        try:
            code = host.process.wait(15)
        except subprocess.TimeoutExpired:
            code = None
        check(code == 1, f"a failed start while the spawner goes to sleep: status {code}")
        check("startup check failed" in host.stderr(), "the start failed for the check")
    finally:
        host.stop(KILL)


def test_one_reload(args, image):
    # One request to reload makes one: the main loop, which looks at the flag
    # several times a second, clears it.
    line = "reloaded the TLS certificate and key"
    host = Host(args, image)
    try:
        for expected in (1, 2):
            reload(args, host)
            deadline = time.time() + 15
            while host.stderr().count(line) < expected and time.time() < deadline:
                time.sleep(0.05)
            time.sleep(1.5)
            found = host.stderr().count(line)
            check(found == expected, f"{expected} requests to reload: {found} reloads")
        status, _, _ = request(host.port, "GET", "/hello")
        check(status == 200, f"after the reloads: {status}")
    finally:
        host.stop()


def test_windows_commands(args, image):
    # Windows has no SIGHUP: `neura-server-host --reload <pid>` sets the
    # host's reload event (W27). A worker needs the --channel its host gives
    # it, and the zygote needs Linux.
    host = Host(args, image)
    try:
        result = subprocess.run([args.host, "--reload", str(host.process.pid)], capture_output=True, text=True,
                                timeout=30)
        check(result.returncode == 0 and not result.stderr, f"--reload: {result.returncode} {result.stderr!r}")
        deadline = time.time() + 10
        while "reloaded the TLS certificate and key" not in host.stderr() and time.time() < deadline:
            time.sleep(0.05)
        check("reloaded the TLS certificate and key" in host.stderr(), "--reload reaches the host")
        status, _, _ = request(host.port, "GET", "/hello")
        check(status == 200, f"after --reload: {status}")
    finally:
        host.stop()
    for options, expected in ((["--reload"], "--reload expects the process identifier"),
                              (["--reload", "host"], "--reload expects the process identifier"),
                              (["--reload", str(host.process.pid)], "no server host with process identifier")):
        result = subprocess.run([args.host, *options], capture_output=True, text=True, timeout=30)
        check(result.returncode == 1 and expected in result.stderr, f"{options}: {result.returncode} {result.stderr!r}")
    result = subprocess.run([args.host, "--worker", str(image)], capture_output=True, text=True, timeout=60)
    check(result.returncode == 70 and "--channel" in result.stderr,
          f"a worker without its channel: {result.returncode} {result.stderr!r}")
    result = subprocess.run([args.host, "--listen", "127.0.0.1:0", "--worker-start", "zygote", str(image)],
                            capture_output=True, text=True, timeout=60)
    check(result.returncode == 1 and "--worker-start zygote needs Linux" in result.stderr,
          f"the zygote on Windows: {result.returncode} {result.stderr!r}")


def test_in_process_resolver(args, _image):
    image = Path(args.work) / "resolve-server.nvr"
    source = Path(args.source) / "tests/server/fixtures/resolve-server.nra"
    subprocess.run([args.neura, "build", source, "-o", image], check=True, timeout=60)
    for scheduler in ("reference", "parallel"):
        with tempfile.TemporaryDirectory(dir=args.work) as directory:
            host = Host(args, image, "--scheduler=" + scheduler, "--isolation=in-process", "--allow-net",
                        "--record-dir", directory, "--request-timeout", "10", "--no-startup-check")
            try:
                for _ in range(2):
                    status, _, body = request(host.port, "GET", "/resolve")
                    check((status, body) == (200, b"2"), f"{scheduler} resolver: {status} {body!r}")
            finally:
                host.stop()
            traces = list(Path(directory).glob("*.trace"))
            check(len(traces) == 2, f"{scheduler} resolver traces: {traces}")
            for trace in traces:
                replay = subprocess.run([args.neura, "run", "--replay", trace, image],
                                        capture_output=True, timeout=60)
                check(replay.returncode == 0, f"{scheduler} resolver replay: {replay.stderr}")


def test_in_process_deadline(args, image):
    # A CPU-only loop cannot rely on a provider to observe the deadline.
    # Its interrupted execution must leave the shared cache usable.
    for scheduler in ("reference", "parallel"):
        timeout = "4" if os.environ.get("NEURA_TEST_SANITIZERS") == "1" else "1"
        host = Host(args, image, "--scheduler=" + scheduler, "--isolation=in-process",
                    "--max-steps", "100000000000", "--request-timeout", timeout, "--no-startup-check")
        try:
            status, _, body = request(host.port, "GET", "/spin?10000")
            check(status == 200 and body == b"spun 29994\n", f"{scheduler} spin: {status} {body!r}")
            status, _, body = request(host.port, "GET", "/spin-forever")
            check(status == 504, f"{scheduler} deadline: {status} {body!r}")
            status, _, body = request(host.port, "GET", "/spin?10000")
            check(status == 200 and body == b"spun 29994\n", f"{scheduler} after timeout: {status} {body!r}")
        finally:
            host.stop()


def test_in_process_static_arrays(args, _image):
    # The host keeps VM state from one request for the next. A static array
    # that one request made must not be there for the other, whether both
    # come over one connection or from two clients. One request runs at a
    # time (S-1), so the second one runs on what the first one left.
    image = Path(args.work) / "static-arrays.nvr"
    source = Path(args.source) / "tests/server/fixtures/static-arrays.nra"
    subprocess.run([args.neura, "build", source, "-o", image], check=True, timeout=60)
    expected = {"/literal": b"16", "/returned": b"55"}
    host = Host(args, image, "--isolation=in-process", "--max-workers", "1", "--max-client-workers", "1",
                "--no-startup-check")
    try:
        first, second = (http.client.HTTPConnection("127.0.0.1", host.port, timeout=30) for _ in range(2))
        for name, clients in (("one connection", (first, first)), ("two clients", (first, second))):
            for paths in (("/literal", "/returned"), ("/returned", "/literal"), ("/literal", "/literal")):
                for client, path in zip(clients * 2, paths * 2):
                    client.request("GET", path)
                    response = client.getresponse()
                    answer = response.status, response.read()
                    check(answer == (200, expected[path]), f"{name}, {path} of {paths}: {answer}")
        first.close()
        second.close()
        check("trap" not in host.stderr(), f"in-process static arrays: {host.stderr()}")
    finally:
        host.stop()


def test_in_process_slots(args, image):
    # Runner slots are shared by all connections and bounded by S-1: every
    # request starts from fresh state whichever connection used its slot
    # before, a run that trapped or was cut off leaves nothing behind, and
    # connections do not each keep a runner.
    host = Host(args, image, "--isolation=in-process", "--max-workers", "2", "--max-client-workers", "2",
                "--max-steps", "100000000000", "--request-timeout", "2", "--admin-listen", "127.0.0.1:0")
    try:
        admin = host.ports["admin"]

        def client(index):
            connection = http.client.HTTPConnection("127.0.0.1", host.port, timeout=30)
            answers = []
            for n in range(20):
                query = f"client-{index}-{n}"
                if (index + n) % 13 == 5:
                    connection.request("GET", "/trap")
                    response = connection.getresponse()
                    answers.append((response.status, response.read()) == (500, b'{"error":"internal"}'))
                    continue
                connection.request("GET", "/isolation?" + query)
                response = connection.getresponse()
                answers.append((response.status, response.read()) == (200, b"/" + query.encode()))
            connection.close()
            return all(answers)

        with ThreadPoolExecutor(max_workers=32) as pool:
            check(all(pool.map(client, range(32))), "in-process requests start from fresh state")
        # A run that trapped takes its slot with it, and the last two may have:
        # one more request leaves a slot to count.
        check(request(host.port, "GET", "/isolation?last")[2] == b"/last", "a request after the clients")
        built = metric(admin, "neura_inproc_runner_slots_built")
        check(built is not None and 1 <= built <= 2, f"runner slots are bounded by S-1: {built}")
        deadline = time.time() + 5
        while metric(admin, "neura_inproc_runner_slots_busy") != 0 and time.time() < deadline:
            time.sleep(0.01)
        check(metric(admin, "neura_inproc_runner_slots_busy") == 0, "every runner slot was returned")

        # The deadline ends a run part-way, on the connection of the next one
        # and on another.
        connection = http.client.HTTPConnection("127.0.0.1", host.port, timeout=30)
        connection.request("GET", "/isolation?before")
        check(connection.getresponse().read() == b"/before", "before a cut-off run")
        connection.request("GET", "/spin-forever")
        response = connection.getresponse()
        check((response.status, response.read()) == (504, b'{"error":"timeout"}'), "a cut-off run")
        connection.request("GET", "/isolation?after")
        check(connection.getresponse().read() == b"/after", "after a cut-off run")
        connection.close()
        check(request(host.port, "GET", "/isolation?other")[2] == b"/other", "another connection after a cut-off run")
    finally:
        host.stop()


def test_in_process_storage(args, image):
    # A slot keeps the storage of its host requests and answers. No byte of
    # one request may show in the next, whose fields are shorter, fewer or
    # absent: /mirror answers with everything its request holds, and the
    # answer has to be the one a worker of its own gives.
    def message(fill, target, fields, length, method="POST"):
        lines = [f"{method} /mirror?{fill * target} HTTP/1.1", "Host: localhost"]
        lines += [f"{fill}{n}: {fill * size}" for n, size in enumerate(fields)]
        if method == "POST":
            lines.append(f"Content-Length: {length}")
        return "\r\n".join(lines).encode() + b"\r\n\r\n" + fill.encode() * length

    large = [message("s", 900, [700, 1, 60, 0, 300] * 4, 9000), message("t", 40, [40] * 30, 300000),
             message("u", 3000, [], 1)]
    # A slot is given up after a run that collected its heap, as those for
    # the large ones do. These leave it, with its storage, to the next.
    small = [message("a", 1, [1], 1), message("b", 0, [], 0, "GET"), message("c", 17, [0, 16, 15] * 3, 40),
             message("d", 0, [], 0), message("e", 90, [80, 0, 1, 30], 120)]

    def answer(connection, data):
        connection.sendall(data)
        response = http.client.HTTPResponse(connection)
        response.begin()
        fields = [field for field in response.getheaders() if field[0].lower() not in ("date", "x-request-id")]
        return response.status, fields, response.read()

    def pipelined_answer(replies):
        # As answer() gives it, of a stream with other answers behind it.
        status = int(replies.readline().split()[1])
        fields = []
        while (line := replies.readline().rstrip(b"\r\n")) != b"":
            name, value = line.decode("latin-1").split(":", 1)
            fields.append((name, value.lstrip()))
        length = next(int(value) for name, value in fields if name.lower() == "content-length")
        return status, [field for field in fields if field[0].lower() not in ("date", "x-request-id")], replies.read(length)

    alone = Host(args, image, "--no-startup-check")
    try:
        expected = {}
        for data in large + small:
            with socket.create_connection(("127.0.0.1", alone.port), timeout=30) as connection:
                expected[data] = answer(connection, data)
                check(expected[data][0] == 200, f"a mirrored request: {expected[data][0]}")
        lines = [dict(fields)["X-Line"] for _, fields, _ in expected.values()]
        check(len(set(lines)) == len(lines), f"the requests differ: {len(set(lines))} of {len(lines)}")
    finally:
        alone.stop()

    host = Host(args, image, "--isolation=in-process", "--max-workers", "1", "--max-client-workers", "1",
                "--no-startup-check", env={**os.environ, "NEURA_TIER3_COUNTS": "1"})
    try:
        with socket.create_connection(("127.0.0.1", host.port), timeout=30) as first, \
                socket.create_connection(("127.0.0.1", host.port), timeout=30) as second:
            # Long enough for the handler to run in native code, which is what
            # serves its host requests from kept storage.
            for n in range(500):
                order = [small[(n + i * (1 + n % 4)) % len(small)] for i in range(len(small))]
                if n % 10 == 9:
                    order.insert(2, large[n // 10 % len(large)])
                for i, sent in enumerate(order):
                    for connection in (first, second)[:1 + i % 2]:
                        actual = answer(connection, sent)
                        if actual != expected[sent]:
                            check(False, f"round {n}: {sent[:60]!r} got {actual[0]} {actual[1]} {actual[2][:60]!r}")
                            return
            # Sent at once, the next requests are in the connection's buffer
            # while one runs, and take the place of its body there. A client
            # that leaves within a body ends its request between two of them.
            for n in range(40):
                order = [small[(n + i * (1 + n % 4)) % len(small)] for i in range(12)]
                if n % 4 == 3:
                    order[5:5] = [large[n % len(large)], large[(n + 1) % len(large)]]
                sender = threading.Thread(target=first.sendall, args=(b"".join(order),), daemon=True)
                sender.start()
                with first.makefile("rb") as replies:
                    for i, sent in enumerate(order):
                        actual = pipelined_answer(replies)
                        if actual != expected[sent]:
                            check(False, f"pipelined {n}.{i}: {sent[:60]!r} got {actual[0]} {actual[1]} {actual[2][:60]!r}")
                            return
                sender.join()
                with socket.create_connection(("127.0.0.1", host.port), timeout=30) as leaving:
                    leaving.sendall(large[n % 2][:-(1 + n * 200)])
    finally:
        host.stop()
    counts = [int(line.rsplit("HostCalls=", 1)[1]) for line in host.stderr().splitlines() if "HostCalls=" in line]
    if not counts:
        print("SKIP: this build runs no native code that could serve a request", flush=True)
        return
    check(sum(count >= 2 for count in counts) > 500, f"few runs served their requests in place: {len(counts)}")


def test_in_process_connections_end(args, image):
    # The state a connection's last request left goes when the connection
    # does. That must neither harm the host, whatever ran before on the
    # connection, nor leave memory behind.
    def connect(host, *paths):
        connection = http.client.HTTPConnection("127.0.0.1", host.port, timeout=30)
        answers = []
        for path in paths:
            connection.request("GET", path)
            response = connection.getresponse()
            answers.append((response.status, response.read()))
        connection.close()
        return answers

    def memory():
        status = Path(f"/proc/{host.process.pid}/status").read_text()
        return [int(line.split()[1]) >> 10 for line in status.splitlines() if line.startswith(("VmRSS:", "VmSize:"))]

    hello = (200, b"hello from http\n")

    # A request cut off at its deadline leaves no state, as a trap does.
    host = Host(args, image, "--isolation=in-process", "--no-startup-check", "--request-timeout", "1",
                "--max-steps", "100000000000")
    try:
        late, after = connect(host, "/spin-forever", "/hello")
        check((late[0], after) == (504, hello), f"after a deadline: {late}, {after}")
        time.sleep(0.05)
        check(host.process.poll() is None and connect(host, "/hello") == [hello],
              f"another client after a connection with a deadline closed: {host.stderr()[-300:]}")
    finally:
        code = host.stop()
    check(code == 0, f"the host's end after a deadline: {code}")

    # AddressSanitizer keeps freed memory back, 256 MB of it by default: with
    # little of that, what the connections leave behind shows there too.
    env = dict(os.environ)
    if env.get("NEURA_TEST_SANITIZERS") == "1":
        env["ASAN_OPTIONS"] = ":".join(filter(None, (env.get("ASAN_OPTIONS"), "quarantine_size_mb=1")))
    host = Host(args, image, "--isolation=in-process", "--no-startup-check", env=env)
    try:
        for n in range(10):
            check(connect(host, "/trap", "/hello")[1] == hello, f"after a trap, connection {n}")
            time.sleep(0.05)
            check(host.process.poll() is None and connect(host, "/hello") == [hello],
                  f"another client after connection {n} trapped and closed: {host.stderr()[-300:]}")
        if LINUX:
            # A sanitized host holds some MB of a connection for a few ms after
            # its end: they are not what connections leave behind.
            settle = 0.3 if os.environ.get("NEURA_TEST_SANITIZERS") == "1" else 0
            time.sleep(settle)
            virtual, resident = memory()
            for _ in range(600):
                check(connect(host, "/hello") == [hello], "one of many connections")
            time.sleep(settle)
            virtual_after, resident_after = memory()
            check(resident_after - resident < 16, f"600 connections: resident {resident} -> {resident_after} MB")
            check(virtual_after - virtual < 20000, f"600 connections: virtual {virtual} -> {virtual_after} MB")
    finally:
        code = host.stop()
    check(code == 0, f"the host's end after its connections: {code}")


def test_in_process_trap_then_close(args, image):
    # A run that trapped is thrown away. The state that replaces it for the
    # connection's next request must not outlive what it was built from when
    # the connection closes: that once aborted the host.
    host = Host(args, image, "--isolation=in-process")
    try:
        for n in range(20):
            connection = http.client.HTTPConnection("127.0.0.1", host.port, timeout=30)
            for path, wanted in (("/trap", (500, b'{"error":"internal"}')), (f"/isolation?{n}", (200, f"/{n}".encode()))):
                connection.request("GET", path)
                response = connection.getresponse()
                check((response.status, response.read()) == wanted, f"connection {n}: {path}")
            connection.close()
        check(request(host.port, "GET", "/isolation?last")[2] == b"/last", "after connections with a trap")
        check(host.process.poll() is None, f"the host ended: {host.process.poll()} {host.stderr()[-300:]}")
    except OSError as error:
        host.process.wait(10)
        check(False, f"a client ended the host: {error!r} {host.process.poll()} {host.stderr()[-300:]}")
    finally:
        host.stop()


def test_in_process_late_answer(args, image):
    if PROTOCOL == "h2c":
        return  # About keeping an HTTP/1.1 connection.
    # The host's deadline is 50 ms before S-8. An answer whose last byte
    # leaves between the two is complete, and unless it says "Connection:
    # close" the client's next request on the connection is answered. The
    # client reads nothing until then, so the host is still writing.
    # A sanitized build makes less than 2 MB of the answer in a second: there
    # it is smaller, though still more than the sockets hold, and S-8 later.
    size, limit = (6_000_000, 10) if os.environ.get("NEURA_TEST_SANITIZERS") == "1" else (12_000_000, 2)
    for loops in ([], ["--in-process-executors", "1"]) if LINUX else ([],):
        host = Host(args, image, "--isolation=in-process", "--request-timeout", str(limit), *loops,
                    "--max-response-bytes", str(size))
        late = 0
        try:
            check(len(request(host.port, "GET", f"/big?{size}")[2]) == size, f"{loops}: a large answer")
            for attempt in range(30):
                with socket.socket() as client:
                    client.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 65536)
                    client.settimeout(30)
                    client.connect(("127.0.0.1", host.port))
                    start = time.monotonic()
                    client.sendall(f"GET /big?{size} HTTP/1.1\r\nHost: 127.0.0.1:{host.port}\r\n\r\n".encode())
                    time.sleep(max(0, start + limit - 0.048 + attempt % 5 * 0.006 - time.monotonic()))
                    try:
                        status, body = read_response(client)
                    except ConnectionError:
                        continue  # Past S-8, cut short.
                    if status != 200 or len(body) != size:
                        continue
                    late += 1
                    try:
                        client.sendall(f"GET /hello HTTP/1.1\r\nHost: 127.0.0.1:{host.port}\r\n\r\n".encode())
                        answer = read_response(client)
                    except ConnectionError as error:
                        answer = error
                    check(answer == (200, b"hello from http\n"), f"{loops}: after a late answer: {answer}")
                if late == 3:
                    break
            check(late == 3, f"{loops}: {late} late answers of 3")
        finally:
            host.stop()


def test_in_process_admission(args, image):
    # S-1, S-3 and S-16 admit, queue and refuse the same requests with a
    # thread per connection and with event loops, and leave another client
    # its share. The held requests sleep until S-8, far longer than this
    # takes; every step waits for the host's own counters.
    for loops in ([], ["--in-process-executors", "1"], ["--in-process-executors", "2"]):
        host = Host(args, image, "--isolation=in-process", "--max-workers", "3", "--max-client-workers", "2",
                    "--max-queue", "3", "--request-timeout", "20", "--admin-listen", "127.0.0.1:0", *loops)
        connections = []

        def connect(address):
            connections.append(http.client.HTTPConnection("127.0.0.1", host.port, timeout=30,
                                                          source_address=(address, 0)))
            return connections[-1]

        def counts():
            text = request(host.ports["admin"], "GET", "/metrics")[2].decode()
            values = dict(line.rsplit(" ", 1) for line in text.splitlines() if not line.startswith("#"))
            return tuple(int(values[name]) for name in ("neura_workers_running", "neura_requests_waiting",
                                                        "neura_http_rejected_total"))

        try:
            start = counts()
            check(start == (0, 0, 0), f"{loops}: before any request: {start}")
            for n in range(9):
                connect("127.0.0.1").request("GET", "/sleep")
                deadline = time.time() + 10
                while sum(counts()) != n + 1 and time.time() < deadline:
                    time.sleep(0.002)
            check(counts() == (2, 3, 4), f"{loops}: running, waiting and refused of nine: {counts()}")
            for connection in connections[5:9]:
                response = connection.getresponse()
                check((response.status, response.getheader("Retry-After"), response.read()) ==
                      (503, "1", b'{"error":"unavailable"}'), f"{loops}: a request over S-3: {response.status}")
            other = connect("127.0.0.2")
            for n in range(5):
                other.request("GET", f"/isolation?{n}")
                check(other.getresponse().read() == f"/{n}".encode(), f"{loops}: another client beside one at S-16")
            # S-3 is full, so the first client's next requests are refused, bodies or not.
            again = connect("127.0.0.1")
            for method, body in (("GET", None), ("POST", b"body"), ("POST", iter([b"chunked"]))):
                again.request(method, "/echo", body=body)
                response = again.getresponse()
                check((response.status, response.read()) == (503, b'{"error":"unavailable"}'),
                      f"{loops}: {method} over S-3: {response.status}")
            # The other client's slot is free soon after its last answer.
            settled, deadline = counts(), time.time() + 10
            while settled != (2, 3, 7) and time.time() < deadline:
                time.sleep(0.002)
                settled = counts()
            check(settled == (2, 3, 7), f"{loops}: after the other client: {settled}")
        finally:
            host.stop(KILL)
            for connection in connections:
                connection.close()


def labelled_metric(port, sample):
    for line in request(port, "GET", "/metrics")[2].decode().splitlines():
        if line.startswith(sample + " "):
            return int(line.rsplit(" ", 1)[1])
    return None


def check_threads_beside_executors(args, image):
    # A connection under --h2c keeps a thread, whichever protocol its client
    # then speaks: the loops hold none, and every request is answered.
    host = Host(args, image, "--isolation=in-process", "--in-process-executors", "1", "--max-workers", "4",
                "--max-client-workers", "4", "--request-timeout", "3", "--admin-listen", "127.0.0.1:0")
    connections = []
    try:
        admin = host.ports["admin"]
        before = len(os.listdir(f"/proc/{host.process.pid}/task"))
        for n in range(20):
            check(request(host.port, "GET", f"/isolation?{n}")[2] == f"/{n}".encode(), "HTTP/2 beside executors")
        for n in range(20):
            connection = http.client.HTTPConnection("127.0.0.1", host.port, timeout=30)
            connections.append(connection)
            connection.request("GET", f"/isolation?{n}")
            check(connection.getresponse().read() == f"/{n}".encode(), "HTTP/1.1 on an h2c listener")
        held = metric(admin, "neura_inproc_executor_connections")
        threads = len(os.listdir(f"/proc/{host.process.pid}/task"))
        check(held == 0 and threads >= before + 20, f"h2c connections: {held} held by loops, {before} to {threads} threads")
        slow = []
        thread = threading.Thread(target=lambda: slow.append(request(host.port, "GET", "/sleep")[0]))
        thread.start()
        while metric(admin, "neura_workers_running") != 1 and thread.is_alive():
            time.sleep(0.005)
        check(request(host.port, "GET", "/isolation?beside")[2] == b"/beside" and thread.is_alive(), "beside /sleep")
        thread.join()
        check(slow == [504], f"/sleep over HTTP/2: {slow}")
    finally:
        for connection in connections:
            connection.close()
        host.stop()


def test_in_process_executors(args, image):
    # One event loop for every connection: a request that waits or computes
    # for long must not hold up another connection's, and an idle connection
    # must not hold a thread.
    refused = subprocess.run([args.host, "--listen", "127.0.0.1:0", "--in-process-executors", "1", str(image)],
                             capture_output=True, text=True, timeout=30)
    check(refused.returncode == 1 and "requires --isolation=in-process" in refused.stderr,
          f"executors without in-process mode: {refused.returncode} {refused.stderr[-200:]}")
    if PROTOCOL == "h2c":
        return check_threads_beside_executors(args, image)
    host = Host(args, image, "--isolation=in-process", "--in-process-executors", "1", "--max-workers", "4",
                "--max-client-workers", "4", "--max-steps", "100000000000", "--request-timeout", "3",
                "--admin-listen", "127.0.0.1:0")
    connections = []
    try:
        admin = host.ports["admin"]

        def handoffs(cause):
            return labelled_metric(admin, f'neura_inproc_executor_handoffs_total{{cause="{cause}"}}')

        quick = http.client.HTTPConnection("127.0.0.1", host.port, timeout=30)

        def ask(path):
            quick.request("GET", path)
            response = quick.getresponse()
            return response.status, response.read()

        for n in range(50):
            check(ask(f"/isolation?{n}") == (200, f"/{n}".encode()), "state left behind on a loop")
        check(handoffs("wait") == 0, f"requests that wait for nothing gave the loop away: {handoffs('wait')}")
        # The first /sleep is alone on its loop until it waits, and must give
        # the loop away itself. The requests beside the second one come while
        # it may still be starting: the monitor may then take the loop first.
        for path, causes in (("/sleep", ["wait"]), ("/sleep", ["wait", "long"]), ("/spin-forever", ["long"])):
            before = sum(map(handoffs, causes))
            results = []
            thread = threading.Thread(target=lambda path=path: results.append(request(host.port, "GET", path)[0]))
            started = time.time()
            thread.start()
            while metric(admin, "neura_workers_running") != 1 and time.time() - started < 2:
                time.sleep(0.005)
            while causes == ["wait"] and handoffs("wait") == before and time.time() - started < 2:
                time.sleep(0.005)
            times = []
            for n in range(20):
                asked = time.time()
                check(ask(f"/isolation?{path}{n}") == (200, f"/{path}{n}".encode()), f"beside {path}")
                times.append(time.time() - asked)
            check(sorted(times)[10] < 0.05 and max(times) < 1 and time.time() - started < 2.5,
                  f"requests waited behind {path}: {times}")
            thread.join()
            check(results == [504], f"{path}: {results}")
            check(sum(map(handoffs, causes)) > before, f"{path} did not change the loop's thread ({' or '.join(causes)})")
            check(ask("/isolation?after") == (200, b"/after"), f"fresh state after {path}")
        quick.close()

        # Each idle connection has been served once.
        for _ in range(300):
            connection = http.client.HTTPConnection("127.0.0.1", host.port, timeout=30)
            connection.request("GET", "/hello")
            check(connection.getresponse().read() == b"hello from http\n", "one of many connections")
            connections.append(connection)
        held = metric(admin, "neura_inproc_executor_connections")
        threads = len(os.listdir(f"/proc/{host.process.pid}/task"))
        check(held == 300 and threads <= 40, f"300 idle connections: {held} held, {threads} threads")
        # They do not hold up the drain either.
        started = time.time()
        code = host.stop()
        check(code == 0 and time.time() - started < 3, f"drain with idle connections: {code}")
    finally:
        for connection in connections:
            connection.close()
        host.stop()


def test_in_process_waits_in_native_code(args, image):
    # Reading a body and writing a response are served from inside native code
    # (NVM.md, "Host requests in native code"), also when they wait for the
    # client. The only event loop must change hands before such a wait.
    if PROTOCOL == "h2c":
        return  # Its connections keep a thread each.
    host = Host(args, image, "--isolation=in-process", "--in-process-executors", "1", "--max-workers", "4",
                "--max-client-workers", "4", "--config", "streamed_body=yes", "--no-startup-check",
                "--admin-listen", "127.0.0.1:0", env={**os.environ, "NEURA_TIER3_COUNTS": "1"})

    def begin(path, size, sent):
        sock = socket.create_connection(("127.0.0.1", host.port), timeout=30)
        sock.sendall(f"POST {path} HTTP/1.1\r\nHost: t\r\nContent-Length: {size}\r\nConnection: close\r\n\r\n".encode())
        sock.sendall(b"b" * sent)
        return sock

    def finish(sock, left):
        sock.sendall(b"b" * left)
        with sock:
            return b"".join(iter(lambda: sock.recv(1 << 16), b""))

    def handoffs(path):
        # A sanitized build needs so long to get to the wait for a body that
        # the loop has been taken from it as from a long request: there that
        # counts as well. The wait of a response must be the cause everywhere.
        sanitized = os.environ.get("NEURA_TEST_SANITIZERS") == "1"
        causes = ("wait", "long") if sanitized and path == "/upload" else ("wait",)
        return sum(labelled_metric(host.ports["admin"], f'neura_inproc_executor_handoffs_total{{cause="{cause}"}}')
                   for cause in causes)

    try:
        for n in range(8):
            answer = finish(begin("/upload", 300_000, 0), 300_000)
            check(b"received 300000 in " in answer, f"upload {n}: {answer[-80:]}")
            if n < 4:
                answer = finish(begin("/stream-first", 5, 5), 0)
                check(b"read 5" in answer, f"stream {n}: {answer[-80:]}")
        # Half a body, and a response of 8 MB that its client does not read.
        for path, size, sent in (("/upload", 700_000, 350_000), ("/stream-first", 5, 5)):
            before = handoffs(path)
            sock = begin(path, size, sent)
            deadline = time.time() + 5
            while handoffs(path) == before and time.time() < deadline:
                time.sleep(0.005)
            check(handoffs(path) > before, f"{path}: the loop did not change hands before the wait")
            times = []
            for _ in range(20):
                asked = time.time()
                check(request(host.port, "POST", "/early", body=b"")[2] == b"early\n", f"beside a waiting {path}")
                times.append(time.time() - asked)
            check(max(times) < 1, f"requests waited behind {path}: {times}")
            answer = finish(sock, size - sent)
            wanted = b"received 700000 in " if path == "/upload" else b"read 5"
            check(wanted in answer, f"{path} after its wait: {answer[-80:]}")
        # A runner writes its last run's counts when it is used again: one
        # request at a time would leave the runners of the waits idle.
        together = [begin("/upload", 2000, 1000) for _ in range(4)]
        until = time.time() + 10
        while metric(host.ports["admin"], "neura_workers_running") < 4 and time.time() < until:
            time.sleep(0.005)
        for sock in together:
            finish(sock, 1000)
    finally:
        host.stop()
    # A count of nearly every read and write says that the waiting ones, in
    # the middle, were served in place too. Few other requests make so many.
    served = sorted(int(line.rsplit("HostCalls=", 1)[1]) for line in host.stderr().splitlines() if "HostCalls=" in line)
    if not served:
        print("SKIP: this build runs no native code that could serve a request", flush=True)
        return
    check(served[-1] >= 3900 and any(650 <= count <= 1500 for count in served), f"requests served in place: {served}")


def test_parallel_isolation(args, image):
    with tempfile.TemporaryDirectory(dir=args.work) as directory:
        host = Host(args, image, "--scheduler=parallel", "--scheduler-workers=2", "--isolation=in-process",
                    "--allow-env", "--config-env-prefix", "SCHED_TEST_",
                    "--record-dir", directory, "--request-timeout", "4", "--no-startup-check",
                    env={**os.environ, "SCHED_TEST_auth.staff.token": "test-only-environment-value", "NEURA_VISIBLE_TEST": "public"})
        try:
            with ThreadPoolExecutor(2) as workers:
                statuses = list(workers.map(lambda _: request(host.port, "GET", "/nap")[0], range(2)))
            check(statuses == [200, 200], f"overlapping in-process requests: {statuses}")
            hidden = request(host.port, "GET", "/env?SCHED_TEST_auth.staff.token")
            visible = request(host.port, "GET", "/env?NEURA_VISIBLE_TEST")
            check(hidden[0] == 404 and visible[2] == b"found public", "in-process environment filtering")
            request(host.port, "GET", "/hello", headers={"Authorization": "Bearer example"})
            request(host.port, "GET", "/hello", headers={"Neura-Sensitive": "yes"})
        finally:
            host.stop()
        files = list(Path(directory).glob("*.trace"))
        check(len(files) == 4, f"only ordinary requests should have traces: {files}")
        for trace in files:
            replay = subprocess.run([args.neura, "run", "--replay", trace, image],
                                    capture_output=True, timeout=30)
            check(replay.returncode == 0, f"parallel handler replay failed: {replay.stderr}")


def test_record_replay(args, image):
    directory = Path(args.work) / "traces"
    shutil.rmtree(directory, ignore_errors=True)
    directory.mkdir()
    host = Host(args, image, "--record-dir", str(directory), "--no-startup-check", "--ready-workers", "0")
    try:
        status, _, _ = request(host.port, "POST", "/echo", body=b"recorded")
        check(status == 201, f"recorded request: {status}")
    finally:
        host.stop()
    traces = sorted(directory.glob("*.trace"))
    check(len(traces) == 1, f"one trace per request: {traces}")
    if traces:
        result = subprocess.run([args.neura, "run", "--replay", str(traces[0]), str(image)],
                                capture_output=True, text=True, timeout=60)
        check(result.returncode == 0, f"replay without a host: {result.returncode} {result.stderr}")

    # The client has the whole answer to a HEAD before the program has written
    # its stream, and closes: the program still runs to its end.
    shutil.rmtree(directory, ignore_errors=True)
    directory.mkdir()
    host = Host(args, image, "--record-dir", str(directory), "--no-startup-check", "--ready-workers", "0")
    try:
        status, _, _ = request(host.port, "HEAD", "/stream?3")
        check(status == 200, f"a recorded HEAD: {status}")
    finally:
        host.stop()
    traces = list(directory.glob("*.trace"))
    check(len(traces) == 1, f"one trace of a HEAD: {traces}")
    check("ended abnormally" not in host.stderr(), f"the worker of a HEAD: {host.stderr()}")

    # A request without a body does not ask the host for one: over HTTP/2 its
    # head has ended the stream, and its length is known as well.
    for method, path, body, reads in (("GET", "/hello", None, False), ("POST", "/echo", None, False),
                                      ("POST", "/echo", b"recorded", True)):
        shutil.rmtree(directory, ignore_errors=True)
        directory.mkdir()
        host = Host(args, image, "--record-dir", str(directory), "--no-startup-check", "--ready-workers", "0")
        try:
            status, _, _ = request(host.port, method, path, body=body)
            check(status == (201 if method == "POST" else 200), f"a {method} with the body {body!r}: {status}")
        finally:
            host.stop()
        traces = list(directory.glob("*.trace"))
        check(len(traces) == 1, f"one trace of a {method}: {traces}")
        asked = any(b"body.read" in trace.read_bytes() for trace in traces)
        check(asked == reads, f"a {method} with the body {body!r} asked the host for it: {asked}")


    # Configuration lookups of every outcome replay from their traces, which
    # hold the answer the host gave then.
    for key, status, answer in (("greeting", 200, b"hi"), ("from_env", 200, b"first"), ("missing", 404, None)):
        shutil.rmtree(directory, ignore_errors=True)
        directory.mkdir()
        host = Host(args, image, "--record-dir", str(directory), "--no-startup-check", "--isolation=in-process",
                    "--config", "greeting=hi", "--config-env-prefix", "NEURA_TEST_",
                    env={**os.environ, "NEURA_TEST_from_env": "first"})
        try:
            actual, _, body = request(host.port, "GET", f"/config?{key}")
            check(actual == status and answer in (None, body), f"a recorded lookup of {key}: {actual} {body!r}")
        finally:
            host.stop()
        traces = list(directory.glob("*.trace"))
        check(len(traces) == 1, f"one trace of a lookup: {traces}")
        for trace in traces:
            result = subprocess.run([args.neura, "run", "--replay", str(trace), str(image)],
                                    capture_output=True, text=True, timeout=60)
            check(result.returncode == 0, f"replay of a lookup of {key}: {result.returncode} {result.stderr}")


def test_in_process_config(args, image):
    # A slot writes each configuration value over the last one. Long, short,
    # absent, refused and invalid values in turn answer as a worker of its own.
    options = ["--config", "long=" + "l" * 5000, "--config", "short=s", "--config", "empty=",
               "--config", "both=file", "--config", "sql_like=visible", "--config-env-prefix", "NEURA_TEST_",
               "--config", "cleared=file", "--no-startup-check"]
    env = os.environb | {b"NEURA_TEST_from_env": b"e" * 300, b"NEURA_TEST_both": b"environment",
                         b"NEURA_TEST_latin": b"caf\xe9 secret", b"NEURA_TEST_auth.staff.token": b"test-only-environment-value",
                         b"NEURA_TEST_sql.main.url": b"hidden", b"NEURA_TEST_cleared": b""}
    keys = ["long", "short", "missing", "long", "auth.staff.token", "from_env", "empty", "long", "latin", "both",
            "sessions.origin", "sql_like", "sql.main.url", "cleared"]

    def ask(host, key):
        status, _, body = request(host.port, "GET", "/config?" + key)
        return status, body

    alone = Host(args, image, *options, env=env)
    try:
        expected = {key: ask(alone, key) for key in keys}
    finally:
        alone.stop()
    check(expected["long"] == (200, b"l" * 5000) and expected["both"] == (200, b"environment"), f"values: {expected}")
    check(all(expected[key][0] == 404 for key in ("missing", "auth.staff.token", "sessions.origin",
                                                      "sql.main.url")), f"absent values: {expected}")
    check(expected["cleared"] == (200, b""), f"an empty variable, not the file's value: {expected['cleared']}")
    host = Host(args, image, "--isolation=in-process", "--max-workers", "1", "--max-client-workers", "1", *options,
                env=env)
    try:
        for n in range(1200):
            key = keys[(n + n // len(keys)) % len(keys)]
            actual = ask(host, key)
            if actual != expected[key]:
                check(False, f"lookup {n} of {key}: {actual[0]} {actual[1][:60]!r}, not {expected[key][0]}")
                return
    finally:
        host.stop()


def test_host_settings_hidden(args, image):
    # The host's own settings, from its options and from the environment, are
    # set and in use here, and no program reads one: as configuration, behind
    # a zero byte, or as the variable that holds it. What a program may read
    # is found beside each, so an absent answer means a refused one.
    image = Path(args.work) / "host-settings.nvr"
    subprocess.run([args.neura, "build", Path(args.source) / "tests/server/fixtures/host-settings.nra", "-o", image],
                   check=True, capture_output=True)
    with socket.create_server(("127.0.0.1", 0)) as free:
        port = free.getsockname()[1]
    origin = f"http://127.0.0.1:{port}"
    options = ["--listen", f"127.0.0.1:{port}", "--allow-env", "--no-startup-check", "--config-env-prefix", "NEURA_TEST_",
               "--config", "shown=option", "--config", "authority=visible", "--config", "sessions=visible",
               "--config", "auth.staff.principal=hidden-principal", "--config", "auth.staff.token=hidden-option-token"]
    env = {**os.environ, "NEURA_TEST_variable": "found", "NEURA_TEST_origin": origin,
           "NEURA_TEST_auth.other.token": "hidden-variable-token", "NEURA_TEST_sql.other.url": "hidden-variable-url"}
    hidden = ["auth.staff.principal", "auth.staff.token", "auth.other.token", "sql.other.url"]
    variables = ["origin", "auth.other.token"]
    sessions = ["--config", f"sessions.origin={origin}", "--config", "sessions.capacity=77"]
    with tempfile.TemporaryDirectory(dir=args.work) as traces:
        for mode in ([], ["--isolation=in-process"], ["--isolation=in-process", "--record-dir", traces]):
            host = Host(args, image, *mode, *options, *sessions, expect_ready=False,
                        env={**env, "NEURA_TEST_sessions.ttl": "7777"})
            keys, names = [*hidden, "sessions.origin", "sessions.capacity", "sessions.ttl"], [*variables, "sessions.ttl"]
            if not host.ready:  # A build without SQL has no sessions.
                host.stop()
                check("requires a build with SQLite" in host.stderr(), f"{mode}: the host did not start: {host.stderr()}")
                host, keys, names = Host(args, image, *mode, *options, env=env), hidden, variables
            try:
                def ask(path):
                    status, _, body = request(port, "GET", path)
                    return status, body

                for key, value in (("shown", b"option"), ("variable", b"found"), ("authority", b"visible"),
                                   ("sessions", b"visible")):
                    check(ask(f"/config?{key}") == (200, value), f"{mode}: the setting {key}: {ask(f'/config?{key}')}")
                check(ask("/env?NEURA_TEST_variable") == (200, b"found found"), f"{mode}: an ordinary variable")
                for key in keys:
                    answer = ask(f"/config?{key}")
                    check(answer == (404, b"unset"), f"{mode}: a program read the host's {key}: {answer}")
                for key in [*keys, "variable"]:
                    answer = ask(f"/config-nul?{key}")
                    check(answer == (404, b"unset"), f"{mode}: {key} was read behind a zero byte: {answer}")
                for name in names:
                    answer = ask(f"/env?NEURA_TEST_{name}")
                    check(answer == (404, b"missing"), f"{mode}: a program read the variable of {name}: {answer}")
            finally:
                host.stop()


def test_without_host(args, image):
    result = subprocess.run([args.neura, "run", str(image)], capture_output=True, text=True, timeout=60)
    check(result.returncode == 1 and "run this image with neura-server-host" in result.stderr,
          f"neura run of a server image: {result.returncode} {result.stderr}")


def test_tls(args, image):
    if not args.tls:
        result = subprocess.run([args.host, "--tls-listen", "127.0.0.1:0", "--cert", "c.pem", "--key", "k.pem",
                                 str(image)], capture_output=True, text=True, timeout=60)
        check(result.returncode == 1 and "no TLS adapter" in result.stderr, f"no TLS build: {result.stderr}")
        return
    directory = Path(args.work) / "tls"
    directory.mkdir(exist_ok=True)
    certificate = directory / "cert.pem"
    key = directory / "key.pem"
    subprocess.run([args.openssl, "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", str(key), "-out",
                    str(certificate), "-days", "2", "-subj", "/CN=localhost", "-addext",
                    "subjectAltName=IP:127.0.0.1,DNS:localhost"], check=True, capture_output=True)
    host = Host(args, image, "--tls-listen", "127.0.0.1:0", "--cert", str(certificate), "--key", str(key))
    try:
        check("https" in host.ports and "http" in host.ports, f"both listeners: {host.ports}")
        context = ssl.create_default_context(cafile=str(certificate))
        connection = http.client.HTTPSConnection("127.0.0.1", host.ports["https"], context=context, timeout=30)
        connection.request("GET", "/hello")
        response = connection.getresponse()
        body = response.read()
        check(response.status == 200 and body == b"hello from https\n", f"HTTPS GET: {response.status} {body!r}")
        connection.request("POST", "/echo", body=b"over tls", headers={"Content-Type": "text/plain"})
        response = connection.getresponse()
        body = response.read()
        check(response.status == 201 and body == b"over tls", f"HTTPS POST: {response.status} {body!r}")
        connection.close()
        status, _, body = request(host.port, "GET", "/hello")
        check(status == 200 and body == b"hello from http\n", f"plain beside TLS: {status} {body!r}")
        if args.curl:
            for url, expected in ((f"https://127.0.0.1:{host.ports['https']}/hello", "hello from https"),
                                  (f"http://127.0.0.1:{host.port}/hello", "hello from http")):
                code, _, text, err = curl_version(args, url, cafile=certificate)
                check(code == 0 and text == expected + "\n", f"curl {url}: {code} {text!r} stderr={err!r}")
            code, _, text, err = curl_version(args, f"https://127.0.0.1:{host.ports['https']}/echo", cafile=certificate,
                                         method="POST", body=b"curl body")
            check(code == 0 and text == "curl body", f"curl POST: {code} {text!r} stderr={err!r}")
            # curl --http2 offers h2 and http/1.1 by ALPN. A build with
            # HTTP/2 selects h2 (decision 9 as amended), one without it
            # http/1.1. A curl without HTTP/2 (--curl-no-http2) cannot ask.
            expected = "2" if args.http2_client else "1.1"
            if args.curl_no_http2:
                print("SKIP: curl --http2 negotiates: this curl has no HTTP/2 (docs/ContinuousIntegration.md)", flush=True)
            else:
                code, version, _, err = curl_version(args, f"https://127.0.0.1:{host.ports['https']}/hello", "http2",
                                                cafile=certificate)
                check(code == 0 and version == expected, f"curl --http2 negotiates {expected}: {code} {version!r} stderr={err!r}")
        # A plain HTTP request on the TLS port fails the handshake and leaves the host serving.
        raw(host.ports["https"], b"GET / HTTP/1.1\r\nHost: t\r\n\r\n", timeout=3)
        status, _, _ = request(host.port, "GET", "/hello")
        check(status == 200, f"after a failed handshake: {status}")
    finally:
        host.stop()
    missing = subprocess.run([args.host, "--tls-listen", "127.0.0.1:0", "--cert", str(directory / "none.pem"),
                              "--key", str(key), str(image)], capture_output=True, text=True, timeout=60)
    check(missing.returncode == 1, f"missing certificate: {missing.returncode} {missing.stderr}")


def tls_material(args, name="tls", subject="localhost"):
    directory = Path(args.work) / name
    directory.mkdir(exist_ok=True)
    certificate = directory / "cert.pem"
    key = directory / "key.pem"
    subprocess.run([args.openssl, "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", str(key), "-out",
                    str(certificate), "-days", "2", "-subj", f"/CN={subject}", "-addext",
                    "subjectAltName=IP:127.0.0.1,DNS:localhost"], check=True, capture_output=True)
    return certificate, key


def curl_version(args, url, *options, cafile=None, method=None, body=None):
    """The exit status, the negotiated HTTP version, the body and curl's standard error of one curl request.
    `options` are curl long options without their dashes (curl_request.py). Every check message carries the
    standard error: a failure on a runner is read from its log."""
    result = curl_request.run(args.curl, args.work, url, *options, method=method, body=body, cacert=cafile,
                              write_out="\n%{http_version}")
    text, _, version = result.stdout.decode().rpartition("\n")
    return result.returncode, version, text, result.stderr.decode(errors="replace").strip()


def test_http2_curl(args, image):
    # HTTP/2 by ALPN on TLS listeners (on by default, off with --no-http2),
    # and h2c with prior knowledge only with --h2c (decision 9 as amended).
    if not args.http2_client:
        result = subprocess.run([args.host, "--listen", "127.0.0.1:0", "--h2c", str(image)], capture_output=True,
                                text=True, timeout=60)
        check(result.returncode == 1 and "no HTTP/2" in result.stderr, f"--h2c without HTTP/2: {result.stderr}")
        return
    if not args.curl:
        print("skipped: no curl")
        return
    if args.curl_no_http2:
        print("SKIP: test_http2_curl: this curl has no HTTP/2, and every check here is curl's HTTP/2 or "
              "--http1.1 beside it (docs/ContinuousIntegration.md)", flush=True)
        return
    if args.tls:
        certificate, key = tls_material(args, "h2-tls")
        host = Host(args, image, "--tls-listen", "127.0.0.1:0", "--cert", str(certificate), "--key", str(key))
        try:
            url = f"https://127.0.0.1:{host.ports['https']}"
            code, version, body, err = curl_version(args, url + "/hello", "http2", cafile=certificate)
            check(code == 0 and version == "2" and body == "hello from https\n", f"h2 by ALPN: {code} {version} {body!r} stderr={err!r}")
            code, version, _, err = curl_version(args, url + "/hello", "http1.1", cafile=certificate)
            check(code == 0 and version == "1.1", f"http/1.1 by ALPN beside h2: {code} {version} stderr={err!r}")
            code, version, body, err = curl_version(args, url + "/echo", "http2", method="POST", body=b"h2 body",
                                               cafile=certificate)
            check(code == 0 and version == "2" and body == "h2 body", f"h2 POST: {code} {version} {body!r} stderr={err!r}")
            code, version, body, err = curl_version(args, url + "/stream?3", "http2", cafile=certificate)
            check(code == 0 and version == "2" and body == "a" * 3000, f"h2 streamed response: {code} {len(body)} stderr={err!r}")
            # The plain listener is not h2c without --h2c.
            code, _, _, err = curl_version(args, f"http://127.0.0.1:{host.port}/hello", "http2-prior-knowledge")
            check(code != 0, f"h2c refused without --h2c: {code} stderr={err!r}")
        finally:
            host.stop()
        host = Host(args, image, "--tls-listen", "127.0.0.1:0", "--cert", str(certificate), "--key", str(key),
                    "--no-http2")
        try:
            code, version, _, err = curl_version(args, f"https://127.0.0.1:{host.ports['https']}/hello", "http2",
                                            cafile=certificate)
            check(code == 0 and version == "1.1", f"--no-http2 negotiates 1.1: {code} {version} stderr={err!r}")
        finally:
            host.stop()
    host = Host(args, image, "--h2c")
    try:
        url = f"http://127.0.0.1:{host.port}/hello"
        code, version, body, err = curl_version(args, url, "http2-prior-knowledge")
        check(code == 0 and version == "2" and body == "hello from http\n", f"h2c: {code} {version} {body!r} stderr={err!r}")
        code, version, body, err = curl_version(args, url, "http1.1")
        check(code == 0 and version == "1.1" and body == "hello from http\n", f"1.1 beside h2c: {code} {version} stderr={err!r}")
        # No Upgrade: h2c (RFC 9113 deprecates it): served as HTTP/1.1.
        code, version, _, err = curl_version(args, url, "http2")
        check(code == 0 and version == "1.1", f"Upgrade: h2c is not taken: {code} {version} stderr={err!r}")
    finally:
        host.stop()


def test_http2_streams(args, image):
    # The HTTP/2 framing behaviors, with the scripted client over h2c.
    if not args.http2_client:
        return
    host = Host(args, image, "--h2c", "--admin-listen", "127.0.0.1:0", "--max-workers", "8")
    try:
        port = host.port
        # Interleaving: four 1 s requests on one connection run at once.
        result = h2(port, "interleave", "--path", "/nap", "--count", 4)
        streams = result["streams"]
        last = max(stream["closed_ms"] for stream in streams)
        check([stream["status"] for stream in streams] == [200] * 4 and all(s["body"] == "rested\n" for s in streams),
              f"interleaved streams: {result}")
        check(last < 2500, f"four 1 s streams on one connection took {last:.0f} ms")

        # Flow control is the backpressure: with a 16 KiB window and no
        # window update the response stops at the window, and another stream
        # on the connection is still answered; once the window opens the
        # whole body arrives.
        result = h2(port, "stall", "--path", "/big?300000", "--window", 16384, "--hold-ms", 1500)
        big = result["streams"][0]
        check(result["bytes_at_hold_end"] == 16384, f"stalled at the window: {result['bytes_at_hold_end']}")
        check(result.get("hello_during_stall") is True, f"another stream during the stall: {result}")
        check(big["status"] == 200 and big["bytes"] == 300000 and big["closed"], f"after the stall: {big}")

        # RST_STREAM cancels the stream's worker at once, and the
        # connection goes on.
        result = h2(port, "reset", "--path", "/sleep", "--after-ms", 500)
        first, hello = result["streams"]
        check(first["error"] == 8 and hello["status"] == 200, f"reset then hello: {result}")
        deadline = time.time() + 5
        while metric(host.ports["admin"], "neura_workers_running") != 0 and time.time() < deadline:
            time.sleep(0.05)
        check(metric(host.ports["admin"], "neura_workers_running") == 0, "the reset stream's worker is gone")
        check("the client cancelled the request; worker killed" in host.stderr(), "the cancel is logged")

        # S-5 applies to the decoded header list: 431.
        result = h2(port, "headers", "--path", "/hello", "--header-bytes", 20000)
        check(result["streams"][0]["status"] == 431, f"oversized header list: {result}")
        result = h2(port, "headers", "--path", "/hello", "--header-bytes", 8000)
        check(result["streams"][0]["status"] == 200, f"header list within S-5: {result}")
    finally:
        host.stop()

    # Request bodies of many windows: the host reopens a stream's window as
    # the worker reads, so uploads larger than 64 KiB never stall.
    host = Host(args, image, "--h2c", "--config", "streamed_body=yes", "--max-body-bytes", "4000000")
    try:
        result = h2(host.port, "fetch", "--method", "POST", "--path", "/upload", body=b"u" * 2_000_000)
        stream = result["streams"][0]
        check(stream["status"] == 200 and stream["body"].startswith("received 2000000 in "),
              f"2 MB streamed upload over h2: {stream['status']} {stream['body'][:80]!r}")
        result = h2(host.port, "fetch", "--method", "POST", "--path", "/early", body=b"e" * 300_000)
        stream = result["streams"][0]
        check(stream["status"] == 200 and stream["body"] == "early\n", f"answer before the body over h2: {stream}")
        result = h2(host.port, "fetch", "--method", "POST", "--path", "/upload", body=b"o" * 4_100_000)
        check(result["streams"][0]["status"] == 413, f"streamed upload past S-6 over h2: {result['streams'][0]}")
    finally:
        host.stop()
    host = Host(args, image, "--h2c")
    try:
        result = h2(host.port, "fetch", "--method", "POST", "--path", "/echo", body=b"y" * 500_000)
        stream = result["streams"][0]
        check(stream["status"] == 201 and stream["bytes"] == 500_000, f"500 KB echo over h2: {stream['status']}")
        result = h2(host.port, "fetch", "--method", "POST", "--path", "/echo", body=b"y" * 1_100_000)
        check(result["streams"][0]["status"] == 413, f"body past S-6 over h2: {result['streams'][0]['status']}")
    finally:
        host.stop()

    # A head that declares a length but leaves the stream open: the body is
    # whole only once the stream has ended, for a handler that is given the
    # whole body as for one that reads it, in a worker as in the host.
    for isolation in ("process", "in-process"):
        for streamed in ("no", "yes"):
            host = Host(args, image, "--h2c", f"--isolation={isolation}", "--request-timeout", "2",
                        "--config", f"streamed_body={streamed}")
            where = f"a declared length on an open stream, {isolation}, streamed_body={streamed}"

            def late(*options, length=0, path="/hello"):
                result = h2(host.port, "late-body", "--method", "POST", "--path", path, "--header",
                            f"content-length:{length}", "--after-ms", 120, *options)
                return result["streams"][0]

            try:
                stream = late("--body", "abc")
                check(stream["status"] == 0 and stream["error"] == 1, f"{where}, DATA after all: {stream}")
                stream = late("--body", "")
                check(stream["status"] == 200 and stream["error"] == 0 and stream["closed_ms"] >= 100,
                      f"{where}, a late empty end: {stream}")
                stream = late()
                check(stream["status"] == 504, f"{where}, no end: {stream}")
                # The declared three bytes arrive at once, the end 120 ms later.
                path, status, body = ("/echo", 201, "abc") if streamed == "no" else ("/upload", 200, "received 3 in ")
                early = {"length": 3, "path": path}
                stream = late("--early", 3, "--body", "abcdef", **early)
                check(stream["status"] == 0 and stream["error"] == 1, f"{where}, more than declared: {stream}")
                stream = late("--early", 3, "--body", "abc", **early)
                check(stream["status"] == status and stream["body"].startswith(body) and stream["closed_ms"] >= 100,
                      f"{where}, the end after the declared bytes: {stream}")
                stream = late("--early", 3, "--body", "abc", "--after-ms", 60000, **early)
                check(stream["status"] == 504, f"{where}, no end after the declared bytes: {stream}")
            finally:
                host.stop()

    # S-14: streams beyond --max-streams are refused (REFUSED_STREAM), even
    # from a client that ignores the server's setting.
    host = Host(args, image, "--h2c", "--max-streams", "2")
    try:
        result = h2(host.port, "streams", "--path", "/nap", "--count", 5)
        statuses = [stream["status"] for stream in result["streams"]]
        refused = [stream for stream in result["streams"] if stream["error"] == 7 and stream["status"] == 0]
        check(statuses.count(200) == 2 and len(refused) == 3, f"too many streams: {result}")
        status, _, _ = request(host.port, "GET", "/hello")
        check(status == 200, f"after refused streams: {status}")
    finally:
        host.stop()

    # Drain: SIGTERM sends GOAWAY; the streams in flight finish and no new
    # stream is taken.
    host = Host(args, image, "--h2c")
    try:
        result = h2(host.port, "drain", "--path", "/nap", "--count", 2, "--after-ms", 300,
                    "--pid", host.process.pid)
        statuses = [stream["status"] for stream in result["streams"][:2]]
        check(result["goaway"] and result["goaway_error"] == 0 and statuses == [200, 200],
              f"drain with streams in flight: {result}")
        late = result["streams"][2:] if len(result["streams"]) > 2 else []
        check(all(stream["status"] == 0 for stream in late), f"no stream after GOAWAY: {result}")
        check(host.process.wait(30) == 0, "the host exits 0 after the drain")
    finally:
        host.stop()


def test_http2_reload(args, image):
    # SIGHUP rereads the certificate; h2 is still offered by the new context.
    if not (args.http2_client and args.tls and args.openssl):
        return
    certificate, key = tls_material(args, "h2-reload", "first")
    host = Host(args, image, "--tls-listen", "127.0.0.1:0", "--cert", str(certificate), "--key", str(key))
    try:
        port = host.ports["https"]

        def handshake():
            # s_client prints what the server sends after the handshake: the
            # binary HTTP/2 SETTINGS frame, when it arrives before the input
            # ends, which is not UTF-8.
            result = subprocess.run([args.openssl, "s_client", "-connect", f"127.0.0.1:{port}", "-alpn", "h2,http/1.1"],
                                    input="", capture_output=True, text=True, errors="replace", timeout=30)
            # OpenSSL 3.0 writes "CN = first", later versions "CN=first".
            return result.stdout.replace("CN = ", "CN=")

        before = handshake()
        check("ALPN protocol: h2" in before and "CN=first" in before, "h2 with the first certificate")
        fresh, fresh_key = tls_material(args, "h2-reload-next", "second")
        shutil.copy(fresh, certificate)
        shutil.copy(fresh_key, key)
        reload(args, host)
        deadline = time.time() + 10
        after = ""
        while time.time() < deadline:
            after = handshake()
            if "CN=second" in after:
                break
            time.sleep(0.2)
        check("ALPN protocol: h2" in after and "CN=second" in after, "h2 with the reloaded certificate")
        if args.curl and args.curl_no_http2:
            print("SKIP: test_http2_reload: curl --http2 after the reload: this curl has no HTTP/2", flush=True)
        elif args.curl:
            code, version, body, err = curl_version(args, f"https://127.0.0.1:{port}/hello", "http2", cafile=fresh)
            check(code == 0 and version == "2" and body == "hello from https\n", f"h2 after SIGHUP: {code} {version} stderr={err!r}")
    finally:
        host.stop()


def main():
    global PROTOCOL, HTTP2_CLIENT, HOST_OPTIONS  # noqa: PLW0603 - set once from the command line
    parser = argparse.ArgumentParser()
    parser.add_argument("--neura", required=True)
    parser.add_argument("--host", required=True)
    parser.add_argument("--source", required=True)
    parser.add_argument("--work", required=True)
    parser.add_argument("--openssl")
    parser.add_argument("--curl")
    parser.add_argument("--curl-no-http2", action="store_true",
                        help="the curl has no HTTP/2 (a Windows runner): skip the checks that need it")
    parser.add_argument("--tls", action="store_true")
    parser.add_argument("--fault-preload", help="tests/server/host_fault_preload.cpp built as a shared object (Linux)")
    parser.add_argument("--only", help="the tests to run, separated by commas")
    parser.add_argument("--host-options", default="", help="options for every host, separated by spaces")
    parser.add_argument("--http2-client", help="tests/server/http2_test_client.cpp, in builds with HTTP/2")
    parser.add_argument("--protocol", choices=["http/1.1", "h2c"], default="http/1.1")
    args = parser.parse_args()
    PROTOCOL = args.protocol
    HTTP2_CLIENT = args.http2_client
    HOST_OPTIONS = args.host_options.split()
    only = args.only.split(",") if args.only else []
    if PROTOCOL == "h2c" and not HTTP2_CLIENT:
        print("--protocol h2c needs --http2-client")
        return 1
    os.makedirs(args.work, exist_ok=True)
    image = Path(args.work) / "test-server.nvr"
    build = subprocess.run([args.neura, "build", str(Path(args.source) / "tests/server/fixtures/test-server.nra"),
                            "-o", str(image)], capture_output=True, text=True)
    if build.returncode != 0:
        print(build.stdout + build.stderr)
        return 1
    tests = [test_basic, test_worker_reset, test_limits, test_step_limit, test_streaming, test_streamed_request_body,
             test_stream_before_body, test_http_body_adapters, test_deadline_from_head, test_keep_alive_latency, test_admin, test_dead_ready_worker, test_refused_assignment, test_cut_assignment, test_stopped_worker, test_zygote_restart,
             test_process_bound, test_drain_waiting, test_drain_completes_responses, test_startup_check,
             test_services, test_changed_prefix, test_unknown_service, test_host_memory_failure,
             test_failed_start_while_spawner_goes_to_sleep, test_stopped_startup_worker,
             test_in_process_resolver, test_in_process_deadline, test_in_process_static_arrays,
             test_in_process_connections_end, test_in_process_slots, test_in_process_storage, test_in_process_trap_then_close,
             test_in_process_late_answer,
             test_in_process_admission, test_in_process_executors,
             test_in_process_waits_in_native_code, test_parallel_isolation, test_record_replay,
             test_in_process_config, test_host_settings_hidden, test_without_host, test_tls,
             test_http2_curl, test_http2_streams, test_http2_reload, test_one_reload, test_windows_commands, test_worker_environment,
             test_slow_bodies, test_out_of_descriptors, test_hostile_worker, test_worker_answers,
             test_confinement, test_worker_arena]
    # These read /proc or need the worker zygote, which exists on Linux only
    # (docs/runtime/ServerHost.md, "Worker start").
    # test_refused_assignment's hook refuses with shutdown(SHUT_RD), which
    # makes the host's send of the Assign fail on Linux only: on macOS the
    # send succeeds and the request waits for its deadline (504). The retry
    # it checks is the host's own code, the same on every system.
    linux_only = {"test_in_process_resolver", "test_in_process_executors", "test_in_process_admission",
                  "test_in_process_waits_in_native_code",
                  "test_dead_ready_worker", "test_zygote_restart", "test_process_bound", "test_refused_assignment",
                  "test_stopped_worker",
                  "test_slow_bodies", "test_out_of_descriptors", "test_confinement",
                  "test_worker_arena"}
    # Windows finds the workers in a process snapshot instead of /proc.
    windows_too = {"test_dead_ready_worker", "test_process_bound"}
    unknown = set(only) - {test.__name__ for test in tests}
    if unknown:
        print("no such test:", ", ".join(sorted(unknown)))
        return 1
    for test in tests:
        if only and test.__name__ not in only:
            continue
        if test.__name__ in linux_only and not LINUX and not (WINDOWS and test.__name__ in windows_too):
            print("--", test.__name__, "skipped: needs Linux (/proc, the worker zygote)", flush=True)
            continue
        if test.__name__ == "test_windows_commands" and not WINDOWS:
            continue  # Its commands exist on Windows only; SIGHUP and descriptor 3 stand for them elsewhere.
        if PROTOCOL == "h2c" and test.__name__.startswith("test_http2"):
            continue  # They choose their protocols themselves.
        print("--", test.__name__, flush=True)
        try:
            test(args, image)
        except Exception as error:  # noqa: BLE001 - reported as a failure
            check(False, f"{test.__name__}: {error!r}")
    if FAILURES:
        print(f"{len(FAILURES)} failure(s)")
        return 1
    print("all server host checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
