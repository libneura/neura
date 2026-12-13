#!/usr/bin/env python3
"""Check module laws at the NeuraIR and image boundaries."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


NEURA = Path(sys.argv.pop(1)).resolve()
EXAMPLES = Path(__file__).resolve().parents[2] / "examples" / "laws"

BASE = """\
export let Base = module (
    .Pure
    export let supported = func() -> bool;

    export let Supported = law (
        last expected = true;
        claim: { supported() == expected : bool };
    );
);
"""

PROVED = """\
export let Verified = module (
    .Pure
    export let value = func() -> bool => true;

    export let AlwaysTrue = law (
        claim: { value() == true : bool };
    );
        | proof: {==};
);
"""

ENTRY = """\
import Std.Program as program;

let App = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        return program.ExitCode.Ok;
    };
);
"""


class Laws(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.directory = Path(directory.name)

    def write(self, path, contents):
        file = self.directory / path
        file.write_text(contents, encoding="utf-8")
        return file

    def neura(self, *args, status=0):
        result = subprocess.run(
            [str(NEURA), *map(str, args)], cwd=self.directory,
            env={**os.environ, "NEURA_GPU": "off"},
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=60,
        )
        self.assertEqual(result.returncode, status, result.stderr)
        return result

    # A file with law tables needs NeuraIR 1.16, which was never released on
    # its own, so it is written as 1.24 (docs/NirFormat.md, Released versions).
    def emit(self, source, name, minor=24):
        artifact = self.directory / name
        self.neura("emit-ir", source, "-o", artifact)
        self.assertEqual(artifact.read_bytes()[:8], b"NEIR\x01\x00" + bytes([minor, 0]))
        return artifact

    def test_certificates_and_inherited_obligations_across_artifacts(self):
        self.emit(self.write("base.nra", BASE), "base.nir")
        self.emit(self.write("verified.nra", PROVED), "verified.nir")
        app = self.write("proofs.nra", """\
import "base.nir".Base as base;
import "verified.nir".Verified as verified;

let Implementation = module:base (
    .Pure
    export let supported = func() -> bool => true;

    proof let Supported: {
        last value = expected;
        have direct: { supported() == value : bool } = {==};
        direct
    };

    let Imported = law (
        claim: { verified.value() == true : bool };
    );
        | proof: verified.AlwaysTrue();
);
""")
        verdict = self.neura("prove", app).stdout
        self.assertIn("PROVEN   Implementation.Imported", verdict)
        combined = self.emit(app, "combined.nir")
        self.assertEqual(self.neura("prove", combined).stdout, verdict)

        contents = app.read_text()
        start = contents.index("    proof let Supported")
        end = contents.index("    let Imported", start)
        missing = self.write("missing.nra", contents[:start] + contents[end:])
        implicit = self.neura("prove", missing).stdout
        self.assertIn("PROVEN   Implementation.Supported", implicit)
        automatic = self.emit(missing, "automatic.nir")
        self.assertEqual(self.neura("prove", automatic).stdout, implicit)

        changed = self.write("changed.nra", """\
import "verified.nir".Verified as verified;

