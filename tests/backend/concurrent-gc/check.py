#!/usr/bin/env python3
"""Differential execution of SDK images, including hard-limit and trap paths."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
TESTS = HERE.parents[1]
SUMMARY = re.compile(
    rb"tier: concurrent GC: started (\d+), adopted (\d+), reused (\d+), fallback (\d+), "
    rb"submitted (\d+) bytes, released (\d+) bytes, helper CPU (\d+) ns, cached (\d+)"
)

SWEEP = re.compile(
    rb"tier: concurrent sweep: submitted (\d+) pages, swept (\d+) pages, "
    rb"reclaimed (\d+) handles, credited (\d+) cells"
)


def sweep_stats(report):
    match = SWEEP.search(report)
    require(match, report)
    submitted, swept, handles, cells = map(int, match.groups())
    require(submitted == swept and cells >= handles and (not handles or swept), match.group())
    return dict(submitted_pages=submitted, swept_pages=swept, reclaimed_handles=handles, credited_cells=cells)


def environment():
    env = {k: v for k, v in os.environ.items()
           if not k.startswith(("NEURA_TIER", "NEURA_JIT", "NEURA_EXPERIMENT_", "NEURA_VERIFY_"))}
    env["NEURA_GPU"] = "off"
    # These programs are small: collections within a few hundred cells give
    # the collector its trace windows (RunLimits::soft_heap_window).
    env["NEURA_GC_WINDOW"] = "256"
    return env


def require(ok, detail):
    if not ok:
        raise RuntimeError(detail)


def build(compiler, src, image):
    subprocess.run([compiler, "build", src, "-o", image], env=environment(), check=True, timeout=60)


def outcome(result):
    # Exclude profiling and device notices, retaining complete traps, effects,
    # locations, steps, heap/stack peaks, scheduler and host counters.
    return result.returncode, result.stdout, [
        line for line in result.stderr.splitlines() if not line.startswith((b"tier:", b"gpu:"))
    ]


def main(compiler, runner, sdk):
    env = environment()
    reserve = dict(env, NEURA_EXPERIMENT_GC_RESERVE="1")
    with tempfile.TemporaryDirectory() as tmp:
        images = {}

        def image(path):
            if path not in images:
                images[path] = Path(tmp) / (Path(path).stem + ".nvr")
                build(compiler, TESTS / (path + ".nra"), images[path])
            return images[path]

        def run(path, mode, cells, args=(), options=(), env=env, before=()):
            command = [runner, "--stats", "--tier-stats", *before, "--gc=" + mode, "--tier=" + str(tier),
                       "--max-heap-cells", str(cells), *options, image(path), "--", *args]
            return subprocess.run(command, env=env, capture_output=True, timeout=30)

        def pair(path, cells, args=(), options=(), trap=None, expected=None, env=env):
            baseline = run(path, "serial", cells, args, options, env=env)
            require(not SUMMARY.search(baseline.stderr), baseline.stderr)
            if trap:
                require(baseline.returncode > 0 and trap in baseline.stderr, baseline.stderr)
            else:
                require(baseline.returncode == 0 and b"stats: steps " in baseline.stderr, baseline.stderr)
            if expected is not None:
                require(baseline.stdout == expected, baseline.stdout)
            result = run(path, "concurrent", cells, args, options, env=env)
            require(outcome(result) == outcome(baseline), (result.args, baseline.stderr, result.stderr))
            native = rb"steps in native code [1-9]"
            if path == retained and re.search(native, baseline.stderr) and cells == 7500:
                require(re.search(native, result.stderr), result.stderr)
            stats = SUMMARY.search(result.stderr)
            if path in (sweep, waiting):
                require(stats, result.stderr)
            if stats:
                started, adopted, reused, fallback, submitted, released, cpu, cached = map(int, stats.groups())
                require(adopted <= started and submitted == released, stats.group())
                pages = sweep_stats(result.stderr)
                if path in (sweep, waiting):
                    # Every dead object in this image has exactly two fields.
                    # Manually destroyed names must never be credited again.
                    require(pages["credited_cells"] == 3 * pages["reclaimed_handles"] and
                            pages["reclaimed_handles"] <= 32768 - 64 - 32, result.stderr)
                pauses = re.search(rb"collection pauses (\d+)", result.stderr)
                require(adopted + cached + fallback == (int(pauses[1]) if pauses else 0), result.stderr)
            return result

        def automatic(path, cells, promote, args=(), options=(), trap=None):
            promote = promote and not single
            baseline = run(path, "serial", cells, args, options)
            require(b"tier: GC auto:" not in baseline.stderr and not SUMMARY.search(baseline.stderr), baseline.stderr)
            if trap:
                require(baseline.returncode > 0 and trap in baseline.stderr, baseline.stderr)
            else:
                require(baseline.returncode == 0, baseline.stderr)
            for before in ((), ("--gc=concurrent",)):
                result = run(path, "auto", cells, args, options, before=before)
                require(outcome(result) == outcome(baseline), (result.args, baseline.stderr, result.stderr))
                label = b"serial 0, concurrent 1" if promote else b"serial 1, concurrent 0"
                require(b"tier: GC auto: " + label in result.stderr, result.stderr)
                stats = SUMMARY.search(result.stderr)
                require(bool(stats) == promote, result.stderr)
                if path == "backend/gc-journal/overwrite":
                    # Unallocated recursive library layouts must not put
                    # this flat workload on a barrier-emitting JIT variant.
                    native_size = rb"native programs (\d+) \((\d+) bytes of code"
                    require(re.findall(native_size, result.stderr) == re.findall(native_size, baseline.stderr),
                            result.stderr)
                if promote:
                    require(int(stats[1]) > 0, result.stderr)
                    pauses = re.search(rb"collection pauses (\d+)", result.stderr)
                    require(int(stats[2]) + int(stats[4]) + int(stats[8]) == int(pauses[1]), result.stderr)
                    sweep_stats(result.stderr)

        def beside_tasks(cells, trap=None):
            """Auto for an image with tasks that would promote a helper.

            Native programs run beside a scheduler with the serial collector
            only, so auto must keep that one exactly where they run.
            """
            path, args = "concurrency/programs/linked-work", ("long",)
            native = re.compile(rb"tier: native programs [1-9][^\n]*; entered [1-9][^\n]*")
            collections = re.compile(rb"collection pauses \d+")
            # Without tier 3, or without native code for it, there are none.
            for child in (env, dict(env, NEURA_TIER3="off"), dict(env, NEURA_JIT="off")):
                baseline = run(path, "serial", cells, args, env=child)
                require(trap in baseline.stderr if trap else baseline.returncode == 0, baseline.stderr)
                programs = native.findall(baseline.stderr)
                require(not programs or (tier and child is env), baseline.stderr)
                promote = not programs and not single
                for before in ((), ("--gc=concurrent",)):
                    result = run(path, "auto", cells, args, env=child, before=before)
                    require(outcome(result) == outcome(baseline), (result.args, baseline.stderr, result.stderr))
                    label = b"serial 0, concurrent 1" if promote else b"serial 1, concurrent 0"
                    require(b"tier: GC auto: " + label in result.stderr, result.stderr)
                    require(bool(SUMMARY.search(result.stderr)) == promote, result.stderr)
                    require(native.findall(result.stderr) == programs, (baseline.stderr, result.stderr))
                    if programs:
                        require(collections.findall(result.stderr) == collections.findall(baseline.stderr),
                                (baseline.stderr, result.stderr))
                # The explicit choice keeps its collector and its results.
                result = run(path, "concurrent", cells, args, env=child)
                require(outcome(result) == outcome(baseline) and SUMMARY.search(result.stderr) and
                        not native.search(result.stderr), result.stderr)

        def unflagged():
            """Without --gc a command has the serial collector: it makes no
            choice, starts no helper and tracks no write.

            Native code shows the last: with tracked writes it is longer, so
            its size has to be that of --gc=serial and not that of --gc=auto.
            """
            suite = TESTS / (retained + "-tests.nra")
            size = re.compile(rb"native programs [1-9]\d* \((\d+) bytes of code")
            for command, target, cells in (([compiler, "run"], image(retained), 7500),
                                           ([runner], image(retained), 7500),
                                           ([compiler, "test"], suite, 7500)):
                def under(*policy):
                    result = subprocess.run([*command, "--stats", "--tier-stats", *policy, "--tier=" + str(tier),
                                             "--max-heap-cells", str(cells), target],
                                            env=env, capture_output=True, timeout=30)
                    require(result.returncode == 0, (result.args, result.stdout, result.stderr))
                    return result

                serial, default = under("--gc=serial"), under()
                automatic_runs = under("--gc=auto"), under("--gc=concurrent", "--gc=auto")
                for result in (serial, default):
                    require(b"tier: GC auto:" not in result.stderr and not SUMMARY.search(result.stderr),
                            (result.args, result.stderr))
                for result in (default, *automatic_runs):
                    require(outcome(result) == outcome(serial), (result.args, serial.stderr, result.stderr))
                require(size.findall(default.stderr) == size.findall(serial.stderr), (serial.stderr, default.stderr))
                for result in automatic_runs:
                    promoted = b"serial 1, concurrent 0" if single else b"serial 0, concurrent 1"
                    require(b"tier: GC auto: " + promoted in result.stderr and
                            bool(SUMMARY.search(result.stderr)) != single, (result.args, result.stderr))
                    # A platform without native programs has no code to compare.
                    if size.search(serial.stderr) and not single:
                        require(size.findall(result.stderr) != size.findall(serial.stderr),
                                (serial.stderr, result.stderr))

        def minimum(path, args):
            low, high = 0, 16384
            while low + 1 < high:
                mid = (low + high) // 2
                result = run(path, "serial", mid, args)
                if result.returncode == 0:
                    high = mid
                else:
                    require(b"heap limit exceeded" in result.stderr, result.stderr)
                    low = mid
            pair(path, high, args)
            pair(path, low, args, trap=b"heap limit exceeded")
            return high

        retained = "backend/concurrent-gc/retained"
        sweep = "backend/concurrent-gc/sweep"
        waiting = "backend/concurrent-gc/sweep-wait"
        # An installed standalone compiler must produce the same executable
        # image as the dispatcher. Run that image through both collectors.
        direct = Path(compiler).with_name("neurac" + Path(compiler).suffix)
        compiled = Path(tmp) / "standalone.nvr"
        subprocess.run([direct, TESTS / (retained + ".nra"), "-o", compiled],
                       env=env, check=True, timeout=60)
        require(compiled.read_bytes() == image(retained).read_bytes(), "installed compiler image differs")
        images[retained] = compiled
        for tier in (0, 2):
            # A short native execution can fit inside one scheduler slice.
            # Keep its differential check, then use a longer window for the
            # repeated fresh trace and page-sweep witnesses on loaded hosts.
            result = pair(retained, 7500)
            stats = SUMMARY.search(result.stderr)
            require(stats and int(stats[1]) > 0, result.stderr)
            single = len(os.sched_getaffinity(0)) == 1 if hasattr(os, "sched_getaffinity") else os.cpu_count() == 1

            def witnessed(report):
                stats = SUMMARY.search(report)
                return stats and int(stats[2]) >= 2 and int(stats[3]) > 0 and sweep_stats(report)["reclaimed_handles"]

            print(f"tier {tier}", stats.group().decode())
            tight = minimum(retained, ())
            # The same image takes different paths as its retained graph grows.
            # Cover activation during a live native chain and a later trap.
            automatic(retained, tight, False)
            automatic(retained, 7500, True)
            # Write the only reference to a young node after automatic
            # promotion and a fallback with detached reclamation.
            automatic("backend/concurrent-gc/auto-aged", 80000, True)
            # Every entry a collection reaches survives it, in whatever order
            # it marks.
            pair("backend/programs/collector-mark-order", 100000)
            automatic("backend/programs/collector-mark-order", 100000, True)
            # Tier 0 leaves the helper time to mark this chain to its end.
            deep = pair("backend/concurrent-gc/deep", 1000000)
            print(f"tier {tier} deep", SUMMARY.search(deep.stderr).group().decode())
            automatic(sweep, 11556, True)
            automatic(sweep, 11555, True, trap=b"heap limit exceeded")
            unflagged()
            beside_tasks(9500)
            tight = minimum("concurrency/programs/linked-work", ("long",))
            beside_tasks(tight)
            beside_tasks(tight - 1, trap=b"heap limit exceeded")
            if tier:
                automatic(retained, 60000, True, ("large",))
                automatic(retained, 60000, True, ("large",), ("--max-steps", "1500000"),
                          trap=b"step limit exceeded")
            # Check both successful and trapping teardown at the final large
            # allocation. The same minimum must serve either collector.
            growth = pair(sweep, 11556, ("growth",))
            require(int(SUMMARY.search(growth.stderr)[1]) == 0, growth.stderr)
            cells = minimum(sweep, ())
            require(cells == 11556, cells)
            # Hard pressure must decide serially, even after earlier soft
            # adoptions and page credits in the *same* execution. Check the
            # exact boundary in both directions. A run that waits for the
            # helper gives busy hosts a second chance to exercise handoff.
            for delta in (0, -1):
                trap = b"heap limit exceeded" if delta else None
                report = pair(sweep, cells + delta, trap=trap).stderr
                if not single and not witnessed(report):
                    # Between two collections of the run above the helper has
                    # a millisecond or two, less than a busy host can
                    # take to schedule it. This program sleeps there instead.
                    # Its clock and pause add 67 cells to the live set.
                    report = pair(waiting, cells + 67 + delta, options=("--allow-clock",), trap=trap).stderr
                    require(witnessed(report), report)
                if trap:
                    require(b"allocation of 8193 cells" in report, report)
                print(f"tier {tier} sparse sweep {delta:+}", SUMMARY.search(report).group().decode(),
                      sweep_stats(report))
            soft = minimum("pointer/heap-limit", ("cache",))
            owned = minimum("pointer/heap-limit", ("owned",))
            require(owned > soft + 400, (soft, owned))

            text = pair("backend/concurrent-gc/detach", 400000, ("x",))
            released = SUMMARY.search(text.stderr)
            # Small text turnover alone must not start a helper.
            require(released and int(released[1]) == int(released[6]) == 0, text.stderr)
            aggregate = pair("backend/concurrent-gc/aggregate", 1500)
            require(int(SUMMARY.search(aggregate.stderr)[1]) > 0, aggregate.stderr)
            pair("backend/concurrent-gc/aggregate", 1500, ("stale",), trap=b"invalid reference handle")
            # Native field, element and append stores each have a write
            # barrier of their own. A store that a trace does not see ends
            # in an invalid handle. These limits leave room to adopt traces.
            for cells in (40000, 60000) if tier else (40000,):
                stores = pair("backend/concurrent-gc/barrier", cells, () if tier else ("short",))
                require(int(SUMMARY.search(stores.stderr)[1]) > 0, stores.stderr)
            if tier == 2:
                # Tier 3's interpreter keeps the same record for its stores.
                stores = pair("backend/concurrent-gc/barrier", 40000,
                              env=dict(env, NEURA_TIER3="interp", NEURA_TIER_EAGER="1"))
                require(int(SUMMARY.search(stores.stderr)[1]) > 0, stores.stderr)
            # Only native code appends in place, so tier 0 adds nothing here.
            for cells in (20000, 30000, 60000) if tier else ():
                appends = pair("backend/concurrent-gc/sparse-append", cells)
                require(int(SUMMARY.search(appends.stderr)[1]) > 0, appends.stderr)
            if tier == 2:
                # Tier 3's interpreter does too, with a record of its own.
                appends = pair("backend/concurrent-gc/sparse-append", 20000,
                               env=dict(env, NEURA_TIER3="interp", NEURA_TIER_EAGER="1"))
                require(int(SUMMARY.search(appends.stderr)[1]) > 0, appends.stderr)
            pair("backend/concurrent-object-mark/array-overwrite", 600)
            pair("backend/concurrent-object-mark/rolling-list", 600)
            for monitor in ("counter", "multiple"):
                path = "concurrency/monitors/" + monitor
                pair(path, 9500, options=("--task-quantum", "1"),
                     expected=(TESTS / (path + ".expected")).read_bytes())
            pair("backend/tier/region-gc", 2500, ("3000",))
            pair("backend/tier/pointer-storage", 4096)
            pair("backend/tier3/alloc", 6000)
            churn = pair("backend/gc-journal/overwrite", 2500, ("3000",), expected=b"journal 389376 2\n")
            automatic("backend/gc-journal/overwrite", 2500, False, ("3000",))
            small = SUMMARY.search(churn.stderr)
            require(small and int(small[1]) == 0, churn.stderr)
            pair("concurrency/parallel/shared", 16000)
            for name in ("collect-parked", "cancellation", "started-requests"):
                path = "concurrency/programs/" + name
                options = ("--allow-clock", "--virtual-time") if name == "started-requests" else ()
                pair(path, 9500, options=options, expected=(TESTS / (path + ".expected")).read_bytes())
            pair("concurrency/programs/collect-parked", 5000, trap=b"heap limit exceeded")
            pair("concurrency/schedules/sleeper", 9500, options=("--virtual-time",),
                 expected=b"slept 7200000000000 ns; the two timers fired in order: short long\n")

        # CPU-only --each takes a different entry path from a device fleet.
        # Neither fleet members nor tier verification should launch workers.
        lists = Path(tmp) / "members.txt"
        lists.write_bytes(b"\n\n")
        for options, child_env, expected in (
            (("--each", lists), env, b"stats: members 2, steps "),
            ((), dict(env, NEURA_TIER_CHECK="1"), b"stats: steps "),
        ):
            command = [runner, "--stats", "--tier-stats", "--max-heap-cells", "7500", *options]
            results = [subprocess.run([*command, "--gc=" + mode, image(retained)], env=child_env,
                                      capture_output=True, check=True, timeout=30)
                       for mode in ("serial", "concurrent")]
            require(outcome(results[0]) == outcome(results[1]) and expected in results[1].stderr and
                    b"tier: concurrent GC:" not in results[1].stderr, results[1].stderr)

        for child_env in (env, reserve):
            subprocess.run([sdk, image(retained), "test-handles"], env=child_env, check=True, timeout=30)
        control = subprocess.run([sdk, image(retained), "serial", "7500"], env=env, check=True,
                                 timeout=30, capture_output=True)
        trial = subprocess.run([sdk, image(retained), "concurrent", "7500"], env=reserve, check=True,
                               timeout=30, capture_output=True)
        require(control.stdout == trial.stdout and SUMMARY.search(trial.stderr) and
                control.stderr.splitlines()[-1] == trial.stderr.splitlines()[-1], trial.stderr)


if __name__ == "__main__":
    main(*sys.argv[1:])
