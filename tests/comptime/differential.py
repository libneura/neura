"""Compile-time results agree with run time over boundary values (Comptime.md, Phase 2).

Each case is one `.Pure` function. The same call is evaluated once as a
`comptime` binding and once by the built image, optimized and unoptimized,
and the printed texts must be identical. A trapping case must fail the build
with E1502 whose message carries the run-time trap's message.
"""
from pathlib import Path
import re
import subprocess
import sys
import tempfile

neura = Path(sys.argv[1]).resolve()

DECLARATIONS = """import Std.Io.Console as console;
import Std.Program as program;
import Std.Digest.Sha256 as sha;
const Shape = enum (Dot, Circle(float64), Rect(int, int), Named { label: string, size: int });
const Point = record (x: int, y: int);
const Tagged = record (name: string, mark: char, at: (int, bool));
.Pure
const digest = func(t: string) -> string {
    let bytes: List<uint8> = new;
    for (let i in 0 .. t.byte_length) { bytes.append(t.byte_at(i)); }
    let out = sha.of(bytes);
    return $"{out.length} {out[0]} {out[1]} {out[31]}";
};
"""

# (parameters, arguments, expression): every expression is a string.
CASES = [
    # Integer boundaries, exact division and remainder, bitwise operations.
    ("a: int8, b: int8", "127, -128", '$"{a} {b} {a + b} {b + 1} {a - 127}"'),
    ("a: uint8, b: uint8", "255, 0", '$"{a} {b} {a - 1} {~a} {a & 15} {a | 128} {a ^ 170}"'),
    ("a: int32, b: int32", "-7, 2", '$"{a / b} {a % b} {7 % (-b)} {a / (-b)} {(-a) % b}"'),
    ("a: int32, b: int32", "-2147483648, -1", '$"{a % b} {a * -b} {a - 0}"'),
    ("a: int32, b: int32", "-2147483648, 2147483647", '$"{a} {b} {a / 1} {b / -1} {a % 2} {a + b}"'),
    ("a: int64, b: int64", "-9223372036854775808, 9223372036854775807", '$"{a} {b} {a / 2} {b % 10} {~a}"'),
    ("a: uint64", "18446744073709551615", '$"{a} {a / 3} {a % 7} {a >> 63} {a << 63}"'),
    # Shifts at the width edge: a count below the width is defined.
    ("a: int32, n: int32", "-2147483648, 31", '$"{a >> n} {1 << n} {(-1) >> n} {a >> 0}"'),
    ("a: int8, n: uint8", "-128, 7", '$"{a >> n} {(1 as int8) << n} {a << 0}"'),
    # Integer and float conversions, including negative zero, NaN and infinity.
    ("a: int64", "9223372036854775807", '$"{a as float64} {a as float32} {(-a) as float64}"'),
    ("x: float64", "2.9", '$"{x as int32} {(-x) as int32} {x as uint8} {(0.0 - x) as int64}"'),
    ("x: float64, y: float64", "0.0, -0.0", '$"{x} {y} {x == y} {x / 1.0} {1.0 / y} {1.0 / x} {y as int32}"'),
    ("x: float64", "0.0 / 0.0", '$"{x} {x == x} {x != x} {x < 1.0} {x > 1.0} {x as float32}"'),
    ("x: float64, y: float64", "0.1, 0.2", '$"{x + y} {x * y} {x - y} {x / y} {(x + y) == 0.3} {y < x}"'),
    ("x: float32, y: float32", "0.1, 0.2", '$"{x + y} {x * y} {x / y} {(x as float64)} {(x as float16)}"'),
    ("x: float64", "1e308", '$"{x * 10.0} {(-x) * 10.0} {x / 1e-10} {(x * 10.0) - (x * 10.0)}"'),
    ("x: float64", "5e-324", '$"{x} {x / 2.0} {x * 2.0} {-x}"'),
    # Characters: code points at the edges of the surrogate range.
    ("a: uint32, b: uint32", "55295, 57344", '$"{(a as char) as uint32} {(b as char) as uint32} {65 as char}"'),
    ("c: char", "'é'", '$"{c} {c as uint32} {(c as uint32 + 1) as char} {1114111 as char as uint32}"'),
    # Text of strings, chars and aggregates.
    ("s: string, c: char", '"ab", \'z\'', '$"{s}{c} {s.byte_length} {(s, c)} {[c, c]} {(1,)}"'),
    ("a: int, b: int", "1, -2", '$"{[a, b, a + b]} {(a, (b, true))} {(a, b) == (1, -2)} {[a].equals([b])} {[a, b].equals([1, -2])}"'),
    # Enums with payloads, records and optionals: text and equality.
    ("a: int, b: int", "1, 2",
     '$"{Shape.Rect(a, b)} {Shape.Rect(a, b) == Shape.Rect(1, 2)} {Shape.Rect(a, b) == Shape.Rect(b, a)} '
     '{Shape.Dot == Shape.Dot} {Shape.Named { label: \"n\", size: a }} {Shape.Circle(0.5)}"'),
    ("a: int, b: int", "3, 4",
     '$"{Point(a, b)} {Point(a, b) == Point(3, 4)} {Point(a, b) != Point(4, 3)} {Tagged(\"t\", \'q\', (a, false))}"'),
    ("x: float64", "0.0 / 0.0", '$"{Shape.Circle(x) == Shape.Circle(x)} {(x, 1) == (x, 1)} {[x].equals([x])}"'),
    ("a: int?, b: int?", "nil, 5", '$"{a} {b} {a == nil} {b == 5}"'),
    # Kernels (docs/runtime/Kernels.md) run at compile time: a text result
    # (neura.integer.format_i64, neura.text.ascii_lower), a scalar result
    # (neura.text.compare) and a byte-list result (neura.digest.sha256).
    ("v: int64", "-255", '$"{v.to_string_radix(16)} {v.to_string_radix(2)} {(v * v).to_string_radix(36)}"'),
    ("a: string, b: string", '"ABC", "abd"', '$"{a.compare_to_ignore_ascii_case(b)} {a.compare_to(b)} {b.compare_to(b)}"'),
    ("t: string", '"abc"', "digest(t)"),
]

