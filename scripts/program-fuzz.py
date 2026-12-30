#!/usr/bin/env python3
"""Generate valid Neura programs and run each one under every execution mode and
under limit sweeps, so that a runtime change that alters anything observable
shows up as a difference with a reproduction.

The runtime contract (docs/runtime/NVM.md, "Execution tiers") is that one image
and one input give the same exit status, trap, steps, peak heap and stack cells, standard
output, and profile at every tier and in every mode. Hand-written tests cover the
shapes someone thought of. This tool covers shapes nobody did:

    scripts/program-fuzz.py generate --seed 7 --out DIR
    scripts/program-fuzz.py run --neura build/neura --seeds 1..100 --jobs 4 --report DIR
    scripts/program-fuzz.py run --neura build/neura --quick
    scripts/program-fuzz.py coverage --seeds 1..10 --neura build/neura

`generate` writes DIR/program-N.nra, a pure function of N (a `random.Random(N)`
and nothing else: no clock, no hashing, no iteration over unordered
containers). The first lines of a program are comments that name its arguments
(`// args: SIZE FAULTS`) and whether it runs tasks (`// tasks: yes`). Every
program reads its size from the first argument and a fault mask from the second:
with the mask zero a program runs to the end without a trap and prints a
checksum; each bit of the mask turns on one failure path (an overflow, an index
out of bounds, the unwrap of an absent optional, a use after destroy, a slice
inside a character, a NaN converted to an integer, a negative value converted to
an unsigned type, a division by zero, a recursion past the frame limit, a trap
in a task), so that the run ends in that trap after the work before it.

`run` builds each program once, runs it at `--tier=0 --gc=serial` for the
reference (`--stats`, `--profile`, exit status, standard output and error), and
compares every mode, with `--gc=auto` unless it names another collector, against
the reference:

    jit off, jit on                            the default tier, regions interpreted or native
    NEURA_TIER_EAGER=1, jit off and on         every block lifted and every region formed at once
    each of the four with NEURA_TIER_PROGRAMS=1
    NEURA_TIER_EAGER=1 NEURA_TIER_CHECK=2 NEURA_TIER_PROGRAMS=1   the shadow oracle runs beside it
    NEURA_TIER3=interp NEURA_TIER_EAGER=1 NEURA_TIER3_VERIFY=1    function programs run as tier 3 IR on
                                               the IR interpreter, verified as they are built, without and
                                               with NEURA_TIER_CHECK=2
    NEURA_TIER3=interp NEURA_TIER3_AFTER=7 NEURA_TIER3_VERIFY=1   the same, a program turning native at its seventh
                                               checkpoint arrival, so that loops are handed to native code in the middle
    NEURA_TIER3=interp NEURA_TIER_EAGER=1 NEURA_TIER3_PASSES=0    the same without tier 3's passes
    NEURA_TIER3=native, the same               tier 3 IR as machine code where tier 3 has a code generator
                                               (x86-64 Linux; elsewhere the IR interpreter), its register
                                               allocations checked, without and with NEURA_TIER_CHECK=2
    NEURA_TIER3=native with NEURA_TIER3_AFTER=7, and with NEURA_TIER3_PASSES=0, as for interp
    NEURA_TIER3=interp and native, NEURA_TIER3_AFTER=7 NEURA_TIER3_VERIFY=1, without --profile (and so against a
                                               reference without it): the variant of native programs that inlines
                                               calls, which --profile turns off
    NEURA_TIER3=interp NEURA_TIER_EAGER=1 NEURA_TIER_CHECK=1      the region check runs tier 3's checkable variant,
                                               and the same with NEURA_TIER3=native
    the shipped variant: no NEURA_TIER3, no verifier, without --profile (against a reference without it), alone,
                                               with NEURA_TIER_EAGER=1, also with --gc=serial, and with
                                               NEURA_TIER3_AFTER=7: the sparse-frame,
                                               inlining programs a release build runs; all but the
                                               serial one with --gc=auto (native on x86-64 Linux); every
                                               other tier 3 mode verifies, which forces full frames

and then repeats the comparison under sweeps of limits that land a trap on every
block, so that a deoptimization or a trap in place is exercised at each of them:

    --max-steps         every value from 1 to the run's steps when that is at most
                        2000, otherwise 200 values: 1..200 and the last 200
    --max-heap-cells    from the smallest value that admits the first allocation to
                        peak_heap_cells + 2: every value when that is at most 500
                        values, otherwise 200 spread values
    --max-frames        from 1 to the run's deepest call depth + 2
    --task-quantum      1..4, for programs that run tasks

Every mode runs the same image, so what the compiler does wrong is wrong in each of them. Two more comparisons
look at the compiler: the image built with --no-optimize must print the same and end with the same status, and a
program `No` (section_operands) compares what its image computes with the same calls computed at compile time.
A program `Nl` compares chains of the library's sequences, texts as keys of maps and sets, and appends to lists of
narrow types with plain loops that compute the same.

A difference is written to the report directory with the seed, the mode, the
limit, both outputs, and a shell command that reproduces it; the run goes on and
exits with status 1 at the end. A run that exceeds the time limit is a failure.
`--quick` runs a few seeds under coarse sweeps and is what CTest runs.
"""

import argparse
import concurrent.futures
import os
import random
import re
import shlex
import string
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

INTS = [
    ("int8", -128, 127, 8),
    ("int16", -32768, 32767, 16),
    ("int32", -2147483648, 2147483647, 32),
    ("int64", -9223372036854775808, 9223372036854775807, 64),
    ("uint8", 0, 255, 8),
    ("uint16", 0, 65535, 16),
    ("uint32", 0, 4294967295, 32),
    ("uint64", 0, 18446744073709551615, 64),
]

WORDS = ["alpha", "beta", "gamma", "delta", "été", "ñandú", "日本", "omega"]

# Every feature a program can use, in the order the coverage report lists them.
FEATURES = [
    "int-widths", "loops", "recursion", "mutual-recursion", "classes", "absent-optional", "destroy",
    "interfaces", "closures", "arrays", "lists", "index-fault", "text", "slice", "kernel", "floats", "nan",
    "tasks", "channels", "fault-path", "nan-payloads", "nan-stores", "nan-to-bits", "nan-negate-abs",
    "sqrt-special", "tuples", "enums", "any", "expressions", "counters", "operands",
    "chains", "text-keys", "narrow-lists",
]


def fill(text, **values):
    """Substitute `$name` in a template; braces are left alone."""
    return string.Template(text).substitute(**values)


class Program:
    """One generated program: its header comments, imports, declarations, and the
    calls its main makes, built from a seeded random source."""

    def __init__(self, seed):
        self.seed = seed
        self.random = random.Random(seed)
        self.imports = []
        self.declarations = []
        self.calls = []
        self.features = []
        self.fault_bits = []
        self.tasks = False
        self.next_id = 1

    def use(self, *aliases):
        for alias in aliases:
            if alias not in self.imports:
                self.imports.append(alias)

    def feature(self, *names):
        for name in names:
            if name not in self.features:
                self.features.append(name)

    def fault(self, name):
        """Claims the next bit of the fault mask for a failure path."""
        bit = len(self.fault_bits)
        self.fault_bits.append(name)
        return bit

    def pick(self, items):
        return items[self.random.randrange(len(items))]

    def chance(self, percent):
        return self.random.randrange(100) < percent

    def between(self, low, high):
        return self.random.randint(low, high)


IMPORTS = {
    "console": "Std.Io.Console",
    "program": "Std.Program",
    "int32s": "Std.Core.Int32",
    "result": "Std.Core.Result",
    "channels": "Std.Concurrent.Channel",
    "tasks": "Std.Concurrent.Task",
    "sorting": "Std.Collections.Sorting",
    "crc32": "Std.Digest.Crc32",
    "sha256": "Std.Digest.Sha256",
    "math": "Std.Math.Math",
    "strings": "Std.Text.Strings",
    "builders": "Std.Core.StringBuilder",
    "lists": "Std.Collections.Lists",
    "float64s": "Std.Core.Float64",
    "float32s": "Std.Core.Float32",
    "optional": "Std.Core.Optional",
    "sequences": "Std.Collections.Sequence",
    "maps": "Std.Collections.Map",
    "sets": "Std.Collections.Set",
    "ordering": "Std.Core.Ordering",
    "int64s": "Std.Core.Int64",
}


# --- sections -------------------------------------------------------------------------------------------------------
# Each section adds declarations and one `sN_run(size, faults) -> int64` function, whose result main mixes into the
# checksum. A section prints intermediate results so that a divergence shows in the output.

def fault_test(bit):
    return f"on(faults, {bit})"


def section_integers(p, k):
    """Checked integer arithmetic at one width, kept in range by construction near the bounds, with an overflow
    on the fault path."""
    p.feature("int-widths")
    name, low, high, width = p.pick(INTS)
    signed = low < 0
    c = p.between(2, 5)
    span = 8
    modulus = (high - span) // c
    ops = []
    pool = [
        "if (i % $p == $q) {\n                acc = acc ^ (acc >> $s);\n            }",
        "acc = acc / ((i % 4 + 1) as $T);",
        "let edge: $T = $high - ((i % 3) as $T);\n            acc = acc / 2 + edge / 2;",
        "acc = acc - (acc % 3);",
        "acc = acc | 1;",
        "if (i % 11 == 10) {\n                acc = $high;\n            }",
    ]
    if signed:
        pool.append("if (acc > 0) {\n                acc = acc - 1;\n            }")
    else:
        pool.append("acc = (acc << $s) | (acc >> ($width - $s));")
    for text in p.random.sample(pool, p.between(2, 4)):
        ops.append(fill(text, p=p.between(3, 9), q=p.between(0, 2), s=p.between(1, 3), T=name, high=high,
                        width=width))
    body = "\n            ".join(ops)
    flavors = [
        fill("let top: $T = $high;\n        acc = top + (acc | 1);", T=name, high=high),
        fill("acc = (acc | 2) * $high;", high=high),
        "acc = acc / (acc - acc);",
        fill("let wide: int32 = $width;\n        acc = acc << wide;", width=width),
    ]
    if signed:
        flavors.append(fill("let low: $T = $low;\n        acc = low - (acc | 1);", T=name, low=low))
    else:
        flavors.append(fill("let zero: $T = 0;\n        acc = zero - (acc | 1);", T=name))
    if width > 8:
        flavors.append(fill("acc = ((acc | 256) as uint8) as $T;", T=name))
    flavor = p.pick(flavors)
    bit = p.fault("overflow-" + name)
    reduce = "(value % 1000000007) as int64" if name == "uint64" else "value as int64"
    p.declarations.append(fill("""const s${k}_arith = func(n: int32, faulty: bool) -> $T {
    let acc: $T = $init;
    for (let i: int32 = 0; i < n; i++) {
        acc = (acc % $M) * $C + ((i % $K) as $T);
        $body
    }
    if (faulty) {
        $flavor
    }
    return acc;
};

const s${k}_run = func(size: int32, faults: int32) -> int64 {
    let value = s${k}_arith(size * $m + $a, $fault);
    console.println("s$k $T {}", value);
    return $reduce;
};
""", k=k, T=name, init=p.between(1, 9), M=modulus, C=c, K=span, body=body, flavor=flavor, m=p.between(2, 6),
                                a=p.between(0, 9), fault=fault_test(bit), reduce=reduce))
    p.calls.append(k)


def section_loops(p, k):
    """Counted, conditional, post-test, and for-each loops with break and continue."""
    p.feature("loops")
    shape = p.between(0, 3)
    a, b, c = p.between(2, 6), p.between(3, 9), p.between(1, 5)
    if shape == 0:
        body = """const s${k}_loops = func(n: int32) -> int64 {
    let total: int64 = 0;
    let i: int32 = 0;
    while (i < n) {
        let j: int32 = 0;
        do {
            if ((i + j) % $a == $c) {
                j++;
                continue;
            }
            if (j > $b) {
                break;
            }
            total = (total * 3 + ((i * j) as int64)) & Mask;
            j++;
        } while (j < $b + 3);
        i++;
    }
    return total;
};
"""
    elif shape == 1:
        body = """const s${k}_loops = func(n: int32) -> int64 {
    let total: int64 = 1;
    let steps: int32 = 0;
    let x: int64 = (n as int64) + $b;
    while (x != 1 && steps < n * $a + 20) {
        x = if (x % 2 == 0) x / 2 else 3 * x + 1;
        total = (total * 5 + x) & Mask;
        steps += 1;
    }
    return mix(total, steps as int64);
};
"""
    elif shape == 2:
        body = """const s${k}_loops = func(n: int32) -> int64 {
    let weights: int32[] = [$a, $b, $c, 7];
    let total: int64 = 0;
    for (let i: int32 = 0; i < n * 2; i += $c) {
        for (let w in weights) {
            if (w == $b) {
                continue;
            }
            last term = (w * (i + 1)) as int64;
            total = (total + term) & Mask;
            if (total % 97 == $a) {
                break;
            }
        }
    }
    return total;
};
"""
    else:
        body = """const s${k}_loops = func(n: int32) -> int64 {
    let total: int64 = 0;
    let count: int32 = 0;
    for (let v in 0 .. n * $a : $c) {
        count += 1;
        total = (total * 7 + (v as int64) + (count as int64)) & Mask;
        if (v % $b == 0) {
            total += 1;
        }
    }
    return total;
};
"""
    p.declarations.append(fill(body, k=k, a=a, b=b, c=c) + fill("""
const s${k}_run = func(size: int32, faults: int32) -> int64 {
    let value = s${k}_loops(size * $m);
    console.println("s$k loops {}", value);
    return value;
};
""", k=k, m=p.between(2, 5)))
    p.calls.append(k)


