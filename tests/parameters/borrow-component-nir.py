#!/usr/bin/env python3
"""Component borrows through .nir: forged one-place aliasing, and an import.

E0599 is a source rule (Types.md, Exclusivity), and no stage assumes that
two borrows of one call are distinct, a record's components included. This
test emits the honest IR of a program whose calls borrow two components of
one record, `add(&p.x, &p.y)` and `add(&G.q.n, &G.q.m)`, and rewrites the
second argument's component node to name the first one's field, so that the
call borrows one component twice. The verifier accepts it, and every build
and tier gives the values one place gives, computed by hand below:

  add(&p.x, &p.y) with p = P(3, 40):  total += amount: 6; amount += 1: 7;
    7 * 100 + 7 = 707, p = P(7, 40)
  add(&G.q.n, &G.q.m) with G.q = Q(5, 9):  10; 11; 1111, G.q = Q(11, 9)
  the loop sums add(&p.x, &p.y) with p.x = i: 101 * (2i + 1) % 1000

It also builds a program that borrows components through functions and a
`mut` method of a module read from a .nir import, and checks the values
computed by hand below, at every tier.

A node's span is encoded as u32 file, u64 line, u64 column, u64 offset, u64
length, and its symbol as the u32 that follows (NirFormat.md, Records). The
component node of `p.y` spans `p.y`, as does the borrow that wraps it,
which names no symbol.

Usage: borrow-component-nir.py <neura>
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

const Q = record (let n: int, let m: int);
const P = record (let x: int, let y: int);
const R = record (let k: int, let q: Q);
const add = func(total: &int, amount: &int) -> int {
    total += amount;
    amount += 1;
    return total * 100 + amount;
};
let G: R = R(0, Q(5, 9));

export let Main = module : program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let p = P(3, 40);
        const once = add(&p.x, &p.y);
        console.print_line(once.to_string() + " " + p.to_string());
        const deep = add(&G.q.n, &G.q.m);
        console.print_line(deep.to_string() + " " + G.to_string());
        let total = 0;
        for (let i in 0 .. 2000) {
            p = P(i, 1);
            total += add(&p.x, &p.y) % 1000;
        }
        console.print_line(total.to_string() + " " + p.to_string());
        return program.ExitCode.Ok;
    };
);
"""

LOOP = sum((101 * (2 * i + 1)) % 1000 for i in range(2000))
FORGED = f"707 P(x: 7, y: 40)\n1111 R(k: 0, q: Q(n: 11, m: 9))\n{LOOP} P(x: 3999, y: 1)\n"
# Two places: amount stays apart from total.
HONEST_LOOP = sum(((i + 1) * 100 + 2) % 1000 for i in range(2000))
HONEST = f"4341 P(x: 43, y: 41)\n1410 R(k: 0, q: Q(n: 14, m: 10))\n{HONEST_LOOP} P(x: 2000, y: 2)\n"

LIBRARY = """export let Lib = module (
    export const inc = func(a: &int) { a += 1; };
    export const swap = func(a: &int, b: &int) {
        const t = a;
        a = b;
        b = t;
    };
    export const P = record (let x: int, let y: int) (
        export mut const twice = func() {
            swap(&x, &y);
            inc(&instance.x);
        };
    );
    export let GI: int = 0;
    export const via = func(a: &int) -> int {
        a += 10;
        return a;
    };
);
"""

APPLICATION = """import Std.Io.Console as console;
import Std.Program as program;
import "lib.nir".Lib as lib;

const Q = record (let n: int, let m: int);

export let Main = module : program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let q = Q(1, 2);
        lib.inc(&q.n);
        lib.swap(&q.n, &q.m);
        let p = lib.P(5, 6);
        p.twice();
        lib.inc(&p.y);
        let s = 0;
        for (let i = 0; i < 3000; i++) {
            s += lib.via(&q.n) % 7;
            lib.inc(&lib.GI);
        }
        console.print_line(q.to_string() + " " + p.to_string() + " " + s.to_string() + " " + lib.GI.to_string());
        return program.ExitCode.Ok;
    };
);
"""

# q = Q(2, 2) after inc, Q(2, 2) after swap; p = P(6, 5) after swap, P(7, 5)
# after inc(&instance.x), P(7, 6) after inc(&p.y); via adds 10 to q.n each
# time and returns it.
VIA = sum((2 + 10 * (i + 1)) % 7 for i in range(3000))
IMPORTED = f"Q(n: {2 + 10 * 3000}, m: 2) Lib.P(x: 7, y: 6) {VIA} 3000\n"


