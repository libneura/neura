"""Check that the DOM host's template rules equal the template checker's.

The browser host (hosts/web/dom.mjs) refuses the elements, attribute names, URL values, events and DOM properties
that the template checker refuses, so that an image the compiler did not check gets no further. Both sides hold
their own copy of the rules; this check reads both and fails when they differ, or when a rule it reads can no
longer be found on either side. The rules written as code (the URL tests, the srcset split, the name and value
checks) cannot be compared this way; the check keeps a digest of each piece, without its comments and diagnostic
messages, and fails when one changes, so that the change is made on both sides. It also fails when the host's
write() stops calling the name and value checks on an attribute operation. A rule written outside these pieces is
covered by the shared cases in attribute-cases.json, which attribute-cases.py runs on the checker, and
host-node-test.mjs (in Node) and dom-test.mjs (in browsers) on the host. This check reads source; it runs neither
side. The checker's rules are in src/neura-ir/html_bindings.inc, the srcset and prefix
rules of src/neura-ir/lowering_ui.inc, the attribute spelling rules of src/parser/html_template.cpp and
src/parser/html_tables.inc, and the scheme list of ui.url in stdlib/std/ui.nra.
"""

import argparse
import hashlib
from pathlib import Path
import re
import sys

TOKEN = re.compile(r'"((?:[^"\\]|\\.)*)"|//[^\n]*|/\*.*?\*/|\b(true|false)\b|([\[\]{}(),;])|[A-Za-z_$][\w$]*|\S',
                   re.S)


class Missing(Exception):
    pass


def tokens(text):
    """String literals, booleans and brackets up to a top-level ';'. Adjacent string literals (C++) and string
    literals joined by '+' (JavaScript) are one string."""
    result = []
    depth = 0
    after_string = False
    for match in TOKEN.finditer(text):
        string, boolean, punctuation = match.groups()
        word = match.group(0)
        if word.startswith(("//", "/*")):
            continue
        if string is not None:
            if after_string:
                result[-1] = (result[-1][0] + string,)
            else:
                result.append((string,))
            after_string = True
            continue
        if word == "+" and after_string:
            continue
        after_string = False
        if boolean:
            result.append(boolean == "true")
        elif punctuation:
            if punctuation == ";" and depth == 0:
                return result
            depth += punctuation in "[{("
            depth -= punctuation in "]})"
            result.append(punctuation)
    raise Missing("no ';' ends the declaration")


def tree(items):
    """Nest the bracket groups of a token list."""
    stack = [[]]
    for item in items:
        if item in ("[", "{", "("):
            stack.append([])
        elif item in ("]", "}", ")"):
            group = stack.pop()
            stack[-1].append(group)
        elif item != ",":
            stack[-1].append(item[0] if isinstance(item, tuple) else item)
    return stack[0]


def atoms(node):
    if isinstance(node, list):
        return [atom for child in node for atom in atoms(child)]
    return [node]


def declaration(text, pattern, where):
    match = re.search(pattern, text)
    if match is None:
        raise Missing(f"{where}: cannot find {pattern!r}")
    return tokens(text[match.end():])


def words(text, pattern, where):
    strings = [atom for atom in atoms(tree(declaration(text, pattern, where))) if isinstance(atom, str)]
    if not strings:
        raise Missing(f"{where}: {pattern!r} holds no names")
    return set(" ".join(strings).split())


def entries(text, pattern, where):
    """The flattened entries of the first bracket group, depth first, whose members each start with a string."""
    pending = [node for node in tree(declaration(text, pattern, where)) if isinstance(node, list)]
    while pending:
        node = pending.pop(0)
        if node and all(isinstance(child, list) and child and isinstance(child[0], str) for child in node):
            return [atoms(child) for child in node]
        pending[:0] = [child for child in node if isinstance(child, list)]
    raise Missing(f"{where}: {pattern!r} holds no entries")


def found(pattern, text, where, flags=0):
    values = re.findall(pattern, text, flags)
    if not values:
        raise Missing(f"{where}: cannot find {pattern!r}")
    return set(values)


