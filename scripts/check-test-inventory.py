#!/usr/bin/env python3
"""Check a CI configuration's CTest entries against its checked-in inventory.

    check-test-inventory.py registered INVENTORY LISTING
    check-test-inventory.py select INVENTORY [SHARDING]
    check-test-inventory.py ran INVENTORY LISTING REPORT [SHARDING]
    check-test-inventory.py update INVENTORY LISTING

    SHARDING: --shards N --shard I [--weights FILE] [--dedicated REGEX [--dedicated-shards K]]

INVENTORY is tests/inventory/<configuration>.txt: the exact set of CTest
entries that configuration registers, one name per line. A line
`name | not run: <reason>` registers the entry but leaves it out of that
configuration's run, with the reason. `#` starts a comment line.

`registered` compares LISTING (the output of `ctest --show-only=json-v1`)
with INVENTORY and fails on a name missing from either side, so a test that
stops being registered, or a new one that no inventory names, fails CI.

`select` prints the anchored CTest regular expression (for `ctest -R`) of
the entries to run: every entry of INVENTORY that is not marked `not run`,
or with SHARDING, those of shard I of N. Shards are a pure function of
INVENTORY and the weights, so jobs that each select their own shard together
run every entry exactly once. The weights file gives one entry's measured
cost per line (`name seconds`, then an optional `# source`); an entry
without one weighs 10. Entries matching `--dedicated` go to the last K shards
(`--dedicated-shards`, 1 by default), and the others to the shards before
them (all N without `--dedicated`). Within each group, entries are placed by
largest weight first, each in the group's lightest shard so far, ties to the
lower shard and then by name.

INVENTORY may also be a json-v1 listing, for a configuration without an
inventory file: every entry it lists is selected.

`ran` reads REPORT (the JUnit file of `ctest --output-junit`) and fails
unless the entries in it are exactly the selected ones, plus the fixture
setups (FIXTURES_SETUP in LISTING) that selected entries require, which CTest
adds by itself, and every one of them ran and passed. A skipped entry is a
failure, reported with the first line of its output that starts with `SKIP:`.

`update` rewrites INVENTORY to list exactly the entries of LISTING. It keeps
the file's leading comment lines and the `not run` reason of each entry that
remains, and prints each name it adds or removes, for review.

The exit status is 0 when the check holds, 1 when it does not or an input
cannot be read, and 2 for a usage error.
"""

from __future__ import annotations

import argparse
import json
import re
import sys
import xml.etree.ElementTree as ElementTree
from pathlib import Path

DEFAULT_WEIGHT = 10.0
NOT_RUN = " | not run: "


class InputError(Exception):
    pass


def read_inventory(path: Path) -> dict[str, str | None]:
    """Each registered name, with its not-run reason or None."""
    if path.suffix == ".json":
        return {name: None for name in read_listing(path)}
    try:
        lines = path.read_text(encoding="utf-8").splitlines()
    except OSError as error:
        raise InputError(f"{path}: cannot read the inventory: {error}") from error
    entries: dict[str, str | None] = {}
    for number, line in enumerate(lines, start=1):
        text = line.strip()
        if not text or text.startswith("#"):
            continue
        name, separator, reason = text.partition(NOT_RUN.rstrip())
        name = name.strip()
        if separator and not reason.strip():
            raise InputError(f"{path}:{number}: `not run` needs a reason")
        if not re.fullmatch(r"[A-Za-z0-9_.+-]+", name):
            raise InputError(f"{path}:{number}: `{name}` is not a CTest entry name")
        if name in entries:
            raise InputError(f"{path}:{number}: `{name}` is listed twice")
        entries[name] = reason.strip() if separator else None
    if not entries:
        raise InputError(f"{path}: the inventory lists no entry")
    return entries