def section_recursion(p, k):
    """Direct recursion and mutual recursion with a depth from the input; past the frame limit on the fault path."""
    p.feature("recursion", "mutual-recursion")
    bit = p.fault("deep-recursion")
    a, b = p.between(2, 7), p.between(3, 11)
    p.declarations.append(fill("""const s${k}_descend = func(depth: int32, acc: int64) -> int64 {
    if (depth <= 0) {
        return acc;
    }
    return s${k}_descend(depth - 1, mix(acc, (depth as int64) + $a));
};

const s${k}_tree = func(n: int32) -> int64 {
    if (n < 2) {
        return n as int64;
    }
    return s${k}_tree(n - 1) + s${k}_tree(n - 2) * $a;
};

const s${k}_ping = func(depth: int32, acc: int64) -> int64 {
    if (depth <= 0) {
        return acc;
    }
    return s${k}_pong(depth - 1, mix(acc, 1));
};

const s${k}_pong = func(depth: int32, acc: int64) -> int64 {
    if (depth <= 0) {
        return mix(acc, 2);
    }
    return s${k}_ping(depth - 1, mix(acc, (depth as int64) * $b));
};

const s${k}_run = func(size: int32, faults: int32) -> int64 {
    let depth = size % $d + $e;
    let down = s${k}_descend(depth, 0);
    let tree = s${k}_tree(size % 8 + $f);
    let pair = s${k}_ping(depth + 1, 0);
    console.println("s$k recursion {} {} {}", down, tree, pair);
    if ($fault) {
        console.println("s$k deep {}", s${k}_descend(1000000, 0));
    }
    return mix(mix(down, tree), pair);
};
""", k=k, a=a, b=b, d=p.between(7, 23), e=p.between(3, 9), f=p.between(2, 5), fault=fault_test(bit)))
    p.calls.append(k)


def section_classes(p, k):
    """Classes with fields, an optional one unwrapped while absent on the fault path, inheritance, independent
    instances, and destroy followed by a use on the fault path."""
    p.feature("classes", "absent-optional", "destroy")
    bit_field = p.fault("absent-optional")
    bit_destroy = p.fault("use-after-destroy")
    a, b, c = p.between(2, 9), p.between(1, 7), p.between(3, 40)
    p.declarations.append(fill("""let Base$k = class (
    export let total: int64 = 0;
    export let count: int32 = 0;
    export let note: int64? = nil;
    export let label: string = "base$k";

    export let add = func(value: int64) -> void {
        total = (total * $a + value) & Mask;
        count += 1;
    };

    export let weigh = func() -> int64 {
        return total + (count as int64);
    };

    export let set_note = func(value: int64) -> void {
        note = value;
    };
);

let Derived$k = class:Base$k (
    export let extra: int64 = $c;

    export override let weigh = func() -> int64 {
        return total * 2 + (count as int64) + extra;
    };
);

const s${k}_run = func(size: int32, faults: int32) -> int64 {
    let items: List<Base$k> = new;
    for (let i: int32 = 0; i < size % 5 + $b; i++) {
        if (i % 2 == 0) {
            items.append(new Base$k());
        } else {
            items.append(new Derived$k());
        }
    }
    let check: int64 = 0;
    for (let round: int32 = 0; round < size; round++) {
        for (let i: int32 = 0; i < items.length; i++) {
            items[i].add((round * 3 + i) as int64);
            if (i % 2 == 0) {
                items[i].set_note(items[i].weigh());
            }
        }
    }
    for (let i: int32 = 0; i < items.length; i++) {
        check = mix(check, items[i].weigh());
        if (i % 2 == 0 || $field) {
            check = mix(check, items[i].note as int64);
        }
        console.println("s$k item {} {} {}", i, items[i].count, items[i].weigh());
    }
    let scratch = new Derived$k();
    scratch.add(check);
    scratch.label = "scratch";
    console.println("s$k {} {}", scratch.label, scratch.weigh());
    destroy scratch;
    if ($destroy) {
        console.println("s$k after destroy {}", scratch.label);
    }
    return check;
};
""", k=k, a=a, b=b, c=c, field=fault_test(bit_field), destroy=fault_test(bit_destroy)))
    p.calls.append(k)


def section_interfaces(p, k):
    """An interface with several implementations, called through the interface type."""
    p.feature("interfaces", "classes")
    count = p.between(2, 4)
    implementations = []
    names = ["Left", "Right", "Mid", "Edge"]
    for index in range(count):
        a, b = p.between(2, 9), p.between(1, 20)
        formulas = [
            f"(value * {a} + (bias as int64) + {b}) & Mask",
            f"(value + (bias as int64) * {a} + {b}) & Mask",
            f"(value ^ {b}) + (bias as int64) * {a}",
            f"value % {b + 3} + (bias as int64) + {a}",
        ]
        implementations.append(fill("""let $name$k = class implements Op$k (
    let bias: int32;
    export let init = func(start: int32) -> void {
        bias = start;
    };
    export let apply = func(value: int64) -> int64 {
        bias += 1;
        return $formula;
    };
    export let name = func() -> string => "$name$k";
);
""", name=names[index], k=k, formula=p.pick(formulas)))
    construct = "\n    ".join(f"ops.append(new {names[index]}{k}({p.between(0, 9)}));" for index in range(count))
    p.declarations.append(fill("""let Op$k = interface (
    let apply = func(value: int64) -> int64;
    let name = func() -> string;
    let describe = func() -> string {
        return "<" + name() + ">";
    };
);

""", k=k) + "\n".join(implementations) + fill("""
const s${k}_through = func(op: Op$k, value: int64) -> int64 => op.apply(value) + op.apply(value + 1);

const s${k}_run = func(size: int32, faults: int32) -> int64 {
    let ops: List<Op$k> = new;
    $construct
    let check: int64 = 0;
    for (let round: int32 = 0; round < size * $m; round++) {
        last op = ops[round % ops.length];
        check = mix(check, s${k}_through(op, check % 1000));
        if (round % $n == 0) {
            console.println("s$k {} {}", op.describe(), check);
        }
    }
    return check;
};
""", k=k, construct=construct, m=p.between(2, 4), n=p.between(3, 7)))
    p.calls.append(k)


def section_closures(p, k):
    """Closures returned from functions, composed, stored in an array, and called."""
    p.feature("closures")
    bit = p.fault("closure-division")
    a, b = p.between(2, 9), p.between(1, 30)
    p.declarations.append(fill("""const s${k}_make = func(offset: int64) -> func(int64) -> int64 {
    return new func(value: int64) -> int64 {
        return (value * $a + offset) & Mask;
    };
};

const s${k}_compose = func(first: func(int64) -> int64, second: func(int64) -> int64) -> func(int64) -> int64 {
    return new func(value: int64) -> int64 {
        return second(first(value));
    };
};

const s${k}_run = func(size: int32, faults: int32) -> int64 {
    let scale: int64 = (size as int64) + $b;
    let adders: (func(int64) -> int64)[] = [s${k}_make(1), s${k}_make(scale), s${k}_make($b)];
    let both = s${k}_compose(adders[0], adders[1]);
    let bump = func(value: int64) -> int64 {
        return value + scale;
    };
    let state: int64 = scale;
    last alias: &int64 = &state;
    last increment = func {
        alias += 1;
    };
    increment();
    let check: int64 = state;
    for (let i: int32 = 0; i < size * $m; i++) {
        check = mix(check, both(adders[i % 3](bump(check) & 255)));
    }
    console.println("s$k closures {}", check);
    if ($fault) {
        let broken = func(value: int64) -> int64 {
            return 100 / (value - value);
        };
        check = mix(check, broken(check));
    }
    return check;
};
""", k=k, a=a, b=b, m=p.between(2, 6), fault=fault_test(bit)))
    p.calls.append(k)


def section_collections(p, k):
    """Arrays and lists of several element types with append, remove, nested arrays, and an index out of bounds
    on the fault path."""
    p.feature("arrays", "lists", "index-fault")
    bit = p.fault("index-out-of-bounds")
    a, b = p.between(3, 13), p.between(1, 9)
    kinds = [
        ("int32", "(i * $a + $b) % 97", "(items[i] as int64)"),
        ("int64", "((i as int64) * $a + $b) * 1000003", "(items[i] % 1009)"),
        ("uint8", "((i * $a + $b) % 251) as uint8", "(items[i] as int64)"),
        ("int16", "((i * $a + $b) % 300) as int16", "(items[i] as int64)"),
    ]
    element, make, read = p.pick(kinds)
    fault_text = p.pick([
        "check = mix(check, items[items.length] as int64);",
        "check = mix(check, items[0 - 1 - (size % 2)] as int64);",
        "items.remove_at(items.length);",
        "check = mix(check, grid[1][items.length + 5] as int64);",
    ])
    p.declarations.append(fill("""const s${k}_grid = func(size: int32) -> int32[][] {
    last row = 0 .. size;
    {
        last middle = [size, $a];
        return [row, middle, row];
    }
};

const s${k}_run = func(size: int32, faults: int32) -> int64 {
    let items: List<$E> = new;
    for (let i: int32 = 0; i < size * $m + 3; i++) {
        items.append($make);
    }
    let check: int64 = 0;
    for (let i: int32 = 0; i < items.length; i++) {
        check = mix(check, $read);
    }
    while (items.length > size) {
        items.remove_at(items.length / 2);
        if (items.length % 3 == 0) {
            check = mix(check, items[0] as int64);
        }
    }
    items.append(items[0]);
    let grid = s${k}_grid(4);
    grid[2][2] = $b;
    let marks: bool[] = [true, false, true, false];
    for (let i: int32 = 0; i < items.length; i++) {
        let swap = items[i];
        items[i] = items[items.length - 1 - i];
        items[items.length - 1 - i] = swap;
        marks[i % 4] = !marks[i % 4];
    }
    for (let i = 0; i < items.length; i++) {
        last iteration = s${k}_grid(i % 4);
        if (i % 2 == 0) {
            continue;
        }
        check = mix(check, (iteration[0].length + iteration[2].length) as int64);
    }
    let flags: int64 = 0;
    for (let flag in marks) {
        flags = flags * 2 + (if (flag) 1 else 0);
    }
    let words: List<string> = new;
    for (let i: int32 = 0; i < size % 6 + 2; i++) {
        words.append("w" + i.to_string());
    }
    check = mix(check, (grid[0][2] + grid[1][1]) as int64);
    check = mix(check, flags);
    console.println("s$k collections {} {} {} {}", items.length, check, words.length, words[words.length - 1]);
    if ($fault) {
        $fault_text
    }
    return check;
};
""", k=k, E=element, make=make.replace("$a", str(a)).replace("$b", str(b)),
                                read=read, m=p.between(2, 5), a=a, b=b, fault=fault_test(bit),
                                fault_text=fault_text))
    p.calls.append(k)


def section_text(p, k):
    """Text built with a builder and by concatenation, split, trimmed, and sliced; a slice inside a character on
    the fault path."""
    p.feature("text", "slice")
    bit = p.fault("slice-boundary")
    words = ", ".join(f'"{w}"' for w in p.random.sample(WORDS, 4))
    sep = p.pick([",", ";", "|"])
    p.use("builders", "strings")
    p.declarations.append(fill("""const s${k}_run = func(size: int32, faults: int32) -> int64 {
    let words: string[] = [$words];
    let builder = builders.create();
    for (let i: int32 = 0; i < size + $a; i++) {
        if (i > 0) {
            builder.append("$sep");
        }
        if (i % 3 == 1) {
            builder.append(" ");
        }
        builder.append(words[i % 4]);
        builder.append_int((i * $b) as int64);
    }
    let text = builder.to_string();
    let parts = strings.split(text, "$sep");
    let check: int64 = 0;
    let rebuilt: List<string> = new;
    for (let part in parts) {
        last trimmed = strings.trim(part);
        rebuilt.append(trimmed);
        for (let i: int32 = 0; i < trimmed.byte_length; i++) {
            check = mix(check, trimmed.byte_at(i) as int64);
        }
    }
    let joined = strings.join(rebuilt, "/");
    let first = strings.index_of(joined, "/");
    let head = if (first > 0) joined.slice(0, first) else joined;
    let tail = joined.slice(joined.byte_length - 1, joined.byte_length);
    console.println("s$k text {} {} {} {}", parts.length, head, tail, joined.byte_length);
    let greeting = "été " + head;
    console.println("s$k {}", greeting.slice(0, 2) + greeting.slice(5, greeting.byte_length));
    if ($fault) {
        console.println("s$k {}", greeting.slice(0, 1));
    }
    return mix(check, (joined.byte_length as int64));
};
""", k=k, words=words, sep=sep, a=p.between(3, 8), b=p.between(2, 9), fault=fault_test(bit)))
    p.calls.append(k)


def section_kernel(p, k):
    """Standard library kernels: a checksum, a digest, a sort, and text hashing."""
    p.feature("kernel", "lists")
    p.use("crc32", "sha256", "sorting", "strings")
    a, b = p.between(3, 31), p.between(1, 17)
    p.declarations.append(fill("""const s${k}_run = func(size: int32, faults: int32) -> int64 {
    let data: List<uint8> = new;
    for (let i: int32 = 0; i < size * $m + 5; i++) {
        data.append(((i * $a + $b) % 251) as uint8);
    }
    let check: int64 = ((crc32.of(data) % 1000003) as int64);
    let digest = sha256.of(data);
    for (let byte in digest) {
        check = mix(check, byte as int64);
    }
    let keys: List<int64> = new;
    let seed: int64 = $a;
    for (let i: int32 = 0; i < size + 4; i++) {
        seed = (seed * 1103515245 + 12345) & 2147483647;
        keys.append(seed % 10007 - 5000);
    }
    sorting.sort_ascending(keys);
    for (let i: int32 = 1; i < keys.length; i++) {
        if (keys[i - 1] > keys[i]) {
            console.println("s$k unsorted");
        }
    }
    check = mix(check, keys[0] + 5000);
    check = mix(check, keys[keys.length - 1] + 5000);
    check = mix(check, (strings.hash("kernel $k" + size.to_string()) % 65521) as int64);
    console.println("s$k kernel {} {} {}", digest.length, keys[0], check);
    return check;
};
""", k=k, m=p.between(2, 9), a=a, b=b))
    p.calls.append(k)


