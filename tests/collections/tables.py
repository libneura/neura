#!/usr/bin/env python3
"""Finite table diagnostics, module requirements and NeuraIR compatibility."""
import pathlib
import subprocess
import sys
import tempfile
import unittest


NEURA = pathlib.Path(sys.argv.pop(1)).resolve()


class TableTests(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory(prefix='neura-table-')
        self.addCleanup(scratch.cleanup)
        self.root = pathlib.Path(scratch.name)

    def neura(self, *args, error=None):
        result = subprocess.run([NEURA, *args], cwd=self.root, capture_output=True, text=True, timeout=120)
        if error is None:
            self.assertEqual(result.returncode, 0, result.stderr)
        else:
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(error, result.stderr)
        return result.stdout

    def test_diagnostics(self):
        flags = 'const Labels = table (true => 1, false => 2);\n'
        for source, diagnostic in [
            ('const Page = enum (Home, Part { id: int64 }, ListPart);\nconst Pages = table (Page.Part => "a");',
             '2:15: error[E0410]: non-exhaustive table, missing Page.Home, Page.ListPart'),
            ('const Labels = table (true => 1, true => 2, _ => 3);', '1:34: error[E0412]: duplicate table key'),
            ('const Labels = table (_ => 1, true => 2);', '1:23: error[E0412]: a wildcard table arm must be last'),
            ('const Labels = table<bool, int> (true => 1, false => 2, _ => 3);', '1:57: error[E0491]'),
            ('const Labels = table<string, int> (_ => 1);', '1:22: error[E0418]'),
            ('const Box = enum<T> (Value(T));\nconst Labels = table<Box<int>, int> (_ => 1);', '2:22: error[E0418]'),
            ('const Labels = table (_ => 1);', '1:23: error[E0419]'),
            ('const Labels = table (true => 1, false => false);', '1:43: error[E0403]'),
            ('let labels = table (true => 1, false => 2);\nlabels[true] = 3;', '2:1: error[E0402]'),
            (flags + 'last ok = Labels == Labels;', '2:11: error[E0413]'),
            (flags + 'for (let label in Labels) {}', '2:19: error[E0430]'),
            (flags + 'last value = Labels[1];', 'error[E0403]'),
            ('const choose = func -> int { last table = 3; return table; };', '1:35: error[E0284]'),
        ]:
            with self.subTest(source=source):
                (self.root / 'test.nra').write_text(source)
                self.neura('check', '--error-format=short', 'test.nra', error=diagnostic)

    def test_table_as_member_name(self):
        (self.root / 'member.nra').write_text(
            'let Rows = module (export let table = func -> int => 42;);\nlast answer = Rows.table();\n')
        self.neura('check', 'member.nra')

    def test_inline_limit(self):
        variants = ', '.join(f'Value{i}' for i in range(65))
        (self.root / 'large.nra').write_text(
            f'const Large = enum ({variants});\nconst Entries = table<Large, int> (_ => 1);\n')
        self.neura('build', 'large.nra', '-o', 'large.nvr', error='error[E0449]')

    def test_imported_contract(self):
        (self.root / 'catalog.nra').write_text('''let Catalog = module (
    export const Light = enum (Red, Yellow, Green);
    export const Labels: table<Light, string>;

    .Pure
    export const label = func(light: Light) -> string => Labels[light];
);
''')
        self.neura('emit-ir', 'catalog.nra', '-o', 'catalog.nir')
        module = (self.root / 'catalog.nir').read_bytes()
        self.assertEqual(int.from_bytes(module[6:8], 'little'), 25)
        (self.root / 'retagged.nir').write_bytes(module[:6] + bytes([24, 0]) + module[8:])
        self.neura('build', 'retagged.nir', '-o', 'bad.nvr', error='invalid type kind tag 16')
        for contract in ['Catalog', '"catalog.nir"']:
            with self.subTest(contract=contract):
                (self.root / 'labels.nra').write_text('import ' + contract + ''' as contract;
import Std.Io.Console as console;
import Std.Program as program;

const English = module:contract (
    export const Labels = table (Light.Green => "go", Light.Red => "stop", _ => "wait");
);

const Quiet = module:contract (
    export const Labels = table (_ => "-");
);

let App = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        console.print_line(English.label(English.Light.Red));
        console.print_line(English.label(English.Light.Yellow));
        console.print_line(English.label(English.Light.Green));
        console.print_line(Quiet.label(Quiet.Light.Green));
        return program.ExitCode.Ok;
    };
);
''')
                self.neura('build', 'labels.nra', '-o', 'labels.nvr')
                self.assertEqual(self.neura('run', 'labels.nvr'), 'stop\nwait\ngo\n-\n')


if __name__ == '__main__':
    unittest.main()
