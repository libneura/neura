#!/usr/bin/env python3
"""Interoperability of Std.Net.Http.H2's own HTTP/2 client and server (interop/h2-server.nra, interop/h2-client.nra).

- Our server against the nghttp2 test client (tests/server/http2_test_client.cpp): a fetch, a POST body across the
  stream windows, 20 interleaved streams, more streams than the server allows at once, a reset stream followed by
  another request, and a header list over the 16 KiB limit (431).
- Our client against neura-server-host --h2c, whose HTTP/2 side is nghttp2.
- Our client against our server, over h2c and over TLS with ALPN h2, the TLS server handing each connection to a task
  that runs its handshake.
- curl against our server, h2c with prior knowledge and TLS: the --curl the build chose (it must have HTTP/2), or else
  the first curl on the PATH when it has HTTP/2; skipped otherwise.
- A recorded run of our client replays identically with no capability.
- gRPC over TLS with ALPN h2: `Grpc.connect_with` against `Grpc.serve_tls_on` (interop/grpc-tls.nra).
"""

import argparse
import itertools
import json
import pathlib
import shutil
import subprocess
import tempfile


def run(command, timeout=60, stdin=None):
    result = subprocess.run(command, capture_output=True, timeout=timeout, input=stdin)
    if result.returncode != 0:
        raise AssertionError(f"{command[0]} exited with {result.returncode}: {result.stdout!r} {result.stderr!r}")
    return result.stdout


class Server:
    """A Neura or host server process that prints its address on its first line."""

    def __init__(self, command):
        self.process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        self.address = self.process.stdout.readline().strip()
        if ":" not in self.address:
            self.process.kill()
            raise AssertionError(f"no address from {command}: {self.address!r} {self.process.stderr.read()}")
        self.port = int(self.address.rsplit(":", 1)[1])

    def __enter__(self):
        return self

    def __exit__(self, *problem):
        self.process.kill()
        self.process.wait(timeout=10)


def nghttp2_against_our_server(args, image):
    with Server([args.neura, "run", str(image), "--", "h2c"]) as server:
        def scenario(name, *options, body=None):
            command = [args.http2_client, "--port", str(server.port), "--scenario", name, *map(str, options)]
            if body is not None:
                command += ["--body-stdin", "1"]
            return json.loads(run(command, stdin=body))

        fetched = scenario("fetch", "--method", "GET", "--path", "/hello")["streams"][0]
        assert fetched["status"] == 200 and fetched["body"] == "hello", fetched
        assert fetched["headers"].get("content-type") == "text/plain", fetched
        print("PASS nghttp2 client: GET")
        posted = scenario("fetch", "--method", "POST", "--path", "/echo", body=b"z" * 150000)["streams"][0]
        assert posted["status"] == 200 and posted["bytes"] == 150000, {k: posted[k] for k in ("status", "bytes")}
        assert posted["headers"].get("x-body-length") == "150000", posted["headers"]
        print("PASS nghttp2 client: POST of 150,000 octets")
        interleaved = scenario("interleave", "--count", 20, "--path", "/big?40000")["streams"]
        assert len(interleaved) == 20 and all(s["status"] == 200 and s["bytes"] == 40000 for s in interleaved), \
            [(s["status"], s["bytes"]) for s in interleaved]
        print("PASS nghttp2 client: 20 interleaved streams")
        many = scenario("streams", "--count", 150, "--path", "/hello")
        served = [s for s in many["streams"] if s["status"] == 200]
        refused = [s for s in many["streams"] if s["status"] == 0 and s["error"] == 7]
        assert len(served) >= 100 and len(served) + len(refused) == 150, (len(served), len(refused))
        print(f"PASS nghttp2 client: 150 streams at once, {len(served)} served, {len(refused)} refused")
        reset = scenario("reset", "--path", "/big?1000000", "--after-ms", 50)["streams"]
        assert reset[-1]["status"] == 200 and reset[-1]["body"] == "hello", reset[-1]
        print("PASS nghttp2 client: a reset stream, then another request")
        big = scenario("headers", "--path", "/hello", "--header-bytes", 20000)["streams"][0]
        assert big["status"] == 431, big
        print("PASS nghttp2 client: a header list over the limit is answered 431")


