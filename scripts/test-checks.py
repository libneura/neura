#!/usr/bin/env python3
"""Test the repository's check scripts.

`check-docs.py`, `check-workflows.py`, `check-test-report.py`, `check-test-inventory.py`,
`generate-wiki.py`, `check-doc-examples.py`, `check-diagnostics.py`, and
`build-site.py` gate pull
requests, so each must accept valid input and reject each kind of problem it
exists to find. The migration scripts (`check-expectation-shift.py`, the image
reading of `check-migration-images.py`, and the source finding and report
reading of `migrate.py`, and the rename of `rename-collections.py`) are tested here on their own
inputs, which need no build. This script runs them on small inputs built in a temporary
directory and compares the exit status and the reported problem.

The exit status is 0 when every case behaves as expected and 1 otherwise.
"""

from __future__ import annotations

import hashlib
import importlib.util
import io
import json
import os
import re
import struct
import subprocess
import sys
import tempfile
from contextlib import redirect_stdout
from pathlib import Path

SCRIPTS = Path(__file__).resolve().parent
COMMIT = "0123456789abcdef0123456789abcdef01234567"
WIKI = "https://github.com/example/project/wiki"
BLOB = "https://github.com/example/project/blob/main"

WORKFLOW = f"""\
name: Example

on:
  pull_request:
  push:
    branches:
      - main

permissions:
  contents: read

concurrency:
  group: example
  cancel-in-progress: true

jobs:
  build:
    runs-on: ubuntu-24.04
    timeout-minutes: 10
    steps:
      - name: Check out
        uses: actions/checkout@{COMMIT} # v1.0.0
        with:
          persist-credentials: false
      - run: make

  call:
    uses: ./.github/workflows/reusable.yml
"""

PAGE = """\
# Title

## Integer arithmetic

### 9.3 `ArrayList<T>`

## Twice

## Twice

```sh
# not a heading
```
"""

HOME = f"""\
<!doctype html>
<html lang="en">
<head>
<title>Example</title>
<link rel="stylesheet" href="assets/site.css">
<link rel="canonical" href="https://example.com/">
</head>
<body>
<h1 id="start">Example</h1>
<a href="#start">a</a> <a href="./">b</a> <a href="guide/">c</a> <a href="guide/index.html#part">d</a>
<a href="https://example.com/x">e</a> <a href="{BLOB}/docs/A.md">f</a> <a href="{WIKI}/Page">g</a>
<a href="mailto:someone@example.com">h</a> <a href="#top">i</a>
<img src="assets/logo.png" srcset="assets/logo.png 2x" alt="">
<img src="data:image/gif;base64,R0lGODlhAQABAAAAACw=" alt="">
<pre data-source="examples/hello.nra"><code><b>let</b> x = 1 &lt; 2;
</code></pre>
</body>
</html>
"""

STYLES = """\
/* url("in-a-comment.png") is not a reference */
body { background: url("logo.png"); }
"""

SITE = {
    "site/index.html": HOME,
    "site/404.html": '<!doctype html>\n<html lang="en">\n<head>\n<title>Missing</title>\n</head>\n'
                     '<body><a href="./">home</a></body>\n</html>\n',
    "site/assets/site.css": STYLES,
    "site/assets/logo.png": "image",
    "site/guide/index.html": '<link rel="stylesheet" href="../assets/site.css">\n<h2 id="part">Part</h2>\n'
                             '<a href="../index.html#start">up</a>\n',
    "docs/A.md": PAGE,
    "wiki/Page.md": PAGE,
    "examples/hello.nra": "let x = 1 < 2;\n",
}

# The repository documents a site publishes: site/contents.toml lists them, and partials hold shared parts.
CONTENTS = """\
title = "Documents"
[[sections]]
title = "Guide"
pages = ["docs/Guide.md", { source = "docs/Ref.md", label = "Reference" }]
"""

GUIDE = """\
# Guide

Read [the reference](Ref.md#93-arraylistt), its [table](Ref.md#a-table), and
[line 1 of the example](../examples/hello.nra#L1).

```neura
let x = 1; // a comment
```
"""

REFERENCE = """\
# Reference

## 9.3 `ArrayList<T>`

## A table

| Name | Value |
| --- | :-: |
| `x\\|y` | 2 |
"""

DOCUMENTS = {
    "site/contents.toml": CONTENTS,
    "site/partials/masthead.html": '<header><a href="{{home}}">Home</a> <a href="{{root}}docs/">Docs</a></header>\n',
    "site/partials/head.html": '<link rel="stylesheet" href="{{root}}assets/site.css">\n',
    "site/assets/docs.js": "",
    "docs/Guide.md": GUIDE,
    "docs/Ref.md": REFERENCE,
}

failures = 0


def load_script(name: str):
    """Import a script whose file name has a hyphen."""
    spec = importlib.util.spec_from_file_location(name.replace("-", "_"), SCRIPTS / f"{name}.py")
    module = importlib.util.module_from_spec(spec)
    # Data classes look their module up while it loads.
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


def same(label: str, got: str, wanted: str) -> None:
    """A case that compares text in this process."""
    global failures
    if got == wanted:
        print(f"PASS {label}")
    else:
        failures += 1
        print(f"FAIL {label}: expected\n{wanted}\nbut got\n{got}")


def expect(label: str, command: list[str], problem: str | None) -> None:
    """Run a check; it must pass when `problem` is None and report it otherwise."""
    global failures
    result = subprocess.run(command, capture_output=True, text=True, check=False)
    output = result.stdout + result.stderr
    passed = result.returncode == (0 if problem is None else 1) and (problem is None or problem in output)
    if not passed:
        failures += 1
        wanted = "pass" if problem is None else f"fail with `{problem}`"
        print(f"FAIL {label}: expected the check to {wanted}; it exited {result.returncode} with:\n{output}")
    else:
        print(f"PASS {label}")


def workflow(label: str, old: str, new: str, problem: str | None) -> None:
    text = WORKFLOW.replace(old, new, 1)
    assert old == new or text != WORKFLOW, label
    with tempfile.TemporaryDirectory() as directory:
        target = Path(directory) / ".github" / "workflows"
        target.mkdir(parents=True)
        (target / "example.yml").write_text(text, encoding="utf-8")
        expect(f"workflows: {label}", [sys.executable, str(SCRIPTS / "check-workflows.py"), "--root", directory], problem)


def docs(label: str, files: dict[str, str], problem: str | None) -> None:
    with tempfile.TemporaryDirectory() as directory:
        for name, text in files.items():
            path = Path(directory) / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text, encoding="utf-8")
        # The link check reads the files Git tracks.
        subprocess.run(["git", "-C", directory, "init", "--quiet"], check=True)
        subprocess.run(["git", "-C", directory, "add", "--all"], check=True)
        expect(f"docs: {label}", [sys.executable, str(SCRIPTS / "check-docs.py"), "--root", directory,
                                  "--repository", "example/project"], problem)


def write_site(directory: str, files: dict[str, str | None]) -> None:
    for name, text in files.items():
        if text is not None:
            path = Path(directory) / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text, encoding="utf-8")


def site_command(directory: str, *mode: str) -> list[str]:
    return [sys.executable, str(SCRIPTS / "build-site.py"), "--root", directory,
            "--repository", "example/project", *mode]


def site(label: str, changes: dict[str, str | None], problem: str | None) -> None:
    """Check the example site with `changes`: a file's new text, or None to leave the file out."""
    with tempfile.TemporaryDirectory() as directory:
        write_site(directory, {**SITE, **changes})
        expect(f"site: {label}", site_command(directory, "--check"), problem)


def home(label: str, old: str, new: str, problem: str | None) -> None:
    """Check the example site with one change to its home page."""
    assert old in HOME, label
    site(label, {"site/index.html": HOME.replace(old, new, 1)}, problem)


def site_build() -> None:
    """A build copies each file, and changes only the page for a missing address."""
    global failures
    with tempfile.TemporaryDirectory() as directory:
        write_site(directory, SITE)
        output = Path(directory) / "out"
        command = site_command(directory, "--output", str(output), "--base-path", "/project")
        expect("site: a build into a new directory", command, None)
        expect("site: a build into a directory that holds files", command, "is not an empty directory")
        def unversioned(text: str) -> str:
            return re.sub(r"\?v=[0-9a-f]{10}", "", text)

        stylesheet = hashlib.sha256((output / "assets" / "site.css").read_bytes()).hexdigest()[:10]
        home_page = (output / "index.html").read_text(encoding="utf-8")
        results = {
            "a build copies every other file unchanged, apart from versions": all(
                unversioned((output / name[len("site/"):]).read_text(encoding="utf-8")) == text
                for name, text in SITE.items() if name.startswith("site/") and name != "site/404.html"),
            "a build gives the missing-address page a base": (output / "404.html").read_text(encoding="utf-8")
                == SITE["site/404.html"].replace("<head>", '<head><base href="/project/">'),
            "a page loads its stylesheet by a version of its content":
                f'href="assets/site.css?v={stylesheet}"' in home_page,
            "a stylesheet loads its images by a version of their content":
                re.search(r'url\("logo.png\?v=[0-9a-f]{10}"\)', (output / "assets" / "site.css").read_text()) is not None,
            "a link to a page is not versioned": 'href="guide/"' in home_page,
        }
        for label, passed in results.items():
            failures += not passed
            print(f"{'PASS' if passed else 'FAIL'} site: {label}")


def documents(label: str, changes: dict[str, str | None], problem: str | None) -> None:
    """Check the example site with published documents and `changes`."""
    site(f"documents: {label}", {**DOCUMENTS, **changes}, problem)


def documents_build() -> None:
    """A build renders each listed document, a page for each linked file, and the partials."""
    global failures
    with tempfile.TemporaryDirectory() as directory:
        home_page = HOME.replace("<body>", "<body>\n<!-- include: masthead -->\n<!-- markdown: docs/Ref.md#a-table -->"
                                           "\n<!-- markdown: docs/Guide.md#guide without-code -->")
        contents = CONTENTS + '''
[[sections]]
title = "Diagnostic codes"
pages = [{ source = "docs/diagnostics/README.md", label = "Index of codes" }]
modules = "docs/diagnostics/[EW]*.md"
[[sections]]
title = "Standard library"
pages = ["wiki/Stdlib.md"]
modules = "wiki/Stdlib-*.md"
'''
        write_site(directory, {**SITE, **DOCUMENTS, "site/index.html": home_page, "site/contents.toml": contents,
                               "docs/diagnostics/README.md": "# Diagnostic codes\n\nAn index of errors and warnings.\n\n"
                                   "[E0101](E0101.md) and [W0001](W0001.md).\n",
                               "docs/diagnostics/E0101.md": "# E0101: Invalid character\n\nCharacter rule.\n",
                               "docs/diagnostics/W0001.md": "# W0001: Unused binding\n\nBinding rule.\n",
                               "wiki/Stdlib.md": "# Standard library\n\n## Std.Collections\n",
                               "wiki/Stdlib-Program.md": "# Program\n\nProgram lifecycle.\n",
                               "wiki/Stdlib-Collections-Array.md": "# Array\n\nAn array.\n"})
        output = Path(directory) / "out"
        expect("site: documents: a build", site_command(directory, "--output", str(output)), None)

        def read(name: str) -> str:
            path = output / name
            return path.read_text(encoding="utf-8") if path.is_file() else ""

        guide, front, room = read("docs/Guide.html"), read("index.html"), read("docs/index.html")
        shelf = re.search(r'<section class="shelf" id="diagnostic-codes">(.*?)</section>', room)
        diagnostics_shelf = shelf.group(1) if shelf else ""
        shelf = re.search(r'<section class="shelf" id="standard-library">(.*?)</section>', room)
        library_shelf = shelf.group(1) if shelf else ""
        results = {
            "a link between documents leads to the published page": 'href="Ref.html#93-arraylistt"' in guide,
            "a link to a repository file leads to a page that shows it":
                'href="../source/examples/hello.nra.html#L1"' in guide
                and 'id="L1"' in read("source/examples/hello.nra.html"),
            "Neura code is marked": '<span class="k">let</span>' in guide and '<span class="c">// a comment</span>' in guide,
            "a heading has the id GitHub gives it": 'id="93-arraylistt"' in read("docs/Ref.html"),
            "a table cell keeps an escaped bar": "<code>x|y</code>" in read("docs/Ref.html"),
            "the documentation has a home page": 'href="Guide.html"' in read("docs/index.html"),
            "the diagnostic shelf links the overview without listing every code":
                'href="diagnostics/README.html">Index of codes</a>' in diagnostics_shelf
                and "E0101" not in diagnostics_shelf and "W0001" not in diagnostics_shelf,
            "diagnostic codes remain in the directory, index, search, and their own pages":
                all(f'href="diagnostics/{code}.html"' in room
                    and f'href="{code}.html"' in read("docs/diagnostics/README.html")
                    and f"{code}:" in read("assets/search.json")
                    and f"{code}:" in read(f"docs/diagnostics/{code}.html") for code in ("E0101", "W0001")),
            "the library shelf still groups module pages by package":
                'class="packages"' in library_shelf and 'Std.Collections<small>1</small>' in library_shelf,
            "the library shelf still lists standalone modules":
                'href="../stdlib/Program.html">Program</a>' in library_shelf,
            "a partial is expanded with the path to the top": '<a href="./">Home</a> <a href="docs/">Docs</a>' in front,
            "a markdown include renders that section": '<h2 id="a-table">' in front and "<table>" in front,
            "an include without code leaves out the section's code and keeps its prose":
                "its [table]" not in front and "line 1 of the example" in front and "a comment" not in front
                and "a comment" in guide,
            "the search index lists pages and sections": '"9.3 ArrayList<T>"' in read("assets/search.json"),
            "contents.toml and partials are not published":
                not (output / "contents.toml").exists() and not (output / "partials").exists(),
        }
        for name, passed in results.items():
            failures += not passed
            print(f"{'PASS' if passed else 'FAIL'} site: documents: {name}")


