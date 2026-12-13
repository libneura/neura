#!/usr/bin/env python3
"""An artifact before NeuraIR 1.21 (docs/NirFormat.md, Revision 1.21).

legacy-classes/old-node.nir is NeuraIR 1.3, written by the 0.3.0 compiler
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
import re
import shutil
import struct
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

    def test_the_fixtures_are_released_minors_before_1_21(self):
        # 0.3.0 released NeuraIR 1.0 to 1.15 (docs/NirFormat.md, Released versions).
        for name in ('old-node.nir', 'old-a.nir', 'old-b.nir'):
            data = (PROGRAMS / name).read_bytes()
            self.assertEqual(int.from_bytes(data[4:6], 'little'), 1)
            self.assertLessEqual(int.from_bytes(data[6:8], 'little'), 15)

    def test_an_artifact_with_class_hooks_is_refused_before_its_lift(self):
        # hooks030.nir is NeuraIR 1.11, written by the 0.3.0 compiler, with class
        # types and a class hook, which 0.3.1 removed: the import is refused for
        # the hook before its class types are read as optionals.
        hooks = pathlib.Path(__file__).resolve().parents[1] / 'backend' / 'nir-versions' / 'hooks030.nir'
        shutil.copy(hooks, self.scratch / 'hooks030.nir')
        (self.scratch / 'hooked.nra').write_text(
            'import "hooks030.nir".Sessions as sessions;\n'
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

    def forge(self, token_reads_parameter=False):
        """forged.nra as a file before 1.21 (see its header): the load of each
        `spare` in `return spare;` becomes a nil of its class, and with
        `token_reads_parameter` the token of the `using` in `hold` loads the
        parameter `given` instead of the binding. Gives the images built with
        and without optimization, or the result of building the second."""
        source = (PROGRAMS / 'forged.nra').read_text(encoding='utf-8')
        written = self.scratch / 'forged.nir'
        result = run('emit-ir', 'forged.nra', '-o', written, cwd=self.scratch)
        self.assertEqual(result.returncode, 0, result.stderr)
        data = bytearray(written.read_bytes())
        lines = source.split('\n')

        def loads(line, column, length, type_name):
            # A Node: op u8, its Type (kind u8, name, symbol u32, no
            # arguments), its Span (file u32, then line, column, offset and
            # length as u64), then the symbol u32.
            name = type_name.encode()
            head = bytes([2, 7]) + struct.pack('<I', len(name)) + name
            found = []
            for match in re.finditer(re.escape(struct.pack('<QQ', line, column)), data):
                start = match.start() - (len(head) + 12)
                if start >= 0 and data[start:start + len(head)] == head and \
                        struct.unpack_from('<Q', data, match.start() + 24)[0] == length:
                    found.append((start, start + len(head) + 4 + 4 + 4 + 32))
            self.assertTrue(found, f'a load at {line}:{column}')
            return found

        def load(line, column, length, type_name):
            found = loads(line, column, length, type_name)
            self.assertEqual(len(found), 1, f'one load at {line}:{column}')
            return found[0]

        spares = 0
        for number, text in enumerate(lines, 1):
            if text.strip() == 'return spare;':
                type_name = re.search(r'new (\w+)\(\)', lines[number - 2]).group(1)
                node, symbol = load(number, text.index('spare') + 1, len('spare'), type_name)
                data[node] = 51  # nil, which names no symbol
                data[symbol:symbol + 4] = b'\xff' * 4
                spares += 1
        self.assertEqual(spares, 3)
        if token_reads_parameter:
            number = next(i for i, text in enumerate(lines, 1) if 'using (const source = given)' in text)
            # The first load at the acquisition's span reads the parameter;
            # the later ones read the binding, in its nil test.
            _, given = loads(number, lines[number - 1].index('given') + 1, len('given'), 'Resource')[0]
            _, token = load(number, lines[number - 1].index('using') + 1, len('using'), 'Resource')
            data[token:token + 4] = data[given:given + 4]
        # The last minor 0.3.0 released, before 1.21.
        data[6:8] = (15).to_bytes(2, 'little')
        forged = self.scratch / 'forged-old.nir'
        forged.write_bytes(bytes(data))
        if token_reads_parameter:
            return run('build', forged, '-o', self.scratch / 'forged.nvr', cwd=self.scratch)
        images = []
        for options in ([], ['--no-optimize']):
            image = self.scratch / ('forged' + ''.join(options) + '.nvr')
            result = run('build', *options, forged, '-o', image, cwd=self.scratch)
            self.assertEqual(result.returncode, 0, result.stderr)
            images.append(image)
        return images

    def test_a_nil_reaches_no_class_binding_in_a_forged_file(self):
        # What the release compiler printed for forged.nra with `return nil;`,
        # and the line of its nil-reference trap.
        cases = {
            ('using', 'yes'): ('acquire\nbody r\nclose\nend\n', None),
            ('using', 'no'): ('acquire\n', 69),
            ('for', 'yes'): ('walk\n1\n0\nend\n', None),
            ('for', 'no'): ('walk\n', 87),
            ('defer', 'yes'): ('later\nafter defer\ndeferred p\nend\n', None),
            ('defer', 'no'): ('later\nafter defer\n', 94),
            ('spawn', 'yes'): ('started\n3\nend\n', None),
            ('spawn', 'no'): ('started\n4\nend\n', None),
            ('match', 'yes'): ('probe p\nend\n', None),
            ('match', 'no'): ('other\nend\n', None),
        }
        for image in self.forge():
            for (construct, give), (expected, trap) in cases.items():
                for tier in TIERS:
                    with self.subTest(image=image.name, construct=construct, give=give, tier=tier):
                        result = run('run', *tier, image, '--', construct, give, cwd=self.scratch)
                        self.assertEqual(result.stdout, expected)
                        if trap is None:
                            self.assertEqual(result.returncode, 0, result.stderr)
                        else:
                            self.assertNotEqual(result.returncode, 0)
                            self.assertIn('trap: nil class reference', result.stderr)
                            self.assertIn(f'forged.nra:{trap}:', result.stderr)

    def test_a_using_token_that_reads_a_parameter_keeps_it_optional(self):
        # Only a local of the token's function keeps its class. A parameter
        # that kept it would take the absent value an override's caller
        # passes; kept optional, the token is no longer a read of a binding,
        # and the build refuses the resource as one its close may keep.
        result = self.forge(token_reads_parameter=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('error[E0475]', result.stderr)
        self.assertIn('forged.nra:79:5', result.stderr)

    def test_a_member_of_a_result_needs_a_test(self):
        result = run('check', 'member.nra', cwd=self.scratch)
        self.assertEqual(result.returncode, 1)
        self.assertIn('error[E0592]', result.stderr)
        self.assertIn('this has type Node?, which may be absent', result.stderr)
        self.assertIn('member.nra:5:', result.stderr)


if __name__ == '__main__':
    sys.argv = sys.argv[:1]
    unittest.main()
