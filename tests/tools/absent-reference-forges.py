"""A forged artifact cannot make a never-absent value nil (docs/NirFormat.md,
Optional types).

The forges come from the backend test `writes_absent_reference_forges_for_the_cli`:
each moves a guarded projection of a present optional class reference to an
absent one, so that, unchecked, a nil would reach a function's result, a
field, a call's argument, a select's arm, an array's element, an enum's
payload, an `any`, a closure's capture, an owner passed on, or the store of
the defect's reproducer, directly or in an imported artifact (`main.nra` imports `lib.nir`).
Each is built optimized and with --no-optimize and run at tiers 0, 1 and 2 with
the JIT on and off: every run traps with the nil reference's reason at the
projection, before the output that follows it.

Usage: absent-reference-forges.py <neura> <neura_backend_tests> <source-dir>
"""

import os
from pathlib import Path
import subprocess
import sys
import tempfile

BUILDS = [[], ["--no-optimize"]]
# Windows has no JIT, and --jit=on is refused there.
JITS = ("off",) if os.name == "nt" else ("on", "off")
RUNS = [[f"--tier={tier}", f"--jit={jit}"] for tier in (0, 1, 2) for jit in JITS]


def main():
    neura, tests, source = sys.argv[1], sys.argv[2], sys.argv[3]
    failures = []
    runs = 0
    with tempfile.TemporaryDirectory() as scratch:
        scratch = Path(scratch)
        made = subprocess.run([tests, "nir", source, "writes_absent_reference_forges_for_the_cli"],
                              capture_output=True, text=True,
                              env={**os.environ, "NEURA_ABSENT_REFERENCE_FORGE_DIR": str(scratch)})
        listed = scratch / "forges.txt"
        if made.returncode != 0 or not listed.exists():
            sys.exit("the forges were not written:\n" + made.stdout + made.stderr)
        for line in listed.read_text(encoding="utf-8").splitlines():
            name, where, after = line.split(" ", 2)
            for build in BUILDS:
                image = scratch / "forged.nvr"
                built = subprocess.run([neura, "build", *build, scratch / name, "-o", image], capture_output=True,
                                       text=True, timeout=600)
                label = " ".join([name, *build])
                if built.returncode != 0:
                    failures.append(f"{label}: not built:\n{built.stderr}")
                    continue
                for options in RUNS:
                    runs += 1
                    ran = subprocess.run([neura, "run", *options, image], capture_output=True, text=True,
                                         timeout=600)
                    trapped = ran.returncode != 0 and "trap: nil class reference" in ran.stderr
                    if not trapped or f" at {where}:" not in ran.stderr or after in ran.stdout:
                        failures.append(f"{label} {' '.join(options)}: expected the nil reference trap at "
                                        f"{where} before '{after}' (status {ran.returncode}):\n"
                                        f"{ran.stdout}{ran.stderr}")
    if failures:
        sys.exit("\n".join(failures))
    print(f"{runs} runs of the forges, each trapping at its projection")


if __name__ == "__main__":
    main()