def markdown() -> None:
    """The Markdown renderer, on the constructs the repository's documents use."""
    global failures
    sys.path.insert(0, str(SCRIPTS))
    import site_markdown

    def rendered(text: str) -> str:
        return site_markdown.render(text, lambda target, line: target).html

    cases = {
        "a tight list has no paragraphs": ("- a\n- b\n", "<ul>\n<li>a</li>\n<li>b</li>\n</ul>"),
        "a loose list has paragraphs": ("- a\n\n- b\n", "<li><p>a</p></li>"),
        "a code fence inside a list item": ("1. Run:\n\n   ```sh\n   make\n   ```\n", "<pre data-language=\"sh\"><code>make</code></pre>"),
        "a code span with backticks inside": ("Use `` a`b ``.", "<code>a`b</code>"),
        "an underscore inside a word is not emphasis": ("snake_case_name", "snake_case_name"),
        "emphasis and strong": ("*a* and **b**", "<em>a</em> and <strong>b</strong>"),
        "a tag outside code is shown as text": ("Optional<T> value", "Optional&lt;T&gt; value"),
        "duplicate headings get numbered ids": ("## Twice\n\n## Twice\n", 'id="twice-1"'),
        "a link with code in its text": ("[`x`](y.md)", '<a href="y.md"><code>x</code></a>'),
        "a block quote": ("> quoted\n", "<blockquote>\n<p>quoted</p>\n</blockquote>"),
        "an HTML comment is left out": ("<!-- hidden -->\ntext\n", "<p>text</p>"),
    }
    for name, (text, wanted) in cases.items():
        output = rendered(text)
        passed = wanted in output and (name != "an HTML comment is left out" or "hidden" not in output)
        failures += not passed
        print(f"{'PASS' if passed else f'FAIL'} markdown: {name}" + ("" if passed else f": got {output!r}"))


def source_syntax() -> None:
    """Source views and API notes support either tag sigil."""
    import site_docs

    source = """#Note("hash")
/// A documented declaration.
.[Final, Since("0.3.1")]
let Choice = enum (.Likely Ready, #Unlikely Waiting);
let read = func(.Note("parameter") item: Choice) -> Choice => item;
let selected = Choice
    .Ready;
"""
    highlighted = site_docs.highlight("neura", source)
    sigils = re.findall(r'<span class="t">([#.][^<]*)</span>', highlighted)
    same("site: dot and hash tags versus continued member access", repr(sigils),
         repr(["#Note", ".[Final", ".Likely", "#Unlikely", ".Note"]))
    same("site: a continued member access marks the dot's name as a type, and an operator as one",
         repr(('.<span class="ty">Ready</span>;' in highlighted, '<span class="o">-&gt;</span>' in highlighted,
               '<span class="f">read</span> <span class="o">=</span> <span class="k">func</span>' in highlighted)),
         repr((True, True, True)))

    api = load_script("update-stdlib-wiki-api")
    mixed = ['    .Hidden;', '    .Since("0.3.1")', '    /// A public function.',
             '    .[Pure, Note("a dot . and hash #")]#NoDiscard',
             '    export let read = func(.Note("parameter")#[Unit("ms")] item: int) -> int => item;']
    hashed = ['    .Hidden;', '    #Since("0.3.1")', '    /// A public function.',
              '    #[Pure, Note("a dot . and hash #")]#NoDiscard',
              '    export let read = func(#Note("parameter")#[Unit("ms")] item: int) -> int => item;']
    same("wiki API: mixed stack, tag arguments and continued member access", repr(api.tags_above(mixed, 4)),
         repr(['Since("0.3.1")', 'Pure', 'Note("a dot . and hash #")', 'NoDiscard']))
    same("wiki API: existing tag notes and comments", repr(api.comment_notes(mixed, 4) + api.tag_notes(api.tags_above(mixed, 4))),
         repr(api.comment_notes(hashed, 4) + api.tag_notes(api.tags_above(hashed, 4))))
    same("wiki API: parameter tags in signatures use hash", api.declaration(mixed, 4), api.declaration(hashed, 4))

    with tempfile.TemporaryDirectory() as directory:
        path = Path(directory) / "sample.nra"
        path.write_text("""export const Sample = module (
    const Reader = class<T> (
        value: T,
    ) (
        export const read = func -> T => value;
    );
    export const Wire = class (
        text: string,
    ) (
        export const send = func -> string => text;
    );
    export const open = func -> Wire => new("message");
);
""", encoding="utf-8")
        members = [(owner, signature) for _, owner, signature, _ in api.exports(path, "Sample")]
        same("wiki API: multiline class headers preserve ownership and visibility", repr(members),
             repr([("Sample", "export const Wire = class"), ("Sample.Wire", "export const send = func -> string"),
                   ("Sample", "export const open = func -> Wire")]))

    generator = load_script("generate-wiki")
    spec = "\n".join(["# Spec", "", "## 8. Text", "", "### 8.1 `Strings`", "",
                      "See [8.2](#82-builder) and [it](Overview.md#top).", "",
                      "```text", "# not a heading", "```", "", "### 8.2 Builder", "", "Builder text.", ""])
    page = "\n".join(["# Module", "", "## Notes", "", "### 8.1 hand written, not mirrored", "old", "",
                      "## Detailed contracts", "", "Intro.", "", "### 8.1 `Strings`", "", "Stale text.", "",
                      "### Hand-written subsection", "", "Mine.", "", "### 8.2 Builder", "", "Builder text.", "",
                      "## Elsewhere", "", "### 9.9 hand written, not mirrored", "keep", ""])
    updated, problems = api.mirror_sections("Stdlib-Core-Strings.md", page, spec, generator)
    same("wiki API: a stale mirrored section is reported with page, heading and first differing line",
         "\n".join(problems),
         'wiki/Stdlib-Core-Strings.md: section "### 8.1 `Strings`" differs from docs/lang/Stdlib.md at page line 14: '
         'page has "Stale text.", specification has "See [8.2](Stdlib-Design#82-builder) and [it](Overview#top)."')
    same("wiki API: the refresh rewrites the section and leaves other text alone", updated,
         page.replace("Stale text.", "See [8.2](Stdlib-Design#82-builder) and [it](Overview#top).\n\n"
                                     "```text\n# not a heading\n```"))
    same("wiki API: a refreshed page is current", repr(api.mirror_sections("X.md", updated, spec, generator)),
         repr((updated, [])))
    unknown = page.replace("### 8.2 Builder", "### 8.7 Missing")
    same("wiki API: a numbered section under Detailed contracts without a counterpart is an error",
         "\n".join(api.mirror_sections("X.md", unknown, spec, generator)[1][1:]),
         'wiki/X.md: section "### 8.7 Missing" has no counterpart in docs/lang/Stdlib.md')
    same("wiki API: a spec section of level two is mirrored at level three",
         api.mirror_sections("X.md", "## Detailed contracts\n\n### 8. Text\n", spec, generator)[1][0][:50],
         'wiki/X.md: section "### 8. Text" differs from docs')


def redirects() -> None:
    """The preview's redirects stay on the preview and keep the request out of the header line."""
    global failures
    handler = load_script("build-site").PreviewHandler

    class Response:
        def __init__(self) -> None:
            self.headers: dict[str, str] = {}

        def send_response(self, code: int) -> None:
            pass

        def send_header(self, name: str, value: str) -> None:
            self.headers[name] = value

        def end_headers(self) -> None:
            pass

    cases = {
        "a path is kept as it is": ("/neura/docs/", "/neura/docs/"),
        "an escape stays one escape": ("/neura/a%20b/", "/neura/a%20b/"),
        "a line break is encoded": ("/neura\r\nSet-Cookie: x/", "/neura%0D%0ASet-Cookie:%20x/"),
        "a second leading slash cannot name a host": ("//example.com/", "/example.com/"),
    }
    for name, (location, wanted) in cases.items():
        response = Response()
        handler.redirect(response, location)
        same(f"site: preview redirect: {name}", response.headers.get("Location", ""), wanted)


def numeric_source_syntax() -> None:
    """Source views highlight the complete spelling of each numeric literal."""
    import site_docs

    source = """let count = 1'200s32;
let tiny = 1.0'25e-1'0bf16;
let letter = 'a';
"""
    highlighted = site_docs.highlight("neura", source)
    numbers = re.findall(r'<span class="n">([^<]*)</span>', highlighted)
    same("site: numeric separators, exponent and suffix", repr(numbers),
         repr(["1'200s32", "1.0'25e-1'0bf16"]))
    # A byte literal is one string token with its `b`; a name that ends in
    # `b`, or a `b` apart from the quote, is a name before a literal.
    source = "let a = b'}'; // b'x'\nlet q = b'\\'', c = ab'A', d = b 'B';\n"
    strings = re.findall(r'<span class="s">([^<]*)</span>', site_docs.highlight("neura", source))
    same("site: a byte literal is one string with its b", repr(strings), repr(["b'}'", "b'\\''", "'A'", "'B'"]))


def wiki(label: str, change, problem: str | None) -> None:
    """Run generate-wiki.py --check on a tree it has just written, after `change(root)` edits it."""
    generator = load_script("generate-wiki")
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        for path in generator.GENERATED:
            (root / path).parent.mkdir(parents=True, exist_ok=True)
            (root / path).write_text("# Page\n\nSee [the overview](../lang/Overview.md#top) and "
                                     "[source](../../src/main.cpp).\n", encoding="utf-8")
        (root / "src").mkdir()
        (root / "src" / "main.cpp").write_text("", encoding="utf-8")
        (root / "wiki").mkdir()
        for name in generator.HAND_WRITTEN | {"Stdlib-Core-Text", "Stdlib-Program"}:
            (root / "wiki" / f"{name}.md").write_text("# By hand\n", encoding="utf-8")
        script = str(SCRIPTS / "generate-wiki.py")
        subprocess.run([sys.executable, script, "--root", directory], check=True, capture_output=True)
        change(root)
        expect(f"generate-wiki: {label}", [sys.executable, script, "--root", directory, "--check"], problem)


def examples(label: str, files: dict[str, str], problem: str | None) -> None:
    """Run check-doc-examples.py --directives-only, which needs no compiler."""
    with tempfile.TemporaryDirectory() as directory:
        for name, text in files.items():
            path = Path(directory) / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text, encoding="utf-8")
        expect(f"doc examples: {label}", [sys.executable, str(SCRIPTS / "check-doc-examples.py"), "--root", directory,
                                          "--directives-only"], problem)


DIAGNOSTIC_FILES = {
    "src/util/diagnostic_codes.def": 'NEURA_DIAGNOSTIC(E0101, "invalid character")\n',
    "src/lexer.cpp": 'throw Diagnostic(span, "invalid character").with_code("E0101");\n',
    "docs/diagnostics/README.md": "# Codes\n\n[E0101](E0101.md)\n",
    "docs/diagnostics/E0101.md": "# E0101: invalid character\n\n<!-- example: error: E0101 -->\n```neura\nlet x = $;\n```\n\n"
                                 "<!-- example: check -->\n```neura\nlet x = 1;\n```\n",
}


def diagnostics(label: str, changes: dict[str, str | None], problem: str | None) -> None:
    """Run check-diagnostics.py on a small registry, source, and set of pages."""
    with tempfile.TemporaryDirectory() as directory:
        for name, text in {**DIAGNOSTIC_FILES, **changes}.items():
            if text is None:
                continue
            path = Path(directory) / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text, encoding="utf-8")
        expect(f"diagnostics: {label}", [sys.executable, str(SCRIPTS / "check-diagnostics.py"), "--root", directory],
               problem)


def block(directive: str | None, blank: str = "") -> str:
    comment = f"<!-- example: {directive} -->\n{blank}" if directive else ""
    return f"# Page\n\n{comment}```neura\nlet x = 1;\n```\n"


def report(label: str, cases: str | None, minimum: int, problem: str | None) -> None:
    with tempfile.TemporaryDirectory() as directory:
        path = Path(directory) / "junit.xml"
        if cases is not None:
            path.write_text(f'<?xml version="1.0"?>\n<testsuite name="s">{cases}</testsuite>\n', encoding="utf-8")
        expect(f"test report: {label}", [sys.executable, str(SCRIPTS / "check-test-report.py"), str(path),
                                         "--minimum", str(minimum)], problem)


INVENTORY_LISTING = {"kind": "ctestInfo", "version": {"major": 1, "minor": 0}, "tests": [
    {"name": "setup", "properties": [{"name": "FIXTURES_SETUP", "value": ["lib"]}]},
    {"name": "a", "properties": [{"name": "FIXTURES_REQUIRED", "value": ["lib"]}]},
    {"name": "b", "properties": []}, {"name": "c", "properties": []}, {"name": "crypto-x", "properties": []},
]}
INVENTORY = "# A configuration.\nsetup\na\nb\nc\ncrypto-x | not run: too slow here\n"


def inventory(label: str, command: str, problem: str | None, text: str = INVENTORY, tests: list | None = None,
              cases: str | None = None, extra: list[str] | None = None) -> None:
    """Run check-test-inventory.py on a small inventory, listing and report."""
    with tempfile.TemporaryDirectory() as directory:
        folder = Path(directory)
        (folder / "inventory.txt").write_text(text, encoding="utf-8")
        listing = dict(INVENTORY_LISTING, tests=tests if tests is not None else INVENTORY_LISTING["tests"])
        (folder / "listing.json").write_text(json.dumps(listing), encoding="utf-8")
        (folder / "junit.xml").write_text(f'<?xml version="1.0"?>\n<testsuite name="s">{cases or ""}</testsuite>\n',
                                          encoding="utf-8")
        files = {"registered": ["listing.json"], "select": [], "ran": ["listing.json", "junit.xml"]}[command]
        expect(f"test inventory: {label}", [sys.executable, str(SCRIPTS / "check-test-inventory.py"), command,
                                            str(folder / "inventory.txt"), *[str(folder / f) for f in files],
                                            *(extra or [])], problem)


