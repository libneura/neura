"""`--stats` peak heap cells is a bound: a run completes in `--max-heap-cells <peak>`.

For each program, at tiers 0, 1 and 2 (and, for the parallel maps, with four
workers), the run is repeated with the heap limit set to the peak its own
statistics report. It must end the same way: the same status and standard output,
the same steps and a peak no higher. The peak is an upper bound, not the smallest limit: it includes garbage
no collection has reclaimed, so a run may complete in less, and a limit moves
the collections, so the second run's peak may be lower
(docs/runtime/NVM.md, "Heap"). A run that traps at an item's own limit still
traps, with the run's clamped message, when the limit is the peak. A parallel item runs in a heap of its own whose
budget is the limit less what the run holds; the peak counts it.
"""

import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

NEURA = Path(sys.argv[1]).resolve()
TESTS = Path(__file__).resolve().parent.parent
ENV = dict(os.environ, NEURA_GPU="off")

# (source, arguments, whether it has parallel items). The first has tasks,
# channels, a guard and a parallel map; the next four tasks, channels and
# timers; then a parallel map, items that trap, and two without tasks.
PROGRAMS = [
    ("backend/programs/inline-enums-tasks.nra", [], True),
    ("concurrency/programs/backpressure.nra", [], False),
    ("concurrency/programs/fan-out.nra", [], False),
    ("concurrency/programs/deadline.nra", [], False),
    ("concurrency/programs/worker-group.nra", [], False),
    ("concurrency/parallel/map.nra", [], True),
    ("concurrency/parallel/traps.nra", ["divide"], True),
    ("concurrency/parallel/traps.nra", ["heap"], True),
    # Two answers held at once, taken one after the other (each 65,537 cells):
    # the held cells pass the heap's peak, and the limit that bounds them is
    # the heap limit.
    ("stdlib/net/loopback/held-answers.nra", [], False),
    ("backend/programs/integers.nra", [], False),
    ("backend/programs/collections.nra", [], False),
]


def run(image, options, arguments):
    command = [str(NEURA), "run", *options, str(image)]
    if arguments:
        command += ["--", *arguments]
    return subprocess.run(command, capture_output=True, text=True, env=ENV)


def peak_of(result):
    found = re.search(r"peak heap cells (\d+)", result.stderr)
    if not found:
        sys.exit(f"no statistics\n{result.stderr}")
    return int(found.group(1))


failures = []
with TemporaryDirectory() as scratch:
    for index, (source, arguments, parallel) in enumerate(PROGRAMS):
        image = Path(scratch) / f"program-{index}.nvr"
        built = subprocess.run([str(NEURA), "build", str(TESTS / source), "-o", str(image)], capture_output=True,
                               text=True, env=ENV)
        if built.returncode != 0:
            sys.exit(f"{source}: {built.stderr}")
        label = " ".join([source, *arguments])
        for tier in ("0", "1", "2"):
            for workers in (("1", "4") if parallel else ("1",)):
                options = ["--allow-net", "--stats", f"--tier={tier}", "--parallel-workers", workers]
                first = run(image, options, arguments)
                peak = peak_of(first)
                second = run(image, [*options, "--max-heap-cells", str(peak)], arguments)
                where = f"{label} tier {tier} workers {workers} peak {peak}"
                steps = [re.search(r"steps (\d+)", result.stderr) for result in (first, second)]
                if ((first.returncode, first.stdout) != (second.returncode, second.stdout)
                        or not all(steps) or steps[0].group(1) != steps[1].group(1)
                        or peak_of(second) > peak):
                    failures.append(f"{where}: status {first.returncode} -> {second.returncode}\n"
                                    f"{second.stderr.strip()[-300:]}")
if failures:
    sys.exit("a run does not end the same way within its own reported peak:\n" + "\n".join(failures))
print(f"peak heap cells bound {len(PROGRAMS)} programs at tiers 0, 1, 2")
