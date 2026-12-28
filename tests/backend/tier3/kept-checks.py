#!/usr/bin/env python3
"""Run programs with every check that the range analysis removed still there.

A removed check that would have failed ends the process. Each run is also made
without the copies, against tier 0, for the copies change the code: value
numbering may let a kept multiplication stand in for the unchecked one, and the
operation without its check then never runs. The last part removes checks
without a proof, which has to end exactly the runs in which one of them fails.

Not covered: the bounds checks of lists. They go without a copy.
"""

import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


HERE = Path(__file__).parent
PROGRAMS = {
    'passes': (['window', '130', '-90'], ['window', '300', '0'], ['count', '3', '30'], ['digits', '30'], ['scaled', '12', '5'],
               ['skipped', '5', '9']),
    'shapes': (['sum', '40'], ['make', '8'], ['descend', '6'], ['grow', '30']),
    # The loops whose guards stand for their overflow checks, up to the limits of those guards and past them.
    'value-ranges': (['triangle', '16383', '16300', '16383', '9'], ['triangle', '16384', '16300', '16383', '9'],
                     ['wide', '16000', '16000', '16200', '9'], ['wide', '30000', '20000', '20200', '9'],
                     ['sums', '1000000', '0', '200', '9'], ['sums', '1073741000', '0', '900', '9'],
                     ['arms', '0', '16300', '16383', '9'], ['arms', '0', '-4', '90', '9'],
                     ['arms-end', '0', '0', '16383', '4'], ['arms-mixed', '0', '1', '200', '9'],
                     ['arms-constant', '0', '4', '200', '9']),
}
ENVIRONMENT = {key: value for key, value in os.environ.items()
               if not key.startswith('NEURA_') and key not in {'LD_LIBRARY_PATH', 'LD_PRELOAD'}}
ENVIRONMENT.update(LC_ALL='C.UTF-8', NEURA_GPU='off')
TIMEOUT = 120 * int(os.environ.get('NEURA_TEST_TIMEOUT_SCALE', '1'))
EAGER = {'NEURA_TIER3_AFTER': '1', 'NEURA_TIER3_VERIFY': '1'}
KEPT = re.compile(r'^pass test\.kept_check [1-9]\d*$', re.M)
FAILS = 'NEURA_TIER3_TEST_KEEP_CHECKS: a check that the range analysis removed fails'
OVERFLOW = '''import Std.Io.Console as console;
import Std.Program as program;
let Kept = module:program.Entry (
    let total = func(from: int32, size: int32) -> int32 {
        let sum: int32 = from;
        for (let i = 0; i < size; i = i + 1) {
            sum = sum + i;
        }
        return sum;
    };
    export let main = func(args: string[]) -> program.ExitCode {
        for (let round = 0; round < 9; round = round + 1) {
            console.println("{}", total(FROM + round, 40));
        }
        return program.ExitCode.Ok;
    };
);
'''


# Loops whose values reach the limits that the guards of a loop's inputs allow,
# with one more term than those limits leave room for, upwards and downwards:
# the last check is needed, and a range that is a little wrong takes it away.
# `row` and `size` are far past the limit alone: each needs its own guard.
LIMITS = '''import Std.Io.Console as console;
import Std.Program as program;
let Limits = module:program.Entry (
    let sum = func(row: T, from: T, size: T) -> T {
        let mixed: T = 0;
        for (let i = from; i < size; i = i + 1) {
            mixed = mixed ^ (row + i + row + i + row + i + row + i + row + i + row + i);
        }
        return mixed;
    };
    // Overflows for the largest value alone.
    let end_value = func(row: T, from: T, size: T) -> T {
        let mixed: T = row;
        for (let i = from; i <= size; i = i + 1) {
            mixed = mixed ^ (i * 4 + i * 3 + i + 8);
        }
        return mixed;
    };
    let product = func(row: T, from: T, size: T) -> T {
        let mixed: T = 0;
        for (let i = from; i < size; i = i + 1) {
            mixed = mixed ^ ((row + i + row) * (row + i + size));
        }
        return mixed;
    };
SIGNED
    export let main = func(args: string[]) -> program.ExitCode {
        let kind = args[0];
        for (let round = 0; round < 9; round = round + 1) {
            let last_round = round == 8;
            let big = last_round && args[1] == "limit";
            let most: T = if (kind == "product" || kind == "negative_product") FACTOR else TERM;
            let row: T = if (big) most else if (last_round && args[1] == "row") most * 5 else 7;
            let size: T = if (big) most else if (last_round && args[1] == "size") most * 5 else 60;
            let from: T = if (size == 60) 2 else size - 1;
            let mixed: T = 0;
            if (kind == "sum") { mixed = sum(row, from, size); }
            if (kind == "end_value") { mixed = end_value(row, from, size); }
            if (kind == "product") { mixed = product(row, from, size); }
CALLS
            console.println("{}", mixed);
        }
        return program.ExitCode.Ok;
    };
);
'''
SIGNED = '''
    // From a sum of negative terms, by differences, and with a negative step.
    let negative_sum = func(row: T, from: T, size: T) -> T {
        let mixed: T = 0;
        for (let i = from; i < size; i = i + 1) {
            // The variable first: `0 - row` would be an input of its own, and never small.
            let a = i - row - size - row - size;
            mixed = mixed ^ (a + a + a);
        }
        return mixed;
    };
    let difference = func(row: T, from: T, size: T) -> T {
        let mixed: T = 0;
        for (let i = from; i < size; i = i + 1) {
            mixed = mixed ^ (0 - i - row - i - row - i - row - i - row - i - row - i - row);
        }
        return mixed;
    };
    let down = func(row: T, from: T, size: T) -> T {
        let mixed: T = 0;
        for (let i = size; i > from; i = i - 1) {
            mixed = mixed ^ (0 - i - row - i - row - i - row - i - row - i - row - i - row);
        }
        return mixed;
    };
    let negative_product = func(row: T, from: T, size: T) -> T {
        let mixed: T = 0;
        for (let i = from; i < size; i = i + 1) {
            mixed = mixed ^ ((i - row - size - row - size) * (row + i + size));
        }
        return mixed;
    };
'''
KINDS = ('sum', 'end_value', 'product')
SIGNED_KINDS = ('negative_sum', 'difference', 'down', 'negative_product')


