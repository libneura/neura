#!/usr/bin/env python3
"""The character type `char` (docs/lang/Types.md, Characters): one Unicode
scalar value, which the converter gives one uint32 word.

Each program is built optimized and with --no-optimize, and through its
`.nir`, and each image runs twice in tiers 0, 1 and 2 and with the JIT on
and off; every run must print the expected text, and the traps must trap
with the reason of Std.Core.Character. Checked:
  * literals (`'A'`, `'é'`, escapes), the first and last scalar of each
    plane, U+0000, U+D7FF and U+E000;
  * `as` to and from uint32, and the trap of a surrogate and of a value
    above U+10FFFF;
  * `==`, `<`, `hash_code()`, `equals`, `to_string()` (UTF-8 of one to four
    bytes) and interpolation;
  * ranges that skip the surrogate block, with steps forward and back;
  * companion members (`c.is_letter()`), Optional<char> factories, a
    generic function, `Ordered<char>`, arrays, lists, sets, map keys and
    `match.is` on an `any` (tag 15);
  * the `.nir` of a program that uses `char` has the minor version
    `nir_char_minor` (src/neura-ir/nir_format.hpp), and one that does not
    keeps a lower version.

Usage: characters.py <neura>
"""
import os
import pathlib
import re
import subprocess
import sys
import tempfile
import unittest

NEURA = pathlib.Path(sys.argv[1]).resolve()
# The minor version that adds `char`, read from the one constant the writer
# and the reader use, so that renumbering it changes no test.
CHAR_MINOR = int(re.search(r"nir_char_minor = (\d+);", (pathlib.Path(__file__).resolve().parents[2] / "src" /
                           "neura-ir" / "nir_format.hpp").read_text(encoding="utf-8")).group(1))
# The NVR minor version from which NAME marks a char word.
CHAR_NVR_MINOR = int(re.search(r"char_names_minor_version = (\d+);",
                               (pathlib.Path(__file__).resolve().parents[2] / "src" /
                                "nvr" / "image.hpp").read_text(encoding="utf-8")).group(1))

# NEURA_TEST_TIMEOUT_SCALE comes from CMake (docs/ContinuousIntegration.md).
TIMEOUT = 120 * int(os.environ.get('NEURA_TEST_TIMEOUT_SCALE', '1'))
RUNS = [['--tier=0'], ['--tier=1'], ['--tier=2'], ['--tier=2', '--jit=off']]
if os.name != 'nt':
    RUNS.append(['--tier=2', '--jit=on'])

HEADER = """import * from Std.Core.Arithmetic;
import * from Std.Core.Optional;
import * from Std.Core.Ordering;
import Std.Collections.Map as hash_map;
import Std.Collections.Set as hash_set;
import Std.Core.Character as character;
import Std.Core.Optional as optional;
import Std.Io.Console as console;
import Std.Program as program;

const identity = func<T>(value: T) -> T => value;
const largest = func<T: Ordered<T>>(a: T, b: T) -> T => if (T.compare(a, b) == Ordering.Less) b else a;
const kind = func(value: any) -> string => match.is (value) {
    c: char => "char " + c.to_string(),
    u: uint32 => "uint32 " + u.to_string(),
    _ => "other",
};

export let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
"""
FOOTER = """        return program.ExitCode.Ok;
    };
);
"""