let Bad = module:verified (
    .Pure
    export override let value = func() -> bool => false;
);
""")
        error = self.neura("check", "--error-format=short", changed, status=1).stderr
        self.assertIn("changed.nra:5:25: error[E1406]", error)
        self.assertIn("Verified.AlwaysTrue", error)

    def test_automatic_certificate_and_counterexample(self):
        contents = (EXAMPLES / "traffic.nra").read_text(encoding="utf-8")
        source = self.write("traffic.nra", contents)
        verdict = self.neura("prove", source).stdout
        self.assertIn("PROVEN   Traffic.Inverse", verdict)
        artifact = self.emit(source, "traffic.nir")
        self.assertEqual(self.neura("prove", artifact).stdout, verdict)
        # The implicit certificate is an ordinary leaf Decide step.
        data = bytearray(artifact.read_bytes())
        step = len(data) - (1 + 36 + 6 * 4)
        self.assertEqual(data[step], 21)
        data[step] = 3  # empty Block
        artifact.write_bytes(data)
        self.assertIn("error[E1403]", self.neura("prove", artifact, status=1).stderr)
        limited = self.neura("prove", "--proof-fuel", "120", source, status=1).stderr
        self.assertIn("fuel exhausted", limited)
        self.assertIn("proof let Inverse", limited)
        broken = self.write("broken.nra", contents.replace(
            "Light.Yellow => Light.Green", "Light.Yellow => Light.Red"))
        failure = self.neura("prove", "--error-format=json", broken, status=1)
        self.assertEqual(json.loads(failure.stdout)["law"], "Traffic.Inverse")
        error = json.loads(failure.stderr.splitlines()[0])
        self.assertEqual(error["code"], "E1401")
        for note in ("argument light = Green", "left: previous(next(Green)) -> Red",
                     "right: Green -> Green"):
            self.assertIn(note, error["notes"])

    def test_tested_law_is_repeatable_and_supplies_no_evidence(self):
        contents = (EXAMPLES / "scale.nra").read_text(encoding="utf-8")
        source = self.write("scale.nra", contents)
        artifact = self.emit(source, "scale.nir", minor=25)
        verdict = self.neura("prove", "--error-format=json", artifact)
        self.assertEqual(json.loads(verdict.stdout)["proven"], 0)
        self.assertEqual(json.loads(verdict.stdout)["tested"], 2)
        tests = json.loads(self.neura("test", "--list", "--format=json", source).stdout)["tests"]
        self.assertEqual([test["name"] for test in tests], ["Half.Shrinks"])
        expected = self.neura("test", source).stdout
        self.assertIn("PASS Half.Shrinks [TESTED, 1000 cases]", expected)
        self.assertEqual(self.neura("test", "--filter", tests[0]["id"], source).stdout, expected)
        self.assertEqual(self.neura("test", source).stdout, expected)
        mixed = self.write("mixed.nra", contents + """
let Smoke = module (
    export let test_smoke = func() -> void {};
);
""")
        combined = self.neura("test", mixed).stdout
        self.assertIn("PASS Half.Shrinks", combined)
        self.assertIn("PASS Smoke.test_smoke", combined)
        self.assertIn("2 test(s), 2 passed, 0 failed", combined)
        self.assertIn("PASS Smoke.test_smoke",
                      self.neura("test", "--filter", "mixed.nra::Smoke.test_smoke", mixed).stdout)
        failed = self.write("bad.nra", contents.replace("value / 2", "1"))
        self.neura("check", failed)
        output = self.neura("test", failed, status=1).stdout
        self.assertIn(".Tested case 1", output)
        self.assertIn("argument value = 0", output)
        self.assertEqual(self.neura("test", failed, status=1).stdout, output)
        misuse = self.write("misuse.nra", contents + """
let Client = module (
    let Zero = law (
        holds: Half.halve(0) <= 0;
    );
        | proof: Half.Shrinks(0);
);
""")
        self.assertIn("cannot be used as proof", self.neura("check", misuse, status=1).stderr)
        invalid = self.write("zero.nra", contents.replace("1000", "0"))
        self.assertIn("case count", self.neura("check", invalid, status=1).stderr)
        # Marking a test as abstract does not turn it into a genuine
        # obligation, and a status byte alone cannot smuggle in a test.
        data = bytearray(artifact.read_bytes())
        first_status = data.index(b"LAW2") + 16
        self.assertEqual(data[first_status], 3)
        data[first_status] = 0
        artifact.write_bytes(data)
        self.assertIn("status and .Tested tag disagree", self.neura("prove", artifact, status=1).stderr)

    def test_correctness_tags_inherited_across_nir(self):
        source = self.write("algebra.nra", """\
export let Algebra = module (
    .[Commutative, Associative, Idempotent, Total, NoTrap, NoAlloc]
    export let combine = func(left: bool, right: bool) -> bool;
);
""")
        self.emit(source, "algebra.nir", minor=25)
        contents = """\
import "algebra.nir".Algebra as algebra;

const Union = module:algebra (
    export const combine = func(left: bool, right: bool) -> bool => left || right;
);
"""
        provider = self.write("provider.nra", contents)
        verdict = self.neura("prove", provider).stdout
        self.assertIn("3 proven, 3 abstract", verdict)
        artifact = self.emit(provider, "provider.nir", minor=25)
        self.assertEqual(self.neura("prove", artifact).stdout, verdict)
        bad = self.write("bad.nra", contents.replace("left || right", "left"))
        error = self.neura("prove", bad, status=1).stderr
        self.assertIn("Union.combine.Commutative", error)
        self.assertIn("argument y = true", error)
        trap = self.write("trap.nra", """\
