#!/usr/bin/env python3
"""Run programs with every check that the range analysis removed still there.

A removed check that would have failed ends the process. The second part
removes checks without a proof, which has to end exactly the runs in which
one of them fails.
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
                for engine in ('native', 'interp'):
                    result = execute(neura, image, arguments,
                                     dict(EAGER, NEURA_TIER3=engine, NEURA_TIER3_TEST_KEEP_CHECKS='1', NEURA_TIER_DUMP='1'),
                                     '--tier=2', '--jit=on')
                    assert observe(result) == expected, f'{name} {arguments} {engine}: {result.stderr[-2000:]}'
                    kept = kept or KEPT.search(result.stderr) is not None
            assert kept, f'{name}: no removed check was kept'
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
