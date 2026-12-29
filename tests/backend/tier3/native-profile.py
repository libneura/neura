"""Check Tier 3 perf records against each other and against an unprofiled run."""

import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile


def read_dump(path, pid):
    data = path.read_bytes()
    magic, version, pos, arch, reserved, owner, stamp, flags = struct.unpack_from("<6I2Q", data)
    assert (magic, version, pos, arch, reserved, owner, flags) == (0x4A695444, 1, 40, 62, 0, pid, 0)
    lines = []
    while pos < len(data):
        kind, size, time, process, thread, vma, addr, length, index = struct.unpack_from("<IIQII4Q", data, pos)
        assert kind == 0 and time >= stamp and process == pid and thread and vma == addr
        assert index == len(lines) + 1 and length and pos + size <= len(data)
        name, code = data[pos + 56:pos + size].split(b"\0", 1)
        assert len(code) == length and name.startswith(b"neura.t3.")
        lines.append(f"{addr:x} {length:x} {name.decode()}")
        pos += size
        stamp = time
    assert any(".entry" in line for line in lines)
    assert any(line.endswith(".trampoline") for line in lines)
    return lines


def check(directory, *collector):
    compiler, runner = map(Path, sys.argv[1:])
    source = Path(__file__).resolve().parents[2] / "bench-wall/neura/binary-trees.nra"
    image = directory / "trees.nvr"
    subprocess.run([compiler, "build", source, "-o", image], check=True)
    command = [runner.resolve(), "--stats", *collector, "--max-steps", "1000000000", image, "--", "12"]
    env = {k: v for k, v in os.environ.items() if not k.startswith("NEURA_TIER")}
    ordinary = subprocess.run(command, cwd=directory, env=env, capture_output=True, text=True, check=True)
    assert "tier3-counts" not in ordinary.stderr and not list(directory.glob("jit-*.dump"))
    env.update(NEURA_TIER3_PERF="dump", NEURA_TIER3_COUNTS="1")
    with subprocess.Popen(command, cwd=directory, env=env, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True) as run:
        output, errors = run.communicate()
    assert run.returncode == 0 and output == ordinary.stdout, errors
    assert re.search(r"stats: .*", errors)[0] == re.search(r"stats: .*", ordinary.stderr)[0]
    for op in ("Lookup", "AllocObject", "RefWrite"):
        assert re.search(rf"\b{op}=[1-9]", errors), errors
    lines = read_dump(directory / f"jit-{run.pid}.dump", run.pid)
    # PID reuse (including in a PID namespace) must never clobber an existing map.
    if "tier 3 perf map: File exists" not in errors:
        path = Path(f"/tmp/perf-{run.pid}.map")
        assert path.read_text().splitlines() == lines
        path.unlink()


for collector in ((), ("--gc=auto",)):
    with tempfile.TemporaryDirectory() as temp:
        check(Path(temp), *collector)
