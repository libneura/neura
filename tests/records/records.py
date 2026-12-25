#!/usr/bin/env python3
"""Records, copies, properties and derivations across the NeuraIR boundary

A record compiled to a `.nir` module is imported by a program that constructs,
copies and compares it, with the same output as the program built from source;
the record's attributes survive the round trip.

Usage: records.py <neura>
"""
import itertools
import os
import pathlib
import re
import struct
import subprocess
import sys
import tempfile
import unittest

NEURA = pathlib.Path(sys.argv[1]).resolve()
# A forged run that takes no arm of a match and traps with reason 3.
NO_ARM = object()

LIBRARY = '''
export let Shapes = module (
    export const Point = record (x: int, y: int);
    export const Segment = record (start: Point, end: Point, label: string);
);
'''

APP = '''
import Std.Io.Console as console;
import Std.Program as program;
import {source} as shapes;

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {{
        let a = shapes.Point(1, 2);
        let segment = shapes.Segment(a, shapes.Point(3, 4), "s");
        let same = shapes.Segment(shapes.Point(1, 2), shapes.Point(3, 4), "s");
        console.print_line(segment.to_string());
        console.print_line(segment.hash_code().to_string());
        console.print_line((segment == same).to_string() + " " + (segment != same).to_string());
        let moved = with(segment) {{ label: "t", start: shapes.Point(0, 0) }};
        console.print_line(moved.to_string() + " " + (moved.end == segment.end).to_string());
        return program.ExitCode.Ok;
    }};
);
'''

EXPECTED = ('Shapes.Segment(start: Shapes.Point(x: 1, y: 2), end: Shapes.Point(x: 3, y: 4), label: s)\n'
            '{hash}\ntrue false\n'
            'Shapes.Segment(start: Shapes.Point(x: 0, y: 0), end: Shapes.Point(x: 3, y: 4), label: t) true\n')


def run(*arguments, cwd=None, env=None):
    return subprocess.run([str(NEURA), *arguments], capture_output=True, text=True, timeout=120, cwd=cwd,
                          env={'NEURA_GPU': 'off', 'PATH': '/usr/bin:/bin', **(env or {})})


def segment_hash():
    def combine(values):
        result = 1
        for value in values:
            result = (31 * result + value) % 2 ** 32
        return result
    text = 0
    for byte in b's':
        text = (31 * text + byte) % 2 ** 32
    return combine([combine([1, 2]), combine([3, 4]), text])



def nir_minor(name='nir_minor_version'):
    """A NeuraIR minor version constant of src/neura-ir/nir_format.hpp."""
    header = (pathlib.Path(__file__).resolve().parents[2] / 'src' / 'neura-ir' / 'nir_format.hpp').read_text()
    constants = dict(re.findall(r'constexpr std::uint16_t (\w+) = (\w+);', header))
    value = constants[name]
    while not value.isdigit():
        value = constants[value]
    return int(value)


def newest_nir_minor():
    """The newest NeuraIR minor version this reader accepts."""
    return nir_minor()


def development_nir_minor():
    """The version a writer rounds the 0.3.1 development revisions 1.16 to 1.23 up to: 1.24, the
    revision of `char` (docs/NirFormat.md, Released versions). A program without compile-time
    features is written as it, not as the newest minor."""
    return nir_minor('nir_char_minor')

class RecordBoundaryTests(unittest.TestCase):
    def setUp(self):
        self.scratch = tempfile.TemporaryDirectory()
        self.directory = pathlib.Path(self.scratch.name)
        (self.directory / 'shapes.nra').write_text(LIBRARY)
        result = run('emit-ir', 'shapes.nra', '-o', 'shapes.nir', cwd=self.directory)
        self.assertEqual(result.returncode, 0, result.stderr)

    def tearDown(self):
        self.scratch.cleanup()

    def build_and_run(self, *sources):
        result = run('build', *sources, '-o', 'app.nvr', cwd=self.directory)
        self.assertEqual(result.returncode, 0, result.stderr)
        result = run('run', 'app.nvr', cwd=self.directory)
        self.assertEqual(result.returncode, 0, result.stderr)
        return result.stdout

    def test_the_decompiler_names_records_accessors_and_derivations(self):
        # With names, a record is the generated comparison its `==` calls
        # and no layout (it is a value, a tag and words, not an object), a
        # getter a method, and a derived module's functions carry its name;
        # nothing claims the `record` or `derive` spelling. Without names
        # none is shown.
        (self.directory / 'decompiled.nra').write_text('''
import Std.Io.Console as console;
import Std.Encoding.Json as json;
import Std.Program as program;
import * from Std.Core.Result;

let Named = interface (
    let name: string;
        | get;
);
const User = record (id: int64, name: string) implements Named;
let Badge = class implements Named (
    export let name: string = "badge";
        | get: "badge " + name;
);
let UserJson = derive json.Codec<User>;

const show = func<T: Named>(item: T) {
    console.print_line(item.name);
};

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        show(User(1 as int64, "ada"));
        show(new Badge());
        console.print_line((User(2 as int64, "bo") == User(2 as int64, "bo")).to_string());
        match (UserJson.encode(User(2 as int64, "bo"))) {
            Result.Ok(text) => { console.print_line(text); },
            Result.Err(_) => { return program.ExitCode.Failure; },
        }
        return program.ExitCode.Ok;
    };
);
''')
        self.assertEqual(self.build_and_run('decompiled.nra'), 'ada\nbadge badge\ntrue\n{"id":2,"name":"bo"}\n')
        named = run('decompile', 'app.nvr', cwd=self.directory)
        self.assertEqual(named.returncode, 0, named.stderr)
        for text in ('// provenance: record ==\n', '// provenance: User.$get_name\n', '// provenance: show<User>\n',
                     '// provenance: Badge.$get_name\n', '// provenance: UserJson.encode\n'):
            self.assertIn(text, named.stdout)
        self.assertNotRegex(named.stdout, r'// provenance: User(\.init|\.equals)?\n')
        # The record's structure is metadata of the image (its RECD
        # descriptors), shown as such with or without provenance; no other
        # line shows a source construct.
        descriptor = 'record R0 User (id: int64, name: text)  [descriptors]\n'
        self.assertIn(descriptor, named.stdout)
        for line in named.stdout.splitlines():
            if line.endswith('[descriptors]'):
                continue
            code = re.sub(r'"(?:\\.|[^"\\])*"', '""', line.split('//', 1)[0])
            self.assertNotRegex(code, r'\b(record|derive)\b|\bnew with\b', line)
        bare = run('decompile', '--no-provenance', 'app.nvr', cwd=self.directory)
        self.assertEqual(bare.returncode, 0, bare.stderr)
        self.assertIn(descriptor, bare.stdout)
        undescribed = '\n'.join(line for line in bare.stdout.splitlines() if not line.endswith('[descriptors]'))
        self.assertNotRegex(undescribed, r'User|Badge|UserJson|\$get_')

    def test_a_record_from_a_nir_module_behaves_as_from_source(self):
        expected = EXPECTED.format(hash=segment_hash())
        (self.directory / 'app.nra').write_text(APP.format(source='"shapes.nir".Shapes'))
        self.assertEqual(self.build_and_run('app.nra'), expected)
        (self.directory / 'app.nra').write_text(APP.format(source='Shapes'))
        self.assertEqual(self.build_and_run('app.nra', 'shapes.nra'), expected)

    def test_named_payload_schema_round_trip_and_rejections(self):
        library = self.directory / 'palette.nra'
        library.write_text("""let Palette = module (
            export const Color = enum (None, Rgb { red: int, blue: int });
        );""")
        module = self.directory / 'palette.nir'
        result = run('emit-ir', library, '-o', module, cwd=self.directory)
        self.assertEqual(result.returncode, 0, result.stderr)
        data = module.read_bytes()
        self.assertEqual(data[6:8], bytes([13, 0]))
        marker = data.rindex(b'PNAM')
        head, table = data[:marker], data[marker:]
        entry = table[8:]
        self.assertEqual(struct.unpack_from('<I', table, 4)[0], 1)
        legacy = self.directory / 'legacy.nir'
        legacy.write_bytes(head)
        self.assertEqual(run('emit-ir', legacy, cwd=self.directory).returncode, 0)

        app = self.directory / 'app.nra'
        app_text = """import {source} as palette;
import Std.Io.Console as console;
import Std.Program as program;
let Main = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {{
        let color = palette.Color.Rgb {{ blue: 4, red: 3 }};
        let red = match (color) {{ palette.Color.None => 0, palette.Color.Rgb {{ blue: _, red: value }} => value, }};
        console.print_line(color.to_string());
        return if (red == 3) program.ExitCode.Ok else program.ExitCode.Failure;
    }};
);"""
        app.write_text(app_text.format(source='"palette.nir".Palette'))
        expected = 'Rgb{red: 3, blue: 4}\n'
        self.assertEqual(self.build_and_run(app), expected)
        app.write_text(app_text.format(source='Palette'))
        self.assertEqual(self.build_and_run(app, library), expected)
        app.write_text(app_text.format(source='"legacy.nir".Palette'))
        unavailable = run('check', app, cwd=self.directory)
        self.assertEqual(unavailable.returncode, 1)
        self.assertIn('rebuild its .nir', unavailable.stderr)

        u32 = lambda x: struct.pack('<I', x)
        bad = self.directory / 'bad.nir'
        cases = [
            (head[:6] + bytes([12, 0]) + head[8:] + table, 'require NeuraIR format 1.13'),
            (head + table[:-1], 'truncated'),
            (head + b'PNAM' + u32(0), 'invalid named variant count'),
            (head + b'PNAM' + u32(0xffffffff), 'truncated'),
            (head + b'PNAM' + u32(2) + entry * 2, 'invalid or repeated named variant'),
            (head + table[:8] + u32(0) + entry[4:], 'invalid or repeated named variant'),
            (head + table[:12] + u32(1) + entry[8:], 'one name per variant payload'),
            (head + table.replace(b'blue', b'nil!'), 'invalid or repeated named payload field'),
            (head + table.replace(b'blue', b'else'), 'invalid or repeated named payload field'),
            (head + table[:-8] + u32(3) + b'red', 'invalid or repeated named payload field'),
            (head + table + b'x', 'unread bytes'),
        ]
        for raw, message in cases:
            with self.subTest(message=message):
                bad.write_bytes(raw)
                result = run('emit-ir', bad, cwd=self.directory)
                self.assertEqual(result.returncode, 1)
                self.assertIn(message, result.stderr)

    def test_exported_wrapper_retains_its_trusted_generic_payload(self):
        library = self.directory / 'envelope.nra'
        library.write_text("""import Std.Core.Error as errors;
export let Envelope = module (
    export const Box = enum<T> (Item(T));
    export let sample = func() -> Box<errors.Error> =>
        Box<errors.Error>.Item(errors.Error.Io { kind: errors.IoErrorKind.NotFound, path: "p", message: "m" });
);""")
        module = self.directory / 'envelope.nir'
        result = run('emit-ir', library, '-o', module, cwd=self.directory)
        self.assertEqual(result.returncode, 0, result.stderr)
        # The module links library code that names class types, which needs 1.21, so it is
        # written as 1.24, above the 1.13 of records (docs/NirFormat.md, Released
        # versions).
        self.assertEqual(module.read_bytes()[6:8], development_nir_minor().to_bytes(2, 'little'))
        app = self.directory / 'wrapper-app.nra'
        app.write_text("""import "envelope.nir".Envelope as wrap;
import Std.Io.Console as console;
import Std.Program as program;
let Main = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        console.print_line(wrap.sample().to_string());
        return program.ExitCode.Ok;
    };
);""")
        self.assertEqual(self.build_and_run(app), 'Item(Io{kind: NotFound, message: m, path: p})\n')

    def test_the_attributes_survive_the_round_trip(self):
        listing = run('emit-ir', 'shapes.nir', cwd=self.directory)
        self.assertEqual(listing.returncode, 0, listing.stderr)
        point = next(line for line in listing.stdout.splitlines() if 'class "Point"' in line)
        self.assertIn('@class.record(', point)
        self.assertIn('"Final"', point)
        # A record is a value, not an immutable object.
        self.assertNotIn('"Immutable"', point)
        generated = [line for line in listing.stdout.splitlines() if '@generated(["record"' in line]
        # Only the init of each of the two records; equality, hash and text
        # are generated where they are used.
        self.assertEqual(len(generated), 2)
        # A module that contains a record type needs NeuraIR 1.23 and is written as 1.24.
        self.assertEqual((self.directory / 'shapes.nir').read_bytes()[4:8],
                         bytes([1, 0]) + development_nir_minor().to_bytes(2, 'little'))