def inventory_shards() -> None:
    """Shards of a weighted inventory: disjoint, complete, deterministic, with the dedicated entries last."""
    module = load_script("check-test-inventory")
    names = [f"t{index:02}" for index in range(40)] + ["crypto-a", "crypto-b"]
    weights = {name: float(1 + index % 7) for index, name in enumerate(names)}
    assignment = module.shard_of(names, weights, 3, "^crypto-")
    same("inventory shards: every name has one shard", str(sorted(assignment) == sorted(names)), "True")
    same("inventory shards: the dedicated entries form the last shard",
         ",".join(sorted(name for name, shard in assignment.items() if shard == 3)), "crypto-a,crypto-b")
    same("inventory shards: the order of the names does not matter",
         str(module.shard_of(list(reversed(names)), weights, 3, "^crypto-") == assignment), "True")
    loads = [sum(weights[name] for name, shard in assignment.items() if shard == index) for index in (1, 2)]
    same("inventory shards: the others are balanced", str(abs(loads[0] - loads[1]) <= max(weights.values())), "True")
    two = module.shard_of(names, weights, 4, "^crypto-", 2)
    same("inventory shards: two dedicated shards share the dedicated entries",
         ",".join(f"{name}:{two[name]}" for name in ("crypto-a", "crypto-b")), "crypto-a:4,crypto-b:3")
    same("inventory shards: the others keep the first shards",
         str(sorted({shard for name, shard in two.items() if not name.startswith("crypto-")})), "[1, 2]")
    with tempfile.TemporaryDirectory() as directory:
        listing = Path(directory) / "listing.json"
        listing.write_text(json.dumps(INVENTORY_LISTING), encoding="utf-8")
        same("inventory from a listing: every listed entry, none left out",
             str(module.read_inventory(listing)), str({"setup": None, "a": None, "b": None, "c": None, "crypto-x": None}))
    same("inventory regex: dots and pluses are literal", module.regex(["a.b", "c+d", "e-f"]), r"^(a\.b|c\+d|e-f)$")


def windows_binaries() -> None:
    binary = load_script("check-windows-binaries")
    dependencies = "    KERNEL32.dll\n    MSWSOCK.dll\n    neura-core-0.3.0.dll\n  Summary\n"
    same("Windows imports: exact DLL names", ", ".join(sorted(binary.imports(dependencies))),
         "kernel32.dll, mswsock.dll, neura-core-0.3.0.dll")
    export_table = "  ordinal hint RVA      name\n        1    0 00001000 neura_tool_run\n  Summary\n"
    same("Windows exports: tool ABI", ", ".join(sorted(binary.exports(export_table))), "neura_tool_run")
    same("Windows exports: executable with no exports", ", ".join(binary.exports("  Summary\n")), "")

    core = load_script("check-core-closure")
    link_map = "neura_compiler:c_import.cpp.obj\nneura_libclang.lib(libclang_loader.c.obj)\n"
    unexpected = "neura_compiler:lexer.cpp.obj"
    with tempfile.TemporaryDirectory() as directory:
        build = Path(directory)
        core_map = build / "neura-core-0.3.0.map"
        core_map.write_text(link_map, encoding="utf-8", newline="\n")
        with redirect_stdout(io.StringIO()):
            accepted = core.windows_closure(build)
        same("Windows core closure: doctor probe objects", str(accepted), "0")
        core_map.write_text(link_map + unexpected + "\n", encoding="utf-8", newline="\n")
        with redirect_stdout(io.StringIO()) as output:
            rejected = core.windows_closure(build)
        same("Windows core closure: other compiler objects", str(rejected), "1")
        same("Windows core closure: identifies the unexpected object", str(unexpected in output.getvalue()), "True")


def emsdk() -> None:
    """check-emsdk.py reads the compiler from standard output only (a first run of emcc writes an INFO line to
    standard error first)."""
    if sys.platform == "win32":
        print("SKIP check-emsdk cases: they use sh stand-ins for emcc")
        return
    check = load_script("check-emsdk")
    revision = "777e6e5db7b4990bcaeb1b9998ed642cc84e6629"
    version_line = f"emcc (Emscripten gcc/clang-like replacement + linker emulating GNU ld) 7.0.0 ({revision})"
    with tempfile.TemporaryDirectory() as directory:
        emsdk_dir = Path(directory)
        emcc = emsdk_dir / "upstream/emscripten/emcc"
        emcc.parent.mkdir(parents=True)

        def stand_in(body: str) -> None:
            emcc.write_text("#!/bin/sh\n" + body, encoding="utf-8")
            emcc.chmod(0o755)

        def identity() -> str:
            try:
                return ", ".join(check.compiler_identity(emcc))
            except ValueError as error:
                return f"refused: {error}"

        stand_in(f"echo 'shared:INFO: (Emscripten: Running sanity checks)' >&2\necho '{version_line}'\n")
        same("emcc: an INFO line on stderr before the version on stdout", identity(), f"7.0.0, {revision}")
        stand_in(f"echo '{version_line}'\n")
        same("emcc: the version alone", identity(), f"7.0.0, {revision}")
        stand_in("echo 'shared:INFO: (Emscripten: Running sanity checks)' >&2\n")
        refused = identity()
        same("emcc: no version on stdout is refused", str(refused.startswith("refused: could not read the compiler")), "True")
        same("emcc: the refusal carries the standard error",
             str("shared:INFO: (Emscripten: Running sanity checks)" in refused), "True")
        stand_in(f"echo '{version_line}'\necho 'shared:ERROR: broken' >&2\nexit 3\n")
        failed = identity()
        same("emcc: a version line from an emcc that exits nonzero is refused",
             str(failed.startswith("refused:") and "exit 3" in failed and "shared:ERROR: broken" in failed), "True")
        stand_in("echo 'emcc something 7.0.0 (not-a-revision)'\n")
        same("emcc: a malformed revision is refused", str(identity().startswith("refused:")), "True")
        # The whole script: the stand-in's compiler passes, so the first mismatch is the SDK revision of the
        # temporary checkout, not an unreadable compiler.
        stand_in(f"echo 'shared:INFO: (Emscripten: Running sanity checks)' >&2\necho '{version_line}'\n")
        for command in (["git", "init", "-q"], ["git", "-c", "user.name=t", "-c", "user.email=t@example.com",
                                                "commit", "-q", "--allow-empty", "-m", "x"]):
            subprocess.run(command, cwd=emsdk_dir, check=True, capture_output=True)
        expect("check-emsdk: reads the compiler after an INFO line, then compares", [sys.executable,
               str(SCRIPTS / "check-emsdk.py"), str(emsdk_dir)], "Emscripten sdk_revision: expected")
        stand_in("echo 'shared:INFO: (Emscripten: Running sanity checks)' >&2\n")
        # parser.error ends the script with status 2.
        result = subprocess.run([sys.executable, str(SCRIPTS / "check-emsdk.py"), str(emsdk_dir)],
                                capture_output=True, text=True, check=False)
        same("check-emsdk: an emcc that names no version is refused with its stderr",
             str(result.returncode == 2 and "could not verify" in result.stderr
                 and "Running sanity checks" in result.stderr), "True")


def web_media_types() -> None:
    """The web checks' file hosts serve their modules with fixed media types, whatever the machine's tables say."""
    import mimetypes

    spec = importlib.util.spec_from_file_location("check_host", SCRIPTS.parent / "tests/wasm/check-host.py")
    host = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(host)
    saved = dict(mimetypes.types_map)
    try:
        for extension in (".js", ".mjs", ".wasm", ".css", ".json", ".html"):
            mimetypes.add_type("text/plain", extension)  # what a registry entry can do on Windows
        same("web media types: a machine table that says text/plain",
             ", ".join(host.Handler.guess_type(None, f"x{extension}") for extension in
                       (".js", ".MJS", ".wasm", ".css", ".json", ".html")),
             "text/javascript, text/javascript, application/wasm, text/css, application/json, text/html")
    finally:
        mimetypes.types_map.clear()
        mimetypes.types_map.update(saved)


def web_output_encoding() -> None:
    """The web checks print a character a cp1252 console cannot encode without dying after the check passed."""
    host_path = SCRIPTS.parent / "tests/wasm/check-host.py"
    program = ("import importlib.util, sys\n"
               f"spec = importlib.util.spec_from_file_location('check_host', {str(host_path)!r})\n"
               "host = importlib.util.module_from_spec(spec); spec.loader.exec_module(host)\n"
               "if sys.argv[1] == 'fixed': host.utf8_output()\n"
               "print('Chromium: the front end called the server: status \\u2713')\n"
               "print('page said \\u2713', file=sys.stderr)\n")
    environment = dict(os.environ, PYTHONIOENCODING="cp1252")
    results = {}
    for mode in ("plain", "fixed"):
        run = subprocess.run([sys.executable, "-c", program, mode], capture_output=True, env=environment)
        results[mode] = (run.returncode, run.stdout.decode("utf-8", "replace").strip(), run.stderr.decode("utf-8", "replace"))
    same("web output encoding: a cp1252 console without the fix (the control)", str(results["plain"][0] != 0), "True")
    same("web output encoding: a cp1252 console with the fix",
         f"{results['fixed'][0]} {results['fixed'][1]} | {'page said' in results['fixed'][2]}",
         "0 Chromium: the front end called the server: status \u2713 | True")


RULESET = {"name": "main", "target": "branch", "enforcement": "active", "bypass_actors": [],
           "rules": [{"type": "deletion"}, {"type": "pull_request", "parameters": {"required_approving_review_count": 0}}]}


def settings(label: str, change: dict[str, object], problem: str | None) -> None:
    """Run the settings check on saved responses; `change` replaces saved files by name."""
    saved: dict[str, object] = {
        "actions_permissions.json": {"enabled": True, "allowed_actions": "selected", "extra": 1},
        "alerts.json": {},
        "rulesets.json": [{"id": 7, "name": "main"}],
        # GitHub returns more fields than a file names, and may order rules differently.
        "rulesets_7.json": dict(RULESET, id=7, rules=list(reversed(RULESET["rules"]))),  # type: ignore[call-overload]
    }
    saved.update(change)
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        (root / ".github" / "settings").mkdir(parents=True)
        (root / "live").mkdir()
        (root / ".github" / "settings" / "repository.json").write_text(json.dumps({
            "actions/permissions": {"enabled": True, "allowed_actions": "selected"}, "alerts": {}}), encoding="utf-8")
        (root / ".github" / "settings" / "ruleset-main.json").write_text(json.dumps(RULESET), encoding="utf-8")
        for name, value in saved.items():
            if value is not None:
                (root / "live" / name).write_text(json.dumps(value), encoding="utf-8")
        expect(f"settings: {label}", [sys.executable, str(SCRIPTS / "check-repository-settings.py"), "--root", directory,
                                      "--live", str(root / "live")], problem)


def release_tag(label: str, tag: str, version: str, changelog: str, problem: str | None) -> None:
    with tempfile.TemporaryDirectory() as directory:
        (Path(directory) / "VERSION").write_text(version + "\n", encoding="utf-8")
        (Path(directory) / "CHANGELOG.md").write_text(changelog, encoding="utf-8")
        expect(f"release tag: {label}", [sys.executable, str(SCRIPTS / "check-release-tag.py"), tag, "--root", directory,
                                         "--no-ancestry"], problem)


SHIFT_OLD_SOURCE = "let f = func(x: bool) -> int {\n    if (not x) { return undefined_name + 1; }\n    return 0;\n};\n"
SHIFT_NEW_SOURCE = SHIFT_OLD_SOURCE.replace("not x", "!x")
SHIFT_OLD = """error[E0304]: unknown name 'undefined_name'
 --> $DIR/t.nra:2:25
  |
2 |     if (not x) { return undefined_name + 1; }
  |                         ^^^^^^^^^^^^^^ not found in this scope

For more information about this error, try `neura explain E0304`.
"""
SHIFT_NEW = """error[E0304]: unknown name 'undefined_name'
 --> $DIR/t.nra:2:22
  |
2 |     if (!x) { return undefined_name + 1; }
  |                      ^^^^^^^^^^^^^^ not found in this scope

For more information about this error, try `neura explain E0304`.
"""


def tag_substitution() -> None:
    """A message commit may only write the tag sigil '#' as '.' in a line."""
    module = load_script("check-tag-substitution")
    old = ("error[E0917]: #Pure function 'f' is not pure\n"
           "  = help: the signature is #Since(version: string)\n"
           "error: #[Final, Sealed] conflicts with #Final at column #1, colour #fff\n"
           "2 | #Note let x = 1;\n")
    new = "".join(line if line.startswith("2 |") else module.substitute(line)
                  for line in old.splitlines(keepends=True))

    def case(label: str, after: str, wanted: str) -> None:
        problems, notes, unchanged = module.check_file("t.stderr", old, after)
        got = (f"problems={len(problems)} notes={len(notes)} unchanged={len(unchanged)}"
               + (f" {problems[0].splitlines()[0].split(': ', 1)[1]}" if problems else ""))
        same(f"tag substitution: {label}", got, wanted)

    case("each tag written '.', other '#' left and noted, a quoted '#' source left", new,
         "problems=0 notes=2 unchanged=1")
    case("a line that changed otherwise", new.replace("is not pure", "is impure"),
         "problems=1 notes=2 unchanged=1 not a substitution of the tag sigil:")
    case("a '#' that is not at a tag position written '.'", new.replace("column #1", "column .1"),
         "problems=1 notes=0 unchanged=1 not a substitution of the tag sigil:")
    case("a colour written '.'", new.replace("#fff", ".fff"),
         "problems=1 notes=0 unchanged=1 not a substitution of the tag sigil:")
    case("only some tags of a line written '.'", new.replace(".[Final, Sealed]", "#[Final, Sealed]"),
         "problems=1 notes=0 unchanged=1 not a substitution of the tag sigil:")
    case("a line added", new + "note: more\n", "problems=1 notes=0 unchanged=0 lines added or removed (4 lines before, 5 after)")
    case("a line removed", "".join(new.splitlines(keepends=True)[1:]),
         "problems=1 notes=0 unchanged=0 lines added or removed (4 lines before, 3 after)")
    same("tag substitution: a literal dot in a regular expression",
         str(module.is_substitution('MATCHES "^#Final\\n" "\\n#[A-Za-z]+"', 'MATCHES "^[.]Final\\n" "\\n[.][A-Za-z]+"')),
         "True")
    same("tag substitution: a dot that is not a tag position",
         str(module.is_substitution("colour #fff, #Final", "colour .fff, .Final")), "False")
    same("tag substitution: the spelling is the tags category's", module.substitute("#Final #include #[[x]] &#38;"),
         ".Final #include #[[x]] &#38;")


