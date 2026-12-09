#!/usr/bin/env python3
"""Runs each input of a net-fuzz test file's campaigns alone, under a step budget proportional to its length.

Usage: budget.py --neura <neura> --file <name>-tests.nra --work <directory> [--calibrate] [-- command...]

With a command, such as the CTest entry's own `neura test` run of the area, the command runs first and its
failure is the result. The file is then built as a program: its entry module (support/mutator.nra, `member`)
dumps the campaigns' inputs, and `neura run --each` runs every input as a run of its own, with fresh state,
under `--max-steps`. An input of `length` bytes may take

    startup + steps_per_byte * class(length)

steps, where `startup` is the steps of a run that checks nothing (`noop`), `steps_per_byte` is the campaign's,
and `class(length)` is the smallest power of two that is at least `length + 64`. One `--each` run takes the
inputs of one class, so the budget of an input is at least `startup + steps_per_byte * (length + 64)` and less
than twice that. An input over its budget, or one that traps or fails, is a finding: the script names the
campaign, its generator seed, the input's index in the campaign and its length, and prints the input in hex.

`--calibrate` instead finds, for each campaign, the smallest `steps_per_byte` under which every input passes;
a campaign's own value is about three times that.
"""
import argparse
import pathlib
import re
import subprocess
import sys

REPORT = re.compile(r":(\d+): (trap: .*|exit status \d+)$")


class Campaign:
    def __init__(self, name, generator, per_byte):
        self.name, self.generator, self.per_byte = name, generator, per_byte
        self.inputs = []  # hex text, "" for the empty input


def neura(args, command, **options):
    return subprocess.run([args.neura, *command], capture_output=True, text=True, **options)


def dump(args, image):
    result = neura(args, ["run", "--gpu=off", str(image), "--", "dump"])
    if result.returncode != 0:
        sys.exit(f"dump failed ({result.returncode}): {result.stderr}")
    campaigns = {}
    for line in result.stdout.splitlines():
        words = line.split(" ")
        if words[0] == "campaign":
            campaigns[words[1]] = Campaign(words[1], int(words[2]), int(words[3]))
        else:
            campaigns[words[0]].inputs.append("" if words[1] == '""' else words[1])
    return list(campaigns.values())


def startup(args, image, work):
    lists = work / "noop.txt"
    lists.write_text("noop\n", newline="\n")
    result = neura(args, ["run", "--gpu=off", "--stats", "--each", str(lists), str(image)])
    found = re.search(r"stats: members 1, steps (\d+)", result.stderr)
    if result.returncode != 0 or not found:
        sys.exit(f"the noop run failed ({result.returncode}): {result.stderr}")
    return int(found.group(1))


def length_class(length):
    size = 1
    while size < length + 64:
        size *= 2
    return size


def failures(args, image, work, campaign, per_byte, base):
    """The inputs of the campaign over their budgets: (index, length, budget, report)."""
    classes = {}
    for index, text in enumerate(campaign.inputs):
        classes.setdefault(length_class(len(text) // 2), []).append(index)
    found = []
    for size, indices in sorted(classes.items()):
        budget = base + per_byte * size
        lists = work / f"{campaign.name}-{size}.txt"
        # One input per line, so that line n is indices[n - 1].
        lists.write_text("".join(f'{campaign.name} {campaign.inputs[i] or chr(34) * 2}\n' for i in indices),
                         newline="\n")
        result = neura(args, ["run", "--gpu=off", "--max-steps", str(budget), "--each", str(lists), str(image)])
        if result.returncode == 0:
            continue
        reports = [REPORT.search(line) for line in result.stderr.splitlines()]
        reports = [report for report in reports if report]
        if not reports:
            sys.exit(f"{campaign.name}: --each failed without naming a member ({result.returncode}): {result.stderr}")
        for report in reports:
            index = indices[int(report.group(1)) - 1]
            found.append((index, len(campaign.inputs[index]) // 2, budget, report.group(2)))
    return found


def calibrate(args, image, work, campaign, base):
    low, high = 0, 1
    while failures(args, image, work, campaign, high, base):
        low, high = high, high * 2
    while high - low > 1:
        middle = (low + high) // 2
        if failures(args, image, work, campaign, middle, base):
            low = middle
        else:
            high = middle
    return high


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--neura", required=True)
    parser.add_argument("--file", required=True, type=pathlib.Path)
    parser.add_argument("--work", required=True, type=pathlib.Path)
    parser.add_argument("--calibrate", action="store_true")
    parser.add_argument("command", nargs="*")
    args = parser.parse_args()
    if args.command:
        status = subprocess.run(args.command).returncode
        if status != 0:
            return status
    args.work.mkdir(parents=True, exist_ok=True)
    image = args.work / (args.file.stem + ".nvr")
    built = neura(args, ["build", "-I", str(args.file.parent / "support"), str(args.file), "-o", str(image)])
    if built.returncode != 0:
        sys.exit(f"building {args.file} failed: {built.stderr}")
    base = startup(args, image, args.work)
    campaigns = dump(args, image)
    problems = 0
    for campaign in campaigns:
        if args.calibrate:
            print(f"{campaign.name}: every input passes from {calibrate(args, image, args.work, campaign, base)} "
                  f"steps per byte (the campaign gives {campaign.per_byte})", flush=True)
            continue
        found = failures(args, image, args.work, campaign, campaign.per_byte, base)
        print(f"{campaign.name}: {len(campaign.inputs)} inputs, {campaign.per_byte} steps per byte, startup {base} "
              f"steps: {len(found)} over budget or failed", flush=True)
        for index, length, budget, report in found:
            problems += 1
            print(f"FINDING {args.file.name} {campaign.name} (generator seed {campaign.generator}) input {index}, "
                  f"{length} bytes, budget {budget} steps: {report}\n  {campaign.inputs[index] or chr(34) * 2}")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
