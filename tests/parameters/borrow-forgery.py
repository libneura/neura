#!/usr/bin/env python3
"""Two borrows of one call that are one place, through a forged .nir.

E0599 is a source rule (Types.md, Exclusivity): no verifier law refuses a
.nir whose call passes one place to two '&' parameters, or to a 'mut'
receiver and an '&R' argument. That is safe only while no stage assumes two
borrows of one call are distinct. This test emits the honest IR of a program
whose calls borrow two different locals, rewrites every node of the second
argument to name the first local, so that the call passes one box twice, and
checks that the verifier accepts it and that every build and tier gives the
value that one place gives, computed by hand below:

  add(&a, &bb) with a = 3:  total += amount: 6; amount += 1: 7; 7 * 100 + 7
  p.take(&qq) with p = P(1, 2):  x += o.x: 2; o.y += 1: 3
  the loop sums add(&a, &bb) with a = i: 4 * i * 100 + 4 * i + 1 ... per item

A node's span is encoded as u32 file, u64 line, u64 column, u64 offset, u64
length, and its symbol as the u32 that follows (NirFormat.md, Records). The
second argument's nodes are found by its exact span and their symbol is
replaced by the first argument's symbol.

Usage: borrow-forgery.py <neura>
"""
import os
import pathlib
import re
import struct
import subprocess
import sys
import tempfile

NEURA = pathlib.Path(sys.argv[1]).resolve()
NATIVE_JIT = os.name != 'nt'
TIMEOUT = 120 * int(os.environ.get('NEURA_TEST_TIMEOUT_SCALE', '1'))
BASE_ENV = dict(os.environ) if os.name == 'nt' else {'PATH': '/usr/bin:/bin'}

SOURCE = """import Std.Io.Console as console;
import Std.Program as program;

const P = record (let x: int, let y: int) (
    export mut const take = func(o: &P) {
        x += o.x;
        o.y += 1;
    };
);
const add = func(total: &int, amount: &int) -> int {
    total += amount;
    amount += 1;
    return total * 100 + amount;
};

export let Main = module : program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let a = 3;
        let bb = 40;
        const once = add(&a, &bb);
        console.print_line(once.to_string() + " " + a.to_string() + " " + bb.to_string());
        let p = P(1, 2);
        let qq = P(10, 20);
        p.take(&qq);
        console.print_line(p.to_string() + " " + qq.to_string());
        let total = 0;
        for (let i in 0 .. 2000) {
            a = i;
            bb = 1;
            total += add(&a, &bb) % 1000;
        }
        console.print_line(total.to_string() + " " + a.to_string());
        return program.ExitCode.Ok;
    };
);
"""

# One place twice: a = i; total = 2i; amount += 1 writes a = 2i + 1;
# (2i + 1) * 100 + (2i + 1) = 101 * (2i + 1), taken modulo 1000.
LOOP = sum((101 * (2 * i + 1)) % 1000 for i in range(2000))
EXPECTED = f"707 7 40\nP(x: 2, y: 3) P(x: 10, y: 20)\n{LOOP} 3999\n"
# Two places: amount stays apart from total; a ends at 1999 + 1.
HONEST_LOOP = sum(((i + 1) * 100 + 2) % 1000 for i in range(2000))
HONEST = f"4341 43 41\nP(x: 11, y: 2) P(x: 10, y: 21)\n{HONEST_LOOP} 2000\n"


def run(*arguments, env=None):
    return subprocess.run([str(NEURA), *arguments], capture_output=True, encoding='utf-8', timeout=TIMEOUT,
                          env={**BASE_ENV, 'NEURA_GPU': 'off', **(env or {})})


def spans(name):
    """(line, column, offset, length) of each `&name` argument's place, or
    of the receiver `name` of a `name.take(` call."""
    found = []
    for match in re.finditer(r'(?:(?<=&)|(?<=\s))' + name + r'(?=[,)]|\.take\()', SOURCE):
        offset = match.start()
        line = SOURCE.count('\n', 0, offset) + 1
        column = offset - (SOURCE.rfind('\n', 0, offset) + 1) + 1
        found.append((line, column, offset, len(name)))
    return found


def symbol_after(data, span):
    key = struct.pack('<4Q', *span)
    at = data.find(key)
    assert at >= 0, f'no node at {span}'
    return struct.unpack_from('<I', data, at + len(key))[0]


def forge(data, first, second):
    """Every node at a `&second` span names `first`'s symbol instead."""
    data = bytearray(data)
    target = symbol_after(bytes(data), spans(first)[0])
    replaced = 0
    for span in spans(second):
        key = struct.pack('<4Q', *span)
        old = symbol_after(bytes(data), span)
        start = 0
        while (at := bytes(data).find(key, start)) >= 0:
            where = at + len(key)
            if struct.unpack_from('<I', data, where)[0] == old:
                struct.pack_into('<I', data, where, target)
                replaced += 1
            start = where
    assert replaced >= 2 * len(spans(second)), f'replaced {replaced} nodes'
    return bytes(data)


def main():
    modes = [([], {}), (['--tier=0'], {}), (['--tier=1'], {}), (['--tier=2'], {}),
             (['--jit=off'], {'NEURA_TIER_EAGER': '1'}),
             *([(['--jit=on'], {'NEURA_TIER_EAGER': '1'})] if NATIVE_JIT else []),
             ([], {'NEURA_TIER3': 'interp', 'NEURA_TIER_EAGER': '1'}),
             (['--jit=on' if NATIVE_JIT else '--jit=off'],
              {'NEURA_TIER_CHECK': '2', 'NEURA_TIER_EAGER': '1', **({} if NATIVE_JIT else {'NEURA_TIER3': 'interp'})})]
    failures = []
    with tempfile.TemporaryDirectory() as scratch:
        scratch = pathlib.Path(scratch)
        source = scratch / 'alias.nra'
        source.write_text(SOURCE, encoding='utf-8')
        honest = scratch / 'honest.nir'
        result = run('emit-ir', str(source), '-o', str(honest))
        assert result.returncode == 0, result.stderr
        forged = scratch / 'forged.nir'
        data = forge(forge(honest.read_bytes(), 'a', 'bb'), 'p', 'qq')
        forged.write_bytes(data)
        outputs = {}
        for label, nir, expected in (('honest', honest, HONEST), ('forged', forged, EXPECTED)):
            for build in ([], ['--no-optimize']):
                image = scratch / (label + ('-unoptimized' if build else '') + '.nvr')
                result = run('build', *build, str(nir), '-o', str(image))
                if result.returncode != 0:
                    failures.append(f'{label} {build}: the build refuses it: {result.stderr}')
                    continue
                for tier, env in modes:
                    result = run('run', *tier, str(image), env={**env, 'NEURA_TIER3_VERIFY': '1'})
                    key = (label, tuple(build), tuple(tier), tuple(sorted(env.items())))
                    outputs[key] = result.stdout
                    if result.returncode != 0 or result.stdout != expected:
                        failures.append(f'{key}: status {result.returncode}, output {result.stdout!r}, '
                                        f'expected {expected!r}: {result.stderr}')
        reference = outputs.get(('forged', ('--no-optimize',), ('--tier=0',), ()))
        for key, output in outputs.items():
            if key[0] == 'forged' and output != reference:
                failures.append(f'{key} differs from the unoptimized tier-0 run: {output!r} != {reference!r}')
        print(f'{len(outputs)} runs')
    for failure in failures:
        print('FAIL', failure)
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
