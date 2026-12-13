#!/usr/bin/env python3
"""Compare nil-sensitive runs with optimization enabled, disabled, and bisected."""

import argparse
from dataclasses import dataclass
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile


FIXTURES = Path(__file__).resolve().with_name("nil-elision")
TESTS = FIXTURES.parents[1]
BUILD_MODES = (
    ("unoptimized", ("--no-optimize",)),
    ("disabled", ("--no-nil-check-elision",)),
    ("optimized", ()),
)
NIL_MESSAGE = "nil class reference"
TIMEOUT = 120 * int(os.environ.get("NEURA_TEST_TIMEOUT_SCALE", "1"))


@dataclass(frozen=True)
class Case:
    args: tuple = ()
    stdout: str = ""
    status: int = 0
    message: str = ""
    file: str = ""
    line: int = 0


def trap(source, marker, name="", stdout="", status=139, message=NIL_MESSAGE):
    line, = (number for number, text in enumerate(source.read_text(encoding="utf-8").splitlines(), 1)
             if marker in text)
    return Case((name,) if name else (), stdout, status, message, source.name, line)


def tier_modes(native):
    eager = {"NEURA_TIER_EAGER": "1"}
    verify = {**eager, "NEURA_TIER3_VERIFY": "1"}
    shadow = {"NEURA_TIER_CHECK": "2"}
    yield "tier 0", ("--tier=0", "--jit=off"), {}
    yield "tier 1", ("--tier=1", "--jit=off"), eager
    yield "tier 2 interpreter", ("--tier=2", "--jit=off"), eager
    yield "tier 3 interpreter", ("--tier=2", "--jit=off"), {**verify, "NEURA_TIER3": "interp"}
    yield "reference shadow", ("--tier=2", "--jit=off"), {**verify, **shadow, "NEURA_TIER3": "interp"}
    if native:
        yield "tier 2 native", ("--tier=2", "--jit=on"), eager
        yield "tier 3 native", ("--tier=2", "--jit=on"), {**verify, "NEURA_TIER3": "native"}
        yield "native shadow", ("--tier=2", "--jit=on"), {**verify, **shadow, "NEURA_TIER3": "native"}


def run(*command, env=None):
    base = {name: value for name, value in os.environ.items()
            if not name.startswith(("NEURA_TIER", "NEURA_JIT", "NEURA_RUN_OPTIONS"))}
    return subprocess.run(command, capture_output=True, encoding="utf-8", timeout=TIMEOUT,
                          env={**base, "NEURA_GPU": "off", "NEURA_TIER3": "off", **(env or {})})


def build(neura, *arguments):
    result = run(neura, *arguments)
    assert result.returncode == 0, (arguments, result.stderr)


def verify_outcome(result, case, label):
    assert result.returncode == case.status, (label, result.returncode, result.stderr)
    assert result.stdout == case.stdout, (label, result.stdout, case.stdout)
    assert "NEURA_TIER_CHECK=2 is not applied" not in result.stderr, (label, result.stderr)
    traps = [line.split(": trap: ", 1)[1] for line in result.stderr.splitlines() if ": trap: " in line]
    if not case.message:
        assert not traps, (label, result.stderr)
        return result.returncode, result.stdout, None

    assert len(traps) == 1, (label, result.stderr)
    description, location = traps[0].rsplit(" at ", 1)
    # Block and function IDs may change with optimization. Keep the kind,
    # reason, detail (including task context) and exact source coordinate.
    message = re.sub(r" in function \d+ block \d+$", "", description)
    source, line, column = location.rsplit(":", 2)
    expected_message = message.partition(" (task ")[0].removesuffix(":")
    assert re.fullmatch(case.message, expected_message), (label, message)
    assert Path(source.replace("\\", "/")).name == case.file and int(line) == case.line, (label, location)
    assert int(column) > 0, (label, location)
    return result.returncode, result.stdout, (message, location)