PROPERTIES = '''
export let Library = module (
    export let Named = interface (
        let name: string;
            | get;
    );
    export let Plain = class implements Named (
        export let name: string = "plain";
    );
    export let Unrelated = class (
        export let name: string = "unrelated";
    );
);
'''

PROPERTIES_APP = '''
import Std.Io.Console as console;
import Std.Program as program;
import {source} as library;

let Local = class implements library.Named (
    export let name: string = "local";
);

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {{
        let items: library.Named[] = [new library.Plain(), new Local()];
        for (let item in items) {{
            console.print_line(item.name);
        }}
        console.print_line(new library.Unrelated().name);
        return program.ExitCode.Ok;
    }};
);
'''


class PropertyBoundaryTests(unittest.TestCase):
    def test_requirements_and_adapters_across_the_boundary(self):
        with tempfile.TemporaryDirectory() as scratch:
            directory = pathlib.Path(scratch)
            (directory / 'library.nra').write_text(PROPERTIES)
            result = run('emit-ir', 'library.nra', '-o', 'library.nir', cwd=directory)
            self.assertEqual(result.returncode, 0, result.stderr)
            listing = run('emit-ir', 'library.nir', cwd=directory).stdout.splitlines()
            requirement = [line for line in listing if 'function "$get_name"' in line and 'property.requirement' in line]
            self.assertEqual(len(requirement), 1, listing)
            self.assertIn('@property.requirement(["name", 0u])', requirement[0])
            # An adapter only in the class that implements the interface.
            adapters = [line for line in listing if '@generated(["property.adapter"' in line]
            self.assertEqual(len(adapters), 1)
            self.assertIn('function "$get_name"', adapters[0])
            self.assertIn('@accessor.of(', adapters[0])
            self.assertEqual(sum('function "$get_name"' in line for line in listing), 2)
            outputs = []
            for source, files in (('"library.nir".Library', []), ('Library', ['library.nra'])):
                (directory / 'app.nra').write_text(PROPERTIES_APP.format(source=source))
                result = run('build', 'app.nra', *files, '-o', 'app.nvr', cwd=directory)
                self.assertEqual(result.returncode, 0, result.stderr)
                outputs.append(run('run', 'app.nvr', cwd=directory).stdout)
                # The linked program keeps the attributes.
                result = run('emit-ir', 'app.nra', *files, '-o', 'linked.nir', cwd=directory)
                self.assertEqual(result.returncode, 0, result.stderr)
                linked = run('emit-ir', 'linked.nir', cwd=directory).stdout
                self.assertEqual(linked.count('@generated(["property.adapter"'), 2)
                self.assertEqual(linked.count('@property.requirement('), 1)
            self.assertEqual(outputs[0], 'plain\nlocal\nunrelated\n')
            self.assertEqual(outputs[0], outputs[1])


VIRTUAL = '''
export let Shapes = module (
    export let Shape = class (
        export let label: string = "shape";
            | virtual get: label;
    );
    export let Circle = class : Shape (
        export override let label: string;
            | override get: "circle of " + label;
    );
);
'''

VIRTUAL_APP = '''
import Std.Io.Console as console;
import Std.Program as program;
import {source} as shapes;

let Ring = class : shapes.Circle (
    export override let label: string;
        | override get: "ring, " + label;
);

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {{
        let all: shapes.Shape[] = [new shapes.Shape(), new shapes.Circle(), new Ring()];
        for (let shape in all) {{
            console.print_line(shape.label);
        }}
        return program.ExitCode.Ok;
    }};
);
'''


