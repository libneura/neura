#!/usr/bin/env python3
"""A string join tree is one join (docs/lang/CoreLanguage.md, String chains):
any nesting of string `+`, with or without parentheses,
evaluates every operand once, left to right, and then builds its result with
one allocation; `place += text` appends in place.

Checked in tiers 0, 1 and 2 and with the native JIT where it exists:
  * the order of every operand's effects, including getters, setters,
    receivers and indexes of a `+=` place, and the joined text;
  * a join whose operands fit only as one block completes under a heap
    limit, and an operand's effect runs before a heap trap;
  * the steps of a join do not grow with the length of its operands;
  * the IR: one `concat text`, folded adjacent constants, no `binary +`;
  * static constants joined with `+` fold, and a join with a
    non-constant operand stays an initializer;
  * a non-string operand keeps its diagnostic.

Usage: string-joins.py <neura>
"""
import os
import pathlib
import subprocess
import sys
import tempfile
import unittest

NEURA = pathlib.Path(sys.argv[1]).resolve()

# NEURA_TEST_TIMEOUT_SCALE comes from CMake (docs/ContinuousIntegration.md).
TIMEOUT = 120 * int(os.environ.get('NEURA_TEST_TIMEOUT_SCALE', '1'))
BASE_ENV = dict(os.environ) if os.name == 'nt' else {'PATH': '/usr/bin:/bin'}
TIERS = [['--tier=0'], ['--tier=1'], ['--tier=2'], ['--jit=on' if os.name != 'nt' else '--jit=off']]

HEADER = """import Std.Io.Console as console;
import Std.Program as program;

const note = func(text: string) -> string {
    console.print_line("eval " + text);
    return text;
};
"""

MAIN = """
export let Main = module : program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
BODY
        return program.ExitCode.Ok;
    };
);
"""

ORDER = HEADER + """
let Box = class (
    export let text: string = "t";
        | get: {
            console.print_line("get " + text);
            return text;
        };
        | set: {
            console.print_line("set " + value);
            text = value;
        };
);

let box: Box = new;

const pick = func() -> Box {
    console.print_line("receiver");
    return box;
};

const position = func() -> int {
    console.print_line("index");
    return 1;
};
""" + MAIN.replace('BODY', """        console.print_line(note("a") + note("b") + note("c"));
        console.print_line(note("a") + (note("b") + note("c")));
        console.print_line((note("a") + note("b")) + (note("c") + note("d")));
        console.print_line(note("a") + (note("b") + note("c")) + note("d"));
        console.print_line((note("a") + note("b")) + note("c"));
        console.print_line(note("a") + box.text + note("b"));
        let line = "l";
        line += note("p") + note("q");
        line += (note("r") + note("s"));
        console.print_line(line);
        pick().text += note("u") + box.text;
        console.print_line(box.text);
        let items = ["x", "y"];
        items[position()] += note("v") + note("w");
        console.print_line(items[0] + items[1]);""")

ORDER_OUTPUT = """eval a
eval b
eval c
abc
eval a
eval b
eval c
abc
eval a
eval b
eval c
eval d
abcd
eval a
eval b
eval c
eval d
abcd
eval a
eval b
eval c
abc
eval a
get t
eval b
atb
eval p
eval q
eval r
eval s
lpqrs
receiver
get t
eval u
get t
set tut
get tut
tut
index
eval v
eval w
xyvw
"""

# `text` is 200 bytes. The join of `text + text + note("c")` needs one block
# of 401 bytes after `note("c")` has run.
HEAP = HEADER + """
const grow = func(count: int) -> string {
    let text = "";
    let i = 0;
    while (i < count) {
        text += "0123456789";
        i += 1;
    }
    return text;
};
""" + MAIN.replace('BODY', """        let text = grow(20);
        console.print_line("start");
        let joined = text + text + note("c");
        console.print_line(joined.byte_length.to_string());""")

STEPS = """import Std.Io.Console as console;
import Std.Program as program;

const join = func(a: string, b: string) -> string => a + (b + a);
""" + MAIN.replace('BODY', """        console.print_line(if (join(LEFT, RIGHT) == "") "empty" else "joined");""")

IR = """const joined = func(a: string, b: string, c: string) -> string => (a + b) + ("x" + "y") + (c + "z");
const literal = func() -> string => "x" + "y";
"""

STATIC = """import Std.Io.Console as console;
import Std.Program as program;

let suffix = "s";

let Names = class (
    export static const prefix: string = "a";
    export static const plus: string = prefix + "x" + "y";
    export static const chain: string = prefix + "x" + "z";
    export static let dynamic: string = prefix + suffix;
);
""" + MAIN.replace('BODY', """        console.print_line(Names.plus);
        console.print_line(Names.chain);
        console.print_line(Names.dynamic);""")


def run(*arguments):
    return subprocess.run([str(NEURA), *arguments], capture_output=True, encoding='utf-8', timeout=TIMEOUT,
                          env={**BASE_ENV, 'NEURA_GPU': 'off'})