def expectation_shift() -> None:
    """A re-blessed `.stderr` may change only with the source it quotes."""
    module = load_script("check-expectation-shift")
    shifts = {"$DIR/t.nra": module.SourceShift(SHIFT_OLD_SOURCE, SHIFT_NEW_SOURCE)}

    def case(label: str, new: str, problem: str | None) -> None:
        problems = module.UiStderr().check("t.stderr", SHIFT_OLD, new, shifts)
        got = "pass" if not problems else problems[0]
        wanted = "pass" if problem is None else problem
        same(f"expectation shift: {label}", got if problem is None or problem not in got else problem, wanted)

    case("a location, a quoted line and markers that moved with the source", SHIFT_NEW, None)
    case("an expectation left as it was after the source moved", SHIFT_OLD, "unchanged, but the source edits move it")
    unmoved = {"$DIR/t.nra": module.SourceShift(SHIFT_OLD_SOURCE, SHIFT_OLD_SOURCE)}
    same("expectation shift: an unchanged expectation of an unchanged source",
         str(module.UiStderr().check("t.stderr", SHIFT_OLD, SHIFT_OLD, unmoved)), "[]")
    case("a location moved by the wrong width", SHIFT_NEW.replace("t.nra:2:22", "t.nra:2:23"),
         "not explained by the source edits")
    case("markers that did not move", SHIFT_NEW.replace("  |                      ^", "  |                         ^"),
         "unchanged, but the source edits move it")
    case("a location that did not move", SHIFT_NEW.replace("t.nra:2:22", "t.nra:2:25"),
         "unchanged, but the source edits move it")
    case("a changed label", SHIFT_NEW.replace("not found in this scope", "not found here"),
         "not explained by the source edits")
    case("a changed message", SHIFT_NEW.replace("unknown name", "unknown identifier"),
         "not explained by the source edits")
    case("a quoted line that is not the new source", SHIFT_NEW.replace("if (!x)", "if (! x)"),
         "not explained by the source edits")
    case("a line added", SHIFT_NEW.replace("\nFor more", "\nnote: more\nFor more"), "lines added or removed")

    # A line inserted before the error moves its line number and leaves its
    # column; a position inside an edit cannot be moved.
    moved = module.SourceShift("a;\nb;\n", "x;\na;\nb;\n")
    same("expectation shift: a line inserted before", str(moved.position(2, 1)), "(3, 1)")
    inside = module.SourceShift("if (not x) {}\n", "if (!x) {}\n")
    same("expectation shift: a column inside an edit", str(inside.position(1, 7)), "None")
    same("expectation shift: the start of an edit", str(inside.position(1, 5)), "(1, 5)")
    same("expectation shift: a column after the edits", str(inside.position(1, 12)), "(1, 9)")
    # A deletion that could stand one place further, " new" or "new " before
    # "with", keeps the column of the text after it at its start.
    slid = module.SourceShift("let s = new with(u) {};\n", "let s = with(u) {};\n")
    same("expectation shift: the start of a deletion that can slide", str(slid.position(1, 9)), "(1, 9)")
    same("expectation shift: inside a deletion that can slide", str(slid.position(1, 10)), "None")
    same("expectation shift: after a deletion that can slide", str(slid.position(1, 13)), "(1, 9)")
    # A marker's column is its place after the gutter: a caret run that
    # began at a deleted `new ` now begins at `with` (the old reading, one
    # column further, took it as inside the edit), and one that did not
    # move with the edit is still refused.
    line = module.LineShift("let s = new with(u) {};", "let s = with(u) {};")
    same("expectation shift: a marker that began at a deleted word",
         str(module.moved_markers("         ^^^^^^^^^^^^^", "         ^^^^^^^^^", line)), "True")
    same("expectation shift: a marker that did not follow the edit",
         str(module.moved_markers("         ^^^^^^^^^^^^^", "     ^^^^^^^^^", line)), "False")
    # Columns count bytes, as the lexer does.
    wide = module.SourceShift("let é = not x;\n", "let é = !x;\n")
    same("expectation shift: columns in bytes", str(wide.position(1, 14)), "(1, 11)")

    # A suggestion quotes its line with the fix applied: it moved when the
    # source line's own edit makes the new quoted text of the old.
    same("expectation shift: a suggestion's line with the source line's edit",
         str(module.same_edit("let f = func(r_: int) {", "const f = func(r_: int) {",
                              "let f = func(r: int) {", "const f = func(r: int) {")), "True")
    same("expectation shift: a suggestion's line with another edit",
         str(module.same_edit("let f = func(r_: int) {", "var f = func(r_: int) {",
                              "let f = func(r: int) {", "const f = func(r: int) {")), "False")

    # --jobs checks the expectations in several processes and reports what
    # one process reports: the same count and the same problems in the same
    # order. Two commits of a scratch repository: one expectation moved
    # with its source, one with a changed message, one removed, and one
    # moved with a library file outside the checked prefix.
    with tempfile.TemporaryDirectory(prefix="neura-shift-") as directory:
        root = Path(directory)
        git = ["git", "-c", "user.name=t", "-c", "user.email=t@localhost", "-c", "commit.gpgsign=false"]
        subprocess.run([*git, "init", "-q"], cwd=root, check=True)
        area = root / "tests" / "ui" / "a"
        area.mkdir(parents=True)
        for name in ("t", "u", "v"):
            (area / f"{name}.nra").write_text(SHIFT_OLD_SOURCE, encoding="utf-8")
            (area / f"{name}.stderr").write_text(SHIFT_OLD.replace("t.nra", f"{name}.nra"), encoding="utf-8")
        library = root / "stdlib" / "s.nra"
        library.parent.mkdir()
        library.write_text(SHIFT_OLD_SOURCE, encoding="utf-8")
        (area / "w.nra").write_text("", encoding="utf-8")
        (area / "w.stderr").write_text(SHIFT_OLD.replace("$DIR/t.nra", "$ROOT/stdlib/s.nra"), encoding="utf-8")
        subprocess.run([*git, "add", "-A"], cwd=root, check=True)
        subprocess.run([*git, "commit", "-q", "-m", "old"], cwd=root, check=True)
        for name in ("t", "u"):
            (area / f"{name}.nra").write_text(SHIFT_NEW_SOURCE, encoding="utf-8")
        (area / "t.stderr").write_text(SHIFT_NEW, encoding="utf-8")
        (area / "u.stderr").write_text(SHIFT_NEW.replace("t.nra", "u.nra").replace("unknown name", "unknown"),
                                       encoding="utf-8")
        (area / "v.stderr").unlink()
        library.write_text(SHIFT_NEW_SOURCE, encoding="utf-8")
        (area / "w.stderr").write_text(SHIFT_NEW.replace("$DIR/t.nra", "$ROOT/stdlib/s.nra"), encoding="utf-8")
        subprocess.run([*git, "add", "-A"], cwd=root, check=True)
        subprocess.run([*git, "commit", "-q", "-m", "new"], cwd=root, check=True)
        saved = module.ROOT
        module.ROOT = root
        try:
            alone = module.run("HEAD~1", "HEAD", ["tests/ui"], 1)
            module.show.cache_clear()
            module.source_shift.cache_clear()
            parallel = module.run("HEAD~1", "HEAD", ["tests/ui"], 3)
        finally:
            module.ROOT = saved
            module.show.cache_clear()
            module.source_shift.cache_clear()
        same("expectation shift: one process", f"{alone[0]} checked, {len(alone[1])} problems",
             "3 checked, 2 problems")
        same("expectation shift: --jobs reports what one process reports", str(parallel), str(alone))