def section(text, start, end, where):
    begin = text.find(start)
    if begin < 0:
        raise Missing(f"{where}: cannot find {start!r}")
    finish = text.find(end, begin + len(start))
    if finish < 0:
        raise Missing(f"{where}: cannot find {end!r} after {start!r}")
    return text[begin:finish]


def split_names(entry):
    return entry[0], set(" ".join(entry[1:]).split())


def checker_rules(root):
    bindings_path = "src/neura-ir/html_bindings.inc"
    bindings = (root / bindings_path).read_text(encoding="utf-8")
    lowering = (root / "src/neura-ir/lowering_ui.inc").read_text(encoding="utf-8")
    parser = (root / "src/parser/html_template.cpp").read_text(encoding="utf-8")
    tables = (root / "src/parser/html_tables.inc").read_text(encoding="utf-8")
    library = (root / "stdlib/std/ui.nra").read_text(encoding="utf-8")
    view = r"constexpr std::string_view {} ="
    rules = {name: words(bindings, view.format(name), bindings_path)
             for name in ("html_elements", "svg_elements", "global_attributes", "svg_presentation", "url_attributes",
                          "presentation_functions")}
    rules["html_attributes"] = dict(map(split_names, entries(bindings, r"\bhtml\[\] = ", bindings_path)))
    rules["svg_attributes"] = dict(map(split_names, entries(bindings, r"\bsvg_attributes\[\] = ", bindings_path)))
    rules["events"] = {entry[0]: (entry[2], entry[3]) for entry in entries(bindings, r"\bevents\[\] = ", bindings_path)}
    rules["event_elements"] = {entry[0]: set(entry[4].split())
                               for entry in entries(bindings, r"\bevents\[\] = ", bindings_path) if len(entry) > 4}
    rules["properties"] = {entry[0]: ("boolean" if entry[2] else "string", set(entry[1].split()))
                           for entry in entries(bindings, r"\bproperties\[\] = ", bindings_path)}
    allowed_url = section(bindings, "bool allowed_url(", "\n}\n", bindings_path)
    rules["url_schemes"] = set(" ".join(found(r'contains\("([^"]*)", scheme\)', allowed_url, bindings_path)).split())
    srcset = section(lowering, 'if (attribute.name == "srcset") {', "throw Diagnostic", "lowering_ui.inc")
    rules["srcset_refused_schemes"] = found(r'scheme == "([^"]+)"', srcset, "lowering_ui.inc")
    require = section(lowering, "void require_attribute(", "wrong_name(attribute", "lowering_ui.inc")
    rules["attribute_prefixes"] = found(r'starts_with_name\(name, "([^"]+)"\)', require, "lowering_ui.inc")
    cased = section(tables, "std::string_view svg_cased_spelling(", "\n}\n", "html_tables.inc")
    rules["svg_cased_attributes"] = found(r'"([^"]+)"', cased, "html_tables.inc")
    # The parser's list is exactly the names with a capital in the SVG attribute tables.
    rules["svg_cased_in_tables"] = {name for names in rules["svg_attributes"].values() for name in names
                                    if name != name.lower()}
    url = section(library, "export let url = func(", "return new Url(text);", "stdlib/std/ui.nra")
    rules["ui_url_schemes"] = found(r'scheme != "([^"]+)"', url, "stdlib/std/ui.nra")
    # The spelling of an attribute name: a letter, then letters, digits, '_', '-' and, kept by the name, '.'.
    for anchor in ("bool name_char(char c) { return letter(c) || digit(c) || c == '_' || c == '-'; }",
                   "while (name_char(peek()) || (attribute && (peek() == ':' || peek() == '.'))) ++offset_;",
                   "if (spelling.empty() || (!letter(spelling.front()) && !(component && spelling.front() == '_')))"):
        if anchor not in parser:
            raise Missing(f"html_template.cpp: the attribute name rule changed; cannot find {anchor!r}")
    return rules


