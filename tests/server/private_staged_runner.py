"""Exercise the real build-tree staged application runner, not a worker fixture."""

from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
import hashlib
import http.client
import os
from pathlib import Path
import selectors
import signal
import socket
import subprocess
from threading import Event
import time


def proc_count(pid, field):
    entries = Path(f"/proc/{pid}/status").read_text().splitlines()
    return int(next(line for line in entries if line.startswith(field + ":")).split()[1])


ROLE = "scoped-duplex-reviewed-leased-v3"
INITIALIZATION = "retained-root"


def approval(image):
    return hashlib.sha256(image.read_bytes()).hexdigest()


def retained_manifest(image):
    return f"v1/{ROLE}/{INITIALIZATION}/{approval(image)}"


def args(binary, image, pin, port=0, host="127.0.0.1", drain_at=None, canary=None):
    command = [binary, "--trusted-staged-v3", pin, f"{host}:{port}", image]
    if drain_at is not None:
        command.extend(("--drain-at-steps", str(drain_at)))
    if canary is not None:
        command.extend(("--canary-seconds", str(canary)))
    return command


def refuses(binary, image, pin, reason, host="127.0.0.1", drain_at=None, canary=None):
    # Keep our exact port occupied: a bind attempt would fail with a listener
    # diagnostic rather than the earlier image, role, or interface rejection.
    with socket.socket() as port:
        port.bind(("127.0.0.1", 0))
        port.listen(1)
        command = args(binary, image, pin, port.getsockname()[1], host, drain_at, canary)
        result = subprocess.run(command, capture_output=True, timeout=4, text=True)
    if result.returncode == 77:
        raise SystemExit(77)
    assert result.returncode == 1 and not result.stdout and reason in result.stderr, result


class Runner:
    def __init__(self, binary, image, drain_at=None, canary=None, manifest=None):
        self.process = subprocess.Popen(
            args(binary, image, manifest or approval(image), drain_at=drain_at, canary=canary),
            stdout=subprocess.PIPE, stderr=subprocess.PIPE)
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
            assert proc_count(self.worker, "PPid") == self.process.pid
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

    def status_when(self, predicate):
        for _ in range(6):
            self.process.send_signal(signal.SIGUSR1)
            report = self.event("status")
            if predicate(report):
                return report
            time.sleep(0.012)
        raise AssertionError(f"runner resource state did not converge: {report}")

    def staged(self, count):
        report = self.status_when(lambda r: all(int(r[k]) == count for k in
                                                ("uploading", "staged_bytes", "retained", "owners")))
        assert int(report["sockets"]) >= count, report
        return report

    def stopped(self, expected, code):
        final = self.event("exit")
        assert final["phase"] == expected, final
        assert all(final[field] == "0" for field in
                   ("sockets", "owners", "retained", "uploading", "awaiting", "active", "writers", "staged_bytes",
                    "transports", "requests", "retiring_transports")), final
        assert self.process.wait(timeout=3) == code
        assert not Path(f"/proc/{self.worker}").exists(), f"exact worker {self.worker} was not reaped"
        return final

    def unavailable(self):
        with socket.socket() as probe:
            probe.settimeout(0.3)
            assert probe.connect_ex(("127.0.0.1", self.port)) != 0, "stopping runner remained listening"


def send_request(fd, port, target, size, part=b"", host=None):
    authority = host if host is not None else f"127.0.0.1:{port}"
    fd.sendall(f"POST {target} HTTP/1.1\r\nHost: {authority}\r\nContent-Length: {size}\r\n\r\n".encode() + part)


def request(port, target, size, part=b"", host=None):
    fd = socket.create_connection(("127.0.0.1", port), timeout=2)
    try:
        send_request(fd, port, target, size, part, host)
    except BaseException:
        fd.close()
        raise
    return fd


def answer(fd):
    reply = http.client.HTTPResponse(fd)
    reply.begin()
    return reply.status, reply.read()


def fd_plateau(baseline, observed, sockets, eventfds):
    delta = {"fds": sockets + eventfds, "fd_sockets": sockets, "fd_eventfds": eventfds,
             "fd_epoll": 0, "fd_other": 0}
    assert baseline["fd_unresolved"] == observed["fd_unresolved"] == "0", (baseline, observed)
    assert all(int(observed[name]) == int(baseline[name]) + increase for name, increase in delta.items()), (
        baseline, observed)
    for report in (baseline, observed):
        assert int(report["fds"]) == sum(int(report[name]) for name in
                                         ("fd_sockets", "fd_eventfds", "fd_epoll", "fd_other")), report


