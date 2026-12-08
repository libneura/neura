"""Check that the DOM host's template rules equal the template checker's.

The browser host (hosts/web/dom.mjs) refuses the elements, attribute names, URL values, events and DOM properties
that the template checker refuses, so that an image the compiler did not check gets no further. Both sides hold
their own copy of the rules; this check reads both and fails when they differ, or when a rule it reads can no
longer be found on either side. The checker's rules are in src/neura-ir/html_bindings.inc, the srcset and prefix
rules of src/neura-ir/lowering_ui.inc, the attribute spelling rules of src/parser/html_template.cpp, and the
scheme list of ui.url in stdlib/std/ui.nra.
"""

import argparse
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
    library = (root / "stdlib/std/ui.nra").read_text(encoding="utf-8")
    view = r"constexpr std::string_view {} ="
    rules = {name: words(bindings, view.format(name), bindings_path)
             for name in ("html_elements", "svg_elements", "global_attributes", "svg_presentation", "url_attributes")}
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
    attribute = section(parser, "TemplateAttribute attribute(bool svg)", "const auto next = offset_;",
                        "html_template.cpp")
    rules["svg_cased_attributes"] = found(r'svg && spelling == "([^"]+)"', attribute, "html_template.cpp")
    url = section(library, "export let url = func(", "return new Url(text);", "stdlib/std/ui.nra")
    rules["ui_url_schemes"] = found(r'scheme != "([^"]+)"', url, "stdlib/std/ui.nra")
    # The spelling of an attribute name: a letter, then letters, digits, '_', '-' and, kept by the name, '.'.
    for anchor in ("bool name_char(char c) { return letter(c) || digit(c) || c == '_' || c == '-'; }",
                   "while (name_char(peek()) || (attribute && (peek() == ':' || peek() == '.'))) ++offset_;",
                   "if (spelling.empty() || !letter(spelling.front()))"):
        if anchor not in parser:
            raise Missing(f"html_template.cpp: the attribute name rule changed; cannot find {anchor!r}")
    return rules


def host_rules(root):
    path = "hosts/web/dom.mjs"
    host = (root / path).read_text(encoding="utf-8")
    const = r"\bconst {} = "
    rules = {name.lower(): words(host, const.format(name), path)
             for name in ("HTML_ELEMENTS", "SVG_ELEMENTS", "GLOBAL_ATTRIBUTES", "SVG_PRESENTATION", "URL_ATTRIBUTES",
                          "URL_SCHEMES", "SRCSET_REFUSED_SCHEMES", "SVG_CASED_ATTRIBUTES", "ATTRIBUTE_PREFIXES")}
    rules["html_attributes"] = dict(map(split_names, entries(host, const.format("HTML_ATTRIBUTES"), path)))
    rules["svg_attributes"] = dict(map(split_names, entries(host, const.format("SVG_ATTRIBUTES"), path)))
    rules["events"] = {entry[0]: (entry[1], entry[2]) for entry in entries(host, const.format("EVENTS"), path)}
    rules["event_elements"] = {entry[0]: set(entry[1:]) for entry in entries(host, const.format("EVENT_ELEMENTS"), path)}
    rules["properties"] = {entry[0]: (entry[1], set(entry[2:])) for entry in entries(host, const.format("PROPERTIES"), path)}
    if "/^[A-Za-z][A-Za-z0-9_.-]*$/u.test(name)" not in host:
        raise Missing(f"{path}: the attribute name rule changed")
    return rules


def show(value):
    if isinstance(value, set):
        return "{" + ", ".join(sorted(value)) + "}"
    if isinstance(value, tuple):
        return "(" + ", ".join(map(show, value)) + ")"
    return repr(value)


def compare(checker, host):
    problems = []
    for name, expected in checker.items():
        if name == "ui_url_schemes":
            name, observed = "url_schemes (ui.url)", host["url_schemes"]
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
    arguments = parser.parse_args()
    try:
        checker = checker_rules(arguments.root)
        host = host_rules(arguments.root)
    except (Missing, IndexError) as error:
        print(f"cannot read a rule: {error}", file=sys.stderr)
        return 1
    problems = compare(checker, host)
    for problem in problems:
        print(problem, file=sys.stderr)
    if problems:
        print("hosts/web/dom.mjs and the template checker disagree; change both together", file=sys.stderr)
        return 1
    print(f"{len(checker)} rule tables agree")
    return 0


if __name__ == "__main__":
    sys.exit(main())
