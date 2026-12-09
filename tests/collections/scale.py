#!/usr/bin/env python3
"""The built-in list and the hash collections scale linearly
(docs/lang/Collections.md, docs/lang/Stdlib.md section 9.6).

For each collection, a program builds COUNT elements and then does one of:
nothing, a lookup of every element, a for-each over all of them, or the
removal of every element. The steps an operation adds over building alone
(`--stats`) are measured at COUNT and at four times COUNT: their ratio must
stay near four, where a quadratic operation would give sixteen. Each
program's output, the sum it computes, is checked too. Step counts are a
property of the image, so the ratio does not depend on the machine.

Usage: scale.py <neura>
"""
import os
import pathlib
import subprocess
import sys
import tempfile
import unittest

NEURA = pathlib.Path(sys.argv[1]).resolve()
TIMEOUT = 120 * int(os.environ.get('NEURA_TEST_TIMEOUT_SCALE', '1'))
BASE_ENV = dict(os.environ) if os.name == 'nt' else {'PATH': '/usr/bin:/bin'}
SIZES = (2000, 8000)
# Linear growth gives 4; the bound leaves room for a table that doubles once
# more at the larger size, and stays far below a quadratic 16.
LIMIT = 5.0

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
                        ratio = added[1] / added[0]
                        self.assertLess(ratio, LIMIT, f'{kind} {operation}: {added}')
                with self.subTest(collection=kind, operation='build'):
                    built = [self.measure(scratch, f'{kind}-build', count, build, 0) for count in SIZES]
                    self.assertLess(built[1] / built[0], LIMIT, f'{kind} build: {built}')


if __name__ == '__main__':
    sys.argv = sys.argv[:1]
    unittest.main()
