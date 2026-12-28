#!/usr/bin/env python3
"""Exhaustiveness and reachability of the unified match (docs/lang/Types.md,
Match), table-driven.

Each row is a subject type, the arms of a `match` on a parameter of that
type, and what `neura check` must say: nothing, E0410 naming the value that
no arm covers, E0491 at the unreachable arm with the earlier arm that
covers it, or another error with a part of its message. The declarations below are shared by every row. Guards never
count toward exhaustiveness, so each row with a guard is also checked with
the guard's arm alone in its place.

Usage: coverage.py <neura>
"""
import os
import pathlib
import subprocess
import sys
import tempfile
import unittest

NEURA = pathlib.Path(sys.argv[1]).resolve()
TIMEOUT = 120 * int(os.environ.get('NEURA_TEST_TIMEOUT_SCALE', '1'))

DECLARATIONS = '''
let Shape = class ( export let sides: int = 0; );
let Circle = class : Shape ( export let radius: int = 1; );
const Square = class : Shape ( );
const Closed = class ( export let size: int = 0; );
let Named = interface ( let name = func -> string; );
const Light = enum (Red, Yellow, Green);
const Reply = enum (Text(string), Code(int), Empty);
const Point = record (x: int, y: int);
'''

OK = None

# (subject type, arms, expected): expected is OK, ('E0410', text in the
# message), or ('E0491', 1-based index of the unreachable arm).
ROWS = [
    # Integers: a literal never lists every int32; `_` or a binding does.
    ('int', '0 => 1, 1 => 2,', ('E0410', "'2' is not covered")),
    ('int', '0 => 1, 2 => 2,', ('E0410', "'1' is not covered")),
    ('int', '0 => 1, _ => 2,', OK),
    ('int', '0 => 1, n: int => n,', OK),
    ('int', '-1 => 1, 0 => 2, 1 => 3,', ('E0410', "'2' is not covered")),
    ('uint8', '0 => 1,', ('E0410', "'1' is not covered")),
    # A literal's key is its value, however it is spelled.
    ('int', "16 => 1, 1'6 => 2, _ => 3,", ('E0491', 2)),
    ('int', '0 => 1, -0 => 2, _ => 3,', ('E0491', 2)),
    ('int64', '16 => 1, 16s64 => 2, _ => 3,', ('E0491', 2)),
    ('uint8', ''.join(f'{i} => 1, ' for i in range(255)), ('E0410', "'255' is not covered")),
    # The key is the value, never the spelling: leading zeros and a suffix
    # repeat a value, and a respelled value still covers it.
    ('int8', '10 => 1, 010 => 2, _ => 3,', ('E0491', 2)),
    ('int8', '10 => 1, 10s8 => 2, _ => 3,', ('E0491', 2)),
    ('int8', '-5 => 1, -0005 => 2, _ => 3,', ('E0491', 2)),
    ('int8', '0 => 1, 00 => 2, -0 => 3, _ => 4,', ('E0491', 2)),
    ('uint8', ''.join(f'{"0010" if i == 10 else i} => 1, ' for i in range(256)), OK),
    ('uint8', ''.join(f'{i} => 1, ' for i in range(256) if i != 11) + '010 => 2,', ('E0491', 256)),
    # A string's key is its decoded bytes: an escape is its character, and
    # no Unicode normalisation applies (a composed and a decomposed letter
    # are two values, as `==` compares them).
    ('string', '"A" => 1, "\\x41" => 2, _ => 3,', ('E0491', 2)),
    ('string', '"A" => 1, "\\u{41}" => 2, _ => 3,', ('E0491', 2)),
    ('string', '"\\n" => 1, "\\x0A" => 2, _ => 3,', ('E0491', 2)),
    ('string', '"\u00e9" => 1, "e\\u{301}" => 2, _ => 3,', OK),
    # A character's key is its code point: an escape is its character.
    ('char', "'b' => 1, '\\u{62}' => 2, _ => 3,", ('E0491', 2)),
    ('char', "'b' => 1, '\\x62' => 2, _ => 3,", ('E0491', 2)),
    ('char', "'\\n' => 1, '\\u{A}' => 2, _ => 3,", ('E0491', 2)),
    ('char', "'\u00e9' => 1, '\\u{E9}' => 2, _ => 3,", ('E0491', 2)),
    ('char', "'a' => 1, 'b' => 2,", ('E0410', ", '\\u{0}' is not covered")),
    ('char', "'a' => 1, c: char => 2,", OK),
    # A literal takes the type of the value it matches.
    ('uint8', '300 => 1, _ => 2,', ('E0424', 'outside the range of uint8')),
    ('uint8', '-1 => 1, _ => 2,', ('E0424', 'outside the range of uint8')),
    # An 8-bit integer can list every value; a 16-bit one never is listed.
    ('uint8', ''.join(f'{i} => 1, ' for i in range(256)), OK),
    ('uint8', ''.join(f'{i} => 1, ' for i in range(256)) + '_ => 2,', ('E0491', 257)),
    ('int8', ''.join(f'{i} => 1, ' for i in range(-128, 128) if i != 77), ('E0410', "'77' is not covered")),
    ('int16', ''.join(f'{i} => 1, ' for i in range(-128, 128)), ('E0410', "'128' is not covered")),
    # Strings.
    ('string', '"" => 1, "a" => 2,', ('E0410', ', "b" is not covered')),
    ('string', '"a" => 1,', ('E0410', ', "" is not covered')),
    ('string', '"a" => 1, _ => 2,', OK),
    # Booleans: both arms are exhaustive, and `_` after them is unreachable.
    ('bool', 'true => 1, false => 2,', OK),
    ('bool', 'true => 1,', ('E0410', "'false' is not covered")),
    ('bool', 'true => 1, false => 2, _ => 3,', ('E0491', 3)),
    ('(bool, bool)', '(true, _) => 1, (_, true) => 2,', ('E0410', "'(false, false)' is not covered")),
    ('(bool, bool)', '(true, _) => 1, (false, true) => 2, (false, false) => 3,', OK),
    # The only value that is left has the last value of a listed column.
    ('(bool, bool)', '(true, true) => 1, (true, false) => 2, (false, false) => 3, _ => 4,', OK),
    ('(bool, bool)', '(true, true) => 1, (true, false) => 2, (false, false) => 3,',
     ('E0410', "'(false, true)' is not covered")),
    # Enums without and with payloads.
    ('Light', 'Light.Red => 1, Light.Yellow => 2,', ('E0410', "missing variant 'Green'")),
    ('Light', 'Light.Red => 1, Light.Yellow => 2, Light.Green => 3,', OK),
    ('Reply', 'Reply.Text("") => 1, Reply.Code(_) => 2, Reply.Empty => 3,',
     ('E0410', "'Reply.Text(\"a\")' is not covered")),
    ('Reply', 'Reply.Text("") => 1, Reply.Text(_) => 2, Reply.Code(200) => 3, Reply.Code(_) => 4, Reply.Empty => 5,', OK),
    # Nested tuples.
    ('(Light, (bool, int))', '(Light.Red, (true, _)) => 1, (_, (false, 0)) => 2, (_, (_, _)) => 3,', OK),
    ('(Light, (bool, int))', '(Light.Red, (true, _)) => 1, (_, (false, 0)) => 2,',
     ('E0410', "'(Light.Yellow, (true, _))' is not covered")),
    # Optionals with and without the nil arm.
    ('int?', 'nil => 0, n: int => n,', OK),
    ('int?', 'n: int => n,', ('E0410', "'nil' is not covered")),
    ('int?', 'nil => 0, 1 => 1,', ('E0410', "is not covered")),
    ('Light?', 'nil => 0, Light.Red => 1, Light.Yellow => 2, Light.Green => 3,', OK),
    ('Light?', 'Light.Red => 1, Light.Yellow => 2, Light.Green => 3,', ('E0410', "'nil' is not covered")),
    ('Shape?', 'nil => 0, s: Shape => 1,', OK),
    ('Shape?', 'nil => 0, c: Circle => 1,', ('E0410', 'is not covered')),
    ('Shape?', 's: Shape => 1,', ('E0410', "'nil' is not covered")),
    ('Shape?', 'v: Circle? => 1, s: Shape => 2,', OK),
    ('Shape?', 'nil => 1, v: Circle? => 2, s: Shape => 3,', OK),
    ('Shape?', 'v: Circle? => 1, c: Circle => 2, _ => 3,', ('E0491', 2)),
    ('Shape?', 'v: Circle? => 1, nil => 2, _ => 3,', ('E0491', 2)),
    # `v: Circle?` is nil or a Circle: useless once both are covered, and in
    # an earlier arm it covers both.
    ('Shape?', 'nil => 1, s: Shape => 2, v: Circle? => 3,', ('E0491', 3)),
    ('(Shape?, Light)', '(v: Circle?, Light.Green) => 1,', ('E0410', "'(nil, Light.Red)' is not covered")),
    # Two layers: `x: P?` on a `P??` matches the present layer only.
    ('Shape??', 'nil => 0, i: Shape? => 1,', OK),
    ('Shape??', 'i: Shape? => 1, nil => 0,', OK),
    ('Shape??', 'i: Shape? => 1,', ('E0410', "'nil' is not covered")),
    ('Shape??', 'i: Shape? => 1, j: Shape? => 2, _ => 3,', ('E0491', 2)),
    ('int??', 'nil => 0, i: int? => 1,', OK),
    ('int??', 'i: int? => 1, _ => 2,', OK),
    ('any??', 'nil => 0, _: any? => 1,', OK),
    # Type patterns: an open hierarchy needs its own type, a base or `_`.
    ('Shape', 'c: Circle => 1, s: Square => 2,', ('E0410', 'non-exhaustive match on a value of type Shape')),
    ('Shape', 'c: Circle => 1, s: Shape => 2,', OK),
    ('Shape', 'c: Circle => 1, s: Shape => 2, _ => 3,', ('E0491', 3)),
    ('Shape', 's: Shape => 1, c: Circle => 2,', ('E0491', 2)),
    ('Circle', 's: Shape => 1,', OK),
    ('Closed', 'c: Closed => 1,', OK),
    ('Closed', 'Closed => 1, _ => 2,', ('E0491', 2)),
    ('class', 'c: Closed => 1,', ('E0410', 'non-exhaustive match on a value of type class')),
    ('class', 'c: Closed => 1, x: class => 2,', OK),
    ('Named', 'c: Circle => 1,', ('E0410', 'non-exhaustive match on a value of type Named')),
    ('Named', 'n: Named => 1,', OK),
    ('Named?', 'n: Named => 1,', ('E0410', "'nil' is not covered")),
    ('any', 'a: any => 1,', OK),
    ('any', 'a: any => 1, _ => 2,', ('E0491', 2)),
    ('class', 'c: class => 1, _ => 2,', ('E0491', 2)),
    ('any', 'n: int => 1, s: string => 2,', ('E0410', 'non-exhaustive match on a value of type any')),
    ('any', 'n: int => 1, m: int => 2, _ => 3,', ('E0491', 2)),
    ('any', 'n: int64 => 1, m: int32 => 2, _ => 3,', OK),
    ('any?', 'nil => 0, _ => 1,', OK),
    ('any?', 'n: int => 1, _ => 2,', OK),
    # Records: destructuring covers when every component is covered.
    ('Point', 'Point { x: 0, y } => y, Point(x, _) => x,', OK),
    ('Point', 'Point { x: 0, y } => y, Point(1, y) => y,', ('E0410', "'Point { x: 2, y: _ }' is not covered")),
    ('Point', 'Point(x, y) => 1, Point { x: 0 } => 2,', ('E0491', 2)),
    # Reachability: a repeated literal, an arm after `_`.
    ('int', '1 => 1, 2 => 2, 1 => 3, _ => 4,', ('E0491', 3)),
    ('string', '"a" => 1, "\\x61" => 2, _ => 3,', ('E0491', 2)),
    ('int', '_ => 1, 3 => 2,', ('E0491', 2)),
    ('(Light, bool)', '_ => 1, (Light.Red, true) => 2,', ('E0491', 2)),
    # Mixtures.
    ('(Shape?, bool)', '(nil, _) => 0, (s: Shape, true) => 1, (c: Circle, false) => 2,',
     ('E0410', 'is not covered')),
    ('(Shape?, bool)', '(nil, _) => 0, (s: Shape, true) => 1, (_: Shape, false) => 2,', OK),
    ('(Reply, int?)', '(Reply.Code(0), nil) => 0, (_, nil) => 1, (Reply.Text(t), n: int) => 2, (_, 5) => 3,',
     ('E0410', "is not covered")),
]