let Base = module (
    .NoTrap
    export let divide = func(value: int) -> int;
);
const Unsafe = module:Base (
    export const divide = func(value: int) -> int => 1 / value;
);
""")
        self.assertIn("cannot establish .NoTrap", self.neura("check", trap, status=1).stderr)

    def test_associated_types_and_values_are_bound_in_each_proof(self):
        declaration = self.write("codec.nra", """\
export let Codec = module (
    export const Value: type;
    export const Expected: Value;
    .Pure
    export let identity = func(item: Value) -> Value;
    export let Identity = law (
        for item: Value;
        claim: { identity(item) == item : Value };
    );
    export let ExpectedValue = law (
        claim: { identity(Expected) == Expected : Value };
    );
);
""")
        self.emit(declaration, "codec.nir", minor=25)
        source = """\
import "codec.nir".Codec as codec;
let Forward = module:codec ();
const Boolean = module:Forward (
    .Opaque
    export const Value = bool;
    export const Expected = false;
    .Pure
    export const identity = func(item: Value) -> Value => item;
);
const Hidden: Boolean.Value = Boolean.Expected;
const Number = module:Forward (
    export const Value = int;
    export const Expected = 2;
    .Pure
    export const identity = func(item: Value) -> Value => item;
    proof let Identity: {
        have direct: { identity(item) == item : int } = {==};
        direct
    };
);
let Use = module (
    let One = law (claim: { Number.identity(1) == 1 : int };);
        | proof: Number.Identity(1);
);
"""
        provider = self.write("users.nra", source)
        verdict = self.neura("prove", provider).stdout
        self.assertIn("5 proven, 2 abstract", verdict)
        artifact = self.emit(provider, "provider.nir", minor=25)
        self.assertEqual(self.neura("prove", artifact).stdout, verdict)
        wrong = self.write("wrong.nra", source.replace("Value => item;", "Value => !item;", 1))
        self.assertIn("Boolean.Identity", self.neura("prove", wrong, status=1).stderr)
        leaked = self.write("leak.nra", source.replace("Hidden: Boolean.Value", "Hidden: bool"))
        self.assertIn("error[E0403]", self.neura("check", leaked, status=1).stderr)
        spelled = self.write("spelled.nra", source.replace("Expected = false", "Expected: Value = false"))
        self.assertEqual(self.neura("prove", spelled).stdout, verdict)

    def test_automatic_laws_over_tables(self):
        source = """\
const Light = enum (Red, Yellow, Green);
let Lamp = module (
    export const Next: table<Light, Light>;
    .Pure
    export const next = func(light: Light) -> Light => Next[light];
    export let Direct = law (
        for light: Light;
        claim: { Next[Next[Next[light]]] == light : Light };
    );
    export let Cycle = law (
        for light: Light;
        claim: { next(next(next(light))) == light : Light };
    );
);
const Traffic = module:Lamp (
    export const Next = table (
        Light.Red => Light.Green,
        Light.Green => Light.Yellow,
        Light.Yellow => Light.Red,
    );
);
const Page = enum (Home, Part { id: int64 });
let Navigation = module (
    export const HasId: table<Page, bool>;
    .Tested(cases: 100)
    export let Id = law (
        for index: int64;
        claim: { HasId[Page.Part { id: index }] == true : bool };
    );
);
const Pages = module:Navigation (
    export const HasId = table (Page.Home => false, _ => true);
);
"""
        provider = self.write("tables.nra", source)
        verdict = self.neura("prove", provider).stdout
        self.assertIn("PROVEN   Traffic.Direct", verdict)
        self.assertIn("PROVEN   Traffic.Cycle", verdict)
        self.assertIn("PASS Pages.Id", self.neura("test", provider).stdout)
        artifact = self.emit(provider, "tables.nir", minor=25)
        self.assertEqual(self.neura("prove", artifact).stdout, verdict)
        # Only the executable lookup inside next keeps a temporary.
        optimized = self.neura("emit-ir", artifact).stdout
        self.assertEqual(optimized.count('local "$table"'), 1)
        self.assertEqual(optimized.count('local "$key"'), 1)
        wrong = self.write("wrong.nra", source.replace("Light.Green => Light.Yellow", "Light.Green => Light.Red"))
        self.assertIn("Traffic.Direct", self.neura("prove", wrong, status=1).stderr)

    def test_proof_of_an_algebraic_tag_and_effect_obligations(self):
        source = """\