def section_floats(p, k):
    """Float arithmetic, infinities, NaN-producing operations, and a NaN converted to an integer on the fault
    path."""
    p.feature("floats", "nan")
    p.use("math")
    bit = p.fault("nan-conversion")
    a, b = p.pick(["0.75", "0.5", "1.25", "0.125"]), p.pick(["0.125", "2.5", "0.0625"])
    p.declarations.append(fill("""const s${k}_fold = func(x: float64) -> int64 {
    if (x != x) {
        return -1;
    }
    if (x > 1000000000.0 || x < -1000000000.0) {
        return -2;
    }
    return (x * 1000.0) as int64;
};

const s${k}_run = func(size: int32, faults: int32) -> int64 {
    let x: float64 = $start;
    let y: float32 = 1.5;
    let nans: int32 = 0;
    let check: int64 = 0;
    for (let i: int32 = 0; i < size * $m; i++) {
        x = x * $a + (i as float64) * $b;
        y = y / 2.0 + 1.25;
        if (i % $n == 3) {
            x = x / 0.0;
        }
        if (i % $n == 4) {
            x = x - x;
        }
        if (x != x) {
            nans += 1;
            x = math.sqrt(-1.0) + 1.0;
            x = (i as float64);
        }
        check = mix(check, s${k}_fold(x) + s${k}_fold(y as float64));
    }
    let root = math.sqrt(x * x + 2.0);
    let logged = math.log(-1.0);
    console.println("s$k floats {} {} {} {} {}", x, y, root, logged, nans);
    check = mix(check, s${k}_fold(logged) + s${k}_fold(root) + (nans as int64));
    if (logged < 1.0 || logged >= 1.0 || logged == logged) {
        console.println("s$k ordered");
    }
    if ($fault) {
        check = mix(check, (logged as int64));
    }
    return check;
};
""", k=k, start=p.pick(["1.0", "0.5", "3.75"]), m=p.between(2, 6), a=a, b=b, n=p.between(5, 9),
                                fault=fault_test(bit)))
    p.calls.append(k)


def section_tasks(p, k):
    """A producer task and a consumer connected by a channel, and a fan-out of tasks joined in a scope; a task that
    traps on the fault path."""
    p.feature("tasks", "channels")
    p.tasks = True
    p.use("channels", "tasks")
    bit = p.fault("task-trap")
    a = p.between(2, 7)
    p.declarations.append(fill("""const s${k}_produce = func(out: channels.Sender<int32>, closer: channels.Closer<int32>, n: int32, broken: bool) -> int32 {
    for (let i: int32 = 0; i < n; i++) {
        out.send(i * $a + 1);
    }
    if (broken) {
        console.println("s$k producer trapping {}", n / (n - n));
    }
    closer.close();
    return n;
};

const s${k}_consume = func(incoming: channels.Receiver<int32>) -> int64 {
    let sum: int64 = 0;
    let open = true;
    while (open) {
        match (incoming.receive()) {
            channels.Received.Value(value) => {
                sum = (sum * 7 + (value as int64)) & Mask;
            },
            _ => {
                open = false;
            },
        }
    }
    return sum;
};

const s${k}_work = func(id: int32, n: int32) -> int64 {
    let total: int64 = 0;
    for (let i: int32 = 0; i < n; i++) {
        total = (total * 3 + (id as int64) + (i as int64)) & Mask;
    }
    return total;
};

const s${k}_run = func(size: int32, faults: int32) -> int64 {
    let (out, incoming, closer) = channels.open<int32>($cap);
    let total: int64 = 0;
    scope {
        let producer = spawn s${k}_produce(out, closer, size + $b, $fault);
        total = s${k}_consume(incoming);
        total = mix(total, producer.join() as int64);
    }
    let fan: int64 = 0;
    scope {
        let pending: List<tasks.Task<int64>> = new;
        for (let id: int32 = 0; id < size % 4 + 2; id++) {
            pending.append(spawn s${k}_work(id, size + id));
        }
        for (let task: tasks.Task<int64> in pending) {
            fan = mix(fan, task.join());
        }
    }
    console.println("s$k tasks {} {}", total, fan);
    return mix(total, fan);
};
""", k=k, a=a, b=p.between(2, 9), cap=p.pick([0, 1, 2, 3]), fault=fault_test(bit)))
    p.calls.append(k)


# Bit patterns of binary64 for section_nan_bits: NaNs with payloads (quiet and signalling, both signs), the
# canonical NaN, the hardware's default NaN, zeros, infinities, a subnormal, -1 and ordinary values.
NAN_BITS64 = ["9221120237041090561", "18444492273895866370", "9218868437227405313", "18443366373989023747",
              "9221120237041090560", "18444492273895866368", "9219994337134247936", "18446744073709551615"]
SPECIAL_BITS64 = ["0", "9223372036854775808", "9218868437227405312", "18442240474082181120", "1",
                  "13830554455654793216", "4609434218613702656", "4611686018427387904", "4503599627370495"]
NAN_BITS32 = ["2143289345", "4290772994", "2139095041", "4288675843", "2143289344", "4290772992"]
SPECIAL_BITS32 = ["0", "2147483648", "2139095040", "4286578688", "1", "1069547520"]


def section_nan_bits(p, k):
    """NaNs with payloads, quiet and signalling, of both signs and both formats, through arithmetic, negation and
    abs into a field, a list element, a call argument and a returned value, read back through to_bits and hash
    codes, narrowed to binary32, and square roots of special values; the bits are folded into the checksum."""
    p.feature("floats", "nan", "nan-payloads", "nan-stores", "nan-to-bits", "nan-negate-abs", "sqrt-special")
    p.use("math", "lists", "float64s", "float32s")
    wide = p.random.sample(NAN_BITS64, 4) + p.random.sample(SPECIAL_BITS64, p.between(3, 5))
    narrow = p.random.sample(NAN_BITS32, 3) + p.random.sample(SPECIAL_BITS32, p.between(2, 3))
    op = p.pick(["a + b", "a - b", "a * b", "a / b", "b - a"])
    other = p.pick(["a * 0.5", "a / b + 1.0", "a - a", "(a + 1.0) * b"])
    p.declarations.append(fill("""let Cell$k = class (
    export let wide: float64 = 0.0;
    export let narrow: float32 = 0.0 as float32;
);

const s${k}_through = func(x: float64, depth: int32) -> float64 {
    if (depth <= 0) {
        return x;
    }
    return s${k}_through(x, depth - 1);
};

const s${k}_fold = func(bits: uint64) -> int64 => ((bits >> 34) as int64) ^ ((bits & 1073741823) as int64);

const s${k}_run = func(size: int32, faults: int32) -> int64 {
    let patterns: uint64[] = [$wide];
    let singles: uint32[] = [$narrow];
    let cell = new Cell$k();
    let cells = lists.filled<float64>(4, 0.0);
    let check: int64 = 0;
    for (let i: int32 = 0; i < size * $m; i++) {
        let a = float64.from_bits(patterns[i % patterns.length]);
        let b = float64.from_bits(patterns[(i * $s + 1) % patterns.length]);
        let r = $op;
        let q = $other;
        let n = -r;
        let m = float64s.abs(q);
        cell.wide = r;
        cells[i % 4] = n;
        let root = math.sqrt(a);
        let passed = s${k}_through(q, 1);
        let x = float32.from_bits(singles[i % singles.length]);
        let y = float32.from_bits(singles[(i + $t) % singles.length]);
        let z = x * y;
        cell.narrow = -z;
        check = mix(check, s${k}_fold(r.to_bits()) + s${k}_fold(n.to_bits()) + s${k}_fold(m.to_bits()));
        check = mix(check, s${k}_fold(cell.wide.to_bits()) + s${k}_fold(cells[(i + 3) % 4].to_bits()));
        check = mix(check, s${k}_fold(root.to_bits()) + s${k}_fold(passed.to_bits()) + (q.hash_code() as int64));
        check = mix(check, (z.to_bits() as int64) + (cell.narrow.to_bits() as int64) +
                           ((r as float32).to_bits() as int64) + (float32s.abs(z).to_bits() as int64));
        check = mix(check, s${k}_fold((x as float64).to_bits()) + (z.hash_code() as int64));
        if (i % $p == 0) {
            console.println("s$k nan bits {} {:x} {:x} {:x} {:x}", i, r.to_bits(), n.to_bits(), root.to_bits(),
                            z.to_bits());
        }
    }
    console.println("s$k nan check {}", check);
    return check;
};
""", k=k, wide=", ".join(wide), narrow=", ".join(narrow), op=op, other=other, m=p.between(2, 5),
                                s=p.between(2, 5), t=p.between(1, 3), p=p.between(3, 7)))
    p.calls.append(k)


def section_tuples(p, k):
    """Tuples stored inline: in locals, parameters, results, class fields, a module global, a closure capture and
    the elements of lists and arrays, nested, with their value members; the words are folded into the checksum."""
    p.feature("tuples", "classes", "lists", "arrays", "closures")
    a, b, c = p.between(2, 7), p.between(3, 9), p.between(5, 40)
    shapes = [
        ("(int32, (int64, string))", "(i, ((i as int64) * $a, \"t\" + i.to_string()))",
         "(t[0] as int64) + t[1][0] + (t[1][1].byte_length as int64)"),
        ("(bool, int32, string)", "(i % 2 == 0, i * $b, \"u\" + (i % 4).to_string())",
         "(t[1] as int64) + (t[2].byte_length as int64) + (if (t[0]) 7 else 3)"),
        ("(uint8, (int16, bool), int64)", "((i % 200) as uint8, ((i * 3) as int16, i % 3 == 0), (i as int64) * $c)",
         "(t[0] as int64) + (t[1][0] as int64) + t[2] + (if (t[1][1]) 1 else 0)"),
    ]
    shape, make, read = p.pick(shapes)
    pair = p.pick(["(int32, int32)", "(int64, bool)", "(string, int32)"])
    pair_make = {"(int32, int32)": "(i, i * $a)", "(int64, bool)": "((i as int64) * $b, i % 2 == 0)",
                 "(string, int32)": "(\"p\" + i.to_string(), i + $a)"}[pair]
    pair_read = {"(int32, int32)": "(x[0] + x[1]) as int64", "(int64, bool)": "x[0] + (if (x[1]) 5 else 2)",
                 "(string, int32)": "(x[0].byte_length + x[1]) as int64"}[pair]
    p.declarations.append(fill("""let s${k}_global: (int32, int64) = (1, 2);

const s${k}_make = func(i: int32) -> $S => $make;

const s${k}_read = func(t: $S, acc: int64) -> int64 => mix(acc, $read);

const s${k}_swap = func(x: (int32, int64)) -> (int64, int32) => (x[1], x[0]);

let S${k}Holder = class (
    export let cursor: $S;
    export let marks: (int32, bool) = (0, false);
    export let rows: List<$S> = new;
    export let init = func(start: $S) {
        cursor = start;
    };
    export let put = func(next: $S, index: int32) {
        cursor = next;
        marks = (index, index % 3 == 0);
        rows.append(next);
    };
);

const s${k}_run = func(size: int32, faults: int32) -> int64 {
    let first = s${k}_make(0);
    let holder = new S${k}Holder(first);
    let acc: int64 = 0;
    holder.put(first, 0);
    for (let i: int32 = 1; i < size + 4; i++) {
        let row = s${k}_make(i);
        holder.put(row, i);
        acc = s${k}_read(holder.cursor, acc);
        if (i % 3 == 0) {
            holder.rows[i / 3] = s${k}_make(i * 2);
        }
        acc = mix(acc, (holder.marks[0] as int64) + (if (holder.marks[1]) 11 else 1));
    }
    let items_by_index: $P[] = [$pm0, $pm1, $pm2];
    let sums: List<$P> = new;
    for (let i: int32 = 0; i < size % 4 + 2; i++) {
        sums.append($pm);
    }
    for (let x in items_by_index) {
        acc = mix(acc, $pr);
    }
    for (let x in sums) {
        acc = mix(acc, $pr);
    }
    let captured: (int32, string) = (size, "cap");
    let probe = func(x: int32) -> (int32, int32) => (captured[0] + x, x * $a);
    let probed = probe(size);
    s${k}_global = (probed[0], (probed[1] as int64) + s${k}_global[1]);
    let swapped = s${k}_swap(s${k}_global);
    acc = mix(acc, swapped[0] + (swapped[1] as int64));
    let last_row = holder.rows[holder.rows.length - 1];
    console.println("s$k tuples {} {} {} {}", holder.rows.length, last_row, holder.cursor, s${k}_global);
    console.println("s$k members {} {} {}", last_row.hash_code(), last_row.equals(holder.cursor),
                    holder.rows.equals(holder.rows));
    console.println("s$k table {} {}", items_by_index, sums.hash_code());
    return mix(acc, (last_row.hash_code() as int64) + (holder.rows.length as int64));
};
""", k=k, S=shape, make=make.replace("$a", str(a)).replace("$b", str(b)).replace("$c", str(c)),
                                read=read, a=a, b=b, P=pair,
                                pm0=re.sub(r"\bi\b", "0", pair_make).replace("$a", str(a)).replace("$b", str(b)),
                                pm1=re.sub(r"\bi\b", "size", pair_make).replace("$a", str(a)).replace("$b", str(b)),
                                pm2=re.sub(r"\bi\b", "7", pair_make).replace("$a", str(a)).replace("$b", str(b)),
                                pm=pair_make.replace("$a", str(a)).replace("$b", str(b)),
                                pr=pair_read))
    p.calls.append(k)


