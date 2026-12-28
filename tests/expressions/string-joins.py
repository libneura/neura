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
  * a non-string operand keeps its diagnostic;
  * the text of an integer that only a join uses is not built (NVR 1.21): the
    same text in every tier, for every width and both ends of it, operands in
    written order, one allocation, and none of it in a debug build.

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
    export let main = func(args: string[]) -> program.ExitCode {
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

# Every operand form, in a loop hot enough for every tier. `mix` walks the
# lengths of a number from one digit to its type's most.
NUMBERS = """import Std.Core.UInt16 as uint16s;
import Std.Core.UInt32 as uint32s;
import Std.Core.UInt64 as uint64s;
import Std.Core.UInt8 as uint8s;
import Std.Io.Console as console;
import Std.Program as program;

let calls = 0;

const next = func() -> int {
    calls += 1;
    return calls;
};

const narrow = func(a: int8, b: uint8, c: int16, d: uint16) -> string {
    return a.to_string() + "," + b.to_string() + "," + c.to_string() + "," + d.to_string();
};

const wide = func(e: int32, f: uint32, g: int64, h: uint64) -> string {
    return "é" + e.to_string() + f.to_string() + "/" + g.to_string() + h.to_string();
};

const pair = func(a: int64, b: uint32) -> string => a.to_string() + b.to_string();

// Short enough for a join of native code alone.
const signed8 = func(a: int8) -> string => "a" + a.to_string();
const unsigned8 = func(a: uint8) -> string => a.to_string() + "é";
const signed16 = func(a: int16, b: int16) -> string => a.to_string() + "," + b.to_string();
const unsigned16 = func(a: uint16, b: uint8) -> string => a.to_string() + b.to_string();
const signed32 = func(a: int32, s: string) -> string => s + a.to_string() + s;
const signed64 = func(a: int64, s: string) -> string => a.to_string() + s;

const many = func(a: int, s: string) -> string {
    return s + a.to_string() + s + s + s + s + a.to_string() + s + s + (a + 1).to_string() + "." + a.to_string();
};

const sum = func(seed: uint64, text: string) -> uint64 {
    let result = seed;
    for (let i = 0; i < text.byte_length; i += 1) {
        result = (result * 31 + (text.byte_at(i) as uint64)) % 4294967291;
    }
    return result;
};
""" + MAIN.replace('BODY', """        console.print_line(narrow(-128, 0, -32768, 0) + " " + narrow(127, 255, 32767, 65535));
        console.print_line(narrow(-1, 9, -10, 10) + " " + narrow(99, 100, 999, 1000));
        console.print_line(wide(-2147483648, 0, -9223372036854775808, 0));
        console.print_line(wide(2147483647, 4294967295, 9223372036854775807, 18446744073709551615));
        console.print_line(wide(0, 1, -1, 10000000000000000000));
        console.print_line(wide(-9, 10, 4294967295, 4294967296));
        console.print_line(wide(-10, 9, -4294967295, 999999999));
        console.print_line(pair(-4294967296, 1000000000));
        console.print_line(many(-7, "") + many(12, "ab"));
        let i = 5;
        console.print_line("a" + i.to_string() + (next() + next() * 10).to_string() + next().to_string());
        console.print_line(calls.to_string() + ":" + next().to_string() + ":" + calls.to_string() + ":" + next().to_string());
        // An argument asks for enough rounds to reach native code.
        last rounds = if (args.length == 0) 300 else 20000;
        let mix: uint64 = 1;
        let check: uint64 = 7;
        let empty = "";
        for (let k = 0; k < rounds; k += 1) {
            mix = uint64s.wrapping_add(uint64s.wrapping_mul(mix, 6364136223846793005), 1442695040888963407);
            last v = mix >> (k % 64);
            last v32 = (v & 4294967295) as uint32;
            last v16 = (v & 65535) as uint16;
            last v8 = (v & 255) as uint8;
            last s64 = uint64s.to_signed(v);
            last s32 = uint32s.to_signed(v32);
            check = sum(check, wide(s32, v32, s64, v));
            check = sum(check, narrow(uint8s.to_signed(v8), v8, uint16s.to_signed(v16), v16));
            check = sum(check, pair(s64, v32) + empty);
            check = sum(check, signed8(uint8s.to_signed(v8)));
            check = sum(check, unsigned8(v8));
            check = sum(check, signed16(uint16s.to_signed(v16), uint8s.to_signed(v8) as int16));
            check = sum(check, unsigned16(v16, v8));
            check = sum(check, signed32(s32, ""));
            check = sum(check, signed32(s32 / 1000, "0123456789"));
            check = sum(check, signed64(s32 as int64, "z"));
            check = sum(check, many(s32 / 2, "x"));
        }
        console.print_line(check.to_string());""")

NUMBERS_LINES = """-128,0,-32768,0 127,255,32767,65535
-1,9,-10,10 99,100,999,1000
é-21474836480/-92233720368547758080
é21474836474294967295/922337203685477580718446744073709551615
é01/-110000000000000000000
é-910/42949672954294967296
é-109/-4294967295999999999
-42949672961000000000
-7-7-6.-7ab12abababab12abab13.12
a5213
3:4:4:5
""".splitlines()

# As HEAP: the number is joined into the one block of 200 + 11 bytes, with no
# text of its own beside it.
NUMBER_HEAP = HEAP[:HEAP.index('        let text = grow(20);')] + """        let text = grow(20);
        let number = text.byte_length - 2147483647 - 201;
        console.print_line("start");
        let joined = text + number.to_string() + note("c");
        console.print_line(joined.byte_length.to_string());
        return program.ExitCode.Ok;
    };
);
"""

# Each round leaves a text of 2,000 bytes unreachable, and the join after it
# has to collect it. FIRST walks a number over the handles of those texts.
COLLECTED = """import Std.Io.Console as console;
import Std.Program as program;

const waste = func(text: string) -> int => (text + text).byte_length;
""" + MAIN.replace('BODY', """        let half = "0123456789";
        while (half.byte_length < 1000) {
            half += "0123456789";
        }
        let pad = "0123456789";
        while (pad.byte_length < 300) {
            pad += "0123456789";
        }
        let first = FIRST;
        for (let arg in args) {
            if (arg == "x") {
                first += 1;
            }
        }
        let kept = "";
        let total = 0;
        for (let k = 0; k < 40; k += 1) {
            total += waste(half);
            kept = pad + (k * 2 + first).to_string();
            total += kept.byte_length;
        }
        console.print_line(total.to_string());""")

TASKS = """import Std.Io.Console as console;
import Std.Program as program;

const part = func(k: int) -> string {
    last large: uint64 = 9223372036854775808 + (k as uint64);
    return k.to_string() + ":" + (k * 1000 - 3000).to_string() + (k as uint8).to_string() + ":é" + large.to_string();
};
""" + MAIN.replace('BODY', """        scope {
            let a = spawn part(0);
            let b = spawn part(1);
            let c = spawn part(200);
            console.print_line(a.join() + "|" + b.join() + "|" + c.join());
        }""")

NUMBER_TRAP = HEADER + """
const divide = func(a: int, b: int) -> int {
    console.print_line("divide");
    return a / b;
};
""" + MAIN.replace('BODY', """        let zero = args.length;
        console.print_line(note("a") + divide(6, 3).to_string() + divide(1, zero).to_string() + note("b"));""")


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

    def listing(self, scratch, image):
        listing = image.with_suffix('.nvra')
        result = run('disassemble', str(image), '-o', str(listing))
        self.assertEqual(result.returncode, 0, result.stderr)
        return listing.read_text(encoding='utf-8')

    def test_numbers_are_joined_without_a_text_of_their_own(self):
        with tempfile.TemporaryDirectory() as scratch:
            _, plain = self.build(scratch, 'plain', NUMBERS, '--no-optimize', '--no-source-map')
            _, image = self.build(scratch, 'numbers', NUMBERS, '--no-source-map')
            old, new = self.listing(scratch, plain), self.listing(scratch, image)
            self.assertNotIn('nvr 1.21 ', old)
            self.assertIn('nvr 1.21 ', new)
            self.assertLess(new.count(' scalar-text '), old.count(' scalar-text '))
            for rounds, tiers in (([], TIERS), (['many'], TIERS[2:])):
                expected = run('run', tiers[0][0], str(plain), '--', *rounds)
                self.assertEqual(expected.returncode, 0, expected.stderr)
                self.assertEqual(expected.stdout.splitlines()[:-1], NUMBERS_LINES)
                counts = set()
                for tier in tiers:
                    with self.subTest(rounds=rounds, tier=tier):
                        result = run('run', *tier, '--stats', str(image), '--', *rounds)
                        self.assertEqual(result.returncode, 0, result.stderr)
                        self.assertEqual(result.stdout, expected.stdout)
                        counts.add(steps(result.stderr))
                self.assertEqual(len(counts), 1, counts)

    def test_tasks_join_numbers_and_replay_in_every_tier(self):
        with tempfile.TemporaryDirectory() as scratch:
            _, image = self.build(scratch, 'tasks', TASKS)
            trace = pathlib.Path(scratch) / 'tasks.trace'
            expected = '|'.join(f'{k}:{k * 1000 - 3000}{k % 256}:é{(1 << 63) + k}' for k in (0, 1, 200)) + '\n'
            for scheduler in (['--scheduler=reference'], ['--scheduler=parallel', '--scheduler-workers=1'],
                              ['--scheduler=parallel', '--scheduler-workers=4']):
                for tier in TIERS:
                    with self.subTest(scheduler=scheduler, tier=tier):
                        recorded = run('run', *scheduler, *tier, '--record', str(trace), str(image))
                        self.assertEqual(recorded.returncode, 0, recorded.stderr)
                        self.assertEqual(recorded.stdout, expected)
                        for other in TIERS:
                            replayed = run('run', *scheduler, *other, '--replay', str(trace), str(image))
                            self.assertEqual(replayed.returncode, 0, replayed.stderr)
                            self.assertEqual(replayed.stdout, expected)

    def test_a_joined_number_takes_no_room(self):
        with tempfile.TemporaryDirectory() as scratch:
            _, image = self.build(scratch, 'room', NUMBER_HEAP)
            _, plain = self.build(scratch, 'room-plain', NUMBER_HEAP, '--no-optimize')
            peaks = {}
            for name, built in (('image', image), ('plain', plain)):
                for tier in TIERS:
                    with self.subTest(name=name, tier=tier):
                        result = run('run', *tier, '--stats', str(built))
                        self.assertEqual(result.returncode, 0, result.stderr)
                        self.assertEqual(result.stdout, 'start\neval c\n212\n')
                        line = next(line for line in result.stderr.splitlines() if line.startswith('stats: '))
                        peaks.setdefault(name, set()).add(line)
                self.assertEqual(len(peaks[name]), 1, peaks[name])

    def test_a_joined_number_keeps_no_text_alive(self):
        with tempfile.TemporaryDirectory() as scratch:
            # Every run has arguments of the same size, `count` of them an x.
            def fits(image, cells, count):
                result = run('run', '--tier=0', '--max-heap-cells', str(cells), str(image), '--',
                             *['x'] * count, *['y'] * (40 - count))
                self.assertIn(result.returncode, (0, 137), result.stderr)
                return result.returncode == 0

            low, high = 1000, 100000
            _, image = self.build(scratch, 'collected', COLLECTED.replace('FIRST', '-1000'))
            while high - low > 1:
                middle = (low + high) // 2
                low, high = (low, middle) if fits(image, middle, 0) else (middle, high)
            # Room for the text of one round, not for the join beside it.
            for first in range(0, 240, 40):
                _, image = self.build(scratch, 'collected', COLLECTED.replace('FIRST', str(first)))
                for count in range(40):
                    self.assertTrue(fits(image, high + 40, count), first + count)

    def test_operands_trap_in_written_order(self):
        with tempfile.TemporaryDirectory() as scratch:
            _, image = self.build(scratch, 'trap', NUMBER_TRAP)
            for tier in TIERS:
                with self.subTest(tier=tier):
                    result = run('run', *tier, str(image))
                    self.assertNotEqual(result.returncode, 0)
                    self.assertEqual(result.stdout, 'eval a\ndivide\ndivide\n')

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