def overload_and_shutdown(binary, image):
    with Runner(binary, image) as owner, ExitStack() as peers:
        baseline = int(owner.ready["fds"])
        threads = proc_count(owner.process.pid, "Threads")
        assert baseline > 0 and threads >= 2
        # Reach a socket-only plateau before starting any App work.
        # Both later uploads use those same sockets, without accept/close churn.
        transports = [peers.enter_context(socket.create_connection(("127.0.0.1", owner.port), timeout=1))
                      for _ in range(8)]
        idle = owner.status_when(lambda r: r["sockets"] == r["transports"] == "8")
        assert idle["owners"] == idle["requests"] == idle["retained"] == idle["confirmed"] == "0", idle
        assert idle["accepted"] == idle["peak_sockets"] == "8", idle
        fd_plateau(owner.ready, idle, sockets=8, eventfds=0)

        holding, progressing, denied = transports[:3]
        send_request(holding, owner.port, "/?held-overload", 8, b"a")
        send_request(progressing, owner.port, "/?peer-overload", 2, b"b")
        saturated = owner.staged(2)
        assert saturated["sockets"] == saturated["transports"] == saturated["accepted"] == "8", saturated
        assert saturated["confirmed"] == saturated["writers"] == saturated["retiring_transports"] == "0", saturated
        fd_plateau(owner.ready, saturated, sockets=8, eventfds=2)
        assert proc_count(owner.process.pid, "Threads") == threads + 8
        # A request on a third already-accepted transport gets 503 while
        # both App lanes are owned. The same socket stays in its lifecycle.
        send_request(denied, owner.port, "/?lane-overload", 1, b"z")
        assert answer(denied) == (503, b"")
        still_owned = owner.staged(2)
        assert still_owned["sockets"] == still_owned["transports"] == still_owned["accepted"] == "8", still_owned
        assert still_owned["confirmed"] == "0", still_owned
        fd_plateau(owner.ready, still_owned, sockets=8, eventfds=2)
        # The newly connected TCP peers get closed rather than queued for an
        # owner. No application response implies no new HTTP parsing/VM route.
        incoming = Event()

        def excess_burst():
            for _ in range(4):
                with socket.create_connection(("127.0.0.1", owner.port), timeout=0.5) as excess:
                    incoming.set()
                    try:
                        excess.sendall(b"POST /?transport-overload HTTP/1.1\r\n")
                        assert excess.recv(1) == b"", "transport overload started an HTTP responder"
                    except (BrokenPipeError, ConnectionResetError):
                        pass

        with ThreadPoolExecutor(max_workers=1) as load:
            shedding = load.submit(excess_burst)
            assert incoming.wait(0.5)
            progressing.sendall(b"d")
            assert answer(progressing) == (200, b"/?peer-overload:11:2:198|done")
            shedding.result(timeout=2)
        assert proc_count(owner.process.pid, "Threads") == threads + 8
        recovered = owner.status_when(lambda r: r["refused"] == "4" and r["confirmed"] == "1")
        assert recovered["accepted"] == recovered["transports"] == recovered["peak_sockets"] == "8", recovered
        assert recovered["uploading"] == recovered["staged_bytes"] == "1", recovered
        assert int(recovered["fds"]) <= int(saturated["fds"]), recovered

        owner.process.terminate()
        stop = owner.event("stopping")
        assert stop["phase"] == "draining" and 0 < int(stop["drain_ms"]) <= 1300, stop
        assert stop["uploading"] == "1" and int(stop["sockets"]) >= 4, stop
        owner.unavailable()
        holding.sendall(b"xxxxxxx")
        assert answer(holding) == (200, b"/?held-overload:12:8:217|done")
        drained = owner.stopped("graceful", 0)
        assert drained["confirmed"] == "2" and drained["refused"] == "4", drained
        assert 0 < int(drained["fds"]) <= baseline, drained
        for idle in transports[2:]:
            # Rejected and unstarted HTTP sockets are closed during process-owner drain.
            try:
                assert idle.recv(1) == b""
            except ConnectionResetError:
                pass

    with Runner(binary, image) as owner, ExitStack() as peers:
        for _ in range(3):
            peers.enter_context(socket.create_connection(("127.0.0.1", owner.port), timeout=1))
        holding = peers.enter_context(request(owner.port, "/?hard-shutdown", 8, b"a"))
        live = owner.staged(1)
        assert int(live["sockets"]) == 4 and live["confirmed"] == "0", live
        owner.process.terminate()
        stop = owner.event("stopping")
        assert stop["phase"] == "draining" and 0 < int(stop["drain_ms"]) <= 1300, stop
        assert stop["retained"] == stop["uploading"] == "1", stop
        owner.unavailable()
        # Give the still-owned parser one more byte before the 1.2 s idle
        # limit. Its 1.7 s absolute request deadline remains unchanged; the
        # shorter hard process-drain limit must retire the physical worker.
        time.sleep(0.55)
        holding.sendall(b"b")
        assert answer(holding) == (502, b"")
        hard = owner.stopped("forced", 1)
        assert hard["confirmed"] == "0" and hard["generation"] == "1", hard
        assert hard["lost"] == hard["pre_vm_retired"] == "1", hard
        assert hard["accepted"] == "4" and hard["refused"] == "0", hard
        assert 0 < int(hard["fds"]) <= int(owner.ready["fds"]), hard