def section_enums(p, k):
    """Payload enums stored inline: a random choice of variants whose payloads share pooled words, in locals,
    parameters, results, class fields, a tuple field, a module global, a closure capture and the elements of lists
    and arrays; each value is matched and folded into the checksum, and its text is printed."""
    p.feature("enums", "classes", "lists", "arrays", "closures")
    p.use("optional")
    a, b, c = p.between(2, 9), p.between(3, 11), p.between(1, 6)
    E = f"S{k}Shape"
    pair = p.pick([("(int32, string)", "(i, \"p\" + i.to_string())", "(x[0] + x[1].byte_length) as int64",
                    "x[1]"),
                   ("(int64, bool)", "((i as int64) * $b, i % 2 == 0)", "x[0] + (if (x[1]) 5 else 2)",
                    "x[1].to_string()")])
    variants = [
        ("Dot", "Dot", f"{E}.Dot", "1", "\"dot\""),
        ("Count", "Count(int32)", f"{E}.Count(i * $a)", "v as int64", "\"count \" + v.to_string()"),
        ("Big", "Big(int64, int32)", f"{E}.Big((i as int64) * $b, i)", "big + (small as int64)",
         "\"big \" + big.to_string()"),
        ("Name", "Name(string, int32)", f"{E}.Name(\"n\" + i.to_string(), i + $a)",
         "(text.byte_length + v) as int64", "\"name \" + text"),
        ("Pair", f"Pair({pair[0]})", f"{E}.Pair({pair[1]})", pair[2], "\"pair \" + " + pair[3]),
        ("Maybe", "Maybe(optional.Optional<int32>)",
         f"{E}.Maybe(if (i % 2 == 0) optional.Optional<int32>.Some(i) else optional.Optional<int32>.None)",
         "optional.value_or<int32>(o, 13) as int64", "\"maybe \" + optional.value_or<int32>(o, -1).to_string()"),
        ("Rows", "Rows(List<int32>)", f"{E}.Rows(new([i, i + 1, i * $c]))", "(rows.length + rows[0]) as int64",
         "\"rows \" + rows.length.to_string()"),
        ("Real", "Real(float64)", f"{E}.Real((i as float64) * 0.5)", "(r * 4.0) as int64",
         "\"real \" + r.to_string()"),
    ]
    bindings = {"Dot": "", "Count": "(v)", "Big": "(big, small)", "Name": "(text, v)", "Pair": "(x)",
                "Maybe": "(o)", "Rows": "(rows)", "Real": "(r)"}
    chosen = p.random.sample(variants, p.between(3, len(variants)))
    if not any(name == "Count" for name, *_ in chosen):
        chosen.append(variants[1])
    declaration = ", ".join(decl for _, decl, _, _, _ in chosen)
    makes = "\n".join(f"    if (pick == {n}) {{ return {make}; }}" for n, (_, _, make, _, _) in enumerate(chosen[:-1]))
    reads = "\n".join(f"        {E}.{name}{bindings[name]} => {read}," for name, _, _, read, _ in chosen)
    texts = "\n".join(f"        {E}.{name}{bindings[name]} => {text}," for name, _, _, _, text in chosen)
    p.declarations.append(fill("""const $E = enum ($D);

let s${k}_global: $E = $first;

const s${k}_make = func(i: int32) -> $E {
    last pick = i % $n;
$makes
    return $last;
};

const s${k}_read = func(s: $E, acc: int64) -> int64 => mix(acc, match (s) {
$reads
});

const s${k}_text = func(s: $E) -> string => match (s) {
$texts
};

let S${k}Holder = class (
    export let cursor: $E = $first;
    export let marks: (int32, $E) = (0, $first);
    export let rows: List<$E> = new;
    export let put = func(next: $E, index: int32) {
        marks = (index, cursor);
        cursor = next;
        rows.append(next);
    };
);

const s${k}_run = func(size: int32, faults: int32) -> int64 {
    let holder = new S${k}Holder();
    let acc: int64 = 0;
    for (let i: int32 = 0; i < size + 5; i++) {
        holder.put(s${k}_make(i), i);
        acc = s${k}_read(holder.cursor, acc);
        acc = s${k}_read(holder.marks[1], mix(acc, holder.marks[0] as int64));
        if (i % 3 == 0) {
            holder.rows[i / 3] = s${k}_make(i * 2 + 1);
        }
    }
    let items_by_index: $E[] = [s${k}_make(size), s${k}_make(size + 1), s${k}_make(size + 2)];
    for (let s in items_by_index) {
        acc = s${k}_read(s, acc);
    }
    for (let s in holder.rows) {
        acc = s${k}_read(s, acc);
    }
    let captured = s${k}_make(size + $c);
    let probe = func(x: int32) -> $E => match (captured) {
        $E.Count(v) => $E.Count(v + x),
        _ => s${k}_make(x),
    };
    s${k}_global = probe(size);
    acc = s${k}_read(s${k}_global, acc);
    console.println("s$k enums {} {} {} {}", holder.rows.length, s${k}_text(holder.cursor),
                    s${k}_text(holder.rows[holder.rows.length - 1]), s${k}_text(s${k}_global));
    return acc;
};
""", k=k, E=E, D=declaration, n=len(chosen), c=c,
                                makes=makes.replace("$a", str(a)).replace("$b", str(b)).replace("$c", str(c)),
                                last=chosen[-1][2].replace("$a", str(a)).replace("$b", str(b)).replace("$c", str(c)),
                                first=re.sub(r"\bi\b", "(0)", chosen[0][2]).replace("$a", str(a)).replace("$b", str(b))
                                .replace("$c", str(c)),
                                reads=reads, texts=texts))
    p.calls.append(k)


def section_float_texts(p, k):
    """The bits of floats used as integers while the floats are in vector registers: their decimal texts beside
    those of small integers, with several floats of both formats live across each text and read after it. Every
    operand is a variable and the texts divide the float operations, so that the loop's blocks lift and run
    natively."""
    p.feature("floats", "nan-to-bits", "text")
    p.use("lists")
    formats = ["float32"] * p.between(2, 6) + ["float64"] * p.between(1, 3)
    p.random.shuffle(formats)
    names = [f"x{i}" for i in range(len(formats))]
    starts = "\n".join(f"    let {name}: {kind} = {p.pick(['1.5', '0.75', '3.25'])};"
                       for name, kind in zip(names, formats))
    body = []
    for i, (name, kind) in enumerate(zip(names, formats)):
        body.append(f"{name} = {name} {p.pick('+*')} {'grow' if kind == 'float64' else 'grow32'};")
        other = p.pick([n for n, f in zip(names, formats) if f == kind])
        value = f"({name} {p.pick('+*')} {other})" if p.chance(60) else name
        body.append(f"let t{i} = {value}.to_bits().to_string();")
        if p.chance(50):
            body.append(f"let n{i} = (i * {p.between(3, 31)}).to_string();")
            body.append(f"text = t{i} + n{i};")
        else:
            body.append(f"text = t{i};")
        body.append("check = mix(check, " + p.pick([
            "text.hash_code() as int64",
            "(text.byte_length * 256 + (text.byte_at(text.byte_length - 1) as int32)) as int64"]) + ");")
    reads = [f"{name}.to_bits()" if kind == "float64" else f"({name}.to_bits() as uint64)"
             for name, kind in zip(names, formats)]
    p.declarations.append(fill("""const s${k}_floats = func(n: int32, grow: float64, grow32: float32) -> int64 {
$starts
    let check: int64 = 0;
    let text = "";
    let bits = lists.filled<uint32>(4, 0);
    for (let i: int32 = 0; i < n; i++) {
$body
        bits[i % 4] = $narrow.to_bits();
        check = mix(check, bits[(i + $a) % 4] as int64);
    }
    let folded: uint64 = 0;
$reads
    return mix(check, (folded & 1073741823) as int64);
};

const s${k}_run = func(size: int32, faults: int32) -> int64 {
    let value = s${k}_floats(size * 2 + 20, 1.0009765625, 1.0009765625);
    console.println("s$k float texts {}", value);
    return value;
};
""", k=k, starts=starts, body="\n".join(" " * 8 + line for line in body), a=p.between(0, 3),
                                narrow=names[formats.index("float32")],
                                reads="\n".join(f"    folded = folded ^ {read};" for read in reads)))
    p.calls.append(k)


SECTIONS = [
    (section_integers, 100),
    (section_loops, 80),
    (section_recursion, 70),
    (section_classes, 75),
    (section_interfaces, 65),
    (section_closures, 65),
    (section_collections, 80),
    (section_text, 65),
    (section_kernel, 55),
    (section_floats, 65),
    (section_tasks, 30),
]


def section_any(p, k):
    """Pack mixed exact-width scalars and match them after collection storage."""
    p.feature("any", "arrays", "floats", "nan-payloads")
    number = p.between(1, 200)
    half = p.between(31745, 32767)
    brain = p.between(32641, 32767)
    p.declarations.append(fill("""const s${k}_read = func(value: any) -> int64 => match (value) {
    small: int32 => small as int64,
    wide: int64 => wide,
    half: float16 => half.to_bits() as int64,
    brain: bfloat16 => brain.to_bits() as int64,
    flag: bool => if (flag) 1 else 0,
    text: string => text.byte_length as int64,
    _ => -1,
};

const s${k}_read_optional = func(value: any?) -> int64 => if (value != nil) s${k}_read(value) else 7;

const s${k}_run = func(size: int32, faults: int32) -> int64 {
    last values: any?[] = [$number as int32, $number as int64, float16.from_bits($half as uint16),
                          bfloat16.from_bits($brain as uint16), true, "neura", nil];
    let result: int64 = 0;
    for (let value in values) {
        result = mix(result, s${k}_read_optional(value));
    }
    console.println("s$k any {}", result);
    return result;
};
""", k=k, number=number, half=half, brain=brain))
    p.calls.append(k)


def section_expressions(p, k):
    """The 0.3.0 expression forms (docs/design/Expressions030.md): string chains and `..=` over runtime text,
    escapes and a byte literal, a stepped inclusive range, `!`, `!is`, a narrowing `if`, `!=` on
    `typeof` results, `return if` and `return unless`; on the fault path, a chain whose middle operand indexes past
    its array, so the operands after it never run."""
    p.feature("expressions", "text")
    bit = p.fault("chain-operand")
    low = p.between(0, 5)
    p.declarations.append(fill("""let S${k}Base = class (
    export let level: int32 = $low;
);

let S${k}Leaf = class : S${k}Base (
    export let extra: int32 = $step;
);

const s${k}_grade = func(value: int32) -> string {
    return unless (value > $mid) "low";
    return if (value > $top) "top" else "mid";
};

const s${k}_level = func(item: S${k}Base) -> int32 {
    if (item is leaf: S${k}Leaf && leaf.extra > 0) {
        return leaf.level + leaf.extra;
    }
    return if (item !is S${k}Leaf) item.level else -1;
};

const s${k}_run = func(size: int32, faults: int32) -> int64 {
    let names: string[] = ["a\\u{e9}", "b", "c\\x41", "d\\'"];
    let text = "s$k:";
    let check: int64 = 0;
    for (let i in $low ..= $high : $step) {
        text += names[i % 4] + "-" + s${k}_grade(i + size);
        check = mix(check, i as int64);
    }
    let marker: byte = b'$letter';
    let items: List<S${k}Base> = new();
    items.append(new S${k}Base());
    items.append(new S${k}Leaf());
    for (let item in items) {
        check = mix(check, s${k}_level(item) as int64);
        text = text + "|" + typeof(item).name;
    }
    if (!(text.byte_length == 0) && typeof(items[0]) != typeof(items[1]) && items[0] !== items[1]) {
        check = mix(check, marker as int64);
    }
    if ($fault) {
        text = text + names[size + 4] + s${k}_grade(size);
    }
    console.println("s$k {} {}", text, check);
    return mix(check, text.byte_length as int64);
};
""", k=k, low=low, high=low + p.between(0, 9), step=p.between(1, 3), mid=p.between(2, 8), top=p.between(9, 14),
                               letter=p.pick("ABCDEFGHXYZ"), fault=fault_test(bit)))
    p.calls.append(k)


def section_counters(p, k):
    """Loops whose signed counter starts below zero: at -1, at -n, or next to the smallest value of its type, counting
    up or down to an exclusive or inclusive end, with the operations that are simpler for a value that is never
    negative (division, remainder and shift by powers of two, masks, conversions). A second loop converts one of its
    two counters to an unsigned type, which fails for a negative start: on the fault path, after calls that do not."""
    p.feature("counters")
    name, low, high, _ = p.pick([entry for entry in INTS if entry[1] < 0])
    turns = p.between(20, 50)
    kinds = [
        ("<", "+", [("-1", "n"), ("0 - n", "n"), ("low", "low + n"), ("0", "n")]),
        ("<=", "+", [("-1", "n"), ("0 - n", "-1"), ("low", "low + n"), ("0", "n")]),
        ("!=", "+", [("-1", "n"), ("0 - n", "n"), ("low", "low + n"), ("0", "n")]),
        (">", "-", [("n", "0 - n"), ("-1", "0 - n"), ("low + n", "low"), ("n", "0")]),
        (">=", "-", [("n", "0 - n"), ("-1", "0 - n"), ("low + n", "low + 1"), ("n", "1")]),
    ]
    parts = ["i / $d", "i % $d", "i >> $s", "i & $m", "i", "(i / $d) - (i >> $s)", "(i % $d) * 3",
             "(i & $m) + (i / $d)"]
    functions, calls = [], []
    for index in range(3):
        test, step, ends = kinds[0] if index == 0 else p.pick(kinds)
        terms = "\n        ".join(
            f"total = (total + (({fill(part, d=1 << p.between(1, 5), s=p.between(1, 4), m=(1 << p.between(1, 6)) - 1)})"
            " as int64)) & Mask;" for part in p.random.sample(parts, p.between(1, 3)))
        functions.append(fill("""const s${k}_count$index = func(start: $T, stop: $T) -> int64 {
    let total: int64 = 0;
    for (let i: $T = start; i $test stop; i = i $step 1) {
        $terms
    }
    return total;
};
""", k=k, index=index, T=name, test=test, step=step, terms=terms))
        for start, stop in ends:
            calls.append(f"value = mix(value, s{k}_count{index}({start}, {stop}));")
    bit = p.fault("negative-conversion")
    counters = ["let i: $T = start;", "let j: $T = other;"]
    tests = ["i < stop", "j < 100"]
    if p.chance(50):
        counters.reverse()
        tests.reverse()
    functions.append(fill("\n".join([
        "const s${k}_convert = func(start: $T, other: $T, stop: $T) -> int64 {",
        "    let total: int64 = 0;", "    " + counters[0], "    " + counters[1],
        "    while (" + " && ".join(tests) + ") {",
        "        total = (total + ((i as $U) as int64)) & Mask;", "        i = i + 1;", "        j = j + 1;", "    }",
        "    return total;", "};", ""]), k=k, T=name, U=p.pick([entry[0] for entry in INTS if entry[1] == 0])))
    p.declarations.append("\n".join(functions) + fill("""
const s${k}_run = func(size: int32, faults: int32) -> int64 {
    let n: $T = $turns;
    let low: $T = $low;
    let value: int64 = size as int64;
    $calls
    for (let turn: int32 = 0; turn < 4; turn++) {
        value = mix(value, s${k}_convert(0, 0, n) + s${k}_convert(1, 2, n));
    }
    console.println("s$k counters {}", value);
    value = mix(value, s${k}_convert(if ($fault) -$below else 3, 1, n));
    return value;
};
""", k=k, T=name, turns=turns, low=low, calls="\n    ".join(calls), fault=fault_test(bit), below=p.between(1, 9)))
    p.calls.append(k)
    return bit