def verify_image_switch(label, images, expect_difference):
    if expect_difference is None:
        return
    differing = images["optimized"].read_bytes() != images["disabled"].read_bytes()
    assert differing == expect_difference, (label, "images differ" if differing else "images are identical")


def package(neura, image):
    launcher = image.with_suffix("")
    build(neura, "build", "--native", "--deny-native", image, "-o", launcher)
    return launcher


def runtime_outcomes(neura, native, image, launcher, case, label):
    outcomes = {}
    for mode, flags, env in tier_modes(native):
        result = run(neura, "run", "--runtime=off", "--gpu=off", "--deny-native",
                     *flags, image, "--", *case.args, env=env)
        outcomes[mode] = verify_outcome(result, case, (label, mode))
    if launcher:
        mode = "native executable"
        env = {"NEURA_TIER_EAGER": "1", "NEURA_TIER3": "native", "NEURA_TIER3_VERIFY": "1"}
        result = run(launcher, *case.args, env=env)
        outcomes[mode] = verify_outcome(result, case, (label, mode))
    return outcomes


def exercise(neura, native, work, label, source, cases, expect_difference=None):
    images = {}
    launchers = {}
    for variant, flags in BUILD_MODES:
        images[variant] = work / f"{label}-{variant}.nvr"
        build(neura, "build", *flags, source, "-o", images[variant])
        if native:
            launchers[variant] = package(neura, images[variant])
    verify_image_switch(label, images, expect_difference)

    count = 0
    for case in cases:
        outcomes = {}
        for variant, image in images.items():
            context = label, case.args, variant
            outcomes[variant] = runtime_outcomes(neura, native, image, launchers.get(variant), case, context)
        reference = outcomes["unoptimized"]["tier 0"]
        for variant, modes in outcomes.items():
            for mode, outcome in modes.items():
                assert outcome == reference, (label, case.args, variant, mode, outcome, reference)
                count += 1
    return count


FIELD_READ = "exit state read-field immediate "
HINTED_FIELD_READ = "exit state read-field non-nil-receiver immediate "
LOCATION = re.compile(r'^location (\d+) \d+ "([^"]+)" (\d+) \d+$', re.M)
SECTION_START = ("function ", "location ", "section ", "source-map")


# Checked source cannot reach a read through a plain class value with nil, so
# a wrong receiver hint is tested on a forged artifact: the image's listing
# (`neura disassemble`) gets a nil constant of the parameter's object type as
# one call argument, and `neura assemble` builds it. This relies on the
# assembler accepting a `constant N type T bytes -` nil of an object type
# appended after the image's constants, and a `constant:T:N` operand wherever
# a slot of type T is passed.
def function_at(text, source, line):
    functions = {int(function) for function, file, number in LOCATION.findall(text)
                 if Path(file.replace("\\", "/")).name == source.name and int(number) == line}
    assert len(functions) == 1, (source.name, line, functions)
    return functions.pop()


def function_lines(lines, function):
    start, = (index for index, line in enumerate(lines) if line.startswith(f"function {function} "))
    end = next(index for index in range(start + 1, len(lines)) if lines[index].startswith(SECTION_START)
               or lines[index] == "")
    return start, end


def own_functions(neura, image, source):
    """The listing lines of the functions whose location is in `source`."""
    listing = image.with_suffix(".own.nvra")
    build(neura, "disassemble", image, "-o", listing)
    lines = listing.read_text(encoding="utf-8").splitlines()
    functions = sorted({int(function) for function, file, _ in LOCATION.findall("\n".join(lines))
                        if Path(file.replace("\\", "/")).name == source.name})
    result = []
    for function in functions:
        start, end = function_lines(lines, function)
        result.append(lines[start:end])
    return result


