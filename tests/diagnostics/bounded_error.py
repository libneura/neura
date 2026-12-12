#!/usr/bin/env python3
"""Run `neura check` on one file and require that it fails with the given
diagnostic code and that no line of its standard error is longer than a
limit: a diagnostic never prints an unbounded type name.

Usage: bounded_error.py <neura> <file.nra> <code> [max-line-length]
"""
import os
import subprocess
import sys


def main():
    neura, source, code = sys.argv[1:4]
    limit = int(sys.argv[4]) if len(sys.argv) > 4 else 300
    env = dict(os.environ, NEURA_GPU="off")
    run = subprocess.run([neura, "check", "--color=never", source], capture_output=True, env=env)
    lines = run.stderr.decode("utf-8", "replace").splitlines()
    problems = []
    if run.returncode == 0:
        problems.append("neura check accepted the file")
    if not lines or f"error[{code}]" not in lines[0]:
        problems.append(f"the first line is not error[{code}]: {lines[0][:200] if lines else '(no output)'!r}")
    longest = max((len(line) for line in lines), default=0)
    if longest > limit:
        problems.append(f"a line of the diagnostic has {longest} characters, more than {limit}")
    for problem in problems:
        print(problem)
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
