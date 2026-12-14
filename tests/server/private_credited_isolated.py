import argparse
import hashlib
import http.client
import os
import queue
import select
import signal
import socket
import struct
import subprocess
import sys
import threading
import time
from pathlib import Path


def fields(line):
    prefix, *pairs = line.strip().split()
    assert prefix == "credited-isolated", line
    return dict(pair.split("=", 1) for pair in pairs)


def number(snapshot, key):
    return int(snapshot[key])


ROLE = "isolated-credited-app-ingress-v1"
INITIALIZATION = "cold-request-vm"


def approval(pin):
    return f"v1/{ROLE}/{INITIALIZATION}/{pin}"


def use_runner(runner, pin, image, case="normal", denied=None):
    program = [runner, "--trusted-credited-isolated", approval(pin) if case == "receipt" else pin, image]
    refused = subprocess.run([program[0], program[1], "00" * 32, image],
                             capture_output=True, text=True, timeout=5)
    if refused.returncode == 77:
        raise SystemExit(77)
    assert refused.returncode and "event=ready" not in refused.stdout, refused
    if case == "receipt":
        assert denied is not None
        declined = [
            (program[2].replace("v1/", "v2/", 1), image, "unsupported trusted credited App manifest"),
            (program[2].replace(ROLE, "scoped-lookup-reviewed-prepared-v4"), image,
             "unsupported trusted credited App manifest"),
            (program[2].replace(INITIALIZATION, "initialized-snapshot"), image,
             "unsupported trusted credited App manifest"),
            (approval("00" * 32), image, ""),
            (approval(hashlib.sha256(denied.read_bytes()).hexdigest()), denied, ""),
        ]
        for record, artifact, diagnostic in declined:
            negative = subprocess.run([runner, program[1], record, artifact],
                                      capture_output=True, text=True, timeout=5)
            assert negative.returncode == 1 and not negative.stdout and "event=ready" not in negative.stdout and (
                not diagnostic or diagnostic in negative.stderr), negative
        wrong_child = subprocess.run([runner, "--nwm2-prepared-worker", pin, "1", str(os.getpid()),
                                      "scoped-lookup-reviewed-prepared-v4"],
                                     capture_output=True, text=True, timeout=5)
        assert wrong_child.returncode == 1 and not wrong_child.stdout and (
            "wrong private credited runner child role" in wrong_child.stderr), wrong_child
    proc = subprocess.Popen(program, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    lines = queue.Queue()
    transcript = []
    client_a = client_b = client_c = rejected = None
    pidfd = None

    def capture():
        for text in proc.stdout:
            transcript.append(text.rstrip())
            lines.put(text)
        lines.put(None)

    worker = threading.Thread(target=capture, daemon=True)
    worker.start()

    def event(expected, seconds=2):
        stop = time.monotonic() + seconds
        while time.monotonic() < stop:
            item = lines.get(timeout=max(.01, stop - time.monotonic()))
            if item is None:
                raise RuntimeError(f"runner ended before {expected}: {transcript}")
            current = fields(item)
            if current["event"] == expected:
                return current
        raise RuntimeError(f"missing runner event {expected}: {transcript}")

    def sample(check):
        stop = time.monotonic() + .65
        while time.monotonic() < stop:
            proc.send_signal(signal.SIGUSR1)
            current = event("status", .3)
            if check(current):
                return current
        raise RuntimeError(f"phase was never observed: {transcript}")

    def exact(client, tag, payload):
        incoming = client.getresponse()
        content = incoming.read()
        expected = bytes((tag, tag)) + payload
        assert incoming.status == 200 and incoming.getheader("Content-Type") == "application/octet-stream", (
            incoming.status, incoming.getheaders(), content)
        assert content == expected, (content, expected)

    try:
        ready = event("ready", 3)
        port, pid = number(ready, "port"), number(ready, "child")
        assert port > 0 and pid > 0 and number(ready, "accepted") == 0 and (
            ready["profile"], ready["init"]) == (ROLE, INITIALIZATION), ready
        if hasattr(os, "pidfd_open"):
            pidfd = os.pidfd_open(pid)
        raw = Path(f"/proc/{pid}/status").read_text()
        status = dict(line.split(":", 1) for line in raw.splitlines() if ":" in line)
        assert int(status["PPid"]) == proc.pid and int(status["Threads"]) == 1 and \
               int(status["Seccomp"]) == 2 and int(status["NoNewPrivs"]) == 1, status


        if case == "receipt":
            def exact_receipt(client, payload):
                result = client.getresponse()
                body = result.read()
                assert result.status == 201 and result.getheader("Content-Type") == "application/octet-stream" and (
                    body == bytes([1, len(payload), payload[0]])), (result.status, body)

            client_a = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
            a = b"\x00alpha\xff"
            client_a.putrequest("POST", "/receipt")
            client_a.putheader("Content-Length", str(len(a)))
            client_a.endheaders(a[:1])
            assert number(sample(lambda s: number(s, "waiting") == 1 and
                                 number(s, "accepted") == 1 and not number(s, "retired")), "child") == pid
            client_b = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
            b, c = b"\xfeb", b"\x7fcdef"
            client_b.request("POST", "/receipt", b)
            exact_receipt(client_b, b)
            # Network receipt can precede the prior writer's detach and the
            # reactor's refund of its lane. Keep A waiting, but verify that B's
            # canonical retirement released the other slot before the next POST.
            available = sample(lambda s: number(s, "accepted") == 2 and number(s, "retired") == 1 and
                                          number(s, "waiting") == number(s, "occupied") == number(s, "requests") == 1)
            assert number(available, "child") == pid and not any(
                number(available, k) for k in ("lost", "canceled")), available
            keep = client_b.sock
            assert keep is not None
            client_b.request("POST", "/receipt", c)
            assert client_b.sock is keep
            exact_receipt(client_b, c)
            held = sample(lambda s: number(s, "accepted") == 3 and number(s, "retired") == 2 and
                                    number(s, "waiting") == number(s, "occupied") == number(s, "requests") == 1)
            assert number(held, "child") == pid and number(held, "transports") == 2 and (
                not number(held, "lost") and not number(held, "canceled")), held
            client_a.send(a[1:])
            exact_receipt(client_a, a)
            settled = sample(lambda s: number(s, "retired") == 3 and not number(s, "occupied") and
                                       not number(s, "requests"))
            assert number(settled, "child") == pid and 0 < number(settled, "max_chunk") <= 64, settled
            client_a.close()
            client_b.close()
            proc.send_signal(signal.SIGTERM)
            final = event("exit", 3)
            assert proc.wait(timeout=2) == 0, proc.stderr.read()
            assert final["result"] == "requests-drained-and-child-reaped" and number(final, "child") == -1 and (
                number(final, "retired") == number(final, "accepted") == 3) and not any(
                    number(final, k) for k in ("waiting", "lost", "canceled", "occupied", "transports", "requests")), final
            if pidfd is not None:
                polled = select.poll()
                polled.register(pidfd, select.POLLIN)
                assert polled.poll(0), "receipt App child not physically reaped"
            print(f"three real receipts, cold independent App state, same authenticated PID {pid}, exact private profile")
            return

        if case != "normal":
            def part(client, target, length, prefix):
                client.putrequest("POST", f"/?{target}")
                client.putheader("Content-Length", str(length))
                client.endheaders(prefix)

            def empty(client, code):
                response = client.getresponse()
                assert response.status == code and not response.read(), (response.status, response.getheaders())

            def state(active, waiting, accepted, retired, canceled, chunks=None, transports=None):
                current = sample(lambda s: number(s, "requests") == active and number(s, "occupied") == active and
                                           number(s, "transports") >= active and number(s, "waiting") == waiting and
                                           number(s, "accepted") == accepted and number(s, "retired") == retired and
                                           number(s, "canceled") == canceled and
                                           (chunks is None or number(s, "chunks") == chunks) and
                                           (transports is None or number(s, "transports") == transports))
                assert number(current, "child") == pid and not number(current, "lost") and \
                       number(current, "max_chunk") <= 64, current
                return current

            def await_closed_listener():
                cutoff = time.monotonic() + .35
                while time.monotonic() < cutoff:
                    try:
                        with socket.create_connection(("127.0.0.1", port), timeout=.1):
                            pass
                    except ConnectionRefusedError:
                        return
                    time.sleep(.005)
                raise RuntimeError("operator drain did not close the private listener")

            def assert_reaped():
                if pidfd is not None:
                    exited = select.poll()
                    exited.register(pidfd, select.POLLIN)
                    assert exited.poll(0), "old credited worker still physically live"
                # Same authenticated process served all previous states. Its
                # /proc entry is removed only on process reap, not on kill.
                assert not Path(f"/proc/{pid}/stat").exists(), "old worker not reaped before owned terminal"

            def balanced(result, code, accepted, retired, canceled, lost):
                final = event("exit", 3)
                assert proc.wait(timeout=2) == code, proc.stderr.read()
                assert final["result"] == result and number(final, "child") == -1 and \
                       number(final, "accepted") == accepted and number(final, "retired") == retired and \
                       number(final, "canceled") == canceled and number(final, "lost") == lost and \
                       not any(number(final, key) for key in ("requests", "occupied", "waiting", "transports")), final
                assert_reaped()
                print("\n".join(transcript))

            client_a = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
            client_b = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
            part(client_a, "a", 6, b"x")
            first = state(1, 1, 1, 0, 0, 1)
            assert number(first, "max_chunk") == 1, first
            body_b = b"yB\x00\xff"
            part(client_b, "b", len(body_b), body_b[:1])
            both = state(2, 2, 2, 0, 0, 2)
            assert number(both, "transports") == 2 and number(both, "max_chunk") == 1, both

            if case == "hard-cutoff":
                started = time.monotonic()
                proc.send_signal(signal.SIGTERM)
                await_closed_listener()
                empty(client_a, 502)
                assert_reaped()  # first writer cannot publish immediately on cancellation
                empty(client_b, 502)
                assert .60 <= time.monotonic() - started < 1.65, "hard drain did not honor its existing cutoff"
                client_a.close()
                client_b.close()
                balanced("forced-child-reap", 1, 2, 0, 0, 2)
                print("two physical upload owners: hard cutoff reaped old child before both failures; no retries")
                return

            # A third physical HTTP transport does not imply a third worker
            # lane. It cannot get an Assign or a body credit while both wait.
            rejected = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
            rejected.request("POST", "/?c", b"no")
            empty(rejected, 503)
            rejected.close()
            rejected = None
            state(2, 2, 2, 0, 0, 2)

            client_a.sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
            client_a.close()
            client_a = None
            after_reset = state(1, 1, 2, 1, 1, 2, transports=1)
            assert number(after_reset, "max_chunk") == 1 and number(after_reset, "transports") == 1, after_reset

            # B still owns its original physical lane. Since A was
            # admitted first and there are exactly two worker lanes,
            # C must take the retired A lane's next generation; no
            # old HTTP descriptor or earlier logical credit is reused.
            client_c = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
            new_bytes = b"\x00newC\xff"
            part(client_c, "c", len(new_bytes), new_bytes[:1])
            reused = state(2, 2, 3, 1, 1, 3)
            assert number(reused, "transports") == 2 and number(reused, "max_chunk") == 1, reused
            client_c.send(new_bytes[1:])
            exact(client_c, 41, new_bytes)
            peer_still_live = state(1, 1, 3, 2, 1)
            assert number(peer_still_live, "transports") == 2, peer_still_live
            transport_b = client_b.sock
            client_b.send(body_b[1:])
            exact(client_b, 29, body_b)
            state(0, 0, 3, 3, 1)

            drain_bytes = b"\xffdrain\x00"
            part(client_b, "b", len(drain_bytes), drain_bytes[:1])
            assert client_b.sock is transport_b, "drain job opened another transport"
            state(1, 1, 4, 3, 1)
            proc.send_signal(signal.SIGTERM)
            await_closed_listener()
            peer_transport = client_c.sock
            client_c.request("POST", "/?c", b"too late")
            assert client_c.sock is peer_transport, "drain probe crossed transport"
            empty(client_c, 503)
            # Drain refused new work on an existing socket but preserved the
            # prior authorized upload and its original deadline.
            client_b.send(drain_bytes[1:])
            exact(client_b, 29, drain_bytes)
            client_b.close()
            client_c.close()
            balanced("requests-drained-and-child-reaped", 0, 4, 4, 1, 0)
            print(f"active TCP reset released only A; C reused its lane; B/C stayed in child {pid}; real early drain")
            return


        client_a = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
        client_a.putrequest("POST", "/?a")
        a = b"ab\x00A\xff"
        client_a.putheader("Content-Length", str(len(a)))
        client_a.endheaders(a[:2])
        parked_a = sample(lambda s: number(s, "accepted") == 1 and number(s, "waiting") == 1 and
                                     number(s, "chunks") == 1 and number(s, "retired") == 0)
        assert number(parked_a, "child") == pid and number(parked_a, "requests") == 1, parked_a

        client_b = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
        b = b"bee\x00"
        client_b.request("POST", "/?b", b)
        exact(client_b, 29, b)
        transport = client_b.sock
        assert transport is not None
        mid = sample(lambda s: number(s, "retired") == 1 and number(s, "requests") == 1 and
                                number(s, "occupied") == 1 and number(s, "waiting") == 1)
        assert number(mid, "child") == pid and number(mid, "accepted") == 2 and number(mid, "transports") == 2, mid

        c = b"\x00c\xff"
        client_b.request("POST", "/?c", c)
        assert client_b.sock is transport, "C silently opened another transport"
        exact(client_b, 41, c)
        assert client_b.sock is transport, "C did not preserve the same HTTP owner"
        still = sample(lambda s: number(s, "retired") == 2 and number(s, "requests") == 1 and
                                  number(s, "occupied") == 1 and number(s, "waiting") == 1)
        assert number(still, "child") == pid and number(still, "accepted") == 3 and number(still, "transports") == 2, still

        client_a.send(a[2:])
        exact(client_a, 17, a)
        settled = sample(lambda s: number(s, "retired") == 3 and not number(s, "requests") and
                                     not number(s, "occupied"))
        assert number(settled, "child") == pid and number(settled, "accepted") == 3 and \
               not number(settled, "lost") and not number(settled, "canceled") and \
               0 < number(settled, "max_chunk") <= 64, settled

        rejected = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
        rejected.request("POST", "/?c", b"x", headers={"X-Unreviewed": "discard"})
        invalid_request = rejected.getresponse()
        assert invalid_request.status == 421 and not invalid_request.read()

        client_a.close()
        client_b.close()
        rejected.close()
        proc.send_signal(signal.SIGTERM)
        final = event("exit", 3)
        assert proc.wait(timeout=2) == 0, proc.stderr.read()
        assert final["result"] == "requests-drained-and-child-reaped" and number(final, "child") == -1 and \
               number(final, "accepted") == number(final, "retired") == 3 and not number(final, "lost") and \
               not number(final, "waiting") and not number(final, "transports") and not number(final, "occupied"), final
        if pidfd is not None:
            polled = select.poll()
            polled.register(pidfd, select.POLLIN)
            assert polled.poll(0), "authenticated child still physically live after runner exit"
        print("\n".join(transcript))
        print(f"exact isolated global/heap and binary body: same child {pid}; B/C reused one TCP owner while A waited")
    except Exception:
        print("\n".join(transcript), file=sys.stderr)
        raise
    finally:
        for client in (client_a, client_b, client_c, rejected):
            if client is not None:
                client.close()
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
        if pidfd is not None:
            os.close(pidfd)
        worker.join(timeout=1)


def main():
    options = argparse.ArgumentParser()
    for name in ("neura", "runner", "source", "work"):
        options.add_argument(f"--{name}", required=True)
    options.add_argument("--case", choices=("normal", "reset-drain", "hard-cutoff", "receipt"), default="normal")
    options.add_argument("--deny-source")
    args = options.parse_args()
    work = Path(args.work)
    work.mkdir(parents=True, exist_ok=True)
    image = work / "credited-isolated.nvr"
    subprocess.run([args.neura, "build", args.source, "-o", image], check=True, timeout=35)
    denied = None
    if args.case == "receipt":
        if not args.deny_source:
            options.error("receipt qualification requires the ordinary rejected provider source")
        denied = work / "unapproved-provider.nvr"
        subprocess.run([args.neura, "build", args.deny_source, "-o", denied], check=True, timeout=35)
    use_runner(args.runner, hashlib.sha256(image.read_bytes()).hexdigest(), image, args.case, denied)


if __name__ == "__main__":
    main()
