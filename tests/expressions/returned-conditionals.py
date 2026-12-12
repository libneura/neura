#!/usr/bin/env python3
"""A returned or stored conditional (docs/lang/CoreLanguage.md, Conditional
expressions) runs as the same body written with a return or an assignment in
each arm.

Each program in returned-conditionals/ comes in two forms: NAME.ternary.nra
returns a conditional (NAME.return-if.nra writes it as `return if`, as at
the library's sites with postfix `?` in an arm and with arms that agree
through an interface), NAME.returns.nra writes an if with a return in each
arm; NAME.ternary.nra may instead store a conditional into a local or a
parameter, against NAME.returns.nra assigning in each arm of an if. In
tiers 0, 1 and 2 and with the native JIT where it exists:
  * both forms print the expected output and exit with status 0;
  * outside blocks with cleanups, both take the same steps, and the returned
    conditional uses no more frame slots than the written form (the
    converter returns from, or assigns in, each arm: no result slot);
  * inside `defer` and `using` blocks, the exit work runs once per call,
    innermost first, whichever arm is taken.

Usage: returned-conditionals.py <neura>
"""
import os
import pathlib
import re
import subprocess
import sys
import tempfile
import unittest

NEURA = pathlib.Path(sys.argv[1]).resolve()
PROGRAMS = pathlib.Path(__file__).resolve().parent / 'returned-conditionals'

# NEURA_TEST_TIMEOUT_SCALE comes from CMake (docs/ContinuousIntegration.md).
TIMEOUT = 120 * int(os.environ.get('NEURA_TEST_TIMEOUT_SCALE', '1'))
BASE_ENV = dict(os.environ) if os.name == 'nt' else {'PATH': '/usr/bin:/bin'}
TIERS = [['--tier=0'], ['--tier=1'], ['--tier=2'], ['--tier=2', '--jit=on' if os.name != 'nt' else '--jit=off']]

EXPECTED = {
    'chain': 'condition\na\n1\ncondition\nb\n2\ncondition\nc\n3\ncondition\nd\n4\ncondition\nd\n4\n',
    'deep': 'depth\n7\n',
    'values': 'negative\nzero\npositive 1\n2.5\n1.5\n4\n27\nPoint(x: 4, y: 5)\nPoint(x: 4, y: 0)\n3\n',
    'exits': ('yes\ndefer two\ndefer one\n1\n'
              'no\ndefer two\ndefer one\n2\n'
              'parse good\nclose inner\ninner defer\nclose outer\nouter defer\nok 6\n'
              'parse bad\nclose inner\ninner defer\nclose outer\nouter defer\nerror\n'
              'plain\nclose inner\ninner defer\nclose outer\nouter defer\nok 0\n'
              'yes\n3\nno\n0\n'),
    'sites': 'parse good\nok v1 5\nparse bad\nerror\nok v2\n4\n27\n',
    'stored': ('negative!\nzero!\nbig\npositive 7!\nstart\nagain\n5\nstart\n0\n'
               'high\nlow\n15\neven\neven\n0\n'),
}
# Programs whose returned conditionals leave a block with cleanups. Those
# keep the merge block, so only their output is compared.
CLEANUPS = {'exits'}


def run(*arguments):
    return subprocess.run([str(NEURA), *map(str, arguments)], capture_output=True, encoding='utf-8',
                          timeout=TIMEOUT, env={**BASE_ENV, 'NEURA_GPU': 'off'})


def stats(text):
    match = re.search(r'stats: steps (\d+), peak heap cells (\d+)', text)
    return (int(match.group(1)), int(match.group(2))) if match else None


class ReturnedConditionalTests(unittest.TestCase):
    def build(self, scratch, source):
        image = pathlib.Path(scratch) / (source.stem + '.nvr')
        result = run('build', source, '-o', image)
        self.assertEqual(result.returncode, 0, result.stderr)
        listing = pathlib.Path(scratch) / (source.stem + '.nvra')
        result = run('disassemble', image, '-o', listing)
        self.assertEqual(result.returncode, 0, result.stderr)
        frames = re.findall(r'^function \d+ .*?frame \[([^\]]*)\]', listing.read_text(encoding='utf-8'), re.M)
        return image, sum(len(frame.split()) for frame in frames)

    def test_both_forms_run_alike(self):
        with tempfile.TemporaryDirectory() as scratch:
            for name, expected in EXPECTED.items():
                conditional = PROGRAMS / (name + '.ternary.nra')
                if not conditional.exists():
                    conditional = PROGRAMS / (name + '.return-if.nra')
                ternary, ternary_slots = self.build(scratch, conditional)
                written, written_slots = self.build(scratch, PROGRAMS / (name + '.returns.nra'))
                if name not in CLEANUPS:
                    self.assertLessEqual(ternary_slots, written_slots, name)
                for tier in TIERS:
                    with self.subTest(program=name, tier=tier):
                        counts = []
                        for image in (ternary, written):
                            result = run('run', *tier, '--stats', image)
                            self.assertEqual(result.returncode, 0, result.stderr)
                            self.assertEqual(result.stdout, expected)
                            again = run('run', *tier, '--stats', image)
                            self.assertEqual((again.stdout, stats(again.stderr)), (result.stdout, stats(result.stderr)))
                            counts.append(stats(result.stderr))
                        if name not in CLEANUPS:
                            self.assertEqual(counts[0], counts[1])


if __name__ == '__main__':
    sys.argv = sys.argv[:1]
    unittest.main()
