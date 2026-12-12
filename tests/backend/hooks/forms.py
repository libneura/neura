#!/usr/bin/env python3
"""The reference state forms of class hooks in images before NVR 1.16.

docs/runtime/NVR.md, Class hooks (1.8): a read-field or read-global with a
typed fallback, a write of a whole destination (write-field, write-global,
write-component with more words), and a class-cast that checks a nil's
policy. The compiler no longer writes them, but the loader checks them and
the runtime executes them in older images, which are untrusted input.

The loader cases are forged from tests/backend/released/hooks030.nvr, an
NVR 1.9 image holding every form: its listing is edited at one exit and
assembled, and the assembler's load must refuse it with the exact reason.
The run-time cases run in every execution mode with the same status and
trap: a cast of a nil whose policy names no layout traps, and fallbacks.nvra
(built from fallbacks.source, then its field and global writes removed and
fallbacks added to their reads, as NVR 1.9) reads a fallback where the field
or global was never written; without the fallbacks the same reads trap.

Usage: forms.py <neura> <source-dir>
"""

import os
import pathlib
import re
import subprocess
import sys
import tempfile

NEURA = pathlib.Path(sys.argv[1]).resolve()
SOURCE = pathlib.Path(sys.argv[2]).resolve()
RELEASED = SOURCE / 'tests' / 'backend' / 'released' / 'hooks030.nvr'
FALLBACKS = SOURCE / 'tests' / 'backend' / 'hooks' / 'fallbacks.nvra'

MODES = [
    ('tier 0', ['--tier=0'], {}),
    ('tier 1', ['--tier=1'], {}),
    ('tier 2', ['--tier=2'], {}),
]
# Windows has no JIT, and --jit=on is refused there.
if os.name != 'nt':
    MODES += [
        ('jit', ['--jit=on'], {}),
        ('jit, eager, shadow', ['--jit=on'], {'NEURA_TIER_EAGER': '1', 'NEURA_TIER_CHECK': '2'}),
    ]

WRITE_FIELD = 'exit state write-field immediate 0 arguments [ slot:13:19 slot:8:44 slot:9:45 ]'
WRITE_COMPONENT = 'exit state write-component immediate 0 arguments [ slot:15:205 slot:3:206 slot:8:214 slot:9:215 ]'
WRITE_GLOBAL = 'exit state write-global immediate 8 arguments [ slot:8:119 slot:9:120 ]'
CAST = 'exit state class-cast immediate 0 arguments [ slot:12:267 slot:9:268 ]'
READ_FIELD = 'exit state read-field immediate 0 arguments [ slot:13:19 constant:8:9 ]'
READ_FIELD_SECOND = 'exit state read-field immediate 1 arguments [ slot:13:19 constant:9:7 ]'
READ_GLOBAL = 'exit state read-global immediate 8 arguments [ constant:8:9 ]'

# name, edits (old, new), how the refusal ends
LOADER = [
    ('a field write past the layout',
     [(WRITE_FIELD, WRITE_FIELD.replace('immediate 0', 'immediate 1'))], ': field write exceeds layout'),
    ('a global write past the table',
     [(WRITE_GLOBAL, WRITE_GLOBAL.replace('immediate 8', 'immediate 11'))], ': global write exceeds table'),
    ('a global write of more words than the table',
     [(WRITE_GLOBAL, WRITE_GLOBAL.replace('slot:9:120 ]', 'slot:9:120 slot:8:119 slot:9:120 slot:8:119 ]'))],
     ': global write exceeds table'),
    ('a component write past the element',
     [(WRITE_COMPONENT, WRITE_COMPONENT.replace('immediate 0', 'immediate 1'))], ': component write exceeds element'),
    ('a component write of more words than the element',
     [(WRITE_COMPONENT, WRITE_COMPONENT.replace('slot:9:215 ]', 'slot:9:215 slot:9:215 ]'))],
     ': component write exceeds element'),
    ('a field fallback of the wrong type',
     [(READ_FIELD, READ_FIELD.replace('constant:8:9', 'constant:9:7'))],
     ' fallback: type 9 is not assignable to type 8'),
    ('a global fallback of the wrong type',
     [(READ_GLOBAL, READ_GLOBAL.replace('constant:8:9', 'constant:9:7'))],
     ' fallback: type 9 is not assignable to type 8'),
    ('a cast policy that is not uint32',
     [(CAST, CAST.replace('slot:9:268', 'slot:8:44'))], ': cast policy must be uint32'),
]


