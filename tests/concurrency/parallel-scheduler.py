"""Run real compiled artifacts through the multicore scheduler and Trace v5."""
from pathlib import Path
import subprocess
import sys
import tempfile


neura = Path(sys.argv[1]).resolve()
source = Path(__file__).resolve().parent
parallel = ["--scheduler", "parallel"]


def invoke(*args, status=0):
    result = subprocess.run([neura, *args], capture_output=True, timeout=30)
    if result.returncode != status:
        raise RuntimeError(f"{args} returned {result.returncode}, expected {status}\n{result.stderr.decode()}")
    return result


def verify(work):
    trace = work / "record.trace"
    programs = source / "programs"
    for name in ("join-wait", "channel-order", "select-rotation", "collect-parked", "deadline",
                 "select-request-timer", "select-timer-default", "started-requests", "deadlock", "child-trap"):
        image = work / (name + ".nvr")
        invoke("build", programs / (name + ".nra"), "-o", image)
        status = {"deadlock": 134, "child-trap": 136}.get(name, 0)
        limits = ["--max-heap-cells", "9500"] if name == "collect-parked" else []
        for workers in (1, 8):
            recorded = invoke("run", *parallel, "--scheduler-workers", str(workers), *limits, "--virtual-time",
                              "--record", trace, image, status=status)
            if name == "deadlock":
                assert b"wait chain" in recorded.stderr and b"channel receive" in recorded.stderr
            elif name == "child-trap":
                assert recorded.stderr.count(b"spawned at") == 2
            elif name not in ("channel-order",):
                assert recorded.stdout == (programs / (name + ".expected")).read_bytes(), (name, recorded.stdout)
            replay = invoke("run", *parallel, "--scheduler-workers", "1", *limits, "--replay", trace,
                            image, status=status)
            assert replay.stdout == recorded.stdout, name

    detached = work / "many.nra"
    detached.write_text((programs / "detached.nra").read_text().replace("20000", "70000"))
    image = work / "many.nvr"
    invoke("build", detached, "-o", image)
    result = invoke("run", *parallel, "--scheduler-workers", "1", image)
    assert result.stdout.endswith(b"all finished\n")

    benchmarks = source.parent / "benchmarks"
    sha = work / "sha256.nvr"
    invoke("build", benchmarks / "sha256.nra", "-o", sha)
    for argument in ("1024", "bad-integer"):
        result = invoke("run", *parallel, sha, "--", argument)
        assert result.stdout == b"ok\n"
    primes = work / "primes.nvr"
    invoke("build", benchmarks / "concurrency" / "parallel-primes.nra", "-o", primes)
    for workers in (1, 4):
        result = invoke("run", *parallel, "--scheduler-workers", str(workers), primes)
        assert result.stdout == b"917\n"


with tempfile.TemporaryDirectory() as temp:
    verify(Path(temp))
