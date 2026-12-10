#!/usr/bin/env python3
"""Existential class witnesses must denote live immutable instances."""

import json
from pathlib import Path
import subprocess
import sys
import tempfile


NEURA = Path(sys.argv[1]).resolve()
FLAG = """
.Immutable
.Final
let Flag = class (
    export last enabled: bool = true;
);

let M = module (
    .Pure
    let new_flag = func() -> Flag => new Flag();
"""


def run(*arguments, status=0):
    result = subprocess.run([NEURA, *arguments], text=True, capture_output=True, timeout=30)
    assert result.returncode == status, result
    return result


with tempfile.TemporaryDirectory(prefix="neura-law-exists-") as scratch:
    root = Path(scratch)
    source = root / "exists.nra"
    # A Flag is never absent, so comparing one with nil is already a term
    # of the wrong type; a nullable `for?` binder is refused as a witness,
    # and compared as a Flag without a test it is a term of the wrong type.
    for clause, claim, witness, reason in (
        ("", "holds: f == nil;", "nil", "nil requires an optional type"),
        ("for? x: Flag;", "claim: { f.enabled == f.enabled : bool };", "x", "requires a non-nil immutable instance"),
        ("for? x: Flag;", "claim: { f == x : Flag };", "x", "a for? binder compared as a Flag without a test"),
        ("for? x: Flag;", "claim: { x == f : Flag };", "x", "a for? binder compared as a Flag without a test"),
    ):
        source.write_text(FLAG + f"""
    export let Live = law (
        {clause}
        exists f: Flag;
        {claim}
    );
        | proof: {{
            witness {witness};
            {{==}}
        }};
);
""", encoding="utf-8")
        failure = run("prove", "--error-format=json", source, status=1)
        diagnostic = json.loads(failure.stderr.splitlines()[0])
        assert diagnostic["code"] == "E1409", diagnostic
        assert reason in diagnostic["message"], diagnostic

    source.write_text(FLAG + """
    export let Constructed = law (
        exists f: Flag;
        holds: f.enabled;
    );
        | proof: {
            witness new_flag();
            {==}
        };

    export let Guarded = law (
        for? x: Flag;
        exists f: Flag;
        claim: { f.enabled == f.enabled : bool };
    );
        | proof: {
            if (empty: x == nil) {
                witness new Flag();
                {==}
            } else {
                witness x;
                {==}
            }
        };
);
""", encoding="utf-8")
    original = json.loads(run("prove", "--error-format=json", source).stdout)
    assert original["proven"] == 2, original
    module = root / "exists.nir"
    run("emit-ir", source, "-o", module)
    restored = json.loads(run("prove", "--error-format=json", module).stdout)
    assert restored == original, (original, restored)

    # A for? law takes nil as its argument, since its binder is a Flag?, and
    # a name introduced for a for? goal is a Flag? the same way.
    source.write_text(FLAG + """
    .Pure
    export let same = func(flag: Flag?) -> bool => true;

    export let Either = law (
        for? flag: Flag;
        claim: { same(flag) == true : bool };
    );
        | proof: {==};

    let UseNil = law (
        claim: { same(nil) == true : bool };
    );
        | proof: Either(nil);

    let UseLive = law (
        claim: { same(new Flag()) == true : bool };
    );
        | proof: Either(new Flag());

    let Introduced = law (
        exists y: bool;
        for? x: Flag;
        claim: { y == (x == nil || x != nil) : bool };
    );
        | proof: { witness true; intro x; {==} };
);
""", encoding="utf-8")
    original = json.loads(run("prove", "--error-format=json", source).stdout)
    assert original["proven"] == 4, original

    run("emit-ir", source, "-o", module)
    restored = json.loads(run("prove", "--error-format=json", module).stdout)
    assert restored == original, (original, restored)

    # Reflexivity does not split on a for? binder; the two-case form does
    # (Laws.md).
    present = FLAG + """
    .Pure
    export let present = func(flag: Flag?) -> bool => flag != nil;

    export let Present = law (
        for? flag: Flag;
        claim: {{ present(flag) == (flag != nil) : bool }};
    );
        | proof: {proof};
);
"""
    source.write_text(present.format(proof="{==}"), encoding="utf-8")
    failure = run("prove", "--error-format=json", source, status=1)
    assert json.loads(failure.stderr.splitlines()[0])["code"] == "E1401", failure
    source.write_text(present.format(
        proof="{ if (absent: flag == nil) { {==} } else { {==} } }"), encoding="utf-8")
    assert json.loads(run("prove", "--error-format=json", source).stdout)["proven"] == 1

print("2 possibly nil class witnesses and 2 for? binders compared as a Flag rejected, 2 live instance witnesses and 4 nullable binder laws round-tripped, a for? case split proved")