class Operands:
    """Expressions and statements whose operands change the variables that other operands of the same expression read:
    `++` and `--` on locals, a record's component and an array's element, beside calls that loop, branches and
    absent values, straight after a branch, in loops and in branches. Every value stays small, so nothing traps."""

    PLACES = ["a", "b", "c", "q.x", "q.y", "items[1]"]

    def __init__(self, p, k, name):
        self.p, self.k, self.name = p, k, name
        self.next_id = 1
        # The place that most operands of the current statement read or change.
        self.focus = self.PLACES[0]

    def place(self):
        return self.focus if self.p.chance(70) else self.p.pick(self.PLACES)

    def change(self):
        place = self.place()
        return self.p.pick([f"{place}++", f"{place}--", f"++{place}", f"--{place}"])

    def expression(self, depth):
        p = self.p
        if depth <= 0 or p.chance(15):
            # A literal takes its type from what surrounds it, which is not always this one.
            others = ["n", "start"] + ([str(p.between(0, 9))] if self.name == "int32" else [])
            return self.place() if p.chance(80) else p.pick(others)
        k, deeper = self.k, depth - 1
        if p.chance(20):
            # A variable read beside a call that is given its change.
            read, change = self.focus, f"s{k}_turn({self.change()})"
            return p.pick([f"s{k}_pair({read}, {change})", f"(({read} {p.pick(['+', '-', '*'])} {change}) & 63)"])
        kind = p.between(0, 9)
        if kind <= 2:
            return self.change()
        if kind <= 4:
            return f"s{k}_turn({self.expression(deeper)})"
        if kind == 5:
            return f"s{k}_pair({self.expression(deeper)}, {self.expression(deeper)})"
        if kind == 6:
            return (f"(if ({self.expression(deeper)} {p.pick(['<', '==', '>='])} {self.expression(deeper)}) "
                    f"{self.expression(deeper)} else {self.expression(deeper)})")
        if kind == 7:
            return f"(s{k}_maybe({self.expression(deeper)}) ?? {self.expression(deeper)})"
        return (f"(({self.expression(deeper)} {p.pick(['+', '-', '*', '^', '|'])} {self.expression(deeper)})"
                f" & 63)")

    def result(self, value):
        wide = value if self.name == "int64" else f"({value}) as int64"
        return f"r = (r * 31 + {wide}) & 1073741823;"

    def statement(self, nesting):
        p = self.p
        self.focus = p.pick(self.PLACES)
        # After a branch the open block has assigned no variable yet.
        branch = [f"if (n == 99) {{ {self.focus} = n; }}"] if p.chance(50) else []
        return branch + self.work(nesting)

    def work(self, nesting):
        p, k = self.p, self.k
        first, second, third = (self.expression(2) for _ in range(3))
        # `&` keeps a stored value small, whatever the expression counted.
        place = p.pick(self.PLACES)
        kind = p.between(0, 11 if nesting else 9)
        if kind == 0:
            return [f"{place} = {first} & 63;"]
        if kind == 1:
            return [f"{place} += {first};", f"{place} = {place} & 63;"]
        if kind == 2:
            return [f"items[({first}) & 3] {p.pick(['=', '+='])} {second};"]
        if kind == 3:
            one, two = self.fresh(), self.fresh()
            return [f"let ({one}, {two}) = ({first}, {second});", self.result(f"s{k}_pair({one}, {two})")]
        if kind == 4:
            return [f"r += ($\"{{{first}}} {{{second}}} {{{third}}}\".byte_length) as int64;"]
        if kind == 5:
            made = self.fresh()
            return [f"let {made}: {self.name}[] = [{first}, {second}, {third}];",
                    self.result(f"s{k}_pair({made}[0], s{k}_pair({made}[1], {made}[2]))")]
        if kind == 6:
            made = self.fresh()
            return [f"let {made} = S{k}Pair({first}, {second});", self.result(f"s{k}_pair({made}.x, {made}.y)")]
        if kind <= 9:
            return [self.result(self.expression(3))]
        inner = [line for _ in range(p.between(1, 3)) for line in self.statement(nesting - 1)]
        if kind == 10:
            head = f"if ({first} {p.pick(['<', '==', '>='])} {second}) {{"
        else:
            index = self.fresh()
            head = f"for (let {index} = 0; {index} < {p.between(2, 4)}; {index}++) {{"
        return [head] + ["    " + line for line in inner] + ["}"]

    def fresh(self):
        self.next_id += 1
        return f"v{self.next_id}"

    def function(self, index):
        body = []
        for _ in range(self.p.between(3, 7)):
            body += self.statement(2)
        lines = "\n    ".join(body)
        return f"""
.Pure const s{self.k}_operands{index} = func(n: {self.name}, start: {self.name}) -> int64 {{
    let a: {self.name} = start;
    let b: {self.name} = n;
    let c: {self.name} = 1;
    let q = S{self.k}Pair(start, 2);
    let items: {self.name}[] = [n, start, 3, 4];
    let r: int64 = 0;
    if (n == 99) {{
        a = 1;
        q = S{self.k}Pair(1, 1);
    }}
    {lines}
    return s{self.k}_sum(r, a, b, c + q.x + q.y + items[0] + items[1] + items[2] + items[3]);
}};
"""


def section_operands(p, k, size):
    """Functions of Operands, each computed by the compiler (`comptime`, which runs the reference evaluator over typed
    NeuraIR) and by the image. The two must agree: every mode runs the one image, so a wrong conversion looks alike in
    all of them, and only a value that the converter did not make shows it."""
    p.feature("operands")
    name = p.pick(["int16", "int32", "int32", "int64"])
    wide = "" if name == "int64" else " as int64"
    make = Operands(p, k, name)
    count = 4
    p.declarations.append(f"""const S{k}Pair = record (let x: {name}, let y: {name});

// Loops, so that a call of it ends the block it is made in.
.Pure const s{k}_turn = func(value: {name}) -> {name} {{
    let sum = value;
    for (let i = 0; i < 2; i++) {{
        sum = (sum ^ 5) & 63;
    }}
    return sum;
}};

.Pure const s{k}_pair = func(left: {name}, right: {name}) -> {name} => ((left & 63) * 3 + right) & 63;

.Pure const s{k}_maybe = func(value: {name}) -> {name}? => if ((value & 1) == 0) value else nil;

.Pure const s{k}_sum = func(r: int64, a: {name}, b: {name}, c: {name}) -> int64 =>
    ((r * 7 + a{wide}) * 7 + b{wide}) * 7 + c{wide};
""" + "".join(make.function(index) for index in range(count)))
    cases = [(index, start) for index in range(count) for start in p.random.sample(range(0, 60), 2)]
    wanted = "\n".join(f"comptime S{k}Want{number} = s{k}_operands{index}({size}, {start});"
                       for number, (index, start) in enumerate(cases))
    given = "size" if name == "int32" else f"size as {name}"
    calls = [f"s{k}_operands{index}({given}, {start})" for index, start in cases]
    checks = "\n".join(f"    check = mix(check, s{k}_same({number}, {call}, S{k}Want{number}));"
                       for number, call in enumerate(calls))
    p.declarations.append(f"""{wanted}

const s{k}_same = func(number: int32, value: int64, wanted: int64) -> int64 {{
    if (value != wanted) {{
        console.println("s{k} operands {{}}: {{}}, {{}} {COMPILE_TIME}", number, value, wanted);
    }}
    return value;
}};

const s{k}_run = func(size: int32, faults: int32) -> int64 {{
    let check: int64 = faults as int64;
{checks}
    console.println("s{k} operands {{}}", check);
    return check;
}};
""")
    p.calls.append(k)


def section_chains(p, k):
    """Chains of `Sequence` over a list: two to five lazy stages and several ends, each beside plain loops over lists
    that compute the same. A stage traps on the fault path, after it has given some elements."""
    p.feature("chains")
    bit = p.fault("chain-stage")
    p.use("sequences", "int64s")

    def stage(number, source, target, grown):
        """One stage on the chain and as statements that fill the list `target` from `source`."""
        n, m, r = p.between(0, 9), p.between(2, 7), p.between(0, 6)
        each = f"for (let v in {source}) {{ $ }}"
        kinds = [
            (f".map<int64>(new func(v: int64) -> int64 => (v * {n + 3} + {m}) % 1009)",
             each.replace("$", f"{target}.append((v * {n + 3} + {m}) % 1009);")),
            (f".filter(new func(v: int64) -> bool => v % {m} != {r % m})",
             each.replace("$", f"if (v % {m} != {r % m}) {{ {target}.append(v); }}")),
            (f".take({n})", f"for (let i = 0; i < {source}.length && i < {n}; i++) {{ {target}.append({source}[i]); }}"),
            (f".skip({r})", f"for (let i = {r}; i < {source}.length; i++) {{ {target}.append({source}[i]); }}"),
            (f".take_while(new func(v: int64) -> bool => v % {m + 6} != {r})",
             each.replace("$", f"if (v % {m + 6} == {r}) {{ break; }} {target}.append(v);")),
            (f".skip_while(new func(v: int64) -> bool => v % {m} != {r % m})",
             f"let open{number} = false; " +
             each.replace("$", f"if (v % {m} == {r % m}) {{ open{number} = true; }} "
                               f"if (open{number}) {{ {target}.append(v); }}")),
            (".enumerate().map<int64>(new func(v: (int, int64)) -> int64 => (v[0] as int64) * 3 + v[1])",
             f"for (let i = 0; i < {source}.length; i++) {{ {target}.append((i as int64) * 3 + {source}[i]); }}"),
            (".peek(new func(v: int64) { seen.append(v); })", each.replace("$", f"{target}.append(v);")),
            (".distinct()", each.replace("$", f"let found = false; for (let w in {target}) {{ if (w == v) {{ "
                                              f"found = true; }} }} if (!found) {{ {target}.append(v); }}")),
            (f".chain(sequences.from_list<int64>(values).take({r}))",
             each.replace("$", f"{target}.append(v);") +
             f" for (let i = 0; i < values.length && i < {r}; i++) {{ {target}.append(values[i]); }}"),
            (".reversed()", f"for (let i = {source}.length - 1; i >= 0; i--) {{ {target}.append({source}[i]); }}"),
            (f".chunked({m}).map<int64>(new func(v: List<int64>) -> int64 => v[0] * 5 + (v.length as int64))",
             f"for (let i = 0; i < {source}.length; i += {m}) {{ last rest = {source}.length - i; "
             f"{target}.append({source}[i] * 5 + ((if (rest < {m}) rest else {m}) as int64)); }}"),
        ]
        if not grown:
            kinds.append((".flat_map<int64>(new func(v: int64) -> List<int64> => new([v, v + 1]))",
                          each.replace("$", f"{target}.append(v); {target}.append(v + 1);")))
        chosen = p.pick(kinds)
        return chosen, "flat_map" in chosen[0]

    ends = [
        (".fold<int64>(7, func(a: int64, v: int64) -> int64 => mix(a, v))",
         "let end: int64 = 7; for (let v in $) { end = mix(end, v); }"),
        (".count() as int64", "last end = $.length as int64;"),
        (".any(func(v: int64) -> bool => v % 5 == 2)",
         "let end = false; for (let v in $) { if (v % 5 == 2) { end = true; } }"),
        (".all(func(v: int64) -> bool => v % 11 != 2)",
         "let end = true; for (let v in $) { if (v % 11 == 2) { end = false; } }"),
        (".first() ?? -1", "last end = if ($.length > 0) $[0] else -1;"),
        (".last() ?? -1", "last end = if ($.length > 0) $[$.length - 1] else -1;"),
        (".min(int64s.compare) ?? -1",
         "let end: int64 = -1; for (let i = 0; i < $.length; i++) { if (i == 0 || $[i] < end) { end = $[i]; } }"),
        (".reduce(func(a: int64, v: int64) -> int64 => (a * 3 + v) % 1000003) ?? -1",
         "let end: int64 = -1; for (let i = 0; i < $.length; i++) { "
         "end = if (i == 0) $[i] else (end * 3 + $[i]) % 1000003; }"),
        (".to_list().to_string()", "last end = $.to_string();"),
    ]
    functions = []
    for index in range(3):
        chain, plain, source, grown = "", [], "values", False
        count = p.between(2, 5)
        fails = p.between(0, count - 1) if index == 2 else -1
        for number in range(count):
            (on_chain, loops), flat = stage(number, source, f"kept{number}", grown)
            grown = grown or flat
            chain += "\n        " + on_chain
            if number == fails:
                chain += (f"\n        .map<int64>(new func(v: int64) -> int64 => "
                          f"if ({fault_test(bit)} && v % 3 == 0) v / ((size - size) as int64) else v)")
            plain += [f"let kept{number}: List<int64> = new;", loops]
            source = f"kept{number}"
        end, expected = p.pick(ends)
        functions.append(f"""const s{k}_chain{index} = func(values: List<int64>, size: int32, faults: int32) -> int64 {{
    last seen: List<int64> = new;
    last given = sequences.from_list<int64>(values){chain}{end};
    {(chr(10) + "    ").join(plain)}
    {expected.replace("$", source)}
    if (given != end) {{
        console.println("s{k} chain {index}: {{}}, {{}} {PLAIN_LOOPS}", given, end);
    }}
    let check: int64 = seen.length as int64;
    for (let v in seen) {{
        check = mix(check, v);
    }}
    last text = $"{{given}}";
    for (let i = 0; i < text.byte_length; i++) {{
        check = mix(check, text.byte_at(i) as int64);
    }}
    return check;
}};
""")
    a, b = p.between(3, 60), p.between(1, 50)
    p.declarations.append("\n".join(functions) + f"""
const s{k}_run = func(size: int32, faults: int32) -> int64 {{
    let check: int64 = 0;
    for (let turn = 0; turn < 4; turn++) {{
        last values: List<int64> = new;
        for (let i = 0; i < (size * turn) % 23; i++) {{
            values.append(((i * {a} + turn * {b}) % 97) as int64);
        }}
        check = mix(check, s{k}_chain0(values, size, faults));
        check = mix(check, s{k}_chain1(values, size, faults));
        check = mix(check, s{k}_chain2(values, size, faults));
    }}
    console.println("s{k} chains {{}}", check);
    return check;
}};
""")
    p.calls.append(k)


