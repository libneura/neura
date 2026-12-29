#!/usr/bin/env python3
"""Bound the VM steps that one removal spends on finding its slot.

A lookup leaves the slot of its key in the core's `found`, so the removal that
follows needs no search. `remove_if` looks no key up, so each release searches
for its entry along the walk of the entry's hash. A removal that ignores
`found`, or a search along another walk, still ends at the right slot and only
takes longer. Results do not show that, so this test counts steps.
"""

import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


ENTRIES = 1500
REMOVED = 300
# The most steps per removal, on top of the same program without the removals.
AFTER_LOOKUP = 50
WITHOUT_LOOKUP = 51
OWNERS = {
    'Map': ('maps.create<int, int>()', 'items.set(keys[i], i)', 'items.contains_key(keys[i])', 'items.delete(keys[i])',
            'items.remove_if(func(key: int, value: int) -> bool => value < limit)'),
    'Set': ('maps.create<int>()', 'items.add(keys[i])', 'items.contains(keys[i])', 'items.remove(keys[i])',
            'items.remove_if(func(value: int) -> bool => value < limit * limit)'),
    'IntMap': ('maps.create<int>()', 'items.set(keys[i], i)', 'items.contains_key(keys[i])', 'items.delete(keys[i])',
               'items.remove_if(func(key: int, value: int) -> bool => value < limit)'),
    'StringMap': ('maps.create<int>()', 'items.set(texts[i], i)', 'items.contains_key(texts[i])',
                  'items.delete(texts[i])', 'items.remove_if(func(key: string, value: int) -> bool => value < limit)'),
}
PROGRAM = '''import Std.Collections.{owner} as maps;
import Std.Io.Console as console;
import Std.Program as program;
let Release = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {{
        last items = {create};
        last keys: List<int> = new;
        last texts: List<string> = new;
        for (let i = 0; i < {entries}; i++) {{
            keys.append(i * i);
            texts.append("k" + (i * i).to_string());
        }}
        for (let i = 0; i < {entries}; i++) {{
            {insert};
        }}
        let removed = 0;
        if (args[0] == "lookup" || args[0] == "delete") {{
            last deletes = args[0] == "delete";
            for (let i = 0; i < {removed}; i++) {{
                if (if (deletes) {delete} else {lookup}) {{
                    removed += 1;
                }}
            }}
        }} else {{
            last limit = if (args[0] == "all") {removed} else 0;
            removed = {remove_if};
        }}
        console.println("{{}} {{}}", removed, items.size());
        return program.ExitCode.Ok;
    }};
);
'''
ENVIRONMENT = {key: value for key, value in os.environ.items()
               if not key.startswith('NEURA_') and key not in {'LD_LIBRARY_PATH', 'LD_PRELOAD'}}
ENVIRONMENT.update(LC_ALL='C.UTF-8', NEURA_GPU='off')
TIMEOUT = 60 * int(os.environ.get('NEURA_TEST_TIMEOUT_SCALE', '1'))


def run(arguments):
    result = subprocess.run(arguments, env=ENVIRONMENT, capture_output=True, text=True, encoding='utf-8', timeout=TIMEOUT)
    if result.returncode != 0:
        sys.exit(f'{" ".join(map(str, arguments))}: exit {result.returncode}\n{result.stderr[-2000:]}')
    return result


def steps(neura, image, mode, output):
    result = run([neura, 'run', '--stats', image, '--', mode])
    if result.stdout.split('\n')[0] != output:
        sys.exit(f'{image.stem} {mode}: printed {result.stdout!r}, expected {output!r}')
    return int(re.search(r'steps (\d+)', result.stdout + result.stderr)[1])


def main():
    neura = Path(sys.argv[1]).resolve()
    failures = []
    with tempfile.TemporaryDirectory() as directory:
        for owner, (create, insert, lookup, delete, remove_if) in OWNERS.items():
            source, image = Path(directory, f'{owner}.nra'), Path(directory, f'{owner}.nvr')
            source.write_text(PROGRAM.format(
                owner=owner, create=create, insert=insert, lookup=lookup, delete=delete, remove_if=remove_if,
                entries=ENTRIES, removed=REMOVED), encoding='utf-8')
            run([neura, 'build', source, '-o', image])
            left = f'{REMOVED} {ENTRIES - REMOVED}'
            pairs = (
                ('after a lookup', AFTER_LOOKUP, steps(neura, image, 'delete', left),
                 steps(neura, image, 'lookup', f'{REMOVED} {ENTRIES}')),
                ('without a lookup', WITHOUT_LOOKUP, steps(neura, image, 'all', left),
                 steps(neura, image, 'none', f'0 {ENTRIES}')),
            )
            for name, bound, removing, reading in pairs:
                each = (removing - reading) / REMOVED
                print(f'{owner}, {name}: {each:.1f} steps per removal, at most {bound}')
                if each > bound:
                    failures.append(f'{owner}: a removal {name} takes {each:.1f} steps, more than {bound}')
    if failures:
        sys.exit('\n'.join(failures))


if __name__ == '__main__':
    main()
