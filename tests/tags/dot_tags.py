#!/usr/bin/env python3
"""Check dot tags end to end, and the retired '#' sigil (E0272) and its fix."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

NEURA = Path(sys.argv.pop(1)).resolve()
FIXTURES = Path(__file__).resolve().parent
TIMEOUT = 120 * int(os.environ.get("NEURA_TEST_TIMEOUT_SCALE", "1"))


class DotTagTests(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory(prefix="dot-tags-", dir=Path.cwd())
        self.addCleanup(scratch.cleanup)
        self.work = Path(scratch.name)
        self.source = self.work / "program.nra"

    def neura(self, *arguments):
        return subprocess.run(
            [str(NEURA), *arguments], cwd=self.work, capture_output=True, timeout=TIMEOUT,
        )

    def require_success(self, *arguments):
        result = self.neura(*arguments)
        self.assertEqual(result.returncode, 0, result.stderr.decode("utf-8"))
        return result.stdout

    def observe(self, spelling):
        # Keep the same name, location and byte widths, including for the source map.
        self.source.write_bytes((FIXTURES / f"{spelling}-tags.nra").read_bytes())
        self.require_success("check", "program.nra", "--error-format=short")
        ir = self.require_success("emit-ir", "program.nra")
        plain_ir = self.require_success("emit-ir", "--no-optimize", "program.nra")
        self.require_success("build", "program.nra", "-o", "program.nvr")
        image = (self.work / "program.nvr").read_bytes()
        docs = self.require_success("docs", "program.nra")
        self.assertEqual(self.require_success(
            "run", "--runtime=off", "--tier=0", "--gpu=off", "program.nvr",
        ).splitlines(), [b"15"])
        return {"IR": ir, "unoptimized IR": plain_ir, "image": image, "docs": docs}

    def test_dot_tags_build_run_and_document(self):
        docs = self.observe("dot")["docs"]
        symbols = json.loads(docs)["files"][0]["symbols"]
        metrics = next(symbol for symbol in symbols if symbol["name"] == "Metrics")
        self.assertEqual(metrics["documentation"]["text"], "Reads the elapsed time with calibration.")
        self.assertEqual([tag["name"] for tag in metrics["tags"]], ["Since", "Stable", "Example"])
        self.assertNotIn("internal_count", [symbol["name"] for symbol in symbols])

    def test_hash_sigils_are_reported_and_fixed_to_the_dot_spelling(self):
        # The fixtures differ from dot-tags.nra only in sigils, so the fix
        # turns each into it byte for byte.
        dot = (FIXTURES / "dot-tags.nra").read_bytes()
        for spelling in ("hash", "mixed"):
            with self.subTest(spelling=spelling):
                source = (FIXTURES / f"{spelling}-tags.nra").read_bytes()
                self.source.write_bytes(source)
                result = self.neura("check", "program.nra", "--error-format=short")
                self.assertNotEqual(result.returncode, 0)
                reported = [line for line in result.stderr.splitlines() if b"error[" in line]
                self.assertEqual(len(reported), source.count(b"#"), result.stderr.decode("utf-8"))
                self.assertTrue(all(b"error[E0272]" in line for line in reported))
                self.require_success("check", "--fix", "--fix-only=E0272", "program.nra")
                self.assertEqual(self.source.read_bytes(), dot)

    def test_retired_modifier_tag_fix_keeps_the_documentation(self):
        # A comment after '.Sealed' or '.Synchronized' must not end up between
        # the documentation and the declaration once E0294's fix applies.
        self.source.write_text(
            "/// The shape of every figure.\n"
            ".Sealed // only this file extends it\n"
            "let Shape = class (\n    export let f = func -> int => 1;\n);\n"
            "/// A counter.\n"
            ".Synchronized\n"
            "// guarded\n"
            "let Counter = class (\n    export let f = func -> int => 1;\n);\n",
            encoding="utf-8",
        )
        self.require_success("check", "--fix", "--fix-only=E0294", "program.nra")
        self.require_success("check", "program.nra")
        symbols = json.loads(self.require_success("docs", "program.nra"))["files"][0]["symbols"]
        documented = {symbol["name"]: symbol.get("documentation", {}).get("text") for symbol in symbols}
        self.assertEqual(documented["Shape"], "The shape of every figure.")
        self.assertEqual(documented["Counter"], "A counter.")

    def test_tag_fixtures_are_formatted(self):
        self.require_success("fmt", "--check", str(FIXTURES / "dot-tags.nra"))
        self.assertNotEqual(self.neura("fmt", "--check", str(FIXTURES / "hash-tags.nra")).returncode, 0)

    def diagnostic(self, source, code, line, column, length):
        self.source.write_bytes(source.encode("utf-8"))
        short = self.neura("check", "program.nra", "--error-format=short")
        self.assertNotEqual(short.returncode, 0)
        # Errors print in source order, so a retired form written before the
        # error under test can print first: find the error by its code.
        expected = f"program.nra:{line}:{column}: error[{code}]:".encode("utf-8")
        self.assertTrue(any(expected in entry for entry in short.stderr.splitlines()), short.stderr)
        # Short form identifies the primary span's start. Verify the width too.
        details = self.neura("check", "program.nra", "--error-format=json")
        error = next(entry for entry in map(json.loads, details.stderr.splitlines()) if entry["code"] == code)
        self.assertEqual(error["code"], code)
        primary = next(span for span in error["spans"] if span["primary"])
        self.assertEqual((primary["line"], primary["column"], primary["length"]),
                         (line, column, length))
        return short.stderr

    def test_hash_is_reported_before_the_error_the_dot_spelling_gives(self):
        cases = (
            ("@Depricated\nlet value = 1;\n", "E0900", 1, 2, 10),
            ("const read = func(@Pure value: int) -> int => value;\n", "E0901", 1, 20, 4),
            ("@[Since(version: )]\nlet value = 1;\n", "E0910", 1, 18, 1),
            ("@[]\nlet value = 1;\n", "E0910", 1, 3, 1),
            ("const count = func() {\n    @Note(\"Loop\")\n    while (false) {}\n};\n", "E0909", 3, 5, 5),
            ("@Note(\"Destructure\")\nlet (value, status) = (1, true);\n", "E0909", 2, 1, 3),
            ("@Note(\"Discard\")\nlet _ = 1;\n", "E0909", 1, 1, 16),
        )
        for source, *location in cases:
            with self.subTest(source=source):
                self.diagnostic(source.replace("@", "."), *location)
                before = source[:source.index("@")]
                line = before.count("\n") + 1
                column = len(before) - (before.rfind("\n") + 1) + 1
                self.diagnostic(source.replace("@", "#"), "E0272", line, column, 1)

    def test_hash_outside_a_tag_is_reported_without_a_fix(self):
        self.diagnostic("let value = 1 # 2;\n", "E0272", 1, 15, 1)
        self.diagnostic("let value = #;\n", "E0272", 1, 13, 1)
        result = self.neura("check", "--fix", "--dry-run", "program.nra")
        self.assertNotIn(b"edit ", result.stdout)
        # Inside an interpolation hole, an HTML hole and an @if condition.
        self.diagnostic('const f = func() -> string => $"{1 # 2}";\n', "E0272", 1, 36, 1)
        self.diagnostic("let page = html() { <p>{ 1 # 2 }</p> };\n", "E0272", 1, 28, 1)
        self.diagnostic("let page = html() { @if (1 # 2) { <p>x</p> } };\n", "E0272", 1, 28, 1)
        # A '#' that begins a tag leaves the error that stopped there.
        self.diagnostic("let page = html() { @if (# ready) { <p>x</p> } };\n", "E0249", 1, 21, 6)

    def test_hash_before_no_tag_name_has_no_fix(self):
        # '# (' is E0272 without a fix, then the tag's own error: a fix to
        # '.' would turn it into E0271, a different malformed tag.
        self.diagnostic("# (Deprecated)\nlet value = 1;\n", "E0272", 1, 1, 1)
        result = self.neura("check", "--fix", "--dry-run", "program.nra")
        self.assertNotIn(b"edit ", result.stdout)
        self.assertIn(b"E0910", self.neura("check", "program.nra").stderr)

    def test_hash_under_typeof_is_reported_once(self):
        # typeof reads its operand as a type first, speculatively.
        self.source.write_text('let t = typeof(func(#Note("x") v: int32) -> int32 => v);\n')
        result = self.neura("check", "program.nra", "--error-format=short")
        self.assertEqual(result.stderr.count(b"error[E0272]"), 1, result.stderr.decode("utf-8"))

    def test_hash_in_a_hole_under_typeof_is_reported_once(self):
        self.source.write_text('let t = typeof($"{(func(#Note("x") v: int32) -> int32 => v)(1)}");\n')
        result = self.neura("check", "program.nra", "--error-format=short")
        self.assertEqual(result.stderr.count(b"error[E0272]"), 1, result.stderr.decode("utf-8"))

    def test_hash_read_only_by_an_abandoned_reading_is_not_reported(self):
        # `a < class (...) >` reads as type arguments only when '(' follows;
        # the reading reaches the sigil (the first program shows it), and
        # when it is abandoned for the comparison, which stops at 'class',
        # what it recorded goes with it.
        kept = "const a = func<T>() -> int32 => 1;\nlet v = a < class ( #Note let x: int32 = 1; ) >();\n"
        self.diagnostic(kept, "E0272", 2, 21, 1)
        abandoned = "let a = 1;\nlet c = 2;\nlet v = a < class ( #Note let x = 1; ) > c;\n"
        self.source.write_text(abandoned)
        result = self.neura("check", "program.nra", "--error-format=short")
        self.assertNotIn(b"E0272", result.stderr)
        self.assertIn(b"program.nra:3:13: error[E0204]", result.stderr)

    def test_hash_in_an_interpolation_is_reported_and_fixed(self):
        source = 'const f = func() -> string => $"{(func(#Note("x") v: int32) -> int32 => v)(3)}";\n'
        self.diagnostic(source, "E0272", 1, 40, 1)
        self.require_success("check", "--fix", "--fix-only=E0272", "program.nra")
        self.assertEqual(self.source.read_text(), source.replace("#Note", ".Note"))

    def test_hash_in_html_and_css_is_not_a_tag(self):
        self.source.write_text('let page = html() {\n    <p id="top">&#38; done</p>\n};\n'
                               'const sheet = css { #top { color: red; } };\n')
        self.require_success("check", "program.nra")

    def test_dot_opener_needs_a_name_or_a_group(self):
        self.diagnostic(".\nlet value = 1;\n", "E0271", 1, 1, 1)

    def test_dot_tag_cannot_start_an_expression(self):
        self.diagnostic("let value = .Note;\n", "E0204", 1, 13, 1)


if __name__ == "__main__":
    unittest.main()