# Rules held in code rather than in tables. Each entry is a piece of code on one side, the digest of its text
# (comments and diagnostic messages removed, whitespace collapsed; see `normalized`), and the function on the other
# side to compare with when it changes. Update a digest, shown by --print-digests, only after making both sides agree
# again. The digests see a change to these pieces only: a rule written elsewhere is caught by the shared cases
# (attribute-cases.json), which the checker and the host both run.
CODE = [
    ("src/neura-ir/html_bindings.inc", "bool contains(", None, "faa74a94a99dcc68", "allowedAttribute in dom.mjs"),
    ("src/neura-ir/html_bindings.inc", "bool allowed_url(", None, "85f1fb92f7f7e8b5", "allowedUrl in dom.mjs"),
    ("src/neura-ir/html_bindings.inc", "std::optional<std::string> refused_presentation(", None, "ac97426e973f3332", "allowedPresentation in dom.mjs"),
    ("src/parser/html_template.cpp", "bool lower(char c)", "bool word_char(", "a47c364c367ea599", "allowedAttribute in dom.mjs"),
    ("src/parser/html_template.cpp", "std::string_view name(bool attribute = false)", None, "03c293668ece1f5e",
     "allowedAttribute in dom.mjs"),
    ("src/parser/html_template.cpp", "TemplateAttribute attribute(bool svg, bool component)", None, "7e6f141d1b5273e9", "allowedAttribute in dom.mjs"),
    ("src/parser/html_template.cpp", "std::vector<std::pair<std::size_t, std::size_t>> srcset_urls(", None, "c39c55fc3d18f522",
     "srcsetUrls in dom.mjs"),
    ("src/parser/html_tables.inc", "std::string_view svg_cased_spelling(", None, "a5433ed5a1e001b6", "allowedAttribute in dom.mjs"),
    ("src/parser/html_tables.inc", "bool svg_cased_attribute(", None, "631c16b7129c8f84", "allowedAttribute in dom.mjs"),
    ("src/neura-ir/lowering_ui.inc", "static bool starts_with_name(", None, "2a4246ffebf10b0a", "allowedAttribute in dom.mjs"),
    ("src/neura-ir/lowering_ui.inc", "void require_attribute(", None, "1ec61e3b5e5b5a3a", "allowedAttribute in dom.mjs"),
    ("src/neura-ir/lowering_ui.inc", "void static_attribute(", None, "e378a5d6b4ea702a", "allowedAttributeValue in dom.mjs"),
    ("src/neura-ir/lowering_ui.inc", "Json bind_attribute(", None, "831ff17dc9c6cf58",
     "allowedAttribute and allowedAttributeValue in dom.mjs"),
    ("stdlib/std/ui.nra", "export let url = func(", None, "6e4e5f269630d5c9", "allowedUrl in dom.mjs"),
    ("hosts/web/dom.mjs", "function allowedUrl(", None, "1aceb2cf058c713e", "allowed_url in html_bindings.inc and url in stdlib/std/ui.nra"),
    ("hosts/web/dom.mjs", "function allowedPresentation(", None, "653f97fbb3620ebb", "refused_presentation in html_bindings.inc"),
    ("hosts/web/dom.mjs", "function allowedAttribute(", None, "e470fc7a29ba8f66",
     "require_attribute in lowering_ui.inc and attribute in html_template.cpp"),
    ("hosts/web/dom.mjs", "function allowedAttributeValue(", None, "17191fcb8974004f", "static_attribute in lowering_ui.inc"),
    ("hosts/web/dom.mjs", "function srcsetUrls(", None, "342703c597a3086d", "srcset_urls in html_template.cpp"),
    ("hosts/web/dom.mjs", "    write(op) {", None, "1360d0babaee6765", "bind_attribute in lowering_ui.inc"),
]
# The calls that the host's write() makes for every attribute operation; the digests alone would let a change
# that drops one of them pass once its digest is updated.
WRITE_CALLS = ('check(allowedAttribute(record, op.name), ',
               'if (op.value !== null) check(allowedAttributeValue(record, op.name, op.value), ')
# The tables of html_bindings.inc. The host has no copy of the value types (boolean and numeric attributes): it
# cannot tell a static attribute from a dynamic one, and a static value is not typed.
BINDING_TABLES = {"html_elements", "svg_elements", "global_attributes", "svg_presentation", "boolean_attributes",
                  "numeric_attributes", "url_attributes", "presentation_functions"}


