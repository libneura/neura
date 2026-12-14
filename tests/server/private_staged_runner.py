"""Exercise the real build-tree staged application runner, not a worker fixture."""

import hashlib
import http.client
import os
from pathlib import Path
import selectors
import signal
import socket
import subprocess
import time


def approval(image):
    return hashlib.sha256(image.read_bytes()).hexdigest()


def args(binary, image, pin, port=0, host="127.0.0.1"):
    return [binary, "--trusted-staged-v3", pin, f"{host}:{port}", image]


def refuses(binary, image, pin, reason, host="127.0.0.1"):
    # Keep our exact port occupied: a bind attempt would fail with a listener
    # diagnostic rather than the earlier image, role, or interface rejection.
    with socket.socket() as port:
        port.bind(("127.0.0.1", 0))
        port.listen(1)
        command = args(binary, image, pin, port.getsockname()[1], host)
        result = subprocess.run(command, capture_output=True, timeout=4, text=True)
    if result.returncode == 77:
        raise SystemExit(77)
    assert result.returncode == 1 and not result.stdout and reason in result.stderr, result


class Runner:
    def __init__(self, binary, image):
        self.process = subprocess.Popen(args(binary, image, approval(image)), stdout=subprocess.PIPE,
                                        stderr=subprocess.PIPE)
        self.lines = bytearray()
        self.ready = None

    def __enter__(self):
        try:
            self.ready = self.event("bound")
            assert self.ready["phase"] == "ready"
            assert int(self.ready["generation"]) == 1 and int(self.ready["port"]) > 0
            assert self.ready["confirmed"] == self.ready["retained"] == self.ready["owners"] == "0"
            self.worker = int(self.ready["pid"])
            assert self.worker > 0
            ppid = next(line for line in Path(f"/proc/{self.worker}/status").read_text().splitlines()
                        if line.startswith("PPid:"))
            assert int(ppid.split()[1]) == self.process.pid
        except BaseException:
            self.__exit__(None, None, None)
            raise
        return self

    def __exit__(self, *_):
        if self.process.poll() is None:
            self.process.terminate()
            try:
                self.process.wait(timeout=4)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait(timeout=3)
        self.process.stdout.close()
        self.process.stderr.close()

    @property
    def port(self):
        return int(self.ready["port"])

    def event(self, kind):
        assert self.process.stdout is not None
        until = time.monotonic() + 3
        with selectors.DefaultSelector() as selector:
            selector.register(self.process.stdout, selectors.EVENT_READ)
            while time.monotonic() < until:
                while b"\n" in self.lines:
                    line, _, left = self.lines.partition(b"\n")
                    self.lines = bytearray(left)
                    print(line.decode(), flush=True)
                    fields = dict(item.split("=", 1) for item in line.decode().split()[1:])
                    if fields["event"] == kind:
                        return fields
                if not selector.select(max(0, until - time.monotonic())):
                    break
                more = os.read(self.process.stdout.fileno(), 4096)
                if not more:
                    if self.process.wait(timeout=3) == 77:
                        raise SystemExit(77)
                    assert self.process.stderr is not None
                    raise AssertionError(f"{kind} missing: {self.process.stderr.read().decode()}")
                self.lines.extend(more)
        raise AssertionError(f"{kind} missing before bounded deadline")

    def staged(self, count):
        for _ in range(6):
            self.process.send_signal(signal.SIGUSR1)
            report = self.event("status")
            if all(int(report[field]) == count for field in ("uploading", "staged_bytes", "retained", "owners")):
                assert int(report["sockets"]) >= count, report
                return report
            time.sleep(0.012)
        raise AssertionError("runner failed to stage owned data from actual sockets")

    def stopped(self, expected, code):
        final = self.event("exit")
        assert final["phase"] == expected, final
        assert all(final[field] == "0" for field in
                   ("sockets", "owners", "retained", "uploading", "awaiting", "active", "writers", "staged_bytes")), final
        assert self.process.wait(timeout=3) == code
        assert not Path(f"/proc/{self.worker}").exists(), f"exact worker {self.worker} was not reaped"
        return final

    def unavailable(self):
        with socket.socket() as probe:
            probe.settimeout(0.3)
            assert probe.connect_ex(("127.0.0.1", self.port)) != 0, "stopping runner remained listening"