let Mapping = module (
    .Idempotent
    export let normalize = func(value: int) -> int;
);
const Identity = module:Mapping (
    export const normalize = func(value: int) -> int => value;
    proof let normalize.Idempotent: {==};
);
let Scale = module (
    .[Total, NoAlloc, NoTrap]
    export let halve = func(value: int32) -> int32;
);
const Safe = module:Scale (
    export const halve = func(value: int32) -> int32 => value / 2;
);
"""
        provider = self.write("effects.nra", source)
        verdict = self.neura("prove", provider).stdout
        self.assertIn("PROVEN   Identity.normalize.Idempotent", verdict)
        artifact = self.emit(provider, "effects.nir", minor=25)
        self.assertEqual(self.neura("prove", artifact).stdout, verdict)
        missing = self.write("missing.nra", source.replace("proof let normalize.Idempotent: {==};", ""))
        self.assertIn("proof let normalize.Idempotent", self.neura("prove", missing, status=1).stderr)
        wrong = self.write("wrong.nra", source.replace("value / 2", "2 / value"))
        self.assertIn("cannot establish .NoTrap", self.neura("prove", wrong, status=1).stderr)

    def test_float_operations_and_bit_equality(self):
        source = """\
let IEEE = module (
    .Pure
    let times = func(value: float32) -> float32 => value * 2.0;
    let Twice = law (
        claim: { times(1.0) == 2.0 : float32 };
        claim: { 1.0 / 3.0 == 0.33333334 : float32 };
        claim: { 1.0 + 0.00000000001 == 1.0 : float32 };
        claim: { (-0.0f32).to_bits() == 2147483648 : uint32 };
        claim: { 0.0 / 0.0 == 0.0 / 0.0 : float32 };
    );
        | proof: decide;
    let BitIdentity = law (
        for value: float64;
        claim: { float64.from_bits(value.to_bits()) == value : float64 };
    );
        | proof: {==};
    .Tested(cases: 17)
    let Negations = law (
        for value: float16;
        claim: { -(-value) == value : float16 };
    );
);
"""
        provider = self.write("ieee.nra", source)
        verdict = self.neura("prove", provider).stdout
        self.assertIn("2 proven, 0 abstract", verdict)
        self.assertIn("PASS IEEE.Negations", self.neura("test", provider).stdout)
        artifact = self.emit(provider, "ieee.nir", minor=25)
        self.assertEqual(self.neura("prove", artifact).stdout, verdict)
        wrong = self.write("wrong.nra", source.replace("(-0.0f32)", "(0.0f32)"))
        self.assertIn("error[E1401]", self.neura("prove", wrong, status=1).stderr)

    def test_machine_values_and_trapping_outcomes(self):
        contents = """\
let Claims = module (
    let Fails = law (
        traps(ArithmeticError): 1 / 0;
    );
        | proof: {==};

    let SameOutcome = law (
        outcome: { 1 / 0 == 2147483647 + 1 : int32 };
    );
        | proof: {==};

    let Arithmetic = law (
        for value: int64;
        no_trap: value / 2;
    );
        | proof: {==};

    let Text = law (
        claim: { "é".byte_length == 2 : int };
    );
        | proof: {==};

    .Tested(cases: 16)
    let FloatIdentity = law (
        for value: float32;
        claim: { value == value : float32 };
    );
);
"""
        source = self.write("claims.nra", contents)
        artifact = self.emit(source, "claims.nir", minor=25)
        self.assertIn("4 proven", self.neura("prove", artifact).stdout)
        self.assertIn("PASS Claims.FloatIdentity", self.neura("test", source).stdout)
        # Propositional equality compares bits. Executable equality is
        # false on a NaN, even compared to itself.
        nan = self.write("nan.nra", contents.replace(
            "claim: { value == value : float32 };", "holds: value == value;"))
        self.assertIn(".Tested case 3", self.neura("test", nan, status=1).stdout)
        unsafe = self.write("overflow.nra", contents.replace("no_trap: value / 2;",
            "claim: { value + 1 == value + 1 : int64 };"))
        self.assertIn("error[E1411]", self.neura("prove", unsafe, status=1).stderr)

    def test_runtime_conditions_survive_import_and_every_normal_return(self):
        contract = self.write("conditions.nra", """\