def forge_nil_argument(text, callee, position):
    lines = text.splitlines()
    calls = [index for index, line in enumerate(lines)
             if line.lstrip().startswith(f"exit call target {callee} arguments [ ")]
    assert len(calls) == 1, (callee, calls)
    call = lines[calls[0]]
    head, rest = call.split(" arguments [ ", 1)
    operands, tail = rest.split(" ]", 1)
    operands = operands.split()
    kind, object_type, _ = operands[position].split(":")
    assert kind == "slot", call
    constants = [index for index, line in enumerate(lines) if line.startswith("constant ")]
    number = int(lines[constants[-1]].split()[1]) + 1
    assert any(line.startswith(f"type {object_type} object ") for line in lines), call
    operands[position] = f"constant:{object_type}:{number}"
    lines[calls[0]] = f"{head} arguments [ {' '.join(operands)} ]{tail}"
    lines.insert(constants[-1] + 1, f"constant {number} type {object_type} bytes - ; nil")
    return "\n".join(lines) + "\n"


def hint_read(text, function):
    lines = text.splitlines()
    start, end = function_lines(lines, function)
    reads = [index for index in range(start, end) if FIELD_READ in lines[index]]
    assert len(reads) == 1 and not any("non-nil-receiver" in lines[index] for index in range(start, end)), reads
    lines[reads[0]] = lines[reads[0]].replace(FIELD_READ, HINTED_FIELD_READ)
    return "\n".join(lines) + "\n"


def assemble(neura, text, image):
    listing = image.with_suffix(".nvra")
    listing.write_text(text, encoding="utf-8")
    build(neura, "assemble", listing, "-o", image)
    build(neura, "disassemble", image, "-o", listing)
    return listing.read_text(encoding="utf-8")


def forge_wrong_hint(neura, original, source, marker, position, forged, hinted):
    """Build the forged nil image of `original` and its copy with a non-nil hint
    on the read at `marker`; return the listing and the read's function."""
    listing = original.with_suffix(".nvra")
    build(neura, "disassemble", original, "-o", listing)
    text = listing.read_text(encoding="utf-8")
    line, = (number for number, content in enumerate(source.read_text(encoding="utf-8").splitlines(), 1)
             if marker in content)
    function = function_at(text, source, line)
    forged_text = assemble(neura, forge_nil_argument(text, function, position), forged)
    assert forged_text.count(" ; nil") == text.count(" ; nil") + 1, "the forged nil did not reach the artifact"
    hinted_text = assemble(neura, hint_read(forged_text, function), hinted)
    assert hinted_text.count(HINTED_FIELD_READ) == text.count(HINTED_FIELD_READ) + 1
    assert hinted.read_bytes() != forged.read_bytes(), "the inserted hint did not reach the artifact"
    return text, function


def verify_tier2_wrong_hint(neura, native, work):
    source = FIXTURES / "tier2-wrong-hint.nra"
    case = trap(source, "// trap: wrong hint")
    built = work / "tier2-checked.nvr"
    original = work / "tier2-forged.nvr"
    hinted = work / "tier2-wrong-hint.nvr"
    build(neura, "build", "--no-nil-check-elision", source, "-o", built)
    # `spare`, the second argument of accumulate, is the forged nil.
    forge_wrong_hint(neura, built, source, "// trap: wrong hint", 1, original, hinted)

    command = (neura, "run", "--runtime=off", "--gpu=off", "--deny-native", "--stats", "--tier-stats")

    def run_case(mode, flags, image, env=None):
        result = run(*command, *flags, image, env=env)
        outcome = verify_outcome(result, case, mode)
        counters = re.search(
            r"^stats: steps (\d+), peak heap cells (\d+)(?:, peak stack cells (\d+))?, host requests (\d+)",
            result.stderr, re.M,
        )
        site = re.search(r" in function (\d+) block (\d+) at ", result.stderr)
        assert counters is not None and site is not None, (mode, result.stderr)
        return (outcome, counters.groups(), site.groups()), result.stderr

    reference, _ = run_case("checked tier 0", ("--tier=0", "--jit=off"), original)
    count = 1
    for mode, flags, env in tier_modes(native):
        if mode not in {"tier 0", "tier 2 interpreter", "tier 2 native"}:
            continue
        outcome, diagnostics = run_case(mode, flags, hinted, env)
        assert outcome == reference, (mode, outcome, reference)
        count += 1
        if mode == "tier 0":
            continue

        # A region must attempt this state operation and return control to
        # the reference interpreter at the exact field read that traps.
        function, block = outcome[2]
        assert re.search(r"^tier: steps .* \(in regions [1-9]\d*\),", diagnostics, re.M), diagnostics
        assert re.search(r"^tier: regions .*; deoptimized: .*state traps 1$", diagnostics, re.M), diagnostics
        assert f"tier: deoptimized 1 times at function {function} block {block}\n" in diagnostics, diagnostics
        if mode == "tier 2 native":
            # The site-specific deoptimization must come from native code.
            assert re.search(r"^tier: jit .*; entries native [1-9]\d*, interpreted 0$", diagnostics, re.M), diagnostics
    return count