def request(port, target, size, part=b"", host=None):
    fd = socket.create_connection(("127.0.0.1", port), timeout=2)
    authority = host if host is not None else f"127.0.0.1:{port}"
    fd.sendall(f"POST {target} HTTP/1.1\r\nHost: {authority}\r\nContent-Length: {size}\r\n\r\n".encode() + part)
    return fd


def answer(fd):
    reply = http.client.HTTPResponse(fd)
    reply.begin()
    return reply.status, reply.read()


def verify(binary, image, prior, alien):
    refuses(binary, image, "00" * 32, "digest")
    refuses(binary, prior, approval(prior), "authenticate")
    refuses(binary, alien, approval(alien), "authenticate")
    refuses(binary, image, approval(image), "numeric IPv4 loopback", host="0.0.0.0")
    # Even a correct digest cannot turn direct CLI invocation into a worker.
    direct = subprocess.run([binary, "--nwm2-prepared-worker", approval(image), "8", str(os.getpid()),
                             "scoped-duplex-reviewed-leased-v3"], capture_output=True, timeout=3)
    assert direct.returncode == 1 and not direct.stdout and b"invalid prepared worker supervisor" in direct.stderr, direct

    with Runner(binary, image) as owner:
        with request(owner.port, "/?wrong-host", 1, b"z", host="example.invalid") as invalid:
            assert answer(invalid) == (421, b"")
        with request(owner.port, "/?incomplete", 2, b"a") as incomplete:
            owner.staged(1)
            with request(owner.port, "/?peer", 3, b"a\x00b") as peer:
                assert answer(peer) == (200, b"/?peer:11:3:195|done")
            # Physical Return/Done may still be retiring after the response
            # reached TCP; wait for that exact second lane rather than retry.
            assert owner.staged(1)["confirmed"] == "1"
            with request(owner.port, "/?another", 2, b"b") as another:
                live = owner.staged(2)
                assert live["confirmed"] == "1" and live["active"] == "0", live
                owner.process.terminate()
                stop = owner.event("stopping")
                assert stop["phase"] == "draining" and int(stop["drain_ms"]) in range(1, 1301), stop
                assert stop["owners"] == stop["uploading"] == "2", stop
                owner.unavailable()
                incomplete.sendall(b"c")
                another.sendall(b"d")
                results = (answer(incomplete), answer(another))
                assert results in (((200, b"/?incomplete:12:2:196|done"), (200, b"/?another:13:2:198|done")),
                                   ((200, b"/?incomplete:13:2:196|done"), (200, b"/?another:12:2:198|done"))), results
        assert owner.stopped("graceful", 0)["confirmed"] == "3"

    with Runner(binary, image) as owner:
        first_pid = owner.worker
        with request(owner.port, "/?before-fault", 1, b"c") as peer:
            assert answer(peer) == (200, b"/?before-fault:11:1:99|done")
        with request(owner.port, "/?loss", 8, b"x") as old:
            owner.staged(1)
            os.kill(owner.worker, signal.SIGKILL)
            assert answer(old) == (502, b"")
        report = owner.stopped("lost", 1)
        assert report["pid"] == str(first_pid) and report["generation"] == "1"
        assert report["lost"] == report["pre_vm_retired"] == report["confirmed"] == "1", report
        owner.unavailable()

    with Runner(binary, image) as externally_started:
        assert externally_started.worker != first_pid
        # Beyond the initial 2.5 s process lease, not merely a quick ready/read
        # probe. Only the real runner can have extended this exact child.
        time.sleep(2.65)
        externally_started.process.send_signal(signal.SIGUSR1)
        heartbeat = externally_started.event("status")
        assert heartbeat["phase"] == "ready" and heartbeat["pid"] == str(externally_started.worker), heartbeat
        assert heartbeat["generation"] == "1" and heartbeat["confirmed"] == "0", heartbeat
        with request(externally_started.port, "/?fresh", 1, b"d") as peer:
            assert answer(peer) == (200, b"/?fresh:11:1:100|done")
        externally_started.process.terminate()
        assert externally_started.stopped("graceful", 0)["confirmed"] == "1"
    print("private build-tree runner: refused prebind, real SDK TCP and orderly drain, exact fatal reap, fresh external start")