class VirtualAccessorTests(unittest.TestCase):
    def test_overrides_add_no_field_and_cross_the_boundary(self):
        with tempfile.TemporaryDirectory() as scratch:
            directory = pathlib.Path(scratch)
            (directory / 'shapes.nra').write_text(VIRTUAL)
            result = run('emit-ir', 'shapes.nra', '-o', 'shapes.nir', cwd=directory)
            self.assertEqual(result.returncode, 0, result.stderr)
            listing = run('emit-ir', 'shapes.nir', cwd=directory).stdout.splitlines()
            classes = {line.split('"')[1]: line.split()[0] for line in listing if ' class "' in line}
            fields = [line for line in listing if ' field "' in line]
            # Edge case 89: one field, in Shape; Circle declares none.
            self.assertEqual(len(fields), 1, fields)
            self.assertIn('owner=' + classes['Shape'], fields[0])
            slot = next(line for line in listing if 'function "$get_label"' in line and 'owner=' + classes['Shape'] in line)
            self.assertIn('@accessor.virtual(true)', slot)
            override = next(line for line in listing
                            if 'function "$get_label"' in line and 'owner=' + classes['Circle'] in line)
            self.assertIn('overrides=' + slot.split()[0], override)
            self.assertIn('@accessor.of(', override)
            # Each slot and override has its twin, which only its class declares.
            self.assertTrue(any('function "$get_label$1"' in line for line in listing))
            self.assertTrue(any('function "$get_label$2"' in line for line in listing))
            outputs = []
            for source, files in (('"shapes.nir".Shapes', []), ('Shapes', ['shapes.nra'])):
                (directory / 'app.nra').write_text(VIRTUAL_APP.format(source=source))
                result = run('build', 'app.nra', *files, '-o', 'app.nvr', cwd=directory)
                self.assertEqual(result.returncode, 0, result.stderr)
                outputs.append(run('run', 'app.nvr', cwd=directory).stdout)
            self.assertEqual(outputs[0], 'shape\ncircle of shape\nring, circle of shape\n')
            self.assertEqual(outputs[0], outputs[1])


STATIC = '''
export let Numbers = module (
    export let Additive = interface<T> (
        static const zero = func() -> T;
        static const add = func(left: T, right: T) -> T;
    );
    export let sum = func<T: Additive<T>>(items: T[]) -> T {
        let total = T.zero();
        for (let item in items) {
            total = T.add(total, item);
        }
        return total;
    };
);
'''

STATIC_APP = '''
import Std.Io.Console as console;
import Std.Program as program;
import {source} as numbers;

let Money = class (export cents: int64) implements numbers.Additive<Money> (
    export static const zero = func() -> Money => new Money(0);
    export static const add = func(left: Money, right: Money) -> Money => new Money(left.cents + right.cents);
);

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {{
        let items: Money[] = [new Money(1), new Money(2), new Money(39)];
        console.print_line(numbers.sum<Money>(items).cents.to_string());
        return program.ExitCode.Ok;
    }};
);
'''


class StaticRequirementTests(unittest.TestCase):
    def test_a_generic_function_from_a_nir_module_specializes_for_an_importing_class(self):
        # Edge case 110 with a class of the importing program: the same image
        # from source and through .nir, and no conformance call is left after
        # specialization.
        with tempfile.TemporaryDirectory() as scratch:
            directory = pathlib.Path(scratch)
            (directory / 'numbers.nra').write_text(STATIC)
            result = run('emit-ir', 'numbers.nra', '-o', 'numbers.nir', cwd=directory)
            self.assertEqual(result.returncode, 0, result.stderr)
            # The library's class types need 1.21, written as 1.24, above the
            # 1.13 of static conformance (docs/NirFormat.md, Released versions).
            data = (directory / 'numbers.nir').read_bytes()
            self.assertEqual(data[4:8], bytes([1, 0]) + development_nir_minor().to_bytes(2, 'little'))
            # No nil summaries: 1.22 and later carry none (docs/NirFormat.md, Revision 1.22).
            self.assertNotIn(b'NILS', data)
            images = []
            for source, files in (('"numbers.nir".Numbers', []), ('Numbers', ['numbers.nra'])):
                (directory / 'app.nra').write_text(STATIC_APP.format(source=source))
                result = run('build', '--no-source-map', 'app.nra', *files, '-o', 'app.nvr', cwd=directory)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(run('run', 'app.nvr', cwd=directory).stdout, '42\n')
                images.append((directory / 'app.nvr').read_bytes())
                listing = run('emit-ir', 'app.nra', *files, cwd=directory)
                self.assertEqual(listing.returncode, 0, listing.stderr)
                self.assertNotIn('conformance_call', listing.stdout)
                self.assertIn('@static.implements(', listing.stdout)
            self.assertEqual(images[0], images[1])
            # The unspecialized program keeps the operation.
            listing = run('emit-ir', '--no-optimize', 'numbers.nir', cwd=directory)
            self.assertIn('conformance_call', listing.stdout)

    def test_a_nir_library_bounded_by_arithmetic_specializes_for_int32(self):
        # Edge case 110 with a primitive: the library is bounded by
        # Std.Core.Arithmetic, the importing program imports neither it nor a
        # companion, and lowering loads both for the bound; source and .nir
        # build the same image.
        library = '''
import * from Std.Core.Arithmetic;
export let Totals = module (
    export let sum = func<T: Additive<T>>(items: T[]) -> T {
        let total = T.zero();
        for (let item in items) {
            total = T.add(total, item);
        }
        return total;
    };
);
'''
        app = '''
import Std.Io.Console as console;
import Std.Program as program;
import {source} as totals;

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {{
        let items: int32[] = [1, 2, 39];
        console.print_line(totals.sum<int32>(items).to_string());
        return program.ExitCode.Ok;
    }};
);
'''
        with tempfile.TemporaryDirectory() as scratch:
            directory = pathlib.Path(scratch)
            (directory / 'totals.nra').write_text(library)
            self.assertEqual(run('emit-ir', 'totals.nra', '-o', 'totals.nir', cwd=directory).returncode, 0)
            images = []
            for source, files in (('"totals.nir".Totals', []), ('Totals', ['totals.nra'])):
                (directory / 'app.nra').write_text(app.format(source=source))
                result = run('build', '--no-source-map', 'app.nra', *files, '-o', 'app.nvr', cwd=directory)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(run('run', 'app.nvr', cwd=directory).stdout, '42\n')
                images.append((directory / 'app.nvr').read_bytes())
            self.assertEqual(images[0], images[1])

    def test_a_reader_rejects_a_newer_minor_version(self):
        # The operation is written under its minor version, which an earlier
        # reader rejects; this reader rejects the next one in the same way.
        with tempfile.TemporaryDirectory() as scratch:
            directory = pathlib.Path(scratch)
            (directory / 'numbers.nra').write_text(STATIC)
            self.assertEqual(run('emit-ir', 'numbers.nra', '-o', 'numbers.nir', cwd=directory).returncode, 0)
            data = bytearray((directory / 'numbers.nir').read_bytes())
            # The newest minor is the reader's own constant, so the next one
            # stays newer whatever revision is added.
            newest = newest_nir_minor()
            data[6] = newest + 1
            (directory / 'newer.nir').write_bytes(bytes(data))
            result = run('emit-ir', 'newer.nir', cwd=directory)
            self.assertNotEqual(result.returncode, 0)
            # 0.3.0 released 1.0 to 1.15 (docs/NirFormat.md, Released versions).
            self.assertIn(f'NeuraIR format 1.{newest + 1} is not supported; this reader accepts 1.0 through 1.15, 1.24, '
                          f'1.{nir_minor("nir_modules_minor")}, 1.{nir_minor("nir_comptime_minor")} and 1.{newest}',
                          result.stderr)

    def test_images_from_source_and_through_nir_are_the_same(self):
        directory = pathlib.Path(__file__).resolve().parent / 'equivalence'
        with tempfile.TemporaryDirectory() as scratch:
            # A borrow, a `mut` method and an anonymous record are among them.
            for name in ('values', 'copies', 'properties', 'virtual', 'static', 'record-borrow-parameter',
                         'record-mut-method', 'record-anon-values'):
                with self.subTest(program=name):
                    source = directory / (name + '.nra')
                    module = pathlib.Path(scratch) / (name + '.nir')
                    self.assertEqual(run('emit-ir', str(source), '-o', str(module)).returncode, 0)
                    first = pathlib.Path(scratch) / (name + '.source.nvr')
                    second = pathlib.Path(scratch) / (name + '.nir.nvr')
                    self.assertEqual(run('build', str(source), '-o', str(first)).returncode, 0)
                    self.assertEqual(run('build', str(module), '-o', str(second)).returncode, 0)
                    self.assertEqual(first.read_bytes(), second.read_bytes())
                    # A repeated build reproduces the image.
                    self.assertEqual(run('build', str(source), '-o', str(second)).returncode, 0)
                    self.assertEqual(first.read_bytes(), second.read_bytes())