def our_client_against_server_host(args, root):
    image = root / "test-server.nvr"
    run([args.neura, "build", str(pathlib.Path(args.source) / "tests/server/fixtures/test-server.nra"), "-o",
         str(image)])
    host = subprocess.Popen([args.host, "--listen", "127.0.0.1:0", "--h2c", str(image)], stdout=subprocess.PIPE,
                            stderr=subprocess.DEVNULL, text=True)
    try:
        port = None
        while True:
            line = host.stdout.readline()
            if not line:
                break
            if "listening on " in line:
                port = int(line.strip().split("listening on ")[1].rsplit(":", 1)[1])
            if line.strip().endswith("ready"):
                break
        assert port, "neura-server-host did not report its port"
        output = run([args.neura, "run", str(root / "client.nvr"), "--", "h2c", str(port)]).decode()
        lines = output.splitlines()
        assert lines[0] == "hello 200 16 - h", lines
        assert lines[1] == "echo 201 100000 100000 y", lines
        assert lines[2] == "big 200 300000 - x", lines
        print("PASS our client against neura-server-host --h2c (nghttp2)")
    finally:
        host.kill()
        host.wait(timeout=10)


def our_client_against_our_server(args, server_image, mode_args, client_args, label):
    with Server([args.neura, "run", str(server_image), "--", *mode_args]) as server:
        output = run([args.neura, "run", str(client_args[0]), "--", *[a.replace("ADDRESS", server.address)
                                                                      for a in client_args[1:]]]).decode()
        lines = output.splitlines()
        assert lines == ["hello 200 5 - h", "echo 200 100000 100000 y", "big 200 300000 - x"], lines
        print(f"PASS our client against our server over {label}")


CURL_CALLS = itertools.count()


def curl_text(value):
    """A quoted value of a curl configuration file, with curl's own escapes."""
    return '"' + value.replace("\\", "\\\\").replace('"', '\\"').replace("\n", "\\n") + '"'


def curl_request(curl, directory, options, body=None):
    """One curl run whose request is a configuration file, with the body in a file beside it, so the command line
    holds only a path. The Windows runner's curl with HTTP/2 is a Cygwin (MSYS2) program, whose runtime rebuilds its
    arguments from the Windows command line by rules of its own (it brace-expands "%{http_version}" and reads an
    argument that starts with "@" as a file of more arguments); curl reads the file itself."""
    stem = directory / f"curl-{next(CURL_CALLS)}"
    options = ["silent", "show-error", *options]
    if body is not None:
        stem.with_suffix(".body").write_bytes(body)
        options.append(f"data-binary = {curl_text('@' + stem.with_suffix('.body').as_posix())}")
    stem.with_suffix(".config").write_bytes("".join(option + "\n" for option in options).encode())
    # -q first: no .curlrc of the machine takes part.
    return run([curl, "-q", "--config", stem.with_suffix(".config").as_posix()])


