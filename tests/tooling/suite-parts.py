#!/usr/bin/env python3
"""The parts of a divided test suite hold every test of the suite once.

Usage: suite-parts.py <test program> <source dir> <suite> <--part=i/n>...

The part arguments are the ones the CTest entries pass, so a part without
an entry, or one entered twice, fails here. Also checks that the program
refuses an argument that names no part, instead of running something else.
"""
import collections
import subprocess
import sys

PROGRAM, SOURCE, SUITE, *PARTS = sys.argv[1:]


def run(*arguments):
    return subprocess.run([PROGRAM, SUITE, SOURCE, *arguments], capture_output=True, encoding='utf-8', timeout=120)


def names(*arguments):
    result = run(*arguments, '--list')
    if result.returncode != 0:
        sys.exit(f'{SUITE} {" ".join(arguments)} --list ended with {result.returncode}: {result.stderr}')
    return result.stdout.splitlines()


whole = names()
parts = {part: names(part) for part in PARTS}
if len(parts) != len(PARTS) or not PARTS:
    sys.exit(f'the entries repeat a part, or there is none: {PARTS}')
together = collections.Counter(name for part in parts.values() for name in part)
if together != collections.Counter(whole):
    for name in sorted(set(whole) | set(together)):
        if together[name] != whole.count(name):
            print(f'{name}: {whole.count(name)} in the suite, {together[name]} in the parts')
    sys.exit(1)
# The parts keep the order of the suite.
for part, tests in parts.items():
    if tests != [name for name in whole if name in set(tests)]:
        sys.exit(f'{part} lists its tests in another order than the suite')
# One name chosen, in one part: the first has it and the second is empty.
if names(whole[-1]) != whole[-1:] or names(whole[-1], '--part=1/2') != whole[-1:]:
    sys.exit('a named test is not listed alone')
if run(whole[-1], '--part=2/2', '--list').returncode != 2:
    sys.exit('an empty part does not fail')
for refused in ('--part=0/2', '--part=3/2', '--part=1/0', '--part=1', '--part=1/', '--part=/2', '--part=-1/2',
                '--part=1/2x', '--part=1/99999999999999999999999', '--parts=1/2', '--lists'):
    result = run(refused)
    if result.returncode != 2 or refused not in result.stderr or result.stdout:
        sys.exit(f'{refused} is not refused: {result.returncode} {result.stdout[:200]} {result.stderr[:200]}')
if run('--part=1/2', '--part=2/2').returncode != 2:
    sys.exit('two parts at once are not refused')
print(f'{len(whole)} tests of {SUITE} in {len(PARTS)} parts, each once')
