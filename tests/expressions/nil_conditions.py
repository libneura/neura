#!/usr/bin/env python3
"""Check nil-test lowering, runtime behavior, && type diagnostics."""

import json
import re
from pathlib import Path
import subprocess
import sys
import tempfile

NEURA = Path(sys.argv[1]).resolve()
FIXTURES = Path(__file__).resolve().with_name("nil-conditions")

with tempfile.TemporaryDirectory(prefix="nil-conditions-", dir=Path.cwd()) as directory:
    work = Path(directory)
    source = work / "condition.nra"

    def neura(*args, success=True):
        result = subprocess.run([NEURA, *args], cwd=work, capture_output=True, timeout=120)
        assert (result.returncode == 0) == success, (args, result.stderr)
        return result

    for flags in ((), ("--no-optimize",)):
        neura("build", *flags, FIXTURES / "conditions.nra", "-o", "conditions.nvr")
        for _ in range(2):
            result = neura("run", "--runtime=off", "--tier=0", "conditions.nvr")
            assert result.stdout.splitlines() == [b"50", b"3"], result.stdout

    template = """let Item = class ( export let value: int = 7; );
const read = func(val: Item?) -> int {
    if (CONDITION) {
        return val.value;
    }
    return 0;
};
"""
    for flags in ((), ("--no-optimize",)):
        source.write_text(template.replace("CONDITION", "val"), encoding="utf-8")
        implicit = neura("emit-ir", *flags, source.name).stdout
        source.write_text(template.replace("CONDITION", "val != nil"), encoding="utf-8")
        explicit = neura("emit-ir", *flags, source.name).stdout
        assert implicit == explicit, flags

    not_note = "'not' requires a bool or a class or interface reference operand, as '!' does"
    for marked, has_not_note in (
        ("if ([7]) {}", False),
        ("while ([text]) {}", False),
        ("if ([State.On]) {}", False),
        ("if ([Error.Failed(1)]) {}", False),
        ("if ([dynamic]) {}", False),
        ("let _ = ![7];", False),
        ("let _ = ![text];", False),
        ("let _ = ![State.On];", False),
        ("let _ = !(if (true) [7] else 8);", False),
        ("let _ = !(true && [7]);", False),
        ("if ([item] && true) {}", False),
        ("if (false || [item]) {}", False),
        ("return unless ([item]) true;", False),
    ):
        line = "    " + marked
        start = line.index("[")
        end = line.index("]")
        source.write_text(
            """const State = enum (Off, On);
const Error = enum (Failed(int));
let Item = class ( export let value: int = 7; );
const condition = func(item: Item, dynamic: any, text: string) -> bool {
"""
            + line.replace("[", "").replace("]", "") + "\n    return false;\n};\n",
            encoding="utf-8",
        )
        short = neura("check", "--error-format=short", source.name, success=False)
        assert f"condition.nra:5:{start + 1}: error[E0403]:".encode() in short.stderr.splitlines()[0], (
            marked, short.stderr,
        )
        detail = neura("check", "--error-format=json", source.name, success=False)
        diagnostic = json.loads(detail.stderr.splitlines()[0])
        assert (not_note in diagnostic["notes"]) == has_not_note, (marked, diagnostic["notes"])
        primary = next(span for span in diagnostic["spans"] if span["primary"])
        assert (primary["line"], primary["column"], primary["length"]) == (5, start + 1, end - start - 1), (
            marked, primary,
        )

    # The ordinary read after the test may see a new value.
    program = """import Std.Io.Console as console;
import Std.Program as program;

let Item = class ( export let value: int = 7; );

let Holder = class (
    export let item: Item? = new Item();

    export let clear = func() {
        item = nil;
    };
);

let State = module (
    export let item: Item? = new Item();

    export let clear = func() {
        item = nil;
    };
);

let Entry = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
BODY
        return program.ExitCode.Ok;
    };
);
"""
    for name, body in (
        ("local", """        let item: Item? = new Item();
        if (item) {
            item = nil;
            console.print_line(READ(item).value.to_string());
        }"""),
        ("field", """        let holder = new Holder();
        if (holder.item) {
            holder.clear();
            console.print_line(READ(holder.item).value.to_string());
        }"""),
        ("module", """        if (State.item) {
            State.clear();
            console.print_line(READ(State.item).value.to_string());
        }"""),
    ):
        # The test does not narrow a read that an assignment or a call can
        # change, so the plain read is E0592; the unwrap traps as a nil read did.
        bare = re.sub(r"READ\((.*?)\)\.value", r"\1.value", body)
        source.write_text(program.replace("BODY", bare), encoding="utf-8")
        rejected = neura("check", "--error-format=json", source.name, success=False)
        assert json.loads(rejected.stderr.splitlines()[0])["code"] == "E0592", (name, rejected.stderr)
        unwrapped = re.sub(r"READ\((.*?)\)\.value", r"(\1 as Item).value", body)
        source.write_text(program.replace("BODY", unwrapped), encoding="utf-8")
        for flags in ((), ("--no-optimize",)):
            neura("build", *flags, source.name, "-o", "conditions.nvr")
            result = neura("run", "--runtime=off", "--tier=0", "conditions.nvr", success=False)
            assert b"nil class reference" in result.stderr, (name, flags, result.stderr)
