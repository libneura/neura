#!/usr/bin/env python3
"""Check the rendered diagnostics and the fixes of the UI tests in one directory.

Each test is `<name>.nra` with its expected standard error in `<name>.stderr`
and, when its diagnostics suggest machine-applicable edits, the source after
those edits in `<name>.fixed`. A test that needs more files, such as a
library in another directory, keeps them in the directory `<name>.files`, whose
contents are copied beside `<name>.nra`. A test of a diagnostic that only
another command reports names that command's arguments in `<name>.command`,
one line such as `emit-ir -o out.nir`, which step 1 runs instead of `check`;
step 2 still runs `check`, so that command's JSON rendering and
machine-applicable edits are not looked at.
A test passes whether `neura check`
succeeds (with warnings) or fails; its standard error is what is compared. For
each test, in a fresh temporary directory:

1. `neura check --error-format=human --color=never <name>.nra` runs with
   COLUMNS=100. Its standard error, with CR LF line endings as LF and with
   the temporary directory replaced by `$DIR` and the repository root (where
   the standard library's sources are) by `$ROOT`, in the generic spelling
   with '/' and in the platform's own, must equal `<name>.stderr`.
   Expectations are compared as stored, without newline translation, so an
   expectation checked out with CR LF line endings fails.
2. `neura check --error-format=json` runs repeatedly; the MachineApplicable
   edits that it reports for the test file are applied back to front until
   none remain (at most 50 rounds). When any edit applied, the result must
   equal `<name>.fixed`, and `neura check` must accept it. A `<name>.fixed`
   without any applicable edit is a failure too.

Usage: ui-test.py --neura <binary> <directory> [--bless]

`--bless` writes the observed output to the expectation files instead of
comparing, and is refused when the CI environment variable is set. The exit
status is 0 when every test passes and 1 otherwise.
"""

import argparse
import json
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile

ROUNDS = 50


def run(neura, args, cwd):
    env = dict(os.environ)
    env["COLUMNS"] = "100"
    env["NEURA_GPU"] = "off"
    env.pop("NO_COLOR", None)
    return subprocess.run([neura, *args], cwd=cwd, env=env, capture_output=True, timeout=120)


def apply_edits(data, edits):
    """Applies byte edits back to front, skipping duplicates and overlaps."""
    unique = sorted({(e["offset"], e["length"], e["replacement"]) for e in edits}, reverse=True)
    limit = len(data)
    applied = 0
    for offset, length, replacement in unique:
        if offset > limit or length > limit - offset:
            continue
        data = data[:offset] + replacement.encode("utf-8") + data[offset + length:]
        limit = offset
        applied += 1
    return data, applied


def read_expected(path):
    """The text of an expectation file exactly as stored."""
    with open(path, encoding="utf-8", newline="") as file:
        return file.read()


def write_expected(path, text):
    with open(path, "w", encoding="utf-8", newline="") as file:
        file.write(text)


def replace_root(text, root, name):
    """Replaces the directory `root` at the start of paths with `name`.

    Neura prints paths in the generic form, with '/' separators, on every
    host. The platform's own spelling of the root (with backslashes on
    Windows) is replaced too, keeping the separator after it, so that a path
    printed in that form still differs from the expectation.
    """
    for spelling in dict.fromkeys((root.as_posix(), str(root))):
        text = text.replace(spelling + "/", name + "/")
    if os.sep != "/":
        text = text.replace(str(root) + os.sep, name + os.sep)
    return text


def same_file(reported, path):
    """Whether the file of an edit is `path`; Windows compares the two as
    paths, whatever their separators and case."""
    if reported == path:
        return True
    return os.name == "nt" and os.path.normcase(os.path.normpath(reported)) == os.path.normcase(os.path.normpath(path))


