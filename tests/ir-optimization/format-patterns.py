"""Write a Neura program of constant format patterns to stdout.

tests/ir-optimization/cli.cmake builds the program with and without
optimization and compares the runs: the format-fields pass writes most of
these fields without the general formatter, which the unoptimized build
uses for all of them. First come the options of each kind of value, one set
of options for several values, and then patterns of mixed fields drawn from
a fixed seed, so every run tests the same program. An argument selects one
case. The cases are dealt out to PARTS programs, because a build's time
grows faster than the program.

usage: format-patterns.py SEED MIXED_CASES PART PARTS
"""

import random
import sys

INTEGERS = {f"{sign}int{bits}": (0 if sign else -(1 << (bits - 1)), (1 << (bits if sign else bits - 1)) - 1)
            for sign in ("", "u") for bits in (8, 16, 32, 64)}
FLOATS = ["float64", "float32", "float16", "bfloat16"]
FLOAT_VALUES = ["0.0", "-0.0", "1.0", "-1.5", "0.125", "2.5", "3.14159", "1234.5678", "-99.995", "1e10", "0.0001",
                "Nan", "Inf", "-Inf", "65504.0", "9.5", "-0.4", "1e-7"]
TEXTS = ["", "a", "alpha", "h\u00e9llo", "\u65e5\u672c\u8a9e", "\U0001f642x", "\\\"q\\\"\\\\\\t\\n",
         "a much longer text than any of the widths, more than thirty-two bytes", "\u00e9" * 24]
LITERALS = ["", "|", " ", "\u00e9", "{{", "}}", "a longer literal ", "0", ": ", "\u65e5"]
FILLS = [" ", "0", "*", "-", ".", "x", "<", "\u00e9", "\u65e5"]
WIDTHS = [1, 2, 3, 4, 5, 8, 9, 10, 12, 16, 17, 20, 31, 32, 33, 40, 65, 200]


def specification(draw, kind):
    text = ""
    number = kind in INTEGERS or kind in FLOATS
    if draw.random() < 0.45:
        text += (draw.choice(FILLS) if draw.random() < 0.6 else "") + draw.choice("<>^")
    if number:
        text += draw.choice("+- ") if draw.random() < 0.3 else ""
        text += "#" if draw.random() < 0.2 else ""
        text += "0" if draw.random() < 0.3 else ""
    if draw.random() < 0.75:
        text += str(draw.choice(WIDTHS))
    if kind in FLOATS:
        if draw.random() < 0.7:
            text += "." + str(draw.choice([0, 1, 2, 2, 2, 3, 6, 10, 20, 60]))
        return text + draw.choice(["f", "f", "f", "F", "", "", "e", "E", "g", "G", "a"])
    if kind in INTEGERS:
        return text + draw.choice(["", "", "d", "x", "X", "b", "B", "o"])
    if kind == "bool":
        return text + draw.choice(["", "", "s", "d", "x"])
    if draw.random() < 0.35:
        text += "." + str(draw.choice([0, 1, 2, 3, 5, 40]))
    return text + draw.choice(["", "", "s", "?"])


def integer(draw, kind):
    low, high = INTEGERS[kind]
    value = draw.choice([low, high, 0, 1, 9, 10, high // 2, max(low, -1), max(low, -10), draw.randint(low, high),
                         draw.randint(max(low, -1000), min(high, 1000))])
    return f"{value + 1} - 1" if value in (-(1 << 31), -(1 << 63)) else str(value)


def declaration(draw, name, kind):
    def text():
        return f'same("{draw.choice(TEXTS)}")'

    if kind == "string":
        return f"last {name}: string = {text()};"
    if kind == "object":
        return f"last {name}: Item = new({text()});"
    if kind == "optional":
        return f"last {name}: Item? = " + (f"new Item({text()})" if draw.random() < 0.6 else "nil") + ";"
    if kind == "bool":
        return f"last {name} = turn >= 0 && {draw.choice(['true', 'false'])};"
    if kind in FLOATS:
        return f"last {name}: {kind} = number({draw.choice(FLOAT_VALUES)}) as {kind};"
    return f"last {name}: {kind} = {integer(draw, kind)};"