def without_section(data, tag):
    """The image `data` without its section `tag`, other bytes kept: the
    header's count and size and each later section's offset shift."""
    count = struct.unpack_from('<I', data, 12)[0]
    entries = [struct.unpack_from('<4sIQQ', data, 24 + 24 * i) for i in range(count)]
    kept = [entry for entry in entries if entry[0] != tag]
    offset = 24 + 24 * len(kept)
    directory, body = b'', b''
    for name, flags, start, size in kept:
        directory += struct.pack('<4sIQQ', name, flags, offset, size)
        body += data[start:start + size]
        offset += size
    return data[:12] + struct.pack('<IQ', len(kept), offset) + directory + body


class RecordDescriptorTests(unittest.TestCase):
    """The RECD section is metadata: nothing executes from it. Each record
    program runs the same with and without it, output, status, trap and step
    count alike, built optimized or not, at every tier and with native code on and off; the
    decompiler shows record structure only from it."""

    DIRECTORY = pathlib.Path(__file__).resolve().parent / 'equivalence'
    # Tier 2 forms regions only for hot blocks; the eager modes form them at
    # once, so regions and native code run these short programs.
    MODES = [(['--tier=0'], {}), (['--tier=1'], {}), (['--tier=2'], {}), (['--jit=off'], {'NEURA_TIER_EAGER': '1'}),
             *([(['--jit=on'], {'NEURA_TIER_EAGER': '1'})] if os.name != 'nt' else []),
             ([], {'NEURA_TIER3': 'interp', 'NEURA_TIER_EAGER': '1'})]

    def test_a_program_runs_the_same_without_its_record_descriptors(self):
        sources = sorted(self.DIRECTORY.glob('record-*.nra'))
        self.assertGreaterEqual(len(sources), 20)
        with tempfile.TemporaryDirectory() as scratch:
            for source, build in ((source, build) for source in sources for build in ([], ['--no-optimize'])):
                with self.subTest(program=source.name, build=build):
                    # One name in two directories: a trap names the image.
                    kind = ''.join(build) or 'optimized'
                    image = pathlib.Path(scratch) / 'described' / kind / (source.stem + '.nvr')
                    stripped = pathlib.Path(scratch) / 'stripped' / kind / (source.stem + '.nvr')
                    image.parent.mkdir(parents=True, exist_ok=True)
                    stripped.parent.mkdir(parents=True, exist_ok=True)
                    result = run('build', *build, str(source), '-o', str(image))
                    self.assertEqual(result.returncode, 0, result.stderr)
                    data = image.read_bytes()
                    self.assertIn(b'RECD', data[24:24 + 24 * struct.unpack_from('<I', data, 12)[0]])
                    stripped.write_bytes(without_section(data, b'RECD'))
                    self.assertEqual(stripped.read_bytes()[6:8], data[6:8])
                    for mode, env in self.MODES:
                        outcomes = []
                        for path in (image, stripped):
                            result = run('run', '--stats', *mode, path.name, cwd=path.parent, env=env)
                            # The image's size and directory are what differ.
                            # A trap names the image with '/' on every host.
                            directory = path.parent.resolve()
                            errors = re.sub(r', image bytes \d+', '', result.stderr).replace(
                                str(directory), '<directory>').replace(directory.as_posix(), '<directory>')
                            outcomes.append((result.returncode, result.stdout, errors))
                        self.assertEqual(outcomes[0], outcomes[1], (mode, env))
                        self.assertRegex(outcomes[0][2], r'stats: steps \d+', (mode, env))

    def test_the_decompiler_shows_records_only_from_their_descriptors(self):
        source = self.DIRECTORY / 'record-pooled-optional.nra'
        with tempfile.TemporaryDirectory() as scratch:
            image = pathlib.Path(scratch) / 'app.nvr'
            # A build without debugging data keeps the descriptors.
            result = run('build', '--no-source-map', str(source), '-o', str(image))
            self.assertEqual(result.returncode, 0, result.stderr)
            described = run('decompile', str(image))
            self.assertEqual(described.returncode, 0, described.stderr)
            self.assertIn('record R0 Spread (a: int32, label: text, b: int32)  [descriptors]\n', described.stdout)
            self.assertIn('record R1 Outer (inner: R0? words 0 1 3 2, n: int32)  [descriptors]\n', described.stdout)
            self.assertRegex(described.stdout, r'\n  R0\? at global, words (\d+) (\d+) (\d+) (\d+)  \[descriptors\]\n')
            for line in described.stdout.splitlines():
                if re.match(r'(record R|  R)\d', line):
                    self.assertTrue(line.endswith('  [descriptors]'), line)
            image.write_bytes(without_section(image.read_bytes(), b'RECD'))
            bare = run('decompile', str(image))
            self.assertEqual(bare.returncode, 0, bare.stderr)
            self.assertNotIn('[descriptors]', bare.stdout)
            self.assertNotRegex(bare.stdout, r'(?m)^(record R|  R)\d')
            # The words themselves are shown as they are without the section.
            undescribed = lambda text: [line for line in text.splitlines() if not line.endswith('[descriptors]')]
            self.assertEqual(undescribed(described.stdout), undescribed(bare.stdout))

    def test_two_records_of_one_name_load_run_and_decompile_as_two(self):
        # A RECD name is a label: a record is identified by its index, so a
        # loader that refused equal names would fail this program, which
        # declares `P` at file level and again in a module.
        source = self.DIRECTORY / 'record-same-name.nra'
        with tempfile.TemporaryDirectory() as scratch:
            for build in ([], ['--no-optimize']):
                image = pathlib.Path(scratch) / ((''.join(build) or 'optimized').lstrip('-') + '.nvr')
                result = run('build', *build, str(source), '-o', str(image))
                self.assertEqual(result.returncode, 0, result.stderr)
                for mode, env in self.MODES:
                    result = run('run', *mode, image.name, cwd=image.parent, env=env)
                    self.assertEqual((result.returncode, result.stdout),
                                     (0, 'P(x: 1, y: a) Inner.P(a: true, b: 2)\n'), (build, mode, result.stderr))
                described = run('decompile', str(image))
                self.assertEqual(described.returncode, 0, described.stderr)
                names = re.findall(r'(?m)^record R(\d+) P \(', described.stdout)
                self.assertEqual(len(names), 2, described.stdout)
                self.assertEqual(len(set(names)), 2)

    # A record list whose elements are written in a loop and read in another,
    # so that the reads run in regions and native code when tiers allow. The
    # forged images change one word of each element as written.
    FORGED = """
import Std.Io.Console as console;
import Std.Program as program;
import * from Std.Core.Optional;

const Box = class (export let v: int = 1);
const R = record (c: Box, n: int);
const Z = record (c: Box, s: string, l: List<int>);

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {{
        let box = new Box();
        let rs: List<{element}> = new;
        for (let i = 0; i < 200; i++) {{
            rs.append({value});
        }}
        let total = 0;
        for (let r in rs) {{
            {read}
        }}
        console.print_line(total.to_string());
        return program.ExitCode.Ok;
    }};
);
"""
    def forged_runs(self, element, value, read, forge, build=()):
        """Builds the program, applies `forge(listing, append, constant)` to
        its listing, where `append` is the element append's argument list and
        `constant` the next constant index, and runs the image in each mode."""
        with tempfile.TemporaryDirectory() as scratch:
            directory = pathlib.Path(scratch)
            (directory / 'app.nra').write_text(self.FORGED.format(element=element, value=value, read=read))
            result = run('build', *build, '--no-source-map', 'app.nra', '-o', 'app.nvr', cwd=directory)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = run('disassemble', 'app.nvr', '-o', 'app.nvra', cwd=directory)
            self.assertEqual(result.returncode, 0, result.stderr)
            listing = (directory / 'app.nvra').read_text()
            appends = re.findall(r'exit state append-element immediate 0 arguments \[ ([^]]*) \]', listing)
            self.assertEqual(len(appends), 1, 'the program appends its records in one place')
            constants = re.findall(r'(?m)^constant (\d+) ', listing)
            forged = forge(listing, appends[0], len(constants))
            self.assertNotEqual(forged, listing)
            (directory / 'forged.nvra').write_text(forged)
            result = run('assemble', 'forged.nvra', '-o', 'forged.nvr', cwd=directory)
            self.assertEqual(result.returncode, 0, result.stderr)
            outcomes = []
            for tier, env in self.MODES:
                result = run('run', *tier, 'forged.nvr', cwd=directory, env=env)
                outcomes.append((result.returncode, result.stdout, result.stderr))
            return outcomes

    @staticmethod
    def add_constant(listing, line):
        last = list(re.finditer(r'(?m)^constant .*\n', listing))[-1]
        return listing[:last.end()] + line + '\n' + listing[last.end():]

    def test_a_nil_class_word_in_a_never_absent_record_traps_at_every_tier(self):
        # The loader takes the image: it checks word types, not values.
        def forge(listing, append, constant):
            words = append.split()
            reference = next(word for word in words[1:] if word.startswith('slot:'))
            object_type = reference.split(':')[1]
            forged = listing.replace(append, append.replace(reference, f'constant:{object_type}:{constant}'))
            return self.add_constant(forged, f'constant {constant} type {object_type} bytes -')
        for status, stdout, stderr in self.forged_runs('R', 'R(box, i)', 'total += r.c.v + r.n;', forge):
            self.assertEqual((status, stdout), (139, ''), stderr)
            self.assertIn('trap: nil class reference', stderr)

    # Each construct over a `T?` of a record, read in the loop of OPTIONAL;
    # R holds a class word and an int, J a string and an int.
    OPTIONAL = """
import Std.Encoding.Json as json;
import Std.Io.Console as console;
import Std.Program as program;
import * from Std.Core.Optional;
import * from Std.Core.Result;

const Box = class (export let v: int = 1);
const R = record (c: Box, n: int);
const J = record (s: string, n: int);
const W = record (o: R?, k: int);
const JW = record (o: J?, k: int);
let JWJson = derive json.Codec<JW>;

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {{
        let box = new Box();
        let rs: List<{element}?> = new;
        for (let i = 0; i < 200; i++) {{
            rs.append({value});
        }}
        let total = 0;
        let text = "";
        for (let r in rs) {{
            {read}
        }}
        console.print_line(total.to_string() + " " + text);
        return program.ExitCode.Ok;
    }};
);
"""

    @staticmethod
    def forge_tag(listing, append, constant, tag='07000000'):
        """Writes the element's tag word, the first word after the list, from
        a new constant of the tag's type."""
        word = append.split()[1]
        assert word.startswith('constant:'), append
        tag_type = word.split(':')[1]
        forged = listing.replace(append, append.replace(word, f'constant:{tag_type}:{constant}', 1))
        return RecordDescriptorTests.add_constant(forged, f'constant {constant} type {tag_type} bytes {tag}')

    def tag_runs(self, element, value, read, build=()):
        """The output of OPTIONAL as built, at tier 0, and of the image whose
        appended elements carry the tag 7, in each mode."""
        with tempfile.TemporaryDirectory() as scratch:
            directory = pathlib.Path(scratch)
            (directory / 'app.nra').write_text(self.OPTIONAL.format(element=element, value=value, read=read))
            result = run('build', *build, '--no-source-map', 'app.nra', '-o', 'app.nvr', cwd=directory)
            self.assertEqual(result.returncode, 0, result.stderr)
            built = run('run', '--tier=0', 'app.nvr', cwd=directory)
            result = run('disassemble', 'app.nvr', '-o', 'app.nvra', cwd=directory)
            self.assertEqual(result.returncode, 0, result.stderr)
            listing = (directory / 'app.nvra').read_text()
            # The element append takes the list and the tag and record
            # words; text and JSON append bytes with two arguments.
            appends = [append for append in
                       re.findall(r'exit state append-element immediate 0 arguments \[ ([^]]*) \]', listing)
                       if len(append.split()) == 4]
            self.assertEqual(len(appends), 1, 'the program appends its elements in one place')
            constants = re.findall(r'(?m)^constant (\d+) ', listing)
            (directory / 'forged.nvra').write_text(self.forge_tag(listing, appends[0], len(constants)))
            result = run('assemble', 'forged.nvra', '-o', 'forged.nvr', cwd=directory)
            self.assertEqual(result.returncode, 0, result.stderr)
            outcomes = []
            for tier, env in self.MODES:
                result = run('run', *tier, 'forged.nvr', cwd=directory, env=env)
                outcomes.append((result.returncode, result.stdout, result.stderr))
            return (built.returncode, built.stdout, built.stderr), outcomes

    def test_a_tag_word_out_of_range_in_an_optional_record_reads_no_wild_word(self):
        # A `T?` tag of 7, which no variant has, written with each element.
        # The loader takes the image and nothing range-checks the tag word.
        # Every construct reads the words as values of their own types, so
        # no run reads a wild word: over a record's words the tag reads as
        # present with the real values; over the absent form's words (a nil
        # class word, zeros) it reads as present with those, and only a use
        # of the nil class word traps. Where a construct compares the tag
        # with another value than 0 the tag reads otherwise, stated below.
        # Each row: construct, its read, then the output for present
        # elements as built and as forged, and for absent ones the same.
        rows = (
            ('presence', 'if (r != nil) { total += r.n; }', '19900', '19900', '0', '0'),
            ('coalesce', 'total += (r ?? R(box, -1)).n;', '19900', '19900', '-200', '0'),
            ('unwrap', 'if (r != nil) { total += 1; } total += (r as R).n;', '20100', '20100', None, '200'),
            ('chain', 'total += r?.n ?? -3;', '19900', '19900', '-600', '0'),
            ('nil test', 'if (r == nil) { total += 100; } else { total += 1; }', '200', '200', '20000', '200'),
            ('value test', 'if (r == R(box, 5)) { total += 1000; } if (r != R(box, 5)) { total += 1; }',
             '1199', '1199', '200', '200'),
            # A match tests each arm in written order, the last one too: the
            # nil arm tests the tag against 0 and `Some` against 1, so a tag
            # of 7 takes neither, and the match traps, in either order; with
            # `_` it takes `_`.
            ('match, nil first', 'total += match (r) { nil => -1, Optional.Some(p) => p.n, };',
             '19900', NO_ARM, '-200', NO_ARM),
            ('match, Some first', 'total += match (r) { Optional.Some(p) => p.n, nil => -1, };',
             '19900', NO_ARM, '-200', NO_ARM),
            ('match, wildcard', 'total += match (r) { Optional.Some(p) => p.n, _ => -1, };',
             '19900', '-200', '-200', '-200'),
            # A record pattern and a typed binding test the tag against 0,
            # so a tag of 7 takes their arm, present.
            ('match, record pattern', 'total += match (r) { nil => -1, R(c, n) => n, };',
             '19900', '19900', '-200', '0'),
            ('match, record pattern first', 'total += match (r) { R { n } => n, nil => -1, };',
             '19900', '19900', '-200', '0'),
            ('match, typed binding', 'total += match (r) { nil => -1, p: R => p.n, };',
             '19900', '19900', '-200', '0'),
            ('hash', 'if (W(r, 1).hash_code() == W(R(box, 5), 1).hash_code()) { total += 1; } '
                     'if (W(r, 1).hash_code() == W(nil, 1).hash_code()) { total += 1000; }', '1', '1', '200000', '0'),
            # A record's equality compares the tag words of its optional
            # components with each other, so 7 differs from a present 1.
            ('component equality', 'if (W(r, 1) == W(R(box, 5), 1)) { total += 1000; } '
                                   'if (W(r, 1).equals(W(R(box, 5), 1))) { total += 1; }', '1001', '0', '0', '0'),
            ('to_string', 'if (total < 2) { text = text + W(r, 1).to_string() + ";"; } total += 1;',
             '200 W(o: R(c: Box#, n: 0), k: 1);W(o: R(c: Box#, n: 1), k: 1);',
             '200 W(o: R(c: Box#, n: 0), k: 1);W(o: R(c: Box#, n: 1), k: 1);',
             '200 W(o: nil, k: 1);W(o: nil, k: 1);', '200 W(o: R(c: nil, n: 0), k: 1);W(o: R(c: nil, n: 0), k: 1);'),
        )
        # A derived JSON encoder matches the component with a `Some` arm
        # and then a `None` arm: a tag of 7 takes neither, and it traps.
        json_row = ('JSON encode', 'if (total < 2) { text = text + match (JWJson.encode(JW(r, 1))) '
                    '{ Result.Ok(t) => t, Result.Err(e) => "error", } + ";"; } total += 1;',
                    '200 {"o":{"s":"s0","n":0},"k":1};{"o":{"s":"s1","n":1},"k":1};',
                    NO_ARM, '200 {"k":1};{"k":1};', NO_ARM)
        tidy = lambda text: re.sub(r'Box#\d+', 'Box#', text.strip())
        cases = [('R', 'R(box, i)', 'nil', row) for row in rows]
        cases.append(('J', 'J("s" + i.to_string(), i)', 'nil', json_row))
        for element, present, absent, (name, read, built_present, forged_present, built_absent, forged_absent) in cases:
            for value, built_text, forged_text in ((present, built_present, forged_present),
                                                   (absent, built_absent, forged_absent)):
                for build in ((), ('--no-optimize',)):
                    with self.subTest(construct=name, value=value, build=build):
                        built, outcomes = self.tag_runs(element, value, read, build)
                        if built_text is None:
                            self.assertEqual(built[0], 134, built[2])
                            self.assertIn('absent optional value', built[2])
                        else:
                            self.assertEqual((built[0], tidy(built[1])), (0, built_text), built[2])
                        for status, stdout, stderr in outcomes:
                            if forged_text is NO_ARM:
                                self.assertEqual((status, stdout), (134, ''), stderr)
                                self.assertIn('no match arm matches the value', stderr)
                            else:
                                self.assertEqual((status, tidy(stdout)), (0, forged_text), stderr)
        # Over the absent form's words, a use of the nil class word traps;
        # a match takes no arm for the tag and traps before any use.
        def forge(listing, append, constant):
            return self.forge_tag(listing, append, constant)
        reads = (('if (r != nil) { total += r.c.v + r.n; }',
                  (139, '', 'trap: nil class reference'), (0, '20100\n', '')),
                 ('total += match (r) { nil => 0, Optional.Some(present) => present.c.v + present.n, };',
                  (134, '', 'no match arm matches the value'), (134, '', 'no match arm matches the value')),
                 ('total += match (r) { Optional.Some(present) => present.c.v + present.n, _ => 0, };',
                  (0, '0\n', ''), (0, '0\n', '')))
        for (read, absent, present), build in itertools.product(reads, ((), ('--no-optimize',))):
            for value, expected in (('nil', absent), ('R(box, i)', present)):
                with self.subTest(read=read, value=value, build=build):
                    for status, stdout, stderr in self.forged_runs('R?', value, read, forge, build):
                        self.assertEqual((status, stdout), expected[:2], stderr)
                        self.assertIn(expected[2], stderr)

    def test_a_forged_present_tag_over_a_zeroed_payload_gives_one_outcome_per_component(self):
        # A `Z?` whose record holds a class, a string and a list, written
        # absent and then forged present (tag 7) over the words of the absent
        # form. Each component is dereferenced on its own; the outcome is the
        # same in every mode and for both builds. The class word is nil and
        # traps; the string word is the empty text and reads as such; the
        # list word is no live handle and traps as an invalid handle.
        def forge(listing, append, constant):
            return self.forge_tag(listing, append, constant)
        reads = (('class', 'if (r != nil) { total += r.c.v; }', (139, '', 'trap: nil class reference')),
                 ('string', 'if (r != nil) { if (r.s == "") { total += 1; } }', (0, '200\n', '')),
                 ('list', 'if (r != nil) { total += r.l.length; }', (139, '', 'trap: invalid reference handle')))
        for (component, read, expected), build in itertools.product(reads, ((), ('--no-optimize',))):
            with self.subTest(component=component, build=build):
                outcomes = self.forged_runs('Z?', 'nil', read, forge, build)
                for status, stdout, stderr in outcomes:
                    self.assertEqual((status, stdout), expected[:2], stderr)
                    self.assertIn(expected[2], stderr)

