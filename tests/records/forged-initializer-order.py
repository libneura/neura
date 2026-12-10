#!/usr/bin/env python3
"""A field read before construction assigns it, forged into a `.nir` artifact
(docs/Project.md, NeuraIR and optimization).

From source, an initializer that reads a field declared after it is E0593.
NeuraIR read from a file is not checked for initialization order: the
runtime's check is the artifact's protection. The test emits a header class
whose first initializer reads a component, rewrites that read in the `.nir`
file to read the last field, which no store has reached yet, and builds and
runs the result. Every build of the forged artifact, optimized and with
`--no-optimize`, traps with "read of an uninitialized field" at every tier;
the unmodified artifact runs.

Usage: forged-initializer-order.py <neura>
"""
import os
import pathlib
import re
import struct
import subprocess
import sys
import tempfile
import unittest

NEURA = pathlib.Path(sys.argv[1]).resolve()

# Line 5 column 25 is the read of `a` in the initializer of `x`.
SOURCE = '''import Std.Io.Console as console;
import Std.Program as program;

const C = class (export a: int) (
    export let x: int = a;
    export let y: int = 7;
    export let s: string = $"<{a}>";
);

let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let c = new C(3);
        console.print_line($"{c.x} {c.y} {c.s}");
        return program.ExitCode.Ok;
    };
);
'''
READ_LINE, READ_COLUMN = 5, 25

TRAP = 'trap: read of an uninitialized field: field 2 in function 2 block 1 at forged.nra:5:25'

TIERS = [['--tier=0'], ['--tier=1'], ['--tier=2'], ['--tier=2', '--jit=off']]
if os.name != 'nt':
    TIERS.append(['--tier=2', '--jit=on'])


def neura(*arguments, cwd):
    return subprocess.run([str(NEURA), *map(str, arguments)], capture_output=True, text=True, cwd=cwd,
                          timeout=300)


def field_symbol(listing, name):
    found = re.search(r'^\s*%(\d+) field "' + name + r'" .*owner=%\d+', listing, re.MULTILINE)
    if not found:
        raise AssertionError(f'no field {name} in the listing')
    return int(found.group(1))


def redirect_read(data, line, column, old, new):
    """Rewrite the symbol of the first node at line:column that names `old`.

    A node is `op`, `type`, then its span (file:u32, line:u64, column:u64,
    offset:u64, length:u64) and its symbol (u32), as in docs/NirFormat.md.
    """
    data = bytearray(data)
    key = struct.pack('<QQ', line, column)
    at = data.find(key)
    while at >= 0:
        symbol = at + 32
        if struct.unpack_from('<I', data, symbol)[0] == old:
            struct.pack_into('<I', data, symbol, new)
            return bytes(data)
        at = data.find(key, at + 1)
    raise AssertionError(f'no node at {line}:{column} reads %{old}')


class ForgedInitializerOrder(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.root = pathlib.Path(self.directory.name)
        (self.root / 'forged.nra').write_text(SOURCE)

    def tearDown(self):
        self.directory.cleanup()

    def test_a_forged_read_of_a_later_field_traps_at_every_tier(self):
        for emitted in ([], ['--no-optimize']):
            listing = neura('emit-ir', *emitted, 'forged.nra', cwd=self.root)
            self.assertEqual(listing.returncode, 0, listing.stderr)
            artifact = self.root / 'honest.nir'
            result = neura('emit-ir', *emitted, 'forged.nra', '-o', artifact, cwd=self.root)
            self.assertEqual(result.returncode, 0, result.stderr)
            forged = self.root / 'forged.nir'
            forged.write_bytes(redirect_read(artifact.read_bytes(), READ_LINE, READ_COLUMN,
                                             field_symbol(listing.stdout, 'a'), field_symbol(listing.stdout, 'y')))
            for built in ([], ['--no-optimize']):
                for name, expected in (('honest', None), ('forged', TRAP)):
                    image = self.root / f'{name}.nvr'
                    result = neura('build', *built, f'{name}.nir', '-o', image, cwd=self.root)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    for tier in TIERS:
                        with self.subTest(emitted=emitted, built=built, artifact=name, tier=tier):
                            run = neura('run', *tier, image, cwd=self.root)
                            if expected is None:
                                self.assertEqual((run.returncode, run.stdout, run.stderr), (0, '3 7 <3>\n', ''))
                            else:
                                self.assertEqual(run.returncode, 139, run.stderr)
                                self.assertEqual(run.stdout, '')
                                self.assertTrue(run.stderr.rstrip('\n').endswith(': ' + expected), run.stderr)


if __name__ == '__main__':
    unittest.main(argv=sys.argv[:1])