def run(arguments, env=None, check=False):
    result = subprocess.run([str(NEURA), *map(str, arguments)], capture_output=True, text=True, timeout=120,
                            env=dict(os.environ, NEURA_GPU='off', **(env or {})))
    if check and result.returncode != 0:
        sys.exit(f'neura {" ".join(map(str, arguments))} failed:\n{result.stderr}')
    return result


def edit(listing, edits):
    for old, new in edits:
        if listing.count(old) < 1:
            sys.exit(f'the listing has no "{old}"')
        listing = listing.replace(old, new, 1)
    return listing


def add_constants(listing, lines):
    last = list(re.finditer(r'^constant \d+ .*$', listing, re.M))[-1]
    return listing[:last.end()] + '\n' + '\n'.join(lines) + listing[last.end():]


def next_constant(listing):
    return 1 + max(int(n) for n in re.findall(r'^constant (\d+) ', listing, re.M))


def main():
    failures = []
    with tempfile.TemporaryDirectory() as scratch:
        scratch = pathlib.Path(scratch).resolve()
        base_listing = scratch / 'hooks030.nvra'
        run(['disassemble', RELEASED, '-o', base_listing], check=True)
        base = base_listing.read_text(encoding='utf-8')

        def assemble(name, text):
            listing = scratch / (name + '.nvra')
            listing.write_text(text, encoding='utf-8')
            image = scratch / (name + '.nvr')
            return run(['assemble', listing, '-o', image]), image

        for name, edits, reason in LOADER:
            result, _ = assemble(re.sub(r'\W+', '-', name), edit(base, edits))
            if result.returncode == 0 or not result.stderr.rstrip().endswith(reason):
                failures.append(f'{name}: expected the load to refuse it with "{reason}", got status '
                                f'{result.returncode}: {result.stderr.strip()}')

        def modes(name, image, status, expected):
            for mode, options, env in MODES:
                result = run(['run', *options, image], env=env)
                # A trap names the image with '/' on every host.
                text = result.stdout + result.stderr.replace(str(image), 'IMAGE').replace(image.as_posix(), 'IMAGE')
                if result.returncode != status or expected not in text:
                    failures.append(f'{name}, {mode}: expected status {status} and "{expected}", got '
                                    f'{result.returncode}: {text.strip()}')

        # A nil whose policy word names no layout fails the cast that checks it.
        big = next_constant(base)
        cast = add_constants(edit(base, [(CAST, f'exit state class-cast immediate 0 arguments '
                                                f'[ constant:12:{big + 1} constant:9:{big} ]')]),
                             [f'constant {big} type 9 bytes ffffffff', f'constant {big + 1} type 12 bytes - ; nil'])
        result, image = assemble('cast', cast)
        if result.returncode:
            failures.append(f'a cast of a nil with an unknown policy: assembling failed: {result.stderr}')
        else:
            modes('a cast of a nil with an unknown policy', image, 134, 'IMAGE: trap: invalid class cast in function 3')

        fallbacks = FALLBACKS.read_text(encoding='utf-8')
        for name, text, status, expected in (
                ('fallbacks of a field and a global never written', fallbacks, 0, '42 11\n'),
                ('the field read without its fallback',
                 fallbacks.replace(' constant:2:26 ]', ' ]', 1), 139, 'trap: read of an uninitialized field: field 0'),
                ('the global read without its fallback',
                 fallbacks.replace('arguments [ constant:2:27 ]', 'arguments [ ]', 1), 139,
                 'trap: read of an uninitialized global: global 8')):
            result, image = assemble(re.sub(r'\W+', '-', name), text)
            if result.returncode:
                failures.append(f'{name}: assembling failed: {result.stderr}')
                continue
            header = image.read_bytes()[6]
            if header != 9:
                failures.append(f'{name}: written as NVR 1.{header}, expected 1.9')
            modes(name, image, status, expected)

    for failure in failures:
        print(failure, file=sys.stderr)
    print(f'class hook state forms: {len(failures)} failure(s)')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
