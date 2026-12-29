#!/usr/bin/env python3
"""A large text copied out of a source that a collection may take meanwhile.

A slice or a decoded byte list of more than a pooled block may start a
collection at its allocation. The collection need not keep the source: the
copy is complete before anything is swept. Checked in
every tier and with both collectors, with characters of one to four bytes and
under heap limits that make nearly every copy collect:
  * slices of slices, two slices of one source, and slices of a decoded list;
  * a source that dies in the slice's own exit. The compiler keeps such a
    source in one more slot, so the test takes that slot out of the image:
    the slice then needs a heap for one of the two texts only, and its bytes
    are right although the source's block is gone when it is finished;
  * the least heap that suffices is the same in every tier, and one cell less
    is a trap that names the allocation.

Usage: collected-slices.py <neura>
"""
import os
import pathlib
import subprocess
import sys
import tempfile
import unittest

NEURA = pathlib.Path(sys.argv.pop(1)).resolve()
TIMEOUT = 120 * int(os.environ.get('NEURA_TEST_TIMEOUT_SCALE', '1'))
TIERS = [['--tier=0'], ['--tier=1'], ['--tier=2'], ['--jit=on' if os.name != 'nt' else '--jit=off']]
COLLECTORS = [['--gc=serial'], ['--gc=concurrent']]

# Every unit is 13 bytes and differs from its neighbours, so a copy from the
# wrong place, or out of a block that was reused, shows.
PROGRAM = """import Std.Core.Int32 as int32s;
import Std.Core.Result as result;
import Std.Io.Console as console;
import Std.Program as program;

const number = func(text: string) -> int => result.value_or<int32>(int32s.parse(text), 0);

const digits = "0123456789";

const make = func(units: int) -> string {
    let text = "";
    for (let i = 0; i < units; i++) {
        let tens = i / 10 % 10;
        let ones = i % 10;
        text += digits.slice(tens, tens + 1);
        text += digits.slice(ones, ones + 1);
        text += "aé€😀b";
    }
    return text;
};

const chain = func(units: int, rounds: int) {
    let text = make(units);
    for (let i = 0; i < rounds; i++) {
        text = text.slice(13, text.byte_length - 13);
        console.print_line(text);
    }
};

const pair = func(units: int, rounds: int) {
    for (let i = 0; i < rounds; i++) {
        let text = make(units);
        let left = text.slice(0, text.byte_length - 13);
        let right = text.slice(13, text.byte_length);
        text = left.slice(26, left.byte_length);
        console.print_line(left);
        console.print_line(right);
        console.print_line(text);
    }
};

const decode = func(units: int, rounds: int) {
    let source = make(units);
    let bytes: List<uint8> = new;
    for (let i = 0; i < source.byte_length; i++) {
        bytes.append(source.byte_at(i));
    }
    for (let i = 0; i < rounds; i++) {
        let (valid, text) = string.from_utf8(bytes);
        let part = text.slice(13, text.byte_length);
        console.println("{} {}", valid, part);
    }
    bytes.append(255);
    let (valid, text) = string.from_utf8(bytes);
    console.println("{} {}", valid, text.byte_length);
};

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        let units = number(args[1]);
        let rounds = number(args[2]);
        if (args[0] == "chain") {
            chain(units, rounds);
        } else if (args[0] == "pair") {
            pair(units, rounds);
        } else {
            decode(units, rounds);
        }
        return program.ExitCode.Ok;
    };
);
"""

DYING = """import Std.Core.Int32 as int32s;
import Std.Core.Result as result;
import Std.Io.Console as console;
import Std.Program as program;

const cut = func(source: string, spare: string, end: int, rounds: int) -> string {
    let text = source;
    let n = end;
    for (let i = 0; i < rounds; i++) {
        let old = text;
        text = spare;
        n = n - 13;
        text = old.slice(13, n);
        n = n - 13;
    }
    return text;
};

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        let doublings = result.value_or<int32>(int32s.parse(args[0]), 0);
        let text = "01aé€😀b98bé€😀a";
        for (let i = 0; i < doublings; i++) {
            text += text;
        }
        console.print_line(cut(text, "none", text.byte_length, 4));
        return program.ExitCode.Ok;
    };
);
"""

# The slice's exit and the one that moves its result back, as compiled and
# with no slot left that holds the source or the result of the last round.
SLICE = 'result 8 resume 5 assign [ 4 = slot:0:1 5 = lanes:2:2 7 = slot:0:4 ]'
SLICE_ALONE = 'result 8 resume 5 assign [ 4 = slot:0:1 5 = lanes:2:2 ]'
MOVE = 'assign [ 4 = slot:0:8 5 = lanes:2:1 ]'
MOVE_ALONE = 'assign [ 4 = slot:0:8 8 = slot:0:1 5 = lanes:2:1 ]'


