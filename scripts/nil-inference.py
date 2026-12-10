#!/usr/bin/env python3
"""Report what the nullability migration would change, from `neura emit-ir --nil-table`.

Usage:
  python3 scripts/nil-inference.py --neura build/neura [--only PREFIX]... [--list] [--jobs N] FILE.nra...
  python3 scripts/nil-inference.py --listing LISTING... [--only PREFIX]... [--list]

Report mode only: the script rewrites nothing. For each source file it runs
`neura emit-ir --nil-table FILE` (a file that does not compile is counted and
skipped), or it reads listings already written by that command, and adds up
the tables:

- the marked set: declarations, and elements of arrays and lists, whose state
  is `nil` (they would become optional), split into seeds (a `nil`, a
  comparison with `nil`, a field nothing stores, a static's default) and
  those marked through a flow, and the exported ones among them;
- the reads used as a receiver of a marked declaration that today's nil
  analysis does not prove present (each needs a narrowing, `?.` or `as C`);
- the fields a constructor path leaves unassigned, by kind (reference or
  value), and classes without a constructor whose fields have no initializer;
- the constructors with a use of `instance` before every field is assigned
  (r2), and those of a class that can be subclassed that dispatch on
  `instance` or pass it on after that point (r3).

Declarations the compiler made (a name beginning with `$`) carry the flow
but are not counted: the migration rewrites what the source declares.
A declaration seen in several programs is counted once, keyed by where it is
declared; its state is the strongest any program gives it. `--only PREFIX`
keeps the declarations and constructors declared in files under PREFIX (an
absolute or working-directory-relative path, compared after resolving links
and, on Windows, ignoring case), so a run over tests can leave
out the library they import.
"""

import argparse
import concurrent.futures
import os
import re
import subprocess
import sys
from collections import Counter

ROW = re.compile(
    r'^  (?P<kind>parameter|local|field|global|result) %(?P<id>\d+)(?P<element>\[\])? "(?P<name>(?:[^"\\]|\\.)*)" '
    r': (?P<type>.*?)(?: declared "(?P<file>(?:[^"\\]|\\.)*)":(?P<line>\d+):(?P<column>\d+))?(?P<export> export)? '
    r'(?P<state>present|unknown|nil|optional)(?: reason=(?P<reason>\S+))?(?: from=%(?P<from>\d+(?:\[\])?))?'
    r'(?: at "(?P<at_file>(?:[^"\\]|\\.)*)":(?P<at_line>\d+):(?P<at_column>\d+))?$')
READ = re.compile(r'^  read %(?P<id>\d+(?:\[\])?) (?P<how>plain|narrowed)(?: at "(?P<file>(?:[^"\\]|\\.)*)":(?P<line>\d+):(?P<column>\d+))?$')
INIT = re.compile(r'^  init %(?P<id>\d+) of %(?P<class>\d+) "(?P<name>(?:[^"\\]|\\.)*)" (?P<open>open|final)(?P<rest>.*?)'
                  r'(?: at "(?P<file>(?:[^"\\]|\\.)*)":(?P<line>\d+):(?P<column>\d+))?$')
NOINIT = re.compile(r'^  class %(?P<id>\d+) "(?P<name>(?:[^"\\]|\\.)*)" (?P<open>open|final) no-init(?P<rest>.*?)'
                    r'(?: at "(?P<file>(?:[^"\\]|\\.)*)":(?P<line>\d+):(?P<column>\d+))?$')
USE = re.compile(r'^  init %(?P<id>\d+) (?P<rule>r2|r3) (?P<what>\S+)(?: at "(?P<file>(?:[^"\\]|\\.)*)":(?P<line>\d+):(?P<column>\d+))?$')
UNASSIGNED = re.compile(r' unassigned=%\d+:"((?:[^"\\]|\\.)*)":(reference|value)(:helper)?')
EQUALS = re.compile(r'^  call (?P<kind>operator|written|generated) (?P<state>present|unknown|nil)(?: from=%(?P<from>\d+(?:\[\])?))?'
                    r'(?: at "(?P<file>(?:[^"\\]|\\.)*)":(?P<line>\d+):(?P<column>\d+))?$')

SEEDS = {"nil", "compared-with-nil", "never-stored", "default-nil"}
STRENGTH = {"present": 0, "unknown": 1, "nil": 2, "optional": -1}


def normalized(path, paths=os.path):
    """`path` as a comparable string: absolute, links resolved, and in the
    platform's case and separators (on Windows, `C:\\Temp` and `c:/temp` agree)."""
    return paths.normcase(paths.realpath(path))


def under(path, prefix, paths=os.path):
    """Whether `path` is `prefix` or a file beneath it, compared by `normalized`."""
    path, prefix = normalized(path, paths), normalized(prefix, paths)
    if path == prefix:
        return True
    return path.startswith(prefix if prefix.endswith(paths.sep) else prefix + paths.sep)


