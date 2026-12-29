#!/usr/bin/env python3
"""Check that a hash lookup mixes the hash only after its first two slots.

The walk of `Std.Collections.Internal.HashCore` mixes the hash when neither the
home slot nor its neighbour ends the search. The mixing depends on nothing that
the loop changes but `seed`. When the compiler can see that, it moves the mixing
in front of the loop, where every lookup runs it. Results and steps stay the
same, so this test reads the compiled form: the product of the mixing is there,
and none stands in a block before a loop.
"""

import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


FACTOR = '16843041'
# Keys that all lie in their home slots: the mixing never runs, which is when it moves.
LOOKUPS = {
    'Map': ('maps.create<int, int>()', 'items.set(i, i)', 'items.contains_key(i)'),
    'Set': ('maps.create<int>()', 'items.add(i)', 'items.contains(i)'),
    'IntMap': ('maps.create<int>()', 'items.set(i, i)', 'items.contains_key(i)'),
    'StringMap': ('maps.create<int>()', 'items.set(texts[i], i)', 'items.contains_key(texts[i])'),
}
PROGRAM = '''import Std.Collections.{owner} as maps;
import Std.Io.Console as console;
import Std.Program as program;
let Walk = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {{
        last items = {create};
        last texts: List<string> = new;
        for (let i = 0; i < 90; i++) {{
            texts.append((i + 10).to_string());
        }}
        for (let i = 0; i < 90; i++) {{
            {insert};
        }}
        let found = 0;
        for (let round = 0; round < 1000; round++) {{
            for (let i = 0; i < 90; i++) {{
                if ({lookup}) {{
                    found += 1;
                }}
            }}
        }}
        console.println("{{}}", found);
        return program.ExitCode.Ok;
    }};
);
'''
ENVIRONMENT = {key: value for key, value in os.environ.items()
               if not key.startswith('NEURA_') and key not in {'LD_LIBRARY_PATH', 'LD_PRELOAD'}}
ENVIRONMENT.update(LC_ALL='C.UTF-8', NEURA_GPU='off', NEURA_TIER3='native', NEURA_TIER_DUMP='1')
TIMEOUT = 120 * int(os.environ.get('NEURA_TEST_TIMEOUT_SCALE', '1'))


def products(dump):
    """The header of the block of every use of the mixing's factor."""
    blocks = []
    header, factor = '', None
    for line in dump.splitlines():
        if re.match(r'b\d+ ', line):
            header = line
        elif re.match(r'(entry \d+ of function|tier 3 program|region function)', line):
            header, factor = '', None
        constant = re.match(rf' +(%\d+) = const \S+ #{FACTOR}$', line)
        if constant:
            factor = constant[1]
        elif factor and header and re.search(rf'{factor}\b', line.partition('=')[2]):
            blocks.append(header)
    return blocks


def run(arguments):
    result = subprocess.run(arguments, env=ENVIRONMENT, capture_output=True, text=True, encoding='utf-8', timeout=TIMEOUT)
    if result.returncode != 0:
        sys.exit(f'{" ".join(map(str, arguments))}: exit {result.returncode}\n{result.stderr[-2000:]}')
    return result


def main():
    neura = Path(sys.argv[1]).resolve()
    failures = []
    with tempfile.TemporaryDirectory() as directory:
        for owner, (create, insert, lookup) in LOOKUPS.items():
            source, image = Path(directory, f'{owner}.nra'), Path(directory, f'{owner}.nvr')
            source.write_text(PROGRAM.format(owner=owner, create=create, insert=insert, lookup=lookup), encoding='utf-8')
            run([neura, 'build', source, '-o', image])
            blocks = products(run([neura, 'run', '--runtime=off', '--tier=2', '--jit=on', image]).stderr)
            early = [block for block in blocks if '(preheader)' in block]
            if not blocks:
                failures.append(f'{owner}: no compiled program mixes a hash, so nothing was checked')
            elif early:
                failures.append(f'{owner}: {len(early)} of {len(blocks)} products stand before a loop: {early[0]}')
            else:
                print(f'{owner}: {len(blocks)} products, all in the walk')
    if failures:
        sys.exit('\n'.join(failures))


if __name__ == '__main__':
    main()
