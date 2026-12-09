#!/usr/bin/env python3
"""The file prefix check and the use of the path are one resolution.

A program granted --allow-fs=pre reads pre/d/secret while this script swaps
pre/d between a directory and a link to a directory outside the prefix, for
a bounded number of swaps. The test passes when no read returns the text
outside. It is meant to stay deterministic in CI: a run without an escape
passes however the two interleave, and a run with one fails.

Usage: fs_prefix_race.py <neura>
"""
import os
import subprocess
import sys
import tempfile
import threading
from pathlib import Path

HERE = Path(__file__).resolve().parent
READS = 100000
SWAPS = 1000000


def main():
    neura = sys.argv[1]
    with tempfile.TemporaryDirectory(prefix="neura-fs-race-") as scratch:
        root = Path(scratch)
        (root / "pre" / "real").mkdir(parents=True)
        (root / "pre" / "real" / "secret").write_text("inside\n")
        (root / "outside").mkdir()
        (root / "outside" / "secret").write_text("OUTSIDE-SECRET\n")
        image = root / "race.nvr"
        subprocess.run([neura, "build", str(HERE / "race.nra"), "-o", str(image)], check=True)
        program = subprocess.Popen([neura, "run", "--deny-all", "--allow-fs=pre", str(image), "--", str(READS)],
                                   cwd=root, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        swaps = 0
        stop = threading.Event()

        def racer():
            nonlocal swaps
            real, d = root / "pre" / "real", root / "pre" / "d"
            while not stop.is_set() and swaps < SWAPS:
                for step in (lambda: os.rename(real, d), lambda: os.rename(d, real),
                             lambda: os.symlink("../outside", d), lambda: os.unlink(d)):
                    try:
                        step()
                    except OSError:
                        pass
                swaps += 1

        thread = threading.Thread(target=racer)
        thread.start()
        out, err = program.communicate(timeout=600)
        stop.set()
        thread.join()
        print(out, end="")
        print(err, end="", file=sys.stderr)
        print(f"{swaps} swap cycles")
        if "ESCAPED" in out:
            print("FAIL: a read reached a file outside the prefix")
            return 1
        if program.returncode != 0 or not out.startswith("inside "):
            print(f"FAIL: the program ended with status {program.returncode}")
            return 1
        if swaps == 0:
            print("FAIL: no swap ran while the program read")
            return 1
        return 0


if __name__ == "__main__":
    sys.exit(main())
