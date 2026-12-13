#!/usr/bin/env python3
"""Rename the standard collections across the repository, once.

The language names the built-in growable list `List<T>`, the standard hash
map `Map<K, V>` and the standard hash set `Set<T>` (docs/lang/Collections.md).
The names were taken: `List`, `Map` and `Set` were the read-only interfaces
of `Std.Collections`, and the hash collections were `HashMap` and `HashSet`.
This script moves every use to the new names in one pass over the text as
it is, so the old meaning of a name is read before any name changes:

| Before | After |
| --- | --- |
| module and interface `Std.Collections.List` (list.nra) | `Std.Collections.ListView` (list-view.nra) |
| module and interface `Std.Collections.Map` (map.nra) | `Std.Collections.MapView` (map-view.nra) |
| module and interface `Std.Collections.Set` (set.nra) | `Std.Collections.SetView` (set-view.nra) |
| module and class `Std.Collections.HashMap` (hash-map.nra), `HashMapIterator` | `Std.Collections.Map` (map.nra), `MapIterator` |
| module and class `Std.Collections.HashSet` (hash-set.nra), `HashSetIterator` | `Std.Collections.Set` (set.nra), `SetIterator` |

It is a one-shot rewrite: the old text stays valid with another meaning, so
it cannot be recognised again later, and a tree that already has the new
names is refused. A name is renamed by what it is bound to in its file:

- a module path `Std.Collections.<Name>` and a wiki page name
  `Stdlib-Collections-<Name>` (in `@see` links), always;
- `HashMap`, `HashSet` and their iterator classes, always: no other
  declaration has those names;
- `List`, `Map` or `Set` written bare, only where the file binds it to the
  interface (`import * from Std.Collections.List;`, `import { List } from
  ...;`, or the interface's own file), as a type (before `<`) or in that
  import's braces; and `alias.List` where `alias` names the interface's
  module (`import Std.Collections.List as alias;`).

Files (`candidate`): every tracked `.nra` file; the CMake and Python files
of tests/ (the Neura text they hold); and the Markdown of docs/ and prompts/
except the history (CHANGELOG.md, the design notes of 0.3.0 and 0.3.1).
Nothing else is read: Python outside tests/ is tooling, whose text names the
old collections on purpose (this script and its cases in test-checks.py) or
is edited by hand (the examples in prompts/generate-stdlib-api.py), and so
are other languages' comments that name a collection (the Java programs of
tests/bench-wall). Generated pages (wiki/,
prompts/neura/references/stdlib-api.md) are regenerated, not rewritten, and
the generator of int-map.nra and string-map.nra is edited by hand with this
commit. The five library files move to their new names.

Usage: rename-collections.py [--dry-run]
       rename-collections.py --verify PARENT COMMIT [--hand FILE...]

--verify extracts PARENT into a scratch tree, runs the rename there and
compares every file with COMMIT's; it passes when the files that differ are
exactly the ones given with --hand.
"""

from __future__ import annotations

import argparse
import fnmatch
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

INTERFACES = {"List": "ListView", "Map": "MapView", "Set": "SetView"}
CLASSES = {"HashMap": "Map", "HashSet": "Set"}
MODULES = {**INTERFACES, **CLASSES}
MOVES = {
    "stdlib/std/collections/list.nra": "stdlib/std/collections/list-view.nra",
    "stdlib/std/collections/map.nra": "stdlib/std/collections/map-view.nra",
    "stdlib/std/collections/set.nra": "stdlib/std/collections/set-view.nra",
    "stdlib/std/collections/hash-map.nra": "stdlib/std/collections/map.nra",
    "stdlib/std/collections/hash-set.nra": "stdlib/std/collections/set.nra",
}
# Text that keeps the old names: history, generated pages, and the
# generator whose embedded text is edited by hand.
SKIP = ("CHANGELOG.md", "docs/design/*030.md", "docs/design/*031.md", "wiki/*",
        "prompts/neura/references/stdlib-api.md", "tests/stdlib/hash-map/generators/gen_maps.py")

NAMES = "|".join(MODULES)
TOKEN = re.compile(
    rf"(?P<module>(?<![\w.])Std\.Collections\.(?P<m>{NAMES})\b)"
    rf"|(?P<wiki>(?<![\w-])Stdlib-Collections-(?P<w>{NAMES})\b(?!-))"
    r"|(?P<class>(?<!\w)(?P<c>HashMap|HashSet)(?P<iterator>Iterator)?\b)"
    r"|(?P<qualified>(?<![\w.])(?P<alias>[A-Za-z_]\w*)\.(?P<q>List|Map|Set)\b)"
    r"|(?P<bare>(?<![\w.])(?P<b>List|Map|Set)\b)")
WILDCARD = re.compile(r"\bimport\s*\*\s*from\s+Std\.Collections\.(List|Map|Set)\s*;")
ALIASED = re.compile(r"\bimport\s+Std\.Collections\.(List|Map|Set)\s+as\s+([A-Za-z_]\w*)\s*;")
LISTED = re.compile(r"\bimport\s*\{([^}]*)\}\s*from\s+Std\.Collections\.(List|Map|Set)\s*;")
OWN = re.compile(r"\bexport\s+let\s+(List|Map|Set)\s*=\s*interface\b")


def candidate(path: str) -> bool:
    if any(fnmatch.fnmatch(path, pattern) for pattern in SKIP):
        return False
    if path.endswith(".nra"):
        return True
    if path.startswith("tests/") and path.endswith((".cmake", ".py")):
        return True
    return path.endswith(".md") and path.startswith(("docs/", "prompts/"))