def read_listing(path: Path) -> dict[str, dict]:
    """Each registered entry of a json-v1 listing, with its properties."""
    try:
        listing = json.loads(path.read_text(encoding="utf-8"))
        tests = listing["tests"]
    except (OSError, ValueError, KeyError, TypeError) as error:
        raise InputError(f"{path}: cannot read the CTest listing: {error}") from error
    entries = {}
    for test in tests:
        properties = {item["name"]: item["value"] for item in test.get("properties", [])}
        entries[test["name"]] = properties
    return entries


def read_weights(path: Path | None) -> dict[str, float]:
    if path is None:
        return {}
    try:
        lines = path.read_text(encoding="utf-8").splitlines()
    except OSError as error:
        raise InputError(f"{path}: cannot read the weights: {error}") from error
    weights = {}
    for number, line in enumerate(lines, start=1):
        text = line.split("#", 1)[0].strip()
        if not text:
            continue
        fields = text.split()
        try:
            if len(fields) != 2 or float(fields[1]) <= 0:
                raise ValueError
            weights[fields[0]] = float(fields[1])
        except ValueError:
            raise InputError(f"{path}:{number}: expected `name seconds`") from None
    return weights


def shard_of(names: list[str], weights: dict[str, float], shards: int, dedicated: str | None,
             dedicated_shards: int = 1) -> dict[str, int]:
    """The shard (1 to `shards`) of each name."""
    groups = [(sorted(names), 1, shards)]
    if dedicated is not None:
        if not 1 <= dedicated_shards < shards:
            raise InputError("--dedicated needs more shards than --dedicated-shards, and at least one of each")
        pattern = re.compile(dedicated)
        chosen = sorted(name for name in names if pattern.search(name))
        others = sorted(name for name in names if not pattern.search(name))
        groups = [(others, 1, shards - dedicated_shards), (chosen, shards - dedicated_shards + 1, dedicated_shards)]
    assignment = {}
    for members, first, count in groups:
        loads = [0.0] * count
        for name in sorted(members, key=lambda name: (-weights.get(name, DEFAULT_WEIGHT), name)):
            lightest = min(range(count), key=lambda index: (loads[index], index))
            loads[lightest] += weights.get(name, DEFAULT_WEIGHT)
            assignment[name] = first + lightest
    return assignment


def selected(inventory: dict[str, str | None], arguments: argparse.Namespace) -> list[str]:
    names = sorted(name for name, reason in inventory.items() if reason is None)
    if arguments.shards is None:
        return names
    if not 1 <= arguments.shard <= arguments.shards:
        raise InputError(f"--shard must be between 1 and {arguments.shards}")
    assignment = shard_of(names, read_weights(arguments.weights), arguments.shards, arguments.dedicated,
                          arguments.dedicated_shards)
    return [name for name in names if assignment[name] == arguments.shard]


def regex(names: list[str]) -> str:
    # Names hold only letters, digits and `_.+-`; CMake's regular expressions
    # take a backslash before `.` or `+` as that character itself.
    return "^(" + "|".join(re.sub(r"([.+])", r"\\\1", name) for name in names) + ")$"


def check_registered(inventory: dict[str, str | None], listing: dict[str, dict]) -> list[str]:
    problems = [f"{name}: in the inventory but not registered" for name in sorted(set(inventory) - set(listing))]
    problems += [f"{name}: registered but not in the inventory" for name in sorted(set(listing) - set(inventory))]
    return problems