def verify_artifacts(neura, native, work, case):
    positive = work / "positive-optimized.nvr"
    assembly = work / "positive.nvra"
    rebuilt = work / "positive-reassembled.nvr"
    build(neura, "disassemble", positive, "-o", assembly)
    assert "exit state read-field non-nil-receiver " in assembly.read_text(encoding="utf-8")
    build(neura, "assemble", assembly, "-o", rebuilt)
    assert positive.read_bytes() == rebuilt.read_bytes(), "hinted image did not round-trip"

    built = work / "no-removable-check-disabled.nvr"
    # The read in `read` is reached with nil only through the forged argument.
    original = work / "no-removable-check-forged.nvr"
    hinted = work / "incorrect-receiver-hint.nvr"
    text, function = forge_wrong_hint(neura, built, FIXTURES / "no-removable-check.nra", "// trap: contract", 0,
                                      original, hinted)

    result = run(neura, "run", "--runtime=off", "--tier=0", "--jit=off", original)
    reference = verify_outcome(result, case, "unhinted forged artifact")
    launcher = package(neura, hinted) if native else None
    outcomes = runtime_outcomes(neura, native, hinted, launcher, case, "incorrect receiver hint")
    for mode, outcome in outcomes.items():
        assert outcome == reference, (mode, outcome, reference)

    assembly = work / "invalid-receiver-hint.nvra"
    lines = text.splitlines()
    start, end = function_lines(lines, function)
    for index in range(start, end):
        lines[index] = lines[index].replace(FIELD_READ, "exit state allocate-object non-nil-receiver immediate ")
    assembly.write_text("\n".join(lines) + "\n", encoding="utf-8")
    result = run(neura, "assemble", assembly, "-o", assembly.with_suffix(".nvr"))
    assert result.returncode == 1, result.stderr
    assert "non-nil-receiver requires a nil-checked object state operation" in result.stderr, result.stderr
    return 1 + len(outcomes)