export let Numbers = module (
    .Requires("value > 0")
    .Ensures("result >= value")
    export let next = func(value: int) -> int;
);
""")
        self.emit(contract, "conditions.nir", minor=25)
        contents = """\
import "conditions.nir".Numbers as numbers;
const Checked = module:numbers (
    export const next = func(value: int) -> int {
        if (value < 2) { return value; }
        return value + 1;
    };
);
""" + ENTRY.replace("return program.ExitCode.Ok;",
                    "last actual = Checked.next(2);\n        return program.ExitCode.Ok;")
        for operation, expected in ((contents, ""), (contents.replace("next(2)", "next(0)"), ".Requires"),
                                    (contents.replace("next(2)", "next(1)").replace("return value;", "return 0;"),
                                     ".Ensures"),
                                    (contents.replace("value + 1", "value - 1"), ".Ensures")):
            source = self.write("provider.nra", operation)
            for options in ((), ("--no-optimize",)):
                self.neura("build", *options, source, "-o", "app.nvr")
                ran = self.neura("run", "app.nvr", status=134 if expected else 0)
                if expected:
                    self.assertIn(expected + " failed in Checked.next", ran.stderr)
        invalid = self.write("invalid.nra", contract.read_text().replace("value > 0", "value"))
        self.assertIn("expected bool", self.neura("check", invalid, status=1).stderr)

    def test_reader_rechecks_certificate(self):
        source = self.write("usable.nra", ENTRY + """\
let Proofs = module (
    let Trivial = law (
        claim: { true == true : bool };
    );
        | proof: {==};
);
""")
        # The entry names a class or any type, which needs 1.21: the file is 1.24.
        marker = self.emit(source, "usable.nir")
        image_from_source = self.directory / "source.nvr"
        image_from_ir = self.directory / "artifact.nvr"
        self.neura("build", source, "-o", image_from_source)
        self.neura("build", marker, "-o", image_from_ir)
        self.assertEqual(image_from_source.read_bytes(), image_from_ir.read_bytes())

        # A leaf reflexivity certificate has a 1-byte kind, a span, and
        # six u32 fields including the three empty vector counts.
        raw = bytearray(marker.read_bytes())
        proof_start = len(raw) - (1 + 36 + 6 * 4)
        self.assertEqual(raw[proof_start], 2)
        raw[proof_start] = 3  # Empty Block, which cannot discharge the goal.
        damaged = self.directory / "damaged.nir"
        damaged.write_bytes(raw)
        error = self.neura("build", "--error-format=short", damaged, "-o", "damaged.nvr", status=1).stderr
        self.assertIn("error[E1403]", error)

        raw[6] = 15
        wrong_version = self.directory / "wrong-version.nir"
        wrong_version.write_bytes(raw)
        self.assertIn("invalid symbol kind tag", self.neura("prove", wrong_version, status=1).stderr)

    def test_laws_erase_without_changing_image(self):
        source = self.write("app.nra", ENTRY)
        first = self.directory / "before.nvr"
        second = self.directory / "after.nvr"
        self.neura("build", source, "-o", first)
        source.write_text(ENTRY + """\
let Logic = module (
    let BooleanReflexivity = law (
        for flag: bool;
        claim: { flag == flag : bool };
    );
        | proof: {==};
);
""", encoding="utf-8")
        self.neura("build", source, "-o", second)
        self.assertEqual(first.read_bytes(), second.read_bytes())

    def test_executable_module_cannot_leave_its_own_law_abstract(self):
        source = self.write("entry.nra", ENTRY.replace(
            "    export let main",
            "    let Obligation = law (holds: true;);\n    export let main",
        ))
        failure = self.neura("build", "--error-format=short", source, "-o", "failed.nvr", status=1)
        self.assertIn("entry.nra:4:5: error[E1403]", failure.stderr)
        self.assertIn("App.Obligation", failure.stderr)

    def test_fuel_has_source_span_and_budget(self):
        source = self.write("fuel.nra", """\