CLOSED = '''let Shape = class (
    export const sides = func -> int => 0;
    export static const make = func -> Shape => new Shape();
);
const Fixed = class (
    export const area = func -> int => 1;
);
const One = singleton (
    export const get = func -> int => 1;
);
let Words = module (
    export extension const shout = func(text: string) -> string => text + "!";
    export const label = func -> string => "words";
);
'''


class ClosedAttributeTests(unittest.TestCase):
    """`const` stands for the attribute Final only where it closes something
    the owner leaves open: a class, and a method of an open class or module.
    A member of a closed owner, a static function, an extension function and
    a singleton's method are never overridden, and carry no Final."""

    def test_final_marks_only_what_const_closes(self):
        with tempfile.TemporaryDirectory() as scratch:
            directory = pathlib.Path(scratch)
            (directory / 'closed.nra').write_text(CLOSED)
            listing = run('emit-ir', '--no-optimize', 'closed.nra', cwd=directory)
            self.assertEqual(listing.returncode, 0, listing.stderr)
            final = {}
            for line in listing.stdout.splitlines():
                match = re.search(r'(?:class|function) "(\w+)"', line)
                if match and ' owner=' in line:
                    final[match.group(1)] = '"Final"' in line
            self.assertEqual({name: final.get(name) for name in
                              ('Shape', 'sides', 'make', 'Fixed', 'area', 'get', 'shout', 'label')},
                             {'Shape': False, 'sides': True, 'make': False, 'Fixed': True, 'area': False,
                              'get': False, 'shout': False, 'label': True})


