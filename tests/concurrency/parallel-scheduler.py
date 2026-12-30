"""Run real compiled artifacts through the multicore scheduler and Trace v5."""
from pathlib import Path
import re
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

    # A quad append has already written three bytes when it reaches the
    # loop backedge. Check the remainder and version after append/remove.
    image = work / "append-runs.nvr"
    for opt in ([], ["--no-optimize"]):
        invoke("build", *opt, source / "parallel-append-runs.nra", "-o", image)
        ref = invoke("run", "--scheduler=reference", "--stats", image)
        assert ref.stdout == b"5 12345678901234567890----12345678901234567890----abcdefghijklmnopq\n"
        accounting = rb"stats: steps (\d+), peak heap cells (\d+), peak stack cells (\d+),"
        expected = re.search(accounting, ref.stderr)
        steps, _, stack = map(int, expected.groups())
        # A fieldless constant occupies the static region. Also trap
        # during initialization before any task can be dispatched.
        for limits, status in ((["--max-stack-cells", str(stack - 1)], 139), (["--max-heap-cells", "1"], 137)):
            trapped = invoke("run", "--scheduler=reference", "--stats", *limits, image, status=status)
            for flags in (["--record", trace], ["--tier=0", "--replay", trace]):
                result = invoke("run", *parallel, "--stats", *limits, *flags, image, status=status)
                assert result.stdout == trapped.stdout == b""
                assert re.search(accounting, trapped.stderr)[0] in result.stderr
        for workers in ("1", "4"):
            for limit, status in ((steps, 0), (steps // 2, 152)):
                opts = [*parallel, "--scheduler-workers", workers, "--stats", "--max-steps", str(limit)]
                for flags in ([], ["--record", trace], ["--tier=0", "--replay", trace]):
                    result = invoke("run", *opts, *flags, image, status=status)
                    assert result.stdout == (ref.stdout if status == 0 else b"")
                    assert f"stats: steps {limit},".encode() in result.stderr
                    if status:
                        assert b"step limit exceeded" in result.stderr
                    else:
                        assert expected[0] in result.stderr

    # A step that passes on a variable's value and changes the variable.
    # The channel loop also runs whole steps between two transfers at once.
    order = work / "exit-order.nvr"
    for opt in ([], ["--no-optimize"]):
        invoke("build", *opt, source / "parallel-exit-order.nra", "-o", order)
        expected = (source / "parallel-exit-order.expected").read_bytes()
        assert invoke("run", "--scheduler=reference", order).stdout == expected
        for mode in (parallel, [], ["--scheduler=auto"]):
            for workers in ("1", "4"):
                for tier in ([], ["--tier=0"]):
                    opts = [*mode, *tier, "--scheduler-workers", workers, "--stats"]
                    live = invoke("run", *opts, order)
                    assert (b"scheduler: auto, parallel" in live.stderr) == (mode != parallel and workers == "4")
                    for result in (live, invoke("run", *opts, "--record", trace, order),
                                   invoke("run", *opts, "--replay", trace, order)):
                        assert result.stdout == expected, (opts, result.stdout)

    scope = work / "scope.nvr"
    invoke("build", source / "parallel-scope.nra", "-o", scope)
    for workers in (1, 2, 8):
        result = invoke("run", *parallel, "--scheduler-workers", str(workers), "--max-tasks", "2", scope)
        assert result.stdout == b"0\nfalse\nfalse\n1\n1\n2\n2\n3\n3\n"

    # The reference trace cannot enforce v5 policy, and the multicore
    # scheduler uses the same pool for both ordinary tasks and map items.
    for flags in (["--trace-policy", "redacted", "--record", trace],
                  [*parallel, "--trace-events", trace], [*parallel, "--parallel-workers", "2"],
                  [*parallel, "--gc=concurrent"]):
        invoke("run", *flags, scope, status=1)

    detached = work / "many.nra"
    detached.write_text((programs / "detached.nra").read_text().replace("20000", "70000"))
    image = work / "many.nvr"
    invoke("build", detached, "-o", image)
    result = invoke("run", *parallel, "--scheduler-workers", "1", image)
    assert result.stdout.endswith(b"all finished\n")

    benchmarks = source.parent / "benchmarks"
    # The default and explicit auto choose once, before selecting the
    # recorder. Exercise native loop exits on a non-divisible quantum and
    # consume the same events using the block-at-a-time implementation.
    short = work / "compute.nra"
    short.write_text((benchmarks / "scheduler" / "spawn-compute.nra").read_text().replace("2000000", "10000"))
    compute = work / "compute.nvr"
    invoke("build", short, "-o", compute)
    reference = invoke("run", "--scheduler=reference", "--stats", compute)
    steps = re.search(rb"stats: steps (\d+)", reference.stderr).group(1)
    for mode in ([], ["--scheduler=auto"]):
        for workers in (1, 4):
            res = invoke("run", *mode, "--scheduler-workers", str(workers), "--stats",
                         "--task-quantum", "257", "--record", trace, compute)
            assert res.stdout == reference.stdout and b"stats: steps " + steps + b"," in res.stderr
            assert (b"scheduler: auto, parallel" in res.stderr) == (workers > 1)
            assert trace.read_bytes().startswith(b"NEURA_TRACE_V5") == (workers > 1)
            replay = invoke("run", "--tier=1", "--task-quantum", "257", "--replay", trace, compute)
            assert replay.stdout == reference.stdout
    for workers in (1, 4):
        for limit in (300000, 300001, 300002):
            opts = [*parallel, "--scheduler-workers", str(workers), "--max-steps", str(limit)]
            trapped = invoke("run", *opts, "--stats", "--record", trace, compute, status=152)
            assert f"stats: steps {limit},".encode() in trapped.stderr
            replay = invoke("run", "--max-steps", str(limit), "--tier=1", "--replay", trace, compute, status=152)
            assert b"step limit exceeded" in replay.stderr
    for flags in (["--gc=concurrent"], ["--max-tasks", "1"]):
        status = 0 if flags[0] == "--gc=concurrent" else 137
        res = invoke("run", "--stats", *flags, compute, status=status)
        assert b"scheduler: auto, parallel" not in res.stderr
    assert b"scheduler: auto, parallel" not in invoke("run", "--stats", scope).stderr

    # Each transfer crosses wrapper calls, a checked increment and a
    # conditional. The final branch leaves the observed path. Check both
    # sides of the rendezvous, including replay without lifted blocks.
    source_text = (benchmarks / "scheduler" / "rendezvous.nra").read_text()
    short.write_text(source_text.replace("100000", "1000"))
    channel = work / "channel.nvr"
    for opt in ([], ["--no-optimize"]):
        invoke("build", *opt, short, "-o", channel)
        for tail in ([], ["--", "round"]):
            ref = invoke("run", "--scheduler=reference", "--stats", channel, *tail)
            steps = re.search(rb"stats: steps (\d+)", ref.stderr).group(1)
            # Recording serializes commits. Run live workers as well, with
            # exactly enough credits and with a limit inside a hot path.
            for workers in ("2", "4"):
                opts = [*parallel, "--scheduler-workers", workers, "--stats", "--max-steps"]
                exact = invoke("run", *opts, steps.decode(), channel, *tail)
                assert exact.stdout == ref.stdout and b"stats: steps " + steps + b"," in exact.stderr
                limited = invoke("run", *opts, "16007", channel, *tail, status=152)
                assert b"stats: steps 16007," in limited.stderr
            for quantum in ("17", "1024"):
                opts = [*parallel, "--scheduler-workers", "1", "--task-quantum", quantum, "--stats"]
                live = invoke("run", *opts, "--record", trace, channel, *tail)
                replay = invoke("run", *opts, "--tier=0", "--replay", trace, channel, *tail)
                for result in (live, replay):
                    assert result.stdout == ref.stdout == b"499500\n"
                    assert b"stats: steps " + steps + b"," in result.stderr
            for limit in ("16001", "16007", "16017"):
                limited = [*opts, "--max-steps", limit]
                for flags in (["--record", trace], ["--tier=0", "--replay", trace]):
                    result = invoke("run", *limited, *flags, channel, *tail, status=152)
                    assert f"stats: steps {limit},".encode() in result.stderr

    # Force a checked addition to fail after the receive path is hot.
    # Neither the take nor any frame writes can commit twice on fallback.
    short.write_text(source_text.replace("100000", "1000").replace(
        "sum: int64 = 0", "sum: int64 = 9223372036854700000"))
    invoke("build", short, "-o", channel)
    opts = [*parallel, "--scheduler-workers", "1", "--stats"]
    slow = invoke("run", *opts, "--tier=0", channel, status=136)
    fast = invoke("run", *opts, channel, status=136)
    assert b"source arithmetic failure" in fast.stderr and fast.stderr == slow.stderr

    sha = work / "sha256.nvr"
    invoke("build", benchmarks / "sha256.nra", "-o", sha)
    for argument in ("1024", "bad-integer"):
        result = invoke("run", *parallel, sha, "--", argument)
        assert result.stdout == b"ok\n"
    for opt in ([], ["--no-optimize"]):
        mapped = work / "mapped.nvr"
        invoke("build", *opt, source / "parallel" / "map.nra", "-o", mapped)
        actual = invoke("run", *parallel, "--scheduler-workers", "4", mapped)
        assert actual.stdout == (source / "parallel" / "map.expected").read_bytes()

    primes = work / "primes.nvr"
    invoke("build", benchmarks / "concurrency" / "parallel-primes.nra", "-o", primes)
    for workers in (1, 4):
        result = invoke("run", *parallel, "--scheduler-workers", str(workers), primes)
        assert result.stdout == b"917\n"


with tempfile.TemporaryDirectory() as temp:
    verify(Path(temp))
