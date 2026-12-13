#!/usr/bin/env python3
"""Check opt-in shadow marking through real SDK-generated NVR and neura-run."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

SUMMARY = re.compile(rb"gc-object-shadow: epochs=(\d+) verified=(\d+) overlaps=(\d+)"
                     rb" before_images=(\d+) fallback=(\d+) task_overlaps=(\d+) suspended_roots=(\d+)")


def check(condition, detail):
    if not condition:
        raise RuntimeError(detail)


def machine_outcome(result):
    return (result.returncode, result.stdout,
            [line for line in result.stderr.splitlines() if not line.startswith(b"gc-object-shadow:")])


def main(compiler, runner):
    here = Path(__file__).parent
    env = {k: v for k, v in os.environ.items() if not k.startswith(("NEURA_TIER", "NEURA_EXPERIMENT_", "NEURA_VERIFY_"))}
    env["NEURA_GPU"] = "off"
    with tempfile.TemporaryDirectory() as tmp:
        base = Path(tmp)

        def build(fixture):
            image = base / (fixture + ".nvr")
            subprocess.run([compiler, "build", here / (fixture + ".nra"), "-o", image],
                           env=env, check=True, timeout=30)
            return image

        image = build("overwrite")

        def run(mode, image_path=image, cells="600", before=(), args=()):
            return subprocess.run([runner, "--stats", "--tier=0", "--jit=off",
                "--max-heap-cells", str(cells), "--gc=" + mode, *before, image_path, "--", *args],
                env=env, capture_output=True, timeout=15)

        mode = "verify-concurrent-object-mark"
        base_result = run("serial")
        check(base_result.returncode == 0 and not SUMMARY.search(base_result.stderr), base_result.stderr)
        result = run(mode)
        check(machine_outcome(result) == machine_outcome(base_result), result.stderr)
        proof = SUMMARY.search(result.stderr)
        check(proof, result.stderr)
        epochs, verified, overlap, copies, fallback, children, suspended = map(int, proof.groups())
        check(epochs == verified + 1 and overlap > 0 and copies >= overlap and fallback == 1, proof.group())

        # An oversized immutable startup collection exhausts the bounded
        # diagnostic representation before any epoch (normal execution still works).
        arguments = ["x"] * 17
        blocked = run(mode, args=arguments)
        check(machine_outcome(blocked) == machine_outcome(run("serial", args=arguments)), blocked.stderr)
        check(SUMMARY.search(blocked.stderr).groups() == (b"0", b"0", b"0", b"0", b"1", b"0", b"0"), blocked.stderr)

        low = run(mode, cells="1")
        check(low.returncode and machine_outcome(low) == machine_outcome(run("serial", cells="1")), low.stderr)
        tasks = build("tasks")
        task_options = ("--task-quantum", "7")
        task_base = run("serial", image_path=tasks, before=task_options)
        task_result = run(mode, image_path=tasks, before=task_options)
        check(task_base.returncode == 0 and machine_outcome(task_result) == machine_outcome(task_base), task_result.stderr)
        tasks_proof = SUMMARY.search(task_result.stderr)
        check(tasks_proof, task_result.stderr)
        te, tv, to, tc, tf, child, suspended = map(int, tasks_proof.groups())
        check(te == tv and to > 0 and tc >= to and tf == 0 and child > 0 and suspended > 0, tasks_proof.group())

        for name, diagnostic in (
            ("unsupported", b"unsupported state operation"), ("channels", b"unsupported scheduler operation"),
            ("alias", b"unsupported state operation"), ("soft", b"unsupported state operation"),
        ):
            subject = build(name)
            check(run("serial", image_path=subject).returncode == 0, name)
            refuses = run(mode, image_path=subject)
            check(refuses.returncode and diagnostic in refuses.stderr and not SUMMARY.search(refuses.stderr), refuses.stderr)

        trace = str(base / "serial.trace")
        check(run("serial", before=("--record", trace)).returncode == 0, "could not record control")
        for options, message in (
            (("--tier=2",), b"requires an isolated tier-0"),
            (("--jit=auto",), b"requires an isolated tier-0"),
            (("--runtime=auto",), b"one direct run"),
            (("--trace-events", str(base / "must-not-exist.json")), b"excludes task event tracing"),
            (("--record", str(base / "must-not-exist.trace")), b"not available while recording"),
            (("--replay", trace), b"not available while replaying"),
        ):
            refused = run(mode, before=options)
            check(refused.returncode and message in refused.stderr and not SUMMARY.search(refused.stderr), refused.stderr)
        check(not any((base / ("must-not-exist." + suffix)).exists() for suffix in ("trace", "json")),
              "unsupported mode wrote a trace")
        print(proof.group().decode())
        print(tasks_proof.group().decode())


if __name__ == "__main__":
    main(*sys.argv[1:])