# Record patterns and the other uses of a record across files (docs/lang/Types.md, Records and Match).
PATTERN_LIBRARY = '''let Pub = module (
    export const Account = record (id: int, secret: int);
    export const Vault = record (id: int, .Internal secret: int);
    export const Pair = record<A, B> (first: A, second: B);
    export const Options = record (name: string, level: int = 3, tag: int? = nil);
    export const Glyph = record (letter: char, weight: float64);
    export const Outer = record (inner: Account, label: string);
    export const Shape = enum (Dot, Box(Account), Named { owner: Account, size: int });
    export const Counter = record (let count: int, let label: string, let weight: float64) (
        export mut const add = func(step: int) {
            count += step;
        };
    );
    export const Line = record (let start: Counter, let mark: char);
    export let Badge = class (
        export last code: int;

        export let init = func(value: int) {
            code = value;
        };

        export override let equals = func(other: class) -> bool {
            if (other is badge: Badge) {
                return badge.code % 10 == code % 10;
            }
            return false;
        };

        export override let hash_code = func() -> uint32 => (code % 10) as uint32;
    );
    export const Holder = record (badge: Badge, note: string?);

    export const account = func(id: int, secret: int) -> Account => Account(id, secret);
    export const vault = func(id: int, secret: int) -> Vault => Vault(id, secret);
    export const pair = func(first: int, second: string) -> Pair<int, string> => Pair<int, string>(first, second);
    export const options = func(name: string) -> Options => Options(name);
    export const tagged = func(name: string, tag: int) -> Options => Options(name, 1, tag);
    export const glyph = func(letter: char, weight: float64) -> Glyph => Glyph(letter, weight);
    export const outer = func(id: int) -> Outer => Outer(Account(id, id * 10), "o");
    export const box = func(id: int) -> Shape => Shape.Box(Account(id, 7));
    export const named = func(id: int, size: int) -> Shape => Shape.Named { owner: Account(id, 2), size: size };
    export const counter = func() -> Counter => Counter(1, "c", 0.5);
    export const line = func() -> Line => Line(Counter(2, "s", 1.5), 'k');
    export const badge = func(code: int) -> Badge => new Badge(code);
    export const holder = func(code: int, note: string?) -> Holder => Holder(new Badge(code), note);
    export const accounts = func() -> List<Account> => new([Account(1, 2), Account(3, 4)]);
);
'''
PATTERN_HEAD = '''import Std.Io.Console as console;
import Std.Program as program;
import Lib.Pub as pub;
'''
PATTERN_MATCHES = PATTERN_HEAD + '''import Std.Reflect.Core.MemoryLayout as layouts;

const Alias = pub.Account;

const positional = func(a: pub.Account) -> int => match (a) {
    pub.Account(0, secret) => secret,
    pub.Account(id, secret) if id > 5 => id + secret,
    pub.Account(id, _) => id,
};

const braced = func(a: pub.Account) -> int => match (a) {
    pub.Account { secret: 9, id } => id,
    pub.Account { id } => -id,
};

const aliased = func(a: pub.Account) -> int => match (a) {
    Alias(id, secret) => id * 10 + secret,
};

const nested = func(o: pub.Outer) -> int => match (o) {
    pub.Outer(pub.Account(id, secret), "o") => id + secret,
    pub.Outer { inner: pub.Account { id }, label: _ } => -id,
};

const payload = func(s: pub.Shape) -> int => match (s) {
    pub.Shape.Dot => 0,
    pub.Shape.Box(pub.Account(id, _)) => id,
    pub.Shape.Named { owner: pub.Account { secret }, size } => secret + size,
};

const in_tuple = func(t: (int, pub.Account)) -> int => match (t) {
    (0, pub.Account(_, secret)) => secret,
    (n, pub.Account { id }) => n + id,
};

const present = func(a: pub.Account?) -> int => match (a) {
    nil => -1,
    pub.Account(id, secret) => id + secret,
};

const generic = func(p: pub.Pair<int, string>) -> string => match (p) {
    pub.Pair(1, second) => second,
    pub.Pair { first, second } => $"{first}{second}",
};

const local_generic = func(p: pub.Pair<string, int>) -> int => match (p) {
    pub.Pair("a", n) => n,
    pub.Pair(_, n) => -n,
};

const defaults = func(o: pub.Options) -> int => match (o) {
    pub.Options(_, 3, nil) => 1,
    pub.Options { tag: nil } => 2,
    pub.Options(_, _, tag) => tag ?? 0,
};

const glyph = func(g: pub.Glyph) -> int => match (g) {
    pub.Glyph('a', _) => 1,
    pub.Glyph { letter: 'b' } => 2,
    pub.Glyph(_, weight) if weight > 1.0 => 3,
    _ => 4,
};

const hidden = func(v: pub.Vault) -> int => match (v) {
    pub.Vault(0, _) => 0,
    pub.Vault { id } => id,
};

const layout = func(l: layouts.MemoryLayout) -> int => match (l) {
    layouts.MemoryLayout { words, plain: true } => words,
    layouts.MemoryLayout(words, _, _, bits) => words + bits,
};

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        console.print_line($"{positional(pub.account(0, 4))} {positional(pub.account(7, 1))} {positional(pub.account(3, 1))}");
        console.print_line($"{braced(pub.account(2, 9))} {braced(pub.account(2, 8))} {aliased(pub.account(1, 2))}");
        console.print_line($"{nested(pub.outer(2))} {payload(pub.box(5))} {payload(pub.named(1, 4))} {payload(pub.Shape.Dot)}");
        console.print_line($"{in_tuple((0, pub.account(1, 2)))} {in_tuple((4, pub.account(1, 2)))} {present(nil)} {present(pub.account(1, 1))}");
        console.print_line($"{generic(pub.pair(1, "x"))} {generic(pub.pair(2, "y"))} {local_generic(pub.Pair<string, int>("a", 5))} {local_generic(pub.Pair<string, int>("b", 5))}");
        console.print_line($"{defaults(pub.options("n"))} {defaults(pub.tagged("n", 6))}");
        console.print_line($"{glyph(pub.glyph('a', 0.5))} {glyph(pub.glyph('b', 0.5))} {glyph(pub.glyph('z', 2.0))} {glyph(pub.glyph('z', 0.5))}");
        console.print_line($"{hidden(pub.vault(0, 3))} {hidden(pub.vault(8, 3))} {layout(layouts.MemoryLayout(2, layouts.Form.Word, false, 8))}");
        return program.ExitCode.Ok;
    };
);
'''

