#!/usr/bin/env python3
"""The entries of a divided section of tiers.cmake run every fixture once.

Usage: tier-parts.py <cmake> <source dir> <section> <arguments of an entry>...

The arguments are the ones the CTest entries pass, those of one entry in one
argument, so a fixture that no entry runs, or that two run, fails here. Also
checks that tiers.cmake refuses an argument that names no part, or an empty one.
"""
import collections
from pathlib import Path
import subprocess
import sys
import tempfile

CMAKE, SOURCE, SECTION, *ENTRIES = sys.argv[1:]
FIXTURES = Path(SOURCE) / 'tests' / 'concurrency'


def run(directory, *arguments):
    return subprocess.run([CMAKE, '-DNEURA=none', f'-DSOURCE_DIR={SOURCE}', f'-DTEST_DIR={directory}',
                           f'-DSECTION={SECTION}', '-DLIST=ON', *arguments, '-P', str(FIXTURES / 'tiers.cmake')],
                          capture_output=True, encoding='utf-8', timeout=60)


def names(directory, *arguments):
    result = run(directory, *arguments)
    if result.returncode != 0:
        sys.exit(f'{" ".join(arguments)} ended with {result.returncode}: {result.stderr}')
    return [line.removeprefix('-- fixture ') for line in result.stdout.splitlines() if line.startswith('-- fixture ')]


with tempfile.TemporaryDirectory() as directory:
    whole = sorted(path.stem for path in (FIXTURES / SECTION).glob('*.nra') if not path.stem.endswith('-tests'))
    if not whole or sorted(names(directory)) != whole:
        sys.exit(f'without a part the section does not run its {len(whole)} fixtures')
    together = collections.Counter(name for entry in ENTRIES for name in names(directory, *entry.split()))
    wrong = [f'{name}: in {together[name]} entries' for name in sorted({*whole, *together})
             if together[name] != whole.count(name)]
    if wrong:
        sys.exit('\n'.join(wrong))
    for part in ('0/2', '3/2', '1/0', '1', '1/', '/2', '-1/2', '1/2x', '1/100', ''):
        result = run(directory, f'-DPART={part}')
        if result.returncode == 0 or 'is not a part i/n' not in result.stderr:
            sys.exit(f'PART={part} is not refused: {result.returncode} {result.stderr}')
    result = run(directory, '-DPART=2/2', f'-DONLY={whole[0]}')
    if result.returncode == 0 or 'has no fixture' not in result.stderr:
        sys.exit('an empty part does not fail')
print(f'{len(whole)} fixtures of {SECTION} in {len(ENTRIES)} entries, each once')
