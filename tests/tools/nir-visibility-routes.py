"""Every command that accepts NeuraIR refuses a body that reaches the library
as source could not (docs/Project.md, NeuraIR and optimization).

The forges come from the backend test `writes_visibility_forges_for_the_cli`:
`forged.nir` allocates a Random with the library's private seal in its main,
and `lib.nir` is an artifact whose module does the same, imported by
`main.nra`. Each route is a row of ROUTES: the honest input is accepted (or at
least not refused for visibility) and the forged one is refused with E0899.
A command that takes NeuraIR and is missing here is a route nothing checks,
so a new one belongs in the table. The debugger is driven over its protocol
(`neura debug --stdio`): it launches a source program, or one test of it,
by two pipelines, so it reads NeuraIR only as an imported artifact, and a
launch of either kind that imports the forged artifact must fail.

Usage: nir-visibility-routes.py <neura> <neura_backend_tests> <source-dir>
"""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

# (label, arguments with {input} and {out}, whether the honest input must
# succeed, whether the command takes a .nir file as its input; one that does
# not reads NeuraIR only as an imported artifact, and must refuse a .nir
# input in some way)
ROUTES = [
    ("build", ["build", "{input}", "-o", "{out}/x.nvr"], True, True),
    ("build --no-optimize", ["build", "--no-optimize", "{input}", "-o", "{out}/x.nvr"], True, True),
    ("build --native", ["build", "--native", "{input}", "-o", "{out}/x.bin"], False, True),
    ("check", ["check", "{input}"], True, False),
    ("check --task-safety", ["check", "--task-safety", "{input}"], True, False),
    ("emit-ir listing", ["emit-ir", "{input}"], True, True),
    ("emit-ir -o", ["emit-ir", "{input}", "-o", "{out}/x.nir"], True, True),
    ("prove", ["prove", "{input}"], True, True),
    ("test", ["test", "{input}"], False, True),
]


def run(neura, arguments):
    return subprocess.run([neura, *arguments, "--error-format=short"], capture_output=True, text=True,
                          timeout=600)


def debug_launch(neura, program, cwd, **options):
    """The debugger's answer to `launch`: (success, message)."""
    process = subprocess.Popen([neura, "debug", "--stdio"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                               stderr=subprocess.PIPE)
    sequence = 0

    def send(command, arguments):
        nonlocal sequence
        sequence += 1
        data = json.dumps({"seq": sequence, "type": "request", "command": command,
                           "arguments": arguments}).encode()
        process.stdin.write(b"Content-Length: " + str(len(data)).encode() + b"\r\n\r\n" + data)
        process.stdin.flush()

    def response(command):
        while True:
            headers = {}
            while True:
                line = process.stdout.readline()
                if not line:
                    return {"success": False, "message": "the debugger closed its stream"}
                if line in (b"\r\n", b"\n"):
                    break
                key, value = line.decode().split(":", 1)
                headers[key.lower()] = value.strip()
            message = json.loads(process.stdout.read(int(headers["content-length"])))
            if message.get("type") == "response" and message.get("command") == command:
                return message

    try:
        send("initialize", {"adapterID": "neura"})
        response("initialize")
        send("launch", {"program": str(program), "cwd": str(cwd), **options})
        launched = response("launch")
        send("disconnect", {})
    finally:
        try:
            process.stdin.close()
            process.wait(timeout=60)
        except (OSError, subprocess.TimeoutExpired):
            process.kill()
            process.wait()
        process.stdout.close()
        process.stderr.close()
    return launched.get("success", False), launched.get("message", "")


def main():
    neura, tests, source = sys.argv[1], sys.argv[2], sys.argv[3]
    failures = []
    with tempfile.TemporaryDirectory() as scratch:
        scratch = Path(scratch)
        made = subprocess.run([tests, "nir", source, "writes_visibility_forges_for_the_cli"], capture_output=True,
                              text=True, env={**os.environ, "NEURA_VISIBILITY_FORGE_DIR": str(scratch)})
        if made.returncode != 0 or not (scratch / "forged.nir").exists():
            sys.exit("the forges were not written:\n" + made.stdout + made.stderr)
        inputs = [("top-level .nir", scratch / "honest.nir", scratch / "forged.nir")]
        # The imported artifact: main.nra imports lib.nir, forged.
        artifact = ("imported artifact", None, scratch / "main.nra")
        for label, arguments, must_pass, takes_nir in ROUTES:
            for kind, honest, forged in inputs + [artifact]:
                if kind == "top-level .nir" and not takes_nir:
                    result = run(neura, [a.format(input=forged, out=scratch) for a in arguments])
                    if result.returncode == 0:
                        failures.append(f"{label}: accepted a .nir input it does not take")
                    continue
                if honest is not None:
                    result = run(neura, [a.format(input=honest, out=scratch) for a in arguments])
                    if "E0899" in result.stderr or (must_pass and result.returncode != 0):
                        failures.append(f"{label}, {kind}: the honest input was refused:\n{result.stderr}")
                result = run(neura, [a.format(input=forged, out=scratch) for a in arguments])
                if result.returncode == 0 or "E0899" not in result.stderr or "library-internal" not in result.stderr:
                    failures.append(f"{label}, {kind}: the forge was not refused with E0899 "
                                    f"(status {result.returncode}):\n{result.stderr}{result.stdout}")
        # The debugger: a .nir is not a program it launches, and the
        # source program that imports the forged artifact is refused.
        accepted, message = debug_launch(neura, scratch / "forged.nir", scratch)
        if accepted:
            failures.append("debugger: launched a .nir input it does not take")
        accepted, message = debug_launch(neura, scratch / "main.nra", scratch)
        if accepted or "library-internal" not in message:
            failures.append(f"debugger, imported artifact: the forge was not refused: {message}")
        suite = scratch / "suite.nra"
        # LF on every host.
        suite.write_bytes(b'import "lib.nir".Lib as lib;\n\nlet Suite = module (\n'
                          b'    export let test_make = func { lib.make().next_uint64(); };\n);\n')
        accepted, message = debug_launch(neura, suite, scratch, testFiles=[str(suite)],
                                         testFilter="suite.nra::Suite.test_make", workspaceRoot=str(scratch))
        if accepted or "library-internal" not in message:
            failures.append(f"debugger, one test, imported artifact: the forge was not refused: {message}")
    if failures:
        sys.exit("\n".join(failures))
    print(f"{len(ROUTES)} routes and the debugger, each refusing both forges")


if __name__ == "__main__":
    main()