PATTERN_PLACES = PATTERN_HEAD + '''import Std.Encoding.Json as json;
import Std.Core.Result as result;

let AccountJson = derive json.Codec<pub.Account>;

const twice = func(c: &pub.Counter) {
    c.add(1);
    c.count += 10;
};

const swap = func(a: &int, b: &int) {
    const kept = a;
    a = b;
    b = kept;
};

const places = func() -> string {
    let c = pub.counter();
    c.add(3);
    twice(&c);
    c.weight = c.weight * 4.0;
    let l = pub.line();
    l.start.count = 9;
    l.start.add(1);
    l.mark = 'm';
    let xs: List<pub.Counter> = new([pub.counter(), pub.counter()]);
    xs[1].count = 4;
    xs[1].add(2);
    swap(&l.start.count, &c.count);
    return $"{c} {l} {xs[1]}";
};

const values = func(a: pub.Account, b: pub.Account) -> string =>
    $"{a == b} {a != b} {a.equals(b)} {a.hash_code()} {with(pub.outer(3)) { label: "z" }}";

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        console.print_line(places());
        console.print_line(values(pub.account(1, 2), pub.account(1, 2)));
        console.print_line(values(pub.account(1, 2), pub.account(1, 3)));
        console.print_line($"{pub.Account(secret: 8, id: 6)} {pub.glyph('q', 1.5)} {pub.options("w")} {pub.pair(4, "v")}");
        match (AccountJson.encode(pub.account(1, 2))) {
            result.Result.Ok(text) => {
                console.print_line(text);
            },
            result.Result.Err(_) => {
                return program.ExitCode.Failure;
            },
        }
        match (AccountJson.decode("{\\"id\\":3,\\"secret\\":4}")) {
            result.Result.Ok(back) => {
                console.print_line(back.to_string());
            },
            result.Result.Err(_) => {
                return program.ExitCode.Failure;
            },
        }
        return program.ExitCode.Ok;
    };
);
'''
PATTERN_SMOKE = PATTERN_HEAD + '''import Std.Collections.Map as map;

const shape = func(s: pub.Shape) -> string => match (s) {
    pub.Shape.Dot => "dot",
    pub.Shape.Box(inner) => $"box {inner.id}",
    pub.Shape.Named { owner, size } => $"named {owner.secret} {size}",
};

const letter = func(g: pub.Glyph) -> string {
    const c = g.letter;
    return $"{c} {c == 'q'} {c as uint32}";
};

const optional = func(a: pub.Account?, h: pub.Holder) -> string {
    const id = a?.id ?? -1;
    const note = h.note ?? "none";
    return $"{id} {note} {a == nil}";
};

const equality = func(a: pub.Badge, b: pub.Badge, x: pub.Holder, y: pub.Holder) -> string =>
    $"{a == b} {a.equals(b)} {x == y} {x.equals(y)} {x.hash_code() == y.hash_code()}";

const collections = func(items: List<pub.Account>) -> string {
    let counts = map.create<pub.Account, int>();
    for (let item in items) {
        counts.set(item, item.secret);
    }
    counts.set(pub.account(1, 2), 20);
    let found = -1;
    for (let i = 0; i < items.length; i++) {
        if (items[i] == pub.account(3, 4)) {
            found = i;
        }
    }
    return $"{found} {items} {counts.size()} {counts.require(pub.account(1, 2))}";
};

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        console.print_line($"{shape(pub.box(5))} {shape(pub.named(1, 4))} {shape(pub.Shape.Dot)}");
        console.print_line(letter(pub.glyph('q', 1.0)));
        console.print_line(optional(pub.account(4, 5), pub.holder(1, "n")));
        console.print_line(optional(nil, pub.holder(1, nil)));
        console.print_line(equality(pub.badge(13), pub.badge(23), pub.holder(13, "a"), pub.holder(3, "a")));
        console.print_line(equality(pub.badge(13), pub.badge(14), pub.holder(13, "a"), pub.holder(3, nil)));
        console.print_line(collections(pub.accounts()));
        return program.ExitCode.Ok;
    };
);
'''
PATTERN_AGAIN = '''import Lib.Pub as pub;

let Again = module (
    export const Account = pub.Account;
);
'''
PATTERN_INNER = '''let Inner = module (
    export let Core = module (
        export const Cell = record (row: int, column: int);

        export const cell = func(row: int, column: int) -> Cell => Cell(row, column);
    );
);
'''
PATTERN_ROUTES = '''import Std.Io.Console as console;
import Std.Program as program;
import Lib.Again as again;
import Lib.Deep.Inner as inner;
import * from Lib.Pub;
import { Outer as Wrapper } from Lib.Pub;

const promoted = func(a: Account) -> int => match (a) {
    Account(id, secret) => id * secret,
};

const listed = func(w: Wrapper) -> int => match (w) {
    Wrapper { inner: Account(id, _), label } => id,
};

const reexported = func(a: again.Account) -> int => match (a) {
    again.Account(id, secret) => id - secret,
};

const deep = func(c: inner.Core.Cell) -> int => match (c) {
    inner.Core.Cell { row, column: 0 } => row,
    inner.Core.Cell(row, column) => row + column,
};

export let Main = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        console.print_line($"{promoted(account(5, 6))} {listed(outer(7))} {reexported(account(9, 4))}");
        console.print_line($"{deep(inner.Core.cell(4, 0))} {deep(inner.Core.cell(4, 1))}");
        return program.ExitCode.Ok;
    };
);
'''