def check_ran(chosen: list[str], listing: dict[str, dict], report: Path) -> tuple[list[str], int]:
    try:
        suite = ElementTree.parse(report).getroot()
    except (OSError, ElementTree.ParseError) as error:
        raise InputError(f"{report}: cannot read the test report: {error}") from error
    setups = {}
    for name, properties in listing.items():
        for fixture in properties.get("FIXTURES_SETUP", []):
            setups.setdefault(fixture, set()).add(name)
    allowed_setups = set()
    for name in chosen:
        for fixture in listing.get(name, {}).get("FIXTURES_REQUIRED", []):
            allowed_setups |= setups.get(fixture, set())
    problems = []
    seen = set()
    for case in suite.iter("testcase"):
        name = case.get("name", "<unnamed>")
        if name in seen:
            problems.append(f"{name}: in the report twice")
        seen.add(name)
        if name not in chosen and name not in allowed_setups:
            problems.append(f"{name}: ran but was not selected")
        if case.find("skipped") is not None:
            reason = case.find("skipped").get("message", "no reason given")
            output = case.findtext("system-out") or ""
            said = next((line.strip() for line in output.splitlines() if line.startswith("SKIP:")), None)
            problems.append(f"{name}: skipped ({reason})" + (f": {said}" if said else ""))
        elif case.find("failure") is not None or case.find("error") is not None:
            problems.append(f"{name}: failed")
        elif case.get("status") != "run":
            problems.append(f"{name}: status `{case.get('status', '<missing>')}`, not run")
    problems += [f"{name}: selected but not in the report" for name in chosen if name not in seen]
    return problems, len(seen)


def update(path: Path, inventory: dict[str, str | None], listing: dict[str, dict]) -> None:
    header = []
    for line in path.read_text(encoding="utf-8").splitlines():
        if line.strip() and not line.startswith("#"):
            break
        header.append(line)
    lines = [name + (NOT_RUN + inventory[name] if inventory.get(name) else "") for name in sorted(listing)]
    path.write_text("\n".join([*header, *lines]) + "\n", encoding="utf-8", newline="\n")
    for name in sorted(set(listing) - set(inventory)):
        print(f"added: {name}")
    for name in sorted(set(inventory) - set(listing)):
        print(f"removed: {name}" + (f" (was not run: {inventory[name]})" if inventory[name] else ""))


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("command", choices=("registered", "select", "ran", "update"))
    parser.add_argument("inventory", type=Path)
    parser.add_argument("listing", type=Path, nargs="?")
    parser.add_argument("report", type=Path, nargs="?")
    parser.add_argument("--shards", type=int)
    parser.add_argument("--shard", type=int)
    parser.add_argument("--weights", type=Path)
    parser.add_argument("--dedicated")
    parser.add_argument("--dedicated-shards", type=int, default=1)
    arguments = parser.parse_args()
    if (arguments.shards is None) != (arguments.shard is None) or (arguments.shards is not None and arguments.shards < 1):
        parser.error("--shards and --shard go together, with at least one shard")
    if (arguments.command in ("registered", "update") and (arguments.listing is None or arguments.report is not None)) or \
            (arguments.command == "select" and arguments.listing is not None) or \
            (arguments.command == "ran" and arguments.report is None):
        parser.error(f"wrong arguments for `{arguments.command}`")
    try:
        inventory = read_inventory(arguments.inventory)
        if arguments.command == "select":
            chosen = selected(inventory, arguments)
            if not chosen:
                raise InputError("the selection is empty")
            print(regex(chosen))
            return 0
        listing = read_listing(arguments.listing)
        if arguments.command == "update":
            update(arguments.inventory, inventory, listing)
            return 0
        if arguments.command == "registered":
            problems = check_registered(inventory, listing)
            for problem in problems:
                print(problem)
            print(f"{len(listing)} registered, {len(inventory)} in {arguments.inventory.name}; "
                  f"{len(problems)} differences.")
            return 1 if problems else 0
        chosen = selected(inventory, arguments)
        problems, count = check_ran(chosen, listing, arguments.report)
        for problem in problems:
            print(problem)
        not_run = sorted((name, reason) for name, reason in inventory.items() if reason is not None)
        for name, reason in not_run:
            print(f"not run here: {name}: {reason}")
        print(f"{count} entries in the report for {len(chosen)} selected; {len(problems)} problems.")
        return 1 if problems else 0
    except InputError as error:
        print(error)
        return 1


if __name__ == "__main__":
    sys.exit(main())