let Logic = module (
    let Reflexive = law (
        claim: { true == true : bool };
    );
        | proof: {==};
);
""")
        self.assertIn("PROVEN   Logic.Reflexive", self.neura("prove", source).stdout)
        limited = self.neura("prove", "--proof-fuel", "1", "--error-format=json", source, status=1)
        diagnostic = next(json.loads(line) for line in limited.stderr.splitlines() if line.startswith("{"))
        self.assertEqual(diagnostic["code"], "E1415")
        self.assertIn("budget 1", diagnostic["message"])
        self.assertIn("fuel.nra:3:18:", self.neura(
            "prove", "--proof-fuel", "1", "--error-format=short", source, status=1,
        ).stderr)

    def test_law_reference_as_proposition(self):
        source = self.write("references.nra", """\
let Logic = module (
    let Alias = law (
        for flag: bool;
        claim: Reflexive(flag);
    );
        | proof: Reflexive(flag);

    let Reflexive = law (
        for flag: bool;
        claim: { flag == flag : bool };
    );
        | proof: {==};
);
""")
        checked = self.neura("prove", source)
        self.assertIn("PROVEN   Logic.Alias", checked.stdout)

    def test_independent_verdict_rechecks_inherited_calls(self):
        # Inheritance reuses the base record. A normalized shift is fine
        # for the main kernel but outside the second checker's fragment.
        source = self.write("inherited.nra", """
let Base = module (
    .Pure
    export let same = func(value: bool) -> bool => value;
    export let Identity = law (
        for value: bool;
        claim: { same(value) == value : bool };
    );
        | proof: {==};
);
const Derived = module:Base (
    .Pure
    export override const same = func(value: bool) -> bool => ((1 << 1) == 2) && value;
);
""")
        artifact = self.directory / "inherited.nir"
        self.neura("emit-ir", source, "-o", artifact)
        for path in (source, artifact):
            self.neura("prove", path)
            failure = self.neura("prove", "--verdict", "--error-format=json", path, status=1)
            self.assertEqual(json.loads(failure.stdout), {
                "status": "failed", "code": "E1419", "law": "Derived.Identity",
            })

    def test_independent_verdict_compares_integer_values_and_string_bytes(self):
        source = self.write("literals.nra", """\
let Literals = module (
    .Pure
    const is_zero = func(value: int32) -> bool => value == -0;

    .Pure
    const classify = func(value: int32) -> int32 => match (value) {
        -0 => 01,
        04 => 02,
        _ => 03,
    };

    let Zero = law (holds: is_zero(0););
        | proof: {==};
    let Padded = law (claim: { 04 == 4 : int32 };);
        | proof: {==};
    let Wide = law (claim: { 018446744073709551615 == 18446744073709551615 : uint64 };);
        | proof: {==};
    let Spelling = law (holds: "04" != "4";);
        | proof: {==};
    let Classification = law (
        holds: classify(0) == 1 && classify(4) == 2 && classify(5) == 3;
    );
        | proof: {==};
);
""")
        artifact = self.emit(source, "literals.nir", minor=25)
        for path in (source, artifact):
            report = json.loads(self.neura("prove", "--verdict", "--error-format=json", path).stdout)
            self.assertEqual(report["independently_verified"], 5)

    def test_independent_verdict(self):
        source = self.write("proved.nra", PROVED + ENTRY)
        artifact = self.directory / "proved.nir"
        self.neura("emit-ir", source, "-o", artifact)
        for path in (source, artifact, EXAMPLES / "boolean.nra", EXAMPLES / "traffic.nra"):
            report = json.loads(self.neura("prove", "--verdict", "--error-format=json", path).stdout)
            self.assertEqual(report["independently_verified"], 1)
        generic = self.neura("prove", "--verdict", EXAMPLES / "generic.nra")
        self.assertIn("Independently verified 3", generic.stdout)
        self.neura("build", "--verdict", artifact, "-o", self.directory / "proved.nvr")
        unsupported = self.write("unsupported.nra", """
let M = module (
    let Trap = law (traps(ArithmeticError): 1 / 0;);
        | proof: {==};
);
""" + ENTRY)
        self.neura("prove", unsupported)
        result = self.neura("prove", "--verdict", "--error-format=json", unsupported, status=1)
        self.assertEqual(json.loads(result.stdout)["code"], "E1419")
        image = self.directory / "unverified.nvr"
        self.assertIn("E1419", self.neura("build", "--verdict", unsupported, "-o", image, status=1).stderr)
        self.assertFalse(image.exists())


if __name__ == "__main__":
    unittest.main()
