#!/usr/bin/env python3
"""Exercise the opt-in VM publication audit on actual forced collections.

CTest command (with the native interpreter build's normal tool targets):
  add_test(NAME concurrency-vm-root-audit COMMAND "${Python3_EXECUTABLE}"
           "${CMAKE_CURRENT_SOURCE_DIR}/tests/concurrency/vm-root-audit.py"
           "$<TARGET_FILE:neura>")
Direct command: python3 tests/concurrency/vm-root-audit.py /path/to/build/neura
"""

import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


def main(neura: Path) -> None:
    fixture = Path(__file__).resolve().parent / "programs" / "collect-parked.nra"
    expected = fixture.with_suffix(".expected").read_bytes()
    env = {key: value for key, value in os.environ.items()
           if not key.startswith("NEURA_")}
    env["NEURA_TIER3"] = "off"

    def run(*args, audit=False):
        target_env = env | ({"NEURA_VERIFY_VM_ROOTS": "1"} if audit else {})
        return subprocess.run([str(neura), *map(str, args)],
                              env=target_env, capture_output=True, timeout=60)

    with tempfile.TemporaryDirectory(prefix="neura-root-audit-") as dest:
        for name, compiler_options in (("optimized", []), ("unoptimized", ["--no-optimize"])):
            image = Path(dest) / f"{name}.nvr"
            built = run("build", *compiler_options, fixture, "-o", image)
            if built.returncode != 0:
                raise RuntimeError(built.stderr.decode())
            for tier in ("0", "1", "2"):
                flags = ("run", "--gpu=off", "--jit=off", f"--tier={tier}",
                         "--max-heap-cells", 9500, image)
                observed = run(*flags, audit=True)
                baseline = run(*flags)
                if observed.returncode or baseline.returncode or not (
                        observed.stdout == baseline.stdout == expected):
                    raise RuntimeError(f"{name} tier {tier}: forced collection output mismatch\n"
                                       f"{observed.stderr.decode()}\n{baseline.stderr.decode()}")
                epochs = re.findall(rb"VM root audit: roots=(\d+) survivors=(\d+) parked_frames=(\d+)",
                                    observed.stderr)
                if not any(int(roots) > 0 and int(survivors) > 0 and int(parked) > 0
                           for roots, survivors, parked in epochs):
                    raise RuntimeError(f"{name} tier {tier}: no audited collection with parked frames")
                if b"VM root audit:" in baseline.stderr:
                    raise RuntimeError("root audit was accidentally enabled by default")
                print(f"{name} tier {tier}: {len(epochs)} audited collections; "
                      f"peak parked frames {max(int(row[2]) for row in epochs)}")
        refused = run("run", "--gpu=off", "--tier=0", "--parallel-workers", 2, image, audit=True)
        if refused.returncode == 0 or b"requires a serial interpreter" not in refused.stderr:
            raise RuntimeError("audit was not refused for explicit multi-worker configuration")
        refused_jit = run("run", "--gpu=off", "--tier=2", "--jit=on", image, audit=True)
        if refused_jit.returncode == 0 or b"NEURA_VERIFY_VM_ROOTS requires --jit=off" not in refused_jit.stderr:
            raise RuntimeError("audit was not explicitly refused with native JIT requested")

        expired_fixture = fixture.parent.parent / "vm-root-audit-expired.nra"
        expired_image = Path(dest) / "expired.nvr"
        built = run("build", "--no-optimize", expired_fixture, "-o", expired_image)
        if built.returncode != 0:
            raise RuntimeError(built.stderr.decode())
        flags = ("run", "--gpu=off", "--jit=off", "--tier=0",
                 "--max-heap-cells", 512, expired_image)
        expired = run(*flags, audit=True)
        baseline = run(*flags)
        counts = re.findall(rb"expired_roots=(\d+)", expired.stderr)
        if (expired.returncode == 0 or expired.returncode != baseline.returncode
                or expired.stdout != baseline.stdout
                or b"trap: invalid reference handle" not in expired.stderr
                or b"trap: invalid reference handle" not in baseline.stderr
                or not any(int(count) > 0 for count in counts)):
            raise RuntimeError(f"expired alias was not audited as absent:\n{expired.stderr.decode()}")
        print(f"expired alias: {len(counts)} audited collections, "
              f"peak expired roots {max(map(int, counts))}; original invalid-reference trap preserved")


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit(f"Usage: {sys.argv[0]} PATH_TO_NEURA")
    main(Path(sys.argv[1]).resolve())
