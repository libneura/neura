#!/usr/bin/env python3
"""Check that laws, trap claims and checked tags reject what does not hold.

Covers per-call step limits (.MaxSteps), the documented scope of trap claims
under frame-depth and heap limits, the nesting limit of one checking session,
and the rejection side of trap claims, class invariants and correctness tags.
"""

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


NEURA = Path(sys.argv.pop(1)).resolve()
ROOT = Path(__file__).resolve().parents[2]

# The one sentence that scopes trap claims (Laws.md, "Resource limits").
SCOPE = ("`no_trap`, `.NoTrap`, `.Total` and law equalities are claims about the language semantics with "
         "unbounded frame depth and heap: a call can still stop at the machine's frame-depth, heap or "
         "whole-run step limit, but the per-call limit of a function under `.MaxSteps` is part of its "
         "meaning and counts as a possible trap.")

DRAIN = """\
let M = module (
    .[Pure, MaxSteps(steps: 5)]
    export let drain = func(n: uint32) -> uint32 =>
        if (n == 0) 0 else drain(n - 1);
    export let Hundred = law ( no_trap: drain(100); );
        | proof: {==};
    export let Value = law ( claim: { drain(100) == 0 : uint32 }; );
        | proof: {==};
);
"""

MAIN = """\
import Std.Program as program;
import Std.Io.Console as console;

let App = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        console.print_line(CALL.to_string());
        return program.ExitCode.Ok;
    };
);
"""


