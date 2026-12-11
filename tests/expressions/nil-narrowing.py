#!/usr/bin/env python3
"""Check that typing narrows an optional where the nil analysis proved a read non-nil.

Each line of the fixture marked `// non-nil NAME` reads a member of an optional
binding that a test, an early exit or a pattern has narrowed, so the fixture
checks. Each line marked `// maybe-nil NAME` unwraps the binding with `as
Entry`; without the unwrap the read is E0592 at the binding's span.

Two marks follow rules that are easy to misread. In `captured`, the lambda's
test of `entry` narrows it, as a captured binding is narrowed by a test inside
the lambda (docs/lang/Types.md, optional types). In `exhaustive`, the arm after
an unguarded `nil` arm reads the stable subject as present (Types.md, Match);
in `selected`, a guarded `nil` arm narrows nothing after it. After an arm
`v: Special?`, which matches the absent value, the subject reads as present
when it is declared with its type (`after_optional_type`, `..._declared`); a
local declared without one narrows nothing there (`..._inferred`).
"""

import json
import pathlib
import re
import subprocess
import sys
import tempfile


def run(neura, *args):
    return subprocess.run([neura, *args], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          encoding="utf-8", timeout=120)


def annotations(text):
    for number, line in enumerate(text.splitlines(), start=1):
        code, sep, annotation = line.partition("//")
        if sep and annotation.strip().split()[0] in ("non-nil", "maybe-nil"):
            expectation, name = annotation.strip().split()
            yield number, code, expectation, name


def main():
    neura = pathlib.Path(sys.argv[1]).resolve()
    source = pathlib.Path(sys.argv[2]).resolve()
    text = source.read_text(encoding="utf-8")
    checked = run(neura, "check", source)
    if checked.returncode:
        raise AssertionError(f"the fixture's narrowed reads must check:\n{checked.stderr}")
    narrowed = 0
    rejected = 0
    lines = text.splitlines(keepends=True)
    with tempfile.TemporaryDirectory(prefix="neura-nil-narrowing-") as directory:
        output = pathlib.Path(directory)
        for number, code, expectation, name in annotations(text):
            if expectation == "non-nil":
                if not re.search(rf"\b{re.escape(name)}\b", code):
                    raise AssertionError(f"no use of {name!r} on line {number}")
                narrowed += 1
                continue
            unwrap = re.search(rf"\((?P<operand>[\w.]*\b{re.escape(name)})\s+as\s+Entry\)", code)
            if not unwrap:
                raise AssertionError(f"line {number} does not unwrap {name!r} with 'as Entry'")
            variant = list(lines)
            variant[number - 1] = (lines[number - 1][:unwrap.start()] + unwrap.group("operand") +
                                   lines[number - 1][unwrap.end():])
            changed = output / source.name
            changed.write_text("".join(variant), encoding="utf-8")
            result = run(neura, "check", "--error-format=json", changed)
            if result.returncode == 0:
                raise AssertionError(f"line {number}: reading through {unwrap.group('operand')} without the unwrap "
                                     "was accepted")
            diagnostic = json.loads(result.stderr.splitlines()[0])
            if diagnostic["code"] != "E0592":
                raise AssertionError(f"line {number}: expected E0592, got {result.stderr}")
            column = unwrap.start() + 1
            spans = [(span["line"], span["column"], span["length"]) for span in diagnostic["spans"]]
            if (number, column, len(unwrap.group("operand"))) not in spans:
                raise AssertionError(f"line {number}: E0592 does not mark {unwrap.group('operand')} at column "
                                     f"{column}: {spans}")
            rejected += 1
        # Narrowing leaves nothing in the artifact: the source and its NeuraIR build the same image.
        nir = output / "lowered.nir"
        images = [output / "source.nvr", output / "nir.nvr"]
        for arguments in (("emit-ir", source, "-o", nir), ("build", source, "-o", images[0]),
                          ("build", nir, "-o", images[1])):
            result = run(neura, *arguments)
            if result.returncode:
                raise AssertionError(f"{arguments} failed: {result.stderr}")
        if images[0].read_bytes() != images[1].read_bytes():
            raise AssertionError("the source and its NeuraIR built different images")
    print(f"{narrowed} narrowed reads checked and {rejected} unwrapped reads are E0592 without the unwrap")


if __name__ == "__main__":
    main()