def skip_literal(text, at):
    """The index after the string or character literal that starts at `at`."""
    quote = text[at]
    at += 1
    while at < len(text) and text[at] != quote:
        at += 2 if text[at] == "\\" else 1
    return at + 1


def piece(text, start, end, where):
    begin = text.find(start)
    if begin < 0:
        raise Missing(f"{where}: cannot find {start!r}")
    if end is not None:
        finish = text.find(end, begin + len(start))
        if finish < 0:
            raise Missing(f"{where}: cannot find {end!r} after {start!r}")
        return text[begin:finish]
    # Count braces outside string and character literals.
    depth = 0
    at = text.index("{", begin)
    while at < len(text):
        if text[at] in "'\"":
            at = skip_literal(text, at)
            continue
        if text[at] in "{}":
            depth += 1 if text[at] == "{" else -1
            if depth == 0:
                return text[begin:at + 1]
        at += 1
    raise Missing(f"{where}: {start!r} does not end")


def without_comments(text):
    out = []
    at = 0
    while at < len(text):
        if text[at] in "'\"":
            end = skip_literal(text, at)
            out.append(text[at:end])
            at = end
        elif text.startswith("//", at):
            at = text.find("\n", at) % (len(text) + 1)
        elif text.startswith("/*", at):
            at = text.index("*/", at) + 2
        else:
            out.append(text[at])
            at += 1
    return "".join(out)


def call_arguments(text, open_at):
    """The top-level arguments of the call whose '(' is at `open_at`, as (begin, end) pairs, and its ')'."""
    spans = []
    depth = 0
    begin = open_at + 1
    at = open_at + 1
    while True:
        c = text[at]
        if c in "'\"":
            at = skip_literal(text, at)
            continue
        if c in "([{":
            depth += 1
        elif c in ")]}":
            if depth == 0:
                spans.append((begin, at))
                return spans, at
            depth -= 1
        elif c == "," and depth == 0:
            spans.append((begin, at))
            begin = at + 1
        at += 1


def literal(text, span):
    value = text[span[0]:span[1]].strip()
    return len(value) >= 2 and value[0] == value[-1] == '"'


def normalized(text):
    """A piece of rule code without its comments and diagnostic messages: the label and help of a C++ Diagnostic,
    its message, and the message of the host's check()."""
    text = without_comments(text)
    for name in (".label(", ".help("):
        while (at := text.find(name)) >= 0:
            _, close = call_arguments(text, at + len(name) - 1)
            text = text[:at] + text[close + 1:]
    for name, which in (("Diagnostic(", 1), ("check(", -1)):
        at = 0
        while (at := text.find(name, at)) >= 0:
            open_at = at + len(name) - 1
            at = open_at + 1
            if at > len(name) and (text[open_at - len(name)].isalnum() or text[open_at - len(name)] == "_"):
                continue
            spans, _ = call_arguments(text, open_at)
            if len(spans) >= 2 and literal(text, spans[which]):
                begin, end = spans[which]
                text = text[:begin] + ' ""' + text[end:]
    return " ".join(text.split())


def digest(text):
    return hashlib.sha256(normalized(text).encode()).hexdigest()[:16]


def code_changes(root, print_digests=False):
    problems = []
    for path, start, end, expected, counterpart in CODE:
        observed = digest(piece((root / path).read_text(encoding="utf-8"), start, end, path))
        if print_digests:
            print(f"{observed}  {path}: {start}")
        if observed != expected:
            problems.append(f"{path}: {start!r} changed; make {counterpart} agree, then update its digest in this "
                            "check (--print-digests shows it)")
    host = (root / "hosts/web/dom.mjs").read_text(encoding="utf-8")
    write = piece(host, "    write(op) {", None, "hosts/web/dom.mjs")
    branch = write[write.find('if (op.op === "attribute") {'):]
    branch = branch[:branch.find("} else if")]
    for call in WRITE_CALLS:
        if call not in branch:
            problems.append(f"hosts/web/dom.mjs: write() no longer calls {call.strip()} on an attribute operation")
    bindings = (root / "src/neura-ir/html_bindings.inc").read_text(encoding="utf-8")
    tables = set(re.findall(r"constexpr std::string_view (\w+) =", bindings))
    if tables != BINDING_TABLES:
        problems.append(f"src/neura-ir/html_bindings.inc: the tables changed (new {sorted(tables - BINDING_TABLES)}, "
                        f"gone {sorted(BINDING_TABLES - tables)}); mirror a new rule in dom.mjs and this check")
    return problems