def steps(stats):
    line = next(line for line in stats.splitlines() if line.startswith('stats: '))
    return int(line.split('steps ')[1].split(',')[0])


class StringJoinTests(unittest.TestCase):
    def build(self, scratch, name, text, *options):
        source = pathlib.Path(scratch) / (name + '.nra')
        source.write_text(text, encoding='utf-8')
        image = pathlib.Path(scratch) / (name + '.nvr')
        result = run('build', *options, str(source), '-o', str(image))
        self.assertEqual(result.returncode, 0, result.stderr)
        return source, image

    def test_operands_run_once_in_written_order(self):
        with tempfile.TemporaryDirectory() as scratch:
            _, image = self.build(scratch, 'order', ORDER)
            for tier in TIERS:
                with self.subTest(tier=tier):
                    first = run('run', *tier, str(image))
                    self.assertEqual(first.returncode, 0, first.stderr)
                    self.assertEqual(first.stdout, ORDER_OUTPUT)
                    again = run('run', *tier, str(image))
                    self.assertEqual(again.stdout, first.stdout)

    def test_a_join_allocates_once_after_its_operands(self):
        with tempfile.TemporaryDirectory() as scratch:
            _, image = self.build(scratch, 'heap', HEAP)
            for tier in TIERS:
                with self.subTest(tier=tier):
                    # Room for the 401-byte result, but not for an
                    # intermediate 400-byte text beside it.
                    fits = run('run', *tier, '--max-heap-cells', '900', str(image))
                    self.assertEqual(fits.returncode, 0, fits.stderr)
                    self.assertEqual(fits.stdout, 'start\neval c\n401\n')
                    # Too little room for the result: every operand has run
                    # before the allocation traps. The image's constants are
                    # on the heap too, the unmatched-arm trap text among them.
                    short = run('run', *tier, '--max-heap-cells', '531', str(image))
                    self.assertNotEqual(short.returncode, 0)
                    self.assertEqual(short.stdout, 'start\neval c\n')
                    self.assertIn('heap limit exceeded', short.stderr)

    def test_steps_do_not_grow_with_the_operands(self):
        with tempfile.TemporaryDirectory() as scratch:
            counts = []
            for size in (10, 1000):
                text = '"' + 'a' * size + '"'
                _, image = self.build(scratch, f'steps{size}', STEPS.replace('LEFT', text).replace('RIGHT', text))
                for tier in TIERS:
                    with self.subTest(size=size, tier=tier):
                        result = run('run', *tier, '--stats', str(image))
                        self.assertEqual(result.returncode, 0, result.stderr)
                        self.assertEqual(result.stdout, 'joined\n')
                        counts.append(steps(result.stderr))
            self.assertEqual(len(set(counts)), 1, counts)

    def test_a_join_tree_is_one_concat_text(self):
        with tempfile.TemporaryDirectory() as scratch:
            source = pathlib.Path(scratch) / 'ir.nra'
            source.write_text(IR, encoding='utf-8')
            for options in ([], ['--no-optimize']):
                with self.subTest(options=options):
                    result = run('emit-ir', *options, str(source))
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertNotIn('binary "+"', result.stdout)
                    self.assertEqual(result.stdout.count('concat_text'), 1, result.stdout)
                    self.assertIn('string "xy" : string', result.stdout)
                    self.assertIn('string "z" : string', result.stdout)

    def test_constant_joins_fold_in_static_initialization(self):
        with tempfile.TemporaryDirectory() as scratch:
            _, image = self.build(scratch, 'static', STATIC, '--no-source-map')
            listing = pathlib.Path(scratch) / 'static.nvra'
            result = run('disassemble', str(image), '-o', str(listing))
            self.assertEqual(result.returncode, 0, result.stderr)
            text = listing.read_text(encoding='utf-8')
            self.assertIn('; "axy"', text)
            self.assertIn('; "axz"', text)
            # Only the join with a non-constant operand runs.
            self.assertEqual(text.count('concat-text'), 1, text)
            for tier in TIERS:
                with self.subTest(tier=tier):
                    result = run('run', *tier, str(image))
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(result.stdout, 'axy\naxz\nas\n')

    def test_a_non_string_operand_keeps_its_diagnostic(self):
        cases = [
            ('const f = func(a: string) -> string => a + 1;', 'E0403', ':1:44'),
            ('const f = func(a: string) -> string => a + "x" + 1;', 'E0403', ':1:50'),
            ('const f = func(a: string) -> string => a .. 1;', 'E1100', ':1:45'),
            ('const f = func(a: string) -> string { let s = a; s += 1; return s; };', 'E0403', ':1:55'),
        ]
        with tempfile.TemporaryDirectory() as scratch:
            for index, (text, code, where) in enumerate(cases):
                with self.subTest(source=text):
                    source = pathlib.Path(scratch) / f'reject{index}.nra'
                    source.write_text(text + '\n', encoding='utf-8')
                    result = run('check', str(source))
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn(f'error[{code}]', result.stderr)
                    self.assertIn(source.name + where, result.stderr)


if __name__ == '__main__':
    sys.argv = sys.argv[:1]
    unittest.main()