class Rejections(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.directory = Path(directory.name)

    def write(self, name, contents):
        (self.directory / name).write_text(contents, encoding="utf-8")
        return name

    def neura(self, *args, status=0):
        result = subprocess.run(
            [str(NEURA), *map(str, args)], cwd=self.directory,
            env={**os.environ, "NEURA_GPU": "off"},
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=120,
        )
        self.assertEqual(result.returncode, status, result.stdout + result.stderr)
        return result

    def rejects(self, source, code, *texts, command="check"):
        result = self.neura(command, self.write("bad.nra", source), status=1)
        errors = result.stdout + result.stderr
        self.assertIn(f"error[{code}]", errors)
        for text in texts:
            self.assertIn(text, errors)
        return errors

    # .MaxSteps: a call that may meet its per-call limit is a possible trap.

    def test_max_steps_no_trap_and_equality(self):
        for law in ("Hundred", "Value"):
            with self.subTest(law=law):
                other = {"Hundred": "    export let Value = law ( claim: { drain(100) == 0 : uint32 }; );\n",
                         "Value": "    export let Hundred = law ( no_trap: drain(100); );\n"}[law]
                source = DRAIN.replace(other + "        | proof: {==};\n", "")
                self.assertNotEqual(source, DRAIN)
                errors = self.rejects(source, "E1411", "FAILED   M." + law,
                                      "a call of 'M.drain' because it may trap at its .MaxSteps limit",
                                      ".MaxSteps declared here", "runs under .MaxSteps(steps: 5)",
                                      command="prove")
                self.assertNotIn("PROVEN", errors)
        # The run traps where the law would have claimed normal termination.
        self.write("m.nra", DRAIN.replace("    export let Hundred", "    let Hundred").replace(
            "    export let Value", "    let Value").split("    let Hundred")[0] + ");\n"
                   + MAIN.replace("CALL", "M.drain(100)"))
        self.neura("build", "m.nra", "-o", "m.nvr")
        self.assertIn("step limit exceeded: 5 steps per call", self.neura("run", "m.nvr", status=152).stderr)

    def test_max_steps_decide_trap_claim_and_transitive_call(self):
        source = """\
let M = module (
    .[Pure, MaxSteps(steps: 5)]
    export let flip = func(b: bool) -> bool => !b;
    .Pure
    export let twice = func(b: bool) -> bool => flip(flip(b));
    export let Involution = law ( for b: bool; claim: { twice(b) == b : bool }; );
        | proof: decide;
);
"""
        self.rejects(source, "E1411", "a call of 'M.flip' because it may trap at its .MaxSteps limit",
                     command="prove")
        # The default proof of an inherited law is decide as well.
        self.rejects(source.replace("        | proof: decide;\n", ""), "E1411", "'M.flip'", command="prove")
        self.rejects("""\
let M = module (
    .[Pure, MaxSteps(steps: 5)]
    export let flip = func(b: bool) -> bool => !b;
    export let Fails = law ( traps(ArithmeticError): flip(true); );
        | proof: {==};
);
""", "E1411", "'M.flip'", command="prove")

    def test_max_steps_tags(self):
        tagged = DRAIN.split("    export let Hundred")[0] + ");\n"
        self.rejects(tagged.replace("Pure, MaxSteps", "Pure, NoTrap, MaxSteps"), "E1411",
                     "cannot establish .NoTrap for 'M.drain'", "runs under .MaxSteps(steps: 5)")
        self.rejects(tagged.replace("Pure, MaxSteps", "Pure, Total, MaxSteps"), "E1413",
                     "cannot establish .Total for 'M.drain'", "runs under .MaxSteps(steps: 5)")
        # Through a call of a function under .MaxSteps.
        caller = """\
let M = module (
    .[Pure, MaxSteps(steps: 5)]
    export let flip = func(b: bool) -> bool => !b;
    .[Pure, TAG]
    export let twice = func(b: bool) -> bool => flip(flip(b));
);
"""
        self.rejects(caller.replace("TAG", "NoTrap"), "E1411", "cannot establish .NoTrap for 'M.twice'",
                     "may trap at its .MaxSteps limit")
        self.rejects(caller.replace("TAG", "Total"), "E1413", "cannot establish .Total for 'M.twice'")

    def test_override_that_adds_or_lowers_max_steps_fails_inherited_law(self):
        contract = """\
let Counter = module (
    LIMIT
    export let drain = func(n: uint32) -> uint32;
    export let Zero = law ( claim: { drain(100) == 0 : uint32 }; );
);
const Slow = module:Counter (
    .[Pure, MaxSteps(steps: 5)]
    export const drain = func(n: uint32) -> uint32 => if (n == 0) 0 else drain(n - 1);
);
"""
        # Without the provider's limit the inherited law proves.
        verdict = self.neura("prove", self.write("ok.nra", contract.replace("LIMIT", ".Pure").replace(
            ".[Pure, MaxSteps(steps: 5)]", ".Pure"))).stdout
        self.assertIn("PROVEN   Slow.Zero", verdict)
        self.rejects(contract.replace("LIMIT", ".Pure"), "E1411", "FAILED   Slow.Zero",
                     "a call of 'Slow.drain' because it may trap at its .MaxSteps limit", command="prove")
        # A contract limit that the provider lowers: the law fails as well.
        self.rejects(contract.replace("LIMIT", ".[Pure, MaxSteps(steps: 1000)]"), "E1411",
                     "may trap at its .MaxSteps limit", command="prove")

    # Frame depth and heap are machine limits, not declared semantics.

    def test_recursion_without_max_steps_proves_and_scope_is_documented(self):
        source = DRAIN.replace(".[Pure, MaxSteps(steps: 5)]", ".[Pure, NoTrap, Total]")
        verdict = self.neura("prove", self.write("ok.nra", source)).stdout
        self.assertIn("PROVEN   M.Hundred", verdict)
        self.assertIn("PROVEN   M.Value", verdict)
        for page in ("docs/lang/Laws.md", "docs/lang/Tags.md", "docs/diagnostics/E1411.md",
                     "docs/diagnostics/E1412.md", "docs/diagnostics/E1413.md"):
            with self.subTest(page=page):
                text = " ".join((ROOT / page).read_text(encoding="utf-8").split())
                self.assertIn(SCOPE, text)
        catalogue = (ROOT / "src/neura-ir/tags.def").read_text(encoding="utf-8")
        self.assertEqual(catalogue.count("given unbounded frame depth and heap"), 2)

    # One nesting budget for a checking session.

    def test_nested_law_checks_share_one_depth_limit(self):
        def chain(count):
            nested = lambda proof: "{ " * 8 + proof + " }" * 8
            lines = ["let Chain = module ("]
            for k in range(count - 1):
                lines.append(f"    let L{k} = law ( claim: {{ true == true : bool }}; );\n"
                             f"        | proof: {nested(f'L{k + 1}()')};")
            lines.append(f"    let L{count - 1} = law ( claim: {{ true == true : bool }}; );\n"
                         "        | proof: {==};")
            return "\n".join(lines) + "\n);\n"
        self.assertIn("50 proven", self.neura("prove", self.write("short.nra", chain(50))).stdout)
        # Each run stays far below its own depth limit and the chain below
        # the law dependency limit, but together they pass the session's.
        self.rejects(chain(300), "E1415", "law checking nested deeper than 2048 levels", command="prove")

    # Trap claims.

    def test_trap_claims_that_do_not_hold(self):
        self.rejects("""\
let Claims = module (
    let NeverTraps = law ( traps(ArithmeticError): 1 + 1; );
        | proof: {==};
);
""", "E1412", "contradicts the trap claim")
        self.rejects("""\
let Claims = module (
    let Wrong = law ( outcome: { 6 / 2 == 4 : int32 }; );
        | proof: {==};
);
""", "E1401", "3 differs from 4")
        # Traps only for x == 0, not for every x.
        self.rejects("""\
let Claims = module (
    let Some = law ( for x: int32; traps(ArithmeticError): 1 / x; );
        | proof: {==};
);
""", "E1411", "integer operation '/'")

    # Class invariants.

    def test_writes_that_bypass_an_invariant(self):
        guarded = """\
let Counter = class (
    let count: int32 = 0;
    let NonNegative = invariant law ( holds: count >= 0; );
WRITER);
"""
        for name, writer in (
            ("closure", "    export let reset = func() -> func() -> void => func() { count = -1; };\n"),
            ("class", "    let Breaker = class (\n"
                      "        export let breakit = func(c: Counter) { c.count = -1; };\n    );\n"),
            ("subclass", "    let Sub = class:Counter (\n"
                         "        export let breakit = func() { count = -1; };\n    );\n"),
        ):
            with self.subTest(writer=name):
                self.rejects(guarded.replace("WRITER", writer), "E1417",
                             "a write bypasses the declaring class's invariant")
        # A class or subclass outside cannot name the private field at all.
        self.rejects(guarded.replace("WRITER", "") + """\
let Breaker = class (
    export let breakit = func(c: Counter) { c.count = -1; };
);
""", "E0305", "'count'")
        self.rejects(guarded.replace("WRITER", "") + """\
let Sub = class:Counter (
    export let breakit = func() { count = -1; };
);
""", "E0304", "'count'")

    # Correctness tags.

    def test_effect_tags_that_do_not_hold(self):
        self.rejects("""\
let M = module (
    .[Pure, NoTrap]
    export let ratio = func(x: int32) -> int32 => 100 / x;
);
""", "E1411", "cannot establish .NoTrap for 'M.ratio'")
        self.rejects("""\
let M = module (
    .[Pure, Total]
    export let spin = func(x: uint32) -> uint32 => spin(x + 1);
);
""", "E1413", "cannot establish .Total for 'M.spin'")
        self.rejects("""\
let M = module (
    .[Pure, NoAlloc]
    export let make = func(n: int32) -> string => n.to_string();
);
""", "E1410", "cannot establish .NoAlloc for 'M.make'")

    def test_algebraic_tags_that_do_not_hold(self):
        for tag, body, law in (
            ("Commutative", "func(left: bool, right: bool) -> bool => left && !right", "Bad.f.Commutative"),
            ("Associative", "func(left: bool, right: bool) -> bool => !left", "Bad.f.Associative"),
            ("Idempotent", "func(value: bool) -> bool => !value", "Bad.f.Idempotent"),
        ):
            with self.subTest(tag=tag):
                signature = body.split(" =>")[0]
                self.rejects(f"""\
let Algebra = module (
    .{tag}
    export let f = {signature};
);
const Bad = module:Algebra (
    export const f = {body};
);
""", "E1401", f"decide found a counterexample to '{law}'")

    def test_requires_and_ensures_trap_at_run_time(self):
        numbers = """\
let Numbers = module (
    .Requires("value > 0")
    .Ensures("result > value")
    export let next = func(value: int) -> int => if (value == 5) value else value + 1;
);
"""
        for argument, failure in (("1", None), ("0", ".Requires failed in Numbers.next: value > 0"),
                                  ("5", ".Ensures failed in Numbers.next: result > value")):
            with self.subTest(argument=argument):
                self.write("app.nra", numbers + MAIN.replace("CALL", f"Numbers.next({argument})"))
                self.neura("build", "app.nra", "-o", "app.nvr")
                ran = self.neura("run", "app.nvr", status=134 if failure else 0)
                if failure:
                    self.assertIn(failure, ran.stderr)
                else:
                    self.assertEqual(ran.stdout, "2\n")


if __name__ == "__main__":
    unittest.main()
