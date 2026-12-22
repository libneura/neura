#!/usr/bin/env python3
"""The same good and bad requests to Neura's W1 service and to TomcatInfo: same statuses, same bodies."""
import argparse
import os
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
GOOD = ["n=0", "n=7", "n=007", "n=999999999"]
BAD = ["", "n=", "n=1000000000", "n=-1", "n=+1", "n=1a", "n=%31", "n=1&n=2", "n=1&x=2", "x=1", "N=1", "n==1", "n=1="]


def start(command):
    env = {k: v for k, v in os.environ.items() if k not in ("JAVA_TOOL_OPTIONS", "_JAVA_OPTIONS", "JDK_JAVA_OPTIONS")}
    log = tempfile.TemporaryFile("w+b")
    process = subprocess.Popen(command, env=env, stdout=log, stderr=subprocess.STDOUT)
    deadline = time.monotonic() + 30
    while time.monotonic() < deadline and process.poll() is None:
        log.seek(0)
        text = log.read().decode(errors="replace")
        found = text.split("listening on http://127.0.0.1:", 1)
        if len(found) == 2 and "\n" in found[1]:
            return process, int(found[1].split()[0])
        time.sleep(0.05)
    process.kill()
    log.seek(0)
    raise RuntimeError(f"{command[0]} did not start: {log.read().decode(errors='replace')[-2000:]}")


def ask(port, method, target):
    """(status, body of a 200)."""
    with socket.create_connection(("127.0.0.1", port), timeout=10) as connection:
        connection.sendall(f"{method} {target} HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n"
                           "Connection: close\r\n\r\n".encode())
        reply = b""
        while chunk := connection.recv(65536):
            reply += chunk
    head, _, body = reply.partition(b"\r\n\r\n")
    status = int(head.split()[1])
    return status, body if status == 200 else b""


def without_id(body):
    return body.split(b',"id":"')[0]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--neura", required=True)
    parser.add_argument("--host", required=True)
    parser.add_argument("--classpath", required=True, help="compiled TomcatInfo, Info and the Tomcat jars")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as work:
        image = Path(work) / "info.nvr"
        subprocess.run([args.neura, "build", str(HERE / "w1/info.nra"), "-o", str(image)], check=True)
        (Path(work) / "java").mkdir()
        neura, neura_port = start([args.host, "--listen", "127.0.0.1:0", str(image)])
        java = None
        try:
            java, java_port = start(["java", "-cp", args.classpath, "TomcatInfo", "0", "64", "64",
                                     str(Path(work) / "java")])
            cases = [("GET", "/info?" + query) for query in GOOD + BAD]
            cases += [("GET", "/info"), ("POST", "/info?n=1"), ("PUT", "/info?n=1"), ("DELETE", "/info?n=1"),
                      ("GET", "/other?n=1"), ("GET", "/info/x?n=1")]
            wrong = []
            for method, target in cases:
                ours, theirs = ask(neura_port, method, target), ask(java_port, method, target)
                expected = 200 if method == "GET" and target[6:] in GOOD else None
                if (ours[0], without_id(ours[1])) != (theirs[0], without_id(theirs[1])) or (
                        expected and ours[0] != expected) or (not expected and ours[0] < 400):
                    wrong.append(f"{method} {target}: neura {ours}, java {theirs}")
            print("\n".join(wrong) or f"{len(cases)} requests answered alike")
            return 1 if wrong else 0
        finally:
            for process in (neura, java):
                if process:
                    process.terminate()
                    process.wait(30)


if __name__ == "__main__":
    sys.exit(main())
