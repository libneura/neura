#!/usr/bin/env python3
"""Private members (docs/lang/Polymorphism.md, "Private members"): a call that
names a member that is not exported runs that member, and dispatch by name
considers exported members only.

Each program in private-members/ prints the expected output in tiers 0, 1
and 2 with the native JIT off, and in tier 2 with it on where it exists,
built from source and from the `.nir` module `emit-ir` writes for it.
other-module.nra extends a class of old-base.nra, and uses-old.nra links
old-base.nir, which the compiler wrote from it before the rule:
the call semantics changed and the format did not, so the file still links,
its class's call runs its own member, and the current compiler writes the
same bytes for old-base.nra.

Usage: private-members.py <neura>
"""
import os
import pathlib
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

NEURA = pathlib.Path(sys.argv[1]).resolve()
PROGRAMS = pathlib.Path(__file__).resolve().parent / 'private-members'

# NEURA_TEST_TIMEOUT_SCALE comes from CMake (docs/ContinuousIntegration.md).
TIMEOUT = 120 * int(os.environ.get('NEURA_TEST_TIMEOUT_SCALE', '1'))
BASE_ENV = dict(os.environ) if os.name == 'nt' else {'PATH': '/usr/bin:/bin'}
TIERS = [['--tier=0', '--jit=off'], ['--tier=1', '--jit=off'], ['--tier=2', '--jit=off']]
if os.name != 'nt':
    TIERS.append(['--tier=2', '--jit=on'])

EXPECTED = {
    'classes': ('derived: run 1, own 2\n'
                'through Base: run 1\n'
                'other_run: 1\n'
                'exported: run 1, helper 3\n'
                'further: run 1, helper 4\n'
                'measured: size 10, small_size 1\n'),
    'constructor': 'init sees 1\nrun 1\n',
    'modules': 'module: run 1, own 2\n',
    'synchronized': 'after four adds: 5, own step 2\n',
    'hidden': 'circle of shape\nshape, base detail\nplain\n',
    'reflect': ('Derived:\n  helper private\n  helper private\n  run exported\n'
                'Derived run: 1\n'
                'Exported:\n  helper exported\n  helper private\n  run exported\n'
                'Exported helper: 3\nExported run: 1\n'),
    'uses-old': 'old base run 1\n',
    'other-module': 'other module run 1\n',
    'fields': ('before: base 1 derived 2\n'
               'after derived set: base 1 derived 100\n'
               'after base bump: base 11 derived 100\n'),
    'constants': 'base sees base 1, derived sees derived 2\n',
    'statics': 'base sees 11, derived sees 22\n',
}


def run(*arguments, cwd=None):
    return subprocess.run([str(NEURA), *map(str, arguments)], capture_output=True, encoding='utf-8',
                          timeout=TIMEOUT, cwd=cwd, env={**BASE_ENV, 'NEURA_GPU': 'off'})


class PrivateMemberTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(prefix='neura-private-')
        self.scratch = pathlib.Path(self.directory.name)
        for item in PROGRAMS.iterdir():
            shutil.copy(item, self.scratch / item.name)

    def tearDown(self):
        self.directory.cleanup()

    def build(self, source, image):
        result = run('build', source, '-o', image, cwd=self.scratch)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_programs_print_the_expected_output(self):
        for name, expected in EXPECTED.items():
            source = self.scratch / (name + '.nra')
            module = self.scratch / (name + '.nir')
            result = run('emit-ir', source, '-o', module, cwd=self.scratch)
            self.assertEqual(result.returncode, 0, result.stderr)
            images = {'source': self.scratch / (name + '.nvr'), 'nir': self.scratch / (name + '-nir.nvr')}
            self.build(source, images['source'])
            self.build(module, images['nir'])
            for origin, image in images.items():
                for tier in TIERS:
                    with self.subTest(program=name, origin=origin, tier=tier):
                        result = run('run', *tier, image, cwd=self.scratch)
                        self.assertEqual(result.returncode, 0, result.stderr)
                        self.assertEqual(result.stdout, expected)

    def test_old_module_keeps_its_bytes(self):
        # The fixture names its source as private-members/old-base.nra.
        written = self.scratch / 'written.nir'
        result = run('emit-ir', 'old-base.nra', '-o', written, cwd=self.scratch)
        self.assertEqual(result.returncode, 0, result.stderr)
        data = written.read_bytes()
        # The module names its source with forward slashes on every platform.
        path = (self.scratch / 'old-base.nra').resolve().as_posix().encode()
        named = b'private-members/old-base.nra'
        self.assertIn(path, data)
        data = data.replace(struct.pack('<I', len(path)) + path, struct.pack('<I', len(named)) + named)
        self.assertEqual(data, (PROGRAMS / 'old-base.nir').read_bytes())


if __name__ == '__main__':
    sys.argv = sys.argv[:1]
    unittest.main()