def migration_images() -> None:
    """The image comparison reads the section directory and the source map."""
    module = load_script("check-migration-images")
    smap = struct.pack("<I", 2) + struct.pack("<III", 0, 0, 5) + b"a.nra" + struct.pack("<II", 3, 9) \
        + struct.pack("<III", 1, 2, 5) + b"a.nra" + struct.pack("<II", 4, 1)
    moved = struct.pack("<I", 2) + struct.pack("<III", 0, 0, 5) + b"a.nra" + struct.pack("<II", 3, 7) \
        + struct.pack("<III", 1, 2, 5) + b"a.nra" + struct.pack("<II", 5, 1)

    def image(sections: dict[bytes, bytes]) -> bytes:
        header_size = 24 + 24 * len(sections)
        body = b""
        directory = b""
        for tag, data in sorted(sections.items()):
            directory += struct.pack("<4sIQQ", tag, 1, header_size + len(body), len(data))
            body += data
        return struct.pack("<4sHHIIQ", b"NEUR", 1, 7, 1, len(sections), header_size + len(body)) + directory + body

    base = image({b"FUNC": b"\x01\x02", b"SMAP": smap})
    tip = image({b"FUNC": b"\x01\x02", b"SMAP": moved})
    changed = image({b"FUNC": b"\x01\x03", b"SMAP": smap})
    other_path = image({b"FUNC": b"\x01\x02", b"SMAP": smap.replace(b"a.nra", b"b.nra")})
    digests = lambda data, exact=False, ignored=frozenset(): module.image_digests(data, exact, set(ignored))
    same("migration images: positions aside", str(module.compare_digests(digests(base), digests(tip))), "[]")
    same("migration images: exact source map", str(module.compare_digests(digests(base, True), digests(tip, True))),
         "['SMAP']")
    same("migration images: a changed section", str(module.compare_digests(digests(base), digests(changed))),
         "['FUNC']")
    same("migration images: a changed source path", str(module.compare_digests(digests(base), digests(other_path))),
         "['SMAP']")
    same("migration images: an ignored section",
         str(module.compare_digests(digests(base, True, {"SMAP"}), digests(tip, True, {"SMAP"}))), "[]")
    try:
        module.sections(base[:-1])
        truncated = "read"
    except module.ImageError as error:
        truncated = str(error)
    same("migration images: a truncated image", truncated, "not an NVR image")
    problems, counts = module.compare({"a.nra": ("ok", "x", {}, ""), "b.nra": ("fail", None, None, "e"),
                                       "c.nra": ("ok", "y", {}, "")},
                                      {"a.nra": ("ok", "x", {}, ""), "b.nra": ("fail", None, None, "e"),
                                       "c.nra": ("fail", None, None, "error: E0272")})
    same("migration images: counts", str(counts), "{'both': 1, 'neither': 1, 'one': 1, 'plain': 0, 'mapped': 0}")
    same("migration images: a program built at one revision only", problems[0],
         "c.nra: builds only at BASE: error: E0272")
    same("migration images: source map records", str(module.source_map_records(smap)),
         "[(0, 0, 'a.nra', 3, 9), (1, 2, 'a.nra', 4, 1)]")

    # Listings: positions aside, a moved column is the same and a changed
    # operation is not.
    tree = "/s/tree/"
    listing = ['neura.ir\n', 'symbols {\n',
               '  %0 file "/s/tree/tests/a.nra" : void at "/s/tree/tests/a.nra":1:1\n',
               '  %1 function "f" : bool owner=%0 parameters=[%2] defined @tag([13u, "Pure", [], '
               'span("/s/tree/tests/a.nra":3:1+5)]) at "/s/tree/tests/a.nra":4:1\n',
               '  %2 parameter "x" : bool owner=%1 at "/s/tree/tests/a.nra":4:18\n', '}\n',
               'body %1 {\n', '  return : void at "/s/tree/tests/a.nra":4:31\n', '    operands {\n',
               '      not : bool at "/s/tree/tests/a.nra":4:31\n', '        operands {\n',
               '          load %2 : bool at "/s/tree/tests/a.nra":4:35\n', '        }\n', '    }\n', '}\n']
    moved = [line.replace(":4:35", ":4:32").replace(":3:1+5", ":2:1+5") for line in listing]
    changed = [line.replace("not : bool", "negate : bool") for line in listing]
    digest = lambda lines: module.listing_digest(lines, tree)
    same("migration listings: a moved column", str(digest(listing) == digest(moved)), "True")
    same("migration listings: a changed operation", str(digest(listing) == digest(changed)), "False")
    same("migration listings: an anonymous class's position",
         module.without_positions('  %4 class "class(x)@a.nra:3:9" : class(x)@a.nra:3:9#4 @class.anonymous([false, '
                                  '"class(x)@a.nra:3:9", span("/s/tree/a.nra":3:9+1)]) at "/s/tree/a.nra":3:9', tree),
         '  %4 class "class(x)@a.nra" : class(x)@a.nra#4 @class.anonymous([false, "class(x)@a.nra", span()])')
    # The tree's path leaves a listing in either separator, as relative()
    # reads it: a listing writes '/' and a Windows tree has '\\'.
    windows = "C:\\s\\tree\\"
    same("migration listings: the tree's path with either separator", str([
        module.without_positions('  %0 file "C:/s/tree/tests/a.nra" : void at "C:/s/tree/tests/a.nra":1:1', windows),
        module.strip_tree("C:/s/tree/tests/a.nra", windows),
        module.relative("C:/s/tree/tests/a.nra", windows),
        module.without_positions('      string "a\\\\b" : string at "/s/tree/a.nra":4:24', tree)]),
        str(['  %0 file "tests/a.nra" : void', "tests/a.nra", "tests/a.nra", '      string "a\\\\b" : string']))
    # A string literal is program text, even where it reads like a position.
    literal = lambda text: f'      string "made at @a.nra:{text} and at \\"a.nra\\":{text}" : string at "/s/tree/a.nra":4:24'
    same("migration listings: a position in a string literal",
         str(digest([literal("1:2")]) == digest([literal("3:4")])), "False")
    same("migration listings: a string literal kept", module.without_positions(literal("1:2"), tree),
         '      string "made at @a.nra:1:2 and at \\"a.nra\\":1:2" : string')
    # Symbols are named after their owners, so a renumbering is no difference.
    renumbered = [line.replace("%2", "%3") for line in listing]
    same("migration listings: a renumbered symbol", str(module.explain(
        module.Listing(listing, tree), module.Listing(renumbered, tree), {}, set())), "([], 0)")
    problems, _ = module.explain(module.Listing(listing, tree), module.Listing(changed, tree), {}, set())
    same("migration listings: a difference by source line", "\n".join(problems),
         "tests/a.nra:4: body file 'tests/a.nra' / function 'f': BASE not : bool\n"
         "tests/a.nra:4: body file 'tests/a.nra' / function 'f': TIP negate : bool")
    same("migration listings: an expected site", str(module.explain(
        module.Listing(listing, tree), module.Listing(changed, tree), {}, {("tests/a.nra", 4)})), "([], 2)")
    # One more import in a file renumbers the symbols after it. A symbol is
    # named after its owners, an import without a name after its module, a
    # class without a name after its shape and its place, and a descriptor
    # global without its number, so only the new import is a difference.
    def imports(split: bool) -> list[str]:
        shift = 1 if split else 0
        n = lambda number: number + shift
        at = lambda line, column: f'at "/s/tree/tests/a.nra":{line + shift}:{column}'
        return ['neura.ir\n', 'symbols {\n', '  %0 file "/s/tree/tests/a.nra" : void at "/s/tree/tests/a.nra":1:1\n',
                f'  %1 import "words" : Words#{n(9)} owner=%0 at "/s/tree/tests/a.nra":1:1\n',
                *([f'  %2 import "$import" : Words#{n(9)} owner=%0 at "/s/tree/tests/a.nra":2:1\n'] if split else []),
                f'  %{n(2)} import "$import" : Text#{n(8)} owner=%0 {at(2, 1)}\n',
                f'  %{n(3)} function "f" : void owner=%0 defined {at(3, 1)}\n',
                f'  %{n(4)} class "class(x: int32)" : class(x: int32)#{n(4)} owner=%0 {at(4, 9)}\n',
                f'  %{n(5)} class "class(y)@a.nra:{4 + shift}:30" : class(y)@a.nra:{4 + shift}:30#{n(5)} owner=%0 '
                f'{at(4, 30)}\n',
                f'  %{n(6)} global "$ui_descriptor{n(6)}" : string owner=%0 {at(5, 1)}\n',
                f'  %{n(8)} module "Text" : Text#{n(8)} at "/s/tree/stdlib/t.nra":1:1\n',
                f'  %{n(9)} module "Words" : Words#{n(9)} at "/s/tree/stdlib/w.nra":1:1\n', '}\n',
                f'body %{n(3)} {{\n', f'  allocate : class(x: int32)#{n(4)} {at(4, 9)}\n',
                f'  allocate : class(y)@a.nra:{4 + shift}:30#{n(5)} {at(4, 30)}\n',
                f'  load %{n(6)} : string {at(5, 1)}\n', '}\n']
    problems, _ = module.explain(module.Listing(imports(False), tree), module.Listing(imports(True), tree), {}, set())
    same("migration listings: one more import in a file", "\n".join(problems),
         "tests/a.nra:2: order of symbols: TIP file 'tests/a.nra' / import \"$import of module 'Words'\"\n"
         "tests/a.nra:2: symbol file 'tests/a.nra' / import \"$import of module 'Words'\": TIP %{file 'tests/a.nra' / "
         "import \"$import of module 'Words'\"} import \"$import\" : Words#{module 'Words'} owner=%{file 'tests/a.nra'}")
    same("migration listings: one more import at an expected site", str(module.explain(
        module.Listing(imports(False), tree), module.Listing(imports(True), tree), {}, {("tests/a.nra", 2)})),
        "([], 2)")
    same("migration listings: the second statement of an import written as two", str(sorted(module.split_imports(
        "diff --git a/tests/a.nra b/tests/a.nra\n--- a/tests/a.nra\n+++ b/tests/a.nra\n@@ -1 +1,2 @@\n"
        "-let.promote words = import:App.Words;\n+import App.Words as words;\n+import * from App.Words;\n"
        "@@ -4 +5,2 @@\n-let text = import:Std.Text;\n+import Std.Text as text;\n+import * from App.Words;\n"
        "@@ -9,0 +11 @@\n+import extensions from App.Words;\n"))), "[('tests/a.nra', 2)]")
    # Two classes of one shape in one owner are told apart by their place, so
    # a type that names the other one is a difference.
    twins = lambda number: [
        'neura.ir\n', 'symbols {\n', '  %0 file "/s/tree/tests/a.nra" : void at "/s/tree/tests/a.nra":1:1\n',
        '  %1 function "f" : void owner=%0 defined at "/s/tree/tests/a.nra":2:1\n',
        '  %2 class "class(x: int32)" : class(x: int32)#2 owner=%0 at "/s/tree/tests/a.nra":3:9\n',
        '  %3 class "class(x: int32)" : class(x: int32)#3 owner=%0 at "/s/tree/tests/a.nra":4:9\n', '}\n',
        'body %1 {\n', f'  allocate : class(x: int32)#{number} at "/s/tree/tests/a.nra":5:9\n', '}\n']
    problems, _ = module.explain(module.Listing(twins(2), tree), module.Listing(twins(3), tree), {}, set())
    same("migration listings: the other of two classes of one shape", "\n".join(problems),
         "tests/a.nra:5: body file 'tests/a.nra' / function 'f': BASE allocate : class(x: int32)#{file 'tests/a.nra' / "
         "class 'class(x: int32)'}\n"
         "tests/a.nra:5: body file 'tests/a.nra' / function 'f': TIP allocate : class(x: int32)#{file 'tests/a.nra' / "
         "class 'class(x: int32)' [1]}")
    # A descriptor global's name counts the symbols before it; the name's
    # length is in its record, so a count with one more digit still differs.
    named = lambda count: image({b"NAME": struct.pack("<I", len(f"$ui_descriptor{count}")) +
                                 f"$ui_descriptor{count}".encode()})
    same("migration images: a descriptor global's number", str([
        module.compare_digests(digests(named(12)), digests(named(13))),
        module.compare_digests(digests(named(9)), digests(named(10)))]), "[[], ['NAME']]")
    # The order of the symbols and the tables after the bodies count too.
    swapped = listing[:3] + [listing[4], listing[3]] + listing[5:]
    problems, _ = module.explain(module.Listing(listing, tree), module.Listing(swapped, tree), {}, set())
    same("migration listings: symbols in another order", str([line.split(": ")[1] for line in problems]),
         "['order of symbols', 'order of symbols']")
    tables = lambda state: listing + ["nil_results {\n", f'  result %1 {state} at "/s/tree/tests/a.nra":4:31\n',
                                      "}\n"]
    problems, _ = module.explain(module.Listing(tables("unknown"), tree), module.Listing(tables("maybe_nil"), tree),
                                 {}, set())
    same("migration listings: a changed table", str([line.split(": ")[:2] for line in problems]),
         "[['tests/a.nra:4', 'table nil_results'], ['tests/a.nra:4', 'table nil_results']]")
    # BASE lines move to TIP by the diff: a line inserted above line 4.
    hunks = module.diff_hunks("diff --git a/tests/a.nra b/tests/a.nra\n--- a/tests/a.nra\n+++ b/tests/a.nra\n"
                              "@@ -2,0 +3 @@\n+// added\n@@ -9 +10,2 @@\n-x\n+y\n+z\n")
    same("migration listings: diff hunks", str(hunks), "{'tests/a.nra': [(2, 0, 3, 1), (9, 1, 10, 2)]}")
    same("migration listings: changed lines", str(module.sites_of(hunks)),
         "[('tests/a.nra', 3), ('tests/a.nra', 10), ('tests/a.nra', 11)]")
    line_map = module.LineMap(hunks["tests/a.nra"])
    same("migration listings: lines moved to TIP",
         str([list(line_map.lines(line)) for line in (1, 4, 9, 12)]), "[[1], [5], [10, 11], [14]]")
    # Sites: a body extent runs from its tags to its last operation, and the
    # source map's block starts make it live.
    spans, declared = module.extents(listing, tree, {"tests/a.nra"})
    same("migration listings: a body's extent", str(spans), "[('tests/a.nra', 3, 4)]")
    live = module.live_extents(spans, [(0, 0, "a.nra", 4, 31)])
    same("migration listings: sites", str(module.site_report(
        [("tests/a.nra", 3), ("tests/a.nra", 1), ("tests/a.nra", 9)], set(spans), declared, live)),
        "([('tests/a.nra', 3)], [], [('tests/a.nra', 1), ('tests/a.nra', 9)])")
    # A module's body holds its members' initializers: each of its lines is
    # an extent, so a line between them is in no body.
    module_listing = ['symbols {\n', '  %5 module "M" : M#5 at "/s/tree/tests/a.nra":10:1\n', '}\n', 'body %5 {\n',
                      '  store %6 : void at "/s/tree/tests/a.nra":11:5\n',
                      '  store %7 : void at "/s/tree/tests/a.nra":13:5\n', '}\n']
    module_spans, module_declared = module.extents(module_listing, tree, {"tests/a.nra"})
    same("migration listings: a module's body", str(module.site_report(
        [("tests/a.nra", 11), ("tests/a.nra", 12)], set(module_spans), module_declared,
        module.live_extents(module_spans, [(0, 0, "a.nra", 11, 5)]))),
        "([('tests/a.nra', 11)], [], [('tests/a.nra', 12)])")
    same("migration listings: a body no image holds", str(module.site_report(
        [("tests/a.nra", 3)], set(spans), declared, set())), "([], [('tests/a.nra', 3)], [])")
    same("migration listings: library modules", str((module.pascal("utf8-reader"),
                                                     module.module_path("Std.Io.Utf8Reader"))),
         "('Utf8Reader', 'std/io/utf8-reader.nra')")


def collection_renames() -> None:
    """rename-collections.py renames each collection by what its name is bound to in the file."""
    module = load_script("rename-collections")
    interface = ("import * from Std.Collections.Map;\nimport Std.Collections.HashMap as maps;\n"
                 "let f = func(a: Map<int, int>, b: maps.HashMap<int, int>) -> HashMapIterator<int, int> => nil;\n")
    same("rename-collections: the interface becomes MapView and the class Map, in one pass",
         module.rename_text(interface),
         "import * from Std.Collections.MapView;\nimport Std.Collections.Map as maps;\n"
         "let f = func(a: MapView<int, int>, b: maps.Map<int, int>) -> MapIterator<int, int> => nil;\n")
    aliased = "import Std.Collections.List as list;\nlet g = func(a: list.List<int>, b: other.List<int>) {};\n"
    same("rename-collections: an alias of the interface's module, and no other",
         module.rename_text(aliased),
         "import Std.Collections.ListView as list;\nlet g = func(a: list.ListView<int>, b: other.List<int>) {};\n")
    unbound = "let Set = enum (Set, Get);\nlet h = func(s: Set) -> Set<int> => s.Set;\n// a Set of names\n"
    same("rename-collections: a name the file does not bind to the interface stays", module.rename_text(unbound),
         unbound)
    listed = "import { Set } from Std.Collections.Set;\nlet k = func(s: Set<int>) {};\n"
    same("rename-collections: a name listed in an import", module.rename_text(listed),
         "import { SetView } from Std.Collections.SetView;\nlet k = func(s: SetView<int>) {};\n")
    own = "export let List = module (\n    export let List = interface<T>:Collection<T> ();\n);\n"
    same("rename-collections: the interface's own file", module.rename_text(own),
         "export let ListView = module (\n    export let ListView = interface<T>:Collection<T> ();\n);\n")
    same("rename-collections: the files it reads", str([module.candidate(path) for path in (
        "stdlib/std/collections/map.nra", "tests/stdlib/x.py", "tests/frontend.cmake", "docs/lang/Stdlib.md",
        "prompts/neura/SKILL.md", "scripts/test-checks.py", "scripts/rename-collections.py",
        "prompts/generate-stdlib-api.py", "tests/bench-wall/java/HashMap.java", "CHANGELOG.md", "wiki/Stdlib.md",
        "docs/design/Revision031.md", "prompts/neura/references/stdlib-api.md", "README.md")]),
         str([True, True, True, True, True] + [False] * 9))
    links = "/// @see [Std.Collections.HashSet](https://example/wiki/Stdlib-Collections-HashSet) LinkedHashMap\n"
    same("rename-collections: module paths and wiki pages, not other words", module.rename_text(links),
         "/// @see [Std.Collections.Set](https://example/wiki/Stdlib-Collections-Set) LinkedHashMap\n")
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        (root / "stdlib/std/collections").mkdir(parents=True)
        (root / "stdlib/std/collections/list-view.nra").write_text("", encoding="utf-8")
        subprocess.run(["git", "init", "-q"], cwd=root, check=True)
        subprocess.run(["git", "add", "-A"], cwd=root, check=True)
        output = io.StringIO()
        with redirect_stdout(output):
            status = module.run(root, True)
        same("rename-collections: a tree that has the new names is refused", f"{status} {output.getvalue().strip()}",
             "2 refused: the tree already has the new collection names; the rename runs once, on the old text")


