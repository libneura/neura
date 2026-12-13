#!/usr/bin/env python3
"""What E0597 and E0413 offer at an equality must compile (Types.md, Equality).

Each case is one program with one E0597 or E0413. Its machine-applicable
fixes must be exactly the replacements listed, and each, applied alone,
must give a program that `neura check` accepts. A case that has no
rewrite has no machine-applicable fix, and its help is exactly the text
listed; the code that help describes, written out by hand, must check.

Also:
- E0413 raised where specialization instantiates a generic `==` names the
  type argument and the call that instantiates it.
- An operand of `==` or of a call of `equals` that is lowered on a fallback
  path is lowered once: a lambda in it makes one closure class, not one per
  attempt, and a retired form in it is reported once.

Usage: equality-help.py <neura>
"""
import json
import os
import pathlib
import subprocess
import sys
import tempfile

NEURA = pathlib.Path(sys.argv[1]).resolve()
TIMEOUT = 120 * int(os.environ.get('NEURA_TEST_TIMEOUT_SCALE', '1'))

DECLARATIONS = """const Point = record (x: int, y: int);
const Bag = record (items: List<int>, n: int);
const Call = record (f: func(int) -> int);
"""

# name: (the comparison's function, the code, the fixes' replacements, the
# help when there is no fix, the hand-written form of that help)
ABSENCE = """const same = func(a: {0}?, b: {0}?) -> bool {{
    if (a == nil || b == nil) {{
        return a == nil && b == nil;
    }}
    return a.equals(b);
}};
"""
CASES = {
    'int': ('const t = func(a: int, b: int) -> bool => a === b;', 'E0597', ['=='], None, None),
    'int-not': ('const t = func(a: int, b: int) -> bool => a !== b;', 'E0597', ['!='], None, None),
    'record': ('const t = func(a: Point, b: Point) -> bool => a === b;', 'E0597', ['=='], None, None),
    'absent': ('const t = func(a: int?) -> bool => a === nil;', 'E0597', ['=='], None, None),
    'float': ('const t = func(a: float64, b: float64) -> bool => a === b;', 'E0597', ['a.equals(b)'], None, None),
    'parameter': ('const t = func<T>(a: T, b: T) -> bool => a === b;', 'E0597', ['a.equals(b)'], None, None),
    'list': ('const t = func(a: List<int>, b: List<int>) -> bool => a === b;', 'E0597', ['a.equals(b)'], None, None),
    'list-not': ('const t = func(a: List<int>, b: List<int>) -> bool => a !== b;', 'E0597', ['!a.equals(b)'], None,
                 None),
    'array': ('const t = func(a: int[], b: int[]) -> bool => a === b;', 'E0597', ['a.equals(b)'], None, None),
    'bag': ('const t = func(a: Bag, b: Bag) -> bool => a === b;', 'E0597', ['a.equals(b)'], None, None),
    'tuple-list': ('const t = func(a: (int, List<int>), b: (int, List<int>)) -> bool => a === b;', 'E0597',
                   ['a.equals(b)'], None, None),
    'optional-bag': ('const t = func(a: Bag?, b: Bag?) -> bool => a === b;', 'E0597', [],
                     ["test both for absence ('a == nil', 'b == nil'), then compare the present values with "
                      "'a.equals(b)'; a member is not read through an optional"], ABSENCE.format('Bag')),
    'optional-list': ('const t = func(a: List<int>?, b: List<int>?) -> bool => a === b;', 'E0597', [],
                      ["test both for absence ('a == nil', 'b == nil'), then compare the present values with "
                       "'a.equals(b)'; a member is not read through an optional"], ABSENCE.format('List<int>')),
    'optional-tuple': ('const t = func<T>(a: (T, List<int>)?, b: (T, List<int>)?) -> bool => a === b;', 'E0597', [],
                       ["test both for absence ('a == nil', 'b == nil'), then compare the present values with "
                        "'a.equals(b)'; a member is not read through an optional"],
                       ABSENCE.format('(int, List<int>)')),
    'optional-float': ('const t = func(a: float64?, b: float64?) -> bool => a === b;', 'E0597', [],
                       ["write '==', or test both for absence and compare the present values with '.equals()'"],
                       'const t = func(a: float64?, b: float64?) -> bool => a == b;\n' + ABSENCE.format('float64')),
    'call': ('const t = func(a: Call, b: Call) -> bool => a === b;', 'E0597', [],
             ["compare the parts that have '=='"], 'const t = func(a: Call, b: Call) -> bool => true;'),
    # E0413: no rewrite is machine-applicable; the help says what compiles.
    'eq-bag': ('const t = func(a: Bag, b: Bag) -> bool => a == b;', 'E0413', [],
               ["compare with 'a.equals(b)', which compares every component"],
               'const t = func(a: Bag, b: Bag) -> bool => a.equals(b);'),
    'eq-list': ('const t = func(a: List<int>, b: List<int>) -> bool => a != b;', 'E0413', [],
                ["compare with 'a.equals(b)', which compares element by element with each element's 'equals'"],
                'const t = func(a: List<int>, b: List<int>) -> bool => !a.equals(b);'),
    'eq-array': ('const t = func(a: int[], b: int[]) -> bool => a == b;', 'E0413', [],
                 ["compare with 'a.equals(b)', which compares element by element with each element's 'equals'"],
                 'const t = func(a: int[], b: int[]) -> bool => a.equals(b);'),
    'eq-tuple': ('const t = func(a: (int, List<int>), b: (int, List<int>)) -> bool => a == b;', 'E0413', [],
                 ["compare with 'a.equals(b)', which compares every part"],
                 'const t = func(a: (int, List<int>), b: (int, List<int>)) -> bool => a.equals(b);'),
    'eq-optional-bag': ('const t = func(a: Bag?, b: Bag?) -> bool => a == b;', 'E0413', [],
                        ["test both for absence ('a == nil', 'b == nil'), then compare the present values with "
                         "'a.equals(b)', which compares every component; a member is not read through an optional"],
                        ABSENCE.format('Bag')),
    'eq-optional-list': ('const t = func(a: List<int>?, b: List<int>?) -> bool => a == b;', 'E0413', [],
                         ["test both for absence ('a == nil', 'b == nil'), then compare the present values with "
                          "'a.equals(b)', which compares element by element with each element's 'equals'; a member "
                          "is not read through an optional"], ABSENCE.format('List<int>')),
    'eq-call': ('const t = func(a: Call, b: Call) -> bool => a == b;', 'E0413', [],
                ["compare the components '==' compares: Call has no 'equals' either"],
                'const t = func(a: Call, b: Call) -> bool => true;'),
}