GUARDED = [
    # A guarded arm covers nothing: with its guard the match is not
    # exhaustive, without it it is.
    ('bool', 'true => 1, false if 1 > 0 => 2,', 'true => 1, false => 2,'),
    ('Shape?', 'nil => 0, s: Shape if s.sides > 0 => 1,', 'nil => 0, s: Shape => 1,'),
    ('Light', 'Light.Red => 1, Light.Yellow => 2, Light.Green if true => 3,',
     'Light.Red => 1, Light.Yellow => 2, Light.Green => 3,'),
]


def check(subject, arms):
    source = DECLARATIONS + f'const f = func(v: {subject}) -> int => match (v) {{\n'
    lines = [arm.strip() + (',' if not arm.strip().endswith(',') else '') for arm in split_arms(arms)]
    for line in lines:
        source += '    ' + line + '\n'
    source += '};\n'
    with tempfile.TemporaryDirectory() as scratch:
        path = pathlib.Path(scratch) / 'coverage.nra'
        path.write_text(source, encoding='utf-8')
        result = subprocess.run([str(NEURA), 'check', str(path)], capture_output=True, encoding='utf-8',
                                timeout=TIMEOUT, env={**os.environ, 'NEURA_GPU': 'off', 'COLUMNS': '200'})
    return result, source, DECLARATIONS.count('\n') + 2