def migrate_reading() -> None:
    """migrate.py finds embedded Neura source and reads check --fix reports."""
    module = load_script("migrate")
    same("migrate: one category runs as itself", str(module.combined(["final"]) is module.CATEGORIES["final"]),
         "True")
    both = module.combined(["final", "headers"])
    same("migrate: categories run together fix both codes and skip both own tests",
         str((both.codes, "tests/ui/tags/retired-final*" in both.skip, "tests/ui/classes/retired-set*" in both.skip,
              bool(re.search(both.spelling, ".Final\nlet A") and re.search(both.spelling, "x) => set;")))),
         "(('E0234', 'E0296'), True, True, True)")
    cmake = 'file(WRITE x.nra [=[\nlet a = 1;\n]=])\nset(X [[not neura]])\n'
    blocks = list(module.embedded_blocks("tests/a.cmake", cmake))
    same("migrate: a CMake bracket argument", str([(b[2], b[3]) for b in blocks]), "[('let a = 1;\\n', True)]")
    regex = 'if(NOT x MATCHES "a(\\\\[[EW][0-9]+\\\\])?:")\nfile(WRITE y.nra [=[\nlet b = 2;\n]=])\n'
    same("migrate: a '[[' inside a quoted regular expression opens no bracket argument",
         str([b[2] for b in module.embedded_blocks("tests/a.cmake", regex)]), "['let b = 2;\\n']")
    python = 'A = """let a = 1;\n"""\nB = """let b = "\\\\n";\n"""\nC = r"""let c = 2;"""\nD = """plain text"""\n'
    blocks = list(module.embedded_blocks("tests/a.py", python))
    same("migrate: Python strings, with and without escapes",
         str([b[3] for b in blocks]), "[True, False, True]")
    nested = "A = \'\'\'let a = 1; \"\"\" x\'\'\'\nB = \"\"\"let b = 2;\"\"\"\n"
    same("migrate: Python literals read left to right, never overlapping",
         str([b[2] for b in module.embedded_blocks("tests/a.py", nested)]), str(['let a = 1; """ x', 'let b = 2;']))
    cpp = 'auto s = R"neura(let a = 1;)neura"; auto t = R"(func)";\n'
    blocks = list(module.embedded_blocks("tests/a.cpp", cpp))
    same("migrate: C++ raw strings", str([b[2] for b in blocks]), "['let a = 1;', 'func']")
    report = module.Report()
    report.read("a.nra", "edit E0201 a.nra:1:10 9+0 \";\"\nedit E0201 a.nra:2:10 19+0 \";\" round=2\n"
                "nofix E0204 a.nra:3:1 no machine-applicable fix: expected an expression\n"
                "refused std/x.nra it is a standard library file\nsummary: ...\n")
    same("migrate: a dry-run report", f"{report.edits} {report.hands} {sorted(report.refused)}",
         "{'E0201': 2} ['a.nra: E0204 a.nra:3:1 no machine-applicable fix: expected an expression'] "
         "['a.nra: std/x.nra it is a standard library file']")
    same("migrate: skipped paths", str([module.skipped(module.CATEGORIES["missing-semicolon"], path)
                                         for path in ("tests/ui/parser/a.nra", "tests/b.nra", "CHANGELOG.md")]),
         "[True, False, True]")
    report = module.Report()
    report.read("b.nra", "conflict E0201 b.nra:4:2 needs a hand: its fixes differ, one is \"x\"\n")
    same("migrate: a conflict needs a hand", str(report.hands),
         "['b.nra: E0201 b.nra:4:2 needs a hand: its fixes differ, one is \"x\"']")

    # --root names a tree to rewrite that need not hold the scripts: the
    # Markdown reader comes from migrate.py's own directory.
    with tempfile.TemporaryDirectory() as directory:
        tree = Path(directory)
        (tree / "docs").mkdir()
        (tree / "docs" / "a.md").write_text("# A\n\nText without examples.\n", encoding="utf-8")
        saved, module.ROOT = module.ROOT, tree
        try:
            report = module.Report()
            module.fix_markdown(Path("neura"), "docs/a.md", next(iter(module.CATEGORIES.values())), True, report)
        finally:
            module.ROOT = saved
        same("migrate: a --root tree without scripts/", f"{report.edits} {report.hands}", "{} []")

    # The literal rule: no diagnostic but the category's before the fix,
    # none at all after it.
    site = 'edit E0201 literal.nra:1:10 9+0 ";"\nsummary: ...\n'
    other = "error E0202 literal.nra:1:1 expected 'let'\nsummary: ...\n"
    clean = "summary: 0 edits ...\n"
    verdicts = [module.literal_verdict(site, site, clean), module.literal_verdict(other, "", None),
                module.literal_verdict(clean, clean, clean), module.literal_verdict(clean, site, clean),
                module.literal_verdict(site, site, other)]
    same("migrate: the literal rule", str([v and v.split(" ")[0:3] for v in verdicts]),
         "[None, ['it', 'does', 'not'], ['it', 'holds', 'no'], None, ['its', 'fixed', 'text']]")
    same("migrate: a literal edit, with its file, line and both texts",
         str(module.literal_changes("tests/a.cmake", 10, "let a = 1\nlet b = 2;\n", "let a = 1;\nlet b = 2;\n")),
         "['tests/a.cmake:10: - let a = 1\\n    + let a = 1;']")
    spelling = re.compile(r"#[A-Z]")
    cmake = "#[[ a #Deprecated note ]]\nset(X [[plain]])\n"
    same("migrate: a literal that holds only the spelling is a candidate",
         str([b[2] for b in module.embedded_blocks("tests/a.cmake", cmake, spelling)]), "[' a #Deprecated note ']")

    # A literal is edited only when every edit touches the retired spelling.
    spelled = re.compile(r"#[A-Z]\w*")
    found = 'edit E0272 literal.nra:1:1 0+1 "."\nsummary: ...\n'
    off = 'edit E0272 literal.nra:1:1 0+1 "."\nedit E0272 literal.nra:1:9 8+0 ";"\nsummary: ...\n'
    later = 'edit E0272 literal.nra:1:1 0+1 "." round=2\nsummary: ...\n'
    same("migrate: edits on the spelling", str([module.edits_off_spelling("#Tag x;", found, spelled),
                                                 module.edits_off_spelling("#Tag x; y", off, spelled) is not None,
                                                 module.edits_off_spelling("#Tag x;", later, spelled) is not None,
                                                 module.edits_off_spelling("#Tag x;", found, None) is not None]),
         "[None, True, True, True]")

    # An imported file's edit counts once, whichever program reaches it.
    report = module.Report()
    root = Path("/work")
    report.read("a.nra", 'edit E0201 lib/x.nra:1:10 9+0 ";"\nedit E0201 a.nra:2:10 19+0 ";"\n', root)
    report.read("b/b.nra", 'edit E0201 ../lib/x.nra:1:10 9+0 ";" round=2\n', root / "b")
    # Checked on its own, x.nra has its two edits in one round; from a, the
    # second in round 2, after the first moved it by one byte.
    report.read("lib/x.nra", 'edit E0201 x.nra:1:10 9+0 ";"\nedit E0201 x.nra:2:10 30+0 ";"\n', root / "lib")
    report.read("c.nra", 'edit E0201 lib/x.nra:1:10 9+0 ";"\nedit E0201 lib/x.nra:2:11 31+0 ";" round=2\n', root)
    same("migrate: an edit counted once per file and offset as read", str(report.edits), "{'E0201': 3}")
    refusal = subprocess.run([sys.executable, str(SCRIPTS / "migrate.py"), "missing-semicolon", "--neura", "neura"],
                             capture_output=True, text=True)
    same("migrate: a demonstration runs only with --dry-run",
         str(refusal.returncode == 2 and "runs only with --dry-run" in refusal.stderr), "True")

    # A test of a standard library area is checked with the area's support
    # modules, as its CTest entry passes them (tests/stdlib/area.cmake).
    same("migrate: the support directory of a test", str([
        module.support_directory(path) and module.support_directory(path).relative_to(module.ROOT).as_posix()
        for path in ("tests/stdlib/crypto-pki/certificate-tests.nra", "tests/stdlib/crypto-pki/traps/x.nra",
                     "tests/stdlib/json/json-tests.nra", "tests/ui/names/x.nra", "stdlib/std/json.nra")]),
         str(["tests/stdlib/crypto-pki/support", "tests/stdlib/crypto-pki/support", None, None, None]))

    # The tags category's spelling: '#' before a capitalised name or a tag
    # group, and not a C preprocessor line, a CMake bracket comment, a
    # colour, an HTML entity, or a Python comment.
    tags = re.compile(module.CATEGORIES["tags"].spelling)
    same("migrate: the tag spelling", str([bool(tags.search(text)) for text in (
        "#Deprecated", "    #[Final, Since(\"0.3.1\")]", "func(#Note(\"x\") v: int)", "#include <x>", "#endif",
        "#[[ a bracket comment ]]", "#[=[ another ]=]", "color: #fff;", "&#38;", "# Note: a comment",
        r'"let x = 1;\n#Pure\nlet f = 2;"', r'"\n#[Final]"', "sin#Pure", r"\n#endif")]),
         str([True, True, True] + [False] * 7 + [True, True, False, False]))

    # The list-type category's spelling runs from the element type, where
    # the fix writes `List<`, to the last `[list]` of the type.
    lists = re.compile(module.CATEGORIES["list-type"].spelling)
    same("migrate: the list suffix spelling", str([m and m.group(0) for m in (lists.search(text) for text in (
        "let x: int[list] = new;", "(int, string)[list]", "Map<string, int[list]>[list]", "T[][list]",
        "int[list][]", "values[0]", "let a = [list];", "f.Box<T>[list]"))]),
         str(["int[list]", "(int, string)[list]", "Map<string, int[list]>[list]", "T[][list]", "int[list]", None,
              None, "f.Box<T>[list]"]))

    # A `[list]` inside typeof(...) is found by lowering only once the rest
    # of the file checks, so a file that keeps one after the fix is listed.
    late = re.compile(module.CATEGORIES["list-type"].late[0])
    same("migrate: the list suffix inside typeof", str([bool(late.search(text)) for text in (
        "let a = typeof(int[list]).name;", "typeof( Box<int>[list] )", "typeof(List<int>)",
        "let a: int[list] = typeof(x);", "typeof(x);\nlet b: int[list];")]),
         str([True, True, False, False, False]))

    # list-suffix-text.py rewrites `[list]` in text the compiler does not
    # read: `->` is an arrow, and a suffix with no element is left alone, so
    # every line ends (a function type in parentheses once looped).
    text = load_script("list-suffix-text")
    same("list-suffix-text: elements, nesting, arrows and suffixes left alone", str([text.convert(line) for line in (
        "let x: int[list] = new;", "(int, string)[list]", "Map<string, int[list]>[list]", "T[][list]",
        "int[list][list][]", "(func() -> int)[list]", "(func(int) -> (int, bool))[list]", "f.Box<T>[list]",
        "Base$k[list]", "let a = [list];", "f(x)[list]", ") [list]", "Map<f(x)[list], int>[list]")]),
         str([("let x: List<int> = new;", 0), ("List<(int, string)>", 0), ("List<Map<string, List<int>>>", 0),
              ("List<T[]>", 0), ("List<List<int>>[]", 0), ("List<(func() -> int)>", 0),
              ("List<(func(int) -> (int, bool))>", 0), ("List<f.Box<T>>", 0), ("List<Base$k>", 0),
              ("let a = [list];", 1), ("f(x)[list]", 1), (") [list]", 1), ("List<Map<f(x)[list], int>>", 1)]))
    with tempfile.TemporaryDirectory() as directory:
        sample = Path(directory) / "sample.py"
        sample.write_text("a = '(func() -> int)[list]'\nb = 'int[list]'\nc = 'f(x)[list]'\n", encoding="utf-8")
        result = subprocess.run([sys.executable, str(SCRIPTS / "list-suffix-text.py"), f"{sample}:1,3"],
                                capture_output=True, text=True, timeout=60)
        same("list-suffix-text: only the lines given, and a suffix left alone is reported",
             str((result.returncode, sample.read_text(encoding="utf-8"), result.stdout.count("left 1"))),
             str((1, "a = 'List<(func() -> int)>'\nb = 'int[list]'\nc = 'f(x)[list]'\n", 1)))
    # The character-class category's spelling: the class after a module
    # alias, a `new` of it, and the field read; not the module's own path, a
    # parameter named code_point, or a `new` of another class.
    category = module.CATEGORIES["character-class"]
    spelled = re.compile(category.spelling)
    same("migrate: the retired Character spelling", str([bool(spelled.search(text)) for text in (
        "let c: character.Character = x;", "new character.Character(65)", "new Character(65)", "c.code_point",
        "import Std.Core.Character as character;", "func(code_point: uint32)", "new User(7)",
        "character.is_letter(c)")]), str([True] * 4 + [False] * 4))
    same("migrate: the retired Character skips its own tests", str([module.skipped(category, path) for path in (
        "tests/ui/types/retired-character-class.nra", "docs/diagnostics/E0587.md",
        "tests/stdlib/character/character-tests.nra")]), "[True, True, False]")
    # Where lowering stops in a file that holds the class, the sites after
    # it are not seen: a value `char` where the class was a reference
    # (nil, a class bound, an `any` identity, a class-typed slot) needs a
    # hand, with the reason. A stop in a file without the class does not.
    with tempfile.TemporaryDirectory() as directory:
        tree = Path(directory)
        (tree / "tests").mkdir()
        (tree / "tests/held.nra").write_text("let c: ch.Character = nil;\n", encoding="utf-8")
        (tree / "tests/plain.nra").write_text("let x: int32 = \"t\";\n", encoding="utf-8")
        (tree / "tests/fixed.nra").write_text("let c: char = nil;\n", encoding="utf-8")
        report = module.Report(category=category)
        report.read("tests/held.nra", "error E0425 held.nra:1:24 nil requires a class reference type\n",
                    tree / "tests")
        report.read("tests/held.nra", "error E0403 held.nra:2:16 expected int32, got string\n", tree / "tests")
        report.read("tests/plain.nra", "error E0403 plain.nra:1:16 expected int32, got string\n", tree / "tests")
        # A real run reads the report after the fix is written: the edit in
        # the same report marks the file.
        report.read("tests/fixed.nra", 'edit E0587 fixed.nra:1:8 7+12 "char"\n'
                    "error E0418 fixed.nra:1:8 type argument char does not satisfy the bound class\n"
                    "error E0493 fixed.nra:1:8 operation is not defined for any\n"
                    "error E0403 fixed.nra:1:8 expected Base, got char\n"
                    "error E0999 fixed.nra:1:8 something else\n", tree / "tests")
        same("migrate: where lowering stops on a former Character", "\n".join(report.hands + ["--"] + report.stopped),
             "tests/held.nra: E0425 held.nra:1:24 nil requires a class reference type: a char is a value, never "
             "nil; write char? or a sentinel character\n"
             "tests/held.nra: E0403 held.nra:2:16 expected int32, got string: lowering stops here, so the sites "
             "after it are not seen\n"
             "tests/fixed.nra: E0418 fixed.nra:1:8 type argument char does not satisfy the bound class: a char is "
             "a value, not a class reference\n"
             "tests/fixed.nra: E0493 fixed.nra:1:8 operation is not defined for any: a char in an any has no "
             "identity; compare the values\n"
             "tests/fixed.nra: E0403 fixed.nra:1:8 expected Base, got char: a char is a value, not a class "
             "reference\n"
             "tests/fixed.nra: E0999 fixed.nra:1:8 something else: lowering stops here, so the sites after it "
             "are not seen\n"
             "--\n"
             "tests/plain.nra: E0403 plain.nra:1:16 expected int32, got string")

    # A file reaches the class's module without spelling the class: a star
    # or listed import, an alias, a qualified path. A stop there needs a hand
    # as well, so the counts never say no hand while such a file fails.
    with tempfile.TemporaryDirectory() as directory:
        tree = Path(directory) / "tests"
        tree.mkdir()
        files = {
            "star.nra": ("import * from Std.Core.Character;\nlet c = of(65);\nlet n = c == nil;\n",
                         "error E0425 star.nra:3:14 nil requires a class reference type\n"),
            "listed.nra": ("import { of } from Std.Core.Character;\nlet m = biggest(of(65), of(90));\n",
                           "error E0418 listed.nra:2:17 type argument char does not satisfy the bound "
                           "Comparable<char> of type parameter 'T'\n"),
            "alias.nra": ("import Std.Core.Character as ch;\nlet k: class = ch.from_text(\"a\");\n",
                          "error E0403 alias.nra:2:16 expected class, got char\n"),
            "qualified.nra": ("let c = Std.Core.Character.try_of(65);\n",
                              "error E0304 qualified.nra:1:9 unknown name 'Std'\n"),
            "other.nra": ("let x: int32 = \"t\";\n", "error E0403 other.nra:1:16 expected int32, got string\n"),
            "clean.nra": ("import Std.Core.Character as ch;\nlet c = ch.of(65);\n", "summary: 0 edits\n"),
        }
        report = module.Report(category=category)
        for name, (text, output) in files.items():
            (tree / name).write_text(text, encoding="utf-8")
            report.read(f"tests/{name}", output, tree)
        same("migrate: a stop in a file that reaches Std.Core.Character", "\n".join(report.hands + ["--"] + report.stopped),
             "tests/star.nra: E0425 star.nra:3:14 nil requires a class reference type: a char is a value, never nil; "
             "write char? or a sentinel character\n"
             "tests/listed.nra: E0418 listed.nra:2:17 type argument char does not satisfy the bound Comparable<char> "
             "of type parameter 'T': a char is a value, not a class reference\n"
             "tests/alias.nra: E0403 alias.nra:2:16 expected class, got char: a char is a value, not a class reference\n"
             "tests/qualified.nra: E0304 qualified.nra:1:9 unknown name 'Std': lowering stops here, so the sites after "
             "it are not seen\n"
             "--\n"
             "tests/other.nra: E0403 other.nra:1:16 expected int32, got string")

    # A re-blessed expectation that no source edit reached is kept only where
    # each changed line is the old one with the printed tag form replaced.
    printed = module.CATEGORIES["tags"].printed
    pattern = re.compile(printed[0])
    before = "  = note: an #Internal declaration is usable only from 'acme'\n5 |  .Internal\n"
    same("migrate: an expectation changed by the printed form alone", str([
        module.printed_only(before, before.replace("#Internal", ".Internal"), pattern, printed[1]),
        module.printed_only(before, before.replace("#Internal", ".Internal").replace("acme", "other"), pattern,
                            printed[1]),
        module.printed_only(before, before + "extra\n", pattern, printed[1]),
        module.printed_only("color #fff and C#\n", "color .fff and C.\n", pattern, printed[1])]),
        "[True, False, False, False]")

    # --verify compares blobs of the produced tree and of the commit.
    produced = module.tree_blobs("100644 aaa 0\ta.nra\n100644 bbb 0\tb.nra\n160000 ccc 0\tthird_party/x\n")
    wanted = module.tree_blobs("100644 blob aaa\ta.nra\n100644 blob ddd\tb.nra\n100644 blob eee\tc.nra\n"
                               "160000 commit fff\tthird_party/x\n")
    same("migrate: files that differ from the commit", str(module.differing(produced, wanted)), "['b.nra', 'c.nra']")


