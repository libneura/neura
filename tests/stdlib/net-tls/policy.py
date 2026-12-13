"""What the TLS and QUIC providers refuse: revoked certificates, legacy TLS 1.2 suites and renegotiation.

A CRL in a bundle is checked for the certificates its issuer signed: a revoked peer certificate is refused
(PermissionDenied), a certificate whose issuer has no CRL in the bundle is accepted, and a bundle with an expired
CRL or a CRL whose signature does not verify is refused when it is loaded. The same bundles without the CRL accept
the revoked certificates, so the CRL is what refuses them. DTLS is covered by dtls-loopback.py.

A TLS 1.2 server that offers only CBC suites is refused, an ECDHE AEAD suite is accepted, and a server that asks
for renegotiation (openssl s_server's `R` command) is answered with a no_renegotiation alert, never a new
ClientHello; s_server then ends the connection.
"""
import argparse
import os
import concurrent.futures
import pathlib
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
import time

sys.path.insert(0, str(pathlib.Path(__file__).parent))
import crl_pki  # noqa: E402

WAIT = 20


def run(command):
    return subprocess.run(command, check=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                          timeout=WAIT).stdout


def python_server(listener, certificate, key, ciphers=None):
    """Serves one connection: reads "hi", answers "ok". A refused handshake ends it quietly. TLS 1.3 only, or
    TLS 1.2 only with `ciphers`."""
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    if ciphers:
        context.maximum_version = ssl.TLSVersion.TLSv1_2
        context.set_ciphers(ciphers)
    else:
        context.minimum_version = ssl.TLSVersion.TLSv1_3
    context.set_alpn_protocols(["policy"])
    context.load_cert_chain(certificate, key)
    connection, _ = listener.accept()
    connection.settimeout(WAIT)
    try:
        with context.wrap_socket(connection, server_side=True) as tls:
            tls.recv(16)
            tls.sendall(b"ok")
    except (ssl.SSLError, OSError):
        pass


def tls_client(runner, pki, server, bundle, ciphers=None):
    with socket.socket() as listener, concurrent.futures.ThreadPoolExecutor(max_workers=1) as pool:
        listener.settimeout(WAIT)
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        peer = pool.submit(python_server, listener, pki[server], pki[server + "_key"], ciphers)
        address = f"127.0.0.1:{listener.getsockname()[1]}"
        mode = "tls12-client" if ciphers else "tls-client"
        outcome = run(runner + ["--", mode, address, str(pki[bundle])]).strip()
        if outcome.startswith("ERROR InvalidInput"):
            # A bundle refused at load never connects: release the waiting server.
            socket.create_connection(("127.0.0.1", listener.getsockname()[1])).close()
        peer.result(timeout=WAIT)
        return outcome


def neura_server(runner, mode, certificate, key, bundle):
    process = subprocess.Popen(runner + ["--", mode, str(certificate), str(key), str(bundle)],
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE, bufsize=0)
    # Byte by byte: a buffered readline could take the outcome line too, which communicate() then misses.
    line = b""
    while not line.endswith(b"\n") and (byte := process.stdout.read(1)):
        line += byte
    return process, line.decode().strip()


def finish(process):
    try:
        out, err = process.communicate(timeout=WAIT)
    except subprocess.TimeoutExpired:
        process.kill()
        out, err = process.communicate()
    out, err = out.decode(), err.decode()
    return (out.strip().splitlines() or [err.strip()])[-1]


def tls_server(runner, pki, client, bundle):
    process, line = neura_server(runner, "tls-server", pki["server"], pki["server_key"], pki[bundle])
    if not line.startswith("ADDRESS "):
        process.wait(timeout=WAIT)
        return line
    host, port = line.removeprefix("ADDRESS ").rsplit(":", 1)
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    context.minimum_version = ssl.TLSVersion.TLSv1_3
    context.set_alpn_protocols(["policy"])
    context.load_verify_locations(pki["ca"])
    context.load_cert_chain(pki[client], pki[client + "_key"])
    try:
        with socket.create_connection((host, int(port)), timeout=WAIT) as raw:
            with context.wrap_socket(raw, server_hostname="localhost") as tls:
                tls.sendall(b"hi")
                tls.recv(16)
    except (ssl.SSLError, OSError):
        pass
    return finish(process)


def quic(runner, pki, server, server_bundle, client_bundle, client=None):
    process, line = neura_server(runner, "quic-server", pki[server], pki[server + "_key"],
                                 pki[server_bundle] if server_bundle else "")
    assert line.startswith("ADDRESS "), line
    command = runner + ["--", "quic-client", line.removeprefix("ADDRESS "), str(pki[client_bundle])]
    if client:
        command += [str(pki[client]), str(pki[client + "_key"])]
    client_outcome = run(command).strip()
    # A refused handshake never reaches the server's accept, which ends at its handshake timeout.
    return client_outcome, finish(process)