PROGRAMS = {
    # A `char` formats as text: width, alignment and `?`; an integer
    # presentation such as `x` or `c` is E0486, checked in test_format_specs.
    'formatting': ("""
        let c: char = ((args.length as uint32) + 233) as char;
        console.print_line($"[{c}] [{c:>3}] [{c:<2}|] [{c:?}] [{c:s}]");
""", """[é] [  é] [é |] ["é"] [é]
"""),
    'literals': ("""
        let a = 'A';
        let e: char = '\\u{E9}';
        console.print_line(a.to_string() + e.to_string() + '€'.to_string() + '\\u{1F600}'.to_string());
        console.print_line($"{(a as uint32)} {(e as uint32)} {('\\n' as uint32)} {('\\'' as uint32)} {('\\x7F' as uint32)}");
        console.print_line($"{a == 'A'} {a != e} {a < e} {'\\u{FFFF}' < '\\u{10000}'} {a <= 'A'} {e >= 'z'}");
        console.print_line($"{a.hash_code()} {e.equals('é')} {e} {a.to_string().byte_length}");
        console.print_line($"{typeof(a).kind} {typeof(a).name}");
""", """Aé€\U0001F600
65 233 10 39 127
true true true true true true
65 true é 1
Char char
"""),
    'boundaries': ("""
        let all: char[] = ['\\0', '\\u{7F}', '\\u{80}', '\\u{7FF}', '\\u{800}', '\\u{D7FF}', '\\u{E000}', '\\u{FFFF}',
                           '\\u{10000}', '\\u{1FFFF}', '\\u{20000}', '\\u{2FFFF}', '\\u{30000}', '\\u{EFFFF}',
                           '\\u{F0000}', '\\u{FFFFF}', '\\u{100000}', '\\u{10FFFF}'];
        let text = "";
        for (let c in all) {
            text += (c as uint32).to_string() + ":" + c.to_string().byte_length.to_string() + " ";
        }
        console.print_line(text);
        let u: uint32 = 1114111;
        let low: uint32 = 55295;
        let high: uint32 = 57344;
        console.print_line($"{((u as char) as uint32)} {((low as char) as uint32)} {((high as char) as uint32)}");
        let planes = "";
        for (let p: uint32 = 0; p < 17; p += 1) {
            let first = (p * 65536) as char;
            let last_scalar = (p * 65536 + 65535) as char;
            let bytes = first.to_string().byte_length + last_scalar.to_string().byte_length;
            planes += $"{(first as uint32) + (last_scalar as uint32) - p * 131072}:{bytes} ";
        }
        console.print_line(planes);
""", "0:1 127:1 128:2 2047:2 2048:3 55295:3 57344:3 65535:3 65536:4 131071:4 131072:4 196607:4 196608:4 "
         "983039:4 983040:4 1048575:4 1048576:4 1114111:4 \n1114111 55295 57344\n"
         "65535:4 65535:8 65535:8 65535:8 65535:8 65535:8 65535:8 65535:8 65535:8 65535:8 65535:8 65535:8 65535:8 65535:8 65535:8 65535:8 65535:8 \n"),
    'ranges': ("""
        let text = "";
        for (let c in 'a' .. 'e') {
            text += c.to_string();
        }
        for (let c: char in 'x' ..= 'z') {
            text += c.to_string();
        }
        console.print_line(text);
        let across = '\\u{D7FE}' ..= '\\u{E001}';
        console.print_line($"{across.length} {(across[1] as uint32)} {(across[2] as uint32)} {('\\u{D7FF}' ..= '\\u{E000}').length}");
        let codes = "";
        for (let c in '\\u{D7FC}' ..= '\\u{E003}' : 2) {
            codes += (c as uint32).to_string() + ",";
        }
        let stepped = '\\u{E003}' ..= '\\u{D7FC}' : -3;
        for (let c in stepped) {
            codes += (c as uint32).to_string() + ",";
        }
        console.print_line(codes);
        let back = "";
        for (let c in 'z' ..= 'v' : -1) {
            back += c.to_string();
        }
        console.print_line(back + " " + ('e' ..= 'a' : -2).length.to_string() + " " + ('b' .. 'b').length.to_string());
""", "abcdxyz\n4 55295 57344 2\n55292,55294,57344,57346,57347,57344,55293,\nzyxwv 3 0\n"),
    'library': ("""
        let e = '\\u{E9}';
        let t = "\\u{E9}";
        console.print_line($"{e.is_letter()} {e.to_upper()} {'a'.compare_to('b')} {character.compare('b', 'a')}");
        console.print_line($"{e.get_type()} {'7'.digit(10)} {'\\u{1F600}'.char_count()} {'\\u{1F600}'.utf8_length()}");
        console.print_line($"{identity('Z')} {largest('q', 'p')} {character.of(65)} {kind('q')} {kind(113 as uint32)}");
        console.print_line($"{optional.equals(character.try_of(65), Optional<char>.Some('A'))} "
            + $"{optional.equals(character.try_of(55296), Optional<char>.None)} "
            + $"{optional.equals(character.from_text(t), Optional<char>.Some(e))}");
        let set = hash_set.create<char>();
        console.print_line($"{set.add('a')} {set.add('a')} {set.add('b')} {set.size()}");
        let map = hash_map.create<char, int>();
        map.put('x', 1);
        map.put('\\u{10FFFF}', 2);
        console.print_line($"{optional.value_or(map.get('\\u{10FFFF}'), 0)} {optional.value_or(map.get('y'), 0)}");
        let list: List<char> = new(['c', 'a', 'b']);
        list.append('d');
        console.print_line($"{list[0]}{list[3]} {list.length}");
""", "true É Less Greater\nLowercaseLetter 7 2 4\nZ q A char q uint32 113\ntrue true true\n"
     "true false true 2\n2 0\ncd 4\n"),
}