def run(neura, path):
    result = subprocess.run([neura, "emit-ir", "--nil-table", path], capture_output=True, text=True)
    if result.returncode != 0:
        return path, None
    return path, result.stdout


class Report:
    def __init__(self, only):
        self.only = list(only)
        self.declarations = {}
        self.reads = {}
        self.constructors = {}
        self.no_init = {}
        self.equals = {}
        self.programs = 0

    def kept(self, file):
        if not self.only:
            return True
        return file is not None and any(under(file, prefix) for prefix in self.only)

    def add(self, listing):
        self.programs += 1
        sections = {"nil_table": [], "nil_reads": [], "nil_equals": [], "constructor_table": []}
        section = None
        for line in listing.splitlines():
            if not line.startswith(" ") and line.endswith(" {") and line[:-2] in sections:
                section = line[:-2]
            elif line == "}":
                section = None
            elif section is not None:
                sections[section].append(line)
        rows = {}
        parsed = []
        for line in sections["nil_table"]:
            match = ROW.match(line)
            if not match:
                raise SystemExit(f"nil-inference: unreadable table row: {line}")
            key = (match["file"], match["line"], match["column"], match["kind"], match["name"], bool(match["element"]))
            rows[match["id"] + (match["element"] or "")] = key
            parsed.append((key, match))
        for key, match in parsed:
            if match["name"].startswith("$") or not self.kept(match["file"]):
                continue
            entry = {
                "state": match["state"], "reason": match["reason"], "export": bool(match["export"]),
                "type": match["type"], "from_key": rows.get(match["from"]) if match["from"] else None,
            }
            prior = self.declarations.get(key)
            if prior is None or STRENGTH[entry["state"]] > STRENGTH[prior["state"]]:
                self.declarations[key] = entry
        for line in sections["nil_reads"]:
            match = READ.match(line)
            if not match or match["id"] not in rows:
                continue
            declaration = rows[match["id"]]
            if not self.kept(declaration[0]):
                continue
            at = (match["file"], match["line"], match["column"], declaration)
            self.reads[at] = self.reads.get(at, True) and match["how"] == "narrowed"
        for line in sections["nil_equals"]:
            match = EQUALS.match(line)
            if not match or not self.kept(match["file"]):
                continue
            at = (match["file"], match["line"], match["column"], match["kind"])
            prior = self.equals.get(at)
            if prior is None or STRENGTH[match["state"]] > STRENGTH[prior]:
                self.equals[at] = match["state"]
        inits = {}
        for line in sections["constructor_table"]:
            use = USE.match(line)
            if use:
                if use["id"] in inits:
                    self.constructors[inits[use["id"]]]["uses"].add(
                        (use["rule"], use["what"], use["file"], use["line"], use["column"]))
                continue
            init = INIT.match(line)
            if init:
                if not self.kept(init["file"]):
                    continue
                key = (init["file"], init["line"], init["column"], init["name"])
                record = self.constructors.setdefault(key, {"open": init["open"] == "open", "unassigned": set(), "uses": set()})
                record["unassigned"].update(UNASSIGNED.findall(init["rest"]))
                inits[init["id"]] = key
                continue
            noinit = NOINIT.match(line)
            if noinit and self.kept(noinit["file"]):
                key = (noinit["file"], noinit["line"], noinit["column"], noinit["name"])
                self.no_init.setdefault(key, set()).update(UNASSIGNED.findall(noinit["rest"]))

    def print(self, failed, show_list):
        out = sys.stdout
        out.write(f"programs analyzed: {self.programs}\n")
        out.write(f"programs that did not compile: {len(failed)}\n")
        states = Counter()
        for (file, line, column, kind, name, element), entry in self.declarations.items():
            states[(entry["state"], "element" if element else kind)] += 1
        out.write("declarations by state and kind:\n")
        for (state, kind), count in sorted(states.items()):
            out.write(f"  {state:8} {kind:10} {count}\n")
        marked = {key: entry for key, entry in self.declarations.items() if entry["state"] == "nil"}
        seeds = sum(1 for entry in marked.values() if entry["reason"] in SEEDS)
        out.write(f"marked (would become optional): {len(marked)}\n")
        out.write(f"  of which elements of arrays and lists: {sum(1 for key in marked if key[5])}\n")
        out.write(f"  seeds: {seeds}; through a flow: {len(marked) - seeds}\n")
        reasons = Counter(entry["reason"] for entry in marked.values())
        out.write("  by reason: " + ", ".join(f"{reason} {count}" for reason, count in sorted(reasons.items())) + "\n")
        out.write(f"  exported (author rows when in a public library module): {sum(1 for entry in marked.values() if entry['export'])}\n")
        optional = sum(1 for entry in self.declarations.values() if entry["state"] == "optional")
        out.write(f"declarations typed Optional<C> (become C? by spelling): {optional}\n")
        plain = [at for at, narrowed in self.reads.items() if not narrowed and at[3] in marked]
        narrowed = [at for at, narrowed_read in self.reads.items() if narrowed_read and at[3] in marked]
        out.write(f"receiver reads of marked declarations: {len(plain) + len(narrowed)}; "
                  f"proved present today {len(narrowed)}; need a narrowing, ?. or as C: {len(plain)}\n")
        for kind in ("operator", "written", "generated"):
            calls = [at for at in self.equals if at[3] == kind]
            maybe = [at for at in calls if self.equals[at] != "present"]
            out.write(f"equals calls ({kind}): {len(calls)}; with an argument that can be nil or unknown: {len(maybe)}\n")
        unassigned = [(kind, helper) for record in self.constructors.values() for _, kind, helper in record["unassigned"]]
        reference = sum(1 for kind, helper in unassigned if kind == "reference" and not helper)
        value = sum(1 for kind, helper in unassigned if kind == "value" and not helper)
        helped = sum(1 for kind, helper in unassigned if helper)
        out.write(f"constructors: {len(self.constructors)}\n")
        out.write(f"  fields a constructor path leaves unassigned (R1): reference {reference}, value {value}; "
                  f"assigned in a helper (author rows) {helped}\n")
        no_init_reference = sum(1 for fields in self.no_init.values() for _, kind, _ in fields if kind == "reference")
        no_init_value = sum(1 for fields in self.no_init.values() for _, kind, _ in fields if kind == "value")
        out.write(f"  classes without init whose fields have no initializer: {len(self.no_init)} "
                  f"(fields: reference {no_init_reference}, value {no_init_value})\n")
        r2 = [key for key, record in self.constructors.items() if any(use[0] == "r2" for use in record["uses"])]
        r3 = [key for key, record in self.constructors.items() if any(use[0] == "r3" for use in record["uses"])]
        r3_open = [key for key in r3 if self.constructors[key]["open"]]
        out.write(f"  constructors with a use of a partial instance (R2): {len(r2)}\n")
        base = [key for key, record in self.constructors.items() if any(use[1] == "in-base-initializer" for use in record["uses"])]
        out.write(f"    of which use instance in the arguments of super.init: {len(base)}\n")
        out.write(f"  constructors of open classes that dispatch on or pass instance after that point (R3): {len(r3_open)}\n")
        if show_list:
            out.write("marked declarations:\n")
            for key in sorted(marked, key=lambda k: tuple(str(part) for part in k)):
                entry = marked[key]
                file, line, column, kind, name, element = key
                origin = ""
                if entry.get("from_key"):
                    f = entry["from_key"]
                    origin = f" from {f[4]}{'[]' if f[5] else ''} ({f[0]}:{f[1]}:{f[2]})"
                out.write(f"  {file}:{line}:{column} {kind} {name}{'[]' if element else ''} : {entry['type']}"
                          f"{' export' if entry['export'] else ''} {entry['reason']}{origin}\n")
            out.write("constructors with r2 or r3 uses:\n")
            for key in sorted(set(r2) | set(r3_open)):
                record = self.constructors[key]
                for use in sorted(record["uses"], key=lambda u: tuple(str(p) for p in u)):
                    out.write(f"  {key[0]}:{key[1]}:{key[2]} {key[3]} {use[0]} {use[1]} at {use[2]}:{use[3]}:{use[4]}\n")
            out.write("unassigned fields:\n")
            for key in sorted(self.constructors):
                for name, kind, helper in sorted(self.constructors[key]["unassigned"]):
                    out.write(f"  {key[0]}:{key[1]}:{key[2]} {key[3]} {name} {kind}{' helper' if helper else ''}\n")
            out.write("equals calls with an argument that can be nil:\n")
            for at in sorted(self.equals, key=lambda a: tuple(str(p) for p in a)):
                if self.equals[at] == "nil":
                    out.write(f"  {at[0]}:{at[1]}:{at[2]} {at[3]}\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--neura", help="the neura executable that runs emit-ir")
    parser.add_argument("--listing", nargs="*", default=[], help="listings written by emit-ir --nil-table")
    parser.add_argument("--only", action="append", default=[], help="keep declarations under this path")
    parser.add_argument("--list", action="store_true", help="list the marked declarations and the constructors")
    parser.add_argument("--jobs", type=int, default=1)
    parser.add_argument("files", nargs="*")
    args = parser.parse_args()
    report = Report(args.only)
    failed = []
    for listing in args.listing:
        with open(listing, encoding="utf-8") as handle:
            report.add(handle.read())
    if args.files:
        if not args.neura:
            parser.error("--neura is needed to analyze source files")
        with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
            for path, listing in pool.map(lambda f: run(args.neura, f), sorted(args.files)):
                if listing is None:
                    failed.append(path)
                else:
                    report.add(listing)
    report.print(failed, args.list)


if __name__ == "__main__":
    main()
