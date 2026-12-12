#!/usr/bin/env python3
"""Rewrite one category of retired forms over the whole repository.

A category of the language revision is a set of diagnostic codes whose
machine-applicable fixes rewrite a retired form (docs/lang/Tooling.md, Fixes).
This script applies them with `neura check --fix --fix-only=<codes>` to every
kind of file that holds Neura source, so that one commit is one category:

1. the standard library, one file at a time, with --fix-library (the working
   tree's own library; run from inside the tree, with its own build);
2. the `.nra` files of tests/, examples/ and templates/, in parallel; a file
   that imports another lets the fix reach it too, so the pass repeats until
   nothing changes. A UI test whose expectation holds one of the category's
   codes shows the retired form on purpose and is left alone;
3. Neura source embedded in tests: CMake bracket arguments (`[=[ ... ]=]`),
   Python triple-quoted strings without escapes, and C++ raw strings. Such
   a literal is edited only when it is Neura by this rule: it lexes and
   parses with no diagnostic but the category's own codes before the fix,
   and with none at all after it. One that checks as a program on its own
   is fixed as one, with typed fixes, the others with `--syntax-only`. A
   literal that fails the rule is never edited, nor one with an edit that
   does not touch the retired spelling (the category's `spelling` pattern;
   a category without one edits no literal). A literal left alone is listed
   when it holds the spelling or a site, and so is every other line of
   these files that holds the spelling. Every literal edit is printed with
   its file, line, and both texts;
4. the ```neura blocks of the Markdown documentation: `check`, `run` and
   `test` blocks as programs; the others with `--syntax-only`, and only as
   a literal is (no other diagnostic, every edit on the retired spelling),
   so an expression fragment gets no ';'. An `error`, `rejected` or
   `warning` example of one of the category's codes shows the form on
   purpose and is left alone (listed when it holds a site); an example of
   another code is edited where every edit is on the retired spelling, is
   listed as a diagnostic example edited, and must then still report its
   documented code (check-doc-examples.py). Running text
   is never edited; the lines that mention the retired form (the category's
   `prose` pattern) are listed for the documentation;
5. then, unless --dry-run, the UI expectations of every area it touched are
   re-blessed (`ui-test.py --bless`; `.fixed` files are regenerated there),
   and check-expectation-shift.py checks them against the source edits;
6. for a category whose compiler messages print the form differently (its
   `printed` rule), unless --dry-run, every other UI area whose expectations
   hold the old printed form is re-blessed too, so an expectation that no
   source edit reached, such as one a merged base brought, follows the
   compiler. Such an expectation is kept only where each changed line is the
   old line with the printed form replaced; any other change needs a hand.

Files that keep the retired form on purpose (its own tests, history) are the
category's `skip` patterns. The script ends with what needs a hand: sites
without a fix, blocks it could not rewrite, files refused, prose to edit.

Usage: migrate.py CATEGORY... --neura BIN [--dry-run] [--jobs N] [--paths PREFIX...]
       migrate.py CATEGORY... --neura BIN --verify PARENT COMMIT [--hand FILE...]

Several categories whose sites share a test or a library program run as
one: their codes are fixed together, in one commit, and every expectation
shift must be explained by an edit of one of them. One category runs as it
always has.

The exit status is 0 when nothing needs a hand and 1 otherwise. A
demonstration category runs only with --dry-run (or inside --verify's
scratch tree). Edits are counted once per file, offset and round, whichever
program's check reaches the file.

--verify checks that COMMIT is this script's output: it extracts PARENT into
a scratch tree (with a throwaway repository of its own, so the library's
`.git` condition holds there), stages BIN, which must be built from COMMIT,
into the scratch tree's build/, runs the category there, and compares every
file with COMMIT's. It prints the files that differ and passes when they
are exactly the files given with --hand, those COMMIT changed by hand. The
dry-run report cannot serve for this: its positions after the first round
are in the text of the earlier rounds.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import dataclasses
import fnmatch
import importlib.util
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
# check-doc-examples.py, whose parser finds the documented code, comes from
# this script's own directory, whatever --root names, so that a tree to
# rewrite need not hold it.
SCRIPTS = Path(__file__).resolve().parent
TIMEOUT = 300


@dataclasses.dataclass(frozen=True)
class Category:
    codes: tuple[str, ...]
    # Paths (fnmatch patterns, repository-relative) that keep the old form.
    skip: tuple[str, ...] = ()
    # Running text that mentions the retired form, listed for the docs.
    prose: str | None = None
    # The retired spelling. A literal in a test is edited only when every
    # edit in it touches text that matches it, so a category without one
    # edits no literal; literals and lines that hold it are listed.
    spelling: str | None = None
    # A demonstration exercises the script with a real fix but edits text
    # that is not a retired form (such as test templates): it runs only
    # with --dry-run.
    demonstration: bool = False
    # The compiler's printed form changes with the category: (pattern of the
    # old printed form, its replacement), applied line by line to a UI
    # expectation. None when the messages do not change.
    printed: tuple[str, str] | None = None
    # A retired form that the compiler finds only once the rest of the file
    # checks: (its pattern, what it is). A file that still holds it after
    # the fix, or whose dry run stops at an error of another code while it
    # holds it, needs a second run after its other errors are fixed, or a
    # hand.
    late: tuple[str, str] | None = None
    # Where lowering stops at an error of another code in a file that holds
    # the retired form, the sites after it are not seen, and the rewritten
    # form may be the cause: such a stop needs a hand, with the reason of
    # the first (code, word, reason) whose code is the error's and whose word
    # is in its message (an empty word matches any), or "the sites after it
    # are not seen". An empty tuple lists a stop only as stopped.
    stops: tuple[tuple[str, str, str], ...] = ()
    # Text by which a file reaches what the category retires without
    # spelling the retired form (an import of its module, a qualified path):
    # a stop in such a file needs a hand too.
    reaches: str | None = None


HISTORY = ("CHANGELOG.md", "docs/design/*030.md", "docs/design/*031.md")

CATEGORIES = {
    # The parser's missing ';' fix: no retired form, but a real fix that
    # exercises every step of the script. Its own tests keep the old text.
    # A demonstration: it would also add ';' to test templates.
    "missing-semicolon": Category(
        codes=("E0201",),
        skip=HISTORY + ("tests/ui/parser/*", "docs/diagnostics/E0201.md", "tests/frontend.cmake"),
        demonstration=True,
    ),
    # The retired '#' tag sigil (E0272): '#' before a tag or a group becomes
    # '.'. The sigil's own tests keep '#': the fixtures of tests/tags, and
    # the UI tests that expect E0272 (skipped as the category's own).
    "tags": Category(
        codes=("E0272",),
        skip=HISTORY + ("tests/tags/hash-tags.nra", "tests/tags/mixed-tags.nra", "tests/tags/dot_tags.py",
                        "tests/ui/tags/hash-after-missing-semicolon.nra",
                        "docs/diagnostics/E0272.md", "docs/lang/Neura0.3.1.md"),
        prose=r"(?<![\w&])#\[?[A-Z][A-Za-z0-9]*",
        # A tag name is capitalised, so neither a C preprocessor line nor a
        # CMake bracket comment (#[[, #[=[) nor an HTML entity matches.
        spelling=r"(?:(?<=\\n)|(?<![\w&]))#(?=\[(?![\[=])|[A-Z])",
        # Diagnostics print a tag as '.Name' (and a group as '.[A, B]').
        printed=(r"(?<![\w&])#(?=\[?[A-Z])", "."),
    ),
    # Reserved words used as names (E0284): a declaration that is not a
    # member is renamed to the word with '_' appended, with its uses. That
    # is the rule for tests only; the library, examples, templates and
    # documentation take the names of the migration's rename table by hand,
    # so they are skipped here, as are the tests whose subject is the word.
    "reserved-words": Category(
        codes=("E0284",),
        skip=HISTORY + ("stdlib/*", "examples/*", "templates/*", "docs/*", "wiki/*", "prompts/*", "*.md",
                        "tests/ui/names/reserved-*"),
    ),
    # The retired dot modifiers (E0273): 'let.override', 'const.override',
    # 'let.extension', 'let.proof', the clause forms 'get.virtual' and
    # 'set.override', 'law.invariant' and 'rewrite.rev' become the word before
    # what it modifies. Their own tests keep the dot.
    "dot-modifiers": Category(
        codes=("E0273",),
        skip=HISTORY + ("tests/ui/parser/retired-*", "docs/diagnostics/E0273.md"),
        prose=r"\b(?:let|const)\.(?:override|extension|proof)\b|\b(?:get|set)\.(?:virtual|override)\b"
              r"|\blaw\.invariant\b|\brewrite\.rev\b",
        # The word is written where the match starts, so an insertion
        # before 'let' or 'get' lies at the edge of its match.
        spelling=r"\b(?:let|const)\.(?:override|extension|proof)\b|\b(?:get|set)(?:\.(?:virtual|override))+\b"
                 r"|\blaw\.invariant\b|\brewrite\.rev\b",
    ),
    # The tags '.Sealed' and '.Synchronized' on a declaration (E0294) become
    # the words 'sealed' and 'synchronized'. The spelling runs from the tag
    # to the declaration's introducer, where the word is written.
    "modifier-tags": Category(
        codes=("E0294",),
        skip=HISTORY + ("tests/ui/tags/retired-modifier-tags.nra", "docs/diagnostics/E0294.md"),
        prose=r"\.(?:\[[^\]\n]*)?\b(?:Sealed|Synchronized)\b",
        spelling=r"\.(?:\[[^\]\n]*)?\b(?:Sealed|Synchronized)\b[\s\S]*?\b(?:let|const|last)\b",
    ),
    # 'override' on a member that only implements an interface's
    # requirement (E0591) is removed. A typed fix: lowering finds the sites.
    "interface-override": Category(
        codes=("E0591",),
        skip=HISTORY + ("tests/ui/classes/override-interface-only*", "docs/diagnostics/E0591.md"),
        spelling=r"\boverride\s+",
    ),
    # The retired 'import:' expression (E0275): a declaration whose whole
    # value is 'import:', at file or module level, becomes one or two
    # import statements (Modules.md, Imports). Its own tests keep the old
    # form: the image identity rows of tests/imports, and the UI tests and
    # pages of E0275.
    "imports": Category(
        codes=("E0275",),
        skip=HISTORY + ("tests/imports/*", "tests/ui/parser/retired-import*", "docs/diagnostics/E0275.md",
                        "docs/lang/Neura0.3.1.md"),
        prose=r"\bimport:|\blet\.(?:promote|extensions)\b",
        # From the declaration's introducer to its ';', after which a second
        # statement is written.
        spelling=r"\b(?:let|const)(?:\.(?:promote|extensions))?\s+\w+\s*=\s*import:[^;]*;",
    ),
    # The retired prefix word 'not' (E0277) becomes '!'. The meaning tests
    # of negation and narrowing are moved to the new spelling by hand
    # (MIGRATION §1.5), and the page of the release keeps the old form.
    "not": Category(
        codes=("E0277",),
        skip=HISTORY + ("tests/ui/expressions/narrowing-*", "tests/ui/expressions/accepted-negation*",
                        "docs/diagnostics/E0277.md", "docs/lang/Neura0.3.1.md"),
        prose=r"`[^`\n]*(?<![\w.])not\b[^`\n]*`",
        # The word where an operand follows an operator, a '(' or 'return',
        # so that English text in a test's strings and comments does not
        # match.
        spelling=r"(?:[(=!?|&>]|\breturn)[ \t]*\bnot\b",
    ),
    # The retired 'is not' of a type test (E0291) becomes '!is'. The same
    # tests as for 'not' are moved by hand.
    "is-not": Category(
        codes=("E0291",),
        skip=HISTORY + ("tests/ui/expressions/narrowing-*", "tests/ui/expressions/accepted-negation*",
                        "docs/diagnostics/E0291.md", "docs/lang/Neura0.3.1.md"),
        prose=r"`[^`\n]*\bis not\b[^`\n]*`",
        # 'is not' before a type or a narrowing's name, not Python's
        # 'is not None' or English.
        spelling=r"\bis\s+not\s+(?!None\b)(?:[A-Z]\w*|\w+\s*:|(?:u?int\d*|string|bool|float\d*|byte)\b)",
    ),
    # The retired conditional operator 'c ? a : b' (E0278) becomes the 'if'
    # expression 'if (c) a else b'.
    "ternary": Category(
        codes=("E0278",),
        skip=HISTORY + ("docs/diagnostics/E0278.md", "docs/lang/Neura0.3.1.md"),
        prose=r"`[^`\n]*\? [^`\n]*:[^`\n]*`",
        # From the start of the condition, which the fix's 'if (' precedes,
        # to the ':': a line's text up to a ';', '{' or '}' before the '?'.
        spelling=r"[^;{}\n]*[^?\s.]\s*\?\s*[^\s.?:][^;{}\n]*:",
    ),
    # The retired 'return if (c) -> a; else -> b;' (E0279) becomes 'return if
    # (c) a else b;'. The tests of E0264, the form's own errors, keep it.
    "return-if": Category(
        codes=("E0279",),
        skip=HISTORY + ("tests/ui/expressions/return-if-*", "docs/diagnostics/E0279.md", "docs/diagnostics/E0264.md",
                        "docs/lang/Neura0.3.1.md"),
        prose=r"`[^`\n]*->[^`\n]*else[^`\n]*`|\breturn if\b[^\n]*->",
        # The arrow after a 'return if' condition or an 'else', and the ';'
        # before an 'else'.
        spelling=r"\breturn\s+if\s*\([^\n]*?\)\s*->|\belse\s*->|;\s*(?=else\b)",
    ),
    # The retired bare 'do { ... }' loop (E0281), a 'do' block that no
    # 'while' follows, becomes 'loop { ... }'.
    "loop": Category(
        codes=("E0281",),
        skip=HISTORY + ("tests/ui/expressions/retired-bare-do*", "docs/diagnostics/E0281.md", "docs/lang/Neura0.3.1.md"),
        prose=r"`do \{(?![^`\n]*\bwhile\b)[^`\n]*`|\bbare `?do\b",
        # The word 'do' before a block, which the fix replaces.
        spelling=r"\bdo(?=\s*(?://[^\n]*\n\s*)?\{)",
    ),
    # The retired 'return v unless g;' (E0280) becomes 'return unless (g) v;'.
    # The tests of the old form's own errors keep it.
    "return-unless": Category(
        codes=("E0280",),
        skip=HISTORY + ("tests/ui/expressions/retired-return-unless*", "docs/diagnostics/E0280.md",
                        "docs/lang/Neura0.3.1.md"),
        prose=r"`return\b(?! unless)[^`\n]*\bunless\b[^`\n]*`",
        # From the value after 'return' to the guard's end: the fix rewrites
        # the whole span.
        spelling=r"\breturn\b[^;{}\n]*?\bunless\b[^;{}]*",
    ),
    # The retired 'using (name = value)' (E0282) becomes 'using (const name =
    # value)'.
    "using-const": Category(
        codes=("E0282",),
        skip=HISTORY + ("tests/ui/lifetime/retired-using*", "docs/diagnostics/E0282.md", "docs/lang/Neura0.3.1.md"),
        prose=r"`using \((?!const\b)[^`\n]*`",
        # The name after 'using (', before which the fix writes 'const '.
        spelling=r"(?<=\busing \()\s*(?:\s*//[^\n]*\n)*\s*(?=[A-Za-z_]\w*\s*=)",
    ),
    # The retired 'new with(source) { ... }' (E0283) becomes 'with(source)
    # { ... }'. Its own tests keep 'new with', and so does the test whose
    # subject is that 'new with' always begins a copy.
    "with": Category(
        codes=("E0283",),
        skip=HISTORY + ("tests/ui/copies/retired-new-with*", "tests/ui/copies/class-named-with*",
                        "docs/diagnostics/E0283.md", "docs/lang/Neura0.3.1.md"),
        prose=r"`[^`\n]*\bnew\s+with\b[^`\n]*`",
        # The word 'new' before 'with', and the blanks after it.
        spelling=r"\bnew[ \t]*(?=(?://[^\n]*)?\s*\bwith\s*\()|[ \t]+new(?=\s*\n\s*with\s*\()",
    ),
    # The retired square brackets of a tuple type, a destructuring and a
    # tuple pattern (E0276) become parentheses: `[A, B]` is `(A, B)` and
    # `[A]` is `(A,)`. Its own tests keep them.
    "tuples": Category(
        codes=("E0276",),
        skip=HISTORY + ("tests/ui/*/retired-tuple*", "docs/diagnostics/E0276.md", "docs/lang/Neura0.3.1.md"),
        prose=r"`[^`\n]*(?:\b(?:let|const) \[|\[[A-Za-z_][\w.<>]*(?:\[\])?, [A-Za-z_][^`\n]*\])[^`\n]*`",
        # The brackets, which the fix replaces; a literal is edited only
        # where it is Neura with no other diagnostic, so indexing and the
        # brackets of other languages are never reached.
        spelling=r"[\[\]]",
    ),
    # The retired tuple literal in square brackets (E0288), a literal that
    # lowering makes a tuple, becomes `(a, b)`, or `(a,)` for one element: a
    # typed fix. Its own tests keep it.
    "tuple-literals": Category(
        codes=("E0288",),
        skip=HISTORY + ("tests/ui/*/retired-tuple*", "docs/diagnostics/E0288.md", "docs/lang/Neura0.3.1.md"),
        prose=r"`[^`\n]*(?:return|=)\s*\[[^`\n]*,[^`\n]*\][^`\n]*`",
        spelling=r"[\[\]]",
    ),
    # The retired comparison chain `x == a or b` (E0292) becomes `x == a ||
    # x == b`, or reads its subject once into a temporary declared before
    # the statement: a typed fix. Its own tests keep it.
    "chains": Category(
        codes=("E0292",),
        skip=HISTORY + ("tests/ui/expressions/retired-chain*",
                        "docs/diagnostics/E0292.md", "docs/diagnostics/E0210.md", "docs/lang/Neura0.3.1.md"),
        prose=r"`[^`\n]*(?:==|!=|<=|>=|<|>)[^`\n]*\b(?:or|and)\b[^`\n]*`",
        # A comparison and a connector after it, with what stands around
        # them up to the end of the statement or line: the fix replaces the
        # connectors and may add parentheses at the chain's ends; a literal
        # whose fix declares a temporary is listed for a hand.
        spelling=r"[^;{}\n]*(?:==|!=|<=|>=|<|>)[^;{}\n]*?\b(?:or|and)\b[^;{}\n]*",
    ),
    # A place bound as a reference without '&' (E0286): an argument for a
    # '&T' parameter, a '&T' initializer or field, a value returned from a
    # '&T' function, or the constructor's assignment that binds a '&T' field
    # gets '&' before it: a typed fix. Its own tests keep the
    # old text. The fix only inserts '&', where no pattern of the text can
    # tell a reference from a value, so the category has no spelling: it
    # edits no literal and lists each one that holds a site.
    "references": Category(
        codes=("E0286",),
        skip=HISTORY + ("tests/ui/*/reference-mark-missing*", "tests/ui/*/reference-field-bind-missing*",
                        "docs/diagnostics/E0286.md",
                        "docs/lang/Neura0.3.1.md"),
        prose=r"`[^`\n]*:\s*&\w+\s*=\s*[A-Za-z_][^`\n]*`",
    ),
    # The string chain `a .. b` (E0287) becomes `a + b`, and the statement
    # `place ..= text;` becomes `place += text;`: a typed fix, since only
    # lowering tells a string chain from a range. An operand written with
    # `??` is put in parentheses. Its own tests, the chain and
    # concatenation UI tests, keep the old text and become E0287 tests.
    "concatenation": Category(
        codes=("E0287",),
        skip=HISTORY + ("tests/ui/expressions/chain-*", "tests/ui/expressions/concatenation-*",
                        "tests/ui/expressions/accepted-string-chains*", "tests/ui/*/retired-string-chain*",
                        "docs/diagnostics/E0287.md", "docs/lang/Neura0.3.1.md"),
        prose=r'`[^`\n]*(?:"\s*\.\.=?\s|\s\.\.=?\s*\$?")[^`\n]*`',
        # The operator, which the fix replaces; a literal whose fix adds
        # parentheses around a `??` operand is listed for a hand.
        spelling=r"(?<![./])\.\.=?(?![./])",
    ),
    # The retired class Std.Core.Character.Character (E0587): a character is
    # a `char`. The class's name becomes `char`, `new Character(v)` becomes
    # `v as char`, and the field read `c.code_point` becomes `(c as uint32)`:
    # a typed fix, as lowering finds the sites through aliases. Its own tests
    # and page keep the class.
    "character-class": Category(
        codes=("E0587",),
        skip=HISTORY + ("tests/ui/types/retired-character-*", "docs/diagnostics/E0587.md",
                        "docs/lang/Neura0.3.1.md", "tests/diagnostics/fix_scale.py"),
        prose=r"`[^`\n]*(?:\bCharacter\.Character\b|\bnew Character\b|\.code_point\b)[^`\n]*`",
        # The class name after a module alias (`Std.Core.Character`, the
        # module, is not it), a `new` of a name that holds Character, and the
        # field read, each as the fix replaces it.
        spelling=r"\b[a-z_]\w*\.Character\b|\bnew\s+(?:\w+\.)?\w*Character\(|\.code_point\b",
        # A file that reaches the module: `import ... Std.Core.Character`,
        # `import * from` it, a listed import, or a qualified path; `of`,
        # `try_of` and `from_text` are reached only so.
        reaches=r"\bStd\.Core\.Character\b",
        # A `char` is a value where the class was a reference.
        stops=(("E0425", "nil", "a char is a value, never nil; write char? or a sentinel character"),
               ("E0418", "char", "a char is a value, not a class reference"),
               ("E0493", "any", "a char in an any has no identity; compare the values"),
               ("E0403", "char", "a char is a value, not a class reference")),
    ),
    # The retired tag '.Final' (E0234) on a class or a method becomes the
    # introducer 'const': the fix removes the tag, or its item of a group,
    # and writes 'const' for 'let'. Its own tests keep the tag.
    "final": Category(
        codes=("E0234",),
        skip=HISTORY + ("tests/ui/tags/retired-final*", "docs/diagnostics/E0234.md", "docs/lang/Neura0.3.1.md"),
        prose=r"[.#]Final\b|`Final`",
        # From the tag to the declaration's introducer, which the fix
        # replaces.
        spelling=r"\.(?:\[[^\]\n]*)?\bFinal\b[\s\S]*?\b(?:let|const)\b",
    ),
    # The retired constructor shorthand 'init = func(...) => set;' (E0296)
    # becomes a class header, or the explicit 'init' with one assignment per
    # parameter where a header would not keep the class exactly. Its own
    # tests keep the shorthand.
    "headers": Category(
        codes=("E0296",),
        skip=HISTORY + ("tests/ui/classes/retired-set*", "docs/diagnostics/E0296.md", "docs/lang/Neura0.3.1.md"),
        prose=r"=>\s*set\b",
        # The class from its word to the shorthand's 'set': the fix writes
        # the header after 'class' and removes members up to the
        # constructor, or rewrites '=> set'.
        spelling=r"\bclass\b[\s\S]*?=>\s*set\b[\s\S]*?;|=>\s*set\b",
    ),
    # The retired 'match.is (x)' (E0299) becomes 'match (x)': the fix
    # removes '.is'. Every arm keeps its meaning. Its own tests keep it.
    "match-is": Category(
        codes=("E0299",),
        skip=HISTORY + ("tests/ui/matching/retired-match-is*", "docs/diagnostics/E0299.md",
                        "docs/diagnostics/E0230.md", "docs/lang/Neura0.3.1.md"),
        prose=r"\bmatch\s*\.\s*is\b",
        # 'match', the '.' and 'is' that the fix removes.
        spelling=r"\bmatch\s*\.\s*is\b",
    ),
    # A '_' arm after an arm that covers every value, such as a type
    # pattern of the subject's own type (E0491), is removed when it is a
    # plain fallback: its result is a literal, 'nil' or a name, or its block
    # is empty or holds one 'return', 'break' or 'continue' of such a value,
    # and it holds no comment. Every other unreachable arm is listed for a
    # hand. Run it after match-is, whose rewrite makes these arms
    # unreachable.
    "match-fallback": Category(
        codes=("E0491",),
        skip=HISTORY + ("tests/ui/matching/unreachable-fallback*", "docs/diagnostics/E0491.md",
                        "docs/lang/Neura0.3.1.md"),
        prose=None,
        spelling=r"\b_\s*=>[^,]*,?",
    ),
    # 'let' on a declaration that is closed (E0582) becomes 'const', and
    # 'const' on an interface (E0583) becomes 'let'. A 'let' function of a
    # 'let' class or module stays open: no diagnostic reaches it.
    "closed": Category(
        codes=("E0582", "E0583"),
        skip=HISTORY + ("tests/ui/classes/closed-declared-let*", "tests/ui/classes/interface-declared-const*",
                        "docs/diagnostics/E0582.md", "docs/diagnostics/E0583.md", "docs/lang/Neura0.3.1.md"),
        # The introducer the fix replaces.
        spelling=r"\b(?:let|const)\b",
    ),
    # The retired listed destructuring `let (a, b) = x, y;` (E0224), one
    # value per name, becomes the multiple declaration `let a, b = x, y;`:
    # the parentheses go, and a tuple annotation's elements are written
    # after the names, one type for a run of names with the same element.
    # Its own tests keep the old form.
    "listed-destructuring": Category(
        codes=("E0224",),
        skip=HISTORY + ("tests/ui/bindings/retired-listed-destructuring*", "docs/diagnostics/E0224.md",
                        "docs/lang/Neura0.3.1.md"),
        prose=r"`[^`\n]*\b(?:let|const) \([^`\n)]*\)[^`\n=]*=[^`\n;]*,[^`\n]*`",
        # From the '(' before the names to the end of the annotation, or to
        # the ')' when there is none: the fix removes the parentheses and
        # writes the types after the names.
        spelling=r"(?:(?<=\blet )|(?<=\bconst ))\([^()=;]*\)(?:\s*:\s*\([^=;]*\))?",
    ),
    # The retired list suffix `T[list]` (E0297) becomes `List<T>`: the fix
    # writes `List<` before the element type once for each `[list]` and
    # replaces each `[list]` with `>`. Its own tests and pages keep the
    # suffix. The compiler already prints `List<T>`, so no message changes.
    # The release notes are not skipped: their checked examples must follow
    # the rule, and the running text that names the retired suffix is only
    # listed, as all running text is.
    "list-type": Category(
        codes=("E0297",),
        skip=HISTORY + ("tests/ui/lists/retired-list-suffix*", "docs/diagnostics/E0297.md"),
        prose=r"\[\s*list\s*\]",
        # From the element type, where `List<` is written, to the last
        # `[list]`: a name with its type arguments, or a parenthesized type.
        spelling=r"(?:[A-Za-z_][\w.]*(?:<[^;{}\n]*?>)?|\([^;{}\n]*?\))(?:\s*\[\s*(?:list)?\s*\])*\s*\[\s*list\s*\]",
        # `typeof(int[list])` is an index expression to the parser, so
        # lowering reports it, after the file's other errors (E0297.md).
        late=(r"\btypeof\s*\([^;\n]*\[\s*list\s*\]", "a '[list]' inside typeof(...)"),
    ),
    # The retired conversion declaration `let.as T = func ...` (E0223), with
    # its `or as U = func ...` alternatives, becomes a Convertible<T>
    # conformance in the class header and a `convert` overload group, and
    # `Convertible` is imported: a parser fix. An argument that was
    # converted implicitly (E0584) gets `as T`: a typed fix. Their own tests
    # keep the old text. The import the first fix adds is not on the retired
    # spelling, so a literal that holds one is listed, not edited.
    "conversions": Category(
        codes=("E0223", "E0584"),
        skip=HISTORY + ("tests/ui/*/retired-conversion*", "tests/ui/*/implicit-conversion*",
                        "docs/diagnostics/E0223.md", "docs/diagnostics/E0584.md", "docs/diagnostics/E0512.md",
                        "docs/lang/Neura0.3.1.md"),
        prose=r"`[^`\n]*\blet\.as\b[^`\n]*`",
        spelling=r"\blet\.as\b|\bor\s+as\b[^=;]*=",
    ),
    # The retired anonymous class (E0298) with a body of exported 'let'
    # fields becomes an anonymous record: its type 'record (x: T)' and, where
    # 'new' constructed it with every field's initializer, the value
    # 'record { x: v }'. Any other body has no fix, nor has one in a file that
    # compares values with '==', '!=', '===' or '!==' (identity becomes
    # structural there), which is listed for a hand. Its own tests keep the
    # class.
    "anonymous-records": Category(
        codes=("E0298",),
        skip=HISTORY + ("tests/ui/classes/retired-anonymous*", "docs/diagnostics/E0298.md",
                        "docs/diagnostics/E053[0-4].md", "docs/lang/Neura0.3.1.md"),
        prose=r"\banonymous class",
        # From the body's 'class' to the 'new' that constructs it.
        spelling=r"\bclass\s*\([\s\S]*?\)(?:\s*=\s*new\b|\s*\(\s*\))?",
    ),
    # '===' or '!==' on a value (E0597): a value has no identity. The typed
    # fix writes '==' ('!='), or 'a.equals(b)' ('!a.equals(b)') where only
    # it compares what '===' did (a float at any depth, a type parameter, a
    # list). An optional value with a float or a type parameter in it has no
    # fix: its '.equals()' cannot be written (E0592). Its own tests keep the
    # old text. The class '===' that was 'equals' is not this category: the
    # one-shot swap (scripts/equality-swap.py) rewrote it with the typing
    # before the change.
    "identity": Category(
        codes=("E0597",),
        skip=HISTORY + ("tests/ui/types/value-identity*", "docs/diagnostics/E0597.md",
              "tests/tools/equality-swap-command.py"),
        prose=r"`[^`\n]*(?:===|!==)[^`\n]*`",
        # The comparison from the start of its left operand: what stands
        # before the operator up to an opening bracket, a ';' or '&&'/'||'.
        spelling=r"[^;{}()\n&|]*(?:===|!==)[^;{}\n&|]*",
    ),
}

def combined(names: list[str]) -> Category:
    """The categories `names` as one: categories whose sites share a test or
    a library program are rewritten in one run, so that every expectation
    shift is explained by an edit of one of them. One name is its category
    unchanged."""
    if len(names) == 1:
        return CATEGORIES[names[0]]
    parts = [CATEGORIES[name] for name in names]
    printed = [part.printed for part in parts if part.printed]
    if len(printed) > 1:
        raise SystemExit("at most one of the categories run together may change the printed form")

    def either(patterns):
        patterns = [pattern for pattern in patterns if pattern]
        return "|".join(f"(?:{pattern})" for pattern in patterns) if patterns else None

    return Category(codes=tuple(code for part in parts for code in part.codes),
                    skip=tuple(dict.fromkeys(pattern for part in parts for pattern in part.skip)),
                    prose=either(part.prose for part in parts),
                    spelling=either(part.spelling for part in parts),
                    demonstration=any(part.demonstration for part in parts),
                    printed=printed[0] if printed else None)


# Strings in tests that may hold Neura source, as (pattern, group, raw).
# A raw string is written back as it is; one with escapes is only listed.
EMBEDDED = {
    # A bracket argument (or a bracket comment, after "#") opens after a
    # space, a "(" or a line start, never inside a quoted regular
    # expression such as "\\[[EW]".
    ".cmake": [re.compile(r"(?<![^\s(#])\[(=*)\[\n?(.*?)\]\1\]", re.DOTALL)],
    # One pattern for both quotes, so that the text is read left to right
    # as Python reads it; the content is group 2 or group 3.
    ".py": [re.compile(r'''(?<![\w])(r?)(?:"""(.*?)"""|\'\'\'(.*?)\'\'\')''', re.DOTALL)],
    ".cpp": [re.compile(r'R"([^(\s]*)\((.*?)\)\1"', re.DOTALL)],
    ".hpp": [re.compile(r'R"([^(\s]*)\((.*?)\)\1"', re.DOTALL)],
}
NEURA_HINT = re.compile(r"\b(let|func|import|class|module|enum)\b")


@dataclasses.dataclass
class Report:
    edits: dict[str, int] = dataclasses.field(default_factory=dict)
    # The places already counted: (file, offset as read, code, text).
    places: set[tuple[str, int, str, str]] = dataclasses.field(default_factory=set)
    changed: set[str] = dataclasses.field(default_factory=set)
    hands: list[str] = dataclasses.field(default_factory=list)
    refused: set[str] = dataclasses.field(default_factory=set)
    prose: list[str] = dataclasses.field(default_factory=list)
    # Each edit of a literal outside .nra, .fixed and Markdown files.
    literal_edits: list[str] = dataclasses.field(default_factory=list)
    # Literals and lines that hold the retired spelling and are left alone.
    left_alone: list[str] = dataclasses.field(default_factory=list)
    # Each site of a file in the tree, for --sites: its first-round edits
    # ("edit", file, offset, length, text) and its sites without a fix
    # ("nofix", place, reason), files relative to the root.
    sites: set[tuple] = dataclasses.field(default_factory=set)
    # Examples of another diagnostic that were edited: each must still
    # report exactly its documented code (check-doc-examples.py).
    diagnostic_examples: list[str] = dataclasses.field(default_factory=list)
    # Errors of other codes: a stage stops at one, so sites after it are
    # not seen (many tests fail on purpose).
    stopped: list[str] = dataclasses.field(default_factory=list)
    # The category whose stops need a hand (Category.stops), if any.
    category: Category | None = None

    def stop_reason(self, rest: str, base: Path | None, edited: set[str]) -> str | None:
        """Why the stop `rest` (code, place, message) needs a hand, or None."""
        if self.category is None or not self.category.stops or base is None:
            return None
        code, place, message = (rest.split(" ", 2) + ["", ""])[:3]
        name = place.rsplit(":", 2)[0]
        source = base / name
        if name not in edited:
            try:
                text = source.read_text(encoding="utf-8", errors="replace")
            except OSError:
                return None
            if not any(pattern and re.search(pattern, text)
                       for pattern in (self.category.spelling, self.category.reaches)):
                return None
        return next((reason for known, word, reason in self.category.stops if known == code and word in message),
                    "lowering stops here, so the sites after it are not seen")

    def read(self, where: str, output: str, base: Path | None = None) -> None:
        """Takes in one `check --fix --dry-run` report.

        `base` is the directory the report's paths are relative to, for a
        file in the tree; without it (a block checked as a scratch file)
        the places are those of `where`. An edit is counted once per file,
        offset in the text as it was read, code and replacement, whichever
        program's report reaches the file and in whichever round.
        """
        edits = []
        edited = {line.split(" ")[2].rsplit(":", 2)[0] for line in output.splitlines() if line.startswith("edit ")}
        for line in output.splitlines():
            kind, _, rest = line.partition(" ")
            if kind == "edit":
                code, place, span, rest_text = rest.split(" ", 3)
                text, _, round_ = rest_text.partition(" round=")
                name = place.rsplit(":", 2)[0]
                file = str((base / name).resolve()) if base else f"{where}|{name}"
                offset, length = (int(n) for n in span.split("+"))
                edits.append((file, int(round_ or 1), offset, length, json.loads(text), code))
                if base and int(round_ or 1) == 1:
                    self.sites.add(("edit", tree_path(base / name), offset, length, text))
            elif kind in ("nofix", "conflict"):
                self.hands.append(f"{where}: {rest}")
                code, place, reason = (rest.split(" ", 2) + ["", ""])[:3]
                if base and kind == "nofix":
                    file, line_, column = place.rsplit(":", 2)
                    self.sites.add(("nofix", f"{tree_path(base / file)}:{line_}:{column}", f"{code} {reason}"))
            elif kind == "error":
                reason = self.stop_reason(rest, base, edited)
                if reason is None:
                    self.stopped.append(f"{where}: {rest}")
                else:
                    self.hands.append(f"{where}: {rest}: {reason}")
            elif kind == "refused":
                self.refused.add(f"{where}: {rest}")
        for file, round_, offset, length, text, code in edits:
            key = (file, original_offset(edits, file, round_, offset), code, text)
            if key in self.places:
                continue
            self.places.add(key)
            self.edits[code] = self.edits.get(code, 0) + 1


def tree_path(path: Path) -> str:
    """`path` relative to the root, or as it is when it is outside it."""
    resolved = path.resolve()
    return str(resolved.relative_to(ROOT)) if resolved.is_relative_to(ROOT) else str(resolved)


def original_offset(edits: list, file: str, round_: int, offset: int) -> int:
    """`offset`, in the text of `file` after round_ - 1 rounds, mapped back to the text as read."""
    for earlier in range(round_ - 1, 0, -1):
        shift = 0
        mapped = offset
        for _, _, at, length, text, _ in sorted(edit for edit in edits if edit[0] == file and edit[1] == earlier):
            start = at + shift
            if offset >= start + len(text.encode("utf-8")):
                mapped -= len(text.encode("utf-8")) - length
            shift += len(text.encode("utf-8")) - length
        offset = mapped
    return offset


def load_script(path: Path):
    """Imports a script whose file name has a hyphen, once."""
    name = path.stem.replace("-", "_")
    if name not in sys.modules:
        spec = importlib.util.spec_from_file_location(name, path)
        module = importlib.util.module_from_spec(spec)
        # Data classes look their module up while it loads.
        sys.modules[name] = module
        spec.loader.exec_module(module)
    return sys.modules[name]


def neura_command(neura: Path, arguments: list[str], cwd: Path, stdin: str | None = None):
    environment = dict(os.environ, NEURA_GPU="off")
    # A diagnostic quotes the source, which may hold bytes that are not
    # UTF-8 (a test of an invalid literal); they are read as U+FFFD.
    return subprocess.run([str(neura), *arguments], cwd=cwd, input=stdin, capture_output=True, text=True,
                          errors="replace", timeout=TIMEOUT, env=environment)


def skipped(category: Category, path: str) -> bool:
    return any(fnmatch.fnmatch(path, pattern) for pattern in category.skip)


def own_test(category: Category, path: str) -> bool:
    """Whether a UI test expects one of the category's codes: it shows the
    retired form on purpose, and its expectation would lose it."""
    if not path.startswith("tests/ui/"):
        return False
    expected = (ROOT / path).with_suffix(".stderr")
    if not expected.is_file():
        return False
    text = expected.read_text(encoding="utf-8", errors="replace")
    return any(f"[{code}]" in text for code in category.codes)


def tracked(prefixes: list[str]) -> list[str]:
    output = subprocess.check_output(["git", "ls-files", "-z"], cwd=ROOT)
    names = sorted(entry.decode("utf-8") for entry in output.split(b"\0") if entry)
    return [name for name in names if not prefixes or name.startswith(tuple(prefixes))]


def support_directory(path: str) -> Path | None:
    """The directory of modules a test imports from outside the library:
    `tests/stdlib/<area>/support`, which tests/stdlib/area.cmake passes with
    -I to every file of the area, or None."""
    parts = Path(path).parts
    if len(parts) < 4 or parts[:2] != ("tests", "stdlib"):
        return None
    directory = ROOT / parts[0] / parts[1] / parts[2] / "support"
    return directory if directory.is_dir() else None


def fix_file(neura: Path, path: str, codes: str, dry_run: bool, library: bool) -> tuple[str, str, bool, Path]:
    """Fixes one file in place; returns (path, the dry-run report, whether it changed, the report's base)."""
    source = ROOT / path
    before = source.read_bytes()
    flags = ["check", "--fix", f"--fix-only={codes}"] + (["--fix-library"] if library else [])
    # A test is checked with the modules its area's test runs pass it, or
    # it stops at its first import of one.
    support = None if library else support_directory(path)
    if support is not None:
        flags += ["-I", str(support)]
    # A library file is checked from the tree's root, where --fix-library
    # applies; a program from its own directory, as a user checks it.
    cwd = ROOT if library else source.parent
    argument = str(source) if library else source.name
    report = neura_command(neura, [*flags, "--dry-run", argument], cwd).stdout
    if dry_run:
        # The file would change when an edit is in it; an edit in a file it
        # imports belongs to that file.
        here = any((cwd / line.split(" ")[2].rsplit(":", 2)[0]).resolve() == source.resolve()
                   for line in records(report, "edit"))
        return path, report, here, cwd
    if has_edits(report):
        neura_command(neura, [*flags, argument], cwd)
    return path, report, source.read_bytes() != before, cwd


def fix_text(neura: Path, text: str, name: str, codes: str, whole: bool) -> tuple[str | None, str]:
    """Fixes one block of source; returns (the new text or None, the report).

    `whole`: the block is a program; it is fixed as one when it checks on its
    own, with typed fixes, and otherwise with --syntax-only.
    """
    if whole:
        with tempfile.TemporaryDirectory(prefix="neura-migrate-") as directory:
            path = Path(directory) / name
            path.write_text(text, encoding="utf-8")
            report = neura_command(neura, ["check", "--fix", f"--fix-only={codes}", "--dry-run", name],
                                   Path(directory)).stdout
            if not any(line.startswith("error ") for line in report.splitlines()):
                neura_command(neura, ["check", "--fix", f"--fix-only={codes}", name], Path(directory))
                return path.read_text(encoding="utf-8"), report
    report = neura_command(neura, ["check", "--fix", "--syntax-only", f"--fix-only={codes}", "--dry-run",
                                   "--stdin-filepath", name], ROOT, text).stdout
    fixed = neura_command(neura, ["check", "--fix", "--syntax-only", f"--fix-only={codes}",
                                  "--stdin-filepath", name], ROOT, text).stdout
    return fixed, report


def has_edits(report: str) -> bool:
    return any(line.startswith("edit ") for line in report.splitlines())


def records(report: str, *kinds: str) -> list[str]:
    return [line for line in report.splitlines() if line.partition(" ")[0] in kinds]


def syntax_report(neura: Path, text: str, codes: str | None) -> str:
    """The --syntax-only dry-run report of a literal; every code when `codes` is None."""
    only = [f"--fix-only={codes}"] if codes else []
    return neura_command(neura, ["check", "--fix", "--syntax-only", *only, "--dry-run", "--stdin-filepath",
                                 "literal.nra"], ROOT, text).stdout


def literal_verdict(before: str, found: str, after: str | None) -> str | None:
    """Why a literal may not be edited, from the reports of the rule, or None.

    `before` is the literal's --syntax-only report with --fix-only=<codes>,
    in which a diagnostic of another code is an `error` record; `found` the
    report of the fix (as a program when it checks as one, so it can hold
    typed sites); `after` the --syntax-only report of the fixed text with
    every code, which must hold no record at all.
    """
    # In --syntax-only mode every other diagnostic is a lexer or parser one,
    # so "refused for another diagnostic" and "does not parse" are this one
    # verdict; there is no second check to look for.
    if records(before, "error"):
        return "it does not lex and parse as Neura apart from the category's sites"
    if not records(before, "edit", "nofix", "conflict") and not records(found, "edit", "nofix", "conflict"):
        return "it holds no site of the category"
    if after is not None and records(after, "edit", "nofix", "conflict", "error"):
        return "its fixed text does not lex and parse cleanly"
    return None


def edits_off_spelling(content: str, found: str, spelling: re.Pattern | None) -> str | None:
    """Why the edits of a literal's fix are not all on its retired spelling, or None.

    Each edit's span (a byte range of the literal's text; an insertion is
    a point) must touch a match of `spelling`: overlap it, or for an
    insertion, lie within it or at its edge.
    """
    if spelling is None:
        return "the category has no retired spelling, so it edits no literal"
    data = content.encode("utf-8")
    matches = [(m.start(), m.end()) for m in re.finditer(spelling.pattern.encode("utf-8"), data)]
    for line in records(found, "edit"):
        fields = line.split(" ")
        if " round=" in line:
            return "an edit of a later round cannot be checked against the spelling"
        offset, length = (int(n) for n in fields[3].split("+"))
        touches = any(start <= offset <= end if length == 0 else offset < end and start < offset + length
                      for start, end in matches)
        if not touches:
            return f"an edit at byte {offset} does not touch the retired spelling"
    return None


def literal_changes(path: str, first_line: int, old: str, new: str) -> list[str]:
    """The changed lines of a literal, each with its file, line, and both texts."""
    import difflib
    changes = []
    old_lines = old.split("\n")
    new_lines = new.split("\n")
    matcher = difflib.SequenceMatcher(a=old_lines, b=new_lines, autojunk=False)
    for tag, a1, a2, b1, b2 in matcher.get_opcodes():
        if tag == "equal":
            continue
        changes.append(f"{path}:{first_line + a1}: - " + "\n    - ".join(old_lines[a1:a2]) + "\n    + "
                       + "\n    + ".join(new_lines[b1:b2]))
    return changes


def embedded_blocks(path: str, text: str, spelling: re.Pattern | None = None):
    """The candidate literals of a test file as (start, end, content, raw).

    A literal is a candidate when it looks like Neura or holds the retired
    spelling; whether it is Neura is decided by literal_verdict.
    """
    # The patterns of one kind of file are read together, left to right, as
    # the file's own language reads them: a literal that starts inside an
    # earlier one (a ''' inside a \"\"\" string) is part of it, not a
    # literal of its own, so no text is ever taken by two literals.
    matches = sorted((match for pattern in EMBEDDED.get(Path(path).suffix, []) for match in pattern.finditer(text)),
                     key=lambda match: match.start())
    taken = 0
    for match in matches:
        if match.start() < taken:
            continue
        taken = match.end()
        group = 3 if match.re.groups >= 3 and match.group(3) is not None else 2
        content = match.group(group)
        if not NEURA_HINT.search(content) and not (spelling and spelling.search(content)):
            continue
        raw = path.endswith((".cmake", ".cpp", ".hpp")) or match.group(1) == "r" or "\\" not in content
        yield match.start(group), match.end(group), content, raw


def fix_embedded(neura: Path, path: str, category: Category, dry_run: bool, report: Report) -> None:
    codes = ",".join(category.codes)
    spelling = re.compile(category.spelling) if category.spelling else None
    source = ROOT / path
    text = source.read_text(encoding="utf-8")
    pieces = []
    last = 0
    # The lines of the literals edited, which the spelling scan skips.
    edited_lines: set[int] = set()
    for start, end, content, raw in embedded_blocks(path, text, spelling):
        line = text.count("\n", 0, start) + 1
        where = f"{path}:{line} (literal)"
        spelled = bool(spelling and spelling.search(content))
        before = syntax_report(neura, content, codes)
        fixed, found = None, ""
        refusal = literal_verdict(before, "", None) if records(before, "error") else None
        if refusal is None:
            fixed, found = fix_text(neura, content, "literal.nra", codes, whole=True)
            refusal = literal_verdict(before, found, None)
        if refusal is None and not raw:
            refusal = "it is written with escapes"
        if refusal is None:
            refusal = literal_verdict(before, found, syntax_report(neura, fixed or "", None))
        if refusal is None:
            refusal = edits_off_spelling(content, found, spelling)
        if refusal is not None:
            sited = records(before, "edit", "nofix", "conflict") or records(found, "edit", "nofix", "conflict")
            if spelled or sited:
                report.left_alone.append(f"{where}: left alone: {refusal}")
            continue
        report.read(where, found)
        if fixed is not None and fixed != content:
            report.literal_edits.extend(literal_changes(path, line, content, fixed))
            edited_lines.update(range(line, line + content.count("\n") + 1))
            pieces.append(text[last:start] + fixed)
            last = end
    if spelling:
        for number, entry in enumerate(text.split("\n"), start=1):
            if number not in edited_lines and spelling.search(entry):
                report.left_alone.append(f"{path}:{number}: holds the retired spelling: {entry.strip()[:120]}")
    if pieces:
        report.changed.add(path)
        if not dry_run:
            source.write_text("".join(pieces) + text[last:], encoding="utf-8")


def fix_markdown(neura: Path, path: str, category: Category, dry_run: bool, report: Report) -> None:
    codes = ",".join(category.codes)
    prose = category.prose
    spelling = re.compile(category.spelling) if category.spelling else None
    module = load_script(SCRIPTS / "check-doc-examples.py")
    source = ROOT / path
    text = source.read_text(encoding="utf-8")
    lines = text.split("\n")
    blocks = {block.line: block for block in module.parse(path, text)}
    inside = set()
    replacements = []
    for index, language, content in module.fenced_blocks(lines):
        end = index + 1 + content.count("\n")
        inside.update(range(index, end + 1))
        if language != "neura":
            continue
        block = blocks.get(index + 1)
        indent = len(lines[index]) - len(lines[index].lstrip(" "))
        body = "\n".join(line[indent:] if line[:indent].strip() == "" else line
                         for line in content.split("\n"))
        whole = block is not None and block.kind in ("check", "run", "test")
        fixed, found = fix_text(neura, body, "example.nra", codes, whole)
        where = f"{path}:{index + 1}"
        sited = records(found, "edit", "nofix", "conflict")
        # An example of one of the category's own diagnostics shows the
        # retired form on purpose and is left alone. An example of another
        # diagnostic is edited where every edit is on the retired spelling;
        # the diagnostic it shows is its own, so other errors do not refuse
        # it, and check-doc-examples.py must then show it reporting exactly
        # its documented code. Any other block that is not a whole program
        # is edited only as a literal is: no other diagnostic, and every
        # edit on the retired spelling, so that an expression fragment,
        # which is not a statement, gets no ';'.
        refusal = None
        shown = block is not None and block.kind in ("error", "rejected", "warning")
        if shown and any(code in block.argument for code in category.codes):
            refusal = f"it is an `example: {block.kind}` block of the category's own diagnostic"
        elif shown:
            refusal = edits_off_spelling(body, found, spelling)
        elif not whole and records(found, "error"):
            refusal = "it is a fragment with diagnostics outside the category"
        elif not whole:
            refusal = edits_off_spelling(body, found, spelling)
        if refusal is not None:
            if sited:
                report.left_alone.append(f"{where}: left alone: {refusal}")
            continue
        report.read(where, found)
        if has_edits(found) and fixed is not None and fixed != body:
            if shown:
                report.diagnostic_examples.append(f"{where}: `example: {block.kind}: {block.argument}`")
            new = "\n".join((" " * indent + line) if line else line for line in fixed.split("\n"))
            replacements.append((index + 1, end, new.rstrip("\n").split("\n")))
    if prose:
        pattern = re.compile(prose)
        for number, line in enumerate(lines):
            if number not in inside and pattern.search(line):
                report.prose.append(f"{path}:{number + 1}: {line.strip()[:120]}")
    if replacements:
        report.changed.add(path)
        if not dry_run:
            for first, end, new in reversed(replacements):
                lines[first:end] = new
            source.write_text("\n".join(lines), encoding="utf-8")


def tree_blobs(lines: str) -> dict[str, str]:
    """Path to blob hash, from `git ls-tree -r` or `git ls-files -s` output; gitlinks left out."""
    blobs = {}
    for line in lines.splitlines():
        meta, _, path = line.partition("\t")
        fields = meta.split()
        if fields and fields[0] != "160000":
            # ls-tree: mode, type, hash; ls-files -s: mode, hash, stage.
            blobs[path] = fields[2] if fields[1] == "blob" else fields[1]
    return blobs


def differing(produced: dict[str, str], wanted: dict[str, str]) -> list[str]:
    return sorted(path for path in produced.keys() | wanted.keys() if produced.get(path) != wanted.get(path))


def verify(options, scratch: Path) -> int:
    """--verify: run the category on PARENT and compare the result with COMMIT."""
    parent, commit = options.verify
    git = ["git", "-c", "user.name=migrate", "-c", "user.email=migrate@localhost", "-c", "commit.gpgsign=false"]
    tree = scratch / "tree"
    tree.mkdir(parents=True)
    archive = subprocess.run(["git", "archive", "--format=tar", parent], cwd=ROOT, capture_output=True, check=True)
    subprocess.run(["tar", "-x", "-C", str(tree)], input=archive.stdout, check=True)
    subprocess.run([*git, "init", "-q"], cwd=tree, check=True)
    # The staged binary is not part of the tree.
    (tree / ".git" / "info").mkdir(parents=True, exist_ok=True)
    (tree / ".git" / "info" / "exclude").write_text("/build/\n", encoding="utf-8")
    subprocess.run([*git, "add", "-A"], cwd=tree, check=True)
    subprocess.run([*git, "commit", "-q", "-m", "parent"], cwd=tree, check=True)
    images = load_script(Path(__file__).resolve().parent / "check-migration-images.py")
    staged = images.stage(options.neura.resolve(), tree)
    run = subprocess.run([sys.executable, str(Path(__file__).resolve()), *options.category, "--neura", str(staged),
                          "--root", str(tree), "--jobs", str(options.jobs), *(["--paths", *options.paths]
                                                                          if options.paths else [])],
                         capture_output=True, text=True)
    print(run.stdout, end="")
    if run.stderr:
        print(run.stderr, end="", file=sys.stderr)
    if run.returncode not in (0, 1):
        print(f"the run on {parent} failed with status {run.returncode}")
        return 1
    subprocess.run([*git, "add", "-A"], cwd=tree, check=True)
    produced = tree_blobs(subprocess.check_output(["git", "ls-files", "-s"], cwd=tree, text=True))
    wanted = tree_blobs(subprocess.check_output(["git", "ls-tree", "-r", commit], cwd=ROOT, text=True))
    files = differing(produced, wanted)
    for path in files:
        print(f"differs: {path}")
    hand = sorted(set(options.hand))
    if files == hand:
        print(f"verified: {commit} is the output of {' and '.join(options.category)} on {parent}"
              + (f", apart from {len(hand)} files changed by hand" if hand else ""))
        return 0
    for path in sorted(set(files) - set(hand)):
        print(f"not explained: {path} differs and is not given with --hand")
    for path in sorted(set(hand) - set(files)):
        print(f"not explained: {path} is given with --hand but does not differ")
    return 1


def printed_only(before: str, after: str, pattern: re.Pattern, replacement: str) -> bool:
    """Whether `after` is `before` with the old printed form replaced on
    each line it changes, and nothing else."""
    old, new = before.split("\n"), after.split("\n")
    return len(old) == len(new) and all(
        line == fresh or pattern.sub(replacement, line) == fresh for line, fresh in zip(old, new))


def rebless_printed(neura: Path, category: Category, done: set[str], report: Report) -> None:
    """Re-bless the UI areas not yet re-blessed whose expectations hold the
    category's old printed form, and keep a re-blessed expectation only
    where it changed by that form alone."""
    pattern, replacement = re.compile(category.printed[0]), category.printed[1]
    expectations = [path for path in tracked(["tests/ui/"])
                    if path.endswith(".stderr") and not skipped(category, path)]
    holding = sorted({str(Path(path).parent) for path in expectations
                      if pattern.search((ROOT / path).read_text(encoding="utf-8"))} - done)
    for area in holding:
        files = [path for path in tracked([area + "/"]) if path.endswith((".stderr", ".fixed"))]
        before = {path: (ROOT / path).read_text(encoding="utf-8") for path in files}
        subprocess.run([sys.executable, str(ROOT / "scripts" / "ui-test.py"), "--neura", str(neura), "--bless",
                        area], cwd=ROOT, check=False, capture_output=True)
        for path in files:
            after = (ROOT / path).read_text(encoding="utf-8")
            if after == before[path]:
                continue
            if path.endswith(".stderr") and printed_only(before[path], after, pattern, replacement):
                report.changed.add(path)
            else:
                report.hands.append(f"{path}: re-blessed with a change other than the printed form")


def main() -> int:
    global ROOT
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("category", nargs="+", choices=sorted(CATEGORIES),
                        help="one category, or several whose sites share tests, rewritten as one")
    parser.add_argument("--neura", required=True, type=Path)
    parser.add_argument("--dry-run", action="store_true")
    parser.add_argument("--jobs", type=int, default=3)
    parser.add_argument("--paths", nargs="*", default=[])
    parser.add_argument("--verify", nargs=2, metavar=("PARENT", "COMMIT"))
    parser.add_argument("--hand", nargs="*", default=[])
    parser.add_argument("--scratch", type=Path, help="where --verify makes its scratch tree")
    # The tree to rewrite instead of this script's own (used by --verify).
    parser.add_argument("--list-stopped", action="store_true",
                        help="list each check that stopped at an error of another code")
    parser.add_argument("--sites", type=Path,
                        help="with --dry-run, write every site of a file in the tree to this file: its first-round "
                             "edits and its sites without a fix")
    parser.add_argument("--root", type=Path, help=argparse.SUPPRESS)
    options = parser.parse_args()
    if len(set(options.category)) != len(options.category):
        parser.error("a category is named twice")
    if combined(options.category).demonstration and not options.dry_run and not options.verify and not options.root:
        parser.error(f"{' and '.join(options.category)} is a demonstration, which edits text that is not a retired form; "
                     "it runs only with --dry-run")
    if options.root:
        ROOT = options.root.resolve()
    if options.verify:
        if options.dry_run:
            parser.error("--verify writes only to its scratch tree; --dry-run does not apply")
        if options.scratch:
            options.scratch.mkdir(parents=True, exist_ok=True)
        scratch = Path(tempfile.mkdtemp(prefix="neura-migrate-verify-", dir=options.scratch))
        try:
            return verify(options, scratch)
        finally:
            shutil.rmtree(scratch, ignore_errors=True)
    if options.hand:
        parser.error("--hand applies only with --verify")
    if options.sites and not options.dry_run:
        parser.error("--sites applies only with --dry-run")
    category = combined(options.category)
    codes = ",".join(category.codes)
    neura = options.neura.resolve()
    files = [path for path in tracked(options.paths) if not skipped(category, path)]
    report = Report(category=category)

    library = [path for path in files if path.startswith("stdlib/") and path.endswith(".nra")]
    # Each file's last report, for the category's late form.
    reports: dict[str, str] = {}
    for path in library:
        _, found, changed, base = fix_file(neura, path, codes, options.dry_run, library=True)
        reports[path] = found
        report.read(path, found, base)
        if changed:
            report.changed.add(path)

    programs = [path for path in files if path.startswith(("tests/", "examples/", "templates/"))
                and path.endswith(".nra") and not own_test(category, path)]
    for _ in range(1 if options.dry_run else 3):
        before = set(report.changed)
        with concurrent.futures.ThreadPoolExecutor(max_workers=options.jobs) as pool:
            for path, found, changed, base in pool.map(
                    lambda path: fix_file(neura, path, codes, options.dry_run, library=False), programs):
                reports[path] = found
                report.read(path, found, base)
                if changed:
                    report.changed.add(path)
        if report.changed == before:
            break

    if category.late:
        late, what = category.late
        for path in library + programs:
            # A test may hold bytes that are not UTF-8 on purpose.
            text = (ROOT / path).read_bytes().decode("utf-8", "surrogateescape")
            found = re.search(late, text)
            # A dry run edits nothing, and a check whose rounds reach no
            # error of another code also fixes the late form.
            if found is None or (options.dry_run and not records(reports.get(path, ""), "error")):
                continue
            line = text.count("\n", 0, found.start()) + 1
            report.hands.append(f"{path}:{line}: {what} remains after the fix, which reaches it only once the "
                                f"file's other errors are fixed: fix them and run the category again, or edit it")

    for path in files:
        if path.startswith("tests/") and Path(path).suffix in EMBEDDED:
            fix_embedded(neura, path, category, options.dry_run, report)
    for path in files:
        if path.endswith(".md") and not path.startswith("wiki/"):
            fix_markdown(neura, path, category, options.dry_run, report)

    if options.dry_run:
        # The library step comes first, so a real run has already fixed the
        # library files whose edits a later check would be refused.
        planned = [str((ROOT / path).resolve()) for path in report.changed if path.startswith("stdlib/")]
        report.refused = {line for line in report.refused if not any(f" {name} " in line for name in planned)}

    if not options.dry_run:
        # An area is a directory tests/ui/<area>; a file of a test's
        # `<name>.files` directory belongs to the area of its test.
        areas = sorted({str(Path(*Path(path).parts[:3])) for path in report.changed if path.startswith("tests/ui/")})
        for area in areas:
            # A skipped test keeps its retired form, and so its expectation:
            # the compiler that writes the category reports the form, which
            # the category's commit still accepts.
            kept = {path: (ROOT / path).read_bytes() for path in tracked([area + "/"])
                    if path.endswith((".stderr", ".fixed")) and skipped(category, path)}
            subprocess.run([sys.executable, str(ROOT / "scripts" / "ui-test.py"), "--neura", str(neura), "--bless",
                            area], cwd=ROOT, check=False, capture_output=True)
            for path, data in kept.items():
                (ROOT / path).write_bytes(data)
            for path in tracked([area + "/"]):
                fixed = (ROOT / path).with_suffix(".fixed")
                if path.endswith(".nra") and skipped(category, path) and fixed.is_file() and \
                        str(fixed.relative_to(ROOT)) not in kept:
                    fixed.unlink()
        if areas:
            shift = subprocess.run([sys.executable, str(ROOT / "scripts" / "check-expectation-shift.py"), "HEAD",
                                    "--worktree", "--jobs", str(options.jobs), "--paths", *areas],
                                   cwd=ROOT, capture_output=True, text=True)
            if shift.returncode != 0:
                report.hands.append("re-blessed expectations not explained by the source edits:\n" + shift.stdout)
        if category.printed:
            rebless_printed(neura, category, set(areas), report)

    for code, count in sorted(report.edits.items()):
        print(f"{code}: {count} edits")
    for path in sorted(report.changed):
        print(f"{'would change' if options.dry_run else 'changed'}: {path}")
    print(f"{len(report.changed)} files {'would change' if options.dry_run else 'changed'}")
    for line in sorted(report.refused):
        print(f"refused: {line}")
    report.hands = list(dict.fromkeys(report.hands))
    for line in report.hands:
        print(f"needs a hand: {line}")
    for line in report.literal_edits:
        print(f"literal edit: {line}")
    if options.sites:
        with options.sites.open("w", encoding="utf-8") as stream:
            for site in sorted(report.sites, key=lambda site: tuple(str(part) for part in site)):
                stream.write(" ".join(str(part) for part in site) + "\n")
    for line in report.diagnostic_examples:
        print(f"diagnostic example edited: {line}")
    for line in report.left_alone:
        print(f"literal: {line}")
    for line in report.prose:
        print(f"prose: {line}")
    report.stopped = list(dict.fromkeys(report.stopped))
    if options.list_stopped:
        for line in report.stopped:
            print(f"stopped: {line}")
    needs = bool(report.hands or report.refused)
    print(f"{len(report.hands)} sites or blocks need a hand; {len(report.refused)} refusals; "
          f"{len(report.literal_edits)} literal edits to read; "
          f"diagnostic examples edited: {len(report.diagnostic_examples)}; {len(report.left_alone)} literals or lines "
          f"left alone that hold the retired form; "
          f"{len(report.prose)} prose lines to edit in the documentation phase; "
          f"{len(report.stopped)} checks stopped at an error of another code.")
    return 1 if needs else 0


if __name__ == "__main__":
    sys.exit(main())