def main() -> int:
    released = "# Changelog\n\n## Unreleased\n\n## [1.2.3] - 2026-01-02\n\n### Added\n"
    release_tag("a release candidate", "v1.2.3-rc.2", "1.2.3", "# Changelog\n\n## Unreleased\n", None)
    release_tag("a final version with a changelog section", "v1.2.3", "1.2.3", released, None)
    release_tag("a final version without a changelog section", "v1.2.3", "1.2.3", "# Changelog\n\n## Unreleased\n",
                "CHANGELOG.md has no `## [1.2.3] - <date>` section")
    release_tag("a tag for another version", "v1.2.4-rc.1", "1.2.3", released, "VERSION holds 1.2.3")
    release_tag("a tag that is not a version", "v1.2", "1.2.3", released, "a release tag is")
    release_tag("a candidate numbered zero", "v1.2.3-rc.0", "1.2.3", released, "a release tag is")
    release_tag("another prerelease kind", "v1.2.3-beta.1", "1.2.3", released, "a release tag is")

    settings("settings that match", {}, None)
    settings("a changed value", {"actions_permissions.json": {"enabled": True, "allowed_actions": "all"}},
             'actions/permissions.allowed_actions: expected "selected", found "all"')
    settings("a missing value", {"actions_permissions.json": {"enabled": True}}, "allowed_actions: missing")
    settings("a setting that cannot be read", {"alerts.json": None}, "alerts: cannot read")
    settings("a ruleset that was deleted", {"rulesets.json": []}, 'no ruleset named "main" exists')
    settings("a ruleset without a file", {"rulesets.json": [{"id": 7, "name": "main"}, {"id": 8, "name": "other"}]},
             '"other" exists on GitHub and has no file')
    settings("a ruleset with a rule removed", {"rulesets_7.json": dict(RULESET, rules=[{"type": "deletion"}])},
             "expected 2 entries, found 1")
    settings("a ruleset with a weaker rule", {"rulesets_7.json": dict(RULESET, rules=[
        {"type": "deletion"}, {"type": "pull_request", "parameters": {"required_approving_review_count": 1}}])},
        "no entry matches")
    settings("a ruleset with a bypass actor", {"rulesets_7.json": dict(RULESET, bypass_actors=[{"actor_id": 5}])},
             "bypass_actors: expected 0 entries, found 1")
    settings("a disabled ruleset", {"rulesets_7.json": dict(RULESET, enforcement="disabled")},
             'enforcement: expected "active", found "disabled"')

    step = "      - name: Check out\n"
    workflow("a workflow that follows the rules", "", "", None)
    workflow("an action pinned to a tag", f"checkout@{COMMIT}", "checkout@v1", "not pinned to a full commit hash")
    workflow("an action pinned to a short hash", f"checkout@{COMMIT}", "checkout@0123456",
             "not pinned to a full commit hash")
    workflow("a reusable workflow from another repository", "./.github/workflows/reusable.yml",
             "example/project/.github/workflows/reusable.yml@main", "not pinned to a full commit hash")
    workflow("a container image without a digest", step, "      - uses: docker://alpine:3.20\n" + step, "image digest")
    workflow("a flow-style step", step, "      - {uses: example/action@v1}\n" + step, "cannot read the `uses` line")
    workflow("a checkout that keeps credentials", "          persist-credentials: false\n", "",
             "persist-credentials: false")
    workflow("a checkout that sets persist-credentials to true", "persist-credentials: false",
             "persist-credentials: true", "persist-credentials: false")
    workflow("no permissions", "permissions:\n  contents: read\n", "", "no top-level `permissions`")
    workflow("write-all permissions", "permissions:\n  contents: read\n", "permissions: write-all\n", "write-all")
    workflow("no concurrency", "concurrency:\n", "other:\n", "no top-level `concurrency`")
    workflow("a job without a timeout", "    timeout-minutes: 10\n", "", "job `build` has no `timeout-minutes`")
    workflow("the pull_request_target trigger", "  pull_request:\n", "  pull_request_target:\n", "pull_request_target")
    workflow("the workflow_run trigger in a list", "on:\n  pull_request:\n  push:\n    branches:\n      - main\n",
             "on: [push, workflow_run]\n", "workflow_run")
    workflow("tab indentation", "    timeout-minutes: 10", "\ttimeout-minutes: 10", "indented with a tab")

    docs("links that resolve", {
        "README.md": "# Top\n\n[a](docs/A.md) [b](docs/A.md#integer-arithmetic) [c](docs/A.md#93-arraylistt) "
                     "[d](docs/A.md#twice-1) [e](#top) [f](docs/) [g](https://example.com/x) ![h](docs/A.md)\n",
        "docs/A.md": PAGE,
        "wiki/Home.md": f"[p](Page) [q](Page#integer-arithmetic) [r]({WIKI}/Page#twice) [s]({WIKI}) "
                        f"[t]({BLOB}/docs/A.md#integer-arithmetic) [u]({BLOB}/docs/A.md#L3)\n",
        "wiki/Page.md": PAGE,
    }, None)
    docs("links inside code", {"README.md": "`[a](Missing.md)`\n\n```\n[b](Gone.md)\n```\n"}, None)
    docs("a missing file", {"README.md": "[a](docs/Missing.md)\n"}, "docs/Missing.md does not exist")
    docs("a missing image", {"README.md": "![logo](artwork/none.png)\n"}, "artwork/none.png does not exist")
    docs("a missing heading", {"README.md": "[a](docs/A.md#nope)\n", "docs/A.md": PAGE}, "no heading `#nope`")
    docs("a heading inside a code block", {"README.md": "[a](docs/A.md#not-a-heading)\n", "docs/A.md": PAGE},
         "no heading `#not-a-heading`")
    docs("a missing heading in the same page", {"README.md": "# Top\n\n[a](#bottom)\n"}, "no heading `#bottom`")
    docs("a missing heading in an HTML link", {"README.md": '# Top\n\n<a href="#nowhere">x</a>\n'},
         "no heading `#nowhere`")
    docs("a link that leaves the repository", {"README.md": "[a](../outside.md)\n"}, "leaves the repository")
    docs("a missing wiki page", {"wiki/Home.md": "[a](Nowhere)\n"}, "no wiki page wiki/Nowhere.md")
    docs("a missing heading in a wiki URL", {"wiki/Home.md": f"[a]({WIKI}/Page#nope)\n", "wiki/Page.md": PAGE},
         "no heading `#nope`")
    docs("a repository URL to a missing path", {"wiki/Home.md": f"[a]({BLOB}/src/gone.cpp)\n"},
         "src/gone.cpp does not exist")

    wiki("pages that match", lambda root: None, None)
    wiki("a stale page", lambda root: (root / "wiki" / "Types.md").write_text("# Page\n", encoding="utf-8"),
         "wiki/Types.md: is stale")
    wiki("an edited generated page",
         lambda root: (root / "wiki" / "Status.md").write_text(
             (root / "wiki" / "Status.md").read_text(encoding="utf-8") + "\nextra\n", encoding="utf-8"),
         "wiki/Status.md: is stale")
    wiki("a missing page", lambda root: (root / "wiki" / "Tooling.md").unlink(), "wiki/Tooling.md: is missing")
    wiki("an unknown wiki page", lambda root: (root / "wiki" / "Notes.md").write_text("# Notes\n", encoding="utf-8"),
         "wiki/Notes.md: neither generated")
    wiki("a docs page with no wiki page", lambda root: (root / "docs" / "Extra.md").write_text("# E\n", encoding="utf-8"),
         "docs/Extra.md: has no wiki page")
    wiki("a missing hand-written page", lambda root: (root / "wiki" / "Home.md").unlink(),
         "wiki/Home.md: listed as hand-written but does not exist")
    wiki("a repository-only page", lambda root: (root / "docs" / "Wiki.md").write_text("# W\n", encoding="utf-8"), None)

    generator = load_script("generate-wiki")
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        for path in ("docs/lang/Status.md", "docs/runtime/NVM.md", "docs/lang/Stdlib.md", "docs/Wiki.md",
                     "README.md", "wiki/Home.md", "wiki/Stdlib.md", "src/main.cpp"):
            (root / path).parent.mkdir(parents=True, exist_ok=True)
            (root / path).write_text("", encoding="utf-8")
        for name, link, wanted in (
            ("a docs page with a wiki page", "[a](Status.md)", "[a](Status)"),
            ("a docs page and anchor", "[a](Status.md#open-decisions)", "[a](Status#open-decisions)"),
            ("a page in another docs directory", "[a](../runtime/NVM.md#x)", "[a](NVM#x)"),
            ("the renamed standard library plan", "[a](Stdlib.md#18-implementation-decisions)",
             "[a](Stdlib-Design#18-implementation-decisions)"),
            ("a docs page with no wiki page", "[a](../Wiki.md)", f"[a]({BLOB}/docs/Wiki.md)"),
            ("a repository file", "[a](../../src/main.cpp#L3)", f"[a]({BLOB}/src/main.cpp#L3)"),
            ("a repository directory", "[a](../../src/)", f"[a]({BLOB.replace("blob", "tree")}/src)"),
            ("a hand-written wiki page", "[a](../../wiki/Stdlib.md#x)", "[a](Stdlib#x)"),
            ("the wiki home page", "[a](../../wiki/Home.md)", "[a](Home)"),
            ("a link with a title", '[a](Status.md "t")', '[a](Status "t")'),
            ("an angle-bracket target", "[a](<Status.md>)", "[a](<Status>)"),
            ("an image", "![a](../../src/main.cpp)", f"![a]({BLOB}/src/main.cpp)"),
            ("a reference definition", "[a]: Status.md", "[a]: Status"),
            ("an HTML link", '<a href="Status.md">a</a>', '<a href="Status">a</a>'),
            ("a link text with a code span", "[`a`](Status.md)", "[`a`](Status)"),
            ("a link split over two lines", "[a\nb](Status.md)", "[a\nb](Status)"),
            ("a same-page link", "[a](#heading)", "[a](#heading)"),
            ("an external link", "[a](https://example.com/Status.md)", "[a](https://example.com/Status.md)"),
            ("a mail link", "[a](mailto:x@example.com)", "[a](mailto:x@example.com)"),
            ("a link in a code span", "`[a](Status.md)` and [b](Status.md)", "`[a](Status.md)` and [b](Status)"),
            ("a link in a fenced block", "```text\n[a](Status.md)\n```\n[b](Status.md)",
             "```text\n[a](Status.md)\n```\n[b](Status)"),
            ("a link in a longer fence", "````md\n```\n[a](Status.md)\n````\n[b](Status.md)",
             "````md\n```\n[a](Status.md)\n````\n[b](Status)"),
            ("a link in a tilde fence", "~~~\n[a](Status.md)\n~~~\n[b](Status.md)",
             "~~~\n[a](Status.md)\n~~~\n[b](Status)"),
        ):
            same(f"generate-wiki: {name}",
                 generator.rewrite_links(link, "docs/lang/Types.md", root, "example/project"),
                 wanted)
        page = generator.generate("docs/lang/Status.md", "\n# Title\n\nBody [a](Types.md).\n", root, "example/project")
        same("generate-wiki: the generated page", page, generator.COMMENT.format(path="docs/lang/Status.md")
             + "\n# Title\n\n" + generator.NAVIGATION + "\n\nBody [a](Types).\n")

    examples("every directive", {
        "README.md": block("check"),
        "docs/A.md": block("run") + "\n```text\nhi\n```\n" + block("test") + block("rejected: unknown name")
                     + block("fragment: a single declaration", "\n"),
    }, None)
    examples("a block that is not Neura", {"docs/A.md": "```text\nplain\n```\n```sh\nls\n```\n"}, None)
    examples("a missing directive", {"docs/A.md": block(None)}, "docs/A.md:3: a ```neura block has no")
    examples("a missing directive in the README", {"README.md": block(None)}, "README.md:3: a ```neura block has no")
    examples("a directive two lines above", {"docs/A.md": "<!-- example: check -->\n\n\n```neura\nlet x = 1;\n```\n"},
             "docs/A.md:4: a ```neura block has no")
    examples("a directive in a nested directory", {"docs/lang/B.md": block(None)}, "docs/lang/B.md:3:")
    examples("an unknown directive", {"docs/A.md": block("compile")}, "unknown example directive `compile`")
    examples("a fragment without a reason", {"docs/A.md": block("fragment")}, "`example: fragment` needs a reason")
    examples("a fragment with an empty reason", {"docs/A.md": block("fragment:  ")}, "`example: fragment` needs a reason")
    examples("a rejected block without text", {"docs/A.md": block("rejected")}, "`example: rejected` needs")
    examples("a check with an argument", {"docs/A.md": block("check: yes")}, "`example: check` takes no argument")
    examples("an error block with a code", {"docs/A.md": block("error: E0401")}, None)
    examples("an error block without a code", {"docs/A.md": block("error")}, "`example: error` needs the diagnostic code")
    examples("an error block with text for a code", {"docs/A.md": block("error: unknown name")},
             "`example: error` needs the diagnostic code")

    diagnostics("a code with a page and a failing example", {}, None)
    diagnostics("a construction without a code", {"src/lexer.cpp": 'throw Diagnostic(span, "invalid character");\n'},
                "src/lexer.cpp:1: a diagnostic is constructed without")
    diagnostics("a construction with an exemption",
                {"src/model.hpp": '// diagnostic-code: none: the model itself\nDiagnostic(span, "x");\n'}, None)
    diagnostics("an unregistered code", {"src/parser.cpp": 'throw Diagnostic(span, "x").with_code("E0299");\n'},
                "E0299 is not in the registry")
    diagnostics("a registered code that nothing uses", {"src/lexer.cpp": "\n"}, "E0101 is registered but no diagnostic")
    diagnostics("a code without a page", {"docs/diagnostics/E0101.md": None}, "E0101 has no explain page")
    diagnostics("a page with another title", {"docs/diagnostics/E0101.md": DIAGNOSTIC_FILES["docs/diagnostics/E0101.md"]
                .replace("invalid character", "bad character", 1)}, "the first line must be")
    diagnostics("a page for no code", {"docs/diagnostics/E0102.md": "# E0102: x\n"}, "E0102 is not a registered code")
    diagnostics("a code that nothing exercises", {"docs/diagnostics/E0101.md": "# E0101: invalid character\n\n"
                "<!-- example: check -->\n```neura\nlet x = 1;\n```\n"}, "no failing example")
    diagnostics("a page that says why it has no failing example", {
        "docs/diagnostics/E0101.md": "# E0101: invalid character\n\n<!-- diagnostic: not reproducible: bytes -->\n\n"
                                     "<!-- example: check -->\n```neura\nlet x = 1;\n```\n",
        "tests/ui/lexer/a.stderr": "error[E0101]: invalid character\n"}, None)
    ui_page = ("# E0101: invalid character\n\n<!-- diagnostic: failing example: tests/ui/lexer/deep.nra -->\n\n"
               "<!-- example: fragment: schematic -->\n```neura\nlet x = $;\n```\n\n"
               "<!-- example: check -->\n```neura\nlet x = 1;\n```\n")
    ui_test = {"docs/diagnostics/E0101.md": ui_page, "tests/ui/lexer/deep.nra": "let x = $;\n",
               "tests/ui/lexer/deep.stderr": "error[E0101]: invalid character\n"}
    diagnostics("a UI test named as the failing example", ui_test, None)
    diagnostics("a UI test named as the failing example that does not exist",
                {**ui_test, "tests/ui/lexer/deep.nra": None, "tests/ui/lexer/deep.stderr": None},
                "the failing example tests/ui/lexer/deep.nra does not exist")
    diagnostics("a UI test named as the failing example that reports another code",
                {**ui_test, "tests/ui/lexer/deep.stderr": "error[E0102]: x\n\nerror[E0101]: invalid character\n"},
                "the failing example tests/ui/lexer/deep.nra reports E0102 first, not E0101")
    diagnostics("a failing example named outside tests/ui",
                {**ui_test, "docs/diagnostics/E0101.md": ui_page.replace("tests/ui/lexer/deep.nra", "docs/deep.nra")},
                "the failing example docs/deep.nra is not a .nra file under tests/ui")
    reserved = {
        "src/util/diagnostic_codes.def": DIAGNOSTIC_FILES["src/util/diagnostic_codes.def"]
                                     .replace("NEURA_DIAGNOSTIC", "NEURA_RESERVED_DIAGNOSTIC"),
        "docs/diagnostics/E0101.md": DIAGNOSTIC_FILES["docs/diagnostics/E0101.md"]
                                   .replace("<!-- example: error: E0101 -->", "<!-- diagnostic: not reproducible: later phase -->"),
    }
    diagnostics("a reserved code with an explain page", {**reserved, "src/lexer.cpp": None}, None)
    diagnostics("a reserved code that an active diagnostic uses", reserved, "E0101 is reserved but is declared active or emitted")
    retired = {**reserved, "src/util/diagnostic_codes.def": DIAGNOSTIC_FILES["src/util/diagnostic_codes.def"]
                                                           .replace("NEURA_DIAGNOSTIC", "NEURA_RETIRED_DIAGNOSTIC")}
    diagnostics("a retired code with its page", {**retired, "src/lexer.cpp": None}, None)
    diagnostics("a retired code that a diagnostic still uses", retired, "E0101 is retired but is declared active or emitted")
    examples("a run without expected output", {"docs/A.md": block("run")}, "must be followed by a ```text block")
    examples("a run followed by another kind of block", {"docs/A.md": block("run") + "\n```sh\nls\n```\n"},
             "must be followed by a ```text block")

    ran = '<testcase name="a" status="run"/><testcase name="b" status="run"/>'
    report("every test ran", ran, 2, None)
    report("fewer tests than the minimum", ran, 3, "at least 3 are required")
    report("no tests", "", 1, "at least 1 are required")
    report("a skipped test", ran + '<testcase name="c" status="notrun"><skipped message="no libclang"/></testcase>',
           2, "c: skipped (no libclang)")
    report("a skipped test with its reason", ran + '<testcase name="c" status="notrun"><skipped message="SKIP_RETURN_CODE=77"/>'
           '<system-out>building\nSKIP: c needs a desktop: session 0\n</system-out></testcase>', 2,
           "c: skipped (SKIP_RETURN_CODE=77): SKIP: c needs a desktop: session 0")
    report("a disabled test", ran + '<testcase name="c" status="disabled"/>', 2, "c: status `disabled`, not run")
    report("a failed test", ran + '<testcase name="c" status="fail"><failure message="x"/></testcase>', 2, "c: failed")
    report("a missing report", None, 1, "cannot read the test report")
    passed = ''.join(f'<testcase name="{name}" status="run"/>' for name in ("setup", "a", "b", "c"))
    inventory("registered entries that match", "registered", None)
    inventory("an entry that is no longer registered", "registered", "c: in the inventory but not registered",
              tests=INVENTORY_LISTING["tests"][:3] + INVENTORY_LISTING["tests"][4:])
    inventory("an entry that no inventory names", "registered", "d: registered but not in the inventory",
              tests=[*INVENTORY_LISTING["tests"], {"name": "d", "properties": []}])
    inventory("a not-run entry without a reason", "registered", "`not run` needs a reason",
              text=INVENTORY.replace("too slow here", ""))
    inventory("a name listed twice", "registered", "`b` is listed twice", text=INVENTORY + "b\n")
    inventory("the selection leaves out not-run entries", "select", None)
    inventory("every selected entry ran", "ran", None, cases=passed)
    inventory("a selected entry missing from the report", "ran", "c: selected but not in the report",
              cases=passed.replace('<testcase name="c" status="run"/>', ""))
    inventory("a not-run entry that ran", "ran", "crypto-x: ran but was not selected",
              cases=passed + '<testcase name="crypto-x" status="run"/>')
    inventory("a skipped entry with its reason", "ran", "b: skipped (SKIP_RETURN_CODE=77): SKIP: b needs a desktop",
              cases=passed.replace('<testcase name="b" status="run"/>', '<testcase name="b" status="notrun">'
                                   '<skipped message="SKIP_RETURN_CODE=77"/><system-out>SKIP: b needs a desktop'
                                   '</system-out></testcase>'))
    # Shard 1 of 2 is a and c; CTest adds a's fixture setup by itself.
    shard = ["--shards", "2", "--shard", "1"]
    inventory("a shard with the fixture setup it requires", "ran", None,
              cases=''.join(f'<testcase name="{name}" status="run"/>' for name in ("setup", "a", "c")), extra=shard)
    inventory("a shard that ran another shard's entry", "ran", "b: ran but was not selected", cases=passed, extra=shard)
    inventory_shards()
    windows_binaries()
    emsdk()
    web_media_types()
    web_output_encoding()

    site("a site that follows the rules", {}, None)
    home("a missing file", 'src="assets/logo.png"', 'src="assets/none.png"', "site/assets/none.png does not exist")
    home("a file name with different capitals", 'href="assets/site.css"', 'href="assets/Site.css"',
         "site/assets/Site.css does not exist")
    home("a reference that starts with `/`", 'href="./"', 'href="/assets/site.css"', "starts with `/`")
    home("a link that leaves the site", 'href="./"', 'href="../README.md"', "leaves the site")
    home("a directory without a home page", 'href="guide/"', 'href="assets/"', "site/assets/index.html does not exist")
    home("a missing id in the same page", 'href="#start"', 'href="#nowhere"', 'no element with `id="nowhere"`')
    home("a missing id in another page", "guide/index.html#part", "guide/index.html#gone",
         'no element with `id="gone"` in site/guide/index.html')
    home("a stylesheet from another host", 'href="assets/site.css"', 'href="https://example.com/site.css"',
         "is loaded from another host")
    home("a script from another host without a scheme", "<body>", '<body><script src="//example.com/x.js"></script>',
         "is loaded from another host")
    home("a larger image from another host", 'srcset="assets/logo.png 2x"',
         'srcset="assets/logo.png, https://example.com/logo.png 2x"', "is loaded from another host")
    home("a missing file in a style element", "</head>",
         "<style>\nbody { background: url(assets/gone.png); }\n</style></head>",
         "site/index.html:8: `assets/gone.png`: site/assets/gone.png does not exist")
    home("a base element", "<title>", '<base href="https://example.com/"><title>', "must not have a `<base>` element")
    home("a repository link to a missing path", f"{BLOB}/docs/A.md", f"{BLOB}/docs/Gone.md",
         "docs/Gone.md does not exist")
    home("a link to a missing wiki page", f"{WIKI}/Page", f"{WIKI}/Nowhere", "no wiki page wiki/Nowhere.md")
    site("a missing file in a stylesheet", {"site/assets/site.css": 'body { background: url("gone.png"); }\n'},
         "site/assets/site.css:1: `gone.png`: site/assets/gone.png does not exist")
    site("a stylesheet imported from another host",
         {"site/assets/site.css": '@import "https://example.com/font.css";\n'}, "is loaded from another host")
    site("a listing that differs from its source", {"examples/hello.nra": "let x = 2 < 1;\n"},
         "the listing differs from `examples/hello.nra`")
    home("a listing whose source is missing", 'data-source="examples/hello.nra"', 'data-source="examples/gone.nra"',
         "which is not a file in the repository")
    site("a file whose name starts with a dot", {"site/.well-known/security.txt": "x"}, "starts with `.`")
    site("no home page", {"site/index.html": None}, "the site needs a home page")
    site("a missing-address page without a head", {"site/404.html": "<p>missing</p>\n"}, "has no `<head>`")

    documents("documents that follow the rules", {}, None)
    documents("a link to a document the site does not publish", {"docs/Guide.md": "# Guide\n\n[A](A.md)\n"},
              "which the site does not publish")
    unlisted = CONTENTS + '[unlisted]\ninclude = ["docs/*.md", "wiki/*.md"]\nexclude = ["wiki/Skip.md"]\n'
    documents("an unlisted document is published when it matches", {
        "site/contents.toml": unlisted, "docs/New.md": "# New\n\n[Guide](Guide.md)\n",
        "docs/Guide.md": GUIDE + "\n[New](New.md) and [the wiki's copy](../wiki/Ref.md)\n",
        "wiki/Ref.md": "# Reference\n", "wiki/Skip.md": "# Skip\n"}, None)
    documents("an excluded document is not published", {
        "site/contents.toml": unlisted, "wiki/Skip.md": "# Skip\n",
        "docs/Guide.md": GUIDE + "\n[Skip](../wiki/Skip.md)\n"}, "which the site does not publish")
    documents("a link to a missing heading", {"docs/Guide.md": "# Guide\n\n[R](Ref.md#nowhere)\n"},
              "names no heading there")
    documents("a link to a file that does not exist", {"docs/Guide.md": "# Guide\n\n[G](gone.nra)\n"},
              "which is not in the repository")
    documents("a listed document that does not exist",
              {"site/contents.toml": CONTENTS.replace("docs/Guide.md", "docs/Gone.md")}, "not a file in the repository")
    documents("a missing partial", {"site/index.html": HOME.replace("<body>", "<body>\n<!-- include: nothing -->")},
              "no partial")
    documents("a markdown include of a missing heading",
              {"site/index.html": HOME.replace("<body>", "<body>\n<!-- markdown: docs/Ref.md#gone -->")},
              "has no heading `#gone`")
    documents("a file of site/ where a document is published", {"site/docs/Guide.html": "<p>x</p>\n"},
              "has the path of a page the build generates")
    documents_build()
    markdown()
    source_syntax()
    redirects()
    numeric_source_syntax()
    site_build()
    expectation_shift()
    tag_substitution()
    migration_images()
    migrate_reading()
    collection_renames()

    print(f"{failures} unexpected results.")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