# The narrow widths get no guards: there the ranges come from the loops' constant
# ends. Each expression fits up to the value before the last, or up to the last.
def narrow(width, signed):
    terms = 2 ** (width - 4)
    factors = 2 ** (width // 2)
    room = (2 ** (width - signed) - 1) // (terms - 1)
    shapes = {
        'fits': ('i <', terms, ' + '.join(['i'] * room), False),
        'sum': ('i <', terms, ' + '.join(['i'] * (room + 1)), True),
        'square_fits': ('i <', 2 ** (width // 2 - 1) if signed else factors, 'i * i', False),
        'square': ('i <' if signed else 'i <=', factors, 'i * i', True),
    }
    if signed:
        shapes.update({
            'end_value': ('i <=', terms - 1, 'i * 4 + i * 3 + i + 8', True),
            'negative_fits': ('i <=', terms, '0 - ' + ' - '.join(['i'] * room), False),
            'difference': ('i <=', terms, '0 - ' + ' - '.join(['i'] * (room + 1)), True),
            'negative_sum': ('i <', terms, '(0 - i - i - i) + (0 - i - i - i) + (0 - i - i - i)', True),
            'negative_square': ('i <', factors, '(0 - i) * i', True),
        })
    else:
        shapes['difference'] = ('i <', terms, '20 - i - i', True)
    functions = []
    calls = []
    for kind, (test, end, expression, _) in shapes.items():
        functions.append(f'''    let {kind} = func(stop: T) -> T {{
        let mixed: T = 0;
        for (let i: T = 0; {test} {end}; i = i + 1) {{
            if (i == stop) {{ break; }}
            mixed = mixed ^ ({expression});
        }}
        return mixed;
    }};
''')
        calls.append(f'            if (args[0] == "{kind}") {{ mixed = {kind}(stop); }}')
    source = '''import Std.Io.Console as console;
import Std.Program as program;
let Narrow = module:program.Entry (
FUNCTIONS
    export let main = func(args: string[]) -> program.ExitCode {
        for (let round = 0; round < 9; round = round + 1) {
            // Past every loop's end in the last round.
            let stop: T = if (round == 8) MOST else STOP;
            let mixed: T = 0;
CALLS
            console.println("{}", mixed);
        }
        return program.ExitCode.Ok;
    };
);
'''.replace('FUNCTIONS', '\n'.join(functions)).replace('CALLS', '\n'.join(calls))
    source = source.replace('MOST', str(2 ** (width - 1) - 1)).replace('STOP', '3')
    return re.sub(r'\bT\b', ('int' if signed else 'uint') + str(width), source), {
        kind: shape[3] for kind, shape in shapes.items()}


def limits(width, signed):
    kinds = KINDS + (SIGNED_KINDS if signed else ())
    calls = '\n'.join(f'            if (kind == "{kind}") {{ mixed = {kind}(row, from, size); }}' for kind in kinds[3:])
    source = LIMITS.replace('SIGNED', SIGNED if signed else '').replace('CALLS', calls)
    source = source.replace('FACTOR', str(2 ** (width // 2 - 2) - 1)).replace('TERM', str(2 ** (width - 4) - 1))
    return re.sub(r'\bT\b', ('int' if signed else 'uint') + str(width), source), kinds


def run(neura, arguments, environment):
    return subprocess.run([neura, *arguments], env={**ENVIRONMENT, **environment},
                          capture_output=True, text=True, encoding='utf-8', timeout=TIMEOUT)


def execute(neura, image, arguments, environment, *flags):
    return run(neura, ['run', '--runtime=off', '--gpu=off', '--stats', *flags, str(image), '--', *arguments], environment)


def observe(result):
    return (result.returncode, result.stdout,
            [line for line in result.stderr.splitlines() if line.startswith('stats:') or ': trap: ' in line])


def build(neura, source, image):
    result = run(neura, ['build', str(source), '-o', str(image)], {})
    assert result.returncode == 0, result.stderr


def compare(neura, image, arguments, expected, label, dump=False):
    """Runs with and without the copies; whether the dump tells of any."""
    kept = False
    copies = {'NEURA_TIER3_TEST_KEEP_CHECKS': '1', **({'NEURA_TIER_DUMP': '1'} if dump else {})}
    for engine, keep in (('native', copies), ('interp', copies), ('native', {})):
        result = execute(neura, image, arguments, dict(EAGER, NEURA_TIER3=engine, **keep), '--tier=2', '--jit=on')
        failed = [line for line in result.stderr.splitlines() if FAILS in line]
        assert not failed, f'{label} {engine}: {failed[0]}'
        assert observe(result) == expected, f'{label} {engine} {"with" if keep else "without"} copies: {result.stderr[-2000:]}'
        kept = kept or KEPT.search(result.stderr) is not None
    return kept


def main():
    neura = sys.argv[1]
    with tempfile.TemporaryDirectory() as directory:
        directory = Path(directory)
        for name, cases in PROGRAMS.items():
            image = directory / (name + '.nvr')
            build(neura, HERE / (name + '.nra'), image)
            kept = False
            for arguments in cases:
                expected = observe(execute(neura, image, arguments, {}, '--tier=0', '--jit=off'))
                kept = compare(neura, image, arguments, expected, f'{name} {arguments}', dump=True) or kept
            assert kept, f'{name}: no removed check was kept'
        for width, signed in ((32, True), (64, True), (32, False), (64, False)):
            text, kinds = limits(width, signed)
            label = ('int' if signed else 'uint') + str(width)
            source = directory / f'{label}.nra'
            source.write_text(text, encoding='utf-8')
            image = source.with_suffix('.nvr')
            build(neura, source, image)
            for kind in kinds:
                for size in ('small', 'limit', 'row', 'size') if signed else ('small', 'limit'):
                    expected = observe(execute(neura, image, [kind, size], {}, '--tier=0', '--jit=off'))
                    # The unsigned limits leave more room, and one loop does not add `row`.
                    assert (expected[0] != 0) == (size != 'small') or size != 'small' and (
                        not signed or kind == 'end_value'), f'{label} {kind} {size}: whether it overflows'
                    compare(neura, image, [kind, size], expected, f'{label} {kind} {size}')
        for width, signed in ((8, True), (16, True), (8, False), (16, False)):
            text, kinds = narrow(width, signed)
            label = ('int' if signed else 'uint') + str(width)
            source = directory / f'{label}.nra'
            source.write_text(text, encoding='utf-8')
            image = source.with_suffix('.nvr')
            build(neura, source, image)
            for kind, fails in kinds.items():
                expected = observe(execute(neura, image, [kind], {}, '--tier=0', '--jit=off'))
                assert (expected[0] != 0) == fails, f'{label} {kind}: whether it overflows: {expected}'
                compare(neura, image, [kind], expected, f'{label} {kind}')
        for start, fails in ((0, False), (2147482890, True)):
            source = directory / f'overflow{start}.nra'
            source.write_text(OVERFLOW.replace('FROM', str(start)), encoding='utf-8')
            image = source.with_suffix('.nvr')
            build(neura, source, image)
            expected = observe(execute(neura, image, [], {}, '--tier=0', '--jit=off'))
            assert (expected[0] != 0) == fails, f'start {start}: whether the sum overflows'
            for engine in ('native', 'interp'):
                environment = dict(EAGER, NEURA_TIER3=engine)
                proved = execute(neura, image, [], dict(environment, NEURA_TIER3_TEST_KEEP_CHECKS='1'), '--tier=2', '--jit=on')
                assert observe(proved) == expected, f'start {start} {engine}: {proved.stderr[-2000:]}'
                unproved = execute(neura, image, [], dict(environment, NEURA_TIER3_TEST_KEEP_CHECKS='unproved'),
                                   '--tier=2', '--jit=on')
                if fails:
                    assert unproved.returncode < 0 and FAILS in unproved.stderr, f'{engine}: a wrong proof was not seen'
                else:
                    assert observe(unproved) == expected, f'start {start} {engine}: {unproved.stderr[-2000:]}'
    print('kept checks: ok')


if __name__ == '__main__':
    main()