def persistent_transport_drain(binary, image):
    with Runner(binary, image) as owner, ExitStack() as peers:
        reused = peers.enter_context(request(owner.port, "/?same-socket-first", 1, b"a"))
        assert answer(reused) == (200, b"/?same-socket-first:11:1:97|done")
        first = owner.status_when(lambda r: r["retained"] == "0" and r["requests"] == "0")
        assert first["transports"] == first["accepted"] == first["confirmed"] == "1", first
        send_request(reused, owner.port, "/?same-socket-next", 1, b"b")
        assert answer(reused) == (200, b"/?same-socket-next:12:1:98|done")
        second = owner.status_when(lambda r: r["retained"] == "0" and r["requests"] == "0")
        assert second["transports"] == second["accepted"] == "1" and second["confirmed"] == "2", second

        idle = peers.enter_context(socket.create_connection(("127.0.0.1", owner.port), timeout=1))
        owned = peers.enter_context(request(owner.port, "/?already-owned", 2, b"c"))
        before = owner.staged(1)
        assert before["transports"] == before["accepted"] == "3" and before["requests"] == "1", before
        owner.process.terminate()
        stop = owner.event("stopping")
        assert stop["phase"] == "draining" and stop["requests"] == "1" and stop["transports"] == "3", stop
        assert stop["drain_request_refusals"] == "0", stop
        owner.unavailable()
        send_request(reused, owner.port, "/?reused-after-drain", 1, b"q")
        assert answer(reused) == (503, b"")
        send_request(idle, owner.port, "/?first-after-drain", 1, b"r")
        assert answer(idle) == (503, b"")
        owned.sendall(b"d")
        assert answer(owned) == (200, b"/?already-owned:13:2:199|done")
        final = owner.stopped("graceful", 0)
        assert final["drain_request_refusals"] == "2" and final["confirmed"] == final["accepted"] == "3", final


