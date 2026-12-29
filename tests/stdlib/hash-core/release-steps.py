#!/usr/bin/env python3
"""Bound the VM steps that one removal spends on finding its slot.

A release searches for its entry along the walk of the entry's hash. A search
along another walk still ends at the right slot and only takes longer. Results
do not show that, so this test counts steps.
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
BOUND = 46
OWNERS = {
    'Map': ('maps.create<int, int>()', 'items.set(keys[i], i)', 'key: int, value: int', 'value < limit'),
    'Set': ('maps.create<int>()', 'items.add(keys[i])', 'value: int', 'value < limit * limit'),
    'IntMap': ('maps.create<int>()', 'items.set(keys[i], i)', 'key: int, value: int', 'value < limit'),
    'StringMap': ('maps.create<int>()', 'items.set(texts[i], i)', 'key: string, value: int', 'value < limit'),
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
        last limit = if (args[0] == "all") {removed} else 0;
        last removed = items.remove_if(func({parameters}) -> bool => {condition});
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
        for owner, (create, insert, parameters, condition) in OWNERS.items():
            source, image = Path(directory, f'{owner}.nra'), Path(directory, f'{owner}.nvr')
            source.write_text(PROGRAM.format(
                owner=owner, create=create, insert=insert, parameters=parameters, condition=condition,
                entries=ENTRIES, removed=REMOVED), encoding='utf-8')
            run([neura, 'build', source, '-o', image])
            removing = steps(neura, image, 'all', f'{REMOVED} {ENTRIES - REMOVED}')
            each = (removing - steps(neura, image, 'none', f'0 {ENTRIES}')) / REMOVED
            print(f'{owner}: {each:.1f} steps per removal, at most {BOUND}')
            if each > BOUND:
                failures.append(f'{owner}: a removal takes {each:.1f} steps, more than {BOUND}')
    if failures:
        sys.exit('\n'.join(failures))


if __name__ == '__main__':
    main()
