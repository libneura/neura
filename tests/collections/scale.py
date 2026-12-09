#!/usr/bin/env python3
"""The built-in list and the hash collections scale linearly
(docs/lang/Collections.md, docs/lang/Stdlib.md section 9.6).

For each collection, a program builds COUNT elements and then does one of:
nothing, a lookup of every element, a for-each over all of them, or the
removal of every element. The steps an operation adds over building alone
(`--stats`) are measured at three sizes, n, 4n and 16n. Of the two
differences, A(4n) - A(n) and A(16n) - A(4n), a cost linear in the count
gives a ratio of exactly four whatever its constant part, n log n gives
4.63 at these sizes and a quadratic cost sixteen: the ratio must stay below
LIMIT. A hash table doubles at the same load at each size, since the sizes
differ by powers of two, so its growth is linear too, apart from the probes
each key takes. Each program's output,
the sum it computes, is checked too. Step counts are a property of the
image, so the ratio does not depend on the machine.

Usage: scale.py <neura>
"""
import math
import os
import pathlib
import subprocess
import sys
import tempfile
import unittest

NEURA = pathlib.Path(sys.argv[1]).resolve()
TIMEOUT = 120 * int(os.environ.get('NEURA_TEST_TIMEOUT_SCALE', '1'))
BASE_ENV = dict(os.environ) if os.name == 'nt' else {'PATH': '/usr/bin:/bin'}
SIZES = (1000, 4000, 16000)
# Linear growth gives 4 and n log n gives (16n log 16n - 4n log 4n) /
# (4n log 4n - n log n) = 4.63 for n = 1000: the bound lies between them.
# The list gives exactly 4.0 and iteration of Map and Set too; their lookups
# and removals give 4.25 to 4.36, since the probes a key takes differ from
# one table size to the next.
LIMIT = 4.45


def growth(counts):
    """The ratio of the two differences of counts at n, 4n and 16n."""
    first, second = counts[1] - counts[0], counts[2] - counts[1]
    return second / first if first > 0 else float('inf')

PROGRAM = """import Std.Io.Console as console;
import Std.Collections.Map as map;
import Std.Collections.Set as set;
import Std.Core.Optional as optional;
import Std.Program as program;

export let Main = module : program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let count = COUNT;
        let total = 0;
BODY
        console.print_line(total.to_string());
        return program.ExitCode.Ok;
    };
);
"""

BUILD = {
    'list': """        let items: List<int> = new;
        for (let i in 0 .. count) {
            items.append(i);
        }
""",
    'map': """        let items = map.create<int, int>();
        for (let i in 0 .. count) {
            items.set(i * 7919, i);
        }
""",
    'set': """        let items = set.create<int>();
        for (let i in 0 .. count) {
            items.add(i * 7919);
        }
""",
}

OPERATIONS = {
    'list': {
        'lookup': """        for (let i in 0 .. count) {
            total += items[i];
        }
""",
        'iterate': """        for (let item in items) {
            total += item;
        }
""",
        'remove': """        while (items.length > 0) {
            total += items[items.length - 1];
            items.remove_at(items.length - 1);
        }
""",
    },
    'map': {
        'lookup': """        for (let i in 0 .. count) {
            total += items.require(i * 7919);
        }
""",
        'iterate': """        for (let entry in items) {
            total += entry[1];
        }
""",
        'remove': """        for (let i in 0 .. count) {
            total += optional.value_or<int>(items.remove(i * 7919), 0);
        }
""",
    },
    'set': {
        'lookup': """        for (let i in 0 .. count) {
            if (items.contains(i * 7919)) {
                total += i;
            }
        }
""",
        'iterate': """        for (let item in items) {
            total += item / 7919;
        }
""",
        'remove': """        for (let i in 0 .. count) {
            if (items.remove(i * 7919)) {
                total += i;
            }
        }
""",
    },
}


def run(*arguments):
    return subprocess.run([str(NEURA), *arguments], capture_output=True, encoding='utf-8', timeout=TIMEOUT,
                          env={**BASE_ENV, 'NEURA_GPU': 'off'})


def steps(stats):
    line = next(line for line in stats.splitlines() if line.startswith('stats: '))
    return int(line.split('steps ')[1].split(',')[0])


class ScaleTests(unittest.TestCase):
    def measure(self, scratch, name, count, body, expected):
        source = pathlib.Path(scratch) / f'{name}-{count}.nra'
        source.write_text(PROGRAM.replace('COUNT', str(count)).replace('BODY', body.rstrip('\n')), encoding='utf-8')
        image = source.with_suffix('.nvr')
        built = run('build', str(source), '-o', str(image))
        self.assertEqual(built.returncode, 0, built.stderr)
        result = run('run', '--stats', str(image))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, f'{expected}\n', name)
        return steps(result.stderr)

    def test_operations_grow_linearly(self):
        with tempfile.TemporaryDirectory() as scratch:
            for kind, build in BUILD.items():
                for operation, body in OPERATIONS[kind].items():
                    with self.subTest(collection=kind, operation=operation):
                        added = []
                        for count in SIZES:
                            alone = self.measure(scratch, f'{kind}-build', count, build, 0)
                            both = self.measure(scratch, f'{kind}-{operation}', count, build + body,
                                                count * (count - 1) // 2)
                            added.append(both - alone)
                        self.assertGreater(added[0], 0)
                        self.assertLess(growth(added), LIMIT, f'{kind} {operation}: {added}')
                with self.subTest(collection=kind, operation='build'):
                    built = [self.measure(scratch, f'{kind}-build', count, build, 0) for count in SIZES]
                    self.assertLess(growth(built), LIMIT, f'{kind} build: {built}')

    def test_the_bound_separates_linear_from_n_log_n(self):
        # The bound is checked on exact cost models, so that a change of the
        # sizes cannot move it to where n log n passes.
        linear = [3 * n + 500 for n in SIZES]
        n_log_n = [n * math.log2(n) for n in SIZES]
        self.assertAlmostEqual(growth(linear), 4.0)
        self.assertLess(growth(linear), LIMIT)
        self.assertGreater(growth(n_log_n), LIMIT)


if __name__ == '__main__':
    sys.argv = sys.argv[:1]
    unittest.main()
