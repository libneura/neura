#!/usr/bin/env python3
"""Print exact historical replay commands or run one parked-task smoke."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
FIXTURE = ROOT / "tests/backend/task-chain.nvra"


def sha(path):
    with path.open("rb") as source:
        return hashlib.file_digest(source, "sha256").hexdigest()


def parked_smoke(neura):
    with tempfile.TemporaryDirectory() as directory:
        out = Path(directory)
        image = out / "task-chain.nvr"
        assemble = [str(neura), "assemble", str(FIXTURE), "-o", str(image)]
        subprocess.run(assemble, check=True, timeout=5)
        run = [str(neura), "run", "--max-tasks", "8", "--max-steps", "100000", str(image)]
        with (out / "output").open("w+b") as capture:
            start = time.monotonic_ns()
            child = subprocess.Popen(run, stdout=capture, stderr=subprocess.STDOUT)
            end_by = start + 5_000_000_000
            while True:
                pid, status, usage = os.wait4(child.pid, os.WNOHANG)
                if pid:
                    break
                if time.monotonic_ns() >= end_by:
                    child.kill()
                    _, status, usage = os.wait4(child.pid, 0)
                    child.returncode = os.waitstatus_to_exitcode(status)
                    raise TimeoutError("bounded parked-task smoke exceeded its cap")
                time.sleep(.005)
            child.returncode = os.waitstatus_to_exitcode(status)
            capture.seek(0)
            message = capture.read(4096).decode(errors="replace")
        if "task limit" not in message.lower() or not child.returncode:
            raise ValueError(f"expected the task limit trap, got {child.returncode}: {message}")
        return dict(verified_task_limit=True, command=run, runtime_sha256=sha(neura),
                    fixture_sha256=sha(FIXTURE), artifact_sha256=sha(image),
                    exit_status=child.returncode, child_peak_rss_kib=usage.ru_maxrss,
                    classification="Linux same-run diagnostic only; not a historical reproduction")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--neura", type=Path, required=True)
    parser.add_argument("--host", type=Path)
    parser.add_argument("--parked-smoke", action="store_true")
    args = parser.parse_args()
    if args.parked_smoke:
        if not hasattr(os, "wait4") or os.uname().sysname != "Linux":
            parser.error("same-run Linux wait4 accounting not available")
        print(json.dumps(parked_smoke(args.neura.resolve()), indent=2))
    else:
        n = str(args.neura.resolve())
        host = str(args.host.resolve()) if args.host else "PATH_TO_MATCHING_HOST"
        print(json.dumps({
            "execution": "Print only; these historical commands may be CPU-intensive.",
            "concurrency": ["python3", "tests/benchmarks/concurrency.py", "--neura", n],
            "closed_loop_host": ["python3", "scripts/bench-server.py", "--neura", n, "--host", host,
                                 "--budget", "s2", "--connections", "32", "--workers", "8", "--warmup", "10",
                                 "--seconds", "30", "--report", "s2-fresh-file.json"],
            "parked_assemble": [n, "assemble", "tests/backend/task-chain.nvra", "-o", "task-chain.nvr"],
            "parked": [[n, "run", "--max-tasks", str(value), "task-chain.nvr"]
                       for value in (1, 16384, 65536)],
        }, indent=2))


if __name__ == "__main__":
    main()
