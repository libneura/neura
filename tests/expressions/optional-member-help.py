#!/usr/bin/env python3
"""Every way E0592 offers to read a member of an optional must check.

Each `<case>.nra` in the directory is one E0592. `<case>.variants` lists
the ways its diagnostic offers, one per line:

  test     the help that tests the receiver first
  bind     the help that binds the receiver to a local and tests that
  last     the help that gives it to an earlier `last` field (an initializer)
  chain    the help that `?.` would make the result optional
  capture  the help that a test outside a lambda does not narrow a capture
  assign   the help that replaces an optional record (by name, or `-copy`
           through a local) where a component is assigned
  borrow   the same where a component is borrowed with `&` (`-copy`)
  call-mut the same where a `mut` method is called (`-copy`)
  fix:?.   the `?.` fix
  fix:as   the unwrap fix

The offered set must equal the list, and no help may begin with "or", since
it may be the first. Each fix, applied alone, must give a file that `neura
check` accepts. Each help that is text, other than `chain` (which changes
the type and says so), has its hand-applied form in `<case>.<way>.nra`,
which `neura check` must accept and which holds the code the help quotes. A
way may have several rewrites, `<case>.<way>.nra` and `<case>.<way>-<n>.nra`;
each must check, and together they hold every piece of code the help quotes,
which the ways `capture`, `assign` and `borrow` quote in several places.

Usage: optional-member-help.py <neura> <directory>
"""
import json
import os
import re
import pathlib
import subprocess
import sys
import tempfile

NEURA = pathlib.Path(sys.argv[1]).resolve()
DIRECTORY = pathlib.Path(sys.argv[2]).resolve()
TIMEOUT = 120 * int(os.environ.get('NEURA_TEST_TIMEOUT_SCALE', '1'))
HELPS = {
    'test it first': 'test',
    'bind it to a local': 'bind',
    "give it to a 'last' field": 'last',
    "'?.' in place of '.'": 'chain',
    'a test outside a lambda or generator does not narrow': 'capture',
    'a test does not make this assignable: it narrows': 'assign',
    'a test does not make this assignable: it does not narrow': 'assign-copy',
    'a test does not make this borrowable: it narrows': 'borrow',
    'a test does not make this borrowable: it does not narrow': 'borrow-copy',
    'a test does not make this callable: it narrows': 'call-mut',
    'a test does not make this callable: it does not narrow': 'call-mut-copy',
}
# The ways whose help quotes code in several places: each piece must appear.
PIECES = {'capture', 'assign', 'assign-copy', 'borrow', 'borrow-copy', 'call-mut', 'call-mut-copy'}
FIXES = {
    'read it only when present, giving an optional': 'fix:?.',
    'unwrap it, which traps when it is absent': 'fix:as',
}


def check(path, *options):
    return subprocess.run([str(NEURA), 'check', *options, str(path)], capture_output=True, encoding='utf-8',
                          timeout=TIMEOUT, env={**os.environ, 'NEURA_GPU': 'off'})


def apply(data, edits):
    for edit in sorted(edits, key=lambda e: e['offset'], reverse=True):
        data = data[:edit['offset']] + edit['replacement'].encode() + data[edit['offset'] + edit['length']:]
    return data


def main():
    failures = []
    cases = sorted(p for p in DIRECTORY.glob('*.nra') if p.stem.count('.') == 0)
    if not cases:
        failures.append(f'no cases in {DIRECTORY}')
    for case in cases:
        name = case.stem
        result = check(case, '--error-format=json')
        diagnostics = [json.loads(line) for line in result.stderr.splitlines() if line.startswith('{')]
        found = [d for d in diagnostics if d.get('code') == 'E0592']
        if result.returncode == 0 or len(found) != 1:
            failures.append(f'{name}: expected one E0592, got {result.stderr}')
            continue
        error = found[0]
        offered = set()
        quoted = {}
        for text in error['help']:
            if text.startswith('or '):
                failures.append(f'{name}: a help begins with "or": {text}')
            ways = [way for prefix, way in HELPS.items() if text.startswith(prefix)]
            if len(ways) != 1:
                failures.append(f'{name}: unknown help: {text}')
            offered.update(ways)
            # The code a help quotes: the test's condition, or the binding.
            code = re.search(r"'if \((.*)\) \{ \.\.\. \}'", text) or re.search(r"\('(.*)'\)$", text)
            for way in ways:
                if way in PIECES:
                    quoted[way] = [piece.strip() for quote in re.findall(r"'([^']*)'", text)
                                   for piece in re.split(r'\.\.\.|;', quote) if len(piece.strip()) > 1]
                elif code:
                    quoted[way] = code.group(1)
        source = case.read_bytes()
        for suggestion in error['suggestions']:
            way = FIXES.get(suggestion['message'])
            if way is None:
                failures.append(f'{name}: unknown fix: {suggestion["message"]}')
                continue
            offered.add(way)
            with tempfile.TemporaryDirectory() as temporary:
                applied = pathlib.Path(temporary) / case.name
                applied.write_bytes(apply(source, suggestion['edits']))
                after = check(applied)
                if after.returncode != 0:
                    failures.append(f'{name}: {way} applied does not check:\n{applied.read_text()}\n{after.stderr}')
        expected = set((DIRECTORY / f'{name}.variants').read_text().split())
        if offered != expected:
            failures.append(f'{name}: offered {sorted(offered)}, expected {sorted(expected)}')
        for way in sorted(offered & ({'test', 'bind', 'last'} | PIECES)):
            variants = sorted([DIRECTORY / f'{name}.{way}.nra', *DIRECTORY.glob(f'{name}.{way}-[0-9]*.nra')])
            variants = [variant for variant in variants if variant.exists()]
            if not variants:
                failures.append(f'{name}: no {name}.{way}.nra for the help it offers')
                continue
            for variant in variants:
                after = check(variant)
                if after.returncode != 0:
                    failures.append(f'{name}: {variant.name} does not check:\n{after.stderr}')
            held = ' '.join(' '.join(variant.read_text().split()) for variant in variants)
            if way in PIECES:
                missing = [piece for piece in quoted.get(way, []) if ' '.join(piece.split()) not in held]
                if not quoted.get(way) or missing:
                    failures.append(f'{name}: {way} rewrites do not hold the code its help quotes: {missing}')
            elif way not in quoted or quoted[way] not in held:
                failures.append(f'{name}: {variants[0].name} does not hold the code its help quotes: {quoted.get(way)}')
    for failure in failures:
        print('FAIL:', failure)
    print(f'{len(cases)} cases, {len(failures)} failures')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