def run(*arguments, env=None, cwd=None):
    return subprocess.run([str(NEURA), *arguments], capture_output=True, encoding='utf-8', timeout=TIMEOUT,
                          env={**BASE_ENV, 'NEURA_GPU': 'off', **(env or {})}, cwd=cwd)


def component_span(written):
    """(line, column, offset, length) of each component place `written`
    that stands after '&'."""
    found = []
    for match in re.finditer(r'(?<=&)' + re.escape(written) + r'(?=[,)])', SOURCE):
        offset = match.start()
        line = SOURCE.count('\n', 0, offset) + 1
        column = offset - (SOURCE.rfind('\n', 0, offset) + 1) + 1
        found.append((line, column, offset, len(written)))
    return found


def symbol_after(data, span):
    """The symbol of the node at `span` that names one: the borrow that
    wraps the component spans it too and names none."""
    key = struct.pack('<4Q', *span)
    start = 0
    while (at := data.find(key, start)) >= 0:
        symbol = struct.unpack_from('<I', data, at + len(key))[0]
        if symbol != 0xffffffff:
            return symbol
        start = at + len(key)
    raise AssertionError(f'no node with a symbol at {span}')


def forge(data, first, second):
    """The component node at each `&second` span names `first`'s field."""
    data = bytearray(data)
    target = symbol_after(bytes(data), component_span(first)[0])
    replaced = 0
    for span in component_span(second):
        key = struct.pack('<4Q', *span)
        old = symbol_after(bytes(data), span)
        assert old != target
        start = 0
        while (at := bytes(data).find(key, start)) >= 0:
            where = at + len(key)
            if struct.unpack_from('<I', data, where)[0] == old:
                struct.pack_into('<I', data, where, target)
                replaced += 1
            start = where
    assert replaced >= len(component_span(second)), f'replaced {replaced} nodes'
    return bytes(data)


MODES = [([], {}), (['--tier=0'], {}), (['--tier=1'], {}), (['--tier=2'], {}),
         (['--jit=off'], {'NEURA_TIER_EAGER': '1'}),
         *([(['--jit=on'], {'NEURA_TIER_EAGER': '1'})] if NATIVE_JIT else []),
         ([], {'NEURA_TIER3': 'interp', 'NEURA_TIER_EAGER': '1'}),
         (['--jit=on' if NATIVE_JIT else '--jit=off'],
          {'NEURA_TIER_CHECK': '2', 'NEURA_TIER_EAGER': '1', **({} if NATIVE_JIT else {'NEURA_TIER3': 'interp'})})]


def run_everywhere(label, program, expected, scratch, failures, cwd=None):
    for build in ([], ['--no-optimize']):
        image = scratch / (label + ('-unoptimized' if build else '') + '.nvr')
        result = run('build', *build, str(program), '-o', str(image), cwd=cwd)
        if result.returncode != 0:
            failures.append(f'{label} {build}: the build refuses it: {result.stderr}')
            continue
        for tier, env in MODES:
            result = run('run', *tier, str(image), env={**env, 'NEURA_TIER3_VERIFY': '1'})
            if result.returncode != 0 or result.stdout != expected:
                failures.append(f'{label} {build} {tier} {env}: status {result.returncode}, output '
                                f'{result.stdout!r}, expected {expected!r}: {result.stderr}')


def main():
    failures = []
    with tempfile.TemporaryDirectory() as scratch:
        scratch = pathlib.Path(scratch)
        source = scratch / 'components.nra'
        source.write_text(SOURCE, encoding='utf-8')
        honest = scratch / 'honest.nir'
        result = run('emit-ir', str(source), '-o', str(honest))
        assert result.returncode == 0, result.stderr
        forged = scratch / 'forged.nir'
        forged.write_bytes(forge(forge(honest.read_bytes(), 'p.x', 'p.y'), 'G.q.n', 'G.q.m'))
        run_everywhere('honest', honest, HONEST, scratch, failures)
        run_everywhere('forged', forged, FORGED, scratch, failures)

        (scratch / 'lib.nra').write_text(LIBRARY, encoding='utf-8')
        result = run('emit-ir', 'lib.nra', '-o', 'lib.nir', cwd=scratch)
        assert result.returncode == 0, result.stderr
        (scratch / 'app.nra').write_text(APPLICATION, encoding='utf-8')
        run_everywhere('imported', scratch / 'app.nra', IMPORTED, scratch, failures, cwd=scratch)
    for failure in failures:
        print('FAIL', failure)
    print(f'{len(failures)} failures')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