def planned_headroom_drain(binary, image):
    # Calibrate from the unchanged SDK App and two exact successful calls.
    # Reuse their inputs in the actual threshold test, not a fixture guess
    # about instruction, build, or compiler version costs.
    first_target, next_target = "/?budget-first", "/?budget-next"
    outcomes = ((200, b"/?budget-first:11:1:97|done"), (200, b"/?budget-next:12:1:98|done"))
    measured = []
    with Runner(binary, image, drain_at=100_000) as calibration:
        startup = int(calibration.ready["vm_steps"])
        assert 0 < startup < 100_000 and calibration.ready["vm_step_limit"] == "2000000", calibration.ready
        for index, (target, body) in enumerate(((first_target, b"a"), (next_target, b"b"))):
            with request(calibration.port, target, 1, body) as client:
                assert answer(client) == outcomes[index]
            # The second query occurs after several actual lease renewals.
            time.sleep(2.65 if index == 1 else 0.12)
            view = calibration.status_when(lambda r: r["requests"] == r["retained"] == "0" and
                                           int(r["vm_steps"]) > (measured[-1] if measured else startup))
            assert view["pid"] == str(calibration.worker) and view["generation"] == "1", view
            measured.append(int(view["vm_steps"]))
        calibration.process.terminate()
        assert calibration.stopped("graceful", 0)["reason"] == "operator_stop"

    threshold = measured[0] + max(1, (measured[1] - measured[0]) // 2)
    assert startup < measured[0] < threshold <= measured[1]
    with Runner(binary, image, drain_at=threshold) as owner, ExitStack() as peers:
        assert int(owner.ready["vm_steps"]) == startup and owner.ready["vm_step_limit"] == "2000000", owner.ready
        reused = peers.enter_context(request(owner.port, first_target, 1, b"a"))
        assert answer(reused) == outcomes[0]
        first = owner.status_when(lambda r: r["retained"] == r["requests"] == "0" and
                                  int(r["vm_steps"]) >= measured[0])
        assert first["pid"] == str(owner.worker) and measured[0] <= int(first["vm_steps"]) < threshold, first
        held = peers.enter_context(request(owner.port, "/?headroom-owned", 2, b"c"))
        old = owner.staged(1)
        assert old["confirmed"] == "1" and old["pid"] == str(owner.worker), old
        send_request(reused, owner.port, next_target, 1, b"b")
        assert answer(reused) == outcomes[1]
        stop = owner.event("stopping")
        assert stop["reason"] == "step_headroom" and stop["phase"] == "draining", stop
        assert stop["pid"] == str(owner.worker) and stop["generation"] == "1", stop
        assert int(stop["vm_steps"]) >= threshold and stop["vm_step_limit"] == "2000000", stop
        assert stop["uploading"] == stop["staged_bytes"] == "1", stop
        owner.unavailable()
        send_request(reused, owner.port, "/?headroom-refused", 1, b"z")
        assert answer(reused) == (503, b"")
        held.sendall(b"d")
        assert answer(held) == (200, b"/?headroom-owned:13:2:199|done")
        terminal = owner.stopped("graceful", 0)
        assert terminal["reason"] == "step_headroom" and terminal["confirmed"] == "3", terminal
        assert terminal["lost"] == "0" and terminal["drain_request_refusals"] == "1", terminal
    print(f"private runner headroom: baseline {startup}, calibrated {measured}, threshold {threshold}; graceful/no retry")


def verify_canary(binary, image, prior, alien):
    # Time is real steady time, not a fake lease clock. The paced eight
    # attempts are derived from the full grant (not measured fixture cost).
    duration = 36
    for bad in (34, 61, "36ms", 2**64):
        refuses(binary, image, approval(image), "35 to 60 seconds", canary=bad)
    refuses(binary, image, "00" * 32, "digest", canary=duration)
    refuses(binary, prior, approval(prior), "authenticate", canary=duration)
    refuses(binary, alien, approval(alien), "authenticate", canary=duration)
    with Runner(binary, image, canary=duration) as owner:
        began = time.monotonic()
        first = owner.ready
        fixed = int(first["vm_step_limit"])
        startup = int(first["vm_steps"])
        window = int(first["vm_window"])
        attempts = (window - startup - int(first["vm_service_reserve"])) // 4096
        assert fixed == 2_000_000 and window - startup == 33_792 and attempts == 8, first
        assert int(first["canary_seconds"]) == duration and int(first["canary_attempt_limit"]) == attempts, first
        assert first["vm_reserved"] == first["vm_escrow_active"] == first["canary_attempts"] == "0", first

        # Reserve the final opportunity for a genuine body staged across
        # planned drain. The penultimate one must start after the legacy cut.
        interval = (duration - 4) / (attempts - 2)
        for i in range(attempts - 1):
            time.sleep(max(0, began + i * interval - time.monotonic()))
            dispatched = time.monotonic() - began
            target = f"/?canary-{i}"
            with request(owner.port, target, 1, b"c") as peer:
                assert answer(peer) == (200, f"{target}:{11+i}:1:99|done".encode())
            print(f"private canary request={i+1} dispatched_after_s={dispatched:.3f} expected_heap_counter={11+i}",
                  flush=True)
        assert dispatched > 30, dispatched
        quiet = owner.status_when(lambda r: all(r[k] == "0" for k in
                                   ("sockets", "transports", "requests", "owners", "retained",
                                    "staged_bytes", "writers", "vm_reserved", "vm_escrow_active")))
        fd_plateau(first, quiet, 0, 0)
        assert quiet["pid"] == first["pid"] and quiet["generation"] == first["generation"], quiet
        assert startup < int(quiet["vm_steps"]) < window and int(quiet["vm_window"]) == window, quiet
        assert quiet["vm_step_limit"] == first["vm_step_limit"] and quiet["confirmed"] == str(attempts - 1), quiet

        time.sleep(max(0, began + duration - 0.7 - time.monotonic()))
        with request(owner.port, "/?canary-held", 2, b"a") as held:
            active = owner.staged(1)
            assert active["canary_attempts"] == str(attempts) and active["confirmed"] == str(attempts - 1), active
            fd_plateau(first, active, 1, 1)
            with request(owner.port, "/?canary-over-budget", 1, b"z") as excess:
                assert answer(excess) == (503, b"")
            stop = owner.event("stopping")
            assert time.monotonic() - began >= duration - 0.2, stop
            assert stop["reason"] == "canary_lifetime" and stop["phase"] == "draining", stop
            assert stop["pid"] == first["pid"] and stop["canary_refusals"] == "1", stop
            assert stop["owners"] == stop["uploading"] == "1" and stop["confirmed"] == str(attempts - 1), stop
            owner.unavailable()
            held.sendall(b"b")
            assert answer(held) == (200, b"/?canary-held:18:2:195|done")
        final = owner.stopped("graceful", 0)
        assert final["canary_attempts"] == final["confirmed"] == str(attempts), final
        assert final["lost"] == final["pre_vm_retired"] == "0" and final["canary_refusals"] == "1", final
    print("36-second private SDK canary: same pinned heap/PID, real HTTP, fixed VM grant, bounded descriptors, exact drain/reap")


def verify_retained_usage(binary, image, prior, alien):
    manifest = retained_manifest(image)
    for wrong in (manifest.replace("v1/", "v2/", 1),
                  manifest.replace(ROLE, "isolated-credited-app-ingress-v1"),
                  manifest.replace(ROLE, "scoped-lookup-reviewed-prepared-v4"),
                  manifest.replace(INITIALIZATION, "cold-request-vm")):
        refuses(binary, image, wrong, "unsupported trusted retained App manifest")
    refuses(binary, image, manifest[:-64] + "00" * 32, "digest")
    refuses(binary, prior, retained_manifest(prior), "authenticate")
    refuses(binary, alien, retained_manifest(alien), "authenticate")

    with Runner(binary, image, manifest=manifest) as owner:
        original = owner.ready
        assert original["profile"] == ROLE and original["init"] == INITIALIZATION
        assert proc_count(owner.worker, "NoNewPrivs") == 1 and proc_count(owner.worker, "Seccomp") == 2
        with request(owner.port, "/upload", 5, b"a") as held:
            first = owner.staged(1)
            assert first["confirmed"] == "0" and first["pid"] == original["pid"], first
            with request(owner.port, "/upload", 3, b"bee") as peer:
                assert answer(peer) == (200, b"accepted=3;total=103|done")
                held_and_idle_peer = owner.staged(1)
                assert held_and_idle_peer["confirmed"] == "1" and held_and_idle_peer["transports"] == "2", held_and_idle_peer
                send_request(peer, owner.port, "/upload", 4, b"once")
                assert answer(peer) == (200, b"accepted=4;total=107|done")
                ready_to_drain = owner.staged(1)
                assert ready_to_drain["accepted"] == ready_to_drain["transports"] == ready_to_drain["confirmed"] == "2", ready_to_drain
                assert ready_to_drain["pid"] == original["pid"] and ready_to_drain["generation"] == "1", ready_to_drain
                owner.process.terminate()
                stop = owner.event("stopping")
                assert stop["phase"] == "draining" and stop["uploading"] == stop["owners"] == "1", stop
                owner.unavailable()
                send_request(peer, owner.port, "/upload", 1, b"z")
                assert answer(peer) == (503, b"")
                held.sendall(b"bcde")
                assert answer(held) == (200, b"accepted=5;total=112|done")
        final = owner.stopped("graceful", 0)
        assert final["generation"] == "1" and final["pid"] == original["pid"] and final["confirmed"] == "3" and (
            final["pre_vm_retired"] == final["lost"] == "0"), final
    print("approved retained-root SDK usage: one initialized total, three exact request scopes, bounded drain and reap")


def verify(binary, image, prior, alien):
    refuses(binary, image, "00" * 32, "digest")
    refuses(binary, prior, approval(prior), "authenticate")
    refuses(binary, alien, approval(alien), "authenticate")
    refuses(binary, image, approval(image), "numeric IPv4 loopback", host="0.0.0.0")
    refuses(binary, image, approval(image), "positive threshold", drain_at=0)
    refuses(binary, image, approval(image), "hard-limit reserve", drain_at=2_000_000)
    refuses(binary, image, approval(image), "no authenticated startup headroom", drain_at=1)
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
    overload_and_shutdown(binary, image)
    persistent_transport_drain(binary, image)
    planned_headroom_drain(binary, image)
    print("private build-tree runner: refused prebind, early overload shed, graceful and hard drain, fatal reap, fresh start")
