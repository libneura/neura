"""Run the template checker on the shared attribute cases (attribute-cases.json).

The browser DOM host runs the same file (dom-test.mjs, through browser.py), so a rule changed on one side only
fails that side's run. Each case becomes a template: the accepted cases of an element are written into one
template, which must check; each refused case is a template of its own, which must fail with one of the
diagnostics that refuse an attribute.

Usage: attribute-cases.py --neura <binary>
"""

import argparse
import json
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

HERE = Path(__file__).resolve().parent
# The diagnostics that refuse an attribute name or value: a refused case that fails with another one (a nesting
# or asset error) does not show the rule, so it is a fault of the case.
REFUSALS = {"E0245", "E0250", "E0251", "E1002", "E1007", "E1014"}
MARK = re.compile(r"\[\[(.*?)\]\]", re.S)


def srcset_cases(entries):
    """The cases of the srcset table: each value as written, and with each marked URL replaced by data:x."""
    cases = []
    for entry in entries:
        marked = entry["value"]
        spans = []
        plain = ""
        last = 0
        for match in MARK.finditer(marked):
            plain += marked[last:match.start()]
            spans.append((len(plain), len(plain) + len(match.group(1))))
            plain += match.group(1)
            last = match.end()
        plain += marked[last:]
        note = entry.get("note", "")
        cases.append({"element": "img", "svg": False, "name": "srcset", "value": plain,
                      "accept": entry.get("accept", True), "note": note})
        for begin, end in spans:
            cases.append({"element": "img", "svg": False, "name": "srcset",
                          "value": plain[:begin] + "data:x" + plain[end:], "accept": False,
                          "note": f"{note} (data: as candidate {plain[begin:end]!r})"})
    return cases


def load(path):
    document = json.loads(path.read_text(encoding="utf-8"))
    return document.get("cases", []) + srcset_cases(document.get("srcset", []))


def quoted(value):
    """A template attribute value: references for '&', '"' and the control characters."""
    def character(c):
        if c in '&"' or ord(c) < 0x20 or ord(c) == 0x7f:
            return f"&#{ord(c)};"
        return c
    return '"' + "".join(map(character, value)) + '"'


def attribute(case):
    if case.get("bare"):
        return case["name"]
    return f"{case['name']}={quoted(case['value'])}"


# The elements around an element so that the template is valid HTML, and what an element needs itself.
PARENTS = {
    "li": ["ul"], "dt": ["dl"], "dd": ["dl"], "figcaption": ["figure"], "rt": ["ruby"], "rp": ["ruby"],
    "source": ["picture"], "track": ["video"], "caption": ["table"], "colgroup": ["table"], "col": ["table", "colgroup"],
    "thead": ["table"], "tbody": ["table"], "tfoot": ["table"], "tr": ["table", "tbody"],
    "th": ["table", "tbody", "tr"], "td": ["table", "tbody", "tr"], "option": ["select"], "optgroup": ["select"],
    "legend": ["fieldset"], "summary": ["details"],
}
# The static id of a form written in every template, which a case's for or form attribute may name.
FORM = "case-form"
VOID = {"br", "hr", "img", "input", "source", "track", "wbr", "col"}


def element(case):
    """The element of a case with its attribute; an SVG element goes inside an svg element."""
    name = case["element"]
    extra = ['alt=""'] if name == "img" and case["name"] != "alt" else []
    opening = " ".join([name, *extra, attribute(case)])
    if case["svg"]:
        inner = f"<{opening}></{name}>"
        return inner if name == "svg" else f"<svg>{inner}</svg>"
    inner = f"<{opening}>" if name in VOID else f"<{opening}></{name}>"
    for parent in reversed(PARENTS.get(name, [])):
        inner = f"<{parent}>{inner}</{parent}>"
    return inner


def template(rows):
    """A source file whose template holds one row per line, so that an error's line names its case."""
    lines = ["let view = html() {", f'<div><form id="{FORM}"></form>']
    lines += rows
    lines += ["</div>", "};"]
    return "\n".join(lines) + "\n", 3


def check(neura, directory, name, rows):
    source, first = template(rows)
    path = directory / f"{name}.nra"
    path.write_text(source, encoding="utf-8")
    result = subprocess.run([str(neura), "check", str(path)], capture_output=True, text=True, encoding="utf-8",
                            errors="replace", timeout=120)
    codes = set(re.findall(r"error\[(E\d{4})\]", result.stderr))
    lines = [int(number) - first for number in re.findall(rf"{re.escape(path.name)}:(\d+):", result.stderr)]
    return result.returncode, codes, lines, result.stderr


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--neura", required=True, type=Path)
    parser.add_argument("--cases", type=Path, default=HERE / "attribute-cases.json")
    arguments = parser.parse_args()
    cases = load(arguments.cases)
    failures = []
    with TemporaryDirectory(prefix="neura-attribute-cases-") as work:
        directory = Path(work)
        accepted = [case for case in cases if case["accept"]]
        groups = {}
        for case in accepted:
            groups.setdefault((case["element"], case["svg"], case.get("group", "")), []).append(case)
        for index, ((name, svg, _), members) in enumerate(sorted(groups.items())):
            # One element per case, each on its own line.
            rows = [element(case) for case in members]
            status, codes, lines, stderr = check(arguments.neura, directory, f"accept{index}", rows)
            if status != 0:
                named = {members[line].get("note") or json.dumps(members[line]) for line in lines
                         if 0 <= line < len(members)}
                failures.append(f"refused, expected to check: {sorted(named) or name}\n{stderr}")
        for index, case in enumerate(case for case in cases if not case["accept"]):
            status, codes, _, stderr = check(arguments.neura, directory, f"refuse{index}",
                                             [element(case)])
            if status == 0:
                failures.append(f"checked, expected a refusal: {json.dumps(case)}")
            elif not codes & REFUSALS:
                failures.append(f"refused for another reason: {json.dumps(case)}\n{stderr}")
    for failure in failures:
        print(failure, file=sys.stderr)
    print(f"{len(cases)} cases, {len(failures)} failures")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
