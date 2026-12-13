#!/usr/bin/env python3
"""Check class invariants over source, linked NeuraIR and executable images."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


NEURA = Path(sys.argv.pop(1)).resolve()
ACCOUNT = (Path(__file__).resolve().parents[2] / "examples/laws/account.nra").read_text(encoding="utf-8")

APP = """\
import "account.nir".Bank as banking;
import Std.Program as program;
import Std.Io.Console as console;

const Savings = class:banking.Account (
    export const init = func(initial: int64) {
        super.init(initial);
    };
);

let App = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        last account = new Savings(10);
        console.print_line(account.deposit(5).to_string());
        console.print_line(account.withdraw(18).to_string());
        console.print_line(account.withdraw(7).to_string());
        account.balance = -1;
        console.print_line(account.balance.to_string());
        return program.ExitCode.Ok;
    };
);
"""


class Invariants(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)

    def neura(self, *args, error=None):
        result = subprocess.run([str(NEURA), *args], cwd=self.root, capture_output=True, timeout=90,
                                text=True, env={**os.environ, "NEURA_GPU": "off"})
        self.assertEqual(result.returncode, 1 if error else 0, result.stderr)
        if error:
            self.assertIn(error, result.stderr)
        return result.stdout

    def write(self, source, name="account.nra"):
        (self.root / name).write_text(source, encoding="utf-8")
        return name

    def test_separate_compilation_and_dispatch(self):
        source = "export let Bank = module (\n" + ACCOUNT + ");\n"
        verdict = self.neura("prove", self.write(source))
        self.assertIn("PROVEN   Bank.Account.NonNegative", verdict)
        self.neura("emit-ir", "account.nra", "-o", "account.nir")
        self.assertEqual(verdict, self.neura("prove", "account.nir"))
        for filename in ("account.nra", "account.nir"):
            result = json.loads(self.neura("prove", "--verdict", "--error-format=json", filename))
            self.assertEqual(result["independently_verified"], 1)
        self.neura("build", "--verdict", self.write(APP, "main.nra"), "-o", "app.nvr")
        for _ in range(2):
            self.assertEqual("true\nfalse\ntrue\n8\n", self.neura("run", "app.nvr"))
        shadow = APP.replace("    export const init", """\
    export let NonNegative = invariant law (
        holds: true;
    );

    export const init""")
        self.neura("check", self.write(shadow, "main.nra"), error="E1405")

    def test_invalid_transitions(self):
        for original, changed in [
            ("initial >= 0", "initial <= 0"),
            ("value >= 0", "value <= 0"),
            ("amount < 0 || amount > balance", "amount < 0"),
            ("balance += amount", "balance -= amount"),
            ("balance += amount", "balance = -1; if (amount > 0) { return false; } balance = 1"),
            ("deposit = func(amount: int64)", "deposit = func(amount: int64, callback: func() -> void)"),
        ]:
            with self.subTest(changed=changed):
                source = ACCOUNT.replace(original, changed)
                if "callback" in changed:
                    source = source.replace("balance += amount;", "balance = -1; callback(); balance = 0;")
                self.neura("check", self.write(source), error="E1401")

    def test_checked_imports_replay_body(self):
        self.neura("emit-ir", self.write(ACCOUNT), "-o", "account.nir")
        body, table = (self.root / "account.nir").read_bytes().split(b"LAW2")
        self.assertIn(b">=", body)
        # Reverse only the setter's guard. Leave the statement, certificate
        # and footprint untouched.
        (self.root / "bad.nir").write_bytes(body.replace(b">=", b"<=", 1) + b"LAW2" + table)
        self.neura("prove", "bad.nir", error="E1401")

    def test_multiple_constructors(self):
        source = """\
let Flag = class (
    let ready = false;

    let Ready = invariant law (
        holds: ready;
    );
        | proof: decide;

    export let init = func() {
        ready = true;
    } or func(enabled: bool) {
        ready = enabled;
    };
);
"""
        self.neura("check", self.write(source), error="E1401")
        self.neura("check", self.write(source.replace("ready = enabled;", "ready = true;")))
        self.neura("emit-ir", "account.nra", "-o", "flag.nir")
        data = (self.root / "flag.nir").read_bytes()
        self.assertEqual(data[:8], b"NEIR\x01\x00\x19\x00")
        self.neura("prove", "--verdict", "flag.nir")
        (self.root / "old.nir").write_bytes(data[:6] + b"\x18\x00" + data[8:])
        self.neura("prove", "old.nir", error="class invariants require NeuraIR format 1.25")

    def test_reentry_and_loop_boundaries(self):
        source = """\
let Counter = class (
    let count: int = 5;
    let ready = true;

    let Safe = invariant law (
        holds: ready && count >= 0;
    );

    export let drain = func() {
        while (count > 0) {
            count -= 1;
        }
        if (!ready) {
            count = -1;
        }
    };

    export let take = func(callback: func() -> void) {
        callback();
        if (count > 0) {
            count -= 1;
        }
    };
);
"""
        self.neura("check", self.write(source))
        # The independent affine checker must refuse loops and callbacks
        # even when the ordinary preservation checker discharged them.
        self.neura("prove", "--verdict", "account.nra", error="E1419")
        self.neura("check", self.write(source.replace("count -= 1;", "count -= 2;", 1)), error="E1401")
        changed = source.replace("callback();\n        if (count > 0) {", "if (count > 0) {\n            callback();")
        self.neura("check", self.write(changed), error="E1401")

    def test_machine_ranges(self):
        source = """\
synchronized let Limits = class (
    let count: int64 = -9223372036854775808;
    let size: uint64 = 18446744073709551615;
    let active = true;

    let Within = invariant law (
        holds: count == -9223372036854775808;
        holds: size > 18446744073709551614 && active;
    );
);
"""
        self.neura("check", self.write(source))
        self.neura("check", self.write(source.replace("active = true", "active = false")), error="E1401")
        self.neura("check", self.write(source.replace("18446744073709551615", "0")), error="E1401")
        self.neura("check", self.write(source.replace("-9223372036854775808", "0", 1)), error="E1401")


if __name__ == "__main__":
    unittest.main()
