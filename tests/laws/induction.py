#!/usr/bin/env python3
"""Check induction, including certificate replay and failed progress, through the SDK."""

import json
from pathlib import Path
import subprocess
import sys
import tempfile

NEURA = Path(sys.argv[1]).resolve()
HERE = Path(__file__).resolve().parent
EXAMPLE = (HERE.parents[1] / "examples/laws/induction.nra").read_text(encoding="utf-8")
LEX = (HERE / "induction.nra").read_text(encoding="utf-8")
MUTUAL = (HERE / "mutual.nra").read_text(encoding="utf-8")
APP = """import Std.Io.Console as console;
import Std.Program as program;
""" + EXAMPLE + """
let Main = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        console.print_line(Countdown.drain(12).to_string());
        console.print_line(Countdown.flip_twice(0, false).to_string());
        console.print_line(Countdown.flip_twice(9, true).to_string());
        return program.ExitCode.Ok;
    };
);
"""


def invoke(*args, error=None):
    run = subprocess.run([NEURA, *args], text=True, capture_output=True, timeout=60)
    if error:
        assert run.returncode == 1 and error in run.stderr, (args, run.stdout, run.stderr)
    else:
        assert run.returncode == 0, (args, run.stdout, run.stderr)
    return run.stdout


def main():
    with tempfile.TemporaryDirectory(prefix="neura-induction-") as tmp:
        source = Path(tmp) / "induction.nra"
        nir = source.with_suffix(".nir")

        def verify(program):
            source.write_text(program, encoding="utf-8")
            verdict = json.loads(invoke("prove", "--error-format=json", source))
            assert verdict["proven"] == 2, verdict
            invoke("emit-ir", source, "-o", nir)
            assert json.loads(invoke("prove", "--error-format=json", nir)) == verdict

        def reject(program, before, after, code):
            assert before in program
            source.write_text(program.replace(before, after, 1), encoding="utf-8")
            invoke("prove", source, error=code)

        verify(EXAMPLE)
        for path in (source, nir):
            invoke("prove", "--verdict", path)
        # A nonzero signed value can be the minimum representable integer.
        # The recursive branch needs an actual positive lower bound.
        signed = EXAMPLE.replace("uint32", "int64", 4)
        verify(signed.replace("n == 0", "n <= 0"))
        reject(EXAMPLE, "func(n: uint32) -> uint32", "func(n: int64) -> int64", "E1409")
        source.write_text(signed, encoding="utf-8")
        invoke("prove", source, error="E1411")
        verify(LEX)
        verify(MUTUAL)
        invoke("prove", "--verdict", nir, error="E1419")
        reject(MUTUAL, "Second(n - 1)", "Second(n)", "E1414")
        # Reusing a law after its first successful application must still
        # check strict progress at the new call site, even on a cache hit.
        reject(MUTUAL, "Second(n - 1)", "have smaller: second(n - 1) = Second(n - 1); Second(n)", "E1414")
        verify(LEX.replace("measure: outer, inner", "measure: (outer, inner)"))
        reject(LEX, "measure: outer, inner", "measure: inner, outer", "E1413")
        reject(LEX, "Completes(!flag, tail)", "Completes(!flag, remaining)", "E1413")
        reject(EXAMPLE, "ReachesZero(n - 1)", "ReachesZero(n)", "E1413")
        reject(EXAMPLE, "measure: n;", "measure: n; measure: n;", "E1409")
        reject(EXAMPLE, "measure: n;", "measure: true;", "E1409")
        reject(EXAMPLE, "n == 0) 0 else", "n == 1) 0 else", "E1411")
        reject(EXAMPLE, "left -= 1;", "left -= 0;", "E1413")
        reject(EXAMPLE, "left -= 1;", "if (flag) { left -= 1; }", "E1413")
        reject(EXAMPLE, "left -= 1;", "break;", "E1413")
        reject(EXAMPLE, "variant(left): left;", "variant(left): n;", "E1413")
        reject(EXAMPLE, "let current = flag;", "let current = !flag;", "E1401")
        reject(EXAMPLE, "current = !current;", "current = current;", "E1409")
        reject(EXAMPLE, "return current;", "return !current;", "E1409")
        reject(EXAMPLE, "invariant(current):", "invariant(missing):", "E1409")
        reject(EXAMPLE, "entry: {==};", "step: {==};", "E02")

        # A for latch is part of the inductive step. A do loop must also
        # validate its first iteration, which has no guard.
        counted = EXAMPLE.replace("        let left = n;\n", "").replace(
            "while (left != 0)", "for (let left: uint32 = 0; left < n; left += 1)").replace(
            "            left -= 1;\n", "").replace("variant(left): left;", "variant(left): n - left;")
        verify(counted)
        reject(counted, "left < n", "left <= n", "E1411")
        post_test = EXAMPLE.replace("while (left != 0)", "do").replace(
            "left -= 1;\n        }", "left = left / 2;\n        } while (left != 0);")
        verify(post_test)
        reject(post_test, "left = left / 2;", "left -= 1;", "E1411")

        # Change only the proof's stored multiplier from 1 to 0. The claim
        # itself still holds, but this certificate has lost its descent.
        verify(EXAMPLE.replace("measure: n;", "measure: n * 1;"))
        data = nir.read_bytes()
        field = (1).to_bytes(4, "little")
        position = data.index(field + b"1", data.index(field + b"*")) + 4
        nir.write_bytes(data[:position] + b"0" + data[position + 1:])
        invoke("prove", nir, error="E1413")

        source.write_text(APP, encoding="utf-8")
        image = source.with_suffix(".nvr")
        for flags in ([], ["--no-optimize"]):
            invoke("build", *flags, source, "-o", image)
            assert invoke("run", "--tier=0", image) == "0\nfalse\ntrue\n"
    print("Checked structural, integer and loop induction on source and serialized certificates")


if __name__ == "__main__":
    main()