# Neura has no hexadecimal integer literal: 55296 is 0xD800, 57343 0xDFFF
# and 1114112 0x110000.
TRAPS = {'surrogate-low': 55296, 'surrogate-high': 57343, 'above-maximum': 1114112}


class CharacterTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.root = pathlib.Path(self.directory.name)

    def tearDown(self):
        self.directory.cleanup()

    def neura(self, *arguments, check=True):
        result = subprocess.run([str(NEURA), *map(str, arguments)], cwd=self.root, capture_output=True,
                                text=True, encoding='utf-8', timeout=TIMEOUT)
        if check and result.returncode != 0:
            self.fail(f'neura {" ".join(map(str, arguments))} exited {result.returncode}\n{result.stderr}')
        return result

    def images(self, name, body):
        source = self.root / f'{name}.nra'
        source.write_text(HEADER + body + FOOTER, encoding='utf-8')
        self.neura('build', source, '-o', f'{name}.nvr')
        self.neura('build', '--no-optimize', source, '-o', f'{name}-unoptimized.nvr')
        self.neura('emit-ir', source, '-o', f'{name}.nir')
        self.neura('build', f'{name}.nir', '-o', f'{name}-nir.nvr')
        return [f'{name}.nvr', f'{name}-unoptimized.nvr', f'{name}-nir.nvr']

    def test_programs(self):
        for name, (body, expected) in PROGRAMS.items():
            with self.subTest(program=name):
                for image in self.images(name, body):
                    for run in RUNS:
                        for _ in range(2):
                            result = self.neura('run', *run, image)
                            self.assertEqual(result.stdout, expected, f'{image} {run}')

    def test_traps(self):
        for name, value in TRAPS.items():
            with self.subTest(trap=name):
                # The value is known only at run time, so the conversion is
                # not folded; the line printed first shows the program ran
                # up to it, and nothing after it.
                body = (f'        let u: uint32 = (args.length as uint32) + {value};\n'
                        '        console.print_line("before " + u.to_string());\n'
                        '        console.print_line((u as char).to_string());\n'
                        '        console.print_line("after");\n')
                for image in self.images(name, body):
                    for run in RUNS:
                        result = self.neura('run', *run, image, check=False)
                        self.assertNotEqual(result.returncode, 0, f'{image} {run}')
                        self.assertEqual(result.stdout.replace('\r\n', '\n'), f'before {value}\n', f'{image} {run}')
                        self.assertIn('trap: explicit program failure', result.stderr, f'{image} {run}')
                        self.assertIn('invalid argument: not a Unicode scalar value', result.stderr, f'{image} {run}')

    def test_named_values_convert_at_run_time(self):
        # A literal expression converted with `as` is checked when the
        # program compiles (E0424). A named value is no literal expression:
        # its conversion, even of a constant, traps when it runs, on every
        # image and tier, optimized or not.
        cases = {
            'uint8': ('let value = 300;', 'value as uint8', 'trap: source arithmetic failure'),
            'uint32': ('let value = -1;', 'value as uint32', 'trap: source arithmetic failure'),
            'char': ('last value: uint32 = 55296;', 'value as char', 'invalid argument: not a Unicode scalar value'),
        }
        for name, (binding, conversion, trap) in cases.items():
            with self.subTest(target=name):
                body = (f'        {binding}\n        console.print_line("before");\n'
                        f'        console.print_line(({conversion}).to_string());\n')
                for image in self.images(f'named-{name}', body):
                    for run in RUNS:
                        result = self.neura('run', *run, image, check=False)
                        self.assertNotEqual(result.returncode, 0, f'{image} {run}')
                        self.assertEqual(result.stdout.replace('\r\n', '\n'), 'before\n', f'{image} {run}')
                        self.assertIn(trap, result.stderr, f'{image} {run}')

    def test_nir_version(self):
        def minor(name, body):
            source = self.root / f'{name}.nra'
            source.write_text(body, encoding='utf-8')
            self.neura('emit-ir', source, '-o', f'{name}.nir')
            data = (self.root / f'{name}.nir').read_bytes()
            self.assertEqual(data[:4], b'NEIR')
            return int.from_bytes(data[6:8], 'little')
        self.assertEqual(minor('with-char', "let c: char = 'A';\n"), CHAR_MINOR)
        self.assertLess(minor('without-char', 'let n: uint32 = 65;\n'), CHAR_MINOR)

    def test_image_version(self):
        # An image whose NAME section marks a char word declares NVR 1.18;
        # one without the section, or without a char, keeps its lower
        # version. A reader runs the marked image declared at 1.16 too:
        # NAME is not read by execution.
        def minor(path):
            data = (self.root / path).read_bytes()
            self.assertEqual(data[:4], b'NEUR')
            return int.from_bytes(data[6:8], 'little')
        body = '        let c: char = (65 + (args.length as uint32)) as char;\n        console.print_line(c.to_string());\n'
        source = self.root / 'version.nra'
        source.write_text(HEADER + body + FOOTER, encoding='utf-8')
        self.neura('build', source, '-o', 'marked.nvr')
        self.neura('build', '--no-source-map', source, '-o', 'unmarked.nvr')
        self.assertEqual(minor('marked.nvr'), CHAR_NVR_MINOR)
        self.assertLess(minor('unmarked.nvr'), CHAR_NVR_MINOR)
        plain = self.root / 'plain.nra'
        plain.write_text(HEADER + '        console.print_line("A");\n' + FOOTER, encoding='utf-8')
        self.neura('build', plain, '-o', 'plain.nvr')
        self.assertLess(minor('plain.nvr'), CHAR_NVR_MINOR)
        data = (self.root / 'marked.nvr').read_bytes()
        # 1.17 is reserved by another step of the revision and refused by the
        # loader, so the older version is the one before it.
        (self.root / 'older.nvr').write_bytes(data[:6] + (CHAR_NVR_MINOR - 2).to_bytes(2, 'little') + data[8:])
        for image in ('marked.nvr', 'unmarked.nvr', 'older.nvr'):
            self.assertEqual(self.neura('run', image).stdout.replace('\r\n', '\n'), 'A\n', image)

    def test_a_char_only_in_an_any_needs_no_newer_image(self):
        # A char that only reaches an `any` carries the tag 15, which the
        # converter writes as a constant and no runtime interprets
        # (docs/runtime/NVR.md, Types): the image declares the version the
        # same program declares with a uint32 there, marks no word, and so
        # runs on a runtime older than char.
        def minor(path):
            return int.from_bytes((self.root / path).read_bytes()[6:8], 'little')
        images = {}
        for name, value in (('held', "'Z'"), ('number', '90u32')):
            source = self.root / f'{name}.nra'
            source.write_text('import Std.Io.Console as console;\nimport Std.Program as program;\n'
                              'const kind = func(value: any) -> string => match.is (value) {\n'
                              '    u: uint32 => "uint32 " + u.to_string(),\n    _ => "other",\n};\n'
                              'let App = module:program.Entry (\n'
                              '    export override let main = func(args: string[]) -> program.ExitCode {\n'
                              f'        let held: any = {value};\n'
                              '        console.print_line(kind(held));\n' + FOOTER, encoding='utf-8')
            self.neura('build', '--no-optimize', source, '-o', f'{name}.nvr')
            images[name] = self.neura('run', f'{name}.nvr').stdout.replace('\r\n', '\n')
        self.assertEqual(images, {'held': 'other\n', 'number': 'uint32 90\n'})
        self.assertEqual(minor('held.nvr'), minor('number.nvr'))
        self.assertLess(minor('held.nvr'), CHAR_NVR_MINOR)

    def test_format_specs(self):
        for spec in ('x', 'c', 'd'):
            with self.subTest(spec=spec):
                source = self.root / 'spec.nra'
                source.write_text(HEADER + '        let c: char = (args.length as uint32 + 65) as char;\n'
                                  '        console.print_line($"{c:' + spec + '}");\n' + FOOTER, encoding='utf-8')
                result = self.neura('check', source, check=False)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn('error[E0486]: format specification is invalid for the argument type', result.stderr)

    def test_decompile(self):
        # With the NAME section, the decompiler shows a char word's type as
        # `char` and a constant stored in it as a character literal, escaped
        # where a literal escapes it; these come from the names, not the
        # circuit. Without names the word is the uint32 the image holds.
        body = ("        let letter: char = '\\u{E9}';\n        let mark = '\\u{202E}';\n"
                "        console.print_line(letter.to_string() + mark.to_string());\n")
        source = self.root / 'decompiled.nra'
        source.write_text(HEADER + body + FOOTER, encoding='utf-8')
        self.neura('build', '--no-optimize', source, '-o', 'named.nvr')
        self.neura('build', '--no-optimize', '--no-source-map', source, '-o', 'stripped.nvr')
        named = self.neura('decompile', 'named.nvr').stdout
        self.assertIn('s1:char(letter) s2:char(mark)', named)
        self.assertIn("s1 := '\u00e9', s2 := '\\u{202E}'", named)
        self.assertNotIn('$char', named)
        for stripped in (self.neura('decompile', 'stripped.nvr').stdout,
                         self.neura('decompile', '--no-provenance', 'named.nvr').stdout):
            self.assertIn('s1:uint32 s2:uint32', stripped)
            self.assertIn('s1 := 233, s2 := 8238', stripped)
            self.assertNotIn(':char', stripped)

    def test_forged_values(self):
        # A `char` that is no scalar value cannot be written in source, and
        # the .nir reader refuses one as a literal; an image can still hold
        # one, as the uint32 word it is. Each consumer of a forged word
        # answers or traps, the same on every tier, and never reads out of
        # bounds. 1114109 (U+10FFFD) is replaced in the image's constant.
        groups = {
            'to_string': ('console.print_line(forged.to_string());', 'trap: text is not valid UTF-8'),
            'interpolation': ('console.print_line($"[{forged}]");', 'trap: text is not valid UTF-8'),
            'classification': ('console.print_line(forged.is_letter().to_string() + '
                               'forged.is_whitespace().to_string());', 'falsefalse\n'),
            'case': ('console.print_line((forged.to_upper() as uint32).to_string());',
                     'invalid argument: not a Unicode scalar value'),
            'digit': ('console.print_line(forged.digit(10).to_string());', '-1\n'),
            'comparison': ("console.print_line((forged < 'a').to_string() + (forged == 'a').to_string());",
                           'falsefalse\n'),
            'hashing': ('let set = hash_set.create<char>(); console.print_line((forged.hash_code() == '
                        '(forged as uint32) && set.add(forged) && set.contains(forged)).to_string());', 'true\n'),
            'building': ('let built = string_builder.create(); built.append_value(forged); '
                         'console.print_line(built.to_string());', 'trap: text is not valid UTF-8'),
            'range': ("let count: uint32 = 0; for (let c in forged ..= forged) { count += 1; } "
                      "console.print_line(count.to_string());", None),
        }
        values = {55296: '00d80000', 1114112: '00001100', 4294967295: 'ffffffff'}
        imports = 'import Std.Core.StringBuilder as string_builder;\n'
        header = HEADER.replace('\nconst identity', "\nlet forged: char = '\\u{10FFFD}';\nconst identity", 1)
        for name, (statement, expected) in groups.items():
            source = self.root / f'forged-{name}.nra'
            source.write_text(imports + header + '        console.print_line("before");\n        ' + statement + '\n' +
                              FOOTER, encoding='utf-8')
            self.neura('build', '--no-optimize', source, '-o', f'forged-{name}.nvr')
            assembly = self.neura('disassemble', f'forged-{name}.nvr').stdout
            self.assertEqual(assembly.count('bytes fdff1000'), 1, name)
            for value, encoded in values.items():
                with self.subTest(consumer=name, value=value):
                    forged = self.root / f'forged-{name}-{value}.nasm'
                    forged.write_text(assembly.replace('bytes fdff1000', 'bytes ' + encoded), encoding='utf-8')
                    image = f'forged-{name}-{value}.nvr'
                    self.neura('assemble', forged, '-o', image)
                    outcomes = set()
                    for run in RUNS:
                        for _ in range(2):
                            result = self.neura('run', *run, image, check=False)
                            outcome = (result.returncode, result.stdout.replace('\r\n', '\n'),
                                       result.stderr.split(' in function')[0].split(': ', 1)[-1])
                            outcomes.add(outcome)
                    self.assertEqual(len(outcomes), 1, outcomes)
                    code, stdout, stderr = outcomes.pop()
                    self.assertTrue(stdout.startswith('before\n'), stdout)
                    if expected is None and value == 4294967295:
                        # Stepping past the uint32 end is checked arithmetic.
                        self.assertNotEqual(code, 0)
                        self.assertIn('arithmetic failure', stderr)
                    elif expected is None:
                        # The range holds the one forged value, or none
                        # when it is not above the scalar values' end.
                        self.assertEqual(code, 0, stderr)
                    elif expected.endswith('\n'):
                        self.assertEqual((code, stdout), (0, 'before\n' + expected), stderr)
                    else:
                        self.assertNotEqual(code, 0)
                        self.assertIn(expected, stderr)
        # The reader refuses a forged literal.
        source = self.root / 'literal.nra'
        source.write_text("let c: char = '\\u{100000}';\n", encoding='utf-8')
        self.neura('emit-ir', '--no-optimize', source, '-o', 'literal.nir')
        data = (self.root / 'literal.nir').read_bytes()
        old = (7).to_bytes(4, 'little') + b'1048576'
        self.assertEqual(data.count(old), 1)
        (self.root / 'forged.nir').write_bytes(data.replace(old, (5).to_bytes(4, 'little') + b'55296'))
        refused = self.neura('build', 'forged.nir', '-o', 'forged.nvr', check=False)
        self.assertNotEqual(refused.returncode, 0)
        self.assertIn("character literal '55296' is not a Unicode scalar value", refused.stderr)


if __name__ == '__main__':
    unittest.main(argv=sys.argv[:1])