# A generic `==` instantiated with a record that holds a list.
INSTANCE = """const same = func<T>(a: T, b: T) -> bool => a == b;
const Bag = record (items: List<int>, n: int);
export const run = func(x: Bag) -> bool => same(x, x);
"""

# The same generic read from a .nir, whose source is not at hand: the
# error is labelled at the instantiation, with the type argument named.
LIBRARY = """export let Lib = module (
    export const same = func<T>(a: T, b: T) -> bool => a == b;
);
"""
CONSUMER = """import "lib.nir".Lib as lib;
let items: List<int> = new;
let result = lib.same((items, 1), (items, 1));
"""

# A lambda in an operand that a fallback path used to lower twice: the
# `.equals()` of a type parameter bounded by an interface with a class
# argument, and `==` on it. One closure class each.
TWICE = """let I = interface ( let id = func -> int; );
let Other = class (export n: int) ( );
const apply = func(fn: func(int) -> int, k: Other) -> Other => k;
export const f = func<T: I>(a: T, k: Other) -> bool => a.equals(apply(func(x: int) -> int => x + 1, k));
export const g = func<T: I>(a: T, k: Other) -> bool => a == apply(func(x: int) -> int => x + 2, k);
export const h = func(a: Other, k: Other?) -> bool => a == pick(func(x: int) -> int => x + 3, k);
const pick = func(fn: func(int) -> int, k: Other?) -> Other? => k;
"""
RETIRED = """let I = interface ( let id = func -> int; );
let Other = class (export n: int) ( );
const label = func(text: string, k: Other) -> Other => k;
export const f = func<T: I>(a: T, k: Other) -> bool => a.equals(label("x" .. "y", k));
export const g = func<T: I>(a: T, k: Other) -> bool => a == label("x" .. "y", k);
"""


def neura(*args, cwd):
    return subprocess.run([str(NEURA), *args], capture_output=True, encoding='utf-8', timeout=TIMEOUT, cwd=cwd,
                          env={**os.environ, 'NEURA_GPU': 'off'})


def apply(data, edits):
    for edit in sorted(edits, key=lambda e: e['offset'], reverse=True):
        data = data[:edit['offset']] + edit['replacement'].encode() + data[edit['offset'] + edit['length']:]
    return data


