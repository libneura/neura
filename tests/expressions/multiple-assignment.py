#!/usr/bin/env python3
"""Multiple declarations and multiple assignment (docs/lang/CoreLanguage.md,
Multiple declarations and Multiple assignment) run alike everywhere.

Each NAME.nra in multiple-assignment/ has NAME.expected, its standard output,
and may have NAME.trap: text that the standard error of a run that fails
must hold. A program that traps prints, before the
trap, what its setters and value functions saw, so its output shows which
phase the trap ended: nothing stored after a trap in the places or the
values, the stores before it after a trap at a store. Each program is built
from source, without the optimizer, from a `.nir` module (with and without
the optimizer), and without names and a source map; the `.nir` images must
be the source images byte for byte. Each image runs twice, with the same
output, in tiers 0, 1 and 2, with the native JIT where there is one, and
with the tier check and eager tiering.

An accepted-NAME.expected is the output of tests/ui/bindings/accepted-
NAME.nra, the UI test that shows each form accepted, which runs here too.

NAME.single.nra is NAME.nra with its multiple assignment written one
assignment per statement: the two run alike, standard error included.

NAME.multiple.nra and NAME.tuple.nra are a multiple declaration and the same
names destructured in parentheses: built without a source map, their images
are byte for byte the same.

Usage: multiple-assignment.py <neura>
"""
import os
import pathlib
import subprocess
import sys
import tempfile
import unittest

NEURA = pathlib.Path(sys.argv[1]).resolve()
DIRECTORY = pathlib.Path(__file__).resolve().parent / 'multiple-assignment'
UI = pathlib.Path(__file__).resolve().parents[1] / 'ui' / 'bindings'

# NEURA_TEST_TIMEOUT_SCALE comes from CMake (docs/ContinuousIntegration.md).
TIMEOUT = 120 * int(os.environ.get('NEURA_TEST_TIMEOUT_SCALE', '1'))
BASE_ENV = dict(os.environ) if os.name == 'nt' else {'PATH': '/usr/bin:/bin'}
NATIVE_JIT = os.name != 'nt'
MODES = [(['--tier=0'], {}), (['--tier=1'], {}), (['--tier=2'], {}), (['--jit=off'], {}),
         *([(['--jit=on'], {})] if NATIVE_JIT else []),
         ([], {'NEURA_TIER3': 'interp', 'NEURA_TIER_EAGER': '1'}),
         (['--jit=on'] if NATIVE_JIT else ['--jit=off'],
          {'NEURA_TIER_CHECK': '2', 'NEURA_TIER_EAGER': '1', **({} if NATIVE_JIT else {'NEURA_TIER3': 'interp'})})]


def run(*arguments, env=None):
    return subprocess.run([str(NEURA), *map(str, arguments)], capture_output=True, encoding='utf-8',
                          timeout=TIMEOUT, env={**BASE_ENV, 'NEURA_GPU': 'off', **(env or {})})


class MultipleAssignmentTests(unittest.TestCase):
    def build(self, image, *arguments):
        result = run('build', *arguments, '-o', image)
        self.assertEqual(result.returncode, 0, result.stderr)
        return pathlib.Path(image).read_bytes()

    def test_programs_run_alike_in_every_build_and_tier(self):
        programs = sorted(DIRECTORY.glob('*.expected'))
        self.assertGreaterEqual(len(programs), 10)
        with tempfile.TemporaryDirectory() as scratch:
            scratch = pathlib.Path(scratch)
            for expected in programs:
                source = expected.with_suffix('.nra')
                if not source.exists():
                    source = UI / source.name
                stdout = expected.read_text(encoding='utf-8')
                trap_file = expected.with_suffix('.trap')
                trap = trap_file.read_text(encoding='utf-8').strip() if trap_file.exists() else ''
                module = scratch / (source.stem + '.nir')
                result = run('emit-ir', source, '-o', module)
                self.assertEqual(result.returncode, 0, result.stderr)
                images = {}
                for build, arguments in {'source': [source], 'unoptimized': ['--no-optimize', source],
                                         'nir': [module], 'nir-unoptimized': ['--no-optimize', module],
                                         'stripped': ['--no-source-map', source]}.items():
                    image = scratch / f'{source.stem}.{build}.nvr'
                    images[build] = self.build(image, *arguments)
                    for tier, env in MODES:
                        with self.subTest(program=source.name, build=build, tier=tier, env=env):
                            runs = [run('run', *tier, image, env=env) for _ in range(2)]
                            for result in runs:
                                self.assertEqual(result.stdout, stdout)
                                if trap:
                                    self.assertNotEqual(result.returncode, 0)
                                    self.assertIn(trap, result.stderr)
                                else:
                                    self.assertEqual(result.returncode, 0, result.stderr)
                            self.assertEqual(runs[0].stderr, runs[1].stderr)
                self.assertEqual(images['nir'], images['source'], source.name)
                self.assertEqual(images['nir-unoptimized'], images['unoptimized'], source.name)

    def test_a_multiple_assignment_runs_as_its_single_assignments_do(self):
        # NAME.single.nra is NAME.nra with its multiple assignment written one
        # assignment per statement: the two run alike, standard error and
        # status included, in every tier and under every task quantum.
        singles = sorted(DIRECTORY.glob('*.single.nra'))
        self.assertGreaterEqual(len(singles), 1)
        with tempfile.TemporaryDirectory() as scratch:
            scratch = pathlib.Path(scratch)
            for single in singles:
                multiple = single.with_name(single.name.replace('.single.', '.'))
                images = []
                for source in (multiple, single):
                    image = scratch / (source.stem + '.nvr')
                    self.build(image, source)
                    images.append(image)
                for tier, env in MODES:
                    for quantum in ([], ['--task-quantum', '1']):
                        with self.subTest(program=multiple.name, tier=tier, env=env, quantum=quantum):
                            results = [run('run', *tier, *quantum, image, env=env) for image in images]
                            self.assertEqual(results[0].stdout, results[1].stdout)
                            self.assertEqual(results[0].returncode, results[1].returncode)
                            stderr = [result.stderr.replace(image.name, 'program.nvr').replace(str(image.parent), '')
                                      for result, image in zip(results, images)]
                            self.assertEqual(stderr[0], stderr[1])

    def test_a_multiple_declaration_of_a_tuple_builds_the_destructuring_image(self):
        pairs = sorted(DIRECTORY.glob('*.multiple.nra'))
        self.assertGreaterEqual(len(pairs), 1)
        with tempfile.TemporaryDirectory() as scratch:
            for multiple in pairs:
                destructured = multiple.with_name(multiple.name.replace('.multiple.', '.tuple.'))
                with self.subTest(program=multiple.name):
                    images = [self.build(pathlib.Path(scratch) / (source.name + '.nvr'), '--no-source-map', source)
                              for source in (multiple, destructured)]
                    self.assertEqual(images[0], images[1])


if __name__ == '__main__':
    sys.argv = sys.argv[:1]
    unittest.main()