def renegotiation(runner, openssl, pki):
    """A TLS 1.2 s_server asks for renegotiation after the client's first bytes, then sends "ok". Returns the
    client's outcome and s_server's message trace."""
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]
    server = subprocess.Popen([str(openssl), "s_server", "-accept", f"127.0.0.1:{port}", "-naccept", "1",
                               "-tls1_2", "-cert", str(pki["server"]), "-key", str(pki["server_key"]), "-msg"],
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    lines = []

    def read():
        # Unbuffered: s_server prints the client's bytes without a line end.
        while chunk := os.read(server.stdout.fileno(), 4096):
            lines.append(chunk.decode(errors="replace"))

    reader = threading.Thread(target=read, daemon=True)
    reader.start()
    deadline = time.monotonic() + WAIT
    while not any("ACCEPT" in line for line in lines):
        assert time.monotonic() < deadline and server.poll() is None, "s_server did not start: " + "".join(lines)
        time.sleep(0.05)
    client = subprocess.Popen(runner + ["--", "tls12-client", f"127.0.0.1:{port}", str(pki["ca"])],
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    while "hi" not in "".join(lines).partition("CIPHER is")[2]:
        assert time.monotonic() < deadline and client.poll() is None, "no client data: " + "".join(lines)
        time.sleep(0.05)
    try:
        server.stdin.write("R\n")
        server.stdin.flush()
    except BrokenPipeError:
        raise AssertionError("s_server ended before the renegotiation request: " + "".join(lines)
                             + str(client.communicate(timeout=WAIT)))
    # The client answers the HelloRequest with a no_renegotiation alert (OpenSSL's s_server then ends the
    # connection); a client that renegotiated would send a second ClientHello and then read "ok".
    while "no_renegotiation" not in "".join(lines) and "".join(lines).count("ClientHello") < 2:
        assert time.monotonic() < deadline, "no answer to the HelloRequest: " + "".join(lines)
        time.sleep(0.05)
    try:
        server.stdin.write("ok\n")
        server.stdin.flush()
        server.stdin.close()
    except BrokenPipeError:
        try:
            server.stdin.close()
        except BrokenPipeError:
            pass
    outcome = client.communicate(timeout=WAIT)[0].strip()
    try:
        server.wait(timeout=WAIT)
    except subprocess.TimeoutExpired:
        server.kill()
    reader.join(timeout=WAIT)
    return outcome, "".join(lines)


def check(name, actual, expected):
    assert actual == expected, f"{name}: expected {expected!r}, got {actual!r}"
    print(f"PASS {name}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--neura", type=pathlib.Path, required=True)
    parser.add_argument("--openssl", type=pathlib.Path, required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="neura-tls-policy-") as name:
        root = pathlib.Path(name)
        pki = crl_pki.make(args.openssl, root / "pki")
        image = root / "peer.nvr"
        run([str(args.neura), "build", str(pathlib.Path(__file__).with_name("loopback") / "policy-peer.nra"),
             "-o", str(image)])
        runner = [str(args.neura), "run", "--allow-net", "--allow-fs", str(image)]

        check("tls-client-good", tls_client(runner, pki, "server", "ca_crl"), "OK ok")
        check("tls-client-revoked", tls_client(runner, pki, "revoked_server", "ca_crl"), "ERROR PermissionDenied")
        check("tls-client-revoked-without-crl", tls_client(runner, pki, "revoked_server", "ca"), "OK ok")
        check("tls-client-issuer-without-crl", tls_client(runner, pki, "other_server", "both_crl"), "OK ok")
        check("tls-client-expired-crl", tls_client(runner, pki, "server", "ca_expired_crl"), "ERROR InvalidInput")
        check("tls-client-forged-crl", tls_client(runner, pki, "server", "ca_forged_crl"), "ERROR InvalidInput")

        check("tls12-ecdhe-aead", tls_client(runner, pki, "server", "ca", "ECDHE-ECDSA-AES128-GCM-SHA256"), "OK ok")
        check("tls12-cbc-only-refused",
              tls_client(runner, pki, "server", "ca", "ECDHE-ECDSA-AES128-SHA:@SECLEVEL=0").startswith("ERROR"), True)
        if sys.platform == "win32":
            # s_server reads a piped standard input before the socket on Windows, so it cannot be told to
            # renegotiate there (docs/ContinuousIntegration.md, DTLS exception).
            print("SKIP tls12-renegotiation-refused: s_server cannot take typed commands on Windows")
        else:
            outcome, trace = renegotiation(runner, args.openssl, pki)
            hellos = trace.count("ClientHello")
            check("tls12-renegotiation-refused", (outcome.startswith("ERROR"), hellos, "no_renegotiation" in trace),
                  (True, 1, True))

        check("tls-server-good", tls_server(runner, pki, "client", "ca_crl"), "OK hi")
        check("tls-server-revoked", tls_server(runner, pki, "revoked_client", "ca_crl"), "ERROR PermissionDenied")
        check("tls-server-revoked-without-crl", tls_server(runner, pki, "revoked_client", "ca"), "OK hi")
        check("tls-server-expired-crl", tls_server(runner, pki, "client", "ca_expired_crl"), "ERROR InvalidInput")

        check("quic-client-good", quic(runner, pki, "server", None, "ca_crl"), ("OK ok", "OK hi"))
        client, _ = quic(runner, pki, "revoked_server", None, "ca_crl")
        check("quic-client-revoked", client, "ERROR PermissionDenied")
        client, _ = quic(runner, pki, "other_server", None, "both_crl")
        check("quic-client-issuer-without-crl", client, "OK ok")
        client, _ = quic(runner, pki, "server", None, "ca_forged_crl")
        check("quic-client-forged-crl", client, "ERROR PermissionDenied")
        check("quic-server-good", quic(runner, pki, "server", "ca_crl", "ca", "client"), ("OK ok", "OK hi"))
        client, server = quic(runner, pki, "server", "ca_crl", "ca", "revoked_client")
        check("quic-server-revoked", (client.startswith("ERROR"), server), (True, "ERROR TimedOut"))


if __name__ == "__main__":
    main()