def section_text_keys(p, k):
    """Texts of 8 to 64 bytes as keys of a map and a set, with a common start and one place that differs: `==` on
    texts that are equal and not the same, beside a comparison byte by byte and a search in a list. On the fault path
    a missing key is required."""
    p.feature("text-keys")
    bit = p.fault("missing-key")
    p.use("maps", "sets", "strings", "ordering")
    lengths = sorted(p.random.sample([8, 9, 12, 15, 16, 17, 23, 24, 31, 32, 33, 40, 47, 48, 49, 63, 64], 4))
    # Characters of one to four bytes; a key is cut only where its filler is of one byte.
    start = p.pick(["", "k", "key-", "é", "日本", "😀", "ñandú-", "0123456789abcdef"])
    p.declarations.append(f"""const s{k}_key = func(length: int32, place: int32, mark: int32) -> string {{
    let made = "{start}";
    while (made.byte_length < length) {{
        made += if (made.byte_length == place) (mark % 10).to_string() else "x";
    }}
    return made;
}};

const s{k}_same = func(a: string, b: string) -> bool {{
    if (a.byte_length != b.byte_length) {{
        return false;
    }}
    for (let i = 0; i < a.byte_length; i++) {{
        if (a.byte_at(i) != b.byte_at(i)) {{
            return false;
        }}
    }}
    return true;
}};

const s{k}_run = func(size: int32, faults: int32) -> int64 {{
    last lengths: int32[] = [{", ".join(map(str, lengths))}];
    last places: int32[] = [{", ".join(str(p.between(0, 63)) for _ in range(5))}, {lengths[0] - 1}, {lengths[-1] - 1}];
    last counts = maps.create<string, int32>();
    last seen = sets.create<string>();
    last keys: List<string> = new;
    let check: int64 = 0;
    for (let i = 0; i < size * {p.between(3, 6)}; i++) {{
        last key = s{k}_key(lengths[i % 4], places[i % 7], i % {p.between(2, 9)});
        let known = 0 - 1;
        for (let at = 0; at < keys.length; at++) {{
            last equal = keys[at] == key;
            if (equal != s{k}_same(keys[at], key) || equal != (strings.compare(keys[at], key) == ordering.Ordering.Equal)) {{
                console.println("s{k} keys {{}} and {{}}: {{}}, not {PLAIN_LOOPS}", keys[at], key, equal);
            }}
            if (equal) {{
                known = at;
            }}
        }}
        if (counts.contains_key(key) != (known >= 0) || seen.add(key) != (known < 0)) {{
            console.println("s{k} key {{}}: not {PLAIN_LOOPS}", key);
        }}
        counts.set(key, (counts.get(key) ?? 0) + 1);
        if (known < 0) {{
            keys.append(key);
        }}
        if (i % {p.between(3, 7)} == 2) {{
            check = mix(check, if (counts.delete(keys[i % keys.length])) 1 else 0);
            seen.remove(keys[i % keys.length]);
            keys.remove_at(i % keys.length);
        }}
    }}
    for (let key in keys) {{
        check = mix(check, (counts.get(key) ?? 0) as int64);
    }}
    if (keys.length != counts.size() || keys.length != seen.size()) {{
        console.println("s{k} keys {{}}, {{}}, {{}}: not {PLAIN_LOOPS}", keys.length, counts.size(), seen.size());
    }}
    console.println("s{k} keys {{}} {{}}", keys.length, check);
    if ({fault_test(bit)}) {{
        check = mix(check, counts.require(s{k}_key({lengths[0]}, 0, 3) + "?") as int64);
    }}
    return check;
}};
""")
    p.calls.append(k)


def section_narrow_lists(p, k):
    """Appends to lists of narrow types in loops: one a turn, several a turn, two lists in turn, and appends that a
    branch leaves out, read back against the formula. On the fault path a value does not fit the element's type, so
    the conversion traps between two appends."""
    p.feature("narrow-lists")
    bit = p.fault("narrow-append")
    kinds = [("int8", -128, 127), ("uint8", 0, 255), ("int16", -32768, 32767), ("uint16", 0, 65535),
             ("int32", -2147483648, 2147483647), ("uint32", 0, 4294967295)]
    functions, calls = [], []
    for index, (name, low, high) in enumerate(p.random.sample(kinds, 3)):
        # Values from one end of the type's range to the other.
        span, factor = high - low + 1, p.between(1, 1 << 20) | 1
        value = f"(((($i as int64) * {factor} + {p.between(0, 1 << 20)}) % {span}) + ({low}))"
        many, skip = p.between(1, 5), p.between(2, 5)
        shape = p.pick(["run", "branch", "turns"])
        at = lambda turn: value.replace("$i", f"(i * {many} + {turn})")
        if shape == "run":
            body = [f"items.append({at(turn)} as {name});" for turn in range(many)]
        elif shape == "branch":
            many = 1
            body = [f"if (i % {skip} != 0) {{ items.append({at(0)} as {name}); }} else {{ skipped++; }}"]
        else:
            body = [f"items.append({at(turn)} as {name});\n        other.append((i + {turn}) % 3 == 0);"
                    for turn in range(many)]
        body.insert(p.between(0, len(body)), f"if (wide && i == n / 2) {{ items.append(({high} + (i as int64) + 1) as {name}); }}")
        lines = "\n        ".join(body)
        read = "read + 1 + read / " + str(skip - 1) if shape == "branch" and skip > 1 else "read"
        functions.append(f"""const s{k}_append{index} = func(n: int32, wide: bool) -> int64 {{
    last items: List<{name}> = new;
    last other: List<bool> = new;
    let skipped = 0;
    for (let i = 0; i < n; i++) {{
        {lines}
    }}
    let check: int64 = (other.length + skipped) as int64;
    for (let read = 0; read < items.length; read++) {{
        last at = {read};
        if ((items[read] as int64) != {value.replace("$i", "at")}) {{
            console.println("s{k} append {index} at {{}}: {{}}, not {PLAIN_LOOPS}", read, items[read]);
        }}
        check = mix(check, (items[read] as int64) - ({low}));
    }}
    return check;
}};
""")
        calls.append(f"check = mix(check, s{k}_append{index}(n, false));")
    p.declarations.append("\n".join(functions) + f"""
const s{k}_run = func(size: int32, faults: int32) -> int64 {{
    let check: int64 = 0;
    for (let n = 0; n <= size * {p.between(2, 5)}; n += {p.between(3, 7)}) {{
        {(chr(10) + "        ").join(calls)}
    }}
    console.println("s{k} narrow lists {{}}", check);
    return mix(check, s{k}_append{p.between(0, 2)}(size, {fault_test(bit)}));
}};
""")
    p.calls.append(k)


# What a program prints after a value that its image computed otherwise than the compiler did, or that a library call
# gave and loops over the same elements did not.
COMPILE_TIME = "at compile time"
PLAIN_LOOPS = "as plain loops give"


def is_float_seed(seed):
    return isinstance(seed, str) and seed.endswith("f")


def is_operand_seed(seed):
    return isinstance(seed, str) and seed.endswith("o")


def is_library_seed(seed):
    return isinstance(seed, str) and seed.endswith("l")


def is_small_seed(seed):
    return is_float_seed(seed) or is_operand_seed(seed) or is_library_seed(seed)


def build_program(seed, *, any_values=True):
    """The program for a seed: its source text and the argument list to run it with. A seed `Nf` is the small
    program of floats' texts that goes with seed N (section_float_texts), `No` the one of operands that change
    variables (section_operands), and `Nl` the one of the library's sequences, texts as keys and lists of narrow
    types (section_chains, section_text_keys, section_narrow_lists)."""
    if is_float_seed(seed):
        # A program of its own: with tuples or enums, for example, a program may get the concurrent collector's
        # variant of native code, which calls a helper for every text.
        p = Program(f"float texts {seed}")
        p.use("console", "program", "int32s", "result")
        section_float_texts(p, 1)
        return program_source(p, seed, p.between(3, 14), 0)
    if is_operand_seed(seed):
        p = Program(f"operands {seed}")
        p.use("console", "program", "int32s", "result")
        size = p.between(3, 14)
        section_operands(p, 1, size)
        return program_source(p, seed, size, 0)
    if is_library_seed(seed):
        p = Program(f"library {seed}")
        p.use("console", "program", "int32s", "result")
        for k, make in enumerate(p.random.sample([section_chains, section_text_keys, section_narrow_lists], 3), 1):
            make(p, k)
        faults = 0
        if p.chance(40):
            faults = 1 << p.between(0, len(p.fault_bits) - 1)
            p.feature("fault-path")
        return program_source(p, seed, p.between(3, 14), faults)
    p = Program(seed)
    p.use("console", "program", "int32s", "result")
    chosen = [make for make, percent in SECTIONS if p.chance(percent)]
    while len(chosen) < 5:
        extra = p.pick(SECTIONS)[0]
        if extra not in chosen:
            chosen.append(extra)
    # Source order is declaration order, so the sections go in a fixed order.
    chosen.sort(key=lambda make: [m for m, _ in SECTIONS].index(make))
    if p.chance(35):
        # A second integer section, at another width.
        chosen.append(section_integers)
    for make in chosen:
        k = p.next_id
        p.next_id += 1
        make(p, k)
    size = p.between(3, 14)
    faults = 0
    if p.fault_bits and p.chance(45):
        faults = 1 << p.between(0, len(p.fault_bits) - 1)
        if p.chance(15) and len(p.fault_bits) > 1:
            faults |= 1 << p.between(0, len(p.fault_bits) - 1)
        p.feature("fault-path")
    # NaN bits come last, from a source of their own, so that the sections above are those of earlier versions.
    p.random = random.Random(f"nan-bits {seed}")
    if p.chance(60):
        k = p.next_id
        p.next_id += 1
        section_nan_bits(p, k)
    # Tuples come after the NaN bits, from a source of their own, so that the sections above are those of earlier
    # versions.
    p.random = random.Random(f"tuples {seed}")
    if p.chance(75):
        k = p.next_id
        p.next_id += 1
        section_tuples(p, k)
        # Its declaration stays last, so the sections above keep their text; its call goes first, so that a
        # fault trap in an earlier section cannot end the run before the tuples have run.
        p.calls.remove(k)
        p.calls.insert(0, k)
    # Payload enums come last, from a source of their own, and their call runs first, for the same reasons.
    p.random = random.Random(f"enums {seed}")
    if p.chance(75):
        k = p.next_id
        p.next_id += 1
        section_enums(p, k)
        p.calls.remove(k)
        p.calls.insert(0, k)
    # Its own random stream leaves the earlier corpus unchanged when omitted.
    p.random = random.Random(f"any values {seed}")
    if any_values and p.chance(50):
        k = p.next_id
        p.next_id += 1
        section_any(p, k)
        p.calls.remove(k)
        p.calls.insert(0, k)
    # The 0.3.0 expression forms, from their own random stream; an older oracle, which lacks them as it lacks
    # `any`, omits them with --without-any-values.
    p.random = random.Random(f"expressions {seed}")
    if any_values and p.chance(50):
        k = p.next_id
        p.next_id += 1
        section_expressions(p, k)
        p.calls.remove(k)
        p.calls.insert(0, k)
    # Counters that start below zero, from their own random stream. Their call comes last and may take a fault of its
    # own; where an earlier section has the fault, it comes first, so that it runs at all.
    p.random = random.Random(f"counters {seed}")
    if p.chance(75):
        k = p.next_id
        p.next_id += 1
        bit = section_counters(p, k)
        if faults:
            p.calls.remove(k)
            p.calls.insert(0, k)
        elif p.chance(50):
            faults = 1 << bit
            p.feature("fault-path")
    return program_source(p, seed, size, faults)


def program_source(p, seed, size, faults):
    """The source text of a program whose sections are made, its arguments, and the program."""
    imports = "\n".join(f"import {IMPORTS[alias]} as {alias};" for alias in p.imports)
    calls = "\n".join(
        f"        check = mix(check, s{k}_run(size, faults));" for k in p.calls)
    header = f"""// Generated by scripts/program-fuzz.py from seed {seed}; the program is a pure function of the seed.
// args: {size} {faults}
// tasks: {'yes' if p.tasks else 'no'}
// features: {' '.join(p.features)}
// faults: {' '.join(p.fault_bits)}
"""
    source = header + imports + """

const Mask: int64 = 1073741823;

const mix = func(check: int64, value: int64) -> int64 => (check * 31 + value) & Mask;

const on = func(faults: int32, bit: int32) -> bool => ((faults >> bit) & 1) == 1;

""" + "\n".join(p.declarations) + f"""
export let Fuzz = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {{
        last size = result.value_or<int32>(int32s.parse(args[0]), 3);
        last faults = result.value_or<int32>(int32s.parse(args[1]), 0);
        let check: int64 = size as int64;
        console.println("size {{}}", size);
{calls}
        console.println("checksum {{}}", check);
        return program.ExitCode.Ok;
    }};
);
"""
    return source, [str(size), str(faults)], p


def generate(args):
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    for seed in parse_seeds(args.seed):
        source, _, _ = build_program(seed, any_values=not args.without_any_values)
        (out / f"program-{seed}.nra").write_text(source, encoding="utf-8", newline="\n")
    return 0


def parse_seeds(text):
    seeds = []
    for part in str(text).split(","):
        # `7f`, `7l` and `1..9o` name the small programs that go with the seeds (build_program).
        kind = part[-1:] if part[-1:] in ("f", "o", "l") else ""
        low, _, high = part.removesuffix(kind).partition("..")
        numbers = range(int(low), int(high or low) + 1)
        seeds.extend(f"{number}{kind}" if kind else number for number in numbers)
    return seeds


def coverage(args):
    """The share of programs that use each feature, with optional runtime coverage for task seeds."""
    seeds = parse_seeds(args.seeds)
    counts = {name: 0 for name in FEATURES}
    task_seeds = []
    for seed in seeds:
        _, _, program = build_program(seed, any_values=not args.without_any_values)
        for name in program.features:
            counts[name] += 1
        if program.tasks:
            task_seeds.append(seed)
    for name in FEATURES:
        print(f"{name:20} {counts[name]:5} of {len(seeds)}  {100.0 * counts[name] / len(seeds):5.1f}%")
    if args.neura:
        return task_native_coverage(args, task_seeds)
    return 0


# --- the differential runner ----------------------------------------------------------------------------------------