# Expected output of each program, the same by every route, build and mode.
PATTERN_PROGRAMS = {
    'matches': (PATTERN_MATCHES, '4 8 3\n2 -2 12\n22 5 6 0\n2 5 -1 2\nx 2y 5 -5\n1 6\n1 2 3 4\n0 8 10\n'),
    'places': (PATTERN_PLACES,
               'Pub.Counter(count: 10, label: c, weight: 2.0) '
               'Pub.Line(start: Pub.Counter(count: 15, label: s, weight: 1.5), mark: m) '
               'Pub.Counter(count: 6, label: c, weight: 0.5)\n'
               'true false true 994 Pub.Outer(inner: Pub.Account(id: 3, secret: 30), label: z)\n'
               'false true false 994 Pub.Outer(inner: Pub.Account(id: 3, secret: 30), label: z)\n'
               'Pub.Account(id: 6, secret: 8) Pub.Glyph(letter: q, weight: 1.5) '
               'Pub.Options(name: w, level: 3, tag: nil) Pub.Pair<int32, string>(first: 4, second: v)\n'
               '{"id":1,"secret":2}\nPub.Account(id: 3, secret: 4)\n'),
    'smoke': (PATTERN_SMOKE,
              'box 5 named 2 4 dot\nq true 113\n4 n false\n-1 none true\n'
              'true true true true true\nfalse false false false false\n'
              '1 [Pub.Account(id: 1, secret: 2), Pub.Account(id: 3, secret: 4)] 2 20\n'),
}


class RecordPatternAcrossFilesTests(unittest.TestCase):
    """A record declared in another file is matched by every record pattern, assigned in place, borrowed,
    copied, compared, printed and encoded as one declared in the program: imported from source under an
    import root, from a prebuilt .nir module, and in one file with the record declared after its uses.
    The library constructs the values, so nothing in the program resolves the record before the uses that
    need its components. Each route runs optimized and unoptimized, at tiers 0, 1 and 2 with native code
    off and on, and with tiering eager, to the same output."""

    BUILDS = ([], ['--no-optimize'])
    MODES = [(['--tier=0'], {}), (['--tier=1'], {}), (['--tier=2', '--jit=off'], {}),
             *([(['--tier=2', '--jit=on'], {}), (['--jit=on'], {'NEURA_TIER_EAGER': '1'})] if os.name != 'nt' else [])]

    def runs(self, directory, source, expected, *flags):
        for build in self.BUILDS:
            image = directory / ('-'.join([source.stem, *build]) + '.nvr')
            result = run('build', *flags, *build, str(source), '-o', str(image), cwd=directory)
            self.assertEqual(result.returncode, 0, result.stderr)
            for mode, env in self.MODES:
                with self.subTest(build=build, mode=mode, env=env):
                    result = run('run', *mode, str(image), cwd=directory, env=env)
                    self.assertEqual((result.returncode, result.stderr), (0, ''))
                    self.assertEqual(result.stdout, expected)

    def library(self, directory):
        (directory / 'lib' / 'deep').mkdir(parents=True)
        (directory / 'lib' / 'pub.nra').write_text(PATTERN_LIBRARY)
        (directory / 'lib' / 'again.nra').write_text(PATTERN_AGAIN)
        (directory / 'lib' / 'deep' / 'inner.nra').write_text(PATTERN_INNER)

    def test_from_source_from_nir_and_in_one_file(self):
        with tempfile.TemporaryDirectory() as scratch:
            directory = pathlib.Path(scratch)
            self.library(directory)
            result = run('emit-ir', 'lib/pub.nra', '-o', 'pub.nir', cwd=directory)
            self.assertEqual(result.returncode, 0, result.stderr)
            imported = 'import Lib.Pub as pub;\n'
            for name, (text, expected) in PATTERN_PROGRAMS.items():
                self.assertIn(imported, text)
                with self.subTest(program=name, route='source'):
                    (directory / (name + '.nra')).write_text(text)
                    self.runs(directory, directory / (name + '.nra'), expected, '-I', '.')
                # The smoke program has no record pattern: it runs from source only.
                if name == 'smoke':
                    continue
                with self.subTest(program=name, route='nir'):
                    (directory / (name + '-nir.nra')).write_text(
                        text.replace(imported, 'import "pub.nir".Pub as pub;\n'))
                    self.runs(directory, directory / (name + '-nir.nra'), expected)
                with self.subTest(program=name, route='one file'):
                    (directory / (name + '-one.nra')).write_text(
                        text.replace(imported, '').replace('pub.', 'Pub.') + '\n' + PATTERN_LIBRARY)
                    self.runs(directory, directory / (name + '-one.nra'), expected)

    def test_an_internal_component_through_a_nir_module(self):
        # The library's .Internal holds for a record of a prebuilt module as for one from source.
        with tempfile.TemporaryDirectory() as scratch:
            directory = pathlib.Path(scratch)
            self.library(directory)
            result = run('emit-ir', 'lib/pub.nra', '-o', 'pub.nir', cwd=directory)
            self.assertEqual(result.returncode, 0, result.stderr)
            arms = {'pub.Vault(id, secret) => id + secret,': True, 'pub.Vault { id, secret: _ } => id,': True,
                    'pub.Vault(id, _) => id,': False, 'pub.Vault { id } => id,': False}
            for arm, refused in arms.items():
                with self.subTest(arm=arm):
                    (directory / 'hidden.nra').write_text(
                        'import "pub.nir".Pub as pub;\n\nconst read = func(v: pub.Vault) -> int => match (v) {\n    '
                        + arm + '\n};\n')
                    result = run('check', 'hidden.nra', cwd=directory)
                    self.assertEqual(result.returncode, 1 if refused else 0, result.stderr)
                    self.assertEqual('error[E0911]' in result.stderr, refused, result.stderr)

    def test_through_promotion_a_listed_name_a_reexport_and_nested_modules(self):
        with tempfile.TemporaryDirectory() as scratch:
            directory = pathlib.Path(scratch)
            self.library(directory)
            (directory / 'routes.nra').write_text(PATTERN_ROUTES)
            self.runs(directory, directory / 'routes.nra', '30 7 5\n4 5\n', '-I', '.')


if __name__ == '__main__':
    sys.argv = sys.argv[:1]
    unittest.main()