def units(first, last):
    return ''.join(f'{index // 10 % 10}{index % 10}aé€😀b' for index in range(first, last))


class CollectedSlices(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        directory = tempfile.TemporaryDirectory()
        cls.addClassCleanup(directory.cleanup)
        cls.directory = pathlib.Path(directory.name)
        cls.image = cls.build('slices', PROGRAM)
        cls.kept = cls.build('dying', DYING)
        text = cls.directory / 'dying.nvra'
        cls.neura('disassemble', cls.kept, '-o', text)
        lines = text.read_text(encoding='utf-8')
        for before, after in ((SLICE, SLICE_ALONE), (MOVE, MOVE_ALONE)):
            assert lines.count(before) == 1, f'the compiled slice is not the one this test edits: {before}'
            lines = lines.replace(before, after)
        text.write_text(lines, encoding='utf-8')
        cls.dying = cls.directory / 'edited.nvr'
        cls.neura('assemble', text, '-o', cls.dying)

    @classmethod
    def neura(cls, *arguments):
        subprocess.run([NEURA, *arguments], check=True, timeout=TIMEOUT)

    @classmethod
    def build(cls, name, program):
        source = cls.directory / f'{name}.nra'
        source.write_text(program, encoding='utf-8')
        cls.neura('build', source, '-o', source.with_suffix('.nvr'))
        return source.with_suffix('.nvr')

    def run_image(self, image, arguments, cells, options):
        return subprocess.run([NEURA, 'run', '--max-steps', '1000000000', '--max-heap-cells', str(cells), *options,
                               image, '--', *map(str, arguments)], capture_output=True, timeout=TIMEOUT)

    def check_output(self, expected, image, arguments, cells):
        for tier in TIERS:
            for collector in COLLECTORS:
                with self.subTest(arguments, cells=cells, tier=tier, collector=collector):
                    result = self.run_image(image, arguments, cells, [*tier, *collector])
                    self.assertEqual(result.returncode, 0, result.stderr[-500:])
                    # Not assertEqual: its report of two such texts is large.
                    self.assertTrue(result.stdout.decode('utf-8', 'replace') == expected, 'the text differs')

    # Units of 13 bytes: about the largest pooled block of 2,048 bytes, and
    # above it.
    SIZES = [155, 156, 157, 158, 159, 1000, 4000]

    def check_sizes(self, name, rounds, texts, expected):
        for size in self.SIZES:
            # Room for `texts` of them and the program's own; and far more.
            for cells in (13 * size * texts + 3000, 100_000_000):
                self.check_output(expected(size), self.image, (name, size, rounds), cells)

    def test_slices_of_slices(self):
        self.check_sizes('chain', 12, 4, lambda size: ''.join(
            units(i, size - i) + '\n' for i in range(1, 13)))

    def test_two_slices_of_one_source(self):
        self.check_sizes('pair', 3, 9, lambda size: 3 * ''.join(
            text + '\n' for text in (units(0, size - 1), units(1, size), units(2, size - 1))))

    def test_slices_of_a_decoded_list(self):
        self.check_sizes('decode', 5, 6, lambda size: 5 * f'true {units(1, size)}\n' + 'false 0\n')

    def test_a_source_that_dies_at_the_slice(self):
        # The larger text has a block of its own that goes back to the system.
        for doublings in (8, 15):
            length = 26 << doublings
            whole = '01aé€😀b98bé€😀a' * (1 << doublings)
            expected = whole.encode()[4 * 13:-8 * 13 + 4 * 13].decode() + '\n'
            # The caller's text and one more. The unedited image needs a third.
            cells = length * 2 + 3000
            self.check_output(expected, self.dying, (doublings,), cells)
            for tier in TIERS:
                with self.subTest('kept', doublings=doublings, tier=tier):
                    refused = self.run_image(self.kept, (doublings,), cells, tier)
                    self.assertEqual(refused.returncode, 137)
                    self.assertRegex(refused.stderr.decode(), r'heap limit exceeded: allocation of \d+ cells')

    def test_the_least_heap(self):
        least = []
        for tier in TIERS:
            low, high = 6656, 6656 * 3
            while high - low > 1:
                middle = (low + high) // 2
                if self.run_image(self.dying, (8,), middle, tier).returncode == 0:
                    high = middle
                else:
                    low = middle
            refused = self.run_image(self.dying, (8,), low, tier)
            self.assertEqual(refused.returncode, 137)
            self.assertRegex(refused.stderr.decode(), r'heap limit exceeded: allocation of \d+ cells')
            least.append(high)
        self.assertEqual(least, [least[0]] * len(TIERS))
        self.assertLess(least[0], 6656 * 5 // 2)


if __name__ == '__main__':
    unittest.main()