# Environment variables the tier machinery reads: cleared for every run so that the modes below are the only ones.
TIER_VARIABLES = ["NEURA_TIER", "NEURA_TIER_EAGER", "NEURA_TIER_CHECK", "NEURA_TIER_PROGRAMS", "NEURA_TIER_CHECK_HEAP",
                  "NEURA_TIER_DUMP", "NEURA_JIT", "NEURA_RUN_OPTIONS", "NEURA_TIER3", "NEURA_TIER3_VERIFY",
                  "NEURA_TIER3_AFTER", "NEURA_TIER3_PASSES"]

# The reference has the serial collector, the modes the automatic choice: an error of that choice, whose tracked
# writes and helper every tier can have, then differs from the reference at each tier.
REFERENCE_OPTIONS = ["--tier=0", "--gc=serial"]

# A mode option, not passed to neura: the mode and its reference run without --profile.
NO_PROFILE = "no-profile"

# (name, run options, environment)
MODES = [
    ("jit-off", ["--jit=off"], {"NEURA_TIER3": "off"}),
    ("jit-on", ["--jit=on"], {"NEURA_TIER3": "off"}),
    ("eager-jit-off", ["--jit=off"], {"NEURA_TIER3": "off", "NEURA_TIER_EAGER": "1"}),
    ("eager-jit-on", ["--jit=on"], {"NEURA_TIER3": "off", "NEURA_TIER_EAGER": "1"}),
    ("programs-jit-off", ["--jit=off"], {"NEURA_TIER3": "off", "NEURA_TIER_PROGRAMS": "1"}),
    ("programs-jit-on", ["--jit=on"], {"NEURA_TIER3": "off", "NEURA_TIER_PROGRAMS": "1"}),
    ("eager-programs-jit-off", ["--jit=off"], {"NEURA_TIER3": "off", "NEURA_TIER_EAGER": "1", "NEURA_TIER_PROGRAMS": "1"}),
    ("eager-programs-jit-on", ["--jit=on"], {"NEURA_TIER3": "off", "NEURA_TIER_EAGER": "1", "NEURA_TIER_PROGRAMS": "1"}),
    ("eager-check2-programs", ["--jit=on"],
     {"NEURA_TIER3": "off", "NEURA_TIER_EAGER": "1", "NEURA_TIER_CHECK": "2", "NEURA_TIER_PROGRAMS": "1"}),
    # The default: native tier 3 where native code is on (the modes above pin NEURA_TIER3=off, so that regions
    # and the interpreter of function programs stay covered).
    ("default-jit-on", ["--jit=on"], {}),
    ("default-eager-jit-on", ["--jit=on"], {"NEURA_TIER_EAGER": "1"}),
    ("default-jit-off", ["--jit=off"], {}),
    ("default-eager-jit-off", ["--jit=off"], {"NEURA_TIER_EAGER": "1"}),
    ("tier3-interp", ["--jit=on"], {"NEURA_TIER3": "interp", "NEURA_TIER_EAGER": "1", "NEURA_TIER3_VERIFY": "1"}),
    ("tier3-interp-check2", ["--jit=on"],
     {"NEURA_TIER3": "interp", "NEURA_TIER_EAGER": "1", "NEURA_TIER3_VERIFY": "1", "NEURA_TIER_CHECK": "2"}),
    ("tier3-native", ["--jit=on"], {"NEURA_TIER3": "native", "NEURA_TIER_EAGER": "1", "NEURA_TIER3_VERIFY": "1"}),
    ("tier3-native-check2", ["--jit=on"],
     {"NEURA_TIER3": "native", "NEURA_TIER_EAGER": "1", "NEURA_TIER3_VERIFY": "1", "NEURA_TIER_CHECK": "2"}),
    # A program turns native at its 7th checkpoint arrival, so a loop is handed to native code in its middle.
    ("tier3-interp-after", ["--jit=on"], {"NEURA_TIER3": "interp", "NEURA_TIER3_AFTER": "7", "NEURA_TIER3_VERIFY": "1"}),
    ("tier3-interp-passes-off", ["--jit=on"],
     {"NEURA_TIER3": "interp", "NEURA_TIER_EAGER": "1", "NEURA_TIER3_VERIFY": "1", "NEURA_TIER3_PASSES": "0"}),
    ("tier3-native-after", ["--jit=on"], {"NEURA_TIER3": "native", "NEURA_TIER3_AFTER": "7", "NEURA_TIER3_VERIFY": "1"}),
    ("tier3-native-passes-off", ["--jit=on"],
     {"NEURA_TIER3": "native", "NEURA_TIER_EAGER": "1", "NEURA_TIER3_VERIFY": "1", "NEURA_TIER3_PASSES": "0"}),
    # Without --profile, whose variant of native programs inlines nothing: compared with tier 0 without it.
    ("tier3-interp-inline", [NO_PROFILE, "--jit=on"],
     {"NEURA_TIER3": "interp", "NEURA_TIER3_AFTER": "7", "NEURA_TIER3_VERIFY": "1"}),
    ("tier3-native-inline", [NO_PROFILE, "--jit=on"],
     {"NEURA_TIER3": "native", "NEURA_TIER3_AFTER": "7", "NEURA_TIER3_VERIFY": "1"}),
    # The shipped variant (MemorySafety031.md, gap 1): what a release build runs, with neither the verifier, which
    # forces full frames, nor --profile, which turns inlining off; compared with tier 0 without --profile.
    ("shipped", [NO_PROFILE, "--jit=on"], {}),
    ("shipped-eager", [NO_PROFILE, "--jit=on"], {"NEURA_TIER_EAGER": "1"}),
    ("shipped-after", [NO_PROFILE, "--jit=on"], {"NEURA_TIER3_AFTER": "7"}),
    # The serial collector's variant makes short texts, slices and empty lists in machine code. The automatic choice
    # takes the concurrent one's, which calls helpers for them, for many programs.
    ("shipped-eager-serial", [NO_PROFILE, "--jit=on", "--gc=serial"], {"NEURA_TIER_EAGER": "1"}),
    # The region check runs the checkable variant, whose heap writes go through the logging helpers.
    ("tier3-interp-check1", ["--jit=on"],
     {"NEURA_TIER3": "interp", "NEURA_TIER_EAGER": "1", "NEURA_TIER3_VERIFY": "1", "NEURA_TIER_CHECK": "1"}),
    ("tier3-native-check1", ["--jit=on"],
     {"NEURA_TIER3": "native", "NEURA_TIER_EAGER": "1", "NEURA_TIER3_VERIFY": "1", "NEURA_TIER_CHECK": "1"}),
]
# A mode that names no collector asks for the automatic choice.
MODES = [(name, options if any(option.startswith("--gc=") for option in options) else [*options, "--gc=auto"], environment)
         for name, options, environment in MODES]

QUICK_SEEDS = [1, 2, 5]


class Outcome:
    """What one run did: exit status (None for a timeout), standard output, and standard error."""

    def __init__(self, status, stdout, stderr):
        self.status = status
        self.stdout = stdout
        self.stderr = stderr

    def key(self):
        return (self.status, self.stdout, self.stderr)

    def text(self):
        status = "timed out" if self.status is None else str(self.status)
        return (f"exit status: {status}\n--- stdout ---\n{self.stdout.decode(errors='replace')}"
                f"--- stderr ---\n{self.stderr.decode(errors='replace')}")


class Runner:
    """Runs one image with options and an environment; counts its runs."""

    def __init__(self, neura, timeout):
        self.neura = neura
        self.timeout = timeout
        self.runs = 0

    def run(self, image, arguments, options, environment):
        env = {key: value for key, value in os.environ.items() if key not in TIER_VARIABLES}
        # No graph device: a run on one skips tier 2, and a machine with a GPU would then compare different
        # things from one without. A mode may override this.
        env["NEURA_GPU"] = "off"
        env.update(environment)
        self.runs += 1
        profile = [] if NO_PROFILE in options else ["--profile"]
        options = [option for option in options if option != NO_PROFILE]
        command = [self.neura, "run", "--stats", *profile, *options, str(image), "--", *arguments]
        try:
            result = subprocess.run(command, capture_output=True, env=env, stdin=subprocess.DEVNULL,
                                    timeout=self.timeout)
        except subprocess.TimeoutExpired as expired:
            return Outcome(None, expired.stdout or b"", expired.stderr or b"")
        return Outcome(result.returncode, result.stdout, result.stderr)


STATS = re.compile(rb"stats: steps (\d+), peak heap cells (\d+)(?:, peak stack cells (\d+))?")
HEAP_ENTRY = re.compile(rb"heap limit exceeded: allocation of (\d+) cells before entry")
NATIVE_ENTRIES = re.compile(rb"^tier: native programs \d+ [^\n]+; entered (\d+),", re.MULTILINE)


def task_native_coverage(args, seeds):
    """Record machine-code entries in the fuzz modes that explicitly request native Tier 3."""
    modes = [(name, options, environment) for name, options, environment in MODES
             if environment.get("NEURA_TIER3") == "native"]
    runner = Runner(str(Path(args.neura).resolve()), args.timeout)
    print(f"\nTier 3 machine-code entries in {len(seeds)} task seeds (faults disabled):")
    totals = {name: 0 for name, _, _ in modes}
    covered = dict(totals)
    failed = False
    with tempfile.TemporaryDirectory() as directory:
        for seed in seeds:
            source, arguments, _ = build_program(seed, any_values=not args.without_any_values)
            program = Path(directory) / f"program-{seed}.nra"
            image = program.with_suffix(".nvr")
            program.write_text(source, encoding="utf-8", newline="\n")
            try:
                built = subprocess.run([runner.neura, "build", str(program), "-o", str(image)],
                                       capture_output=True, stdin=subprocess.DEVNULL, timeout=args.timeout)
            except subprocess.TimeoutExpired:
                print(f"seed {seed}: the build timed out", file=sys.stderr)
                failed = True
                continue
            if built.returncode != 0 or built.stdout or built.stderr:
                print(f"seed {seed}: the build failed\n{(built.stdout + built.stderr).decode(errors='replace')}",
                      file=sys.stderr)
                failed = True
                continue
            entries = []
            for name, options, environment in modes:
                # Platforms without machine code still run and report zero.
                options = [option for option in options if option != "--jit=on"] + ["--tier-stats"]
                outcome = runner.run(image, [arguments[0], "0"], options, environment)
                if (outcome.status != 0 or not re.search(rb"^s\d+ tasks ", outcome.stdout, re.MULTILINE)
                        or not STATS.search(outcome.stderr) or b"\ntier: " not in outcome.stderr):
                    print(f"seed {seed}, {name}: task coverage run failed\n{outcome.text()}", file=sys.stderr)
                    failed = True
                    continue
                match = NATIVE_ENTRIES.search(outcome.stderr)
                if not match and re.search(rb"^tier: native programs \d+ ", outcome.stderr, re.MULTILINE):
                    print(f"seed {seed}, {name}: malformed native tier statistics\n{outcome.text()}", file=sys.stderr)
                    failed = True
                    continue
                interpreted = b"\ntier: native programs on the IR interpreter:" in outcome.stderr
                count = int(match[1]) if match and not interpreted else 0
                totals[name] += count
                covered[name] += count > 0
                entries.append(f"{name}={count}")
            print(f"seed {seed}: {', '.join(entries)}")
    for name, _, _ in modes:
        print(f"{name:29} {totals[name]:8} entries in {covered[name]} of {len(seeds)} task seeds")
    return 1 if failed else 0