def host_rules(root):
    path = "hosts/web/dom.mjs"
    host = (root / path).read_text(encoding="utf-8")
    const = r"\bconst {} = "
    rules = {name.lower(): words(host, const.format(name), path)
             for name in ("HTML_ELEMENTS", "SVG_ELEMENTS", "GLOBAL_ATTRIBUTES", "SVG_PRESENTATION", "URL_ATTRIBUTES",
                          "URL_SCHEMES", "SRCSET_REFUSED_SCHEMES", "SVG_CASED_ATTRIBUTES", "ATTRIBUTE_PREFIXES",
                          "PRESENTATION_FUNCTIONS")}
    rules["html_attributes"] = dict(map(split_names, entries(host, const.format("HTML_ATTRIBUTES"), path)))
    rules["svg_attributes"] = dict(map(split_names, entries(host, const.format("SVG_ATTRIBUTES"), path)))
    rules["events"] = {entry[0]: (entry[1], entry[2]) for entry in entries(host, const.format("EVENTS"), path)}
    rules["event_elements"] = {entry[0]: set(entry[1:])
                               for entry in entries(host, const.format("EVENT_ELEMENTS"), path)}
    rules["properties"] = {entry[0]: (entry[1], set(entry[2:]))
                           for entry in entries(host, const.format("PROPERTIES"), path)}
    if "/^[A-Za-z][A-Za-z0-9_.-]*$/u.test(name)" not in host:
        raise Missing(f"{path}: the attribute name rule changed")
    return rules


def show(value):
    if isinstance(value, set):
        return "{" + ", ".join(sorted(value)) + "}"
    if isinstance(value, tuple):
        return "(" + ", ".join(map(show, value)) + ")"
    return repr(value)


# Checker rules compared with a host table of another name.
ALIASES = {"ui_url_schemes": "url_schemes", "svg_cased_in_tables": "svg_cased_attributes"}


def compare(checker, host):
    problems = []
    for name, expected in checker.items():
        if name in ALIASES:
            name, observed = f"{ALIASES[name]} ({name})", host[ALIASES[name]]
        else:
            observed = host[name]
        if observed == expected:
            continue
        if isinstance(expected, set) and isinstance(observed, set):
            problems.append(f"{name}: only the checker has {sorted(expected - observed)}, "
                            f"only the host has {sorted(observed - expected)}")
        else:
            keys = sorted(set(expected) | set(observed))
            differing = [key for key in keys if expected.get(key) != observed.get(key)]
            for key in differing:
                problems.append(f"{name}[{key}]: the checker has {show(expected.get(key))}, "
                                f"the host {show(observed.get(key))}")
    return problems


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[3],
                        help="the repository to read (default: this one)")
    parser.add_argument("--print-digests", action="store_true", help="print the digest of each piece of rule code")
    arguments = parser.parse_args()
    try:
        checker = checker_rules(arguments.root)
        host = host_rules(arguments.root)
        problems = compare(checker, host) + code_changes(arguments.root, arguments.print_digests)
    except (Missing, IndexError) as error:
        print(f"cannot read a rule: {error}", file=sys.stderr)
        return 1
    for problem in problems:
        print(problem, file=sys.stderr)
    if problems:
        print("hosts/web/dom.mjs and the template checker disagree; change both together", file=sys.stderr)
        return 1
    print(f"{len(checker)} rule tables agree; {len(CODE)} pieces of rule code are unchanged")
    return 0


if __name__ == "__main__":
    sys.exit(main())
