#!/usr/bin/env python3
"""An interpolation whose holes have no format specification is the text of
its pieces joined (docs/lang/CoreLanguage.md, Interpolated strings).

Each program in interpolation-text/ prints what NAME.out holds, built with
and without optimization and run in tiers 0, 1 and 2 and with the native JIT
where it exists:
  * values.nra formats every scalar type at its edge values (floats with
    their shortest round-trip text, -0.0, NaN and the infinities), strings,
    nil and an overridden to_string, tuples, records, enums and a nested
    interpolation; values.out is what Std.Io.Console.vformat wrote for the
    same holes before interpolations were lowered to direct text;
  * order.nra prints when each hole is evaluated and when each object is
    turned into text: each hole once, in written order, before any object's
    to_string, as order.out recorded with vformat;
  * worker.nra and http-worker.nra interpolate in the worker of a parallel
    map, the second through the HTTP/1 head parser; pure.nra in a .Pure
    function;
  * references.nra holds class and interface references, which are never
    absent, optional references, scalars and strings, absent and present,
    and an enum, in main, in a .Pure function and in a parallel worker; an
    optional reference's object is turned into text after every hole is
    evaluated, as a reference's is.

Usage: interpolation-text.py <neura>
"""
import os
import pathlib
import subprocess
import sys
import tempfile
import unittest

NEURA = pathlib.Path(sys.argv[1]).resolve()
PROGRAMS = pathlib.Path(__file__).resolve().parent / 'interpolation-text'

# NEURA_TEST_TIMEOUT_SCALE comes from CMake (docs/ContinuousIntegration.md).
TIMEOUT = 120 * int(os.environ.get('NEURA_TEST_TIMEOUT_SCALE', '1'))
BASE_ENV = dict(os.environ) if os.name == 'nt' else {'PATH': '/usr/bin:/bin'}
TIERS = [['--tier=0'], ['--tier=1'], ['--tier=2'], ['--tier=2', '--jit=on' if os.name != 'nt' else '--jit=off']]
BUILDS = {'optimized': [], 'unoptimized': ['--no-optimize']}


def run(*arguments):
    return subprocess.run([str(NEURA), *map(str, arguments)], capture_output=True, encoding='utf-8',
                          timeout=TIMEOUT, env={**BASE_ENV, 'NEURA_GPU': 'off'})


class InterpolationTextTests(unittest.TestCase):
    def test_programs_print_what_the_formatter_wrote(self):
        with tempfile.TemporaryDirectory() as scratch:
            for source in sorted(PROGRAMS.glob('*.nra')):
                expected = source.with_suffix('.out').read_text(encoding='utf-8')
                for build, flags in BUILDS.items():
                    image = pathlib.Path(scratch) / f'{source.stem}-{build}.nvr'
                    built = run('build', *flags, source, '-o', image)
                    self.assertEqual(built.returncode, 0, f'{source.name} {build}:\n{built.stderr}')
                    for tier in TIERS:
                        with self.subTest(program=source.stem, build=build, tier=' '.join(tier)):
                            result = run('run', *tier, image)
                            self.assertEqual(result.returncode, 0, result.stderr)
                            self.assertEqual(result.stdout, expected)


if __name__ == '__main__':
    unittest.main(argv=sys.argv[:1])