def spread(low, high, count):
    """`count` integers from low to high, both ends included, evenly spaced."""
    if high - low + 1 <= count:
        return list(range(low, high + 1))
    return sorted({low + (high - low) * i // (count - 1) for i in range(count)})


def step_points(steps, coarse):
    """The step limits of a sweep. A full sweep (`coarse` 1) takes every value when the run has at most 2000 steps,
    and otherwise the first 200, the last 200, and 100 values spread over the rest; a coarse sweep divides those
    counts by `coarse`."""
    if steps <= 2000 and coarse == 1:
        return list(range(1, steps + 1))
    edge = 200 // coarse
    points = set(range(1, min(steps, edge) + 1)) | set(range(max(1, steps - edge + 1), steps + 1))
    if steps > 2 * edge:
        points |= set(spread(edge + 1, steps - edge, max(2, 100 // coarse)))
    return sorted(points)


def limit_options(kind, value):
    if kind == "steps":
        return ["--max-steps", str(value)]
    if kind == "heap":
        return ["--max-heap-cells", str(value)]
    if kind == "stack":
        return ["--max-stack-cells", str(value)]
    if kind == "frames":
        return ["--max-frames", str(value)]
    if kind == "quantum":
        return ["--task-quantum", str(value)]
    return []


class Failure:
    def __init__(self, seed, mode, kind, limit, reference, actual, description):
        self.seed = seed
        self.mode = mode
        self.kind = kind
        self.limit = limit
        self.reference = reference
        self.actual = actual
        self.description = description


class SeedResult:
    def __init__(self, seed):
        self.seed = seed
        self.failures = []
        self.points = 0
        self.runs = 0
        self.steps = 0
        self.seconds = 0.0


def check_seed(seed, coarse, runner, work, modes, any_values=True):
    """Builds a seed's program, runs it at tier 0 and in every mode, and sweeps the limits. Each mode's first
    difference in each kind of run (no limit, steps, heap, stack, frames, quantum) is a failure."""
    result = SeedResult(seed)
    started = time.monotonic()
    source, arguments, program = build_program(seed, any_values=any_values)
    program_path = work / f"program-{seed}.nra"
    image = work / f"program-{seed}.nvr"
    program_path.write_text(source, encoding="utf-8", newline="\n")
    build = subprocess.run([runner.neura, "build", str(program_path), "-o", str(image)], capture_output=True,
                           stdin=subprocess.DEVNULL)
    if build.returncode != 0 or build.stderr or build.stdout:
        result.failures.append(Failure(seed, "build", "build", None, Outcome(0, b"", b""),
                                       Outcome(build.returncode, build.stdout, build.stderr),
                                       "the generated program does not compile without diagnostics"))
        result.seconds = time.monotonic() - started
        return result
    reported = set()

    def compare(kind, value, extra):
        """Runs the reference and every mode under one set of limits."""
        result.points += 1
        reference = runner.run(image, arguments, REFERENCE_OPTIONS + extra, {})
        if reference.status is None:
            if ("reference", kind) not in reported:
                reported.add(("reference", kind))
                result.failures.append(Failure(seed, "reference", kind, value, reference, reference,
                                               "the tier 0 reference run exceeded the time limit"))
            return reference
        unprofiled = None
        for name, mode_options, environment in modes:
            if (name, kind) in reported:
                continue
            expected = reference
            if NO_PROFILE in mode_options:
                if unprofiled is None:
                    unprofiled = runner.run(image, arguments, [NO_PROFILE] + REFERENCE_OPTIONS + extra, {})
                expected = unprofiled
            actual = runner.run(image, arguments, mode_options + extra, environment)
            if actual.key() != expected.key():
                reported.add((name, kind))
                what = "exceeded the time limit" if actual.status is None else "differs from tier 0"
                result.failures.append(Failure(seed, name, kind, value, expected, actual, what))
        return reference

    base = compare("base", None, [])
    if COMPILE_TIME.encode() in base.stdout:
        result.failures.append(Failure(seed, "reference", "base", None, base, base,
                                       "a value differs from the one computed at compile time"))
    if PLAIN_LOOPS.encode() in base.stdout:
        result.failures.append(Failure(seed, "reference", "base", None, base, base,
                                       "a value differs from the one that plain loops give"))
    # The optimizer changes the steps and the cells, and nothing that the program does.
    plain = work / f"program-{seed}-unoptimized.nvr"
    build = subprocess.run([runner.neura, "build", "--no-optimize", str(program_path), "-o", str(plain)],
                           capture_output=True, stdin=subprocess.DEVNULL)
    if build.returncode != 0:
        result.failures.append(Failure(seed, "build", "unoptimized", None, Outcome(0, b"", b""),
                                       Outcome(build.returncode, build.stdout, build.stderr),
                                       "the generated program does not build unoptimized"))
    else:
        unoptimized = runner.run(plain, arguments, REFERENCE_OPTIONS, {})
        if (unoptimized.status, unoptimized.stdout) != (base.status, base.stdout):
            result.failures.append(Failure(seed, "unoptimized", "base", None, base, unoptimized,
                                           "the unoptimized image differs"))
    stats = STATS.search(base.stderr)
    if not stats:
        result.failures.append(Failure(seed, "reference", "base", None, base, base, "no --stats line"))
        result.seconds = time.monotonic() - started
        return result
    steps, peak = int(stats.group(1)), int(stats.group(2))
    result.steps = steps
    if not coarse:
        result.runs = runner.runs
        result.seconds = time.monotonic() - started
        return result

    for value in step_points(steps, coarse):
        compare("steps", value, limit_options("steps", value))

    # The smallest heap limit that admits the first allocation, then up to the peak and a little past it.
    low = 1
    for _ in range(40):
        probe = runner.run(image, arguments, REFERENCE_OPTIONS + ["--max-heap-cells", str(low)], {})
        entry = HEAP_ENTRY.search(probe.stderr)
        if not entry or int(entry.group(1)) <= low:
            break
        low = int(entry.group(1))
    high = peak + 2
    if high - low + 1 > 500 or coarse > 1:
        heap_points = spread(low, high, 200 // coarse)
    else:
        heap_points = list(range(low, high + 1))
    for value in heap_points:
        compare("heap", value, limit_options("heap", value))

    peak_stack = int(stats.group(3) or 0)
    if peak_stack:
        top = peak_stack + 2
        stack_points = range(1, top + 1) if top <= 500 and coarse == 1 else spread(1, top, max(2, 200 // coarse))
        for value in stack_points:
            compare("stack", value, limit_options("stack", value))

    # The deepest call depth: the smallest frame limit under which the run does not trap on the limit.
    def trapped(limit):
        probe = runner.run(image, arguments, REFERENCE_OPTIONS + ["--max-frames", str(limit)], {})
        return b"frame depth limit exceeded" in probe.stderr

    depth = 1
    while trapped(depth) and depth < (1 << 24):
        depth *= 2
    if depth > 1:
        below, above = depth // 2, depth
        while above - below > 1:
            middle = (below + above) // 2
            if trapped(middle):
                below = middle
            else:
                above = middle
        depth = above
    top = depth + 2
    for value in range(1, top + 1) if top <= 500 and coarse == 1 else spread(1, top, 200 if coarse == 1 else 10):
        compare("frames", value, limit_options("frames", value))

    if program.tasks:
        for value in range(1, 5 if coarse == 1 else 3):
            compare("quantum", value, limit_options("quantum", value))
    result.runs = runner.runs
    result.seconds = time.monotonic() - started
    return result


def write_failure(report, failure, neura, script, any_values=True):
    """Writes a difference: the program, both outputs, and a shell script that reproduces it."""
    name = f"seed-{failure.seed}-{failure.mode}-{failure.kind}" + (
        f"-{failure.limit}" if failure.limit is not None else "")
    directory = report / name
    directory.mkdir(parents=True, exist_ok=True)
    source, arguments, _ = build_program(failure.seed, any_values=any_values)
    (directory / f"program-{failure.seed}.nra").write_text(source, encoding="utf-8", newline="\n")
    (directory / "reference.txt").write_text(failure.reference.text(), encoding="utf-8", newline="\n")
    (directory / "actual.txt").write_text(failure.actual.text(), encoding="utf-8", newline="\n")
    extra = " ".join(limit_options(failure.kind, failure.limit))
    options, environment = {mode[0]: (mode[1], mode[2]) for mode in MODES}.get(failure.mode, ([], {}))
    given = " ".join(shlex.quote(argument) for argument in arguments)
    exports = " ".join(f"{key}={value}" for key, value in environment.items())
    lines = [
        "#!/bin/sh",
        f"# {failure.description}: seed {failure.seed}, mode {failure.mode}, {failure.kind} limit {failure.limit}",
        "# Prints the differences between the tier 0 run and the mode's run, and exits 1 when there are any.",
        "set -u",
        f"NEURA={shlex.quote(str(neura))}",
        "WORK=$(mktemp -d)",
        f"python3 {shlex.quote(str(script))} generate --seed {failure.seed} --out \"$WORK\""
        + ("" if any_values else " --without-any-values"),
        f"\"$NEURA\" build \"$WORK/program-{failure.seed}.nra\" -o \"$WORK/program.nvr\" || exit 2",
    ]
    if failure.mode == "unoptimized":
        lines += [
            f"\"$NEURA\" build --no-optimize \"$WORK/program-{failure.seed}.nra\" -o \"$WORK/plain.nvr\" || exit 2",
            "cd \"$WORK\"",
            "for image in program plain; do",
            f"    \"$NEURA\" run {' '.join(REFERENCE_OPTIONS)} $image.nvr -- {given} > $image.out 2> $image.err",
            "    echo $? > $image.status",
            "done",
            "diff program.status plain.status && diff program.out plain.out",
        ]
    elif failure.mode == "reference":
        lines.append(f"! \"$NEURA\" run {' '.join(REFERENCE_OPTIONS)} \"$WORK/program.nvr\" -- {given}"
                     f" | grep '{COMPILE_TIME}'")
    elif failure.mode != "build":
        profile = "" if NO_PROFILE in options else "--profile"
        options = [option for option in options if option != NO_PROFILE]
        reference = f"\"$NEURA\" run --stats {profile} {' '.join(REFERENCE_OPTIONS)} {extra} \"$WORK/program.nvr\" -- {given}"
        actual = f"env {exports} \"$NEURA\" run --stats {profile} {' '.join(options)} {extra} \"$WORK/program.nvr\" -- {given}"
        lines += [
            f"{reference} > \"$WORK/reference.out\" 2> \"$WORK/reference.err\"; echo $? > \"$WORK/reference.status\"",
            f"{actual} > \"$WORK/actual.out\" 2> \"$WORK/actual.err\"; echo $? > \"$WORK/actual.status\"",
            "cd \"$WORK\"",
            "different=0",
            "for part in status out err; do diff reference.$part actual.$part || different=1; done",
            "exit $different",
        ]
    (directory / "reproduce.sh").write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")
    os.chmod(directory / "reproduce.sh", 0o755)
    return directory


PROBE = """import Std.Program as program;

let Probe = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        return program.ExitCode.Ok;
    };
);
"""


def can_run_native_code(neura):
    """Whether this binary can run regions as native code here (`--jit=on` does not fail)."""
    with tempfile.TemporaryDirectory() as directory:
        source = Path(directory) / "probe.nra"
        source.write_text(PROBE, encoding="utf-8", newline="\n")
        image = Path(directory) / "probe.nvr"
        built = subprocess.run([neura, "build", str(source), "-o", str(image)], capture_output=True)
        if built.returncode != 0:
            sys.exit("cannot build the probe program:\n" + built.stderr.decode(errors="replace"))
        return subprocess.run([neura, "run", "--jit=on", str(image)], capture_output=True).returncode == 0


def run_command(args):
    neura = str(Path(args.neura).resolve())
    seeds = parse_seeds(args.seeds) if args.seeds else QUICK_SEEDS
    coarse = args.coarse if args.coarse else (40 if args.quick else 1)
    if args.no_sweeps:
        coarse = 0
    modes = MODES
    if args.modes:
        wanted = args.modes.split(",")
        names = [mode[0] for mode in MODES]
        unknown = [name for name in wanted if name not in names]
        if unknown:
            sys.exit("unknown modes: " + ", ".join(unknown) + "; the modes are " + ", ".join(names))
        modes = [mode for mode in MODES if mode[0] in wanted]
    if any("--jit=on" in mode[1] for mode in modes) and not can_run_native_code(neura):
        print("this binary cannot run native code here (--jit=on fails): the jit-on modes are skipped")
        modes = [mode for mode in modes if "--jit=on" not in mode[1]]
    report = Path(args.report).resolve() if args.report else None
    # Each seed's small programs of floats' texts, of operands and of the library, without the sweeps in a quick run.
    whole = [seed for seed in seeds if not is_small_seed(seed)]
    seeds = seeds + [f"{seed}{kind}" for kind in "fol" for seed in whole]
    failures = []
    started = time.monotonic()
    with tempfile.TemporaryDirectory() as directory:
        work = Path(directory)

        def one(seed):
            points = 0 if args.quick and is_small_seed(seed) else coarse
            return check_seed(seed, points, Runner(neura, args.timeout), work, modes,
                              any_values=not args.without_any_values)

        with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
            futures = [pool.submit(one, seed) for seed in seeds]
            for result in (future.result() for future in futures):
                verdict = "ok" if not result.failures else f"{len(result.failures)} DIFFERENCES"
                print(f"seed {result.seed}: {verdict} ({result.steps} steps, {result.points} limit points, "
                      f"{result.runs} runs, {result.seconds:.1f}s)", flush=True)
                for failure in result.failures:
                    where = f"{failure.mode} {failure.kind}" + (
                        f" {failure.limit}" if failure.limit is not None else "")
                    print(f"  {failure.description}: {where}", flush=True)
                    if report is not None:
                        report.mkdir(parents=True, exist_ok=True)
                        folder = write_failure(report, failure, neura, Path(__file__).resolve(),
                                               any_values=not args.without_any_values)
                        print(f"    written to {folder}", flush=True)
                failures.extend(result.failures)
    print(f"{len(seeds)} programs, {len(modes)} modes, {len(failures)} differences, "
          f"{time.monotonic() - started:.1f}s")
    return 1 if failures else 0


def compile_command(args):
    """Checks that every seed in a range compiles without a diagnostic."""
    neura = str(Path(args.neura).resolve())
    seeds = parse_seeds(args.seeds)
    bad = []
    with tempfile.TemporaryDirectory() as directory:
        def one(seed):
            path = Path(directory) / f"program-{seed}.nra"
            path.write_text(build_program(seed, any_values=not args.without_any_values)[0], encoding="utf-8", newline="\n")
            return seed, subprocess.run([neura, "check", str(path)], capture_output=True, stdin=subprocess.DEVNULL)

        with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
            for seed, checked in pool.map(one, seeds):
                if checked.returncode != 0 or checked.stdout or checked.stderr:
                    bad.append(seed)
                    print(f"seed {seed} does not compile cleanly:\n{(checked.stdout + checked.stderr).decode()}")
    good = len(seeds) - len(bad)
    print(f"{good} of {len(seeds)} seeds compile without diagnostics ({100.0 * good / len(seeds):.1f}%)")
    return 1 if bad else 0


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest="command", required=True)
    generate_parser = commands.add_parser("generate", help="write the program of a seed")
    generate_parser.add_argument("--seed", required=True, help="a seed, a list a,b, or a range a..b")
    generate_parser.add_argument("--out", required=True)
    run_parser = commands.add_parser("run", help="compare every mode against tier 0 under limit sweeps")
    run_parser.add_argument("--neura", required=True)
    run_parser.add_argument("--seeds", help="a seed, a list a,b, or a range a..b (default with --quick: 1,2,5)")
    run_parser.add_argument("--modes", help="a comma-separated subset of: " + ", ".join(mode[0] for mode in MODES))
    run_parser.add_argument("--jobs", type=int, default=2, help="seeds checked at once")
    run_parser.add_argument("--report", help="a directory for the differences")
    run_parser.add_argument("--timeout", type=float, default=120.0, help="seconds a single run may take")
    run_parser.add_argument("--coarse", type=int, help="divide the number of points of every sweep by this "
                                                       "(1 is the full sweep; --quick is 40)")
    run_parser.add_argument("--no-sweeps", action="store_true", help="only the runs without a limit")
    run_parser.add_argument("--quick", action="store_true", help="a few seeds under coarse sweeps")
    compile_parser = commands.add_parser("compile", help="check that every seed compiles without diagnostics")
    compile_parser.add_argument("--neura", required=True)
    compile_parser.add_argument("--seeds", required=True)
    compile_parser.add_argument("--jobs", type=int, default=2)
    coverage_parser = commands.add_parser("coverage", help="the share of programs that use each feature")
    coverage_parser.add_argument("--seeds", required=True)
    coverage_parser.add_argument("--neura", help="also build and count native entries in the task seeds")
    coverage_parser.add_argument("--timeout", type=float, default=120.0, help="seconds for a build or run")
    for command in (generate_parser, run_parser, compile_parser, coverage_parser):
        command.add_argument("--without-any-values", action="store_true",
                             help="omit the any section for comparison with the earlier corpus")
    args = parser.parse_args()
    if args.command == "generate":
        return generate(args)
    if args.command == "run":
        return run_command(args)
    if args.command == "compile":
        return compile_command(args)
    return coverage(args)


if __name__ == "__main__":
    sys.exit(main())
