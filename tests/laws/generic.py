#!/usr/bin/env python3
"""Parametric certificates, applications and erasure across NeuraIR imports."""

import json
from pathlib import Path
import subprocess
import sys
import tempfile


NEURA = Path(sys.argv[1]).resolve()
LIBRARY = Path(__file__).resolve().parents[2] / "examples" / "laws" / "generic.nra"

SOURCE = """\
import "generic.nir".GenericLaws as laws;
import Std.Program as program;

let Marker = interface (let marked = func() -> bool;);
.Immutable
const Key = class implements Marker (
    export const marked = func() -> bool => true;
);

const Choice = enum<T> (None, Some(T));

let Rules = module (
    .Pure
    const wrap = func<T>(value: T) -> Choice<T> => Choice<T>.Some(value);

    export let Wrap = law<T> (
        for value: T;
        claim: { wrap<T>(value) == Choice<T>.Some(value) : Choice<T> };
    );
        | proof: {==};

    .Pure
    export const relay = func<T>(x: T) -> T => laws.identity<T>(x);

    export let Same = law<T: Marker> (
        for x: T;
        claim: { relay<T>(x) == x : T };
    );
        | proof: laws.Identity<T>(x);

    export let Bound = law (
        for key: Key;
        claim: { relay<Key>(key) == key : Key };
    );
        | proof: Same<Key>(key);

    export let Tuple = law<T, U> (
        for (left: T, right: U);
        claim: { relay<(T, U)>((left, right)) == (left, right) : (T, U) };
    );
        | proof: laws.Identity<(T, U)>((left, right));

    export let Witness = law<T> (
        for value: T;
        exists other: T;
        claim: { other == value : T };
    );
        | proof: { witness relay<T>(value); {==} };

    export let KeyWitness = law (
        for key: Key;
        exists other: Key;
        claim: { other == key : Key };
    );
        | proof: Witness<Key>(key);

    export let Congruence = law<T> (
        for (left: T, right: T);
        given same: { left == right : T };
        claim: { relay<T>(left) == relay<T>(right) : T };
    );
        | proof: cong<T>(relay, same);

    export let Nested = law<T> (
        claim: for x: T => laws.Identity<T>(x);
    );
        | proof: { intro x; laws.Identity<T>(x) };

    export let Use = law (
        claim: for x: bool => { x == x : bool };
    );
        | proof: Nested<bool>();
);

let Abstract = module (
    export let op = func() -> bool;
    export let Reflexive = law<T> (
        for x: T;
        claim: { x == x : T };
    );
);

const Closed = module:Abstract (
    export const op = func() -> bool => true;
    proof let Reflexive: laws.Identity<T>(x);
);

let Main = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        if (Rules.relay<bool>(true)) { return program.ExitCode.Ok; }
        return program.ExitCode.Failure;
    };
);
"""


def run(*args, error=None):
    result = subprocess.run([NEURA, *args], capture_output=True, text=True, timeout=90)
    if error:
        assert result.returncode == 1 and error in result.stderr, (args, result.stdout, result.stderr)
    else:
        assert result.returncode == 0, (args, result.stderr)
    return result.stdout


def prove(path):
    return json.loads(run("prove", "--error-format=json", path))


with tempfile.TemporaryDirectory(prefix="neura-generic-laws-") as directory:
    root = Path(directory)
    generic = root / "generic.nir"
    run("emit-ir", LIBRARY, "-o", generic)
    assert prove(LIBRARY) == prove(generic)
    # Change only the type argument of the last Twice<bool>(flag)
    # certificate to int8, leaving the referenced proof and goal intact.
    damaged = bytearray(generic.read_bytes())
    assert damaged[:8] == b"NEIR\x01\x00\x19\x00"
    at = damaged.rindex(b"\x01\x04\0\0\0bool", 0, damaged.rindex(b"\x01\x04\0\0\0bool"))
    assert damaged[at - 37] == 33  # TypeArgument and its span
    damaged[at:at + 9] = b"\x03\x04\0\0\0int8"
    forged = root / "forged.nir"
    forged.write_bytes(damaged)
    run("prove", forged, error="E1409")

    source = root / "main.nra"
    source.write_text(SOURCE, encoding="utf-8")
    artifact = root / "main.nir"
    run("emit-ir", source, "-o", artifact)
    verdict = prove(source)
    assert verdict["proven"] == 13 and verdict == prove(artifact), verdict
    image = root / "main.nvr"
    run("build", artifact, "-o", image)
    run("run", image)
    for before, after, code in (
        ("Same<Key>(key)", "Same<bool>(key)", "E0418"),
        ("Same<Key>(key)", "Same(key)", "E0417"),
        ("for key: Key;\n        exists other: Key;\n        claim: { other == key : Key };",
         "for? key: Key;\n        exists other: Key;\n        claim: { other == other : Key };",
         "requires a non-nil immutable instance"),
        ("for x: T;\n        claim: { x == x : T };",
         "for (x: T, y: T);\n        claim: { x == y : T };", "E1409"),
        ("Nested<bool>()", "Nested<int>()", "E1409"),
        ("cong<T>(relay, same)", "cong<bool>(relay, same)", "E1409"),
        ("proof let Reflexive: laws.Identity<T>(x);", "proof let Reflexive: decide;", "E1409"),
    ):
        assert SOURCE.count(before) == 1
        source.write_text(SOURCE.replace(before, after), encoding="utf-8")
        run("prove", source, error=code)

    for declaration, expected in (
        ("let Bad = law<T> (for (x: T, y: T); claim: { x == y : T };); | proof: {==};", "E1401"),
        ("let Bad = law<T> (holds: true;); | proof: Bad<bool>();", "must preserve its type arguments"),
        (".Tested(cases: 3) let Bad = law<T> (for x: T; claim: { x == x : T };);",
         "needs concrete argument types"),
    ):
        source.write_text(f"let M = module ({declaration});\n", encoding="utf-8")
        run("prove", source, error=expected)

    # A declaration with no applications still needs the generic-law revision.
    source.write_text("let M = module (let Any = law<T> (holds: true;); | proof: {==};);\n", encoding="utf-8")
    run("emit-ir", source, "-o", artifact)
    damaged = bytearray(artifact.read_bytes())
    assert damaged[:8] == b"NEIR\x01\x00\x19\x00"
    damaged[6] = 24
    forged.write_bytes(damaged)
    run("prove", forged, error="generic laws require NeuraIR format 1.25")

    # Supply a different class with the same method but no nominal conformance.
    # Bounded's proposition has no occurrence of T, so the bound is the only
    # check that can distinguish these two applications.
    source.write_text("""\
let Marker = interface (let marked = func() -> bool;);
.Immutable
const Good = class implements Marker (
    export const marked = func() -> bool => true;
);
.Immutable
const Weak = class (
    export const marked = func() -> bool => true;
);
let M = module (
    let Bounded = law<T: Marker> (holds: true;);
        | proof: {==};
    let Applied = law (holds: true;);
        | proof: Bounded<Good>();
);
""", encoding="utf-8")
    run("emit-ir", source, "-o", artifact)
    assert prove(artifact)["proven"] == 2
    damaged = bytearray(artifact.read_bytes())
    good = damaged.rindex(b"\x07\x04\0\0\0Good")
    weak = damaged.index(b"\x07\x04\0\0\0Weak")
    assert damaged[good - 37] == 33
    damaged[good:good + 13] = damaged[weak:weak + 13]  # name and class symbol
    forged.write_bytes(damaged)
    run("prove", forged, error="does not satisfy the bound Marker")