def split_arms(arms):
    """The arms of `arms`, split at the commas outside brackets and strings."""
    result, depth, current, quoted = [], 0, '', False
    for index, char in enumerate(arms):
        if quoted:
            current += char
            if char == '"' and arms[index - 1] != '\\':
                quoted = False
            continue
        if char == '"':
            quoted = True
        elif char in '([{':
            depth += 1
        elif char in ')]}':
            depth -= 1
        if char == ',' and depth == 0:
            result.append(current)
            current = ''
            continue
        current += char
    if current.strip():
        result.append(current)
    return result


class CoverageTests(unittest.TestCase):
    def test_rows(self):
        for subject, arms, expected in ROWS:
            with self.subTest(subject=subject, arms=arms):
                result, source, first_arm_line = check(subject, arms)
                if expected is OK:
                    self.assertEqual(result.returncode, 0, source + result.stderr)
                    self.assertEqual(result.stderr, '', source)
                    continue
                code, detail = expected
                self.assertNotEqual(result.returncode, 0, source)
                errors = [line for line in result.stderr.splitlines() if line.startswith('error[')]
                self.assertEqual(len(errors), 1, source + result.stderr)
                self.assertTrue(errors[0].startswith(f'error[{code}]'), source + result.stderr)
                if code != 'E0491':
                    self.assertIn(detail, errors[0], source + result.stderr)
                else:
                    # The unreachable arm is reported at its line, and the
                    # covering earlier arm is labelled.
                    self.assertIn(f':{first_arm_line + detail - 1}:', result.stderr, source + result.stderr)
                    self.assertTrue('this earlier arm covers every value it matches' in result.stderr or
                                    'the arms from here on cover every value it matches' in result.stderr,
                                    result.stderr)

    def test_guards_cover_nothing(self):
        for subject, guarded, unguarded in GUARDED:
            with self.subTest(subject=subject, arms=guarded):
                result, source, _ = check(subject, guarded)
                self.assertIn('error[E0410]', result.stderr, source)
                result, source, _ = check(subject, unguarded)
                self.assertEqual(result.returncode, 0, source + result.stderr)


if __name__ == '__main__':
    unittest.main(argv=[sys.argv[0]])