def main():
    failures = []
    with tempfile.TemporaryDirectory() as temporary:
        root = pathlib.Path(temporary)
        for name, (function, code, fixes, helps, hand) in CASES.items():
            case = root / f'{name}.nra'
            # Written with LF on every host: an edit's offset counts the text the compiler
            # reads, where a CR LF is one byte, and `apply` uses it on the file's bytes.
            case.write_bytes((DECLARATIONS + function + '\n').encode())
            result = neura('check', '--error-format=json', case.name, cwd=root)
            found = [d for line in result.stderr.splitlines() if line.startswith('{')
                     for d in [json.loads(line)] if d.get('code') == code]
            if result.returncode == 0 or len(found) != 1:
                failures.append(f'{name}: expected one {code}, got {result.stderr}')
                continue
            error = found[0]
            applicable = [s for s in error['suggestions'] if s['applicability'] == 'MachineApplicable']
            offered = [edit['replacement'] for s in applicable for edit in s['edits']]
            if offered != fixes:
                failures.append(f'{name}: fixes {offered}, expected {fixes}')
            for suggestion in applicable:
                fixed = root / f'{name}.fixed.nra'
                fixed.write_bytes(apply(case.read_bytes(), suggestion['edits']))
                after = neura('check', fixed.name, cwd=root)
                if after.returncode != 0:
                    failures.append(f'{name}: the fix {suggestion["message"]!r} does not check:\n'
                                    f'{fixed.read_text()}\n{after.stderr}')
            if helps is not None and error['help'] != helps:
                failures.append(f'{name}: help {error["help"]}, expected {helps}')
            if hand is not None:
                written = root / f'{name}.hand.nra'
                written.write_text(DECLARATIONS + hand + '\n')
                after = neura('check', written.name, cwd=root)
                if after.returncode != 0:
                    failures.append(f'{name}: the help written out does not check:\n{hand}\n{after.stderr}')

        (root / 'instance.nra').write_text(INSTANCE)
        result = neura('check', '--error-format=json', 'instance.nra', cwd=root)
        errors = [json.loads(line) for line in result.stderr.splitlines() if line.startswith('{')]
        if len(errors) != 1 or errors[0].get('code') != 'E0413':
            failures.append(f'instance: expected one E0413, got {result.stderr}')
        else:
            error = errors[0]
            spans = [(s['line'], s['column'], s['primary'], s['label']) for s in error['spans']]
            expected = [(1, 45, True, "compared here as '==' on the type argument, which holds a list"),
                        (3, 44, False, 'instantiated here')]
            if spans != expected:
                failures.append(f'instance: spans {spans}, expected {expected}')
            if error['notes'] != ["'T' is Bag here, and '==' does not compare a list"]:
                failures.append(f'instance: notes {error["notes"]}')

        library = root / 'library'
        library.mkdir()
        (library / 'lib.nra').write_text(LIBRARY)
        emitted = neura('emit-ir', 'lib.nra', '-o', 'lib.nir', cwd=library)
        if emitted.returncode != 0:
            failures.append(f'nir: the generic does not emit: {emitted.stderr}')
        (library / 'lib.nra').unlink()
        (library / 'app.nra').write_text(CONSUMER)
        result = neura('check', '--error-format=json', 'app.nra', cwd=library)
        errors = [json.loads(line) for line in result.stderr.splitlines() if line.startswith('{')]
        if len(errors) != 1 or errors[0].get('code') != 'E0413':
            failures.append(f'nir: expected one E0413, got {result.stderr}')
        else:
            error = errors[0]
            spans = [(s['file'].endswith('app.nra'), s['line'], s['column'], s['label']) for s in error['spans']]
            expected = [(True, 3, 14, "instantiates a generic that compares (List<int32>, int32) with '=='")]
            if spans != expected:
                failures.append(f'nir: spans {spans}, expected {expected}')
            if error['notes'] != ["'T' is (List<int32>, int32) here, and '==' does not compare a list"]:
                failures.append(f'nir: notes {error["notes"]}')

        (root / 'twice.nra').write_text(TWICE)
        result = neura('emit-ir', 'twice.nra', cwd=root)
        for owner in ('f', 'g', 'h'):
            closures = [line for line in result.stdout.splitlines()
                        if f'class "$closure@twice.nra::{owner}$' in line]
            if result.returncode != 0 or len(closures) != 1:
                failures.append(f'twice: {owner} has {len(closures)} closure classes, expected 1:\n'
                                + '\n'.join(closures) + result.stderr)
        (root / 'retired.nra').write_text(RETIRED)
        result = neura('check', '--error-format=json', 'retired.nra', cwd=root)
        reported = [(d['code'], d['spans'][0]['line']) for line in result.stderr.splitlines() if line.startswith('{')
                    for d in [json.loads(line)]]
        if reported != [('E0287', 4), ('E0287', 5)]:
            failures.append(f'retired: reported {reported}, expected one E0287 on each of lines 4 and 5')

    for failure in failures:
        print('FAIL:', failure)
    print(f'{len(CASES) + 3} cases, {len(failures)} failures')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