def rename_text(text: str) -> str:
    """`text` with the collections renamed, by what each name is bound to."""
    bare = set(WILDCARD.findall(text)) | set(OWN.findall(text))
    aliases = {alias: name for name, alias in ALIASED.findall(text)}
    braces = []
    for match in LISTED.finditer(text):
        names = {part.strip() for part in match.group(1).split(",")}
        if match.group(2) in names:
            bare.add(match.group(2))
            braces.append(match.span(1))
    out = []
    last = 0
    for match in TOKEN.finditer(text):
        if match.group("module"):
            new = "Std.Collections." + MODULES[match.group("m")]
        elif match.group("wiki"):
            new = "Stdlib-Collections-" + MODULES[match.group("w")]
        elif match.group("class"):
            new = CLASSES[match.group("c")] + (match.group("iterator") or "")
        elif match.group("qualified"):
            if aliases.get(match.group("alias")) != match.group("q"):
                continue
            new = match.group("alias") + "." + INTERFACES[match.group("q")]
        else:
            name = match.group("b")
            if name not in bare:
                continue
            after = text[match.end():match.end() + 64]
            declared = re.match(r"\s*=\s*(?:module|interface)\b", after) and \
                re.search(r"\blet\s+$", text[max(0, match.start() - 16):match.start()])
            listed = any(start <= match.start() < end for start, end in braces)
            if not (after.lstrip().startswith("<") or declared or listed):
                continue
            new = INTERFACES[name]
        out.append(text[last:match.start()])
        out.append(new)
        last = match.end()
    out.append(text[last:])
    return "".join(out)


def tracked(root: Path) -> list[str]:
    return subprocess.check_output(["git", "ls-files"], cwd=root, text=True).splitlines()


def run(root: Path, dry_run: bool) -> int:
    files = tracked(root)
    if any(path in files for path in ("stdlib/std/collections/list-view.nra", "stdlib/std/collections/map-view.nra",
                                      "stdlib/std/collections/set-view.nra")):
        print("refused: the tree already has the new collection names; the rename runs once, on the old text")
        return 2
    written: dict[str, str] = {}
    for path in files:
        if not candidate(path) or not (root / path).is_file():
            continue
        old = (root / path).read_bytes().decode("utf-8", "surrogateescape")
        new = rename_text(old)
        target = MOVES.get(path, path)
        if new != old or target != path:
            written[target] = new
    removed = [path for path in MOVES if path not in written]
    for path, text in sorted(written.items()):
        print(("would write: " if dry_run else "wrote: ") + path)
    for path in removed:
        print(("would remove: " if dry_run else "removed: ") + path)
    if not dry_run:
        for path in removed:
            (root / path).unlink()
        for path, text in written.items():
            (root / path).write_bytes(text.encode("utf-8", "surrogateescape"))
    print(f"{len(written)} files {'would be ' if dry_run else ''}written, {len(removed)} removed")
    return 0


def blobs(lines: str) -> dict[str, str]:
    result = {}
    for line in lines.splitlines():
        meta, _, path = line.partition("\t")
        fields = meta.split()
        if fields and fields[0] != "160000":
            result[path] = fields[2] if fields[1] == "blob" else fields[1]
    return result


def verify(parent: str, commit: str, hand: list[str], scratch: Path | None) -> int:
    git = ["git", "-c", "user.name=rename", "-c", "user.email=rename@localhost", "-c", "commit.gpgsign=false"]
    if scratch:
        scratch.mkdir(parents=True, exist_ok=True)
    directory = Path(tempfile.mkdtemp(prefix="neura-rename-verify-", dir=scratch))
    try:
        archive = subprocess.run(["git", "archive", "--format=tar", parent], cwd=ROOT, capture_output=True, check=True)
        subprocess.run(["tar", "-x", "-C", str(directory)], input=archive.stdout, check=True)
        subprocess.run([*git, "init", "-q"], cwd=directory, check=True)
        subprocess.run([*git, "add", "-A"], cwd=directory, check=True)
        if run(directory, False) not in (0,):
            return 1
        subprocess.run([*git, "add", "-A"], cwd=directory, check=True)
        produced = blobs(subprocess.check_output(["git", "ls-files", "-s"], cwd=directory, text=True))
        wanted = blobs(subprocess.check_output(["git", "ls-tree", "-r", commit], cwd=ROOT, text=True))
        files = sorted(path for path in produced.keys() | wanted.keys() if produced.get(path) != wanted.get(path))
        for path in files:
            print(f"differs: {path}")
        if files == sorted(set(hand)):
            print(f"verified: {commit} is the output of the rename on {parent}"
                  + (f", apart from {len(set(hand))} files changed by hand" if hand else ""))
            return 0
        for path in sorted(set(files) - set(hand)):
            print(f"not explained: {path} differs and is not given with --hand")
        for path in sorted(set(hand) - set(files)):
            print(f"not explained: {path} is given with --hand but does not differ")
        return 1
    finally:
        shutil.rmtree(directory, ignore_errors=True)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--dry-run", action="store_true")
    parser.add_argument("--verify", nargs=2, metavar=("PARENT", "COMMIT"))
    parser.add_argument("--hand", nargs="*", default=[])
    parser.add_argument("--scratch", type=Path)
    options = parser.parse_args()
    if options.verify:
        return verify(*options.verify, options.hand, options.scratch)
    if options.hand:
        parser.error("--hand applies only with --verify")
    return run(ROOT, options.dry_run)


if __name__ == "__main__":
    sys.exit(main())