def systematic():
    """Each set of options with the values it could write wrongly: (kind, values, options)."""
    signs = ["", "+", " ", "-"]
    for kind, values in (("int64", ["-9223372036854775807 - 1", "-1", "0", "4096"]),
                         ("int8", ["-128", "-1", "0", "127"]),
                         ("uint64", ["0", "7", "18446744073709551615"])):
        for presentation in ("", "x", "X", "b", "B", "o"):
            for number, sign in enumerate(signs):
                for flags in ("", "#", "0", "#0") if presentation not in ("", "o") else ("", "0"):
                    # The other widths leave no gap, or one of a single place.
                    width = ["22", "3", "70", "5"][(number + len(flags)) % 4]
                    yield kind, values, sign + flags + width + presentation
        for align in ("<", "^", "*>", "<<", ">^", "0<", " >"):
            yield kind, values, align + "012"
            yield kind, values, align + "+7x"
    for kind in FLOATS:
        values = [f"number({value}) as {kind}" for value in ("Nan", "Inf", "-Inf", "-0.0", "1.5", "-12.375", "2e25")]
        for presentation in ("", ".2f", ".0f", ".1F", "f", ".2", ".0e", "E", "g", ".0G"):
            for sign in signs:
                for flags in ("12", "012", ""):
                    yield kind, values, sign + flags + presentation
            yield kind, values, "*^+11" + presentation
            yield kind, values, "<011" + presentation
            yield kind, values, "#" + presentation
            yield kind, values, "+#015" + presentation
    texts = [f'same("{text}")' for text in ("", "a", "h\u00e9llo", "\u65e5\u672c\u8a9e\u65e5\u672c", "\\\"\\n")]
    for align in ("", "<", ">", "^", "*<", "*>", "*^", "^^", "\u00e9>"):
        for options in ("6", "7", "40", "6.3", ".2", ".0", "9?", "8.1s"):
            yield "string", texts, align + options
        yield "bool", ["turn >= 0", "turn < 0"], align + "8"
        yield "bool", ["turn >= 0", "turn < 0"], align + "7.2s"


def systematic_case(index, kind, values, options):
    lines = "".join(f"        last v{place}: {kind} = {value};\n" for place, value in enumerate(values))
    pattern = "|".join(f"{{v{place}:{options}}}" for place in range(len(values)))
    return (f'    let case{index} = func(turn: int) -> string {{\n{lines}        return $"{pattern}";\n    }};\n')


def case(draw, index):
    kinds = [draw.choice([*INTEGERS, *FLOATS, "bool", "string", "string", "string", "object", "optional"])
             for _ in range(draw.choice([1, 1, 1, 2, 3, 5, 7]))]
    form = draw.choice(["interpolated", "interpolated", "explicit", "automatic", "method"])
    pattern, lines, names = "", [], []
    for place, kind in enumerate(kinds):
        name = f"v{place}"
        names.append(name)
        lines.append(declaration(draw, name, kind))
        options = specification(draw, kind if kind not in ("object", "optional") else "string")
        field = {"interpolated": name, "explicit": str(place)}.get(form, "")
        pattern += draw.choice(LITERALS) + "{" + field + (":" + options if options else "") + "}"
    pattern += draw.choice(LITERALS)
    values = ", ".join(names)
    result = {"interpolated": f'$"{pattern}"', "method": f'"{pattern}".formatted({values})'}.get(
        form, f'console.format("{pattern}", {values})')
    body = "".join(f"        {line}\n" for line in lines)
    return f"    let case{index} = func(turn: int) -> string {{\n{body}        return {result};\n    }};\n"


def program(seed, cases, part, parts):
    draw = random.Random(seed)
    written = [systematic_case(index, *options) for index, options in enumerate(systematic())]
    written += [case(draw, index) for index in range(len(written), len(written) + cases)]
    chosen = range(part, len(written), parts)
    functions = "\n".join(written[index] for index in chosen)
    calls = "".join(f'        if (which == "" || which == "{index}") {{\n'
                    f'            console.print_line("{index} [" + case{index}(args.length) + "]");\n        }}\n'
                    for index in chosen)
    return f"""import Std.Io.Console as console;
import Std.Program as program;

export let App = module:program.Entry (
    const Inf: float64 = 1e300 * 1e300;
    const Nan: float64 = Inf - Inf;

    const Item = class (
        last text: string;
        export const init = func(t: string) {{
            text = t;
        }};
        export override const to_string = func -> string => text + "!";
    );

    let same = func(t: string) -> string => t;
    let number = func(v: float64) -> float64 => v;

{functions}
    export let main = func(args: string[]) -> program.ExitCode {{
        last which = if (args.length > 0) args[0] else "";
{calls}        return program.ExitCode.Ok;
    }};
);
"""


if __name__ == "__main__":
    sys.stdout.buffer.write(program(*map(int, sys.argv[1:5])).encode())