def curl_against_our_server(args, server_image, certificate, key):
    # --curl is the curl the build chose because it has HTTP/2 (CMake's search also finds the MSYS2 curl of a
    # Windows runner, whose PATH starts with System32's curl.exe, which has none): without HTTP/2 it is a failure,
    # not a skip. Without --curl, the first curl on the PATH is used when it has HTTP/2.
    curl = args.curl or shutil.which("curl")
    features = run([curl, "--version"]).decode() if curl else ""
    if args.curl and "HTTP2" not in features:
        raise AssertionError(f"--curl {args.curl} has no HTTP/2: {features!r}")
    if not curl or "HTTP2" not in features:
        print("SKIP curl: not installed with HTTP/2")
        return
    directory = certificate.parent
    with Server([args.neura, "run", str(server_image), "--", "h2c"]) as server:
        got = curl_request(curl, directory, ["http2-prior-knowledge", f"write-out = {curl_text(' %{http_version}')}",
                                             f"url = {curl_text(f'http://{server.address}/hello')}"])
        assert got == b"hello 2", got
        echoed = curl_request(curl, directory, ["http2-prior-knowledge",
                                                f"url = {curl_text(f'http://{server.address}/echo')}"],
                              body=b"q" * 70000)
        assert echoed == b"q" * 70000, len(echoed)
        print("PASS curl h2c against our server")
    with Server([args.neura, "run", str(server_image), "--", "tls", str(certificate), str(key)]) as server:
        got = curl_request(curl, directory, ["http2", f"cacert = {curl_text(certificate.as_posix())}",
                                             f"write-out = {curl_text(' %{http_version}')}",
                                             f"connect-to = {curl_text(f'localhost:{server.port}:{server.address}')}",
                                             f"url = {curl_text(f'https://localhost:{server.port}/hello')}"])
        if got == b"hello 2":
            print("PASS curl over TLS with ALPN h2 against our server")
        else:
            raise AssertionError(got)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--neura", required=True)
    parser.add_argument("--source", required=True)
    parser.add_argument("--openssl", required=True)
    parser.add_argument("--http2-client", required=True)
    parser.add_argument("--host", required=True)
    parser.add_argument("--curl", help="a curl with HTTP/2 (default: the first curl on the PATH, skipped without HTTP/2)")
    args = parser.parse_args()
    here = pathlib.Path(__file__).with_name("interop")
    with tempfile.TemporaryDirectory(prefix="neura-h2-interop-") as name:
        root = pathlib.Path(name)
        server_image = root / "server.nvr"
        run([args.neura, "build", str(here / "h2-server.nra"), "-o", str(server_image)])
        run([args.neura, "build", str(here / "h2-client.nra"), "-o", str(root / "client.nvr")])
        certificate, key = root / "certificate.pem", root / "key.pem"
        run([args.openssl, "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2", "-subj", "/CN=localhost",
             "-addext", "subjectAltName=DNS:localhost,IP:127.0.0.1", "-keyout", str(key), "-out", str(certificate)])
        nghttp2_against_our_server(args, server_image)
        our_client_against_server_host(args, root)
        with Server([args.neura, "run", str(server_image), "--", "h2c"]) as server:
            lines = run([args.neura, "run", str(root / "client.nvr"), "--", "h2c", str(server.port)]).decode()
            assert lines.splitlines() == ["hello 200 5 - h", "echo 200 100000 100000 y", "big 200 300000 - x"], lines
            print("PASS our client against our server over h2c")
            # The client's run replays from its trace with no capability and no server.
            trace = root / "client.trace"
            recorded = run([args.neura, "run", "--record", str(trace), str(root / "client.nvr"), "--", "h2c",
                            str(server.port)])
        replayed = run([args.neura, "run", "--deny-all", "--replay", str(trace), str(root / "client.nvr"), "--", "h2c",
                        str(server.port)])
        assert replayed == recorded, (recorded, replayed)
        print("PASS our client's run replays from its trace")
        our_client_against_our_server(args, server_image, ["tls", str(certificate), str(key)],
                                      [root / "client.nvr", "tls", "ADDRESS", str(certificate)], "TLS")
        curl_against_our_server(args, server_image, certificate, key)
        grpc_image = root / "grpc-tls.nvr"
        run([args.neura, "build", str(here / "grpc-tls.nra"), "-o", str(grpc_image)])
        with Server([args.neura, "run", str(grpc_image), "--", "server", str(certificate), str(key)]) as server:
            reply = run([args.neura, "run", str(grpc_image), "--", "client", server.address, str(certificate)]).decode()
            assert reply.strip() == "OVER TLS", reply
            server.process.wait(timeout=20)
            assert server.process.returncode == 0, server.process.returncode
            print("PASS gRPC over TLS: Grpc.connect_with against Grpc.serve_tls_on")


if __name__ == "__main__":
    main()