def machine_edits(stderr, path):
    edits = []
    for line in stderr.decode("utf-8", "replace").splitlines():
        if not line.startswith("{"):
            continue
        diagnostic = json.loads(line)
        for suggestion in diagnostic.get("suggestions", []):
            if suggestion["applicability"] != "MachineApplicable":
                continue
            if all(same_file(edit["file"], path) for edit in suggestion["edits"]):
                edits.extend(suggestion["edits"])
    return edits


def check_test(neura, source, bless):
    problems = []
    name = source.stem
    expected_stderr = source.with_suffix(".stderr")
    expected_fixed = source.with_suffix(".fixed")
    with tempfile.TemporaryDirectory(prefix="neura-ui-") as temporary:
        directory = pathlib.Path(temporary).resolve()
        work = directory / source.name
        shutil.copyfile(source, work)
        extra = source.with_suffix(".files")
        if extra.is_dir():
            shutil.copytree(extra, directory, dirs_exist_ok=True)

        command = source.with_suffix(".command")
        words = command.read_text(encoding="utf-8").split() if command.exists() else ["check"]
        human = run(neura, [*words, "--error-format=human", "--color=never", source.name], directory)
        if human.returncode not in (0, 1):
            problems.append(f"neura {' '.join(words)} exited with status {human.returncode}")
        stderr = human.stderr.decode("utf-8", "replace").replace("\r\n", "\n")
        stderr = replace_root(stderr, directory, "$DIR")
        stderr = replace_root(stderr, pathlib.Path(__file__).resolve().parent.parent, "$ROOT")
        if bless:
            write_expected(expected_stderr, stderr)
        elif not expected_stderr.exists():
            problems.append(f"missing {expected_stderr.name}; observed:\n{stderr}")
        elif stderr != read_expected(expected_stderr):
            problems.append(f"standard error differs from {expected_stderr.name}; observed:\n{stderr}")

        path = str(work)
        data = work.read_bytes()
        changed = False
        for _ in range(ROUNDS):
            result = run(neura, ["check", "--error-format=json", source.name], directory)
            edits = machine_edits(result.stderr, path)
            if not edits:
                break
            data, applied = apply_edits(data, edits)
            if applied == 0:
                break
            changed = True
            work.write_bytes(data)
        else:
            problems.append(f"edits still apply after {ROUNDS} rounds")

        if changed:
            fixed = data.decode("utf-8", "replace")
            if bless:
                write_expected(expected_fixed, fixed)
            elif not expected_fixed.exists():
                problems.append(f"machine-applicable edits apply but {expected_fixed.name} is missing; fixed:\n{fixed}")
            elif fixed != read_expected(expected_fixed):
                problems.append(f"the fixed source differs from {expected_fixed.name}; fixed:\n{fixed}")
            accepted = run(neura, ["check", source.name], directory)
            if accepted.returncode != 0:
                problems.append("neura check rejects the fixed source:\n" +
                                accepted.stderr.decode("utf-8", "replace"))
        elif expected_fixed.exists():
            if bless:
                expected_fixed.unlink()
            else:
                problems.append(f"{expected_fixed.name} exists but no machine-applicable edit applies")
    return [f"{source}: {problem}" for problem in problems]


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--neura", required=True)
    parser.add_argument("--bless", action="store_true")
    parser.add_argument("directory", type=pathlib.Path)
    options = parser.parse_args()
    if options.bless and os.environ.get("CI"):
        print("ui-test.py: --bless is refused when CI is set", file=sys.stderr)
        return 1
    neura = str(pathlib.Path(options.neura).resolve())
    sources = sorted(options.directory.glob("*.nra"))
    if not sources:
        print(f"ui-test.py: no .nra tests in {options.directory}", file=sys.stderr)
        return 1
    problems = []
    for source in sources:
        problems += check_test(neura, source, options.bless)
    for problem in problems:
        print(problem)
    print(f"{len(sources) - len({p.split(': ', 1)[0] for p in problems})} of {len(sources)} UI tests passed")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