def qualify(neura, native, work):
    adversarial = FIXTURES / "adversarial.nra"
    cases = [trap(adversarial, f"// trap: {name}", name, stdout) for name, stdout in (
        ("reassignment", "17\n"), ("loop", "17\n"), ("closure", "17\n"), ("alias", ""),
        ("mutable-field", ""), ("global", ""), ("generic", ""),
        ("task-argument", ""), ("task-result", ""),
    )]
    cases.append(trap(adversarial, "// trap: explicit-guard", "explicit-guard", status=134,
                      message=r"explicit program failure \(trap reason 3\): missing item"))
    cases.append(trap(adversarial, "// trap: destroyed", "destroyed",
                      message=r"invalid reference handle: handle \d+"))
    count = exercise(neura, native, work, "adversarial", adversarial, cases)

    library = FIXTURES / "library.nra"
    dispatch = FIXTURES / "dispatch.nra"
    cases = [trap(library, f"// trap: {name}", name) for name in ("virtual", "interface")]
    cases.append(Case(("guarded",), stdout="0\n"))
    count += exercise(neura, native, work, "source-dispatch", dispatch, cases)
    shutil.copyfile(dispatch, work / "dispatch.nra")
    build(neura, "emit-ir", library, "-o", work / "library.nir")
    count += exercise(neura, native, work, "linked-dispatch", work / "dispatch.nra", cases)

    positive = FIXTURES / "positive.nra"
    count += exercise(neura, native, work, "positive", positive, [Case(stdout="17 0 17\n")], True)
    unwrap = FIXTURES / "unwrap-read.nra"
    count += exercise(neura, native, work, "unwrap-read", unwrap, [trap(unwrap, "// trap: unwrap")], True)
    unchanged = FIXTURES / "no-removable-check.nra"
    contract = trap(unchanged, "// trap: contract")
    # Checked, it runs to the end; the forged artifacts reach its read with nil.
    count += exercise(neura, native, work, "no-removable-check", unchanged, [Case()])
    # The linked library's present reads lose the tests specialization put on
    # them (Project.md, nil proof), so only the fixture's own functions are
    # compared. Elision adds one receiver hint, on main's read of `holder`, a
    # local that holds an allocation, which the calls before the read cannot
    # write; the reads through the parameter of `read` and of `pick` keep
    # their tests.
    own = [own_functions(neura, work / f"no-removable-check-{variant}.nvr", unchanged)
           for variant in ("optimized", "disabled")]
    hinted = [index for index, (left, right) in enumerate(zip(*own)) if left != right]
    assert len(own[0]) == len(own[1]) and own[0], ("no-removable-check", "the fixture's functions differ")
    assert len(hinted) == 1, ("no-removable-check", "elision changed more than main", hinted)
    changed = [(left, right) for left, right in zip(own[0][hinted[0]], own[1][hinted[0]]) if left != right]
    assert changed == [(line, line.replace(" non-nil-receiver", "")) for line, _ in changed] and len(changed) == 1, \
        ("no-removable-check", changed)
    assert all(HINTED_FIELD_READ not in line for index, lines in enumerate(own[0]) if index != hinted[0]
               for line in lines), ("no-removable-check", "a parameter's read was hinted")
    count += verify_artifacts(neura, native, work, contract)
    count += verify_tier2_wrong_hint(neura, native, work)

    conditions = TESTS / "expressions" / "nil-conditions" / "conditions.nra"
    class_nil = TESTS / "backend" / "programs" / "class-nil.nra"
    receiver = TESTS / "backend" / "traps" / "nil-receiver.nra"
    acquire = TESTS / "lifetime" / "programs" / "using-nil.nra"
    count += exercise(neura, native, work, "existing-conditions", conditions, [Case(stdout="50\n3\n")])
    count += exercise(neura, native, work, "existing-class-nil", class_nil,
                      [Case(stdout="class references and value members passed\n")])
    count += exercise(neura, native, work, "existing-nil-receiver", receiver,
                      [trap(receiver, "(reference as class).to_string()")])
    count += exercise(neura, native, work, "existing-using-nil", acquire,
                      [Case(stdout="body\nclosed\nfirst done\nabsent\nsecond done\n")])
    lift = FIXTURES / "conversion-lift.nra"
    count += exercise(neura, native, work, "conversion-lift", lift,
                      [trap(lift, "// trap: unwrap", stdout="294\n295\nA 65\nz\n", status=134,
                            message=r"absent optional value \(trap reason 8\)"),
                       Case(("x",), "294\n295\nA 65\nA\nA\n")])
    return count


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("neura", type=Path)
    parser.add_argument("--native", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="neura-nil-elision-") as temporary:
        count = qualify(args.neura.resolve(), args.native, Path(temporary))
    print(f"{count} runs matched the unoptimized tier 0 result and trap location")


if __name__ == "__main__":
    main()
