"""Compile the original programs and replay fixed v1-v4 archives without host access.

Use --neura /path/to/neura; optionally --runner /path/to/neura-run to
exercise a separate standalone runtime with the same images.
"""
import argparse
from pathlib import Path
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
TESTS = HERE.parents[1]
# Each edit leaves a parseable file but breaks a distinct replay invariant.
CASES = [
    (1, "stdlib/console/programs/read-lines", b"[4096]", b"[4095]"),
    (2, "stdlib/dynamic-foreign/programs/upcalls",
     b'return "\\x01', b'return "\\x02'),
    (3, "concurrency/programs/channel-order", b"task 1 tick 1", b"task 1 tick 2"),
    (4, "stdlib/net/programs/started-tcp", b"cancellable started", b"cancellable"),
]


def check(directory, compiler, runner, version, name, old, new):
    program = TESTS / name
    archive = (HERE / program.name if version in (2, 3) else program).with_suffix(".trace")
    expected = program.with_suffix(".expected" if version == 3 else ".out").read_bytes()
    image = directory / program.with_suffix(".nvr").name
    subprocess.run([compiler, "build", program.with_suffix(".nra"), "-o", image],
                   cwd=directory, check=True, timeout=120)
    # Do not stage the native library. Its name is a recorded input, not a dependency.
    args = ["--", "./libmathops.so"] if version == 2 else []
    # The recorded scheduler settings must override conflicting CLI limits.
    limits = ["--task-quantum", "1", "--max-tasks", "1"] if version >= 3 else []
    original = archive.read_bytes()
    if original.splitlines()[0] != f"neura-trace {version}".encode() or old not in original:
        raise RuntimeError(f"unexpected archive: {archive}")
    changed = directory / f"changed-{version}.trace"
    changed.write_bytes(original.replace(old, new, 1))
    for trace in (archive, changed):
        result = subprocess.run([*runner, *limits, "--deny-all", "--replay", trace, image, *args],
                                cwd=directory, stdin=subprocess.DEVNULL,
                                capture_output=True, timeout=30)
        if trace == archive:
            ok = result.returncode == 0 and result.stdout == expected and not result.stderr
        else:
            ok = result.returncode == 1 and b"diverged:" in result.stderr
        if not ok:
            raise RuntimeError(f"{trace}: exit {result.returncode}, stdout {result.stdout!r}, "
                               f"stderr {result.stderr!r}")
    print(f"v{version}: {name}: matched original; rejected altered event")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--neura", required=True, type=Path)
    parser.add_argument("--runner", type=Path)
    options = parser.parse_args()
    compiler = options.neura.resolve()
    runner = [options.runner.resolve()] if options.runner else [compiler, "run"]
    with tempfile.TemporaryDirectory() as tmp:
        for case in CASES:
            check(Path(tmp), compiler, runner, *case)