# (parameters, arguments, expression)
TRAPS = [
    ("a: int8, b: int8", "127, 1", "a + b"),
    ("a: int32, b: int32", "-2147483648, -1", "a / b"),
    ("a: int32, b: int32", "1, 0", "a / b"),
    ("a: uint32, b: uint32", "0, 1", "a - b"),
    ("a: int32, n: int32", "1, 32", "a << n"),
    ("a: int32, n: int32", "1, -1", "a >> n"),
    ("x: float64", "0.0 / 0.0", "x as int32"),
    ("x: float64", "1e10", "x as int32"),
    ("x: float64", "-1.0", "x as uint8"),
    ("a: uint32", "55296", "a as char"),
    ("a: uint32", "1114112", "a as char"),
    ("a: int, i: int", "1, 3", "[a, a][i]"),
    ("a: int, i: int", "1, -1", "[a, a][i]"),
    ("s: string", '"boom"', "trap_with_message(s)"),
    # A kernel's trap: a radix outside 2 through 36.
    ("v: int64", "5", "v.to_string_radix(1)"),
]


def run(*args, success=True):
    result = subprocess.run([neura, *args], text=True, capture_output=True, timeout=300)
    assert (result.returncode == 0) == success, (args, result.stdout, result.stderr)
    return result


def main_module(body):
    return """let Main = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
%s
        return program.ExitCode.Ok;
    };
);
""" % body


with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)
    source = DECLARATIONS
    printed = []
    for i, (parameters, arguments, expression) in enumerate(CASES):
        source += f".Pure\nconst case{i} = func({parameters}) -> string => {expression};\n"
        source += f"comptime Value{i} = case{i}({arguments});\n"
        printed.append(f'        console.print_line($"{i} {{Value{i}}}");')
        printed.append(f'        console.print_line($"{i} {{case{i}({arguments})}}");')
    path = root / "cases.nra"
    path.write_text(source + main_module("\n".join(printed)), encoding="utf-8")
    image = root / "cases.nvr"
    for flags in [(), ("--no-optimize",)]:
        run("build", path, "-o", image, *flags)
        lines = run("run", image).stdout.splitlines()
        assert len(lines) == 2 * len(CASES), lines
        for i in range(len(CASES)):
            compiled, executed = lines[2 * i], lines[2 * i + 1]
            assert compiled == executed, (flags, CASES[i], compiled, executed)

    for parameters, arguments, expression in TRAPS:
        result_type = "void" if expression.startswith("trap_with_message") else None
        declaration = (f".Pure\nconst fail = func({parameters}) {{ {expression}; }};\n" if result_type else
                       f".Pure\nconst fail = func({parameters}) -> string => $\"{{{expression}}}\";\n")
        call = f"fail({arguments})"
        executable = root / "trap.nra"
        executable.write_text(DECLARATIONS + declaration + main_module(
            f"        {call};" if result_type else f"        console.print_line({call});"), encoding="utf-8")
        trap = root / "trap.nvr"
        run("build", executable, "-o", trap, "--no-optimize")
        failure = run("run", trap, success=False).stderr
        message = re.search(r"trap: (.*?)(?: in function \d+|$)", failure, re.M)
        assert message, failure
        compile_time = root / "compile.nra"
        compile_time.write_text(DECLARATIONS + declaration + (f"comptime {call};\n" if result_type else
                                f"comptime Probe = {call};\n"), encoding="utf-8")
        error = run("check", compile_time, success=False).stderr
        assert "E1502" in error and message.group(1) in error, (expression, message.group(1), error)
