#!/usr/bin/env python3
"""An artifact before NeuraIR 1.21 (docs/NirFormat.md, Revision 1.21).

legacy-classes/old-node.nir is NeuraIR 1.16, written by an older compiler
from old-node.nra when a class type could hold nil. A program that imports
it reads each of its class types as the optional: it passes nil for a
parameter of type Node, tests a result of type Node before reading a member
(E0592 when it does not), overrides a method that takes a Node, and an
absent value traps where the old code reads its member, as a nil reference
did. old-b.nir, written the same way, embeds old-a.nra, and a program that
imports both links the two before reading them as optionals. Each program
prints what the compiler that wrote the files printed for it, in tiers 0,
1 and 2 with the native JIT off, and in tier 2 with it on where it exists.

Usage: legacy-classes.py <neura>
"""
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
import unittest

NEURA = pathlib.Path(sys.argv[1]).resolve()
PROGRAMS = pathlib.Path(__file__).resolve().parent / 'legacy-classes'

# NEURA_TEST_TIMEOUT_SCALE comes from CMake (docs/ContinuousIntegration.md).
TIMEOUT = 120 * int(os.environ.get('NEURA_TEST_TIMEOUT_SCALE', '1'))
BASE_ENV = dict(os.environ) if os.name == 'nt' else {'PATH': '/usr/bin:/bin'}
TIERS = [['--tier=0', '--jit=off'], ['--tier=1', '--jit=off'], ['--tier=2', '--jit=off']]
if os.name != 'nt':
    TIERS.append(['--tier=2', '--jit=on'])

# What the compiler that wrote the .nir files printed for functions.nra and
# pair.nra, which it builds from the same files; overrides.nra writes Node?,
# which it does not parse.
EXPECTED = {
    'functions': ('-1\n1\nafter 2\ntrue\nfound 2\ntrue\nfalse\ntrue\n'
                  'true false\ntrue false true false\n1\n'),
    'overrides': 'next 5\ntrue\n1 2\n-10 101\n11\n3 true true\n',
    'pair': '8 -2\n3 -1\n',
}


def run(*arguments, cwd=None):
    return subprocess.run([str(NEURA), *map(str, arguments)], capture_output=True, encoding='utf-8',
                          timeout=TIMEOUT, cwd=cwd, env={**BASE_ENV, 'NEURA_GPU': 'off'})


class LegacyClassTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(prefix='neura-legacy-')
        self.scratch = pathlib.Path(self.directory.name)
        for item in PROGRAMS.iterdir():
            shutil.copy(item, self.scratch / item.name)

    def tearDown(self):
        self.directory.cleanup()

    def build(self, name):
        image = self.scratch / (name + '.nvr')
        result = run('build', name + '.nra', '-o', image, cwd=self.scratch)
        self.assertEqual(result.returncode, 0, result.stderr)
        return image

    def test_the_fixtures_are_before_1_21(self):
        for name in ('old-node.nir', 'old-a.nir', 'old-b.nir'):
            data = (PROGRAMS / name).read_bytes()
            self.assertEqual(int.from_bytes(data[4:6], 'little'), 1)
            self.assertLess(int.from_bytes(data[6:8], 'little'), 21)

    def test_an_artifact_with_class_hooks_is_refused_before_its_lift(self):
        # hooks-prerelease.nir is NeuraIR 1.16 with class types and a class hook,
        # which 0.3.1 removed: the import is refused for the hook before its
        # class types are read as optionals.
        hooks = pathlib.Path(__file__).resolve().parents[1] / 'backend' / 'nir-versions' / 'hooks-prerelease.nir'
        shutil.copy(hooks, self.scratch / 'hooks-prerelease.nir')
        (self.scratch / 'hooked.nra').write_text(
            'import "hooks-prerelease.nir".Sessions as sessions;\n'
            'import Std.Program as program;\n\n'
            'export let Main = module:program.Entry (\n'
            '    export override let main = func(args: string[]) -> program.ExitCode {\n'
            '        let session = new sessions.Session();\n'
            '        return if (session.id() == 1) program.ExitCode.Ok else program.ExitCode.Failure;\n'
            '    };\n'
            ');\n', encoding='utf-8')
        for command in (['check', 'hooked.nra'], ['build', 'hooked.nra', '-o', 'hooked.nvr']):
            with self.subTest(command=command[0]):
                result = run(*command, cwd=self.scratch)
                self.assertNotEqual(result.returncode, 0, result.stdout)
                self.assertIn('class hooks were removed in 0.3.1; rebuild the source without them', result.stderr)
        self.assertFalse((self.scratch / 'hooked.nvr').exists())

    def test_programs_print_the_expected_output(self):
        for name, expected in EXPECTED.items():
            image = self.build(name)
            for tier in TIERS:
                with self.subTest(program=name, tier=tier):
                    result = run('run', *tier, image, cwd=self.scratch)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(result.stdout, expected)

    def test_an_absent_node_traps_where_the_old_code_reads_it(self):
        image = self.build('absent')
        for tier in TIERS:
            with self.subTest(tier=tier):
                result = run('run', *tier, image, cwd=self.scratch)
                self.assertEqual(result.stdout, '3\n')
                self.assertNotEqual(result.returncode, 0)
                self.assertIn('trap: nil class reference', result.stderr)
                self.assertIn('old-node.nra:57:', result.stderr)

    def test_a_member_of_a_result_needs_a_test(self):
        result = run('check', 'member.nra', cwd=self.scratch)
        self.assertEqual(result.returncode, 1)
        self.assertIn('error[E0592]', result.stderr)
        self.assertIn('this has type Node?, which may be absent', result.stderr)
        self.assertIn('member.nra:5:', result.stderr)


if __name__ == '__main__':
    sys.argv = sys.argv[:1]
    unittest.main()
